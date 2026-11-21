# llvm2c 自主维护：代码清理与目录收敛

## 用户原始 prompt

> 对于llvm2c项目，这套代码由你来负责，做什么、怎么搭都由你决定，以后也由我来继续维护。
>
> 当前没有AGENTS.md，但是这个文件一定要精简。因此只放这些内容：
> - 首先把这句话放进去：这套代码由你来负责，做什么、怎么搭都由你决定，以后也由我来继续维护。
> - 其次简单介绍一下控制流结构恢复目前是参考 Angr 的算法，尝试复刻过来。记录一下angr的代码仓库路径
>
> angr的仓库好像还没有从 pc 这台ssh 机器上尝试同路径迁移过来，然后拉一下，使它跟上 GitHub 的最新进度。
>
> 然后就开始思考: 这套代码由你来负责，做什么、怎么搭都由你决定，以后也由我来继续维护。从这个角度来说，当前代码中是否有冗余代码值得合并。而且当前的文件名以及文件夹代码文件的布局是否合理？以及其他值得清理或重构的地方。

## 已完成（本轮开始时的两项事务）

- `external/NotDec-llvm2c/AGENTS.md` 新建，只保留用户指定的两段内容。
- Angr 仓库按同路径约定克隆到 `/sn640/angr`（GitHub master `80c962c99`）。
  angr 侧结构恢复代码在 `angr/analyses/decompiler/`，与本仓库 `lib/Structuring/` 对应。

## 现状测量

规模：`lib/` + `include/` 约 2.2 万行；`test/` 约 2.5 万行（其中
`structuring_analysis_test.cpp` 单文件 1.6 万行）。

目录双轨：

| 旧树 | 新树 | 状态 |
| --- | --- | --- |
| `include/notdec-llvm2c/Interface/{ExtValuePtr,ValueNamer,StructManager,Utils,HType}.h` | `include/notdec-backends/Core/*.h` | 新树是**转发头**，几乎无人使用（0–2 处引用）；真实定义在旧树 |
| `lib/notdec-llvm2c/Interface/*.cpp` | `lib/Core/` | `lib/Core/CMakeLists.txt` 编译的是 `../notdec-llvm2c/Interface/*.cpp`，本目录没有任何源文件 |
| `include/notdec-llvm2c/*.h`（C 后端） | `include/notdec-backends/C/*` | 新树只有 20 行 `Backend.h` 转发 |
| `lib/Structuring/` + `include/notdec-backends/Structuring/` | — | angr 移植，命名自洽 |

其他事实：

- 两个同名 `ValueNamer`：`notdec::ValueNamer`（Interface，给 decl/字段起名）和
  `notdec::llvm2c::ValueNamer`（StructuralAnalysis.h，给 IR 值起名）。
- `include/notdec-llvm2c/StructuralAnalysis.h` 805 行装 9 个类；`StructuralAnalysis.cpp`
  3835 行、73 个顶层函数，同时承担 AST 构建、语句 CFG、structured-goto 适配、诊断。
- 死代码：`include/notdec-llvm2c/LoopGotoRewriter.h`（170 行，0 引用、无实现）、
  `include/notdec-llvm2c/Interface/Range.h`（纯转发，0 引用）、仓库根的 `ast.c`
  （20 行 dual-pointer 模板手工样例，0 引用）。
- `test/rellic`：304K、50 个 case + `headergen/`，没有 runner，`decompile.sh` 里写死
  `clang-14` 和旧构建路径。
- `CHANGELOG.md` 最后一条 2024-06，之后 800+ 提交没有记录。
- 无 LICENSE / ATTRIBUTION；`ASTPrinter/{StmtPrinter,TypePrinter}.cpp`（约 4500 行）
  是 clang 打印机的本地副本，文件里没有任何来源说明。
- `Interface/Utils.h` 里放的是 `startswith`/`int_to_hex` 这类通用小工具。
- parent NotDec 有 10 处 include `notdec-llvm2c/Interface/ExtValuePtr.h`，且
  `install(DIRECTORY external/NotDec-llvm2c/include/)` 把这些头作为对外接口安装。

## 结论

1. 冗余的核心不是"重复实现"，而是**一次没做完的目录迁移**：新旧两套 include 树并存，
   新树是转发壳、旧树是真身，`lib/Core` 是个只为编译别处源码而存在的空目录。
2. 命名问题集中在 C 后端：`StructuralAnalysis`（其实是大杂烩）、`StructuredGoto`
   （其实是 structuring driver + 语句发射器）、`Goto`（其实是"没被结构化的块"的兜底）、
   `StructuringContext`（其实是语句 CFG 变换基类）。`lib/Structuring/` 反而命名清楚。
3. 真正可删的死代码不多（约 200 行 + 一个手工样例 + 一个无 runner 的语料目录），
   主要是**归属错位**和**缺失的说明/许可**。

## 阶段计划

### P0 清理（本轮完成）

- 删除死文件：`LoopGotoRewriter.h`、`Interface/Range.h`。
- `ast.c` 移到 `test/fixtures/dual_pointer_template.cpp`（它是 C++ 片段，且只用于手工
  验证 dual-pointer 模板模式），加一行说明。
- 给 `ASTPrinter/{StmtPrinter,TypePrinter}.cpp` 补来源说明（clang 打印机副本 + 本地改动
  位置），为以后同步 LLVM 版本留线索。

### P1 目录收敛（本轮完成，带兼容层）

方向：以 `notdec-backends/` 为唯一权威树，`notdec-llvm2c/Interface/` 退化为一行转发壳
（给 out-of-tree 消费者如 microsub2 留一个版本周期）。

- 真实头文件搬到 `include/notdec-backends/Core/`，`lib/notdec-llvm2c/Interface/*.cpp`
  搬到 `lib/Core/`，`lib/Core/CMakeLists.txt` 变成真正的 core 目标。
- llvm2c 内部 include 全部改指向新树；parent NotDec 的 10 处 include 同步改。
- 保留旧路径转发头，文件里注明"过渡期兼容，X 版本后删除"。

### P2 命名与拆分（下一轮，带全量回归）

- `lib/notdec-llvm2c/` → `lib/c-backend/`；`StructuralAnalysis.{h,cpp}` 拆成
  驱动（`decompileModule`/demote/ABI）、`SAContext`、`TypeBuilder`、`ExprBuilder`、
  `CFGBuilder` 四个编译单元。
- 重命名：`StructuredGoto` → `StructuringDriver`、`Goto` → `GotoFallback`、
  `StructuringContext` → `StmtCFGPassBase`；两个 `ValueNamer` 分别改成
  `DeclNamer` / `ValueNamer`。
- `Utils.h` 里的 pass 定义挪到 `Passes.h`；`Interface/Utils.h` 的小工具并入
  `notdec/Support/` 之类的公共小工具。

### P3 测试与文档（与 P2 并行）

- `test/rellic` 要么补 runner 并进 CTest，要么删掉；`test/sysy` 的 `Makefile` 建议并入
  CMake（现在 CTest 已经有一份）。
- `CHANGELOG.md`：重写成 ROADMAP + "历史见 git log"，或直接删除。
- LICENSE / ATTRIBUTION：需要 owner 决定许可证，先记录在案。

## 风险

- P1 改动的是**安装出去的公共头路径**。本机只有 NotDec 一个消费者；microsub2 不在本机。
  兼容转发头把这个风险压到"删壳"那一天。
- P2 的拆分是纯移动 + include 调整，验证靠全量 ctest + SysY + fortune 反编译 A/B
  （`ValueTypes.txt`、C 产物 diff 都应为空）。

## 实现日志

### P0 清理（llvm2c `564f4ca`）

- 删除 `include/notdec-llvm2c/LoopGotoRewriter.h`（170 行，0 引用、无实现）和
  `include/notdec-llvm2c/Interface/Range.h`（纯转发、0 引用）。
- 仓库根 `ast.c` → `test/fixtures/dual_pointer_template.cpp`，文件头注明它是
  `NOTDEC_LLVM2C_DUAL_PTR_TEMPLATE=1` 的手工样例、不在自动测试里。
- `ASTPrinter/{Stmt,Type}Printer.cpp` 加来源说明（clang 打印机副本、存在本地改动）。

### P1+P2 目录收敛与命名（llvm2c `6a3f713`，parent `7d0fbd4c`）

- 真实定义搬到 `include/notdec-backends/Core/`（ExtValuePtr/ValueNamer/
  StructManager/Utils/HType），`lib/notdec-llvm2c/Interface/*.cpp` 搬到 `lib/Core/`，
  `lib/Core/CMakeLists.txt` 只编译本目录源码。
- 旧路径 `include/notdec-llvm2c/Interface/*` 变成一行转发头（过渡层，注明删除条件）。
- parent NotDec 的 10 处 include 改到新树。
- 重命名：`StructuringContext`/`IStructuralAnalysis` → `StmtCFGPass`；
  `StructuredGoto` → `StructuringDriver`；`Goto` → `GotoFallback`；
  `notdec::llvm2c::ValueNamer` → `IdentifierNamer`（访问器
  `getIdentifierNamer()`）。`lib/Structuring` 里的 `StructuredGoto`（goto 边记录）
  保持原名，对应 angr `goto_manager.StructuredGoto`。

验证（两次改动各自跑过）：

- `cmake --build build --target all -j 8` 通过。
- `ctest --test-dir build -j 4`：51/53；`structuring-smoke`、
  `sailr-bench2-migration` 仍是既有失败。
- fortune `make decompile`：退出码 0、`syntax: ok`、`llvm2c-diag` errors=0。

### P2 拆分完成（llvm2c `8ddeb43` `7e59196` `90e8151` `a87935a` `7729cb5` `445b6c8` `2480425`）

`StructuralAnalysis.cpp` 3835 行 → 删除，按职责分成 7 个编译单元，每一步单独提交并
跑同一组验证：

| 提交 | 新文件 | 内容 |
| --- | --- | --- |
| `8ddeb43` | `GEPLowering.cpp` | `tryStructuralGEP`/`buildByteOffsetGEP`/`ptrAdd`/`tryGepZero`/`handleGEP` |
| `7e59196` | `TypeBuilder.cpp` | IR/恢复类型/ABI → clang 类型 |
| `90e8151` | `ExprBuilder.cpp` | 表达式构建 + 零值兜底；顺带删除死代码 `handleLLVMCast` |
| `a87935a` | `CFGBuilder.cpp` | 15 个 instruction visitor + `LoadExprCreater`；新增 `CBackendHelpers.h` |
| `7729cb5` | `ExprLowering.cpp` | cast/比较/二元运算的自由函数 |
| `445b6c8` | `CBackend.cpp`/`CBackendHelpers.cpp` | `demoteSSAFixHT`、过期类型修剪、`decompileModule`、共享小工具 |
| `2480425` | `SAContext.cpp`/`SAFuncContext.cpp`/`IdentifierNamer.cpp` | 模块级上下文、每函数状态、命名器 |

过程中修掉的两个隐患：

- `getNewIdentifierInfo` 模板定义原来只在 `StructuralAnalysis.cpp` 里，靠"别的 TU
  引用同一 mangled 符号"才能链接；现在定义在 `StructuralAnalysis.h`。
- `sharedValueName` 被两个新 TU 共用，移入 `CBackendHelpers`。

验收（每个提交后都跑）：fortune `make decompile` 的 C 产物 md5 始终是
`c905746ca818e0a59010e0dd37189870`，与拆分前逐字节一致；`ctest -j 4` 51/53
（两个既有失败不变）。

规模：C 后端最大文件从 3835 行降到 1910 行（`TypeManager.cpp`），其余大多在
500–1500 行。

### P2 收尾 + P3（llvm2c `3a60035` `0b4a1de` `4bd67d3` `2ddb2cd`）

- `3a60035` `0b4a1de`：`Utils.h` 里的 4 个 IR pass 拆到 `Passes.h`，实现从
  `Utils.cpp` 拆到 `Passes.cpp`。`Utils.cpp` 883 → 344 行，只剩小工具和表达式
  构造；`Passes.cpp` 565 行。
- `4bd67d3`：删除 `test/rellic`（304K、68 个文件，2024-04 一次性导入的第三方
  语料，`decompile.sh` 里写死 clang-14 和已不存在的构建路径，无 runner、无文档
  引用）；`CHANGELOG.md` 重写为 ROADMAP（原来 2024-06 之后未维护，且 TODO 与
  Changelog 两节重复）。
- `2ddb2cd`：`test/structuring/structuring_analysis_test.cpp`（16485 行、325 个
  用例）拆成 `cases/` 下 12 个主题文件 + `structuring_analysis_test_helpers.h`
  （57 个夹具，匿名命名空间）+ `structuring_analysis_test_main.cpp`（325 条声明
  与保持原顺序的调用）。最大 3805 行，最小 97 行；测试二进制名不变。
- `test/sysy` 复查后确认不是重复入口：`test/sysy/CMakeLists.txt` 只是把 Makefile
  包成 ctest 用例，Makefile 仍是手工跑批入口，保留现状。

验证：`structuring-analysis-test` 退出码 0；`ctest -j 4` 51/53；fortune C 产物
md5 不变；SysY 99/99。

### 计划执行情况

1. ~~抽 GEP lowering~~ → `GEPLowering.cpp`（`8ddeb43`）。
2. ~~抽 TypeBuilder~~ → `TypeBuilder.cpp`（`7e59196`）。
3. ~~抽 ExprBuilder~~ → `ExprBuilder.cpp`（`90e8151`）。
4. ~~抽 CFGBuilder~~ → `CFGBuilder.cpp` + `CBackendHelpers.h`（`a87935a`）；
   表达式层自由函数 → `ExprLowering.cpp`（`7729cb5`）；驱动 → `CBackend.cpp`
   （`445b6c8`）；`SAContext`/`SAFuncContext`/`IdentifierNamer` 各自成文件
   （`2480425`）。
5. ~~`Utils.h` 的 pass 定义 → `Passes.h`（`3a60035`）与 `Passes.cpp`（`0b4a1de`）；
   structuring 测试单文件拆分（`2ddb2cd`）~~。
6. P3：~~删除 `test/rellic`~~、~~`CHANGELOG.md` 改 ROADMAP~~（`4bd67d3`）；
   `test/sysy` 复查后确认 Makefile 与 ctest 不是重复入口，保留。

仍未做（需要 owner 或后续单独立项）：

- LICENSE / ATTRIBUTION：需要选定许可证；`ASTPrinter` 里的 clang 副本已经补了
  来源说明，但仓库整体还没有 LICENSE 文件。
- 可选的进一步拆分：`TypeManager.cpp`（1910 行）、`StructuringDriver.cpp`
  （1484 行）、`CFGBuilder.cpp`（867 行）目前仍在 500–2000 行区间，没有再拆的
  紧迫性。

每一步的验收：`cmake --build build --target all -j 8`、`ctest -j 4`（基线是
51/53，`structuring-smoke`、`sailr-bench2-migration` 为既有失败）、fortune
`make decompile` 的 C 产物与改动前逐字节一致（纯移动不应改变输出）。
