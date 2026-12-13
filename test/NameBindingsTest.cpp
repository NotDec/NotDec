// NameBindings 字段路径命名的小单测：直接构造 HType decl 与模块，
// 走 loadNameBindings -> applyTypeNames 全过程，不依赖类型恢复流水线。
#include "notdec/TypeRecovery/NameBindings.h"

#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Type.h>

#include "binarysub/HType.h"
#include "notdec-backends/Core/HTypeResult.h"

namespace {

using notdec::ast::FieldDecl;
using notdec::ast::HType;
using notdec::ast::HTypeContext;
using notdec::ast::RecordDecl;
using notdec::ast::UnionDecl;
using notdec::naming::NameBindings;

// 一个最小环境：模块里一个全局变量做 anchor，anchor 的恢复类型指向 Top。
struct Env {
  llvm::LLVMContext Ctx;
  std::unique_ptr<llvm::Module> Mod;
  std::shared_ptr<HTypeContext> HT;
  notdec::llvm2c::HTypeResult Result;
  llvm::GlobalVariable *Anchor = nullptr;
  RecordDecl *Top = nullptr;

  Env()
      : Mod(std::make_unique<llvm::Module>("name-bindings-test", Ctx)),
        HT(std::make_shared<HTypeContext>()) {
    Anchor = new llvm::GlobalVariable(*Mod, llvm::Type::getInt32Ty(Ctx), false,
                                      llvm::GlobalValue::ExternalLinkage,
                                      nullptr, "anchor_val");
    Result.HTCtx = HT;
  }

  HType *intType() { return HT->getIntegerType(false, 32, false); }
  RecordDecl *newRecord(const std::string &Name) {
    return RecordDecl::Create(*HT, Name);
  }
  UnionDecl *newUnion(const std::string &Name) {
    return UnionDecl::Create(*HT, Name);
  }
  void recordField(RecordDecl *Decl, int64_t Offset, int64_t Size, HType *Ty,
                   const std::string &Name, bool Padding = false) {
    FieldDecl F;
    F.R.Start = Offset;
    F.R.Size = Size;
    F.Type = Ty;
    F.Name = Name;
    F.isPadding = Padding;
    Decl->addField(F);
  }
  void unionMember(UnionDecl *Decl, int64_t Offset, int64_t Size, HType *Ty,
                   const std::string &Name) {
    FieldDecl F;
    F.R.Start = Offset;
    F.R.Size = Size;
    F.Type = Ty;
    F.Name = Name;
    Decl->addMember(F);
  }
  void finishTop() {
    Result.ValueTypesLower[notdec::ExtValuePtr(Anchor)] =
        HT->getRecordType(false, Top);
  }
};

FieldDecl *fieldAt(RecordDecl *Decl, int64_t Offset) {
  for (auto &F : Decl->getFields()) {
    if (F.R.Start == Offset) {
      return &F;
    }
  }
  return nullptr;
}

bool loadFromString(const std::string &Json, NameBindings &Out,
                    std::string &Error) {
  static int Counter = 0;
  auto Path = std::filesystem::temp_directory_path() /
              ("notdec_name_bindings_test_" + std::to_string(++Counter) +
               ".json");
  {
    std::ofstream OS(Path);
    OS << Json;
  }
  bool Ok = notdec::naming::loadNameBindings(Path.string(), Out, Error);
  std::error_code EC;
  std::filesystem::remove(Path, EC);
  return Ok;
}

std::string namesJSON(const std::string &FieldsObject) {
  return "{\"version\":1,\"types\":[{\"anchor\":\"@anchor_val\","
         "\"name\":\"filedesc\",\"fields\":" +
         FieldsObject + "}]}";
}

bool hasAppliedFrom(const notdec::naming::ApplyReport &Report,
                    const std::string &From) {
  for (const auto &A : Report.Applied) {
    if (A.Kind == "field" && A.From == From) {
      return true;
    }
  }
  return false;
}

bool hasDiagnosticContaining(const notdec::naming::ApplyReport &Report,
                             const std::string &Level,
                             const std::string &Text) {
  for (const auto &D : Report.Diagnostics) {
    if (D.Level == Level &&
        D.Message.find(Text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

notdec::naming::ApplyReport applyJSON(Env &E, const std::string &FieldsObject) {
  NameBindings Bindings;
  std::string Error;
  EXPECT_TRUE(loadFromString(namesJSON(FieldsObject), Bindings, Error)) << Error;
  return notdec::naming::applyTypeNames(Bindings, *E.Mod, E.Result);
}

// 顶层普通字段：旧单层写法保持兼容。
TEST(NameBindings, TopLevelField) {
  Env E;
  auto *Top = E.newRecord("struct_0");
  E.Top = Top;
  E.recordField(Top, 0, 4, E.intType(), "field_0");
  E.recordField(Top, 4, 4, E.intType(), "field_1");
  E.finishTop();

  auto Report = applyJSON(E, R"({"0":"percent"})");
  EXPECT_TRUE(Report.Diagnostics.empty()) << Report.Diagnostics.size();
  ASSERT_NE(fieldAt(Top, 0), nullptr);
  EXPECT_EQ(fieldAt(Top, 0)->Name, "percent");
  EXPECT_TRUE(fieldAt(Top, 0)->ExplicitName);
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@0"));
}

// 顶层 padding 字段：精确按起点命名后转为普通字段，不再报 warning。
TEST(NameBindings, TopLevelPaddingFieldRenamed) {
  Env E;
  auto *Top = E.newRecord("struct_0");
  E.Top = Top;
  E.recordField(Top, 0, 4, E.intType(), "field_0");
  E.recordField(Top, 104, 8, E.intType(), "padding_1", /*Padding=*/true);
  E.finishTop();

  auto Report = applyJSON(E, R"({"104":"parent"})");
  EXPECT_TRUE(Report.Diagnostics.empty());
  ASSERT_NE(fieldAt(Top, 104), nullptr);
  EXPECT_EQ(fieldAt(Top, 104)->Name, "parent");
  EXPECT_TRUE(fieldAt(Top, 104)->ExplicitName);
  EXPECT_FALSE(fieldAt(Top, 104)->isPadding);
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@104"));
}

// 嵌套 struct：字段类型直接是 RecordDecl 时沿点分路径往里走。
TEST(NameBindings, NestedStructField) {
  Env E;
  auto *Sub = E.newRecord("struct_1");
  E.recordField(Sub, 0, 4, E.intType(), "sub_0");
  E.recordField(Sub, 4, 4, E.intType(), "sub_1");
  E.recordField(Sub, 8, 4, E.intType(), "sub_2");
  auto *Top = E.newRecord("struct_0");
  E.Top = Top;
  E.recordField(Top, 0, 4, E.intType(), "field_0");
  E.recordField(Top, 64, 16, E.HT->getRecordType(false, Sub), "field_64");
  E.finishTop();

  auto Report = applyJSON(E, R"({"64.4":"num_str"})");
  EXPECT_TRUE(Report.Diagnostics.empty());
  ASSERT_NE(fieldAt(Sub, 4), nullptr);
  EXPECT_EQ(fieldAt(Sub, 4)->Name, "num_str");
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64.4"));
}

// 嵌套 union 唯一分支自动匹配：与 fortune 的 64 处 union 同构，
// 分支 0 是带 4/8/12 字段的 struct，分支 1 是非 struct 成员。
TEST(NameBindings, NestedUnionUniqueBranchAutoMatch) {
  Env E;
  auto *Sub = E.newRecord("struct_1");
  E.recordField(Sub, 0, 4, E.intType(), "sub_0");
  E.recordField(Sub, 4, 4, E.intType(), "sub_1");
  E.recordField(Sub, 8, 4, E.intType(), "sub_2");
  E.recordField(Sub, 12, 4, E.intType(), "sub_3");
  auto *Uni = E.newUnion("union_0");
  E.unionMember(Uni, 0, 16, E.HT->getRecordType(false, Sub), "member_0");
  E.unionMember(Uni, 4, 8, E.intType(), "member_1");
  auto *Top = E.newRecord("struct_0");
  E.Top = Top;
  E.recordField(Top, 0, 4, E.intType(), "field_0");
  E.recordField(Top, 64, 16, E.HT->getUnionType(false, Uni), "field_64");
  E.finishTop();

  auto Report =
      applyJSON(E, R"({"64.4":"num_str","64.8":"max_length","64.12":"min_length"})");
  EXPECT_TRUE(Report.Diagnostics.empty());
  EXPECT_EQ(fieldAt(Sub, 4)->Name, "num_str");
  EXPECT_EQ(fieldAt(Sub, 8)->Name, "max_length");
  EXPECT_EQ(fieldAt(Sub, 12)->Name, "min_length");
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64.4"));
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64.8"));
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64.12"));
}

// 两个分支都有子偏移 4 时自动匹配报歧义 error，并提示显式分支写法；
// 用显式分支随后可以成功（在新的环境里，避免重复改名干扰）。
TEST(NameBindings, NestedUnionAmbiguousThenExplicitBranches) {
  auto Build = [](Env &E, RecordDecl *&SubA, RecordDecl *&SubB,
                  RecordDecl *&Top) {
    SubA = E.newRecord("struct_1");
    E.recordField(SubA, 0, 4, E.intType(), "a_0");
    E.recordField(SubA, 4, 4, E.intType(), "a_1");
    SubB = E.newRecord("struct_2");
    E.recordField(SubB, 0, 4, E.intType(), "b_0");
    E.recordField(SubB, 4, 4, E.intType(), "b_1");
    // 让两个分支布局不完全同形，避免与无关诊断混在一起。
    E.recordField(SubB, 8, 4, E.intType(), "b_2");
    auto *Uni = E.newUnion("union_0");
    E.unionMember(Uni, 0, 12, E.HT->getRecordType(false, SubA), "member_0");
    E.unionMember(Uni, 0, 12, E.HT->getRecordType(false, SubB), "member_1");
    Top = E.newRecord("struct_0");
    E.Top = Top;
    E.recordField(Top, 0, 4, E.intType(), "field_0");
    E.recordField(Top, 64, 16, E.HT->getUnionType(false, Uni), "field_64");
    E.finishTop();
  };

  {
    Env E;
    RecordDecl *SubA = nullptr, *SubB = nullptr, *Top = nullptr;
    Build(E, SubA, SubB, Top);
    auto Report = applyJSON(E, R"({"64.4":"num_str"})");
    ASSERT_EQ(Report.Diagnostics.size(), 1u);
    EXPECT_EQ(Report.Diagnostics[0].Level, "error");
    EXPECT_NE(Report.Diagnostics[0].Message.find("ambiguous"),
              std::string::npos);
    EXPECT_NE(Report.Diagnostics[0].Message.find("64[0].4"),
              std::string::npos);
    EXPECT_NE(Report.Diagnostics[0].Message.find("64[1].4"),
              std::string::npos);
    EXPECT_EQ(fieldAt(SubA, 4)->Name, "a_1");
    EXPECT_EQ(fieldAt(SubB, 4)->Name, "b_1");
    EXPECT_FALSE(hasAppliedFrom(Report, "filedesc@64.4"));
  }

  {
    Env E;
    RecordDecl *SubA = nullptr, *SubB = nullptr, *Top = nullptr;
    Build(E, SubA, SubB, Top);
    auto Report =
        applyJSON(E, R"({"64[0].4":"num_str","64[1].4":"other_str"})");
    EXPECT_TRUE(Report.Diagnostics.empty());
    EXPECT_EQ(fieldAt(SubA, 4)->Name, "num_str");
    EXPECT_EQ(fieldAt(SubB, 4)->Name, "other_str");
    EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64[0].4"));
    EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@64[1].4"));
  }
}

// 显式分支的错误诊断：越界、以及对非 union 字段使用分支索引。
TEST(NameBindings, ExplicitBranchErrors) {
  {
    Env E;
    auto *Sub = E.newRecord("struct_1");
    E.recordField(Sub, 4, 4, E.intType(), "sub_1");
    auto *Uni = E.newUnion("union_0");
    E.unionMember(Uni, 0, 8, E.HT->getRecordType(false, Sub), "member_0");
    auto *Top = E.newRecord("struct_0");
    E.Top = Top;
    E.recordField(Top, 64, 16, E.HT->getUnionType(false, Uni), "field_64");
    E.finishTop();

    auto Report = applyJSON(E, R"({"64[5].4":"num_str"})");
    EXPECT_TRUE(hasDiagnosticContaining(Report, "error", "out of range"));
    EXPECT_EQ(fieldAt(Sub, 4)->Name, "sub_1");
  }
  {
    Env E;
    auto *Sub = E.newRecord("struct_1");
    E.recordField(Sub, 4, 4, E.intType(), "sub_1");
    auto *Top = E.newRecord("struct_0");
    E.Top = Top;
    E.recordField(Top, 64, 16, E.HT->getRecordType(false, Sub), "field_64");
    E.finishTop();

    auto Report = applyJSON(E, R"({"64[0].4":"num_str"})");
    EXPECT_TRUE(hasDiagnosticContaining(Report, "error", "not a union"));
    EXPECT_EQ(fieldAt(Sub, 4)->Name, "sub_1");
  }
}

TEST(NameBindings, PathParserAcceptsValidPaths) {
  using Seg = notdec::naming::FieldNameBinding::PathSegment;
  std::vector<Seg> Out;
  std::string Error;
  ASSERT_TRUE(notdec::naming::parseFieldPath("16", Out, Error)) << Error;
  ASSERT_EQ(Out.size(), 1u);
  EXPECT_EQ(Out[0].Offset, 16);
  EXPECT_FALSE(Out[0].BranchIdx.has_value());

  ASSERT_TRUE(notdec::naming::parseFieldPath("64[0].4", Out, Error)) << Error;
  ASSERT_EQ(Out.size(), 2u);
  EXPECT_EQ(Out[0].Offset, 64);
  ASSERT_TRUE(Out[0].BranchIdx.has_value());
  EXPECT_EQ(*Out[0].BranchIdx, 0);
  EXPECT_EQ(Out[1].Offset, 4);
  EXPECT_FALSE(Out[1].BranchIdx.has_value());
}

TEST(NameBindings, InvalidPathSyntaxRejectedAtLoad) {
  const char *BadKeys[] = {"",       ".4",    "64.",   "64..4", "64[]",
                           "64[x]", "64[0",  "64[0]]", "-1",    "64.-1",
                           "64a",   "64[0]a", "64[0].", " 64",   "64 ",
                           "99999999999999999999999999"};
  for (const char *Key : BadKeys) {
    NameBindings Bindings;
    std::string Error;
    std::string Json = std::string("{\"version\":1,\"types\":[{\"anchor\":"
                                   "\"@anchor_val\",\"name\":\"filedesc\","
                                   "\"fields\":{\"") +
                       Key + "\":\"name\"}}]}";
    EXPECT_FALSE(loadFromString(Json, Bindings, Error))
        << "key should be rejected: '" << Key << "'";
    EXPECT_FALSE(Error.empty());
  }
}

// C 关键字（以及非法标识符）在 apply 阶段拒绝，字段不被改动。
TEST(NameBindings, KeywordFieldNameRejectedAtApply) {
  for (const char *BadName : {"int", "struct", "1bad", "a-b"}) {
    Env E;
    auto *Top = E.newRecord("struct_0");
    E.Top = Top;
    E.recordField(Top, 0, 4, E.intType(), "field_0");
    E.finishTop();

    std::string Fields = std::string("{\"0\":\"") + BadName + "\"}";
    auto Report = applyJSON(E, Fields);
    EXPECT_FALSE(Report.Diagnostics.empty()) << BadName;
    EXPECT_EQ(fieldAt(Top, 0)->Name, "field_0") << BadName;
    EXPECT_FALSE(fieldAt(Top, 0)->ExplicitName) << BadName;
  }
}

// 程序内旧构造只填 Offset/Name（Path 为空）仍按单层路径生效。
TEST(NameBindings, LegacyProgrammaticBindingWithoutPath) {
  Env E;
  auto *Top = E.newRecord("struct_0");
  E.Top = Top;
  E.recordField(Top, 0, 4, E.intType(), "field_0");
  E.finishTop();

  notdec::naming::FieldNameBinding FB;
  FB.Offset = 0;
  FB.Name = "percent";
  notdec::naming::TypeNameBinding Binding;
  Binding.Anchor = "@anchor_val";
  Binding.Name = "filedesc";
  Binding.Fields.push_back(FB);
  NameBindings Bindings;
  Bindings.Types.push_back(Binding);

  auto Report = notdec::naming::applyTypeNames(Bindings, *E.Mod, E.Result);
  EXPECT_TRUE(Report.Diagnostics.empty());
  EXPECT_EQ(fieldAt(Top, 0)->Name, "percent");
  EXPECT_TRUE(hasAppliedFrom(Report, "filedesc@0"));
}

} // namespace
