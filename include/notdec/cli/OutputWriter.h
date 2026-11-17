#ifndef _NOTDEC_CLI_OUTPUT_WRITER_H_
#define _NOTDEC_CLI_OUTPUT_WRITER_H_

#include <llvm/ADT/StringRef.h>

namespace llvm {
class Module;
}

namespace notdec::cli {

// Writes the final module according to the output suffix (.ll/.bc); .c/.sol
// are produced by the backend pass, so they are a no-op here.  Returns 0 on
// success, otherwise the process exit code after reporting the error.
int writeOutput(llvm::Module &M, llvm::StringRef OutputPath);

} // namespace notdec::cli

#endif
