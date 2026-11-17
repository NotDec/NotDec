#ifndef _NOTDEC_EVM_GUARD_CHECKED_BOUNDS_MATCHERS_INTERNAL_H_
#define _NOTDEC_EVM_GUARD_CHECKED_BOUNDS_MATCHERS_INTERNAL_H_

// Matcher helpers shared between the checked-bounds matcher translation units.
// The public entry point (detail::matchCheckedBoundsGuard) stays declared in
// Passes/evm/support/PatternHelpers.h; everything here is internal to the
// matcher split.

#include "Passes/evm/support/PatternHelpers.h"

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Value.h>
#include <optional>

// Internal matcher header: the LLVM namespace qualification is the same as in
// the implementation files, which all use `using namespace llvm`.
using namespace llvm;

namespace notdec::passes::evm::detail {

// A guard condition normalized so the panic branch is the "failure" side: the
// compare and its predicate, with zext/trunc/not folded away.
struct NormalizedCondition {
  ICmpInst *Cmp = nullptr;
  ICmpInst::Predicate Predicate;
};

bool binaryOpHasOperand(BinaryOperator *Op, Value *V);

BinaryOperator *findBinaryOpInBlock(BasicBlock *BB, Instruction::BinaryOps Opcode, Value *LHS, Value *RHS);

BinaryOperator *findCheckedStepResult(BasicBlock *SuccessBlock, Instruction *GuardInst, Value *Input, Value *Step);

BinaryOperator *findCommutativeBinaryOpInBlock(BasicBlock *BB, Instruction::BinaryOps Opcode, Value *LHS, Value *RHS);

Value *findMemoryAllocationShift(BasicBlock *BB, Value *Length);

CallBase *findPanicRevertOnLinearPath(BasicBlock *BB, SmallPtrSetImpl<BasicBlock *> &Seen, unsigned Depth = 4);

CallBase *findPanicRevertOnLinearPath(BasicBlock *BB);

StringRef getCheckedBoundsKindForPanicCode(uint64_t Code);

std::optional<SolidityRevertMatch> getPanicRevertFromMetadata(CallBase &Revert);

bool isMemoryAllocationShift(Value *V, Value *Length);

bool isShiftLeft255One(Value *V);

std::optional<CheckedBoundsMatch> matchArrayBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

Value *matchBitwiseNot(Value *V);

std::optional<CheckedBoundsMatch> matchCheckedArithmetic(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchCheckedConstSubLimitGuard(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchCheckedMulGuard(Value *BranchCondition, bool FailureWhenCondTrue, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchCheckedSubGuard(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchCleanedConstantFalseIncrementGuard( Value *BranchCondition, bool FailureWhenCondTrue, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

bool matchCleanedUnsignedDecrement(const NormalizedCondition &FailureCond, BasicBlock *SuccessBlock, BinaryOperator *&Add, Value *&Input, Value *&MaxValue);

bool matchCleanedUnsignedIncrement(const NormalizedCondition &FailureCond, BasicBlock *SuccessBlock, BinaryOperator *&Add, Value *&Input, Value *&MaxValue);

std::optional<CheckedBoundsMatch> matchDirectAllocationPointerBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchEmptyArrayPop(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchEnumConversion(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch);

std::optional<CheckedBoundsMatch> matchFixedMemoryAllocationPointerBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchMemoryAllocationBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchMemoryAllocationPointerBounds( Value *BranchCondition, bool FailureWhenCondTrue, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

BinaryOperator *matchMulByMaxDivBound(ICmpInst *Cmp, ICmpInst::Predicate Pred, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchPowerOfTwoExpGuard(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchSignedCheckedArithmeticGuard(Value *BranchCondition, bool FailureWhenCondTrue, const SolidityRevertMatch &RevertMatch);

bool matchSignedNarrowSubRangeGuard(const NormalizedCondition &FailureCond, BinaryOperator *&Sub, Value *&MaxValue);

bool matchSignedNegationGuard(const NormalizedCondition &FailureCond, BasicBlock *SuccessBlock, BinaryOperator *&Sub, Value *&Input);

bool matchSmallUnsignedBoundedResult(const NormalizedCondition &FailureCond, BinaryOperator *&Op, ConstantInt *&MaxValue);

std::optional<CheckedBoundsMatch> matchStorageArrayLengthBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchStorageByteArrayLengthBounds(const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<CheckedBoundsMatch> matchStorageBytesEncoding(Value *BranchCondition, bool FailureWhenCondTrue, const SolidityRevertMatch &RevertMatch);

bool matchUnsignedAddWithSubtractedMax(const NormalizedCondition &FailureCond, BasicBlock *SuccessBlock, BinaryOperator *&Add, Value *&LHS, Value *&RHS, Value *&MaxValue);

bool matchUnsignedBoundedMulCleanup(const NormalizedCondition &FailureCond, BinaryOperator *&Mul, Value *&MaxValue);

bool matchUnsignedBoundedResult(Value *Result, Value *Max, Instruction::BinaryOps Opcode, BinaryOperator *&Op);

bool matchUnsignedBoundedResult(const NormalizedCondition &FailureCond, Instruction::BinaryOps Opcode, BinaryOperator *&Op, Value *&MaxValue);

std::optional<CheckedBoundsMatch> matchZeroSizeMemoryAllocationPointerBounds( const NormalizedCondition &FailureCond, const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock);

std::optional<NormalizedCondition> normalizeCondition(Value *V, bool DesiredTrue);

} // namespace notdec::passes::evm::detail

#endif
