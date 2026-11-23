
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
