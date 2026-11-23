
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

// 多态调用证据：调用点类型的"结构形状"（与变量 id 无关的 FNV 哈希）、
// 多态候选记录，以及候选报告写出。
//
// 从 MLsubRecovery.cpp 拆出来的：PolyShape/polyMix/polyTypeShape 只在本 TU 使用；
// recordPolyCallEvidence / writePolyCallEvidenceReport 是类成员，声明在头里。

namespace {

// Structural, variable-id-independent shape of a call-site type.  Two callers
// that pass the same pointee layout produce the same string even though their
// type variables have different ids/levels; this is what the polymorphic
// candidate report counts.  Depth and bound-count caps keep pathological
// graphs from producing unbounded strings.
struct PolyShape {
  std::uint64_t Hash = 1469598103934665603ULL; // FNV-1a offset basis
  bool HasRecord = false;
};

inline void polyMix(PolyShape &Shape, std::uint64_t Value) {
  Shape.Hash ^= Value;
  Shape.Hash *= 1099511628211ULL; // FNV-1a prime
}

inline void polyMixString(PolyShape &Shape, llvm::StringRef Text) {
  for (char C : Text) {
    polyMix(Shape, static_cast<unsigned char>(C));
  }
  polyMix(Shape, 0xFF);
}

// Low-cost structural fingerprint of a call-site type.  Variables hash by size
// and by the fingerprints of up to six bounds (sorted, so bound order does not
// matter); records hash by field count and up to eight field fingerprints.
// The depth is capped at 2: enough to distinguish pointee layouts, cheap
// enough to run on every deferred call.  HasRecord tells the report whether
// the shape contains a record or function, which filters primitive-width
// noise from the candidate list.
PolyShape polyTypeShape(const SimpleType &Ty, unsigned Depth,
                        std::set<const binarysub::TypeNode *> &Seen) {
  PolyShape Shape;
  if (!Ty) {
    polyMix(Shape, 0xFFFFFFFFFFFFFFFFULL);
    return Shape;
  }
  if (Depth > 2) {
    polyMix(Shape, 0xFFFFFFFFFFFFFFFEULL);
    return Shape;
  }
  auto Resolved = binarysub::resolve_variable(Ty);
  if (Resolved.get() != Ty.get()) {
    return polyTypeShape(Resolved, Depth, Seen);
  }
  if (auto *P = Ty->getAsTPrimitive()) {
    polyMixString(Shape, P->name);
    polyMix(Shape, P->size);
    return Shape;
  }
  if (auto *V = Ty->getAsVariableState()) {
    if (!Seen.insert(Ty.get()).second) {
      polyMix(Shape, 0xFFFFFFFFFFFFFFFDULL);
      Shape.HasRecord = true;
      return Shape;
    }
    polyMix(Shape, V->size);
    std::vector<PolyShape> Bounds;
    Bounds.reserve(V->lowerBounds.size() + V->upperBounds.size());
    for (const auto &B : V->lowerBounds) {
      Bounds.push_back(polyTypeShape(B, Depth + 1, Seen));
    }
    for (const auto &B : V->upperBounds) {
      Bounds.push_back(polyTypeShape(B, Depth + 1, Seen));
    }
    std::sort(Bounds.begin(), Bounds.end(),
              [](const PolyShape &A, const PolyShape &B) {
                return A.Hash < B.Hash;
              });
    Bounds.erase(std::unique(Bounds.begin(), Bounds.end(),
                             [](const PolyShape &A, const PolyShape &B) {
                               return A.Hash == B.Hash;
                             }),
                 Bounds.end());
    if (Bounds.size() > 6) {
      Bounds.resize(6);
    }
    for (const PolyShape &B : Bounds) {
      polyMix(Shape, B.Hash);
      polyMix(Shape, 0xABCDEFULL);
      Shape.HasRecord |= B.HasRecord;
    }
    Seen.erase(Ty.get());
    return Shape;
  }
  if (auto *F = Ty->getAsTFunction()) {
    Shape.HasRecord = true;
    polyMix(Shape, F->args.size());
    for (std::size_t I = 0; I < F->args.size() && I < 8; ++I) {
      polyMix(Shape, polyTypeShape(F->args[I], Depth + 1, Seen).Hash);
    }
    polyMix(Shape, polyTypeShape(F->result, Depth + 1, Seen).Hash);
    return Shape;
  }
  if (auto *M = Ty->getAsTMemObject()) {
    Shape.HasRecord = true;
    polyMix(Shape, M->fields.size());
    std::vector<std::uint64_t> Fields;
    Fields.reserve(M->fields.size());
    for (const auto &[Name, FieldTy] : M->fields) {
      PolyShape FieldShape = polyTypeShape(FieldTy, Depth + 1, Seen);
      polyMixString(Shape, Name);
      Fields.push_back(FieldShape.Hash);
    }
    std::sort(Fields.begin(), Fields.end());
    if (Fields.size() > 8) {
      Fields.resize(8);
    }
    for (std::uint64_t Hash : Fields) {
      polyMix(Shape, Hash);
    }
    if (M->directLoad) {
      polyMix(Shape, M->directLoad->Size);
    }
    if (M->directStore) {
      polyMix(Shape, M->directStore->Size);
    }
    return Shape;
  }
  polyMix(Shape, 0xFFFFFFFFFFFFFFFCULL);
  return Shape;
}

} // namespace

void MLsubRecovery::recordPolyCallEvidence(llvm::Function &Target,
                                           const SimpleType &ActualFunc) {
  auto Resolved = binarysub::resolve_variable(ActualFunc);
  auto *Fn = Resolved ? Resolved->getAsTFunction() : nullptr;
  if (Fn == nullptr) {
    return;
  }
  auto Record = [&](int Position, const SimpleType &Arg) {
    if (!Arg) {
      return;
    }
    std::set<const binarysub::TypeNode *> Seen;
    PolyShape Shape = polyTypeShape(Arg, 0, Seen);
    std::string Key = (Shape.HasRecord ? "r" : "v");
    Key += std::to_string(Shape.Hash);
    auto &Entry = PolyCallEvidenceByPosition[{&Target, Position}];
    ++Entry.Calls;
    if (Entry.Shapes.size() < 128) {
      Entry.Shapes.insert(std::move(Key));
    }
  };
  for (unsigned I = 0; I < Fn->args.size(); ++I) {
    Record(static_cast<int>(I), Fn->args[I]);
  }
  Record(-1, Fn->result);
}

void MLsubRecovery::writePolyCallEvidenceReport() const {
  std::optional<std::string> Path;
  if (const char *Explicit = std::getenv("NOTDEC_POLY_CANDIDATE_REPORT");
      Explicit != nullptr && *Explicit != '\0') {
    Path = Explicit;
  } else {
    Path = binarysub::log_file_path("poly-candidates.tsv");
  }
  if (!Path) {
    return;
  }
  std::error_code EC;
  llvm::raw_fd_ostream Out(*Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    llvm::errs() << "Error: cannot write polymorphic candidate report to "
                 << *Path << ": " << EC.message() << "\n";
    return;
  }
  struct Row {
    std::string Name;
    bool Defined = false;
    int Position = 0;
    std::size_t Calls = 0;
    std::size_t Distinct = 0;
    std::string Shapes;
  };
  std::vector<Row> Rows;
  Rows.reserve(PolyCallEvidenceByPosition.size());
  for (const auto &[Key, Entry] : PolyCallEvidenceByPosition) {
    const auto *Fn = Key.first;
    if (Fn == nullptr || !Fn->hasName()) {
      continue;
    }
    std::string Shapes;
    for (const auto &Shape : Entry.Shapes) {
      if (!Shapes.empty()) {
        Shapes += "|";
      }
      Shapes += Shape;
    }
    Rows.push_back(Row{.Name = Fn->getName().str(),
                       .Defined = !Fn->isDeclaration(),
                       .Position = Key.second,
                       .Calls = Entry.Calls,
                       .Distinct = Entry.Shapes.size(),
                       .Shapes = std::move(Shapes)});
  }
  llvm::sort(Rows, [](const Row &A, const Row &B) {
    return std::tie(A.Name, A.Position) < std::tie(B.Name, B.Position);
  });
  Out << "# function\tdefined\tposition\tcalls\tdistinct\tshapes\n";
  for (const Row &R : Rows) {
    Out << R.Name << "\t" << (R.Defined ? 1 : 0) << "\t";
    if (R.Position < 0) {
      Out << "ret";
    } else {
      Out << "arg" << R.Position;
    }
    Out << "\t" << R.Calls << "\t" << R.Distinct << "\t" << R.Shapes << "\n";
  }
  llvm::errs() << "Info: polymorphic candidate report written to " << *Path
               << " (" << Rows.size() << " positions)\n";
}

} // namespace notdec::mlsub
