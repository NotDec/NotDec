#ifndef _NOTDEC_CLI_OPTIONS_H_
#define _NOTDEC_CLI_OPTIONS_H_

#include <string>
#include <vector>

#include "DecompilerContext.h"
#include "Utils/Logging.h"

#include "notdec-llvm2c/Interface.h"

#ifdef NOTDEC_ENABLE_WASM
#include "notdec-wasm2llvm/interface.h"
#endif

namespace notdec::cli {

// Everything the driver needs after commandline parsing.  The cl::opt objects
// themselves stay private to Options.cpp; the rest of the driver only reads
// this structure so option handling and pipeline setup stay separate.
struct DriverOptions {
  std::string InputPath;
  std::string OutputPath;
  std::string HTypeDumpPath;
  notdec::Options Opts;
  bool GenWorkDir = false;
  std::string WorkDirOverride;

#ifdef NOTDEC_ENABLE_WASM
  // Prepared here because the wasm frontend option globals come from
  // notdec-wasm2llvm/commandlines.def, which must be included exactly once.
  notdec::frontend::wasm::Options WasmOpts{};
#endif
};

// Defines and parses the command line.  Returns 0 on success; a non-zero value
// is a process exit code for a command-line error reported by LLVM itself.
int parseCommandLine(int argc, char **argv, DriverOptions &Out);

// Snapshot of the backend's commandline options.  The definition lives in
// notdec-llvm2c/Commandlines.def, which cli/Options.cpp includes; exposing this
// bridge keeps those option globals in one translation unit.
::notdec::llvm2c::Options llvm2cOptions();

// Routes LLVM's own timing report into the work directory when the user asked
// for --time-passes but did not name an --info-output-file themselves.
void configureWorkDirLLVMReports(llvm::StringRef WorkDir);

} // namespace notdec::cli

#endif
