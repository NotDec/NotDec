// Storage-slot reference builders and small helpers shared by the rewrite
// groups.
#include "StorageRewriteInternal.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Debug.h>
#include <optional>

#define DEBUG_TYPE "evm-storage-high-level-rewrite"

using namespace llvm;

namespace notdec::passes::evm {
namespace storage_detail {

FunctionCallee getStorageSlotFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.slot", I256, I256);
}

FunctionCallee getStorageFieldFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.field", I256, I256, I256);
}

FunctionCallee getStorageMapValueFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.map.value", I256, I256, I256);
}

FunctionCallee getStorageStaticArrayElemFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.static_array.elem", I256, I256,
                               I256);
}

FunctionCallee getStorageDynamicArrayElemFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.dynamic_array.elem", I256, I256,
                               I256);
}

FunctionCallee getStorageDynamicArrayLengthLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.dynamic_array.length.load", I256,
                               I256);
}

FunctionCallee getStorageDynamicArrayLengthStoreFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.dynamic_array.length.store",
                               Type::getVoidTy(Ctx), I256, I256);
}

FunctionCallee getStoragePackedLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.packed.load", I256, I256, I256,
                               I256);
}

FunctionCallee getStoragePackedStoreFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.packed.store",
                               Type::getVoidTy(Ctx), I256, I256, I256, I256);
}

FunctionCallee getStorageBytesLengthLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.bytes.length.load", I256, I256);
}

FunctionCallee getStorageBytesLengthStoreFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.bytes.length.store",
                               Type::getVoidTy(Ctx), I256, I256);
}

FunctionCallee getStorageBytesShortDataLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.bytes.short_data.load", I256, I256);
}

FunctionCallee getStorageBytesLongElemLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.bytes.long_elem.load", I256, I256,
                               I256);
}

FunctionCallee getStorageBytesLongElemStoreFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.bytes.long_elem.store",
                               Type::getVoidTy(Ctx), I256, I256, I256);
}

FunctionCallee getStorageLoadFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.load", I256, I256);
}

FunctionCallee getStorageStoreFn(Module &M) {
  LLVMContext &Ctx = M.getContext();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  return M.getOrInsertFunction("evm.storage.store", Type::getVoidTy(Ctx), I256,
                               I256);
}

ConstantInt *getI256(LLVMContext &Ctx, uint64_t Value) {
  return ConstantInt::get(Type::getIntNTy(Ctx, 256), Value);
}

std::optional<uint64_t> getUInt64Constant(ConstantInt *C) {
  if (C == nullptr || C->getValue().getActiveBits() > 64) {
    return std::nullopt;
  }
  return C->getZExtValue();
}

Value *getEvidenceValue(const ExtValuePtr &Evidence) {
  if (auto *V = std::get_if<Value *>(&Evidence)) {
    return *V;
  }
  if (auto *C = std::get_if<UConstant>(&Evidence)) {
    return C->Val;
  }
  return nullptr;
}

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore,
                       SmallPtrSetImpl<Value *> &Seen);

void debugRewrite(StringRef Kind, const Instruction &OldInst, const Value &Ref) {
  LLVM_DEBUG(dbgs() << "evm storage rewrite: " << Kind << " in "
                    << OldInst.getFunction()->getName() << ": " << OldInst
                    << " -> " << Ref << "\n");
}

void debugSkip(StringRef Reason, const Instruction &Inst) {
  LLVM_DEBUG(dbgs() << "evm storage rewrite: skip " << Reason << " in "
                    << Inst.getFunction()->getName() << ": " << Inst << "\n");
}

bool callUsesStorageSlotAsDynamicArrayData(Function &F, Value *BaseSlot) {
  if (BaseSlot == nullptr) {
    return false;
  }
  for (Instruction &I : instructions(F)) {
    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr) {
      continue;
    }
    Value *StorageSlot = nullptr;
    uint64_t AccessKind = 0;
    if (detail::isCallTo(Call, "evm_sload") && Call->arg_size() == 1) {
      StorageSlot = Call->getArgOperand(0);
      AccessKind = 1;
    } else if (detail::isCallTo(Call, "evm_sstore") && Call->arg_size() == 2) {
      StorageSlot = Call->getArgOperand(0);
      AccessKind = 2;
    } else {
      continue;
    }
    std::optional<detail::StorageArrayDataAccessMatch> Match =
        detail::matchStorageArrayDataAccess(*Call, StorageSlot, AccessKind);
    if (Match.has_value() &&
        detail::isSameValue(getEvidenceValue(Match->BaseSlot), BaseSlot)) {
      return true;
    }
  }
  return false;
}

bool sameAsAnyValue(Value *Needle, ArrayRef<Value *> Values) {
  for (Value *V : Values) {
    if (detail::isSameValue(Needle, V)) {
      return true;
    }
  }
  return false;
}

void eraseIfUnused(Value *V) {
  auto *I = dyn_cast_or_null<Instruction>(V);
  if (I != nullptr && I->use_empty()) {
    I->eraseFromParent();
  }
}

void eraseDeadTree(Value *V, unsigned Depth) {
  auto *I = dyn_cast_or_null<Instruction>(V);
  if (I == nullptr || !I->use_empty() || Depth == 0) {
    return;
  }

  SmallVector<Value *, 4> Operands;
  for (Use &Op : I->operands()) {
    Operands.push_back(Op.get());
  }
  I->eraseFromParent();
  for (Value *Operand : Operands) {
    eraseDeadTree(Operand, Depth - 1);
  }
}

Value *buildStorageRefFromAdd(BinaryOperator &Add, Instruction &InsertBefore,
                              SmallPtrSetImpl<Value *> &Seen) {
  Module &M = *InsertBefore.getModule();
  IRBuilder<> B(&InsertBefore);
  Value *LHS = Add.getOperand(0);
  Value *RHS = Add.getOperand(1);

  auto BuildDynamicElem = [&](CallBase *Sha3, Value *Index) -> Value * {
    std::optional<detail::StorageArrayDataKeccakMatch> Data =
        detail::matchStorageArrayDataKeccak(*Sha3);
    if (!Data.has_value()) {
      return nullptr;
    }
    Value *Base =
        buildStorageRef(getEvidenceValue(Data->BaseSlot), InsertBefore, Seen);
    if (Base == nullptr) {
      return nullptr;
    }
    return B.CreateCall(getStorageDynamicArrayElemFn(M), {Base, Index});
  };

  if (auto *Call = dyn_cast<CallBase>(LHS)) {
    if (Value *Ref = BuildDynamicElem(Call, RHS)) {
      return Ref;
    }
  }
  if (auto *Call = dyn_cast<CallBase>(RHS)) {
    if (Value *Ref = BuildDynamicElem(Call, LHS)) {
      return Ref;
    }
  }

  if (auto *Offset = dyn_cast<ConstantInt>(RHS)) {
    Value *Base = buildStorageRef(LHS, InsertBefore, Seen);
    if (Base != nullptr) {
      std::optional<uint64_t> OffsetValue = getUInt64Constant(Offset);
      if (!OffsetValue.has_value()) {
        return nullptr;
      }
      return B.CreateCall(
          getStorageFieldFn(M),
          {Base, getI256(M.getContext(), *OffsetValue)});
    }
    Value *ArrayBase = buildStorageRef(RHS, InsertBefore, Seen);
    if (ArrayBase != nullptr) {
      return B.CreateCall(getStorageStaticArrayElemFn(M), {ArrayBase, LHS});
    }
    return nullptr;
  }
  if (auto *Offset = dyn_cast<ConstantInt>(LHS)) {
    Value *Base = buildStorageRef(RHS, InsertBefore, Seen);
    if (Base != nullptr) {
      std::optional<uint64_t> OffsetValue = getUInt64Constant(Offset);
      if (!OffsetValue.has_value()) {
        return nullptr;
      }
      return B.CreateCall(
          getStorageFieldFn(M),
          {Base, getI256(M.getContext(), *OffsetValue)});
    }
    Value *ArrayBase = buildStorageRef(LHS, InsertBefore, Seen);
    if (ArrayBase != nullptr) {
      return B.CreateCall(getStorageStaticArrayElemFn(M), {ArrayBase, RHS});
    }
    return nullptr;
  }

  return nullptr;
}

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore,
                       SmallPtrSetImpl<Value *> &Seen) {
  if (Slot == nullptr || !Seen.insert(Slot).second) {
    return nullptr;
  }

  Module &M = *InsertBefore.getModule();
  LLVMContext &Ctx = M.getContext();
  IRBuilder<> B(&InsertBefore);

  if (auto *C = dyn_cast<ConstantInt>(Slot)) {
    std::optional<uint64_t> Value = getUInt64Constant(C);
    if (!Value.has_value()) {
      return nullptr;
    }
    return B.CreateCall(getStorageSlotFn(M), {getI256(Ctx, *Value)});
  }

  if (auto *Add = dyn_cast<BinaryOperator>(Slot)) {
    if (Add->getOpcode() == Instruction::Add) {
      return buildStorageRefFromAdd(*Add, InsertBefore, Seen);
    }
  }

  auto *Call = dyn_cast<CallBase>(Slot);
  if (Call == nullptr) {
    return nullptr;
  }

  if (std::optional<detail::StorageScratchKeccakMatch> Scratch =
          detail::matchStorageScratchKeccak(*Call)) {
    Value *Base =
        buildStorageRef(getEvidenceValue(Scratch->BaseSlot), InsertBefore, Seen);
    Value *Key = getEvidenceValue(Scratch->Key);
    if (Base == nullptr) {
      return nullptr;
    }
    if (Key == nullptr) {
      return nullptr;
    }
    return B.CreateCall(getStorageMapValueFn(M), {Base, Key});
  }

  if (std::optional<detail::StorageArrayDataKeccakMatch> Data =
          detail::matchStorageArrayDataKeccak(*Call)) {
    Value *Base =
        buildStorageRef(getEvidenceValue(Data->BaseSlot), InsertBefore, Seen);
    if (Base == nullptr) {
      return nullptr;
    }
    return B.CreateCall(getStorageDynamicArrayElemFn(M), {Base, getI256(Ctx, 0)});
  }

  return nullptr;
}

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore) {
  SmallPtrSet<Value *, 8> Seen;
  return buildStorageRef(Slot, InsertBefore, Seen);
}

} // namespace storage_detail
} // namespace notdec::passes::evm
