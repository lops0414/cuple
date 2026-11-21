# 托管堆与 GC

> 适用版本：v0.3+（`@managed` 路径）　｜　读者：要改回收器、或要判断"这块内存谁负责"的人　｜　对应设计章节：§5、§22

## 1. 先说边界：只有 `@managed` 进 GC

cupel 有**两条**销毁路径，永远不要混淆：

| 对象 | 谁负责销毁 | 时机 |
|---|---|---|
| 普通 `type`（含 `@value`）| RAII：作用域退出/析构函数 | 确定的、编译期可知的（见 [指南 11](../guide/11-ownership-and-raii.md)）|
| `@managed type` | **GC**（标记-清除）| 不确定的、运行期判定不可达时 |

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
若 不在回收中 且 本次回收后累计分配 > 阈值(默认 64 KiB) → gc_start_async()
   （**异步**：启动后台标记线程后立刻返回；标记期新分配对象按黑色处理）
free list 里找第一个 size 足够的块（first-fit）→ 复用
否则 host_alloc(size + 16) 新开一块
   → 载荷偏移 = base + 16
清零载荷（复用块必须归零：上一任租客的字节会变成"读到脏数据"的陷阱）
写头：size / mark=并发期?1:0 / finalizer / reserved=0
更新 gc_total_bytes_ / gc_live_bytes_ / gc_alloc_since_
```

底层 `host_alloc` 走 `cupel.rt:heap`：64 KiB Slab 分段 + bump 指针 + quarantine + poison。
bump **只能回退到"最后一个仍未释放的块"之后**——quarantine（对释放块的可选保留期）与 live 块都会挡住回退，
所以不存在"`p == bump.top()` 就 rewind"那种会覆盖活对象的捷径。

## 4. 回收：并发标记-清除（SATB）+ 保守根扫描

### 4.1 相位与并发协议

```
idle --(分配超阈值 / gc::collect_async)--> marking --(标记栈+屏障队列全空)--> sweeping --> idle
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
- **同步入口**：`gc::collect()` = `gc_start_async()` + `gc_join()`，保留"立刻回收并
  等它完成"的旧语义（示例/测试用它做可复现断言）。

### 4.2 根集合

```
globals_（模块级全局，含 shared）
locals_ （当前所有帧的局部槽，扁平存放）
stack_  （操作数栈）
exns_   （活动异常载荷的句柄）
```

扫描是**保守**的：任何 32 位字只要等于某个对象的载荷偏移，就当引用处理（`gc_mark_word`）。
标记栈展开时，对象体的每个 4 字节字都过一遍同样的判定。

### 4.3 保守的代价与收益

| | 保守扫描（现状）| 精确 gcmap（未交付）|
|---|---|---|
| 会误保活吗 | **会**：一个整数恰好等于某个偏移，就把它钉住 | 不会 |
| 会误回收吗 | **不会** | 不会 |
| 内存占用 | 偏高（假阳性）| 紧 |
| 依赖 | 无 | 需要栈槽的类型信息（§26 的 HIR）|

这条差异**已登记**在 [docs/deviations.md](../deviations.md)。选择保守扫描的理由很简单：宁可多留一块，绝不回收活对象——
后者是"用了很久才在一次 GC 后崩"的 bug，代价远高于多占几 KB。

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

## 5. 观测：三个计数 + 一次手动回收

| 导入 | 脚本侧写法 | 含义 | 用途 |
|---|---|---|---|
| `gc_live_bytes` | `gc::live_bytes()` | 当前存活载荷字节 | 判断"是不是真泄漏了" |
| `gc_total_bytes` | `gc::total_bytes()` | 累计分配字节 | 分配压力 |
| `gc_count` | `gc::num_collections()` | 已完成回收次数 | 是否真的在回收 |
| `gc_collect` | `gc::collect()` | 启动一轮回收并**等待完成**（同步收口）| 让断言可复现（不等阈值）|
| `gc_start_async` | `gc::collect_async()` | 只启动后台标记，立即返回 | 主动演示/测试异步回收 |
| `gc_phase` | `gc::phase()` | 0 idle / 1 marking / 2 sweeping | 观测相位 |
| `gc_concurrent_cycles` | `gc::concurrent_cycles()` | 与 mutator 实际重叠的轮数 | 异步行为的可观测证据 |

示例 `07_managed_graph.cc2` 就是这么断言的：显式 `gc::collect()` 之后看 `live` 与 `runs` 的变化，
而不是"内存归零"——保守扫描会留一些灰区，判据必须是"次数增加且 live 不再增长"。

## 6. 与其他机制的接缝

| 接缝 | 规则 |
|---|---|
| RAII | 普通对象**永远**不进 GC；`@managed` 对象内的普通成员随对象体一起被扫描/释放 |
| 异常 | 活动异常载荷是根（`exns_`），展开中途的东西不会被回收 |
| 通道 | 通道元素是 8 字节标量槽，不持有托管引用（所以通道发对象引用需要句柄，§6.6 待定）|
| 宿主互操作 | `cpp.<mod>` 函数拿到的是标量，不持有句柄；`alloc` 得到的是线性内存偏移，不是托管对象 |
| 线程 | v0.3 是确定性顺序调度（[scheduler.md](scheduler.md)）；GC 是唯一额外线程：后台标记/清扫与解释器并行，靠 SATB 屏障与一把递归锁同步 |

## 7. 已知限制（照实写）

1. **保守扫描**：假阳性保活，长跑进程内存偏高。
2. **无分代/无增量**：标记与清扫都在后台线程里整堆进行（并发，但不是一个周期内
   可暂停/恢复的增量标记）；唯一接近 STW 的是快照根与扫尾的短暂锁区间。
3. **阈值固定 64 KiB**：不随堆规模自适应；大堆场景需要更大的 `gc_threshold_`。
4. **finalizer 只跑一次**：对象复活（finalizer 里重新挂到全局）后再不可达时不会被再次回收——
   与"resurrect 一次"的常见约定一致，但没有额外保护。
5. **`cupel.rt:object` 的三色/epoch/pinned 位尚未接入**：当前用单个 mark 位 +
   SATB 屏障；多色位图与 pinned 语义随 JIT/精确 gcmap 一起接。

## 8. 相关文档

- 对象头位布局全集：`modules/cupel.rt.object.cppm`
- 堆分配器：`modules/cupel.rt.heap.cppm`（Slab / bump / quarantine / poison 协议）
- 用户视角的销毁规则：[指南 11](../guide/11-ownership-and-raii.md)
- 示例：`examples/07_managed_graph.cc2`（环状图 + 断言）
- 设计章节：§5（内存模型）、§22（RAII 与 GC 的边界）
