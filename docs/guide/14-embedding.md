# 14 · 嵌入宿主程序

> 适用版本：v0.4（标量互操作 + `cupel::VM` 门面）　｜　对应设计章节：§9.5、§6.6　｜　前置章节：10、01

## 1. 本章目标

- 用 `cupel::VM` 的四步骨架（建 VM → 注册模块 → `run_*` → 取 `RunResult`）把脚本嵌进 C++ 程序。
- 分清 `run_source` / `run_file` / `compile` 三种调用的用途，并会读 `last_diagnostics()`。
- 说清 v1 的三条边界：一个 VM 一份注册表、**不是线程安全的**、每次执行都是全新线性内存。

## 2. 前置知识

- 需要先读：[10-host-interop.md](10-host-interop.md)（注册表怎么写、标量怎么封送、`E_LINK_0500` 从哪来）。
- 需要知道的 C++ 背景：C++20 模块（`import std;` 而不是 `#include`）、`std::expected`。
- 需要知道的 cupel 背景：脚本入口是 `main`，编译产物把它导出成 `_start`（见 [13](13-repl-and-cli.md) §3）。

## 3. 可运行示例

下面这段就是宿主会执行的「脚本那一半」。宿主写的是 C++，脚本写的是 cupel，两侧只通过
`RunResult` 的两样东西交接：**标准输出**与**退出码**。

```cpp2 run
import std;

main: () -> int = {
    std::println("被宿主调起的脚本");
    return 7;
}
```

**预期输出**：

```text
被宿主调起的脚本
```

宿主调 `run_source` 之后拿到的是 `RunResult{ code = 7, output = "被宿主调起的脚本\n" }`——
`code` 是 `_start` 的返回值原样（`i64`，不截断成 0/1），`output` 是脚本写到 stdout 的全部内容。

## 4. 要点讲解

### 4.1 四步骨架

真实可编译的最小宿主就是 [`examples/host/host_demo.cpp`](../../examples/host/host_demo.cpp)，
去掉命令行处理之后只剩这几行：

```cpp
import std;                   // 伞模块不转出口 std：宿主自己引一次（§17.2 第 5 条）
import cupel;                 // 伞模块：VM / 运行时 / interop

int main(int argc, char** argv) {
    cupel::VM vm;
    vm.register_module<host_demo>();          // ① 绑定注册表 → 脚本可 import cpp.host_demo

    auto result = vm.run_file(argv[1]);       // ② 编译 + 装载 + 执行（一步到位）
    if (!result) {                            // ③ 失败拿第一条诊断
        std::println("{}: {}", cupel::to_code_string(result.error().code),
                     result.error().message);
        return 1;
    }
    std::print("{}", result->output);         // ④ 脚本的 stdout 原样转发
    return static_cast<int>(result->code);
}
```

**为什么用门面而不是自己串**：`run_*` 内部固定做「编译 → `Vm::load` → `bind_host` → `run("_start")`」。
四步里最容易被忘掉的是 `bind_host`：只要编译期带了 schema、执行期没绑，脚本第一次调宿主函数就会得到
`E_LINK_0500`——症状看起来像"脚本写错了"，而修法在宿主侧。门面把这四步焊死，宿主就没有忘的余地。

### 4.2 `import std;` 必须自己写

`import cupel;` 只转出口 cupel 自己的域模块，**不转出口 `std`**（§17.2 第 5 条）。
所以宿主文件顶部的两行是这样，缺一行都编不过：

```cpp
import std;      // std::println / std::string / std::sqrt …
import cupel;    // cupel::VM / cupel::Diagnostic / cupel::interop
```

同理，宿主侧**不要** `#include` 本项目的任何头文件：整个项目是模块化的，混用会打破 §17.5 的禁令，
也会让"改了实现不用重编宿主"这个好处消失。

### 4.3 三种调用，三种用途

| 调用 | 返回 | 执行脚本？ | 典型场景 |
|---|---|---|---|
| `run_source(text, name)` | `expected<RunResult, Diagnostic>` | 是 | 脚本在内存里：编辑器、模板渲染、测试 |
| `run_file(path)` | 同上 | 是 | 磁盘文件：CLI、批处理、改完再跑 |
| `compile(text, name)` | `expected<vector<std::byte>, Diagnostic>` | **否** | 自己落盘 `.wasm`、自己装进别的 VM、只想验语法 |

`compile()` 的产物就是标准 wasm 字节（第 15 章讲怎么用），它不会执行任何东西——
所以「编译通过」不等于「跑得起来」，`main` 缺失这类问题只有执行时才暴露。

### 4.4 诊断：一条给返回值，全量在 `last_diagnostics()`

失败时返回值里只有**第一条**诊断（够打日志、够决定退出码）；要看全部，读 `vm.last_diagnostics()`：

```cpp
auto r = vm.run_source(src, "user.cc2");
if (!r) {
    for (const auto& d : vm.last_diagnostics()) {
        std::println("{}", d.format());   // "E_SYN_0101: 期望 ';'，实际是 'return' (3:5)"
    }
    return 1;
}
```

`Diagnostic` 有 `code` / `pos.line` / `pos.col` / `message`，`format()` 拼成一行。
哪一族错误码该由谁修，是宿主最需要分清的一件事：

| 错误码族 | 谁该动手 | 典型修法 |
|---|---|---|
| `E_SYN_*` / `E_SEMA_*` | 写脚本的人 | 改脚本 |
| `E_LOW_*` / `E_WASM_*` | 编译器作者 | 报 bug（附 `CUPEL_DUMP_ON_ERROR=1` 的产物）|
| `E_LINK_05xx` | **宿主** | 在 `register_into` 里补上那个函数/常量 |
| `E_RT_04xx` | 写脚本的人 | trap：除零、越界、死循环、未捕获异常 |
| `E_RT_0406` | **宿主** | `run_file` 的路径不对（不是脚本问题，也不是注册问题）|

`E_RT_0406` 单开一个码，就是为了让宿主不必靠猜：`E_RT_0404` 是"导入没人接"，`E_RT_0406` 是"文件没读到"，
两者的修法完全不同。

### 4.5 构建接线：一行链接

```cmake
add_executable(my_app main.cpp)
target_link_libraries(my_app PRIVATE cupel_umbrella)
```

`cupel_umbrella` 是伞模块目标，已把 core/syntax/sema/lower/wasm/abi/rt/interp/interop/host 全串好；
宿主只写这一条就够（示范见 [`examples/CMakeLists.txt`](../../examples/CMakeLists.txt)）。
工具链要求与编译器本体一致：MSVC ≥ 19.40 / CMake ≥ 3.30，能 `import std;`。

### 4.6 每次执行都是"全新世界"

`run_source` / `run_file` 每调一次，都会**重新编译、重新装一块线性内存、重新压栈**。于是：

| 你想做的事 | 正确做法 | 做不到的做法 |
|---|---|---|
| 两次执行间传状态 | 宿主侧持有状态，注册成函数给脚本读 | 依赖脚本的模块级全局跨次保留 |
| 改脚本后重跑（热重载） | 再调一次 `run_file`（自然就是重新加载）| 指望"打补丁式"替换函数实现 |
| 让脚本跑得久一点 | 把状态放进宿主、或让脚本一次算完 | 靠多次 `run` 累积内存里的数据 |

也就是说：**热重载 = 重新加载**。这换来的是每次执行都可复现——同一份脚本、同一份输入，输出逐字节相同
（并发生序不确定的除外，见 [09](09-concurrency.md)）。这条性质直接对应单元测试里那条断言：
模块级全局 `hits` 连跑两次，两次都是 `hits=1`（`Tests/Unit/host/vm_test.cpp`）。

### 4.7 线程与隔离：一个 VM 一个注册表

- `cupel::VM` 持有 `registry_` 与 `last_diagnostics_`，**不是线程安全的**：别让两个线程共用一个实例。
- 多线程的正确形态是**每线程一个 `VM` 实例**（各自注册、各自绑定），它们之间没有任何全局解释器状态。
- 脚本里的 `fiber` / `thread` 是**解释器内部**的执行体调度：fiber 是协作式
  `ExecCtx`（量子切换 + chan/select 让出），`thread::spawn` 投递到
  `hardware_concurrency()` 个 worker（`CUPEL_WORKERS` 可覆盖，上限 64；共享 `SharedState`，支持 join/chan/cv），
  GC 在需要时停止世界（见 [09](09-concurrency.md)、[scheduler.md](../internals/scheduler.md)）。
  宿主自己的 `std::thread` 是另一层；worker 不要求宿主 attach。
- 宿主 → 脚本回调已支持 `std::function<...>` + 字符串编组（示例 10 的
  `set_logger/run_with_logging`）；`script_ref` + `gc::root<script_ref>` 提供宿主持有对象。

### 4.8 崩溃兜底：`cupel::fatal::install()`

宿主程序自己也该在 `main` 第一行装一次：

```cpp
cupel::fatal::install();   // §18.7：工具崩了也只写现场退出，绝不弹框
```

它接管七条致命路径（`assert` / `_STL_VERIFY` / 纯虚调用 / 未捕获 C++ 异常 / 堆损坏 / SEH 信号…），
统一结局是「写现场 → 立刻退出」：现场双写 stderr 与可执行文件同目录的 `fatal_trap.txt`，
退出码 `3`（契约类）/ `4`（内存/信号类）。

注意这是**宿主自己的**崩溃，与脚本的 trap 是两层：脚本里的除零/越界会变成 `E_RT_04xx` 顺着
`expected` 回到宿主手里，宿主还活着；只有宿主自己的 C++ 代码崩了才走 `fatal`。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `error C2039: "println": 不是 "std" 的成员` | 只写了 `import cupel;` | 补 `import std;` |
| 编不过，提示找不到 `cupel::VM` | 没链接 `cupel_umbrella` | `target_link_libraries(app PRIVATE cupel_umbrella)` |
| 一调宿主函数就 `E_LINK_0500` | 编译期有 schema、执行期没绑（自己串四步时漏了 `bind_host`）| 改用 `cupel::VM` 门面 |
| `result.error().code` 是 `E_RT_0406` | `run_file` 的路径不对 | 查路径；别去改脚本 |
| 编译过了，跑起来报 `找不到导出项 '_start'` | 脚本没有 `main` | 补 `main`，或先用 `compile()` 只验前端 |
| 第二次执行没看到上一次的状态 | 每次执行全新内存（设计如此）| 状态放宿主侧 |
| 多线程偶发崩/数据错乱 | 多个线程共用一个 `cupel::VM` | 每线程一个实例 |
| CI 里宿主程序挂死不退出 | 没装 `fatal::install()`，MSVC 弹了断言对话框 | 装它；顺便拿到 `fatal_trap.txt` |

## 6. 与 C++ 的差异

| 议题 | C++（宿主直调/动态库）| cupel 宿主 | 为什么 |
|---|---|---|---|
| 调用边界 | 同进程、同 ABI、直接 `call` | 字节码模块 + 宿主注册表，跨 wasm 调用约定 | 脚本产物能落盘、能换解释器、能喂 wasm 工具链（[15](15-bytecode-and-wasm.md)）|
| 类型传递 | 任意 C++ 类型 | 只有标量车道（`bool`/整型/`float`/`double`）| v1 边界；聚合与句柄随 §9.3 交付 |
| 状态生命周期 | 跟着进程 | 每次执行全新线性内存 | 可复现优先；要持久就放宿主 |
| 隔离粒度 | 一个进程一份全局 | 一个 `VM` 实例一份注册表 | 同一进程可跑多份互不干扰的脚本环境 |
| 崩溃归属 | 段错误带走宿主 | 脚本 trap → `E_RT_04xx` 回到宿主；`fatal` 只兜宿主自己 | "脚本闯的祸不该让嵌入方陪葬" |
| 接口暴露 | 头文件 / 符号导出 | 注册表（`register_into`）+ `import cpp.<mod>;` | 形状在编译期可见，调用期零反射 |

## 7. 延伸阅读

- 可编译的宿主示范：[`examples/host/host_demo.cpp`](../../examples/host/host_demo.cpp)、[`examples/CMakeLists.txt`](../../examples/CMakeLists.txt)
- 注册表与封送细节：[10-host-interop.md](10-host-interop.md)、[`../reference/builtins.md`](../reference/builtins.md) §2.4
- 错误码全表：[`../reference/errors.md`](../reference/errors.md)（`E_LINK_05xx`、`E_RT_0406`）
- 门面自己的测试：`Tests/Unit/host/vm_test.cpp`（`ctest -R cupel_unit_host`）
- 相关设计章节：§9.5（宿主门面）、§6.6（执行体与宿主线程的关系）、§18.7（致命断言设施）
