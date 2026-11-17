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
#include "TypeRecovery/mlsub/MLsubGenerator.h"
#include "Utils/Utils.h"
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
  bool MergeStructPtrLoadStore = true;
  std::string EmitPostConstraintState;
  std::string LoadPostConstraintState;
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

  PassEnv(llvm::Module &Mod)
      : Mod(Mod), SI(Mod.getContext(), ::llvm::DebugFlag, false,
                     llvm::PrintPassOptions{.SkipAnalyses = true}),
        PB(nullptr, llvm::PipelineTuningOptions(), std::nullopt, &PIC) {
    SI.registerCallbacks(PIC, &MAM);
    PIC.addClassToPassName("notdec::LinearAllocationRecovery",
                           "linear-allocation-recovery");
    PIC.addClassToPassName("notdec::PointerTypeRecovery",
                           "pointer-type-recovery");
    PIC.addClassToPassName("notdec::passes::evm::PayabilityGuardPass",
                           "evm-payability-guard");
    PIC.addClassToPassName("notdec::passes::evm::AbiParamRecoveryPass",
                           "evm-abi-param-recovery");
    PIC.addClassToPassName("notdec::passes::evm::AbiReturnPass",
                           "evm-abi-return");
    PIC.addClassToPassName("notdec::passes::evm::SolidityRevertPass",
                           "evm-solidity-revert");
    PIC.addClassToPassName("notdec::passes::evm::EventLogPass",
                           "evm-event-log");

    // llvm2c passes
    PIC.addClassToPassName("notdec::llvm2c::AdjustCFGPass", "adjustcfg");
    PIC.addClassToPassName("notdec::llvm2c::RetDupPass", "retdup");
    PIC.addClassToPassName("notdec::llvm2c::DemotePhiPass", "demote-phi");

    // Register all the basic analyses with the managers.
    PB.registerModuleAnalyses(MAM);
    PB.registerCGSCCAnalyses(SCCAM);
    PB.registerFunctionAnalyses(FAM);
    PB.registerLoopAnalyses(LAM);
    PB.crossRegisterProxies(LAM, FAM, SCCAM, MAM);
    MAM.registerPass([&]() { return StackPointerFinderAnalysis(); });
  }

  std::shared_ptr<mlsub::MLsubRecovery> TR;
  std::string MergeEvalDir;
  std::string EmitPostConstraintState;
  std::string LoadPostConstraintState;
  int TypeRecoveryLevel = 0;
  bool MergeStructPtrLoadStore = false;

  void prepareTypeRecoveryContext() {
    if (TR == nullptr) {
      TR = std::make_shared<mlsub::MLsubRecovery>(Mod, MAM);
    }
    TR->setMergeEvalDir(MergeEvalDir);
    TR->setPostConstraintCheckpointDirectories(EmitPostConstraintState,
                                               LoadPostConstraintState);
    TR->setTypeRecoveryLevel(TypeRecoveryLevel);
    TR->setMergeStructPtrLoadStore(MergeStructPtrLoadStore);
  }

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

  bool build_passes(int level, std::string &Error) {
    bool EmitTRInputIR = !Opts.emitTRInputIR.empty();
    int EffectiveLevel = EmitTRInputIR ? std::max(level, 2) : level;
    if (!HTypeDumpPath.empty() && EffectiveLevel < 2) {
      Error = "--dump-htypes requires type recovery (tr-level >= 2).";
      return false;
    }
    if (!Opts.mergeEvalDir.empty() && EffectiveLevel < 2) {
      Error = "--merge-eval-dir requires type recovery (tr-level >= 2).";
      return false;
    }
    PipelineOptions Pipeline;
    Pipeline.Level = EffectiveLevel;
    Pipeline.StopBeforeTypeRecovery = EmitTRInputIR;
    Pipeline.FrozenTRInputIR = Opts.frozenTRInputIR;
    Pipeline.HTypeDumpPath = HTypeDumpPath;
    Pipeline.MergeEvalDir = Opts.mergeEvalDir;
    Pipeline.MergeStructPtrLoadStore = Opts.mergeStructPtrLoadStore;
    Pipeline.EmitPostConstraintState = Opts.emitPostConstraintState;
    Pipeline.LoadPostConstraintState = Opts.loadPostConstraintState;
    if (!PE.build_passes(Pipeline, Error)) {
      return false;
    }
    if (EmitTRInputIR) {
      return true;
    }
    bool isC = getSuffix(OutFilePath) == ".c";
    bool isSolidity = getSuffix(OutFilePath) == ".sol";
    if (isC) {
      PE.add_llvm2c(OutFilePath, llvm2cOpt, EffectiveLevel < 2);
    } else if (isSolidity) {
      if (EffectiveLevel < 2) {
        Error = "Solidity output requires type recovery (tr-level >= 2).";
        return false;
      }
      PE.add_solidity(OutFilePath);
    }
    return true;
  }
  void run_passes() {
    PE.run_passes();
  }
  void emit_tr_input_ir() { PE.emit_tr_input_ir(Opts.emitTRInputIR); }
};

llvm::FunctionPassManager buildFunctionOptimizations();

} // namespace notdec::passes

#endif
