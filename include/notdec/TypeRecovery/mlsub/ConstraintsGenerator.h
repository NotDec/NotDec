#ifndef _NOTDEC_MLSUB_CONSTRAINTS_GENERATOR_H_
#define _NOTDEC_MLSUB_CONSTRAINTS_GENERATOR_H_

// Constraint generation for one SCC: the visitor that walks the IR, the
// on-demand merge policies, and the PNDiff/type-node bookkeeping.  The recovery
// driver that owns SCCs and overrides lives in MLsubRecovery.h.

#include <array>
#include <cassert>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <execinfo.h>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <ostream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/CallGraph.h>
#include <llvm/IR/Constant.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/InstVisitor.h>
#include <llvm/IR/InstrTypes.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/Support/JSON.h>

#include "TypeRecovery/mlsub/EVMStoreEvidence.h"
#include "TypeRecovery/mlsub/MergePolicyEval.h"
#include "TypeRecovery/mlsub/MergeList.h"
#include "TypeRecovery/mlsub/Types.h"
#include "binarysub/EventLog.h"
#include "binarysub/PNDiff.h"
#include "binarysub/binarysub-core.h"
#include "notdec-backends/Core/HTypeResult.h"
#include "notdec-llvm2c/Interface/ExtValuePtr.h"
#include "notdec-llvm2c/Interface/ValueNamer.h"

namespace notdec::mlsub {

using binarysub::SimpleType;

// Workdir files repeat the same verbose value labels across SCC reports. Keep
// one cache for a complete top-down pass so label formatting is paid once per
// ExtValuePtr without giving the cache a lifetime beyond the LLVM module run.
using ExtValueLabelCache = std::map<ExtValuePtr, std::string>;

// Stack-protector canary helpers (FS/GS segment reads). A store of such a
// value into a pointer is ABI frame padding, not a source-level object field.
bool isOpaqueSegmentReadValue(const llvm::Value *V);
bool isStackCanarySlotValue(const ExtValuePtr &Slot);

// One gate for the statistics-style diagnostics. NOTDEC_DIAG=<list> selects
// categories: "stats", "graph", "simplify", "timing", "field-origins"; "1" or
// "all" enables every category; unset/empty/"0" disables them. The list is
// parsed once per process (binarysub::diag_enabled) and only the gate changes:
// the text each site prints is untouched.
bool diagEnabled(llvm::StringRef Name);

// genTypes phases are sequential within one SCC. Keeping only microsecond
// counters lets solveAndLowerTypes() aggregate every SCC without retaining any
// type graph or debug-output state.

// Process-wide provenance for summary copies.  The instantiation observer runs
// while one generator copies a callee summary, but the copy is consumed by the
// caller generator; a process-wide store lets both sides use the same
// (original value selector, callsite stack) key without threading a pointer
// through every SCC.  MLsubRecovery clears it at the start of each run.
struct InstantiationProvenance {
  std::map<MergeListMember, const binarysub::TypeNode *> ByRef;
  std::map<const binarysub::TypeNode *, std::vector<MergeListMember>> ByNode;
  std::size_t Collisions = 0;
};
InstantiationProvenance &instantiationProvenance();

struct ConstraintsGenerator {
  long PointerSize = 0;
  std::string Name;
  PNIGraph PG;
  const std::set<llvm::Function *> &SCCs;
  int lvl = 0;
  SimpleType MemoryType = nullptr;
  // EVM storage is one contract-global object.  Keep the root and field map
  // shared across SCC generators so polymorphic summaries cannot clone storage
  // slots into per-callsite variables.
  SimpleType StorageType = nullptr;
  std::map<std::string, SimpleType> *StorageFields = nullptr;

  DSUMap<ExtValuePtr, SimpleType> V2N;
  EVMStoreRecords EVMStoreAccesses;
  std::map<ExtValuePtr, ast::HType *> ValueTypesLower;
  // Keep both solved bounds per value. ValueTypesLower is the pos=true result;
  // ValueTypesUpper is the pos=false result.
  std::map<ExtValuePtr, ast::HType *> ValueTypesUpper;
  ast::HType *StorageHType = nullptr;
  ast::RecordDecl *StorageDecl = nullptr;
  std::map<llvm::CallBase *, SimpleType> unhandledCalls;
  // A direct call has two related type shapes: SubtypeLHS is the old left-hand
  // side of the call subtype constraint, while FormalFunc exposes the formal
  // argument/return slots used by the later merge policy.  Keeping both lets us
  // preserve the old subtype relation exactly, but delay every call relation
  // until instruction visiting has collected all local layout evidence.
  struct DeferredCallConstraint {
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    SimpleType SubtypeLHS = nullptr;
    SimpleType ActualFunc = nullptr;
    SimpleType FormalFunc = nullptr;
  };
  std::vector<DeferredCallConstraint> DeferredCallConstraints;
  std::set<ExtValuePtr> ContraVariantValues;
  std::set<ExtValuePtr> SnapshotContraVariantValues;
  std::map<std::uint32_t, std::set<ExtValuePtr>> OriginalVariableSources;
  std::map<std::pair<llvm::CallBase *, unsigned>, SimpleType>
      AggregateCallReturnSlots;
  // PNDiff only stores opaque handles.  The real ExtValuePtr objects stay here
  // so LLVM and llvm2c details do not leak into the PNDiff module.
  std::map<ExtValuePtr, std::unique_ptr<ExtValuePtr>> PNDiffValueHandles;
  // Late merge candidates.  They are collected while visiting IR, then applied
  // after pointer/type evidence has been generated so the policy can stay
  // conservative.
  struct ReturnValueMergeCandidate {
    llvm::ReturnInst *Return = nullptr;
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    SimpleType Operand = nullptr;
    SimpleType FunctionReturn = nullptr;
  };
  std::vector<ReturnValueMergeCandidate> ReturnValueMergeCandidates;
  bool EnablePNDiffTypeVariableClosureUnification = true;
  std::ostream *TraceStream = nullptr;
  std::shared_ptr<MergePolicyEval> MergeEval;
  bool EnableStructPtrLoadStoreMerge = false;

  // Ablation switch NOTDEC_MEM_ACCESS_OFFSET_ONLY=1: a computed field address
  // is not passed to a callee.  The callee infers its parameter from its own
  // body, so the caller's field keeps only the requirements of accesses that
  // happen at the caller.  The front end, S2, the merge policy, polymorphic
  // markings, the read/write split, C-Store-Load, and the budgets are
  // unchanged.  Unset keeps the default path untouched.
  bool AddressOffsetAtAccessOnly = false;
  std::uint64_t AccessOnlyCallArgs = 0;
  void addAccessCapability(SimpleType Addr, SimpleType Cap,
                           llvm::StringRef Origin);

  // Ablation switch NOTDEC_ACCESS_ONLY_OFFSETS=1: pointer arithmetic records
  // the Mem{@o: result} relation but does not emit it.  A load/store
  // materializes the relation only when it directly uses the recorded address
  // value (see materializeDeferredPtrAdds).  An address that escapes through a
  // copy, spill, phi, or call keeps its access capabilities but loses the
  // relation to its base, which is the "offsets at accesses" discipline of
  // prior subtyping systems.  The front end, S2, the merge policy,
  // polymorphic markings, the read/write split, C-Store-Load, and the budgets
  // are unchanged.  Unset keeps the default path untouched.
  bool AccessOnlyOffsets = false;
  // Narrower arm: keep every relation except the one for a computed address
  // that is only passed to a callee.  The full arm above drops the relation
  // for every address that is not used by a local load/store; this arm keeps
  // local loop/phi/copy relations and suppresses only call-argument addresses
  // that no local access reaches.  It isolates the cross-call pattern in
  // Figure 1(a) without changing unrelated layout evidence.
  bool CallArgOffsetCut = false;
  struct DeferredPtrAdd {
    ExtValuePtr Base;
    ExtValuePtr Result;
    OffsetRange Off;
    std::string Origin;
  };
  std::map<ExtValuePtr, std::vector<DeferredPtrAdd>> DeferredPtrAdds;
  // addRemapType() says two values denote the same address (casts and all-zero
  // GEPs).  Keep the alias both ways so an access can use either side.
  std::map<ExtValuePtr, ExtValuePtr> DeferredAlias;
  // StackObject and HeapObject have no operator==, so std::variant's equality
  // is unavailable; compare the strict weak order both ways instead.
  static bool sameExtValuePtr(const ExtValuePtr &A, const ExtValuePtr &B) {
    return !(A < B) && !(B < A);
  }
  std::set<ExtValuePtr> AccessedAddresses;
  // Type nodes of the addresses a load/store used.  PNDiff can report a
  // ptr-add after the access was visited, so setAsPtrAdd also materializes
  // immediately when the result already resolves to one of these nodes.
  std::set<const binarysub::TypeNode *> AccessedTypeNodes;
  std::set<ExtValuePtr> CallArgAddresses;
  std::set<const binarysub::TypeNode *> CallArgTypeNodes;
  std::set<std::pair<ExtValuePtr, std::string>> EmittedPtrAdds;
  std::uint64_t DeferredPtrAddCount = 0;
  std::uint64_t MaterializedPtrAddCount = 0;
  std::uint64_t SuppressedPtrAddCount = 0;
  std::uint64_t AccessedDeferredCount = 0;
  std::uint64_t AccessedOtherCount = 0;
  void recordAccessAddress(ExtValuePtr Addr);
  void recordCallArgAddress(ExtValuePtr Arg);
  void materializeDeferredPtrAdds();
  ExtValuePtr resolveDeferredAlias(ExtValuePtr Addr) const;
  bool isAccessedType(SimpleType Ty) const;
  bool isCallArgType(SimpleType Ty) const;
  void emitDeferredPtrAdd(const DeferredPtrAdd &Entry);

  // Pair of struct-pointer contents stored in the same pointer slot.  The
  // policy only merges targets after both already look like struct pointers, so
  // scalar pointers and byte buffers stay separate.
  struct StructPtrSlotMergeCandidate {
    SimpleType Pointer;
    SimpleType FromTarget;
    SimpleType IntoTarget;
    unsigned AccessSize = 0;
  };

  // One-level struct field evidence on a pointer-sized variable.  We only use
  // direct record fields on the variable bounds and never recurse into field
  // types here.
  struct StructFieldSlice {
    uint64_t Offset = 0;
    uint64_t SizeBytes = 0;
    bool operator<(const StructFieldSlice &Other) const {
      return std::tie(Offset, SizeBytes) <
             std::tie(Other.Offset, Other.SizeBytes);
    }
  };

  // Follow-up merge after two owner struct pointers are merged.  If both owners
  // have a struct-pointer member at the same offset, the member nodes should be
  // considered the same recursive field entry as well.
  struct StructFieldFollowupMergeCandidate {
    SimpleType FromOwner = nullptr;
    SimpleType IntoOwner = nullptr;
    uint64_t Offset = 0;
    SimpleType FromFieldTarget = nullptr;
    SimpleType IntoFieldTarget = nullptr;
  };
  std::vector<StructFieldFollowupMergeCandidate>
      StructFieldFollowupMergeCandidates;

  struct CallArgStructPtrMergeCandidate {
    llvm::CallBase *Call = nullptr;
    llvm::Function *Target = nullptr;
    unsigned ArgIndex = 0;
    SimpleType ActualArg = nullptr;
    SimpleType FormalArg = nullptr;
  };
  std::vector<CallArgStructPtrMergeCandidate> CallArgStructPtrMergeCandidates;

  // Snapshot one whole formal-slot decision before later policies can change
  // its roots.  Entries retain every callsite/return point in the group, while
  // Roots retain the layouts and per-root actions used for the all-or-nothing
  // check.  MLsubRecovery writes these records only when a workdir is enabled.
  struct CallSlotMergeDecision {
    std::uint64_t TransactionId = 0;
    std::string Target;
    std::string Policy;
    std::string Decision;
    std::string Reason;
    std::string Formal;
    std::size_t TouchedNodes = 0;
    std::vector<std::string> Entries;
    std::vector<std::string> Roots;
    std::vector<std::string> RecursiveMerges;
  };
  std::vector<CallSlotMergeDecision> CallSlotMergeDecisions;
  std::uint64_t NextCallMergeTransactionId = 1;

  // Diagnostic modes for testing whether local subtype edges can be replaced
  // by merges before they grow large bound graphs.  The default keeps the
  // current struct-pointer rule; broader modes are opt-in experiments because
  // a merge cannot be split when later constraints reveal a conflict.
  //   StructPointer : default; merge only with struct-pointer evidence.
  //   Pointer       : every pointer-like same-function pair.
  //   AllLocal      : every same-function same-size same-level pair.
  //   None          : never merge a same-function pair on this policy path; the
  //                   directed edge stays.  This is the zero end of the
  //                   "in-function var-var merge" axis (log 160 §5.6), used to
  //                   measure what directionality inside one function is worth.
  //                   reverse_edge merges are rule-forced (both directions
  //                   already present) and are deliberately NOT affected.
  enum class LocalSubtypeMergeMode { StructPointer, Pointer, AllLocal, None };
  LocalSubtypeMergeMode LocalSubtypeMode = LocalSubtypeMergeMode::StructPointer;
  // 20261010-155 隐式子类型消融（只作用于 level-0 / SCC0 这个 generator）：
  //   Off        : 现状。
  //   MergeLocal : SCC0 内 var-var 数据流边能合并就合并（不再要求同函数或
  //                struct 证据），合并不了仍保留原来的有向边；in-SCC0 的
  //                调用槽候选同样去掉 struct 证据门槛。
  //   MergeOrCut : 同 MergeLocal，且 in-SCC0 的 deferred call edge 不再添加：
  //                调用位置要么已经被合并连上，要么毫无关系。跨 SCC0 的调用
  //                保持 baseline（实例化 + 子类型边）。
  enum class ImplicitSubtypeAblationMode { Off, MergeLocal, MergeOrCut };
  ImplicitSubtypeAblationMode ImplicitSubtypeAblation =
      ImplicitSubtypeAblationMode::Off;
  bool implicitSubtypeAblationActive() const {
    return lvl == 0 &&
           ImplicitSubtypeAblation != ImplicitSubtypeAblationMode::Off;
  }
  bool implicitSubtypeAblationCutsCallEdges() const {
    return implicitSubtypeAblationActive() &&
           ImplicitSubtypeAblation == ImplicitSubtypeAblationMode::MergeOrCut;
  }
  std::size_t AblationCutCallEdges = 0;
  std::size_t AblationRelaxedMergeEntries = 0;
  // 20261010-157 策略合并的 frame 守卫：frame 派生的节点不能与其它节点合并。
  // 只覆盖走事务的前端策略合并（call-slot 组、tryMergeVariablesForPolicy），
  // solver 侧的 reverse_edge 自动合并不在本守卫范围内。
  // NOTDEC_FRAME_NO_POLICY_MERGE=1 打开（默认关，行为不变）。
  bool FrameNoPolicyMerge = false;
  std::size_t FramePolicyMergesRefused = 0;
  mutable std::size_t FramePolicyMergeAttempts = 0;
  bool isFrameCrossMerge(const binarysub::MergeEvent &Event) const;
  // 20261013-159 solver 侧 reverse_edge 的 frame 守卫：frame 派生的节点不与
  // 其它节点自动合并（钩子返回 false = 不合并，照常记有向界；不是 error，也
  // 不需要事务回滚）。这是 log 157 规划的入队钩子版，用来把“H1 链上的 frame
  // 身份合并”这一条从求解器里摘掉，单独量它对指标的作用。
  // NOTDEC_FRAME_NO_REVERSE_MERGE=1 打开（默认关，行为不变）。
  bool FrameNoReverseMerge = false;
  std::size_t FrameReverseMergesRefused = 0;
  mutable std::size_t FrameReverseMergeChecks = 0;
  mutable std::size_t FrameReverseMergeUnknown = 0;
  bool isFrameDerivedNode(SimpleType Ty) const;
  // Diagnostic (NOTDEC_FRAME_EDGE_TRACE=1): print every frontend constraint that
  // touches a frame-derived node, with the IR instruction being visited and an
  // optional backtrace (NOTDEC_FRAME_EDGE_BACKTRACE=1).  Answers "who installs
  // the relation between the stack region and an argument/temporary".
  void traceFrameRelatedEdge(const char *Site, SimpleType LHS,
                             SimpleType RHS) const;
  bool FrameEdgeTrace = false;
  bool FrameEdgeTraceBacktrace = false;
  mutable std::size_t FrameEdgeTraces = 0;
  // Same convention as NOTDEC_MERGE_AUDIT: unset/0 = off, "eventlog" = the
  // binarysub event sink only, "both" = sink + stderr, anything else = stderr.
  bool FrameEdgeStderr = false;
  bool FrameEdgeSink = false;
  // Diagnostic (NOTDEC_FRAME_REVERSE_MERGE_DIAG=1): print each frame-involved
  // reverse-edge decision with both sides' values and a backtrace, so the
  // enqueueing dataflow can be attributed (log 159).
  bool FrameReverseMergeDiag = false;
  bool FrameReverseStderr = false;
  bool FrameReverseSink = false;
  bool FrameReverseMergeBacktrace = false;
  mutable std::size_t LocalSubtypeHookChecks = 0;
  // Two-round merge (NOTDEC_TWO_ROUND_MERGE).  Round one runs while the
  // cross-function subtype edges are being added (the visitor plus the
  // deferred call constraints): a merge is only accepted when both sides
  // already carry identical field evidence.  Refused pairs are remembered and
  // re-checked in round two, after every call edge and field access has been
  // seen, with the ordinary "no conflicting layouts" policy.
  // The value is now also a budget: 0/off disables the gate, 1/on (or unset)
  // keeps it unlimited, and N >= 2 enables it with at most N deferred pairs in
  // this generator.  Once the budget is reached the generator takes the
  // single-round policy for the rest of the run.  The cost of the gate is the
  // deferred set (see logs/20261027-01), not the binary size, so this is the
  // dynamic threshold.
  bool TwoRoundMerge = false;
  bool TwoRoundMergeDiag = false;
  std::size_t TwoRoundDeferredBudget = 0;
  mutable bool TwoRoundBudgetExhausted = false;
  mutable std::size_t TwoRoundBudgetExhaustedAt = 0;
  // True only while round two re-checks the deferred pairs; the round-one
  // gate is active everywhere else.
  bool RoundTwoRecheck = false;
  mutable std::vector<std::pair<SimpleType, SimpleType>> DeferredRoundOneMerges;
  mutable std::size_t RoundOneMergeRefused = 0;
  std::size_t RoundTwoMergeConsidered = 0;
  std::size_t RoundTwoMergeAccepted = 0;
  mutable std::size_t LocalSubtypeBasicCandidates = 0;
  mutable std::size_t LocalSubtypeSameFunctionCandidates = 0;
  mutable std::size_t LocalSubtypePointerCandidates = 0;
  mutable std::size_t LocalSubtypeAccepted = 0;
  // Same-function pairs refused only because the mode is None (log 160 §5.6).
  mutable std::size_t LocalSubtypeRefusedNoLocalMode = 0;
  std::size_t LocalSubtypeReplaceBoundMergeEvents = 0;
  std::size_t LocalSubtypeAuxiliaryMergeEvents = 0;
  // Experimental ordering: merge complete actual/formal slot groups before
  // adding their call subtype edges. This can eliminate temporary edges, but
  // the precheck only sees layout evidence available before those edges exist.
  bool EnableEarlyCallInterfaceMerge = false;
  std::size_t EarlyCallInterfaceMerged = 0;
  // addSubtype historically treats a rejected constraint as local evidence it
  // cannot add and continues. Count those failures so early-merge experiments
  // cannot look successful merely because a later conflicting edge was lost.
  std::map<std::string, std::size_t> SubtypeConstraintFailures;
  bool ConstraintDiagEnabled = false;
  binarysub::ConstraintSolverStats CurrentConstraintStats;
  // Local-retry mode diagnostics: how many addSubtype calls hit the
  // integer/structured coexistence conflict, how many were rolled back and
  // redone without the store->load coupling, and how many were kept because the
  // call merged variables (that fires hooks outside the transaction).
  std::size_t RuleLocalConflicts = 0;
  std::size_t RuleLocalRetries = 0;
  std::size_t RuleLocalSkippedMerged = 0;
  // Local-retry mode diagnostics (merge boundary): merges that
  // let an integer and a structured view coexist, and those redone without the
  // store->load coupling.
  std::size_t MergeLocalConflicts = 0;
  std::size_t MergeLocalRetries = 0;

  void addMergeNode(SimpleType From, SimpleType To);

  // Automatic mode journal: records heuristic merges so they can be exported
  // as a merge list and replayed before constraints.  Reverse-edge merges are
  // deliberately excluded.  A transaction stack keeps speculative call-slot
  // plans out of the exported list when they roll back.
  struct MergeJournalEntry {
    SimpleType From;
    SimpleType Into;
    // One member per side, chosen by the smallest stable key among the class
    // values at merge time.  A member is a value selector plus an optional
    // callsite stack; the stack is non-empty only for a summary copy.  The list
    // is an equivalence relation, so a single member per side is enough;
    // exporting every class member would freeze members that only joined
    // through a reverse-edge and change the replay.
    std::optional<MergeListMember> FromAnchor;
    std::optional<MergeListMember> IntoAnchor;
    binarysub::MergeOrigin Origin = binarysub::MergeOrigin::HostMergeCall;
  };
  bool MergeJournalEnabled = false;
  std::size_t MergeJournalSyntheticSkipped = 0;
  // Diagnostic counters indexed by binarysub::MergeOrigin.  Unlike the
  // journal, these count recursive and reverse-edge merges too, which is what
  // an attribution of the list/auto difference needs.
  std::map<int, std::size_t> MergeOriginCounts;
  std::vector<MergeJournalEntry> CommittedMergeEvents;
  std::vector<std::vector<MergeJournalEntry>> MergeJournalTransactions;
  void enableMergeJournal() { MergeJournalEnabled = true; }
  void beginMergeJournalTransaction();
  void commitMergeJournalTransaction();
  void rollbackMergeJournalTransaction();
  void recordMergeJournalEvent(const binarysub::MergeEvent &Event);
  // Build the final classes touched by a committed heuristic merge.  Values
  // are taken from the graph's current V2N so members that joined through a
  // reverse-edge are included with the class the heuristic actually saw.
  MergeList buildMergeList() const;

  // Reverse index from a type node to the values that created it.  Runtime-only;
  // pointer keys are fine here because the graph is single-process.  Merged-away
  // nodes stay in the map and are resolved when queried, so the index does not
  // need a transaction log.
  std::unordered_map<const binarysub::TypeNode *, std::vector<ExtValuePtr>>
      NodeValues;
  // Summary copies have no ExtValuePtr of their own.  The process-wide
  // provenance store records the (original value selector, callsite stack)
  // pair attached by the instantiation observer, so a copy is a first-class
  // merge target instead of an opaque structural path.  It is cleared at the
  // start of every MLsub run; see instantiationProvenance().
  void registerNodeValue(const SimpleType &Node, const ExtValuePtr &Value);
  std::vector<MergeListMember> getValueMembers(const SimpleType &Node) const;
  void registerInstantiatedValue(
      const std::vector<MergeListMember> &SourceRefs,
      const SimpleType &Target, llvm::StringRef Callsite);
  std::optional<MergeListMember> findMergeAnchor(const SimpleType &Root,
                                                 const SimpleType &Other) const;
  SimpleType findInstantiatedNode(const MergeListMember &Value) const;

  // List mode: heuristic merge policies are off, reverse-edge stays on.  Value
  // variables are merged before the visitor and function-type constraints;
  // summary copies are merged as soon as the instantiation observer creates
  // them.  This is the only supported merge timing.
  bool ListMode = false;
  std::vector<ResolvedMergeGroup> MergeGroups;
  struct ListMergeGroupState {
    SimpleType Representative = nullptr;
    std::size_t ResolvedMembers = 0;
  };
  std::vector<ListMergeGroupState> MergeGroupStates;
  std::map<MergeListMember, std::vector<std::size_t>>
      PendingInstantiatedMerges;
  std::set<MergeListMember> AllInstantiatedKeys;
  std::set<MergeListMember> ResolvedInstantiatedKeys;
  // Count of merges performed when a summary copy was created.  Reported by
  // the driver so an empty/wrong instantiated-member list is visible.
  std::size_t InstantiatedMergePairs = 0;
  void validateInstantiatedMerges() const;
  void setListMode(bool Value = true) { ListMode = Value; }
  void setMergeGroups(std::vector<ResolvedMergeGroup> Groups);
  void mergeListPair(SimpleType From, SimpleType To);
  void applyPreMergeGroups();
  void applyPendingInstantiatedMerge(const MergeListMember &Ref,
                                     const SimpleType &Target);

  // Node-only materialization: creating a merge target must not add the
  // ConstantAddr record bounds early.  The visitor adds them later through the
  // representative.
  bool MaterializingMergeTargets = false;

  // Function-type constraints are deferred so pre-merge can run first.
  bool DeferFunctionTypeSeeds = false;
  std::vector<std::pair<SimpleType, SimpleType>> FunctionSeedConstraints;
  void addFunctionNodeConstraints();

  void configurePNDiffCallbacks();
  bool configureConstraintContext(binarysub::ConstraintContext &Context);
  // A successful merge discovers field follow-ups for the merged owner and
  // appends them to FollowupSink.  It is a parameter rather than the member
  // vector because a caller that is iterating that member must not have it
  // reallocated underneath the loop (that was a heap-use-after-free: the
  // field-followup apply pass merged while range-for'ing the same vector).
  bool tryMergeVariablesForPolicy(
      llvm::StringRef Policy, SimpleType From, SimpleType Into,
      const std::string &TraceDetail,
      std::vector<StructFieldFollowupMergeCandidate> &FollowupSink);
  std::size_t applyCallInterfaceMergePolicy();
  std::size_t applyReturnValueMergePolicy();
  const ExtValuePtr *getVariableExternalValue(SimpleType Ty) const;
  void attachExternalValueHandle(SimpleType Ty, const ExtValuePtr &Val);
  llvm::Function *getExtValueFunction(const ExtValuePtr &Val) const;
  llvm::Function *getVariableOwningFunction(SimpleType Ty) const;
  binarysub::expected<bool, binarysub::Error>
  shouldMergeSameFunctionStructPtrSubtype(SimpleType LHS, SimpleType RHS) const;
  // Round-one gate for NOTDEC_TWO_ROUND_MERGE: true when merging is currently
  // allowed (switch off, or we are in round two, or both sides already carry
  // identical field slices).  Refused pairs are queued for round two.
  // Force applies the gate to one pair even when the global two-round mode is
  // off; that is the "strict" action of NOTDEC_MERGE_SCOPE_* below.
  bool roundOneMergeAllowed(SimpleType LHS, SimpleType RHS,
                            bool Force = false) const;
  void deferRoundOneMergePair(SimpleType LHS, SimpleType RHS) const;
  // Round two: re-check the pairs round one refused, with full evidence.
  void recheckDeferredRoundOneMerges();
  // ---- Per-function merge-policy scope (20261021-187) --------------------
  // Function-axis switch from log 176 §5.1 / log 186 §7: exclude one merge
  // policy from the functions whose parameters a bad merge corrupts, instead
  // of disabling the policy for the whole image.
  //   NOTDEC_MERGE_SCOPE_FUNCS=<glob,glob>   active only when non-empty
  //   NOTDEC_MERGE_SCOPE_POLICIES=<list>     default local-subtype
  //   NOTDEC_MERGE_SCOPE_MODE=skip|strict    default skip
  // Function names are llvm::Function names (microsub2 sees IDA's sub_XXXX
  // for stripped binaries), matched with * and ?; a leading underscore is
  // ignored on both sides.  "skip" refuses the selected policy's merges in a
  // matching function.  "strict" applies the round-one evidence gate there
  // even when NOTDEC_TWO_ROUND_MERGE=0 (only local-subtype/reverse-edge).
  enum class MergeScopePolicy {
    LocalSubtype,  // same-fn-struct-ptr: shouldMergeSameFunctionStructPtrSubtype
    ReverseEdge,   // reverse-edge-rule: shouldMergeReverseEdgeVariables
    CallSlot,      // call-slot: transactional call-argument/return-slot merges
    FieldFollowup, // field-followup: struct-field follow-up merges
    LoadStore      // load-store-slot: load/store struct-pointer slots (microsub2 off)
  };
  bool mergeScopeMatchesFunction(const llvm::Function *Function,
                                 MergeScopePolicy Policy) const;
  // Resolve the node, take its owning function, and match that.
  bool mergeScopeMatchesNode(SimpleType Ty, MergeScopePolicy Policy) const;
  // Call-slot only: does NOTDEC_MERGE_SCOPE_SLOTS accept this slot label
  // ("argN"/"ret")?  Always true when the switch is unset.
  bool mergeScopeSlotMatches(llvm::StringRef Slot) const;
  // 20261021-195 experiment aid: NOTDEC_MERGE_VETO_VALUES veto.
  bool mergeVetoValueMatch(SimpleType Ty) const;
  mutable std::size_t MergeVetoValueRefused = 0;
  bool mergeScopeSkipFor(MergeScopePolicy Policy) const;
  bool mergeScopeStrictFor(MergeScopePolicy Policy) const;
  bool mergeScopeActive() const;
  mutable std::size_t MergeScopeSkips = 0;
  mutable std::size_t MergeScopeStrictGates = 0;
  mutable std::size_t MergeScopeStrictRefused = 0;
  // ---- Stack-region marking (default on) ---------------------------------
  // A value is frame derived when it addresses the shared "%frame" alloca of a
  // function, directly or through GEP/cast chains; such a value denotes a
  // location inside that function stack region.  The mark vetoes type-node
  // merges that would unify a stack region with something unrelated:
  //   NOTDEC_FRAME_NO_NONFRAME_MERGE        stack region vs non-stack region
  //   NOTDEC_FRAME_NO_CROSS_FUNCTION_MERGE  stack region of F vs stack region of G
  // Both are on by default (they remove the "object grows into a whole stack
  // frame" false members; see microsub2/logs 38/39/68).  Set either switch to
  // 0 to restore the pre-guard behaviour for an A/B run.
  const llvm::AllocaInst *frameOwnerOfValue(const llvm::Value *V) const;
  // What kind of object a value's address provably is, following the same
  // transparent chains as frameOwnerOfValue.  Object = a stack slot that is not
  // the frame, a global, or a parameter: an address we can attribute.  Unknown
  // = a loaded/returned/computed address, which may point anywhere (including
  // inside this very frame), so it must not be read as "provably not the frame".
  enum class AddressOrigin { Unknown, Frame, Object };
  AddressOrigin addressOriginOfValue(const llvm::Value *V) const;
  // nullopt: no value bookkeeping for this node, or (with
  // FrameVetoKnownObjectOnly) some value whose address is of unknown origin;
  // empty: known to be a non-frame object; non-empty: the stack regions the
  // node addresses.
  std::optional<std::set<const llvm::AllocaInst *>>
  frameOwnersOfNode(SimpleType Ty) const;
  bool frameMergeVeto(SimpleType LHS, SimpleType RHS,
                      const char **Why = nullptr) const;
  // Same decision as frameMergeVeto, with the two owner sets already computed
  // by the caller.  The call-slot precheck compares every pair of an item's
  // roots, and frameOwnersOfNode walks every value of a node (a giant union can
  // hold thousands), so recomputing both sides inside the pair loop costs
  // O(roots^2 * values) instead of O(roots * values).
  bool frameMergeVetoWithOwners(
      const std::optional<std::set<const llvm::AllocaInst *>> &Left,
      const std::optional<std::set<const llvm::AllocaInst *>> &Right,
      const char **Why = nullptr, SimpleType LHS = nullptr,
      SimpleType RHS = nullptr) const;
  // Diagnostic helper for frameMergeVeto (event stream, site "frame-veto").
  void dumpFrameVetoSide(const char *Tag, SimpleType Ty) const;
  bool FrameNoNonFrameMerge = true;
  bool FrameNoCrossFunctionMerge = true;
  bool FrameMarkIncludesLvars = false;
  // Only treat a node as "provably not a stack region" when every value behind
  // it is an attributable object (stack slot / global / parameter).  A loaded
  // or computed pointer is an unknown address, not evidence of a different
  // object, and must not block the merge.
  bool FrameVetoKnownObjectOnly = false;
  mutable std::map<const llvm::Value *, const llvm::AllocaInst *>
      FrameOwnerCache;
  mutable std::size_t FrameVetoNonFrame = 0;
  mutable std::size_t FrameVetoCrossFunction = 0;
  // Diagnostic: merges where one side is a stack region and the other side has
  // no value bookkeeping, so the veto above cannot decide (silent today).
  mutable std::size_t FrameVetoUnknownSide = 0;
  binarysub::expected<void, binarysub::Error> queueLocalSubtypeMerges(
      SimpleType Var, const binarysub::EnqueueMergeFn &EnqueueMerge) const;
  binarysub::expected<void, binarysub::Error> onVariableNonVarBoundAdded(
      SimpleType Var, SimpleType Bound, binarysub::BoundPolarity Polarity,
      const binarysub::EnqueueMergeFn &EnqueueMerge) const;
  binarysub::expected<void, binarysub::Error>
  onVariableNestedBoundRewritten(
      SimpleType User, SimpleType OldBound, SimpleType NewBound,
      const binarysub::EnqueueMergeFn &EnqueueMerge) const;
  void recordCallArgStructPtrMergeCandidate(llvm::CallBase &Call,
                                            llvm::Function &Target,
                                            unsigned ArgIndex,
                                            SimpleType ActualArg,
                                            SimpleType FormalArg);
  void recordCallArgStructPtrMergeCandidates(llvm::CallBase &Call,
                                             llvm::Function &Target,
                                             SimpleType ActualFunc,
                                             SimpleType FormalFunc);
  void recordCallReturnStructPtrMergeCandidate(llvm::CallBase &Call,
                                               llvm::Function &Target,
                                               SimpleType ActualRet,
                                               SimpleType FormalRet);
  void recordCallReturnStructPtrMergeCandidates(llvm::CallBase &Call,
                                                llvm::Function &Target,
                                                SimpleType ActualFunc,
                                                SimpleType FormalFunc);
  void deferCallConstraint(llvm::CallBase &Call, llvm::Function &Target,
                           SimpleType SubtypeLHS, SimpleType ActualFunc,
                           SimpleType FormalFunc);
  void applyDeferredCallConstraints();
  std::optional<std::vector<StructFieldSlice>>
  collectOneLevelStructFieldSlices(SimpleType Ty) const;
  // Field record entries only prove an address.  The slice width must come from
  // real direct load/store evidence on that field address.
  std::optional<uint64_t>
  collectMaxDirectFieldAccessSizeBytes(SimpleType FieldAddrTy) const;
  // Only direct loads/stores on the field address prove the field content.
  // Record fields by themselves only prove that an address exists.
  std::vector<SimpleType>
  collectDirectStructPointerAccessTargets(SimpleType FieldAddrTy) const;
  // After an owner merge, multiple targets at one offset are the recursive field
  // entries we may need to merge next.
  std::map<uint64_t, std::vector<SimpleType>>
  collectOneLevelStructPtrFieldTargetGroups(SimpleType Ty) const;
  std::vector<StructFieldFollowupMergeCandidate>
  collectStructPtrFieldFollowupMergeCandidatesForMergedOwner(
      SimpleType Owner) const;
  std::size_t applyStructPtrFieldFollowupMergePolicy();
  bool hasNonConflictingStructFieldSlices(SimpleType LHS, SimpleType RHS,
                                          bool RequireEvidence) const;
  // OverlapMode: -1 = use NOTDEC_LAYOUT_OVERLAP_MODE; 0 = strict (any
  // overlapping non-identical slice vetoes); 1 = allow nested (containment)
  // overlaps; 2 = allow every overlap.
  std::optional<std::string>
  explainStructFieldSliceCompatibilityFailure(SimpleType LHS, SimpleType RHS,
                                              bool RequireEvidence,
                                              int OverlapMode = -1) const;
  bool hasStructPointerEvidenceInBound(SimpleType Bound) const;
  bool hasPointerLikeEvidenceBeforeNonVarBound(
      SimpleType Ty, binarysub::BoundPolarity Polarity) const;
  bool hasStructPointerEvidenceBeforeNonVarBound(
      SimpleType Ty, binarysub::BoundPolarity Polarity) const;
  bool hasStructPointerEvidence(SimpleType Ty) const;
  bool hasPointerLikeEvidence(SimpleType Ty) const;
  // hasStructPointerEvidence 的版本化 memo。evidence 只依赖变量的
  // ptrLoad/ptrStore 这类非变量 bound；merge 只把这些 bound 从 From
  // 转移到 Into，其他变量的 evidence 不变，所以只需在 merge 成功时
  // 失效 (From, Into)，新增/重写非变量 bound 时失效对应变量即可。
  // slot-merge 循环里旧实现每合并一对就全清所有 false 缓存，巨型 SCC
  // 下剩余候选全部重算 bound 证据，redis 32 万候选的轮次数分钟无进展。
  mutable std::map<const binarysub::TypeNode *, bool> StructEvidenceMemo;
  std::size_t applyCallArgStructPtrMergePolicy();
  std::vector<StructPtrSlotMergeCandidate>
  collectStructPtrSameAccessKindMergeCandidates(bool CollectLoads) const;
  std::vector<StructPtrSlotMergeCandidate>
  collectStructPtrSameLoadMergeCandidates() const;
  std::vector<StructPtrSlotMergeCandidate>
  collectStructPtrSameStoreMergeCandidates() const;
  std::vector<StructPtrSlotMergeCandidate>
  collectStructPtrLoadStoreMergeCandidates() const;
  std::size_t applyStructPtrSlotMergeCandidates(llvm::StringRef Policy);
  std::size_t applyStructPtrLoadStoreMergePolicy();

  void instantiateSummary(llvm::CallBase *Inst, llvm::Function *Target,
                          const ConstraintsGenerator &Summary);

  // Bodies of these functions are excluded from constraint generation.  The
  // summary override still supplies their interface, so callers keep a useful
  // signature without paying for the body's internal constraints.
  std::set<llvm::Function *> OpaqueBodies;

  ConstraintsGenerator(std::string Name, unsigned int pointer_size,
                       const std::set<llvm::Function *> &SCCs,
                       SimpleType MemoryType, SimpleType StorageType = nullptr,
                       std::map<std::string, SimpleType> *StorageFields =
                           nullptr,
                       int lvl = 0,
                       std::ostream *TraceStream = nullptr,
                       std::shared_ptr<MergePolicyEval> MergeEval = nullptr,
                       bool EnableStructPtrLoadStoreMerge = false,
                       std::set<llvm::Function *> OpaqueBodies = {})
      : PointerSize(pointer_size), Name(Name), PG(Name, pointer_size),
        SCCs(SCCs), lvl(lvl), MemoryType(MemoryType),
        StorageType(StorageType), StorageFields(StorageFields),
        TraceStream(TraceStream), MergeEval(std::move(MergeEval)),
        EnableStructPtrLoadStoreMerge(EnableStructPtrLoadStoreMerge),
        OpaqueBodies(std::move(OpaqueBodies)) {
    PG.TraceStream = TraceStream;
    configurePNDiffCallbacks();
    AddressOffsetAtAccessOnly =
        binarysub::env_flag("NOTDEC_MEM_ACCESS_OFFSET_ONLY");
    AccessOnlyOffsets = binarysub::env_flag("NOTDEC_ACCESS_ONLY_OFFSETS");
    CallArgOffsetCut = binarysub::env_flag("NOTDEC_CALL_ARG_OFFSET_CUT");
    if (auto *Mode = std::getenv("NOTDEC_LOCAL_SUBTYPE_MERGE_MODE")) {
      if (std::strcmp(Mode, "pointer") == 0) {
        LocalSubtypeMode = LocalSubtypeMergeMode::Pointer;
      } else if (std::strcmp(Mode, "all-local") == 0) {
        LocalSubtypeMode = LocalSubtypeMergeMode::AllLocal;
      } else if (std::strcmp(Mode, "none") == 0) {
        LocalSubtypeMode = LocalSubtypeMergeMode::None;
      } else if (std::strcmp(Mode, "struct-pointer") != 0) {
        llvm::errs() << "Warning: unknown NOTDEC_LOCAL_SUBTYPE_MERGE_MODE='"
                     << Mode << "', using struct-pointer.\n";
      }
    }
    EnableEarlyCallInterfaceMerge =
        binarysub::env_flag("NOTDEC_EARLY_CALL_INTERFACE_MERGE");
    // 20261010-155 隐式子类型消融（只对 level-0 / SCC0 生效，见 log 155）。
    if (auto *Mode = std::getenv("NOTDEC_IMPLICIT_SUBTYPE_ABLATION")) {
      if (std::strcmp(Mode, "merge-local") == 0) {
        ImplicitSubtypeAblation = ImplicitSubtypeAblationMode::MergeLocal;
      } else if (std::strcmp(Mode, "merge-or-cut") == 0) {
        ImplicitSubtypeAblation = ImplicitSubtypeAblationMode::MergeOrCut;
      } else if (std::strcmp(Mode, "off") != 0 && Mode[0] != '\0') {
        llvm::errs() << "Warning: unknown NOTDEC_IMPLICIT_SUBTYPE_ABLATION='"
                     << Mode << "', using off.\n";
      }
    }
    // 20261010-157：策略合并的 frame 守卫（默认关，行为不变）。
    FrameNoPolicyMerge =
        binarysub::env_flag("NOTDEC_FRAME_NO_POLICY_MERGE");
    // 20261013-159：solver 侧 reverse_edge 的 frame 守卫（默认关）。
    FrameNoReverseMerge =
        binarysub::env_flag("NOTDEC_FRAME_NO_REVERSE_MERGE");
    auto ParseDiagSink = [](const char *Name, bool &Enabled, bool &ToStderr,
                            bool &ToSink) {
      const char *Value = std::getenv(Name);
      if (Value == nullptr) {
        return;
      }
      const std::string Mode(Value);
      if (Mode.empty() || Mode == "0" || Mode == "off") {
        return;
      }
      Enabled = true;
      ToSink = Mode == "eventlog" || Mode == "both";
      ToStderr = Mode != "eventlog";
    };
    ParseDiagSink("NOTDEC_FRAME_REVERSE_MERGE_DIAG", FrameReverseMergeDiag,
                  FrameReverseStderr, FrameReverseSink);
    FrameReverseMergeBacktrace =
        binarysub::env_flag("NOTDEC_FRAME_REVERSE_MERGE_BACKTRACE");
    ParseDiagSink("NOTDEC_FRAME_EDGE_TRACE", FrameEdgeTrace, FrameEdgeStderr,
                  FrameEdgeSink);
    FrameEdgeTraceBacktrace =
        binarysub::env_flag("NOTDEC_FRAME_EDGE_BACKTRACE");
    // Default on: round one only merges nodes whose field evidence already
    // agrees, round two re-checks the rest once every call edge and field
    // access has been seen.  "=0" restores the single-round behaviour.
    // A numeric value >= 2 enables the gate with a deferred-pair budget; the
    // budget is the dynamic switch that keeps pathological IRs from deferring
    // tens of thousands of pairs (logs/20261027-01).
    if (const char *TwoRound = std::getenv("NOTDEC_TWO_ROUND_MERGE")) {
      std::string Mode(TwoRound);
      std::string Lower(Mode);
      for (char &C : Lower) {
        C = static_cast<char>(std::tolower(static_cast<unsigned char>(C)));
      }
      if (Lower == "0" || Lower == "off" || Lower == "false" ||
          Lower == "no") {
        TwoRoundMerge = false;
      } else {
        TwoRoundMerge = true;
        char *End = nullptr;
        const unsigned long Parsed = std::strtoul(TwoRound, &End, 10);
        if (std::isdigit(static_cast<unsigned char>(TwoRound[0])) &&
            End != TwoRound && *End == '\0' && Parsed >= 2) {
          TwoRoundDeferredBudget = static_cast<std::size_t>(Parsed);
          llvm::errs() << "Info: two-round merge deferred-pair budget="
                       << TwoRoundDeferredBudget << "\n";
        }
      }
    } else {
      TwoRoundMerge = true;
    }
    TwoRoundMergeDiag = binarysub::env_flag("NOTDEC_TWO_ROUND_DIAG");
    // Default on.  See frameOwnerOfValue: a stack region must not be unified
    // with an unrelated region.  "=0" restores the pre-guard behaviour.
    FrameNoNonFrameMerge =
        binarysub::env_flag("NOTDEC_FRAME_NO_NONFRAME_MERGE", true);
    FrameNoCrossFunctionMerge =
        binarysub::env_flag("NOTDEC_FRAME_NO_CROSS_FUNCTION_MERGE", true);
    FrameMarkIncludesLvars =
        binarysub::env_flag("NOTDEC_FRAME_MARK_INCLUDES_LVARS");
    // Relaxation of the veto condition: only an attributable non-frame object
    // counts as "provably not a stack region"; unknown addresses do not.
    FrameVetoKnownObjectOnly =
        binarysub::env_flag("NOTDEC_FRAME_VETO_KNOWN_OBJECT_ONLY");
    ConstraintDiagEnabled = diagEnabled("timing");
  }

  BottomUpTiming run();
  // Optional diagnostic observer: receives the call site's actual function
  // type (actual arguments and result) just before the call constraint is
  // deferred.  Used by the polymorphic-candidate report; null in production.
  std::function<void(llvm::Function &, const SimpleType &)> OnCallActuals;
  // Create the function, argument and return nodes of this SCC without
  // generating its body constraints.  bottomUpPhase() calls this for every
  // generator first, so a caller can add a call constraint to an unmarked
  // callee that lives in an ancestor region and is solved later.
  void createFunctionNodes();
  bool FunctionNodesCreated = false;
  BottomUpPhaseTiming FunctionNodeTiming;
  GenTypesTiming genTypes(ast::HTypeContext &HCtx, unsigned PointerSizeBytes,
                          bool SolveGlobals,
                          ExtValueLabelCache *DebugLabelCache);
  void releaseBinarysubState();

  SimpleType convertSimpleType(ExtValuePtr Val);
  SimpleType convertSimpleTypeVal(Value *Val, llvm::User *User, long OpInd);
  SimpleType makeAggregateReturnRecord(
      llvm::Type *Ty,
      const std::function<SimpleType(unsigned, llvm::Type *)> &MakeField);
  SimpleType makeFunctionAggregateReturnRecord(llvm::Function &Func);
  SimpleType makeCallAggregateReturnRecord(llvm::CallBase &Call);
  SimpleType getOrCreateCallAggregateReturnSlot(llvm::CallBase &Call,
                                                unsigned Index);
  void addAggregateReturnConstraints(llvm::Value *Agg, llvm::ReturnInst &Ret);
  void maybeUnifyPNDiffTypeVariablePair(const SimpleType &Lhs,
                                        const SimpleType &Rhs);
  void unifyPNDiffValueGroups(llvm::ArrayRef<ExtValuePtr> LeftValues,
                              llvm::ArrayRef<ExtValuePtr> RightValues,
                              const SimpleType &Lhs, const SimpleType &Rhs);
  void emitMappingTrace(llvm::StringRef Event, ExtValuePtr Val,
                        const SimpleType &Ty);
  void emitRemapTrace(llvm::StringRef Event, ExtValuePtr Val,
                      ExtValuePtr Target, const SimpleType &Ty);
  void emitMergeTrace(llvm::StringRef Event, SimpleType From, SimpleType To,
                      llvm::ArrayRef<ExtValuePtr> MovedValues);
  void emitTypeRecoveryTrace(const std::string &Message);
  PNIValue getPNIValue(const ExtValuePtr &Val);
  const ExtValuePtr &getPNIExtValue(PNIValue Val) const;
  PNTy getPNILatticeType(const ExtValuePtr &Val) const;
  PNINode *getPNINodeOrNull(ExtValuePtr Val);
  PNINode &getPNINode(ExtValuePtr Val);
  PNINode &getOrInsertPNINode(ExtValuePtr Val);
  void remapPNINode(ExtValuePtr Val, ExtValuePtr Target);
  void unifyPNIValues(ExtValuePtr V1, ExtValuePtr V2);

  public:
  // Create Node of both variance
  SimpleType createNode(ExtValuePtr Val);

  // 约束生成中间点（函数内部约束已生成、跨函数调用边未连接）按函数统计
  // 约束图规模：节点数、边数、自引用节点数。用于评估"哪些函数把约束图
  // 撑大"，预警类型推理爆炸。由 NOTDEC_DIAG=stats 开启。
  void emitFunctionConstraintStats() const;

  SimpleType getNodeOrNull(ExtValuePtr Val) {
    if (V2N.count(Val)) {
      return V2N.at(Val);
    }
    return nullptr;
  }

  SimpleType getOrInsertNode(ExtValuePtr Val) {
    auto Node = getNodeOrNull(Val);
    if (Node != nullptr) {
      return Node;
    }
    auto N = createNode(Val);
    return N;
  }

  // Class of the IR operation that introduced a bound origin.  Filters match on
  // this class, so extending the matcher set does not touch the layout side.
  enum class BoundOriginKind : std::uint8_t {
    Access = 0,
    Gep = 1,
    PtrAdd = 2,
    ConstAddr = 3,
    // Recognized bulk memory operation: memcpy family, or an inlined copy loop
    // whose pointer-add run covers a contiguous span.
    BulkCopy = 4,
    OpaqueHelper = 5,
  };
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // Origin id space shared by every SCC generator of this recovery (see
  // BoundOriginTable).  Lazy so a generator built outside an MLsubRecovery
  // still has a usable table.
  std::shared_ptr<BoundOriginTable> BoundOrigins;
  BoundOriginTable &boundOriginTable() {
    if (!BoundOrigins) {
      BoundOrigins = std::make_shared<BoundOriginTable>();
    }
    return *BoundOrigins;
  }
  // Origin ids attached to the bounds this generator's current addSubtype()
  // carries.  Descriptions/kinds are indexed by the shared id space.
  std::shared_ptr<const binarysub::SmallIdSet> CurrentBoundOrigins;
#endif

  // Attribute every constraint added inside this scope to Description.  The id
  // travels to binarysub through ConstraintContext::boundOrigins.
  class BoundOriginScope {
  public:
    BoundOriginScope(ConstraintsGenerator &CG, llvm::StringRef Description,
                     BoundOriginKind Kind = BoundOriginKind::Access)
        : CG(CG) {
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
      Previous = std::move(CG.CurrentBoundOrigins);
      if (!Description.empty()) {
        auto &Table = CG.boundOriginTable();
        auto Id = static_cast<std::uint32_t>(Table.Descriptions.size());
        Table.Descriptions.push_back(Description.str());
        Table.Kinds.push_back(static_cast<std::uint8_t>(Kind));
        CurrentId = Id;
        CG.CurrentBoundOrigins =
            std::make_shared<const binarysub::SmallIdSet>(
                binarysub::SmallIdSet{Id});
      }
#else
      (void)CG;
      (void)Description;
      (void)Kind;
#endif
    }
    ~BoundOriginScope() {
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
      CG.CurrentBoundOrigins = std::move(Previous);
#endif
    }
    BoundOriginScope(const BoundOriginScope &) = delete;
    BoundOriginScope &operator=(const BoundOriginScope &) = delete;

    // Origin id allocated by this scope (kNoOriginId when nothing was
    // attributed); the caller records extra evidence for it.
    std::uint32_t originId() const {
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
      return CurrentId;
#else
      return kNoOriginId;
#endif
    }
    static constexpr std::uint32_t kNoOriginId = 0xFFFFFFFFu;

  private:
    ConstraintsGenerator &CG;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    std::shared_ptr<const binarysub::SmallIdSet> Previous;
    std::uint32_t CurrentId = kNoOriginId;
#endif
  };

  // Partially-monomorphic positions create one extruded "shared" node per
  // (callee, position).  That node replaces the callee's formal in the call
  // slot, so it must count as a node of the CALLER: the struct-pointer merge
  // policy only pairs variables owned by one llvm::Function
  // (shouldMergeSameFunctionStructPtrSubtype), and the caller's other copies of
  // the same C object are what carry the members no other call path of the
  // callee touches.  Wrapper because the value->variable handle itself stays a
  // private detail of the generator.
  void attachSharedNodeOwner(SimpleType Ty, const ExtValuePtr &Val);

  // Collect the extruded (shared) node together with the other level-0 views of
  // the same C object inside its caller, so that the same-function
  // struct-pointer merge policy can unify them BEFORE the summary is extruded
  // and instantiated again.  The policy is edge-driven (it is consulted from
  // queueLocalSubtypeMerges for constraint neighbours only) and the extruded
  // node has no edge to the caller's other copies of the object, so without an
  // explicit collection the union of the object's members never reaches it.
  void collectSharedNodeSiblings(SimpleType Shared, llvm::Value *Actual);


  // True while an IR instruction is being visited: constraints added in that
  // window correspond to IR operations.  Everything added outside it comes from
  // a merge policy or from type-graph bookkeeping and is traced instead.
  bool InsideIRVisit = false;
  // The instruction currently being visited (set by MLsubVisitor::visit), so a
  // diagnostic can attribute an edge to the IR operation that produced it.
  llvm::Instruction *CurrentVisitedInstruction = nullptr;

  void addSubtype(SimpleType lhs, SimpleType rhs) {
    assert(lhs != nullptr);
    assert(rhs != nullptr);
    const bool IRDerived = InsideIRVisit;
    // Provenance logging (diagnostic): every relation the frontend asks the
    // solver to install, together with the IR instruction being visited (if
    // any), so a derived relation's ancestry can be rooted at a frontend site.
    // Routed through the shared event sink (binarysub/EventLog.h), which writes
    // the 8-column NOTDEC_EVENT_LOG stream; the site name stays "frontend".
    if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                     "frontend")) {
      std::string Extra = "ir_derived=" + std::to_string(IRDerived ? 1 : 0);
      if (CurrentVisitedInstruction != nullptr) {
        std::string IS;
        llvm::raw_string_ostream OS(IS);
        CurrentVisitedInstruction->print(OS);
        OS.flush();
        Extra += " inst=" + IS;
      }
      binarysub::event_log(binarysub::EventSource::Frontend, "frontend", lhs,
                           rhs, Extra);
    }
    // Diagnostic: NOTDEC_WATCH ids + site=addsubtype prints every edge that
    // touches a watched variable together with the IR instruction being
    // visited and a short backtrace.
    if (binarysub::event_watch_enabled("addsubtype") &&
        (binarysub::event_watch_matches(lhs) ||
         binarysub::event_watch_matches(rhs))) {
      auto Describe = [](SimpleType T) {
        std::string S = binarysub::debug_string(T);
        if (S.size() > 90) {
          S.resize(90);
        }
        return S;
      };
      llvm::errs() << "[addsubtype-watch] lhs=" << Describe(lhs)
                   << " rhs=" << Describe(rhs)
                   << " ir_derived=" << (IRDerived ? 1 : 0) << " inst=";
      if (CurrentVisitedInstruction != nullptr) {
        CurrentVisitedInstruction->print(llvm::errs());
      } else {
        llvm::errs() << "<none>";
      }
      llvm::errs() << "\n";
      void *Frames[32];
      const int Count = backtrace(Frames, 32);
      backtrace_symbols_fd(Frames, Count, 2);
    }
    if (FrameEdgeTrace) {
      traceFrameRelatedEdge("addSubtype", lhs, rhs);
    }
    if (!IRDerived && binarysub::event_log_enabled(
                          binarysub::EventSource::Frontend, "non-ir-edge")) {
      auto NonIROwner = [&](SimpleType T) -> std::string {
        if (auto *O = getVariableOwningFunction(T)) {
          return O->getName().str();
        }
        return "<none>";
      };
      std::string Extra = "lhs_owner=" + NonIROwner(lhs) +
                          " rhs_owner=" + NonIROwner(rhs) + " ir_derived=0";
      binarysub::event_log(binarysub::EventSource::Frontend, "non-ir-edge",
                           lhs, rhs, Extra);
    }
    if (MergeEval) {
      MergeEval->observeAddSubtype();
    }
    // One event per relation that grows a node with a large lower-bound set.
    // The old switch selected a function name; that filter is now the event
    // stream's "func=" clause.
    if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                     "fat-grow")) {
      auto FatSide = [&](SimpleType Side) -> bool {
        auto Root = binarysub::resolve_variable(Side);
        auto *VS = Root ? Root->getAsVariableState() : nullptr;
        return VS != nullptr && VS->lowerBounds.size() >= 20;
      };
      const bool LhsIsFat = FatSide(lhs);
      const bool RhsIsFat = FatSide(rhs);
      if (LhsIsFat || RhsIsFat) {
        SimpleType Other = LhsIsFat ? rhs : lhs;
        auto OtherRoot = binarysub::resolve_variable(Other);
        auto *OtherVS = OtherRoot ? OtherRoot->getAsVariableState() : nullptr;
        std::string Extra =
            std::string("fat_side=") + (LhsIsFat ? "lhs" : "rhs") +
            " other_lb=" +
            std::to_string(OtherVS ? OtherVS->lowerBounds.size() : 0) +
            " other_ub=" +
            std::to_string(OtherVS ? OtherVS->upperBounds.size() : 0) +
            " via=" + (InsideIRVisit ? "ir" : "policy") + " other_values=[";
        auto It = V2N.rev().find(OtherRoot);
        std::size_t Shown = 0;
        if (It != V2N.rev().end()) {
          for (const auto &Val : It->second) {
            if (Shown >= 2) {
              break;
            }
            if (Shown != 0) {
              Extra += ",";
            }
            Extra += toStableString(Val);
            ++Shown;
          }
          if (It->second.size() > Shown) {
            Extra += " +" + std::to_string(It->second.size() - Shown);
          }
        } else {
          Extra += "<none>";
        }
        Extra += "]";
        if (auto *O = getVariableOwningFunction(OtherRoot)) {
          Extra += " other_owner=" + O->getName().str();
        }
        binarysub::event_log(binarysub::EventSource::Frontend, "fat-grow",
                             lhs, rhs, Extra);
      }
    }
    // One event per oversized node; the per-member / per-bound detail is
    // folded into extra with explicit caps (overflow marked "+N").
    if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                     "fat-node")) {
      for (SimpleType Side : {lhs, rhs}) {
        auto Root = binarysub::resolve_variable(Side);
        auto *VS = Root ? Root->getAsVariableState() : nullptr;
        static const std::size_t MinBounds = [] {
          const char *V = std::getenv("NOTDEC_FATNODE_MIN");
          return V == nullptr ? std::size_t{1000}
                              : static_cast<std::size_t>(std::atoi(V));
        }();
        static const std::string OnlyFunc = [] {
          const char *V = std::getenv("NOTDEC_FATNODE_FUNC");
          return std::string(V == nullptr ? "" : V);
        }();
        if (VS == nullptr ||
            VS->upperBounds.size() + VS->lowerBounds.size() < MinBounds) {
          continue;
        }
        static std::size_t PrintedForFunc = 0;
        std::vector<ExtValuePtr> Members;
        for (const auto &Ent : V2N.rev()) {
          if (binarysub::resolve_variable(Ent.first).get() == Root.get()) {
            Members.insert(Members.end(), Ent.second.begin(), Ent.second.end());
          }
        }
        if (!OnlyFunc.empty()) {
          if (PrintedForFunc >= 4) {
            continue;
          }
          bool Match = false;
          for (const auto &Val : Members) {
            if (auto *O = getExtValueFunction(Val);
                O != nullptr && O->getName() == OnlyFunc) {
              Match = true;
              break;
            }
          }
          if (!Match) {
            continue;
          }
          ++PrintedForFunc;
        }
        constexpr std::size_t MemberCap = 50;
        std::string Extra = "lb=" + std::to_string(VS->lowerBounds.size()) +
                            " ub=" + std::to_string(VS->upperBounds.size()) +
                            " values=" + std::to_string(Members.size()) +
                            " members=[";
        for (std::size_t I = 0; I < Members.size() && I < MemberCap; ++I) {
          if (I != 0) {
            Extra += ",";
          }
          Extra += toStableString(Members[I]);
          if (auto *O = getExtValueFunction(Members[I])) {
            Extra += "@" + O->getName().str();
          }
        }
        Extra += "]";
        if (Members.size() > MemberCap) {
          Extra += " +" + std::to_string(Members.size() - MemberCap);
        }
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
        {
          // Every bound carries the origin ids that were active when it was
          // added (parallel vectors maintained by binarysub), so the operation
          // that generated the copies can be named directly.
          const auto &Table = boundOriginTable();
          auto Name = [&](std::uint32_t Id) -> std::string {
            return Id < Table.Descriptions.size() ? Table.Descriptions[Id]
                                                  : std::string("?");
          };
          std::map<std::string, unsigned> Hist;
          for (std::size_t I = 0; I < VS->lowerBounds.size(); ++I) {
            if (I >= VS->lowerBoundOrigins.size()) {
              ++Hist["<no-origin-slot>"];
              continue;
            }
            const auto &Origins = VS->lowerBoundOrigins[I];
            if (!Origins || Origins->empty()) {
              ++Hist["<no-origin>"];
              continue;
            }
            for (std::uint32_t Id : *Origins) {
              ++Hist[Name(Id)];
            }
          }
          Extra += " origin_slots=" + std::to_string(VS->lowerBoundOrigins.size()) +
                   " origin_hist=[";
          std::size_t HistShown = 0;
          for (const auto &[N, C] : Hist) {
            if (HistShown >= 8) {
              break;
            }
            if (HistShown != 0) {
              Extra += ",";
            }
            Extra += N + ":" + std::to_string(C);
            ++HistShown;
          }
          Extra += "]";
          if (Hist.size() > HistShown) {
            Extra += " +" + std::to_string(Hist.size() - HistShown);
          }
          Extra += " lb_sample=[";
          constexpr std::size_t SampleCap = 12;
          std::size_t Samples = 0;
          for (std::size_t I = 0;
               I < VS->lowerBounds.size() && Samples < SampleCap;
               ++I, ++Samples) {
            if (Samples != 0) {
              Extra += ";";
            }
            Extra += std::to_string(I) + ":" +
                     binarysub::debug_string(VS->lowerBounds[I]) +
                     " origins=[";
            if (I < VS->lowerBoundOrigins.size() &&
                VS->lowerBoundOrigins[I]) {
              unsigned C = 0;
              for (std::uint32_t Id : *VS->lowerBoundOrigins[I]) {
                if (C++ >= 3) {
                  Extra += ",+";
                  break;
                }
                Extra += Name(Id) + ";";
              }
            }
            Extra += "]";
          }
          Extra += "]";
          if (VS->lowerBounds.size() > Samples) {
            Extra += " +" + std::to_string(VS->lowerBounds.size() - Samples);
          }
        }
#endif
        Extra += " lb_bounds=[";
        constexpr std::size_t LbCap = 40;
        std::size_t ShownLb = 0;
        for (const auto &B : VS->lowerBounds) {
          if (ShownLb >= LbCap) {
            break;
          }
          if (ShownLb != 0) {
            Extra += ";";
          }
          Extra += binarysub::debug_string(B);
          if (auto *O = getVariableOwningFunction(B)) {
            Extra += "@" + O->getName().str();
          }
          ++ShownLb;
        }
        Extra += "]";
        if (VS->lowerBounds.size() > ShownLb) {
          Extra += " +" + std::to_string(VS->lowerBounds.size() - ShownLb);
        }
        Extra += " ub_bounds=[";
        constexpr std::size_t UbCap = 8;
        std::size_t ShownUb = 0;
        for (const auto &B : VS->upperBounds) {
          if (ShownUb >= UbCap) {
            break;
          }
          if (ShownUb != 0) {
            Extra += ";";
          }
          Extra += binarysub::debug_string(B);
          if (auto *O = getVariableOwningFunction(B)) {
            Extra += "@" + O->getName().str();
          }
          ++ShownUb;
        }
        Extra += "]";
        if (VS->upperBounds.size() > ShownUb) {
          Extra += " +" + std::to_string(VS->upperBounds.size() - ShownUb);
        }
        binarysub::event_log(binarysub::EventSource::Frontend, "fat-node",
                             Root, nullptr, Extra);
      }
    }
    binarysub::Cache cache;
    binarysub::ConstraintContext Context;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    Context.boundOrigins = CurrentBoundOrigins;
#endif
    binarysub::ConstraintContext *ContextPtr =
        configureConstraintContext(Context) ? &Context : nullptr;
    // Diagnostic: a pair of variables connected in BOTH directions is what the
    // solver's reverse_edge rule later merges; print the first such pairs so the
    // cascade's precondition can be traced back to a function/position.
    if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                    "bidir-pair")) {
      auto L = binarysub::resolve_variable(lhs);
      auto R = binarysub::resolve_variable(rhs);
      auto *LV = L ? L->getAsVariableState() : nullptr;
      auto *RV = R ? R->getAsVariableState() : nullptr;
      if (LV != nullptr && RV != nullptr) {
        bool Reverse = false;
        for (const auto &B : RV->upperBounds) {
          if (binarysub::resolve_variable(B).get() == L.get()) {
            Reverse = true;
            break;
          }
        }
        if (!Reverse) {
          for (const auto &B : LV->lowerBounds) {
            if (binarysub::resolve_variable(B).get() == R.get()) {
              Reverse = true;
              break;
            }
          }
        }
        if (Reverse) {
          auto OwnerName = [&](SimpleType T) -> std::string {
            if (auto *O = getVariableOwningFunction(T)) {
              return O->getName().str();
            }
            return "<none>";
          };
          auto Values = [&](SimpleType T) -> std::string {
            std::string Out;
            auto It = V2N.rev().find(T);
            if (It == V2N.rev().end()) {
              return Out;
            }
            for (std::size_t I = 0; I < It->second.size() && I < 4; ++I) {
              if (I != 0) {
                Out += ", ";
              }
              Out += toStableString(It->second[I]);
            }
            return Out;
          };
          std::string Extra = "lhs_owner=" + OwnerName(L) + " lhs_values=[" +
                              Values(L) + "] rhs_owner=" + OwnerName(R) +
                              " rhs_values=[" + Values(R) + "] via=" +
                              (IRDerived ? "ir" : "policy");
          binarysub::event_log(binarysub::EventSource::Frontend, "bidir-pair",
                               L, R, Extra);
        }
      }
    }
    auto RunConstrain = [&](binarysub::ConstraintContext *Ctx,
                            binarysub::Cache &Seen) {
      return binarysub::constrain(
          lhs, rhs, Seen,
          [this](const SimpleType &Lhs, const SimpleType &Rhs) {
            maybeUnifyPNDiffTypeVariablePair(Lhs, Rhs);
          },
          Ctx);
    };
    auto ReportFailure = [&](const binarysub::expected<void, binarysub::Error>
                                 &Result) {
      if (Result) {
        return;
      }
      ++SubtypeConstraintFailures[Result.error().msg];
      if (TraceStream != nullptr) {
        emitTypeRecoveryTrace(
            "[subtype:rejected] lhs=" + binarysub::debug_string(lhs) + " rhs=" +
            binarysub::debug_string(rhs) + " reason=" + Result.error().msg);
      }
    };
    // NOTDEC_NO_INT_STRUCT_COEXIST=no-store-load: the addSubtype boundary is a
    // quiescent point -- constrain()'s worklist and merge queue are local and
    // drained before it returns -- so this single call can be rolled back and
    // redone.  When the store->load coupling lets an integer view and a
    // structured view coexist on one value, redo the call with that coupling
    // suppressed instead of dropping the rule everywhere
    // (NOTDEC_MEM_NO_STORE_TO_LOAD) or rejecting coexistence globally
    // (NOTDEC_NO_INT_STRUCT_COEXIST).
    const bool LocalRetry =
        binarysub::intStructCoexistPolicy() ==
        binarysub::IntStructCoexistPolicy::LocalRetry;
    if (LocalRetry && ContextPtr != nullptr) {
      // A merge runs the host hooks (value bookkeeping, audit) outside the
      // transaction, so only calls that merged nothing are redone.
      const std::uint64_t MergesBefore =
          CurrentConstraintStats.mergeVariableCalls;
      const auto FailuresBefore = SubtypeConstraintFailures;
      bool Coexist = false;
      Context.onIntStructCoexist = [&Coexist](const SimpleType &,
                                              const SimpleType &) {
        Coexist = true;
      };
      Context.stats = &CurrentConstraintStats;
      binarysub::SimpleTypeTransaction Tx;
      auto Result = RunConstrain(ContextPtr, cache);
      if (Coexist && CurrentConstraintStats.mergeVariableCalls ==
                         MergesBefore) {
        Tx.rollback();
        SubtypeConstraintFailures = FailuresBefore;
        ++RuleLocalConflicts;
        ++RuleLocalRetries;
        binarysub::Cache RetryCache;
        Context.suppressStoreToLoad = true;
        Result = RunConstrain(&Context, RetryCache);
      } else {
        if (Coexist) {
          ++RuleLocalConflicts;
          ++RuleLocalSkippedMerged;
        }
        Tx.commit();
      }
      ReportFailure(Result);
      return;
    }
    auto Result = RunConstrain(ContextPtr, cache);
    ReportFailure(Result);
  }

  SimpleType addVarSubtype(llvm::Value *Val, SimpleType dtv) {
    auto Node = getOrInsertNode(Val);
    addSubtype(dtv, Node);
    return Node;
  }

  SimpleType addRemapType(ExtValuePtr Val, ExtValuePtr Target);

  unsigned getLLVMTypeSize(llvm::Type *ElemTy);
  static inline bool is_cast(llvm::Value *Val) {
    return llvm::isa<llvm::AddrSpaceCastInst, llvm::BitCastInst,
                     llvm::PtrToIntInst, llvm::IntToPtrInst>(Val);
  }

  // Interface functions for module interaction

  void addAddConstraint(ExtValuePtr LHS, ExtValuePtr RHS,
                        llvm::BinaryOperator *Result);
  void addSubConstraint(ExtValuePtr LHS, ExtValuePtr RHS,
                        llvm::BinaryOperator *Result);
  void addCmpConstraint(const ExtValuePtr LHS, const ExtValuePtr RHS,
                        llvm::ICmpInst *I);

  void setPointer(ExtValuePtr Val) {
    if (auto N = getPNINodeOrNull(Val)) {
      N->setPtr();
    }
  }
  void setNonPointer(ExtValuePtr Val) {
    if (auto N = getPNINodeOrNull(Val)) {
      N->setNonPtrIfRelated();
    }
  }
  unsigned getSize(ExtValuePtr Val) {
    return notdec::getSize(Val, PointerSize);
  }
  void recordStore(ExtValuePtr Addr, SimpleType ValueTy, unsigned BitSize,
                   llvm::Instruction *Source);
  void addConstantMemoryField(ExtValuePtr Addr);
  SimpleType getOrCreateStorageField(llvm::StringRef FieldName,
                                     unsigned BitSize = 0);

  void onUpdatePNType(ExtValuePtr Val) {}
  // The llvm::Value behind an ExtValuePtr, when the variant carries one.
  static const llvm::Value *extValueAsValue(const ExtValuePtr &Val) {
    if (const auto *Plain = std::get_if<llvm::Value *>(&Val)) {
      return *Plain;
    }
    if (const auto *Const = std::get_if<UConstant>(&Val)) {
      return Const->Val;
    }
    if (const auto *Stack = std::get_if<StackObject>(&Val)) {
      return Stack->Allocator;
    }
    if (const auto *Heap = std::get_if<HeapObject>(&Val)) {
      return Heap->Allocator;
    }
    return nullptr;
  }

  void setAsPtrAdd(ExtValuePtr basePtr, ExtValuePtr result, OffsetRange Off,
                   llvm::StringRef Origin = {}) {
    auto BaseNode = getOrInsertNode(basePtr);
    auto ResultNode = getOrInsertNode(result);
    unifyPNIValues(basePtr, result);
    // Negative offsets can appear in pointer arithmetic, but they are not safe
    // to materialize as object fields. Keep the P/N relation and skip the field.
    if (PointerSize == 256 && Off.hasNegativeBaseOffset()) {
      return;
    }
    // A stack-canary slot (the address that stores readfsqword(0x28)) is frame
    // padding, not a member of whatever object the frame is later merged into.
    // Keep the P/N relation above; do not emit an object field for it.
    if (isStackCanarySlotValue(result)) {
      return;
    }
    if (AccessOnlyOffsets || CallArgOffsetCut) {
      // The relation is evidence for a field only if some access consumes this
      // exact address value.  Record it now and let the load/store path
      // materialize it; PNDiff only reports ptr-adds during PG.solve(), so the
      // decision cannot be made while visiting the load/store itself.
      auto &Entries = DeferredPtrAdds[result];
      bool Duplicate = false;
      for (const auto &Entry : Entries) {
        if (sameExtValuePtr(Entry.Base, basePtr) && Entry.Off == Off) {
          Duplicate = true;
          break;
        }
      }
      if (!Duplicate) {
        Entries.push_back(DeferredPtrAdd{.Base = basePtr,
                                         .Result = result,
                                         .Off = Off,
                                         .Origin = Origin.str()});
        ++DeferredPtrAddCount;
        // PNDiff may report the add only after the load/store was visited;
        // materialize now if the access already reached this type node.
        if (isAccessedType(ResultNode)) {
          emitDeferredPtrAdd(Entries.back());
        }
      }
      // Keep the result usable as an object view, as in the default path.
      addSubtype(ResultNode, binarysub::make_record({}));
      return;
    }
    // Every "frame + constant" walk emits its member field: the frame is the
    // function's stack layout, one member per accessed offset (AGENTS.md).  A
    // merge between that frame and an object then imports the slot table; that
    // is the intended modelling, not noise.
    std::vector<std::pair<std::string, SimpleType>> fields;
    fields.emplace_back(Off.str(), ResultNode);
    // The field cell below is this constraint's field evidence; name its
    // origin so the layout can be traced back to the access that produced it.
    const auto Kind = Origin.starts_with("gep:") ? BoundOriginKind::Gep
                                                   : BoundOriginKind::PtrAdd;
    BoundOriginScope OriginScope(*this, Origin, Kind);
    // Stamp the field entry itself (not only the bound edge) so the origin
    // survives into CompactType/UType even when the variables behind the
    // field are dissolved during solving.
    std::vector<std::vector<std::uint32_t>> FieldOrigins;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    if (OriginScope.originId() != BoundOriginScope::kNoOriginId) {
      FieldOrigins.push_back({OriginScope.originId()});
    }
#endif
    addSubtype(BaseNode, binarysub::make_record(std::move(fields),
                                                std::move(FieldOrigins)));
    addSubtype(ResultNode, binarysub::make_record({}));
  }

public:
  struct PcodeOpType {
    // We only care about number or non-number, and signedness.
    // Size is not included.
    // so nullptr / int / sint / uint
    const char *output;
    // allow for uniform initializations
    int size;
    const char **inputs;

  public:
    PcodeOpType(const char *output, int size, const char *inputs[])
        : output(output), size(size), inputs(inputs) {}
    bool addRetConstraint(llvm::Instruction *I, ConstraintsGenerator &cg) const;
    bool addOpConstraint(unsigned Index, llvm::Instruction *I,
                         ConstraintsGenerator &cg) const;
  };

  static const std::map<unsigned, PcodeOpType> opTypes;

protected:
  // visitor class
  // Visit each basic block in topo order. Then handle dataflow of Phi nodes.
  // After visiting each instruction, it must be assigned a type variable.
  // Often visitor will immediately add a subtype constraint. If the primitive
  // type is final, then it will directly map as the known type.
  class MLsubVisitor : public llvm::InstVisitor<MLsubVisitor> {
    ConstraintsGenerator &cg;
    // defer phi node constraints
    std::vector<llvm::PHINode *> phiNodes;

  public:
    MLsubVisitor(ConstraintsGenerator &cg) : cg(cg) {}

    // Bring the base class's visit(Function&)/visit(BasicBlock&) overloads back
    // into scope; the derived visit(Instruction&) below would otherwise hide
    // them.
    using llvm::InstVisitor<MLsubVisitor>::visit;

    // Every instruction goes through this entry point (InstVisitor CRTP), so it
    // marks the window in which constraints are IR-derived.
    void visit(llvm::Instruction &I) {
      const bool Saved = cg.InsideIRVisit;
      llvm::Instruction *SavedInst = cg.CurrentVisitedInstruction;
      cg.InsideIRVisit = true;
      cg.CurrentVisitedInstruction = &I;
      llvm::InstVisitor<MLsubVisitor>::visit(I);
      cg.CurrentVisitedInstruction = SavedInst;
      cg.InsideIRVisit = Saved;
    }

    static bool isHeapAllocationCall(llvm::CallBase &I);
    static bool shouldIgnoreRuntimeCall(llvm::CallBase &I);
    bool handleEVMMarkerCall(llvm::CallBase &I);
    void addEVMRuntimeSemanticConstraints(llvm::CallBase &I);
    bool handleIntrinsicCall(llvm::CallBase &I);
    // overloaded visit functions
    void visitExtractValueInst(llvm::ExtractValueInst &I);
    void visitInsertValueInst(llvm::InsertValueInst &I);
    void visitCastInst(llvm::CastInst &I);
    void visitCallBase(llvm::CallBase &I);
    void visitReturnInst(llvm::ReturnInst &I);
    void visitPHINode(llvm::PHINode &I);
    void visitLoadInst(llvm::LoadInst &I);
    void visitStoreInst(llvm::StoreInst &I);
    void visitAllocaInst(llvm::AllocaInst &I);
    void visitGetElementPtrInst(llvm::GetElementPtrInst &I);
    void visitICmpInst(llvm::ICmpInst &I);
    void visitSelectInst(llvm::SelectInst &I);

    void visitAdd(llvm::BinaryOperator &I);
    void visitSub(llvm::BinaryOperator &I);

    // handle sth like
    // 1. Alignment/ Use lowest bits in pointer: And %x, 0xfffffff0.
    // 2. set lowest bits in the pointer: Or %x, 0x7
    void visitAnd(llvm::BinaryOperator &I);
    void visitOr(llvm::BinaryOperator &I);

    // ignore control flow related instructions
    void visitUnreachableInst(llvm::UnreachableInst &I) {}
    void visitBranchInst(llvm::BranchInst &I) {}
    void visitSwitchInst(llvm::SwitchInst &I) {}

    void handlePHINodes();
    // use opTypes to handle other insts.
    void visitInstruction(llvm::Instruction &I);
  };
};

} // namespace notdec::mlsub

#endif
