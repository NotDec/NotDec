// Call-slot and struct-pointer merge policies over the recovered graph.

#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/CallSlotMerge.h"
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

// Call-slot 合并事务：调用点 arg/return 槽的合并（entry 规划、adopt/propagate、
// 失败回滚、fatnode 调试输出）。数据结构在 CallSlotMerge.h，和 call-interface
// 策略共用。

std::string formatSimpleTypeForTrace(SimpleType Ty) {
  Ty = binarysub::resolve_variable(Ty);
  return Ty ? binarysub::debug_string(Ty) : "<null>";
}

std::string formatCallSlotRootSnapshot(ConstraintsGenerator &CG,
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
std::size_t applyTransactionalCallSlotMergePolicy(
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

} // namespace notdec::mlsub
