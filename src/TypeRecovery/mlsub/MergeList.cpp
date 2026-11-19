#include "notdec/TypeRecovery/mlsub/MergeList.h"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

#include <cstdint>
#include <map>

namespace notdec::mlsub {
namespace {

constexpr std::uint32_t kMergeListFormatVersion = 1;

llvm::StringRef selectorKindName(ValueSelectorKind kind) {
  switch (kind) {
  case ValueSelectorKind::LLVMValue:
    return "llvm_value";
  case ValueSelectorKind::ReturnValue:
    return "return_value";
  case ValueSelectorKind::UConstant:
    return "uconstant";
  case ValueSelectorKind::ConstantAddr:
    return "constant_addr";
  case ValueSelectorKind::StackObject:
    return "stack_object";
  case ValueSelectorKind::HeapObject:
    return "heap_object";
  }
  return "llvm_value";
}

llvm::StringRef pseudoKindName(PseudoValueKind kind) {
  switch (kind) {
  case PseudoValueKind::SummaryCopy:
    return "summary_copy";
  case PseudoValueKind::AggregateReturn:
    return "aggregate_return";
  case PseudoValueKind::StorageField:
    return "storage_field";
  case PseudoValueKind::Override:
    return "override";
  case PseudoValueKind::Root:
    return "root";
  case PseudoValueKind::Unknown:
    return "unknown";
  }
  return "unknown";
}

std::optional<PseudoValueKind> parsePseudoKind(llvm::StringRef name) {
  if (name == "summary_copy") {
    return PseudoValueKind::SummaryCopy;
  }
  if (name == "aggregate_return") {
    return PseudoValueKind::AggregateReturn;
  }
  if (name == "storage_field") {
    return PseudoValueKind::StorageField;
  }
  if (name == "override") {
    return PseudoValueKind::Override;
  }
  if (name == "root") {
    return PseudoValueKind::Root;
  }
  if (name == "unknown") {
    return PseudoValueKind::Unknown;
  }
  return std::nullopt;
}

std::optional<ValueSelectorKind> parseSelectorKind(llvm::StringRef name) {
  if (name == "llvm_value") {
    return ValueSelectorKind::LLVMValue;
  }
  if (name == "return_value") {
    return ValueSelectorKind::ReturnValue;
  }
  if (name == "uconstant") {
    return ValueSelectorKind::UConstant;
  }
  if (name == "constant_addr") {
    return ValueSelectorKind::ConstantAddr;
  }
  if (name == "stack_object") {
    return ValueSelectorKind::StackObject;
  }
  if (name == "heap_object") {
    return ValueSelectorKind::HeapObject;
  }
  return std::nullopt;
}

} // namespace

bool writeMergeList(llvm::StringRef path, const MergeList &list,
                    std::string &Error) {
  llvm::json::Array groups;
  groups.reserve(list.groups.size());
  for (const MergeListGroup &group : list.groups) {
    llvm::json::Object groupObject;
    if (!group.id.empty()) {
      groupObject["id"] = group.id;
    }
    if (!group.unit.empty()) {
      groupObject["unit"] = group.unit;
    }
    llvm::json::Array members;
    members.reserve(group.members.size());
    for (const ValueSelector &member : group.members) {
      llvm::json::Object memberObject;
      memberObject["kind"] = selectorKindName(member.kind).str();
      memberObject["stable"] = member.stable;
      memberObject["type"] = member.type;
      members.push_back(std::move(memberObject));
    }
    groupObject["members"] = std::move(members);
    llvm::json::Array pseudoMembers;
    pseudoMembers.reserve(group.pseudoMembers.size());
    for (const PseudoValue &member : group.pseudoMembers) {
      llvm::json::Object memberObject;
      memberObject["kind"] = pseudoKindName(member.kind).str();
      memberObject["stable"] = member.stable;
      pseudoMembers.push_back(std::move(memberObject));
    }
    if (!pseudoMembers.empty()) {
      groupObject["pseudo_members"] = std::move(pseudoMembers);
    }
    groups.push_back(std::move(groupObject));
  }

  llvm::json::Object root;
  root["version"] = kMergeListFormatVersion;
  root["groups"] = std::move(groups);

  std::error_code EC;
  llvm::raw_fd_ostream output(path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    Error = "cannot write merge list " + path.str() + ": " + EC.message();
    return false;
  }
  output << llvm::json::Value(std::move(root)) << "\n";
  output.flush();
  if (output.has_error()) {
    Error = "failed while writing merge list " + path.str();
    return false;
  }
  return true;
}

bool readMergeList(llvm::StringRef path, MergeList &list, std::string &Error) {
  auto buffer = llvm::MemoryBuffer::getFile(path, false);
  if (!buffer) {
    Error = "cannot read merge list " + path.str() + ": " +
            buffer.getError().message();
    return false;
  }
  auto parsed = llvm::json::parse((*buffer)->getBuffer());
  if (!parsed) {
    Error = "merge list is not valid JSON: " + path.str();
    return false;
  }
  auto *root = parsed->getAsObject();
  if (root == nullptr) {
    Error = "merge list must contain a top-level object: " + path.str();
    return false;
  }
  auto version = root->getInteger("version");
  if (!version || *version != kMergeListFormatVersion) {
    Error = "unsupported merge list version in " + path.str();
    return false;
  }
  auto *groups = root->getArray("groups");
  if (groups == nullptr) {
    Error = "merge list is missing the 'groups' array: " + path.str();
    return false;
  }

  MergeList parsedList;
  for (std::size_t groupIndex = 0; groupIndex < groups->size(); ++groupIndex) {
    const auto &groupValue = (*groups)[groupIndex];
    auto *groupObject = groupValue.getAsObject();
    if (groupObject == nullptr) {
      Error = "merge list group " + std::to_string(groupIndex) +
              " must be an object";
      return false;
    }
    MergeListGroup group;
    if (auto id = groupObject->getString("id")) {
      group.id = id->str();
    }
    if (auto unit = groupObject->getString("unit")) {
      group.unit = unit->str();
    }
    auto *members = groupObject->getArray("members");
    if (members == nullptr) {
      Error = "merge list group " + std::to_string(groupIndex) +
              " is missing the 'members' array";
      return false;
    }
    for (std::size_t memberIndex = 0; memberIndex < members->size();
         ++memberIndex) {
      const auto &memberValue = (*members)[memberIndex];
      auto *memberObject = memberValue.getAsObject();
      if (memberObject == nullptr) {
        Error = "merge list member " + std::to_string(memberIndex) +
                " in group " + std::to_string(groupIndex) +
                " must be an object";
        return false;
      }
      auto kindName = memberObject->getString("kind");
      auto stable = memberObject->getString("stable");
      auto type = memberObject->getString("type");
      if (!kindName || !stable || !type) {
        Error = "merge list member " + std::to_string(memberIndex) +
                " in group " + std::to_string(groupIndex) +
                " needs string fields kind/stable/type";
        return false;
      }
      auto kind = parseSelectorKind(*kindName);
      if (!kind) {
        Error = "unknown merge list selector kind '" + kindName->str() +
                "' in group " + std::to_string(groupIndex);
        return false;
      }
      ValueSelector selector;
      selector.kind = *kind;
      selector.stable = stable->str();
      selector.type = type->str();
      group.members.push_back(std::move(selector));
    }
    if (auto *pseudoMembers = groupObject->getArray("pseudo_members")) {
      for (std::size_t memberIndex = 0; memberIndex < pseudoMembers->size();
           ++memberIndex) {
        const auto &memberValue = (*pseudoMembers)[memberIndex];
        auto *memberObject = memberValue.getAsObject();
        if (memberObject == nullptr) {
          Error = "merge list pseudo member " + std::to_string(memberIndex) +
                  " in group " + std::to_string(groupIndex) +
                  " must be an object";
          return false;
        }
        auto kindName = memberObject->getString("kind");
        auto stable = memberObject->getString("stable");
        if (!kindName || !stable) {
          Error = "merge list pseudo member " + std::to_string(memberIndex) +
                  " in group " + std::to_string(groupIndex) +
                  " needs string fields kind/stable";
          return false;
        }
        auto kind = parsePseudoKind(*kindName);
        if (!kind) {
          Error = "unknown merge list pseudo kind '" + kindName->str() +
                  "' in group " + std::to_string(groupIndex);
          return false;
        }
        group.pseudoMembers.push_back({*kind, stable->str()});
      }
    }
    if (group.members.size() + group.pseudoMembers.size() < 2) {
      Error = "merge list group " + std::to_string(groupIndex) +
              " needs at least two members";
      return false;
    }
    parsedList.groups.push_back(std::move(group));
  }

  list = std::move(parsedList);
  return true;
}

} // namespace notdec::mlsub
