# 交互式类型恢复：自动/列表模式与 JSON 语义输入

## 用户原始 prompt

> 对，没错。把上面的规划落成 logs/ 下的 plan 日志，然后启动一个goal开始实现吧

相关前置需求：

> “4. 本文不展开的部分”这部分去掉，第一点前面的一小段总述的话也去掉。然后，接下来详细规划一下这两点怎么实现吧

## 目标

实现已经讨论确认的两块内容：

1. **自动/列表两种模式**：自动模式保留现有启发式钩子，边跑边选合并，最后导出合并列表；列表模式只读合并列表，先把列表中的节点合并到代表元，再开始加约束，关闭所有启发式钩子，只保留 reverse-edge。
2. **JSON 语义输入**：提供一个根配置入口，按路径引用现有的多态函数、PNDiff、额外约束、summary/signature 等 JSON 文件；第一版只支持 JSON，YAML/TOML 后续作为导入格式。

本轮不做：快照增量、撤销日志、模块划分、simplification 算法改动、binarysub 求解语义改动。

## 已确认的设计约束

- 合并用等价类表达，代表元选组内最小变量 ID；不允许跨 level、跨 size、跨分析单元合并。
- 自动模式的合并列表只是候选，不要求第一遍定稿；列表模式可以随时修改列表并重跑。
- 列表模式保留 reverse-edge，包括现有门控；它不属于合并列表。
- 导出合并列表时，导出“含启发式 merge 的最终整类”，纯 reverse-edge 形成的类不导出。
- 根配置与同名环境变量冲突时，配置优先并打印 warning；作为迁移期行为。
- JSON 根配置只做清单和路径引用，不重新发明现有文档 schema；不引入新的 manifest/hash。
- 第一版不做精确的节点表/全图预创建；只预创建合并列表涉及的节点。

## 阶段 A：自动/列表模式

### A0. 稳定值标识

目标：让合并列表引用 IR 值，而不是某次运行里的变量指针或变量 ID。

- 复用 checkpoint 已有的 `ValueSelector`（kind + stable + type）和 `makeValueSelector`。
- 把 selector 定义、构造和解析抽到共享位置，避免合并列表依赖 checkpoint 序列化代码。
- 增加从 `SimpleType` 节点反查 canonical selector 的 helper：通过 V2N/OriginalVariableSources 收集值，取最小 selector；纯 synthetic 节点第一版报不支持。
- 验收：V2N 条目 round-trip；重复、歧义、解析不到都明确报错。

### A1. 自动模式导出合并列表

目标：自动模式行为不变，结束时导出启发式合并的等价类列表。

- 在 `onVariableMerged` 观察 merge，过滤 `ReverseEdgeRule`。
- 增加事务感知的合并记录：begin/record/commit/rollback；只把 commit 的 merge 写入列表，避免 call-slot 等回滚尝试污染列表。
- 按事件做并查集，输出 group；组内、组间按 selector 排序。
- 导出“含启发式 merge 的最终整类”，纯 reverse-edge 类不导出。
- 临时 CLI 入口导出列表；默认行为不变。
- 验收：回滚 merge 不出现；导出稳定；自动模式输出与改动前一致。

### A2. 列表模式

目标：只读合并列表，前置合并，关闭启发式钩子。

- 加载合并列表 JSON，解析 selector 到当前 IR 值，再解析到 SimpleType。
- 校验：唯一解析、同 level/size/generator、组间闭包、代表元最小 ID；跨 level/generator 整组拒绝。
- 拆分 `createFunctionNodes` 为“只建节点”和“加 function-type 约束”两步；在两者之间应用合并列表。
- 前置合并用纯 union：设置 mergedInto、移动 V2N、记录 PNDiff 待统一项；此时没有 bounds，不做约束重放。
- PNDiff unification 在 PNI 节点存在后、`PG.solve()` 前统一施加。
- 关闭启发式钩子：
  - `configureConstraintContext` 不安装 same-level/bound-evidence/nested-rewrite 钩子；
  - `ConstraintsGenerator::run` 跳过 call-slot、load-store、field-followup、two-round recheck、early call merge；
  - `MLsubRecovery::bottomUpPhase` 跳过 post-summary call/field merge。
- 保留 reverse-edge 和现有门控；加诊断计数，列表模式下启发式入口应为 0。
- 验收：空列表 + 关启发式是干净基线；自动列表重放与自动模式可比；跨 level 拒绝；打乱列表顺序结果一致。

### A3. 验证

- 单元：selector round-trip、列表 parse/validate、重复/跨 level/跨 generator。
- 小样例：`10_BottomUp1.ll`、两参数合并、多态调用点。
- A/B：自动导出 → 列表重放，比较 ValueTypes/ValueHTypes/ImportantHTypes/VarOrigins、node/edge、时间、RSS。
- 真实切片：Redis/tmux 选一小部分函数。

## 阶段 B：JSON 语义输入

### B1. 根配置

- 增加根配置入口（临时 CLI `--interactive-config=<path>`）。
- 根配置字段：version、mode、functions、extra_constraints、summary_override、signature_override、pndiff、merges；路径相对根文件解析。
- 缺省 section 回退现有环境变量并 warning；未知 key 报错；配置与环境变量冲突时配置优先并 warning。
- 第一版只支持 JSON；不引入新 hash/manifest；现有 extra constraints 的 ir_anchor 继续生效。
- 验收：配置路径能复现 env 路径的输出；错误路径明确。

### B2. 加载顺序与现有 loader 改造

- 根配置必须在 `PolymorphicMarkingPass` 之前加载，因为 marking 需要多态/summary 信息。
- 在 main 加载 IR 后、build_passes 前解析根配置；通过 DecompileConfig/PassEnv 注入 MLsubRecovery。
- 拆 `loadPolyPolicyConfig` / `loadPNDiffPolicyConfig` 为“解析 content/path”+“从配置或 env 取 path”；缓存解析结果。
- 把 MLsubRecovery 里直接从 getenv 初始化 summary/signature/extra 的成员改为构造后注入。
- `PolymorphicMarkingPass` 的 `loadOverridesAndPrimitives` 改为读取注入后的文档。
- 验收：marking、SCC、constraint 三个阶段看到同一份配置。

### B3. 迁移与验证

- 先接 functions、extra_constraints、summary_override、signature_override、pndiff、merges 六个 section。
- 验证 env 跑法与配置跑法一致；缺文件/未知 key/重复 section 报错；mode=list 时缺少 merges 报错，空列表可运行。
- 之后再考虑把更多语义 env 开关收进配置，不在本轮铺开。

## 风险

- 事务回滚事件遗漏，导致合并列表包含未生效的 merge。
- 前置合并与 function-type seed 约束的顺序；拆不干净会产生小范围重放。
- PNDiff unify 时机与 SimpleType 前置合并不一致。
- 列表模式漏关某个启发式入口，导致 A/B 不可比。
- selector 在多值节点上不唯一；需要 canonical 规则和明确错误。
- 根配置加载晚于 marking pass，导致多态标记看不到配置。

## 实施记录

（实现过程中在底部追加，记录已提交事实、验证命令和结果。）

## 实现记录（2026-11-18）

### A0：稳定值标识

- 提交 `f5fb44c2`：新增 `include/notdec/TypeRecovery/mlsub/ValueSelector.h` 和
  `src/TypeRecovery/mlsub/ValueSelector.cpp`，把 checkpoint 的
  `ValueSelector`、`makeValueSelector`、`sameExtValue`、`tryResolveValueSelectors`
  抽成共享实现；checkpoint 保留一个报错即 abort 的薄 wrapper。
- `src/CMakeLists.txt` 增加 `ValueSelector.cpp`。
- 验证：`cmake --build build --target notdec-typerecovery -j 8` 通过。

### A1：自动模式导出合并列表

- 提交 `f10973ff`：新增 `MergeList.h/.cpp`；`ConstraintsGenerator` 增加事务感知的
  merge journal，过滤 `ReverseEdgeRule`；自动模式结束时按 SCC 导出合并列表。
- 临时 CLI：`--emit-merge-list=<path>`。
- 小样例 `10_BottomUp1.ll`：导出 1 组，列表模式可重放；带/不带导出的输出 IR 相同。
- 验证：`notdec test/type-recovery/llvm-ir/cases/10_BottomUp1.ll --tr-level=2
  --emit-merge-list=/tmp/notdec-merge-list-10b.json` 成功；与无导出运行输出一致。

### A2：列表模式与前置合并

- 提交 `d7a849e1`：
  - `--merge-mode=auto|list`、`--merge-list=<path>`；
  - 列表项按 `unit`（SCC 名）路由到 generator；
  - `createFunctionNodes` 拆成节点创建 + function-type seed 约束，列表模式在两者之间
    预创建合并目标并纯 union；
  - 列表模式关闭 same-level / bound-evidence / nested-rewrite 钩子，跳过 call-slot、
    load-store、field-followup、two-round、early-call、post-summary 策略；
  - 保留 reverse-edge 及现有门控；
  - `MergeListGroup` 增加 `unit` 字段，导出时写入。
- 验证：
  - `cmake --build build --target notdec -j 8` 通过。
  - 自动模式与基线 worktree `/tmp/notdec-baseline`（`e2fb5c56`）在
    `02_ConstantAddr1`、`08_Memory1`、`14_Equality1`、`16_Poly1` 上四份类型输出
    逐字节一致，说明自动模式未被改动。
  - 自动导出 → 列表重放在 `10_BottomUp1`、`02_ConstantAddr1`、`08_Memory1`、
    `14_Equality1`、`20_PointerAnalysisFieldCycle` 上四份类型输出逐字节一致。
  - `16_Poly1` 只有变量名不同（`'k` vs `'j`），归一化后 `ValueTypes`/`ValueHTypes`/
    `ImportantHTypes` 一致；`VarOrigins` 的 canonical origin 因代表元 ID 不同而不同。
  - `fortune.o3.wasm.ll`：11 个 SCC；自动模式导出 12 组、139 个 journal event；
    列表模式预合并 139 对，但 `ValueHTypes` 出现结构差异（不是单纯变量重命名），
    说明在真实多 SCC/多 merge 场景下“前置 union 与 late merge 等价”尚未成立。
- 当前判断：分歧可能来自
  1. PNDiff solve 在 auto 中晚于启发式 merge，而列表模式在 PNDiff 之前合并；
  2. 导出的 anchor 只保留每个 root 的一个代表，丢失了 merge 当时的类成员关系；
  3. reverse-edge 在两种模式下与 heuristics 的交互顺序不同；
  4. 前置合并改变了约束/结构节点 hash-consing 的中间顺序。
- 处理：默认仍为 auto，列表模式只在显式 `--merge-mode=list` 时启用；先暂停进入 B，
  需要先定位 `fortune` 的结构差异是列表不完整、PNDiff 耦合还是真正的非交换性。

### 追加诊断：top-level merge 过滤

- binarysub 提交 `f210fee`：`MergeEvent` 增加 `topLevel`，`MergeDepth == 1` 时为 true，
  用来区分 host/constrain 直接请求的 merge 和重放 bounds 时递归排队出来的 merge。
- 列表导出只记录 top-level、非 reverse-edge 的 merge。
- `fortune.o3.wasm.ll` 重新导出：10 组、82 个 event（此前 12 组、139 个 event），
  列表模式预合并 82 对；`ValueHTypes` 仍然出现结构差异。
- 小样例 `10_BottomUp1`、`02_ConstantAddr1`、`08_Memory1`、`14_Equality1`、
  `20_PointerAnalysisFieldCycle` 仍然是自动/列表四份类型输出逐字节一致。
- 结论：分歧不只是“递归 merge 被冻结”造成的；top-level 启发式 merge 的前置施加本身
  仍可能在真实多 SCC 用例上改变约束传播结果。下一步需要同一份列表的 late-apply 对照，
  才能区分“列表不完整”与“前置时机不可交换”。

### 追加诊断：late-apply 与 synthetic node

- 提交 `a0427a49`：
  - 新增 `--merge-apply=late`：列表模式不在约束前 union，而是在 `bottomUpPhase`
    结束后用 `merge_variable_into` 逐组施加，用于 early/late/auto 三方对照；
  - `SCCData` 增加 `UnitKey`（函数名排序后拼接），合并列表的路由从 `SCCName`
    （`Data.Nodes` 顺序）改为 `UnitKey`。原因是 `SCCName` 的顺序随构建/遍历变化，
    持久化列表跨进程会找不到 unit。
- 小样例：`10_BottomUp1`、`02_ConstantAddr1`、`08_Memory1`、`14_Equality1`、
  `20_PointerAnalysisFieldCycle` 上 auto/early/late 四份类型输出逐字节一致；
  `16_Poly1` 只有变量名差异，归一化后一致。
- `fortune.o3.wasm.ll`：
  - top-level 列表（10 组、82 event）：early 与 late 都与 auto 出现结构差异；
  - 用 `VarOrigins.txt` 提取最终等价类：auto 52 类，late 57 类，只有 32 类相同；
  - 用包含递归 event 的旧列表（12 组、139 event）late 施加：类数回到 52，但仍只有
    32 类相同，auto-only 3 类、late-only 4 类；
  - 差异类里包含 `<unknown>` 成员，即没有 `ExtValuePtr` 的 synthetic variable。
    当前合并列表只能引用 value-backed 节点，涉及 synthetic variable 的 merge 在导出
    时被跳过，重放自然无法恢复同一等价类。
- 当前判断：
  1. 已确认一个具体缺口：synthetic variable 没有稳定 selector，无法进入合并列表；
  2. 前置时机/PNDiff 仍可能是额外因素，但在 synthetic 缺口补上之前无法干净判断；
  3. `--merge-apply=late` 作为通用诊断保留，默认仍是 early，auto 仍是默认模式。
- 下一步需要决定：为 synthetic node 引入稳定键（节点表/创建点键），还是承认列表模式
  只能覆盖 value-backed 合并、把 auto 保留为权威路径。暂不继续 B。

### 追加诊断：synthetic merge 的数量与类型

- 提交 `8a2923a3`：导出合并列表时统计并报告“没有稳定 value key 而跳过”的 merge；
  `NOTDEC_MERGE_JOURNAL_DIAG=1` 打印每个跳过事件的变量 id/level/size/bound 数。
- `fortune.o3.wasm.ll` 自动模式结果：
  - 10 组、82 个 journal event；
  - **9 个 top-level merge 因 from/into 都没有 `ExtValuePtr` 被跳过**；
  - 9 个事件的 origin 全部是 `host_merge_call`；
  - 被跳过的两侧都是 lvl=0、size=32 的变量，一侧通常 lb=0/ub=0，另一侧
    lb=0..1/ub=9..175，符合跨 SCC 调用槽/摘要实例化产生的 synthetic variable。
- 这解释了为什么列表模式最终等价类与 auto 不同：合并列表只覆盖 value-backed
  节点，跨 SCC 调用槽的一部分 merge 根本没有进入列表。
- 下一步的两个候选：
  1. 为 call-slot synthetic 两侧引入“调用点 + slot + 侧”的稳定键（针对性较强）；
  2. 为所有 synthetic variable 引入创建点稳定键/节点表（更通用，但工作量大）。
  当前不继续 B。

### 追加诊断：mergedInto 链搜索

- 提交 `c0577c5d`：`ChooseAnchor` 不再只看 `V2N.rev()` 的精确根键，而是沿 `mergedInto`
  链查找属于该侧的成员，避免 call-slot 事务中 V2N 尚未搬移键时误判为 synthetic。
- `fortune` 结果不变：仍然 9 个事件没有 anchor，说明这 9 个事件的两侧确实没有
  value-backed 成员，而不是 V2N 键位置问题。
- 小样例 `10_BottomUp1` 的 auto/list 四份类型输出仍逐字节一致。

### 调研：unknown 节点的来源

- 当前唯一稳定键是 checkpoint 的 `ValueSelector`（`kind + toStableString + LLVM type`），
  它标识 `ExtValuePtr`，不是 `SimpleType` 节点；节点本身只有 run-local 的
  `VariableState.id`。`buildMergeList` 只能从 V2N 里挑一个 value selector 当 anchor。
- `fortune.o3.wasm.ll` 自动模式最终图：
  - 52 个 UType 类、185 个成员；
  - 52 个 `<unknown>` 成员条目，去重后 37 个 unknown variable id；
  - 28 个类含 unknown 成员，10 个类完全没有 value-backed 成员；
  - 但 top-level heuristic merge 里只有 9 个事件因两侧都无 anchor 被跳过。
- 用 `BINARYSUB_TRACE_VAR_SITES=1` 记录创建点（binarysub `ae0e2fc`）：
  - `vs#187`、`vs#332`、`vs#82` 来自
    `ConstraintsGenerator::convertSimpleTypeVal`（MLsubRecovery.cpp:3774），
    对应实际 IR 值 `i32 %1`、`%57 = call i32 @malloc(i32 800)`、`i32 %_arg_5`；
  - 其余被跳过的 id（如 2449、2583、2595、2597、2617、2619、2739、2576、2601）
    来自 `TypeGraphInstantiator::instantiate`（binarysub-core.cpp:2503），
    即跨 SCC 摘要实例化复制出的变量。
- 结论：
  1. unknown 不是单一来源，至少分“实际 IR 值但当前 generator 的 V2N 里找不到 anchor”和
     “summary instantiation 复制变量”两类；
  2. 对第一类，IR 稳定键其实存在（值就是 `%1`/`%_arg_5`/`%57`），问题更像是节点与
     V2N 的对应跨 generator 丢失，可能可以用全局 value 索引或创建时记录 key 解决；
  3. 对第二类，必须把“实例化调用点 + 源变量 key + target level”带进 `instantiate`，
     才能给复制变量稳定键。
- 因此“给所有 unknown 简单配一个键”不成立；可行的缩小版是 B-lite：只给已知会参与
  merge 的创建点配 provenance key，第一类先补 value key，第二类补 instantiation key。

### 实现：pseudo value 与 synthetic merge anchor（`b1a53997`）

- `MergeList.h`：新增 `PseudoValueKind` / `PseudoValue`，`MergeListGroup` 增加
  `pseudoMembers`；`MergeList.cpp` 读写可选 `pseudo_members` 数组。
- `ConstraintsGenerator`：新增 append-only 的 `NodeValues` / `NodePseudoValues`
  反向索引，以及 `registerNodeValue`、`registerPseudoValue`、`findRealAnchor`、
  `findPseudoAnchor`、`findPseudoNode`。索引不随 merge 搬移，查询时沿
  `mergedInto` 链解析，因此不需要事务日志。
- `createNode` 和 `convertSimpleTypeVal` 的 Argument/Instruction 分支登记真实值；
  `MLsubRecovery::bindSummaryPseudoValues` 在 `instantiate_type_graph` 之后按
  “调用点稳定串 + 结构路径”给复制变量登记 `summary_copy` pseudo value。
- `buildMergeList` 使用反向索引选 anchor：真实值优先，没有真实值时用 pseudo
  value；`findRealAnchor` 先用 V2N 的原始 target 校验值仍属于该侧，避免 remap
  后的陈旧 value 把两个类连在一起。
- 列表模式：带 pseudo 成员的组不能在前置 union 阶段出现，改为在
  `bottomUpPhase` 之后调用 `applyLateMergeGroups(OnlySynthetic=true)`；真实组仍然
  前置 union。`--merge-apply=late` 仍保留为全量 late 诊断。
- 诊断：`PseudoKeyCollisions` 统计同一 pseudo key 落到不同节点的情况。

验证：

- `fortune.o3.wasm.ll --emit-merge-list`：91 个 top-level event，0 skipped，
  11 个组，其中 5 个组带 pseudo 成员（共 9 个 pseudo member）。
- 同一列表 list early：pre-merge 11 对，late-merge 71 对，failed=0。
- 但最终 `VarOrigins.txt` 仍是 auto 52 个 `ut#` 块、list 57 个；说明“补全
  anchor”还不足以让列表模式复现 auto，仍需查组内 anchor 是否跨了 auto 的
  最终类，以及 late 施加时序的影响。
- `10_BottomUp1` auto/list 四份输出逐字节一致；`16_Poly1` 仅变量名
  `'k`/`'j` 与代表 origin 不同，归一化后的 ValueTypes/ValueHTypes/ImportantHTypes
  一致。

### B1：根 JSON 语义配置（`e7ef2651`）

- 新增 `include/notdec/cli/SemanticConfig.h` 与 `src/cli/SemanticConfig.cpp`：
  - 根字段：`version`、`mode`、`functions`、`extra_constraints`、
    `summary_override`、`signature_override`、`pndiff`、`merges`；
  - 只接受 version 1；未知顶层 key、缺失引用文件、`mode=list` 缺少
    `merges` 都直接报错；
  - 相对路径相对根文件目录解析，并检查文件存在。
- 新增 CLI `--interactive-config=<path>`，在 `parseCommandLine` 与
  `validateOptions` 之间加载/应用，保证 marking pass 和后续 loader 看到同一份输入。
- `applySemanticConfig` 当前是第一版 hand-off：把六个 section 写入现有
  `NOTDEC_POLY_FUNCS` / `NOTDEC_EXTRA_CONSTRAINTS` / `NOTDEC_SUMMARY_OVERRIDE` /
  `NOTDEC_SIGNATURE_OVERRIDE` / `NOTDEC_PNDIFF_POLICY_OVERRIDE` 以及
  `Options::useMergeList` / `mergeListPath`；配置优先，环境变量或命令行冲突时
  warning。`functions` 同时打开 `NOTDEC_POLYMORPHIC_FUNCTIONS=1`。
- 备注：这是 B1 的兼容层，还没有把 `loadPNDiffPolicyConfig` / summary /
  signature loader 拆成“content + path”注入；后续 B2 再做。

验证：

- `10_BottomUp1.ll` 用根配置 `mode=list` + `merges` 运行，四份类型输出与
  auto 逐字节一致。
- `10_BottomUp1.ll` 的 `summary_override` 分别用 env 和根配置运行，四份类型输出
  逐字节一致。
- 错误路径均返回 1：未知 key、缺 version、`mode=list` 缺 `merges`、引用不存在的
  `merges` 文件。

### B2：summary/signature/extra 显式注入（`9b0381f7`）

- `Options` 增加 `summaryOverride` / `signatureOverride` / `extraConstraints`；
  `parseCommandLine` 仍从旧的 env 读取作为默认值，根配置通过
  `applySemanticConfig` 覆盖它们。
- `PipelineOptions` / `PassEnv` 增加对应字段，`DecompileConfig::build_passes`
  把 `Options` 复制到 pipeline，`PassEnv::prepareTypeRecoveryContext` 调用
  `MLsubRecovery::setSemanticInputFiles`。
- `MLsubRecovery` 的 `SummaryFile` / `SignatureFile` / `ExtraConstraintsFile`
  从 `const char*` 改成 `std::string`，不再在成员初始化时读 env；
  `loadOverridesAndPrimitives` 和 extra-constraint 校验改成空值判断。
- `OptionsValidation` 的 extra-constraint 检查改为读 `Options`，因此
  `--interactive-config` 和旧 env 走同一套校验。
- 仍未显式注入：`functions` / `pndiff` 仍通过 `applySemanticConfig` 写 env
  （`NOTDEC_POLY_FUNCS` / `NOTDEC_PNDIFF_POLICY_OVERRIDE`）；B2 的这两项留到
  下一次拆分 loader。

验证：

- `10_BottomUp1.ll`：`NOTDEC_SUMMARY_OVERRIDE` 与根配置 `summary_override`
  四份类型输出逐字节一致。
- 根配置 `extra_constraints` 在非 frozen `.ll` 上返回 1，校验生效。
- 默认 auto 在 `02_ConstantAddr1`、`08_Memory1`、`10_BottomUp1` 上四份输出与
  旧 baseline 逐字节一致。

### B2 完成：functions / pndiff 路径注入（`fbb38561`）

- `Options` 增加 `polyFuncs`、`polyFuncsEnabled`、`pndiffPolicy`；
  `parseCommandLine` 从旧 env 读取作为默认值，根配置覆盖。
- `SemanticConfig::apply` 不再写 env，直接写 `Options`。
- `PipelineOptions` / `PassEnv` / `MLsubRecovery::setSemanticInputFiles` 把六个
  section 全部传到 type recovery。
- `MLsubSupport.cpp` 增加进程级覆盖 `setPolyFuncsOverride` /
  `setPNDiffPolicyOverride`；`loadPolyPolicyConfig` 和
  `loadPNDiffPolicyConfig` 优先使用覆盖路径，未设置时回退旧 env。
  这样 marking、SCC、constraint 三个阶段看到同一份配置，同时保留旧 env 跑法。
- 修正 `PassEnv::build_passes` 之前遗漏的字段复制；验证时先确认了“坏 summary
  文件”在 env 和根配置下都以同一错误 abort，证明路径确实被加载。
- 移除临时 `NOTDEC_SEMANTIC_DIAG` 输出。

验证：

- `10_BottomUp1.ll` 的 `functions` 分别用 env 和根配置运行，四份类型输出逐字节一致。
- `pndiff` 指向非法 JSON 时，根配置在 wasm 案例上以
  `invalid NOTDEC_PNDIFF_POLICY_OVERRIDE` abort，证明该 section 已生效。
- `summary_override` 指向非法 JSON 时，env 与根配置都 abort；合法 summary 的 env /
  根配置四份输出一致。
- 默认 auto 在 `02_ConstantAddr1`、`08_Memory1`、`10_BottomUp1` 上与旧 baseline
  四份输出逐字节一致。

### A2 诊断：列表模式差异来自重放时序（`f029a4f6`）

- 在 `buildMergeList` 增加 `NOTDEC_MERGE_JOURNAL_DIAG` 下的组级校验：把每个
  journal event 的两侧 anchor 重新 union 后，检查同一个导出组是否落到多个
  auto 最终 root。`fortune` 上没有任何 `[merge-list:group-roots]` 输出，说明
  11 个组都没有跨 auto 的最终类，anchor 选择本身是对的。
- 用空 merge list（`{"version":1,"groups":[]}`）跑 list 模式，最终 64 个 `ut#`
  块；带完整列表是 57 个；auto 是 52 个。
- 因此剩余差异不是“列表漏了某个 anchor”，而是前置 union / late 施加改变了
  后续 reverse-edge 和约束状态，auto 额外得到的 5 个合并没有在列表重放中
  重新产生。静态等价类列表本身不足以精确复现 auto 的求解轨迹。
- 结论：列表模式继续保留为实验路径；auto 仍是默认和权威输出。若以后要精确
  复现，需要记录并重放决策时序，而不是只记录最终等价类。

### A2 归因修正：先前的 “C 的边消失” 例子不成立（`dd5b96c8`）

- 先前用“merge(A,B) replay 触发 C，而 early union 不触发”解释差异，但没有证明
  为什么 C 的边会消失。这个例子不成立：如果 C 是独立 bound，early union 后它仍然
  会加到代表元上，reverse-edge 仍能看到它。
- 增加 `NOTDEC_MERGE_STATS=1`，按 `MergeOrigin` 统计包括递归和 reverse-edge 在内
  的所有 merge。`fortune` auto：
  - `host_merge_call` 52
  - `same_level_var_var_hook` 32
  - `bound_evidence_rescan` 55
  - `reverse_edge_rule` 5
  - total 144
- 导出的 top-level、非 reverse journal 是 91 个 event；因此 auto 还有
  5 个 reverse-edge merge 和约 48 个 `topLevel=false` 的递归/重放 merge 没有被
  导出。之前假设“递归 merge 会从 top-level 重新推出”，这个假设没有被验证。
- 增加 `NOTDEC_MERGE_JOURNAL_INCLUDE_REVERSE=1` 后导出 96 个 event、9 个组，
  list 最终仍是 57 个 `ut#` 块，没有回到 auto 的 52；更早把全部事件导出虽然
  类数回到 52，但只有 32 个类和 auto 相同。这说明不能简单把递归/reverse 事件
  都冻结成静态组。
- 目前能确认的是：列表只覆盖 91/144 个 merge，且递归/reverse 事件与中间图绑定；
  具体是哪 5 个净合并缺失，仍需按事件和最终类做逐项归因，不能再用示意性例子代替。

## 单一合并时机与实例化值引用（2026-11-19）

### 用户原始 prompt

> 对，就按推荐的方式来吧。第三节这个也可以按照推荐的做一下。
> 既然验证了这个性质之后，感觉没必要做这么多合并时机的选项，一些奇怪的不标准的时机的支持可以去掉？只留一个最合适的合并时机？怎么样最好？按照推荐的方式来吧。
> Terms里面有很多这种有英文标准名字的都去掉，直接用英文名。比如HType。

### 结论与设计调整

- 先前的 A/B 已确认：同一份合并列表在同一个合并实现下，值的直接合并可以提前；
  之前 `ValueTypes` 的差异主要是变量命名和共享，不是 Type graph 结构差异。
- 因此删除 `--merge-apply=late` 及 hybrid 时机，只保留一个 **Canonical merge point**：
  - Value variable 在 Visitor pass 和函数类型约束之前合并（Early merge）；
  - Summary copy 在 `instantiate_type_graph` 返回后、调用约束使用之前立即合并。
- 合并列表改为 version 2：每个 member 是 `ValueSelector` 加可选 `callsites` 栈，
  不再有 `pseudo_members` / `PseudoValue` / 结构路径来源键。
- Summary copy 的 provenance 由 binarysub 实例化 observer 提供：源节点属于被调
  generator，副本由调用方 generator 用 `(原值 selector, callsite stack)` 登记。
  Callsite 栈从外到内追加，支持嵌套实例化；字符串在写入 JSON 前转义非 ASCII 字节。
- 术语表改为英文标准名优先（HType、ValueTypes、VarOrigins、ValueSelector 等），
  并固定 `Callsite stack` 和 `Instantiated value reference`。

### 实现

- binarysub 子模块：
  - `bf02165`：`binarysub-core.h` 增加 `InstantiationObserver` 和带 observer 的
    `instantiate_type_graph` 重载（650-660 行）；`binarysub-core.cpp` 在
    `TypeGraphInstantiator` 中记录 variable copies（2509、2607-2620 行），
    顶层在实例化完成后回调（3792 行）。
  - `f3f31ef`：只有 observer 非空时才收集 variable copies，避免 auto 默认路径
    额外分配。
- 顶层 `7b41aadd`：
  - `MergeList.h` 新增 `MergeListMember`（27 行，`Callsites` 使用
    `llvm::SmallVector<std::string, 2>`，浅栈内联、深栈堆分配）和
    `ResolvedMergeGroup::Id`；
    `MergeList.cpp` 版本升到 2（19 行），读写可选 `callsites`，删除所有
    pseudo kind/`pseudo_members` 逻辑，并在写 JSON 前检查 UTF-8。
  - `ConstraintsGenerator.h/.cpp` 新增进程级 `InstantiationProvenance`、
    `getValueMembers`、`registerInstantiatedValue`（2996 行）、
    `findMergeAnchor`（3035 行）、`setMergeGroups`（3111 行）、
    `mergeListPair`、`applyPreMergeGroups`（3165 行）、
    `applyPendingInstantiatedMerge`（3245 行）和
    `validateInstantiatedMerges`（3290 行）；删除 `applyLateMergeGroups`、
    `registerPseudoValue`、`findPseudoAnchor`、`findPseudoNode`。
  - `MLsubRecovery.h/.cpp`：删除 `LateMergeList` / `bindSummaryPseudoValues`；
    `loadMergeList`（1521 行）把无 callsites 的 member 放进 `Real`，有 callsites
    的放进 `Instantiated`；实例化处安装 observer（1846 行），callsite 用
    `escapeNonAsciiForJson`（84 行）转义；`bottomUpPhase` 末尾调用
    `validateInstantiatedMerges`（2127 行）并报告
    `list mode instantiated-merged`（2121 行）。
  - `Options` / `PassManager` / `DecompilerContext` 删除 `--merge-apply` 和
    `lateMergeList` 全部管道。
- `Terms.md`：`cdc6b97c`，按英文标准名重写，去掉重复中文别名。

### 验证

- 构建：`cmake --build build --target all -j 8` 通过。
- 单测：`./build/bin/TypeBuilderTest` 9/9 通过；
  `./build/bin/ConstraintsGeneratorTest` 26/26 通过。
- `ctest --test-dir build -R 'notdec.type_recovery.(llvm_ir|realworld).tr_level_2'`
  2/2 通过。
- `fortune.o3.wasm.ll --emit-merge-list`：11 组、91 个 event、0 skipped、
  102 个 member（其中 9 个带 callsites）；示例：
  `free::arg0 callsites=[add_file::%bb.blk_exit119.i0]`。
- 同一列表 list 模式：`pre-merged 82`、`instantiated-merged 9`，共 91 对；
  `ValueTypes` 57 个 `ut#`（auto 52），符合关闭启发式合并的预期。
- 只含 instantiated member 的组：`pre-merged 0`、`instantiated-merged 2`。
- 打乱组/成员顺序：`ValueTypes.txt`、`ValueHTypes.txt`、`VarOrigins.txt`
  与未打乱运行逐字节一致。
- 把某个 callsite 改成不存在的值：以
  `Error: 1 instantiated merge-list member(s) were never created` 报出
  `free::arg0 ... group=g1` 并 abort。
- version 1 列表：报
  `uses format 1, which has no stable instantiated-copy naming; regenerate it`
  并 abort；`--merge-apply=late` 现在是未知参数。
- 小样例 auto/list A/B：`02_ConstantAddr1`、`08_Memory1`、`10_BottomUp1`、
  `14_Equality1`、`20_PointerAnalysisFieldCycle` 四份输出逐字节一致；
  `16_Poly1` 仅变量名和代表 origin 不同。
- 默认 auto 在 `02_ConstantAddr1`、`08_Memory1`、`10_BottomUp1` 上与
  `/tmp/notdec-baseline` 四份输出逐字节一致。
- 根配置 `mode=list` + `merges` 在 `10_BottomUp1` 上正常加载新列表。
- 非 UTF-8 callsite：auto 导出不再触发
  `llvm::json::Value` 的 invalid UTF-8 assertion；同一条字符串在 list 模式
  可逐字节复现。

### 计划调整

- 旧的 `pseudo_members`、`--merge-apply=late`、`bindSummaryPseudoValues`
  记录保留为历史；本节的实现取代它们。
- 旧版本合并列表不再兼容，需要从 auto 重新导出。

## 2026-11-19 追加：Merge list 按最终等价类导出

用户原始要求：

> 怎么说得这么复杂，我的理解是，就导出就行了。本来我们导出也是必须按照
> 等价类导出的，把他们自然加进来。如果和之前是同一个等价类的话，自然就
> 放进去了。感觉也没必要有任何独立处理的部分。为了简化的话，全都合并起来
> 吧？理论上语义是完全一致的？

### 问题

`MergeEvent.topLevel` 只表示“host/constrain 直接请求”还是“重放另一个
merge 的 bounds 时排进来的”。`recordMergeJournalEvent` 之前只记录
`topLevel=true` 且非 reverse 的事件；`buildMergeList` 每个事件又只取
每侧一个 anchor（`findMergeAnchor`）做 union-find。

fortune 源码 IR 实测：

- Auto 共 135 个 merge：top-level 非 reverse 92 个，recursive 非 reverse
  35 个（13 same-level + 22 bound-evidence），reverse 8 个（4 top + 4
  recursive）。
- List 的 `pre-merged` 正好是 92，说明 top-level 决策都已记录；缺口是 35
  个 recursive 非 reverse，减去 List 多出的 1 个 reverse，差 34。
- `MergeEvent` 原注释假设 recursive 可以重算；List 把所有 merge 提前到
  canonical merge point 后，原来的 bounds 不存在，假设不成立。
- 即使把 recursive 事件也记录，只取 anchor 仍不能重建完整等价类；按最终
  等价类导出才是正确模型。

### 实现

- `external/binarysub/include/binarysub/binarysub-core.h`：更新 `topLevel`
  注释，说明等价类导出必须记录 recursive merge。
- `include/notdec/TypeRecovery/mlsub/ConstraintsGenerator.h`：
  - `MergeJournalEntry` 只保留 `From`、`Into`、`Origin`，删除
    `FromAnchor`/`IntoAnchor`；
  - 删除 `MergeJournalSyntheticSkipped`、`findMergeAnchor` 声明。
- `src/TypeRecovery/mlsub/ConstraintsGenerator.cpp`：
  - `recordMergeJournalEvent` 记录**所有** committed merge，不再按
    `topLevel` / `ReverseEdgeRule` 过滤，也不再要求 anchor；
  - `buildMergeList` 先收集事件涉及的最终 root，再一次性从 `NodeValues`
    和 `InstantiationProvenance::ByNode` 收集该 root 的所有 member
    （含 callsite 栈），按 root 导出完整等价类；
  - 删除 `findMergeAnchor` 和 anchor union-find。
- `src/TypeRecovery/mlsub/MLsubRecovery.cpp`：导出日志去掉 skipped 计数。

设计含义：Merge list 就是最终等价类；host、same-level、bound-evidence、
reverse-edge、recursive 都只是同一等价类里的边，不再区分。List 把这些类
提前合并，reverse-edge 仍在本地运行；如果类已经闭合，它不会引入跨类的新
合并。

### 验证

- `cmake --build build --target all -j 8` 通过。
- `ConstraintsGeneratorTest` 26/26，`TypeBuilderTest` 9/9。
- `ctest -R 'notdec.type_recovery.(llvm_ir|realworld).tr_level_2'` 2/2。
- fortune 源码 IR（33 函数，去 debug + 类型名匿名化）：
  - Auto：19 group、139 journal event、158 member；List：135 pre + 4
    instantiated。
  - `ut#`：auto 33，list 35。
  - truth：coverage 33/1159，bad_unions 0，fragmented_nodes 8，merged 139，
    与 auto 的 8/139 一致。
  - Debug IR 与 stripped IR 同列表：2438 个共同 label，0 个 UType 变化。
  - Auto 与 List 有 2 个 label 的显示不同：`@Fortfile` 展开 vs 共享
    `@u20`，`add_dir::%child` 展开 vs 共享别名；类型结构相同，是共享/代表
    元编号差异，不是类型语义差异。
- 旧列表不需要迁移：新代码重新导出即可；旧列表仍可读，但只包含 top-level
  等价类，效果是旧的 40 个 `ut#`。

### 计划调整

- 原“只记录 top-level、recursive 可重算”的方案被本节取代。
- 不再需要 `NOTDEC_MERGE_JOURNAL_INCLUDE_REVERSE` 这类分事件类别的导出
  开关；列表就是等价类。

## 2026-11-23 追加：交互式接口冒烟测试与错误路径收尾

在 `/sn640/notdec-interactive/fortune` 上跑通整条工作流（prepare/truth/auto/
list/truth-list/compare/catalog/decompile/overlay）后，修掉两处交互体验问题：

- 语义输入文件的校验错误（`failSignatureOverride`/`failExtraConstraints`/
  `failPolyPolicy`/`failPNDiffPolicy`）和 merge-list 校验错误（`loadMergeList`、
  `mergeListPair`、`applyPreMergeGroups`、`applyPendingInstantiatedMerge`）
  原来是打印后 `std::abort()`，交互循环里一个拼写错误就会得到 core dump 和
  栈回溯。现在打印后 `std::exit(1)`，退出码 1、无栈回溯。
- override 文件里“本模块没有这个函数”的 warning 原来逐条打印（fortune 每次
  19 行），现在只保留前三个样本并在循环结束时汇总一行：
  `Warning: MLsub summary override: 19 function(s) not present in this module
  (first: calloc, fclose, regexec)`。

验证：

- `cmake --build build --target notdec -j 8` 通过。
- `ctest -j 4`：51/53（两个既有失败不变）。
- 非法 merge-list（把成员改成 `@NoSuchGlobal`）：退出码 1，日志以
  `Error: value selector not found in current IR: @NoSuchGlobal` 结束，无栈回溯。
- fortune `make round00` 退出码 0，auto/list 指标与改动前一致；`make catalog`
  正常重生成（此前 `-o /dev/null` 被输出层拒绝，catalog 实际未更新）；
  `make decompile` 得到 7 条命名应用、0 条诊断、`clang -fsyntax-only` 通过。

