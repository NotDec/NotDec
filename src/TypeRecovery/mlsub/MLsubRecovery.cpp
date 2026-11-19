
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

void MLsubRecovery::runImpl() {
  auto &M = const_cast<llvm::Module &>(Mod);
  LoadedPostConstraintState = false;
  NeedPseudoKeys = !EmitMergeListPath.empty() || UseMergeList;
  if (!MergeEvalDir.empty()) {
    MergeEval = std::make_shared<MergePolicyEval>(M, MergeEvalDir, PointerSize);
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

const llvm::json::Value *
MLsubRecovery::getExtraConstraintsSpec(const llvm::Function &Func) const {
  return getOverrideSpecImpl(ExtraConstraintsDoc, ExtraConstraintsFuncs, Func);
}

namespace {

// Cached once, like the other policy accessors above.
const std::map<std::string, llvm::json::Value> &unifiedPndiffSpecs() {
  static const std::map<std::string, llvm::json::Value> Specs =
      loadPolyPolicyConfig().PndiffSpecs;
  return Specs;
}

llvm::StringRef stripUnderscores(llvm::StringRef Name) {
  while (!Name.empty() && Name.front() == '_') {
    Name = Name.drop_front();
  }
  return Name;
}

} // namespace

const llvm::json::Value *
MLsubRecovery::getSummaryOverrideSpec(const llvm::Function &Func) const {
  if (auto *Spec =
          getOverrideSpecImpl(SummaryOverrideDoc, SummaryOverrideFuncs, Func)) {
    return Spec;
  }
  // Unified policy documents may carry PNDiff annotations; hand them to the same
  // application path the summary override uses.
  const auto &Unified = unifiedPndiffSpecs();
  if (Unified.empty()) {
    return nullptr;
  }
  if (auto It = Unified.find(Func.getName().str()); It != Unified.end()) {
    return &It->second;
  }
  for (const auto &Ent : Unified) {
    if (stripUnderscores(Ent.first) == stripUnderscores(Func.getName())) {
      return &Ent.second;
    }
  }
  return nullptr;
}

// Exposed to PolymorphicMarkingPass so its report can name the policy-file
// source; the policy struct itself stays private to this translation unit.
std::set<std::string> loadPolyPolicyFunctionNames() {
  return loadPolyPolicyConfig().PolyFuncs;
}

namespace {

llvm::StringRef stripLeadingUnderscores(llvm::StringRef Name) {
  while (!Name.empty() && Name.front() == '_') {
    Name = Name.drop_front();
  }
  return Name;
}

// NOTDEC_RET_ALIAS="memcpy:0,memmove:0" (same syntax as the JSON key
// "ret_alias_of_arg": {"memcpy": 0}); the env wins so the annotation can be
// tried without editing the policy file.
const std::map<std::string, unsigned int> &envRetAliasOfArg() {
  static const std::map<std::string, unsigned int> Aliases = [] {
    std::map<std::string, unsigned int> Result;
    const char *Raw = std::getenv("NOTDEC_RET_ALIAS");
    if (Raw == nullptr || *Raw == '\0') {
      return Result;
    }
    llvm::SmallVector<llvm::StringRef, 8> Entries;
    llvm::StringRef(Raw).split(Entries, ',');
    for (llvm::StringRef Entry : Entries) {
      auto [Name, IndexText] = Entry.split(':');
      Name = Name.trim();
      IndexText = IndexText.trim();
      if (Name.empty() || IndexText.empty()) {
        continue;
      }
      unsigned int AliasArg = 0;
      if (IndexText.getAsInteger(10, AliasArg)) {
        continue;
      }
      Result[stripLeadingUnderscores(Name).str()] = AliasArg;
    }
    return Result;
  }();
  return Aliases;
}

} // namespace

const std::set<unsigned int> &envPointerArgs() {
  static const std::set<unsigned int> Empty;
  return Empty;
}

bool annotationMatches(const std::string &Key, llvm::StringRef Normalized) {
  return stripLeadingUnderscores(Key) == Normalized;
}

// Built-in semantics for the recognized C library family.  These are what the
// lifted PLT stub bodies used to encode (a body recognized as llvm.memcpy marks
// both pointer arguments and ties the result to the destination); declaring the
// stubs instead of lifting them must not lose that information, otherwise the
// accuracy drops (O0/stat 0.6416 -> 0.4116 measured before this table existed).
struct BuiltinImportSemantics {
  std::set<unsigned int> PointerArgs;
  bool PointerRet = false;
  std::optional<unsigned int> RetAlias;
  std::vector<std::pair<unsigned int, unsigned int>> ArgAliases;
};

const std::map<std::string, BuiltinImportSemantics> &
builtinImportSemantics() {
  static const std::map<std::string, BuiltinImportSemantics> Table = [] {
    std::map<std::string, BuiltinImportSemantics> T;
    auto Add = [&](const char *Name, std::set<unsigned int> Ptr, bool PtrRet,
                   std::optional<unsigned int> RetAlias,
                   std::vector<std::pair<unsigned int, unsigned int>> Aliases) {
      T.emplace(Name, BuiltinImportSemantics{std::move(Ptr), PtrRet, RetAlias,
                                             std::move(Aliases)});
    };
    // Copies: destination and source have the same pointee type, and the
    // destination is returned (mempcpy returns dest + n, bcopy returns void).
    Add("memcpy", {0, 1}, false, 0u, {{0, 1}});
    Add("memmove", {0, 1}, false, 0u, {{0, 1}});
    Add("strcpy", {0, 1}, false, 0u, {{0, 1}});
    Add("strncpy", {0, 1}, false, 0u, {{0, 1}});
    Add("mempcpy", {0, 1}, false, std::nullopt, {{0, 1}});
    Add("bcopy", {0, 1}, false, std::nullopt, {{0, 1}});
    Add("__memcpy_chk", {0, 1}, false, 0u, {{0, 1}});
    Add("__memmove_chk", {0, 1}, false, 0u, {{0, 1}});
    Add("__strcpy_chk", {0, 1}, false, 0u, {{0, 1}});
    Add("__strncpy_chk", {0, 1}, false, 0u, {{0, 1}});
    // Not copies: only the pointer evidence / the returned destination.
    Add("memset", {0}, false, 0u, {});
    Add("strcat", {0, 1}, false, 0u, {});
    Add("strncat", {0, 1}, false, 0u, {});
    return T;
  }();
  return Table;
}

bool importSemanticsEnabled(const char *Kind) {
  static const std::string Spec = [] {
    const char *V = std::getenv("NOTDEC_IMPORT_SEMANTICS");
    return std::string(V == nullptr ? "all" : V);
  }();
  if (Spec == "none") {
    return false;
  }
  if (Spec == "ret1") {
    return std::string(Kind) == "ret";
  }
  if (Spec == "all") {
    return true;
  }
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  llvm::StringRef(Spec).split(Parts, ',');
  for (llvm::StringRef Part : Parts) {
    if (Part.trim() == Kind) {
      return true;
    }
  }
  return false;
}

const BuiltinImportSemantics *lookupBuiltinSemantics(llvm::StringRef Name) {
  const auto &Table = builtinImportSemantics();
  const std::string Normalized = stripLeadingUnderscores(Name).str();
  for (const auto &Ent : Table) {
    if (stripLeadingUnderscores(Ent.first) == Normalized) {
      return &Ent.second;
    }
  }
  return nullptr;
}

std::vector<std::pair<unsigned int, unsigned int>>
lookupArgAliases(const llvm::Function &F) {
  std::vector<std::pair<unsigned int, unsigned int>> Out;
  if (const auto *B = lookupBuiltinSemantics(F.getName());
      B && importSemanticsEnabled("arg")) {
    Out = B->ArgAliases;
  }
  const std::string Normalized = stripLeadingUnderscores(F.getName()).str();
  const auto &Config = loadPolyPolicyConfig();
  for (const auto &Ent : Config.ArgAliases) {
    if (annotationMatches(Ent.first, Normalized)) {
      Out.insert(Out.end(), Ent.second.begin(), Ent.second.end());
    }
  }
  if (const char *Raw = std::getenv("NOTDEC_ARG_ALIAS")) {
    llvm::SmallVector<llvm::StringRef, 8> Entries;
    llvm::StringRef(Raw).split(Entries, ',');
    for (llvm::StringRef Entry : Entries) {
      auto [Name, Pairs] = Entry.split(':');
      if (stripLeadingUnderscores(Name.trim()) != Normalized) {
        continue;
      }
      llvm::SmallVector<llvm::StringRef, 8> Items;
      Pairs.split(Items, ';');
      for (llvm::StringRef Item : Items) {
        auto [L, R] = Item.split('=');
        unsigned int LI = 0;
        unsigned int RI = 0;
        if (!L.trim().getAsInteger(10, LI) && !R.trim().getAsInteger(10, RI)) {
          Out.emplace_back(LI, RI);
        }
      }
    }
  }
  return Out;
}


std::set<unsigned int> lookupPointerArgs(const llvm::Function &F) {
  const std::string Normalized = stripLeadingUnderscores(F.getName()).str();
  std::set<unsigned int> Out;
  if (const auto *B = lookupBuiltinSemantics(F.getName());
      B && importSemanticsEnabled("ptr")) {
    Out = B->PointerArgs;
  }
  const auto &Config = loadPolyPolicyConfig().PointerArgs;
  for (const auto &Ent : Config) {
    if (annotationMatches(Ent.first, Normalized)) {
      Out.insert(Ent.second.begin(), Ent.second.end());
    }
  }
  // Env form: NOTDEC_POINTER_ARGS="memcpy:0,1;free:0"
  if (const char *Raw = std::getenv("NOTDEC_POINTER_ARGS")) {
    llvm::SmallVector<llvm::StringRef, 8> Entries;
    llvm::StringRef(Raw).split(Entries, ';');
    for (llvm::StringRef Entry : Entries) {
      auto [Name, ArgsText] = Entry.split(':');
      if (stripLeadingUnderscores(Name.trim()) != Normalized) {
        continue;
      }
      llvm::SmallVector<llvm::StringRef, 8> Args;
      ArgsText.split(Args, ',');
      for (llvm::StringRef A : Args) {
        unsigned int Index = 0;
        if (!A.trim().getAsInteger(10, Index)) {
          Out.insert(Index);
        }
      }
    }
  }
  return Out;
}

bool lookupPointerRet(const llvm::Function &F) {
  if (const auto *B = lookupBuiltinSemantics(F.getName());
      B && B->PointerRet && importSemanticsEnabled("ptr")) {
    return true;
  }
  const std::string Normalized = stripLeadingUnderscores(F.getName()).str();
  for (const auto &Name : loadPolyPolicyConfig().PointerRet) {
    if (annotationMatches(Name, Normalized)) {
      return true;
    }
  }
  if (const char *Raw = std::getenv("NOTDEC_POINTER_RET")) {
    llvm::SmallVector<llvm::StringRef, 8> Entries;
    llvm::StringRef(Raw).split(Entries, ',');
    for (llvm::StringRef Entry : Entries) {
      if (stripLeadingUnderscores(Entry.trim()) == Normalized) {
        return true;
      }
    }
  }
  return false;
}

std::optional<unsigned int> lookupRetAliasOfArg(const llvm::Function &F) {
  if (const auto *B = lookupBuiltinSemantics(F.getName());
      B && B->RetAlias && importSemanticsEnabled("ret")) {
    return B->RetAlias;
  }
  const std::string Normalized = stripLeadingUnderscores(F.getName()).str();
  if (auto It = envRetAliasOfArg().find(Normalized);
      It != envRetAliasOfArg().end()) {
    return It->second;
  }
  const auto &Aliases = loadPolyPolicyConfig().RetAliasOfArg;
  for (const auto &Ent : Aliases) {
    if (stripLeadingUnderscores(Ent.first) == Normalized) {
      return Ent.second;
    }
  }
  return std::nullopt;
}

std::optional<unsigned int>
MLsubRecovery::retAliasArgOf(const llvm::Function &F) const {
  return lookupRetAliasOfArg(F);
}

namespace {

// "name:args=0,2;ret=1,name2:args=1" - parsed once, cached.
const std::map<std::string, PolymorphicPositionSpec> &
monomorphicPositionOverrides() {
  static const std::map<std::string, PolymorphicPositionSpec> Overrides = [] {
    std::map<std::string, PolymorphicPositionSpec> Result;
    const char *Raw = std::getenv("NOTDEC_POLY_MONOMORPHIC");
    if (Raw == nullptr || *Raw == '\0') {
      return Result;
    }
    llvm::SmallVector<llvm::StringRef, 8> Entries;
    llvm::StringRef(Raw).split(Entries, ',');
    for (llvm::StringRef Entry : Entries) {
      auto [Name, SpecText] = Entry.split(':');
      Name = Name.trim();
      if (Name.empty()) {
        continue;
      }
      auto Spec = PolymorphicPositionSpec::parse(SpecText.trim());
      if (!Spec) {
        llvm::errs() << "Warning: ignoring malformed NOTDEC_POLY_MONOMORPHIC "
                        "entry: "
                     << Entry << "\n";
        continue;
      }
      Result[Name.str()] = *Spec;
    }
    return Result;
  }();
  return Overrides;
}

} // namespace

PolymorphicPositionSpec
resolvePolymorphicPositionSpec(const llvm::Function &F) {
  if (auto Spec = getPolymorphicPositionSpec(F)) {
    if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
      llvm::errs() << "[poly-mono-resolve] " << F.getName()
                   << " from metadata: " << Spec->str() << "\n";
    }
    return *Spec;
  }
  const std::string Name = F.getName().str();
  const auto &Overrides = monomorphicPositionOverrides();
  if (auto It = Overrides.find(Name); It != Overrides.end()) {
    if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
      llvm::errs() << "[poly-mono-resolve] " << Name
                   << " from env: " << It->second.str() << "\n";
    }
    return It->second;
  }
  // Read the policy once: this resolver runs for every unhandled call.
  static const std::map<std::string, PolymorphicPositionSpec> Policy =
      loadPolyPolicyConfig().MonomorphicPositions;
  if (auto It = Policy.find(Name); It != Policy.end()) {
    if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
      llvm::errs() << "[poly-mono-resolve] " << Name
                   << " from policy: " << It->second.str() << "\n";
    }
    return It->second;
  }
  // Positive position annotation: generalize only the listed positions.  The
  // solver consumes the negative form, so fill in every other argument and the
  // return.  The function still has to be marked (a scheme boundary); without
  // the mark there is nothing to instantiate.
  static const std::map<std::string, PolymorphicPositionSpec> PolyPolicy =
      loadPolyPolicyConfig().PolymorphicPositions;
  if (auto It = PolyPolicy.find(Name); It != PolyPolicy.end()) {
    PolymorphicPositionSpec Neg;
    for (unsigned I = 0; I < F.arg_size(); ++I) {
      if (std::find(It->second.MonomorphicArgs.begin(),
                    It->second.MonomorphicArgs.end(),
                    I) == It->second.MonomorphicArgs.end()) {
        Neg.MonomorphicArgs.push_back(I);
      }
    }
    if (!It->second.MonomorphicReturn) {
      Neg.MonomorphicReturn = true;
    }
    if (binarysub::env_flag("NOTDEC_POLY_MONO_DIAG")) {
      llvm::errs() << "[poly-mono-resolve] " << Name
                   << " from positive policy: " << Neg.str() << "\n";
    }
    return Neg.empty() ? PolymorphicPositionSpec{} : Neg;
  }
  return {};
}

bool MLsubRecovery::isSummaryOverridePolymorphic(
    const llvm::Function &Func) const {
  auto *Spec = getSummaryOverrideSpec(Func);
  if (Spec == nullptr) {
    return false;
  }
  const auto *Obj = Spec->getAsObject();
  if (Obj == nullptr) {
    return false;
  }
  if (auto Flag = Obj->getBoolean("is_polymorphic")) {
    return *Flag;
  }
  return false;
}

bool MLsubRecovery::isOpaqueBody(const llvm::Function &Func) const {
  auto *Spec = getSummaryOverrideSpec(Func);
  if (Spec == nullptr) {
    return false;
  }
  const auto *Obj = Spec->getAsObject();
  if (Obj == nullptr) {
    return false;
  }
  if (auto Flag = Obj->getBoolean("opaque_body")) {
    return *Flag;
  }
  return false;
}

const llvm::json::Value *
MLsubRecovery::getSignatureOverrideSpec(const llvm::Function &Func) const {
  return getOverrideSpecImpl(SignatureOverrideDoc, SignatureOverrideFuncs,
                             Func);
}

MLsubRecovery::OverrideTypeRecipe
MLsubRecovery::buildOverrideType(const llvm::json::Value &Expr,
                                 OverrideBuildContext &Ctx,
                                 llvm::StringRef Path, bool AllowNull) {
  OverrideTypeRecipe Recipe;
  if (Expr.getAsNull()) {
    if (!AllowNull) {
      failSignatureOverride(Path, "null is only allowed for function return");
    }
    return Recipe;
  }

  const auto &Obj = requireObject(Expr, Path);
  auto Kind = Obj.getString("kind");
  if (!Kind) {
    failSignatureOverride(Path, "missing string field 'kind'");
  }

  if (*Kind == "primitive") {
    auto Name = requireString(Obj, "name", Path);
    auto Bits = requireInteger(Obj, "bits", Path);
    if (Bits <= 0) {
      failSignatureOverride(Path, "primitive bits must be positive");
    }

    auto &Registry = binarysub::globalPrimitiveSemanticRegistry();
    if (const auto *Family = Registry.findFamilyByCanonicalName(Name)) {
      if (Family->bits != static_cast<std::uint32_t>(Bits)) {
        failSignatureOverride(Path,
                              "semantic primitive bit width mismatch");
      }
    } else if (Name != "bool" && Name != "sint" && Name != "uint" &&
               Name != "float" && Name != "double" && Name != "char") {
      failSignatureOverride(Path, "unknown primitive name");
    }

    Recipe.Root =
        binarysub::make_primitive(Name.str(), static_cast<std::uint32_t>(Bits));
    return Recipe;
  }

  if (*Kind == "var") {
    auto ID = requireInteger(Obj, "id", Path);
    auto Bits = requireInteger(Obj, "bits", Path);
    if (ID < 0 || Bits <= 0) {
      failSignatureOverride(Path, "var id/bits must be positive");
    }
    auto Width = static_cast<std::uint32_t>(Bits);
    auto WidthIt = Ctx.VarBitWidths.find(ID);
    if (WidthIt != Ctx.VarBitWidths.end() && WidthIt->second != Width) {
      failSignatureOverride(Path, "var bits mismatch for reused id");
    }
    auto It = Ctx.Vars.find(ID);
    if (It == Ctx.Vars.end()) {
      auto Ty = binarysub::make_variable(Ctx.Generator.lvl, Width);
      Ctx.Vars.insert({ID, Ty});
      Ctx.VarBitWidths.insert({ID, Width});
      Recipe.Root = Ty;
    } else {
      Recipe.Root = It->second;
    }
    return Recipe;
  }

  if (*Kind == "ref") {
    auto ID = requireInteger(Obj, "id", Path);
    if (ID < 0) {
      failSignatureOverride(Path, "ref id must be non-negative");
    }
    auto It = Ctx.Vars.find(ID);
    if (It == Ctx.Vars.end()) {
      failSignatureOverride(Path, "ref points to an undefined var id");
    }
    Recipe.Root = It->second;
    return Recipe;
  }

  if (*Kind == "ptr") {
    Recipe.Root = binarysub::fresh_variable(Ctx.Generator.lvl,
                                            Ctx.Generator.PointerSize);
    if (auto *Load = Obj.get("load")) {
      auto LoadRecipe = buildOverrideType(
          *Load, Ctx, appendJSONPath(Path, "load"), false);
      appendOverrideConstraints(Recipe, std::move(LoadRecipe));
      auto AccessBits = binarysub::get_size(LoadRecipe.Root);
      Recipe.Constraints.push_back(
          {Recipe.Root,
           ptrAccessCapability(LoadRecipe.Root, AccessBits, /*Store=*/false)});
    }
    if (auto *Store = Obj.get("store")) {
      auto StoreRecipe = buildOverrideType(
          *Store, Ctx, appendJSONPath(Path, "store"), false);
      appendOverrideConstraints(Recipe, std::move(StoreRecipe));
      auto AccessBits = binarysub::get_size(StoreRecipe.Root);
      Recipe.Constraints.push_back(
          {Recipe.Root,
           ptrAccessCapability(StoreRecipe.Root, AccessBits, /*Store=*/true)});
    }
    if (Obj.get("load") == nullptr && Obj.get("store") == nullptr) {
      failSignatureOverride(Path, "ptr requires at least one of load/store");
    }
    return Recipe;
  }

  if (*Kind == "record") {
    const auto *FieldsValue = Obj.get("fields");
    if (FieldsValue == nullptr) {
      failSignatureOverride(Path, "missing array field 'fields'");
    }
    const auto &FieldsArray =
        requireArray(*FieldsValue, appendJSONPath(Path, "fields"));
    std::vector<std::pair<std::string, SimpleType>> Fields;
    Fields.reserve(FieldsArray.size());
    for (size_t Index = 0; Index < FieldsArray.size(); ++Index) {
      auto EntryPath = appendJSONIndexPath(appendJSONPath(Path, "fields"), Index);
      const auto &FieldObj = requireObject(FieldsArray[Index], EntryPath);
      auto Offset = requireString(FieldObj, "offset", EntryPath);
      auto *TypeValue = FieldObj.get("type");
      if (TypeValue == nullptr) {
        failSignatureOverride(EntryPath, "missing field 'type'");
      }
      auto FieldRecipe = buildOverrideType(
          *TypeValue, Ctx, appendJSONPath(EntryPath, "type"), false);
      appendOverrideConstraints(Recipe, std::move(FieldRecipe));
      Fields.push_back({Offset.str(), FieldRecipe.Root});
    }
    Recipe.Root = binarysub::make_record(std::move(Fields));
    return Recipe;
  }

  failSignatureOverride(Path, "unsupported override type kind");
}

void MLsubRecovery::applyOverrideRecipe(ConstraintsGenerator &G,
                                        const OverrideTypeRecipe &Recipe) {
  for (const auto &[LHS, RHS] : Recipe.Constraints) {
    G.addSubtype(LHS, RHS);
  }
}

notdec::mlsub::MLsubRecovery::OverrideTypeRecipe buildSummaryConstraintOperand(
    notdec::mlsub::MLsubRecovery &Recovery, ConstraintsGenerator &G,
    notdec::mlsub::MLsubRecovery::OverrideBuildContext &Ctx,
    llvm::Function &Func, const llvm::json::Value &Value,
    llvm::StringRef Path) {
  if (isSummaryConstraintTargetOperand(Value)) {
    auto Target =
        resolveSummaryConstraintTarget(*Value.getAsObject(), Func, Path);
    auto Node = G.getNodeOrNull(Target.Value);
    if (Node == nullptr) {
      failSignatureOverride(
          Path, ("target '" + Target.Key + "' has no corresponding node").c_str());
    }
    notdec::mlsub::MLsubRecovery::OverrideTypeRecipe Recipe;
    Recipe.Root = Node;
    return Recipe;
  }

  return Recovery.buildOverrideType(Value, Ctx, Path, false);
}

void MLsubRecovery::applySummaryOverride(ConstraintsGenerator &G,
                                         llvm::Function &Func,
                                         const llvm::json::Value &Spec) {
  const auto &Obj = requireObject(Spec, Func.getName());
  std::string FuncPath = Func.getName().str();
  OverrideBuildContext Ctx{.Generator = G, .Func = Func};
  OverrideTypeRecipe Aggregate;
  std::vector<SimpleType> Args;
  OverrideTypeRecipe RetRecipe;
  bool HasFunctionType = hasFunctionTypeOverride(Obj, FuncPath, false);
  if (HasFunctionType) {
    const auto &ArgsValue =
        requireArray(*Obj.get("args"), appendJSONPath(FuncPath, "args"));
    Args.reserve(ArgsValue.size());
    for (size_t Index = 0; Index < ArgsValue.size(); ++Index) {
      auto ArgPath = appendJSONIndexPath(appendJSONPath(FuncPath, "args"),
                                         Index);
      auto ArgRecipe = buildOverrideType(ArgsValue[Index], Ctx, ArgPath, false);
      appendOverrideConstraints(Aggregate, std::move(ArgRecipe));
      Args.push_back(ArgRecipe.Root);
    }

    auto *RetValue = Obj.get("ret");
    assert(RetValue != nullptr);
    RetRecipe = buildOverrideType(*RetValue, Ctx,
                                  appendJSONPath(FuncPath, "ret"), true);
    appendOverrideConstraints(Aggregate, std::move(RetRecipe));
  }

  if (auto *ConstraintsValue = Obj.get("constraints")) {
    const auto &Constraints = requireArray(
        *ConstraintsValue, appendJSONPath(FuncPath, "constraints"));
    for (size_t Index = 0; Index < Constraints.size(); ++Index) {
      auto ConstraintPath = appendJSONIndexPath(
          appendJSONPath(FuncPath, "constraints"), Index);
      const auto &ConstraintObj = requireObject(Constraints[Index],
                                                ConstraintPath);
      auto Kind = requireString(ConstraintObj, "kind", ConstraintPath);
      if (Kind != "subtype") {
        failSignatureOverride(ConstraintPath,
                              "only subtype constraints are supported");
      }
      auto *LHSValue = ConstraintObj.get("lhs");
      auto *RHSValue = ConstraintObj.get("rhs");
      if (LHSValue == nullptr || RHSValue == nullptr) {
        failSignatureOverride(ConstraintPath,
                              "constraint requires lhs and rhs");
      }
      auto LHSRecipe = buildSummaryConstraintOperand(
          *this, G, Ctx, Func, *LHSValue, appendJSONPath(ConstraintPath, "lhs"));
      auto RHSRecipe = buildSummaryConstraintOperand(
          *this, G, Ctx, Func, *RHSValue, appendJSONPath(ConstraintPath, "rhs"));
      appendOverrideConstraints(Aggregate, std::move(LHSRecipe));
      appendOverrideConstraints(Aggregate, std::move(RHSRecipe));
      Aggregate.Constraints.push_back({LHSRecipe.Root, RHSRecipe.Root});
    }
  }

  applyOverrideRecipe(G, Aggregate);

  if (HasFunctionType) {
    auto FuncNode = G.getNodeOrNull(&Func);
    assert(FuncNode != nullptr);
    G.addSubtype(binarysub::make_function(Args, RetRecipe.Root), FuncNode);
  }
  applyPNDiffOverrides(G, Func, Obj, FuncPath,
                       &WrotePNDiffOverrideWarningHeader);
}

void MLsubRecovery::applyUpperBoundSignatureOverride(
    ConstraintsGenerator &G, llvm::Function &Func,
    const llvm::json::Value &Spec) {
  const auto &Obj = requireObject(Spec, Func.getName());
  std::string FuncPath = Func.getName().str();
  OverrideBuildContext Ctx{.Generator = G, .Func = Func};

  const auto &ArgsValue =
      requireArray(*Obj.get("args"), appendJSONPath(FuncPath, "args"));
  std::vector<SimpleType> Args;
  Args.reserve(ArgsValue.size());
  OverrideTypeRecipe Aggregate;
  for (size_t Index = 0; Index < ArgsValue.size(); ++Index) {
    auto ArgPath = appendJSONIndexPath(appendJSONPath(FuncPath, "args"),
                                       Index);
    auto ArgRecipe = buildOverrideType(ArgsValue[Index], Ctx, ArgPath, false);
    appendOverrideConstraints(Aggregate, std::move(ArgRecipe));
    Args.push_back(ArgRecipe.Root);
  }

  auto *RetValue = Obj.get("ret");
  assert(RetValue != nullptr);
  auto RetRecipe =
      buildOverrideType(*RetValue, Ctx, appendJSONPath(FuncPath, "ret"), true);
  appendOverrideConstraints(Aggregate, std::move(RetRecipe));

  if (auto *ConstraintsValue = Obj.get("constraints")) {
    const auto &Constraints = requireArray(
        *ConstraintsValue, appendJSONPath(FuncPath, "constraints"));
    for (size_t Index = 0; Index < Constraints.size(); ++Index) {
      auto ConstraintPath = appendJSONIndexPath(
          appendJSONPath(FuncPath, "constraints"), Index);
      const auto &ConstraintObj = requireObject(Constraints[Index],
                                                ConstraintPath);
      auto Kind = requireString(ConstraintObj, "kind", ConstraintPath);
      if (Kind != "subtype") {
        failSignatureOverride(ConstraintPath,
                              "only subtype constraints are supported");
      }
      auto *LHSValue = ConstraintObj.get("lhs");
      auto *RHSValue = ConstraintObj.get("rhs");
      if (LHSValue == nullptr || RHSValue == nullptr) {
        failSignatureOverride(ConstraintPath,
                              "constraint requires lhs and rhs");
      }
      auto LHSRecipe = buildOverrideType(
          *LHSValue, Ctx, appendJSONPath(ConstraintPath, "lhs"), false);
      auto RHSRecipe = buildOverrideType(
          *RHSValue, Ctx, appendJSONPath(ConstraintPath, "rhs"), false);
      appendOverrideConstraints(Aggregate, std::move(LHSRecipe));
      appendOverrideConstraints(Aggregate, std::move(RHSRecipe));
      Aggregate.Constraints.push_back({LHSRecipe.Root, RHSRecipe.Root});
    }
  }

  applyOverrideRecipe(G, Aggregate);

  auto FuncNode = G.getNodeOrNull(&Func);
  assert(FuncNode != nullptr);
  G.addSubtype(FuncNode, binarysub::make_function(Args, RetRecipe.Root));
  applyPNDiffOverrides(G, Func, Obj, FuncPath,
                       &WrotePNDiffOverrideWarningHeader);
}

void MLsubRecovery::applyExtraConstraints(ConstraintsGenerator &G,
                                          llvm::Function &Func,
                                          const llvm::json::Value &Spec) {
  const auto *Obj = Spec.getAsObject();
  if (Obj == nullptr) {
    failExtraConstraints(Func.getName(), "expected object");
  }
  applyExtraConstraintSubtypeActions(*this, G, Func, *Obj, Func.getName());
  applyExtraConstraintPNDiffs(G, Func, *Obj, Func.getName(),
                              &WrotePNDiffOverrideWarningHeader);
}


namespace {

// Structural, variable-id-independent shape of a call-site type.  Two callers
// that pass the same pointee layout produce the same string even though their
// type variables have different ids/levels; this is what the polymorphic
// candidate report counts.  Depth and bound-count caps keep pathological
// graphs from producing unbounded strings.
struct PolyShape {
  std::uint64_t Hash = 1469598103934665603ULL; // FNV-1a offset basis
  bool HasRecord = false;
};

inline void polyMix(PolyShape &Shape, std::uint64_t Value) {
  Shape.Hash ^= Value;
  Shape.Hash *= 1099511628211ULL; // FNV-1a prime
}

inline void polyMixString(PolyShape &Shape, llvm::StringRef Text) {
  for (char C : Text) {
    polyMix(Shape, static_cast<unsigned char>(C));
  }
  polyMix(Shape, 0xFF);
}

// Low-cost structural fingerprint of a call-site type.  Variables hash by size
// and by the fingerprints of up to six bounds (sorted, so bound order does not
// matter); records hash by field count and up to eight field fingerprints.
// The depth is capped at 2: enough to distinguish pointee layouts, cheap
// enough to run on every deferred call.  HasRecord tells the report whether
// the shape contains a record or function, which filters primitive-width
// noise from the candidate list.
PolyShape polyTypeShape(const SimpleType &Ty, unsigned Depth,
                        std::set<const binarysub::TypeNode *> &Seen) {
  PolyShape Shape;
  if (!Ty) {
    polyMix(Shape, 0xFFFFFFFFFFFFFFFFULL);
    return Shape;
  }
  if (Depth > 2) {
    polyMix(Shape, 0xFFFFFFFFFFFFFFFEULL);
    return Shape;
  }
  auto Resolved = binarysub::resolve_variable(Ty);
  if (Resolved.get() != Ty.get()) {
    return polyTypeShape(Resolved, Depth, Seen);
  }
  if (auto *P = Ty->getAsTPrimitive()) {
    polyMixString(Shape, P->name);
    polyMix(Shape, P->size);
    return Shape;
  }
  if (auto *V = Ty->getAsVariableState()) {
    if (!Seen.insert(Ty.get()).second) {
      polyMix(Shape, 0xFFFFFFFFFFFFFFFDULL);
      Shape.HasRecord = true;
      return Shape;
    }
    polyMix(Shape, V->size);
    std::vector<PolyShape> Bounds;
    Bounds.reserve(V->lowerBounds.size() + V->upperBounds.size());
    for (const auto &B : V->lowerBounds) {
      Bounds.push_back(polyTypeShape(B, Depth + 1, Seen));
    }
    for (const auto &B : V->upperBounds) {
      Bounds.push_back(polyTypeShape(B, Depth + 1, Seen));
    }
    std::sort(Bounds.begin(), Bounds.end(),
              [](const PolyShape &A, const PolyShape &B) {
                return A.Hash < B.Hash;
              });
    Bounds.erase(std::unique(Bounds.begin(), Bounds.end(),
                             [](const PolyShape &A, const PolyShape &B) {
                               return A.Hash == B.Hash;
                             }),
                 Bounds.end());
    if (Bounds.size() > 6) {
      Bounds.resize(6);
    }
    for (const PolyShape &B : Bounds) {
      polyMix(Shape, B.Hash);
      polyMix(Shape, 0xABCDEFULL);
      Shape.HasRecord |= B.HasRecord;
    }
    Seen.erase(Ty.get());
    return Shape;
  }
  if (auto *F = Ty->getAsTFunction()) {
    Shape.HasRecord = true;
    polyMix(Shape, F->args.size());
    for (std::size_t I = 0; I < F->args.size() && I < 8; ++I) {
      polyMix(Shape, polyTypeShape(F->args[I], Depth + 1, Seen).Hash);
    }
    polyMix(Shape, polyTypeShape(F->result, Depth + 1, Seen).Hash);
    return Shape;
  }
  if (auto *M = Ty->getAsTMemObject()) {
    Shape.HasRecord = true;
    polyMix(Shape, M->fields.size());
    std::vector<std::uint64_t> Fields;
    Fields.reserve(M->fields.size());
    for (const auto &[Name, FieldTy] : M->fields) {
      PolyShape FieldShape = polyTypeShape(FieldTy, Depth + 1, Seen);
      polyMixString(Shape, Name);
      Fields.push_back(FieldShape.Hash);
    }
    std::sort(Fields.begin(), Fields.end());
    if (Fields.size() > 8) {
      Fields.resize(8);
    }
    for (std::uint64_t Hash : Fields) {
      polyMix(Shape, Hash);
    }
    if (M->directLoad) {
      polyMix(Shape, M->directLoad->Size);
    }
    if (M->directStore) {
      polyMix(Shape, M->directStore->Size);
    }
    return Shape;
  }
  polyMix(Shape, 0xFFFFFFFFFFFFFFFCULL);
  return Shape;
}

} // namespace

void MLsubRecovery::recordPolyCallEvidence(llvm::Function &Target,
                                           const SimpleType &ActualFunc) {
  auto Resolved = binarysub::resolve_variable(ActualFunc);
  auto *Fn = Resolved ? Resolved->getAsTFunction() : nullptr;
  if (Fn == nullptr) {
    return;
  }
  auto Record = [&](int Position, const SimpleType &Arg) {
    if (!Arg) {
      return;
    }
    std::set<const binarysub::TypeNode *> Seen;
    PolyShape Shape = polyTypeShape(Arg, 0, Seen);
    std::string Key = (Shape.HasRecord ? "r" : "v");
    Key += std::to_string(Shape.Hash);
    auto &Entry = PolyCallEvidenceByPosition[{&Target, Position}];
    ++Entry.Calls;
    if (Entry.Shapes.size() < 128) {
      Entry.Shapes.insert(std::move(Key));
    }
  };
  for (unsigned I = 0; I < Fn->args.size(); ++I) {
    Record(static_cast<int>(I), Fn->args[I]);
  }
  Record(-1, Fn->result);
}

void MLsubRecovery::writePolyCallEvidenceReport() const {
  std::optional<std::string> Path;
  if (const char *Explicit = std::getenv("NOTDEC_POLY_CANDIDATE_REPORT");
      Explicit != nullptr && *Explicit != '\0') {
    Path = Explicit;
  } else {
    Path = binarysub::log_file_path("poly-candidates.tsv");
  }
  if (!Path) {
    return;
  }
  std::error_code EC;
  llvm::raw_fd_ostream Out(*Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error: cannot write polymorphic candidate report to "
                 << *Path << ": " << EC.message() << "\n";
    return;
  }
  struct Row {
    std::string Name;
    bool Defined = false;
    int Position = 0;
    std::size_t Calls = 0;
    std::size_t Distinct = 0;
    std::string Shapes;
  };
  std::vector<Row> Rows;
  Rows.reserve(PolyCallEvidenceByPosition.size());
  for (const auto &[Key, Entry] : PolyCallEvidenceByPosition) {
    const auto *Fn = Key.first;
    if (Fn == nullptr || !Fn->hasName()) {
      continue;
    }
    std::string Shapes;
    for (const auto &Shape : Entry.Shapes) {
      if (!Shapes.empty()) {
        Shapes += "|";
      }
      Shapes += Shape;
    }
    Rows.push_back(Row{.Name = Fn->getName().str(),
                       .Defined = !Fn->isDeclaration(),
                       .Position = Key.second,
                       .Calls = Entry.Calls,
                       .Distinct = Entry.Shapes.size(),
                       .Shapes = std::move(Shapes)});
  }
  llvm::sort(Rows, [](const Row &A, const Row &B) {
    return std::tie(A.Name, A.Position) < std::tie(B.Name, B.Position);
  });
  Out << "# function\tdefined\tposition\tcalls\tdistinct\tshapes\n";
  for (const Row &R : Rows) {
    Out << R.Name << "\t" << (R.Defined ? 1 : 0) << "\t";
    if (R.Position < 0) {
      Out << "ret";
    } else {
      Out << "arg" << R.Position;
    }
    Out << "\t" << R.Calls << "\t" << R.Distinct << "\t" << R.Shapes << "\n";
  }
  llvm::errs() << "Info: polymorphic candidate report written to " << *Path
               << " (" << Rows.size() << " positions)\n";
}

void MLsubRecovery::loadMergeList() {
  MergeList List;
  std::string Error;
  if (!readMergeList(MergeListPath, List, Error)) {
    llvm::errs() << "Error: " << Error << "\n";
    std::abort();
  }

  std::vector<ValueSelector> Selectors;
  for (const MergeListGroup &Group : List.groups) {
    if (Group.unit.empty()) {
      llvm::errs() << "Error: merge-list group '" << Group.id
                   << "' has no unit; regenerate it with --emit-merge-list\n";
      std::abort();
    }
    Selectors.insert(Selectors.end(), Group.members.begin(),
                     Group.members.end());
  }

  std::vector<ExtValuePtr> Resolved;
  if (!tryResolveValueSelectors(Mod, Selectors, Resolved, Error)) {
    llvm::errs() << "Error: " << Error << "\n";
    std::abort();
  }

  std::set<std::string> KnownUnits;
  for (const SCCData &Data : AG.AllSCCs) {
    KnownUnits.insert(Data.UnitKey);
  }

  MergeGroupsByUnit.clear();
  std::size_t Offset = 0;
  for (const MergeListGroup &Group : List.groups) {
    ResolvedMergeGroup ResolvedGroup;
    ResolvedGroup.Real.reserve(Group.members.size());
    for (std::size_t I = 0; I < Group.members.size(); ++I) {
      ResolvedGroup.Real.push_back(Resolved[Offset + I]);
    }
    Offset += Group.members.size();
    ResolvedGroup.Pseudo = Group.pseudoMembers;
    if (KnownUnits.count(Group.unit) == 0) {
      llvm::errs() << "Error: merge-list group '" << Group.id
                   << "' names unknown unit '" << Group.unit << "'\n";
      std::abort();
    }
    MergeGroupsByUnit[Group.unit].push_back(std::move(ResolvedGroup));
  }

  llvm::errs() << "Info: loaded merge list " << MergeListPath << " ("
               << List.groups.size() << " group(s), "
               << MergeGroupsByUnit.size() << " unit(s))\n";
}

void MLsubRecovery::bindSummaryPseudoValues(
    const SimpleType &Source, const SimpleType &Target,
    const std::string &Context, ConstraintsGenerator &Generator) {
  if (!Source || !Target || Source.get() == Target.get()) {
    return;
  }
  std::set<std::pair<const binarysub::TypeNode *,
                     const binarysub::TypeNode *>>
      Seen;
  std::function<void(const SimpleType &, const SimpleType &,
                     const std::string &)>
      Visit = [&](const SimpleType &S, const SimpleType &T,
                  const std::string &Path) {
        if (!S || !T || S.get() == T.get()) {
          return;
        }
        if (!Seen.insert({S.get(), T.get()}).second) {
          return;
        }
        if (auto *SVar = S->getAsVariableState()) {
          auto *TVar = T->getAsVariableState();
          if (TVar == nullptr) {
            return;
          }
          Generator.registerPseudoValue(
              T, PseudoValue{PseudoValueKind::SummaryCopy,
                             Context + "/" + Path});
          const std::size_t LowerCount =
              std::min(SVar->lowerBounds.size(), TVar->lowerBounds.size());
          for (std::size_t I = 0; I < LowerCount; ++I) {
            Visit(SVar->lowerBounds[I], TVar->lowerBounds[I],
                  Path + "/L" + std::to_string(I));
          }
          const std::size_t UpperCount =
              std::min(SVar->upperBounds.size(), TVar->upperBounds.size());
          for (std::size_t I = 0; I < UpperCount; ++I) {
            Visit(SVar->upperBounds[I], TVar->upperBounds[I],
                  Path + "/U" + std::to_string(I));
          }
          return;
        }
        if (auto *SFunc = S->getAsTFunction()) {
          auto *TFunc = T->getAsTFunction();
          if (TFunc == nullptr) {
            return;
          }
          const std::size_t ArgCount =
              std::min(SFunc->args.size(), TFunc->args.size());
          for (std::size_t I = 0; I < ArgCount; ++I) {
            Visit(SFunc->args[I], TFunc->args[I],
                  Path + "/arg" + std::to_string(I));
          }
          Visit(SFunc->result, TFunc->result, Path + "/ret");
          return;
        }
        if (auto *SObj = S->getAsTMemObject()) {
          auto *TObj = T->getAsTMemObject();
          if (TObj == nullptr) {
            return;
          }
          std::map<std::string, SimpleType> TargetFields;
          for (const auto &[Name, Field] : TObj->fields) {
            TargetFields.emplace(Name, Field);
          }
          for (const auto &[Name, Field] : SObj->fields) {
            auto It = TargetFields.find(Name);
            if (It != TargetFields.end()) {
              Visit(Field, It->second, Path + "/f:" + Name);
            }
          }
          if (SObj->directLoad && TObj->directLoad) {
            Visit(SObj->directLoad->to, TObj->directLoad->to,
                  Path + "/load");
          }
          if (SObj->directStore && TObj->directStore) {
            Visit(SObj->directStore->to, TObj->directStore->to,
                  Path + "/store");
          }
        }
      };
  Visit(Source, Target, "root");
}

void MLsubRecovery::bottomUpPhase() {
  const bool ConstraintDiag = diagEnabled("timing");
  std::optional<BottomUpTiming> TotalTiming;
  static constexpr const char *StageNames[] = {
      "function_nodes",
      "visitor_constraints",
      "scc_deferred_calls",
      "pndiff_solve",
      "call_interface_merge",
      "struct_slot_merge",
      "field_followup_merge",
      "overrides",
      "summary_instantiation",
      "post_summary_deferred_calls",
      "post_summary_call_interface_merge",
      "post_summary_field_followup_merge",
  };
  static_assert(std::size(StageNames) ==
                static_cast<std::size_t>(BottomUpStage::Count));
  static constexpr const char *SubstageNames[] = {
      "deferred_call_subtype",
      "deferred_call_candidate_collect",
      "call_interface_plan",
      "call_interface_precheck",
      "call_interface_transaction",
      "struct_slot_candidate_collect",
      "struct_slot_candidate_apply",
      "field_followup_candidate_collect",
      "field_followup_candidate_apply",
  };
  static_assert(std::size(SubstageNames) ==
                static_cast<std::size_t>(BottomUpSubstage::Count));
  // 与 ConstraintsGenerator::run() 一致：SCC 内函数按名字排序遍历，避免
  // std::set<llvm::Function*> 指针顺序随 ASLR 变化影响 run-to-run 结果。
  auto SortedFunctions = [](const std::set<llvm::Function *> &Funcs) {
    std::vector<llvm::Function *> Out(Funcs.begin(), Funcs.end());
    llvm::sort(Out, [](llvm::Function *A, llvm::Function *B) {
      return A->getName() < B->getName();
    });
    return Out;
  };
  // unhandledCalls 是 std::map<llvm::CallBase*, ...>，指针序随 ASLR 变化。
  // 按模块声明序给调用点编号，保证跨 run 的实例化顺序一致（变量 id 和最终
  // 类型文本依赖这个顺序）。
  std::unordered_map<const llvm::CallBase *, std::size_t> CallOrder;
  {
    std::size_t Next = 0;
    for (const llvm::Function &F : Mod) {
      for (const llvm::BasicBlock &BB : F) {
        for (const llvm::Instruction &I : BB) {
          if (auto *CB = llvm::dyn_cast<llvm::CallBase>(&I)) {
            CallOrder.emplace(CB, Next++);
          }
        }
      }
    }
  }
  // Dominator mode shares unmarked callees, so a caller may constrain an
  // ancestor-region monotype whose own pass runs later.  Pre-create every
  // generator's function nodes.  The historical mode keeps the original
  // on-demand construction to reproduce the old variable numbering.
  const bool DominatorLevels =
      binarysub::env_flag("NOTDEC_POLY_DOMINATOR_LEVELS");
  // Shape evidence is only built when a report is requested; production runs
  // must not pay for it.
  const bool WantPolyCallEvidence = [] {
    if (const char *Path = std::getenv("NOTDEC_POLY_CANDIDATE_REPORT");
        Path != nullptr && *Path != '\0') {
      return true;
    }
    return binarysub::log_file_path("poly-candidates.tsv").has_value();
  }();

  // Construct every region and create its function/argument/return nodes
  // before solving anything.  A caller in a deeper region adds its call-site
  // constraints to an unmarked callee in an ancestor region, and that callee
  // is solved later, so its nodes must already exist when the caller runs.
  auto MakeGenerator = [&](std::size_t Index) -> ConstraintsGenerator & {
    auto &Data = AG.AllSCCs.at(Index);
    if (Data.Generator) {
      return *Data.Generator;
    }
    std::set<llvm::Function *> OpaqueBodies;
    for (auto *Func : SortedFunctions(Data.SCCSet)) {
      if (!isOpaqueBody(*Func)) {
        continue;
      }
      OpaqueBodies.insert(Func);
      llvm::errs() << "Info: opaque body skipped for " << Func->getName()
                   << " (level " << Data.level << ")\n";
    }
    Data.Generator = std::make_shared<ConstraintsGenerator>(
        Data.SCCName, PointerSize, Data.SCCSet, MemoryType, StorageType,
        &StorageFields, Data.level, BinarysubTraceFile.get(), MergeEval,
        EnableStructPtrLoadStoreMerge, std::move(OpaqueBodies));
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    Data.Generator->BoundOrigins = RecoveryBoundOrigins;
#endif
    if (!EmitMergeListPath.empty()) {
      Data.Generator->enableMergeJournal();
    }
    if (UseMergeList) {
      Data.Generator->setListMode(true);
      Data.Generator->setLateMergeList(LateMergeList);
      auto Found = MergeGroupsByUnit.find(Data.UnitKey);
      if (Found != MergeGroupsByUnit.end()) {
        Data.Generator->setMergeGroups(Found->second);
      }
    }
    if (WantPolyCallEvidence) {
      Data.Generator->OnCallActuals =
          [this](llvm::Function &Target, const SimpleType &ActualFunc) {
            recordPolyCallEvidence(Target, ActualFunc);
          };
    }
    auto &G = *Data.Generator;
    // insert ContraVariantValues
    if (Data.level != 0) {
      // find SCC interface functions.
      for (auto N : Data.Nodes) {
        if (AG.Callee2Callers.count(N) == 0) {
          continue;
        }
        for (auto Caller : AG.Callee2Callers[N]) {
          if (auto F = Caller->getFunction()) {
            for (auto &Arg : F->args()) {
              G.ContraVariantValues.insert(&Arg);
            }
          }
        }
      }
    }
    return G;
  };
  if (DominatorLevels) {
    for (std::size_t Index : AG.SolveOrder) {
      MakeGenerator(Index).createFunctionNodes();
    }
  }

  // Solve in dependency order (AG.SolveOrder): scheme regions first, then
  // their callers, and monotype regions after every caller has contributed.
  std::size_t SolvedGroups = 0;
  for (std::size_t Ind : AG.SolveOrder) {
    auto &Data = AG.AllSCCs.at(Ind);
    MakeGenerator(Ind);
    auto &G = Data.Generator;
    auto CurrentTiming = G->run();
    ++SolvedGroups;
    ActiveBottomUpTimingContext = &CurrentTiming;
    ActiveBottomUpPostSummaryContext = false;

    // 函数内部约束生成完、跨函数调用边未连接：按函数统计约束图规模，
    // 用于评估哪些函数把图撑大。NOTDEC_DIAG=stats 开启。
    if (diagEnabled("stats")) {
      G->emitFunctionConstraintStats();
    }

    auto Measure = [&](BottomUpStage Stage, auto &&Action) {
      G->CurrentConstraintStats = {};
      auto Start = startBottomUpPhase(ConstraintDiag);
      Action();
      CurrentTiming.at(Stage) = finishBottomUpPhase(
          Start, G->CurrentConstraintStats, ConstraintDiag);
    };
    Measure(BottomUpStage::Overrides, [&] {
      for (auto *Func : SortedFunctions(Data.SCCSet)) {
        if (auto *ExtraSpec = getExtraConstraintsSpec(*Func)) {
          llvm::errs() << "Applying MLsub extra constraints to "
                       << Func->getName() << "\n";
          applyExtraConstraints(*G, *Func, *ExtraSpec);
        }
        if (auto *SummarySpec = getSummaryOverrideSpec(*Func)) {
          llvm::errs() << "Applying MLsub summary override to "
                       << Func->getName() << "\n";
          applySummaryOverride(*G, *Func, *SummarySpec);
        }
        auto *Spec = getSignatureOverrideSpec(*Func);
        if (Spec == nullptr) {
          continue;
        }
        assert(!Func->isDeclaration() &&
               "signature overrides are validated to require definitions");
        llvm::errs() << "Applying MLsub signature override to "
                     << Func->getName() << "\n";
        applyUpperBoundSignatureOverride(*G, *Func, *Spec);
      }
    });

    // Create poly schemes and instantiate every unhandled call first.  The
    // deferred flush below preserves the old subtype relations while ensuring
    // none of the call-slot merge candidates are recorded early.
    std::vector<std::pair<llvm::CallBase *, SimpleType>> SortedCalls(
        Data.Generator->unhandledCalls.begin(),
        Data.Generator->unhandledCalls.end());
    llvm::sort(SortedCalls, [&](const auto &A, const auto &B) {
      auto ItA = CallOrder.find(A.first);
      auto ItB = CallOrder.find(B.first);
      return ItA->second < ItB->second;
    });
    // The level-0 group (monomorphic module scope) owns shared nodes: every
    // level-0 SCC is merged into it, and its genTypes solves them last.
    ConstraintsGenerator *LevelZeroGen = nullptr;
    for (auto &Group : AG.AllSCCs) {
      if (Group.level == 0 && Group.Generator != nullptr) {
        LevelZeroGen = Group.Generator.get();
        break;
      }
    }
    Measure(BottomUpStage::SummaryInstantiation, [&] {
      for (auto &Ent : SortedCalls) {
        auto F = Ent.first->getCalledFunction();
        auto TargetNode = AG.CG->getOrInsertFunction(F);
        auto TargetIt = AG.Func2SCCIndex.find(TargetNode);
        if (TargetIt == AG.Func2SCCIndex.end()) {
          llvm::errs() << "Warning: skip unhandled call without MLsub SCC: "
                       << F->getName() << "\n";
          continue;
        }
        auto Ind2 = TargetIt->second;
        if (Ind2 >= AG.AllSCCs.size()) {
          llvm::errs() << "Warning: skip call with out-of-range MLsub SCC index: "
                       << F->getName() << " (index " << Ind2 << " of "
                       << AG.AllSCCs.size() << ")\n";
          continue;
        }
        auto &TData = AG.AllSCCs[Ind2];
        assert(TData.Generator != nullptr);
        auto TargetG = TData.Generator;
        auto TargetFTy = TargetG->getNodeOrNull(F);
        auto TargetLevel = binarysub::level_of(TargetFTy);
        assert(TargetLevel >= 0);
        assert(TData.level == static_cast<unsigned int>(TargetLevel));
        // Dominator rule (PolyLevels.md §6): only a marked region entry is a
        // scheme and gets a fresh copy per call site.  An unmarked callee is a
        // monotype shared with every caller at its home region, so the call
        // edge must target the callee's own nodes; copying it here would give
        // each call site a private type, which is the max-rule bug (a global
        // callee was raised to its deepest caller's level and then copied).
        // The historical mode instantiates every cross-generator callee.
        const bool InstantiateCallee =
            !DominatorLevels || TData.IsRegionEntry;
        if (!DominatorLevels) {
          assert(TData.level >= Data.level);
        } else if (!TData.IsRegionEntry) {
          // A monotype lives in the caller's region or in an ancestor region,
          // never in a nested one (a nested function is reachable only through
          // its marked entry, which would then dominate it).  A scheme has no
          // level relation to the caller: a deep region may call a global
          // scheme, and the instantiation below freshens it at the caller's
          // level.
          assert(TData.level <= Data.level);
        }
        // Simple-sub creates all variables in a let RHS at lvl + 1 and stores
        // lvl as the polymorphic cutoff.  The target SCC has already been
        // constructed at that RHS level (TData.level), so its summary must
        // generalize variables starting at TData.level, inclusively. Passing
        // TData.level to instantiate_type_graph is the direct equivalent of
        // paper-level PolymorphicType(TData.level - 1, TargetFTy), without an
        // unsigned underflow or a misleading cutoff conversion.
        static const bool InstantiationDiag =
            binarysub::env_flag("NOTDEC_DEFERRED_DIAG");
        SimpleType InsFunc = TargetFTy;
        if (InstantiateCallee) {
          if (InstantiationDiag) {
            std::string Label = "instantiate-before:" + F->getName().str();
            binarysub::emit_type_graph_summary(Label.c_str());
          }
          InsFunc = binarysub::instantiate_type_graph(
              TargetFTy, TargetLevel, static_cast<int>(Data.level));
          if (NeedPseudoKeys) {
            const std::string Context =
                "summary:" +
                toStableString(getExtValuePtr(Ent.first, nullptr, -1)) + "->" +
                F->getName().str();
            bindSummaryPseudoValues(TargetFTy, InsFunc, Context,
                                    *Data.Generator);
          }
        }
        // Partial parameter polymorphism.  The function is still instantiated
        // as a whole and the call constraint stays untouched; for the positions
        // the function declared monomorphic we additionally tie the per-call
        // site copy to ONE shared, level-fixed copy of the callee's formal.
        // Every call site then feeds the same node there, so a shared object
        // (the obstack / hash header) keeps one type across call sites while
        // the element positions stay per-call-site polymorphic.
        //
        // Direction follows the Simple-sub application rule
        // constrain(f, Function(arg, res)): the argument is a subtype of the
        // formal parameter, and the callee's result is a subtype of the call's
        // result, so argument positions link copy <: shared and the return
        // links shared <: copy.
        if (InstantiateCallee) {
          if (auto Positions = resolvePolymorphicPositionSpec(*F);
              !Positions.empty()) {
            const binarysub::TFunction *InsFn =
                findStructuralFunctionType(InsFunc);
            const binarysub::TFunction *OrigFn =
                findStructuralFunctionType(TargetFTy);
            const binarysub::TFunction *ActualFn =
                findStructuralFunctionType(Ent.second);
            const bool Diag = binarysub::env_flag("NOTDEC_POLY_MONO_DIAG");
            unsigned Linked = 0;
            if (InsFn != nullptr && OrigFn != nullptr) {
              for (unsigned ArgIndex : Positions.MonomorphicArgs) {
                if (ArgIndex >= InsFn->args.size() ||
                    ArgIndex >= OrigFn->args.size()) {
                  continue;
                }
                SimpleType Shared = sharedPositionType(
                    *F, ArgIndex, OrigFn->args[ArgIndex], /*IsReturn=*/false);
                if (Diag) {
                  auto *SV = Shared ? Shared->getAsVariableState() : nullptr;
                  llvm::errs()
                      << "[poly-mono-node] shared=" << Shared.get()
                      << " level=" << (SV ? SV->level : -1)
                      << " lowers=" << (SV ? SV->lowerBounds.size() : 0)
                      << " uppers=" << (SV ? SV->upperBounds.size() : 0)
                      << " data_gen="
                      << static_cast<const void *>(Data.Generator.get())
                      << " level0_gen="
                      << static_cast<const void *>(LevelZeroGen)
                      << " same_gen=" << (Data.Generator.get() == LevelZeroGen)
                      << "\n";
                  if (SV != nullptr) {
                    for (const auto &UB : SV->upperBounds) {
                      llvm::errs()
                          << "    upper bound: "
                          << (UB ? binarysub::debug_string(UB) : "<null>")
                          << "\n";
                    }
                  }
                }
                // "Same function" in the struct-pointer merge policy means the
                // two variables are owned by ONE llvm::Function
                // (shouldMergeSameFunctionStructPtrSubtype ->
                // getVariableOwningFunction -> Var->externalHandle).  The
                // shared node is born from the callee's formal, so leaving its
                // handle to the callee makes that policy refuse to merge it
                // with the caller's other copies of the same C object -- which
                // is the merge that carries the members no other call path of
                // THIS function touches (obstack: chunk_size / alignment_mask /
                // chunkfun are written by _obstack_begin_worker and read by
                // call_chunkfun, but never read by _obstack_free).  Attach the
                // call's actual operand first, so the extruded node counts as a
                // node of the CALLER and the same-function struct-pointer merge
                // can unify it with the caller's other views of the object.
                // NOTE: attaching the caller's handle to the shared node and
                // scanning the caller for same-object operands were tried here.
                // The mechanism turned out to be wrong (the family's members
                // come from the call-slot merges, not from getUnderlyingObject
                // siblings), and with monomorphic annotations on the hash
                // family they made cases balloon to gigabytes of RSS.  Removed.
                // 实参 <= 形参: connect the ACTUAL argument of this call site
                // (and the instantiated copy, as a fallback) to the one shared
                // node, so all call sites feed the same type there.
                if (ActualFn != nullptr && ArgIndex < ActualFn->args.size()) {
                  // Only the call semantics direction (actual <: formal) may be
                  // added here.
                  //
                  // NEVER add the reverse edge "shared <: actual".  It looks
                  // harmless -- the shared node would pick up the call sites'
                  // fields through the actual's upper bounds -- but it drags
                  // every caller's whole type graph into the LEVEL-0 generator,
                  // which is where the blow-up happens: measured on O0/chmod
                  // with only "hash_find_entry args=0" annotated, adding that
                  // edge turns a 4.1 s / 251 MB run into bad_alloc at 41 s
                  // (nodes 1403 -> 292055, lower-bound edges 692 -> 5050473 in
                  // a single step), and removing it makes the same run pass
                  // again.  The fields the shared node needs do arrive without
                  // it: with the edge gone,
                  // "_obstack_free args=0" still yields the full 10-member
                  // obstack record (O0/sort, 8.5 s, identical to the numbers
                  // with it).
                  Data.Generator->addSubtype(ActualFn->args[ArgIndex], Shared);
                }
                Data.Generator->addSubtype(InsFn->args[ArgIndex], Shared);
                // Register the shared node in the LEVEL-0 generator (the
                // monomorphic module scope, where every level-0 SCC is merged):
                // that generator solves it at the very end and is also the one
                // whose report entry the module assembly prefers.
                if (auto *SharedGen = LevelZeroGen) {
                  SharedGen->V2N.insert(
                      getExtValuePtr(
                          const_cast<llvm::Argument *>(F->getArg(ArgIndex)),
                          nullptr),
                      Shared);
                }
                ++Linked;
                if (Diag) {
                  llvm::errs() << "[poly-mono-link] " << F->getName() << " at "
                               << Ent.first->getFunction()->getName()
                               << " arg=" << ArgIndex << "\n";
                }
              }
              if (Positions.MonomorphicReturn && InsFn->result != nullptr &&
                  OrigFn->result != nullptr) {
                SimpleType Shared = sharedPositionType(
                    *F, kMonomorphicReturnPosition, OrigFn->result,
                    /*IsReturn=*/true);
                // 返回值反过来: the callee's (shared) result is a subtype of
                // the call's result.
                Data.Generator->addSubtype(Shared, InsFn->result);
                if (ActualFn != nullptr && ActualFn->result != nullptr) {
                  Data.Generator->addSubtype(Shared, ActualFn->result);
                }
                if (auto *SharedGen = LevelZeroGen) {
                  SharedGen->V2N.insert(
                      ExtValuePtr{
                          ReturnValue{const_cast<llvm::Function *>(F), 0}},
                      Shared);
                }
                ++Linked;
              }
            }
            if (Linked != 0 && Diag) {
              llvm::errs() << "[poly-mono] " << F->getName() << " at "
                           << Ent.first->getFunction()->getName() << " links "
                           << Linked << " position(s) " << Positions.str()
                           << "\n";
            }
          }
        }
        Data.Generator->deferCallConstraint(*Ent.first, *F, InsFunc, Ent.second,
                                            InsFunc);
      }
    });
    ActiveBottomUpPostSummaryContext = true;
    Measure(BottomUpStage::PostSummaryDeferredCalls,
            [&] { Data.Generator->applyDeferredCallConstraints(); });
    Measure(BottomUpStage::PostSummaryCallInterfaceMerge, [&] {
      if (Data.Generator->ListMode) {
        return;
      }
      auto Merged = Data.Generator->applyCallInterfaceMergePolicy();
      if (Merged != 0) {
        llvm::errs()
            << "Info: post-summary transactional call interface merge policy "
               "merged "
            << Merged << " pair(s)\n";
      }
    });
    Measure(BottomUpStage::PostSummaryFieldFollowupMerge, [&] {
      if (Data.Generator->ListMode) {
        return;
      }
      auto Merged =
          Data.Generator->applyStructPtrFieldFollowupMergePolicy();
      if (Merged != 0) {
        llvm::errs()
            << "Info: post-summary struct pointer field follow-up merge policy "
               "merged "
            << Merged << " pair(s)\n";
      }
    });
    Data.Generator->unhandledCalls.clear();
    ActiveBottomUpPostSummaryContext = false;
    ActiveBottomUpTimingContext = nullptr;

    if (ConstraintDiag) {
      for (std::size_t I = 0; I < CurrentTiming.Phases.size(); ++I) {
        llvm::errs() << "[bottom-up-phase] stage=" << StageNames[I]
                     << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpTimingFields(CurrentTiming.Phases[I]);
        llvm::errs() << "\n";
      }
      for (std::size_t I = 0; I < CurrentTiming.Subphases.size(); ++I) {
        llvm::errs() << "[bottom-up-subphase] stage=" << SubstageNames[I]
                     << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpSubphaseTimingFields(CurrentTiming.Subphases[I]);
        llvm::errs() << "\n";
      }
      for (std::size_t I = 0;
           I < CurrentTiming.PostSummarySubphases.size(); ++I) {
        const auto &Subphase = CurrentTiming.PostSummarySubphases[I];
        if (!hasBottomUpSubphaseTiming(Subphase)) {
          continue;
        }
        llvm::errs() << "[bottom-up-post-summary-subphase] stage="
                     << SubstageNames[I] << " scc_index=" << Ind
                     << " bottom_up_done=" << SolvedGroups << "/"
                     << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                     << " scc=" << llvm::StringRef(Data.SCCName).take_front(80);
        printBottomUpSubphaseTimingFields(Subphase);
        llvm::errs() << "\n";
      }
      llvm::errs() << "[bottom-up-scc-complete] scc_index=" << Ind
                   << " bottom_up_done=" << SolvedGroups << "/"
                   << AG.AllSCCs.size() << " functions=" << Data.SCCSet.size()
                   << " values=" << G->V2N.size() << " scc="
                   << llvm::StringRef(Data.SCCName).take_front(80)
                   << " rss_kb=" << currentResidentRssKb() << "\n";
      if (!TotalTiming) {
        TotalTiming = CurrentTiming;
      } else {
        addBottomUpTiming(*TotalTiming, CurrentTiming);
      }
    }
  }
  if (TotalTiming) {
    for (std::size_t I = 0; I < TotalTiming->Phases.size(); ++I) {
      llvm::errs() << "[bottom-up-summary] stage=" << StageNames[I]
                   << " sccs=" << AG.AllSCCs.size();
      printBottomUpTimingFields(TotalTiming->Phases[I]);
      llvm::errs() << "\n";
    }
    for (std::size_t I = 0; I < TotalTiming->Subphases.size(); ++I) {
      llvm::errs() << "[bottom-up-subphase-summary] stage="
                   << SubstageNames[I] << " sccs=" << AG.AllSCCs.size();
      printBottomUpSubphaseTimingFields(TotalTiming->Subphases[I]);
      llvm::errs() << "\n";
    }
    for (std::size_t I = 0;
         I < TotalTiming->PostSummarySubphases.size(); ++I) {
      const auto &Subphase = TotalTiming->PostSummarySubphases[I];
      if (!hasBottomUpSubphaseTiming(Subphase)) {
        continue;
      }
      llvm::errs() << "[bottom-up-post-summary-subphase-summary] stage="
                   << SubstageNames[I] << " sccs=" << AG.AllSCCs.size();
      printBottomUpSubphaseTimingFields(Subphase);
      llvm::errs() << "\n";
    }
  }
  if (UseMergeList) {
    for (auto &Data : AG.AllSCCs) {
      if (Data.Generator && Data.Generator->ListMode) {
        // Pseudo groups cannot exist before summary instantiation.  In early
        // mode only defer those; a late-mode run deliberately defers every
        // group for the A/B comparison.
        Data.Generator->applyLateMergeGroups(/*OnlySynthetic=*/!LateMergeList);
      }
    }
  }
  if (!EmitMergeListPath.empty()) {
    MergeList List;
    std::set<std::vector<ValueSelector>> Seen;
    for (const auto &Data : AG.AllSCCs) {
      if (!Data.Generator) {
        continue;
      }
      auto Part = Data.Generator->buildMergeList();
      for (auto &Group : Part.groups) {
        Group.unit = Data.UnitKey;
        if (Seen.insert(Group.members).second) {
          List.groups.push_back(std::move(Group));
        }
      }
    }
    std::sort(List.groups.begin(), List.groups.end(),
              [](const MergeListGroup &Left, const MergeListGroup &Right) {
                if (Left.members.empty() || Right.members.empty()) {
                  return Left.members.size() < Right.members.size();
                }
                return Left.members.front() < Right.members.front();
              });
    for (std::size_t Index = 0; Index < List.groups.size(); ++Index) {
      List.groups[Index].id = "g" + std::to_string(Index);
    }
    std::string Error;
    if (!writeMergeList(EmitMergeListPath, List, Error)) {
      llvm::errs() << "Error: " << Error << "\n";
      std::abort();
    }
    std::size_t EventCount = 0;
    std::size_t SkippedSynthetic = 0;
    for (const auto &Data : AG.AllSCCs) {
      if (Data.Generator) {
        EventCount += Data.Generator->CommittedMergeEvents.size();
        SkippedSynthetic += Data.Generator->MergeJournalSyntheticSkipped;
      }
    }
    llvm::errs() << "Info: wrote merge list " << EmitMergeListPath << " ("
                 << List.groups.size() << " group(s), " << EventCount
                 << " journal event(s), " << SkippedSynthetic
                 << " skipped without a stable value key)\n";
  }
  writePolyCallEvidenceReport();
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

void MLsubRecovery::prepareSCC(CallGraph &CG) {
  AG.CG = &CG;
  AG.AllSCCs.clear();
  AG.SolveOrder.clear();
  AG.Func2SCCIndex.clear();
  AG.Callee2Callers.clear();

  auto PolyPolicy = loadPolyPolicyConfig();
  const auto &PolyFuncs = PolyPolicy.PolyFuncs;
  const auto &LevelOverrides = PolyPolicy.LevelOverrides;
  // A polymorphic mark only has an effect at a call site.  Functions that are
  // address-taken and never called directly (the call graph only sees the
  // synthetic external-caller node) or that are unreachable have no call site
  // in the lifted IR, so treating their SCC as a scheme boundary adds a copy
  // and a generator split without changing any caller.  This opt-in filter
  // drops such marks; the A/B on O0/chcon (2026-11-08) showed +1.8 pp F1 when
  // the 13 uncalled hash-family entries were removed from a 17-function policy.
  const bool RequireExternalCaller =
      binarysub::env_flag("NOTDEC_POLY_REQUIRE_EXTERNAL_CALLER");

  // LLVM's CallGraph has synthetic external-caller and external-callee nodes.
  // The former conservatively reaches every address-taken function, while many
  // real functions reach the latter through ordinary library declarations.
  // Including either node in Tarjan's graph turns an otherwise acyclic module
  // into one artificial SCC, so decompose only real Function nodes here.
  std::vector<std::vector<CallGraphNode *>> SCCResults;
  std::map<CallGraphNode *, unsigned int> TarjanIndex;
  std::map<CallGraphNode *, unsigned int> TarjanLowLink;
  std::set<CallGraphNode *> TarjanOnStack;
  std::vector<CallGraphNode *> TarjanStack;
  unsigned int NextTarjanIndex = 0;
  std::function<void(CallGraphNode *)> VisitNode = [&](CallGraphNode *Node) {
    TarjanIndex.emplace(Node, NextTarjanIndex);
    TarjanLowLink.emplace(Node, NextTarjanIndex);
    ++NextTarjanIndex;
    TarjanStack.push_back(Node);
    TarjanOnStack.insert(Node);

    // opaque_body 函数的 body 不进入约束生成，其出边也不应参与 SCC 划分：
    // 否则这些惰性调用会充当同层合并的"粘合剂"（如 allocator -> malloc_usable_size
    // 把独立 polymorphic 区域粘成一个巨型 generator）。见 logs/20260819-01。
    if (auto *SrcFn = Node->getFunction();
        SrcFn != nullptr && isOpaqueBody(*SrcFn)) {
      // 不跟随 opaque 函数的任何出边。
    } else {
      for (auto &CallRecord : *Node) {
        CallGraphNode *Callee = CallRecord.second;
        if (Callee == nullptr || Callee->getFunction() == nullptr) {
          continue;
        }
        if (TarjanIndex.find(Callee) == TarjanIndex.end()) {
          VisitNode(Callee);
          TarjanLowLink.at(Node) =
              std::min(TarjanLowLink.at(Node), TarjanLowLink.at(Callee));
        } else if (TarjanOnStack.count(Callee) != 0) {
          TarjanLowLink.at(Node) =
              std::min(TarjanLowLink.at(Node), TarjanIndex.at(Callee));
        }
      }
    }

    if (TarjanLowLink.at(Node) != TarjanIndex.at(Node)) {
      return;
    }
    std::vector<CallGraphNode *> Component;
    while (true) {
      CallGraphNode *Member = TarjanStack.back();
      TarjanStack.pop_back();
      TarjanOnStack.erase(Member);
      Component.push_back(Member);
      if (Member == Node) {
        break;
      }
    }
    // Tarjan emits callee components before their callers, matching the old
    // all_scc_iterator order consumed in reverse below.
    SCCResults.push_back(std::move(Component));
  };
  // Iterate in module declaration order instead of CallGraph's
  // std::map<const Function *, ...> (which sorts by function object address).
  // Pointer-order iteration changes with ASLR/allocator layout, so Tarjan SCC
  // numbering, variable ids and downstream simplification would otherwise
  // differ between runs and make memory/results non-reproducible.
  auto &Module = CG.getModule();
  for (Function &F : Module) {
    CallGraphNode *Node = CG[&F];
    if (Node->getFunction() == nullptr ||
        TarjanIndex.find(Node) != TarjanIndex.end()) {
      continue;
    }
    VisitNode(Node);
  }
  // 遍历所有的CallGraphNode，然后构建一个反向的，从callee到所有caller的map。
  // opaque_body 调用者的出边同样跳过，与 Tarjan 的 SCC 划分保持一致。
  for (Function &F : Module) {
    if (isOpaqueBody(F)) {
      continue;
    }
    CallGraphNode *Caller = CG[&F];
    for (auto &CallRecord : *Caller) {
      CallGraphNode *Callee = CallRecord.second;
      AG.Callee2Callers[Callee].insert(Caller);
    }
  }

  auto isAllDeclarationAndIntrinsics =
      [](const std::vector<CallGraphNode *> &NodeVec) -> bool {
    for (auto *CGN : NodeVec) {
      if (auto *Fn = CGN->getFunction()) {
        if (!Fn->isDeclaration() || !Fn->isIntrinsic()) {
          return false;
        }
      }
    }
    return true;
  };

  auto hasPolymorphic =
      [&](const std::vector<CallGraphNode *> &NodeVec) -> bool {
    for (auto *CGN : NodeVec) {
      if (auto *Fn = CGN->getFunction()) {
        if (isSummaryOverridePolymorphic(*Fn)) {
          return true;
        }
        if (Fn->hasName() && PolyFuncs.count(Fn->getName().str())) {
          return true;
        }
        if (Fn->getMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION) != nullptr) {
          return true;
        }
        if (isPolymorphic(Fn)) {
          return true;
        }
      }
    }
    return false;
  };

  struct RawSCCInfo {
    std::vector<CallGraphNode *> Nodes;
    std::set<std::size_t> Preds;
    std::set<std::size_t> Succs;
    bool IsPolymorphic = false;
    // Any caller outside this SCC (a real Function caller; the synthetic
    // external-caller node is not counted).
    bool HasExternalCaller = false;
    // True when this SCC opens a generalization region: either it is marked,
    // or a level_override forces it to stay at its own depth.  Only such SCCs
    // are instantiated per call site; see PolyLevels.md §6/§8.
    bool IsRegionEntry = false;
    unsigned int UserLevelLowerBound = 0;
    unsigned int Level = 0;
    std::size_t TopoPosition = 0;
  };

  std::vector<RawSCCInfo> RawSCCs;
  std::map<CallGraphNode *, std::size_t> Node2RawSCCIndex;
  for (auto It = SCCResults.rbegin(); It != SCCResults.rend(); ++It) {
    const std::vector<CallGraphNode *> &NodeVec = *It;
    if (isAllDeclarationAndIntrinsics(NodeVec)) {
      continue;
    }
    std::size_t RawIndex = RawSCCs.size();
    RawSCCs.push_back(RawSCCInfo{.Nodes = NodeVec});
    for (auto *Node : NodeVec) {
      Node2RawSCCIndex[Node] = RawIndex;
    }
  }

  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    auto &Raw = RawSCCs[RawIndex];
    Raw.IsPolymorphic = hasPolymorphic(Raw.Nodes);
    for (auto *Node : Raw.Nodes) {
      auto *Fn = Node->getFunction();
      if (Fn == nullptr || !Fn->hasName()) {
        continue;
      }
      auto It = LevelOverrides.find(Fn->getName().str());
      if (It != LevelOverrides.end()) {
        Raw.UserLevelLowerBound =
            std::max(Raw.UserLevelLowerBound, It->second);
      }
    }
  }

  for (auto &[Callee, Callers] : AG.Callee2Callers) {
    auto CalleeIt = Node2RawSCCIndex.find(Callee);
    if (CalleeIt == Node2RawSCCIndex.end()) {
      continue;
    }
    std::size_t CalleeIndex = CalleeIt->second;
    for (auto *Caller : Callers) {
      auto CallerIt = Node2RawSCCIndex.find(Caller);
      if (CallerIt == Node2RawSCCIndex.end()) {
        continue;
      }
      std::size_t CallerIndex = CallerIt->second;
      if (CallerIndex == CalleeIndex) {
        continue;
      }
      RawSCCs[CallerIndex].Succs.insert(CalleeIndex);
      RawSCCs[CalleeIndex].Preds.insert(CallerIndex);
      RawSCCs[CalleeIndex].HasExternalCaller = true;
    }
  }

  if (RequireExternalCaller) {
    for (auto &Raw : RawSCCs) {
      if (!Raw.HasExternalCaller) {
        Raw.IsPolymorphic = false;
      }
    }
  }

  // Topologically order the SCC DAG so every caller level is known before its
  // callees are processed.
  std::vector<std::size_t> TopoOrder;
  std::vector<unsigned int> InDegree(RawSCCs.size(), 0);
  std::set<std::size_t> Ready;
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    InDegree[RawIndex] = RawSCCs[RawIndex].Preds.size();
    if (InDegree[RawIndex] == 0) {
      Ready.insert(RawIndex);
    }
  }
  while (!Ready.empty()) {
    std::size_t RawIndex = *Ready.begin();
    Ready.erase(Ready.begin());
    RawSCCs[RawIndex].TopoPosition = TopoOrder.size();
    TopoOrder.push_back(RawIndex);
    for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
      assert(InDegree[SuccIndex] > 0);
      --InDegree[SuccIndex];
      if (InDegree[SuccIndex] == 0) {
        Ready.insert(SuccIndex);
      }
    }
  }
  assert(TopoOrder.size() == RawSCCs.size() &&
         "SCC condensation graph must be a DAG");

  // Default: the historical max rule, kept for reproducing the benchmark
  // records produced before 2026-11-08.  NOTDEC_POLY_DOMINATOR_LEVELS=1
  // selects the PolyLevels.md §6/§8 rule described below.
  const bool DominatorLevels =
      binarysub::env_flag("NOTDEC_POLY_DOMINATOR_LEVELS");
  const std::size_t DomRoot = RawSCCs.size();

  if (!DominatorLevels) {
    // Historical rule: max over callers, +1 if marked.  It treats every
    // unmarked callee as local to its deepest caller and makes every
    // cross-generator call a summary boundary.
    for (std::size_t RawIndex : TopoOrder) {
      auto &Raw = RawSCCs[RawIndex];
      unsigned int BaseLevel = 0;
      for (std::size_t PredIndex : Raw.Preds) {
        BaseLevel = std::max(BaseLevel, RawSCCs[PredIndex].Level);
      }
      if (Raw.IsPolymorphic) {
        ++BaseLevel;
      }
      Raw.Level = std::max(BaseLevel, Raw.UserLevelLowerBound);
      Raw.IsRegionEntry = Raw.IsPolymorphic;
    }
  }

  // Phase 1: solve the levels on the SCC condensation DAG with the dominator
  // rule of PolyLevels.md §6/§8:
  //
  //   L(f) = L(idom(f)) + [f marked]
  //
  // The call graph has no lexical nesting, so the dominator tree of the
  // condensed call graph is the home-region approximation: a marked callee
  // opens a region one level below its nearest dominator, and an unmarked
  // callee stays at its dominator's level.  The previous max rule
  // (max over callers, +1 if marked) put every unmarked callee at the depth of
  // its deepest caller, which turns a global monotype into a per-call-site
  // summary and makes level equality stand for "same scope" even though
  // sibling regions share a level.
  //
  // The synthetic root is the module scope.  A source SCC (no caller) is
  // dominated by it, so it sits at level 0 unless it is marked.
  std::vector<std::size_t> Idom(RawSCCs.size(), DomRoot);
  // Region index: the marked dominator that owns the SCC's type variables, or
  // DomRoot for the module scope.  Two SCCs with the same level but different
  // regions are siblings and must not share a generator.
  std::vector<std::size_t> Region(RawSCCs.size(), DomRoot);
  auto TopoPos = [&](std::size_t Index) -> std::int64_t {
    if (Index == DomRoot) {
      return -1;
    }
    return static_cast<std::int64_t>(RawSCCs[Index].TopoPosition);
  };
  auto IntersectDom = [&](std::size_t A, std::size_t B) {
    while (A != B) {
      while (TopoPos(A) > TopoPos(B)) {
        A = Idom[A];
      }
      while (TopoPos(B) > TopoPos(A)) {
        B = Idom[B];
      }
    }
    return A;
  };
  if (DominatorLevels) {
    for (std::size_t RawIndex : TopoOrder) {
      auto &Raw = RawSCCs[RawIndex];
      // TopoOrder is caller-before-callee, so every predecessor's idom is
      // known.
      std::size_t Dom = DomRoot;
      if (!Raw.Preds.empty()) {
        auto It = Raw.Preds.begin();
        Dom = *It;
        for (++It; It != Raw.Preds.end(); ++It) {
          Dom = IntersectDom(*It, Dom);
        }
      }
      Idom[RawIndex] = Dom;

      const unsigned int DomLevel = Dom == DomRoot ? 0 : RawSCCs[Dom].Level;
      unsigned int Level = DomLevel + (Raw.IsPolymorphic ? 1u : 0u);
      if (Raw.UserLevelLowerBound > Level) {
        // level_override is an explicit policy floor.  Keep a summary boundary
        // there so the forced SCC is not silently shared with its callers.
        Level = Raw.UserLevelLowerBound;
        Raw.IsRegionEntry = true;
      } else {
        Raw.IsRegionEntry = Raw.IsPolymorphic;
      }
      Raw.Level = Level;
      Region[RawIndex] = Raw.IsRegionEntry
                             ? RawIndex
                             : (Dom == DomRoot ? DomRoot : Region[Dom]);
    }
  } else {
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      Region[RawIndex] = RawIndex;
    }
  }

  // Phase 2: one generator per region, not per level.  A region is the marked
  // dominator plus every unmarked SCC below it up to the next marked SCC, so
  // an unmarked local is copied together with its marked entry while a global
  // monotype is shared at the module scope.  Level 0 remains the monomorphic
  // module scope, so globals can connect functions even when optimization
  // removed call edges; all root-region SCCs are therefore merged below even
  // when disconnected.
  std::vector<std::size_t> Parent(RawSCCs.size());
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    Parent[RawIndex] = RawIndex;
  }
  auto FindRoot = [&](std::size_t Index) {
    std::size_t Root = Index;
    while (Parent[Root] != Root) {
      Root = Parent[Root];
    }
    while (Parent[Index] != Index) {
      std::size_t Next = Parent[Index];
      Parent[Index] = Root;
      Index = Next;
    }
    return Root;
  };
  auto Union = [&](std::size_t LHS, std::size_t RHS) {
    LHS = FindRoot(LHS);
    RHS = FindRoot(RHS);
    if (LHS == RHS) {
      return;
    }
    if (LHS > RHS) {
      std::swap(LHS, RHS);
    }
    Parent[RHS] = LHS;
  };
  if (DominatorLevels) {
    // One generator per region.  Unioning by level would merge sibling regions
    // that happen to share a level; unioning by region keeps every marked
    // entry and the unmarked SCCs it dominates in one generator, which is the
    // unit the level rule copies when the entry is instantiated.
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (Region[RawIndex] != DomRoot) {
        Union(Region[RawIndex], RawIndex);
      }
    }
    std::optional<std::size_t> LevelZeroRoot;
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (Region[RawIndex] != DomRoot) {
        continue;
      }
      if (!LevelZeroRoot) {
        LevelZeroRoot = RawIndex;
        continue;
      }
      Union(*LevelZeroRoot, RawIndex);
    }
    // NOTE: keeping the module scope as one generator is what lets globals
    // connect functions even when optimization removed the call edge.  The
    // earlier note that collapsing a whole *level* blows up on the hash family
    // does not apply here: only the root region is collapsed, and the regions
    // of the marked hash entry points stay separate.
  } else {
    // Historical grouping: union same-level neighbors of the call graph, keep
    // polymorphic SCCs as boundaries, and merge the whole level 0.
    auto DeclaresMonomorphicPositions = [&](std::size_t RawIndex) {
      for (auto *Node : RawSCCs[RawIndex].Nodes) {
        auto *Fn = Node == nullptr ? nullptr : Node->getFunction();
        if (Fn == nullptr || Fn->isDeclaration()) {
          continue;
        }
        if (!resolvePolymorphicPositionSpec(*Fn).empty()) {
          return true;
        }
      }
      return false;
    };
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
        if (RawSCCs[RawIndex].Level != RawSCCs[SuccIndex].Level) {
          continue;
        }
        if (RawSCCs[RawIndex].IsPolymorphic ||
            RawSCCs[SuccIndex].IsPolymorphic) {
          const bool Allowed = (RawSCCs[RawIndex].IsPolymorphic &&
                                DeclaresMonomorphicPositions(RawIndex)) ||
                               (RawSCCs[SuccIndex].IsPolymorphic &&
                                DeclaresMonomorphicPositions(SuccIndex));
          if (!Allowed) {
            continue;
          }
        }
        Union(RawIndex, SuccIndex);
      }
    }
    std::optional<std::size_t> LevelZeroRoot;
    for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
      if (RawSCCs[RawIndex].Level != 0) {
        continue;
      }
      if (!LevelZeroRoot) {
        LevelZeroRoot = RawIndex;
        continue;
      }
      Union(*LevelZeroRoot, RawIndex);
    }
  }

  struct GroupInfo {
    std::size_t Root = 0;
    // The marked SCC that owns this group's variables (DomRoot for the module
    // scope).  The DSU root may be an unmarked member, so it cannot stand in
    // for the region entry.
    std::size_t RegionRoot = 0;
    bool IsRegionEntry = false;
    unsigned int Level = 0;
    std::size_t FirstTopoPosition = 0;
  };

  std::map<std::size_t, std::vector<std::size_t>> Groups;
  std::map<std::size_t, std::size_t> FirstTopoPosition;
  for (std::size_t RawIndex : TopoOrder) {
    std::size_t Root = FindRoot(RawIndex);
    Groups[Root].push_back(RawIndex);
    if (!FirstTopoPosition.count(Root)) {
      FirstTopoPosition[Root] = RawSCCs[RawIndex].TopoPosition;
    }
  }

  std::map<std::size_t, GroupInfo> GroupInfos;
  for (auto &[Root, Members] : Groups) {
    bool GroupIsPolymorphic = false;
    for (std::size_t RawIndex : Members) {
      GroupIsPolymorphic |= RawSCCs[RawIndex].IsPolymorphic;
    }
    GroupInfos.emplace(
        Root, GroupInfo{
                  .Root = Root,
                  .RegionRoot = Region[Root],
                  .IsRegionEntry = DominatorLevels ? Region[Root] != DomRoot
                                                   : GroupIsPolymorphic,
                  .Level = RawSCCs[Root].Level,
                  .FirstTopoPosition = FirstTopoPosition.at(Root),
              });
  }

  // Build the solve order from the two dependency kinds:
  //   caller -> marked callee: the callee's scheme must be solved first, so
  //   the caller can instantiate it;
  //   caller -> unmarked callee: the caller must run first, because it adds
  //   its call-site constraints to the shared monotype.
  // Both kinds point from a higher level to a lower one, so this graph is
  // acyclic.  A same-level scheme-to-scheme call is still ordered by Kahn.
  std::map<std::size_t, std::set<std::size_t>> SolveSuccs;
  std::map<std::size_t, std::size_t> SolveInDegree;
  unsigned int MaxLevel = 0;
  for (const auto &[Root, Info] : GroupInfos) {
    SolveInDegree.emplace(Root, 0);
    MaxLevel = std::max(MaxLevel, Info.Level);
  }
  auto AddSolveDep = [&](std::size_t Before, std::size_t After) {
    if (Before == After) {
      return;
    }
    if (SolveSuccs[Before].insert(After).second) {
      ++SolveInDegree.at(After);
    }
  };
  for (std::size_t RawIndex = 0; RawIndex < RawSCCs.size(); ++RawIndex) {
    std::size_t Root = FindRoot(RawIndex);
    for (std::size_t SuccIndex : RawSCCs[RawIndex].Succs) {
      std::size_t SuccRoot = FindRoot(SuccIndex);
      if (Root == SuccRoot) {
        continue;
      }
      // In the historical mode every callee is a summary boundary, so the
      // callee is solved first.  In dominator mode an unmarked monotype
      // accumulates its callers' constraints and is solved after them.
      if (DominatorLevels && RawSCCs[SuccIndex].IsRegionEntry) {
        AddSolveDep(SuccRoot, Root);
      } else {
        AddSolveDep(Root, SuccRoot);
      }
    }
  }
  auto SolveKey = [&](std::size_t Root) {
    const GroupInfo &Info = GroupInfos.at(Root);
    if (DominatorLevels) {
      // Deepest first.
      return std::tuple<unsigned int, std::size_t, std::size_t>(
          MaxLevel - Info.Level, Info.FirstTopoPosition, Root);
    }
    // Historical reverse-topological order: callers first, then reverse the
    // completed list before solving.
    return std::tuple<unsigned int, std::size_t, std::size_t>(
        Info.Level, Info.FirstTopoPosition, Root);
  };
  std::set<std::tuple<unsigned int, std::size_t, std::size_t>> ReadyGroups;
  for (const auto &[Root, InDegree] : SolveInDegree) {
    if (InDegree == 0) {
      ReadyGroups.insert(SolveKey(Root));
    }
  }
  std::vector<std::size_t> SolveRoots;
  SolveRoots.reserve(Groups.size());
  while (!ReadyGroups.empty()) {
    auto ReadyIt = ReadyGroups.begin();
    std::size_t Root = std::get<2>(*ReadyIt);
    ReadyGroups.erase(ReadyIt);
    SolveRoots.push_back(Root);
    for (std::size_t SuccRoot : SolveSuccs[Root]) {
      auto &InDegree = SolveInDegree.at(SuccRoot);
      assert(InDegree > 0);
      --InDegree;
      if (InDegree == 0) {
        ReadyGroups.insert(SolveKey(SuccRoot));
      }
    }
  }
  if (SolveRoots.size() != Groups.size()) {
    // A level_override can create an edge that points against the level order.
    // Keep the recovery running with the remaining regions in level order.
    llvm::errs()
        << "Warning: polymorphic level dependency cycle; falling back to "
           "region order for "
        << (Groups.size() - SolveRoots.size()) << " region(s)\n";
    std::set<std::size_t> Done(SolveRoots.begin(), SolveRoots.end());
    std::vector<std::pair<unsigned int, std::size_t>> Rest;
    for (const auto &[Root, Info] : GroupInfos) {
      if (!Done.count(Root)) {
        Rest.emplace_back(Info.Level, Root);
      }
    }
    llvm::sort(Rest, [](const auto &A, const auto &B) {
      return std::tie(A.first, A.second) < std::tie(B.first, B.second);
    });
    for (const auto &[Level, Root] : Rest) {
      (void)Level;
      SolveRoots.push_back(Root);
    }
  }

  // Keep the Kahn order for AllSCCs in the historical mode (caller first).
  std::vector<std::size_t> KahnOrder = SolveRoots;
  if (!DominatorLevels) {
    // Historical bottom-up iteration is the reverse of the caller-first order.
    std::reverse(SolveRoots.begin(), SolveRoots.end());
  }

  // AllSCCs is kept shallow-first: solveAndLowerTypes() treats index 0 as the
  // module scope (global memory objects), so the report/lowering order must
  // stay root first.  bottomUpPhase() follows AG.SolveOrder instead.
  std::vector<GroupInfo> OrderedGroups;
  OrderedGroups.reserve(Groups.size());
  if (DominatorLevels) {
    for (const auto &[Root, Info] : GroupInfos) {
      (void)Root;
      OrderedGroups.push_back(Info);
    }
    llvm::sort(OrderedGroups, [](const GroupInfo &A, const GroupInfo &B) {
      return std::tie(A.Level, A.FirstTopoPosition, A.Root) <
             std::tie(B.Level, B.FirstTopoPosition, B.Root);
    });
  } else {
    for (std::size_t Root : KahnOrder) {
      OrderedGroups.push_back(GroupInfos.at(Root));
    }
  }

  std::vector<SCCData> &AllSCCs = AG.AllSCCs;
  std::map<CallGraphNode *, std::size_t> &Func2SCCIndex = AG.Func2SCCIndex;
  for (const auto &Group : OrderedGroups) {
    SCCData Data;
    Data.level = Group.Level;
    Data.IsRegionEntry = Group.IsRegionEntry;
    for (std::size_t RawIndex : Groups.at(Group.Root)) {
      assert(RawSCCs[RawIndex].Level == Data.level);
      if (DominatorLevels) {
        assert(Region[RawIndex] == Group.RegionRoot);
      }
      Data.Nodes.insert(Data.Nodes.end(), RawSCCs[RawIndex].Nodes.begin(),
                        RawSCCs[RawIndex].Nodes.end());
    }
    AllSCCs.push_back(Data);
  }

  // AG.SolveOrder stores AllSCCs indices, but the dependency graph is keyed
  // by DSU root.  Translate once the shallow-first array is built.
  std::map<std::size_t, std::size_t> GroupRoot2Index;
  for (std::size_t Index = 0; Index < OrderedGroups.size(); ++Index) {
    GroupRoot2Index.emplace(OrderedGroups[Index].Root, Index);
  }
  AG.SolveOrder.clear();
  AG.SolveOrder.reserve(SolveRoots.size());
  for (std::size_t Root : SolveRoots) {
    AG.SolveOrder.push_back(GroupRoot2Index.at(Root));
  }
  assert(AG.SolveOrder.size() == AllSCCs.size() &&
         "every region must appear exactly once in the solve order");

  // 2. Calc name and SCCSet
  for (size_t SCCIndex = 0; SCCIndex < AllSCCs.size(); ++SCCIndex) {
    SCCData &Data = AllSCCs[SCCIndex];
    std::set<llvm::Function *> &SCCSet = Data.SCCSet;
    SCCSet.clear();

    std::string Name;
    for (auto *CGN : Data.Nodes) {
      auto *Fn = CGN->getFunction();
      if (Fn == nullptr) {
        continue;
      }
      if (!Name.empty()) {
        Name += ",";
      }
      Name += Fn->getName().str();
      SCCSet.insert(Fn);
      Func2SCCIndex[CGN] = SCCIndex;
    }
    if (!Name.empty()) {
      Data.SCCName = Name;
    }
    // Merge lists are persisted across processes, so they must key the SCC by
    // its function set, not by the CallGraphNode order used for SCCName.
    std::vector<std::string> StableNames;
    StableNames.reserve(SCCSet.size());
    for (auto *Fn : SCCSet) {
      StableNames.push_back(Fn->getName().str());
    }
    std::sort(StableNames.begin(), StableNames.end());
    Data.UnitKey.clear();
    for (const auto &StableName : StableNames) {
      if (!Data.UnitKey.empty()) {
        Data.UnitKey += ",";
      }
      Data.UnitKey += StableName;
    }
    if (Data.UnitKey.empty()) {
      Data.UnitKey = Data.SCCName;
    }
    // write the SCC index to file
    if (SCCsCatalog) {
      *SCCsCatalog << "SCC" << SCCIndex << "," << Name
                   << " (level = " << Data.level
                   << ", region_entry = " << (Data.IsRegionEntry ? 1 : 0)
                   << ")" << "\n";
    }
  }
  // Keep the partition available when a large benchmark is stopped after
  // constraint generation but before the normal workdir teardown.
  if (SCCsCatalog) {
    SCCsCatalog->flush();
  }
}

SimpleType ConstraintsGenerator::convertSimpleType(ExtValuePtr Val) {
  if (auto V = std::get_if<llvm::Value *>(&Val)) {
    return convertSimpleTypeVal(*V, nullptr, -1);
  } else if (std::get_if<ReturnValue>(&Val)) {
    return binarysub::make_variable(lvl, getSize(Val));
  } else if (auto IC = std::get_if<UConstant>(&Val)) {
    return convertSimpleTypeVal(IC->Val, IC->User, IC->OpInd);
  } else if (auto CA = std::get_if<ConstantAddr>(&Val)) {
    // as field access.
    auto res = binarysub::fresh_variable(lvl, getSize(Val));
    if (!MaterializingMergeTargets) {
      if (auto Offset = getSigned64ConstantAddress(*CA->Val)) {
        std::vector<std::pair<std::string, SimpleType>> fields;
        fields.push_back({OffsetRange{.offset = *Offset}.str(), res});
        addSubtype(MemoryType, binarysub::make_record(std::move(fields)));
      }
      addSubtype(res, binarysub::make_record({}));
    }
    return res;
  }
  llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
               << "ERROR: ConstraintsGenerator::convertSimpleType unhandled "
                  "type of ExtValPtr\n";
  std::abort();
}

SimpleType ConstraintsGenerator::makeAggregateReturnRecord(
    llvm::Type *Ty,
    const std::function<SimpleType(unsigned, llvm::Type *)> &MakeField) {
  std::vector<std::pair<std::string, SimpleType>> Fields;
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    Fields.reserve(StructTy->getNumElements());
    for (unsigned I = 0; I < StructTy->getNumElements(); ++I) {
      Fields.emplace_back(std::to_string(I),
                          MakeField(I, StructTy->getElementType(I)));
    }
  } else if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    Fields.reserve(ArrayTy->getNumElements());
    for (unsigned I = 0; I < ArrayTy->getNumElements(); ++I) {
      Fields.emplace_back(std::to_string(I),
                          MakeField(I, ArrayTy->getElementType()));
    }
  } else {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "ERROR: unsupported aggregate return type: " << *Ty
                 << "\n";
    std::abort();
  }
  return binarysub::make_record(std::move(Fields));
}

SimpleType makeAggregateReturnFieldSeed(llvm::Type *Ty,
                                        unsigned PointerSize) {
  if (Ty->isIntegerTy(1)) {
    return binarysub::make_primitive("bool", 1);
  }
  if (Ty->isIntegerTy()) {
    return binarysub::make_primitive("uint",
                                     Ty->getScalarSizeInBits());
  }
  if (Ty->isFloatingPointTy()) {
    return binarysub::make_primitive("float",
                                     Ty->getScalarSizeInBits());
  }
  if (Ty->isPointerTy() || Ty->isFunctionTy()) {
    return binarysub::make_record({});
  }
  llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
               << "ERROR: unsupported aggregate return field type: " << *Ty
               << "\n";
  std::abort();
}

SimpleType
ConstraintsGenerator::makeFunctionAggregateReturnRecord(llvm::Function &Func) {
  return makeAggregateReturnRecord(
      Func.getReturnType(), [&](unsigned Index, llvm::Type *FieldTy) {
        auto Slot = getOrInsertNode(ReturnValue{
            .Func = &Func, .Index = static_cast<int32_t>(Index)});
        auto Seed = makeAggregateReturnFieldSeed(FieldTy, PointerSize);
        if (DeferFunctionTypeSeeds) {
          FunctionSeedConstraints.push_back({Seed, Slot});
        } else {
          addSubtype(Seed, Slot);
        }
        return Slot;
      });
}

SimpleType
ConstraintsGenerator::getOrCreateCallAggregateReturnSlot(llvm::CallBase &Call,
                                                         unsigned Index) {
  auto Key = std::make_pair(&Call, Index);
  auto It = AggregateCallReturnSlots.find(Key);
  if (It != AggregateCallReturnSlots.end()) {
    return It->second;
  }
  auto *Ty = Call.getType();
  llvm::Type *FieldTy = nullptr;
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    FieldTy = StructTy->getElementType(Index);
  } else if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    FieldTy = ArrayTy->getElementType();
  } else {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "ERROR: call is not aggregate typed: " << Call << "\n";
    std::abort();
  }
  auto Slot = binarysub::make_variable(lvl, getLLVMTypeSize(FieldTy));
  addSubtype(makeAggregateReturnFieldSeed(FieldTy, PointerSize), Slot);
  AggregateCallReturnSlots.emplace(Key, Slot);
  return Slot;
}

SimpleType
ConstraintsGenerator::makeCallAggregateReturnRecord(llvm::CallBase &Call) {
  return makeAggregateReturnRecord(
      Call.getType(), [&](unsigned Index, llvm::Type *) {
        return getOrCreateCallAggregateReturnSlot(Call, Index);
      });
}

void ConstraintsGenerator::addAggregateReturnConstraints(llvm::Value *Agg,
                                                         llvm::ReturnInst &Ret) {
  auto *Insert = dyn_cast<InsertValueInst>(Agg);
  if (Insert == nullptr) {
    return;
  }
  addAggregateReturnConstraints(Insert->getAggregateOperand(), Ret);
  auto Indices = Insert->getIndices();
  if (Indices.size() != 1) {
    return;
  }
  auto *Inserted = Insert->getInsertedValueOperand();
  if (Inserted->getType()->isAggregateType() || Inserted->getType()->isVoidTy()) {
    return;
  }
  auto Src = getOrInsertNode(getExtValuePtr(
      Inserted, Insert, InsertValueInst::getInsertedValueOperandIndex()));
  auto Dst = getOrInsertNode(ReturnValue{
      .Func = Ret.getFunction(), .Index = static_cast<int32_t>(Indices[0])});
  addSubtype(Src, Dst);
}

void ConstraintsGenerator::maybeUnifyPNDiffTypeVariablePair(
    const SimpleType &Lhs, const SimpleType &Rhs) {
  if (!EnablePNDiffTypeVariableClosureUnification || !Lhs || !Rhs) {
    return;
  }
  if (!Lhs->isVariableState() || !Rhs->isVariableState()) {
    return;
  }

  auto gatherMappedValues = [&](const SimpleType &Ty) {
    std::vector<ExtValuePtr> Values;
    const auto &Reverse = V2N.rev();
    auto It = Reverse.find(Ty);
    if (It == Reverse.end()) {
      return Values;
    }
    Values.assign(It->second.begin(), It->second.end());
    return Values;
  };

  auto LeftValues = gatherMappedValues(Lhs);
  auto RightValues = gatherMappedValues(Rhs);
  if (LeftValues.empty() || RightValues.empty()) {
    return;
  }

  unifyPNDiffValueGroups(LeftValues, RightValues, Lhs, Rhs);
}

void ConstraintsGenerator::unifyPNDiffValueGroups(
    llvm::ArrayRef<ExtValuePtr> LeftValues,
    llvm::ArrayRef<ExtValuePtr> RightValues, const SimpleType &Lhs,
    const SimpleType &Rhs) {
  if (!EnablePNDiffTypeVariableClosureUnification) {
    return;
  }

  PNINode *Leader = nullptr;
  auto unifyMappedValues = [&](const std::vector<ExtValuePtr> &Values) {
    for (const auto &Val : Values) {
      auto *Node = getPNINodeOrNull(Val);
      if (Node == nullptr) {
        continue;
      }
      if (Leader == nullptr) {
        Leader = Node;
      } else {
        Leader = Leader->unify(*Node);
      }
    }
  };

  unifyMappedValues(LeftValues);
  unifyMappedValues(RightValues);
  if (Leader != nullptr && PG.traceEnabled()) {
    std::ostringstream OS;
    OS << "[pndiff:closure-unify] lhs=" << binarysub::debug_string(Lhs)
       << " rhs=" << binarysub::debug_string(Rhs)
       << " leader=" << Leader->serialize();
    PG.trace(OS.str());
  }
}

SimpleType ConstraintsGenerator::convertSimpleTypeVal(Value *Val,
                                                      llvm::User *User,
                                                      long OpInd) {
  if (Val->getType()->isIntegerTy(1)) {
    return binarysub::make_primitive("bool", 1);
  } else if (Val->getType()->isFloatingPointTy()) {
    return binarysub::make_primitive(
        "float", getSize(getExtValuePtr(Val, User, OpInd)));
  }

  if (Constant *C = dyn_cast<Constant>(Val)) {
    // check for constantExpr
    if (auto CE = dyn_cast<ConstantExpr>(C)) {
      // ignore bitcast ConstantExpr
      if (CE->getOpcode() == Instruction::BitCast) {
        return convertSimpleType(getExtValuePtr(CE->getOperand(0), CE, 0));
      } else if (CE->getOpcode() == Instruction::IntToPtr ||
                 CE->getOpcode() == Instruction::PtrToInt) {
        // ConstantExpr casts can appear in globals or optimized stores, e.g. an
        // integer table cell initialized from the address of a string. There is
        // no instruction to visit and remap first, so keep the cast result as an
        // ordinary value of its own LLVM type instead of aborting or connecting
        // the source pointer into struct-layout constraints.
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      } else if (CE->getOpcode() == Instruction::GetElementPtr) {
        // getelementptr of table, i.e., function pointer array
        if (auto GV = dyn_cast<GlobalVariable>(CE->getOperand(0))) {
          if (isFunctionPointerTable(*GV)) {
            // if constant offset
            if (auto CI1 = dyn_cast<ConstantInt>(CE->getOperand(1))) {
              if (CI1->isZero()) {
                if (isa<ConstantInt>(CE->getOperand(2))) {
                  assert(false && "TODO");
                }
              }
            }
          }
        }
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      } else {
        // Constant address arithmetic such as
        // `i64 add (i64 ptrtoint (ptr @mem to i64), C)` appears in
        // Microsub2-lifted IR.  It cannot be connected to a pointee layout
        // here, but aborting the whole type-recovery run turns a local
        // unknown into a benchmark-wide failure.  Keep it as an ordinary
        // size-typed variable instead.
        llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                     << "WARN: ConstraintsGenerator::convertSimpleTypeVal "
                        "unhandled ConstantExpr, treating as variable: "
                     << *C << "\n";
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      }
    } else if (auto gv = dyn_cast<GlobalValue>(C)) { // global variable
      return binarysub::make_variable(lvl, getSize(gv));
      // if (gv == Ctx.StackPointer) {
      //   std::cerr
      //       << "Error: convertTypeVarVal: direct use of stack pointer?,
      //       ensure "
      //          "StackAllocationRecovery is run before, Or add external
      //          summary " "for this function.\n";
      //   return makeTv(Ctx.TRCtx, ValueNamer::getName());
      // } else if (auto Func = dyn_cast<Function>(C)) {
      //   return makeTv(Ctx.TRCtx, getFuncTvName(Func));
      // }
      // return makeTv(Ctx.TRCtx, gv->getName().str());
    } else if (isa<ConstantInt>(C) || isa<ConstantFP>(C)) {
      if (auto CI = dyn_cast<ConstantInt>(C)) {
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(CI, User, OpInd)));
      }
      return binarysub::make_primitive(
          "float", getSize(getExtValuePtr(C, User, OpInd)));
    } else if (isa<ConstantPointerNull>(C)) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    } else if (C->getType()->isAggregateType() || C->getType()->isVectorTy()) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    } else if (isa<UndefValue>(C)) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    }
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "WARN: ConstraintsGenerator::convertSimpleTypeVal "
                    "unhandled type of constant, treating as variable: "
                 << *C << "\n";
    return binarysub::make_variable(
        lvl, getSize(getExtValuePtr(C, User, OpInd)));
  } else if (auto arg = dyn_cast<Argument>(Val)) { // for function argument
    if (std::getenv("NOTDEC_TRACE_VALUE_VARS") != nullptr) {
      llvm::errs() << "[value-var:arg] " << *arg << "\n";
    }
    auto Node = binarysub::make_variable(lvl, getSize(arg));
    registerNodeValue(Node, getExtValuePtr(arg, User, OpInd));
    return Node;
  }

  if (auto *I = dyn_cast<Instruction>(Val)) {
    if (std::getenv("NOTDEC_TRACE_VALUE_VARS") != nullptr) {
      llvm::errs() << "[value-var:inst] " << *I << "\n";
    }
    auto Node = binarysub::make_variable(lvl, getSize(I));
    registerNodeValue(Node, getExtValuePtr(I, User, OpInd));
    return Node;
  }
  llvm::errs()
      << __FILE__ << ":" << __LINE__ << ": "
      << "WARN: ConstraintsGenerator::convertSimpleTypeVal unhandled value: "
      << *Val << "\n";
  return binarysub::make_variable(lvl, getSize(Val));
}

// #region ConstraintsGenerator::MLsubVisitor

// Helper functions

} // namespace notdec::mlsub
