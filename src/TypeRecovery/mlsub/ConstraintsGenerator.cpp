
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubVisitorImpl.h"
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

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

#include "ConstraintsGeneratorInternal.h"

namespace notdec::mlsub {

using namespace cg_detail;

InstantiationProvenance &instantiationProvenance() {
  static InstantiationProvenance Store;
  return Store;
}

void ConstraintsGenerator::createFunctionNodes() {
  if (FunctionNodesCreated) {
    return;
  }
  FunctionNodesCreated = true;
  // SCCs is pointer-ordered, so use function names to keep node creation and
  // recursive constraint insertion stable across ASLR runs.
  std::vector<const llvm::Function *> SortedSCCs(SCCs.begin(), SCCs.end());
  llvm::sort(SortedSCCs, [](const llvm::Function *A,
                            const llvm::Function *B) {
    return A->getName() < B->getName();
  });
  CurrentConstraintStats = {};
  auto Start = startBottomUpPhase(ConstraintDiagEnabled);
  DeferFunctionTypeSeeds = true;
  for (const llvm::Function *Func1 : SortedSCCs) {
    auto Func = const_cast<llvm::Function *>(Func1);
    auto F = createNode(Func);
    std::vector<SimpleType> Args;
    for (unsigned I = 0; I < Func->arg_size(); ++I) {
      Args.push_back(createNode(Func->getArg(I)));
    }
    SimpleType Ret = nullptr;
    if (!Func->getReturnType()->isVoidTy()) {
      Ret = Func->getReturnType()->isAggregateType()
                ? makeFunctionAggregateReturnRecord(*Func)
                : createNode(ReturnValue{.Func = Func});
    }
    FunctionSeedConstraints.push_back(
        {binarysub::make_function(Args, Ret), F});
  }
  DeferFunctionTypeSeeds = false;
  // The pre-merge must happen after every function/argument/return node exists
  // but before the function-type seeds are installed.  Keep it inside this
  // function: bottomUpPhase() pre-creates callee nodes before their run(), so a
  // deferred seed must not wait until run() or callers would see an
  // unconstrained callee.
  if (ListMode && !MergeGroups.empty()) {
    applyPreMergeGroups();
  }
  addFunctionNodeConstraints();
  FunctionNodeTiming =
      finishBottomUpPhase(Start, CurrentConstraintStats, ConstraintDiagEnabled);
}

void ConstraintsGenerator::addFunctionNodeConstraints() {
  auto Seeds = std::move(FunctionSeedConstraints);
  FunctionSeedConstraints.clear();
  for (const auto &[Lhs, Rhs] : Seeds) {
    addSubtype(Lhs, Rhs);
  }
}

BottomUpTiming ConstraintsGenerator::run() {
  BottomUpTiming Timing;
  ActiveBottomUpTimingContext = &Timing;
  auto Measure = [&](BottomUpStage Stage, auto &&Action) {
    CurrentConstraintStats = {};
    auto Start = startBottomUpPhase(ConstraintDiagEnabled);
    Action();
    Timing.at(Stage) = finishBottomUpPhase(
        Start, CurrentConstraintStats, ConstraintDiagEnabled);
  };

  // SCCs is pointer-ordered, so use function names to keep node creation and
  // recursive constraint insertion stable across ASLR runs.
  std::vector<const llvm::Function *> SortedSCCs(SCCs.begin(), SCCs.end());
  llvm::sort(SortedSCCs, [](const llvm::Function *A,
                            const llvm::Function *B) {
    return A->getName() < B->getName();
  });

  // Function/argument/return nodes may have been pre-created by
  // bottomUpPhase() so that a caller in a deeper region can constrain an
  // unmarked callee whose own pass runs later.
  if (!FunctionNodesCreated) {
    createFunctionNodes();
  }
  Timing.at(BottomUpStage::FunctionNodes) = FunctionNodeTiming;

  Measure(BottomUpStage::VisitorConstraints, [&] {
    for (const llvm::Function *Func : SortedSCCs) {
      if (OpaqueBodies.count(const_cast<llvm::Function *>(Func)) != 0) {
        continue;
      }
      MLsubVisitor Visitor(*this);
      Visitor.visit(const_cast<llvm::Function *>(Func));
      Visitor.handlePHINodes();
    }
  });

  Measure(BottomUpStage::SccDeferredCalls,
          [&] { applyDeferredCallConstraints(); });
  for (const llvm::Function *Func1 : SortedSCCs) {
    auto F = getNodeOrNull(const_cast<llvm::Function *>(Func1));
    assert(F->getAsVariableState() != nullptr);
  }
  Measure(BottomUpStage::PNDiffSolve, [&] {
    PG.solve();
    // PNDiff reports ptr-adds only while solving, so the access-side
    // materialization has to wait until the solve is complete.
    materializeDeferredPtrAdds();
  });
  Measure(BottomUpStage::CallInterfaceMerge, [&] {
    if (ListMode) {
      return;
    }
    auto Merged = applyCallInterfaceMergePolicy();
    llvm::errs() << "Info: transactional call interface merge policy merged "
                 << Merged << " pair(s)\n";
    // Round two: the pairs round one refused, now that every call edge and
    // every field access has been seen.
    recheckDeferredRoundOneMerges();
    if (TwoRoundMergeDiag) {
      llvm::errs() << "[two-round] round-one-refused=" << RoundOneMergeRefused
                   << " round-two-considered=" << RoundTwoMergeConsidered
                   << " round-two-accepted=" << RoundTwoMergeAccepted << "\n";
    }
  });
  Measure(BottomUpStage::StructSlotMerge, [&] {
    if (ListMode || !EnableStructPtrLoadStoreMerge) {
      return;
    }
    auto Merged = applyStructPtrLoadStoreMergePolicy();
    llvm::errs() << "Info: struct pointer slot merge policy merged "
                 << Merged << " pair(s)\n";
  });
  Measure(BottomUpStage::FieldFollowupMerge, [&] {
    if (ListMode) {
      return;
    }
    auto Merged = applyStructPtrFieldFollowupMergePolicy();
    llvm::errs() << "Info: struct pointer field follow-up merge policy merged "
                 << Merged << " pair(s)\n";
  });
  // Round two, second pass: late constraints and late field evidence can have
  // queued more pairs since the first pass.
  if (!ListMode) {
    recheckDeferredRoundOneMerges();
  }
  ActiveBottomUpTimingContext = nullptr;
  if (binarysub::env_flag("NOTDEC_MERGE_STATS")) {
    for (const auto &[Origin, Count] : MergeOriginCounts) {
      llvm::errs() << "[merge-stats] " << Name << " origin="
                   << binarysub::merge_origin_name(
                          static_cast<binarysub::MergeOrigin>(Origin))
                   << " count=" << Count << "\n";
    }
  }
  if (FrameNoNonFrameMerge || FrameNoCrossFunctionMerge) {
    llvm::errs() << "Info: frame merge vetoes nonframe=" << FrameVetoNonFrame
                 << " cross-function=" << FrameVetoCrossFunction
                 << " unknown-side-silent=" << FrameVetoUnknownSide << "\n";
  }
  if (FrameNoPolicyMerge) {
    llvm::errs() << "Info: frame policy merge guard refused="
                 << FramePolicyMergesRefused << " checked="
                 << FramePolicyMergeAttempts << "\n";
  }
  if (FrameNoReverseMerge || FrameReverseMergeDiag) {
    llvm::errs() << "Info: frame reverse merge guard refused="
                 << FrameReverseMergesRefused << " checks="
                 << FrameReverseMergeChecks << " neither-side-frame="
                 << FrameReverseMergeUnknown << "\n";
  }
  if (mergeScopeActive() &&
      (MergeScopeSkips != 0 || MergeScopeStrictGates != 0)) {
    llvm::errs() << "Info: merge function scope skips=" << MergeScopeSkips
                 << " strict-gates=" << MergeScopeStrictGates
                 << " strict-refused=" << MergeScopeStrictRefused << "\n";
  }
  if (MergeVetoValueRefused != 0) {
    llvm::errs() << "Info: merge value veto refused=" << MergeVetoValueRefused
                 << "\n";
  }
  return Timing;
}

// Maps a type node to its owning function name for the event log's func=
// filter; defined next to getExtValueFunction (which it uses).



bool ConstraintsGenerator::configureConstraintContext(
    binarysub::ConstraintContext &Context) {
  bool HasHook = true;
  // Host hook for the event log's func= filter (idempotent).
  binarysub::event_log_set_owner_resolver(&resolveEventOwner);
  if (!ListMode) {
    Context.shouldMergeSameLevelVarVar =
        [this](const SimpleType &LHS, const SimpleType &RHS)
        -> binarysub::expected<bool, binarysub::Error> {
      return shouldMergeSameFunctionStructPtrSubtype(LHS, RHS);
    };
  }
  Context.shouldMergeReverseEdgeVariables =
      [this](const SimpleType &LHS, const SimpleType &RHS)
      -> binarysub::expected<bool, binarysub::Error> {
    // 20261013-159: solver-side reverse_edge pair.  With the guard on, a pair
    // with a frame-derived side is not merged; returning false means "keep the
    // two nodes separate and record the directed bound as usual" (see
    // constrain_impl: the non-merge fall-through adds upper/lower bounds).
    // Control arm (NOTDEC_NO_REVERSE_EDGE_MERGE=1, log 159): refuse every
    // reverse-edge auto merge, frame or not.  Tells whether the frame pairs
    // are special or the reverse-edge rule is load-bearing in general.
    if (binarysub::env_flag("NOTDEC_NO_REVERSE_EDGE_MERGE")) {
      return false;
    }
    if (FrameNoReverseMerge || FrameReverseMergeDiag) {
      const SimpleType L = binarysub::resolve_variable(LHS);
      const SimpleType R = binarysub::resolve_variable(RHS);
      const auto LOwners = frameOwnersOfNode(L);
      const auto ROwners = frameOwnersOfNode(R);
      const bool LFrame = LOwners.has_value() && !LOwners->empty();
      const bool RFrame = ROwners.has_value() && !ROwners->empty();
      if (LFrame || RFrame || FrameReverseMergeDiag) {
        ++FrameReverseMergeChecks;
        if (!LFrame && !RFrame) {
          ++FrameReverseMergeUnknown;
        }
        if (FrameReverseMergeDiag && FrameReverseStderr) {
          auto Side = [this](const char *Tag, SimpleType Ty) {
            const auto Owners = frameOwnersOfNode(Ty);
            llvm::errs() << "[frame-revmerge] " << Tag << " "
                         << binarysub::debug_string(Ty) << " owners=";
            if (!Owners.has_value()) {
              llvm::errs() << "unknown";
            } else if (Owners->empty()) {
              llvm::errs() << "none";
            } else {
              for (const auto *A : *Owners) {
                llvm::errs() << A->getName() << ",";
              }
            }
            llvm::errs() << " values=";
            const auto &Rev = V2N.rev();
            auto It = Ty != nullptr ? Rev.find(Ty) : Rev.end();
            if (It != Rev.end()) {
              std::size_t N = 0;
              for (const auto &Val : It->second) {
                if (N++ >= 8) {
                  llvm::errs() << "...";
                  break;
                }
                llvm::errs() << toStableString(Val) << " ";
              }
            }
            llvm::errs() << "\n";
          };
          llvm::errs() << "[frame-revmerge] decision frame-side="
                       << (LFrame ? "L" : (RFrame ? "R" : "none")) << "\n";
          Side("L", L);
          Side("R", R);
          if ((LFrame || RFrame) && FrameReverseMergeBacktrace) {
            void *Frames[40];
            const int Count = backtrace(Frames, 40);
            backtrace_symbols_fd(Frames, Count, 2);
          }
        }
        if (FrameReverseMergeDiag && FrameReverseSink) {
          std::string Extra = "frame_side=";
          Extra += LFrame ? "L" : (RFrame ? "R" : "none");
          Extra += FrameNoReverseMerge ? " guard=on" : " guard=off";
          binarysub::event_log(binarysub::EventSource::Frame,
                               "reverse-edge-decision", L, R, Extra);
        }
        if ((LFrame || RFrame) && FrameNoReverseMerge) {
          ++FrameReverseMergesRefused;
          return false;
        }
      }
    }
    // 20261021-187: per-function scope on the solver-side reverse-edge merge.
    // reverse-edge-rule has no function pair of its own (the two nodes can belong to different
    // owners), so match either side.  strict reuses the round-one evidence gate.
    if (mergeScopeSkipFor(MergeScopePolicy::ReverseEdge) ||
        mergeScopeStrictFor(MergeScopePolicy::ReverseEdge)) {
      const bool ScopeMatched =
          mergeScopeMatchesNode(LHS, MergeScopePolicy::ReverseEdge) ||
          mergeScopeMatchesNode(RHS, MergeScopePolicy::ReverseEdge);
      if (ScopeMatched) {
        if (mergeScopeSkipFor(MergeScopePolicy::ReverseEdge)) {
          ++MergeScopeSkips;
          return false;
        }
        ++MergeScopeStrictGates;
        const bool Allowed = roundOneMergeAllowed(LHS, RHS, /*Force=*/true);
        if (!Allowed) {
          ++MergeScopeStrictRefused;
        }
        return Allowed;
      }
    }
    return roundOneMergeAllowed(LHS, RHS);
  };
  // The bound-added and nested-rewrite hooks below rescan direct variable
  // neighbors whenever pointer/struct evidence changes. An existing direct
  // edge therefore needs no policy recheck until one of those hooks fires.
  if (!ListMode) {
    Context.mergePolicyRechecksOnEvidenceChange = true;
    Context.onVariableNonVarBoundAdded =
        [this](const SimpleType &Var, const SimpleType &Bound,
               binarysub::BoundPolarity Polarity,
               const binarysub::EnqueueMergeFn &EnqueueMerge)
        -> binarysub::expected<void, binarysub::Error> {
      if (Var) {
        StructEvidenceMemo.erase(Var.get());
      }
      return onVariableNonVarBoundAdded(Var, Bound, Polarity, EnqueueMerge);
    };
    Context.onVariableNestedBoundRewritten =
        [this](const SimpleType &User, const SimpleType &OldBound,
               const SimpleType &NewBound,
               const binarysub::EnqueueMergeFn &EnqueueMerge)
        -> binarysub::expected<void, binarysub::Error> {
      if (User) {
        StructEvidenceMemo.erase(User.get());
      }
      return onVariableNestedBoundRewritten(User, OldBound, NewBound,
                                            EnqueueMerge);
    };
  }
  Context.onVariableMerged = [this](const binarysub::MergeEvent &Event) {
    if (binarysub::env_flag("NOTDEC_MERGE_STATS")) {
      ++MergeOriginCounts[static_cast<int>(Event.origin)];
    }
    recordMergeJournalEvent(Event);
    if (Event.from) {
      StructEvidenceMemo.erase(Event.from.get());
    }
    if (Event.into) {
      StructEvidenceMemo.erase(Event.into.get());
    }
    if (Event.origin == binarysub::MergeOrigin::SameLevelVarVarHook) {
      ++LocalSubtypeReplaceBoundMergeEvents;
    } else if (Event.origin == binarysub::MergeOrigin::BoundEvidenceRescan) {
      ++LocalSubtypeAuxiliaryMergeEvents;
    }
    // NOTDEC_MERGE_AUDIT: log every variable merge with the IR values behind
    // both sides.  Answers "which pair of program values did this merge put in
    // one type variable", including solver-driven merges that never go through
    // a frontend policy (see microsub2/logs 68/69).
    //   =1 / =stderr / any other value  stderr only (historical behaviour)
    //   =eventlog                       the binarysub event sink, source=merge
    //   =both                           both
    //   =0 / =off                       disabled
    const MergeAuditMode AuditMode = mergeAuditMode();
    if (AuditMode != MergeAuditMode::Off) {
      auto DescribeValues = [this](const SimpleType &Ty) {
        std::string Values;
        if (Ty != nullptr) {
          if (auto It = V2N.rev().find(Ty); It != V2N.rev().end()) {
            for (std::size_t I = 0; I < It->second.size() && I < 8; ++I) {
              if (I != 0) {
                Values += ", ";
              }
              Values += toStableString(It->second[I]);
            }
            if (It->second.size() > 8) {
              Values += ", +" + std::to_string(It->second.size() - 8);
            }
          }
        }
        return Values;
      };
      auto DescribeOwner = [this](const SimpleType &Ty) {
        std::string Owner;
        if (Ty != nullptr) {
          if (auto *Function = getVariableOwningFunction(Ty)) {
            Owner = Function->getName().str();
          }
        }
        return Owner;
      };
      auto Describe = [&](const SimpleType &Ty) {
        std::string Text =
            Ty ? binarysub::debug_string(Ty) : std::string("<null>");
        if (Text.size() > 160) {
          Text.resize(160);
          Text += "...";
        }
        const std::string Owner = DescribeOwner(Ty);
        if (!Owner.empty()) {
          Text += " owner=" + Owner;
        }
        return Text + " values=[" + DescribeValues(Ty) + "]";
      };
      if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                       "big-class")) {
        auto Root = binarysub::resolve_variable(Event.into);
        auto *VS = Root ? Root->getAsVariableState() : nullptr;
        if (VS != nullptr && VS->upperBounds.size() >= 1000) {
          // Values whose resolved root is this class: these are the IR values
          // that were merged into it, so they map straight back to the source.
          std::vector<ExtValuePtr> Members;
          for (const auto &Ent : V2N.rev()) {
            if (binarysub::resolve_variable(Ent.first).get() == Root.get()) {
              Members.insert(Members.end(), Ent.second.begin(), Ent.second.end());
            }
          }
          // One event per class; the per-value detail is folded into extra and
          // capped, the overflow is marked "+N".
          constexpr std::size_t MemberCap = 60;
          std::string Extra = "ub=" + std::to_string(VS->upperBounds.size()) +
                              " values=" + std::to_string(Members.size()) +
                              " members=[";
          for (std::size_t I = 0; I < Members.size() && I < MemberCap; ++I) {
            if (I != 0) {
              Extra += ",";
            }
            Extra += toStableString(Members[I]);
            if (auto *O = getExtValueFunction(Members[I])) {
              Extra += "@" + O->getName().str();
            }
          }
          Extra += "]";
          if (Members.size() > MemberCap) {
            Extra += " +" + std::to_string(Members.size() - MemberCap);
          }
          binarysub::event_log(binarysub::EventSource::Frontend, "big-class",
                               Root, nullptr, Extra);
        }
      }
      if (AuditMode != MergeAuditMode::EventLog) {
        // origin= is the new name; reason= is kept as the legacy alias while
        // existing analysis scripts migrate.
        llvm::errs() << "[merge-audit] origin="
                     << std::string(binarysub::merge_origin_name(Event.origin))
                     << " reason="
                     << std::string(
                            binarysub::merge_origin_legacy_name(Event.origin))
                     << " from=" << Describe(Event.from)
                     << " into=" << Describe(Event.into) << "\n";
      }
      if (AuditMode != MergeAuditMode::Stderr) {
        // The sink already carries both ids and their full type text; the
        // extra column adds the IR values behind them and the owners.
        std::string Extra =
            "origin=" +
            std::string(binarysub::merge_origin_name(Event.origin)) +
            " reason=" +
            std::string(binarysub::merge_origin_legacy_name(Event.origin));
        Extra += " from_values=[" + DescribeValues(Event.from) + "]";
        Extra += " into_values=[" + DescribeValues(Event.into) + "]";
        const std::string FromOwner = DescribeOwner(Event.from);
        const std::string IntoOwner = DescribeOwner(Event.into);
        if (!FromOwner.empty()) {
          Extra += " from_owner=" + FromOwner;
        }
        if (!IntoOwner.empty()) {
          Extra += " into_owner=" + IntoOwner;
        }
        // The merge already happened, so resolve_variable() would map both
        // sides to the survivor.  Log the pre-merge ids instead.
        auto PreMergeId = [](const SimpleType &Ty) -> long {
          auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
          return Var != nullptr ? static_cast<long>(Var->id) : -1;
        };
        binarysub::event_log_with_identity(
            binarysub::EventSource::Merge, "merge", PreMergeId(Event.from),
            PreMergeId(Event.into), Event.from, Event.into, Extra);
      }
    }
    if (MergeEval) {
      MergeEval->observeVariableMerged(Event);
    }
  };
  Context.stats =
      ConstraintDiagEnabled ? &CurrentConstraintStats : nullptr;
  return HasHook;
}

void ConstraintsGenerator::configurePNDiffCallbacks() {
  PG.Policy = loadPNDiffPolicyConfig();
  PG.AllocateNodeId = []() { return ValueNamer::getId(); };
  PG.GetIntConstant = [this](PNIValue Val) {
    return getPNDiffIntConstantValue(getPNIExtValue(Val));
  };
  PG.MatchOffsetRange = [this](PNIValue Val) {
    return matchPNDiffOffsetRangeNoNegativeAccess(getPNIExtValue(Val));
  };
  PG.FormatValue = [this](PNIValue Val) {
    return toStableString(getPNIExtValue(Val));
  };
  PG.FormatInstruction = [](PNIInstruction Inst) {
    return formatPNDiffInstruction(Inst);
  };
  PG.OnUpdatePNType = [this](PNIValue Val) {
    onUpdatePNType(getPNIExtValue(Val));
  };
  PG.OnPtrAdd = [this](PNIValue Base, PNIValue Result, OffsetRange Off) {
    auto BaseValue = getPNIExtValue(Base);
    auto ResultValue = getPNIExtValue(Result);
    std::string Description = "ptradd:" + toStableString(BaseValue) + Off.str() +
                              "->" + toStableString(ResultValue);
    setAsPtrAdd(BaseValue, ResultValue, std::move(Off), Description);
  };
}

PNIValue ConstraintsGenerator::getPNIValue(const ExtValuePtr &Val) {
  auto It = PNDiffValueHandles.find(Val);
  if (It == PNDiffValueHandles.end()) {
    auto Inserted = PNDiffValueHandles.emplace(Val, nullptr).first;
    Inserted->second = std::make_unique<ExtValuePtr>(Inserted->first);
    It = Inserted;
  }
  return static_cast<PNIValue>(It->second.get());
}

const ExtValuePtr &ConstraintsGenerator::getPNIExtValue(PNIValue Val) const {
  assert(Val != nullptr);
  return *static_cast<const ExtValuePtr *>(Val);
}

PNTy ConstraintsGenerator::getPNILatticeType(const ExtValuePtr &Val) const {
  return retypd::makePNTyFromLLVMType(getType(Val), PointerSize);
}

PNINode *ConstraintsGenerator::getPNINodeOrNull(ExtValuePtr Val) {
  return PG.getPNIVarOrNull(getPNIValue(Val));
}

PNINode &ConstraintsGenerator::getPNINode(ExtValuePtr Val) {
  return PG.getPNIVar(getPNIValue(Val));
}

PNINode &ConstraintsGenerator::getOrInsertPNINode(ExtValuePtr Val) {
  return PG.getOrInsertPNINode(getPNIValue(Val), getPNILatticeType(Val));
}

void ConstraintsGenerator::remapPNINode(ExtValuePtr Val, ExtValuePtr Target) {
  PG.remapPNIVar(getPNIValue(Val), getPNIValue(Target));
}

void ConstraintsGenerator::unifyPNIValues(ExtValuePtr V1, ExtValuePtr V2) {
  PG.unifyVar(getPNIValue(V1), getPNIValue(V2));
}

SimpleType ConstraintsGenerator::createNode(ExtValuePtr Val) {
  // A value can legitimately be reached before its defining instruction is
  // visited: dominance does not imply textual block order, and canonicalisation
  // (PromotePass/SimplifyCFG, and the constants/globals pre-passes) can move a
  // definition into a block that is printed after one of its uses.  In that
  // case the use already materialised the value's node, which is the very node
  // this call is asking for, so reuse it instead of aborting.
  if (auto Existing = getNodeOrNull(Val); Existing != nullptr) {
    emitMappingTrace("create-reuse", Val, Existing);
    return Existing;
  }
  auto N = convertSimpleType(Val);
  auto It = V2N.insert(Val, N);
  if (!It.second) {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "createNode: Value already mapped to "
                 << It.first->second->str() << ", but now set to "
                 << toString(Val) << "\n";
    std::abort();
  }
  if (auto *VS = N->getAsVariableState()) {
    attachExternalValueHandle(N, Val);
    OriginalVariableSources[VS->id].insert(Val);
  }
  registerNodeValue(N, Val);
  if (MergeEval) {
    MergeEval->observeValueNode(Val, N);
  }
  emitMappingTrace("create", Val, N);
  getOrInsertPNINode(Val);
  if (std::get_if<ConstantAddr>(&Val)) {
    setPointer(Val);
  }
  return N;
}

SimpleType ConstraintsGenerator::addRemapType(ExtValuePtr Val,
                                              ExtValuePtr Target) {
  auto Ty = getNodeOrNull(Target);
  assert(Ty != nullptr);
  if (AccessOnlyOffsets && !sameExtValuePtr(Val, Target)) {
    // A cast or all-zero GEP says both values denote the same address; the
    // load/store may use either side, so record the alias in both directions.
    DeferredAlias[Val] = Target;
    DeferredAlias[Target] = Val;
  }
  auto N = getNodeOrNull(Val);
  if (N == Ty) {
    attachExternalValueHandle(Ty, Val);
    emitRemapTrace("remap-alias", Val, Target, Ty);
    remapPNINode(Val, Target);
    return N;
  }
  if (N != nullptr && N != Ty) {
    // The value already has a node of its own: it was materialised before its
    // defining instruction was visited (a use in an earlier-printed block, a
    // pre-pass, or a memory-object path), or an earlier cast already gave it
    // one.  The cast says the value denotes the same object as Target, so
    // connect the two nodes instead of overwriting the existing mapping --
    // constraints may already hang off it, and dropping them would lose type
    // evidence.  Two same-level variable nodes connected in both directions are
    // merged by the solver's reverse-edge rule, which is exactly the "same
    // object" relation this remap expresses.
    attachExternalValueHandle(N, Val);
    emitRemapTrace("remap-constrain", Val, Target, N);
    addSubtype(N, Ty);
    addSubtype(Ty, N);
    remapPNINode(Val, Target);
    return N;
  }
  auto It = V2N.insert(Val, Ty);
  if (!It.second) {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "setTypeVar: Value already mapped to "
                 << It.first->second->str() << ", but now set to "
                 << toString(Val) << "\n";
    std::abort();
  }
  attachExternalValueHandle(Ty, Val);
  emitRemapTrace("remap", Val, Target, Ty);
  if (MergeEval) {
    MergeEval->observeValueNode(Val, Ty);
  }
  remapPNINode(Val, Target);
  return It.first->second;
}

} // namespace notdec::mlsub
