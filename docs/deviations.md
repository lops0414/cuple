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
| 2026-11-21 | modules/cupel.interp.cppm | §6.1/§6.6 | `fiber` 与 `thread::spawn/join` 均实现协作式调度（ExecCtx/量子/chan/select/mutex/join 让出；thread 型有独立全局视图）；仍单 OS 线程，无 futex/worker 池/抢占 | F4 剩余部分随 worker/futex 交付；语言表面不变 |
| 2026-11-21 | modules/cupel.syntax.parser.cppm | §12.1 | 只有 AST 慢速路径；"Parser 单遍直发、不物化 AST"与优化器（§26）尚未实现 | v0.2.5/v0.16 里程碑交付；当前所有功能走同一慢速路径 |
| 2026-11-21 | tools/cupel.cpp | §24 | REPL 未交付：无参数时明确报"v0.2 交付"并以码 2 退出 | v0.2 里程碑交付；CLI 契约测试已锁退出码 |
| 2026-11-21 | modules/cupel.sema.cppm | §2.9 | 泛型 `-> _` 用"第一个参数的实际类型"推导；无约束/特化/偏特化 | v1 诚实边界；示例与测试只依赖该形态 |
| 2026-11-21 | modules/cupel.interp.cppm | §5.3/§5.4 | 根集合已精确（对象字段/容器/全局/帧局部走 `cupel.gcmap`；操作数栈走**动态句柄标记**而非 per-pc 静态栈图）；无分代/无增量标记 | 语义上不再保守扫描；若后续需要 per-pc 栈图（JIT/精确暂停），再随 §26 补齐 |
| 2026-11-21 | modules/cupel.sema.cppm、examples/07 | §5.2 | 曾暴露脚本侧 `gc::collect/live_bytes/total_bytes/num_collections/phase/concurrent_cycles` | **已修复**：脚本侧只保留 `runtime.debug_gc()`；统计改为 C++ `Vm::gc_stats()`（FAIL F1 清零） |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §22.11 | stdlib 容器**整体拷贝**（`w := v`）仍被拒绝（`E_LOW_0300`）；v0.12 要求深拷贝 | 深拷贝需要逐元素拷贝构造/析构的递归簿记；在 §8 容器批次补齐，当前不静默浅拷贝 |
| 2026-11-21 | modules/cupel.sema.cppm、parser.cppm | §8 | `std::optional<T>` 只支持 `T` 为 `@managed`（4 字节句柄）；值类型 optional 需要 flag+载荷布局 | 随 §8 stdlib 交付；其它形态 sema 明确报错 |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §8 | `std::map<K,V>` 只支持键 `std::string`、值标量；下标只支持 `+=`，迭代一次产出 pair 快照 | v1 子集；其它键/值类型与更多修改形态随 §8 交付 |
| 2026-11-21 | modules/cupel.driver.cppm、examples/06 | §24.1 | `main(args)` 的 argv 注入未实现；示例 06 固定 `examples/data/words.txt` | v0.2 随 CLI/REPL 交付；`args` 参数目前在 sema 拒绝 |
