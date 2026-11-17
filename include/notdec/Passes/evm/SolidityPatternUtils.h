#ifndef _NOTDEC_PASSES_EVM_SOLIDITY_PATTERN_UTILS_H_
#define _NOTDEC_PASSES_EVM_SOLIDITY_PATTERN_UTILS_H_

#include "Passes/evm/SolidityPatterns.h"
#include "notdec-llvm2c/Interface/ExtValuePtr.h"

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ADT/Twine.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Metadata.h>
#include <optional>
#include <string>

namespace notdec::mlsub {
struct EVMStoreEvidence;
} // namespace notdec::mlsub

namespace notdec::ast {
class HType;
class FieldDecl;
class RecordDecl;
} // namespace notdec::ast

namespace notdec::llvm2c {
struct HTypeResult;
} // namespace notdec::llvm2c

namespace notdec::passes::evm::detail {

inline constexpr llvm::StringLiteral KIND_SOLIDITY_SELECTOR_OUTLINED_BODY(
    "notdec.solidity.selector_outlined_body");
inline constexpr llvm::StringLiteral KIND_SOLIDITY_SELECTOR_OUTLINE_SKIPPED(
    "notdec.solidity.selector_outline_skipped");
inline constexpr llvm::StringLiteral KIND_EVM_ORIGINAL_PRIVATE_HELPER(
    "notdec.evm.original_private_helper");
// Shared result for Solidity revert-like exits.  Revert and checked/bounds
// passes both need the terminator kind and a small amount of ABI payload shape.
struct SolidityRevertMatch {
  llvm::StringRef Kind = "encoded_candidate";
  llvm::CallBase *Revert = nullptr;
  std::optional<uint64_t> Selector;
  std::optional<uint64_t> PanicCode;
  std::optional<uint64_t> CustomErrorArgCount;
  std::optional<uint64_t> ErrorStringLength;
  std::optional<std::string> ErrorStringLiteral;
};

// Exact pieces of one canonical nonpayable guard.  The pass consumes only this
// proven shape so the CFG rewrite stays tied to the original match.
struct PayabilityGuardMatch {
  llvm::BasicBlock *GuardBlock = nullptr;
  llvm::BasicBlock *SuccessBlock = nullptr;
  llvm::BasicBlock *FailureBlock = nullptr;
  llvm::CallBase *CallValue = nullptr;
  llvm::ICmpInst *Condition = nullptr;
  llvm::BranchInst *Branch = nullptr;
};

// Compiler-inserted checked operation or bounds guard.  The branch is the guard
// site; the panic code is the stable Solidity reason exposed to tests.
struct CheckedBoundsMatch {
  llvm::StringRef Kind = "unknown";
  llvm::StringRef SkipReason = "";
  llvm::BranchInst *Branch = nullptr;
  llvm::BasicBlock *SuccessBlock = nullptr;
  llvm::BasicBlock *FailureBlock = nullptr;
  llvm::CallBase *Revert = nullptr;
  llvm::SmallVector<llvm::Value *, 3> Operands;
  std::optional<uint64_t> PanicCode;
  bool Rewrite = false;
};

// Storage addressing helpers identify common Solidity sha3-based storage
// shapes without writing marker calls.  Callers decide whether the match is
// useful for their own rewrite.
struct StorageScratchKeccakMatch {
  llvm::CallBase *Sha3 = nullptr;
  notdec::ExtValuePtr Key;
  notdec::ExtValuePtr BaseSlot;
};

struct StorageArrayDataKeccakMatch {
  llvm::CallBase *Sha3 = nullptr;
  notdec::ExtValuePtr BaseSlot;
};

struct StorageMappingAccessMatch {
  llvm::CallBase *Access = nullptr;
  notdec::ExtValuePtr Key;
  notdec::ExtValuePtr BaseSlot;
  llvm::Value *Hash = nullptr;
  llvm::Value *StorageSlot = nullptr;
  uint64_t AccessKind = 0;
};

struct StorageArrayDataAccessMatch {
  llvm::CallBase *Access = nullptr;
  notdec::ExtValuePtr BaseSlot;
  llvm::Value *DataHash = nullptr;
  llvm::Value *StorageSlot = nullptr;
  uint64_t AccessKind = 0;
};

struct PackedStorageAccessMatch {
  llvm::CallBase *Access = nullptr;
  llvm::Value *StorageSlot = nullptr;
  uint64_t AccessKind = 0;
};

enum class HTypeBufferGap {
  None,
  NoPointerType,
  NonRecordPointerType,
};

// Thin view over one ABI/revert/event memory buffer type.  It only exposes the
// record pointee already recovered by MLsub; callers keep all Solidity-specific
// classification and fallback decisions local to their pass.
struct HTypeBufferView {
  notdec::ast::RecordDecl *Record = nullptr;
  notdec::ast::HType *BaseType = nullptr;
  // normalizeTransparentSingleFieldRecords can fold a one-field record at
  // offset 0 into a pointer with a concrete store type.  ABI return still needs
  // to treat that as one payload field instead of falling back to IR scanning.
  bool HasTransparentOffset0Field = false;
  HTypeBufferGap Gap = HTypeBufferGap::None;
};

// EVM memory is represented as native LLVM load/store through inttoptr.  These
// views keep pass code focused on address/value semantics.
struct EvmMemoryLoad {
  llvm::Instruction *Inst = nullptr;
  llvm::Value *Address = nullptr;
  llvm::Value *LoadedValue = nullptr;
};

struct EvmMemoryStore {
  llvm::Instruction *Inst = nullptr;
  llvm::Value *Address = nullptr;
  llvm::Value *StoredValue = nullptr;
  unsigned StoreBits = 0;
};

bool isCallTo(const llvm::Value *V, llvm::StringRef Name);

// Name of the opaque per-entry calldata view helper inserted by
// EvmCalldataAccessPass.  Every public entry calls it once to obtain its own
// buffer view; the declaration is marked polymorphic so MLsub instantiates the
// (trivial) summary per call site and each entry recovers its own layout
// instead of the module-wide join of all entries.
inline constexpr llvm::StringLiteral kEvmCalldataViewName =
    "notdec_evm_calldata_view";

// The second formal of an EVM function: (mem, calldata, returndata, env, ...).
llvm::Argument *getEvmCalldataArgument(llvm::Function &F);
// The entry's calldata view call, or nullptr when there is none.
llvm::CallInst *getEvmCalldataViewCall(llvm::Function &F);
// This function's calldata root: the view call result when present, otherwise
// the %calldata argument (nullptr when the function has no such argument).
llvm::Value *getEvmCalldataRoot(llvm::Function &F);

// True when V is the given calldata root, or a value threaded through
// notdec_evm_calldata_min_size from it.  The per-pass copies used to compare
// against their own root; keep one definition so helper classification and ABI
// decode tracing agree.
bool isCurrentCalldataPointer(const llvm::Value *V,
                              const llvm::Value *Calldata);

// An internal helper function outlined by evm2llvm; it is not part of the
// contract ABI surface.  Since 2026-09-18 evm2llvm emits these helpers with
// internal linkage, which is the only classification signal used here: their
// names (private__<id>_<id> or private_<name>_<id>) are not parsed.  Functions
// named public_* are excluded because SelectorEntryOutliningPass clones selector
// regions into an internal public__notdec_solidity_selector_inline.body.
bool isEvmPrivateHelperFunction(const llvm::Function &F);

llvm::Value *getIntToPtrAddress(llvm::Value *Ptr);
bool isPrivateHelperCall(const llvm::CallBase *Call);
bool isZero(const llvm::Value *V);
bool isConstantIntValue(const llvm::Value *V, uint64_t N);
bool isUInt64Limit(const llvm::Value *V);
bool isUInt64LimitValue(const llvm::Value *V);
bool isUInt64Max(const llvm::Value *V);
std::optional<uint64_t> matchUInt64LimitMinus(const llvm::Value *V);
std::optional<uint64_t>
matchUInt64LimitMinusStrictUpper(const llvm::Value *V);
std::optional<uint64_t>
matchUInt64LimitMinusStrictUpperAllowZero(const llvm::Value *V);
std::optional<uint64_t> matchWrappingAddStrictUpper(const llvm::Value *V);
std::optional<uint64_t> matchWrappingPointerStrictUpper(const llvm::Value *V);
bool isMinus32(const llvm::Value *V);
bool isAllOnes(const llvm::Value *V);
bool isSmallUnsignedMax(const llvm::ConstantInt *C);
bool isUnsignedCleanupToMax(llvm::Value *V, const llvm::APInt &Max);
bool isPowerOfTwoMinusOne(llvm::Value *V);
bool isUnsignedCleanupToMaxValue(llvm::Value *V, llvm::Value *Max);
std::optional<uint64_t>
getUniqueCallsiteArgUInt64Constant(const llvm::Value *V);
llvm::StringRef getCalleeName(const llvm::Value *V);
std::optional<uint64_t> getUInt64Metadata(const llvm::Instruction &I,
                                          llvm::StringRef Kind);
bool isRewriteMarkerCall(const llvm::Instruction &I);
uint64_t getRewriteKindCode(llvm::StringRef Value);
void addPlainMetadata(llvm::LLVMContext &Ctx, llvm::Instruction &I,
                      llvm::StringRef Kind, llvm::StringRef Value);
void addStringMetadata(llvm::LLVMContext &Ctx, llvm::Instruction &I,
                       llvm::StringRef Kind, llvm::StringRef Value);
void addStringMetadata(llvm::LLVMContext &Ctx, llvm::Function &F,
                       llvm::StringRef Kind, llvm::StringRef Value);
void markBlock(llvm::LLVMContext &Ctx, llvm::BasicBlock &BB,
               llvm::StringRef Kind, llvm::StringRef Value);

bool isSelectorFunction(const llvm::Function &F);
bool isPublicEntryFunction(const llvm::Function &F);
bool isDispatcherBlock(llvm::BasicBlock &BB);
bool isPublicCallStub(llvm::BasicBlock &BB);
bool isEmptyRevertBlock(llvm::BasicBlock *BB);
bool isEmptyRejectBlock(llvm::BasicBlock &BB);
void collectReachableBody(
    llvm::BasicBlock *Entry,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Dispatcher,
    llvm::SmallVectorImpl<llvm::BasicBlock *> &Blocks,
    llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region);
bool regionHasBodySignal(
    const llvm::SmallVectorImpl<llvm::BasicBlock *> &Blocks);
llvm::StringRef getOutlineSkipReason(
    const llvm::SmallVectorImpl<llvm::BasicBlock *> &Blocks,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region);
void collectRegionInputs(
    const llvm::SmallVectorImpl<llvm::BasicBlock *> &Blocks,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region,
    llvm::SmallVectorImpl<llvm::Instruction *> &Inputs);
bool regionInputsAvailableAtEntry(
    llvm::ArrayRef<llvm::Instruction *> Inputs, llvm::BasicBlock *Entry,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region,
    llvm::DominatorTree &DT);
llvm::Function *cloneSelectorRegion(
    llvm::Function &F, llvm::ArrayRef<llvm::BasicBlock *> Blocks,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region,
    llvm::BasicBlock *Entry, llvm::ArrayRef<llvm::Instruction *> Inputs);
void replaceRegionWithCall(
    llvm::Function &F, llvm::Function &Outlined,
    llvm::ArrayRef<llvm::BasicBlock *> Blocks,
    const llvm::SmallPtrSetImpl<llvm::BasicBlock *> &Region,
    llvm::BasicBlock *Entry, llvm::ArrayRef<llvm::Instruction *> Inputs);
bool hasWholeSelectorOutlineShape(
    llvm::Function &F, const llvm::SmallVectorImpl<llvm::BasicBlock *> &Blocks);
void replaceWholeFunctionWithCall(llvm::Function &F, llvm::Function &Outlined);

std::optional<PayabilityGuardMatch>
matchPayabilityGuard(llvm::BasicBlock &BB);
void insertPayabilityCfgRewriteMarker(llvm::LLVMContext &Ctx,
                                      const PayabilityGuardMatch &Match);

bool isReturndataSize(llvm::Value *V);
std::optional<uint64_t> getUInt64Constant(llvm::Value *V);
std::optional<uint64_t> getOffsetFromBase(llvm::Value *Offset,
                                          llvm::Value *Base);
std::optional<uint64_t> getSelectorWord(llvm::Value *V);
HTypeBufferView getHTypeBufferView(notdec::llvm2c::HTypeResult &HTypes,
                                   llvm::Value *Base, llvm::CallBase &Use,
                                   unsigned ArgIndex);
HTypeBufferView getHTypeValueBufferView(notdec::llvm2c::HTypeResult &HTypes,
                                        llvm::Value *Base);
bool hasHTypeFieldAt(notdec::ast::RecordDecl &Record, int64_t Offset);
bool hasHTypeBufferFieldAt(const HTypeBufferView &View, int64_t Offset);
llvm::SmallVector<llvm::Value *, 2>
getHTypeFieldStoreValues(llvm::ArrayRef<notdec::mlsub::EVMStoreEvidence> Stores,
                         notdec::ast::RecordDecl &Record, llvm::Value *Base,
                         int64_t Offset);
llvm::SmallVector<llvm::Value *, 2> getHTypeBufferFieldStoreValues(
    llvm::ArrayRef<notdec::mlsub::EVMStoreEvidence> Stores,
    const HTypeBufferView &View, llvm::Value *Base, int64_t Offset);
llvm::SmallVector<llvm::Value *, 2> getHTypeStoreValuesAtOffset(
    llvm::ArrayRef<notdec::mlsub::EVMStoreEvidence> Stores, llvm::Value *Base,
    int64_t Offset);
llvm::SmallVector<llvm::Value *, 2> getHTypeStoreValuesAtOffsetBefore(
    llvm::ArrayRef<notdec::mlsub::EVMStoreEvidence> Stores, llvm::Value *Base,
    int64_t Offset, llvm::Instruction &Before);
std::optional<uint64_t>
getUniqueUInt64FieldValue(llvm::ArrayRef<llvm::Value *> Values,
                          bool &Conflict);
std::optional<EvmMemoryLoad> matchEvmMemoryLoad(llvm::Value *V);
std::optional<EvmMemoryStore> matchEvmMemoryStore(llvm::Instruction *I);
bool isFreeMemoryPointerLoad(llvm::Value *V);
bool isFreeMemoryPointerStore(llvm::Instruction *I);
bool isFreeMemoryAllocationBase(llvm::Value *V);
bool isSameOrReloadedFreeMemoryBase(llvm::Value *LHS, llvm::Value *RHS);
bool isSameValue(llvm::Value *LHS, llvm::Value *RHS);
std::optional<CheckedBoundsMatch>
matchCheckedBoundsGuard(llvm::BasicBlock &BB);

bool dependsOnCallTo(llvm::Value *V, llvm::StringRef Name, unsigned Depth = 8);
bool dependsOnValue(llvm::Value *V, llvm::Value *Target, unsigned Depth = 8);
bool expressionHasPackedStorageOp(llvm::Value *V, unsigned Depth = 8);
std::optional<StorageScratchKeccakMatch>
matchStorageScratchKeccak(llvm::CallBase &Sha3);
std::optional<StorageArrayDataKeccakMatch>
matchStorageArrayDataKeccak(llvm::CallBase &Sha3);
std::optional<StorageMappingAccessMatch>
matchStorageMappingAccess(llvm::CallBase &Access, llvm::Value *StorageSlot,
                          uint64_t AccessKind);
std::optional<StorageArrayDataAccessMatch>
matchStorageArrayDataAccess(llvm::CallBase &Access, llvm::Value *StorageSlot,
                            uint64_t AccessKind);
std::optional<PackedStorageAccessMatch>
matchPackedStorageAccess(llvm::CallBase &Access, uint64_t AccessKind);
llvm::StringRef classifyExternalCall(llvm::StringRef Name);

} // namespace notdec::passes::evm::detail

#endif
