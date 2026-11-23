#include "cli/OptionsValidation.h"

#include <algorithm>
#include <cstdlib>
#include <string>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>

#include "Utils/Files.h"

namespace notdec::cli {
namespace {

std::string describeInputSuffix(llvm::StringRef Suffix) {
  return Suffix.empty() ? std::string("<no extension>") : Suffix.str();
}

// Stage A / stage B are separate runs over frozen IR.  The hint keeps the two
// commands next to the error that rejected the combination.
void appendFrozenTRInputWorkflowHint(std::string &Msg,
                                     llvm::StringRef InputPath) {
  Msg += "\nHint: stage B expects frozen .ll/.bc from --emit-tr-input-ir.";
  Msg += "\nExample stage A:\n  ./build/bin/notdec ";
  Msg += InputPath.str();
  Msg +=
      " --emit-tr-input-ir=/tmp/notdec-tr-input.ll --tr-level=2"
      "\nExample stage B:\n  NOTDEC_EXTRA_CONSTRAINTS=<constraints.json> "
      "./build/bin/notdec /tmp/notdec-tr-input.ll --tr-level=2 "
      "--frozen-tr-input-ir -o /tmp/out.ll";
}

bool isFrozenIRInput(llvm::StringRef Suffix) {
  return Suffix == ".ll" || Suffix == ".bc";
}

} // namespace

std::optional<std::string> validateOptions(const DriverOptions &Opts) {
  const std::string Suffix = getSuffix(Opts.InputPath);
  const std::string SuffixDesc = describeInputSuffix(Suffix);
  const bool HasPostConstraintCheckpoint =
      !Opts.Opts.emitPostConstraintState.empty() ||
      !Opts.Opts.loadPostConstraintState.empty();
  const bool EmitsTRInputIR = !Opts.Opts.emitTRInputIR.empty();
  const bool HasExtraConstraints = !Opts.Opts.extraConstraints.empty();

  if (!Opts.WorkDirOverride.empty() && !Opts.GenWorkDir) {
    return "--work-dir requires --gen-work-dir.";
  }
  if (Opts.Opts.fastWorkDir && !Opts.GenWorkDir) {
    return "--fast-work-dir requires --gen-work-dir.";
  }
  if (EmitsTRInputIR && !Opts.OutputPath.empty()) {
    return "--emit-tr-input-ir cannot be combined with -o.";
  }
  if (EmitsTRInputIR && !Opts.HTypeDumpPath.empty()) {
    return "--emit-tr-input-ir cannot be combined with --dump-htypes.";
  }
  if (EmitsTRInputIR && !Opts.Opts.mergeEvalDir.empty()) {
    return "--emit-tr-input-ir cannot be combined with --merge-eval-dir.";
  }
  if (Opts.Opts.frozenTRInputIR && EmitsTRInputIR) {
    return "--frozen-tr-input-ir cannot be combined with --emit-tr-input-ir.";
  }
  if (!Opts.Opts.emitPostConstraintState.empty() &&
      !Opts.Opts.loadPostConstraintState.empty()) {
    return "--emit-post-constraint-state and --load-post-constraint-state "
           "cannot be used together.";
  }
  if (HasPostConstraintCheckpoint && EmitsTRInputIR) {
    return "post-constraint checkpoint options cannot be combined with "
           "--emit-tr-input-ir.";
  }
  if (HasPostConstraintCheckpoint && !Opts.Opts.frozenTRInputIR) {
    std::string Msg = "post-constraint checkpoint options require "
                      "--frozen-tr-input-ir.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }
  if (HasPostConstraintCheckpoint && !isFrozenIRInput(Suffix)) {
    return "post-constraint checkpoint options require a frozen .ll or .bc "
           "input, but current input has suffix " +
           SuffixDesc + ".";
  }
  if (!Opts.OutputPath.empty()) {
    // Missing output directories should be a normal CLI error, not an abort
    // deep inside the pass manager when the writer fails to open the file.
    llvm::StringRef Parent = llvm::sys::path::parent_path(Opts.OutputPath);
    if (!Parent.empty() && !llvm::sys::fs::exists(Parent)) {
      return "output directory does not exist: " + Parent.str();
    }
  }
  if (HasPostConstraintCheckpoint && Opts.Opts.trLevel < 2) {
    return "post-constraint checkpoint options require --tr-level >= 2.";
  }
  if (Opts.Opts.useMergeList && Opts.Opts.mergeListPath.empty()) {
    return "--merge-mode=list requires --merge-list=<path>.";
  }
  if (!Opts.Opts.useMergeList && !Opts.Opts.mergeListPath.empty()) {
    return "--merge-list requires --merge-mode=list.";
  }
  if (Opts.Opts.useMergeList && !Opts.Opts.loadPostConstraintState.empty()) {
    return "--merge-mode=list cannot be combined with "
           "--load-post-constraint-state (the checkpoint already contains "
           "the merge decisions).";
  }
  if (Opts.Opts.useMergeList && !Opts.Opts.emitMergeList.empty()) {
    return "--merge-mode=list cannot re-export --emit-merge-list; run "
           "auto mode to produce a list.";
  }
  if (Opts.Opts.useMergeList && Opts.Opts.trLevel < 2) {
    return "--merge-mode=list requires --tr-level >= 2.";
  }
  if (!Opts.Opts.loadPostConstraintState.empty() &&
      !Opts.Opts.mergeEvalDir.empty()) {
    return "--load-post-constraint-state cannot currently be combined with "
           "--merge-eval-dir because historical merge witnesses are not in the "
           "checkpoint.";
  }
  if (HasExtraConstraints && EmitsTRInputIR) {
    std::string Msg = "NOTDEC_EXTRA_CONSTRAINTS cannot be combined with "
                      "--emit-tr-input-ir.\nReason: --emit-tr-input-ir is "
                      "stage A, while NOTDEC_EXTRA_CONSTRAINTS is stage B.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }
  if (HasExtraConstraints && !isFrozenIRInput(Suffix)) {
    std::string Msg =
        "NOTDEC_EXTRA_CONSTRAINTS only supports frozen .ll/.bc stage-B inputs, "
        "but current input " +
        Opts.InputPath + " has suffix " + SuffixDesc +
        ".\nReason: extra-constraint selectors and ir_anchor are interpreted "
        "against frozen pre-type-recovery LLVM IR, not against raw frontend "
        "input.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }
  if (HasExtraConstraints && !Opts.Opts.frozenTRInputIR) {
    std::string Msg =
        "NOTDEC_EXTRA_CONSTRAINTS requires --frozen-tr-input-ir even when the "
        "input is " +
        SuffixDesc +
        ".\nReason: the flag makes stage-B semantics explicit and ensures the "
        "pre-type-recovery normalization pipeline is not rerun.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }
  if (Opts.Opts.frozenTRInputIR && !isFrozenIRInput(Suffix)) {
    std::string Msg = "--frozen-tr-input-ir requires a .ll or .bc input, but "
                      "current input " +
                      Opts.InputPath + " has suffix " + SuffixDesc +
                      ".\nReason: stage B runs directly on frozen LLVM IR "
                      "rather than on raw frontend input.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }
  if (Opts.Opts.frozenTRInputIR && Opts.Opts.trLevel < 2) {
    std::string Msg =
        "--frozen-tr-input-ir requires --tr-level >= 2, but current value is " +
        std::to_string(Opts.Opts.trLevel) +
        ".\nReason: stage B means running type recovery on frozen LLVM IR, so "
        "levels 0/1 are not valid in this mode.";
    appendFrozenTRInputWorkflowHint(Msg, Opts.InputPath);
    return Msg;
  }

  // Checks that used to live in DecompileConfig::build_passes.  --emit-tr-input-ir
  // is stage A and already forces level >= 2 there, so the effective level is
  // what the pipeline will actually run at.
  const int EffectiveLevel =
      EmitsTRInputIR ? std::max(Opts.Opts.trLevel, 2) : Opts.Opts.trLevel;
  if (!Opts.HTypeDumpPath.empty() && EffectiveLevel < 2) {
    return "--dump-htypes requires type recovery (tr-level >= 2).";
  }
  if (!Opts.Opts.mergeEvalDir.empty() && EffectiveLevel < 2) {
    return "--merge-eval-dir requires type recovery (tr-level >= 2).";
  }
  if (!Opts.Opts.mergeEvalOracle.empty() && Opts.Opts.mergeEvalDir.empty()) {
    return "--merge-eval-oracle requires --merge-eval-dir (the oracle replaces "
           "the DI metadata source, the summary is still written there).";
  }
  if (getSuffix(Opts.OutputPath) == ".sol" && EffectiveLevel < 2) {
    return "Solidity output requires type recovery (tr-level >= 2).";
  }

  return std::nullopt;
}

} // namespace notdec::cli
