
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

// 策略文件（NOTDEC_POLY_FUNCS / NOTDEC_PNDIFF_POLICY_OVERRIDE）的开关、
// 文件内全局与两个加载器：解析 JSON 文档并缓存生效配置。
//
// 从 MLsubSemanticInputs.cpp 拆出来的：开关、全局、setter 和加载器是同一份
// 状态，必须放在同一 TU。

// Switch for the external policy input (NOTDEC_POLY_FUNCS): a JSON file that
// promotes individual function names of one binary to polymorphic.  The builtin
// name list below is part of the tool and is always applied (NOTDEC_POLY_NAME_EXCLUDE
// drops single entries); only the hand-curated per-binary policy stays opt-in.
// NOTDEC_POLYMORPHIC_FUNCTIONS=1 enables the policy file.
namespace {
bool gPolyFuncsOverrideSet = false;
bool gPolyFuncsOverrideEnabled = false;
std::string gPolyFuncsOverridePath;
bool gPNDiffOverrideSet = false;
std::string gPNDiffOverridePath;
} // namespace

void setPolyFuncsOverride(std::string Path, bool Enabled) {
  gPolyFuncsOverrideSet = true;
  gPolyFuncsOverrideEnabled = Enabled;
  gPolyFuncsOverridePath = std::move(Path);
}

void setPNDiffPolicyOverride(std::string Path) {
  gPNDiffOverrideSet = true;
  gPNDiffOverridePath = std::move(Path);
}

bool polyPolicyFileEnabled() {
  if (gPolyFuncsOverrideSet) {
    return gPolyFuncsOverrideEnabled;
  }
  static const bool Enabled =
      binarysub::env_flag("NOTDEC_POLYMORPHIC_FUNCTIONS");
  return Enabled;
}

PolyPolicyConfig loadPolyPolicyConfig() {
  PolyPolicyConfig Config;
  const char *PolicyFile = nullptr;
  if (gPolyFuncsOverrideSet) {
    PolicyFile = gPolyFuncsOverridePath.empty()
                     ? nullptr
                     : gPolyFuncsOverridePath.c_str();
  } else {
    PolicyFile = std::getenv("NOTDEC_POLY_FUNCS");
  }
  if (PolicyFile == nullptr || std::strlen(PolicyFile) == 0) {
    return Config;
  }
  if (!polyPolicyFileEnabled()) {
    // The accessor is queried once per function and per SCC decision, so warn
    // only once instead of once per query.
    static bool WarnedOnce = false;
    if (!WarnedOnce) {
      WarnedOnce = true;
      llvm::errs() << "Info: ignoring NOTDEC_POLY_FUNCS=" << PolicyFile
                   << " (the per-binary policy input is opt-in; set "
                      "NOTDEC_POLYMORPHIC_FUNCTIONS=1 to enable)\n";
    }
    return Config;
  }

  auto Content = readFileToString(PolicyFile);
  auto ValE = json::parse(Content);
  if (!ValE) {
    failPolyPolicy(PolicyFile, "JSON parse failed");
  }

  auto *Obj = ValE->getAsObject();
  if (Obj == nullptr) {
    failPolyPolicy(PolicyFile, "expected top-level object");
  }

  // Unified documents (version 2) list the polymorphic functions inside the
  // per-function "functions" object ("polymorphic": true) instead of the legacy
  // "poly_funcs" array, so that array is only required in the legacy shape.
  const bool IsUnifiedDoc = Obj->getObject("functions") != nullptr;
  auto *PolyArray = Obj->getArray("poly_funcs");
  // Unified documents derive the polymorphic set from the per-function
  // "polymorphic" flags; materialize it into a local array so the legacy loop
  // below stays untouched.
  llvm::json::Array UnifiedPoly;
  if (IsUnifiedDoc && PolyArray == nullptr) {
    if (auto *FuncsObj = Obj->getObject("functions")) {
      for (const auto &Ent : *FuncsObj) {
        const auto *Spec = Ent.second.getAsObject();
        if (Spec != nullptr && Spec->getBoolean("polymorphic").value_or(true)) {
          UnifiedPoly.emplace_back(Ent.first.str());
        }
      }
    }
    PolyArray = &UnifiedPoly;
  }
  if (PolyArray == nullptr && !IsUnifiedDoc) {
    failPolyPolicy(PolicyFile, "missing array field 'poly_funcs'");
  }
  for (size_t Index = 0; Index < PolyArray->size(); ++Index) {
    auto Name = (*PolyArray)[Index].getAsString();
    if (!Name) {
      failPolyPolicy(appendJSONIndexPath("poly_funcs", Index),
                     "expected string");
    }
    Config.PolyFuncs.insert(Name->str());
  }

  auto ParsePositionSpec = [&](const llvm::json::Value &Value,
                               llvm::StringRef Field,
                               llvm::StringRef Name)
      -> std::optional<PolymorphicPositionSpec> {
    if (auto Text = Value.getAsString()) {
      return PolymorphicPositionSpec::parse(*Text);
    }
    const auto *SpecObj = Value.getAsObject();
    if (SpecObj == nullptr) {
      return std::nullopt;
    }
    PolymorphicPositionSpec Parsed;
    if (auto *Args = SpecObj->getArray("args")) {
      for (size_t Index = 0; Index < Args->size(); ++Index) {
        auto Arg = (*Args)[Index].getAsInteger();
        if (!Arg || *Arg < 0) {
          failPolyPolicy(appendJSONPath(Field, Name),
                         "expected a non-negative argument index");
        }
        Parsed.MonomorphicArgs.push_back(static_cast<unsigned>(*Arg));
      }
    }
    if (auto Ret = SpecObj->getBoolean("return")) {
      Parsed.MonomorphicReturn = *Ret;
    }
    return Parsed;
  };

  if (auto *MonoObj = Obj->getObject("monomorphic_positions")) {
    for (auto &Ent : *MonoObj) {
      std::optional<PolymorphicPositionSpec> Spec;
      if (auto Text = Ent.second.getAsString()) {
        Spec = PolymorphicPositionSpec::parse(*Text);
      } else if (auto *SpecObj = Ent.second.getAsObject()) {
        PolymorphicPositionSpec Parsed;
        if (auto *Args = SpecObj->getArray("args")) {
          for (size_t Index = 0; Index < Args->size(); ++Index) {
            auto Value = (*Args)[Index].getAsInteger();
            if (!Value || *Value < 0) {
              failPolyPolicy(appendJSONPath("monomorphic_positions", Ent.first.str()),
                             "expected a non-negative argument index");
            }
            Parsed.MonomorphicArgs.push_back(static_cast<unsigned>(*Value));
          }
        }
        if (auto Ret = SpecObj->getBoolean("return")) {
          Parsed.MonomorphicReturn = *Ret;
        }
        Spec = Parsed;
      }
      if (!Spec) {
        failPolyPolicy(appendJSONPath("monomorphic_positions", Ent.first.str()),
                       "expected an object {args:[...], return:bool} or a "
                       "string such as args=0,2;ret=1");
      }
      Config.MonomorphicPositions[Ent.first.str()] = *Spec;
    }
  }

  if (auto *PolyObj = Obj->getObject("polymorphic_positions")) {
    for (auto &Ent : *PolyObj) {
      auto Spec = ParsePositionSpec(Ent.second, "polymorphic_positions",
                                    Ent.first.str());
      if (!Spec) {
        failPolyPolicy(
            appendJSONPath("polymorphic_positions", Ent.first.str()),
            "expected an object {args:[...], return:bool} or a string such "
            "as args=0,2;ret=1");
      }
      Config.PolymorphicPositions[Ent.first.str()] = *Spec;
    }
  }

  // Unified policy document (version 2): "functions" keyed by IR name, each
  // entry carrying polymorphic / monomorphic_positions / import_semantics /
  // pndiff / level_override.  The legacy forms above stay supported, so old
  // policy files keep working.
  if (auto *FuncsObj = Obj->getObject("functions")) {
    for (const auto &Ent : *FuncsObj) {
      const std::string Name = Ent.first.str();
      const auto *Spec = Ent.second.getAsObject();
      if (Spec == nullptr) {
        continue;
      }
      if (Spec->getBoolean("polymorphic").value_or(true)) {
        Config.PolyFuncs.insert(Name);
      }
      if (auto *Mono = Spec->getObject("monomorphic_positions")) {
        PolymorphicPositionSpec Parsed;
        if (const auto *Args = Mono->getArray("args")) {
          for (const auto &Arg : *Args) {
            if (auto Index = Arg.getAsInteger(); Index && *Index >= 0) {
              Parsed.MonomorphicArgs.push_back(
                  static_cast<unsigned>(*Index));
            }
          }
        }
        if (Mono->getBoolean("ret").value_or(false)) {
          Parsed.MonomorphicReturn = true;
        }
        if (!Parsed.empty()) {
          Config.MonomorphicPositions[Name] = Parsed;
        }
      }
      if (const auto *Poly = Spec->getObject("polymorphic_positions")) {
        llvm::json::Object PolyCopy = *Poly;
        const llvm::json::Value PolyValue(std::move(PolyCopy));
        if (auto Parsed = ParsePositionSpec(PolyValue, "polymorphic_positions",
                                            Name)) {
          Config.PolymorphicPositions[Name] = *Parsed;
        }
      } else if (auto Text = Spec->getString("polymorphic_positions")) {
        if (auto Parsed = PolymorphicPositionSpec::parse(*Text)) {
          Config.PolymorphicPositions[Name] = *Parsed;
        }
      }
      if (auto *Sem = Spec->getObject("import_semantics")) {
        if (const auto *PtrArgs = Sem->getArray("pointer_args")) {
          for (const auto &Arg : *PtrArgs) {
            if (auto Index = Arg.getAsInteger(); Index && *Index >= 0) {
              Config.PointerArgs[Name].insert(static_cast<unsigned>(*Index));
            }
          }
        }
        if (Sem->getBoolean("pointer_ret").value_or(false)) {
          Config.PointerRet.insert(Name);
        }
        if (auto Alias = Sem->getInteger("ret_alias_of_arg");
            Alias && *Alias >= 0) {
          Config.RetAliasOfArg[Name] = static_cast<unsigned>(*Alias);
        }
        if (const auto *ArgAlias = Sem->getArray("arg_alias")) {
          for (const auto &Pair : *ArgAlias) {
            const auto *Arr = Pair.getAsArray();
            if (Arr == nullptr || Arr->size() != 2) {
              continue;
            }
            auto L = (*Arr)[0].getAsInteger();
            auto R = (*Arr)[1].getAsInteger();
            if (L && R && *L >= 0 && *R >= 0) {
              Config.ArgAliases[Name].emplace_back(
                  static_cast<unsigned>(*L), static_cast<unsigned>(*R));
            }
          }
        }
      }
      if (auto Level = Spec->getInteger("level_override"); Level && *Level >= 0) {
        Config.LevelOverrides[Name] = static_cast<unsigned>(*Level);
      }
      // The v2 function entry already carries "pndiff" at its top level, which
      // is exactly the shape the summary-override consumer expects, so hand the
      // entry itself over (no synthesis needed).
      if (Spec->getArray("pndiff") != nullptr) {
        Config.PndiffSpecs.insert(std::make_pair(Name, Ent.second));
      }
    }
  }
  if (auto *SemObj = Obj->getObject("import_semantics")) {
    for (const auto &Ent : *SemObj) {
      const auto *Spec = Ent.second.getAsObject();
      if (Spec == nullptr) {
        failPolyPolicy(appendJSONPath("import_semantics", Ent.first.str()),
                       "expected an object");
      }
      if (auto Alias = Spec->getInteger("ret_alias_of_arg")) {
        Config.RetAliasOfArg[Ent.first.str()] =
            static_cast<unsigned int>(Alias.value());
      }
      if (const auto *PtrArgs = Spec->getArray("pointer_args")) {
        for (const auto &Arg : *PtrArgs) {
          if (auto Index = Arg.getAsInteger()) {
            Config.PointerArgs[Ent.first.str()].insert(
                static_cast<unsigned int>(*Index));
          }
        }
      }
      if (Spec->getBoolean("pointer_ret").value_or(false)) {
        Config.PointerRet.insert(Ent.first.str());
      }
    }
  }
  if (auto *AliasObj = Obj->getObject("ret_alias_of_arg")) {
    for (const auto &Ent : *AliasObj) {
      auto Index = Ent.second.getAsInteger();
      if (!Index || *Index < 0) {
        failPolyPolicy(appendJSONPath("ret_alias_of_arg", Ent.first.str()),
                       "expected a non-negative argument index");
      }
      Config.RetAliasOfArg[Ent.first.str()] =
          static_cast<unsigned int>(*Index);
    }
  }
  if (auto *LevelObj = Obj->getObject("level_override")) {
    for (auto &Ent : *LevelObj) {
      auto Level = Ent.second.getAsInteger();
      if (!Level || *Level < 0) {
        failPolyPolicy(appendJSONPath("level_override", Ent.first),
                       "expected non-negative integer");
      }
      Config.LevelOverrides[Ent.first.str()] =
          static_cast<unsigned int>(*Level);
    }
  }

  return Config;
}

PNDiffPolicyConfig loadPNDiffPolicyConfig() {
  PNDiffPolicyConfig Config;
  const char *PolicyFile = nullptr;
  if (gPNDiffOverrideSet) {
    PolicyFile = gPNDiffOverridePath.empty()
                     ? nullptr
                     : gPNDiffOverridePath.c_str();
  } else {
    PolicyFile = std::getenv("NOTDEC_PNDIFF_POLICY_OVERRIDE");
  }
  if (PolicyFile == nullptr || std::strlen(PolicyFile) == 0) {
    return Config;
  }

  auto Parsed = llvm::json::parse(readFileToString(PolicyFile));
  if (!Parsed) {
    failPNDiffPolicy(PolicyFile, "JSON parse failed");
  }

  auto *Obj = Parsed->getAsObject();
  if (Obj == nullptr) {
    failPNDiffPolicy(PolicyFile, "expected top-level object");
  }

  if (auto Version = Obj->getInteger("version")) {
    if (*Version != 1) {
      failPNDiffPolicy(PolicyFile, "unsupported version");
    }
  }

  if (auto *IntConstantPolicy = Obj->getObject("int_constant_policy")) {
    if (auto Threshold =
            IntConstantPolicy->getInteger("non_pointer_abs_lt")) {
      Config.nonPointerAbsLt = *Threshold;
    }
    if (auto ExcludeZero = IntConstantPolicy->getBoolean("exclude_zero")) {
      Config.excludeZero = *ExcludeZero;
    }
  }

  return Config;
}

} // namespace notdec::mlsub
