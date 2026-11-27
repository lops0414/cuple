# 09 · 并发：`fiber`、`thread`、同步原语与通道

> 适用版本：v0.3　｜　对应设计章节：§6（§6.2 同步原语 / §6.3 共享与隔离 / §6.4 字节码映射）　｜　前置章节：02、04、11

## 1. 本章目标

- 能选择并发单元：`fiber f(args)`（轻量执行体）还是 `thread::spawn(f, args...)`（独占线程）。
- 能写出"不靠猜"的共享代码：默认线程局部，跨执行体共享必须 `shared`，改共享数据必须原子或加锁。
- 能用 `chan<T>` 与 `select` 组织管道，并说清 `close` 与"关闭后仍可读完残值"的语义。
- 能判断一段并发代码是**协作式 fiber 交错**、**worker 线程真并行**还是仍会死等；
  知道 chan/select/cv/mutex 在什么条件下让出或阻塞。

## 2. 前置知识

- 需要先读：[04-functions-and-parameters.md](04-functions-and-parameters.md)（函数是并发单元的参数形态）、
  [11-ownership-and-raii.md](11-ownership-and-raii.md)（锁守卫就是 RAII，解锁是析构的一部分）。
- 需要知道的 C++ 背景：`std::thread`、`std::atomic`、`std::mutex` + `lock_guard`/`unique_lock`、
  `std::condition_variable`、C++ 内存模型（顺序一致 vs `relaxed`）。

> **当前执行体：协作式 fiber + 多 worker 的 thread**：
> `fiber` 创建独立 `ExecCtx`，按 1000 指令量子在可运行 fiber 间切换；`chan` 满/空、
> `select` 无就绪分支时让出，恢复后重试（`select` 只有定时分支时睡到截止点）。
> `thread::spawn` 创建 thread 型执行体（非 shared 全局独立、shared 全局共享），投递到
> `hardware_concurrency()` 个 worker（`CUPEL_WORKERS` 可覆盖，上限 64），`join` 用信号量等待；
> worker 池有本地队列与 work stealing，shared 全局走 `atomic_ref`，STW GC 用「停车即通知」。
>
> **仍是协作式**：运行中的执行体不会迁移，也没有抢占——量子只在**让出点**（通道/锁/join/分配）检查，
> 纯计算循环不会被打断；`memory.atomic.wait` 目前阻塞宿主线程而不是让出执行体
> （它返回 void，参数没有返回值栈位可承载，做不到「让出后重放同一条指令」）。
> 这两项是 F4 的剩余缺口（见 `TODO.md` 的 FAIL 区），无缓冲通道（cap=0）也仍然拒绝。

## 3. 可运行示例

```cpp2 run
import std;

producer: (dst: chan<i64>, n: i64) = {
    for 0 ..< n do (i) {
        dst <- i * 10;
    }
    dst.close();
}

main: () -> int = {
    ch := chan<i64>(8);
    fiber producer(ch, 3);
    sum: i64 = 0;
    for ch do (v) {
        sum += v;
    }
    std::println("sum = (sum)$");
    return 0;
}
```

**预期输出**：

```text
sum = 30
```

三行代码就是一条管道：`chan<i64>(8)` 建一条**带缓冲**通道，`fiber producer(ch, 3)` 启动生产者，
`for ch do (v)` 把值一个个取完。关键在 `close()`——它是"没有更多了"的**唯一**信号：
没有它，消费者分不清"现在还没数据"和"再也不会有数据"。

## 4. 要点讲解

### 4.1 两个并发单元，一个执行体模型

| 单元 | 写法 | 语义 | 何时选它 |
|---|---|---|---|
| 轻量执行体 | `fiber f(args);` | Go 风格的 `fiber`：只为跑一个调用，不要返回值、不要句柄 | 大量短任务、管道里的每一级 |
| 独占线程 | `t := thread::spawn(f, args...); t.join();` | 有句柄、可 `join`，对应"真并行" | 需要等待完成、需要控制生命周期 |

`fiber` 后面**必须**是调用表达式（`fiber f(x)` / `fiber o.m(x)`），不能是任意表达式——
一个执行体"跑什么"必须一眼可判定。`fiber` 是关键字，不需要 `import`。

### 4.2 默认隔离：普通全局变量是线程局部的

```cpp2 run
import std;
import std.thread;

counter: i64 = 0;                 // 没写 shared → 每个执行体一份
bump: () = { counter += 1; }

main: () -> int = {
    t := thread::spawn(bump);
    t.join();
    std::println("main counter = (counter)$");
    return 0;
}
```

**预期输出**：

```text
main counter = 0
```

`bump` 里把 `counter` 加一，但 `main` 看到的仍是 0：两个执行体各有一份副本
（`thread_begin` 把它重置为初值，`thread_end` 再恢复）。这条默认值是为**防数据竞争**服务的：
不写 `shared`，就没有共享状态，也就没有竞争。

要让两个执行体看到同一份数据，必须显式写 `shared`：

```cpp2 run
import std;
import std.thread;

shared hits: std::atomic<i64> = 0;
shared gate: std::mutex = ();
shared guarded: i64 = 0;

bump: (n: i64) = {
    for 0 ..< n do (_) {
        hits.fetch_add(1, std::memory_order::relaxed);   // 无锁路径
        {
            g := std::scoped_lock(gate);                  // 加锁路径（析构即解锁）
            guarded += 1;
        }
    }
}

main: () -> int = {
    t := thread::spawn(bump, 1000);
    t.join();
    std::println("hits = (hits.load())$ guarded = (guarded)$");
    return 0;
}
```

**预期输出**：

```text
hits = 1000 guarded = 1000
```

两条路径的结果必须相等，这是并发正确性的最小断言。`scoped_lock` 是 RAII：
作用域结束、提前 `return`、异常展开三条路径都必然解锁，**没有** `defer` 可用也不需要有。

### 4.3 `chan<T>`：容量、两个方向、关闭

- `chan<T>(cap)`：`cap` 是**必填**的缓冲容量，`T` 限整数、`bool` 与 4 字节句柄
  （`std::string` / 通道；元素槽固定 8 字节，句柄收发时零扩展/截断）。
- `ch <- v`：中缀发送；`<-ch`：前缀接收。`<-` 是语言里**唯一新增的运算符**。
- `ch.len()` / `ch.cap()`：当前长度与容量；`ch.close()`：关闭。
- `for ch do (v) { ... }`：排空到"已关闭且缓冲已空"。
- `std::after(ms)`：定时通道，到点后可接收一次（select 的超时惯用法）。

```cpp2 run
import std;

main: () -> int = {
    ch := chan<i64>(2);
    ch <- 1;
    ch.close();

    a := <-ch;          // 关闭前就进来的值，照样读得到
    z := <-ch;          // 缓冲空了且已关闭 → 零值
    std::println("a=(a)$ z=(z)$");
    return 0;
}
```

**预期输出**：

```text
a=1 z=0
```

`close` 只表示"不再有新的值"，**不丢弃已有值**；读空之后继续读得到零值而不是错误。
但方向是单向的：关闭之后再 `ch <- v` 是运行时错误（详见 §5）。

> **为什么没有 `v <- ch`**：草案里的后缀接收形态没有落地——`ch1 <- ch2` 会同时满足
> "左侧是通道"和"右侧是通道"，语义没法就地解释。接收一律写前缀 `v := <-ch`。

### 4.4 `select`：先就绪者胜，按书写顺序

```cpp2 run
import std;

main: () -> int = {
    fast := chan<i64>(1);
    slow := chan<i64>(1);
    fast <- 5;

    select {
        case v <- fast: { std::println("fast (v)$"); }
        case w <- slow: { std::println("slow (w)$"); }
        case default:  { std::println("default"); }
    }
    select {
        case <- slow:  { std::println("slow readable"); }
        case default:  { std::println("nothing ready"); }
    }
    return 0;
}
```

**预期输出**：

```text
fast 5
nothing ready
```

三种分支形态：`case v <- ch:`（收并绑定）、`case <- ch:`（收下就丢）、`case ch <- v:`（发）。
判定用的是"就绪"而不是"有值"：接收分支在"缓冲非空**或**已关闭"时就绪，发送分支在"未满且未关闭"时就绪。
`default` 写在第几行都不影响语义——它只在**所有**分支都不就绪时才跑。

超时用 `std::after(ms)`：它返回一个到点才可接收的定时通道，写成一个分支即可
（示例 09 的 `merge`）。`select` 无就绪分支时由 `select_wait` 让出/睡到定时截止点；
有其它 fiber/worker 时不会误判为死锁。

### 4.5 条件变量：等待必须有谓词

```cpp2 run
import std;
import std.thread;

shared ready: i64 = 0;
shared gate: std::mutex = ();
shared cv: std::condition_variable = ();

main: () -> int = {
    {
        g := std::scoped_lock(gate);
        ready = 1;
    }
    cv.notify_one();
    g2 := std::unique_lock(gate);
    cv.wait(g2, :() -> bool { return ready > 0; });
    std::println("ready = (ready)$");
    return 0;
}
```

**预期输出**：

```text
ready = 1
```

`wait(guard, pred)` 的谓词是**必填**的：醒来第一件事是复查谓词，只有它为真才继续。
这是条件变量的通用铁律（虚假唤醒），不是 cupel 的额外要求。当前版本里谓词为假意味着
"这里需要一个能挂起的等待者"——直接报错，而不是悄悄睡过去。

### 4.6 失败即报错：五条"需要挂起"的边界

| 形态 | 真实语义 | 当前版本的行为 |
|---|---|---|
| `chan<T>(0)` 无缓冲通道 | 收发双方会合 | 运行时错误：容量必须 > 0 |
| 发送到已满通道 | 发送方挂起 | 运行时错误：通道已满 |
| 从不关闭的通道接收 | 接收方挂起 | 运行时错误：空且未关闭 |
| `select` 全不就绪且无 `default` | 死锁 | 打印原因 + 陷阱 |
| `cv.wait` 谓词为假 | 挂起等待 | 运行时错误：无法挂起 |

这些都不是"限制"，而是把**同一件事**说清楚：这段代码需要一个能挂起的调度器。
错误消息里带原因和改写建议，比死等或静默丢值更有用。

### 4.7 线程体里不能分配图类型对象

```cpp2
Node: type = { value: i64 = 0; next: Node = (); }   // 自引用 ⇒ 图类型

// ✗ 编译期就报错（E_SEMA_0201）
worker: () -> i64 = { n := Node(); return n.value; }
main: () -> int = { t := thread::spawn(worker); t.join(); return 0; }
```

原因：GC 的根集与标记按**单线程**设计的部分尚未收敛（§6.7 的多线程 GC 协同仍在推进），
多个 worker 同时分配图类型对象会让 GC 元数据竞争，实测以 `0xC0000374`（宿主堆损坏）退出。
所以这条在**编译期**就被拒绝——包括沿调用链的间接分配（深度上限 4）。

替代写法：**在 spawn 之前构造好，作为参数传进去**，线程体只读/传回索引或标量：

```cpp2
prepare: () -> std::vector<i64> = { return std::vector<i64>{1, 2, 3}; }

sum_of: (xs: std::vector<i64>) -> i64 = {
    total := 0;
    for xs do (v) { total += v; }  // 只读入参，不分配托管对象
    return total;
}
```

顺带一提：`shared` 全局**无法**持有图类型引用——模块级变量的初值只允许标量字面量，
所以「主线程与 worker 共享 GC 句柄」这条路径本来就不存在。
## 5. 常见错误

| 报错 / 现象 | 原因 | 修法 |
|---|---|---|
| `E_SEMA_0201: `<-` 的左侧必须是 chan<T>` | 写成了 `v <- ch`（后缀接收） | 改成前缀：`v := <-ch` |
| `E_SEMA_0201: 通道元素是 i64，发送的是 string` | 元素类型不匹配 | 元素限整数/`bool`；字符串要等 §17.2 的可发送性检查 |
| `E_LOW_0300: chan<T> 的元素类型必须是整数或 bool` | 用了 `chan<std::string>` / `chan<vector<T>>` | 传句柄或索引，别传聚合本体 |
| `E_SEMA_0204: 同一作用域内重复声明` | `select` 里两个分支绑定同名变量 | 各分支用自己的名字，或先声明再逐分支赋值 |
| 运行时错误：`通道已满（cap=2）且没有接收方` | 生产快于消费 | 加大 `cap`，或先起消费者再 `fiber` 生产者 |
| 运行时错误：`通道为空且未关闭` | 生产者忘了 `ch.close()` | 生产完就 `close`；`for ch do` 靠它收尾 |
| `E_SEMA_0200: 未声明的标识符 out` | 把 `out` 当变量名——它是参数修饰符关键字 | 换名（`dst` / `sink`）|
| `E_SEMA_0201: 赋值类型不符：左 i64 右 i32` | 往 `i64` 变量里收 `chan<i32>` 的值 | 让通道与变量同型，或显式 `as i64` |

## 6. 与 C++ 的差异

| 议题 | C++ | cupel | 为什么 |
|---|---|---|---|
| 全局变量作用域 | 进程级 | **默认线程局部**，跨执行体共享必须 `shared` | 防数据竞争（§6.3）：不共享就没有竞争 |
| 启动并发 | `std::thread t(f, a);` + `t.join()` | `fiber f(a);`（不要句柄）或 `thread::spawn(f, a)` + `.join()` | Go 风格的轻量执行体是项目基底；`std::thread` 形态保留给需要句柄的场合 |
| 解锁 | `std::lock_guard`（不能手动 unlock）| `std::scoped_lock` / `std::unique_lock`，**没有** `defer` | 解锁是析构的一部分，不需要第二套清理机制（§22.7）|
| 条件变量等待 | `cv.wait(lk, pred)` 可无谓词 | 谓词**必填** | 无谓词版本等价于"忘记处理虚假唤醒"，语言层直接不给 |
| 通道 | 无（`std::queue` + 锁自己拼）| `chan<T>` 是一等同步原语，`select` 多路复用 | 通道表达的是"同步点"，用锁+队列拼出来的版本没有这句话 |
| 收发语法 | — | `ch <- v`（发）/ `<-ch`（收） | 比 `ch.send(v)` 更能表达阻塞语义（§2.4.6 表 1 第 3 条）|
| 并发单元交错 | 由 OS 调度决定 | **当前版本确定顺序**（[docs/deviations.md](../deviations.md)），语言表面不变 | 先把语言表面交付并可测，执行体后续替换 |

## 7. 延伸阅读

- 语言参考：[../reference/builtins.md](../reference/builtins.md)（`chan_*` 导入 ABI、`cupel` 模块契约）
- 差异登记：[docs/deviations.md](../deviations.md)（确定性执行体、通道落地形态、`<-` 绑定力、`select` 语义）
- 设计章节：§6.2（同步原语）、§6.3（共享与隔离）、§6.4（字节码映射）、§6.5（futex）、§6.6（G-M-P 调度器）
- 示例语料：[`examples/08_threads.cc2`](../../examples/08_threads.cc2)、[`examples/09_channels.cc2`](../../examples/09_channels.cc2)
