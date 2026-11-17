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


// Solidity signed add/sub guards can be lowered as a success condition feeding
// the non-revert edge. Keep these matchers tied to that codegen shape.
bool matchSignedNegative(Value *V, Value *&Input) {
  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_SLT ||
      !isZero(Cmp->getOperand(1))) {
    return false;
  }
  Input = Cmp->getOperand(0);
  return true;
}

bool matchSignedNonNegative(Value *V, Value *&Input) {
  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr) {
    return false;
  }
  if (Cmp->getPredicate() == ICmpInst::ICMP_SGE && isZero(Cmp->getOperand(1))) {
    Input = Cmp->getOperand(0);
    return true;
  }
  if (Cmp->getPredicate() == ICmpInst::ICMP_SGT &&
      isAllOnes(Cmp->getOperand(1))) {
    Input = Cmp->getOperand(0);
    return true;
  }
  return false;
}

bool matchSignedSubSuccessFirstOr(Value *V, BinaryOperator *&Sub, Value *&X,
                                  Value *&Y) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *MaybeY = nullptr;
    if (!matchSignedNegative(Or->getOperand(I), MaybeY)) {
      continue;
    }
    auto *Cmp = dyn_cast<ICmpInst>(Or->getOperand(1 - I));
    if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_SLE) {
      continue;
    }
    auto *MaybeSub = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
    if (MaybeSub == nullptr || MaybeSub->getOpcode() != Instruction::Sub ||
        !isSameValue(MaybeSub->getOperand(1), MaybeY) ||
        !isSameValue(Cmp->getOperand(1), MaybeSub->getOperand(0))) {
      continue;
    }
    Sub = MaybeSub;
    X = MaybeSub->getOperand(0);
    Y = MaybeY;
    return true;
  }
  return false;
}

bool matchSignedSubSuccessSecondOr(Value *V, BinaryOperator *Sub, Value *X,
                                   Value *Y) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *MaybeY = nullptr;
    if (!matchSignedNonNegative(Or->getOperand(I), MaybeY) ||
        !isSameValue(MaybeY, Y)) {
      continue;
    }
    auto *Cmp = dyn_cast<ICmpInst>(Or->getOperand(1 - I));
    if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_SGE ||
        !isSameValue(Cmp->getOperand(0), Sub) ||
        !isSameValue(Cmp->getOperand(1), X)) {
      continue;
    }
    return true;
  }
  return false;
}

BinaryOperator *matchSignedSubSuccessCondition(Value *V) {
  auto *And = dyn_cast_or_null<BinaryOperator>(V);
  if (And == nullptr || And->getOpcode() != Instruction::And) {
    return nullptr;
  }

  for (unsigned I = 0; I < 2; ++I) {
    BinaryOperator *Sub = nullptr;
    Value *X = nullptr;
    Value *Y = nullptr;
    if (matchSignedSubSuccessFirstOr(And->getOperand(I), Sub, X, Y) &&
        matchSignedSubSuccessSecondOr(And->getOperand(1 - I), Sub, X, Y)) {
      return Sub;
    }
  }
  return nullptr;
}

bool matchSignBit(Value *V, Value *Input) {
  auto *Shift = dyn_cast_or_null<BinaryOperator>(V);
  return Shift != nullptr && Shift->getOpcode() == Instruction::LShr &&
         isSameValue(Shift->getOperand(0), Input) &&
         isConstantIntValue(Shift->getOperand(1), 255);
}

bool matchSignedAddFailureZExt(Value *V, BinaryOperator *&Add, Value *&X,
                               Value *&Y, ICmpInst *&SumLessY) {
  auto *ZExt = dyn_cast_or_null<ZExtInst>(V);
  auto *And =
      ZExt == nullptr ? nullptr : dyn_cast<BinaryOperator>(ZExt->getOperand(0));
  if (And == nullptr || And->getOpcode() != Instruction::And) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    auto *Cmp = dyn_cast<ICmpInst>(And->getOperand(I));
    Value *MaybeX = nullptr;
    if (!matchSignedNonNegative(And->getOperand(1 - I), MaybeX) ||
        Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_SLT) {
      continue;
    }
    auto *MaybeAdd = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
    if (MaybeAdd == nullptr || MaybeAdd->getOpcode() != Instruction::Add ||
        !binaryOpHasOperand(MaybeAdd, MaybeX) ||
        !binaryOpHasOperand(MaybeAdd, Cmp->getOperand(1))) {
      continue;
    }
    Add = MaybeAdd;
    X = MaybeX;
    Y = Cmp->getOperand(1);
    SumLessY = Cmp;
    return true;
  }
  return false;
}

bool matchSignedAddFailureSelect(Value *V, BinaryOperator *Add, Value *X,
                                 ICmpInst *SumLessY) {
  auto *Select = dyn_cast_or_null<SelectInst>(V);
  if (Select == nullptr || !isSameValue(Select->getCondition(), SumLessY) ||
      !isZero(Select->getTrueValue())) {
    return false;
  }
  return matchSignBit(Select->getFalseValue(), X) &&
         isSameValue(SumLessY->getOperand(0), Add);
}

BinaryOperator *matchSignedAddSuccessCondition(Value *V) {
  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_EQ ||
      !isZero(Cmp->getOperand(1))) {
    return nullptr;
  }
  auto *Or = dyn_cast<BinaryOperator>(Cmp->getOperand(0));
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return nullptr;
  }

  for (unsigned I = 0; I < 2; ++I) {
    BinaryOperator *Add = nullptr;
    Value *X = nullptr;
    Value *Y = nullptr;
    ICmpInst *SumLessY = nullptr;
    if (matchSignedAddFailureZExt(Or->getOperand(I), Add, X, Y, SumLessY) &&
        matchSignedAddFailureSelect(Or->getOperand(1 - I), Add, X, SumLessY)) {
      return Add;
    }
  }
  return nullptr;
}

bool matchSignedMulMinValueSpecialCase(Value *V, BinaryOperator *&Mul,
                                       Value *&X, Value *&Y) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    auto *NonNegative = dyn_cast<ICmpInst>(Or->getOperand(I));
    auto *NotMin = dyn_cast<ICmpInst>(Or->getOperand(1 - I));
    if (NonNegative == nullptr ||
        NonNegative->getPredicate() != ICmpInst::ICMP_SGT ||
        !isAllOnes(NonNegative->getOperand(1)) || NotMin == nullptr ||
        NotMin->getPredicate() != ICmpInst::ICMP_NE ||
        !isShiftLeft255One(NotMin->getOperand(1))) {
      continue;
    }

    auto *CandidateMul =
        findBinaryOpInBlock(cast<Instruction>(V)->getParent(), Instruction::Mul,
                            NonNegative->getOperand(0), NotMin->getOperand(0));
    if (CandidateMul == nullptr) {
      CandidateMul = findBinaryOpInBlock(
          cast<Instruction>(V)->getParent(), Instruction::Mul,
          NotMin->getOperand(0), NonNegative->getOperand(0));
    }
    if (CandidateMul == nullptr) {
      continue;
    }
    Mul = CandidateMul;
    X = NonNegative->getOperand(0);
    Y = NotMin->getOperand(0);
    return true;
  }
  return false;
}

bool matchSignedMulDivisionCheck(Value *V, BinaryOperator *&Mul, Value *&X,
                                 Value *&Y) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    auto *Zero = dyn_cast<ICmpInst>(Or->getOperand(I));
    auto *Eq = dyn_cast<ICmpInst>(Or->getOperand(1 - I));
    if (Zero == nullptr || Zero->getPredicate() != ICmpInst::ICMP_EQ ||
        !isZero(Zero->getOperand(1)) || Eq == nullptr ||
        Eq->getPredicate() != ICmpInst::ICMP_EQ) {
      continue;
    }
    auto *Div = dyn_cast<CallBase>(Eq->getOperand(1));
    if (Div == nullptr || !isCallTo(Div, "evm_sdiv") || Div->arg_size() != 2 ||
        !isSameValue(Div->getArgOperand(1), Zero->getOperand(0))) {
      continue;
    }
    auto *CandidateMul = dyn_cast<BinaryOperator>(Div->getArgOperand(0));
    if (CandidateMul == nullptr ||
        CandidateMul->getOpcode() != Instruction::Mul ||
        !binaryOpHasOperand(CandidateMul, Zero->getOperand(0)) ||
        !binaryOpHasOperand(CandidateMul, Eq->getOperand(0))) {
      continue;
    }
    Mul = CandidateMul;
    X = Zero->getOperand(0);
    Y = Eq->getOperand(0);
    return true;
  }
  return false;
}

bool matchSignedDivMinValueOverflow(Value *V, Value *&X, Value *&Y) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    auto *NotMinusOne = dyn_cast<ICmpInst>(Or->getOperand(I));
    auto *NotMin = dyn_cast<ICmpInst>(Or->getOperand(1 - I));
    if (NotMinusOne == nullptr ||
        NotMinusOne->getPredicate() != ICmpInst::ICMP_NE ||
        !isAllOnes(NotMinusOne->getOperand(1)) || NotMin == nullptr ||
        NotMin->getPredicate() != ICmpInst::ICMP_NE ||
        !isShiftLeft255One(NotMin->getOperand(1))) {
      continue;
    }
    X = NotMin->getOperand(0);
    Y = NotMinusOne->getOperand(0);
    return true;
  }
  return false;
}

std::optional<CheckedBoundsMatch>
matchSignedCheckedArithmeticGuard(Value *BranchCondition,
                                  bool FailureWhenCondTrue,
                                  const SolidityRevertMatch &RevertMatch) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11 ||
      FailureWhenCondTrue) {
    return std::nullopt;
  }

  if (BinaryOperator *Sub = matchSignedSubSuccessCondition(BranchCondition)) {
    return CheckedBoundsMatch{"checked_sub",
                              "",
                              nullptr,
                              nullptr,
                              nullptr,
                              RevertMatch.Revert,
                              {Sub->getOperand(0), Sub->getOperand(1), Sub},
                              RevertMatch.PanicCode,
                              true};
  }

  if (BinaryOperator *Add = matchSignedAddSuccessCondition(BranchCondition)) {
    return CheckedBoundsMatch{"checked_add",
                              "",
                              nullptr,
                              nullptr,
                              nullptr,
                              RevertMatch.Revert,
                              {Add->getOperand(0), Add->getOperand(1), Add},
                              RevertMatch.PanicCode,
                              true};
  }

  BinaryOperator *Mul = nullptr;
  Value *X = nullptr;
  Value *Y = nullptr;
  if (matchSignedMulMinValueSpecialCase(BranchCondition, Mul, X, Y) ||
      matchSignedMulDivisionCheck(BranchCondition, Mul, X, Y)) {
    return CheckedBoundsMatch{"checked_mul", "",
                              nullptr,       nullptr,
                              nullptr,       RevertMatch.Revert,
                              {X, Y, Mul},   RevertMatch.PanicCode,
                              true};
  }

  if (matchSignedDivMinValueOverflow(BranchCondition, X, Y)) {
    return CheckedBoundsMatch{"checked_div", "",
                              nullptr,       nullptr,
                              nullptr,       RevertMatch.Revert,
                              {X, Y},        RevertMatch.PanicCode,
                              true};
  }

  return std::nullopt;
}

std::optional<CheckedBoundsMatch>
matchCheckedArithmetic(const NormalizedCondition &FailureCond,
                       const SolidityRevertMatch &RevertMatch,
                       BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value()) {
    return std::nullopt;
  }

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *LHS = Cmp->getOperand(0);
  Value *RHS = Cmp->getOperand(1);
  ICmpInst::Predicate Pred = FailureCond.Predicate;

  if (*RevertMatch.PanicCode == 0x11) {
    BinaryOperator *BoundedOp = nullptr;
    ConstantInt *MaxValue = nullptr;
    Value *NegatedInput = nullptr;
    if (matchSignedNegationGuard(FailureCond, SuccessBlock, BoundedOp,
                                 NegatedInput)) {
      auto *Zero = ConstantInt::get(BoundedOp->getType(), 0);
      return CheckedBoundsMatch{"checked_sub",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {Zero, NegatedInput, BoundedOp},
                                RevertMatch.PanicCode,
                                true};
    }

    Value *DynamicMax = nullptr;
    if (matchSignedNarrowSubRangeGuard(FailureCond, BoundedOp, DynamicMax)) {
      return CheckedBoundsMatch{"checked_sub_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedOp->getOperand(0),
                                 BoundedOp->getOperand(1), BoundedOp,
                                 DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }

    if (matchSmallUnsignedBoundedResult(FailureCond, BoundedOp, MaxValue)) {
      StringRef Kind = "";
      if (BoundedOp->getOpcode() == Instruction::Add) {
        Kind = "checked_add_bound";
      } else if (BoundedOp->getOpcode() == Instruction::Sub) {
        Kind = "checked_sub_bound";
      } else {
        Kind = "checked_mul_bound";
      }
      return CheckedBoundsMatch{Kind,
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedOp->getOperand(0),
                                 BoundedOp->getOperand(1), BoundedOp, MaxValue},
                                RevertMatch.PanicCode,
                                true};
    }

    if (matchUnsignedBoundedResult(FailureCond, Instruction::Add, BoundedOp,
                                   DynamicMax)) {
      return CheckedBoundsMatch{"checked_add_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedOp->getOperand(0),
                                 BoundedOp->getOperand(1), BoundedOp,
                                 DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }
    if (matchUnsignedBoundedResult(FailureCond, Instruction::Sub, BoundedOp,
                                   DynamicMax)) {
      return CheckedBoundsMatch{"checked_sub_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedOp->getOperand(0),
                                 BoundedOp->getOperand(1), BoundedOp,
                                 DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }
    Value *BoundedLHS = nullptr;
    Value *BoundedRHS = nullptr;
    if (matchUnsignedAddWithSubtractedMax(FailureCond, SuccessBlock, BoundedOp,
                                          BoundedLHS, BoundedRHS, DynamicMax)) {
      return CheckedBoundsMatch{"checked_add_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedLHS, BoundedRHS, BoundedOp, DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }
    if (matchUnsignedBoundedMulCleanup(FailureCond, BoundedOp, DynamicMax)) {
      return CheckedBoundsMatch{"checked_mul_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedOp->getOperand(0),
                                 BoundedOp->getOperand(1), BoundedOp,
                                 DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }
    Value *BoundedInput = nullptr;
    if (matchCleanedUnsignedIncrement(FailureCond, SuccessBlock, BoundedOp,
                                      BoundedInput, DynamicMax)) {
      auto *One = ConstantInt::get(BoundedOp->getType(), 1);
      return CheckedBoundsMatch{"checked_add_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedInput, One, BoundedOp, DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }
    if (matchCleanedUnsignedDecrement(FailureCond, SuccessBlock, BoundedOp,
                                      BoundedInput, DynamicMax)) {
      auto *One = ConstantInt::get(BoundedOp->getType(), 1);
      return CheckedBoundsMatch{"checked_sub_bound",
                                "",
                                nullptr,
                                nullptr,
                                nullptr,
                                RevertMatch.Revert,
                                {BoundedInput, One, BoundedOp, DynamicMax},
                                RevertMatch.PanicCode,
                                true};
    }

    if (Pred == ICmpInst::ICMP_UGT || Pred == ICmpInst::ICMP_ULT) {
      Value *MaybeOriginal = Pred == ICmpInst::ICMP_UGT ? LHS : RHS;
      Value *MaybeResult = Pred == ICmpInst::ICMP_UGT ? RHS : LHS;
      auto *Op = dyn_cast<BinaryOperator>(MaybeResult);
      if (Op != nullptr && Op->getOpcode() == Instruction::Add &&
          binaryOpHasOperand(Op, MaybeOriginal)) {
        return CheckedBoundsMatch{"checked_add",
                                  "",
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  RevertMatch.Revert,
                                  {Op->getOperand(0), Op->getOperand(1), Op},
                                  RevertMatch.PanicCode,
                                  true};
      }
      if (Op != nullptr && Op->getOpcode() == Instruction::Sub &&
          binaryOpHasOperand(Op, MaybeOriginal)) {
        return CheckedBoundsMatch{"checked_sub",
                                  "",
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  RevertMatch.Revert,
                                  {Op->getOperand(0), Op->getOperand(1), Op},
                                  RevertMatch.PanicCode,
                                  true};
      }
    }

    if (Pred == ICmpInst::ICMP_EQ) {
      Value *MaybeInput = nullptr;
      if (isAllOnes(LHS)) {
        MaybeInput = RHS;
      } else if (isAllOnes(RHS)) {
        MaybeInput = LHS;
      }
      if (MaybeInput != nullptr) {
        auto *One = ConstantInt::get(MaybeInput->getType(), 1);
        BinaryOperator *Add =
            findCheckedStepResult(SuccessBlock, Cmp, MaybeInput, One);
        if (Add != nullptr) {
          return CheckedBoundsMatch{
              "checked_add",
              "",
              nullptr,
              nullptr,
              nullptr,
              RevertMatch.Revert,
              {Add->getOperand(0), Add->getOperand(1), Add},
              RevertMatch.PanicCode,
              true};
        }
      }

      MaybeInput = nullptr;
      if (isZero(LHS)) {
        MaybeInput = RHS;
      } else if (isZero(RHS)) {
        MaybeInput = LHS;
      }
      if (MaybeInput != nullptr) {
        auto *MinusOne = ConstantInt::getAllOnesValue(MaybeInput->getType());
        BinaryOperator *Add =
            findCheckedStepResult(SuccessBlock, Cmp, MaybeInput, MinusOne);
        if (Add != nullptr) {
          auto *One = ConstantInt::get(MaybeInput->getType(), 1);
          return CheckedBoundsMatch{"checked_sub",
                                    "",
                                    nullptr,
                                    nullptr,
                                    nullptr,
                                    RevertMatch.Revert,
                                    {MaybeInput, One, Add},
                                    RevertMatch.PanicCode,
                                    true};
        }
      }
    }

    if (Pred == ICmpInst::ICMP_UGT) {
      if (BinaryOperator *Mul =
              matchMulByMaxDivBound(Cmp, Pred, SuccessBlock)) {
        return CheckedBoundsMatch{"checked_mul",
                                  "",
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  RevertMatch.Revert,
                                  {Mul->getOperand(0), Mul->getOperand(1), Mul},
                                  RevertMatch.PanicCode,
                                  true};
      }

      Value *AddLHS = LHS;
      Value *AddRHS = matchBitwiseNot(RHS);
      if (AddRHS != nullptr) {
        BinaryOperator *Add =
            findBinaryOpInBlock(SuccessBlock, Instruction::Add, AddLHS, AddRHS);
        if (Add == nullptr) {
          Add = findBinaryOpInBlock(SuccessBlock, Instruction::Add, AddRHS,
                                    AddLHS);
        }
        if (Add != nullptr) {
          return CheckedBoundsMatch{
              "checked_add",
              "",
              nullptr,
              nullptr,
              nullptr,
              RevertMatch.Revert,
              {Add->getOperand(0), Add->getOperand(1), Add},
              RevertMatch.PanicCode,
              true};
        }
      }
    }

    if (Pred == ICmpInst::ICMP_ULT) {
      BinaryOperator *Sub =
          findBinaryOpInBlock(SuccessBlock, Instruction::Sub, LHS, RHS);
      if (Sub != nullptr) {
        return CheckedBoundsMatch{"checked_sub",
                                  "",
                                  nullptr,
                                  nullptr,
                                  nullptr,
                                  RevertMatch.Revert,
                                  {Sub->getOperand(0), Sub->getOperand(1), Sub},
                                  RevertMatch.PanicCode,
                                  true};
      }
    }
  }

  if (*RevertMatch.PanicCode != 0x12) {
    return std::nullopt;
  }

  // Values that are zero exactly when the guard's failure condition holds.
  SmallVector<Value *, 4> ZeroTested;
  if ((Pred == ICmpInst::ICMP_EQ || Pred == ICmpInst::ICMP_ULE ||
       Pred == ICmpInst::ICMP_SLE) &&
      isZero(RHS)) {
    ZeroTested.push_back(LHS);
  } else if ((Pred == ICmpInst::ICMP_EQ || Pred == ICmpInst::ICMP_UGE ||
              Pred == ICmpInst::ICMP_SGE) &&
             isZero(LHS)) {
    ZeroTested.push_back(RHS);
  } else if (Pred == ICmpInst::ICMP_EQ && !isZero(LHS) && !isZero(RHS)) {
    // InstCombine canonicalizes the divisor == 0 test onto an equivalent
    // comparison of the divisor's own inputs: (A - B) == 0 and (A ^ B) == 0
    // both hold exactly when that difference value is zero, and the difference
    // is what is actually passed to evm_div.
    for (User *U : LHS->users()) {
      auto *BO = dyn_cast<BinaryOperator>(U);
      if (BO == nullptr) {
        continue;
      }
      if ((BO->getOpcode() == Instruction::Sub ||
           BO->getOpcode() == Instruction::Xor) &&
          binaryOpHasOperand(BO, RHS)) {
        ZeroTested.push_back(BO);
      }
    }
  }
  if (ZeroTested.empty()) {
    return std::nullopt;
  }

  // (X << K) == 0 and (X * K) == 0 with a non-zero constant K hold exactly when
  // X is zero, so the scaled value is an equivalent divisor for the guard.
  SmallVector<Value *, 4> Divisors(ZeroTested.begin(), ZeroTested.end());
  for (Value *ZeroValue : ZeroTested) {
    for (User *U : ZeroValue->users()) {
      auto *BO = dyn_cast<BinaryOperator>(U);
      if (BO == nullptr ||
          (BO->getOpcode() != Instruction::Shl &&
           BO->getOpcode() != Instruction::Mul) ||
          !binaryOpHasOperand(BO, ZeroValue)) {
        continue;
      }
      const auto *Scale0 = dyn_cast<ConstantInt>(BO->getOperand(0));
      const auto *Scale1 = dyn_cast<ConstantInt>(BO->getOperand(1));
      const ConstantInt *Scale = Scale0 != nullptr ? Scale0 : Scale1;
      if (Scale == nullptr || Scale->isZero()) {
        continue;
      }
      Divisors.push_back(BO);
    }
  }

  for (Value *Divisor : Divisors) {
    for (User *U : Divisor->users()) {
    auto *Call = dyn_cast<CallBase>(U);
    if (Call == nullptr || Call->arg_size() != 2 ||
        !isSameValue(Call->getArgOperand(1), Divisor)) {
      continue;
    }
    StringRef Callee = getCalleeName(Call);
    if (Callee == "evm_div" || Callee == "evm_sdiv") {
      return CheckedBoundsMatch{
          "checked_div",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Call->getArgOperand(1)},
          RevertMatch.PanicCode,
          true};
    }
    if (Callee == "evm_mod" || Callee == "evm_smod") {
      return CheckedBoundsMatch{
          "checked_mod",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Call->getArgOperand(1)},
          RevertMatch.PanicCode,
          true};
      }
    }
  }

  return std::nullopt;
}

} // namespace notdec::passes::evm::detail
