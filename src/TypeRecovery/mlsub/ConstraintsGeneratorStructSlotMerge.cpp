// Call-slot and struct-pointer merge policies over the recovered graph.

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

#include "ConstraintsGeneratorInternal.h"


namespace notdec::mlsub {

// struct pointer slot / load-store 合并策略：同访问类型候选收集、load/store
// 耦合、slot 合并应用。
//
// 从 ConstraintsGeneratorMerge.cpp 拆出来的：这一段不依赖 call-slot 侧的
// static 辅助（format*/applyTransactionalCallSlotMergePolicy 等）。

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameAccessKindMergeCandidates(
    bool CollectLoads) const {
  std::vector<StructPtrSlotMergeCandidate> Candidates;
  std::set<std::tuple<const binarysub::TypeNode *, const binarysub::TypeNode *,
                      const binarysub::TypeNode *, unsigned>>
      Seen;

  // hasStructPointerEvidence 会全量走目标的 bound/field 证据；同一目标在
  // 收集过程中不会变化（合并只发生在收集之后的候选循环里），成员级
  // StructEvidenceMemo 直接提供每变量一次的 memo（无 merge 则无失效）。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };

  for (const auto &[_, Node] : V2N) {
    auto Ptr = binarysub::resolve_variable(Node);
    auto *PtrVar = Ptr ? Ptr->getAsVariableState() : nullptr;
    if (PtrVar == nullptr) {
      continue;
    }

    // 同一变量的 upperBounds 里同一访问目标常出现很多份 bound，直接按 bound
    // 两两配对是 B^2；大输入（redis 数千 bound/变量）因此卡死。先解析并按
    // (目标, 访问大小) 去重，只对不同目标配对。候选集合与旧实现一致：旧实现
    // 本来就用 Seen 按解析后的目标对去重，且同目标对会被跳过。
    std::vector<std::pair<SimpleType, unsigned>> Targets;
    auto AddTarget = [&](SimpleType Target, unsigned Size) {
      Target = binarysub::resolve_variable(Target);
      if (Target && Target->getAsVariableState() != nullptr) {
        Targets.push_back({Target, Size});
      }
    };
    for (const auto &Bound : PtrVar->upperBounds) {
      if (CollectLoads) {
        auto *Load = Bound ? Bound->getAsPtrLoad() : nullptr;
        if (Load != nullptr) {
          AddTarget(Load->to, Load->Size);
        }
      } else {
        auto *Store = Bound ? Bound->getAsPtrStore() : nullptr;
        if (Store != nullptr) {
          AddTarget(Store->to, Store->Size);
        }
      }
    }
    std::sort(Targets.begin(), Targets.end(),
              [](const auto &Lhs, const auto &Rhs) {
                if (Lhs.first.get() != Rhs.first.get()) {
                  return Lhs.first.get() < Rhs.first.get();
                }
                return Lhs.second < Rhs.second;
              });
    Targets.erase(
        std::unique(Targets.begin(), Targets.end(),
                    [](const auto &Lhs, const auto &Rhs) {
                      return Lhs.first.get() == Rhs.first.get() &&
                             Lhs.second == Rhs.second;
                    }),
        Targets.end());

    for (std::size_t I = 0; I < Targets.size(); ++I) {
      for (std::size_t J = I + 1; J < Targets.size(); ++J) {
        if (Targets[I].second != Targets[J].second) {
          continue;
        }
        auto FirstTarget = Targets[I].first;
        auto SecondTarget = Targets[J].first;
        auto *FirstVar =
            FirstTarget ? FirstTarget->getAsVariableState() : nullptr;
        auto *SecondVar =
            SecondTarget ? SecondTarget->getAsVariableState() : nullptr;
        if (FirstVar == nullptr || SecondVar == nullptr ||
            FirstTarget.get() == SecondTarget.get()) {
          continue;
        }
        if (FirstVar->level != SecondVar->level ||
            FirstVar->size != SecondVar->size ||
            FirstVar->size != PointerSize) {
          continue;
        }
        if (!HasStructEvidence(FirstTarget) ||
            !HasStructEvidence(SecondTarget)) {
          continue;
        }

        const auto *First = FirstTarget.get();
        const auto *Second = SecondTarget.get();
        if (Second < First) {
          std::swap(First, Second);
        }
        auto Key = std::make_tuple(Ptr.get(), First, Second,
                                   Targets[I].second);
        if (!Seen.insert(Key).second) {
          continue;
        }
        Candidates.push_back(StructPtrSlotMergeCandidate{
            .Pointer = Ptr,
            .FromTarget = FirstTarget,
            .IntoTarget = SecondTarget,
            .AccessSize = Targets[I].second});
      }
    }
  }

  return Candidates;
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameLoadMergeCandidates() const {
  return collectStructPtrSameAccessKindMergeCandidates(/*CollectLoads=*/true);
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameStoreMergeCandidates() const {
  return collectStructPtrSameAccessKindMergeCandidates(/*CollectLoads=*/false);
}

// Ablation switch NOTDEC_MEM_NO_STORE_TO_LOAD=1: the library drops the
// store->load subtype edge at this setting (storeToLoadFlowEnabled in
// binarysub/src/binarysub-core.cpp).  The same setting must drop the
// merge-level read/write coupling too, otherwise the load target and the store
// target of one pointer variable are still unified into one type variable.
// Only the exact string "1" disables the flow; unset keeps the default.
static bool storeToLoadFlowDisabled() {
  static const bool Disabled =
      binarysub::env_flag("NOTDEC_MEM_NO_STORE_TO_LOAD");
  return Disabled;
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrLoadStoreMergeCandidates() const {
  if (storeToLoadFlowDisabled()) {
    return {};
  }
  std::vector<StructPtrSlotMergeCandidate> Candidates;
  std::set<std::tuple<const binarysub::TypeNode *, const binarysub::TypeNode *,
                      const binarysub::TypeNode *, unsigned>>
      Seen;

  // 同 collectStructPtrSameAccessKindMergeCandidates：load×store 候选对是
  // B^2 的，evidence 由成员级 StructEvidenceMemo 提供每变量一次 memo。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };

  for (const auto &[_, Node] : V2N) {
    auto Ptr = binarysub::resolve_variable(Node);
    auto *PtrVar = Ptr ? Ptr->getAsVariableState() : nullptr;
    if (PtrVar == nullptr) {
      continue;
    }

    // 同 collectStructPtrSameAccessKindMergeCandidates：load×store 是 B^2，
    // 先按 (解析后目标, 大小) 去重再配对，候选集合与旧实现一致。
    std::vector<std::pair<SimpleType, unsigned>> LoadTargets;
    std::vector<std::pair<SimpleType, unsigned>> StoreTargets;
    auto AddTarget = [](std::vector<std::pair<SimpleType, unsigned>> &Out,
                        SimpleType Target, unsigned Size) {
      Target = binarysub::resolve_variable(Target);
      if (Target && Target->getAsVariableState() != nullptr) {
        Out.push_back({Target, Size});
      }
    };
    for (const auto &LoadBound : PtrVar->upperBounds) {
      auto *Load = LoadBound ? LoadBound->getAsPtrLoad() : nullptr;
      if (Load != nullptr) {
        AddTarget(LoadTargets, Load->to, Load->Size);
      }
    }
    for (const auto &StoreBound : PtrVar->upperBounds) {
      auto *Store = StoreBound ? StoreBound->getAsPtrStore() : nullptr;
      if (Store != nullptr) {
        AddTarget(StoreTargets, Store->to, Store->Size);
      }
    }
    auto DedupeTargets =
        [](std::vector<std::pair<SimpleType, unsigned>> &Targets) {
          std::sort(Targets.begin(), Targets.end(),
                    [](const auto &Lhs, const auto &Rhs) {
                      if (Lhs.first.get() != Rhs.first.get()) {
                        return Lhs.first.get() < Rhs.first.get();
                      }
                      return Lhs.second < Rhs.second;
                    });
          Targets.erase(
              std::unique(Targets.begin(), Targets.end(),
                          [](const auto &Lhs, const auto &Rhs) {
                            return Lhs.first.get() == Rhs.first.get() &&
                                   Lhs.second == Rhs.second;
                          }),
              Targets.end());
        };
    DedupeTargets(LoadTargets);
    DedupeTargets(StoreTargets);

    for (const auto &[LoadTarget, LoadSize] : LoadTargets) {
      for (const auto &[StoreTarget, StoreSize] : StoreTargets) {
        if (LoadSize != StoreSize) {
          continue;
        }
        auto *LoadVar = LoadTarget ? LoadTarget->getAsVariableState() : nullptr;
        auto *StoreVar =
            StoreTarget ? StoreTarget->getAsVariableState() : nullptr;
        if (LoadVar == nullptr || StoreVar == nullptr ||
            LoadTarget.get() == StoreTarget.get()) {
          continue;
        }
        if (LoadVar->level != StoreVar->level ||
            LoadVar->size != StoreVar->size || LoadVar->size != PointerSize) {
          continue;
        }
        if (!HasStructEvidence(LoadTarget) ||
            !HasStructEvidence(StoreTarget)) {
          continue;
        }

        const auto *First = LoadTarget.get();
        const auto *Second = StoreTarget.get();
        if (Second < First) {
          std::swap(First, Second);
        }
        auto Key = std::make_tuple(Ptr.get(), First, Second, LoadSize);
        if (!Seen.insert(Key).second) {
          continue;
        }
        Candidates.push_back(StructPtrSlotMergeCandidate{
            .Pointer = Ptr,
            .FromTarget = LoadTarget,
            .IntoTarget = StoreTarget,
            .AccessSize = LoadSize});
      }
    }
  }

  return Candidates;
}

std::size_t
ConstraintsGenerator::applyStructPtrSlotMergeCandidates(llvm::StringRef Policy) {
  std::size_t Merged = 0;
  // 候选循环里每对都要重新确认 evidence；同一轮内合并发生前目标状态不变，
  // 按变量 memo。合并只会向目标变量增加 bound（evidence 单调：true 永不翻
  // false，false 可能翻 true），所以每次成功合并只需要失效 Into 和所有
  // false 条目，true 条目可以一直复用；全清会让每合并一对就把所有变量的
  // 证据全量重算（redis 31 万候选的 load-load 轮次因此数分钟无进展）。
  // evidence 只随 merge 把 From 的 ptrLoad/ptrStore bound 转移给 Into
  // 而变化（onVariableMerged 已精确失效 From/Into），循环里直接走成员
  // 级 memo，不需要每轮维护局部缓存，也避免了旧实现每合并一对就清空
  // 全部 false 缓存导致剩余候选全量重算（redis 32 万候选轮次卡死）。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };
  // 20261021-187: per-function scope for load-store-slot (microsub2 leaves it off by
  // default).  Match either target's owner.
  const bool ScopeSkipLoadStore =
      mergeScopeSkipFor(MergeScopePolicy::LoadStore);
  while (true) {
    const bool MeasureSubphases =
        ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
    BottomUpPhaseStart CollectStart;
    if (MeasureSubphases) {
      CollectStart = startBottomUpPhase(/*Enabled=*/true);
    }
    bool Changed = false;
    const bool SlotMergeDiag = binarysub::env_flag("NOTDEC_SLOT_MERGE_DIAG");
    auto SlotMergeDiagStart = std::chrono::steady_clock::now();
    auto SlotMergeDiagCollect = SlotMergeDiagStart;
    auto SlotMergeDiagElapsedMs = [](std::chrono::steady_clock::time_point From) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - From)
          .count();
    };
    std::vector<StructPtrSlotMergeCandidate> Candidates;
    if (Policy == "load-load-struct-ptr") {
      Candidates = collectStructPtrSameLoadMergeCandidates();
    } else if (Policy == "store-store-struct-ptr") {
      Candidates = collectStructPtrSameStoreMergeCandidates();
    } else {
      Candidates = collectStructPtrLoadStoreMergeCandidates();
    }
    if (MeasureSubphases) {
      recordBottomUpSubphase(
          ActiveBottomUpTimingContext,
          BottomUpSubstage::StructSlotCandidateCollect, CollectStart,
          Candidates.size(), ActiveBottomUpPostSummaryContext);
    }
    if (SlotMergeDiag) {
      llvm::errs() << "[slot-merge] " << Policy.str()
                   << " round collect_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagStart)
                   << " candidates=" << Candidates.size()
                   << " merged_so_far=" << Merged << "\n";
    }
    SlotMergeDiagCollect = std::chrono::steady_clock::now();
    BottomUpPhaseStart ApplyStart;
    if (MeasureSubphases) {
      ApplyStart = startBottomUpPhase(/*Enabled=*/true);
    }

    for (const auto &Candidate : Candidates) {
      auto FirstTarget = binarysub::resolve_variable(Candidate.FromTarget);
      auto SecondTarget = binarysub::resolve_variable(Candidate.IntoTarget);
      auto *FirstVar =
          FirstTarget ? FirstTarget->getAsVariableState() : nullptr;
      auto *SecondVar =
          SecondTarget ? SecondTarget->getAsVariableState() : nullptr;
      if (FirstVar == nullptr || SecondVar == nullptr ||
          FirstTarget.get() == SecondTarget.get()) {
        continue;
      }
      if (FirstVar->level != SecondVar->level ||
          FirstVar->size != SecondVar->size || FirstVar->size != PointerSize) {
        continue;
      }
      if (!HasStructEvidence(FirstTarget) ||
          !HasStructEvidence(SecondTarget)) {
        continue;
      }
      if (ScopeSkipLoadStore &&
          (mergeScopeMatchesNode(FirstTarget, MergeScopePolicy::LoadStore) ||
           mergeScopeMatchesNode(SecondTarget, MergeScopePolicy::LoadStore))) {
        ++MergeScopeSkips;
        continue;
      }

      auto From = FirstVar->id <= SecondVar->id ? SecondTarget : FirstTarget;
      auto Into = FirstVar->id <= SecondVar->id ? FirstTarget : SecondTarget;
      std::string Detail;
      if (TraceStream != nullptr) {
        Detail = "ptr=";
        Detail += binarysub::debug_string(Candidate.Pointer);
        Detail += " size=" + std::to_string(Candidate.AccessSize);
      }
      if (!tryMergeVariablesForPolicy(Policy, From, Into, Detail,
                                      StructFieldFollowupMergeCandidates)) {
        continue;
      }

      ++Merged;
      Changed = true;
      // 成员级 StructEvidenceMemo 已由 onVariableMerged 精确失效
      // (From, Into)；这里的局部快照缓存已删除，避免全清 false。
      // 一轮内尽量合并所有候选（break 会导致每合并一对就全量重收集，
      // tmux/redis 这类大输入的 merge policy 因此卡数小时）；失效的
      // 候选会在检查里被跳过，新出现的候选由外层 while 下一轮处理。
      continue;
    }
    if (MeasureSubphases) {
      recordBottomUpSubphase(
          ActiveBottomUpTimingContext,
          BottomUpSubstage::StructSlotCandidateApply, ApplyStart,
          Candidates.size(), ActiveBottomUpPostSummaryContext);
    }
    if (!Changed) {
      if (SlotMergeDiag) {
        llvm::errs() << "[slot-merge] " << Policy.str()
                     << " round loop_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagCollect)
                     << " merged=" << Merged << " done\n";
      }
      return Merged;
    }
    if (SlotMergeDiag) {
      llvm::errs() << "[slot-merge] " << Policy.str()
                   << " round loop_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagCollect)
                   << " merged=" << Merged << "\n";
    }
  }
}

std::size_t ConstraintsGenerator::applyStructPtrLoadStoreMergePolicy() {
  std::size_t Merged = 0;
  Merged += applyStructPtrSlotMergeCandidates("load-load-struct-ptr");
  Merged += applyStructPtrSlotMergeCandidates("store-store-struct-ptr");
  Merged += applyStructPtrSlotMergeCandidates("load-store-struct-ptr");
  return Merged;
}

} // namespace notdec::mlsub
