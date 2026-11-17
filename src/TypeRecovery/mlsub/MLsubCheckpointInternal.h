// Declarations shared by the MLsub checkpoint translation units.
// The module is split into support (timing, paths, selectors, stable
// function lists), the binary semantic-state codec, the JSON manifest and
// config digest, and the two public entry points.  Internal to
// src/TypeRecovery/mlsub; not installed.
#ifndef NOTDEC_TYPERECOVERY_MLSUB_CHECKPOINT_INTERNAL_H
#define NOTDEC_TYPERECOVERY_MLSUB_CHECKPOINT_INTERNAL_H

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


namespace notdec::mlsub {
namespace checkpoint_detail {



constexpr std::uint32_t kCheckpointFormatVersion = 1;
constexpr std::uint32_t kValueMappingFormatVersion = 1;
constexpr std::uint32_t kPNDiffStateFormatVersion = 1;
constexpr std::uint32_t kBinarysubStateABI = 1;
constexpr std::uint64_t kNullCheckpointId =
    std::numeric_limits<std::uint64_t>::max();
constexpr std::uint64_t kMaxCheckpointEntries = 1ULL << 31;
constexpr std::uint64_t kMaxCheckpointStringBytes = 1ULL << 26;
constexpr std::array<char, 8> kValueMappingMagic = {'N', 'D', 'P', 'C',
                                                    'M', 'A', 'P', '\0'};
constexpr std::array<char, 8> kPNDiffStateMagic = {'N', 'D', 'P', 'C',
                                                   'P', 'N', 'D', '\0'};

constexpr llvm::StringLiteral kManifestFile("manifest.json");
constexpr llvm::StringLiteral kInputIRFile("input.ll");
constexpr llvm::StringLiteral kInputBitcodeFile("input.bc");
constexpr llvm::StringLiteral kSimpleTypeGraphFile("simple-type-graph.bin");
constexpr llvm::StringLiteral kValueMappingFile("value-mapping.bin");
constexpr llvm::StringLiteral kPNDiffStateFile("pndiff-state.bin");

class CheckpointFailure final : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

// Checkpoint timings are process-level because graph restore allocates through

struct CheckpointTiming {
  std::chrono::steady_clock::time_point wallStart;
  std::uint64_t cpuStartUs = 0;
  bool cpuAvailable = false;
};

std::uint64_t timevalToMicroseconds(const timeval &value);

CheckpointTiming startCheckpointTiming();

void printCheckpointTiming(const CheckpointTiming &timing);

[[noreturn]] void failCheckpoint(const std::string &message);

std::string checkpointPath(llvm::StringRef directory, llvm::StringRef file);

std::string sha256(llvm::StringRef content);

std::string renderModule(const llvm::Module &module);

std::string renderType(llvm::Type *type);

std::string readFile(llvm::StringRef path);

std::vector<std::string> stableFunctionList(const SCCData &data);

void writeTextFile(llvm::StringRef path, llvm::StringRef content);

void writeBitcodeFile(const llvm::Module &module, llvm::StringRef path);

std::string hashOptionalFileEnvironment(llvm::StringRef name);

std::string environmentValue(llvm::StringRef name);

enum class ValueSelectorKind : std::uint8_t {
  LLVMValue = 1,
  ReturnValue = 2,
  UConstant = 3,
  ConstantAddr = 4,
  StackObject = 5,
  HeapObject = 6,
};

// The stable text is human-readable and already used by SelectableValues.txt.
// `kind` and `type` remain separate so an accidental textual collision cannot
// turn one ExtValuePtr alternative into another during restore.
struct ValueSelector {
  ValueSelectorKind kind = ValueSelectorKind::LLVMValue;
  std::string stable;
  std::string type;

  bool operator<(const ValueSelector &other) const {
    return std::tie(kind, stable, type) <
           std::tie(other.kind, other.stable, other.type);
  }
  bool operator==(const ValueSelector &other) const {
    return kind == other.kind && stable == other.stable && type == other.type;
  }
};

ValueSelector makeValueSelector(const ExtValuePtr &value);

bool sameExtValue(const ExtValuePtr &left, const ExtValuePtr &right);

// These records are the pointer-free semantic layer above the SimpleType graph.
// They are collected while LLVM pointers are valid, then encoded through the
// ValueCatalog IDs so restore can rebind them to a newly parsed Module.
struct SavedValueMapping {
  ExtValuePtr value;
  std::uint64_t root = kNullCheckpointId;
};

struct SavedOriginMapping {
  std::uint32_t variableId = 0;
  std::vector<ExtValuePtr> values;
};

struct SavedStore {
  ExtValuePtr address;
  ExtValuePtr source;
  std::uint32_t bitSize = 0;
};

// PNDiff nodes are saved by equivalence class rather than by their in-memory
// list address. Every value in one class is rebound to one restored PNINode;
// this preserves DSU semantics without serializing opaque PNIValue handles.
struct SavedPNDiffNode {
  unsigned long id = 0;
  std::string latticeType;
  bool conflict = false;
  std::vector<ExtValuePtr> values;
};

struct SavedPNDiffConstraint {
  bool isAdd = false;
  std::size_t sequence = 0;
  bool inWorklist = false;
  std::array<ExtValuePtr, 3> values;
  std::optional<ExtValuePtr> instruction;
};

struct SavedPNDiffState {
  std::size_t nextConstraintSequence = 0;
  std::vector<SavedPNDiffNode> nodes;
  std::vector<SavedPNDiffConstraint> constraints;
};

struct SavedSCC {
  std::string name;
  std::uint32_t level = 0;
  std::vector<std::string> functions;
  std::vector<SavedValueMapping> values;
  std::vector<ExtValuePtr> contraValues;
  std::vector<SavedOriginMapping> origins;
  std::vector<SavedStore> stores;
  SavedPNDiffState pndiff;
};

struct SavedSemanticState {
  std::uint64_t rootCount = 0;
  std::uint64_t memoryRoot = kNullCheckpointId;
  std::uint64_t storageRoot = kNullCheckpointId;
  std::vector<std::pair<std::string, std::uint64_t>> storageFields;
  std::vector<ValueSelector> selectors;
  std::vector<SavedSCC> sccs;
};

struct LoadedValueMapping {
  std::uint64_t value = kNullCheckpointId;
  std::uint64_t root = kNullCheckpointId;
};

struct LoadedOriginMapping {
  std::uint32_t variableId = 0;
  std::vector<std::uint64_t> values;
};

struct LoadedStore {
  std::uint64_t address = kNullCheckpointId;
  std::uint64_t source = kNullCheckpointId;
  std::uint32_t bitSize = 0;
};

struct LoadedPNDiffNode {
  std::uint64_t id = 0;
  std::string latticeType;
  bool conflict = false;
  std::vector<std::uint64_t> values;
};

struct LoadedPNDiffConstraint {
  bool isAdd = false;
  std::uint64_t sequence = 0;
  bool inWorklist = false;
  std::array<std::uint64_t, 3> values{};
  std::uint64_t instruction = kNullCheckpointId;
};

struct LoadedPNDiffState {
  std::uint64_t nextConstraintSequence = 0;
  std::vector<LoadedPNDiffNode> nodes;
  std::vector<LoadedPNDiffConstraint> constraints;
};

struct LoadedSCC {
  std::string name;
  std::uint32_t level = 0;
  std::vector<std::string> functions;
  std::vector<LoadedValueMapping> values;
  std::vector<std::uint64_t> contraValues;
  std::vector<LoadedOriginMapping> origins;
  std::vector<LoadedStore> stores;
  LoadedPNDiffState pndiff;
};

struct LoadedSemanticState {
  std::uint64_t rootCount = 0;
  std::uint64_t memoryRoot = kNullCheckpointId;
  std::uint64_t storageRoot = kNullCheckpointId;
  std::vector<std::pair<std::string, std::uint64_t>> storageFields;
  std::vector<ValueSelector> selectors;
  std::vector<LoadedSCC> sccs;
};

std::string checkpointConfigurationDigest(const MLsubRecovery &recovery);

} // namespace checkpoint_detail
} // namespace notdec::mlsub

#endif
