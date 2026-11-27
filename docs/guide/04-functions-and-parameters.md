# 04 · 函数与参数

> 适用版本：v0.1　｜　对应设计章节：§2.1、§2.2　｜　前置章节：02、03

## 1. 本章目标

- 写出带参数、带返回值的函数，并知道 `-> void` 什么时候可以省。
- 说清 v0.20 **实际支持**的传参语义（默认 `copy`、`in`、`move`、用户类型的 `inout`），以及 `out`/标量 `inout` 为什么仍被拒绝。
- 能用递归、局部函数和"块尾即返回"组织代码，而不是靠层层中间变量。

## 2. 前置知识

- 需要先读：[02-basic-syntax.md](02-basic-syntax.md)（`:=` 与块有值）、[03-types-and-values.md](03-types-and-values.md)（类型名）。
- 需要知道的 C++ 背景：函数原型、按值传参、递归；**不需要**模板与重载（v0.1 都没有）。

## 3. 可运行示例

```cpp2 run
gcd: (a: int, b: int) -> int = {
    if b == 0 { a; } else { gcd(b, a % b); }
}

describe: (n: int, who: string) -> void = {
    std::println("{} -> {}", who, n);
}

main: () -> int = {
    square: (x: int) -> int = { x * x; };
    std::println("gcd(48, 18) = {}", gcd(48, 18));
    describe(square(7), "square(7)");
    return 0;
}
```

**预期输出**：

```text
gcd(48, 18) = 6
square(7) -> 49
```

四个关键点，逐条对应上面的代码：

- `gcd: (a: int, b: int) -> int = { ... }`——**名字在左、类型在右**，`->` 后面是返回类型。
- `if b == 0 { a; } else { gcd(b, a % b); }`——`if` 是表达式，两支的块尾值就是返回值，
  于是 `gcd` 全程没有出现 `return`。
- `describe(...) -> void`——无返回值就写 `-> void`（也可以整段省略，见 §4.3）。
- `square` 定义在 `main` 的函数体里：**局部函数**，作用域仅限该块。

## 4. 要点讲解

### 4.1 函数声明的形状

```
name: (参数表) -> 返回类型 = { 函数体 }
```

| 组成 | 写法 | 备注 |
|---|---|---|
| 参数 | `a: int` / `a: int, b: string` | 每个参数**必须**写类型（没有"省略类型"的坑）|
| 返回类型 | `-> int` / `-> void` | 省略 `-> T` 等价于 `-> void` |
| 函数体 | `= { ... }` / `= unsafe { ... }` | v0.1 不支持"只声明不定义"（`f: () -> int;` 报 `E_LOW_0300`）|

函数签名里的类型必须是内建标量、`string` 或已声明的 `type`；泛型见 §2.9
（`<T: type>`、省略参数类型、`-> _` 与泛型类型单态化）。

### 4.2 返回值：块尾就是 return

一个非 `void` 函数的函数体，其**最后一条表达式语句的值**即为返回值：

```cpp2 run
double_it: (n: int) -> int = {
    n * 2;
}

abs_i: (n: int) -> int = {
    if n < 0 { -n; } else { n; }
}

main: () -> int = {
    std::println("{} {} {}", double_it(21), abs_i(-5), abs_i(5));
    return 0;
}
```

**预期输出**：

```text
42 5 5
```

也可以显式 `return`——两种风格都合法，但**同一路径上不要既写 `return` 又留块尾值**：
一旦命中 `return`，后面的语句就是不可达代码。

> 漏写块尾值时，报 `E_SEMA_0208 函数 'f' 缺少返回值`，位置指向函数声明，
> 因为"哪一个路径缺值"在语法层看不出来，报在函数级别更好定位。

### 4.3 `void` 的两种写法

```cpp2 run
log_line: (msg: string) -> void = {
    std::println("[log] {}", msg);
}

log_short: (msg: string) = {
    std::println("[log] {}", msg);
}

main: () = {
    log_line("full");
    log_short("short");
}
```

**预期输出**：

```text
[log] full
[log] short
```

`-> void` 与省略 `-> T` 完全等价。注意反例：`void` 函数的**调用结果不能当值**——

```cpp2
f: () = { }
main: () -> int = {
    x := f();      // 错：E_SEMA_0201 'x' 缺少类型且无法从初始化器推导
    return 0;
}
```

### 4.4 传参修饰符：v0.20 默认 `copy`

cpp2 的传参修饰符全集是 `in / inout / move / out / forward / copy`，另有后缀糖
`T'`（in）、`T&`（inout）、`T&&`（move）。**v0.20 裁决：省略修饰符 = `copy`**
（偏离 cpp2 默认 `in`）：

| 修饰符 | 状态 | 行为 |
|---|---|---|
| `copy` / 省略 | ✅ 默认 | **独立副本**：用户值类型优先调用用户拷贝构造（`operator=(out this, that)`），否则逐成员深拷贝；`vector`/`pair` 递归、`map`/`set` 克隆新表，标量按值；调用者对象不被写穿 |
| `in`（`T'`）| ✅ | 只读快照：标量按值，用户类型按地址传入且不可写 |
| `move`（`T&&`）| ✅ | 所有权转移：被调帧接管对象并在出口析构；`unique_ptr` 等资源类型只能这样传 |
| `inout`（`T&`）| ✅ 用户类型 / ❌ 标量 `E_LOW_0300` | 借地址写回；标量写回需要多值返回，尚未交付 |
| `out` | ❌ `E_LOW_0300` | 纯输出参数未交付，用返回值替代 |
| `forward`（显式关键字）| ❌ `E_LOW_0300` | 省略类型的 `(x)` 已是 forward（按实参单态化）；显式关键字尚未交付 |

```cpp2 run
bump: (in x: int) -> int = {
    x + 1;
}

main: () -> int = {
    n := 41;
    m := bump(n);
    std::println("n={} m={}", n, m);
    return 0;
}
```

**预期输出**：

```text
n=41 m=42
```

`n` 没有被函数改动（`in` 是值语义），要拿到新值就用返回值。

默认 `copy` 对容器也是**整体深拷贝**（§22.11）：被调方拿到独立缓冲，改它不会写穿调用者。

```cpp2 run
import std;

touch: (xs: std::vector<i64>) = {
    xs.push_back(99);
    std::println("inside={}", xs.size());
}

main: () -> int = {
    xs := std::vector<i64>{1, 2, 3};
    touch(xs);
    std::println("outside={}", xs.size());
    return 0;
}
```

**预期输出**：

```text
inside=4
outside=3
```

> **为什么宁可直接报错，而不是"暂时当 `in` 用"？**
> 因为 `inout` 一旦被静默接受，写 `bump(n)` 之后 `n` 不变，程序会呈现为
> "调用成功、结果悄悄丢失"。这类缺陷比编译失败难查一个数量级（见 [docs/deviations.md](../deviations.md)）。

被拒绝时的诊断长这样：

```
f: (out n: int) -> void = { n = 1; }
   ^
E_LOW_0300: out 参数在 v0.1 子集中尚未实现（用返回值替代）
```

### 4.5 递归与前向引用

同名函数可以在**定义之前**被调用：语义分析先收集全部顶层签名，再逐个检查函数体。

```cpp2 run
main: () -> int = {
    std::println("fib(20) = {}", fib(20));
    return 0;
}

fib: (n: int) -> int = {
    if n < 2 { n; } else { fib(n - 1) + fib(n - 2); }
}
```

**预期输出**：

```text
fib(20) = 6765
```

递归深度受 VM 调用栈限制，超限时报 `E_RT_0403`（而不是宿主栈溢出崩溃）。

### 4.6 局部函数

函数体里可以再定义函数，它只能被当前块（及其嵌套块）调用：

```cpp2 run
main: () -> int = {
    clamp: (v: int, lo: int, hi: int) -> int = {
        if v < lo { lo; } else if v > hi { hi; } else { v; }
    };
    std::println("{} {}", clamp(120, 0, 99), clamp(-5, 0, 99));
    return 0;
}
```

**预期输出**：

```text
99 0
```

局部函数同样支持递归，且**不捕获**外层变量（无闭包）：需要外部数据就通过参数传。

### 4.7 `main` 的约定

| 规则 | 说明 |
|---|---|
| 返回类型 | 只能是 `int` 或 `void`，否则 `E_SEMA_0209` |
| 参数 | **不允许**（`main: (argc: int)` 报 `E_SEMA_0209`）|
| 入口名 | `main` 同时被导出为 `_start` 与 `main`，宿主可按名调用 |
| 退出码 | 返回的 `int` 进程退出码；`main: () -> int = { 3; }` 的退出码就是 3 |

### 4.9 函数类型与函数值

函数类型写成 `(参数类型) -> 返回类型`。函数名可以直接当值用（值就是 funcref 表的槽号），
赋给变量或传给形参后可以间接调用：

```cpp2 run
import std;

dbl: (x: i64) -> i64 = { return x * 2; }
add3: (x: i64) -> i64 = { return x + 3; }

apply: (f: (i64) -> i64, x: i64) -> i64 = { return f(x); }

main: () -> int = {
    std::println("(apply(dbl, 21))$ (apply(add3, 39))$");
    g := dbl;
    std::println("(g(5))$");
    return 0;
}
```

**预期输出**：

```text
42 42
10
```

要点：

- 函数值占 **4 字节**（funcref 表槽号，`i32`），调用走 `call_indirect`（表 1）；
- 表 0 留给虚派发的 vtable，两套派发互不干扰；
- `g := dbl` 不需要写类型——编译器按 `dbl` 的声明推断出 `(i64) -> i64`；
- **捕获闭包还不支持**（内联 lambda 只能是无捕获的，会被提升成独立函数）；
  `() -> ((i64) -> i64)` 这种嵌套函数类型返回值自 v0.20+ 起**已支持**（分组函数类型，FEAT-FNVAL-004）。
## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SEMA_0202 'f' 需要 1 个实参，实际 2` | 实参个数与形参表不符 | 补/删实参，或改形参表 |
| `E_SEMA_0200 未声明的标识符 'z'` | 调用了不存在的函数或变量 | 检查拼写；顶层函数可前向引用，局部函数不行 |
| `E_SEMA_0203 'x' 不是函数` | 对变量加了 `()` | 去掉括号，或确认名字 |
| `E_SEMA_0201 'x' 缺少类型且无法从初始化器推导` | 用 `:=` 接 `void` 函数的调用结果 | 改 `x: T = ...` 或不用返回值 |
| `E_SEMA_0208 函数 'f' 缺少返回值` | 非 `void` 函数的块尾不是值 | 补 `return`，或让块尾成为值 |
| `E_SEMA_0209 main 的返回类型必须是 int（或 void）` | `main` 写了别的返回类型 | 改成 `int` / `void` |
| `E_LOW_0300 inout 写回语义在 v0.1 子集中尚未实现` | 对标量用了 `inout` | 改用用户类型，或 `copy` + 返回值 |
| `E_LOW_0300 copy 参数不能是 move-only 类型` | 把 `unique_ptr`/锁守卫写成了默认 `copy` | 改 `move`（转移所有权）或 `T'`（只读借用）|
| `E_LOW_0300 v0.1 不支持只声明不定义的函数` | 写了 `f: () -> int;` | 补函数体 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 声明形状 | `int f(int a)` | `f: (a: int) -> int = { ... }` | Cpp2：类型右置、声明即定义 |
| 参数类型 | 可省（默认 `int`，已废弃） | **必须写** | 消除隐式类型 |
| 传参语义 | 值/引用/指针三套 | 默认 `copy`（深拷贝）、`in` 只读、`move` 转移、`inout` 只给用户类型 | 引用只保留"可验证"的 `inout` 形态；容器拷贝定死为深拷贝 |
| 重载 | 支持 | **不支持**（同名即重复声明 `E_SEMA_0204`）| 泛型与重载一起在后续里程碑设计 |
| 函数值 / lambda | 支持 | **不支持**（`g := (x: int) -> int = {...}` 是局部函数，不是值）| 闭包与 GC 一起设计（§12）|
| 默认参数 | 支持 | 不支持 | 少一条"签名比对"规则 |
| 返回 | `return` 必需 | 块尾值即可 | 表达式导向 |

## 7. 延伸阅读

- 语法全文：[../reference/grammar.md](../reference/grammar.md)（`function-def` 产生式与 parser 函数一一对应）
- 类型与字面量：[03-types-and-values.md](03-types-and-values.md)
- 控制流：[06-control-flow.md](06-control-flow.md)
- 错误与安全：[07-errors-and-safety.md](07-errors-and-safety.md)
- 传参语义偏差登记：[docs/deviations.md](../deviations.md)
