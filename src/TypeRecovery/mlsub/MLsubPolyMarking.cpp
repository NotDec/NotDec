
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

// 多态标记输入：识别 malloc 家族的 wrapper（返回分配值的转发函数），
// 以及把内建 C 库函数名标记为多态（NOTDEC_POLY_NAME_EXCLUDE 可剔除单项）。

void MLsubRecovery::detectMallocWrappers(llvm::Module &M) {
  DetectedMallocWrappers.clear();
  std::vector<std::pair<std::string, std::string>> Rows;

  bool Discovered = true;
  while (Discovered) {
    Discovered = false;
    for (auto &F : M) {
    if (DetectedMallocWrappers.count(&F) != 0) {
      continue;
    }
    auto *Alloc = getGenericMallocWrapperAllocator(F);
    if (Alloc == nullptr) {
      continue;
    }
    Discovered = true;

    F.setMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION,
                  llvm::MDNode::get(F.getContext(), {}));
    DetectedMallocWrappers.insert(&F);
    knownAllocatorWrappers().insert(&F);

    auto AllocName = Alloc->getCalledFunction()->getName().str();
    Rows.push_back({F.getName().str(), AllocName});
    llvm::errs() << "Info: detected generic malloc wrapper: " << F.getName()
                 << " via " << AllocName << "\n";
  }
  }

  if (auto WorkDir = notdec::getWorkDirOpt()) {
    std::error_code EC;
    auto Path = join(*WorkDir, kMallocWrappersFile.str());
    llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
    if (EC) {
      llvm::errs() << "Warning: cannot write " << kMallocWrappersFile << ": "
                   << EC.message() << "\n";
      return;
    }

    Out << "# Generic malloc wrappers detected before SCC partitioning\n";
    if (Rows.empty()) {
      Out << "No generic malloc wrappers detected.\n";
      return;
    }
    for (const auto &[WrapperName, AllocName] : Rows) {
      Out << WrapperName << "\t" << AllocName << "\n";
    }
  }
}

void MLsubRecovery::markBuiltinPolymorphicBufferFunctions(llvm::Module &M) {
  DetectedPolymorphicBufferFunctions.clear();
  std::vector<std::string> Rows;

  for (auto &F : M) {
    if (!F.hasName()) {
      continue;
    }
    if (!isBuiltinPolymorphicBufferFunctionName(F.getName())) {
      continue;
    }

    // These APIs operate on caller-owned buffers or generic object contexts. A
    // single declaration node would otherwise force unrelated callsites to
    // share one formal argument type. Defined functions in the list (e.g. the
    // redis zmalloc family) get the same treatment: the SCC boundary
    // instantiates each callsite independently instead of merging all of them
    // through one function type.
    F.setMetadata(KIND_MLSUB_POLYMORPHIC_FUNCTION,
                  llvm::MDNode::get(F.getContext(), {}));
    DetectedPolymorphicBufferFunctions.insert(&F);
    Rows.push_back(F.getName().str());
    llvm::errs() << "Info: builtin polymorphic buffer function: "
                 << F.getName() << "\n";
  }

  if (auto WorkDir = notdec::getWorkDirOpt()) {
    std::error_code EC;
    auto Path = join(*WorkDir, kPolymorphicBufferFunctionsFile.str());
    llvm::raw_fd_ostream Out(Path, EC, llvm::sys::fs::OF_Text);
    if (EC) {
      llvm::errs() << "Warning: cannot write "
                   << kPolymorphicBufferFunctionsFile << ": "
                   << EC.message() << "\n";
      return;
    }

    Out << "# Builtin generic functions marked polymorphic before SCC "
           "partitioning\n";
    if (Rows.empty()) {
      Out << "No builtin polymorphic buffer functions detected.\n";
      return;
    }
    for (const auto &Name : Rows) {
      Out << Name << "\n";
    }
  }
}

} // namespace notdec::mlsub
