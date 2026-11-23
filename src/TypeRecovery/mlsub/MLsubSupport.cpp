
#include <cstdlib>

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
#include "Utils/Files.h"
#include "Utils/WorkDir.h"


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


bool diagEnabled(llvm::StringRef Name) {
  return binarysub::diag_enabled(Name.str().c_str());
}

// Ablation switch NOTDEC_MEM_PTR_SINGLE=covariant|contravariant: keep only a
// single pointer parameter.  Every memory access then contributes the accessed
// type to that one slot instead of to a separate read or write half, so the
// pointer type carries a single variance (see ptrVariance in
// binarysub/src/binarysub-core.cpp, which propagates the halves accordingly).
// Unset keeps the read/write split, so the default configuration is untouched.
enum class PtrSingleMode { Off, Covariant, Contravariant };

static PtrSingleMode ptrSingleMode() {
  static const PtrSingleMode Mode = [] {
    const char *Value = std::getenv("NOTDEC_MEM_PTR_SINGLE");
    if (Value == nullptr) {
      return PtrSingleMode::Off;
    }
    const std::string Text(Value);
    if (Text == "covariant") {
      return PtrSingleMode::Covariant;
    }
    if (Text == "contravariant") {
      return PtrSingleMode::Contravariant;
    }
    return PtrSingleMode::Off;
  }();
  return Mode;
}

// Store=true for a write access: the split design emits a PtrStore capability,
// the single-parameter modes emit the one slot they keep for both directions.
binarysub::SimpleType ptrAccessCapability(binarysub::SimpleType To,
                                          unsigned BitSize, bool Store) {
  switch (ptrSingleMode()) {
  case PtrSingleMode::Covariant:
    return binarysub::make_ptr_load(To, BitSize);
  case PtrSingleMode::Contravariant:
    return binarysub::make_ptr_store(To, BitSize);
  case PtrSingleMode::Off:
    break;
  }
  return Store ? binarysub::make_ptr_store(To, BitSize)
               : binarysub::make_ptr_load(To, BitSize);
}


static_assert(sizeof(ExtValuePtr) > 2 * sizeof(void *),
              "ExtValuePtr became small enough to revisit inline value handles");




struct UTypeVariableDetail {
  std::string Name;
  std::uint32_t Id = 0;
  std::uint32_t Size = 0;
  std::set<std::uint32_t> OriginIds;
};

struct VarOriginEntry {
  UTypeVariableDetail Detail;
  std::set<std::string> RootLabels;
};

std::string formatExtValueMappingLabel(
    ExtValuePtr Value, ExtValueLabelCache *Cache = nullptr);
std::string formatExtValueList(const std::set<ExtValuePtr> &Values,
                               ExtValueLabelCache *Cache);
std::string formatOriginIdSummary(const std::set<std::uint32_t> &OriginIds);
void appendVarOriginEntries(std::map<std::uint32_t, VarOriginEntry> &Entries,
                            const binarysub::UTypePtr &Ty,
                            llvm::StringRef RootLabel);

void appendDebugValueTypes(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>> &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(join(DebugDir.str(), kValueTypesFile.str()), EC,
                           llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Error printing to " << kValueTypesFile << ", "
                 << EC.message() << "\n";
    return;
  }

  // A Redis SCC can produce multi-megabyte UType strings for hundreds of
  // thousands of values. Keeping every completed line until the final sort
  // retained the whole 15 GB ValueTypes file in memory. The line prefix is the
  // polarity plus stable value label; sort that small key, then format and
  // write one full UType line at a time.
  struct DebugValueTypeEntry {
    std::string SortPrefix;
    SimpleType Type;
  };
  std::vector<DebugValueTypeEntry> Entries;
  Entries.reserve(V2N.size());
  for (const auto &Ent : V2N) {
    std::string Prefix =
        ContraVariantValues.count(Ent.first) == 0 ? "[+] " : "[-] ";
    Prefix += formatExtValueMappingLabel(Ent.first, DebugLabelCache);
    Entries.push_back({std::move(Prefix), Ent.second});
  }
  std::sort(Entries.begin(), Entries.end(),
            [](const DebugValueTypeEntry &Lhs,
               const DebugValueTypeEntry &Rhs) {
              return Lhs.SortPrefix < Rhs.SortPrefix;
            });

  auto findSolvedType = [&](const DebugValueTypeEntry &Entry, bool Pos)
      -> binarysub::UTypePtr {
    if (!Entry.Type->isVariableState()) {
      return nullptr;
    }
    auto It = Res.find(binarysub::PolarVar{.var = Entry.Type, .pos = Pos});
    if (It == Res.end() || !It->second) {
      return nullptr;
    }
    return It->second;
  };

  // Build one printer for the whole SCC section. This lets a recursive record
  // shared by many value rows be declared once before the rows instead of
  // repeating the same declaration in every printType() result.
  std::vector<binarysub::UTypePtr> PrintRoots;
  PrintRoots.reserve(Entries.size() * 2 + (SolveMemory ? 1 : 0));
  for (const auto &Entry : Entries) {
    if (auto Lower = findSolvedType(Entry, true)) {
      PrintRoots.push_back(Lower);
    }
    if (auto Upper = findSolvedType(Entry, false)) {
      PrintRoots.push_back(Upper);
    }
  }
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    if (It != Res.end() && It->second) {
      PrintRoots.push_back(It->second);
    }
  }
  binarysub::UTypePrintSession PrintSession(PrintRoots);

  auto formatSolvedType = [&](const DebugValueTypeEntry &Entry, bool Pos) {
    if (!Entry.Type->isVariableState()) {
      return binarysub::debug_string(Entry.Type);
    }
    auto It = Res.find(binarysub::PolarVar{.var = Entry.Type, .pos = Pos});
    if (It == Res.end() || !It->second) {
      return std::string("<null>");
    }
    return PrintSession.print(It->second);
  };
  auto formatLine = [&](const DebugValueTypeEntry &Entry) {
    return Entry.SortPrefix + " => lower=" + formatSolvedType(Entry, true) +
           " ; upper=" + formatSolvedType(Entry, false);
  };
  auto writeEntry = [&](const DebugValueTypeEntry &Entry) {
    Out << Entry.SortPrefix << " => lower=" << formatSolvedType(Entry, true)
        << " ; upper=" << formatSolvedType(Entry, false) << "\n";
  };

  Out << "## SCC: " << SCCName << "\n";
  if (PrintSession.hasDeclarations()) {
    Out << "### Shared UTypes\n";
    Out << PrintSession.printDeclarations() << "\n";
  }
  for (std::size_t Begin = 0; Begin < Entries.size();) {
    std::size_t End = Begin + 1;
    while (End < Entries.size() &&
           Entries[End].SortPrefix == Entries[Begin].SortPrefix) {
      ++End;
    }
    if (End == Begin + 1) {
      writeEntry(Entries[Begin]);
    } else {
      // Stable labels should be unique. If malformed input produces a
      // collision, retain the old full-line lexicographic order locally.
      std::vector<std::string> CollisionLines;
      CollisionLines.reserve(End - Begin);
      for (std::size_t Index = Begin; Index < End; ++Index) {
        CollisionLines.push_back(formatLine(Entries[Index]));
      }
      std::sort(CollisionLines.begin(), CollisionLines.end());
      for (const auto &Line : CollisionLines) {
        Out << Line << "\n";
      }
    }
    Begin = End;
  }
  // `[memory]` sorts after the `[+]` and `[-]` value prefixes, so streaming it
  // last preserves the previous complete-file order.
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    Out << "[memory] <memory> => ";
    if (It == Res.end() || !It->second) {
      Out << "<null>";
    } else {
      Out << PrintSession.print(It->second);
    }
    Out << "\n";
  }
  Out << "\n";
}

void appendDebugVarOrigins(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>> &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache,
    const std::vector<std::string> *BoundOriginDescriptions) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(join(DebugDir.str(), kVarOriginsFile.str()), EC,
                           llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Error printing to " << kVarOriginsFile << ", "
                 << EC.message() << "\n";
    return;
  }

  auto getPol = [&](ExtValuePtr V) { return !ContraVariantValues.count(V); };
  std::map<std::uint32_t, VarOriginEntry> Entries;

  for (const auto &Ent : V2N) {
    if (!Ent.second->isVariableState()) {
      continue;
    }
    bool Pol = getPol(Ent.first);
    auto It = Res.find(binarysub::PolarVar{.var = Ent.second, .pos = Pol});
    if (It == Res.end() || !It->second) {
      continue;
    }
    appendVarOriginEntries(
        Entries, It->second,
        formatExtValueMappingLabel(Ent.first, DebugLabelCache));
  }
  if (SolveMemory) {
    auto It = Res.find(PolMem);
    if (It != Res.end() && It->second) {
      appendVarOriginEntries(Entries, It->second, "<memory>");
    }
  }

  Out << "## SCC: " << SCCName << "\n";
  if (Entries.empty()) {
    Out << "No UType variables in this SCC.\n\n";
    return;
  }

  for (const auto &[Id, Entry] : Entries) {
    const auto &Detail = Entry.Detail;
    Out << "ut#" << Id << " " << Detail.Name << " ; size=" << Detail.Size
        << " ; origins=" << formatOriginIdSummary(Detail.OriginIds) << "\n";
    Out << "  appears-in: " << llvm::join(Entry.RootLabels, " | ") << "\n";
    for (auto OriginId : Detail.OriginIds) {
      Out << "  vs#" << OriginId << " => ";
      if (auto It = OriginalVariableSources.find(OriginId);
          It != OriginalVariableSources.end()) {
        Out << formatExtValueList(It->second, DebugLabelCache);
      } else {
        Out << "<unknown>";
      }
      Out << "\n";
    }
    Out << "\n";
  }

#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // Which host constraint introduced each surviving bound.  A field of the
  // converted HType points at a UType variable whose origins are the vs# ids
  // printed above; the entries below say which ptr-add / access put the bound
  // there in the first place.
  {
    std::map<std::uint32_t, SimpleType> VarsById;
    for (const auto &Ent : V2N) {
      auto *State = Ent.second ? Ent.second->getAsVariableState() : nullptr;
      if (State != nullptr && State->mergedInto == nullptr) {
        VarsById[State->id] = Ent.second;
      }
    }
    std::set<std::uint32_t> UsedOrigins;
    std::ostringstream Body;
    auto dumpSide = [&](const SimpleType &Var, llvm::StringRef Side,
                        const std::vector<SimpleType> &Bounds,
                        const std::vector<std::shared_ptr<const binarysub::SmallIdSet>>
                            &Origins) {
      for (std::size_t I = 0; I < Origins.size() && I < Bounds.size(); ++I) {
        const auto &Set = Origins[I];
        if (!Set || Set->empty()) {
          continue;
        }
        std::string BoundText = binarysub::debug_string(Bounds[I]);
        if (BoundText.size() > 160) {
          BoundText.resize(160);
          BoundText += "...";
        }
        Body << "vs#" << Var->getAsVariableState()->id << " " << Side.str()
             << "[" << I << "] " << BoundText << "\n    origins=[";
        for (auto OriginId : *Set) {
          Body << "o#" << OriginId << " ";
          UsedOrigins.insert(OriginId);
        }
        Body << "]\n";
      }
    };
    for (const auto &[Id, Var] : VarsById) {
      auto *State = Var->getAsVariableState();
      dumpSide(Var, "lower", State->lowerBounds, State->lowerBoundOrigins);
      dumpSide(Var, "upper", State->upperBounds, State->upperBoundOrigins);
    }
    if (!UsedOrigins.empty()) {
      Out << "## Bound origins\n";
      Out << Body.str();
      Out << "## Bound origin legend\n";
      for (auto OriginId : UsedOrigins) {
        Out << "o#" << OriginId << " = ";
        if (BoundOriginDescriptions != nullptr &&
            OriginId < BoundOriginDescriptions->size()) {
          Out << (*BoundOriginDescriptions)[OriginId];
        } else {
          Out << "<unknown>";
        }
        Out << "\n";
      }
      Out << "\n";
    }
  }
#endif
}

void writeCallSlotMergeDecisions(llvm::StringRef Path, const AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                 << "\n";
    return;
  }

  std::size_t Total = 0;
  std::map<std::string, std::size_t> DecisionCounts;
  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    for (const auto &Decision : Data.Generator->CallSlotMergeDecisions) {
      ++Total;
      ++DecisionCounts[Decision.Decision];
    }
  }

  Out << "# Call slot merge decisions\n\n";
  Out << "total: " << Total << "\n";
  for (const auto &[Decision, Count] : DecisionCounts) {
    Out << Decision << ": " << Count << "\n";
  }
  Out << "\n";

  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr ||
        Data.Generator->CallSlotMergeDecisions.empty()) {
      continue;
    }
    Out << "## SCC: " << Data.SCCName << "\n\n";
    std::size_t Index = 0;
    for (const auto &Decision : Data.Generator->CallSlotMergeDecisions) {
      Out << "### Decision " << ++Index << "\n";
      Out << "transaction: " << Decision.TransactionId << "\n";
      Out << "target: " << Decision.Target << "\n";
      Out << "policy: " << Decision.Policy << "\n";
      Out << "decision: " << Decision.Decision << "\n";
      Out << "reason: " << Decision.Reason << "\n";
      Out << "formal: " << Decision.Formal << "\n";
      Out << "touched-nodes: " << Decision.TouchedNodes << "\n";
      Out << "entries:\n";
      for (const auto &Entry : Decision.Entries) {
        Out << "  - " << Entry << "\n";
      }
      Out << "roots:\n";
      for (const auto &Root : Decision.Roots) {
        Out << "  - " << Root << "\n";
      }
      Out << "recursive-merges:\n";
      for (const auto &Merge : Decision.RecursiveMerges) {
        Out << "  - " << Merge << "\n";
      }
      Out << "\n";
    }
  }
}

llvm::StringRef
localSubtypeMergeModeName(ConstraintsGenerator::LocalSubtypeMergeMode Mode) {
  switch (Mode) {
  case ConstraintsGenerator::LocalSubtypeMergeMode::StructPointer:
    return "struct-pointer";
  case ConstraintsGenerator::LocalSubtypeMergeMode::Pointer:
    return "pointer";
  case ConstraintsGenerator::LocalSubtypeMergeMode::AllLocal:
    return "all-local";
  case ConstraintsGenerator::LocalSubtypeMergeMode::None:
    return "none";
  }
  llvm_unreachable("unknown local subtype merge mode");
}

void writeLocalSubtypeMergeStats(llvm::StringRef Path, const AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                 << "\n";
    return;
  }

  std::size_t Checks = 0;
  std::size_t BasicCandidates = 0;
  std::size_t SameFunctionCandidates = 0;
  std::size_t PointerCandidates = 0;
  std::size_t Accepted = 0;
  std::size_t RefusedByNone = 0;
  std::size_t ReplaceBoundMergeEvents = 0;
  std::size_t AuxiliaryMergeEvents = 0;
  std::size_t EarlyCallMerged = 0;
  std::map<std::string, std::size_t> SubtypeFailures;
  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    Checks += Data.Generator->LocalSubtypeHookChecks;
    BasicCandidates += Data.Generator->LocalSubtypeBasicCandidates;
    SameFunctionCandidates +=
        Data.Generator->LocalSubtypeSameFunctionCandidates;
    PointerCandidates += Data.Generator->LocalSubtypePointerCandidates;
    Accepted += Data.Generator->LocalSubtypeAccepted;
    RefusedByNone += Data.Generator->LocalSubtypeRefusedNoLocalMode;
    ReplaceBoundMergeEvents +=
        Data.Generator->LocalSubtypeReplaceBoundMergeEvents;
    AuxiliaryMergeEvents += Data.Generator->LocalSubtypeAuxiliaryMergeEvents;
    EarlyCallMerged += Data.Generator->EarlyCallInterfaceMerged;
    for (const auto &[Reason, Count] :
         Data.Generator->SubtypeConstraintFailures) {
      SubtypeFailures[Reason] += Count;
    }
  }

  Out << "# Local subtype merge experiment\n\n";
  Out << "hook-checks: " << Checks << "\n";
  Out << "same-level-size-candidates: " << BasicCandidates << "\n";
  Out << "same-function-candidates: " << SameFunctionCandidates << "\n";
  Out << "pointer-candidates: " << PointerCandidates << "\n";
  Out << "refused-by-mode-none: " << RefusedByNone << "\n";
  Out << "accepted: " << Accepted << "\n";
  Out << "policy-replace-bound-merge-events: " << ReplaceBoundMergeEvents
      << "\n";
  Out << "policy-auxiliary-merge-events: " << AuxiliaryMergeEvents << "\n";
  Out << "policy-merge-events: "
      << ReplaceBoundMergeEvents + AuxiliaryMergeEvents << "\n\n";
  Out << "early-call-interface-merged: " << EarlyCallMerged << "\n\n";
  Out << "subtype-constraint-failures: ";
  std::size_t TotalSubtypeFailures = 0;
  for (const auto &[_, Count] : SubtypeFailures) {
    TotalSubtypeFailures += Count;
  }
  Out << TotalSubtypeFailures << "\n";
  for (const auto &[Reason, Count] : SubtypeFailures) {
    Out << "  - " << Count << " x " << Reason << "\n";
  }
  Out << "\n";

  for (const auto &Data : AG.AllSCCs) {
    if (Data.Generator == nullptr) {
      continue;
    }
    const auto &G = *Data.Generator;
    Out << "## SCC: " << Data.SCCName << "\n";
    Out << "mode: " << localSubtypeMergeModeName(G.LocalSubtypeMode) << "\n";
    Out << "hook-checks: " << G.LocalSubtypeHookChecks << "\n";
    Out << "same-level-size-candidates: " << G.LocalSubtypeBasicCandidates
        << "\n";
    Out << "same-function-candidates: " << G.LocalSubtypeSameFunctionCandidates
        << "\n";
    Out << "pointer-candidates: " << G.LocalSubtypePointerCandidates << "\n";
    Out << "accepted: " << G.LocalSubtypeAccepted << "\n";
    Out << "policy-replace-bound-merge-events: "
        << G.LocalSubtypeReplaceBoundMergeEvents << "\n";
    Out << "policy-auxiliary-merge-events: "
        << G.LocalSubtypeAuxiliaryMergeEvents << "\n";
    Out << "policy-merge-events: "
        << G.LocalSubtypeReplaceBoundMergeEvents +
               G.LocalSubtypeAuxiliaryMergeEvents
        << "\n\n";
    Out << "early-call-interface-enabled: "
        << (G.EnableEarlyCallInterfaceMerge ? "true" : "false") << "\n";
    Out << "early-call-interface-merged: " << G.EarlyCallInterfaceMerged
        << "\n\n";
    std::size_t SCCSubtypeFailures = 0;
    for (const auto &[_, Count] : G.SubtypeConstraintFailures) {
      SCCSubtypeFailures += Count;
    }
    Out << "subtype-constraint-failures: " << SCCSubtypeFailures << "\n";
    for (const auto &[Reason, Count] : G.SubtypeConstraintFailures) {
      Out << "  - " << Count << " x " << Reason << "\n";
    }
    Out << "\n";
  }
}

std::string formatTypeBuilderRootLabel(ExtValuePtr Value) {
  return toStableString(Value);
}

std::string sanitizeTraceText(llvm::StringRef Text) {
  std::string Result = Text.str();
  for (char &Ch : Result) {
    if (Ch == '\n' || Ch == '\r' || Ch == '\t') {
      Ch = ' ';
    }
  }
  return Result;
}

std::string formatExtValueMappingLabel(ExtValuePtr Value,
                                       ExtValueLabelCache *Cache) {
  if (Cache != nullptr) {
    if (auto It = Cache->find(Value); It != Cache->end()) {
      return It->second;
    }
  }

  std::string Stable = toStableString(Value);
  if (notdec::isFastWorkDir()) {
    if (Cache != nullptr) {
      Cache->emplace(std::move(Value), Stable);
    }
    return Stable;
  }

  std::string Verbose = sanitizeTraceText(toString(Value, true));
  std::string Result;
  if (Stable.empty()) {
    Result = std::move(Verbose);
  } else if (Verbose.empty() || Verbose == Stable) {
    Result = std::move(Stable);
  } else {
    Result = Stable + " (" + Verbose + ")";
  }
  if (Cache != nullptr) {
    Cache->emplace(std::move(Value), Result);
  }
  return Result;
}

void collectUTypeVariableDetailsImpl(
    const binarysub::UTypePtr &Ty, std::unordered_map<std::uint32_t, UTypeVariableDetail> &Out,
    std::unordered_set<const binarysub::UType *> &Seen) {
  if (!Ty || !Seen.insert(Ty).second) {
    return;
  }

  std::visit(
      [&](auto const &Node) {
        using T = std::decay_t<decltype(Node)>;
        if constexpr (std::is_same_v<T, binarysub::UTypeVariable>) {
          auto &Entry = Out[Node.id];
          Entry.Name = Node.name;
          Entry.Id = Node.id;
          Entry.Size = Node.size;
          Entry.OriginIds.insert(Node.originIds.begin(), Node.originIds.end());
        } else if constexpr (std::is_same_v<T, binarysub::UFunctionType>) {
          for (const auto &Arg : Node.args) {
            collectUTypeVariableDetailsImpl(Arg, Out, Seen);
          }
          collectUTypeVariableDetailsImpl(Node.result, Out, Seen);
        } else if constexpr (std::is_same_v<T, binarysub::UUnion> ||
                             std::is_same_v<T, binarysub::UInter>) {
          for (const auto &Term : Node.types) {
            collectUTypeVariableDetailsImpl(Term, Out, Seen);
          }
        } else if constexpr (std::is_same_v<T, binarysub::URecordType>) {
          for (const auto &[_, FieldTy] : Node.fields) {
            collectUTypeVariableDetailsImpl(FieldTy, Out, Seen);
          }
        } else if constexpr (std::is_same_v<T, binarysub::URecursiveType>) {
          collectUTypeVariableDetailsImpl(Node.body, Out, Seen);
        } else if constexpr (std::is_same_v<T, binarysub::UPointerType>) {
          collectUTypeVariableDetailsImpl(Node.load, Out, Seen);
          collectUTypeVariableDetailsImpl(Node.store, Out, Seen);
        }
      },
      Ty->v);
}

std::unordered_map<std::uint32_t, UTypeVariableDetail>
collectUTypeVariableDetails(const binarysub::UTypePtr &Ty) {
  std::unordered_map<std::uint32_t, UTypeVariableDetail> Details;
  std::unordered_set<const binarysub::UType *> Seen;
  collectUTypeVariableDetailsImpl(Ty, Details, Seen);
  return Details;
}

std::string formatExtValueList(const std::set<ExtValuePtr> &Values,
                               ExtValueLabelCache *Cache) {
  if (Values.empty()) {
    return "<none>";
  }
  std::vector<std::string> Labels;
  Labels.reserve(Values.size());
  for (const auto &Value : Values) {
    Labels.push_back(formatExtValueMappingLabel(Value, Cache));
  }
  std::sort(Labels.begin(), Labels.end());
  return llvm::join(Labels, " | ");
}

std::string formatOriginIdSummary(const std::set<std::uint32_t> &OriginIds) {
  std::string Summary;
  bool First = true;
  for (auto OriginId : OriginIds) {
    if (!First) {
      Summary += ",";
    }
    First = false;
    Summary += "vs#" + std::to_string(OriginId);
  }
  if (Summary.empty()) {
    return "<none>";
  }
  return Summary;
}

void appendVarOriginEntries(
    std::map<std::uint32_t, VarOriginEntry> &Entries, const binarysub::UTypePtr &Ty,
    llvm::StringRef RootLabel) {
  auto Details = collectUTypeVariableDetails(Ty);
  for (const auto &[Id, Detail] : Details) {
    auto &Entry = Entries[Id];
    Entry.Detail = Detail;
    Entry.RootLabels.insert(RootLabel.str());
  }
}

std::shared_ptr<ConstraintsGenerator> getFuncCG(AllGraphs &AG,
                                                const llvm::Function *F) {
  auto *CGN = AG.CG->getOrInsertFunction(const_cast<llvm::Function *>(F));
  const auto It = AG.Func2SCCIndex.find(CGN);
  // A node without an SCC has no summary (the call graph may gain nodes after
  // the partition was built).  The index itself is checked as well: a stale
  // entry must degrade to "no summary" instead of throwing out of range.
  if (It == AG.Func2SCCIndex.end() || It->second >= AG.AllSCCs.size()) {
    return nullptr;
  }
  return AG.AllSCCs[It->second].Generator;
}

struct PNDiffStateInfo {
  std::string State;
  unsigned long NodeId = 0;
};

std::string formatPNDiffStateInfo(const PNDiffStateInfo &Info) {
  return Info.State + "#" + std::to_string(Info.NodeId);
}

std::optional<PNDiffStateInfo> getPNDiffStateInfo(ConstraintsGenerator &CG,
                                                  ExtValuePtr Val) {
  auto *Node = CG.getPNINodeOrNull(Val);
  if (Node == nullptr || !Node->isPNRelated()) {
    return std::nullopt;
  }
  if (Node->isPointer() || Node->isNull()) {
    return PNDiffStateInfo{
        .State = "ptr",
        .NodeId = Node->getId(),
    };
  }
  if (Node->isNumber()) {
    return PNDiffStateInfo{
        .State = "num",
        .NodeId = Node->getId(),
    };
  }
  return PNDiffStateInfo{
      .State = "unknown",
      .NodeId = Node->getId(),
  };
}

std::string joinParts(const std::vector<std::string> &Parts) {
  std::string Result;
  for (size_t I = 0; I < Parts.size(); ++I) {
    if (I != 0) {
      Result += ", ";
    }
    Result += Parts[I];
  }
  return Result;
}

std::optional<std::string>
formatInstructionPNDiffComment(ConstraintsGenerator &CG,
                               const llvm::Instruction &Inst) {
  std::vector<std::string> Parts;
  if (!Inst.getType()->isVoidTy()) {
    if (auto State = getPNDiffStateInfo(
            CG, const_cast<llvm::Instruction *>(&Inst))) {
      Parts.push_back("result=" + formatPNDiffStateInfo(*State));
    }
  }
  for (unsigned I = 0; I < Inst.getNumOperands(); ++I) {
    ExtValuePtr Op = Inst.getOperand(I);
    llvmValue2ExtVal(Op, const_cast<llvm::Instruction *>(&Inst), I);
    if (auto State = getPNDiffStateInfo(CG, Op)) {
      Parts.push_back("op" + std::to_string(I) + "=" +
                      formatPNDiffStateInfo(*State));
    }
  }
  if (Parts.empty()) {
    return std::nullopt;
  }
  return "pndiff: " + joinParts(Parts);
}

std::optional<std::string>
formatFunctionPNDiffComment(ConstraintsGenerator &CG, const llvm::Function &F) {
  std::vector<std::string> Parts;
  if (!F.getReturnType()->isVoidTy()) {
    if (auto State = getPNDiffStateInfo(
            CG, ReturnValue{.Func = const_cast<llvm::Function *>(&F)})) {
      Parts.push_back("ret=" + formatPNDiffStateInfo(*State));
    }
  }
  unsigned ArgIndex = 0;
  for (auto &Arg : F.args()) {
    if (auto State =
            getPNDiffStateInfo(CG, const_cast<llvm::Argument *>(&Arg))) {
      Parts.push_back("arg" + std::to_string(ArgIndex) + "=" +
                      formatPNDiffStateInfo(*State));
    }
    ++ArgIndex;
  }
  if (Parts.empty()) {
    return std::nullopt;
  }
  return "pndiff: " + joinParts(Parts);
}

std::string formatConstraintStateSummary(ConstraintsGenerator &CG,
                                         const ConsNode &Cons) {
  auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
  auto formatStateOrUnknown = [&](PNIValue Val) {
    auto State = getPNDiffStateInfo(CG, CG.getPNIExtValue(Val));
    if (!State) {
      return std::string("unknown");
    }
    return formatPNDiffStateInfo(*State);
  };
  auto ResultState = formatStateOrUnknown(Nodes[2]);
  auto LeftState = formatStateOrUnknown(Nodes[0]);
  auto RightState = formatStateOrUnknown(Nodes[1]);
  return "result=" + ResultState + ", op0=" + LeftState +
         ", op1=" + RightState;
}

bool constraintHasUnknownState(ConstraintsGenerator &CG, const ConsNode &Cons) {
  auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
  for (PNIValue Val : Nodes) {
    auto State = getPNDiffStateInfo(CG, CG.getPNIExtValue(Val));
    if (!State || State->State == "unknown") {
      return true;
    }
  }
  return false;
}

void writePNDiffWarnings(const std::string &Path, AllGraphs &AG,
                         bool PrependBlankLine) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC,
                           llvm::sys::fs::OF_Text | llvm::sys::fs::OF_Append);
  if (EC) {
    llvm::errs() << "Cannot open PNDiff warning output file " << Path << ": "
                 << EC.message() << "\n";
    std::abort();
  }

  if (PrependBlankLine) {
    Out << "\n";
  }
  Out << "# Residual PNDiff constraints after solve\n\n";
  bool AnyResidual = false;

  for (auto &Data : AG.AllSCCs) {
    if (!Data.Generator || Data.Generator->PG.Constraints.empty()) {
      continue;
    }

    auto &CG = *Data.Generator;
    bool WroteSCCHeader = false;
    for (const auto &Cons : CG.PG.Constraints) {
      if (!constraintHasUnknownState(CG, Cons)) {
        continue;
      }
      if (!WroteSCCHeader) {
        AnyResidual = true;
        WroteSCCHeader = true;
        Out << "## SCC: " << Data.SCCName << "\n";
      }
      auto Nodes = const_cast<ConsNode &>(Cons).getNodes();
      Out << "kind: " << (Cons.isAdd() ? "Add" : "Sub") << "\n";
      Out << "inst: " << formatPNDiffInstruction(Cons.getInst()) << "\n";
      Out << "result: " << toStableString(CG.getPNIExtValue(Nodes[2])) << "\n";
      Out << "op0: " << toStableString(CG.getPNIExtValue(Nodes[0])) << "\n";
      Out << "op1: " << toStableString(CG.getPNIExtValue(Nodes[1])) << "\n";
      Out << "state: " << formatConstraintStateSummary(CG, Cons) << "\n\n";
    }
  }

  if (!AnyResidual) {
    Out << "No residual Add/Sub constraints with unknown state after solve.\n";
  }
}

class PNDiffAnnotationWriter : public llvm::AssemblyAnnotationWriter {
  AllGraphs &AG;

public:
  explicit PNDiffAnnotationWriter(AllGraphs &AG) : AG(AG) {}

  void emitFunctionAnnot(const llvm::Function *F,
                         llvm::formatted_raw_ostream &OS) override {
    auto CG = getFuncCG(AG, F);
    if (!CG) {
      return;
    }
    auto Comment = formatFunctionPNDiffComment(*CG, *F);
    if (!Comment) {
      return;
    }
    OS << "; " << *Comment << "\n";
  }

  void printInfoComment(const llvm::Value &V,
                        llvm::formatted_raw_ostream &OS) override {
    auto *Inst = llvm::dyn_cast<llvm::Instruction>(&V);
    if (Inst == nullptr) {
      return;
    }
    auto CG = getFuncCG(AG, Inst->getFunction());
    if (!CG) {
      return;
    }
    auto Comment = formatInstructionPNDiffComment(*CG, *Inst);
    if (!Comment) {
      return;
    }
    OS << "; " << *Comment;
  }
};

void writePNDiffAnnotatedModule(const llvm::Module &M, const std::string &Path,
                                AllGraphs &AG) {
  std::error_code EC;
  llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Cannot open PNDiff annotated IR output file " << Path
                 << ": " << EC.message() << "\n";
    std::abort();
  }
  PNDiffAnnotationWriter Writer(AG);
  M.print(Out, &Writer);
}

// True when `Name` ends in one of the generic allocator entry points.  The
// name is matched component-wise because the microsub2 lifter does not call
// `malloc` directly: calls go through IDA-named PLT stubs
// (`ida_malloc_0x37b0`, `ida__calloc_0x39f0`, ...) or through the synthesized
// opaque-import declarations
// (`__microsub2_opaque_import___imp_malloc_r64_a1_sig_ri64_ai64`).  An exact
// string comparison therefore never matched anything and no generic malloc
// wrapper was ever detected in the microsub2 corpus (all 534 coreutils work
// dirs reported "No generic malloc wrappers detected"), which left
// allocation-site types unified and mixed.
bool isGenericAllocatorName(llvm::StringRef Name) {
  auto isAllocatorComponent = [](llvm::StringRef Component) {
    return Component == "malloc" || Component == "calloc" ||
           Component == "realloc" || Component == "reallocarray" ||
           Component == "recallocarray" || Component == "strdup" ||
           Component == "strndup";
  };
  llvm::StringRef Rest = Name;
  while (!Rest.empty()) {
    auto [Head, Tail] = Rest.split('_');
    if (!Head.empty() && isAllocatorComponent(Head)) {
      return true;
    }
    Rest = Tail;
  }
  return false;
}

bool isMallocWrapperAllocator(const llvm::Function *F) {
  if (F == nullptr || !F->hasName()) {
    return false;
  }
  // Generic allocator entry points whose pure forwarding wrappers can be
  // treated as polymorphic. The use checker below still rejects any function
  // that initializes or otherwise touches the returned memory, so adding the
  // realloc/strdup family only extends detection to the same wrapper shape
  // already accepted for malloc/calloc (tmux's xrealloc/xstrdup etc.).
  // The lifted IR names the import thunks with a leading underscore
  // (_malloc/_realloc), so normalise before the name table lookup; without this
  // coreutils' xmalloc (whose body calls _malloc) is not recognised, its
  // allocation flow breaks and the wrapper is not marked polymorphic.
  llvm::StringRef Name = F->getName();
  while (!Name.empty() && Name.front() == '_') {
    Name = Name.drop_front();
  }
  return isGenericAllocatorName(Name);
}

// Wrappers detected so far in this run.  A wrapper of a wrapper (e.g.
// coreutils' xpalloc -> xrealloc -> realloc) is only recognisable once the
// inner wrapper is known, so detection iterates to a fixpoint and consults
// this set in addition to the libc allocator names.
std::set<const llvm::Function *> &knownAllocatorWrappers() {
  static std::set<const llvm::Function *> Known;
  return Known;
}

bool isIgnorableMallocWrapperUser(const llvm::Instruction *I) {
  auto *CB = llvm::dyn_cast<llvm::CallBase>(I);
  if (CB == nullptr) {
    return false;
  }
  auto *Callee = CB->getCalledFunction();
  if (Callee == nullptr || !Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name.starts_with("llvm.dbg") || Name.starts_with("llvm.lifetime");
}

bool isKnownNoReturnCall(const llvm::CallBase &CB) {
  if (CB.hasFnAttr(llvm::Attribute::NoReturn)) {
    return true;
  }
  auto *Callee = CB.getCalledFunction();
  if (Callee == nullptr) {
    return false;
  }
  if (Callee->hasFnAttribute(llvm::Attribute::NoReturn)) {
    return true;
  }
  if (!Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name == "exit" || Name == "_Exit" || Name == "abort" ||
         Name == "__assert_fail";
}

// A pointer-sized integer is how the microsub2 lifter models a pointer *value*
// (memory addresses stay `ptr`); the NotDec frontends use real pointer types.
bool isPointerShapedType(const llvm::Type *Ty, const llvm::Module *M) {
  if (Ty == nullptr) {
    return false;
  }
  if (Ty->isPointerTy()) {
    return true;
  }
  auto *IT = llvm::dyn_cast<llvm::IntegerType>(Ty);
  return IT != nullptr && M != nullptr &&
         IT->getBitWidth() == M->getDataLayout().getPointerSizeInBits(0);
}

bool isPointerShapedValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  if (auto *F = llvm::dyn_cast<llvm::Function>(V)) {
    return isPointerShapedType(F->getReturnType(), F->getParent());
  }
  if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
    return isPointerShapedType(CB->getType(), CB->getModule());
  }
  return isPointerShapedType(V->getType(), nullptr);
}

bool isNullPointerValue(const llvm::Value *V, const llvm::Module *M) {
  auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V);
  return C != nullptr && C->isNullValue() &&
         isPointerShapedType(C->getType(), M);
}

bool blockCanReachReturn(llvm::BasicBlock *Start) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
  llvm::SmallVector<llvm::BasicBlock *, 16> Worklist;
  Worklist.push_back(Start);

  while (!Worklist.empty()) {
    auto *BB = Worklist.pop_back_val();
    if (!Visited.insert(BB).second) {
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(BB->getTerminator())) {
      return true;
    }

    bool StopsHere = llvm::isa<llvm::UnreachableInst>(BB->getTerminator());
    for (auto &I : *BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB != nullptr && isKnownNoReturnCall(*CB)) {
        StopsHere = true;
        break;
      }
    }
    if (StopsHere) {
      continue;
    }

    for (auto *Succ : llvm::successors(BB)) {
      Worklist.push_back(Succ);
    }
  }
  return false;
}

// The checker only accepts local forwarding of the allocator result. Any real
// use of that pointer, such as GEP, store-through, or passing it to another
// function, means the function is a factory/initializer, not a generic wrapper.
struct MallocWrapperUseChecker {
  // A generic wrapper may allocate on more than one path (gnulib's xpalloc
  // reallocates in two branches); every such call must feed the same forwarded
  // value.
  llvm::SmallPtrSet<const llvm::CallBase *, 4> Allocs;
  const llvm::Function *AllocFn = nullptr;
  const bool Debug = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");

  bool Fail(const char *Why, const llvm::Value *V) {
    if (Debug) {
      llvm::errs() << "[malloc-wrapper-flow] " << Why << ": ";
      if (V != nullptr) {
        V->print(llvm::errs());
      }
      llvm::errs() << "\n";
    }
    return false;
  }
  llvm::SmallPtrSet<const llvm::Value *, 32> ValueSeen;
  llvm::SmallPtrSet<const llvm::Value *, 32> UseSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotValueSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotUseSeen;

  llvm::AllocaInst *getLocalSlot(llvm::Value *Ptr) const {
    auto *Slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        Ptr->stripPointerCasts());
    if (Slot == nullptr || Slot->getFunction() != AllocFn) {
      return nullptr;
    }
    return Slot;
  }

  // Returns the argument index a function forwards unchanged (its body only
  // returns that argument, possibly through casts), or -1.  Blocks that do not
  // return (the abort/unreachable path of coreutils' nonnull) are ignored: the
  // lifted body keeps them and a strict "every terminator is a return" check
  // rejected real forwarding helpers such as xmalloc -> nonnull(malloc(...)).
  int identityForwarderArg(const llvm::Function &F) const {
    if (F.isDeclaration() || F.isIntrinsic() || F.arg_size() == 0) {
      return -1;
    }
    int Index = -1;
    for (const llvm::BasicBlock &BB : F) {
      auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
      if (Ret == nullptr || Ret->getReturnValue() == nullptr) {
        continue;
      }
      llvm::Value *V = Ret->getReturnValue();
      while (auto *C = llvm::dyn_cast<llvm::CastInst>(V)) {
        V = C->getOperand(0);
      }
      auto *Arg = llvm::dyn_cast<llvm::Argument>(V);
      if (Arg == nullptr || Arg->getParent() != &F) {
        return -1;
      }
      if (Index == -1) {
        Index = static_cast<int>(Arg->getArgNo());
      } else if (Index != static_cast<int>(Arg->getArgNo())) {
        return -1;
      }
    }
    return Index;
  }

  bool isMallocResultValue(llvm::Value *V) {
    if (V == nullptr) {
      return Fail("isMallocResultValue: null value", V);
    }
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V);
        CB != nullptr && Allocs.contains(CB)) {
      return true;
    }
    // A wrapper with a "nothing to allocate" path hands back the null pointer
    // there (xpalloc returns null when the caller asks for no growth).
    if (isNullPointerValue(V, AllocFn != nullptr ? AllocFn->getParent()
                                                 : nullptr)) {
      return true;
    }
    if (!ValueSeen.insert(V).second) {
      // Already visited: assume the flow is a wrapper flow (same convention as
      // the slot guards).  Returning false here made the answer depend on the
      // user-list order, which rejected the i64-pointer microsub2 wrappers.
      return true;
    }

    if (auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst>(I)) {
        return isMallocResultValue(I->getOperand(0));
      }
      if (auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(I)) {
        return isMallocResultValue(Freeze->getOperand(0));
      }
      if (auto *PN = llvm::dyn_cast<llvm::PHINode>(I)) {
        for (auto &Incoming : PN->incoming_values()) {
          if (!isMallocResultValue(Incoming.get())) {
            return false;
          }
        }
        return PN->getNumIncomingValues() > 0;
      }
      if (auto *Sel = llvm::dyn_cast<llvm::SelectInst>(I)) {
        return isMallocResultValue(Sel->getTrueValue()) &&
               isMallocResultValue(Sel->getFalseValue());
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        auto *Slot = getLocalSlot(Load->getPointerOperand());
        if (Slot == nullptr) {
          return Fail("load is not from a local slot", Load);
        }
        if (!slotStoresOnlyMallocResult(Slot)) {
          return Fail("slot stores more than the alloc result", Load);
        }
        return true;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              isMallocResultValue(CB->getArgOperand(Forwarded))) {
            return true;
          }
        }
      }
    }
    return Fail("value is not the alloc result", V);
  }

  bool slotStoresOnlyMallocResult(llvm::AllocaInst *Slot) {
    if (!SlotValueSeen.insert(Slot).second) {
      return true;
    }

    bool SawStore = false;
    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction slot user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot) {
          return Fail("slot seen as a store side target", Store);
        }
        SawStore = true;
        if (!isMallocResultValue(Store->getValueOperand())) {
          return Fail("slot stores a non-alloc value", Store);
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) == Slot) {
          continue;
        }
        return Fail("slot used as a load address of another slot", Load);
      }
      return Fail("unhandled slot user", I);
    }
    if (!SawStore) {
      return Fail("slot never stores the alloc result", Slot);
    }
    return true;
  }

  bool isMallocNullCompare(llvm::ICmpInst &ICmp) {
    auto Pred = ICmp.getPredicate();
    if (Pred != llvm::CmpInst::ICMP_EQ && Pred != llvm::CmpInst::ICMP_NE) {
      return false;
    }

    auto *LHS = ICmp.getOperand(0);
    auto *RHS = ICmp.getOperand(1);
    auto *M = ICmp.getModule();
    return (isNullPointerValue(LHS, M) && isMallocResultValue(RHS)) ||
           (isNullPointerValue(RHS, M) && isMallocResultValue(LHS));
  }

  bool valueUsesOnlyWrapperFlow(llvm::Value *V) {
    if (!UseSeen.insert(V).second) {
      return true;
    }

    for (auto *User : V->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst,
                    llvm::FreezeInst, llvm::PHINode, llvm::SelectInst>(I)) {
        if (!valueUsesOnlyWrapperFlow(I)) {
          return Fail("cast/phi/select chain", I);
        }
        continue;
      }
      if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(I)) {
        if (!isMallocResultValue(RI->getReturnValue())) {
          return Fail("return value is not the alloc result", RI);
        }
        continue;
      }
      if (auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(I)) {
        if (!isMallocNullCompare(*ICmp)) {
          return Fail("compare is not alloc-vs-null", ICmp);
        }
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (Store->getValueOperand() != V) {
          return Fail("value stored as a side operand", Store);
        }
        auto *Slot = getLocalSlot(Store->getPointerOperand());
        if (Slot == nullptr || !slotUsesOnlyWrapperFlow(Slot)) {
          return Fail("store target is not a wrapper-only slot", Store);
        }
        continue;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(I)) {
        // xmalloc returns nonnull(malloc(n)): the forwarding call consumes the
        // allocation result and hands it straight through, so the wrapper flow
        // continues at the call's result instead of stopping here.
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              CB->getArgOperand(Forwarded) == V) {
            if (!valueUsesOnlyWrapperFlow(CB)) {
              return Fail("forwarder result chain", CB);
            }
            continue;
          }
        }
      }
      return Fail("unhandled user kind", I);
    }
    return true;
  }

  bool slotUsesOnlyWrapperFlow(llvm::AllocaInst *Slot) {
    if (!SlotUseSeen.insert(Slot).second) {
      return true;
    }

    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return false;
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot ||
            !isMallocResultValue(Store->getValueOperand())) {
          return false;
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) != Slot ||
            !valueUsesOnlyWrapperFlow(Load)) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool nullErrorBranchesDoNotReturn(llvm::Function &F) {
    for (auto &BB : F) {
      auto *BI = llvm::dyn_cast<llvm::BranchInst>(BB.getTerminator());
      if (BI == nullptr || !BI->isConditional()) {
        continue;
      }
      auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(BI->getCondition());
      if (ICmp == nullptr || !isMallocNullCompare(*ICmp)) {
        continue;
      }

      auto Pred = ICmp->getPredicate();
      auto *NullSucc =
          BI->getSuccessor(Pred == llvm::CmpInst::ICMP_EQ ? 0 : 1);
      if (!blockCanReachReturn(NullSucc)) {
        continue;
      }
      // The microsub2 lifter does not know that the allocator's failure path is
      // noreturn: it returns the (null) pointer instead.  Accept the branch when
      // every reachable return still hands back the allocator result.
      llvm::SmallVector<llvm::BasicBlock *, 16> Worklist{NullSucc};
      llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
      bool NullBranchOk = true;
      while (!Worklist.empty() && NullBranchOk) {
        auto *BB = Worklist.pop_back_val();
        if (!Visited.insert(BB).second) {
          continue;
        }
        if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB->getTerminator())) {
          if (!isMallocResultValue(RI->getReturnValue())) {
            NullBranchOk = false;
          }
          continue;
        }
        for (auto *Succ : llvm::successors(BB)) {
          Worklist.push_back(Succ);
        }
      }
      if (!NullBranchOk) {
        return Fail("null error branch returns a non-alloc value", BI);
      }
    }
    return true;
  }
};

llvm::CallBase *getGenericMallocWrapperAllocator(llvm::Function &F) {
  static const bool DebugWrapper = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");
  auto Reject = [&](const char *Why) -> llvm::CallBase * {
    if (DebugWrapper && F.getName().starts_with("sub_")) {
      llvm::errs() << "[malloc-wrapper] reject " << F.getName() << ": " << Why
                   << "\n";
    }
    return nullptr;
  };
  if (F.isDeclaration() || F.isIntrinsic() || !isPointerShapedValue(&F) ||
      isMallocWrapperAllocator(&F)) {
    return Reject("decl/intrinsic/not-pointer-shaped/is-allocator");
  }

  llvm::SmallVector<llvm::CallBase *, 4> Allocs;
  for (auto &BB : F) {
    for (auto &I : BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB == nullptr) {
        continue;
      }
      llvm::Function *Callee = CB->getCalledFunction();
      if (!isMallocWrapperAllocator(Callee) &&
          knownAllocatorWrappers().count(Callee) == 0) {
        continue;
      }
      if (!isPointerShapedValue(CB)) {
        return Reject("allocator result is not pointer-shaped");
      }
      Allocs.push_back(CB);
    }
  }
  if (Allocs.empty()) {
    return Reject("no allocator call");
  }
  // More than one call is allowed as long as they all call the same allocator:
  // the wrapper reallocates on several paths and forwards whichever result its
  // path produced.
  for (llvm::CallBase *CB : Allocs) {
    if (CB->getCalledFunction() != Allocs.front()->getCalledFunction()) {
      return Reject("allocator calls have different callees");
    }
  }

  llvm::DominatorTree DT(F);
  MallocWrapperUseChecker Checker;
  Checker.AllocFn = &F;
  for (llvm::CallBase *CB : Allocs) {
    Checker.Allocs.insert(CB);
  }
  bool SawReturn = false;
  for (auto &BB : F) {
    auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
    if (RI == nullptr) {
      continue;
    }
    SawReturn = true;
    // A single allocator call must dominate every return, as before.  With
    // several calls the returned value comes from whichever branch ran (xpalloc
    // returns either realloc result), so no single call dominates the join; the
    // value-flow check right below is what ties the return to an allocation.
    if (Allocs.size() == 1 && !DT.dominates(Allocs.front(), RI)) {
      return Reject("allocator does not dominate a return");
    }
    if (!Checker.isMallocResultValue(RI->getReturnValue())) {
      return Reject("return value is not the alloc result");
    }
  }
  if (!SawReturn) {
    return Reject("no return");
  }
  if (!Checker.nullErrorBranchesDoNotReturn(F)) {
    return Reject("null error branch reaches a return");
  }
  for (llvm::CallBase *CB : Allocs) {
    if (!Checker.valueUsesOnlyWrapperFlow(CB)) {
      return Reject("alloc value used outside wrapper flow");
    }
  }

  return Allocs.front();
}


bool isOpaqueSegmentReadValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *Val = V;
  while (true) {
    if (const auto *CE = llvm::dyn_cast<llvm::CastInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::FreezeInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Val);
        CE != nullptr && CE->isCast()) {
      Val = CE->getOperand(0);
      continue;
    }
    break;
  }
  const auto *CB = llvm::dyn_cast<llvm::CallBase>(Val);
  if (CB == nullptr) {
    return false;
  }
  const llvm::Function *Callee = CB->getCalledFunction();
  if (Callee == nullptr) {
    Callee = llvm::dyn_cast<llvm::Function>(
        CB->getCalledOperand()->stripPointerCasts());
  }
  if (Callee == nullptr) {
    return false;
  }
  const auto Name = Callee->getName();
  // microsub2 models FS/GS reads as opaque helpers; GCC stack canaries use
  // readfsqword(0x28) on x86_64 (and the dword/qword siblings).
  return Name.contains("readfsqword") || Name.contains("readfsdword") ||
         Name.contains("readgsqword") || Name.contains("readgsdword");
}

bool isStackCanarySlotValue(const ExtValuePtr &Slot) {
  const llvm::Value *V = nullptr;
  if (const auto *SV = std::get_if<llvm::Value *>(&Slot)) {
    V = *SV;
  } else if (const auto *SO = std::get_if<StackObject>(&Slot)) {
    V = SO->Allocator;
  }
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *SlotVal = V->stripPointerCasts();
  for (const llvm::User *U : SlotVal->users()) {
    const auto *SI = llvm::dyn_cast<llvm::StoreInst>(U);
    if (SI == nullptr || SI->getPointerOperand() != SlotVal) {
      continue;
    }
    if (isOpaqueSegmentReadValue(SI->getValueOperand())) {
      return true;
    }
  }
  return false;
}

void ConstraintsGenerator::emitMappingTrace(llvm::StringRef Event,
                                            ExtValuePtr Val,
                                            const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitRemapTrace(llvm::StringRef Event, ExtValuePtr Val,
                                          ExtValuePtr Target,
                                          const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " target="
     << formatExtValueMappingLabel(Target) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitMergeTrace(llvm::StringRef Event, SimpleType From,
                                          SimpleType To,
                                          llvm::ArrayRef<ExtValuePtr> MovedValues) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] from="
     << binarysub::debug_string(From) << " to=" << binarysub::debug_string(To);
  if (MovedValues.empty()) {
    OS << " values=<none>";
  } else {
    OS << " values=";
    for (size_t I = 0; I < MovedValues.size(); ++I) {
      if (I != 0) {
        OS << ", ";
      }
      OS << formatExtValueMappingLabel(MovedValues[I]);
    }
  }
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitTypeRecoveryTrace(const std::string &Message) {
  if (TraceStream == nullptr) {
    return;
  }
  binarysub::binarysub_trace(Message);
}

} // namespace notdec::mlsub
