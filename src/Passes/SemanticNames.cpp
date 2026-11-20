#include "Passes/SemanticNames.h"

#include <iostream>

#include <llvm/IR/Module.h>
#include <llvm/Support/raw_ostream.h>

#include "TypeRecovery/mlsub/MLsubRecovery.h"
#include "notdec/TypeRecovery/NameBindings.h"

using namespace llvm;

namespace notdec::passes {

PreservedAnalyses
MaterializeHTypeResultPass::run(Module &M, ModuleAnalysisManager &MAM) {
  if (TR != nullptr) {
    (void)TR->getResult(M, MAM);
  }
  return PreservedAnalyses::all();
}

PreservedAnalyses ApplyValueNamesPass::run(Module &M,
                                           ModuleAnalysisManager &) {
  if (NamesPath.empty()) {
    return PreservedAnalyses::all();
  }
  naming::NameBindings Bindings;
  std::string Error;
  if (!naming::loadNameBindings(NamesPath, Bindings, Error)) {
    llvm::errs() << "Error: " << Error << "\n";
    return PreservedAnalyses::all();
  }
  if (Bindings.Values.empty()) {
    return PreservedAnalyses::all();
  }
  auto Report = naming::applyValueNames(Bindings, M);
  Report.printSummary(llvm::errs());
  if (!ReportPath.empty()) {
    if (!naming::mergeReportJSON(ReportPath, Report, Error)) {
      llvm::errs() << "Error: " << Error << "\n";
    }
  }
  // 改了 IR 名字：后面的 pass/后端不应该复用旧的名字相关分析结果。
  return PreservedAnalyses::none();
}

} // namespace notdec::passes
