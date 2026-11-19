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
  std::string emitTRInputIR;
  std::string emitPostConstraintState;
  std::string loadPostConstraintState;
  std::string emitMergeList;
  std::string semanticConfigPath;
  bool useMergeList = false;
  bool lateMergeList = false;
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
