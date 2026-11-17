#ifndef _NOTDEC_PASSES_MEMSET_STORE_FUSER_H_
#define _NOTDEC_PASSES_MEMSET_STORE_FUSER_H_

#include <llvm/IR/PassManager.h>

namespace notdec {

// Fold constant stores that are adjacent to, or fully contained in, an
// existing llvm.memset with the same fill byte into that memset.  The IDA
// microcode already recognises bulk zeroing (rep stos) as a memset, but the
// scalar head/tail stores of the same source-level call survive next to it;
// they are still recorded as field evidence by the type recovery, which turns
// them into bogus struct members.  See microsub2/logs 66.
struct MemsetStoreFuser : llvm::PassInfoMixin<MemsetStoreFuser> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &);
};

} // namespace notdec

#endif
