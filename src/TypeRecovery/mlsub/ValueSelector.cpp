#include "notdec/TypeRecovery/mlsub/ValueSelector.h"

#include "notdec-backends/Core/ExtValuePtr.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <functional>
#include <limits>
#include <map>
#include <optional>

namespace notdec::mlsub {
namespace {

std::string renderType(llvm::Type *type) {
  if (type == nullptr) {
    return "<null-type>";
  }
  std::string text;
  llvm::raw_string_ostream output(text);
  type->print(output);
  output.flush();
  return text;
}

bool addReturnCandidates(const llvm::Function &function,
                         const std::function<bool(const ExtValuePtr &)> &add) {
  llvm::Type *type = function.getReturnType();
  if (type->isVoidTy()) {
    return true;
  }
  auto *mutableFunction = const_cast<llvm::Function *>(&function);
  if (auto *structure = llvm::dyn_cast<llvm::StructType>(type)) {
    for (unsigned index = 0; index < structure->getNumElements(); ++index) {
      if (!add(ReturnValue{mutableFunction,
                           static_cast<std::int32_t>(index)})) {
        return false;
      }
    }
    return true;
  }
  if (auto *array = llvm::dyn_cast<llvm::ArrayType>(type)) {
    for (std::uint64_t index = 0; index < array->getNumElements(); ++index) {
      if (index > static_cast<std::uint64_t>(
                      std::numeric_limits<std::int32_t>::max())) {
        return false;
      }
      if (!add(ReturnValue{mutableFunction,
                           static_cast<std::int32_t>(index)})) {
        return false;
      }
    }
    return true;
  }
  return add(ReturnValue{mutableFunction});
}

} // namespace

bool tryMakeValueSelector(const ExtValuePtr &value, ValueSelector &selector,
                          std::string &Error) {
  selector = {};
  selector.stable = toStableString(value);
  if (auto llvmValue = std::get_if<llvm::Value *>(&value)) {
    if (*llvmValue == nullptr) {
      Error = "cannot serialize a null LLVM Value";
      return false;
    }
    selector.kind = ValueSelectorKind::LLVMValue;
    selector.type = renderType((*llvmValue)->getType());
  } else if (std::get_if<ReturnValue>(&value)) {
    selector.kind = ValueSelectorKind::ReturnValue;
    selector.type = renderType(getType(value));
  } else if (auto constant = std::get_if<UConstant>(&value)) {
    selector.kind = ValueSelectorKind::UConstant;
    selector.type = renderType(constant->Val->getType());
  } else if (auto address = std::get_if<ConstantAddr>(&value)) {
    selector.kind = ValueSelectorKind::ConstantAddr;
    selector.type = renderType(address->Val->getType());
  } else if (auto stack = std::get_if<StackObject>(&value)) {
    selector.kind = ValueSelectorKind::StackObject;
    selector.type = renderType(stack->Allocator->getAllocatedType());
  } else if (std::get_if<HeapObject>(&value)) {
    selector.kind = ValueSelectorKind::HeapObject;
    // HeapObject has no recoverable LLVM pointee type under opaque pointers.
    // Its allocator instruction is already part of the stable selector.
    selector.type = "<heap-object>";
  } else {
    Error = "unknown ExtValuePtr alternative";
    return false;
  }
  return true;
}

bool sameExtValue(const ExtValuePtr &left, const ExtValuePtr &right) {
  return !(left < right) && !(right < left);
}

namespace {

// One candidate slot per requested selector; both resolvers share this shape.
struct SelectorCandidate {
  std::optional<ExtValuePtr> Value;
  bool Collision = false;
};

// Walk every place a selector can be built from and hand each candidate to
// `add`.  `NeedsGlobalConstantScan` additionally walks global initializer DAGs,
// which is expensive and only needed when a constant selector is still missing.
bool scanSelectableValues(const llvm::Module &module,
                          const std::function<bool(const ExtValuePtr &)> &add,
                          bool NeedsGlobalConstantScan, std::string &Error) {
  // UConstant selectors include their immediate use site. Some of those users
  // are ConstantExpr/aggregate constants rather than instructions, so walk the
  // reachable constant DAG as well as instruction operands. Constants are
  // uniqued and shared by LLVM; the visited set prevents repeated expansion.
  llvm::DenseSet<const llvm::User *> expandedUsers;
  std::function<void(llvm::User &)> addOperands = [&](llvm::User &user) {
    if (!expandedUsers.insert(&user).second) {
      return;
    }
    for (unsigned index = 0; index < user.getNumOperands(); ++index) {
      auto *operand = user.getOperand(index);
      add(getExtValuePtr(operand, &user, index));
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand)) {
        add(ConstantAddr{constant});
      }
      if (auto *nested = llvm::dyn_cast<llvm::Constant>(operand);
          nested != nullptr && nested->getNumOperands() != 0) {
        addOperands(*nested);
      }
    }
  };

  for (const llvm::GlobalValue &global : module.global_values()) {
    add(ExtValuePtr(const_cast<llvm::GlobalValue *>(&global)));
  }
  for (const llvm::Function &function : module) {
    if (!addReturnCandidates(function, add)) {
      Error = "aggregate return index exceeds the selector range";
      return false;
    }
    for (const llvm::Argument &argument : function.args()) {
      add(ExtValuePtr(const_cast<llvm::Argument *>(&argument)));
    }
    for (const llvm::BasicBlock &block : function) {
      add(ExtValuePtr(const_cast<llvm::BasicBlock *>(&block)));
      for (const llvm::Instruction &instruction : block) {
        auto *mutableInstruction = const_cast<llvm::Instruction *>(&instruction);
        add(ExtValuePtr(mutableInstruction));
        if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(mutableInstruction)) {
          add(StackObject{alloca});
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(mutableInstruction)) {
          add(HeapObject{call});
        }
        // ConstantAddr and UConstant deliberately identify different semantic
        // roles for the same LLVM ConstantInt; addOperands reconstructs both.
        addOperands(*mutableInstruction);
      }
    }
  }

  // Global initializer DAGs can be large and are not normally part of V2N.
  // Traverse them only when the instruction scan left a constant selector
  // unresolved.
  if (NeedsGlobalConstantScan) {
    for (const llvm::GlobalValue &global : module.global_values()) {
      auto *mutableGlobal = const_cast<llvm::GlobalValue *>(&global);
      if (auto *user = llvm::dyn_cast<llvm::User>(mutableGlobal)) {
        addOperands(*user);
      }
    }
  }
  return true;
}

bool needsGlobalConstantScan(
    const std::map<ValueSelector, SelectorCandidate> &candidates) {
  return std::any_of(candidates.begin(), candidates.end(),
                     [](const auto &entry) {
                       return !entry.second.Value &&
                              (entry.first.kind == ValueSelectorKind::UConstant ||
                               entry.first.kind ==
                                   ValueSelectorKind::ConstantAddr);
                     });
}

} // namespace

bool tryResolveValueSelectors(const llvm::Module &module,
                              llvm::ArrayRef<ValueSelector> selectors,
                              std::vector<ExtValuePtr> &resolved,
                              std::string &Error) {
  std::map<ValueSelector, SelectorCandidate> candidates;
  for (const auto &selector : selectors) {
    candidates.emplace(selector, SelectorCandidate{});
  }

  std::string SelectorError;
  auto add = [&](const ExtValuePtr &value) {
    ValueSelector selector;
    if (!tryMakeValueSelector(value, selector, SelectorError)) {
      return true;
    }
    auto found = candidates.find(selector);
    if (found == candidates.end()) {
      return true;
    }
    if (!found->second.Value) {
      found->second.Value = value;
    } else if (!sameExtValue(*found->second.Value, value)) {
      found->second.Collision = true;
    }
    return true;
  };

  if (!scanSelectableValues(module, add, needsGlobalConstantScan(candidates),
                            Error)) {
    return false;
  }

  resolved.clear();
  resolved.reserve(selectors.size());
  for (const auto &selector : selectors) {
    const auto &candidate = candidates.at(selector);
    if (!candidate.Value) {
      Error = "value selector not found in current IR: " + selector.stable;
      return false;
    }
    if (candidate.Collision) {
      Error = "value selector is ambiguous in current IR: " + selector.stable;
      return false;
    }
    resolved.push_back(*candidate.Value);
  }
  return true;
}

bool tryResolveValueSelectorsByStableKey(
    const llvm::Module &module, llvm::ArrayRef<ValueSelector> selectors,
    std::vector<ExtValuePtr> &resolved, std::vector<std::string> &TypeMismatches,
    std::string &Error) {
  // The oracle table comes from a different but structurally identical module
  // (debug IR vs stripped IR), where aggregate type names can be anonymized.
  // Match on (kind, stable) and keep the type only as a consistency check.
  using Key = std::pair<ValueSelectorKind, std::string>;
  struct KeyCandidate {
    std::optional<ExtValuePtr> Value;
    std::string Type;
    bool Collision = false;
  };
  std::map<Key, KeyCandidate> candidates;
  for (const auto &selector : selectors) {
    candidates.emplace(Key{selector.kind, selector.stable}, KeyCandidate{});
  }

  std::string SelectorError;
  auto add = [&](const ExtValuePtr &value) {
    ValueSelector selector;
    if (!tryMakeValueSelector(value, selector, SelectorError)) {
      return true;
    }
    auto found = candidates.find(Key{selector.kind, selector.stable});
    if (found == candidates.end()) {
      return true;
    }
    if (!found->second.Value) {
      found->second.Value = value;
      found->second.Type = selector.type;
    } else if (!sameExtValue(*found->second.Value, value)) {
      found->second.Collision = true;
    }
    return true;
  };

  if (!scanSelectableValues(module, add, false, Error)) {
    return false;
  }

  resolved.clear();
  TypeMismatches.clear();
  resolved.reserve(selectors.size());
  for (const auto &selector : selectors) {
    const auto &candidate = candidates.at(Key{selector.kind, selector.stable});
    if (!candidate.Value) {
      Error = "stable selector not found in current IR: " + selector.stable;
      return false;
    }
    if (candidate.Collision) {
      Error = "stable selector is ambiguous in current IR: " + selector.stable;
      return false;
    }
    if (!selector.type.empty() && !candidate.Type.empty() &&
        selector.type != candidate.Type) {
      TypeMismatches.push_back(selector.stable);
    }
    resolved.push_back(*candidate.Value);
  }
  return true;
}

} // namespace notdec::mlsub
