# 07 · 错误与安全

> 适用版本：v0.2　｜　对应设计章节：§10 §23.5　｜　前置章节：03、06

## 1. 本章目标

- 说清 cupel 的**四条错误通道**各自负责什么，以及一条失败该走哪一条。
- 用 `std::expected<T, E>` 表达"预期内的失败"，并知道它和异常的边界。
- 解释为什么 **trap 不能被 `catch` 捕获**，以及 `unsafe` 块圈住的到底是什么。

## 2. 前置知识

- 需要先读：[06-control-flow.md](06-control-flow.md)（`if` 表达式与 `pre`/`post` 契约）、
  [05-classes-and-objects.md](05-classes-and-objects.md)（抛一个用户类型需要什么）。
- 需要知道的 C++ 背景：熟悉 `try`/`catch`、`std::optional`/`std::expected` 即可。
  cupel 的 `throw` **必须带括号**（`throw(x)`），裸 `throw x;` 是语法错误。

## 3. 可运行示例

```cpp2 run
import std;

// 预期内的失败：调用方必须面对它，但它是"正常返回值"，不是事故
read_port: (scheme: std::string) -> std::expected<i64, std::string> = {
    if scheme == "http" { return 80; }
    if scheme == "https" { return 443; }
    return std::unexpected("unknown scheme: " + scheme);
}

main: () -> int = {
    ok := read_port("http");
    if ok.has_value() {
        std::println("port = (ok.value())$");
    }

    bad := read_port("gopher");
    if bad.has_value() {
        std::println("unreachable");
    } else {
        std::println("error: (bad.error())$");
    }
    return 0;
}
```

**预期输出**：

```text
port = 80
error: unknown scheme: gopher
```

`std::expected` 是**值**：不抛、不跳、不付异常代价，`has_value()` 之后才允许取
`value()` 或 `error()`。这条通道的存在，让"参数不合法"这类高频、可预期的失败不必用异常表达。

## 4. 要点讲解

### 4.1 四条通道，一条判据

| 通道 | 表达 | 典型场景 | 代价 | 能否被上层忽略 |
|---|---|---|---|---|
| **返回值**（`expected` / `optional`） | `-> std::expected<T, E>` | 参数不合法、找不到记录、解析失败 | 一次分支判断 | 不能（`value()` 前必须判空）|
| **契约**（`pre`/`post`） | `pre(cond)` `post(r: cond)` | "调用方必须保证"与"我必须保证" | 一次布尔判断（可裁剪） | 不能——违反即 trap |
| **异常**（`throw`/`catch`） | `throw(x)` / `catch(e: T)` | 跨越多层的意外（不变量破坏、资源耗尽）| 展开时跑析构 | 可以（`catch(_)`）|
| **trap**（运行时错误） | 除零、越界、未捕获异常… | 程序已无法继续 | 立即停止 | **不可以**，也不该忽略 |

判据只有一句：**"这个失败是调用方该处理的，还是程序有 bug？"**

- 调用方该处理 → `expected`（高频）或 `throw`（跨层）。
- 程序有 bug → 契约或 trap，让它当场死。

### 4.2 异常：`throw(x)` 与 `catch(e: T)`

```cpp2 run
import std;

// 载荷类型要与 catch 的类型一致：整数默认字面量是 i32，
// 想抛 i64 就得先落到 i64 的变量里（这是最容易踩的一个坑）
check_limit: (n: i64) -> i64 = {
    if n > 3 {
        v: i64 = n;
        throw(v);
    }
    return n;
}

main: () -> int = {
    try {
        std::println("ok = (check_limit(2))$");
        w := check_limit(9);
        std::println("unreachable: (w)$");
    }
    catch(e: i64) {
        std::println("caught i64: (e)$");
    }
    std::println("after catch, program continues");
    return 0;
}
```

**预期输出**：

```text
ok = 2
caught i64: 9
after catch, program continues
```

`catch` 按**书写顺序**匹配第一个类型可转换的分支，最后可以用 `catch(_)` 兜底。
展开经过的每一层作用域都会按 LIFO 跑完析构（见
[11 章](11-ownership-and-raii.md) 与 [`examples/03_exceptions.cc2`](../../examples/03_exceptions.cc2)），
所以异常不会让 RAII 漏掉一次销毁。

> `rethrow()` 是**函数**而不是语法（cppfront 禁止裸 `throw;`）。它保留原始异常对象与
> 栈回溯，不产生拷贝——适合"记一笔日志再往上抛"。

### 4.3 契约违反是 trap，不是异常

```cpp2 run
import std;

// 前置条件：调用方必须保证 lo <= hi。违反它 = 程序有 bug。
clip: (v: i64, lo: i64, hi: i64)
    pre(lo <= hi)
    post(r: lo <= r && r <= hi)
    -> i64 =
{
    if v < lo { return lo; }
    if v > hi { return hi; }
    return v;
}

main: () -> int = {
    std::println("clip(99, 0, 10) = (clip(99, 0, 10))$");
    return 0;
}
```

**预期输出**：

```text
clip(99, 0, 10) = 10
```

写成 `clip(1, 10, 0)` 就会打印 `contract pre violated: clip` 并**停止**——
它不会 `throw`，所以外面套 `try` 也接不住。这是刻意的：**bug 不该被 `catch` 掉继续跑**。

### 4.4 trap 不可捕获

运行时错误（除零、线性内存越界、栈溢出、未捕获异常）都是 trap：进程停止，退出码非 0。
`try` 包起来也没用：

```cpp2
// 这段会以 E_RT_0401 停止，catch 分支永远进不去
main: () -> int = {
    try {
        n: i32 = 0;
        v := 1 / n;
        std::println("(v)$");
    }
    catch(e: i32) {                    // 接不住 trap
        std::println("caught (e)$");
    }
    return 0;
}
```

实际行为：

```text
cupel: 运行时错误 E_RT_0401：i32.div_s 除零
```

| 码 | 含义 |
|---|---|
| `E_RT_0400` | 通用 trap / 指令预算耗尽 / 未捕获的异常 |
| `E_RT_0401` | 整数除以零 |
| `E_RT_0402` | 线性内存越界 |
| `E_RT_0403` | 调用栈深度超限 |
| `E_RT_0404` | 导入无实现（运行时缺该导入）|
| `E_RT_0405` | 句柄 generation 过期 |

### 4.5 `unsafe` 圈住的是"解引用与取地址"

`unsafe { ... }` 是**语句位置**的块，语义分析只允许在块内做两件事：`&x`（取地址）与
`*p`（解引用）。块外做这两件事直接报 `E_SEMA_0206`：

```cpp2
peek: () -> i32 = {
    v: i32 = 1;
    p := &v;              // ✗ E_SEMA_0206 取地址只能在 unsafe 块内进行
    return 0;
}
```

它**不**是"关掉类型检查"的开关：块内仍然逐字按类型检查，只是把"这块代码我保证地址有效"
的责任显式交给你。

> **v0.1 现状**：`unsafe` 的**语法与边界检查**已就位（块形态、
> `E_SEMA_0206` 隔离、函数体可以写成 `= unsafe { ... }`），但**取地址/解引用的降级尚未交付**——
> 写 `&v` 会得到 `E_LOW_0300 该表达式在 v0.1 子集中尚未实现`。
> 也就是说现在能"证明"越界写法被挡住，还不能"合法地"用它。
> 登记见 [docs/deviations.md](../deviations.md)；`unsafe` 的完整形态随原始指针语义一起交付。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SYN_0100`：期望 `(` | 写了裸 `throw x;` | `throw(x);`——throw 在 cupel 里是**带括号**的表达式 |
| 抛了 i64 却进了 `catch(_)` | `throw(7)` 的字面量是 `i32`，与 `catch(e: i64)` 的 tag 不同 | 让载荷落到 `i64` 变量再抛，或把 catch 写成 `i32` |
| `E_SEMA_0206`：取地址/解引用只能在 unsafe 内 | 缺 `unsafe { }` | 加块；并确认这块地址真的有效（责任在你）|
| `E_LOW_0300`：该表达式在 v0.1 子集尚未实现 | `unsafe` 里的 `&`/`*` 还没降级 | 现在改用值语义表达（见 §4.5）|
| 契约违反后进程直接退出 | `pre`/`post` 违反 = trap，不是异常 | 想"可处理"就别写契约，改成返回 `expected` |
| `try` 接不住除零 | trap 不可捕获 | 在算之前判断（`if n == 0 { ... }`），或改用 `expected` |
| `value()` 返回垃圾/触发错误 | 没先判 `has_value()` | `expected` 必须先 `has_value()` 再取值 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| `throw` 写法 | `throw x;` | `throw(x);` | 与"函数式构造"统一；也堵住"裸 throw 重抛"的歧义 |
| 重抛 | `throw;` | `rethrow()` 函数 | 保留载荷身份、不产生拷贝（cppfront 本来就禁裸 `throw;`）|
| 契约 | `assert` 或 C++26 合约 | 内建 `pre`/`post`，编译进签名 | 前置条件是可读的接口文档，也是可执行的检查 |
| 契约违反 | `assert` 在 NDEBUG 下消失 | 违反即 trap（消息 + 停止） | "悄悄不检查"比"检查"更危险；裁剪策略留到 release 档统一决定 |
| `expected` | C++23 `std::expected` | 同名同形（`has_value`/`value`/`error`） | 有现成的正确形状，不必另发明一个 |
| `unsafe` | 无此概念（到处都能 `&`/`*`） | 必须写 `unsafe { }`，越界即 `E_SEMA_0206` | 让"不合法的安全假设"在代码里留痕，可被 review 与检索 |
| 未捕获异常 | `std::terminate` | 运行时错误 `E_RT_0400` + 退出码 1 | 容器/CI 里要的是一条可 grep 的诊断，不是一个 core |

## 7. 延伸阅读

- 错误码全集：[../reference/errors.md](../reference/errors.md)
- 异常细节（展开、析构、零成本）：[12-exceptions.md](12-exceptions.md)
- RAII 与"为什么销毁是确定的"：[11-ownership-and-raii.md](11-ownership-and-raii.md)
- 示例：[`examples/03_exceptions.cc2`](../../examples/03_exceptions.cc2)
- 相关设计章节：§10（错误模型）、§23.4（异常载荷）、§23.5（expected）
