# 外部 debug 类型表：让评分跑在无 debug 的 IR 上

## 用户原始 prompt

> 再交互式带我体验一下这个整个流程，我还是没什么感受。通过选择题的方式向我介绍当前交互式的流程以及背后的设计理念吧

追问：

> 我们不是不会改变IR吗？不能把input.ll的值映射到debug.ll上，然后获取对应的调试信息吗？

> 要不直接改一下吧，看看能不能改成这个方案？

## 目标

当前 `--merge-eval-dir` 的评分器（`MergePolicyEval`）在构造时直接读当前
module 的 DI 元数据，所以只有带 `!dbg` 的 IR 能算 coverage / bad_unions /
fragmentation。要评估真正被交付的无 debug IR，只能把同一份配置在 truth IR 上
重跑（工作区里的 `make truth-list`），这是权宜方案。

本轮把评分和"跑在哪个 IR 上"解耦：

- 任何 `--merge-eval-dir` 运行同时导出一张 **oracle 表**
  （`<dir>/oracle.json`）：稳定 selector -> debug 类型。
- 新增 `--merge-eval-oracle=<path>`：加载外部表，跳过当前的 DI 读取，直接在
  当前 module 的恢复图上评分。
- 于是 `make list`（跑 `input.ll`）也能得到 coverage / bad_unions，
  `make truth-list` 退化为对照。

## 设计

### 稳定键

`ValueSelector` 是 `(kind, stable, type)`；`type` 是 IR 类型的打印文本。由于
`input.ll` 把 3 个聚合类型名匿名化了，跨 IR 时 `type` 会不同（`%struct.timespec`
vs `%struct.anon2`），所以匹配只用 `(kind, stable)`，`type` 作为一致性检查
（不一致时计数并报告，不失败）。`stable` 本身是 `@global`、`func::%inst`、
`func::%bb.iN`、`func::argN`、`func::<ret>` 这类结构派生串，不含元数据 id。

### oracle 表格式

```json
{"version":1,"entries":[
  {"kind":1,"stable":"@Fortfile","type":"%struct.FILEDESC *",
   "pretty":"struct FILEDESC *","strict":"struct:FILEDESC*","source":"global Fortfile",
   "strict_struct_pointer":true}
]}
```

`pretty` / `strict` / `source` 就是现有 `OracleType` 的三个字段；
`strict_struct_pointer` 决定它是否参与在线 bad-union 检查。

### 加载

`MergePolicyEval` 构造时：oracle 路径非空 -> 解析表、按 `(kind, stable)` 解析到
当前 module 的值、填 `OracleByValue`；为空 -> 保持现状（读 DI）并额外写表。
`StrictOracleValues` 仍由 `observeValueNode` 在线填充，不需要预置。

## 风险

- `(kind, stable)` 碰撞：`stable` 在同一 module 内应唯一；加载时检测碰撞并报错。
- 部分值解析不到（两次 IR 的 label 集合有约 86 个差异，原因是 verbose label 里
  嵌了 `!tbaa !N`）：解析失败按“跳过”计数报告，不失败。
- 评分语义的细微差别：coverage 分母来自 `OracleByValue` 的大小与 AG 的交集；
  外部表少了几个值会轻微改变分母，验收时与 truth 侧跑分对比。

## 验收

- 构建 + `ctest -j 4`（基线 51/53）。
- `make truth` 产出 `out/truth-eval/oracle.json`。
- `make list`（`input.ll` + 外部 oracle）产出 `out/list-eval/merge-eval-summary.json`，
  与 `make truth-list` 的 `out/truth-eval-list/merge-eval-summary.json` 对比：
  coverage / bad_unions / fragmentation 一致或差异可解释。
- 默认 auto（不带 oracle）输出与改动前一致。

## 实现记录

### 稳定键解析（`ValueSelector`）

- `src/TypeRecovery/mlsub/ValueSelector.cpp`：把 module 扫描抽成
  `scanSelectableValues`，两个解析入口共用；新增
  `tryResolveValueSelectorsByStableKey`，只按 `(kind, stable)` 匹配，
  `type` 只作为一致性检查并收集到 `TypeMismatches`。
- `include/notdec/TypeRecovery/mlsub/ValueSelector.h`：对应声明与注释。

### oracle 表（`MergePolicyEval`）

- `src/TypeRecovery/mlsub/MergePolicyEval.cpp`：
  - 构造签名增加 `OraclePath`；为空时保持原行为（读 DI）并额外写
    `<dir>/oracle.json`，非空时跳过 DI 收集、改为加载外部表。
  - `writeOracleTable()`：每条记录 `kind/stable/type/pretty/strict/source/
    strict_struct_pointer`，格式 `{"version":1,"entries":[...]}`。
  - `loadOracleTable()`：解析后按稳定键解析到当前 module 的值，填
    `OracleByValue`，打印 `merge-eval oracle loaded N value(s)` 与类型不一致计数；
    文件缺失/格式错误走 `std::exit(1)`。
- `include/notdec/TypeRecovery/mlsub/MergePolicyEval.h`：构造函数默认参数。

### 管道

- `Options` / `PipelineOptions` / `PassEnv` / `MLsubRecovery` 增加
  `mergeEvalOracle` / `MergeEvalOracle` 字段与 setter；
  `src/cli/Options.cpp` 增加 `--merge-eval-oracle=<path>`；
  `src/cli/OptionsValidation.cpp` 要求它与 `--merge-eval-dir` 同时使用。

### 验证

- 构建：`cmake --build build --target notdec -j 8` 通过；
  `ctest -j 4` 51/53（两个既有失败不变）。
- fortune `make truth` 产出 `out/truth-eval/oracle.json`：204 条。
- `make list`（`input.ll` + 外部 oracle）与 `make truth-list`（`truth.ll` 上重跑）
  的 merge-eval 完全一致：coverage 33/1159、fragmentation 8/2、bad_unions 0、
  merged 139、nodes_created 2559。
- 自动模式同样验证：`input.ll` + oracle 与 `truth.ll` 的 auto 结果在这七项上
  全部相同。
- 错误路径：`--merge-eval-oracle` 缺 `--merge-eval-dir` 返回 1；oracle 文件不存在
  打印 `Error: cannot read merge-eval oracle ...` 并返回 1。
- 工作区：`make round00` 后 `make metrics` 输出 auto / list / list-on-truth 三行，
  数值相同。
