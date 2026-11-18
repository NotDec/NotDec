// Timing, path/file helpers, the ExtValuePtr selector and the stable
// function list shared by the checkpoint codec and manifest sides.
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

std::uint64_t timevalToMicroseconds(const timeval &value) {
  return static_cast<std::uint64_t>(value.tv_sec) * 1000000ULL +
         static_cast<std::uint64_t>(value.tv_usec);
}

CheckpointTiming startCheckpointTiming() {
  CheckpointTiming timing{.wallStart = std::chrono::steady_clock::now()};
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) == 0) {
    timing.cpuStartUs = timevalToMicroseconds(usage.ru_utime) +
                        timevalToMicroseconds(usage.ru_stime);
    timing.cpuAvailable = true;
  }
  return timing;
}

void printCheckpointTiming(const CheckpointTiming &timing) {
  const auto wallMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - timing.wallStart)
                          .count();
  rusage usage{};
  if (getrusage(RUSAGE_SELF, &usage) != 0) {
    llvm::errs() << " wall_ms=" << wallMs
                 << " cpu_ms=unavailable peak_rss_kib=unavailable";
    return;
  }
  const auto cpuEndUs = timevalToMicroseconds(usage.ru_utime) +
                        timevalToMicroseconds(usage.ru_stime);
  llvm::errs() << " wall_ms=" << wallMs << " cpu_ms=";
  if (timing.cpuAvailable && cpuEndUs >= timing.cpuStartUs) {
    llvm::errs() << (cpuEndUs - timing.cpuStartUs) / 1000ULL;
  } else {
    llvm::errs() << "unavailable";
  }
#if defined(__APPLE__)
  llvm::errs() << " peak_rss_kib=" << usage.ru_maxrss / 1024;
#else
  llvm::errs() << " peak_rss_kib=" << usage.ru_maxrss;
#endif
}

[[noreturn]] void failCheckpoint(const std::string &message) {
  throw CheckpointFailure(message);
}

std::string checkpointPath(llvm::StringRef directory, llvm::StringRef file) {
  llvm::SmallString<256> path(directory);
  llvm::sys::path::append(path, file);
  return path.str().str();
}

std::string sha256(llvm::StringRef content) {
  llvm::SHA256 hash;
  hash.update(content);
  return llvm::toHex(hash.final(), true);
}

std::string renderModule(const llvm::Module &module) {
  std::string text;
  llvm::raw_string_ostream output(text);
  module.print(output, nullptr);
  output.flush();
  return text;
}

std::string readFile(llvm::StringRef path) {
  auto buffer = llvm::MemoryBuffer::getFile(path, false);
  if (!buffer) {
    failCheckpoint("cannot read " + path.str() + ": " +
                   buffer.getError().message());
  }
  return (*buffer)->getBuffer().str();
}

std::vector<std::string> stableFunctionList(const SCCData &data) {
  std::vector<std::string> result;
  result.reserve(data.SCCSet.size());
  for (auto *function : data.SCCSet) {
    result.push_back(toStableString(ExtValuePtr(function)));
  }
  std::sort(result.begin(), result.end());
  return result;
}

void writeTextFile(llvm::StringRef path, llvm::StringRef content) {
  std::error_code error;
  llvm::raw_fd_ostream output(path, error, llvm::sys::fs::OF_Text);
  if (error) {
    failCheckpoint("cannot write " + path.str() + ": " + error.message());
  }
  output << content;
  output.flush();
  if (output.has_error()) {
    failCheckpoint("failed while writing " + path.str());
  }
}

void writeBitcodeFile(const llvm::Module &module, llvm::StringRef path) {
  std::error_code error;
  llvm::raw_fd_ostream output(path, error, llvm::sys::fs::OF_None);
  if (error) {
    failCheckpoint("cannot write " + path.str() + ": " + error.message());
  }
  llvm::WriteBitcodeToFile(module, output);
  output.flush();
  if (output.has_error()) {
    failCheckpoint("failed while writing " + path.str());
  }
}

std::string hashOptionalFileEnvironment(llvm::StringRef name) {
  const char *path = std::getenv(name.data());
  if (path == nullptr || *path == '\0') {
    return "<unset>";
  }
  return sha256(readFile(path));
}

std::string environmentValue(llvm::StringRef name) {
  const char *value = std::getenv(name.data());
  return value == nullptr ? "<unset>" : std::string(value);
}

ValueSelector makeValueSelector(const ExtValuePtr &value) {
  ValueSelector selector;
  std::string error;
  if (!tryMakeValueSelector(value, selector, error)) {
    failCheckpoint(error);
  }
  return selector;
}

} // namespace checkpoint_detail
} // namespace notdec::mlsub
