# bench/diag/ —— 诊断与一次性脚本

`bench/` 根目录**只放五个正式基准**（`fib` / `method_call` / `binary_trees` / `thread_scaling` /
`gc_stress`），它们进 `cupel-bench` 冒烟门禁与 CI 的 `bench-report`。

本目录放**诊断用/一次性的**脚本：这些脚本是为查某个具体问题临时写或专门化的（线程扩展变体、
MIPS 剖面试跑、spawn 成本、STW 停车、deltablue-lite、1MB 源码生成器……）。
它们**不进 CI 门禁**——随时可能被改写或删除，路径也不要写进对外文档的"可复现基准"清单里。

| 脚本 | 用途 |
|---|---|
| `deltablue.cc2` | deltablue-lite：图类型链 + `@interface` 约束虚派发传播 + 短命对象 GC 压力（§19.3 对照用）|
| `diag_mips.cc2` | 单线程纯算术循环，测 cycles/指令（吞吐上限）|
| `diag_spawn_cost.cc2` | 8 个空任务 spawn/join 的固定开销 |
| `diag_empty.cc2` / `diag_one_task.cc2` / `diag_sized_task.cc2` / `diag_scaled_tasks.cc2` / `diag_task_timing.cc2` / `diag_warmup.cc2` | 线程/任务开销的逐步放大试探（谁把谁变慢）|
| `stw_park.cc2` | 停车等待时长（STW p99 观测）|
| `thread_alloc_scaling.cc2` / `thread_scaling_independent.cc2` | 并发分配 / 独立计算的扩展比（§6.10）|
| `thread_scaling_1/2/4/6/12/16tasks.cc2`、`thread_scaling_1.cc2`、`thread_scaling_8.cc2` | 任务数 = worker 数的变体，用于在固定核数上测加速比 |
| `gen_1mb.py` | 生成 ~1MB 源码（§19.6 编译预算基准的输入）|

用法与正式基准相同：`build/bench/tools/cupel-bench.exe bench/diag/<名字>.cc2 --iterations=N`。
