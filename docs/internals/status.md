# 交付现状（2026-11-26 收口）

> 单一事实来源分工：本文件是**索引**——按 P2–P9 列出已交付内容与证据入口；
> 逐项进度看 `TODO.md`，与初稿的偏差看 `docs/deviations.md`，性能数字看
> `docs/internals/performance.md`，调度器设计看 `docs/internals/scheduler.md`。
> 本文件不替代上述任何一份，也不构成对 FAIL 项的豁免。

## 门禁现状（最后一次全量运行，2026-11-27）

| 门禁 | 结果 |
|---|---|
| `cmake --build build` | 通过 |
| `ctest --test-dir build` | **27/27**（~92s），含 Unit / Golden / Integration / 示例 / 基准冒烟 |
| `ctest --test-dir build/asan`（`CUPEL_GC_STRESS=1`） | **27/27，0 条 ASan 报告**（~60s） |
| `check_feature_map.py` | **586 条特性 / 50 个测试文件 / 1018 个实际用例**全部有归属 |
| `check_include.py` / `check_deps.py` / `check_hygiene.py` / 错误码门禁 | 全过（pre-commit 每次提交都跑） |
| 1MB 编译预算（§19.6） | **-O1 中位 117.9ms（预算 120ms）**、`--fast` 99.0ms；-O2 远达标 |
| 线程扩展比（§6.10，8 个 E 核） | 独立计算 **5.7×**、并发分配 **7.9×**；`T(2N)/T(N)` 2.04/1.84 |

**FAIL 区仍是 3 条：F4（真 M:N 调度器）、F5（快速路径）、F22（§22 剩余项）**。见 `TODO.md` 的 FAIL 表。

## 2026-11-27 第二批交付（并行施工）

| 项 | 内容 | 证据 |
|---|---|---|
| thread API | `detach`/`joinable`/`id`/`name`/`set_name`/`thread::list()`/`park`/`unpark`；重复 join trap `E_RT_0407` | FEAT-THR-020/021/022/023/024 |
| `thread::spawn` 语义 | 按 §6.1 改回**真 `std::thread` 投影**（不再投递 worker 池）+ `CUPEL_MAX_THREADS`；spawn+join 580µs→140µs/次（Vm 自由表复用） | FEAT-F4-THR-001/002 |
| GC 染色反转 | §4.2/§5.1 硬约束：1 bit 标记 × 堆级 `color` 翻转，每轮 O(1)，清扫不清位 | FEAT-GC-029 |
| 闭包 | 带捕获 lambda（值语义）+ 嵌套捕获传播；三条稳定错误码 | FEAT-CLOSURE-001 |
| span | `std::span<T>` 12 字节视图 + 跨边界 `(ptr,len)` 映射 | FEAT-SPAN-001/002 |
| REPL | 回放式持久会话（绑定跨行存活、`:list`/`:save`）、无参数默认进 REPL | FEAT-F9-REPL-001 |

门禁：`ctest` 27/27、`build/asan` 27/27、`build/asan-strict` 27/27、`feature_map` 586 特性 / 1018 用例（50 个测试文件）。

## 本轮交付期内新增/修复（2026-11-26，按提交顺序）

### GC / 调度器（P2–P3）

- **分区堆**：每线程 bump arena + 独立锁，分配热路径不再有全局锁；页归属表 16 KiB 粒度；
  `gc_stw_*` 停车协议与 `gc_stw_max_us` 观测；join 期间由阻塞方 solo 回收。
  证据：`Tests/Unit/lang/scheduler_test.cpp`（FEAT-F4-GC-001/002/004）、
  `bench/diag/thread_alloc_scaling.cc2`（4 worker **3.21×**、8 worker **5.66×**，`run_ns` 口径）。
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

## 本轮新增（2026-11-27，v0.21 §22 与性能）

**v0.21 §22（GC 与 RAII 收敛为一条析构函数）**：
- 图类型由类型引用图自动判定（SCC），`@managed` 已删除并报错（FEAT-GC-015/016）；
- §22.5 图类型不得持有资源字段（编译期错误，FEAT-GC-017）；
- §22.4 `--dump-object-kinds` 判定语料（FEAT-GC-018）；
- §22.3.1 六条销毁时机：局部/成员/`out` 参数/move 参数/模块级对象（FEAT-GC-019/020/021/023）；
- §22.1 三本账分离：`graph_bytes` / `storage_bytes` / `runtime_bytes`（FEAT-GC-022）。

**§14 阶段 B（并行标记）**：根快照分片 + 跨 Vm 偷取 + 按轮次停车握手 + `leaving` 跳过 +
SATB 屏障接线（成员槽与容器元素槽）+ 本地批量发布（FEAT-GC-024/025/026）。
worker 主动发起并发回收**默认开启**。

**§19.6 编译预算**：1MB 源码 -O1 中位 117.9ms（预算 120ms）。三处改动：prescan 的 4 次
全树遍历合成一次、去掉每函数一份 FuncType 拷贝、`func_index_` 改为按 NodeId 直接下标。

## 2026-11-28 交付（第三批）

| 项 | 内容 | 证据 |
|---|---|---|
| §4.1 类型化访问（读侧） | `typed_span<T>`/`typed_span_mut<T>`：对齐+界内检查 → `std::start_lifetime_as_array<T>` → 类型化访问；算法读元素走它，交替 A/B **−32%** | FEAT-RT-SLA-001 |
| §4.1 类型化访问（写侧） | `fill/reverse/assign/insert/erase/swap` 走类型化视图或 `memcpy`/`memmove`：200k×100 轮 fill+reverse **8.4s → 29ms（≈290×）** | FEAT-RT-SLA-002 |
| 成员默认值里的用户类型构造 | `p: Point = Point()` / `Point{...}` / 宿主多返回值；精确扫描（全类型扫描实测慢 18.8×）；顺带修掉 16 字节成员默认值只写 4 字节的静默错误 | FEAT-SEMA-015 |
| `vector<optional<T>>` | 元素存 4 字节箱句柄；初始化列表/push_back/元素赋值/fill/insert/assign 都自动装箱 | FEAT-STD-OPT-003/004 |
| 宿主重载 / 枚举 / 多返回值 / 闭包 / span / concept / std::error | 跨边界与语言清单逐项交付 | FEAT-INTEROP-OVERLOAD-001、FEAT-ENUM-001、FEAT-INTEROP-MULTI-001、FEAT-CLOSURE-001、FEAT-SPAN-001/002、FEAT-GENERIC-008、FEAT-ERR-CODE-001 |
| 目录约定 | `bench/` 只留五个正式基准 + 冒烟门禁，诊断脚本移到 `bench/diag/` | `bench/diag/README.md` |

## 2026-11-28 交付（第四批：语言/运行时收口）

| 项 | 内容 | 证据 |
|---|---|---|
| 标量 `out` 参数 | 结果序 `[返回?, out1..outN]`，调用点逆序写回；多值返回实现，无指针通路 | FEAT-FUNC-011 |
| 标量 `inout` 参数 | 一个形参（读入）+ 一个 result（写回）；结果序 `[返回?, out…, inout…]` | FEAT-FUNC-012 |
| 泛型 lambda | `_` 形参/`-> _` 返回按调用点单态化；泛型函数返回闭包（`((T) -> T)`） | FEAT-LAMBDA-002 |
| static 生命周期 | 初值失败回滚（`once_abort`）+ 递归初始化确定性诊断（`E_RT_0409`）；退出析构经论证不做 | FEAT-SEMA-017 |
| 三本账可观测 | `--gc-stats` 打印 graph/storage/runtime + 当前占用；累计与 live 并排 | `79fdf6a` |
| 线程剩余 API | `t.cancel()`（复用 GC 批次做检查点，开销 +0.34%）+ `t.blocking()`（STW 不等它、根仍扫它） | FEAT-THR-025 |
| REPL | 多行续行 + `:type`/`:wat`/`:reset`/`:history`；行编辑/Tab 补全/Ctrl-C | FEAT-REPL-002/003 |
| 示例规范 | `examples/17_v021_features.cc2` 一次演示八项 v0.21 特性，输出进 CI | `CUPEL_EXAMPLES` 含 17 |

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
