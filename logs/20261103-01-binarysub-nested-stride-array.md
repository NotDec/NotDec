# 20261103-01 binarysub：嵌套 stride 数组与 primitive 成员恢复

## 用户原始 prompt

> 对，改进一下算法，修复试试。

（上下文：用户先要求只跑我们的工具验证 `nested array` 用例；确认当时只有扁平/部分
嵌套结果后，要求改进算法并修复。）

## 后续 prompt（日志与提交）

> C++代码那边写了日志并commit吗？没有的话，看一下相关的agents.md，然后做一下

## 0 结论

binarysub 子模块修复 Stage III 的两个根因后，`motiv_b_flat`
（`{ @8+8i+84i int32 }`）从 `i8[84][]` 恢复为
`outer[] → inner[] → i32`；A9/C3 的外层数组、`id`/`tag`/`flags`/`n` 字段
和 primitive 叶子也都恢复。C++ 管线已提交并验证。

## 1 子模块提交

`external/binarysub` 的提交（指针更新到 `74a4ef2`）：

- `5d2aa28` `lfb-runner: add LangFeatureBench probe driver`
  （`CMakeLists.txt`、`src/langfeaturebench-runner.cpp`；探针驱动）。
- `215064e` `typebuilder: recover primitive members and nested stride arrays`
  （修复本体）。
- `74a4ef2` `logs: record nested stride array fix`（子模块日志，含完整记录）。

## 2 修改

文件、函数（子模块内行号）：

- `include/binarysub/TypeBuilder.h:191`：新增 `fieldMemberExtentInBits` 声明。
- `src/TypeBuilder.cpp:1878`：实现；primitive/top/bot 回退 `V->size`，
  type variable 仍返回 0。
- `src/TypeBuilder.cpp:2359` `buildStrideElementType`：
  - `:2367` `AnyMember` 判定改用 `fieldMemberExtentInBits`；
  - `:2379`/`:2384` 有剩余 stride 时递归 `convertStruct`，否则才退化成
    `char[FieldSize]`；
  - `:2391` 单成员宽度改用 `fieldMemberExtentInBits`。
- `src/TypeBuilder.cpp:2651` `convertStruct` 常量字段尺寸改用
  `fieldMemberExtentInBits`。
- `src/TypeBuilder.cpp:961` `convertFieldType` 的 direct primitive 分支：
  宽度匹配时映射 `intN`/`uintN`/`sint`/`uint`/... 到真正的 primitive 类型，
  否则退回 `top`。

根因：`fieldSlotExtentInBits` 把 primitive 当 value term 返回 0（集合分类正确），
但布局路径也用它，导致 primitive 字段丢失、primitive stride 叶子退化成 char 数组；
以及 `buildStrideElementType` 在子问题仍有 stride 时也直接退化成 char 数组。

## 3 验证

- 构建：`make -C build-gcc14 binarysub lfb-runner -j8`，成功。
- 回归：`./build-gcc14/binarysub`，`All tests passed!`，rc=0。
- 全量 28 个 C++ 探针：`lfb-runner cases` 与修复前 `results/_microsub/cpp.tsv`
  对比，只有 `A8_struct_array/stride8`、`A9_nested_array/stride20_4`、
  `C3_nested_stride/stride36_16_4` 三个变化，其余 25 个逐字不变；无 crash、无 warning。
- 论文 (a)：`motiv_a`/`motiv_a_load`/`motiv_a_use` 输出逐字不变。
- `motiv_b_flat` 修复后：

```
struct_0 { struct_1[] field_0; @8, bytes 84 };
struct_1 { struct_2[] field_0; @0, bytes 8; i8[76] padding @8 };
struct_2 { i32 field_0; @0, bytes 4; i8[4] padding @4 };
```

- `A9_nested_array` 修复后：

```
struct_0 { struct_1[] @0 (20 B); pad 40; i32 @60 };
struct_1 { struct_2 @0 (17 B); pad 3 };
struct_2 { i32[] @0; pad 12; i8 @16 };
```

- 评测报告（workspace）已更新：`/sn640/NotDec-Exp/Bench2/LangFeatureBench/me2/REPORT.md`
  §3 与 §3.1。

## 4 遗留

- 数组计数仍是 `[]`；源码的 `[10]`/`[3]` 无法从单次访问恢复。
- A9/C3 每层多一个 padded wrapper（字段/偏移对，只是层级多一层）。
- Scala 端口（`/sn640/binarysub-scala`）未同步；C++ 管线已更新。
