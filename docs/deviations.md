# 施工偏差登记

> **初稿 `draft/Cupel设计初稿.md` 只由用户修订**（见 `AGENTS.md`）。
> 本文件是施工中发现的所有偏差的**唯一登记处**，初稿 §15.4 不再由 agent 填写。
> 每条应能对应到代码/示例/测试，并给出决策与交付计划。

| 日期 | 参照文件 | 章节/行 | 偏差描述 | 决策 |
|---|---|---|---|---|
| 2026-11-21 | modules/cupel.lower.cppm | §2.1 | v0.20 默认 copy 参数用 mem_copy 按字节复制到被调帧，不调用用户 `operator=` 拷贝构造，也不在退出时析构该副本；含 vector/unique_ptr/string 资源成员的副本会浅拷贝 | 简单值类型语义正确；资源成员需要逐成员拷贝构造/析构，列入 TODO |
| 2026-11-21 | modules/cupel.interp.cppm | §8 | 值类型 optional<i64> 用宿主堆 16 字节 {flag,value} 装箱；装箱不参与 GC/finalizer，重复赋值会留下旧箱 | 语义正确（不可变载荷），后续可改为 GC 分配或复用槽 |
| 2026-11-21 | modules/cupel.lower.cppm | §2.4 | `is` 已支持静态（同型/接口向上）与运行时向下（对象 vptr 对比目标类型方法表）；只对带方法表的类型有效，纯标量走静态判定 | vptr 对比是当前对象模型的等价实现；wasm GC 落地后可换成 ref.test |
| 2026-11-21 | modules/cupel.interp.cppm | §5.1/§5.3 | GC 控制面仍用 `std::recursive_mutex`（对象表/free 表/内存增长同临界区；临界区内会 host_alloc） | 按 AGENTS 0.1 登记为性能边界；TODO 迁移项：拆成 atomic/semaphore，临界区最小化 |
| 2026-11-21 | examples/10_interop.cc2、host/host_demo.cpp | §9.3/§9.6 | 宿主类型 handle + generation / `__release` / 作用域自动 release / `std::string` 编组 / 回调 / `script_ref` + `gc::root` 已落地；仅剩**带捕获闭包**与宿主侧对象成员调用 API | 回调支持无捕获 lambda/函数名；F8 清零 |
| 2026-11-21 | modules/cupel.interp.cppm | §6.1/§6.6 | `fiber` 与 `thread::spawn/join`：fiber 为协作式（ExecCtx/量子/chan/select/mutex/join 让出）；thread 投递到 worker 池真并行（池默认 `hardware_concurrency()`，`CUPEL_WORKERS` 可覆盖），shared 全局/chan/cv/futex/STW GC 已跨 worker；**仍缺**运行中执行体迁移、TSan 全绿与 §6.10 扩展目标 | F4-b2e 继续；每轮实测扩展比见 `docs/internals/performance.md`（2 worker 1.52×，8 核 6.5× 未达成）|
| 2026-11-21 | modules/cupel.syntax.parser.cppm | §12.1 | 只有 AST 慢速路径；"Parser 单遍直发、不物化 AST"与优化器（§26）尚未实现 | v0.2.5/v0.16 里程碑交付；当前所有功能走同一慢速路径 |
| 2026-11-21 | tools/cupel.cpp | §24 | REPL 未交付：无参数时明确报"v0.2 交付"并以码 2 退出 | v0.2 里程碑交付；CLI 契约测试已锁退出码 |
| 2026-11-21 | modules/cupel.sema.cppm | §2.9 | 泛型 `-> _` 用"第一个参数的实际类型"推导；无约束/特化/偏特化 | v1 诚实边界；示例与测试只依赖该形态 |
| 2026-11-21 | modules/cupel.interp.cppm | §5.3/§5.4 | 根集合已精确（对象字段/容器/全局/帧局部走 `cupel.gcmap`；操作数栈走**动态句柄标记**而非 per-pc 静态栈图）；无分代/无增量标记 | 语义上不再保守扫描；若后续需要 per-pc 栈图（JIT/精确暂停），再随 §26 补齐 |
| 2026-11-21 | modules/cupel.sema.cppm、examples/07 | §5.2 | 曾暴露脚本侧 `gc::collect/live_bytes/total_bytes/num_collections/phase/concurrent_cycles` | **已修复**：脚本侧只保留 `runtime.debug_gc()`；统计改为 C++ `Vm::gc_stats()`（FAIL F1 清零） |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §22.11 | stdlib 容器**整体拷贝**（`w := v`）仍被拒绝（`E_LOW_0300`）；v0.12 要求深拷贝 | 深拷贝需要逐元素拷贝构造/析构的递归簿记；在 §8 容器批次补齐，当前不静默浅拷贝 |
| 2026-11-21 | modules/cupel.sema.cppm、parser.cppm | §8 | `std::optional<T>` 只支持 `T` 为 图类型（4 字节句柄）；值类型 optional 需要 flag+载荷布局 | 随 §8 stdlib 交付；其它形态 sema 明确报错 |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §8 | `std::map<K,V>` 只支持键 `std::string`、值标量；下标只支持 `+=`，迭代一次产出 pair 快照 | v1 子集；其它键/值类型与更多修改形态随 §8 交付 |
| 2026-11-21 | modules/cupel.driver.cppm、examples/06 | §24.1 | `main(args)` 的 argv 注入未实现；示例 06 固定 `examples/data/words.txt` | v0.2 随 CLI/REPL 交付；`args` 参数目前在 sema 拒绝 |
| 2026-11-23 | modules/cupel.lower.cppm | §2.1/§22.11 | 曾：v0.20 默认 copy 参数按 `mem_copy` 整块浅拷贝，含 vector/map/set 的副本与调用者共享缓冲（双析构风险）；值类型整体拷贝也只搬标量成员，容器成员丢 len/cap | **已修复**：新增 `emit_copy_value` 统一深拷贝路径——vector 递归克隆、map/set 克隆新表、copy 参数进帧并在出口析构独立副本；含 unique_ptr/锁守卫的 copy 参数编译期拒绝（`E_LOW_0300`）。证据：FEAT-COPY-002..005 |
| 2026-11-23 | modules/cupel.lower.cppm | §22.2 | 曾：copy 参数与值类型整体拷贝不调用用户自定义拷贝构造/赋值运算符，且用户值类型赋值会把 rhs 地址存进 lhs（变成别名） | **已修复**：`emit_copy_value` 优先调用 `operator=(out this, that)`；`a = b` 调 `operator=(inout this, that)` 或逐成员深拷贝；特殊成员函数的 `that` 参数按引用语义（否则 copy ctor 自递归）。证据：FEAT-COPY-008/009 |
| 2026-11-23 | modules/cupel.lower.cppm | §22.11 | 曾：`std::vector<用户类型>` 的整体拷贝（`w := v`）用 `vector_clone` 整块位拷贝元素，不调用用户拷贝构造 | **已修复**：元素含用户拷贝构造时改为 lower 内联循环逐元素调用（FEAT-COPY-011）。**边界已收口（2026-11-26）**：`vector<vector<标量>>` 整体深拷贝可用；最内层是带析构责任的用户类型时，**在构造处**（push_back/emplace）即报 `E_LOW_0300`，不再存在"静默位拷贝"路径（FEAT-COPY-012） |
| 2026-11-23 | modules/cupel.lower.cppm | §22.11 | 曾：聚合成员赋值 `obj.m = v` 用 `mem_copy` 整块搬，含 vector 成员的值类型会与 rhs 共享元素缓冲 | **已修复**：改走用户赋值运算符或 `emit_copy_value` 深拷贝（FEAT-COPY-010）|
| 2026-11-24 | modules/cupel.lower.cppm | §2.1 | 曾：`elif` 链所有分支都 return 且该 if 是块尾时，`lower_block_value` 补占位值后未置 `emitted`，末尾又补一次（`E_WASM_0304 栈高度 2 != 1`）| **已修复**：补值分支置 `emitted = true`；新增 FEAT-ELIF-002，示例 13 恢复自然的全分支 return 写法 |

| 2026-11-25 | modules/cupel.interp.cppm | §6.7 | 曾：线程体（`thread::spawn` 的第一个实参）**及其调用链**里分配 图类型 对象在**编译期**被拒绝（`E_SEMA_0201`，原 GUARD-001/002 用例）；根因是 GC 数据面容器在共享 `SharedState` 里、锁却在每 Vm 的 `gc_thread_->mu`（4 worker × 400 次 `Node()` 即 0xC0000374 堆损坏）| **已修复**：`SharedState::gc_mu` 成为数据面唯一锁、`gc_thread_->mu` 删除；编译期拒绝与其检查代码删除，改为回归用例 FEAT-F4-GC-001/002（`Tests/Unit/lang/scheduler_test.cpp`）。仍存边界：多线程 GC（每线程根/并行标记/原子屏障）与 TLAB 未落地，worker 活跃期间 GC 只记 deferred |
| 2026-11-25 | build/Tests（一次性实验，非产品代码） | §6.7 | 为确认 FEAT-F4-GC-001 能否区分「每 Vm 一把锁」的旧实现，临时用 `thread_local` 互斥量模拟旧行为后运行该用例：进程**长时间无输出**，被用户判定为挂起并中止，未写出任何断言失败信息。疑似堆损坏（0xC0000374）后 Windows 错误报告等待交互，或损坏导致的死锁 | 该实验只做一次、不得重复；今后复现堆损坏类缺陷必须在 ASan 或单用例（`--filter=`）+ 输出重定向下进行，并先关闭 WER UI。修复后的正向用例保留为门禁（4×400 并发分配 + 线程体分配） |
| 2026-11-24 | modules/cupel.syntax.parser.cppm | §2.2 | `new T(args)` 在 cupel 里映射为 `std::make_unique<T>(args)`（返回 `unique_ptr<T>`，不是裸指针 `T*`）；`delete p` 映射为「提前析构 + 置空」 | 语言没有裸指针类型（§4.3 句柄设计），独占所有权统一走 unique_ptr；`delete` 对非 unique_ptr 操作数报错（FEAT-DEL-001） |
| 2026-11-24 | modules/cupel.syntax.parser.cppm | §2.2 | 变长参数 `xs...: T` 未实现：`...` 被忽略、参数退化为单个 T | 需要 parser 标记 + sema 把参数类型合成 `vector<T>` + 调用点构造容器（联动改动），本轮评估后回退半成品；先记录现状，保持未勾 |
| 2026-11-24 | modules/cupel.interp.cppm + tools/interop-bench.cpp | §9.8 | 宿主调用开销实测 inline 241.9ns/op、handle 307.4ns/op（预算 <10/<25ns） | 解释器外呼路径的逐调用固定成本；需要导入索引内联与无 std::function 分派的快路径，属 §9.8 后续里程碑；登记为性能边界，不构成豁免 |
| 2026-11-24 | modules/cupel.interp.cppm | §5.4/§6.6 | ASan 语言套件第二次偶发失败（全量 ctest 中 cupel_unit_lang 一次 Failed）；单独重跑 4 次、全量 ASan 重跑 1 次均 24/24 通过 | 与 2026-11-23 登记的「未复现挂起」同源，疑似 STW 停车/唤醒竞态；保留风险，若可复现按 FAIL 处理 |
| 2026-11-24 | modules/cupel.wasm.binary.cppm | §6.3 | 全局变量段的 init expr 曾只编码 i32/i64，f32/f64 全局初值走 i32_const（运行时读成 0）| **已修复**：按 ValType 生成 f32_const/f64_const（LE 字节），解码同步支持；FEAT-ALIAS-002 覆盖浮点全局 |
| 2026-11-23 | modules/cupel.interp.cppm | §5.4/§6.6 | GC 事件纪元快路径上线后，`ctest --preset asan` 曾观察到**一次** `cupel_unit_lang` 挂起（进程 5 分钟仅 7.6s CPU，未复现；随后 ASan 全量 2 次、语言套件 3 次均通过）| 疑似停车/唤醒竞态（每 Vm 的 `stw_owner_` 非共享、`gc_park_sem_` 的 release 可能被重复消费）。列为稳定性风险：后续重复压力测试定位；复现即按 FAIL 处理 |
| 2026-11-23 | modules/cupel.interp.cppm | §5.4 | 停止世界停车的等待已改为计数信号量唤醒（每个执行体 park 后 release），但仍**没有**实现每轮 STW 的硬时限测量基线；`stw_wait_us` 只记录最近一次 | 观测字段已接入 `gc_stats()`/基准；< 0.5ms 硬目标需专用基准复测（TODO 保留） |
| 2026-11-23 | modules/cupel.interp.cppm | §6.4 | 线性内存 futex 已落地（`memory.atomic.wait32/wait64/notify`，0xFE 前缀）；实现细节：256 个"原子等待计数 + counting_semaphore"桶按地址哈希，不同地址共享桶会产生规范允许的虚假唤醒；wait 阻塞的是**宿主线程**而不是执行体让出，worker 池里会占用一个 worker | 桶哈希/宿主阻塞是 v0.3 的诚实边界；threads 的原子 load/store/RMW 指令仍随 TODO §2 继续，futex 语义不变 |
| 2026-11-23 | modules/cupel.lower.cppm | §22.11 | 曾：`vector::push_back` 的**元素**拷贝采用移动语义——嵌套 vector 元素搬 12 字节头后把源清零、`pair` 元素整块 `mem_copy`（pair 内含 vector 时共享缓冲）、具名 `unique_ptr` 元素隐式转移 | **已修复（FAIL F10 清零）**：元素统一走 `emit_copy_value` 深拷贝（vector 递归克隆、pair 递归、值类型成员递归），源对象保持完整；资源类型元素只接受 `make_unique(...)` 临时对象，具名 `unique_ptr` 编译期拒绝。证据：FEAT-COPY-006/007、STD-VECTOR-007 |
| 2026-11-25 | modules/cupel.rt.memory.cppm | §3.4/§6.7 | 曾试做「线性内存容量内 grow 不搬移 + 8 MiB slack」作为分区堆的前置：单元测试 35/35 与内存语义都通过，但 cupel_docs 的 guide/05 接口示例出现 call_indirect 表槽 3452816845（0xCDCDCDCD，未初始化）越界；回退后 63/63 文档块恢复全绿 | 已回退，未进主干。结论：改线性内存必须保证新页在可见前零化，并单独跑 cupel_docs（唯一覆盖对象构造到 vtable 槽的端到端门禁）；下次做分区堆时先写「新页零化」单测再改实现 |
| 2026-11-26 | modules/cupel.lower.cppm / interp | §6.4 | 曾：并发 `std::println` 不是逐行原子（插值拆成多次 print 调用，两个 worker 交错到单词内部，150 次出现 5 次）| **已修复**：运行时新增 `out_begin`/`out_end` 输出事务（线程局部持有标记 + 共享自旋锁），lower 把一次 print/println 的全部片段包进同一事务；压测 200 次零交错，证据 FEAT-THR-015 |
` 被拆散）。语言侧没有"一次打印调用 = 一次原子写"的保证 | 需求：对齐 Go 的 per-call 原子输出。方案：运行时提供输出事务（`out_begin`/`out_end` 或 `print_line_str`），lower 把一次 print/println 的所有片段包进同一事务；随后把该测试改成"每行必须完整"的压测用例。**未修**（下一轮首要项）|
| 2026-11-26 | modules/cupel.interp.cppm (`br_table` 分支) | §2（wasm 一致性） | **`br_table` 解码已实现、运行期跳转曾不可用（已于本轮修复）**：`wasm.binary` 已把标签表放进旁路池（FEAT 待建），但用 `single_func_module` 构造的最小模块（`block; local.get; br_table [0] default 0; end; i32.const 10`）调用即 trap：`pc 超出函数体范围（缺少 end）`。TODO 里原先写的“解码器直接拒绝”（wasm.binary.cppm:958）已过时，真实缺陷在解释器的落点计算/ctrl 栈收缩 | 需求：按 `do_br` 的规则统一 `br_table` 的落点与 ctrl 栈收缩（当前手写逻辑与 `do_br` 不一致），修好后补用例（单层 + 跨两层标签各一条）|
| 2026-11-26（修复） | modules/cupel.interp.cppm | §2 | 上一行登记的 `br_table` 运行期 trap 已修：落点改为 `end_pc+1`/`jump_pc`，ctrl 栈对非 loop 目标收缩到 `cidx`（与 `do_br` 完全一致），并补上 stack_tags 处理；INT-CTRL-006 覆盖单层与跨两层标签 | 说明：本轮修复后该偏差条目仅作历史留痕 |
| 2026-11-27 | modules/cupel.lower.cppm | §22.3.1 第 3/6 条 | **`out` 参数与模块级用户类型变量未实现**：`take: (out r: G) = { ... }` 报 `E_LOW_0300 out 参数在 v0.1 子集中尚未实现`；`g: G = ()` 报 `E_SEMA_0201 模块级变量的 `()` 初值只用于资源句柄与 atomic`。因此 §22.3.1 的六条销毁时机里，第 6 条（全局/static 局部随线程结束销毁）无法用用例覆盖。**第 3 条 `out` 参数已实现**（2026-11-27，FEAT-GC-021）：用户类型按地址传递，调用方提供存储并负责销毁；标量 `out` 仍拒绝（需要多值返回） | 需求：`out` 参数按 §22.3.1 第 3 条实现（调用方提供存储并负责销毁）；模块级用户类型变量按第 6 条实现（线程局部、随线程结束销毁）|
| 2026-11-27 | modules/cupel.sema.cppm | §22（v0.20 Base 任意类）| **普通类虚派发已实现**（`virtual this` → vptr + call_indirect；基类实现可继承；切片语义与 C++ 一致）；**收口（同日）**：带数据成员的基类已可继承（基类子对象占 offset 0 起的 base.size、字段默认值递归写入、虚派发与 `unique_ptr<Base>` 上转型可用），纯数据基类同样可继承。**全部收口（同日）**：基类的零参构造函数（FEAT-IFACE-012）与**带参**构造函数（FEAT-IFACE-013，`this: Base = (a, b)` 解析成构造实参表）都已在派生构造时调用。| 说明：本条偏差关闭 |
