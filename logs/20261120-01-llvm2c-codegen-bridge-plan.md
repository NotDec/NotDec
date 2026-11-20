# LLVM2C 对接重构：诊断降级、布局协调与命名

## 用户原始 prompt

> 对于gep的问题，可以考虑前面搞个Pass，把Gep都转换为gep i8的"规范"形式，然后当做指针加法去处理即可。其他的方面，推荐的都很好，按照推荐的来吧。要不启动一个goal做这些部分？

前置需求：

> 先阅读Interactive.md理解总体思路，规划一下llvm2c的对接要怎么重构。先讨论规划，不要直接开始做

## 目标

把 `Interactive.md` 里 TODO #2（和 llvm2c 的对接与交互：结构体名、成员名、值/变量名）落成一条可迭代的
`IR + 恢复类型 + 用户命名 -> .c + 诊断` 链路。总目标不是重写结构分析，而是：

1. 后端输入显式化：一份请求对象带 IR、恢复类型、选项和诊断出口。
2. 失败可诊断、可降级：单个值/函数失败不再中断整份输出，输出永远产生，问题进结构化诊断。
3. IR 是内存布局的唯一真值：HType 只提供更可读的表达；形状冲突时按 IR 的字节偏移降级。
4. 命名进入分析结果：decl/field 名在 HType 物化时应用，值名在输出 pass 内应用，均不污染已有的
   稳定 selector 与分析产物。

本轮不做：结构分析算法重写、HTypeResult 的 JSON 序列化/独立 codegen 阶段、Solidity 后端改动、
YAML/TOML 输入、函数子集/模块标签（TODO #3/#4）。

## 已确认的决策

- 命名主键用现成的 `ValueSelector`（`get_tbl::%tbl`、`main::arg1`、`@printf`），不引入第二套 id。
  类型名从 anchor 值的 `getDefaultValueType` 剥到最外层 Record/Union decl；字段名按字节 offset。
- 结构等价的多个 decl 默认只命名单个 decl，另给 `merge_identical` 可选开关。
- 命名冲突不中断：确定性后缀 + 诊断。
- 值名通过改 IR 名字实现（在输出 pass 内、所有分析产物写完之后），改名映射另写 `names-applied.json`。
- ABI 边界采用“指针永不打成整数”：IR 是 `ptr` 的参数/返回值打印 `void*` 或细化后的 `T*`；
  IR 是整数而 HType 是 pointer 时按 HType（PNDiff 的用途）。
- M3/M4 除 fortune 外，用一个小 C 语言的 `-O0` 冒烟用例做回归载体。
- fortune O2 的长尾先看 M2 之后的诊断数量再决定是否补 `-O1 -fno-vectorize` 路径。

## GEP 规范化的细化

用户建议“前面搞个 Pass，把 GEP 都转换为 `gep i8`，然后当指针加法处理”。方向采纳，但全量 i8 会让
`p->field` / `p[i].field` 这类唯一可读的访问形式消失，而字段命名只有走结构访问才打印得出来。因此
按 IR 形态分三类：

- 形式 A：`gep T, ptr %p, i64 0, i64 <const>`，T 是 struct。保留。后端按**字节 offset** 在恢复
  记录里查字段（`RecordDecl::getFieldAt`），命中打印 `p->field`，不命中退回字节加法。
- 形式 B：`gep T, ptr %p, i64 0, i64 %i`，T 是数组。保留，打印 `p[%i]`。
- 形式 C：其余形态（多级动态索引、标量/向量/打包聚合、索引位宽与目标不一致等）。由
  `CanonicalizeGEPPass` 改写为 `gep i8, ptr %p, i64 %off`，`%off` 用插入的 i64 `mul`/`add` 计算。

`handleGEP` 本身仍然是 total function：形式 A/B 先用恢复类型，形状与访问宽度不符就退回字节加法；
形式 C 直接走字节加法。也就是说 Pass 不是唯一保障，它把“难判断的形态”前移到 IR，让后端只剩三种
情况；即使 Pass 关闭（A/B 对比）也不会 abort。

已知代价：动态数组索引叠加结构字段会退化成字节加法。接受；后续若要恢复可读性，再考虑给形式 C
附“访问路径”元数据。

## 阶段

### M1 诊断框架与廉价修复

- llvm2c：`CodegenRequest` + `CodegenDiagnostics`；`Options` 增加诊断输出路径和 strict 开关；
  旧 `decompileModule(M, MAM, OS, opts, HT)` 保留兼容壳。
- 失败模型：表达式级占位 -> 函数级 stub -> 模块级 abort；默认 best-effort，`--llvm2c-strict`
  保留旧 abort 语义给回归测试。
- 创建 decl 前跳过无使用者且类型不可表达的声明/全局（`llvm.bswap.v4i32` 一类）。
- `buildAST` 用 `M.getTargetTriple()`，空/未知时回退 wasm32 并告警。
- NotDec：新增 `--llvm2c-diag=<path>`，传给 `llvm2c::Options`，输出汇总。
- 验收：小 C 冒烟用例和 fortune 都能产出 `.c`；诊断 JSON 有每函数状态；SysY 99 case 在 strict
  下仍全过。

### M2 布局协调

- `handleGEP` total 化（形式 A/B 形状检查 + 字节偏移回退）；load/store 访问宽度检查。
- `CanonicalizeGEPPass`：形式 C 改写成 `gep i8` + i64 偏移算术；gate 开关便于 A/B。
- 记录类型在 C 模式一律带 `struct` 标签；`clang -fsyntax-only` 纳入验收。
- ABI 边界指针规则落到 `visitFunctionType`/`getTypeL`。
- 验收：小 C 用例产物过 `clang -fsyntax-only`；fortune 的 unsupported 收敛到可枚举小集合；
  开/关 Pass 的 C 输出语义抽查一致。

### M3 类型与字段命名

- binarysub：`TypedDecl::setName`（带显式名标记）+ `HTypeContext::renameDecl`（重排 key、查重）；
  `HTypeSnapshotFormatter` 对显式名字原样输出。
- NotDec：`names.json` 加载/解析/诊断；在 `genASTTypes()` 末尾应用 decl/field 名；
  `--emit-type-catalog=<path.json>` 导出 decl 目录（id、size、字段 offset/size/type、anchor 候选、
  结构等价组）。
- 验收：改一个 anchor 只影响目标 decl；dump 与 `.c` 名字一致；冲突/陈旧 anchor 有诊断。

### M4 值/变量/函数命名

- NotDec：输出 pass 内按 selector 改 IR 名字；函数内唯一化；C 关键字/非法标识符检查；
  写 `names-applied.json`。
- 验收：`.c` 按用户名字出现；同一函数内重名被后缀；`ValueTypes.txt`/merge-list A/B 零差异。

### M5 交互工具联动

- `overlay.py`/`metrics.py` 增加类型目录与命名视图；Makefile 增 `decompile` 目标；诊断汇总进 `out/`。
- 验收：改名字 -> 重跑 -> 看 C 的闭环可用。

## 风险

- `buildAST` 改 triple 会改变已有 wasm 目标的 AST 布局假设，需要 SysY 全量回归确认。
- best-effort 默认会让以前 abort 的输入变成“有产物的错误产物”，必须靠诊断 JSON 和 strict 回归兜住。
- 值名改写发生在分析产物之后，若以后新增“第二次 codegen”会出现名字持久化，需要重新评估。
- 命名依赖 `ValueSelector` 的可解析性；函数不在本轮运行范围内时按“待定”处理而不是报错。

## 实现日志

（待追加）
