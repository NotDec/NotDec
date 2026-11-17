#ifndef _NOTDEC_PASSES_STACK_ALLOCA_H_
#define _NOTDEC_PASSES_STACK_ALLOCA_H_

#include <llvm/IR/Instruction.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <vector>

namespace notdec {

extern const char *KIND_STACK_DIRECTION;
extern const char *KIND_STACK_DIRECTION_NEGATIVE;
bool isGrowNegative(llvm::Instruction *Inst);

struct LinearAllocationRecovery
    : llvm::PassInfoMixin<LinearAllocationRecovery> {
  static std::string offsetStr(int64_t offset) {
    return offset < 0 ? "N" + std::to_string(-offset) : std::to_string(offset);
  }

  static void matchDynamicAllocas(llvm::Function &F, llvm::Value *SP,
                                  llvm::Instruction *LoadSP,
                                  llvm::Instruction *add_load_sp,
                                  llvm::Value *space, bool isGrowNegative);

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);
};

} // namespace notdec

#endif
