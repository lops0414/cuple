# 内建函数与导入 ABI

> 适用版本：v0.1　｜　来源：`modules/cupel.abi.cppm`（导入表）、`modules/cupel.sema.cppm`（`Builtin` 解析）、`modules/cupel.lower.cppm`（降级）

cupel 的"标准库"分两层：语言层内建（`println`/`print`/`sqrt` 等，编译器直接展开）与
映射到 C++ 标准库的成员（`vector`/`string`/`map`/`fs`/`net`/线程同步等）。
**完整成员索引见 [stdlib-index.md](stdlib-index.md)**（由 `tools/ci/gen_stdlib_index.py` 从
`Tests/Unit/feature_map.tsv` 生成，当前 **157 条** §8 能力）。下面只列语言层内建与导入 ABI。

字符串/容器/文件/网络等**成员方法**（`s.trim()`、`v.push_back(x)`、`f.read_all()`）不在此表：
它们的用法见 [指南 08](../guide/08-collections-and-stdlib.md)，成员清单见上面的索引。

## 1. 语言层内建

| 调用 | 签名 | 产生 | 说明 |
|---|---|---|---|
| `std::println(fmt, args...)` | `(string, ...) -> void` | `print_str` / `print_i32` … + `print_nl` | 格式化输出 + 换行 |
| `std::print(fmt, args...)` | `(string, ...) -> void` | 同上，无 `print_nl` | 不换行 |
| `std::sqrt(x)` | `(f64) -> f64` | `f64.sqrt` 指令 | 硬件平方根，**无函数调用开销** |
| `std::to_string(x)` | `(标量) -> string` | `str_from_i64` / `str_from_f64` | 数字/布尔/字符串 → string |
| `std::to_i64(s)` | `(string) -> i64` | `str_to_i64` | 解析失败即运行时陷阱 |
| `std::to_f64(s)` | `(string) -> f64` | `str_to_f64` | 同上（支持小数/科学计数法）|
| `unchecked_narrow<T>(x)` / `unchecked_cast<T>(x)` | `(标量) -> T` | 与 `x as T` 相同 | 显式标注不安全转换 |
| `unchecked_cmp_less(a,b)` / `unchecked_cmp_greater(a,b)` | `(标量, 标量) -> bool` | `i64.lt_s` / `f64.gt` | 显式标注「不额外检查」|

### 1.1 格式串元语法

格式串只有两种元语法，其余字符原样输出：

| 写法 | 输出 |
|---|---|
| `{}` | 下一个实参的默认格式 |
| `{{` | 字面量 `{` |
| `}}` | 字面量 `}` |
| 其它 | 原样 |
```cpp2 run
main: () = {
    std::println("{{}} 是空占位符的字面写法");
    std::println("{} + {} = {}", 1, 2, 3);
    std::println("没有占位符也能打印");
}
```

**预期输出**：

```text
{} 是空占位符的字面写法
1 + 2 = 3
没有占位符也能打印
```

**没有**宽度/精度/进制说明符（`{:>8}`、`{:.2f}`、`{:x}` 都不支持，写了会原样输出）。
这是 v0.1 的取舍：格式化能力随 `stdlib` 域（§8）在 v0.4 交付，现在只保证"能打印、能对齐调试"。

### 1.2 字符串插值 `(expr)$`（cpp2 原生写法，推荐）

cpp2 的字符串插值不是"格式串"，而是**字符串字面量内部的表达式**：`(expr)$` 里的表达式
在解析期就被摘出来，按自己的类型打印，因此不需要 `{}` 占位符，也不会出现"占位符个数与实参不匹配"。

```cpp2 run
main: () = {
    name := "world";
    a: int = 3;
    b := 4;
    std::println("hello, (name)$");
    std::println("sum = (a + b)$");
}
```

**预期输出**：

```text
hello, world
sum = 7
```

规则：

| 写法 | 含义 |
|---|---|
| `(expr)$` | 表达式求值后按默认格式输出；括号必须紧跟 `$` |
| `(a)`（无 `$`） | 不是插值，按普通字符原样输出 |
| 表达式内含括号 | 按层数配对，`"((a + b) * 2)$"` 合法 |
| 多个插值 | 按出现顺序输出 |

> v0.1 限制：插值结果没有独立的 `std::string` 值（运行期字符串拼接需要动态内存），
> 所以 `(expr)$` **只能**出现在 `std::print` / `std::println` 的格式串位置；
> 写到别处会得到 `E_LOW_0300`（错误信息里给出替代写法）。

### 1.3 各类型的默认格式

| 类型 | 输出 | 例 |
|---|---|---|
| `string` | UTF-8 原样 | `hi` |
| `int`（i32）| 十进制，负数带 `-` | `-42` |
| `i64` | 十进制 | `9000000000` |
| `f64` / `f32` | 最短往返十进制（`1.0` 打成 `1`）| `1.5`、`1` |
| `bool` | `true` / `false` | `true` |

```cpp2 run
main: () = {
    std::println("{} {} {} {}", 42, 9000000000, 1.5, true);
    std::println("{}", 1.0);
    std::println("{}", std::sqrt(2.0));
}
```

**预期输出**：

```text
42 9000000000 1.5 true
1
1.4142135623730951
```

### 1.4 实参多于占位符

多余实参**照常按顺序输出**（不加分隔符）。这不是"错误"，而是便于调试：

```cpp2 run
main: () = {
    std::println("{} {} {}", 1, 2, 3, 4);
}
```

**预期输出**：

```text
1 2 34
```

（第 4 个实参 `4` 没有对应占位符，直接续在后面，所以是 `34`。）

## 2. 导入 ABI（`cupel` 模块）

宿主侧与 VM 侧共享的契约，定义在 `modules/cupel.abi.cppm`。
注意：下表是**运行时导入**；脚本语言表面不暴露 `gc::*`（§5.2），唯一调试入口是
`runtime.debug_gc()`，GC 统计只通过 C++ `Vm::gc_stats()` 提供。

| 字段 | 取值 |
|---|---|
| 模块名 | `cupel` |
| 函数名 | 以下表为准（编译期与运行期共用一份 `abi::Rt` 枚举，`rt_name` / `rt_type` 是唯一事实来源）|

| 函数 | 类型签名（wasm）| 语义 |
|---|---|---|
| `print_str` | `(i32) -> ()` | 参数是**线性内存偏移**，指向字符串头 |
| `print_i32` | `(i32) -> ()` | 有符号十进制 |
| `print_i64` | `(i64) -> ()` | 有符号十进制 |
| `print_f64` | `(f64) -> ()` | 最短往返 |
| `print_bool` | `(i32) -> ()` | `0` → `false`，其它 → `true` |
| `print_nl` | `() -> ()` | 写 `\n` 并 flush |
| `trap` | `(i32) -> ()` | 以给定错误码触发 trap（调试用）|
| `gc_alloc` | `(i32,i32) -> i32` | 在托管堆上分配载荷，第二个实参是 finalizer 的函数索引（0 = 无）|
| `gc_collect` | `() -> ()` | 启动一轮并发标记并**等待完成**（同步收口）|
| `gc_phase` | `() -> i32` | 0 idle / 1 marking / 2 sweeping（只读诊断）|
| `gc_concurrent_cycles` | `() -> i32` | 与 mutator 实际重叠执行的回收轮数 |
| `gc_live_bytes` | `() -> i32` | 当前可达对象的载荷字节 |
| `gc_total_bytes` | `() -> i32` | 累计分配载荷字节 |
| `gc_count` | `() -> i32` | 已完成的回收次数 |
| `thread_begin` | `() -> i32` | 进入新执行体：保存非 `shared` 全局并重置为初值，返回恢复令牌 |
| `thread_end` | `(i32) -> ()` | 按令牌恢复非 `shared` 全局（支持嵌套 spawn）|
| `cv_wait` | `(i32,i32) -> ()` | `(cv, ready)`：`ready != 0` 直接返回；否则跨 worker 阻塞在 cv 信号量，同 Vm 有 fiber 时让出；都没有才 trap |
| `cv_notify` | `(i32) -> ()` | release 该 cv 的等待信号量（唤醒一个等待者）|
| `chan_new` | `(i32) -> i32` | 建带缓冲通道，实参是容量（必须 `> 0`），返回句柄 |
| `chan_send` | `(i32,i64) -> ()` | `(h, v)`：满 / 已关闭时**由运行时自己陷阱**，脚本侧不接返回值 |
| `chan_recv` | `(i32) -> i64` | 空且未关闭 → 陷阱；空且已关闭 → 返回 0（零值）|
| `chan_close` | `(i32) -> ()` | 关闭；残值仍可读完，关闭后再发即陷阱 |
| `chan_len` | `(i32) -> i32` | 当前缓冲长度 |
| `chan_cap` | `(i32) -> i32` | 容量 |
| `chan_ready` | `(i32) -> i32` | 可接收（缓冲非空**或**已关闭）：`select` 收分支的就绪判定 |
| `chan_writable` | `(i32) -> i32` | 可发送（未关闭且未满）：`select` 发分支的就绪判定 |
| `chan_done` | `(i32) -> i32` | 已关闭且缓冲已空：`for ch do (v)` 的收尾条件 |

> **通道元素宽度**：`chan_send` / `chan_recv` 的槽固定 8 字节（`abi::kChanElemBytes`），
> 窄整数与 `bool` 在降级时扩位、收回时收窄。理由：导入 ABI 只有标量，
> 环形缓冲的"一格"必须定宽，否则每次收发都要多带一个宽度参数——那等于把类型信息
> 搬到运行期，换不来任何好处。

### 2.1 字符串在线性内存中的布局

```
偏移 h:      +0  +1  +2  +3   +4 ... +4+len-1   +4+len
          [ len (u32, little-endian) ][ UTF-8 字节 ][ 0x00 ]
```

`print_str` 只收头部偏移 `h`，长度由 VM 自己读——因此**脚本无法让宿主读到越界内存**：
VM 在读取前用 `LinearMemory::in_bounds` 校验 `h + 4 + len + 1`，失败即 `E_RT_0402`。

### 2.2 `trap` 的用法

```cpp2
// 不写在脚本里（v0.1 没有暴露给语言层），但宿主/测试可直接调用：
// 期望"故意失败"的用例用它把错误码带出来。
```

### 2.3 为什么单独成模块

`lower`（编译期）产生调用、`interp`（运行期）实现调用。两边都必须用**同一份**名字与签名：

- 若把命名放进 `lower`，执行器就要依赖编译器；
- 若放进 `interp`，编译器就要依赖执行器。

`cupel.abi` 只依赖 `cupel.core` 与 `cupel.wasm:types`（用 `FuncType` 描述签名），
因此不构成依赖环（登记见 [docs/deviations.md](../deviations.md) 与 `tools/ci/check_deps.py`）。

### 2.4 宿主导入（`cpp.<mod>` 模块族）

`cupel` 是唯一由运行时实现的模块；**其余导入一律是宿主提供的**，模块名固定写成
`cpp.<mod>`（`<mod>` 就是宿主 `ModuleBuilder{reg, "<mod>"}` 的第一个实参）。

| 项 | 规则 |
|---|---|
| 模块名前缀 | 必须是 `cpp.`；否则编译期就报"未声明的标识符"，运行期报 `E_RT_0404` |
| 符号名 | 脚本侧写成 `<mod>::<名字>`，注册侧只写 `<名字>` |
| 支持的形状 | 自由函数（标量形参/返回值）、常量 |
| 同名重载 | 同一脚本名可注册多个**形参签名**，调用点按实参类型/个数在编译期选唯一一条；链接名是 `名字$(签名)`，脚本侧不可见 |
| 标量集合 | `bool` → i32（0/1）、`int` → i32、`long long` → i64、`double`/`float` → f64 |
| 常量 | 编译期折成 `i32_const`/`i64_const`/`f64_const`，**运行期不产生调用** |
| 缺注册 | `E_LINK_0500`（不是 `E_RT_04xx`：错在宿主侧，不在脚本） |

形状层在 `cupel.abi`（`HostSymbol` / `HostModuleDesc` / `HostSchema`），
实现层在 `cupel.interop`（`HostRegistry` / `ModuleBuilder`）。注册示例见
`../guide/10-host-interop.md` 与 `examples/host/host_demo.cpp`。

## 3. 已实现的常用内建（v0.1 → 现行）

v0.1 只有 `println`/`print`/`sqrt` 三个内建；现在常见的这些都已经能用：

| 能力 | 状态 | 证据 |
|---|---|---|
| `println` 的格式说明符 `(x:.2f)$` | ✅ | `FEAT-STR-FMT-001` |
| 字符串拼接 / 插值 | ✅ | `FEAT-STR-*`（见 stdlib-index） |
| `std::sqrt` | ✅ | 实测 `std::sqrt(4.0)` → 2 |
| `std::min` / `std::max` / `std::abs` | ✅ | 整数（select，操作数只求值一次）与浮点（f64.min/max/abs），FEAT-STD-139 |
| `std::vector` / `map` / `set` / `string` 成员 | ✅ | [stdlib-index.md](stdlib-index.md)（151 条 §8 能力） |
| `std::format`（`{}` 占位、浮点/布尔、`{{` 转义） | ✅ | `FEAT-STD-030/031/038` |

## 4. 明确不存在（写出来会报 `E_SEMA_0200 未声明的标识符`）

| 名字 | 状态 | 替代写法 |
|---|---|---|
| ~~`std::to_string`~~ | ✅ | `std::to_string(42)` → `"42"`（整数/浮点/布尔/字符串，FEAT-STD-138） |
| `std::exit` / `std::abort` | ❌ | `main` 的返回值 / `throw` / trap |

| `sin`/`cos`/`log` 等其余数学函数 | ❌ | 暂未映射 |


## 4. 相关文档

- 错误码：[errors.md](errors.md)
- 字节码与指令：[bytecode.md](bytecode.md)
- 字符串类型与内存布局：`../guide/03-types-and-values.md`
