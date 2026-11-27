# 12 · 异常

> 适用版本：v0.2　｜　对应设计章节：§23　｜　前置章节：07、11

## 1. 本章目标

- 写出 `throw(x)` / `catch(e: T)` / `rethrow()` 的完整一对，并知道 `catch` 的匹配顺序。
- 解释**展开（unwinding）**时每一层作用域做了什么，为什么 RAII 在异常下依然不漏。
- 说清"零成本"在 cupel 里具体指什么、代价又落在哪里，以及**什么不该用异常**。

## 2. 前置知识

- 需要先读：[07-errors-and-safety.md](07-errors-and-safety.md)（四条错误通道的分工）、
  [11-ownership-and-raii.md](11-ownership-and-raii.md)（销毁时机与顺序）。
- 需要知道的 C++ 背景：熟悉 `throw`/`catch`、栈展开时析构函数会被调用的规则即可。
  cupel 的差异只有三处：`throw` 必须带括号、没有裸 `throw;`（用 `rethrow()`）、
  `catch` 用 cpp2 的参数语法。

## 3. 可运行示例

```cpp2 run
import std;

// 异常载荷可以是任意可复制类型
Err: @value type = {
    what: std::string = "";
}

boom: () = {
    throw(Err{ .what = "boom" });
}

main: () -> int = {
    try {
        boom();
        std::println("unreachable");
    }
    catch(e: Err) {
        std::println("caught: (e.what)$");
    }
    std::println("program continues");
    return 0;
}
```

**预期输出**：

```text
caught: boom
program continues
```

`try` 块里 `boom()` 之后的代码不会执行；`catch` 拿到的是载荷的**一份拷贝**
（`e` 是本帧的对象），程序从 `catch` 之后继续。

## 4. 要点讲解

### 4.0 越界不能 `catch` —— 除非用 `--checked-bounds`（§23.5）

wasm trap（越界、除零、`unreachable`、间接调用签名不符）**不是脚本异常**，`catch` 接不住。
这是 1:1 复刻 wasm 的硬代价，必须在写代码前就知道：`v[i]` 越界会让进程以 trap 结束，
而不是跳到某个 `catch`。

需要**可恢复**的越界检查时，用调试插桩模式：

```bash
cupel --checked-bounds app.cc2
```

此时越界会抛 `std::error`（载荷是错误消息字符串），可以正常捕获：

```cpp2
try {
    x := v[5];
} catch(e: std::error) {
    std::println("越界: (e.message())$");
}
```

插桩会改变语义与性能收支，**只用于调试，不进入基准构建**；默认模式（无插桩）越界仍是 trap。

### 4.1 载荷要求：可复制、类型要写一致

载荷必须**可复制**（`@value` 类型天然满足）。而且 `catch` 的匹配按**类型**走，
所以抛的类型与接的类型必须对得上——最容易踩的是整数字面量：

```cpp2 run
import std;

// 字面量 7 是 i32；想抛 i64 就先落到 i64 变量里
check: (n: i64) -> i64 = {
    if n > 3 {
        v: i64 = n;
        throw(v);
    }
    return n;
}

main: () -> int = {
    try {
        std::println("ok = (check(2))$");
        w := check(9);
        std::println("unreachable (w)$");
    }
    catch(e: i64) {
        std::println("caught i64: (e)$");
    }
    return 0;
}
```

**预期输出**：

```text
ok = 2
caught i64: 9
```

如果把 `catch(e: i64)` 写成 `catch(e: i32)`，这个异常就**接不住**，会一路穿出入口函数，
变成运行时错误 `E_RT_0400 未捕获的异常（tag #N）`。

### 4.2 展开：每层作用域按 LIFO 跑完析构

这是 RAII 与异常能共存的关键。`throw` 之后，沿途每一层作用域的局部对象都按**逆序**销毁，
然后才进 `catch`：

```cpp2 run
import std;

Res: @value type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("  dtor (name)$"); }
}

Err: @value type = { code: i32 = 0; }

work: () = {
    a := Res("outer");
    b := Res("inner");
    throw(Err{ .code = 1 });
}

main: () -> int = {
    try {
        work();
    }
    catch(e: Err) {
        std::println("caught (e.code)$ after unwinding");
    }
    return 0;
}
```

**预期输出**：

```text
  dtor inner
  dtor outer
caught 1 after unwinding
```

`inner` 先于 `outer` 销毁（LIFO），并且**都在 `catch` 之前完成**——所以 `catch` 里看到的
世界已经是"资源都放掉了"的状态。这也意味着：**不要在析构函数里 `throw`**，
那会在展开过程中再抛一个异常（"双重异常"），运行时只能直接 trap。

同一条规则也管**写在 `try` 体里**的对象，哪怕 `throw` 和它们在同一函数、同一层括号内：

```cpp2 run
import std;

Res: @value type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("  dtor (name)$"); }
}

main: () -> int = {
    keep := Res("outer-scope");          // 不在 try 里：活到函数出口
    try {
        x := Res("in-try-1");
        y := Res("in-try-2");
        throw("boom");
    }
    catch(e: std::string) {
        std::println("caught (e)$");
    }
    std::println("after handler");
    return 0;
}
```

**预期输出**：

```text
  dtor in-try-2
  dtor in-try-1
caught boom
after handler
  dtor outer-scope
```

`x`/`y` 在进 `catch` 之前就没了，`keep` 一路活到函数返回。实现上这是 handler 入口的一次
**补偿销毁**：异常分支是 wasm 的 `br` 直达 handler，中间没有作用域出口可走，所以降级层
在每条 handler 的第一条指令处，把归属该 `try` 体的对象槽逆序销毁一遍（正常路径已经把
"存活"标志清零，补偿对它们是空操作，绝不会二次析构）。

顺带一提，`catch` 的绑定变量自己也是这个 handler 作用域的局部对象——`handler` 一结束就析构，
即使在循环里每轮重新绑定，也是**每轮各析构一次**。

### 4.3 `rethrow()`：记账后往上抛

裸 `throw;` 在 cppfront 里是语法错误（源码 `parse.h` 明文禁止），cupel 提供一个**函数**
`rethrow()` 代替：它保留原始异常对象与栈回溯，不产生拷贝。

```cpp2 run
import std;

Err: @value type = { what: std::string = ""; }

inner: () = { throw(Err{ .what = "boom" }); }

relay: () = {
    try {
        inner();
    }
    catch(e: Err) {
        std::println("relay logged: (e.what)$");   // 记一笔
        rethrow();                                  // 再往上抛同一个对象
    }
}

main: () -> int = {
    try {
        relay();
    }
    catch(e: Err) {
        std::println("main caught: (e.what)$");
    }
    return 0;
}
```

**预期输出**：

```text
relay logged: boom
main caught: boom
```

注意 `relay` 里 `rethrow()` 之后的代码不会执行，且 `relay` 自己没有 `catch` 到——它**转移**了。

### 4.4 匹配顺序与兜底

`catch` 分支按**书写顺序**匹配第一个"类型可转换"的分支，`catch(_)` 捕获任何异常：

```cpp2
try {
    risky();
}
catch(e: ParseError) { ... }   // 先匹配具体类型
catch(e: i64)        { ... }   // 再匹配整数载荷
catch(_)             { ... }   // 兜底：什么都接（通常只补一句日志）
```

`catch(_)` 是"最后一道网"，不应该成为主要通道——把全部失败都塞进 `catch(_)`，
等于把异常退化成 goto。

### 4.5 "零成本"指什么，代价在哪

| 方面 | cupel 的实现 |
|---|---|
| 不抛时 | 没有额外的分支或标志位；`try` 不产生任何常驻开销 |
| 抛出时 | 走 wasm exception-handling（`try_table` + `tag`，§23.4）：一层展开 = 跳转 + 该层析构 |
| 载荷 | 用户类型载荷**装箱到宿主堆**（4 字节 tag 参数 + 一份拷贝），标量载荷直接进 tag 参数 |
| 代价 | 载荷拷贝、装箱分配；`catch` 之前的析构顺序与正常出口一致（这条不是代价，是保证）|

所以"零成本"指**不抛出的路径不为异常付钱**，而不是"抛异常免费"。
高频、可预期的失败仍然应该走 `std::expected`（[07 章 4.1](07-errors-and-safety.md)）。

### 4.6 什么不该用异常

| 场景 | 为什么不用 |
|---|---|
| 参数不合法 | 调用方就在旁边，返回值/`expected` 更直接 |
| 契约违反（`pre`/`post`） | 那是 bug，该 trap 而不是给上层"恢复"的机会 |
| 析构函数里 | 展开中再抛 = 双重异常，运行时只能 trap |
| 逐元素循环里的"找不到" | 一次控制流异常比你想象的贵；用 `if`/`expected` |
| 跨线程/执行体边界 | 异常不穿越执行体（§6.3 的执行体是独立的）|

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SYN_0100`：期望 `(` | 写了裸 `throw x;` | `throw(x);` |
| `E_SYN_0100`：意外记号 `;` | 写了裸 `throw;` 想重抛 | 用 `rethrow()` |
| `E_RT_0400`：未捕获的异常（tag #N） | 载荷类型与 `catch` 不匹配，或没有 `catch` | 对齐类型；加 `catch(_)` 兜底 |
| 抛了 `i32` 却写在 `catch(e: i64)` 里 | 整数字面量默认 `i32` | 让载荷落到 `i64` 变量再抛 |
| 析构函数里抛 → 直接 trap | 展开中二次抛出 | 析构里不抛；失败只记日志或设标志 |
| `catch` 里没拿到期望的字段 | 接到的是更靠前的分支（按书写顺序） | 具体类型写在前面，`catch(_)` 放最后 |
| 异常之后对象"还在"但已失效 | `catch` 在本帧之外，被展开的对象已销毁 | 需要保留的状态放进 `catch` 之前的**外层**作用域 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| `throw` | `throw x;` | `throw(x);` | 与"构造/调用都用括号"统一；实现上便于区分"抛出"与"重抛" |
| 重抛 | `throw;` | `rethrow()` 函数 | 保留对象身份与回溯，且不引入一个只能出现在 catch 里的特殊语句 |
| 异常规格 | `noexcept` / 动态异常规格 | 无（不声明） | 展开路径与正常路径的析构一致，不需要额外的"可能抛"标注 |
| 实现层 | Itanium/MSVC 的 unwind 表 | wasm `try_table` + `tag` | 与"字节码 1:1 对齐 wasm"一致；宿主看到的是一次 EH 跳转 |
| 载荷存放 | 异常对象在运行时分配的缓冲区 | 用户类型装箱到宿主堆；标量直接在 tag 参数里 | tag 参数是标量车道，聚合只能靠一个地址 |
| `catch` 语法 | `catch (const T& e)` | `catch(e: T)` | cpp2 的参数语法：`名字: 类型`，且 `e` 是本帧的一份拷贝 |
| 未捕获异常 | `std::terminate` | `E_RT_0400` + 退出码 1 | CI 要一条能 grep 的诊断 |

## 7. 延伸阅读

- 示例：[`examples/03_exceptions.cc2`](../../examples/03_exceptions.cc2)（含 `rethrow()` 与展开析构计数）
- 错误通道全景：[07-errors-and-safety.md](07-errors-and-safety.md)
- 销毁规则：[11-ownership-and-raii.md](11-ownership-and-raii.md)
- 相关设计章节：§23（异常模型）、§23.4（wasm EH 的落地）
