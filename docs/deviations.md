# 施工偏差登记

> **初稿 `draft/Cupel设计初稿.md` 只由用户修订**（见 `AGENTS.md`）。
> 本文件是施工中发现的所有偏差的**唯一登记处**，初稿 §15.4 不再由 agent 填写。
> 每条应能对应到代码/示例/测试，并给出决策与交付计划。

| 日期 | 参照文件 | 章节/行 | 偏差描述 | 决策 |
|---|---|---|---|---|
| 2026-11-21 | examples/10_interop.cc2、host/host_demo.cpp | §9.3/§9.6 | 宿主类型（构造/方法/字段）已落地（4 字节句柄）；宿主→脚本回调与宿主对象生命周期回收未实现 | 回调需要一等函数值（本版未交付）；对象由注册表持有到 VM 结束，v0.5 随 handle generation/root 交付 |
| 2026-11-21 | modules/cupel.lower.cppm、cupel.sched | §6.1/§6.6 | F-M-P 调度器未实现：`fiber` / `thread::spawn` 是调用点顺序执行体，通道满/空无法挂起 | v0.3 里程碑交付；示例 09 的容量因此按"装下整批"设置 |
| 2026-11-21 | modules/cupel.syntax.parser.cppm | §12.1 | 只有 AST 慢速路径；"Parser 单遍直发、不物化 AST"与优化器（§26）尚未实现 | v0.2.5/v0.16 里程碑交付；当前所有功能走同一慢速路径 |
| 2026-11-21 | tools/cupel.cpp | §24 | REPL 未交付：无参数时明确报"v0.2 交付"并以码 2 退出 | v0.2 里程碑交付；CLI 契约测试已锁退出码 |
| 2026-11-21 | modules/cupel.sema.cppm | §2.9 | 泛型 `-> _` 用"第一个参数的实际类型"推导；无约束/特化/偏特化 | v1 诚实边界；示例与测试只依赖该形态 |
| 2026-11-21 | modules/cupel.interp.cppm | §5.1/§5.3 | GC 已改为异步并发（SATB 写屏障 + 快照根 + 后台标记/清扫），但根与对象体仍是**保守扫描**（任意 32 位字等于句柄即保留）；无分代/无增量标记、无精确 gcmap | 精确 gcmap 随 §26 的 HIR 类型信息交付；保守扫描只误保活、不误回收 |
| 2026-11-21 | modules/cupel.sema.cppm、examples/07 | §5.2 | 初稿写"脚本侧无手动 GC API；runtime.debug_gc() 仅供调试"，实现保留了 `gc::collect` / `live_bytes` / `total_bytes` / `num_collections`，并新增只读诊断 `gc::phase` / `gc::concurrent_cycles`（示例 07 与测试依赖） | 后台触发仍是唯一自动路径（阈值触发，脚本无感）；这些入口不改变回收时机，仅作调试/断言，后续随 `runtime.debug_gc()` 统一 |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §22.11 | stdlib 容器**整体拷贝**（`w := v`）仍被拒绝（`E_LOW_0300`）；v0.12 要求深拷贝 | 深拷贝需要逐元素拷贝构造/析构的递归簿记；在 §8 容器批次补齐，当前不静默浅拷贝 |
| 2026-11-21 | modules/cupel.sema.cppm、parser.cppm | §8 | `std::optional<T>` 只支持 `T` 为 `@managed`（4 字节句柄）；值类型 optional 需要 flag+载荷布局 | 随 §8 stdlib 交付；其它形态 sema 明确报错 |
| 2026-11-21 | modules/cupel.sema.cppm、lower.cppm | §8 | `std::map<K,V>` 只支持键 `std::string`、值标量；下标只支持 `+=`，迭代一次产出 pair 快照 | v1 子集；其它键/值类型与更多修改形态随 §8 交付 |
| 2026-11-21 | modules/cupel.driver.cppm、examples/06 | §24.1 | `main(args)` 的 argv 注入未实现；示例 06 固定 `examples/data/words.txt` | v0.2 随 CLI/REPL 交付；`args` 参数目前在 sema 拒绝 |