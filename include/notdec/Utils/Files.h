#ifndef _NOTDEC_UTILS_FILES_H_
#define _NOTDEC_UTILS_FILES_H_

#include <llvm/ADT/StringRef.h>
#include <string>

namespace llvm {
class Module;
}

std::string getSuffix(std::string fname);

namespace notdec {

// Reads the whole file into a string; an unreadable file yields an empty
// string, which matches the override loaders' "missing document" handling.
std::string readFileToString(const char *path);

// Prints the module to Path and aborts when the file cannot be opened: callers
// use it for debug snapshots whose loss would mislead later analysis.
bool printModule(llvm::Module &M, const char *path);

// Joins two path components with a single '/'.  Behavioral helpers and the
// workdir writers share it so report paths stay consistent.
std::string join(std::string path, std::string elem);

} // namespace notdec

#endif
