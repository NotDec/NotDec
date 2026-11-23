#ifndef _NOTDEC_CALL_SLOT_MERGE_H_
#define _NOTDEC_CALL_SLOT_MERGE_H_

// Call-slot 合并的中间数据结构：一次调用点合并事务里的 entry/group/plan，
// 以及事务提交前暂存的 PNDiff 统一与回滚效果。
//
// 这些类型同时被 call-slot 合并实现（ConstraintsGeneratorCallSlotMerge.cpp）
// 和 call-interface 策略（ConstraintsGeneratorMerge.cpp）使用，因此从 .cpp
// 提到这里，两个 TU 共享同一份定义。

#include <limits>
#include <set>
#include <string>
#include <vector>

#include <llvm/IR/Function.h>

#include "binarysub/binarysub-core.h"
#include "binarysub/binarysub.h"

namespace notdec::mlsub {

class ConstraintsGenerator;

using binarysub::SimpleType;

struct CallSlotMergeEntry {
  llvm::Function *Target = nullptr;
  std::string Slot;
  std::string Policy;
  SimpleType Actual = nullptr;
  SimpleType Formal = nullptr;
  std::string Detail;
  bool RequireStructEvidence = false;
};

struct CallSlotMergeGroup {
  llvm::Function *Target = nullptr;
  SimpleType Formal = nullptr;
  std::set<std::string> Slots;
  std::set<std::string> Policies;
  std::vector<CallSlotMergeEntry> Entries;
};

struct CallFunctionMergePlan {
  llvm::Function *Target = nullptr;
  std::size_t FirstEntryOrder = std::numeric_limits<std::size_t>::max();
  std::size_t FirstArgOrder = std::numeric_limits<std::size_t>::max();
  std::vector<CallSlotMergeGroup> Groups;
};

// Formal labels are collected before any function transaction starts. The raw
// node is kept so resolving it later follows committed merges and lets a later
// transaction see formal-slot identities inherited from earlier propagation.
struct CallFormalSlotLabel {
  SimpleType Formal = nullptr;
  std::string Label;
};

struct CallSlotMergeRoot {
  SimpleType Type = nullptr;
  // ReturnInst operands keep their historical unconditional equality with the
  // function-return root. Cross-call members only merge when the group has
  // struct evidence.
  bool MergeWithoutStructEvidence = false;
};

// A prepared group keeps the exact pre-transaction evidence used for both the
// decision and the debug file. RootActions is filled while the transaction runs
// but the snapshots themselves never change after the checkpoint starts.
struct PreparedCallSlotMergeGroup {
  CallSlotMergeGroup *Group = nullptr;
  std::vector<CallSlotMergeRoot> Roots;
  std::vector<std::string> EntrySnapshots;
  std::vector<std::string> RootSnapshots;
  std::vector<std::string> RootActions;
  std::string FormalSnapshot;
  bool HasStructEvidence = false;
  std::optional<std::string> Failure;
  std::optional<std::string> SkipReason;
};

struct PendingCallPolicyMerge {
  std::string Policy;
  SimpleType From = nullptr;
  SimpleType Into = nullptr;
  std::string Detail;
  std::vector<ExtValuePtr> MovedValues;
};

// PNDiff must be updated only after a transaction commits, but its value sets
// must be captured before SimpleType roots and V2N keys are changed.
struct PendingPNDiffUnify {
  SimpleType Lhs = nullptr;
  SimpleType Rhs = nullptr;
  std::vector<ExtValuePtr> LeftValues;
  std::vector<ExtValuePtr> RightValues;
};

struct PendingCallMergeEffects {
  std::vector<PendingCallPolicyMerge> PolicyMerges;
  std::vector<PendingPNDiffUnify> PNDiffUnifies;
  std::vector<std::string> MergeAttempts;
};

// 入口与两个格式化辅助：定义在 ConstraintsGeneratorCallSlotMerge.cpp。
std::size_t applyTransactionalCallSlotMergePolicy(
    ConstraintsGenerator &CG, std::vector<CallSlotMergeEntry> Entries);
std::string formatSimpleTypeForTrace(binarysub::SimpleType Ty);
std::string formatCallSlotRootSnapshot(ConstraintsGenerator &CG,
                                       binarysub::SimpleType Ty);

} // namespace notdec::mlsub

#endif
