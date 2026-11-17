#include "Passes/evm/support/PatternHelpers.h"
#include "TypeRecovery/mlsub/MLsubRecovery.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/Debug.h>
#include <optional>

using namespace llvm;

#define DEBUG_TYPE "evm-storage-high-level-rewrite"


#include "StorageRewriteInternal.h"

namespace notdec::passes::evm {

namespace storage_detail {

bool rewriteStorageAccess(CallBase &Call,
                          const SmallPtrSetImpl<CallBase *> &LengthLoads,
                          ArrayRef<Value *> BytesBaseSlots) {
  Module &M = *Call.getModule();
  IRBuilder<> B(&Call);

  if (detail::isCallTo(&Call, "evm_sload") && Call.arg_size() == 1) {
    if (rewriteBytesLongElem(Call, BytesBaseSlots)) {
      return true;
    }
    if (isPackedWritePreservedWordLoad(Call)) {
      debugSkip("packed-store preserved word load", Call);
      return false;
    }
    if (rewritePackedRead(Call)) {
      return true;
    }
    Value *Ref = buildStorageRef(Call.getArgOperand(0), Call);
    if (Ref == nullptr) {
      debugSkip("unmatched sload slot", Call);
      return false;
    }
    if (sameAsAnyValue(Call.getArgOperand(0), BytesBaseSlots)) {
      rewriteBytesShortData(Call, Ref);
      CallInst *Load = B.CreateCall(getStorageBytesLengthLoadFn(M), {Ref});
      Load->copyMetadata(Call);
      Load->takeName(&Call);
      debugRewrite("bytes.length.load", Call, *Load);
      Call.replaceAllUsesWith(Load);
      Call.eraseFromParent();
      return true;
    }
    FunctionCallee LoadFn = LengthLoads.contains(&Call)
                                ? getStorageDynamicArrayLengthLoadFn(M)
                                : getStorageLoadFn(M);
    CallInst *Load = B.CreateCall(LoadFn, {Ref});
    Load->copyMetadata(Call);
    Load->takeName(&Call);
    debugRewrite(LengthLoads.contains(&Call) ? "dynamic_array.length.load"
                                             : "load",
                 Call, *Load);
    Call.replaceAllUsesWith(Load);
    Call.eraseFromParent();
    return true;
  }

  if (detail::isCallTo(&Call, "evm_sstore") && Call.arg_size() == 2) {
    if (rewriteBytesLongElemStore(Call, BytesBaseSlots)) {
      return true;
    }
    if (rewriteBytesLengthStore(Call, BytesBaseSlots)) {
      return true;
    }
    if (rewritePackedStore(Call)) {
      return true;
    }
    Value *Ref = buildStorageRef(Call.getArgOperand(0), Call);
    if (Ref == nullptr) {
      debugSkip("unmatched sstore slot", Call);
      return false;
    }
    bool IsArrayLengthStore =
        callUsesStorageSlotAsDynamicArrayData(*Call.getFunction(),
                                              Call.getArgOperand(0));
    FunctionCallee StoreFn = IsArrayLengthStore
                                 ? getStorageDynamicArrayLengthStoreFn(M)
                                 : getStorageStoreFn(M);
    CallInst *Store = B.CreateCall(StoreFn, {Ref, Call.getArgOperand(1)});
    Store->copyMetadata(Call);
    debugRewrite(IsArrayLengthStore ? "dynamic_array.length.store" : "store",
                 Call, *Store);
    Call.eraseFromParent();
    return true;
  }

  return false;
}

} // namespace storage_detail

using namespace storage_detail;

PreservedAnalyses
EvmStorageHighLevelRewritePass::run(Module &M, ModuleAnalysisManager &MAM) {
  (void)MAM;
  std::unique_ptr<mlsub::MLsubRecovery::Result> &HighTypes = TR.ResultVal;
  if (HighTypes == nullptr || HighTypes->StorageType == nullptr) {
    return PreservedAnalyses::all();
  }

  bool Changed = false;
  SmallVector<CallBase *, 32> Accesses;
  SmallPtrSet<CallBase *, 8> DynamicArrayLengthLoads;
  SmallVector<Value *, 8> BytesBaseSlots;
  for (Function &F : M) {
    if (F.isDeclaration()) {
      continue;
    }
    for (Instruction &I : instructions(F)) {
      auto *Call = dyn_cast<CallBase>(&I);
      if (Call != nullptr &&
          (detail::isCallTo(Call, "evm_sload") ||
           detail::isCallTo(Call, "evm_sstore"))) {
        Accesses.push_back(Call);
        if (isDynamicArrayLengthAccess(*Call)) {
          DynamicArrayLengthLoads.insert(Call);
        }
        if (detail::isCallTo(Call, "evm_sload") && Call->arg_size() == 1 &&
            hasBytesLengthValue(*Call) &&
            !sameAsAnyValue(Call->getArgOperand(0), BytesBaseSlots)) {
          BytesBaseSlots.push_back(Call->getArgOperand(0));
        }
      }
    }
  }

  for (CallBase *Call : Accesses) {
    Changed |= rewriteStorageAccess(*Call, DynamicArrayLengthLoads,
                                    BytesBaseSlots);
  }

  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}


} // namespace notdec::passes::evm
