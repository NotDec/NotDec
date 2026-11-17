
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"
#include "Utils/CallGraphDotInfo.h"
#include "binarysub/LogDir.h"
#include "binarysub/binarysub-core.h"
#include "binarysub/binarysub-primitive-semantics.h"
#include "binarysub/binarysub.h"
#include "binarysub/HType.h"
#include "notdec/TypeRecovery/mlsub/HTypeDebug.h"
#include "notdec/TypeRecovery/mlsub/HTypeNormalize.h"
#include "notdec/TypeRecovery/mlsub/AllocatorBoundaryAnalysis.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicMarking.h"
#include "notdec/TypeRecovery/mlsub/Metadata.h"
#include "notdec/TypeRecovery/mlsub/MLsubInternal.h"
#include "notdec/TypeRecovery/mlsub/PolymorphicPositions.h"
#include "binarysub/TypeBuilder.h"
#include "notdec/TypeRecovery/LowTypeUtils.h"
#include "notdec/Utils/Utils.h"

#include <cassert>
#include <execinfo.h>
#include <llvm/IR/AssemblyAnnotationWriter.h>
#include <llvm/Support/GraphWriter.h>
#include <llvm/ADT/MapVector.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Operator.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/ErrorHandling.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/FormattedStream.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/SHA256.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iomanip>
#include <limits>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <sys/resource.h>
#include <tuple>
#include <unistd.h>
#include <vector>

using namespace llvm;

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

namespace notdec::mlsub {

void ConstraintsGenerator::createFunctionNodes() {
  if (FunctionNodesCreated) {
    return;
  }
  FunctionNodesCreated = true;
  // SCCs is pointer-ordered, so use function names to keep node creation and
  // recursive constraint insertion stable across ASLR runs.
  std::vector<const llvm::Function *> SortedSCCs(SCCs.begin(), SCCs.end());
  llvm::sort(SortedSCCs, [](const llvm::Function *A,
                            const llvm::Function *B) {
    return A->getName() < B->getName();
  });
  CurrentConstraintStats = {};
  auto Start = startBottomUpPhase(ConstraintDiagEnabled);
  for (const llvm::Function *Func1 : SortedSCCs) {
    auto Func = const_cast<llvm::Function *>(Func1);
    auto F = createNode(Func);
    std::vector<SimpleType> Args;
    for (unsigned I = 0; I < Func->arg_size(); ++I) {
      Args.push_back(createNode(Func->getArg(I)));
    }
    SimpleType Ret = nullptr;
    if (!Func->getReturnType()->isVoidTy()) {
      Ret = Func->getReturnType()->isAggregateType()
                ? makeFunctionAggregateReturnRecord(*Func)
                : createNode(ReturnValue{.Func = Func});
    }
    addSubtype(binarysub::make_function(Args, Ret), F);
  }
  FunctionNodeTiming =
      finishBottomUpPhase(Start, CurrentConstraintStats, ConstraintDiagEnabled);
}

BottomUpTiming ConstraintsGenerator::run() {
  BottomUpTiming Timing;
  ActiveBottomUpTimingContext = &Timing;
  auto Measure = [&](BottomUpStage Stage, auto &&Action) {
    CurrentConstraintStats = {};
    auto Start = startBottomUpPhase(ConstraintDiagEnabled);
    Action();
    Timing.at(Stage) = finishBottomUpPhase(
        Start, CurrentConstraintStats, ConstraintDiagEnabled);
  };

  // SCCs is pointer-ordered, so use function names to keep node creation and
  // recursive constraint insertion stable across ASLR runs.
  std::vector<const llvm::Function *> SortedSCCs(SCCs.begin(), SCCs.end());
  llvm::sort(SortedSCCs, [](const llvm::Function *A,
                            const llvm::Function *B) {
    return A->getName() < B->getName();
  });

  // Function/argument/return nodes may have been pre-created by
  // bottomUpPhase() so that a caller in a deeper region can constrain an
  // unmarked callee whose own pass runs later.
  if (!FunctionNodesCreated) {
    createFunctionNodes();
  }
  Timing.at(BottomUpStage::FunctionNodes) = FunctionNodeTiming;

  Measure(BottomUpStage::VisitorConstraints, [&] {
    for (const llvm::Function *Func : SortedSCCs) {
      if (OpaqueBodies.count(const_cast<llvm::Function *>(Func)) != 0) {
        continue;
      }
      MLsubVisitor Visitor(*this);
      Visitor.visit(const_cast<llvm::Function *>(Func));
      Visitor.handlePHINodes();
    }
  });

  Measure(BottomUpStage::SccDeferredCalls,
          [&] { applyDeferredCallConstraints(); });
  for (const llvm::Function *Func1 : SortedSCCs) {
    auto F = getNodeOrNull(const_cast<llvm::Function *>(Func1));
    assert(F->getAsVariableState() != nullptr);
  }
  Measure(BottomUpStage::PNDiffSolve, [&] {
    PG.solve();
    // PNDiff reports ptr-adds only while solving, so the access-side
    // materialization has to wait until the solve is complete.
    materializeDeferredPtrAdds();
  });
  Measure(BottomUpStage::CallInterfaceMerge, [&] {
    auto Merged = applyCallInterfaceMergePolicy();
    llvm::errs() << "Info: transactional call interface merge policy merged "
                 << Merged << " pair(s)\n";
    // Round two: the pairs round one refused, now that every call edge and
    // every field access has been seen.
    recheckDeferredRoundOneMerges();
    if (TwoRoundMergeDiag) {
      llvm::errs() << "[two-round] round-one-refused=" << RoundOneMergeRefused
                   << " round-two-considered=" << RoundTwoMergeConsidered
                   << " round-two-accepted=" << RoundTwoMergeAccepted << "\n";
    }
  });
  Measure(BottomUpStage::StructSlotMerge, [&] {
    if (!EnableStructPtrLoadStoreMerge) {
      return;
    }
    auto Merged = applyStructPtrLoadStoreMergePolicy();
    llvm::errs() << "Info: struct pointer slot merge policy merged "
                 << Merged << " pair(s)\n";
  });
  Measure(BottomUpStage::FieldFollowupMerge, [&] {
    auto Merged = applyStructPtrFieldFollowupMergePolicy();
    llvm::errs() << "Info: struct pointer field follow-up merge policy merged "
                 << Merged << " pair(s)\n";
  });
  // Round two, second pass: late constraints and late field evidence can have
  // queued more pairs since the first pass.
  recheckDeferredRoundOneMerges();
  ActiveBottomUpTimingContext = nullptr;
  if (FrameNoNonFrameMerge || FrameNoCrossFunctionMerge) {
    llvm::errs() << "Info: frame merge vetoes nonframe=" << FrameVetoNonFrame
                 << " cross-function=" << FrameVetoCrossFunction
                 << " unknown-side-silent=" << FrameVetoUnknownSide << "\n";
  }
  if (FrameNoPolicyMerge) {
    llvm::errs() << "Info: frame policy merge guard refused="
                 << FramePolicyMergesRefused << " checked="
                 << FramePolicyMergeAttempts << "\n";
  }
  if (FrameNoReverseMerge || FrameReverseMergeDiag) {
    llvm::errs() << "Info: frame reverse merge guard refused="
                 << FrameReverseMergesRefused << " checks="
                 << FrameReverseMergeChecks << " neither-side-frame="
                 << FrameReverseMergeUnknown << "\n";
  }
  if (mergeScopeActive() &&
      (MergeScopeSkips != 0 || MergeScopeStrictGates != 0)) {
    llvm::errs() << "Info: merge function scope skips=" << MergeScopeSkips
                 << " strict-gates=" << MergeScopeStrictGates
                 << " strict-refused=" << MergeScopeStrictRefused << "\n";
  }
  if (MergeVetoValueRefused != 0) {
    llvm::errs() << "Info: merge value veto refused=" << MergeVetoValueRefused
                 << "\n";
  }
  return Timing;
}

// Maps a type node to its owning function name for the event log's func=
// filter; defined next to getExtValueFunction (which it uses).
static std::string resolveEventOwner(const SimpleType &Ty);

namespace {

// NOTDEC_MERGE_AUDIT: stderr (historical behaviour), the binarysub event sink,
// or both.  Parsed once per process.
enum class MergeAuditMode { Off, Stderr, EventLog, Both };

MergeAuditMode parseMergeAuditMode() {
  const char *Value = std::getenv("NOTDEC_MERGE_AUDIT");
  if (Value == nullptr) {
    return MergeAuditMode::Off;
  }
  const std::string Mode(Value);
  if (Mode.empty() || Mode == "0" || Mode == "off") {
    return MergeAuditMode::Off;
  }
  if (Mode == "eventlog") {
    if (!binarysub::env_flag("NOTDEC_EVENT_LOG")) {
      llvm::errs() << "Warning: NOTDEC_MERGE_AUDIT=eventlog needs "
                      "NOTDEC_EVENT_LOG=<path>; falling back to stderr.\n";
      return MergeAuditMode::Stderr;
    }
    return MergeAuditMode::EventLog;
  }
  if (Mode == "both") {
    return MergeAuditMode::Both;
  }
  return MergeAuditMode::Stderr;
}

MergeAuditMode mergeAuditMode() {
  static const MergeAuditMode Mode = parseMergeAuditMode();
  return Mode;
}

// ---- Per-function merge-policy scope (NOTDEC_MERGE_SCOPE_*) --------------
// Parsed once per process.  See diagEnabled() in ConstraintsGenerator.h and log
// 176 §5.1 (function axis) / log 187.
enum class MergeScopeMode { Off, Skip, Strict };

struct MergeFunctionScopeConfig {
  bool Active = false;
  MergeScopeMode Mode = MergeScopeMode::Off;
  unsigned Policies = 0;
  std::vector<std::string> Patterns;
  // Call-slot only: which slots the scope applies to (argN / ret).  Empty means
  // every slot, i.e. the whole-function behaviour of log 187.  Added for log
  // 195's "which parameter carries the implicit +0" experiment: the bad pair on
  // O0/cp is one actual/formal merge at one argument position, so the function
  // axis alone cannot isolate it (scope-f2-scratch-skip loses too much).
  std::vector<std::string> Slots;
  bool Diag = false;
};

unsigned mergeScopePolicyBit(ConstraintsGenerator::MergeScopePolicy Policy) {
  return 1u << static_cast<unsigned>(Policy);
}

// Shell-style glob with '*' and '?'; no character classes.
bool globMatch(llvm::StringRef Pattern, llvm::StringRef Name) {
  std::size_t P = 0;
  std::size_t N = 0;
  std::size_t Star = llvm::StringRef::npos;
  std::size_t Mark = 0;
  while (N < Name.size()) {
    if (P < Pattern.size() &&
        (Pattern[P] == '?' || Pattern[P] == Name[N])) {
      ++P;
      ++N;
    } else if (P < Pattern.size() && Pattern[P] == '*') {
      Star = P++;
      Mark = N;
    } else if (Star != llvm::StringRef::npos) {
      P = Star + 1;
      N = ++Mark;
    } else {
      return false;
    }
  }
  while (P < Pattern.size() && Pattern[P] == '*') {
    ++P;
  }
  return P == Pattern.size();
}

std::string trimAscii(std::string Value) {
  auto IsSpace = [](char C) {
    return C == ' ' || C == '\t' || C == '\r' || C == '\n';
  };
  while (!Value.empty() && IsSpace(Value.front())) {
    Value.erase(Value.begin());
  }
  while (!Value.empty() && IsSpace(Value.back())) {
    Value.pop_back();
  }
  return Value;
}

std::vector<std::string> splitCommaList(const char *Raw) {
  std::vector<std::string> Out;
  if (Raw == nullptr) {
    return Out;
  }
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  llvm::StringRef(Raw).split(Parts, ',');
  for (llvm::StringRef Part : Parts) {
    Part = Part.trim();
    if (!Part.empty()) {
      Out.push_back(Part.str());
    }
  }
  return Out;
}

const MergeFunctionScopeConfig &mergeFunctionScopeConfig() {
  static const MergeFunctionScopeConfig Config = [] {
    MergeFunctionScopeConfig C;
    C.Patterns = splitCommaList(std::getenv("NOTDEC_MERGE_SCOPE_FUNCS"));
    if (C.Patterns.empty()) {
      return C;
    }
    C.Active = true;
    // Default: same-fn-struct-ptr (also the same-level-varvar-hook /
    // bound-evidence-rescan entry), the path log 186
    // found responsible for the same-function mis-merges on O0/cp.
    C.Policies = mergeScopePolicyBit(
        ConstraintsGenerator::MergeScopePolicy::LocalSubtype);
    const char *RawPolicies = std::getenv("NOTDEC_MERGE_SCOPE_POLICIES");
    if (RawPolicies != nullptr && *RawPolicies != '\0') {
      C.Policies = 0;
      for (const std::string &Raw : splitCommaList(RawPolicies)) {
        const std::string P = trimAscii(Raw);
        if (P == "all") {
          C.Policies = 0x1fu;
        } else if (P == "local-subtype" || P == "local" || P == "f1" ||
                   P == "s2" || P == "s3") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::LocalSubtype);
        } else if (P == "reverse-edge" || P == "reverse" || P == "s1") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::ReverseEdge);
        } else if (P == "call-slot" || P == "call" || P == "f2") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::CallSlot);
        } else if (P == "field-followup" || P == "field" || P == "f4") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::FieldFollowup);
        } else if (P == "load-store" || P == "loadstore" || P == "f3") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::LoadStore);
        } else {
          llvm::errs() << "Warning: unknown NOTDEC_MERGE_SCOPE_POLICIES entry '"
                       << P << "', ignored.\n";
        }
      }
      if (C.Policies == 0) {
        C.Active = false;
        return C;
      }
    }
    const char *RawMode = std::getenv("NOTDEC_MERGE_SCOPE_MODE");
    const std::string Mode = RawMode != nullptr ? trimAscii(RawMode) : "";
    if (Mode.empty() || Mode == "skip") {
      C.Mode = MergeScopeMode::Skip;
    } else if (Mode == "strict") {
      C.Mode = MergeScopeMode::Strict;
    } else if (Mode == "0" || Mode == "off" || Mode == "false") {
      C.Active = false;
      return C;
    } else {
      llvm::errs() << "Warning: unknown NOTDEC_MERGE_SCOPE_MODE='" << Mode
                   << "', using skip.\n";
      C.Mode = MergeScopeMode::Skip;
    }
    // Strict only means "apply the round-one evidence gate"; the other policies
    // have no such gate yet, so strict falls back to skip for them.
    if (C.Mode == MergeScopeMode::Strict &&
        (C.Policies & ~(mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::LocalSubtype) |
                        mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::ReverseEdge)))) {
      llvm::errs() << "Warning: NOTDEC_MERGE_SCOPE_MODE=strict has no gate for "
                      "a selected policy; those policies use skip.\n";
    }
    C.Diag = binarysub::env_flag("NOTDEC_MERGE_SCOPE_DIAG");
    // Slot filter (call-slot only).  Accepts "argN", "ret", a bare number N (=
    // argN) and globs.  Without it the scope is the function-level switch of
    // log 187; with it the same switch can be narrowed to one argument
    // position, e.g. NOTDEC_MERGE_SCOPE_SLOTS=arg2.
    C.Slots = splitCommaList(std::getenv("NOTDEC_MERGE_SCOPE_SLOTS"));
    if (!C.Slots.empty() &&
        (C.Policies & mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::CallSlot)) ==
            0) {
      llvm::errs() << "Warning: NOTDEC_MERGE_SCOPE_SLOTS only applies to the "
                      "call-slot policy; ignored.\n";
    }
    std::string Funcs;
    for (const auto &P : C.Patterns) {
      if (!Funcs.empty()) {
        Funcs += ",";
      }
      Funcs += P;
    }
    const char *ModeName = C.Mode == MergeScopeMode::Strict ? "strict" : "skip";
    llvm::errs() << "Info: merge scope active funcs=" << Funcs
                 << " policies=" << C.Policies
                 << " mode=" << ModeName;
    if (!C.Slots.empty()) {
      llvm::errs() << " slots=";
      bool First = true;
      for (const auto &S : C.Slots) {
        llvm::errs() << (First ? "" : ",") << S;
        First = false;
      }
    }
    llvm::errs() << "\n";
    return C;
  }();
  return Config;
}

} // namespace

bool ConstraintsGenerator::mergeScopeMatchesFunction(
    const llvm::Function *Function, MergeScopePolicy Policy) const {
  if (Function == nullptr) {
    return false;
  }
  const auto &Config = mergeFunctionScopeConfig();
  if (!Config.Active ||
      (Config.Policies & mergeScopePolicyBit(Policy)) == 0) {
    return false;
  }
  const llvm::StringRef Name = Function->getName();
  llvm::StringRef StrippedName = Name;
  while (StrippedName.starts_with("_")) {
    StrippedName = StrippedName.drop_front();
  }
  for (const std::string &Pattern : Config.Patterns) {
    if (globMatch(Pattern, Name)) {
      return true;
    }
    llvm::StringRef StrippedPattern = Pattern;
    while (StrippedPattern.starts_with("_")) {
      StrippedPattern = StrippedPattern.drop_front();
    }
    if (!StrippedName.empty() && globMatch(StrippedPattern, StrippedName)) {
      return true;
    }
  }
  return false;
}

bool ConstraintsGenerator::mergeScopeMatchesNode(SimpleType Ty,
                                                 MergeScopePolicy Policy) const {
  if (!Ty) {
    return false;
  }
  return mergeScopeMatchesFunction(getVariableOwningFunction(Ty), Policy);
}

bool ConstraintsGenerator::mergeScopeSlotMatches(llvm::StringRef Slot) const {
  const auto &Config = mergeFunctionScopeConfig();
  if (Config.Slots.empty()) {
    return true;
  }
  for (const std::string &Pattern : Config.Slots) {
    // A bare number is shorthand for argN, so SLOTS=2 reads like "parameter 2".
    llvm::StringRef P = Pattern;
    const bool AllDigits = !P.empty() && P.find_first_not_of("0123456789") ==
                                             llvm::StringRef::npos;
    if (AllDigits) {
      if (Slot == ("arg" + P).str()) {
        return true;
      }
      continue;
    }
    if (globMatch(P, Slot)) {
      return true;
    }
  }
  return false;
}

bool ConstraintsGenerator::mergeScopeSkipFor(MergeScopePolicy Policy) const {
  const auto &Config = mergeFunctionScopeConfig();
  if (!Config.Active ||
      (Config.Policies & mergeScopePolicyBit(Policy)) == 0) {
    return false;
  }
  if (Config.Mode == MergeScopeMode::Skip) {
    return true;
  }
  // "strict" is only defined for the two round-one policies.
  return Config.Mode == MergeScopeMode::Strict &&
         Policy != MergeScopePolicy::LocalSubtype &&
         Policy != MergeScopePolicy::ReverseEdge;
}

bool ConstraintsGenerator::mergeScopeStrictFor(MergeScopePolicy Policy) const {
  const auto &Config = mergeFunctionScopeConfig();
  return Config.Active && Config.Mode == MergeScopeMode::Strict &&
         (Config.Policies & mergeScopePolicyBit(Policy)) != 0 &&
         (Policy == MergeScopePolicy::LocalSubtype ||
          Policy == MergeScopePolicy::ReverseEdge);
}

bool ConstraintsGenerator::mergeScopeActive() const {
  return mergeFunctionScopeConfig().Active;
}

// ---- Value-label veto (20261021-195, experiment aid only) ----------------
// NOTDEC_MERGE_VETO_VALUES=<substr;substr;...> refuses a same-fn-struct-ptr
// merge when a side's value set already contains a value whose stable label
// holds one of the substrings.  NOTDEC_MERGE_VETO_MODE picks the sides:
// "either" (default) = one matching side is enough, "both" = only when both
// sides match.  Not a configuration knob: it exists to ask "which kind of value
// makes the merge harmful" (a %add-derived cursor, a call result, a stack
// reload, a loaded pointer) without rebuilding per question.  Unset = off.
const std::vector<std::string> &mergeVetoValuePatterns() {
  static const std::vector<std::string> Patterns = [] {
    std::vector<std::string> Out;
    const char *Raw = std::getenv("NOTDEC_MERGE_VETO_VALUES");
    if (Raw == nullptr) {
      return Out;
    }
    llvm::SmallVector<llvm::StringRef, 8> Parts;
    llvm::StringRef(Raw).split(Parts, ';');
    for (llvm::StringRef Part : Parts) {
      Part = Part.trim();
      if (!Part.empty()) {
        Out.push_back(Part.str());
      }
    }
    return Out;
  }();
  return Patterns;
}

bool mergeVetoNeedsBothSides() {
  static const bool Both = [] {
    const char *Raw = std::getenv("NOTDEC_MERGE_VETO_MODE");
    return Raw != nullptr && llvm::StringRef(Raw).trim() == "both";
  }();
  return Both;
}

bool ConstraintsGenerator::mergeVetoValueMatch(SimpleType Ty) const {
  const auto &Patterns = mergeVetoValuePatterns();
  if (Patterns.empty() || Ty == nullptr) {
    return false;
  }
  const auto &Rev = V2N.rev();
  auto It = Rev.find(Ty);
  if (It == Rev.end()) {
    return false;
  }
  for (const auto &Val : It->second) {
    const std::string Label = toStableString(Val);
    for (const std::string &Pattern : Patterns) {
      if (Label.find(Pattern) != std::string::npos) {
        return true;
      }
    }
  }
  return false;
}

bool ConstraintsGenerator::configureConstraintContext(
    binarysub::ConstraintContext &Context) {
  bool HasHook = true;
  // Host hook for the event log's func= filter (idempotent).
  binarysub::event_log_set_owner_resolver(&resolveEventOwner);
  Context.shouldMergeSameLevelVarVar =
      [this](const SimpleType &LHS, const SimpleType &RHS)
      -> binarysub::expected<bool, binarysub::Error> {
    return shouldMergeSameFunctionStructPtrSubtype(LHS, RHS);
  };
  Context.shouldMergeReverseEdgeVariables =
      [this](const SimpleType &LHS, const SimpleType &RHS)
      -> binarysub::expected<bool, binarysub::Error> {
    // 20261013-159: solver-side reverse_edge pair.  With the guard on, a pair
    // with a frame-derived side is not merged; returning false means "keep the
    // two nodes separate and record the directed bound as usual" (see
    // constrain_impl: the non-merge fall-through adds upper/lower bounds).
    // Control arm (NOTDEC_NO_REVERSE_EDGE_MERGE=1, log 159): refuse every
    // reverse-edge auto merge, frame or not.  Tells whether the frame pairs
    // are special or the reverse-edge rule is load-bearing in general.
    if (binarysub::env_flag("NOTDEC_NO_REVERSE_EDGE_MERGE")) {
      return false;
    }
    if (FrameNoReverseMerge || FrameReverseMergeDiag) {
      const SimpleType L = binarysub::resolve_variable(LHS);
      const SimpleType R = binarysub::resolve_variable(RHS);
      const auto LOwners = frameOwnersOfNode(L);
      const auto ROwners = frameOwnersOfNode(R);
      const bool LFrame = LOwners.has_value() && !LOwners->empty();
      const bool RFrame = ROwners.has_value() && !ROwners->empty();
      if (LFrame || RFrame || FrameReverseMergeDiag) {
        ++FrameReverseMergeChecks;
        if (!LFrame && !RFrame) {
          ++FrameReverseMergeUnknown;
        }
        if (FrameReverseMergeDiag && FrameReverseStderr) {
          auto Side = [this](const char *Tag, SimpleType Ty) {
            const auto Owners = frameOwnersOfNode(Ty);
            llvm::errs() << "[frame-revmerge] " << Tag << " "
                         << binarysub::debug_string(Ty) << " owners=";
            if (!Owners.has_value()) {
              llvm::errs() << "unknown";
            } else if (Owners->empty()) {
              llvm::errs() << "none";
            } else {
              for (const auto *A : *Owners) {
                llvm::errs() << A->getName() << ",";
              }
            }
            llvm::errs() << " values=";
            const auto &Rev = V2N.rev();
            auto It = Ty != nullptr ? Rev.find(Ty) : Rev.end();
            if (It != Rev.end()) {
              std::size_t N = 0;
              for (const auto &Val : It->second) {
                if (N++ >= 8) {
                  llvm::errs() << "...";
                  break;
                }
                llvm::errs() << toStableString(Val) << " ";
              }
            }
            llvm::errs() << "\n";
          };
          llvm::errs() << "[frame-revmerge] decision frame-side="
                       << (LFrame ? "L" : (RFrame ? "R" : "none")) << "\n";
          Side("L", L);
          Side("R", R);
          if ((LFrame || RFrame) && FrameReverseMergeBacktrace) {
            void *Frames[40];
            const int Count = backtrace(Frames, 40);
            backtrace_symbols_fd(Frames, Count, 2);
          }
        }
        if (FrameReverseMergeDiag && FrameReverseSink) {
          std::string Extra = "frame_side=";
          Extra += LFrame ? "L" : (RFrame ? "R" : "none");
          Extra += FrameNoReverseMerge ? " guard=on" : " guard=off";
          binarysub::event_log(binarysub::EventSource::Frame,
                               "reverse-edge-decision", L, R, Extra);
        }
        if ((LFrame || RFrame) && FrameNoReverseMerge) {
          ++FrameReverseMergesRefused;
          return false;
        }
      }
    }
    // 20261021-187: per-function scope on the solver-side reverse-edge merge.
    // reverse-edge-rule has no function pair of its own (the two nodes can belong to different
    // owners), so match either side.  strict reuses the round-one evidence gate.
    if (mergeScopeSkipFor(MergeScopePolicy::ReverseEdge) ||
        mergeScopeStrictFor(MergeScopePolicy::ReverseEdge)) {
      const bool ScopeMatched =
          mergeScopeMatchesNode(LHS, MergeScopePolicy::ReverseEdge) ||
          mergeScopeMatchesNode(RHS, MergeScopePolicy::ReverseEdge);
      if (ScopeMatched) {
        if (mergeScopeSkipFor(MergeScopePolicy::ReverseEdge)) {
          ++MergeScopeSkips;
          return false;
        }
        ++MergeScopeStrictGates;
        const bool Allowed = roundOneMergeAllowed(LHS, RHS, /*Force=*/true);
        if (!Allowed) {
          ++MergeScopeStrictRefused;
        }
        return Allowed;
      }
    }
    return roundOneMergeAllowed(LHS, RHS);
  };
  // The bound-added and nested-rewrite hooks below rescan direct variable
  // neighbors whenever pointer/struct evidence changes. An existing direct
  // edge therefore needs no policy recheck until one of those hooks fires.
  Context.mergePolicyRechecksOnEvidenceChange = true;
  Context.onVariableNonVarBoundAdded =
      [this](const SimpleType &Var, const SimpleType &Bound,
             binarysub::BoundPolarity Polarity,
             const binarysub::EnqueueMergeFn &EnqueueMerge)
      -> binarysub::expected<void, binarysub::Error> {
    if (Var) {
      StructEvidenceMemo.erase(Var.get());
    }
    return onVariableNonVarBoundAdded(Var, Bound, Polarity, EnqueueMerge);
  };
  Context.onVariableNestedBoundRewritten =
      [this](const SimpleType &User, const SimpleType &OldBound,
             const SimpleType &NewBound,
             const binarysub::EnqueueMergeFn &EnqueueMerge)
      -> binarysub::expected<void, binarysub::Error> {
    if (User) {
      StructEvidenceMemo.erase(User.get());
    }
    return onVariableNestedBoundRewritten(User, OldBound, NewBound,
                                          EnqueueMerge);
  };
  Context.onVariableMerged = [this](const binarysub::MergeEvent &Event) {
    if (Event.from) {
      StructEvidenceMemo.erase(Event.from.get());
    }
    if (Event.into) {
      StructEvidenceMemo.erase(Event.into.get());
    }
    if (Event.origin == binarysub::MergeOrigin::SameLevelVarVarHook) {
      ++LocalSubtypeReplaceBoundMergeEvents;
    } else if (Event.origin == binarysub::MergeOrigin::BoundEvidenceRescan) {
      ++LocalSubtypeAuxiliaryMergeEvents;
    }
    // NOTDEC_MERGE_AUDIT: log every variable merge with the IR values behind
    // both sides.  Answers "which pair of program values did this merge put in
    // one type variable", including solver-driven merges that never go through
    // a frontend policy (see microsub2/logs 68/69).
    //   =1 / =stderr / any other value  stderr only (historical behaviour)
    //   =eventlog                       the binarysub event sink, source=merge
    //   =both                           both
    //   =0 / =off                       disabled
    const MergeAuditMode AuditMode = mergeAuditMode();
    if (AuditMode != MergeAuditMode::Off) {
      auto DescribeValues = [this](const SimpleType &Ty) {
        std::string Values;
        if (Ty != nullptr) {
          if (auto It = V2N.rev().find(Ty); It != V2N.rev().end()) {
            for (std::size_t I = 0; I < It->second.size() && I < 8; ++I) {
              if (I != 0) {
                Values += ", ";
              }
              Values += toStableString(It->second[I]);
            }
            if (It->second.size() > 8) {
              Values += ", +" + std::to_string(It->second.size() - 8);
            }
          }
        }
        return Values;
      };
      auto DescribeOwner = [this](const SimpleType &Ty) {
        std::string Owner;
        if (Ty != nullptr) {
          if (auto *Function = getVariableOwningFunction(Ty)) {
            Owner = Function->getName().str();
          }
        }
        return Owner;
      };
      auto Describe = [&](const SimpleType &Ty) {
        std::string Text =
            Ty ? binarysub::debug_string(Ty) : std::string("<null>");
        if (Text.size() > 160) {
          Text.resize(160);
          Text += "...";
        }
        const std::string Owner = DescribeOwner(Ty);
        if (!Owner.empty()) {
          Text += " owner=" + Owner;
        }
        return Text + " values=[" + DescribeValues(Ty) + "]";
      };
      if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                       "big-class")) {
        auto Root = binarysub::resolve_variable(Event.into);
        auto *VS = Root ? Root->getAsVariableState() : nullptr;
        if (VS != nullptr && VS->upperBounds.size() >= 1000) {
          // Values whose resolved root is this class: these are the IR values
          // that were merged into it, so they map straight back to the source.
          std::vector<ExtValuePtr> Members;
          for (const auto &Ent : V2N.rev()) {
            if (binarysub::resolve_variable(Ent.first).get() == Root.get()) {
              Members.insert(Members.end(), Ent.second.begin(), Ent.second.end());
            }
          }
          // One event per class; the per-value detail is folded into extra and
          // capped, the overflow is marked "+N".
          constexpr std::size_t MemberCap = 60;
          std::string Extra = "ub=" + std::to_string(VS->upperBounds.size()) +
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
          binarysub::event_log(binarysub::EventSource::Frontend, "big-class",
                               Root, nullptr, Extra);
        }
      }
      if (AuditMode != MergeAuditMode::EventLog) {
        // origin= is the new name; reason= is kept as the legacy alias while
        // existing analysis scripts migrate.
        llvm::errs() << "[merge-audit] origin="
                     << std::string(binarysub::merge_origin_name(Event.origin))
                     << " reason="
                     << std::string(
                            binarysub::merge_origin_legacy_name(Event.origin))
                     << " from=" << Describe(Event.from)
                     << " into=" << Describe(Event.into) << "\n";
      }
      if (AuditMode != MergeAuditMode::Stderr) {
        // The sink already carries both ids and their full type text; the
        // extra column adds the IR values behind them and the owners.
        std::string Extra =
            "origin=" +
            std::string(binarysub::merge_origin_name(Event.origin)) +
            " reason=" +
            std::string(binarysub::merge_origin_legacy_name(Event.origin));
        Extra += " from_values=[" + DescribeValues(Event.from) + "]";
        Extra += " into_values=[" + DescribeValues(Event.into) + "]";
        const std::string FromOwner = DescribeOwner(Event.from);
        const std::string IntoOwner = DescribeOwner(Event.into);
        if (!FromOwner.empty()) {
          Extra += " from_owner=" + FromOwner;
        }
        if (!IntoOwner.empty()) {
          Extra += " into_owner=" + IntoOwner;
        }
        // The merge already happened, so resolve_variable() would map both
        // sides to the survivor.  Log the pre-merge ids instead.
        auto PreMergeId = [](const SimpleType &Ty) -> long {
          auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
          return Var != nullptr ? static_cast<long>(Var->id) : -1;
        };
        binarysub::event_log_with_identity(
            binarysub::EventSource::Merge, "merge", PreMergeId(Event.from),
            PreMergeId(Event.into), Event.from, Event.into, Extra);
      }
    }
    if (MergeEval) {
      MergeEval->observeVariableMerged(Event);
    }
  };
  Context.stats =
      ConstraintDiagEnabled ? &CurrentConstraintStats : nullptr;
  return HasHook;
}

bool ConstraintsGenerator::tryMergeVariablesForPolicy(
    llvm::StringRef Policy, SimpleType From, SimpleType Into,
    const std::string &TraceDetail,
    std::vector<StructFieldFollowupMergeCandidate> &FollowupSink) {
  From = binarysub::resolve_variable(From);
  Into = binarysub::resolve_variable(Into);
  auto *FromVar = From ? From->getAsVariableState() : nullptr;
  auto *IntoVar = Into ? Into->getAsVariableState() : nullptr;
  if (FromVar == nullptr || IntoVar == nullptr || From.get() == Into.get()) {
    return false;
  }
  if (FromVar->level != IntoVar->level || FromVar->size != IntoVar->size) {
    return false;
  }
  binarysub::ConstraintContext Context;
  binarysub::ConstraintContext *ContextPtr =
      configureConstraintContext(Context) ? &Context : nullptr;
  // PNDiff unifications are deferred: they are not part of the SimpleType
  // transaction, so applying them before a speculative merge is known to
  // survive leaves the PNDiff graph claiming merges that the rollback undid
  // (the transactional call-slot path defers them the same way, in
  // Effects.PNDiffUnifies).  They are applied once, after the surviving try.
  std::vector<std::pair<SimpleType, SimpleType>> PNDiffUnifies;
  auto MergeObserver = [&](const SimpleType &Lhs, const SimpleType &Rhs) {
    PNDiffUnifies.push_back({Lhs, Rhs});
  };
  PNDiffUnifies.push_back({From, Into});
  // NOTDEC_NO_INT_STRUCT_COEXIST=no-store-load: a merge boundary has its own
  // transaction, so a merge that lets an integer view and a structured view
  // coexist can be rolled back and redone with the store->load coupling
  // suppressed -- without moving the checkpoint to the whole constraint call.
  // The value bookkeeping below runs only for the surviving attempt.
  const bool MergeLocalRetry =
      binarysub::intStructCoexistPolicy() ==
      binarysub::IntStructCoexistPolicy::LocalRetry;
  // 20261010-157：策略合并的 frame 守卫复用同一个事务边界。整次策略合并尝试
  // 在事务里执行；只要尝试过程中出现 frame 与其它节点的合并（显式或递归），
  // 就整体回滚并按“未合并”返回。不做新事务、不嵌套。
  const bool FrameGuard = FrameNoPolicyMerge && ContextPtr != nullptr;
  bool FrameRefused = false;
  binarysub::expected<void, binarysub::Error> Result;
  if ((MergeLocalRetry || FrameGuard) && ContextPtr != nullptr) {
    bool Coexist = false;
    if (MergeLocalRetry) {
      Context.onIntStructCoexist = [&Coexist](const SimpleType &,
                                              const SimpleType &) {
        Coexist = true;
      };
    }
    Context.stats = &CurrentConstraintStats;
    if (FrameGuard) {
      Context.validateVariableMerge =
          [this, &FrameRefused](const binarysub::MergeEvent &Event)
          -> binarysub::expected<void, binarysub::Error> {
        if (isFrameCrossMerge(Event)) {
          FrameRefused = true;
          return binarysub::unexpected<binarysub::Error>(
              binarysub::Error::make("frame policy merge refused"));
        }
        return binarysub::expected<void, binarysub::Error>{};
      };
    }
    binarysub::SimpleTypeTransaction Tx;
    Result = binarysub::merge_variable_into(From, Into, MergeObserver,
                                            ContextPtr);
    if (FrameRefused) {
      Tx.rollback();
      ++FramePolicyMergesRefused;
      emitTypeRecoveryTrace("[merge-policy:" + Policy.str() +
                            ":frame-refused] from=" +
                            binarysub::debug_string(From) + " into=" +
                            binarysub::debug_string(Into) +
                            " detail=" + TraceDetail);
      return false;
    }
    if (Result && Coexist) {
      Tx.rollback();
      ++MergeLocalConflicts;
      ++MergeLocalRetries;
      // The merged variables are restored by the rollback; redo the same merge
      // with the store->load coupling suppressed for this attempt.
      Context.suppressStoreToLoad = true;
      Result = binarysub::merge_variable_into(From, Into, MergeObserver,
                                              &Context);
    } else {
      Tx.commit();
    }
  } else {
    Result = binarysub::merge_variable_into(From, Into, MergeObserver,
                                            ContextPtr);
  }
  if (!Result) {
    emitTypeRecoveryTrace("[merge-policy:" + Policy.str() +
                          ":skip] from=" + binarysub::debug_string(From) +
                          " into=" + binarysub::debug_string(Into) +
                          " reason=" + Result.error().msg +
                          " detail=" + TraceDetail);
    return false;
  }
  for (const auto &[Lhs, Rhs] : PNDiffUnifies) {
    maybeUnifyPNDiffTypeVariablePair(Lhs, Rhs);
  }

  std::vector<std::pair<SimpleType, std::vector<ExtValuePtr>>> RootsToMove;
  for (const auto &Ent : V2N.rev()) {
    auto Root = binarysub::resolve_variable(Ent.first);
    if (Root && Root.get() == From.get()) {
      RootsToMove.push_back({Ent.first, Ent.second});
    }
  }
  std::vector<ExtValuePtr> MovedValues;
  for (const auto &[_, Values] : RootsToMove) {
    MovedValues.insert(MovedValues.end(), Values.begin(), Values.end());
  }

  emitMergeTrace(Policy, From, Into, MovedValues);
  if (MergeEval) {
    MergeEval->observeValueMapMerge(From, Into, MovedValues);
  }
  for (const auto &[Root, _] : RootsToMove) {
    V2N.merge(Root, Into);
  }
  auto FieldFollowups =
      collectStructPtrFieldFollowupMergeCandidatesForMergedOwner(Into);
  FollowupSink.insert(FollowupSink.end(), FieldFollowups.begin(),
                      FieldFollowups.end());
  emitTypeRecoveryTrace("[merge-policy:" + Policy.str() +
                        "] from=" + binarysub::debug_string(From) +
                        " into=" + binarysub::debug_string(Into) +
                        " detail=" + TraceDetail);
  return true;
}

const ExtValuePtr *
ConstraintsGenerator::getVariableExternalValue(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->externalHandle == nullptr) {
    return nullptr;
  }
  return static_cast<const ExtValuePtr *>(Var->externalHandle);
}

void ConstraintsGenerator::attachExternalValueHandle(SimpleType Ty,
                                                     const ExtValuePtr &Val) {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->externalHandle != nullptr) {
    return;
  }
  Var->externalHandle = getPNIValue(Val);
}

static llvm::Function *getFunctionFromLLVMValue(llvm::Value *Value) {
  if (auto *Inst = llvm::dyn_cast_or_null<llvm::Instruction>(Value)) {
    return Inst->getFunction();
  }
  if (auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(Value)) {
    return Arg->getParent();
  }
  if (auto *BB = llvm::dyn_cast_or_null<llvm::BasicBlock>(Value)) {
    return BB->getParent();
  }
  return nullptr;
}

static llvm::Function *extValueFunctionFree(const ExtValuePtr &Val) {
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    return getFunctionFromLLVMValue(*V);
  }
  if (auto *Ret = std::get_if<ReturnValue>(&Val)) {
    return Ret->Func;
  }
  if (auto *C = std::get_if<UConstant>(&Val)) {
    return getFunctionFromLLVMValue(C->User);
  }
  if (auto *Stack = std::get_if<StackObject>(&Val)) {
    return Stack->Allocator != nullptr ? Stack->Allocator->getFunction()
                                       : nullptr;
  }
  return nullptr;
}

// Owner name for the event log's func= filter: the variable's external handle
// carries the IR value, so this does not need a generator instance.
static std::string resolveEventOwner(const SimpleType &Ty) {
  auto Root = binarysub::resolve_variable(Ty);
  auto *Var = Root ? Root->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->externalHandle == nullptr) {
    return {};
  }
  const auto &Val = *static_cast<const ExtValuePtr *>(Var->externalHandle);
  if (auto *Function = extValueFunctionFree(Val)) {
    return Function->getName().str();
  }
  return {};
}

llvm::Function *ConstraintsGenerator::getExtValueFunction(
    const ExtValuePtr &Val) const {
  return extValueFunctionFree(Val);
}


void ConstraintsGenerator::emitFunctionConstraintStats() const {
  std::map<llvm::Function *, std::pair<size_t, size_t>> NodesEdges;
  std::map<llvm::Function *, size_t> SelfRefs;
  std::map<llvm::Function *, size_t> MaxBounds;
  for (auto &Entry : V2N) {
    llvm::Function *F = getExtValueFunction(Entry.first);
    if (F == nullptr) {
      continue;
    }
    SimpleType Ty = binarysub::resolve_variable(Entry.second);
    auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
    if (Var == nullptr) {
      continue;
    }
    size_t Edges = Var->lowerBounds.size() + Var->upperBounds.size();
    auto &P = NodesEdges[F];
    ++P.first;
    P.second += Edges;
    size_t Self = 0;
    for (const auto &B : Var->lowerBounds) {
      if (binarysub::resolve_variable(B).get() == Ty.get()) {
        ++Self;
      }
    }
    for (const auto &B : Var->upperBounds) {
      if (binarysub::resolve_variable(B).get() == Ty.get()) {
        ++Self;
      }
    }
    SelfRefs[F] += Self;
    MaxBounds[F] = std::max(MaxBounds[F], Edges);
  }
  std::vector<std::pair<llvm::Function *, size_t>> Order;
  for (auto &E : NodesEdges) {
    Order.emplace_back(E.first, E.second.first);
  }
  std::sort(Order.begin(), Order.end(),
            [](const auto &A, const auto &B) { return A.second > B.second; });
  llvm::errs() << "Info: constraint stats for SCC " << Name
               << " (funcs=" << NodesEdges.size() << "):\n";
  for (auto &[F, Nodes] : Order) {
    auto &P = NodesEdges[F];
    llvm::errs() << "  func=" << F->getName() << " nodes=" << P.first
                 << " edges=" << P.second << " self_ref=" << SelfRefs[F]
                 << " max_bounds=" << MaxBounds[F] << "\n";
  }
}

static bool hasTypedPointerExternalValue(const ExtValuePtr &Val) {
  llvm::Type *Ty = nullptr;
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    Ty = *V == nullptr ? nullptr : (*V)->getType();
  } else if (auto *Ret = std::get_if<ReturnValue>(&Val)) {
    Ty = Ret->Func == nullptr ? nullptr : Ret->Func->getReturnType();
  } else if (auto *Stack = std::get_if<StackObject>(&Val)) {
    Ty = Stack->Allocator == nullptr ? nullptr : Stack->Allocator->getType();
  } else if (auto *Heap = std::get_if<HeapObject>(&Val)) {
    Ty = Heap->Allocator == nullptr ? nullptr : Heap->Allocator->getType();
  }
  return Ty != nullptr && (Ty->isPointerTy() || Ty->isFunctionTy());
}

// ---- Stack-region marking (experiment, see the header) -------------------
const llvm::AllocaInst *
ConstraintsGenerator::frameOwnerOfValue(const llvm::Value *V) const {
  if (V == nullptr) {
    return nullptr;
  }
  if (auto It = FrameOwnerCache.find(V); It != FrameOwnerCache.end()) {
    return It->second;
  }
  // The __microsub2_opaque_call_ADDR stubs this hook used to specialise no
  // longer exist: an arity-mismatched direct call is lifted as a real call
  // (missing arguments become poison, extra ones are dropped), so there is
  // no body-less call artifact left to share an object argument for.
  // A named stack variable is an object of its own: the lifter marks the GEP
  // that defines it (and only that GEP).  Passing "&local" to a function is a
  // correct transfer of that object, so a marked lvar must not be treated as
  // "the frame region".  NOTDEC_FRAME_MARK_INCLUDES_LVARS=1 restores the coarse
  // behaviour where every frame-derived value counts as the region itself.
  if (!FrameMarkIncludesLvars) {
    if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(V)) {
      if (Inst->getMetadata("microsub2.lvar.id") != nullptr) {
        FrameOwnerCache[V] = nullptr;
        return nullptr;
      }
    }
  }
  const llvm::AllocaInst *Owner = nullptr;
  if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(V)) {
    if (Alloca->getName().starts_with("frame")) {
      Owner = Alloca;
    }
  }
  if (Owner == nullptr) {
    const llvm::Value *Base = nullptr;
    auto TransparentBase = [](unsigned Opcode,
                              const llvm::Value *Op0) -> const llvm::Value * {
      if (Op0 == nullptr) {
        return nullptr;
      }
      if (Opcode == llvm::Instruction::BitCast ||
          Opcode == llvm::Instruction::PtrToInt ||
          Opcode == llvm::Instruction::IntToPtr ||
          Opcode == llvm::Instruction::AddrSpaceCast ||
          Opcode == llvm::Instruction::GetElementPtr) {
        return Op0;
      }
      return nullptr;
    };
    if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(V)) {
      Base = TransparentBase(Inst->getOpcode(),
                             Inst->getNumOperands() > 0 ? Inst->getOperand(0)
                                                        : nullptr);
    } else if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
      Base = TransparentBase(CE->getOpcode(),
                             CE->getNumOperands() > 0 ? CE->getOperand(0)
                                                      : nullptr);
    }
    if (Base != nullptr) {
      Owner = frameOwnerOfValue(Base);
    }
  }
  FrameOwnerCache[V] = Owner;
  return Owner;
}

ConstraintsGenerator::AddressOrigin
ConstraintsGenerator::addressOriginOfValue(const llvm::Value *V) const {
  if (V == nullptr) {
    return AddressOrigin::Unknown;
  }
  if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(V)) {
    if (Inst->getMetadata("microsub2.lvar.id") != nullptr) {
      return AddressOrigin::Object;
    }
  }
  if (auto *Alloca = llvm::dyn_cast<llvm::AllocaInst>(V)) {
    return Alloca->getName().starts_with("frame") ? AddressOrigin::Frame
                                                  : AddressOrigin::Object;
  }
  if (llvm::isa<llvm::GlobalValue>(V) || llvm::isa<llvm::Argument>(V) ||
      llvm::isa<llvm::Function>(V)) {
    return AddressOrigin::Object;
  }
  const llvm::Value *Base = nullptr;
  auto TransparentBase = [](unsigned Opcode,
                            const llvm::Value *Op0) -> const llvm::Value * {
    if (Op0 == nullptr) {
      return nullptr;
    }
    if (Opcode == llvm::Instruction::BitCast ||
        Opcode == llvm::Instruction::PtrToInt ||
        Opcode == llvm::Instruction::IntToPtr ||
        Opcode == llvm::Instruction::AddrSpaceCast ||
        Opcode == llvm::Instruction::GetElementPtr) {
      return Op0;
    }
    return nullptr;
  };
  if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(V)) {
    Base = TransparentBase(Inst->getOpcode(),
                           Inst->getNumOperands() > 0 ? Inst->getOperand(0)
                                                      : nullptr);
  } else if (auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(V)) {
    Base = TransparentBase(CE->getOpcode(),
                           CE->getNumOperands() > 0 ? CE->getOperand(0)
                                                    : nullptr);
  }
  if (Base == nullptr) {
    return AddressOrigin::Unknown;
  }
  return addressOriginOfValue(Base);
}

std::optional<std::set<const llvm::AllocaInst *>>
ConstraintsGenerator::frameOwnersOfNode(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  if (Ty == nullptr) {
    return std::nullopt;
  }
  const auto &Rev = V2N.rev();
  auto It = Rev.find(Ty);
  if (It == Rev.end()) {
    return std::nullopt;
  }
  std::set<const llvm::AllocaInst *> Owners;
  for (const auto &Val : It->second) {
    const llvm::Value *V = extValueAsValue(Val);
    if (V == nullptr) {
      continue;
    }
    if (const auto *Owner = frameOwnerOfValue(V)) {
      Owners.insert(Owner);
      continue;
    }
    // Relaxed classification: a value whose address cannot be attributed to a
    // known object makes the whole node "unknown", so it can neither count as
    // provably-non-frame nor introduce an owner.
    if (FrameVetoKnownObjectOnly &&
        addressOriginOfValue(V) == AddressOrigin::Unknown) {
      return std::nullopt;
    }
  }
  return Owners;
}

// Diagnostic (event stream, site "frame-veto"): the two nodes that a veto
// would block, with the values behind each side and which of them is the
// frame-derived one.  Answers "which merge was refused, and was it a bad value
// poisoning an otherwise legitimate merge".
static bool frameVetoDiagEnabled() {
  return binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                      "frame-veto");
}

void ConstraintsGenerator::dumpFrameVetoSide(const char *Tag,
                                             SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  std::string Extra = std::string("stage=") + Tag + " owners=";
  auto Owners = frameOwnersOfNode(Ty);
  if (!Owners.has_value()) {
    Extra += "unknown";
  } else if (Owners->empty()) {
    Extra += "none";
  } else {
    for (const auto *Alloca : *Owners) {
      Extra += Alloca->getName().str() + ",";
    }
  }
  Extra += " values=";
  const auto &Rev = V2N.rev();
  auto It = Ty != nullptr ? Rev.find(Ty) : Rev.end();
  std::size_t Shown = 0;
  if (It != Rev.end()) {
    for (const auto &Val : It->second) {
      if (Shown >= 6) {
        Extra += " +" + std::to_string(It->second.size() - Shown);
        break;
      }
      const llvm::Value *V = extValueAsValue(Val);
      Extra += toStableString(Val);
      if (V != nullptr && frameOwnerOfValue(V) != nullptr) {
        Extra += "(FRAME)";
      }
      Extra += " ";
      ++Shown;
    }
  }
  binarysub::event_log(binarysub::EventSource::Frontend, "frame-veto", Ty,
                       nullptr, Extra);
}

bool ConstraintsGenerator::frameMergeVeto(SimpleType LHS, SimpleType RHS,
                                          const char **Why) const {
  if (!FrameNoNonFrameMerge && !FrameNoCrossFunctionMerge) {
    return false;
  }
  const bool Diag = frameVetoDiagEnabled();
  if (Diag) {
    dumpFrameVetoSide("try-LHS", LHS);
    dumpFrameVetoSide("try-RHS", RHS);
  }
  auto Left = frameOwnersOfNode(LHS);
  auto Right = frameOwnersOfNode(RHS);
  return frameMergeVetoWithOwners(Left, Right, Why, LHS, RHS);
}

// 20261010-157：策略合并的 frame 守卫判据。事件两侧恰好一侧是 frame 派生
// 时返回 true；没有值记录的节点按“非 frame”处理。
bool ConstraintsGenerator::isFrameCrossMerge(
    const binarysub::MergeEvent &Event) const {
  ++FramePolicyMergeAttempts;
  auto IsFrame = [this](const SimpleType &Ty) {
    auto Owners = frameOwnersOfNode(Ty);
    return Owners.has_value() && !Owners->empty();
  };
  return IsFrame(Event.from) != IsFrame(Event.into);
}

// 20261013-159: "provably addresses a stack region" for one solver node.
bool ConstraintsGenerator::isFrameDerivedNode(SimpleType Ty) const {
  auto Owners = frameOwnersOfNode(Ty);
  return Owners.has_value() && !Owners->empty();
}

// 20261013-159 诊断：前端每装一条与 frame 派生节点相关的约束就打印一次，
// 带上被访问的 IR 指令，用来看“frame 与参数之间的关系是谁装的”。
void ConstraintsGenerator::traceFrameRelatedEdge(const char *Site,
                                                 SimpleType LHS,
                                                 SimpleType RHS) const {
  auto *LV = LHS ? LHS->getAsVariableState() : nullptr;
  auto *RV = RHS ? RHS->getAsVariableState() : nullptr;
  if (LV == nullptr && RV == nullptr) {
    return;
  }
  const bool LFrame = LV != nullptr && isFrameDerivedNode(LHS);
  const bool RFrame = RV != nullptr && isFrameDerivedNode(RHS);
  if (!LFrame && !RFrame) {
    return;
  }
  ++FrameEdgeTraces;
  if (FrameEdgeStderr) {
    auto Short = [](SimpleType T) {
      std::string S = T ? binarysub::debug_string(T) : std::string("<null>");
      if (S.size() > 70) {
        S.resize(70);
      }
      return S;
    };
    llvm::errs() << "[frame-edge] site=" << Site
                 << " ir_derived=" << (InsideIRVisit ? 1 : 0) << " lvl="
                 << (LV != nullptr ? LV->level : RV->level)
                 << " frame-side=" << (LFrame ? "L" : "R") << " lhs=vs#"
                 << (LV != nullptr ? LV->id : 0) << "(" << Short(LHS)
                 << ") rhs=vs#" << (RV != nullptr ? RV->id : 0) << "("
                 << Short(RHS) << ") inst=";
    if (CurrentVisitedInstruction != nullptr) {
      CurrentVisitedInstruction->print(llvm::errs());
    } else {
      llvm::errs() << "<none>";
    }
    llvm::errs() << "\n";
    if (FrameEdgeTraceBacktrace) {
      void *Frames[32];
      const int Count = backtrace(Frames, 32);
      backtrace_symbols_fd(Frames, Count, 2);
    }
  }
  if (FrameEdgeSink) {
    std::string Inst = "<none>";
    if (CurrentVisitedInstruction != nullptr) {
      std::string Text;
      llvm::raw_string_ostream OS(Text);
      CurrentVisitedInstruction->print(OS);
      OS.flush();
      Inst = Text;
    }
    std::string Extra =
        "ir_derived=" + std::to_string(InsideIRVisit ? 1 : 0) + " lvl=" +
        std::to_string(LV != nullptr ? LV->level : RV->level) +
        " frame_side=" + (LFrame ? "L" : "R") + " inst=" + Inst;
    binarysub::event_log(binarysub::EventSource::Frame, "frame-edge", LHS, RHS,
                         Extra);
  }
}

bool ConstraintsGenerator::frameMergeVetoWithOwners(
    const std::optional<std::set<const llvm::AllocaInst *>> &Left,
    const std::optional<std::set<const llvm::AllocaInst *>> &Right,
    const char **Why, SimpleType LHS, SimpleType RHS) const {
  if (!FrameNoNonFrameMerge && !FrameNoCrossFunctionMerge) {
    return false;
  }
  const bool Diag = frameVetoDiagEnabled();
  if (FrameNoNonFrameMerge) {
    const bool LeftFrame = Left && !Left->empty();
    const bool RightFrame = Right && !Right->empty();
    if ((LeftFrame && Right.has_value() && !RightFrame) ||
        (RightFrame && Left.has_value() && !LeftFrame)) {
      ++FrameVetoNonFrame;
      if (Diag) {
        binarysub::event_log(binarysub::EventSource::Frontend, "frame-veto",
                             LHS, RHS,
                             "decision=veto reason=frame-region-vs-non-frame-region");
      }
      if (Why != nullptr) {
        *Why = "frame-region-vs-non-frame-region";
      }
      return true;
    }
    // Diagnostic only: one side is a stack region and the other side has no
    // value bookkeeping at all, so the rule above cannot tell whether it is an
    // unrelated object.  Counts how often the guard stays silent for that
    // reason; see microsub2/logs/20260930-65-record-merge-frame-veto-explained.md.
    if ((LeftFrame && !Right.has_value()) ||
        (RightFrame && !Left.has_value())) {
      ++FrameVetoUnknownSide;
    }
  }
  if (FrameNoCrossFunctionMerge && Left && Right && !Left->empty() &&
      !Right->empty() && *Left != *Right) {
    ++FrameVetoCrossFunction;
    if (Why != nullptr) {
      *Why = "frame-regions-of-different-functions";
    }
    return true;
  }
  return false;
}

void ConstraintsGenerator::attachSharedNodeOwner(SimpleType Ty,
                                                const ExtValuePtr &Val) {
  attachExternalValueHandle(Ty, Val);
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
    auto *Owner = getVariableOwningFunction(Ty);
    llvm::errs() << "[poly-mono-owner] shared node owned by "
                 << (Owner != nullptr ? Owner->getName().str()
                                      : std::string("<none>"))
                 << "\n";
  }
}

void ConstraintsGenerator::collectSharedNodeSiblings(SimpleType Shared,
                                                     llvm::Value *Actual) {
  if (Shared == nullptr || Actual == nullptr) {
    return;
  }
  const llvm::Value *Base = llvm::getUnderlyingObject(Actual);
  // Derive the owning function directly: this value may be a constant (e.g.
  // &default_tuning), and ExtValuePtr requires a user for canonicalization.
  llvm::Function *Caller = nullptr;
  if (auto *I = llvm::dyn_cast<llvm::Instruction>(Actual)) {
    Caller = const_cast<llvm::Function *>(I->getFunction());
  } else if (auto *A = llvm::dyn_cast<llvm::Argument>(Actual)) {
    Caller = A->getParent();
  }
  if (Base == nullptr || Caller == nullptr) {
    return;
  }
  std::size_t Collected = 0;
  std::size_t SameObject = 0;
  std::size_t Cands = 0;
  std::size_t NoNode = 0;
  std::size_t GateRejected = 0;
  for (auto &BB : *Caller) {
    for (auto &I : BB) {
      auto *Call = llvm::dyn_cast<llvm::CallBase>(&I);
      if (Call == nullptr) {
        continue;
      }
      for (unsigned Arg = 0; Arg < Call->arg_size(); ++Arg) {
        llvm::Value *Operand = Call->getArgOperand(Arg);
        if (llvm::getUnderlyingObject(Operand) != Base) {
          continue;
        }
        ++SameObject;
        SimpleType Other = getNodeOrNull(getExtValuePtr(Operand, Call, Arg));
        if (Other == nullptr) {
          ++NoNode;
          continue;
        }
        Other = binarysub::resolve_variable(Other);
        if (Other == nullptr || Other.get() == Shared.get()) {
          continue;
        }
        ++Cands;
        // Reuse the policy's own gate: same level, same size, struct-pointer
        // evidence on both sides, and both variables owned by this caller.
        auto ShouldMerge = shouldMergeSameFunctionStructPtrSubtype(Shared, Other);
        if (!ShouldMerge || !ShouldMerge.value()) {
          ++GateRejected;
          continue;
        }
        // Two same-level variable nodes connected in both directions end up in
        // one merge class (see addRemapType), which is what carries the members
        // only the other call paths of the object touch.
        addSubtype(Shared, Other);
        addSubtype(Other, Shared);
        ++Collected;
      }
    }
  }
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
    llvm::errs() << "[poly-mono-collect] " << Caller->getName()
                 << " base=" << Base << " same_object_operands=" << SameObject
                 << " no_node=" << NoNode << " candidates=" << Cands
                 << " gate_rejected=" << GateRejected
                 << " collected=" << Collected << "\n";
  }
}

llvm::Function *
ConstraintsGenerator::getVariableOwningFunction(SimpleType Ty) const {
  const auto *Val = getVariableExternalValue(Ty);
  if (Val == nullptr) {
    return nullptr;
  }
  return getExtValueFunction(*Val);
}

binarysub::expected<bool, binarysub::Error>
ConstraintsGenerator::shouldMergeSameFunctionStructPtrSubtype(
    SimpleType LHS, SimpleType RHS) const {
  ++LocalSubtypeHookChecks;
  LHS = binarysub::resolve_variable(LHS);
  RHS = binarysub::resolve_variable(RHS);
  auto *LHSVar = LHS ? LHS->getAsVariableState() : nullptr;
  auto *RHSVar = RHS ? RHS->getAsVariableState() : nullptr;
  if (LHSVar == nullptr || RHSVar == nullptr || LHS.get() == RHS.get()) {
    return false;
  }
  if (LHSVar->level != RHSVar->level || LHSVar->size != RHSVar->size) {
    return false;
  }
  if (frameMergeVeto(LHS, RHS)) {
    return false;
  }
  ++LocalSubtypeBasicCandidates;

  // 20261010-155 隐式子类型消融（只对 SCC0/lvl==0 生效）：数据流关系本身
  // 就是合并判据。同 level/同 size 且两端 owner 都在本 generator 的 SCC
  // 集合内就合并，不再要求同函数，也不再要求 pointer-like / struct 证据。
  // 没有 owner 的节点（全局、实例化摘要副本、常量）保持 baseline 的
  // 子类型路径。frame veto 与 level/size 检查仍然在上方生效。开关关闭时
  // 这一分支不执行，下面的路径与顺序与 baseline 完全一致。
  if (implicitSubtypeAblationActive()) {
    auto *AblationLHSFunc = getVariableOwningFunction(LHS);
    auto *AblationRHSFunc = getVariableOwningFunction(RHS);
    if (AblationLHSFunc == nullptr || AblationRHSFunc == nullptr ||
        SCCs.count(AblationLHSFunc) == 0 ||
        SCCs.count(AblationRHSFunc) == 0) {
      return false;
    }
    ++LocalSubtypeAccepted;
    return true;
  }

  if (LocalSubtypeMode != LocalSubtypeMergeMode::AllLocal &&
      LHSVar->size != PointerSize) {
    return false;
  }
  // Most variable edges connect values owned by different functions. Reject
  // those before walking record fields, which can be large after propagation.
  auto *LHSFunc = getVariableOwningFunction(LHS);
  auto *RHSFunc = getVariableOwningFunction(RHS);
  if (LHSFunc == nullptr || RHSFunc == nullptr || LHSFunc != RHSFunc) {
    return false;
  }
  ++LocalSubtypeSameFunctionCandidates;
  // 20261021-195 experiment aid: see mergeVetoValuePatterns().
  {
    const bool LVeto = mergeVetoValueMatch(LHS);
    const bool RVeto = mergeVetoValueMatch(RHS);
    if (mergeVetoNeedsBothSides() ? (LVeto && RVeto) : (LVeto || RVeto)) {
      ++MergeVetoValueRefused;
      return false;
    }
  }
  // 20261021-187: per-function merge-policy scope (NOTDEC_MERGE_SCOPE_*).
  // The pair is already known to share this function, so the function name is
  // the whole match key.  "skip" refuses the same-fn-struct-ptr merge (the
  // same-level-varvar-hook / bound-evidence-rescan entry); "strict" forces the round-one evidence gate on it even when
  // NOTDEC_TWO_ROUND_MERGE=0.
  const bool ScopeMatched =
      mergeScopeMatchesFunction(LHSFunc, MergeScopePolicy::LocalSubtype);
  if (ScopeMatched && mergeScopeSkipFor(MergeScopePolicy::LocalSubtype)) {
    ++MergeScopeSkips;
    if (mergeFunctionScopeConfig().Diag) {
      // Log 195: the pair alone is not enough to tell a legitimate sharing from
      // an implicit-+0 view, so print the IR values each side stands for.
      auto Values = [this](SimpleType Ty) {
        std::string Out;
        const auto &Rev = V2N.rev();
        auto It = Ty != nullptr ? Rev.find(Ty) : Rev.end();
        if (It == Rev.end()) {
          return std::string("<none>");
        }
        std::size_t N = 0;
        for (const auto &Val : It->second) {
          if (N++ >= 4) {
            Out += ",+";
            break;
          }
          if (!Out.empty()) {
            Out += ",";
          }
          Out += toStableString(Val);
        }
        return Out;
      };
      // NOTDEC_MERGE_SCOPE_DIAG_FIELDS=1 adds the raw field labels (including
      // dynamic strides and negative offsets) of both sides: the pair whose
      // union breaks array recovery shows up here as two different anchors.
      auto Fields = [this](SimpleType Ty) {
        std::string Out;
        auto *Var = Ty ? binarysub::resolve_variable(Ty)->getAsVariableState()
                       : nullptr;
        if (Var == nullptr) {
          return std::string("<none>");
        }
        std::set<std::string> Names;
        auto Collect = [&](const std::vector<SimpleType> &Bounds) {
          for (const auto &Bound : Bounds) {
            auto Resolved = binarysub::resolve_variable(Bound);
            auto *Mem = Resolved ? Resolved->getAsTMemObject() : nullptr;
            if (Mem == nullptr) {
              continue;
            }
            for (const auto &[FieldName, FieldTy] : Mem->fields) {
              Names.insert(FieldName);
            }
          }
        };
        Collect(Var->lowerBounds);
        Collect(Var->upperBounds);
        std::size_t N = 0;
        for (const auto &Name : Names) {
          if (N++ >= 8) {
            Out += ",...";
            break;
          }
          if (!Out.empty()) {
            Out += ",";
          }
          Out += Name;
        }
        return Out.empty() ? std::string("<none>") : Out;
      };
      llvm::errs() << "[merge-scope] skip policy=local-subtype func="
                   << LHSFunc->getName() << " lhs=vs#" << LHSVar->id << "=["
                   << Values(LHS) << "] rhs=vs#" << RHSVar->id << "=["
                   << Values(RHS) << "]";
      if (binarysub::env_flag("NOTDEC_MERGE_SCOPE_DIAG_FIELDS")) {
        llvm::errs() << " lhs.fields={" << Fields(LHS) << "} rhs.fields={"
                     << Fields(RHS) << "}";
      }
      llvm::errs() << "\n";
    }
    return false;
  }
  const bool ScopeStrict =
      ScopeMatched && mergeScopeStrictFor(MergeScopePolicy::LocalSubtype);
  // 20261017-160：同函数这一维的零点。同函数、同 level、同 size 的对一律不
  // 走这条合并路径，有向边照旧由 constrain 加上（调用方在钩子返回 false 时
  // 落回"加 lower/upper bound"）。只作用于这条策略路径：求解器的 reverse_edge
  // 合并是"两个方向都已经有边"逼出来的等价，属于类型推理规则本身，不受影响。
  if (LocalSubtypeMode == LocalSubtypeMergeMode::None) {
    ++LocalSubtypeRefusedNoLocalMode;
    return false;
  }
  if (LocalSubtypeMode == LocalSubtypeMergeMode::AllLocal) {
    ++LocalSubtypeAccepted;
    return true;
  }
  if (!hasPointerLikeEvidence(LHS) || !hasPointerLikeEvidence(RHS)) {
    return false;
  }
  ++LocalSubtypePointerCandidates;
  if (LocalSubtypeMode == LocalSubtypeMergeMode::Pointer) {
    ++LocalSubtypeAccepted;
    return true;
  }
  if (!hasStructPointerEvidence(LHS) && !hasStructPointerEvidence(RHS)) {
    return false;
  }
  if (ScopeStrict) {
    ++MergeScopeStrictGates;
  }
  if (!roundOneMergeAllowed(LHS, RHS, ScopeStrict)) {
    if (ScopeStrict) {
      ++MergeScopeStrictRefused;
    }
    return false;
  }
  ++LocalSubtypeAccepted;
  return true;
}

binarysub::expected<void, binarysub::Error>
ConstraintsGenerator::queueLocalSubtypeMerges(
    SimpleType Var, const binarysub::EnqueueMergeFn &EnqueueMerge) const {
  Var = binarysub::resolve_variable(Var);
  auto *VarState = Var ? Var->getAsVariableState() : nullptr;
  if (VarState == nullptr) {
    return binarysub::expected<void, binarysub::Error>{};
  }

  // A node can get pointer/struct evidence after the variable-variable edge
  // was already processed. Scan direct variable neighbors only when the
  // caller has established that a relevant evidence transition occurred.
  auto TryQueue =
      [&](SimpleType Other) -> binarysub::expected<void, binarysub::Error> {
    // Diagnostic: NOTDEC_WATCH ids + site=hook traces which variable neighbour
    // the evidence-upgrade hook merges into which (reason policy_auxiliary).
    // The hook is called for a non-variable bound, but it scans both bound
    // vectors. Reject those entries before root resolution; only variable
    // neighbors can trigger the same-function merge policy.
    if (!Other || !Other->isVariableState()) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    Other = binarysub::resolve_variable(Other);
    auto *OtherState = Other ? Other->getAsVariableState() : nullptr;
    if (OtherState == nullptr || Other.get() == Var.get()) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    auto ShouldMerge = shouldMergeSameFunctionStructPtrSubtype(Var, Other);
    if (!ShouldMerge) {
      return binarysub::unexpected<binarysub::Error>(ShouldMerge.error());
    }
    if (binarysub::event_watch_enabled("hook") &&
        (binarysub::event_watch_matches(static_cast<long>(VarState->id)) ||
         binarysub::event_watch_matches(static_cast<long>(OtherState->id)))) {
      llvm::errs() << "[hook-watch] var=vs#" << VarState->id
                   << " other=vs#" << OtherState->id
                   << " gate=" << (ShouldMerge.value() ? 1 : 0) << "\n";
    }
    if (!ShouldMerge.value()) {
      return binarysub::expected<void, binarysub::Error>{};
    }

    auto From = VarState->id <= OtherState->id ? Other : Var;
    auto Into = VarState->id <= OtherState->id ? Var : Other;
    EnqueueMerge(From, Into);
    return binarysub::expected<void, binarysub::Error>{};
  };

  for (const auto &Lower : VarState->lowerBounds) {
    if (!Lower || !Lower->isVariableState()) {
      continue;
    }
    if (auto Result = TryQueue(Lower); !Result) {
      return Result;
    }
  }
  for (const auto &Upper : VarState->upperBounds) {
    if (!Upper || !Upper->isVariableState()) {
      continue;
    }
    if (auto Result = TryQueue(Upper); !Result) {
      return Result;
    }
  }
  return binarysub::expected<void, binarysub::Error>{};
}

bool ConstraintsGenerator::hasStructPointerEvidenceInBound(
    SimpleType Bound) const {
  Bound = binarysub::resolve_variable(Bound);
  auto *Mem = Bound ? Bound->getAsTMemObject() : nullptr;
  if (Mem == nullptr) {
    return false;
  }
  for (const auto &[FieldName, FieldTy] : Mem->fields) {
    auto Offset = parseConstantFieldOffset(FieldName);
    if (!Offset || *Offset < 4) {
      continue;
    }
    if (collectMaxDirectFieldAccessSizeBytes(FieldTy).has_value()) {
      return true;
    }
  }
  return false;
}

bool ConstraintsGenerator::hasPointerLikeEvidenceBeforeNonVarBound(
    SimpleType Ty, binarysub::BoundPolarity Polarity) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  if (const auto *Val = getVariableExternalValue(Ty)) {
    if (hasTypedPointerExternalValue(*Val)) {
      return true;
    }
  }

  auto IsPointerLikeBound = [](SimpleType Bound) {
    Bound = binarysub::resolve_variable(Bound);
    return Bound && (Bound->getAsTMemObject() != nullptr ||
                     Bound->getAsTFunction() != nullptr);
  };
  auto HasEvidence = [&](const std::vector<SimpleType> &Bounds,
                         bool SkipLast) {
    const auto Limit =
        SkipLast && !Bounds.empty() ? Bounds.size() - 1 : Bounds.size();
    for (std::size_t I = 0; I < Limit; ++I) {
      if (IsPointerLikeBound(Bounds[I])) {
        return true;
      }
    }
    return false;
  };
  return HasEvidence(Var->lowerBounds,
                     Polarity == binarysub::BoundPolarity::Lower) ||
         HasEvidence(Var->upperBounds,
                     Polarity == binarysub::BoundPolarity::Upper);
}

bool ConstraintsGenerator::hasStructPointerEvidenceBeforeNonVarBound(
    SimpleType Ty, binarysub::BoundPolarity Polarity) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  auto HasEvidence = [&](const std::vector<SimpleType> &Bounds,
                         bool SkipLast) {
    const auto Limit =
        SkipLast && !Bounds.empty() ? Bounds.size() - 1 : Bounds.size();
    for (std::size_t I = 0; I < Limit; ++I) {
      if (hasStructPointerEvidenceInBound(Bounds[I])) {
        return true;
      }
    }
    return false;
  };
  return HasEvidence(Var->lowerBounds,
                     Polarity == binarysub::BoundPolarity::Lower) ||
         HasEvidence(Var->upperBounds,
                     Polarity == binarysub::BoundPolarity::Upper);
}

binarysub::expected<void, binarysub::Error>
ConstraintsGenerator::onVariableNonVarBoundAdded(
    SimpleType Var, SimpleType Bound, binarysub::BoundPolarity Polarity,
    const binarysub::EnqueueMergeFn &EnqueueMerge) const {
  Var = binarysub::resolve_variable(Var);
  auto *VarState = Var ? Var->getAsVariableState() : nullptr;
  if (VarState == nullptr || VarState->size != PointerSize ||
      Bound == nullptr || Bound->isVariableState()) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  // Diagnostic: NOTDEC_WATCH ids + site=hook also prints the non-variable bound
  // that made this variable's evidence upgrade (the trigger of the merge).
  if (binarysub::event_watch_enabled("hook") &&
      binarysub::event_watch_matches(static_cast<long>(VarState->id))) {
    std::string Text = binarysub::debug_string(Bound);
    if (Text.size() > 160) {
      Text.resize(160);
    }
    llvm::errs() << "[hook-trigger] var=vs#" << VarState->id
                 << " polarity="
                 << (Polarity == binarysub::BoundPolarity::Upper ? "upper"
                                                                 : "lower")
                 << " bound=" << Text << "\n";
  }

  // all-local is an opt-in diagnostic mode whose trigger behavior is kept
  // unchanged. The evidence transition gate is only for the pointer policies.
  const bool BoundCanAddPointerEvidence =
      Bound->getAsTMemObject() != nullptr || Bound->getAsTFunction() != nullptr;
  if (LocalSubtypeMode == LocalSubtypeMergeMode::AllLocal) {
    if (!hasPointerLikeEvidence(Var)) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    return queueLocalSubtypeMerges(Var, EnqueueMerge);
  }
  if (!BoundCanAddPointerEvidence) {
    return binarysub::expected<void, binarysub::Error>{};
  }

  // The callback runs after the new bound was appended. Compare against the
  // preceding vector contents by ignoring its just-appended tail entry. This
  // keeps the gate transaction-safe without storing policy state on nodes.
  const bool HadPointerEvidence =
      hasPointerLikeEvidenceBeforeNonVarBound(Var, Polarity);
  const bool PointerEvidenceUpgraded = !HadPointerEvidence;
  if (LocalSubtypeMode == LocalSubtypeMergeMode::Pointer) {
    if (!PointerEvidenceUpgraded) {
      return binarysub::expected<void, binarysub::Error>{};
    }
    return queueLocalSubtypeMerges(Var, EnqueueMerge);
  }

  const bool HadStructEvidence =
      hasStructPointerEvidenceBeforeNonVarBound(Var, Polarity);
  const bool HasStructEvidence = hasStructPointerEvidence(Var);
  if (!PointerEvidenceUpgraded &&
      !(HasStructEvidence && !HadStructEvidence)) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  return queueLocalSubtypeMerges(Var, EnqueueMerge);
}

binarysub::expected<void, binarysub::Error>
ConstraintsGenerator::onVariableNestedBoundRewritten(
    SimpleType User, SimpleType OldBound, SimpleType NewBound,
    const binarysub::EnqueueMergeFn &EnqueueMerge) const {
  if (LocalSubtypeMode != LocalSubtypeMergeMode::StructPointer) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  User = binarysub::resolve_variable(User);
  auto *UserState = User ? User->getAsVariableState() : nullptr;
  if (UserState == nullptr || UserState->size != PointerSize) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  if (hasStructPointerEvidenceInBound(OldBound) ||
      !hasStructPointerEvidenceInBound(NewBound)) {
    return binarysub::expected<void, binarysub::Error>{};
  }
  return queueLocalSubtypeMerges(User, EnqueueMerge);
}

std::optional<std::vector<ConstraintsGenerator::StructFieldSlice>>
ConstraintsGenerator::collectOneLevelStructFieldSlices(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return std::nullopt;
  }

  std::map<uint64_t, uint64_t> MaxSizeByOffset;
  auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
    for (const auto &Bound : Bounds) {
      auto ResolvedBound = binarysub::resolve_variable(Bound);
      auto *Mem = ResolvedBound ? ResolvedBound->getAsTMemObject() : nullptr;
      if (Mem == nullptr) {
        continue;
      }
      for (const auto &[FieldName, FieldTy] : Mem->fields) {
        auto Offset = parseConstantFieldOffset(FieldName);
        if (!Offset || *Offset < 4) {
          continue;
        }
        auto ResolvedFieldTy = binarysub::resolve_variable(FieldTy);
        if (!ResolvedFieldTy) {
          continue;
        }
        auto SizeBytes =
            collectMaxDirectFieldAccessSizeBytes(ResolvedFieldTy);
        if (!SizeBytes) {
          continue;
        }
        auto &CurrentMax = MaxSizeByOffset[*Offset];
        CurrentMax = std::max(CurrentMax, *SizeBytes);
      }
    }
  };

  CollectBounds(Var->lowerBounds);
  CollectBounds(Var->upperBounds);
  if (MaxSizeByOffset.empty()) {
    return std::nullopt;
  }
  std::vector<StructFieldSlice> Slices;
  Slices.reserve(MaxSizeByOffset.size());
  for (const auto &[Offset, SizeBytes] : MaxSizeByOffset) {
    Slices.push_back(StructFieldSlice{.Offset = Offset, .SizeBytes = SizeBytes});
  }
  return Slices;
}

std::optional<uint64_t>
ConstraintsGenerator::collectMaxDirectFieldAccessSizeBytes(
    SimpleType FieldAddrTy) const {
  uint64_t MaxBits = 0;
  auto CollectAccessSize = [&](SimpleType Ty) {
    Ty = binarysub::resolve_variable(Ty);
    if (!Ty) {
      return;
    }
    auto Consider = [&](const binarysub::AccessType *Access) {
      if (Access == nullptr || Access->Size == 0 || Access->Size % 8 != 0) {
        return;
      }
      MaxBits = std::max<uint64_t>(MaxBits, Access->Size);
    };
    Consider(Ty->getAsPtrLoad());
    Consider(Ty->getAsPtrStore());
  };

  FieldAddrTy = binarysub::resolve_variable(FieldAddrTy);
  CollectAccessSize(FieldAddrTy);

  auto *Var = FieldAddrTy ? FieldAddrTy->getAsVariableState() : nullptr;
  if (Var != nullptr) {
    auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
      for (const auto &Bound : Bounds) {
        CollectAccessSize(Bound);
      }
    };
    CollectBounds(Var->lowerBounds);
    CollectBounds(Var->upperBounds);
  }

  if (MaxBits == 0) {
    return std::nullopt;
  }
  return MaxBits / 8;
}

std::vector<SimpleType>
ConstraintsGenerator::collectDirectStructPointerAccessTargets(
    SimpleType FieldAddrTy) const {
  std::vector<SimpleType> Targets;
  std::set<const binarysub::TypeNode *> Seen;

  auto ConsiderAccess = [&](const binarysub::AccessType *Access) {
    if (Access == nullptr || Access->Size != PointerSize) {
      return;
    }
    auto Target = binarysub::resolve_variable(Access->to);
    auto *TargetVar = Target ? Target->getAsVariableState() : nullptr;
    if (TargetVar == nullptr || TargetVar->size != PointerSize) {
      return;
    }
    if (!hasStructPointerEvidence(Target)) {
      return;
    }
    if (Seen.insert(Target.get()).second) {
      Targets.push_back(Target);
    }
  };

  auto CollectAccesses = [&](SimpleType Ty) {
    Ty = binarysub::resolve_variable(Ty);
    if (!Ty) {
      return;
    }
    ConsiderAccess(Ty->getAsPtrLoad());
    ConsiderAccess(Ty->getAsPtrStore());
  };

  FieldAddrTy = binarysub::resolve_variable(FieldAddrTy);
  CollectAccesses(FieldAddrTy);

  auto *Var = FieldAddrTy ? FieldAddrTy->getAsVariableState() : nullptr;
  if (Var != nullptr) {
    for (const auto &Bound : Var->lowerBounds) {
      CollectAccesses(Bound);
    }
    for (const auto &Bound : Var->upperBounds) {
      CollectAccesses(Bound);
    }
  }

  return Targets;
}

std::map<uint64_t, std::vector<SimpleType>>
ConstraintsGenerator::collectOneLevelStructPtrFieldTargetGroups(
    SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return {};
  }

  std::map<uint64_t, std::vector<SimpleType>> TargetsByOffset;
  auto CollectBounds = [&](const std::vector<SimpleType> &Bounds) {
    for (const auto &Bound : Bounds) {
      auto ResolvedBound = binarysub::resolve_variable(Bound);
      auto *Mem = ResolvedBound ? ResolvedBound->getAsTMemObject() : nullptr;
      if (Mem == nullptr) {
        continue;
      }
      for (const auto &[FieldName, FieldTy] : Mem->fields) {
        auto Offset = parseConstantFieldOffset(FieldName);
        if (!Offset || *Offset < 4) {
          continue;
        }
        auto Targets = collectDirectStructPointerAccessTargets(FieldTy);
        auto &Slot = TargetsByOffset[*Offset];
        for (const auto &Target : Targets) {
          auto Resolved = binarysub::resolve_variable(Target);
          if (!Resolved) {
            continue;
          }
          bool AlreadySeen =
              std::any_of(Slot.begin(), Slot.end(),
                          [&](const SimpleType &Existing) {
                            auto ExistingResolved =
                                binarysub::resolve_variable(Existing);
                            return ExistingResolved &&
                                   ExistingResolved.get() == Resolved.get();
                          });
          if (!AlreadySeen) {
            Slot.push_back(Resolved);
          }
        }
      }
    }
  };

  CollectBounds(Var->lowerBounds);
  CollectBounds(Var->upperBounds);
  for (auto &[_, Targets] : TargetsByOffset) {
    std::sort(Targets.begin(), Targets.end(),
              [](const SimpleType &LHS, const SimpleType &RHS) {
                auto L = binarysub::resolve_variable(LHS);
                auto R = binarysub::resolve_variable(RHS);
                auto *LV = L ? L->getAsVariableState() : nullptr;
                auto *RV = R ? R->getAsVariableState() : nullptr;
                if (LV != nullptr && RV != nullptr && LV->id != RV->id) {
                  return LV->id < RV->id;
                }
                return L.get() < R.get();
              });
  }
  return TargetsByOffset;
}

std::vector<ConstraintsGenerator::StructFieldFollowupMergeCandidate>
ConstraintsGenerator::collectStructPtrFieldFollowupMergeCandidatesForMergedOwner(
    SimpleType Owner) const {
  const bool MeasureSubphases =
      ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
  BottomUpPhaseStart CollectStart;
  if (MeasureSubphases) {
    CollectStart = startBottomUpPhase(/*Enabled=*/true);
  }
  std::vector<StructFieldFollowupMergeCandidate> Candidates;
  Owner = binarysub::resolve_variable(Owner);
  auto TargetGroups = collectOneLevelStructPtrFieldTargetGroups(Owner);
  std::set<std::tuple<const binarysub::TypeNode *,
                      const binarysub::TypeNode *, uint64_t>>
      Seen;

  for (const auto &[Offset, Targets] : TargetGroups) {
    if (Targets.size() < 2) {
      continue;
    }
    for (std::size_t I = 0; I < Targets.size(); ++I) {
      for (std::size_t J = I + 1; J < Targets.size(); ++J) {
        auto LHS = binarysub::resolve_variable(Targets[I]);
        auto RHS = binarysub::resolve_variable(Targets[J]);
        auto *LHSVar = LHS ? LHS->getAsVariableState() : nullptr;
        auto *RHSVar = RHS ? RHS->getAsVariableState() : nullptr;
        if (LHSVar == nullptr || RHSVar == nullptr || LHS.get() == RHS.get()) {
          continue;
        }
        if (LHSVar->level != RHSVar->level || LHSVar->size != RHSVar->size ||
            LHSVar->size != PointerSize) {
          continue;
        }
        if (!hasNonConflictingStructFieldSlices(LHS, RHS,
                                                /*RequireEvidence=*/true)) {
          continue;
        }

        auto FromTarget = LHSVar->id <= RHSVar->id ? RHS : LHS;
        auto IntoTarget = LHSVar->id <= RHSVar->id ? LHS : RHS;
        if (!Seen.insert({FromTarget.get(), IntoTarget.get(), Offset}).second) {
          continue;
        }
        Candidates.push_back(StructFieldFollowupMergeCandidate{
            .FromOwner = Owner,
            .IntoOwner = Owner,
            .Offset = Offset,
            .FromFieldTarget = FromTarget,
            .IntoFieldTarget = IntoTarget});
      }
    }
  }
  if (MeasureSubphases) {
    recordBottomUpSubphase(ActiveBottomUpTimingContext,
                           BottomUpSubstage::FieldFollowupCandidateCollect,
                           CollectStart, Candidates.size(),
                           ActiveBottomUpPostSummaryContext);
  }
  return Candidates;
}

std::size_t ConstraintsGenerator::applyStructPtrFieldFollowupMergePolicy() {
  std::size_t Merged = 0;
  // 20261021-187: per-function scope for field-followup.  The candidate carries the two
  // owner nodes; match either owner's function.
  const bool ScopeSkipFieldFollowup =
      mergeScopeSkipFor(MergeScopePolicy::FieldFollowup);
  while (true) {
    const bool MeasureSubphases =
        ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
    BottomUpPhaseStart ApplyStart;
    if (MeasureSubphases) {
      ApplyStart = startBottomUpPhase(/*Enabled=*/true);
    }
    bool Changed = false;
    std::set<std::tuple<const binarysub::TypeNode *,
                        const binarysub::TypeNode *, uint64_t>>
        Seen;
    // Follow-ups discovered by this pass's merges are collected here and
    // appended after the scan: the vector being iterated must not grow (that
    // reallocated it and left the loop reading freed candidates).  A successful
    // merge sets Changed, so the outer loop scans the new candidates next pass.
    std::vector<StructFieldFollowupMergeCandidate> NewCandidates;
    const std::size_t CandidateCount =
        StructFieldFollowupMergeCandidates.size();
    for (std::size_t CandidateIndex = 0; CandidateIndex < CandidateCount;
         ++CandidateIndex) {
      // Copy by value: the count is a snapshot of this pass, and the merge
      // below must not be able to invalidate the candidate being inspected.
      const StructFieldFollowupMergeCandidate Candidate =
          StructFieldFollowupMergeCandidates[CandidateIndex];
      auto FromTarget = binarysub::resolve_variable(Candidate.FromFieldTarget);
      auto IntoTarget = binarysub::resolve_variable(Candidate.IntoFieldTarget);
      auto *FromTargetVar =
          FromTarget ? FromTarget->getAsVariableState() : nullptr;
      auto *IntoTargetVar =
          IntoTarget ? IntoTarget->getAsVariableState() : nullptr;
      if (FromTargetVar == nullptr || IntoTargetVar == nullptr ||
          FromTarget.get() == IntoTarget.get()) {
        continue;
      }
      if (FromTargetVar->level != IntoTargetVar->level ||
          FromTargetVar->size != IntoTargetVar->size ||
          FromTargetVar->size != PointerSize) {
        continue;
      }
      if (!Seen.insert({FromTarget.get(), IntoTarget.get(), Candidate.Offset})
               .second) {
        continue;
      }
      if (ScopeSkipFieldFollowup &&
          (mergeScopeMatchesNode(Candidate.FromOwner,
                                 MergeScopePolicy::FieldFollowup) ||
           mergeScopeMatchesNode(Candidate.IntoOwner,
                                 MergeScopePolicy::FieldFollowup))) {
        ++MergeScopeSkips;
        continue;
      }
      if (!hasNonConflictingStructFieldSlices(FromTarget, IntoTarget,
                                              /*RequireEvidence=*/true)) {
        continue;
      }
      // The detail string is only consumed by the merge-policy trace; the apply
      // loop revisits every candidate after each successful merge, so rendering
      // two type graphs per visit is pure cost when no trace is being written.
      std::string Detail;
      if (TraceStream != nullptr) {
        Detail = "owner-from=";
        Detail += binarysub::debug_string(
            binarysub::resolve_variable(Candidate.FromOwner));
        Detail += " owner-into=";
        Detail += binarysub::debug_string(
            binarysub::resolve_variable(Candidate.IntoOwner));
        Detail += " offset=" + std::to_string(Candidate.Offset);
      }
      if (!tryMergeVariablesForPolicy("struct-field-followup", FromTarget,
                                      IntoTarget, Detail, NewCandidates)) {
        continue;
      }
      ++Merged;
      Changed = true;
      // Keep scanning instead of restarting from the first candidate after
      // every merge.  The candidate list of a large binary holds tens of
      // thousands of entries and the policy used to merge one pair per pass,
      // re-running the slice check and the resolution for every candidate each
      // time (measured on 520.omnetpp_r: 133M candidate visits for 7k merges).
      // Every visit resolves its two targets again, so a candidate whose
      // targets were just merged is skipped by the checks above, and the outer
      // while loop still repeats until a full pass merges nothing.  The
      // struct-ptr slot policy below uses the same shape for the same reason.
      continue;
    }
    StructFieldFollowupMergeCandidates.insert(
        StructFieldFollowupMergeCandidates.end(), NewCandidates.begin(),
        NewCandidates.end());
    if (MeasureSubphases) {
      recordBottomUpSubphase(ActiveBottomUpTimingContext,
                             BottomUpSubstage::FieldFollowupCandidateApply,
                             ApplyStart,
                             StructFieldFollowupMergeCandidates.size(),
                             ActiveBottomUpPostSummaryContext);
    }
    if (!Changed) {
      return Merged;
    }
  }
}

bool ConstraintsGenerator::hasNonConflictingStructFieldSlices(
    SimpleType LHS, SimpleType RHS, bool RequireEvidence) const {
  if (frameMergeVeto(LHS, RHS)) {
    return false;
  }
  return !explainStructFieldSliceCompatibilityFailure(LHS, RHS,
                                                      RequireEvidence)
              .has_value();
}

bool ConstraintsGenerator::roundOneMergeAllowed(SimpleType LHS,
                                                SimpleType RHS,
                                                bool Force) const {
  // Round two is the relaxation pass: never re-gate a deferred pair there.
  if (RoundTwoRecheck) {
    return true;
  }
  if (!Force && !TwoRoundMerge) {
    return true;
  }
  // Dynamic budget: once this generator has deferred N pairs, stop gating for
  // the rest of the run and let the remaining candidates take the single-round
  // policy.  The cost of the gate is the deferred set, not the binary size
  // (logs/20261027-01); the flag is permanent so later phases (the second
  // recheck and the field-followup merges) cannot refill the budget.  A
  // per-function split was tried and did not bound O2/csplit: its deferrals are
  // spread over many functions, so the total (not one function's count) is the
  // cost driver.
  if (!Force && TwoRoundBudgetExhausted) {
    return true;
  }
  if (!Force && TwoRoundDeferredBudget > 0 &&
      DeferredRoundOneMerges.size() >= TwoRoundDeferredBudget) {
    TwoRoundBudgetExhausted = true;
    TwoRoundBudgetExhaustedAt = DeferredRoundOneMerges.size();
    if (TwoRoundMergeDiag) {
      llvm::errs() << "[two-round] deferred-pair budget="
                   << TwoRoundDeferredBudget << " exhausted at "
                   << TwoRoundBudgetExhaustedAt
                   << " -> single-round policy for the rest\n";
    }
    return true;
  }
  auto Refuse = [&]() -> bool {
    deferRoundOneMergePair(LHS, RHS);
    return false;
  };
  LHS = binarysub::resolve_variable(LHS);
  RHS = binarysub::resolve_variable(RHS);
  auto Left = collectOneLevelStructFieldSlices(LHS);
  auto Right = collectOneLevelStructFieldSlices(RHS);
  if (!Left || !Right || Left->empty() || Right->empty()) {
    return Refuse();
  }
  auto L = *Left;
  auto R = *Right;
  std::sort(L.begin(), L.end());
  std::sort(R.begin(), R.end());
  // StructFieldSlice only defines operator<; compare with that ordering.
  auto SameSlice = [](const StructFieldSlice &A, const StructFieldSlice &B) {
    return !(A < B) && !(B < A);
  };
  if (L.size() != R.size() ||
      !std::equal(L.begin(), L.end(), R.begin(), SameSlice)) {
    return Refuse();
  }
  // Identical (offset,width) slices are not enough: two different objects can
  // share a layout.  Round one also requires the field targets to be the same
  // nodes, so only a merge whose evidence already agrees completely passes.
  auto LeftTargets = collectOneLevelStructPtrFieldTargetGroups(LHS);
  auto RightTargets = collectOneLevelStructPtrFieldTargetGroups(RHS);
  if (LeftTargets.size() != RightTargets.size()) {
    return Refuse();
  }
  for (const auto &[Offset, Targets] : LeftTargets) {
    auto It = RightTargets.find(Offset);
    if (It == RightTargets.end() || It->second.size() != Targets.size()) {
      return Refuse();
    }
    std::vector<const binarysub::TypeNode *> LeftNodes;
    std::vector<const binarysub::TypeNode *> RightNodes;
    for (const auto &Target : Targets) {
      LeftNodes.push_back(binarysub::resolve_variable(Target).get());
    }
    for (const auto &Target : It->second) {
      RightNodes.push_back(binarysub::resolve_variable(Target).get());
    }
    std::sort(LeftNodes.begin(), LeftNodes.end());
    std::sort(RightNodes.begin(), RightNodes.end());
    if (LeftNodes != RightNodes) {
      return Refuse();
    }
  }
  return true;
}

void ConstraintsGenerator::deferRoundOneMergePair(SimpleType LHS,
                                                  SimpleType RHS) const {
  ++RoundOneMergeRefused;
  // The list is walked once in round two; keep it bounded for pathological
  // inputs where almost every candidate is refused.
  constexpr std::size_t kMaxDeferredRoundOneMerges = 200000;
  if (DeferredRoundOneMerges.size() < kMaxDeferredRoundOneMerges) {
    DeferredRoundOneMerges.emplace_back(LHS, RHS);
  }
}

void ConstraintsGenerator::recheckDeferredRoundOneMerges() {
  if (DeferredRoundOneMerges.empty()) {
    return;
  }
  // NOTDEC_MERGE_SCOPE_MODE=strict forces the round-one gate for selected
  // functions even when the global two-round mode is off; those deferred pairs
  // still need the round-two relaxation once all evidence is in.
  const bool ScopeForcesRoundTwo =
      mergeScopeStrictFor(MergeScopePolicy::LocalSubtype) ||
      mergeScopeStrictFor(MergeScopePolicy::ReverseEdge);
  if (!TwoRoundMerge && !ScopeForcesRoundTwo) {
    return;
  }
  std::vector<std::pair<SimpleType, SimpleType>> Deferred;
  Deferred.swap(DeferredRoundOneMerges);
  std::size_t Accepted = 0;
  RoundTwoRecheck = true;
  for (const auto &[Left, Right] : Deferred) {
    auto LHS = binarysub::resolve_variable(Left);
    auto RHS = binarysub::resolve_variable(Right);
    auto *LHSVar = LHS ? LHS->getAsVariableState() : nullptr;
    auto *RHSVar = RHS ? RHS->getAsVariableState() : nullptr;
    if (LHSVar == nullptr || RHSVar == nullptr || LHS.get() == RHS.get()) {
      continue;
    }
    if (LHSVar->level != RHSVar->level || LHSVar->size != RHSVar->size) {
      continue;
    }
    ++RoundTwoMergeConsidered;
    if (!hasNonConflictingStructFieldSlices(LHS, RHS,
                                            /*RequireEvidence=*/true)) {
      continue;
    }
    auto From = LHSVar->id <= RHSVar->id ? RHS : LHS;
    auto Into = LHSVar->id <= RHSVar->id ? LHS : RHS;
    if (tryMergeVariablesForPolicy("two-round", From, Into,
                                   "round-one-deferred",
                                   StructFieldFollowupMergeCandidates)) {
      ++Accepted;
    }
  }
  RoundTwoRecheck = false;
  RoundTwoMergeAccepted += Accepted;
  if (TwoRoundMergeDiag) {
    llvm::errs() << "[two-round] refused-round-one=" << RoundOneMergeRefused
                 << " deferred=" << Deferred.size() << " accepted=" << Accepted
                 << " budget=" << TwoRoundDeferredBudget
                 << " budget-exhausted=" << (TwoRoundBudgetExhausted ? 1 : 0)
                 << "\n";
  }
}


static std::string formatStructFieldSlicesForTrace(
    const std::optional<std::vector<ConstraintsGenerator::StructFieldSlice>>
        &Slices) {
  if (!Slices) {
    return "<none>";
  }
  std::ostringstream OS;
  OS << "[";
  for (std::size_t I = 0; I < Slices->size(); ++I) {
    if (I != 0) {
      OS << ",";
    }
    OS << "@" << (*Slices)[I].Offset << ":" << (*Slices)[I].SizeBytes;
  }
  OS << "]";
  return OS.str();
}

// Experiment switch (NOTDEC_LAYOUT_OVERLAP_MODE): which struct-field slice
// overlaps veto a merge between two pointer roots.
//   0: every overlapping pair of different slices is a conflict.
//   1: only partially overlapping pairs (neither range contains the other);
//      nested access views of the same bytes are allowed through.
//   2: never veto on overlap; the HType layout organises the views later.
//      两个访问视图落在同一批字节上是对同一对象的证据，不足以把两个类型节点
//      分开；分开只会让两侧都变浅（常见结果是 void*）。但放行所有重叠会让同一
//      批字节上的不同解释合并成一个大 union（见 log 52 的 §50.1 O3/split）。
//   3: like 1, but only for call-argument slot groups (see the callers).
//   4 (default): like 3, but nesting is allowed only for a byte-granular
//      (1-byte) view.  全库 A/B（log 52 §50）里 mode 4 在汇总 F1、precision、
//      per-case 均值三项上都优于 mode 0/2。
static int layoutOverlapMode() {
  static const int Mode = [] {
    const char *Value = std::getenv("NOTDEC_LAYOUT_OVERLAP_MODE");
    return Value == nullptr ? 4 : std::atoi(Value);
  }();
  return Mode;
}

std::optional<std::string>
ConstraintsGenerator::explainStructFieldSliceCompatibilityFailure(
    SimpleType LHS, SimpleType RHS, bool RequireEvidence,
    int OverlapMode) const {
  int Mode = OverlapMode < 0 ? layoutOverlapMode() : OverlapMode;
  // 3 selects "relax only where the caller asked for it"; callers that did not
  // resolve it keep the strict rule.
  if (Mode == 3) {
    Mode = 0;
  }
  auto Left = collectOneLevelStructFieldSlices(LHS);
  auto Right = collectOneLevelStructFieldSlices(RHS);
  if (RequireEvidence && !Left && !Right) {
    return "missing-struct-evidence lhs=<none> rhs=<none>";
  }
  if (!Left || !Right) {
    return std::nullopt;
  }

  for (const auto &L : *Left) {
    for (const auto &R : *Right) {
      auto LEnd = L.Offset + L.SizeBytes;
      auto REnd = R.Offset + R.SizeBytes;
      bool Overlap = std::max(L.Offset, R.Offset) < std::min(LEnd, REnd);
      bool SameSlice = L.Offset == R.Offset && L.SizeBytes == R.SizeBytes;
      bool Nested = (L.Offset <= R.Offset && LEnd >= REnd) ||
                    (R.Offset <= L.Offset && REnd >= LEnd);
      bool Conflict = false;
      if (Overlap && !SameSlice) {
        switch (Mode) {
        case 2:
          Conflict = false;
          break;
        case 1:
          Conflict = !Nested;
          break;
        case 4:
          // Only a byte-granular view may sit inside a wider access; two wider
          // views that disagree about the same bytes stay a conflict.
          Conflict = !(Nested && std::min(L.SizeBytes, R.SizeBytes) == 1);
          break;
        default:
          Conflict = true;
          break;
        }
      }
      if (Conflict) {
        std::ostringstream OS;
        OS << "overlap-conflict lhs=@" << L.Offset << ":" << L.SizeBytes
           << " rhs=@" << R.Offset << ":" << R.SizeBytes
           << " lhs-slices=" << formatStructFieldSlicesForTrace(Left)
           << " rhs-slices=" << formatStructFieldSlicesForTrace(Right);
        return OS.str();
      }
    }
  }
  return std::nullopt;
}

bool ConstraintsGenerator::hasStructPointerEvidence(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }
  auto It = StructEvidenceMemo.find(Ty.get());
  if (It != StructEvidenceMemo.end()) {
    return It->second;
  }

  // This query only needs existence. Avoid constructing the complete offset map
  // used by layout conflict checks, especially for large propagated records.
  bool Result = false;
  for (const auto &Bound : Var->lowerBounds) {
    if (hasStructPointerEvidenceInBound(Bound)) {
      Result = true;
      break;
    }
  }
  if (!Result) {
    for (const auto &Bound : Var->upperBounds) {
      if (hasStructPointerEvidenceInBound(Bound)) {
        Result = true;
        break;
      }
    }
  }
  StructEvidenceMemo.emplace(Ty.get(), Result);
  return Result;
}

bool ConstraintsGenerator::hasPointerLikeEvidence(SimpleType Ty) const {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->size != PointerSize) {
    return false;
  }

  if (const auto *Val = getVariableExternalValue(Ty)) {
    if (hasTypedPointerExternalValue(*Val)) {
      return true;
    }
  }

  // Keep this shallow.  The same-function policy only needs to reject ordinary
  // pointer-sized integers; struct evidence is checked by the caller.
  auto IsPointerLikeBound = [](SimpleType Bound) {
    Bound = binarysub::resolve_variable(Bound);
    return Bound && (Bound->getAsTMemObject() != nullptr ||
                     Bound->getAsTFunction() != nullptr);
  };

  for (const auto &Lower : Var->lowerBounds) {
    if (IsPointerLikeBound(Lower)) {
      return true;
    }
  }
  for (const auto &Upper : Var->upperBounds) {
    if (IsPointerLikeBound(Upper)) {
      return true;
    }
  }
  return false;
}

static std::string
formatCallArgStructPtrMergeCandidateDetail(
    const ConstraintsGenerator::CallArgStructPtrMergeCandidate &Candidate) {
  std::string Detail = "call=";
  Detail += Candidate.Call ? toStableString(ExtValuePtr{Candidate.Call})
                           : "<unknown>";
  Detail += " target=";
  Detail += Candidate.Target && Candidate.Target->hasName()
                ? Candidate.Target->getName().str()
                : "<unknown>";
  Detail += " arg=" + std::to_string(Candidate.ArgIndex);
  return Detail;
}

static std::string formatSimpleTypeForTrace(SimpleType Ty) {
  Ty = binarysub::resolve_variable(Ty);
  return Ty ? binarysub::debug_string(Ty) : "<null>";
}

static std::string formatCallSlotRootSnapshot(ConstraintsGenerator &CG,
                                              SimpleType Ty) {
  Ty = binarysub::resolve_variable(Ty);
  auto *Var = Ty ? Ty->getAsVariableState() : nullptr;
  if (Var == nullptr) {
    return Ty ? binarysub::debug_string(Ty) : "<null>";
  }

  std::ostringstream OS;
  OS << "vs#" << Var->id << " level=" << Var->level
     << " size_bits=" << Var->size << " slices="
     << formatStructFieldSlicesForTrace(
            CG.collectOneLevelStructFieldSlices(Ty));
  return OS.str();
}

struct CallSlotMergeEntry {
  llvm::Function *Target = nullptr;
  std::string Slot;
  std::string Policy;
  SimpleType Actual = nullptr;
  SimpleType Formal = nullptr;
  std::string Detail;
  bool RequireStructEvidence = false;
};

struct CallSlotMergeGroup {
  llvm::Function *Target = nullptr;
  SimpleType Formal = nullptr;
  std::set<std::string> Slots;
  std::set<std::string> Policies;
  std::vector<CallSlotMergeEntry> Entries;
};

struct CallFunctionMergePlan {
  llvm::Function *Target = nullptr;
  std::size_t FirstEntryOrder = std::numeric_limits<std::size_t>::max();
  std::size_t FirstArgOrder = std::numeric_limits<std::size_t>::max();
  std::vector<CallSlotMergeGroup> Groups;
};

// Formal labels are collected before any function transaction starts. The raw
// node is kept so resolving it later follows committed merges and lets a later
// transaction see formal-slot identities inherited from earlier propagation.
struct CallFormalSlotLabel {
  SimpleType Formal = nullptr;
  std::string Label;
};

struct CallSlotMergeRoot {
  SimpleType Type = nullptr;
  // ReturnInst operands keep their historical unconditional equality with the
  // function-return root. Cross-call members only merge when the group has
  // struct evidence.
  bool MergeWithoutStructEvidence = false;
};

// A prepared group keeps the exact pre-transaction evidence used for both the
// decision and the debug file. RootActions is filled while the transaction runs
// but the snapshots themselves never change after the checkpoint starts.
struct PreparedCallSlotMergeGroup {
  CallSlotMergeGroup *Group = nullptr;
  std::vector<CallSlotMergeRoot> Roots;
  std::vector<std::string> EntrySnapshots;
  std::vector<std::string> RootSnapshots;
  std::vector<std::string> RootActions;
  std::string FormalSnapshot;
  bool HasStructEvidence = false;
  std::optional<std::string> Failure;
  std::optional<std::string> SkipReason;
};

struct PendingCallPolicyMerge {
  std::string Policy;
  SimpleType From = nullptr;
  SimpleType Into = nullptr;
  std::string Detail;
  std::vector<ExtValuePtr> MovedValues;
};

// PNDiff must be updated only after a transaction commits, but its value sets
// must be captured before SimpleType roots and V2N keys are changed.
struct PendingPNDiffUnify {
  SimpleType Lhs = nullptr;
  SimpleType Rhs = nullptr;
  std::vector<ExtValuePtr> LeftValues;
  std::vector<ExtValuePtr> RightValues;
};

struct PendingCallMergeEffects {
  std::vector<PendingCallPolicyMerge> PolicyMerges;
  std::vector<PendingPNDiffUnify> PNDiffUnifies;
  std::vector<std::string> MergeAttempts;
};

static std::string formatStringSet(const std::set<std::string> &Values) {
  std::string Out;
  for (const auto &Value : Values) {
    if (!Out.empty()) {
      Out += ",";
    }
    Out += Value;
  }
  return Out.empty() ? "<unknown>" : Out;
}

static std::string formatCallMergeTarget(const llvm::Function *Target) {
  return Target && Target->hasName() ? Target->getName().str() : "<unknown>";
}

// Check every slot before opening the transaction, then execute all parameter
// and return merges for one target function under one SimpleType checkpoint.
// A recursive failure rolls every already-processed slot back together.
static std::size_t applyTransactionalCallSlotMergePolicy(
    ConstraintsGenerator &CG, std::vector<CallSlotMergeEntry> Entries) {
  if (const char *OnlyFn = std::getenv("NOTDEC_FATNODE_FUNC")) {
    std::map<SimpleType, std::vector<ExtValuePtr>> ByRoot;
    for (const auto &Ent : CG.V2N.rev()) {
      auto Root = binarysub::resolve_variable(Ent.first);
      if (Root) {
        auto &V = ByRoot[Root];
        V.insert(V.end(), Ent.second.begin(), Ent.second.end());
      }
    }
    unsigned Printed = 0;
    for (const auto &[Root, Vals] : ByRoot) {
      bool Match = false;
      for (const auto &V : Vals) {
        llvm::Function *Owner = nullptr;
        if (auto *VP = std::get_if<llvm::Value *>(&V)) {
          if (auto *Inst = llvm::dyn_cast<llvm::Instruction>(*VP)) {
            Owner = Inst->getFunction();
          } else if (auto *Arg = llvm::dyn_cast<llvm::Argument>(*VP)) {
            Owner = Arg->getParent();
          }
        }
        if (Owner != nullptr && Owner->getName() == OnlyFn) {
          Match = true;
          break;
        }
      }
      if (!Match) {
        continue;
      }
      auto *VS = Root ? Root->getAsVariableState() : nullptr;
      llvm::errs() << "[fat-state] root=" << binarysub::debug_string(Root)
                   << " lb=" << (VS ? VS->lowerBounds.size() : 0)
                   << " ub=" << (VS ? VS->upperBounds.size() : 0)
                   << " members=" << Vals.size() << "\n";
      if (++Printed >= 4) {
        break;
      }
    }
  }
  if (diagEnabled("graph")) {
    binarysub::emit_type_graph_summary("pre-policy");
    llvm::errs() << "[graph-size] v2n=" << CG.V2N.rev().size()
                 << " decisions=" << CG.CallSlotMergeDecisions.size() << "\n";
    if (CG.AddressOffsetAtAccessOnly) {
      llvm::errs() << "[access-only] call_args=" << CG.AccessOnlyCallArgs
                   << "\n";
    }
  }
  const bool MeasureSubphases =
      CG.ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
  auto RecordSubphase = [&](BottomUpSubstage Stage,
                            const BottomUpPhaseStart &Start,
                            std::uint64_t WorkItems) {
    if (MeasureSubphases) {
      recordBottomUpSubphase(ActiveBottomUpTimingContext, Stage, Start,
                             WorkItems, ActiveBottomUpPostSummaryContext);
    }
  };
  BottomUpPhaseStart PlanStart;
  if (MeasureSubphases) {
    PlanStart = startBottomUpPhase(/*Enabled=*/true);
  }
  std::vector<CallFunctionMergePlan> Plans;
  std::map<llvm::Function *, std::size_t> TargetToPlan;
  // Index V2N values by their resolved root once per policy application.
  // The per-candidate scan below used to walk the whole reverse map for every
  // root, which made resolve_variable dominate tmux call-slot merge time when
  // one SCC produced many candidates over a large V2N. V2N itself does not
  // change inside this function (merges are transactional and committed only
  // through binarysub state), so the index stays valid for the whole call.
  // Debug switch: skip whole slot kinds (ret / arg), so the responsible class of
  // commits can be isolated.
  {
    const char *Raw = std::getenv("NOTDEC_SKIP_SLOT_MERGE_SLOTS");
    if (Raw != nullptr && *Raw != '\0') {
      bool SkipRet = false;
      bool SkipArg = false;
      llvm::SmallVector<llvm::StringRef, 8> Kinds;
      llvm::StringRef(Raw).split(Kinds, ',');
      for (llvm::StringRef Kind : Kinds) {
        Kind = Kind.trim();
        if (Kind == "ret") {
          SkipRet = true;
        }
        if (Kind == "arg") {
          SkipArg = true;
        }
      }
      Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                                   [&](const CallSlotMergeEntry &Entry) {
                                     const bool IsRet =
                                         Entry.Slot.rfind("ret", 0) == 0 ||
                                         Entry.Policy.find("return-slot") !=
                                             std::string::npos;
                                     const bool IsArg =
                                         Entry.Slot.rfind("arg", 0) == 0 ||
                                         Entry.Policy.find("call-arg-slot") !=
                                             std::string::npos;
                                     return (SkipRet && IsRet) ||
                                            (SkipArg && IsArg);
                                   }),
                    Entries.end());
    }
  }
  // External merge-strategy input.  Every candidate gets a stable key
  // (target|slot|call-site); NOTDEC_LOG_DIR + slot-merge-export.tsv dumps them
  // and NOTDEC_SLOT_MERGE_IMPORT=<path> reads "key<TAB>skip|apply" lines, so a
  // merge set can be edited and replayed without rebuilding.
  auto EntryKey = [](const CallSlotMergeEntry &E) {
    std::string K =
        (E.Target != nullptr && E.Target->hasName()) ? E.Target->getName().str()
                                                     : std::string("?");
    K += "|" + E.Slot + "|" + E.Detail;
    return K;
  };
  if (auto Path = binarysub::log_file_path("slot-merge-export.tsv")) {
    std::error_code EC;
    llvm::raw_fd_ostream Out(*Path, EC, llvm::sys::fs::OF_Append);
    if (!EC) {
      for (const auto &E : Entries) {
        Out << EntryKey(E) << "\tcandidate\t" << E.Policy << "\n";
      }
    }
  }
  if (const char *Path = std::getenv("NOTDEC_SLOT_MERGE_IMPORT")) {
    std::set<std::string> SkipKeys;
    std::set<std::string> ApplyKeys;
    bool HaveApply = false;
    if (auto Buf = llvm::MemoryBuffer::getFile(Path)) {
      llvm::SmallVector<llvm::StringRef, 2> Parts;
      for (llvm::StringRef Line : llvm::split((*Buf)->getBuffer(), '\n')) {
        Line = Line.trim();
        if (Line.empty() || Line.starts_with("#")) {
          continue;
        }
        Parts.clear();
        Line.split(Parts, '\t');
        if (Parts.size() < 2) {
          continue;
        }
        llvm::StringRef Action = Parts[1].trim();
        if (Action == "skip") {
          SkipKeys.insert(Parts[0].trim().str());
        } else if (Action == "apply") {
          ApplyKeys.insert(Parts[0].trim().str());
          HaveApply = true;
        }
      }
    }
    Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                                 [&](const CallSlotMergeEntry &E) {
                                   const std::string K = EntryKey(E);
                                   if (SkipKeys.count(K) != 0) {
                                     return true;
                                   }
                                   if (HaveApply && ApplyKeys.count(K) == 0) {
                                     return true;
                                   }
                                   return false;
                                 }),
                  Entries.end());
  }
  // Debug switch: skip the call-slot candidates of the listed target
  // functions (comma separated, matched with leading underscores stripped), so
  // a single responsible merge can be isolated.
  {
    const char *Raw = std::getenv("NOTDEC_SKIP_SLOT_MERGE_TARGETS");
    if (Raw != nullptr && *Raw != '\0') {
      llvm::SmallVector<llvm::StringRef, 16> Names;
      llvm::StringRef(Raw).split(Names, ',');
      Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                                   [&](const CallSlotMergeEntry &Entry) {
                                     if (Entry.Target == nullptr) {
                                       return false;
                                     }
                                     llvm::StringRef Target =
                                         Entry.Target->getName();
                                     while (!Target.empty() &&
                                            Target.front() == '_') {
                                       Target = Target.drop_front();
                                     }
                                     for (llvm::StringRef Name : Names) {
                                       if (Target == Name.trim()) {
                                         return true;
                                       }
                                     }
                                     return false;
                                   }),
                    Entries.end());
    }
  }
  // 20261021-187: per-function scope for call-slot.  Match either the callee (target)
  // or the caller of the actual value, so a bad formal/actual merge can be
  // isolated from whichever side triggers it.
  if (CG.mergeScopeSkipFor(ConstraintsGenerator::MergeScopePolicy::CallSlot)) {
    Entries.erase(std::remove_if(Entries.begin(), Entries.end(),
                                 [&](const CallSlotMergeEntry &Entry) {
                                   const bool Match =
                                       (CG.mergeScopeMatchesFunction(
                                            Entry.Target,
                                            ConstraintsGenerator::
                                                MergeScopePolicy::CallSlot) ||
                                        CG.mergeScopeMatchesNode(
                                            Entry.Actual,
                                            ConstraintsGenerator::
                                                MergeScopePolicy::CallSlot)) &&
                                       CG.mergeScopeSlotMatches(Entry.Slot);
                                   if (!Match) {
                                     return false;
                                   }
                                   ++CG.MergeScopeSkips;
                                   if (mergeFunctionScopeConfig().Diag) {
                                     llvm::errs()
                                         << "[merge-scope] skip policy=call-slot "
                                            "target="
                                         << formatCallMergeTarget(Entry.Target)
                                         << " slot=" << Entry.Slot << " "
                                         << Entry.Detail << "\n";
                                   }
                                   return true;
                                 }),
                  Entries.end());
  }
  {
    // NOTDEC_SLOT_MERGE_DIAG2: unset/0 = off, "eventlog" = sink only,
    // "both" = sink + stderr, anything else = stderr.
    const char *Diag2 = std::getenv("NOTDEC_SLOT_MERGE_DIAG2");
    const std::string Diag2Mode = Diag2 != nullptr ? Diag2 : "";
    const bool Diag2On =
        !Diag2Mode.empty() && Diag2Mode != "0" && Diag2Mode != "off";
    const bool Diag2Sink =
        Diag2On && (Diag2Mode == "eventlog" || Diag2Mode == "both");
    const bool Diag2Stderr = Diag2On && Diag2Mode != "eventlog";
    if (Diag2On) {
      for (const auto &Entry : Entries) {
        const std::string Target = formatCallMergeTarget(Entry.Target);
        if (Diag2Stderr) {
          llvm::errs() << "[slot-merge-entry] target=" << Target
                       << " policy=" << Entry.Policy << " " << Entry.Detail
                       << "\n";
        }
        if (Diag2Sink) {
          std::string Extra = "target=" + Target + " slot=" + Entry.Slot +
                              " policy=" + Entry.Policy +
                              " detail=" + Entry.Detail;
          binarysub::event_log(binarysub::EventSource::Slot, "slot-entry",
                               Entry.Actual, Entry.Formal, Extra);
        }
      }
    }
  }
  std::map<SimpleType, std::vector<ExtValuePtr>> ValuesByRoot;
  for (const auto &Ent : CG.V2N.rev()) {
    auto Root = binarysub::resolve_variable(Ent.first);
    if (Root) {
      auto &Values = ValuesByRoot[Root];
      Values.insert(Values.end(), Ent.second.begin(), Ent.second.end());
    }
  }

  for (std::size_t EntryOrder = 0; EntryOrder < Entries.size(); ++EntryOrder) {
    auto &Entry = Entries[EntryOrder];
    auto Formal = binarysub::resolve_variable(Entry.Formal);
    if (!Formal) {
      if (callSlotDecisionLoggingEnabled()) {
        CG.CallSlotMergeDecisions.push_back(
            ConstraintsGenerator::CallSlotMergeDecision{
                .Target = formatCallMergeTarget(Entry.Target),
                .Policy = Entry.Policy,
                .Decision = "precheck-skipped",
                .Reason = "null-formal",
                .Formal = "<null>",
                .Entries = {Entry.Detail + " actual=" +
                            formatCallSlotRootSnapshot(CG, Entry.Actual)},
                .Roots = {formatCallSlotRootSnapshot(CG, Entry.Actual) +
                          " action=skipped"}});
      }
      CG.emitTypeRecoveryTrace(
          "[merge-policy:" + Entry.Policy +
          ":group-skip] reason=null-formal detail=" + Entry.Detail);
      continue;
    }

    auto [PlanIt, NewPlan] =
        TargetToPlan.emplace(Entry.Target, Plans.size());
    if (NewPlan) {
      Plans.push_back(CallFunctionMergePlan{.Target = Entry.Target});
    }
    auto &Plan = Plans[PlanIt->second];
    Plan.FirstEntryOrder = std::min(Plan.FirstEntryOrder, EntryOrder);
    if (Entry.Slot.rfind("arg", 0) == 0) {
      Plan.FirstArgOrder = std::min(Plan.FirstArgOrder, EntryOrder);
    }
    auto GroupIt = std::find_if(
        Plan.Groups.begin(), Plan.Groups.end(), [&](const auto &Group) {
          return Group.Formal.get() == Formal.get();
        });
    if (GroupIt == Plan.Groups.end()) {
      Plan.Groups.push_back(
          CallSlotMergeGroup{.Target = Entry.Target, .Formal = Formal});
      GroupIt = std::prev(Plan.Groups.end());
    }
    GroupIt->Slots.insert(Entry.Slot);
    GroupIt->Policies.insert(Entry.Policy);
    GroupIt->Entries.push_back(std::move(Entry));
  }

  std::stable_sort(Plans.begin(), Plans.end(), [](const auto &LHS,
                                                  const auto &RHS) {
    const auto LHSOrder =
        LHS.FirstArgOrder == std::numeric_limits<std::size_t>::max()
            ? LHS.FirstEntryOrder
            : LHS.FirstArgOrder;
    const auto RHSOrder =
        RHS.FirstArgOrder == std::numeric_limits<std::size_t>::max()
            ? RHS.FirstEntryOrder
            : RHS.FirstArgOrder;
    return LHSOrder < RHSOrder;
  });

  // Preserve the old useful ordering where return slots were merged before
  // their values were consumed as another call's arguments. A producer plan
  // precedes a consumer when one of its return roots is the consumer's actual
  // argument root. Cycles keep their original stable order.
  std::vector<std::set<std::size_t>> Successors(Plans.size());
  std::vector<std::size_t> InDegree(Plans.size(), 0);
  for (std::size_t Producer = 0; Producer < Plans.size(); ++Producer) {
    std::set<const binarysub::TypeNode *> ReturnRoots;
    for (const auto &Group : Plans[Producer].Groups) {
      if (Group.Slots.count("ret") == 0) {
        continue;
      }
      ReturnRoots.insert(binarysub::resolve_variable(Group.Formal).get());
      for (const auto &Entry : Group.Entries) {
        ReturnRoots.insert(binarysub::resolve_variable(Entry.Actual).get());
      }
    }
    if (ReturnRoots.empty()) {
      continue;
    }
    for (std::size_t Consumer = 0; Consumer < Plans.size(); ++Consumer) {
      if (Producer == Consumer) {
        continue;
      }
      bool DependsOnProducer = false;
      for (const auto &Group : Plans[Consumer].Groups) {
        if (Group.Slots.empty() ||
            Group.Slots.begin()->rfind("arg", 0) != 0) {
          continue;
        }
        for (const auto &Entry : Group.Entries) {
          if (ReturnRoots.count(
                  binarysub::resolve_variable(Entry.Actual).get()) != 0) {
            DependsOnProducer = true;
            break;
          }
        }
        if (DependsOnProducer) {
          break;
        }
      }
      if (DependsOnProducer && Successors[Producer].insert(Consumer).second) {
        ++InDegree[Consumer];
      }
    }
  }
  std::set<std::size_t> Ready;
  for (std::size_t I = 0; I < Plans.size(); ++I) {
    if (InDegree[I] == 0) {
      Ready.insert(I);
    }
  }
  std::vector<CallFunctionMergePlan> OrderedPlans;
  OrderedPlans.reserve(Plans.size());
  std::vector<bool> Moved(Plans.size(), false);
  while (!Ready.empty()) {
    auto I = *Ready.begin();
    Ready.erase(Ready.begin());
    Moved[I] = true;
    OrderedPlans.push_back(std::move(Plans[I]));
    for (auto Successor : Successors[I]) {
      if (--InDegree[Successor] == 0) {
        Ready.insert(Successor);
      }
    }
  }
  for (std::size_t I = 0; I < Plans.size(); ++I) {
    if (!Moved[I]) {
      OrderedPlans.push_back(std::move(Plans[I]));
    }
  }
  Plans = std::move(OrderedPlans);
  RecordSubphase(BottomUpSubstage::CallInterfacePlan, PlanStart,
                 Entries.size());

  std::vector<CallFormalSlotLabel> FormalSlotLabels;
  for (const auto &Plan : Plans) {
    const auto TargetName = formatCallMergeTarget(Plan.Target);
    for (const auto &Group : Plan.Groups) {
      for (const auto &Slot : Group.Slots) {
        FormalSlotLabels.push_back(CallFormalSlotLabel{
            .Formal = Group.Formal, .Label = TargetName + "::" + Slot});
      }
    }
  }

  std::size_t TotalMerged = 0;
  for (auto &Plan : Plans) {
    const auto TransactionId = CG.NextCallMergeTransactionId++;
    const auto TargetName = formatCallMergeTarget(Plan.Target);
    std::vector<PreparedCallSlotMergeGroup> Prepared;
    Prepared.reserve(Plan.Groups.size());
    std::optional<std::string> PlanFailure;
    std::string FailureDecision = "precheck-skipped";
    BottomUpPhaseStart PrecheckStart;
    if (MeasureSubphases) {
      PrecheckStart = startBottomUpPhase(/*Enabled=*/true);
    }

    const bool LogCallSlotDecisions = callSlotDecisionLoggingEnabled();

    for (auto &Group : Plan.Groups) {
      PreparedCallSlotMergeGroup Item{.Group = &Group};
      auto Formal = binarysub::resolve_variable(Group.Formal);
      auto *FormalVar = Formal ? Formal->getAsVariableState() : nullptr;
      std::map<const binarysub::TypeNode *, std::size_t> RootToIndex;
      auto AddRoot = [&](SimpleType Ty, bool MergeWithoutStructEvidence) {
        Ty = binarysub::resolve_variable(Ty);
        if (!Ty) {
          return;
        }
        auto [It, Inserted] =
            RootToIndex.emplace(Ty.get(), Item.Roots.size());
        if (Inserted) {
          Item.Roots.push_back(CallSlotMergeRoot{
              .Type = Ty,
              .MergeWithoutStructEvidence = MergeWithoutStructEvidence});
        } else {
          Item.Roots[It->second].MergeWithoutStructEvidence |=
              MergeWithoutStructEvidence;
        }
      };
      AddRoot(Formal, /*MergeWithoutStructEvidence=*/true);
      for (const auto &Entry : Group.Entries) {
        AddRoot(Entry.Actual, !Entry.RequireStructEvidence);
        if (LogCallSlotDecisions) {
          Item.EntrySnapshots.push_back(
              Entry.Detail + " actual=" +
              formatCallSlotRootSnapshot(CG, Entry.Actual) +
              " require_struct_evidence=" +
              (Entry.RequireStructEvidence ? "true" : "false"));
        }
      }
      if (LogCallSlotDecisions) {
        for (const auto &Root : Item.Roots) {
          Item.RootSnapshots.push_back(
              formatCallSlotRootSnapshot(CG, Root.Type));
        }
      }
      Item.RootActions.resize(Item.Roots.size(), "pending");
      if (!Item.RootActions.empty()) {
        Item.RootActions.front() = "formal-anchor";
      }
      if (LogCallSlotDecisions) {
        Item.FormalSnapshot = formatCallSlotRootSnapshot(CG, Formal);
      }

      if (Group.Slots.size() > 1) {
        Item.Failure = "formal-root-already-shared-by-slots=" +
                       formatStringSet(Group.Slots);
        FailureDecision = "preexisting-alias";
      } else if (FormalVar == nullptr) {
        Item.Failure = "non-variable-formal";
      } else {
        for (const auto &Root : Item.Roots) {
          auto *Var = Root.Type->getAsVariableState();
          if (Var == nullptr) {
            Item.Failure = "non-variable-member";
            break;
          }
          if (Var->level != FormalVar->level || Var->size != FormalVar->size) {
            Item.Failure = "level-size-mismatch";
            break;
          }
        }
      }

      Item.HasStructEvidence =
          std::any_of(Item.Roots.begin(), Item.Roots.end(),
                      [&](const auto &Root) {
                        return CG.hasStructPointerEvidence(Root.Type);
                      });
      bool HasMemberAllowedWithoutEvidence = false;
      for (std::size_t I = 1; I < Item.Roots.size(); ++I) {
        HasMemberAllowedWithoutEvidence |=
            Item.Roots[I].MergeWithoutStructEvidence;
      }
      if (!Item.Failure && !Item.HasStructEvidence &&
          !HasMemberAllowedWithoutEvidence) {
        // Missing evidence is not a conflict. Keep this slot out of the plan,
        // while allowing other slots of the same function to run atomically.
        Item.SkipReason = "missing-struct-evidence";
      }
      // Mode 3 relaxes the overlap rule only for call-argument slots; return
      // slots keep the strict rule because a callee return view and an unrelated
      // caller usage legitimately disagree about the same bytes.
      int ItemOverlapMode = layoutOverlapMode();
      if (ItemOverlapMode == 3 || ItemOverlapMode == 4) {
        ItemOverlapMode = Group.Policies.count("call-arg-slot-group") != 0
                              ? ItemOverlapMode
                              : 0;
      }
      // frameOwnersOfNode walks every value of a node, so compute it once per
      // root instead of once per pair (the pair loop is O(roots^2)).  With the
      // veto diagnostic on, keep the per-pair call so its dump stays complete.
      std::vector<std::optional<std::set<const llvm::AllocaInst *>>> RootOwners;
      const bool PrecomputeRootOwners = !frameVetoDiagEnabled();
      if (PrecomputeRootOwners) {
        RootOwners.reserve(Item.Roots.size());
        for (const auto &Root : Item.Roots) {
          RootOwners.push_back(CG.frameOwnersOfNode(Root.Type));
        }
      }
      for (std::size_t I = 0; !Item.Failure && I < Item.Roots.size(); ++I) {
        for (std::size_t J = I + 1; J < Item.Roots.size(); ++J) {
          const bool Vetoed =
              PrecomputeRootOwners
                  ? CG.frameMergeVetoWithOwners(
                        RootOwners[I], RootOwners[J], nullptr,
                        Item.Roots[I].Type, Item.Roots[J].Type)
                  : CG.frameMergeVeto(Item.Roots[I].Type, Item.Roots[J].Type);
          if (Vetoed) {
            Item.Failure = "frame-region-conflict";
            break;
          }
          if (auto Conflict = CG.explainStructFieldSliceCompatibilityFailure(
                  Item.Roots[I].Type, Item.Roots[J].Type,
                  /*RequireEvidence=*/false, ItemOverlapMode)) {
            Item.Failure = *Conflict;
            break;
          }
        }
      }
      if (Item.Failure && !PlanFailure) {
        PlanFailure = *Item.Failure;
      }
      Prepared.push_back(std::move(Item));
    }

    // A value can legitimately be both a formal argument and a return operand.
    // Only report a preexisting alias when two distinct pre-transaction nodes
    // already resolve to the same root; the transaction cannot undo that merge.
    for (std::size_t I = 0; !PlanFailure && I < Prepared.size(); ++I) {
      for (std::size_t J = I + 1; J < Prepared.size(); ++J) {
        if (Prepared[I].Group->Slots == Prepared[J].Group->Slots) {
          continue;
        }
        auto HasMergedAlias = [](SimpleType Actual, SimpleType Formal) {
          if (!Actual || !Formal || Actual.get() == Formal.get()) {
            return false;
          }
          return binarysub::resolve_variable(Actual).get() ==
                 binarysub::resolve_variable(Formal).get();
        };
        for (const auto &LeftEntry : Prepared[I].Group->Entries) {
          for (const auto &RightEntry : Prepared[J].Group->Entries) {
            if (!HasMergedAlias(LeftEntry.Actual, RightEntry.Formal) &&
                !HasMergedAlias(RightEntry.Actual, LeftEntry.Formal)) {
              continue;
            }
            PlanFailure = "preexisting-alias slots=" +
                          formatStringSet(Prepared[I].Group->Slots) + "," +
                          formatStringSet(Prepared[J].Group->Slots);
            FailureDecision = "preexisting-alias";
            break;
          }
          if (PlanFailure) {
            break;
          }
        }
      }
    }

    RecordSubphase(BottomUpSubstage::CallInterfacePrecheck, PrecheckStart,
                   Prepared.size());

    auto RecordDecisions = [&](llvm::StringRef Decision,
                               llvm::StringRef Reason,
                               std::size_t TouchedNodes,
                               const std::vector<std::string> &MergeAttempts) {
      if (!LogCallSlotDecisions) {
        return;
      }
      for (auto &Item : Prepared) {
        std::vector<std::string> Roots = Item.RootSnapshots;
        for (std::size_t I = 0; I < Roots.size(); ++I) {
          Roots[I] += " action=" + Item.RootActions[I];
        }
        std::string ItemDecision = Decision.str();
        std::string ItemReason = Reason.str();
        std::size_t ItemTouchedNodes = TouchedNodes;
        std::vector<std::string> ItemMergeAttempts = MergeAttempts;
        if (Item.SkipReason &&
            (Decision == "committed" || Decision == "rolled-back")) {
          ItemDecision = "precheck-skipped";
          ItemReason = *Item.SkipReason;
          ItemTouchedNodes = 0;
          ItemMergeAttempts.clear();
        }
        CG.CallSlotMergeDecisions.push_back(
            ConstraintsGenerator::CallSlotMergeDecision{
                .TransactionId = TransactionId,
                .Target = TargetName,
                .Policy = formatStringSet(Item.Group->Policies),
                .Decision = std::move(ItemDecision),
                .Reason = std::move(ItemReason),
                .Formal = Item.FormalSnapshot,
                .TouchedNodes = ItemTouchedNodes,
                .Entries = Item.EntrySnapshots,
                .Roots = std::move(Roots),
                .RecursiveMerges = std::move(ItemMergeAttempts)});
      }
    };

    if (PlanFailure) {
      for (auto &Item : Prepared) {
        std::fill(Item.RootActions.begin(), Item.RootActions.end(), "skipped");
      }
      RecordDecisions(FailureDecision, *PlanFailure, 0, {});
      CG.emitTypeRecoveryTrace("[call-merge-tx:skip] id=" +
                               std::to_string(TransactionId) + " target=" +
                               TargetName + " reason=" + *PlanFailure);
      continue;
    }

    for (auto &Item : Prepared) {
      if (Item.SkipReason) {
        std::fill(Item.RootActions.begin(), Item.RootActions.end(),
                  "skipped-missing-struct-evidence");
      }
    }

    BottomUpPhaseStart TransactionStart;
    if (MeasureSubphases) {
      TransactionStart = startBottomUpPhase(/*Enabled=*/true);
    }
    PendingCallMergeEffects Effects;
    auto QueuePNDiffUnify = [&](const SimpleType &Lhs, const SimpleType &Rhs) {
      if (!CG.EnablePNDiffTypeVariableClosureUnification || !Lhs || !Rhs ||
          !Lhs->isVariableState() || !Rhs->isVariableState()) {
        return;
      }
      auto CollectValues = [&](const SimpleType &Ty) {
        std::vector<ExtValuePtr> Values;
        auto It = CG.V2N.rev().find(Ty);
        if (It != CG.V2N.rev().end()) {
          Values.assign(It->second.begin(), It->second.end());
        }
        return Values;
      };
      auto LeftValues = CollectValues(Lhs);
      auto RightValues = CollectValues(Rhs);
      if (LeftValues.empty() || RightValues.empty()) {
        return;
      }
      Effects.PNDiffUnifies.push_back(PendingPNDiffUnify{
          .Lhs = Lhs,
          .Rhs = Rhs,
          .LeftValues = std::move(LeftValues),
          .RightValues = std::move(RightValues)});
    };
    const std::size_t EvalCheckpoint =
        CG.MergeEval ? CG.MergeEval->badUnionCheckpoint() : 0;
    binarysub::SimpleTypeTransaction Transaction;
    CG.emitTypeRecoveryTrace("[call-merge-tx:begin] id=" +
                             std::to_string(TransactionId) + " target=" +
                             TargetName);

    // The active explicit pair lets a return operand that is literally another
    // formal slot merge as requested. If an earlier operation in this same
    // transaction redirects that operand to the other formal, the raw root no
    // longer matches and the cross-slot validator still rejects it.
    SimpleType ActiveExplicitFrom = nullptr;
    SimpleType ActiveExplicitInto = nullptr;

    // These sets never resolve their members again. They describe only the
    // roots which belonged to one prepared slot at transaction start, so a
    // merge performed by the transaction cannot manufacture a new exception.
    std::vector<std::set<const binarysub::TypeNode *>> PreparedGroupRoots;
    PreparedGroupRoots.reserve(Prepared.size());
    for (const auto &Item : Prepared) {
      auto &Roots = PreparedGroupRoots.emplace_back();
      for (const auto &Root : Item.Roots) {
        Roots.insert(Root.Type.get());
      }
    }

    auto FormalLabelsForRoot = [&](SimpleType Ty) {
      std::set<std::string> Labels;
      Ty = binarysub::resolve_variable(Ty);
      for (const auto &FormalLabel : FormalSlotLabels) {
        auto Formal = binarysub::resolve_variable(FormalLabel.Formal);
        if (Formal && Formal.get() == Ty.get()) {
          Labels.insert(FormalLabel.Label);
        }
      }
      return Labels;
    };

    auto SharePreparedGroup = [&](const SimpleType &From,
                                  const SimpleType &Into) {
      return std::any_of(PreparedGroupRoots.begin(), PreparedGroupRoots.end(),
                         [&](const auto &Roots) {
                           return Roots.count(From.get()) != 0 &&
                                  Roots.count(Into.get()) != 0;
                         });
    };

    // Mode of the slot group currently being applied; ValidateMerge runs for
    // the explicit merge and for every recursively queued one.
    int ActiveOverlapMode = 0;

    auto ValidateMerge = [&](const binarysub::MergeEvent &Event)
        -> binarysub::expected<void, binarysub::Error> {
      // 20261010-157：策略合并的 frame 守卫（复用本组事务整体回退）。
      if (CG.FrameNoPolicyMerge && CG.isFrameCrossMerge(Event)) {
        ++CG.FramePolicyMergesRefused;
        return binarysub::unexpected<binarysub::Error>(
            binarysub::Error::make("frame policy merge refused"));
      }
      auto From = binarysub::resolve_variable(Event.from);
      auto Into = binarysub::resolve_variable(Event.into);
      auto FromLabels = FormalLabelsForRoot(From);
      auto IntoLabels = FormalLabelsForRoot(Into);
      std::string Attempt =
          std::string(binarysub::merge_origin_name(Event.origin)) +
          " from=" + formatCallSlotRootSnapshot(CG, From) +
          " into=" + formatCallSlotRootSnapshot(CG, Into);
      Effects.MergeAttempts.push_back(Attempt);
      QueuePNDiffUnify(Event.from, Event.into);

      bool SharesSlot = false;
      for (const auto &Label : FromLabels) {
        SharesSlot |= IntoLabels.count(Label) != 0;
      }
      bool IsUnchangedPlannedExplicit =
          Event.origin == binarysub::MergeOrigin::HostMergeCall &&
          ActiveExplicitFrom && ActiveExplicitInto &&
          Event.from.get() == ActiveExplicitFrom.get() &&
          Event.into.get() == ActiveExplicitInto.get();
      bool IsPreparedGroupMerge = SharePreparedGroup(Event.from, Event.into);
      if (!IsUnchangedPlannedExplicit && !IsPreparedGroupMerge &&
          !FromLabels.empty() && !IntoLabels.empty() && !SharesSlot) {
        return binarysub::unexpected<binarysub::Error>(binarysub::Error::make(
            "recursive merge crosses formal slots: from=" +
            formatStringSet(FromLabels) + " into=" +
            formatStringSet(IntoLabels)));
      }
      if (CG.frameMergeVeto(From, Into)) {
        return binarysub::unexpected<binarysub::Error>(binarysub::Error::make(
            "frame-region merge veto: from=" +
            formatCallSlotRootSnapshot(CG, From) +
            " into=" + formatCallSlotRootSnapshot(CG, Into)));
      }
      if (auto Conflict = CG.explainStructFieldSliceCompatibilityFailure(
              From, Into, /*RequireEvidence=*/false, ActiveOverlapMode)) {
        return binarysub::unexpected<binarysub::Error>(binarysub::Error::make(
            "recursive layout conflict: " + *Conflict));
      }
      return binarysub::expected<void, binarysub::Error>{};
    };

    std::optional<std::string> RuntimeFailure;
    std::size_t PlanMerged = 0;
    for (auto &Item : Prepared) {
      if (Item.SkipReason) {
        continue;
      }
      auto Formal = binarysub::resolve_variable(Item.Group->Formal);
      std::string GroupDetail =
          "target=" + TargetName + " slots=" +
          formatStringSet(Item.Group->Slots) +
          " members=" + std::to_string(Item.Group->Entries.size());
      for (std::size_t I = 1; I < Item.Roots.size(); ++I) {
        if (!Item.HasStructEvidence &&
            !Item.Roots[I].MergeWithoutStructEvidence) {
          Item.RootActions[I] = "skipped-missing-struct-evidence";
          continue;
        }
        auto From = binarysub::resolve_variable(Item.Roots[I].Type);
        auto Into = binarysub::resolve_variable(Formal);
        if (!From || !Into || From.get() == Into.get()) {
          Item.RootActions[I] = "already-merged";
          continue;
        }

        ActiveExplicitFrom =
            From.get() == Item.Roots[I].Type.get() ? From : nullptr;
        ActiveExplicitInto = ActiveExplicitFrom ? Into : nullptr;

        PendingCallPolicyMerge Pending{
            .Policy = formatStringSet(Item.Group->Policies),
            .From = From,
            .Into = Into,
            .Detail = GroupDetail};
        if (auto It = ValuesByRoot.find(From); It != ValuesByRoot.end()) {
          Pending.MovedValues.insert(Pending.MovedValues.end(),
                                     It->second.begin(), It->second.end());
        }

        binarysub::ConstraintContext Context;
        CG.configureConstraintContext(Context);
        Context.validateVariableMerge = ValidateMerge;
        // Experiment switch: a shallow conflict normally makes the policy skip
        // that single auto-merge while the rest of the plan proceeds.  Inside a
        // transaction we turn such a skip into a rollback so the plan stays
        // atomic; NOTDEC_ALLOW_SHALLOW_MERGE_CONFLICT=1 restores the
        // non-transactional "skip this merge and continue" behaviour.
        Context.rejectShallowMergeConflict =
            !binarysub::env_flag("NOTDEC_ALLOW_SHALLOW_MERGE_CONFLICT");
        int RootOverlapMode = layoutOverlapMode();
        if (RootOverlapMode == 3 || RootOverlapMode == 4) {
          RootOverlapMode =
              Item.Group->Policies.count("call-arg-slot-group") != 0
                  ? RootOverlapMode
                  : 0;
        }
        ActiveOverlapMode = RootOverlapMode;
        auto Result = binarysub::merge_variable_into(
            From, Into,
            [&](const SimpleType &Lhs, const SimpleType &Rhs) {
              QueuePNDiffUnify(Lhs, Rhs);
            },
            &Context);
        ActiveExplicitFrom = nullptr;
        ActiveExplicitInto = nullptr;
        if (!Result) {
          RuntimeFailure = Result.error().msg;
          break;
        }
        Effects.PolicyMerges.push_back(std::move(Pending));
        Item.RootActions[I] = "merged-into-formal";
        ++PlanMerged;
      }
      if (RuntimeFailure) {
        break;
      }
    }

    if (RuntimeFailure) {
      Transaction.rollback();
      if (CG.MergeEval) {
        CG.MergeEval->rollbackBadUnions(EvalCheckpoint);
      }
      for (auto &Item : Prepared) {
        // This slot never participated in the transaction. Keep its action
        // consistent with the per-slot precheck-skipped decision below.
        if (Item.SkipReason) {
          continue;
        }
        for (auto &Action : Item.RootActions) {
          if (Action == "pending" || Action == "merged-into-formal" ||
              Action == "already-merged" || Action == "formal-anchor") {
            Action = "rolled-back";
          }
        }
      }
      RecordDecisions("rolled-back", *RuntimeFailure,
                      Transaction.touchedNodeCount(), Effects.MergeAttempts);
      CG.emitTypeRecoveryTrace("[call-merge-tx:rollback] id=" +
                               std::to_string(TransactionId) + " target=" +
                               TargetName + " touched=" +
                               std::to_string(Transaction.touchedNodeCount()) +
                               " reason=" + *RuntimeFailure);
      RecordSubphase(BottomUpSubstage::CallInterfaceTransaction,
                     TransactionStart, Plan.Groups.size());
      continue;
    }

    Transaction.commit();
    for (const auto &Pending : Effects.PNDiffUnifies) {
      CG.unifyPNDiffValueGroups(Pending.LeftValues, Pending.RightValues,
                               Pending.Lhs, Pending.Rhs);
    }
    for (const auto &Pending : Effects.PolicyMerges) {
      CG.emitMergeTrace(Pending.Policy, Pending.From, Pending.Into,
                        Pending.MovedValues);
      if (CG.MergeEval) {
        CG.MergeEval->observeValueMapMerge(Pending.From, Pending.Into,
                                           Pending.MovedValues);
      }
      CG.emitTypeRecoveryTrace("[merge-policy:" + Pending.Policy +
                               "] from=" +
                               binarysub::debug_string(Pending.From) +
                               " into=" +
                               binarysub::debug_string(Pending.Into) +
                               " detail=" + Pending.Detail);
    }

    // V2N is intentionally unchanged during speculation. Move every old key to
    // its final root only after PNDiff has consumed the original node identities.
    std::vector<std::pair<SimpleType, SimpleType>> V2NMerges;
    for (const auto &Ent : CG.V2N.rev()) {
      auto FinalRoot = binarysub::resolve_variable(Ent.first);
      if (FinalRoot && FinalRoot.get() != Ent.first.get()) {
        V2NMerges.push_back({Ent.first, FinalRoot});
      }
    }
    for (const auto &[From, Into] : V2NMerges) {
      CG.V2N.merge(From, Into);
    }
    for (const auto &Pending : Effects.PolicyMerges) {
      auto FinalRoot = binarysub::resolve_variable(Pending.Into);
      auto Followups =
          CG.collectStructPtrFieldFollowupMergeCandidatesForMergedOwner(
              FinalRoot);
      CG.StructFieldFollowupMergeCandidates.insert(
          CG.StructFieldFollowupMergeCandidates.end(), Followups.begin(),
          Followups.end());
    }

    for (auto &Item : Prepared) {
      for (auto &Action : Item.RootActions) {
        if (Action == "pending") {
          Action = "already-merged";
        }
      }
    }
    RecordDecisions("committed", "compatible-layouts",
                    Transaction.touchedNodeCount(), Effects.MergeAttempts);
    CG.emitTypeRecoveryTrace("[call-merge-tx:commit] id=" +
                             std::to_string(TransactionId) + " target=" +
                             TargetName + " touched=" +
                             std::to_string(Transaction.touchedNodeCount()));
    TotalMerged += PlanMerged;
    RecordSubphase(BottomUpSubstage::CallInterfaceTransaction,
                   TransactionStart, Plan.Groups.size());
  }
  return TotalMerged;
}

static std::string formatReturnValueMergeCandidateDetail(
    const ConstraintsGenerator::ReturnValueMergeCandidate &Candidate) {
  auto *Func = Candidate.Return ? Candidate.Return->getFunction() : nullptr;
  std::string Detail;
  if (Candidate.Call != nullptr) {
    Detail = "call=";
    Detail += toStableString(ExtValuePtr{Candidate.Call});
    Detail += " target=";
    Detail += Candidate.Target && Candidate.Target->hasName()
                  ? Candidate.Target->getName().str()
                  : "<unknown>";
  } else {
    Detail = "func=";
    Detail += Func && Func->hasName() ? Func->getName().str() : "<unknown>";
  }
  if (Candidate.Return != nullptr) {
    Detail += " ret=";
    Detail += toStableString(ExtValuePtr{Candidate.Return});
  }
  return Detail;
}

void ConstraintsGenerator::recordCallArgStructPtrMergeCandidate(
    llvm::CallBase &Call, llvm::Function &Target, unsigned ArgIndex,
    SimpleType ActualArg, SimpleType FormalArg) {
  CallArgStructPtrMergeCandidate Candidate{
      .Call = &Call,
      .Target = &Target,
      .ArgIndex = ArgIndex,
      .ActualArg = ActualArg,
      .FormalArg = FormalArg};
  if (ActualArg == nullptr || FormalArg == nullptr) {
    if (callSlotDecisionLoggingEnabled()) {
      CallSlotMergeDecisions.push_back(CallSlotMergeDecision{
          .Policy = "call-arg-slot-group",
          .Decision = "skipped",
          .Reason = "null-actual-or-formal",
          .Formal = formatCallSlotRootSnapshot(*this, FormalArg),
          .Entries = {formatCallArgStructPtrMergeCandidateDetail(Candidate) +
                      " actual=" +
                      formatCallSlotRootSnapshot(*this, ActualArg)},
          .Roots = {formatCallSlotRootSnapshot(*this, ActualArg) +
                    " action=skipped"}});
    }
    emitTypeRecoveryTrace(
        "[merge-policy:call-arg-struct-ptr:candidate-skip] " +
        formatCallArgStructPtrMergeCandidateDetail(Candidate) +
        " reason=null-actual-or-formal actual=" +
        formatSimpleTypeForTrace(ActualArg) +
        " formal=" + formatSimpleTypeForTrace(FormalArg));
    return;
  }
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG") &&
      !resolvePolymorphicPositionSpec(Target).empty()) {
    llvm::errs() << "[poly-mono-mergecand] target=" << Target.getName()
                 << " arg=" << ArgIndex
                 << " actual=" << binarysub::debug_string(ActualArg)
                 << " formal=" << binarysub::debug_string(FormalArg) << "\n";
  }
  CallArgStructPtrMergeCandidates.push_back(Candidate);
  emitTypeRecoveryTrace(
      "[merge-policy:call-arg-struct-ptr:candidate] " +
      formatCallArgStructPtrMergeCandidateDetail(Candidate) +
      " actual=" + formatSimpleTypeForTrace(ActualArg) +
      " formal=" + formatSimpleTypeForTrace(FormalArg));
}


// The structural function type of a value: the value itself when it is a
// function node, otherwise the first function bound of the variable that
// carries it (the summary root of a function is a variable at its SCC level).
const binarysub::TFunction *findStructuralFunctionType(const SimpleType &Ty,
                                                       unsigned Depth) {
  if (!Ty || Depth > 4) {
    return nullptr;
  }
  if (auto *Fn = Ty->getAsTFunction()) {
    return Fn;
  }
  auto *Var = Ty->getAsVariableState();
  if (Var == nullptr) {
    return nullptr;
  }
  for (const SimpleType &Bound : Var->lowerBounds) {
    if (auto *Fn = findStructuralFunctionType(Bound, Depth + 1)) {
      return Fn;
    }
  }
  for (const SimpleType &Bound : Var->upperBounds) {
    if (auto *Fn = findStructuralFunctionType(Bound, Depth + 1)) {
      return Fn;
    }
  }
  return nullptr;
}

// Sentinel position for the return value in the shared-position cache.
// One shared, level-fixed copy per (function, position, caller level).  The
// copy comes from binarysub::extrude, which also installs the one-way bridge
// to the callee's original formal; every call site at that level reuses the
// same node, so they all constrain one type there.
SimpleType sharedPositionType(const llvm::Function &F, unsigned Position,
                              const SimpleType &Original, bool IsReturn) {
  // One node per (function, position), always at the module level 0, so every
  // call site in the module - whatever level it lives at - constrains the same
  // type.  extrude returns the original node itself when it is already at or
  // below the requested level.
  static std::map<std::tuple<const llvm::Function *, unsigned, bool>, SimpleType>
      Cache;
  const auto Key = std::make_tuple(&F, Position, IsReturn);
  if (auto It = Cache.find(Key); It != Cache.end()) {
    return It->second;
  }
  // Simple-sub Fig. 7 + the level-violation rules: a type that is the TARGET
  // of a constraint (a formal parameter receiving the caller's actual, i.e.
  // the rhs of "actual <: formal") is extruded with pol=false, while a type
  // that is the SOURCE of a constraint (a returned value flowing into the
  // call result, the lhs of "ret <: result") is extruded with pol=true.
  // pol=false copies the formal's upper bounds (its shape) into the shared
  // copy and installs "copy <: original", so caller-side values still reach
  // the callee's own variable; pol=true is the mirror image.
  const bool Polarity = IsReturn;
  constexpr int Level = 0;
  std::map<binarysub::PolarVar, SimpleType> ExtrudeCache;
  SimpleType Shared =
      binarysub::extrude(Original, Polarity, Level, ExtrudeCache);
  Cache.emplace(Key, Shared);
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
    llvm::errs() << "[poly-mono-extrude] " << F.getName()
                 << " pos=" << Position << " level=" << Level
                 << " pol=" << Polarity
                 << " orig=" << binarysub::debug_string(Original)
                 << " shared=" << binarysub::debug_string(Shared) << "\n";
  }
  return Shared;
}


void ConstraintsGenerator::recordCallArgStructPtrMergeCandidates(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualFunc,
    SimpleType FormalFunc) {
  // The call-site function types are usually variables carrying a function
  // bound (an instantiated summary), so resolve through the bounds instead of
  // only following variable merges; otherwise polymorphic calls never reach
  // the merge policy at all.
  auto *Actual = findStructuralFunctionType(ActualFunc);
  auto *Formal = findStructuralFunctionType(FormalFunc);
  if (Actual == nullptr || Formal == nullptr) {
    return;
  }
  // Partially-monomorphic positions: pair the caller's ACTUAL argument with
  // the one shared (non-polymorphic) node of that position, so every call
  // site merges its object into the same type.  The shared node is created
  // from the callee's own formal during instantiation, which runs before this
  // collection, so the cache returns that node.
  const auto Spec = resolvePolymorphicPositionSpec(Target);
  auto Count = std::min(Actual->args.size(), Formal->args.size());
  for (unsigned I = 0; I < Count; ++I) {
    bool IsMonomorphic = false;
    for (unsigned Mono : Spec.MonomorphicArgs) {
      if (Mono == I) {
        IsMonomorphic = true;
        break;
      }
    }
    if (IsMonomorphic) {
      SimpleType Shared = sharedPositionType(Target, I, Formal->args[I],
                                             /*IsReturn=*/false);
      recordCallArgStructPtrMergeCandidate(Call, Target, I, Actual->args[I],
                                           Shared);
      continue;
    }
    recordCallArgStructPtrMergeCandidate(Call, Target, I, Actual->args[I],
                                         Formal->args[I]);
  }
}

void ConstraintsGenerator::recordCallReturnStructPtrMergeCandidate(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualRet,
    SimpleType FormalRet) {
  ReturnValueMergeCandidate Candidate{.Call = &Call,
                                      .Target = &Target,
                                      .Operand = ActualRet,
                                      .FunctionReturn = FormalRet};
  if (ActualRet == nullptr || FormalRet == nullptr) {
    CallSlotMergeDecisions.push_back(CallSlotMergeDecision{
        .Policy = "return-slot-group",
        .Decision = "skipped",
        .Reason = "null-actual-or-formal",
        .Formal = formatCallSlotRootSnapshot(*this, FormalRet),
        .Entries = {formatReturnValueMergeCandidateDetail(Candidate) +
                    " actual=" +
                    formatCallSlotRootSnapshot(*this, ActualRet)},
        .Roots = {formatCallSlotRootSnapshot(*this, ActualRet) +
                  " action=skipped"}});
    return;
  }
  ReturnValueMergeCandidates.push_back(std::move(Candidate));
}

void ConstraintsGenerator::recordCallReturnStructPtrMergeCandidates(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType ActualFunc,
    SimpleType FormalFunc) {
  auto ActualTy = binarysub::resolve_variable(ActualFunc);
  auto FormalTy = binarysub::resolve_variable(FormalFunc);
  auto *Actual = ActualTy ? ActualTy->getAsTFunction() : nullptr;
  auto *Formal = FormalTy ? FormalTy->getAsTFunction() : nullptr;
  if (Actual == nullptr || Formal == nullptr || Actual->result == nullptr ||
      Formal->result == nullptr) {
    return;
  }
  recordCallReturnStructPtrMergeCandidate(Call, Target, Actual->result,
                                          Formal->result);
}

void ConstraintsGenerator::deferCallConstraint(
    llvm::CallBase &Call, llvm::Function &Target, SimpleType SubtypeLHS,
    SimpleType ActualFunc, SimpleType FormalFunc) {
  assert(SubtypeLHS != nullptr && ActualFunc != nullptr &&
         FormalFunc != nullptr);
  DeferredCallConstraints.push_back(DeferredCallConstraint{
      .Call = &Call,
      .Target = &Target,
      .SubtypeLHS = SubtypeLHS,
      .ActualFunc = ActualFunc,
      .FormalFunc = FormalFunc});
  if (OnCallActuals) {
    OnCallActuals(Target, ActualFunc);
  }
}

void ConstraintsGenerator::applyDeferredCallConstraints() {
  auto RunSubphase = [&](BottomUpSubstage Stage, std::uint64_t WorkItems,
                         auto &&Action) {
    if (!ConstraintDiagEnabled || ActiveBottomUpTimingContext == nullptr) {
      Action();
      return;
    }
    auto Start = startBottomUpPhase(/*Enabled=*/true);
    Action();
    recordBottomUpSubphase(ActiveBottomUpTimingContext, Stage, Start, WorkItems,
                           ActiveBottomUpPostSummaryContext);
  };
  // 20261010-155 策略 2（merge-or-cut）：in-SCC0 的 deferred call edge 不再
  // 添加。调用位置要么已被调用槽合并连上（equal roots），要么毫无关系；
  // 跨 SCC0 的调用保持 baseline（实例化副本 + 子类型边）。因此 cut 模式必须
  // 先收集候选并合并、再加（跨 SCC 的）边，即走 early 顺序。
  const bool CutInSccCallEdges = implicitSubtypeAblationCutsCallEdges();
  auto ShouldCutCallEdge = [&](const DeferredCallConstraint &Deferred) {
    return CutInSccCallEdges && Deferred.Target != nullptr &&
           SCCs.count(Deferred.Target) != 0;
  };
  if (EnableEarlyCallInterfaceMerge || CutInSccCallEdges) {
    // This is intentionally opt-in. It measures how much work can be avoided by
    // eliminating actual/formal edges before propagation, while exposing the
    // risk that later call edges would have supplied new conflict evidence.
    RunSubphase(BottomUpSubstage::DeferredCallCandidateCollect,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    recordCallArgStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                    recordCallReturnStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                  }
                });
    EarlyCallInterfaceMerged += applyCallInterfaceMergePolicy();
    RunSubphase(BottomUpSubstage::DeferredCallSubtype,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    if (ShouldCutCallEdge(Deferred)) {
                      ++AblationCutCallEdges;
                      continue;
                    }
                    addSubtype(Deferred.SubtypeLHS, Deferred.ActualFunc);
                  }
                });
  } else {
    // Keep the production ordering exact: every call subtype is added before
    // any candidate is recorded, so the policy sees the completed call graph.
    // NOTDEC_DEFERRED_DIAG: "1"/"all" prints every deferred call subtype; a
    // comma-separated id list prints only the ones touching those variables.
    // Unset = off.
    struct DeferredDiagConfig {
      bool On = false;
      bool All = true;
      std::set<long> Ids;
      bool Matches(const SimpleType &A, const SimpleType &B) const {
        if (!On) {
          return false;
        }
        if (All) {
          return true;
        }
        auto IdOf = [](const SimpleType &T) -> long {
          auto Root = binarysub::resolve_variable(T);
          auto *VS = Root ? Root->getAsVariableState() : nullptr;
          return VS != nullptr ? static_cast<long>(VS->id) : -1;
        };
        return Ids.count(IdOf(A)) != 0 || Ids.count(IdOf(B)) != 0;
      }
    };
    static const DeferredDiagConfig DeferredDiagCfg = [] {
      DeferredDiagConfig C;
      const char *Value = std::getenv("NOTDEC_DEFERRED_DIAG");
      if (Value == nullptr || *Value == '\0') {
        return C;
      }
      C.On = true;
      const std::string Mode(Value);
      if (Mode == "1" || Mode == "all") {
        C.All = true;
        return C;
      }
      C.All = false;
      std::stringstream WS(Mode);
      std::string Item;
      while (std::getline(WS, Item, ',')) {
        if (Item.empty()) {
          continue;
        }
        try {
          C.Ids.insert(std::stol(Item));
        } catch (...) {
          // Malformed ids are ignored.
        }
      }
      return C;
    }();
    static const bool DeferredDiag = DeferredDiagCfg.On;
    RunSubphase(BottomUpSubstage::DeferredCallSubtype,
                DeferredCallConstraints.size(), [&] {
                  std::size_t DeferredIndex = 0;
                  for (const auto &Deferred : DeferredCallConstraints) {
                    if (DeferredDiagCfg.Matches(Deferred.SubtypeLHS,
                                                Deferred.ActualFunc)) {
                      std::string LhsText =
                          binarysub::debug_string(Deferred.SubtypeLHS);
                      std::string RhsText =
                          binarysub::debug_string(Deferred.ActualFunc);
                      if (LhsText.size() > 240) {
                        LhsText.resize(240);
                        LhsText += "...";
                      }
                      if (RhsText.size() > 240) {
                        RhsText.resize(240);
                        RhsText += "...";
                      }
                      llvm::errs()
                          << "[deferred-subtype] i=" << DeferredIndex << "/"
                          << DeferredCallConstraints.size()
                          << " target="
                          << (Deferred.Target && Deferred.Target->hasName()
                                  ? Deferred.Target->getName()
                                  : StringRef("<anon>"))
                          << " lhs=" << LhsText << " rhs=" << RhsText << "\n";
                    }
                    ++DeferredIndex;
                    if (ShouldCutCallEdge(Deferred)) {
                      ++AblationCutCallEdges;
                    } else {
                      addSubtype(Deferred.SubtypeLHS, Deferred.ActualFunc);
                    }
                    if (DeferredDiag) {
                      std::string Label =
                          "deferred-after:" +
                          (Deferred.Target && Deferred.Target->hasName()
                               ? Deferred.Target->getName().str()
                               : std::string("<anon>"));
                      binarysub::emit_type_graph_summary(Label.c_str());
                    }
                  }
                });
    RunSubphase(BottomUpSubstage::DeferredCallCandidateCollect,
                DeferredCallConstraints.size(), [&] {
                  for (const auto &Deferred : DeferredCallConstraints) {
                    recordCallArgStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                    recordCallReturnStructPtrMergeCandidates(
                        *Deferred.Call, *Deferred.Target, Deferred.ActualFunc,
                        Deferred.FormalFunc);
                  }
                });
  }
  // 20261010-155：消融臂的过程量。cut-call-edges 只在 merge-or-cut 非零；
  // relaxed-merge-entries 是 in-SCC0 候选里被去掉 struct 证据门槛的条数。
  if (implicitSubtypeAblationActive()) {
    llvm::errs() << "Info: implicit-subtype ablation mode="
                 << (ImplicitSubtypeAblation ==
                             ImplicitSubtypeAblationMode::MergeOrCut
                         ? "merge-or-cut"
                         : "merge-local")
                 << " scc=" << llvm::StringRef(Name).take_front(80)
                 << " cut-call-edges=" << AblationCutCallEdges
                 << " relaxed-merge-entries=" << AblationRelaxedMergeEntries
                 << "\n";
  }
  DeferredCallConstraints.clear();
}

static void appendReturnValueMergeEntries(
    std::vector<CallSlotMergeEntry> &Entries,
    const std::vector<ConstraintsGenerator::ReturnValueMergeCandidate>
        &Candidates) {
  Entries.reserve(Entries.size() + Candidates.size());
  for (const auto &Candidate : Candidates) {
    auto *Target = Candidate.Target;
    if (Target == nullptr && Candidate.Return != nullptr) {
      Target = Candidate.Return->getFunction();
    }
    Entries.push_back(CallSlotMergeEntry{
        .Target = Target,
        .Slot = "ret",
        .Policy = "return-slot-group",
        .Actual = Candidate.Operand,
        .Formal = Candidate.FunctionReturn,
        .Detail = formatReturnValueMergeCandidateDetail(Candidate),
        .RequireStructEvidence = Candidate.Call != nullptr});
  }
}

static void appendCallArgMergeEntries(
    std::vector<CallSlotMergeEntry> &Entries,
    const std::vector<ConstraintsGenerator::CallArgStructPtrMergeCandidate>
        &Candidates) {
  Entries.reserve(Entries.size() + Candidates.size());
  for (const auto &Candidate : Candidates) {
    Entries.push_back(CallSlotMergeEntry{
        .Target = Candidate.Target,
        .Slot = "arg" + std::to_string(Candidate.ArgIndex),
        .Policy = "call-arg-slot-group",
        .Actual = Candidate.ActualArg,
        .Formal = Candidate.FormalArg,
        .Detail = formatCallArgStructPtrMergeCandidateDetail(Candidate),
        .RequireStructEvidence = true});
  }
}

std::size_t ConstraintsGenerator::applyCallInterfaceMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendReturnValueMergeEntries(Entries, ReturnValueMergeCandidates);
  appendCallArgMergeEntries(Entries, CallArgStructPtrMergeCandidates);
  ReturnValueMergeCandidates.clear();
  CallArgStructPtrMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  // 20261010-155 隐式子类型消融：in-SCC0 的调用槽候选不再要求 struct 证据
  // （"有数据流关系就合并"）；布局/frame 预检与事务回滚全部保留。跨 SCC0
  // 的候选保持 baseline 门槛——消融不应用到跨 SCC0 边界。
  if (implicitSubtypeAblationActive()) {
    for (auto &Entry : Entries) {
      if (Entry.Target != nullptr && SCCs.count(Entry.Target) != 0 &&
          Entry.RequireStructEvidence) {
        Entry.RequireStructEvidence = false;
        ++AblationRelaxedMergeEntries;
      }
    }
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

std::size_t ConstraintsGenerator::applyReturnValueMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendReturnValueMergeEntries(Entries, ReturnValueMergeCandidates);
  ReturnValueMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

std::size_t ConstraintsGenerator::applyCallArgStructPtrMergePolicy() {
  std::vector<CallSlotMergeEntry> Entries;
  appendCallArgMergeEntries(Entries, CallArgStructPtrMergeCandidates);
  CallArgStructPtrMergeCandidates.clear();
  // Debug switch: isolate the cost/behaviour of the transactional call-slot
  // merge policy (NOTDEC_DISABLE_CALLSLOT_MERGE=1 makes it a no-op).
  if (binarysub::env_flag("NOTDEC_DISABLE_CALLSLOT_MERGE")) {
    return 0;
  }
  return applyTransactionalCallSlotMergePolicy(*this, std::move(Entries));
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameAccessKindMergeCandidates(
    bool CollectLoads) const {
  std::vector<StructPtrSlotMergeCandidate> Candidates;
  std::set<std::tuple<const binarysub::TypeNode *, const binarysub::TypeNode *,
                      const binarysub::TypeNode *, unsigned>>
      Seen;

  // hasStructPointerEvidence 会全量走目标的 bound/field 证据；同一目标在
  // 收集过程中不会变化（合并只发生在收集之后的候选循环里），成员级
  // StructEvidenceMemo 直接提供每变量一次的 memo（无 merge 则无失效）。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };

  for (const auto &[_, Node] : V2N) {
    auto Ptr = binarysub::resolve_variable(Node);
    auto *PtrVar = Ptr ? Ptr->getAsVariableState() : nullptr;
    if (PtrVar == nullptr) {
      continue;
    }

    // 同一变量的 upperBounds 里同一访问目标常出现很多份 bound，直接按 bound
    // 两两配对是 B^2；大输入（redis 数千 bound/变量）因此卡死。先解析并按
    // (目标, 访问大小) 去重，只对不同目标配对。候选集合与旧实现一致：旧实现
    // 本来就用 Seen 按解析后的目标对去重，且同目标对会被跳过。
    std::vector<std::pair<SimpleType, unsigned>> Targets;
    auto AddTarget = [&](SimpleType Target, unsigned Size) {
      Target = binarysub::resolve_variable(Target);
      if (Target && Target->getAsVariableState() != nullptr) {
        Targets.push_back({Target, Size});
      }
    };
    for (const auto &Bound : PtrVar->upperBounds) {
      if (CollectLoads) {
        auto *Load = Bound ? Bound->getAsPtrLoad() : nullptr;
        if (Load != nullptr) {
          AddTarget(Load->to, Load->Size);
        }
      } else {
        auto *Store = Bound ? Bound->getAsPtrStore() : nullptr;
        if (Store != nullptr) {
          AddTarget(Store->to, Store->Size);
        }
      }
    }
    std::sort(Targets.begin(), Targets.end(),
              [](const auto &Lhs, const auto &Rhs) {
                if (Lhs.first.get() != Rhs.first.get()) {
                  return Lhs.first.get() < Rhs.first.get();
                }
                return Lhs.second < Rhs.second;
              });
    Targets.erase(
        std::unique(Targets.begin(), Targets.end(),
                    [](const auto &Lhs, const auto &Rhs) {
                      return Lhs.first.get() == Rhs.first.get() &&
                             Lhs.second == Rhs.second;
                    }),
        Targets.end());

    for (std::size_t I = 0; I < Targets.size(); ++I) {
      for (std::size_t J = I + 1; J < Targets.size(); ++J) {
        if (Targets[I].second != Targets[J].second) {
          continue;
        }
        auto FirstTarget = Targets[I].first;
        auto SecondTarget = Targets[J].first;
        auto *FirstVar =
            FirstTarget ? FirstTarget->getAsVariableState() : nullptr;
        auto *SecondVar =
            SecondTarget ? SecondTarget->getAsVariableState() : nullptr;
        if (FirstVar == nullptr || SecondVar == nullptr ||
            FirstTarget.get() == SecondTarget.get()) {
          continue;
        }
        if (FirstVar->level != SecondVar->level ||
            FirstVar->size != SecondVar->size ||
            FirstVar->size != PointerSize) {
          continue;
        }
        if (!HasStructEvidence(FirstTarget) ||
            !HasStructEvidence(SecondTarget)) {
          continue;
        }

        const auto *First = FirstTarget.get();
        const auto *Second = SecondTarget.get();
        if (Second < First) {
          std::swap(First, Second);
        }
        auto Key = std::make_tuple(Ptr.get(), First, Second,
                                   Targets[I].second);
        if (!Seen.insert(Key).second) {
          continue;
        }
        Candidates.push_back(StructPtrSlotMergeCandidate{
            .Pointer = Ptr,
            .FromTarget = FirstTarget,
            .IntoTarget = SecondTarget,
            .AccessSize = Targets[I].second});
      }
    }
  }

  return Candidates;
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameLoadMergeCandidates() const {
  return collectStructPtrSameAccessKindMergeCandidates(/*CollectLoads=*/true);
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrSameStoreMergeCandidates() const {
  return collectStructPtrSameAccessKindMergeCandidates(/*CollectLoads=*/false);
}

// Ablation switch NOTDEC_MEM_NO_STORE_TO_LOAD=1: the library drops the
// store->load subtype edge at this setting (storeToLoadFlowEnabled in
// binarysub/src/binarysub-core.cpp).  The same setting must drop the
// merge-level read/write coupling too, otherwise the load target and the store
// target of one pointer variable are still unified into one type variable.
// Only the exact string "1" disables the flow; unset keeps the default.
static bool storeToLoadFlowDisabled() {
  static const bool Disabled =
      binarysub::env_flag("NOTDEC_MEM_NO_STORE_TO_LOAD");
  return Disabled;
}

std::vector<ConstraintsGenerator::StructPtrSlotMergeCandidate>
ConstraintsGenerator::collectStructPtrLoadStoreMergeCandidates() const {
  if (storeToLoadFlowDisabled()) {
    return {};
  }
  std::vector<StructPtrSlotMergeCandidate> Candidates;
  std::set<std::tuple<const binarysub::TypeNode *, const binarysub::TypeNode *,
                      const binarysub::TypeNode *, unsigned>>
      Seen;

  // 同 collectStructPtrSameAccessKindMergeCandidates：load×store 候选对是
  // B^2 的，evidence 由成员级 StructEvidenceMemo 提供每变量一次 memo。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };

  for (const auto &[_, Node] : V2N) {
    auto Ptr = binarysub::resolve_variable(Node);
    auto *PtrVar = Ptr ? Ptr->getAsVariableState() : nullptr;
    if (PtrVar == nullptr) {
      continue;
    }

    // 同 collectStructPtrSameAccessKindMergeCandidates：load×store 是 B^2，
    // 先按 (解析后目标, 大小) 去重再配对，候选集合与旧实现一致。
    std::vector<std::pair<SimpleType, unsigned>> LoadTargets;
    std::vector<std::pair<SimpleType, unsigned>> StoreTargets;
    auto AddTarget = [](std::vector<std::pair<SimpleType, unsigned>> &Out,
                        SimpleType Target, unsigned Size) {
      Target = binarysub::resolve_variable(Target);
      if (Target && Target->getAsVariableState() != nullptr) {
        Out.push_back({Target, Size});
      }
    };
    for (const auto &LoadBound : PtrVar->upperBounds) {
      auto *Load = LoadBound ? LoadBound->getAsPtrLoad() : nullptr;
      if (Load != nullptr) {
        AddTarget(LoadTargets, Load->to, Load->Size);
      }
    }
    for (const auto &StoreBound : PtrVar->upperBounds) {
      auto *Store = StoreBound ? StoreBound->getAsPtrStore() : nullptr;
      if (Store != nullptr) {
        AddTarget(StoreTargets, Store->to, Store->Size);
      }
    }
    auto DedupeTargets =
        [](std::vector<std::pair<SimpleType, unsigned>> &Targets) {
          std::sort(Targets.begin(), Targets.end(),
                    [](const auto &Lhs, const auto &Rhs) {
                      if (Lhs.first.get() != Rhs.first.get()) {
                        return Lhs.first.get() < Rhs.first.get();
                      }
                      return Lhs.second < Rhs.second;
                    });
          Targets.erase(
              std::unique(Targets.begin(), Targets.end(),
                          [](const auto &Lhs, const auto &Rhs) {
                            return Lhs.first.get() == Rhs.first.get() &&
                                   Lhs.second == Rhs.second;
                          }),
              Targets.end());
        };
    DedupeTargets(LoadTargets);
    DedupeTargets(StoreTargets);

    for (const auto &[LoadTarget, LoadSize] : LoadTargets) {
      for (const auto &[StoreTarget, StoreSize] : StoreTargets) {
        if (LoadSize != StoreSize) {
          continue;
        }
        auto *LoadVar = LoadTarget ? LoadTarget->getAsVariableState() : nullptr;
        auto *StoreVar =
            StoreTarget ? StoreTarget->getAsVariableState() : nullptr;
        if (LoadVar == nullptr || StoreVar == nullptr ||
            LoadTarget.get() == StoreTarget.get()) {
          continue;
        }
        if (LoadVar->level != StoreVar->level ||
            LoadVar->size != StoreVar->size || LoadVar->size != PointerSize) {
          continue;
        }
        if (!HasStructEvidence(LoadTarget) ||
            !HasStructEvidence(StoreTarget)) {
          continue;
        }

        const auto *First = LoadTarget.get();
        const auto *Second = StoreTarget.get();
        if (Second < First) {
          std::swap(First, Second);
        }
        auto Key = std::make_tuple(Ptr.get(), First, Second, LoadSize);
        if (!Seen.insert(Key).second) {
          continue;
        }
        Candidates.push_back(StructPtrSlotMergeCandidate{
            .Pointer = Ptr,
            .FromTarget = LoadTarget,
            .IntoTarget = StoreTarget,
            .AccessSize = LoadSize});
      }
    }
  }

  return Candidates;
}

std::size_t
ConstraintsGenerator::applyStructPtrSlotMergeCandidates(llvm::StringRef Policy) {
  std::size_t Merged = 0;
  // 候选循环里每对都要重新确认 evidence；同一轮内合并发生前目标状态不变，
  // 按变量 memo。合并只会向目标变量增加 bound（evidence 单调：true 永不翻
  // false，false 可能翻 true），所以每次成功合并只需要失效 Into 和所有
  // false 条目，true 条目可以一直复用；全清会让每合并一对就把所有变量的
  // 证据全量重算（redis 31 万候选的 load-load 轮次因此数分钟无进展）。
  // evidence 只随 merge 把 From 的 ptrLoad/ptrStore bound 转移给 Into
  // 而变化（onVariableMerged 已精确失效 From/Into），循环里直接走成员
  // 级 memo，不需要每轮维护局部缓存，也避免了旧实现每合并一对就清空
  // 全部 false 缓存导致剩余候选全量重算（redis 32 万候选轮次卡死）。
  auto HasStructEvidence = [&](SimpleType Ty) {
    return hasStructPointerEvidence(Ty);
  };
  // 20261021-187: per-function scope for load-store-slot (microsub2 leaves it off by
  // default).  Match either target's owner.
  const bool ScopeSkipLoadStore =
      mergeScopeSkipFor(MergeScopePolicy::LoadStore);
  while (true) {
    const bool MeasureSubphases =
        ConstraintDiagEnabled && ActiveBottomUpTimingContext != nullptr;
    BottomUpPhaseStart CollectStart;
    if (MeasureSubphases) {
      CollectStart = startBottomUpPhase(/*Enabled=*/true);
    }
    bool Changed = false;
    const bool SlotMergeDiag = binarysub::env_flag("NOTDEC_SLOT_MERGE_DIAG");
    auto SlotMergeDiagStart = std::chrono::steady_clock::now();
    auto SlotMergeDiagCollect = SlotMergeDiagStart;
    auto SlotMergeDiagElapsedMs = [](std::chrono::steady_clock::time_point From) {
      return std::chrono::duration_cast<std::chrono::milliseconds>(
                 std::chrono::steady_clock::now() - From)
          .count();
    };
    std::vector<StructPtrSlotMergeCandidate> Candidates;
    if (Policy == "load-load-struct-ptr") {
      Candidates = collectStructPtrSameLoadMergeCandidates();
    } else if (Policy == "store-store-struct-ptr") {
      Candidates = collectStructPtrSameStoreMergeCandidates();
    } else {
      Candidates = collectStructPtrLoadStoreMergeCandidates();
    }
    if (MeasureSubphases) {
      recordBottomUpSubphase(
          ActiveBottomUpTimingContext,
          BottomUpSubstage::StructSlotCandidateCollect, CollectStart,
          Candidates.size(), ActiveBottomUpPostSummaryContext);
    }
    if (SlotMergeDiag) {
      llvm::errs() << "[slot-merge] " << Policy.str()
                   << " round collect_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagStart)
                   << " candidates=" << Candidates.size()
                   << " merged_so_far=" << Merged << "\n";
    }
    SlotMergeDiagCollect = std::chrono::steady_clock::now();
    BottomUpPhaseStart ApplyStart;
    if (MeasureSubphases) {
      ApplyStart = startBottomUpPhase(/*Enabled=*/true);
    }

    for (const auto &Candidate : Candidates) {
      auto FirstTarget = binarysub::resolve_variable(Candidate.FromTarget);
      auto SecondTarget = binarysub::resolve_variable(Candidate.IntoTarget);
      auto *FirstVar =
          FirstTarget ? FirstTarget->getAsVariableState() : nullptr;
      auto *SecondVar =
          SecondTarget ? SecondTarget->getAsVariableState() : nullptr;
      if (FirstVar == nullptr || SecondVar == nullptr ||
          FirstTarget.get() == SecondTarget.get()) {
        continue;
      }
      if (FirstVar->level != SecondVar->level ||
          FirstVar->size != SecondVar->size || FirstVar->size != PointerSize) {
        continue;
      }
      if (!HasStructEvidence(FirstTarget) ||
          !HasStructEvidence(SecondTarget)) {
        continue;
      }
      if (ScopeSkipLoadStore &&
          (mergeScopeMatchesNode(FirstTarget, MergeScopePolicy::LoadStore) ||
           mergeScopeMatchesNode(SecondTarget, MergeScopePolicy::LoadStore))) {
        ++MergeScopeSkips;
        continue;
      }

      auto From = FirstVar->id <= SecondVar->id ? SecondTarget : FirstTarget;
      auto Into = FirstVar->id <= SecondVar->id ? FirstTarget : SecondTarget;
      std::string Detail;
      if (TraceStream != nullptr) {
        Detail = "ptr=";
        Detail += binarysub::debug_string(Candidate.Pointer);
        Detail += " size=" + std::to_string(Candidate.AccessSize);
      }
      if (!tryMergeVariablesForPolicy(Policy, From, Into, Detail,
                                      StructFieldFollowupMergeCandidates)) {
        continue;
      }

      ++Merged;
      Changed = true;
      // 成员级 StructEvidenceMemo 已由 onVariableMerged 精确失效
      // (From, Into)；这里的局部快照缓存已删除，避免全清 false。
      // 一轮内尽量合并所有候选（break 会导致每合并一对就全量重收集，
      // tmux/redis 这类大输入的 merge policy 因此卡数小时）；失效的
      // 候选会在检查里被跳过，新出现的候选由外层 while 下一轮处理。
      continue;
    }
    if (MeasureSubphases) {
      recordBottomUpSubphase(
          ActiveBottomUpTimingContext,
          BottomUpSubstage::StructSlotCandidateApply, ApplyStart,
          Candidates.size(), ActiveBottomUpPostSummaryContext);
    }
    if (!Changed) {
      if (SlotMergeDiag) {
        llvm::errs() << "[slot-merge] " << Policy.str()
                     << " round loop_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagCollect)
                     << " merged=" << Merged << " done\n";
      }
      return Merged;
    }
    if (SlotMergeDiag) {
      llvm::errs() << "[slot-merge] " << Policy.str()
                   << " round loop_ms=" << SlotMergeDiagElapsedMs(SlotMergeDiagCollect)
                   << " merged=" << Merged << "\n";
    }
  }
}

std::size_t ConstraintsGenerator::applyStructPtrLoadStoreMergePolicy() {
  std::size_t Merged = 0;
  Merged += applyStructPtrSlotMergeCandidates("load-load-struct-ptr");
  Merged += applyStructPtrSlotMergeCandidates("store-store-struct-ptr");
  Merged += applyStructPtrSlotMergeCandidates("load-store-struct-ptr");
  return Merged;
}

void ConstraintsGenerator::addAccessCapability(SimpleType Addr, SimpleType Cap,
                                               llvm::StringRef Origin) {
  BoundOriginScope Scope(*this, Origin);
  addSubtype(Addr, Cap);
}

void ConstraintsGenerator::recordAccessAddress(ExtValuePtr Addr) {
  if (!AccessOnlyOffsets) {
    return;
  }
  if (auto Ty = getNodeOrNull(Addr)) {
    AccessedTypeNodes.insert(binarysub::resolve_variable(Ty).get());
  }
  AccessedAddresses.insert(std::move(Addr));
}

bool ConstraintsGenerator::isAccessedType(SimpleType Ty) const {
  if (!Ty) {
    return false;
  }
  return AccessedTypeNodes.count(binarysub::resolve_variable(Ty).get()) != 0;
}

void ConstraintsGenerator::recordCallArgAddress(ExtValuePtr Arg) {
  if (!CallArgOffsetCut) {
    return;
  }
  CallArgAddresses.insert(Arg);
  if (auto Ty = getNodeOrNull(Arg)) {
    CallArgTypeNodes.insert(binarysub::resolve_variable(Ty).get());
  }
}

bool ConstraintsGenerator::isCallArgType(SimpleType Ty) const {
  if (!Ty) {
    return false;
  }
  return CallArgTypeNodes.count(binarysub::resolve_variable(Ty).get()) != 0;
}

ExtValuePtr
ConstraintsGenerator::resolveDeferredAlias(ExtValuePtr Addr) const {
  // Casts and all-zero GEPs denote the same address.  Follow the alias chain
  // recorded by addRemapType(); the visited set also makes a malformed cycle
  // terminate.
  std::set<ExtValuePtr> Seen;
  while (Seen.insert(Addr).second) {
    auto It = DeferredAlias.find(Addr);
    if (It == DeferredAlias.end()) {
      break;
    }
    Addr = It->second;
  }
  return Addr;
}

void ConstraintsGenerator::emitDeferredPtrAdd(const DeferredPtrAdd &Entry) {
  const std::string OffsetName = Entry.Off.str();
  if (!EmittedPtrAdds.insert({Entry.Result, OffsetName}).second) {
    return;
  }
  auto Base = resolveDeferredAlias(Entry.Base);
  auto BaseNode = getOrInsertNode(Base);
  auto ResultNode = getOrInsertNode(Entry.Result);
  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(OffsetName, ResultNode);
  const auto Kind = llvm::StringRef(Entry.Origin).starts_with("gep:")
                        ? BoundOriginKind::Gep
                        : BoundOriginKind::PtrAdd;
  {
    BoundOriginScope Scope(*this, Entry.Origin, Kind);
    std::vector<std::vector<std::uint32_t>> FieldOrigins;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    if (Scope.originId() != BoundOriginScope::kNoOriginId) {
      FieldOrigins.push_back({Scope.originId()});
    }
#endif
    addSubtype(BaseNode, binarysub::make_record(std::move(Fields),
                                                std::move(FieldOrigins)));
  }
  ++MaterializedPtrAddCount;
}

void ConstraintsGenerator::materializeDeferredPtrAdds() {
  if (!AccessOnlyOffsets && !CallArgOffsetCut) {
    return;
  }

  if (CallArgOffsetCut) {
    // Mark the relations on an access path first: a call argument that is not
    // directly accessed still needs its base relation when a descendant
    // address is accessed (q = p + 8; r = q + 4; load(r)).
    std::set<ExtValuePtr> Needed;
    std::vector<ExtValuePtr> Work;
    for (const auto &Addr : AccessedAddresses) {
      Work.push_back(resolveDeferredAlias(Addr));
    }
    std::set<ExtValuePtr> Visited;
    for (std::size_t I = 0; I < Work.size(); ++I) {
      auto Current = Work[I];
      if (!Visited.insert(Current).second) {
        continue;
      }
      Needed.insert(Current);
      auto It = DeferredPtrAdds.find(Current);
      if (It == DeferredPtrAdds.end()) {
        continue;
      }
      for (const auto &Entry : It->second) {
        Work.push_back(resolveDeferredAlias(Entry.Base));
      }
    }

    // Keep every relation except the one for a computed address that is only
    // passed to a callee.  Local loop, phi, and copy relations stay, so the
    // merge and layout evidence outside the cross-call pattern is unchanged.
    for (const auto &[Result, Entries] : DeferredPtrAdds) {
      auto ResolvedResult = resolveDeferredAlias(Result);
      auto ResultNode = getOrInsertNode(Result);
      const bool Accessed = isAccessedType(ResultNode);
      const bool CallArg = isCallArgType(ResultNode);
      const bool OnAccessPath = Needed.count(ResolvedResult) != 0;
      for (const auto &Entry : Entries) {
        if (CallArg && !Accessed && !OnAccessPath) {
          ++SuppressedPtrAddCount;
          continue;
        }
        emitDeferredPtrAdd(Entry);
      }
    }
    if (DeferredPtrAddCount != 0) {
      llvm::errs() << "[call-arg-cut] deferred=" << DeferredPtrAddCount
                   << " materialized=" << MaterializedPtrAddCount
                   << " suppressed=" << SuppressedPtrAddCount << "\n";
    }
    return;
  }

  // Start from the addresses that a load/store actually used.  Following the
  // recorded base chain upward keeps nested pointer arithmetic (q = p + 8;
  // r = q + 4; load(r)) connected, while a copied or spilled address has no
  // entry and therefore keeps its access capability without a base relation.
  std::vector<ExtValuePtr> Work;
  Work.reserve(AccessedAddresses.size());
  for (const auto &Addr : AccessedAddresses) {
    Work.push_back(resolveDeferredAlias(Addr));
  }
  // The insertion order of bounds affects the printed layout; sort the roots
  // by a stable value label so two runs of the same input agree.
  llvm::sort(Work, [](const ExtValuePtr &A, const ExtValuePtr &B) {
    return toStableString(A) < toStableString(B);
  });

  std::set<ExtValuePtr> Visited;
  for (std::size_t I = 0; I < Work.size(); ++I) {
    auto Current = Work[I];
    if (!Visited.insert(Current).second) {
      continue;
    }
    auto It = DeferredPtrAdds.find(Current);
    if (It == DeferredPtrAdds.end()) {
      ++AccessedOtherCount;
      continue;
    }
    ++AccessedDeferredCount;
    for (const auto &Entry : It->second) {
      emitDeferredPtrAdd(Entry);
      // The base may itself be a derived address (q = p + 8; r = q + 4);
      // materialize its relation as well so the chain reaches the root.
      Work.push_back(resolveDeferredAlias(Entry.Base));
    }
  }

  if (DeferredPtrAddCount != 0 || AccessedDeferredCount != 0) {
    llvm::errs() << "[offset-at-access] deferred=" << DeferredPtrAddCount
                 << " materialized=" << MaterializedPtrAddCount
                 << " escaped="
                 << (DeferredPtrAddCount - MaterializedPtrAddCount)
                 << " accesses=" << AccessedAddresses.size()
                 << " accessed_deferred=" << AccessedDeferredCount
                 << " accessed_other=" << AccessedOtherCount << "\n";
  }
}

void ConstraintsGenerator::recordStore(ExtValuePtr Addr, SimpleType ValueTy,
                                       unsigned BitSize,
                                       llvm::Instruction *Source) {
  if (Source == nullptr || Source->getModule() == nullptr ||
      !isEVMModule(*Source->getModule())) {
    return;
  }
  EVMStoreAccesses.StoresByAddr[Addr].push_back(
      RecordedStore{.Addr = Addr, .ValueTy = ValueTy, .BitSize = BitSize,
                    .Source = Source});
}

void ConstraintsGenerator::addConstantMemoryField(ExtValuePtr Addr) {
  auto *ConstAddr = std::get_if<ConstantAddr>(&Addr);
  if (ConstAddr == nullptr) {
    return;
  }

  // A constant address is an offset into the one memory object, so record the
  // accessed field there. Keep only constant offsets here; dynamic offsets need
  // separate array/unknown modeling.
  auto Offset = getSigned64ConstantAddress(*ConstAddr->Val);
  if (!Offset.has_value()) {
    return;
  }
  // 统一字段约定：槽里放成员的**地址**（与 setAsPtrAdd 一致），不放加载出来的
  // 值。地址节点上已经挂着 PtrLoad/PtrStore(_, BitSize)（见 visitLoadInst /
  // visitStoreInst），TypeBuilder 对它剥一层得到成员类型、用 psize 得到成员宽度；
  // 值约定下同一份 record 会混用两种语义，指针成员还会被误剥成 pointee。
  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(OffsetRange{.offset = *Offset}.str(),
                      getOrInsertNode(Addr));
  std::vector<std::vector<std::uint32_t>> FieldOrigins;
  {
    ConstraintsGenerator::BoundOriginScope ConstOrigin(
        *this, "constaddr:" + toStableString(Addr) + "@" +
                   std::to_string(*Offset),
        ConstraintsGenerator::BoundOriginKind::ConstAddr);
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    if (ConstOrigin.originId() !=
        ConstraintsGenerator::BoundOriginScope::kNoOriginId) {
      FieldOrigins.push_back({ConstOrigin.originId()});
    }
#endif
    addSubtype(MemoryType, binarysub::make_record(std::move(Fields),
                                                  std::move(FieldOrigins)));
  }
}

SimpleType ConstraintsGenerator::getOrCreateStorageField(
    llvm::StringRef FieldName, unsigned BitSize) {
  assert(StorageType != nullptr && "StorageType must be initialized");
  assert(StorageFields != nullptr && "StorageFields must be initialized");

  auto It = StorageFields->find(FieldName.str());
  if (It != StorageFields->end()) {
    return It->second;
  }

  auto FieldTy =
      binarysub::make_variable(0, BitSize == 0 ? PointerSize : BitSize);
  std::string StableName = FieldName.str();
  StorageFields->insert({StableName, FieldTy});

  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(StableName, FieldTy);
  addSubtype(StorageType, binarysub::make_record(std::move(Fields)));

  if (TraceStream != nullptr) {
    *TraceStream << "[storage:field] name=" << StableName
                 << " ty=" << binarysub::debug_string(FieldTy) << "\n";
    TraceStream->flush();
  }
  return FieldTy;
}

void ConstraintsGenerator::addMergeNode(SimpleType From, SimpleType To) {
  if (From == To) {
    return;
  }
  std::vector<ExtValuePtr> MovedValues;
  if (auto It = V2N.rev().find(From); It != V2N.rev().end()) {
    MovedValues = It->second;
  }
  emitMergeTrace("merge", From, To, MovedValues);
  if (MergeEval) {
    MergeEval->observeValueMapMerge(From, To, MovedValues);
  }
  V2N.merge(From, To);
}

void ConstraintsGenerator::configurePNDiffCallbacks() {
  PG.Policy = loadPNDiffPolicyConfig();
  PG.AllocateNodeId = []() { return ValueNamer::getId(); };
  PG.GetIntConstant = [this](PNIValue Val) {
    return getPNDiffIntConstantValue(getPNIExtValue(Val));
  };
  PG.MatchOffsetRange = [this](PNIValue Val) {
    return matchPNDiffOffsetRangeNoNegativeAccess(getPNIExtValue(Val));
  };
  PG.FormatValue = [this](PNIValue Val) {
    return toStableString(getPNIExtValue(Val));
  };
  PG.FormatInstruction = [](PNIInstruction Inst) {
    return formatPNDiffInstruction(Inst);
  };
  PG.OnUpdatePNType = [this](PNIValue Val) {
    onUpdatePNType(getPNIExtValue(Val));
  };
  PG.OnPtrAdd = [this](PNIValue Base, PNIValue Result, OffsetRange Off) {
    auto BaseValue = getPNIExtValue(Base);
    auto ResultValue = getPNIExtValue(Result);
    std::string Description = "ptradd:" + toStableString(BaseValue) + Off.str() +
                              "->" + toStableString(ResultValue);
    setAsPtrAdd(BaseValue, ResultValue, std::move(Off), Description);
  };
}

PNIValue ConstraintsGenerator::getPNIValue(const ExtValuePtr &Val) {
  auto It = PNDiffValueHandles.find(Val);
  if (It == PNDiffValueHandles.end()) {
    auto Inserted = PNDiffValueHandles.emplace(Val, nullptr).first;
    Inserted->second = std::make_unique<ExtValuePtr>(Inserted->first);
    It = Inserted;
  }
  return static_cast<PNIValue>(It->second.get());
}

const ExtValuePtr &ConstraintsGenerator::getPNIExtValue(PNIValue Val) const {
  assert(Val != nullptr);
  return *static_cast<const ExtValuePtr *>(Val);
}

PNTy ConstraintsGenerator::getPNILatticeType(const ExtValuePtr &Val) const {
  return retypd::makePNTyFromLLVMType(getType(Val), PointerSize);
}

PNINode *ConstraintsGenerator::getPNINodeOrNull(ExtValuePtr Val) {
  return PG.getPNIVarOrNull(getPNIValue(Val));
}

PNINode &ConstraintsGenerator::getPNINode(ExtValuePtr Val) {
  return PG.getPNIVar(getPNIValue(Val));
}

PNINode &ConstraintsGenerator::getOrInsertPNINode(ExtValuePtr Val) {
  return PG.getOrInsertPNINode(getPNIValue(Val), getPNILatticeType(Val));
}

void ConstraintsGenerator::remapPNINode(ExtValuePtr Val, ExtValuePtr Target) {
  PG.remapPNIVar(getPNIValue(Val), getPNIValue(Target));
}

void ConstraintsGenerator::unifyPNIValues(ExtValuePtr V1, ExtValuePtr V2) {
  PG.unifyVar(getPNIValue(V1), getPNIValue(V2));
}

SimpleType ConstraintsGenerator::createNode(ExtValuePtr Val) {
  // A value can legitimately be reached before its defining instruction is
  // visited: dominance does not imply textual block order, and canonicalisation
  // (PromotePass/SimplifyCFG, and the constants/globals pre-passes) can move a
  // definition into a block that is printed after one of its uses.  In that
  // case the use already materialised the value's node, which is the very node
  // this call is asking for, so reuse it instead of aborting.
  if (auto Existing = getNodeOrNull(Val); Existing != nullptr) {
    emitMappingTrace("create-reuse", Val, Existing);
    return Existing;
  }
  auto N = convertSimpleType(Val);
  auto It = V2N.insert(Val, N);
  if (!It.second) {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "createNode: Value already mapped to "
                 << It.first->second->str() << ", but now set to "
                 << toString(Val) << "\n";
    std::abort();
  }
  if (auto *VS = N->getAsVariableState()) {
    attachExternalValueHandle(N, Val);
    OriginalVariableSources[VS->id].insert(Val);
  }
  if (MergeEval) {
    MergeEval->observeValueNode(Val, N);
  }
  emitMappingTrace("create", Val, N);
  getOrInsertPNINode(Val);
  if (std::get_if<ConstantAddr>(&Val)) {
    setPointer(Val);
  }
  return N;
}

SimpleType ConstraintsGenerator::addRemapType(ExtValuePtr Val,
                                              ExtValuePtr Target) {
  auto Ty = getNodeOrNull(Target);
  assert(Ty != nullptr);
  if (AccessOnlyOffsets && !sameExtValuePtr(Val, Target)) {
    // A cast or all-zero GEP says both values denote the same address; the
    // load/store may use either side, so record the alias in both directions.
    DeferredAlias[Val] = Target;
    DeferredAlias[Target] = Val;
  }
  auto N = getNodeOrNull(Val);
  if (N == Ty) {
    attachExternalValueHandle(Ty, Val);
    emitRemapTrace("remap-alias", Val, Target, Ty);
    remapPNINode(Val, Target);
    return N;
  }
  if (N != nullptr && N != Ty) {
    // The value already has a node of its own: it was materialised before its
    // defining instruction was visited (a use in an earlier-printed block, a
    // pre-pass, or a memory-object path), or an earlier cast already gave it
    // one.  The cast says the value denotes the same object as Target, so
    // connect the two nodes instead of overwriting the existing mapping --
    // constraints may already hang off it, and dropping them would lose type
    // evidence.  Two same-level variable nodes connected in both directions are
    // merged by the solver's reverse-edge rule, which is exactly the "same
    // object" relation this remap expresses.
    attachExternalValueHandle(N, Val);
    emitRemapTrace("remap-constrain", Val, Target, N);
    addSubtype(N, Ty);
    addSubtype(Ty, N);
    remapPNINode(Val, Target);
    return N;
  }
  auto It = V2N.insert(Val, Ty);
  if (!It.second) {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "setTypeVar: Value already mapped to "
                 << It.first->second->str() << ", but now set to "
                 << toString(Val) << "\n";
    std::abort();
  }
  attachExternalValueHandle(Ty, Val);
  emitRemapTrace("remap", Val, Target, Ty);
  if (MergeEval) {
    MergeEval->observeValueNode(Val, Ty);
  }
  remapPNINode(Val, Target);
  return It.first->second;
}

} // namespace notdec::mlsub
