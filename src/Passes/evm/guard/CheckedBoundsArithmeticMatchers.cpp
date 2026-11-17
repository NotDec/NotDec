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


StringRef getCheckedBoundsKindForPanicCode(uint64_t Code) {
  switch (Code) {
  case 0x00:
    return "panic_generic";
  case 0x01:
    return "panic_assert";
  case 0x11:
    return "panic_checked_arithmetic";
  case 0x12:
    return "panic_division_by_zero";
  case 0x21:
    return "panic_enum_conversion";
  case 0x22:
    return "panic_storage_encoding";
  case 0x31:
    return "panic_empty_array_pop";
  case 0x32:
    return "panic_array_out_of_bounds";
  case 0x41:
    return "panic_resource_error";
  case 0x51:
    return "panic_invalid_internal_function";
  default:
    return "panic_unknown";
  }
}

std::optional<NormalizedCondition> normalizeCondition(Value *V,
                                                      bool DesiredTrue) {
  if (auto *ZExt = dyn_cast_or_null<ZExtInst>(V)) {
    return normalizeCondition(ZExt->getOperand(0), DesiredTrue);
  }

  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *MaybeBool = Cmp->getOperand(I);
    Value *MaybeZero = Cmp->getOperand(1 - I);
    if (!isZero(MaybeZero)) {
      continue;
    }
    if (!isa<ZExtInst>(MaybeBool)) {
      continue;
    }

    bool OperandTrue = DesiredTrue;
    if (Cmp->getPredicate() == ICmpInst::ICMP_EQ) {
      OperandTrue = !DesiredTrue;
    } else if (Cmp->getPredicate() != ICmpInst::ICMP_NE) {
      break;
    }
    return normalizeCondition(MaybeBool, OperandTrue);
  }

  ICmpInst::Predicate Pred = Cmp->getPredicate();
  if (!DesiredTrue) {
    Pred = Cmp->getInversePredicate();
  }
  return NormalizedCondition{Cmp, Pred};
}

bool blockHasPhi(BasicBlock *BB) {
  return BB != nullptr && isa<PHINode>(BB->begin());
}

std::optional<SolidityRevertMatch>
getPanicRevertFromMetadata(CallBase &Revert) {
  if (!isCallTo(&Revert, "evm_revert") || Revert.arg_size() != 3) {
    return std::nullopt;
  }
  std::optional<uint64_t> PanicCode =
      getUInt64Metadata(Revert, "notdec.solidity_revert.panic_code");
  if (!PanicCode.has_value()) {
    return std::nullopt;
  }

  SolidityRevertMatch Match;
  Match.Kind = "panic";
  Match.Revert = &Revert;
  Match.PanicCode = PanicCode;
  return Match;
}

CallBase *findPanicRevertOnLinearPath(BasicBlock *BB,
                                      SmallPtrSetImpl<BasicBlock *> &Seen,
                                      unsigned Depth) {
  if (BB == nullptr || Depth == 0 || !Seen.insert(BB).second ||
      blockHasPhi(BB)) {
    return nullptr;
  }

  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr || !isCallTo(Call, "evm_revert") ||
        Call->arg_size() != 3) {
      continue;
    }
    std::optional<SolidityRevertMatch> RevertMatch =
        getPanicRevertFromMetadata(*Call);
    if (RevertMatch.has_value() && RevertMatch->Kind == "panic") {
      return Call;
    }
  }

  auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
  if (Br == nullptr || Br->isConditional()) {
    return nullptr;
  }
  return findPanicRevertOnLinearPath(Br->getSuccessor(0), Seen, Depth - 1);
}

CallBase *findPanicRevertOnLinearPath(BasicBlock *BB) {
  SmallPtrSet<BasicBlock *, 8> Seen;
  return findPanicRevertOnLinearPath(BB, Seen);
}

bool binaryOpHasOperand(BinaryOperator *Op, Value *V) {
  return Op != nullptr && (isSameValue(Op->getOperand(0), V) ||
                           isSameValue(Op->getOperand(1), V));
}

BinaryOperator *findBinaryOpInBlock(BasicBlock *BB,
                                    Instruction::BinaryOps Opcode, Value *LHS,
                                    Value *RHS) {
  if (BB == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    auto *Op = dyn_cast<BinaryOperator>(&I);
    if (Op == nullptr || Op->getOpcode() != Opcode) {
      continue;
    }
    if (isSameValue(Op->getOperand(0), LHS) &&
        isSameValue(Op->getOperand(1), RHS)) {
      return Op;
    }
  }
  return nullptr;
}

BinaryOperator *findCommutativeBinaryOpInBlock(BasicBlock *BB,
                                               Instruction::BinaryOps Opcode,
                                               Value *LHS, Value *RHS) {
  if (BinaryOperator *Op = findBinaryOpInBlock(BB, Opcode, LHS, RHS)) {
    return Op;
  }
  return findBinaryOpInBlock(BB, Opcode, RHS, LHS);
}

Value *findMemoryAllocationShift(BasicBlock *BB, Value *Length) {
  if (BB == nullptr) {
    return nullptr;
  }
  for (Instruction &I : *BB) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call != nullptr && isCallTo(Call, "evm_shl") && Call->arg_size() == 2 &&
        isConstantIntValue(Call->getArgOperand(0), 5) &&
        isSameValue(Call->getArgOperand(1), Length)) {
      return Call;
    }
    auto *Shift = dyn_cast<BinaryOperator>(&I);
    if (Shift != nullptr && Shift->getOpcode() == Instruction::Shl &&
        isSameValue(Shift->getOperand(0), Length) &&
        isConstantIntValue(Shift->getOperand(1), 5)) {
      return Shift;
    }
  }
  return nullptr;
}

bool isMemoryAllocationShift(Value *V, Value *Length) {
  auto *Call = dyn_cast_or_null<CallBase>(V);
  if (Call != nullptr && isCallTo(Call, "evm_shl") && Call->arg_size() == 2 &&
      isConstantIntValue(Call->getArgOperand(0), 5) &&
      isSameValue(Call->getArgOperand(1), Length)) {
    return true;
  }

  auto *Shift = dyn_cast_or_null<BinaryOperator>(V);
  return Shift != nullptr && Shift->getOpcode() == Instruction::Shl &&
         isSameValue(Shift->getOperand(0), Length) &&
         isConstantIntValue(Shift->getOperand(1), 5);
}

Value *matchBitwiseNot(Value *V) {
  auto *Op = dyn_cast_or_null<BinaryOperator>(V);
  if (Op == nullptr || Op->getOpcode() != Instruction::Xor) {
    return nullptr;
  }
  if (isAllOnes(Op->getOperand(0))) {
    return Op->getOperand(1);
  }
  if (isAllOnes(Op->getOperand(1))) {
    return Op->getOperand(0);
  }
  return nullptr;
}

BinaryOperator *matchCheckedMulSuccessCondition(Value *V) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return nullptr;
  }

  Value *ZeroChecked = nullptr;
  CallBase *Div = nullptr;
  Value *OtherOperand = nullptr;
  for (Value *Operand : {Or->getOperand(0), Or->getOperand(1)}) {
    auto *Cmp = dyn_cast<ICmpInst>(Operand);
    if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_EQ) {
      return nullptr;
    }

    if (isZero(Cmp->getOperand(0)) || isZero(Cmp->getOperand(1))) {
      ZeroChecked =
          isZero(Cmp->getOperand(0)) ? Cmp->getOperand(1) : Cmp->getOperand(0);
      continue;
    }

    for (unsigned I = 0; I < 2; ++I) {
      if (auto *Call = dyn_cast<CallBase>(Cmp->getOperand(I))) {
        if (isCallTo(Call, "evm_div") && Call->arg_size() == 2) {
          Div = Call;
          OtherOperand = Cmp->getOperand(1 - I);
          break;
        }
      }
    }
  }
  if (ZeroChecked == nullptr || Div == nullptr || OtherOperand == nullptr ||
      !isSameValue(Div->getArgOperand(1), ZeroChecked)) {
    return nullptr;
  }

  auto *Product = dyn_cast<BinaryOperator>(Div->getArgOperand(0));
  if (Product == nullptr || Product->getOpcode() != Instruction::Mul) {
    return nullptr;
  }
  if (!binaryOpHasOperand(Product, ZeroChecked) ||
      !binaryOpHasOperand(Product, OtherOperand)) {
    return nullptr;
  }
  return Product;
}

// The outlined checked-multiply helper guards with
// or(divisor == 0, product / divisor == factor).  Once the helper is inlined
// and the divisor is provably non-zero on that path the iszero disjunct folds
// away, leaving the division identity alone: icmp eq X, evm_div(mul(X, Y), Y)
// still holds exactly when the multiplication did not overflow.
BinaryOperator *matchCheckedMulDivisionOnlySuccessCondition(Value *V) {
  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_EQ) {
    return nullptr;
  }
  for (unsigned I = 0; I < 2; ++I) {
    auto *Div = dyn_cast<CallBase>(Cmp->getOperand(1 - I));
    if (Div == nullptr || Div->arg_size() != 2 ||
        getCalleeName(Div) != "evm_div") {
      continue;
    }
    auto *Product = dyn_cast<BinaryOperator>(Div->getArgOperand(0));
    if (Product == nullptr || Product->getOpcode() != Instruction::Mul) {
      continue;
    }
    Value *X = Cmp->getOperand(I);
    Value *Y = Div->getArgOperand(1);
    if (!binaryOpHasOperand(Product, X) || !binaryOpHasOperand(Product, Y)) {
      continue;
    }
    return Product;
  }
  return nullptr;
}

BinaryOperator *matchMulByMaxDivBound(ICmpInst *Cmp, ICmpInst::Predicate Pred,
                                      BasicBlock *SuccessBlock) {
  if (Cmp == nullptr) {
    return nullptr;
  }

  Value *Factor = nullptr;
  CallBase *Div = nullptr;
  if (Pred == ICmpInst::ICMP_ULE) {
    Factor = Cmp->getOperand(0);
    Div = dyn_cast<CallBase>(Cmp->getOperand(1));
  } else if (Pred == ICmpInst::ICMP_UGE) {
    Factor = Cmp->getOperand(1);
    Div = dyn_cast<CallBase>(Cmp->getOperand(0));
  } else if (Pred == ICmpInst::ICMP_UGT) {
    Factor = Cmp->getOperand(0);
    Div = dyn_cast<CallBase>(Cmp->getOperand(1));
  } else if (Pred == ICmpInst::ICMP_ULT) {
    Factor = Cmp->getOperand(1);
    Div = dyn_cast<CallBase>(Cmp->getOperand(0));
  }

  if (Factor == nullptr || Div == nullptr || !isCallTo(Div, "evm_div") ||
      Div->arg_size() != 2 || !isAllOnes(Div->getArgOperand(0))) {
    return nullptr;
  }

  return findCommutativeBinaryOpInBlock(SuccessBlock, Instruction::Mul, Factor,
                                        Div->getArgOperand(1));
}

BinaryOperator *matchMulByStrictConstMaxDivBound(ICmpInst *Cmp,
                                                 ICmpInst::Predicate Pred,
                                                 BasicBlock *SuccessBlock) {
  if (Cmp == nullptr) {
    return nullptr;
  }

  CallBase *Div = nullptr;
  ConstantInt *ConstMinusOne = nullptr;
  if (Pred == ICmpInst::ICMP_UGT) {
    Div = dyn_cast<CallBase>(Cmp->getOperand(0));
    ConstMinusOne = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  } else {
    return nullptr;
  }

  if (Div == nullptr || ConstMinusOne == nullptr || !isCallTo(Div, "evm_div") ||
      Div->arg_size() != 2 || !isAllOnes(Div->getArgOperand(0)) ||
      ConstMinusOne->isMinusOne()) {
    return nullptr;
  }

  auto FactorValue = ConstMinusOne->getValue() + 1;
  auto *Factor = ConstantInt::get(ConstMinusOne->getType(), FactorValue);
  return findCommutativeBinaryOpInBlock(SuccessBlock, Instruction::Mul, Factor,
                                        Div->getArgOperand(1));
}

BinaryOperator *matchMulByCleanedMaxDivBound(ICmpInst *Cmp,
                                             ICmpInst::Predicate Pred,
                                             BasicBlock *SuccessBlock,
                                             Value *&MaxValue) {
  if (Cmp == nullptr) {
    return nullptr;
  }

  Value *Factor = nullptr;
  CallBase *Div = nullptr;
  if (Pred == ICmpInst::ICMP_ULE) {
    Factor = Cmp->getOperand(0);
    Div = dyn_cast<CallBase>(Cmp->getOperand(1));
  } else if (Pred == ICmpInst::ICMP_UGE) {
    Factor = Cmp->getOperand(1);
    Div = dyn_cast<CallBase>(Cmp->getOperand(0));
  } else {
    return nullptr;
  }

  if (Factor == nullptr || Div == nullptr || !isCallTo(Div, "evm_div") ||
      Div->arg_size() != 2 || !isPowerOfTwoMinusOne(Div->getArgOperand(0))) {
    return nullptr;
  }

  Value *Max = Div->getArgOperand(0);
  Value *Divisor = Div->getArgOperand(1);
  if (!isUnsignedCleanupToMaxValue(Factor, Max) ||
      !isUnsignedCleanupToMaxValue(Divisor, Max)) {
    return nullptr;
  }

  BinaryOperator *Product = findCommutativeBinaryOpInBlock(
      SuccessBlock, Instruction::Mul, Factor, Divisor);
  if (Product == nullptr) {
    return nullptr;
  }

  MaxValue = Max;
  return Product;
}

BinaryOperator *
matchCheckedMulMaxDivSuccessCondition(Value *V, BasicBlock *SuccessBlock) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return nullptr;
  }

  Value *ZeroChecked = nullptr;
  ICmpInst *BoundCmp = nullptr;
  ICmpInst::Predicate BoundPred = ICmpInst::BAD_ICMP_PREDICATE;
  for (Value *Operand : {Or->getOperand(0), Or->getOperand(1)}) {
    auto *Cmp = dyn_cast<ICmpInst>(Operand);
    if (Cmp == nullptr) {
      return nullptr;
    }
    if (Cmp->getPredicate() == ICmpInst::ICMP_EQ &&
        (isZero(Cmp->getOperand(0)) || isZero(Cmp->getOperand(1)))) {
      ZeroChecked =
          isZero(Cmp->getOperand(0)) ? Cmp->getOperand(1) : Cmp->getOperand(0);
      continue;
    }
    BoundCmp = Cmp;
    BoundPred = Cmp->getPredicate();
  }

  BinaryOperator *Product =
      matchMulByMaxDivBound(BoundCmp, BoundPred, SuccessBlock);
  if (Product == nullptr) {
    Product =
        matchMulByStrictConstMaxDivBound(BoundCmp, BoundPred, SuccessBlock);
  }
  if (Product == nullptr || ZeroChecked == nullptr) {
    return nullptr;
  }

  auto *Div = dyn_cast<CallBase>(BoundPred == ICmpInst::ICMP_ULE
                                     ? BoundCmp->getOperand(1)
                                     : BoundCmp->getOperand(0));
  if (Div == nullptr || !isSameValue(Div->getArgOperand(1), ZeroChecked)) {
    return nullptr;
  }
  return Product;
}

BinaryOperator *
matchCheckedMulCleanedMaxDivSuccessCondition(Value *V, BasicBlock *SuccessBlock,
                                             Value *&MaxValue) {
  auto *Or = dyn_cast_or_null<BinaryOperator>(V);
  if (Or == nullptr || Or->getOpcode() != Instruction::Or) {
    return nullptr;
  }

  Value *ZeroChecked = nullptr;
  ICmpInst *BoundCmp = nullptr;
  ICmpInst::Predicate BoundPred = ICmpInst::BAD_ICMP_PREDICATE;
  for (Value *Operand : {Or->getOperand(0), Or->getOperand(1)}) {
    auto *Cmp = dyn_cast<ICmpInst>(Operand);
    if (Cmp == nullptr) {
      return nullptr;
    }
    if (Cmp->getPredicate() == ICmpInst::ICMP_EQ &&
        (isZero(Cmp->getOperand(0)) || isZero(Cmp->getOperand(1)))) {
      ZeroChecked =
          isZero(Cmp->getOperand(0)) ? Cmp->getOperand(1) : Cmp->getOperand(0);
      continue;
    }
    BoundCmp = Cmp;
    BoundPred = Cmp->getPredicate();
  }

  BinaryOperator *Product =
      matchMulByCleanedMaxDivBound(BoundCmp, BoundPred, SuccessBlock, MaxValue);
  if (Product == nullptr || ZeroChecked == nullptr) {
    return nullptr;
  }

  auto *Div = dyn_cast<CallBase>(BoundPred == ICmpInst::ICMP_ULE
                                     ? BoundCmp->getOperand(1)
                                     : BoundCmp->getOperand(0));
  if (Div == nullptr || !isSameValue(Div->getArgOperand(1), ZeroChecked)) {
    return nullptr;
  }
  return Product;
}

std::optional<CheckedBoundsMatch>
matchCheckedSubGuard(const NormalizedCondition &FailureCond,
                     const SolidityRevertMatch &RevertMatch,
                     BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11 ||
      FailureCond.Predicate != ICmpInst::ICMP_UGT) {
    return std::nullopt;
  }
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  Value *RHS = Cmp->getOperand(0);
  Value *LHS = Cmp->getOperand(1);
  BinaryOperator *Sub =
      findBinaryOpInBlock(SuccessBlock, Instruction::Sub, LHS, RHS);
  if (Sub == nullptr) {
    // Inlining puts the subtraction back next to the comparison it guards
    // (the guard block), instead of in the outlined helper's success block.
    Sub = findBinaryOpInBlock(Cmp->getParent(), Instruction::Sub, LHS, RHS);
  }
  if (Sub == nullptr) {
    return std::nullopt;
  }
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

std::optional<CheckedBoundsMatch>
matchCheckedConstSubLimitGuard(const NormalizedCondition &FailureCond,
                               const SolidityRevertMatch &RevertMatch,
                               BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11) {
    return std::nullopt;
  }
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return std::nullopt;
  }

  // Constant propagation rewrites the outlined sub x, K guard into the
  // adjacent comparison icmp ugt x, K-1 with the panic on the false edge, and
  // the subtraction itself becomes add x, -K (or stays a sub in the guard
  // block).  Only the exact negation of the limit derived from the comparison
  // is accepted, so arbitrary constant arithmetic cannot match.
  if (FailureCond.Predicate == ICmpInst::ICMP_ULE &&
      Cmp->getPredicate() == ICmpInst::ICMP_UGT) {
    auto *Strict = dyn_cast<ConstantInt>(Cmp->getOperand(1));
    Value *Checked = Cmp->getOperand(0);
    if (Strict == nullptr || isa<ConstantInt>(Checked) ||
        Strict->getValue().isMaxValue()) {
      return std::nullopt;
    }
    APInt LimitValue = Strict->getValue() + 1;
    APInt NegLimitValue = -LimitValue;
    Value *Limit = ConstantInt::get(Strict->getType(), LimitValue);
    Value *NegLimit = ConstantInt::get(Strict->getType(), NegLimitValue);
    for (BasicBlock *BB : {SuccessBlock, Cmp->getParent()}) {
      if (BinaryOperator *Sub =
              findBinaryOpInBlock(BB, Instruction::Sub, Checked, Limit)) {
        return CheckedBoundsMatch{"checked_sub", "", nullptr, nullptr, nullptr,
                                  RevertMatch.Revert,
                                  {Sub->getOperand(0), Sub->getOperand(1), Sub},
                                  RevertMatch.PanicCode, true};
      }
      if (BinaryOperator *Add = findCommutativeBinaryOpInBlock(
              BB, Instruction::Add, Checked, NegLimit)) {
        return CheckedBoundsMatch{"checked_sub", "", nullptr, nullptr, nullptr,
                                  RevertMatch.Revert,
                                  {Checked, Limit, Add},
                                  RevertMatch.PanicCode, true};
      }
    }
    return std::nullopt;
  }

  Value *RHS = nullptr;
  ConstantInt *Limit = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    RHS = Cmp->getOperand(0);
    Limit = dyn_cast<ConstantInt>(Cmp->getOperand(1));
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE) {
    RHS = Cmp->getOperand(1);
    Limit = dyn_cast<ConstantInt>(Cmp->getOperand(0));
  } else {
    return std::nullopt;
  }
  if (RHS == nullptr || Limit == nullptr || Limit->isZero()) {
    return std::nullopt;
  }

  auto LHSValue = Limit->getValue() - 1;
  auto *LHS = ConstantInt::get(Limit->getType(), LHSValue);
  BinaryOperator *Sub =
      findBinaryOpInBlock(SuccessBlock, Instruction::Sub, LHS, RHS);
  if (Sub == nullptr) {
    Sub = findBinaryOpInBlock(Cmp->getParent(), Instruction::Sub, LHS, RHS);
  }
  if (Sub == nullptr) {
    return std::nullopt;
  }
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

std::optional<CheckedBoundsMatch>
matchCheckedMulGuard(Value *BranchCondition, bool FailureWhenCondTrue,
                     const SolidityRevertMatch &RevertMatch,
                     BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11) {
    return std::nullopt;
  }

  if (!FailureWhenCondTrue) {
    Value *MaxValue = nullptr;
    if (BinaryOperator *Product = matchCheckedMulCleanedMaxDivSuccessCondition(
            BranchCondition, SuccessBlock, MaxValue)) {
      return CheckedBoundsMatch{
          "checked_mul_bound",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Product->getOperand(0), Product->getOperand(1), Product, MaxValue},
          RevertMatch.PanicCode,
          true};
    }
    if (BinaryOperator *Product = matchCheckedMulMaxDivSuccessCondition(
            BranchCondition, SuccessBlock)) {
      return CheckedBoundsMatch{
          "checked_mul",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Product->getOperand(0), Product->getOperand(1), Product},
          RevertMatch.PanicCode,
          true};
    }
    if (BinaryOperator *Product =
            matchCheckedMulSuccessCondition(BranchCondition)) {
      return CheckedBoundsMatch{
          "checked_mul",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Product->getOperand(0), Product->getOperand(1), Product},
          RevertMatch.PanicCode,
          true};
    }
    if (BinaryOperator *Product =
            matchCheckedMulDivisionOnlySuccessCondition(BranchCondition)) {
      return CheckedBoundsMatch{
          "checked_mul",
          "",
          nullptr,
          nullptr,
          nullptr,
          RevertMatch.Revert,
          {Product->getOperand(0), Product->getOperand(1), Product},
          RevertMatch.PanicCode,
          true};
    }
  }

  std::optional<NormalizedCondition> SuccessCond =
      normalizeCondition(BranchCondition, !FailureWhenCondTrue);
  if (!SuccessCond.has_value() || SuccessCond->Cmp == nullptr ||
      SuccessCond->Predicate != ICmpInst::ICMP_NE ||
      !isZero(SuccessCond->Cmp->getOperand(1))) {
    return std::nullopt;
  }

  BinaryOperator *Product =
      matchCheckedMulSuccessCondition(SuccessCond->Cmp->getOperand(0));
  if (Product == nullptr) {
    return std::nullopt;
  }
  return CheckedBoundsMatch{
      "checked_mul",
      "",
      nullptr,
      nullptr,
      nullptr,
      RevertMatch.Revert,
      {Product->getOperand(0), Product->getOperand(1), Product},
      RevertMatch.PanicCode,
      true};
}

bool matchSmallUnsignedBoundedResult(const NormalizedCondition &FailureCond,
                                     BinaryOperator *&Op,
                                     ConstantInt *&MaxValue) {
  Op = nullptr;
  MaxValue = nullptr;
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return false;
  }

  Value *Result = nullptr;
  Value *Bound = nullptr;
  bool BoundIsLimit = false;
  switch (FailureCond.Predicate) {
  case ICmpInst::ICMP_UGT:
    Result = Cmp->getOperand(0);
    Bound = Cmp->getOperand(1);
    break;
  case ICmpInst::ICMP_ULT:
    Result = Cmp->getOperand(1);
    Bound = Cmp->getOperand(0);
    break;
  case ICmpInst::ICMP_UGE:
    Result = Cmp->getOperand(0);
    Bound = Cmp->getOperand(1);
    BoundIsLimit = true;
    break;
  case ICmpInst::ICMP_ULE:
    Result = Cmp->getOperand(1);
    Bound = Cmp->getOperand(0);
    BoundIsLimit = true;
    break;
  default:
    return false;
  }

  Op = dyn_cast_or_null<BinaryOperator>(Result);
  if (Op == nullptr || (Op->getOpcode() != Instruction::Add &&
                        Op->getOpcode() != Instruction::Sub &&
                        Op->getOpcode() != Instruction::Mul)) {
    return false;
  }

  auto *BoundConst = dyn_cast_or_null<ConstantInt>(Bound);
  if (BoundConst == nullptr) {
    return false;
  }

  APInt Max = BoundConst->getValue();
  if (BoundIsLimit) {
    if (Max.isZero()) {
      return false;
    }
    Max -= 1;
  }
  MaxValue =
      dyn_cast<ConstantInt>(ConstantInt::get(BoundConst->getType(), Max));
  if (!isSmallUnsignedMax(MaxValue)) {
    return false;
  }

  return isUnsignedCleanupToMax(Op->getOperand(0), Max) &&
         isUnsignedCleanupToMax(Op->getOperand(1), Max);
}

bool matchUnsignedBoundedResult(Value *Result, Value *Max,
                                Instruction::BinaryOps Opcode,
                                BinaryOperator *&Op) {
  Op = dyn_cast_or_null<BinaryOperator>(Result);
  if (Op == nullptr || Op->getOpcode() != Opcode ||
      !isPowerOfTwoMinusOne(Max)) {
    return false;
  }
  return isUnsignedCleanupToMaxValue(Op->getOperand(0), Max) &&
         isUnsignedCleanupToMaxValue(Op->getOperand(1), Max);
}

bool matchUnsignedBoundedResult(const NormalizedCondition &FailureCond,
                                Instruction::BinaryOps Opcode,
                                BinaryOperator *&Op, Value *&MaxValue) {
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr) {
    return false;
  }

  Value *Result = nullptr;
  Value *Max = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGT) {
    Result = Cmp->getOperand(0);
    Max = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULT) {
    Result = Cmp->getOperand(1);
    Max = Cmp->getOperand(0);
  } else {
    return false;
  }

  if (!matchUnsignedBoundedResult(Result, Max, Opcode, Op)) {
    return false;
  }
  MaxValue = Max;
  return true;
}

bool matchUnsignedAddWithSubtractedMax(const NormalizedCondition &FailureCond,
                                       BasicBlock *SuccessBlock,
                                       BinaryOperator *&Add, Value *&LHS,
                                       Value *&RHS, Value *&MaxValue) {
  Add = nullptr;
  LHS = nullptr;
  RHS = nullptr;
  MaxValue = nullptr;

  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || (FailureCond.Predicate != ICmpInst::ICMP_UGT &&
                         FailureCond.Predicate != ICmpInst::ICMP_ULT)) {
    return false;
  }

  Value *MaybeLHS = FailureCond.Predicate == ICmpInst::ICMP_UGT
                        ? Cmp->getOperand(0)
                        : Cmp->getOperand(1);
  auto *LimitSub = dyn_cast<BinaryOperator>(
      FailureCond.Predicate == ICmpInst::ICMP_UGT ? Cmp->getOperand(1)
                                                  : Cmp->getOperand(0));
  if (LimitSub == nullptr || LimitSub->getOpcode() != Instruction::Sub) {
    return false;
  }

  Value *Max = LimitSub->getOperand(0);
  Value *MaybeRHS = LimitSub->getOperand(1);
  if (!isPowerOfTwoMinusOne(Max) ||
      !isUnsignedCleanupToMaxValue(MaybeLHS, Max) ||
      !isUnsignedCleanupToMaxValue(MaybeRHS, Max)) {
    return false;
  }

  Add = findCommutativeBinaryOpInBlock(SuccessBlock, Instruction::Add, MaybeLHS,
                                       MaybeRHS);
  if (Add == nullptr) {
    return false;
  }

  LHS = MaybeLHS;
  RHS = MaybeRHS;
  MaxValue = Max;
  return true;
}

bool matchUnsignedBoundedMulCleanup(const NormalizedCondition &FailureCond,
                                    BinaryOperator *&Mul, Value *&MaxValue) {
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_NE) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    auto *CandidateMul = dyn_cast<BinaryOperator>(Cmp->getOperand(I));
    auto *Cleanup = dyn_cast<BinaryOperator>(Cmp->getOperand(1 - I));
    if (CandidateMul == nullptr ||
        CandidateMul->getOpcode() != Instruction::Mul || Cleanup == nullptr ||
        Cleanup->getOpcode() != Instruction::And ||
        !binaryOpHasOperand(Cleanup, CandidateMul)) {
      continue;
    }

    Value *Max = Cleanup->getOperand(0) == CandidateMul
                     ? Cleanup->getOperand(1)
                     : Cleanup->getOperand(0);
    if (matchUnsignedBoundedResult(CandidateMul, Max, Instruction::Mul, Mul)) {
      MaxValue = Max;
      return true;
    }
  }
  return false;
}

BinaryOperator *findCheckedStepResult(BasicBlock *SuccessBlock,
                                      Instruction *GuardInst, Value *Input,
                                      Value *Step) {
  BinaryOperator *Add =
      findBinaryOpInBlock(SuccessBlock, Instruction::Add, Input, Step);
  if (Add == nullptr) {
    Add = findBinaryOpInBlock(SuccessBlock, Instruction::Add, Step, Input);
  }
  if (Add != nullptr) {
    return Add;
  }

  // Some Solidity helper blocks compute value +/- 1 before the overflow check
  // and branch to panic afterwards. Accept only the same checked input and the
  // fixed step constant, so this does not turn arbitrary pre-branch arithmetic
  // into a checked operation.
  BasicBlock *GuardBlock =
      GuardInst == nullptr ? nullptr : GuardInst->getParent();
  Add = findBinaryOpInBlock(GuardBlock, Instruction::Add, Input, Step);
  if (Add == nullptr) {
    Add = findBinaryOpInBlock(GuardBlock, Instruction::Add, Step, Input);
  }
  return Add;
}

Value *getUnsignedCleanupSource(Value *V, Value *Max) {
  auto *And = dyn_cast_or_null<BinaryOperator>(V);
  if (And == nullptr || And->getOpcode() != Instruction::And) {
    return nullptr;
  }
  if (isSameValue(And->getOperand(0), Max)) {
    return And->getOperand(1);
  }
  if (isSameValue(And->getOperand(1), Max)) {
    return And->getOperand(0);
  }
  return nullptr;
}

BinaryOperator *findCheckedCleanedStepResult(BasicBlock *SuccessBlock,
                                             Instruction *GuardInst,
                                             Value *Cleaned, Value *Step,
                                             Value *Max) {
  if (BinaryOperator *Add =
          findCheckedStepResult(SuccessBlock, GuardInst, Cleaned, Step)) {
    return Add;
  }

  // Packed fields at offset zero can be guarded as `and(raw, max) == bound`,
  // then updated as `raw +/- 1` before the later mask writes the field back.
  // Keep this tied to the exact cleanup source and power-of-two mask.
  Value *Raw = getUnsignedCleanupSource(Cleaned, Max);
  if (Raw == nullptr || !isPowerOfTwoMinusOne(Max)) {
    return nullptr;
  }
  return findCheckedStepResult(SuccessBlock, GuardInst, Raw, Step);
}

bool matchCleanedUnsignedIncrement(const NormalizedCondition &FailureCond,
                                   BasicBlock *SuccessBlock,
                                   BinaryOperator *&Add, Value *&Input,
                                   Value *&MaxValue) {
  Add = nullptr;
  Input = nullptr;
  MaxValue = nullptr;
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_EQ) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *Cleaned = Cmp->getOperand(I);
    Value *Max = Cmp->getOperand(1 - I);
    if (!isPowerOfTwoMinusOne(Max) ||
        !isUnsignedCleanupToMaxValue(Cleaned, Max)) {
      continue;
    }

    auto *One = ConstantInt::get(Cleaned->getType(), 1);
    Add = findCheckedCleanedStepResult(SuccessBlock, Cmp, Cleaned, One, Max);
    if (Add != nullptr) {
      Input = Cleaned;
      MaxValue = Max;
      return true;
    }
  }

  return false;
}

bool matchCleanedUnsignedDecrement(const NormalizedCondition &FailureCond,
                                   BasicBlock *SuccessBlock,
                                   BinaryOperator *&Add, Value *&Input,
                                   Value *&MaxValue) {
  Add = nullptr;
  Input = nullptr;
  MaxValue = nullptr;
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_EQ) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *Cleaned = Cmp->getOperand(I);
    if (!isZero(Cmp->getOperand(1 - I))) {
      continue;
    }

    auto *And = dyn_cast_or_null<BinaryOperator>(Cleaned);
    if (And == nullptr || And->getOpcode() != Instruction::And) {
      continue;
    }
    Value *Max = nullptr;
    if (isPowerOfTwoMinusOne(And->getOperand(0))) {
      Max = And->getOperand(0);
    } else if (isPowerOfTwoMinusOne(And->getOperand(1))) {
      Max = And->getOperand(1);
    } else {
      continue;
    }
    if (!isUnsignedCleanupToMaxValue(Cleaned, Max)) {
      continue;
    }

    Add = findCheckedCleanedStepResult(SuccessBlock, Cmp, Cleaned, Max, Max);
    if (Add != nullptr) {
      Input = Cleaned;
      MaxValue = Max;
      return true;
    }
  }

  return false;
}

bool isShiftLeft255One(Value *V) {
  auto *Call = dyn_cast_or_null<CallBase>(V);
  return Call != nullptr && isCallTo(Call, "evm_shl") &&
         Call->arg_size() == 2 &&
         isConstantIntValue(Call->getArgOperand(0), 255) &&
         isConstantIntValue(Call->getArgOperand(1), 1);
}

bool isSignedInt256MinValue(Value *V) {
  if (isShiftLeft255One(V)) {
    return true;
  }

  auto *Sub = dyn_cast_or_null<BinaryOperator>(V);
  return Sub != nullptr && Sub->getOpcode() == Instruction::Sub &&
         isZero(Sub->getOperand(0)) && isShiftLeft255One(Sub->getOperand(1));
}

bool isCleanedConstantFalseIncrementOverflowCondition(Value *V) {
  auto *Cmp = dyn_cast_or_null<ICmpInst>(V);
  if (Cmp == nullptr || Cmp->getPredicate() != ICmpInst::ICMP_EQ) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *MaybeShift = Cmp->getOperand(I);
    Value *MaybeConstant = Cmp->getOperand(1 - I);
    if (isShiftLeft255One(MaybeShift) &&
        (isAllOnes(MaybeConstant) || isConstantIntValue(MaybeConstant, 1))) {
      return true;
    }
  }
  return false;
}

// Solidity's uint256 checked increment guard is `if eq(i, not(0)) panic`.
// In one-iteration loops, earlier cleanup can fold the loop index to zero and
// leave only an always-false `shl(255, 1) == {1,-1}` condition.  Keep this
// matcher tied to the latch/header shape so arbitrary dead panic branches do
// not become checked-add rewrites.
bool hasSingleIterationLoopHeader(BasicBlock *Header, BasicBlock *Latch) {
  if (Header == nullptr || Latch == nullptr) {
    return false;
  }
  auto *Br = dyn_cast_or_null<BranchInst>(Header->getTerminator());
  auto *Cond = Br != nullptr && Br->isConditional()
                   ? dyn_cast<PHINode>(Br->getCondition())
                   : nullptr;
  if (Cond == nullptr || !Cond->getType()->isIntegerTy(1)) {
    return false;
  }

  bool BranchesBackToLatch = false;
  for (BasicBlock *Succ : successors(Header)) {
    if (Succ == Latch) {
      BranchesBackToLatch = true;
      break;
    }
  }

  bool LatchMakesHeaderExit = false;
  bool EntryStartsLoop = false;
  for (unsigned I = 0; I < Cond->getNumIncomingValues(); ++I) {
    auto *Incoming = dyn_cast<ConstantInt>(Cond->getIncomingValue(I));
    if (Incoming == nullptr) {
      continue;
    }
    if (Cond->getIncomingBlock(I) == Latch && Incoming->isOne()) {
      LatchMakesHeaderExit = true;
    } else if (Cond->getIncomingBlock(I) != Latch && Incoming->isZero()) {
      EntryStartsLoop = true;
    }
  }

  return BranchesBackToLatch && LatchMakesHeaderExit && EntryStartsLoop;
}

std::optional<CheckedBoundsMatch> matchCleanedConstantFalseIncrementGuard(
    Value *BranchCondition, bool FailureWhenCondTrue,
    const SolidityRevertMatch &RevertMatch, BasicBlock *SuccessBlock) {
  if (!RevertMatch.PanicCode.has_value() || *RevertMatch.PanicCode != 0x11 ||
      !FailureWhenCondTrue ||
      !isCleanedConstantFalseIncrementOverflowCondition(BranchCondition)) {
    return std::nullopt;
  }

  auto *GuardInst = dyn_cast<Instruction>(BranchCondition);
  BasicBlock *GuardBlock =
      GuardInst == nullptr ? nullptr : GuardInst->getParent();
  if (!hasSingleIterationLoopHeader(SuccessBlock, GuardBlock)) {
    return std::nullopt;
  }

  Type *I256 = Type::getIntNTy(BranchCondition->getContext(), 256);
  auto *Zero = ConstantInt::get(I256, 0);
  auto *One = ConstantInt::get(I256, 1);
  return CheckedBoundsMatch{"checked_add",
                            "",
                            nullptr,
                            nullptr,
                            nullptr,
                            RevertMatch.Revert,
                            {Zero, One, One},
                            RevertMatch.PanicCode,
                            true};
}

bool matchSignedNegationGuard(const NormalizedCondition &FailureCond,
                              BasicBlock *SuccessBlock, BinaryOperator *&Sub,
                              Value *&Input) {
  Sub = nullptr;
  Input = nullptr;
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_EQ) {
    return false;
  }

  for (unsigned I = 0; I < 2; ++I) {
    Value *MaybeInput = Cmp->getOperand(I);
    if (!isSignedInt256MinValue(Cmp->getOperand(1 - I))) {
      continue;
    }
    Sub = findBinaryOpInBlock(SuccessBlock, Instruction::Sub,
                              ConstantInt::get(MaybeInput->getType(), 0),
                              MaybeInput);
    if (Sub != nullptr) {
      Input = MaybeInput;
      return true;
    }
  }
  return false;
}

bool matchSignedNarrowSubRangeGuard(const NormalizedCondition &FailureCond,
                                    BinaryOperator *&Sub, Value *&MaxValue) {
  Sub = nullptr;
  MaxValue = nullptr;
  ICmpInst *Cmp = FailureCond.Cmp;
  if (Cmp == nullptr || FailureCond.Predicate != ICmpInst::ICMP_UGE) {
    return false;
  }

  Value *MaybeAdd = nullptr;
  Value *MaybeRange = nullptr;
  if (FailureCond.Predicate == ICmpInst::ICMP_UGE) {
    MaybeAdd = Cmp->getOperand(0);
    MaybeRange = Cmp->getOperand(1);
  } else if (FailureCond.Predicate == ICmpInst::ICMP_ULE) {
    MaybeAdd = Cmp->getOperand(1);
    MaybeRange = Cmp->getOperand(0);
  } else {
    return false;
  }

  auto *Range = dyn_cast<ConstantInt>(MaybeRange);
  auto *Add = dyn_cast<BinaryOperator>(MaybeAdd);
  if (Range == nullptr || Add == nullptr ||
      Add->getOpcode() != Instruction::Add || !Range->getValue().isPowerOf2()) {
    return false;
  }

  auto HalfRange = Range->getValue().lshr(1);
  for (unsigned I = 0; I < 2; ++I) {
    auto *Offset = dyn_cast<ConstantInt>(Add->getOperand(I));
    auto *CandidateSub = dyn_cast<BinaryOperator>(Add->getOperand(1 - I));
    if (Offset == nullptr || Offset->getValue() != HalfRange ||
        CandidateSub == nullptr ||
        CandidateSub->getOpcode() != Instruction::Sub) {
      continue;
    }

    Sub = CandidateSub;
    MaxValue = ConstantInt::get(Range->getType(), HalfRange - 1);
    return true;
  }
  return false;
}

} // namespace notdec::passes::evm::detail
