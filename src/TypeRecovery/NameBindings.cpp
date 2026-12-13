#include "notdec/TypeRecovery/NameBindings.h"

#include <algorithm>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Module.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/MemoryBuffer.h>

#include "binarysub/HType.h"
#include "notdec-backends/Core/HTypeResult.h"
#include "notdec-backends/Core/ExtValuePtr.h"
#include "notdec/TypeRecovery/mlsub/ValueSelector.h"

using namespace notdec;

namespace notdec::naming {
namespace {

// C11 关键字 + 常见 C23 关键字 + 不能被当作类型/变量名的基础 typedef 名。
// 后端 ValueNamer 对关键字会退回 v_N，但 decl 名没有这层保护，非法标识符会
// 直接破坏产物，所以在应用阶段就拦住。
const std::set<std::string> &cKeywords() {
  static const std::set<std::string> Keywords = {
      "auto",     "break",    "case",     "char",   "const",    "continue",
      "default",  "do",       "double",   "else",   "enum",     "extern",
      "float",    "for",      "goto",     "if",     "inline",   "int",
      "long",     "register", "restrict", "return", "short",    "signed",
      "sizeof",   "static",   "struct",   "switch", "typedef",  "union",
      "unsigned", "void",     "volatile", "while",  "_Alignas", "_Alignof",
      "_Atomic",  "_Bool",    "_Complex", "_Generic", "_Imaginary",
      "_Noreturn", "_Static_assert", "_Thread_local", "alignas", "alignof",
      "bool",     "constexpr", "false",   "nullptr", "static_assert",
      "thread_local", "true", "typeof",  "typeof_unqual", "_BitInt",
  };
  return Keywords;
}

llvm::StringRef selectorKindText(mlsub::ValueSelectorKind Kind) {
  using mlsub::ValueSelectorKind;
  switch (Kind) {
  case ValueSelectorKind::LLVMValue:
    return "llvm_value";
  case ValueSelectorKind::ReturnValue:
    return "return_value";
  case ValueSelectorKind::UConstant:
    return "uconstant";
  case ValueSelectorKind::ConstantAddr:
    return "constant_addr";
  case ValueSelectorKind::StackObject:
    return "stack_object";
  case ValueSelectorKind::HeapObject:
    return "heap_object";
  }
  return "llvm_value";
}

bool isValidCIdentifier(llvm::StringRef Name, std::string &Why) {
  if (Name.empty()) {
    Why = "name is empty";
    return false;
  }
  const unsigned char First = static_cast<unsigned char>(Name.front());
  if (!(std::isalpha(First) || First == '_')) {
    Why = "name must start with a letter or underscore";
    return false;
  }
  for (char Ch : Name) {
    const unsigned char U = static_cast<unsigned char>(Ch);
    if (!(std::isalnum(U) || U == '_')) {
      Why = "name contains characters that are not valid in a C identifier";
      return false;
    }
  }
  if (cKeywords().count(Name.str()) != 0) {
    Why = "name is a C keyword";
    return false;
  }
  return true;
}

// anchor 索引：stable 文本 -> 候选 ExtValuePtr。
//
// 只索引"模块里已经存在的值"，即 LLVMValue（指令/参数/全局/函数）与
// ReturnValue。UConstant/StackObject/HeapObject 是按需构造的分析中间值，
// 没有稳定枚举，第一版不支持用它们做 anchor（诊断里会报未找到）。
std::map<std::string, std::vector<ExtValuePtr>>
buildAnchorIndex(const llvm::Module &M) {
  std::map<std::string, std::vector<ExtValuePtr>> Index;
  auto Add = [&Index](const ExtValuePtr &Value) {
    std::string Stable = toStableString(Value);
    Index[Stable].push_back(Value);
  };
  for (const llvm::GlobalVariable &GV : M.globals()) {
    Add(ExtValuePtr(const_cast<llvm::GlobalVariable *>(&GV)));
  }
  for (const llvm::Function &F : M) {
    Add(ExtValuePtr(const_cast<llvm::Function *>(&F)));
    if (!F.getReturnType()->isVoidTy()) {
      Add(ExtValuePtr(ReturnValue{.Func = const_cast<llvm::Function *>(&F)}));
    }
    for (const llvm::Argument &Arg : F.args()) {
      Add(ExtValuePtr(const_cast<llvm::Argument *>(&Arg)));
    }
    for (const llvm::BasicBlock &BB : F) {
      Add(ExtValuePtr(const_cast<llvm::BasicBlock *>(&BB)));
      for (const llvm::Instruction &I : BB) {
        Add(ExtValuePtr(const_cast<llvm::Instruction *>(&I)));
      }
    }
  }
  return Index;
}

// anchor 解析：文本 -> 唯一 ExtValuePtr。kind/type 用于消歧。
bool resolveAnchor(const llvm::Module &M,
                   const std::map<std::string, std::vector<ExtValuePtr>> &Index,
                   llvm::StringRef Anchor,
                   const std::optional<std::string> &WantKind,
                   const std::optional<std::string> &WantType,
                   ExtValuePtr &Out, std::string &Message) {
  auto It = Index.find(Anchor.str());
  if (It == Index.end()) {
    Message = "anchor does not exist in the current module (function may not "
              "be part of this run)";
    return false;
  }
  std::vector<ExtValuePtr> Candidates;
  for (const ExtValuePtr &Value : It->second) {
    mlsub::ValueSelector Selector;
    std::string SelError;
    if (!mlsub::tryMakeValueSelector(Value, Selector, SelError)) {
      continue;
    }
    if (WantKind && selectorKindText(Selector.kind) != *WantKind) {
      continue;
    }
    if (WantType && Selector.type != *WantType) {
      continue;
    }
    Candidates.push_back(Value);
  }
  if (Candidates.empty()) {
    Message = "anchor matched a stable text but no selector with the requested "
              "kind/type";
    return false;
  }
  if (Candidates.size() > 1) {
    Message = "anchor is ambiguous (" +
              std::to_string(Candidates.size()) +
              " values share this stable text); specify 'kind'/'type' to "
              "disambiguate";
    return false;
  }
  Out = Candidates.front();
  return true;
}

// 沿指针/typedef/集合/递归引用走到最外层 Record/Union decl。
ast::TypedDecl *outermostDecl(ast::HType *Type) {
  std::set<const ast::HType *> Seen;
  ast::HType *Cur = Type;
  for (unsigned Step = 0; Cur != nullptr && Step < 64; ++Step) {
    if (!Seen.insert(Cur).second) {
      return nullptr;
    }
    if (Cur->isRecordType()) {
      return Cur->getAsRecordDecl();
    }
    if (Cur->isUnionType()) {
      return Cur->getAsUnionDecl();
    }
    if (Cur->isPointerType()) {
      Cur = Cur->getPointeeType();
      continue;
    }
    if (Cur->isDualPointerType()) {
      auto *DPT = llvm::cast<ast::DualPointerType>(Cur);
      auto *Load = DPT->getLoadType();
      Cur = Load != nullptr ? Load : DPT->getStoreType();
      continue;
    }
    if (Cur->isTypedefType()) {
      Cur = Cur->getAsTypedefDecl()->getType();
      continue;
    }
    if (Cur->isArrayType()) {
      Cur = Cur->getArrayElementType();
      continue;
    }
    if (Cur->isSetUnionType() || Cur->isSetInterType()) {
      // 集合类型取第一个具体项（跳过类型变量）。这是和后端 lowerSetLikeType
      // 一致的取舍：集合只是恢复结果的不确定表达。
      ast::HType *Next = nullptr;
      const std::vector<ast::HType *> &Terms =
          Cur->isSetUnionType()
              ? llvm::cast<ast::SetUnionType>(Cur)->getTypes()
              : llvm::cast<ast::SetInterType>(Cur)->getTypes();
      for (ast::HType *Term : Terms) {
        if (Term == nullptr || llvm::isa<ast::TypeVariableType>(Term)) {
          continue;
        }
        Next = Term;
        break;
      }
      Cur = Next;
      continue;
    }
    if (auto *RB = llvm::dyn_cast<ast::RecursiveBindingType>(Cur)) {
      return RB->getBinder()->getAnchorDecl();
    }
    if (auto *RR = llvm::dyn_cast<ast::RecursiveRefType>(Cur)) {
      return RR->getBinder()->getAnchorDecl();
    }
    return nullptr;
  }
  return nullptr;
}

std::vector<ast::FieldDecl *> declFields(ast::TypedDecl *Decl) {
  std::vector<ast::FieldDecl *> Fields;
  if (auto *RD = Decl->getAs<ast::RecordDecl>()) {
    for (auto &Field : RD->getFields()) {
      Fields.push_back(&Field);
    }
  } else if (auto *UD = Decl->getAs<ast::UnionDecl>()) {
    for (auto &Field : UD->getMembers()) {
      Fields.push_back(&Field);
    }
  }
  return Fields;
}

std::string declKindName(ast::TypedDecl *Decl) {
  switch (Decl->getKind()) {
  case ast::TypedDecl::DK_Record:
    return "struct";
  case ast::TypedDecl::DK_Union:
    return "union";
  case ast::TypedDecl::DK_Typedef:
    return "typedef";
  }
  return "unknown";
}

// 结构签名：忽略 decl 身份，只看"形状"。用于在目录里标出布局完全相同的
// 多个 decl（fortune 的 128 字节 FILEDESC 就有多份），命名时提示用户它们不会
// 一起改名。
std::string layoutSignature(ast::TypedDecl *Decl);

std::string typeSignature(ast::HType *Type, std::set<const ast::HType *> &Seen) {
  if (Type == nullptr) {
    return "null";
  }
  if (!Seen.insert(Type).second) {
    return "rec";
  }
  std::string Sig;
  if (auto *IT = llvm::dyn_cast<ast::IntegerType>(Type)) {
    Sig = std::string("i") + std::to_string(IT->getBitSize()) +
          (IT->isSigned() ? "s" : "u");
  } else if (Type->isPointerType()) {
    Sig = "p(" + typeSignature(Type->getPointeeType(), Seen) + ")";
  } else if (Type->isDualPointerType()) {
    auto *DPT = llvm::cast<ast::DualPointerType>(Type);
    Sig = "dp(" + typeSignature(DPT->getLoadType(), Seen) + "," +
          typeSignature(DPT->getStoreType(), Seen) + ")";
  } else if (Type->isRecordType()) {
    Sig = "s(" + layoutSignature(Type->getAsRecordDecl()) + ")";
  } else if (Type->isUnionType()) {
    Sig = "u(" + layoutSignature(Type->getAsUnionDecl()) + ")";
  } else if (Type->isArrayType()) {
    Sig = "a(" + typeSignature(Type->getArrayElementType(), Seen) + ")";
  } else if (Type->isTypedefType()) {
    Sig = "td(" + typeSignature(Type->getAsTypedefDecl()->getType(), Seen) +
          ")";
  } else {
    // top/bottom/浮点/函数/类型变量：用打印文本即可，形状差异足够区分。
    Sig = Type->getAsString();
  }
  return Sig;
}

std::string layoutSignature(ast::TypedDecl *Decl) {
  std::string Sig = declKindName(Decl) + "{";
  for (ast::FieldDecl *Field : declFields(Decl)) {
    std::set<const ast::HType *> Seen;
    Sig += std::to_string(static_cast<long long>(Field->R.Start)) + ":" +
           std::to_string(static_cast<long long>(Field->R.Size)) + ":" +
           typeSignature(Field->Type, Seen) + ",";
  }
  Sig += "}";
  return Sig;
}

std::string describeOffsets(const std::vector<ast::FieldDecl *> &Fields) {
  std::string Text;
  for (const ast::FieldDecl *Field : Fields) {
    if (!Text.empty()) {
      Text += ", ";
    }
    Text += std::to_string(static_cast<long long>(Field->R.Start));
  }
  return Text;
}

std::string renderPathSegment(const FieldNameBinding::PathSegment &Seg) {
  std::string Text = std::to_string(Seg.Offset);
  if (Seg.BranchIdx) {
    Text += "[" + std::to_string(*Seg.BranchIdx) + "]";
  }
  return Text;
}

// 把 Path 渲染成文本；BranchSeg/BranchOverride 用来生成"显式分支"提示，
// 例如把 "64.4" 的第 0 段改成 branch 1 后得到 "64[1].4"。
std::string renderPath(
    const std::vector<FieldNameBinding::PathSegment> &Path,
    std::optional<size_t> BranchSeg = std::nullopt,
    int64_t BranchOverride = 0) {
  std::string Text;
  for (size_t I = 0; I < Path.size(); ++I) {
    if (I != 0) {
      Text += ".";
    }
    auto Seg = Path[I];
    if (BranchSeg && *BranchSeg == I) {
      Seg.BranchIdx = BranchOverride;
    }
    Text += renderPathSegment(Seg);
  }
  return Text;
}

ast::FieldDecl *findFieldAt(ast::TypedDecl *Decl, int64_t Offset) {
  for (ast::FieldDecl *Field : declFields(Decl)) {
    if (static_cast<int64_t>(Field->R.Start) == Offset) {
      return Field;
    }
  }
  return nullptr;
}

// 沿点分路径定位目标字段。逐段语义：
//  - 普通段：字段类型经 outermostDecl（typedef/指针/递归等）解开后若是
//    RecordDecl，直接在其中找下一段偏移；若是 UnionDecl，则按下一段
//    偏移自动匹配分支——成员类型为 RecordDecl 且子偏移存在非 padding
//    字段的分支才算候选，恰好一个才命中，多个则报歧义 error；
//  - 带 [branchIdx] 的段：字段类型必须是 UnionDecl，取第 branchIdx 个
//    成员，其类型再解开后（末段时成员本身即目标）继续下一段；
//  - 子偏移为 0 且没有子 RecordDecl 候选时，退回 union 自身成员：
//    末段返回该成员本身，非末段则解开其类型继续（子 RecordDecl 的
//    精确匹配优先于这个兜底）。
ast::FieldDecl *resolveFieldPath(
    ast::TypedDecl *TopDecl,
    const std::vector<FieldNameBinding::PathSegment> &Path,
    const std::string &PathText, std::string &Error) {
  std::function<ast::FieldDecl *(ast::TypedDecl *, size_t)> Resolve =
      [&](ast::TypedDecl *Cur, size_t Idx) -> ast::FieldDecl * {
    const auto &Seg = Path[Idx];
    const bool IsLast = Idx + 1 == Path.size();
    ast::FieldDecl *Field = findFieldAt(Cur, Seg.Offset);
    if (Field == nullptr) {
      Error = "no field starts at byte offset " + std::to_string(Seg.Offset) +
              " in '" + Cur->getName() +
              "' while resolving field path '" + PathText +
              "' (available: " + describeOffsets(declFields(Cur)) + ")";
      return nullptr;
    }
    if (IsLast && !Seg.BranchIdx) {
      return Field;
    }
    ast::TypedDecl *FieldDeclTy =
        Field->Type != nullptr ? outermostDecl(Field->Type) : nullptr;
    if (Seg.BranchIdx) {
      auto *UD =
          FieldDeclTy != nullptr ? FieldDeclTy->getAs<ast::UnionDecl>() : nullptr;
      if (UD == nullptr) {
        Error = "field path segment '" + renderPathSegment(Seg) +
                "' in '" + PathText +
                "' uses a branch index, but the field at byte offset " +
                std::to_string(Seg.Offset) + " in '" + Cur->getName() +
                "' is not a union";
        return nullptr;
      }
      auto &Members = UD->getMembers();
      if (*Seg.BranchIdx < 0 ||
          *Seg.BranchIdx >= static_cast<int64_t>(Members.size())) {
        Error = "field path '" + PathText + "' branch index [" +
                std::to_string(*Seg.BranchIdx) + "] is out of range for union '" +
                UD->getName() + "' with " + std::to_string(Members.size()) +
                " member(s)";
        return nullptr;
      }
      ast::FieldDecl *Member =
          &Members[static_cast<size_t>(*Seg.BranchIdx)];
      if (IsLast) {
        return Member;
      }
      ast::TypedDecl *MemberDecl =
          Member->Type != nullptr ? outermostDecl(Member->Type) : nullptr;
      if (MemberDecl == nullptr) {
        Error = "field path '" + PathText + "' branch [" +
                std::to_string(*Seg.BranchIdx) + "] of union '" +
                UD->getName() +
                "' does not lead to a struct/union; cannot resolve the "
                "remaining path";
        return nullptr;
      }
      return Resolve(MemberDecl, Idx + 1);
    }
    // IsLast 已在上面返回，这里是中间段且没有显式分支。
    if (FieldDeclTy == nullptr) {
      Error = "field at byte offset " + std::to_string(Seg.Offset) +
              " in '" + Cur->getName() +
              "' has no struct/union type; cannot resolve nested field "
              "path '" +
              PathText + "'";
      return nullptr;
    }
    if (auto *RD = FieldDeclTy->getAs<ast::RecordDecl>()) {
      return Resolve(RD, Idx + 1);
    }
    auto *UD = FieldDeclTy->getAs<ast::UnionDecl>();
    if (UD == nullptr) {
      Error = "field at byte offset " + std::to_string(Seg.Offset) +
              " in '" + Cur->getName() + "' of type '" +
              FieldDeclTy->getName() +
              "' is neither struct nor union; cannot resolve nested field "
              "path '" +
              PathText + "'";
      return nullptr;
    }
    const auto &Next = Path[Idx + 1];
    auto &Members = UD->getMembers();
    struct Candidate {
      size_t Branch;
      ast::RecordDecl *Decl;
    };
    std::vector<Candidate> Candidates;
    for (size_t Mi = 0; Mi < Members.size(); ++Mi) {
      ast::FieldDecl *Member = &Members[Mi];
      if (Member->Type == nullptr) {
        continue;
      }
      ast::TypedDecl *MemberDecl = outermostDecl(Member->Type);
      auto *RD =
          MemberDecl != nullptr ? MemberDecl->getAs<ast::RecordDecl>() : nullptr;
      if (RD == nullptr) {
        continue;
      }
      ast::FieldDecl *Sub = findFieldAt(RD, Next.Offset);
      if (Sub != nullptr && !Sub->isPadding) {
        Candidates.push_back(Candidate{Mi, RD});
      }
    }
    if (Candidates.size() == 1) {
      return Resolve(Candidates.front().Decl, Idx + 1);
    }
    if (Candidates.size() > 1) {
      std::string Hints;
      for (const Candidate &Cand : Candidates) {
        if (!Hints.empty()) {
          Hints += ", ";
        }
        Hints += "'" + renderPath(Path, Idx, static_cast<int64_t>(Cand.Branch)) +
                 "'";
      }
      Error = "ambiguous nested field path '" + PathText +
              "': sub-offset " + std::to_string(Next.Offset) +
              " matches a non-padding field in " +
              std::to_string(Candidates.size()) + " branch(es) of union '" +
              UD->getName() +
              "'; specify the branch explicitly, e.g. " + Hints;
      return nullptr;
    }
    if (Next.Offset == 0) {
      std::vector<size_t> MemberMatches;
      for (size_t Mi = 0; Mi < Members.size(); ++Mi) {
        if (static_cast<int64_t>(Members[Mi].R.Start) == 0) {
          MemberMatches.push_back(Mi);
        }
      }
      if (MemberMatches.size() == 1) {
        ast::FieldDecl *Member = &Members[MemberMatches.front()];
        if (Idx + 1 == Path.size() - 1) {
          return Member;
        }
        ast::TypedDecl *MemberDecl =
            Member->Type != nullptr ? outermostDecl(Member->Type) : nullptr;
        if (MemberDecl != nullptr) {
          return Resolve(MemberDecl, Idx + 2);
        }
      } else if (MemberMatches.size() > 1) {
        std::string Hints;
        for (size_t Mi : MemberMatches) {
          if (!Hints.empty()) {
            Hints += ", ";
          }
          Hints += "'" +
                   renderPath(Path, Idx, static_cast<int64_t>(Mi)) + "'";
        }
        Error = "ambiguous nested field path '" + PathText +
                "': sub-offset 0 matches " +
                std::to_string(MemberMatches.size()) +
                " member(s) of union '" + UD->getName() +
                "'; specify the branch explicitly, e.g. " + Hints;
        return nullptr;
      }
    }
    Error = "no branch of union '" + UD->getName() +
            "' (field at byte offset " + std::to_string(Seg.Offset) +
            " in '" + Cur->getName() +
            "') has a non-padding field at sub-offset " +
            std::to_string(Next.Offset) + " while resolving field path '" +
            PathText + "'; specify a branch explicitly, e.g. '" +
            renderPath(Path, Idx, 0) + "'";
    return nullptr;
  };
  return Resolve(TopDecl, 0);
}

} // namespace

bool parseFieldPath(llvm::StringRef Text,
                    std::vector<FieldNameBinding::PathSegment> &Out,
                    std::string &Error) {
  Out.clear();
  if (Text.empty()) {
    Error = "field path is empty";
    return false;
  }
  const size_t N = Text.size();
  size_t Pos = 0;
  auto ReadNonNegative = [&](size_t Begin, size_t End, const char *What,
                             int64_t &Value) -> bool {
    llvm::StringRef Num = Text.substr(Begin, End - Begin);
    if (!llvm::to_integer(Num, Value)) {
      Error = std::string(What) + " '" + Num.str() + "' is out of range";
      return false;
    }
    return true;
  };
  while (Pos < N) {
    const size_t OffsetBegin = Pos;
    while (Pos < N && Text[Pos] >= '0' && Text[Pos] <= '9') {
      ++Pos;
    }
    if (Pos == OffsetBegin) {
      Error = "segment at character " + std::to_string(OffsetBegin) +
              " must start with a non-negative decimal offset";
      return false;
    }
    FieldNameBinding::PathSegment Seg;
    if (!ReadNonNegative(OffsetBegin, Pos, "offset", Seg.Offset)) {
      return false;
    }
    if (Pos < N && Text[Pos] == '[') {
      ++Pos;
      const size_t BranchBegin = Pos;
      while (Pos < N && Text[Pos] >= '0' && Text[Pos] <= '9') {
        ++Pos;
      }
      if (Pos == BranchBegin) {
        Error = "branch index must be a non-negative decimal integer";
        return false;
      }
      int64_t Branch = 0;
      if (!ReadNonNegative(BranchBegin, Pos, "branch index", Branch)) {
        return false;
      }
      if (Pos >= N || Text[Pos] != ']') {
        Error = "missing closing ']' after branch index";
        return false;
      }
      ++Pos;
      Seg.BranchIdx = Branch;
    }
    Out.push_back(Seg);
    if (Pos == N) {
      break;
    }
    if (Text[Pos] != '.') {
      Error = std::string("unexpected character '") + Text[Pos] +
              "' at character " + std::to_string(Pos) +
              " (expected '.' or '[')";
      return false;
    }
    ++Pos;
    if (Pos == N) {
      Error = "trailing '.' with an empty segment";
      return false;
    }
  }
  if (Out.empty()) {
    Error = "field path is empty";
    return false;
  }
  return true;
}

std::string fieldBindingPathText(const FieldNameBinding &Binding) {
  if (!Binding.PathText.empty()) {
    return Binding.PathText;
  }
  if (!Binding.Path.empty()) {
    return renderPath(Binding.Path);
  }
  return std::to_string(Binding.Offset);
}

void ApplyReport::add(llvm::StringRef Level, llvm::StringRef Anchor,
                      llvm::StringRef Message) {
  Diagnostics.push_back(
      Diagnostic{Level.str(), Anchor.str(), Message.str()});
}

void ApplyReport::applied(llvm::StringRef Kind, llvm::StringRef From,
                          llvm::StringRef To) {
  Applied.push_back(AppliedBinding{Kind.str(), From.str(), To.str()});
}

bool ApplyReport::hasErrors() const {
  for (const Diagnostic &D : Diagnostics) {
    if (D.Level == "error") {
      return true;
    }
  }
  return false;
}

void ApplyReport::printSummary(llvm::raw_ostream &OS) const {
  OS << "Name bindings: " << Applied.size() << " applied, " << Diagnostics.size()
     << " diagnostic(s)\n";
  for (const Diagnostic &D : Diagnostics) {
    OS << "  [" << D.Level << "] " << D.Anchor << ": " << D.Message << "\n";
  }
}

bool ApplyReport::writeJSON(llvm::StringRef Path, std::string &Error) const {
  llvm::json::Object Root;
  Root["version"] = 1;

  llvm::json::Object Summary;
  Summary["applied"] = static_cast<int64_t>(Applied.size());
  Summary["diagnostics"] = static_cast<int64_t>(Diagnostics.size());
  Root["summary"] = std::move(Summary);

  llvm::json::Array AppliedJSON;
  for (const AppliedBinding &A : Applied) {
    llvm::json::Object Obj;
    Obj["kind"] = A.Kind;
    Obj["from"] = A.From;
    Obj["to"] = A.To;
    AppliedJSON.push_back(std::move(Obj));
  }
  Root["applied"] = std::move(AppliedJSON);

  llvm::json::Array DiagJSON;
  for (const Diagnostic &D : Diagnostics) {
    llvm::json::Object Obj;
    Obj["level"] = D.Level;
    Obj["anchor"] = D.Anchor;
    Obj["message"] = D.Message;
    DiagJSON.push_back(std::move(Obj));
  }
  Root["diagnostics"] = std::move(DiagJSON);

  std::error_code EC;
  llvm::raw_fd_ostream OS(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    Error = "cannot open names report '" + Path.str() + "': " + EC.message();
    return false;
  }
  OS << llvm::formatv("{0:2}\n", llvm::json::Value(std::move(Root)));
  OS.close();
  if (OS.has_error()) {
    Error = "failed to write names report '" + Path.str() + "'";
    OS.clear_error();
    return false;
  }
  return true;
}

bool loadNameBindings(llvm::StringRef Path, NameBindings &Out,
                      std::string &Error) {
  auto Buffer = llvm::MemoryBuffer::getFile(Path);
  if (!Buffer) {
    Error = "cannot read name bindings '" + Path.str() + "'";
    return false;
  }
  auto Parsed = llvm::json::parse((*Buffer)->getBuffer());
  if (!Parsed) {
    Error = "name bindings '" + Path.str() + "' is not valid JSON: " +
            llvm::toString(Parsed.takeError());
    return false;
  }
  auto *Root = Parsed->getAsObject();
  if (Root == nullptr) {
    Error = "name bindings '" + Path.str() + "' must contain a JSON object";
    return false;
  }
  static const std::set<std::string> Allowed = {"version", "types", "values"};
  for (const auto &Entry : *Root) {
    if (Allowed.count(Entry.first.str()) == 0) {
      Error = "name bindings '" + Path.str() + "' has unknown key '" +
              Entry.first.str() + "'";
      return false;
    }
  }
  auto Version = Root->getInteger("version");
  if (!Version || *Version != 1) {
    Error = "name bindings '" + Path.str() +
            "' needs integer version 1";
    return false;
  }

  NameBindings ParsedBindings;
  auto ReadSelectorFields =
      [&](const llvm::json::Object &Obj, std::string &Anchor,
          std::optional<std::string> &Kind, std::optional<std::string> &Type,
          const char *Where) -> bool {
    auto AnchorText = Obj.getString("anchor");
    if (!AnchorText) {
      Error = std::string(Where) + " is missing string 'anchor'";
      return false;
    }
    Anchor = AnchorText->str();
    if (auto KindText = Obj.getString("kind")) {
      Kind = KindText->str();
    }
    if (auto TypeText = Obj.getString("type")) {
      Type = TypeText->str();
    }
    return true;
  };

  if (auto *Types = Root->getArray("types")) {
    for (std::size_t I = 0; I < Types->size(); ++I) {
      auto *Obj = (*Types)[I].getAsObject();
      if (Obj == nullptr) {
        Error = "name bindings types[" + std::to_string(I) +
                "] must be an object";
        return false;
      }
      TypeNameBinding Binding;
      std::string Where = "types[" + std::to_string(I) + "]";
      if (!ReadSelectorFields(*Obj, Binding.Anchor, Binding.Kind,
                              Binding.Type, Where.c_str())) {
        return false;
      }
      auto Name = Obj->getString("name");
      if (!Name) {
        Error = Where + " is missing string 'name'";
        return false;
      }
      Binding.Name = Name->str();
      if (auto *Fields = Obj->getObject("fields")) {
        for (const auto &Field : *Fields) {
          FieldNameBinding FB;
          llvm::StringRef Key = Field.first;
          std::string PathError;
          if (!parseFieldPath(Key, FB.Path, PathError)) {
            Error = Where + " fields key '" + Key.str() +
                    "' is not a valid field path: " + PathError;
            return false;
          }
          FB.Offset = FB.Path.front().Offset;
          FB.PathText = Key.str();
          auto FieldName = Field.second.getAsString();
          if (!FieldName) {
            Error = Where + " fields['" + Key.str() + "'] must be a string";
            return false;
          }
          FB.Name = FieldName->str();
          Binding.Fields.push_back(std::move(FB));
        }
      }
      ParsedBindings.Types.push_back(std::move(Binding));
    }
  }

  if (auto *Values = Root->getArray("values")) {
    for (std::size_t I = 0; I < Values->size(); ++I) {
      auto *Obj = (*Values)[I].getAsObject();
      if (Obj == nullptr) {
        Error = "name bindings values[" + std::to_string(I) +
                "] must be an object";
        return false;
      }
      ValueNameBinding Binding;
      std::string Where = "values[" + std::to_string(I) + "]";
      if (!ReadSelectorFields(*Obj, Binding.Anchor, Binding.Kind,
                              Binding.Type, Where.c_str())) {
        return false;
      }
      auto Name = Obj->getString("name");
      if (!Name) {
        Error = Where + " is missing string 'name'";
        return false;
      }
      Binding.Name = Name->str();
      ParsedBindings.Values.push_back(std::move(Binding));
    }
  }

  Out = std::move(ParsedBindings);
  return true;
}

ApplyReport applyTypeNames(const NameBindings &Bindings, llvm::Module &M,
                           notdec::llvm2c::HTypeResult &Result) {
  ApplyReport Report;
  if (Bindings.Types.empty()) {
    return Report;
  }
  if (Result.HTCtx == nullptr) {
    Report.add("error", "", "HType context is missing; cannot apply names");
    return Report;
  }
  const auto Index = buildAnchorIndex(M);
  // 记录已经用掉的 deck 名，报冲突时能说清楚被谁占了。
  std::map<std::string, ast::TypedDecl *> NameOwners;

  for (const TypeNameBinding &Binding : Bindings.Types) {
    ExtValuePtr Value;
    std::string Message;
    if (!resolveAnchor(M, Index, Binding.Anchor, Binding.Kind, Binding.Type,
                       Value, Message)) {
      Report.add("error", Binding.Anchor, Message);
      continue;
    }
    ast::HType *Type = Result.getDefaultValueType(Value);
    if (Type == nullptr) {
      Report.add("error", Binding.Anchor,
                 "anchor has no recovered type in this run");
      continue;
    }
    ast::TypedDecl *Decl = outermostDecl(Type);
    if (Decl == nullptr) {
      Report.add("error", Binding.Anchor,
                 "anchor's recovered type does not reach a struct/union "
                 "declaration");
      continue;
    }
    if (!isValidCIdentifier(Binding.Name, Message)) {
      Report.add("error", Binding.Anchor, Message);
      continue;
    }
    auto OwnerIt = NameOwners.find(Binding.Name);
    if (OwnerIt != NameOwners.end() && OwnerIt->second != Decl) {
      Report.add("error", Binding.Anchor,
                 "name '" + Binding.Name + "' is already used by another "
                 "declaration in this file");
      continue;
    }
    const std::string OldName = Decl->getName();
    if (!Result.HTCtx->renameDecl(Decl, Binding.Name)) {
      Report.add("error", Binding.Anchor,
                 "cannot rename '" + OldName + "' to '" + Binding.Name +
                     "' (name already used by another declaration)");
      continue;
    }
    NameOwners[Binding.Name] = Decl;
    Report.applied(declKindName(Decl), OldName, Binding.Name);
    // 同布局的其它 decl 不会跟着改名（它们各自是独立的 HType 身份）。把这件事
    // 明确告诉用户，避免"我明明命名了，为什么产物里还有一个 struct_N"。
    {
      const std::string TargetSig = layoutSignature(Decl);
      std::size_t Twins = 0;
      for (const auto &Ent : Result.HTCtx->getDecls()) {
        ast::TypedDecl *Other = Ent.second.get();
        if (Other != Decl && layoutSignature(Other) == TargetSig) {
          Twins++;
        }
      }
      if (Twins != 0) {
        Report.add("warning", Binding.Anchor,
                   "layout is shared by " + std::to_string(Twins) +
                       " other declaration(s) with the same fields; they keep "
                       "their generated names");
      }
    }

    if (Binding.Fields.empty()) {
      continue;
    }
    for (const FieldNameBinding &FieldBinding : Binding.Fields) {
      // 程序内旧构造只填 Offset/Name 时，按单层路径处理保持兼容。
      std::vector<FieldNameBinding::PathSegment> Segments = FieldBinding.Path;
      if (Segments.empty()) {
        Segments.push_back(FieldNameBinding::PathSegment{
            FieldBinding.Offset, std::nullopt});
      }
      const std::string PathText = fieldBindingPathText(FieldBinding);
      std::string ResolveError;
      ast::FieldDecl *Target =
          resolveFieldPath(Decl, Segments, PathText, ResolveError);
      if (Target == nullptr) {
        Report.add("error", Binding.Anchor, ResolveError);
        continue;
      }
      if (!isValidCIdentifier(FieldBinding.Name, Message)) {
        Report.add("error", Binding.Anchor, Message);
        continue;
      }
      const std::string OldFieldName =
          Target->Name.empty() ? std::string("<unnamed>") : Target->Name;
      Target->Name = FieldBinding.Name;
      Target->ExplicitName = true;
      // padding 字段被显式命名后就是普通字段，不再按填充输出。
      Target->isPadding = false;
      Report.applied("field", Binding.Name + "@" + PathText,
                     OldFieldName + " -> " + FieldBinding.Name);
    }
  }
  return Report;
}

ApplyReport applyValueNames(const NameBindings &Bindings, llvm::Module &M) {
  ApplyReport Report;
  if (Bindings.Values.empty()) {
    return Report;
  }
  const auto Index = buildAnchorIndex(M);
  // 模块作用域（函数名/全局名）与函数作用域分开查重。
  std::set<std::string> ModuleNames;
  for (const llvm::GlobalValue &GV : M.global_values()) {
    if (GV.hasName()) {
      ModuleNames.insert(GV.getName().str());
    }
  }
  std::map<const llvm::Function *, std::set<std::string>> FunctionNames;
  auto NamesInFunction = [&FunctionNames](const llvm::Function *F) -> std::set<std::string> & {
    return FunctionNames[F];
  };

  for (const ValueNameBinding &Binding : Bindings.Values) {
    ExtValuePtr Value;
    std::string Message;
    if (!resolveAnchor(M, Index, Binding.Anchor, Binding.Kind, Binding.Type,
                       Value, Message)) {
      Report.add("error", Binding.Anchor, Message);
      continue;
    }
    auto *V = std::get_if<llvm::Value *>(&Value);
    if (V == nullptr || *V == nullptr) {
      Report.add("error", Binding.Anchor,
                 "only llvm_value anchors can be renamed; other selector kinds "
                 "are analysis-only values");
      continue;
    }
    llvm::Value *Target = *V;
    if (!isValidCIdentifier(Binding.Name, Message)) {
      Report.add("error", Binding.Anchor, Message);
      continue;
    }
    const std::string OldName =
        Target->hasName() ? Target->getName().str() : std::string("<unnamed>");
    auto *TargetFunc = llvm::dyn_cast<llvm::Function>(Target);
    auto *TargetInst = llvm::dyn_cast<llvm::Instruction>(Target);
    if (TargetFunc != nullptr || llvm::isa<llvm::GlobalValue>(Target)) {
      if (Binding.Name != OldName && ModuleNames.count(Binding.Name) != 0) {
        Report.add("error", Binding.Anchor,
                   "name '" + Binding.Name +
                       "' is already used by another global in this module");
        continue;
      }
      if (OldName != "<unnamed>") {
        ModuleNames.erase(OldName);
      }
      ModuleNames.insert(Binding.Name);
    } else {
      llvm::Function *Owner = nullptr;
      if (TargetInst != nullptr) {
        Owner = TargetInst->getFunction();
      } else if (auto *Arg = llvm::dyn_cast<llvm::Argument>(Target)) {
        Owner = Arg->getParent();
      }
      std::string FinalName = Binding.Name;
      if (Owner != nullptr) {
        auto &LocalNames = NamesInFunction(Owner);
        if (Binding.Name != OldName && LocalNames.count(FinalName) != 0) {
          // 同一函数内重名在 C 里非法；加后缀而不是整条丢弃。
          unsigned Suffix = 2;
          while (LocalNames.count(FinalName + "_" + std::to_string(Suffix)) !=
                 0) {
            ++Suffix;
          }
          const std::string Adjusted =
              FinalName + "_" + std::to_string(Suffix);
          Report.add("warning", Binding.Anchor,
                     "name '" + FinalName +
                         "' already used in function '" +
                         (Owner->hasName() ? Owner->getName().str()
                                           : std::string("<unnamed>")) +
                         "'; using '" + Adjusted + "'");
          FinalName = Adjusted;
        }
        if (OldName != "<unnamed>") {
          LocalNames.erase(OldName);
        }
        LocalNames.insert(FinalName);
      }
      Target->setName(FinalName);
      Report.applied("value", Binding.Anchor, OldName + " -> " + FinalName);
      continue;
    }
    Target->setName(Binding.Name);
    Report.applied("value", Binding.Anchor, OldName + " -> " + Binding.Name);
  }
  return Report;
}

bool mergeReportJSON(llvm::StringRef Path, const ApplyReport &Report,
                     std::string &Error) {
  llvm::json::Array AppliedJSON;
  llvm::json::Array DiagJSON;
  // 读回已有报告（类型名部分），失败时按"没有旧报告"处理，不覆盖错误。
  if (llvm::sys::fs::exists(Path)) {
    auto Buffer = llvm::MemoryBuffer::getFile(Path);
    if (Buffer) {
      auto Parsed = llvm::json::parse((*Buffer)->getBuffer());
      if (Parsed) {
        if (auto *Root = Parsed->getAsObject()) {
          if (auto *Existing = Root->getArray("applied")) {
            for (const auto &Item : *Existing) {
              AppliedJSON.push_back(Item);
            }
          }
          if (auto *Existing = Root->getArray("diagnostics")) {
            for (const auto &Item : *Existing) {
              DiagJSON.push_back(Item);
            }
          }
        }
      }
    }
  }
  for (const ApplyReport::AppliedBinding &A : Report.Applied) {
    llvm::json::Object Obj;
    Obj["kind"] = A.Kind;
    Obj["from"] = A.From;
    Obj["to"] = A.To;
    AppliedJSON.push_back(std::move(Obj));
  }
  for (const Diagnostic &D : Report.Diagnostics) {
    llvm::json::Object Obj;
    Obj["level"] = D.Level;
    Obj["anchor"] = D.Anchor;
    Obj["message"] = D.Message;
    DiagJSON.push_back(std::move(Obj));
  }

  llvm::json::Object Root;
  Root["version"] = 1;
  llvm::json::Object Summary;
  Summary["applied"] = static_cast<int64_t>(AppliedJSON.size());
  Summary["diagnostics"] = static_cast<int64_t>(DiagJSON.size());
  Root["summary"] = std::move(Summary);
  Root["applied"] = std::move(AppliedJSON);
  Root["diagnostics"] = std::move(DiagJSON);

  std::error_code EC;
  llvm::raw_fd_ostream OS(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    Error = "cannot open names report '" + Path.str() + "': " + EC.message();
    return false;
  }
  OS << llvm::formatv("{0:2}\n", llvm::json::Value(std::move(Root)));
  OS.close();
  if (OS.has_error()) {
    Error = "failed to write names report '" + Path.str() + "'";
    OS.clear_error();
    return false;
  }
  return true;
}

bool writeTypeCatalog(llvm::StringRef Path, llvm::Module &M,
                      const notdec::llvm2c::HTypeResult &Result,
                      std::string &Error) {
  if (Result.HTCtx == nullptr) {
    Error = "HType context is missing; cannot export a type catalog";
    return false;
  }
  // 每个 decl 挑几个可见 anchor：值的最外层记录/联合 decl 等于它。
  std::map<const ast::TypedDecl *, std::vector<std::string>> Anchors;
  // 两侧都看：很多值的 default 侧是 top/bottom（未知），只在 lower 或 upper
  // 一侧才带着具体的记录类型。只取 default 会让"有价值的类型没有 anchor"。
  auto RecordAnchor = [&Anchors, &Result](const ExtValuePtr &Value) {
    std::string Stable;
    bool HaveStable = false;
    for (bool Lower : {true, false}) {
      ast::HType *Type = Result.getValueType(Value, Lower);
      if (Type == nullptr) {
        continue;
      }
      ast::TypedDecl *Decl = outermostDecl(Type);
      if (Decl == nullptr) {
        continue;
      }
      if (!HaveStable) {
        Stable = toStableString(Value);
        HaveStable = true;
      }
      auto &List = Anchors[Decl];
      if (std::find(List.begin(), List.end(), Stable) == List.end()) {
        List.push_back(Stable);
      }
    }
  };
  std::set<ExtValuePtr> Values;
  for (const auto &Ent : Result.ValueTypesLower) {
    Values.insert(Ent.first);
  }
  for (const auto &Ent : Result.ValueTypesUpper) {
    Values.insert(Ent.first);
  }
  for (const ExtValuePtr &Value : Values) {
    RecordAnchor(Value);
  }

  // 先算布局签名，给重复布局分组：L0/L1... 只出现在有重复的组上。
  std::map<std::string, std::vector<ast::TypedDecl *>> BySignature;
  for (const auto &Ent : Result.HTCtx->getDecls()) {
    ast::TypedDecl *Decl = Ent.second.get();
    if (Decl->getAs<ast::RecordDecl>() == nullptr &&
        Decl->getAs<ast::UnionDecl>() == nullptr) {
      continue;
    }
    BySignature[layoutSignature(Decl)].push_back(Decl);
  }
  std::map<const ast::TypedDecl *, std::string> LayoutGroups;
  unsigned GroupIndex = 0;
  for (const auto &Ent : BySignature) {
    if (Ent.second.size() < 2) {
      continue;
    }
    const std::string Group = "L" + std::to_string(GroupIndex++);
    for (ast::TypedDecl *Decl : Ent.second) {
      LayoutGroups[Decl] = Group;
    }
  }

  llvm::json::Array DeclsJSON;
  std::size_t StructCount = 0;
  std::size_t UnionCount = 0;
  std::size_t Index = 0;
  for (const auto &Ent : Result.HTCtx->getDecls()) {
    ast::TypedDecl *Decl = Ent.second.get();
    auto *RD = Decl->getAs<ast::RecordDecl>();
    auto *UD = Decl->getAs<ast::UnionDecl>();
    if (RD == nullptr && UD == nullptr) {
      continue;
    }
    auto Range = ast::getRange(Decl);
    llvm::json::Object Obj;
    Obj["id"] = "t" + std::to_string(Index++);
    Obj["kind"] = RD != nullptr ? "struct" : "union";
    Obj["name"] = Decl->getName();
    Obj["explicit"] = Decl->hasExplicitName();
    Obj["size"] = static_cast<int64_t>(Range.Size);
    llvm::json::Array FieldsJSON;
    for (const ast::FieldDecl *Field : declFields(Decl)) {
      llvm::json::Object FieldObj;
      FieldObj["offset"] = static_cast<int64_t>(Field->R.Start);
      FieldObj["size"] = static_cast<int64_t>(Field->R.Size);
      FieldObj["type"] = Field->Type != nullptr
                             ? Field->Type->getAsString()
                             : std::string("<null>");
      FieldObj["name"] = Field->Name;
      FieldObj["explicit"] = Field->ExplicitName;
      FieldObj["padding"] = Field->isPadding;
      FieldsJSON.push_back(std::move(FieldObj));
    }
    Obj["fields"] = std::move(FieldsJSON);
    llvm::json::Array AnchorJSON;
    auto It = Anchors.find(Decl);
    if (It != Anchors.end()) {
      // 每个 decl 最多给 8 个候选，避免目录过大；已按 stable 排序保证稳定。
      std::vector<std::string> Sorted = It->second;
      std::sort(Sorted.begin(), Sorted.end());
      for (std::size_t I = 0; I < Sorted.size() && I < 8; ++I) {
        AnchorJSON.push_back(Sorted[I]);
      }
    }
    Obj["anchors"] = std::move(AnchorJSON);
    auto GroupIt = LayoutGroups.find(Decl);
    if (GroupIt != LayoutGroups.end()) {
      Obj["layout_group"] = GroupIt->second;
      Obj["layout_twins"] =
          static_cast<int64_t>(BySignature[layoutSignature(Decl)].size() - 1);
    }
    DeclsJSON.push_back(std::move(Obj));
    if (RD != nullptr) {
      StructCount++;
    } else {
      UnionCount++;
    }
  }

  llvm::json::Object Root;
  Root["version"] = 1;
  llvm::json::Object Summary;
  Summary["decls"] = static_cast<int64_t>(DeclsJSON.size());
  Summary["structs"] = static_cast<int64_t>(StructCount);
  Summary["unions"] = static_cast<int64_t>(UnionCount);
  Summary["values"] = static_cast<int64_t>(Values.size());
  Root["summary"] = std::move(Summary);
  Root["decls"] = std::move(DeclsJSON);

  std::error_code EC;
  llvm::raw_fd_ostream OS(Path, EC, llvm::sys::fs::OF_Text);
  if (EC) {
    Error = "cannot open type catalog '" + Path.str() + "': " + EC.message();
    return false;
  }
  OS << llvm::formatv("{0:2}\n", llvm::json::Value(std::move(Root)));
  OS.close();
  if (OS.has_error()) {
    Error = "failed to write type catalog '" + Path.str() + "'";
    OS.clear_error();
    return false;
  }
  return true;
}

} // namespace notdec::naming
