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

## 线程扩展观测（2026-11）

同一总工作量（800,000 次 `atomic.fetch_add`）下：

| 版本 | run_ns（中位） |
|---|---:|
| 1 个 thread（`thread_scaling_1`）| 5,893,385,800 |
| 8 个 thread（`thread_scaling_8`）| 10,687,721,500 |

8 线程反而更慢：当前 `WorkerPool` 上限为 min(hardware,4)，且每个 thread 任务在
解释器侧有独立的帧/栈切换与共享原子争用；§6.10 的“8 核 ≥ 6.5×”目标**未达成**，
这是 F4-b2e 仍为 FAIL 的直接证据之一。worker 数上限、任务粒度与抢占式安全点
需要一起调整，不能只把线程数调大。

## 停止世界（STW）观测

`gc_stats()` 新增 `stw_wait_us`（最近一次停车到齐的微秒数）与 `stw_runs`；
`cupel-bench --json` 输出 `gc_stw_runs` / `gc_stw_wait_us`，文本模式打印
“STW 停车等待”。实现从 1ms 轮询改为**停车即通知**（`counting_semaphore`），
单元测试 `FEAT-GC-STW-001` 断言 worker 活跃时的等待 < 20ms（防退回轮询）；
本机基准（worker 长跑 + 主线程分配触发 7 轮 STW）实测等待为 0µs 量级。
Mark/Sweep termination 的 < 0.5ms 硬目标仍需专用基准复测，TODO 保留未勾选项。