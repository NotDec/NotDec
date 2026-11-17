// Write side of the post-constraint checkpoint: collect the saved state,
// serialize the value-mapping/pndiff binaries, build the manifest and
// install it atomically.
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

// Intern every ExtValuePtr exactly once. The ordered selector table is the
// checkpoint-local ValueId namespace; runtime pointers remain process-local.
class ValueCatalog {
public:
  void add(const ExtValuePtr &value) {
    auto selector = makeValueSelector(value);
    auto [position, inserted] = Values.emplace(selector, value);
    if (!inserted && !sameExtValue(position->second, value)) {
      failCheckpoint("stable value selector collision: " + selector.stable);
    }
  }

  void finalize() {
    Selectors.clear();
    Ids.clear();
    Selectors.reserve(Values.size());
    std::uint64_t id = 0;
    for (const auto &[selector, value] : Values) {
      (void)value;
      Selectors.push_back(selector);
      Ids.emplace(selector, id++);
    }
  }

  std::uint64_t id(const ExtValuePtr &value) const {
    auto found = Ids.find(makeValueSelector(value));
    if (found == Ids.end()) {
      failCheckpoint("value was not interned before mapping serialization");
    }
    return found->second;
  }

  const std::vector<ValueSelector> &selectors() const { return Selectors; }

private:
  std::map<ValueSelector, ExtValuePtr> Values;
  std::map<ValueSelector, std::uint64_t> Ids;
  std::vector<ValueSelector> Selectors;
};

// Root IDs are shared by semantic mappings and the binarysub graph snapshot.
// Deduplicating them here preserves aliases between SCCs and global roots.
class RootCatalog {
public:
  std::uint64_t add(SimpleType type) {
    if (!type) {
      return kNullCheckpointId;
    }
    auto [position, inserted] = Ids.emplace(type.get(), Roots.size());
    if (inserted) {
      Roots.push_back(type);
    }
    return position->second;
  }

  const std::vector<SimpleType> &roots() const { return Roots; }

private:
  std::unordered_map<const binarysub::TypeNode *, std::uint64_t> Ids;
  std::vector<SimpleType> Roots;
};

class BinaryWriter {
public:
  explicit BinaryWriter(llvm::StringRef path)
      : Label(path.str()), Output(Label, std::ios::binary | std::ios::trunc) {
    if (!Output) {
      failCheckpoint("cannot open " + path.str() + " for writing");
    }
  }

  void bytes(const char *data, std::size_t size) {
    Output.write(data, size);
    check();
  }

  template <typename UInt> void integer(UInt value) {
    static_assert(std::is_unsigned_v<UInt>);
    std::array<char, sizeof(UInt)> data{};
    for (std::size_t index = 0; index < data.size(); ++index) {
      data[index] = static_cast<char>(value & 0xffU);
      value >>= 8U;
    }
    bytes(data.data(), data.size());
  }

  void string(const std::string &value) {
    integer<std::uint64_t>(value.size());
    bytes(value.data(), value.size());
  }

  template <typename Range, typename WriteElement>
  void vector(const Range &range, WriteElement writeElement) {
    integer<std::uint64_t>(range.size());
    for (const auto &element : range) {
      writeElement(element);
    }
  }

  void finish() {
    Output.flush();
    check();
  }

private:
  void check() {
    if (!Output) {
      failCheckpoint("failed while writing " + Label);
    }
  }

  std::string Label;
  std::ofstream Output;
};

template <typename T, typename Key>
void sortBySelector(std::vector<T> &values, Key key) {
  std::sort(values.begin(), values.end(), [&](const T &left, const T &right) {
    return makeValueSelector(key(left)) < makeValueSelector(key(right));
  });
}

SavedPNDiffState collectPNDiffState(const ConstraintsGenerator &generator,
                                    ValueCatalog &values) {
  SavedPNDiffState saved;
  saved.nextConstraintSequence = generator.PG.NextConsSeq;

  for (const auto &[node, handles] : generator.PG.PNIMap.rev()) {
    if (node == nullptr || handles.empty()) {
      failCheckpoint("PNDiff contains an empty equivalence class");
    }
    SavedPNDiffNode savedNode;
    savedNode.id = node->getId();
    savedNode.latticeType = node->getLatticeTy().str();
    savedNode.conflict = node->isConflict();
    for (PNIValue handle : handles) {
      const auto &value = generator.getPNIExtValue(handle);
      savedNode.values.push_back(value);
      values.add(value);
    }
    sortBySelector(savedNode.values,
                   [](const ExtValuePtr &value) -> const ExtValuePtr & {
                     return value;
                   });
    saved.nodes.push_back(std::move(savedNode));
  }
  if (saved.nodes.size() != generator.PG.PNINodes.size()) {
    failCheckpoint("PNDiff contains an unmapped live node");
  }
  std::sort(saved.nodes.begin(), saved.nodes.end(),
            [](const SavedPNDiffNode &left, const SavedPNDiffNode &right) {
              return std::make_tuple(makeValueSelector(left.values.front()),
                                     left.id, left.latticeType, left.conflict) <
                     std::make_tuple(makeValueSelector(right.values.front()),
                                     right.id, right.latticeType,
                                     right.conflict);
            });

  for (const auto &constraint : generator.PG.Constraints) {
    SavedPNDiffConstraint savedConstraint;
    savedConstraint.isAdd = constraint.isAdd();
    savedConstraint.sequence = constraint.Seq;
    savedConstraint.inWorklist =
        generator.PG.Worklist.count(const_cast<ConsNode *>(&constraint)) != 0;
    auto handles = constraint.getNodes();
    for (std::size_t index = 0; index < handles.size(); ++index) {
      savedConstraint.values[index] = generator.getPNIExtValue(handles[index]);
      values.add(savedConstraint.values[index]);
    }
    if (constraint.getInst() != nullptr) {
      auto *instruction =
          static_cast<llvm::Instruction *>(constraint.getInst());
      savedConstraint.instruction = ExtValuePtr(instruction);
      values.add(*savedConstraint.instruction);
    }
    saved.constraints.push_back(std::move(savedConstraint));
  }
  std::sort(saved.constraints.begin(), saved.constraints.end(),
            [](const SavedPNDiffConstraint &left,
               const SavedPNDiffConstraint &right) {
              return left.sequence < right.sequence;
            });
  return saved;
}

SavedSemanticState collectSemanticState(const AllGraphs &graphs,
                                        SimpleType memoryType,
                                        SimpleType storageType,
                                        const std::map<std::string, SimpleType>
                                            &storageFields,
                                        RootCatalog &roots,
                                        ValueCatalog &values) {
  SavedSemanticState state;
  state.memoryRoot = roots.add(memoryType);
  state.storageRoot = roots.add(storageType);
  for (const auto &[name, type] : storageFields) {
    state.storageFields.emplace_back(name, roots.add(type));
  }

  state.sccs.reserve(graphs.AllSCCs.size());
  for (const auto &data : graphs.AllSCCs) {
    if (!data.Generator) {
      failCheckpoint("SCC has no completed ConstraintsGenerator: " +
                     data.SCCName);
    }
    const auto &generator = *data.Generator;
    if (!generator.unhandledCalls.empty()) {
      failCheckpoint("SCC still has unhandled calls: " + data.SCCName);
    }

    SavedSCC saved;
    saved.name = data.SCCName;
    saved.level = data.level;
    saved.functions = stableFunctionList(data);
    saved.values.reserve(generator.V2N.size());
    for (const auto &[value, type] : generator.V2N) {
      saved.values.push_back({value, roots.add(type)});
      values.add(value);
    }
    sortBySelector(saved.values,
                   [](const SavedValueMapping &mapping) -> const ExtValuePtr & {
                     return mapping.value;
                   });

    saved.contraValues.assign(generator.ContraVariantValues.begin(),
                              generator.ContraVariantValues.end());
    for (const auto &value : saved.contraValues) {
      values.add(value);
    }
    sortBySelector(saved.contraValues,
                   [](const ExtValuePtr &value) -> const ExtValuePtr & {
                     return value;
                   });

    for (const auto &[variableId, sourceValues] :
         generator.OriginalVariableSources) {
      SavedOriginMapping origin;
      origin.variableId = variableId;
      origin.values.assign(sourceValues.begin(), sourceValues.end());
      for (const auto &value : origin.values) {
        values.add(value);
      }
      sortBySelector(origin.values,
                     [](const ExtValuePtr &value) -> const ExtValuePtr & {
                       return value;
                     });
      saved.origins.push_back(std::move(origin));
    }

    for (const auto &[address, records] : generator.EVMStoreAccesses.StoresByAddr) {
      for (const auto &record : records) {
        if (record.Source == nullptr) {
          failCheckpoint("EVM store record has no source instruction");
        }
        SavedStore store{record.Addr, ExtValuePtr(record.Source), record.BitSize};
        saved.stores.push_back(store);
        values.add(store.address);
        values.add(store.source);
      }
    }
    std::sort(saved.stores.begin(), saved.stores.end(),
              [](const SavedStore &left, const SavedStore &right) {
                return std::make_tuple(makeValueSelector(left.address),
                                       makeValueSelector(left.source),
                                       left.bitSize) <
                       std::make_tuple(makeValueSelector(right.address),
                                       makeValueSelector(right.source),
                                       right.bitSize);
              });
    saved.pndiff = collectPNDiffState(generator, values);
    state.sccs.push_back(std::move(saved));
  }

  values.finalize();
  state.selectors = values.selectors();
  state.rootCount = roots.roots().size();
  return state;
}

void writeSemanticState(llvm::StringRef path, const SavedSemanticState &state,
                        const ValueCatalog &catalog) {
  BinaryWriter writer(path);
  writer.bytes(kValueMappingMagic.data(), kValueMappingMagic.size());
  writer.integer<std::uint32_t>(kValueMappingFormatVersion);
  writer.integer<std::uint64_t>(state.rootCount);
  writer.integer<std::uint64_t>(state.memoryRoot);
  writer.integer<std::uint64_t>(state.storageRoot);
  writer.vector(state.storageFields, [&](const auto &field) {
    writer.string(field.first);
    writer.integer<std::uint64_t>(field.second);
  });
  writer.vector(state.selectors, [&](const ValueSelector &selector) {
    writer.integer<std::uint8_t>(static_cast<std::uint8_t>(selector.kind));
    writer.string(selector.stable);
    writer.string(selector.type);
  });
  writer.vector(state.sccs, [&](const SavedSCC &scc) {
    writer.string(scc.name);
    writer.integer<std::uint32_t>(scc.level);
    writer.vector(scc.functions,
                  [&](const std::string &function) { writer.string(function); });
    writer.vector(scc.values, [&](const SavedValueMapping &mapping) {
      writer.integer<std::uint64_t>(catalog.id(mapping.value));
      writer.integer<std::uint64_t>(mapping.root);
    });
    writer.vector(scc.contraValues, [&](const ExtValuePtr &value) {
      writer.integer<std::uint64_t>(catalog.id(value));
    });
    writer.vector(scc.origins, [&](const SavedOriginMapping &origin) {
      writer.integer<std::uint32_t>(origin.variableId);
      writer.vector(origin.values, [&](const ExtValuePtr &value) {
        writer.integer<std::uint64_t>(catalog.id(value));
      });
    });
    writer.vector(scc.stores, [&](const SavedStore &store) {
      writer.integer<std::uint64_t>(catalog.id(store.address));
      writer.integer<std::uint64_t>(catalog.id(store.source));
      writer.integer<std::uint32_t>(store.bitSize);
    });
  });
  writer.finish();
}

void writePNDiffState(llvm::StringRef path, const SavedSemanticState &state,
                      const ValueCatalog &catalog) {
  BinaryWriter writer(path);
  writer.bytes(kPNDiffStateMagic.data(), kPNDiffStateMagic.size());
  writer.integer<std::uint32_t>(kPNDiffStateFormatVersion);
  writer.vector(state.sccs, [&](const SavedSCC &scc) {
    writer.integer<std::uint64_t>(scc.pndiff.nextConstraintSequence);
    writer.vector(scc.pndiff.nodes, [&](const SavedPNDiffNode &node) {
      writer.integer<std::uint64_t>(node.id);
      writer.string(node.latticeType);
      writer.integer<std::uint8_t>(node.conflict);
      writer.vector(node.values, [&](const ExtValuePtr &value) {
        writer.integer<std::uint64_t>(catalog.id(value));
      });
    });
    writer.vector(scc.pndiff.constraints,
                  [&](const SavedPNDiffConstraint &constraint) {
      writer.integer<std::uint8_t>(constraint.isAdd);
      writer.integer<std::uint64_t>(constraint.sequence);
      writer.integer<std::uint8_t>(constraint.inWorklist);
      for (const auto &value : constraint.values) {
        writer.integer<std::uint64_t>(catalog.id(value));
      }
      writer.integer<std::uint64_t>(
          constraint.instruction ? catalog.id(*constraint.instruction)
                                 : kNullCheckpointId);
    });
  });
  writer.finish();
}

llvm::json::Value buildManifest(
    const MLsubRecovery &recovery, llvm::StringRef moduleSHA256Hex,
    const binarysub::SimpleTypeGraphSnapshot &graph,
    const SavedSemanticState &semantic) {
  std::uint64_t lowerEdges = 0;
  std::uint64_t upperEdges = 0;
  std::uint64_t structuralEdges = 0;
  for (const auto &node : graph.nodes) {
    if (node.kind == binarysub::SimpleTypeSnapshotNodeKind::Variable) {
      lowerEdges += node.lowerBounds.size();
      upperEdges += node.upperBounds.size();
    } else if (node.kind == binarysub::SimpleTypeSnapshotNodeKind::Function) {
      structuralEdges += node.functionArgs.size() +
                         (node.functionResult !=
                          binarysub::kNullSimpleTypeSnapshotNodeId);
    } else if (node.kind == binarysub::SimpleTypeSnapshotNodeKind::MemObject) {
      structuralEdges += node.fields.size() + node.directLoad.has_value() +
                         node.directStore.has_value();
    }
  }

  llvm::json::Object manifest;
  manifest["format_version"] = static_cast<std::int64_t>(kCheckpointFormatVersion);
  manifest["stage"] = "post-constraint/pre-simplify";
  manifest["ir_sha256"] = moduleSHA256Hex.str();
  manifest["data_layout"] = recovery.getCheckpointDataLayout().str();
  manifest["target_triple"] =
      recovery.getCheckpointModule().getTargetTriple().str();
  manifest["pointer_size_bits"] =
      static_cast<std::int64_t>(recovery.getCheckpointPointerSize());
  manifest["tr_level"] =
      static_cast<std::int64_t>(recovery.getCheckpointTypeRecoveryLevel());
  manifest["binarysub_state_abi"] =
      static_cast<std::int64_t>(kBinarysubStateABI);
  manifest["binarysub_snapshot_version"] =
      static_cast<std::int64_t>(graph.formatVersion);
  manifest["value_mapping_version"] =
      static_cast<std::int64_t>(kValueMappingFormatVersion);
  manifest["pndiff_state_version"] =
      static_cast<std::int64_t>(kPNDiffStateFormatVersion);
  manifest["configuration_sha256"] =
      checkpointConfigurationDigest(recovery);
  manifest["scc_count"] = static_cast<std::int64_t>(semantic.sccs.size());
  manifest["graph_nodes"] = static_cast<std::int64_t>(graph.nodes.size());
  manifest["graph_roots"] = static_cast<std::int64_t>(graph.roots.size());
  manifest["lower_bound_edges"] = static_cast<std::int64_t>(lowerEdges);
  manifest["upper_bound_edges"] = static_cast<std::int64_t>(upperEdges);
  manifest["structural_edges"] = static_cast<std::int64_t>(structuralEdges);
  manifest["value_count"] = static_cast<std::int64_t>(semantic.selectors.size());
  manifest["pndiff_state_saved"] = true;
  manifest["merge_eval_history_saved"] = false;
  manifest["files"] = llvm::json::Array{
      kInputIRFile.str(), kInputBitcodeFile.str(), kSimpleTypeGraphFile.str(),
      kValueMappingFile.str(), kPNDiffStateFile.str()};
  return llvm::json::Value(std::move(manifest));
}

} // namespace checkpoint_detail

using namespace checkpoint_detail;

void MLsubRecovery::savePostConstraintState(
    llvm::StringRef directory, llvm::StringRef moduleSHA256Hex) {
  if (directory.empty()) {
    return;
  }
  const auto timing = startCheckpointTiming();
  if (llvm::sys::fs::exists(directory)) {
    llvm::errs() << "Error: checkpoint target already exists: " << directory
                 << "\n";
    std::abort();
  }

  llvm::SmallString<256> parent(llvm::sys::path::parent_path(directory));
  if (!parent.empty()) {
    if (auto error = llvm::sys::fs::create_directories(parent)) {
      llvm::errs() << "Error: cannot create checkpoint parent directory "
                   << parent << ": " << error.message() << "\n";
      std::abort();
    }
  }

  llvm::SmallString<256> temporary;
  if (auto error = llvm::sys::fs::createUniqueDirectory(
          directory.str() + ".tmp", temporary)) {
    llvm::errs() << "Error: cannot create checkpoint temporary directory: "
                 << error.message() << "\n";
    std::abort();
  }

  try {
    RootCatalog roots;
    ValueCatalog values;
    auto semantic = collectSemanticState(AG, MemoryType, StorageType,
                                         StorageFields, roots, values);
    auto graphResult = binarysub::createSimpleTypeGraphSnapshot(
        binarysub::globalTypeContext(), roots.roots());
    if (!graphResult) {
      failCheckpoint(graphResult.error().msg);
    }
    auto graph = std::move(graphResult.value());

    writeTextFile(checkpointPath(temporary, kInputIRFile), renderModule(Mod));
    writeBitcodeFile(Mod, checkpointPath(temporary, kInputBitcodeFile));
    {
      std::ofstream output(checkpointPath(temporary, kSimpleTypeGraphFile),
                           std::ios::binary | std::ios::trunc);
      if (!output) {
        failCheckpoint("cannot open simple-type-graph.bin for writing");
      }
      auto result = binarysub::writeSimpleTypeGraphSnapshot(output, graph);
      if (!result) {
        failCheckpoint(result.error().msg);
      }
    }
    writeSemanticState(checkpointPath(temporary, kValueMappingFile), semantic,
                       values);
    writePNDiffState(checkpointPath(temporary, kPNDiffStateFile), semantic,
                     values);
    writeTextFile(checkpointPath(temporary, kManifestFile),
                  llvm::formatv("{0:2}\n", buildManifest(
                                                   *this, moduleSHA256Hex,
                                                   graph, semantic))
                      .str());

    if (auto error = llvm::sys::fs::rename(temporary, directory)) {
      failCheckpoint("cannot publish checkpoint directory: " +
                     error.message());
    }
    llvm::errs() << "[post-constraint-checkpoint] action=save directory="
                 << directory << " ir_sha256=" << moduleSHA256Hex
                 << " sccs=" << semantic.sccs.size()
                 << " graph_nodes=" << graph.nodes.size()
                 << " graph_roots=" << graph.roots.size()
                 << " values=" << semantic.selectors.size();
    printCheckpointTiming(timing);
    llvm::errs() << "\n";
  } catch (const CheckpointFailure &failure) {
    llvm::sys::fs::remove_directories(temporary);
    llvm::errs() << "Error: cannot save post-constraint checkpoint: "
                 << failure.what() << "\n";
    std::abort();
  }
}

} // namespace notdec::mlsub
