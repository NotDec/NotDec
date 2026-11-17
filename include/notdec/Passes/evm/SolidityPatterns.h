#ifndef _NOTDEC_PASSES_EVM_SOLIDITY_PATTERNS_H_
#define _NOTDEC_PASSES_EVM_SOLIDITY_PATTERNS_H_

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/PassManager.h>

namespace notdec::mlsub {
class MLsubRecovery;
}

namespace notdec::passes::evm {

// Metadata kinds attached by the EVM passes.  Inline constants keep one home
// for the keys and avoid the class of bug where a .cpp definition drifts from
// the extern declaration.
inline constexpr llvm::StringLiteral KIND_SOLIDITY_NONPAYABLE(
    "notdec.solidity.nonpayable");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_PAYABILITY_GUARD(
    "notdec.solidity.payability_guard");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_ABI_RETURN(
    "notdec.solidity.abi_return");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_REVERT(
    "notdec.solidity.revert");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_CHECKED_BOUNDS(
    "notdec.solidity.checked_bounds");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_EVENT(
    "notdec.solidity.event");
// Decimal ABI argument index (as a string) attached to a rewritten calldata
// word load whose constant byte offset is 4 + 32*i.
inline constexpr llvm::StringLiteral KIND_SOLIDITY_CALLDATA_ARG_INDEX(
    "notdec.solidity.calldata.index");
// Decimal ABI argument index (as a string) attached to the length word of a
// dynamic argument: the load at "head + 4" where head is the offset word of an
// annotated head slot.  The backend renders it as "<arg>.length" for
// bytes/string parameters.
inline constexpr llvm::StringLiteral KIND_SOLIDITY_CALLDATA_LENGTH(
    "notdec.solidity.calldata.length");
// Marker ("1") on every rewritten calldata word load.  The Solidity backend
// falls back to a __evm_calldataload intrinsic for loads that have no
// higher-level identity (no ABI head slot, no dynamic-argument length), so the
// low-level check stays representable and compilable instead of becoming a
// TODO.
inline constexpr llvm::StringLiteral KIND_SOLIDITY_CALLDATA_RAW(
    "notdec.solidity.calldata.raw");
// Per-function summary of a reconstructed Yul function (an EVM subroutine the
// forward compiler kept instead of inlining).  Phase 0 only records the
// calling-convention shape and the parameter-relative calldata reads.
inline constexpr llvm::StringLiteral KIND_EVM_YUL_SUMMARY(
    "notdec.evm.yul_function_summary");

// Rebuilds the Yul-function boundary of the forward chain: the decompiled
// internal helpers with the (mem, calldata, returndata, env, ...) convention
// plus a trailing unused return-label argument are the functions solc's Yul
// optimizer kept and EVMCodeTransform compiled to subroutines.  The pass
// recognizes them and attaches a compact summary (parameter-relative calldata
// reads and their returned elements) for later stages.  It never rewrites IR.
struct EvmYulFunctionSummaryPass
    : llvm::PassInfoMixin<EvmYulFunctionSummaryPass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Splits selector-entry inline fallback/receive bodies into standalone helper
// functions when the CFG boundary is clear.  The pass keeps dispatcher-only
// blocks in the selector function and skips ambiguous regions instead of
// guessing.
struct SelectorEntryOutliningPass
    : llvm::PassInfoMixin<SelectorEntryOutliningPass> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &);

  static bool isRequired() { return true; }
};

// Matches Solidity's canonical nonpayable guard after the generic LLVM
// optimizer has simplified the original stack-lifted condition.
struct PayabilityGuardPass : llvm::PassInfoMixin<PayabilityGuardPass> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &);

  static bool isRequired() { return true; }
};

// Rewrites direct calldata word/range reads into normal LLVM memory accesses
// before type recovery.  The pass keeps calldata as the public entry's
// existing pointer argument instead of introducing a NotDec-specific access
// helper, so MLsub can reason about it like other memory objects.
struct EvmCalldataAccessPass
    : llvm::PassInfoMixin<EvmCalldataAccessPass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Renames small private ABI decoder helpers to Solidity-style helper names
// when their body still matches stable calldata decoder templates.  The pass
// does not change IR semantics or attach decoder summaries.
struct AbiDecoderHelperRenamePass
    : llvm::PassInfoMixin<AbiDecoderHelperRenamePass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Traces the returned words of outlined ABI decoder helpers back to their
// constant calldata offsets and annotates the caller's extractvalue with the
// ABI argument index.  This keeps the decoder half of private-helper recovery
// in metadata instead of requiring call/local materialization in the backend.
struct AbiDecodeResultPass : llvm::PassInfoMixin<AbiDecodeResultPass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Expands the decompiled Yul-function helpers at their call sites, so the
// recovered calldata record sees the absolute per-entry offsets the forward
// compiler's inliner would have produced.  Recursive cycles stay outlined, and
// only the calldata chain is expanded so the helper coverage survives.
struct EvmHelperInliningPass
    : llvm::PassInfoMixin<EvmHelperInliningPass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Rewrites low-level EVM storage reads/writes into composable storage helper
// calls after MLsub has recovered the contract-global storage HType.  The pass
// keeps the address expression rules local and does not create a separate
// marker pass.
struct EvmStorageHighLevelRewritePass
    : llvm::PassInfoMixin<EvmStorageHighLevelRewritePass> {
  mlsub::MLsubRecovery &TR;

  explicit EvmStorageHighLevelRewritePass(mlsub::MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Marks low-risk ABI return sites.  The current pass intentionally does not
// rewrite memory writes because return buffers often share code with dynamic
// object construction.
struct AbiReturnPass : llvm::PassInfoMixin<AbiReturnPass> {
  mlsub::MLsubRecovery &TR;

  explicit AbiReturnPass(mlsub::MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Post-type-recovery ABI parameter identification.  Records the ABI head field
// count of the recovered calldata record and the per-function count derived from
// the calldata.index annotations, and flags entries where they disagree.  The
// recovered record is currently module-wide, so this is measurement plus oracle
// until a per-function refinement lands.
struct AbiParamRecoveryPass : llvm::PassInfoMixin<AbiParamRecoveryPass> {
  mlsub::MLsubRecovery &TR;

  explicit AbiParamRecoveryPass(mlsub::MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Removes the per-entry calldata view calls (notdec_evm_calldata_view) after
// AbiParamRecoveryPass has read the recovered per-entry records.  Every later
// pass and the Solidity backend sees the original %calldata pointer again.
struct EvmCalldataViewCleanupPass
    : llvm::PassInfoMixin<EvmCalldataViewCleanupPass> {
  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Marks empty reverts, Panic(uint256) reverts, and returndata bubbling.
struct SolidityRevertPass : llvm::PassInfoMixin<SolidityRevertPass> {
  mlsub::MLsubRecovery &TR;

  explicit SolidityRevertPass(mlsub::MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

// Marks compiler-inserted checked arithmetic and bounds guards.  Panic guards
// are classified by Solidity's stable Panic(uint256) code; empty reverts stay
// conservative candidates because several compiler and user paths share that
// shape.
struct CheckedBoundsPass : llvm::PassInfoMixin<CheckedBoundsPass> {
  llvm::PreservedAnalyses run(llvm::Function &F,
                              llvm::FunctionAnalysisManager &);

  static bool isRequired() { return true; }
};

// Marks EVM log instructions as event emission candidates.
struct EventLogPass : llvm::PassInfoMixin<EventLogPass> {
  mlsub::MLsubRecovery &TR;

  explicit EventLogPass(mlsub::MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

} // namespace notdec::passes::evm

#endif
