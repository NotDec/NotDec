#ifndef _NOTDEC_PASSES_OPTMANAGER_H_
#define _NOTDEC_PASSES_OPTMANAGER_H_

#include <llvm/ADT/Statistic.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Value.h>
#include <optional>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Plugins/PassPlugin.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>

#include "DecompilerContext.h"
#include "Passes/StackPointerFinder.h"
#include "TypeRecovery/mlsub/MLsubRecovery.h"
#include "Utils/Files.h"

#include "notdec-llvm2c/Interface.h"

namespace notdec::passes {

// Inputs of one pipeline build.  Grouping them keeps the call sites readable
// and makes the defaults explicit instead of relying on positional arguments.
struct PipelineOptions {
  int Level = 3;
  bool StopBeforeTypeRecovery = false;
  bool FrozenTRInputIR = false;
  std::string HTypeDumpPath;
  std::string MergeEvalDir;
  std::string MergeEvalOracle;
  bool MergeStructPtrLoadStore = true;
  std::string EmitPostConstraintState;
  std::string LoadPostConstraintState;
  std::string EmitMergeListPath;
  bool UseMergeList = false;
  std::string MergeListPath;
  std::string SummaryOverride;
  std::string SignatureOverride;
  std::string ExtraConstraints;
  std::string PolyFuncs;
  bool PolyFuncsEnabled = false;
  std::string PNDiffPolicy;
  std::string NamesPath;
  std::string EmitTypeCatalog;
  std::string NamesReportPath;
};

struct PassEnv {
  // 目前和module耦合。因为类型恢复和模块也耦合
  llvm::Module &Mod;
  // Create the analysis managers.
  llvm::LoopAnalysisManager LAM;
  llvm::FunctionAnalysisManager FAM;
  llvm::CGSCCAnalysisManager SCCAM;
  llvm::ModuleAnalysisManager MAM;
  // add instrumentations.
  llvm::PassInstrumentationCallbacks PIC;
  llvm::StandardInstrumentations SI;
  llvm::PassBuilder PB;
  llvm::ModulePassManager MPM;

  // Registers the analysis managers and the pass-name table.  The definition
  // lives in PassManager.cpp so this header stays declaration-only.
  explicit PassEnv(llvm::Module &Mod);

  std::shared_ptr<mlsub::MLsubRecovery> TR;
  std::string MergeEvalDir;
  std::string MergeEvalOracle;
  std::string EmitPostConstraintState;
  std::string LoadPostConstraintState;
  std::string EmitMergeListPath;
  bool UseMergeList = false;
  std::string MergeListPath;
  std::string SummaryOverride;
  std::string SignatureOverride;
  std::string ExtraConstraints;
  std::string PolyFuncs;
  bool PolyFuncsEnabled = false;
  std::string PNDiffPolicy;
  std::string NamesPath;
  std::string EmitTypeCatalog;
  std::string NamesReportPath;
  int TypeRecoveryLevel = 0;
  bool MergeStructPtrLoadStore = false;

  void prepareTypeRecoveryContext();

  void add_pre_type_recovery_passes();
  void add_type_recovery_passes(int level, bool SplitFreePhi = true);
  // Returns false with Error set when the target cannot run the requested
  // pipeline (the CLI validates the rest before reaching this point).
  bool build_passes(const PipelineOptions &Opts, std::string &Error);
  void add_llvm2c(std::string OutFilePath, ::notdec::llvm2c::Options llvm2cOpt,
                  bool disableTypeRecovery);
  void add_solidity(std::string OutFilePath);
  void run_passes();
  void emit_tr_input_ir(const std::string &OutputPath);
};

struct DecompileConfig {

  DecompileConfig(llvm::Module &Mod, std::string OutFilePath,
                  std::string HTypeDumpPath, notdec::Options opt,
                  ::notdec::llvm2c::Options llvm2cOpt)
      : Mod(Mod), OutFilePath(OutFilePath), HTypeDumpPath(HTypeDumpPath),
        Opts(opt), llvm2cOpt(llvm2cOpt), PE(Mod) {}

  llvm::Module &Mod;
  std::string OutFilePath;
  std::string HTypeDumpPath;
  notdec::Options Opts;
  ::notdec::llvm2c::Options llvm2cOpt;

  PassEnv PE;

  bool build_passes(int level, std::string &Error);
  void run_passes() {
    PE.run_passes();
  }
  void emit_tr_input_ir() { PE.emit_tr_input_ir(Opts.emitTRInputIR); }
};

llvm::FunctionPassManager buildFunctionOptimizations();

} // namespace notdec::passes

#endif
