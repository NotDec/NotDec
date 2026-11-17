// Read side of the post-constraint checkpoint: parse the manifest and the
// semantic-state binaries and restore the generator/graph state.
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubRecovery.h"

#include "binarysub/SimpleTypeSnapshot.h"
#include "notdec-llvm2c/Interface/ExtValuePtr.h"

#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SHA256.h>
#include <llvm/Support/raw_ostream.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <sys/resource.h>

#include "MLsubCheckpointInternal.h"


namespace notdec::mlsub {
namespace checkpoint_detail {

class BinaryReader {
public:
  explicit BinaryReader(llvm::StringRef path)
      : Label(path.str()), Input(Label, std::ios::binary) {
    if (!Input) {
      failCheckpoint("cannot open " + path.str() + " for reading");
    }
  }

  void bytes(char *data, std::size_t size, llvm::StringRef label) {
    Input.read(data, size);
    if (!Input) {
      failCheckpoint("truncated " + label.str() + " in " + Label);
    }
  }

  template <typename UInt> UInt integer(llvm::StringRef label) {
    static_assert(std::is_unsigned_v<UInt>);
    std::array<unsigned char, sizeof(UInt)> data{};
    bytes(reinterpret_cast<char *>(data.data()), data.size(), label);
    UInt value = 0;
    for (std::size_t index = 0; index < data.size(); ++index) {
      value |= static_cast<UInt>(data[index]) << (index * 8U);
    }
    return value;
  }

  std::uint64_t count(llvm::StringRef label) {
    auto value = integer<std::uint64_t>(label);
    if (value > kMaxCheckpointEntries ||
        value > static_cast<std::uint64_t>(
                    std::numeric_limits<std::size_t>::max())) {
      failCheckpoint(label.str() + " exceeds checkpoint limit");
    }
    return value;
  }

  std::string string(llvm::StringRef label) {
    auto size = integer<std::uint64_t>(label);
    if (size > kMaxCheckpointStringBytes ||
        size > static_cast<std::uint64_t>(
                   std::numeric_limits<std::size_t>::max())) {
      failCheckpoint(label.str() + " string exceeds checkpoint limit");
    }
    std::string result(static_cast<std::size_t>(size), '\0');
    bytes(result.data(), result.size(), label);
    return result;
  }

  void finish() {
    if (Input.peek() != std::char_traits<char>::eof()) {
      failCheckpoint("trailing bytes in " + Label);
    }
  }

private:
  std::string Label;
  std::ifstream Input;
};

LoadedSemanticState readSemanticState(llvm::StringRef path) {
  BinaryReader reader(path);
  std::array<char, kValueMappingMagic.size()> magic{};
  reader.bytes(magic.data(), magic.size(), "mapping magic");
  if (magic != kValueMappingMagic) {
    failCheckpoint("invalid value-mapping.bin magic");
  }
  if (reader.integer<std::uint32_t>("mapping version") !=
      kValueMappingFormatVersion) {
    failCheckpoint("unsupported value mapping format version");
  }

  LoadedSemanticState state;
  state.rootCount = reader.integer<std::uint64_t>("root count");
  state.memoryRoot = reader.integer<std::uint64_t>("memory root");
  state.storageRoot = reader.integer<std::uint64_t>("storage root");
  auto fieldCount = reader.count("storage field count");
  for (std::uint64_t index = 0; index < fieldCount; ++index) {
    // Keep stream reads sequenced explicitly. Function argument evaluation
    // order is not guaranteed and swapping these reads corrupts the format.
    auto name = reader.string("storage field name");
    auto root = reader.integer<std::uint64_t>("storage field root");
    state.storageFields.emplace_back(std::move(name), root);
  }

  auto selectorCount = reader.count("value selector count");
  state.selectors.reserve(selectorCount);
  std::set<ValueSelector> uniqueSelectors;
  for (std::uint64_t index = 0; index < selectorCount; ++index) {
    ValueSelector selector;
    selector.kind = static_cast<ValueSelectorKind>(
        reader.integer<std::uint8_t>("value selector kind"));
    if (selector.kind < ValueSelectorKind::LLVMValue ||
        selector.kind > ValueSelectorKind::HeapObject) {
      failCheckpoint("unknown value selector kind");
    }
    selector.stable = reader.string("value selector stable ID");
    selector.type = reader.string("value selector type");
    if (!uniqueSelectors.insert(selector).second) {
      failCheckpoint("duplicate value selector in mapping file");
    }
    state.selectors.push_back(std::move(selector));
  }

  auto sccCount = reader.count("SCC count");
  state.sccs.reserve(sccCount);
  for (std::uint64_t sccIndex = 0; sccIndex < sccCount; ++sccIndex) {
    LoadedSCC scc;
    scc.name = reader.string("SCC name");
    scc.level = reader.integer<std::uint32_t>("SCC level");
    auto functionCount = reader.count("SCC function count");
    for (std::uint64_t index = 0; index < functionCount; ++index) {
      scc.functions.push_back(reader.string("SCC function"));
    }
    auto valueCount = reader.count("V2N count");
    for (std::uint64_t index = 0; index < valueCount; ++index) {
      scc.values.push_back(
          {reader.integer<std::uint64_t>("V2N value"),
           reader.integer<std::uint64_t>("V2N root")});
    }
    auto contraCount = reader.count("contra value count");
    for (std::uint64_t index = 0; index < contraCount; ++index) {
      scc.contraValues.push_back(
          reader.integer<std::uint64_t>("contra value"));
    }
    auto originCount = reader.count("origin count");
    for (std::uint64_t index = 0; index < originCount; ++index) {
      LoadedOriginMapping origin;
      origin.variableId = reader.integer<std::uint32_t>("origin variable ID");
      auto sourceCount = reader.count("origin source count");
      for (std::uint64_t source = 0; source < sourceCount; ++source) {
        origin.values.push_back(
            reader.integer<std::uint64_t>("origin value"));
      }
      scc.origins.push_back(std::move(origin));
    }
    auto storeCount = reader.count("EVM store count");
    for (std::uint64_t index = 0; index < storeCount; ++index) {
      scc.stores.push_back(
          {reader.integer<std::uint64_t>("EVM store address"),
           reader.integer<std::uint64_t>("EVM store source"),
           reader.integer<std::uint32_t>("EVM store bit size")});
    }
    state.sccs.push_back(std::move(scc));
  }
  reader.finish();
  return state;
}

void readPNDiffState(llvm::StringRef path, LoadedSemanticState &state) {
  BinaryReader reader(path);
  std::array<char, kPNDiffStateMagic.size()> magic{};
  reader.bytes(magic.data(), magic.size(), "PNDiff magic");
  if (magic != kPNDiffStateMagic) {
    failCheckpoint("invalid pndiff-state.bin magic");
  }
  if (reader.integer<std::uint32_t>("PNDiff version") !=
      kPNDiffStateFormatVersion) {
    failCheckpoint("unsupported PNDiff state format version");
  }
  auto sccCount = reader.count("PNDiff SCC count");
  if (sccCount != state.sccs.size()) {
    failCheckpoint("PNDiff/value mapping SCC count mismatch");
  }
  for (auto &scc : state.sccs) {
    scc.pndiff.nextConstraintSequence =
        reader.integer<std::uint64_t>("PNDiff next constraint sequence");
    auto nodeCount = reader.count("PNDiff node count");
    for (std::uint64_t index = 0; index < nodeCount; ++index) {
      LoadedPNDiffNode node;
      node.id = reader.integer<std::uint64_t>("PNDiff node ID");
      node.latticeType = reader.string("PNDiff lattice type");
      auto conflict = reader.integer<std::uint8_t>("PNDiff conflict flag");
      if (conflict > 1) {
        failCheckpoint("invalid PNDiff conflict flag");
      }
      node.conflict = conflict != 0;
      auto valueCount = reader.count("PNDiff node value count");
      if (valueCount == 0) {
        failCheckpoint("PNDiff node has no mapped values");
      }
      for (std::uint64_t value = 0; value < valueCount; ++value) {
        node.values.push_back(
            reader.integer<std::uint64_t>("PNDiff node value"));
      }
      scc.pndiff.nodes.push_back(std::move(node));
    }
    auto constraintCount = reader.count("PNDiff constraint count");
    for (std::uint64_t index = 0; index < constraintCount; ++index) {
      LoadedPNDiffConstraint constraint;
      auto isAdd = reader.integer<std::uint8_t>("PNDiff constraint kind");
      if (isAdd > 1) {
        failCheckpoint("invalid PNDiff constraint kind");
      }
      constraint.isAdd = isAdd != 0;
      constraint.sequence =
          reader.integer<std::uint64_t>("PNDiff constraint sequence");
      auto inWorklist =
          reader.integer<std::uint8_t>("PNDiff worklist flag");
      if (inWorklist > 1) {
        failCheckpoint("invalid PNDiff worklist flag");
      }
      constraint.inWorklist = inWorklist != 0;
      for (auto &value : constraint.values) {
        value = reader.integer<std::uint64_t>("PNDiff constraint value");
      }
      constraint.instruction =
          reader.integer<std::uint64_t>("PNDiff constraint instruction");
      scc.pndiff.constraints.push_back(constraint);
    }
  }
  reader.finish();
}

void addReturnCandidates(const llvm::Function &function,
                         const std::function<void(const ExtValuePtr &)> &add) {
  llvm::Type *type = function.getReturnType();
  if (type->isVoidTy()) {
    return;
  }
  auto *mutableFunction = const_cast<llvm::Function *>(&function);
  if (auto *structure = llvm::dyn_cast<llvm::StructType>(type)) {
    for (unsigned index = 0; index < structure->getNumElements(); ++index) {
      add(ReturnValue{mutableFunction, static_cast<std::int32_t>(index)});
    }
    return;
  }
  if (auto *array = llvm::dyn_cast<llvm::ArrayType>(type)) {
    for (std::uint64_t index = 0; index < array->getNumElements(); ++index) {
      if (index > static_cast<std::uint64_t>(
                      std::numeric_limits<std::int32_t>::max())) {
        failCheckpoint("aggregate return index exceeds checkpoint range");
      }
      add(ReturnValue{mutableFunction, static_cast<std::int32_t>(index)});
    }
    return;
  }
  add(ReturnValue{mutableFunction});
}

std::vector<ExtValuePtr>
resolveValueSelectors(const llvm::Module &module,
                      const std::vector<ValueSelector> &selectors) {
  struct Candidate {
    std::optional<ExtValuePtr> value;
    bool collision = false;
  };
  std::map<ValueSelector, Candidate> candidates;
  for (const auto &selector : selectors) {
    candidates.emplace(selector, Candidate{});
  }

  auto add = [&](const ExtValuePtr &value) {
    auto selector = makeValueSelector(value);
    auto found = candidates.find(selector);
    if (found == candidates.end()) {
      return;
    }
    if (!found->second.value) {
      found->second.value = value;
    } else if (!sameExtValue(*found->second.value, value)) {
      found->second.collision = true;
    }
  };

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
    addReturnCandidates(function, add);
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
  const bool needsGlobalConstantScan = std::any_of(
      candidates.begin(), candidates.end(), [](const auto &entry) {
        return !entry.second.value &&
               (entry.first.kind == ValueSelectorKind::UConstant ||
                entry.first.kind == ValueSelectorKind::ConstantAddr);
      });
  if (needsGlobalConstantScan) {
    for (const llvm::GlobalValue &global : module.global_values()) {
      auto *mutableGlobal = const_cast<llvm::GlobalValue *>(&global);
      if (auto *user = llvm::dyn_cast<llvm::User>(mutableGlobal)) {
        addOperands(*user);
      }
    }
  }

  std::vector<ExtValuePtr> resolved;
  resolved.reserve(selectors.size());
  for (const auto &selector : selectors) {
    const auto &candidate = candidates.at(selector);
    if (!candidate.value) {
      failCheckpoint("value selector not found in current IR: " +
                     selector.stable);
    }
    if (candidate.collision) {
      failCheckpoint("value selector is ambiguous in current IR: " +
                     selector.stable);
    }
    resolved.push_back(*candidate.value);
  }
  return resolved;
}

llvm::json::Object readManifest(llvm::StringRef directory) {
  auto content = readFile(checkpointPath(directory, kManifestFile));
  auto parsed = llvm::json::parse(content);
  if (!parsed) {
    failCheckpoint("manifest.json is not valid JSON");
  }
  auto *object = parsed->getAsObject();
  if (object == nullptr) {
    failCheckpoint("manifest.json must contain an object");
  }
  return std::move(*object);
}

std::int64_t manifestInteger(const llvm::json::Object &manifest,
                             llvm::StringRef key) {
  auto value = manifest.getInteger(key);
  if (!value) {
    failCheckpoint("manifest field '" + key.str() + "' is missing or invalid");
  }
  return *value;
}

std::string manifestString(const llvm::json::Object &manifest,
                           llvm::StringRef key) {
  auto value = manifest.getString(key);
  if (!value) {
    failCheckpoint("manifest field '" + key.str() + "' is missing or invalid");
  }
  return value->str();
}

void validateManifest(const llvm::json::Object &manifest,
                      const MLsubRecovery &recovery,
                      llvm::StringRef moduleSHA256Hex) {
  if (manifestInteger(manifest, "format_version") !=
      kCheckpointFormatVersion) {
    failCheckpoint("unsupported checkpoint format version");
  }
  if (manifestString(manifest, "stage") !=
      "post-constraint/pre-simplify") {
    failCheckpoint("checkpoint stage is not post-constraint/pre-simplify");
  }
  if (manifestString(manifest, "ir_sha256") != moduleSHA256Hex) {
    failCheckpoint("frozen IR SHA-256 mismatch");
  }
  if (manifestString(manifest, "data_layout") !=
      recovery.getCheckpointDataLayout()) {
    failCheckpoint("LLVM data layout mismatch");
  }
  if (manifestString(manifest, "target_triple") !=
      recovery.getCheckpointModule().getTargetTriple().str()) {
    failCheckpoint("LLVM target triple mismatch");
  }
  if (manifestInteger(manifest, "pointer_size_bits") !=
      recovery.getCheckpointPointerSize()) {
    failCheckpoint("pointer size mismatch");
  }
  if (manifestInteger(manifest, "tr_level") !=
      recovery.getCheckpointTypeRecoveryLevel()) {
    failCheckpoint("type-recovery level mismatch");
  }
  if (manifestInteger(manifest, "binarysub_state_abi") !=
      kBinarysubStateABI) {
    failCheckpoint("binarysub state ABI mismatch");
  }
  if (manifestString(manifest, "configuration_sha256") !=
      checkpointConfigurationDigest(recovery)) {
    failCheckpoint("constraint-generation configuration mismatch");
  }
  auto pndiff = manifest.getBoolean("pndiff_state_saved");
  if (!pndiff || !*pndiff) {
    failCheckpoint("unsupported PNDiff checkpoint capability");
  }
}

SimpleType rootAt(const std::vector<SimpleType> &roots, std::uint64_t id,
                  bool allowNull, llvm::StringRef label) {
  if (id == kNullCheckpointId && allowNull) {
    return nullptr;
  }
  if (id >= roots.size()) {
    failCheckpoint(label.str() + " root ID is out of range");
  }
  if (!roots[id]) {
    failCheckpoint(label.str() + " unexpectedly resolves to null");
  }
  return roots[id];
}

const ExtValuePtr &valueAt(const std::vector<ExtValuePtr> &values,
                           std::uint64_t id, llvm::StringRef label) {
  if (id >= values.size()) {
    failCheckpoint(label.str() + " ValueId is out of range");
  }
  return values[id];
}

void restorePNDiffState(ConstraintsGenerator &generator,
                        const LoadedPNDiffState &saved,
                        const std::vector<ExtValuePtr> &values) {
  std::set<PNIValue> mappedHandles;
  std::set<std::uint64_t> nodeIds;
  for (const auto &savedNode : saved.nodes) {
    if (savedNode.id > std::numeric_limits<unsigned long>::max() ||
        !nodeIds.insert(savedNode.id).second) {
      failCheckpoint("invalid or duplicate PNDiff node ID");
    }
    PNINode *node = nullptr;
    try {
      node = generator.PG.restorePNINode(
          savedNode.latticeType, static_cast<unsigned long>(savedNode.id));
    } catch (const std::exception &error) {
      failCheckpoint("invalid PNDiff lattice type '" + savedNode.latticeType +
                     "': " + error.what());
    }
    if (node == nullptr || node->getLatticeTy().str() != savedNode.latticeType) {
      failCheckpoint("PNDiff lattice type did not round-trip");
    }
    if (savedNode.conflict) {
      node->setConflict();
    }
    for (auto valueId : savedNode.values) {
      const auto &value = valueAt(values, valueId, "PNDiff node");
      PNIValue handle = generator.getPNIValue(value);
      if (!mappedHandles.insert(handle).second ||
          !generator.PG.PNIMap.insert(handle, node).second) {
        failCheckpoint("PNDiff value is mapped to multiple nodes");
      }
    }
  }

  std::uint64_t maximumSequence = 0;
  bool hasConstraint = false;
  for (const auto &savedConstraint : saved.constraints) {
    std::array<PNIValue, 3> handles{};
    for (std::size_t index = 0; index < handles.size(); ++index) {
      const auto &value =
          valueAt(values, savedConstraint.values[index], "PNDiff constraint");
      handles[index] = generator.getPNIValue(value);
      if (generator.PG.getPNIVarOrNull(handles[index]) == nullptr) {
        failCheckpoint("PNDiff constraint references an unmapped node");
      }
    }
    llvm::Instruction *instruction = nullptr;
    if (savedConstraint.instruction != kNullCheckpointId) {
      const auto &instructionValue = valueAt(
          values, savedConstraint.instruction, "PNDiff instruction");
      auto pointer = std::get_if<llvm::Value *>(&instructionValue);
      instruction = pointer == nullptr
                        ? nullptr
                        : llvm::dyn_cast_or_null<llvm::Instruction>(*pointer);
      if (instruction == nullptr) {
        failCheckpoint("PNDiff instruction selector is not an instruction");
      }
    }
    if (savedConstraint.isAdd) {
      generator.PG.addAddCons(handles[0], handles[1], handles[2], instruction);
    } else {
      generator.PG.addSubCons(handles[0], handles[1], handles[2], instruction);
    }
    auto &constraint = generator.PG.Constraints.back();
    generator.PG.Worklist.erase(&constraint);
    constraint.Seq = savedConstraint.sequence;
    if (savedConstraint.inWorklist) {
      if (!generator.PG.Worklist.insert(&constraint).second) {
        failCheckpoint("duplicate PNDiff worklist sequence");
      }
    }
    maximumSequence = std::max(maximumSequence, savedConstraint.sequence);
    hasConstraint = true;
  }
  if (hasConstraint && saved.nextConstraintSequence <= maximumSequence) {
    failCheckpoint("PNDiff next constraint sequence overlaps saved state");
  }
  generator.PG.NextConsSeq = saved.nextConstraintSequence;
}

} // namespace checkpoint_detail

using namespace checkpoint_detail;

void MLsubRecovery::loadPostConstraintState(
    llvm::StringRef directory, llvm::StringRef moduleSHA256Hex) {
  if (directory.empty()) {
    return;
  }
  const auto timing = startCheckpointTiming();
  try {
    if (!MergeEvalDir.empty()) {
      failCheckpoint("MergeEval history is not available in format version 1");
    }
    auto manifest = readManifest(directory);
    validateManifest(manifest, *this, moduleSHA256Hex);
    auto semantic =
        readSemanticState(checkpointPath(directory, kValueMappingFile));
    readPNDiffState(checkpointPath(directory, kPNDiffStateFile), semantic);
    if (semantic.sccs.size() != AG.AllSCCs.size()) {
      failCheckpoint("SCC count mismatch");
    }
    if (semantic.rootCount !=
        static_cast<std::uint64_t>(manifestInteger(manifest, "graph_roots"))) {
      failCheckpoint("mapping/manifest root count mismatch");
    }

    std::ifstream graphInput(checkpointPath(directory, kSimpleTypeGraphFile),
                             std::ios::binary);
    if (!graphInput) {
      failCheckpoint("cannot open simple-type-graph.bin for reading");
    }
    auto graphResult = binarysub::readSimpleTypeGraphSnapshot(graphInput);
    if (!graphResult) {
      failCheckpoint(graphResult.error().msg);
    }
    auto graph = std::move(graphResult.value());
    if (graph.roots.size() != semantic.rootCount ||
        graph.nodes.size() !=
            static_cast<std::uint64_t>(
                manifestInteger(manifest, "graph_nodes"))) {
      failCheckpoint("graph statistics do not match manifest/mapping");
    }

    auto restoredResult = binarysub::restoreSimpleTypeGraphSnapshot(
        binarysub::globalTypeContext(), graph);
    if (!restoredResult) {
      failCheckpoint(restoredResult.error().msg);
    }
    auto roots = std::move(restoredResult.value());
    auto resolvedValues = resolveValueSelectors(Mod, semantic.selectors);

    MemoryType = rootAt(roots, semantic.memoryRoot, false, "memory");
    StorageType = rootAt(roots, semantic.storageRoot, true, "storage");
    StorageFields.clear();
    for (const auto &[name, root] : semantic.storageFields) {
      if (!StorageFields.emplace(name, rootAt(roots, root, false,
                                              "storage field"))
               .second) {
        failCheckpoint("duplicate storage field name");
      }
    }

    for (std::size_t index = 0; index < AG.AllSCCs.size(); ++index) {
      auto &data = AG.AllSCCs[index];
      const auto &saved = semantic.sccs[index];
      if (data.SCCName != saved.name || data.level != saved.level ||
          stableFunctionList(data) != saved.functions) {
        failCheckpoint("SCC identity mismatch at index " +
                       std::to_string(index));
      }

      std::set<llvm::Function *> opaqueBodies;
      for (auto *function : data.SCCSet) {
        if (isOpaqueBody(*function)) {
          opaqueBodies.insert(function);
        }
      }
      data.Generator = std::make_shared<ConstraintsGenerator>(
          data.SCCName, PointerSize, data.SCCSet, MemoryType, StorageType,
          &StorageFields, data.level, BinarysubTraceFile.get(), nullptr,
          EnableStructPtrLoadStoreMerge, std::move(opaqueBodies));
      auto &generator = *data.Generator;

      for (const auto &mapping : saved.values) {
        const auto &value = valueAt(resolvedValues, mapping.value, "V2N");
        auto type = rootAt(roots, mapping.root, false, "V2N");
        if (!generator.V2N.insert(value, type).second) {
          failCheckpoint("duplicate V2N value in SCC " + data.SCCName);
        }
        generator.attachExternalValueHandle(type, value);
      }
      for (auto valueId : saved.contraValues) {
        generator.ContraVariantValues.insert(
            valueAt(resolvedValues, valueId, "contra value"));
      }
      for (const auto &origin : saved.origins) {
        auto &target = generator.OriginalVariableSources[origin.variableId];
        for (auto valueId : origin.values) {
          target.insert(valueAt(resolvedValues, valueId, "origin value"));
        }
      }
      for (const auto &store : saved.stores) {
        const auto &address =
            valueAt(resolvedValues, store.address, "EVM store address");
        const auto &sourceValue =
            valueAt(resolvedValues, store.source, "EVM store source");
        auto pointer = std::get_if<llvm::Value *>(&sourceValue);
        auto *source = pointer == nullptr
                           ? nullptr
                           : llvm::dyn_cast_or_null<llvm::Instruction>(*pointer);
        if (source == nullptr) {
          failCheckpoint("EVM store source is not an instruction");
        }
        generator.EVMStoreAccesses.StoresByAddr[address].push_back(RecordedStore{
            .Addr = address,
            .ValueTy = nullptr,
            .BitSize = store.bitSize,
            .Source = source,
        });
      }
      restorePNDiffState(generator, saved.pndiff, resolvedValues);
    }

    LoadedPostConstraintState = true;
    llvm::errs() << "[post-constraint-checkpoint] action=load directory="
                 << directory << " ir_sha256=" << moduleSHA256Hex
                 << " sccs=" << semantic.sccs.size()
                 << " graph_nodes=" << graph.nodes.size()
                 << " graph_roots=" << graph.roots.size()
                 << " values=" << semantic.selectors.size()
                 << " bottom_up_skipped=true top_down_skipped=true"
                    " pndiff_state_restored=true";
    printCheckpointTiming(timing);
    llvm::errs() << "\n";
  } catch (const CheckpointFailure &failure) {
    llvm::errs() << "Error: cannot load post-constraint checkpoint: "
                 << failure.what() << "\n";
    std::abort();
  }
}

} // namespace notdec::mlsub
