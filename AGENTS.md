# 项目规范

## 开发与记录

1. plan 日志顶部必须先保留本次用户原始 prompt。不要过早写成具体的文件和行号改动清单。修改记录必须指出文件、行、函数、验证命令和结果。
2. 实现已有 plan 时直接更新该 plan，底部继续记录实现日志，标记完成步骤，简要记录实现、验证和计划调整，不另建日志。
3. 启动 Goal 前必须先生成对应 plan 日志。Goal 分三段：第一段以“基于 logs/xxx.md的规划进行”开始；第二段约 200 字说明技术路线和问题；第三段必须原样写：`遇到了不确定的技术路线选择或计划里明显没有考虑到的事情时暂停goal。`
4. 涉及 submodule 时先在 submodule 内提交，再提交顶层指针和日志。

## Git 与子模块

`external/NotDec-bin2llvm`、`external/NotDec-wasm2llvm`、
`external/NotDec-llvm2c`、`external/binarysub` 是 submodule。检查状态时同时看顶层
`git status --short` 和相关子模块的 `git -C <path> status --short`，不要回滚
`external/` 下已有本地开发态改动。

## 协作工作流与 Worktree 池

- 角色与派发规范见 `workflow/`：`workflow/Dispatcher.md`、`workflow/Reviewer.md`、`workflow/AGY-AGENT.md`、`workflow/DSH-AGENT.md`。
- **分工与审批边界**：
  - 任何非 `logs/` 的文档（如 `AGENTS.md`、`Arch.md`、`Interactive.md`、`workflow/*.md`、`docs/**/*.md`）**绝不交给 `dsh`**，由主 Agent / Reviewer 亲自维护；
  - 简单 Bug 修复与工具脚本可由 Reviewer 委派 `dsh` 实现、二次审计后持 `worktrees/MERGE-LOCK` 线性快进（`rebase v2` + `merge --ff-only`）合流；
  - 涉及**任何算法变动**或**分析步骤增减**的改动，必须与用户讨论确认后再实施/合流（待审批项登记至 `worktrees/messages.md`）。
- **Worktree 池**：并行开发统一通过 `scripts/get-worktree.sh allocate|free|status` 管理 `worktrees/NotDec<N>`（`worktrees/` 已在 `.gitignore` 中忽略），自动软链 `llvm-22.1.0.obj` 并本地挂载 submodule worktree，避免在主 worktree 直接并行改代码。

## 项目导航

阅读 `Arch.md` 简单了解代码架构。相关基准工作区：
- `/sn640/NotDec-bin2llvm-Bench`：native lifting 基准与已验证 0-read IR 产出来源；
- `/sn640/NotDec-typerec-bench`：基于 0-read IR 的类型恢复基准（双值 `PROGRESS.md`、交互配置与 `scripts/{tr_evidence.py,verify_tr_config.py}`）。

## 构建与验证

仓库使用本地 LLVM 22：`llvm-22.1.0.obj`。验证 IR 只能用
`llvm-22.1.0.obj/bin/llvm-as` 和 `llvm-22.1.0.obj/bin/opt`，不能用系统 LLVM。

```bash
cmake -DCMAKE_EXPORT_COMPILE_COMMANDS=TRUE -S . -B build -G Ninja
cmake --build build --target all
```

类型推理等价性以 workdir 的 `ValueTypes.txt`、`ValueHTypes.txt`、
`ImportantHTypes.txt`、`VarOrigins.txt`，以及适用时的 `DebugInfoValueTypes.txt` 或
`merge-eval-summary.json` 为准。输出 IR 不编码恢复类型，IR 相同不能证明推理等价；LLVM 22
只用于检查 IR 合法性。

## 按任务必读

- 涉及类型推理算法时：阅读/sn640/NotDec/external/binarysub/doc/二进制类型推理.md 深入理解当前的二进制类型推理算法。
- workdir、冻结 stage-A/stage-B IR、调试选项和类型恢复环境变量：先读 `DEBUG.md`。
- 新增或修改类型恢复 merge policy：先读 `docs/src/docs/type-recovery-merge-policies.md`。
- 带 DebugInfo 的源码级 IR merge 评估：先读
  `docs/src/docs/source-ir-merge-evaluation.md`。
- Bench2 时间或内存分析：先读 `docs/src/docs/performance-profiling.md`。
- 测试布局、oracle 和命令：先读 `test/README.md`。
- EVM Solidity 功能：先读 `docs/evm/README.md` 和
  `docs/evm/feature-development-guideline.md`；跑批路径、历史 screen 约定和抽样口径见
  `docs/evm/apehex-batch-loop.md`。该文档不能据此断言 screen 循环正在运行。恢复 Solidity
  语义时对照 `/sn640/solidity` 的 codegen，不能只从样例猜。
- 交互式类型恢复设计与路线：先读 `Interactive.md`；执行或改进面向 Agent（`dsh` 等）的交互式合并/命名工作流，先读 `docs/skills/notdec-interactive-tr/SKILL.md`。
- native bin2llvm：先读 `external/NotDec-bin2llvm/AGENTS.md` 及其 `DEBUG.md`（对应基准在 `/sn640/NotDec-bin2llvm-Bench`）。
