
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"

#include "notdec/TypeRecovery/NameBindings.h"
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
#include "notdec/TypeRecovery/mlsub/MergeList.h"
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

namespace {

// A callsite is a stable IR-derived string.  Some call instructions print
// string constants containing non-UTF-8 bytes; llvm::json::Value asserts on
// invalid UTF-8.  Escape every non-ASCII byte as \xHH so the same text is
// valid JSON in the merge list and still compares byte-for-byte on reload.
} // namespace

void MLsubRecovery::runImpl() {
  auto &M = const_cast<llvm::Module &>(Mod);
  LoadedPostConstraintState = false;
  NeedInstantiationKeys = !EmitMergeListPath.empty() || UseMergeList;
  instantiationProvenance() = InstantiationProvenance{};
  if (!MergeEvalDir.empty()) {
    MergeEval = std::make_shared<MergePolicyEval>(
        M, MergeEvalDir, PointerSize, MergeEvalOracle);
  } else {
    MergeEval.reset();
  }

  // 0.4 prepare debug dir and SCCsCatalog
  auto WorkDir = notdec::getWorkDirOpt();
  if (WorkDir) {
    std::error_code EC = llvm::sys::fs::create_directories(*WorkDir);
    if (EC) {
      std::cerr << __FILE__ << ":" << __LINE__ << ": "
                << "Cannot open create directory " << *WorkDir << ": ";
      std::cerr << EC.message() << std::endl;
      std::abort();
    }
    SCCsCatalog.emplace(join(*WorkDir, "SCCs.txt"), EC);
    if (EC) {
      std::cerr << __FILE__ << ":" << __LINE__ << ": "
                << "Cannot open output file SCCs.txt: ";
      std::cerr << EC.message() << std::endl;
      std::abort();
    }

    llvm::raw_fd_ostream ValueTypes(join(*WorkDir, kValueTypesFile.str()), EC);
    if (EC) {
      std::cerr << __FILE__ << ":" << __LINE__ << ": "
                << "Cannot open output file " << kValueTypesFile.str() << ": ";
      std::cerr << EC.message() << std::endl;
      std::abort();
    }
    ValueTypes << "# Final Value -> binarysub UType mapping\n\n";

    llvm::raw_fd_ostream VarOrigins(join(*WorkDir, kVarOriginsFile.str()), EC);
    if (EC) {
      std::cerr << __FILE__ << ":" << __LINE__ << ": "
                << "Cannot open output file " << kVarOriginsFile.str() << ": ";
      std::cerr << EC.message() << std::endl;
      std::abort();
    }
    VarOrigins << "# Final UType variable -> original ExtValuePtr mapping\n\n";
    auto PNDiffWarnPath = join(*WorkDir, kPNDiffWarnFile.str());
    if (std::error_code RemoveEC = llvm::sys::fs::remove(PNDiffWarnPath);
        RemoveEC && RemoveEC != std::errc::no_such_file_or_directory) {
      std::cerr << __FILE__ << ":" << __LINE__ << ": "
                << "Cannot remove output file " << kPNDiffWarnFile.str()
                << ": " << RemoveEC.message() << std::endl;
      std::abort();
    }
  }

  WrotePNDiffOverrideWarningHeader = false;

  if (envFlagEnabled(kBinarysubTraceEnv)) {
    // Human-readable trace: fixed NAME, directory from NOTDEC_LOG_DIR (the same
    // helper as the other dumps).  Its format is not a contract.
    if (auto TracePath =
            binarysub::log_file_path("binarysub-trace.log")) {
      BinarysubTraceFile =
          std::make_unique<std::ofstream>(*TracePath, std::ios::trunc);
      if (!*BinarysubTraceFile) {
        llvm::errs() << "Cannot open " << *TracePath << ".\n";
        std::abort();
      }
      *BinarysubTraceFile << "# binarysub / pndiff trace\n";
      *BinarysubTraceFile << "# enabled by " << kBinarysubTraceEnv.str()
                          << "=1\n";
      *BinarysubTraceFile << "# value/simple-type bindings use [mapping:*]\n";
      BinarysubTraceFile->flush();
    } else {
      llvm::errs() << "Warning: " << kBinarysubTraceEnv
                   << "=1 but NOTDEC_LOG_DIR is not set; skip "
                   << kBinarysubTraceFile << ".\n";
    }
  } else {
    BinarysubTraceFile.reset();
  }

  binarysub::binarysub_set_trace_stream(BinarysubTraceFile.get());

  // A load run must begin with an empty binarysub context so restore can
  // recreate the saved variable IDs exactly. Fresh roots are created only for
  // the constraint-generation path.
  if (LoadPostConstraintStateDir.empty() && !MemoryType) {
    MemoryType = binarysub::make_variable(0, PointerSize);
  }
  if (LoadPostConstraintStateDir.empty() && isEVMModule(M) && !StorageType) {
    StorageType = binarysub::make_variable(0, PointerSize);
  }

  // The summary/signature override documents and the primitive semantic
  // lattices are part of recognition; PolymorphicMarkingPass loads them before
  // it marks, and standalone users get them here.
  if (!OverridesLoaded) {
    loadOverridesAndPrimitives(M);
  }

  // set global pointer size variable for binarysub
  binarysub::pointer_size = PointerSize;

  auto MLsubInputText = renderModuleToString(M);
  auto ModuleSHA256Hex = computeSHA256Hex(MLsubInputText);

  // 0.5 print module for debugging
  emitTRInputArtifacts(M, "");

  if (!ExtraConstraintsFile.empty()) {
    validateExtraConstraintsFile(M, ExtraConstraintsFile.c_str(),
                                 ModuleSHA256Hex);
  }

  // Recognition and marking normally happen in PolymorphicMarkingPass, which
  // the pipeline runs before this pass: the mark has to exist before SCC level
  // assignment and constraint generation.  Standalone users (tests, direct
  // MLsubRecovery callers that do not add the pass) still get the same two
  // sources here.
  if (!PolymorphicMarkingDone) {
    detectMallocWrappers(M);
    markBuiltinPolymorphicBufferFunctions(M);
  }

  // Recognition-only mode: the report is written by the marking pass, and this
  // switch stops the run before the call graph and the constraints.
  if (polymorphicMarkingRecognitionOnly()) {
    return;
  }

  CallGraphAnalysis Ana;
  CallG = std::make_unique<CallGraph>(Ana.run(M, MAM));


  if (WorkDir) {
    std::error_code EC;
    auto Path = join(*WorkDir, "CallGraph.txt");
    llvm::raw_fd_ostream CGTxt(Path, EC);
    if (EC) {
      llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                   << "\n";
    }
    CallG->print(CGTxt);
    CGTxt.close();
    // print dot
    Path = join(*WorkDir, "CallGraph.dot");
    llvm::raw_fd_ostream CGDot(Path, EC);
    if (EC) {
      llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                   << "\n";
    }
    notdec::utils::CallGraphDOTInfo CFGInfo(&M, &*CallG, nullptr, true);
    llvm::WriteGraph(CGDot, &CFGInfo, false);
    CGDot.close();

    Path = join(*WorkDir, "CallGraphFull.dot");
    llvm::raw_fd_ostream CGFullDot(Path, EC);
    if (EC) {
      llvm::errs() << "Error printing to " << Path << ", " << EC.message()
                   << "\n";
    }
    notdec::utils::CallGraphDOTInfo FullCFGInfo(&M, &*CallG, nullptr, false);
    llvm::WriteGraph(CGFullDot, &FullCFGInfo, false);
    CGFullDot.close();
  }

  prepareSCC(*CallG);
  if (UseMergeList) {
    loadMergeList();
  }

  if (!LoadPostConstraintStateDir.empty()) {
    loadPostConstraintState(LoadPostConstraintStateDir, ModuleSHA256Hex);
  } else {
    bottomUpPhase();

    topDownConstraintPhase();

    // Debug/validation: after all constraint generation and merges, every
    // direct bound entry must resolve to itself.  Opt-in because it is O(graph).
    if (binarysub::env_flag("BINARYSUB_VALIDATE_BOUNDS")) {
      std::string FirstBad;
      if (!binarysub::validate_bound_roots(&FirstBad)) {
        llvm::errs() << "Error: bound-root invariant violated: " << FirstBad
                     << "\n";
        std::abort();
      }
      llvm::errs() << "Info: bound-root invariant holds\n";
    }

    if (!EmitPostConstraintStateDir.empty()) {
      savePostConstraintState(EmitPostConstraintStateDir, ModuleSHA256Hex);
    }
  }

  solveAndLowerTypes();

  if (WorkDir && !LoadedPostConstraintState) {
    writeCallSlotMergeDecisions(
        join(*WorkDir, kCallSlotMergeDecisionsFile.str()), AG);
    writeLocalSubtypeMergeStats(
        join(*WorkDir, kLocalSubtypeMergeStatsFile.str()), AG);
  } else if (WorkDir && LoadedPostConstraintState) {
    llvm::errs() << "Warning: post-constraint checkpoint format version 1 does "
                    "not restore merge-decision history; skip its workdir "
                    "diagnostics.\n";
  }

  if (WorkDir && ResultVal == nullptr) {
    genASTTypes(M);
  }

  if (WorkDir) {
    writePNDiffWarnings(join(*WorkDir, kPNDiffWarnFile.str()), AG,
                        WrotePNDiffOverrideWarningHeader);
    writePNDiffAnnotatedModule(
        M, join(*WorkDir, kPNDiffAnnotatedFile.str()), AG);
  }

  std::cerr << "Constraint generation done! SCC count:" << AG.AllSCCs.size()
            << "\n";
  {
    // Local-retry mode diagnostics: coexistence conflicts seen, calls
    // rolled back and redone without the store->load coupling, and calls kept
    // because they merged variables (those run host hooks outside the
    // transaction and are therefore not redone).
    std::size_t Conflicts = 0;
    std::size_t Redone = 0;
    std::size_t SkippedMerged = 0;
    for (const auto &Data : AG.AllSCCs) {
      if (Data.Generator == nullptr) {
        continue;
      }
      Conflicts += Data.Generator->RuleLocalConflicts;
      Redone += Data.Generator->RuleLocalRetries;
      SkippedMerged += Data.Generator->RuleLocalSkippedMerged;
    }
    if (Conflicts != 0 || Redone != 0 || SkippedMerged != 0) {
      std::size_t MergeConflicts = 0;
      std::size_t MergeRedone = 0;
      for (const auto &Data : AG.AllSCCs) {
        if (Data.Generator == nullptr) {
          continue;
        }
        MergeConflicts += Data.Generator->MergeLocalConflicts;
        MergeRedone += Data.Generator->MergeLocalRetries;
      }
      std::cerr << "[coexist-local-retry] conflicts=" << Conflicts
                << " redone=" << Redone << " kept-because-merged="
                << SkippedMerged << " merge-conflicts=" << MergeConflicts
                << " merge-redone=" << MergeRedone
                << " coexist-events-total="
                << binarysub::ConstraintContext::intStructCoexistEventCount()
                << " coexist-events-in-merge="
                << binarysub::ConstraintContext::intStructCoexistEventInMergeCount()
                << "\n";
    }
  }

  binarysub::binarysub_set_trace_stream(nullptr);
  if (BinarysubTraceFile) {
    BinarysubTraceFile->flush();
    BinarysubTraceFile.reset();
  }
}

void MLsubRecovery::run() {
  FailureReason.clear();
  try {
    runImpl();
  } catch (const SimplifyDiagnosticStop &Stop) {
    if (ThrowOnDiagnosticStop) {
      throw;
    }
    FailureReason = Stop.what();
  } catch (const std::exception &Error) {
    if (ThrowOnDiagnosticStop) {
      throw;
    }
    FailureReason = Error.what();
  }
}

void MLsubRecovery::loadSummaryFile(llvm::Module &M, const char *Path,
                                    bool StrictValidation) {
  loadOverrideFileImpl(M, Path, SummaryOverrideDoc, SummaryOverrideFuncs,
                       StrictValidation, false);
}

void MLsubRecovery::loadSignatureFile(llvm::Module &M, const char *Path,
                                      bool StrictValidation) {
  loadOverrideFileImpl(M, Path, SignatureOverrideDoc, SignatureOverrideFuncs,
                       StrictValidation, true);
}

void MLsubRecovery::validateExtraConstraintsFile(llvm::Module &M,
                                                 const char *Path,
                                                 llvm::StringRef ModuleSHA256Hex) {
  llvm::errs() << "Loading MLsub extra constraints from: " << Path << "\n";
  ExtraConstraintsDoc = makeEmptyOverrideDoc();
  ExtraConstraintsFuncs.clear();
  auto Parsed = llvm::json::parse(readFileToString(Path));
  if (!Parsed) {
    failExtraConstraints("",
                         ("JSON parse failed for " + std::string(Path)).c_str());
  }

  const auto *Root = Parsed->getAsObject();
  if (Root == nullptr) {
    failExtraConstraints("<root>", "expected object");
  }

  auto Version = Root->getInteger("version");
  if (!Version || *Version != 1) {
    failExtraConstraints("<root>", "expected version = 1");
  }

  validateExtraConstraintsAnchor(*Root, M, ModuleSHA256Hex);
  validateExtraConstraintFunctions(*Root, M, ExtraConstraintsDoc,
                                   ExtraConstraintsFuncs);
}

void MLsubRecovery::emitTRInputArtifacts(llvm::Module &M,
                                         llvm::StringRef OutputPath) {
  auto MLsubInputText = renderModuleToString(M);
  auto ModuleSHA256Hex = computeSHA256Hex(MLsubInputText);

  if (auto WorkDir = notdec::getWorkDirOpt()) {
    auto MLsubInputPath = join(*WorkDir, kMLsubInputIRFile.str());
    printModule(M, MLsubInputPath.c_str());
    writeMLsubInputAnchor(M, join(*WorkDir, kMLsubInputAnchorFile.str()),
                          ModuleSHA256Hex);
    writeSelectableValues(M, join(*WorkDir, kSelectableValuesFile.str()));
  }

  if (!OutputPath.empty()) {
    writeTRInputModule(M, OutputPath);
    llvm::errs() << "TR input IR emitted to " << OutputPath << "\n";
  }
}

void MLsubRecovery::loadOverridesAndPrimitives(llvm::Module &M) {
  SummaryOverrideFuncs.clear();
  SummaryOverrideDoc = makeEmptyOverrideDoc();
  SignatureOverrideFuncs.clear();
  SignatureOverrideDoc = makeEmptyOverrideDoc();
  if (auto RegistrySetup = registerBuiltinPrimitiveSemanticLatticesForModule(M);
      !RegistrySetup) {
    llvm::errs() << "Error: failed to register builtin primitive semantic "
                    "lattice: "
                 << RegistrySetup.error().msg << "\n";
    std::abort();
  }
  if (!kDefaultMLsubBuiltinSummaryOverridePath.empty() &&
      llvm::sys::fs::exists(kDefaultMLsubBuiltinSummaryOverridePath)) {
    loadSummaryFile(M, kDefaultMLsubBuiltinSummaryOverridePath.data(), false);
  }
  if (!SummaryFile.empty()) {
    loadSummaryFile(M, SummaryFile.c_str(), true);
  }
  if (!SignatureFile.empty()) {
    loadSignatureFile(M, SignatureFile.c_str(), true);
  }
  OverridesLoaded = true;
}

void MLsubRecovery::detectMallocWrappers(llvm::Module &M) {
  DetectedMallocWrappers.clear();
  std::vector<std::pair<std::string, std::string>> Rows;

  bool Discovered = true;
  while (Discovered) {
    Discovered = false;
    for (auto &F : M) {
    if (DetectedMallocWrappers.count(&F) != 0) {
      continue;
    }
    auto *Alloc = getGenericMallocWrapperAllocator(F);
    if (Alloc == nullptr) {
      continue;
    }
    Discovered = true;

    F.setMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION,
                  llvm::MDNode::get(F.getContext(), {}));
    DetectedMallocWrappers.insert(&F);
    knownAllocatorWrappers().insert(&F);

    auto AllocName = Alloc->getCalledFunction()->getName().str();
    Rows.push_back({F.getName().str(), AllocName});
    llvm::errs() << "Info: detected generic malloc wrapper: " << F.getName()
                 << " via " << AllocName << "\n";
  }
  }

  if (auto WorkDir = notdec::getWorkDirOpt()) {
    std::error_code EC;
    auto Path = join(*WorkDir, kMallocWrappersFile.str());
    llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
    if (EC) {
      llvm::errs() << "Warning: cannot write " << kMallocWrappersFile << ": "
                   << EC.message() << "\n";
      return;
    }

    Out << "# Generic malloc wrappers detected before SCC partitioning\n";
    if (Rows.empty()) {
      Out << "No generic malloc wrappers detected.\n";
      return;
    }
    for (const auto &[WrapperName, AllocName] : Rows) {
      Out << WrapperName << "\t" << AllocName << "\n";
    }
  }
}

void MLsubRecovery::markBuiltinPolymorphicBufferFunctions(llvm::Module &M) {
  DetectedPolymorphicBufferFunctions.clear();
  std::vector<std::string> Rows;

  for (auto &F : M) {
    if (!F.hasName()) {
      continue;
    }
    if (!isBuiltinPolymorphicBufferFunctionName(F.getName())) {
      continue;
    }

    // These APIs operate on caller-owned buffers or generic object contexts. A
    // single declaration node would otherwise force unrelated callsites to
    // share one formal argument type. Defined functions in the list (e.g. the
    // redis zmalloc family) get the same treatment: the SCC boundary
    // instantiates each callsite independently instead of merging all of them
    // through one function type.
    F.setMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION,
                  llvm::MDNode::get(F.getContext(), {}));
    DetectedPolymorphicBufferFunctions.insert(&F);
    Rows.push_back(F.getName().str());
    llvm::errs() << "Info: builtin polymorphic buffer function: "
                 << F.getName() << "\n";
  }

  if (auto WorkDir = notdec::getWorkDirOpt()) {
    std::error_code EC;
    auto Path = join(*WorkDir, kPolymorphicBufferFunctionsFile.str());
    llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
    if (EC) {
      llvm::errs() << "Warning: cannot write "
                   << kPolymorphicBufferFunctionsFile << ": "
                   << EC.message() << "\n";
      return;
    }

    Out << "# Builtin generic functions marked polymorphic before SCC "
           "partitioning\n";
    if (Rows.empty()) {
      Out << "No builtin polymorphic buffer functions detected.\n";
      return;
    }
    for (const auto &Name : Rows) {
      Out << Name << "\n";
    }
  }
}

void MLsubRecovery::loadMergeList() {
  MergeList List;
  std::string Error;
  if (!readMergeList(MergeListPath, List, Error)) {
    llvm::errs() << "Error: " << Error << "\n";
    std::exit(1);
  }

  std::vector<ValueSelector> Selectors;
  for (const MergeListGroup &Group : List.groups) {
    if (Group.unit.empty()) {
      llvm::errs() << "Error: merge-list group '" << Group.id
                   << "' has no unit; regenerate it with --emit-merge-list\n";
      std::exit(1);
    }
    for (const MergeListMember &Member : Group.members) {
      Selectors.push_back(Member.Value);
    }
  }

  std::vector<ExtValuePtr> Resolved;
  if (!tryResolveValueSelectors(Mod, Selectors, Resolved, Error)) {
    llvm::errs() << "Error: " << Error << "\n";
    std::exit(1);
  }

  std::set<std::string> KnownUnits;
  for (const SCCData &Data : AG.AllSCCs) {
    KnownUnits.insert(Data.UnitKey);
  }

  MergeGroupsByUnit.clear();
  std::size_t Offset = 0;
  for (const MergeListGroup &Group : List.groups) {
    ResolvedMergeGroup ResolvedGroup;
    ResolvedGroup.Id = Group.id;
    ResolvedGroup.Real.reserve(Group.members.size());
    for (const MergeListMember &Member : Group.members) {
      const ExtValuePtr &Value = Resolved[Offset++];
      if (Member.Callsites.empty()) {
        ResolvedGroup.Real.push_back(Value);
      } else {
        ResolvedGroup.Instantiated.push_back({Member, Value});
      }
    }
    if (KnownUnits.count(Group.unit) == 0) {
      llvm::errs() << "Error: merge-list group '" << Group.id
                   << "' names unknown unit '" << Group.unit << "'\n";
      std::exit(1);
    }
    MergeGroupsByUnit[Group.unit].push_back(std::move(ResolvedGroup));
  }

  llvm::errs() << "Info: loaded merge list " << MergeListPath << " ("
               << List.groups.size() << " group(s), "
               << MergeGroupsByUnit.size() << " unit(s))\n";
}

GenTypesTiming
ConstraintsGenerator::genTypes(ast::HTypeContext &HCtx,
                               unsigned PointerSizeBytes, bool SolveGlobals,
                               ExtValueLabelCache *DebugLabelCache) {
  const bool GenTypesDiag = diagEnabled("simplify");
  GenTypesTiming Timing;
  auto PhaseWallStart = GenTypesClock::now();
  auto PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  binarysub::TypeSimplifier Ts;
  using binarysub::PolarVar;
  SnapshotContraVariantValues = ContraVariantValues;
  // Late merge policies can leave V2N entries pointing at variables that now
  // forward to a representative through mergedInto.  Normalize here so the final
  // solve roots, eval grouping, and HType lowering all use the same root.
  std::vector<std::pair<SimpleType, SimpleType>> ResolvedV2NMerges;
  ResolvedV2NMerges.reserve(V2N.rev().size());
  for (const auto &Ent : V2N.rev()) {
    auto Resolved = binarysub::resolve_variable(Ent.first);
    if (Resolved && Resolved.get() != Ent.first.get()) {
      ResolvedV2NMerges.push_back({Ent.first, Resolved});
    }
  }
  for (const auto &[From, To] : ResolvedV2NMerges) {
    V2N.merge(From, To);
  }
  std::set<PolarVar> Tys;
  for (auto &Ent : V2N) {
    if (!Ent.second->isVariableState()) {
      continue;
    }
    Tys.insert(PolarVar{.var = Ent.second, .pos = true});
    Tys.insert(PolarVar{.var = Ent.second, .pos = false});
  }
  auto PolMem = PolarVar{.var = MemoryType, .pos = false};
  auto PolStorage = PolarVar{.var = StorageType, .pos = false};
  if (SolveGlobals) {
    Tys.insert(PolMem);
    if (StorageType != nullptr) {
      Tys.insert(PolStorage);
    }
  }
  // Each line is a completed, process-wide interval. The timing snapshot is
  // taken before reading RSS or printing so diagnostics do not become part of
  // the following phase.
  auto reportGenTypesStage = [&](llvm::StringRef Stage,
                                 const GenTypesPhaseTiming &Phase) {
    if (!GenTypesDiag) {
      return;
    }
    llvm::errs() << "[gen-types-diag] stage=" << Stage
                 << " scc=" << llvm::StringRef(Name).take_front(80)
                 << " values=" << V2N.size() << " roots=" << Tys.size();
    printGenTypesTimingFields(Phase);
    llvm::errs() << " rss_kb=" << currentResidentRssKb() << "\n";
  };
  binarysub::BulkSimplifyOptions BulkOptions;
  BulkOptions.enableParallel = true;
  // 静态图分析探针：canonicalize 之前 dump roots 可达的引用图，用于
  // 折叠展开爆炸的预检（SCC/路径计数/节点贡献），见 logs/20260731-03。
  if (auto DumpPath = binarysub::log_file_path("type-graph.dot")) {
    binarysub::dumpTypeGraph(Tys, *DumpPath);
  }
  // CompactType 层图探针：go1 构建 merged snapshot 时记录引用边，用于
  // 折叠展开爆炸的预检（见 logs/20260731-03）。
  if (auto DumpPath = binarysub::log_file_path("compact-graph.txt")) {
    Ts.setCompactGraphDump(*DumpPath);
  }
  Timing.Prepare = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("prepare", Timing.Prepare);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  auto BulkResult = Ts.bulkSimplifyDetailed(Tys, false, BulkOptions);
  Timing.Bulk = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("bulk", Timing.Bulk);
  const auto &Res = BulkResult.types;

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  // Create TypeBuilder context and builder.  Keep this SCC-local until cross-SCC
  // type sharing has a dedicated design.
  TypeBuilderContext TBCtx(HCtx, PointerSizeBytes, notdec::getWorkDirOpt());
  // μ 回边的解析现在由类型本身携带：递归变量节点的
  // UTypeVariable::recursiveType 直接指向它所属的递归类型节点（生成侧写好），
  // 解析时不再需要按名字扫本轮根建索引，也不再受同名影响 / 不受 SCC 边界限制。
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // Field-level traceability: map each original variable id back to the bound
  // origins the solver recorded on it, so TypeBuilder can explain a field.
  // Two consumers share the lookup: the human-readable trace
  // (NOTDEC_FIELD_ORIGINS) and the layout-side operation filter
  // (BINARYSUB_FILTER_BULK_ORIGIN_FIELDS).  The origins are the per-edge sets
  // the solver keeps on VariableState bounds; reading them on demand keeps
  // this O(#variables).
  const bool WantOriginTrace = binarysub::env_flag("NOTDEC_FIELD_ORIGINS");
  const bool WantBulkPolicy =
      binarysub::env_flag("BINARYSUB_FILTER_BULK_ORIGIN_FIELDS");
  if (WantOriginTrace || WantBulkPolicy) {
    using VarStatePtr = decltype(std::declval<SimpleType>()
                                 ->getAsVariableState());
    auto VarById =
        std::make_shared<std::map<std::uint32_t, VarStatePtr>>();
    for (const auto &[Val, Node] : V2N) {
      auto *VS = Node ? Node->getAsVariableState() : nullptr;
      if (VS != nullptr) {
        (*VarById)[VS->id] = VS;
      }
    }
    const std::vector<std::string> *Descriptions =
        &boundOriginTable().Descriptions;
    if (WantOriginTrace) {
      TBCtx.BoundOriginLookup =
          [VarById, Descriptions](
              const std::string & /*FieldKey*/,
              const std::vector<std::uint32_t> &VarIds,
              std::vector<std::string> &Out) {
            for (auto Id : VarIds) {
              auto It = VarById->find(Id);
              if (It == VarById->end()) {
                continue;
              }
              for (const auto &Set : It->second->upperBoundOrigins) {
                if (!Set) {
                  continue;
                }
                for (auto OriginId : *Set) {
                  if (OriginId < Descriptions->size()) {
                    Out.push_back((*Descriptions)[OriginId]);
                  }
                }
              }
              for (const auto &Set : It->second->lowerBoundOrigins) {
                if (!Set) {
                  continue;
                }
                for (auto OriginId : *Set) {
                  if (OriginId < Descriptions->size()) {
                    Out.push_back((*Descriptions)[OriginId]);
                  }
                }
              }
            }
            std::sort(Out.begin(), Out.end());
            Out.erase(std::unique(Out.begin(), Out.end()), Out.end());
          };
      // The backend prints the field-level origins (not only the value-side
      // ones), so hand it the id -> description table.
      TBCtx.BoundOriginDescriptions =
          std::make_shared<const std::vector<std::string>>(*Descriptions);
    }
    if (WantOriginTrace || WantBulkPolicy) {
      // Machine-readable origin ids: the offline dataset (origin_ids=) and the
      // layout-side operation filter both match on ids, not descriptions.
      TBCtx.BoundOriginIdLookup =
          [VarById](const std::string & /*FieldKey*/,
                    const std::vector<std::uint32_t> &VarIds,
                    std::vector<std::uint32_t> &OutIds) {
            auto Push = [&](const std::shared_ptr<const binarysub::SmallIdSet>
                            &Set) {
              if (!Set) {
                return;
              }
              for (auto OriginId : *Set) {
                OutIds.push_back(OriginId);
              }
            };
            for (auto Id : VarIds) {
              auto It = VarById->find(Id);
              if (It == VarById->end()) {
                continue;
              }
              for (const auto &Set : It->second->upperBoundOrigins) {
                Push(Set);
              }
              for (const auto &Set : It->second->lowerBoundOrigins) {
                Push(Set);
              }
            }
          };
    }
    if (WantBulkPolicy) {
      // Origin classes for the layout-side bulk-operation filter.
      TBCtx.BoundOriginKinds =
          std::make_shared<const std::vector<std::uint8_t>>(
              boundOriginTable().Kinds);
    }
  }
#ifdef BINARYSUB_ENABLE_FIELD_ORIGINS
  // Field-origin coverage: how many record fields still carry a stamped
  // origin after solving/merging.  Gated so it costs nothing unless asked for.
  if (diagEnabled("field-origins")) {
    std::set<const binarysub::TypeNode *> Seen;
    std::size_t Records = 0;
    std::size_t Fields = 0;
    std::size_t FieldsWithOrigins = 0;
    std::function<void(const SimpleType &)> Walk = [&](const SimpleType &Ty) {
      if (!Ty || !Seen.insert(Ty.get()).second) {
        return;
      }
      if (auto *Mem = Ty->getAsTMemObject()) {
        ++Records;
        for (std::size_t I = 0; I < Mem->fields.size(); ++I) {
          ++Fields;
          if (I < Mem->fieldOrigins.size() && !Mem->fieldOrigins[I].empty()) {
            ++FieldsWithOrigins;
          }
        }
        for (const auto &[FieldName, FieldTy] : Mem->fields) {
          Walk(FieldTy);
        }
        if (Mem->directLoad) {
          Walk(Mem->directLoad->to);
        }
        if (Mem->directStore) {
          Walk(Mem->directStore->to);
        }
        return;
      }
      if (auto *F = Ty->getAsTFunction()) {
        for (const auto &Arg : F->args) {
          Walk(Arg);
        }
        Walk(F->result);
      }
    };
    for (const auto &[Val, Node] : V2N) {
      if (auto *VS = Node ? Node->getAsVariableState() : nullptr) {
        for (const auto &Bound : VS->lowerBounds) {
          Walk(Bound);
        }
        for (const auto &Bound : VS->upperBounds) {
          Walk(Bound);
        }
      }
    }
    std::cerr << "[field-origin] scc=" << Name << " records=" << Records
              << " fields=" << Fields << " with_origins=" << FieldsWithOrigins
              << "\n";
  }
#endif
#endif
  TypeBuilder TB(TBCtx);

  auto convertSolvedType = [&](SimpleType Ty, bool Pos,
                               llvm::StringRef RootLabel) {
    // 诊断（NOTDEC_TRACE_VALUE=<子串>）：打印某个值在求解后挂了哪些界。
    // 用来对比两次运行里同一个值"取类型的来源"是否相同。
    const char *TraceWant = std::getenv("NOTDEC_TRACE_VALUE");
    const bool TraceThisValue = TraceWant != nullptr && TraceWant[0] != '\0' &&
                                RootLabel.contains(TraceWant);
    if (TraceThisValue) {
      {
        std::cerr << "[value-trace] " << RootLabel.str() << " pos=" << Pos
                  << "\n";
        auto PrintBounds = [&](const char *Side,
                               const std::vector<SimpleType> &Bounds) {
          std::cerr << "  " << Side << " count=" << Bounds.size() << "\n";
          for (std::size_t I = 0; I < Bounds.size() && I < 400; ++I) {
            std::string Text = binarysub::debug_string(Bounds[I]);
            if (Text.size() > 150) {
              Text.resize(150);
            }
            std::cerr << "  " << Side << "[" << I << "] " << Text << "\n";
          }
        };
        if (auto *VS = Ty->getAsVariableState()) {
          std::cerr << "  var id=" << VS->id << " size=" << VS->size << "\n";
          PrintBounds("lower", VS->lowerBounds);
          PrintBounds("upper", VS->upperBounds);
        } else {
          std::cerr << "  (root is not a variable)\n";
        }
      }
    }
    binarysub::UTypePtr SolvedTy = nullptr;
    if (Ty->isVariableState()) {
      auto It = Res.find(PolarVar{.var = Ty, .pos = Pos});
      if (It != Res.end()) {
        SolvedTy = It->second;
      }
    } else {
      SolvedTy = binarysub::coalesceType(Ty, Pos);
    }
    if (TraceThisValue) {
      std::string SolvedText =
          SolvedTy ? binarysub::printType(SolvedTy) : std::string("null");
      if (SolvedText.size() > 1500) {
        SolvedText.resize(1500);
        SolvedText += "...";
      }
      std::cerr << "  solved=" << SolvedText << "\n";
    }
    if (!SolvedTy) {
      return static_cast<ast::HType *>(nullptr);
    }
    TB.setDebugRootLabel(RootLabel.str());
    auto *Converted = TB.convert(SolvedTy);
    TB.setDebugRootLabel(std::nullopt);
    return Converted;
  };

  const bool ConvertProgress =
      binarysub::env_flag("NOTDEC_CONVERT_PROGRESS");
  auto convertStart = std::chrono::steady_clock::now();
  auto reportConvertProgress = [&](std::size_t Done, std::size_t Total) {
    if (!ConvertProgress) {
      return;
    }
    auto Elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - convertStart)
                       .count();
    llvm::errs() << "[convert-progress] scc=" << Name << " done=" << Done
                 << " total=" << Total << " elapsed_ms=" << Elapsed << "\n";
  };
  // Partial parameter polymorphism (C1): a declared-monomorphic position is
  // reported as the one shared node every call site merged into - for BOTH
  // bounds - instead of the function's own generalized formal.  genTypes runs
  // after the whole bottom-up phase and re-solves this group's roots, so the
  // shared node's solution already contains every call-site merge.
  // HType lowering is order-sensitive: TypeBuilder keeps per-SCC state
  // (TypeCache/RecordDeclByRequirement/InProgress) and HTypeContext/FreshName
  // are shared by every value, so which value is converted first changes
  // recursive cycle fallbacks, decl identity and decl numbering.  V2N is a
  // std::map<ExtValuePtr, ...> whose iteration follows llvm::Value* addresses;
  // convert in stable-label order instead so the HType report and lvar map do
  // not depend on the allocator state.  Labels are unique for real values; the
  // content hash is only a deterministic tie-breaker for malformed input.
  struct OrderedValueEntry {
    std::string StableLabel;
    ExtValuePtr Key;
    SimpleType Type;
  };
  std::vector<OrderedValueEntry> OrderedV2N;
  OrderedV2N.reserve(V2N.size());
  for (const auto &Ent : V2N) {
    OrderedV2N.push_back({toStableString(Ent.first), Ent.first, Ent.second});
  }
  std::stable_sort(
      OrderedV2N.begin(), OrderedV2N.end(),
      [](const OrderedValueEntry &Lhs, const OrderedValueEntry &Rhs) {
        if (Lhs.StableLabel != Rhs.StableLabel) {
          return Lhs.StableLabel < Rhs.StableLabel;
        }
        return binarysub::stableTypeNodeHash(Lhs.Type) <
               binarysub::stableTypeNodeHash(Rhs.Type);
      });
  std::size_t ConvertCount = 0;
  for (auto &Ent : OrderedV2N) {
    auto RootLabel = formatTypeBuilderRootLabel(Ent.Key);
    auto *Lower = convertSolvedType(Ent.Type, true, RootLabel + " lower");
    ValueTypesLower.insert({Ent.Key, Lower});
    ++ConvertCount;
    if (ConvertCount % 5000 == 0) {
      reportConvertProgress(ConvertCount, V2N.size());
    }
  }
  Timing.Lower = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("lower", Timing.Lower);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  if (SolveGlobals) {
    auto MemUTy = Res.at(PolMem);
    TB.setDebugRootLabel(std::string("<memory>"));
    ValueTypesUpper.insert({nullptr, TB.convert(MemUTy)});
    TB.setDebugRootLabel(std::nullopt);

    if (StorageType != nullptr && StorageFields != nullptr) {
      auto It = Res.find(PolStorage);
      if (It != Res.end() && It->second != nullptr) {
        TB.setDebugRootLabel(std::string("<storage>"));
        StorageHType = TB.convertStorageRecord(It->second, *StorageFields);
        TB.setDebugRootLabel(std::nullopt);
        if (StorageHType != nullptr && StorageHType->isRecordType()) {
          StorageDecl = StorageHType->getAsRecordDecl();
        }
      }
    }
  }
  for (auto &Ent : OrderedV2N) {
    auto RootLabel = formatTypeBuilderRootLabel(Ent.Key);
    auto *Upper = convertSolvedType(Ent.Type, false, RootLabel + " upper");
    ValueTypesUpper.insert({Ent.Key, Upper});
    ++ConvertCount;
    if (ConvertCount % 5000 == 0) {
      reportConvertProgress(ConvertCount, V2N.size() * 2);
    }
  }
  reportConvertProgress(V2N.size() * 2, V2N.size() * 2);
  Timing.Upper = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("upper", Timing.Upper);

  PhaseWallStart = GenTypesClock::now();
  PhaseCpuStart =
      GenTypesDiag ? currentProcessCpuTime() : ProcessCpuSnapshot{};
  if (auto WorkDir = notdec::getWorkDirOpt()) {
    appendDebugValueTypes(*WorkDir, Name, V2N, ContraVariantValues, Res,
                          OriginalVariableSources, SolveGlobals, PolMem,
                          DebugLabelCache);
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    const std::vector<std::string> *BoundOriginTable =
        &boundOriginTable().Descriptions;
#else
    const std::vector<std::string> *BoundOriginTable = nullptr;
#endif
    appendDebugVarOrigins(*WorkDir, Name, V2N, ContraVariantValues, Res,
                          OriginalVariableSources, SolveGlobals, PolMem,
                          DebugLabelCache, BoundOriginTable);
  }
  Timing.DebugOutput = finishGenTypesPhase(PhaseWallStart, PhaseCpuStart);
  reportGenTypesStage("debug_output", Timing.DebugOutput);
  return Timing;
}

void ConstraintsGenerator::releaseBinarysubState() {
  for (auto &Ent : V2N) {
    binarysub::release_type_graph(Ent.second);
  }
  binarysub::release_type_graph(MemoryType);
  V2N = {};
  ContraVariantValues.clear();
  OriginalVariableSources.clear();
  unhandledCalls.clear();
}

namespace {

// True when the report entry belongs to a position the function declared
// non-polymorphic.  Such an entry may come from a caller's generator (which
// solves the shared node) and must win over the owning SCC's entry, because
// every call site merged into that shared node.
bool isMonomorphicReportKey(const ExtValuePtr &Key) {
  if (auto *V = std::get_if<llvm::Value *>(&Key)) {
    auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(*V);
    if (Arg == nullptr) {
      return false;
    }
    const auto Spec = resolvePolymorphicPositionSpec(*Arg->getParent());
    for (unsigned Mono : Spec.MonomorphicArgs) {
      if (Mono == Arg->getArgNo()) {
        return true;
      }
    }
    return false;
  }
  if (auto *RV = std::get_if<ReturnValue>(&Key)) {
    return resolvePolymorphicPositionSpec(*RV->Func).MonomorphicReturn;
  }
  return false;
}

} // namespace

void MLsubRecovery::genASTTypes(llvm::Module &M) {
  // Read-only: which type variable do the obstack-style argument-0 views
  // resolve to?  Same representative pointer == same variable, which answers
  // whether the union of members comes from variable merging or from several
  // variables sharing one memory object.
  if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
    ConstraintsGenerator *L0 = nullptr;
    for (auto &Group : AG.AllSCCs) {
      if (Group.level == 0 && Group.Generator != nullptr) {
        L0 = Group.Generator.get();
        break;
      }
    }
    std::size_t Printed = 0;
    if (L0 != nullptr) {
      for (llvm::Function &Fn : M) {
        if (Printed >= 40 || Fn.arg_size() == 0) {
          continue;
        }
        auto *Arg = const_cast<llvm::Argument *>(Fn.getArg(0));
        SimpleType Node = L0->getNodeOrNull(getExtValuePtr(Arg, nullptr));
        if (Node == nullptr) {
          continue;
        }
        SimpleType Rep = binarysub::resolve_variable(Node);
        std::string Text =
            Rep ? binarysub::debug_string(Rep) : std::string("<null>");
        std::set<long> Offsets;
        for (std::size_t P = 0; (P = Text.find('@', P)) != std::string::npos;
             ++P) {
          std::size_t Q = P + 1;
          long Value = 0;
          bool Any = false;
          while (Q < Text.size() && std::isdigit((unsigned char)Text[Q])) {
            Value = Value * 10 + (Text[Q] - '0');
            ++Q;
            Any = true;
          }
          if (Any && Q < Text.size() && Text[Q] == ':') {
            Offsets.insert(Value);
          }
        }
        const bool Obstackish =
            Fn.getName().contains("obstack") ||
            (Offsets.count(8) != 0 && Offsets.count(64) != 0 &&
             Offsets.count(80) != 0);
        if (!Obstackish) {
          continue;
        }
        llvm::errs() << "[argshare] " << Fn.getName() << " arg0 node="
                     << static_cast<const void *>(Node.get())
                     << " rep=" << static_cast<const void *>(Rep.get())
                     << " offsets=";
        for (long O : Offsets) {
          llvm::errs() << "@" << O << " ";
        }
        llvm::errs() << "\n";
        ++Printed;
      }
    }
  }
  ResultVal = std::make_unique<Result>();
  ResultVal->PrintEmptyStorageSection = isEVMModule(M);
  EVMStores.clear();
  // 合并所有类型到一个大的 HTypeResult 里面。
  for (std::size_t Ind = 0; Ind < AG.AllSCCs.size(); ++Ind) {
    auto &Data = AG.AllSCCs.at(Ind);
    for (auto &Ent : Data.Generator->ValueTypesLower) {
      // Polymorphic callees temporarily solve caller interface values so calls can
      // instantiate their summaries. Keep the owning SCC's HType and ignore those
      // later interface copies when building the final module-level result.
      if (isMonomorphicReportKey(Ent.first)) {
        // Prefer the level-0 generator's entry: the shared node is registered
        // as a root there, so its solution contains every call site's merges.
        if (Data.level == 0 ||
            ResultVal->ValueTypesLower.count(Ent.first) == 0) {
          ResultVal->ValueTypesLower[Ent.first] = Ent.second;
        }
      } else {
        ResultVal->ValueTypesLower.insert(Ent);
      }
    }
    for (auto &Ent : Data.Generator->ValueTypesUpper) {
      if (isMonomorphicReportKey(Ent.first)) {
        if (Data.level == 0 ||
            ResultVal->ValueTypesUpper.count(Ent.first) == 0) {
          ResultVal->ValueTypesUpper[Ent.first] = Ent.second;
        }
      } else {
        ResultVal->ValueTypesUpper.insert(Ent);
      }
    }
    ResultVal->ContraVariantValues.insert(
        Data.Generator->SnapshotContraVariantValues.begin(),
        Data.Generator->SnapshotContraVariantValues.end());
    if (isEVMModule(M)) {
      for (const auto &Ent : Data.Generator->EVMStoreAccesses.StoresByAddr) {
        for (const RecordedStore &Store : Ent.second) {
          auto *StoreInst =
              llvm::dyn_cast_or_null<llvm::StoreInst>(Store.Source);
          if (StoreInst == nullptr) {
            continue;
          }
          EVMStores.push_back(EVMStoreEvidence{
              .Addr = Store.Addr,
              .StoredValue = StoreInst->getValueOperand(),
              .BitSize = Store.BitSize,
              .Source = Store.Source,
          });
        }
      }
    }
  }
  ResultVal->HTCtx = HCtx;
  // handle Memory type.
  auto Mem = AG.AllSCCs.at(0).Generator->ValueTypesUpper.at(nullptr);
  ResultVal->MemoryType = Mem;
  if (Mem->isRecordType()) {
    ResultVal->MemoryDecl = Mem->getAsRecordDecl();
  }
  auto *Storage = AG.AllSCCs.at(0).Generator->StorageHType;
  ResultVal->StorageType = Storage;
  ResultVal->StorageDecl = AG.AllSCCs.at(0).Generator->StorageDecl;
  normalizeHTypeResult(*ResultVal);
  // 交互式命名：decl/field 名在 HType 物化阶段应用，dump 和所有后端看到同一份
  // 名字；值名不在这里改（会破坏稳定 selector），由输出 pass 处理。
  if (!NameBindingsFile.empty()) {
    naming::NameBindings Bindings;
    std::string LoadError;
    if (!naming::loadNameBindings(NameBindingsFile, Bindings, LoadError)) {
      // CLI 侧已经做过一次同样的校验，正常路径到不了这里；保留一条错误而不是
      // 静默跳过，避免"以为命名生效了"。
      llvm::errs() << "Error: " << LoadError << "\n";
    } else {
      auto Report = naming::applyTypeNames(Bindings, M, *ResultVal);
      Report.printSummary(llvm::errs());
      if (!NamesReportPath.empty()) {
        std::string WriteError;
        // 用合并写：值名 pass 可能已经先写过同一个报告文件。
        if (!naming::mergeReportJSON(NamesReportPath, Report, WriteError)) {
          llvm::errs() << "Error: " << WriteError << "\n";
        }
      }
    }
  }
  if (!EmitTypeCatalogPath.empty()) {
    std::string CatalogError;
    if (!naming::writeTypeCatalog(EmitTypeCatalogPath, M, *ResultVal,
                                  CatalogError)) {
      llvm::errs() << "Error: " << CatalogError << "\n";
    } else {
      std::cout << "Type catalog: " << EmitTypeCatalogPath << "\n";
    }
  }
  if (auto WorkDir = notdec::getWorkDirOpt()) {
    writeDebugEVMMarkerFacts(*WorkDir, M);
    writeDebugValueHTypes(*WorkDir, *ResultVal);
    writeDebugImportantHTypes(*WorkDir, *ResultVal);
  }
}

void MLsubRecovery::topDownConstraintPhase() {
  // The current MLsub implementation finishes all constraint generation and
  // cross-SCC summary instantiation in bottomUpPhase(). Keep this boundary
  // explicit so a future caller-to-callee propagation pass can mutate the
  // completed SimpleType graph before solveAndLowerTypes() starts.
}

void MLsubRecovery::solveAndLowerTypes() {

  if (!HCtx) {
    HCtx = std::make_shared<ast::HTypeContext>();
  }
  // The cache spans every SCC because instantiated values can appear in more
  // than one report. It is unused when workdir output is disabled.
  ExtValueLabelCache DebugValueLabels;
  ExtValueLabelCache *DebugLabelCache =
      notdec::getWorkDirOpt() ? &DebugValueLabels : nullptr;
  const bool GenTypesDiag =
      diagEnabled("simplify");
  std::optional<GenTypesTiming> TotalTiming;
  for (std::size_t Ind = 0; Ind < AG.AllSCCs.size(); ++Ind) {
    auto &Data = AG.AllSCCs.at(Ind);
    // 尝试运行简化算法，保存到ValueTypes里面。
    // solve memory if ind == 0
    auto CurrentTiming = Data.Generator->genTypes(
        *HCtx, Mod.getDataLayout().getPointerSize(), Ind == 0,
        DebugLabelCache);
    if (GenTypesDiag) {
      if (!TotalTiming) {
        TotalTiming = CurrentTiming;
      } else {
        addGenTypesTiming(*TotalTiming, CurrentTiming);
      }
    }
  }
  if (GenTypesDiag) {
    // The context is shared across SCCs; its interning tables are the retained
    // lowered type graph. Print their sizes to attribute RSS (see
    // microsub2/logs/20261023-195).
    std::ostringstream Stats;
    HCtx->dumpStats(Stats);
    llvm::errs() << Stats.str() << "\n";
  }
  if (TotalTiming) {
    auto ReportTotal = [&](llvm::StringRef Stage,
                           const GenTypesPhaseTiming &Phase) {
      llvm::errs() << "[gen-types-summary] stage=" << Stage
                   << " sccs=" << AG.AllSCCs.size();
      printGenTypesTimingFields(Phase);
      llvm::errs() << "\n";
    };
    ReportTotal("prepare", TotalTiming->Prepare);
    ReportTotal("bulk", TotalTiming->Bulk);
    ReportTotal("lower", TotalTiming->Lower);
    ReportTotal("upper", TotalTiming->Upper);
    ReportTotal("debug_output", TotalTiming->DebugOutput);
  }
  if (binarysub::env_flag("NOTDEC_WORKLIST_SNAPSHOT")) {
    binarysub::emit_type_graph_summary("solve-and-lower-types-end");
  }
  if (MergeEval) {
    MergeEval->finish(AG);
  }
  for (auto &Data : AG.AllSCCs) {
    Data.Generator->releaseBinarysubState();
  }
  binarysub::release_type_graph(StorageType);
  StorageType = nullptr;
  StorageFields.clear();
}


// #region ConstraintsGenerator::MLsubVisitor

// Helper functions

} // namespace notdec::mlsub
