# mlsub 巨文件拆分

## 用户原始 prompt

> 文件太大的问题，还可以怎么拆分吗？

> 这套代码由你来负责，做什么、怎么搭都由你决定，以后也由我来继续维护。从这个角度来考虑的话，你推荐怎么拆？启动一个goal拆一下吧

## 目标

把类型恢复侧（`src/TypeRecovery/mlsub/`）和 llvm2c 侧剩下的巨文件按职责拆成独立编译单元，
让"约束生成 / 合并策略 / 语义输入 / 报告输出 / 流水线"几条线能由不同的人或 agent 并行修改，
同时用逐字节输出对比保证只是纯移动。

范围与顺序（按收益/风险比）：

1. `src/TypeRecovery/mlsub/MLsubSupport.cpp`（4048 行）
2. `src/TypeRecovery/mlsub/ConstraintsGenerator.cpp`（3362 行）
3. `src/TypeRecovery/mlsub/ConstraintsGeneratorMerge.cpp`（2022 行）
4. `src/TypeRecovery/mlsub/MLsubRecovery.cpp`（3884 行）
5. `include/notdec/TypeRecovery/mlsub/ConstraintsGenerator.h`（1653 行，头文件瘦身）
6. 本轮不做：llvm2c 的 `PhoenixStructurer` / `SAILRDeoptimization` / `BodyBuilder`
   （它们要在独立 worktree 里拆，避免主树反复重编 clang 消费端）

## 现状与切法

### MLsubSupport.cpp（4048 行）

按前缀和调用簇已经能分出五块：

| 行区间 | 内容 | 去向 |
| --- | --- | --- |
| 80–370 | GenTypes/BottomUp 计时、RSS、平均核数 | `MLsubTiming.cpp` |
| 374–504 | poly/PNDiff policy 覆盖开关、builtin 多态函数表 | `PolyMarking.cpp` |
| 504–930 | PNDiff 偏移区间匹配、指令格式化、allocator 表 | `PNDiffSupport.cpp` |
| 925–1292 | `loadPolyPolicyConfig` / `loadPNDiffPolicyConfig` + JSON 路径工具 | `SemanticInputs.cpp` |
| 1292–1745 | override arch/类型名格式化、JSON 写出小工具 | `SemanticInputs.cpp` |
| 1745–2823 | `loadOverrideFileImpl`（summary/signature 校验与注入） | `SemanticInputs.cpp` |
| 2823–3001 | `writeCallSlotMergeDecisions` / `writeLocalSubtypeMergeStats` | `ReportWriters.cpp` |
| 3001–3376 | 类型根标签、trace 文本、PNDiff 状态格式化 | `ReportWriters.cpp` |
| 3376–4048 | allocator/pointer 判定、trace emit | `MLsubHelpers.cpp` |

### ConstraintsGenerator.cpp（3362 行）

| 行区间 | 内容 | 去向 |
| --- | --- | --- |
| 84–392 | `createFunctionNodes` / `run` / merge scope 判定 | `ConstraintsGraph.cpp` |
| 413–702 | `configureConstraintContext`（约束 hook 安装） | `ConstraintsGraph.cpp` |
| 702–1320 | `tryMergeVariablesForPolicy`、frame veto | `MergePolicies.cpp` |
| 1320–2074 | 结构指针证据 | `MergePolicies.cpp` |
| 2074–2439 | field follow-up / two-round 合并 | `MergePolicies.cpp` |
| 2439–2590 | access capability / call arg 记录 | `ValueIndex.cpp` |
| 2590–3362 | ptr-add 物化、PNDiff unify、SimpleType 转换 | `PNDiffBridge.cpp` + `ValueIndex.cpp` |

### ConstraintsGeneratorMerge.cpp（2022 行）

按策略拆：`CallSlotMerge.cpp`、`StructSlotMerge.cpp`、`TwoRoundMerge.cpp`、
`FieldFollowupMerge.cpp`，共用逻辑留 `MergePolicyCommon.cpp`。

### MLsubRecovery.cpp（3884 行）

| 行区间 | 内容 | 去向 |
| --- | --- | --- |
| 105–430 | `runImpl` / `run` / 语义输入装载入口 | `MLsubPipeline.cpp` |
| 430–1050 | malloc wrapper 识别、builtin 多态标记 | `PolyMarking.cpp` |
| 1050–1524 | summary/signature/PNDiff/extra 覆盖应用 | `SummaryOverrides.cpp` |
| 1524–1582 | `loadMergeList` | `MergeListIO.cpp` |
| 1582–2633 | `bottomUpPhase`（横跨 1000 行，先不动） | 留 `MLsubPipeline.cpp` |
| 2633–2800 | `genASTTypes` | `TypeOutput.cpp` |
| 2801–3884 | `solveAndLowerTypes` / `prepareSCC` / SimpleType 转换 | `TypeOutput.cpp` |

`bottomUpPhase` 是横跨千行的单一函数，本轮不做函数内拆分，只把它留在 pipeline 文件里。

### ConstraintsGenerator.h（1653 行）

嵌套类型（`InstantiationProvenance`、`MergeListGroup`、`MergeJournalEntry` 等）拆到
`ConstraintsGeneratorTypes.h`；`ConstraintsGenerator` 自身的状态字段用 pimpl 或按
"graph/merge/value-index" 分组成子结构，减少头文件扇出。

## 纪律

1. **纯移动**：不改逻辑、不改顺序；先抽内部头承接原来的 `static` 辅助函数，再移动。
2. **每步一提交**，验证跑三组：
   - `cmake --build build --target notdec -j 16`（改动文件先 `touch`，避免 ninja 秒级时间戳漏编）
   - `ctest --test-dir build -j 16`（基线 51/53，两个既有失败）
   - fortune 四件套逐字节：`/tmp/split-baseline/{ValueTypes,ValueHTypes,ImportantHTypes,VarOrigins}.txt`
     和 `/tmp/base-case/`（`10_BottomUp1.ll` 的 workdir）
3. 一次只拆一个文件；拆完检查 include 扇出。
4. 不拆 vendored 的 `ASTPrinter/{Stmt,Type}Printer.cpp`（需要和 clang 上游 diff）。

## 风险

- 巨文件里有大量 `static` 辅助函数被多个簇共用：先统计调用关系，要么随主簇移动，要么提升到
  内部头（`MLsubInternal.h` 已有，可扩展）。
- 移动后 include 变多，全量构建变慢：可接受，增量构建和并行编辑收益更大。
- `bottomUpPhase`、`loadOverrideFileImpl` 这类超长单函数只能整体移动，不能真正拆细。

## 验证基线

- fortune（`/sn640/notdec-interactive/fortune`，`make list` 后）：
  `ValueTypes 31e8c703…`、`ValueHTypes ccbcc3bd…`、`ImportantHTypes 7bf2a73c…`、
  `VarOrigins efadd29b…`
- 小样例 `test/type-recovery/llvm-ir/cases/10_BottomUp1.ll`（`-g --work-dir=/tmp/base-case`）
  四件套：`38db8756…`、`90351463…`、`cf4bb393…`、`2694c204…`

## 实现记录

### 第 1 步：MLsubSupport.cpp → MLsubTiming.cpp

- 移动 `MLsubSupport.cpp` 的计时/统计块（`ActiveBottomUpTimingContext`、
  `timevalToUs`、`currentProcessCpuTime`、`finishGenTypesPhase`、
  `addGenTypesPhaseTiming`、`recordBottomUpSubphase`、`finishBottomUpPhase`、
  `addBottomUpTiming`、`formatAverageCores`、`printBottomUpTimingFields`、
  `hasBottomUpSubphaseTiming` 等，229 行）到
  `src/TypeRecovery/mlsub/MLsubTiming.cpp`。
- 这些符号原本就声明在 `MLsubInternal.h`，纯移动不需要新头；新 TU 需要
  `binarysub/binarysub-core.h`、`binarysub/binarysub.h`、`<llvm/IR/Operator.h>`
  才能展开 `MLsubInternal.h` 里的类型。
- `src/CMakeLists.txt` 增加 `TypeRecovery/mlsub/MLsubTiming.cpp`。

验证：

- `cmake --build build --target notdec -j 16` 通过。
- 小样例 `10_BottomUp1.ll` 四件套与 `/tmp/base-case` 逐字节一致。
- fortune（list 模式）四件套与 `/tmp/split-baseline` 逐字节一致。
- `ctest -j 16` 51/53（`structuring-smoke`、`sailr-bench2-migration` 既有失败）。

### 第 2 步：MLsubSupport.cpp → MLsubSemanticInputs.cpp

- 先按"顶层定义 + 标识符引用"建了依赖图，确认 `setPolyFuncsOverride` 起、
  `applyExtraConstraintSubtypeActions` 止的整段是**依赖闭合**的（策略文件全局、
  多态/PNDiff 策略加载、JSON 路径工具、target selector 解析、覆盖应用）。
- 这一段（2177 行）移到 `src/TypeRecovery/mlsub/MLsubSemanticInputs.cpp`，
  含文件内匿名命名空间的策略全局；新 TU 复用原 include 前导。
- `MLsubSupport.cpp` 3819 → 1642 行；`src/CMakeLists.txt` 增加新文件。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 3 步：MLsubSupport.cpp → MLsubIRHelpers.cpp

- 尾部 `isGenericAllocatorName` 起、`emitTypeRecoveryTrace` 止（671 行）移到
  `src/TypeRecovery/mlsub/MLsubIRHelpers.cpp`：allocator wrapper 识别
  （`MallocWrapperUseChecker`）、指针形状/空指针判定、返回可达性、trace 入口。
- 跨 TU 需要 `formatExtValueMappingLabel` / `formatExtValueList`，把声明补到
  `MLsubInternal.h`，并删掉 `MLsubSupport.cpp` 里带默认参数的旧前置声明
  （否则默认参数重复）。
- `MLsubSupport.cpp` 1642 → 968 行；新增 `MLsubIRHelpers.cpp` 759 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 4 步：MLsubSupport.cpp 更名 MLsubReports.cpp

- 剩余 968 行只有报告写出（DebugInfoValueTypes / VarOrigins / call-slot 决策 /
  local-subtype 统计 / PNDiff 警告与标注 IR）和它们共用的文本格式化，
  `git mv` 成 `MLsubReports.cpp`，`src/CMakeLists.txt` 同步。

验证：小样例与 fortune 四件套逐字节一致；构建通过。

Phase 1 结果：`MLsubSupport.cpp` 4048 行 → 拆成
`MLsubTiming.cpp`(253) + `MLsubSemanticInputs.cpp`(2264) + `MLsubIRHelpers.cpp`(759)
+ `MLsubReports.cpp`(968)。

## Phase 2：ConstraintsGenerator.cpp（3362 行）

### 第 5 步：Merge list 与合并日志 → ConstraintsGeneratorMergeList.cpp

- 关键发现：这个文件里除了 `instantiationProvenance()`，其余全是
  `ConstraintsGenerator` 的**成员函数定义**。成员函数可以自由分 TU（类声明在
  头里），所以不像 Phase 1 那样需要依赖闭包分析，只需要注意 5 个 `static`
  文件级辅助（`resolveEventOwner`、`getFunctionFromLLVMValue`、
  `extValueFunctionFree`、`hasTypedPointerExternalValue`）。
- `addMergeNode` 起、`validateInstantiatedMerges` 止（442 行）移到
  `ConstraintsGeneratorMergeList.cpp`：等价类导出、前置合并、实例化副本晚合并、
  journal 事务。这一段不依赖那四个 static。

验证：小样例与 fortune 四件套逐字节一致；构建通过。

### 第 6 步：access/别名索引 → ConstraintsGeneratorValueIndex.cpp

- `addAccessCapability` 起、`getOrCreateStorageField` 止（260 行）移到
  `ConstraintsGeneratorValueIndex.cpp`：指针访问 capability、调用参数地址、
  deferred ptr-add 物化、store 记录、常量内存字段、storage 字段。
  这一段不依赖那四个 static 辅助。
- `ConstraintsGenerator.cpp` 2920 → 2660 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 7 步：共享 static 提升 + 字段合并策略拆分

- 发现 `ConstraintsGenerator.cpp` 里 4 个 `static` 辅助（`getFunctionFromLLVMValue`、
  `extValueFunctionFree`、`resolveEventOwner`、`hasTypedPointerExternalValue`）
  被核心（`configureConstraintContext`）和合并策略共用。先提升为普通函数、
  声明进 `MLsubInternal.h`、定义挪到已有的 `ConstraintsGeneratorSupport.cpp`
  （该文件本来就是"generator 与 merge-policy TU 共享"的定位）。
- `hasStructPointerEvidenceInBound` 起、`hasPointerLikeEvidence` 止（852 行）
  移到 `ConstraintsGeneratorFieldMerge.cpp`：字段切片收集、跨函数/同函数指针证据、
  field-followup 合并、two-round 延迟合并、布局重叠诊断。
- `ConstraintsGenerator.cpp` 2660 → 1748 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 8 步：merge scope / frame veto → ConstraintsGeneratorMergeScope.cpp

- 两段合并策略主流程（`mergeScopeMatchesFunction`..`mergeVetoValueMatch`，
  `tryMergeVariablesForPolicy`..`queueLocalSubtypeMerges`）共 1039 行移到
  `ConstraintsGeneratorMergeScope.cpp`：merge scope 开关、决策 veto、frame veto、
  同函数结构指针策略与局部子类型队列。
- 新 TU 需要 `using namespace cg_detail;`（合并范围配置在
  `ConstraintsGeneratorSupport.cpp` 的 `cg_detail` 里）。
- `ConstraintsGenerator.cpp` 1748 → 709 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

Phase 2 结果：`ConstraintsGenerator.cpp` 3362 行 → 709 行，拆出
`MergeList`(527) / `ValueIndex`(343) / `FieldMerge`(934) / `MergeScope`(1039)，
另有既有的 `Merge.cpp`(2022) 和 `Support.cpp`(336)。

## Phase 3：ConstraintsGeneratorMerge.cpp（2022 行）

### 第 9 步：struct slot / load-store 合并 → ConstraintsGeneratorStructSlotMerge.cpp

- 该文件由两类策略组成：call-slot（`applyTransactionalCallSlotMergePolicy`
  起的长段，含大量 static 格式化辅助）和 struct-slot/load-store。
- 先搬后者：`collectStructPtrSameAccessKindMergeCandidates` 起到文件尾
  （377 行）到 `ConstraintsGeneratorStructSlotMerge.cpp`，它不依赖 call-slot 侧
  的 static。
- `ConstraintsGeneratorMerge.cpp` 2022 → 1645 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

备注（操作教训）：`touch` 过一次不存在的目标文件会让空 TU 编过、掩盖问题；
拆分脚本必须先断言源文件存在再 touch。

### 第 10 步（暂缓）：call-slot 与 call-interface 的再拆分

- 尝试把 `applyTransactionalCallSlotMergePolicy`（945 行）搬到独立 TU，失败：
  它和调用方共用 9 个 call-slot 结构体（`CallSlotMergeEntry`、`CallSlotMergeGroup`、
  `CallFunctionMergePlan`、`CallFormalSlotLabel`、`CallSlotMergeRoot`、
  `PreparedCallSlotMergeGroup`、`PendingCallPolicyMerge`、`PendingPNDiffUnify`、
  `PendingCallMergeEffects`），这些结构体定义在原 `.cpp` 里。
- 已回退该尝试，`ConstraintsGeneratorMerge.cpp` 保持 1645 行（call-slot +
  call-interface 一个 TU，职责一致）。
- 后续要做需要先建 `include/notdec/TypeRecovery/mlsub/CallSlotMerge.h` 承接这 9 个
  结构体（和 Phase 1 的"抽内部头"同一套路）。

## Phase 4：MLsubRecovery.cpp（3884 行）

（待追加）

### 第 11 步：summary/signature 覆盖与内建语义 → MLsubOverrides.cpp

- 依赖图确认：覆盖 spec 查询、builtin import semantics 表、pointer/ret-alias
  注解、`buildOverrideType`、`applySummaryOverride`、`applyUpperBoundSignatureOverride`、
  `applyExtraConstraints` 这一整段（734 行）的匿名命名空间辅助只在本段使用
  （`lookup*`、`monomorphicPositionOverrides`、`builtinImportSemantics` 等）。
- 移到 `src/TypeRecovery/mlsub/MLsubOverrides.cpp`。
- `MLsubRecovery.cpp` 3884 → 3150 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 12 步：多态调用证据 → MLsubPolyEvidence.cpp

- `PolyShape`/`polyMix`/`polyMixString`/`polyTypeShape`、`recordPolyCallEvidence`、
  `writePolyCallEvidenceReport`（217 行）移到 `MLsubPolyEvidence.cpp`。
  形状哈希辅助只在本段使用；两个成员函数声明在头里，可跨 TU 调用。
- `MLsubRecovery.cpp` 3150 → 2933 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 13 步：类型落地 → MLsubTypeOutput.cpp

- `convertSimpleType` 起、`convertSimpleTypeVal` 止（322 行）移到
  `MLsubTypeOutput.cpp`：ExtValue→SimpleType 转换、聚合返回记录/槽位、
  PNDiff 变量对统一、常量与指令分支。
- `MLsubRecovery.cpp` 2933 → 2611 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

Phase 4 中间结果：`MLsubRecovery.cpp` 3884 → 2611 行，拆出
`MLsubOverrides.cpp`(821)、`MLsubPolyEvidence.cpp`(217)、`MLsubTypeOutput.cpp`(322)。
剩余主要是 pipeline 主体：`runImpl`/`bottomUpPhase`/`genTypes`/`genASTTypes`/
`prepareSCC` 和 `loadMergeList`，其中 `bottomUpPhase`(593) 与 `prepareSCC`(691)
是超长单函数，只能整体移动。

### 第 14 步：bottom-up 阶段 → MLsubBottomUp.cpp

- `MLsubRecovery::bottomUpPhase`（595 行单函数）和它唯一的匿名辅助
  `escapeNonAsciiForJson` 移到 `MLsubBottomUp.cpp`。
- `MLsubRecovery.cpp` 2611 → 1999 行。

验证：小样例与 fortune 四件套逐字节一致。

### 第 15 步：SCC 准备 → MLsubPrepareSCC.cpp

- `ConstraintsGenerator::prepareSCC`（692 行单函数）整段移到
  `MLsubPrepareSCC.cpp`。
- `MLsubRecovery.cpp` 1999 → 1307 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 16 步：genTypes → MLsubGenTypes.cpp

- `ConstraintsGenerator::genTypes`（417 行单函数）移到 `MLsubGenTypes.cpp`：
  建 HType 上下文、逐 SCC 求解、生成 AST 类型。
- `MLsubRecovery.cpp` 1307 → 890 行。

验证：小样例与 fortune 四件套逐字节一致。

### 第 17 步：多态标记输入 → MLsubPolyMarking.cpp

- `detectMallocWrappers` / `markBuiltinPolymorphicBufferFunctions`（99 行）移到
  `MLsubPolyMarking.cpp`：malloc wrapper 识别、内建 C 库函数多态标记。
- `MLsubRecovery.cpp` 890 → 791 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

Phase 4 结果：`MLsubRecovery.cpp` 3884 → 791 行，拆出
`MLsubOverrides.cpp`(821)、`MLsubPolyEvidence.cpp`(217)、`MLsubTypeOutput.cpp`(322)、
`MLsubBottomUp.cpp`(607)、`MLsubPrepareSCC.cpp`(696)、`MLsubGenTypes.cpp`(422)、
`MLsubPolyMarking.cpp`(104)。剩余 791 行是驱动流程（runImpl/run/语义输入装载/
emitTRInput/genASTTypes/solveAndLowerTypes）。

## Phase 5：MLsubVisitor.cpp（2459 行）

### 第 18 步：EVM 存储语义 → MLsubVisitorStorage.cpp

- 该文件分两块：EVM/storage 语义（`handleEVMMarkerCall` 起、
  `addEVMRuntimeSemanticConstraints` 止，1457 行）和核心指令访问。
- 先搬 EVM 块，连同只在这一段使用的两个 static：
  `getUInt64Constant`、`makeEVMSemanticPrimitive`。
- `MLsubVisitor.cpp` 2459 → 990 行，拆出 `MLsubVisitorStorage.cpp`（约 1480 行）。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 19 步：PNDiff/GEP 辅助 → PNDiffSupport.cpp

- `getPNDiffLLVMValue` 起、`lowerConstantExprGEPAddress` 止（含三个
  `fail*` 出口，379 行）移到 `PNDiffSupport.cpp`。
- 三个 `fail*`（failExtraConstraints/failPolyPolicy/failPNDiffPolicy）被剩余的
  加载代码使用，声明补进 `MLsubInternal.h`、定义留在 PNDiffSupport.cpp。
- `MLsubSemanticInputs.cpp` 2264 → 1885 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 20 步：策略文件加载 → MLsubPolicyConfig.cpp

- 策略开关（`gPolyFuncsOverride*`/`gPNDiffOverride*` 全局、两个 setter、
  `polyPolicyFileEnabled`）和两个加载器（`loadPolyPolicyConfig`、
  `loadPNDiffPolicyConfig`）是同一份状态，整块移到 `MLsubPolicyConfig.cpp`。
- `MLsubSemanticInputs.cpp` 1885 → 1533 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

### 第 21 步：call-slot 合并事务 → ConstraintsGeneratorCallSlotMerge.cpp（补第 10 步）

- 先建 `include/notdec/TypeRecovery/mlsub/CallSlotMerge.h`，承接 9 个 call-slot
  结构体（`CallSlotMergeEntry`、`CallSlotMergeGroup`、`CallFunctionMergePlan`、
  `CallFormalSlotLabel`、`CallSlotMergeRoot`、`PreparedCallSlotMergeGroup`、
  `PendingCallPolicyMerge`、`PendingPNDiffUnify`、`PendingCallMergeEffects`）
  和三个跨 TU 的函数声明；头里前向声明 `ConstraintsGenerator`。
- 然后把 `formatSimpleTypeForTrace` 起、`applyTransactionalCallSlotMergePolicy`
  止（985 行）移到 `ConstraintsGeneratorCallSlotMerge.cpp`；新 TU 需要
  `using namespace cg_detail;`。
- `ConstraintsGeneratorMerge.cpp` 1645 → 582 行（只剩 call-interface、候选记录、
  deferred 调用约束）。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

## Phase 6：ConstraintsGenerator.h 瘦身（1653 行）

### 第 22 步：数据类型与 visitor 定义移出主头

- 10 个纯数据 nested 结构体（`DeferredCallConstraint`、`ReturnValueMergeCandidate`、
  `DeferredPtrAdd`、`StructPtrSlotMergeCandidate`、`StructFieldSlice`、
  `StructFieldFollowupMergeCandidate`、`CallArgStructPtrMergeCandidate`、
  `CallSlotMergeDecision`、`MergeJournalEntry`、`ListMergeGroupState`）和
  顶层 `InstantiationProvenance` 移到
  `include/notdec/TypeRecovery/mlsub/ConstraintsGeneratorTypes.h`；
  类内保留 `using X = ::notdec::mlsub::X;`，`ConstraintsGenerator::X` 引用不变。
- `MLsubVisitor` 从类内定义改成类内前向声明 + 类外定义，完整定义移到
  `include/notdec/TypeRecovery/mlsub/MLsubVisitorImpl.h`；`ConstraintsGenerator.cpp`、
  `MLsubVisitor.cpp`、`MLsubVisitorStorage.cpp` 各自包含该头。
- `MLsubInternal.h` 顶部过时的"单文件分组"说明更新为当前按职责拆分的布局。
- 头文件 1653 → 1529 行。

验证：小样例与 fortune 四件套逐字节一致；`ctest -j 16` 51/53。

## 结论

四个目标文件全部拆完，`ConstraintsGenerator.h` 瘦身，拆分后的布局：

| 维度 | 拆分前 | 拆分后 |
| --- | --- | --- |
| `MLsubSupport.cpp` | 4048 | `MLsubTiming`(253) / `MLsubSemanticInputs`(1533) / `MLsubIRHelpers`(759) / `MLsubReports`(972) / `PNDiffSupport`(465) / `MLsubPolicyConfig`(439) / `MLsubPolyMarking`(104) |
| `ConstraintsGenerator.cpp` | 3362 | `ConstraintsGenerator`(710) / `MergeList`(527) / `ValueIndex`(343) / `FieldMerge`(934) / `MergeScope`(1126) / `Support`(336) |
| `ConstraintsGeneratorMerge.cpp` | 2022 | `CallSlotMerge`(1065) / `StructSlotMerge`(456) / `Merge`(582) + `CallSlotMerge.h` |
| `MLsubRecovery.cpp` | 3884 | `MLsubRecovery`(791) / `MLsubOverrides`(821) / `MLsubBottomUp`(700) / `MLsubPrepareSCC`(777) / `MLsubGenTypes`(501) / `MLsubTypeOutput`(409) / `MLsubPolyEvidence`(304) |
| `MLsubVisitor.cpp` | 2459 | `MLsubVisitor`(991) / `MLsubVisitorStorage`(1553) |
| `ConstraintsGenerator.h` | 1653 | 1529 + `ConstraintsGeneratorTypes.h` + `MLsubVisitorImpl.h` |

拆分后最大的实现文件 1553 行，四条线（约束生成 / 合并策略 / 语义输入 / 报告输出）
各自有独立文件，不再互相踩文件。

验证（每一步都执行）：

- 构建：`cmake --build build --target notdec -j 16` 通过；最后一次全量 clean 构建
  `cmake --build build --target all -j 32` 73.35s 通过（213 个目标）。
- 小样例 `test/type-recovery/llvm-ir/cases/10_BottomUp1.ll`
  （`--tr-level=2 -g --work-dir`）四件套与拆分前逐字节一致：
  `ValueTypes 38db8756…`、`ValueHTypes 90351463…`、`ImportantHTypes cf4bb393…`、
  `VarOrigins 2694c204…`。
- fortune（`/sn640/notdec-interactive/fortune`，list 模式）四件套与拆分前逐字节一致：
  `ValueTypes 31e8c703…`、`ValueHTypes ccbcc3bd…`、`ImportantHTypes 7bf2a73c…`、
  `VarOrigins efadd29b…`。
- `ctest --test-dir build -j 16` 51/53，失败项仍是拆分前就存在的
  `structuring-smoke`、`sailr-bench2-migration`。

后续可做（不在本次范围）：`MLsubSemanticInputs.cpp`(1533) 再切"覆盖校验 /
extra-constraint 应用"；`MLsubVisitorStorage.cpp`(1553) 再切 storage slot / bytes
解码；`ConstraintsGenerator.h` 剩余部分是类的数据模型和 API，再瘦身需要 pimpl。
