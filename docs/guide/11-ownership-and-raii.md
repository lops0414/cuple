# 11 · 所有权与销毁：RAII 是唯一销毁机制

> 适用版本：v0.2　｜　对应设计章节：§22（以及 §5 GC、§4 对象模型）　｜　前置章节：02、04

## 1. 本章目标

- 说清 cupel 里**只有一种**销毁机制：作用域结束（正常离开、`return`、`break`、异常展开）。
- 能写出以 `operator=(move this)` 为析构的值类型，并知道销毁顺序与时机。
- 能判断一段代码该用值类型、`std::unique_ptr<T>` 还是 `@managed`，并解释为什么。
- 能解释"托管对象的析构 = finalizer"带来的四条约束，以及为什么它们不可放宽。

## 2. 前置知识

- 需要先读：[02-basic-syntax.md](02-basic-syntax.md)（类型定义、`:=`）、[04-functions-and-parameters.md](04-functions-and-parameters.md)（`move` 参数）。
- 需要知道的 C++ 背景：构造函数/析构函数、`unique_ptr`、拷贝与移动。cupel 没有 `~T()` 语法，
  析构也写成 `operator=`（cppfront 的规定）。

## 3. 可运行示例

```cpp2 run
import std;

Guard: @value type = {
    name: i64 = 0;

    operator=: (out this, n: i64) = { name = n; }

    operator=: (move this) = { std::println("close (name)$"); }
}

main: () -> int = {
    a := Guard(1);
    b := Guard(2);
    std::println("body");
    return 0;
}
```

<!-- output:
body
close 2
close 1
-->

两个 `Guard` 都在 `main` 的块结束时销毁，顺序与声明**相反**（后构造先销毁）。
`return 0` 不是"跳过清理"：返回路径同样要先跑完作用域里的析构。

## 4. 要点讲解

### 4.1 三类对象，语法上就分得清

| 类别 | 写法 | 语义 | 谁负责销毁 |
|---|---|---|---|
| 值类型 | `T: @value type = { ... }` | 值语义，拷贝/移动生成 | 编译器按作用域插桩 |
| 独占句柄 | `p: std::unique_ptr<T> = std::make_unique<T>(...)` | 独占所有权，move-only | 句柄析构时 `delete`（走虚析构）|
| 托管对象 | `T: @managed type = { ... }` | 引用语义，4 字节句柄 | GC 的 finalizer（时机不确定）|

**默认选第一类**。只有"需要多态且生命周期不定"才用 `unique_ptr`，只有"图"（环、观察者、长寿命缓存）
才用 `@managed`。这三条之所以能同时存在而不互相污染，是因为**默认路径上没有任何 GC 开销**：
不写 `@managed`，程序里没有托管对象，GC 从不运行、也不扫描栈。

### 4.2 销毁时机（六条，与 C++ 一致）

1. 块结束时，块内对象**逆序**销毁；
2. `return` 之前，从内到外销毁所有活动作用域的对象；
3. `break`/`continue` 离开循环体时，销毁循环体内已构造的对象；
4. 异常展开时逐帧销毁（§12）；析构函数本身不得抛出；
5. `move` 之后源对象**不再负责销毁**（所有权已转交，cpp2 的 definite last use）；
6. 成员按声明顺序销毁，先于所属对象。

### 4.3 没有 `defer`

cppfront 没有 `defer`，cupel 也不提供。理由不是"忘了加"，而是**第二个清理机制会让销毁时机
变成两种**：读者必须同时推理"作用域"和"defer 栈"。作用域已经能表达所有清理点——
需要更早释放，就把那段代码放进更小的块。

```cpp2 run
import std;

main: () -> int = {
    {
        std::println("inner scope begins");
    }
    std::println("inner scope ended (cleanup already ran)");
    return 0;
}
```

<!-- output:
inner scope begins
inner scope ended (cleanup already ran)
-->

### 4.4 `@managed`：GC 的唯一边界

`@managed` 的对象分配在托管堆上，变量里存的是 4 字节句柄（不是对象本体）：

```cpp2 run
import std;

Node: @managed type = {
    id  : i64 = 0;
    next: Node = ();          // 成员里也是句柄，随对象载荷被扫描

    operator=: (out this, i: i64) = { id = i; }

    operator=: (move this) = { std::println("finalize (id)$"); }
}

main: () -> int = {
    {
        a := Node(1);
        b := Node(2);
        a.next = b;
        b.next = a;           // 环：引用计数会泄漏，标记-清除不会
        std::println("cycle up");
    }
    std::println("handles gone: cycle is unreachable");
    gc::collect();
    std::println("live=(gc::live_bytes())$");
    return 0;
}
```

<!-- output:
cycle up
handles gone: cycle is unreachable
finalize 1
finalize 2
live=0
-->

三个可验证的事实：

- **句柄拷贝不复制对象**：`b := a` 只是两个句柄指向同一个对象；
- **环可回收**：`collect()` 之后 `live_bytes` 回到 0；
- **析构是 finalizer**：`(move this)` 在回收时执行，而不是在 `}` 处。

### 4.5 finalizer 的四条约束（§22.6）

| 约束 | 原因 |
|---|---|
| 不得 `throw` | 回收发生在任意安全点，异常没有可展开的调用者语义 |
| 不得阻塞 | 它运行在 GC 的收尾阶段，阻塞会把整个堆卡住 |
| 不得访问其它托管对象 | 对方的可达性未定，可能已被回收 |
| 不得"复活"自己（把 `this` 存进全局）| 已判定死亡的对象不应重新变为可达 |

所以"确定时刻释放"的资源（文件、锁、事务）**必须**用值类型持有；托管对象里只放值或句柄。

### 4.6 `gc::` 表面

| 成员 | 含义 |
|---|---|
| `gc::collect()` | 显式触发一次标记-清除（示例与测试用；生产代码一般不必手动调用）|
| `gc::live_bytes()` | 当前可达对象的载荷字节 |
| `gc::total_bytes()` | 累计分配载荷字节（只增）|
| `gc::num_collections()` | 已完成的回收次数 |

分配压力也会自动触发回收（默认阈值 64 KiB），`gc::num_collections()` 可以把这件事观测出来。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SEMA_0201: @managed 与 @value 互斥` | 同时标了两个注解 | 值语义与引用语义只能选一个 |
| `E_SEMA_0201: @managed 与 @interface 互斥` | 托管对象上做动态派发 | 托管类型不做派发；需要多态就用 `unique_ptr` + `@interface` |
| 托管对象的字段打印出"旧值" | 用 `@managed` 表达了本该是值的东西（同一句柄被多处共享）| 改回 `@value`，或显式复制字段 |
| finalizer 里访问了别的托管对象，行为诡异 | 违反了 §4.5 的约束 | finalizer 只处理自己手里的值 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 析构函数写法 | `~T()` | `operator=(move this)` | cppfront 的规则：销毁也是一次赋值 |
| 清理机制数量 | 析构 + `defer`/`scope_exit` 等库设施 | 只有作用域 | 时机必须唯一可推理 |
| 多态所有权 | 裸指针 + 手工 `delete` | `std::unique_ptr<T>`（虚析构）| 无 GC 的多态也要零开销 |
| 环状结构 | 引用计数或手工管理 | `@managed` + 标记-清除 | 环是引用计数的死角 |
| GC 开销 | 无（默认） | 无（默认）；写了 `@managed` 才有 | GC 是 opt-in |

## 7. 延伸阅读

- 设计章节：§5（GC 算法）、§22（所有权）、§4（对象头与句柄宽度）
- 可运行示例：[`examples/02_raii.cp2`](../../examples/02_raii.cp2)、[`examples/07_managed_graph.cp2`](../../examples/07_managed_graph.cp2)
- 下一章：[12-exceptions.md](12-exceptions.md)（异常展开时的销毁顺序）
