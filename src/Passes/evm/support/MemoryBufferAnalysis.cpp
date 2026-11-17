#include "Passes/evm/support/MemoryBufferAnalysis.h"
#include "Passes/evm/support/PatternHelpers.h"

#include <llvm/Analysis/CFG.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/Statistic.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

using namespace llvm;

#define DEBUG_TYPE "evm-memory-buffer"

STATISTIC(NumMemoryAllocations,
          "Number of Solidity memory allocations rewritten");
STATISTIC(NumMemoryFinalizeAllocations,
          "Number of Solidity memory allocation finalizers rewritten");
STATISTIC(NumMemoryArrayByteWrites,
          "Number of Solidity memory array byte writes rewritten");

namespace notdec::passes::evm {
namespace {

// Address identity used by this analysis: strict pointer equality.  The
// shared detail::isSameValue also folds free-memory reloads and equal integer
// constants, which would widen the memory-buffer rewrite.
bool isSamePointerValue(Value *LHS, Value *RHS) { return LHS == RHS; }

bool isFreeMemoryPointerClobber(Instruction &I) {
  std::optional<detail::EvmMemoryStore> Store = detail::matchEvmMemoryStore(&I);
  return Store.has_value() && detail::isConstantIntValue(Store->Address, 64);
}

bool hasFreeMemoryPointerClobberBetween(Instruction *From, Instruction *To) {
  if (From == nullptr || To == nullptr || From->getParent() != To->getParent() ||
      !From->comesBefore(To)) {
    return true;
  }
  for (Instruction *I = From->getNextNode(); I != nullptr && I != To;
       I = I->getNextNode()) {
    if (isFreeMemoryPointerClobber(*I)) {
      return true;
    }
  }
  return false;
}

bool blockHasFreeMemoryPointerClobberBefore(BasicBlock &BB,
                                            Instruction *Before) {
  for (Instruction &I : BB) {
    if (&I == Before) {
      return false;
    }
    if (isFreeMemoryPointerClobber(I)) {
      return true;
    }
  }
  return false;
}

bool blockHasFreeMemoryPointerClobberAfter(Instruction &After) {
  for (Instruction *I = After.getNextNode(); I != nullptr;
       I = I->getNextNode()) {
    if (isFreeMemoryPointerClobber(*I)) {
      return true;
    }
  }
  return false;
}

bool hasFreeMemoryPointerClobberBeforeReload(Instruction *Base,
                                             Instruction *Reload,
                                             DominatorTree &DT) {
  if (Base == nullptr || Reload == nullptr) {
    return true;
  }
  if (Base->getParent() == Reload->getParent()) {
    return hasFreeMemoryPointerClobberBetween(Base, Reload);
  }
  if (!DT.dominates(Base, Reload)) {
    return true;
  }

  BasicBlock *ReloadBB = Reload->getParent();
  if (blockHasFreeMemoryPointerClobberAfter(*Base)) {
    return true;
  }

  SmallPtrSet<BasicBlock *, 16> Seen;
  SmallVector<BasicBlock *, 16> Worklist;
  for (BasicBlock *Succ : successors(Base->getParent())) {
    if (isPotentiallyReachable(Succ, ReloadBB, nullptr, &DT)) {
      Worklist.push_back(Succ);
    }
  }

  while (!Worklist.empty()) {
    BasicBlock *BB = Worklist.pop_back_val();
    if (!Seen.insert(BB).second) {
      continue;
    }

    if (BB == ReloadBB) {
      if (blockHasFreeMemoryPointerClobberBefore(*BB, Reload)) {
        return true;
      }
      continue;
    }

    for (Instruction &I : *BB) {
      if (isFreeMemoryPointerClobber(I)) {
        return true;
      }
    }

    for (BasicBlock *Succ : successors(BB)) {
      if (isPotentiallyReachable(Succ, ReloadBB, nullptr, &DT)) {
        Worklist.push_back(Succ);
      }
    }
  }

  return false;
}

bool hasAllocationForBase(ArrayRef<MemoryAllocation> Allocations, Value *Base) {
  for (const MemoryAllocation &Alloc : Allocations) {
    if (Alloc.Base == Base) {
      return true;
    }
  }
  return false;
}

SmallVector<Instruction *, 4> collectFreeMemoryPointerReloads(
    Instruction *Base, ArrayRef<Value *> Bases, DominatorTree &DT) {
  SmallVector<Instruction *, 4> Reloads;
  if (Base == nullptr) {
    return Reloads;
  }
  for (Value *MaybeReload : Bases) {
    auto *Reload = dyn_cast_or_null<Instruction>(MaybeReload);
    if (Reload == nullptr || Reload == Base) {
      continue;
    }
    if (!hasFreeMemoryPointerClobberBeforeReload(Base, Reload, DT)) {
      Reloads.push_back(Reload);
    }
  }
  return Reloads;
}

bool valueAvailableAt(Value *V, Instruction &UsePoint, DominatorTree &DT) {
  auto *Def = dyn_cast_or_null<Instruction>(V);
  if (Def == nullptr) {
    return true;
  }
  if (Def->getParent() == UsePoint.getParent()) {
    return Def->comesBefore(&UsePoint);
  }
  return DT.dominates(Def, &UsePoint);
}

bool isMemoryCopyWriteCall(CallBase *Call) {
  return detail::isCallTo(Call, "evm_calldatacopy") ||
         detail::isCallTo(Call, "evm_returndatacopy") ||
         detail::isCallTo(Call, "evm_codecopy");
}

// Strict form of detail::getOffsetFromBase: only an identical base or a
// literal "add(base, constant)".  The shared helper also folds constant bases,
// which would widen what the memory-buffer rewrite accepts.
std::optional<uint64_t> getDirectOffsetFromBase(Value *Ptr, Value *Base) {
  if (isSamePointerValue(Ptr, Base)) {
    return 0;
  }

  auto *Add = dyn_cast_or_null<BinaryOperator>(Ptr);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return std::nullopt;
  }

  for (unsigned I = 0; I < 2; ++I) {
    if (!isSamePointerValue(Add->getOperand(I), Base)) {
      continue;
    }
    return detail::getUInt64Constant(Add->getOperand(1 - I));
  }
  return std::nullopt;
}

Value *getArrayByteIndexFromPtr(Value *Ptr, Value *ArrayBase) {
  auto *PtrAdd = dyn_cast_or_null<BinaryOperator>(Ptr);
  if (PtrAdd == nullptr || PtrAdd->getOpcode() != Instruction::Add) {
    return nullptr;
  }

  for (unsigned I = 0; I < 2; ++I) {
    if (!isSamePointerValue(PtrAdd->getOperand(I), ArrayBase)) {
      continue;
    }

    Value *DataOffset = PtrAdd->getOperand(1 - I);
    auto *OffsetAdd = dyn_cast_or_null<BinaryOperator>(DataOffset);
    if (OffsetAdd != nullptr && OffsetAdd->getOpcode() == Instruction::Add) {
      for (unsigned J = 0; J < 2; ++J) {
        if (detail::isConstantIntValue(OffsetAdd->getOperand(J), 32)) {
          return OffsetAdd->getOperand(1 - J);
        }
      }
    }

    std::optional<uint64_t> ConstantOffset =
        detail::getUInt64Constant(DataOffset);
    if (ConstantOffset.has_value() && *ConstantOffset >= 32) {
      return ConstantInt::get(DataOffset->getType(), *ConstantOffset - 32);
    }
  }

  return nullptr;
}

Value *getAllocationSize(Value *NewPtr, Value *Base) {
  auto *Add = dyn_cast_or_null<BinaryOperator>(NewPtr);
  if (Add == nullptr || Add->getOpcode() != Instruction::Add) {
    return nullptr;
  }
  if (isSamePointerValue(Add->getOperand(0), Base)) {
    return Add->getOperand(1);
  }
  if (isSamePointerValue(Add->getOperand(1), Base)) {
    return Add->getOperand(0);
  }
  return nullptr;
}

void getOrDeclareMarker(Module &M, StringRef Name, ArrayRef<Type *> Args,
                        Function *&Out) {
  FunctionType *FTy =
      FunctionType::get(Type::getVoidTy(M.getContext()), Args, false);
  FunctionCallee Callee = M.getOrInsertFunction(Name, FTy);
  Out = cast<Function>(Callee.getCallee());
}

Function *getOrDeclareFunction(Module &M, StringRef Name, Type *ReturnType,
                               ArrayRef<Type *> Args) {
  FunctionType *FTy = FunctionType::get(ReturnType, Args, false);
  FunctionCallee Callee = M.getOrInsertFunction(Name, FTy);
  return cast<Function>(Callee.getCallee());
}

Value *asI256(IRBuilder<> &Builder, Value *V) {
  Type *I256 = Builder.getIntNTy(256);
  if (V->getType() == I256) {
    return V;
  }
  if (V->getType()->isIntegerTy() && V->getType()->getIntegerBitWidth() < 256) {
    return Builder.CreateZExt(V, I256);
  }
  if (V->getType()->isIntegerTy() && V->getType()->getIntegerBitWidth() > 256) {
    return Builder.CreateTrunc(V, I256);
  }
  return ConstantInt::get(I256, 0);
}

void insertAllocationMarker(LLVMContext &Ctx, const MemoryAllocation &Alloc) {
  if (Alloc.FinalizePoint == nullptr || Alloc.Base == nullptr ||
      Alloc.Size == nullptr) {
    return;
  }
  Module *M = Alloc.FinalizePoint->getModule();
  Function *Marker = nullptr;
  Type *I256 = Type::getIntNTy(Ctx, 256);
  getOrDeclareMarker(*M, "notdec_solidity_memory_allocation", {I256, I256},
                     Marker);
  IRBuilder<> Builder(Alloc.FinalizePoint);
  Builder.CreateCall(
      Marker, {asI256(Builder, Alloc.Base), asI256(Builder, Alloc.Size)});
}

bool rewriteAllocation(LLVMContext &Ctx, const MemoryAllocation &Alloc,
                       DominatorTree &DT,
                       SmallPtrSetImpl<Instruction *> &RewrittenBases,
                       SmallVectorImpl<Instruction *> &ToErase) {
  auto *BaseLoad = dyn_cast_or_null<Instruction>(Alloc.Base);
  if (BaseLoad == nullptr || Alloc.AllocatePoint == nullptr) {
    return false;
  }
  if (!RewrittenBases.insert(BaseLoad).second) {
    return false;
  }

  Module *M = BaseLoad->getModule();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  Type *PtrTy = PointerType::get(Ctx, 0);
  bool SizeAvailable = Alloc.Size != nullptr &&
                       valueAvailableAt(Alloc.Size, *Alloc.AllocatePoint, DT);
  SmallVector<Type *, 2> AllocArgs;
  if (SizeAvailable) {
    AllocArgs.append({I256, I256});
  }
  Function *AllocFn = getOrDeclareFunction(
      *M, SizeAvailable ? "calloc" : "calloc_unbounded", PtrTy, AllocArgs);
  AllocFn->addRetAttr(Attribute::NoAlias);

  IRBuilder<> AllocBuilder(Alloc.AllocatePoint);
  CallInst *NewBasePtr =
      SizeAvailable
          ? AllocBuilder.CreateCall(AllocFn, {ConstantInt::get(I256, 1),
                                              asI256(AllocBuilder, Alloc.Size)})
          : AllocBuilder.CreateCall(AllocFn);
  Value *NewBase =
      AllocBuilder.CreatePtrToInt(NewBasePtr, I256, "evm.alloc.addr");

  BaseLoad->replaceAllUsesWith(NewBase);
  if (BaseLoad->use_empty()) {
    ToErase.push_back(BaseLoad);
  }
  for (Instruction *Reload : Alloc.Reloads) {
    if (Reload == nullptr || Reload == BaseLoad) {
      continue;
    }
    // A reload of slot 0x40 represents the same allocation base until the free
    // memory pointer is written back. Mark it as rewritten too, so a later
    // allocation candidate cannot rewrite and erase the same load again.
    if (!RewrittenBases.insert(Reload).second) {
      continue;
    }
    Reload->replaceAllUsesWith(NewBase);
    if (Reload->use_empty()) {
      ToErase.push_back(Reload);
    }
  }

  if (!SizeAvailable && Alloc.FinalizePoint != nullptr &&
      Alloc.Size != nullptr) {
    Function *FinalizeFn = getOrDeclareFunction(
        *M, "notdec_evm_finalize_alloc", Type::getVoidTy(Ctx), {I256, I256});
    IRBuilder<> FinalizeBuilder(Alloc.FinalizePoint);
    FinalizeBuilder.CreateCall(FinalizeFn,
                               {asI256(FinalizeBuilder, NewBase),
                                asI256(FinalizeBuilder, Alloc.Size)});
    ++NumMemoryFinalizeAllocations;
  }

  if (Alloc.FinalizePoint != nullptr) {
    ToErase.push_back(Alloc.FinalizePoint);
  }
  return true;
}

void insertArrayByteWriteMarker(LLVMContext &Ctx,
                                const MemoryArrayByteWrite &Write) {
  if (Write.Store == nullptr || Write.ArrayBase == nullptr ||
      Write.Index == nullptr || Write.Value == nullptr) {
    return;
  }
  Module *M = Write.Store->getModule();
  Type *I256 = Type::getIntNTy(Ctx, 256);
  Function *Marker = nullptr;
  getOrDeclareMarker(*M, "notdec_solidity_memory_array_byte_write",
                     {I256, I256, I256}, Marker);

  IRBuilder<> Builder(Write.Store);
  Builder.CreateCall(Marker, {asI256(Builder, Write.ArrayBase),
                              asI256(Builder, Write.Index),
                              asI256(Builder, Write.Value)});
}

} // namespace

MemoryBufferFacts analyzeMemoryBuffers(Function &F, DominatorTree &DT) {
  MemoryBufferFacts Facts;

  for (Instruction &I : instructions(F)) {
    std::optional<detail::EvmMemoryStore> Store =
        detail::matchEvmMemoryStore(&I);
    if (!Store.has_value() || Store->StoreBits != 256) {
      continue;
    }
    if (!detail::isConstantIntValue(Store->Address, 64)) {
      continue;
    }
    Value *NewPtr = Store->StoredValue;
    auto *NewPtrUser = dyn_cast<User>(NewPtr);
    if (NewPtrUser == nullptr) {
      continue;
    }
    for (Value *Op : NewPtrUser->operands()) {
      if (!detail::isFreeMemoryPointerLoad(Op)) {
        continue;
      }
      Value *Size = getAllocationSize(NewPtr, Op);
      if (Size == nullptr) {
        continue;
      }
      MemoryAllocation Alloc;
      Alloc.Base = Op;
      Alloc.Size = Size;
      Alloc.AllocatePoint = cast<Instruction>(Op);
      Alloc.FinalizePoint = &I;
      Alloc.Finalized = true;
      Facts.Allocations.push_back(Alloc);
      break;
    }
  }

  SmallVector<Value *, 8> Bases;
  for (Instruction &I : instructions(F)) {
    if (detail::isFreeMemoryPointerLoad(&I)) {
      Bases.push_back(&I);
    }
  }

  for (Instruction &I : instructions(F)) {
    std::optional<detail::EvmMemoryStore> Store =
        detail::matchEvmMemoryStore(&I);
    if (Store.has_value() && Store->StoreBits == 256) {
      Value *Ptr = Store->Address;
      for (Value *Base : Bases) {
        if (!valueAvailableAt(Base, I, DT)) {
          continue;
        }
        std::optional<uint64_t> Offset = getDirectOffsetFromBase(Ptr, Base);
        if (!Offset.has_value()) {
          continue;
        }
        Facts.WrittenBases.push_back(Base);
        break;
      }
      continue;
    }

    std::optional<detail::EvmMemoryLoad> Load = detail::matchEvmMemoryLoad(&I);
    if (Load.has_value() && !detail::isConstantIntValue(Load->Address, 64)) {
      continue;
    }

    if (Store.has_value() && Store->StoreBits == 8) {
      Value *Ptr = Store->Address;
      for (Value *Base : Bases) {
        if (!valueAvailableAt(Base, I, DT)) {
          continue;
        }
        if (Value *Index = getArrayByteIndexFromPtr(Ptr, Base)) {
          Facts.ArrayByteWrites.push_back(
              MemoryArrayByteWrite{&I, Base, Index, Store->StoredValue});
        }
        std::optional<uint64_t> Offset = getDirectOffsetFromBase(Ptr, Base);
        if (!Offset.has_value()) {
          continue;
        }
        Facts.WrittenBases.push_back(Base);
        break;
      }
      continue;
    }

    auto *Call = dyn_cast<CallBase>(&I);
    if (Call == nullptr) {
      continue;
    }

    if (isMemoryCopyWriteCall(Call) && Call->arg_size() == 5) {
      Value *Dst = Call->getArgOperand(2);
      if (detail::isCallTo(Call, "evm_returndatacopy") && detail::isZero(Dst) &&
          detail::isZero(Call->getArgOperand(3))) {
        continue;
      }
      for (Value *Base : Bases) {
        if (!valueAvailableAt(Base, *Call, DT)) {
          continue;
        }
        std::optional<uint64_t> Offset = getDirectOffsetFromBase(Dst, Base);
        if (!Offset.has_value()) {
          continue;
        }
        Facts.WrittenBases.push_back(Base);
        break;
      }
      continue;
    }

    if (detail::isCallTo(Call, "evm_mcopy") && Call->arg_size() == 4) {
      Value *Dst = Call->getArgOperand(1);
      for (Value *Base : Bases) {
        if (!valueAvailableAt(Base, *Call, DT)) {
          continue;
        }
        std::optional<uint64_t> Offset = getDirectOffsetFromBase(Dst, Base);
        if (!Offset.has_value()) {
          continue;
        }
        Facts.WrittenBases.push_back(Base);
        break;
      }
      continue;
    }
  }

  for (Value *Base : Bases) {
    if (hasAllocationForBase(Facts.Allocations, Base)) {
      continue;
    }
    auto *BaseInst = dyn_cast<Instruction>(Base);
    if (BaseInst == nullptr) {
      continue;
    }

    bool HasWrite = false;
    for (Value *WrittenBase : Facts.WrittenBases) {
      if (WrittenBase == Base) {
        HasWrite = true;
        break;
      }
    }
    if (!HasWrite) {
      continue;
    }

    MemoryAllocation Alloc;
    Alloc.Base = Base;
    Alloc.AllocatePoint = BaseInst;
    Alloc.Reloads = collectFreeMemoryPointerReloads(BaseInst, Bases, DT);
    Alloc.Finalized = false;
    Facts.Allocations.push_back(Alloc);
  }

  return Facts;
}

PreservedAnalyses MemoryBufferRewritePass::run(Function &F,
                                               FunctionAnalysisManager &FAM) {
  LLVMContext &Ctx = F.getContext();
  DominatorTree &DT = FAM.getResult<DominatorTreeAnalysis>(F);
  MemoryBufferFacts Facts = analyzeMemoryBuffers(F, DT);
  bool Changed = false;

  for (const MemoryAllocation &Alloc : Facts.Allocations) {
    insertAllocationMarker(Ctx, Alloc);
    ++NumMemoryAllocations;
    Changed = true;
  }

  for (const MemoryArrayByteWrite &Write : Facts.ArrayByteWrites) {
    insertArrayByteWriteMarker(Ctx, Write);
    ++NumMemoryArrayByteWrites;
    Changed = true;
  }

  SmallVector<Instruction *, 16> ToErase;
  SmallPtrSet<Instruction *, 8> RewrittenBases;
  for (const MemoryAllocation &Alloc : Facts.Allocations) {
    if (rewriteAllocation(Ctx, Alloc, DT, RewrittenBases, ToErase)) {
      Changed = true;
    }
  }

  for (Instruction *I : ToErase) {
    if (I != nullptr && I->getParent() != nullptr && I->use_empty()) {
      I->eraseFromParent();
    }
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}

} // namespace notdec::passes::evm
