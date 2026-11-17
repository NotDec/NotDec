#ifndef _NOTDEC_PASSES_OUTPUT_DECODE_OUTPUT_H_
#define _NOTDEC_PASSES_OUTPUT_DECODE_OUTPUT_H_

// Passes that end the pipeline by writing the decoded module: the llvm2c C
// backend, the Solidity backend, and the --dump-htypes writer.  They live
// outside PassManager.cpp because they own output-file state, not pipeline
// assembly.

#include <string>

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/PassManager.h>

#include "notdec-llvm2c/Interface.h"

namespace notdec::mlsub {
class MLsubRecovery;
}

namespace notdec::passes {

// Decodes the module to C through notdec-llvm2c.
struct MLsubNotdecLLVM2C : llvm::PassInfoMixin<MLsubNotdecLLVM2C> {
  mlsub::MLsubRecovery *TR = nullptr;
  std::string OutFilePath;
  ::notdec::llvm2c::Options llvm2cOpt;
  bool disableTypeRecovery = false;

  MLsubNotdecLLVM2C(mlsub::MLsubRecovery *TR, std::string OutFilePath,
                    ::notdec::llvm2c::Options &llvm2cOpt,
                    bool disableTypeRecovery);

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &MAM);

  static bool isRequired() { return true; }
};

// Decodes the module to Solidity-like source through the Solidity backend.
struct MLsubNotdecSolidity : llvm::PassInfoMixin<MLsubNotdecSolidity> {
  mlsub::MLsubRecovery &TR;
  std::string OutFilePath;

  MLsubNotdecSolidity(mlsub::MLsubRecovery &TR, std::string OutFilePath);

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &MAM);

  static bool isRequired() { return true; }
};

// Writes the recovered HType result of the current module.
struct HTypeDumpPass : llvm::PassInfoMixin<HTypeDumpPass> {
  mlsub::MLsubRecovery &TR;
  std::string OutputPath;

  HTypeDumpPass(mlsub::MLsubRecovery &TR, llvm::StringRef OutputPath);

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &MAM);

  static bool isRequired() { return true; }
};

} // namespace notdec::passes

#endif
