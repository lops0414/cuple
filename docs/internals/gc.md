# 托管堆与 GC

> 适用版本：v0.3+（图类型 路径）　｜　读者：要改回收器、或要判断"这块内存谁负责"的人　｜　对应设计章节：§5、§22

## 1. 先说边界：只有 图类型 进 GC

cupel 有**两条**销毁路径，永远不要混淆：

| 对象 | 谁负责销毁 | 时机 |
|---|---|---|
| 普通 `type`（含 `@value`）| RAII：作用域退出/析构函数 | 确定的、编译期可知的（见 [指南 11](../guide/11-ownership-and-raii.md)）|
| `图类型 type` | **GC**（标记-清除）| 不确定的、运行期判定不可达时 |

所以"GC 在跑"并不意味着"内存随时可能被收走"：一段只操作普通对象的脚本，GC 一次都不会启动。
这也是为什么 `gc_count`（回收次数）可以当作"到底有没有用托管对象"的探针。

## 2. 对象头与句柄

脚本侧持有的指针是 **4 字节句柄 = 宿主堆里的载荷偏移**（不是绝对地址），
对象头压在载荷**前面**，共 16 字节（`abi::kGcHeaderBytes`）：

```
载荷偏移 h:   h-16      h-12     h-8            h-4        h ... h+size
           [ size u32 ][ mark u32 ][ finalizer u32 ][ reserved u32 ][ 载荷 ]
```

- `size`：载荷字节数（8 字节对齐，最小 4）；
- `mark`：本轮标记位（0/1，不是三色——三色/epoch/pinned 的完整位布局在
  `cupel.rt:object` 里，属设计全集，当前回收器只用到 mark）；
- `finalizer`：finalizer 的 **wasm 函数索引**（0 = 没有）；
- `reserved`：必须为 0（写入时钳制）。

为什么句柄是"偏移"而不是"地址"：宿主堆可以整体搬运/重建，而脚本只认偏移；
也让"失效句柄"有一个明确的值（`0xFFFFFFFF`）而不是"野指针"。

## 3. 分配：`gc_alloc(size, finalizer)`

```
size 0 → 4；向上 8 字节对齐
若 不在回收中 且 本次回收后累计分配 > 阈值(默认 64 KiB) → gc_start_async()（内部）
   （**异步**：启动后台标记线程后立刻返回；标记期新分配对象按黑色处理）
free list 里找第一个 size 足够的块（first-fit）→ 复用
否则 host_alloc(size + 16) 新开一块
   → 载荷偏移 = base + 16
清零载荷（复用块必须归零：上一任租客的字节会变成"读到脏数据"的陷阱）
写头：size / mark=并发期?1:0 / finalizer / reserved=0
更新 gc_total_bytes_ / gc_live_bytes_ / gc_alloc_since_
```

**更正（2026-11-28 实测核对）**：GC 的 `host_alloc` **不**走 `cupel.rt:heap`——它直接在解释器维护的线性内存上 bump 分配、用 free-list 立即复用，**没有** quarantine、**没有** per-object poison。
`cupel.rt:heap`（64 KiB Slab + bump + quarantine + 毒化）目前**只有单测在用**，是 §4.1 骨架的独立实现，
尚未接进 GC 分配路径。两套分配器的差别（含 UAF 可观测性差异）登记在 `docs/deviations.md`。
bump **只能回退到"最后一个仍未释放的块"之后**——quarantine（对释放块的可选保留期）与 live 块都会挡住回退，
所以不存在"`p == bump.top()` 就 rewind"那种会覆盖活对象的捷径。

## 4. 回收：并发标记-清除（SATB）+ 保守根扫描

### 4.1 相位与并发协议

```
idle --(分配超阈值，自动)--> marking --(标记栈+屏障队列全空)--> sweeping --> idle
```

- **快照根（SATB）**：进入 marking 时把 `globals_ / locals_ / stack_ / exns_` 的
  32 位字拷进屏障队列，作为标记栈的初始工作项；后台线程从队列里取句柄展开。
- **写屏障**：`store_mem`（含 `mem_copy`）在 marking 相位把被覆盖的旧字和写入的新字
  都塞进屏障队列（Yuasa + 插入式混合），保证"标记期间新形成的引用"不漏标。
  非标记相位只多一条原子读，零额外分配。
- **新分配置黑**：marking/sweeping 期间分配的对象直接 `marked = true`，
  避免 sweep 把还没扫描到的新对象当白对象回收；下一轮开始时统一清零重标。
- **并发清扫**：marking 结束后在同一后台线程里 sweep；对象表、free list、
  finalizer 队列与分配路径共用一把递归锁，分配与清扫因此互斥但不阻塞标记。
- **触发是后台无感的**：分配累计超过阈值就在分配路径里启动后台标记，脚本不需要、
  也没有显式的"启动异步回收"API；`runtime.debug_gc()` 是唯一调试入口（同步跑完一轮，
不属于生产 API）。
- **压力模式**：`CUPEL_GC_STRESS=1` 时每 64 次分配在**分配之前**启动一轮异步回收。
  不能放在分配返回前——新对象还没被调用方存入根，同步回收会把它当白对象清掉；
  `stress_mode_forces_collections` 覆盖该路径。ASan 预设设置此变量，
  因此整套测试都在压力模式下跑。

### 4.2 根集合

```
globals_（模块级全局，含 shared）
locals_ （当前所有帧的局部槽，扁平存放）
stack_  （操作数栈）
exns_   （活动异常载荷的句柄）
```

扫描是**保守**的：任何 32 位字只要等于某个对象的载荷偏移，就当引用处理（`gc_mark_word`）。
标记栈展开时，对象体的每个 4 字节字都过一遍同样的判定。

### 4.3 精确对象扫描与保守根（过渡态）

`cupel.gcmap` 自定义节按 sema 类型下标记录 图类型对象的**句柄字段位图**：
`kind=0`（字段是 4 字节句柄）、`kind=1`（`vector<图类型>`，缓冲元素是句柄）、
`kind=2`（嵌套容器，带深度）。标记时只扫描这些字段；`vector` 缓冲递归 trace，
所以"只活在容器里"的子对象不会被误收。没有 layout 的旧模块回退到整块 32 位字扫描。

| | 现状 |
|---|---|
| 对象字段 / 容器元素 | **精确**（有 gcmap 时）|
| 全局 | **精确**（gcmap 的全局句柄位图）|
| 帧局部 | **精确**（gcmap 的每函数句柄局部槽表）|
| 操作数栈 | **精确**：动态句柄标记（alloc / 局部·全局读取 / 函数返回 / 句柄字段·元素 load / 分支汇合），不再整栈保守扫描 |
| 旧模块（无 gcmap）| 整块保守回退 |

操作数栈的精确位图是 F3 的剩余部分（见 `docs/deviations.md`）。

### 4.4 清除与 finalizer

```
对每个未标记且未 freed 的对象：
   有 finalizer → pending_final = true，推进 gc_jobs_ 队列（等安全点执行）
   没有        → 立即 gc_release_block（进 free list）
```

**finalizer 在安全点执行，且不用重入 `exec`**：分派循环每轮顶部调一次 `gc_safe_point()`，
它把 finalizer 当成一个**普通调用帧**压进去（`locals_[0] = 对象句柄`），执行完下一轮再释放对象。
重入 `exec` 会让外层持有的 `frames_` 引用失效——这点在实现注释里明确写了，别再踩一次。

finalizer 里能做什么，见 [指南 11](../guide/11-ownership-and-raii.md) §4.5：不抛、不分配大对象、
不假设其它对象的存活。

## 5. 观测与调试（脚本侧无 GC API）

初稿 §5.2：**脚本侧没有手动 GC API**；唯一的调试入口是 `runtime.debug_gc()`（同步跑完
一轮回收，仅示例/调试使用）。统计不进入语言表面：

| 观测点 | C++ 层 | 含义 |
|---|---|---|
| `Vm::gc_stats().live_bytes` | 单测/工具 | 当前存活载荷字节 |
| `.total_bytes` / `.runs` | 单测/工具 | 累计分配 / 已完成回收次数 |
| `.goal_bytes` | 单测/工具 | 下一次自动回收的分配目标（GOGC） |
| `.phase` / `.concurrent_cycles` | 单测/工具 | 相位 / 与 mutator 实际重叠的轮数 |
| `.assist_marks` / `.assist_calls` | 单测/工具 | 分配者/安全点分摊的标记工作量 |

另外提供 **pinned/escape 反证测试**：宿主 `gc::root<script_ref>` 固定对象后
`debug_gc` 仍存活；释放 root 后同一对象死亡。函数返回的 图类型 对象逃逸到
调用者后，在 `CUPEL_GC_STRESS=1` 下仍存活。测试见 `interop_test.cpp` /
`gc_test.cpp` 的 `host_root_pin_needed_under_stress` 与
`escaped_return_survives_stress`。

示例 `07_managed_graph.cc2` 用 `runtime.debug_gc()` 触发 finalizer，再以 finalizer 输出
作为可观察证据；GC 统计由 `gc_test` 通过 `Vm::gc_stats()` 断言。

## 6. 与其他机制的接缝

| 接缝 | 规则 |
|---|---|
| RAII | 普通对象**永远**不进 GC；图类型 对象内的普通成员随对象体一起被扫描/释放 |
| 异常 | 活动异常载荷是根（`exns_`），展开中途的东西不会被回收 |
| 通道 | 通道元素是 8 字节标量槽，不持有托管引用（所以通道发对象引用需要句柄，§6.6 待定）|
| 宿主互操作 | `cpp.<mod>` 函数拿到的是标量，不持有句柄；`alloc` 得到的是线性内存偏移，不是托管对象。宿主用 `gc::root<script_ref>` 保活脚本对象；裸句柄是弱引用 |
| GC stress | `CUPEL_GC_STRESS=1` 每 64 次分配在分配前启动异步标记；ASan 预设默认开启 |
| 线程 | fiber 为协作式 `ExecCtx`；`thread::spawn` 跑在 `hardware_concurrency()` 个 worker 上（`CUPEL_WORKERS` 可覆盖，上限 64）；GC 在无 worker 时异步标记/清扫，worker 活跃时延迟到静止点或由主执行体发起停止世界。停止世界用"停车即通知"的 `counting_semaphore`（不再 1ms 轮询），`gc_stats().stw_wait_us/stw_runs` 可观测（[scheduler.md](scheduler.md)）|

## 7. 已知限制（照实写）

1. **根集合精确**（F3）：对象字段/容器/全局/局部走 `cupel.gcmap`，操作数栈用动态句柄位图；
   没有保守假阳性保活。
2. **无分代/无增量**：标记与清扫都在后台线程里整堆进行（并发，但不是一个周期内
   可暂停/恢复的增量标记）；唯一接近 STW 的是快照根与停车到齐的短暂区间。
3. **阈值自适应但不分代**：触发目标是 `goal = max(64 KiB, 上轮存活 × 2)`，每轮结束后重算
   （`FEAT-GC-010`）；堆越大目标越大，但仍是整堆标记-清扫，没有分代/增量。
4. **finalizer 只跑一次**：对象复活（finalizer 里重新挂到全局）后再不可达时不会被再次回收——
   与"resurrect 一次"的常见约定一致，但没有额外保护。
5. **`cupel.rt:object` 的三色/epoch/pinned 位尚未接入**：当前用单个 mark 位 +
   SATB 屏障；多色位图与 pinned 语义随 JIT/精确 gcmap 一起接。宿主 root 只做
   "句柄集合保活"，不是 pin（对象仍可能被移动——当前回收器不移动对象）。

## 8. 相关文档

- 对象头位布局全集：`modules/cupel.rt.object.cppm`
- 堆分配器：`modules/cupel.rt.heap.cppm`（Slab / bump / quarantine / poison 协议）
- 用户视角的销毁规则：[指南 11](../guide/11-ownership-and-raii.md)
- 示例：`examples/07_managed_graph.cc2`（环状图 + 断言）
- 设计章节：§5（内存模型）、§22（RAII 与 GC 的边界）
