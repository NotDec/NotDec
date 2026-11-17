#include "Passes/UndoInstCombine.h"

#include <llvm/Analysis/SimplifyQuery.h>
#include <llvm/Analysis/AssumptionCache.h>
#include <llvm/IR/Dominators.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <vector>

using namespace llvm;

namespace notdec::passes {

PreservedAnalyses UndoInstCombine::run(Function &F,
                                       FunctionAnalysisManager &AM) {
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  const DataLayout &DL = F.getParent()->getDataLayout();
  llvm::IRBuilder<> Builder(F.getParent()->getContext());
  std::vector<Instruction *> toRemove;

  for (BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      // revert: A+B --> A|B iff A and B have no bits set in common.
      if (BinaryOperator *BO = dyn_cast<BinaryOperator>(&I)) {
        if (BO->getOpcode() == Instruction::Or) {
          Value *LHS = BO->getOperand(0);
          Value *RHS = BO->getOperand(1);
          llvm::SimplifyQuery SQ(DL, &DT, &AC, &I);
          if (llvm::haveNoCommonBitsSet(LHS, RHS, SQ)) {
            // https://github.com/llvm/llvm-project/blob/e188aae406f3fecaed65a1f7e6562205f0de937e/llvm/lib/Transforms/InstCombine/InstructionCombining.cpp#L4095
            Builder.SetInsertPoint(BO);
            Instruction *Result =
                llvm::cast<Instruction>(Builder.CreateAdd(LHS, RHS));
            Result->copyMetadata(
                I, {LLVMContext::MD_dbg, LLVMContext::MD_annotation});
            BO->replaceAllUsesWith(Result);
            Result->takeName(BO);
            toRemove.push_back(BO);
          }
        }
      }
    }
  }

  for (Instruction *V : toRemove) {
    V->eraseFromParent();
  }

  return PreservedAnalyses::all();
}

} // namespace notdec::passes
