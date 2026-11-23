
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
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

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

#include "ConstraintsGeneratorInternal.h"


namespace notdec::mlsub {

// 结构字段的合并证据与 round-one 策略：字段切片收集、跨函数/同函数指针证据、
// field-followup 合并、two-round 延迟合并，以及它们共用的布局重叠诊断。
//
// 从 ConstraintsGenerator.cpp 拆出来的：成员定义，跨 TU 只依赖类声明和
// resolveEventOwner/hasTypedPointerExternalValue（MLsubInternal.h）。

bool ConstraintsGenerator::hasStructPointerEvidenceInBound(
    SimpleType Bound) const {
  Bound = binarysub::resolve_variable(Bound);
  auto *Mem = Bound ? Bound->getAsTMemObject() : nullptr;
  if (Mem == nullptr) {
    return false;
  }
  for (const auto &[FieldName, FieldTy] : Mem->fields) {
    auto Offset = parseConstantFieldOffset(FieldName);
    if (!Offset || *Offset < 4) {
      continue;
    }
    if (collectMaxDirectFieldAccessSizeBytes(FieldTy).has_value()) {
      return true;
    }
  }
  return false;
}

bool ConstraintsGenerator::hasPointerLikeEvidenceBeforeNonVarBound(
    SimpleType Ty, binarysub::BoundPolarity Polarity) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  if (const auto *Val = getVariableExternalValue(Ty)) {
    if (hasTypedPointerExternalValue(*Val)) {
      return true;
    }
  }

  auto IsPointerLikeBound = [](SimpleType Bound) {
    Bound = binarysub::resolve_variable(Bound);
    return Bound && (Bound->getAsTMemObject() != nullptr ||
                     Bound->getAsTFunction() != nullptr);
  };
  auto HasEvidence = [&](const std::vector<SimpleType> &Bounds,
                         bool SkipLast) {
    const auto Limit =
        SkipLast && !Bounds.empty() ? Bounds.size() - 1 : Bounds.size();
    for (std::size_t I = 0; I < Limit; ++I) {
      if (IsPointerLikeBound(Bounds[I])) {
        return true;
      }
    }
    return false;
  };
  return HasEvidence(Var->lowerBounds,
                     Polarity == binarysub::BoundPolarity::Lower) ||
         HasEvidence(Var->upperBounds,
                     Polarity == binarysub::BoundPolarity::Upper);
}

bool ConstraintsGenerator::hasStructPointerEvidenceBeforeNonVarBound(
    SimpleType Ty, binarysub::BoundPolarity Polarity) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  auto HasEvidence = [&](const std::vector<SimpleType> &Bounds,
                         bool SkipLast) {
    const auto Limit =
        SkipLast && !Bounds.empty() ? Bounds.size() - 1 : Bounds.size();
    for (std::size_t I = 0; I < Limit; ++I) {
      if (hasStructPointerEvidenceInBound(Bounds[I])) {
        return true;
      }
    }
    return false;
  };
  return HasEvidence(Var->lowerBounds,
                     Polarity == binarysub::BoundPolarity::Lower) ||
         HasEvidence(Var->upperBounds,
                     Polarity == binarysub::BoundPolarity::Upper);
}

binarysub::expected<void, binarysub::Error>
ConstraintsGenerator::onVariableNonVarBoundAdded(
    SimpleType Var, SimpleType Bound, binarysub::BoundPolarity Polarity,
    const binarysub::EnqueueMergeFn &EnqueueMerge) const {
  Var = binarysub::resolve_variable(Var);
  auto *VarState = Var ? Var->getAsVariableState() : nullptr;
  if (VarState == nullptr || VarState->size != PointerSize ||
      Bound == nullptr || Bound->isVariableState()) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  // Diagnostic: NOTDEC_WATCH ids + site=hook also prints the non-variable bound
  // that made this variable's evidence upgrade (the trigger of the merge).
  if (binarysub::event_watch_enabled("hook") &&
      binarysub::event_watch_matches(static_cast<long>(VarState->id))) {
    std::string Text = binarysub::debug_string(Bound);
    if (Text.size() > 160) {
      Text.resize(160);
    }
    llvm::errs() << "[hook-trigger] var=vs#" << VarState->id
                 << " polarity="
                 << (Polarity == binarysub::BoundPolarity::Upper ? "upper"
                                                                 : "lower")
                 << " bound=" << Text << "\n";
  }

  // all-local is an opt-in diagnostic mode whose trigger behavior is kept
  // unchanged. The evidence transition gate is only for the pointer policies.
  const bool BoundCanAddPointerEvidence =
      Bound->getAsTMemObject() != nullptr || Bound->getAsTFunction() != nullptr;
  if (LocalSubtypeMode == LocalSubtypeMergeMode::AllLocal) {
    if (!hasPointerLikeEvidence(Var)) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    return queueLocalSubtypeMerges(Var, EnqueueMerge);
  }
  if (!BoundCanAddPointerEvidence) {
    return binarysub::expected<void, binarysub::Error>{};
  }

  // The callback runs after the new bound was appended. Compare against the
  // preceding vector contents by ignoring its just-appended tail entry. This
  // keeps the gate transaction-safe without storing policy state on nodes.
  const bool HadPointerEvidence =
      hasPointerLikeEvidenceBeforeNonVarBound(Var, Polarity);
  const bool PointerEvidenceUpgraded = !HadPointerEvidence;
  if (LocalSubtypeMode == LocalSubtypeMergeMode::Pointer) {
    if (!PointerEvidenceUpgraded) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    return queueLocalSubtypeMerges(Var, EnqueueMerge);
  }

  const bool HadStructEvidence =
      hasStructPointerEvidenceBeforeNonVarBound(Var, Polarity);
  const bool HasStructEvidence = hasStructPointerEvidence(Var);
  if (!PointerEvidenceUpgraded &&
      !(HasStructEvidence && !HadStructEvidence)) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  return queueLocalSubtypeMerges(Var, EnqueueMerge);
}

binarysub::expected<void, binarysub::Error>
ConstraintsGenerator::onVariableNestedBoundRewritten(
    SimpleType User, SimpleType OldBound, SimpleType NewBound,
    const binarysub::EnqueueMergeFn &EnqueueMerge) const {
  if (LocalSubtypeMode != LocalSubtypeMergeMode::StructPointer) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  User = binarysub::resolve_variable(User);
  auto *UserState = User ? User->getAsVariableState() : nullptr;
  if (UserState == nullptr || UserState->size != PointerSize) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  if (hasStructPointerEvidenceInBound(OldBound) ||
      !hasStructPointerEvidenceInBound(NewBound)) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  return queueLocalSubtypeMerges(User, EnqueueMerge);
}

std::optional<std::vector<ConstraintsGenerator::StructFieldSlice>>
ConstraintsGenerator::collectOneLevelStructFieldSlices(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return std::nullopt;
  }

  std::map<uint64_t, uint64_t> MaxSizeByOffset;
  auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
    for (const auto &Bound : Bounds) {
      auto ResolvedBound = binarysub::resolve_variable(Bound);
      auto *Mem = ResolvedBound ? ResolvedBound->getAsTMemObject() : nullptr;
      if (Mem == nullptr) {
        continue;
      }
      for (const auto &[FieldName, FieldTy] : Mem->fields) {
        auto Offset = parseConstantFieldOffset(FieldName);
        if (!Offset || *Offset < 4) {
          continue;
        }
        auto ResolvedFieldTy = binarysub::resolve_variable(FieldTy);
        if (!ResolvedFieldTy) {
          continue;
        }
        auto SizeBytes =
            collectMaxDirectFieldAccessSizeBytes(ResolvedFieldTy);
        if (!SizeBytes) {
          continue;
        }
        auto &CurrentMax = MaxSizeByOffset[*Offset];
        CurrentMax = std::max(CurrentMax, *SizeBytes);
      }
    }
  };

  CollectBounds(Var->lowerBounds);
  CollectBounds(Var->upperBounds);
  if (MaxSizeByOffset.empty()) {
    return std::nullopt;
  }
  std::vector<StructFieldSlice> Slices;
  Slices.reserve(MaxSizeByOffset.size());
  for (const auto &[Offset, SizeBytes] : MaxSizeByOffset) {
    Slices.push_back(StructFieldSlice{.Offset = Offset, .SizeBytes = SizeBytes});
  }
  return Slices;
}

std::optional<uint64_t>
ConstraintsGenerator::collectMaxDirectFieldAccessSizeBytes(
    SimpleType FieldAddrTy) const {
  uint64_t MaxBits = 0;
  auto CollectAccessSize = [&](SimpleType Ty) {
    Ty = binarysub::resolve_variable(Ty);
    if (!Ty) {
      return;
    }
    auto Consider = [&](const binarysub::AccessType *Access) {
      if (Access == nullptr || Access->Size == 0 || Access->Size % 8 != 0) {
        return;
      }
      MaxBits = std::max<uint64_t>(MaxBits, Access->Size);
    };
    Consider(Ty->getAsPtrLoad());
    Consider(Ty->getAsPtrStore());
  };

  FieldAddrTy = binarysub::resolve_variable(FieldAddrTy);
  CollectAccessSize(FieldAddrTy);

  auto *Var = FieldAddrTy ? FieldAddrTy->getAsVariableState() : nullptr;
  if (Var != nullptr) {
    auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
      for (const auto &Bound : Bounds) {
        CollectAccessSize(Bound);
      }
    };
    CollectBounds(Var->lowerBounds);
    CollectBounds(Var->upperBounds);
  }

  if (MaxBits == 0) {
    return std::nullopt;
  }
  return MaxBits / 8;
}

std::vector<SimpleType>
ConstraintsGenerator::collectDirectStructPointerAccessTargets(
    SimpleType FieldAddrTy) const {
  std::vector<SimpleType> Targets;
  std::set<const binarysub::TypeNode *> Seen;

  auto ConsiderAccess = [&](const binarysub::AccessType *Access) {
    if (Access == nullptr || Access->Size != PointerSize) {
      return;
    }
    auto Target = binarysub::resolve_variable(Access->to);
    auto *TargetVar = Target ? Target->getAsVariableState() : nullptr;
    if (TargetVar == nullptr || TargetVar->size != PointerSize) {
      return;
    }
    if (!hasStructPointerEvidence(Target)) {
      return;
    }
    if (Seen.insert(Target.get()).second) {
      Targets.push_back(Target);
    }
  };

  auto CollectAccesses = [&](SimpleType Ty) {
    Ty = binarysub::resolve_variable(Ty);
    if (!Ty) {
      return;
    }
    ConsiderAccess(Ty->getAsPtrLoad());
    ConsiderAccess(Ty->getAsPtrStore());
  };

  FieldAddrTy = binarysub::resolve_variable(FieldAddrTy);
  CollectAccesses(FieldAddrTy);

  auto *Var = FieldAddrTy ? FieldAddrTy->getAsVariableState() : nullptr;
  if (Var != nullptr) {
    for (const auto &Bound : Var->lowerBounds) {
      CollectAccesses(Bound);
    }
    for (const auto &Bound : Var->upperBounds) {
      CollectAccesses(Bound);
    }
  }

  return Targets;
}

std::map<uint64_t, std::vector<SimpleType>>
ConstraintsGenerator::collectOneLevelStructPtrFieldTargetGroups(
    SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return {};
  }

  std::map<uint64_t, std::vector<SimpleType>> TargetsByOffset;
  auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
    for (const auto &Bound : Bounds) {
      auto ResolvedBound = binarysub::resolve_variable(Bound);
      auto *Mem = ResolvedBound ? ResolvedBound->getAsTMemObject() : nullptr;
      if (Mem == nullptr) {
        continue;
      }
      for (const auto &[FieldName, FieldTy] : Mem->fields) {
        auto Offset = parseConstantFieldOffset(FieldName);
        if (!Offset || *Offset < 4) {
          continue;
        }
        auto Targets = collectDirectStructPointerAccessTargets(FieldTy);
        auto &Slot = TargetsByOffset[*Offset];
        for (const auto &Target : Targets) {
          auto Resolved = binarysub::resolve_variable(Target);
          if (!Resolved) {
            continue;
          }
          bool AlreadySeen =
              std::any_of(Slot.begin(), Slot.end(),
                          [&](const SimpleType &Existing) {
                            auto ExistingResolved =
                                binarysub::resolve_variable(Existing);
                            return ExistingResolved &&
                                   ExistingResolved.get() == Resolved.get();
                          });
          if (!AlreadySeen) {
            Slot.push_back(Resolved);
          }
        }
      }
    }
  };

  CollectBounds(Var->lowerBounds);
  CollectBounds(Var->upperBounds);
  for (auto &[_, Targets] : TargetsByOffset) {
    std::sort(Targets.begin(), Targets.end(),
              [](const SimpleType &LHS, const SimpleType &RHS) {
                auto L = binarysub::resolve_variable(LHS);
                auto R = binarysub::resolve_variable(RHS);
                auto *LV = L ? L->getAsVariableState() : nullptr;
                auto *RV = R ? R->getAsVariableState() : nullptr;
                if (LV != nullptr && RV != nullptr && LV->id != RV->id) {
                  return LV->id < RV->id;
                }
                return L.get() < R.get();
              });
  }
  return TargetsByOffset;
}

std::vector<ConstraintsGenerator::StructFieldFollowupMergeCandidate>
ConstraintsGenerator::collectStructPtrFieldFollowupMergeCandidatesForMergedOwner(
    SimpleType Owner) const {
  const bool MeasureSubphases =
      ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
  BottomUpPhaseStart CollectStart;
  if (MeasureSubphases) {
    CollectStart = startBottomUpPhase(/*Enabled=*/true);
  }
  std::vector<StructFieldFollowupMergeCandidate> Candidates;
  Owner = binarysub::resolve_variable(Owner);
  auto TargetGroups = collectOneLevelStructPtrFieldTargetGroups(Owner);
  std::set<std::tuple<const binarysub::TypeNode *,
                      const binarysub::TypeNode *, uint64_t>>
      Seen;

  for (const auto &[Offset, Targets] : TargetGroups) {
    if (Targets.size() < 2) {
      continue;
    }
    for (std::size_t I = 0; I < Targets.size(); ++I) {
      for (std::size_t J = I + 1; J < Targets.size(); ++J) {
        auto LHS = binarysub::resolve_variable(Targets[I]);
        auto RHS = binarysub::resolve_variable(Targets[J]);
        auto *LHSVar = LHS ? LHS->getAsVariableState() : nullptr;
        auto *RHSVar = RHS ? RHS->getAsVariableState() : nullptr;
        if (LHSVar == nullptr || RHSVar == nullptr || LHS.get() == RHS.get()) {
          continue;
        }
        if (LHSVar->level != RHSVar->level || LHSVar->size != RHSVar->size ||
            LHSVar->size != PointerSize) {
          continue;
        }
        if (!hasNonConflictingStructFieldSlices(LHS, RHS,
                                                /*RequireEvidence=*/true)) {
          continue;
        }

        auto FromTarget = LHSVar->id <= RHSVar->id ? RHS : LHS;
        auto IntoTarget = LHSVar->id <= RHSVar->id ? LHS : RHS;
        if (!Seen.insert({FromTarget.get(), IntoTarget.get(), Offset}).second) {
          continue;
        }
        Candidates.push_back(StructFieldFollowupMergeCandidate{
            .FromOwner = Owner,
            .IntoOwner = Owner,
            .Offset = Offset,
            .FromFieldTarget = FromTarget,
            .IntoFieldTarget = IntoTarget});
      }
    }
  }
  if (MeasureSubphases) {
    recordBottomUpSubphase(ActiveBottomUpTimingContext,
                           BottomUpSubstage::FieldFollowupCandidateCollect,
                           CollectStart, Candidates.size(),
                           ActiveBottomUpPostSummaryContext);
  }
  return Candidates;
}

std::size_t ConstraintsGenerator::applyStructPtrFieldFollowupMergePolicy() {
  std::size_t Merged = 0;
  // 20261021-187: per-function scope for field-followup.  The candidate carries the two
  // owner nodes; match either owner's function.
  const bool ScopeSkipFieldFollowup =
      mergeScopeSkipFor(MergeScopePolicy::FieldFollowup);
  while (true) {
    const bool MeasureSubphases =
        ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
    BottomUpPhaseStart ApplyStart;
    if (MeasureSubphases) {
      ApplyStart = startBottomUpPhase(/*Enabled=*/true);
    }
    bool Changed = false;
    std::set<std::tuple<const binarysub::TypeNode *,
                        const binarysub::TypeNode *, uint64_t>>
        Seen;
    // Follow-ups discovered by this pass's merges are collected here and
    // appended after the scan: the vector being iterated must not grow (that
    // reallocated it and left the loop reading freed candidates).  A successful
    // merge sets Changed, so the outer loop scans the new candidates next pass.
    std::vector<StructFieldFollowupMergeCandidate> NewCandidates;
    const std::size_t CandidateCount =
        StructFieldFollowupMergeCandidates.size();
    for (std::size_t CandidateIndex = 0; CandidateIndex < CandidateCount;
         ++CandidateIndex) {
      // Copy by value: the count is a snapshot of this pass, and the merge
      // below must not be able to invalidate the candidate being inspected.
      const StructFieldFollowupMergeCandidate Candidate =
          StructFieldFollowupMergeCandidates[CandidateIndex];
      auto FromTarget = binarysub::resolve_variable(Candidate.FromFieldTarget);
      auto IntoTarget = binarysub::resolve_variable(Candidate.IntoFieldTarget);
      auto *FromTargetVar =
          FromTarget ? FromTarget->getAsVariableState() : nullptr;
      auto *IntoTargetVar =
          IntoTarget ? IntoTarget->getAsVariableState() : nullptr;
      if (FromTargetVar == nullptr || IntoTargetVar == nullptr ||
          FromTarget.get() == IntoTarget.get()) {
        continue;
      }
      if (FromTargetVar->level != IntoTargetVar->level ||
          FromTargetVar->size != IntoTargetVar->size ||
          FromTargetVar->size != PointerSize) {
        continue;
      }
      if (!Seen.insert({FromTarget.get(), IntoTarget.get(), Candidate.Offset})
               .second) {
        continue;
      }
      if (ScopeSkipFieldFollowup &&
          (mergeScopeMatchesNode(Candidate.FromOwner,
                                 MergeScopePolicy::FieldFollowup) ||
           mergeScopeMatchesNode(Candidate.IntoOwner,
                                 MergeScopePolicy::FieldFollowup))) {
        ++MergeScopeSkips;
        continue;
      }
      if (!hasNonConflictingStructFieldSlices(FromTarget, IntoTarget,
                                              /*RequireEvidence=*/true)) {
        continue;
      }
      // The detail string is only consumed by the merge-policy trace; the apply
      // loop revisits every candidate after each successful merge, so rendering
      // two type graphs per visit is pure cost when no trace is being written.
      std::string Detail;
      if (TraceStream != nullptr) {
        Detail = "owner-from=";
        Detail += binarysub::debug_string(
            binarysub::resolve_variable(Candidate.FromOwner));
        Detail += " owner-into=";
        Detail += binarysub::debug_string(
            binarysub::resolve_variable(Candidate.IntoOwner));
        Detail += " offset=" + std::to_string(Candidate.Offset);
      }
      if (!tryMergeVariablesForPolicy("struct-field-followup", FromTarget,
                                      IntoTarget, Detail, NewCandidates)) {
        continue;
      }
      ++Merged;
      Changed = true;
      // Keep scanning instead of restarting from the first candidate after
      // every merge.  The candidate list of a large binary holds tens of
      // thousands of entries and the policy used to merge one pair per pass,
      // re-running the slice check and the resolution for every candidate each
      // time (measured on 520.omnetpp_r: 133M candidate visits for 7k merges).
      // Every visit resolves its two targets again, so a candidate whose
      // targets were just merged is skipped by the checks above, and the outer
      // while loop still repeats until a full pass merges nothing.  The
      // struct-ptr slot policy below uses the same shape for the same reason.
      continue;
    }
    StructFieldFollowupMergeCandidates.insert(
        StructFieldFollowupMergeCandidates.end(), NewCandidates.begin(),
        NewCandidates.end());
    if (MeasureSubphases) {
      recordBottomUpSubphase(ActiveBottomUpTimingContext,
                             BottomUpSubstage::FieldFollowupCandidateApply,
                             ApplyStart,
                             StructFieldFollowupMergeCandidates.size(),
                             ActiveBottomUpPostSummaryContext);
    }
    if (!Changed) {
      return Merged;
    }
  }
}

bool ConstraintsGenerator::hasNonConflictingStructFieldSlices(
    SimpleType LHS, SimpleType RHS, bool RequireEvidence) const {
  if (frameMergeVeto(LHS, RHS)) {
    return false;
  }
  return !explainStructFieldSliceCompatibilityFailure(LHS, RHS,
                                                      RequireEvidence)
              .has_value();
}

bool ConstraintsGenerator::roundOneMergeAllowed(SimpleType LHS,
                                                SimpleType RHS,
                                                bool Force) const {
  // Round two is the relaxation pass: never re-gate a deferred pair there.
  if (RoundTwoRecheck) {
    return true;
  }
  if (!Force && !TwoRoundMerge) {
    return true;
  }
  // Dynamic budget: once this generator has deferred N pairs, stop gating for
  // the rest of the run and let the remaining candidates take the single-round
  // policy.  The cost of the gate is the deferred set, not the binary size
  // (logs/20261027-01); the flag is permanent so later phases (the second
  // recheck and the field-followup merges) cannot refill the budget.  A
  // per-function split was tried and did not bound O2/csplit: its deferrals are
  // spread over many functions, so the total (not one function's count) is the
  // cost driver.
  if (!Force && TwoRoundBudgetExhausted) {
    return true;
  }
  if (!Force && TwoRoundDeferredBudget > 0 &&
      DeferredRoundOneMerges.size() >= TwoRoundDeferredBudget) {
    TwoRoundBudgetExhausted = true;
    TwoRoundBudgetExhaustedAt = DeferredRoundOneMerges.size();
    if (TwoRoundMergeDiag) {
      llvm::errs() << "[two-round] deferred-pair budget="
                   << TwoRoundDeferredBudget << " exhausted at "
                   << TwoRoundBudgetExhaustedAt
                   << " -> single-round policy for the rest\n";
    }
    return true;
  }
  auto Refuse = [&]() -> bool {
    deferRoundOneMergePair(LHS, RHS);
    return false;
  };
  LHS = binarysub::resolve_variable(LHS);
  RHS = binarysub::resolve_variable(RHS);
  auto Left = collectOneLevelStructFieldSlices(LHS);
  auto Right = collectOneLevelStructFieldSlices(RHS);
  if (!Left || !Right || Left->empty() || Right->empty()) {
    return Refuse();
  }
  auto L = *Left;
  auto R = *Right;
  std::sort(L.begin(), L.end());
  std::sort(R.begin(), R.end());
  // StructFieldSlice only defines operator<; compare with that ordering.
  auto SameSlice = [](const StructFieldSlice &A, const StructFieldSlice &B) {
    return !(A < B) && !(B < A);
  };
  if (L.size() != R.size() ||
      !std::equal(L.begin(), L.end(), R.begin(), SameSlice)) {
    return Refuse();
  }
  // Identical (offset,width) slices are not enough: two different objects can
  // share a layout.  Round one also requires the field targets to be the same
  // nodes, so only a merge whose evidence already agrees completely passes.
  auto LeftTargets = collectOneLevelStructPtrFieldTargetGroups(LHS);
  auto RightTargets = collectOneLevelStructPtrFieldTargetGroups(RHS);
  if (LeftTargets.size() != RightTargets.size()) {
    return Refuse();
  }
  for (const auto &[Offset, Targets] : LeftTargets) {
    auto It = RightTargets.find(Offset);
    if (It == RightTargets.end() || It->second.size() != Targets.size()) {
      return Refuse();
    }
    std::vector<const binarysub::TypeNode *> LeftNodes;
    std::vector<const binarysub::TypeNode *> RightNodes;
    for (const auto &Target : Targets) {
      LeftNodes.push_back(binarysub::resolve_variable(Target).get());
    }
    for (const auto &Target : It->second) {
      RightNodes.push_back(binarysub::resolve_variable(Target).get());
    }
    std::sort(LeftNodes.begin(), LeftNodes.end());
    std::sort(RightNodes.begin(), RightNodes.end());
    if (LeftNodes != RightNodes) {
      return Refuse();
    }
  }
  return true;
}

void ConstraintsGenerator::deferRoundOneMergePair(SimpleType LHS,
                                                  SimpleType RHS) const {
  ++RoundOneMergeRefused;
  // The list is walked once in round two; keep it bounded for pathological
  // inputs where almost every candidate is refused.
  constexpr std::size_t kMaxDeferredRoundOneMerges = 200000;
  if (DeferredRoundOneMerges.size() < kMaxDeferredRoundOneMerges) {
    DeferredRoundOneMerges.emplace_back(LHS, RHS);
  }
}

void ConstraintsGenerator::recheckDeferredRoundOneMerges() {
  if (DeferredRoundOneMerges.empty()) {
    return;
  }
  // NOTDEC_MERGE_SCOPE_MODE=strict forces the round-one gate for selected
  // functions even when the global two-round mode is off; those deferred pairs
  // still need the round-two relaxation once all evidence is in.
  const bool ScopeForcesRoundTwo =
      mergeScopeStrictFor(MergeScopePolicy::LocalSubtype) ||
      mergeScopeStrictFor(MergeScopePolicy::ReverseEdge);
  if (!TwoRoundMerge && !ScopeForcesRoundTwo) {
    return;
  }
  std::vector<std::pair<SimpleType, SimpleType>> Deferred;
  Deferred.swap(DeferredRoundOneMerges);
  std::size_t Accepted = 0;
  RoundTwoRecheck = true;
  for (const auto &[Left, Right] : Deferred) {
    auto LHS = binarysub::resolve_variable(Left);
    auto RHS = binarysub::resolve_variable(Right);
    auto *LHSVar = LHS ? LHS->getAsVariableState() : nullptr;
    auto *RHSVar = RHS ? RHS->getAsVariableState() : nullptr;
    if (LHSVar == nullptr || RHSVar == nullptr || LHS.get() == RHS.get()) {
      continue;
    }
    if (LHSVar->level != RHSVar->level || LHSVar->size != RHSVar->size) {
      continue;
    }
    ++RoundTwoMergeConsidered;
    if (!hasNonConflictingStructFieldSlices(LHS, RHS,
                                            /*RequireEvidence=*/true)) {
      continue;
    }
    auto From = LHSVar->id <= RHSVar->id ? RHS : LHS;
    auto Into = LHSVar->id <= RHSVar->id ? LHS : RHS;
    if (tryMergeVariablesForPolicy("two-round", From, Into,
                                   "round-one-deferred",
                                   StructFieldFollowupMergeCandidates)) {
      ++Accepted;
    }
  }
  RoundTwoRecheck = false;
  RoundTwoMergeAccepted += Accepted;
  if (TwoRoundMergeDiag) {
    llvm::errs() << "[two-round] refused-round-one=" << RoundOneMergeRefused
                 << " deferred=" << Deferred.size() << " accepted=" << Accepted
                 << " budget=" << TwoRoundDeferredBudget
                 << " budget-exhausted=" << (TwoRoundBudgetExhausted ? 1 : 0)
                 << "\n";
  }
}


std::string formatStructFieldSlicesForTrace(
    const std::optional<std::vector<ConstraintsGenerator::StructFieldSlice>>
        &Slices) {
  if (!Slices) {
    return "<none>";
  }
  std::ostringstream OS;
  OS << "[";
  for (std::size_t I = 0; I < Slices->size(); ++I) {
    if (I != 0) {
      OS << ",";
    }
    OS << "@" << (*Slices)[I].Offset << ":" << (*Slices)[I].SizeBytes;
  }
  OS << "]";
  return OS.str();
}

// Experiment switch (NOTDEC_LAYOUT_OVERLAP_MODE): which struct-field slice
// overlaps veto a merge between two pointer roots.
//   0: every overlapping pair of different slices is a conflict.
//   1: only partially overlapping pairs (neither range contains the other);
//      nested access views of the same bytes are allowed through.
//   2: never veto on overlap; the HType layout organises the views later.
//      两个访问视图落在同一批字节上是对同一对象的证据，不足以把两个类型节点
//      分开；分开只会让两侧都变浅（常见结果是 void*）。但放行所有重叠会让同一
//      批字节上的不同解释合并成一个大 union（见 log 52 的 §50.1 O3/split）。
//   3: like 1, but only for call-argument slot groups (see the callers).
//   4 (default): like 3, but nesting is allowed only for a byte-granular
//      (1-byte) view.  全库 A/B（log 52 §50）里 mode 4 在汇总 F1、precision、
//      per-case 均值三项上都优于 mode 0/2。
int layoutOverlapMode() {
  static const int Mode = [] {
    const char *Value = std::getenv("NOTDEC_LAYOUT_OVERLAP_MODE");
    return Value == nullptr ? 4 : std::atoi(Value);
  }();
  return Mode;
}

std::optional<std::string>
ConstraintsGenerator::explainStructFieldSliceCompatibilityFailure(
    SimpleType LHS, SimpleType RHS, bool RequireEvidence,
    int OverlapMode) const {
  int Mode = OverlapMode < 0 ? layoutOverlapMode() : OverlapMode;
  // 3 selects "relax only where the caller asked for it"; callers that did not
  // resolve it keep the strict rule.
  if (Mode == 3) {
    Mode = 0;
  }
  auto Left = collectOneLevelStructFieldSlices(LHS);
  auto Right = collectOneLevelStructFieldSlices(RHS);
  if (RequireEvidence && !Left && !Right) {
    return "missing-struct-evidence lhs=<none> rhs=<none>";
  }
  if (!Left || !Right) {
    return std::nullopt;
  }

  for (const auto &L : *Left) {
    for (const auto &R : *Right) {
      auto LEnd = L.Offset + L.SizeBytes;
      auto REnd = R.Offset + R.SizeBytes;
      bool Overlap = std::max(L.Offset, R.Offset) < std::min(LEnd, REnd);
      bool SameSlice = L.Offset == R.Offset && L.SizeBytes == R.SizeBytes;
      bool Nested = (L.Offset <= R.Offset && LEnd >= REnd) ||
                    (R.Offset <= L.Offset && REnd >= LEnd);
      bool Conflict = false;
      if (Overlap && !SameSlice) {
        switch (Mode) {
        case 2:
          Conflict = false;
          break;
        case 1:
          Conflict = !Nested;
          break;
        case 4:
          // Only a byte-granular view may sit inside a wider access; two wider
          // views that disagree about the same bytes stay a conflict.
          Conflict = !(Nested && std::min(L.SizeBytes, R.SizeBytes) == 1);
          break;
        default:
          Conflict = true;
          break;
        }
      }
      if (Conflict) {
        std::ostringstream OS;
        OS << "overlap-conflict lhs=@" << L.Offset << ":" << L.SizeBytes
           << " rhs=@" << R.Offset << ":" << R.SizeBytes
           << " lhs-slices=" << formatStructFieldSlicesForTrace(Left)
           << " rhs-slices=" << formatStructFieldSlicesForTrace(Right);
        return OS.str();
      }
    }
  }
  return std::nullopt;
}

bool ConstraintsGenerator::hasStructPointerEvidence(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  auto It = StructEvidenceMemo.find(Ty.get());
  if (It != StructEvidenceMemo.end()) {
    return It->second;
  }

  // This query only needs existence. Avoid constructing the complete offset map
  // used by layout conflict checks, especially for large propagated records.
  bool Result = false;
  for (const auto &Bound : Var->lowerBounds) {
    if (hasStructPointerEvidenceInBound(Bound)) {
      Result = true;
      break;
    }
  }
  if (!Result) {
    for (const auto &Bound : Var->upperBounds) {
      if (hasStructPointerEvidenceInBound(Bound)) {
        Result = true;
        break;
      }
    }
  }
  StructEvidenceMemo.emplace(Ty.get(), Result);
  return Result;
}

bool ConstraintsGenerator::hasPointerLikeEvidence(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }

  if (const auto *Val = getVariableExternalValue(Ty)) {
    if (hasTypedPointerExternalValue(*Val)) {
      return true;
    }
  }

  // Keep this shallow.  The same-function policy only needs to reject ordinary
  // pointer-sized integers; struct evidence is checked by the caller.
  auto IsPointerLikeBound = [](SimpleType Bound) {
    Bound = binarysub::resolve_variable(Bound);
    return Bound && (Bound->getAsTMemObject() != nullptr ||
                     Bound->getAsTFunction() != nullptr);
  };

  for (const auto &Lower : Var->lowerBounds) {
    if (IsPointerLikeBound(Lower)) {
      return true;
    }
  }
  for (const auto &Upper : Var->upperBounds) {
    if (IsPointerLikeBound(Upper)) {
      return true;
    }
  }
  return false;
}

} // namespace notdec::mlsub
