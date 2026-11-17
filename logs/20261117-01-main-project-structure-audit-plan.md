# 主项目结构审计与重构计划（NotDec main project only）

## 用户原始 prompt

> 这套代码由你来负责，做什么、怎么搭都由你决定，以后也由你来继续维护。
>
> 从这个角度考虑，当前代码中还有什么需要优化的地方，比如重复的代码合并使用一块逻辑，以及过长的文件的拆分，不合适的文件名重命名，代码的目录布局，每个函数所存放的位置，这些都看看有没有值得改进的地方。
> 范围暂时仅包括NotDec主项目里面。

## 0 范围与方法

- 范围：顶层仓库的 `src/`、`include/`、`src/CMakeLists.txt`；不包含 `external/` 三个 submodule
  和 `test/` 的测试内容（只同步受源码路径耦合的脚本/文档）。
- 方法：目录与 LOC 统计、头文件/实现文件映射、函数体重合并检测、构建清单比对、
  符号引用扫描、全量 `ctest` 基线。
- 结论先行：主项目当前 42k 行（`src/` 30.7k + `include/` 11.2k），主要问题是
  **一个 1.5 万行的 TU、一个 1.9k 行的 ”generator“ 头、evm 目录名与内容不符、
  约 1.8k 行死代码/孤儿文件、以及 7 处成对复制的 helper**；目录与 CMake target 的对应关系
  也已失效。计划分 6 批推进，每批单独提交并做产物等价验证。

## 1 基线

- 构建：`build/` 为已配置的 Ninja 目录，`ninja -C build` 无待办；`build/bin/notdec`
  时间戳 2026-11-17 13:52。
- 测试：`ctest --test-dir build -j4` 共 54 个，41 s，**45 通过 / 9 失败**，失败均为本次改动
  之前已存在，按性质分四类：
  - 环境：`sysy-tests`（#1、#4）`make: clang-14: No such file or directory`。
  - 结构化后端（`external/NotDec-llvm2c` 路径）：`structuring-smoke`（#5）、
    `sailr-bench2-migration`（#9）缺 `return`/`goto structured_block_*` 代理。
  - `Retypd.TypeBuilderRecursiveRecordSetAnchorsPointeeRecord`（#44）binarysub TypeBuilder 断言。
  - oracle 漂移：`notdec.evm.solidity_patterns`（#48，7 个 case，但 `cpp_marker_mapping: matched`）、
    `notdec.type_recovery.{llvm_ir,evm,sysy}.tr_level_2`（#51/#52/#53；例如
    `06_SimpleRecursive2` 期望 `rec_12` / 实际 `rec_14`，且两个 allocator 名称互换）。
- 确定性：同一二进制连续跑两遍 `test/run_type_recovery_suite.py`（不同 workdir），
  `.htypes` 产物逐字节相同，`.log` 仅绝对路径不同。因此可以用“改动前后产物逐字节 diff”
  作为等价性判据，而不依赖当前是红的快照 oracle。

## 2 发现 A：死代码与孤儿文件（约 1.8k 行）

| 路径 | 行数 | 证据 |
| --- | ---: | --- |
| `src/Passes/Global.cpp` | 83 | 不在 `src/CMakeLists.txt`；定义 `notdec::frontend::passes::stack`，使用 LLVM 15 起已删除的 `getPointerElementType()`，在当前 LLVM 22 下无法编译 |
| `src/Passes/FunctionRenamer.cpp` | 43 | 不在构建清单；`PassManager.cpp:299` 的调用点已注释 |
| `src/TypeRecovery/mlsub/MLsubGraph.cpp` | 20 | 不在构建清单；文件体为空 |
| `src/TypeRecovery/mlsub/MLsubGraph.h` | 32 | 只定义 `ConstraintGraph`，全仓库唯一使用点是 `MLsubGenerator.h:224` 的注释 `// ConstraintGraph CG;` |
| `src/TypeRecovery/mlsub/Schema.h` | 103 | 全仓库没有任何 `#include` |
| `src/TypeRecovery/mlsub/TypeBuilder.h` | 6 | 只 `#include "binarysub/TypeBuilder.h"` 的转发头 |
| `src/Utils/RangeUtils.cpp` + `include/notdec/Utils/RangeUtils.h` | 819 + 95 | 不在构建清单；无任何引用，retypd 时代遗留 |
| `include/notdec/Utils/CallGraphDotInfo.h` | 200 | `MLsubGenerator.cpp:7` 只 include，`CallGraphDOTInfo` 无使用 |
| `include/notdec/Utils/AllSCCIterator.h` + `SingleNodeSCCIterator.h` | 227 | 只被 `MLsubGenerator.cpp:21` include，`SingleNodeSCCIterator` 无使用 |
| `src/Utils/Utils.cpp` | 40 | `getFuncSetName`/`equal`/`toString(clang::QualType)` 均无调用；唯一的 clang AST 依赖来自最后一个函数 |
| `include/notdec/Utils/Utils.h` 内 | ~90 | `extern logLevel`（无定义）、`is_size_t`/`assert_size_t`、`node_with_erase`、`DSULink`、`emplace_atom`、`since`、`equal`、`getFuncSetName` 均无调用 |
| `src/Passes/PassManager.cpp` 内 | ~40 | `HelloWorld`/`HelloModule`（llvm-tutor 模板）、`find_special_gv()`（无调用者）、`DecompileConfig::SP/Mem` |
| `src/Passes/StackAlloca.h` 内 | ~60 | 整段注释掉的 `RangeSpliting` |
| `src/Passes/notdec_retypd_provider/` | 357（Python） | GrammaTech retypd-ghidra-plugin 的改名副本，C++ 侧无任何引用，也不在构建里 |
| `include/notdec/DecompilerContext.h` | 4 | `builder`、`namedValues` 字段只在本头文件出现，wasm lifting 时代遗留 |

## 3 发现 B：重复实现

1. `getUInt64Constant` 有两份完全相同的实现：`src/Passes/evm/SolidityPatterns.cpp:969`
   （已是 `detail::getUInt64Constant`，在 `SolidityPatternUtils.h:257` 导出）和
   `src/Passes/evm/MemoryBufferAnalysis.cpp:30`（匿名命名空间）；另有一份变体
   `getUInt64FromConstant(const Constant*)` 在
   `src/Passes/evm/solidity-patterns/HTypeStoreEvidence.cpp:12`。
2. `getRewriteKindCode` 在 `SolidityPatterns.cpp:773`（导出）与
   `CheckedBoundsPass.cpp:21`（匿名命名空间）逐行重复，两处注释还不同，容易漂移。
3. `getCalldataArg` 有 3 份：`AbiDecodeResultPass.cpp:41`、`AbiDecoderHelperRenamePass.cpp:60`、
   `EvmCalldataAccessPass.cpp:102`；而 `detail::getEvmCalldataArgument`
   （`SolidityPatterns.cpp:332`）已经是同一语义的导出版本。
4. `isCurrentCalldataPointer` 两份（`AbiDecodeResultPass.cpp:63`、`AbiDecoderHelperRenamePass.cpp:73`）；
   `isCalldataLoad`/`isCalldataAddress`/`isCalldataPointer` 在 4 个文件里各有一套轻微不同的版本。
5. 值依赖递归有三套名字、两套实现：`detail::dependsOnValue` / `detail::dependsOnCallTo`
   （`SolidityPatterns.cpp:1047-1096`）与 `AbiDecoderHelperRenamePass.cpp:112` 的
   `valueDependsOn`；`AllocatorBoundaryAnalysis.cpp:275` 还有一套带 budget 的 `valueDependsOn`。
6. `isSameValue` 同名不同义：`MemoryBufferAnalysis.cpp:28` 是 `LHS == RHS`；
   `SolidityPatterns.cpp:953` 会看穿 free-memory-pointer 的 load/store 并比较等价地址。
   两者处在父子命名空间（`evm` 的匿名空间 vs `evm::detail`），`MemoryBufferAnalysis.cpp`
   里对 `isSameValue` 的调用会静默选中简单版本。
7. 元数据常量有两种风格：`SolidityPatterns.h:12-35` 的 `extern const char *KIND_*`（实现于
   `SolidityPatterns.cpp:31-50`）与 `SolidityPatternUtils.h:38-43` 的
   `inline constexpr llvm::StringLiteral`；`AllocAnnotator.h`、`StackAlloca.h` 又沿用前一种。
8. 输出/后端桥接 pass 重复骨架：`MLsubNotdecLLVM2C`（`PassManager.cpp:140-179`）与
   `MLsubNotdecSolidity`（`PassManager.cpp:182-224`）都是“取 HType → 打开 `raw_fd_ostream`
   → 报错 → decompile → 打印”的 20 行同构代码。
9. CLI 重复：`NotDec.cpp:427-457` 的 `.wasm` 与 `.wat` 分支各写一遍相同的 `wasm::Options`
   构造；`NotDec.cpp:481-505` 的 `.ll` 与 `.bc` 分支各写一遍 `raw_fd_ostream` 打开与报错。

## 4 发现 C：过长文件与职责混杂

| 文件 | 行数 | 混杂的职责 / 拆分依据 |
| --- | ---: | --- |
| `src/TypeRecovery/mlsub/MLsubGenerator.cpp` | 14954 | 环境变量解析与配置（~70-4100）、`ConstraintsGenerator::run`/`createFunctionNodes`（4062-4200）、merge scope/frame veto（4208-5464）、struct-ptr 合并策略（5543-6670）、call 接口合并（6672-8260）、deferred ptr-add/store/PNI 桥接（8583-9010）、`MLsubRecovery` 驱动与 summary/override（9010-11590）、`prepareSCC`（11588-12263）、`MLsubVisitor`（12463-14800）、EVM 存储语义（12857-14248） |
| `include/notdec/TypeRecovery/mlsub/MLsubGenerator.h` | 1964 | `ConstraintsGenerator`（221-1695，~394 个成员函数声明）、`SCCData`/`AllGraphs`、`MLsubRecovery`（1726-1937）、两个 pass（1938-1961）、以及数据 struct（timing、`EVMStoreEvidence`、`BoundOriginTable`） |
| `src/Passes/evm/solidity-patterns/CheckedBoundsMatchers.cpp` | 4629 | checked mul/add/sub、signed 溢出、calldata/memory/storage 数组边界、enum/index 边界、步进循环，全部在一个匿名命名空间里，只导出 `matchCheckedBoundsGuard` |
| `src/TypeRecovery/mlsub/PostConstraintCheckpoint.cpp` | 1674 | 实现 `MLsubRecovery` 的 checkpoint 方法，但没有对应头文件，文件名也不体现“这是 MLsubRecovery 的第二个 TU” |
| `src/Passes/evm/SolidityPatterns.cpp` | 1099 | 名称是“patterns”，内容是：`KIND_*` 常量 + `EvmYulFunctionSummaryPass::run`（185-288）+ `EvmCalldataViewCleanupPass::run`（289-319）+ 约 780 行共享 matcher helper |
| `src/Passes/PassManager.cpp` | 560 | pipeline 组装 + `UndoInstCombine`（96-136）+ 3 个输出 pass（140-253）+ 2 个 tutorial pass + 死函数 |
| `src/NotDec.cpp` | 509 | CLI 选项定义 + 155 行交叉校验（257-411）+ 输入分发 + 输出写入 + 异常处理 |

## 5 发现 D：目录与命名

- `src/Passes/evm/solidity-patterns/` 是仓库唯一的 kebab-case 目录，且名字已不准确：
  21 个文件里只有 `CheckedBoundsMatchers`/`SelectorEntryMatchers` 算“pattern”，
  其余是 ABI 解码、calldata 访问、storage 重写、事件日志、payability、revert。
- `src/Passes/evm/` 根下放的是“共享 helper”（`SolidityPatterns.cpp`、`MemoryBufferAnalysis.cpp`），
  而真正的 pass 放在子目录，与实际依赖方向相反。
- 文件名与内容不符：
  - `src/Passes/StackAlloca.cpp` 实现的是 `LinearAllocationRecovery`（`StackAlloca` 已不存在）。
  - `include/notdec/Passes/ReorderBasicblock.h` 拼写应为 `ReorderBlocks`（pass 名是 `ReorderBlocksPass`）。
  - `src/Utils/RuntimeSupport.cpp` 实现的是 `notdec::setWorkDir/getWorkDirOpt/appendWorkDirLog/join`，
    与“runtime support”无关。
  - `include/notdec/Passes/MemOpMatcher.h` 同时声明 `MemsetMatcher`、`MemcpyMatcher`、
    `MemsetStoreFuser` 三个 pass；前两者有 `MemOpMatcher.cpp`，第三者却是 `MemsetStoreFuser.cpp`。
  - `include/notdec/Passes/evm/SolidityPatterns.h` 声明全部 13 个 EVM pass，没有同名实现文件。
  - `include/notdec/Passes/evm/SolidityPatternUtils.h` 是 313 行、约 120 条声明的杂项桶
    （元数据、calldata、数值判定、storage matcher、checked bounds、HType view 混在一起）。
  - `include/notdec/TypeRecovery/LowTy.h` 的函数在 `namespace notdec::retypd` 下，
    retypd 实现已被 mlsub/binarysub 取代。
  - `include/notdec/TypeRecovery/mlsub/MLsubGenerator.h` 名字只覆盖了 `ConstraintsGenerator` 一部分，
    还包含 recovery 驱动、两个 pass、计时、EVM evidence 等。
- `src/Passes/notdec_retypd_provider/` 把 Python 第三方参考实现放进 C++ 源码树。
- 目录与 CMake target 已不对应：`notdec-typerecovery` 的源文件来自
  `Passes/`（`DangerousTypePatternScan`、`FreePhiSplitPass`、`MemsetStoreFuser`）+
  `TypeRecovery/` + `Utils/`；`notdec-evm-pattern-utils` 只取 `Passes/evm/` 下的 3 个文件；
  `notdec-core` 混装通用 pass 与全部 EVM pass。新人无法从目录判断一个文件属于哪个库。

## 6 发现 E：函数存放位置

- `UndoInstCombine`（`PassManager.cpp:96`）、`MLsubNotdecLLVM2C`/`MLsubNotdecSolidity`/
  `HTypeDumpPass`（140-253）都是可独立使用的 pass，却定义在“pipeline 组装”文件里。
- `find_special_gv`（288-295）是死函数，还带着 `DecompileConfig::SP/Mem` 两个死字段。
- 两个 EVM pass 的实现（`EvmYulFunctionSummaryPass::run`、`EvmCalldataViewCleanupPass::run`）
  放在共享 helper 文件 `SolidityPatterns.cpp` 里。
- CLI 校验分散两处、错误处理不一致：`main` 里返回 `1`（`NotDec.cpp:257-411`），
  `DecompileConfig::build_passes`（`PassManager.h:131-165`）里直接
  `llvm::errs() << ...; std::abort();`；`PassEnv::build_passes` 又对 EVM 的 tr-level 打印 warning
  后自行 clamp。`--dump-htypes requires tr-level >= 2` 这类校验本应只出现在 CLI 边界。
- `PassEnv::build_passes` 有 8 个位置参数（`PassManager.h:98-104`），调用点必须记住顺序；
  `MergeStructPtrLoadStore` 的默认值在 `PassEnv`（false）与 `DecompileConfig`（来自 `Options`，true）
  之间也不一致，属于易错设计。
- `PassEnv` 构造函数里手工维护 8 条 `addClassToPassName` 映射（`PassManager.cpp:49-67`），
  漏掉了 `MLsubRecoveryMain`/`MLsubRecoveryOpt` 等实际在跑的 pass。

## 7 目标布局（提案）

约定：模块目录 PascalCase（`Passes/`、`TypeRecovery/`、`Utils/`、`Cli/`），
架构/算法子目录小写（`evm/`、`mlsub/`、`abi/`），与现有 `Passes/evm`、`TypeRecovery/mlsub` 保持一致。

```
src/
  main.cpp                          # 原 NotDec.cpp，只剩 main
  cli/Options.cpp                   # 所有 cl::opt + parseOptions()
  cli/OptionsValidation.cpp         # 交叉校验，返回错误信息而不是 abort
  cli/InputLoader.cpp               # .ll/.bc/.wasm/.wat -> Module
  cli/OutputWriter.cpp              # .ll/.bc 输出
  Passes/PassManager.cpp            # 只做 pipeline 组装
  Passes/UndoInstCombine.cpp
  Passes/LinearAllocationRecovery.cpp   # 原 StackAlloca.cpp
  Passes/ReorderBlocks.cpp             # 原 ReorderBasicblock.cpp
  Passes/MemsetStoreFuser.cpp       # 自带头文件
  Passes/output/LLVM2COutput.cpp    # 原 PassManager.cpp 的后端桥接 pass
  Passes/output/SolidityOutput.cpp
  Passes/output/HTypeDump.cpp
  Passes/evm/Passes.h               # 原 SolidityPatterns.h
  Passes/evm/support/               # 原 evm/ 根下 helper + solidity-patterns 的 HType* helper
    PatternHelpers.{h,cpp}          # 原 SolidityPatterns.cpp 的 helper 部分
    MetadataKinds.{h,cpp}           # KIND_* 常量 + add*Metadata
    MemoryBufferAnalysis.{h,cpp}
    HTypeBufferView.cpp
    HTypeStoreEvidence.cpp
    PublicEntryConstants.cpp
  Passes/evm/abi/                   # Abi{DecodeResult,DecoderHelperRename,ParamRecovery,Return}Pass,
                                    # EvmCalldataAccessPass, EvmHelperInliningPass, EvmCalldataViewCleanup
  Passes/evm/storage/               # EvmStorageHighLevelRewritePass, StorageAccessMatchers
  Passes/evm/guard/                 # PayabilityGuard*, SolidityRevertPass, CheckedBounds*
  Passes/evm/entry/                 # SelectorEntry*, EventLogPass
  TypeRecovery/LowTypeUtils.{h,cpp} # 原 LowTy，命名空间 notdec::retypd -> notdec
  TypeRecovery/mlsub/MLsubRecovery.{h,cpp}      # 驱动 + 两个 pass + summary/override
  TypeRecovery/mlsub/ConstraintsGenerator.h     # 类声明（原 MLsubGenerator.h 主体）
  TypeRecovery/mlsub/ConstraintsGenerator.cpp   # 配置/run/genTypes/lowering
  TypeRecovery/mlsub/ConstraintsGeneratorMerge.cpp
  TypeRecovery/mlsub/ConstraintsGeneratorCall.cpp
  TypeRecovery/mlsub/MLsubVisitor.cpp
  TypeRecovery/mlsub/EVMStorageSemantics.cpp
  TypeRecovery/mlsub/MLsubCheckpoint.cpp        # 原 PostConstraintCheckpoint.cpp
  TypeRecovery/mlsub/Types.h                    # timing + SCCData + BoundOriginTable 等纯数据
  TypeRecovery/mlsub/EVMStoreEvidence.h         # 给 EVM pass 减头文件依赖
  Utils/WorkDir.{h,cpp}             # 原 RuntimeSupport.cpp
  Utils/Files.{h,cpp}               # getSuffix / readFileToString / printModule / join
  Utils/Logging.h                   # log_level
tools/retypd-provider/              # 原 src/Passes/notdec_retypd_provider
```

## 8 分批实施计划

每批一个（或一组）提交，批内不夹带行为改动；每批结束后跑 §9 的验证。

- **A 死代码清理**（已完成：`6e4b67d1`）：删除 §2 表中的文件/符号；`Utils.cpp` 删除后
  `Utils.h` 里对应声明一起删；`PassManager.cpp` 删 tutorial pass 与 `find_special_gv`；
  `StackAlloca.h` 删注释块；`DecompilerContext` 删 `builder`/`namedValues`；
  Python provider 移到 `tools/`。净减约 1.8k 行。
- **B EVM helper 去重**：新增 `Passes/evm/support/PatternHelpers.{h,cpp}`（先沿用现路径，
  目录迁移放 D 批）集中 §3 第 1-5 条；`MemoryBufferAnalysis.cpp` 的 `isSameValue` 改名为
  `isSamePointerValue` 并注释两种语义；`KIND_*` 统一为 `inline constexpr StringLiteral`，
  集中到 `MetadataKinds.h`。删除 6 个文件的匿名副本；`CheckedBoundsMatchers.cpp:110`
  的前向声明改为 include。验证时额外跑 `scripts/audit-checked-bounds.py`，
  输出必须仍是 `cpp_marker_mapping: matched`。
- **C CLI 拆分**：`NotDec.cpp` -> `src/main.cpp` + `src/cli/*`；交叉校验改为返回
  `std::optional<std::string>`；`DecompileConfig::build_passes` 的 `abort()` 校验上移；
  `PassEnv::build_passes` 的 8 个位置参数改为 `PipelineOptions` struct；
  `.wasm`/`.wat` 与 `.ll`/`.bc` 的重复分支合并。
- **D 目录与命名**：按 §7 迁移；同步 `src/CMakeLists.txt`、
  `test/run_evm_solidity_patterns_suite.py:152`、`scripts/audit-checked-bounds.py:134`、
  `AGENTS.md:38-39`、`EVM-Arch.md:56`、`docs/src/docs/source-ir-merge-evaluation.md:20`。
- **E 大文件拆分**：`MLsubGenerator.cpp` -> 6 个 TU + `MLsubInternal.h`（承载跨 TU 的
  匿名空间 helper）；`MLsubGenerator.h` -> 3 个头；`CheckedBoundsMatchers.cpp` ->
  `CheckedBounds{Unsigned,Signed,Array,Index}Matchers.cpp`；`SolidityPatterns.cpp` 的
  2 个 pass 与 helper 分开；`PassManager.cpp` 的输出 pass 移到 `Passes/output/`。
  拆分只做移动与可见性调整，不改逻辑；跨 TU 的 helper 提升到内部头，
  `static`/匿名命名空间相应去掉。
- **F 头文件与构建收尾**：`Utils.h` 按 WorkDir/Files/Logging 拆开；`MemOpMatcher.h` 拆出
  `MemsetStoreFuser.h`；`PassManager.h` 只留声明；`PassEnv` 的 pass 名注册补全或表驱动；
  `src/CMakeLists.txt` 按 target 分组并让源文件清单与目录一致。

分批顺序的理由：A、B 不动控制流且立刻减少维护面；C 独立于类型恢复；D 只搬文件；
E 依赖 D 的最终路径；F 收尾。E 批最大，必要时再拆成 E1（mlsub 头）与 E2（mlsub 实现）。

## 9 验证协议

1. 构建：`cmake --build build --target all`（必要时先 `cmake -S . -B build -G Ninja`）。
2. `ctest --test-dir build -j4 --output-on-failure`：失败集合必须与 §1 基线逐项一致
   （9 个失败、失败 reason 相同），不允许新增失败。
3. 产物等价：每批改动前用旧二进制、改动后用新二进制，对
   `test/type-recovery/llvm-ir`、`test/type-recovery/evm`、`test/type-recovery/sysy`
   三个 suite 统一加 `--gen-work-dir` 跑一遍，逐字节 diff
   `ValueTypes.txt`、`ValueHTypes.txt`、`ImportantHTypes.txt`、`VarOrigins.txt`、
   `02-mlsub-input.ll` 以及最终 `.ll`/`.sol`；路径做归一化。
4. 源码路径耦合检查：`python3 scripts/audit-checked-bounds.py` 与
   `python3 test/run_evm_solidity_patterns_suite.py` 的 marker mapping 必须 matched。
5. 单元测试：`build/unittests/Retypd/MLsubGeneratorTest`、`TypeBuilderTest` 的通过与
   失败集合与基线一致（TypeBuilder 的 3 个已知失败不计入本次验收）。
6. 提交粒度：每批一个提交；submodule 不动，因此不需要子模块指针提交。

## 10 风险与回退

- E 批的 TU 拆分是唯一有真实风险的部分：匿名命名空间 helper 跨 TU 使用会导致
  ODR/链接错误或可见性变化。对策是先列出跨区域 helper 清单，提升到
  `MLsubInternal.h`，每拆一个 TU 就构建 + 等价验证，不一次性搬完。
- D 批搬文件后若有未提交的并行开发分支，rebase 会有冲突。对策是 D 批单独一个提交、
  尽快完成，并在日志里给出完整迁移表。
- 基线是红的（§1），不能以“全绿”作为验收；等价性以产物 diff 为准。
- 若某批验证发现产物差异，先回退该批提交再定位，不在工作区留半成品。

## 11 决策记录

1. 用户确认按 A→F 全部分批推进（2026-11-17）。
2. 用户确认 §7 目录方案：`solidity-patterns/` 拆成 `abi/storage/guard/entry/support`，
   `LowTy` 命名空间从 `retypd` 改为 `notdec`，Python provider 移出 `src/`。
3. 基线里 9 个失败测试不在本次范围，本计划不动它们。

## 12 实现日志

### A 死代码清理（`6e4b67d1`）

实现：

- 删除未进入构建或无人引用的源文件：`src/Passes/Global.cpp`（使用 LLVM 15 起已删除的
  `getPointerElementType()`）、`src/Passes/FunctionRenamer.cpp`、
  `src/TypeRecovery/mlsub/MLsubGraph.cpp`、`src/Utils/RangeUtils.cpp`、`src/Utils/Utils.cpp`。
- 删除孤儿头文件：`include/notdec/TypeRecovery/mlsub/{MLsubGraph,Schema,TypeBuilder}.h`、
  `include/notdec/Utils/{RangeUtils,AllSCCIterator,SingleNodeSCCIterator}.h`。
  `MLsubGenerator.h` 去掉 `MLsubGraph.h` include 与注释掉的 `ConstraintGraph`；
  `MLsubGenerator.cpp` 改为直接 include `binarysub/TypeBuilder.h`。
- `include/notdec/Utils/Utils.h` 只保留实际使用的 workdir/file/join/printModule 接口，
  删除 `extern logLevel`、`is_size_t`/`assert_size_t`、`node_with_erase`、`DSULink`、
  `emplace_atom`、`since`、`equal`、`getFuncSetName` 及对应 include。
- `PassManager.cpp` 删除 llvm-tutor 的 `HelloWorld`/`HelloModule`、死函数
  `find_special_gv`、`using MEM_NAME` 与 `notdec-wasm2llvm/utils.h` include；
  `PassManager.h` 删除 `find_special_gv` 声明和 `DecompileConfig::SP/Mem` 字段。
- `DecompilerContext.h` 删除未使用的 `IRBuilder`/`namedValues` 成员，并补上
  `<memory>`/`<string>`/`<vector>`。
- `StackAlloca.h` 删除整段注释掉的 `RangeSpliting`；`StackAlloca.cpp` 补 `<set>`。
- `unittests/Retypd/TypeBuilderTest.cpp` 的 include 改为 `binarysub/TypeBuilder.h`。
- `src/Passes/notdec_retypd_provider/` 移到 `tools/retypd-provider/`。

与计划的偏差：

- `include/notdec/Utils/CallGraphDotInfo.h` 在计划里标为死代码，实际
  `MLsubGenerator.cpp:9158/9168` 用到了 `notdec::utils::CallGraphDOTInfo`（计划里的
  grep 大小写写错导致漏检），因此保留；同时给 `MLsubGenerator.cpp` 补
  `<llvm/Support/GraphWriter.h>`，`<llvm/IR/AssemblyAnnotationWriter.h>` 原本由
  `MLsubGraph.h` 传递引入，现改为显式 include。
- `MLsubGraph.h`/`Schema.h`/`TypeBuilder.h` 在 `include/notdec/TypeRecovery/mlsub/`
  而不是 `src/`，删除时路径按实际位置。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：54 个测试中 9 个失败，与基线逐项相同
  （#1/#4 sysy、#5 structuring-smoke、#9 sailr-bench2-migration、#44 Retypd、
  #48 EVM patterns、#51/#52/#53 type recovery）。
- 产物等价：`/tmp/base-artifacts` 与 `build/test/artifacts` 用
  `verify-artifacts.py` 比较，643 个稳定产物逐字节相同。
- 新发现：`notdec.lifting.wasm` 的 `ImportantHTypes.txt` 每次运行会因匿名 record
  编号/顺序不同而不稳定（指针键容器决定发射顺序），同一二进制连续跑两遍也不相等；
  `ValueTypes.txt`/`ValueHTypes.txt`/`VarOrigins.txt`/`*.ll` 稳定。等价性比较因此对这些
  文件做 record id 规范化（迭代哈希指纹 + block 排序）后再比，脚本见
  `/tmp/verify-artifacts.py` 与 `/tmp/normalize_htypes.py`（后续可移到 `scripts/`）。


### B EVM 重复 helper 合并（`70737bce`）

实现：

- `detail::isCurrentCalldataPointer`：新增于 `SolidityPatternUtils.h`，实现在
  `SolidityPatterns.cpp`；删除 `AbiDecodeResultPass.cpp`、`AbiDecoderHelperRenamePass.cpp`
  的两份本地副本。
- `getCalldataArg` 的三份本地副本全部改调 `detail::getEvmCalldataArgument`；
  `EvmCalldataAccessPass` 里那个其实是“允许重写的 calldata 根”，改名为
  `getCalldataRootToRewrite` 并注释区别。
- 删除重复的 `getUInt64Constant`（`MemoryBufferAnalysis.cpp`、`EvmCalldataAccessPass.cpp`）、
  `getUInt64FromConstant`（`HTypeStoreEvidence.cpp`）、`getRewriteKindCode`
  （`CheckedBoundsPass.cpp`）、`isFreeMemoryPointerLoad` / `isZero`
  （`MemoryBufferAnalysis.cpp`），统一走 `detail::` 版本。
- `AbiDecoderHelperRenamePass.cpp` 的 `valueDependsOn` 改调 `detail::dependsOnValue`，
  `isConstantValue` 改调 `detail::isConstantIntValue`。
- `MemoryBufferAnalysis.cpp` 保留本文件更严格的地址判定，但把名字改成
  `isSamePointerValue` / `getDirectOffsetFromBase` 并写清与 `detail::` 版本的差异，
  避免同名不同义。
- `KIND_*` 元数据键统一为头文件里的 `inline constexpr llvm::StringLiteral`：
  `SolidityPatterns.h`（原 extern + `SolidityPatterns.cpp` 定义）、
  `StackAlloca.h`、`AllocAnnotator.h`。

与计划的偏差：

- `valueDependsOn` 与 `dependsOnValue` 的深度预算是 9 层 vs 8 层（前者用 `Depth > 8`，
  后者用 `Depth == 0`）。合并后统一为 8 层；EVM pattern suite 的 96/7 通过数与
  1112 个 rewrite marker、`cpp_marker_mapping: matched` 均与基线一致，产物逐字节相同，
  因此按等价处理。若以后出现 9 层表达式相关的漏匹配，再单独调整预算。
- `isCalldataAddress`/`isCalldataLoad` 在 `CheckedBoundsMatchers.cpp`（结构化判定“任意
  calldata 根”）与 `AbiDecoderHelperRenamePass.cpp`（追踪指定根）语义不同，本轮不合并，
  留给 E 批拆分时统一命名。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：9 个失败，与基线相同。
- 产物等价：643 个稳定产物逐字节相同。
- `python3 test/run_evm_solidity_patterns_suite.py ... --inline`：96 passed / 7 failed，
  `unmapped_rewrite_kinds: 0`，`cpp_marker_mapping: matched`；
  `python3 scripts/audit-checked-bounds.py --fail-on-mismatch <case>`：matched。

### C CLI 拆分（`36d2890f`）

实现：

- `src/NotDec.cpp` 删除，入口改为 `src/main.cpp`（约 120 行，只做 parse → validate →
  context → pipeline → output 的串联）。
- 新增 `include/notdec/cli/{Options,OptionsValidation,InputLoader,OutputWriter}.h` 与
  `src/cli/` 下同名实现：
  - `Options.cpp`：全部 `cl::opt`/`cl::list`/`cl::alias` 定义
    （含 `notdec-wasm2llvm/commandlines.def`、`notdec-llvm2c/Commandlines.def` 的 include，
    这两个 def 必须在同一个 TU 里，否则会重复注册全局选项），以及
    `configureWorkDirLLVMReports` 和 `llvm2cOptions()` 桥接。
  - `OptionsValidation.cpp`：把 `main` 里的交叉校验、`DecompileConfig::build_passes` 里的
    `--dump-htypes`/`--merge-eval-dir`/`.sol` 的 tr-level 校验集中成
    `validateOptions()`，返回错误字符串（不带 `Error: ` 前缀），不再 `std::abort()`。
  - `InputLoader.cpp`：`.ll/.bc/.wasm/.wat` 分流；`.wasm` 与 `.wat` 共用一份
    `DriverOptions::WasmOpts`，删掉原来两份相同的 Options 构造。
  - `OutputWriter.cpp`：`.ll/.bc` 写出，删掉原来两份相同的 `raw_fd_ostream` 打开与报错；
    `.c/.sol` 仍是后端 pass 直接写文件，这里直接成功返回。
- `PassEnv::build_passes` 的 8 个位置参数改为 `PipelineOptions`（`PassManager.h`），
  `PassEnv`/`DecompileConfig` 的 `build_passes` 改为返回 `bool` + 错误字符串；
  `TargetArch::Other` 的 HType dump/merge eval 也从 abort 改为正常报错。
- `notdec::cli::DriverOptions` 统一承载 `InputPath`/`OutputPath`/`HTypeDumpPath`/
  `notdec::Options`/workdir 覆盖项/wasm 选项，`main` 不再直接碰 cl::opt 全局。

与计划的偏差：

- CLI 校验现在全部发生在加载输入之前。旧代码里 `--frozen-tr-input-ir` 的 suffix 校验
  （`NotDec.cpp:393-411`）在创建 workdir/注册 primitive lattice 之后才跑；现在提前。
  对外只是错误出现时机变早、且从 abort 变成 `return 1`，产物不受影响。
- `#ifdef NOTDEC_ENABLE_WASM` 下的 `free_buffer()` 和 `getWasmOptions` 在选项定义 TU 内，
  关掉 wasm 时入口不再引用它们（旧代码无条件调用，实际只有在 wasm 打开时才能编译）。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：9 个失败，与基线相同；643 个稳定产物逐字节相同。
- 手工 smoke：
  - `notdec --help` 仍列出 `--gen-work-dir`/`--fast-work-dir`/`--tr-level` 等选项；
  - `--fast-work-dir` 无 `--gen-work-dir` → `Error: --fast-work-dir requires --gen-work-dir.`，
    exit 1；
  - `--dump-htypes --tr-level=1` → `Error: --dump-htypes requires type recovery (tr-level >= 2).`，
    exit 1；
  - `--frozen-tr-input-ir -o out.ll`、`--emit-tr-input-ir=...`、`-o out.c`、EVM 输入
    `-o out.sol` 都按原样产出（`.sol` 输出 `contract Decompiled { ... }`）。

### D 目录与命名迁移（`41435d0d`）

实现：

- `src/Passes/evm/solidity-patterns/` 按恢复的 IR 事实拆成：
  - `abi/`：`Abi{DecodeResult,DecoderHelperRename,ParamRecovery,Return}Pass`,
    `EvmCalldataAccessPass`, `EvmCalldataViewCleanupPass`（新文件）,
    `EvmHelperInliningPass`, `EvmYulFunctionSummaryPass`（新文件）。
  - `guard/`：`CheckedBounds{Matchers,Pass}`, `PayabilityGuard{Matchers,Pass}`,
    `SolidityRevertPass`。
  - `entry/`：`SelectorEntry{Matchers,OutliningPass}`, `EventLogPass`。
  - `storage/`：`EvmStorageHighLevelRewritePass`, `StorageAccessMatchers`。
  - `support/`：`PatternHelpers.cpp`（原 `SolidityPatterns.cpp` 去掉两个 pass 后的
    共享 matcher/元数据工具）、`MemoryBufferAnalysis.cpp`, `HTypeBufferView.cpp`,
    `HTypeStoreEvidence.cpp`, `PublicEntryConstants.cpp`。
- 头文件：`SolidityPatterns.h` → `include/notdec/Passes/evm/Passes.h`；
  `SolidityPatternUtils.h` → `include/notdec/Passes/evm/support/PatternHelpers.h`；
  `MemoryBufferAnalysis.h` 移到 `support/`。
- `SolidityPatterns.cpp` 里的两个 pass 实现按原样提取到
  `abi/EvmYulFunctionSummaryPass.cpp`（含 `YulAffineOffset`/`classifyYulFunction` 等
  匿名命名空间 helper，并补上 `YulFunctionShape` 的设计说明）与
  `abi/EvmCalldataViewCleanupPass.cpp`；`PatternHelpers.cpp` 只留 `detail::` 工具。
- 非 EVM 重命名：`Passes/StackAlloca.{h,cpp}` → `LinearAllocationRecovery.{h,cpp}`，
  `Passes/ReorderBasicblock.{h,cpp}` → `ReorderBlocks.{h,cpp}`，
  `Utils/RuntimeSupport.cpp` → `Utils/WorkDir.cpp`，
  `TypeRecovery/LowTy.{h,cpp}` → `LowTypeUtils.{h,cpp}`。
- `MemsetStoreFuser` 从 `MemOpMatcher.h` 移到自己的头文件；`Schema.cpp`（0 字节空文件）
  删除。
- `src/CMakeLists.txt` 按新路径与分组重排 `notdec-core` 的 EVM 源文件列表。
- 源码路径耦合同步：`test/run_evm_solidity_patterns_suite.py`、
  `scripts/audit-checked-bounds.py` 改为读 `src/Passes/evm/guard/CheckedBoundsPass.cpp`；
  `AGENTS.md` 的项目导航与 `EVM-Arch.md` 的 helper 路径同步更新。

与计划的偏差：

- `LowTypeUtils` 的命名空间保留 `notdec::retypd`，没有改成 `notdec`：
  `notdec::getSize(llvm::Type*, unsigned)` 已经存在于
  `external/NotDec-llvm2c/lib/notdec-llvm2c/Interface/ExtValuePtr.cpp:252`，且语义略
  不同（先判 aggregate/vector，再取 scalar size），改名会直接撞符号；而
  `PtrOrNum`/`PNTy` 这套 LowTy 词汇本来就在 binarysub 的 `notdec::retypd` 下。
- 原计划把 `SolidityPatterns.cpp` 的 pass 提取放到 E 批，实际在 D 批一起做：
  否则要先把文件改名成 `PatternHelpers.cpp` 再在 E 批拆出 pass，名字会短暂失真。
- `MemoryBufferAnalysis.cpp` 的 `MemoryBufferRewritePass` 属于 pre-TR 归一化，
  放在 `support/` 而不是 `storage/`。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：9 个失败，与基线相同；643 个稳定产物逐字节相同。
- `python3 test/run_evm_solidity_patterns_suite.py ... --inline`：96 passed / 7 failed，
  `cpp_marker_mapping: matched`；`scripts/audit-checked-bounds.py --fail-on-mismatch`
  亦 matched（说明按源码路径解析 marker 的两个脚本已跟上迁移）。

### E1 mlsub 头文件拆分（`7d492824`）

实现：

- `include/notdec/TypeRecovery/mlsub/MLsubGenerator.h`（1964 行）删除，拆成：
  - `Types.h`：`ExtValueLabelCache` 之外的数据——`GenTypesTiming`、
    `BottomUp*Timing`/`BottomUpStage`/`BottomUpSubstage`、`SimplifyDiagnosticStop`、
    `BoundOriginTable`，以及 `using binarysub::SimpleType`。
  - `EVMStoreEvidence.h`：`RecordedStore`、`EVMStoreEvidence`、`EVMStoreRecords`；
    EVM 语义 pass 与 `HTypeStoreEvidence` 只 include 这个头。
  - `ConstraintsGenerator.h`：`ExtValueLabelCache`、canary/diag 辅助函数声明、
    `ConstraintsGenerator` 全部声明；包含 `Types.h`/`EVMStoreEvidence.h`。
  - `MLsubRecovery.h`：`SCCData`、`AllGraphs`、`MLsubRecovery`、`MLsubRecoveryMain`、
    `MLsubRecoveryOpt`；前置声明 `ConstraintsGenerator`、`MergePolicyEval`、
    `ast::HTypeContext`，不再包含约束生成器头。
- include 调整：EVM pass 与 `PassManager` 改 include `MLsubRecovery.h`；
  `HTypeStoreEvidence.cpp` 改 include `EVMStoreEvidence.h` 并补 `binarysub/HType.h`
  （`RecordDecl` 之前是经 MLsubGenerator.h 传递进来的）；`HTypeBufferView.cpp` 去掉
  该 include（本来没用）；单元测试同时 include 两个新头。
- `PostConstraintCheckpoint.cpp` → `MLsubCheckpoint.cpp`（实现 `MLsubRecovery` 的
  checkpoint 方法），`src/CMakeLists.txt` 同步。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：9 个失败，与基线相同；643 个稳定产物逐字节相同。

### E2 mlsub 实现按阶段拆分（`3a4ac344`）

实现：

- 删除 `src/TypeRecovery/mlsub/MLsubGenerator.cpp`（14,954 行），按阶段拆成：
  - `MLsubSupport.cpp`（3,989 行）：诊断门控 `diagEnabled`、计时结构、override /
    extra-constraint 文档加载与校验、workdir 报告写出、malloc wrapper 识别辅助、
    `PNDiffAnnotationWriter`。
  - `ConstraintsGenerator.cpp`（5,021 行）：`createFunctionNodes`/`run`、merge scope
    与 frame veto、struct-ptr/call-interface/round-one 合并策略、deferred ptr-add、
    PNDiff 回调桥接。
  - `MLsubRecovery.cpp`（3,639 行）：`runImpl`、summary/signature/extra-constraint 应用、
    allocator 与 polymorphic buffer 检测、`bottomUpPhase`、`prepareSCC`、
    `genASTTypes`/`solveAndLowerTypes`、类型 lower 与 PNDiff 统一。
  - `MLsubVisitor.cpp`（2,459 行）：`MLsubVisitor` 的 visit* 实现、EVM runtime
    semantic 约束、intrinsic 处理、`PcodeOpType` 约束。
- 跨 TU 共享项集中到 `include/notdec/TypeRecovery/mlsub/MLsubInternal.h`：计时记录、
  `PolyPolicyConfig`/`ProcessCpuSnapshot`/`BottomUpPhaseStart`/`Resolved*Target` 类型、
  workdir 文件名常量、`ActiveBottomUp*` thread_local（改成 extern 声明）、override
  加载与报告写出函数、imported-arg 查询、access capability、`sharedPositionType`、
  `findStructuralFunctionType`、aggregate-return seed 等；两个原先的匿名命名空间
  （support 大块与 shared-position 小块）去掉包装以获得外部链接。
- 删掉 `include/notdec/Utils/DSUMap.h`：类已在 `binarysub/DSUMap.h`，旧副本此前因为
  没有任何 include 而一直没暴露重定义。
- `MLsubCheckpoint.cpp` 保持在 E1 的改名与 include 调整。

与计划的偏差：

- 计划里的 `ConstraintsGeneratorMerge.cpp`/`ConstraintsGeneratorCall.cpp` 没有单独拆出：
  merge policy 与 call policy 之间的 helper 交织较多（`format*ForTrace`、
  `CallSlotMerge*` 结构、`applyTransactionalCallSlotMergePolicy`），先按
  “support / generator / recovery / visitor” 四个阶段拆，merge policy 仍留在
  generator TU（5k 行，但职责单一）。后续如需要可再按 call/struct 拆。
- `MLsubInternal.h` 放在 `include/` 下（4 个 TU 用 `-I include/notdec` 引用），
  在 F 批从安装规则里排除。

验证：构建通过；`ctest` 9 个失败与基线相同；643 个稳定产物逐字节相同。

### E3 PassManager 与 CheckedBounds 拆分（`58ab7009`）

实现：

- `PassManager.cpp`（560 行 → 484 行）只保留 pipeline 组装与 `PassEnv`：
  - `UndoInstCombine` 移到 `include/notdec/Passes/UndoInstCombine.h` +
    `src/Passes/UndoInstCombine.cpp`。
  - `MLsubNotdecLLVM2C`/`MLsubNotdecSolidity`/`HTypeDumpPass` 移到
    `include/notdec/Passes/output/DecodeOutput.h` + `src/Passes/output/DecodeOutput.cpp`；
    C/Solidity 两个 pass 共用 `openDecodeOutput()`，删掉两份重复的
    `raw_fd_ostream` 打开与报错。
- `CheckedBoundsMatchers.cpp`（4,629 行）拆成：
  `CheckedBoundsArithmeticMatchers.cpp`（1,186）、`CheckedBoundsSignedMatchers.cpp`（732）、
  `CheckedBoundsArrayMatchers.cpp`（526）、`CheckedBoundsAllocationMatchers.cpp`（2,046）、
  `CheckedBoundsMatchers.cpp`（228，只留 `matchCheckedBoundsGuard` 分派）；
  跨 TU 的 matcher helper（含两个重载）声明在
  `src/Passes/evm/guard/CheckedBoundsMatchersInternal.h`，`NormalizedCondition` 也移入该头。
- `src/CMakeLists.txt` 增加新源文件。

与计划的偏差：

- 输出 pass 合并成一个 `DecodeOutput.cpp` 而不是三个文件：三者共享“打开输出文件”
  语义，拆开反而保留重复代码；类名与调用点不变。
- 计划里 CheckedBounds 拆 4 个 TU；实际按“算术/有符号/数组/分配 + 分派”拆成 5 个，
  分派文件保留原文件名，`CheckedBoundsPass.cpp` 不变。

验证：构建通过；`ctest` 9 个失败与基线相同；643 个稳定产物逐字节相同。

### F 头文件与构建收尾（`f753bd6f`）

实现：

- `include/notdec/Utils/Utils.h` 拆成 `Utils/Logging.h`（`log_level`）、
  `Utils/WorkDir.h`（workdir 全局状态与 `appendWorkDirLog`）、
  `Utils/Files.h`（`getSuffix`/`readFileToString`/`printModule`/`join`）；
  `src/Utils/WorkDir.cpp` 只留 workdir 状态，文件辅助移到 `src/Utils/Files.cpp`；
  18 个 include 点按实际使用的符号改成新头（`ConstraintsGenerator.cpp` 直接去掉无用 include）。
- `include/notdec/Passes/PassManager.h` 只留声明（110 行）：
  `PassEnv` 构造、`prepareTypeRecoveryContext`、`DecompileConfig::build_passes`
  移到 `PassManager.cpp`；`addClassToPassName` 表从 8 条补到 pipeline 里实际运行的
  27 条（线性分配、memset/memcpy、mlsub 三件套、全部 EVM pass、llvm2c 三件套）。
- `CMakeLists.txt` 的 `install(DIRECTORY include/ ...)` 排除 `MLsubInternal.h`。
- 新增 `scripts/compare-workdir-artifacts.py`：把本轮手工用的“产物等价”检查固化成
  可从仓库直接跑的工具（`--snapshot` 存基线，再比 base/new；忽略日志/调用图指针地址，
  `ImportantHTypes.txt` 先做 record id 规范化），后续重构可复用。

验证：

- `cmake --build build --target all -j16` 通过。
- `ctest --test-dir build -j4`：9 个失败（#1/#4 sysy 缺 clang-14、#5/#9 结构化后端、
  #44 binarysub TypeBuilder、#48 EVM patterns 7 例、#51-#53 类型恢复快照漂移），
  与基线逐项相同。
- `python3 scripts/compare-workdir-artifacts.py /tmp/base-artifacts build/test/artifacts`：
  643 个稳定产物相同。
- `python3 test/run_evm_solidity_patterns_suite.py ... --inline`：96 passed / 7 failed，
  `cpp_marker_mapping: matched`；`scripts/audit-checked-bounds.py --fail-on-mismatch`
  同样 matched。
- smoke：`--help`、`--frozen-tr-input-ir -o out.ll`、`.c` 与 `.sol` 输出均正常。

## 13 总结

- 主项目 `src/` 从约 30.7k 行降到约 27k 行（删掉约 1.8k 行死代码，少量新增头与
  内部声明），文件数 60 → 78，但单文件最大从 14,954 行降到 5,021 行。
- 六批提交：`6e4b67d1`（A）、`70737bce`（B）、`36d2890f`（C）、`41435d0d`（D）、
  `7d492824`+`3a4ac344`+`58ab7009`（E）、`f753bd6f`（F），每批都有日志与产物等价验证。
- 未在本轮处理、建议后续：`EvmStorageHighLevelRewritePass.cpp`（1,225 行）可按
  matcher/rewrite 再拆；`MLsubCheckpoint.cpp`（1,675 行）可按 JSON/bitcode 两段拆；
  merge policy 与 call policy 可再从 `ConstraintsGenerator.cpp` 分出；
  单元测试目标名 `MLsubGeneratorTest` 已不符合新文件名，改名会改变 ctest 名称，
  留待单独一次提交；基线里 9 个失败测试（含 6 处 HType 快照漂移）需要单独排查。
