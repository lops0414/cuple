# 指南目录

从安装到性能调优的 16 章。每章的 `cpp2 run` 代码块都由文档门禁**实际执行并逐字节比对输出**。

| 章 | 主题 |
|---|---|
| [01 安装、构建与第一个程序](01-install-and-run.md) | 构建预设、`cupel` 运行器、`cupelc` 编译器 |
| [02 cpp2 语法基础](02-basic-syntax.md) | 声明形态、表达式、控制流 |
| [03 类型与字面量](03-types-and-values.md) | 定宽标量、字符串、显式转换（`as` / `unchecked_*`）|
| [04 函数与参数](04-functions-and-parameters.md) | 参数修饰符、契约、重载、deduced 参数 |
| [05 类与对象](05-classes-and-objects.md) | `@value` / `@interface`、`operator=`、继承 |
| [06 控制流](06-control-flow.md) | `if` 表达式、`elif`、区间 `for`、标签 |
| [07 错误与安全](07-errors-and-safety.md) | `expected`、`throw`/`catch`、边界与不安全隔离 |
| [08 容器与标准库](08-collections-and-stdlib.md) | `vector`/`map`/`set`/`string`、格式化 |
| [09 并发](09-concurrency.md) | `fiber`、`thread`、同步原语、通道 |
| [10 宿主互操作](10-host-interop.md) | 注册宿主函数/类型/枚举常量、回调、root |
| [11 所有权与销毁](11-ownership-and-raii.md) | RAII、`unique_ptr`、`new`/`delete` |
| [12 异常](12-exceptions.md) | 异常模型与展开 |
| [13 REPL 与 CLI](13-repl-and-cli.md) | 选项、退出码、输出流约定 |
| [14 嵌入宿主程序](14-embedding.md) | `Vm`、宿主注册表、线程模型 |
| [15 字节码与 wasm](15-bytecode-and-wasm.md) | 模块骨架、指令序列、反汇编 |
| [16 性能与基准](16-performance-tuning.md) | `bench` 预设、三个数、编译期/互操作开销 |

另见：[语法参考](../reference/grammar.md)、[实现说明](../internals/architecture.md)、[与 C++ 的差异](../deviations.md)。
