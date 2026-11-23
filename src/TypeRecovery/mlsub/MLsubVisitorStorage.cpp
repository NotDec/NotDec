
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Analysis/ValueTracking.h>
#include "Passes/evm/support/PatternHelpers.h"
#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"
#include "notdec/TypeRecovery/mlsub/MLsubVisitorImpl.h"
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
#include "Utils/Files.h"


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

// EVM 存储语义：storage slot 判定、packed/bytes 解码、array data 访问、
// 位掩码/移位模式，以及从 marker call 注入存储约束。
//
// 从 MLsubVisitor.cpp 拆出来的：getUInt64Constant 与 makeEVMSemanticPrimitive
// 只在这一段使用，随之移动。

static SimpleType makeEVMSemanticPrimitive(llvm::StringRef Name) {
  return binarysub::make_primitive(("prim.uint256.evm." + Name).str(), 256);
}

static std::optional<std::uint64_t> getUInt64Constant(const Value *V) {
  const auto *CI = dyn_cast_or_null<ConstantInt>(V);
  if (CI == nullptr || CI->getValue().getActiveBits() > 64) {
    return std::nullopt;
  }
  return CI->getZExtValue();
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

} // namespace notdec::mlsub
