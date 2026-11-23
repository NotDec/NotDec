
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

// Summary/signature 覆盖与内建语义：覆盖文档的 spec 查询、C 库家族的
// builtin import semantics 表、pointer/ret-alias 注解，以及覆盖的构建与应用
// （buildOverrideType / applySummaryOverride / applyUpperBoundSignatureOverride /
// applyExtraConstraints）。
//
// 从 MLsubRecovery.cpp 拆出来的：内部的匿名命名空间辅助只在本 TU 使用。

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

} // namespace notdec::mlsub
