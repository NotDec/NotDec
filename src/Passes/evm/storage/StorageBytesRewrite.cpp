// Bytes/string storage layout rewrites: length word, short data and long
// data.
#include "StorageRewriteInternal.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Debug.h>
#include <optional>

using namespace llvm;

namespace notdec::passes::evm {
namespace storage_detail {

bool isOneBitMask(Value *V) {
  return detail::isConstantIntValue(V, 1);
}

bool isShiftByOne(Value *V) {
  return detail::isConstantIntValue(V, 1);
}

bool isBytesLengthFullLen(Value *V, Value *Load) {
  if (auto *Shift = dyn_cast_or_null<BinaryOperator>(V)) {
    return Shift->getOpcode() == Instruction::LShr &&
           detail::isSameValue(Shift->getOperand(0), Load) &&
           isShiftByOne(Shift->getOperand(1));
  }
  auto *Call = dyn_cast_or_null<CallBase>(V);
  return Call != nullptr && detail::isCallTo(Call, "evm_shr") &&
         Call->arg_size() == 2 && isShiftByOne(Call->getArgOperand(0)) &&
         detail::isSameValue(Call->getArgOperand(1), Load);
}

bool isBytesLengthShortLen(Value *V, Value *FullLen) {
  auto *And = dyn_cast_or_null<BinaryOperator>(V);
  return And != nullptr && And->getOpcode() == Instruction::And &&
         ((detail::isSameValue(And->getOperand(0), FullLen) &&
           detail::isConstantIntValue(And->getOperand(1), 127)) ||
          (detail::isSameValue(And->getOperand(1), FullLen) &&
           detail::isConstantIntValue(And->getOperand(0), 127)));
}

bool matchBytesLengthValue(Value *V, Value *Load) {
  auto *Select = dyn_cast_or_null<SelectInst>(V);
  if (Select == nullptr) {
    return false;
  }

  auto *Cond = dyn_cast<ICmpInst>(Select->getCondition());
  if (Cond == nullptr || Cond->getPredicate() != ICmpInst::ICMP_EQ ||
      !detail::isConstantIntValue(Cond->getOperand(1), 0)) {
    return false;
  }

  auto *LowBit = dyn_cast<BinaryOperator>(Cond->getOperand(0));
  if (LowBit == nullptr || LowBit->getOpcode() != Instruction::And ||
      !((detail::isSameValue(LowBit->getOperand(0), Load) &&
         isOneBitMask(LowBit->getOperand(1))) ||
        (detail::isSameValue(LowBit->getOperand(1), Load) &&
         isOneBitMask(LowBit->getOperand(0))))) {
    return false;
  }

  Value *ShortLen = Select->getTrueValue();
  Value *FullLen = Select->getFalseValue();
  return isBytesLengthFullLen(FullLen, Load) &&
         isBytesLengthShortLen(ShortLen, FullLen);
}

bool isAndWithValueAndConstant(Value *V, Value *Needle, uint64_t Constant) {
  auto *And = dyn_cast_or_null<BinaryOperator>(V);
  return And != nullptr && And->getOpcode() == Instruction::And &&
         ((detail::isSameValue(And->getOperand(0), Needle) &&
           detail::isConstantIntValue(And->getOperand(1), Constant)) ||
          (detail::isSameValue(And->getOperand(1), Needle) &&
           detail::isConstantIntValue(And->getOperand(0), Constant)));
}

bool isBytesLengthDecodeHelper(Function *F, unsigned WordArgNo) {
  if (F == nullptr || F->isDeclaration() || F->arg_size() <= WordArgNo) {
    return false;
  }

  // Real lifted Solidity often puts storage bytes/string length decoding in a
  // private helper.  Match it by the exact formal argument that receives the
  // storage word, so unrelated constants or helper arguments do not become
  // evidence for the same storage slot.
  Argument *Word = F->getArg(WordArgNo);
  Value *FullLen = nullptr;
  Value *LowBit = nullptr;
  Value *ShortLen = nullptr;
  for (Instruction &I : instructions(F)) {
    if (FullLen == nullptr && isBytesLengthFullLen(&I, Word)) {
      FullLen = &I;
    }
    if (LowBit == nullptr && isAndWithValueAndConstant(&I, Word, 1)) {
      LowBit = &I;
    }
  }
  if (FullLen == nullptr || LowBit == nullptr) {
    return false;
  }

  for (Instruction &I : instructions(F)) {
    if (isBytesLengthShortLen(&I, FullLen)) {
      ShortLen = &I;
      break;
    }
  }
  if (ShortLen == nullptr) {
    return false;
  }

  for (Instruction &I : instructions(F)) {
    auto *Ret = dyn_cast<ReturnInst>(&I);
    if (Ret == nullptr || Ret->getReturnValue() == nullptr) {
      continue;
    }
    Value *RetVal = Ret->getReturnValue();
    if (detail::dependsOnValue(RetVal, FullLen) ||
        detail::dependsOnValue(RetVal, ShortLen)) {
      return true;
    }
  }
  return false;
}

bool hasBytesLengthValue(CallBase &Load) {
  SmallVector<Value *, 8> Worklist;
  SmallPtrSet<Value *, 16> Seen;
  for (User *User : Load.users()) {
    if (auto *V = dyn_cast<Value>(User)) {
      Worklist.push_back(V);
    }
  }

  unsigned Steps = 0;
  while (!Worklist.empty() && Steps++ < 32) {
    Value *V = Worklist.pop_back_val();
    if (V == nullptr || !Seen.insert(V).second) {
      continue;
    }
    if (matchBytesLengthValue(V, &Load)) {
      return true;
    }
    auto *Call = dyn_cast<CallBase>(V);
    if (Call != nullptr) {
      for (unsigned I = 0, E = Call->arg_size(); I < E; ++I) {
        if (detail::isSameValue(Call->getArgOperand(I), &Load) &&
            isBytesLengthDecodeHelper(Call->getCalledFunction(), I)) {
          return true;
        }
      }
    }
    for (User *User : V->users()) {
      if (auto *UserValue = dyn_cast<Value>(User)) {
        Worklist.push_back(UserValue);
      }
    }
  }
  return false;
}

bool looksLikeBytesLengthDecode(Value *Load) {
  if (Load == nullptr) {
    return false;
  }
  for (User *U : Load->users()) {
    if (auto *Bin = dyn_cast<BinaryOperator>(U)) {
      if (Bin->getOpcode() == Instruction::And &&
          (isOneBitMask(Bin->getOperand(0)) ||
           isOneBitMask(Bin->getOperand(1)))) {
        return true;
      }
      if (Bin->getOpcode() == Instruction::LShr &&
          detail::isSameValue(Bin->getOperand(0), Load) &&
          isShiftByOne(Bin->getOperand(1))) {
        return true;
      }
    }
    auto *Call = dyn_cast<CallBase>(U);
    if (Call == nullptr || Call->arg_size() != 2) {
      continue;
    }
    if (detail::isCallTo(Call, "evm_and") &&
        (isOneBitMask(Call->getArgOperand(0)) ||
         isOneBitMask(Call->getArgOperand(1)))) {
      return true;
    }
    if (detail::isCallTo(Call, "evm_shr") &&
        isShiftByOne(Call->getArgOperand(0)) &&
        detail::isSameValue(Call->getArgOperand(1), Load)) {
      return true;
    }
    for (unsigned I = 0, E = Call->arg_size(); I < E; ++I) {
      if (detail::isSameValue(Call->getArgOperand(I), Load) &&
          isBytesLengthDecodeHelper(Call->getCalledFunction(), I)) {
        return true;
      }
    }
  }
  return false;
}

bool isDynamicArrayLengthAccess(CallBase &Call) {
  if (Call.getFunction() == nullptr ||
      !detail::isCallTo(&Call, "evm_sload") || Call.arg_size() != 1 ||
      looksLikeBytesLengthDecode(&Call)) {
    return false;
  }
  return callUsesStorageSlotAsDynamicArrayData(*Call.getFunction(),
                                               Call.getArgOperand(0));
}

bool isBytesShortDataMask(Value *V) {
  auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (CI == nullptr) {
    return false;
  }
  const APInt &Mask = CI->getValue();
  if (Mask.getBitWidth() <= 8) {
    return false;
  }
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    if (Mask[I] != (I >= 8)) {
      return false;
    }
  }
  return true;
}

Value *findBytesShortDataExtract(CallBase &Load) {
  SmallVector<Value *, 8> Worklist;
  SmallPtrSet<Value *, 16> Seen;
  for (User *User : Load.users()) {
    if (auto *V = dyn_cast<Value>(User)) {
      Worklist.push_back(V);
    }
  }

  unsigned Steps = 0;
  while (!Worklist.empty() && Steps++ < 32) {
    Value *V = Worklist.pop_back_val();
    if (V == nullptr || !Seen.insert(V).second) {
      continue;
    }
    auto *And = dyn_cast<BinaryOperator>(V);
    if (And != nullptr && And->getOpcode() == Instruction::And &&
        ((detail::isSameValue(And->getOperand(0), &Load) &&
          isBytesShortDataMask(And->getOperand(1))) ||
         (detail::isSameValue(And->getOperand(1), &Load) &&
          isBytesShortDataMask(And->getOperand(0))))) {
      return V;
    }
    for (User *User : V->users()) {
      if (auto *UserValue = dyn_cast<Value>(User)) {
        Worklist.push_back(UserValue);
      }
    }
  }
  return nullptr;
}

bool rewriteBytesShortData(CallBase &Load, Value *Ref) {
  Value *ShortData = findBytesShortDataExtract(Load);
  if (ShortData == nullptr) {
    return false;
  }

  Module &M = *Load.getModule();
  IRBuilder<> B(cast<Instruction>(ShortData));
  CallInst *NewLoad = B.CreateCall(getStorageBytesShortDataLoadFn(M), {Ref});
  NewLoad->copyMetadata(Load);
  NewLoad->takeName(ShortData);
  debugRewrite("bytes.short_data.load", *cast<Instruction>(ShortData),
               *NewLoad);
  ShortData->replaceAllUsesWith(NewLoad);
  eraseIfUnused(ShortData);
  return true;
}

Value *getDynamicDataIndex(Value *StorageSlot, Value *DataHash) {
  if (detail::isSameValue(StorageSlot, DataHash)) {
    return nullptr;
  }

  auto getIndexFromOperands = [&](Value *LHS, Value *RHS) -> Value * {
    bool LHSIsBase = detail::dependsOnValue(LHS, DataHash);
    bool RHSIsBase = detail::dependsOnValue(RHS, DataHash);
    if (LHSIsBase == RHSIsBase) {
      return nullptr;
    }
    return LHSIsBase ? RHS : LHS;
  };

  if (auto *Add = dyn_cast<BinaryOperator>(StorageSlot)) {
    if (Add->getOpcode() == Instruction::Add) {
      return getIndexFromOperands(Add->getOperand(0), Add->getOperand(1));
    }
  }

  if (auto *Call = dyn_cast<CallBase>(StorageSlot)) {
    if (detail::isCallTo(Call, "evm_add") && Call->arg_size() == 2) {
      return getIndexFromOperands(Call->getArgOperand(0),
                                  Call->getArgOperand(1));
    }
  }

  return nullptr;
}

bool rewriteBytesLongElem(CallBase &Load, ArrayRef<Value *> BytesBaseSlots) {
  std::optional<detail::StorageArrayDataAccessMatch> Match =
      detail::matchStorageArrayDataAccess(Load, Load.getArgOperand(0),
                                          /*AccessKind=*/1);
  if (!Match.has_value() ||
      !sameAsAnyValue(getEvidenceValue(Match->BaseSlot), BytesBaseSlots)) {
    return false;
  }

  Value *Index = getDynamicDataIndex(Load.getArgOperand(0), Match->DataHash);
  if (Index == nullptr) {
    return false;
  }

  SmallPtrSet<Value *, 8> Seen;
  Value *Ref = buildStorageRef(getEvidenceValue(Match->BaseSlot), Load, Seen);
  if (Ref == nullptr) {
    return false;
  }

  Module &M = *Load.getModule();
  IRBuilder<> B(&Load);
  CallInst *NewLoad =
      B.CreateCall(getStorageBytesLongElemLoadFn(M), {Ref, Index});
  NewLoad->copyMetadata(Load);
  NewLoad->takeName(&Load);
  debugRewrite("bytes.long_elem.load", Load, *NewLoad);
  Load.replaceAllUsesWith(NewLoad);
  Load.eraseFromParent();
  return true;
}

bool rewriteBytesLongElemStore(CallBase &Store,
                               ArrayRef<Value *> BytesBaseSlots) {
  std::optional<detail::StorageArrayDataAccessMatch> Match =
      detail::matchStorageArrayDataAccess(Store, Store.getArgOperand(0),
                                          /*AccessKind=*/2);
  if (!Match.has_value() ||
      !sameAsAnyValue(getEvidenceValue(Match->BaseSlot), BytesBaseSlots)) {
    return false;
  }

  Value *Index = getDynamicDataIndex(Store.getArgOperand(0), Match->DataHash);
  if (Index == nullptr) {
    return false;
  }

  SmallPtrSet<Value *, 8> Seen;
  Value *Ref = buildStorageRef(getEvidenceValue(Match->BaseSlot), Store, Seen);
  if (Ref == nullptr) {
    return false;
  }

  Module &M = *Store.getModule();
  IRBuilder<> B(&Store);
  CallInst *NewStore = B.CreateCall(getStorageBytesLongElemStoreFn(M),
                                    {Ref, Index, Store.getArgOperand(1)});
  NewStore->copyMetadata(Store);
  debugRewrite("bytes.long_elem.store", Store, *NewStore);
  Value *StorageSlot = Store.getArgOperand(0);
  Store.eraseFromParent();
  eraseDeadTree(StorageSlot);
  return true;
}

bool rewriteBytesLengthStore(CallBase &Store, ArrayRef<Value *> BytesBaseSlots) {
  if (!sameAsAnyValue(Store.getArgOperand(0), BytesBaseSlots)) {
    return false;
  }

  SmallPtrSet<Value *, 8> Seen;
  Value *Ref = buildStorageRef(Store.getArgOperand(0), Store, Seen);
  if (Ref == nullptr) {
    return false;
  }

  Module &M = *Store.getModule();
  IRBuilder<> B(&Store);
  CallInst *NewStore =
      B.CreateCall(getStorageBytesLengthStoreFn(M),
                   {Ref, Store.getArgOperand(1)});
  NewStore->copyMetadata(Store);
  debugRewrite("bytes.length.store", Store, *NewStore);
  Store.eraseFromParent();
  return true;
}

} // namespace storage_detail
} // namespace notdec::passes::evm
