# 结构体 decl 膨胀：语义合并夹具、C 输出裁剪与合成 decl 缓存

## 用户原始 prompt

> 对于节点合并方面，在那边 fortune，额外输入尽量多的merge关系吧，模拟用户交互中输入了相关的语义信息。后续都带着这个改进后的合并测试。
> 对于乘数1，当前虽然不同极性/上下界是不同的结构体，但是最终输出的时候有没有那种过滤逻辑，即后面函数体里没有用到的结构体就不打印到最终C文件了。是说调用点被注释了吗？要不恢复一下这一块的逻辑，没有被用到的就不打印，但是可以通过一个flag控制。
> 对于乘数2，当前怎么缓存合适？

前置上下文：上一轮审计确认 fortune 的 215/223 个 HType decl 里只有 32 种布局，
C 输出 226 个 record 定义里约 145 个从未被生成代码引用；膨胀的四个乘数是
(1) decl 身份含极性与裁剪且不做布局去重，(2) union 面板每次转换新建，
(3) 上下界都物化，(4) 上下文全量输出。

## 本轮目标

1. 在 `notdec-interactive/fortune` 构造一份"尽量多"的 sound 合并列表，作为后续
   类型 lowering 测试的固定夹具：以用户可提供的源级结构体指针类型为种子，沿
   调用/返回/全局 load-store 这些保持 C 类型的边做闭包；列表进 `merge-list.json`，
   后续测试默认带着它。
2. 让 C 输出只打印生成代码真正引用的 record 声明/定义，由 flag 控制。先确认
   现有后端是否已有该能力、被注释的调用点是什么，再决定是接线还是补实现。
3. 给出并实现 union 面板的缓存方案（乘数 2），验证它只改变 decl 数量、不改变
   binarysub 的类型解。

## 非目标

- 不做 record 一级的布局去重 / 递归环 bisimulation（乘数 1 的另一半，另有规划）。
- 不改安全性与性能口径；`bad_unions` 仍必须为 0。
- 不把 `--filter-unused-definitions` 改成全局默认（避免影响非交互回归）。

## 计划

### A. fortune 语义合并夹具

- 新增 `notdec-interactive/scripts/semantic_merges.py`：
  - 解析 MLsub 输入 IR（define/declare、SSA 名、call/ret、对 `@global` 的指针
    load/store）；
  - 种子：oracle 的 `strict` 结构体指针类型分组 + 基础 auto 列表；
  - 闭包：实参↔形参、返回值↔`<ret>`、同一全局的指针 load/store 槽；
  - 只接受 `SelectableValues.txt` 里可回放的 selector，只传播 `ptr`。
- 生成并安装 `fortune/merge-list.json`；`make semantic-list` 可重建。
- 验收：`make list` 的 `fragmentation` 归零、`bad_unions=0`；catalog decl 数下降。

### B. C 输出裁剪

- 先核查：`Options::filterUnusedDefinitions` / `--filter-unused-definitions` 与
  `ASTManager::print` 是否已实现"只打印被引用类型"；被注释的
  `calcUseRelation()` 属于 non-free-standing struct，不是同一功能。
- 如果已实现：验证产物、把开关接进 fortune 的 `decompile` 目标（默认开、变量
  可关），并补强 `TypeRefCollector` 对 `ElaboratedType` 等包装类型的处理。
- 验收：C 里 union/struct 定义数显著下降、`clang -fsyntax-only` 通过、catalog
  仍导出完整上下文。

### C. 合成 decl 缓存（union 面板 / union）

- 现状：`craftStruct(T=nullptr)` 为 union 面板新建 decl，union 用内联
  `UnionDecl::Create`，两者都不经过 `RecordDeclByRequirement`。
- 方案：以"已转换字段（区间 + HType*）+ 裁剪范围 + 极性"为键做结构去重，缓存
  放在 `TypeBuilder`（当前一个 SCC 一个 builder）；`ElementScopeDepth>0` 时不共享。
- 验收：`ValueTypes.txt` 与改动前逐字节一致（类型解不变），catalog decl 数下降，
  C 仍可编译，`ctest` 通过。

## 风险

- 语义合并列表可能把 FILEDESC** 之类的浅层指针并进 FILEDESC*；脚本只接受 oracle
  `strict` 分组（同源类型），不做"同 recovered 类型"的过合并。
- 裁剪依赖 AST 引用收集；如果 `TypeRefCollector` 漏掉某个包装类型，会把仍在用的
  定义裁掉，必须用 `clang -fsyntax-only` 和产物目检兜住。
- 合成 decl 共享会改变 decl 身份；递归引用通过字段 HType* 进入键，理论上不会把
  不同父记录的递归视图并到一起，但需要 ValueTypes 零差异 + 产物目检验证。

## 实现日志

### A. fortune 语义合并夹具（完成）

- 新增 `/sn640/notdec-interactive/scripts/semantic_merges.py`（工作区不在 git 里，
  只在上层日志记录事实）：
  - MLsub 输入 IR 解析（`define`/`declare`、SSA 名、call/ret、对 `@global` 的
    指针 load/store）；
  - 种子 = oracle 的 `strict` 结构体指针分组 + 基础 auto 列表；
  - 闭包 = 实参↔形参、返回值↔`<ret>`、同一全局的指针 load/store 槽，只传播
    `ptr`，且只接受 `SelectableValues.txt` 里可回放的 selector；
  - `--generic-type-groups` 可加"同 debug 类型"分组，默认关闭：fortune 实测
    会把 char*/char** 并起来，decl 215→319、union 51→121，对结构体数量是反效果。
- `fortune/Makefile` 新增 `semantic-list` 目标；`fortune/merge-list.json` 换成新夹具
  （18 组 / 164 成员；auto 是 19 组 / 158 成员）。
- 验证（`make list`，oracle 评分）：fragmentation 8/2→**0/0**，`bad_unions=0`，
  merged 139→146，typed coverage 33/1159 不变；`make catalog` 215 decls
  （164 struct + 51 union）。`notes.md` Round 05 记录。
- 另外两个对照：把"所有 128B 记录类型的值"并进 fd 类（模拟用户按产物再合并）
  decl 543、union 197；把所有 ptr 并成 1 类 decl 376、`bad_unions=1`。两者都说明
  盲目过合并会被 union 膨胀反噬，语义列表保持在 oracle `strict` 分组。

### B. C 输出裁剪（完成，无需改代码）

- 核查结论：后端已有该逻辑，不是"调用点被注释"。开关是
  `Options::filterUnusedDefinitions` / `--filter-unused-definitions`
  （`include/notdec-llvm2c/Commandlines.def:101`），实现在
  `lib/notdec-llvm2c/ASTManager.cpp:117` 的 `TypeRefCollector` + 过滤
  `TypeDeclarations`/`TypeDefinitions`。被注释的是
  `lib/notdec-llvm2c/TypeManager.cpp:1040` 的 `calcUseRelation()`，它属于
  non-free-standing struct 的嵌套定义逻辑，与本功能无关。
- 接线：`fortune/Makefile` 加 `FILTER_UNUSED ?= 1` 与 `FILTER_FLAG`，只作用于
  `decompile`；`README.md`/`notes.md` 记录用法。默认不在 llvm2c 里改全局默认值。
- 验证（同一份语义列表）：unfiltered 167 struct + 51 union = 218 个 record 定义；
  filtered 67 + 22 = **89**；`clang -fsyntax-only` 通过；catalog 仍为 215
  （裁剪只发生在 C 打印，不影响 HType 上下文）。

### C. 合成 decl 缓存（方案待确认，本轮未改 binarysub）

- 事实：`craftStruct` 的 `T != nullptr` 路径按
  `RecordRequirementKey{UType, 极性, 裁剪}` 复用（`TypeBuilder.cpp:2129`），
  但 union 面板走 `craftStruct(..., T=nullptr)`（`:3006`）、union 走内联
  `UnionDecl::Create`（`:3031`），两者都不过身份表，每次转换新建。
- 候选键：`(ElementScopeDepth==0, 极性, [ValidRange,] 排序后的 (区间, HType*) 列表)`。
  字段在进入 `craftStruct` 前已经转换完成，布局是这些输入的纯函数；递归引用以
  `HType*` 形式进入键，不同父记录不会误并。数组元素作用域（`ElementScopeDepth>0`）
  不共享，保持"元素要裁剪后的布局"这一约定。
- 预期（fortune，语义列表 + 裁剪前 catalog 215）：
  - 面板 36 个 decl → 3 个不同签名（28×16B 变体、7×16B 变体、1×3B），省 33；
  - union 51 → 面板共享后 28+7 两组各并 1，其余 16 个基本唯一，约 20 个；
  - 合计 215 → 约 150，裁剪后的 C 89 → 约 60。
- 验证口径：`ValueTypes.txt` 改动前后逐字节一致（只动物化，不动解）、
  merge-eval 的 `bad_unions`/coverage 不变、`clang -fsyntax-only`、`ctest`。
- 待用户确认键的口径后再改 `external/binarysub`。
