# 全局数组常量声明与 else-if 打印

## 用户原始 prompt

> 当前结果里面，有个连续的嵌套：
> ```
> if (strcmp((void *)incdec_ptr9, (void *)&_str_18) == 0) {
>     return 0;
> } else {
>     if (strcmp((void *)incdec_ptr9, (void *)&_str_19) == 0) {
>         return 0;
>     } else {
>         ...
> ```
> 这里是怎么回事？难道是llvm2c有bug吗？还是说真的就有这么多strcmp?结合fortune源码分析一下，
> 原来是什么样，为什么反编译成这样了

## 现象与源码

- 生成代码位于 `is_fortfile`；源码（fortune-mod 1.99.1）是一张 13 项的
  `suflist[] = {"dat","pos","c","h","p","i","f","pas","ftn","ins.c","ins,pas",
  "ins.ftn","sml",NULL}`，循环里 `strcmp(sp, suflist[i]) == 0` 就 `return FALSE`。
- clang -O2 把循环完全展开，`input.ll` 里确实是 13 条 `call i32 @strcmp`，
  所以"这么多 strcmp"是真实的 IR 形态，不是反编译器复制出来的。

## 但发现一个真实 bug：数组全局被声明成了指针/整数

`@.str.18 = [4 x i8] c"dat"` 应声明为 `const char _str_18[4] = "dat"`；实际输出是

```c
char *const _str_18 = "dat\000";   // 对象变成了指针
...
strcmp(sp, (void *)&_str_18)       // 取的是指针变量的地址
```

`&_str_18` 在 IR 语义里是"数组的地址"，在 C 里因为对象被改成了 `char *const`，
变成"指向指针变量的指针"，`strcmp` 拿到的是指针自己的地址，语义错误。
`--tr-level=1`（不做类型恢复）时输出正确，说明是恢复类型覆盖存储类型导致的。

根因：`lib/notdec-llvm2c/SAContext.cpp` 的 `createDecls`：

1. `StorageTy = TB.visitType(*GV.getValueType())` 得到 `char[4]`；
2. `PTy` 取 `StorageTy`；
3. 恢复类型存在时用 `RecoveredTy` 覆盖 `PTy`——`@.str` 的恢复类型是 `char*`
   （或 `top:64`，打印成 `long`），对象形状因此被改掉。

## 修复

1. **全局数组保持 IR 存储形状**：`StorageTy` 是数组而恢复类型不是数组时，跳过
   恢复类型覆盖，保留 `char[N]`。数组对象描述的是内存本身，恢复类型描述的是
   "从它读出来的值"。
2. **else-if 打印**：`StructuringDriver::renderIf` 里，当 else 体是只含一个
   `IfStmt` 的 `CompoundStmt` 时直接挂内层 `IfStmt`，clang 打印为
   `else if (...)`。语义不变，长 if/else 链可读性明显改善。

## 验证

- 最小复现（`strcmp(s, "hello")` / `printf("value=%d\n", 42)`）：
  修复前 `char *const _str = "hello"` + `(void *)&_str`；
  修复后 `const char _str[6] = "hello"` + `const char _str_1[10] = "value=%d\n"`。
- fortune：`is_fortfile` 的 13 条 strcmp 现在都作用于
  `const char _str_18[4] = "dat"` 这类数组对象；全文件
  `= (const long)"..."` 声明数量从 15 降到 0；`clang -fsyntax-only` 通过。
- `ctest -j 4` 51/53（两个既有失败不变）；`make round00` 三项评分与修复前一致
  （33/1159、frag 8/2、bad_unions 0）。
