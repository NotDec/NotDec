#ifndef _NOTDEC_MLSUB_RECOVERY_H_
#define _NOTDEC_MLSUB_RECOVERY_H_

// Recovery driver: owns the SCC list, allocator/summary detection, override
// documents and the bottom-up solve order.  The per-SCC constraint work is
// declared in ConstraintsGenerator.h.

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/Analysis/CallGraph.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>

#include "TypeRecovery/mlsub/EVMStoreEvidence.h"
#include "TypeRecovery/mlsub/MergeList.h"
#include "TypeRecovery/mlsub/Types.h"
#include "binarysub/binarysub-core.h"
#include "notdec-backends/Core/HTypeResult.h"
#include "notdec-backends/Core/ExtValuePtr.h"

namespace notdec {
namespace ast {
class HTypeContext;
} // namespace ast
} // namespace notdec

namespace notdec::mlsub {

using binarysub::SimpleType;

// Defined in MLsubSupport.cpp; forward-declared here so the small setter can
// live in the class without pulling the internal support header into every
// recovery user.
void setPolyFuncsOverride(std::string Path, bool Enabled);
void setPNDiffPolicyOverride(std::string Path);

class MergePolicyEval;
struct ConstraintsGenerator;

struct SCCData {
  std::vector<llvm::CallGraphNode *> Nodes;
  std::string SCCName;
  // Order-independent key for merge-list routing.  SCCName follows Data.Nodes
  // order, which is not a stable external identity; UnitKey is the sorted
  // function-name list and is what persisted merge lists store.
  std::string UnitKey;
  std::set<llvm::Function *> SCCSet;
  std::shared_ptr<ConstraintsGenerator> Generator;
  unsigned int level = 0;
  // Dominator mode (NOTDEC_POLY_DOMINATOR_LEVELS=1): a marked SCC starts a
  // generalization region (PolyLevels.md §6/§8).  Its type is a scheme: every
  // call site instantiates it, and the unmarked SCCs it dominates belong to
  // the same region and are copied with it.  Other SCCs are monotypes: calls
  // into them share their nodes and never copy the callee.  The historical
  // max mode keeps IsPolymorphic as the flag and instantiates every
  // cross-generator callee.
  bool IsRegionEntry = false;

  void onIRChanged() { Generator.reset(); }
  // TODO disable copy constructor
};

struct AllGraphs {
  std::vector<SCCData> AllSCCs;
  // Indices into AllSCCs in the order bottomUpPhase() must solve them:
  // scheme summaries before their callers, monotype callees after theirs.
  std::vector<std::size_t> SolveOrder;
  std::map<llvm::CallGraphNode *, std::size_t> Func2SCCIndex;
  std::map<llvm::CallGraphNode *, std::set<llvm::CallGraphNode *>>
      Callee2Callers;
  llvm::CallGraph *CG = nullptr;
};

class MLsubRecovery {
  const llvm::Module &Mod;
  llvm::ModuleAnalysisManager &MAM;

  std::string data_layout = Mod.getDataLayoutStr();
  unsigned int PointerSize = Mod.getDataLayout().getPointerSizeInBits();

  AllGraphs AG;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
  // One origin id space for every SCC generator of this recovery; the kinds
  // and descriptions stay valid when a type is instantiated across SCCs.
  std::shared_ptr<BoundOriginTable> RecoveryBoundOrigins =
      std::make_shared<BoundOriginTable>();
#endif
  std::unique_ptr<llvm::CallGraph> CallG;
  std::optional<llvm::raw_fd_ostream> SCCsCatalog;
  std::unique_ptr<std::ofstream> BinarysubTraceFile;
  // Empty means "not configured".  The driver resolves root JSON/environment
  // inputs and injects them through setSemanticInputFiles().
  std::string SummaryFile;
  std::string SignatureFile;
  std::string ExtraConstraintsFile;
  std::string MergeEvalDir;
  // 外部真值表（可选）：给无 debug 的 IR 评分时使用。
  std::string MergeEvalOracle;
  std::string EmitPostConstraintStateDir;
  std::string LoadPostConstraintStateDir;
  std::string EmitMergeListPath;
  // 交互式命名输入/输出。NameBindingsFile 由根语义配置或 --names 指定；
  // EmitTypeCatalogPath 导出 decl 目录；NamesReportPath 写应用结果。
  std::string NameBindingsFile;
  std::string EmitTypeCatalogPath;
  std::string NamesReportPath;
  bool UseMergeList = false;
  bool NeedInstantiationKeys = false;
  std::string MergeListPath;
  std::map<std::string, std::vector<ResolvedMergeGroup>>
      MergeGroupsByUnit;
  int TypeRecoveryLevel = 0;
  bool ThrowOnDiagnosticStop = true;
  std::string FailureReason;
  bool LoadedPostConstraintState = false;
  std::shared_ptr<MergePolicyEval> MergeEval;
  bool EnableStructPtrLoadStoreMerge = false;
  // Generic allocator wrappers must become SCC summary boundaries before
  // prepareSCC(), otherwise callers and the wrapper body share one monotype SCC.
  std::set<llvm::Function *> DetectedMallocWrappers;
  // Buffer and generic-context APIs reuse one declaration for unrelated caller
  // types. Mark them polymorphic before SCC partitioning so each callsite gets
  // fresh argument variables instead of sharing one `read::arg1`-style node.
  std::set<llvm::Function *> DetectedPolymorphicBufferFunctions;
  // Set by PolymorphicMarkingPass; when true MLsubRecovery::run does not run
  // the recognition sources again (the pass already did, before the call
  // graph).
  bool PolymorphicMarkingDone = false;
  // Set once the summary/signature override documents and the primitive
  // semantic lattices are registered.
  bool OverridesLoaded = false;
  llvm::json::Value SummaryOverrideDoc = nullptr;
  std::set<llvm::Function *> SummaryOverrideFuncs;
  llvm::json::Value SignatureOverrideDoc = nullptr;
  std::set<llvm::Function *> SignatureOverrideFuncs;
  llvm::json::Value ExtraConstraintsDoc = nullptr;
  std::set<llvm::Function *> ExtraConstraintsFuncs;
  bool WrotePNDiffOverrideWarningHeader = false;
  // std::map<llvm::Function *, binarysub::TypeScheme> PolySchemes;
  SimpleType MemoryType = nullptr;
  SimpleType StorageType = nullptr;
  std::map<std::string, SimpleType> StorageFields;

  // HTypeContext for type building
  std::shared_ptr<ast::HTypeContext> HCtx;

  std::function<bool(llvm::Function *)> isPolymorphic = [](llvm::Function *F) {
    if (auto Env = std::getenv("NOTDEC_DEFAULT_POLY")) {
      if (std::strcmp(Env, "1") == 0) {
        return true;
      }
    }
    return false;
  };

  // Per-(callee, position) call-site type evidence for the polymorphic
  // candidate report.  A position whose callers show more than one pointee
  // shape is a candidate for marking.  Diagnostic only: nothing reads it back
  // into the solver.
  struct PolyCallEvidence {
    std::set<std::string> Shapes;
    std::size_t Calls = 0;
  };
  std::map<std::pair<const llvm::Function *, int>, PolyCallEvidence>
      PolyCallEvidenceByPosition;

public:
  struct OverrideTypeRecipe {
    SimpleType Root = nullptr;
    std::vector<std::pair<SimpleType, SimpleType>> Constraints;
  };

  struct OverrideBuildContext {
    ConstraintsGenerator &Generator;
    llvm::Function &Func;
    std::map<int64_t, SimpleType> Vars;
    std::map<int64_t, std::uint32_t> VarBitWidths;
  };

  MLsubRecovery(llvm::Module &Mod, llvm::ModuleAnalysisManager &MAM)
      : Mod(Mod), MAM(MAM) {}

  void setSemanticInputFiles(std::string Summary, std::string Signature,
                             std::string ExtraConstraints, std::string PolyFuncs,
                             bool PolyFuncsEnabled, std::string PNDiffPolicy) {
    SummaryFile = std::move(Summary);
    SignatureFile = std::move(Signature);
    ExtraConstraintsFile = std::move(ExtraConstraints);
    setPolyFuncsOverride(std::move(PolyFuncs), PolyFuncsEnabled);
    setPNDiffPolicyOverride(std::move(PNDiffPolicy));
  }
  void setMergeEvalDir(std::string Dir) { MergeEvalDir = std::move(Dir); }
  void setMergeEvalOracle(std::string Path) {
    MergeEvalOracle = std::move(Path);
  }
  void setNameBindingFiles(std::string Bindings, std::string EmitCatalog,
                           std::string Report) {
    NameBindingsFile = std::move(Bindings);
    EmitTypeCatalogPath = std::move(EmitCatalog);
    NamesReportPath = std::move(Report);
  }
  void setEmitMergeListPath(std::string Path) {
    EmitMergeListPath = std::move(Path);
  }
  void setMergeListMode(std::string Path) {
    UseMergeList = true;
    MergeListPath = std::move(Path);
  }
  void setPostConstraintCheckpointDirectories(std::string EmitDir,
                                              std::string LoadDir) {
    EmitPostConstraintStateDir = std::move(EmitDir);
    LoadPostConstraintStateDir = std::move(LoadDir);
  }
  void setTypeRecoveryLevel(int Level) { TypeRecoveryLevel = Level; }
  void setThrowOnDiagnosticStop(bool Throw) {
    ThrowOnDiagnosticStop = Throw;
  }
  bool failed() const { return !FailureReason.empty(); }
  const std::string &failureReason() const { return FailureReason; }
  const llvm::Module &getCheckpointModule() const { return Mod; }
  llvm::StringRef getCheckpointDataLayout() const { return data_layout; }
  unsigned getCheckpointPointerSize() const { return PointerSize; }
  int getCheckpointTypeRecoveryLevel() const { return TypeRecoveryLevel; }
  bool getCheckpointStructMergeEnabled() const {
    return EnableStructPtrLoadStoreMerge;
  }
  const llvm::json::Value &getCheckpointSummaryDoc() const {
    return SummaryOverrideDoc;
  }
  const llvm::json::Value &getCheckpointSignatureDoc() const {
    return SignatureOverrideDoc;
  }
  const llvm::json::Value &getCheckpointExtraConstraintsDoc() const {
    return ExtraConstraintsDoc;
  }
  // The level hook (isPolymorphic) is private; the marking pass reports it.
  bool isLevelPolymorphic(llvm::Function *F) const { return isPolymorphic(F); }
  // The argument position a call to F returns, from the import semantics
  // (builtin copy table, NOTDEC_RET_ALIAS_OF_ARG, NOTDEC_POLY_FUNCS
  // ret_alias_of_arg).  nullopt means F is not known to return an argument --
  // read/write return a count, allocators return fresh memory.  The marking
  // pass uses this instead of inferring "returns an argument" from the call
  // shape.
  std::optional<unsigned int> retAliasArgOf(const llvm::Function &F) const;
  bool isPolymorphicMarkingDone() const { return PolymorphicMarkingDone; }
  void setPolymorphicMarkingDone(bool Value = true) {
    PolymorphicMarkingDone = Value;
  }
  const std::set<llvm::Function *> &getCheckpointMallocWrappers() const {
    return DetectedMallocWrappers;
  }
  const std::set<llvm::Function *> &
  getCheckpointPolymorphicBufferFunctions() const {
    return DetectedPolymorphicBufferFunctions;
  }
  void setMergeStructPtrLoadStore(bool Enable) {
    EnableStructPtrLoadStoreMerge = Enable;
  }
  void run();
  void runImpl();
  void loadSummaryFile(llvm::Module &M, const char *path,
                       bool StrictValidation = true);
  void loadSignatureFile(llvm::Module &M, const char *path,
                         bool StrictValidation = true);
  void validateExtraConstraintsFile(llvm::Module &M, const char *Path,
                                    llvm::StringRef ModuleSHA256Hex);
  void emitTRInputArtifacts(llvm::Module &M, llvm::StringRef OutputPath);
  void loadOverridesAndPrimitives(llvm::Module &M);
  void detectMallocWrappers(llvm::Module &M);
  void markBuiltinPolymorphicBufferFunctions(llvm::Module &M);
  const llvm::json::Value *getExtraConstraintsSpec(
      const llvm::Function &Func) const;
  const llvm::json::Value *getSummaryOverrideSpec(
      const llvm::Function &Func) const;
  bool isSummaryOverridePolymorphic(const llvm::Function &Func) const;
  bool isOpaqueBody(const llvm::Function &Func) const;
  const llvm::json::Value *getSignatureOverrideSpec(
      const llvm::Function &Func) const;
  OverrideTypeRecipe buildOverrideType(const llvm::json::Value &Expr,
                                       OverrideBuildContext &Ctx,
                                       llvm::StringRef Path,
                                       bool AllowNull = false);
  void applyOverrideRecipe(ConstraintsGenerator &G,
                           const OverrideTypeRecipe &Recipe);
  void applySummaryOverride(ConstraintsGenerator &G, llvm::Function &Func,
                            const llvm::json::Value &Spec);
  void applyUpperBoundSignatureOverride(ConstraintsGenerator &G,
                                        llvm::Function &Func,
                                        const llvm::json::Value &Spec);
  void applyExtraConstraints(ConstraintsGenerator &G, llvm::Function &Func,
                             const llvm::json::Value &Spec);
  // 形成单独分析的SCC群。（按需复制多态函数）
  void prepareSCC(llvm::CallGraph &CG);
  void loadMergeList();
  void bottomUpPhase();
  void recordPolyCallEvidence(llvm::Function &Target,
                              const binarysub::SimpleType &ActualFunc);
  void writePolyCallEvidenceReport() const;
  // Reserved for a future caller-to-callee constraint propagation pass. The
  // current MLsub pipeline has no top-down graph mutation yet, so this phase
  // intentionally remains an explicit no-op between bottom-up generation and
  // CompactType/HType solving.
  void topDownConstraintPhase();
  void savePostConstraintState(llvm::StringRef Directory,
                               llvm::StringRef ModuleSHA256Hex);
  void loadPostConstraintState(llvm::StringRef Directory,
                               llvm::StringRef ModuleSHA256Hex);
  // Solve the completed SimpleType graph and lower each SCC result to HType.
  void solveAndLowerTypes();

  using Result = ::notdec::llvm2c::HTypeResult;
  std::unique_ptr<Result> ResultVal;
  std::vector<EVMStoreEvidence> EVMStores;
  std::unique_ptr<Result> &getResult(llvm::Module &M1,
                                     llvm::ModuleAnalysisManager &MAM) {
    if (ResultVal == nullptr) {
      genASTTypes(M1);
    }
    return ResultVal;
  }
  llvm::ArrayRef<EVMStoreEvidence> getEVMStoreEvidence() const {
    return EVMStores;
  }
  void genASTTypes(llvm::Module &M);
};

struct MLsubRecoveryMain : llvm::PassInfoMixin<MLsubRecoveryMain> {

  MLsubRecovery &TR;
  MLsubRecoveryMain(MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M,
                              llvm::ModuleAnalysisManager &MAM) {
    TR.run();
    return llvm::PreservedAnalyses::all();
  }
};

// Currently only break stack.
struct MLsubRecoveryOpt : llvm::PassInfoMixin<MLsubRecoveryOpt> {

  MLsubRecovery &TR;
  MLsubRecoveryOpt(MLsubRecovery &TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M,
                              llvm::ModuleAnalysisManager &MAM) {
    assert(false && "TODO");
  }
};

} // namespace notdec::mlsub

#endif
