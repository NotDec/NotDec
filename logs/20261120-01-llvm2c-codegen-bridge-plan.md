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

### M1 诊断框架与廉价修复（完成）

llvm2c 子模块提交：

- `d7fe134` diag: structured codegen diagnostics with best-effort degradation
  - 新增 `include/notdec-backends/Core/CodegenDiagnostics.h` 和
    `lib/notdec-llvm2c/CodegenDiagnostics.cpp`：按 (级别, 函数, 消息) 聚合、
    每函数 `degraded` 状态、`writeJSON`。
  - `include/notdec-llvm2c/Interface.h`：`Options` 增加 `diagnosticsPath`/`strict`；
    新增 `CodegenRequest` 和 `CodegenDiagnostics decompileModule(CodegenRequest, OS)`；
    旧签名保留为 inline 兼容壳。
  - `include/notdec-llvm2c/Commandlines.def`：`--llvm2c-diag`、`--llvm2c-strict`。
  - `SAContext` 持有 `CodegenDiagnostics &`，`TypeBuilder` 持有诊断指针
    (`setDiagnostics`/`reportTypeFallback`)。
  - `TypeBuilder::visitType` 的未支持类型分支从 `std::abort()` 改成
    `char[N]`/`void` + 诊断；`createFunctionDecl` 把数组返回值换成 `void*`；
    `getIntrinsic(llvm::Function&)` 未知 intrinsic 按 IR 签名声明；`createDecls`
    跳过 `use_empty()` 的 intrinsic 声明（`<4 x i32>` 崩溃的真正原因），
    `Creating struct:` 的 errs 降级成 note。
  - `CFGBuilder::visitStoreInst/visitLoadInst` 的 `Cannot find type` 警告改成
    诊断；`visitAllocaInst` 的 void 类型退化成 `char`；global 恢复成 void 时
    退化成 `void*`/`char`。
  - `ClangTypeResult::getTypeSize/getTypeSizeInChars` 的 `DeclMap.at` 改成
    `find` 降级，`tryAddZero`/`tryHandlePtrAdd`/全局初始化器的 `DeclMap.at`
    同样降级——它们是 release 下 out_of_range 崩溃的来源。
  - `Utils.cpp:buildAST` 改用模块 target triple（空 triple 回退
    `wasm32-unknown-wasi`），`decompileModule` 增加 AST 指针宽度与模块
    DataLayout 的一致性诊断。
  - `TypeManager.cpp:convertType` 的 Record/Union/Recursive 类型改用
    `ElaboratedTypeKeyword::Struct/Union`，`TypeBuilder::visitStructType` 同步，
    修掉产物里缺 `struct`/`union` 标签的非法 C。
- `a1d3a39` gep: make GEP lowering total via byte-offset fallback
  - `tryStructuralGEP` 并行跟踪 IR 类型与 clang 类型，每步校验步长/元素大小，
    结构体字段索引加上界检查；`buildByteOffsetGEP` 按 IR 类型 + DataLayout
    计算字节偏移，动态索引物化为 i64 乘法；i8 GEP 直接走字节路径；
    `handleGEP(Ctx, EB, TB, GEPOperator&, FunctionName)` 成为全函数。

顶层提交：`src/main.cpp` 只保留一行说明（`--llvm2c-diag/--llvm2c-strict` 由
llvm2c 的 `Commandlines.def` 注册，NotDec 侧不重复定义）。

验证（命令与结果）：

- `cmake --build build --target all -j 8`：通过。
- `ctest --test-dir build -j 4`：51/53 通过；失败的两个
  `structuring-smoke`、`sailr-bench2-migration` 在 stash 掉 llvm2c 改动后重建
  `notdec-llvm2c-exe` 仍然失败，属于既有失败。
- SysY 99 case：`make test CLANG=llvm-22.1.0.obj/bin/clang
  LLVM2C=build/external/NotDec-llvm2c/bin/notdec-llvm2c` 产出 99 个 `.dec.c`；
  逐个 `clang -fsyntax-only` 得 95 个 0 error，4 个失败全部是既有问题
  （匿名 struct 声明、数组上取成员：`80_chaos_token`、`84_long_array2`、
  `79_var_name`、`95_float`）。
- fortune：`notdec input.ll --tr-level=2 --merge-mode=list
  --merge-list=merge-list.json --llvm2c-diag=/tmp/fortune-diag.json
  -o /tmp/fortune.c` 退出码 0，产物 157KB，25 个函数，
  `degraded_functions=0`、`errors=0`、`warnings=234`、`notes=11`；
  `clang -fsyntax-only` 0 error。
- 20 行 `-O0` C 冒烟用例：改造前 20 个语法错误，改造后 0。

### M2 布局协调（部分完成）

llvm2c 子模块提交：

- `3f0d894` fields: keep recovered layout when a field type's width disagrees
  - `ClangTypeResult::fitFieldType`：字段类型的 clang 大小必须等于
    `FieldDecl::R.Size`，否则退化成等宽整数/char[N] 并记录诊断；
    `convertStruct`/`convertUnion` 全部走这一步；`ClangTypeResult` 增加诊断
    指针，由 `decompileModule` 注入。
- `b061571` abi: never print an IR pointer type as an integer at ABI boundaries
  - `TypeBuilder::reconcileAbiType`/`getParamType`；`visitFunctionType`、
    `createDecls` 的 ParmVarDecl、`SAFuncContext::visitArgs` 统一走这套规则；
    定义侧复用声明的 ParmVarDecl（之前定义 FD 不设置 params，打印时越界读）。
- `95bfca2` gep: canonicalize non-structural GEPs into i8 byte-offset form
  - `CanonicalizeGEPPass`（`Utils.cpp`）：保留 struct/array 的可读形式，其余
    折叠成 `gep i8` + i64 乘法；`Options::canonicalizeGEP` 默认开，
    `--no-canonicalize-gep` 用于 A/B；在 SSA demote 之后、结构分析之前运行。
  - 字节偏移兜底的指针算术显式转 `char*`（修复 `struct* + 8` 被当成 8 个
    结构体步进的问题）。

验证：

- `cmake --build build --target all -j 8` 通过；`ctest -j 4` 仍是 51/53，两个
  失败与基线一致。
- SysY 99 case 仍产出 99 个 `.dec.c`，语法检查失败集合不变（4 个既有）。
- fortune A/B（`--no-canonicalize-gep` 对比）：两版都 0 语法错误、4466 行；
  规范化版 32 行不同，后端字节回退 0 次（未规范化版 3 次）。
- 20 行冒烟用例：声明与定义签名一致（`void *arg_2`），0 语法错误。

### M3 类型与字段命名（第一版完成）

binarysub 子模块提交：

- `9e0a482` htype: support explicit decl and field names
  - `TypedDecl`/`FieldDecl` 增加 `ExplicitName` 标记，自动名保持旧的 canonical
    编号行为，显式名原样输出。
  - `HTypeContext::renameDecl`：改名同时重排 `Decls` 的 key，拒绝空名、非本
    context 的 decl、重名。
  - `HTypeSnapshotFormatter` 对显式 decl/字段名原样输出。
  - 新增 `test_decl_explicit_names`。

NotDec 提交内容：

- `include/notdec/TypeRecovery/NameBindings.h` +
  `src/TypeRecovery/NameBindings.cpp`：
  - `loadNameBindings`：names.json（`version` + `types[]`/`values[]`，
    anchor 复用 `ValueSelector` 的 stable 文本，可选 `kind`/`type` 消歧；
    字段名按字节 offset）。
  - `applyTypeNames`：anchor -> ExtValuePtr -> `getDefaultValueType` -> 沿
    指针/typedef/集合/递归引用走到最外层 Record/Union decl -> `renameDecl` +
    字段改名。非法标识符、C 关键字、重名、offset 不存在、padding 字段都记
    诊断并跳过；结果写 `names-applied.json`。
  - `writeTypeCatalog`：导出每个 decl 的 kind/大小/字段（offset/size/type/
    padding）和按 stable 排序的 anchor 候选（lower/upper 两侧都看）。
- `MLsubRecovery::genASTTypes` 末尾应用类型名、导出目录；新增
  `setNameBindingFiles`。`Options` 增加 `namesPath`/`emitTypeCatalog`/
  `namesReportPath`，CLI 增加 `--names`/`--emit-type-catalog`/`--names-report`，
  根语义配置增加 `names` 键。

验证：

- 20 行冒烟用例：catalog 4 个 decl；用 `main::%bb2.i0` 命名 `item` 后
  `struct item { unsigned int key; char padding_79[4]; void *name;
  struct item *next; }`，`--dump-htypes` 同步显示 `struct item`，报告 4 条
  applied。
- 冲突用例：改名为已存在的 `struct_83` 被拒绝并给出 error；未知 anchor 报
  "anchor does not exist"；其余条目照常应用。
- fortune：catalog 223 个 decl（172 struct / 51 union，61 个有 anchor）；
  `@File_list` 命名 `filedesc` + offset 0/120 命名 `flags`/`next` 后，
  `add_file(..., struct filedesc *head, struct filedesc *tail, ...)` 生效，
  C 产物 0 语法错误。
- `ctest -j 4`：51/53，两个既有失败不变。

### M4 值/变量/函数命名（第一版完成）

NotDec 提交内容：

- `naming::applyValueNames`：anchor 解析后只接受 `llvm_value`（指令/参数/全局/
  函数）；模块作用域与函数作用域分开查重，函数内重名加确定性后缀并告警；
  非法标识符/C 关键字直接拒绝。改名用 `llvm::Value::setName`。
- `naming::mergeReportJSON`：类型名和值名分两处产生但共用一个
  `names-applied.json`，后写的一方读回再追加；`main.cpp` 每次运行前删除旧报告，
  避免跨 run 累积。
- `Passes/SemanticNames.h` + `src/Passes/SemanticNames.cpp`：
  - `MaterializeHTypeResultPass` 提前物化 HTypeResult（类型名在改 IR 名字之前
    落地）；
  - `ApplyValueNamesPass` 在输出阶段、所有分析产物之后、llvm2c 之前改 IR 名字。
  - `DecompileConfig::build_passes` 在 C 输出分支按 `namesPath` 依次加入。

验证：

- 冒烟用例：`main::%bb2.i0`→`node`、`push::arg2`→`label`、`struct_77`→`item`
  同时生效；同一函数内两条 `v` 得到 `v`/`v_2` + warning；`--dump-htypes` 与
  `.c` 名字一致；C 产物 0 语法错误。
- fortune：`@File_list`→`file_list`（同时命名 `struct filedesc` + `flags`/
  `next`）、`@Fortfile`→`fortfile`、`get_fort::%fp.0`→`fp`，产物出现
  `struct filedesc *file_list`，0 语法错误；不存在的 `get_fort::arg0` 给出
  明确的 stale-anchor 诊断。
- `ctest -j 4`：51/53，两个既有失败不变。

### M5 交互工具联动（第一版完成）

工作区 `/sn640/notdec-interactive`（不在仓库内）：

- `fortune/Makefile` 增加 `catalog` 和 `decompile` 两个目标：前者导出类型目录
  并用新脚本 `scripts/type_catalog.py` 渲染紧凑文本视图；后者产出
  `out/list.c`、`out/names-applied.json`、`out/llvm2c-diag.json`，并跑
  `clang -fsyntax-only` 报 `syntax: ok/errors`。
- `fortune/semantic.json` 增加 `names` 键，随目录带一个 `names.json` 示例。
- `fortune/notes.md`、`README.md` 记录命名闭环、anchor 语义和已知限制。

同时修掉一个被 `-g` 暴露的崩溃：`writeValueCTypes` 在 demote SSA 之后遍历
`HTypeResult`，而结果里仍留着已被删除的 PHI/指令 → `toStableString` 解引用
悬空指针（SIGSEGV）。现在 `decompileModule` 在 IR 变换前记录所有值、变换后
`eraseValueTypesIf` 清掉"曾经在模块里、现在不在"的条目（lower/upper 都清），
并记一条 note。

验证：

- `make catalog` / `make decompile` 在 fortune 上退出码 0：
  `out/list.c` 160KB、`syntax: ok`、`llvm2c-diag.json` errors=0、
  `names-applied.json` 6 条 applied（`struct filedesc` + `flags`/`next` +
  `file_list`/`fortfile`/`fp`）。
- `ctest -j 4`：51/53（两个既有失败）；SysY 99 case 全部产出。

### 补充：剩余 abort 的处置

llvm2c 提交 `3ca937f`：

- `ExprBuilder::makeFallbackExpr`：标量/指针生成 0，其它类型返回 nullptr。
- 未知 ConstantExpr / 未知 Constant / 未处理值种类 / 未知一元 opcode /
  未知 cast opcode 都改成"兜底 + 诊断"，strict 下保留 abort。
- 剩余 `std::abort()` 只有三类：strict 门控、`LLVM_DEBUG` 调试期、环境/配置
  错误（workdir 创建失败、未知 structurer）。

### 最终验证（本轮结束状态）

- `cmake --build build --target all -j 8`：通过。
- `ctest --test-dir build -j 4`：51/53；`structuring-smoke`、
  `sailr-bench2-migration` 在 stash 掉全部 llvm2c 改动后同样失败（既有）。
- SysY 99 case：99 个 `.dec.c`，语法失败集合与基线一致（4 个既有匿名 struct）。
- fortune `make decompile`：`out/list.c` 160KB、`clang -fsyntax-only` 通过、
  `llvm2c-diag.json` errors=0 / degraded_functions=0、
  `names-applied.json` 6 条 applied。
- 20 行 `-O0` 冒烟用例：类型名/字段名/值名同时生效，0 语法错误。

M3 剩余：结构等价的多个 decl 目前只命名 anchor 命中的那一个。catalog 现在用
`layout_group`/`layout_twins` 标出重复布局（fortune 有 18 组，最大一组 28 个
decl），命名时给一条 warning 说明同布局的其它 decl 保持生成名。真正的去重属于
类型 lowering（TypeBuilder 的 requirement key 有意按身份建 decl），不在命名层做；
原计划里的 `merge_identical` 开关因此没有实现，改为显式暴露重复。

M2 剩余待办：

- `getFunctionType` 的 ABI 边界规则：IR 是 `ptr` 的参数/返回值不得打印成整数
  （当前 `printf` 首参打印成 `long`）。
- 字段宽度与恢复范围一致性：`convertStruct/convertUnion` 里字段类型的 clang
  大小必须等于 `FieldDecl::R.Size`，否则布局会漂移（实测
  `void*` 字段落在 4 字节 range 上）。
- `ClangTypeResult::tryHandlePtrAdd` 把索引当字节偏移处理，与 GEP 的结构化
  路径语义重叠，需要复核 `p + 8L` 这类结果是否应按字节解释。
- 匿名 IR 结构体（`struct (unnamed)`）在字段位置需要内联定义，SysY 4 个用例的
  既存语法错误属于这一类。
- `ClangTypeResult::tryHandlePtrAdd` 的字节偏移语义与 GEP 结构化路径的重叠
  需要单独复核（当前只修了 char* 转换）。
