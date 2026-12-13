#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <iostream>
#include <llvm/IR/PassManager.h>
#include <llvm/Support/Debug.h>
#include <llvm/Support/FileSystem.h>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/Analysis/SimplifyQuery.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Pass.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/BDCE.h>
#include <llvm/Transforms/Scalar/DCE.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/Scalar/IndVarSimplify.h>
#include <llvm/Transforms/Scalar/InstSimplifyPass.h>
#include <llvm/Transforms/Scalar/LoopRotation.h>
#include <llvm/Transforms/Scalar/MemCpyOptimizer.h>
#include <llvm/Transforms/Scalar/SCCP.h>
#include <llvm/Transforms/Scalar/Scalarizer.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/SimplifyCFGOptions.h>

#include "Passes/AllocAnnotator.h"
#include "Passes/FreePhiSplitPass.h"
#include "Passes/WideConstStoreToMemsetPass.h"
#include "Passes/DangerousTypePatternScan.h"
#include "Passes/MemsetStoreFuser.h"
#include "Passes/MemOpMatcher.h"
#include "Passes/evm/support/MemoryBufferAnalysis.h"
#include "Passes/PassManager.h"
#include "Passes/UndoInstCombine.h"
#include "Passes/SemanticNames.h"
#include "Passes/output/DecodeOutput.h"
#include "Passes/ReorderBlocks.h"
#include "Passes/LinearAllocationRecovery.h"
#include "Passes/evm/Passes.h"
#include "TypeRecovery/mlsub/MLsubRecovery.h"
#include "TypeRecovery/mlsub/PolymorphicMarking.h"
#include "Utils/Files.h"
#include "Utils/WorkDir.h"


#ifdef NOTDEC_ENABLE_LLVM2C
#include "notdec-backends/Solidity/Backend.h"
#include "notdec-llvm2c/Interface.h"
#include "notdec-llvm2c/StructuralAnalysis.h"
#endif

namespace notdec::passes {


using namespace llvm;

namespace {

// PipelineOptions::FrozenTRInputIR for the pipeline currently being built.
// add_type_recovery_passes() only receives (level, SplitFreePhi), so
// build_passes() records the frozen flag here while it assembles the
// pipeline; WideConstStoreToMemsetPass honours it (frozen TR-input IR must
// stay byte-identical to the staged input). Pipelines are built
// synchronously on one thread, and the flag is reset on every build.
thread_local bool FrozenTRInputIRForCurrentPipeline = false;

// The middle-end passes currently encode Wasm lowering assumptions. Keep the
// target split explicit so native source IR can run type recovery without
// accidentally reusing Wasm stack/memory recovery passes.
enum class TargetArch { Wasm, Evm, X64, Other };

TargetArch classifyTargetArch(StringRef Triple) {
  if (Triple.starts_with("wasm32") || Triple.starts_with("wasm64")) {
    return TargetArch::Wasm;
  }
  if (Triple.starts_with("evm")) {
    return TargetArch::Evm;
  }
  if (Triple.starts_with("x86_64") || Triple.starts_with("amd64")) {
    return TargetArch::X64;
  }
  return TargetArch::Other;
}

} // namespace

PassEnv::PassEnv(Module &Mod)
    : Mod(Mod), SI(Mod.getContext(), ::llvm::DebugFlag, false,
                  llvm::PrintPassOptions{.SkipAnalyses = true}),
      PB(nullptr, llvm::PipelineTuningOptions(), std::nullopt, &PIC) {
  SI.registerCallbacks(PIC, &MAM);
  // Keep -debug-pass-manager output readable: every pass this pipeline runs
  // gets a stable kebab-case name instead of its C++ class name.
  PIC.addClassToPassName("notdec::LinearAllocationRecovery",
                         "linear-allocation-recovery");
  PIC.addClassToPassName("notdec::MemsetMatcher", "memset-matcher");
  PIC.addClassToPassName("notdec::MemcpyMatcher", "memcpy-matcher");
  PIC.addClassToPassName("notdec::MemsetStoreFuser",
                         "memset-store-fuser");
  PIC.addClassToPassName("notdec::passes::UndoInstCombine",
                         "undo-inst-combine");
  PIC.addClassToPassName("notdec::passes::ReorderBlocksPass",
                         "reorder-blocks");
  PIC.addClassToPassName("notdec::AllocAnnotator", "alloc-annotator");
  PIC.addClassToPassName("notdec::DangerousTypePatternScan",
                         "dangerous-type-pattern-scan");
  PIC.addClassToPassName("notdec::FreePhiSplitPass", "free-phi-split");
  PIC.addClassToPassName("notdec::WideConstStoreToMemsetPass",
                         "wide-const-store-to-memset");
  PIC.addClassToPassName("notdec::mlsub::PolymorphicMarkingPass",
                         "mlsub-polymorphic-marking");
  PIC.addClassToPassName("notdec::mlsub::MLsubRecoveryMain",
                         "mlsub-recovery");
  PIC.addClassToPassName("notdec::mlsub::MLsubRecoveryOpt",
                         "mlsub-recovery-opt");
  PIC.addClassToPassName("notdec::passes::evm::EvmYulFunctionSummaryPass",
                         "evm-yul-summary");
  PIC.addClassToPassName("notdec::passes::evm::EvmHelperInliningPass",
                         "evm-helper-inlining");
  PIC.addClassToPassName("notdec::passes::evm::SelectorEntryOutliningPass",
                         "evm-selector-entry");
  PIC.addClassToPassName("notdec::passes::evm::PayabilityGuardPass",
                         "evm-payability-guard");
  PIC.addClassToPassName("notdec::passes::evm::MemoryBufferRewritePass",
                         "evm-memory-buffer");
  PIC.addClassToPassName("notdec::passes::evm::EvmCalldataAccessPass",
                         "evm-calldata-access");
  PIC.addClassToPassName("notdec::passes::evm::AbiDecoderHelperRenamePass",
                         "evm-abi-decoder-rename");
  PIC.addClassToPassName("notdec::passes::evm::AbiDecodeResultPass",
                         "evm-abi-decode-result");
  PIC.addClassToPassName("notdec::passes::evm::AbiParamRecoveryPass",
                         "evm-abi-param-recovery");
  PIC.addClassToPassName("notdec::passes::evm::AbiReturnPass",
                         "evm-abi-return");
  PIC.addClassToPassName("notdec::passes::evm::SolidityRevertPass",
                         "evm-solidity-revert");
  PIC.addClassToPassName("notdec::passes::evm::CheckedBoundsPass",
                         "evm-checked-bounds");
  PIC.addClassToPassName("notdec::passes::evm::EventLogPass",
                         "evm-event-log");
  PIC.addClassToPassName("notdec::passes::evm::EvmCalldataViewCleanupPass",
                         "evm-calldata-view-cleanup");
  PIC.addClassToPassName(
      "notdec::passes::evm::EvmStorageHighLevelRewritePass",
      "evm-storage-rewrite");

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

void PassEnv::prepareTypeRecoveryContext() {
  if (TR == nullptr) {
    TR = std::make_shared<mlsub::MLsubRecovery>(Mod, MAM);
  }
  TR->setMergeEvalDir(MergeEvalDir);
  TR->setMergeEvalOracle(MergeEvalOracle);
  TR->setPostConstraintCheckpointDirectories(EmitPostConstraintState,
                                             LoadPostConstraintState);
  TR->setTypeRecoveryLevel(TypeRecoveryLevel);
  TR->setMergeStructPtrLoadStore(MergeStructPtrLoadStore);
  TR->setEmitMergeListPath(EmitMergeListPath);
  TR->setNameBindingFiles(NamesPath, EmitTypeCatalog, NamesReportPath);
  TR->setSemanticInputFiles(SummaryOverride, SignatureOverride,
                            ExtraConstraints, PolyFuncs, PolyFuncsEnabled,
                            PNDiffPolicy);
  if (UseMergeList) {
    TR->setMergeListMode(MergeListPath);
  }
}

bool DecompileConfig::build_passes(int level, std::string &Error) {
  bool EmitTRInputIR = !Opts.emitTRInputIR.empty();
  int EffectiveLevel = EmitTRInputIR ? std::max(level, 2) : level;
  // The CLI validates these combinations; keep the checks here as a guard for
  // library callers that build the pipeline directly.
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
  Pipeline.MergeEvalOracle = Opts.mergeEvalOracle;
  Pipeline.MergeStructPtrLoadStore = Opts.mergeStructPtrLoadStore;
  Pipeline.EmitPostConstraintState = Opts.emitPostConstraintState;
  Pipeline.LoadPostConstraintState = Opts.loadPostConstraintState;
  Pipeline.EmitMergeListPath = Opts.emitMergeList;
  Pipeline.UseMergeList = Opts.useMergeList;
  Pipeline.MergeListPath = Opts.mergeListPath;
  Pipeline.SummaryOverride = Opts.summaryOverride;
  Pipeline.SignatureOverride = Opts.signatureOverride;
  Pipeline.ExtraConstraints = Opts.extraConstraints;
  Pipeline.PolyFuncs = Opts.polyFuncs;
  Pipeline.PolyFuncsEnabled = Opts.polyFuncsEnabled;
  Pipeline.PNDiffPolicy = Opts.pndiffPolicy;
  Pipeline.NamesPath = Opts.namesPath;
  Pipeline.EmitTypeCatalog = Opts.emitTypeCatalog;
  Pipeline.NamesReportPath = Opts.namesReportPath;
  if (!PE.build_passes(Pipeline, Error)) {
    return false;
  }
  if (EmitTRInputIR) {
    return true;
  }
  bool isC = getSuffix(OutFilePath) == ".c";
  bool isSolidity = getSuffix(OutFilePath) == ".sol";
  if (isC) {
    // 值名必须在所有分析产物之后、llvm2c 之前应用（见 SemanticNames.h）。
    // 先物化类型结果：类型/字段名要在改 IR 名字之前落地，否则类型 anchor 会
    // 因为值名改变了稳定文本而解析不到。
    if (!Opts.namesPath.empty()) {
      PE.MPM.addPass(MaterializeHTypeResultPass(PE.TR.get()));
      PE.MPM.addPass(ApplyValueNamesPass(Opts.namesPath, Opts.namesReportPath));
    }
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

void PassEnv::add_pre_type_recovery_passes() {
  FunctionPassManager FPM = buildFunctionOptimizations();
  // MPM.addPass(FunctionRenamer());
  // MPM.addPass(createModuleToFunctionPassAdaptor(stack()));
  // MPM.addPass(createModuleToFunctionPassAdaptor(llvm::DCEPass()));
  MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));

  MPM.addPass(VerifierPass(false));
  MPM.addPass(LinearAllocationRecovery());
  // MPM.addPass(PointerTypeRecovery(
  //     llvm::DebugFlag &&
  //     llvm::isCurrentDebugType("pointer-type-recovery")));
  MPM.addPass(VerifierPass(false));
  MPM.addPass(createModuleToFunctionPassAdaptor(MemsetMatcher()));
  MPM.addPass(createModuleToFunctionPassAdaptor(MemcpyMatcher()));
  // instcombine will revert matched memset and memcpy!!!
  // MPM.addPass(createModuleToFunctionPassAdaptor(InstCombinePass()));
  MPM.addPass(createModuleToFunctionPassAdaptor(UndoInstCombine()));
  MPM.addPass(createModuleToFunctionPassAdaptor(BDCEPass()));
  // MPM.addPass(createModuleToFunctionPassAdaptor(
  //     createFunctionToLoopPassAdaptor(LoopRotatePass())));
  // MPM.addPass(createModuleToFunctionPassAdaptor(
  //     createFunctionToLoopPassAdaptor(IndVarSimplifyPass())));
  MPM.addPass(createModuleToFunctionPassAdaptor(ReorderBlocksPass()));
}

void PassEnv::add_type_recovery_passes(int level, bool SplitFreePhi) {
  ScalarizerPassOptions ScalarizerOptions;
  ScalarizerOptions.ScalarizeLoadStore = true;
  // MLsub reasons about scalar memory fields.  Source/native IR may still carry
  // SLP-created vector loads and stores, which otherwise look like one wide
  // field access and block struct-pointer merge policies.
  MPM.addPass(
      createModuleToFunctionPassAdaptor(ScalarizerPass(ScalarizerOptions)));
  // Rewrite wide repeated-byte constant stores (`store i128 0`, ...) to
  // memset so type recovery does not invent a wide struct field for a bulk
  // fill. Skipped for frozen TR-input IR and on the EVM pipeline
  // (SplitFreePhi is false there), mirroring FreePhiSplitPass placement.
  if (SplitFreePhi && !FrozenTRInputIRForCurrentPipeline) {
    MPM.addPass(
        createModuleToFunctionPassAdaptor(WideConstStoreToMemsetPass()));
  }
  if (SplitFreePhi) {
    MPM.addPass(createModuleToFunctionPassAdaptor(FreePhiSplitPass()));
  }
  // 类型推理前扫描危险模式：对可能让推理爆炸的函数报 warning。
  MPM.addPass(DangerousTypePatternScan());
  // 多态函数识别与标记：必须在类型推理前完成（多态 SCC 会成为摘要边界，
  // 层号 +1 且不参与同层合并，调用点各自实例化）。
  MPM.addPass(mlsub::PolymorphicMarkingPass(*TR));
  MPM.addPass(mlsub::MLsubRecoveryMain(*TR));

  // level 3 with additional optimization and cleanup.
  if (level >= 3) {
    MPM.addPass(createModuleToFunctionPassAdaptor(ReorderBlocksPass()));
    MPM.addPass(mlsub::MLsubRecoveryOpt(*TR));
    MPM.addPass(createModuleToFunctionPassAdaptor(InstCombinePass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(PromotePass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(GVNPass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(BDCEPass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(InstCombinePass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(
        SimplifyCFGPass(SimplifyCFGOptions())));
    MPM.addPass(createModuleToFunctionPassAdaptor(InstCombinePass()));
    MPM.addPass(createModuleToFunctionPassAdaptor(UndoInstCombine()));
    MPM.addPass(createModuleToFunctionPassAdaptor(AllocAnnotator()));

    if (const char *val = std::getenv("NOTDEC_KEEP_DEAD_STACK")) {
      if ((std::strcmp(val, "1") == 0)) {
        // TODO MLSUB: support dead stack recovery in the new pipeline.
      }
    }
    MPM.addPass(createModuleToFunctionPassAdaptor(ReorderBlocksPass()));
  }
}

bool PassEnv::build_passes(const PipelineOptions &Opts, std::string &Error) {
  FrozenTRInputIRForCurrentPipeline = Opts.FrozenTRInputIR;
  MergeEvalDir = Opts.MergeEvalDir;
  MergeEvalOracle = Opts.MergeEvalOracle;
  EmitPostConstraintState = Opts.EmitPostConstraintState;
  LoadPostConstraintState = Opts.LoadPostConstraintState;
  EmitMergeListPath = Opts.EmitMergeListPath;
  UseMergeList = Opts.UseMergeList;
  MergeListPath = Opts.MergeListPath;
  SummaryOverride = Opts.SummaryOverride;
  SignatureOverride = Opts.SignatureOverride;
  ExtraConstraints = Opts.ExtraConstraints;
  PolyFuncs = Opts.PolyFuncs;
  PolyFuncsEnabled = Opts.PolyFuncsEnabled;
  PNDiffPolicy = Opts.PNDiffPolicy;
  NamesPath = Opts.NamesPath;
  EmitTypeCatalog = Opts.EmitTypeCatalog;
  NamesReportPath = Opts.NamesReportPath;
  TypeRecoveryLevel = Opts.Level;
  MergeStructPtrLoadStore = Opts.MergeStructPtrLoadStore;
  int level = Opts.Level;
  TargetArch Arch = classifyTargetArch(Mod.getTargetTriple().getTriple());
  // The EVM Solidity pipeline is validated at --tr-level<=2.  Level 3 adds
  // MLsubRecoveryOpt, which is still an unimplemented stub that asserts; clamp
  // instead of crashing on the CLI default.
  if (Arch == TargetArch::Evm && level >= 3) {
    llvm::errs() << "Warning: EVM target supports --tr-level<=2; using 2.\n";
    level = 2;
    TypeRecoveryLevel = level;
  }
  switch (Arch) {
  case TargetArch::Wasm:
    break;
  case TargetArch::Evm:
    if (!Opts.FrozenTRInputIR) {
      // Reconstruct the Yul-function boundary first: the decompiled helpers
      // with the (mem, calldata, returndata, env, ...) convention are the
      // functions the forward compiler kept instead of inlining.  Recording
      // their summaries before any canonicalization keeps the lifted shape.
      MPM.addPass(evm::EvmYulFunctionSummaryPass());
      // Restore the source-level shape before anything else matches on it: the
      // decompiled subroutines exist only because the forward compiler's Yul
      // inliner kept them.  Expanding them here means every later EVM pass --
      // entry outlining, the per-entry calldata view, the calldata.index
      // annotations -- sees the absolute offsets the original Solidity had,
      // which is what the ABI parameter recovery needs.
      MPM.addPass(evm::EvmHelperInliningPass());
      // EVM inputs still benefit from LLVM's local canonicalization before
      // Solidity/EVM-specific matchers inspect the IR. Keep this target-local
      // pipeline separate from the Wasm pre-TR passes because those still
      // assume Wasm memory and stack shapes.
      MPM.addPass(
          createModuleToFunctionPassAdaptor(buildFunctionOptimizations()));
      MPM.addPass(createModuleToFunctionPassAdaptor(
          evm::SelectorEntryOutliningPass()));
      MPM.addPass(
          createModuleToFunctionPassAdaptor(evm::PayabilityGuardPass()));
      MPM.addPass(
          createModuleToFunctionPassAdaptor(evm::MemoryBufferRewritePass()));
      MPM.addPass(evm::EvmCalldataAccessPass());
      MPM.addPass(evm::AbiDecoderHelperRenamePass());
      MPM.addPass(createModuleToFunctionPassAdaptor(InstCombinePass()));
      MPM.addPass(evm::AbiDecodeResultPass());
    }
    MPM.addPass(VerifierPass(false));
    if (level >= 2) {
      prepareTypeRecoveryContext();
      if (Opts.StopBeforeTypeRecovery) {
        return true;
      }
      add_type_recovery_passes(level, /*SplitFreePhi=*/false);
      if (!Opts.HTypeDumpPath.empty()) {
        MPM.addPass(HTypeDumpPass(*TR, Opts.HTypeDumpPath));
      }
      MPM.addPass(evm::AbiParamRecoveryPass(*TR));
      // The per-entry calldata view is a type-recovery device only; drop it
      // before every later pass and the backend see it.
      MPM.addPass(evm::EvmCalldataViewCleanupPass());
      MPM.addPass(evm::AbiReturnPass(*TR));
      MPM.addPass(evm::SolidityRevertPass(*TR));
      MPM.addPass(createModuleToFunctionPassAdaptor(evm::CheckedBoundsPass()));
      MPM.addPass(evm::EventLogPass(*TR));
      MPM.addPass(evm::EvmStorageHighLevelRewritePass(*TR));
    }
    // Views must never reach the backend, including TR levels that skip the
    // post-TR measurement passes.
    MPM.addPass(evm::EvmCalldataViewCleanupPass());
    return true;
  case TargetArch::X64:
    if (level >= 2) {
      // Source-built native IR is already normal LLVM IR. Do not run the Wasm
      // pre-TR recovery passes here; they assume Wasm-specific stack/memory
      // shapes and can rewrite x64 source IR in the wrong direction.
      prepareTypeRecoveryContext();
      if (Opts.StopBeforeTypeRecovery) {
        return true;
      }
      add_type_recovery_passes(level);
      if (!Opts.HTypeDumpPath.empty()) {
        MPM.addPass(HTypeDumpPass(*TR, Opts.HTypeDumpPath));
      }
    }
    return true;
  case TargetArch::Other:
    if (!Opts.HTypeDumpPath.empty() || !MergeEvalDir.empty()) {
      Error = "HType dump / merge eval requires a target with type recovery "
              "pipeline support.";
      return false;
    }
    return true;
  }

  if (level < 1) {
    return true;
  }

  if (level >= 2) {
    prepareTypeRecoveryContext();
    if (!Opts.FrozenTRInputIR) {
      add_pre_type_recovery_passes();
      if (Opts.StopBeforeTypeRecovery) {
        return true;
      }
    }
    add_type_recovery_passes(level);
    if (!Opts.HTypeDumpPath.empty()) {
      MPM.addPass(HTypeDumpPass(*TR, Opts.HTypeDumpPath));
    }
    return true;
  }

  FunctionPassManager FPM = buildFunctionOptimizations();
  MPM.addPass(createModuleToFunctionPassAdaptor(std::move(FPM)));
  return true;
}

void PassEnv::add_llvm2c(std::string OutFilePath,
                         ::notdec::llvm2c::Options llvm2cOpt,
                         bool disableTypeRecovery) {
  MPM.addPass(MLsubNotdecLLVM2C(disableTypeRecovery ? nullptr : TR.get(),
                                OutFilePath, llvm2cOpt,
                                disableTypeRecovery));
}

void PassEnv::add_solidity(std::string OutFilePath) {
  MPM.addPass(MLsubNotdecSolidity(*TR, OutFilePath));
}

void PassEnv::run_passes() {
  if (auto DebugDir = notdec::getWorkDirOpt()) {
    llvm::sys::fs::create_directories(*DebugDir);
    printModule(Mod, join(*DebugDir, "00-lifted.ll").c_str());
  }

  MPM.run(Mod, MAM);
}

void PassEnv::emit_tr_input_ir(const std::string &OutputPath) {
  if (TR == nullptr) {
    llvm::errs() << "Error: --emit-tr-input-ir requires the pre-type-recovery "
                    "pipeline to be initialized.\n";
    std::abort();
  }
  TR->emitTRInputArtifacts(Mod, OutputPath);
}

// 需要去掉尾递归等优化，因此需要构建自己的Pass。
llvm::FunctionPassManager buildFunctionOptimizations() {
  FunctionPassManager
      FPM; // = PB.buildFunctionSimplificationPipeline(OptimizationLevel::O1,
           // ThinOrFullLTOPhase::None);

  FPM.addPass(VerifierPass());
  FPM.addPass(InstCombinePass());
  FPM.addPass(SimplifyCFGPass(SimplifyCFGOptions()));
  FPM.addPass(InstCombinePass());
  FPM.addPass(llvm::PromotePass());
  FPM.addPass(llvm::GVNPass());

  // Specially optimize memory movement as it doesn't look like dataflow in SSA.
  // FPM.addPass(MemCpyOptPass());

  // Sparse conditional constant propagation.
  // FIXME: It isn't clear why we do this *after* loop passes rather than
  // before...
  FPM.addPass(SCCPPass());

  // Delete dead bit computations (instcombine runs after to fold away the dead
  // computations, and then ADCE will run later to exploit any new DCE
  // opportunities that creates).
  FPM.addPass(BDCEPass());

  // Run instcombine after redundancy and dead bit elimination to exploit
  // opportunities opened up by them.
  FPM.addPass(InstCombinePass());
  // Finally, do an expensive DCE pass to catch all the dead code exposed by
  // the simplifications and basic cleanup after all the simplifications.
  // TODO: Investigate if this is too expensive.
  FPM.addPass(ADCEPass());
  FPM.addPass(InstCombinePass());
  // 简化Phi里面重复的基本块和值
  FPM.addPass(SimplifyCFGPass(SimplifyCFGOptions()));

  return FPM;
}

} // namespace notdec::passes
