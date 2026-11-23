// Call-slot and struct-pointer merge policies over the recovered graph.

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/CallSlotMerge.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"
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
#include "notdec/TypeRecovery/mlsub/Metadata.h"
#include "notdec/TypeRecovery/mlsub/MLsubInternal.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicPositions.h"
#include "binarysub/TypeBuilder.h"
#include "notdec/TypeRecovery/LowTypeUtils.h"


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

#include "ConstraintsGeneratorInternal.h"

namespace notdec::mlsub {

using namespace cg_detail;

static std::string
formatCallArgStructPtrMergeCandidateDetail(
    const ConstraintsGenerator::CallArgStructPtrMergeCandidate &Candidate) {
  std::string Detail = "call=";
  Detail += Candidate.Call ? toStableString(ExtValuePtr{Candidate.Call})
                           : "<unknown>";
  Detail += " target=";
  Detail += Candidate.Target && Candidate.Target->hasName()
                ? Candidate.Target->getName().str()
                : "<unknown>";
  Detail += " arg=" + std::to_string(Candidate.ArgIndex);
  return Detail;
}

static std::string formatReturnValueMergeCandidateDetail(
    const ConstraintsGenerator::ReturnValueMergeCandidate &Candidate) {
  auto *Func = Candidate.Return ? Candidate.Return->getFunction() : nullptr;
  std::string Detail;
  if (Candidate.Call != nullptr) {
    Detail = "call=";
    Detail += toStableString(ExtValuePtr{Candidate.Call});
    Detail += " target=";
    Detail += Candidate.Target && Candidate.Target->hasName()
                  ? Candidate.Target->getName().str()
                  : "<unknown>";
  } else {
    Detail = "func=";
    Detail += Func && Func->hasName() ? Func->getName().str() : "<unknown>";
  }
  if (Candidate.Return != nullptr) {
    Detail += " ret=";
    Detail += toStableString(ExtValuePtr{Candidate.Return});
  }
  return Detail;
}

void ConstraintsGenerator::recordCallArgStructPtrMergeCandidate(
    llvm::CallBase &Call, llvm::Function &Target, unsigned ArgIndex,
    SimpleType ActualArg, SimpleType FormalArg) {
  CallArgStructPtrMergeCandidate Candidate{
      .Call = &Call,
      .Target = &Target,
      .ArgIndex = ArgIndex,
      .ActualArg = ActualArg,
      .FormalArg = FormalArg};
  if (ActualArg == nullptr || FormalArg == nullptr) {
    if (callSlotDecisionLoggingEnabled()) {
      CallSlotMergeDecisions.push_back(CallSlotMergeDecision{
          .Policy = "call-arg-slot-group",
          .Decision = "skipped",
          .Reason = "null-actual-or-formal",
          .Formal = formatCallSlotRootSnapshot(*this, FormalArg),
          .Entries = {formatCallArgStructPtrMergeCandidateDetail(Candidate) +
                      " actual=" +
                      formatCallSlotRootSnapshot(*this, ActualArg)},
          .Roots = {formatCallSlotRootSnapshot(*this, ActualArg) +
                    " action=skipped"}});
    }
    emitTypeRecoveryTrace(
        "[merge-policy:call-arg-struct-ptr:candidate-skip] " +
        formatCallArgStructPtrMergeCandidateDetail(Candidate) +
        " reason=null-actual-or-formal actual=" +
        formatSimpleTypeForTrace(ActualArg) +
        " formal=" + formatSimpleTypeForTrace(FormalArg));
    return;
  }
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG") &&
      !resolvePolymorphicPositionSpec(Target).empty()) {
    llvm::errs() << "[poly-mono-mergecand] target=" << Target.getName()
                 << " arg=" << ArgIndex
                 << " actual=" << binarysub::debug_string(ActualArg)
                 << " formal=" << binarysub::debug_string(FormalArg) << "\n";
  }
  CallArgStructPtrMergeCandidates.push_back(Candidate);
  emitTypeRecoveryTrace(
      "[merge-policy:call-arg-struct-ptr:candidate] " +
      formatCallArgStructPtrMergeCandidateDetail(Candidate) +
      " actual=" + formatSimpleTypeForTrace(ActualArg) +
      " formal=" + formatSimpleTypeForTrace(FormalArg));
}


// The structural function type of a value: the value itself when it is a
// function node, otherwise the first function bound of the variable that
// carries it (the summary root of a function is a variable at its SCC level).
const binarysub::TFunction *findStructuralFunctionType(const SimpleType &Ty,
                                                       unsigned Depth) {
  if (!Ty || Depth > 4) {
    return nullptr;
  }
  if (auto *Fn = Ty->getAsTFunction()) {
    return Fn;
  }
  auto *Var = Ty->getAsVariableState();
  if (Var == nullptr) {
    return nullptr;
  }
  for (const SimpleType &Bound : Var->lowerBounds) {
    if (auto *Fn = findStructuralFunctionType(Bound, Depth + 1)) {
      return Fn;
    }
  }
  for (const SimpleType &Bound : Var->upperBounds) {
    if (auto *Fn = findStructuralFunctionType(Bound, Depth + 1)) {
      return Fn;
    }
  }
  return nullptr;
}

// Sentinel position for the return value in the shared-position cache.
// One shared, level-fixed copy per (function, position, caller level).  The
// copy comes from binarysub::extrude, which also installs the one-way bridge
// to the callee's original formal; every call site at that level reuses the
// same node, so they all constrain one type there.
SimpleType sharedPositionType(const llvm::Function &F, unsigned Position,
                              const SimpleType &Original, bool IsReturn) {
  // One node per (function, position), always at the module level 0, so every
  // call site in the module - whatever level it lives at - constrains the same
  // type.  extrude returns the original node itself when it is already at or
  // below the requested level.
  static std::map<std::tuple<const llvm::Function *, unsigned, bool>, SimpleType>
      Cache;
  const auto Key = std::make_tuple(&F, Position, IsReturn);
  if (auto It = Cache.find(Key); It != Cache.end()) {
    return It->second;
  }
  // Simple-sub Fig. 7 + the level-violation rules: a type that is the TARGET
  // of a constraint (a formal parameter receiving the caller's actual, i.e.
  // the rhs of "actual <: formal") is extruded with pol=false, while a type
  // that is the SOURCE of a constraint (a returned value flowing into the
  // call result, the lhs of "ret <: result") is extruded with pol=true.
  // pol=false copies the formal's upper bounds (its shape) into the shared
  // copy and installs "copy <: original", so caller-side values still reach
  // the callee's own variable; pol=true is the mirror image.
  const bool Polarity = IsReturn;
  constexpr int Level = 0;
  std::map<binarysub::PolarVar, SimpleType> ExtrudeCache;
  SimpleType Shared =
      binarysub::extrude(Original, Polarity, Level, ExtrudeCache);
  Cache.emplace(Key, Shared);
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
    llvm::errs() << "[poly-mono-extrude] " << F.getName()
                 << " pos=" << Position << " level=" << Level
                 << " pol=" << Polarity
                 << " orig=" << binarysub::debug_string(Original)
                 << " shared=" << binarysub::debug_string(Shared) << "\n";
  }
  return Shared;
}


void ConstraintsGenerator::recordCallArgStructPtrMergeCandidates(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualFunc,
    SimpleType FormalFunc) {
  // The call-site function types are usually variables carrying a function
  // bound (an instantiated summary), so resolve through the bounds instead of
  // only following variable merges; otherwise polymorphic calls never reach
  // the merge policy at all.
  auto *Actual = findStructuralFunctionType(ActualFunc);
  auto *Formal = findStructuralFunctionType(FormalFunc);
  if (Actual == nullptr || Formal == nullptr) {
    return;
  }
  // Partially-monomorphic positions: pair the caller's ACTUAL argument with
  // the one shared (non-polymorphic) node of that position, so every call
  // site merges its object into the same type.  The shared node is created
  // from the callee's own formal during instantiation, which runs before this
  // collection, so the cache returns that node.
  const auto Spec = resolvePolymorphicPositionSpec(Target);
  auto Count = std::min(Actual->args.size(), Formal->args.size());
  for (unsigned I = 0; I < Count; ++I) {
    bool IsMonomorphic = false;
    for (unsigned Mono : Spec.MonomorphicArgs) {
      if (Mono == I) {
        IsMonomorphic = true;
        break;
      }
    }
    if (IsMonomorphic) {
      SimpleType Shared = sharedPositionType(Target, I, Formal->args[I],
                                             /*IsReturn=*/false);
      recordCallArgStructPtrMergeCandidate(Call, Target, I, Actual->args[I],
                                           Shared);
      continue;
    }
    recordCallArgStructPtrMergeCandidate(Call, Target, I, Actual->args[I],
                                         Formal->args[I]);
  }
}

void ConstraintsGenerator::recordCallReturnStructPtrMergeCandidate(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualRet,
    SimpleType FormalRet) {
  ReturnValueMergeCandidate Candidate{.Call = &Call,
                                      .Target = &Target,
                                      .Operand = ActualRet,
                                      .FunctionReturn = FormalRet};
  if (ActualRet == nullptr || FormalRet == nullptr) {
    CallSlotMergeDecisions.push_back(CallSlotMergeDecision{
        .Policy = "return-slot-group",
        .Decision = "skipped",
        .Reason = "null-actual-or-formal",
        .Formal = formatCallSlotRootSnapshot(*this, FormalRet),
        .Entries = {formatReturnValueMergeCandidateDetail(Candidate) +
                    " actual=" +
                    formatCallSlotRootSnapshot(*this, ActualRet)},
        .Roots = {formatCallSlotRootSnapshot(*this, ActualRet) +
                  " action=skipped"}});
    return;
  }
  ReturnValueMergeCandidates.push_back(std::move(Candidate));
}

void ConstraintsGenerator::recordCallReturnStructPtrMergeCandidates(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualFunc,
    SimpleType FormalFunc) {
  auto ActualTy = binarysub::resolve_variable(ActualFunc);
  auto FormalTy = binarysub::resolve_variable(FormalFunc);
  auto *Actual = ActualTy ? ActualTy->getAsTFunction() : nullptr;
  auto *Formal = FormalTy ? FormalTy->getAsTFunction() : nullptr;
  if (Actual == nullptr || Formal == nullptr || Actual->result == nullptr ||
      Formal->result == nullptr) {
    return;
  }
  recordCallReturnStructPtrMergeCandidate(Call, Target, Actual->result,
                                          Formal->result);
}

void ConstraintsGenerator::deferCallConstraint(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType SubtypeLHS,
    SimpleType ActualFunc, SimpleType FormalFunc) {
  assert(SubtypeLHS != nullptr && ActualFunc != nullptr &&
         FormalFunc != nullptr);
  DeferredCallConstraints.push_back(DeferredCallConstraint{
      .Call = &Call,
      .Target = &Target,
      .SubtypeLHS = SubtypeLHS,
      .ActualFunc = ActualFunc,
      .FormalFunc = FormalFunc});
  if (OnCallActuals) {
    OnCallActuals(Target, ActualFunc);
  }
}

void ConstraintsGenerator::applyDeferredCallConstraints() {
  auto RunSubphase = [&](BottomUpSubstage Stage, std::uint64_t WorkItems,
                         auto &&Action) {
    if (!ConstraintDiagEnabled || ActiveBottomUpTimingContext == nullptr) {
      Action();
      return;
    }
    auto Start = startBottomUpPhase(/*Enabled=*/true);
    Action();
    recordBottomUpSubphase(ActiveBottomUpTimingContext, Stage, Start, WorkItems,
                           ActiveBottomUpPostSummaryContext);
  };
  // 20261010-155 策略 2（merge-or-cut）：in-SCC0 的 deferred call edge 不再
  // 添加。调用位置要么已被调用槽合并连上（equal roots），要么毫无关系；
  // 跨 SCC0 的调用保持 baseline（实例化副本 + 子类型边）。因此 cut 模式必须
  // 先收集候选并合并、再加（跨 SCC 的）边，即走 early 顺序。
  const bool CutInSccCallEdges =
      !ListMode && implicitSubtypeAblationCutsCallEdges();
  auto ShouldCutCallEdge = [&](const DeferredCallConstraint &Deferred) {
    return CutInSccCallEdges && Deferred.Target != nullptr &&
           SCCs.count(Deferred.Target) != 0;
  };
  if ((!ListMode && EnableEarlyCallInterfaceMerge) || CutInSccCallEdges) {
    // This is intentionally opt-in. It measures how much work can be avoided by
    // eliminating actual/formal edges before propagation, while exposing the
    // risk that later call edges would have supplied new conflict evidence.
    RunSubphase(BottomUpSubstage::DeferredCallCandidateCollect,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    recordCallArgStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                    recordCallReturnStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                  }
                });
    if (!ListMode) {
      EarlyCallInterfaceMerged += applyCallInterfaceMergePolicy();
    }
    RunSubphase(BottomUpSubstage::DeferredCallSubtype,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    if (ShouldCutCallEdge(Deferred)) {
                      ++AblationCutCallEdges;
                      continue;
                    }
                    addSubtype(Deferred.SubtypeLHS, Deferred.ActualFunc);
                  }
                });
  } else {
    // Keep the production ordering exact: every call subtype is added before
    // any candidate is recorded, so the policy sees the completed call graph.
    // NOTDEC_DEFERRED_DIAG: "1"/"all" prints every deferred call subtype; a
    // comma-separated id list prints only the ones touching those variables.
    // Unset = off.
    struct DeferredDiagConfig {
      bool On = false;
      bool All = true;
      std::set<long> Ids;
      bool Matches(const SimpleType &A, const SimpleType &B) const {
        if (!On) {
          return false;
        }
        if (All) {
          return true;
        }
        auto IdOf = [](const SimpleType &T) -> long {
          auto Root = binarysub::resolve_variable(T);
          auto *VS = Root ? Root->getAsVariableState() : nullptr;
          return VS != nullptr ? static_cast<long>(VS->id) : -1;
        };
        return Ids.count(IdOf(A)) != 0 || Ids.count(IdOf(B)) != 0;
      }
    };
    static const DeferredDiagConfig DeferredDiagCfg = [] {
      DeferredDiagConfig C;
      const char *Value = std::getenv("NOTDEC_DEFERRED_DIAG");
      if (Value == nullptr || *Value == '\0') {
        return C;
      }
      C.On = true;
      const std::string Mode(Value);
      if (Mode == "1" || Mode == "all") {
        C.All = true;
        return C;
      }
      C.All = false;
      std::stringstream WS(Mode);
      std::string Item;
      while (std::getline(WS, Item, ',')) {
        if (Item.empty()) {
          continue;
        }
        try {
          C.Ids.insert(std::stol(Item));
        } catch (...) {
          // Malformed ids are ignored.
        }
      }
      return C;
    }();
    static const bool DeferredDiag = DeferredDiagCfg.On;
    RunSubphase(BottomUpSubstage::DeferredCallSubtype,
                DeferredCallConstraints.size(), [&] {
                  std::size_t DeferredIndex = 0;
                  for (const auto &Deferred : DeferredCallConstraints) {
                    if (DeferredDiagCfg.Matches(Deferred.SubtypeLHS,
                                                Deferred.ActualFunc)) {
                      std::string LhsText =
                          binarysub::debug_string(Deferred.SubtypeLHS);
                      std::string RhsText =
                          binarysub::debug_string(Deferred.ActualFunc);
                      if (LhsText.size() > 240) {
                        LhsText.resize(240);
                        LhsText += "...";
                      }
                      if (RhsText.size() > 240) {
                        RhsText.resize(240);
                        RhsText += "...";
                      }
                      llvm::errs()
                          << "[deferred-subtype] i=" << DeferredIndex << "/"
                          << DeferredCallConstraints.size()
                          << " target="
                          << (Deferred.Target && Deferred.Target->hasName()
                                  ? Deferred.Target->getName()
                                  : StringRef("<anon>"))
                          << " lhs=" << LhsText << " rhs=" << RhsText << "\n";
                    }
                    ++DeferredIndex;
                    if (ShouldCutCallEdge(Deferred)) {
                      ++AblationCutCallEdges;
                    } else {
                      addSubtype(Deferred.SubtypeLHS, Deferred.ActualFunc);
                    }
                    if (DeferredDiag) {
                      std::string Label =
                          "deferred-after:" +
                          (Deferred.Target && Deferred.Target->hasName()
                               ? Deferred.Target->getName().str()
                               : std::string("<anon>"));
                      binarysub::emit_type_graph_summary(Label.c_str());
                    }
                  }
                });
    RunSubphase(BottomUpSubstage::DeferredCallCandidateCollect,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    recordCallArgStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                    recordCallReturnStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                  }
                });
  }
  // 20261010-155：消融臂的过程量。cut-call-edges 只在 merge-or-cut 非零；
  // relaxed-merge-entries 是 in-SCC0 候选里被去掉 struct 证据门槛的条数。
  if (implicitSubtypeAblationActive()) {
    llvm::errs() << "Info: implicit-subtype ablation mode="
                 << (ImplicitSubtypeAblation ==
                             ImplicitSubtypeAblationMode::MergeOrCut
                         ? "merge-or-cut"
                         : "merge-local")
                 << " scc=" << llvm::StringRef(Name).take_front(80)
                 << " cut-call-edges=" << AblationCutCallEdges
                 << " relaxed-merge-entries=" << AblationRelaxedMergeEntries
                 << "\n";
  }
  DeferredCallConstraints.clear();
}

static void appendReturnValueMergeEntries(
    std::vector<CallSlotMergeEntry> &Entries,
    const std::vector<ConstraintsGenerator::ReturnValueMergeCandidate>
        &Candidates) {
  Entries.reserve(Entries.size() + Candidates.size());
  for (const auto &Candidate : Candidates) {
    auto *Target = Candidate.Target;
    if (Target == nullptr && Candidate.Return != nullptr) {
      Target = Candidate.Return->getFunction();
    }
    Entries.push_back(CallSlotMergeEntry{
        .Target = Target,
        .Slot = "ret",
        .Policy = "return-slot-group",
        .Actual = Candidate.Operand,
        .Formal = Candidate.FunctionReturn,
        .Detail = formatReturnValueMergeCandidateDetail(Candidate),
        .RequireStructEvidence = Candidate.Call != nullptr});
  }
}

static void appendCallArgMergeEntries(
    std::vector<CallSlotMergeEntry> &Entries,
    const std::vector<ConstraintsGenerator::CallArgStructPtrMergeCandidate>
        &Candidates) {
  Entries.reserve(Entries.size() + Candidates.size());
  for (const auto &Candidate : Candidates) {
    Entries.push_back(CallSlotMergeEntry{
        .Target = Candidate.Target,
        .Slot = "arg" + std::to_string(Candidate.ArgIndex),
        .Policy = "call-arg-slot-group",
        .Actual = Candidate.ActualArg,
        .Formal = Candidate.FormalArg,
        .Detail = formatCallArgStructPtrMergeCandidateDetail(Candidate),
        .RequireStructEvidence = true});
  }
}

std::size_t ConstraintsGenerator::applyCallInterfaceMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendReturnValueMergeEntries(Entries, ReturnValueMergeCandidates);
  appendCallArgMergeEntries(Entries, CallArgStructPtrMergeCandidates);
  ReturnValueMergeCandidates.clear();
  CallArgStructPtrMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  // 20261010-155 隐式子类型消融：in-SCC0 的调用槽候选不再要求 struct 证据
  // （"有数据流关系就合并"）；布局/frame 预检与事务回滚全部保留。跨 SCC0
  // 的候选保持 baseline 门槛——消融不应用到跨 SCC0 边界。
  if (implicitSubtypeAblationActive()) {
    for (auto &Entry : Entries) {
      if (Entry.Target != nullptr && SCCs.count(Entry.Target) != 0 &&
          Entry.RequireStructEvidence) {
        Entry.RequireStructEvidence = false;
        ++AblationRelaxedMergeEntries;
      }
    }
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

std::size_t ConstraintsGenerator::applyReturnValueMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendReturnValueMergeEntries(Entries, ReturnValueMergeCandidates);
  ReturnValueMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

std::size_t ConstraintsGenerator::applyCallArgStructPtrMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendCallArgMergeEntries(Entries, CallArgStructPtrMergeCandidates);
  CallArgStructPtrMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

} // namespace notdec::mlsub
