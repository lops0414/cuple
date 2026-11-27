# cupel 示例语料库

本目录是 cupel 的**可执行规格**：每个 `.cc2` 文件既是对应语言特性的最小完整示例，
也是 CI 的验收用例（`cupel examples/NN_xxx.cc2` 必须成功，输出必须与文件头注释一致）。

## 为什么示例是"规范"而不只是"演示"

设计文档里写"支持 RAII"是主张；示例里 `02_raii.cc2` 的输出顺序才是可验证的事实。
因此本目录受三条门禁保护（对应设计文档 §25）：

1. **可执行**：每个示例都必须能被 `cupel` 直接跑通，零外部依赖（除 `10_interop` 需要宿主）。
2. **输出即断言**：文件头注释里的"期望输出"由 `tools/docexec` 抽取比对，不一致即 CI fail。
   **并发生序不确定的示例（`08`、`09`）例外**：它们头部写 `// 输出：不确定顺序，以断言为准`，
   由内建 `check(cond, msg)` 断言不变量，CI 只校验"断言全过 + 退出码 0"。
3. **特性回链**：示例头部的 `FEAT-xxx-nnn` 必须存在于 `Tests/Unit/feature_map.tsv`，
   且状态为 `done`；反之，状态为 `done` 的特性若没有任何示例覆盖，也 fail。

## 清单

| 文件 | 主题 | 覆盖特性 | 需要宿主 |
|---|---|---|---|
| `01_hello.cc2` | 最小程序、字符串插值、退出码 | FEAT-MAIN-001, FEAT-STR-INTERP-001 | 否 |
| `02_raii.cc2` | **零开销 RAII**：析构时机 / 逆序 / 展开 / 「没有 defer」/ move | FEAT-RAII-001..005 | 否 |
| `03_exceptions.cc2` | cppfront 异常模型：`throw(x)`/`catch`/`rethrow()`/`expected` | FEAT-EXC-001..005, FEAT-ERR-002 | 否 |
| `04_value_types.cc2` | `@value`、手写 `operator=`、拷贝/移动计数、无堆返回 | FEAT-VAL-001..005 | 否 |
| `05_interfaces.cc2` | `@interface` 虚析构 + `unique_ptr`（不用图类型的多态） | FEAT-IFACE-001..003 | 否 |
| `06_containers.cc2` | vector/map/string、ranges 循环、`pre/post` 契约 | FEAT-STD-001..002, FEAT-CONTRACT-001 | 否 |
| `07_managed_graph.cc2` | **唯一的图类型示例**：自引用 `Node`、环回收、回收点析构（无需标注） | FEAT-GC-001..004 | 否 |
| `08_threads.cc2` | 真线程、原子、锁守卫、条件变量、`shared`/线程局部 | FEAT-THR-001..006 | 否 |
| `09_channels.cc2` | `fiber` + `chan` + `select` 管道 | FEAT-FIBER-001, FEAT-CHAN-001..003 | 否 |
| `10_interop.cc2` | 宿主注册的类型/函数/常量/回调 | FEAT-INT-001..003 / FEAT-INT-010 | **是**（`host/host_demo.cpp`）|
| `11_operators.cc2` | 类运算符重载：算术/下标/memberwise 比较（§2.6） | FEAT-OPS-001..003 | 否 |
| `12_generics.cc2` | 泛型：deduced 参数 / `<T: type>` / 泛型类型 `Stack<T>`（§2.9） | FEAT-GEN-001..003 | 否 |
| `13_v020_syntax.cc2` | **v0.20 语法增量**：`elif`、参数后缀糖 `T'`/`T&`/`T&&`、省略类型 forward、常量 `'`、自由/成员重载、默认参数、`?:`、默认 copy | FEAT-ELIF-001, FEAT-PARAMSUGAR-001, FEAT-OVERLOAD-001/002, FEAT-TERNARY-001, FEAT-CONST-001, FEAT-COPY-001/002, FEAT-GEN-001 | 否 |
| `14_concurrency_stress.cc2` | **并发压力**：2 生产者/2 消费者跨线程通道、4 线程原子累加、GC 短命对象压力、select 超时 | FEAT-THR-001/002/005/009, FEAT-CHAN-001..003, FEAT-GC-001 | 否 |
| `15_interop_advanced.cc2` | 互操作组合用法：多参数 i64、bool 返回、浮点常量、宿主对象字段/方法、回调多次触发 | FEAT-INT-001..003, FEAT-INT-010 | **是**（`host_demo`）|
| `16_stdlib_extras.cc2` | 标准库常用内建：`std::to_string`、`std::min/max/abs`、string 成员（大小写/替换/去空白/重复） | FEAT-STD-138, FEAT-STD-139 | 否 |
| `17_v021_features.cc2` | **v0.21 增量**：`@enum`、`static` 局部一次性初始化、脚本函数真多值返回、标量 `out` 参数、concept 约束、`optional` 通用载荷、容器算法自由函数、`std::error` 码/分类 | FEAT-ENUM-001, FEAT-SEMA-016, FEAT-FUNC-010/011, FEAT-GENERIC-008, FEAT-STD-OPT-001, FEAT-STD-ALGO-001, FEAT-ERR-CODE-001 | 否 |

手工运行（等价于 CI 的两条门禁）：

```bash
# ① 01–09、11–14：纯脚本，进程内解释器直接跑（= ctest -R cupel_examples）
for f in examples/0*.cc2 examples/1[12347]_*.cc2; do
  cupel "$f" || echo "FAILED: $f"
done

# ② 10/15_interop：必须挂宿主注册表（= ctest -R 'cupel_example_10_interop|cupel_example_15_interop'）
./build/examples/host_demo examples/10_interop.cc2
./build/examples/host_demo examples/15_interop_advanced.cc2
```

> **10_interop 为什么不能直接 `cupel` 跑**：示例里调用的 `host_demo::sqrt` / `host_demo::Point` /
> `host_demo::MAX_BUFFER` / `host_demo::set_logger` 都不是 cupel 内建，而是宿主（`examples/host/host_demo.cpp`）
> 在启动时注册进同一 VM 的名字。进程内解释器没有宿主表，这些名字本来就不存在，
> 因此会得到 `E_SEMA_0200 未声明的函数 'host_demo::sqrt'`——这是**预期诊断**，不是缺陷。
> CI 用 `cupel-docexec --only=10 --host=host_demo` 在同一条逐字节门禁上验收它。

## 示例即 stdlib 表面的契约

示例里用到的 stdlib 成员就是当前里程碑承诺的 stdlib 子集；实现必须让"示例能跑"
先于"API 齐全"。本批示例涉及的表面（如新增 API 需同时补本表与 `docs/reference/builtins.md`）：

| 类别 | 名称 |
|---|---|
| I/O | `std::print` / `std::println`（配合 `(expr)$` 插值）|
| 文件 | `std::fs::File`：`open` / `is_open` / `read_all` / `read_line` / `write` / `close` / `id`（RAII，析构必关；`id()` 只留宿主句柄标识，§22.5）|
| 容器 | `std::vector` / `std::map` / `std::string` / `std::optional` / `std::pair` / `std::expected` |
| 同步 | `std::mutex` / `std::scoped_lock` / `std::condition_variable` / `std::atomic<T>` / `std::memory_order` |
| 线程 | `thread::spawn` / `join` / `detach` / `current_id` |
| 通道 | `chan<T>(cap)` / `<-` 收发 / `close` / `for ch do (v)`（关闭即结束）/ `select` |
| GC | `runtime.debug_gc()`（脚本侧唯一调试入口；统计走 C++ `Vm::gc_stats()`；`gc::root` 见 §9.6，宿主侧用）|
| 时间 | `std::after(ms)`（select 超时惯用法）/ `std::chrono` |
| 断言 | `check(cond, msg)`（编译器注入的 prelude 函数，不是模块成员；失败抛 `CheckFailed`，未捕获时打印 msg 并以退出码 70 退出，不参与逐字节比对）|

> **命名归属**：脚本里的 `std::` 指 **cupel 标准库**，大部分成员映射到 C++ 标准库
> （`vector`/`string`/`mutex`/`atomic`/`chrono`/`expected`…），但 `std::fs::File` 与 `std::after`
> 是 cupel 独有、**C++ 里并不存在**的 API（C++ 的对应物分别是 `std::fstream` 与超时惯用法）。
> `thread::spawn` 是 `std.thread` 的短名（形态与宿主 `std::thread` 对齐）。
> 这些归属也记在 §2.5 与 §8，文档里首次出现必须标注，避免读者误以为是 C++ 的东西。

## 目录约定

```
examples/
├── README.md              # 本文件（索引 + 门禁 + stdlib 契约）
├── data/words.txt         # 06 的输入样本
├── host/host_demo.cpp     # 10 的宿主侧（§9.2 Facade：host_module<"name", lambda>，无宏）
└── NN_topic.cc2           # 编号保证阅读顺序 = 学习顺序
```

编号是刻意的：`01`–`06` 只用值语义与 RAII（不含任何图类型；容器/字符串的存储分配走 stdlib 运行时，不算选了 GC 语义），`07` 才第一次出现自引用结构（图类型），
`08`–`09` 引入并发，`10` 跨出语言边界，`11` 演示类的运算符重载（§2.6），`12` 演示泛型与单态化（§2.9）。这个顺序本身就是设计主张——
**GC 不是开关，是类型形状的后果；没有图类型的程序与 C++ 一样零开销**。
