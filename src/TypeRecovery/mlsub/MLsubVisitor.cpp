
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
#include "notdec/Utils/Utils.h"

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

static bool isWithOverflowIntrinsicSigned(llvm::Intrinsic::ID ID) {
  if (ID == Intrinsic::sadd_with_overflow ||
      ID == Intrinsic::ssub_with_overflow ||
      ID == Intrinsic::smul_with_overflow) {
    return true;
  }
  return false;
}

static bool isWithOverflowIntrinsicUnsigned(llvm::Intrinsic::ID ID) {
  if (ID == Intrinsic::uadd_with_overflow ||
      ID == Intrinsic::usub_with_overflow ||
      ID == Intrinsic::umul_with_overflow) {
    return true;
  }
  return false;
}

static bool isMinMaxIntrinsic(llvm::Intrinsic::ID ID) {
  return ID == Intrinsic::smax || ID == Intrinsic::smin ||
         ID == Intrinsic::umax || ID == Intrinsic::umin;
}

bool isEVMModule(const llvm::Module &M) {
  return StringRef(M.getTargetTriple().getTriple()).starts_with("evm");
}

static SimpleType makeEVMSemanticPrimitive(llvm::StringRef Name) {
  return binarysub::make_primitive(("prim.uint256.evm." + Name).str(), 256);
}

static bool constantHasAllPointerTagMiddleBits(const ConstantInt &CI) {
  const APInt &Val = CI.getValue();
  unsigned BitWidth = Val.getBitWidth();
  if (BitWidth <= 8) {
    return false;
  }
  APInt Mask = APInt::getBitsSet(BitWidth, 8, std::min(BitWidth, 30u));
  return (Val & Mask) == Mask;
}

static bool constantHasNoPointerTagMiddleBits(const ConstantInt &CI) {
  const APInt &Val = CI.getValue();
  unsigned BitWidth = Val.getBitWidth();
  if (BitWidth <= 8) {
    return true;
  }
  APInt Mask = APInt::getBitsSet(BitWidth, 8, std::min(BitWidth, 30u));
  return !(Val & Mask);
}

static std::optional<std::uint64_t> getUInt64Constant(const Value *V) {
  const auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (CI == nullptr || CI->getValue().getActiveBits() > 64) {
    return std::nullopt;
  }
  return CI->getZExtValue();
}

static inline void ensureSequence(Value *&Src1, Value *&Src2,
                                  unsigned &Src1Ind, unsigned &Src2Ind) {
  if (llvm::isa<llvm::ConstantInt>(Src1) &&
      llvm::isa<llvm::ConstantInt>(Src2)) {
    assert(false && "Constant at both sides. Run Optimization first!");
  }
  if (llvm::isa<llvm::ConstantInt>(Src1) &&
      !llvm::isa<llvm::ConstantInt>(Src2)) {
    // X64 源码级 IR 分支不跑 buildFunctionOptimizations（InstCombine），
    // -O0 下 and/or 的常量操作数保持源码顺序可能在左侧；and/or 可交换，
    // 换到右侧语义不变。操作数索引必须一起换，否则后续
    // getExtValuePtr(Src, &I, OpInd) 的 user 检查会失败。
    std::swap(Src1, Src2);
    std::swap(Src1Ind, Src2Ind);
  }
}

// Visitor method implementations
void ConstraintsGenerator::MLsubVisitor::visitExtractValueInst(
    ExtractValueInst &I) {
  if (auto Call = dyn_cast<CallBase>(I.getAggregateOperand())) {
    if (auto Target = Call->getCalledFunction()) {
      if (Target->isIntrinsic()) {
        // 这里判断返回值是不是那种extract
        // value的东西，根据llvm类型直接设置为数字类型
        auto Ind = I.getIndices()[0];
        if (Ind == 0) {
          if (isWithOverflowIntrinsicSigned(Target->getIntrinsicID())) {
            auto N = cg.createNode(&I);
            // Overflow intrinsics return {value, overflow}; field 0 is the
            // arithmetic result and should stay a plain number.
            cg.setNonPointer(&I);
            auto SintNode = binarysub::make_primitive("sint", cg.getSize(&I));
            cg.addSubtype(SintNode, N);
            return;
          } else if (isWithOverflowIntrinsicUnsigned(
                         Target->getIntrinsicID())) {
            auto N = cg.createNode(&I);
            // Overflow intrinsics return {value, overflow}; field 0 is the
            // arithmetic result and should stay a plain number.
            cg.setNonPointer(&I);
            auto UintNode = binarysub::make_primitive("uint", cg.getSize(&I));
            cg.addSubtype(UintNode, N);
            return;
          }
        } else if (Ind == 1 &&
                   (isWithOverflowIntrinsicSigned(Target->getIntrinsicID()) ||
                    isWithOverflowIntrinsicUnsigned(
                        Target->getIntrinsicID()))) {
          // 只有 overflow intrinsic 的 field 1 是 i1；其他 aggregate 返回
          // 的 intrinsic（如 llvm.modf.f64 的 {double, double}）走下面的
          // 通用路径，避免对非 i1 断言崩溃。
          assert(I.getType()->isIntegerTy(1));
          cg.createNode(&I);
          return;
        }
      }
    }
    auto Indices = I.getIndices();
    if (Indices.size() == 1 && !I.getType()->isAggregateType()) {
      auto Dst = cg.createNode(&I);
      auto Src = cg.getOrCreateCallAggregateReturnSlot(*Call, Indices[0]);
      cg.addSubtype(Src, Dst);
      return;
    }
  }
  if (!I.getType()->isAggregateType()) {
    cg.createNode(&I);
    return;
  }
  assert(false && "TODO: ExtractValueInst aggregate result");
}

void ConstraintsGenerator::MLsubVisitor::visitInsertValueInst(
    InsertValueInst &I) {
  // The aggregate value itself is only an LLVM carrier for multi-return values.
  // ReturnInst walks the insertvalue chain and connects inserted scalar values
  // to the current function's per-field return slots.
  if (I.getType()->isAggregateType()) {
    return;
  }
  visitInstruction(I);
}

void ConstraintsGenerator::MLsubVisitor::visitCastInst(CastInst &I) {
  if (isa<BitCastInst, PtrToIntInst, IntToPtrInst>(I)) {
    // A constant inttoptr is an address: hand it to the memory object as a
    // field so the constant node is connected by an offset edge.  This is not
    // EVM-specific: a constant only becomes an inttoptr when the code is about
    // to use it as an address.
    if (isa<IntToPtrInst>(I)) {
      if (auto *CI = dyn_cast<ConstantInt>(I.getOperand(0))) {
        ConstantAddr Addr{.Val = CI};
        cg.getOrInsertNode(Addr);
        cg.addRemapType(&I, Addr);
        return;
      }
    }
    // Treat pointer/int casts as aliases for PNDiff even when the source
    // hasn't been materialized as a MLsub type variable yet.
    auto *Src = I.getOperand(0);
    auto SrcVal = getExtValuePtr(Src, &I, 0);
    cg.getOrInsertNode(SrcVal);
    if (cg.getPNINodeOrNull(SrcVal) != nullptr) {
      // Materialize the cast result first so its LLVM low type participates in
      // the merge; otherwise inttoptr can lose the result-side pointer hint and
      // collapse to the source's unknown node.
      cg.getOrInsertPNINode(&I);
      cg.remapPNINode(&I, SrcVal);
    }
    if (cg.getNodeOrNull(SrcVal) != nullptr) {
      cg.addRemapType(&I, SrcVal);
    }
    return;
  } else if (isa<TruncInst, ZExtInst, SExtInst, FPToUIInst, FPToSIInst,
                 UIToFPInst, SIToFPInst, FPTruncInst, FPExtInst>(&I)) {
    visitInstruction(I);
    return;
  }

  llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
               << "ERROR: unhandled CastInst: " << I << "\n";
  std::abort();
}

bool ConstraintsGenerator::MLsubVisitor::isHeapAllocationCall(
    llvm::CallBase &I) {
  if (auto F = I.getCalledFunction()) {
    StringRef Name = F->getName();
    if (Name == "malloc" || Name == "calloc") {
      return true;
    }
    auto *M = I.getModule();
    bool IsEVM = M != nullptr && isEVMModule(*M);
    if (IsEVM && (Name == "calloc_unbounded" ||
                  Name == "notdec_evm_alloc" ||
                  Name == "notdec_evm_alloc_unbounded")) {
      return true;
    }
  }
  return false;
}

bool ConstraintsGenerator::MLsubVisitor::shouldIgnoreRuntimeCall(
    llvm::CallBase &I) {
  auto *F = I.getCalledFunction();
  auto *M = I.getModule();
  if (F == nullptr || M == nullptr || !isEVMModule(*M)) {
    return false;
  }

  StringRef Name = F->getName();
  if (Name == "notdec_evm_finalize_alloc") {
    return true;
  }
  if (Name.starts_with("notdec_solidity_")) {
    return true;
  }
  return Name.starts_with("evm_");
}

bool ConstraintsGenerator::MLsubVisitor::handleEVMMarkerCall(
    llvm::CallBase &I) {
  auto *F = I.getCalledFunction();
  auto *M = I.getModule();
  if (F == nullptr || M == nullptr || !isEVMModule(*M)) {
    return false;
  }

  StringRef Name = F->getName();
  if (Name == "notdec_evm_calldata_min_size") {
    if (I.arg_size() >= 1 && !I.getType()->isVoidTy()) {
      auto Calldata = getExtValuePtr(I.getArgOperand(0), &I, 0);
      cg.getOrInsertNode(Calldata);
      cg.addRemapType(&I, Calldata);
    }
    if (I.arg_size() >= 2 && I.getArgOperand(1)->getType()->isIntegerTy()) {
      cg.setNonPointer(getExtValuePtr(I.getArgOperand(1), &I, 1));
    }
    return true;
  }

  bool IsWordWrite =
      Name == "notdec_solidity_memory_write" ||
      Name == "notdec_solidity_abi_return_data_word_write" ||
      Name == "notdec_solidity_event_data_word_write" ||
      Name == "notdec_solidity_external_call_input_word_write";
  bool IsWordRead = Name == "notdec_solidity_memory_read" ||
                    Name == "notdec_solidity_external_call_output_word_read";
  if (!IsWordWrite && !IsWordRead) {
    return false;
  }
  if (I.arg_size() < 3) {
    return true;
  }

  auto Offset = getUInt64Constant(I.getArgOperand(1));
  if (!Offset.has_value()) {
    return true;
  }

  OffsetRange Field{.offset = static_cast<OffsetTy>(*Offset)};
  auto BaseTy = cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(0), &I, 0));
  auto ValueTy = cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(2), &I, 2));
  std::vector<std::pair<std::string, SimpleType>> Fields;
  Fields.emplace_back(Field.str(), ValueTy);
  auto RecordTy = binarysub::make_record(std::move(Fields));

  cg.addSubtype(BaseTy, RecordTy);
  return true;
}

void addEVMSemanticConstraint(ConstraintsGenerator &CG, ExtValuePtr Val,
                              llvm::StringRef SemanticName) {
  CG.setNonPointer(Val);
  CG.addSubtype(makeEVMSemanticPrimitive(SemanticName),
                CG.getOrInsertNode(Val));
}

std::optional<std::string> getDirectStorageSlotFieldName(llvm::Value *Slot) {
  auto DirectSlot = getUInt64Constant(Slot);
  if (!DirectSlot.has_value()) {
    return std::nullopt;
  }
  return "slot:" + std::to_string(*DirectSlot);
}

struct MappingStorageKeyConstraint {
  std::string FieldName;
  ExtValuePtr Key = static_cast<llvm::Value *>(nullptr);
};

struct StorageFieldPrefixMatch {
  std::string Prefix;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct StorageValueFieldPrefixMatch {
  std::string FieldName;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct MappingStorageFieldMatch {
  std::string Prefix;
  std::string ValueFieldName;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct ArrayStorageFieldMatch {
  std::string Prefix;
  ExtValuePtr Index = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct ArrayLengthStorageFieldMatch {
  std::string Prefix;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct StaticArrayStorageFieldMatch {
  std::string Prefix;
  ExtValuePtr Index = static_cast<llvm::Value *>(nullptr);
};

struct PackedStorageFieldReadMatch {
  std::string FieldName;
  ExtValuePtr Value = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct PackedStorageFieldWriteMatch {
  std::string FieldName;
  ExtValuePtr Value = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

llvm::Value *getStorageEvidenceValue(const ExtValuePtr &Evidence) {
  if (auto *V = std::get_if<llvm::Value *>(&Evidence)) {
    return *V;
  }
  if (auto *C = std::get_if<UConstant>(&Evidence)) {
    return C->Val;
  }
  return nullptr;
}

void addStorageValueEvidenceConstraint(ConstraintsGenerator &cg,
                                       llvm::StringRef FieldName,
                                       const ExtValuePtr &Value) {
  if (getStorageEvidenceValue(Value) == nullptr) {
    return;
  }
  auto FieldTy = cg.getOrCreateStorageField(FieldName, 256);
  auto ValueTy = cg.getOrInsertNode(Value);
  cg.addSubtype(ValueTy, FieldTy);
}

std::optional<SimpleType> getStorageEvidenceType(ConstraintsGenerator &cg,
                                                 const ExtValuePtr &Value) {
  if (getStorageEvidenceValue(Value) == nullptr) {
    return std::nullopt;
  }
  return cg.getOrInsertNode(Value);
}

void addStorageKeyConstraints(
    ConstraintsGenerator &cg,
    llvm::ArrayRef<MappingStorageKeyConstraint> KeyConstraints) {
  for (const auto &KeyConstraint : KeyConstraints) {
    addStorageValueEvidenceConstraint(cg, KeyConstraint.FieldName,
                                      KeyConstraint.Key);
  }
}

struct BytesStorageLengthMatch {
  std::string FieldName;
  ExtValuePtr Length = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct BytesStorageShortDataMatch {
  std::string FieldName;
  ExtValuePtr Data = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

struct BytesStorageLongElemMatch {
  std::string Prefix;
  ExtValuePtr Index = static_cast<llvm::Value *>(nullptr);
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
};

std::optional<StorageFieldPrefixMatch>
getStorageFieldPrefixFromBaseSlot(llvm::Value *BaseSlot, unsigned Depth = 4) {
  if (auto DirectSlot = getUInt64Constant(BaseSlot)) {
    return StorageFieldPrefixMatch{
        .Prefix = "slot:" + std::to_string(*DirectSlot),
    };
  }

  if (Depth == 0) {
    return std::nullopt;
  }

  auto *Sha3 = dyn_cast<llvm::CallBase>(BaseSlot);
  if (Sha3 == nullptr) {
    return std::nullopt;
  }

  auto Scratch =
      notdec::passes::evm::detail::matchStorageScratchKeccak(*Sha3);
  if (!Scratch.has_value()) {
    return std::nullopt;
  }

  auto ScratchBaseSlot = getStorageEvidenceValue(Scratch->BaseSlot);
  auto Base = getStorageFieldPrefixFromBaseSlot(ScratchBaseSlot, Depth - 1);
  if (!Base.has_value()) {
    return std::nullopt;
  }

  auto Prefix = Base->Prefix + ".map";
  Base->KeyConstraints.push_back(MappingStorageKeyConstraint{
      .FieldName = Prefix + ".key",
      .Key = Scratch->Key,
  });
  Base->Prefix = Prefix + ".value";
  return Base;
}

std::optional<uint64_t> getConstantOffsetFromBase(llvm::Value *V,
                                                  llvm::Value *Base,
                                                  unsigned Depth) {
  if (notdec::passes::evm::detail::isSameValue(V, Base)) {
    return 0;
  }
  if (Depth == 0) {
    return std::nullopt;
  }

  auto getOffsetFromOperands =
      [&](llvm::Value *LHS, llvm::Value *RHS) -> std::optional<uint64_t> {
    if (auto LOffset = getConstantOffsetFromBase(LHS, Base, Depth - 1)) {
      if (auto RConst = getUInt64Constant(RHS)) {
        return *LOffset + *RConst;
      }
    }
    if (auto ROffset = getConstantOffsetFromBase(RHS, Base, Depth - 1)) {
      if (auto LConst = getUInt64Constant(LHS)) {
        return *ROffset + *LConst;
      }
    }
    return std::nullopt;
  };

  if (auto *Add = dyn_cast<llvm::BinaryOperator>(V)) {
    if (Add->getOpcode() == llvm::Instruction::Add) {
      return getOffsetFromOperands(Add->getOperand(0), Add->getOperand(1));
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_add") &&
        Call->arg_size() == 2) {
      return getOffsetFromOperands(Call->getArgOperand(0),
                                   Call->getArgOperand(1));
    }
  }

  return std::nullopt;
}

std::optional<StorageValueFieldPrefixMatch>
getStorageValueFieldPrefixFromSlotExpression(llvm::Value *StorageSlot,
                                             bool UseField0ForMappingBase,
                                             unsigned Depth = 2) {
  if (auto Base = getStorageFieldPrefixFromBaseSlot(StorageSlot)) {
    std::string FieldName = Base->Prefix;
    if (UseField0ForMappingBase && !Base->KeyConstraints.empty()) {
      FieldName += ".field@slot+0";
    }
    return StorageValueFieldPrefixMatch{
        .FieldName = FieldName,
        .KeyConstraints = std::move(Base->KeyConstraints),
    };
  }
  if (Depth == 0) {
    return std::nullopt;
  }

  auto getOffsetPrefix =
      [&](llvm::Value *LHS,
          llvm::Value *RHS) -> std::optional<StorageValueFieldPrefixMatch> {
    if (auto Prefix = getStorageValueFieldPrefixFromSlotExpression(
            LHS, /*UseField0ForMappingBase=*/false, Depth - 1)) {
      if (auto RConst = getUInt64Constant(RHS)) {
        if (*RConst != 0) {
          Prefix->FieldName += ".field@slot+" + std::to_string(*RConst);
        }
        return Prefix;
      }
    }
    if (auto Prefix = getStorageValueFieldPrefixFromSlotExpression(
            RHS, /*UseField0ForMappingBase=*/false, Depth - 1)) {
      if (auto LConst = getUInt64Constant(LHS)) {
        if (*LConst != 0) {
          Prefix->FieldName += ".field@slot+" + std::to_string(*LConst);
        }
        return Prefix;
      }
    }
    return std::nullopt;
  };

  if (auto *Add = dyn_cast<llvm::BinaryOperator>(StorageSlot)) {
    if (Add->getOpcode() == llvm::Instruction::Add) {
      return getOffsetPrefix(Add->getOperand(0), Add->getOperand(1));
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(StorageSlot)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_add") &&
        Call->arg_size() == 2) {
      return getOffsetPrefix(Call->getArgOperand(0), Call->getArgOperand(1));
    }
  }

  return std::nullopt;
}

// Recognize Solidity's mstore(key, 0), mstore(baseSlot, 32), keccak(0, 64)
// mapping shape. Base slots are normalized to string prefixes; nested mappings
// work when the base slot is itself a matched mapping hash.
std::optional<MappingStorageFieldMatch>
getMappingStorageFieldMatch(llvm::CallBase &Access, llvm::Value *StorageSlot,
                            uint64_t AccessKind) {
  auto Match = notdec::passes::evm::detail::matchStorageMappingAccess(
      Access, StorageSlot, AccessKind);
  if (!Match.has_value()) {
    return std::nullopt;
  }

  auto MatchBaseSlot = getStorageEvidenceValue(Match->BaseSlot);
  auto Base = getStorageFieldPrefixFromBaseSlot(MatchBaseSlot);
  if (!Base.has_value()) {
    return std::nullopt;
  }
  auto Prefix = Base->Prefix + ".map";
  Base->KeyConstraints.push_back(MappingStorageKeyConstraint{
      .FieldName = Prefix + ".key",
      .Key = Match->Key,
  });

  std::string ValueFieldName = Prefix + ".value";
  if (auto Offset =
          getConstantOffsetFromBase(StorageSlot, Match->Hash, /*Depth=*/2)) {
    if (*Offset != 0) {
      ValueFieldName += ".field@slot+" + std::to_string(*Offset);
    }
  }

  return MappingStorageFieldMatch{
      .Prefix = Prefix,
      .ValueFieldName = ValueFieldName,
      .KeyConstraints = std::move(Base->KeyConstraints),
  };
}

std::optional<StorageValueFieldPrefixMatch>
getStorageValueFieldPrefixMatch(llvm::CallBase &Access, llvm::Value *StorageSlot,
                                uint64_t AccessKind,
                                bool UseField0ForMappingBase = false) {
  if (auto FieldName = getDirectStorageSlotFieldName(StorageSlot)) {
    return StorageValueFieldPrefixMatch{.FieldName = *FieldName};
  }

  if (auto FieldPrefix = getStorageValueFieldPrefixFromSlotExpression(
          StorageSlot, UseField0ForMappingBase)) {
    return FieldPrefix;
  }

  auto Mapping = getMappingStorageFieldMatch(Access, StorageSlot, AccessKind);
  if (!Mapping.has_value()) {
    return std::nullopt;
  }

  std::string FieldName = Mapping->ValueFieldName;
  if (UseField0ForMappingBase &&
      FieldName == Mapping->Prefix + ".value") {
    FieldName += ".field@slot+0";
  }

  return StorageValueFieldPrefixMatch{
      .FieldName = FieldName,
      .KeyConstraints = std::move(Mapping->KeyConstraints),
  };
}

ExtValuePtr getDynamicArrayIndex(llvm::Value *StorageSlot,
                                 llvm::Value *DataHash) {
  if (notdec::passes::evm::detail::isSameValue(StorageSlot, DataHash)) {
    return static_cast<llvm::Value *>(nullptr);
  }

  auto getIndexFromOperands = [&](llvm::Value *LHS,
                                  llvm::Value *RHS,
                                  llvm::User *User) -> ExtValuePtr {
    bool LHSIsBase = notdec::passes::evm::detail::dependsOnValue(LHS, DataHash);
    bool RHSIsBase = notdec::passes::evm::detail::dependsOnValue(RHS, DataHash);
    if (LHSIsBase == RHSIsBase) {
      return static_cast<llvm::Value *>(nullptr);
    }
    unsigned Index = LHSIsBase ? 1 : 0;
    return getExtValuePtr(LHSIsBase ? RHS : LHS, User, Index);
  };

  if (auto *Add = dyn_cast<llvm::BinaryOperator>(StorageSlot)) {
    if (Add->getOpcode() == llvm::Instruction::Add) {
      return getIndexFromOperands(Add->getOperand(0), Add->getOperand(1), Add);
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(StorageSlot)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_add") &&
        Call->arg_size() == 2) {
      return getIndexFromOperands(Call->getArgOperand(0), Call->getArgOperand(1),
                                  Call);
    }
  }

  return static_cast<llvm::Value *>(nullptr);
}

std::optional<ArrayStorageFieldMatch>
getArrayStorageFieldMatch(llvm::CallBase &Access, llvm::Value *StorageSlot,
                          uint64_t AccessKind) {
  auto Match = notdec::passes::evm::detail::matchStorageArrayDataAccess(
      Access, StorageSlot, AccessKind);
  if (!Match.has_value()) {
    return std::nullopt;
  }

  auto MatchBaseSlot = getStorageEvidenceValue(Match->BaseSlot);
  auto Base = getStorageFieldPrefixFromBaseSlot(MatchBaseSlot);
  auto BaseValue = getStorageValueFieldPrefixFromSlotExpression(
      MatchBaseSlot, /*UseField0ForMappingBase=*/false);
  if (!Base.has_value() && !BaseValue.has_value()) {
    return std::nullopt;
  }

  std::string Prefix;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
  if (BaseValue.has_value()) {
    Prefix = BaseValue->FieldName;
    KeyConstraints = std::move(BaseValue->KeyConstraints);
  } else {
    Prefix = Base->Prefix;
    KeyConstraints = std::move(Base->KeyConstraints);
  }

  return ArrayStorageFieldMatch{
      .Prefix = Prefix + ".dynamic_array",
      .Index = getDynamicArrayIndex(StorageSlot, Match->DataHash),
      .KeyConstraints = std::move(KeyConstraints),
  };
}

bool functionHasArrayDataAccessForBaseSlot(llvm::Function *F,
                                           llvm::Value *BaseSlot) {
  if (F == nullptr) {
    return false;
  }

  for (llvm::BasicBlock &BB : *F) {
    for (llvm::Instruction &Inst : BB) {
      auto *Call = dyn_cast<llvm::CallBase>(&Inst);
      if (Call == nullptr) {
        continue;
      }

      llvm::Value *StorageSlot = nullptr;
      uint64_t AccessKind = 0;
      if (notdec::passes::evm::detail::isCallTo(Call, "evm_sload") &&
          Call->arg_size() == 1) {
        StorageSlot = Call->getArgOperand(0);
        AccessKind = 1;
      } else if (notdec::passes::evm::detail::isCallTo(Call, "evm_sstore") &&
                 Call->arg_size() == 2) {
        StorageSlot = Call->getArgOperand(0);
        AccessKind = 2;
      } else {
        continue;
      }

      auto Match = notdec::passes::evm::detail::matchStorageArrayDataAccess(
          *Call, StorageSlot, AccessKind);
      if (Match.has_value() &&
          notdec::passes::evm::detail::isSameValue(
              getStorageEvidenceValue(Match->BaseSlot), BaseSlot)) {
        return true;
      }
    }
  }
  return false;
}

std::optional<ArrayLengthStorageFieldMatch>
getArrayLengthStorageFieldMatch(llvm::CallBase &Load) {
  llvm::Value *BaseSlot = Load.getArgOperand(0);
  auto Base = getStorageFieldPrefixFromBaseSlot(BaseSlot);
  auto BaseValue = getStorageValueFieldPrefixFromSlotExpression(
      BaseSlot, /*UseField0ForMappingBase=*/false);
  if (!Base.has_value() && !BaseValue.has_value()) {
    return std::nullopt;
  }
  if (!functionHasArrayDataAccessForBaseSlot(Load.getFunction(), BaseSlot)) {
    return std::nullopt;
  }

  std::string Prefix;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
  if (BaseValue.has_value()) {
    Prefix = BaseValue->FieldName;
    KeyConstraints = std::move(BaseValue->KeyConstraints);
  } else {
    Prefix = Base->Prefix;
    KeyConstraints = std::move(Base->KeyConstraints);
  }

  return ArrayLengthStorageFieldMatch{
      .Prefix = Prefix + ".dynamic_array",
      .KeyConstraints = std::move(KeyConstraints),
  };
}

std::optional<StaticArrayStorageFieldMatch>
getStaticArrayStorageFieldMatch(llvm::Value *StorageSlot) {
  auto getMatchFromOperands =
      [](llvm::Value *LHS,
         llvm::Value *RHS,
         llvm::User *User) -> std::optional<StaticArrayStorageFieldMatch> {
    auto LSlot = getUInt64Constant(LHS);
    auto RSlot = getUInt64Constant(RHS);
    if (LSlot.has_value() == RSlot.has_value()) {
      return std::nullopt;
    }
    uint64_t BaseSlot = LSlot.has_value() ? *LSlot : *RSlot;
    llvm::Value *Index = LSlot.has_value() ? RHS : LHS;
    unsigned OperandIndex = LSlot.has_value() ? 1 : 0;
    return StaticArrayStorageFieldMatch{
        .Prefix = "slot:" + std::to_string(BaseSlot) + ".static_array",
        .Index = getExtValuePtr(Index, User, OperandIndex),
    };
  };

  if (auto *Add = dyn_cast<llvm::BinaryOperator>(StorageSlot)) {
    if (Add->getOpcode() == llvm::Instruction::Add) {
      return getMatchFromOperands(Add->getOperand(0), Add->getOperand(1), Add);
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(StorageSlot)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_add") &&
        Call->arg_size() == 2) {
      return getMatchFromOperands(Call->getArgOperand(0), Call->getArgOperand(1),
                                  Call);
    }
  }

  return std::nullopt;
}

std::optional<unsigned> getLowMaskBitWidth(llvm::Value *V) {
  auto *CI = dyn_cast_or_null<llvm::ConstantInt>(V);
  if (CI == nullptr) {
    return std::nullopt;
  }

  const llvm::APInt &Mask = CI->getValue();
  unsigned Width = Mask.getActiveBits();
  if (Width == 0 || Width >= Mask.getBitWidth()) {
    return std::nullopt;
  }
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    bool Expected = I < Width;
    if (Mask[I] != Expected) {
      return std::nullopt;
    }
  }
  return Width;
}

struct PackedBitRange {
  unsigned Offset = 0;
  unsigned Width = 0;
};

std::optional<PackedBitRange> getClearMaskBitRange(llvm::Value *V) {
  auto *CI = dyn_cast_or_null<llvm::ConstantInt>(V);
  if (CI == nullptr) {
    return std::nullopt;
  }

  const llvm::APInt &Mask = CI->getValue();
  if (Mask.isAllOnes() || Mask.isZero()) {
    return std::nullopt;
  }

  std::optional<unsigned> Start;
  unsigned End = 0;
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    if (!Mask[I]) {
      if (!Start.has_value()) {
        Start = I;
      }
      End = I + 1;
    } else if (Start.has_value()) {
      for (unsigned J = I + 1; J < Mask.getBitWidth(); ++J) {
        if (!Mask[J]) {
          return std::nullopt;
        }
      }
      break;
    }
  }

  if (!Start.has_value() || End <= *Start) {
    return std::nullopt;
  }
  return PackedBitRange{.Offset = *Start, .Width = End - *Start};
}

llvm::Value *getBitwiseAndOtherOperand(llvm::Value *V, unsigned &MaskWidth) {
  auto getOther = [&](llvm::Value *LHS, llvm::Value *RHS) -> llvm::Value * {
    if (auto Width = getLowMaskBitWidth(LHS)) {
      MaskWidth = *Width;
      return RHS;
    }
    if (auto Width = getLowMaskBitWidth(RHS)) {
      MaskWidth = *Width;
      return LHS;
    }
    return nullptr;
  };

  if (auto *And = dyn_cast<llvm::BinaryOperator>(V)) {
    if (And->getOpcode() == llvm::Instruction::And) {
      return getOther(And->getOperand(0), And->getOperand(1));
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_and") &&
        Call->arg_size() == 2) {
      return getOther(Call->getArgOperand(0), Call->getArgOperand(1));
    }
  }
  return nullptr;
}

llvm::Value *getBitwiseAndOtherOperandForClearMask(llvm::Value *V,
                                                   PackedBitRange &Range) {
  auto getOther = [&](llvm::Value *LHS, llvm::Value *RHS) -> llvm::Value * {
    if (auto Match = getClearMaskBitRange(LHS)) {
      Range = *Match;
      return RHS;
    }
    if (auto Match = getClearMaskBitRange(RHS)) {
      Range = *Match;
      return LHS;
    }
    return nullptr;
  };

  if (auto *And = dyn_cast<llvm::BinaryOperator>(V)) {
    if (And->getOpcode() == llvm::Instruction::And) {
      return getOther(And->getOperand(0), And->getOperand(1));
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_and") &&
        Call->arg_size() == 2) {
      return getOther(Call->getArgOperand(0), Call->getArgOperand(1));
    }
  }
  return nullptr;
}

bool getBitwiseOrOperands(llvm::Value *V, llvm::Value *&LHS,
                          ExtValuePtr &LHSEvidence, llvm::Value *&RHS,
                          ExtValuePtr &RHSEvidence) {
  if (auto *Or = dyn_cast<llvm::BinaryOperator>(V)) {
    if (Or->getOpcode() == llvm::Instruction::Or) {
      LHS = Or->getOperand(0);
      LHSEvidence = getExtValuePtr(LHS, Or, 0);
      RHS = Or->getOperand(1);
      RHSEvidence = getExtValuePtr(RHS, Or, 1);
      return true;
    }
  }

  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_or") &&
        Call->arg_size() == 2) {
      LHS = Call->getArgOperand(0);
      LHSEvidence = getExtValuePtr(LHS, Call, 0);
      RHS = Call->getArgOperand(1);
      RHSEvidence = getExtValuePtr(RHS, Call, 1);
      return true;
    }
  }
  return false;
}

bool binaryOpHasSameValueOperand(llvm::BinaryOperator *Op, llvm::Value *V) {
  return Op != nullptr &&
         (notdec::passes::evm::detail::isSameValue(Op->getOperand(0), V) ||
          notdec::passes::evm::detail::isSameValue(Op->getOperand(1), V));
}

bool isBytesLengthFullLen(llvm::Value *V, llvm::Value *Slot) {
  if (auto *Call = dyn_cast_or_null<llvm::CallBase>(V)) {
    if (Call->arg_size() != 2) {
      return false;
    }
    bool IsDivByTwo =
        notdec::passes::evm::detail::isCallTo(Call, "evm_div") &&
        notdec::passes::evm::detail::isSameValue(Call->getArgOperand(0), Slot) &&
        notdec::passes::evm::detail::isConstantIntValue(Call->getArgOperand(1),
                                                        2);
    bool IsShrByOne =
        notdec::passes::evm::detail::isCallTo(Call, "evm_shr") &&
        notdec::passes::evm::detail::isConstantIntValue(Call->getArgOperand(0),
                                                        1) &&
        notdec::passes::evm::detail::isSameValue(Call->getArgOperand(1), Slot);
    return IsDivByTwo || IsShrByOne;
  }

  if (auto *Shift = dyn_cast_or_null<llvm::BinaryOperator>(V)) {
    return Shift->getOpcode() == llvm::Instruction::LShr &&
           notdec::passes::evm::detail::isSameValue(Shift->getOperand(0),
                                                    Slot) &&
           notdec::passes::evm::detail::isConstantIntValue(Shift->getOperand(1),
                                                           1);
  }
  return false;
}

bool isBytesLengthShortLen(llvm::Value *V, llvm::Value *FullLen) {
  auto *ShortLen = dyn_cast_or_null<llvm::BinaryOperator>(V);
  return ShortLen != nullptr && ShortLen->getOpcode() == llvm::Instruction::And &&
         binaryOpHasSameValueOperand(ShortLen, FullLen) &&
         (notdec::passes::evm::detail::isConstantIntValue(
              ShortLen->getOperand(0), 127) ||
          notdec::passes::evm::detail::isConstantIntValue(
              ShortLen->getOperand(1), 127));
}

bool matchStorageBytesLengthValue(llvm::Value *Length, llvm::Value *Slot) {
  auto *Select = dyn_cast_or_null<llvm::SelectInst>(Length);
  if (Select == nullptr) {
    return false;
  }

  auto *ShortCond = dyn_cast<llvm::ICmpInst>(Select->getCondition());
  if (ShortCond == nullptr ||
      ShortCond->getPredicate() != llvm::ICmpInst::ICMP_EQ ||
      !notdec::passes::evm::detail::isConstantIntValue(
          ShortCond->getOperand(1), 0)) {
    return false;
  }

  auto *LowBit = dyn_cast<llvm::BinaryOperator>(ShortCond->getOperand(0));
  if (LowBit == nullptr || LowBit->getOpcode() != llvm::Instruction::And ||
      !binaryOpHasSameValueOperand(LowBit, Slot) ||
      !(notdec::passes::evm::detail::isConstantIntValue(LowBit->getOperand(0),
                                                        1) ||
        notdec::passes::evm::detail::isConstantIntValue(LowBit->getOperand(1),
                                                        1))) {
    return false;
  }

  llvm::Value *ShortLen = Select->getTrueValue();
  llvm::Value *FullLen = Select->getFalseValue();
  return isBytesLengthFullLen(FullLen, Slot) &&
         isBytesLengthShortLen(ShortLen, FullLen);
}

llvm::Value *getShiftedValue(llvm::Value *V, unsigned &Offset) {
  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_shr") &&
        Call->arg_size() == 2) {
      auto Shift = getUInt64Constant(Call->getArgOperand(0));
      if (Shift.has_value() && *Shift < 256) {
        Offset = static_cast<unsigned>(*Shift);
        return Call->getArgOperand(1);
      }
    }
  }

  if (auto *Shift = dyn_cast<llvm::BinaryOperator>(V)) {
    if (Shift->getOpcode() == llvm::Instruction::LShr) {
      auto Amount = getUInt64Constant(Shift->getOperand(1));
      if (Amount.has_value() && *Amount < 256) {
        Offset = static_cast<unsigned>(*Amount);
        return Shift->getOperand(0);
      }
    }
  }

  Offset = 0;
  return V;
}

ExtValuePtr getShiftedWriteValue(llvm::Value *V, const ExtValuePtr &Evidence,
                                 unsigned &Offset) {
  if (auto *Call = dyn_cast<llvm::CallBase>(V)) {
    if (notdec::passes::evm::detail::isCallTo(Call, "evm_shl") &&
        Call->arg_size() == 2) {
      auto Shift = getUInt64Constant(Call->getArgOperand(0));
      if (Shift.has_value() && *Shift < 256) {
        Offset = static_cast<unsigned>(*Shift);
        return getExtValuePtr(Call->getArgOperand(1), Call, 1);
      }
    }
  }

  if (auto *Shift = dyn_cast<llvm::BinaryOperator>(V)) {
    if (Shift->getOpcode() == llvm::Instruction::Shl) {
      auto Amount = getUInt64Constant(Shift->getOperand(1));
      if (Amount.has_value() && *Amount < 256) {
        Offset = static_cast<unsigned>(*Amount);
        return getExtValuePtr(Shift->getOperand(0), Shift, 0);
      }
    }
  }

  Offset = 0;
  return Evidence;
}

std::optional<PackedStorageFieldReadMatch>
getPackedReadFromExtractedValue(llvm::CallBase &Load, llvm::Value *Extracted,
                                const StorageValueFieldPrefixMatch &FieldPrefix) {
  unsigned MaskWidth = 0;
  llvm::Value *Masked = getBitwiseAndOtherOperand(Extracted, MaskWidth);
  if (Masked == nullptr) {
    return std::nullopt;
  }

  unsigned Offset = 0;
  llvm::Value *Shifted = getShiftedValue(Masked, Offset);
  if (!notdec::passes::evm::detail::isSameValue(Shifted, &Load)) {
    return std::nullopt;
  }

  return PackedStorageFieldReadMatch{
      .FieldName = FieldPrefix.FieldName + ".packed@" +
                   std::to_string(Offset) + ":" + std::to_string(MaskWidth),
      .Value = Extracted,
      .KeyConstraints = FieldPrefix.KeyConstraints,
  };
}

std::optional<PackedStorageFieldReadMatch>
getPackedStorageFieldReadMatch(llvm::CallBase &Load) {
  auto FieldPrefix = getStorageValueFieldPrefixMatch(
      Load, Load.getArgOperand(0), /*AccessKind=*/1,
      /*UseField0ForMappingBase=*/true);
  if (!FieldPrefix.has_value()) {
    return std::nullopt;
  }

  for (llvm::User *User : Load.users()) {
    auto *DirectValue = dyn_cast<llvm::Value>(User);
    if (auto Match =
            getPackedReadFromExtractedValue(Load, DirectValue, *FieldPrefix)) {
      return Match;
    }

    for (llvm::User *NestedUser : User->users()) {
      auto *NestedValue = dyn_cast<llvm::Value>(NestedUser);
      if (auto Match =
              getPackedReadFromExtractedValue(Load, NestedValue, *FieldPrefix)) {
        return Match;
      }
    }
  }
  return std::nullopt;
}

std::optional<BytesStorageLengthMatch>
getBytesStorageLengthMatch(llvm::CallBase &Load) {
  auto FieldPrefix = getStorageValueFieldPrefixMatch(
      Load, Load.getArgOperand(0), /*AccessKind=*/1);

  if (!FieldPrefix.has_value()) {
    if (auto Array = getArrayStorageFieldMatch(Load, Load.getArgOperand(0),
                                               /*AccessKind=*/1)) {
      FieldPrefix = StorageValueFieldPrefixMatch{
          .FieldName = Array->Prefix + ".elem",
          .KeyConstraints = std::move(Array->KeyConstraints),
      };
      if (getStorageEvidenceValue(Array->Index) != nullptr) {
        FieldPrefix->KeyConstraints.push_back(MappingStorageKeyConstraint{
            .FieldName = Array->Prefix + ".index",
            .Key = Array->Index,
        });
      }
    } else if (auto StaticArray =
                   getStaticArrayStorageFieldMatch(Load.getArgOperand(0))) {
      FieldPrefix = StorageValueFieldPrefixMatch{
          .FieldName = StaticArray->Prefix + ".elem",
      };
      FieldPrefix->KeyConstraints.push_back(MappingStorageKeyConstraint{
          .FieldName = StaticArray->Prefix + ".index",
          .Key = StaticArray->Index,
      });
    }
  }

  if (!FieldPrefix.has_value()) {
    return std::nullopt;
  }

  llvm::SmallVector<llvm::Value *, 8> Worklist;
  llvm::SmallPtrSet<llvm::Value *, 16> Seen;
  for (llvm::User *User : Load.users()) {
    if (auto *V = dyn_cast<llvm::Value>(User)) {
      Worklist.push_back(V);
    }
  }

  unsigned Steps = 0;
  while (!Worklist.empty() && Steps++ < 32) {
    llvm::Value *V = Worklist.pop_back_val();
    if (V == nullptr || !Seen.insert(V).second) {
      continue;
    }
    if (matchStorageBytesLengthValue(V, &Load)) {
      return BytesStorageLengthMatch{
          .FieldName = FieldPrefix->FieldName + ".bytes.length",
          .Length = V,
          .KeyConstraints = std::move(FieldPrefix->KeyConstraints),
      };
    }
    for (llvm::User *User : V->users()) {
      if (auto *UserValue = dyn_cast<llvm::Value>(User)) {
        Worklist.push_back(UserValue);
      }
    }
  }
  return std::nullopt;
}

bool functionHasBytesLengthDecodeForBaseSlot(llvm::Function *F,
                                             llvm::Value *BaseSlot);

bool isBytesShortDataMask(llvm::Value *V) {
  auto *CI = dyn_cast_or_null<llvm::ConstantInt>(V);
  if (CI == nullptr) {
    return false;
  }

  const llvm::APInt &Mask = CI->getValue();
  if (Mask.getBitWidth() <= 8) {
    return false;
  }
  for (unsigned I = 0; I < Mask.getBitWidth(); ++I) {
    bool Expected = I >= 8;
    if (Mask[I] != Expected) {
      return false;
    }
  }
  return true;
}

bool matchStorageBytesShortDataValue(llvm::Value *Data, llvm::Value *Slot) {
  auto *And = dyn_cast_or_null<llvm::BinaryOperator>(Data);
  if (And == nullptr || And->getOpcode() != llvm::Instruction::And) {
    return false;
  }

  return (notdec::passes::evm::detail::isSameValue(And->getOperand(0), Slot) &&
          isBytesShortDataMask(And->getOperand(1))) ||
         (notdec::passes::evm::detail::isSameValue(And->getOperand(1), Slot) &&
          isBytesShortDataMask(And->getOperand(0)));
}

std::optional<BytesStorageShortDataMatch>
getBytesStorageShortDataMatch(llvm::CallBase &Load) {
  auto FieldPrefix = getStorageValueFieldPrefixMatch(
      Load, Load.getArgOperand(0), /*AccessKind=*/1);

  if (!FieldPrefix.has_value()) {
    if (auto Array = getArrayStorageFieldMatch(Load, Load.getArgOperand(0),
                                               /*AccessKind=*/1)) {
      FieldPrefix = StorageValueFieldPrefixMatch{
          .FieldName = Array->Prefix + ".elem",
          .KeyConstraints = std::move(Array->KeyConstraints),
      };
      if (getStorageEvidenceValue(Array->Index) != nullptr) {
        FieldPrefix->KeyConstraints.push_back(MappingStorageKeyConstraint{
            .FieldName = Array->Prefix + ".index",
            .Key = Array->Index,
        });
      }
    } else if (auto StaticArray =
                   getStaticArrayStorageFieldMatch(Load.getArgOperand(0))) {
      FieldPrefix = StorageValueFieldPrefixMatch{
          .FieldName = StaticArray->Prefix + ".elem",
      };
      FieldPrefix->KeyConstraints.push_back(MappingStorageKeyConstraint{
          .FieldName = StaticArray->Prefix + ".index",
          .Key = StaticArray->Index,
      });
    }
  }

  if (!FieldPrefix.has_value() ||
      !functionHasBytesLengthDecodeForBaseSlot(Load.getFunction(),
                                               Load.getArgOperand(0))) {
    return std::nullopt;
  }

  llvm::SmallVector<llvm::Value *, 8> Worklist;
  llvm::SmallPtrSet<llvm::Value *, 16> Seen;
  for (llvm::User *User : Load.users()) {
    if (auto *V = dyn_cast<llvm::Value>(User)) {
      Worklist.push_back(V);
    }
  }

  unsigned Steps = 0;
  while (!Worklist.empty() && Steps++ < 32) {
    llvm::Value *V = Worklist.pop_back_val();
    if (V == nullptr || !Seen.insert(V).second) {
      continue;
    }
    if (matchStorageBytesShortDataValue(V, &Load)) {
      return BytesStorageShortDataMatch{
          .FieldName = FieldPrefix->FieldName + ".bytes.short_data",
          .Data = V,
          .KeyConstraints = std::move(FieldPrefix->KeyConstraints),
      };
    }
    for (llvm::User *User : V->users()) {
      if (auto *UserValue = dyn_cast<llvm::Value>(User)) {
        Worklist.push_back(UserValue);
      }
    }
  }
  return std::nullopt;
}

bool functionHasBytesLengthDecodeForBaseSlot(llvm::Function *F,
                                             llvm::Value *BaseSlot) {
  if (F == nullptr) {
    return false;
  }

  for (llvm::BasicBlock &BB : *F) {
    for (llvm::Instruction &Inst : BB) {
      auto *Load = dyn_cast<llvm::CallBase>(&Inst);
      if (Load == nullptr ||
          !notdec::passes::evm::detail::isCallTo(Load, "evm_sload") ||
          Load->arg_size() != 1 ||
          !notdec::passes::evm::detail::isSameValue(Load->getArgOperand(0),
                                                    BaseSlot)) {
        continue;
      }

      llvm::SmallVector<llvm::Value *, 8> Worklist;
      llvm::SmallPtrSet<llvm::Value *, 16> Seen;
      for (llvm::User *User : Load->users()) {
        if (auto *V = dyn_cast<llvm::Value>(User)) {
          Worklist.push_back(V);
        }
      }

      unsigned Steps = 0;
      while (!Worklist.empty() && Steps++ < 32) {
        llvm::Value *V = Worklist.pop_back_val();
        if (V == nullptr || !Seen.insert(V).second) {
          continue;
        }
        if (matchStorageBytesLengthValue(V, Load)) {
          return true;
        }
        for (llvm::User *User : V->users()) {
          if (auto *UserValue = dyn_cast<llvm::Value>(User)) {
            Worklist.push_back(UserValue);
          }
        }
      }
    }
  }
  return false;
}

std::optional<BytesStorageLongElemMatch>
getBytesStorageLongElemMatch(llvm::CallBase &Access, llvm::Value *StorageSlot,
                             uint64_t AccessKind) {
  auto Match = notdec::passes::evm::detail::matchStorageArrayDataAccess(
      Access, StorageSlot, AccessKind);
  if (!Match.has_value() ||
      !functionHasBytesLengthDecodeForBaseSlot(Access.getFunction(),
                                               getStorageEvidenceValue(
                                                   Match->BaseSlot))) {
    return std::nullopt;
  }

  auto MatchBaseSlot = getStorageEvidenceValue(Match->BaseSlot);
  auto Base = getStorageFieldPrefixFromBaseSlot(MatchBaseSlot);
  auto BaseValue = getStorageValueFieldPrefixFromSlotExpression(
      MatchBaseSlot, /*UseField0ForMappingBase=*/false);
  if (!Base.has_value() && !BaseValue.has_value()) {
    return std::nullopt;
  }

  std::string Prefix;
  std::vector<MappingStorageKeyConstraint> KeyConstraints;
  if (BaseValue.has_value()) {
    Prefix = BaseValue->FieldName;
    KeyConstraints = std::move(BaseValue->KeyConstraints);
  } else {
    Prefix = Base->Prefix;
    KeyConstraints = std::move(Base->KeyConstraints);
  }

  return BytesStorageLongElemMatch{
      .Prefix = Prefix + ".bytes",
      .Index = getDynamicArrayIndex(StorageSlot, Match->DataHash),
      .KeyConstraints = std::move(KeyConstraints),
  };
}

llvm::CallBase *getSameSlotSLoad(llvm::Value *V, llvm::Value *StorageSlot) {
  auto *Load = dyn_cast_or_null<llvm::CallBase>(V);
  if (Load == nullptr ||
      !notdec::passes::evm::detail::isCallTo(Load, "evm_sload") ||
      Load->arg_size() != 1) {
    return nullptr;
  }
  if (!notdec::passes::evm::detail::isSameValue(Load->getArgOperand(0),
                                                StorageSlot)) {
    return nullptr;
  }
  return Load;
}

std::optional<PackedStorageFieldWriteMatch>
getPackedStorageFieldWriteMatch(llvm::Value *StorageSlot,
                                llvm::Value *StoredValue,
                                llvm::CallBase &Store) {
  auto FieldPrefix = getStorageValueFieldPrefixMatch(
      Store, StorageSlot, /*AccessKind=*/2,
      /*UseField0ForMappingBase=*/true);
  if (!FieldPrefix.has_value()) {
    return std::nullopt;
  }

  llvm::Value *OrLHS = nullptr;
  llvm::Value *OrRHS = nullptr;
  ExtValuePtr OrLHSEvidence = static_cast<llvm::Value *>(nullptr);
  ExtValuePtr OrRHSEvidence = static_cast<llvm::Value *>(nullptr);
  if (!getBitwiseOrOperands(StoredValue, OrLHS, OrLHSEvidence, OrRHS,
                            OrRHSEvidence)) {
    return std::nullopt;
  }

  auto tryMatch = [&](llvm::Value *ClearPart, llvm::Value *WritePart,
                      const ExtValuePtr &WritePartEvidence)
      -> std::optional<PackedStorageFieldWriteMatch> {
    PackedBitRange Range;
    llvm::Value *OldValue =
        getBitwiseAndOtherOperandForClearMask(ClearPart, Range);
    if (getSameSlotSLoad(OldValue, StorageSlot) == nullptr) {
      return std::nullopt;
    }

    unsigned Offset = 0;
    ExtValuePtr Value = getShiftedWriteValue(WritePart, WritePartEvidence,
                                             Offset);
    if (Offset != Range.Offset || Range.Width == 0) {
      return std::nullopt;
    }

    return PackedStorageFieldWriteMatch{
        .FieldName = FieldPrefix->FieldName + ".packed@" +
                     std::to_string(Range.Offset) + ":" +
                     std::to_string(Range.Width),
        .Value = Value,
        .KeyConstraints = FieldPrefix->KeyConstraints,
    };
  };

  if (auto Match = tryMatch(OrLHS, OrRHS, OrRHSEvidence)) {
    return Match;
  }
  return tryMatch(OrRHS, OrLHS, OrLHSEvidence);
}

bool isPackedWritePreservedWordLoad(llvm::CallBase &Load) {
  if (!notdec::passes::evm::detail::isCallTo(&Load, "evm_sload") ||
      Load.arg_size() != 1) {
    return false;
  }

  for (llvm::User *AndUser : Load.users()) {
    PackedBitRange Range;
    if (getBitwiseAndOtherOperandForClearMask(dyn_cast<llvm::Value>(AndUser),
                                              Range) == nullptr) {
      continue;
    }
    for (llvm::User *OrUser : AndUser->users()) {
      auto *StoredValue = dyn_cast<llvm::Value>(OrUser);
      if (StoredValue == nullptr) {
        continue;
      }
      for (llvm::User *StoreUser : OrUser->users()) {
        auto *Store = dyn_cast<llvm::CallBase>(StoreUser);
        if (Store == nullptr ||
            !notdec::passes::evm::detail::isCallTo(Store, "evm_sstore") ||
            Store->arg_size() != 2 ||
            !notdec::passes::evm::detail::isSameValue(Store->getArgOperand(0),
                                                      Load.getArgOperand(0)) ||
            !notdec::passes::evm::detail::isSameValue(Store->getArgOperand(1),
                                                      StoredValue)) {
          continue;
        }
        if (getPackedStorageFieldWriteMatch(Store->getArgOperand(0),
                                            Store->getArgOperand(1), *Store)) {
          return true;
        }
      }
    }
  }
  return false;
}

void ConstraintsGenerator::MLsubVisitor::addEVMRuntimeSemanticConstraints(
    llvm::CallBase &I) {
  auto *F = I.getCalledFunction();
  if (F == nullptr) {
    return;
  }

  auto markArg = [&](unsigned Index, llvm::StringRef SemanticName) {
    if (Index < I.arg_size() &&
        I.getArgOperand(Index)->getType()->isIntegerTy(256)) {
      addEVMSemanticConstraint(
          cg, getExtValuePtr(I.getArgOperand(Index), &I, Index), SemanticName);
    }
  };
  auto markRet = [&](llvm::StringRef SemanticName) {
    if (!I.getType()->isVoidTy() && I.getType()->isIntegerTy(256)) {
      addEVMSemanticConstraint(cg, &I, SemanticName);
    }
  };

  StringRef Name = F->getName();
  if (Name == "evm_address" || Name == "evm_caller" ||
      Name == "evm_origin" || Name == "evm_coinbase") {
    markRet("address");
    return;
  }
  if (Name == "evm_create" || Name == "evm_create2") {
    markRet("address");
    markArg(0, "integer");
    markArg(2, "integer");
    if (Name == "evm_create2") {
      markArg(3, "integer");
    }
    return;
  }
  if (Name == "evm_balance" || Name == "evm_extcodesize" ||
      Name == "evm_extcodehash") {
    markArg(0, "address");
    markRet("integer");
    return;
  }
  if (Name == "evm_extcodecopy") {
    markArg(1, "address");
    markArg(3, "integer");
    markArg(4, "integer");
    return;
  }
  if (Name == "evm_sload") {
    markArg(0, "storage_key");
    if (I.arg_size() == 1 && !I.getType()->isVoidTy()) {
      if (auto BytesLength = getBytesStorageLengthMatch(I)) {
        addStorageKeyConstraints(cg, BytesLength->KeyConstraints);

        auto FieldTy = cg.getOrCreateStorageField(BytesLength->FieldName, 256);
        if (auto LengthTy = getStorageEvidenceType(cg, BytesLength->Length)) {
          cg.addSubtype(FieldTy, *LengthTy);
        }

        if (auto ShortData = getBytesStorageShortDataMatch(I)) {
          addStorageKeyConstraints(cg, ShortData->KeyConstraints);

          auto ShortDataFieldTy =
              cg.getOrCreateStorageField(ShortData->FieldName, 256);
          if (auto DataTy = getStorageEvidenceType(cg, ShortData->Data)) {
            cg.addSubtype(ShortDataFieldTy, *DataTy);
          }
        }
      } else if (auto ArrayLength = getArrayLengthStorageFieldMatch(I)) {
        addStorageKeyConstraints(cg, ArrayLength->KeyConstraints);

        auto FieldTy =
            cg.getOrCreateStorageField(ArrayLength->Prefix + ".length");
        auto ResultTy = cg.getOrInsertNode(&I);
        cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
      } else if (isPackedWritePreservedWordLoad(I)) {
        return;
      } else if (auto BytesLong =
                     getBytesStorageLongElemMatch(I, I.getArgOperand(0),
                                                  /*AccessKind=*/1)) {
        addStorageKeyConstraints(cg, BytesLong->KeyConstraints);
        if (getStorageEvidenceValue(BytesLong->Index) != nullptr) {
          addStorageValueEvidenceConstraint(
              cg, BytesLong->Prefix + ".long_index", BytesLong->Index);
        }

        auto FieldTy =
            cg.getOrCreateStorageField(BytesLong->Prefix + ".long_elem");
        auto ResultTy = cg.getOrInsertNode(&I);
        cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
      } else if (auto Mapping =
                     getMappingStorageFieldMatch(I, I.getArgOperand(0),
                                                 /*AccessKind=*/1)) {
        if (auto Packed = getPackedStorageFieldReadMatch(I)) {
          addStorageKeyConstraints(cg, Packed->KeyConstraints);

          auto FieldTy = cg.getOrCreateStorageField(Packed->FieldName, 256);
          if (auto ValueTy = getStorageEvidenceType(cg, Packed->Value)) {
            cg.addSubtype(FieldTy, *ValueTy);
          }
        } else {
          addStorageKeyConstraints(cg, Mapping->KeyConstraints);

          auto FieldTy = cg.getOrCreateStorageField(Mapping->ValueFieldName);
          auto ResultTy = cg.getOrInsertNode(&I);
          cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
        }
      } else if (auto Array =
                     getArrayStorageFieldMatch(I, I.getArgOperand(0),
                                               /*AccessKind=*/1)) {
        addStorageKeyConstraints(cg, Array->KeyConstraints);
        if (getStorageEvidenceValue(Array->Index) != nullptr) {
          addStorageValueEvidenceConstraint(cg, Array->Prefix + ".index",
                                            Array->Index);
        }

        auto FieldTy = cg.getOrCreateStorageField(Array->Prefix + ".elem");
        auto ResultTy = cg.getOrInsertNode(&I);
        cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
      } else if (auto StaticArray =
                     getStaticArrayStorageFieldMatch(I.getArgOperand(0))) {
        addStorageValueEvidenceConstraint(cg, StaticArray->Prefix + ".index",
                                          StaticArray->Index);

        auto FieldTy =
            cg.getOrCreateStorageField(StaticArray->Prefix + ".elem");
        auto ResultTy = cg.getOrInsertNode(&I);
        cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
      } else if (auto Packed = getPackedStorageFieldReadMatch(I)) {
        auto FieldTy = cg.getOrCreateStorageField(Packed->FieldName, 256);
        if (auto ValueTy = getStorageEvidenceType(cg, Packed->Value)) {
          cg.addSubtype(FieldTy, *ValueTy);
        }
      } else if (auto FieldName =
                     getDirectStorageSlotFieldName(I.getArgOperand(0))) {
        auto FieldTy = cg.getOrCreateStorageField(*FieldName);
        auto ResultTy = cg.getOrInsertNode(&I);
        cg.addSubtype(FieldTy, binarysub::make_ptr_load(ResultTy, 256));
      }
    }
    return;
  }
  if (Name == "evm_sstore") {
    markArg(0, "storage_key");
    if (I.arg_size() == 2) {
      if (auto Mapping = getMappingStorageFieldMatch(I, I.getArgOperand(0),
                                                     /*AccessKind=*/2)) {
        if (auto Packed = getPackedStorageFieldWriteMatch(
                I.getArgOperand(0), I.getArgOperand(1), I)) {
          addStorageKeyConstraints(cg, Packed->KeyConstraints);

          auto FieldTy = cg.getOrCreateStorageField(Packed->FieldName, 256);
          if (auto ValueTy = getStorageEvidenceType(cg, Packed->Value)) {
            cg.addSubtype(*ValueTy, FieldTy);
          }
        } else {
          addStorageKeyConstraints(cg, Mapping->KeyConstraints);

          auto FieldTy = cg.getOrCreateStorageField(Mapping->ValueFieldName);
          auto ValueTy =
              cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(1), &I, 1));
          cg.addSubtype(FieldTy, binarysub::make_ptr_store(ValueTy, 256));
        }
      } else if (auto BytesLong =
                     getBytesStorageLongElemMatch(I, I.getArgOperand(0),
                                                  /*AccessKind=*/2)) {
        addStorageKeyConstraints(cg, BytesLong->KeyConstraints);
        if (getStorageEvidenceValue(BytesLong->Index) != nullptr) {
          addStorageValueEvidenceConstraint(
              cg, BytesLong->Prefix + ".long_index", BytesLong->Index);
        }

        auto FieldTy =
            cg.getOrCreateStorageField(BytesLong->Prefix + ".long_elem");
        auto ValueTy =
            cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(1), &I, 1));
        cg.addSubtype(FieldTy, binarysub::make_ptr_store(ValueTy, 256));
      } else if (auto Array =
                     getArrayStorageFieldMatch(I, I.getArgOperand(0),
                                               /*AccessKind=*/2)) {
        addStorageKeyConstraints(cg, Array->KeyConstraints);
        if (getStorageEvidenceValue(Array->Index) != nullptr) {
          addStorageValueEvidenceConstraint(cg, Array->Prefix + ".index",
                                            Array->Index);
        }

        auto FieldTy = cg.getOrCreateStorageField(Array->Prefix + ".elem");
        auto ValueTy =
            cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(1), &I, 1));
        cg.addSubtype(FieldTy, binarysub::make_ptr_store(ValueTy, 256));
      } else if (auto StaticArray =
                     getStaticArrayStorageFieldMatch(I.getArgOperand(0))) {
        addStorageValueEvidenceConstraint(cg, StaticArray->Prefix + ".index",
                                          StaticArray->Index);

        auto FieldTy =
            cg.getOrCreateStorageField(StaticArray->Prefix + ".elem");
        auto ValueTy =
            cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(1), &I, 1));
        cg.addSubtype(FieldTy, binarysub::make_ptr_store(ValueTy, 256));
      } else if (auto Packed = getPackedStorageFieldWriteMatch(
                     I.getArgOperand(0), I.getArgOperand(1), I)) {
        addStorageKeyConstraints(cg, Packed->KeyConstraints);

        auto FieldTy = cg.getOrCreateStorageField(Packed->FieldName, 256);
        if (auto ValueTy = getStorageEvidenceType(cg, Packed->Value)) {
          cg.addSubtype(*ValueTy, FieldTy);
        }
      } else if (auto FieldName =
                     getDirectStorageSlotFieldName(I.getArgOperand(0))) {
        auto FieldTy = cg.getOrCreateStorageField(*FieldName);
        auto ValueTy =
            cg.getOrInsertNode(getExtValuePtr(I.getArgOperand(1), &I, 1));
        cg.addSubtype(FieldTy, binarysub::make_ptr_store(ValueTy, 256));
      }
    }
    return;
  }
  if (Name == "evm_call" || Name == "evm_callcode") {
    markArg(3, "integer");
    markArg(4, "address");
    markArg(5, "integer");
    markArg(7, "integer");
    markArg(9, "integer");
    markRet("integer");
    return;
  }
  if (Name == "evm_delegatecall" || Name == "evm_staticcall") {
    markArg(3, "integer");
    markArg(4, "address");
    markArg(6, "integer");
    markArg(8, "integer");
    markRet("integer");
    return;
  }
}

bool ConstraintsGenerator::MLsubVisitor::handleIntrinsicCall(
    llvm::CallBase &I) {
  auto Target = I.getCalledFunction();
  if (!Target->isIntrinsic()) {
    return false;
  }
  auto ID = Target->getIntrinsicID();
  switch (ID) {
  case Intrinsic::memset:
  case Intrinsic::memcpy:
  case Intrinsic::memmove:
    return true;
  default:
    break;
  }
  if (ID == Intrinsic::assume) {
    return true;
  }
  if (isMinMaxIntrinsic(ID)) {
    assert(I.arg_size() == 2 && "min/max intrinsic must have two operands");
    auto RetVar = cg.getOrInsertNode(&I);
    auto Src1 = getExtValuePtr(I.getArgOperand(0), &I, 0);
    auto Src2 = getExtValuePtr(I.getArgOperand(1), &I, 1);
    auto Src1Var = cg.getOrInsertNode(Src1);
    auto Src2Var = cg.getOrInsertNode(Src2);
    // LLVM 22 folds integer icmp+select into min/max intrinsics. Keep the
    // old frozen-IR behavior by modeling them as a select-like join.
    cg.setNonPointer(Src1);
    cg.setNonPointer(Src2);
    cg.setNonPointer(&I);
    cg.addSubtype(Src1Var, RetVar);
    cg.addSubtype(Src2Var, RetVar);
    return true;
  }
  // auto ID = Target->getIntrinsicID();
  if (I.getType()->isAggregateType()) {
    // ignore this call and handle the value in visitExtractValue
    return true;
  }
  return false;
}

// An actual argument that is a computed field address, not a pointer value the
// caller already holds: `inttoptr(add(base, const))`, a GEP, or a cast of one.
// The access-only ablation passes a fresh placeholder to the callee for these
// arguments, so the callee's requirements stay on its parameter and do not flow
// back through the address value into the caller's field.
static bool isComputedAddressValue(const ExtValuePtr &Val) {
  const llvm::Value *V = ConstraintsGenerator::extValueAsValue(Val);
  if (V == nullptr) {
    return false;
  }
  if (auto *Gep = llvm::dyn_cast<llvm::GetElementPtrInst>(V)) {
    return !Gep->hasAllZeroIndices();
  }
  auto *Cast = llvm::dyn_cast<llvm::CastInst>(V);
  if (Cast == nullptr ||
      !llvm::isa<llvm::IntToPtrInst, llvm::BitCastInst>(Cast)) {
    return false;
  }
  // A pointer value produced from an integer address computation.  Only the
  // casted value is a computed address; a raw integer add passed as a scalar
  // argument must keep its value flow.
  V = Cast->getOperand(0);
  if (auto *Gep = llvm::dyn_cast<llvm::GetElementPtrInst>(V)) {
    return !Gep->hasAllZeroIndices();
  }
  if (auto *BO = llvm::dyn_cast<llvm::BinaryOperator>(V)) {
    return BO->getOpcode() == llvm::Instruction::Add;
  }
  return false;
}

void ConstraintsGenerator::MLsubVisitor::visitCallBase(CallBase &I) {
  auto Target = I.getCalledFunction();
  if (Target) {
    if (Target->getName().starts_with("llvm.dbg") ||
        Target->getName().starts_with("llvm.lifetime")) {
      return;
    }
  }

  if (Target == nullptr) {
    // TODO indirect call
    std::cerr
        << __FILE__ << ":" << __LINE__ << ": "
        << "Warn: ConstraintsGenerator: indirect call not supported yet\n";
    return;
  }

  // TODO if is allocation function, treat as alloca inst
  if (isHeapAllocationCall(I)) {
    cg.createNode(&I);
    // set as pointer type
    cg.setPointer(&I);
    cg.ContraVariantValues.insert(&I);
  } else if (handleEVMMarkerCall(I)) {
    return;
  } else if (shouldIgnoreRuntimeCall(I)) {
    addEVMRuntimeSemanticConstraints(I);
    return;
  } else if (handleIntrinsicCall(I)) {
    return;
  } else {
    // Call within the SCC:
    auto Func = Target;
    // metadata 实参只出现在带 metadata 的 intrinsic（如
    // llvm.experimental.noalias.scope.decl）里；这类调用没有可推理的
    // 类型信息，直接跳过，避免 convertSimpleTypeVal 对 metadata 求
    // size=0 崩溃。
    for (unsigned i = 0; i < I.arg_size(); ++i) {
      if (I.getArgOperand(i)->getType()->isMetadataTy()) {
        return;
      }
    }
    std::vector<SimpleType> Args;
    for (unsigned i = 0; i < I.arg_size(); ++i) {
      auto ArgVal = getExtValuePtr(I.getArgOperand(i), &I, i);
      auto ValVar = cg.getOrInsertNode(ArgVal);
      cg.recordCallArgAddress(ArgVal);
      if (cg.AddressOffsetAtAccessOnly && isComputedAddressValue(ArgVal)) {
        // The caller's field keeps its local requirements; the callee infers
        // its parameter from its own body instead of from this address value.
        ValVar = binarysub::make_variable(cg.lvl, cg.PointerSize);
        ++cg.AccessOnlyCallArgs;
      }
      Args.push_back(ValVar);
    }
    SimpleType Ret = nullptr;
    if (!I.getType()->isVoidTy()) {
      if (I.getType()->isAggregateType()) {
        Ret = cg.makeCallAggregateReturnRecord(I);
      } else {
        Ret = cg.getOrInsertNode(&I);
      }
    }
    // Import semantics from the JSON policy: "ret_alias_of_arg": {"memcpy": 0}
    // declares that the returned value is the same object as argument k.  Two
    // same-level variables connected in both directions are merged by the
    // solver, which reproduces what a lifted body encodes by returning the
    // result of the import call that received argument k.  Declarations have no
    // body, so without this the callee's parameter and result never join and it
    // cannot act as a merge hub for pointer arguments.
    // "pointer_args": the annotated positions are pointers to caller-owned
    // objects; an empty record bound is this codebase's representation of
    // "pointer to an object with no known fields yet" (see
    // makeAggregateReturnFieldSeed), and it satisfies hasPointerLikeEvidence.
    for (unsigned int PointerArg : lookupPointerArgs(*Target)) {
      if (PointerArg < Args.size() && Args[PointerArg] != nullptr) {
        cg.addSubtype(Args[PointerArg], binarysub::make_record({}));
      }
    }
    if (Ret != nullptr && lookupPointerRet(*Target)) {
      cg.addSubtype(Ret, binarysub::make_record({}));
    }
    // Copy semantics: for memcpy/strcpy/... the destination and the source have
    // the same pointee type; two same-level variables connected in both
    // directions are merged by the solver.  This is the piece the lifted stub
    // body used to provide through the recognized llvm.memcpy intrinsic.
    for (auto [LHS, RHS] : lookupArgAliases(*Target)) {
      if (LHS < Args.size() && RHS < Args.size() && Args[LHS] != nullptr &&
          Args[RHS] != nullptr) {
        cg.addSubtype(Args[LHS], Args[RHS]);
        cg.addSubtype(Args[RHS], Args[LHS]);
      }
    }
    if (Ret != nullptr) {
      if (auto AliasArg = lookupRetAliasOfArg(*Target)) {
        if (*AliasArg < Args.size() && Args[*AliasArg] != nullptr) {
          cg.addSubtype(Args[*AliasArg], Ret);
          // Bidirectional by default (the solver merges the two variables);
          // NOTDEC_IMPORT_SEMANTICS=ret1 keeps it one-way, so the returned value
          // inherits the destination's shape without dragging the caller's
          // object into the destination's class.
          static const bool OneWay = [] {
            const char *V = std::getenv("NOTDEC_IMPORT_SEMANTICS");
            return V != nullptr && llvm::StringRef(V) == "ret1";
          }();
          if (!OneWay) {
            cg.addSubtype(Ret, Args[*AliasArg]);
          }
        }
      }
    }
    auto ActualFunc = binarysub::make_function(Args, Ret);
    if (cg.SCCs.count(Target)) {
      auto F = cg.getNodeOrNull(Func);
      std::vector<SimpleType> FormalArgs;
      FormalArgs.reserve(Func->arg_size());
      for (auto &Arg : Func->args()) {
        FormalArgs.push_back(cg.getNodeOrNull(&Arg));
      }
      SimpleType FormalRet = nullptr;
      if (Ret != nullptr && !Func->getReturnType()->isAggregateType()) {
        FormalRet = cg.getNodeOrNull(ReturnValue{.Func = Func});
      }
      auto FormalFunc = binarysub::make_function(FormalArgs, FormalRet);
      cg.deferCallConstraint(I, *Func, F, ActualFunc, FormalFunc);
    } else {
      // create and save to CallToInstance map. instance with summary later
      auto It = cg.unhandledCalls.insert({&I, ActualFunc});
      assert(It.second && "Insert unhandledCalls failed!");
    }
  }
}

void ConstraintsGenerator::MLsubVisitor::visitReturnInst(ReturnInst &I) {
  auto *SrcVal = I.getReturnValue();
  if (SrcVal == nullptr) { // ret void.
    return;
  }
  if (SrcVal->getType()->isAggregateType()) {
    cg.addAggregateReturnConstraints(SrcVal, I);
    return;
  }
  auto Src = cg.getOrInsertNode(getExtValuePtr(SrcVal, &I, 0));
  auto Dst = cg.getNodeOrNull(ReturnValue{.Func = I.getFunction()});
  // src is a subtype of dest
  cg.addSubtype(Src, Dst);
  // Polymorphic wrapper: the marker recorded "ret == arg i"
  // (!notdec.mlsub.local_ret_alias_of_arg) for a function that returns the
  // object it was handed.  Tie the returned value to that argument HERE, inside
  // the wrapper, so the relation holds per instance instead of leaking through
  // the callee's shared formal.  The setter only attaches the metadata when the
  // two values have the same width (see Metadata.h), so no width check is
  // repeated here; a malformed/out-of-range payload is ignored.
  if (auto ArgNo = getLocalRetAliasOfArg(*I.getFunction())) {
    auto *ArgVal = I.getFunction()->getArg(*ArgNo);
    auto ArgNode = cg.getNodeOrNull(getExtValuePtr(ArgVal, &I, 0));
    if (ArgNode != nullptr) {
      cg.addSubtype(Src, ArgNode);
      cg.addSubtype(ArgNode, Src);
    }
  }
  cg.ReturnValueMergeCandidates.push_back(
      ConstraintsGenerator::ReturnValueMergeCandidate{
          .Return = &I, .Operand = Src, .FunctionReturn = Dst});
}

void ConstraintsGenerator::MLsubVisitor::visitPHINode(PHINode &I) {
  // A predecessor block may appear before the PHI block in the function's
  // block list. In that case visiting the predecessor has already created
  // the PHI node through an operand lookup, so reuse it here.
  cg.getOrInsertNode(&I);
  // Defer constraints generation (and unification) to handlePHINodes
  phiNodes.push_back(&I);
}

void ConstraintsGenerator::MLsubVisitor::handlePHINodes() {
  for (auto I : phiNodes) {
    auto P = cg.getNodeOrNull(I);
    for (long i = 0; i < I->getNumIncomingValues(); i++) {
      auto *Src = I->getIncomingValue(i);
      auto SrcVar = cg.getOrInsertNode(getExtValuePtr(Src, I, i));
      // One event per incoming value; selecting a phi node is done with the
      // event filter ("site=phi-watch;id=<vs#>").
      if (binarysub::event_log_enabled(binarysub::EventSource::Frontend,
                                       "phi-watch")) {
        std::string Extra =
            "fn=" + I->getFunction()->getName().str() +
            " phi=" + toStableString(getExtValuePtr(I, I, -1)) +
            " incoming=" + std::to_string(i) +
            " src_value=" + toStableString(getExtValuePtr(Src, I, i));
        binarysub::event_log(binarysub::EventSource::Frontend, "phi-watch",
                             SrcVar, P, Extra);
      }
      cg.addSubtype(SrcVar, P);
    }
  }
}

unsigned ConstraintsGenerator::getLLVMTypeSize(Type *ElemTy) {
  if (ElemTy->isPointerTy()) {
    assert(PointerSize != 0);
    return PointerSize;
  }
  const auto Size = ElemTy->getPrimitiveSizeInBits();
  assert(Size != 0);
  return Size;
}

void ConstraintsGenerator::MLsubVisitor::visitLoadInst(LoadInst &I) {
  // A lane split out of a wide access by the Scalarizer is not a source-level
  // member access.  Keep the loaded value typeable for its users, but do not
  // create pointer/pointee evidence for the lane.
  if (I.getMetadata(notdec::mlsub::KIND_SCALARIZER_LANE) != nullptr) {
    cg.getOrInsertNode(&I);
    return;
  }
  // if this is access to table, then we ignore the type, and return func ptr.
  auto Node = cg.getNodeOrNull(getExtValuePtr(I.getPointerOperand(), &I, 0));
  if (!Node) {
    if (lowerConstantExprGEPAddress(cg, I.getPointerOperand(), I, 0,
                                    I.getModule()->getDataLayout())) {
      Node = cg.getNodeOrNull(getExtValuePtr(I.getPointerOperand(), &I, 0));
    }
  }
  if (!Node) {
    if (auto CE = dyn_cast<ConstantExpr>(I.getPointerOperand())) {
      if (CE->getOpcode() == Instruction::BitCast) {
        if (auto CE2 = dyn_cast<ConstantExpr>(CE->getOperand(0))) {
          CE = CE2;
        }
      }
      if (CE->getOpcode() == Instruction::GetElementPtr) {
        return;
      }
    }
  }

  auto PtrVal = cg.getOrInsertNode(getExtValuePtr(I.getPointerOperand(), &I, 0));
  auto RetVal = cg.getOrInsertNode(&I);
  auto BitSize = cg.getLLVMTypeSize(I.getType());
  auto Addr = getExtValuePtr(I.getPointerOperand(), &I, 0);

  // A canary slot is frame padding; do not turn its load/store into a field.
  const bool CanaryAccess = isStackCanarySlotValue(Addr);
  if (!CanaryAccess) {
    cg.recordAccessAddress(Addr);
    cg.addConstantMemoryField(Addr);
    cg.addAccessCapability(
        PtrVal, ptrAccessCapability(RetVal, BitSize, /*Store=*/false),
        "load:" + toStableString(Addr) + "[" + std::to_string(BitSize) + "]");
  }
}

void ConstraintsGenerator::MLsubVisitor::visitStoreInst(StoreInst &I) {
  // See visitLoadInst: a scalarizer lane must not define struct members.  The
  // stored value keeps its own node so its producers stay typed.
  if (I.getMetadata(notdec::mlsub::KIND_SCALARIZER_LANE) != nullptr) {
    cg.getOrInsertNode(getExtValuePtr(I.getValueOperand(), &I, 0));
    return;
  }
  // if this is access to table, then we ignore the type, and return func ptr.
  auto Node = cg.getNodeOrNull(getExtValuePtr(I.getPointerOperand(), &I, 1));
  if (!Node) {
    if (lowerConstantExprGEPAddress(cg, I.getPointerOperand(), I, 1,
                                    I.getModule()->getDataLayout())) {
      Node = cg.getNodeOrNull(getExtValuePtr(I.getPointerOperand(), &I, 1));
    }
  }
  if (!Node) {
    if (auto CE = dyn_cast<ConstantExpr>(I.getPointerOperand())) {
      if (CE->getOpcode() == Instruction::BitCast) {
        if (auto CE2 = dyn_cast<ConstantExpr>(CE->getOperand(0))) {
          CE = CE2;
        }
      }
      if (CE->getOpcode() == Instruction::GetElementPtr) {
        return;
      }
    }
  }

  auto PtrVal = cg.getOrInsertNode(getExtValuePtr(I.getPointerOperand(), &I, 1));
  auto BitSize = cg.getLLVMTypeSize(I.getValueOperand()->getType());
  auto StoreVal = cg.getOrInsertNode(getExtValuePtr(I.getValueOperand(), &I, 0));
  auto Addr = getExtValuePtr(I.getPointerOperand(), &I, 1);

  // Stack-canary stores write ABI padding into the frame, not an object member.
  // Skip both the constant-address field and the pointer store capability so
  // the slot cannot reappear as a field after object merge.
  const bool CanaryAccess = isStackCanarySlotValue(Addr) ||
                            isOpaqueSegmentReadValue(I.getValueOperand());
  if (!CanaryAccess) {
    cg.recordAccessAddress(Addr);
    cg.recordStore(Addr, StoreVal, BitSize, &I);
    cg.addConstantMemoryField(Addr);
    cg.addAccessCapability(
        PtrVal, ptrAccessCapability(StoreVal, BitSize, /*Store=*/true),
        "store:" + toStableString(Addr) + "[" + std::to_string(BitSize) + "]");
  }
}

void ConstraintsGenerator::MLsubVisitor::visitAllocaInst(AllocaInst &I) {
  cg.createNode(&I);
  // set as pointer type
  cg.setPointer(&I);
  cg.ContraVariantValues.insert(&I);
}

void ConstraintsGenerator::MLsubVisitor::visitGetElementPtrInst(
    GetElementPtrInst &Gep) {
  // A lane address (base + element) created by the Scalarizer must not become a
  // field of the base pointer's pointee: the base is a byte pointer used by a
  // copy, not a struct pointer.  Keep the address value itself typeable.
  if (Gep.getMetadata(notdec::mlsub::KIND_SCALARIZER_LANE) != nullptr) {
    cg.getOrInsertNode(&Gep);
    return;
  }
  // supress warnings for table gep
  if (Gep.getPointerOperand()->getName().starts_with("table_")) {
    return;
  }

  if (lowerGEPOperatorAsPtrAdd(cg, cast<GEPOperator>(Gep), Gep,
                               Gep.getModule()->getDataLayout(), &Gep)) {
    return;
  }

  std::cerr << "Warning: MLsubVisitor::visitGetElementPtrInst: "
               "skip unsupported GEP offset lowering: "
            << toStableString(&Gep) << "\n";
}

void ConstraintsGenerator::addCmpConstraint(const ExtValuePtr LHS,
                                            const ExtValuePtr RHS,
                                            llvm::ICmpInst *I) {
  auto Left = LHS;
  auto Right = RHS;
  llvmValue2ExtVal(Left, I, 0);
  llvmValue2ExtVal(Right, I, 1);
  getOrInsertNode(Left);
  getOrInsertNode(Right);
  getPNINode(Left).unify(getPNINode(Right));
}

void ConstraintsGenerator::addAddConstraint(ExtValuePtr LHS, ExtValuePtr RHS,
                                            llvm::BinaryOperator *I) {
  llvmValue2ExtVal(LHS, I, 0);
  llvmValue2ExtVal(RHS, I, 1);
  auto Left = &getOrInsertPNINode(LHS);
  auto Right = &getOrInsertPNINode(RHS);
  getOrInsertPNINode(I);
  // addAddCons 的求解规则表只覆盖 PN related 两侧（i/I/p/P）；一侧
  // NotPN 时规则无法应用，跳过约束（与断言及 solve 前提保持一致）。
  if (Left->isPNRelated() && Right->isPNRelated()) {
    PG.addAddCons(getPNIValue(LHS), getPNIValue(RHS), getPNIValue(I), I);
  }
}
void ConstraintsGenerator::addSubConstraint(ExtValuePtr LHS, ExtValuePtr RHS,
                                            llvm::BinaryOperator *I) {
  llvmValue2ExtVal(LHS, I, 0);
  llvmValue2ExtVal(RHS, I, 1);
  auto Left = &getOrInsertPNINode(LHS);
  auto Right = &getOrInsertPNINode(RHS);
  getOrInsertPNINode(I);
  if (Left->isPNRelated() && Right->isPNRelated()) {
    PG.addSubCons(getPNIValue(LHS), getPNIValue(RHS), getPNIValue(I), I);
  }
}

void ConstraintsGenerator::MLsubVisitor::visitICmpInst(ICmpInst &I) {
  auto *Src1 = I.getOperand(0);
  auto *Src2 = I.getOperand(1);

  cg.addCmpConstraint(Src1, Src2, &I);

  // type the inst as bool?
  assert(I.getType()->isIntegerTy(1));
  cg.createNode(&I);
}

void ConstraintsGenerator::MLsubVisitor::visitSelectInst(SelectInst &I) {
  auto DstVar = cg.getOrInsertNode(&I);
  auto *Src1 = I.getTrueValue();
  auto *Src2 = I.getFalseValue();
  auto Src1Var = cg.getOrInsertNode(getExtValuePtr(Src1, &I, 1));
  auto Src2Var = cg.getOrInsertNode(getExtValuePtr(Src2, &I, 2));
  // Not generate boolean constraints. Because it must be i1.
  cg.addSubtype(Src1Var, DstVar);
  cg.addSubtype(Src2Var, DstVar);
}

void ConstraintsGenerator::MLsubVisitor::visitAdd(BinaryOperator &I) {
  auto *Src1 = I.getOperand(0);
  auto *Src2 = I.getOperand(1);

  cg.addAddConstraint(Src1, Src2, &I);
}

void ConstraintsGenerator::MLsubVisitor::visitSub(BinaryOperator &I) {
  auto *Src1 = I.getOperand(0);
  auto *Src2 = I.getOperand(1);

  cg.addSubConstraint(Src1, Src2, &I);
}

void ConstraintsGenerator::MLsubVisitor::visitAnd(BinaryOperator &I) {
  // llvm::errs() << "visiting " << __FUNCTION__ << " \n";
  auto *Src1 = I.getOperand(0);
  auto *Src2 = I.getOperand(1);
  unsigned Src1Ind = 0;
  unsigned Src2Ind = 1;
  ensureSequence(Src1, Src2, Src1Ind, Src2Ind);

  auto Src1Node = cg.getOrInsertNode(getExtValuePtr(Src1, &I, Src1Ind));
  auto Src2Node = cg.getOrInsertNode(getExtValuePtr(Src2, &I, Src2Ind));
  auto RetNode = cg.getOrInsertNode(&I);

  if (auto CI = dyn_cast<ConstantInt>(Src2)) {
    // at least most of the bits are passed, View as pointer alignment.
    if (constantHasAllPointerTagMiddleBits(*CI)) {
      // act as simple assignment
      cg.addSubtype(RetNode, Src1Node);
      return;
    }
  } else {
    // llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
    //              << "Warn: And op without constant: " << I << "\n";
  }
  cg.setNonPointer(getExtValuePtr(Src1, &I, Src1Ind));
  cg.setNonPointer(getExtValuePtr(Src2, &I, Src2Ind));
  cg.setNonPointer(&I);
  return;
}

void ConstraintsGenerator::MLsubVisitor::visitOr(BinaryOperator &I) {
  // llvm::errs() << "Visiting " << __FUNCTION__ << " \n";
  auto *Src1 = I.getOperand(0);
  auto *Src2 = I.getOperand(1);
  unsigned Src1Ind = 0;
  unsigned Src2Ind = 1;
  ensureSequence(Src1, Src2, Src1Ind, Src2Ind);

  auto Src1Node = cg.getOrInsertNode(getExtValuePtr(Src1, &I, Src1Ind));
  auto Src2Node = cg.getOrInsertNode(getExtValuePtr(Src2, &I, Src2Ind));
  auto RetNode = cg.getOrInsertNode(&I);

  if (auto CI = dyn_cast<ConstantInt>(Src2)) {
    // at least most of the bits are passed, View as pointer alignment.
    if (constantHasNoPointerTagMiddleBits(*CI)) {
      // act as simple assignment
      cg.addSubtype(RetNode, Src1Node);
      return;
    }
  } else {
    // llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
    //              << "Warn: Or op without constant: " << I << "\n";
  }
  // view as numeric operation?
  cg.setNonPointer(getExtValuePtr(Src1, &I, Src1Ind));
  cg.setNonPointer(getExtValuePtr(Src2, &I, Src2Ind));
  cg.setNonPointer(&I);
  return;
}

void ConstraintsGenerator::MLsubVisitor::visitInstruction(Instruction &I) {
  bool UnhandledReturn = false;
  std::vector<unsigned> UnhandledOperands;

  // return value
  if (I.getType()->isVoidTy()) {
    // skip void type
  } else if (ConstraintsGenerator::opTypes.count(I.getOpcode()) &&
             ConstraintsGenerator::opTypes.at(I.getOpcode())
                 .addRetConstraint(&I, cg)) {
    // good
  } else {
    UnhandledReturn = true;
  }
  // for each op
  for (unsigned Ind = 0; Ind < I.getNumOperands(); ++Ind) {
    auto Op = I.getOperand(Ind);
    if (Op->getType()->isVoidTy()) {
      // skip void type
    } else if (ConstraintsGenerator::opTypes.count(I.getOpcode()) &&
               ConstraintsGenerator::opTypes.at(I.getOpcode())
                   .addOpConstraint(Ind, &I, cg)) {
      // good
    } else {
      UnhandledOperands.push_back(Ind);
    }
  }

  if (!UnhandledReturn && UnhandledOperands.empty()) {
    return;
  }

  // Printing an Instruction constructs an LLVM SlotTracker for the whole
  // module. On large DebugInfo inputs that made warnings cost more than the
  // constraint work itself, and the old operand loop printed the same
  // instruction repeatedly. Keep one compact, stable warning per instruction.
  llvm::errs() << "WARN: MLsubVisitor: unhandled instruction function="
               << I.getFunction()->getName() << " opcode=" << I.getOpcodeName();
  if (I.hasName()) {
    llvm::errs() << " value=" << I.getName();
  }
  llvm::errs() << " parts=";
  bool NeedComma = false;
  if (UnhandledReturn) {
    llvm::errs() << "return";
    NeedComma = true;
  }
  for (unsigned Ind : UnhandledOperands) {
    if (NeedComma) {
      llvm::errs() << ',';
    }
    llvm::errs() << "op" << Ind;
    NeedComma = true;
  }
  llvm::errs() << '\n';
}

// Helper function for string comparison
static bool strEq(const char *S1, const char *S2) {
  return strcmp(S1, S2) == 0;
}

// PcodeOpType method implementations
bool ConstraintsGenerator::PcodeOpType::addRetConstraint(
    Instruction *I, ConstraintsGenerator &cg) const {
  // only create Covariant constraints, use addSubtype to handle contra-variant.
  auto N = cg.createNode(I);
  if (I->getType()->isVoidTy()) {
    return false;
  }
  const char *ty = output;
  if (ty == nullptr) { // no action
    return true;
  } else if (strEq(ty, "sint")) {
    cg.setNonPointer(I);
    auto SintNode = binarysub::make_primitive("sint", cg.getSize(I));
    cg.addSubtype(SintNode, N);
    return true;
  } else if (strEq(ty, "uint")) {
    cg.setNonPointer(I);
    auto UintNode = binarysub::make_primitive("uint", cg.getSize(I));
    cg.addSubtype(UintNode, N);
    return true;
  } else if (strEq(ty, "int")) {
    cg.setNonPointer(I);
    return true;
  } else if (strEq(ty, "float")) {
    auto FloatNode = binarysub::make_primitive("float", cg.getSize(I));
    cg.addSubtype(FloatNode, N);
    return true;
  }

  return false;
}

bool ConstraintsGenerator::PcodeOpType::addOpConstraint(
    unsigned Index, Instruction *I, ConstraintsGenerator &cg) const {
  assert(size >= 0 && static_cast<unsigned>(size) == I->getNumOperands() &&
         "input size not match");
  auto Op = I->getOperand(Index);
  if (Op->getType()->isVoidTy()) {
    return false;
  }
  auto N = cg.getOrInsertNode(getExtValuePtr(Op, I, Index));
  const char *ty = inputs[Index];
  if (ty == nullptr) {
    return true;
  } else if (strEq(ty, "sint")) {
    cg.setNonPointer(getExtValuePtr(Op, I, Index));
    auto SintNode = binarysub::make_primitive(
        "sint", cg.getSize(getExtValuePtr(Op, I, Index)));
    cg.addSubtype(N, SintNode);
    return true;
  } else if (strEq(ty, "uint")) {
    cg.setNonPointer(getExtValuePtr(Op, I, Index));
    auto UintNode = binarysub::make_primitive(
        "uint", cg.getSize(getExtValuePtr(Op, I, Index)));
    cg.addSubtype(N, UintNode);
    return true;
  } else if (strEq(ty, "int")) {
    cg.setNonPointer(getExtValuePtr(Op, I, Index));
    return true;
  } else if (strEq(ty, "float")) {
    auto FloatNode =
        binarysub::make_primitive("float",
                                  cg.getSize(getExtValuePtr(Op, I, Index)));
    cg.addSubtype(N, FloatNode);
    return true;
  }
  return false;
}

// Static member definition for opTypes
const std::map<unsigned, ConstraintsGenerator::PcodeOpType>
    ConstraintsGenerator::opTypes = {
        // for Trunc, ZExt, SExt
        {Instruction::SExt, {"sint", 1, (const char *[1]){"sint"}}},
        {Instruction::ZExt, {"uint", 1, (const char *[1]){"uint"}}},
        {Instruction::Trunc, {"int", 1, (const char *[1]){"int"}}},

        // other cast insts: FPToUIInst, FPToSIInst, UIToFPInst, SIToFPInst
        {Instruction::FPToUI, {"uint", 1, (const char *[1]){nullptr}}},
        {Instruction::FPToSI, {"sint", 1, (const char *[1]){nullptr}}},
        {Instruction::UIToFP, {nullptr, 1, (const char *[1]){"uint"}}},
        {Instruction::SIToFP, {nullptr, 1, (const char *[1]){"sint"}}},
        {Instruction::FAdd, {"float", 2, (const char *[2]){"float", "float"}}},
        {Instruction::FSub, {"float", 2, (const char *[2]){"float", "float"}}},
        {Instruction::FMul, {"float", 2, (const char *[2]){"float", "float"}}},
        {Instruction::FDiv, {"float", 2, (const char *[2]){"float", "float"}}},

        {Instruction::UDiv, {"uint", 2, (const char *[2]){"uint", "uint"}}},
        {Instruction::SDiv, {"sint", 2, (const char *[2]){"sint", "sint"}}},
        {Instruction::URem, {"uint", 2, (const char *[2]){"uint", "uint"}}},
        {Instruction::SRem, {"sint", 2, (const char *[2]){"sint", "sint"}}},
        {Instruction::Xor, {"uint", 2, (const char *[2]){"uint", "uint"}}},

        // {Instruction::Add, {"int", (const char *[2]){"int", "int"}, 2}},
        // {Instruction::Sub, {"int", (const char *[2]){"int", "int"}, 2}},
        {Instruction::Mul, {"int", 2, (const char *[2]){"int", "int"}}},

        {Instruction::Shl, {"int", 2, (const char *[2]){"int", "int"}}},
        {Instruction::LShr, {"uint", 2, (const char *[2]){"uint", "uint"}}},
        {Instruction::AShr, {"sint", 2, (const char *[2]){"sint", "uint"}}},
        // {Instruction::And, {"int", (const char *[2]){"int", "int"}, 2}},
        // {Instruction::Or, {"int", (const char *[2]){"int", "int"}, 2}},
};

// #endregion ConstraintsGenerator::MLsubVisitor

} // namespace notdec::mlsub
