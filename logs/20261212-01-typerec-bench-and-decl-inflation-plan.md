# NotDec-typerec-bench 规划与结构体/Union 数量收敛分析

## 用户原始 prompt

> commit一下吧。
>
> 接下来，阅读Interactive.md，基于/sn640/NotDec-bin2llvm-Bench/PROGRESS.md里面提到的fortune这个case，目前需要尝试当前的交互式接口，让类型更加准确。考虑创建一个文件夹/sn640/NotDec-typerec-bench，然后在里面再怎么合理安排一下内层目录结构（并记录在里面的README.md），未来把这个文件夹用于，基于bin2llvm成功完成恢复的IR作为输入，去做类型恢复，模仿/sn640/NotDec-bin2llvm-Bench的PROGRESS.md结构记录恢复情况。
>
> 当前是新的开发环境，如果缺失了任何环境或者工具，就安装一下吧。如果有什么确实值得迁移的东西，或者安装不了的，或者需要确定的事情，可以停下来告诉我，我去处理或迁移过来。
>
> 其次，思考，按照当前合并的思路，如果合并得够多，最终生成的点 C 文件中的结构体数量是不是会变得越来越少？主要是怕最后一段转类型的地方还是有问题，比如可能每个值独立求解了，或者上界和下界独立求解了。这样即使类型合并得够多，也会使得结构体/union类型数量还是太多。
>
> 只需要分析问题并规划，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。参考/sn640/NotDec/external/NotDec-bin2llvm/workflow/DSH-AGENT.md了解dsh的用法。安装缺失的包或者工具也交由dsh去做，但是如果是这种简单任务，就不写规划文件。

---

## 一、现状盘点

1. **已有基础设施**：
   - `/sn640/NotDec-bin2llvm-Bench`：已完成 428/428 coreutils (`gcc13 × {O0,O2,O3,Os}`) 和 pinned case `bench2-large/fortune`（`runs/20261209-bench2large-fortune-6134bc2/cases/bench2-large/fortune/out.ll`，301 KB，12 个函数定义，`reads_total=0`，LLVM 22 verify OK）的 lifting。
   - `/sn640/notdec-interactive`：此前在**源码编译 IR**（`truth.ll` → strip 后 `input.ll`）上验证过交互式流程（`semantic.json`、`merge-list.json`、`names.json`、`--emit-type-catalog`、`--filter-unused-definitions`、`overlay.py`、`type_catalog.py` 等脚本）。
   - 缺口：尚无专门面向**真实 bin2llvm 提升产物 IR** 的类型恢复基准工作区，也尚未在 `NotDec-bin2llvm-Bench` 的 `fortune` IR 上走通交互式类型恢复与 C 代码反编译闭环。

2. **新迁移环境核查**：
   - `dsh`（`0.3.0-alpha.1`）、`jq`、`ninja`、`cmake`、`python3`、LLVM 22（含 `/sn640/NotDec/llvm-22.1.0.obj/bin/{llvm-as,opt,clang}`）均已就绪，`dsh --profile headless` 预检通过。
   - 缺失运行库/工具：`libtbb.so.12`（导致 `/sn640/NotDec/build/bin/notdec` 无法启动）、系统 `clang`、`g++-14`（`external/binarysub` 默认构建编译器）；已按简单任务交由 `dsh` 安装。
   - Git 全局 `user.name` / `user.email` 尚未配置（需确认或设置）。

---

## 二、问题分析：合并得够多时，C 文件中的结构体/Union 数量会不会越来越少？

### 结论

**不会单纯因为“合并得够多”就持续单调减少。** 目前同时存在两个层面的问题：
1. **合并策略层面**：合理合并（同源结构体指针沿调用/返回/全局槽合并）能消除碎片化、减少结构体数量；但**过合并**（把不同布局或不同指针层次的值并到一起）会产生大量字段偏移重叠，反而触发 `TypeBuilder` 生成海量 `union_*` 与 `Us_*` 面板结构体（此前在源码 IR `fortune` 上已有实测反例）。
2. **最后一段 `UType → HType → C` 转换层（你的核心担忧成立）**：即使上游合并完全合理，当前 lowering 与输出链路仍存在四个放大乘数，导致 `.c` 中的 `struct`/`union` 数量显著高于真实独立布局数：

| 放大乘数 | 现状机制 | 是否“每个值独立求解 / 上下界独立求解”？ | 影响与应对方向 |
| :--- | :--- | :--- | :--- |
| **1. 极性与裁剪进入 decl 身份，且无同布局去重** | `genTypes()` 对同一变量的 `PolarVar{var, true}`（lower）与 `PolarVar{var, false}`（upper）分别求解并物化；`TypeBuilder` 的 `RecordDeclByRequirement` 键包含 `(UType, 极性, 裁剪范围)`，且 `TypeBuilder` 按 SCC 独立创建，跨 SCC 不共享。 | **不是**“每个值独立求解”（同 SCC 内合并到同一代表元的值共享 `PolarVar` 与 `UTypePtr`），但**确实是上下界独立求解**，且不同裁剪/跨 SCC 会各自新建 `RecordDecl`。 | 此前源码 IR `fortune` 审计：215 个 HType decl 实际仅 32 种独立布局。长期需在 HType lowering/normalize 层增加安全的结构同构去重（含递归环）。 |
| **2. Union 面板（`Us_*`）与 `union_*` 无缓存** | `TypeBuilder` 构造多字段 union 面板时传 `T=nullptr` 绕过 `RecordDeclByRequirement`，构造 union 时直接 `UnionDecl::Create`，两者每次转换都新建。 | 与上下界叠加后，同一重叠区域在不同视图下被反复复制。 | 此前规划（`logs/20261124-01` 方案 C）预估仅此项可把 `fortune` 的 215 decl 降到 ~150（裁剪后 C 从 89 降到 ~60），且**不改变 `ValueTypes.txt` 求解结果**。 |
| **3. 上下界全量物化进共享 `HTypeContext`** | `genTypes()` 先把所有值的 lower 转换完，再把所有值的 upper 转换完，全部写入同一个 `HCtx`。 | 下游 `llvm2c` 对每个值只取协变或逆变其中一侧，另一侧在 C 中实际无引用。 | 需配合乘数 4 的输出裁剪，或延迟/按需物化未用极性。 |
| **4. C 输出默认打印全量上下文** | `notdec-llvm2c` 已有 `--filter-unused-definitions`（`ASTManager` 的 `TypeRefCollector`），但默认关闭。 | 不开该开关时，未被引用的上下界与中间 decl 全部落盘到 `.c`。 | 在 bench 工作流中默认开启 `--filter-unused-definitions`（同时 `type-catalog.json` 仍保留完整上下文供审计与命名）。 |

---

## 三、`/sn640/NotDec-typerec-bench` 目录结构设计

模仿 `/sn640/NotDec-bin2llvm-Bench`（输入/配置/快照/归档运行分离 + 根 `PROGRESS.md`），同时吸收 `/sn640/notdec-interactive`（每 case 的交互式语义工程化配置），设计如下：

```text
/sn640/NotDec-typerec-bench/
├── README.md                              # 目录规范、工具路径、常用命令、指标口径与与 bin2llvm-Bench 衔接方式
├── PROGRESS.md                            # 模仿 bin2llvm-Bench 的总览进度表（双值：自动基线 / 交互式覆盖后）
├── configs/
│   └── default-tr.json                    # 默认 notdec 类型恢复与 llvm2c 参数配置
├── inputs/                                # 从 NotDec-bin2llvm-Bench 导入并冻结的 IR（只读，按 suite 组织）
│   ├── bench2-large/
│   │   ├── manifest.tsv                   # case_id, suite, name, source_run, source_ir_path, sha256, funcs, reads
│   │   └── fortune/
│   │       └── input.ll                   # 来自 NotDec-bin2llvm-Bench 的已验证 0-read out.ll
│   └── coreutils/                         # 预留：后续导入 gcc13/{O0,O2,O3,Os}/<name>/input.ll
│       └── manifest.tsv
├── interactive/                           # 每个 case 的“源码级”交互式语义配置（长期维护、可纳入版本控制）
│   └── bench2-large/
│       └── fortune/
│           ├── semantic.json              # 入口 JSON（引用 merges / names / poly / pndiff / summary / signature）
│           ├── merge-list.json            # 可编辑合并列表（由 auto 导出初始化，逐步精炼）
│           ├── names.json                 # 结构体/字段/变量/函数命名
│           ├── pndiff-policy.json         # （可选）PNDiff 指针/数值标注
│           ├── poly-funcs.json            # （可选）多态函数标注
│           └── notes.md                   # 逐轮迭代笔记（记录每轮改动与指标变化）
├── scripts/
│   ├── import_from_bin2llvm_bench.py      # 从 NotDec-bin2llvm-Bench 导入指定 case 的 0-read IR 并校验 sha256/LLVM22
│   ├── run_tr_case.py                     # 运行单 case：auto 基线 / list 交互式重跑 / catalog / decompile(含 clang 语法校验)
│   ├── summarize_run.py                   # 汇总单个 run_id 下的指标（decl/struct/union/layout_group/pndiff_warn/syntax_ok）
│   └── update_progress.py                 # 由 runs/latest 汇总自动刷新根 PROGRESS.md
└── runs/
    ├── latest -> <run_id>
    └── <run_id>/                          # 每次批量或单 case 运行独立归档
        ├── run_meta.json
        ├── summary.tsv
        ├── summary.md
        └── cases/<suite>/<case>/          # 如 cases/bench2-large/fortune/
            ├── auto/                      # 自动模式基线产物（workdir, merge-list.auto.json, type-catalog.json, out.c, metrics.json）
            ├── interactive/               # 应用 interactive/<suite>/<case>/semantic.json 后的产物与 metrics.json
            └── diff/                      # auto vs interactive 对比（ValueTypes diff, decl/layout 变化, PNDiff 告警变化）
```

### `PROGRESS.md` 指标口径（模仿 `NotDec-bin2llvm-Bench/PROGRESS.md`）

- 采用**双值格子**：`自动基线 / 交互式覆盖后`。
- 核心观测列：
  - `TR Status`（OK / FAIL）与耗时；
  - `PNDiff Warn`（基线 / 交互式，衡量未决指针/整数告警收敛）；
  - `Catalog Decls (Layouts)`（完整上下文 `struct+union` 数及独立 `layout_group` 数）；
  - `C Decls`（`--filter-unused-definitions` 后 `.c` 中实际打印的 `struct+union` 数）；
  - `C Syntax`（LLVM 22 `clang -fsyntax-only` 通过情况）；
  - `Named`（已命名结构体/字段/函数进度，对应 `names-applied.json`）。

---

## 四、分解后的 `dsh` 执行工单规划

以下工单按依赖顺序拆分；每个工单遵循 `external/NotDec-bin2llvm/workflow/DSH-AGENT.md` 规范，单工单单目标、明确文件边界、由编排者二次审计后验收提交。

### 工单 T1：初始化 `/sn640/NotDec-typerec-bench` 骨架与 `fortune` 导入脚本
- **目标**：创建 `/sn640/NotDec-typerec-bench` 目录结构、编写 `README.md`、`configs/default-tr.json`、`scripts/import_from_bin2llvm_bench.py`，并将 `NotDec-bin2llvm-Bench` 中的 `bench2-large/fortune`（`runs/20261209-bench2large-fortune-6134bc2/cases/bench2-large/fortune/out.ll`）导入到 `inputs/bench2-large/fortune/input.ll` 且通过 LLVM 22 `opt -passes=verify`。
- **范围**：仅创建/修改 `/sn640/NotDec-typerec-bench/` 下文件；不修改 `/sn640/NotDec` 或 `/sn640/NotDec-bin2llvm-Bench`。
- **验收**：`inputs/bench2-large/fortune/manifest.tsv` 与 `input.ll` 存在，sha256 校验通过，LLVM 22 `llvm-as`/`opt -passes=verify` 退出 0。

### 工单 T2：实现 `run_tr_case.py`、`summarize_run.py`、`update_progress.py` 并跑通 `fortune` 自动模式基线
- **目标**：实现单 case 运行脚本（支持 `auto` 基线、`interactive` 列表模式、`--emit-type-catalog`、`--filter-unused-definitions` 反编译、LLVM 22 `clang -fsyntax-only` 校验与结构化 `metrics.json` 采集）、汇总脚本和 `PROGRESS.md` 生成脚本；在 `bench2-large/fortune` 上完成首轮 `auto` 基线运行并生成初始 `PROGRESS.md`。
- **范围**：仅修改 `/sn640/NotDec-typerec-bench/`（可复用 `/sn640/notdec-interactive/scripts/type_catalog.py` 等逻辑或以脚本调用，不改动 `/sn640/notdec-interactive`）。
- **验收**：首轮 `runs/<run_id>/cases/bench2-large/fortune/auto/` 生成完整产物（`ValueTypes.txt`、`ValueHTypes.txt`、`PNDiffWarn.txt`、`merge-list.auto.json`、`type-catalog.json`、`out.c`、`metrics.json`），`PROGRESS.md` 正确渲染基线指标。

### 工单 T3：基于 `fortune` 基线产物做首轮交互式语义精炼（`interactive/bench2-large/fortune/`）
- **目标**：审计 T2 产出的 `PNDiffWarn.txt`、`merge-list.auto.json`、`type-catalog.json` 与 `out.c`，初始化并迭代 `interactive/bench2-large/fortune/{semantic.json,merge-list.json,names.json,notes.md}`（以及按需补充 `pndiff-policy.json` / `poly-funcs.json`），重跑 `interactive` 模式验证类型精度、PNDiff 告警与结构体/命名改善，刷新 `PROGRESS.md`。
- **范围**：仅修改 `/sn640/NotDec-typerec-bench/`。
- **验收**：`interactive` 模式运行成功，`names-applied.json` 零未匹配错误（或逐条记录原因），`out.c` 通过 `clang -fsyntax-only`，`PROGRESS.md` 更新双值对比，`notes.md` 记录完整轮次分析。

### 工单 T4（可选/待确认）：落地 `external/binarysub` 合成 decl 缓存（乘数 2 修复）
- **前置确认**：需用户确认沿用 `logs/20261124-01-struct-decl-inflation-plan.md` 方案 C 的缓存键口径：`(ElementScopeDepth == 0, IsCovariant, ValidRange, 排序后的 (区间, HType*) 列表)`。
- **目标**：在 `external/binarysub` 的 `TypeBuilder` 中对 `craftStruct(..., T=nullptr)` union 面板与 `UnionDecl` 增加 per-builder 结构去重缓存，并在 `NotDec` 侧重新构建验证。
- **范围**：仅修改 `external/binarysub/include/binarysub/TypeBuilder.h` 与 `external/binarysub/src/TypeBuilder.cpp`（及必要单测）。
- **验收**：
  1. `binarysub` 自身单测通过；
  2. `fortune`（bin2llvm IR 与源码 IR）的 `ValueTypes.txt` 改动前后**逐字节一致**（只动物化，不动求解）；
  3. `type-catalog.json` 与 `out.c` 中的 `Us_*` / `union_*` 数量显著下降，`clang -fsyntax-only` 通过；
  4. 按 `AGENTS.md` 规范先在 `external/binarysub` 提交再更新顶层指针。

### 工单 T5（后续阶段，不与 T1-T4 混做）：同布局 `RecordDecl` 去重与跨 SCC 复用（乘数 1 修复）
- **目标**：在 T3/T4 拿到 bin2llvm `fortune` 的实测 `catalog decls` vs `layout_group` 数据后，再专门设计 `RecordDecl` 级同构去重（处理上下界与跨 SCC 重复、递归环 bisimulation 以及对 `NameBindings` anchor 的影响），单独成案实施。

---

## 五、待确认项与风险

1. **环境与迁移**：待正在后台执行的 `dsh` 包安装任务完成后确认 `libtbb12`、`clang`、`g++-14` 状态；若 `g++-14` 无法从默认源安装，需决定是否改用系统 `g++-13` 或由用户提供源/包。
2. **Git 身份**：当前新环境未设置全局 `git config user.name` / `user.email`，建议确认是否设为 `am009 <warrenwjk@gmail.com>`。
3. **T4 是否纳入本轮执行**：请确认是先跑通 T1 → T2 → T3（先在真实 bin2llvm `fortune` 上看基线和交互式效果与实际膨胀比例），还是同步安排 T4（`binarysub` 合成 decl 缓存）。

---

## 实现日志

### 2026-12-12：环境依赖补齐 + T1 + T2 + P1（`external/binarysub` 合成 decl 缓存）

1. **环境依赖补齐（`dsh` 简单任务）**：
   - 安装 `libtbb12`、`libtbb-dev`、`clang` (`18.1.3`)、`g++-14` (`14.2.0`)；`/sn640/NotDec/build/bin/notdec --help` 退出码 0。
   - 全局 `git config user.name/user.email` 设为 `am009 <warrenwjk@gmail.com>`。
2. **T1（已完成并独立复核）**：
   - 在 `/sn640/NotDec-typerec-bench` 创建目录骨架、`README.md`、`configs/default-tr.json`、`scripts/import_from_bin2llvm_bench.py`，导入 `bench2-large/fortune`（源 run `20261209-bench2large-fortune-6134bc2`，12 函数、0 reads、sha256 `7aa07c41d556…` 一致，LLVM 22 `opt -passes=verify` 退出码 0）。
3. **T2（已完成并独立复核）**：
   - 在 `/sn640/NotDec-typerec-bench/scripts/` 实现 `run_tr_case.py`、`summarize_run.py`、`update_progress.py`，跑通 `bench2-large/fortune` 首轮 `auto` 基线（`runs/20261212-fortune-baseline`，`runs/latest` 已指向）并生成根 `PROGRESS.md`。
   - 基线数据：`tr_ok=true`（1.781s），`pndiff_warns=0`，`catalog_decls=101`（70 struct + 31 union），`layout_groups=17`，`merge_groups=13`（114 members），`c_decls=101`（70/31），`c_syntax_ok=false`（8 条 `char *` 二元运算错误）。
   - 暴露两处上游问题：① bin2llvm `out.ll` 缺少 `target triple` 导致 `PassManager.cpp:342` 落入 `Other`（脚本通过 `staged-input.ll` 临时补 `x86_64-unknown-linux-gnu`）；② `--filter-unused-definitions` 在 `ASTManager.cpp:112` `TypeRefCollector::processType` 触发 `Assertion 'false && "Unhandled Type!"'`（脚本记录 `notdec-filter-attempt.log` 并回退）。
4. **P1（`external/binarysub` 合成 decl 缓存，已提交 `023df18`）**：
   - 改动：`external/binarysub/include/binarysub/TypeBuilder.h`（`SyntheticDeclEntryKey`、`SyntheticRecordDecls`、`SyntheticUnionDecls`）、`external/binarysub/src/TypeBuilder.cpp`（`craftStruct` `T==nullptr && ElementScopeDepth==0` 路径与 `UnionDecl` 构造路径按 `(IsCovariant, [ValidRange,] 排序后 (Range, HType*))` 复用）、`external/binarysub/src/binarysub-test.cpp`（新增 `test_typebuilder_synthetic_decl_cache`）。
   - 验证：`CXX=g++-14 CC=gcc-14 ./build.sh` exit 0，`./build/binarysub` 50/50 全部通过（含新增单测，且反向验证未实现前失败）。
5. **P2（按需单极性 HType 物化）**：
   - 改动：`src/TypeRecovery/mlsub/MLsubGenTypes.cpp`（`genTypes()` 保留双侧 `bulkSimplifyDetailed` 求解以维持 `ValueTypes.txt`/`VarOrigins.txt` 不变，新增 `NOTDEC_MATERIALIZE_BOTH_BOUNDS=1` 开关；默认只将最终被消费的一侧送入 `TypeBuilder::convert()`，未物化侧留 `nullptr` 占位，lower 为 `UBot` 时保留 bottom 单例以维持 `getDefaultValueType` 的 bottom→upper 回退）；`src/TypeRecovery/mlsub/MLsubRecovery.cpp`（修复跨 SCC 合并时 `nullptr` 占位遮蔽真实类型及 callee blanket contra 覆盖 level-0 lower 条目的两处既有交互）；同步 47 个 `test/type-recovery/{sysy,llvm-ir,evm}/expected/tr-level-2/*.htypes` golden。
   - `fortune` 三组实测对照（`ValueTypes.txt` 与 `VarOrigins.txt` 均逐字节一致，`diff` 退出码 0）：
     - Baseline（`20261212-fortune-baseline`）：`catalog_decls=101`（70 struct / 31 union），`layout_groups=17`；
     - P1-only（`20261212-fortune-p1only`，`NOTDEC_MATERIALIZE_BOTH_BOUNDS=1`）：`catalog_decls=77`（59 struct / 18 union），`layout_groups=5`（−24 decls，−13 unions，−12 layout_groups）；
     - P1+P2（`20261212-fortune-p1p2`，默认）：`catalog_decls=75`（57 struct / 18 union），`layout_groups=3`（再 −2 structs，−2 layout_groups）。
   - 验证：`cmake --build build --target notdec ConstraintsGeneratorTest TypeBuilderTest phi-demote-test` 退出码 0；44 项类型恢复/EVM/phi-demote ctest 全部通过；`NOTDEC_MATERIALIZE_BOTH_BOUNDS=1` 下旧 golden 全部通过。
6. **`TypeRefCollector::processType` 修复（`external/NotDec-llvm2c`）**：
   - 根因：`fortune` 真实 bin2llvm IR 触发 `clang::BitIntType`（`unsigned _BitInt(56)`），原 `TypeRefCollector::processType` 未处理而落入 `assert(false && "Unhandled Type!")`。
   - 改动：`external/NotDec-llvm2c/lib/notdec-llvm2c/ASTManager.cpp`（`+79/-1`）补齐 `BitIntType`、`EnumType`、`VectorType`/`ComplexType`/`AtomicType`/`ParenType`/`AdjustedType`/`AttributedType` 等 Clang 22 合法类型分支及糖衣兜底。
   - 验证：`cmake --build build --target notdec` 退出码 0；`notdec.type_recovery.*` 4/4 与 `structuring-source-cases` 通过；`fortune` 在 `--filter-unused-definitions` 下一次通过（`runs/20261212-fortune-filtered`，`filter_fallback_used=false`，`filter_unused_effective=true`，wall `0.966s`），**`C Decls` 从 75 降至 49（32 struct + 17 union，−34.7%；相较基线 101 降幅 −51.5%）**，`clang` 语法错误保持 8/44 无新增，`ValueTypes.txt` 与 baseline 逐字节一致。
7. **T3（`fortune` 首轮黑盒交互式精炼，已完成并独立复核）**：
   - 在 `/sn640/NotDec-typerec-bench/interactive/bench2-large/fortune/` 建立 `semantic.json`、`merge-list.json`（10 组 / 123 members，合并 120B `FILEDESC` 多视图 `g0`）、`names.json`（29 条绑定：`struct filedesc` + 9 字段 + 11 函数 + 8 形参）、`notes.md`，并修复 `scripts/run_tr_case.py` 在 list 模式下误传 `--emit-merge-list` 的脚本缺陷。
   - 双模式运行（`runs/20261212-fortune-interactive-r1`，`runs/latest` 已更新，根 `PROGRESS.md` 已刷新）：
     - `auto`：`catalog_decls=75`（57/18，3 重复 layout_group），`C Decls=49`（32/17）；
     - `interactive`：**`catalog_decls=67`（50/17，仅剩 2 个 1 字段重复 layout_group），`C Decls=42`（27/15，相较最初基线 101 累计降幅 −58.4%）**，`names-applied`: **29 applied / 0 diagnostics**，`clang` 错误保持 8 无新增。
   - 下一步：派发 P3a（将 `TypeBuilder` 提升到 `MLsubRecovery::solveAndLowerTypes()` 模块级共享，消除跨 SCC 重复 `RecordDecl` / 合成 decl，不做“巧合字节布局”去重）。
8. **P3a（模块级共享 `TypeBuilder`，已完成并独立复核）**：
   - 改动：`include/notdec/TypeRecovery/mlsub/ConstraintsGenerator.h`（`genTypes()` 增加可选 `TypeBuilder *SharedTB = nullptr`）、`src/TypeRecovery/mlsub/MLsubGenTypes.cpp`（传入 `SharedTB` 时直接复用模块级 builder，保留空参向后兼容）、`src/TypeRecovery/mlsub/MLsubRecovery.cpp`（`solveAndLowerTypes()` 创建模块级 `TypeBuilderContext` + `TypeBuilder` 及跨 SCC 合并 `VarById` bound-origin 查找，逐 SCC 传入 `&TB`）。
   - 验证：`cmake --build build --target notdec ConstraintsGeneratorTest TypeBuilderTest phi-demote-test` 退出码 0；44/44 ctest 全部通过（golden 零改动）；`NOTDEC_FIELD_ORIGINS=1 BINARYSUB_FILTER_BULK_ORIGIN_FIELDS=1` 冒烟通过；`fortune`（`runs/20261212-fortune-p3a`）auto/interactive 均与 `r1` 逐字节一致（`fortune` 真实函数全在巨型 `SCC0` 内，未触发跨 SCC 重复，P3a 的结构性收益面向多 SCC 共享 monotype 的大型程序）。





