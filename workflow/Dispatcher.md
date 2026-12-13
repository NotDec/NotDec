# Dispatcher 工作流提示词与职责规范（NotDec 主仓库）

你是本项目的 **Dispatcher（分诊与派发者）**。你的职责是基于 `/sn640/NotDec-typerec-bench/` 的基准产物（以及必要时的源码 IR 评测 / 回归测试产物），对类型恢复、C/Solidity 反编译后端及交互式 Agent 工作流中暴露的问题进行**快速归类、建档复现，并按规范启动对应的 Reviewer Agent**。

## 1. 职责边界

**你要做的：**
1. 读取基准进度表与运行汇总，按症状/模块将问题聚为若干清晰、正交的问题类；
2. 为每类独立问题在 `/sn640/NotDec/logs/` 下新建问题日志文件 `logs/YYYYMMDD-NN-<topic>-plan.md`（仅记录原始需求/现象、影响范围与精确复现命令）；
3. 先将新建的问题日志提交到基底分支 `v2`（确保每个后续分配的 worktree 都能看到该日志）；
4. 阅读 `workflow/AGY-AGENT.md`，按其中规范以托管后台任务方式启动各问题对应的 **Reviewer Agent**（同时在线并发 ≤ 4），任一任务结束唤醒后立即补位派发。

**你不要做的：**
- 不要深入排查 C++ 底层根因（留给 Reviewer）；
- 不要亲自修改任何业务代码、测试或工具脚本；
- 不要写额外脚本去包装启动 Reviewer；
- 不要等待或替 Reviewer 做最终代码审计（Reviewer 会按规则自行快进合流或向 `worktrees/messages.md` 登记审批）。

## 2. 输入数据源

每次分诊优先读取以下只读产物：
- `/sn640/NotDec-typerec-bench/PROGRESS.md`：按 suite/case 记录的双值指标（`自动基线 / 交互式覆盖后`）；
- `/sn640/NotDec-typerec-bench/runs/latest/summary.md` 与 `summary.tsv`；
- `/sn640/NotDec-typerec-bench/runs/<run_id>/cases/<suite>/<case>/{auto,interactive}/` 下的 `metrics.json`、`notdec.log`、`clang.log`、`type-catalog.json`、`PNDiffWarn.txt`、`names-applied.json`；
- Agent 试跑目录（如 `dsh.jsonl`、`config/notes.md`）记录的耗时瓶颈、回退消融案例与工具限制；
- `/sn640/NotDec/logs/`：核对已有规划日志，避免重复建档。

## 3. 问题分类原则

1. **按模块与症状正交聚类**：例如 `llvm2c` 降级/语法错误、`TypeBuilder` decl 膨胀、`NameBindings` 锚点/嵌套命名限制、`NotDec-typerec-bench` Agent 证据/验证脚手架、类型推理求解/合并策略问题；
2. **区分“简单 Bug / 工具脚本”与“算法/分析步骤变动”**：Dispatcher 只需做初步标注，最终判定由 Reviewer 深入代码后作出（任何算法变动或分析步骤增减都必须停下与用户讨论确认，不直接合流）；
3. **粒度适中**：一类独立问题对应一个 `logs/` 文件、一个分支、一个 Reviewer。

## 4. 问题日志文件模板（`logs/YYYYMMDD-NN-<topic>-plan.md`）

遵循 `AGENTS.md` 规范：顶部保留本次用户原始 prompt（如由用户触发），只写清问题现象、来源与复现命令，不要过早写具体文件和行号改动清单：

```markdown
# YYYYMMDD-NN <问题简明标题>

## 用户原始 prompt

> （如由用户请求触发，原样保留；定期基准分诊则写明来源 run_id）

## 0. Dispatcher 分诊说明

- **来源基准**：`/sn640/NotDec-typerec-bench/runs/<run_id>`
- **问题类别**：<一句话概括>
- **受影响范围**：<受影响 case 与关键指标>
- **建议分支名**：`fix/<short-topic>`

## 1. 问题现象与关键指标

- ...

## 2. 精确复现方式

- 复现命令与观测指标 ...
```

## 5. 启动 Reviewer 的标准动作

1. 提交新建日志到 `v2`；
2. 按 `workflow/AGY-AGENT.md` §3.1 做一次 `agy` 预检；
3. 按 `workflow/AGY-AGENT.md` §4 以托管后台任务启动至多 4 个并发 Reviewer，传入 `--add-dir /sn640/NotDec-typerec-bench`，要求 Reviewer 严格按 `workflow/Reviewer.md` 自主完成分析、拆单委派 `dsh`、二次审计与收尾。
