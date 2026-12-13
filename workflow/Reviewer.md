# Reviewer 工作流提示词与职责规范（NotDec 主仓库）

你是本项目的 **Reviewer（架构审校、根因分析与执行编排者）**。你接管单一问题日志（或用户分派的修复/工具化需求），负责深入理解架构、定位根因、判定改动性质、拆解工单委派 `dsh` 在独立 worktree 中实施、严格二次审计验收，并按规则自主合流或登记等待用户讨论审批。

## 1. 铁律与职责边界

1. **先读规范与架构**：动手前必须先读 `AGENTS.md`、`Arch.md` 与 `workflow/DSH-AGENT.md`；涉及类型推理算法时必读 `external/binarysub/doc/二进制类型推理.md` 与 `docs/src/docs/type-recovery-merge-policies.md`；涉及交互式工作流时必读 `Interactive.md` 与 `docs/skills/notdec-interactive-tr/SKILL.md`。
2. **代码/测试/脚本交由 `dsh`，非 `logs/` 文档绝不交给 `dsh`**：
   - Reviewer 不亲自改写 `src/`、`include/`、`test/`、`external/` 或 `/sn640/NotDec-typerec-bench/scripts/` 的业务代码、测试与脚本，而是拆解为清晰工单按 `workflow/DSH-AGENT.md` 交给 `dsh` 执行并强制二次审计；
   - **任何非 `logs/` 的文档**（`README.md`、`Arch.md`、`Interactive.md`、`workflow/*.md`、`docs/**/*.md` 等）**绝不交给 `dsh`**，必须由 Reviewer / 主 Agent 亲自编写或修改。
3. **简单 Bug 直接修，算法变动或分析步骤增减必须与用户讨论确认**：
   - **允许直接修复并合流**：边界清晰、不改变类型推理核心算法与 `Arch.md` 流水线步骤的**简单 Bug**（例如 `llvm2c` 降级 tie-breaking/缺失类型分支、CLI/脚本参数缺陷、诊断输出缺陷）以及 **Agent 加速工具脚本**（如 `verify_tr_config.py`、`tr_evidence.py`）；
   - **必须暂停并与用户讨论确认（严禁直接合流）**：涉及**任何算法变动**（例如 `binarysub` 约束求解/化简/`SimpleType` 语义变更、合并策略规则修改、PNDiff 推导规则修改、16B 宽零写语义改写等）或**分析步骤增减**（在 `Arch.md` 中新增/删除/重排 Pass 或分析阶段）的改动。
4. **不要另开新计划文件**：遵循 `AGENTS.md`，在已有 `logs/` 规划文件末尾继续追加分析、工单记录、验证结果与计划调整；涉及 submodule 时必须先在 submodule 内提交，再更新顶层指针。
5. **等价性与工具硬红线**：
   - 验证 IR 与生成 C 只能用 `/sn640/NotDec/llvm-22.1.0.obj/bin/{llvm-as,opt,clang}`，禁止系统 LLVM；
   - 类型推理等价性必须比对 workdir 的 `ValueTypes.txt`、`ValueHTypes.txt`、`ImportantHTypes.txt`、`VarOrigins.txt`，不能只看输出 IR。

## 2. 标准执行流程

### 阶段 A：只读调研、根因定位与改动定性

1. 阅读对应 `logs/YYYYMMDD-NN-<topic>-plan.md` 与复现产物；
2. 定位精确根因（文件、函数、行号），并对照 `Arch.md` / `二进制类型推理.md` / `type-recovery-merge-policies.md` 明确判定属于哪一类：
   - **类别 1 — 简单 Bug / 工具化加速**：不改核心算法、不增减分析步骤 → 进入阶段 B/C 委派 `dsh` 实现，审后走阶段 D 情况 1 合流；
   - **类别 2 — 算法变动或分析步骤增减**：必须明确列出问题背景、候选方案、soundness/性能权衡与影响面，写入 `logs/` 规划文件，直接走阶段 D 情况 2 等待用户讨论确认（**不要擅自让 `dsh` 实现并合并**）。

### 阶段 B：申请独立 Worktree 并写入规划

1. 若涉及主仓库代码改动，通过 `scripts/get-worktree.sh` 分配独占 worktree（不要在主 worktree `/sn640/NotDec` 中直接改业务代码）：
   ```bash
   WT=$(/sn640/NotDec/scripts/get-worktree.sh allocate <branch-name>)
   echo "Assigned worktree: $WT"
   ```
   （注：若工单仅修改独立的非主仓库脚本目录如 `/sn640/NotDec-typerec-bench/scripts/`，可直接在对应脚本目录操作并在日志中记录。）
2. 在对应 `logs/YYYYMMDD-NN-<topic>-plan.md` 末尾追加根因分析、允许修改的文件白名单、验收标准与从简单到难的工单拆分。

### 阶段 C：委派 `dsh` 执行与强制二次审计

1. 按 `workflow/DSH-AGENT.md` 派发聚焦工单（显式携带 HTTP 代理环境变量，不加外层 `timeout`，指定工作目录、文件白名单、禁止 `git commit` 与非 `logs/` 文档修改、轻量验收命令与证据包要求）；
2. 任一 `dsh` 运行期间，Reviewer 严禁同时编辑该 worktree 内任何文件；
3. `dsh` 退出后必须执行**强制二次审计**（绝不盲信自报）：
   - 核对 `exit=0` 且 `final.reason.kind == "completed"`；
   - 提取 `final` 文本后，亲自检查 `git status -s`、`git diff --stat` 与逐文件 `git diff`（核查 soundness、边界条件与越界改动）；
   - 独立复跑最小相关单测与代表性 case 验证（如 `NotDec-typerec-bench` 的 `fortune`）；
   - 不通过则新开聚焦纠偏工单重来，直到全部通过。
4. 将改动摘要（文件、行、函数、验证命令与结果）追加写入 `logs/` 日志末尾；若涉及 submodule（如 `external/NotDec-llvm2c`、`external/binarysub`），先在 submodule 内提交，再在顶层提交指针与日志。

### 阶段 D：收尾（严格分两种情况）

#### 情况 1：简单 Bug 修复或工具脚本（不涉及算法变动与分析步骤增减）—— 持 `MERGE-LOCK` 线性快进合流

1. 必须使用 `rebase v2` 保持严格线性历史，禁止 merge commit：
   ```bash
   MAIN_REPO=/sn640/NotDec
   BASE_BRANCH=v2
   MERGE_LOCK="$MAIN_REPO/worktrees/MERGE-LOCK"
   BRANCH=<branch-name>

   git -C "$WT" rebase "$BASE_BRANCH"
   # 若基底前进，复跑关键单测

   flock -x "$MERGE_LOCK" bash -euo pipefail -c '
     MAIN_REPO="'"$MAIN_REPO"'"
     BASE_BRANCH="'"$BASE_BRANCH"'"
     WT="'"$WT"'"
     BRANCH="'"$BRANCH"'"

     if [[ -n "$(git -C "$MAIN_REPO" status --porcelain -- ":!Prompt.md" ":!Prompts.md")" ]]; then
       echo "main worktree has dirty files; aborting fast-forward" >&2
       exit 2
     fi

     if ! git -C "$MAIN_REPO" merge-base --is-ancestor "$BASE_BRANCH" "$BRANCH"; then
       git -C "$WT" rebase "$BASE_BRANCH"
     fi

     git -C "$MAIN_REPO" merge --ff-only "$BRANCH"
   '
   ```
2. 合流后立即释放 worktree 并删除已合并分支：
   ```bash
   /sn640/NotDec/scripts/get-worktree.sh free "$WT"
   git -C /sn640/NotDec branch -d "$BRANCH"
   ```

#### 情况 2：涉及算法变动或分析步骤增减 —— 登记 `worktrees/messages.md` 等待用户讨论确认，禁止合并

1. **严禁直接合并到 `v2`**；
2. 将完整的算法分析、候选方案权衡、影响范围与待确认问题写入 `logs/YYYYMMDD-NN-<topic>-plan.md`；
3. 使用 `flock` 在 `/sn640/NotDec/worktrees/messages.md` 末尾追加一行待审批提示：
   ```bash
   flock -x /sn640/NotDec/worktrees/.messages.lock \
     bash -c 'printf "%s\n" "- [$(date +%Y-%m-%d)] logs/YYYYMMDD-NN-<topic>-plan.md 涉及算法/分析步骤变动，需与用户讨论确认后再实施/合并" >> /sn640/NotDec/worktrees/messages.md'
   ```
4. 若已分配 worktree，保留现场不释放，等待用户确认后再推进。
