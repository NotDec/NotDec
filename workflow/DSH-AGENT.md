# dsh 命令行委派任务使用说明（NotDec 主仓库）

用户明确指定或由 Reviewer 拆单执行时，主 Agent（规划/编排者）只负责分析、规划、拆单与二次审计，具体代码/测试/脚本改动按本文档（`workflow/DSH-AGENT.md`）交由 `dsh` 执行。
默认权限：完全访问（`danger-full-access`）+ 无人值守（`approval: never`）。

> **文档边界硬红线**：任何非 `logs/` 的文档（例如 `README.md`、`Arch.md`、`Interactive.md`、`workflow/*.md`、`docs/**/*.md`）**严禁交给 `dsh` 编写或修改**，必须由主 Agent / Reviewer 亲自维护。`dsh` 仅用于实现明确规格的代码、测试与工具脚本。

## 1. 这是什么

`dsh --profile headless` 在独立进程里运行一个 DSH agent 任务：它自己读文件、跑命令、改代码，结束后打印结果并退出。没有 GUI、没有服务器、没有审批通道。适合把一次性、边界清晰的代码/测试/脚本工单外包给执行 Agent。

不适合：需要人边看边确认的任务、开放式架构探索、编写非 `logs/` 的设计/规范文档。

## 2. 默认权限与责任边界

本说明所有命令默认带：

```text
--permission-mode danger-full-access --approval-policy never
```

- Agent 可以读写当前进程用户能访问的任何路径、执行任意命令，不会停下来询问；
- 任务文本里的范围白名单与禁止动作是主要护栏；
- 不确定时把 `--permission-mode` 换成 `workspace-write`。

## 3. 环境前提与预检

1. `command -v dsh && dsh --version` 可正常输出；找不到就停止并报告，不要自行安装。
2. 凭据与模型配置位于 `~/.dsh/profiles/headless/cordis.patch.yml` 与 `~/.dsh/.env`（见 §6.2）。
3. 连续派发工单前先跑一次只读预检：

```bash
command -v dsh && dsh --version
timeout 60 env \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  HTTP_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  dsh --profile headless \
  --permission-mode danger-full-access \
  --json "只回答 OK，不要调用任何工具，不要修改任何文件。" \
  > /tmp/dsh-ping.jsonl 2> /tmp/dsh-ping.err
echo "exit=$?"
tail -n 3 /tmp/dsh-ping.jsonl
```

只有 `exit=0` 且 `final.reason.kind == "completed"` 才继续派发正式工单。

## 4. 最小可用调用与本机稳定模板

```bash
cd "$WT"   # 独立 worktree 或目标脚本工作目录

env \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  HTTP_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  dsh --profile headless \
  --permission-mode danger-full-access \
  --approval-policy never \
  --json - <<'TASK' > /tmp/dsh-<topic>-<step>.jsonl 2> /tmp/dsh-<topic>-<step>.err
目标：...
范围：...
做法：...
验收：...
汇报：...
TASK
echo "exit=$?"
```

- **默认不加外层 `timeout`**，让工单自然运行到 `completed`；
- **必须显式设置上述 HTTP 代理环境变量**，以覆盖从 `agy` 父进程继承的 `socks5://` 代理（`dsh` 不支持 SOCKS 代理）；
- `--json` 输出逐行 JSON 事件流，stderr 输出 `dsh:` 诊断；`-` 表示任务从 stdin 读取。

## 5. 参数速查

| 参数 | 作用 | 备注 |
|---|---|---|
| `--permission-mode danger-full-access` | 权限预设 | 每次运行必传 |
| `--approval-policy never` | 显式无审批 | 防预设变更 |
| `--json` | stdout 输出 NDJSON 事件流 | 便于抽取最终报告与用量 |
| `-` | 从 stdin 读任务 | 与位置参数二选一 |
| `--session-id <id>` | 续跑已有会话 | 见 §8（默认新开独立会话） |

## 6. 任务文本模板与 NotDec 仓库附加规范

工单统一按五段写：`目标` / `范围` / `做法` / `验收` / `汇报`。

### 6.1 NotDec 主仓库工单附加规范

1. **轻量分级验收与增量构建**：
   - 仅编跑目标小单测或受影响的单个目标（如 `cmake --build build --target notdec ConstraintsGeneratorTest TypeBuilderTest`），避免无意义的全量重编与全量 `ctest`；
   - 校验 LLVM IR 与生成 C 时只能使用 `/sn640/NotDec/llvm-22.1.0.obj/bin/{llvm-as,opt,clang}`，严禁使用系统 LLVM；
   - 类型推理等价性以 workdir 的 `ValueTypes.txt`、`ValueHTypes.txt`、`ImportantHTypes.txt`、`VarOrigins.txt` 为准，不能只比对输出 IR。
2. **精确文件白名单与禁止事项**：
   - 标出待读源码的精确行号段，提示 `dsh` 不要通读数千行整文件；
   - 明确禁止修改非 `logs/` 文档、禁止 `git commit` / `git push`（由 Reviewer 审完后提交，涉及 submodule 时按 `AGENTS.md` 先在 submodule 提交再更新顶层指针）；
   - 每单默认新开独立 session（不复用 `--session-id`）。
3. **证据包与审计回读经济性**：
   - 要求 `dsh` 在最终汇报中附结构化证据包：改动文件与行数统计、运行命令与 pass/fail 计数、代表 case（如 `NotDec-typerec-bench` 的 `fortune`）指标前后对照、LLVM 22 verify / clang 结果、限行（≤30 行）的关键 diff 或输出抽检；原始大日志落盘给路径，不粘进最终报告；
   - Reviewer 审计时只从 `.jsonl` 提取 `final` 报告，再做 `git status -s`、`git diff --stat`、按文件分段读 `git diff`，并独立复跑最小目标单测与代表 case 验证。

## 7. 判读结果

同时满足才算成功：
1. 进程退出码为 `0`；
2. `final.reason.kind == "completed"`。

快速提取：

```bash
jq -c 'select(.type=="session" or .type=="final" or .type=="error")' /tmp/dsh-task.jsonl
jq -r 'select(.type=="final") | .text' /tmp/dsh-task.jsonl
```

## 8. 续跑与中断处理

- 若原会话已跑过多轮或上下文膨胀，不要续跑 `--session-id`，改为由 Reviewer 总结现状开一个全新聚焦工单；
- 异常退出或中断后，先查 `git status -s`、`git diff --stat` 与 `tail -n 20 run.jsonl`，不要盲目重跑或 `git checkout`；
- 观察运行中进度用单次快照，不要循环轮询：
  `tail -n 8 run.jsonl | jq -c '{type, step, tool: (.name // .tool // null)}'`。

## 9. 并发与多 Worktree 池并行

- 主 worktree：`/sn640/NotDec`（基底分支 `v2`）；并发开发工作树由 `scripts/get-worktree.sh` 在 `worktrees/NotDec1`、`NotDec2`... 下动态分配与回收（内置全局 `flock` 锁）；
- 派发工单前先分配独立 worktree：
  ```bash
  WT=$(/sn640/NotDec/scripts/get-worktree.sh allocate <branch-name>)
  ```
- 任一 worktree 有活跃 `dsh` 期间，Reviewer 不得同时编辑该 worktree 内任何文件；
- 审完提交后，按 `workflow/Reviewer.md` 阶段 D 线性快进合流（或登记待审批），合并完成后释放 worktree：
  ```bash
  /sn640/NotDec/scripts/get-worktree.sh free "$WT"
  git -C /sn640/NotDec branch -d <branch-name>
  ```
