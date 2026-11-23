#ifndef _NOTDEC_MLSUB_VISITOR_IMPL_H_
#define _NOTDEC_MLSUB_VISITOR_IMPL_H_

// ConstraintsGenerator::MLsubVisitor 的完整定义。放在类外定义（out-of-line
// nested class），这样 ConstraintsGenerator.h 只需要前向声明，visitor 的实现
// TU 单独包含这个头。

#include "notdec/TypeRecovery/mlsub/ConstraintsGenerator.h"

namespace notdec::mlsub {

class ConstraintsGenerator::MLsubVisitor
    : public llvm::InstVisitor<MLsubVisitor> {
  ConstraintsGenerator &cg;
  // defer phi node constraints
  std::vector<llvm::PHINode *> phiNodes;

public:
  MLsubVisitor(ConstraintsGenerator &cg) : cg(cg) {}

  // Bring the base class's visit(Function&)/visit(BasicBlock&) overloads back
  // into scope; the derived visit(Instruction&) below would otherwise hide
  // them.
  using llvm::InstVisitor<MLsubVisitor>::visit;

  // Every instruction goes through this entry point (InstVisitor CRTP), so it
  // marks the window in which constraints are IR-derived.
  void visit(llvm::Instruction &I) {
    const bool Saved = cg.InsideIRVisit;
    llvm::Instruction *SavedInst = cg.CurrentVisitedInstruction;
    cg.InsideIRVisit = true;
    cg.CurrentVisitedInstruction = &I;
    llvm::InstVisitor<MLsubVisitor>::visit(I);
    cg.CurrentVisitedInstruction = SavedInst;
    cg.InsideIRVisit = Saved;
  }

  static bool isHeapAllocationCall(llvm::CallBase &I);
  static bool shouldIgnoreRuntimeCall(llvm::CallBase &I);
  bool handleEVMMarkerCall(llvm::CallBase &I);
  void addEVMRuntimeSemanticConstraints(llvm::CallBase &I);
  bool handleIntrinsicCall(llvm::CallBase &I);
  // overloaded visit functions
  void visitExtractValueInst(llvm::ExtractValueInst &I);
  void visitInsertValueInst(llvm::InsertValueInst &I);
  void visitCastInst(llvm::CastInst &I);
  void visitCallBase(llvm::CallBase &I);
  void visitReturnInst(llvm::ReturnInst &I);
  void visitPHINode(llvm::PHINode &I);
  void visitLoadInst(llvm::LoadInst &I);
  void visitStoreInst(llvm::StoreInst &I);
  void visitAllocaInst(llvm::AllocaInst &I);
  void visitGetElementPtrInst(llvm::GetElementPtrInst &I);
  void visitICmpInst(llvm::ICmpInst &I);
  void visitSelectInst(llvm::SelectInst &I);

  void visitAdd(llvm::BinaryOperator &I);
  void visitSub(llvm::BinaryOperator &I);

  // handle sth like
  // 1. Alignment/ Use lowest bits in pointer: And %x, 0xfffffff0.
  // 2. set lowest bits in the pointer: Or %x, 0x7
  void visitAnd(llvm::BinaryOperator &I);
  void visitOr(llvm::BinaryOperator &I);

  // ignore control flow related instructions
  void visitUnreachableInst(llvm::UnreachableInst &I) {}
  void visitBranchInst(llvm::BranchInst &I) {}
  void visitSwitchInst(llvm::SwitchInst &I) {}

  void handlePHINodes();
  // use opTypes to handle other insts.
  void visitInstruction(llvm::Instruction &I);
};

} // namespace notdec::mlsub

#endif
