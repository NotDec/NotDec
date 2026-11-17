#include "cli/InputLoader.h"

#include "Utils/Files.h"

#include <iostream>
#include <string>

#include <llvm/IRReader/IRReader.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/raw_ostream.h>

#ifdef NOTDEC_ENABLE_WASM
#include "notdec-wasm2llvm/interface.h"
#endif

using namespace llvm;

namespace notdec::cli {

std::optional<int> loadInput(notdec::DecompilerContext &Ctx,
                             const DriverOptions &Opts) {
  std::string Suffix = getSuffix(Opts.InputPath);
  if (Suffix.empty()) {
    std::cout << "no extension for input file. exiting." << std::endl;
    return 0;
  }

  if (Suffix == ".ll" || Suffix == ".bc") {
    std::cout << "Loading LLVM IR: " << Opts.InputPath << std::endl;
    SMDiagnostic Err;
    Ctx.setModule(parseIRFile(Opts.InputPath, Err, Ctx.context));
    // TODO: enable optimization?
    if (!Ctx.hasModule()) {
      Err.print("IR parsing failed: ", errs());
      return 0;
    }
    return std::nullopt;
  }

#ifdef NOTDEC_ENABLE_WASM
  if (Suffix == ".wasm") {
    std::cout << "Loading Wasm: " << Opts.InputPath << std::endl;
    notdec::frontend::parse_wasm(Ctx.context, Ctx.getModule(), Opts.WasmOpts,
                                 Opts.InputPath);
    return std::nullopt;
  }
  if (Suffix == ".wat") {
    std::cout << "Loading Wat: " << Opts.InputPath << std::endl;
    notdec::frontend::parse_wat(Ctx.context, Ctx.getModule(), Opts.WasmOpts,
                                Opts.InputPath);
    return std::nullopt;
  }
#endif

  std::cout << "unknown extension " << Suffix << " for input file. exiting."
            << std::endl;
  return 0;
}

} // namespace notdec::cli
