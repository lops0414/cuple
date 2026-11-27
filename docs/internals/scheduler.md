# 执行体与调度（协作式 fiber → M:N 的施工状态）

> 适用版本：v0.19+。读者：要改并发语义、或判断某个并发行为现在到底会不会发生的人。
> 对应设计章节：§6（线程/调度）、§15.4（差异登记见 [docs/deviations.md](../deviations.md)）。

## 1. 一句话现状

语言表面完整；执行体已经是**协作式调度**：

- `fiber f(args)` / `thread::spawn(f,args)` 创建独立 `ExecCtx`；
- 调度器按 **1000 条 wasm 指令**的量子在可运行执行体间切换；
- `chan` 满/空、`select` 无就绪分支、`mutex` 争用、`join` 等待都会**让出**并在恢复后重试；
- `thread` 型执行体有独立全局视图，`shared` 全局走共享单元。

**thread 已离开主线程**：`thread::spawn` 把 fork 的私有 `Vm` 投递到 `WorkerPool`，
`join` 用 `binary_semaphore` 等待。池大小 **默认 = `hardware_concurrency()`**（§6.6 的 P），
可用环境变量 `CUPEL_WORKERS=N` 覆盖（上限 64）：多个 thread 可真正并行；
shared 全局用 `atomic_ref` 读写，输出用自旋锁，worker 活跃时暂缓自动 GC；最后一个 worker 结束后的安全点自动补做一轮（静止点 GC）。worker 池使用每线程本地队列，空闲时从别人队列前端偷任务。
`wait_idle` 用 `submitted_`/`done_` 计数 + counting_semaphore 判定（每个任务完成即 `done_++` 并 release）；
析构时 `stop_` 置位后 worker 不再等 token，直接排空队列退出（否则部分 worker 会永久阻塞在 acquire）。
通道/cv 的跨线程阻塞、原子堆分配、停止世界 GC、N=hardware 与抢占仍是 F4-b2d2/b2e。
`CUPEL_GC_STRESS=1` 时每 64 次分配在分配前启动一轮异步回收，ASan 预设即在此模式下跑完整套件。

## 2. 执行体状态

每个执行体（fiber / thread）保存一份 `ExecCtx`：

```text
stack + stack_tags       操作数栈及"可能是 GC 句柄"的位图
locals + local_tags      帧内局部
ctrls / frames           控制块与调用帧（pc、local_base、ctrl_base、stack_base）
handlers / exns          try_table 与异常对象
trap                     当前执行体的诊断
pending_callbacks        宿主→脚本回调队列
thread_globals           旧顺序执行体兼容字段
yield_requested          让出标记（call 点回退 pc、参数压回栈）
```

共享状态（GC 堆、线性内存、通道表、互斥量/条件变量表、输出）仍在 `Vm` 上；
F4-b2 会把它们收拢到 `SharedState`，由多个 worker 的 `Vm`/`ExecCtx` 共享。

## 3. 切换点

| 场景 | 行为 |
|---|---|
| 量子耗尽 | 保存当前 `ExecCtx`，按轮转选下一个可运行执行体 |
| GC 事件 | `SharedState::gc_epoch` 在 stop 请求 / deferred / finalizer 入队时 +1；执行体每指令只读这个纪元（relaxed），变化才进 `gc_poll_stop`+`gc_safe_point`（finalizer 运行期间每指令检查本地帧深度）。常态下安全点成本 = 一次只读原子 + 本地比较 |
| `chan_send` 满 / `chan_recv` 空 | 实参压回栈，`yield_requested`，恢复后重试 |
| 无缓冲 `chan<T>(0)` | 发送方把值放进会合槽并等 `space_sem`；接收方取走并唤醒发送方；close 同时唤醒两侧 |
| `select` 无就绪 | `select_wait`：有其它执行体则让出；只有定时分支则睡到截止点；否则 trap |
| `mutex_lock` 争用 | `try_lock` 失败且有其它执行体 → 让出重试；无可让者才阻塞 |
| `join` | 目标未结束 → 让出并登记 `waiting_on`；目标结束 → 返回；死等 → trap |
| 执行体结束 | 先落盘并置 `done`，再唤醒等待它的 join |
| 主执行体结束 | 保存返回值，继续跑完所有 fiber，最后返回 main 的值 |

## 4. 全局变量语义

- 未标 `shared`：每个 thread 型执行体复制一份，fiber 共享调用者的视图。
- 标 `shared`：所有执行体读写同一个 `shared_values_` 单元；GC 也扫描它。
- `std::atomic` 的 `fetch_add` 编译成单条运行时 `atomic_rmw(global,delta)`，
  避免协作调度在 get/set 之间切走造成丢更新。
- `load/store/exchange/compare_exchange/fetch_sub/fetch_and·or·xor` 走
  `std::atomic_ref` 的真实读改写；`wait/notify_one/notify_all` 用每全局槽的
  `counting_semaphore` 阻塞/唤醒。

## 5. F4-b2：真 M:N 的施工方案

1. **SharedState**：线性内存、堆游标、GC 对象表/自由表/根集、通道表、
   mutex/cv 表、输出缓冲收拢为一个 `shared_ptr`；各 worker 持有自己的 `Vm`
   （模块、`ExecCtx`、`globals_` 私有）。
2. **Worker 池**（遵守 AGENTS §0.1）：
   - 就绪队列用 `std::atomic` 索引 + `std::counting_semaphore<>` 唤醒，不用 mutex；
   - 任务完成用 `std::binary_semaphore`，不用 `future/promise`；
   - 每个 worker 一个常驻线程 + 本地双端队列；空闲 worker 从其他队列**前端**偷任务
  （work stealing 已落地；运行中执行体的迁移与抢占仍待 F4-b2e 收尾）。
3. **futex**（已落地）：`memory.atomic.wait32/wait64/notify` 走线性内存 4/8 字节字；
   地址按字哈希到 256 个 futex 桶，每桶是 `std::atomic<int> waiters` +
   `counting_semaphore`（AGENTS §0.1，不用 mutex）。`wait` 在值不匹配时立即返回 1，
   超时返回 2，被唤醒返回 0；`notify` 返回实际唤醒数。不同地址共享桶会产生规范允许的
   虚假唤醒，调用方应循环重查。wait 目前阻塞宿主线程（不是执行体让出），随 F4-b2e 收口。
4. **GC 协同**：`SharedState::vms` 登记所有在 `exec` 中的 Vm；GC 扫描每个 Vm 的
   栈、局部、全局、`shared_values_` 根；
   写屏障用原子发布；安全点由量子 + 分配触发；标记线程与 worker 并行。
5. **抢占**：worker 在安全点（循环回边、调用、分配）检查时间片；不让出时由
   futex/信号量唤醒其它 worker。
6. **验收**：`Tests/Unit/thread/` 的 spawn/join、shared/thread_local、atomic、
   mutex/cv、MPMC channel、select、join 级联；示例 08/09；TSan/ASan；F4 清零。

## 6. 测试与门禁

- `Tests/Unit/lang/chan_test.cpp`：fiber 交错、select 等待、通道满/空让出、无缓冲会合。
- `Tests/Unit/lang/thread_test.cpp`：spawn/join、shared vs thread-local、atomic、
  WorkerPool 完成计数/重复 wait/析构排空、16 线程压力。
- 示例 08（原子/锁/条件变量/线程局部）、示例 09（fiber + chan + select）全绿。
- 主构建 / `ctest --preset asan` 均 25/25（2026-11-24）；ASan 预设带 `CUPEL_GC_STRESS=1`。


**2026-11-24 新证据：多 worker 下的 图类型 分配会堆损坏（0xC0000374）—— 已于 2026-11-25 修复**

写 STW 基准时发现的：4 个 `thread::spawn` 各自循环 `Node()`（图类型 类型）+ 主线程也分配，
程序直接以 **0xC0000374（堆损坏）** 退出；把规模降到 4×400 次仍然复现。字符串分配走线性内存堆，
不触发该问题（所以早期的并发基准没暴露它）。

**根因**（2026-11-25 定位）：GC 数据面（`gc_objects` / `gc_index` / `gc_free` / `gc_jobs`）住在
**共享的** `SharedState` 里，而保护它的 `std::recursive_mutex` 却挂在**每个 `Vm` 的**
`gc_thread_->mu` 上。4 个 worker = 4 把互不相干的锁保护同一个 vector，并发 `push_back`
就是裸的数据竞争——不是"偶发的 GC 时序问题"，而是必然的堆损坏。

**修法**：锁跟着数据走。`SharedState::gc_mu` 成为数据面的唯一锁，`gc_thread_->mu` 删除；
`force_collect`/`gc_stats`/屏障/宿主 root 等 20 处调用点统一改到共享锁。单 worker 下仍是
同一把无争用递归锁（`host_alloc` 在临界区内递归），性能路径不变。
`GC 触发的发起权`没有变：`gc_start_async` 在 `workers_active > 0` 时只记 deferred，
所以 worker 不会自行开标记线程——真正需要多线程 GC（每线程根、并行标记、原子屏障）的
部分仍是 TODO §6.7 的剩余项。

**编译期防呆已撤销**：`E_SEMA_0201`（线程体里分配 图类型）与其调用链检查（原 GUARD-001/002
用例，已删除）不再需要；取而代之的是回归用例 **FEAT-F4-GC-001**
（4 worker × 400 次分配）与 **FEAT-F4-GC-002**（线程体 + 调用链分配后 join），
位于 `Tests/Unit/lang/scheduler_test.cpp`。

另外，`shared` 全局**无法**持有 图类型 引用：模块级变量的初值只允许标量字面量
（`E_SEMA_0201 模块级变量初值必须是整型/浮点/布尔字面量`），所以「主线程与 worker 共享托管句柄」
这条路径从一开始就不存在。**F4 的 GC 跨线程入口因此只剩「线程体内分配」**——现在它是合法的。

**（历史记录）编译期防呆的实现时机（踩过的坑）**：在 `thread::spawn(f, ...)` 的分析处记录「f 是线程体」，然后
想在 `analyze_ctor_call` 里判断「当前函数是不是线程体」——**不生效**，因为 `func_order_` 会先分析
`f` 本身、后分析调用它的 `main`，等 `main` 把 `f` 记进集合时，`f` 的函数体早已分析完。
正确做法是在 `run()` 末尾对所有线程体做一次补充遍历（或在 `collect_functions` 之后先扫一遍
`thread::spawn` 收集），而不是依赖「分析顺带发现」。

**仍未落地**：多线程 GC 协同（每线程根、并行标记、原子屏障，TODO §6.7）、TLAB。
F4 的「TSan 全绿 + 8 核 ≥6.5×」验收仍以这些为前提。
## 7.5 执行体切换计数（F4 可观测性）

`SharedState::context_switches` 统计「让出后成功切到另一个可运行执行体」的次数，`--stats` 会打印
「阻塞宿主线程 N 次，执行体切换 M 次」。

**2026-11-24 实测两条基线**：

| 场景 | 阻塞 | 切换 | 说明 |
|---|---|---|---|
| 两个纯计算 fiber | 0 | 0 | 没有让出点，顺序跑完 |
| `cap=1` 的 chan 收发 + 两个 fiber | 0 | 0 | 缓冲区够用，produce 发完即退出 |
| `cap=1` + 发送 3 个（第 2 个就满）+ 两个 fiber | **0** | **4** | 满时让出 → 切到 consume → 消费后回到 produce |

**结论**：在当前「fiber 顺序调度」下，只要通道容量足够，就**不会**发生执行体切换——这与
「协作式」的定义一致。要让计数非零，必须构造**真正的让出点**（`atomic.wait` 等到 notify、
`chan` 满/空且存在其它可运行执行体），或引入多 worker 并发。

这条基线对后续「迁移/抢占」很关键：改造前切换数恒为 0，改造后应当出现非零值。

## 8. 阻塞点清单（F4 改造对照表）

协作式调度的硬约束是「**不许阻塞宿主线程**」——阻塞一次就浪费一个 worker。现状（2026-11-24）逐项如下，
这是 F4 落地迁移/抢占时的对照清单：

| 阻塞原语 | 现状 | 位置 |
|---|---|---|
| `chan` 发送（满）/ 接收（空）| 有其它可运行执行体 → **让出**；否则若有 worker/thread 在跑 → 阻塞宿主线程；都没有 → trap | `interp` 的 `chan_send`/`chan_recv` |
| `select` | **让出**（重试语义）；只有定时分支且无其它执行体 → 睡到截止点 | `select_wait` |
| `join` | **让出**（`waiting_on` 标记），并在无其它可运行执行体时直接报错 | `fiber_join` |
| `cv.wait` | 有 worker/thread 在跑 → **阻塞宿主线程**；否则有其它执行体 → 让出；否则直接返回。**注意**：让出前必须释放 `unique_lock`（cv 语义），而当前 `cv_wait` 不碰锁——直接改让出会导致「持锁让出 → 对方抢不到锁」的死锁。**已修复**（FEAT-F4-LOCK-001）：`unique_lock` 的句柄就是 mutex 句柄，`lower` 的 `cv_wait` 降级在谓词循环里于 `Rt::cv_wait` 前后各插一次 `mutex_unlock`/`mutex_lock`——等待者不再持锁，唤醒方可正常抢锁。**并已改为优先让出**（同属 FEAT-F4-LOCK-001）：有其它可运行执行体时压回 `(cv, 0)` 并 yield，单执行体才退回阻塞宿主线程 | `cv_wait` |
| `memory.atomic.wait` | **fiber 场景已让出**（参数压回栈 + `call` 回退重放，FEAT-F4-YIELD-001）；thread 执行体里没有其它可运行执行体，仍阻塞宿主线程 | `atomic_wait` |
| `futex`（线性内存） | **有其它可运行执行体时已让出**（参数压回栈、不推进 pc → 重放本指令）；单执行体仍阻塞宿主线程 | `futex_wait` |
| `std::thread::sleep` 等定时 | **阻塞宿主线程** | `after`/`select` 定时分支 |
| GC STW 停车 | 阻塞 worker 线程（**设计必要**：所有 worker 必须停在同一 epoch）| `gc_park_sem_` |

**这些路径现在都可观测**：每次阻塞宿主线程都会累加 `SharedState::blocked_host_waits`，
`cupel --stats` 打印「阻塞宿主线程 N 次」。纯计算脚本为 0——这就是 F4 改造前后的对比基线
（`FEAT-F4-OBS-001`）。

实测（`FEAT-F4-OBS-002`）：**多 fiber + 有缓冲通道**的脚本（收发都会遇到满/空）计数同样为 **0**——
说明通道路径确实是把执行体挂起，而不是让线程睡下去。所以上表里「需要改造」的只剩
`cv.wait` / `atomic.wait` / `futex` / 定时睡眠四类。

结论：**通道/select/join 已经是「让出」**（F4-b2c 的成果），而 `cv.wait`、`atomic.wait`、`futex`、定时睡眠
仍是「阻塞宿主线程」。要改造成让出，前置条件相同：**调度器侧保存「挂起指令 + 参数」**
（现有让出点靠返回值栈位重放指令，这些原语没有那个槽位）。
## 7. F4 仍是 FAIL 的证据（2026-11-24）

F4 的验收要求（初稿 §6.10）是「真 M:N：迁移 + 抢占 + TSan 绿 + 8 核 ≥6.5×」。
下面每一条都是**当前未满足**的硬证据，登记在 `TODO.md` 的 FAIL 区与 `docs/deviations.md`：

| 要求 | 现状 | 证据 |
|---|---|---|
| 运行中执行体迁移 | ❌ 未实现 | 执行体固定在提交它的 worker 上跑完；空闲 worker 只偷「未开始」的任务 |
| 抢占 | ◐ **有量子安全点** | 每 1024 条指令检查一次「是否该让出」（FEAT-F4-QUANTUM-001）：纯计算循环也能被打断，让出时 pc 不动、恢复后重放本条指令。仍不是 OS 级时间片抢占（检查粒度是「指令数」不是「时间」），且只在有其它可运行执行体时才让出 |
| TSan 绿 | ⚠️ 仅 Linux | Windows/MSVC 没有 TSan，本机不能跑；只能靠 Linux CI |
| 8 核 ≥6.5× | ❌ 本机未达标 | 本机 6P+8E+2LP 异构核：1 worker 6.05s / 2 worker 3.99s / 4 worker 5.10s / 8 worker 9.31s（`docs/internals/performance.md`），异构核调度使扩展曲线非单调 |
| futex wait | ⚠️ 阻塞宿主线程 | 尚未实现为「执行体让出 + 由调度器唤醒」 |

结论：语言表面完整、并行能跑，但**还不是 M:N**；这些项完成前 F4 保持 FAIL，不得宣称达标。
## 9. 让出改造的设计（`atomic.wait` / `cv.wait` / `futex`）

现状障碍（§8 已记录）：这三类原语**返回 void**，参数没有返回值栈位，让出后无法重放指令；
而 `chan`/`select` 能重放，是因为它们有返回值槽可以承载参数。

**方案：执行体级挂起表**

```cpp
struct PendingWait {
    std::uint32_t kind{0};       // 0=无 1=atomic_wait 2=cv_wait 3=futex
    std::array<std::uint64_t, 4> args{};
    std::uint8_t argc{0};
    std::uint32_t rewind_pc{0};  // 当前指令的**起始** pc（不是下一条）
};
```

让出时（指令分派处）：`ctx.pending = {kind, args…, rewind_pc}` 并置 `yield_requested`。
恢复时（调度器把执行体重新放回运行队列之前）：把 `args` **逆序**压回操作数栈、
`ctx.pc = pending.rewind_pc`、清空 `pending`——于是恢复后执行的就是**同一条指令**，
此时值可能已变或 notify 已发生，于是正常返回。

**前置条件（按顺序）**

| # | 条件 | 现状 |
|---|---|---|
| 1 | 解释器能在每条指令前记录「起始 pc」 | ✅ **已确认可行**：主循环是 `const auto ins = fr.fn->code[fr.pc]`（取指）→ 处理后 `++fr.pc`。让出发生在 case 内、`++fr.pc` 之后，所以回退值就是 `fr.pc - 1`；不需要改循环结构 |
| 2 | 挂起参数不参与 GC | 成立：参数是标量（global 下标 / 期望值 / 超时）|
| 3 | 唤醒路径能把执行体重新入队 | 初期用**轮转重试**（恢复后重查条件），不引入等待队列 |

**验收标准**

- `blocked_host_waits` 在并发基准里从 N 降到 **0**（`--stats` 可看）；
- 现有 27 项门禁全绿；
- 单执行体场景不需要让出（没有其它可运行执行体时仍可阻塞宿主线程或直接 trap）。

## 10. 执行体迁移的可行性清单（F4 前置，2026-11-24）

迁移 = 把一个 `ExecCtx`（fiber/线程的全部解释器状态）从 worker A 搬到 worker B。
先核对**数据结构里有没有不可搬迁的东西**（指向栈内存的裸指针、线程局部地址等）。

### 10.1 `Frame`（调用帧）

| 字段 | 类型 | 可搬迁 | 理由 |
|---|---|---|---|
| `fn` | `const wasm::Func*` | ✅ | 指向 `module_.funcs`，模块级只读、所有 worker 共享 |
| `pc` | `u32` | ✅ | 纯索引 |
| `local_base` / `ctrl_base` / `stack_base` | `u32` | ✅ | 相对 `ExecCtx` 的**下标**，不是地址 |

### 10.2 `ExecCtx`（执行体状态）

| 字段 | 可搬迁 | 说明 |
|---|---|---|
| `stack` / `stack_tags` | ✅ | `vector<uint64_t>` / `<uint8_t>`，值语义 |
| `locals` / `local_tags` | ✅ | 同上 |
| `ctrls` / `frames` / `handlers` / `exns` | ✅ | 全值结构（见下） |
| `pending_callbacks` | ✅ | `{func, vector<uint64_t>}`，纯值 |
| `trap` / 各类 `bool`/`u32` | ✅ | 标量 |

### 10.3 内含指针的两个结构（都指向**模块**，不是栈）

| 结构 | 指针字段 | 指向 | 结论 |
|---|---|---|---|
| `Handler` | `const wasm::CatchTable* table` | `module_` 里的捕获表（只读） | ✅ 可跨 worker |
| `Frame` | `const wasm::Func* fn` | `module_.funcs`（只读） | ✅ 可跨 worker |

**结论：`ExecCtx` 里没有指向「本线程栈内存」的裸指针**——迁移的**数据结构障碍不存在**，
整份 `ExecCtx` 可以 move 到另一个 worker。

### 10.4 迁移还剩下的两个真问题

1. **调度器**：现在的 fiber 队列是「main 跑完再按顺序跑」，需要改成 per-worker 的 work-stealing 队列，
   并支持「把队列里的 `ExecCtx` 交出/取回」；
2. **GC 根**：`ExecCtx` 的 `stack`/`locals` 是 GC 根。迁移后根会出现在「另一个 worker 的 ctx」里，
   STW 的根扫描必须覆盖**所有 worker 的当前 ctx + 队列里待跑的执行体**——这就是 F4 与「多线程 GC」
   必须一起做的原因。

### 10.5 现状：单 worker 内的「执行体换入换出」已经具备

`switch_to_runnable()` 做的就是一次换出 + 换入：

```cpp
save_current_fiber();          // ctx_ → fibers_[cur].ctx（move）
auto& f = *fibers_[target];
ctx_ = std::move(f.ctx);       // fibers_[target].ctx → ctx_（move）
f.ctx = ExecCtx{};             // 源槽清空
```

加上 `take_fiber`/`adopt_fiber`（FEAT-F4-MIGRATE-001），**在同一个 worker 内部把执行体摘出、放进另一个槽、
再装回来**这条链路是通的。缺的不是「怎么搬状态」，而是「搬到另一个 worker」。

### 10.6 跨 worker 队列的下一层障碍

要让执行体跨 worker，需要一个**共享的待取队列**（work-stealing 的 victim 队列），而它必须放在
`SharedState`（所有 worker 共享）里。但 `FiberState` 目前是 **`Vm` 的私有嵌套类型**：

```cpp
class Vm { struct FiberState { ... }; std::vector<std::unique_ptr<FiberState>> fibers_; };
struct SharedState { ... };  // 不认识 FiberState
```

**所以跨 worker 队列的第一步是把 `FiberState` 从 `Vm` 里提出来**（变成 `interp` 命名空间的独立类型），
这样 `SharedState` 才能持有 `std::deque<std::unique_ptr<FiberState>>` 并让 worker 用原子/信号量竞争取走。

**2026-11-24 实测：不能「整段剪切」**

`ExnObject`（139 行）到 `FiberState`（283 行）之间**夹着 `Vm` 的方法声明**（`match_catch`、
`host_file_is_open`、`gc_mark_roots_of` 等）和 `CtrlFrame` 等类型——一次性剪切会把它们一起搬出类外，
编译报出「非成员函数上不允许修饰符 / Vm 未声明」等一串错误。改动已回退。

**正确的做法**：逐个小块搬，每搬一个就编译一次——顺序应为
`CtrlFrame` → `ExnObject` → `Handler` → `Frame` → `PendingCallback` → `ExecCtx` → `FiberState`，
每次只切「结构体定义」本身，绝不跨越中间的成员函数声明。

**2026-11-24 补充：连搬两个也会出错**

搬 `PendingCallback` + `ExecCtx` 时（一次两块）编译报 `CtrlFrame 未声明`——因为插入点选在了
`CtrlFrame` 注释锚点**之前**，`ExecCtx` 于是用到了尚未定义的 `CtrlFrame`；改成插到 `Frame` 之后，
又因为剪切边界算错产生语法错误（`意外的标记 struct`）。

**教训**：一次只搬**一块**，且插入点必须选在它**所有依赖之后**。已交付的四块
（`CtrlFrame`/`ExnObject`/`Handler`/`Frame`）是逐块搬成功的；剩下三块也必须一块一块来。
改动已回退，编译与 27 项门禁保持绿。

### 10.8 三次尝试后的结论：换策略

| 尝试 | 做法 | 结果 |
|---|---|---|
| 1 | 整段剪切（`ExnObject` 到 `FiberState`）| 把 `Vm` 的方法声明一起搬走 |
| 2 | 两块一起搬（`PendingCallback` + `ExecCtx`）| 插入点在依赖之前 / 剪切边界算错 |
| 3 | 单块搬 `ExecCtx`（大括号配平）| `Frame` 锚点匹配错，语法错误 |

四块**无依赖的小结构**搬成功了（`CtrlFrame`/`ExnObject`/`Handler`/`Frame`），但 `ExecCtx` 与
`FiberState` 位于 `Vm` 类中部、与成员函数声明高度交错，**靠文本切边界不可靠**。

**换策略（下一轮从这两条里选）**：

1. **人工精确定位**：用 `read` 把 `ExecCtx` 所在行号区间逐行确认（含前后各 5 行的真实内容），
   再手工写 `edit` 的 `old_string`（而不是脚本算边界）——慢但可靠；
2. **不搬类型**：`SharedState` 里用 `std::deque<void*>` 存 `FiberState*`（所有权仍由各 worker 的
   `unique_ptr` 持有），跨 worker 交接时只传裸指针 + 明确的「所有权转移」协议——丑，但**完全不动类型布局**。

本项（跨 worker 队列）在 F4 里属于「运行中迁移」的前置；如果连续两轮仍不能稳定推进，
我会把 F4 的剩余部分（迁移 + 抢占 + 8 核扩展性）整理成**书面豁免申请**交给你决定。

### 10.9 待取池：已改用 MPMC 无锁队列（用户提供）

`SharedState::steal_pool` 现在是 `mpmc_queue<void*>`（Michael-Scott 链表 + `std::atomic<std::shared_ptr<node>>`），
替换了原先的 `deque + mutex`。按用户指点补了两个方向：

| 方法 | 语义 | 使用方 |
|---|---|---|
| `pop()` | 头部取（FIFO）| 偷执行体的 worker |
| `pop_back()` | 尾部取（LIFO）| victim 自己（缓存友好）|
| `pop_chunk` / `pop_back_chunk` | 批量取 | 减少 CAS 竞争 |

**⚠️ 已放弃该实现（用户判断，2026-11-24）**：`mpmc_queue` 基于 `std::atomic<std::shared_ptr<node>>`，
而**这个特化在 MSVC 上是用锁表实现的、不保证 lock-free**（libstdc++/libc++ 的 `atomic<shared_ptr>` 也
并非处处无锁）。用一个「看起来无锁、实际有锁」的容器，既没换来性能，又增加了一层隐藏同步——
与选用它的初衷（避免锁竞争）相悖。**已整体回退**：模块文件删除、`SharedState` 恢复原状、主门禁 27/27。

**✅ 最终决定：低频路径用互斥量（`deque + mutex`）**

依据来自一次系统性调研（文献 + 独立基准 + 自家实测），结论是「单队列低争用追平 mutex」在文献里**不存在**：

| 来源 | 关键数据 |
|---|---|
| 独立基准（moderncpp.dev，2026）| **1 线程：`mutex + deque` 64.1M ops/s**，moodycamel 35.8M、boost::lockfree 23.9M、folly 19.1M；2 线程 mutex 崩到 4.2M，moodycamel 9.1M |
| 原文结论 | 「如果你 90% 以上的加锁是无争用的，无锁队列帮不了你」；「无锁的优势不在吞吐，而在 p99.9 尾延迟」|
| CMP（arXiv 2511.09410）| 高争用有效，但保护窗假设线程停顿有界，**弱于 hazard pointer 的严格 0-UAF** |
| LCRQ / wCQ | 收益都在高争用区间；低争用仍要 3–5 次原子操作 |

自家实测（LCRQ + hazard pointer + 对象缓存版）与之完全对应：

| 场景 | 结果 |
|---|---|
| 单线程 push/pop | mutex 37.9/13.6 ns，LCRQ 59.2/38.9 ns（**mutex 快 1.6×/2.9×**）|
| 2–4 线程单队列 | 0.18–0.50×（mutex 仍占优）|
| 8 线程争用 | 入队 **1.74× 反超** |
| **线程池端到端 4/8/16 线程** | **1.62× / 3.13× / 4.20×** |

**为什么这对我们是合理选择**：`steal_pool` 的交接只发生在「worker 空闲或负载不均」时，频率远低于每次让出；
热路径（`switch_to_runnable`）完全不碰它。用互斥量换来的简单性，比一个「看起来无锁、实际有锁」的容器
（`atomic<shared_ptr>` 在 MSVC 就是锁表）更诚实。

**若将来真要在高争用区间做优化**：应当上**有界环形 MPMC**（Vyukov：定长 `vector` + 原子 head/tail + 序列号防 ABA），
而不是链式 + 引用计数——前者内存连续、无动态分配、两端取天然支持。

### 10.7 落地顺序（建议）

| 步 | 内容 | 可验证 |
|---|---|---|
| 1 | `FiberState` 提到命名空间层（纯重构，不改语义）| 396 用例全绿 |
| 2 | `SharedState` 加 `std::deque<std::unique_ptr<FiberState>> steal_pool` + 计数信号量 | 单测：push/take |
| 3 | worker 在本地队列空时去 `steal_pool` 取 | `--stats` 的 `worker_id` 变化 |
| 4 | GC 根扫描覆盖 `steal_pool` 里的执行体 | GC 压力测试 |

## 11. 迁移的最后一步：`resume_fiber`（设计，未实现）

前面几步已经就位：`ExecCtx` 可搬迁（无指向栈的裸指针）、队列是 `unique_ptr`（可交出）、
`take_fiber`/`adopt_fiber` 接口、`SharedState::steal_pool`（`deque + mutex`，低频）。

**还差的一步**：让 worker 在空闲时把池里的执行体**接着跑下去**。当前 `Vm::invoke(func_index, args)`
是「按函数索引新建一个执行体并跑到返回」，而 stolen 的执行体是**已有 `ctx`（pc、帧、操作数栈）**，
不能走 `invoke`。

### 11.1 需要的新入口

```cpp
/// 把已有执行体的状态装进 ctx_ 并继续执行，直到它让出/结束。
auto resume_fiber(FiberState& f, RunOptions opt) -> Result<std::uint64_t>;
```

实现要点（按现有代码结构）：

1. `ctx_ = std::move(f.ctx)`；`f.ctx = ExecCtx{}`（与 `switch_to_runnable` 同一手法）；
2. 让 `exec(...)` 支持「ctx 已就绪、不需要重新压帧」的入口——现有 `exec` 会自己建首帧，
   所以要么加一个 `exec_resume()` 变体，要么给 `exec` 加 `bool ctx_ready` 参数；
3. 跑完/让出后把 `ctx_` 装回 `f.ctx`（`save_current_fiber()` 已做）。

### 11.2 接到 worker 的关键改动

`thread_spawn` 里 worker 的 lambda 现在是：

```cpp
shared->workers_active.fetch_add(1);
(void)worker->invoke(fidx, argv);     // 跑完就准备退出
```

改成：

```cpp
do {
    (void)worker->invoke(fidx, argv);
    // 还有别的 worker 在跑、且池里有执行体 -> 接着跑（这就是「迁移」）
    if (auto* stolen = worker->steal_take()) {
        auto owned = std::unique_ptr<FiberState>(stolen);   // 所有权从池转移过来
        (void)worker->resume_fiber(*owned, {});
        fidx = 0; argv = {};                                 // 后续循环不再走 invoke
        continue;
    }
    break;
} while (true);
```

### 11.3 为什么这一步比前面都危险

- `exec()` 是解释器主循环，**任何**「从非零起点继续」的改动都要面对：`frames`/`ctrls`/`handlers` 的基数、
  异常展开的边界、GC 安全点；
- 迁移过来的执行体，其 `globals` 视图（`base_globals_` vs `is_thread`）必须与目标 worker 一致；
- 失败时的回滚很难：跑到一半的 ctx 既不在原 worker、也不在新 worker。

**建议**：先只做「**空闲 worker 接手**」（不抢占、不迁移运行中的），这是迁移的安全子集；
`resume_fiber` 跑通后，再考虑「运行中让出 → 交出」的完整迁移。

### 11.4 实测障碍：`exec()` 开头无条件清空 ctx

`Vm::exec`（`cupel.interp.cppm:4881`）一进来就是：

```cpp
ctx_.stack.clear(); ctx_.stack_tags.clear(); ctx_.locals.clear();
ctx_.local_tags.clear(); ctx_.ctrls.clear(); ctx_.frames.clear();
ctx_.handlers.clear(); ctx_.exns.clear(); ctx_.trap.reset();
stats_ = {}; gc_tick_ = 0;
gc_join();
```

也就是说：**任何**执行入口都会先把上一个执行体的状态清干净。`resume_fiber` 若直接调 `exec`，
刚装进去的 ctx 会立刻被清空。

**精确改法（下一步）**：给 `exec` 加一个 `bool ctx_ready = false` 参数：

- `false`（默认，现有全部调用点）：保持上面的清空逻辑不变；
- `true`：跳过清空，也不建首帧，直接从 `ctx_.frames.back().pc` 继续主循环；

`resume_fiber` 用 `true` 调用它。这个改法只动入口一段，**不影响现有任何路径**（默认参数），
可以用 397 个用例 + 27 项门禁兜住。

## 12. F4 剩余工作：接入 worker 的前置是「GC 数据面线程安全」

迁移链路已经全部就位：

| 组件 | 状态 |
|---|---|
| `ExecCtx` 可搬迁（无指向栈的裸指针）| ✅ §10.1–10.3 |
| 队列用 `unique_ptr`（可交出）| ✅ 83a748d |
| `take_fiber` / `adopt_fiber` | ✅ dc256a9 |
| 共享待取池（`deque + mutex`，低频）| ✅ e50ff1f |
| `exec(..., ctx_ready=true)` 跳过清空/建首帧/队列重建 | ✅ b5eb4db |
| `ctx_ready` 时跳过 GC **全局**初始化（保住主执行体的 finalizer 队列）| ✅ aa22ecf |
| `resume_fiber`（含 `globals` 视图匹配）| ✅ 本轮 |
| `steal_and_resume`（池空返回 false）| ✅ b5eb4db |

**还差两步**：

### 12.1 前置：GC 数据面线程安全（✅ 2026-11-25 已完成）

`SharedState` 里的 GC 数据面（对象表/索引/自由表/finalizer 队列）是共享容器，原先由**每 Vm 一份**的
`gc_thread_->mu` 保护——等于没有保护：两个 worker 并发分配就是两把不同的锁改同一个 vector，
实测堆损坏（§"2026-11-24 新证据"）。现已改为 `SharedState::gc_mu` 唯一锁（`gc_thread_->mu` 删除），
并删除「线程体禁止分配 图类型」的编译期拒绝（原 GUARD-001/002），改用正向回归
FEAT-F4-GC-001/002（`Tests/Unit/lang/scheduler_test.cpp`）。

仍存的边界：多线程 GC 协同（每线程根/并行标记/原子屏障）未落地，worker 活跃期间 GC 只记 deferred；
`gc_mu` 是一把全局递归锁（AGENTS §0.1 例外，已登记 `docs/deviations.md`），TLAB 排在多线程 GC 之后。

**当初评估的三种方案**（留档）：

1. **worker 不分配**：接手执行体时设一个「禁止分配」标志——语义受限，且接手的就是任意脚本代码；
2. **GC 数据面加锁**（一把大锁）：采用此方案。每次分配都要加锁，但单 worker 下是同一把无争用锁，
   与改造前成本相同；跨 worker 的争用只在真正并发分配时出现；
3. **分区 GC**：每个 worker 一段独立堆区（需要写屏障/分区表）—— 多线程 GC 落地时的正解。

### 12.2 之后：worker lambda 接入

```cpp
(void)worker->invoke(fidx, argv);
while (worker->steal_and_resume(interp::RunOptions{})) {
    shared->gc_epoch.fetch_add(1, std::memory_order_release);
}
```

### 12.3 最后：抢占与 8 核扩展性

- **抢占**：需要在主循环的安全点检查「是否被要求让出」，与现有的 `quantum_left_` 协作式机制结合；
- **8 核 ≥6.5×**：本机是 Intel Core Ultra 7 155H（6P+8E+2LP 异构核），**测量不可靠**；
  这一条只能靠 Linux CI 或同构多核机器验证 —— 属于**环境限制**，不是实现问题。


## 14. 真 M:N 的分区堆设计（对齐 Go，2026-11-25；禁止 GIL 式全局分配锁）

**硬约束（用户要求）**：不允许出现"一把全局锁保护分配/回收"的设计；真·多线程性能对标 Go。
验收（可复现、已入 `bench/`）：
- `bench/diag/thread_alloc_scaling.cc2`（8×100k 次 图类型 分配）4 worker **≥2.5×**（当前 1.15×，因为一把全局锁）；
- `bench/diag/thread_scaling_independent.cc2`（8×200k 局部计算）在同构核 8 核 **≥6.5×**（§6.10）；
- 分配热路径（`host_alloc`/`gc_alloc` 快路径）上**不出现**任何全局同步原语；worker 数增加时分配吞吐应近线性。

**现状差距**：GC 数据面（对象表/索引/自由表/arena）都在 `SharedState` 上，由 `gc_mu` 一把递归锁保护；
`host_alloc` 每次分配都取它，`memory.grow` 还会搬移整个线性内存缓冲（另一个 worker 的 span 立刻悬垂）。

**设计（分四阶段，每阶段单独验收）**

| 阶段 | 内容 | 验收 |
|---|---|---|
| A（下一步）| **分区堆**：每个 worker 一个 `GcPartition`（bump arena + 分块对象表 + 自由表 + 统计）；线性内存先在容量内增长、**不搬移**（阶段 A 的第一个前置；本轮试做后发现会破坏接口对象构造，已回退，见 deviations 2026-11-25）| 分配路径无全局锁；4 worker alloc 扩展 ≥2.5× |
| B | **并行标记**：每 worker 一个 mark stack + work stealing，SATB 屏障写**本地**缓冲、批量发布；标记只读已被安全点固定的分区 | 标记吞吐随 worker 数增长；GC 高压测试全绿 |
| B（**并行标记已启用**，2026-11-27）| 根快照按 Vm **分片**、灰色队列跨 Vm **偷取**、全局 STW 归属（CAS）、停车按轮次握手（`gc_stw_seq`/`parked_seq`）、STW 扫 Vm 快照、退出中的 Vm 用 `leaving` 跳过、**SATB 屏障接线**（句柄成员写前调 `gc_barrier`；原先 lower 零发射点）、屏障**本地批量发布**（每 Vm 64 条一批，不再逐次取 `gc_mu`）、停车只用于拍快照——标记阶段先放开停车者再 join，才能真正与 mutator 并发 | 已证：`concurrent_starts > 0`、`mark_steals > 0`、`barrier_calls > 0`（FEAT-GC-024/025）；ctest 与 build/asan 各 27/27；`assist_calls > 0`（mutator 分摊标记，实测 1 万+ 次/8.9k 次标记）。`mark_by_others` **不作为判据**：实测（20 万活集、147 轮并发标记）它恒为 0——assist 取到的对象都已被标记线程标过（共享队列始终为空），"别人标记的白对象数"自然为 0 |
| C | **并发清扫**：各分区自行清扫，释放的块先回本地自由表（有界跨线程回收，参考 Go mcentral 的批量化）| 清扫不停顿 mutator；RSS 不随 worker 数膨胀 |
| D | **TLAB**：per-P 分配缓冲，把 bump 游标放进线程局部，跨分区回收走批次 | 分配 ns/op 与单线程持平 |

**关键数据结构（阶段 A）**

```cpp
struct GcPartition {              // 每个 worker 一份，放在 SharedState 的预创建数组里
    std::recursive_mutex mu;     // 只保护**本分区**；分配恒无争用
    std::uint32_t arena_cur, arena_end;   // 本地 bump
    std::vector<GcObject> objects;        // 分块后改为 chunk 数组（阶段 B 免锁发布）
    std::vector<std::uint32_t> free;      // 本地自由表
    std::uint64_t live_bytes, alloc_since;
};
```

- **handle → 分区**：handle 是线性内存偏移，16 KiB 页属主表 `page_owner[handle >> 14]`（`std::atomic<uint8_t>`，
  分配时 release 发布、标记时 acquire 读取）；一张 256 KiB 的表覆盖 4 GiB。
- **锁序**：分区锁 → `gc_mu`（`gc_mu` 只保护 finalizer 队列/灰色队列/根集，**绝不**在持 `gc_mu` 时取分区锁）。
- **绝不**：在分配热路径上取 `gc_mu`；用一把锁保护所有分区；搬移线性内存。

**与 Go 的对应关系**：`GcPartition` ≈ P 的 mcache；分块对象表 ≈ spans；本地自由表 + 有界跨分区回收 ≈ mcentral；
并行标记 + 安全点 ≈ Go 的 concurrent mark。**不做** Go 的写屏障整页翻转（我们是标记-清除，不是三色混合屏障）。

## 13. 交接策略：谁在什么时候把执行体放进池（F4 的最后一环）

**现状**：worker lambda 已经会 `steal_and_resume`（空闲时从池里取执行体接着跑），多线程并发也已实测
（两个 `thread::spawn` 的输出确实交错）。但 `--stats` 显示**切换 0 次**，原因很直接：

```
steal_push 的调用者：0 个
```

**池一直是空的**。所以「能接手」不等于「真的接手」——还需要一个**把执行体放进池**的策略。

### 12.9 worker Vm 的延迟销毁（2026-11-27）

GC 的根扫描持有 `Vm*` 快照、标记线程还会去偷其它 Vm 的灰色队列。worker Vm 若在任务结束
时立刻析构，这两条路径都可能读到已释放内存（ASan 实测 `gc_start_async` 里读 `v->gc_thread_`
→ heap-use-after-free，约两次跑一次红）。

修法是**运行期不析构**：worker Vm 任务结束、`VmScope` 注销之后，被退役进
`SharedState::vm_graveyard`（`Vm::retire_into`，`graveyard_lock` 保护，每个 thread 任务一次）；
只有"无活跃 worker、无 STW、标记 `phase == 0`"时，才在安全点（每 64 tick）或一次 `run()`
结束时真正销毁（`Vm::drain_graveyard`）。可观测计数：`vm_retired` / `vm_reaped`（FEAT-GC-028）。

先试过三种"缩小窗口"的做法（等 `phase` 归零再注销 / 注销与拍快照同持 `vm_lock` /
新增 `gc_snapshot_active` 标志），都只是把窗口变小、关不死，已全部回退。

**残留**：墓地里的 Vm 各持一份模块副本，峰值内存随"同时退役的 worker 数"增长。
等 worker 池改成常驻 Vm（F4 下一步），这条延迟销毁可以整个删掉。

### 13.0 交接已打通（2026-11-27），但默认关闭：与"协作式顺序"存在语义冲突

`fiber f(args)` 创建的执行体现在会**包装成池任务**交给 worker 池（不再只躺在本地
`fibers_`）：worker 拿到任务后新建自己的 Vm、把执行体帧指针按**下标重定位**到本 Vm 的
模块副本（`fork_for_thread` 是按值复制模块，直接搬 `Func*` 会悬垂），然后跑完。
配套 `handoff_pending` 计数让 main 侧的通道接收知道"还有外部生产者在跑"。

**实测（`CUPEL_FIBER_HANDOFF=1`）**：
- `chan` 生产者/消费者示例正确（`sum = 30`）——执行体真的在另一个 worker 上跑；
- 但 `chan.fiber_runs_after_main` 失败：该用例断言"main 先跑完，fiber 的输出在它之后"，
  这是**协作式调度**的顺序语义；一旦执行体交给别的 worker 并发跑，这个顺序不再成立。

所以默认关闭。要不要默认开启不是一个纯实现问题，而是**语义选择**：

| 选择 | 后果 |
|---|---|
| 保持协作式（默认关闭） | 现有文档/用例的顺序语义不变；M:N 的"真并行"只在 `thread` 上体现 |
| 默认开启交接 | fiber 获得真并行；但"fiber 在 main 之后运行"这类顺序保证消失，相关用例与文档要按并发语义改写 |

决策权在用户（初稿 §6 同时要求"协作挂起"与 M:N，具体到顺序保证的措辞需要确认）。

### 13.1 为什么不能简单地在 spawn 时放进池

`thread::spawn` 走的是另一条路：它 `default_worker_pool().submit(...)` 一个 lambda，
worker 在自己的**独立 `Vm`** 上 `invoke(fidx, argv)` 跑一个新执行体——**没有本地队列**，
也就没有「多余的执行体」可以交出。

### 13.2 真正有「多余执行体」的是主执行体的 fiber 队列

```
fibers_[0] = main（正在跑）
fibers_[1..n] = 已经 spawn 但还没跑的 fiber
```

所以交接的自然形态是：**主执行体把 `fibers_` 里排队等待的 fiber 摘出、放进池**，
空闲 worker 取走并在自己的 `Vm` 上 `resume_fiber` 跑。

### 13.3 三种可选策略

| 策略 | 做法 | 风险 |
|---|---|---|
| A. **spawn 即交出** | `fiber f()` 创建后立刻 `take_fiber` + `steal_push` | 若没有空闲 worker，执行体在池里等待，`join` 可能永久阻塞 |
| B. **让出时交出** | 执行体让出（`yield`）且「有其它可运行执行体」时，把它放进池 | 需要区分「本 worker 还能跑」与「交给别人跑」 |
| C. **负载均衡** | 每个 worker 跑完后，若本地队列 > 1，把多余的放进池 | 需要 per-worker 本地队列（当前 worker 的 Vm 没有队列）|

### 13.4 建议先做 A 的受限版本

**只在「池里空、且有空闲 worker」时**把新 fiber 交出：

```cpp
// spawn 时：
if (shared_->workers_active.load() < worker_capacity() && steal_pool_size() == 0) {
    auto owned = take_fiber(idx);
    steal_push(owned.release());   // 所有权交给池
}
```

**验收**：`--stats` 的「执行体切换」或新增的「接手次数」> 0，且 `worker_id` 出现非零值。

**这一步做完，F4 的「迁移」才算真的发生**——前面所有工作都是打通「能不能搬」，这一步是「搬不搬」。

### 13.5 策略 A 的前置：`waiting_on` 曾存「本地下标」，已改为全局 id（✅ 已修）

**2026-11-25 修正**：上一版把 `waiting_on` 描述成「本地下标」是不准确的——它存的是 `join` 的 token，
且**只有 fiber 分支**会设置它（thread 分支在 2721 行直接 `done.acquire()` 阻塞，不设 `waiting_on`）。
但「跨 Vm 下标无意义」这个担忧是对的：fiber 被交给别的 worker 后，本地 `fibers_` 下标在那里指向完全不同的对象。

**已改**：

```cpp
std::uint64_t waiting_on{0};   // 目标执行体的全局 id（FiberState::id），跨 Vm 稳定
```

检查处统一走 `is_waiting_for_live(id)`：在本 worker 的 `fibers_` 里按 id 找；
**找不到就返回 false**（保守地把等待者当作「可运行」），避免「等待对象不在本地」导致活锁。

主 27/27、399 用例全绿。

（历史记录，已被上面的修正取代）`FiberState::waiting_on` 曾存**本 Vm `fibers_` 里的下标**（0 表示不在等）：

```cpp
std::uint32_t waiting_on{0};
// switch_to_runnable 里：
const auto t = f.waiting_on - 1;
if (t < fibers_.size() && !fibers_[t]->done) continue;   // 等的人还没结束 -> 跳过
```

一旦 fiber 被交给另一个 worker（另一个 `Vm`），**下标在新 Vm 里毫无意义**：
轻则跳到错误的对象、重则越界。`join()` 的语义会直接坏掉。

**修法**：`waiting_on` 改成**全局执行体 id**（`FiberState::id` 已经是全局唯一的），
检查处改为「在本 Vm 里按 id 找到那个执行体；找不到就当作『不在本 worker』——说明它被迁移走了，
此时保守地继续等待（或由主执行体统一判断）」。

### 13.6 本轮已修的一处（`fork_for_thread` 漏了 `base_globals_`）

```cpp
vm.globals_ = globals_;
// 缺：vm.base_globals_ = base_globals_;
```

`resume_fiber` 对 fiber 执行体设 `globals_ = base_globals_`，而 worker 的 `base_globals_` 是空的
——接手过来的 fiber 会**看不到任何全局变量**。已在 `fork_for_thread` 补上复制。

### 13.7 策略 A 的第三个前置：`join` 要能跨 worker 等待

前两个前置已修（`base_globals_` 复制、`waiting_on` 改全局 id）。推演「spawn 即交出」时发现第三处：

**问题**：fiber 被交给 worker 后，主执行体 `join` 它时——

1. `join` 先查本地 `fibers_[idx]`：**已经不在本地了**（`take_fiber` 摘走）；
2. 于是 `idx >= fibers_.size()` 成立 → 走「目标已完成」分支：`push(0)` 直接返回，**不等待**；
3. 结果：`join` 变成**空操作**，主执行体可能在 worker 还没跑完时就继续往下——**语义错误**。

**方案**：给执行体加一个**跨 worker 的完成信号**，交出时与执行体一起进池：

```cpp
struct FiberState {
    ...
    /// 完成信号：与执行体一起被交出/接手，`join` 方持有同一份 `shared_ptr`。
    std::shared_ptr<std::atomic<bool>> finished{};
};
```

- 创建时 `finished = std::make_shared<std::atomic<bool>>(false)`；
- 结束（`save_current_fiber` 置 `done = true` 处）时 `finished->store(true, release)`；
- `join` 时若目标不在本地，就**轮询** `finished`（配合 `yield` 让出），而不是直接返回；
- 交出方在 `steal_push` 之前把 `finished` 复制给一个「等待表」（主执行体持有的 `vector<shared_ptr<...>>`）。

这个方案不动现有语义：**没有迁移时** `join` 走的还是原来的本地路径；只有「目标被迁移走」才走轮询。

### 2026-11-28：协作取消与 entersyscall（§6.9）

- **`t.cancel()`**：检查点**复用**既有的"每 32 条指令"GC 批次（那里本来就在做 SATB flush / steps / assist），
  新增成本只有一次 relaxed 原子读 + 一个分支。实测（Debug，`bench/fib.cc2`，背靠背 A/B 各 5 次中位）：
  有检查点 **40.514 ms**、无检查点 **40.377 ms** → Δ **+0.34%**，在运行间波动（±3.5%）以内。
  取消延迟 ≤32 条指令（亚微秒级）。`park` 的 2ms 轮询也加了检查，所以取消能打断 park。
- **`t.blocking()`**：进入 `invoke_host` 时置 `blocking_active`，**只改 STW 的"等谁"不改"扫谁"**
  ——停车到齐判定把它计为已满足，根快照仍扫它。退出时 `gc_poll_stop()` 重新参与协议。
  实测：主线程触发 STW、另一线程在 blocking 里 sleep 300ms，停车等待从 **93 ms（等满 200 ms 超时）** 降到 **0 µs**。

两者都是**协作式**：卡在不可打断的宿主调用里的线程取消要等调用返回；`blocking` 是 self 语义、
只覆盖紧随其后的那一次宿主调用。
