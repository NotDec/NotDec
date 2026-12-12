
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
  // P2 单极性物化后，未物化极性在 generator 里是 nullptr 占位条目。同一值
  // 可能出现在多个 SCC 的 V2N 中（interface copies）且极性选择不同，合并
  // 时占位条目不能先到先得地遮蔽另一 SCC 已物化的真实类型：按极性优先
  // 保留非空条目。两侧都非空时保持原有优先级（monomorphic 报告键取
  // level-0，其余先到先得）。
  auto InsertMergedValueType = [](auto &Dst, bool MonomorphicKey,
                                  bool LevelZero, const auto &Ent) {
    auto It = Dst.find(Ent.first);
    if (It == Dst.end()) {
      Dst.insert(Ent);
      return;
    }
    if (It->second == nullptr && Ent.second != nullptr) {
      It->second = Ent.second;
      return;
    }
    if (MonomorphicKey && LevelZero && Ent.second != nullptr) {
      It->second = Ent.second;
    }
  };
  for (std::size_t Ind = 0; Ind < AG.AllSCCs.size(); ++Ind) {
    auto &Data = AG.AllSCCs.at(Ind);
    for (auto &Ent : Data.Generator->ValueTypesLower) {
      // Polymorphic callees temporarily solve caller interface values so calls can
      // instantiate their summaries. Keep the owning SCC's HType and ignore those
      // later interface copies when building the final module-level result.
      // Monomorphic 报告键优先取 level-0 条目（shared node 在那里注册，
      // 解包含所有 call site 的合并），但不得用占位覆盖真实类型，
      // 见 InsertMergedValueType。
      InsertMergedValueType(ResultVal->ValueTypesLower,
                            isMonomorphicReportKey(Ent.first),
                            Data.level == 0, Ent);
    }
    for (auto &Ent : Data.Generator->ValueTypesUpper) {
      InsertMergedValueType(ResultVal->ValueTypesUpper,
                            isMonomorphicReportKey(Ent.first),
                            Data.level == 0, Ent);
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
  // P2: level!=0 的 callee generator 会把 caller 的全部参数 blanket 标为
  // ContraVariant（见 MLsubBottomUp 的 caller-args 插入），快照并入最终
  // 集合后，level-0 拥有者已按非 contra 决策只物化 lower 的参数会被误标
  // [-]，其 default（upper）读取落到占位 nullptr 上（旧双侧物化掩盖了
  // 这一不一致）。最终集合只保留 upper 确已物化的条目；upper 是占位而
  // lower 已物化的值按 [+]/lower 消费。
  ResultVal->eraseContraVariantValuesIf([&](const ExtValuePtr &Value) {
    return ResultVal->getValueType(Value, false) == nullptr &&
           ResultVal->getValueType(Value, true) != nullptr;
  });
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
  // P3a: one module-level TypeBuilder for every SCC instead of a fresh
  // TypeBuilderContext/TypeBuilder inside each genTypes() call. Its caches
  // (TypeCache keyed by (UTypePtr, polarity), RecordDeclByRequirement keyed
  // by (UTypePtr, polarity, trimming range), and the synthetic union-panel /
  // UnionDecl caches) therefore span SCCs: the same UTypePtr -- or the same
  // synthesized union panel -- reached from a later SCC reuses the decl the
  // first SCC minted instead of creating a duplicate RecordDecl/UnionDecl.
  // Only decl identity/numbering changes; the SimpleType/UType solution
  // (bulkSimplifyDetailed) is untouched. No "coincidental byte layout"
  // merging is added: different (UType, polarity, range) requests still get
  // their own decls, exactly as a shared builder did within one SCC.
  // Transient builder stacks are empty between top-level convert() calls
  // (see the note in MLsubGenTypes.cpp), so nothing needs resetting here.
  TypeBuilderContext TBCtx(*HCtx, Mod.getDataLayout().getPointerSize(),
                           notdec::getWorkDirOpt());
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // The bound-origin lookup used to be rebuilt per SCC inside genTypes()
  // from that SCC's V2N. With one shared builder it must instead be a
  // module-level table merged over every SCC, built once here. Variable ids
  // come from binarysub's process-wide VarSupply, so ids do not collide
  // across SCCs (instantiated summary copies intentionally keep the
  // original variable's id). This table is a superset of the old per-SCC
  // tables: it is built before genTypes() normalizes each V2N, so it may
  // also contain variables a later merge forwards to a representative --
  // but a solver merge clears the merged-away variable's bound origins, so
  // those extra entries contribute no origins and neither the
  // human-readable trace (NOTDEC_FIELD_ORIGINS) nor the layout-side bulk
  // filter (BINARYSUB_FILTER_BULK_ORIGIN_FIELDS) changes behaviour. The
  // lambdas read the VariableState bounds/origins at lookup time (during
  // conversion, after bulkSimplify), matching the old on-demand reads.
  // Descriptions/Kinds come from RecoveryBoundOrigins, the one origin id
  // space bottomUpPhase() installs into every SCC generator.
  const bool WantOriginTrace = binarysub::env_flag("NOTDEC_FIELD_ORIGINS");
  const bool WantBulkPolicy =
      binarysub::env_flag("BINARYSUB_FILTER_BULK_ORIGIN_FIELDS");
  if (WantOriginTrace || WantBulkPolicy) {
    using VarStatePtr =
        decltype(std::declval<SimpleType>()->getAsVariableState());
    auto VarById =
        std::make_shared<std::map<std::uint32_t, VarStatePtr>>();
    for (auto &Data : AG.AllSCCs) {
      if (!Data.Generator) {
        continue;
      }
      for (const auto &[Val, Node] : Data.Generator->V2N) {
        auto *VS = Node ? Node->getAsVariableState() : nullptr;
        if (VS != nullptr) {
          (*VarById)[VS->id] = VS;
        }
      }
    }
    const std::vector<std::string> *Descriptions =
        &RecoveryBoundOrigins->Descriptions;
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
    if (WantBulkPolicy) {
      // Origin classes for the layout-side bulk-operation filter.
      TBCtx.BoundOriginKinds =
          std::make_shared<const std::vector<std::uint8_t>>(
              RecoveryBoundOrigins->Kinds);
    }
  }
#endif
  TypeBuilder TB(TBCtx);
  for (std::size_t Ind = 0; Ind < AG.AllSCCs.size(); ++Ind) {
    auto &Data = AG.AllSCCs.at(Ind);
    // 尝试运行简化算法，保存到ValueTypes里面。
    // solve memory if ind == 0
    auto CurrentTiming = Data.Generator->genTypes(
        *HCtx, Mod.getDataLayout().getPointerSize(), Ind == 0,
        DebugLabelCache, &TB);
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
