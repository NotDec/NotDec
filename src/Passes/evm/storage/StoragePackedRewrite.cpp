// Packed storage-slot rewrites: sub-word read-modify-write of a slot.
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

std::optional<unsigned> getLowMaskBitWidth(Value *V) {
  auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (CI == nullptr) {
    return std::nullopt;
  }
  const APInt &Mask = CI->getValue();
  unsigned Width = Mask.getActiveBits();
  if (Width == 0 || Width >= Mask.getBitWidth()) {
    return std::nullopt;
  }
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    bool Expected = I < Width;
    if (Mask[I] != Expected) {
      return std::nullopt;
    }
  }
  return Width;
}

std::optional<PackedBitRange> getClearMaskBitRange(Value *V) {
  auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (CI == nullptr) {
    return std::nullopt;
  }

  const APInt &Mask = CI->getValue();
  if (Mask.isAllOnes() || Mask.isZero()) {
    return std::nullopt;
  }

  std::optional<unsigned> Start;
  unsigned End = 0;
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    if (!Mask[I]) {
      if (!Start.has_value()) {
        Start = I;
      }
      End = I + 1;
    } else if (Start.has_value()) {
      for (unsigned J = I + 1; J < Mask.getBitWidth(); ++J) {
        if (!Mask[J]) {
          return std::nullopt;
        }
      }
      break;
    }
  }

  if (!Start.has_value() || End <= *Start) {
    return std::nullopt;
  }
  return PackedBitRange{.Offset = *Start, .Width = End - *Start};
}

bool matchPackedReadSource(Value *V, CallBase &Load, unsigned &Offset) {
  if (detail::isSameValue(V, &Load)) {
    Offset = 0;
    return true;
  }
  if (auto *Call = dyn_cast_or_null<CallBase>(V)) {
    if (detail::isCallTo(Call, "evm_shr") && Call->arg_size() == 2 &&
        detail::isSameValue(Call->getArgOperand(1), &Load)) {
      auto Shift = getUInt64Constant(dyn_cast<ConstantInt>(Call->getArgOperand(0)));
      if (Shift.has_value() && *Shift < 256) {
        Offset = static_cast<unsigned>(*Shift);
        return true;
      }
    }
  }
  if (auto *Shift = dyn_cast_or_null<BinaryOperator>(V)) {
    if (Shift->getOpcode() == Instruction::LShr &&
        detail::isSameValue(Shift->getOperand(0), &Load)) {
      auto Amount = getUInt64Constant(dyn_cast<ConstantInt>(Shift->getOperand(1)));
      if (Amount.has_value() && *Amount < 256) {
        Offset = static_cast<unsigned>(*Amount);
        return true;
      }
    }
  }
  return false;
}

bool matchPackedReadExtract(Value *V, CallBase &Load, unsigned &Offset,
                            unsigned &Width) {
  auto MatchOperands = [&](Value *LHS, Value *RHS) {
    if (auto MaskWidth = getLowMaskBitWidth(LHS)) {
      Width = *MaskWidth;
      return matchPackedReadSource(RHS, Load, Offset);
    }
    if (auto MaskWidth = getLowMaskBitWidth(RHS)) {
      Width = *MaskWidth;
      return matchPackedReadSource(LHS, Load, Offset);
    }
    return false;
  };

  if (auto *And = dyn_cast_or_null<BinaryOperator>(V)) {
    return And->getOpcode() == Instruction::And &&
           MatchOperands(And->getOperand(0), And->getOperand(1));
  }
  if (auto *Call = dyn_cast_or_null<CallBase>(V)) {
    return detail::isCallTo(Call, "evm_and") && Call->arg_size() == 2 &&
           MatchOperands(Call->getArgOperand(0), Call->getArgOperand(1));
  }
  return false;
}

Value *findPackedReadExtract(CallBase &Load, unsigned &Offset,
                             unsigned &Width) {
  for (User *LoadUser : Load.users()) {
    if (auto *V = dyn_cast<Value>(LoadUser)) {
      if (matchPackedReadExtract(V, Load, Offset, Width)) {
        return V;
      }
      for (User *NestedUser : V->users()) {
        auto *NestedValue = dyn_cast<Value>(NestedUser);
        if (matchPackedReadExtract(NestedValue, Load, Offset, Width)) {
          return NestedValue;
        }
      }
    }
  }
  return nullptr;
}

Value *getAndOtherOperandForClearMask(Value *V, PackedBitRange &Range) {
  auto Match = [&](Value *LHS, Value *RHS) -> Value * {
    if (auto LHSRange = getClearMaskBitRange(LHS)) {
      Range = *LHSRange;
      return RHS;
    }
    if (auto RHSRange = getClearMaskBitRange(RHS)) {
      Range = *RHSRange;
      return LHS;
    }
    return nullptr;
  };

  if (auto *And = dyn_cast_or_null<BinaryOperator>(V)) {
    if (And->getOpcode() == Instruction::And) {
      return Match(And->getOperand(0), And->getOperand(1));
    }
  }
  if (auto *Call = dyn_cast_or_null<CallBase>(V)) {
    if (detail::isCallTo(Call, "evm_and") && Call->arg_size() == 2) {
      return Match(Call->getArgOperand(0), Call->getArgOperand(1));
    }
  }
  return nullptr;
}

bool getOrOperands(Value *V, Value *&LHS, Value *&RHS) {
  if (auto *Or = dyn_cast_or_null<BinaryOperator>(V)) {
    if (Or->getOpcode() == Instruction::Or) {
      LHS = Or->getOperand(0);
      RHS = Or->getOperand(1);
      return true;
    }
  }
  if (auto *Call = dyn_cast_or_null<CallBase>(V)) {
    if (detail::isCallTo(Call, "evm_or") && Call->arg_size() == 2) {
      LHS = Call->getArgOperand(0);
      RHS = Call->getArgOperand(1);
      return true;
    }
  }
  return false;
}

Value *getShiftedWriteValue(Value *V, unsigned &Offset) {
  if (auto *Call = dyn_cast_or_null<CallBase>(V)) {
    if (detail::isCallTo(Call, "evm_shl") && Call->arg_size() == 2) {
      auto Shift = getUInt64Constant(dyn_cast<ConstantInt>(Call->getArgOperand(0)));
      if (Shift.has_value() && *Shift < 256) {
        Offset = static_cast<unsigned>(*Shift);
        return Call->getArgOperand(1);
      }
    }
  }

  if (auto *Shift = dyn_cast_or_null<BinaryOperator>(V)) {
    if (Shift->getOpcode() == Instruction::Shl) {
      auto Amount = getUInt64Constant(dyn_cast<ConstantInt>(Shift->getOperand(1)));
      if (Amount.has_value() && *Amount < 256) {
        Offset = static_cast<unsigned>(*Amount);
        return Shift->getOperand(0);
      }
    }
  }

  Offset = 0;
  return V;
}

CallBase *getSameSlotSLoad(Value *V, Value *StorageSlot) {
  auto *Load = dyn_cast_or_null<CallBase>(V);
  if (Load == nullptr || !detail::isCallTo(Load, "evm_sload") ||
      Load->arg_size() != 1 ||
      !detail::isSameValue(Load->getArgOperand(0), StorageSlot)) {
    return nullptr;
  }
  return Load;
}

bool rewritePackedRead(CallBase &Load) {
  if (looksLikeBytesLengthDecode(&Load)) {
    return false;
  }

  unsigned Offset = 0;
  unsigned Width = 0;
  Value *Extract = findPackedReadExtract(Load, Offset, Width);
  if (Extract == nullptr) {
    return false;
  }

  SmallPtrSet<Value *, 8> Seen;
  Value *Ref = buildStorageRef(Load.getArgOperand(0), Load, Seen);
  if (Ref == nullptr) {
    return false;
  }

  Module &M = *Load.getModule();
  LLVMContext &Ctx = M.getContext();
  IRBuilder<> B(cast<Instruction>(Extract));
  CallInst *PackedLoad =
      B.CreateCall(getStoragePackedLoadFn(M),
                   {Ref, getI256(Ctx, Offset), getI256(Ctx, Width)});
  PackedLoad->copyMetadata(Load);
  PackedLoad->takeName(Extract);
  debugRewrite("packed.load", Load, *PackedLoad);

  SmallVector<Instruction *, 4> MaybeDead;
  SmallPtrSet<Instruction *, 4> SeenDead;
  auto AddMaybeDead = [&](Value *V) {
    auto *I = dyn_cast_or_null<Instruction>(V);
    if (I != nullptr && SeenDead.insert(I).second) {
      MaybeDead.push_back(I);
    }
  };
  AddMaybeDead(Extract);
  for (User *User : Load.users()) {
    if (auto *V = dyn_cast<Value>(User)) {
      AddMaybeDead(V);
    }
  }

  Extract->replaceAllUsesWith(PackedLoad);
  for (Instruction *I : MaybeDead) {
    eraseIfUnused(I);
  }
  eraseIfUnused(&Load);
  return true;
}

bool matchPackedStoreValue(Value *StorageSlot, Value *StoredValue,
                           unsigned &Offset, unsigned &Width,
                           Value *&WriteValue) {
  Value *OrLHS = nullptr;
  Value *OrRHS = nullptr;
  if (!getOrOperands(StoredValue, OrLHS, OrRHS)) {
    return false;
  }

  auto TryMatch = [&](Value *ClearPart, Value *WritePart) {
    PackedBitRange Range;
    Value *OldValue = getAndOtherOperandForClearMask(ClearPart, Range);
    if (getSameSlotSLoad(OldValue, StorageSlot) == nullptr) {
      return false;
    }

    unsigned ShiftOffset = 0;
    Value *ShiftedValue = getShiftedWriteValue(WritePart, ShiftOffset);
    if (ShiftOffset != Range.Offset || Range.Width == 0) {
      return false;
    }

    Offset = Range.Offset;
    Width = Range.Width;
    WriteValue = ShiftedValue;
    return true;
  };

  return TryMatch(OrLHS, OrRHS) || TryMatch(OrRHS, OrLHS);
}

bool isPackedWritePreservedWordLoad(CallBase &Load) {
  if (!detail::isCallTo(&Load, "evm_sload") || Load.arg_size() != 1) {
    return false;
  }

  for (User *AndUser : Load.users()) {
    PackedBitRange Range;
    if (getAndOtherOperandForClearMask(dyn_cast<Value>(AndUser), Range) ==
        nullptr) {
      continue;
    }
    for (User *OrUser : AndUser->users()) {
      auto *StoredValue = dyn_cast<Value>(OrUser);
      if (StoredValue == nullptr) {
        continue;
      }
      for (User *StoreUser : OrUser->users()) {
        auto *Store = dyn_cast<CallBase>(StoreUser);
        unsigned Offset = 0;
        unsigned Width = 0;
        Value *WriteValue = nullptr;
        if (Store != nullptr && detail::isCallTo(Store, "evm_sstore") &&
            Store->arg_size() == 2 &&
            detail::isSameValue(Store->getArgOperand(0),
                                Load.getArgOperand(0)) &&
            detail::isSameValue(Store->getArgOperand(1), StoredValue) &&
            matchPackedStoreValue(Store->getArgOperand(0),
                                  Store->getArgOperand(1), Offset, Width,
                                  WriteValue)) {
          return true;
        }
      }
    }
  }
  return false;
}

bool rewritePackedStore(CallBase &Store) {
  if (!detail::isCallTo(&Store, "evm_sstore") || Store.arg_size() != 2) {
    return false;
  }

  unsigned Offset = 0;
  unsigned Width = 0;
  Value *WriteValue = nullptr;
  if (!matchPackedStoreValue(Store.getArgOperand(0), Store.getArgOperand(1),
                             Offset, Width, WriteValue)) {
    return false;
  }

  SmallPtrSet<Value *, 8> Seen;
  Value *Ref = buildStorageRef(Store.getArgOperand(0), Store, Seen);
  if (Ref == nullptr) {
    return false;
  }

  Module &M = *Store.getModule();
  LLVMContext &Ctx = M.getContext();
  IRBuilder<> B(&Store);
  CallInst *PackedStore =
      B.CreateCall(getStoragePackedStoreFn(M),
                   {Ref, getI256(Ctx, Offset), getI256(Ctx, Width), WriteValue});
  PackedStore->copyMetadata(Store);
  debugRewrite("packed.store", Store, *PackedStore);

  Value *StoredValue = Store.getArgOperand(1);
  Store.eraseFromParent();
  eraseDeadTree(StoredValue);
  return true;
}

} // namespace storage_detail
} // namespace notdec::passes::evm
