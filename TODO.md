# cupel 施工 TODO（初稿 v0.18 对照）

> 账本规则：
> 1. 勾选 `[x]` 只代表**当前仓库有实现 + 有测试/门禁证据**；没有证据的一律 `[ ]`。
> 2. 与初稿语义/API/约束冲突的实现记在 **FAIL** 区，按 `AGENTS.md` 视为失败，修好前不得宣称完成。
> 3. 本文件不替代 `Tests/Unit/feature_map.tsv`（用例账本）与 `docs/deviations.md`（偏差证据）。
> 4. 初稿只由用户修订（见 `AGENTS.md`）。

## 0. 工程与门禁

- [x] 手写 lexer/parser（无外部解析依赖）与 `.cc2` 扩展名全仓迁移
- [x] C++23 模块化 + `import std;` 禁 `#include` 标准头（`check_include.py`）
- [x] 模块依赖方向与白名单（`check_deps.py`）
- [x] 特性账本 `feature_map.tsv` + 用例归属门禁（`check_feature_map.py`）
- [x] 代码卫生禁止清单（`check_hygiene.py`）
- [x] 示例特性回链门禁（`tools/gate/feature_links.py`）
- [x] 文档示例可执行门禁（`cupel_docs`，58 个 run 块）
- [x] 示例语料 01–12 逐字节输出门禁（`cupel_examples` / `cupel_example_10_interop` / `cupel_host_demo`）
- [x] CLI 退出码契约（0/1/2/65）
- [x] Golden 快照（token / AST / wat）
- [x] AGENTS.md 规则：初稿用户专有；偏差只进 `docs/deviations.md`
- [x] TODO 账本（本文件）
- [x] CI 流水线落仓库（`.github/workflows/ci.yml`）与 `cmake --preset ci` 本机绿灯
- [ ] 覆盖率门槛（§18.5）与 ASan/TSan/UBSan 的 CI 绿灯
- [x] `CMakePresets` 的 `ci` / `asan` 在 Windows 本机实测绿灯（21/21）
- [ ] `ubsan` / `tsan` / `coverage` 预设（Linux CI）实测锁定

## 1. 前端语法（§2）

- [x] 声明/函数/类型/变量、`@value`/`@interface`/`@managed`、`override`、契约 `pre/post`
- [x] 类型推导 `:=`、初始化 `= {}`/`= ()`、指定初始化 `T{ .f = v }`
- [x] `in` / `inout` / `move` / `out` 参数（`out` 与 `copy`/`forward` 的完整语义未交付）
- [x] `this` 表达式、成员函数、lambda `:(...)`（内联）/局部函数
- [x] 运算符重载 §2.6（算术、复合赋值、下标、`<=>`/`==` memberwise）
- [x] 循环标签 + `break/continue label`；`select` 内联 case 体
- [x] 字符串插值 `(expr)$` 与基础格式化 `(x:.Nf)$`（完整 `std::format` 语法未交付）
- [x] 泛型**函数**：deduced 参数、显式 `<T: type>`、`-> _`
- [x] 泛型**类型**：`Stack<T>` 单态化（构造/方法/布局）
- [ ] 泛型约束、特化/偏特化、多参数返回推导（`-> _` 目前只看第一个参数）
- [ ] 一等函数值 / 闭包（当前只有内联 lambda + λ-lifting）
- [ ] `x is T` 类型判断（`as` 已有）
- [ ] `new T` / `delete p`（v0.4 走 `unique_ptr`/`make_unique`）
- [ ] `defer { ... }`
- [ ] §2.8 `ref/cppfront/docs/cpp2` 十个文档逐项覆盖核对（别名/using/namespace/template/concept/…）
- [ ] 编译期反射/元函数（`@value`/`@interface`/`@managed` 之外）

## 2. 字节码与执行（§3 / §7）

- [x] wasm Core 解码 + 校验 + 解释执行（数值/控制流/内存/表/调用/多值返回）
- [x] 异常处理（`try_table`/tag）与 `catch_ref`/`rethrow`
- [x] 宿主导入分发（运行时 + `cpp.<mod>`）
- [ ] `ref/wasm-spec/test/core` 全量一致性通过
- [ ] threads / atomics / futex 指令落地（§6.4；当前原子 API 是顺序语义模拟）
- [ ] 尾调用、SIMD、多内存等其余提案（按初稿范围核对）
- [ ] 解释器优化：超指令融合、TOS 缓存、类型特化快速路径（§7.2/§19.5）
- [ ] Baseline JIT（§19.5）

## 3. 内存与对象模型（§4 / §22）

- [x] wasm32 线性内存、页增长、越界 trap、8 字节对齐堆
- [x] 对象头（size/mark/finalizer/reserved）与 4 字节句柄
- [x] RAII：作用域退出逆序析构、`try_table` 展开清理、容器元素析构
- [x] 按值返回聚合 sret / NRVO（标量与用户类型）
- [x] `std::unique_ptr` / `make_unique`（move-only、虚析构、空句柄幂等）
- [ ] §22.11 容器**整体深拷贝**（`w := v` 当前直接拒绝，FAIL 区 F7）
- [ ] `std::start_lifetime_as` 全对象路径（§4.1/§11 完整落地）
- [ ] Slab/quarantine/poison 分配器与 §4.1 骨架逐项对齐（当前是 bump + 复用）

## 4. GC（§5）

- [x] 三色语义的并发标记-清除：后台标记线程 + 并发清扫
- [x] SATB（Yuasa）+ 插入式混合写屏障（store / mem_copy）
- [x] 快照根：globals / 全部帧局部 / 操作数栈 / 活动异常载荷
- [x] 标记期新分配置黑；free list 复用；finalizer 安全点执行
- [x] 循环引用回收（2 节点环 + 300 环/9000 节点高压）
- [x] 高压写入屏障测试（标记期持续挂链，2 万节点遍历完整）
- [x] 高压吞吐冒烟（1 万节点链 + 2 万垃圾，30s 宽松上限）
- [x] 只读诊断 `gc::phase()` / `gc::concurrent_cycles()`
- [x] C++ 层 `Vm::gc_stats()` 只读访问器（F1 改造后单测用它，不再依赖脚本 API）
- [ ] **F1** 脚本侧 GC API 与 §5.2「无手动 API」冲突（`gc::collect`/`live_bytes`/…，见 FAIL）
- [ ] **F2** 触发公式：初稿是 `上次存活 × GOGC(100%)`；当前固定 64 KiB 累计分配阈值
- [ ] **F3** 根/对象体仍是保守扫描；初稿要求 `cupel.gcmap` 精确栈图
- [ ] GC assist（分配者分摊标记）
- [ ] TLAB 分配与 per-P 屏障缓冲
- [ ] Mark termination / Sweep termination 的 STW 收尾（目标各 < 0.5ms）
- [ ] 多线程 GC：每线程根、并行标记、原子屏障（§6.7）
- [ ] `runtime.debug_gc()`（替代脚本侧手动 API 的调试入口）
- [ ] GC stress 模式 `CUPEL_GC_STRESS` 与 pinned/escape 测试

## 5. 并发（§6）

- [x] `fiber f(args)`、`thread::spawn` + `join`（**确定性顺序执行体**）
- [x] `chan<T>` 带缓冲、`send/recv/close/len/cap`、`for ch do`、`select`、`std::after`
- [x] `std::atomic<i64>`（fetch_add/load/store）、`std::mutex`、`scoped_lock`/`unique_lock`、条件变量 API 表面
- [x] `shared` 全局与线程局部快照（嵌套 spawn）
- [ ] **F4** 真 M:N 线程与栈切换（初稿要求真实执行体，当前是顺序执行体）
- [ ] futex 原语（`memory.atomic.wait/notify`）与阻塞唤醒
- [ ] F-M-P 调度器、抢占式安全点、协作挂起
- [ ] 无缓冲通道的挂起语义（当前必须容量 > 0）
- [ ] 多线程 GC 协同、写屏障原子化
- [ ] 竞争检测 / TSAN 套件 / `guarded_by`
- [ ] 线程性能目标（§6.10：8 核 ≥ 6.5×）

## 6. 标准库（§8）

- [x] `std::println/print`、`std::sqrt`、字符串插值运行时拼接、`str_from_i64`
- [x] 字符串：size / 内容比较 / `split_ws` / `to_i64` / 文件读写基础
- [x] `std::vector<T>`：push_back/size/下标/for/嵌套容器/resize/pop_back/sort
- [x] `std::pair`、`std::map<std::string, i64>`（add/get/key_at/val_at/迭代）
- [x] `std::optional<T>`（仅 @managed）、`std::expected<T,E>`、`std::unexpected`
- [x] `std::unique_ptr`、`chan<T>`、`thread`、`std::atomic`、`std::mutex`、`std::condition_variable`、`std::after`
- [ ] 完整 `std::format` 语法与浮点/布尔插值
- [ ] `std::string` 常用成员（substr/find/replace/append…）
- [ ] `std::set` / 更多 map 键值类型 / 下标之外的修改形态
- [ ] 值类型 `std::optional<T>`（非 @managed）
- [ ] 范围算法（sort 之外）、迭代器/views、ranges 管道
- [ ] 文件系统、网络、进程等其余 stdlib 映射（按初稿 §8 清单）
- [ ] `std::error` 错误类型体系与 `expected` 完整 API

## 7. 宿主互操作（§9）

- [x] `import cpp.<mod>` + 自由函数 + 常量 + 标量封送（i32/i64/bool/f64）
- [x] 宿主类型 handle 路径：构造 / 字段 get-set / 方法，4 字节句柄
- [x] 编译期 schema 校验、运行期未绑定 `E_LINK_0500`
- [ ] **F6** 注册形态：`struct host_demo { register_into(...) }` 而非初稿的 `CUPEL_HOST_MODULE` 宏
- [ ] 宿主 → 脚本回调（需一等函数值）
- [ ] `gc::root` / `script_ref` / handle generation 与宿主对象生命周期回收（F8）
- [ ] 字符串/span/枚举/重载/多返回值跨边界
- [ ] C++ 异常 ↔ `std::expected` 的 thunk 映射
- [ ] 性能预算（§9.8：inline <10ns / handle <25ns）

## 8. 错误模型（§10 / §23）

- [x] 稳定错误码 `E_SYN_*`/`E_SEM_*`/`E_LINK_*`/`E_LOW_*`/`E_WASM_*`/`E_RT_*`
- [x] `throw`/`catch`/`rethrow`、字符串/用户类型载荷、未捕获异常诊断
- [x] `expected` 双通道；trap 与异常分离
- [ ] `panic()` 与致命断言/符号化完整流程（§18.7）
- [ ] `--checked-bounds` 可恢复越界模式
- [ ] 宿主异常穿越边界的统一转换

## 9. 编译器流水线（§12 / §26）

- [x] 慢速路径：AST → sema → lower → wasm（当前唯一路径）
- [ ] **F5** 快速路径：Parser 单遍直发、不物化 AST（初稿默认路径）
- [ ] HIR / MIR / SSA 与 pass 管线
- [ ] 优化器全集：死代码/常量折叠/内联/超指令/逃逸分析（§26）
- [ ] `--opt` / `--opt-stats` / `--emit=mir` / `--verify-ir`
- [ ] 优化正确性：差分测试、IR 不变式、反证用例、golden
- [ ] 编译时间预算（1MB 源码 -O2 ≤ 400ms / -O1 ≤ 120ms）

## 10. CLI / REPL / 工具链（§24）

- [x] `cupel run file.cc2`、`--emit=wasm|wat|ast`、退出码
- [x] `cupel-docexec` / `cupel-doccheck` / bench 冒烟工具
- [ ] **F9** REPL（无参数时的交互模式；当前明确报未交付并退出 2）
- [ ] `main(args)` argv 注入
- [ ] `cupelc` 模块编译/链接、缓存、`--opt` 档位
- [ ] `wasm-tools validate` 集成与产物签名/校验

## 11. 文档与示例（§20 / §25）

- [x] 指南 01–16、参考手册、internals 文档
- [x] 文档示例全部可执行（58 块）
- [x] 示例 01–12 全绿 + 特性回链门禁
- [x] `docs/deviations.md` 偏差账本
- [ ] 文档与实现逐章同步审计（含过时数字/命令）
- [ ] 示例语料扩展（§25 要求的压力/互操作/并发样例）
- [ ] 性能基准套件 `tools/bench` 全量（method_call/deltablue/binary_trees/fib/gc_stress/thread_scaling）

## 12. 性能与内存正确性（§19 / §21）

- [ ] Wren 对齐硬指标（§19.3 门禁表）
- [ ] `gc_stress` / `binary_trees` 的 RSS 与 GC 占比
- [ ] ASan/UBSan 日常 CI 零缺陷
- [x] ASan 预设本机 21/21 零报告（修掉 `do_throw` 里 handler 引用悬垂导致的 container-overflow）
- [ ] TSan 并发套件零报告（Linux）
- [ ] ASan 下 `-O1`/`-O2` 报告数一致性

---

## FAIL（违反初稿约束，按规则必须修或由用户豁免）

| ID | 初稿约束 | 当前实现 | 证据 | 处理 |
|---|---|---|---|---|
| F1 | §5.2 脚本侧无手动 GC API，只有 `runtime.debug_gc()` | 暴露 `gc::collect/live_bytes/total_bytes/num_collections/phase/concurrent_cycles` | `modules/cupel.sema.cppm`、`examples/07` | 改为 `runtime.debug_gc()` 或获用户豁免 |
| F2 | §5.2 触发：`上次存活 × GOGC(100%)` + assist | 固定 64 KiB 累计分配阈值 | `modules/cupel.interp.cppm` `gc_alloc` | 实现 GOGC 公式与 assist |
| F3 | §5.3/§5.4 精确 `cupel.gcmap` 扫栈 | 保守扫描（任意 32 位等于句柄即保留） | `docs/internals/gc.md` §4.3 | 接精确 gcmap |
| F4 | §6 真 M:N 线程/调度器 | `fiber`/`thread::spawn` 是调用点顺序执行体 | `docs/deviations.md` | 实现调度器或用户豁免 |
| F5 | §12.1 默认快速路径（单遍直发，无 AST） | 只有 AST 慢速路径 | `docs/deviations.md` | 实现快速路径 |
| F6 | §9.2 宿主侧 `CUPEL_HOST_MODULE` 宏唯一入口 | `struct X { register_into }` 形态 | `modules/cupel.interop.cppm` 注释 | 模块化下实现等价宏/头 |
| F7 | §22.11 容器整体拷贝是深拷贝 | `w := v` 报 `E_LOW_0300` 拒绝 | `Tests/Unit/lang/gc_test.cpp`/vector tests | 实现深拷贝 |
| F8 | §9.6 宿主持有脚本对象需 root/generation | 宿主句柄不 root、对象只增不减 | `docs/deviations.md` | 实现 root/generation |