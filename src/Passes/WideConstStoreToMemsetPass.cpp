#include "Passes/WideConstStoreToMemsetPass.h"

#include <cstdint>
#include <optional>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/raw_ostream.h>

using namespace llvm;

namespace notdec {

namespace {

// Return the single byte every byte of the integer is made of, or nullopt
// when the integer is not a repeated-byte pattern (including bit widths
// that are not a whole number of bytes).
std::optional<uint8_t> repeatedByteOfInt(const APInt &Value) {
  const unsigned BitWidth = Value.getBitWidth();
  if (BitWidth == 0 || BitWidth % 8 != 0) {
    return std::nullopt;
  }
  const uint8_t Byte =
      static_cast<uint8_t>(Value.extractBits(8, 0).getLimitedValue());
  for (unsigned Offset = 8; Offset < BitWidth; Offset += 8) {
    if (static_cast<uint8_t>(Value.extractBits(8, Offset).getLimitedValue()) !=
        Byte) {
      return std::nullopt;
    }
  }
  return Byte;
}

// Extract the repeated fill byte from a constant stored value, if the whole
// value is made of copies of that byte.  Non-constant and mixed-byte
// constants yield nullopt and keep their original store.
std::optional<uint8_t> repeatedByteOfConstant(const Value *Val) {
  if (Val == nullptr) {
    return std::nullopt;
  }

  if (isa<ConstantAggregateZero>(Val)) {
    return uint8_t{0};
  }

  if (const auto *CI = dyn_cast<ConstantInt>(Val)) {
    return repeatedByteOfInt(CI->getValue());
  }

  if (const auto *CDV = dyn_cast<ConstantDataVector>(Val)) {
    if (CDV->getNumElements() == 0 ||
        !CDV->getElementType()->isIntegerTy()) {
      return std::nullopt;
    }
    std::optional<uint8_t> Byte;
    for (uint64_t I = 0, E = CDV->getNumElements(); I != E; ++I) {
      auto ElementByte = repeatedByteOfInt(CDV->getElementAsAPInt(I));
      if (!ElementByte.has_value() ||
          (Byte.has_value() && *ElementByte != *Byte)) {
        return std::nullopt;
      }
      Byte = ElementByte;
    }
    return Byte;
  }

  if (const auto *CV = dyn_cast<ConstantVector>(Val)) {
    if (CV->getNumOperands() == 0) {
      return std::nullopt;
    }
    std::optional<uint8_t> Byte;
    for (const Value *Operand : CV->operands()) {
      auto ElementByte = repeatedByteOfConstant(Operand);
      if (!ElementByte.has_value() ||
          (Byte.has_value() && *ElementByte != *Byte)) {
        return std::nullopt;
      }
      Byte = ElementByte;
    }
    return Byte;
  }

  return std::nullopt;
}

} // namespace

PreservedAnalyses WideConstStoreToMemsetPass::run(
    Function &F, FunctionAnalysisManager &) {
  const DataLayout &DL = F.getParent()->getDataLayout();

  SmallVector<StoreInst *, 8> Worklist;
  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      auto *SI = dyn_cast<StoreInst>(&I);
      if (SI == nullptr || SI->isVolatile() || SI->isAtomic()) {
        continue;
      }

      Type *ValTy = SI->getValueOperand()->getType();
      if (ValTy->isScalableTy()) {
        continue;
      }
      const TypeSize StoreSize = DL.getTypeStoreSize(ValTy);
      if (!StoreSize.isFixed()) {
        continue;
      }
      const uint64_t StoreBytes = StoreSize.getFixedValue();
      const uint64_t PtrBytes = DL.getPointerSize(SI->getPointerAddressSpace());
      // Only bulk fills: wider than a pointer and at least 16 bytes.  This
      // keeps ordinary `store i64 0` pointer/integer assignments untouched.
      if (!(StoreBytes > PtrBytes && StoreBytes >= 16)) {
        continue;
      }

      Worklist.push_back(SI);
    }
  }

  bool Changed = false;
  unsigned Rewritten = 0;
  for (StoreInst *SI : Worklist) {
    auto ByteVal = repeatedByteOfConstant(SI->getValueOperand());
    if (!ByteVal.has_value()) {
      continue;
    }
    const uint64_t StoreBytes =
        DL.getTypeStoreSize(SI->getValueOperand()->getType()).getFixedValue();

    IRBuilder<> Builder(SI);
    Builder.CreateMemSet(SI->getPointerOperand(), Builder.getInt8(*ByteVal),
                         Builder.getInt64(StoreBytes), SI->getAlign(), false);
    SI->eraseFromParent();
    ++Rewritten;
    Changed = true;
  }

  if (Rewritten != 0) {
    errs() << "Info: wide const store to memset in " << F.getName() << ": "
           << Rewritten << " store(s)\n";
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace notdec
