#ifndef _NOTDEC_MLSUB_INTERNAL_H_
#define _NOTDEC_MLSUB_INTERNAL_H_

// Declarations shared by the translation units that implement one MLsub
// recovery run.  The helpers here used to be file-local in the single
// MLsubGenerator.cpp; the implementation is now split by responsibility
// (see logs/20261123-03-mlsub-monolith-split-plan.md for the mapping):
//   - MLsubTiming.cpp: phase timing and CPU/RSS statistics.
//   - MLsubSemanticInputs.cpp / MLsubOverrides.cpp / MLsubPolicyConfig.cpp:
//     semantic documents, summary/signature overrides, poly/PNDiff policy files.
//   - PNDiffSupport.cpp / MLsubIRHelpers.cpp: PNDiff/GEP and IR value helpers.
//   - ConstraintsGenerator*.cpp: per-SCC constraint generation and the merge
//     policies (call-slot, struct-slot, field, merge scope, merge list).
//   - MLsubRecovery.cpp / MLsubBottomUp.cpp / MLsubGenTypes.cpp /
//     MLsubPrepareSCC.cpp: the recovery driver.
//   - MLsubVisitor*.cpp: IR visitor, EVM runtime and storage semantics.
//   - MLsubReports.cpp: workdir report writers.
// Everything in this header is internal to the type-recovery library; it is not
// a public API and may change with the implementation.

#include <chrono>
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/User.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/JSON.h>

#include "TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "binarysub/DSUMap.h"
#include "TypeRecovery/mlsub/EVMStoreEvidence.h"
#include "TypeRecovery/mlsub/MLsubRecovery.h"
#include "TypeRecovery/mlsub/PolymorphicPositions.h"
#include "TypeRecovery/mlsub/Types.h"
#include "binarysub/binarysub-core.h"
#include "notdec-backends/Core/ExtValuePtr.h"

namespace notdec::mlsub {

// 用户输入错误的统一出口（打印后 exit(1)，不 dump core）。定义在
// PNDiffSupport.cpp，语义输入加载与覆盖校验共用。
[[noreturn]] void failExtraConstraints(llvm::StringRef Path,
                                       llvm::StringRef Message);
[[noreturn]] void failPolyPolicy(llvm::StringRef Path, llvm::StringRef Message);
[[noreturn]] void failPNDiffPolicy(llvm::StringRef Path,
                                   llvm::StringRef Message);

// 事件日志/合并策略共用的小工具：从 ExtValuePtr 取所属函数、事件 owner 名字、
// 判断外部值是否是带类型的指针。定义在 ConstraintsGeneratorSupport.cpp。
llvm::Function *getFunctionFromLLVMValue(llvm::Value *Value);
llvm::Function *extValueFunctionFree(const ExtValuePtr &Val);
std::string resolveEventOwner(const binarysub::SimpleType &Ty);
bool hasTypedPointerExternalValue(const ExtValuePtr &Val);
// 稳定标签渲染：把 ExtValuePtr 渲染成值标签（可选缓存）；报告写出和 trace
// 入口共用，定义在 MLsubReports.cpp。
std::string formatExtValueMappingLabel(ExtValuePtr Value,
                                       ExtValueLabelCache *Cache = nullptr);
std::string formatExtValueList(const std::set<ExtValuePtr> &Values,
                               ExtValueLabelCache *Cache);


using GenTypesClock = std::chrono::steady_clock;

// Per-function polymorphism policy (NOTDEC_POLY_POLICY / function type
// overrides).  Parsed once per process; the recovery driver only reads it.
struct PolyPolicyConfig {
  std::set<std::string> PolyFuncs;
  std::map<std::string, unsigned int> LevelOverrides;
  // Partial parameter polymorphism: which positions of a polymorphic function
  // stay monomorphic (shared across call sites).  Populated from the policy
  // field "monomorphic_positions" as {name: "args=0,2;ret=1"}.
  std::map<std::string, PolymorphicPositionSpec> MonomorphicPositions;
  // Positive form of the same annotation: only these positions are generalized
  // per call site; every other argument/return stays shared.  Converted to the
  // negative MonomorphicPositions spec once the LLVM signature (arity) is
  // known, so it uses the same solver path.
  std::map<std::string, PolymorphicPositionSpec> PolymorphicPositions;
  // Import semantics: "ret_alias_of_arg": {"memcpy": 0} means the value a call
  // returns IS the object passed as argument 0 (memcpy/memmove return dest).
  // Needed when the callee has no body: a real body encodes the same fact by
  // returning the result of the import call that receives argument k.
  std::map<std::string, unsigned int> RetAliasOfArg;
  // Import semantics continued: which arguments are pointers to caller-owned
  // objects, and whether the return value is a fresh pointer.  Declarations have
  // no body, so these are the only source of "used as a pointer" evidence.
  std::map<std::string, std::set<unsigned int>> PointerArgs;
  std::set<std::string> PointerRet;
  // Unified policy document (version 2): per-function PNDiff specs, kept in the
  // summary-override shape ({"pndiff": [...]}) so the existing application path
  // is reused unchanged.
  std::map<std::string, llvm::json::Value> PndiffSpecs;
  // "arg_alias": [[0,1]] -- the two argument positions denote objects of the
  // same type (copies).
  std::map<std::string, std::vector<std::pair<unsigned int, unsigned int>>>
      ArgAliases;
};

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

// Workdir file names are shared by the report writers (MLsubSupport.cpp) and
// the recovery driver that decides which reports to emit.
inline constexpr llvm::StringLiteral kValueTypesFile("ValueTypes.txt");
inline constexpr llvm::StringLiteral kVarOriginsFile("VarOrigins.txt");
inline constexpr llvm::StringLiteral kValueHTypesFile("ValueHTypes.txt");
inline constexpr llvm::StringLiteral kImportantHTypesFile("ImportantHTypes.txt");
inline constexpr llvm::StringLiteral kSelectableValuesFile("SelectableValues.txt");
inline constexpr llvm::StringLiteral kPNDiffWarnFile("PNDiff.warn.txt");
inline constexpr llvm::StringLiteral kMLsubInputIRFile("02-mlsub-input.ll");
inline constexpr llvm::StringLiteral kMLsubInputAnchorFile(
    "02-mlsub-input.anchor.json");
inline constexpr llvm::StringLiteral kPNDiffAnnotatedFile("03-pndiff-final.ll");
inline constexpr llvm::StringLiteral kBinarysubTraceFile("binarysub-trace.log");
inline constexpr llvm::StringLiteral kBinarysubTraceEnv("NOTDEC_TEXT_LOG");
inline constexpr llvm::StringLiteral kMallocWrappersFile("MallocWrappers.txt");
inline constexpr llvm::StringLiteral kPolymorphicBufferFunctionsFile(
    "PolymorphicBufferFunctions.txt");
inline constexpr llvm::StringLiteral kCallSlotMergeDecisionsFile(
    "CallSlotMergeDecisions.txt");
inline constexpr llvm::StringLiteral kLocalSubtypeMergeStatsFile(
    "LocalSubtypeMergeStats.txt");
inline constexpr llvm::StringLiteral kDefaultMLsubBuiltinSummaryOverridePath(
    NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH);

// Bottom-up is serialized, but diagnostics state lives outside the generator so
// enabling it cannot perturb the generator layout; thread-local keeps it
// independent if SCC processing is parallelized later.
extern thread_local BottomUpTiming *ActiveBottomUpTimingContext;
extern thread_local bool ActiveBottomUpPostSummaryContext;

struct ProcessCpuSnapshot {
  std::uint64_t TotalUs = 0;
  bool Available = false;
};

struct BottomUpPhaseStart {
  GenTypesClock::time_point Wall;
  ProcessCpuSnapshot Cpu;
};

struct ResolvedPNDiffTarget {
  ExtValuePtr Value;
  std::string Key;
};

struct ResolvedConstraintTarget {
  ExtValuePtr Value;
  std::string Key;
};

bool isEVMModule(const llvm::Module &M);

bool envFlagEnabled(llvm::StringRef Name);
bool callSlotDecisionLoggingEnabled();
bool isBuiltinPolymorphicBufferFunctionName(llvm::StringRef Name);
PolyPolicyConfig loadPolyPolicyConfig();

// Process-wide semantic-input overrides.  The root JSON document is a
// per-process configuration, and several generators/marking passes each load
// the same documents; overriding the two path lookups here avoids threading a
// new parameter through every call site while keeping the old env paths as the
// fallback.
void setPolyFuncsOverride(std::string Path, bool Enabled);
void setPNDiffPolicyOverride(std::string Path);
PNDiffPolicyConfig loadPNDiffPolicyConfig();

ProcessCpuSnapshot currentProcessCpuTime();
long currentResidentRssKb();
GenTypesPhaseTiming finishGenTypesPhase(GenTypesClock::time_point WallStart,
                                       const ProcessCpuSnapshot &CpuStart);
void addGenTypesTiming(GenTypesTiming &Total, const GenTypesTiming &Current);
void printGenTypesTimingFields(const GenTypesPhaseTiming &Timing);

BottomUpPhaseStart startBottomUpPhase(bool Enabled);
BottomUpPhaseTiming
finishBottomUpPhase(const BottomUpPhaseStart &Start,
                    const binarysub::ConstraintSolverStats &Stats, bool Enabled);
void recordBottomUpSubphase(BottomUpTiming *Timing, BottomUpSubstage Stage,
                            const BottomUpPhaseStart &Start,
                            std::uint64_t WorkItems, bool PostSummary);
void addBottomUpTiming(BottomUpTiming &Total, const BottomUpTiming &Current);
void printBottomUpTimingFields(const BottomUpPhaseTiming &Timing);
void printBottomUpSubphaseTimingFields(const BottomUpSubphaseTiming &Timing);
bool hasBottomUpSubphaseTiming(const BottomUpSubphaseTiming &Timing);

// Override / extra-constraint document loading.
void writeMLsubInputAnchor(const llvm::Module &M, llvm::StringRef AnchorPath,
                           llvm::StringRef ModuleSHA256Hex);
void writeTRInputModule(llvm::Module &M, llvm::StringRef OutputPath);
void writeSelectableValues(const llvm::Module &M, llvm::StringRef Path);
bool hasFunctionTypeOverride(const llvm::json::Object &Spec,
                             llvm::StringRef FuncPath,
                             bool RequireFunctionType);
bool isSummaryConstraintTargetOperand(const llvm::json::Value &Value);
ResolvedConstraintTarget
resolveSummaryConstraintTarget(const llvm::json::Object &Obj,
                               llvm::Function &Func, llvm::StringRef Path);
void appendOverrideConstraints(
    notdec::mlsub::MLsubRecovery::OverrideTypeRecipe &Into,
    const notdec::mlsub::MLsubRecovery::OverrideTypeRecipe &From);
void applyPNDiffOverrides(ConstraintsGenerator &G, llvm::Function &Func,
                          const llvm::json::Object &Spec,
                          llvm::StringRef FuncPath, bool *WroteHeader);
void applyExtraConstraintPNDiffs(ConstraintsGenerator &G,
                                 llvm::Function &Func,
                                 const llvm::json::Object &Spec,
                                 llvm::StringRef FuncPath, bool *WroteHeader);
void applyExtraConstraintSubtypeActions(MLsubRecovery &Recovery,
                                        ConstraintsGenerator &G,
                                        llvm::Function &Func,
                                        const llvm::json::Object &Spec,
                                        llvm::StringRef FuncPath);
void loadOverrideFileImpl(llvm::Module &M, const char *Path,
                          llvm::json::Value &Doc,
                          std::set<llvm::Function *> &Funcs,
                          bool StrictValidation, bool RequireDefinition);
void validateExtraConstraintsAnchor(const llvm::json::Object &Root,
                                    const llvm::Module &M,
                                    llvm::StringRef ModuleSHA256Hex);
void validateExtraConstraintFunctions(const llvm::json::Object &Root,
                                      llvm::Module &M, llvm::json::Value &Doc,
                                      std::set<llvm::Function *> &Funcs);
int64_t requireInteger(const llvm::json::Object &Obj, llvm::StringRef Key,
                       llvm::StringRef Path);
llvm::StringRef requireString(const llvm::json::Object &Obj,
                              llvm::StringRef Key, llvm::StringRef Path);
const llvm::json::Object &requireObject(const llvm::json::Value &Value,
                                        llvm::StringRef Path);
const llvm::json::Array &requireArray(const llvm::json::Value &Value,
                                      llvm::StringRef Path);
[[noreturn]] void failSignatureOverride(llvm::StringRef Path,
                                        llvm::StringRef Message);
[[noreturn]] void failExtraConstraints(llvm::StringRef Path,
                                       llvm::StringRef Message);
std::string appendJSONPath(llvm::StringRef Base, llvm::StringRef Suffix);
std::string appendJSONIndexPath(llvm::StringRef Base, size_t Index);
const llvm::json::Value *getOverrideSpecImpl(
    const llvm::json::Value &Doc, const std::set<llvm::Function *> &Funcs,
    const llvm::Function &Func);
llvm::json::Value makeEmptyOverrideDoc();
std::string renderModuleToString(const llvm::Module &M);
std::string computeSHA256Hex(llvm::StringRef Content);
binarysub::expected<void, binarysub::Error>
registerBuiltinPrimitiveSemanticLatticesForModule(const llvm::Module &M);

// Import semantics / policy lookups shared with the visitor.
std::vector<std::pair<unsigned int, unsigned int>>
lookupArgAliases(const llvm::Function &F);
std::set<unsigned int> lookupPointerArgs(const llvm::Function &F);
bool lookupPointerRet(const llvm::Function &F);
std::optional<unsigned int> lookupRetAliasOfArg(const llvm::Function &F);
std::optional<int64_t> getPNDiffIntConstantValue(const ExtValuePtr &Val);
std::optional<uint64_t> parseConstantFieldOffset(llvm::StringRef FieldName);
std::optional<OffsetRange>
matchPNDiffOffsetRangeNoNegativeAccess(const ExtValuePtr &Val);
std::optional<int64_t> getSigned64ConstantAddress(const llvm::ConstantInt &CI);
std::string formatPNDiffInstruction(void *Inst);
bool isFunctionPointerTable(const llvm::GlobalVariable &GV);

// Access-capability bookkeeping used by both the visitor and the policies.
binarysub::SimpleType ptrAccessCapability(binarysub::SimpleType To,
                                          unsigned BitSize, bool Store);

// Workdir report writers that need the solved graphs.
void appendDebugValueTypes(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>>
        &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache);
void appendDebugVarOrigins(
    llvm::StringRef DebugDir, llvm::StringRef SCCName,
    DSUMap<ExtValuePtr, SimpleType> &V2N,
    const std::set<ExtValuePtr> &ContraVariantValues,
    const std::map<binarysub::PolarVar, binarysub::UTypePtr> &Res,
    const std::map<std::uint32_t, std::set<ExtValuePtr>>
        &OriginalVariableSources,
    bool SolveMemory, const binarysub::PolarVar &PolMem,
    ExtValueLabelCache *DebugLabelCache,
    const std::vector<std::string> *BoundOriginDescriptions);
void writeCallSlotMergeDecisions(llvm::StringRef Path, const AllGraphs &AG);
void writeLocalSubtypeMergeStats(llvm::StringRef Path, const AllGraphs &AG);
void writePNDiffWarnings(const std::string &Path, AllGraphs &AG,
                         bool PrependBlankLine = false);
void writePNDiffAnnotatedModule(const llvm::Module &M, const std::string &Path,
                                AllGraphs &AG);
std::string formatTypeBuilderRootLabel(ExtValuePtr Value);

// Monomorphic positions are encoded as this sentinel in the position lists.
inline constexpr unsigned kMonomorphicReturnPosition = ~0u;

// Shared matcher used by call-slot and struct-pointer policy code.
SimpleType sharedPositionType(const llvm::Function &F, unsigned Position,
                              const SimpleType &Original, bool IsReturn);
const binarysub::TFunction *findStructuralFunctionType(const SimpleType &Ty,
                                                       unsigned Depth = 0);

// Allocator wrapper detection shared by the recovery driver and the policies.
std::set<const llvm::Function *> &knownAllocatorWrappers();
llvm::CallBase *getGenericMallocWrapperAllocator(llvm::Function &F);

// Aggregate return lowering helper shared with the visitor's call handling.
SimpleType makeAggregateReturnFieldSeed(llvm::Type *Ty, unsigned PointerSize);

// Typed-value lowering shared by the visitor.
bool lowerConstantExprGEPAddress(ConstraintsGenerator &CG, llvm::Value *Ptr,
                                 llvm::User &User, long OpInd,
                                 const llvm::DataLayout &DL);
bool lowerGEPOperatorAsPtrAdd(ConstraintsGenerator &CG,
                              const llvm::GEPOperator &GEP,
                              llvm::User &GEPUser, const llvm::DataLayout &DL,
                              ExtValuePtr Result);

} // namespace notdec::mlsub

#endif
