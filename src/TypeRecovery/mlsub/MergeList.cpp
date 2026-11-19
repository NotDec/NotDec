#include "notdec/TypeRecovery/mlsub/MergeList.h"

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>

namespace notdec::mlsub {
namespace {

// Version 2 replaced the structural `pseudo_members` path with an optional
// `callsites` stack on each value-selector member.  Version 1 files cannot be
// replayed unambiguously, so the reader rejects them instead of guessing.
constexpr std::uint32_t kMergeListFormatVersion = 2;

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

bool checkUTF8Field(llvm::StringRef Value, llvm::StringRef Field,
                    std::string &Error) {
  if (llvm::json::isUTF8(Value)) {
    return true;
  }
  size_t Offset = 0;
  llvm::json::isUTF8(Value, &Offset);
  Error = "merge list field '" + Field.str() + "' is not valid UTF-8 at " +
          std::to_string(Offset);
  if (Offset < Value.size()) {
    Error += " byte=" +
             std::to_string(static_cast<unsigned char>(Value[Offset]));
  }
  return false;
}

} // namespace

bool writeMergeList(llvm::StringRef path, const MergeList &list,
                    std::string &Error) {
  llvm::json::Array groups;
  groups.reserve(list.groups.size());
  for (const MergeListGroup &group : list.groups) {
    llvm::json::Object groupObject;
    if (!group.id.empty()) {
      if (!checkUTF8Field(group.id, "group.id", Error)) {
        return false;
      }
      groupObject["id"] = group.id;
    }
    if (!group.unit.empty()) {
      if (!checkUTF8Field(group.unit, "group.unit", Error)) {
        return false;
      }
      groupObject["unit"] = group.unit;
    }
    llvm::json::Array members;
    members.reserve(group.members.size());
    for (const MergeListMember &member : group.members) {
      llvm::json::Object memberObject;
      if (!checkUTF8Field(member.Value.stable, "member.stable", Error) ||
          !checkUTF8Field(member.Value.type, "member.type", Error)) {
        return false;
      }
      memberObject["kind"] = selectorKindName(member.Value.kind).str();
      memberObject["stable"] = member.Value.stable;
      memberObject["type"] = member.Value.type;
      if (!member.Callsites.empty()) {
        llvm::json::Array callsites;
        callsites.reserve(member.Callsites.size());
        for (const std::string &callsite : member.Callsites) {
          if (!checkUTF8Field(callsite, "member.callsites", Error)) {
            return false;
          }
          callsites.push_back(callsite);
        }
        memberObject["callsites"] = std::move(callsites);
      }
      members.push_back(std::move(memberObject));
    }
    groupObject["members"] = std::move(members);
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
    if (version && *version == 1) {
      Error = "merge list " + path.str() +
              " uses format 1, which has no stable instantiated-copy naming; "
              "regenerate it from an auto run";
    } else {
      Error = "unsupported merge list version in " + path.str() +
              " (expected " + std::to_string(kMergeListFormatVersion) + ")";
    }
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
    std::set<MergeListMember> seenMembers;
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
      MergeListMember member;
      member.Value.kind = *kind;
      member.Value.stable = stable->str();
      member.Value.type = type->str();
      if (auto *callsites = memberObject->getArray("callsites")) {
        member.Callsites.reserve(callsites->size());
        for (std::size_t callsiteIndex = 0; callsiteIndex < callsites->size();
             ++callsiteIndex) {
          auto callsite = (*callsites)[callsiteIndex].getAsString();
          if (!callsite) {
            Error = "merge list member " + std::to_string(memberIndex) +
                    " in group " + std::to_string(groupIndex) +
                    " has a non-string callsite";
            return false;
          }
          member.Callsites.push_back(callsite->str());
        }
      }
      if (!seenMembers.insert(member).second) {
        Error = "merge list group " + std::to_string(groupIndex) +
                " contains a duplicate member '" + member.Value.stable + "'";
        return false;
      }
      group.members.push_back(std::move(member));
    }
    if (group.members.size() < 2) {
      Error = "merge list group " + std::to_string(groupIndex) +
              " needs at least two members";
      return false;
    }
    std::sort(group.members.begin(), group.members.end());
    parsedList.groups.push_back(std::move(group));
  }

  // The file is user-editable, so do not let line order decide which member
  // becomes the representative or which group is applied first.
  std::sort(parsedList.groups.begin(), parsedList.groups.end(),
            [](const MergeListGroup &Left, const MergeListGroup &Right) {
              if (Left.unit != Right.unit) {
                return Left.unit < Right.unit;
              }
              return Left.members.front() < Right.members.front();
            });
  list = std::move(parsedList);
  return true;
}

} // namespace notdec::mlsub
