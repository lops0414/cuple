# 08 · 容器与标准库

> 适用版本：v0.4　｜　对应设计章节：§8　｜　前置章节：03、04、06

## 1. 本章目标

- 用 `std::vector<T>` 做"一个变长数组"，并知道它的元素在哪、什么时候扩、越界会怎样。
- 用 `std::string` 的 `size` / `+` / `==`，并说清"内容不可变、拼接产生新串"这条口径。
- 分清**已交付的 stdlib 子集**与**还没交付的**（`set`、`map` 的非字符串键、值类型 `optional`），
  不照着 C++ 的记忆写。

## 2. 前置知识

- 需要先读：[03-types-and-values.md](03-types-and-values.md)（标量宽度）、
  [06-control-flow.md](06-control-flow.md)（`for xs do (v)` 的遍历形态）。
- 需要知道的 C++ 背景：熟悉 `std::vector` / `std::string` 的常用操作即可。
  cupel 的 stdlib 是 C++ 标准库的**子集 + 同名**，不是另一套设计。

## 3. 可运行示例

```cpp2 run
import std;

main: () -> int = {
    // 初始化列表一次定容；元素是标量，直接按值存取
    nums := std::vector<i64>{ 5, 3, 9, 1, 7 };
    std::println("初始 size = (nums.size())$");

    nums.push_back(2);                  // 尾插：满了就扩容（容量翻倍）
    std::println("push_back 后 size = (nums.size())$");

    // 比较器是无捕获 lambda：λ-lifting 成普通函数，零开销
    nums.sort(:(a: i64, b: i64) -> bool = { return a < b; });
    std::print("升序:");
    for nums do (v) { std::print("[(v)$]"); }
    std::println("");

    std::println("nums[0] = (nums[0])$ nums[5] = (nums[5])$");
    return 0;
}
```

<!-- output:
初始 size = 5
push_back 后 size = 6
升序:[1][2][3][5][7][9]
nums[0] = 1 nums[5] = 9
-->

`for nums do (v)` 的 `v` 是元素的**值拷贝**（标量元素），改它不影响容器；
要下标就写 `for 0 ..< nums.size() do (i)`。

## 4. 要点讲解

### 4.1 `vector` 的元素在宿主堆上，指针/长度/容量三字头

`std::vector<T>` 在脚本里是一个 **4 字节句柄**，指向宿主侧的一个三字头：
`{ptr, len, cap}`。元素本体在线性内存（宿主堆）上，按 `T` 的宽度紧排。

```cpp2 run
import std;

main: () -> int = {
    v := std::vector<i64>{ 10, 20, 30 };
    std::println("size = (v.size())$");

    // 尾部追加：容量不够时整块搬走，句柄本身不变（脚本看不到这层）
    sum: i64 = 0;
    for 0 ..< 3 do (i) {
        v.push_back(v[i] * 2);
    }
    for v do (x) {
        sum += x;
    }
    std::println("size = (v.size())$ sum = (sum)$");
    return 0;
}
```

<!-- output:
size = 3
size = 6 sum = 180
-->

三个直接后果：

1. **元素是标量时没有额外开销**：`vector<i64>` 就是一串 8 字节整数，不存在"装箱"。
2. **`push_back` 可能触发扩容搬移**，所以**不要**在循环里持有"元素地址"——
   指针会在扩容后失效。
3. **容器整体拷贝与元素插入都是深拷贝**（§22.11）。`w := v` / `w = v` 会新分配一份
   元素缓冲并逐层复制（嵌套容器递归克隆）；`w` 与 `v` 之后互不影响。元素是 `@managed`
   句柄时复制句柄（对象仍由 GC 管），不是复制对象。
   `push_back(x)` 同样按元素自身拷贝语义复制：元素是 `vector` / `pair` / 含容器成员的
   值类型时，新元素与 `x` 完全独立（源对象保持完整，不会"被搬空"）。资源类型元素
   （`unique_ptr`）只接受 `make_unique(...)` 临时对象——具名变量隐式转移是编译期错误。

> `vector<std::unique_ptr<T>>`（多态容器的惯用写法）已经可用，见
> [`examples/05_interfaces.cc2`](../../examples/05_interfaces.cc2)：元素是 4 字节句柄，
> 容器析构时逐个走虚析构。

### 4.2 越界是陷阱，不是异常

`v[i]` 在降级时插了一条边界检查：`i >= len` 就**打印一句人话再 trap**。
它**不会** `throw`，所以 `try`/`catch` 接不住：

```cpp2
// 这段会停下（不是 catch）
v := std::vector<i64>{ 1, 2, 3 };
std::println("(v[9])$");
```

实际输出：

```text
vector 下标越界：越界即陷阱（§4.4.8），请先判断 size()
cupel: 运行时错误 E_RT_0400：执行到 unreachable
```

这不是"标准库实现偷懒"，是刻意的：越界访问意味着**程序逻辑已经错了**，把它变成可捕获的
异常，等于鼓励"catch 一下继续跑"，那是把 bug 藏起来。要安全就写
`if i < v.size() { ... }`。

### 4.3 `string`：内容不可变，拼接产生新串

`std::string` 的接口目前很小，但都是"值"语义——`+` 产生一个新串，不修改两侧：

```cpp2 run
import std;

greet: (name: std::string) -> std::string = {
    return "hello, " + name;
}

main: () -> int = {
    s: std::string = "cupel";
    std::println("size = (s.size())$");

    t := greet(s);
    std::println("t = (t)$");
    std::println("拼完 s 还是 (s)$  size = (s.size())$");

    if s == "cupel" { std::println("== 比内容，不比地址"); }
    return 0;
}
```

<!-- output:
size = 5
t = hello, cupel
拼完 s 还是 cupel  size = 5
== 比内容，不比地址
-->

已经交付的 `string` 表面：

| 成员/运算 | 语义 |
|---|---|
| `s.size()` / `s.length()` | 字节长度（UTF-8 下不等于"字数"）|
| `a + b` | 拼成一个新串 |
| `a == b` / `a != b` | 按**内容**比较 |
| `s as i64` | 解析成整数，失败走异常通道（见 [07 章](07-errors-and-safety.md)）|

> `s[0]` 下标、子串、查找**尚未交付**。要按字节处理就先转成别的形状，
> 或者把它当作不透明的标识串（大多数脚本里它本来就只用来拼消息）。

### 4.4 已经交付 vs 还没交付

说实话比让读者猜要好。当前 stdlib 子集（`examples/` 与 `feature_map.tsv` 是唯一事实来源）：

| 类别 | 已交付 | 未交付 |
|---|---|---|
| 数组 | `std::vector<T>`：`{...}` 初始化、`push_back`、`size`/`length`、`v[i]`、`sort(cmp)`、`resize(n)`（只截断）| `pop_back` / `insert` / `erase` / 迭代器 |
| 字符串 | `std::string`：`size`、`+`、`==`/`!=`/`< <= > >=`、`as i64`、`split_whitespace()` | 下标、子串、`find` |
| 键值 | `std::map<K, 标量>`：键支持 `std::string` / 各整数 / `f64` / `bool`（f64 按格式化文本、bool 按 0/1 文本作键，2026-11-26 起不再静默塌键，FEAT-STD-145/146）；`m[k] += v`、`size`、`for m do (kv)`；`std::pair<A, B>`（first/second）| `std::map` 用户类型键、`std::set` |
| 可选值 | `std::optional<T>`（**T 限 `@managed`**：4 字节句柄，0 = 空，可与 T 互赋）| `optional<i64>` 等值类型（需要 flag+载荷布局）|
| 文件 | `std::fs::File`：`open` / `write` / `close` / `is_open` / `read_all` | 逐行读、seek |
| 同步/线程 | `std::mutex` / `scoped_lock` / `unique_lock` / `condition_variable` / `std::atomic<T>` / `thread::spawn` | 见 [09 章](09-concurrency.md) |
| 网络 | `std::net_hostname()`、`std::net_resolve(host)`（DNS）、`std::net_tcp_listen` / `connect` / `accept` / `send` / `recv` / `port` / `close`、`std::net_poll(fds, timeout_ms)` | UDP、TLS、`select` 语法糖 |
| 数值 | `std::sqrt` | 其余数学函数 |

写没交付的名字会得到 `E_SEMA_0200 未声明的标识符`；`std::optional<i64>` 能过泛型解析，
但会在 sema 报"只支持 @managed"。**都不是"忘了 import"**。

### 4.5 网络：TCP + DNS（v0.5 新增）

网络映射是**阻塞式**的：`connect` / `accept` / `send` / `recv` 在宿主线程上同步完成，
返回后脚本继续（与 `std::fs` 的阻塞模型一致）。句柄是 1 起的整数，`0` 表示无效。

| 调用 | 签名 | 说明 |
|---|---|---|
| `std::net_resolve(host)` | `(string) -> std::vector<std::string>` | DNS 解析；IPv4/IPv6 地址串，去重 |
| `std::net_tcp_listen(host, port)` | `(string, i64) -> i64` | 监听；`port = 0` 由系统选随机端口，用 `net_tcp_port` 查回 |
| `std::net_tcp_port(fd)` | `(i64) -> i64` | `getsockname` 的实际端口（监听/连接都可用）|
| `std::net_tcp_connect(host, port)` | `(string, i64) -> i64` | 连接；失败返回 `-1` |
| `std::net_tcp_accept(fd)` | `(i64) -> i64` | 接受一个连接；失败返回 `-1` |
| `std::net_tcp_send(fd, text)` | `(i64, string) -> i64` | 发送整串；返回字节数，失败 `-1` |
| `std::net_tcp_recv(fd, max)` | `(i64, i64) -> string` | 最多读 `max` 字节；对端关闭或失败返回空串 |
| `std::net_tcp_close(fd)` | `(i64) -> bool` | 关闭；无效句柄返回 `false` |
| `std::net_poll(fds, timeout_ms)` | `(vector<i64>, i64) -> vector<i64>` | 多 fd 就绪等待；返回可读/可写的 fd（`timeout_ms` 为 0 时立即返回）|

回环最小形态（`listen(0)` + `port` 查端口，测试不占固定端口）：

```cpp2
srv := std::net_tcp_listen("127.0.0.1", 0);
port := std::net_tcp_port(srv);
cli := std::net_tcp_connect("127.0.0.1", port);
peer := std::net_tcp_accept(srv);
std::net_tcp_send(cli, "ping");
msg := std::net_tcp_recv(peer, 16);
```

错误不静默：无效句柄的 `send` 返回 `-1`、`recv` 返回空串、`close` 返回 `false`，
不会 trap，也不会假装成功。

### 4.6 `map` 计数：`m[k] += 1` 的语义

`std::map<K,V>` 是宿主侧有序表（4 字节句柄）：`m[k] += v` 对缺失键先插 0 再加；
`for m do (kv)` 按**键序**产出 `std::pair<K,V>` 的值快照（改 kv 不改表）。

```cpp2 run
import std;

main: () -> int = {
    counts := std::map<std::string, i64>();
    k := "the";
    counts[k] += 2;
    counts["fox"] += 1;
    std::println("size=(counts.size())$ the=(counts[k])$");
    for counts do (kv) {
        std::println("(kv.first)$=(kv.second)$");
    }
    return 0;
}
```

<!-- output:
size=2 the=2
fox=1
the=2
-->

### 4.7 `std::format`、`println` 与插值的格式控制

三个入口都支持格式说明符，但**覆盖面不同**：

| 入口 | 支持 |
|---|---|
| `std::println("{:x}", v)` / `print` | 整数进制 `x`/`b`/`o`、浮点精度 `:.Nf`、**宽度/对齐** `{:5d}`/`{:<5d}`/`{:^5d}`（`FEAT-STD-141/142`）|
| `std::format("{:x}", v)` | 整数进制、宽度/对齐 `{:5d}`（`(FEAT-STD-140)`）|
| 插值 `(r:.2f)$` | 浮点精度 `:.Nf` |

```cpp2 run
import std;

main: () -> int = {
    std::println("hex={:x} bin={:b} oct={:o}", 255, 255, 255);
    std::println("fixed={:.2f} plain={}", 2.5, 7);
    a := std::format("{:5d}", 42);
    std::println("pad=[(a)$]");
    r := 2.5;
    std::println("interp=(r:.2f)$");
    return 0;
}
```

<!-- output:
hex=ff bin=11111111 oct=377
fixed=2.50 plain=7
pad=[   42]
interp=2.50
-->

`{{` / `}}` 仍按字面量花括号输出；不支持的说明符按普通值打印（不会丢实参）。

数字与字符串互转：`std::to_string(x)`（数字/布尔/字符串 → string）、`std::to_i64(s)`
（string → i64，支持正负号）与 `std::to_f64(s)`（string → f64，支持小数与科学计数法）；解析失败是运行时陷阱。
## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SEMA_0201`：optional 只支持 @managed | 写了 `std::optional<i64>` | 值类型 optional 需要 flag+载荷布局，等 §8 |
| 越界后进程直接停 | `v[i]` 越界 = trap（§4.4.8） | 先 `if i < v.size()`；或改用 `for xs do (v)` |
| `push_back` 之后原来的元素值"变了" | 扩容把元素搬到新位置，旧地址失效 | 不要在扩容前后持有元素地址；先 `reserve` 不提供，就避免"边遍历边 push" |
| 容器深拷贝暂不支持的元素类型 | 元素是"内含 vector 的值类型"（按位拷贝会共享内层缓冲）| 用 `@managed` 元素，或先拆成标量/嵌套容器 |
| `s.size()` 与"字数"不等 | 它是 UTF-8 **字节**长度 | 中文/emoji 按字节算；要字数得自己按码位统计 |
| `s[0]` 编译不过 | `string` 下标未交付 | 见 §4.4 表 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 容器元素存放 | 默认堆上（`new`/allocator） | 宿主堆 + 4 字节句柄；脚本看不到 allocator | 脚本不该管分配策略；句柄让"传容器"变成传一个整数 |
| 越界 | `operator[]` 未定义行为，`at()` 抛异常 | 一律 trap（带消息） | 越界是逻辑错误；给它一条可 grep 的诊断，不给"恢复"的错觉 |
| 迭代器 | 有，且是泛型算法的核心 | 暂不提供，用 `for xs do (v)` 与下标 | 迭代器需要泛型 + 所有权规则，先不引入 |
| `string` | 可变、可下标、可原地 `+=` | 目前是**不可变值**（`+` 产生新串） | 不可变串让"共享"没有生命期问题；可变形态随 §8 的引用计数批次 |
| stdlib 范围 | 巨大 | **明确列出的子集**（上面的表） | 文档承诺必须与实现一致，否则读者按记忆写必然报错 |
| 未交付的容器 | `set`、非字符串键的 `map`、值类型 `optional` | 没有 | 用 `vector` + 排序过渡，不假装有 |

## 7. 延伸阅读

- 示例：[`examples/06_containers.cc2`](../../examples/06_containers.cc2)（vector + sort + 契约）、
  [`examples/05_interfaces.cc2`](../../examples/05_interfaces.cc2)（`vector<unique_ptr<T>>`）
- 错误码：[../reference/errors.md](../reference/errors.md)（`E_RT_0400` 越界 / `E_SEMA_0200` 未声明）
- 下一章：[09-concurrency.md](09-concurrency.md)
- 相关设计章节：§8（stdlib）、§4.4.8（越界即陷阱）
