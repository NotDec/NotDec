# 20261213-01 交互式类型恢复工作流脚手架建设与简单 Bug 修复规划

## 用户原始 prompt

> 模仿bin2llvm那边的工作流：external/NotDec-bin2llvm/workflow，把几个文件都模仿过来吧，在我们主项目也创建对应的类似的工作流workflow文件夹，另外也模仿那边的worktree处理脚本，也创建一个被gitignore的worktrees文件夹。同理，让Reviewer确定，如果是简单的bug，就可以直接修复合并，但是如果涉及到任何算法变动，或者分析步骤的增减，就需要明确和用户讨论确定。
>
> 上面这个任务不要交给dsh去做，任何非log/的文档都不能交给dsh。做完之后再根据这次暴露的问题，和可以加速AGENT工作流的值得做的功能，从简单到难，作为Reviewer去拆分任务分配给dsh处理。

---

## 一、主项目工作流基础设施（已完成，由主 Agent 亲自完成，未委派 `dsh`）

1. `.gitignore` 新增 `worktrees/`、`LOCK`、`MERGE-LOCK`、`*.lock`，并创建 `worktrees/` 目录。
2. 新建 `scripts/get-worktree.sh`（适配主仓库默认基底分支 `v2`、`worktrees/NotDec<N>` 池槽位、`llvm-22.1.0.obj` 软链复用、以及零网络本地 submodule worktree 挂载/重置）。
3. 新建 `workflow/` 四份规范文档：`workflow/DSH-AGENT.md`、`workflow/AGY-AGENT.md`、`workflow/Dispatcher.md`、`workflow/Reviewer.md`（明确规定：非 `logs/` 文档绝不交给 `dsh`；简单 Bug/工具脚本由 Reviewer 审后合并；涉及算法变动或分析步骤增减必须与用户讨论确认）。

---

## 二、问题定性与从简单到难的任务拆分（Reviewer 审定）

基于上一轮 `bench2-large/fortune` 盲测（`runs/20261212-fortune-skill-trial`）的 53 步轨迹分析与源码对照，将发现的问题按“是否涉及算法变动或分析步骤增减”划分为两大类：

### A. 可直接委派 `dsh` 实现并审计验收（不涉及算法变动与分析步骤增减，从简单到难）

1. **工单 T1（简单 · 工具脚本）：`verify_tr_config.py`**
   - **归属**：`/sn640/NotDec-typerec-bench/scripts/verify_tr_config.py`
   - **目标**：对标 bin2llvm 的 `verify_agent_hints.py`，为交互式类型恢复 Agent 提供一键重跑与基线对比反馈。输入 `semantic.json`、输入 IR（如 `staged-input.ll`）、基线目录（`auto/`）与输出目录，自动完成：
     1. 校验 `semantic.json` 及引用的 `merge-list.json`/`names.json` 合法性（版本、键白名单、重复成员等）；
     2. 按 `SKILL.md` 规范调用 `notdec`（`list` 模式下不传 `--emit-merge-list`）与 LLVM 22 `clang -fsyntax-only`；
     3. 输出紧凑单屏对比摘要：`notdec_exit`、`catalog_decls (structs/unions)`、`layout_groups`、`c_decls (structs/unions)`、`pndiff_warns`、`names_applied/diag`、`clang_errors`、`lossy_lowering_warns`（相对基线的 `old->new` delta），以及受影响函数的签名变化列表与未匹配/错误诊断摘录。
   - **验收**：在 `bench2-large/fortune` 的 `20261212-fortune-skill-trial/config/semantic.json`（及 `auto` 基线）上实测退出码 0，指标与人工统计一致，且对非法配置返回非 0 并打印清晰错误。

2. **工单 T2（中等 · 工具脚本）：`tr_evidence.py`**
   - **归属**：`/sn640/NotDec-typerec-bench/scripts/tr_evidence.py`
   - **目标**：对标 bin2llvm 的 `agent_evidence.py`，从 `auto/` 基线产物（`type-catalog.json`、`merge-list.auto.json`、`SelectableValues.txt`、`out.c`、`staged-input.ll`、`PNDiffWarn.txt`、`metrics.json`）预生成紧凑 `evidence.md`，大幅减少 Agent 前 20+ 步手写脚本解析产物的时间：
     1. 基线指标与 `PNDiffWarn` 摘要；
     2. 所有 `anchors` 非空的 decl 汇总表（id、name、kind、size、字段偏移列表、`layout_group`），并对每个 anchor 结合 IR 指令自动标注角色分类（`base` / `offset-add` / `ram-ptr` / `stack-slot` / `arg` / `ret`）；
     3. `merge-list.auto.json` 各组摘要（组 id、成员数、涉及函数与代表 anchor）；
     4. 跨函数调用点/全局变量上“同位宽但尚未合并”的候选 pair 摘要；
     5. 可选 `--binary <stripped-binary>`：从冻结 IR 中提取常量 RAM 地址（如 `inttoptr (i64 25120 to ptr)` 或 `uconstant`），用 `objdump`/`readelf` 解析对应 `.rodata` C 字符串附表（帮助 Agent 识别格式串/路径后缀等语义）。
   - **验收**：在 `bench2-large/fortune` 的 `auto/` 基线（含/不含 `--binary /sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune`）上运行退出码 0，产出结构清晰、体积适中的 `evidence.md`。

3. **工单 T3（简单 Bug · C++，`external/NotDec-llvm2c`）：修复 `lowerSetLikeType` 同位宽交集类型 tie-breaking 缺陷**
   - **根因**：`external/NotDec-llvm2c/lib/notdec-llvm2c/TypeManager.cpp` 的 `lowerSetLikeType()` 在多个具体类型（如 `u64 & struct struct_4452*`）之间选择时只比较 `estimateTypeWidthBits()`（严格 `>`），同为 64-bit 时直接保留排在前面的 `u64` 而丢弃 `struct*`，导致 `fortune` Round 3 合并 `malloc(128)` 后 6 个核心函数全部退化为 `unsigned long`。
   - **定性**：纯 `llvm2c` 后端降级 tie-breaking Bug，**不改动类型推理算法、不改变 `ValueTypes.txt`、不增减分析步骤**。
   - **修复原则**：同位宽具体类型竞争时引入语义信息量优先级（指向 struct/union 的指针 > 其他指针 / 函数指针 > 结构体/联合体 > 浮点 > 整数），保留既有“宽位宽优先”规则与 lossy warning，并补充单元测试。
   - **验收**：`NotDec-llvm2c` 及 `notdec` 构建通过、相关单测与 `notdec.type_recovery.*` / `structuring-source-cases` 通过；在 `fortune` 的 `ablateA-malloc-only` 场景下复测，确认 6 个核心函数不再退化为 `unsigned long` 且 `ValueTypes.txt` 与改动前逐字节一致。

### B. 涉及算法变动或分析步骤增减（本轮暂不派发 `dsh`，待与用户讨论确认）

- **D1（算法/Pass 变动）**：16 字节常量零写（`store i128 0` / SSE 零初始化）在 pre-TR 或约束生成阶段的降级/拆分处理，避免清零操作污染 `FILEDESC` 布局并催生 `union_*`。
- **D2（接口/Schema 变动）**：`NameBindings` 支持嵌套字段路径命名（如 `"64.4"`）与 padding 槽位切分命名。
- **D3（核心算法变动）**：`SimpleType` 节点上下界退化为固定类型（pin）并双向传递检查冲突。

---

## 实现日志

### 2026-12-13：T1 + T2 + T3 实现与 Reviewer 二次审计

1. **T1（已完成并独立复核）**：
   - 文件：`/sn640/NotDec-typerec-bench/scripts/verify_tr_config.py`（968 行，由 `dsh` 实现，未修改任何文档或源码）。
   - 验证：`python3 -m py_compile` 退出 0；在 `bench2-large/fortune`（`runs/20261212-fortune-skill-trial/config/semantic.json` vs `runs/20261212-fortune-interactive-r1/.../auto`）实测：
     `notdec_exit=0 wall=1.016s catalog=75->68 (51s/17u) layout_groups=3->2 c_decls=49->40 (25s/15u) pndiff=0->0 names=41/0 clang_errors=8->8 lossy_lowering=33->33`，并完整输出 10 条函数签名变化。

2. **T2（已完成并独立复核）**：
   - 文件：`/sn640/NotDec-typerec-bench/scripts/tr_evidence.py`（1026 行，由 `dsh` 实现，未修改任何文档或源码）。
   - 验证：`python3 -m py_compile` 退出 0；在 `bench2-large/fortune` `auto` 基线 + `--binary /sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune` 实测退出 0，生成 235 行（22 KB）紧凑 `evidence.md`：包含 24 个锚定 decl 的 93 个 anchor 角色分类（`arg`/`ret`/`stack-slot`/`ram-ptr`/`offset-add`/`load-base`/`malloc-base`/`base`）、13 个 auto merge group 摘要、59 个未合并跨函数调用候选（12 个锚定 struct/union）、以及 `.rodata` 反查出的 55 条字符串（含 `"UTF-8..%s"`、`"fp->read_tbl"` 等）。

3. **T3（已完成、审计通过并合入 `external/NotDec-llvm2c` `main` `5c63288`）**：
   - **新发现的上游简单 Bug**：`dsh` 排查时发现 `external/binarysub` 中 `PointerType` 构造把 `(PointerSize, IsConst)` 传反给了 `SimpleType(K, Canon, IsConst, BitSize)`，导致 `PointerType::getBitSize()` 实际存的是 `isConst`（0/1）而非 64。可作为后续简单 Bug 工单（T4）在 `external/binarysub` 修复。
   - **本次改动（`external/NotDec-llvm2c`）**：
     - `lib/notdec-llvm2c/TypeManager.cpp`（第 306-491、805-834 行）：`estimateTypeWidthBits` 对 `ast::PointerType` 统一使用目标指针宽度 `Ctx.getTypeSize(Ctx.VoidPtrTy)`；新增 `isRecordOrUnionType` 与 `getSetLoweringRank`，在 `lowerSetLikeType` 中保持“更宽优先”的主规则，同位宽（或均未知）时按语义信息量排序（指向 struct/union 的指针 100 > 非 `void*` 指针/聚合/函数 80 > `void*` 60 > 浮点 40 > 整数/Top/Bottom 10）。
     - `test/type_manager_set_lowering_test.cpp`（新增 171 行）与 `test/CMakeLists.txt`（+11 行）：覆盖 12 项集合降级用例（含双顺序 `{u64, struct Foo*}`、DualPointer、`void*`、`{u32, u64}`、浮点 vs 整数）。
   - **验证**：
     - `worktrees/NotDec1`：`ctest -R 'phi-demote|type-manager|notdec\.type_recovery\.|structuring-source-cases'` **8/8 passed**；
     - `fortune` 合并 `malloc(128)`（`FUN_3470::%bb.bb_3730.i2`）复现：`FUN_32e0/FUN_4750/FUN_49e0/FUN_4d20/FUN_4db0/FUN_5040` 六个核心函数首参全部从 `unsigned long` 修复为 `struct ... *`，`lossy lowering ... struct ...* to u64` 从 22 条降至 **0 条**，且 `work/ValueTypes.txt` 与 `ValueHTypes.txt` 与改动前逐字节一致。
   - **合流**：已在 `external/NotDec-llvm2c` 提交并 fast-forward 到 `main`（`5c63288`），释放 `worktrees/NotDec1` 并更新主仓库 `build/bin/notdec`。

4. **T4（已完成、审计通过并合入 `external/binarysub` `main` `915c97d`）**：
   - 改动：`external/binarysub/include/binarysub/HType.h:449`（`PointerType` 构造 `SimpleType(TK_Pointer, Canon, IsConst, PointerSize)` 修正参数传反）、`external/binarysub/src/binarysub-test.cpp`（+34 行，`test_pointer_type_bitsize_and_const` 验证 64/32 位宽与 `isConst()`）。
   - 验证：`external/binarysub` 全部单测通过（`All tests passed!`，A/B 确认未修前在 `getBitSize() == 64` 处 abort）；NotDec 关联 `ctest -R 'ConstraintsGenerator|TypeBuilder|phi-demote|notdec\.type_recovery\.'` **13/13 passed**（2.29s）。

5. **D1（经用户确认方案 A 后由 `dsh` 实现、审计通过并快进合入 `v2` `677ca83b`）**：
   - 改动：新增 `include/notdec/Passes/WideConstStoreToMemsetPass.h`、`src/Passes/WideConstStoreToMemsetPass.cpp`（155 行）；在 `src/CMakeLists.txt` 与 `src/Passes/PassManager.cpp` 注册并挂载到 `add_type_recovery_passes`（`SplitFreePhi && !FrozenTRInputIRForCurrentPipeline`，跳过 EVM 与 `--frozen-tr-input-ir`）；新增 `test/wide-const-store-to-memset/WideConstStoreToMemsetPassTest.cpp`（6 个单测）。
   - 验证：`worktrees/NotDec1` `ctest` **12/12 passed**；`fortune` `auto` 基线：`catalog_decls` 75→66、`catalog_unions` 18→13、`c_unions` 17→12，`FUN_3470` 4 处 `*(__int128 *)... = 0;` 改写为 `memset(..., 0, 16)`；`--frozen-tr-input-ir` 复跑保持原样。

6. **D2（经用户确认后由 `dsh` 实现、审计通过并快进合入 `v2`）**：
   - 改动：`include/notdec/TypeRecovery/NameBindings.h`（+31/-1，`FieldNameBinding::PathSegment`、`parseFieldPath`、`fieldBindingPathText`）、`src/TypeRecovery/NameBindings.cpp`（+322/-32，点分嵌套路径解析、`resolveFieldPath` 支持 struct 直下 / union 唯一分支自动匹配 / `offset[branchIdx].sub` 显式消歧、精确匹配 padding 起点重命名并置 `isPadding=false`）；新增 `test/NameBindingsTest.cpp`（10 个单测）。
   - 验证：`worktrees/NotDec2` `ctest` **16/16 passed**；`fortune` 实测新增 `"64.4"/"64.8"/"64.12"/"104"` 后 `names-applied.json` 为 **45 applied / 0 diagnostics**，`out.c` 中 `num_str`/`max_length`/`min_length`/`parent` 全部生效。

7. **D3**：按用户要求暂缓。
