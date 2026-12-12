# NotDec 类型恢复链路架构（Arch）

本文描述 NotDec 当前仓库中**类型恢复（Type Recovery, MLsub）**的完整链路，覆盖：

1. 进入类型恢复前的外围优化与目标分流（阶段 A）；
2. 核心类型推理 Pass、执行阶段与源码组织（阶段 B：`src/TypeRecovery/mlsub/`）；
3. NotDec 与求解器子模块 `external/binarysub` 之间的交互接口与职责边界（`binarysub` 内部算法不在此展开，详见对应文档引用）；
4. 从求解结果到 `HTypeResult` 物化、归一化、命名以及下游输出（dump / EVM post-TR / C & Solidity 后端）。

相关文档导航：

- EVM 端到端架构（含 EVM 专属 pre-TR / post-TR）：`EVM-Arch.md`；
- 调试目录（WorkDir）、阶段 A/B 冻结 IR 与诊断开关：`DEBUG.md`、`ENV.md`；
- 合并策略（merge policies）与源码 IR 评测：`docs/src/docs/type-recovery-merge-policies.md`、`docs/src/docs/source-ir-merge-evaluation.md`；
- 交互式命名与类型目录导出：`Interactive.md`；
- 术语约定：`Terms.md`；
- 性能分析：`docs/src/docs/performance-profiling.md`；
- `binarysub` 独立仓库文档：`external/binarysub/README.md`、`external/binarysub/doc/二进制类型推理.md`、`external/binarysub/doc/对接.md`。

---

## 1. 全链路总览

主入口在 `src/main.cpp`，CLI 参数解析与校验在 `src/cli/{Options,OptionsValidation,InputLoader,OutputWriter}.cpp`，整个中后端 Pass 流水线由 `DecompileConfig::build_passes` 和 `PassEnv::build_passes`（`include/notdec/Passes/PassManager.h`、`src/Passes/PassManager.cpp`）组装并运行。

```text
输入（.ll / .bc / .wasm / .wat / EVM IR / native IR）
   │  ① 前端提升与输入加载（src/cli/InputLoader.cpp）
   ▼
00-lifted.ll（初始 LLVM IR）
   │  ② 外围优化（Pre-TR Pipeline，按 TargetArch 分流）
   │     - Wasm: buildFunctionOptimizations → LinearAllocationRecovery →
   │             Memset/MemcpyMatcher → UndoInstCombine → BDCE → ReorderBlocks
   │     - EVM : EvmYulFunctionSummary → EvmHelperInlining → buildFunctionOptimizations →
   │             SelectorEntryOutlining → PayabilityGuard → MemoryBufferRewrite →
   │             EvmCalldataAccess → AbiDecoderHelperRename → InstCombine → AbiDecodeResult
   │     - X64 : 跳过 Wasm 专属恢复，保留原始规范 LLVM IR
   ▼
pre-TR IR（阶段 A）  ← --emit-tr-input-ir 导出 / --frozen-tr-input-ir 冻结进入阶段 B
   │  ③ 类型推理前公共准备（PassEnv::add_type_recovery_passes）
   │     ScalarizerPass(ScalarizeLoadStore=true)
   │       → [FreePhiSplitPass（EVM 除外）]
   │       → DangerousTypePatternScan
   │       → PolymorphicMarkingPass
   ▼
   │  ④ 核心类型推理（MLsubRecoveryMain → MLsubRecovery::runImpl）
   │     4.1 加载语义覆盖/基础语义格（summary / signature / extra-constraints / poly-funcs / pndiff-policy）
   │     4.2 CallGraph + Tarjan SCC 划分、层级与求解序规划（prepareSCC）
   │     4.3 Bottom-up 约束生成、PNDiff 求解、多态实例化与各类 Merge 策略（bottomUpPhase）
   │     4.4 （可选）Post-Constraint Checkpoint 导出/加载
   │     4.5 Top-down 约束阶段（当前保留为显式 no-op 扩展点）
   │     4.6 求解化简与类型落地（solveAndLowerTypes → ConstraintsGenerator::genTypes）
   │         └─ 调用 external/binarysub::TypeSimplifier & TypeBuilder
   ▼
   │  ⑤ HTypeResult 组装、归一化与命名（MLsubRecovery::genASTTypes）
   │     聚合各 SCC 的 ValueTypesLower/Upper、MemoryDecl、StorageDecl
   │       → normalizeHTypeResult（尾值递归归一化等）
   │       → 应用类型/字段名（NameBindings）与导出类型目录（--emit-type-catalog）
   │       → 写出 WorkDir 调试产物（ValueHTypes.txt / ImportantHTypes.txt / ...）
   ▼
HTypeResult（notdec::llvm2c::HTypeResult）
   │  ⑥ Post-TR 与输出通道
   │     - (--tr-level >= 3) MLsubRecoveryOpt + IR 清理（InstCombine / Promote / GVN / BDCE / SimplifyCFG / AllocAnnotator）
   │     - (--dump-htypes)   HTypeDumpPass
   │     - (EVM)             AbiParamRecovery → CalldataViewCleanup → AbiReturn → SolidityRevert → CheckedBounds → EventLog → EvmStorageHighLevelRewrite
   │     - (.c + --names)    MaterializeHTypeResultPass → ApplyValueNamesPass
   │     - 后端输出          MLsubNotdecLLVM2C（.c） / MLsubNotdecSolidity（.sol）
   ▼
反编译输出（.c / .sol / HType dump / WorkDir 诊断文件）
```

---

## 2. 入口与外围优化（Pre-TR Pipeline）

### 2.1 按目标架构与 `--tr-level` 分流

`PassEnv::build_passes`（`src/Passes/PassManager.cpp`）根据 `Mod.getTargetTriple()` 将输入划分为四类 `TargetArch`：

| `TargetArch` | 触发条件 | Pre-TR 策略 | TR 与 Post-TR 差异 |
| :--- | :--- | :--- | :--- |
| `Wasm` | `wasm32*` / `wasm64*` | `--tr-level >= 2` 且非 `--frozen-tr-input-ir` 时运行 `add_pre_type_recovery_passes()`；`level == 1` 仅运行 `buildFunctionOptimizations()` | 运行完整 `add_type_recovery_passes(level, SplitFreePhi=true)` |
| `Evm` | `evm*` | 非 `--frozen-tr-input-ir` 时运行 EVM 专属形状匹配流水线（详见 `EVM-Arch.md`） | `level >= 3` 会被夹到 `2`；`SplitFreePhi=false`；TR 后接 EVM 语义恢复 passes 与 `EvmCalldataViewCleanupPass` |
| `X64` | `x86_64*` / `amd64*` | **不运行** Wasm pre-TR passes（避免用 Wasm 栈/内存假设改写源码或 native IR） | `level >= 2` 直接运行 `add_type_recovery_passes(level, SplitFreePhi=true)` |
| `Other` | 其他 triple | 不支持类型恢复流水线 | 若指定 `--dump-htypes` 或 `--merge-eval-dir` 则报错返回 |

`PassEnv::prepareTypeRecoveryContext()` 负责实例化共享的 `std::shared_ptr<mlsub::MLsubRecovery> TR`，并把 CLI/Pipeline 配置（`TypeRecoveryLevel`、`MergeEvalDir`、`EmitPostConstraintState`/`LoadPostConstraintState`、`MergeList`、`SummaryOverride`、`SignatureOverride`、`ExtraConstraints`、`PolyFuncs`、`PNDiffPolicy`、`NamesPath`、`EmitTypeCatalog` 等）注入 `TR`。

### 2.2 Wasm 路径外围优化（`add_pre_type_recovery_passes`）

按实际注册顺序（`src/Passes/PassManager.cpp`）：

1. **`buildFunctionOptimizations()`**：自定义函数级规范化（避开尾递归消除等不利于反编译的优化），顺序为 `Verifier` → `InstCombine` → `SimplifyCFG` → `InstCombine` → `PromotePass` (mem2reg) → `GVN` → `SCCP` → `BDCE` → `InstCombine` → `ADCE` → `InstCombine` → `SimplifyCFG`。
2. **`LinearAllocationRecovery`**（`include/notdec/Passes/LinearAllocationRecovery.h`）：依赖 `StackPointerFinderAnalysis`，识别线性栈指针操作并恢复栈帧/动态 alloca 结构。
3. **`MemsetMatcher` / `MemcpyMatcher`**（`include/notdec/Passes/MemOpMatcher.h`）：将循环或展开的内存读写模式规约回 `memset`/`memcpy` 语义（注意注释提醒：之后不再跑 `InstCombine`，否则会撤销已匹配的 `memset`/`memcpy`）。
4. **`UndoInstCombine`**（`include/notdec/Passes/UndoInstCombine.h`）：回退 `InstCombine` 把无重叠位 `A + B` 折叠成 `A | B` 的改写，保证地址加法形态可被后续分析识别。
5. **`BDCEPass`**：清理死位计算。
6. **`ReorderBlocksPass`**（`include/notdec/Passes/ReorderBlocks.h`）：按支配树顺序（入口块优先）重排基本块，提升后续遍历稳定性。

### 2.3 阶段 A/B 边界与进入 TR 前的公共准备

- **阶段 A/B 解耦**：`--emit-tr-input-ir=<out.ll>` 会在 pre-TR 完成后停止流水线并导出规范化后的 IR（同时在 WorkDir 写出 `01-mlsub-input.ll`、anchor 与 selectable values）；`--frozen-tr-input-ir` 则跳过 pre-TR 直接进入阶段 B。详见 `DEBUG.md`。
- **`add_type_recovery_passes(level, SplitFreePhi)`** 在真正进入 `MLsubRecoveryMain` 前固定执行三个准备 pass：
  1. **`ScalarizerPass(ScalarizeLoadStore = true)`**：把 SLP 等生成的向量 load/store 拆回标量字段访问，避免宽访问掩盖结构体字段并阻塞 struct-pointer merge。
  2. **`FreePhiSplitPass`**（`include/notdec/Passes/FreePhiSplitPass.h`，EVM 除外）：将 `free(phi)` 拆分为各前驱边局部的 `free` 调用，消除因 `free(void*)` 汇合无关指针而引入的虚假数据流。
  3. **`DangerousTypePatternScan`**（`include/notdec/Passes/DangerousTypePatternScan.h`）：只基于指令形状（不依赖类型/DebugInfo）扫描可能导致推理时间/内存爆炸的危险模式（例如大对象数组展开留下的等差偏移序列）并提前告警。
  4. **`PolymorphicMarkingPass`**（`include/notdec/TypeRecovery/mlsub/PolymorphicMarking.h`）：在构建 CallGraph 和 SCC 划分前完成多态函数标记（见第 3.1 节）。

---

## 3. 核心类型推理 Pass 与源码组织

核心类型恢复代码位于 `include/notdec/TypeRecovery/` 与 `src/TypeRecovery/`，其中 MLsub 主体在 `mlsub/` 子目录。

### 3.1 入口 Pass

- **`PolymorphicMarkingPass`**（`src/TypeRecovery/mlsub/PolymorphicMarking.cpp`、`MLsubPolyMarking.cpp`、`AllocatorBoundaryAnalysis.cpp`）：
  1. 调用 `TR.loadOverridesAndPrimitives(M)` 加载内置与用户指定的 summary/signature 覆盖及基础语义格；
  2. 通过 `detectMallocWrappers(M)` 和 `markBuiltinPolymorphicBufferFunctions(M)` 识别分配器包装函数与内置多态 buffer/generic-context API（如 `read`/`memcpy` 等），避免调用点共享同一单态形参节点；
  3. 运行名字无关的 `analyzeAllocatorBoundaries(M)`（opt-in 标记开关 `NOTDEC_POLY_MARK_ALLOCATOR_BOUNDARIES`）；
  4. 不动点传播多态 wrapper 标记及 `ret == arg k` 别名关系，并在开启日志时输出 `poly-marking.json`；若设置 `NOTDEC_POLY_MARKING_ONLY=1`，则只做识别并提前结束。
- **`MLsubRecoveryMain`**（`include/notdec/TypeRecovery/mlsub/MLsubRecovery.h`）：薄包装 Pass，调用 `TR.run()` → `MLsubRecovery::runImpl()`。

### 3.2 `MLsubRecovery::runImpl()` 执行主流程

`src/TypeRecovery/mlsub/MLsubRecovery.cpp` 中的 `runImpl()` 按以下阶段推进：

1. **运行环境与全局根初始化**
   - 准备 WorkDir 产物句柄（`SCCs.txt`、`ValueTypes.txt`、`VarOrigins.txt` 等）和可选的 `binarysub-trace.log`（`NOTDEC_BINARYSUB_TRACE=1`）。
   - 非 checkpoint 加载模式下，创建模块级全局类型变量 `MemoryType`（以及 EVM 模块的 `StorageType`），同步 `binarysub::pointer_size = PointerSize`。
   - 写出 TR 输入锚点与可选择值列表（`emitTRInputArtifacts`），校验可选的 `ExtraConstraintsFile`（按模块 SHA256 锚点校验）。
2. **CallGraph 与 SCC 划分（`prepareSCC`，`MLsubPrepareSCC.cpp`）**
   - 运行 LLVM `CallGraphAnalysis`（在 WorkDir 写出 `CallGraph.txt`、`CallGraph.dot`、`CallGraphFull.dot`）。
   - 过滤掉 LLVM CallGraph 中合成的 external-caller / external-callee 节点后，用 Tarjan 算法对真实 `Function` 节点做 SCC 分解，避免地址被取的函数或库声明把无环模块合并成单个巨大 SCC。
   - 结合多态标记、策略配置（`MLsubPolicyConfig.cpp`）和层级规则（如 `NOTDEC_POLY_DOMINATOR_LEVELS` 下的泛化区域 `IsRegionEntry`），确定每个 `SCCData` 的 `level`、稳定 `UnitKey`（排序后的函数名列表）以及 `AG.SolveOrder`（多态摘要先于调用者求解）。
   - 若启用 `--use-merge-list`，调用 `loadMergeList()` 解析 `ValueSelector`（`ValueSelector.cpp`、`MergeList.cpp`）并按 `UnitKey` 挂载预设合并组。
3. **Bottom-up 约束生成与合并（`bottomUpPhase`，`MLsubBottomUp.cpp`）**
   - 如果配置了 `--load-post-constraint-state`，则跳过本阶段，直接通过 `loadPostConstraintState()` 恢复已完成的 `SimpleType` 图；否则按 `AG.SolveOrder` 逐 SCC 创建 `ConstraintsGenerator` 并按以下子阶段推进（对应 `BottomUpStage`）：
     1. `function_nodes`：为 SCC 内函数（按函数名排序以保证确定性）建立函数/参数/返回值类型节点；
     2. `visitor_constraints`：通过 `MLsubVisitor.cpp` / `MLsubVisitorStorage.cpp` 遍历 LLVM 指令，将算术、指针偏移、load/store、GEP、PHI、cast、call 等翻译为 `binarysub` 子类型约束与 `PNIGraph` 约束；
     3. `scc_deferred_calls`：处理 SCC 内部延迟调用约束；
     4. `pndiff_solve`：在 `PNDiffSupport.cpp` 中执行 `PNIGraph::solve()`，将指针/数字判定结果回写到约束上下文；
     5. `call_interface_merge` / `struct_slot_merge` / `field_followup_merge`：执行多类合并策略（详见 `docs/src/docs/type-recovery-merge-policies.md`），对应 `ConstraintsGeneratorCallSlotMerge.cpp`、`ConstraintsGeneratorStructSlotMerge.cpp`、`ConstraintsGeneratorFieldMerge.cpp`、`ConstraintsGeneratorMerge*.cpp`；
     6. `overrides`：应用函数级的 summary override、signature override 与 extra constraints（`MLsubOverrides.cpp`、`MLsubSemanticInputs.cpp`）；
     7. `summary_instantiation`：将已求解的跨 SCC 多态摘要实例化到当前调用点（同时在需要时记录实例化 provenance 与 `PolyCallEvidence`）；
     8. `post_summary_deferred_calls` / `post_summary_call_interface_merge` / `post_summary_field_followup_merge`：对摘要实例化后暴露的新调用与字段关系补跑延迟调用和合并。
   - 若开启 `BINARYSUB_VALIDATE_BOUNDS`，验证所有 direct bound 均指向活跃代表元；若配置了 `--emit-post-constraint-state`，则通过 `savePostConstraintState()` 导出 checkpoint（`MLsubCheckpoint*.cpp`）。
4. **Top-down 约束阶段（`topDownConstraintPhase`）**
   - 当前实现为显式空操作（no-op），保留在 `bottomUpPhase()` 与 `solveAndLowerTypes()` 之间作为未来 caller-to-callee 约束传播的阶段边界。
5. **求解化简与类型落地（`solveAndLowerTypes` → `genTypes`）**
   - 详见第 5 节。完成后释放各 SCC 的 `binarysub` 图状态（`releaseBinarysubState()`），并写出合并决策统计、PNDiff 告警与注解 IR（`MLsubReports.cpp`）。

### 3.3 核心源码文件职责索引

| 分组 | 主要文件（`src/TypeRecovery/` 与 `include/notdec/TypeRecovery/`） | 职责概要 |
| :--- | :--- | :--- |
| 驱动与编排 | `MLsubRecovery.{h,cpp}`、`MLsubInternal.h`、`MLsubPrepareSCC.cpp`、`MLsubBottomUp.cpp`、`MLsubTiming.cpp` | `MLsubRecovery` 驱动、SCC 划分与求解序、bottom-up 主循环、阶段计时与诊断 |
| 约束生成与指令访问 | `ConstraintsGenerator.{h,cpp}`、`ConstraintsGeneratorTypes.h`、`ConstraintsGeneratorSupport.cpp`、`ConstraintsGeneratorValueIndex.cpp`、`MLsubVisitor.cpp`、`MLsubVisitorStorage.cpp`、`MLsubIRHelpers.cpp`、`MLsubTypeOutput.cpp` | `ConstraintsGenerator` 状态（`V2N`、`ContraVariantValues`、EVM store 证据等）、LLVM 指令到 `SimpleType` 约束的翻译 |
| 合并策略与评测 | `ConstraintsGeneratorMerge.cpp`、`ConstraintsGeneratorMergeScope.cpp`、`ConstraintsGeneratorCallSlotMerge.cpp`、`ConstraintsGeneratorFieldMerge.cpp`、`ConstraintsGeneratorStructSlotMerge.cpp`、`ConstraintsGeneratorMergeList.cpp`、`CallSlotMerge.h`、`MergeList.{h,cpp}`、`MergePolicyEval.{h,cpp}`、`ValueSelector.{h,cpp}` | 调用槽/结构体槽/字段后续合并策略、事务化合并与冲突回退、MergeList 序列化与离线评测 |
| 多态识别与语义覆盖 | `PolymorphicMarking.{h,cpp}`、`PolymorphicPositions.h`、`AllocatorBoundaryAnalysis.{h,cpp}`、`MLsubPolyMarking.cpp`、`MLsubPolyEvidence.cpp`、`MLsubPolicyConfig.cpp`、`MLsubOverrides.cpp`、`MLsubSemanticInputs.cpp`、`Metadata.h` | 多态函数/部分参数多态标记、allocator 边界分析、summary/signature/extra-constraints 加载与注入 |
| PNDiff 与低层类型桥接 | `PNDiffSupport.cpp`、`LowTypeUtils.{h,cpp}` | LLVM `Type` → `PNTy` 转换、`PNIGraph` 回调配置、DSU 与 PNDiff 等价类同步 |
| Checkpoint 持久化 | `MLsubCheckpointInternal.h`、`MLsubCheckpointConfig.cpp`、`MLsubCheckpointWrite.cpp`、`MLsubCheckpointRead.cpp`、`MLsubCheckpointSupport.cpp` | Post-constraint `SimpleType` 图与元信息的导出/加载，便于复现和加速后续阶段调试 |
| 类型落地、归一化与命名 | `MLsubGenTypes.cpp`、`HTypeNormalize.{h,cpp}`、`HTypeDebug.{h,cpp}`、`MLsubReports.cpp`、`NameBindings.{h,cpp}` | `TypeSimplifier` + `TypeBuilder` 驱动、HType 归一化、交互式命名应用与报告输出 |

---

## 4. 与 `external/binarysub` 的交互接口

### 4.1 职责边界

- **NotDec（接入层）负责**：LLVM IR 规范化、CallGraph/SCC 与多态边界调度、指令语义到子类型约束的翻译、合并策略候选收集与决策、PNDiff 宿主回调实现、`HTypeResult` 的模块级组装/归一化/命名与后端消费。
- **`external/binarysub`（独立求解库）负责**：带 level 的 `SimpleType` 类型系统与 `constrain` 子类型求解、level extrusion、泛化/实例化（`generalize`/`instantiate`）、变量合并与反向索引维护、独立于 IR 的 `PNIGraph` 求解器、`TypeSimplifier` 化简得到 `UType`，以及 `TypeBuilder` 将 `UType` 转换为 AST `HType`。

> 关键跨系统不变量（详见 `external/binarysub/README.md` 与 `external/binarysub/CLAUDE.md`）：
> 1. `PNDiff` 只负责区分指针与数字，不驱动 `SimpleType` 合并；只有在 `binarysub` 约束或显式 merge API 成功后，接入层才同步 `PNDiff`。
> 2. NotDec 用 `binarysub::DSUMap` 维护 `V2N`（`ExtValuePtr <-> SimpleType`）；合并两个 `SimpleType` 代表元前需先同步外部分析状态，再调用 `merge_variable_into()`，最后合并 `V2N`，且不再把已失效（inactive）变量交回 `constrain()`。

### 4.2 按阶段划分的接口清单

NotDec 侧（`include/notdec/TypeRecovery/` 与 `src/TypeRecovery/`）直接引入并调用的 `binarysub` 头文件分为五组：

| 阶段 | 引入头文件 | NotDec 使用的核心类型与 API |
| :--- | :--- | :--- |
| 1. 约束构造与求解 | `binarysub/binarysub-core.h` | `SimpleType`、`TypeNode`、`VariableState`、`TMemObject`、`TFunction`、`TPrimitive`、`PolarVar`；`make_variable` / `fresh_variable` / `make_primitive` / `make_function` / `make_record`；`constrain`、`generalize`、`instantiate`；`merge_variable_into`、`resolve_variable`、`validate_bound_roots`、`release_type_graph`、`ConstraintContext` |
| 2. 基础语义格与辅助容器 | `binarysub/binarysub-primitive-semantics.h`、`binarysub/DSUMap.h` | 内置/目标相关基础类型语义格注册；`DSUMap`（用于 `V2N` 双向并查集映射） |
| 3. 指针/数字分析（PNDiff） | `binarysub/PNDiff.h`、`binarysub/LowTy.h` | `PNIGraph`、`PNINode`、`PNTy`、`PtrOrNum`、`PNDiffPolicyConfig`（通过不透明 handle `void*` 与回调接回 LLVM IR，桥接代码在 `PNDiffSupport.cpp` 与 `LowTypeUtils.cpp`） |
| 4. 化简、UType 与 HType 构建 | `binarysub/binarysub.h`、`binarysub/TypeBuilder.h`、`binarysub/HType.h` | `TypeSimplifier::bulkSimplifyDetailed`、`coalesceType`、`UTypePtr`、`printType`、`dumpTypeGraph`、`stableTypeNodeHash`；`TypeBuilderContext`、`TypeBuilder`（`convert` / `convertStorageRecord`）；`ast::HTypeContext`、`ast::HType`、`ast::RecordDecl` |
| 5. 快照与诊断工具 | `binarysub/SimpleTypeSnapshot.h`、`binarysub/LogDir.h`、`binarysub/EventLog.h` | Post-constraint 图快照序列化/反序列化；`log_file_path`、`env_flag`、`binarysub_set_trace_stream`、`emit_type_graph_summary` |

### 4.3 `external/binarysub` 对应文档索引

涉及 `binarysub` 内部算法、约束语义或性能机制时，请直接查阅子模块内对应文档：

- **API 与类型模型概览**：`external/binarysub/README.md`（`SimpleType` 节点定义、`constrain`、extrusion、`generalize`/`instantiate`、变量合并与外部 DSU/PNDiff 同步约束）；
- **接入层对接规范**：`external/binarysub/doc/对接.md`（`LowTy`/`PNTy` 映射、`PNIGraph` handle 与回调约定、与主类型推理的衔接流程）；
- **核心算法与二进制语义**：`external/binarysub/doc/二进制类型推理.md`（`VariableState` 上下界、指针 load/store 约束、`TMemObject` 根槽约定、PNDiff 与 merge policy 边界）；
- **SimpleSub 理论与化简流程**：
  - `external/binarysub/doc/simplesub/simplesub-paper.md`（SimpleSub 论文原理）；
  - `external/binarysub/doc/simplesub/TypeSimplifier.md`（compact / canonicalize / simplify / coalesce 化简流程）；
  - `external/binarysub/doc/simplesub/coOccurrence.md`（co-occurrence 化简规则）；
  - `external/binarysub/doc/simplesub/RecursiveCycleApproximation.md`（递归环近似处理）；
- **性能与内存优化记录**：`external/binarysub/doc/效率提升.md`（热点分析、并行化简、展开/合并复杂度优化）。

---

## 5. HType 物化、归一化、命名与下游输出

### 5.1 逐 SCC 化简与 `UType → HType` 落地（`MLsubGenTypes.cpp`）

`MLsubRecovery::solveAndLowerTypes()` 创建模块共享的 `ast::HTypeContext`（`HCtx`），遍历 `AG.AllSCCs` 调用每个 SCC 的 `ConstraintsGenerator::genTypes()`：

1. **代表元归一化与根集合收集（`prepare`）**：
   - 遍历 `V2N` 调用 `binarysub::resolve_variable()`，把晚期 merge policy 遗留的 forwarding 变量归并到最终代表元。
   - 为每个变量类型的程序值收集正/负极性根 `PolarVar{var, true}`（lower）与 `PolarVar{var, false}`（upper）；在 `Ind == 0`（`SolveGlobals == true`）时额外加入负极性的 `MemoryType` 与 `StorageType`。
   - 若开启 `NOTDEC_LOG_DIR`，可导出静态引用图 `type-graph.dot` 与 `compact-graph.txt` 供展开爆炸预检。
2. **批量化简（`bulk`）**：
   - 调用 `binarysub::TypeSimplifier::bulkSimplifyDetailed(Tys, false, BulkOptions)`（默认开启并行 `enableParallel = true`），得到每个 `PolarVar` 对应的 `binarysub::UTypePtr`。
3. **按稳定顺序转换为 `HType`（`lower` / `upper`）**：
   - 构造 SCC 局部的 `TypeBuilderContext` 与 `TypeBuilder`（在编译开启 `BINARYSUB_ENABLE_BOUND_ORIGINS` 且启用 `NOTDEC_FIELD_ORIGINS` 或 `BINARYSUB_FILTER_BULK_ORIGIN_FIELDS` 时挂载字段溯源回调）。
   - 因为 `TypeBuilder` 的缓存、递归回边回退和 decl 编号对遍历顺序敏感，代码先将 `V2N` 按 `toStableString(ExtValuePtr)`（并以 `stableTypeNodeHash` 打破平局）排序，避免受 `llvm::Value*` 内存地址（ASLR）影响。
   - 先转换所有 `ValueTypesLower`（正极性），再转换全局 `<memory>` / `<storage>`（`convertStorageRecord`）和所有 `ValueTypesUpper`（负极性）。
4. **WorkDir 调试写出（`debug_output`）**：
   - 当设置 WorkDir 时，追加写出 `ValueTypes.txt`（最终 `Value → binarysub UType`）与 `VarOrigins.txt`（`UType` 变量溯源）。

### 5.2 模块级 `HTypeResult` 组装、归一化与命名（`genASTTypes`）

`MLsubRecovery::getResult()` 惰性触发 `MLsubRecovery::genASTTypes(M)`（或由 WorkDir 调试路径在 `runImpl()` 末尾主动触发），产出 `notdec::llvm2c::HTypeResult`（定义位于 `external/NotDec-llvm2c/include/notdec-backends/Core/HTypeResult.h`）：

1. **跨 SCC 合并**：
   - 聚合所有 SCC 的 `ValueTypesLower`、`ValueTypesUpper`、`ContraVariantValues`；对声明为单态的参数/返回位置（`isMonomorphicReportKey`），优先保留 level-0 generator 的解（包含所有调用点的合并结果）。
   - 绑定共享的 `HTCtx`，从 `AllSCCs[0]` 取出全局 `MemoryType`/`MemoryDecl` 与（EVM 的）`StorageType`/`StorageDecl`；EVM 模块还会收集 `EVMStores` 供后续 storage pass 使用。
2. **HType 归一化（`normalizeHTypeResult`，`src/TypeRecovery/mlsub/HTypeNormalize.cpp`）**：
   - 对落地后的 AST 类型做后处理，例如把最简单的非法直接值自递归结构体 `struct R { T prefix; R tail; }` 归一化为尾部不定长数组 `struct R { T[] prefix; }`，以及相关的递归锚点与结构清理。
3. **交互式类型/字段命名与目录导出（`src/TypeRecovery/NameBindings.cpp`）**：
   - 若指定 `--names`，在 `genASTTypes()` 阶段调用 `naming::applyTypeNames()` 将用户定义的类型名与字段名写入 `ResultVal`，确保 `--dump-htypes` 与所有后端看到一致的类型名（并可合并写出 `--names-report`）。
   - 若指定 `--emit-type-catalog`，调用 `naming::writeTypeCatalog()` 导出可供外部标注工具消费的类型目录。
   - 注意：**IR 值名/变量名/函数名不在这里修改**，因为修改 `llvm::Value` 名字会改变 `toStableString` 稳定 selector。
4. **WorkDir 最终 HType 产物**：
   - 写出 `ValueHTypes.txt`、`ImportantHTypes.txt`（以及 EVM 模块的 marker facts），这些文件与 `ValueTypes.txt`、`VarOrigins.txt` 一起作为类型推理等价性比对的基准（见 `AGENTS.md` 与 `DEBUG.md`）。

### 5.3 Post-TR 优化、值命名与下游消费

在 `MLsubRecoveryMain` 之后，流水线按配置与输出格式接入后续 Pass（`src/Passes/PassManager.cpp`、`src/Passes/output/DecodeOutput.cpp`、`include/notdec/Passes/SemanticNames.h`）：

- **`--tr-level >= 3`（Wasm / X64）**：依次添加 `ReorderBlocksPass` → `MLsubRecoveryOpt`（当前仍为 `TODO` assert stub）→ `InstCombine` → `PromotePass` → `GVN` → `BDCE` → `InstCombine` → `SimplifyCFG` → `InstCombine` → `UndoInstCombine` → `AllocAnnotator` → `ReorderBlocksPass`。
- **`--dump-htypes`**：运行 `HTypeDumpPass`，调用 `TR.getResult()` 并将 `HTypeResult` 写出到指定路径。
- **EVM Post-TR Passes**：依赖已恢复的 `HTypeResult`（及 `HTypeBufferView`）将低层内存/storage/calldata 结构翻译为 Solidity 高层语义：`AbiParamRecoveryPass` → `EvmCalldataViewCleanupPass` → `AbiReturnPass` → `SolidityRevertPass` → `CheckedBoundsPass` → `EventLogPass` → `EvmStorageHighLevelRewritePass`。详见 `EVM-Arch.md`。
- **C 后端（`.c`）**：
  - 若指定了 `--names`，先运行 `MaterializeHTypeResultPass`（强制先物化 `HTypeResult` 并完成类型/字段名解析），再运行 `ApplyValueNamesPass` 修改 IR 值名（让后续 PHI demote 与 C 输出继承用户命名）。
  - 最后运行 `MLsubNotdecLLVM2C`，将 `HTypeResult` 移交给 `notdec::llvm2c::decompileModule()`（位于 `external/NotDec-llvm2c`）。
- **Solidity 后端（`.sol`）**：
  - 运行 `MLsubNotdecSolidity`，先用 `notdec::llvm2c::demoteSSAFixHT()` 结合 `HTypeResult` 做 SSA demote，再交由 `notdec::backend::solidity::decompileModule()` 生成 `.sol`。
