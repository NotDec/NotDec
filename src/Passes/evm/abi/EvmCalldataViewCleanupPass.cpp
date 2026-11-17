#include "Passes/evm/Passes.h"
#include "Passes/evm/support/PatternHelpers.h"

#include <llvm/ADT/SmallVector.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>

using namespace llvm;

namespace notdec::passes::evm {

PreservedAnalyses EvmCalldataViewCleanupPass::run(Module &M,
                                                   ModuleAnalysisManager &) {
  bool Changed = false;
  for (Function &F : M) {
    if (F.isDeclaration()) {
      continue;
    }
    SmallVector<CallInst *, 4> Views;
    for (Instruction &I : instructions(F)) {
      auto *Call = dyn_cast<CallInst>(&I);
      if (Call != nullptr && detail::isCallTo(Call, detail::kEvmCalldataViewName)) {
        Views.push_back(Call);
      }
    }
    for (CallInst *Call : Views) {
      Call->replaceAllUsesWith(Call->getArgOperand(0));
      Call->eraseFromParent();
      Changed = true;
    }
  }
  if (Function *Decl = M.getFunction(detail::kEvmCalldataViewName)) {
    if (Decl->isDeclaration() && Decl->use_empty()) {
      Decl->eraseFromParent();
      Changed = true;
    }
  }
  return Changed ? PreservedAnalyses::none() : PreservedAnalyses::all();
}
} // namespace notdec::passes::evm
