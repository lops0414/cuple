# cupel 示例语料库

本目录是 cupel 的**可执行规格**：每个 `.cp2` 文件既是对应语言特性的最小完整示例，
也是 CI 的验收用例（`cupel examples/NN_xxx.cp2` 必须成功，输出必须与文件头注释一致）。

## 为什么示例是"规范"而不只是"演示"

设计文档里写"支持 RAII"是主张；示例里 `02_raii.cp2` 的输出顺序才是可验证的事实。
因此本目录受三条门禁保护（对应设计文档 §25）：

1. **可执行**：每个示例都必须能被 `cupel` 直接跑通，零外部依赖（除 `10_interop` 需要宿主）。
2. **输出即断言**：文件头注释里的"期望输出"由 `tools/docexec` 抽取比对，不一致即 CI fail。
   **并发生序不确定的示例（`08`）例外**：头部写 `// 输出：不确定顺序，以断言为准`，
   由内建 `check(cond, msg)` 断言不变量，CI 只校验"断言全过 + 退出码 0"。
   `09_channels` 在 v0.3 的确定性执行体下输出完全可复现，因此仍然逐行比对。
3. **特性回链**：示例头部的 `FEAT-xxx-nnn` 必须存在于 `Tests/Unit/feature_map.tsv`，
   且状态为 `done`；反之，状态为 `done` 的特性若没有任何示例覆盖，也 fail。

## 清单

| 文件 | 主题 | 覆盖特性 | 需要宿主 |
|---|---|---|---|
| `01_hello.cp2` | 最小程序、字符串插值、退出码 | FEAT-MAIN-001, FEAT-STR-INTERP-001 | 否 |
| `02_raii.cp2` | **零开销 RAII**：析构时机 / 逆序 / 展开 / 「没有 defer」/ move | FEAT-RAII-001..005 | 否 |
| `03_exceptions.cp2` | cppfront 异常模型：`throw(x)`/`catch`/`rethrow()`/`expected` | FEAT-EXC-001..005, FEAT-ERR-001 | 否 |
| `04_value_types.cp2` | `@value`、手写 `operator=`、拷贝/移动计数、无堆返回 | FEAT-VAL-001..005 | 否 |
| `05_interfaces.cp2` | `@interface` 虚析构 + `unique_ptr`（无 GC 的多态） | FEAT-IFACE-001..003 | 否 |
| `06_containers.cp2` | vector（标量元素）、ranges 循环、`pre/post` 契约、无捕获 lambda + `sort` | FEAT-STD-001..002, FEAT-CONTRACT-001, FEAT-LAMBDA-001 | 否 |
| `07_managed_graph.cp2` | **GC 的唯一边界**：`@managed`、环回收、finalizer | FEAT-GC-001..004 | 否 |
| `08_threads.cp2` | 真线程、原子、锁守卫、条件变量、`shared`/线程局部 | FEAT-THR-001..006 | 否 |
| `09_channels.cp2` | **通道与 go**：`chan<T>(cap)`、`<-` 收发、`close`、`for ch do`、`select` | FEAT-GO-001, FEAT-CHAN-001..005 | 否 |
| `10_interop.cp2` | **宿主互操作**：`import cpp.<mod>`、自由函数、常量、标量封送 | FEAT-INT-001..005 | **是**（`host/host_demo.cpp`）|

运行全部：

```bash
# 01–09：进程内执行，docexec 逐字节比对「期望输出」
cupel-docexec --dir=examples --only=01,02,03,04,05,06,07,08,09

# 10：脚本侧 import 了 cpp.host_demo，必须有注册表；
#     --host=host_demo 让 docexec 在本进程内绑一份示例宿主（形状同 host/host_demo.cpp）
cupel-docexec --dir=examples --only=10 --host=host_demo

# 真正的宿主程序（§9.2 的宿主侧写法）——同一份脚本，由宿主自己跑
host_demo examples/10_interop.cp2
```

`ctest -L examples` 会把这三条都跑一遍（`cupel_examples` / `cupel_example_10_interop` / `cupel_host_demo`）。

## 示例即 stdlib 表面的契约

示例里用到的 stdlib 成员就是当前里程碑承诺的 stdlib 子集；实现必须让"示例能跑"
先于"API 齐全"。本批示例涉及的表面（如新增 API 需同时补本表与 `docs/reference/builtins.md`）：

| 类别 | 名称 |
|---|---|
| I/O | `std::print` / `std::println`（配合 `(expr)$` 插值）|
| 文件 | `std::fs::File`：`open` / `is_open` / `read_all` / `read_line` / `write` / `close`（RAII，析构必关）|
| 容器 | `std::vector` / `std::map` / `std::string` / `std::optional` / `std::pair` / `std::expected` |
| 同步 | `std::mutex` / `std::scoped_lock` / `std::condition_variable` / `std::atomic<T>` / `std::memory_order` |
| 线程 | `thread::spawn` / `join` / `detach` / `current_id` |
| 通道 | `chan<T>(cap)` / `<-` 收发 / `close` / `for ch do (v)`（关闭即结束）/ `select` |
| 互操作 | `import cpp.<mod>;` + `<mod>::函数(...)` / `<mod>::常量`（形状由宿主注册表提供）|
| GC | `gc::collect` / `gc::stats`（`gc::root` 见 §9.6，宿主侧用）|
| 时间 | `std::after(ms)`（select 超时惯用法）/ `std::chrono` |
| 断言 | `check(cond, msg)`（编译器注入的 prelude 函数，不是模块成员；失败打印 msg 并退出码 1，不参与逐字节比对）|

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
├── host/host_demo.cpp     # 10 的宿主侧（C++23 模块写法）
└── NN_topic.cp2           # 编号保证阅读顺序 = 学习顺序
```

编号是刻意的：`01`–`06` 只用值语义与 RAII（**零 GC**），`07` 才第一次出现托管对象，
`08`–`09` 引入并发，`10` 跨出语言边界。这个顺序本身就是设计主张——
**GC 是 opt-in，默认路径与 C++ 一样零开销**。
