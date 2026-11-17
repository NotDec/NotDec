// Declarations shared by the EVM storage high-level rewrite translation units.
// The rewrite is split by the recovered fact it consumes: packed-slot
// accesses, bytes/string accesses, and the slot-reference builders both use.
// Internal to src/Passes/evm/storage; not part of the installed interface.
#ifndef NOTDEC_PASSES_EVM_STORAGE_REWRITE_INTERNAL_H
#define NOTDEC_PASSES_EVM_STORAGE_REWRITE_INTERNAL_H

#include "Passes/evm/support/PatternHelpers.h"

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <cstdint>
#include <optional>

using namespace llvm;

namespace notdec::passes::evm {
namespace storage_detail {

FunctionCallee getStorageSlotFn(Module &M);

FunctionCallee getStorageFieldFn(Module &M);

FunctionCallee getStorageMapValueFn(Module &M);

FunctionCallee getStorageStaticArrayElemFn(Module &M);

FunctionCallee getStorageDynamicArrayElemFn(Module &M);

FunctionCallee getStorageDynamicArrayLengthLoadFn(Module &M);

FunctionCallee getStorageDynamicArrayLengthStoreFn(Module &M);

FunctionCallee getStoragePackedLoadFn(Module &M);

FunctionCallee getStoragePackedStoreFn(Module &M);

FunctionCallee getStorageBytesLengthLoadFn(Module &M);

FunctionCallee getStorageBytesLengthStoreFn(Module &M);

FunctionCallee getStorageBytesShortDataLoadFn(Module &M);

FunctionCallee getStorageBytesLongElemLoadFn(Module &M);

FunctionCallee getStorageBytesLongElemStoreFn(Module &M);

FunctionCallee getStorageLoadFn(Module &M);

FunctionCallee getStorageStoreFn(Module &M);

ConstantInt *getI256(LLVMContext &Ctx, uint64_t Value);

std::optional<uint64_t> getUInt64Constant(ConstantInt *C);

Value *getEvidenceValue(const ExtValuePtr &Evidence);

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore, SmallPtrSetImpl<Value *> &Seen);;

void debugRewrite(StringRef Kind, const Instruction &OldInst, const Value &Ref);

void debugSkip(StringRef Reason, const Instruction &Inst);

bool callUsesStorageSlotAsDynamicArrayData(Function &F, Value *BaseSlot);

bool isOneBitMask(Value *V);

bool isShiftByOne(Value *V);

bool isBytesLengthFullLen(Value *V, Value *Load);

bool isBytesLengthShortLen(Value *V, Value *FullLen);

bool matchBytesLengthValue(Value *V, Value *Load);

bool isAndWithValueAndConstant(Value *V, Value *Needle, uint64_t Constant);

bool isBytesLengthDecodeHelper(Function *F, unsigned WordArgNo);

bool hasBytesLengthValue(CallBase &Load);

bool looksLikeBytesLengthDecode(Value *Load);

bool isDynamicArrayLengthAccess(CallBase &Call);

std::optional<unsigned> getLowMaskBitWidth(Value *V);

struct PackedBitRange {
  unsigned Offset = 0;
  unsigned Width = 0;
};

std::optional<PackedBitRange> getClearMaskBitRange(Value *V);

bool matchPackedReadSource(Value *V, CallBase &Load, unsigned &Offset);

bool matchPackedReadExtract(Value *V, CallBase &Load, unsigned &Offset, unsigned &Width);

Value *findPackedReadExtract(CallBase &Load, unsigned &Offset, unsigned &Width);

Value *getAndOtherOperandForClearMask(Value *V, PackedBitRange &Range);

bool getOrOperands(Value *V, Value *&LHS, Value *&RHS);

Value *getShiftedWriteValue(Value *V, unsigned &Offset);

CallBase *getSameSlotSLoad(Value *V, Value *StorageSlot);

bool isBytesShortDataMask(Value *V);

Value *findBytesShortDataExtract(CallBase &Load);

bool sameAsAnyValue(Value *Needle, ArrayRef<Value *> Values);

void eraseIfUnused(Value *V);

void eraseDeadTree(Value *V, unsigned Depth = 8);

bool rewritePackedRead(CallBase &Load);

bool matchPackedStoreValue(Value *StorageSlot, Value *StoredValue, unsigned &Offset, unsigned &Width, Value *&WriteValue);

bool isPackedWritePreservedWordLoad(CallBase &Load);

bool rewritePackedStore(CallBase &Store);

Value *buildStorageRefFromAdd(BinaryOperator &Add, Instruction &InsertBefore, SmallPtrSetImpl<Value *> &Seen);

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore, SmallPtrSetImpl<Value *> &Seen);

Value *buildStorageRef(Value *Slot, Instruction &InsertBefore);

bool rewriteBytesShortData(CallBase &Load, Value *Ref);

Value *getDynamicDataIndex(Value *StorageSlot, Value *DataHash);

bool rewriteBytesLongElem(CallBase &Load, ArrayRef<Value *> BytesBaseSlots);

bool rewriteBytesLongElemStore(CallBase &Store, ArrayRef<Value *> BytesBaseSlots);

bool rewriteBytesLengthStore(CallBase &Store, ArrayRef<Value *> BytesBaseSlots);

bool rewriteStorageAccess(CallBase &Call, const SmallPtrSetImpl<CallBase *> &LengthLoads, ArrayRef<Value *> BytesBaseSlots);

} // namespace storage_detail
} // namespace notdec::passes::evm

#endif
