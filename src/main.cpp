#include <cstdlib>
#include <exception>
#include <string>

#include <llvm/Support/Signals.h>
#include <llvm/Support/raw_ostream.h>

#ifdef NOTDEC_ENABLE_WASM
#include "notdec-wasm2llvm/interface.h"
#endif

#ifdef NOTDEC_ENABLE_LLVM2C
#include "notdec-llvm2c/Interface.h"
#endif

#include "binarysub/binarysub-primitive-semantics.h"
#include "Passes/PassManager.h"
#include "Utils/WorkDir.h"
#include "cli/InputLoader.h"
#include <llvm/Support/FileSystem.h>

#include "cli/Options.h"
#include "cli/OptionsValidation.h"
#include "cli/SemanticConfig.h"
#include "cli/OutputWriter.h"

using namespace llvm;

namespace {

binarysub::expected<void, binarysub::Error>
configurePrimitiveSemanticRegistry(const notdec::Options &Opts) {
  binarysub::clearGlobalPrimitiveSemanticRegistry();
  auto &Registry = binarysub::globalPrimitiveSemanticRegistry();

  for (const auto &Path : Opts.primitiveSemanticLatticeFiles) {
    auto Family = Registry.registerFamilyFromDotFile(Path);
    if (!Family) {
      return binarysub::make_unexpected(Family.error());
    }
  }

  return {};
}

[[noreturn]] void printTerminateStackTrace() {
  llvm::errs() << "Fatal: unhandled C++ exception or terminate() called.\n";
  if (auto Ex = std::current_exception()) {
    try {
      std::rethrow_exception(Ex);
    } catch (const std::exception &E) {
      llvm::errs() << "Exception: " << E.what() << "\n";
    } catch (...) {
      llvm::errs() << "Exception: non-std exception\n";
    }
  }
  llvm::sys::PrintStackTrace(llvm::errs());
  std::abort();
}

} // namespace

int main(int argc, char *argv[]) {
  llvm::sys::PrintStackTraceOnErrorSignal(argv[0]);
  std::set_terminate(printTerminateStackTrace);

  notdec::cli::DriverOptions Driver;
  if (int RC = notdec::cli::parseCommandLine(argc, argv, Driver)) {
    return RC;
  }
  if (!Driver.Opts.semanticConfigPath.empty()) {
    notdec::cli::SemanticConfig Config;
    std::string ConfigError;
    if (!notdec::cli::loadSemanticConfig(Driver.Opts.semanticConfigPath, Config,
                                         ConfigError) ||
        !notdec::cli::applySemanticConfig(Config, Driver.Opts, ConfigError)) {
      llvm::errs() << "Error: " << ConfigError << "\n";
      return 1;
    }
  }

  if (auto Error = notdec::cli::validateOptions(Driver)) {
    llvm::errs() << "Error: " << *Error << "\n";
    return 1;
  }

  if (auto RegistrySetup = configurePrimitiveSemanticRegistry(Driver.Opts);
      !RegistrySetup) {
    llvm::errs() << "Error: failed to configure primitive semantic lattice: "
                 << RegistrySetup.error().msg << "\n";
    return 1;
  }

  notdec::setWorkDir(Driver.Opts.workDir);
  notdec::setFastWorkDir(Driver.Opts.fastWorkDir);
  notdec::cli::configureWorkDirLLVMReports(Driver.Opts.workDir);

  notdec::DecompilerContext Ctx(Driver.InputPath, Driver.Opts);
  if (auto RC = notdec::cli::loadInput(Ctx, Driver)) {
    return *RC;
  }

  // 命名报告一次运行一份：先删掉上一次的文件，避免 merge 写入时把旧条目带进来。
  if (!Driver.Opts.namesReportPath.empty()) {
    llvm::sys::fs::remove(Driver.Opts.namesReportPath);
  }

  auto &M = Ctx.getModule();
  auto llvm2cOpts = notdec::cli::llvm2cOptions();
  llvm2cOpts.workDir = Ctx.opt.workDir;
  // --llvm2c-diag / --llvm2c-strict 由 llvm2c 的 Commandlines.def 注册，
  // getLLVM2COptions() 已经把取值填进 llvm2cOpts，这里不再重复定义同名选项
  // （同一个进程里重复注册会让 llvm::cl 直接报 CommandLine Error）。
  notdec::passes::DecompileConfig conf(M, Driver.OutputPath, Driver.HTypeDumpPath,
                                       Ctx.opt, llvm2cOpts);
  std::string PipelineError;
  if (!conf.build_passes(Driver.Opts.trLevel, PipelineError)) {
    llvm::errs() << "Error: " << PipelineError << "\n";
    return 1;
  }
  conf.run_passes();

  if (!Driver.Opts.emitTRInputIR.empty()) {
    conf.emit_tr_input_ir();
    return 0;
  }

  if (int RC = notdec::cli::writeOutput(M, Driver.OutputPath)) {
    return RC;
  }

#ifdef NOTDEC_ENABLE_WASM
  notdec::frontend::free_buffer();
#endif
  return 0;
}
