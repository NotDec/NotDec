#ifndef _NOTDEC_PASSES_UNDO_INST_COMBINE_H_
#define _NOTDEC_PASSES_UNDO_INST_COMBINE_H_

#include <llvm/IR/PassManager.h>

namespace notdec::passes {

// Reverts one InstCombine rewrite that the Wasm lifting depends on: the
// "A+B -> A|B when the operands share no bits" fold turns an address addition
// into an or, which the stack/allocation matchers no longer recognise.
struct UndoInstCombine : llvm::PassInfoMixin<UndoInstCombine> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &AM);

  static bool isRequired() { return true; }
};

} // namespace notdec::passes

#endif
