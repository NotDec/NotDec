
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

namespace {

std::string escapeNonAsciiForJson(llvm::StringRef Text) {
  static const char Hex[] = "0123456789abcdef";
  std::string Out;
  Out.reserve(Text.size());
  for (char Char : Text) {
    const unsigned char Byte = static_cast<unsigned char>(Char);
    if (Byte < 0x80) {
      Out.push_back(static_cast<char>(Byte));
    } else {
      Out += "\\x";
      Out.push_back(Hex[Byte >> 4]);
      Out.push_back(Hex[Byte & 0xf]);
    }
  }
  return Out;
}

} // namespace

// bottom-up 阶段：按 SCC 自底向上求解约束、合并调用点/字段类型、记录多态
// 证据。这是单函数（约 590 行），整体移动。

void MLsubRecovery::bottomUpPhase() {
  const bool ConstraintDiag = diagEnabled("timing");
  std::optional<BottomUpTiming> TotalTiming;
  static constexpr const char *StageNames[] = {
      "function_nodes",
      "visitor_constraints",
      "scc_deferred_calls",
      "pndiff_solve",
      "call_interface_merge",
      "struct_slot_merge",
      "field_followup_merge",
      "overrides",
      "summary_instantiation",
      "post_summary_deferred_calls",
      "post_summary_call_interface_merge",
      "post_summary_field_followup_merge",
  };
  static_assert(std::size(StageNames) ==
                static_cast<std::size_t>(BottomUpStage::Count));
  static constexpr const char *SubstageNames[] = {
      "deferred_call_subtype",
      "deferred_call_candidate_collect",
      "call_interface_plan",
      "call_interface_precheck",
      "call_interface_transaction",
      "struct_slot_candidate_collect",
      "struct_slot_candidate_apply",
      "field_followup_candidate_collect",
      "field_followup_candidate_apply",
  };
  static_assert(std::size(SubstageNames) ==
                static_cast<std::size_t>(BottomUpSubstage::Count));
  // 与 ConstraintsGenerator::run() 一致：SCC 内函数按名字排序遍历，避免
  // std::set<llvm::Function*> 指针顺序随 ASLR 变化影响 run-to-run 结果。
  auto SortedFunctions = [](const std::set<llvm::Function *> &Funcs) {
    std::vector<llvm::Function *> Out(Funcs.begin(), Funcs.end());
    llvm::sort(Out, [](llvm::Function *A, llvm::Function *B) {
      return A->getName() < B->getName();
    });
    return Out;
  };
  // unhandledCalls 是 std::map<llvm::CallBase*, ...>，指针序随 ASLR 变化。
  // 按模块声明序给调用点编号，保证跨 run 的实例化顺序一致（变量 id 和最终
  // 类型文本依赖这个顺序）。
  std::unordered_map<const llvm::CallBase *, std::size_t> CallOrder;
  {
    std::size_t Next = 0;
    for (const llvm::Function &F : Mod) {
      for (const llvm::BasicBlock &BB : F) {
        for (const llvm::Instruction &I : BB) {
          if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
            CallOrder.emplace(CB, Next++);
          }
        }
      }
    }
  }
  // Dominator mode shares unmarked callees, so a caller may constrain an
  // ancestor-region monotype whose own pass runs later.  Pre-create every
  // generator's function nodes.  The historical mode keeps the original
  // on-demand construction to reproduce the old variable numbering.
  const bool DominatorLevels =
      binarysub::env_flag("NOTDEC_POLY_DOMINATOR_LEVELS");
  // Shape evidence is only built when a report is requested; production runs
  // must not pay for it.
  const bool WantPolyCallEvidence = [] {
    if (const char *Path = std::getenv("NOTDEC_POLY_CANDIDATE_REPORT");
        Path != nullptr && *Path != '\0') {
      return true;
    }
    return binarysub::log_file_path("poly-candidates.tsv").has_value();
  }();

  // Construct every region and create its function/argument/return nodes
  // before solving anything.  A caller in a deeper region adds its call-site
  // constraints to an unmarked callee in an ancestor region, and that callee
  // is solved later, so its nodes must already exist when the caller runs.
  auto MakeGenerator = [&](std::size_t Index) -> ConstraintsGenerator & {
    auto &Data = AG.AllSCCs.at(Index);
    if (Data.Generator) {
      return *Data.Generator;
    }
    std::set<llvm::Function *> OpaqueBodies;
    for (auto *Func : SortedFunctions(Data.SCCSet)) {
      if (!isOpaqueBody(*Func)) {
        continue;
      }
      OpaqueBodies.insert(Func);
      llvm::errs() << "Info: opaque body skipped for " << Func->getName()
                   << " (level " << Data.level << ")\n";
    }
    Data.Generator = std::make_shared<ConstraintsGenerator>(
        Data.SCCName, PointerSize, Data.SCCSet, MemoryType, StorageType,
        &StorageFields, Data.level, BinarysubTraceFile.get(), MergeEval,
        EnableStructPtrLoadStoreMerge, std::move(OpaqueBodies));
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    Data.Generator->BoundOrigins = RecoveryBoundOrigins;
#endif
    if (!EmitMergeListPath.empty()) {
      Data.Generator->enableMergeJournal();
    }
    if (UseMergeList) {
      Data.Generator->setListMode(true);
      auto Found = MergeGroupsByUnit.find(Data.UnitKey);
      if (Found != MergeGroupsByUnit.end()) {
        Data.Generator->setMergeGroups(Found->second);
      }
    }
    if (WantPolyCallEvidence) {
      Data.Generator->OnCallActuals =
          [this](llvm::Function &Target, const SimpleType &ActualFunc) {
            recordPolyCallEvidence(Target, ActualFunc);
          };
    }
    auto &G = *Data.Generator;
    // insert ContraVariantValues
    if (Data.level != 0) {
      // find SCC interface functions.
      for (auto N : Data.Nodes) {
        if (AG.Callee2Callers.count(N) == 0) {
          continue;
        }
        for (auto Caller : AG.Callee2Callers[N]) {
          if (auto F = Caller->getFunction()) {
            for (auto &Arg : F->args()) {
              G.ContraVariantValues.insert(&Arg);
            }
          }
        }
      }
    }
    return G;
  };
  if (DominatorLevels) {
    for (std::size_t Index : AG.SolveOrder) {
      MakeGenerator(Index).createFunctionNodes();
    }
  }

  // Solve in dependency order (AG.SolveOrder): scheme regions first, then
  // their callers, and monotype regions after every caller has contributed.
  std::size_t SolvedGroups = 0;
  for (std::size_t Ind : AG.SolveOrder) {
    auto &Data = AG.AllSCCs.at(Ind);
    MakeGenerator(Ind);
    auto &G = Data.Generator;
    auto CurrentTiming = G->run();
    ++SolvedGroups;
    ActiveBottomUpTimingContext = &CurrentTiming;
    ActiveBottomUpPostSummaryContext = false;

    // 函数内部约束生成完、跨函数调用边未连接：按函数统计约束图规模，
    // 用于评估哪些函数把图撑大。NOTDEC_DIAG=stats 开启。
    if (diagEnabled("stats")) {
      G->emitFunctionConstraintStats();
    }

    auto Measure = [&](BottomUpStage Stage, auto &&Action) {
      G->CurrentConstraintStats = {};
      auto Start = startBottomUpPhase(ConstraintDiag);
      Action();
      CurrentTiming.at(Stage) = finishBottomUpPhase(
          Start, G->CurrentConstraintStats, ConstraintDiag);
    };
    Measure(BottomUpStage::Overrides, [&] {
      for (auto *Func : SortedFunctions(Data.SCCSet)) {
        if (auto *ExtraSpec = getExtraConstraintsSpec(*Func)) {
          llvm::errs() << "Applying MLsub extra constraints to "
                       << Func->getName() << "\n";
          applyExtraConstraints(*G, *Func, *ExtraSpec);
        }
        if (auto *SummarySpec = getSummaryOverrideSpec(*Func)) {
          llvm::errs() << "Applying MLsub summary override to "
                       << Func->getName() << "\n";
          applySummaryOverride(*G, *Func, *SummarySpec);
        }
        auto *Spec = getSignatureOverrideSpec(*Func);
        if (Spec == nullptr) {
          continue;
        }
        assert(!Func->isDeclaration() &&
               "signature overrides are validated to require definitions");
        llvm::errs() << "Applying MLsub signature override to "
                     << Func->getName() << "\n";
        applyUpperBoundSignatureOverride(*G, *Func, *Spec);
      }
    });

    // Create poly schemes and instantiate every unhandled call first.  The
    // deferred flush below preserves the old subtype relations while ensuring
    // none of the call-slot merge candidates are recorded early.
    std::vector<std::pair<llvm::CallBase *, SimpleType>> SortedCalls(
        Data.Generator->unhandledCalls.begin(),
        Data.Generator->unhandledCalls.end());
    llvm::sort(SortedCalls, [&](const auto &A, const auto &B) {
      auto ItA = CallOrder.find(A.first);
      auto ItB = CallOrder.find(B.first);
      return ItA->second < ItB->second;
    });
    // The level-0 group (monomorphic module scope) owns shared nodes: every
    // level-0 SCC is merged into it, and its genTypes solves them last.
    ConstraintsGenerator *LevelZeroGen = nullptr;
    for (auto &Group : AG.AllSCCs) {
      if (Group.level == 0 && Group.Generator != nullptr) {
        LevelZeroGen = Group.Generator.get();
        break;
      }
    }
    Measure(BottomUpStage::SummaryInstantiation, [&] {
      for (auto &Ent : SortedCalls) {
        auto F = Ent.first->getCalledFunction();
        auto TargetNode = AG.CG->getOrInsertFunction(F);
        auto TargetIt = AG.Func2SCCIndex.find(TargetNode);
        if (TargetIt == AG.Func2SCCIndex.end()) {
          llvm::errs() << "Warning: skip unhandled call without MLsub SCC: "
                       << F->getName() << "\n";
          continue;
        }
        auto Ind2 = TargetIt->second;
        if (Ind2 >= AG.AllSCCs.size()) {
          llvm::errs() << "Warning: skip call with out-of-range MLsub SCC index: "
                       << F->getName() << " (index " << Ind2 << " of "
                       << AG.AllSCCs.size() << ")\n";
          continue;
        }
        auto &TData = AG.AllSCCs[Ind2];
        assert(TData.Generator != nullptr);
        auto TargetG = TData.Generator;
        auto TargetFTy = TargetG->getNodeOrNull(F);
        auto TargetLevel = binarysub::level_of(TargetFTy);
        assert(TargetLevel >= 0);
        assert(TData.level == static_cast<unsigned int>(TargetLevel));
        // Dominator rule (PolyLevels.md §6): only a marked region entry is a
        // scheme and gets a fresh copy per call site.  An unmarked callee is a
        // monotype shared with every caller at its home region, so the call
        // edge must target the callee's own nodes; copying it here would give
        // each call site a private type, which is the max-rule bug (a global
        // callee was raised to its deepest caller's level and then copied).
        // The historical mode instantiates every cross-generator callee.
        const bool InstantiateCallee =
            !DominatorLevels || TData.IsRegionEntry;
        if (!DominatorLevels) {
          assert(TData.level >= Data.level);
        } else if (!TData.IsRegionEntry) {
          // A monotype lives in the caller's region or in an ancestor region,
          // never in a nested one (a nested function is reachable only through
          // its marked entry, which would then dominate it).  A scheme has no
          // level relation to the caller: a deep region may call a global
          // scheme, and the instantiation below freshens it at the caller's
          // level.
          assert(TData.level <= Data.level);
        }
        // Simple-sub creates all variables in a let RHS at lvl + 1 and stores
        // lvl as the polymorphic cutoff.  The target SCC has already been
        // constructed at that RHS level (TData.level), so its summary must
        // generalize variables starting at TData.level, inclusively. Passing
        // TData.level to instantiate_type_graph is the direct equivalent of
        // paper-level PolymorphicType(TData.level - 1, TargetFTy), without an
        // unsigned underflow or a misleading cutoff conversion.
        static const bool InstantiationDiag =
            binarysub::env_flag("NOTDEC_DEFERRED_DIAG");
        SimpleType InsFunc = TargetFTy;
        if (InstantiateCallee) {
          if (InstantiationDiag) {
            std::string Label = "instantiate-before:" + F->getName().str();
            binarysub::emit_type_graph_summary(Label.c_str());
          }
          binarysub::InstantiationObserver Observer;
          if (NeedInstantiationKeys) {
            const std::string Callsite = escapeNonAsciiForJson(
                toStableString(getExtValuePtr(Ent.first, nullptr, -1)));
            Observer = [&, Callsite](const SimpleType &Source,
                                     const SimpleType &Target) {
              // The source node belongs to the callee generator; the copy is
              // registered by the caller generator.  Query the source side for
              // the original value selector, then let the caller own the copy.
              auto SourceRefs = TargetG->getValueMembers(Source);
              Data.Generator->registerInstantiatedValue(SourceRefs, Target,
                                                        Callsite);
            };
          }
          InsFunc = binarysub::instantiate_type_graph(
              TargetFTy, TargetLevel, static_cast<int>(Data.level), Observer);
        }
        // Partial parameter polymorphism.  The function is still instantiated
        // as a whole and the call constraint stays untouched; for the positions
        // the function declared monomorphic we additionally tie the per-call
        // site copy to ONE shared, level-fixed copy of the callee's formal.
        // Every call site then feeds the same node there, so a shared object
        // (the obstack / hash header) keeps one type across call sites while
        // the element positions stay per-call-site polymorphic.
        //
        // Direction follows the Simple-sub application rule
        // constrain(f, Function(arg, res)): the argument is a subtype of the
        // formal parameter, and the callee's result is a subtype of the call's
        // result, so argument positions link copy <: shared and the return
        // links shared <: copy.
        if (InstantiateCallee) {
          if (auto Positions = resolvePolymorphicPositionSpec(*F);
              !Positions.empty()) {
            const binarysub::TFunction *InsFn =
                findStructuralFunctionType(InsFunc);
            const binarysub::TFunction *OrigFn =
                findStructuralFunctionType(TargetFTy);
            const binarysub::TFunction *ActualFn =
                findStructuralFunctionType(Ent.second);
            const bool Diag = binarysub::env_flag("NOTDEC_POLY_MONO_DIAG");
            unsigned Linked = 0;
            if (InsFn != nullptr && OrigFn != nullptr) {
              for (unsigned ArgIndex : Positions.MonomorphicArgs) {
                if (ArgIndex >= InsFn->args.size() ||
                    ArgIndex >= OrigFn->args.size()) {
                  continue;
                }
                SimpleType Shared = sharedPositionType(
                    *F, ArgIndex, OrigFn->args[ArgIndex], /*IsReturn=*/false);
                if (Diag) {
                  auto *SV = Shared ? Shared->getAsVariableState() : nullptr;
                  llvm::errs()
                      << "[poly-mono-node] shared=" << Shared.get()
                      << " level=" << (SV ? SV->level : -1)
                      << " lowers=" << (SV ? SV->lowerBounds.size() : 0)
                      << " uppers=" << (SV ? SV->upperBounds.size() : 0)
                      << " data_gen="
                      << static_cast<const void *>(Data.Generator.get())
                      << " level0_gen="
                      << static_cast<const void *>(LevelZeroGen)
                      << " same_gen=" << (Data.Generator.get() == LevelZeroGen)
                      << "\n";
                  if (SV != nullptr) {
                    for (const auto &UB : SV->upperBounds) {
                      llvm::errs()
                          << "    upper bound: "
                          << (UB ? binarysub::debug_string(UB) : "<null>")
                          << "\n";
                    }
                  }
                }
                // "Same function" in the struct-pointer merge policy means the
                // two variables are owned by ONE llvm::Function
                // (shouldMergeSameFunctionStructPtrSubtype ->
                // getVariableOwningFunction -> Var->externalHandle).  The
                // shared node is born from the callee's formal, so leaving its
                // handle to the callee makes that policy refuse to merge it
                // with the caller's other copies of the same C object -- which
                // is the merge that carries the members no other call path of
                // THIS function touches (obstack: chunk_size / alignment_mask /
                // chunkfun are written by _obstack_begin_worker and read by
                // call_chunkfun, but never read by _obstack_free).  Attach the
                // call's actual operand first, so the extruded node counts as a
                // node of the CALLER and the same-function struct-pointer merge
                // can unify it with the caller's other views of the object.
                // NOTE: attaching the caller's handle to the shared node and
                // scanning the caller for same-object operands were tried here.
                // The mechanism turned out to be wrong (the family's members
                // come from the call-slot merges, not from getUnderlyingObject
                // siblings), and with monomorphic annotations on the hash
                // family they made cases balloon to gigabytes of RSS.  Removed.
                // 实参 <= 形参: connect the ACTUAL argument of this call site
                // (and the instantiated copy, as a fallback) to the one shared
                // node, so all call sites feed the same type there.
                if (ActualFn != nullptr && ArgIndex < ActualFn->args.size()) {
                  // Only the call semantics direction (actual <: formal) may be
                  // added here.
                  //
                  // NEVER add the reverse edge "shared <: actual".  It looks
                  // harmless -- the shared node would pick up the call sites'
                  // fields through the actual's upper bounds -- but it drags
                  // every caller's whole type graph into the LEVEL-0 generator,
                  // which is where the blow-up happens: measured on O0/chmod
                  // with only "hash_find_entry args=0" annotated, adding that
                  // edge turns a 4.1 s / 251 MB run into bad_alloc at 41 s
                  // (nodes 1403 -> 292055, lower-bound edges 692 -> 5050473 in
                  // a single step), and removing it makes the same run pass
                  // again.  The fields the shared node needs do arrive without
                  // it: with the edge gone,
                  // "_obstack_free args=0" still yields the full 10-member
                  // obstack record (O0/sort, 8.5 s, identical to the numbers
                  // with it).
                  Data.Generator->addSubtype(ActualFn->args[ArgIndex], Shared);
                }
                Data.Generator->addSubtype(InsFn->args[ArgIndex], Shared);
                // Register the shared node in the LEVEL-0 generator (the
                // monomorphic module scope, where every level-0 SCC is merged):
                // that generator solves it at the very end and is also the one
                // whose report entry the module assembly prefers.
                if (auto *SharedGen = LevelZeroGen) {
                  SharedGen->V2N.insert(
                      getExtValuePtr(
                          const_cast<llvm::Argument *>(F->getArg(ArgIndex)),
                          nullptr),
                      Shared);
                }
                ++Linked;
                if (Diag) {
                  llvm::errs() << "[poly-mono-link] " << F->getName() << " at "
                               << Ent.first->getFunction()->getName()
                               << " arg=" << ArgIndex << "\n";
                }
              }
              if (Positions.MonomorphicReturn && InsFn->result != nullptr &&
                  OrigFn->result != nullptr) {
                SimpleType Shared = sharedPositionType(
                    *F, kMonomorphicReturnPosition, OrigFn->result,
                    /*IsReturn=*/true);
                // 返回值反过来: the callee's (shared) result is a subtype of
                // the call's result.
                Data.Generator->addSubtype(Shared, InsFn->result);
                if (ActualFn != nullptr && ActualFn->result != nullptr) {
                  Data.Generator->addSubtype(Shared, ActualFn->result);
                }
                if (auto *SharedGen = LevelZeroGen) {
                  SharedGen->V2N.insert(
                      ExtValuePtr{
                          ReturnValue{const_cast<llvm::Function *>(F), 0}},
                      Shared);
                }
                ++Linked;
              }
            }
            if (Linked != 0 && Diag) {
              llvm::errs() << "[poly-mono] " << F->getName() << " at "
                           << Ent.first->getFunction()->getName() << " links "
                           << Linked << " position(s) " << Positions.str()
                           << "\n";
            }
          }
        }
        Data.Generator->deferCallConstraint(*Ent.first, *F, InsFunc, Ent.second,
                                            InsFunc);
      }
    });
    ActiveBottomUpPostSummaryContext = true;
    Measure(BottomUpStage::PostSummaryDeferredCalls,
            [&] { Data.Generator->applyDeferredCallConstraints(); });
    Measure(BottomUpStage::PostSummaryCallInterfaceMerge, [&] {
      if (Data.Generator->ListMode) {
        return;
      }
      auto Merged = Data.Generator->applyCallInterfaceMergePolicy();
      if (Merged != 0) {
        llvm::errs()
            << "Info: post-summary transactional call interface merge policy "
               "merged "
            << Merged << " pair(s)\n";
      }
    });
    Measure(BottomUpStage::PostSummaryFieldFollowupMerge, [&] {
      if (Data.Generator->ListMode) {
        return;
      }
      auto Merged =
          Data.Generator->applyStructPtrFieldFollowupMergePolicy();
      if (Merged != 0) {
        llvm::errs()
            << "Info: post-summary struct pointer field follow-up merge policy "
               "merged "
            << Merged << " pair(s)\n";
      }
    });
    Data.Generator->unhandledCalls.clear();
    ActiveBottomUpPostSummaryContext = false;
    ActiveBottomUpTimingContext = nullptr;

    if (ConstraintDiag) {
      for (std::size_t I = 0; I < CurrentTiming.Phases.size(); ++I) {
        llvm::errs() << "[bottom-up-phase] stage=" << StageNames[I]
                     << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpTimingFields(CurrentTiming.Phases[I]);
        llvm::errs() << "\n";
      }
      for (std::size_t I = 0; I < CurrentTiming.Subphases.size(); ++I) {
        llvm::errs() << "[bottom-up-subphase] stage=" << SubstageNames[I]
                     << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpSubphaseTimingFields(CurrentTiming.Subphases[I]);
        llvm::errs() << "\n";
      }
      for (std::size_t I = 0;
           I < CurrentTiming.PostSummarySubphases.size(); ++I) {
        const auto &Subphase = CurrentTiming.PostSummarySubphases[I];
        if (!hasBottomUpSubphaseTiming(Subphase)) {
          continue;
        }
        llvm::errs() << "[bottom-up-post-summary-subphase] stage="
                     << SubstageNames[I] << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpSubphaseTimingFields(Subphase);
        llvm::errs() << "\n";
      }
      llvm::errs() << "[bottom-up-scc-complete] scc_index=" << Ind
                   << " bottom_up_done=" << SolvedGroups << "/"
                   << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                   << " values=" << G->V2N.size() << " scc="
                   << llvm::StringRef(Data.SCCName).take_front(80)
                   << " rss_kb=" << currentResidentRssKb() << "\n";
      if (!TotalTiming) {
        TotalTiming = CurrentTiming;
      } else {
        addBottomUpTiming(*TotalTiming, CurrentTiming);
      }
    }
  }
  if (TotalTiming) {
    for (std::size_t I = 0; I < TotalTiming->Phases.size(); ++I) {
      llvm::errs() << "[bottom-up-summary] stage=" << StageNames[I]
                   << " sccs=" << AG.AllSCCs.size();
      printBottomUpTimingFields(TotalTiming->Phases[I]);
      llvm::errs() << "\n";
    }
    for (std::size_t I = 0; I < TotalTiming->Subphases.size(); ++I) {
      llvm::errs() << "[bottom-up-subphase-summary] stage="
                   << SubstageNames[I] << " sccs=" << AG.AllSCCs.size();
      printBottomUpSubphaseTimingFields(TotalTiming->Subphases[I]);
      llvm::errs() << "\n";
    }
    for (std::size_t I = 0;
         I < TotalTiming->PostSummarySubphases.size(); ++I) {
      const auto &Subphase = TotalTiming->PostSummarySubphases[I];
      if (!hasBottomUpSubphaseTiming(Subphase)) {
        continue;
      }
      llvm::errs() << "[bottom-up-post-summary-subphase-summary] stage="
                   << SubstageNames[I] << " sccs=" << AG.AllSCCs.size();
      printBottomUpSubphaseTimingFields(Subphase);
      llvm::errs() << "\n";
    }
  }
  if (UseMergeList) {
    std::size_t InstantiatedPairs = 0;
    for (const auto &Data : AG.AllSCCs) {
      if (Data.Generator) {
        InstantiatedPairs += Data.Generator->InstantiatedMergePairs;
      }
    }
    llvm::errs() << "Info: list mode instantiated-merged " << InstantiatedPairs
                 << " pair(s)\n";
  }
  if (UseMergeList) {
    for (auto &Data : AG.AllSCCs) {
      if (Data.Generator) {
        Data.Generator->validateInstantiatedMerges();
      }
    }
  }
  if (!EmitMergeListPath.empty()) {
    MergeList List;
    std::set<std::vector<MergeListMember>> Seen;
    for (const auto &Data : AG.AllSCCs) {
      if (!Data.Generator) {
        continue;
      }
      auto Part = Data.Generator->buildMergeList();
      for (auto &Group : Part.groups) {
        Group.unit = Data.UnitKey;
        if (Seen.insert(Group.members).second) {
          List.groups.push_back(std::move(Group));
        }
      }
    }
    std::sort(List.groups.begin(), List.groups.end(),
              [](const MergeListGroup &Left, const MergeListGroup &Right) {
                if (Left.members.empty() || Right.members.empty()) {
                  return Left.members.size() < Right.members.size();
                }
                return Left.members.front() < Right.members.front();
              });
    for (std::size_t Index = 0; Index < List.groups.size(); ++Index) {
      List.groups[Index].id = "g" + std::to_string(Index);
    }
    std::string Error;
    if (!writeMergeList(EmitMergeListPath, List, Error)) {
      llvm::errs() << "Error: " << Error << "\n";
      std::abort();
    }
    std::size_t EventCount = 0;
    for (const auto &Data : AG.AllSCCs) {
      if (Data.Generator) {
        EventCount += Data.Generator->CommittedMergeEvents.size();
      }
    }
    llvm::errs() << "Info: wrote merge list " << EmitMergeListPath << " ("
                 << List.groups.size() << " group(s), " << EventCount
                 << " journal event(s))\n";
  }
  writePolyCallEvidenceReport();
}

} // namespace notdec::mlsub
