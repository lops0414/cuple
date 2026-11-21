# 执行体与调度（v0.3 的确定性模型）

> 适用版本：v0.3+　｜　读者：要改并发语义、或要判断"这个并发行为现在到底会不会发生"的人　｜　对应设计章节：§6

## 1. 一句话现状

**语言表面完整，调度器还没上**：`fiber` / `thread` / `mutex` / `condition_variable` / `atomic` /
`chan<T>` / `select` 的**语法与语义判定**都能用，但执行体（execution body）是
**确定性顺序调度**——`fiber` 在调用点就地跑完，`join` 是 no-op，无法挂起。

这不是"没实现"，是一种**有意的中间态**：先把"哪些行为合法、哪些必须报错"钉死，
调度器（抢占 / G-M-P / futex 唤醒）后续替换，脚本一行都不用改。

## 2. `fiber` 的真实展开

```cpp2
fiber worker(i);
```

```text
call $thread_begin      ; 保存非 shared 全局，重置为初值，返回令牌
local_set $tok
<worker(i) 的调用>       ; ← 就在这里同步跑完
local_get $tok
call $thread_end        ; 按令牌恢复非 shared 全局
```

`thread_begin` 做两件事：

1. 把**未标记 `shared`** 的全局保存到 `thread_globals_` 栈上，然后把它们重置为**模块里写的初值**；
2. 返回令牌 = 当前嵌套深度（所以嵌套 spawn 也是安全的）。

`thread_end(token)` 校验令牌后按快照恢复。于是"默认线程局部"这条语义**在没有线程的情况下也被执行**了：
新执行体看到的是初值，看不到调用者改过的全局。

## 3. 同步原语

| 脚本写法 | 落到哪个导入 | 实际行为 |
|---|---|---|
| `m.lock()` / `m.unlock()` | `mutex_lock` / `mutex_unlock` | 句柄 → `std::mutex`（懒创建）；顺序调度下不会阻塞，但**语义是真的** |
| `std::atomic<i64>` | 普通读写 | 顺序调度下不需要原子指令；`std::memory_order::*` 被接受但**原样忽略**（登记在 [docs/deviations.md](../deviations.md)）|
| `cv.wait(pred)` | `cv_wait` | 谓词为假 → **trap**："没有其它可运行线程，无法挂起" |
| `cv.notify_one/all()` | `cv_notify` | no-op（没有等待者）|

全局资源（共享的 mutex / condvar）用**带标记的句柄**表示：`0x4000_0000` 位段标记"这是全局的"，
`handle_index()` 取低 30 位当下标，在 `global_mutexes_` / `global_cvs_` 里懒创建。
这样 `shared queue_mutex: std::mutex = ();` 不需要在装载期构造任何东西。

## 4. 通道

```cpp2
ch := chan<i64>(3);        // 容量必须 > 0
ch <- 42;                  // 发送
v := <- ch;                // 接收
ch.close();
for ch do (item) { … }     // 排空
```

| 操作 | 条件 | 行为 |
|---|---|---|
| `chan_new(cap)` | `cap > 0` | 成功；`cap <= 0` → trap（无缓冲通道需要能挂起的调度器）|
| `chan_send` | 未关闭且未满 | 入缓冲 |
| | 已关闭或已满 | **trap**（消息里说明原因）|
| `chan_recv` | 缓冲非空 | 取出 |
| | 空且已关闭 | 返回 0（零值）——`for ch do` 的收尾条件 |
| | 空且未关闭 | **trap**（无法挂起，不能假装"稍后会有"）|
| `chan_close` | — | 置关闭位；已有元素仍可读完 |
| `chan_len` / `chan_cap` | — | 当前长度 / 容量 |
| `chan_ready` | 缓冲非空或已关闭 | `select` 的接收分支就绪判定 |
| `chan_writable` | 未关闭且未满 | `select` 的发送分支就绪判定 |
| `chan_done` | 已关闭且空 | `for ch do` 的收尾判定 |

缓冲实现是 `std::deque<int64_t>`，元素槽**定宽 8 字节**：`chan_send`/`chan_recv` 的签名里没有宽度参数，
窄类型在降级期扩位、收回时收窄。这是导入 ABI 只有标量带来的直接约束
（否则每次收发都得多带一个宽度，等于把类型信息搬到运行期）。

## 5. `select`

```cpp2
select {
    case <- ch:            { … }      // 接收并丢弃
    case ch <- v:          { … }      // 发送（方向由类型定）
    case default:          { … }
}
```

降级顺序：

1. 对每个非 `default` 分支，先调 `chan_ready`（收）/ `chan_writable`（发），`br_if` 进该分支的块；
2. 分支体执行完跳到 `select` 出口；
3. 一个都不就绪：有 `default` 就走它；**没有 `default` 就打印原因并 `trap(1)`**
   （"所有分支都不可就绪，且没有 default —— v0.3 无法挂起"）。

所以"`select` 随机选一个就绪分支"在这版里不存在——它是"按书写顺序选第一个就绪的"，
因为"随机"的前提是"有多个同时就绪且都能等"，而这里根本不能等。

## 6. 什么一定会失败（脚本层可预期的错误）

| 写法 | 结果 |
|---|---|
| `chan<i64>(0)` | trap：容量必须 > 0 |
| 向满通道发送 | trap（含原因）|
| 从空且未关闭的通道接收 | trap |
| `cv.wait(pred)` 且谓词为假 | trap：无法挂起 |
| `select` 全不就绪且无 `default` | trap |

这些都不是"实现缺陷"，而是"顺序调度下的正确答案"：**宁可报错，也不假装成功**。
假装成功（比如空通道返回 0）会让脚本带着错误数据继续跑，比崩得晚得多、也难查得多。

## 7. 交给后续里程碑的部分

| 能力 | 现状 | 目标 |
|---|---|---|
| 抢占式调度 / 时间片 | 无（就地跑完）| §6.6 的 G-M-P 调度器 |
| 真正的挂起 / 唤醒 | 无（`cv_wait` 报错）| futex 式等待队列 |
| 无缓冲通道 | 拒绝 | 需要"发送方阻塞直到接收方就绪" |
| 通道传递托管引用 | 只传 8 字节标量 | 需要写屏障与跨执行体根集合 |
| `thread::spawn` / `join` 的真实并行 | 顺序执行 | 需要线程池与内存模型落地 |

替换调度器时，**语言表面不变**：`fiber` / `chan` / `select` / `mutex` / `cv` 的写法与语义判定都已经是最终形态，
变的只是"什么时候真的切走"。

## 8. 相关文档

- 用户视角：[指南 09 · 并发](../guide/09-concurrency.md)
- 通道导入签名：[../reference/builtins.md](../reference/builtins.md) §2
- 托管对象与根集合：[gc.md](gc.md)
- 设计章节：§6（并发模型）、§6.6（调度器）；偏差登记：[docs/deviations.md](../deviations.md)
