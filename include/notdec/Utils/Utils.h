#ifndef _NOTDEC_UTILS_H_
#define _NOTDEC_UTILS_H_

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/Module.h>
#include <optional>
#include <string>

std::string getSuffix(std::string fname);

enum log_level {
  level_emergent = 0,
  level_alert = 1,
  level_critical = 2,
  level_error = 3,
  level_warning = 4,
  level_notice = 5,
  level_info = 6,
  level_debug = 7
};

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

std::string readFileToString(const char *path);

bool printModule(llvm::Module &M, const char *path);

std::string join(std::string path, std::string elem);

} // namespace notdec

#endif
