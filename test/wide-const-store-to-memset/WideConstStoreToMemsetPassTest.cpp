#include "Passes/WideConstStoreToMemsetPass.h"

#include <cstdint>
#include <functional>
#include <memory>

#include <gtest/gtest.h>
#include <llvm/ADT/APInt.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/Type.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>

namespace {

using namespace llvm;

// Build `define void @f(ptr %p) { store <Val>, ptr %p, align 16; ret void }`
// on a 64-bit target and return the module (keeping Ctx alive in the
// caller). FOut/PtrOut receive the function and its pointer argument.
std::unique_ptr<Module> makeStoreModule(
    LLVMContext &Ctx, Function *&FOut, Argument *&PtrOut,
    const std::function<Constant *(LLVMContext &)> &MakeValue,
    bool IsVolatile = false) {
  auto Mod = std::make_unique<Module>("wide-const-store-to-memset-test", Ctx);
  Mod->setDataLayout("e-p:64:64");

  auto *FTy = FunctionType::get(Type::getVoidTy(Ctx),
                                {PointerType::get(Ctx, 0)}, false);
  auto *F = Function::Create(FTy, GlobalValue::ExternalLinkage, "f", *Mod);
  auto *Ptr = &*F->arg_begin();

  auto *Entry = BasicBlock::Create(Ctx, "entry", F);
  IRBuilder<> Builder(Entry);
  auto *SI = Builder.CreateStore(MakeValue(Ctx), Ptr, IsVolatile);
  SI->setAlignment(Align(16));
  Builder.CreateRetVoid();

  FOut = F;
  PtrOut = Ptr;
  return Mod;
}

void runPass(Function &F) {
  FunctionAnalysisManager FAM;
  notdec::WideConstStoreToMemsetPass().run(F, FAM);
}

CallInst *findMemsetCall(const Function &F) {
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      const auto *Call = dyn_cast<CallInst>(&I);
      if (Call == nullptr) {
        continue;
      }
      const Function *Callee = Call->getCalledFunction();
      if (Callee != nullptr && Callee->getName().starts_with("llvm.memset")) {
        return const_cast<CallInst *>(Call);
      }
    }
  }
  return nullptr;
}

bool hasStoreInst(const Function &F) {
  for (const BasicBlock &BB : F) {
    for (const Instruction &I : BB) {
      if (isa<StoreInst>(I)) {
        return true;
      }
    }
  }
  return false;
}

uint64_t constantIntArg(const CallInst &Call, unsigned Index) {
  const auto *Arg = dyn_cast<ConstantInt>(Call.getArgOperand(Index));
  EXPECT_NE(Arg, nullptr) << "memset argument " << Index << " is not constant";
  return Arg != nullptr ? Arg->getZExtValue() : 0;
}

} // namespace

TEST(WideConstStoreToMemset, I128ZeroBecomesMemset) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(
      Ctx, F, Ptr, [](LLVMContext &C) -> Constant * {
        return ConstantInt::get(Type::getInt128Ty(C), APInt::getZero(128));
      });
  ASSERT_NE(F, nullptr);

  runPass(*F);

  EXPECT_FALSE(hasStoreInst(*F));
  auto *Memset = findMemsetCall(*F);
  ASSERT_NE(Memset, nullptr);
  EXPECT_EQ(Memset->getArgOperand(0), Ptr);
  EXPECT_EQ(constantIntArg(*Memset, 1), 0u);  // i8 fill byte
  EXPECT_EQ(constantIntArg(*Memset, 2), 16u); // i64 length
  EXPECT_EQ(constantIntArg(*Memset, 3), 0u);  // i1 isVolatile = false
  EXPECT_FALSE(verifyFunction(*F));
}

TEST(WideConstStoreToMemset, I128MinusOneBecomesMemset) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(
      Ctx, F, Ptr, [](LLVMContext &C) -> Constant * {
        return ConstantInt::get(Type::getInt128Ty(C),
                                APInt::getAllOnes(128));
      });
  ASSERT_NE(F, nullptr);

  runPass(*F);

  EXPECT_FALSE(hasStoreInst(*F));
  auto *Memset = findMemsetCall(*F);
  ASSERT_NE(Memset, nullptr);
  // i8 -1 as an unsigned byte is 0xff.
  EXPECT_EQ(constantIntArg(*Memset, 1), 0xffu);
  EXPECT_EQ(constantIntArg(*Memset, 2), 16u);
  EXPECT_EQ(constantIntArg(*Memset, 3), 0u);
  EXPECT_FALSE(verifyFunction(*F));
}

TEST(WideConstStoreToMemset, I128NonRepeatedByteStaysStore) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(Ctx, F, Ptr,
                             [](LLVMContext &C) -> Constant * {
                               return ConstantInt::get(Type::getInt128Ty(C),
                                                       APInt(128, 0x1234));
                             });
  ASSERT_NE(F, nullptr);

  runPass(*F);

  EXPECT_TRUE(hasStoreInst(*F));
  EXPECT_EQ(findMemsetCall(*F), nullptr);
  EXPECT_FALSE(verifyFunction(*F));
}

TEST(WideConstStoreToMemset, I64ZeroStaysStore) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(Ctx, F, Ptr,
                             [](LLVMContext &C) -> Constant * {
                               return ConstantInt::get(Type::getInt64Ty(C),
                                                       APInt::getZero(64));
                             });
  ASSERT_NE(F, nullptr);

  runPass(*F);

  // 8 bytes: not wider than a 64-bit pointer and below the 16-byte floor.
  EXPECT_TRUE(hasStoreInst(*F));
  EXPECT_EQ(findMemsetCall(*F), nullptr);
  EXPECT_FALSE(verifyFunction(*F));
}

TEST(WideConstStoreToMemset, VolatileI128ZeroStaysStore) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(
      Ctx, F, Ptr,
      [](LLVMContext &C) -> Constant * {
        return ConstantInt::get(Type::getInt128Ty(C), APInt::getZero(128));
      },
      /*IsVolatile=*/true);
  ASSERT_NE(F, nullptr);

  runPass(*F);

  EXPECT_TRUE(hasStoreInst(*F));
  EXPECT_EQ(findMemsetCall(*F), nullptr);
  EXPECT_FALSE(verifyFunction(*F));
}

TEST(WideConstStoreToMemset, VectorZeroinitializerBecomesMemset) {
  LLVMContext Ctx;
  Function *F = nullptr;
  Argument *Ptr = nullptr;
  auto Mod = makeStoreModule(
      Ctx, F, Ptr, [](LLVMContext &C) -> Constant * {
        return ConstantAggregateZero::get(
            VectorType::get(Type::getInt64Ty(C), ElementCount::getFixed(2)));
      });
  ASSERT_NE(F, nullptr);

  runPass(*F);

  EXPECT_FALSE(hasStoreInst(*F));
  auto *Memset = findMemsetCall(*F);
  ASSERT_NE(Memset, nullptr);
  EXPECT_EQ(constantIntArg(*Memset, 1), 0u);
  EXPECT_EQ(constantIntArg(*Memset, 2), 16u);
  EXPECT_EQ(constantIntArg(*Memset, 3), 0u);
  EXPECT_FALSE(verifyFunction(*F));
}
