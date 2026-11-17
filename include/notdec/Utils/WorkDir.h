#ifndef _NOTDEC_UTILS_WORKDIR_H_
#define _NOTDEC_UTILS_WORKDIR_H_

#include <llvm/ADT/StringRef.h>
#include <optional>
#include <string>

namespace notdec {

// Process-wide work directory for the current run.  The CLI sets it once before
// the pipeline runs; pass code only reads it, because the debug reports are
// written by passes that are not otherwise connected to the CLI.
std::string getDefaultWorkDir(const std::string &inputPath);
void setWorkDir(std::string path);
void setFastWorkDir(bool enabled);
llvm::StringRef getWorkDir();
bool hasWorkDir();
bool isFastWorkDir();
std::optional<std::string> getWorkDirOpt();
void appendWorkDirLog(llvm::StringRef fileName, llvm::StringRef content);
inline void appendRecoveryPassLog(llvm::StringRef content) {
  appendWorkDirLog("01-recovery-passes.log", content);
}

} // namespace notdec

#endif
