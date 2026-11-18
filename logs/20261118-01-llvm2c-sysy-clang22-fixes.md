# 20261118-01 llvm2c：修 ExtValuePtr 常量站点断言并跑通 clang 22 SysY 语料

## 用户原始 prompt

> 现在去llvm2c 仓库，尝试修一下llvm2c 的 ExtValuePtr.cpp:300 断言吧，那边的开发暂停了

## 0 背景

`logs/20261117-02-baseline-green-and-remaining-cleanup-plan.md` §5.3.1 记录了：把
`external/NotDec-llvm2c/test/sysy` 的编译器从写死的 `clang-14` 换成自带 clang 22 后，
`04_arr_defn3.ll` 触发

```
ExtValuePtr.cpp:300: canonicalizeExtValue(...)
Assertion `... User->getOperand(OpInd) == *V && "llvmValue2ExtVal: constant not used by user"'
```

调用栈：`ExprBuilder::visitConstant`（StructuralAnalysis.cpp:2952）→
`ExprBuilder::getType`（StructuralAnalysis.h:311）→ `getExtValuePtr` →
`canonicalizeExtValue`。当时按“不改子模块产品行为”只记录未修；本轮用户确认 llvm2c
开发已暂停，授权直接修。

## 1 根因

`llvm::Constant` 继承 `User`，但 `ConstantDataSequential`（字符串 / 数组 / 向量常量）
用裸数据存元素、没有 operand 列表，`getNumOperands() == 0`。
`ExprBuilder::visitConstant` 在 `ConstantDataSequential` 分支里用
`getElementAsConstant(i)` 逐个访问元素，并把 `(聚合常量, 元素下标)` 作为 use site 传给
`visitValue(..., User=CS, OpInd=i)`：

```cpp
vec[i] = visitValue(CS->getElementAsConstant(i), CS, i, clang::QualType());
```

`canonicalizeExtValue` 对所有常量都检查 `User->getOperand(OpInd) == *V`，对
`ConstantDataSequential` 必然不成立，于是断言 abort。`(聚合, 下标)` 本身是元素的稳定
身份（`toStableString` 也按 `const(...)@<user>:<opind>` 打印），只是无法满足
“operand 身份”检查。

## 2 改动

### 2.1 `Interface/ExtValuePtr.cpp`（子模块 `0290156`）

`canonicalizeExtValue`（302-315 行）在 `User != nullptr` 断言之后、operand 检查之前
增加 `ConstantDataSequential` 分支：确认 `OpInd` 在 `getNumElements()` 范围内后直接构造
`UConstant{Val, User, OpInd}`；其余 User 仍走原来的 operand 身份检查。

### 2.2 `StructuralAnalysis.cpp`（子模块 `39043ab`）

修完断言后，语料继续暴露 clang 22 的其它 IR 形态，逐项处理：

1. **`llvm.stacksave` / `llvm.stackrestore`**（2251、2260 行）：原先落在
   `assert(false && "unhandled intrinsic.")`。声明同名的
   `__builtin_stack_save()`/`__builtin_stack_restore(void*)`，输出 C 保持这对 builtin。
2. **typed VLA 的 `alloca`**（StructuralAnalysis.cpp:325-352）：`visitAllocaInst` 对
   `isArrayAllocation()` 断言分配类型必须是 i8（旧 wasm2llvm 的
   `alloca i8, N` 形态）；clang 会发 `alloca i32, i64 25`。改为按
   `DataLayout::getTypeAllocSize` 把元素个数乘成字节数（元素大小 1 时不额外乘）。
3. **record 常量聚合初始化**（2953-2990 行）：`visitConstant` 的
   `ConstantAggregate` 分支断言 `Ty->isArrayType()`；packed `<{...}>` 全局初始化器
   传入的是 record 类型。改为：数组按元素类型、record 按
   `RecordType::getDecl()->fields()` 逐字段给类型、其它类型退回无类型元素。
   （`<{ [28 x i32], [72 x i32] }>` 这类 packed struct 初始化器不再 abort。）
4. **type-punned GEP**（`handleGEP`，459-483 行）：GEP 自带 source element type；当
   全局变量的恢复 AST 类型与 GEP 的 source type 种类不同（record vs array）时，先
   bitcast 成 `source type*` 再走下标，避免把数组的动态下标当成结构体字段常量下标
   （原断言 `Gep index is not constant int!`）。
5. **`llvm.fmuladd`**（2304 行）：clang 默认把 `a*b+c` 折成 `fmuladd`；按返回类型映射到
   `fmaf`/`fma`（LangRef 允许 fmuladd 选择 fused 语义，所以用 fma 是合法实现）。

## 3 验证

复现命令（子模块内）：

```bash
cd external/NotDec-llvm2c/test/sysy
make clean test \
  CLANG=/sn640/NotDec/llvm-22.1.0.obj/bin/clang \
  LLVM2C=/sn640/NotDec/build/external/NotDec-llvm2c/bin/notdec-llvm2c
```

结果：**99 个 `.dec.c` 全部生成，make 退出码 0**（修复前在 `04`、`63`、`80`、`95`、
`98` 处 abort）。逐 case 单跑 `notdec-llvm2c <case>.ll` 也全部 rc=0。

顶层验证（子模块指针 `789ba18a`）：

- `ctest --test-dir build -j4`：**51/53**，只剩 `structuring-smoke`、
  `sailr-bench2-migration` 两个既有的 llvm2c 结构器期望漂移（`logs/20260923-03`、
  `20260923-05`、`20260927-01` 均有记录）；`sysy-tests` 由失败转为通过。
- `scripts/compare-workdir-artifacts.py /tmp/base-p3 build/test/artifacts`：
  670 个稳定产物逐字节相同，主 notdec 的类型恢复行为未受影响。

## 4 风险与未做

- SysY 套件只检查“反编译进程成功”，不编译生成 C；`95_float`/`98_matrix_mul` 的输出
  仍是 llvm2c 既有的 `struct (unnamed)` 打印问题，**不在本轮范围**（实测
  `clang -fsyntax-only` 会报匿名结构体错误，修复前同样如此）。
- `fmuladd` 只处理标量 float/double；向量形态仍走 `unhandled intrinsic` 断言。
- `structuring-smoke` / `sailr-bench2-migration` 是另一类结构器期望问题，仍待单独处理。
- `external/NotDec-bin2llvm` 仍是既有的本地开发态（`78b8384`），本轮未触碰。
