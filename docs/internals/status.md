# 交付现状（2026-11-26 收口）

> 单一事实来源分工：本文件是**索引**——按 P2–P9 列出已交付内容与证据入口；
> 逐项进度看 `TODO.md`，与初稿的偏差看 `docs/deviations.md`，性能数字看
> `docs/internals/performance.md`，调度器设计看 `docs/internals/scheduler.md`。
> 本文件不替代上述任何一份，也不构成对 FAIL 项的豁免。

## 门禁现状（最后一次全量运行）

| 门禁 | 结果 |
|---|---|
| `cmake --build build` | 通过 |
| `ctest --test-dir build` | **27/27**（~92–97s），含 Unit / Golden / Integration / 示例 / 基准冒烟 |
| `ctest --test-dir build/asan`（`CUPEL_GC_STRESS=1`） | **27/27，0 条 ASan 报告**（~59s） |
| `check_feature_map.py` | **529 条特性 / 49 个测试文件 / 776 个实际用例**全部有归属 |
| `check_include.py` / `check_deps.py` / `check_hygiene.py` / 错误码门禁 | 全过（pre-commit 每次提交都跑） |
| `bench` preset 配置 + `cupel-bench cupel` 构建 | 通过（CI `perf-scaling` job 的本地预演） |

**FAIL 区仍 2 项：F4（真 M:N 调度器）、F5（快速路径）**。见 `TODO.md` 的 FAIL 表。

## 本轮交付期内新增/修复（2026-11-26，按提交顺序）

### GC / 调度器（P2–P3）

- **分区堆**：每线程 bump arena + 独立锁，分配热路径不再有全局锁；页归属表 16 KiB 粒度；
  `gc_stw_*` 停车协议与 `gc_stw_max_us` 观测；join 期间由阻塞方 solo 回收。
  证据：`Tests/Unit/lang/scheduler_test.cpp`（FEAT-F4-GC-001/002/004）、
  `bench/thread_alloc_scaling.cc2`（4 worker **3.21×**、8 worker **5.66×**，`run_ns` 口径）。
- **并发输出原子性**：运行时新增 `out_begin`/`out_end` 输出事务，一次 `print/println`
  成为一次原子写。修复前压测 150 次出现 5 次单词内交错；修复后 200 次零交错。
  证据：`FEAT-THR-015`（`thread.concurrent_println_is_atomic`）。

### wasm 执行（§2）

- **`br_table`**：解码早已实现，但运行期跳转会 trap（`pc 超出函数体范围`）。根因是分支
  落点/ctrl 栈收缩与 `do_br` 不一致；已统一并覆盖单层 + 跨两层标签。证据：`INT-CTRL-006`。
- **threads 原子指令**：`i32/i64 atomic.load/store`、`atomic.rmw.add`、
  `atomic.fence`、`i32/i64 atomic.rmw.xchg/cmpxchg` 的解码 + 校验 + 执行。
  证据：`INT-ATOMIC-001/002/003`（共 9 个断言）。
  语义注记：每 Vm 独立线性内存，跨线程共享内存未实现，故执行等价于顺序访存。

### 语言 / 语法（P7）

- **插值表达式里允许字符串字面量**：`s := "v=[(m["a"])$]"` 之前会因词法器在内层引号处
  截断而语法错误；现在词法器按 `(...)$` 整体扫描。证据：`FEAT-STD-160`。
- **值上下文的插值**：支持 f64 段（`FEAT-STD-153`）与浮点说明符 `.Nf`（`FEAT-STD-154`）。
- **格式说明符零填充**：`{:08}` / `{:08x}` / `{:>06}` / `{:<06}`，`println` 与
  `std::format` 两条路径都对齐。证据：`FEAT-STD-158`。

### 标准库 / 容器语义（P8）

本轮集中消灭了「静默读到错值」这一类缺陷（都有正/反例用例）：

| 缺陷 | 修复 | 特性 |
|---|---|---|
| `optional<f64>` 编译期内部错误；装箱数值截断（1.75→1） | 装箱/取值/`value_or` 全部按位型 | FEAT-STD-149 |
| `map<f64,V>` 不能 `for` 迭代 | 键解析回 f64 | FEAT-STD-150 |
| `map<f64,V>.keys()` 读出 `0.0` | 运行时 `strtod` 档 | FEAT-STD-151 |
| `vector<f64>.index_of/contains` 恒 `-1`/`false` | 按位型比较 | FEAT-STD-152 |
| `map<bool,V>.keys()` 两个键都读出 `true` | 布尔档 | FEAT-STD-155 |
| `map<bool,V>` 不能 `for` 迭代 | 收窄成 1 字节布尔字段 | FEAT-STD-156 |
| `set<f64>.values()` 返回位型整数 | 元素类型跟随集合 | FEAT-STD-157 |
| `set<bool>` 不能 `for` 迭代 | `i32.wrap_i64` 收窄 | FEAT-STD-159 |

嵌套容器边界也变成有证据的用例：`vector<vector<i64>>` 可整体拷贝；最内层为带析构责任的
用户类型时在**构造处**显式报错（`FEAT-COPY-012`），不存在静默位拷贝路径。

### 工程（P9）

- CI 新增 `perf-scaling` job（同构核 Linux runner，`bench` preset，`--json run_ns`），
  并记录了「扩展比只能同预设内横向比」与「任务数必须等于 worker 数」两条口径。
- `docs/internals/performance.md`、`testing.md`、`deviations.md`、`TODO.md` 的 FAIL 区
  均按实测重写（旧的 “2 worker 1.52×” 之类过时证据已清除）。

## 仍缺（必须由用户决策或另排期）

### F4 剩余四项

1. **阶段 B 并发标记**：per-partition 灰色队列分片、并行标记、原子屏障（`scheduler.md` §14 有设计）；
2. **运行中执行体迁移/抢占式安全点**（F4-b2e）；
3. **TSan 全绿**：Windows/MSVC 无 TSan，只能在 Linux CI 验；
4. **§6.10 的 8 核 ≥6.5×**：本机是 6P+8E+2LP 异构核，8 线程必然落到 E 核。
   现有数据：并发分配 8 worker 5.66×；独立计算 8 worker 2.91×（理想上限受任务数=worker 数约束）。

→ 第 3、4 项需要用户提供**同构核 Linux 验收环境**，或给出**书面豁免**（限定这两项）。

### F5（架构级）

默认快速路径要求「解析时直发、不物化 AST」，并把语义检查从二次遍历前移。这是 P4 的主体重写，
需要一整轮独立预算；当前只有 `--fast`（跳过自校验，省 12–15%）与 fast/full 差分门禁。

### 其它未勾选的 TODO（摘要）

`wast` 全量一致性、尾调用/SIMD、解释器优化与 JIT、TLAB、捕获闭包、一般 `virtual`、
迭代器/views、`std::error` 错误码、互操作枚举/span/重载/多返回值、REPL 持久会话、
`cupelc` 模块链接、`wasm-tools` 集成、优化器 pass 与 IR 管线等——均以 `TODO.md` 的勾选状态为准。
