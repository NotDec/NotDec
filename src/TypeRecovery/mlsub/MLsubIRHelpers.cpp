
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

// IR 小工具：allocator wrapper 识别（MallocWrapperUseChecker）、指针形状/空指针
// 判定、返回可达性、trace 文本入口。
//
// 从 MLsubSupport.cpp 拆出来的尾部：只被合并策略、visitor 和 wrapper 识别使用，
// 对外符号（getGenericMallocWrapperAllocator / isOpaqueSegmentReadValue /
// isStackCanarySlotValue / emit*Trace）都已在头里声明。

bool isGenericAllocatorName(llvm::StringRef Name) {
  auto isAllocatorComponent = [](llvm::StringRef Component) {
    return Component == "malloc" || Component == "calloc" ||
           Component == "realloc" || Component == "reallocarray" ||
           Component == "recallocarray" || Component == "strdup" ||
           Component == "strndup";
  };
  llvm::StringRef Rest = Name;
  while (!Rest.empty()) {
    auto [Head, Tail] = Rest.split('_');
    if (!Head.empty() && isAllocatorComponent(Head)) {
      return true;
    }
    Rest = Tail;
  }
  return false;
}

bool isMallocWrapperAllocator(const llvm::Function *F) {
  if (F == nullptr || !F->hasName()) {
    return false;
  }
  // Generic allocator entry points whose pure forwarding wrappers can be
  // treated as polymorphic. The use checker below still rejects any function
  // that initializes or otherwise touches the returned memory, so adding the
  // realloc/strdup family only extends detection to the same wrapper shape
  // already accepted for malloc/calloc (tmux's xrealloc/xstrdup etc.).
  // The lifted IR names the import thunks with a leading underscore
  // (_malloc/_realloc), so normalise before the name table lookup; without this
  // coreutils' xmalloc (whose body calls _malloc) is not recognised, its
  // allocation flow breaks and the wrapper is not marked polymorphic.
  llvm::StringRef Name = F->getName();
  while (!Name.empty() && Name.front() == '_') {
    Name = Name.drop_front();
  }
  return isGenericAllocatorName(Name);
}

// Wrappers detected so far in this run.  A wrapper of a wrapper (e.g.
// coreutils' xpalloc -> xrealloc -> realloc) is only recognisable once the
// inner wrapper is known, so detection iterates to a fixpoint and consults
// this set in addition to the libc allocator names.
std::set<const llvm::Function *> &knownAllocatorWrappers() {
  static std::set<const llvm::Function *> Known;
  return Known;
}

bool isIgnorableMallocWrapperUser(const llvm::Instruction *I) {
  auto *CB = llvm::dyn_cast<llvm::CallBase>(I);
  if (CB == nullptr) {
    return false;
  }
  auto *Callee = CB->getCalledFunction();
  if (Callee == nullptr || !Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name.starts_with("llvm.dbg") || Name.starts_with("llvm.lifetime");
}

bool isKnownNoReturnCall(const llvm::CallBase &CB) {
  if (CB.hasFnAttr(llvm::Attribute::NoReturn)) {
    return true;
  }
  auto *Callee = CB.getCalledFunction();
  if (Callee == nullptr) {
    return false;
  }
  if (Callee->hasFnAttribute(llvm::Attribute::NoReturn)) {
    return true;
  }
  if (!Callee->hasName()) {
    return false;
  }
  auto Name = Callee->getName();
  return Name == "exit" || Name == "_Exit" || Name == "abort" ||
         Name == "__assert_fail";
}

// A pointer-sized integer is how the microsub2 lifter models a pointer *value*
// (memory addresses stay `ptr`); the NotDec frontends use real pointer types.
bool isPointerShapedType(const llvm::Type *Ty, const llvm::Module *M) {
  if (Ty == nullptr) {
    return false;
  }
  if (Ty->isPointerTy()) {
    return true;
  }
  auto *IT = llvm::dyn_cast<llvm::IntegerType>(Ty);
  return IT != nullptr && M != nullptr &&
         IT->getBitWidth() == M->getDataLayout().getPointerSizeInBits(0);
}

bool isPointerShapedValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  if (auto *F = llvm::dyn_cast<llvm::Function>(V)) {
    return isPointerShapedType(F->getReturnType(), F->getParent());
  }
  if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
    return isPointerShapedType(CB->getType(), CB->getModule());
  }
  return isPointerShapedType(V->getType(), nullptr);
}

bool isNullPointerValue(const llvm::Value *V, const llvm::Module *M) {
  auto *C = llvm::dyn_cast_or_null<llvm::Constant>(V);
  return C != nullptr && C->isNullValue() &&
         isPointerShapedType(C->getType(), M);
}

bool blockCanReachReturn(llvm::BasicBlock *Start) {
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
  llvm::SmallVector<llvm::BasicBlock *, 16> Worklist;
  Worklist.push_back(Start);

  while (!Worklist.empty()) {
    auto *BB = Worklist.pop_back_val();
    if (!Visited.insert(BB).second) {
      continue;
    }
    if (llvm::isa<llvm::ReturnInst>(BB->getTerminator())) {
      return true;
    }

    bool StopsHere = llvm::isa<llvm::UnreachableInst>(BB->getTerminator());
    for (auto &I : *BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB != nullptr && isKnownNoReturnCall(*CB)) {
        StopsHere = true;
        break;
      }
    }
    if (StopsHere) {
      continue;
    }

    for (auto *Succ : llvm::successors(BB)) {
      Worklist.push_back(Succ);
    }
  }
  return false;
}

// The checker only accepts local forwarding of the allocator result. Any real
// use of that pointer, such as GEP, store-through, or passing it to another
// function, means the function is a factory/initializer, not a generic wrapper.
struct MallocWrapperUseChecker {
  // A generic wrapper may allocate on more than one path (gnulib's xpalloc
  // reallocates in two branches); every such call must feed the same forwarded
  // value.
  llvm::SmallPtrSet<const llvm::CallBase *, 4> Allocs;
  const llvm::Function *AllocFn = nullptr;
  const bool Debug = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");

  bool Fail(const char *Why, const llvm::Value *V) {
    if (Debug) {
      llvm::errs() << "[malloc-wrapper-flow] " << Why << ": ";
      if (V != nullptr) {
        V->print(llvm::errs());
      }
      llvm::errs() << "\n";
    }
    return false;
  }
  llvm::SmallPtrSet<const llvm::Value *, 32> ValueSeen;
  llvm::SmallPtrSet<const llvm::Value *, 32> UseSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotValueSeen;
  llvm::SmallPtrSet<const llvm::AllocaInst *, 8> SlotUseSeen;

  llvm::AllocaInst *getLocalSlot(llvm::Value *Ptr) const {
    auto *Slot = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        Ptr->stripPointerCasts());
    if (Slot == nullptr || Slot->getFunction() != AllocFn) {
      return nullptr;
    }
    return Slot;
  }

  // Returns the argument index a function forwards unchanged (its body only
  // returns that argument, possibly through casts), or -1.  Blocks that do not
  // return (the abort/unreachable path of coreutils' nonnull) are ignored: the
  // lifted body keeps them and a strict "every terminator is a return" check
  // rejected real forwarding helpers such as xmalloc -> nonnull(malloc(...)).
  int identityForwarderArg(const llvm::Function &F) const {
    if (F.isDeclaration() || F.isIntrinsic() || F.arg_size() == 0) {
      return -1;
    }
    int Index = -1;
    for (const llvm::BasicBlock &BB : F) {
      auto *Ret = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
      if (Ret == nullptr || Ret->getReturnValue() == nullptr) {
        continue;
      }
      llvm::Value *V = Ret->getReturnValue();
      while (auto *C = llvm::dyn_cast<llvm::CastInst>(V)) {
        V = C->getOperand(0);
      }
      auto *Arg = llvm::dyn_cast<llvm::Argument>(V);
      if (Arg == nullptr || Arg->getParent() != &F) {
        return -1;
      }
      if (Index == -1) {
        Index = static_cast<int>(Arg->getArgNo());
      } else if (Index != static_cast<int>(Arg->getArgNo())) {
        return -1;
      }
    }
    return Index;
  }

  bool isMallocResultValue(llvm::Value *V) {
    if (V == nullptr) {
      return Fail("isMallocResultValue: null value", V);
    }
    if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V);
        CB != nullptr && Allocs.contains(CB)) {
      return true;
    }
    // A wrapper with a "nothing to allocate" path hands back the null pointer
    // there (xpalloc returns null when the caller asks for no growth).
    if (isNullPointerValue(V, AllocFn != nullptr ? AllocFn->getParent()
                                                 : nullptr)) {
      return true;
    }
    if (!ValueSeen.insert(V).second) {
      // Already visited: assume the flow is a wrapper flow (same convention as
      // the slot guards).  Returning false here made the answer depend on the
      // user-list order, which rejected the i64-pointer microsub2 wrappers.
      return true;
    }

    if (auto *I = llvm::dyn_cast<llvm::Instruction>(V)) {
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst>(I)) {
        return isMallocResultValue(I->getOperand(0));
      }
      if (auto *Freeze = llvm::dyn_cast<llvm::FreezeInst>(I)) {
        return isMallocResultValue(Freeze->getOperand(0));
      }
      if (auto *PN = llvm::dyn_cast<llvm::PHINode>(I)) {
        for (auto &Incoming : PN->incoming_values()) {
          if (!isMallocResultValue(Incoming.get())) {
            return false;
          }
        }
        return PN->getNumIncomingValues() > 0;
      }
      if (auto *Sel = llvm::dyn_cast<llvm::SelectInst>(I)) {
        return isMallocResultValue(Sel->getTrueValue()) &&
               isMallocResultValue(Sel->getFalseValue());
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        auto *Slot = getLocalSlot(Load->getPointerOperand());
        if (Slot == nullptr) {
          return Fail("load is not from a local slot", Load);
        }
        if (!slotStoresOnlyMallocResult(Slot)) {
          return Fail("slot stores more than the alloc result", Load);
        }
        return true;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(V)) {
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              isMallocResultValue(CB->getArgOperand(Forwarded))) {
            return true;
          }
        }
      }
    }
    return Fail("value is not the alloc result", V);
  }

  bool slotStoresOnlyMallocResult(llvm::AllocaInst *Slot) {
    if (!SlotValueSeen.insert(Slot).second) {
      return true;
    }

    bool SawStore = false;
    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction slot user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot) {
          return Fail("slot seen as a store side target", Store);
        }
        SawStore = true;
        if (!isMallocResultValue(Store->getValueOperand())) {
          return Fail("slot stores a non-alloc value", Store);
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) == Slot) {
          continue;
        }
        return Fail("slot used as a load address of another slot", Load);
      }
      return Fail("unhandled slot user", I);
    }
    if (!SawStore) {
      return Fail("slot never stores the alloc result", Slot);
    }
    return true;
  }

  bool isMallocNullCompare(llvm::ICmpInst &ICmp) {
    auto Pred = ICmp.getPredicate();
    if (Pred != llvm::CmpInst::ICMP_EQ && Pred != llvm::CmpInst::ICMP_NE) {
      return false;
    }

    auto *LHS = ICmp.getOperand(0);
    auto *RHS = ICmp.getOperand(1);
    auto *M = ICmp.getModule();
    return (isNullPointerValue(LHS, M) && isMallocResultValue(RHS)) ||
           (isNullPointerValue(RHS, M) && isMallocResultValue(LHS));
  }

  bool valueUsesOnlyWrapperFlow(llvm::Value *V) {
    if (!UseSeen.insert(V).second) {
      return true;
    }

    for (auto *User : V->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return Fail("non-instruction user", User);
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (llvm::isa<llvm::BitCastInst, llvm::AddrSpaceCastInst,
                    llvm::FreezeInst, llvm::PHINode, llvm::SelectInst>(I)) {
        if (!valueUsesOnlyWrapperFlow(I)) {
          return Fail("cast/phi/select chain", I);
        }
        continue;
      }
      if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(I)) {
        if (!isMallocResultValue(RI->getReturnValue())) {
          return Fail("return value is not the alloc result", RI);
        }
        continue;
      }
      if (auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(I)) {
        if (!isMallocNullCompare(*ICmp)) {
          return Fail("compare is not alloc-vs-null", ICmp);
        }
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (Store->getValueOperand() != V) {
          return Fail("value stored as a side operand", Store);
        }
        auto *Slot = getLocalSlot(Store->getPointerOperand());
        if (Slot == nullptr || !slotUsesOnlyWrapperFlow(Slot)) {
          return Fail("store target is not a wrapper-only slot", Store);
        }
        continue;
      }
      if (auto *CB = llvm::dyn_cast<llvm::CallBase>(I)) {
        // xmalloc returns nonnull(malloc(n)): the forwarding call consumes the
        // allocation result and hands it straight through, so the wrapper flow
        // continues at the call's result instead of stopping here.
        if (auto *Callee = CB->getCalledFunction()) {
          const int Forwarded = identityForwarderArg(*Callee);
          if (Forwarded >= 0 &&
              static_cast<unsigned>(Forwarded) < CB->arg_size() &&
              CB->getArgOperand(Forwarded) == V) {
            if (!valueUsesOnlyWrapperFlow(CB)) {
              return Fail("forwarder result chain", CB);
            }
            continue;
          }
        }
      }
      return Fail("unhandled user kind", I);
    }
    return true;
  }

  bool slotUsesOnlyWrapperFlow(llvm::AllocaInst *Slot) {
    if (!SlotUseSeen.insert(Slot).second) {
      return true;
    }

    for (auto *User : Slot->users()) {
      auto *I = llvm::dyn_cast<llvm::Instruction>(User);
      if (I == nullptr) {
        return false;
      }
      if (isIgnorableMallocWrapperUser(I)) {
        continue;
      }
      if (auto *Store = llvm::dyn_cast<llvm::StoreInst>(I)) {
        if (getLocalSlot(Store->getPointerOperand()) != Slot ||
            !isMallocResultValue(Store->getValueOperand())) {
          return false;
        }
        continue;
      }
      if (auto *Load = llvm::dyn_cast<llvm::LoadInst>(I)) {
        if (getLocalSlot(Load->getPointerOperand()) != Slot ||
            !valueUsesOnlyWrapperFlow(Load)) {
          return false;
        }
        continue;
      }
      return false;
    }
    return true;
  }

  bool nullErrorBranchesDoNotReturn(llvm::Function &F) {
    for (auto &BB : F) {
      auto *BI = llvm::dyn_cast<llvm::BranchInst>(BB.getTerminator());
      if (BI == nullptr || !BI->isConditional()) {
        continue;
      }
      auto *ICmp = llvm::dyn_cast<llvm::ICmpInst>(BI->getCondition());
      if (ICmp == nullptr || !isMallocNullCompare(*ICmp)) {
        continue;
      }

      auto Pred = ICmp->getPredicate();
      auto *NullSucc =
          BI->getSuccessor(Pred == llvm::CmpInst::ICMP_EQ ? 0 : 1);
      if (!blockCanReachReturn(NullSucc)) {
        continue;
      }
      // The microsub2 lifter does not know that the allocator's failure path is
      // noreturn: it returns the (null) pointer instead.  Accept the branch when
      // every reachable return still hands back the allocator result.
      llvm::SmallVector<llvm::BasicBlock *, 16> Worklist{NullSucc};
      llvm::SmallPtrSet<llvm::BasicBlock *, 16> Visited;
      bool NullBranchOk = true;
      while (!Worklist.empty() && NullBranchOk) {
        auto *BB = Worklist.pop_back_val();
        if (!Visited.insert(BB).second) {
          continue;
        }
        if (auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB->getTerminator())) {
          if (!isMallocResultValue(RI->getReturnValue())) {
            NullBranchOk = false;
          }
          continue;
        }
        for (auto *Succ : llvm::successors(BB)) {
          Worklist.push_back(Succ);
        }
      }
      if (!NullBranchOk) {
        return Fail("null error branch returns a non-alloc value", BI);
      }
    }
    return true;
  }
};

llvm::CallBase *getGenericMallocWrapperAllocator(llvm::Function &F) {
  static const bool DebugWrapper = binarysub::env_flag("NOTDEC_MALLOC_WRAPPER_DEBUG");
  auto Reject = [&](const char *Why) -> llvm::CallBase * {
    if (DebugWrapper && F.getName().starts_with("sub_")) {
      llvm::errs() << "[malloc-wrapper] reject " << F.getName() << ": " << Why
                   << "\n";
    }
    return nullptr;
  };
  if (F.isDeclaration() || F.isIntrinsic() || !isPointerShapedValue(&F) ||
      isMallocWrapperAllocator(&F)) {
    return Reject("decl/intrinsic/not-pointer-shaped/is-allocator");
  }

  llvm::SmallVector<llvm::CallBase *, 4> Allocs;
  for (auto &BB : F) {
    for (auto &I : BB) {
      auto *CB = llvm::dyn_cast<llvm::CallBase>(&I);
      if (CB == nullptr) {
        continue;
      }
      llvm::Function *Callee = CB->getCalledFunction();
      if (!isMallocWrapperAllocator(Callee) &&
          knownAllocatorWrappers().count(Callee) == 0) {
        continue;
      }
      if (!isPointerShapedValue(CB)) {
        return Reject("allocator result is not pointer-shaped");
      }
      Allocs.push_back(CB);
    }
  }
  if (Allocs.empty()) {
    return Reject("no allocator call");
  }
  // More than one call is allowed as long as they all call the same allocator:
  // the wrapper reallocates on several paths and forwards whichever result its
  // path produced.
  for (llvm::CallBase *CB : Allocs) {
    if (CB->getCalledFunction() != Allocs.front()->getCalledFunction()) {
      return Reject("allocator calls have different callees");
    }
  }

  llvm::DominatorTree DT(F);
  MallocWrapperUseChecker Checker;
  Checker.AllocFn = &F;
  for (llvm::CallBase *CB : Allocs) {
    Checker.Allocs.insert(CB);
  }
  bool SawReturn = false;
  for (auto &BB : F) {
    auto *RI = llvm::dyn_cast<llvm::ReturnInst>(BB.getTerminator());
    if (RI == nullptr) {
      continue;
    }
    SawReturn = true;
    // A single allocator call must dominate every return, as before.  With
    // several calls the returned value comes from whichever branch ran (xpalloc
    // returns either realloc result), so no single call dominates the join; the
    // value-flow check right below is what ties the return to an allocation.
    if (Allocs.size() == 1 && !DT.dominates(Allocs.front(), RI)) {
      return Reject("allocator does not dominate a return");
    }
    if (!Checker.isMallocResultValue(RI->getReturnValue())) {
      return Reject("return value is not the alloc result");
    }
  }
  if (!SawReturn) {
    return Reject("no return");
  }
  if (!Checker.nullErrorBranchesDoNotReturn(F)) {
    return Reject("null error branch reaches a return");
  }
  for (llvm::CallBase *CB : Allocs) {
    if (!Checker.valueUsesOnlyWrapperFlow(CB)) {
      return Reject("alloc value used outside wrapper flow");
    }
  }

  return Allocs.front();
}


bool isOpaqueSegmentReadValue(const llvm::Value *V) {
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *Val = V;
  while (true) {
    if (const auto *CE = llvm::dyn_cast<llvm::CastInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::FreezeInst>(Val)) {
      Val = CE->getOperand(0);
      continue;
    }
    if (const auto *CE = llvm::dyn_cast<llvm::ConstantExpr>(Val);
        CE != nullptr && CE->isCast()) {
      Val = CE->getOperand(0);
      continue;
    }
    break;
  }
  const auto *CB = llvm::dyn_cast<llvm::CallBase>(Val);
  if (CB == nullptr) {
    return false;
  }
  const llvm::Function *Callee = CB->getCalledFunction();
  if (Callee == nullptr) {
    Callee = llvm::dyn_cast<llvm::Function>(
        CB->getCalledOperand()->stripPointerCasts());
  }
  if (Callee == nullptr) {
    return false;
  }
  const auto Name = Callee->getName();
  // microsub2 models FS/GS reads as opaque helpers; GCC stack canaries use
  // readfsqword(0x28) on x86_64 (and the dword/qword siblings).
  return Name.contains("readfsqword") || Name.contains("readfsdword") ||
         Name.contains("readgsqword") || Name.contains("readgsdword");
}

bool isStackCanarySlotValue(const ExtValuePtr &Slot) {
  const llvm::Value *V = nullptr;
  if (const auto *SV = std::get_if<llvm::Value *>(&Slot)) {
    V = *SV;
  } else if (const auto *SO = std::get_if<StackObject>(&Slot)) {
    V = SO->Allocator;
  }
  if (V == nullptr) {
    return false;
  }
  const llvm::Value *SlotVal = V->stripPointerCasts();
  for (const llvm::User *U : SlotVal->users()) {
    const auto *SI = llvm::dyn_cast<llvm::StoreInst>(U);
    if (SI == nullptr || SI->getPointerOperand() != SlotVal) {
      continue;
    }
    if (isOpaqueSegmentReadValue(SI->getValueOperand())) {
      return true;
    }
  }
  return false;
}

void ConstraintsGenerator::emitMappingTrace(llvm::StringRef Event,
                                            ExtValuePtr Val,
                                            const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitRemapTrace(llvm::StringRef Event, ExtValuePtr Val,
                                          ExtValuePtr Target,
                                          const SimpleType &Ty) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] value="
     << formatExtValueMappingLabel(Val) << " target="
     << formatExtValueMappingLabel(Target) << " simple="
     << binarysub::debug_string(Ty);
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitMergeTrace(llvm::StringRef Event, SimpleType From,
                                          SimpleType To,
                                          llvm::ArrayRef<ExtValuePtr> MovedValues) {
  if (TraceStream == nullptr) {
    return;
  }
  std::ostringstream OS;
  OS << "[mapping:" << Event.str() << "] from="
     << binarysub::debug_string(From) << " to=" << binarysub::debug_string(To);
  if (MovedValues.empty()) {
    OS << " values=<none>";
  } else {
    OS << " values=";
    for (size_t I = 0; I < MovedValues.size(); ++I) {
      if (I != 0) {
        OS << ", ";
      }
      OS << formatExtValueMappingLabel(MovedValues[I]);
    }
  }
  binarysub::binarysub_trace(OS.str());
}

void ConstraintsGenerator::emitTypeRecoveryTrace(const std::string &Message) {
  if (TraceStream == nullptr) {
    return;
  }
  binarysub::binarysub_trace(Message);
}

} // namespace notdec::mlsub
