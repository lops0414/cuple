# 06 · 控制流

> 适用版本：v0.2　｜　对应设计章节：§2.1 §12　｜　前置章节：02、03

## 1. 本章目标

- 写出 `if` / `while` / `for` 的三种循环形态，并知道它们的**落点**（`break`/`continue` 跳到哪）。
- 把 `if` 当**表达式**用，理解"块尾即值"这条规则。
- 用 `pre` / `post` 写契约，并知道契约违反时的表现（不是异常，是 trap）。

## 2. 前置知识

- 需要先读：[02-basic-syntax.md](02-basic-syntax.md)（`:=`、类型右置、块与表达式）、
  [03-types-and-values.md](03-types-and-values.md)（整型的宽度与溢出）。
- 需要知道的 C++ 背景：会写 `if`/`while`/`for` 即可。cupel 的循环写法与 C++ 的 range-for
  很像，但**没有** `do {} while`，也**没有**三断式 `for (init; cond; inc)`。

## 3. 可运行示例

```cpp2 run
import std;

// 块尾表达式就是返回值：不必写 return
classify: (n: i32) -> std::string = {
    if n % 15 == 0 { return "fizzbuzz"; }
    if n % 3 == 0 { return "fizz"; }
    if n % 5 == 0 { return "buzz"; }
    return "plain";
}

main: () -> int = {
    for 1 ..< 6 do (i) {
        std::println("(i)$ -> (classify(i))$");
    }
    return 0;
}
```

**预期输出**：

```text
1 -> plain
2 -> plain
3 -> fizz
4 -> plain
5 -> buzz
```

`for 1 ..< 6 do (i)` 是"半开区间"：`1,2,3,4,5`，不含 6。`(i)` 是循环变量声明，
**必须写括号**，因为它是"每轮绑定的名字"而不是 C++ 那种可以在体内随便改的下标。

## 4. 要点讲解

### 4.1 `if` 是表达式：块尾即值

`if` 后面必须跟块 `{ ... }`，块的**最后一个表达式**就是它的值。所以在需要"二选一的值"时
不必先声明再赋值：

```cpp2 run
import std;

grade: (score: i32) -> std::string = {
    return if score >= 90 { "A" } else { "B" };
}

main: () -> int = {
    n := 7;
    parity := if n % 2 == 0 { "even" } else { "odd" };
    std::println("parity = (parity)$ grade(95) = (grade(95))$");
    std::println("grade(60) = (grade(60))$");
    return 0;
}
```

**预期输出**：

```text
parity = odd grade(95) = A
grade(60) = B
```

`else if` 链也照常：

```cpp2 run
import std;

bucket: (n: i32) -> std::string = {
    if n < 0 { "negative" }
    else if n == 0 { "zero" }
    else { "positive" }
}

main: () -> int = {
    std::println("(bucket(-3))$ (bucket(0))$ (bucket(8))$");
    return 0;
}
```

**预期输出**：

```text
negative zero positive
```

> `bucket` 的体里三条都是尾表达式，最后一条的值就是函数返回值——不需要 `return`。
> 这是 cpp2 的"块值"规则：**块的值 = 最后一个表达式**。

### 4.2 `while` 没有 `do`

cupel 的 `while` 只有一种写法：`while 条件 { 体 }`。**不写 `do`**。

```cpp2 run
import std;

main: () -> int = {
    i := 0;
    sum := 0;
    while i < 5 {
        i += 1;
        if i == 3 { continue; }
        sum += i;
    }
    std::println("i = (i)$ sum = (sum)$");   // 1+2+4+5 = 12，跳过 3
    return 0;
}
```

**预期输出**：

```text
i = 5 sum = 12
```

写成 `while i < 5 do {` 会直接报 `E_SYN_0101 期望 '{'`——这是从其他语言迁过来最常见的一处笔误。
也没有 `loop { }` 或 `do { } while (cond)`；要"至少执行一次"就写成 `first: bool = true; while first || cond { ... }`
这种形态，或把第一次调用提到循环外。

### 4.3 `for` 的两种形态

| 形态 | 写法 | 语义 |
|---|---|---|
| 整数范围 | `for a ..< b do (i) { }` | 半开区间 `[a, b)`，`i` 是 `i32` 值拷贝 |
| 容器遍历 | `for xs do (v) { }` | 逐元素，`v` 是元素的值拷贝（用户类型元素是地址，见下）|
| 通道排空 | `for ch do (v) { }` | 收完即结束（[09 章](09-concurrency.md)）|

```cpp2 run
import std;

main: () -> int = {
    // 起点可以是字面量，也可以是单个标识符（不能是任意表达式）
    for 0 ..< 3 do (i) { std::print("[(i)$]"); }
    std::println("");

    lo := 5;
    for lo ..< 8 do (i) { std::print("[(i)$]"); }
    std::println("");

    nums := std::vector<i64>{ 4, 8, 15 };
    total: i64 = 0;
    for nums do (v) {
        total += v;
    }
    std::println("total = (total)$");
    return 0;
}
```

**预期输出**：

```text
[0][1][2]
[5][6][7]
total = 27
```

三点口径：

1. **区间是半开的**。要"含右端点"就写 `a ..< b + 1`——把意图写在算术里，而不是靠一个容易忘的 `..=`。
2. **起止各求值一次**。`for 0 ..< f() do (i)` 里 `f()` 只调用一次，循环里改 `i` 也不影响终点。
3. **`i` 是值拷贝**。改 `i` 不会改变循环次数；要"边遍历边改元素"就写成 `for xs do (v) { ... }`
   配合 `inout` 参数（或者按下标访问）。

### 4.4 `break` / `continue` 的落点

这是最容易出隐蔽 bug 的地方，所以把布局画出来：

```
block  ←──────────── break 的落点（exit block 出口）
  loop  ←─── 每轮从这开始
    条件不满足？── br_if → 跳出 block
    绑定循环变量 i
    block ←───── continue 的落点（cont block 出口）
      体
    end          ← continue 跳到这里
    i += 1       ← 所以 continue 之后自增仍然发生
    br loop
  end
end
```

`continue` **不是**跳回 `loop` 头——那样会跳过 `i += 1`，`for 0 ..< 6` 里一句 `continue`
就变成原地死循环。为了让 `continue` 落在自增之前，循环体外面额外套了一层 `block`。
（这条是实测出来的：`continue` 曾经真的死循环，回归用例见
`Tests/Unit/lang/loop_test.cpp`。）

```cpp2 run
import std;

main: () -> int = {
    for 0 ..< 10 do (i) {
        if i == 2 { continue; }
        if i == 5 { break; }
        std::print("[(i)$]");
    }
    std::println("done");
    return 0;
}
```

**预期输出**：

```text
[0][1][3][4]done
```

**没有带标签的 `break`**（`break outer;` 是语法错误）。要跳出多层循环，用标志位：

```cpp2 run
import std;

main: () -> int = {
    found: bool = false;
    for 0 ..< 4 do (i) {
        if found { continue; }
        for 0 ..< 4 do (j) {
            if i * j == 6 {
                std::println("first hit: (i)$ x (j)$");
                found = true;
            }
        }
    }
    return 0;
}
```

**预期输出**：

```text
first hit: 2 x 3
```

> 内层循环不会因为 `found` 立刻停下（它照样把 `j` 跑完），只是命中之后再遇到就不再打印。
> 这是"没有标签"的代价；真要提前退出内层，就在内层也写 `if found { break; }`。

### 4.5 `pre` / `post` 契约

契约写在**参数表之后、`-> 返回类型`之前**，`post` 用 `r:` 给返回值起个名字：

```cpp2 run
import std;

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
    std::println("clip(99) = (clip(99, 0, 10))$");
    std::println("clip(-5) = (clip(-5, 0, 10))$");
    return 0;
}
```

**预期输出**：

```text
clip(99) = 10
clip(-5) = 0
```

契约违反时的表现是**trap**（打印 `contract pre violated: clip` 之类的信息后停止），
不是 `throw`、也不是返回错误码。理由见 [07 章](07-errors-and-safety.md)：契约违反 = **程序有 bug**，
而 bug 不该被上层 `catch` 掉继续跑。

注意两点：

- **`pre` 可见形参，`post` 只能通过 `r:` 看返回值**，两者都是纯布尔表达式，不能有副作用。
- **异常退出不检查 `post`**：函数体里 `throw` 出去时，`post` 根本到不了。

### 4.6 尚未交付：`is` / `as` 的类型标签

`as` 目前支持**数值转换**（`x as i32`），`is` 的类型判定**还没实现**
（`feature_map.tsv` 里 `SYN-CTRL-004` 仍是 `pending`）。写 `if x is i32` 会得到
`E_SYN_0101 期望 '{'`——它被当成"`is` 前面少了个块"。

要多态分派，现在有两条可用路径：

1. `@interface` + 基类指针（虚分发），见 [05 章](05-classes-and-objects.md)；
2. 类型里放一个显式的 `kind: i32` 字段，用 `if` 链或 `switch` 风格分派。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SYN_0101`：期望 `'{'`，实际是 `do` | 写了 `while cond do {` | `while` 不带 `do`：改成 `while cond {` |
| `E_SYN_0101`：期望 `'{'`，实际是 `then`/`is` | 写了 `if c then x else y`，或 `if x is T` | `if` 只接块；`if` 表达式要写 `if c { a } else { b }` |
| `E_SYN_0101`：`for` 的范围表达式之后必须是 `do (i)` | 漏了 `do (i)`，或写成 `for i in 0..<n` | 固定形态是 `for 0 ..< n do (i) { }` |
| `E_SYN_0100`：期望类型，实际是 `for` | 想给循环加标签 `outer: for ...` | 不支持标签；用标志位跳出多层 |
| 循环体里改 `i` 却不生效 | `i` 是每轮绑定的**值拷贝** | 改 `i` 只影响本轮；要控制次数就改条件表达式里的变量 |
| 契约违反了却没看到错误 | `post` 在异常路径上不检查 | 契约不是错误处理通道；失败请走 [07 章](07-errors-and-safety.md) 的四种通道 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| `if` 的性质 | 语句（C++17 起有 `if constexpr`） | **表达式**，块尾即值 | 少一半"先声明再赋值"的样板 |
| `while` 写法 | `while (c) {}` / `do {} while (c)` | 只有 `while c {}`；没有 `do-while` | 至少执行一次的语义可以用一次显式首轮调用表达，不必占一个关键字 |
| 三断式 `for` | `for (init; cond; inc)` | 没有 | 它把"循环"和"手工维护的计数器"混在一起，是 bug 温床；用 `while` 或区间循环替代 |
| 区间循环 | C++20 ranges / `iota` | 内建 `for a ..< b do (i)` | 最常见的一类循环不该依赖库 |
| 循环变量 | 可写、可乱改 | 每轮**值拷贝**，改它不影响循环 | 避免"改下标导致跳过/重复"的经典 bug |
| `break` 标签 | `goto` 或标志位 | 只有标志位（同 C++ 的常见做法） | 显式标志比跳转标签好读，先不引入 |
| 契约 | `assert` / 合约提案（C++26） | 内建 `pre`/`post`，违反即 trap | 让"前置条件"成为签名的一部分，而不是注释 |
| `is` / `as` | `dynamic_cast` / `static_cast` | `as` 支持数值转换；`is` 未交付 | 见 4.6；不假装支持 |

## 7. 延伸阅读

- 示例：[`examples/06_containers.cc2`](../../examples/06_containers.cc2)（契约 + ranges 循环 + 无捕获 lambda）
- 下一章：[07-errors-and-safety.md](07-errors-and-safety.md)（四种错误通道与 trap 的边界）
- 相关：[05-classes-and-objects.md](05-classes-and-objects.md)（`@interface` 的多态分派）、
  [09-concurrency.md](09-concurrency.md)（`for ch do` 与 `select`）
- 相关设计章节：§2.1（语法）、§12（契约）
