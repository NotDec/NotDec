#ifndef _NOTDEC_PASSES_WIDE_CONST_STORE_TO_MEMSET_PASS_H_
#define _NOTDEC_PASSES_WIDE_CONST_STORE_TO_MEMSET_PASS_H_

#include <llvm/IR/PassManager.h>

namespace notdec {

// Rewrite wide repeated-byte constant stores to `llvm.memset`.
//
// A store such as `store i128 0` or `store i128 -1` is a bulk fill, not a
// scalar field assignment.  Leaving it in the IR before type recovery makes
// MLsub reason about a 16-byte field and can pollute the recovered struct
// layout (spawning `union_*` decls).  Rewriting it to an `llvm.memset`
// intrinsic keeps the bulk-fill semantics without inventing a wide field.
//
// Only non-volatile, non-atomic stores whose stored type is wider than a
// pointer and at least 16 bytes are rewritten, and only when every stored
// byte is the same constant byte.  Ordinary pointer/integer zeroing
// (`store i64 0` on a 64-bit target) is deliberately left alone.
struct WideConstStoreToMemsetPass
    : llvm::PassInfoMixin<WideConstStoreToMemsetPass> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &AM);
  static bool isRequired() { return true; }
};

} // namespace notdec

#endif
