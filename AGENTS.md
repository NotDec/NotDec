# 项目规范

## 开发与记录

1. 代码要有必要的注释；新数据结构前必须说明设计原因，不能只复述字段。
2. 收到需求后先说明打算如何修改，与用户讨论一致后再实现。简单文档、注释和错别字修改不写日志；复杂代码修改完成后必须在 `logs/` 写记录。
3. plan 日志顶部必须先保留本次用户原始 prompt。不要过早写成具体的文件和行号改动清单。修改记录必须指出文件、行、函数、验证命令和结果。
4. 实现已有 plan 时直接更新该 plan，底部继续记录实现日志，标记完成步骤，简要记录实现、验证和计划调整，不另建日志。
5. 启动 Goal 前必须先生成对应 plan 日志。Goal 分三段：第一段以“基于 logs/xxx.md的规划进行”开始；第二段约 200 字说明技术路线和问题；第三段必须原样写：`遇到了不确定的技术路线选择或计划里明显没有考虑到的事情时暂停goal。`
6. 改动（含 `logs/` 记录）完成后默认**先提交再验证**：按仓库/主题分批提交改动与日志，再跑验证；验证失败用追加的修复提交，不要留在工作区等验证，也不要改写已提交的历史。涉及 submodule 时先在 submodule 内提交，再提交顶层指针和日志。
7. 日志只记录已提交的事实（文件、行、提交号）和验证结果，不写“未提交/工作区改动”这类状态；历史日志已按此清理。

## Git 与子模块

`external/NotDec-bin2llvm`、`external/NotDec-wasm2llvm`、
`external/NotDec-llvm2c`、`external/binarysub` 是 submodule。检查状态时同时看顶层
`git status --short` 和相关子模块的 `git -C <path> status --short`，不要回滚
`external/` 下已有本地开发态改动。

开发 worktree 的提交要合入 `/sn640/NotDec` 所在目标分支时：

1. 先检查分支、最近提交和各工作树状态。
2. fetch 后将开发分支 rebase 到目标分支。
3. 先完成相关 submodule 提交，再提交顶层指针和日志。
4. 用 `git merge --ff-only <development-branch>` 合入；不能 fast-forward 时停下查明原因。除非用户明确要求挑选提交，否则不用 cherry-pick 代替该流程。
5. 更新主 worktree，执行 `git submodule update --init --recursive`。
6. 最后检查开发 worktree、主 worktree 和相关子模块状态。

## 项目导航

NotDec 以 LLVM IR 连接前后端：`.ll`/`.bc` 直接读取，`.wasm`/`.wat` 经
`external/NotDec-wasm2llvm`，`.c`/`.sol` 经 `external/NotDec-llvm2c`。当前所有源码
backend 都在 `external/NotDec-llvm2c`，包括 C 和 Solidity；后续可以考虑改名为
`notdec-codegen`，现在不改。

主入口是 `src/main.cpp`；CLI 选项、交叉校验、输入分流和输出写出分别在
`src/cli/{Options,OptionsValidation,InputLoader,OutputWriter}.cpp`。
`include/notdec/DecompilerContext.h` 定义上下文。pipeline 改动先看
`include/notdec/Passes/PassManager.h` 和 `src/Passes/PassManager.cpp`；类型恢复在
`src/TypeRecovery/`。EVM pass 按恢复的 IR 事实分组在 `src/Passes/evm/{abi,guard,entry,storage,support}/`，
公共 matcher/元数据工具在 `src/Passes/evm/support/PatternHelpers.cpp`，
声明集中在 `include/notdec/Passes/evm/Passes.h`。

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
- native bin2llvm：先读 `external/NotDec-bin2llvm/AGENTS.md` 及其 `DEBUG.md`。

本文件涉及的规则或阅读入口变化时同步更新。

## legacy

2026年11月17日 由pc这台机器，同路径（/sn640/NotDec）迁移到本机，后续开发都在本机进行。需要的文件可以继续同路径迁移到本机。
