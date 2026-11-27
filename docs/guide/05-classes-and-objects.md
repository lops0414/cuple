# 05 · 类与对象

> 适用版本：v0.2　｜　对应设计章节：§2.1 §4　｜　前置章节：03、04

## 1. 本章目标

- 用一个 `type` 定义带字段、成员函数与构造的对象，并说清它的内存布局。
- 写出 `operator=` 的三种形态（构造 / 赋值 / 析构），知道各自何时被调用。
- 区分 `@value`（值语义、无虚函数、无对象头）与 `@interface`（纯虚 + 虚析构）两种性格，
  并解释类默认**没有**虚函数、也**不**需要 GC。

## 2. 前置知识

- 需要先读：[03-types-and-values.md](03-types-and-values.md)（标量与内存布局）、
  [04-functions-and-parameters.md](04-functions-and-parameters.md)（`in`/`inout`/`move` 与参数修饰符）。
- 需要知道的 C++ 背景：会写 `struct`/`class`，知道构造与析构的调用时机即可。
  cupel 是 cppfront 的"类型右置 + `operator=` 统一"风格，看到了别慌，语义与 C++ 一一对应。

## 3. 可运行示例

```cpp2 run
import std;

Vec2: type = {
    x: f64 = 0.0;
    y: f64 = 0.0;

    // 构造函数：`out this` = "正在构造的这个对象"
    operator=: (out this, x_: f64, y_: f64) = {
        x = x_;
        y = y_;
    }

    // 成员函数必须显式声明 this（只读用 (this)，要改写自身用 (inout this)）
    norm_sq: (this) -> f64 = {
        return x * x + y * y;
    }

    scale: (inout this, k: f64) = {
        x *= k;
        y *= k;
    }
}

main: () -> int = {
    v := Vec2(3.0, 4.0);
    std::println("norm_sq = (v.norm_sq())$");

    v.scale(2.0);
    std::println("after scale: x = (v.x)$, y = (v.y)$");
    return 0;
}
```

**预期输出**：

```text
norm_sq = 25
after scale: x = 6, y = 8
```

三件事值得注意：`Vec2(3.0, 4.0)` 调到了那句 `operator=(out this, ...)`；
成员函数**必须写 `(this)`**（这是语法要求，不是可选的糖——漏写会得到 `E_LOW_0300 成员访问缺少 this`）；
`scale` 声明了 `inout this`，所以它能改 `v`。

## 4. 要点讲解

### 4.1 布局就是字段本身

`type` 定义的对象**没有对象头、没有类型标签、没有引用计数**，字段按声明顺序紧排。
`Vec2` 就是 16 字节（两个 `f64`），和 C++ 的 `struct Vec2 { double x, y; };` 逐位一致。

字段全都有默认值时，可以用**指定初始化**构造（与 C++20 的 designated initializer 同形）：

```cpp2 run
import std;

Pair: type = {
    a: i32 = 0;
    b: i32 = 0;
}

main: () -> int = {
    p := Pair{ .a = 7, .b = 9 };
    std::println("a = (p.a)$ b = (p.b)$");
    p.a = 11;
    std::println("after write: a = (p.a)$");
    return 0;
}
```

**预期输出**：

```text
a = 7 b = 9
after write: a = 11
```

布局可预测带来两个直接后果：**栈上分配**（`p` 就在当前帧里，不碰堆）与
**按值传递不需要深拷贝**（`in` 参数是逐位复制，编译器自己决定是否省掉）。

> `Pair{ .a = 7 }` 能过，`Pair(7)` 不能——后者要求你写一个 `operator=(out this, i32)`。
> 记住这条分界：**花括号 = 逐成员初始化（不需要构造函数）；圆括号 = 调用构造函数**。

### 4.2 `operator=` 的三种形态：构造、赋值、析构

cupel 与 cppfront 一样把构造/赋值/析构**统一叫 `operator=`**，靠 `this` 前面的修饰符区分：

| 形态 | 含义 | 何时调用 |
|---|---|---|
| `operator=: (out this, ...)` | 构造 | 创建对象、按值返回的接收处 |
| `operator=: (out this, that)` | 拷贝构造 | 用同类型对象初始化**新**对象 |
| `operator=: (inout this, that)` | 赋值 | 对**已存在**的对象写 `=` |
| `operator=: (move this)` | 析构 | 作用域结束、trap 展开 |

**没有 `~T()`，也没有 `T(...)`**——只有这一个名字。好处是"特殊函数"只有一处定义点，
不会出现"C++ 里写了析构却忘了拷贝构造"的半套语义。

```cpp2 run
import std;

ctor: i64 = 0;
dtor: i64 = 0;

Tracked: type = {
    id: i64 = 0;

    // 默认构造
    operator=: (out this) = {
        id = 0;
        ctor += 1;
    }

    // 带参构造
    operator=: (out this, n: i64) = {
        id = n;
        ctor += 1;
    }

    // 析构：`move this` 是"对象正在被销毁"的标记
    operator=: (move this) = {
        dtor += 1;
    }
}

main: () -> int = {
    {
        a := Tracked(1);
        b := Tracked(2);
        std::println("inside scope: ctor = (ctor)$ dtor = (dtor)$");
    }
    std::println("after scope:  ctor = (ctor)$ dtor = (dtor)$");
    return 0;
}
```

**预期输出**：

```text
inside scope: ctor = 2 dtor = 0
after scope:  ctor = 2 dtor = 2
```

析构在**作用域出口**发生，没有"等 GC 来收"这回事——这就是 [11 章](11-ownership-and-raii.md)
说的"RAII 是唯一销毁机制"。

> 手写**拷贝**逻辑时，cpp2 的 memberwise 规则要求 body 以「成员 = 成员的序列」开头，
> 编译器据此判定"这是逐成员拷贝"而不是手工赋值。见
> [`examples/04_value_types.cc2`](../../examples/04_value_types.cc2) 里的四个 `operator=`。

### 4.3 `@value`：让编译器把那几个特殊函数写出来

`@value` 是元函数（编译期展开，运行时不可见）。标了它，编译器生成默认构造、拷贝构造、
拷贝赋值、`<=>`，并保证**公有析构、无虚函数**——因此对象可以按值比较、可以进容器：

```cpp2 run
import std;

Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
}

main: () -> int = {
    a := Vec2{ .x = 1.0, .y = 2.0 };
    b := Vec2{ .x = 1.0, .y = 2.0 };
    c := Vec2{ .x = 9.0, .y = 9.0 };

    // @value 生成的 <=> 让比较直接可用
    if a == b { std::println("a == b"); }
    if a < c { std::println("a < c"); }
    return 0;
}
```

**预期输出**：

```text
a == b
a < c
```

> `@value` 的约束是**硬性**的：类型里出现虚函数，或手写析构破坏"无虚"要求，语义阶段即报错。
> 这条约束换来的是"值语义没有被偷偷破坏"。

### 4.4 继承：只有接口可以当基类

v0.1 的继承是**面向接口**的：基类必须是 `@interface`（纯虚集合），语法上写成名为 `this` 的成员：

```cpp2 run
import std;

Shape: @interface type = {
    name: (this) -> std::string;
    area: (this) -> f64;
}

Square: type = {
    this: Shape = ();              // 基类子对象：用 Shape 的"默认"构造（接口无状态）
    side: f64 = 0.0;

    operator=: (out this, s: f64) = { side = s; }

    // 覆盖基类的纯虚函数：`override this`
    name: (override this) -> std::string = { return "square"; }
    area: (override this) -> f64 = { return side * side; }
}

// 拿基类指针用：虚分发到 Square 的实现。
// unique_ptr 是资源类型（§22.2）：按值 copy 会得到两个所有者，语义阶段即拒绝；
// 只想观察就写 `s: std::unique_ptr<Shape>'`（in，只读借用）。
label: (s: std::unique_ptr<Shape>') -> std::string = {
    return s->name();
}

main: () -> int = {
    sq := Square(3.0);
    std::println("(sq.name())$: (sq.area())$");

    box := std::make_unique<Square>(4.0);
    std::println("via base ptr: (label(box))$");
    return 0;
}
```

**预期输出**：

```text
square: 9
via base ptr: square
```

> 资源类型（`unique_ptr` / 锁守卫）只有移动语义：写成 copy 参数（`s: std::unique_ptr<Shape>`）
> 是编译期错误（`E_LOW_0300`）——两个所有者就是两个析构。只借观察请写 `T'`（in）
> 或 `T&`（inout），如本例。

为什么只允许接口当基类：**状态继承**（基类有字段）会带来"布局契约"——派生类的字段偏移
依赖基类的大小与对齐，一旦基类改了字段就是 ABI 断裂。接口没有状态，只有方法表，
因此"加一个纯虚函数"不改变任何数据布局。这条限制是 v0.1 的刻意取舍，见 [docs/deviations.md](../deviations.md)。

`@interface` 还会**自动生成虚析构**（若你没手写）。这不是便利，而是 RAII 在多态下正确的
前提：`unique_ptr<Shape>` 销毁时必须跑到 `Square` 的析构，否则派生类的资源就漏了。

### 4.5 为什么类默认没有虚函数

三个理由，从强到弱：

1. **有虚函数就有对象头**。C++ 的 vptr、JVM 的 class word 都是这个头。去掉它，`Vec2`
   才真的是 16 字节，才能逐位复制、才能直接映射到线性内存。
2. **值语义才是默认路径**。绝大多数类型不需要多态，它们需要"拷贝就是复制、比较就是逐字段"。
   把多态做成 opt-in（`@interface`），默认路径才与 C++ 的零开销一致。
3. **多态的替代品足够多**：函数值、一个显式的 `kind: i32` 字段 + `if` 链
   （`is`/`as` 的类型标签**尚未交付**，见 [06 章 4.6](06-control-flow.md)）——大多数
   "按类型分支"根本不需要虚表。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_LOW_0300`：成员访问缺少 `this` | 成员函数忘了声明 `(this)` / `(inout this)` | 在参数表里补上；声明后字段名就能直接用了 |
| `E_SYN_0100`：意外的记号 `this` | 写成了 `this.x = ...`（`this` 是上下文关键字，只能在参数表位置出现） | 去掉前缀，直接写 `x = ...` |
| `E_SEMA_0202`：类型 `Vec2` 没有接受 2 个实参的构造函数 | 用了 `Vec2(1.0, 2.0)` 但没写 `operator=(out this, f64, f64)` | 二选一：补构造函数，或改用 `Vec2{ .x = 1.0, .y = 2.0 }` |
| `E_SEMA_0201`：基类 `X` 不是 `@interface` | 想让一个普通 `type` 当基类（状态继承） | v0.1 不支持；把基类改成 `@interface`（无字段），或改用组合（把对象作为字段） |
| `E_SEMA_02xx`：`override` 找不到同名基类函数 | 名字拼错，或基类函数不是纯虚 | `override` 不会"新加"函数，只能覆盖；对照接口定义逐字核对 |
| `E_SEMA_02xx`：`@value` 类型不能有虚函数 | `@value` 与 `@interface` 混用 | 二选一：要值语义就删虚函数，要多态就去掉 `@value` |
| 编译通过但对象大小与预期不符 | 以为 `type` 有对象头 | 没有。只有 `@interface` 派生链才带方法表 |

> 错误码全集见 [../reference/errors.md](../reference/errors.md)。本章涉及的语义错误统一落在
> `E_SEMA_02xx` 段，消息里会指明"哪个成员 / 哪个修饰符"。

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 引入关键字 | `class` / `struct` | 只有 `type` | 两者的唯一差别是默认访问级别，那是纯噪声 |
| 构造/赋值/析构 | `T()` / `T(const T&)` / `operator=` / `~T()` | 全叫 `operator=`，靠 `this` 修饰符区分 | 特殊函数只有一处定义点，不会漏写半套语义 |
| 成员函数的 `this` | 隐式 | **必须显式声明** `(this)` / `(inout this)` | 让"这个函数会不会改对象"写在签名里，而不是藏在名字里 |
| 继承语法 | `struct D : B { }` | `this: B = ();` 作为成员 | 继承 = "有一个基类子对象"，与组合共用同一套布局规则 |
| 可继承的基类 | 任意类 | 只有 `@interface` | 状态继承把"布局契约"钉死在基类上；接口无状态，加方法不动布局 |
| 虚函数 | `virtual` + `override` | 只有 `@interface` 的成员是虚的 | 默认无虚表 ⇒ 默认零对象头、零开销 |
| 聚合初始化 | `T{...}`（C++20 指定初始化） | `T{ .f = v }` 同形 | 有默认值的字段可以省略，圆的构造仍走 `operator=` |
| 默认访问级别 | `class` 私有 / `struct` 公有 | 公有（写 `private:` 段才私有） | 少一个"写 `struct` 还是 `class`"的决策 |
| 多态销毁 | 必须手写 `virtual ~T()` | `@interface` 自动生成虚析构 | 这是 RAII 在多态下成立的**前提**，不该靠人记得写 |

## 7. 延伸阅读

- 示例：[`examples/04_value_types.cc2`](../../examples/04_value_types.cc2)（`@value` 与四种 `operator=`）、
  [`examples/05_interfaces.cc2`](../../examples/05_interfaces.cc2)（`@interface` + `unique_ptr` + 虚析构计数）
- 下一章：[06-control-flow.md](06-control-flow.md)（`if`/`while`/`for` 的落点与 `pre`/`post` 契约）
- 必读：[11-ownership-and-raii.md](11-ownership-and-raii.md)（为什么销毁是确定的）
- 相关设计章节：§2.1（语法）、§4（对象模型）、§22（RAII）
