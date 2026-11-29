# cupel 施工 TODO（初稿 v0.18 对照）

> 账本规则：
> 1. 勾选 `[x]` 只代表**当前仓库有实现 + 有测试/门禁证据**；没有证据的一律 `[ ]`。
> 2. 与初稿语义/API/约束冲突的实现记在 **FAIL** 区，按 `AGENTS.md` 视为失败，修好前不得宣称完成。
> 3. 交付索引见 **`docs/internals/status.md`**（按 P2–P9 汇总已交付内容与证据入口；逐项勾选仍以本文件为准）。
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
- [x] ASan CI 绿灯（主/ci/asan + O1/O2 均 22/22）
- [ ] TSan/UBSan/覆盖率门槛（Linux CI）
- [x] `CMakePresets` 的 `ci` / `asan` 在 Windows 本机实测绿灯（**2026-11-28 复测：`dev`/`debug`/`ci`/`asan`/`asan-strict` 五个预设全部 27/27**；`ci` 此前因 `/WX` 告警**连编译都过不去**，已修）
- [x] `asan` 预设实测锁定（Windows 本机 22/22）
- [x] **`asan-strict` 预设实测锁定**（Windows 本机 **27/27**，2026-11-28；并且补上了**缺失的 test preset**——此前只有 configure/build preset，`ctest --preset asan-strict` 直接报"找不到预设"，等于这个严格预设从来没被端到端跑过。CI 侧加了 nightly job（`schedule` + 手动触发）
- [ ] `ubsan` / `tsan` / `coverage` 预设（Linux CI）实测锁定——**本机无法验证**：这三个预设在 `CMakePresets.json` 里带 `hostSystemName != Windows` 条件（MSVC 没有 TSan/UBSan/gcov），只能在 Linux CI 上跑。**本机已验证的是 `asan` 与 `asan-strict` 两个预设**（均为 27/27，2026-11-28 复测）

## 1. 前端语法（§2）

- [x] 声明/函数/类型/变量、`@value`/`@interface`、`override`、契约 `pre/post`
- [x] 类型推导 `:=`、初始化 `= {}`/`= ()`、指定初始化 `T{ .f = v }`
- [x] `in` / `inout` / `move` / `out` 参数（`out` 与 `copy`/`forward` 的完整语义未交付）
- [x] `this` 表达式、成员函数、lambda `:(...)`（内联）/局部函数
- [x] 运算符重载 §2.6（算术、复合赋值、下标、`<=>`/`==` memberwise）
- [x] 循环标签 + `break/continue label`；`select` 内联 case 体
- [x] 字符串插值 `(expr)$` 与基础格式化 `(x:.Nf)$`（完整 `std::format` 语法未交付）；插值作为**值**支持字符串/整数/f64 段（FEAT-STD-153，2026-11-26），值上下文的 `:spec` 支持浮点 `.Nf`（FEAT-STD-154，2026-11-26），其它说明符仍待办
- [x] 泛型**函数**：deduced 参数、显式 `<T: type>`、`-> _`
- [x] 泛型**类型**：`Stack<T>` 单态化（构造/方法/布局）
- [x] `-> _` 的返回类型推导：按第一个参数推导，并拒绝不一致的 return 表达式（FEAT-GEN-004）
- [x] 从全部 return 统一推导返回类型（FEAT-GEN-005：`-> _` 不再按第一个参数猜，数值取最宽、无法统一报错）
- [x] 泛型约束（concept：定义/注册/求值/类型谓词/组合谓词，FEAT-CONCEPT-000~004）与特化/偏特化（FEAT-SPEC-001/002）
- [x] 一等函数值：函数类型 `(T) -> R`、函数名作值、间接调用 `call_indirect`（表 1）、存变量后调用（FEAT-FNVAL-000/001/002/003）
- [x] 捕获闭包（`(x) -> y + x` 捕获 `y`，环境指针）—— 见 `docs/internals/generics-plan.md` §6；已由 FEAT-CLOSURE-001 落地（值语义捕获，见下方 §2.9 清单）
- [x] 嵌套函数类型返回值 `() -> ((i64) -> i64)`：`parse_type` 把“`(` 后紧跟 `(`”识别为分组函数类型、`type_starts_at` 同步（FEAT-FNVAL-004，2026-11-26）
- [x] `x is T` 静态类型判断（标量/精确用户类型/接口向上）
- [x] `is` 的运行时向下判断（对象 vptr vs 目标类型方法表）
- [x] `new T` / `delete p`：`new` 映射 `std::make_unique<T>`（FEAT-NEW-001），`delete` 提前析构并置空（FEAT-DEL-001）；偏差（unique_ptr 而非裸指针）见 `docs/deviations.md`
- [x] 初稿明确不提供 `defer`（cppfront 无此语法）；误加的实现已移除，源码恢复报错
- [x] §2.8 `ref/cppfront/docs/cpp2` 十个文档逐项覆盖核对（`docs/reference/cppfront-coverage.md`：✅/◐/❌ 逐项带证据）
- [x] §2.8 覆盖缺口清单（已交付部分）：raw string `R"(...)"`/`r""`、数字分隔符 `'`、`x..f()`、UFCS 自由函数回退、类型别名/对象别名、inspect（字面量/`is _`/`is 类型` 静态与运行时）、namespace 最小形态（限定名声明 + 块）、requires 约束（编译期常量）、final this、变长值参数 `xs...: T`、`new T()`（映射 make_unique）、`delete p`（提前析构）、`unchecked_narrow<T>`/`unchecked_cast<T>`、`implicit` 语法、`using n::f` 名字导入
- [ ] §2.8 覆盖缺口清单（剩余部分）——**泛型 lambda 已交付**（FEAT-LAMBDA-002，2026-11-28）：形参 `_` / 返回 `-> _` 按调用点单态化（含捕获组合）、泛型函数返回用 T 的闭包（`((T) -> T)` 形态）。`using namespace` 在 cupel 模型下不适用。**仍缺**：其余元函数/编译期反射（归 §2.10，与 F5 同源）
- [x] concept 定义与 `is` 约束：`C: concept = <条件>;`、`<T: C>` 注册与求值、类型谓词 `T is X`（FEAT-CONCEPT-000/001/002/003）
- [x] concept 的组合条件（`T is i32 || T is f64`，FEAT-CONCEPT-004）与 `sizeof(T)` 谓词（`sizeof(T)` 取实参类型尺寸、`sizeof(i32)` 取标量宽度，FEAT-CONCEPT-005/006，2026-11-26）
- [ ] 编译期反射/元函数（`@value`/`@interface` 之外；旧引用语义标注已删除）

## 2. 字节码与执行（§3 / §7）

- [x] wasm Core 解码 + 校验 + 解释执行（数值/控制流/内存/表/调用/多值返回）
- [x] 异常处理（`try_table`/tag）与 `catch_ref`/`rethrow`
- [x] 宿主导入分发（运行时 + `cpp.<mod>`）
- [x] **`ref/wasm-spec/test/core` 全量一致性**（FEAT-WAST-001..010，2026-11-28）：**全语料 97 文件 17473 通过 / 1 失败 / 2589 跳过**（起点 17043/207/2803，全程 21 秒），**20 个核心文件 0 失败并进了 ctest 门禁**（`cupel_wast_core`）。**唯一保留的 1 条**是 `elem.wast:524` 的 wasm 3.0 **typed-refs**（`(ref func)` 表类型 + 表达式形 elem），已登记 deviations——它连带 `call_ref`/`return_call_ref` 的 56 条也只能 skip，属独立立项
- [x] **wast 根因（已修）**：decoder 的标签空间不含函数隐式 label…… 见 FEAT-WAST-003/004；20 文件合计 **6940 → 7292** 通过（失败 447 → 95），`br_if` 25→114、`loop` 13→80、`select` 25→113、`if` 138→145、`return` 62→83
- [x] **`extended-const` 全局初值求值**（FEAT-WAST-009，2026-11-28）：`decode` 期常量折叠（`t.const` / 前序不可变 `global.get` / `i32·i64` 的 add·sub·mul，按目标位宽模回绕）。**诚实结论**：`.wast` 数字**逐字节不变**（17463/12/2590）——原 deviation 里"56 条 skip 由它引起"是**归因错误**，那 56 条来自 `call_ref`/`return_call_ref` 的 typed function reference（`(ref $ll)` 类型解析 + `Op::call_ref` 根本没有），与 extended-const 无关。**同源未修**：`capture_offset` 只认单条 `i32.const`，合法的 extended-const 段偏移仍按 0 写入
- [x] **wast 根因（已修）**：validator：`br` 到 block 的多态 end 未把栈顶改写成 block 结果…… 见 FEAT-WAST-003/004；20 文件合计 **6940 → 7292** 通过（失败 447 → 95），`br_if` 25→114、`loop` 13→80、`select` 25→113、`if` 138→145、`return` 62→83
- [x] **wast 根因（已修）**：validator：多态 `select` 把缺失操作数默认成 i32…… 见 FEAT-WAST-003/004；20 文件合计 **6940 → 7292** 通过（失败 447 → 95），`br_if` 25→114、`loop` 13→80、`select` 25→113、`if` 138→145、`return` 62→83
- [x] **wast 根因（已修）**：validator：用 loop 的结果元数当**分支**元数…… 见 FEAT-WAST-003/004；20 文件合计 **6940 → 7292** 通过（失败 447 → 95），`br_if` 25→114、`loop` 13→80、`select` 25→113、`if` 138→145、`return` 62→83
- [x] **wast 根因（已修）**：解释器 `finish_frame` 从 `stack_base` 取结果 → 改为从**栈顶**（FEAT-WAST-002）。规范里 `return`/`br` 不弹栈、多余值随后丢弃，所以结果只看栈顶 arity 个；旧实现在"return 前还留着别的值"时返回**旧值**（`(i32.const 0) (return (i32.const 6))` → 0）。实测 `return` 62→**76** 通过、`if` 138→**139**，20 文件合计 6925→**6940** 通过
- [x] **wast 根因（已修）**：validator：block/if 的 end 不要求精确栈高、if 无 else 时也接受结果……（FEAT-WAST-004；实测 `block` 173/0、`if` 145/0）
- [x] **wast 根因（已修）**：validator：`br`/`return` 可越过当前 block 高度取操作数……（FEAT-WAST-004；实测 `br` 94/0、`return` 83/0）
- [x] **wast 根因（已修）**：validator：global 初值表达式未校验……（FEAT-WAST-006；实测 `global` 82/0）
- [x] **wast 根因（已修）**：validator：memory limits / data 在无 memory 时未校验……（FEAT-WAST-006；实测 `memory` 69/0）
- [x] **wast 根因（已修）**：decoder：`f32.const` signaling NaN 在 float 往返中被 quiet……（FEAT-WAST-003；实测 `local_tee` 96/0）
- [x] **threads / atomics / futex 指令落地**（§6.4，FEAT-WASM-ATOMIC-001，2026-11-28）：原子族 0xFE 共 67 条指令**全部可用**（本次新增 53 条）：窄 `load8_u/16_u/32_u`、`store8/16/32`（部分写）、`rmw.{add,sub,and,or,xor}` 及窄形态、窄 `xchg`/`cmpxchg`；校验要求原子 `align` **恰好**等于自然对齐且内存必须存在。**边界**：执行是**顺序一致模拟**（普通 load/store，非 `std::atomic_ref`），真并发下跨线程原子性与内存序不保证；`wait` 未检查 shared 标志；`fence` 在顺序模拟下是 no-op——均已登记 deviations
- [x] **尾调用**（§16.2，FEAT-TAIL-001，2026-11-28）：`return_call`/`return_call_indirect` 全链路落地，解释器是**真尾调用**（复用当前帧的三个基址换被调函数，`frames.size()` 不增长 ⇒ 尾递归不爆栈；单测断言 `max_frames == 1`）。`.wast`：`return_call` 0→**43 通过**、`return_call_indirect` 1→**23**，全语料 18765→**18830** 通过。**仍缺**：SIMD、多内存、typed-refs（`return_call_ref` 随之）
- [ ] 解释器优化：**超指令融合已交付**（FEAT-PERF-001，2026-11-28）：192 条指令对 / 38 个私有合成 opcode，`fib` **+11.7%**、`method_call` +2.8%、`binary_trees` +3.7%（分配主导）；`CUPEL_NO_SUPER=1` 可关。**仍缺**：TOS 缓存（要同步 60+ 处访问点，含 **GC 根扫描**，漏一处就是漏根，需独立变更）、类型特化快速路径
- [ ] Baseline JIT（§19.5）

## 3. 内存与对象模型（§4 / §22）

- [x] wasm32 线性内存、页增长、越界 trap、8 字节对齐堆
- [x] 对象头（size/mark/finalizer/reserved）与 4 字节句柄
- [x] RAII：作用域退出逆序析构、`try_table` 展开清理、容器元素析构
- [x] 按值返回聚合 sret / NRVO（标量与用户类型）
- [x] `std::unique_ptr` / `make_unique`（move-only、虚析构、空句柄幂等）
- [x] §22.11 容器整体深拷贝：vector 深拷贝 + map/set 声明/赋值克隆
- [ ] `std::start_lifetime_as` 全对象路径（§4.1/§11 完整落地）。**已完成**（FEAT-RT-SLA-001/002）：①读侧：`typed_span<T>`/`typed_span_mut<T>`（对齐+界内检查 → `start_lifetime_as_array` → 类型化访问），算法读元素走它，交替 A/B **−32%**；②写侧：`fill/reverse/assign/insert/erase/swap` 走类型化视图或 `memcpy`/`memmove`，200k×100 轮 fill+reverse **8.4s → 29ms（≈290×）**。**仍缺**：①GC 载荷字段访问仍是裸字节（异构布局需要按类型的 C++ 镜像，成本远高于收益）；②`rt::Heap::make` 之外没有「分配即建生存期」的统一入口；③对齐不变式未在 UBSan 下验证
- [x] **Slab/quarantine/poison 与 §4.1/§21.3 逐项对齐**（FEAT-RT-HEAP-001，2026-11-28）：quarantine 淘汰改为初稿的"两个预算都超才淘汰（取大者）" + `CUPEL_QUARANTINE_MB` 环境变量；释放后对象体填 `0xFF`（ASan 下先毒化后不写）；**修掉一个真 bug**——跨 slab 查表用 front slab 地址差，导致第二 slab 的对象既不进 quarantine 也不记账（改用 `owner->base_offset`）。11 个新用例做了**变异验证**（回退填充/淘汰判据/跨 slab 偏移 → 6 个用例失败）。**仍存的偏差**已逐条登记 deviations（8 条）：对象头 16B vs 初稿 8B、`rt::ObjectHeader` 2-bit 三态 vs 1-bit 翻转、GC 不用 `rt::Heap`（无 quarantine/poison）、bump-only 无 free-list、句柄换算与块表两套偏移、Heap 无 TLAB、`abi` 注释写 `+4=mark` 但实际写 0

## 4. GC（§5）

- [x] 三色语义的并发标记-清除：后台标记线程 + 并发清扫
- [x] SATB（Yuasa）+ 插入式混合写屏障（store / mem_copy）
- [x] 快照根：globals / 全部帧局部 / 操作数栈 / 活动异常载荷
- [x] 标记期新分配置黑；free list 复用；finalizer 安全点执行
- [x] 循环引用回收（2 节点环 + 300 环/9000 节点高压）
- [x] 高压写入屏障测试（标记期持续挂链，2 万节点遍历完整）
- [x] 高压吞吐冒烟（1 万节点链 + 2 万垃圾，30s 宽松上限）
- [x] C++ 层 `Vm::gc_stats()` 只读访问器（存活/总量/轮数/相位/GOGC 目标/assist 计数）
- [x] **F1** 脚本侧 GC API 已删除；唯一调试入口 `runtime.debug_gc()`（统计走 C++ `gc_stats()`）
- [x] **F2** GOGC 触发（`goal = max(64 KiB, live×2)`）+ 分配者/安全点 assist
- [x] `cupel.gcmap` 自定义节：对象字段位图 + vector<managed> 递归 trace（对象/容器已精确）
- [x] **F3** 根集合精确：对象/容器/全局/局部 + 操作数栈动态句柄标记（栈位图不再保守）
- [x] 初稿 §4.2/§5.1 增补「染色反转」硬约束（对象头只存 1 bit 标记 + 每堆 `color` 翻转位，每轮翻转 O(1)，禁止遍历清零）——2026-11-27 用户批准修订初稿
- [x] **F23** 实现染色反转（2026-11-27，FEAT-GC-029）：`SharedState::gc_color` 堆级翻转位，每轮在"确实要开始标记"之后 `color ^= 1`（O(1)，被拒绝的启动不翻）；标记写 `marked = color`、存活判据 `marked == color`、清扫不清位、新分配出生即黑。`gc_stats().color_flips` 可证"翻轮数 == 回收轮数"
- [x] GC assist（分配者分摊标记；FEAT-GC-011 测试）
- [x] **F4-GC** GC 数据面互斥量收拢到 `SharedState::gc_mu`（此前每 Vm 一把锁保护共享 vector，4 worker 并发分配即堆损坏）；线程体里分配图类型对象解除编译期拒绝（FEAT-F4-GC-001/002）
- [x] **per-P 分配缓冲与屏障缓冲**（FEAT-GC-033，2026-11-28）：两者**本来就有**（分区 16 KiB arena + 零共享锁；`GcThreadState::satb_local` 批量 flush，已有测试）。本轮修掉其内部**两处 O(n) 热点**：自由表改 FIFO 环形游标（O(1) 取/放；旧的"线性找 + erase"在一轮清扫后要搬上万个元素，`W=2` 因此比 `W=1` 慢 3.4×）、分区 handle 索引改开放寻址（不再每块 malloc 节点）。加 `CUPEL_NO_TLAB=1` 退化成全局单锁做 A/B（本机 **410.6 ms vs 465.9 ms = +13.4%**）。**顺带修** `gc_collect` 语义：先 join 在飞轮次再重起一轮（否则压力模式下 `live_bytes` 残留 528 字节，这正是 CI 的 `CUPEL_GC_STRESS=1` 曾经红的原因）。**不做**"锁外 bump + 延后登记"形态：实测剩余收益 <2%，且会让标记查不到未登记对象 → 活对象的子对象被回收。**仍存**：65+ 线程时 `part()` 回落分区 0 会让这条保证失效（已登记 deviations）
- [x] **GC 分区回落隐患修复**（FEAT-GC-034，2026-11-28）：`page_owner` 每页存「分区 id + 1」（0 只表示非托管页），三处消费点统一走 `part_of_handle()`；分区数 65 → **257**（= `CUPEL_MAX_THREADS + 1`）；`part()` 改**轮转取模**，不再有"回落特殊分区"的路径（超限只是共享分区、有争用但仍正确）；顺带修掉"线程反复 spawn/exit 累计 65 次也落 0 号"这个更早可达的变体。代价：`page_owner` 256→512 KiB/活 SharedState、`GcPartition` 预分配 58.2 KiB、257 分区全用约 4.02 MiB 线性内存（懒惰分配）。`CUPEL_GC_PARTITIONS` 可下调做确定性复现，并做了**逆向验证**（把 `tag==0` 改成 `tag<=1`，用例立刻红）
- [x] **F4-GC-004** `join` 等待期间服务延迟回收（每 1ms 轮询 + 停止世界回收）：worker 活跃期的垃圾不再无限堆积（实测 30 万次分配：0 轮 → 22 轮，存活 343KB → 113KB；STW 最大 248µs）
- [x] **F4-GC-003** 分区堆：`GcPartition`（每线程一份：本地 bump arena + 对象表/索引/自由表），`gc_alloc`/`host_alloc` 只取本分区锁、不再有全局分配锁；线性内存容量内 grow 不搬移（64 MiB 预留）；分配热路径不再碰任何共享原子（2026-11-26）
- [ ] GC 控制面剩余同步：`gc_mu` 现在只保护 finalizer 队列/灰色队列/根集（低频），待做灰色队列无锁化与并行标记（阶段 B）
- [x] STW 停车改为"停车即通知"（counting_semaphore，不再 1ms 轮询）+ `gc_stats().stw_wait_us/stw_runs` 观测（FEAT-GC-STW-001）
- [x] 每指令安全点快路径：finalizer 队列原子长度（空队列不碰锁）、deferred 懒 exchange、steps 每 64 条批量发布
- [x] Mark/Sweep termination 的 STW 硬目标复测（< 0.5ms）：专用基准 `bench/diag/stw_park.cc2`（worker 长跑分配 + 主线程高频触发回收）实测 48 轮 STW，`gc_stw_wait_us` 与新增的历史最大值 `gc_stw_max_us` 均 **0 µs**（2026-11-26，纳入 `cupel_bench_smoke`）
- [x] 并发 `std::println` 逐行原子：`out_begin`/`out_end` 输出事务（FEAT-THR-015，2026-11-26；压测 200 次零交错，修复前 150 次错 5 次）
- [ ] 多线程 GC：每线程根、并行标记、原子屏障（§6.7）。**阶段 B 已启用**（2026-11-27）：根快照按 Vm 分片、灰色队列跨 Vm 偷取、按轮次停车握手、STW 扫 Vm 快照、`leaving` 跳过退出中的 Vm、**SATB 屏障接线 + 本地批量发布**（旧实现 lower 里零发射点，并发标记其实没有屏障保护）、停车只用于拍快照（标记期先放开停车者再 join，才真正并发）。证据：`concurrent_starts` / `mark_steals` / `barrier_calls`（FEAT-GC-024/025）。**- [x] **线性内存上限修正**（2026-11-27）：内存段旧实现写死 `(memory min min+16)`（≈1.06 MiB），3 万个 GC 对象就 `E_RT_0402 堆耗尽`；改为 wasm 规范上限 65536 页（4 GiB），运行期按需 grow（`LinearMemory::reserve` 是 realloc 语义，不会一次占满）。FEAT-GC-027，20 万节点（≈6.4 MiB）的链可建可走
- [x] `runtime.debug_gc()`（替代脚本侧手动 API 的调试入口；FEAT-GC-002 测试）
- [x] GC stress 模式 `CUPEL_GC_STRESS`（每 64 次分配异步回收；ASan 套件验证）
- [x] pinned/escape 反证测试（宿主 root 释放后死亡 + 返回值逃逸 stress 存活）

## 5. 并发（§6）

- [x] `fiber f(args)`：协作式执行体 + 量子切换 + chan/select 让出
- [x] `thread::spawn` + `join`：thread 型执行体（独立全局视图、join 让出等待）
- [ ] 真 OS 并行：worker 线程池 + futex + 抢占式安全点
- [x] `chan<T>` 带缓冲、`send/recv/close/len/cap`、`for ch do`、`select`、`std::after`
- [x] `std::atomic<i64>`（fetch_add/load/store）、`std::mutex`、`scoped_lock`/`unique_lock`、条件变量 API 表面
- [x] `shared` 全局与线程局部快照（嵌套 spawn）
- [x] **F4-a** 协作式 fiber 调度：每 fiber 一份 `ExecCtx`、1000 指令量子、chan 满/空与 select 让出
- [x] **F4-b1** `thread::spawn/join` 协作式线程执行体 + shared/thread-local 全局语义
- [x] **F4-b2a** `SharedState`：线性内存/堆/通道/宿主互斥/cv 表收拢（worker 私有 `Vm` 的共享底座）
- [x] **F4-b2b1** GC 数据面（对象表/索引/自由表/finalizer/统计/root 集）迁入 `SharedState`
- [x] **F4-b2b1** `WorkerPool`：atomic 自旋队列 + `counting_semaphore` 唤醒 + `binary_semaphore` 完成（独立测试）
- [x] **F4-b2b2a** shared 全局位图/共享单元迁入 `SharedState`（多 worker 共享同一格）
- [x] **F4-b2b2b** `Vm::fork_for_thread()`：私有模块/普通全局 + 共享 `SharedState`；shared 全局跨 fork 可见
- [x] **F4-b2b2c** `thread::spawn/join` 投递到 WorkerPool（fork Vm + binary_semaphore 完成；当前池大小 1）
- [x] **F4-b2b2d1** 2 worker 真并行：shared 单元 atomic_ref、输出自旋锁、worker 活跃时暂缓 GC
- [x] **F4-b2d2** 池开到 hardware（`CUPEL_WORKERS` 可覆盖，上限 64）；堆分配加轻量锁；shared 单元 atomic_ref；输出自旋锁
- [x] **F4-b2d3a** 通道跨 worker：deque 通道表 + 自旋锁 + data/space 信号量
- [x] **F4-b2d3b1** cv 跨 worker：谓词循环 + counting_semaphore 等待/notify
- [x] **F4-b2d3b2a** 静止点 GC：worker 活跃期间延迟回收，最后一个 worker 结束后在安全点补做
- [x] **F4-b2d3b2b1** 活动 `Vm` 注册表 + GC 扫描所有已注册执行体的根
- [x] **F4-b2d3b2b2** 安全点停车协议（主动停止世界，超时回退 deferred）
- [x] **F4-b2c-a** 线性内存 futex：`memory.atomic.wait32/wait64/notify`（原子计数 + counting_semaphore 桶）
- [ ] **F4-b2c-b** 用 futex 替换 select 定时分支等剩余睡等/自旋
- [x] GC 根覆盖所有活动/挂起执行体（含挂起 fiber 的 locals/stack/exns）
- [ ] **F4-b2d** 写屏障原子化
- [ ] **F4-b2e** 抢占式安全点 + TSan/压力测试
- [x] `std::atomic` 的 wait/notify / exchange / compare_exchange / fetch_sub / fetch_and·or·xor
- [x] 线性内存 futex 指令（wasm `memory.atomic.wait/notify`；FEAT-FUTEX-001..005）
- [ ] F-M-P 调度器、抢占式安全点、协作挂起。**交接第一块已落地**（2026-11-27）：`fiber f(args)` 会把执行体放进待取池（`steal_push`），并用 `handoff_pending` 让 main 的通道接收知道"还有外部生产者"。**仍缺**：没有 worker 去池里取活（`worker_loop` 空闲时阻塞在 `wake_` 上，只在跑完 thread 任务后才试取）——需要"每 worker 一个常驻 Vm"；因此开关默认关闭（`CUPEL_FIBER_HANDOFF=1` 可试，打开后 docs/guide/09 的生产者/消费者会挂住）
- [x] 无缓冲通道（cap=0）的发送/接收会合
- [x] **多线程 GC 协同、写屏障原子化**（FEAT-F4-GC-004/005，2026-11-28）：
      **写屏障原子化**——SATB 批次发布从"`gc_mu` + 共享 vector"改成**无锁 chunk 栈**
      （MPSC CAS 压入、标记线程一次 `exchange(nullptr)` 整串取走、chunk 走回收栈复用），
      并加**关闸协议**（`satb_closing` + `satb_inflight` 的 Dekker 式互见）保证去锁后不漏标；
      mutator 热路径上不再有任何全局锁。
      **同时修掉一个确定性死锁**：清扫曾把 `gc_mu` 的 `lock_guard` 作用域**包住整个清扫**，
      于是清扫是 `gc_mu → p.mu`，而分配路径（`alloc_new_slab`）是 `p.mu → gc_mu` —— 标准 ABBA，
      4 worker × 30 万次分配 **5/5 必挂**（同一份代码在小用例里只表现为"整份套件偶发挂住"）。
      **定位手段**：`CUPEL_TEST_TRACE=1`（框架逐用例打印）+ `CUPEL_GC_WATCHDOG=<秒>`（超时打印
      协调面全部原子状态与**标记线程所处阶段**，`marker_stage=3000003` 直接指出"卡在等 3 号分区锁"）。
      **回归**：快冒烟（GC 压力下 4 worker 分配）+ 慢门控（`CUPEL_SLOW_TESTS=1`，4×30 万，
      逆向验证：恢复旧作用域 → 该用例 150s 超时挂死；修好后 <45s 通过）。
      (a) **写屏障原子化已实现（未提交）**：`flush_satb` 的全局 `gc_mu` 换成**无锁 chunk 栈**
      （MPSC CAS 压入 / 标记线程一次 `exchange(nullptr)` 整串取走，chunk 走回收栈复用），
      并加了**关闸协议**（`satb_closing` + `satb_inflight` 的 Dekker 式互见）保证去掉锁之后不漏标。
      代码在工作区，**故意没提交**——原因见 (b)。
      (b) **发现一个 HEAD 上就存在的确定性死锁**（与本次改动无关，已用 `git stash` 收起改动复现）：
      4 个 `thread::spawn` 各自 30 万次 GC 分配 + join，**5/5 必挂**；把次数降到 5 万则 5/5 通过。
      最小复现 `build/dbg_nostc.cc2`（等价脚本，去掉 `debug_gc` 也行）。
      **影响**：`cupel_unit_lang` 因此整份套件会挂住（ctest 900s 超时），
      单个用例 `gc.parallel_marking_shares_work_across_vms` 即可复现。
      **这意味着"并发标记 + 多 mutator 分配"下的停车/唤醒协议有漏洞**——正是本条要修的东西。
      先把死锁修掉，才能验证 (a)。
- [x] 多线程压测用例（8 线程 × 5 万原子累加）
- [ ] TSan CI 实跑 / `guarded_by` 标注
- [ ] 线程性能目标（§6.10：8 核 ≥6.5×）。**用户 2026-11-28 裁定：转 CI 硬件验收，开发机不再投入**（本机是 6P(SMT)+8E+2LP-E，唯一能对照「8 核」的 8 个 E 核实测只有 3.30×，那是硬件形态而非调度器问题）。已交付**可信的 CI 门禁**：`tools/ci/check_thread_scaling.py` + `Tests/bench/thread_scaling_gate.cmake` + ci.yml 的 perf-scaling job——①只认**同构大核**簇（Windows 按 EfficiencyClass、Linux 按最高频档），E 核不当分母；②绑 **N 个物理核**（连同其全部逻辑核），不是"前 N 个逻辑核"；③历史口径：同一 N 任务脚本绑 1 核 vs N 核，5 对取比值中位；④**机器不具备条件时 SKIP 而非失败**，具备条件才按 ≥6.5× 判红。Linux 的 `--affinity`（CPU 列表 + sched_setaffinity）与 sysfs 拓扑识别本轮补齐（此前在 Linux 上是空实现，CI 数字会错）。**本机验证**：门禁正确报 SKIP（6 个大核 < 8）；真实判定待 CI 的 8 大核机器
- [x] worker 池大小可配置：默认 `hardware_concurrency()`、`CUPEL_WORKERS=N` 覆盖、上限 64（FEAT-SCHED-004）

## 6. 标准库（§8）

- [x] `std::println/print`、`std::sqrt`、字符串插值运行时拼接、`str_from_i64`
- [x] 字符串：size / 内容比较 / `split_ws` / `to_i64` / 文件读写基础
- [x] `std::vector<T>`：push_back/size/下标/for/嵌套容器/resize/pop_back/push_back/emplace_back(string 元素)/sort/reverse/swap/assign/clear/empty/first/last/capacity/reserve/shrink_to_fit/index_of/contains/insert/erase
- [x] `std::pair`、`std::map<std::string, i64>`（add/get/key_at/val_at/迭代）
- [x] `std::optional<T>`（早期仅限图类型，现已放开到标量）、`std::expected<T,E>`、`std::unexpected`
- [x] `std::unique_ptr`、`chan<T>`、`thread`、`std::atomic`、`std::mutex`、`std::condition_variable`、`std::after`
- [x] `std::format` 基础 `{}` 占位（字符串/整数）
- [x] `std::format` 浮点/布尔实参、`{{`/`}}` 转义
- [x] `std::format` 的 `{:d}` / `{:x}` / `{:b}` / `{:o}` / `{:.Nf}` 说明符
- [x] `std::format` 宽度/对齐/组合精度/整数进制/字符串宽度
- [x] `std::format` 填充字符（`{:0>5}` / `{:*^7}`）
- [x] `std::format` 符号说明符 `{:+}`
- [x] `std::format` 的 `{:#x}` / `{:e}` / `{:f}` / `{:g}` 说明符
- [x] `std::format` 的 `{:#b}` / `{:#o}` 前缀说明符
- [x] `std::format` 的 `{:c}` 字符说明符
- [x] `std::format` 组合宽度+字符（`{:>3c}`）
- [x] `std::format` 其余说明符（数值/字符/字符串/宽度/对齐/填充/精度/进制前缀；locale 不在初稿范围）
- [x] `std::string::find` / `std::string::substr`
- [x] `std::string::starts_with` / `ends_with` / `contains` / `replace`
- [x] `std::string::trim` / `append`
- [x] `std::string::to_upper` / `to_lower`（ASCII）
- [x] `std::string::insert` / `erase` / `split(sep)`
- [x] `std::string` 的 repeat/rfind/substr/find/trim/count/replace_first/compare/split(limit)
- [x] `string.replace_last(from,to)`
- [x] `string.find_last_of(chars)`
- [x] `string.find_first_of(chars)`
- [x] `std::string` 其余查找形态（find_first_not_of / find_last_not_of）
- [x] `std::set<T>`：insert / contains / size / erase / clear（`set<f64>` 元素按位型存，不再被数值截断塌键，FEAT-STD-147，2026-11-26）
- [x] `for s do (v)` 的 std::set 有序迭代（`set<i64>` / `set<f64>`，后者按位型还原，FEAT-STD-148）
- [x] `std::map::contains` / `erase`
- [x] `for m do (kv)` 支持 `map<f64, V>`（键按文本存、迭代解析回 f64，FEAT-STD-150，2026-11-26）
- [x] `map<f64,V>.keys()` 返回真正的 f64 快照（FEAT-STD-151，2026-11-26）
- [x] `map<bool,V>.keys()` 返回真正的布尔快照（FEAT-STD-155，2026-11-26）
- [x] `for m do (kv)` 支持 `map<bool,V>`（FEAT-STD-156，2026-11-26）
- [x] `set<f64>.values()` 返回 `vector<f64>`（FEAT-STD-157，2026-11-26）
- [x] 格式说明符零填充 `{:08}` / `{:08x}` / `{:>06}` / `{:<06}`（FEAT-STD-158，2026-11-26）
- [x] `for s do (v)` 支持 `std::set<bool>` 迭代（FEAT-STD-159，2026-11-26）
- [x] 插值表达式内允许字符串字面量（`"[(m["a"])$]"`，FEAT-STD-160，2026-11-26）
- [x] `std::format` 的零填充与 `println` 对齐（`{:08}`/`{:08x}`/`{:>06d}` 全部零填充，FEAT-STD-158 用例同时覆盖两条路径，2026-11-26）
- [x] map 下标直接赋值 `m[k] = v`（保留 `+=`）
- [x] map 标量值支持 f64（reinterpret）与 string 句柄（i32 存取），迭代同步
- [x] map<i64,V> / map<f64,V> / map<bool,V> 键（f64 按格式化文本、bool 按 0/1 文本，均不再静默塌键，FEAT-STD-145/146）、`map.keys()` / `map.values()` 快照（用户类型键仍待办）
- [x] `optional<图类型>` 的 has_value / value_or
- [x] 值类型 `std::optional<i64>` / `optional<std::string>` / `optional<f64>`（装箱 flag/value；f64 按位型存取，FEAT-STD-149，2026-11-26）
- [x] `optional.value()`（空则 trap）
- [x] `vector.index_of` / `vector.contains`（线性扫描；`vector<f64>` 按位型比较，FEAT-STD-152，2026-11-26）
- [x] `vector.sort()` 无比较器默认升序（整数/布尔/浮点）
- [x] `vector.fill(value)` 全区间填充
- [x] **迭代器/views/ranges 其余算法**（FEAT-STD-ALGO-001）：`std::sort`/`stable_sort`/`reverse`/`unique`/`fill`/`find`/`count`/`sum`/`min_element`/`max_element`/`take`/`skip`/`for_each` 的自由函数形态。**边界**：`take/skip` 是拷贝不是零拷贝视图、sort 仍是 O(n²) 冒泡、`min/max_element` 当前只支持 i64/f64/string 元素（其它宽度是 `optional::value_or` 的既有缺口，sema 显式拒绝而不是给垃圾值）、`for_each` 不接受带捕获闭包。顺带修掉 `v.sort()` 空容器时 `len-1` 回绕导致的越界
- [x] **`optional<T>` 通用载荷通路**（FEAT-STD-OPT-001，2026-11-27）：修掉“只有 i64/f64/string 能用”的既有缺陷——`optional<i32/f32/bool/u32/…>` 按真实宽度装箱与读回（f32 不再被截断、裸值不再被当句柄），`value()`/`value_or()`/`emplace()`/赋值/返回统一；顺带放开 `min/max_element` 的标量元素。**既有边界**（不在本次范围）：裸标量传给 `optional<T>` 形参仍不装箱、`optional<T>` 结构体成员赋值因 `gc_barrier` 导入预扫描缺口仍编译失败、`optional<图类型>` 不装箱、每次装箱 16 字节且不回收
- [x] `std::fs_exists` / `fs_is_directory` / `fs_current_path` / `fs_file_size` / `fs_create_directory` / `fs_remove` / `fs_read_text` / `fs_write_text` / `fs_rename` / `fs_copy_file`
- [x] 文件系统 stdlib 映射（exists / is_directory / current_path / file_size / create_directory / remove / read_text / write_text / rename / copy_file）
- [x] `std::fs_read_dir(path)` -> `vector<string>`
- [x] `std::fs_join(a, b)`
- [x] `std::fs_parent(path)`
- [x] `std::fs_filename(path)`
- [x] `std::fs_extension(path)`
- [x] `std::fs_stem(path)`
- [x] `std::fs_absolute(path)`
- [x] `std::fs_is_file(path)`
- [x] `std::fs_relative(path, base)`
- [x] `std::fs_canonical(path)`
- [x] `std::fs_temp_directory()`
- [x] `std::fs_remove_all(path)`
- [x] `std::fs_copy_directory(from, to)`
- [x] `std::fs_create_directories(path)`
- [x] `std::fs_hard_link(from, to)`
- [x] `std::fs_resize_file(path, size)`
- [x] `std::fs_last_write_ms(path)`
- [x] `std::fs_is_symlink(path)`
- [x] `std::fs_read_symlink(path)`
- [x] `std::fs_is_empty(path)`
- [x] `std::fs_set_current_path(path)`
- [x] `std::net_hostname()`（网络映射第一项）
- [x] `std::fs_read_lines(path)`
- [x] `std::fs_append_text(path, text)`
- [x] `std::fs_write_lines(path, vector<string>)`
- [x] `std::env_names()`
- [x] `std::env_remove(name)`
- [x] `std::env_has(name)`
- [x] `std::string::replace_all(old, new)`
- [x] `std::set<T>::empty()`
- [x] `std::optional<T>::reset()`
- [x] `std::optional<T>::emplace(v)`
- [x] `std::expected<T,E>::emplace(v)`
- [x] `std::env_get` / `std::env_set`
- [x] `std::process_id`
- [x] `std::process_sleep_ms`
- [x] `std::time_now_ms`
- [x] `std::time_unix_ms`
- [x] 进程映射（env / pid / sleep / 单调时钟 / 墙钟）
- [x] 网络基础：`std::net_hostname()`
- [x] 网络映射：TCP（listen/connect/accept/send/recv/port/close）+ DNS（net_resolve）（FEAT-NET-001..003）
- [x] 网络轮询：多 fd 就绪等待 std::net_poll(fds, timeout_ms)（FEAT-NET-004；select 封装仍未有）
- [x] `expected<T,E>.value_or(default)`
- [x] `expected.value()` / `error()` 用错通道时 trap（bad_expected_access）
- [x] `expected.error_or` + 直接初始化（T / unexpected）
- [x] `expected` API 完整（has_value/value/error/value_or/error_or + 直接初始化）
- [x] `std::error` 最小消息类型（message 字符串 + `error().message()`）
- [x] 编译期错误码体系：ErrCode 枚举 ↔ `docs/reference/errors.md` 双向一致性门禁（`tools/ci/check_error_codes.py`，38 个枚举值全覆盖）
- [x] **脚本侧 `std::error` 错误码/分类**（FEAT-ERR-CODE-001）：真内建类型（16 字节块：`code:i64` / `category` / `message`），`e.code()`/`e.category()`/`e.message()`；`--checked-bounds` 越界给 `bounds` 分类；`std::unexpected("...")` 旧形态保留（code=0 / category=user）。**两处用户可见语义变化**：`catch(e: std::string)` 不再接住 bounds 越界；`throw("msg")` 抛 string 不再被 `catch(e: std::error)` 接住

## 7. 宿主互操作（§9）

- [x] `import cpp.<mod>` + 自由函数 + 常量 + 标量封送（i32/i64/bool/f64）
- [x] 宿主类型 handle 路径：构造 / 字段 get-set / 方法，4 字节句柄
- [x] 编译期 schema 校验、运行期未绑定 `E_LINK_0500`
- [x] **F6** v0.19 Facade：`host_module<"name", lambda>` + `cupel::Module` + `VM::register_module<T>()`（初稿已废弃宏）

- [x] `thread` 线程 API（§6.1/§6.3/§6.9）：`join` / `detach` / `joinable` / `id` / `thread::current_id()`；`detach` 后线程结束自动回收，运行退出前等待所有 detach 线程（FEAT-THR-020/021）；**重复 join trap `E_RT_0407`**（旧实现第二次 join 会等一个已被消耗的信号量→死锁，FEAT-THR-022）
- [x] `thread::list()` 与线程名 `name`/`set_name`（§6.9 可观测性，FEAT-THR-023）：`thread::list()` 每行 `id=… name=… joined=…`
- [x] `thread` 的 `park()` / `unpark()`（§6.1，FEAT-THR-024）：许可上限 1、可提前给许可；park 用 2ms 轮询 + `gc_poll_stop()` 参与 STW 协议；detach/join 之后 unpark 安全
- [x] **`thread` 剩余 API**（§6.9，FEAT-THR-025，2026-11-28）：①`t.cancel()` 协作式取消（**复用**每 32 条指令的 GC 批次做检查点，每指令零新增；实测开销 **+0.34%**，在噪声内），取消后线程以 `E_RT_0408` 结束、`join` 有限时间返回、token 不泄漏；②`t.blocking()` = entersyscall，STW 停车时**不等它**但**根快照仍扫它**——实测停车等待从 93ms（等满 200ms 超时）降到 **0µs**。**边界**：取消是协作式的（卡在不可打断的宿主调用里要等返回）；`t.blocking()` 是 **self 语义**（接收者只为 API 形状，只覆盖紧随其后的那一次宿主调用）；脚本层看不到取消状态（`join` 是 void，状态在 ABI 返回值上）
- [x] 宿主 → 脚本回调（无捕获 lambda/函数名；`std::function<void(std::string)>` + 字符串编组）
- [x] **带捕获闭包**作为一等函数值（§2.9，FEAT-CLOSURE-001）：值语义捕获（创建时快照）、闭包可存变量/作实参/作返回值、嵌套闭包自动向上传播捕获；**边界**：写捕获拒绝（E_SEMA_0211）、捕获容器/用户类型拒绝（E_SEMA_0210）、作 sort 比较器/宿主回调/thread 入口/cv 谓词/按名字直接调用拒绝（E_SEMA_0212）；**环境记录 v0.1 不回收**（与 expected 箱子同策略，计入 runtime_bytes 第三本账）
- [ ] 回调仍只支持无捕获 lambda/函数名（带捕获闭包跨宿主边界需环境存活协议，见上一条边界）
- [x] 宿主对象 handle generation + `__release` thunk（release 后旧句柄失效）
- [x] 宿主对象在脚本作用域出口自动 `__release`（generation++ / 析构调用）
- [x] `gc::root<script_ref>` + 宿主 root 集：宿主持有的脚本对象按强根扫描（F8 收口）
- [x] 字符串跨边界（std::string 形参/返回值，§9.5）
- [x] **span 跨边界**（§9.5，FEAT-SPAN-001/002）：脚本侧 `std::span<T>` 是 12 字节视图头（`v.span()` 不复制元素、`[]`/`at` 越界 trap、可作形参/返回值/结构体字段）；跨边界按初稿映射成 `(ptr,len)` 两个 i64，宿主 `span_function<&f>` 零拷贝重建 `std::span`，可写 span 的回写对脚本立即可见。**边界**：仅标量元素、无 subspan/迭代、调用点未自动展开（需手写 `s.data(), s.len()`）、`const` 只读未强制
- [x] **枚举/重载/多返回值跨边界**（§9，2026-11-28 核实：**三项都已交付**，原条目过期）：**枚举**——宿主侧只看到底层 i32，脚本侧需显式 `c as int` / `n as Color`（`enum.host_boundary_roundtrip`、`enum.reject_implicit_int`）；**重载**——同名不同形参签名，编译期按类型/个数据决议，链接名由注册表生成为 `名字$(签名)`（6 条 `interop.overload_*`：按类型、按个数、歧义拒绝、无匹配拒绝、重复签名拒绝、链接名唯一）；**多返回值**——宿主返回 `std::pair<A,B>`，线上是 wasm multi-value，脚本侧 `.first/.second` 直取（8 条 `interop.multi_return_*`，含结果个数不匹配 trap、不可坍缩成标量等负向）。实测 `--filter=interop` 46 用例 / 157 断言、`--filter=enum` 全绿
- [x] **C++ 异常 → 脚本 `std::error` 的 thunk 映射**（§9.4，FEAT-ERR-HOST-001，2026-11-28）：`invoke_host` 的 try 覆盖"实参编码 → thunk 本体 → 结果解码"整段，宿主抛异常时构造 16 字节 error 块（code/category/message）并走既有 catch 展开路径。映射：`system_error`→`io`（code=`error_code().value()`）、`invalid_argument`/`out_of_range`→`bounds`、其余 `std::exception`→`runtime`；**非 `std::exception`（如 `throw 42`）也给固定 message 而不是 trap**。message 按 UTF-8 边界截断到 512 字节。新增自定义节 `cupel.err` 携带 `std::error` tag（否则跨模块 catch 没有匹配键）。**边界**：仓外/手工 wasm 没有该节时退化为 trap；宿主返回 `std::expected` 的 ABI 仍未支持（只能脚本组合 catch+unexpected）
- [ ] 性能预算（§9.8）。**2026-11-28 三件事**：①**发现测量口径错了**——原基线用`s = s + 1.0`（能被超指令融合），带 `call` 的循环体不能，差值混进"失去融合"的代价，把开销算大了数倍；新增**形状匹配口径**（以脚本函数调用为基线）后，6 次运行符号一致：宿主调用比**脚本函数调用便宜 69–148 ns/call**。②**第三刀已落地**（FEAT-PERF-002）：`bind_host` 时把链接名解析成 thunk 指针、逐调用直连，同二进制 A/B 实测 **−8.5 ns/call**（旧口径噪声 ±40ns，比改进还大，所以加了 `--ab`）。③**按字面 10ns 不可达**：剩余 ~100ns 是解释器执行一条 `call` 指令自身的成本（脚本函数调用比宿主调用更贵即证），要压下去需 F5/§19.5。**待用户裁定验收口径**（已登记 deviations）

## 8. 错误模型（§10 / §23）

- [x] 稳定错误码 `E_SYN_*`/`E_SEM_*`/`E_LINK_*`/`E_LOW_*`/`E_WASM_*`/`E_RT_*`
- [x] `throw`/`catch`/`rethrow`、字符串/用户类型载荷、未捕获异常诊断
- [x] `expected` 双通道；trap 与异常分离
- [x] `panic([msg])` 基本终止流程
- [x] panic/trap 逻辑回溯（帧索引）
- [x] panic 符号化（`cupel.names` name section）完整流程（§18.7）
- [x] `--checked-bounds` 可恢复越界模式（越界抛 `std::error`，`catch(e: std::error)` 可捕获；FEAT-ERR-002）
- [x] `elif` 链全分支 return 作为块尾时 lowering 栈不平衡（`E_WASM_0304`；FEAT-ELIF-002）
- [x] 宿主异常穿越边界的统一转换（`try/catch` → 脚本运行时陷阱）

## 9. 编译器流水线（§12 / §26）

- [x] 慢速路径：AST → sema → lower → wasm（当前唯一路径）
- [ ] **F5** 快速路径：Parser 单遍直发、不物化 AST（初稿默认路径）。**已落地真直发器**（FEAT-F5-DIRECT-001，2026-11-28）：token 流上 Pratt 即发射、**不建 AST**（1MB 时 AST 节点 0 vs 176409）、默认启用 + 子集外整体回退、`--dump-pipeline` 可观测、前向引用走槽位预留（无回填无补丁）+ 惰性签名收集。**1MB 子集体 60.3ms vs AST 158.9ms = 2.64×**。**仍未达标的部分（诚实）**：子集只到"标量 + 函数 + 控制流 + 前向引用"，字符串/`println` 插值、容器、用户类型、泛型都回退 ⇒ **仓库示例语料 100% 回退**，"默认快速路径对真实脚本生效"还差字符串 + 宿主打印通道；另有三条已登记偏差（运行期选路而非 §12.3 编译期标记、`E_SEM_0002/0008` 映射、`-O1` 走 AST）

  **用户 2026-11-28 把验收标准提到"全量"**：17 个 `examples/*.cc2` **全部**走 `pipeline=direct` 且与 AST
  路径 stdout/退出码**逐字节一致**（没有百分比豁免）。已做成机器门禁 `cupel_direct_coverage`
  （`tools/ci/check_direct_coverage.py`）：`EXPECTED_FALLBACK` **只许变小**，清零前该门禁一直红。
  **当前 4/17**（`01_hello.cc2`、`04_value_types.cc2`、`11_operators.cc2`、`16_stdlib_extras.cc2`）。**阶段 B 已落地**：用户值类型（布局/对象帧/构造/方法调用/sret/运算符/无体比较/析构/move/copy/brace init/成员链赋值）、模块级标量、占位符 + 回填（后定义全局先发 5 字节 LEB 占位，收尾回填并校验类型）。**阶段 C 进行中**：`std::string` 成员/形参/返回值/方法（size/to_upper/to_lower/trim/contains/starts_with/ends_with/replace/repeat/substr/find）、字符串比较/拼接、`std::vector<T>`（元素构造/拷贝/析构、push_back/size/empty/clear/下标）、`std::map<std::string,i64>` 与 `std::set<i64>`（下标读写/contains/size/insert）、`std::to_string`、`std::min/max/abs`、println 格式说明符（`x`/`d`/`.Nf`/宽度/对齐）。**02 已走 direct**：宿主对象字段（std::fs::File = ()）、std::mutex()/std::unique_lock(m)（构造即加锁、块尾解锁）、宿主字段方法（ile.is_open/write/close）、析构方法 noexcept（不做异常传播检查）。**03 已走 direct**：	hrow（用户类型载荷经 lloc_runtime 装箱计入第三本账）/	ry/catch（类型匹配 + catch(_)）/ethrow()、字符串/整数载荷、catch 变量在 handler 结束析构、s 转换、std::expected<i64,std::string>（ok/v/e 合成类型 + std::unexpected）、宿主导入按需登记（无容器不导入 lloc）。**06 已走 direct**：std::pair<std::string,i64>（合成用户类型）、容器形参/返回值（map 句柄 / vector 12 字节头 sret）、or <容器> do (v) 迭代（vector/map/set）、split_whitespace、sort(:(a,b) -> bool = {...})（lambda 提升为内部函数 + 冒泡交换）、契约 pre/post（失败打印 contract pre/post violated: <fn> + trap）、std::fs::File.open/read_all、vector 初始化列表与 resize（截断 + 标量扩容零填充）。分阶段计划（每阶段可独立验证）：
  | 阶段 | 内容 | 目标示例 |
  |---|---|---|
  | A ✅ | 字符串常量池 / 插值 / `println` | 01 |
  | B | 用户类型：`type`/成员/构造析构/`this` 修饰符/方法调用/`@value` | 11 ✅（02 待字符串成员/宿主类型/异常；04 待析构/容器）|
  | C | 容器与字符串成员 + 全局标量 + `shared`（vector/map/set/pair/optional/string 方法）| 06、16、04、07(部分)|
  | D | 异常：`try`/`catch`/`throw`/`rethrow`/`expected`/`std::error` | 03、17(部分)|
  | E | 接口与资源：`@interface`+vtable、`unique_ptr`/`make_unique`、虚析构 | 05 |
  | F | 并发：`fiber`/`chan`/`atomic`/`select`/`after`/`shared` | 08、09、14 |
  | G | 泛型/概念（单态化）| 12、13 |
  | H | 互操作宿主导入（`cpp.mod` 注册表、宿主类型/字段/回调）| 10、15 |
  | I | 杂项：`@enum`/`concept`/多值返回/`out` 参数/`static` 局部/`defer`/`unsafe`/
        格式说明符/`runtime.debug_gc`/`fs` | 07、13、17 |

  体量评估（agent 与我一致）：**≥8–15k 行新发射器 + 一个能在 token 流上工作的类型表**，
  乐观 **4–6 个等量回合**。"一个回合清完 17 个"只能靠 direct 内部转调 AST，
  被 `check_deps.py` 白名单与 `CompileResult.ast == nullptr` 断言双重挡住——**不做**。
- [ ] HIR / MIR / SSA 与 pass 管线
- [x] 优化器：常量折叠 + 代数恒等式
- [x] 死代码消除：`panic()` 之后的不可达语句
- [ ] 优化器其余 pass：内联/超指令/逃逸分析（§26）
- [x] `--opt` 常量折叠（算术/比较/逻辑/字符串）+ 常量 if/三元/while 消除
- [x] `--opt-stats`（折叠次数到 stderr）
- [ ] `--emit=mir` / `--verify-ir` 与其余优化
- [x] 优化差分测试：`--opt` 与未优化同源码输出一致
- [x] golden 优化快照（字节数 + FNV-1a）
- [ ] IR 不变式 / 反证用例
- [x] 编译时间预算（1MB 源码 -O2 ≤ 400ms / -O1 ≤ 120ms）。2026-11-27 收口（`bench/diag/gen_1mb.py`，release，各 15 次）：**-O1 最小 114.0ms / 中位 117.9ms**、-O0 最小 114.0 / 中位 116.9、`--fast` 最小 94.4 / 中位 99.0。三处改动：prescan 的 4 次全树遍历合成一次、去掉每函数一份 FuncType 拷贝（3.2 万次小 vector 分配）、`func_index_` 改为按 NodeId 直接下标。明细见 performance.md

## 10. CLI / REPL / 工具链（§24）

- [x] `cupel run file.cc2`、`--emit=wasm|wat|ast`、退出码
- [x] `cupel-docexec` / `cupel-doccheck` / bench 冒烟工具
- [x] `--repl` 逐行基础（每行独立编译执行，无跨行状态）
- [x] **F9** REPL 持久会话（§24.3 最小版，FEAT-F9-REPL-001）：回放式会话——顶层绑定跨行存活、`:list`/`:save`/`:help`、编译/运行失败不终止会话、表达式自动回显；纯文本合成逻辑放在 `cupel.driver`（`repl_source*`/`repl_looks_like_binding`/`repl_*_statement`）并有单测
- [x] `cupel` **无参数默认进 REPL**（§24.1，与 `--repl` 等价；CLI 用例 ⑦ 改为喂 stdin 验证）
- [x] **REPL 剩余**（§24.4–24.6，FEAT-REPL-002，2026-11-28）：多行续行（括号/块注释未闭合或行尾 `{`·`(`·`,`·`->` 触发，提示符切 `... `）、`:type`（只走词法/语法/sema，**不执行**；确定不了就明说，绝不猜）、`:wat`（最近一次成功编译的产物全文）、`:reset`、`:history`（4 位右对齐、多行条目对齐）。纯逻辑全在 `cupel.driver`（7 个单测），`tools/cupel.cpp` 只留 IO。**边界**：行编辑/Tab 补全/Ctrl-C 仍未做；`:type` 用空 HostSchema（宿主类型不可解析）；语法错误贴近行尾时诊断可能指向探针包装记号；仍是回放式 O(n²) 且副作用会重放
- [x] **REPL 行编辑 / Tab 补全 / Ctrl-C**（FEAT-REPL-003，2026-11-28）：退格/←→/Home/End/Delete/Ctrl-K/Ctrl-L，UTF-8 按字符边界、CJK 按双列宽；Tab 补全候选来自 transcript 可见标识符 + 关键字 + `:` 命令名（单候选直补、多候选列清单）；Ctrl-C 三段语义（有输入→清行/取消续行、空行首次提示、二次退出）。`std::cin.get()` 被 `check_hygiene.py` 的 pause 规则禁止，改用 `ReadConsoleA` + 4 个最小 Win32 声明（零 C 头）；管道 stdin 原样走 `getline`，每条输入读完即 `suspend()` 把 Ctrl-C 还给系统。**边界**：真终端行为无法在 CI 自动验证（建议有人开控制台冒烟一次）；POSIX 无行编辑（termios 是 C 头）；↑↓ 历史导航未做；交互控制台下现在**默认打印提示符**（此前需 `CUPEL_REPL_PROMPT=1`），管道行为逐字节不变
- [x] `main(args)` argv 注入（CLI → Vm::set_argv → argv_vector）
- [x] `cupelc` 的 `--opt` / `-O1` / `-O0` 档位
- [x] `cupelc` 输出缓存（`--cache=<dir>`，按源码内容寻址）
- [x] **`cupelc` 模块编译/链接**（FEAT-LINK-001/002，2026-11-28）：多文件输入 `cupelc a.cc2 b.cc2`，按 `import` 依赖 **DFS 拓扑排序**、每模块编成**独立 wasm 实例**、依赖导出写入 export 段、依赖方发 `import` 函数，运行时 `bind_modules` 绑到依赖实例导出（不是静态焊成一个大模块——各实例 data 段都从 `kDataBase=1024` 起，静态合并会撞地址；这也正是初稿 §8「跨模块调用 = wasm import 函数 + 运行时链接器」的形态）。`.wasm` 输入按"已编译模块"参与，`--link` 只做导入表↔导出表检查。新增三个精确链接码 `E_LINK_0501/0502/0503`（缺模块/缺导出/签名不匹配），与 `E_LINK_0500` 的"宿主导入未注册"分开。实测 `cupelc app.cc2 math.cc2 --run` → `add = 5 / mul = 20`。**已知边界**：跨模块 ABI 只支持 i32/i64/f64 标量（字符串跨模块编译期拒绝）；AST 路径尚无跨模块支持（子集外文件回退时报 `E_LOW_0300` 并说明原因）
- [x] 产物自校验（lower 后 decode + validate + golden 快照）
- [ ] `wasm-tools` 外部集成与签名

## 11. 文档与示例（§20 / §25）

- [x] 指南 01–16、参考手册、internals 文档
- [x] 文档示例全部可执行（58 块）
- [x] 示例 01–12 全绿 + 特性回链门禁
- [x] 示例手工运行说明与 CI 门禁一致（run-all 循环不再误含 10；说明 10 必须走 `host_demo`）
- [x] `docs/deviations.md` 偏差账本
- [x] 同步关键章节：02/09/14/15/16、internals/gc、reference/builtins·errors、examples README 到当前调度/互操作状态
- [x] 同步测试计数（22 项）与 CLI argv 用法（guide 13 / internals）
- [x] `docs/internals/scheduler.md` 与实现同步（wait_idle/析构、无缓冲通道、GC stress、atomic）
- [x] `docs/internals/gc.md` 与实现同步（stress / pinned / escape）
- [x] `docs/internals/testing.md` 与实现同步（**2026-11-27 复核：879 用例 / 49 文件 / 27 项 CTest**；此前文档写 610 用例 / 45 文件 / 22 项）
- [x] `docs/internals/modules.md` 与工具约束同步（bench 最小 Win32 声明）
- [x] `docs/internals/architecture.md` 数字/优化器描述同步（**2026-11-27 复核：879 用例 / 565 特性 / 27 项 CTest**；此前写 612 用例 / 371 特性 / 22 项）
- [x] `docs/internals/performance.md` 补线程扩展观测（1 vs 8 线程）
- [x] `docs/internals` 六个文档与实现同步（architecture / gc / modules / scheduler / testing / performance）
- [x] v0.20 语法示例 `examples/13_v020_syntax.cc2`
- [x] 压力/互操作/并发示例语料扩展（`14_concurrency_stress` / `15_interop_advanced`，纳入 examples 门禁）
- [x] bench/ 五个基准脚本（fib/method_call/binary_trees/thread_scaling/gc_stress）+ cupel-bench 冒烟门禁
- [x] cupel-bench 输出 GC total/live/runs
- [x] **deltablue-lite 基准与 RSS 报告**（2026-11-27）：`bench/diag/deltablue.cc2` = 1000 节点自引用链（GC 堆）+ 1000 条接口约束 × 8 轮虚派发传播 + 12000 短命对象压 GC；实测执行 **435.5ms**、**4.6 M 指令/秒**、GC 3 轮（208 KB 分配 / 23 KB 存活）、**RSS 11.2 MB**，checksum 稳定。**边界**：没有 v3 的 mark/unmark 规划器与 chain 优化；也**没有**与 Wren/Node 的横向对比（要同机同负载，属于下一条「Wren 对齐硬指标」）

## 12. 性能与内存正确性（§19 / §21）

- [ ] Wren 对齐硬指标（§19.3 门禁表）——**仍需同机同负载的对手实现实测**；本地基准（含 deltablue-lite）与 CI 报告任务已就绪（见 performance.md）
- [x] `cupel-bench` 输出 RSS（`rss_kb`，Windows WorkingSet / Linux ru_maxrss）
- [x] **CI 基准报告任务**（2026-11-27）：`.github/workflows/ci.yml` 的 `bench-report` 每次 CI 跑`fib`/`method_call`/`binary_trees`/`gc_stress`/`deltablue`，把执行时长/指令数/GC 轮数/RSS 打成表；**不进硬门禁**（runner 与本地 CPU 不同，硬阈值会误报），只保证"数字不会悄悄失效"
- [x] `gc_stress` / `binary_trees` 的 RSS 与 GC 占比报告（`docs/internals/performance.md`）
- [x] ASan 日常 CI 零缺陷（主/ci/asan/O1/O2）
- [ ] UBSan 日常 CI 零缺陷
- [x] ASan 预设本机 21/21 零报告（修掉 `do_throw` 里 handler 引用悬垂导致的 container-overflow）
- [ ] TSan 并发套件零报告（Linux）
- [x] ASan 下 `-O1`/`-O2` 报告数一致性（两者均 22/22、0 非预期报告）

---

## v0.21 §22 实施状态（2026-11-27）

- [x] **图类型自动判定**（§22.2）：按类型引用图做 SCC（含容器元素 / `optional` / `*T` / 基类边），
      自环或 SCC>1 一律判为图类型并走 4 字节句柄布局（FEAT-GC-015）。示例 07、docs 11 §4.4 已转绿。
- [x] **删除旧的引用语义标注**（§22.2）：写旧标注报 `E_SEMA_0201` 并提示改用自引用字段（FEAT-GC-016）；
      测试/示例/基准已全部迁移到"自引用字段"的新写法。
- [x] **doccheck 支持 v0.21 的新写法**：`**预期输出**：` + ```text 围栏块（原先只认 `<!-- output: -->`，
      文档改成新写法后输出比对会静默失效）——已用"故意改错一行"的反例验证会失败。
- [x] **§22.5 图类型含资源字段 = 编译期错误**：已实现（FEAT-GC-017，`Bad` 含 `std::fs::File` 直接 E_SEMA_0201）。
- [x] **§22.4 `--dump-object-kinds` 验收口径**：已实现（`cupel x.cc2 --dump-object-kinds` 打 `object-kind<TAB>名字<TAB>类别<TAB>字节`）；FEAT-GC-018 用判定语料逐条核对（value/graph/resource）。
- [x] **§22.3 静态终点**：§22.3.1 的 1/2/4 条已有回归用例（FEAT-GC-019：作用域出口、break/continue、提前 return、move 参数；FEAT-GC-020：成员逆序）。**仍未覆盖**：第 6 条模块级用户类型变量（`g: G = ()` 被 sema 拒绝）。第 3 条 `out` 参数已实现（FEAT-GC-021：用户类型按地址传递，调用方提供存储并负责销毁；标量 out 仍随 v0.2 多值返回交付）。

- [x] **三本账分离**（§22.1）：`GcStats` 的 `graph_bytes`（用户图类型对象）/ `storage_bytes`（容器与字符串存储）/ `runtime_bytes`（运行时内部对象），三者互不重叠；FEAT-GC-022 用三个程序分别核对。**第三本账已补全**（FEAT-GC-030，2026-11-28）：fiber/主执行体的 `ExecCtx` 各 vector 容量、闭包环境、channel 缓冲与通道对象、ThreadTask/park 信号量、宿主 mutex、cv/atomic 等待信号量、optional 箱子、fiber 完成信号都计入；新增 `runtime_live_bytes`（**当前占用**）与累计值分开，实测 run1 cum=692/live=692 → run2 cum=1384/live=692。**仍缺**：expected 箱子实际落在 `storage_bytes`（要改需新增 `alloc_runtime` ABI 面）；大量 `str_*`/`vector_*` 存储走直接 `host_alloc`、未计入 `storage_bytes`（第二本账的既有偏差）

## FAIL（违反初稿约束，按规则必须修或由用户豁免）

| ID | 初稿约束 | 当前实现 | 证据 | 处理 |
|---|---|---|---|---|
| F4 | §6 真 M:N 线程/调度器 | fiber 协作式；`thread::spawn` 跑在 `CUPEL_WORKERS` 个 worker 上（默认 `hardware_concurrency`），每 worker 本地队列 + work stealing；共享全局/chan/cv/futex/join/atomic 与 STW GC 可用；分配堆已分区（每分区 bump arena + 独立锁，分配热路径无全局锁），join 期间由阻塞方 solo 回收，并发 `println` 已逐行原子。**已启用**：阶段 B 并发标记（根分片 + 跨 Vm 偷取 + 按轮次停车握手 + SATB 接线与批量发布，见 scheduler.md §14）；**并发缺陷已修**（2026-11-27）：worker Vm 运行期不再析构，改为退役到墓地、只在"无 worker / 无 STW / 标记 phase==0"时销毁；ASan 连跑 3 次全绿、`gc.parallel_marking` 在 GC stress 下连跑 6 次全绿。**§6.1 投影已改正**（2026-11-27）：`thread::spawn` = 真 `std::thread`（`join` 走 `std::thread::join`），不再投递 worker 池；`Vm::module_` 改共享指针使 fork O(1)；新增 `CUPEL_MAX_THREADS`（默认 256）与超限 trap。A/B：8 线程原子累加 15.0–16.7s → 10.9–11.5s。**复用已落地**（FEAT-F4-THR-002）：退役 Vm 进自由表复用 → spawn+join **580µs → 140µs/次**（本机裸 std::thread 下限 64µs、初稿预算 20–30µs，仍差约 2–5×，记为已知差距）。**仍缺**：② 运行中执行体迁移/抢占式安全点（F4-b2e）；③ TSan 全绿（仅 Linux CI 可验）；④ §6.10 8 核 ≥6.5× 需同构核环境验收 | 2026-11-26 `run_ns` 口径：并发分配 4 worker **3.21×**（阶段 A ≥2.5× 达标）、8 worker **5.66×**；独立计算 8 worker **2.91×**（本机 6P+8E+2LP 异构核，超过 6 worker 回落 E 核；任务数=worker 数才公平，见 performance.md）。CI 已加 `perf-scaling` job 沉淀同构核数据 | 继续实现 ①②；③④ 需用户确认验收环境或书面豁免 |
| F22 | §22（v0.21 硬约束） | **已清零（2026-11-28）**：图类型自动判定（SCC）、旧引用语义标注已删、doccheck 新格式、§22.5 图类型含资源字段编译期错误、§22.4 `--dump-object-kinds` 语料、§22.3.1 第 1–6 条全部到位；**本轮补齐最后两项**：①`static` 退出期**逆序**析构（`FEAT-F22-STATIC-DTOR`：非托管用户类型可作 static，只在初始化成功路径登记 `(槽地址, 析构 thunk)`，`_start` 返回后 LIFO 销毁、trap 时只销毁已初始化的，登记表在 `SharedState` 所以 worker Vm 只登记不收尾）；②`make_unique` 用户对象账目单列（`FEAT-F22-ACCOUNT`：新增 `cupel.alloc_graph` 计入 **graph_bytes**，平凡对象仍记 storage）。`--gc-stats` 三本账各自机器可查 | 证据：`container_test` 的 5 条 static 用例（含 worker 归属、trap 后只销毁已初始化）与 `gc_test` 的 `make_unique_object_accounting` 全绿；`cupel --gc-stats` 实测 graph 32 / storage 40 / runtime 429 三账分开，且 `GC 分区累计 = graph + 直调 gc_alloc` 单列（storage/runtime 在别的堆，如实说明不凑数）| **无剩余项**；两项均已实现并登记 deviations |
| F5 | §12.1 默认快速路径（单遍直发，无 AST） | 只有 AST 慢速路径；fast/full 差分门禁已建立（`FEAT-F5-DIFF-001`），`--fast` 已实现第一步（跳过自校验，省 ~12–15%，产物字节不变）；收益上限测算：单遍直发预计 39ms → ~26ms，1MB 可到 100–110ms < 120ms 预算（见 performance.md）| `docs/deviations.md` | **BLOCKED（架构级）**：要把语义检查从「二次遍历 AST」改为「解析时就地检查」，并让 lower 直接消费 token 流；这是 P4 的主体重写，需要独立的一轮完整预算，不适合在零散回合里动 |
> **2026-11-28 用户裁定：三条都不给豁免，全部必须实现。**
> **进展**：F22 已于同日晚**清零**（两项遗留补齐，见下表）；F4 与 F5 仍在进行中。
> - **F4**：维持 FAIL，继续优化调度器/GC 去逼近 §6.10 的 8 核 ≥6.5×（不接受"按实测口径放宽"）。
> - **F5**：**必须按初稿实现单遍直发**（不接受"性能预算已达标所以保留 4 遍"）。
> - **F22**：**必须补齐两项**——static 退出期析构、`make_unique` 用户对象账目单列。
>
> 因此这三条仍留在 FAIL 区，**在它们真被实现之前不得宣称目标完成**。

## v0.20 初稿新增（2026-11-21 用户修订）

- [x] `elif`：展开为 `else if`（语法糖）
- [x] 参数后缀糖 `(x: T')` / `(x: T&)` / `(x: T&&)`
- [x] 省略类型的 `(x)` = forward（复用模板单态化）
- [x] 默认参数传递改为 copy（标量按值）
- [x] copy 参数与值类型整体拷贝的资源成员深拷贝（vector 递归克隆 / map·set 克隆表 / 入口拷贝 + 出口析构；FEAT-COPY-002..005）
- [x] copy 参数与用户值类型赋值调用用户自定义拷贝构造/赋值运算符（`out this, that` / `inout this, that`；FEAT-COPY-008/009）
- [x] `std::vector<用户类型>` 整体拷贝逐元素调用用户拷贝构造（FEAT-COPY-011；嵌套 `vector<vector<用户类型>>` 的内层仍位拷贝，见 deviations）
- [x] 成员赋值 `obj.m = v`（含容器成员的值类型）深拷贝 + 用户赋值运算符优先（FEAT-COPY-010）
- [x] **F10** 容器元素拷贝语义：`push_back` 的嵌套 vector / pair / 值类型元素深拷贝，具名资源类型元素编译期拒绝（§22.11；FEAT-COPY-006/007）
- [x] 类型后缀 `'`：变量声明常量（赋值编译期错误）
- [x] 自由函数重载（按实参个数/类型决议）
- [x] 成员函数重载（跳过 this，类型/默认值决议，歧义报错）
- [x] 参数默认值（`f:(x: int = init)`；默认表达式暂限字面量/不引用名字）
- [x] `?:` 三元表达式（右结合，数值统一）
- [x] pack 展开（`...`）与类型参数包：值变长 `xs...: T`（FEAT-VAR-001）、`requires` 约束（FEAT-REQ-001）、类型参数包 `Ts...: type` 与 `xs: Ts...` 展开（FEAT-PACK-001/002）
- [x] 泛型特化/偏特化：同名多声明分组 + `requires T is X` 条件 + 优先选特化（FEAT-SPEC-001/002）
- [x] **concept 定义与 `is` 约束（cpp2 签名式 + 内置约束名 + has_member/sizeof/is 谓词）**：`C: concept = (T) -> bool = { return ...; };`、`<T: C>` 在实例化点求值、约束不满足报 `E_SEMA_0213`、未定义约束名报 `E_SEMA_0200`；泛型类型的约束同样检查（FEAT-GENERIC-008，2026-11-27）。边界：概念体只允许单条 `return`、不能调用另一个 concept、`has_member` 只查字段
