#ifndef _NOTDEC_CONSTRAINTS_GENERATOR_TYPES_H_
#define _NOTDEC_CONSTRAINTS_GENERATOR_TYPES_H_

// ConstraintsGenerator 内部的数据类型：合并候选、deferred 记录、journal 条目、
// PNDiff 决策快照。这些结构只有数据（或 inline 比较），不依赖 generator 的
// 其它成员，因此从 const-generator 头里拆出来单独放，让合并/报告相关的 TU
// 只依赖这个较小的头。
//
// 头文件里通过 `using X = ::notdec::mlsub::X;` 在类内保留原来的嵌套名字，
// `ConstraintsGenerator::X` 的引用方式不变。

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>

#include "binarysub/binarysub-core.h"
#include "notdec-backends/Core/ExtValuePtr.h"
#include "TypeRecovery/mlsub/MergeList.h"
#include "TypeRecovery/mlsub/Types.h"

namespace notdec::mlsub {

using binarysub::SimpleType;

struct DeferredCallConstraint {
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    SimpleType SubtypeLHS = nullptr;
    SimpleType ActualFunc = nullptr;
    SimpleType FormalFunc = nullptr;
  };


struct ReturnValueMergeCandidate {
    llvm::ReturnInst *Return = nullptr;
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    SimpleType Operand = nullptr;
    SimpleType FunctionReturn = nullptr;
  };


struct DeferredPtrAdd {
    ExtValuePtr Base;
    ExtValuePtr Result;
    OffsetRange Off;
    std::string Origin;
  };


struct StructPtrSlotMergeCandidate {
    SimpleType Pointer;
    SimpleType FromTarget;
    SimpleType IntoTarget;
    unsigned AccessSize = 0;
  };


struct StructFieldSlice {
    uint64_t Offset = 0;
    uint64_t SizeBytes = 0;
    bool operator<(const StructFieldSlice &Other) const {
      return std::tie(Offset, SizeBytes) <
             std::tie(Other.Offset, Other.SizeBytes);
    }
  };


struct StructFieldFollowupMergeCandidate {
    SimpleType FromOwner = nullptr;
    SimpleType IntoOwner = nullptr;
    uint64_t Offset = 0;
    SimpleType FromFieldTarget = nullptr;
    SimpleType IntoFieldTarget = nullptr;
  };


struct CallArgStructPtrMergeCandidate {
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    unsigned ArgIndex = 0;
    SimpleType ActualArg = nullptr;
    SimpleType FormalArg = nullptr;
  };


struct CallSlotMergeDecision {
    std::uint64_t TransactionId = 0;
    std::string Target;
    std::string Policy;
    std::string Decision;
    std::string Reason;
    std::string Formal;
    std::size_t TouchedNodes = 0;
    std::vector<std::string> Entries;
    std::vector<std::string> Roots;
    std::vector<std::string> RecursiveMerges;
  };


struct MergeJournalEntry {
    SimpleType From;
    SimpleType Into;
    binarysub::MergeOrigin Origin = binarysub::MergeOrigin::HostMergeCall;
  };


struct ListMergeGroupState {
    SimpleType Representative = nullptr;
    std::size_t ResolvedMembers = 0;
  };


struct InstantiationProvenance {
  std::map<MergeListMember, const binarysub::TypeNode *> ByRef;
  std::map<const binarysub::TypeNode *, std::vector<MergeListMember>> ByNode;
  std::size_t Collisions = 0;
};


} // namespace notdec::mlsub

#endif
