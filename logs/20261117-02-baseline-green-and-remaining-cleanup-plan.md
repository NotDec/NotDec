# 20261117-02 基线归零与剩余收尾（plan）

## 用户原始 prompt

> 这套代码由你来负责，做什么、怎么搭都由你决定，以后也由你来继续维护。
>
> 从这个角度考虑，后续项你推荐怎么做？启动一个goal处理一下吧

## 0 背景与目标

主项目结构重构（`logs/20261117-01-main-project-structure-audit-plan.md`）完成后，
`ctest` 仍是 45 通过 / 9 失败。基线红着，任何一次改动的验证都只能靠“失败集合不变”，
无法区分“改坏了”和“本来就没测对”。因此本轮的目标是：

1. 把 9 个失败逐个取证分类：环境 / 过期 oracle / 主项目回归 / 子模块行为。
2. 修掉主项目能修的部分（oracle、测试环境、单测），让 ctest 成为可用的门禁。
3. 子模块导致的失败给出结论；能靠测试基础设施小改解决的（编译器变量、缺依赖 skip、
   workdir 泄漏）就做，需要改子模块产品行为的记录后移交。
4. 收掉上一轮列出的尾部项：`EvmStorageHighLevelRewritePass.cpp`、
   `MLsubCheckpoint.cpp`、`ConstraintsGenerator.cpp` 的继续拆分，单测目标改名。
5. 全程保持已有产物等价：除有意重录的 oracle 外，workdir 产物应逐字节不变。

## 1 当前失败清单与初步证据（2026-11-17）

`ctest --test-dir build -j4`：54 个测试，9 个失败。

| # | 测试 | 现象 | 初步归类 |
| --- | --- | --- | --- |
| 1 | `sysy-tests`（llvm2c） | `make: clang-14: No such file or directory`；`external/NotDec-llvm2c/test/sysy/Makefile` 写死 `CLANG = clang-14` | 子模块测试基础设施 |
| 4 | `sysy-tests`（wasm2llvm） | 同上；另有 `WASI_CLANG=/opt/wasi-sdk-20.0/bin/clang`，本机不存在该目录 | 子模块 + 环境 |
| 5 | `structuring-smoke` | 大量 `missing 'return r;'`/`goto structured_block_*'` 代理不匹配；测试在 `external/NotDec-llvm2c/test/structuring` | 子模块行为/期望 |
| 9 | `sailr-bench2-migration` | 同上 + `lighttpd module-all` 超时 | 子模块行为/期望 |
| 44 | `Retypd.TypeBuilderRecursiveRecordSetAnchorsPointeeRecord` | `unittests/Retypd/TypeBuilderTest.cpp:228`：期望字段 `isRecursiveRefType()`，实际 false | 主项目单测 vs binarysub 行为 |
| 48 | `notdec.evm.solidity_patterns` | 7 个 case 的 inline 形状下 `abi_return` 站点数低于 lower bound（1991: ≥44 实际 40；0457/0459: ≥22 实际 20；0657: ≥82 实际 80），其余 site-count 均增长 | 主项目 oracle 漂移或回归 |
| 51 | `notdec.type_recovery.llvm_ir.tr_level_2` | 6 个 case：`06_SimpleRecursive2`、`09_OffsetLoop`、`18_offset1`、`20/21/22_PointerAnalysis*`，是真实语义差（字段宽度/指针 vs 结构体/数组内联），不只是 record 编号 | 主项目 oracle（PA 时代遗留） |
| 52 | `notdec.type_recovery.evm.tr_level_2` | 3 个 case：`03_evm_solidity_markers`、`11_evm_storage_mapping_struct_array`、`14_evm_storage_nested_mapping` | 主项目 oracle 漂移 |
| 53 | `notdec.type_recovery.sysy.tr_level_2` | 9 个 case 全挂在 prepare：`prepare exception: No such file or directory: 'clang-14'`；manifest `source_prep.binary` 写死，且参数含 LLVM 22 已移除的 `-opaque-pointers=0` | 主项目测试环境 |

环境事实：

- 本机没有任何系统 `clang`/`clang-14`；仓库自带 `llvm-22.1.0.obj/bin/clang`（LLVM 22）。
- 没有 `/opt/wasi-sdk-20.0`。
- `external/NotDec-llvm2c/test/phi_demote_htypes_smoke.py` 用主项目
  `test/type-recovery/llvm-ir/cases/09_OffsetLoop.ll` 作输入且只传 `--gen-work-dir`、
  不传 `--work-dir`，导致每次 ctest 在 cases 目录旁生成 `09_OffsetLoop.ll.notdec/`。

已知历史：PointerAnalysis 在 `logs/20260804-01-remove-pointer-analysis.md` 中被删除；
`20/21/22_PointerAnalysis*` 与 `06/09/18` 的期望文件很可能自那之后未更新。EVM
storage/ABI 系列 pass 在 9 月至 10 月有多次行为调整，`#48`/`#52` 的 inline overrides
和快照也可能停留在旧行为。

## 2 实施顺序

### P0 取证与分类（只读）

对每个失败产出：复现命令、期望 vs 实际 diff、相关实现/期望文件的 git 历史归因
（最后修改时间、关联日志）、结论（环境 / 过期 oracle / 回归 / 子模块行为）。

### P1 主项目基线归零

1. sysy 源准备（主项目 `test/run_type_recovery_suite.py` + `test/type-recovery/sysy/manifest.json`）：
   - 编译器可配置：新增 `--clang`/环境变量解析顺序 `NOTDEC_TEST_CLANG` → manifest
     `binary` → `clang` 查找；本机默认用 `llvm-22.1.0.obj/bin/clang`。
   - 去掉 `-opaque-pointers=0`（LLVM 22 已不接受），确认输出 IR 为 opaque pointer。
   - 重新生成 sysy `.htypes` oracle 前逐案比对，确认差异是编译器/指针模式带来的
     预期变化，不是类型恢复退化。
2. `#51`/`#52` HType 快照：逐案判断当前输出是否合理（字段宽度、指针/数组、负偏移），
   合理则更新 expected 并在本日志记录语义 diff；`PointerAnalysis*` 用例改名或在
   manifest 注明其历史来源。若发现明显退化则暂停。
3. `#48` EVM patterns：定位 inline 形状下 `abi_return` 少 2-4 个点的原因
   （`AbiReturnPass`/`EvmCalldataViewCleanup`/pre-TR inliner），确认是预期还是回归；
   预期则更新对应 case 的 inline overrides，回归则修 pass（若涉及语义设计则暂停）。
4. `#44` 单测：对照 binarysub `TypeBuilder` 的近期改动，判断测试过期还是行为回归；
   测试过期就修测试期望，行为回归则在日志记录并移交 binarysub。
5. 测试卫生：修 `phi_demote_htypes_smoke.py` 的 `--work-dir`（submodule 内提交），
   顶层更新子模块指针与日志。

### P2 子模块失败结论化

- `#1`：给 llvm2c sysy Makefile 的 `CLANG` 改成可被命令行/环境覆盖，顶层 CMake 传
  自带 clang（submodule 提交）。
- `#4`：wasi-sdk 缺失属环境；让 wasm2llvm sysy 测试在缺 `WASI_CLANG` 时 skip，
  而不是红（submodule 提交），并在日志记录本机无法运行的事实。
- `#5`/`#9`：对照 llvm2c structurer/RetDup 的近期提交与期望文件历史，给出“过期期望
  还是回归”的结论；本轮不修产品行为，结论写日志并建议单独 goal。若结论是明显的
  期望过期且改动仅限测试数据，可在子模块内更新并提交。

### P3 剩余长文件与命名收尾（主项目）

- `EvmStorageHighLevelRewritePass.cpp`（1,225 行）按 matcher / rewrite 拆。
- `MLsubCheckpoint.cpp`（1,675 行）按 checkpoint 编解码与 PNDiff 状态两段拆。
- `ConstraintsGenerator.cpp`（5,019 行）把 call-slot / struct-ptr 合并策略拆出。
- 单测目标 `MLsubGeneratorTest` 改名（`ConstraintsGeneratorTest`），同步 ctest 名称。
- `AGENTS.md`/`test/README.md` 与日志里的导航/命令同步。

### P4 收尾

- 全量 `ctest`：目标为主项目测试全绿、子模块失败仅剩“有据可查的环境 skip”或已记录项。
- `scripts/compare-workdir-artifacts.py` 复核除重录 oracle 外的产物等价。
- 更新本日志；必要时补 `test/README.md`。

## 3 验证

- 构建：`cmake --build build --target all -j16`。
- `ctest --test-dir build -j4 --output-on-failure`；逐项对照本日志 §1 的清单。
- 主项目 oracle 变更：只允许 expected 文件变化，`out.htypes`/`out.ll` 的 diff 必须
  在日志中逐个解释。
- 每批提交：代码/测试数据与日志同批；submodule 先在内部提交，再更新顶层指针。
- 子模块状态：检查 4 个 submodule 的 `status --short`，不回滚既有本地开发态改动
  （当前 `external/NotDec-bin2llvm` 已前进到 `78b8384`，属他人开发态，不纳入本轮）。

## 4 风险与暂停条件

- 若 `#51/#52/#48` 的 diff 显示的是**真实能力退化**（例如字段宽度丢失、ABI 返回点
  减少而无法用现有语义解释），立即暂停 goal，给出证据再讨论修复方向。
- 若 `#44` 判定为 binarysub 行为回归，暂停并要求在 binarysub 侧修复（不在主项目
  改期望掩盖）。
- `#5/#9` 若确认是 llvm2c 结构器行为回归，本轮只记录，不擅自改子模块产品代码。
- 重录 oracle 必须逐案解释；不允许“全量刷新”了事。
