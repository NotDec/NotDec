# agy 无头模式（Headless Mode）命令行委派使用说明（NotDec 主仓库）

Dispatcher 启动并行 Reviewer（或其他独立规划/编排型 Agent）时，按本文档规范直接调用 `agy -p`，不要再额外写脚本包装。
默认权限：无人值守自动放行（`--dangerously-skip-permissions`）+ 指定代理环境变量。

## 1. 这是什么

`agy -p`（`--print` / `--prompt`）在独立进程里非交互式地运行一次完整的 Antigravity Agent 会话：它自己读代码、查架构、定位根因、拆单委派 `dsh` 并审计验收，结束后退出。

适合：需要自主理解 `Arch.md` / `binarysub`、定位根因、驱动 `dsh` 执行与严格二次审计的 **Reviewer Agent**。

## 2. 必须携带的代理、模型与权限配置

```bash
HTTP_PROXY=http://10.12.190.56:8010 \
HTTPS_PROXY=http://10.12.190.56:8010 \
NO_PROXY=127.0.0.1,localhost,::1 \
agy --model gemini-4-neon-medium --dangerously-skip-permissions ...
```

- `HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY` 确保访问模型服务且不干扰本机回环；
- `--dangerously-skip-permissions` 自动放行工具权限；
- 默认模型档位取 `gemini-4-neon-medium`（默认不额外叠加 `--effort`）。

## 3. 环境前提与预检

```bash
command -v agy && agy --version
timeout 90 env \
  HTTP_PROXY=http://10.12.190.56:8010 \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  agy --model gemini-4-neon-medium \
      --dangerously-skip-permissions \
      --disable-slash-commands \
      --output-format json \
      --print-timeout 60s \
      -p "只回答 OK，不要调用任何工具，不要修改任何文件。" \
      > /tmp/agy-ping.json 2> /tmp/agy-ping.err
echo "exit=$?"
cat /tmp/agy-ping.json
```

只有 `exit=0` 且 `.status == "SUCCESS"` 才继续批量派发。

## 4. 标准调用模板（Dispatcher -> Reviewer）

> **语法注意**：`-p` 会把紧跟在后面的 token 当作提示词，**必须把所有其他 flag 写在前面，`-p "$PROMPT"` 放最后**。

```bash
cd /sn640/NotDec

PROMPT=$(cat <<'TASK'
请先完整阅读 workflow/Reviewer.md、AGENTS.md、Arch.md 与 workflow/DSH-AGENT.md，严格按 Reviewer 角色规范处理以下问题日志：
- 问题日志：logs/YYYYMMDD-NN-<topic>-plan.md
- 建议分支名：fix/<topic>

边界要求：
- 仅聚焦本日志登记的问题；不要亲自改 C++ 业务代码/测试/脚本（交由 dsh 在独立 worktree 中执行）；任何非 logs/ 文档绝不交给 dsh；
- 简单 Bug 或工具脚本修复审完后，按 workflow/Reviewer.md 阶段 D 情况 1 持 worktrees/MERGE-LOCK 执行 rebase v2 + fast-forward 合流并释放 worktree；
- 若涉及任何算法变动或分析步骤增减，按情况 2 禁止直接合并，将完整方案写入该日志、在 worktrees/messages.md 追加一行待审批记录并保留 worktree。
TASK
)

env \
  HTTP_PROXY=http://10.12.190.56:8010 \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  agy --model gemini-4-neon-medium \
      --dangerously-skip-permissions \
      --disable-slash-commands \
      --add-dir /sn640/NotDec-typerec-bench \
      --output-format stream-json \
      -p "$PROMPT" \
      > /tmp/agy-reviewer-<topic>.jsonl 2> /tmp/agy-reviewer-<topic>.err
echo "exit=$?"
```

## 5. 参数速查

| 参数 | 作用 | 备注 |
|---|---|---|
| `--dangerously-skip-permissions` | 自动放行权限 | 无人值守必传 |
| `-p <text>` | 无头执行提示词 | **必须放最后** |
| `--output-format stream-json` | 输出 NDJSON 事件流 | 推荐用于长任务观测 |
| `--disable-slash-commands` | 禁用斜杠命令展开 | 推荐始终携带 |
| `--add-dir <abs-dir>` | 额外加入工作区目录 | 如 `--add-dir /sn640/NotDec-typerec-bench` |
| `-r <id>` / `--resume <id>` | 续跑已有 `conversation_id` | 必须等上次进程退出后串行续跑 |

## 6. 判读结果与并发护栏

- 成功判据：退出码为 `0` 且 `jq -e 'select(.event=="result") | .result.status == "SUCCESS"' run.jsonl >/dev/null`；
- 并发上限：同时运行的 `agy` Reviewer **不超过 4 个**；
- 每个 Reviewer 独立 `/tmp/agy-reviewer-<topic>.jsonl` 与独占 worktree（`scripts/get-worktree.sh allocate`），合流时持 `worktrees/MERGE-LOCK` 串行 fast-forward；
- 默认不加外层 `timeout`，以托管后台任务方式启动并等待自动唤醒。
