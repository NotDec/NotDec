#include "Passes/output/DecodeOutput.h"

#include <cassert>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <system_error>
#include <utility>

#include <llvm/IR/Module.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include "Passes/PassManager.h"
#include "TypeRecovery/mlsub/MLsubRecovery.h"
#include "Utils/Files.h"
#include "Utils/WorkDir.h"


#ifdef NOTDEC_ENABLE_LLVM2C
#include "notdec-backends/Solidity/Backend.h"
#include "notdec-llvm2c/StructuralAnalysis.h"
#endif

using namespace llvm;

namespace notdec::passes {
namespace {

// Every decode backend writes one output file and aborts on failure: the
// pipeline has already produced the result, so returning would silently drop
// it.  Keep the message in one place so the two backends stay consistent.
std::unique_ptr<raw_fd_ostream> openDecodeOutput(const std::string &Path) {
  std::error_code EC;
  auto OS = std::make_unique<raw_fd_ostream>(Path, EC);
  if (EC) {
    std::cerr << "Cannot open output file: " << Path << std::endl;
    std::cerr << EC.message() << std::endl;
    std::abort();
  }
  return OS;
}

} // namespace

MLsubNotdecLLVM2C::MLsubNotdecLLVM2C(mlsub::MLsubRecovery *TR,
                                     std::string OutFilePath,
                                     ::notdec::llvm2c::Options &llvm2cOpt,
                                     bool disableTypeRecovery)
    : TR(TR), OutFilePath(std::move(OutFilePath)),
      llvm2cOpt(std::move(llvm2cOpt)),
      disableTypeRecovery(disableTypeRecovery) {}

PreservedAnalyses MLsubNotdecLLVM2C::run(Module &M,
                                         ModuleAnalysisManager &MAM) {
  std::string outsuffix = getSuffix(OutFilePath);
  assert(outsuffix == ".c");

  // Run type recovery.
  std::unique_ptr<mlsub::MLsubRecovery::Result> HighTypes;
  if (!disableTypeRecovery) {
    assert(TR != nullptr && "type recovery context is required");
    HighTypes = std::move(TR->getResult(M, MAM));
  }

  std::unique_ptr<raw_fd_ostream> OS = openDecodeOutput(OutFilePath);
  // llvm2cOpt.noDemoteSSA = true;
  notdec::llvm2c::decompileModule(M, MAM, *OS, llvm2cOpt,
                                  std::move(HighTypes));
  std::cout << "Decompile result: " << OutFilePath << std::endl;

  return PreservedAnalyses::all();
}

MLsubNotdecSolidity::MLsubNotdecSolidity(mlsub::MLsubRecovery &TR,
                                         std::string OutFilePath)
    : TR(TR), OutFilePath(std::move(OutFilePath)) {}

PreservedAnalyses MLsubNotdecSolidity::run(Module &M,
                                           ModuleAnalysisManager &MAM) {
  std::string outsuffix = getSuffix(OutFilePath);
  assert(outsuffix == ".sol");

  std::unique_ptr<mlsub::MLsubRecovery::Result> HighTypes =
      std::move(TR.getResult(M, MAM));

  std::unique_ptr<raw_fd_ostream> OS = openDecodeOutput(OutFilePath);

  notdec::backend::solidity::Options Opts;
  if (auto DebugDir = notdec::getWorkDirOpt()) {
    Opts.workDir = *DebugDir;
  }

  const char *WorkDir = Opts.workDir.empty() ? nullptr : Opts.workDir.c_str();
  if (HighTypes) {
    notdec::llvm2c::demoteSSAFixHT(M, MAM, *HighTypes, WorkDir);
  } else {
    notdec::llvm2c::demoteSSA(M, MAM);
  }

  notdec::backend::solidity::decompileModule(M, MAM, *OS, Opts,
                                             std::move(HighTypes));
  std::cout << "Decompile result: " << OutFilePath << std::endl;

  return PreservedAnalyses::all();
}

HTypeDumpPass::HTypeDumpPass(mlsub::MLsubRecovery &TR,
                             llvm::StringRef OutputPath)
    : TR(TR), OutputPath(OutputPath.str()) {}

PreservedAnalyses HTypeDumpPass::run(Module &M, ModuleAnalysisManager &MAM) {
  std::unique_ptr<mlsub::MLsubRecovery::Result> &HighTypes =
      TR.getResult(M, MAM);
  if (HighTypes == nullptr) {
    llvm::errs() << "Error: failed to materialize HType results for dump.\n";
    std::abort();
  }

  std::error_code EC;
  raw_fd_ostream OS(OutputPath, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Cannot open HType dump output file " << OutputPath << ": "
                 << EC.message() << "\n";
    std::abort();
  }
  HighTypes->print(OS);
  return PreservedAnalyses::all();
}

} // namespace notdec::passes
