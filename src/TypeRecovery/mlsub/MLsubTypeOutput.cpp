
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

// 类型落地：ExtValue 的 SimpleType 转换、聚合返回记录与槽位、PNDiff 变量对
// 的统一，以及 convertSimpleTypeVal 的常量/指令分支。
//
// 从 MLsubRecovery.cpp 拆出来的：只依赖类声明和 binarysub 类型，没有用到文件内
// 匿名命名空间辅助。

SimpleType ConstraintsGenerator::convertSimpleType(ExtValuePtr Val) {
  if (auto V = std::get_if<llvm::Value *>(&Val)) {
    return convertSimpleTypeVal(*V, nullptr, -1);
  } else if (std::get_if<ReturnValue>(&Val)) {
    return binarysub::make_variable(lvl, getSize(Val));
  } else if (auto IC = std::get_if<UConstant>(&Val)) {
    return convertSimpleTypeVal(IC->Val, IC->User, IC->OpInd);
  } else if (auto CA = std::get_if<ConstantAddr>(&Val)) {
    // as field access.
    auto res = binarysub::fresh_variable(lvl, getSize(Val));
    if (!MaterializingMergeTargets) {
      if (auto Offset = getSigned64ConstantAddress(*CA->Val)) {
        std::vector<std::pair<std::string, SimpleType>> fields;
        fields.push_back({OffsetRange{.offset = *Offset}.str(), res});
        addSubtype(MemoryType, binarysub::make_record(std::move(fields)));
      }
      addSubtype(res, binarysub::make_record({}));
    }
    return res;
  }
  llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
               << "ERROR: ConstraintsGenerator::convertSimpleType unhandled "
                  "type of ExtValPtr\n";
  std::abort();
}

SimpleType ConstraintsGenerator::makeAggregateReturnRecord(
    llvm::Type *Ty,
    const std::function<SimpleType(unsigned, llvm::Type *)> &MakeField) {
  std::vector<std::pair<std::string, SimpleType>> Fields;
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    Fields.reserve(StructTy->getNumElements());
    for (unsigned I = 0; I < StructTy->getNumElements(); ++I) {
      Fields.emplace_back(std::to_string(I),
                          MakeField(I, StructTy->getElementType(I)));
    }
  } else if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    Fields.reserve(ArrayTy->getNumElements());
    for (unsigned I = 0; I < ArrayTy->getNumElements(); ++I) {
      Fields.emplace_back(std::to_string(I),
                          MakeField(I, ArrayTy->getElementType()));
    }
  } else {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "ERROR: unsupported aggregate return type: " << *Ty
                 << "\n";
    std::abort();
  }
  return binarysub::make_record(std::move(Fields));
}

SimpleType makeAggregateReturnFieldSeed(llvm::Type *Ty,
                                        unsigned PointerSize) {
  if (Ty->isIntegerTy(1)) {
    return binarysub::make_primitive("bool", 1);
  }
  if (Ty->isIntegerTy()) {
    return binarysub::make_primitive("uint",
                                     Ty->getScalarSizeInBits());
  }
  if (Ty->isFloatingPointTy()) {
    return binarysub::make_primitive("float",
                                     Ty->getScalarSizeInBits());
  }
  if (Ty->isPointerTy() || Ty->isFunctionTy()) {
    return binarysub::make_record({});
  }
  llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
               << "ERROR: unsupported aggregate return field type: " << *Ty
               << "\n";
  std::abort();
}

SimpleType
ConstraintsGenerator::makeFunctionAggregateReturnRecord(llvm::Function &Func) {
  return makeAggregateReturnRecord(
      Func.getReturnType(), [&](unsigned Index, llvm::Type *FieldTy) {
        auto Slot = getOrInsertNode(ReturnValue{
            .Func = &Func, .Index = static_cast<int32_t>(Index)});
        auto Seed = makeAggregateReturnFieldSeed(FieldTy, PointerSize);
        if (DeferFunctionTypeSeeds) {
          FunctionSeedConstraints.push_back({Seed, Slot});
        } else {
          addSubtype(Seed, Slot);
        }
        return Slot;
      });
}

SimpleType
ConstraintsGenerator::getOrCreateCallAggregateReturnSlot(llvm::CallBase &Call,
                                                         unsigned Index) {
  auto Key = std::make_pair(&Call, Index);
  auto It = AggregateCallReturnSlots.find(Key);
  if (It != AggregateCallReturnSlots.end()) {
    return It->second;
  }
  auto *Ty = Call.getType();
  llvm::Type *FieldTy = nullptr;
  if (auto *StructTy = dyn_cast<StructType>(Ty)) {
    FieldTy = StructTy->getElementType(Index);
  } else if (auto *ArrayTy = dyn_cast<ArrayType>(Ty)) {
    FieldTy = ArrayTy->getElementType();
  } else {
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "ERROR: call is not aggregate typed: " << Call << "\n";
    std::abort();
  }
  auto Slot = binarysub::make_variable(lvl, getLLVMTypeSize(FieldTy));
  addSubtype(makeAggregateReturnFieldSeed(FieldTy, PointerSize), Slot);
  AggregateCallReturnSlots.emplace(Key, Slot);
  return Slot;
}

SimpleType
ConstraintsGenerator::makeCallAggregateReturnRecord(llvm::CallBase &Call) {
  return makeAggregateReturnRecord(
      Call.getType(), [&](unsigned Index, llvm::Type *) {
        return getOrCreateCallAggregateReturnSlot(Call, Index);
      });
}

void ConstraintsGenerator::addAggregateReturnConstraints(llvm::Value *Agg,
                                                         llvm::ReturnInst &Ret) {
  auto *Insert = dyn_cast<InsertValueInst>(Agg);
  if (Insert == nullptr) {
    return;
  }
  addAggregateReturnConstraints(Insert->getAggregateOperand(), Ret);
  auto Indices = Insert->getIndices();
  if (Indices.size() != 1) {
    return;
  }
  auto *Inserted = Insert->getInsertedValueOperand();
  if (Inserted->getType()->isAggregateType() || Inserted->getType()->isVoidTy()) {
    return;
  }
  auto Src = getOrInsertNode(getExtValuePtr(
      Inserted, Insert, InsertValueInst::getInsertedValueOperandIndex()));
  auto Dst = getOrInsertNode(ReturnValue{
      .Func = Ret.getFunction(), .Index = static_cast<int32_t>(Indices[0])});
  addSubtype(Src, Dst);
}

void ConstraintsGenerator::maybeUnifyPNDiffTypeVariablePair(
    const SimpleType &Lhs, const SimpleType &Rhs) {
  if (!EnablePNDiffTypeVariableClosureUnification || !Lhs || !Rhs) {
    return;
  }
  if (!Lhs->isVariableState() || !Rhs->isVariableState()) {
    return;
  }

  auto gatherMappedValues = [&](const SimpleType &Ty) {
    std::vector<ExtValuePtr> Values;
    const auto &Reverse = V2N.rev();
    auto It = Reverse.find(Ty);
    if (It == Reverse.end()) {
      return Values;
    }
    Values.assign(It->second.begin(), It->second.end());
    return Values;
  };

  auto LeftValues = gatherMappedValues(Lhs);
  auto RightValues = gatherMappedValues(Rhs);
  if (LeftValues.empty() || RightValues.empty()) {
    return;
  }

  unifyPNDiffValueGroups(LeftValues, RightValues, Lhs, Rhs);
}

void ConstraintsGenerator::unifyPNDiffValueGroups(
    llvm::ArrayRef<ExtValuePtr> LeftValues,
    llvm::ArrayRef<ExtValuePtr> RightValues, const SimpleType &Lhs,
    const SimpleType &Rhs) {
  if (!EnablePNDiffTypeVariableClosureUnification) {
    return;
  }

  PNINode *Leader = nullptr;
  auto unifyMappedValues = [&](const std::vector<ExtValuePtr> &Values) {
    for (const auto &Val : Values) {
      auto *Node = getPNINodeOrNull(Val);
      if (Node == nullptr) {
        continue;
      }
      if (Leader == nullptr) {
        Leader = Node;
      } else {
        Leader = Leader->unify(*Node);
      }
    }
  };

  unifyMappedValues(LeftValues);
  unifyMappedValues(RightValues);
  if (Leader != nullptr && PG.traceEnabled()) {
    std::ostringstream OS;
    OS << "[pndiff:closure-unify] lhs=" << binarysub::debug_string(Lhs)
       << " rhs=" << binarysub::debug_string(Rhs)
       << " leader=" << Leader->serialize();
    PG.trace(OS.str());
  }
}

SimpleType ConstraintsGenerator::convertSimpleTypeVal(Value *Val,
                                                      llvm::User *User,
                                                      long OpInd) {
  if (Val->getType()->isIntegerTy(1)) {
    return binarysub::make_primitive("bool", 1);
  } else if (Val->getType()->isFloatingPointTy()) {
    return binarysub::make_primitive(
        "float", getSize(getExtValuePtr(Val, User, OpInd)));
  }

  if (Constant *C = dyn_cast<Constant>(Val)) {
    // check for constantExpr
    if (auto CE = dyn_cast<ConstantExpr>(C)) {
      // ignore bitcast ConstantExpr
      if (CE->getOpcode() == Instruction::BitCast) {
        return convertSimpleType(getExtValuePtr(CE->getOperand(0), CE, 0));
      } else if (CE->getOpcode() == Instruction::IntToPtr ||
                 CE->getOpcode() == Instruction::PtrToInt) {
        // ConstantExpr casts can appear in globals or optimized stores, e.g. an
        // integer table cell initialized from the address of a string. There is
        // no instruction to visit and remap first, so keep the cast result as an
        // ordinary value of its own LLVM type instead of aborting or connecting
        // the source pointer into struct-layout constraints.
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      } else if (CE->getOpcode() == Instruction::GetElementPtr) {
        // getelementptr of table, i.e., function pointer array
        if (auto GV = dyn_cast<GlobalVariable>(CE->getOperand(0))) {
          if (isFunctionPointerTable(*GV)) {
            // if constant offset
            if (auto CI1 = dyn_cast<ConstantInt>(CE->getOperand(1))) {
              if (CI1->isZero()) {
                if (isa<ConstantInt>(CE->getOperand(2))) {
                  assert(false && "TODO");
                }
              }
            }
          }
        }
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      } else {
        // Constant address arithmetic such as
        // `i64 add (i64 ptrtoint (ptr @mem to i64), C)` appears in
        // Microsub2-lifted IR.  It cannot be connected to a pointee layout
        // here, but aborting the whole type-recovery run turns a local
        // unknown into a benchmark-wide failure.  Keep it as an ordinary
        // size-typed variable instead.
        llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                     << "WARN: ConstraintsGenerator::convertSimpleTypeVal "
                        "unhandled ConstantExpr, treating as variable: "
                     << *C << "\n";
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(C, User, OpInd)));
      }
    } else if (auto gv = dyn_cast<GlobalValue>(C)) { // global variable
      return binarysub::make_variable(lvl, getSize(gv));
      // if (gv == Ctx.StackPointer) {
      //   std::cerr
      //       << "Error: convertTypeVarVal: direct use of stack pointer?,
      //       ensure "
      //          "StackAllocationRecovery is run before, Or add external
      //          summary " "for this function.\n";
      //   return makeTv(Ctx.TRCtx, ValueNamer::getName());
      // } else if (auto Func = dyn_cast<Function>(C)) {
      //   return makeTv(Ctx.TRCtx, getFuncTvName(Func));
      // }
      // return makeTv(Ctx.TRCtx, gv->getName().str());
    } else if (isa<ConstantInt>(C) || isa<ConstantFP>(C)) {
      if (auto CI = dyn_cast<ConstantInt>(C)) {
        return binarysub::make_variable(
            lvl, getSize(getExtValuePtr(CI, User, OpInd)));
      }
      return binarysub::make_primitive(
          "float", getSize(getExtValuePtr(C, User, OpInd)));
    } else if (isa<ConstantPointerNull>(C)) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    } else if (C->getType()->isAggregateType() || C->getType()->isVectorTy()) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    } else if (isa<UndefValue>(C)) {
      return binarysub::make_variable(
          lvl, getSize(getExtValuePtr(C, User, OpInd)));
    }
    llvm::errs() << __FILE__ << ":" << __LINE__ << ": "
                 << "WARN: ConstraintsGenerator::convertSimpleTypeVal "
                    "unhandled type of constant, treating as variable: "
                 << *C << "\n";
    return binarysub::make_variable(
        lvl, getSize(getExtValuePtr(C, User, OpInd)));
  } else if (auto arg = dyn_cast<Argument>(Val)) { // for function argument
    if (std::getenv("NOTDEC_TRACE_VALUE_VARS") != nullptr) {
      llvm::errs() << "[value-var:arg] " << *arg << "\n";
    }
    auto Node = binarysub::make_variable(lvl, getSize(arg));
    registerNodeValue(Node, getExtValuePtr(arg, User, OpInd));
    return Node;
  }

  if (auto *I = dyn_cast<Instruction>(Val)) {
    if (std::getenv("NOTDEC_TRACE_VALUE_VARS") != nullptr) {
      llvm::errs() << "[value-var:inst] " << *I << "\n";
    }
    auto Node = binarysub::make_variable(lvl, getSize(I));
    registerNodeValue(Node, getExtValuePtr(I, User, OpInd));
    return Node;
  }
  llvm::errs()
      << __FILE__ << ":" << __LINE__ << ": "
      << "WARN: ConstraintsGenerator::convertSimpleTypeVal unhandled value: "
      << *Val << "\n";
  return binarysub::make_variable(lvl, getSize(Val));
}

} // namespace notdec::mlsub
