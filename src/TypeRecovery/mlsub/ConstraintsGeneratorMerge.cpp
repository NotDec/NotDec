// Call-slot and struct-pointer merge policies over the recovered graph.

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

#include "ConstraintsGeneratorInternal.h"

namespace notdec::mlsub {

using namespace cg_detail;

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
    CG.beginMergeJournalTransaction();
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
      CG.rollbackMergeJournalTransaction();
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
    CG.commitMergeJournalTransaction();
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
  const bool CutInSccCallEdges =
      !ListMode && implicitSubtypeAblationCutsCallEdges();
  auto ShouldCutCallEdge = [&](const DeferredCallConstraint &Deferred) {
    return CutInSccCallEdges && Deferred.Target != nullptr &&
           SCCs.count(Deferred.Target) != 0;
  };
  if ((!ListMode && EnableEarlyCallInterfaceMerge) || CutInSccCallEdges) {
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
    if (!ListMode) {
      EarlyCallInterfaceMerged += applyCallInterfaceMergePolicy();
    }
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

} // namespace notdec::mlsub
