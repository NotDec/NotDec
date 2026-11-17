#include "Passes/evm/support/PatternHelpers.h"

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


#include "CheckedBoundsMatchersInternal.h"

namespace notdec::passes::evm::detail {


Instruction *findFreeMemoryPointerStore(BasicBlock *BB, Value *NewPtr);
Instruction *findFinalizeAllocCall(BasicBlock *BB, Value *Base, Value *Size);
bool callHasArg(CallBase *Call, Value *Needle);
bool isSameAllocationHeaderPointer(Value *HeaderPtr, Value *Base);

bool hasMemoryArrayAllocationComputation(BasicBlock *SuccessBlock,
                                         Value *Length) {
  Value *Shift = findMemoryAllocationShift(SuccessBlock, Length);
  if (Shift == nullptr) {
    return false;
  }

  BinaryOperator *Size =
      findCommutativeBinaryOpInBlock(SuccessBlock, Instruction::Add, Shift,
                                     ConstantInt::get(Length->getType(), 32));
  if (Size == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (!Store.has_value() || !isSameValue(Store->StoredValue, Length)) {
      continue;
    }
    if (isFreeMemoryPointerLoad(Store->Address)) {
      return true;
    }
  }
  return false;
}

bool isMaskClearingLowFiveBits(Value *V) {
  auto *C = dyn_cast_or_null<ConstantInt>(V);
  if (C == nullptr) {
    return false;
  }
  const APInt &Value = C->getValue();
  return Value.countTrailingZeros() >= 5;
}

bool isRoundedByteLength(Value *V, Value *Length) {
  auto *Rounded = dyn_cast_or_null<BinaryOperator>(V);
  if (Rounded == nullptr || Rounded->getOpcode() != Instruction::And) {
    return false;
  }

  Value *Base = nullptr;
  if (isMaskClearingLowFiveBits(Rounded->getOperand(0))) {
    Base = Rounded->getOperand(1);
  } else if (isMaskClearingLowFiveBits(Rounded->getOperand(1))) {
    Base = Rounded->getOperand(0);
  }
  auto *Add = dyn_cast_or_null<BinaryOperator>(Base);
  return Add != nullptr && Add->getOpcode() == Instruction::Add &&
         binaryOpHasOperand(Add, Length) &&
         (isConstantIntValue(Add->getOperand(0), 31) ||
          isConstantIntValue(Add->getOperand(1), 31));
}

bool isByteAllocationSize(Value *V, Value *Length) {
  auto *SizeAdd = dyn_cast_or_null<BinaryOperator>(V);
  if (SizeAdd == nullptr || SizeAdd->getOpcode() != Instruction::Add) {
    return false;
  }
  Value *Rounded = nullptr;
  if (isConstantIntValue(SizeAdd->getOperand(0), 32)) {
    Rounded = SizeAdd->getOperand(1);
  } else if (isConstantIntValue(SizeAdd->getOperand(1), 32)) {
    Rounded = SizeAdd->getOperand(0);
  }
  return Rounded != nullptr && isRoundedByteLength(Rounded, Length);
}

bool isPreIncrementByteAllocationSize(Value *V, Value *Length) {
  // roundUp(base + 1) + 32 is simplified to (base & -32) + 64.
  auto *LengthAdd = dyn_cast_or_null<BinaryOperator>(Length);
  if (LengthAdd == nullptr || LengthAdd->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *Base = nullptr;
  if (isConstantIntValue(LengthAdd->getOperand(0), 1)) {
    Base = LengthAdd->getOperand(1);
  } else if (isConstantIntValue(LengthAdd->getOperand(1), 1)) {
    Base = LengthAdd->getOperand(0);
  }
  if (Base == nullptr) {
    return false;
  }

  auto *SizeAdd = dyn_cast_or_null<BinaryOperator>(V);
  if (SizeAdd == nullptr || SizeAdd->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *RoundedBase = nullptr;
  if (isConstantIntValue(SizeAdd->getOperand(0), 64)) {
    RoundedBase = SizeAdd->getOperand(1);
  } else if (isConstantIntValue(SizeAdd->getOperand(1), 64)) {
    RoundedBase = SizeAdd->getOperand(0);
  }

  auto *Rounded = dyn_cast_or_null<BinaryOperator>(RoundedBase);
  return Rounded != nullptr && Rounded->getOpcode() == Instruction::And &&
         binaryOpHasOperand(Rounded, Base) &&
         (isMaskClearingLowFiveBits(Rounded->getOperand(0)) ||
          isMaskClearingLowFiveBits(Rounded->getOperand(1)));
}

bool isArrayAllocationSize(Value *V, Value *Length, BasicBlock *BB) {
  auto *SizeAdd = dyn_cast_or_null<BinaryOperator>(V);
  if (SizeAdd == nullptr || SizeAdd->getOpcode() != Instruction::Add) {
    return false;
  }
  Value *Shift = findMemoryAllocationShift(BB, Length);
  if (Shift != nullptr && binaryOpHasOperand(SizeAdd, Shift) &&
      (isConstantIntValue(SizeAdd->getOperand(0), 32) ||
       isConstantIntValue(SizeAdd->getOperand(1), 32))) {
    return true;
  }
  return (isConstantIntValue(SizeAdd->getOperand(0), 32) &&
          isMemoryAllocationShift(SizeAdd->getOperand(1), Length)) ||
         (isConstantIntValue(SizeAdd->getOperand(1), 32) &&
          isMemoryAllocationShift(SizeAdd->getOperand(0), Length));
}

bool isRoundedByteAllocationSize(Value *V) {
  auto *RoundedSize = dyn_cast_or_null<BinaryOperator>(V);
  if (RoundedSize == nullptr || RoundedSize->getOpcode() != Instruction::And) {
    return false;
  }

  Value *RoundedBase = nullptr;
  if (isMaskClearingLowFiveBits(RoundedSize->getOperand(0))) {
    RoundedBase = RoundedSize->getOperand(1);
  } else if (isMaskClearingLowFiveBits(RoundedSize->getOperand(1))) {
    RoundedBase = RoundedSize->getOperand(0);
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(RoundedBase);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *InnerRounded = nullptr;
  if (isConstantIntValue(Add->getOperand(0), 63)) {
    InnerRounded = Add->getOperand(1);
  } else if (isConstantIntValue(Add->getOperand(1), 63)) {
    InnerRounded = Add->getOperand(0);
  }

  auto *InnerAnd = dyn_cast_or_null<BinaryOperator>(InnerRounded);
  if (InnerAnd == nullptr || InnerAnd->getOpcode() != Instruction::And) {
    return false;
  }

  Value *InnerBase = nullptr;
  if (isMaskClearingLowFiveBits(InnerAnd->getOperand(0))) {
    InnerBase = InnerAnd->getOperand(1);
  } else if (isMaskClearingLowFiveBits(InnerAnd->getOperand(1))) {
    InnerBase = InnerAnd->getOperand(0);
  }

  auto *LengthAdd = dyn_cast_or_null<BinaryOperator>(InnerBase);
  return LengthAdd != nullptr && LengthAdd->getOpcode() == Instruction::Add &&
         (isConstantIntValue(LengthAdd->getOperand(0), 31) ||
          isConstantIntValue(LengthAdd->getOperand(1), 31));
}

bool isRoundedByteAllocationSizeForLength(Value *V, Value *Length) {
  auto *RoundedSize = dyn_cast_or_null<BinaryOperator>(V);
  if (RoundedSize == nullptr || RoundedSize->getOpcode() != Instruction::And) {
    return false;
  }

  Value *RoundedBase = nullptr;
  if (isMaskClearingLowFiveBits(RoundedSize->getOperand(0))) {
    RoundedBase = RoundedSize->getOperand(1);
  } else if (isMaskClearingLowFiveBits(RoundedSize->getOperand(1))) {
    RoundedBase = RoundedSize->getOperand(0);
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(RoundedBase);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *InnerRounded = nullptr;
  if (isConstantIntValue(Add->getOperand(0), 63)) {
    InnerRounded = Add->getOperand(1);
  } else if (isConstantIntValue(Add->getOperand(1), 63)) {
    InnerRounded = Add->getOperand(0);
  }

  auto *InnerAnd = dyn_cast_or_null<BinaryOperator>(InnerRounded);
  if (InnerAnd == nullptr || InnerAnd->getOpcode() != Instruction::And) {
    return false;
  }

  Value *InnerBase = nullptr;
  if (isMaskClearingLowFiveBits(InnerAnd->getOperand(0))) {
    InnerBase = InnerAnd->getOperand(1);
  } else if (isMaskClearingLowFiveBits(InnerAnd->getOperand(1))) {
    InnerBase = InnerAnd->getOperand(0);
  }

  auto *LengthAdd = dyn_cast_or_null<BinaryOperator>(InnerBase);
  return LengthAdd != nullptr && LengthAdd->getOpcode() == Instruction::Add &&
         binaryOpHasOperand(LengthAdd, Length) &&
         (isConstantIntValue(LengthAdd->getOperand(0), 31) ||
          isConstantIntValue(LengthAdd->getOperand(1), 31));
}

// Solidity's bytes allocation size is roundUp(length + 32).  When the length
// is a constant the rounding folds to a literal as well, so the two constants
// have to be related directly instead of looking for the rounding instructions.
bool isFoldedByteAllocationSizeForConstantLength(Value *V, Value *Length) {
  auto *Size = dyn_cast_or_null<ConstantInt>(V);
  auto *Len = dyn_cast_or_null<ConstantInt>(Length);
  if (Size == nullptr || Len == nullptr ||
      Len->getValue().getActiveBits() > 32 ||
      Size->getValue().getActiveBits() > 64) {
    return false;
  }
  const uint64_t L = Len->getValue().getZExtValue();
  const uint64_t Rounded = ((L + 32 + 31) / 32) * 32;
  return Size->getValue().getZExtValue() == Rounded;
}

bool isDynamicAllocationSize(Value *V, Value *Length, BasicBlock *BB) {
  return isByteAllocationSize(V, Length) ||
         isPreIncrementByteAllocationSize(V, Length) ||
         isRoundedByteAllocationSizeForLength(V, Length) ||
         isFoldedByteAllocationSizeForConstantLength(V, Length) ||
         isArrayAllocationSize(V, Length, BB);
}

bool isPreIncrementFinalizeAllocationSize(Value *V, Value *Length) {
  // Some Solidity paths guard the pre-incremented byte length with
  // base < uint64max, then allocate roundUp(base + 1) + 32. InstCombine may
  // simplify that to (base & mask) + 64.
  auto *SizeAdd = dyn_cast_or_null<BinaryOperator>(V);
  if (SizeAdd == nullptr || SizeAdd->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *RoundedBase = nullptr;
  if (isConstantIntValue(SizeAdd->getOperand(0), 64)) {
    RoundedBase = SizeAdd->getOperand(1);
  } else if (isConstantIntValue(SizeAdd->getOperand(1), 64)) {
    RoundedBase = SizeAdd->getOperand(0);
  }

  auto *Rounded = dyn_cast_or_null<BinaryOperator>(RoundedBase);
  return Rounded != nullptr && Rounded->getOpcode() == Instruction::And &&
         binaryOpHasOperand(Rounded, Length) &&
         (isMaskClearingLowFiveBits(Rounded->getOperand(0)) ||
          isMaskClearingLowFiveBits(Rounded->getOperand(1)));
}

bool isRoundedMemoryAllocationSize(Value *V) {
  auto *RoundedSize = dyn_cast_or_null<BinaryOperator>(V);
  if (RoundedSize == nullptr || RoundedSize->getOpcode() != Instruction::And) {
    return false;
  }

  Value *RoundedBase = nullptr;
  if (isMaskClearingLowFiveBits(RoundedSize->getOperand(0))) {
    RoundedBase = RoundedSize->getOperand(1);
  } else if (isMaskClearingLowFiveBits(RoundedSize->getOperand(1))) {
    RoundedBase = RoundedSize->getOperand(0);
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(RoundedBase);
  return Add != nullptr && Add->getOpcode() == Instruction::Add &&
         (isConstantIntValue(Add->getOperand(0), 31) ||
          isConstantIntValue(Add->getOperand(1), 31));
}

bool isRoundedMemoryAllocationSizeFromBase(Value *RoundedSize,
                                           Value *RoundedBase) {
  auto *And = dyn_cast_or_null<BinaryOperator>(RoundedSize);
  if (And == nullptr || And->getOpcode() != Instruction::And) {
    return false;
  }
  if (isMaskClearingLowFiveBits(And->getOperand(0))) {
    return isSameValue(And->getOperand(1), RoundedBase);
  }
  if (isMaskClearingLowFiveBits(And->getOperand(1))) {
    return isSameValue(And->getOperand(0), RoundedBase);
  }
  return false;
}

bool hasPowerOfTwoExpComputation(BasicBlock *SuccessBlock, Value *Exponent) {
  if (SuccessBlock == nullptr || Exponent == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr || Call->arg_size() != 2) {
      continue;
    }
    if (isCallTo(Call, "evm_shl") &&
        isSameValue(Call->getArgOperand(0), Exponent) &&
        isConstantIntValue(Call->getArgOperand(1), 1)) {
      return true;
    }
    if (isCallTo(Call, "evm_exp") &&
        isConstantIntValue(Call->getArgOperand(0), 2) &&
        isSameValue(Call->getArgOperand(1), Exponent)) {
      return true;
    }
  }
  return false;
}

bool hasBytesAllocationStores(BasicBlock *BB, Value *OldPtr, Value *NewPtr,
                              Value *Size, Value *Length) {
  if (BB == nullptr) {
    return false;
  }

  bool StoresLength = false;
  bool StoresFreePtr = false;
  bool FinalizesAlloc = findFinalizeAllocCall(BB, OldPtr, Size) != nullptr;
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (!Store.has_value()) {
      continue;
    }
    if (isSameValue(Store->Address, OldPtr) &&
        isSameValue(Store->StoredValue, Length)) {
      StoresLength = true;
    }
    if (isConstantIntValue(Store->Address, 64) &&
        isSameValue(Store->StoredValue, NewPtr)) {
      StoresFreePtr = true;
    }
  }
  return StoresLength && (StoresFreePtr || FinalizesAlloc);
}

bool hasBytesAllocationStoresOnLocalPath(BasicBlock *SuccessBlock,
                                         Value *OldPtr, Value *NewPtr, Value *Size,
                                         Value *Length) {
  if (hasBytesAllocationStores(SuccessBlock, OldPtr, NewPtr, Size, Length)) {
    return true;
  }

  // Solidity may split the length guard and the header stores with a pointer
  // overflow guard. Keep the search local so unrelated later stores do not
  // justify rewriting the length check.
  auto *Term =
      SuccessBlock == nullptr ? nullptr : SuccessBlock->getTerminator();
  if (Term == nullptr) {
    return false;
  }
  for (BasicBlock *Succ : successors(Term)) {
    if (hasBytesAllocationStores(Succ, OldPtr, NewPtr, Size, Length)) {
      return true;
    }
  }
  return false;
}

bool hasAllocationHelperHeaderStore(BasicBlock *SuccessBlock, Value *Ptr,
                                    Value *Length) {
  if (SuccessBlock == nullptr || Ptr == nullptr) {
    return false;
  }
  for (Instruction &I : *SuccessBlock) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (!Store.has_value()) {
      continue;
    }
    if (isSameValue(Store->Address, Ptr) &&
        isSameValue(Store->StoredValue, Length)) {
      return true;
    }
  }
  return false;
}

bool hasMemoryAllocationHelperCall(BasicBlock *SuccessBlock, Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    // Solidity emits private allocation helpers for ABI decoder/allocation
    // paths. Only accept them when the returned pointer is immediately used as
    // a dynamic array header; a private helper call alone is too broad.
    if (!isPrivateHelperCall(Call) || !Call->getType()->isIntegerTy(256) ||
        !hasAllocationHelperHeaderStore(SuccessBlock, Call, Length)) {
      continue;
    }
    for (Value *Arg : Call->args()) {
      if (isDynamicAllocationSize(Arg, Length, SuccessBlock)) {
        return true;
      }
    }
  }
  return false;
}

bool hasVoidMemoryAllocationHelperCall(BasicBlock *SuccessBlock,
                                       Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr) {
    return false;
  }

  SmallVector<Value *, 4> HeaderPtrs;
  for (Instruction &I : *SuccessBlock) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isSameValue(Store->StoredValue, Length)) {
      HeaderPtrs.push_back(Store->Address);
    }
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (!isPrivateHelperCall(Call) || !Call->getType()->isVoidTy()) {
      continue;
    }

    bool HasSize = false;
    for (Value *Arg : Call->args()) {
      HasSize |= isDynamicAllocationSize(Arg, Length, SuccessBlock);
    }
    if (!HasSize) {
      continue;
    }

    for (Value *HeaderPtr : HeaderPtrs) {
      for (Value *Arg : Call->args()) {
        if (isSameAllocationHeaderPointer(HeaderPtr, Arg)) {
          return true;
        }
      }
    }
  }
  return false;
}

bool hasMemoryAllocationSizeReturn(BasicBlock *SuccessBlock, Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr) {
    return false;
  }
  // arrayAllocationSizeFunction returns only the checked allocation size. There
  // is no local mstore/free-pointer update to use as proof in these helpers.
  auto *Ret = dyn_cast_or_null<ReturnInst>(SuccessBlock->getTerminator());
  if (Ret == nullptr || Ret->getNumOperands() != 1) {
    return false;
  }
  return isDynamicAllocationSize(Ret->getReturnValue(), Length, SuccessBlock);
}

bool isSameAllocationHeaderPointer(Value *HeaderPtr, Value *Base) {
  if (isSameValue(HeaderPtr, Base)) {
    return true;
  }

  auto *PtrToInt = dyn_cast_or_null<PtrToIntInst>(Base);
  if (PtrToInt != nullptr &&
      isSameValue(HeaderPtr, PtrToInt->getOperand(0))) {
    return true;
  }

  auto *ConstExpr = dyn_cast_or_null<ConstantExpr>(Base);
  return ConstExpr != nullptr &&
         ConstExpr->getOpcode() == Instruction::PtrToInt &&
         isSameValue(HeaderPtr, ConstExpr->getOperand(0));
}

bool hasSolidityMemoryAllocationMarker(BasicBlock *SuccessBlock,
                                       Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr) {
    return false;
  }

  SmallVector<Value *, 4> HeaderPtrs;
  for (Instruction &I : *SuccessBlock) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isSameValue(Store->StoredValue, Length)) {
      HeaderPtrs.push_back(Store->Address);
    }
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr ||
        !isCallTo(Call, "notdec_solidity_memory_allocation") ||
        Call->arg_size() != 2) {
      continue;
    }

    Value *Base = Call->getArgOperand(0);
    Value *Size = Call->getArgOperand(1);
    // The allocation marker already binds this size to the local calloc base.
    // In optimized IR, the size expression may have been computed in an
    // earlier block and reused by several guarded allocations.
    if (!isFreeMemoryAllocationBase(Base) ||
        !isDynamicAllocationSize(Size, Length, nullptr)) {
      continue;
    }

    for (Value *HeaderPtr : HeaderPtrs) {
      if (isSameAllocationHeaderPointer(HeaderPtr, Base)) {
        return true;
      }
    }
  }
  return false;
}

std::optional<CheckedBoundsMatch>
matchPowerOfTwoExpGuard(const NormalizedCondition &FailureCond,
                        const SolidityRevertMatch &RevertMatch,
                        BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Exponent = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
      isConstantIntValue(Cmp->getOperand(1), 256)) {
    Exponent = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isConstantIntValue(Cmp->getOperand(0), 256)) {
    Exponent = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
             isConstantIntValue(Cmp->getOperand(1), 255)) {
    Exponent = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             isConstantIntValue(Cmp->getOperand(0), 255)) {
    Exponent = Cmp->getOperand(1);
  }

  if (Exponent == nullptr ||
      !hasPowerOfTwoExpComputation(SuccessBlock, Exponent)) {
    return std::nullopt;
  }

  Value *Base = ConstantInt::get(Exponent->getType(), 2);
  return CheckedBoundsMatch{"checked_exp",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Base, Exponent},
                            RevertMatch.PanicCode,
                            true};
}

bool hasMemoryBytesAllocationComputation(BasicBlock *SuccessBlock,
                                         Value *Length) {
  if (SuccessBlock == nullptr) {
    return false;
  }

  SmallVector<Value *, 4> OldPtrs;
  for (Instruction &I : *SuccessBlock) {
    if (isFreeMemoryPointerLoad(&I) || isFreeMemoryAllocationBase(&I)) {
      OldPtrs.push_back(&I);
    }
  }

  for (Value *OldPtr : OldPtrs) {
    for (Instruction &I : *SuccessBlock) {
      auto *NewPtr = dyn_cast<BinaryOperator>(&I);
      if (NewPtr == nullptr || NewPtr->getOpcode() != Instruction::Add ||
          !binaryOpHasOperand(NewPtr, OldPtr)) {
        continue;
      }
      Value *Size = isSameValue(NewPtr->getOperand(0), OldPtr)
                        ? NewPtr->getOperand(1)
                        : NewPtr->getOperand(0);
      if (!isDynamicAllocationSize(Size, Length, SuccessBlock)) {
        continue;
      }
      if (hasBytesAllocationStoresOnLocalPath(SuccessBlock, OldPtr, NewPtr,
                                              Size, Length)) {
        return true;
      }
    }
  }
  return false;
}

bool blockFinalizesDynamicAllocationSize(BasicBlock *BB, Value *Length,
                                         BasicBlock *SizeBlock) {
  if (BB == nullptr || Length == nullptr) {
    return false;
  }

  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr || !isCallTo(Call, "notdec_evm_finalize_alloc") ||
        Call->arg_size() != 2) {
      continue;
    }
    Value *Size = Call->getArgOperand(1);
    if (isDynamicAllocationSize(Size, Length, SizeBlock) ||
        isPreIncrementFinalizeAllocationSize(Size, Length)) {
      return true;
    }
  }
  return false;
}

bool hasDynamicFinalizeAllocOnLocalPath(BasicBlock *SuccessBlock,
                                        Value *Length) {
  if (blockFinalizesDynamicAllocationSize(SuccessBlock, Length, SuccessBlock)) {
    return true;
  }

  auto *Term =
      SuccessBlock == nullptr ? nullptr : SuccessBlock->getTerminator();
  if (Term == nullptr) {
    return false;
  }
  for (BasicBlock *Succ : successors(Term)) {
    if (blockFinalizesDynamicAllocationSize(Succ, Length, SuccessBlock)) {
      return true;
    }
  }
  return false;
}

bool hasMemoryAllocationSizeComputation(BasicBlock *SuccessBlock,
                                        Value *Length) {
  Value *Shift = findMemoryAllocationShift(SuccessBlock, Length);
  if (Shift == nullptr) {
    return hasMemoryBytesAllocationComputation(SuccessBlock, Length) ||
           hasDynamicFinalizeAllocOnLocalPath(SuccessBlock, Length) ||
           hasSolidityMemoryAllocationMarker(SuccessBlock, Length) ||
           hasMemoryAllocationHelperCall(SuccessBlock, Length) ||
           hasVoidMemoryAllocationHelperCall(SuccessBlock, Length) ||
           hasMemoryAllocationSizeReturn(SuccessBlock, Length);
  }

  if (auto *RoundedBase = findCommutativeBinaryOpInBlock(
          SuccessBlock, Instruction::Add, Shift,
          ConstantInt::get(Length->getType(), 63))) {
    if (findCommutativeBinaryOpInBlock(
            SuccessBlock, Instruction::And, RoundedBase,
            ConstantInt::get(Length->getType(), -32, true)) != nullptr) {
      return true;
    }
  }

  return hasMemoryArrayAllocationComputation(SuccessBlock, Length) ||
         hasMemoryBytesAllocationComputation(SuccessBlock, Length) ||
         hasDynamicFinalizeAllocOnLocalPath(SuccessBlock, Length) ||
         hasSolidityMemoryAllocationMarker(SuccessBlock, Length) ||
         hasMemoryAllocationHelperCall(SuccessBlock, Length) ||
         hasVoidMemoryAllocationHelperCall(SuccessBlock, Length) ||
         hasMemoryAllocationSizeReturn(SuccessBlock, Length);
}

bool callHasArg(CallBase *Call, Value *Needle) {
  if (Call == nullptr || Needle == nullptr) {
    return false;
  }
  for (Value *Arg : Call->args()) {
    if (isSameValue(Arg, Needle)) {
      return true;
    }
  }
  return false;
}

bool hasLengthGreaterThan31Branch(BasicBlock *BB, Value *Length) {
  if (BB == nullptr || Length == nullptr) {
    return false;
  }
  auto *Br = dyn_cast_or_null<BranchInst>(BB->getTerminator());
  if (Br == nullptr || !Br->isConditional()) {
    return false;
  }
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (Cmp == nullptr) {
    return false;
  }
  return (Cmp->getPredicate() == ICmpInst::ICMP_UGT &&
          isSameValue(Cmp->getOperand(0), Length) &&
          isConstantIntValue(Cmp->getOperand(1), 31)) ||
         (Cmp->getPredicate() == ICmpInst::ICMP_ULT &&
          isConstantIntValue(Cmp->getOperand(0), 31) &&
          isSameValue(Cmp->getOperand(1), Length));
}

bool hasStorageByteArrayCopyToStorageSuccess(BasicBlock *SuccessBlock,
                                             Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr ||
      !hasLengthGreaterThan31Branch(SuccessBlock, Length)) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *SLoad = dyn_cast<CallBase>(&I);
    if (SLoad == nullptr || !isCallTo(SLoad, "evm_sload") ||
        SLoad->arg_size() != 1) {
      continue;
    }
    Value *Slot = SLoad->getArgOperand(0);

    for (Instruction &OldLenI : *SuccessBlock) {
      auto *OldLen = dyn_cast<CallBase>(&OldLenI);
      if (!isPrivateHelperCall(OldLen) ||
          !OldLen->getType()->isIntegerTy(256) || !callHasArg(OldLen, SLoad)) {
        continue;
      }

      for (Instruction &CopyI : *SuccessBlock) {
        auto *Copy = dyn_cast<CallBase>(&CopyI);
        if (!isPrivateHelperCall(Copy) || !Copy->getType()->isVoidTy()) {
          continue;
        }
        if (callHasArg(Copy, Slot) && callHasArg(Copy, OldLen) &&
            callHasArg(Copy, Length)) {
          return true;
        }
      }
    }
  }
  return false;
}

bool isShiftedStorageBytesLength(Value *V, Value *Length) {
  auto *Call = dyn_cast_or_null<CallBase>(V);
  return Call != nullptr && isCallTo(Call, "evm_shl") &&
         Call->arg_size() == 2 &&
         isConstantIntValue(Call->getArgOperand(0), 1) &&
         isSameValue(Call->getArgOperand(1), Length);
}

bool valueContainsShiftedStorageBytesLength(Value *V, Value *Length,
                                            unsigned Depth,
                                            SmallPtrSetImpl<Value *> &Seen) {
  if (V == nullptr || Length == nullptr || Depth == 0 ||
      !Seen.insert(V).second) {
    return false;
  }
  if (isShiftedStorageBytesLength(V, Length)) {
    return true;
  }
  auto *Inst = dyn_cast<Instruction>(V);
  if (Inst == nullptr) {
    return false;
  }
  for (Value *Operand : Inst->operands()) {
    if (valueContainsShiftedStorageBytesLength(Operand, Length, Depth - 1,
                                               Seen)) {
      return true;
    }
  }
  return false;
}

bool valueContainsShiftedStorageBytesLength(Value *V, Value *Length) {
  SmallPtrSet<Value *, 16> Seen;
  return valueContainsShiftedStorageBytesLength(V, Length, 8, Seen);
}

bool valueContainsValue(Value *V, Value *Needle, unsigned Depth,
                        SmallPtrSetImpl<Value *> &Seen) {
  if (V == nullptr || Needle == nullptr || Depth == 0 ||
      !Seen.insert(V).second) {
    return false;
  }
  if (isSameValue(V, Needle)) {
    return true;
  }
  auto *Inst = dyn_cast<Instruction>(V);
  if (Inst == nullptr) {
    return false;
  }
  for (Value *Operand : Inst->operands()) {
    if (valueContainsValue(Operand, Needle, Depth - 1, Seen)) {
      return true;
    }
  }
  return false;
}

bool valueContainsValue(Value *V, Value *Needle) {
  SmallPtrSet<Value *, 16> Seen;
  return valueContainsValue(V, Needle, 8, Seen);
}

bool hasOldStorageBytesLengthBranch(BasicBlock *BB, CallBase *SLoad) {
  if (BB == nullptr || SLoad == nullptr) {
    return false;
  }
  auto *Br = dyn_cast_or_null<BranchInst>(BB->getTerminator());
  if (Br == nullptr || !Br->isConditional()) {
    return false;
  }
  auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
  if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_UGT ||
      !isConstantIntValue(Cmp->getOperand(1), 31)) {
    return false;
  }
  auto *OldLen = dyn_cast<CallBase>(Cmp->getOperand(0));
  return isPrivateHelperCall(OldLen) && OldLen->getType()->isIntegerTy(256) &&
         callHasArg(OldLen, SLoad);
}

void collectReachableBlocks(BasicBlock *BB, unsigned Depth,
                            SmallPtrSetImpl<BasicBlock *> &Seen,
                            SmallVectorImpl<BasicBlock *> &Blocks) {
  if (BB == nullptr || Depth == 0 || !Seen.insert(BB).second) {
    return;
  }
  Blocks.push_back(BB);
  auto *Br = dyn_cast_or_null<BranchInst>(BB->getTerminator());
  if (Br == nullptr) {
    return;
  }
  for (BasicBlock *Succ : successors(BB)) {
    collectReachableBlocks(Succ, Depth - 1, Seen, Blocks);
  }
}

// Inlining turns the old-length decode into plain dataflow (shr/and/select over
// the slot load) and can move the Length > 31 test into a later block, so the
// outlined helper-call shape above no longer exists.  The write half of the
// matcher still has to hold independently.
bool hasInlinedOldStorageBytesLengthBranch(BasicBlock *SuccessBlock,
                                           CallBase *SLoad) {
  if (SuccessBlock == nullptr || SLoad == nullptr) {
    return false;
  }
  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock *, 16> Blocks;
  collectReachableBlocks(SuccessBlock, 16, Seen, Blocks);
  for (BasicBlock *BB : Blocks) {
    auto *Br = dyn_cast_or_null<BranchInst>(BB->getTerminator());
    if (Br == nullptr || !Br->isConditional()) {
      continue;
    }
    auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
    if (Cmp == nullptr) {
      continue;
    }
    Value *Decoded = nullptr;
    if (Cmp->getPredicate() == ICmpInst::ICMP_UGT &&
        isConstantIntValue(Cmp->getOperand(1), 31)) {
      Decoded = Cmp->getOperand(0);
    } else if (Cmp->getPredicate() == ICmpInst::ICMP_ULT &&
               isConstantIntValue(Cmp->getOperand(1), 32)) {
      Decoded = Cmp->getOperand(0);
    }
    if (Decoded != nullptr && valueContainsValue(Decoded, SLoad)) {
      return true;
    }
  }
  return false;
}

bool hasDirectStorageByteArrayWrite(BasicBlock *SuccessBlock, Value *Length,
                                    Value *Slot) {
  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock *, 16> Blocks;
  collectReachableBlocks(SuccessBlock, 16, Seen, Blocks);

  bool SawLengthBranch = false;
  bool SawEncodedLengthStore = false;
  for (BasicBlock *BB : Blocks) {
    if (hasLengthGreaterThan31Branch(BB, Length)) {
      SawLengthBranch = true;
    }
    for (Instruction &I : *BB) {
      auto *Store = dyn_cast<CallBase>(&I);
      if (Store == nullptr || !isCallTo(Store, "evm_sstore") ||
          Store->arg_size() != 2 ||
          !isSameValue(Store->getArgOperand(0), Slot)) {
        continue;
      }
      if (valueContainsShiftedStorageBytesLength(Store->getArgOperand(1),
                                                 Length)) {
        SawEncodedLengthStore = true;
      }
    }
  }
  return SawLengthBranch && SawEncodedLengthStore;
}

bool hasDirectStorageByteArrayCopyToStorageSuccess(BasicBlock *SuccessBlock,
                                                   Value *Length) {
  if (SuccessBlock == nullptr || Length == nullptr) {
    return false;
  }
  for (Instruction &I : *SuccessBlock) {
    auto *SLoad = dyn_cast<CallBase>(&I);
    if (SLoad == nullptr || !isCallTo(SLoad, "evm_sload") ||
        SLoad->arg_size() != 1 ||
        (!hasOldStorageBytesLengthBranch(SuccessBlock, SLoad) &&
         !hasInlinedOldStorageBytesLengthBranch(SuccessBlock, SLoad))) {
      continue;
    }
    if (hasDirectStorageByteArrayWrite(SuccessBlock, Length,
                                       SLoad->getArgOperand(0))) {
      return true;
    }
  }
  return false;
}

bool isMemoryAllocationSize(Value *V) {
  auto *RoundedSize = dyn_cast_or_null<BinaryOperator>(V);
  if (RoundedSize == nullptr || RoundedSize->getOpcode() != Instruction::And) {
    return false;
  }
  if (isRoundedByteAllocationSize(V)) {
    return true;
  }

  Value *RoundedBase = nullptr;
  if (isMinus32(RoundedSize->getOperand(0))) {
    RoundedBase = RoundedSize->getOperand(1);
  } else if (isMinus32(RoundedSize->getOperand(1))) {
    RoundedBase = RoundedSize->getOperand(0);
  }
  if (RoundedBase == nullptr) {
    return false;
  }

  auto *Add = dyn_cast<BinaryOperator>(RoundedBase);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }

  Value *Shift = nullptr;
  if (isConstantIntValue(Add->getOperand(0), 63)) {
    Shift = Add->getOperand(1);
  } else if (isConstantIntValue(Add->getOperand(1), 63)) {
    Shift = Add->getOperand(0);
  }
  auto *ShiftCall = dyn_cast_or_null<CallBase>(Shift);
  if (ShiftCall != nullptr && isCallTo(ShiftCall, "evm_shl") &&
      ShiftCall->arg_size() == 2 &&
      isConstantIntValue(ShiftCall->getArgOperand(0), 5)) {
    return true;
  }
  return isRoundedByteAllocationSize(V);
}

bool isSmallFixedMemoryAllocationSize(Value *V) {
  auto *C = dyn_cast_or_null<ConstantInt>(V);
  if (C == nullptr) {
    return false;
  }
  const APInt &Size = C->getValue();
  if (Size.isZero() || Size.ugt(4096)) {
    return false;
  }
  uint64_t Size64 = Size.getZExtValue();
  return Size64 % 32 == 0;
}

ConstantInt *getUniformConstantArgument(Value *V) {
  auto *Arg = dyn_cast_or_null<Argument>(V);
  if (Arg == nullptr) {
    return nullptr;
  }

  Function *F = Arg->getParent();
  ConstantInt *Const = nullptr;
  for (User *U : F->users()) {
    auto *Call = dyn_cast<CallBase>(U);
    if (Call == nullptr || Call->getCalledFunction() != F ||
        Call->arg_size() <= Arg->getArgNo()) {
      return nullptr;
    }
    auto *ArgConst =
        dyn_cast<ConstantInt>(Call->getArgOperand(Arg->getArgNo()));
    if (ArgConst == nullptr) {
      return nullptr;
    }
    if (Const == nullptr) {
      Const = ArgConst;
      continue;
    }
    if (Const->getValue() != ArgConst->getValue()) {
      return nullptr;
    }
  }
  return Const;
}

bool isConstantIntValueOrUniformArg(Value *V, uint64_t N) {
  if (isConstantIntValue(V, N)) {
    return true;
  }
  auto *Uniform = getUniformConstantArgument(V);
  return Uniform != nullptr && Uniform->getValue() == N;
}

bool isSupportedMemoryAllocationSize(Value *V) {
  return isMemoryAllocationSize(V) || isRoundedMemoryAllocationSize(V) ||
         isSmallFixedMemoryAllocationSize(V);
}

bool isSupportedMemoryAllocationSizeWithUniformArg(Value *V) {
  if (isSupportedMemoryAllocationSize(V)) {
    return true;
  }
  return isSmallFixedMemoryAllocationSize(getUniformConstantArgument(V));
}

Value *getMemoryPointerLoadSlot(Value *V) {
  std::optional<EvmMemoryLoad> Load = matchEvmMemoryLoad(V);
  return Load.has_value() ? Load->Address : nullptr;
}

Instruction *findFreeMemoryPointerStore(BasicBlock *BB, Value *NewPtr) {
  if (BB == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isConstantIntValue(Store->Address, 64) &&
        isSameValue(Store->StoredValue, NewPtr)) {
      return Store->Inst;
    }
  }
  return nullptr;
}

Instruction *findUniformFreeMemoryPointerStore(BasicBlock *BB, Value *NewPtr) {
  if (BB == nullptr || NewPtr == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() &&
        isConstantIntValueOrUniformArg(Store->Address, 64) &&
        isSameValue(Store->StoredValue, NewPtr)) {
      return Store->Inst;
    }
  }
  return nullptr;
}

Instruction *findFinalizeAllocCall(BasicBlock *BB, Value *Base, Value *Size) {
  if (BB == nullptr || Base == nullptr || Size == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call != nullptr && isCallTo(Call, "notdec_evm_finalize_alloc") &&
        Call->arg_size() == 2 && isSameValue(Call->getArgOperand(0), Base) &&
        isSameValue(Call->getArgOperand(1), Size)) {
      return Call;
    }
  }
  return nullptr;
}

Instruction *findSolidityMemoryAllocationCall(BasicBlock *BB, Value *Base,
                                              Value *Size) {
  if (BB == nullptr || Base == nullptr || Size == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call != nullptr &&
        isCallTo(Call, "notdec_solidity_memory_allocation") &&
        Call->arg_size() == 2 && isSameValue(Call->getArgOperand(0), Base) &&
        isSameValue(Call->getArgOperand(1), Size)) {
      return Call;
    }
  }
  return nullptr;
}

Instruction *findMemoryPointerStoreForLoad(BasicBlock *BB, Value *OldPtr,
                                           Value *NewPtr) {
  Value *Slot = getMemoryPointerLoadSlot(OldPtr);
  if (BB == nullptr || Slot == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isSameValue(Store->Address, Slot) &&
        isSameValue(Store->StoredValue, NewPtr)) {
      return Store->Inst;
    }
  }
  return nullptr;
}

// After a previous allocation was rewritten, the next finalizeAllocation guard
// can see old/new free pointers as two offsets from the same original mload.
// Require the old pointer to be stored before the guard and the new pointer to
// be stored to the same slot on success, so this stays tied to free-pointer
// updates rather than arbitrary address arithmetic.
Value *findMemoryPointerStoreSlot(BasicBlock *BB, Value *Ptr) {
  if (BB == nullptr || Ptr == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isSameValue(Store->StoredValue, Ptr)) {
      return Store->Address;
    }
  }
  return nullptr;
}

Instruction *findMemoryPointerStoreToSlot(BasicBlock *BB, Value *Slot,
                                          Value *NewPtr) {
  if (BB == nullptr || Slot == nullptr || NewPtr == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (Store.has_value() && isSameValue(Store->Address, Slot) &&
        isSameValue(Store->StoredValue, NewPtr)) {
      return Store->Inst;
    }
  }
  return nullptr;
}

bool hasMemoryPointerStoreTransition(BasicBlock *GuardBlock,
                                     BasicBlock *SuccessBlock, Value *OldPtr,
                                     Value *NewPtr) {
  Value *Slot = findMemoryPointerStoreSlot(GuardBlock, OldPtr);
  return Slot != nullptr &&
         findMemoryPointerStoreToSlot(SuccessBlock, Slot, NewPtr) != nullptr;
}

bool isSmallFixedMemoryAllocationDelta(uint64_t Size) {
  return Size != 0 && Size <= 4096 && Size % 32 == 0;
}

bool matchConstantOffsetAllocationDelta(Value *NewPtr, Value *OldPtr,
                                        Value *&Base, uint64_t &Size) {
  auto *NewAdd = dyn_cast_or_null<BinaryOperator>(NewPtr);
  if (NewAdd == nullptr || NewAdd->getOpcode() != Instruction::Add) {
    return false;
  }

  for (Value *CandidateBase : {NewAdd->getOperand(0), NewAdd->getOperand(1)}) {
    std::optional<uint64_t> NewOffset =
        getOffsetFromBase(NewPtr, CandidateBase);
    std::optional<uint64_t> OldOffset =
        getOffsetFromBase(OldPtr, CandidateBase);
    if (!NewOffset.has_value() || !OldOffset.has_value() ||
        *NewOffset <= *OldOffset) {
      continue;
    }

    uint64_t Delta = *NewOffset - *OldOffset;
    if (!isSmallFixedMemoryAllocationDelta(Delta)) {
      continue;
    }
    Base = CandidateBase;
    Size = Delta;
    return true;
  }
  return false;
}

Value *findPtrToIntInBlock(BasicBlock *BB, Value *Ptr) {
  if (BB == nullptr || Ptr == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    auto *Cast = dyn_cast<PtrToIntInst>(&I);
    if (Cast != nullptr && isSameValue(Cast->getOperand(0), Ptr)) {
      return Cast;
    }
  }
  return nullptr;
}

Value *getOrCreatePtrToIntBeforeTerminator(BasicBlock *BB, Value *Ptr) {
  if (Value *Existing = findPtrToIntInBlock(BB, Ptr)) {
    return Existing;
  }
  if (BB == nullptr || Ptr == nullptr || !Ptr->getType()->isPointerTy()) {
    return nullptr;
  }

  IRBuilder<> Builder(BB->getTerminator());
  return Builder.CreatePtrToInt(Ptr, Type::getIntNTy(BB->getContext(), 256),
                                "evm.alloc.addr.rewrite");
}

std::optional<uint64_t> matchPointerUInt64LimitMinus(Value *PtrLimit,
                                                     bool StrictUpper,
                                                     bool AllowZero) {
  Value *Limit = getIntToPtrAddress(PtrLimit);
  std::optional<uint64_t> Size =
      StrictUpper ? matchUInt64LimitMinusStrictUpperAllowZero(Limit)
                  : matchUInt64LimitMinus(Limit);
  if (!Size.has_value() || (!AllowZero && *Size == 0)) {
    return std::nullopt;
  }
  return Size;
}

std::optional<uint64_t> getFixedCallocAllocationSize(Value *Ptr) {
  auto *Call = dyn_cast_or_null<CallBase>(Ptr);
  if (Call == nullptr || !isCallTo(Call, "calloc") || Call->arg_size() != 2 ||
      !isConstantIntValue(Call->getArgOperand(0), 1)) {
    return std::nullopt;
  }

  auto *Size = dyn_cast<ConstantInt>(Call->getArgOperand(1));
  if (Size == nullptr || !isSmallFixedMemoryAllocationSize(Size)) {
    return std::nullopt;
  }
  return Size->getZExtValue();
}

bool isAllocationPointer(Value *Ptr) {
  auto *Call = dyn_cast_or_null<CallBase>(Ptr);
  return Call != nullptr &&
         ((isCallTo(Call, "calloc") && Call->arg_size() == 2) ||
          (isCallTo(Call, "calloc_unbounded") && Call->arg_size() == 0));
}

bool callUsesPtrToInt(CallBase *Call, unsigned ArgNo, Value *Ptr) {
  if (Call == nullptr || Call->arg_size() <= ArgNo) {
    return false;
  }
  auto *PtrToInt = dyn_cast<PtrToIntInst>(Call->getArgOperand(ArgNo));
  return PtrToInt != nullptr && isSameValue(PtrToInt->getOperand(0), Ptr);
}

bool findSolidityMemoryAllocationForPointer(BasicBlock *BB, Value *Ptr,
                                            Value *Size) {
  if (BB == nullptr || Ptr == nullptr || Size == nullptr) {
    return false;
  }
  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call != nullptr &&
        isCallTo(Call, "notdec_solidity_memory_allocation") &&
        Call->arg_size() == 2 && callUsesPtrToInt(Call, 0, Ptr) &&
        isSameValue(Call->getArgOperand(1), Size)) {
      return true;
    }
  }
  return false;
}

bool findFreeMemoryPointerStoreForPointer(BasicBlock *BB, Value *Ptr) {
  if (BB == nullptr || Ptr == nullptr) {
    return false;
  }
  for (Instruction &I : *BB) {
    std::optional<EvmMemoryStore> Store = matchEvmMemoryStore(&I);
    if (!Store.has_value() || !isConstantIntValue(Store->Address, 64)) {
      continue;
    }
    auto *PtrToInt = dyn_cast<PtrToIntInst>(Store->StoredValue);
    if (PtrToInt != nullptr && isSameValue(PtrToInt->getOperand(0), Ptr)) {
      return true;
    }
  }
  return false;
}

std::optional<CheckedBoundsMatch>
matchDirectAllocationPointerBounds(const NormalizedCondition &FailureCond,
                                   const SolidityRevertMatch &RevertMatch,
                                   BasicBlock *SuccessBlock) {
  // After memory allocation recovery, Solidity's fixed-size allocation guard
  // can become a direct pointer comparison on the calloc result.  Keep this
  // matcher tied to allocation calls and success-side allocation evidence so it
  // does not rewrite unrelated native pointer comparisons.
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Ptr = nullptr;
  std::optional<uint64_t> Size;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
      Cmp->getOperand(0)->getType()->isPointerTy()) {
    Ptr = Cmp->getOperand(0);
    Size = matchPointerUInt64LimitMinus(Cmp->getOperand(1), true, true);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             Cmp->getOperand(1)->getType()->isPointerTy()) {
    Ptr = Cmp->getOperand(1);
    Size = matchPointerUInt64LimitMinus(Cmp->getOperand(0), true, true);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
             Cmp->getOperand(0)->getType()->isPointerTy()) {
    Ptr = Cmp->getOperand(0);
    Size = matchPointerUInt64LimitMinus(Cmp->getOperand(1), false, false);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             Cmp->getOperand(1)->getType()->isPointerTy()) {
    Ptr = Cmp->getOperand(1);
    Size = matchPointerUInt64LimitMinus(Cmp->getOperand(0), false, false);
  }

  if (Ptr == nullptr || !Size.has_value() || !isAllocationPointer(Ptr)) {
    return std::nullopt;
  }

  Value *SizeValue = ConstantInt::get(Type::getIntNTy(Cmp->getContext(), 256),
                                      *Size);
  bool HasAllocationMarker =
      *Size != 0 &&
      findSolidityMemoryAllocationForPointer(SuccessBlock, Ptr, SizeValue);
  bool HasMatchingCallocSize =
      getFixedCallocAllocationSize(Ptr).value_or(
          std::numeric_limits<uint64_t>::max()) == *Size;
  bool HasFreePointerStore =
      *Size == 0 && findFreeMemoryPointerStoreForPointer(SuccessBlock, Ptr);
  if (!HasAllocationMarker && !HasMatchingCallocSize && !HasFreePointerStore) {
    return std::nullopt;
  }

  Value *PtrInt = getOrCreatePtrToIntBeforeTerminator(Cmp->getParent(), Ptr);
  if (PtrInt == nullptr) {
    return std::nullopt;
  }
  return CheckedBoundsMatch{"memory_allocation_pointer_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {PtrInt, SizeValue, PtrInt},
                            RevertMatch.PanicCode,
                            true};
}

// Solidity encodes short storage bytes/string values in the slot itself. This
// only accepts the canonical decoded-length expression from that same slot.
bool matchStorageBytesLength(Value *Length, Value *Slot) {
  auto *Select = dyn_cast_or_null<SelectInst>(Length);
  if (Select == nullptr) {
    return false;
  }

  auto *ShortCond = dyn_cast<ICmpInst>(Select->getCondition());
  if (ShortCond == nullptr || ShortCond->getPredicate() != ICmpInst::ICMP_EQ ||
      !isZero(ShortCond->getOperand(1))) {
    return false;
  }

  auto *LowBit = dyn_cast<BinaryOperator>(ShortCond->getOperand(0));
  if (LowBit == nullptr || LowBit->getOpcode() != Instruction::And ||
      !binaryOpHasOperand(LowBit, Slot) ||
      !(isConstantIntValue(LowBit->getOperand(0), 1) ||
        isConstantIntValue(LowBit->getOperand(1), 1))) {
    return false;
  }

  auto *ShortLen = dyn_cast<BinaryOperator>(Select->getTrueValue());
  auto *FullLen = dyn_cast<CallBase>(Select->getFalseValue());
  if (ShortLen == nullptr || ShortLen->getOpcode() != Instruction::And ||
      FullLen == nullptr || FullLen->arg_size() != 2) {
    return false;
  }

  bool IsDivByTwo = isCallTo(FullLen, "evm_div") &&
                    isSameValue(FullLen->getArgOperand(0), Slot) &&
                    isConstantIntValue(FullLen->getArgOperand(1), 2);
  bool IsShrByOne = isCallTo(FullLen, "evm_shr") &&
                    isConstantIntValue(FullLen->getArgOperand(0), 1) &&
                    isSameValue(FullLen->getArgOperand(1), Slot);
  if (!IsDivByTwo && !IsShrByOne) {
    return false;
  }

  return binaryOpHasOperand(ShortLen, FullLen) &&
         (isConstantIntValue(ShortLen->getOperand(0), 127) ||
          isConstantIntValue(ShortLen->getOperand(1), 127));
}

// Constant propagation folds the uint64 fit test of a *constant* length
//   length > 2^64 - 1          (length == C)
// into the still-branching equivalent
//   (2^64 - (C + 1)) >= (2^256 - C)
// because the 2^64 term is an evm_shl call that cannot be folded.  Recover the
// constant length C from that pair so the allocation evidence can be checked
// against it.
std::optional<uint64_t> matchFoldedUInt64FitLength(ICmpInst *Cmp) {
  if (Cmp == nullptr) {
    return std::nullopt;
  }
  for (unsigned I = 0; I < 2; ++I) {
    auto *Upper = dyn_cast<ConstantInt>(Cmp->getOperand(1 - I));
    if (Upper == nullptr || Upper->getValue().isNonNegative()) {
      continue;
    }
    // Upper is 2^256 - C in two's complement.
    APInt C = -Upper->getValue();
    if (C.isZero() || C.getActiveBits() > 32) {
      continue;
    }
    APInt Expected = (APInt(C.getBitWidth(), 1) << 64) - (C + 1);
    Value *Lower = Cmp->getOperand(I);
    if (auto *LowerConst = dyn_cast<ConstantInt>(Lower)) {
      if (LowerConst->getValue() == Expected) {
        return C.getZExtValue();
      }
      continue;
    }
    auto *Add = dyn_cast<BinaryOperator>(Lower);
    if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
      continue;
    }
    for (unsigned J = 0; J < 2; ++J) {
      auto *Offset = dyn_cast<ConstantInt>(Add->getOperand(1 - J));
      if (Offset != nullptr && Offset->getValue() == -(C + 1) &&
          isUInt64LimitValue(Add->getOperand(J))) {
        return C.getZExtValue();
      }
    }
  }
  return std::nullopt;
}

std::optional<CheckedBoundsMatch>
matchMemoryAllocationBounds(const NormalizedCondition &FailureCond,
                            const SolidityRevertMatch &RevertMatch,
                            BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Length = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
      isUInt64Limit(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isUInt64Limit(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
             isUInt64Max(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isUInt64Max(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
             isUInt64Max(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             isUInt64Max(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    std::optional<uint64_t> Folded = matchFoldedUInt64FitLength(Cmp);
    if (!Folded.has_value()) {
      return std::nullopt;
    }
    Length = ConstantInt::get(Cmp->getOperand(1)->getType(), *Folded);
  } else {
    return std::nullopt;
  }

  if (!hasMemoryAllocationSizeComputation(SuccessBlock, Length)) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"memory_allocation_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Length},
                            RevertMatch.PanicCode,
                            true};
}

std::optional<CheckedBoundsMatch>
matchStorageByteArrayLengthBounds(const NormalizedCondition &FailureCond,
                                  const SolidityRevertMatch &RevertMatch,
                                  BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Length = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
      isUInt64Limit(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isUInt64Limit(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
             isUInt64Max(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             isUInt64Max(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else {
    return std::nullopt;
  }

  if (!hasStorageByteArrayCopyToStorageSuccess(SuccessBlock, Length) &&
      !hasDirectStorageByteArrayCopyToStorageSuccess(SuccessBlock, Length)) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"storage_byte_array_length_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Length},
                            RevertMatch.PanicCode,
                            true};
}

BinaryOperator *findStorageArrayLengthIncrementStore(BasicBlock *SuccessBlock,
                                                     Value *Length) {
  // Solidity guards dynamic storage array push by checking the old length
  // before writing oldLength + 1 back to the same storage length slot.
  auto *LengthLoad = dyn_cast_or_null<CallBase>(Length);
  if (SuccessBlock == nullptr || LengthLoad == nullptr ||
      !isCallTo(LengthLoad, "evm_sload") || LengthLoad->arg_size() != 1) {
    return nullptr;
  }

  Value *Slot = LengthLoad->getArgOperand(0);
  Value *One = ConstantInt::get(Length->getType(), 1);
  BinaryOperator *Increment = findCommutativeBinaryOpInBlock(
      SuccessBlock, Instruction::Add, Length, One);
  if (Increment == nullptr) {
    return nullptr;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Store = dyn_cast<CallBase>(&I);
    if (Store == nullptr || !isCallTo(Store, "evm_sstore") ||
        Store->arg_size() != 2) {
      continue;
    }
    if (isSameValue(Store->getArgOperand(0), Slot) &&
        isSameValue(Store->getArgOperand(1), Increment)) {
      return Increment;
    }
  }
  return nullptr;
}

std::optional<CheckedBoundsMatch>
matchStorageArrayLengthBounds(const NormalizedCondition &FailureCond,
                              const SolidityRevertMatch &RevertMatch,
                              BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Length = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
      isUInt64LimitValue(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isUInt64LimitValue(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
             isUInt64Max(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             isUInt64Max(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else {
    return std::nullopt;
  }

  BinaryOperator *Increment =
      findStorageArrayLengthIncrementStore(SuccessBlock, Length);
  if (Increment == nullptr) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{
      "storage_array_length_bounds",
      "",
      nullptr,
      nullptr,
      nullptr,
      RevertMatch.Revert,
      {Length, ConstantInt::get(Length->getType(), 1), Increment},
      RevertMatch.PanicCode,
      true};
}

std::optional<CheckedBoundsMatch>
matchFixedMemoryAllocationPointerBounds(const NormalizedCondition &FailureCond,
                                        const SolidityRevertMatch &RevertMatch,
                                        BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *OldPtr = nullptr;
  std::optional<uint64_t> Size;
  bool StrictUpperBound = false;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    OldPtr = Cmp->getOperand(0);
    Size = matchUInt64LimitMinus(Cmp->getOperand(1));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE) {
    OldPtr = Cmp->getOperand(1);
    Size = matchUInt64LimitMinus(Cmp->getOperand(0));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT) {
    OldPtr = Cmp->getOperand(0);
    Size = matchUInt64LimitMinusStrictUpper(Cmp->getOperand(1));
    StrictUpperBound = true;
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT) {
    OldPtr = Cmp->getOperand(1);
    Size = matchUInt64LimitMinusStrictUpper(Cmp->getOperand(0));
    StrictUpperBound = true;
  }

  if (OldPtr == nullptr || !Size.has_value()) {
    return std::nullopt;
  }
  if (!StrictUpperBound && !isFreeMemoryPointerLoad(OldPtr)) {
    return std::nullopt;
  }

  Value *SizeValue = ConstantInt::get(OldPtr->getType(), *Size);
  BinaryOperator *NewPtr = findCommutativeBinaryOpInBlock(
      SuccessBlock, Instruction::Add, OldPtr, SizeValue);
  if (NewPtr == nullptr) {
    NewPtr = findCommutativeBinaryOpInBlock(Cmp->getParent(), Instruction::Add,
                                            OldPtr, SizeValue);
  }
  if (NewPtr == nullptr ||
      (findFreeMemoryPointerStore(SuccessBlock, NewPtr) == nullptr &&
       findMemoryPointerStoreForLoad(SuccessBlock, OldPtr, NewPtr) ==
           nullptr)) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"memory_allocation_pointer_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {OldPtr, SizeValue, NewPtr},
                            RevertMatch.PanicCode,
                            true};
}

std::optional<CheckedBoundsMatch> matchZeroSizeMemoryAllocationPointerBounds(
    const NormalizedCondition &FailureCond,
    const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *NewPtr = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGT &&
      isUInt64Max(Cmp->getOperand(1))) {
    NewPtr = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT &&
             isUInt64Max(Cmp->getOperand(0))) {
    NewPtr = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGE &&
             isUInt64Limit(Cmp->getOperand(1))) {
    NewPtr = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
             isUInt64Limit(Cmp->getOperand(0))) {
    NewPtr = Cmp->getOperand(1);
  } else {
    return std::nullopt;
  }

  if (findFreeMemoryPointerStore(SuccessBlock, NewPtr) == nullptr) {
    return std::nullopt;
  }

  Value *ZeroSize = ConstantInt::get(NewPtr->getType(), 0);
  return CheckedBoundsMatch{"memory_allocation_pointer_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {NewPtr, ZeroSize, NewPtr},
                            RevertMatch.PanicCode,
                            true};
}

std::optional<CheckedBoundsMatch>
matchStorageBytesEncoding(Value *BranchCondition, bool FailureWhenCondTrue,
                          const SolidityRevertMatch &RevertMatch) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x22) {
    return std::nullopt;
  }

  auto *Xor = dyn_cast_or_null<BinaryOperator>(BranchCondition);
  if (Xor == nullptr || Xor->getOpcode() != Instruction::Xor ||
      !Xor->getType()->isIntegerTy(1)) {
    return std::nullopt;
  }

  ICmpInst *LenCmp = nullptr;
  TruncInst *SlotLowBit = nullptr;
  for (Value *Operand : {Xor->getOperand(0), Xor->getOperand(1)}) {
    if (auto *Cmp = dyn_cast<ICmpInst>(Operand)) {
      LenCmp = Cmp;
      continue;
    }
    if (auto *Trunc = dyn_cast<TruncInst>(Operand)) {
      SlotLowBit = Trunc;
      continue;
    }
    return std::nullopt;
  }

  if (LenCmp == nullptr || SlotLowBit == nullptr ||
      !SlotLowBit->getType()->isIntegerTy(1)) {
    return std::nullopt;
  }

  Value *Length = nullptr;
  bool ConditionMeansFailure = false;
  if (LenCmp->getPredicate() == ICmpInst::ICMP_UGT &&
      isConstantIntValue(LenCmp->getOperand(1), 31)) {
    Length = LenCmp->getOperand(0);
    ConditionMeansFailure = true;
  } else if (LenCmp->getPredicate() == ICmpInst::ICMP_ULT &&
             isConstantIntValue(LenCmp->getOperand(1), 32)) {
    Length = LenCmp->getOperand(0);
    ConditionMeansFailure = false;
  } else {
    return std::nullopt;
  }

  if (ConditionMeansFailure != FailureWhenCondTrue ||
      !matchStorageBytesLength(Length, SlotLowBit->getOperand(0))) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"storage_bytes_encoding",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {SlotLowBit->getOperand(0), Length},
                            RevertMatch.PanicCode,
                            true};
}

std::optional<CheckedBoundsMatch> matchMemoryAllocationPointerBounds(
    Value *BranchCondition, bool FailureWhenCondTrue,
    const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x41) {
    return std::nullopt;
  }

  auto *Combiner = dyn_cast_or_null<BinaryOperator>(BranchCondition);
  if (Combiner == nullptr || !Combiner->getType()->isIntegerTy(1)) {
    return std::nullopt;
  }

  Instruction::BinaryOps ExpectedCombiner =
      FailureWhenCondTrue ? Instruction::Or : Instruction::And;
  if (Combiner->getOpcode() != ExpectedCombiner) {
    return std::nullopt;
  }

  Value *RangeCheckedPtr = nullptr;
  Value *RangeCheckedBase = nullptr;
  Value *NoWrapCheckedPtr = nullptr;
  Value *OldPtr = nullptr;
  Value *NoWrapLimit = nullptr;
  Value *NoWrapInitialFreePointerRoundedBase = nullptr;
  std::optional<uint64_t> RangeCheckedTotalSize;
  std::optional<uint64_t> NoWrapStrictUpperSize;
  for (Value *Operand : {Combiner->getOperand(0), Combiner->getOperand(1)}) {
    auto *Cmp = dyn_cast<ICmpInst>(Operand);
    if (Cmp == nullptr) {
      return std::nullopt;
    }
    if (FailureWhenCondTrue) {
      // Solidity finalizeAllocation uses:
      //   or(gt(newFreePtr, uint64max), lt(newFreePtr, memPtr))
      if (Cmp->getPredicate() == ICmpInst::ICMP_UGT &&
          isUInt64Max(Cmp->getOperand(1))) {
        RangeCheckedPtr = Cmp->getOperand(0);
        continue;
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_UGT) {
        std::optional<uint64_t> TotalSize =
            matchUInt64LimitMinusStrictUpper(Cmp->getOperand(1));
        if (TotalSize.has_value()) {
          RangeCheckedBase = Cmp->getOperand(0);
          RangeCheckedTotalSize = TotalSize;
          continue;
        }
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_UGT) {
        std::optional<uint64_t> Size =
            matchWrappingAddStrictUpper(Cmp->getOperand(1));
        if (Size.has_value()) {
          if (*Size == 128) {
            OldPtr = ConstantInt::get(Cmp->getOperand(0)->getType(), 128);
            NoWrapInitialFreePointerRoundedBase = Cmp->getOperand(0);
            continue;
          }
          OldPtr = Cmp->getOperand(0);
          NoWrapStrictUpperSize = Size;
          continue;
        }
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_UGE &&
          isUInt64Limit(Cmp->getOperand(1))) {
        RangeCheckedPtr = Cmp->getOperand(0);
        continue;
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_ULT) {
        NoWrapCheckedPtr = Cmp->getOperand(0);
        OldPtr = Cmp->getOperand(1);
        continue;
      }
    } else {
      if (Cmp->getPredicate() == ICmpInst::ICMP_ULT &&
          isUInt64Limit(Cmp->getOperand(1))) {
        RangeCheckedPtr = Cmp->getOperand(0);
        continue;
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_ULE &&
          isUInt64Max(Cmp->getOperand(1))) {
        RangeCheckedPtr = Cmp->getOperand(0);
        continue;
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_UGE) {
        NoWrapCheckedPtr = Cmp->getOperand(0);
        OldPtr = Cmp->getOperand(1);
        continue;
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_ULT &&
          Cmp->getOperand(0)->getType()->isPointerTy()) {
        std::optional<uint64_t> Size =
            matchWrappingPointerStrictUpper(Cmp->getOperand(1));
        Value *OldPtrInt = findPtrToIntInBlock(Combiner->getParent(),
                                               Cmp->getOperand(0));
        if (Size.has_value() && OldPtrInt != nullptr) {
          OldPtr = OldPtrInt;
          NoWrapStrictUpperSize = Size;
          continue;
        }
      }
      if (Cmp->getPredicate() == ICmpInst::ICMP_ULT) {
        OldPtr = Cmp->getOperand(0);
        NoWrapLimit = Cmp->getOperand(1);
        continue;
      }
    }
    return std::nullopt;
  }

  if ((RangeCheckedPtr == nullptr && RangeCheckedBase == nullptr) ||
      OldPtr == nullptr) {
    return std::nullopt;
  }
  if (!FailureWhenCondTrue && !isFreeMemoryPointerLoad(OldPtr) &&
      !isFreeMemoryAllocationBase(OldPtr)) {
    return std::nullopt;
  }

  BasicBlock *GuardBlock = Combiner->getParent();
  Value *NewPtr = RangeCheckedPtr;
  Value *Size = nullptr;
  Value *SharedBase = nullptr;
  uint64_t OffsetDelta = 0;
  bool UsesOffsetPair = false;

  if (NewPtr == nullptr) {
    if (!RangeCheckedTotalSize.has_value()) {
      return std::nullopt;
    }
    Value *TotalSizeValue =
        ConstantInt::get(RangeCheckedBase->getType(), *RangeCheckedTotalSize);
    auto *FoundNewPtr = findCommutativeBinaryOpInBlock(
        GuardBlock, Instruction::Add, RangeCheckedBase, TotalSizeValue);
    if (FoundNewPtr == nullptr) {
      FoundNewPtr = findCommutativeBinaryOpInBlock(
          SuccessBlock, Instruction::Add, RangeCheckedBase, TotalSizeValue);
    }
    NewPtr = FoundNewPtr;
  }

  auto *NewPtrAdd = dyn_cast_or_null<BinaryOperator>(NewPtr);
  if (NewPtrAdd == nullptr || NewPtrAdd->getOpcode() != Instruction::Add) {
    return std::nullopt;
  }

  if (binaryOpHasOperand(NewPtrAdd, OldPtr)) {
    Size = isSameValue(NewPtrAdd->getOperand(0), OldPtr)
               ? NewPtrAdd->getOperand(1)
               : NewPtrAdd->getOperand(0);
  } else if (matchConstantOffsetAllocationDelta(NewPtr, OldPtr, SharedBase,
                                                OffsetDelta)) {
    Size = ConstantInt::get(NewPtr->getType(), OffsetDelta);
    UsesOffsetPair = true;
  } else {
    return std::nullopt;
  }

  if (RangeCheckedBase != nullptr) {
    if (SharedBase == nullptr) {
      std::optional<uint64_t> NewOffset =
          getOffsetFromBase(NewPtr, RangeCheckedBase);
      std::optional<uint64_t> OldOffset =
          getOffsetFromBase(OldPtr, RangeCheckedBase);
      if (!NewOffset.has_value() || !OldOffset.has_value() ||
          *NewOffset <= *OldOffset) {
        return std::nullopt;
      }
      SharedBase = RangeCheckedBase;
    }
    if (!isSameValue(SharedBase, RangeCheckedBase)) {
      return std::nullopt;
    }
  }

  if (NoWrapCheckedPtr != nullptr && !isSameValue(NewPtr, NoWrapCheckedPtr)) {
    return std::nullopt;
  }

  if (NoWrapLimit != nullptr) {
    auto *SizeConst = dyn_cast<ConstantInt>(Size);
    auto *LimitConst = dyn_cast<ConstantInt>(NoWrapLimit);
    if (SizeConst == nullptr || LimitConst == nullptr) {
      return std::nullopt;
    }
    APInt ExpectedLimit = -SizeConst->getValue();
    if (LimitConst->getValue() != ExpectedLimit) {
      return std::nullopt;
    }
  }
  if (NoWrapInitialFreePointerRoundedBase != nullptr &&
      !isRoundedMemoryAllocationSizeFromBase(
          Size, NoWrapInitialFreePointerRoundedBase)) {
    return std::nullopt;
  }
  if (NoWrapStrictUpperSize.has_value()) {
    auto *SizeConst = dyn_cast<ConstantInt>(Size);
    if (SizeConst == nullptr ||
        SizeConst->getValue() != *NoWrapStrictUpperSize) {
      return std::nullopt;
    }
  }

  bool HasFreePointerStore =
      findFreeMemoryPointerStore(SuccessBlock, NewPtr) != nullptr;
  bool HasUniformInitialFreePointerStore =
      isConstantIntValueOrUniformArg(OldPtr, 128) &&
      findUniformFreeMemoryPointerStore(SuccessBlock, NewPtr) != nullptr;
  bool HasFinalizeAlloc = isFreeMemoryAllocationBase(OldPtr) &&
                          findFinalizeAllocCall(SuccessBlock, OldPtr, Size) !=
                              nullptr;
  bool HasSolidityAllocationMarker =
      isFreeMemoryAllocationBase(OldPtr) &&
      findSolidityMemoryAllocationCall(SuccessBlock, OldPtr, Size) != nullptr;
  if (!isSupportedMemoryAllocationSizeWithUniformArg(Size) ||
      (!HasFreePointerStore && !HasUniformInitialFreePointerStore &&
       !HasFinalizeAlloc && !HasSolidityAllocationMarker &&
       findMemoryPointerStoreForLoad(SuccessBlock, OldPtr, NewPtr) == nullptr &&
       !(UsesOffsetPair && hasMemoryPointerStoreTransition(
                               GuardBlock, SuccessBlock, OldPtr, NewPtr)))) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"memory_allocation_pointer_bounds",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {OldPtr, Size, NewPtr},
                            RevertMatch.PanicCode,
                            true};
}

} // namespace notdec::passes::evm::detail
