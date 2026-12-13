#ifndef NOTDEC_TYPERECOVERY_NAME_BINDINGS_H
#define NOTDEC_TYPERECOVERY_NAME_BINDINGS_H

// 交互式命名（Interactive.md TODO #2）的语义输入与落地。
//
// 设计原因：
// 1. 名字必须绑定到**稳定身份**上，而不是某次运行的 decl 编号。类型恢复里的
//    decl 名是 `struct_N` 这类生成器计数，换个合并列表就会变；所以命名文件用
//    `ValueSelector` 的 stable 文本做 anchor（和 merge list 同一套），运行时
//    再解析成具体 decl。这样同一份 names.json 可以在不同合并方案之间复用，
//    解析不到时也能按类别报告"anchor 不存在/类型不是记录/字段 offset 不存在"。
// 2. 名字是分析结果的一部分：decl/field 名在 HType 物化阶段应用，所以
//    `--dump-htypes`、C 后端和 Solidity 后端看到的是同一份名字。值名不走这里
//    （改名会破坏稳定 selector），由输出 pass 单独处理。
// 3. 冲突不中断：非法标识符、C 关键字、重名、offset 不存在都记诊断并跳过，
//    产物仍然生成。报告写到 names-applied.json，交互流程可以回读。

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/raw_ostream.h>

namespace llvm {
class Module;
}

namespace notdec {
namespace ast {
class TypedDecl;
}
} // namespace notdec

namespace notdec::llvm2c {
struct HTypeResult;
}

namespace notdec::naming {

// 一条命名相关的诊断。Level 用 "warning"/"error" 文本，直接进 JSON。
struct Diagnostic {
  std::string Level;
  // 触发这条诊断的 anchor（模块级问题时为空）。
  std::string Anchor;
  std::string Message;
};

// 一次命名应用的结果。既给 stderr 摘要，也写 names-applied.json。
struct ApplyReport {
  std::vector<Diagnostic> Diagnostics;
  // 实际生效的改名，用于核对"我写的东西到底落到哪里了"。
  struct AppliedBinding {
    std::string Kind; // "struct" / "union" / "field" / "value"
    std::string From;
    std::string To;
  };
  std::vector<AppliedBinding> Applied;

  void add(llvm::StringRef Level, llvm::StringRef Anchor,
           llvm::StringRef Message);
  void applied(llvm::StringRef Kind, llvm::StringRef From, llvm::StringRef To);
  bool hasErrors() const;
  void printSummary(llvm::raw_ostream &OS) const;
  bool writeJSON(llvm::StringRef Path, std::string &Error) const;
};

// names.json 的字段绑定：按字段起始字节 offset 定位，也支持点分嵌套路径。
//
// 路径语法（由 `.` 分隔的段，每段形如 `<offset>` 或 `<offset>[<branchIdx>]`）：
//   "16"        顶层偏移 16 的字段（与旧的单层写法完全兼容）；
//   "64.4"      顶层偏移 64 的字段解开 Record/Union 后，子偏移 4 的字段；
//   "64[0].4"   偏移 64 的 UnionDecl 取第 0 个成员（0-based），再在其
//               RecordDecl 中定位子偏移 4；
//   "64.4"      若偏移 64 是 UnionDecl 且恰好只有一个分支的子 RecordDecl
//               在偏移 4 处有非 padding 字段，则自动匹配该分支；多分支
//               命中时报 error，提示用 "64[<idx>].4" 显式消歧。
struct FieldNameBinding {
  struct PathSegment {
    int64_t Offset = 0;
    // 可选。仅当该段字段类型解开后是 UnionDecl 时有意义：0-based 的
    // union 成员索引（在 members 中的位置）。
    std::optional<int64_t> BranchIdx;
  };
  // 第一段的 offset，保留给只写单层路径的旧调用方。
  int64_t Offset = 0;
  std::string Name;
  // 原始 key 文本（如 "64[0].4"）；旧的程序内构造（只填 Offset/Name）时为空。
  std::string PathText;
  // 解析后的路径段；为空时 apply 阶段按单段 {Offset} 处理。
  std::vector<PathSegment> Path;
};

// 解析字段路径文本。每个 offset / branchIdx 必须是非负十进制整数，
// 空段、缺失 ']'、非法字符或溢出都失败并给出原因。
bool parseFieldPath(llvm::StringRef Text,
                    std::vector<FieldNameBinding::PathSegment> &Out,
                    std::string &Error);

// 绑定实际生效路径的文本：优先 PathText，其次按 Path 段渲染，
// 都没有时退回单层 Offset。
std::string fieldBindingPathText(const FieldNameBinding &Binding);

// 类型命名：anchor 解析出的值，沿指针/typedef/集合/递归引用走到最外层
// Record/Union decl，然后命名它。
struct TypeNameBinding {
  std::string Anchor;
  // 可选。anchor 文本在模块里不唯一时用它区分 selector 种类。
  std::optional<std::string> Kind;
  // 可选。同上，区分 selector 的类型字段（例如 "ptr"）。
  std::optional<std::string> Type;
  std::string Name;
  std::vector<FieldNameBinding> Fields;
};

// 值/变量命名（由输出 pass 应用到 IR，不在类型恢复阶段生效）。
struct ValueNameBinding {
  std::string Anchor;
  std::optional<std::string> Kind;
  std::optional<std::string> Type;
  std::string Name;
};

struct NameBindings {
  std::vector<TypeNameBinding> Types;
  std::vector<ValueNameBinding> Values;
  bool empty() const { return Types.empty() && Values.empty(); }
};

// 解析 names.json。未知顶层 key、版本不支持、字段类型不对都是错误。
bool loadNameBindings(llvm::StringRef Path, NameBindings &Out,
                      std::string &Error);

// 把类型/字段名应用到 HTypeResult 的 decl 上。
ApplyReport applyTypeNames(const NameBindings &Bindings, llvm::Module &M,
                           notdec::llvm2c::HTypeResult &Result);

// 把值/变量/函数名应用到 IR 名字上。
//
// 设计原因：值名不走 HTypeResult，因为 `toStableString` 依赖 IR 名字——在类型
// 恢复阶段改名会让 merge list 的 selector、ValueTypes.txt 等既有产物失效。
// 所以放在输出阶段、所有分析产物写完之后、demote SSA 之前：PHI 改名后
// demote 生成的 alloca 会自然继承用户名字。
ApplyReport applyValueNames(const NameBindings &Bindings, llvm::Module &M);

// 把新报告合并进已有的 names-applied.json（类型名和值名分两处产生，但只暴露
// 一个报告文件）。文件不存在时等同于新建。
bool mergeReportJSON(llvm::StringRef Path, const ApplyReport &Report,
                     std::string &Error);

// 导出类型目录：每个 decl 的 kind/大小/字段/可见 anchor。用户照着 anchor 写
// names.json，不需要手算 decl 编号或 offset。
bool writeTypeCatalog(llvm::StringRef Path, llvm::Module &M,
                      const notdec::llvm2c::HTypeResult &Result,
                      std::string &Error);

} // namespace notdec::naming

#endif // NOTDEC_TYPERECOVERY_NAME_BINDINGS_H
