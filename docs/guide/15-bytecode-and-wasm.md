# 15 · 字节码与 wasm

> 适用版本：v0.4　｜　对应设计章节：§3（字节码）、§7（wasm 落地）　｜　前置章节：01、03、12

## 1. 本章目标

- 用 `cupelc` 产出 `.wasm`、用 `cupel-wat` 反汇编，并从节的顺序读懂一个真实模块。
- 说清 cupel 用了 wasm 的哪些扩展（异常 EH 的 `tag`/`try_table`/`throw`、`memory.grow`、
  threads 的 `memory.atomic.wait/notify`），以及**刻意没用**哪些（`table`/`elem`/`call_indirect`、SIMD）。
- 知道 wasm32 的硬边界：指针就是 `i32`、1 页 = 64 KiB、栈与堆都在同一块线性内存里。

## 2. 前置知识

- 需要先读：[01-install-and-run.md](01-install-and-run.md)（两条执行通路）、[03](03-types-and-values.md)（类型的布局）、
  [12](12-exceptions.md)（异常模型）。
- 需要知道的 wasm 背景：模块 = 若干 section；`import` 是"从外面拿函数"；线性内存是一块可按页增长的 `i32` 寻址空间。
  不熟悉也能读——本章的每个结论都配了真实 wat 输出。

## 3. 可运行示例

```cpp2 run
import std;

main: () -> int = {
    a: i32 = 6;
    b: i32 = 7;
    std::println("a * b = (a * b)$");
    return 0;
}
```

<!-- output:
a * b = 42
-->

这段代码编出来就是本章后面要拆的那个模块：两次 `local_set` 存字面量、一次 `i32.mul`、
一次 `print_i32` 导入调用。**cupel 的字节码不是自创的中间格式**——它是 wasm Core 的二进制，
所以 `cupel-wat` 只是它的反汇编器，不是另一种"我们的字节码"。

## 4. 要点讲解

### 4.1 落盘：`cupelc` 的五个开关

| 选项 | 作用 |
|---|---|
| `-o <path>` | 输出路径（默认由输入名推导：`foo.cpp2` → `foo.wasm`）|
| `--emit=wasm\|wat\|ast\|tokens` | 产物形态（默认 `wasm`；`ast`/`tokens` 走 stdout，便于 diff）|
| `--check` | 只做词法/语法/语义/校验，不写文件 |
| `--stats` | 打印 AST 节点数、代码大小等统计 |
| `--max-nesting=N` | 语法嵌套上限（默认 65536，防递归下降爆栈）|

```bash
cupelc hello.cpp2 -o hello.wasm      # 231 字节
cupel-wat hello.wasm                  # 反汇编成 wat
cupel-wat hello.wasm --check          # 只解码 + 校验（合法则退出码 0）
```

产物是**标准 wasm 模块**：没有私有 section 参与语义，也没有"必须用我们的运行时才能读"的约定。
唯一可选的私有物是一条 `cupel.gcmap` **自定义节**（custom section）——它按规范必须被任何其他工具忽略。

### 4.2 一个真实模块的骨架

下面是 `examples/01_hello.cc2`（231 字节）反汇编出来的 wat，删掉了函数体：

```text
(module
  (type $t0 (i32) -> ())                 ; print_str 的签名
  (type $t1 () -> ())
  (type $t2 () -> i32)                   ; main 的签名
  (import "cupel" "print_str" (func $0 (i32) -> ()))
  (import "cupel" "print_i32" (func $1 (i32) -> ()))
  (import "cupel" "print_nl" (func $2 () -> ()))
  (memory 1 17)
  (func $3 (type $t2) (local i32) (local i32) (local i32)
    ...
  end
  ...
  (export "_start" (func 3))
  (export "main" (func 3))
  (data (i32.const 1024) "33 bytes")
)
```

节的顺序是规范顺序，也是"读一个模块"的推荐顺序：

| 顺序 | 节 | 本模块里是什么 | 看它判断什么 |
|---|---|---|---|
| 1 | type | 三组函数签名 | 调用约定 |
| 2 | import | `cupel.print_str` / `print_i32` / `print_nl` | 这个模块依赖运行时提供什么 |
| 3 | function | 一个函数（`main`） | 有几个本地函数 |
| 4 | memory | `1 17` = 初始 1 页、上限 17 页 | 数据/栈/堆的容量 |
| 5 | tag（仅在用异常时出现）| 每个 `throw` 的载荷类型一条 | 有没有异常 |
| 6 | global（仅在需要时出现）| 帧指针 | 有没有帧内对象 |
| 7 | export | `_start` 与 `main` 指向同一个函数 | 入口在哪 |
| 8 | code | 函数体 | 逐条指令 |
| 9 | data | 从 1024 开始的一段字节 | 字符串池与 vtable |

两点容易误读：

- **`_start` 与 `main` 是同一个函数**（`func 3`）。运行器调 `_start`，宿主也可以按 `main` 这个更友好的名字调。
- `cupel-wat` 把数据段打成 `"33 bytes"` 而不是原始字符串：段里既有 UTF-8 文本也有 vtable 指针，
  逐字节转义出来的文本反而更难核对。要看内容就按 §2.1 的布局自己解（`+0` 是 `u32` 长度，其后是 UTF-8）。

### 4.3 导入表：模块对运行时的全部要求

一个 cupel 模块只会 `import` 两类模块名：`cupel`（运行时自带，39 个符号）与 `cpp.<mod>`（宿主注册的）。
按用途分族：

| 族 | 举例 | 说明 |
|---|---|---|
| 打印 | `print_str` / `print_i32` / `print_i64` / `print_f64` / `print_bool` / `print_nl` | 只有标量车道；字符串只传头部偏移 |
| 字符串 | `str_size` / `str_concat` / `str_eq` / `str_to_i64` | 拼接与比较都在宿主侧做（§8）|
| 内存 | `alloc` / `mem_copy` | 8 字节对齐；不足时自动 `memory.grow` |
| 文件 | `file_open` / `file_write` / `file_close` / `file_is_open` | 句柄是不透明 `i32` |
| GC | `gc_alloc` / `gc_collect` / `gc_live_bytes` / `gc_total_bytes` / `gc_count` | `@managed` 对象的唯一分配来源（§5）|
| 并发 | `thread_begin` / `thread_end` / `mutex_*` / `cv_*` / `fiber_new` / `select_wait` / `fiber_join` | fiber 协作调度；thread 跑在 `min(hardware,4)` worker（[09](09-concurrency.md)）|
| 通道 | `chan_new` / `chan_send` / `chan_recv` / `chan_close` / `chan_len` / `chan_cap` / `chan_ready` / `chan_writable` / `chan_done` | 元素槽定宽 8 字节 |
| 宿主 | `cpp.<mod>::*` | 由 `register_into` 注册（[10](10-host-interop.md)）|

完整签名见 [`../reference/builtins.md`](../reference/builtins.md) §2。这张表的意义是：
**换成别人写的解释器，只要实现这 39 个导入，也能跑 cupel 编出来的模块**——这是"字节码 1:1 对齐 wasm"的实际收益。

### 4.4 线性内存：栈、堆、数据在同一块里

`(memory 1 17)` 的两个数字是「初始页数」与「上限页数」，1 页 = 64 KiB，所以这个模块一启动就有 64 KiB，
最多长到约 1 MiB。页数是编译期算出来的，不是拍脑袋：

1. 从固定基址 `1024` 开始放 **vtable + 字符串池**（低 1 KiB 留空，于是地址 `0` 永远不指向数据，`0` 可以安全地当"空句柄"）；
2. 紧跟其后的 16 字节对齐位置作为**帧区基址**（帧内对象、成员字段都在这）；
3. 只有确实用到帧内对象时，才为帧区预留至少 64 KiB，并**导出/初始化帧指针全局**——
   纯标量程序不会因为"将来可能有对象"白吃一页；
4. 上限 = 初始页数 + 16 页，给 `alloc` 的 `memory.grow` 留出余量。

由此得到两条实践结论：**内存不是无限的**（上限由页数决定，超了就是 `E_RT_0402` 或 grow 失败），
以及**指针是 32 位**——`i32` 能表示 4 GiB，但实际可用上限由声明的页上限决定。

### 4.5 异常就是 wasm 的 EH 提案

`throw` / `try` / `catch` 没有"翻译成返回码"的过程，而是直接落到 wasm 异常处理指令上。
`examples/03_exceptions.cc2` 反汇编里的关键行：

```text
  (tag $e0 (i32) -> ())                  ; 载荷是 i32 的异常类型
  (tag $e1 (i64) -> ())
  ...
        try_table (catch_all_ref @0)     ; 兜底：抓引用
  ...
            throw $e0                    ; 抛
  ...
      throw_ref                          ; rethrow()
  ...
        try_table (catch $e0 @1) (catch $e1 @2) (catch_all @0)
```

对应关系：`throw(x)` → `throw $e<k>`；`try`/`catch` 的每层 → 一条 `try_table`；
`rethrow()` → `throw_ref`；载荷是用户类型时先装箱到宿主堆，tag 里只带那个句柄（[12](12-exceptions.md) §4.1）。

好处是**展开语义由 EE（执行引擎）负责**：栈帧、局部变量、已析构对象都由同一条机制管，
cupel 不需要自己写展开器，也不会出现"半展开"的中间状态。

### 4.6 没有 `table`、没有 `call_indirect`

cupel 的模块里不会出现 `table` / `elem` / `call_indirect`——因为没有"一等函数值"。
能写成函数形态的只有两类：

- **局部函数**：`f: (x: i32) -> i32 = { ... }`，它是**声明**，不是值；
- **内联 lambda**：只能出现在接受函数的 API 位置上（`v.sort(cmp)`、`cv.wait(pred)`），
  由 λ-lifting 提升成一个普通函数，调用点变成直接 `call`。

这是刻意的取舍：一旦有间接调用，类型检查就得依赖运行期表，且 wasm 的 `call_indirect` 会引入
"签名不匹配 → trap"这条额外失败路径。等 §12 的闭包与 GC 一起设计时再补。

### 4.7 wasm32 的硬边界

| 边界 | 具体表现 | 规避方式 |
|---|---|---|
| 指针 32 位 | 所有地址都是 `i32`；没有 memory64 | 单次数据量按 MB 级设计 |
| 内存有上限 | 页数在编译期定死（初始 + 16 页余量）| 大容器用 `push_back` 让堆增长，别写死巨大缓冲 |
| 栈也在同一块内存 | 帧区、堆、数据段共享线性内存 | 递归深度受 `max_frames`（默认 10 万帧）与内存双重约束 |
| 无浮点 `f32` 车道 | 脚本的 `float` 在导入边界一律按 `f64` 走 | 精度按 `f64` 预期 |
| 无 GC 指令 | `@managed` 的回收由**宿主**的对象表做，不是 wasm GC | 别指望别的引擎能替你回收（§5）|

### 4.8 和其他 wasm 工具链互操作

产物是标准二进制，所以**理论上**任何合规工具都能读：`wasm-tools validate hello.wasm`、
`wasmtime run --invoke _start hello.wasm` 之类。但要诚实说两件事：

1. 本仓库的验证链是**内建**的：`lower` 产出后立刻 `wasm::decode` + `wasm::validate`（类型栈校验），
   再由 `cupel-wat --check` 与 Golden 快照逐字节比对；CTest 不依赖外部工具。
2. 走外部引擎时，`cupel` 那 39 个导入得有人实现——`wasmtime` 不会自带 `cupel.print_str`。
   也就是说：**模块是可移植的，运行时不是**。想换引擎，先实现导入表（或许直接复用 `cupel.interp` 的分派）。

## 5. 常见错误

| 现象 | 原因 | 修法 |
|---|---|---|
| `E_WASM_0301`：魔数/版本不符 | 拿了个不是 wasm 的文件喂给 `cupel-wat` | 确认路径；`.wat` 是文本，不能直接喂 |
| `E_WASM_0304`：类型栈校验失败 | 编译器自身 bug（不是脚本的错） | 用 `CUPEL_DUMP_ON_ERROR=1` 拿到非法产物后报 bug |
| `E_WASM_0305`：字节流意外截断 | 文件被截断/写了一半 | 重新 `cupelc` 生成 |
| 外部引擎报"unknown import cupel.print_str" | 引擎没实现导入表 | 实现这 39 个符号，或改用 `cupel` 运行时 |
| `E_RT_0402`：线性内存越界 | 写到数据段之前/页上限之外 | 查容器下标；见 [08](08-collections-and-stdlib.md) |
| wat 里数据段只显示 `"N bytes"` | 反汇编器刻意不转义二进制段 | 按 `[len u32][utf8][0]` 布局自己解 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 产物 | 目标文件 + 链接器 → 本机可执行 | 单个 wasm 模块，无需链接 | 一个模块就是全部；导入在装载时解析 |
| 调用外部函数 | 链接符号 / 动态库 | `import` + 导入表 | 显式列出依赖，才能"换引擎只换实现" |
| 栈 | 线程栈由 OS 给 | 线性内存里的帧区，编译器维护帧指针 | 栈也是可检查的数据（§5 的 GC 要扫描它）|
| 间接调用 | 函数指针 / 虚函数表 | **没有**（λ-lifting，全直接 `call`）| v1 没有一等函数值 |
| 异常 | Itanium/MSVC unwind 表 | wasm EH（`tag` + `try_table`）| 与"字节码对齐 wasm"一致 |
| 内存上限 | 受进程地址空间 | 页数在编译期定死 + `grow` 余量 | 可预测；也意味着大内存程序要显式设计 |

## 7. 延伸阅读

- 指令表与规范章节对照：[`../reference/bytecode.md`](../reference/bytecode.md)
- 内建导入签名：[`../reference/builtins.md`](../reference/builtins.md) §2
- 异常落地细节：[12-exceptions.md](12-exceptions.md)、[`../reference/errors.md`](../reference/errors.md) §7
- 产物与工具：`cupelc --emit=tokens|ast|wat`、`cupel-wat --check`、Golden 快照 `Tests/Golden/`
- 相关设计章节：§3（字节码）、§7（wasm 落地）；偏差登记：[docs/deviations.md](../deviations.md)
