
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

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

#include "ConstraintsGeneratorInternal.h"


namespace notdec::mlsub {

// Merge list 与合并日志：等价类的导出（buildMergeList）、加载后的前置合并
// （applyPreMergeGroups）、实例化副本的晚合并（applyPendingInstantiatedMerge）
// 以及 journal 事务。
//
// 从 ConstraintsGenerator.cpp 拆出来的：只依赖类声明和
// instantiationProvenance（header 里已声明）。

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

void ConstraintsGenerator::beginMergeJournalTransaction() {
  if (!MergeJournalEnabled) {
    return;
  }
  MergeJournalTransactions.emplace_back();
}

void ConstraintsGenerator::commitMergeJournalTransaction() {
  if (!MergeJournalEnabled || MergeJournalTransactions.empty()) {
    return;
  }
  auto Events = std::move(MergeJournalTransactions.back());
  MergeJournalTransactions.pop_back();
  auto &Target = MergeJournalTransactions.empty()
                     ? CommittedMergeEvents
                     : MergeJournalTransactions.back();
  Target.insert(Target.end(), Events.begin(), Events.end());
}

void ConstraintsGenerator::rollbackMergeJournalTransaction() {
  if (!MergeJournalEnabled || MergeJournalTransactions.empty()) {
    return;
  }
  MergeJournalTransactions.pop_back();
}

void ConstraintsGenerator::recordMergeJournalEvent(
    const binarysub::MergeEvent &Event) {
  if (!MergeJournalEnabled) {
    return;
  }
  const SimpleType &From = Event.from;
  const SimpleType &Into = Event.into;
  if (!From || !Into || From.get() == Into.get()) {
    return;
  }
  auto &Target = MergeJournalTransactions.empty()
                     ? CommittedMergeEvents
                     : MergeJournalTransactions.back();
  Target.push_back({From, Into, Event.origin});
}

MergeList ConstraintsGenerator::buildMergeList() const {
  MergeList List;
  if (CommittedMergeEvents.empty()) {
    return List;
  }

  // A merge list is an equivalence-class input.  Every committed merge --
  // host, same-level, bound-evidence, reverse-edge, recursive -- is just an
  // edge in that class.  Collect the final roots touched by any edge and
  // export every value / instantiated reference belonging to the root.  This
  // avoids choosing one anchor per side, which cannot reconstruct a class
  // whose internal merges were dropped.
  std::set<const binarysub::TypeNode *> Roots;
  for (const MergeJournalEntry &Event : CommittedMergeEvents) {
    for (const SimpleType &Side : {Event.From, Event.Into}) {
      auto Root = binarysub::resolve_variable(Side);
      if (Root && Root->isVariableState()) {
        Roots.insert(Root.get());
      }
    }
  }

  std::map<const binarysub::TypeNode *, std::vector<MergeListMember>> ByRoot;
  for (const auto &Entry : NodeValues) {
    auto Root = binarysub::resolve_variable(
        SimpleType(const_cast<binarysub::TypeNode *>(Entry.first)));
    if (!Root || !Root->isVariableState()) {
      continue;
    }
    for (const ExtValuePtr &Value : Entry.second) {
      auto Mapped = V2N.find(Value);
      if (Mapped != V2N.end()) {
        auto MappedRoot = binarysub::resolve_variable(Mapped->second);
        if (!MappedRoot || MappedRoot.get() != Root.get()) {
          continue;
        }
      }
      ValueSelector Selector;
      std::string Error;
      if (tryMakeValueSelector(Value, Selector, Error)) {
        ByRoot[Root.get()].push_back({Selector, {}});
      }
    }
  }
  const auto &Store = instantiationProvenance();
  for (const auto &Entry : Store.ByNode) {
    auto Root = binarysub::resolve_variable(
        SimpleType(const_cast<binarysub::TypeNode *>(Entry.first)));
    if (!Root || !Root->isVariableState()) {
      continue;
    }
    for (const MergeListMember &Value : Entry.second) {
      auto Mapped = Store.ByRef.find(Value);
      if (Mapped != Store.ByRef.end()) {
        auto MappedRoot = binarysub::resolve_variable(
            SimpleType(const_cast<binarysub::TypeNode *>(Mapped->second)));
        if (!MappedRoot || MappedRoot.get() != Root.get()) {
          continue;
        }
      }
      ByRoot[Root.get()].push_back(Value);
    }
  }

  for (const binarysub::TypeNode *Root : Roots) {
    auto Found = ByRoot.find(Root);
    if (Found == ByRoot.end()) {
      continue;
    }
    auto &Members = Found->second;
    std::sort(Members.begin(), Members.end());
    Members.erase(std::unique(Members.begin(), Members.end()), Members.end());
    if (Members.size() < 2) {
      continue;
    }
    MergeListGroup Group;
    Group.members = std::move(Members);
    List.groups.push_back(std::move(Group));
  }

  std::sort(List.groups.begin(), List.groups.end(),
            [](const MergeListGroup &Left, const MergeListGroup &Right) {
              return Left.members.front() < Right.members.front();
            });
  for (std::size_t Index = 0; Index < List.groups.size(); ++Index) {
    List.groups[Index].id = "g" + std::to_string(Index);
  }
  return List;
}

void ConstraintsGenerator::registerNodeValue(const SimpleType &Node,
                                             const ExtValuePtr &Value) {
  auto Root = binarysub::resolve_variable(Node);
  if (!Root || !Root->isVariableState()) {
    return;
  }
  auto &Values = NodeValues[Root.get()];
  if (std::find(Values.begin(), Values.end(), Value) == Values.end()) {
    Values.push_back(Value);
  }
}

std::vector<MergeListMember>
ConstraintsGenerator::getValueMembers(const SimpleType &Node) const {
  auto Root = binarysub::resolve_variable(Node);
  if (!Root) {
    return {};
  }
  const auto &Store = instantiationProvenance();
  if (auto It = Store.ByNode.find(Root.get()); It != Store.ByNode.end()) {
    return It->second;
  }
  std::vector<MergeListMember> Members;
  auto It = NodeValues.find(Root.get());
  if (It == NodeValues.end()) {
    return Members;
  }
  for (const ExtValuePtr &Value : It->second) {
    auto Mapped = V2N.find(Value);
    if (Mapped != V2N.end()) {
      auto MappedRoot = binarysub::resolve_variable(Mapped->second);
      if (!MappedRoot || MappedRoot.get() != Root.get()) {
        continue;
      }
    }
    ValueSelector Selector;
    std::string Error;
    if (!tryMakeValueSelector(Value, Selector, Error)) {
      continue;
    }
    Members.push_back({Selector, {}});
  }
  return Members;
}

void ConstraintsGenerator::registerInstantiatedValue(
    const std::vector<MergeListMember> &SourceRefs, const SimpleType &Target,
    llvm::StringRef Callsite) {
  auto TargetRoot = binarysub::resolve_variable(Target);
  if (SourceRefs.empty() || !TargetRoot || !TargetRoot->isVariableState()) {
    return;
  }
  auto &Store = instantiationProvenance();
  for (const MergeListMember &Base : SourceRefs) {
    MergeListMember Ref = Base;
    Ref.Callsites.push_back(Callsite.str());
    auto Owner = Store.ByRef.emplace(Ref, TargetRoot.get());
    if (!Owner.second && Owner.first->second != TargetRoot.get()) {
      ++Store.Collisions;
      if (binarysub::env_flag("NOTDEC_MERGE_JOURNAL_DIAG")) {
        llvm::errs() << "[instantiated-key:collision] " << Ref.Value.stable
                     << " callsites=" << Ref.Callsites.size() << "\n";
      }
    }
    auto &Values = Store.ByNode[TargetRoot.get()];
    if (std::find(Values.begin(), Values.end(), Ref) == Values.end()) {
      Values.push_back(Ref);
    }
    applyPendingInstantiatedMerge(Ref, TargetRoot);
  }
}

SimpleType
ConstraintsGenerator::findInstantiatedNode(const MergeListMember &Value) const {
  const auto &Store = instantiationProvenance();
  auto Found = Store.ByRef.find(Value);
  if (Found == Store.ByRef.end()) {
    return nullptr;
  }
  return binarysub::resolve_variable(
      SimpleType(const_cast<binarysub::TypeNode *>(Found->second)));
}


void ConstraintsGenerator::setMergeGroups(
    std::vector<ResolvedMergeGroup> Groups) {
  MergeGroups = std::move(Groups);
  MergeGroupStates.assign(MergeGroups.size(), ListMergeGroupState{});
  PendingInstantiatedMerges.clear();
  for (std::size_t Index = 0; Index < MergeGroups.size(); ++Index) {
    for (const ResolvedInstantiatedMember &Member :
         MergeGroups[Index].Instantiated) {
      AllInstantiatedKeys.insert(Member.Member);
      auto &Pending = PendingInstantiatedMerges[Member.Member];
      if (std::find(Pending.begin(), Pending.end(), Index) == Pending.end()) {
        Pending.push_back(Index);
      }
    }
  }
}

void ConstraintsGenerator::mergeListPair(SimpleType From, SimpleType To) {
  auto FromRoot = binarysub::resolve_variable(From);
  auto ToRoot = binarysub::resolve_variable(To);
  if (!FromRoot || !ToRoot || FromRoot.get() == ToRoot.get()) {
    return;
  }
  auto *FromVar = FromRoot->getAsVariableState();
  auto *ToVar = ToRoot->getAsVariableState();
  if (FromVar == nullptr || ToVar == nullptr) {
    llvm::errs() << "Error: merge-list target is not a type variable\n";
    std::exit(1);
  }
  if (FromVar->level != ToVar->level || FromVar->size != ToVar->size) {
    llvm::errs() << "Error: merge-list group crosses level or size\n";
    std::exit(1);
  }

  binarysub::ConstraintContext Context;
  configureConstraintContext(Context);
  std::vector<std::pair<SimpleType, SimpleType>> PNDiffUnifies;
  auto Observer = [&](const SimpleType &Lhs, const SimpleType &Rhs) {
    PNDiffUnifies.push_back({Lhs, Rhs});
  };
  PNDiffUnifies.push_back({FromRoot, ToRoot});
  auto Result =
      binarysub::merge_variable_into(FromRoot, ToRoot, Observer, &Context);
  if (!Result) {
    llvm::errs() << "Error: merge-list merge failed: " << Result.error().msg
                 << "\n";
    std::exit(1);
  }
  for (const auto &[Lhs, Rhs] : PNDiffUnifies) {
    maybeUnifyPNDiffTypeVariablePair(Lhs, Rhs);
  }
  addMergeNode(FromRoot, ToRoot);
}

void ConstraintsGenerator::applyPreMergeGroups() {
  if (MergeGroups.empty()) {
    return;
  }
  MaterializingMergeTargets = true;
  std::size_t MergedPairs = 0;
  for (std::size_t GroupIndex = 0; GroupIndex < MergeGroups.size();
       ++GroupIndex) {
    const auto &Group = MergeGroups[GroupIndex];
    auto &State = MergeGroupStates[GroupIndex];
    std::vector<SimpleType> Roots;
    for (const ExtValuePtr &Value : Group.Real) {
      if (std::get_if<ConstantAddr>(&Value) != nullptr ||
          std::get_if<StackObject>(&Value) != nullptr ||
          std::get_if<HeapObject>(&Value) != nullptr) {
        llvm::errs() << "Error: this merge-list selector kind is not supported "
                        "yet (constant address / stack object / heap object)\n";
        std::exit(1);
      }
      auto *Owner = getExtValueFunction(Value);
      if (Owner != nullptr && SCCs.count(Owner) == 0) {
        llvm::errs() << "Error: merge-list value belongs to "
                     << Owner->getName() << ", outside this analysis unit\n";
        std::exit(1);
      }
      auto Node = getOrInsertNode(Value);
      if (!Node || !Node->isVariableState()) {
        llvm::errs() << "Error: merge-list target is not a type variable\n";
        std::exit(1);
      }
      auto Root = binarysub::resolve_variable(Node);
      if (std::find(Roots.begin(), Roots.end(), Root) == Roots.end()) {
        Roots.push_back(Root);
      }
    }
    if (Roots.empty()) {
      // Pure instantiated group: the first copy becomes the representative.
      continue;
    }
    auto *First = Roots.front()->getAsVariableState();
    if (First == nullptr) {
      llvm::errs() << "Error: merge-list group contains a non-variable\n";
      std::exit(1);
    }
    for (const auto &Root : Roots) {
      auto *Var = Root->getAsVariableState();
      if (Var == nullptr || Var->level != First->level ||
          Var->size != First->size) {
        llvm::errs() << "Error: merge-list group crosses level or size\n";
        std::exit(1);
      }
    }
    SimpleType Rep = Roots.front();
    for (const auto &Root : Roots) {
      if (Root->getAsVariableState()->id <
          Rep->getAsVariableState()->id) {
        Rep = Root;
      }
    }
    for (const auto &Root : Roots) {
      if (Root.get() == Rep.get()) {
        continue;
      }
      auto *Var = Root->getAsVariableState();
      if (!Var->lowerBounds.empty() || !Var->upperBounds.empty()) {
        llvm::errs() << "Error: merge-list target already has bounds; "
                        "pre-merge must run before constraints\n";
        std::exit(1);
      }
      mergeListPair(Root, Rep);
      ++MergedPairs;
    }
    State.Representative = Rep;
    State.ResolvedMembers = Roots.size();
  }
  MaterializingMergeTargets = false;
  llvm::errs() << "Info: list mode pre-merged " << MergedPairs
               << " variable pair(s)\n";
}

void ConstraintsGenerator::applyPendingInstantiatedMerge(
    const MergeListMember &Ref, const SimpleType &Target) {
  ResolvedInstantiatedKeys.insert(Ref);
  auto Pending = PendingInstantiatedMerges.find(Ref);
  if (Pending == PendingInstantiatedMerges.end()) {
    return;
  }
  auto TargetRoot = binarysub::resolve_variable(Target);
  if (!TargetRoot || !TargetRoot->isVariableState()) {
    return;
  }
  for (std::size_t GroupIndex : Pending->second) {
    auto &State = MergeGroupStates[GroupIndex];
    if (!State.Representative) {
      State.Representative = TargetRoot;
      State.ResolvedMembers = 1;
      continue;
    }
    auto Rep = binarysub::resolve_variable(State.Representative);
    if (!Rep) {
      State.Representative = TargetRoot;
      State.ResolvedMembers = 1;
      continue;
    }
    if (Rep.get() == TargetRoot.get()) {
      continue;
    }
    auto *RepVar = Rep->getAsVariableState();
    auto *TargetVar = TargetRoot->getAsVariableState();
    if (RepVar == nullptr || TargetVar == nullptr ||
        RepVar->level != TargetVar->level ||
        RepVar->size != TargetVar->size) {
      llvm::errs() << "Error: merge-list group crosses level or size\n";
      std::exit(1);
    }
    if (TargetVar->id < RepVar->id) {
      mergeListPair(Rep, TargetRoot);
      State.Representative = TargetRoot;
    } else {
      mergeListPair(TargetRoot, Rep);
    }
    ++State.ResolvedMembers;
    ++InstantiatedMergePairs;
  }
}
void ConstraintsGenerator::validateInstantiatedMerges() const {
  if (!ListMode || AllInstantiatedKeys.empty()) {
    return;
  }
  std::vector<MergeListMember> Missing;
  for (const MergeListMember &Key : AllInstantiatedKeys) {
    if (ResolvedInstantiatedKeys.count(Key) == 0) {
      Missing.push_back(Key);
    }
  }
  if (Missing.empty()) {
    return;
  }
  llvm::errs() << "Error: " << Missing.size()
               << " instantiated merge-list member(s) were never created\n";
  for (std::size_t I = 0; I < Missing.size() && I < 8; ++I) {
    const MergeListMember &Key = Missing[I];
    llvm::errs() << "  " << Key.Value.stable << " callsites=";
    for (const std::string &Callsite : Key.Callsites) {
      llvm::errs() << "[" << Callsite << "]";
    }
    auto Pending = PendingInstantiatedMerges.find(Key);
    if (Pending != PendingInstantiatedMerges.end()) {
      for (std::size_t GroupIndex : Pending->second) {
        llvm::errs() << " group=" << MergeGroups[GroupIndex].Id;
      }
    }
    llvm::errs() << "\n";
  }
  std::abort();
}

} // namespace notdec::mlsub
