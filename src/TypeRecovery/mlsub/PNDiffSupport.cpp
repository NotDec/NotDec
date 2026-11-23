
#include <cstdlib>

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

// PNDiff/指针运算辅助：PNDiff 值到 LLVM 值的解析、偏移区间匹配、函数指针表
// 判定、GEP 的 ptr-add 规范化（含常量表达式 GEP）。
//
// 从 MLsubSemanticInputs.cpp 拆出来的：这一段只依赖类声明和 binarysub 类型。

llvm::Value *getPNDiffLLVMValue(const ExtValuePtr &Val) {
  if (auto *V = std::get_if<llvm::Value *>(&Val)) {
    return *V;
  }
  if (auto *C = std::get_if<UConstant>(&Val)) {
    return C->Val;
  }
  return nullptr;
}

std::optional<int64_t> getPNDiffIntConstantValue(const ExtValuePtr &Val) {
  auto *Value = getPNDiffLLVMValue(Val);
  auto *CI = llvm::dyn_cast_or_null<llvm::ConstantInt>(Value);
  if (CI == nullptr || CI->getValue().getSignificantBits() > 64) {
    return std::nullopt;
  }
  return CI->getValue().getSExtValue();
}

OffsetRange getUnknownPNDiffOffsetRange() {
  return OffsetRange{.offset = 0, .access = {{1, 0}}};
}

bool isUnknownPNDiffOffsetRange(const OffsetRange &Range) {
  return Range == getUnknownPNDiffOffsetRange();
}

// Stride ablation (NOTDEC_NO_STRIDE_COLLECT=1)：前端照旧走同一条地址表达式
// 分析，但交给类型侧的 offset label 只保留常量子项，不再带 `+Ni`。这个 label
// 是 TypeBuilder 数组/嵌套结构体折叠（convertStruct 的 AllStrides 分支）的唯一
// 输入，所以关掉它等于在源头关掉 stride 恢复，layout 那一侧一行不用改。
// 只清收集到的步长：`@0+1i` 这个 unknown 哨兵和负 stride 过滤属于分析本身的
// 约定，不属于“收集到的步长”，不在这里一起清（否则 unknown 会变成常量 0）。
bool noStrideCollect() {
  static const bool Enabled = binarysub::env_flag("NOTDEC_NO_STRIDE_COLLECT");
  return Enabled;
}

OffsetRange dropStrideTerms(OffsetRange Range) {
  if (noStrideCollect()) {
    Range.access.clear();
  }
  return Range;
}

std::optional<uint64_t> parseConstantFieldOffset(llvm::StringRef FieldName) {
  if (FieldName.empty() || FieldName.contains("+") ||
      FieldName.contains("i")) {
    return std::nullopt;
  }
  if (FieldName.starts_with("@")) {
    FieldName = FieldName.drop_front();
  }
  uint64_t Offset = 0;
  if (FieldName.getAsInteger(10, Offset)) {
    return std::nullopt;
  }
  return Offset;
}

std::optional<OffsetRange> matchPNDiffOffsetRange(llvm::Value *I) {
  assert(I->getType()->isIntegerTy());
  if (auto *CI = llvm::dyn_cast<llvm::ConstantInt>(I)) {
    auto Constant = getPNDiffIntConstantValue(ExtValuePtr{CI});
    if (!Constant) {
      return std::nullopt;
    }
    return OffsetRange{.offset = *Constant};
  }
  if (!llvm::isa<llvm::BinaryOperator>(I)) {
    return std::nullopt;
  }

  auto *BinOp = llvm::cast<llvm::BinaryOperator>(I);
  auto Opcode = BinOp->getOpcode();
  if (Opcode != llvm::Instruction::Add && Opcode != llvm::Instruction::Mul &&
      Opcode != llvm::Instruction::Shl) {
    return std::nullopt;
  }

  auto *Src1 = BinOp->getOperand(0);
  auto *Src2 = BinOp->getOperand(1);
  if (llvm::isa<llvm::ConstantInt>(Src1) && llvm::isa<llvm::ConstantInt>(Src2)) {
    assert(false && "Constant at both sides. Run Optimization first!");
  }
  if (llvm::isa<llvm::ConstantInt>(Src1) && !llvm::isa<llvm::ConstantInt>(Src2) &&
      Opcode != llvm::Instruction::Shl) {
    // X64 源码级 IR 分支不跑 InstCombine，-O0 下 add/mul 的常量操作数
    // 保持源码顺序可能在左侧；add/mul 可交换，swap 语义不变（shl 不
    // 可交换，保持原样走 nullopt，不在这里 swap）。
    std::swap(Src1, Src2);
  }

  if (Opcode == llvm::Instruction::Add) {
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) +
        matchPNDiffOffsetRange(Src2).value_or(getUnknownPNDiffOffsetRange());
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  if (Opcode == llvm::Instruction::Mul) {
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) *
        matchPNDiffOffsetRange(Src2).value_or(getUnknownPNDiffOffsetRange());
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  if (Opcode == llvm::Instruction::Shl && llvm::isa<llvm::ConstantInt>(Src2)) {
    auto Shift = getPNDiffIntConstantValue(ExtValuePtr{Src2});
    if (!Shift || *Shift < 0 || *Shift >= 63) {
      return std::nullopt;
    }
    auto Result =
        matchPNDiffOffsetRange(Src1).value_or(getUnknownPNDiffOffsetRange()) *
        (int64_t{1} << *Shift);
    if (isUnknownPNDiffOffsetRange(Result)) {
      return std::nullopt;
    }
    return Result;
  }
  return std::nullopt;
}

std::optional<OffsetRange> matchPNDiffOffsetRangeNoNegativeAccess(
    const ExtValuePtr &Val) {
  auto *Value = getPNDiffLLVMValue(Val);
  if (Value == nullptr || !Value->getType()->isIntegerTy()) {
    return std::nullopt;
  }
  auto R = matchPNDiffOffsetRange(Value);
  if (!R) {
    return std::nullopt;
  }
  R->access.erase(std::remove_if(R->access.begin(), R->access.end(),
                                 [](ArrayOffset Val) { return Val.Size < 0; }),
                  R->access.end());
  if (noStrideCollect()) {
    // unknown 哨兵（`@0+1i`）是“这条整数表达式算不出常量偏移”，不是常量 0；
    // A1 下宁可不发这条 ptr-add 事实，也不要编一个 `@0` 的成员出来。
    if (isUnknownPNDiffOffsetRange(*R)) {
      return std::nullopt;
    }
    return dropStrideTerms(std::move(*R));
  }
  return R;
}

std::string formatPNDiffInstruction(void *Inst) {
  auto *I = static_cast<llvm::Instruction *>(Inst);
  if (I == nullptr) {
    return "<null-inst>";
  }
  std::string S;
  llvm::raw_string_ostream OS(S);
  I->print(OS);
  return OS.str();
}

bool isFunctionPointerTable(const llvm::GlobalVariable &GV) {
  auto *TableTy = GV.getValueType();
  if (!TableTy->isArrayTy()) {
    return false;
  }

  auto *ElemTy = TableTy->getArrayElementType();
  if (!ElemTy->isPointerTy()) {
    return false;
  }

  if (!GV.hasInitializer()) {
    return false;
  }
  auto *Init = GV.getInitializer();
  if (Init == nullptr) {
    return false;
  }

  // Opaque pointer mode no longer exposes the pointee from `ptr`, so only
  // trust tables whose initializer entries are visibly functions or casts of
  // functions.
  for (const auto &Op : Init->operands()) {
    auto *Entry = dyn_cast<Constant>(Op.get());
    if (Entry == nullptr) {
      continue;
    }
    if (isa<Function>(Entry)) {
      return true;
    }
    auto *CE = dyn_cast<ConstantExpr>(Entry);
    if (CE == nullptr || !CE->isCast()) {
      continue;
    }
    if (isa<Function>(CE->getOperand(0))) {
      return true;
    }
  }

  return false;
}

std::optional<int64_t> getSigned64ConstantAddress(const llvm::ConstantInt &CI) {
  const llvm::APInt &Value = CI.getValue();
  if (!Value.isSignedIntN(64)) {
    llvm::errs() << "Warning: skip constant memory field outside int64 range: "
                 << CI << "\n";
    return std::nullopt;
  }
  return Value.getSExtValue();
}

std::optional<int64_t> getSigned64APInt(const llvm::APInt &Value) {
  if (!Value.isSignedIntN(64)) {
    return std::nullopt;
  }
  return Value.getSExtValue();
}

std::optional<OffsetRange> getGEPOffsetRange(const llvm::GEPOperator &GEP,
                                             const llvm::DataLayout &DL) {
  if (GEP.getPointerOperandType()->isVectorTy() || GEP.getType()->isVectorTy()) {
    return std::nullopt;
  }

  auto BitWidth = DL.getIndexTypeSizeInBits(GEP.getPointerOperandType());
  llvm::APInt ConstantOffset(BitWidth, 0, true);
  if (GEP.accumulateConstantOffset(DL, ConstantOffset)) {
    auto Offset = getSigned64APInt(ConstantOffset);
    if (!Offset) {
      return std::nullopt;
    }
    return OffsetRange{.offset = *Offset};
  }

  llvm::SmallMapVector<llvm::Value *, llvm::APInt, 4> VariableOffsets;
  ConstantOffset = llvm::APInt(BitWidth, 0, true);
  if (!GEP.collectOffset(DL, BitWidth, VariableOffsets, ConstantOffset)) {
    return std::nullopt;
  }

  auto Offset = getSigned64APInt(ConstantOffset);
  if (!Offset) {
    return std::nullopt;
  }

  OffsetRange Range{.offset = *Offset};
  for (const auto &Entry : VariableOffsets) {
    auto Scale = getSigned64APInt(Entry.second);
    if (!Scale) {
      return std::nullopt;
    }
    if (*Scale == 0) {
      continue;
    }
    // OffsetRange can model array-like dynamic steps, but later record sizing
    // assumes non-negative access sizes. Keep negative dynamic addressing out
    // of field constraints until the type builder has a representation for it.
    if (*Scale < 0) {
      return std::nullopt;
    }
    Range.access.emplace_back(*Scale);
  }
  return dropStrideTerms(std::move(Range));
}

bool lowerGEPOperatorAsPtrAdd(ConstraintsGenerator &CG,
                              const llvm::GEPOperator &GEP,
                              llvm::User &GEPUser, const llvm::DataLayout &DL,
                              ExtValuePtr Result) {
  if (GEP.getPointerOperand()->getName().starts_with("table_")) {
    return false;
  }

  auto *BaseValue = const_cast<llvm::Value *>(GEP.getPointerOperand());
  auto Base = getExtValuePtr(BaseValue, &GEPUser,
                             llvm::GEPOperator::getPointerOperandIndex());
  if (GEP.hasAllZeroIndices()) {
    CG.getOrInsertNode(Base);
    CG.addRemapType(Result, Base);
    return true;
  }

  auto Offset = getGEPOffsetRange(GEP, DL);
  if (!Offset || Offset->hasNegativeBaseOffset()) {
    return false;
  }

  CG.setAsPtrAdd(Base, Result, std::move(*Offset),
                 "gep:" + toStableString(Base) + Offset->str() + "->" +
                     toStableString(Result));
  return true;
}

bool lowerConstantExprGEPAddress(ConstraintsGenerator &CG, llvm::Value *Ptr,
                                 llvm::User &User, long OpInd,
                                 const llvm::DataLayout &DL) {
  auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Ptr);
  if (CE == nullptr) {
    return false;
  }

  if (CE->getOpcode() == llvm::Instruction::BitCast) {
    auto *InnerCE = llvm::dyn_cast<llvm::ConstantExpr>(CE->getOperand(0));
    if (InnerCE == nullptr ||
        InnerCE->getOpcode() != llvm::Instruction::GetElementPtr) {
      return false;
    }

    auto InnerResult = getExtValuePtr(InnerCE, CE, 0);
    if (!lowerGEPOperatorAsPtrAdd(CG, llvm::cast<llvm::GEPOperator>(*InnerCE),
                                  *InnerCE, DL, InnerResult)) {
      return false;
    }

    auto BitCastResult = getExtValuePtr(CE, &User, OpInd);
    CG.addRemapType(BitCastResult, InnerResult);
    return true;
  }

  if (CE->getOpcode() != llvm::Instruction::GetElementPtr) {
    return false;
  }

  auto Result = getExtValuePtr(CE, &User, OpInd);
  return lowerGEPOperatorAsPtrAdd(CG, llvm::cast<llvm::GEPOperator>(*CE), *CE,
                                  DL, Result);
}

[[noreturn]] void failSignatureOverride(llvm::StringRef Path,
                                        llvm::StringRef Message) {
  llvm::errs() << "Error: invalid MLsub override";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failExtraConstraints(llvm::StringRef Path,
                                       llvm::StringRef Message) {
  llvm::errs() << "Error: invalid MLsub extra constraints";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failPolyPolicy(llvm::StringRef Path,
                                 llvm::StringRef Message) {
  llvm::errs() << "Error: invalid NOTDEC_POLY_FUNCS policy";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

[[noreturn]] void failPNDiffPolicy(llvm::StringRef Path,
                                   llvm::StringRef Message) {
  llvm::errs() << "Error: invalid NOTDEC_PNDIFF_POLICY_OVERRIDE policy";
  if (!Path.empty()) {
    llvm::errs() << " at " << Path;
  }
  llvm::errs() << ": " << Message << "\n";
  // User input error: exit cleanly instead of dumping core in an
  // interactive loop.
  std::exit(1);
}

} // namespace notdec::mlsub
