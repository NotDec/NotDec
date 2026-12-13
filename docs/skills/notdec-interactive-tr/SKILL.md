# NotDec 交互式类型恢复（`--interactive-config`）迭代工作流

面向 headless Agent（`dsh` 等）与人工：自动类型恢复模式（`--merge-mode=auto`）出于保守性，
只合并具有强局部/调用槽证据的变量，跨函数的同一结构体指针常分裂为多份不同视图的 `struct_*` / `union_*`。
Agent 基于冻结 LLVM IR、自动基线产物（`out.c`、`type-catalog.json`、`merge-list.auto.json`、
`SelectableValues.txt`、`PNDiffWarn.txt`）分析语义，迭代维护 `semantic.json`、
`merge-list.json` 与 `names.json`（及按需 `pndiff-policy.json` / `poly-funcs.json`），
以 `--interactive-config` 重跑 `notdec` 并根据反馈收敛。

核心原则：
1. **先合主干跨函数等价类，再做高置信语义命名**：先把同一结构体的跨函数分裂视图合并收敛，
   再给收敛后的结构体、字段、函数和形参命名。
2. **宁可少合，绝不误合**：把不同类型或不同指针层次（如 `T*` 与 `T**`、对象基址与字段槽位地址）
   并进同一等价类，会导致字段偏移重叠、反而催生大量 `union_*` 与 `Us_*` 面板。

---

## 1. 工具与产物速查

| 工具 | 路径（严禁使用系统版本） |
|---|---|
| `notdec` | `/sn640/NotDec/build/bin/notdec` |
| LLVM 22 `llvm-as` | `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` |
| LLVM 22 `opt` | `/sn640/NotDec/llvm-22.1.0.obj/bin/opt` |
| LLVM 22 `clang` | `/sn640/NotDec/llvm-22.1.0.obj/bin/clang` |

单次 `auto` 基线运行的关键产物（以 `NotDec-typerec-bench` 的 `auto/` 目录为例）：

- `staged-input.ll`：已注入 `target triple`（若原 `input.ll` 缺失）并通过 LLVM 22 verify 的输入 IR；
  直接重跑 `notdec` 时用它作输入，避免因缺少 triple 落入 `Other` 分支。
- `out.c`：`--filter-unused-definitions` 裁剪后的反编译 C 代码，是阅读调用流、偏移访问和语义的主材料。
- `type-catalog.json`：完整 `HTypeContext` 中所有 `struct`/`union` 声明目录，含每个 decl 的
  `id`、`kind`、`name`、`size`、`fields`（`offset`/`size`/`type`）、`anchors`（可锚定它的稳定值选择器）
  与 `layout_group`（同布局去重分组）。
- `merge-list.auto.json`：自动模式启发式选出的等价类列表（format version 2），作为 `merge-list.json` 的编辑起点。
- `SelectableValues.txt`：当前模块中所有合法可选择的稳定值选择器清单（含 `kind`/`stable`/`type`），
  往 `merge-list.json` 添加成员前**必须**在此核对精确拼写与位宽。
- `PNDiffWarn.txt`（work 目录内原名 `PNDiff.warn.txt`）：未决指针/整数告警清单。
- `ValueTypes.txt` / `ValueHTypes.txt` / `ImportantHTypes.txt`：逐值求解的 `UType` 与 `HType`。
- `metrics.json`：本轮汇总指标（`catalog_decls`、`catalog_structs`、`catalog_unions`、`layout_groups`、
  `c_decls_total`、`pndiff_warns`、`names_applied`、`names_diagnostics`、`c_syntax_ok` 等）。

---

## 2. 语义配置 Schema 速查

### 2.1 `semantic.json`（`--interactive-config` 入口）

根对象仅允许以下键（出现未知键会被 `notdec` 拒绝），`version` 必须为整数 `1`，相对路径相对
`semantic.json` 所在目录解析，且引用的文件必须存在：

```json
{
  "version": 1,
  "mode": "list",
  "merges": "merge-list.json",
  "names": "names.json"
}
```

| 键 | 类型 | 说明 |
|---|---|---|
| `version` | int（必填） | 固定为 `1` |
| `mode` | `"auto"` \| `"list"` | 交互式迭代固定用 `"list"`（此时 `merges` 必填且非空；关闭启发式合并，只应用列表 + 求解器内置 reverse-edge） |
| `merges` | path | `merge-list.json` 路径 |
| `names` | path | `names.json` 路径（可选） |
| `pndiff` | path | PNDiff 指针/数字策略覆盖 JSON（可选） |
| `functions` | path | 多态函数标注 JSON（可选） |
| `summary_override` / `signature_override` / `extra_constraints` | path | 函数摘要/签名/额外约束覆盖 JSON（可选） |

### 2.2 `merge-list.json`（format version 2）

```json
{
  "version": 2,
  "groups": [
    {
      "id": "g0",
      "unit": "<从 merge-list.auto.json 原样复制的 SCC unit 字符串>",
      "members": [
        {"kind": "llvm_value", "stable": "FUN_32e0::arg0", "type": "i64"},
        {"kind": "llvm_value", "stable": "FUN_4750::arg0", "type": "i64"}
      ]
    }
  ]
}
```

约束（违反会被 `MergeList.cpp` 拒绝或静默失效）：
- `version` 必须为 `2`；
- 每个 group 的 `members` **至少 2 项**，且同组内不允许重复成员；
- `kind` 仅允许：`llvm_value`、`return_value`、`uconstant`、`constant_addr`、`stack_object`、`heap_object`；
- 每个成员的 `kind`/`stable`/`type` 必须与 `SelectableValues.txt`（或 `merge-list.auto.json`）一致；
- 同组所有成员的位宽必须兼容（例如同为 64-bit `i64`/`ptr`，不可把 `i32` 与 `i64` 混入同组）；
- `unit` 必须与 `merge-list.auto.json` 中对应 SCC 的 `unit` 字符串保持一致；
- 带 `callsites` 字段的成员（多态实例化副本，如 `fgets::arg0`）保留原有 `callsites` 数组，不要随意删改。

### 2.3 `names.json`（format version 1）

```json
{
  "version": 1,
  "types": [
    {
      "anchor": "FUN_32e0::arg0",
      "name": "filedesc",
      "fields": {
        "0": "flags",
        "16": "fp",
        "96": "child",
        "112": "next"
      }
    }
  ],
  "values": [
    {"anchor": "@FUN_32e0", "name": "print_filedesc_list"},
    {"anchor": "FUN_32e0::arg0", "name": "list"}
  ]
}
```

约束：
- `types[]`：通过 `anchor` 定位该值最外层的 `struct`/`union` decl；`fields` 键支持顶层十进制字节偏移（如 `"16"`）、点分嵌套路径（如 `"64.4"`，遇到 `union` 时自动匹配唯一含该偏移的非 padding 分支，歧义时用 `"64[0].4"` 按 0 起分支索引显式消歧），也支持精确匹配 `padding` 字段起点直接重命名（如 `"104": "parent"`）；
  只能使用 `type-catalog.json` 中 `anchors` 非空的 decl（仅 `llvm_value` / `return_value` 可作稳定 anchor）；
- `values[]`：给函数（`@FUN_xxxx`）、形参（`FUN_xxxx::arg0`）或局部变量命名；
- 所有名字必须是合法 C 标识符（`[A-Za-z_][A-Za-z0-9_]*`），且不能是 C11/C23 关键字（如 `int`、`register`、`restrict`、`bool` 等）；
- 重跑后检查 `names-applied.json`：目标为 `diagnostics == 0`（零未匹配/歧义/非法标识符）。

---

## 3. 标准迭代式工作流（SOP）

### Step 1 — 盘点基线

0. **优先生成/阅读预生成证据包**（避免手写脚本反复解析产物）：
   ```bash
   python3 /sn640/NotDec-typerec-bench/scripts/tr_evidence.py \
     --baseline-dir <auto-dir> [--binary <stripped-binary>] \
     -o <out-dir>/evidence.md
   ```
   `evidence.md` 已汇总基线指标、带 `base`/`offset-add`/`ram-ptr`/`stack-slot`/`load-base`/`malloc-base`/`arg` 角色标注的锚定 decl 表、auto merge groups、跨函数未合并调用候选，以及（提供 `--binary` 时）IR 常量 RAM 地址对应的 `.rodata` 字符串。
1. 读 `metrics.json`（关注 `catalog_decls`、`catalog_structs`、`catalog_unions`、`layout_groups`、
   `c_decls_total`、`pndiff_warns`、`merge_groups`、`clang_exit_code`）。
2. 若 `pndiff_warns > 0`，先读 `PNDiffWarn.txt`，优先排查未决指针/整数告警。
3. 浏览 `type-catalog.json`：列出所有 **`anchors` 非空** 的 decl（名称、总字节数、字段偏移列表、`anchors`、
   `layout_group`），识别可能属于同一底层结构体的多份视图（如不同函数里访问同一组特征偏移的 `struct_*`）。
4. 浏览 `merge-list.auto.json`：了解自动模式已经合并了哪些组，哪些跨函数调用/全局变量加载的值仍分散在不同组或未入组。

### Step 2 — 语义分析与候选等价类判定

结合 `out.c` 与 `staged-input.ll` 逐函数追踪数据流与内存访问偏移，寻找**有确凿语义证据**的跨函数同类型指针：

- **正证据（满足至少两项优先）**：
  1. 相同特征偏移集合（例如多个函数都在 `+96` 递归、`+112` 迭代、`+16` 存/取 `FILE*`、`+40` 传给 `open()`）；
  2. 显式调用/返回/全局变量传递链闭合（如 `main` 从同一全局地址加载并分别传给 `FUN_A(arg0)` 和 `FUN_B(arg0)`，或 `FUN_A` 把节点指针直接传给 `FUN_B`）；
  3. 同一分配点（如 `malloc(N)`）返回后流向多个函数。
- **硬排除（禁止并入同一等价类）**：
  1. **不同指针层次**：`T*` 与 `T**`（如出参 `&head`、`&node->child`）；
  2. **内部字段槽位地址**：指向结构体内部偏移的栈/内存指针（常见为 `notdec_stack.native.ptr*`、`notdec_ram_ptr*` 或基址加非零常量后的值）；
  3. **不同结构体/外部不透明类型**：如宿主结构体 `FILEDESC*` 与其字段里的 `FILE*`、`DIR*`、`struct stat*`；
  4. **数组基址 vs 结构体基址**：如 `char** argv` 与结构体指针；
  5. **无结构证据的宽泛值**：在 `ValueTypes.txt` 中上下界均为 `uint:64` 或 `⊤` 且在函数内兼作整数/多用途寄存器的值，
     合并前务必单独做消融验证，防止把无关路径卷进来。

### Step 3 — 小步编辑 `merge-list.json`

1. 复制 `merge-list.auto.json` 为 `merge-list.json`，新建 `semantic.json`（`mode: "list"`）。
2. 每轮只合入**一类明确对象**（或把自动模式中分裂的 2-4 个同源组先并成一组，再补入漏掉的同源值）。
3. 对每个新加入的成员：
   - 先在 `SelectableValues.txt` 中精确匹配 `stable` 与 `type`；
   - 确认不与已有其他组冲突（若某成员已在另一组中，合并两个组或先查清原因，不要让同一成员同时出现在两个组里）；
   - 用 `python3 -m json.tool merge-list.json > /dev/null` 校验 JSON 合法性。

### Step 4 — 重跑 `notdec` 并采集反馈

**注意**：`list` 模式下**禁止**传 `--emit-merge-list`（`notdec` 校验层会直接报错拒绝）。

优先使用一键验证器（自动完成 JSON 前置校验、重跑 `notdec` + LLVM 22 `clang`、输出相对基线的紧凑 delta 与函数签名变化）：

```bash
python3 /sn640/NotDec-typerec-bench/scripts/verify_tr_config.py \
  --input "$INPUT_LL" \
  --semantic "$SEMANTIC_JSON" \
  --baseline-dir <auto-dir> \
  --out-dir "$OUT_DIR"
```

手工等价命令模板（验证器不可用时，假设输入为 `$INPUT_LL`，输出目录为 `$OUT_DIR`，配置为 `$SEMANTIC_JSON`）：

```bash
NOTDEC=/sn640/NotDec/build/bin/notdec
CLANG=/sn640/NotDec/llvm-22.1.0.obj/bin/clang

mkdir -p "$OUT_DIR/work"
NOTDEC_THREADS=1 NOTDEC_MERGE_STATS=1 \
  "$NOTDEC" "$INPUT_LL" \
  --tr-level=2 \
  --interactive-config="$SEMANTIC_JSON" \
  --emit-type-catalog="$OUT_DIR/type-catalog.json" \
  --llvm2c-diag="$OUT_DIR/llvm2c-diag.json" \
  --names-report="$OUT_DIR/names-applied.json" \
  --filter-unused-definitions \
  -g --work-dir="$OUT_DIR/work" \
  -o "$OUT_DIR/out.c" \
  > "$OUT_DIR/notdec.log" 2>&1

echo "notdec_exit=$?"
"$CLANG" -fsyntax-only "$OUT_DIR/out.c" > "$OUT_DIR/clang.log" 2>&1
echo "clang_errors=$(grep -c ' error:' "$OUT_DIR/clang.log" || true)"
```

每次重跑后，立即对比本轮与上一轮的关键指标：
- `notdec` 退出码必须为 `0`；
- `type-catalog.json` 中的 `summary.decls`、`summary.structs`、`summary.unions` 与独立 `layout_group` 数；
- `out.c` 中实际定义的 `struct X {` / `union X {` 数量；
- `work/PNDiff.warn.txt` 中的 `Warning:` 数量；
- `clang.log` 中的 `error:` 数量（不得比基线新增错误）；
- 抽查新 `out.c` 中受影响函数的参数类型与字段访问，确认类型更干净、未引入新的大 `union_*`。

### Step 5 — 判定去留、消融与命名

- **保留条件**：`notdec` 退出 0、`catalog_decls` 与 `c_decls` 下降（或持平但合并了分裂视图且未增加 `union`）、
  `out.c` 中目标函数的指针类型统一且无畸形重叠、`clang` 错误不增。
- **回退/消融条件**：若合并后 `catalog_decls` 或 `catalog_unions` **反升**，或某函数出现大量新增 `Us_*`/`union_*` 面板，
  说明批次中混入了不兼容成员（如多用途寄存器、偏移视图或 `⊤`/整数形参）；将该批次拆分二分消融，只保留净收益且语义纯正的成员。
- **命名阶段**：合并基本收敛后，编写 `names.json`：
  - 给已确认语义的主结构体及其高置信字段（按字节 offset）命名；
  - 给已确认行为的函数（`@FUN_xxxx`）和形参（`FUN_xxxx::argN`）命名；
  - 重跑后检查 `names-applied.json`，确保 `summary.diagnostics == 0`（有诊断则修正 anchor 或删除无效项）。
- **停止条件**：所有高置信跨函数同源结构体指针均已合并、剩余 `struct_*`/`union_*` 均为外部库不透明类型或证据不足的局部视图、
  高置信命名已全部零诊断生效 → 停止迭代，写出简洁总结。

---

## 4. 红线纪律

1. **严禁作弊/信息泄漏**：绝对禁止读取任何 `debug-info/`、`.debug-carrier`、`truth.ll`、
   `groundtruth.yaml`、源码目录（如 `source-ir/src/`）或外部已写好的 `interactive/` 答案文件；
   只能依据本轮提供的冻结 IR、基线产物与自己迭代生成的产物推断。
2. **文件写入边界**：只允许修改任务指定的交互配置目录与临时/运行输出目录；
   严禁修改冻结 `inputs/`、`runs/<baseline>/` 或 `/sn640/NotDec` 源码。
3. **诚实汇报**：未确认语义的字段/函数不要编造名字；遇到明显工具限制或回退案例，如实记录。

---

## 5. 常见翻车速查

| 现象 | 原因 | 处理 |
|---|---|---|
| `notdec` 报错 `cannot re-export` | `list` 模式下仍传了 `--emit-merge-list` | 去掉 `--emit-merge-list` |
| `notdec` 报错落入 `Other` / `TR != nullptr` | 输入 IR 缺少 `target triple` | 使用基线生成的 `staged-input.ll` |
| `merge-list.json` 解析失败 | `version != 2`、组内成员 < 2、成员重复、缺少 `kind`/`stable`/`type` | 按 §2.2 修复并用 `json.tool` 校验 |
| 新加成员未生效 | `stable` 拼写与 `SelectableValues.txt` 不一致，或 `unit` 不匹配 | 精确核对 `SelectableValues.txt` 与 `merge-list.auto.json` 的 `unit` |
| 合并后 `catalog_decls` / `union` 反升 | 混入了不同指针层次、偏移指针或宽泛 `uint:64`/`⊤` 形参 | 立即回退并做二分消融定位罪魁成员 |
| `names-applied.json` 出现 `diagnostics > 0` | anchor 不存在、为 C 关键字、或指向无 anchor 的内部 union | 改用 `type-catalog.json` 中真实存在的 `anchors` 项 |
