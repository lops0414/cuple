# 11 · 所有权与销毁：一条析构函数，两个销毁终点

> 适用版本：v0.2　｜　对应设计章节：§22（以及 §5 GC、§4 对象模型）　｜　前置章节：02、04

## 1. 本章目标

- 说清 cupel 里**只有一种**销毁机制：作用域结束（正常离开、`return`、`break`、异常展开）。
- 能写出以 `operator=(move this)` 为析构的值类型，并知道销毁顺序与时机。
- 能判断一段代码该用值类型、`std::unique_ptr<T>` 还是图类型，并解释为什么（图类型由编译器按类型引用图自动判定，不需要标注）。
- 能解释图类型析构的五条约束，以及为什么它们不可放宽。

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

**预期输出**：

```text
body
close 2
close 1
```

两个 `Guard` 都在 `main` 的块结束时销毁，顺序与声明**相反**（后构造先销毁）。
`return 0` 不是"跳过清理"：返回路径同样要先跑完作用域里的析构。

## 4. 要点讲解

### 4.1 三类对象，语法上就分得清

| 类别 | 写法 | 语义 | 谁负责销毁 |
|---|---|---|---|
| 值类型 | `T: @value type = { ... }`（字段图无环） | 值语义，拷贝/移动生成 | 编译器按作用域插桩 |
| 独占句柄 | `p: std::unique_ptr<T> = std::make_unique<T>(...)` | 独占所有权，move-only | 句柄析构时 `delete`（走虚析构）|
| 图类型 | `T: type = { ... }`（字段图成环，如 `next: T` / `*T`）| 引用语义，4 字节句柄 | GC 回收点执行析构（时机不确定）|

**默认选第一类**。只有"需要多态且生命周期不定"才用 `unique_ptr`，只有"图"（环、观察者、长寿命缓存）
才需要图类型——而图类型**不需要标注**：写了自引用字段，编译器按类型引用图自动判定（§22.2）。
这三条之所以能同时存在而不互相污染，是因为**没有图类型的路径上没有任何 GC 开销**：
字段图不成环，程序里就没有图类型对象，GC 从不运行、也不扫描栈。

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

**预期输出**：

```text
inner scope begins
inner scope ended (cleanup already ran)
```

### 4.4 图类型：GC 的唯一边界（编译器自动判定）

没有「启用 GC」这样的开关。是否成为图类型，只看**类型引用图**：字段图里能回到自己
（`next: Node`、`*Node`、`vector<Node>` 都算），就是图类型；否则是值类型。图类型的变量
存的是 4 字节句柄（不是对象本体）：

```cpp2 run
import std;

Node: type = {
    id  : i64 = 0;
    next: Node = ();          // 自引用字段：Node → Node，类型因此成为图类型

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
    runtime.debug_gc();       // 调试用同步回收（生产代码不依赖手动回收）
    return 0;
}
```

**预期输出**：

```text
cycle up
handles gone: cycle is unreachable
finalize 1
finalize 2
```

三个可验证的事实：

- **句柄拷贝不复制对象**：`b := a` 只是两个句柄指向同一个对象；
- **环可回收**：`runtime.debug_gc()` 之后图类型析构全部执行；
- **析构在回收点**：`(move this)` 在回收时执行，而不是在 `}` 处。

### 4.5 图类型析构的五条约束（§22.6）

| 约束 | 原因 |
|---|---|
| 不得 `throw` | 回收发生在任意安全点，异常没有可展开的调用者语义 |
| 不得阻塞 | 它运行在 GC 的清扫批次上，阻塞会把回收进度卡住 |
| 不得访问其它图类型对象 | 对方的可达性未定，可能已被回收 |
| 不得"复活"自己（把 `this` 存进全局）| 已判定死亡的对象不应重新变为可达 |
| 至多执行一次；进程退出不保证执行 | `gc::collect()` 之后才保证跑过 |

单次析构还有 50 µs 预算（调试构建超时 trap），所以"确定时刻释放"的资源（文件、锁、事务）
**必须**用值类型持有：图类型含资源字段是**编译期错误**（§22.5），不是靠评审自觉。

### 4.6 调试入口：`runtime.debug_gc()`

初稿 §5.2 规定**脚本侧没有手动 GC API**：回收由分配压力在后台自动触发（并发标记 +
写屏障，脚本无感）。唯一的调试入口是 `runtime.debug_gc()`：同步跑完一轮回收，
只用于示例/调试，不应出现在生产代码里。回收统计（存活字节、回收次数、相位、
GOGC 目标、assist 计数）只通过 C++ 层 `Vm::gc_stats()` 提供给测试/工具，不进入语言表面。

## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| 编译错误：图类型含资源字段（`E_SEM_*`） | 图类型的析构在回收点，fd/socket/锁 会被推迟释放 | 资源留在作用域，图类型只记 `id()`（§22.5 通道 A）|
| 图类型字段打印出"旧值" | 自引用类型本来就是引用语义，两处句柄指向同一对象 | 需要独立副本就复制值类型；不要用 `*T` 表达值 |
| 图类型析构里访问了别的图类型对象，行为诡异 | 违反了 §4.5 的约束 | 析构只处理自己的内联字段与整数 id |
| 图类型析构超预算 / 阻塞 | 析构跑在 GC 清扫批次上 | 只做不会失败、不会等待的事 |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 析构函数写法 | `~T()` | `operator=(move this)` | cppfront 的规则：销毁也是一次赋值 |
| 清理机制数量 | 析构 + `defer`/`scope_exit` 等库设施 | 只有作用域 | 时机必须唯一可推理 |
| 多态所有权 | 裸指针 + 手工 `delete` | `std::unique_ptr<T>`（虚析构）| 无 GC 的多态也要零开销 |
| 环状结构 | 引用计数或手工管理 | 自引用类型自动成为图类型 + 标记-清除 | 环是引用计数的死角 |
| GC 开销 | 无（默认） | 无（默认）；类型成环才有 | GC 不是开关，是类型形状的后果 |

## 7. 延伸阅读

- 设计章节：§5（GC 算法）、§22（所有权）、§4（对象头与句柄宽度）
- 可运行示例：[`examples/02_raii.cc2`](../../examples/02_raii.cc2)、[`examples/07_managed_graph.cc2`](../../examples/07_managed_graph.cc2)
- 下一章：[12-exceptions.md](12-exceptions.md)（异常展开时的销毁顺序）
