# 术语表

### Core objects

- **IR**：反编译流程中固化的 LLVM 中间表示，是类型推理的输入之一。
- **SCC**：函数调用图中的强连通分量，一个 SCC 是一个 analysis unit。
- **Analysis unit**：一次类型推理中共享同一变量层号和类型图的函数集合，目前对应一个 SCC。
- **Value**：IR 中的指令、参数、返回值、常量、栈对象或堆对象。
- **ExtValuePtr**：指向一个 value 的稳定句柄。
- **SimpleType**：类型图中一个节点的句柄。
- **TypeNode**：类型图中的节点，可能是变量、primitive、函数、record 或 memory object。
- **Value variable**：由至少一个 ExtValuePtr 创建的 SimpleType 变量。
- **Synthetic variable**：没有 ExtValuePtr、由分析过程创建的 SimpleType 变量，例如 summary instantiation 复制出的变量。
- **Type graph**：由 TypeNode 及其上下界关系构成的图。
- **Type result**：一次运行后 ValueTypes 和 VarOrigins 所描述的类型变量及上下界关系。
- **Runtime ID**：一次运行中 TypeNode 被创建时分配的整数编号。
- **UType**：类型图中一个类型变量最终得到的类型表达。
- **HType**：由 UType 简化得到的 C 风格类型。
- **Constraint**：两个类型之间的子类型或等价关系，加入 Type graph 后影响上下界。
- **Upper bound**：一个类型变量必须满足的类型约束的上端集合。
- **Lower bound**：一个类型变量必须满足的类型约束的下端集合。

### Naming

- **ValueSelector**：用 kind、stable 字符串和 LLVM 类型三元组命名一个 ExtValuePtr 的结构。
- **Callsite**：IR 中一次函数调用的位置，用调用所在函数和调用指令的 ValueSelector 标识。
- **Callsite stack**：从最外层到最内层的 Callsite 序列，用来区分同一原值在不同实例化路径下的副本。
- **Instantiated value reference**：由 ValueSelector 和 Callsite stack 组成的引用，用来命名 summary instantiation 产生的副本。
- **Summary**：一个函数参数和返回值的类型约束摘要。
- **Summary instantiation**：在多态函数调用点复制被调函数 Summary，生成该调用点专用类型变量的过程。

### Merge

- **Merge**：把两个类型变量视为同一个等价类，并选出一个 Representative。
- **Merge event**：一次合并请求及其两侧变量的记录。
- **Heuristic merge**：由 Auto mode 中的策略钩子主动发起的 Merge。
- **Reverse-edge rule**：根据已有上下界中指向另一变量的边，发起 Merge 的规则。
- **Reverse-edge merge**：由 Reverse-edge rule 发起的 Merge。
- **Merge group**：Merge list 中的一个等价类，包含至少两个成员。
- **Merge list**：由若干 Merge group 组成的 JSON 文件，是 List mode 的输入。
- **Equivalence class**：由 Merge 关系连通的类型变量集合。
- **Representative**：一个等价类中被选为合并目标的类型变量。
- **Canonical merge point**：唯一支持的合并时机：Value variable 在 Visitor pass 之前合并，Synthetic variable 在 Summary instantiation 完成后、调用约束使用之前合并。

### Phases and modes

- **Visitor pass**：遍历 IR 指令、为 value 创建类型变量并加入 Constraint 的阶段。
- **Bottom-up phase**：按 SCC 依赖顺序处理调用者和被调者、执行 Summary instantiation 并施加合并策略的阶段。
- **Solve**：对 Type graph 执行 PNDiff 和上下界传播，得到最终类型的过程。
- **PNDiff**：区分指针形态和数值形态的类型约束机制。
- **Auto mode**：运行 Heuristic merge、边跑边记录 Merge event，结束时导出 Merge list 的模式。
- **List mode**：关闭 Heuristic merge、只读 Merge list 并保留 Reverse-edge rule 的模式。
- **Early merge**：Canonical merge point 中在 Visitor pass 之前处理 Value variable 的部分。
- **Commutative**：两个操作按不同顺序执行得到相同 Type result 的性质。

### Output

- **Workdir**：一次运行写出中间产物和类型报告的目录。
- **ValueTypes**：Workdir 中的 `ValueTypes.txt`，记录每个最终 value 对应的 UType。
- **VarOrigins**：Workdir 中的 `VarOrigins.txt`，记录每个 UType 等价类包含的 ExtValuePtr。
- **ImportantHTypes**：Workdir 中的 `ImportantHTypes.txt`，记录函数签名和重要 record 的 HType。
