// Merge audit/scope switches and their helpers, shared by the generator and
// the merge-policy translation unit.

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

#include "ConstraintsGeneratorInternal.h"

namespace notdec::mlsub {

llvm::Function *getFunctionFromLLVMValue(llvm::Value *Value) {
  if (auto *Inst = llvm::dyn_cast_or_null<llvm::Instruction>(Value)) {
    return Inst->getFunction();
  }
  if (auto *Arg = llvm::dyn_cast_or_null<llvm::Argument>(Value)) {
    return Arg->getParent();
  }
  if (auto *BB = llvm::dyn_cast_or_null<llvm::BasicBlock>(Value)) {
    return BB->getParent();
  }
  return nullptr;
}

llvm::Function *extValueFunctionFree(const ExtValuePtr &Val) {
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    return getFunctionFromLLVMValue(*V);
  }
  if (auto *Ret = std::get_if<ReturnValue>(&Val)) {
    return Ret->Func;
  }
  if (auto *C = std::get_if<UConstant>(&Val)) {
    return getFunctionFromLLVMValue(C->User);
  }
  if (auto *Stack = std::get_if<StackObject>(&Val)) {
    return Stack->Allocator != nullptr ? Stack->Allocator->getFunction()
                                       : nullptr;
  }
  return nullptr;
}

// Owner name for the event log's func= filter: the variable's external handle
// carries the IR value, so this does not need a generator instance.
std::string resolveEventOwner(const SimpleType &Ty) {
  auto Root = binarysub::resolve_variable(Ty);
  auto *Var = Root ? Root->getAsVariableState() : nullptr;
  if (Var == nullptr || Var->externalHandle == nullptr) {
    return {};
  }
  const auto &Val = *static_cast<const ExtValuePtr *>(Var->externalHandle);
  if (auto *Function = extValueFunctionFree(Val)) {
    return Function->getName().str();
  }
  return {};
}

bool hasTypedPointerExternalValue(const ExtValuePtr &Val) {
  llvm::Type *Ty = nullptr;
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    Ty = *V == nullptr ? nullptr : (*V)->getType();
  } else if (auto *Ret = std::get_if<ReturnValue>(&Val)) {
    Ty = Ret->Func == nullptr ? nullptr : Ret->Func->getReturnType();
  } else if (auto *Stack = std::get_if<StackObject>(&Val)) {
    Ty = Stack->Allocator == nullptr ? nullptr : Stack->Allocator->getType();
  } else if (auto *Heap = std::get_if<HeapObject>(&Val)) {
    Ty = Heap->Allocator == nullptr ? nullptr : Heap->Allocator->getType();
  }
  return Ty != nullptr && (Ty->isPointerTy() || Ty->isFunctionTy());
}

namespace cg_detail {

MergeAuditMode parseMergeAuditMode() {
  const char *Value = std::getenv("NOTDEC_MERGE_AUDIT");
  if (Value == nullptr) {
    return MergeAuditMode::Off;
  }
  const std::string Mode(Value);
  if (Mode.empty() || Mode == "0" || Mode == "off") {
    return MergeAuditMode::Off;
  }
  if (Mode == "eventlog") {
    if (!binarysub::env_flag("NOTDEC_EVENT_LOG")) {
      llvm::errs() << "Warning: NOTDEC_MERGE_AUDIT=eventlog needs "
                      "NOTDEC_EVENT_LOG=<path>; falling back to stderr.\n";
      return MergeAuditMode::Stderr;
    }
    return MergeAuditMode::EventLog;
  }
  if (Mode == "both") {
    return MergeAuditMode::Both;
  }
  return MergeAuditMode::Stderr;
}

MergeAuditMode mergeAuditMode() {
  static const MergeAuditMode Mode = parseMergeAuditMode();
  return Mode;
}

// ---- Per-function merge-policy scope (NOTDEC_MERGE_SCOPE_*) --------------
// Parsed once per process.  See diagEnabled() in ConstraintsGenerator.h and log
// 176 §5.1 (function axis) / log 187.

unsigned mergeScopePolicyBit(ConstraintsGenerator::MergeScopePolicy Policy) {
  return 1u << static_cast<unsigned>(Policy);
}

// Shell-style glob with '*' and '?'; no character classes.
bool globMatch(llvm::StringRef Pattern, llvm::StringRef Name) {
  std::size_t P = 0;
  std::size_t N = 0;
  std::size_t Star = llvm::StringRef::npos;
  std::size_t Mark = 0;
  while (N < Name.size()) {
    if (P < Pattern.size() &&
        (Pattern[P] == '?' || Pattern[P] == Name[N])) {
      ++P;
      ++N;
    } else if (P < Pattern.size() && Pattern[P] == '*') {
      Star = P++;
      Mark = N;
    } else if (Star != llvm::StringRef::npos) {
      P = Star + 1;
      N = ++Mark;
    } else {
      return false;
    }
  }
  while (P < Pattern.size() && Pattern[P] == '*') {
    ++P;
  }
  return P == Pattern.size();
}

std::string trimAscii(std::string Value) {
  auto IsSpace = [](char C) {
    return C == ' ' || C == '\t' || C == '\r' || C == '\n';
  };
  while (!Value.empty() && IsSpace(Value.front())) {
    Value.erase(Value.begin());
  }
  while (!Value.empty() && IsSpace(Value.back())) {
    Value.pop_back();
  }
  return Value;
}

std::vector<std::string> splitCommaList(const char *Raw) {
  std::vector<std::string> Out;
  if (Raw == nullptr) {
    return Out;
  }
  llvm::SmallVector<llvm::StringRef, 8> Parts;
  llvm::StringRef(Raw).split(Parts, ',');
  for (llvm::StringRef Part : Parts) {
    Part = Part.trim();
    if (!Part.empty()) {
      Out.push_back(Part.str());
    }
  }
  return Out;
}

const MergeFunctionScopeConfig &mergeFunctionScopeConfig() {
  static const MergeFunctionScopeConfig Config = [] {
    MergeFunctionScopeConfig C;
    C.Patterns = splitCommaList(std::getenv("NOTDEC_MERGE_SCOPE_FUNCS"));
    if (C.Patterns.empty()) {
      return C;
    }
    C.Active = true;
    // Default: same-fn-struct-ptr (also the same-level-varvar-hook /
    // bound-evidence-rescan entry), the path log 186
    // found responsible for the same-function mis-merges on O0/cp.
    C.Policies = mergeScopePolicyBit(
        ConstraintsGenerator::MergeScopePolicy::LocalSubtype);
    const char *RawPolicies = std::getenv("NOTDEC_MERGE_SCOPE_POLICIES");
    if (RawPolicies != nullptr && *RawPolicies != '\0') {
      C.Policies = 0;
      for (const std::string &Raw : splitCommaList(RawPolicies)) {
        const std::string P = trimAscii(Raw);
        if (P == "all") {
          C.Policies = 0x1fu;
        } else if (P == "local-subtype" || P == "local" || P == "f1" ||
                   P == "s2" || P == "s3") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::LocalSubtype);
        } else if (P == "reverse-edge" || P == "reverse" || P == "s1") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::ReverseEdge);
        } else if (P == "call-slot" || P == "call" || P == "f2") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::CallSlot);
        } else if (P == "field-followup" || P == "field" || P == "f4") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::FieldFollowup);
        } else if (P == "load-store" || P == "loadstore" || P == "f3") {
          C.Policies |= mergeScopePolicyBit(
              ConstraintsGenerator::MergeScopePolicy::LoadStore);
        } else {
          llvm::errs() << "Warning: unknown NOTDEC_MERGE_SCOPE_POLICIES entry '"
                       << P << "', ignored.\n";
        }
      }
      if (C.Policies == 0) {
        C.Active = false;
        return C;
      }
    }
    const char *RawMode = std::getenv("NOTDEC_MERGE_SCOPE_MODE");
    const std::string Mode = RawMode != nullptr ? trimAscii(RawMode) : "";
    if (Mode.empty() || Mode == "skip") {
      C.Mode = MergeScopeMode::Skip;
    } else if (Mode == "strict") {
      C.Mode = MergeScopeMode::Strict;
    } else if (Mode == "0" || Mode == "off" || Mode == "false") {
      C.Active = false;
      return C;
    } else {
      llvm::errs() << "Warning: unknown NOTDEC_MERGE_SCOPE_MODE='" << Mode
                   << "', using skip.\n";
      C.Mode = MergeScopeMode::Skip;
    }
    // Strict only means "apply the round-one evidence gate"; the other policies
    // have no such gate yet, so strict falls back to skip for them.
    if (C.Mode == MergeScopeMode::Strict &&
        (C.Policies & ~(mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::LocalSubtype) |
                        mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::ReverseEdge)))) {
      llvm::errs() << "Warning: NOTDEC_MERGE_SCOPE_MODE=strict has no gate for "
                      "a selected policy; those policies use skip.\n";
    }
    C.Diag = binarysub::env_flag("NOTDEC_MERGE_SCOPE_DIAG");
    // Slot filter (call-slot only).  Accepts "argN", "ret", a bare number N (=
    // argN) and globs.  Without it the scope is the function-level switch of
    // log 187; with it the same switch can be narrowed to one argument
    // position, e.g. NOTDEC_MERGE_SCOPE_SLOTS=arg2.
    C.Slots = splitCommaList(std::getenv("NOTDEC_MERGE_SCOPE_SLOTS"));
    if (!C.Slots.empty() &&
        (C.Policies & mergeScopePolicyBit(
                            ConstraintsGenerator::MergeScopePolicy::CallSlot)) ==
            0) {
      llvm::errs() << "Warning: NOTDEC_MERGE_SCOPE_SLOTS only applies to the "
                      "call-slot policy; ignored.\n";
    }
    std::string Funcs;
    for (const auto &P : C.Patterns) {
      if (!Funcs.empty()) {
        Funcs += ",";
      }
      Funcs += P;
    }
    const char *ModeName = C.Mode == MergeScopeMode::Strict ? "strict" : "skip";
    llvm::errs() << "Info: merge scope active funcs=" << Funcs
                 << " policies=" << C.Policies
                 << " mode=" << ModeName;
    if (!C.Slots.empty()) {
      llvm::errs() << " slots=";
      bool First = true;
      for (const auto &S : C.Slots) {
        llvm::errs() << (First ? "" : ",") << S;
        First = false;
      }
    }
    llvm::errs() << "\n";
    return C;
  }();
  return Config;
}


} // namespace cg_detail
} // namespace notdec::mlsub
