#include "Passes/evm/support/PatternHelpers.h"

#include "CheckedBoundsMatchersInternal.h"

#include <limits>
#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Operator.h>
#include <optional>

using namespace llvm;


namespace notdec::passes::evm::detail {


std::optional<CheckedBoundsMatch> matchCheckedBoundsGuard(BasicBlock &BB) {
  auto *Br = dyn_cast<BranchInst>(BB.getTerminator());
  if (Br == nullptr || !Br->isConditional() ||
      dependsOnCallTo(Br->getCondition(), "evm_callvalue", 8)) {
    return std::nullopt;
  }

  for (unsigned SuccIdx = 0; SuccIdx < 2; ++SuccIdx) {
    BasicBlock *Failure = Br->getSuccessor(SuccIdx);
    CallBase *Revert = findPanicRevertOnLinearPath(Failure);
    if (Revert == nullptr) {
      continue;
    }

    std::optional<SolidityRevertMatch> RevertMatch =
        getPanicRevertFromMetadata(*Revert);
    if (!RevertMatch.has_value() || RevertMatch->Kind != "panic") {
      continue;
    }

    bool FailureWhenCondTrue = SuccIdx == 0;
    std::optional<NormalizedCondition> FailureCond =
        normalizeCondition(Br->getCondition(), FailureWhenCondTrue);

    CheckedBoundsMatch Match{
        RevertMatch->PanicCode.has_value()
            ? getCheckedBoundsKindForPanicCode(*RevertMatch->PanicCode)
            : StringRef("panic_unknown"),
        "unrecognized_operands",
        Br,
        Br->getSuccessor(1 - SuccIdx),
        Failure,
        Revert,
        {},
        RevertMatch->PanicCode,
        false};

    if (std::optional<CheckedBoundsMatch> MemoryPointerBounds =
            matchMemoryAllocationPointerBounds(
                Br->getCondition(), FailureWhenCondTrue, *RevertMatch,
                Br->getSuccessor(1 - SuccIdx))) {
      MemoryPointerBounds->Branch = Br;
      MemoryPointerBounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      MemoryPointerBounds->FailureBlock = Failure;
      return MemoryPointerBounds;
    }

    if (std::optional<CheckedBoundsMatch> StorageEncoding =
            matchStorageBytesEncoding(Br->getCondition(), FailureWhenCondTrue,
                                      *RevertMatch)) {
      StorageEncoding->Branch = Br;
      StorageEncoding->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      StorageEncoding->FailureBlock = Failure;
      return StorageEncoding;
    }

    if (std::optional<CheckedBoundsMatch> Mul =
            matchCheckedMulGuard(Br->getCondition(), FailureWhenCondTrue,
                                 *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      Mul->Branch = Br;
      Mul->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      Mul->FailureBlock = Failure;
      return Mul;
    }

    if (std::optional<CheckedBoundsMatch> SignedArithmetic =
            matchSignedCheckedArithmeticGuard(
                Br->getCondition(), FailureWhenCondTrue, *RevertMatch)) {
      SignedArithmetic->Branch = Br;
      SignedArithmetic->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      SignedArithmetic->FailureBlock = Failure;
      return SignedArithmetic;
    }

    if (std::optional<CheckedBoundsMatch> ConstantFalseIncrement =
            matchCleanedConstantFalseIncrementGuard(
                Br->getCondition(), FailureWhenCondTrue, *RevertMatch,
                Br->getSuccessor(1 - SuccIdx))) {
      ConstantFalseIncrement->Branch = Br;
      ConstantFalseIncrement->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      ConstantFalseIncrement->FailureBlock = Failure;
      return ConstantFalseIncrement;
    }

    if (!FailureCond.has_value()) {
      Match.SkipReason = "unsupported_condition";
      return Match;
    }

    if (std::optional<CheckedBoundsMatch> Sub = matchCheckedSubGuard(
            *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      Sub->Branch = Br;
      Sub->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      Sub->FailureBlock = Failure;
      return Sub;
    }
    if (std::optional<CheckedBoundsMatch> ConstSub =
            matchCheckedConstSubLimitGuard(*FailureCond, *RevertMatch,
                                           Br->getSuccessor(1 - SuccIdx))) {
      ConstSub->Branch = Br;
      ConstSub->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      ConstSub->FailureBlock = Failure;
      return ConstSub;
    }

    if (std::optional<CheckedBoundsMatch> Arithmetic = matchCheckedArithmetic(
            *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      Arithmetic->Branch = Br;
      Arithmetic->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      Arithmetic->FailureBlock = Failure;
      return Arithmetic;
    }

    if (std::optional<CheckedBoundsMatch> Exp = matchPowerOfTwoExpGuard(
            *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      Exp->Branch = Br;
      Exp->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      Exp->FailureBlock = Failure;
      return Exp;
    }

    if (std::optional<CheckedBoundsMatch> Bounds = matchArrayBounds(
            *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      Bounds->Branch = Br;
      Bounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      Bounds->FailureBlock = Failure;
      return Bounds;
    }

    if (std::optional<CheckedBoundsMatch> EnumConversion =
            matchEnumConversion(*FailureCond, *RevertMatch)) {
      EnumConversion->Branch = Br;
      EnumConversion->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      EnumConversion->FailureBlock = Failure;
      return EnumConversion;
    }

    if (std::optional<CheckedBoundsMatch> EmptyArrayPop = matchEmptyArrayPop(
            *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      EmptyArrayPop->Branch = Br;
      EmptyArrayPop->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      EmptyArrayPop->FailureBlock = Failure;
      return EmptyArrayPop;
    }

    if (std::optional<CheckedBoundsMatch> MemoryBounds =
            matchMemoryAllocationBounds(*FailureCond, *RevertMatch,
                                        Br->getSuccessor(1 - SuccIdx))) {
      MemoryBounds->Branch = Br;
      MemoryBounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      MemoryBounds->FailureBlock = Failure;
      return MemoryBounds;
    }

    if (std::optional<CheckedBoundsMatch> StorageByteArrayLength =
            matchStorageByteArrayLengthBounds(*FailureCond, *RevertMatch,
                                              Br->getSuccessor(1 - SuccIdx))) {
      StorageByteArrayLength->Branch = Br;
      StorageByteArrayLength->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      StorageByteArrayLength->FailureBlock = Failure;
      return StorageByteArrayLength;
    }

    if (std::optional<CheckedBoundsMatch> StorageArrayLength =
            matchStorageArrayLengthBounds(*FailureCond, *RevertMatch,
                                          Br->getSuccessor(1 - SuccIdx))) {
      StorageArrayLength->Branch = Br;
      StorageArrayLength->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      StorageArrayLength->FailureBlock = Failure;
      return StorageArrayLength;
    }

    if (std::optional<CheckedBoundsMatch> DirectMemoryPointerBounds =
            matchDirectAllocationPointerBounds(
                *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      DirectMemoryPointerBounds->Branch = Br;
      DirectMemoryPointerBounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      DirectMemoryPointerBounds->FailureBlock = Failure;
      return DirectMemoryPointerBounds;
    }

    if (std::optional<CheckedBoundsMatch> FixedMemoryPointerBounds =
            matchFixedMemoryAllocationPointerBounds(
                *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      FixedMemoryPointerBounds->Branch = Br;
      FixedMemoryPointerBounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      FixedMemoryPointerBounds->FailureBlock = Failure;
      return FixedMemoryPointerBounds;
    }

    if (std::optional<CheckedBoundsMatch> ZeroSizeMemoryPointerBounds =
            matchZeroSizeMemoryAllocationPointerBounds(
                *FailureCond, *RevertMatch, Br->getSuccessor(1 - SuccIdx))) {
      ZeroSizeMemoryPointerBounds->Branch = Br;
      ZeroSizeMemoryPointerBounds->SuccessBlock = Br->getSuccessor(1 - SuccIdx);
      ZeroSizeMemoryPointerBounds->FailureBlock = Failure;
      return ZeroSizeMemoryPointerBounds;
    }

    return Match;
  }

  return std::nullopt;
}

} // namespace notdec::passes::evm::detail
