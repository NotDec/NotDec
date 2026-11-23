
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

#define DEBUG_TYPE "mlsub_generator"

#ifndef NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH
#define NOTDEC_DEFAULT_MLSUB_SUMMARY_OVERRIDE_PATH ""
#endif

#include "ConstraintsGeneratorInternal.h"


namespace notdec::mlsub {

// Access/别名索引与内存副作用记录：指针访问 capability、调用参数地址、
// deferred ptr-add 的物化、store 记录、常量内存字段和 storage 字段。
//
// 从 ConstraintsGenerator.cpp 拆出来的：只依赖类声明和 binarysub 类型。

void ConstraintsGenerator::addAccessCapability(SimpleType Addr, SimpleType Cap,
                                               llvm::StringRef Origin) {
  BoundOriginScope Scope(*this, Origin);
  addSubtype(Addr, Cap);
}

void ConstraintsGenerator::recordAccessAddress(ExtValuePtr Addr) {
  if (!AccessOnlyOffsets) {
    return;
  }
  if (auto Ty = getNodeOrNull(Addr)) {
    AccessedTypeNodes.insert(binarysub::resolve_variable(Ty).get());
  }
  AccessedAddresses.insert(std::move(Addr));
}

bool ConstraintsGenerator::isAccessedType(SimpleType Ty) const {
  if (!Ty) {
    return false;
  }
  return AccessedTypeNodes.count(binarysub::resolve_variable(Ty).get()) != 0;
}

void ConstraintsGenerator::recordCallArgAddress(ExtValuePtr Arg) {
  if (!CallArgOffsetCut) {
    return;
  }
  CallArgAddresses.insert(Arg);
  if (auto Ty = getNodeOrNull(Arg)) {
    CallArgTypeNodes.insert(binarysub::resolve_variable(Ty).get());
  }
}

bool ConstraintsGenerator::isCallArgType(SimpleType Ty) const {
  if (!Ty) {
    return false;
  }
  return CallArgTypeNodes.count(binarysub::resolve_variable(Ty).get()) != 0;
}

ExtValuePtr
ConstraintsGenerator::resolveDeferredAlias(ExtValuePtr Addr) const {
  // Casts and all-zero GEPs denote the same address.  Follow the alias chain
  // recorded by addRemapType(); the visited set also makes a malformed cycle
  // terminate.
  std::set<ExtValuePtr> Seen;
  while (Seen.insert(Addr).second) {
    auto It = DeferredAlias.find(Addr);
    if (It == DeferredAlias.end()) {
      break;
    }
    Addr = It->second;
  }
  return Addr;
}

void ConstraintsGenerator::emitDeferredPtrAdd(const DeferredPtrAdd &Entry) {
  const std::string OffsetName = Entry.Off.str();
  if (!EmittedPtrAdds.insert({Entry.Result, OffsetName}).second) {
    return;
  }
  auto Base = resolveDeferredAlias(Entry.Base);
  auto BaseNode = getOrInsertNode(Base);
  auto ResultNode = getOrInsertNode(Entry.Result);
  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(OffsetName, ResultNode);
  const auto Kind = llvm::StringRef(Entry.Origin).starts_with("gep:")
                        ? BoundOriginKind::Gep
                        : BoundOriginKind::PtrAdd;
  {
    BoundOriginScope Scope(*this, Entry.Origin, Kind);
    std::vector<std::vector<std::uint32_t>> FieldOrigins;
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    if (Scope.originId() != BoundOriginScope::kNoOriginId) {
      FieldOrigins.push_back({Scope.originId()});
    }
#endif
    addSubtype(BaseNode, binarysub::make_record(std::move(Fields),
                                                std::move(FieldOrigins)));
  }
  ++MaterializedPtrAddCount;
}

void ConstraintsGenerator::materializeDeferredPtrAdds() {
  if (!AccessOnlyOffsets && !CallArgOffsetCut) {
    return;
  }

  if (CallArgOffsetCut) {
    // Mark the relations on an access path first: a call argument that is not
    // directly accessed still needs its base relation when a descendant
    // address is accessed (q = p + 8; r = q + 4; load(r)).
    std::set<ExtValuePtr> Needed;
    std::vector<ExtValuePtr> Work;
    for (const auto &Addr : AccessedAddresses) {
      Work.push_back(resolveDeferredAlias(Addr));
    }
    std::set<ExtValuePtr> Visited;
    for (std::size_t I = 0; I < Work.size(); ++I) {
      auto Current = Work[I];
      if (!Visited.insert(Current).second) {
        continue;
      }
      Needed.insert(Current);
      auto It = DeferredPtrAdds.find(Current);
      if (It == DeferredPtrAdds.end()) {
        continue;
      }
      for (const auto &Entry : It->second) {
        Work.push_back(resolveDeferredAlias(Entry.Base));
      }
    }

    // Keep every relation except the one for a computed address that is only
    // passed to a callee.  Local loop, phi, and copy relations stay, so the
    // merge and layout evidence outside the cross-call pattern is unchanged.
    for (const auto &[Result, Entries] : DeferredPtrAdds) {
      auto ResolvedResult = resolveDeferredAlias(Result);
      auto ResultNode = getOrInsertNode(Result);
      const bool Accessed = isAccessedType(ResultNode);
      const bool CallArg = isCallArgType(ResultNode);
      const bool OnAccessPath = Needed.count(ResolvedResult) != 0;
      for (const auto &Entry : Entries) {
        if (CallArg && !Accessed && !OnAccessPath) {
          ++SuppressedPtrAddCount;
          continue;
        }
        emitDeferredPtrAdd(Entry);
      }
    }
    if (DeferredPtrAddCount != 0) {
      llvm::errs() << "[call-arg-cut] deferred=" << DeferredPtrAddCount
                   << " materialized=" << MaterializedPtrAddCount
                   << " suppressed=" << SuppressedPtrAddCount << "\n";
    }
    return;
  }

  // Start from the addresses that a load/store actually used.  Following the
  // recorded base chain upward keeps nested pointer arithmetic (q = p + 8;
  // r = q + 4; load(r)) connected, while a copied or spilled address has no
  // entry and therefore keeps its access capability without a base relation.
  std::vector<ExtValuePtr> Work;
  Work.reserve(AccessedAddresses.size());
  for (const auto &Addr : AccessedAddresses) {
    Work.push_back(resolveDeferredAlias(Addr));
  }
  // The insertion order of bounds affects the printed layout; sort the roots
  // by a stable value label so two runs of the same input agree.
  llvm::sort(Work, [](const ExtValuePtr &A, const ExtValuePtr &B) {
    return toStableString(A) < toStableString(B);
  });

  std::set<ExtValuePtr> Visited;
  for (std::size_t I = 0; I < Work.size(); ++I) {
    auto Current = Work[I];
    if (!Visited.insert(Current).second) {
      continue;
    }
    auto It = DeferredPtrAdds.find(Current);
    if (It == DeferredPtrAdds.end()) {
      ++AccessedOtherCount;
      continue;
    }
    ++AccessedDeferredCount;
    for (const auto &Entry : It->second) {
      emitDeferredPtrAdd(Entry);
      // The base may itself be a derived address (q = p + 8; r = q + 4);
      // materialize its relation as well so the chain reaches the root.
      Work.push_back(resolveDeferredAlias(Entry.Base));
    }
  }

  if (DeferredPtrAddCount != 0 || AccessedDeferredCount != 0) {
    llvm::errs() << "[offset-at-access] deferred=" << DeferredPtrAddCount
                 << " materialized=" << MaterializedPtrAddCount
                 << " escaped="
                 << (DeferredPtrAddCount - MaterializedPtrAddCount)
                 << " accesses=" << AccessedAddresses.size()
                 << " accessed_deferred=" << AccessedDeferredCount
                 << " accessed_other=" << AccessedOtherCount << "\n";
  }
}

void ConstraintsGenerator::recordStore(ExtValuePtr Addr, SimpleType ValueTy,
                                       unsigned BitSize,
                                       llvm::Instruction *Source) {
  if (Source == nullptr || Source->getModule() == nullptr ||
      !isEVMModule(*Source->getModule())) {
    return;
  }
  EVMStoreAccesses.StoresByAddr[Addr].push_back(
      RecordedStore{.Addr = Addr, .ValueTy = ValueTy, .BitSize = BitSize,
                    .Source = Source});
}

void ConstraintsGenerator::addConstantMemoryField(ExtValuePtr Addr) {
  auto *ConstAddr = std::get_if<ConstantAddr>(&Addr);
  if (ConstAddr == nullptr) {
    return;
  }

  // A constant address is an offset into the one memory object, so record the
  // accessed field there. Keep only constant offsets here; dynamic offsets need
  // separate array/unknown modeling.
  auto Offset = getSigned64ConstantAddress(*ConstAddr->Val);
  if (!Offset.has_value()) {
    return;
  }
  // 统一字段约定：槽里放成员的**地址**（与 setAsPtrAdd 一致），不放加载出来的
  // 值。地址节点上已经挂着 PtrLoad/PtrStore(_, BitSize)（见 visitLoadInst /
  // visitStoreInst），TypeBuilder 对它剥一层得到成员类型、用 psize 得到成员宽度；
  // 值约定下同一份 record 会混用两种语义，指针成员还会被误剥成 pointee。
  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(OffsetRange{.offset = *Offset}.str(),
                      getOrInsertNode(Addr));
  std::vector<std::vector<std::uint32_t>> FieldOrigins;
  {
    ConstraintsGenerator::BoundOriginScope ConstOrigin(
        *this, "constaddr:" + toStableString(Addr) + "@" +
                   std::to_string(*Offset),
        ConstraintsGenerator::BoundOriginKind::ConstAddr);
#ifdef BINARYSUB_ENABLE_BOUND_ORIGINS
    if (ConstOrigin.originId() !=
        ConstraintsGenerator::BoundOriginScope::kNoOriginId) {
      FieldOrigins.push_back({ConstOrigin.originId()});
    }
#endif
    addSubtype(MemoryType, binarysub::make_record(std::move(Fields),
                                                  std::move(FieldOrigins)));
  }
}

SimpleType ConstraintsGenerator::getOrCreateStorageField(
    llvm::StringRef FieldName, unsigned BitSize) {
  assert(StorageType != nullptr && "StorageType must be initialized");
  assert(StorageFields != nullptr && "StorageFields must be initialized");

  auto It = StorageFields->find(FieldName.str());
  if (It != StorageFields->end()) {
    return It->second;
  }

  auto FieldTy =
      binarysub::make_variable(0, BitSize == 0 ? PointerSize : BitSize);
  std::string StableName = FieldName.str();
  StorageFields->insert({StableName, FieldTy});

  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(StableName, FieldTy);
  addSubtype(StorageType, binarysub::make_record(std::move(Fields)));

  if (TraceStream != nullptr) {
    *TraceStream << "[storage:field] name=" << StableName
                 << " ty=" << binarysub::debug_string(FieldTy) << "\n";
    TraceStream->flush();
  }
  return FieldTy;
}

} // namespace notdec::mlsub
