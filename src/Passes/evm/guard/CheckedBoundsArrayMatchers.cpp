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


bool isCalldataArrayIndexScale(Value *V, Value *Index) {
  auto *Call = dyn_cast_or_null<CallBase>(V);
  if (Call != nullptr && isCallTo(Call, "evm_shl") && Call->arg_size() == 2) {
    return isConstantIntValue(Call->getArgOperand(0), 5) &&
           isSameValue(Call->getArgOperand(1), Index);
  }

  auto *Op = dyn_cast_or_null<BinaryOperator>(V);
  if (Op == nullptr) {
    return false;
  }
  if (Op->getOpcode() == Instruction::Shl) {
    return isSameValue(Op->getOperand(0), Index) &&
           isConstantIntValue(Op->getOperand(1), 5);
  }
  if (Op->getOpcode() == Instruction::Mul) {
    return (isSameValue(Op->getOperand(0), Index) &&
            isConstantIntValue(Op->getOperand(1), 32)) ||
           (isSameValue(Op->getOperand(1), Index) &&
            isConstantIntValue(Op->getOperand(0), 32));
  }
  return false;
}

bool isCalldataArrayElementOffset(Value *V, Value *Index) {
  if (isCalldataArrayIndexScale(V, Index)) {
    return true;
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(V);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }
  return isCalldataArrayIndexScale(Add->getOperand(0), Index) ||
         isCalldataArrayIndexScale(Add->getOperand(1), Index);
}

bool isCalldataPointer(Value *Ptr) {
  Ptr = Ptr == nullptr ? nullptr : Ptr->stripPointerCasts();
  if (auto *Arg = dyn_cast_or_null<Argument>(Ptr)) {
    return Arg->getName() == "calldata";
  }

  auto *Call = dyn_cast_or_null<CallBase>(Ptr);
  if (Call != nullptr && isCallTo(Call, "notdec_evm_calldata_min_size") &&
      Call->arg_size() >= 1) {
    return isCalldataPointer(Call->getArgOperand(0));
  }

  auto *GEP = dyn_cast_or_null<GEPOperator>(Ptr);
  return GEP != nullptr && isCalldataPointer(GEP->getPointerOperand());
}

bool isCalldataAddress(Value *V) {
  if (V == nullptr) {
    return false;
  }
  V = V->stripPointerCasts();
  if (isCalldataPointer(V)) {
    return true;
  }

  if (auto *PTI = dyn_cast<PtrToIntInst>(V)) {
    return isCalldataPointer(PTI->getOperand(0));
  }

  if (auto *BO = dyn_cast<BinaryOperator>(V)) {
    if (BO->getOpcode() != Instruction::Add) {
      return false;
    }
    return isCalldataAddress(BO->getOperand(0)) ||
           isCalldataAddress(BO->getOperand(1));
  }

  if (auto *ITP = dyn_cast<IntToPtrInst>(V)) {
    return isCalldataAddress(ITP->getOperand(0));
  }

  return false;
}

bool isCalldataLoad(Value *V) {
  auto *Load = dyn_cast_or_null<LoadInst>(V);
  return Load != nullptr && Load->getType()->isIntegerTy(256) &&
         isCalldataAddress(Load->getPointerOperand());
}

bool calldataAddressUsesArrayElementOffset(Value *V, Value *Index) {
  if (V == nullptr) {
    return false;
  }
  V = V->stripPointerCasts();

  if (isCalldataArrayElementOffset(V, Index)) {
    return true;
  }

  if (auto *ITP = dyn_cast<IntToPtrInst>(V)) {
    return calldataAddressUsesArrayElementOffset(ITP->getOperand(0), Index);
  }

  if (auto *BO = dyn_cast<BinaryOperator>(V)) {
    if (BO->getOpcode() != Instruction::Add) {
      return false;
    }
    return calldataAddressUsesArrayElementOffset(BO->getOperand(0), Index) ||
           calldataAddressUsesArrayElementOffset(BO->getOperand(1), Index);
  }

  auto *GEP = dyn_cast<GEPOperator>(V);
  if (GEP == nullptr) {
    return false;
  }
  for (Value *Offset : GEP->indices()) {
    if (isCalldataArrayElementOffset(Offset, Index)) {
      return true;
    }
  }
  return calldataAddressUsesArrayElementOffset(GEP->getPointerOperand(), Index);
}

bool hasCalldataArrayElementLoad(BasicBlock *SuccessBlock, Value *Index) {
  if (SuccessBlock == nullptr || Index == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call != nullptr && isCallTo(Call, "evm_calldataload") &&
        Call->arg_size() == 2 &&
        isCalldataArrayElementOffset(Call->getArgOperand(1), Index)) {
      return true;
    }
    auto *Load = dyn_cast<LoadInst>(&I);
    if (Load != nullptr && isCalldataAddress(Load->getPointerOperand()) &&
        calldataAddressUsesArrayElementOffset(Load->getPointerOperand(),
                                             Index)) {
      return true;
    }
  }
  return false;
}

bool isMemoryArrayIndexScale(Value *V, Value *Index) {
  auto *Op = dyn_cast_or_null<BinaryOperator>(V);
  if (Op == nullptr) {
    return false;
  }
  if (Op->getOpcode() == Instruction::Shl) {
    return isSameValue(Op->getOperand(0), Index) &&
           isConstantIntValue(Op->getOperand(1), 5);
  }
  if (Op->getOpcode() != Instruction::Mul) {
    return false;
  }

  ConstantInt *Scale = nullptr;
  if (isSameValue(Op->getOperand(0), Index)) {
    Scale = dyn_cast<ConstantInt>(Op->getOperand(1));
  } else if (isSameValue(Op->getOperand(1), Index)) {
    Scale = dyn_cast<ConstantInt>(Op->getOperand(0));
  }
  if (Scale == nullptr) {
    return false;
  }

  const APInt &ScaleValue = Scale->getValue();
  return ScaleValue.uge(32) && ScaleValue.urem(32) == 0;
}

bool valueUsesMemoryArrayIndexScale(Value *V, Value *Scale, unsigned Depth,
                                    SmallPtrSetImpl<Value *> &Seen) {
  if (V == nullptr || Scale == nullptr || Depth == 0 ||
      !Seen.insert(V).second) {
    return false;
  }
  if (isSameValue(V, Scale)) {
    return true;
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(V);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }
  return valueUsesMemoryArrayIndexScale(Add->getOperand(0), Scale, Depth - 1,
                                        Seen) ||
         valueUsesMemoryArrayIndexScale(Add->getOperand(1), Scale, Depth - 1,
                                        Seen);
}

bool valueUsesMemoryArrayIndexScale(Value *V, Value *Scale) {
  SmallPtrSet<Value *, 8> Seen;
  return valueUsesMemoryArrayIndexScale(V, Scale, 4, Seen);
}

bool hasMemoryArrayElementAccess(BasicBlock *SuccessBlock, Value *Index) {
  if (SuccessBlock == nullptr || Index == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    if (!isMemoryArrayIndexScale(&I, Index)) {
      continue;
    }

    for (Instruction &UseI : *SuccessBlock) {
      auto *Call = dyn_cast<CallBase>(&UseI);
      if (Call == nullptr) {
        continue;
      }
      for (Value *Arg : Call->args()) {
        if (valueUsesMemoryArrayIndexScale(Arg, &I)) {
          return true;
        }
      }
    }
  }
  return false;
}

ConstantInt *getArrayLengthFromMaxIndex(Value *V) {
  auto *MaxIndex = dyn_cast_or_null<ConstantInt>(V);
  if (MaxIndex == nullptr || MaxIndex->getValue().isAllOnes()) {
    return nullptr;
  }
  return cast<ConstantInt>(
      ConstantInt::get(MaxIndex->getType(), MaxIndex->getValue() + 1));
}

bool isStorageArrayIndexScale(Value *V, Value *Index) {
  if (isSameValue(V, Index)) {
    return true;
  }

  auto *Op = dyn_cast_or_null<BinaryOperator>(V);
  if (Op == nullptr) {
    return false;
  }

  if (Op->getOpcode() == Instruction::Mul) {
    auto *RHS = dyn_cast<ConstantInt>(Op->getOperand(1));
    auto *LHS = dyn_cast<ConstantInt>(Op->getOperand(0));
    return (isSameValue(Op->getOperand(0), Index) && RHS != nullptr &&
            !RHS->isZero()) ||
           (isSameValue(Op->getOperand(1), Index) && LHS != nullptr &&
            !LHS->isZero());
  }

  if (Op->getOpcode() == Instruction::UDiv) {
    auto *Divisor = dyn_cast<ConstantInt>(Op->getOperand(1));
    return isSameValue(Op->getOperand(0), Index) && Divisor != nullptr &&
           !Divisor->isZero();
  }

  return false;
}

bool isFixedStorageArraySlotOffset(Value *V, Value *Index) {
  auto *Add = dyn_cast_or_null<BinaryOperator>(V);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return false;
  }

  // Fixed storage arrays use a constant data slot plus an index-derived offset.
  // Dynamic arrays are handled through their sload length guard above.
  return (isStorageArrayIndexScale(Add->getOperand(0), Index) &&
          isa<ConstantInt>(Add->getOperand(1))) ||
         (isStorageArrayIndexScale(Add->getOperand(1), Index) &&
          isa<ConstantInt>(Add->getOperand(0)));
}

bool hasFixedStorageArrayElementAccess(BasicBlock *SuccessBlock, Value *Index) {
  if (SuccessBlock == nullptr || Index == nullptr) {
    return false;
  }

  for (Instruction &I : *SuccessBlock) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr) {
      continue;
    }

    if (isCallTo(Call, "evm_sload") && Call->arg_size() == 1 &&
        isFixedStorageArraySlotOffset(Call->getArgOperand(0), Index)) {
      return true;
    }

    if (isCallTo(Call, "evm_sstore") && Call->arg_size() == 2 &&
        isFixedStorageArraySlotOffset(Call->getArgOperand(0), Index)) {
      return true;
    }
  }
  return false;
}

std::optional<CheckedBoundsMatch>
matchArrayBounds(const NormalizedCondition &FailureCond,
                 const SolidityRevertMatch &RevertMatch,
                 BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x32) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *Index = nullptr;
  Value *Length = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    Index = Cmp->getOperand(0);
    Length = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE) {
    Index = Cmp->getOperand(1);
    Length = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT) {
    Index = Cmp->getOperand(0);
    Length = getArrayLengthFromMaxIndex(Cmp->getOperand(1));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT) {
    Index = Cmp->getOperand(1);
    Length = getArrayLengthFromMaxIndex(Cmp->getOperand(0));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_EQ &&
             (isZero(Cmp->getOperand(0)) || isZero(Cmp->getOperand(1)))) {
    Length =
        isZero(Cmp->getOperand(0)) ? Cmp->getOperand(1) : Cmp->getOperand(0);
    Index = ConstantInt::get(Length->getType(), 0);
  } else {
    return std::nullopt;
  }

  StringRef Kind = "array_bounds_unknown";
  if (isCalldataLoad(Length)) {
    Kind = "array_bounds_calldata";
  } else if (std::optional<EvmMemoryLoad> Load = matchEvmMemoryLoad(Length)) {
    Kind = isCalldataAddress(Load->Address) ? "array_bounds_calldata"
                                            : "array_bounds_memory";
  } else if (auto *LengthCall = dyn_cast<CallBase>(Length)) {
    if (isCallTo(LengthCall, "evm_calldataload")) {
      Kind = "array_bounds_calldata";
    } else if (isCallTo(LengthCall, "evm_sload")) {
      Kind = "array_bounds_storage";
    }
  }

  if (Kind == "array_bounds_unknown") {
    if (hasCalldataArrayElementLoad(SuccessBlock, Index)) {
      Kind = "array_bounds_calldata";
    } else if (hasMemoryArrayElementAccess(SuccessBlock, Index)) {
      Kind = "array_bounds_memory";
    } else if (hasFixedStorageArrayElementAccess(SuccessBlock, Index)) {
      Kind = "array_bounds_storage";
    } else {
      return std::nullopt;
    }
  }

  return CheckedBoundsMatch{Kind,
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Index, Length},
                            RevertMatch.PanicCode,
                            true};
}

bool isSmallEnumMemberCount(Value *V) {
  auto *C = dyn_cast_or_null<ConstantInt>(V);
  if (C == nullptr) {
    return false;
  }
  const APInt &Count = C->getValue();
  return !Count.isZero() && Count.ule(256);
}

ConstantInt *getEnumMemberCountFromMax(Value *V) {
  auto *C = dyn_cast_or_null<ConstantInt>(V);
  if (C == nullptr || C->getValue().uge(255)) {
    return nullptr;
  }

  return cast<ConstantInt>(ConstantInt::get(C->getType(), C->getValue() + 1));
}

std::optional<CheckedBoundsMatch>
matchEnumConversion(const NormalizedCondition &FailureCond,
                    const SolidityRevertMatch &RevertMatch) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x21) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *EnumValue = nullptr;
  Value *MemberCount = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    EnumValue = Cmp->getOperand(0);
    MemberCount = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE) {
    EnumValue = Cmp->getOperand(1);
    MemberCount = Cmp->getOperand(0);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_UGT) {
    EnumValue = Cmp->getOperand(0);
    MemberCount = getEnumMemberCountFromMax(Cmp->getOperand(1));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT) {
    EnumValue = Cmp->getOperand(1);
    MemberCount = getEnumMemberCountFromMax(Cmp->getOperand(0));
  } else {
    return std::nullopt;
  }

  if (!isSmallEnumMemberCount(MemberCount)) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"enum_conversion",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {EnumValue, MemberCount},
                            RevertMatch.PanicCode,
                            true};
}

bool blockComputesLengthMinusOne(BasicBlock *BB, Value *Length) {
  if (BB == nullptr || Length == nullptr) {
    return false;
  }

  for (Instruction &I : *BB) {
    auto *Add = dyn_cast<BinaryOperator>(&I);
    if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
      continue;
    }

    Value *Other = nullptr;
    if (isAllOnes(Add->getOperand(0))) {
      Other = Add->getOperand(1);
    } else if (isAllOnes(Add->getOperand(1))) {
      Other = Add->getOperand(0);
    } else {
      continue;
    }

    if (isSameValue(Other, Length)) {
      return true;
    }

    auto *BaseAdd = dyn_cast<BinaryOperator>(Other);
    if (BaseAdd != nullptr && BaseAdd->getOpcode() == Instruction::Add &&
        binaryOpHasOperand(BaseAdd, Length)) {
      return true;
    }
  }
  return false;
}

std::optional<CheckedBoundsMatch>
matchEmptyArrayPop(const NormalizedCondition &FailureCond,
                   const SolidityRevertMatch &RevertMatch,
                   BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x31) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_EQ) {
    return std::nullopt;
  }

  Value *Length = nullptr;
  if (isZero(Cmp->getOperand(0))) {
    Length = Cmp->getOperand(1);
  } else if (isZero(Cmp->getOperand(1))) {
    Length = Cmp->getOperand(0);
  } else {
    return std::nullopt;
  }

  auto *LengthCall = dyn_cast_or_null<CallBase>(Length);
  if (LengthCall == nullptr || !isCallTo(LengthCall, "evm_sload") ||
      !blockComputesLengthMinusOne(SuccessBlock, Length)) {
    return std::nullopt;
  }

  return CheckedBoundsMatch{"empty_array_pop_storage",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Length},
                            RevertMatch.PanicCode,
                            true};
}

} // namespace notdec::passes::evm::detail
