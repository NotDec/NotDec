# 20261027-01 两轮合并的自适应阈值（plan）

## 用户原始 prompt

这样吧，启动一个goal，先通过ablation看看和default对比是哪个策略导致的超时吧。然后不断将开关策略的调整为有个切换的阈值，从而使得当前唯一的native配置的时间和内存效率不会差于之前的结果，而且尽量复用之前的环境变量（从单纯的开关改为也支持接收一个阈值），而不是创建新的。

## 0 先行 ablation：native 的时间回归来自两轮合并

Bench2 的 native 配置相对 default 只差三处：`NOTDEC_TWO_ROUND_MERGE=1`（default 为 0）、`NOTDEC_AUTOSCOPE_THRESHOLD=100`（default 不设）和桥接后的 1024 字节布局折叠。在同一个当前二进制、同一输入、`NOTDEC_POLYMORPHIC_FUNCTIONS=1` + `NOTDEC_DISABLE_SHARED_COALESCE_MEMO=1` 下做 2x2 消融（手动运行 `microsub2.exe`，`/usr/bin/time -f '%e %M'`，wall 秒 / 峰值 RSS KB）：

| case | default（two-round 0，无 autoscope） | autoscope 100（two-round 0） | two-round 1（无 autoscope） | native（two-round 1 + autoscope 100） |
| --- | ---: | ---: | ---: | ---: |
| O2/printenv | 2.61 / 191524 | 2.80 / 191412 | 12.16 / 201320 | 12.94 / 201276 |
| O0/chcon | 5.22 / 245132 | 5.59 / 245408 | 5.50 / 245700 | 5.12 / 245620 |
| O2/csplit | 6.70 / 400904 | 7.78 / 403544 | 90 s 超时 / 324428 | 90 s 超时 / 332384 |

结论：autoscope 100 不是时间回归的来源；**两轮合并开关是**。O2/csplit 在 native 记录里是 1147.46 s / 5.0 GB RSS，default 是 5.7 s；O2/printenv 这种 131 个函数的小二进制也从 2.6 s 涨到 12.9 s。O0/chcon 在今天的二进制上四个臂都在 5 s 左右，说明 log 105 的 chcon 病理已经被后续改动/autoscope 消掉，不能再拿 chcon 当两轮合并的代表。

两轮合并的代价不在“二进制字节数”，而在 round one 推迟的候选对数量：O2/printenv 的 `NOTDEC_TWO_ROUND_DIAG=1` 显示 `refused-round-one=71940 deferred=71940 accepted=4`，round two 只真正考虑 159 对。也就是说，一个 131 函数的小二进制可以积累 7 万条推迟对，而真正需要 round two 的只有 159 条。O2/csplit 只有 183 个函数、2713 条 IR 指令，却是最慢的 case；所以按二进制/IR 的**字节或指令总数**设阈值抓不到 csplit 和 printenv，抓不到真正的成本项。

## 1 计划：把 `NOTDEC_TWO_ROUND_MERGE` 从布尔扩展为“推迟对预算”

候选设计（待用户确认后实现）：

- 保留现有变量名，不新增环境变量。
- `NOTDEC_TWO_ROUND_MERGE=0|off|false|no`：关闭，保持现状。
- `NOTDEC_TWO_ROUND_MERGE=1|on|true` 或未设置：开启且不设预算，保持现状（工具默认仍是开启）。
- `NOTDEC_TWO_ROUND_MERGE=N`（N >= 2）：开启两轮合并，但每个 `ConstraintsGenerator` 最多推迟 N 对；推迟表达到 N 后，`roundOneMergeAllowed` 对剩余候选直接返回 true，即切到单轮策略，不再累积推迟对。这样两轮合并只在“IR 的合并候选集小”时生效，超过阈值就退化成 default 的快速策略。
- 只做 per-generator 预算。per-function 预算也实现试过：O2/csplit 的推迟对分散在多个函数里，没有单个函数达到 50，合计仍会超时；所以全局（每 generator）计数才是成本项。
- `NOTDEC_TWO_ROUND_DIAG=1` 的输出补上预算值和是否触发，便于取证。

选择阈值的口径是“IR 合并候选集的规模”，不是二进制字节数；这是本轮 ablation 得到的实际成本项。字面上的“IR 指令数/字节数阈值”抓不到 O2/csplit / O2/printenv 这类小二进制病理，达不到“时间内存不差于 default”的目标，已和用户确认改用推迟对预算。

## 2 验证路线

1. 构建：`cmake --build /sn640/NotDec/build-notdec-nothreads2 -j16`，再按 microsub2 的 xmake 命令重链。
2. 预算扫描：先跑 N = 10 / 50 / 100 / 200 / 500，再在 csplit 的悬崖附近测 60 / 70 / 80 / 90；记录 wall、峰值 RSS、leaf F1，选“时间/内存接近 default 且 F1 掉得最少”的 N。
3. 全量 coreutils 和 bench2-large：按选定 N 重跑 native，与 default 及上一版 native 对比逐 case 时间/内存/F1。
4. 更新 `Bench2/scripts/bench2_rq_run.py` 的 native 配置为 `NOTDEC_TWO_ROUND_MERGE=<N>`，重新生成 RQ 图和表（ASMSub 单序列）。
5. 结论和数字写入本日志的“实现/验证”段。

## 2.1 实现

- `include/notdec/TypeRecovery/mlsub/MLsubGenerator.h:419-435`：`ConstraintsGenerator` 新增 `TwoRoundDeferredBudget`、`TwoRoundBudgetExhausted`、`TwoRoundBudgetExhaustedAt`；注释写清 0/1/N 语义和“成本是推迟集不是二进制大小”。
- `include/notdec/TypeRecovery/mlsub/MLsubGenerator.h:769-793`：构造函数不再用 `binarysub::env_flag` 读 `NOTDEC_TWO_ROUND_MERGE`，改为手工解析：`0/off/false/no` 关；`1/on/true` 或未设置不限；数字 `N>=2` 设为每 generator 的推迟对预算。
- `src/TypeRecovery/mlsub/MLsubGenerator.cpp:6294-6326`：`ConstraintsGenerator::roundOneMergeAllowed` 在 round one 的字段比较之前检查预算；达到 N 后置 `TwoRoundBudgetExhausted` 并永久返回 true，后续阶段（第二次 recheck、field-followup）不再重新填预算。所有推迟分支统一走 `Refuse` lambda 调用 `deferRoundOneMergePair`。
- `src/TypeRecovery/mlsub/MLsubGenerator.cpp:6427-6432`：`recheckDeferredRoundOneMerges` 的 `NOTDEC_TWO_ROUND_DIAG` 输出补 `budget` 和 `budget-exhausted`。
- 构建：`cmake --build /sn640/NotDec/build-notdec-nothreads2 -j16` 通过；microsub2 用 xmake 重链通过。
- 提交：`c868df60`。
- 单测：`./build-notdec-nothreads2/bin/MLsubGeneratorTest` 26/26 通过。`TypeBuilderTest` 仍有 3 个 layout/oracle 失败（`TypeBuilderTopFieldRecordLayoutTest` 等），不经过 two-round 代码路径，未作为本次验收依据。

## 3 预算扫描（当前二进制，未限时的话标注）

| N | O2/csplit | O2/printenv | O0/cp F1 | O2/install F1 | O3/sort F1 | O2/cp F1 |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| default（two-round 0） | 6.70 s | 2.61 s | 0.2662 | 0.3321 | 0.4609 | 0.2983 |
| native（two-round 1，无预算） | 1147.46 s | 12.16 s | 0.5853 | 0.3816 | 0.4197 | 0.4215 |
| 10 | 5.84 s | — | — | — | — | — |
| 50 | 5.24–6.42 s | 2.05 s | 0.4818 | 0.3592 | 0.4866 | 0.3481 |
| 60 / 70 / 80 / 90 | 60 s 超时 | — | — | — | — | — |
| 100 | 120 s 超时 | — | — | — | — | — |
| 200 / 500 | 120 s 超时 | — | — | — | — | — |

悬崖在 50 和 60 之间：50 时 csplit 5–6 s，60 就超过 60 s。per-function 50 也让 csplit 超时（推迟对分散在很多函数，见上）。因此取 N=50 作为候选；这是“per-generator 最多 50 条推迟对”的预算，超过就切单轮。

## 4 未决

- 全量 coreutils 的 F1 损失和 bench2-large（尤其 tmux / wolfssl / ffmpeg-libavformat）在 N=50 下的时间/内存还在跑；如果 F1 掉得太多或仍有 case 超时，再调 N 或把预算改成按 SCC/函数加权。

