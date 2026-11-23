#ifndef _NOTDEC_CONTEXT_H_
#define _NOTDEC_CONTEXT_H_

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>

#include <memory>
#include <string>
#include <vector>

namespace notdec {

// sync with cmdline default value.
struct Options {
  int trLevel = 3;
  int log_level = 5; // default log level = level_notice
  std::string workDir;
  bool fastWorkDir = false;
  std::string mergeEvalDir;
  // 外部真值表：给无 debug 的 IR 评分时替代本 module 的 DI 元数据。
  std::string mergeEvalOracle;
  std::string emitTRInputIR;
  std::string emitPostConstraintState;
  std::string loadPostConstraintState;
  std::string emitMergeList;
  std::string semanticConfigPath;
  // Semantic inputs are resolved in the driver and injected into the type
  // recovery context.  Keeping them in Options (instead of reading getenv()
  // inside MLsubRecovery) lets the root JSON document override the old
  // environment-variable workflow at one place.
  std::string summaryOverride;
  std::string signatureOverride;
  std::string extraConstraints;
  std::string polyFuncs;
  bool polyFuncsEnabled = false;
  std::string pndiffPolicy;
  // 交互式命名：输入 names.json、导出的类型目录、应用结果报告。前两个属于
  // 语义输入/产物，可以由根语义配置的 "names" 键指定。
  std::string namesPath;
  std::string emitTypeCatalog;
  std::string namesReportPath;
  bool useMergeList = false;
  std::string mergeListPath;
  bool frozenTRInputIR = false;
  bool mergeStructPtrLoadStore = true;
  std::vector<std::string> primitiveSemanticLatticeFiles;
};

struct DecompilerContext {
  Options opt;
  llvm::LLVMContext context;
  std::unique_ptr<llvm::Module> mod;
  DecompilerContext(std::string name, Options opt)
      : opt(opt), context(), mod(new llvm::Module(name, context)) {}

  llvm::Module &getModule() { return *mod; }
  bool hasModule() { return mod != nullptr; }
  void setModule(std::unique_ptr<llvm::Module> m) { mod = std::move(m); }
};

} // namespace notdec

#endif
