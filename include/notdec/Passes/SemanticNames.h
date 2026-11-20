#ifndef _NOTDEC_PASSES_SEMANTIC_NAMES_H_
#define _NOTDEC_PASSES_SEMANTIC_NAMES_H_

// 输出阶段的值/变量/函数命名。
//
// 为什么是独立 pass 而不是放在类型恢复里：值名要改 IR 里的 llvm::Value 名字，
// 而 `toStableString` 用 IR 名字做稳定 selector——在类型恢复阶段改名会让
// merge list、ValueTypes.txt 等既有产物对不上。这个 pass 排在类型恢复的所有
// 产物之后、llvm2c 之前：产物保持稳定 label，C 产物用用户名字，PHI demote
// 生成的 alloca 也会继承改后的名字。

#include <string>

#include <llvm/IR/PassManager.h>

namespace notdec::mlsub {
class MLsubRecovery;
}

namespace notdec::passes {

// 提前物化 HTypeResult（等价于第一次 getResult），让类型/字段名在改 IR 名字
// 之前落地：值名会改 `toStableString` 的文本，类型 anchor 必须在改名之前解析。
struct MaterializeHTypeResultPass
    : llvm::PassInfoMixin<MaterializeHTypeResultPass> {
  mlsub::MLsubRecovery *TR = nullptr;

  MaterializeHTypeResultPass(mlsub::MLsubRecovery *TR) : TR(TR) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

struct ApplyValueNamesPass : llvm::PassInfoMixin<ApplyValueNamesPass> {
  std::string NamesPath;
  std::string ReportPath;

  ApplyValueNamesPass(std::string NamesPath, std::string ReportPath)
      : NamesPath(std::move(NamesPath)), ReportPath(std::move(ReportPath)) {}

  llvm::PreservedAnalyses run(llvm::Module &M, llvm::ModuleAnalysisManager &);

  static bool isRequired() { return true; }
};

} // namespace notdec::passes

#endif
