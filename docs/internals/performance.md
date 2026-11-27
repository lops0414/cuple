# 基准观测（本机，非门禁）

日期：2026-11-21；平台 Windows / MSVC 18；`cupel-bench --iterations=3 --json`。
数字只用于观察趋势，不是初稿 §9.8 的门禁结论。

| 基准 | run_ns（中位） | steps | wasm 字节 | GC 总量 / 存活（字节） | GC 轮数 | RSS KB |
|---|---:|---:|---:|---:|---:|---:|
| `fib` | 57,207,800 | 229,859 | 331 | 0 / 0 | 0 | 9,508 |
| `gc_stress` | 112,419,900 | 355,049 | 552 | 80,016 / 80,016 | 2 | 9,928 |
| `binary_trees` | 223,745,200 | 622,510 | 607 | 131,056 / 131,056 | 2 | 9,996 |

说明：

- RSS 是进程工作集，含约 9.5 MB 的解释器/模块基线；同一进程内不同基准的差值是主要信号。
- `gc_stress` 每约 17.7 万条指令触发 1 轮 GC；`binary_trees` 每约 31.1 万条指令 1 轮。
- `gc_live_bytes` 是进程结束时仍未回收的堆字节；后续可在脚本末尾显式 `runtime.debug_gc()` 观察回收后归零。
- 复现：`build/tools/cupel-bench.exe bench/<name>.cc2 --iterations=3 --json`。

## 2026-11-25 复测：两个专门的扩展性基准（bench/thread_scaling_independent、bench/thread_alloc_scaling）

旧基准（`thread_scaling.cc2`）让 8 个线程对**同一个** shared 原子 `fetch_add`，测的是
cache line 争用；它不能回答"调度器能不能扩展"，也不能回答"分配路径有没有被全局串行化"。
为此新增两个**可复现**的基准（均已入 `bench/`）：

| 基准 | 每个线程做的事 | 共享写 |
|---|---|---|
| `thread_scaling_independent.cc2` | 8 × 200,000 次局部整数循环（`acc = (acc*31+i) % 1000003`）| 只写 1 次 `sink` |
| `thread_alloc_scaling.cc2` | 8 × 100,000 次 `Node()`（`@managed`，含字段写）| 只写 1 次 `sink` |

测量（`build/bench/tools/cupel.exe`，Release 无插桩；`CUPEL_WORKERS` 控制池大小；取 2 次最好值）：

| worker 数 | 独立计算 | 相对 1 worker | 并发分配（80 万次）| 相对 1 worker |
|---:|---:|---:|---:|---:|
| 1 | 318 ms | 1.00× | 45 ms | 1.00× |
| 2 | 181 ms | **1.76×** | 38 ms | 1.18× |
| 4 | 161 ms | **1.98×** | 39 ms | 1.15× |
| 8 | 203 ms | 1.57× | 54 ms | 0.83× |

**读数与结论**：

1. **独立计算**真的有并行（1.76×/1.98×），但离 §6.10 的 8 核 ≥6.5× 差得远；4 worker 之后
   不再上升、8 worker 回落。本机是 6P+8E+2LP 的异构核，Windows 调度会把线程放到 E/LP-E 核，
   绝对扩展比不能作为达标证据（需要同构核 Linux 复测）。
2. （已修，2026-11-26）**并发分配基本不扩展（≈1×），worker 越多越慢**——这是分配路径上的**全局串行点**：
   `gc_alloc` 全程持 `SharedState::gc_mu`（2026-11-25 为修堆损坏把锁从"每 Vm 一把"收拢成
   一把全局锁的**权宜之计**）。这与"真·多线程"的要求冲突，**不得**作为最终形态。
3. （2026-11-26 已落地阶段 A）分区堆：`GcPartition` 每线程一份（本地 bump arena + 分区对象表/索引/自由表），
   `gc_alloc`/`host_alloc` 不再有全局分配锁，分配路径也不再更新共享原子（统计改为分区求和）。
   **测量口径修正（重要）**：此前用 `cupel.exe` 端到端计时，把**编译期**（几十~几百 ms）也算进去了，
   并行部分被稀释。正确口径是 `cupel-bench --json` 的 `run_ns`（只含执行）。同机复测
   （`CUPEL_WORKERS=1/2/4/6/8/12`，`--iterations=3`，不钉核）：

   | worker | 独立计算 run_ns | 相对 1 | 并发分配 run_ns | 相对 1 |
   |---:|---:|---:|---:|---:|
   | 1 | 301.1 ms | 1.00× | 36.6 ms | 1.00× |
   | 2 | 269.2 ms | 1.12× | 22.3 ms | 1.64× |
   | 4 | 160.7 ms | 1.87× | 11.4 ms | **3.21×** |
   | 6 | 83.8 ms | **3.59×** | 7.95 ms | 4.60× |
   | 8 | 103.6 ms | 2.91× | 6.47 ms | **5.66×** |
   | 12 | 133.3 ms | 2.26× | 6.52 ms | 5.62× |

   **阶段 A 验收达成**：并发分配 4 worker **3.21×**（验收线 ≥2.5×），8 worker 5.66×。
   独立计算最好 3.59×（6 worker），仍低于 §6.10 的 8 核 6.5×——本机 6P+8E+2LP 异构核，
   超过 6 个 worker 后线程落到 E/LP-E 核上，曲线回落；该项仍需同构核 Linux 复测。
   下一步：阶段 B（并行标记/灰色队列无锁化）与 TLAB，并给独立计算找同构核数据。

### 阶段 A 落地时踩到的两个坑（值得记）

1. **锁序**：`gc_start_async` 最初在持 `gc_mu` 时去取分区锁，而 `gc_mark_handle`/清扫是"分区锁 → `gc_mu`"，
   反向持锁直接死锁（`cupel_unit_lang` 挂起 5 分钟）。已改为所有路径统一"分区锁 → `gc_mu`"。
2. **ABA**：`part()` 用 `SharedState*` 做线程局部缓存键，VM 反复创建/销毁后地址被复用，缓存命中**已释放**的
   分区 → 整份 lang 套件随机崩溃（0xC0000005）。改为用进程内唯一 `instance_id` 校验。

3. 因此 F4 的下一个必做项是**按 worker 分区的堆**：每个 worker 有独立的 bump arena +
   对象表/自由表/索引分区，分配只碰本分区（无全局锁）；GC 侧改为分区根扫描 +
   并行标记（worker 活跃时仍 defer，恢复单线程时补做）。做完后用上面两个基准复测，
   验收标准：`thread_alloc_scaling` 在 4 worker 时 ≥2.5×，且 `gc_mu` 不再出现在分配热路径。


### 该 job 的本地预演（2026-11-26）

CI 里那条 job 的每一步都在本机按同样命令跑过一遍（Windows 上是 `.exe`）：

```bash
cmake --preset bench && cmake --build --preset bench --target cupel-bench cupel
CUPEL_WORKERS=2 ./build/bench/tools/cupel-bench bench/thread_alloc_scaling.cc2 --iterations=2 --json
```

结论：`bench` preset 可配置、可构建；`--json` 输出能被 job 里的 `python3 -c` 取到 `run_ns`，
路径 `build/bench/tools/cupel-bench` 与 CI 脚本一致。**注意**：`bench` 预设的数值与
`build/`（Debug）不可比（本机预演里 1 worker 557ms vs 2 workers 132ms，量级与 Debug 完全不同），
所以扩展比只能**同预设内**横向比，不能跨构建类型对比。

## CI 里的可信扩展比（`perf-scaling` job，2026-11-26）

本机是 6P+8E+2LP 的异构核，6.5× 在这里不可能达成。为此在 `.github/workflows/ci.yml`
增加了 **`perf-scaling`** job：ubuntu-24.04（同构核）、`bench` preset（Release、无
sanitizer/覆盖率/LTO），对 `thread_scaling_independent` 与 `thread_alloc_scaling`
分别跑 `CUPEL_WORKERS=1/2/4`，用 `--json` 的 `run_ns`（只含执行）打印数值，再跑
`stw_park` 打印停车等待。

- 它**不是硬门禁**：runner 的核数不同，硬阈值会误报；它的作用是**沉淀可信数据**，
  供 §6.10 的 8 核 6.5× 验收与 TSan/扩展比讨论使用。
- 解读数据时仍遵守上面的公平性规则（任务数 = worker 数）。

## 扩展比测量的公平性规则（2026-11-26）

`thread_scaling_independent.cc2` 固定 8 个任务。**任务数必须等于 worker 数**才是公平比较：

- `CUPEL_WORKERS=8` + 8 任务：每 worker 恰好一个任务，理想加速比 8×（实测 2.91×，
  受本机 6P+8E+2LP 异构核限制）；
- `CUPEL_WORKERS=4` + 8 任务：每 worker 两个任务，makespan = 2 个任务，
  **理想加速比只有 4×**（实测 1.87×）；
- `CUPEL_WORKERS=6` + 8 任务：两个 worker 各跑 2 个任务，理想 8/2 = 4×（实测 3.59×）。

因此：本机 6.5× 目标只能在**同构核 + 任务数=核数**的环境上验收；拿 4/6 worker
的数据去对比 8× 会系统性低估。§6.10 的验收表必须按这条规则构造。

## 线程扩展观测（2026-11）

> 测量机：Intel Core Ultra 7 155H（Meteor Lake，**16 核 22 线程：6 P-core + 8 E-core +
> 2 LP E-core**，异构大小核），Windows 11，Debug 构建。异构核上"线程数 → 扩展比"
> 受 Windows 调度器把线程放到 E/LP-E 核的影响很大；下面的绝对数字只用于相对趋势，
> §6.10 的 8 核 6.5× 目标应在**同构核 Linux** 上验收。

同一总工作量（8×100,000 次 `atomic.fetch_add`；单线程版 `thread_scaling_1` 为
800,000 次）下，用 `CUPEL_WORKERS` 改变池大小（`--iterations=2`；绝对值只作相对比较）：

| worker 数 | `thread_scaling_8` run_ns | 相对 1 worker |
|---:|---:|---:|
| 1 | 6,049,817,800 | 1.00× |
| 2 | 3,987,277,500 | 1.52× |
| 4 | 5,102,997,300 | 1.19× |
| 8 | 9,314,539,400 | 0.65× |
| 22（默认）| 8,932,231,000 | 0.68× |
| 单线程脚本基线 | 6,020,498,700 | — |

结论：**并行度 2 时才有正扩展（1.52×），4 及以上反而变慢**。同一原子变量的
`fetch_add` 本来就是 cache line 串行点，这个基准只测"争用下的吞吐"，不是调度器扩展性。

为把"调度器"和"共享争用"分开，另测了一个**无共享写**的版本（8 个 thread 各自局部
累加 100,000 次，结束时经 chan 交回；临时脚本，未入 bench/ 以免拉长 CI）：

| worker 数 | 无共享写 run_ns（优化前）| 无共享写 run_ns（快路径后）|
|---:|---:|---:|
| 1 | 2,605,316,600 | 2,215,202,200 |
| 2 | 2,926,205,400 | — |
| 4 | 6,979,759,400 | 6,356,829,900 |
| 8 | 9,267,574,700 | 8,889,762,700 |

即使没有任何共享写，多 worker 仍不扩展。对照实验：
- 纯空任务（8 个 thread 立即返回）：1 worker 1.26ms / 8 worker 1.24ms —— 池的调度、
  唤醒、join 本身没有可测开销；
- 2 worker 各跑 400,000 次循环 = 2.75s，1 worker 串行跑 800,000 次 = 2.12s ——
  两核并行反而慢 30%，指向**解释器每指令的同步读/缓存行为或 CPU 拓扑**
  （本机 22 逻辑核，可能是大小核/SMT），而不是任务分发。

本轮已做的快路径（减少每指令跨核 RMW / 缓存失效）：
1. finalizer 队列增加原子长度（`gc_jobs_pending`），队列空时不碰锁；
2. `gc_deferred` 改为先 relaxed 读、只有为真才 `exchange`；
3. mutator 进度 `steps` 改为每 64 条指令批量发布；
4. `SharedState` 的高频原子字段（`workers_active`/`threads_pending`/`gc_deferred`/
   `gc_stop_request`/`gc_parked`/`gc_jobs_pending`/`park_ready`/`chan_lock`/
   `out_lock`/`mem_lock`/`vm_lock`）各自 `alignas(64)` 隔离 cache line；
5. **GC 事件纪元** `gc_epoch`：stop 请求 / deferred / finalizer 入队时 +1，执行体
   每指令只读它（relaxed），变化才进完整安全点。常态从"两次函数调用 + 4 次共享读"
   降到"一次只读原子 + 本地比较"；finalizer 运行期间仍每指令检查本地帧深度。
优化后 1 worker 从 2.61s → 2.22s（-15%）；4/8 worker 的绝对时间在本机波动很大
（复测 8.44s/10.24s），与异构核调度叠加，不能据此判断隔离的效果。

> 对照实验的解读修正："2 worker 各 400k 比 1 worker 800k 慢 30%" 不能单独归因于
> 解释器——本机是 6P+8E+2LP 的异构核，两个忙线程完全可能落到 E-core 上。
> 该实验只能说明"本机不适合做扩展比验收"，需要同构核环境复测。

§6.10 的“8 核 ≥ 6.5×”目标**未达成**，这是 F4-b2e 仍为 FAIL 的直接证据之一。
下一步需要：每指令安全点的共享字段按 cache line 隔离、按线程 TLAB 分片分配、
以及确认 CPU 拓扑对“2 线程各 400k”对照的影响，而不是继续调大 worker 数。

## join 等待期间的回收（2026-11-26）

**问题**：worker 自己的分配只会把 GC 记成 `deferred`（worker 活跃期不做并发回收），
而延迟回收的“补做”点原本只挂在主执行体的分配/安全点上。主执行体如果只是 `join` 等待、自己不分配，
整段并行执行里的垃圾就一直不回收：实测「worker 跑 30 万次 `Node()`、主线程只 join」——
**0 轮回收、存活 = 总量 = 343,728 字节**。

**走过的弯路（记录）**：先在 `join` 里改成 1ms 轮询服务回收——功能对（22 轮回收），
但把“立刻唤醒”的 join 变成最多 1ms 延迟，整份 lang 套件 27s → 39s，已回退。

**采用的做法**：`join` 阻塞前把 `SharedState::main_blocked_in_join` 置位（阻塞期间主执行体
不会 mutate wasm 状态，ctx 是稳定的），worker 的分配触发点判断
「`workers_active == 1` 且主执行体在 join」→ **不停车**直接做一轮完整回收
（`stw_owner_ = true` 绕开 deferred，无需停车，因为没有别的 mutator 要停）。

**实测**（同脚本）：**36 轮回收、存活 40,704 / 总量 2,400,000 字节**，STW 0 轮。
执行时间 212ms，与**单线程跑同一脚本**的 202ms 基本一致——也就是说这不是“变慢”，
而是从“0 回收、一直泄漏”回到和单线程相同的回收节奏（36 轮是 GOGC 目标 64 KiB 决定的）。

## 停止世界（STW）观测## 停止世界（STW）观测

`gc_stats()` 新增 `stw_wait_us`（最近一次停车到齐的微秒数）与 `stw_runs`；
`cupel-bench --json` 输出 `gc_stw_runs` / `gc_stw_wait_us`，文本模式打印
“STW 停车等待”。实现从 1ms 轮询改为**停车即通知**（`counting_semaphore`），
单元测试 `FEAT-GC-STW-001` 断言 worker 活跃时的等待 < 20ms（防退回轮询）；
本机基准（worker 长跑 + 主线程分配触发 7 轮 STW）实测等待为 0µs 量级。
Mark/Sweep termination 的 < 0.5ms 硬目标仍需专用基准复测，TODO 保留未勾选项。

**2026-11-26 复测（达标）**：新增专用基准 `bench/stw_park.cc2`（一个 worker 长跑分配保持
`workers_active>0`，主线程同时高频分配、反复越过 GOGC 目标），`cupel-bench --iterations=3` 实测
**48 轮 STW，`gc_stw_wait_us` 最近值 0 µs、历史最大 `gc_stw_max_us` 0 µs**（新加的 max 字段就是
防止"恰好很短的那一轮"掩盖问题）。RSS 8.5 MB、存活 332 KB、1680 万条指令。

**复测前提（2026-11-24 复核）**：`stw_runs` 只在「有 worker 在跑 **且** 主线程分配触发 GC」时才非零。
单线程脚本（`bench/gc_stress.cc2`，`gc_runs=2`）与纯计算多线程脚本（`bench/thread_scaling.cc2`）实测
`gc_stw_runs=0`、`gc_stw_wait_us=0`——**它们测不到 STW**，不能用来说明达标。要做 <0.5ms 的验收，
需要一个「worker 里持续分配 + 主线程反复触发回收」的专门脚本；现有 `FEAT-GC-STW-001` 只覆盖
「不退回 1ms 轮询」这一个下界。

## 编译时间基准（1MB 源码）

日期：2026-11-24；平台 Windows / MSVC 18 Release（`cmake --build --preset release`）。

**方法**：生成约 1 MB 源码（约 1.6 万个 `(i64) -> i64` 函数 + 50 个调用），用 release 构建的 `cupelc` 编译到 wasm，取 3 次中位数：

| 运行 | 耗时 |
|---|---:|
| 1 | 331 ms |
| 2 | 265 ms |
| 3 | 268 ms |
| 中位 | **268 ms** |

**阶段分解**（`cupelc --stats`，同一次 1MB 编译）：

| 阶段 | 耗时 | 占比 |
|---|---:|---:|
| 词法+语法（parse） | 29.6 ms | 11% |
| 语义（sema） | 28.1 ms | 11% |
| 降级+编码（lower） | **183.9 ms** | **69%** |
| 自校验（decode+validate） | 23.7 ms | 9% |

lower 是下一阶段优化的重点（每函数固定开销：帧槽/scratch 预扫描、指令发射、CodeBuilder 扩容）。
本轮试过的容器 reserve（Ast 名字/类型池、CodeBuilder raw、func_index/func_types）收益在噪声内。

**2026-11-24 优化：递归遍历去掉 `children()` 的临时 vector**

`Ast::children()` 每次调用都构造一个 `std::vector<NodeId>`；lower 的预扫描/递归里有 18 处这样的遍历，
205k 节点 × 多次全树递归 = 数十万次堆分配。改成直接走 `first_child/next_sibling` 后：

| 指标 | 优化前 | 优化后 |
|---|---:|---:|
| `prescan_imports` | 153.4 ms | **30.9 ms** |
| 函数声明 | 47.1 ms | **14.1 ms** |
| 函数体降级 | 61.1 ms | **38.9 ms** |
| lower 总计 | 183.9 ms | **~80 ms** |
| 1MB 编译总计 | ~265 ms | **~180 ms** |

仍未达到 -O1 的 120ms 预算；下一步：parse/sema 侧同样的 `children()` 分配、sema 的符号表查找、
以及自校验（20–26ms）在基准模式下可选。

**同一优化的第二批（sema 侧）**：sema 里 10 处 `for (auto c : ast_.children(...))` 递归同样改为
`first_child/next_sibling`，sema 从 35–38ms 降到 **23–25ms**；同时把 parse 阶段拆成
`lex`/语法两段（词法约 8ms，语法约 25–30ms）。当前 1MB 编译总耗时约 **150–170ms**
**2026-11-24 复核：中等规模源码的完整阶段剖面**

上面的 1MB 用例已经很大，日常开发更接近下面的规模。用同一套 `--stats`（现在 `cupel` 也会打印阶段耗时）测
5000 个 `(i64) -> i64` 函数 + 5000 次调用（331 KB，release 构建，3 次）：

| 阶段 | 耗时 | 占比 |
|---|---:|---:|
| 词法+语法（parse）| 8.8–10.3 ms | ~24% |
| 语义（sema）| 6.6–7.3 ms | ~18% |
| 降级+编码（lower）| **17.3–18.0 ms** | **~46%** |
| 自校验（decode+validate）| 4.9–5.0 ms | ~13% |
| **总计** | **~37–40 ms** | |

两点结论：

1. **降级仍是最重的一段**（~46%），但已不再是 1MB 用例里那种 69% 的压倒性占比——说明递归遍历那批优化在中等规模上收益更明显；
2. 按线性外推，1MB ≈ 120 ms，已经贴近 -O1 的 120 ms 预算；实际 1MB 仍是 150–170 ms，差额来自符号表规模效应（查找/哈希碰撞），
   这也是「单遍直发」（F5）最直接的收益点。
**2026-11-24 复核：lower 内部分段（`CUPEL_PROFILE_LOWER=1`，同一 331KB 输入）**

```text
[lower] prescan_imports=3.4ms declare=3.3ms bodies=10.0ms (prescan=3.0ms emit=5.0ms) encode=0.8ms
```

| 段 | 耗时 | 说明 |
|---|---:|---|
| `prescan_imports` | 3.4 ms | 整棵树找调用、登记导入 |
| `declare` | 3.3 ms | 5000 次 `declare_func` + `FuncType` 构造 |
| `bodies` | 10.0 ms | 每函数 2µs：预扫描 3.0 ms + 发射 5.0 ms |
| `encode` | 0.8 ms | 字节编码 |

**`--fast` 的实测收益（2026-11-24）**：Debug 构建下 331KB 源码 `check=102.1ms` → `--fast` 时 `check=0.0ms`，
总耗时约降 15%；产物字节完全不变（`FEAT-F5-DIFF-001` 的逐字节门禁守护）。
这是 F5 的**第一步**（跳过自校验），不是单遍直发——后者才是 120ms 预算的钥匙。

**结论：lower 内部没有单一热点**——四段各占 3–5 ms，发射摊到每个函数只有 1 µs（约 11 条指令）。

## 基准套件（`bench/`，2026-11-24，release 构建）

`cupel-bench <src> --json` 的实测（`iterations` 由脚本自身决定）：

| 基准 | 运行时间 | 指令数 | 吞吐 | 说明 |
|---|---:|---:|---:|---|
| `fib.cc2` | 2.45 ms | 229,859 | **94 M 指令/秒** | 递归调用密集 |
| `binary_trees.cc2` | 20.84 ms | 622,510 | **30 M 指令/秒** | 托管对象分配密集（GC 路径）|
| `method_call.cc2` | 51.25 ms | 5,000,055 | **98 M 指令/秒** | 方法调用密集（vtable 派发）|

**试过但无效的优化**（2026-11-24，已回退）：给 `gc_free` 加「最大空闲块」快速否定——
当 `gc_free_max < size` 时跳过 O(n) 扫描。`binary_trees` 基准 20.84 → 21.97 ms（在噪声内），
原因：free 列表多数时候为空，线性扫描本来就只有一次循环判断。**先测再改**避免了留下无收益的复杂度。

两点读法：

1. **调用与派发本身不慢**：`fib`（递归）与 `method_call`（vtable）都在 94–98 M/s，与纯算术同量级；
2. **分配是主要成本**：`binary_trees` 只有 30 M/s——每条指令背后可能是 `gc_alloc` + 初始化，
   优化内存分配路径（TODO §4 的 TLAB/slab）比抠指令更重要。


## 为什么暂时不做 TLAB（2026-11-24 的量化结论）

`gc_alloc` 里每次分配都要 `lock_guard shared_->gc_mu`。看起来像热点，但先算一下量级：

- `binary_trees` 共 `gc_total_bytes = 131,056`，按平均 40 字节/对象算约 **3,300 次分配**；
- 无争用下的 mutex 加解锁约 20 ns → 合计 **~66 µs**；
- 该基准运行 **20.84 ms** → 锁占比 **~0.3%**。

**单线程下锁不是瓶颈**。TLAB（每线程本地分配缓冲）只在**多线程同时分配**时才有意义——
2026-11-25 起多 worker 分配 `@managed` 已经合法（FEAT-F4-GC-001，锁已收拢到
`SharedState::gc_mu`），这条收益路径从「走不通」变成「可测但还没测」：需要先有
worker 各自高强度分配的基准（`bench/thread_scaling` 目前主要压原子与计算），再谈 TLAB。

结论：TLAB 仍排在「多线程 GC 协同」之后；在那之前做它属于「优化一条没有基准的路」。

## F5 的收益上限测算（2026-11-24）

问题：**单遍直发最多能省多少？够不够 -O1 的 120 ms？**

当前 331 KB / 5000 函数（Release）：`parse 9 + sema 7 + lower 18 + self-check 5 = 39 ms`；
1 MB 线性外推约 120 ms，实测 150–170 ms（差额来自符号表规模效应）。

单遍直发能消掉的部分：

| 段 | 现状 | 单遍直发下 | 依据 |
|---|---:|---|---|
| `parse` | 9 ms | ~6 ms | AST 物化（节点分配 + 树构建）约占 1/3；词法不能省 |
| `sema` | 7 ms | ~0 ms | 直发时没有 AST 可二次遍历，检查就地做在解析流里 |
| `lower` | 18 ms | ~15 ms | `prescan_imports`（3.4 ms）可省，emit 仍需 |
| `self-check` | 5 ms | 5 ms | 与 AST 无关，保留（或 `--fast` 跳过）|
| **合计** | **39 ms** | **~26 ms** | 省 **33%** |

外推到 1 MB：150–170 ms → **~100–110 ms**，**低于 -O1 的 120 ms 预算**。

**结论**：F5 的收益上限足够，120 ms 可达；代价是把语义检查从「二次遍历 AST」改成「解析时就地检查」，
这是本项目最大的一次架构改动（解析器要携带符号表与类型状态），也是它被登记为独立里程碑的原因。

这意味着继续在 slow path 上做微优化的收益上限很低；要把 1MB 编译从 150–170 ms 压到 120 ms，
需要的是 **F5 的单遍直发**（跳过 AST 物化与二次遍历），而不是再抠某个循环。


（parse 33 + sema 24 + lower 75 + check 24），距 -O1 的 120ms 还差一段，
主要剩余空间在 lower 的函数体降级（每函数三次预扫描遍历）与自校验。

## 互操作调用开销（§9.8 预算）

日期：2026-11-24；Windows Release 构建；工具 `tools/interop-bench.cpp`（`interop-bench`）。

测量方法：同一循环体跑 20 万次，分别测「基线（不调宿主）」「inline 调用 `bench::add`」
「handle 方法 `p.norm()`」，差值 / 次数即单次开销（5 次取中位）。

| 场景 | 首测 | 第一刀（预解析） | 第二刀（HostContext 复用） | 预算 | 结论 |
|---|---:|---:|---:|---:|---|
| inline 宿主函数调用 | 241.9 ns/op | 109.9 ns/op | **68.1 ns/op** | <10 ns | 未达标 |
| handle 方法调用 | 307.4 ns/op | 149.7 ns/op | **90.2 ns/op** | <25 ns | 未达标 |

原因（当前架构）：每次宿主调用走解释器外呼路径——参数逐个从栈搬到 ABI 数组、
`HostInvoker` 的 `std::function` 分派、返回值再搬回栈；这些都是逐调用固定成本。

**已实施的第一刀（2026-11-24）**：`bind_host` 时预解析全部 `cpp.*` 导入（限定名字符串与
`HostSymbol*` 缓存到导入下标上），实参改用栈上 `std::array`（>8 个才回退 vector），
去掉每次调用的 `std::format` 与 schema 线性查找 —— 开销减半。

**第二刀（2026-11-24）**：`HostContext` 的 6 个回调改为在 `bind_host` 时**构造一次**并缓存在
VM 上，每次调用只切换 TLS 指针 —— inline 109.9 → **68.1 ns/op**、handle 149.7 → **90.2 ns/op**。

剩余差距来自解释器 dispatch 本身（pop/push、导入分支、一次 `std::function` 间接调用）
与 try/catch。预算要求「近零调用开销」，只有把宿主调用在降级期绑定到固定导入索引、
直连 thunk（并去掉解释器循环的通用分发）才可能接近，属 F5/§9.8 的后续里程碑。

复现：

```powershell
cmake --build --preset release
build/release/tools/interop-bench.exe --iterations=200000
```

**自校验的代价**：`cupelc --no-self-check`（仅基准/离线用；CI 默认仍开启 decode+validate）
把 1MB 编译压到 **122–130ms**，即自校验本身约 24ms。含自校验的完整编译约 150–170ms，
所以 -O1 的 120ms 预算**仍未达标**——预算按完整编译（含自校验）计，不能靠关掉校验凑数。

**结论（诚实记录）**：

- 当前编译器只有 -O0（默认）与 `--opt`（-O1 级常量折叠），没有 -O2 档；
- 初稿 §26 的预算「-O1 ≤ 120ms」在 -O0 下就已 268ms，**未达标**；「-O2 ≤ 400ms」虽在数字内，但没有 -O2 档可对照，不能据此宣称达标；
- 待办：前端单遍直发（F5）、AST 物化开销削减、降低每函数固定成本（符号表/帧槽预扫描），达标前 TODO「编译时间预算」保持未勾。

**复现**：

```powershell
# 干净会话里 PATH 可能没有 ninja/cl，需显式指定（从 build/CMakeCache.txt 抄路径）
cmake --preset release '-DCMAKE_MAKE_PROGRAM=<ninja.exe>' '-DCMAKE_CXX_COMPILER=<cl.exe>'
cmake --build --preset release
cupelc build/bench_1mb.cc2 -o build/bench_out.wasm
```


## 同构核扩展比实测（2026-11-26，钉核 + 满频模式重测）

背景：此前我把“8 核 6.5× 达不到”归因为**本机异构核 + 全核睿频下降**，并说需要另找同构核机器。
用户指出这是偷懒——把 worker **钉到同一类核**就是同构环境，而且已开最高频模式。以下是重测结果。

### 方法

- `CUPEL_PIN_CPUS` 扩展为支持**显式 CPU 列表**（`2,3,...,9`；`1` 仍表示旧行为“worker i 钉 CPU i”）；
- 新增 1/2/4/6/12/16 任务基准变体（`bench/thread_scaling_Ntasks.cc2`），保证任务数 = worker 数；
- 全部用 `bench` 预设（Release）、`--iterations=21` 取中位数、每种配置重复 3 次。

本机拓扑（`GetLogicalProcessorInformationEx`）：**6 个 P 核**（0/1、10/11…18/19，含 SMT）、
**8 个 E 核**（CPU **2..9**，单线程）、2 个 LP-E（20/21）。

### 数据

钉到 8 个 E 核（8 任务）：

| 配置 | run_ns | 加速比 |
|---|---:|---:|
| W=1（8 任务串行，钉 CPU 2） | 343 / 343 / 334 ms | 1.00× |
| W=8（8 任务并行，钉 CPU 2..9） | 101 / 102 / 96 ms | **3.40–3.48×** |

频率无关指标（所有核在两次测量里都忙，完美并行应为 2）：

| 核 | T(N) | T(2N) | 比值 |
|---|---:|---:|---:|
| 6 个 P 核 | 6 任务 69.8 ms | 12 任务 142.6 ms | **2.04** |
| 8 个 E 核 | 8 任务 99.2 ms | 16 任务 182.8 ms | **1.84** |

### 更正：之前的 3.4× 是**测量错误**（2026-11-27 定位）

上一版给出的 “8 E 核 3.4×” 全部作废。原因：`bench` 预设的二进制**没有重新构建**，
里面还是旧的钉核逻辑（`me % ncpu`）——`CUPEL_WORKERS=1` 时 `me=0`，于是 8 个进程
**全部被钉到 CPU 0**，在同一个 P 核上互抢。症状：8 个进程 CPU 时间各 ~0.19s 而墙钟
0.4–1.4s、`GetProcessCost` 显示只有 CPU 0 满载而 E 核几乎空闲。

同时定位到**两个真实缺陷**并修掉：

1. **唤醒信号量与队列没有配对**（`WorkerPool`）。`submit` 把任务放进 worker `idx`
   的本地队列，却 `release()` 一个**全局**计数信号量；被唤醒的 worker 可能不是队列主人，
   它于是去 `steal()` 别人**还没开始**的任务，导致一个 worker 连跑两个任务、makespan 翻倍。
   实测症状：8 任务 makespan 在 85–449ms 之间乱跳（8 个独立进程却稳定在 108–126ms）。
   修法：每 worker 一个信号量，`submit` 唤醒**该队列**的 worker。
2. **每指令的共享/原子访问**：`steps` 发布与标记相位检查改成每 32 条指令一次
   （这两个原子都是每 Vm 私有的，不影响停车/终结及时性）。
   **不能**把 `gc_epoch` 的读也批量化：批量化会让 finalizer 在程序退出前得不到执行
   （docs 的 `@managed` 环示例立刻丢掉两行 `finalize` 输出）。

### 修正后的数据（`bench` 预设，`--iterations=21` 中位数，各重复 8 次）

**8 个同构 E 核（CPU 2..9），`thread_scaling_independent`（8 任务）**：

| 配置 | run_ns（8 次） | 加速比 |
|---|---|---:|
| W=1 串行（钉 CPU 2） | 577/564/567/564/572/571/571/575 ms | 1.00× |
| W=8 并行（钉 CPU 2..9） | 112/94/101/99/102/96/102/99 ms | **5.7×**（中位），最好 **6.0×** |

**并发分配（`thread_alloc_scaling`，8 任务，同样钉 8 个 E 核）**：

| 配置 | run_ns | 加速比 |
|---|---|---:|
| W=1 | 985–990 ms | 1.00× |
| W=8 | 124–125 ms | **7.9×** |

**6 个 P 核（CPU 0,10,12,14,16,18），`thread_scaling_6tasks`**：W=1 228ms → W=6 62–67ms = **3.5×**。

**已排除：操作数栈的 tag 数组**。把 `stack_tags` 的 `pop_back` 去掉（仅测量，不提交）
后 W=1 仅从 564–577ms 降到 558–571ms（约 1%），W=8 无变化——所以“栈值与 tag 双数组”
不是瓶颈，合并它们不值得做。真正的成本在解释器每条指令的派发与访存本身
（约 32 周期/指令），要提速属于 §19.5（TOS 缓存 / 超指令融合）的范畴。

平台天花板（原生 C++ 紧循环，8 个进程钉 8 个 E 核）：单进程 377ms、8 并发 412–466ms，
即满载每任务慢 1.18×，理论上限 8/1.18 ≈ **6.8×**。我们 5.7× 与天花板的差距主要来自
每任务 CPU 时间在并发下膨胀约 1.2×（解释器访存密度高）与少量不均衡。

### 三组对照：**不是降频**

1. **频率读数**（`CallNtPowerInformation(ProcessorInformation)`，满载中采样）：
   P `1400/1400`、E `900/900`、LP-E `700/700`（Max/Current），**没有掉频**；
2. **原生紧循环**（Python 计数循环，钉核）：独占 E 核 2 为 40.19M 次/3s；另 1、2 个 E 核忙时为
   42.32M / 40.90M；**7 个 E 核全忙时 30.08M（1.34×，约 25% 损失）**；
3. **两个独立进程各跑 1 任务**：两个 P 核互不干扰（44.7/41.6ms）；E 核 + 任意核则都掉到 63–85ms。

### 结论（更正上一版）

- 8 个同构 E 核上的 3.4×，其中约 **1.6–2.3× 的每任务变慢来自 cupel 自身**（原生循环只损失 25%）；
- 调度器的并行性本身正常（`T(2N)/T(N)` = 2.04）；
- 下一步定位方向：每指令热路径上的共享读写（`SharedState::gc_epoch` 相邻字段的 false sharing、
  `GcThreadState::phase/steps` 的归属）、worker 空闲时的自旋行为、以及 Vm 之间可能的缓存行重叠。
- **不再把 §6.10 的缺口归因于硬件。**
