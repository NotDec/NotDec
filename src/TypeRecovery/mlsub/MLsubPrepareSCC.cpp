
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"

#include "notdec/TypeRecovery/NameBindings.h"
#include "Utils/CallGraphDotInfo.h"
#include "binarysub/LogDir.h"
#include "binarysub/binarysub-core.h"
#include "binarysub/binarysub-primitive-semantics.h"
#include "binarysub/binarysub.h"
#include "binarysub/HType.h"
#include "notdec/TypeRecovery/mlsub/HTypeDebug.h"
#include "notdec/TypeRecovery/mlsub/HTypeNormalize.h"
#include "notdec/TypeRecovery/mlsub/AllocatorBoundaryAnalysis.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicMarking.h"
#include "notdec/TypeRecovery/mlsub/MergeList.h"
#include "notdec/TypeRecovery/mlsub/Metadata.h"
#include "notdec/TypeRecovery/mlsub/MLsubInternal.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicPositions.h"
#include "binarysub/TypeBuilder.h"
#include "notdec/TypeRecovery/LowTypeUtils.h"
#include "Utils/Files.h"
#include "Utils/WorkDir.h"


#include <cassert>
#include <execinfo.h>
#include <llvm/IR/AssemblyAnnotationWriter.h>
#include <llvm/Support/GraphWriter.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SHA256.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <tuple>
#include <unistd.h>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif


namespace notdec::mlsub {

// SCC 准备：为一个 SCC 建立约束上下文、注入签名/摘要/注解、生成约束并
// 记录调用点信息。单函数（约 690 行），整体移动。

void MLsubRecovery::prepareSCC(CallGraph &CG) {
  AG.CG = &CG;
  AG.AllSCCs.clear();
  AG.SolveOrder.clear();
  AG.Func2SCCIndex.clear();
  AG.Callee2Callers.clear();

  auto PolyPolicy = loadPolyPolicyConfig();
  const auto &PolyFuncs = PolyPolicy.PolyFuncs;
  const auto &LevelOverrides = PolyPolicy.LevelOverrides;
  // A polymorphic mark only has an effect at a call site.  Functions that are
  // address-taken and never called directly (the call graph only sees the
  // synthetic external-caller node) or that are unreachable have no call site
  // in the lifted IR, so treating their SCC as a scheme boundary adds a copy
  // and a generator split without changing any caller.  This opt-in filter
  // drops such marks; the A/B on O0/chcon (2026-11-08) showed +1.8 pp F1 when
  // the 13 uncalled hash-family entries were removed from a 17-function policy.
  const bool RequireExternalCaller =
      binarysub::env_flag("NOTDEC_POLY_REQUIRE_EXTERNAL_CALLER");

  // LLVM's CallGraph has synthetic external-caller and external-callee nodes.
  // The former conservatively reaches every address-taken function, while many
  // real functions reach the latter through ordinary library declarations.
  // Including either node in Tarjan's graph turns an otherwise acyclic module
  // into one artificial SCC, so decompose only real Function nodes here.
  std::vector<std::vector<CallGraphNode *>> SCCResults;
  std::map<CallGraphNode *, unsigned int> TarjanIndex;
  std::map<CallGraphNode *, unsigned int> TarjanLowLink;
  std::set<CallGraphNode *> TarjanOnStack;
  std::vector<CallGraphNode *> TarjanStack;
  unsigned int NextTarjanIndex = 0;
  std::function<void(CallGraphNode *)> VisitNode = [&](CallGraphNode *Node) {
    TarjanIndex.emplace(Node, NextTarjanIndex);
    TarjanLowLink.emplace(Node, NextTarjanIndex);
    ++NextTarjanIndex;
    TarjanStack.push_back(Node);
    TarjanOnStack.insert(Node);

    // opaque_body 函数的 body 不进入约束生成，其出边也不应参与 SCC 划分：
    // 否则这些惰性调用会充当同层合并的"粘合剂"（如 allocator -> malloc_usable_size
    // 把独立 polymorphic 区域粘成一个巨型 generator）。见 logs/20260819-01。
    if (auto *SrcFn = Node->getFunction();
        SrcFn != nullptr && isOpaqueBody(*SrcFn)) {
      // 不跟随 opaque 函数的任何出边。
    } else {
      for (auto &CallRecord : *Node) {
        CallGraphNode *Callee = CallRecord.second;
        if (Callee == nullptr || Callee->getFunction() == nullptr) {
          continue;
        }
        if (TarjanIndex.find(Callee) == TarjanIndex.end()) {
          VisitNode(Callee);
          TarjanLowLink.at(Node) =
              std::min(TarjanLowLink.at(Node), TarjanLowLink.at(Callee));
        } else if (TarjanOnStack.count(Callee) != 0) {
          TarjanLowLink.at(Node) =
              std::min(TarjanLowLink.at(Node), TarjanIndex.at(Callee));
        }
      }
    }

    if (TarjanLowLink.at(Node) != TarjanIndex.at(Node)) {
      return;
    }
    std::vector<CallGraphNode *> Component;
    while (true) {
      CallGraphNode *Member = TarjanStack.back();
      TarjanStack.pop_back();
      TarjanOnStack.erase(Member);
      Component.push_back(Member);
      if (Member == Node) {
        break;
      }
    }
    // Tarjan emits callee components before their callers, matching the old
    // all_scc_iterator order consumed in reverse below.
    SCCResults.push_back(std::move(Component));
  };
  // Iterate in module declaration order instead of CallGraph's
  // std::map<const Function *, ...> (which sorts by function object address).
  // Pointer-order iteration changes with ASLR/allocator layout, so Tarjan SCC
  // numbering, variable ids and downstream simplification would otherwise
  // differ between runs and make memory/results non-reproducible.
  auto &Module = CG.getModule();
  for (Function &F : Module) {
    CallGraphNode *Node = CG[&F];
    if (Node->getFunction() == nullptr ||
        TarjanIndex.find(Node) != TarjanIndex.end()) {
      continue;
    }
    VisitNode(Node);
  }
  // 遍历所有的CallGraphNode，然后构建一个反向的，从callee到所有caller的map。
  // opaque_body 调用者的出边同样跳过，与 Tarjan 的 SCC 划分保持一致。
  for (Function &F : Module) {
    if (isOpaqueBody(F)) {
      continue;
    }
    CallGraphNode *Caller = CG[&F];
    for (auto &CallRecord : *Caller) {
      CallGraphNode *Callee = CallRecord.second;
      AG.Callee2Callers[Callee].insert(Caller);
    }
  }

  auto isAllDeclarationAndIntrinsics =
      [](const std::vector<CallGraphNode *> &NodeVec) -> bool {
    for (auto *CGN : NodeVec) {
      if (auto *Fn = CGN->getFunction()) {
        if (!Fn->isDeclaration() || !Fn->isIntrinsic()) {
          return false;
        }
      }
    }
    return true;
  };

  auto hasPolymorphic =
      [&](const std::vector<CallGraphNode *> &NodeVec) -> bool {
    for (auto *CGN : NodeVec) {
      if (auto *Fn = CGN->getFunction()) {
        if (isSummaryOverridePolymorphic(*Fn)) {
          return true;
        }
        if (Fn->hasName() && PolyFuncs.count(Fn->getName().str())) {
          return true;
        }
        if (Fn->getMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION) != nullptr) {
          return true;
        }
        if (isPolymorphic(Fn)) {
          return true;
        }
      }
    }
    return false;
  };

  struct RawSCCInfo {
    std::vector<CallGraphNode *> Nodes;
    std::set<std::size_t> Preds;
    std::set<std::size_t> Succs;
    bool IsPolymorphic = false;
    // Any caller outside this SCC (a real Function caller; the synthetic
    // external-caller node is not counted).
    bool HasExternalCaller = false;
    // True when this SCC opens a generalization region: either it is marked,
    // or a level_override forces it to stay at its own depth.  Only such SCCs
    // are instantiated per call site; see PolyLevels.md §6/§8.
    bool IsRegionEntry = false;
    unsigned int UserLevelLowerBound = 0;
    unsigned int Level = 0;
    std::size_t TopoPosition = 0;
  };

  std::vector<RawSCCInfo> RawSCCs;
  std::map<CallGraphNode *, std::size_t> Node2RawSCCIndex;
  for (auto It = SCCResults.rbegin(); It != SCCResults.rend(); ++It) {
    const std::vector<CallGraphNode *> &NodeVec = *It;
    if (isAllDeclarationAndIntrinsics(NodeVec)) {
      continue;
    }
    std::size_t RawIndex = RawSCCs.size();
    RawSCCs.push_back(RawSCCInfo{.Nodes = NodeVec});
    for (auto *Node : NodeVec) {
      Node2RawSCCIndex[Node] = RawIndex;
    }
  }

  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    auto &Raw = RawSCCs[RawIndex];
    Raw.IsPolymorphic = hasPolymorphic(Raw.Nodes);
    for (auto *Node : Raw.Nodes) {
      auto *Fn = Node->getFunction();
      if (Fn == nullptr || !Fn->hasName()) {
        continue;
      }
      auto It = LevelOverrides.find(Fn->getName().str());
      if (It != LevelOverrides.end()) {
        Raw.UserLevelLowerBound =
            std::max(Raw.UserLevelLowerBound, It->second);
      }
    }
  }

  for (auto &[Callee, Callers] : AG.Callee2Callers) {
    auto CalleeIt = Node2RawSCCIndex.find(Callee);
    if (CalleeIt == Node2RawSCCIndex.end()) {
      continue;
    }
    std::size_t CalleeIndex = CalleeIt->second;
    for (auto *Caller : Callers) {
      auto CallerIt = Node2RawSCCIndex.find(Caller);
      if (CallerIt == Node2RawSCCIndex.end()) {
        continue;
      }
      std::size_t CallerIndex = CallerIt->second;
      if (CallerIndex == CalleeIndex) {
        continue;
      }
      RawSCCs[CallerIndex].Succs.insert(CalleeIndex);
      RawSCCs[CalleeIndex].Preds.insert(CallerIndex);
      RawSCCs[CalleeIndex].HasExternalCaller = true;
    }
  }

  if (RequireExternalCaller) {
    for (auto &Raw : RawSCCs) {
      if (!Raw.HasExternalCaller) {
        Raw.IsPolymorphic = false;
      }
    }
  }

  // Topologically order the SCC DAG so every caller level is known before its
  // callees are processed.
  std::vector<std::size_t> TopoOrder;
  std::vector<unsigned int> InDegree(RawSCCs.size(), 0);
  std::set<std::size_t> Ready;
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    InDegree[RawIndex] = RawSCCs[RawIndex].Preds.size();
    if (InDegree[RawIndex] == 0) {
      Ready.insert(RawIndex);
    }
  }
  while (!Ready.empty()) {
    std::size_t RawIndex = *Ready.begin();
    Ready.erase(Ready.begin());
    RawSCCs[RawIndex].TopoPosition = TopoOrder.size();
    TopoOrder.push_back(RawIndex);
    for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
      assert(InDegree[SuccIndex] > 0);
      --InDegree[SuccIndex];
      if (InDegree[SuccIndex] == 0) {
        Ready.insert(SuccIndex);
      }
    }
  }
  assert(TopoOrder.size() == RawSCCs.size() &&
         "SCC condensation graph must be a DAG");

  // Default: the historical max rule, kept for reproducing the benchmark
  // records produced before 2026-11-08.  NOTDEC_POLY_DOMINATOR_LEVELS=1
  // selects the PolyLevels.md §6/§8 rule described below.
  const bool DominatorLevels =
      binarysub::env_flag("NOTDEC_POLY_DOMINATOR_LEVELS");
  const std::size_t DomRoot = RawSCCs.size();

  if (!DominatorLevels) {
    // Historical rule: max over callers, +1 if marked.  It treats every
    // unmarked callee as local to its deepest caller and makes every
    // cross-generator call a summary boundary.
    for (std::size_t RawIndex : TopoOrder) {
      auto &Raw = RawSCCs[RawIndex];
      unsigned int BaseLevel = 0;
      for (std::size_t PredIndex : Raw.Preds) {
        BaseLevel = std::max(BaseLevel, RawSCCs[PredIndex].Level);
      }
      if (Raw.IsPolymorphic) {
        ++BaseLevel;
      }
      Raw.Level = std::max(BaseLevel, Raw.UserLevelLowerBound);
      Raw.IsRegionEntry = Raw.IsPolymorphic;
    }
  }

  // Phase 1: solve the levels on the SCC condensation DAG with the dominator
  // rule of PolyLevels.md §6/§8:
  //
  //   L(f) = L(idom(f)) + [f marked]
  //
  // The call graph has no lexical nesting, so the dominator tree of the
  // condensed call graph is the home-region approximation: a marked callee
  // opens a region one level below its nearest dominator, and an unmarked
  // callee stays at its dominator's level.  The previous max rule
  // (max over callers, +1 if marked) put every unmarked callee at the depth of
  // its deepest caller, which turns a global monotype into a per-call-site
  // summary and makes level equality stand for "same scope" even though
  // sibling regions share a level.
  //
  // The synthetic root is the module scope.  A source SCC (no caller) is
  // dominated by it, so it sits at level 0 unless it is marked.
  std::vector<std::size_t> Idom(RawSCCs.size(), DomRoot);
  // Region index: the marked dominator that owns the SCC's type variables, or
  // DomRoot for the module scope.  Two SCCs with the same level but different
  // regions are siblings and must not share a generator.
  std::vector<std::size_t> Region(RawSCCs.size(), DomRoot);
  auto TopoPos = [&](std::size_t Index) -> std::int64_t {
    if (Index == DomRoot) {
      return -1;
    }
    return static_cast<std::int64_t>(RawSCCs[Index].TopoPosition);
  };
  auto IntersectDom = [&](std::size_t A, std::size_t B) {
    while (A != B) {
      while (TopoPos(A) > TopoPos(B)) {
        A = Idom[A];
      }
      while (TopoPos(B) > TopoPos(A)) {
        B = Idom[B];
      }
    }
    return A;
  };
  if (DominatorLevels) {
    for (std::size_t RawIndex : TopoOrder) {
      auto &Raw = RawSCCs[RawIndex];
      // TopoOrder is caller-before-callee, so every predecessor's idom is
      // known.
      std::size_t Dom = DomRoot;
      if (!Raw.Preds.empty()) {
        auto It = Raw.Preds.begin();
        Dom = *It;
        for (++It; It != Raw.Preds.end(); ++It) {
          Dom = IntersectDom(*It, Dom);
        }
      }
      Idom[RawIndex] = Dom;

      const unsigned int DomLevel = Dom == DomRoot ? 0 : RawSCCs[Dom].Level;
      unsigned int Level = DomLevel + (Raw.IsPolymorphic ? 1u : 0u);
      if (Raw.UserLevelLowerBound > Level) {
        // level_override is an explicit policy floor.  Keep a summary boundary
        // there so the forced SCC is not silently shared with its callers.
        Level = Raw.UserLevelLowerBound;
        Raw.IsRegionEntry = true;
      } else {
        Raw.IsRegionEntry = Raw.IsPolymorphic;
      }
      Raw.Level = Level;
      Region[RawIndex] = Raw.IsRegionEntry
                             ? RawIndex
                             : (Dom == DomRoot ? DomRoot : Region[Dom]);
    }
  } else {
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      Region[RawIndex] = RawIndex;
    }
  }

  // Phase 2: one generator per region, not per level.  A region is the marked
  // dominator plus every unmarked SCC below it up to the next marked SCC, so
  // an unmarked local is copied together with its marked entry while a global
  // monotype is shared at the module scope.  Level 0 remains the monomorphic
  // module scope, so globals can connect functions even when optimization
  // removed call edges; all root-region SCCs are therefore merged below even
  // when disconnected.
  std::vector<std::size_t> Parent(RawSCCs.size());
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    Parent[RawIndex] = RawIndex;
  }
  auto FindRoot = [&](std::size_t Index) {
    std::size_t Root = Index;
    while (Parent[Root] != Root) {
      Root = Parent[Root];
    }
    while (Parent[Index] != Index) {
      std::size_t Next = Parent[Index];
      Parent[Index] = Root;
      Index = Next;
    }
    return Root;
  };
  auto Union = [&](std::size_t LHS, std::size_t RHS) {
    LHS = FindRoot(LHS);
    RHS = FindRoot(RHS);
    if (LHS == RHS) {
      return;
    }
    if (LHS > RHS) {
      std::swap(LHS, RHS);
    }
    Parent[RHS] = LHS;
  };
  if (DominatorLevels) {
    // One generator per region.  Unioning by level would merge sibling regions
    // that happen to share a level; unioning by region keeps every marked
    // entry and the unmarked SCCs it dominates in one generator, which is the
    // unit the level rule copies when the entry is instantiated.
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (Region[RawIndex] != DomRoot) {
        Union(Region[RawIndex], RawIndex);
      }
    }
    std::optional<std::size_t> LevelZeroRoot;
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (Region[RawIndex] != DomRoot) {
        continue;
      }
      if (!LevelZeroRoot) {
        LevelZeroRoot = RawIndex;
        continue;
      }
      Union(*LevelZeroRoot, RawIndex);
    }
    // NOTE: keeping the module scope as one generator is what lets globals
    // connect functions even when optimization removed the call edge.  The
    // earlier note that collapsing a whole *level* blows up on the hash family
    // does not apply here: only the root region is collapsed, and the regions
    // of the marked hash entry points stay separate.
  } else {
    // Historical grouping: union same-level neighbors of the call graph, keep
    // polymorphic SCCs as boundaries, and merge the whole level 0.
    auto DeclaresMonomorphicPositions = [&](std::size_t RawIndex) {
      for (auto *Node : RawSCCs[RawIndex].Nodes) {
        auto *Fn = Node == nullptr ? nullptr : Node->getFunction();
        if (Fn == nullptr || Fn->isDeclaration()) {
          continue;
        }
        if (!resolvePolymorphicPositionSpec(*Fn).empty()) {
          return true;
        }
      }
      return false;
    };
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
        if (RawSCCs[RawIndex].Level != RawSCCs[SuccIndex].Level) {
          continue;
        }
        if (RawSCCs[RawIndex].IsPolymorphic ||
            RawSCCs[SuccIndex].IsPolymorphic) {
          const bool Allowed = (RawSCCs[RawIndex].IsPolymorphic &&
                                DeclaresMonomorphicPositions(RawIndex)) ||
                               (RawSCCs[SuccIndex].IsPolymorphic &&
                                DeclaresMonomorphicPositions(SuccIndex));
          if (!Allowed) {
            continue;
          }
        }
        Union(RawIndex, SuccIndex);
      }
    }
    std::optional<std::size_t> LevelZeroRoot;
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (RawSCCs[RawIndex].Level != 0) {
        continue;
      }
      if (!LevelZeroRoot) {
        LevelZeroRoot = RawIndex;
        continue;
      }
      Union(*LevelZeroRoot, RawIndex);
    }
  }

  struct GroupInfo {
    std::size_t Root = 0;
    // The marked SCC that owns this group's variables (DomRoot for the module
    // scope).  The DSU root may be an unmarked member, so it cannot stand in
    // for the region entry.
    std::size_t RegionRoot = 0;
    bool IsRegionEntry = false;
    unsigned int Level = 0;
    std::size_t FirstTopoPosition = 0;
  };

  std::map<std::size_t, std::vector<std::size_t>> Groups;
  std::map<std::size_t, std::size_t> FirstTopoPosition;
  for (std::size_t RawIndex : TopoOrder) {
    std::size_t Root = FindRoot(RawIndex);
    Groups[Root].push_back(RawIndex);
    if (!FirstTopoPosition.count(Root)) {
      FirstTopoPosition[Root] = RawSCCs[RawIndex].TopoPosition;
    }
  }

  std::map<std::size_t, GroupInfo> GroupInfos;
  for (auto &[Root, Members] : Groups) {
    bool GroupIsPolymorphic = false;
    for (std::size_t RawIndex : Members) {
      GroupIsPolymorphic |= RawSCCs[RawIndex].IsPolymorphic;
    }
    GroupInfos.emplace(
        Root, GroupInfo{
                  .Root = Root,
                  .RegionRoot = Region[Root],
                  .IsRegionEntry = DominatorLevels ? Region[Root] != DomRoot
                                                   : GroupIsPolymorphic,
                  .Level = RawSCCs[Root].Level,
                  .FirstTopoPosition = FirstTopoPosition.at(Root),
              });
  }

  // Build the solve order from the two dependency kinds:
  //   caller -> marked callee: the callee's scheme must be solved first, so
  //   the caller can instantiate it;
  //   caller -> unmarked callee: the caller must run first, because it adds
  //   its call-site constraints to the shared monotype.
  // Both kinds point from a higher level to a lower one, so this graph is
  // acyclic.  A same-level scheme-to-scheme call is still ordered by Kahn.
  std::map<std::size_t, std::set<std::size_t>> SolveSuccs;
  std::map<std::size_t, std::size_t> SolveInDegree;
  unsigned int MaxLevel = 0;
  for (const auto &[Root, Info] : GroupInfos) {
    SolveInDegree.emplace(Root, 0);
    MaxLevel = std::max(MaxLevel, Info.Level);
  }
  auto AddSolveDep = [&](std::size_t Before, std::size_t After) {
    if (Before == After) {
      return;
    }
    if (SolveSuccs[Before].insert(After).second) {
      ++SolveInDegree.at(After);
    }
  };
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    std::size_t Root = FindRoot(RawIndex);
    for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
      std::size_t SuccRoot = FindRoot(SuccIndex);
      if (Root == SuccRoot) {
        continue;
      }
      // In the historical mode every callee is a summary boundary, so the
      // callee is solved first.  In dominator mode an unmarked monotype
      // accumulates its callers' constraints and is solved after them.
      if (DominatorLevels && RawSCCs[SuccIndex].IsRegionEntry) {
        AddSolveDep(SuccRoot, Root);
      } else {
        AddSolveDep(Root, SuccRoot);
      }
    }
  }
  auto SolveKey = [&](std::size_t Root) {
    const GroupInfo &Info = GroupInfos.at(Root);
    if (DominatorLevels) {
      // Deepest first.
      return std::tuple<unsigned int, std::size_t, std::size_t>(
          MaxLevel - Info.Level, Info.FirstTopoPosition, Root);
    }
    // Historical reverse-topological order: callers first, then reverse the
    // completed list before solving.
    return std::tuple<unsigned int, std::size_t, std::size_t>(
        Info.Level, Info.FirstTopoPosition, Root);
  };
  std::set<std::tuple<unsigned int, std::size_t, std::size_t>> ReadyGroups;
  for (const auto &[Root, InDegree] : SolveInDegree) {
    if (InDegree == 0) {
      ReadyGroups.insert(SolveKey(Root));
    }
  }
  std::vector<std::size_t> SolveRoots;
  SolveRoots.reserve(Groups.size());
  while (!ReadyGroups.empty()) {
    auto ReadyIt = ReadyGroups.begin();
    std::size_t Root = std::get<2>(*ReadyIt);
    ReadyGroups.erase(ReadyIt);
    SolveRoots.push_back(Root);
    for (std::size_t SuccRoot : SolveSuccs[Root]) {
      auto &InDegree = SolveInDegree.at(SuccRoot);
      assert(InDegree > 0);
      --InDegree;
      if (InDegree == 0) {
        ReadyGroups.insert(SolveKey(SuccRoot));
      }
    }
  }
  if (SolveRoots.size() != Groups.size()) {
    // A level_override can create an edge that points against the level order.
    // Keep the recovery running with the remaining regions in level order.
    llvm::errs()
        << "Warning: polymorphic level dependency cycle; falling back to "
           "region order for "
        << (Groups.size() - SolveRoots.size()) << " region(s)\n";
    std::set<std::size_t> Done(SolveRoots.begin(), SolveRoots.end());
    std::vector<std::pair<unsigned int, std::size_t>> Rest;
    for (const auto &[Root, Info] : GroupInfos) {
      if (!Done.count(Root)) {
        Rest.emplace_back(Info.Level, Root);
      }
    }
    llvm::sort(Rest, [](const auto &A, const auto &B) {
      return std::tie(A.first, A.second) < std::tie(B.first, B.second);
    });
    for (const auto &[Level, Root] : Rest) {
      (void)Level;
      SolveRoots.push_back(Root);
    }
  }

  // Keep the Kahn order for AllSCCs in the historical mode (caller first).
  std::vector<std::size_t> KahnOrder = SolveRoots;
  if (!DominatorLevels) {
    // Historical bottom-up iteration is the reverse of the caller-first order.
    std::reverse(SolveRoots.begin(), SolveRoots.end());
  }

  // AllSCCs is kept shallow-first: solveAndLowerTypes() treats index 0 as the
  // module scope (global memory objects), so the report/lowering order must
  // stay root first.  bottomUpPhase() follows AG.SolveOrder instead.
  std::vector<GroupInfo> OrderedGroups;
  OrderedGroups.reserve(Groups.size());
  if (DominatorLevels) {
    for (const auto &[Root, Info] : GroupInfos) {
      (void)Root;
      OrderedGroups.push_back(Info);
    }
    llvm::sort(OrderedGroups, [](const GroupInfo &A, const GroupInfo &B) {
      return std::tie(A.Level, A.FirstTopoPosition, A.Root) <
             std::tie(B.Level, B.FirstTopoPosition, B.Root);
    });
  } else {
    for (std::size_t Root : KahnOrder) {
      OrderedGroups.push_back(GroupInfos.at(Root));
    }
  }

  std::vector<SCCData> &AllSCCs = AG.AllSCCs;
  std::map<CallGraphNode *, std::size_t> &Func2SCCIndex = AG.Func2SCCIndex;
  for (const auto &Group : OrderedGroups) {
    SCCData Data;
    Data.level = Group.Level;
    Data.IsRegionEntry = Group.IsRegionEntry;
    for (std::size_t RawIndex : Groups.at(Group.Root)) {
      assert(RawSCCs[RawIndex].Level == Data.level);
      if (DominatorLevels) {
        assert(Region[RawIndex] == Group.RegionRoot);
      }
      Data.Nodes.insert(Data.Nodes.end(), RawSCCs[RawIndex].Nodes.begin(),
                        RawSCCs[RawIndex].Nodes.end());
    }
    AllSCCs.push_back(Data);
  }

  // AG.SolveOrder stores AllSCCs indices, but the dependency graph is keyed
  // by DSU root.  Translate once the shallow-first array is built.
  std::map<std::size_t, std::size_t> GroupRoot2Index;
  for (std::size_t Index = 0; Index < OrderedGroups.size(); ++Index) {
    GroupRoot2Index.emplace(OrderedGroups[Index].Root, Index);
  }
  AG.SolveOrder.clear();
  AG.SolveOrder.reserve(SolveRoots.size());
  for (std::size_t Root : SolveRoots) {
    AG.SolveOrder.push_back(GroupRoot2Index.at(Root));
  }
  assert(AG.SolveOrder.size() == AllSCCs.size() &&
         "every region must appear exactly once in the solve order");

  // 2. Calc name and SCCSet
  for (size_t SCCIndex = 0; SCCIndex < AllSCCs.size(); ++SCCIndex) {
    SCCData &Data = AllSCCs[SCCIndex];
    std::set<llvm::Function *> &SCCSet = Data.SCCSet;
    SCCSet.clear();

    std::string Name;
    for (auto *CGN : Data.Nodes) {
      auto *Fn = CGN->getFunction();
      if (Fn == nullptr) {
        continue;
      }
      if (!Name.empty()) {
        Name += ",";
      }
      Name += Fn->getName().str();
      SCCSet.insert(Fn);
      Func2SCCIndex[CGN] = SCCIndex;
    }
    if (!Name.empty()) {
      Data.SCCName = Name;
    }
    // Merge lists are persisted across processes, so they must key the SCC by
    // its function set, not by the CallGraphNode order used for SCCName.
    std::vector<std::string> StableNames;
    StableNames.reserve(SCCSet.size());
    for (auto *Fn : SCCSet) {
      StableNames.push_back(Fn->getName().str());
    }
    std::sort(StableNames.begin(), StableNames.end());
    Data.UnitKey.clear();
    for (const auto &StableName : StableNames) {
      if (!Data.UnitKey.empty()) {
        Data.UnitKey += ",";
      }
      Data.UnitKey += StableName;
    }
    if (Data.UnitKey.empty()) {
      Data.UnitKey = Data.SCCName;
    }
    // write the SCC index to file
    if (SCCsCatalog) {
      *SCCsCatalog << "SCC" << SCCIndex << "," << Name
                   << " (level = " << Data.level
                   << ", region_entry = " << (Data.IsRegionEntry ? 1 : 0)
                   << ")" << "\n";
    }
  }
  // Keep the partition available when a large benchmark is stopped after
  // constraint generation but before the normal workdir teardown.
  if (SCCsCatalog) {
    SCCsCatalog->flush();
  }
}

} // namespace notdec::mlsub
