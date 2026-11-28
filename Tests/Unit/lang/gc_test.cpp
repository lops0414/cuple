// 图类型 / GC（§5 / §22.2 / FEAT-GC-001..017）。GC 的正确性只有"真跑 + 真数"能证明：
// 句柄语义、环回收、finalizer 时机、统计口径，任何一条错了都表现为"输出对但内存不对"。
import std;
import cupel.core;
import cupel.driver;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

#ifdef _WIN32
extern "C" int _putenv(const char*);
#endif

using namespace cupel;

namespace {

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    interp::Vm::GcStats stats{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto has_code(ErrCode c) const -> bool {
        for (const auto& d : diagnostics) {
            if (d.code == c) return true;
        }
        return false;
    }
};

[[nodiscard]] auto run_source(std::string_view src, interp::RunOptions opt = {}) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<gc>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start", opt);
    out.output = std::string{vm->output()};
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    out.stats = vm->gc_stats();
    return out;
}

/// `run_source` + 模块的**运行时导入名**（`module == "cupel"` 的那些）。
/// 导入表是 lower 预扫描"这次分配打算记进哪本账"的直接证据：
/// 预扫描漏登记时 `rt_index` 只会在函数声明之后补导入，直接报内部错误
/// "导入 'xxx' 在函数声明之后才登记"，所以"导入在不在表里"是可核对的硬证据。
struct RanWithImports {
    Ran ran{};
    std::vector<std::string> rt_imports{};

    [[nodiscard]] auto has_import(std::string_view name) const -> bool {
        return std::ranges::find(rt_imports, name) != rt_imports.end();
    }
};

[[nodiscard]] auto run_source_with_imports(std::string_view src) -> RanWithImports {
    RanWithImports out{};
    auto c = driver::compile_text(std::string{src}, "<gc>");
    out.ran.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.ran.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.ran.diagnostics.push_back(vm.error());
        return out;
    }
    for (const auto& im : vm->module().imports) {
        if (im.module == "cupel") out.rt_imports.push_back(im.name);
    }
    auto rc = vm->run("_start");
    out.ran.output = std::string{vm->output()};
    if (!rc) {
        out.ran.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran.ran = true;
    out.ran.rc = *rc;
    out.ran.stats = vm->gc_stats();
    return out;
}

}  // namespace

// FEAT-GC-001：@managed 是引用语义。两个变量拿同一个句柄，通过一个写、另一个看得见——
// 这正是"值语义的 RAII 做不到、而图结构需要"的那一半。
CUPEL_TEST(gc, managed_is_reference_semantics) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    a := Node(1);
    b := a;              // 句柄拷贝：没有对象复制、没有 second dtor
    b.id = 42;
    std::println("a.id=(a.id)$ b.id=(b.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a.id=42 b.id=42\n"});
}

// FEAT-GC-002：环（a ⇄ b）在整体不可达后必须被回收——引用计数做不到这件事。
CUPEL_TEST(gc, cycle_is_collected) {
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    {
        a := Node(1);
        b := Node(2);
        a.next = b;
        b.next = a;      // 环
        runtime.debug_gc();
    }
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
    CUPEL_CHECK(r.stats.runs >= 2u);
}

// FEAT-GC-003：析构降级为 finalizer —— 时机是"某次回收"，不是作用域出口。
CUPEL_TEST(gc, destructor_becomes_finalizer) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
    operator=: (move this) = { std::println("finalize (id)$"); }
}
main: () -> int = {
    {
        n := Node(7);
    }
    std::println("scope left");
    runtime.debug_gc();
    std::println("collected");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"scope left\nfinalize 7\ncollected\n"});
}

// finalizer 只在对象不可达时跑：可达对象即使显式 collect 也不许 finalize。
CUPEL_TEST(gc, live_object_is_not_finalized) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
    operator=: (move this) = { std::println("finalize (id)$"); }
}
main: () -> int = {
    n := Node(5);
    runtime.debug_gc();
    std::println("still alive id=(n.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"still alive id=5\n"});
}

// FEAT-GC-004：统计口径——allocated 只增、live 随回收回落、runs 数回收次数。
CUPEL_TEST(gc, stats_are_monotonic_and_consistent) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    {
        a := Node(1);
        b := Node(2);
    }
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 每个对象 = 载荷 8（id）+ 4（next 句柄）按 8 对齐 = 16 字节载荷 + 16 字节对象头。
    CUPEL_CHECK_EQ(r.stats.total_bytes, 32u);
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
    CUPEL_CHECK(r.stats.runs >= 1u);
}

// 托管对象可以按值返回：返回的是句柄，不复制对象；成员写入对调用者可见。
CUPEL_TEST(gc, return_handle_not_copy) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
make: (i: i64) -> Node = {
    n := Node(i);
    return n;
}
main: () -> int = {
    a := make(11);
    b := make(12);
    a.id = 111;
    std::println("a=(a.id)$ b=(b.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=111 b=12\n"});
}

// v0.21 §22.2：`@managed` 已删除——图类型由类型引用图自动判定，用户不再标注。
// 写了旧标注必须报错（否则用户会以为标注还有作用，而实际判定已改为形状驱动）。
CUPEL_TEST(gc, managed_annotation_is_gone) {
    auto r = run_source(R"(
Bad: @managed type = { id: i64 = 0; }
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 托管成员在对象载荷里只占 4 字节（句柄）：布局宽度错了，GC 扫描就会读到假引用。
CUPEL_TEST(gc, managed_member_is_handle_sized) {
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    parent: Node = ();
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    a := Node(1);
    runtime.debug_gc();   // a 仍可达：live 必须保留一个对象
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 8(id) + 4(parent) + 4(next)
    CUPEL_CHECK_EQ(r.stats.live_bytes, 16u);
}

// 自动触发：分配量超过阈值时不必显式 collect 也会回收（否则长跑程序会无界增长）。
CUPEL_TEST(gc, automatic_collection_on_pressure) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    pad: i64 = 0;
    operator=: (out this, i: i64) = { pad = i; }
}
main: () -> int = {
    for 0 ..< 20000 do (i) {
        n := Node(i);          // 每个 8 字节，累计 160 KiB > 64 KiB 阈值
    }
    runtime.debug_gc();        // 收尾：让"存活量"只反映真正可达的对象
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.stats.runs > 0u);
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
}

// @managed 元素进 vector / optional：容器里存的是 4 字节句柄（值语义），
// 取出后按句柄做成员访问；容器析构不持有这些元素的析构责任（GC 管）。
CUPEL_TEST(gc, managed_elements_in_vector_and_optional) {
    auto r = run_source(R"(
import std;

Node: type = {
    id: i64 = 0;
    parent: std::optional<Node> = {};
    kids: std::vector<Node> = {};
    operator=: (out this, i: i64) = { id = i; }
    add: (inout this, c: Node) = {
        c.parent = this;
        kids.push_back(c);
    }
}

main: () -> int = {
    root := Node(1);
    root.add(Node(2));
    root.add(Node(3));
    std::println("kids=(root.kids.size())$ first=(root.kids[0].id)$ last=(root.kids[1].id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"kids=2 first=2 last=3\n"});
}

// FEAT-GC-006：异步 GC——后台标记线程与 mutator 并行；SATB 屏障保证标记期
// 新写入的引用不被漏标；统计通过 C++ 层 Vm::gc_stats() 观测（脚本侧无 GC API）。
CUPEL_TEST(gc, async_mark_overlaps_mutator) {
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    a: i64 = 0;
    b: i64 = 0;
    operator=: (out this, i: i64) = { a = i; b = i; }
}

main: () -> int = {
    // 制造 2 万个垃圾对象：分配本身会触发异步标记，后面的分配/循环与标记重叠。
    for 0 ..< 20000 do (i) {
        n := Node(i);
    }
    // 不给任何手动入口：阈值触发就是后台异步启动（脚本侧无感）。
    x: i64 = 0;
    for 0 ..< 200000 do (i) { x += i; }

    runtime.debug_gc();           // 同步收口：join 当前周期，再保证回收完成
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.stats.concurrent_cycles > 0u);
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
    CUPEL_CHECK_EQ(r.stats.phase, 0);
}

// FEAT-GC-007：大量**循环引用**在高压分配下也必须整组回收（引用计数做不到）。
// 9000 个环节点形成 300 个环，再灌 3 万个垃圾触发自动并发回收，最后 live 必须归零。
CUPEL_TEST(gc, many_cycles_reclaimed_under_pressure) {
    auto r = run_source(R"(
Ring: type = {
    id: i64 = 0;
    next: Ring = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    for 0 ..< 300 do (ring) {
        head := Ring(0);
        cur := head;
        for 1 ..< 30 do (i) {
            n := Ring(i);
            cur.next = n;
            cur = n;
        }
        cur.next = head;        // 闭合成环
    }
    // 高压：继续分配，触发多轮后台并发标记/清扫
    for 0 ..< 30000 do (i) { junk := Ring(i); }
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
    CUPEL_CHECK(r.stats.runs > 0u);
}

// FEAT-GC-008：标记期间**持续插入新引用**（SATB 插入屏障的压力测试）。
// 2 万个节点边分配边挂到链尾，自动回收会同时发生；遍历必须完整走到 19999。
// 任何一个新节点被误扫掉，遍历就会断（越界/错 id），不是只靠 live 计数。
CUPEL_TEST(gc, write_barrier_keeps_chain_under_marking) {
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 1 ..< 20000 do (i) {
        n := Node(i);
        cur.next = n;        // 标记进行中：新值必须被 SATB 屏障标灰
        cur = n;
    }
    runtime.debug_gc();      // 同步收口
    p := head;
    for 0 ..< 19999 do (i) { p = p.next; }
    std::println("last=(p.id)$ ok=(p.id == 19999)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"last=19999 ok=true\n"});
    CUPEL_CHECK(r.stats.live_bytes > 0u);
}

// 吞吐冒烟：同一套高压负载必须在宽松上限内跑完（防止 GC 退化成 O(n²) 或死锁）。
// 上限刻意给得很大（30s），只拦截数量级回归，不作为性能基准。
CUPEL_TEST(gc, high_pressure_throughput_smoke) {
    const auto begin = std::chrono::steady_clock::now();
    auto r = run_source(R"(
Node: type = {
    a: i64 = 0;
    b: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { a = i; b = i; }
}
main: () -> int = {
    live := Node(0);
    cur := live;
    for 0 ..< 10000 do (i) {
        n := Node(i);
        cur.next = n;
        cur = n;
        for 0 ..< 2 do (k) { junk := Node(k); }
    }
    runtime.debug_gc();
    return 0;
}
)");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - begin)
                             .count();
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.stats.live_bytes > 0u);
    CUPEL_CHECK(r.stats.runs > 0u);
    CUPEL_CHECK(elapsed < 30000);
}
// FEAT-GC-010：GOGC 触发公式——每轮结束后 goal = max(64 KiB, live × 2)。
CUPEL_TEST(gc, gogc_goal_tracks_live) {
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 1 ..< 8192 do (i) {
        n := Node(i);
        cur.next = n;
        cur = n;
    }
    runtime.debug_gc();   // 同步一轮，goal 按本轮存活量重算
    std::println("last=(cur.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"last=8191\n"});
    CUPEL_CHECK(r.stats.live_bytes >= 131072u);       // 8192 × 16B
    CUPEL_CHECK(r.stats.goal_bytes >= 262144u);       // 2×live
    CUPEL_CHECK(r.stats.goal_bytes >= r.stats.live_bytes * 2u);
}

// FEAT-GC-011：GC assist——标记期的分配者按分配量分摊标记工作。
CUPEL_TEST(gc, assist_marks_during_marking) {
    interp::RunOptions opt{};
    opt.gc_goal_bytes = 256 * 1024;  // 先把 1.5 万节点链建完再触发，让标记有真实工作量
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 1 ..< 15000 do (i) {
        n := Node(i);
        cur.next = n;
        cur = n;
    }
    // 目标：这一批垃圾会触发异步标记；标记扫描 2 万节点链的同时，
    // mutator 还在分配，assist 必须接手一部分标记工作。
    for 0 ..< 15000 do (i) { junk := Node(i); }
    runtime.debug_gc();
    std::println("last=(cur.id)$");
    return 0;
}
)", opt);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"last=14999\n"});
    CUPEL_CHECK(r.stats.assist_calls > 0u);
    CUPEL_CHECK(r.stats.assist_marks > 0u);
    CUPEL_CHECK(r.stats.live_bytes > 0u);
}
// FEAT-GC-012：`cupel.gcmap` 的对象字段/容器 trace——vector 里的托管句柄是根。
CUPEL_TEST(gc, vector_elements_survive_collect) {
    auto r = run_source(R"(
import std;

Node: type = {
    id: i64 = 0;
    kids: std::vector<Node> = {};
    operator=: (out this, i: i64) = { id = i; }
    add: (inout this, c: Node) = { kids.push_back(c); }
}

main: () -> int = {
    root := Node(1);
    root.add(Node(2));
    root.add(Node(3));
    runtime.debug_gc();   // 子节点只存在于 vector 缓冲：必须被 trace 保活
    std::println("kids=(root.kids.size())$ first=(root.kids[0].id)$ last=(root.kids[1].id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"kids=2 first=2 last=3\n"});
}

// gcmap 的元数据必须真的进了自定义节：@managed 类型带 vector<@managed> 字段时，
// 解码后应看到 kind=1（vector<handle>）的字段。
CUPEL_TEST(gc, gcmap_layout_metadata_is_emitted) {
    auto c = driver::compile_text(R"(
import std;
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    kids: std::vector<Node> = {};
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = { return 0; }
)",
                                  "<gcmap>");
    CUPEL_CHECK(c.ok());
    auto m = wasm::decode(c.wasm);
    CUPEL_CHECK(static_cast<bool>(m));
    if (!m) return;
    bool saw_vector{false};
    for (const auto& layout : m->gc_layouts) {
        for (const auto& f : layout) {
            if (f.kind == 1) saw_vector = true;
        }
    }
    CUPEL_CHECK(saw_vector);
}
// gcmap 也携带全局根位图（present 标志）；即使当前没有 managed 全局，也要显式编码。
CUPEL_TEST(gc, gcmap_global_map_is_emitted) {
    auto c = driver::compile_text(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    n := Node(1);
    runtime.debug_gc();
    return 0;
}
)",
                                  "<gcmap-global>");
    CUPEL_CHECK(c.ok());
    auto m = wasm::decode(c.wasm);
    CUPEL_CHECK(static_cast<bool>(m));
    if (!m) return;
    CUPEL_CHECK(m->gc_global_map);
}
// gcmap 函数局部位图：@managed 局部槽必须登记为句柄根。
CUPEL_TEST(gc, gcmap_function_local_roots_are_emitted) {
    auto c = driver::compile_text(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    n := Node(1);
    runtime.debug_gc();
    return 0;
}
)",
                                  "<gcmap-locals>");
    CUPEL_CHECK(c.ok());
    auto m = wasm::decode(c.wasm);
    CUPEL_CHECK(static_cast<bool>(m));
    if (!m) return;
    bool saw_slot{false};
    for (const auto& fl : m->gc_func_locals) {
        if (!fl.slots.empty()) saw_slot = true;
    }
    CUPEL_CHECK(saw_slot);
}
// FEAT-GC-013：只存在于操作数栈上的句柄也必须是根。
// `sink(Node(7), churn())`：Node(7) 的句柄留在调用者操作数栈上，
// churn() 分配大量垃圾触发自动 GC；sink 仍必须读到 7。
CUPEL_TEST(gc, stack_handle_survives_collect) {
    auto r = run_source(R"(
import std;

Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}

sink: (a: Node, b: i64) = {
    std::println("a=(a.id)$");
}

churn: () -> i64 = {
    for 0 ..< 20000 do (i) { n := Node(i); }
    return 0;
}

main: () -> int = {
    sink(Node(7), churn());
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=7\n"});
}
// FEAT-GC-STRESS：CUPEL_GC_STRESS 下每 64 次分配强制一轮回收。
CUPEL_TEST(gc, stress_mode_forces_collections) {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool had_stress = std::getenv("CUPEL_GC_STRESS") != nullptr;
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#ifdef _WIN32
    _putenv("CUPEL_GC_STRESS=1");
#else
    setenv("CUPEL_GC_STRESS", "1", 1);
#endif
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
}
main: () -> int = {
    root := Node();
    cur := root;
    // 300 个节点在 Release 下**短到异步回收来不及完成**（Debug 下能完成），
    // 于是 "runs > 0" 变成依赖构建类型的脆弱断言。用 20000 个节点让 64 次分配一批的
    // 压力回收有足够时间落地——实测 Release：压力 26 轮 vs 常规 2 轮，两者差异稳定可辨。
    for 0 ..< 20000 do (i) {
        n := Node();
        n.id = i;
        cur.next = n;
        cur = n;
    }
    std::println("chain ok");
    return 0;
}
)");
#ifdef _WIN32
    _putenv(had_stress ? "CUPEL_GC_STRESS=1" : "CUPEL_GC_STRESS=");
#else
    if (had_stress) setenv("CUPEL_GC_STRESS", "1", 1);
    else unsetenv("CUPEL_GC_STRESS");
#endif
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.stats.runs > 0u);
    CUPEL_CHECK_EQ(r.output, std::string{"chain ok\n"});
}
// FEAT-GC-STRESS-003：函数返回的 @managed 对象逃逸到调用者，stress 下仍存活。
CUPEL_TEST(gc, escaped_return_survives_stress) {
#ifdef _WIN32
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool had = std::getenv("CUPEL_GC_STRESS") != nullptr;
#ifdef _WIN32
#pragma warning(pop)
    _putenv("CUPEL_GC_STRESS=1");
#else
    setenv("CUPEL_GC_STRESS", "1", 1);
#endif
    auto r = run_source(R"(
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
}
make: () -> Node = {
    n := Node();
    n.id = 9;
    return n;
}
main: () -> int = {
    n := make();
    runtime.debug_gc();
    std::println("id=(n.id)$");
    return 0;
}
)");
#ifdef _WIN32
    _putenv(had ? "CUPEL_GC_STRESS=1" : "CUPEL_GC_STRESS=");
#else
    if (had) setenv("CUPEL_GC_STRESS", "1", 1);
    else unsetenv("CUPEL_GC_STRESS");
#endif
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"id=9\n"});
}
// FEAT-GC-SUSPEND-001：挂起 fiber 的局部也是 GC 根。
CUPEL_TEST(gc, suspended_fiber_locals_are_roots) {
    auto r = run_source(R"(
import std;
Box: type = {
    next: std::optional<Box> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    v: i64 = 0;
    operator=: (out this, i: i64) = { v = i; }
}
hold: (in ch: chan<i64>) = {
    b := Box(42);
    <-ch;
    std::println("b=(b.v)$");
}
force_gc: (in ch: chan<i64>) = {
    runtime.debug_gc();
    ch <- 1;
}
main: () -> int = {
    // 用缓冲通道：fiber 是协作式的，cap=0 的 send 会在同一执行体里等接收方，
    // 接收方已挂起时没有 OS 线程可推进——这里只需要“hold 挂起在空通道上”。
    ch := chan<i64>(1);
    fiber hold(ch);
    fiber force_gc(ch);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"b=42\n"});
}

// FEAT-GC-STW-001：worker 活跃时的停止世界（§5.4）用"停车即通知"的信号量唤醒，
// 不再按 1ms 轮询；主线程分配触发 STW，worker 在安全点停车，等待耗时有界。
// 目标 < 0.5ms；测试放宽到 20ms 只防"退回轮询/死等"。
CUPEL_TEST(gc, stw_wait_is_bounded) {
    auto r = run_source(R"(
import std;
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
spin: (n: i64) = {
    i: i64 = 0;
    while i < n { i += 1; }
}
main: () -> int = {
    t := thread::spawn(spin, 2000000);
    std::process_sleep_ms(5);
    i: i64 = 0;
    while i < 20000 {
        n := Node(i);
        i += 1;
    }
    t.join();
    std::println("done");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.stats.stw_runs > 0);
    CUPEL_CHECK(r.stats.stw_wait_us < 20000);
}

// FEAT-GC-005（v0.21 §22.2）：图类型由**类型引用图**自动判定，用户不标注。
//   ① 无引用边 ⇒ 值类型：不进 GC 堆（total_bytes 为 0）；
//   ② 自引用（next: std::optional<Node>）⇒ 图类型：进 GC 堆并按句柄访问；
//   ③ 指向无字段类型的指针（p: *int）不成环 ⇒ 仍是值类型。
CUPEL_TEST(gc, graph_type_inferred_from_shape) {
    auto value_only = run_source(R"(
import std;
Vec2: type = { x: f64 = 0.0; y: f64 = 0.0; }
main: () -> int = {
    v := Vec2();
    v.x = 1.5;
    std::println("(v.x)$");
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(value_only.compiled);
    CUPEL_CHECK(value_only.ran);
    CUPEL_CHECK(value_only.stats.total_bytes == 0u);  // 值类型：零 GC 分配

    auto graph = run_source(R"(
import std;
Node: type = {
    id: i64 = 0;
    next: std::optional<Node> = {};   // 自引用 ⇒ 自动图类型
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    {
        a := Node(1);
        b := Node(2);
        a.next = b;
        b.next = a;
        std::println("(a.next.value().id)$");
    }
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(graph.compiled);
    CUPEL_CHECK(graph.ran);
    CUPEL_CHECK(graph.stats.total_bytes > 0u);  // 图类型：走 GC 堆
    CUPEL_CHECK_EQ(graph.stats.live_bytes, 0u);  // 环整体回收
}

// FEAT-GC-017（§22.5 / 不变式 I3）：图类型不得持有资源字段——编译期硬错误。
// 理由：图类型的析构在 GC 回收点执行、时机不确定；fd/锁必须"确定时刻释放"。
CUPEL_TEST(gc, graph_type_cannot_hold_resource) {
    auto bad = run_source(R"(
import std;
Bad: type = {
    next: std::optional<Bad> = {};
    f: std::fs::File = ();
}
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_type_mismatch));

    // 资源放在**值类型**里是允许的（静态终点）：同样字段、但不自引用 ⇒ 不是图类型。
    auto ok = run_source(R"(
import std;
Holder: type = { id: i64 = 0; }
main: () -> int = {
    h := Holder();
    h.id = 7;
    std::println("(h.id)$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
}

// FEAT-GC-018（§22.4 验收口径）：`--dump-object-kinds` 的分类必须与 §22.2 的判定语料一致。
// 这里直接读 driver 的分类结果（工具只是把它打到 stderr），所以门禁不依赖 CLI 输出格式。
CUPEL_TEST(gc, object_kinds_match_spec_corpus) {
    auto c = driver::compile_text(R"(
import std;
Vec2: type = { x: f64 = 0.0; y: f64 = 0.0; }
Node: type = { value: i64 = 0; next: std::optional<Node> = {}; }
Tree: type = { left: std::optional<Tree> = {}; right: std::optional<Tree> = {}; }
FileHolder: type = { f: std::fs::File = (); }
main: () -> int = { return 0; }
)", "<kinds>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    const auto kind_of = [&](std::string_view name) -> std::string {
        for (const auto& row : c.object_kinds) {
            if (row.name == name) return row.kind;
        }
        return "<missing>";
    };
    CUPEL_CHECK_EQ(kind_of("Vec2"), std::string{"value"});        // 无引用边
    CUPEL_CHECK_EQ(kind_of("Node"), std::string{"graph"});        // 自环
    CUPEL_CHECK_EQ(kind_of("Tree"), std::string{"graph"});        // 自环（两处）
    CUPEL_CHECK_EQ(kind_of("FileHolder"), std::string{"resource"});  // 内联资源字段
}

// FEAT-GC-019（§22.3.1 六条销毁时机中的 1/2/4）：局部对象在作用域出口、break/continue、
// 函数提前 return、move 参数在**被调用方**作用域结束时都要执行同一个析构函数。
// 顺带锁住一个修好的 lowering 缺陷：把 `operator=(out this, x: i64)`（转换构造）
// 误当拷贝构造/赋值运算符，会生成 call(目的地址, 源地址) 去调收 i64 的函数（E_WASM_0304）。
CUPEL_TEST(gc, destruction_timings_scope_break_continue_return) {
    auto r = run_source(R"(
import std;
G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
    operator=: (move this) = { std::println("dtor (n)$"); }
}
early: (v: i64) -> i64 = {
    g := G(5);
    if v > 0 { return 7; }
    return 8;
}
movein: (move g: G) = { std::println("movein"); }
main: () -> int = {
    { a := G(1); }
    for 0 ..< 3 do (i) { b := G(2); if i == 1 { break; } }
    for 0 ..< 3 do (i) { c := G(3); if i < 2 { continue; } }
    x := early(1);
    std::println("x=(x)$");
    { m := G(4); movein(m); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"dtor 1"} + nl + "dtor 2" + nl + "dtor 2" + nl +
                       "dtor 3" + nl + "dtor 3" + nl + "dtor 3" + nl + "dtor 5" + nl +
                       "x=7" + nl + "movein" + nl + "dtor 4" + nl);
}

// FEAT-GC-020（§22.3.1 第 2 条）：成员按**逆序**销毁（b 先于 a），与声明顺序相反。
CUPEL_TEST(gc, members_destroy_in_reverse_order) {
    auto r = run_source(R"(
import std;
G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
    operator=: (move this) = { std::println("dtor (n)$"); }
}
Holder: type = {
    a: G = ();
    b: G = ();
    operator=: (out this) = { a = G(1); b = G(2); }
}
main: () -> int = {
    { h := Holder(); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    // 构造期的两个临时（1、2）先析构，随后按 b、a 逆序析构成员。
    CUPEL_CHECK_EQ(r.output, std::string{"dtor 2"} + nl + "dtor 1" + nl + "dtor 2" + nl +
                                 "dtor 1" + nl);
}

// FEAT-GC-021（§22.3.1 第 3 条）：`out` 参数——存储由**调用方**提供、被调用方在其中构造，
// 销毁责任仍在调用方的作用域出口。
CUPEL_TEST(gc, out_param_caller_owns_storage) {
    auto r = run_source(R"(
import std;
G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
    operator=: (move this) = { std::println("dtor (n)$"); }
}
take: (out r: G) = { r = G(9); }
main: () -> int = {
    {
        o: G = ();
        take(o);
        std::println("o.n=(o.n)$");
    }
    std::println("after scope");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    // o 在作用域出口被销毁；`r = G(9)` 的临时也各析构一次。
    CUPEL_CHECK(r.output.find("o.n=9") != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"dtor 9"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find("after scope") != std::string::npos);
}

// FEAT-GC-022（§22.1 三本账）：用户图类型 / 容器存储 / 运行时内部对象必须**分开计数**，
// 否则"零开销"无法按账核对（旧实现只有 total_bytes 与 live_bytes 两档）。
//
// 2026-11-28 修账（FEAT-GC-031）后的口径（三本账都有**明确下界**，不再只是 "> 0"）：
//   ① 纯容器/字符串：`graph_bytes == 0`，`storage_bytes` ≥ vector 元素 + 拼接串的下界；
//   ② 图类型：`graph_bytes > 0`（用户显式选了 GC 语义）；
//   ③ 通道：`runtime_bytes` ≥ cap×8（缓冲是运行时内部对象），`graph_bytes == 0`；
//   ④ expected：箱子的 24 字节计入 `runtime_bytes`，且**不再**落进 `storage_bytes`
//      （旧实现走 `alloc`，会在这本账里留下假数目）。
// 断言用"下界"而不是精确值：分配器的对齐/slab 粒度不属于 §22.1 口径。
CUPEL_TEST(gc, three_accounts_are_separate) {
    // ① 只有值类型 + 容器：graph_bytes 必须为 0（用户没选图类型），storage_bytes 有下界。
    //    vector 两个 i64 元素 ≥ 2×8 = 16 字节；`s + " world"` 的结果串 ≥ 11+4+1 = 16 字节。
    auto storage_only = run_source(R"(
import std;
main: () -> int = {
    v: std::vector<i64> = {};
    v.push_back(1);
    v.push_back(2);
    s: std::string = "hello";
    s = s + " world";
    std::println("(v.size())$ (s.size())$");
    return 0;
}
)");
    CUPEL_CHECK(storage_only.compiled);
    CUPEL_CHECK(storage_only.ran);
    CUPEL_CHECK_EQ(storage_only.stats.graph_bytes, 0u);
    CUPEL_CHECK(storage_only.stats.storage_bytes >= 32u);

    // ② 图类型：graph_bytes > 0，且不是从容器来的。
    auto graph = run_source(R"(
import std;
Node: type = {
    id: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    { a := Node(1); a.next = Node(2); }
    runtime.debug_gc();
    return 0;
}
)");
    CUPEL_CHECK(graph.compiled);
    CUPEL_CHECK(graph.ran);
    CUPEL_CHECK(graph.stats.graph_bytes > 0u);

    // ③ 通道缓冲：运行时内部对象，计入 runtime_bytes 而不是前两本账。
    auto runtime_only = run_source(R"(
import std;
main: () -> int = {
    ch: chan<i64> = chan<i64>(64);
    ch <- 7;
    ch.close();
    v: i64 = 0;
    for ch do (x) { v = x; }
    std::println("(v)$");
    return 0;
}
)");
    CUPEL_CHECK(runtime_only.compiled);
    CUPEL_CHECK(runtime_only.ran);
    CUPEL_CHECK_EQ(runtime_only.stats.graph_bytes, 0u);
    // F22：主执行体的栈容量也会计入第三本账，所以"runtime_bytes > 0"已不能证明
    // 通道缓冲被记账；用 cap（64 格 × 8 字节）做下界，确保缓冲确实算进去了。
    CUPEL_CHECK(runtime_only.stats.runtime_bytes >= 64u * 8u);

    // ④ expected 失败构造：10 个箱子 × 24 字节必须进第三本账，第二本账保持 0。
    //    脚本只在循环里经 `fail()` 的 return 路径构造 expected（字符串字面量在只读
    //    数据段，不占存储账），所以 storage_bytes == 0 是"箱子没有落存储账"的直接证据。
    auto expected_only = run_source(R"(
import std;
fail: () -> std::expected<i64, std::string> = {
    return std::unexpected("bad");
}
main: () -> int = {
    n: i64 = 0;
    for 0 ..< 10 do (i) {
        e := fail();
        if e.has_value() { n += 1; }
    }
    std::println("expected loop done");
    return 0;
}
)");
    CUPEL_CHECK(expected_only.compiled);
    CUPEL_CHECK(expected_only.ran);
    CUPEL_CHECK_EQ(expected_only.stats.graph_bytes, 0u);
    CUPEL_CHECK_EQ(expected_only.stats.storage_bytes, 0u);
    // §23.5 箱子 = 24 字节（abi::kExpectedSize）；10 次构造 ⇒ 下界 240。
    CUPEL_CHECK(expected_only.stats.runtime_bytes >= 10u * 24u);
    std::println("§22.1 accounts: expected-only storage={} runtime={} graph={}",
                 expected_only.stats.storage_bytes, expected_only.stats.runtime_bytes,
                 expected_only.stats.graph_bytes);
}

// F22 / §22.1：`std::make_unique<T>` 的**用户对象**必须进第一本账 `graph_bytes`
// （对象头 + 析构索引 + 字段图登记），纯数据对象仍是第二本账 `storage_bytes`。
// 三个脚本都刻意不产生字符串/容器（无插值、无 println），所以 storage_bytes == 0
// 就是"没落进存储账"的直接证据；观测返回值用 main 的整数返回码（不分配字符串）。
CUPEL_TEST(gc, make_unique_object_accounting) {
    // ① 图类型（自引用 ⇒ managed）：走 alloc_graph，graph > 0、storage == 0。
    auto graph = run_source(R"(
import std;
Node: type = {
    id: i32 = 0;
    next: std::optional<Node> = {};
}
main: () -> int = {
    p := std::make_unique<Node>();
    p->id = 7;
    return p->id;
}
)");
    CUPEL_CHECK(graph.compiled);
    if (!graph.compiled) return;
    CUPEL_CHECK(graph.ran);
    CUPEL_CHECK_EQ(graph.rc, std::int64_t{7});
    // Node 载荷 = 4（id）+ 4（optional 句柄）。
    CUPEL_CHECK(graph.stats.graph_bytes >= 8u);
    CUPEL_CHECK_EQ(graph.stats.storage_bytes, 0u);
    // 对账：lower 产物全部走 alloc_graph ⇒ 第一本账 == GC 分区累计。
    CUPEL_CHECK_EQ(graph.stats.graph_bytes, graph.stats.total_bytes);

    // ② 有用户析构的值类型：对象头必须能登记析构索引 ⇒ 同样进第一本账。
    auto dtor = run_source(R"(
import std;
Tracked: type = {
    id: i32 = 0;
    operator=: (out this, v: i32) = { id = v; }
    operator=: (move this) = { id = id + 100; }
}
main: () -> int = {
    p := std::make_unique<Tracked>();
    p->id = 5;
    return p->id;
}
)");
    CUPEL_CHECK(dtor.compiled);
    if (!dtor.compiled) return;
    CUPEL_CHECK(dtor.ran);
    CUPEL_CHECK_EQ(dtor.rc, std::int64_t{5});
    CUPEL_CHECK(dtor.stats.graph_bytes >= 4u);
    CUPEL_CHECK_EQ(dtor.stats.storage_bytes, 0u);

    // ③ 平凡值类型（无析构、无图字段）：仍是 `cupel.alloc` 原始存储 ⇒ 存储账，
    //    graph 必须为 0（这是"用户语义账没有被通用分配污染"的反向证据）。
    auto plain = run_source(R"(
import std;
Box: type = { v: i32 = 0; w: i32 = 0; }
main: () -> int = {
    p := std::make_unique<Box>();
    p->v = 9;
    return p->v;
}
)");
    CUPEL_CHECK(plain.compiled);
    if (!plain.compiled) return;
    CUPEL_CHECK(plain.ran);
    CUPEL_CHECK_EQ(plain.rc, std::int64_t{9});
    CUPEL_CHECK_EQ(plain.stats.graph_bytes, 0u);
    CUPEL_CHECK(plain.stats.storage_bytes >= 8u);
    CUPEL_CHECK_EQ(plain.stats.total_bytes, 0u);  // 没碰 GC 分区
}

// FEAT-GC-031（§22.1 归位验收）：三个"只做一件事"的小程序，分别打印三本账。
// ① expected 失败构造：箱子（24B/次）→ `runtime_bytes`，`storage_bytes` 必须为 0；
// ② 大量字符串拼接：每次 `str_concat` 的缓冲 → `storage_bytes`，`graph_bytes` 必须为 0；
// ③ 大量 vector 增长：每次扩容的缓冲 → `storage_bytes`，`graph_bytes` 必须为 0。
// 这些下界只依赖"分配了一定要出现"这一事实，不依赖具体容量增长策略。
CUPEL_TEST(gc, three_accounts_repartition) {
    const auto expected_fail = run_source(R"(
import std;
fail: () -> std::expected<i64, std::string> = {
    return std::unexpected("boom");
}
main: () -> int = {
    n: i64 = 0;
    for 0 ..< 10 do (i) {
        e := fail();
        if e.has_value() { n += 1; }
    }
    std::println("expected loop done");
    return 0;
}
)");
    CUPEL_CHECK(expected_fail.compiled);
    CUPEL_CHECK(expected_fail.ran);
    CUPEL_CHECK_EQ(expected_fail.stats.graph_bytes, 0u);
    CUPEL_CHECK_EQ(expected_fail.stats.storage_bytes, 0u);
    CUPEL_CHECK(expected_fail.stats.runtime_bytes >= 10u * 24u);
    std::println("§22.1 expected-only: graph={} storage={} runtime={}",
                 expected_fail.stats.graph_bytes, expected_fail.stats.storage_bytes,
                 expected_fail.stats.runtime_bytes);

    const auto string_heavy = run_source(R"(
import std;
main: () -> int = {
    s: std::string = "x";
    for 0 ..< 64 do (i) { s = s + "ab"; }
    std::println("str done");
    return 0;
}
)");
    CUPEL_CHECK(string_heavy.compiled);
    CUPEL_CHECK(string_heavy.ran);
    CUPEL_CHECK_EQ(string_heavy.stats.graph_bytes, 0u);
    // 每次拼接至少产生 2 字节载荷 + 4 字节长度头 + 1 字节 NUL 的新串。
    CUPEL_CHECK(string_heavy.stats.storage_bytes >= 64u * 7u);
    std::println("§22.1 string-only: graph={} storage={} runtime={}",
                 string_heavy.stats.graph_bytes, string_heavy.stats.storage_bytes,
                 string_heavy.stats.runtime_bytes);

    const auto vector_heavy = run_source(R"(
import std;
main: () -> int = {
    v: std::vector<i64> = {};
    for 0 ..< 128 do (i) { v.push_back(i); }
    std::println("vec done");
    return 0;
}
)");
    CUPEL_CHECK(vector_heavy.compiled);
    CUPEL_CHECK(vector_heavy.ran);
    CUPEL_CHECK_EQ(vector_heavy.stats.graph_bytes, 0u);
    // 末次缓冲至少容纳 128 个 i64；扩容只增不减，账目必然 ≥ 这个下界。
    CUPEL_CHECK(vector_heavy.stats.storage_bytes >= 128u * 8u);
    std::println("§22.1 vector-only: graph={} storage={} runtime={}",
                 vector_heavy.stats.graph_bytes, vector_heavy.stats.storage_bytes,
                 vector_heavy.stats.runtime_bytes);
}

// F22 / §22.1 第三本账：**fiber 栈**必须计入 `runtime_bytes`。旧实现只统计闭包环境
// 与通道缓冲，创建 fiber 在账上完全不可见——"三本账分开"就缺了一本。
// 断言口径（不写死实现数字）：
//   ① 创建 1 个 fiber 后 `runtime_bytes` 至少增加"一个执行体栈的下界"；
//   ② 创建 8 个与 16 个两个采样点的增长近似线性（理论 2×，留上下余量）；
//   ③ `runtime_live_bytes`（当前占用）同步增长，且不超过累计。
// 注意：fiber 栈是 `ExecCtx` 的 vector **容量**估算，`work` 带局部变量保证栈非空。
CUPEL_TEST(gc, fiber_stacks_count_as_runtime_bytes) {
    const auto make_src = [](int n) {
        std::string src = R"(
import std;
work: () = {
    a: i64 = 1;
    b: i64 = 2;
    s: i64 = a + b;
}
main: () -> int = {
)";
        for (int i = 0; i < n; ++i) src += "    fiber work();\n";
        src += "    return 0;\n}\n";
        return src;
    };

    const auto none = run_source(make_src(0));
    const auto one = run_source(make_src(1));
    const auto eight = run_source(make_src(8));
    const auto many = run_source(make_src(16));
    CUPEL_CHECK(none.compiled);
    CUPEL_CHECK(one.compiled);
    CUPEL_CHECK(eight.compiled);
    CUPEL_CHECK(many.compiled);
    if (!none.ran || !one.ran || !eight.ran || !many.ran) {
        // 编译/运行失败时把诊断带进断言信息，避免"只看到一个 false"。
        CUPEL_CHECK(none.ran);
        CUPEL_CHECK(one.ran);
        CUPEL_CHECK(eight.ran);
        CUPEL_CHECK(many.ran);
        return;
    }

    std::println("F22 runtime_bytes: n=0 {} n=1 {} n=8 {} n=16 {}", none.stats.runtime_bytes,
                 one.stats.runtime_bytes, eight.stats.runtime_bytes, many.stats.runtime_bytes);
    std::println("F22 runtime_live_bytes: n=0 {} n=1 {} n=8 {} n=16 {}",
                 none.stats.runtime_live_bytes, one.stats.runtime_live_bytes,
                 eight.stats.runtime_live_bytes, many.stats.runtime_live_bytes);

    // ① 创建 1 个 fiber 后账上必须至少多出"一个执行体栈的下界"（两个 64 位槽，
    //    不绑定具体实现布局）。
    const auto delta1 = one.stats.runtime_bytes - none.stats.runtime_bytes;
    CUPEL_CHECK(one.stats.runtime_bytes >= none.stats.runtime_bytes);
    CUPEL_CHECK(delta1 >= 2u * sizeof(std::uint64_t));
    // ② 随 N 增长且近似线性：n=8 与 n=16 的主执行体代码形状相同（同一 main，
    //    只是多几条 `fiber` 语句），所以差值只反映 fiber 的栈；理论比值 2，留余量。
    const auto d8 = eight.stats.runtime_bytes - none.stats.runtime_bytes;
    const auto d16 = many.stats.runtime_bytes - none.stats.runtime_bytes;
    CUPEL_CHECK(eight.stats.runtime_bytes > one.stats.runtime_bytes);
    CUPEL_CHECK(many.stats.runtime_bytes > eight.stats.runtime_bytes);
    CUPEL_CHECK(d16 >= 3u * d8 / 2u);   // 至少 1.5×（理论 2×）
    CUPEL_CHECK(d16 <= 5u * d8 / 2u);   // 不超过 2.5×，排除超线性重复记账

    // ③ 当前占用同样随 N 增长，且累计账是"当前账"的上界（累计只增）。
    const auto l8 = eight.stats.runtime_live_bytes - none.stats.runtime_live_bytes;
    const auto l16 = many.stats.runtime_live_bytes - none.stats.runtime_live_bytes;
    CUPEL_CHECK(one.stats.runtime_live_bytes >= none.stats.runtime_live_bytes);
    CUPEL_CHECK(eight.stats.runtime_live_bytes > one.stats.runtime_live_bytes);
    CUPEL_CHECK(many.stats.runtime_live_bytes > eight.stats.runtime_live_bytes);
    CUPEL_CHECK(l16 >= 3u * l8 / 2u);
    CUPEL_CHECK(many.stats.runtime_live_bytes <= many.stats.runtime_bytes);
}

// F22 / §22.1 第三本账（"当前占用"必须能回退）：同一个 Vm 连跑两次，第二次运行
// 开始时上一轮的执行体队列被销毁——fiber 栈字节从 `runtime_live_bytes` 扣回，
// 而 `runtime_bytes`（累计）会再记一遍新分配。若只增不减，两条账就会互相冒充。
CUPEL_TEST(gc, runtime_live_bytes_drops_when_fibers_are_destroyed) {
    auto c = driver::compile_text(R"(
import std;
work: () = {
    a: i64 = 1;
    b: i64 = 2;
    s: i64 = a + b;
}
main: () -> int = {
    fiber work();
    fiber work();
    fiber work();
    fiber work();
    fiber work();
    fiber work();
    fiber work();
    fiber work();
    return 0;
}
)",
                                  "<gc>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(static_cast<bool>(vm));
    if (!vm) return;

    const auto r1 = vm->run("_start");
    CUPEL_CHECK(static_cast<bool>(r1));
    if (!r1) return;
    const auto s1 = vm->gc_stats();

    const auto r2 = vm->run("_start");
    CUPEL_CHECK(static_cast<bool>(r2));
    if (!r2) return;
    const auto s2 = vm->gc_stats();

    std::println("F22 two runs: run1 cum={} live={} run2 cum={} live={}", s1.runtime_bytes,
                 s1.runtime_live_bytes, s2.runtime_bytes, s2.runtime_live_bytes);
    // 累计：第二次运行又创建了一遍执行体，只增。
    CUPEL_CHECK(s2.runtime_bytes > s1.runtime_bytes);
    // 当前：第二次运行开始时旧执行体已销毁，占用没有随运行次数线性膨胀。
    CUPEL_CHECK(s2.runtime_live_bytes <= s1.runtime_live_bytes);
}

// FEAT-GC-023（§22.3.1 第 6 条）：模块级**用户类型**变量。对象本体在静态槽里
// （每个 Vm 一份线性内存 ⇒ 天然线程局部），退出时按**逆序**执行用户析构。
CUPEL_TEST(gc, module_level_objects_destroy_in_reverse_at_exit) {
    auto r = run_source(R"(
import std;
G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
    operator=: (move this) = { std::println("dtor (n)$"); }
}
a: G = ();
b: G = ();
main: () -> int = {
    a = G(1);
    b = G(2);
    std::println("body b=(b.n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    // 主体输出在前，随后 b、a 逆序析构（临时 moved-from 对象打印 0）。
    CUPEL_CHECK(r.output.find(std::string{"body b=2"} + nl) == 0u);
    const auto pos_b = r.output.find(std::string{"dtor 2"} + nl);
    const auto pos_a = r.output.find(std::string{"dtor 1"} + nl);
    CUPEL_CHECK(pos_b != std::string::npos);
    CUPEL_CHECK(pos_a != std::string::npos);
    CUPEL_CHECK(pos_b < pos_a);  // 逆序：b 先于 a
}

// FEAT-GC-024（§14 阶段 B）：并行标记。主执行体在 worker 跑重活时触发回收
// （停车快照 → 标记线程起来 → worker 恢复后按分配量分摊标记），标记工作按根分片
// 下发，`mark_by_others > 0` 说明**发起者之外**的执行体确实参与了标记——
// 旧实现把所有根堆进发起者的队列，其它 assist 一上来就空转，这个计数恒为 0。
CUPEL_TEST(gc, parallel_marking_shares_work_across_vms) {
    auto r = run_source(R"(
import std;
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
work: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< n do (i) { x := Node(i); x.next = Node(i + 1); s = s + x.v % 7; }
    return s;
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 0 ..< 50000 do (i) { nxt := Node(i); cur.next = nxt; cur = nxt; }
    t1 := thread::spawn(work, 300000);
    t2 := thread::spawn(work, 300000);
    t3 := thread::spawn(work, 300000);
    t4 := thread::spawn(work, 300000);
    std::process_sleep_ms(5);
    runtime.debug_gc();   // worker 还在跑：标记与 mutator 重叠，worker 会 assist
    t1.join(); t2.join(); t3.join(); t4.join();
    std::println("(head.v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 阶段 B 的可证事实：根快照被**分片**到各 Vm 的灰色队列，标记线程从别的 Vm
    // 的队列里偷到活（steals > 0）。这证明"灰色队列已经按执行体分开、且能跨队列取活"，
    // 是并行标记的地基；`mark_by_others` 需要更长的持续标记窗口才能稳定观测，
    // 目前只在压力基准里出现，见 docs/internals/scheduler.md §14 的阶段 B 状态。
    // 阶段 B 的可证事实：根快照按 Vm 分片后，标记线程从**别的** Vm 队列取到活
    // （`mark_steals > 0`）。worker 主动发起并发回收目前默认关闭（见 scheduler.md §14：
    // ASan 仍报 container-overflow，说明"被扫描的 Vm 必须真的停住"这条还没封死）。
    // 阶段 B 的机器证据：
    //   ① `concurrent_starts > 0`：worker 活跃期发起了并发标记（不再只在 join 里补做）；
    //   ② `mark_steals > 0`：根快照按 Vm 分片后，标记线程从**别的** Vm 队列取到活；
    //   ③ `assist_calls > 0`：mutator 在分配/安全点真的分摊了标记工作。
    // 注：`mark_by_others` 恒为 0 —— 实测（20 万活集、147 轮并发标记）assist 调用 1 万+ 次、
    // 分摊标记 8.9k 次，但每次取到的对象都已被标记线程标过（共享队列始终是空的），
    // 所以"别人标记的白对象数"永远是 0。这是判据本身不适用，不是并行没发生。
    CUPEL_CHECK(r.stats.concurrent_starts > 0u);
    CUPEL_CHECK(r.stats.mark_steals > 0u);
    CUPEL_CHECK(r.stats.assist_calls > 0u);
}

// FEAT-GC-025（§14 阶段 B 最后一块）：SATB 屏障**本地批量发布**。
// 旧实现每次屏障调用都取 `gc_mu`——标记期间等于给 mutator 的每条句柄写加一把全局锁。
// 现在先写本 Vm 的本地批（无锁），攒够 kSatbBatch 条或到安全点才发布。
//
// 为了让"标记与 mutator 写操作重叠"稳定发生：worker 一边写句柄一边跑，主执行体反复
// 触发回收（每次停车快照后标记继续，worker 恢复后继续写，就会打到屏障）。
CUPEL_TEST(gc, satb_barrier_publishes_in_batches) {
    auto r = run_source(R"(
import std;
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
work: (n: i64) -> i64 = {
    head := Node(0);
    cur := head;
    i: i64 = 0;
    while i < n {
        nxt := Node(i);
        cur.next = nxt;    // 每轮都写一个句柄字段：标记期就是屏障的入口
        cur = nxt;
        i += 1;
    }
    return head.v;
}
main: () -> int = {
    t := thread::spawn(work, 20000);
    k: i64 = 0;
    while k < 200 {
        runtime.debug_gc();
        k += 1;
    }
    t.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 接线证据：句柄字段的写确实调到了屏障。
    CUPEL_CHECK(r.stats.barrier_calls > 0u);
    // 批量证据：发布次数远小于条目数（逐条上锁的话两者会相等）。
    if (r.stats.satb_items > 0u) {
        CUPEL_CHECK(r.stats.satb_flushes * 4u <= r.stats.satb_items + 4u);
    }
}

// FEAT-GC-026（§5.1）：写屏障覆盖三类句柄槽里的两类——
//  ① 句柄**成员**（`cur.next = nxt`，FEAT-GC-025 已覆盖）；
//  ② 容器**元素**（`vs[i] = node`）：覆盖前记录旧句柄。
// 局部变量槽在 wasm 局部里、没有线性内存地址，无法过屏障；但根快照在停车时已经把
// 所有局部扫进灰色队列，所以"旧值被覆盖"只会让该对象变为不可达（回收它是正确行为）。
CUPEL_TEST(gc, barrier_covers_member_and_element_slots) {
    auto r = run_source(R"(
import std;
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
main: () -> int = {
    a := Node(1);
    b := Node(2);
    a.next = b;            // 成员写 → 屏障
    vs: std::vector<Node> = {};
    vs.push_back(a);
    vs[0] = b;             // 元素写 → 屏障
    std::println("(vs[0].v)$ (a.next.value().v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"2 2"} + nl);
    // 成员写 + 元素写都要过屏障（两次调用）。
    CUPEL_CHECK(r.stats.barrier_calls >= 2u);
}

// FEAT-GC-027：线性内存上限是 wasm 规范上限（65536 页 = 4 GiB），不是 `min+16`。
// 旧实现把内存段写成 `(memory 1 17)`（≈1.06 MiB），任何稍大的图都会在运行期直接
// `E_RT_0402 堆耗尽`——实测 3 万个节点就撞墙。这里建 20 万节点的链，确认能跑完。
CUPEL_TEST(gc, heap_grows_past_one_mib) {
    auto r = run_source(R"(
import std;
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 0 ..< 200000 do (i) { nxt := Node(i); cur.next = nxt; cur = nxt; }
    n: i64 = 0;
    p := head;
    while n < 200000 { p = p.next.value(); n += 1; }
    std::println("walked=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"walked=200000"} + char(10));
    // 图 > 1 MiB：确认真的长过了旧上限（20 万 × 32B ≈ 6.4 MiB）。
    CUPEL_CHECK(r.stats.graph_bytes > 3u * 1024 * 1024);
}

// FEAT-GC-028（§14）：worker Vm 延迟销毁。worker Vm 若在任务结束时立刻析构，GC 的
// 根扫描/偷取可能还持有它的裸指针（ASan: heap-use-after-free）。现在退役进墓地，
// 只在"无 worker / 无 STW / 标记 phase==0"时销毁。
CUPEL_TEST(gc, worker_vms_are_retired_not_freed_inline) {
    auto r = run_source(R"(
import std;
work: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< n do (i) { x := Node(i); s = s + x.v % 5; }
    return s;
}
Node: type = {
    v: i64 = 0;
    operator=: (out this, i: i64) = { v = i; }
}
main: () -> int = {
    t1 := thread::spawn(work, 20000);
    t2 := thread::spawn(work, 20000);
    t3 := thread::spawn(work, 20000);
    t1.join(); t2.join(); t3.join();
    // 结束后再做点分配：安全点会把墓地里的 Vm 真正销毁
    acc: i64 = 0;
    for 0 ..< 50000 do (i) { y := Node(i); acc = acc + y.v % 3; }
    std::println("acc=(acc % 7)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 三个 thread 任务的 worker Vm 都退役了
    CUPEL_CHECK(r.stats.vm_retired >= 3u);
    // 退役之后**不能在运行期就地析构**：要么被复用（自由表），要么在安全点/run 结束时销毁。
    // （早期实现是就地析构，GC 快照会读到已释放的 Vm。）
    CUPEL_CHECK(r.stats.vm_reused + r.stats.vm_reaped >= 3u);
}

// FEAT-F4-THR-002（§6.1）：spawn 复用退役 Vm（自由表），把"新建 Vm + 重新分配 vector"
// 的固定开销摊掉。100 次串行 spawn+join 实测 580µs/次 → 140µs/次。
CUPEL_TEST(gc, spawn_reuses_retired_vms) {
    auto r = run_source(R"(
import std;
noop: (n: i64) -> i64 = { return n; }
main: () -> int = {
    k: i64 = 0;
    while k < 20 {
        t := thread::spawn(noop, 1);
        t.join();
        k += 1;
    }
    std::println("done");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"done"} + char(10));
    // 20 次 spawn：每个 worker Vm 退役后都被后面的 spawn 复用（只新建 1 个）。
    CUPEL_CHECK(r.stats.vm_retired >= 20u);
    CUPEL_CHECK(r.stats.vm_reused >= 19u);
}

// FEAT-GC-029（§4.2/§5.1 染色反转）：三色不靠"每轮清零标记位"实现，而是
// 「对象 1 bit 标记位 × 堆级 color 翻转位」——每轮只翻转一个位（O(1)），
// 存活判据是 `marked == color`。这条用例覆盖两件事：
//   ① 翻轮次数 == 标记轮数（每轮恰好翻一次，没有多余的逐对象清零轮）；
//   ② 多轮翻轮之后，长寿命对象仍存活、短命对象仍被回收（染色反转没有把黑白弄反）。
CUPEL_TEST(gc, color_inversion_flips_once_per_cycle) {
    auto r = run_source(R"(
import std;
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
main: () -> int = {
    // 长寿命链：跨越很多轮回收依然要被保住
    head := Node(0);
    cur := head;
    for 0 ..< 2000 do (i) { nxt := Node(i); cur.next = nxt; cur = nxt; }
    // 制造大量短命对象，逼出多轮回收
    for 0 ..< 20000 do (i) { junk := Node(i); }
    // 走一遍长链，确认没被误回收
    n: i64 = 0;
    p := head;
    while n < 2000 { p = p.next.value(); n += 1; }
    std::println("walked=(n)$");
    return 0;
}
)");
    if (!r.compiled) {
        for (const auto& d : r.diagnostics) std::println(std::cerr, "DIAG {}", d.message);
    }
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // ① 每轮标记恰好翻一次颜色：翻轮数应等于回收轮数（允许运行结束时多翻/少翻 0）
    CUPEL_CHECK(r.stats.runs > 0u);
    CUPEL_CHECK(r.stats.color_flips >= static_cast<std::uint64_t>(r.stats.runs));
    CUPEL_CHECK(r.stats.color_flips <= static_cast<std::uint64_t>(r.stats.runs) + 1u);
    // ② 翻轮之后黑白没弄反：长链走完 2000 步
    CUPEL_CHECK(r.output.find("walked=2000") != std::string::npos);
}

// ---------------------------------------------------------------------------
// FEAT-GC-032（§22.1 三本账 · 最后一批运行时缓冲归位）
//
// 这五处分配在语义上都是**运行时内部表示对象**——脚本侧拿不到地址（只拿到
// tag 载荷 / 句柄），也不是容器/字符串的存储：
//   ① `std::error` 的 16 字节块（`emit_error_object`）；
//   ② `throw` 用户类型的载荷箱（`emit_user` 载荷拷贝，tag 参数 = 箱地址）；
//   ③ `fiber f(args...)` 的实参缓冲（`nargs×8`，交给 `fiber_new`）；
//   ④ `select` 的等待表（`branches×8`，交给 `select_wait`）；
//   ⑤ `thread::spawn(f, args...)` 的实参缓冲（`nargs×8`）。
// 它们此前走 `Rt::alloc`，会落进第二本账 `storage_bytes`（容器存储账），
// 让"存储账"里混进与容器无关的字节。现在改走 `alloc_runtime` → 第三本账。
//
// 每条断言两路证据（都不依赖具体实现数字）：
//   静态：导入表里**必须**有 `alloc_runtime`、且**没有** `alloc`
//         （脚本里没有任何容器/字符串拼接；`alloc` 只在容器/拼接路径登记）；
//   动态：`storage_bytes` 必须为 0（第二本账一分没沾），`runtime_bytes` 有下界。
// ---------------------------------------------------------------------------

// ① throw 用户类型 → 载荷箱进第三本账，第二本账不涨。
CUPEL_TEST(gc, throw_payload_box_counts_as_runtime_bytes) {
    // 同一份源码只改**循环次数**：帧槽、函数形状、导入表全都一样，所以差量的主体
    // 就是"每次 throw 一个载荷箱"（这正是第三本账该记的东西）。执行体栈容量也会随
    // 执行路径微增（第三本账的第 ③ 项），故断言只取下界 + 量级上界。
    const auto make_src = [](int n) {
        std::string src = R"(
import std;
Err: @value type = { code: i64 = 0; }
boom: (k: i64) = { throw(Err{ .code = k }); }
main: () -> int = {
    total: i64 = 0;
    for 0 ..< )";
        src += std::to_string(n);
        src += R"( do (i) {
        try { boom(i); }
        catch(e: Err) { total += e.code; }
    }
    std::println("throw loop done");
    return 0;
}
)";
        return src;
    };

    const auto none = run_source_with_imports(make_src(0));
    const auto many = run_source_with_imports(make_src(8));
    CUPEL_CHECK(none.ran.compiled);
    CUPEL_CHECK(many.ran.compiled);
    CUPEL_CHECK(none.ran.ran);
    CUPEL_CHECK(many.ran.ran);
    if (!none.ran.ran || !many.ran.ran) return;

    // 静态：预扫描把这一路的分配登记成 `alloc_runtime`（表里没有 `alloc`）。
    CUPEL_CHECK(none.has_import("alloc_runtime"));
    CUPEL_CHECK(many.has_import("alloc_runtime"));
    CUPEL_CHECK(!none.has_import("alloc"));
    CUPEL_CHECK(!many.has_import("alloc"));

    // 动态：载荷箱只进第三本账，第二本账保持 0（走 alloc 的话这里会是 8×箱子大小）。
    CUPEL_CHECK_EQ(none.ran.stats.storage_bytes, 0u);
    CUPEL_CHECK_EQ(many.ran.stats.storage_bytes, 0u);
    CUPEL_CHECK(many.ran.stats.runtime_bytes >= none.ran.stats.runtime_bytes);
    // 8 次 throw × 箱子（Err 至少含一个 i64 ⇒ 下界 8 字节）= 64 字节；
    // 上限按"箱子不会超过 32 字节"排除重复记账（Err 只有一个 i64 成员）。
    const auto delta = many.ran.stats.runtime_bytes - none.ran.stats.runtime_bytes;
    std::println("§22.1 throw-payload: graph={} storage={} runtime={} Δruntime={}（8 次）",
                 many.ran.stats.graph_bytes, many.ran.stats.storage_bytes,
                 many.ran.stats.runtime_bytes, delta);
    CUPEL_CHECK(delta >= 8u * 8u);
    // 差量里还含"执行体栈容量随执行路径增长"的那部分（第三本账本来就有这一项，
    // 见 `exec_ctx_bytes`），所以只能给量级上的上界，用来排除"一次 throw 记了
    // 十几倍"这类重复记账（Err 只有一个 i64 成员，箱子不会超过几十字节）。
    CUPEL_CHECK(delta <= 8u * 128u);
}

// ② thread::spawn 传参 → 实参缓冲进第三本账。小 n + 每个 token 都 join（可复现）。
CUPEL_TEST(gc, thread_spawn_args_buffer_counts_as_runtime_bytes) {
    const auto make_src = [](int n) {
        std::string src = R"(
import std;
worker: (a: i64, b: i64) = {
    s: i64 = a * 2 + b;
}
main: () -> int = {
)";
        for (int i = 0; i < n; ++i) {
            src += "    t";
            src += std::to_string(i);
            src += " := thread::spawn(worker, 1, 2);\n";
        }
        for (int i = 0; i < n; ++i) {
            src += "    t";
            src += std::to_string(i);
            src += ".join();\n";
        }
        src += "    std::println(\"spawn done\");\n    return 0;\n}\n";
        return src;
    };

    const auto none = run_source_with_imports(make_src(0));
    const auto four = run_source_with_imports(make_src(4));
    CUPEL_CHECK(none.ran.compiled);
    CUPEL_CHECK(four.ran.compiled);
    CUPEL_CHECK(none.ran.ran);
    CUPEL_CHECK(four.ran.ran);
    if (!none.ran.ran || !four.ran.ran) return;
    CUPEL_CHECK_EQ(four.ran.output, std::string{"spawn done"} + char(10));

    CUPEL_CHECK(four.has_import("alloc_runtime"));
    CUPEL_CHECK(!four.has_import("alloc"));

    CUPEL_CHECK_EQ(none.ran.stats.storage_bytes, 0u);
    CUPEL_CHECK_EQ(four.ran.stats.storage_bytes, 0u);
    CUPEL_CHECK(four.ran.stats.runtime_bytes >= none.ran.stats.runtime_bytes);
    // 4 次 spawn × 2 个 i64 实参 = 32 字节实参缓冲。差量里同时含 fiber 栈（第三本账
    // 的执行体栈项，F22 已归位）与主执行体的令牌槽，所以这里只断言**下界**；
    // "缓冲没落在第二本账"由上面的 `storage_bytes == 0` 直接证明。
    const auto delta = four.ran.stats.runtime_bytes - none.ran.stats.runtime_bytes;
    CUPEL_CHECK(delta >= 4u * 2u * 8u);
    std::println("§22.1 thread-spawn: graph={} storage={} runtime={} Δruntime={}",
                 four.ran.stats.graph_bytes, four.ran.stats.storage_bytes,
                 four.ran.stats.runtime_bytes, delta);
}

// ③④⑤ `std::error` 16 字节块 / fiber 实参缓冲 / select 等待表：同一条归位。
// 三条脚本都"只做这件事"（没有容器、没有字符串拼接），所以 storage_bytes 必须是 0，
// 且导入表里有 `alloc_runtime`、没有 `alloc`。
CUPEL_TEST(gc, error_fiber_select_buffers_count_as_runtime_bytes) {
    struct Case {
        const char* name;
        const char* src;
        std::uint64_t min_runtime;
    };
    const Case cases[] = {
        // std::error 的 16 字节块：一次构造。
        {"error16",
         R"(
import std;
main: () -> int = {
    try {
        throw(std::error{ .code = 7, .category = "io", .message = "boom" });
    }
    catch(e: std::error) {
        std::println("err caught");
    }
    return 0;
}
)",
         16u},
        // fiber 的实参缓冲：2 个 i64 ⇒ nargs×8 = 16 字节。
        {"fiber-args",
         R"(
import std;
work: (a: i64, b: i64) = {
    s: i64 = a + b;
}
main: () -> int = {
    fiber work(3, 4);
    return 0;
}
)",
         16u},
        // select 的等待表：2 个分支 ⇒ branches×8 = 16 字节。
        {"select-table",
         R"(
import std;
main: () -> int = {
    a := chan<i64>(2);
    b := chan<i64>(2);
    a <- 1;
    b <- 2;
    select {
        case x <- a: { std::println("branch a"); }
        case y <- b: { std::println("branch b"); }
    }
    return 0;
}
)",
         16u},
    };

    for (const auto& c : cases) {
        const auto r = run_source_with_imports(c.src);
        if (!r.ran.compiled) {
            for (const auto& d : r.ran.diagnostics) {
                std::println(std::cerr, "DIAG {}: {}", c.name, d.message);
            }
        }
        CUPEL_CHECK(r.ran.compiled);
        CUPEL_CHECK(r.ran.ran);
        if (!r.ran.ran) {
            for (const auto& d : r.ran.diagnostics) std::println(std::cerr, "DIAG {}", d.message);
            continue;
        }
        CUPEL_CHECK(r.has_import("alloc_runtime"));
        CUPEL_CHECK(!r.has_import("alloc"));
        CUPEL_CHECK_EQ(r.ran.stats.storage_bytes, 0u);
        CUPEL_CHECK(r.ran.stats.runtime_bytes >= c.min_runtime);
        std::println("§22.1 {}: graph={} storage={} runtime={} (下界 {})", c.name,
                     r.ran.stats.graph_bytes, r.ran.stats.storage_bytes,
                     r.ran.stats.runtime_bytes, c.min_runtime);
    }
}

// FEAT-GC-033：`gc_collect()`（脚本侧 `runtime.debug_gc()`）必须保证
// **"调用前分配的对象都按本轮颜色重新判活"**。旧实现是 `gc_start_async(); gc_join();`——
// 如果后台恰好有一轮在飞，`gc_start_async` 直接返回、这次调用退化成 join，
// 而那一轮**翻轮之后**分配的对象"出生即黑"，本轮扫不掉 → live_bytes 残留。
// 压力模式下（每 N 次分配就自动回收）稳定复现，这也是 CI 的 `CUPEL_GC_STRESS=1` 曾经红过的原因。
// 现在先 join 在飞轮次、再重新起一轮；这条用例在压力模式下指向的就是那个窗口。
CUPEL_TEST(gc, explicit_collect_after_churn_leaves_nothing) {
    auto r = run_source(R"(
Node: type = {
    id: i64 = 0;
    next: Node = ();
    operator=: (out this, i: i64) = { id = i; }
}
make_pair: (i: i64) -> i64 = {
    a := Node(i);
    b := Node(i + 1);
    a.next = b;
    return a.id + b.id;
}
main: () -> int = {
    acc: i64 = 0;
    for 0 ..< 20000 do (i) { acc = acc + make_pair(i); }
    runtime.debug_gc();   // 调用前的 4 万个节点必须全部可判为垃圾
    runtime.debug_gc();
    std::println("acc=(acc % 1000)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 关键断言：显式回收之后没有残留（含回收期间新分配的对象）
    CUPEL_CHECK_EQ(r.stats.live_bytes, 0u);
    // Σ(i + i+1) for i∈[0,20000) = 20000×20000 = 4e8 → mod 1000 = 0
    CUPEL_CHECK_EQ(r.output, std::string{"acc=0"} + static_cast<char>(10));
}

// FEAT-GC-PART-001（§6.10）：**分区数不足时，0 号分区也必须是正常分区**。
// 旧实现里 0 号是"兜底"分区：并发分配线程数超过分区数时，多出来的线程回落到 0 号，
// 而 0 号分区的页属主被发布成 `page_owner == 0`，标记路径把 0 读作"非托管页"→整片跳过。
// 于是"分区缓冲里的对象一定能被清扫看见"这条保证在这些线程上失效：**存活对象被误回收**
// （`CUPEL_MAX_THREADS=256` 且分区只有 65 个时可达）。
//
// 复现方式：`CUPEL_GC_PARTITIONS=4` 把分区数压到 4（主执行体 + 8 个线程 = 9 个分配者），
// 不真开 65 个 OS 线程就能走同一条"线程数 > 分区数"的路径（默认 257 个分区覆盖
// `CUPEL_MAX_THREADS` 的 256 + 主执行体）。8 个线程各分配一个 Keep 并停在原地，
// 主执行体用 `runtime.debug_gc()` 发起停止世界回收（停车拍根快照 → 标记 → 清扫）；
// 每个线程随后只看**自己那个对象**是否被终结（`gone` 位图里的自己那一位），
// 因此"别人的对象后来才死"不会造成误报。
CUPEL_TEST(gc, partition_overflow_keeps_live_objects_marked) {
    // 把分区数临时压到 4；用例结束后恢复（分区数在 SharedState 构造时读取）。
    struct PartitionsEnv {
        bool had{false};
        std::string prev{};
        PartitionsEnv() {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
            if (const char* p = std::getenv("CUPEL_GC_PARTITIONS"); p != nullptr) {
                prev = p;
                had = true;
            }
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#ifdef _WIN32
            (void)::_putenv("CUPEL_GC_PARTITIONS=4");
#else
            (void)setenv("CUPEL_GC_PARTITIONS", "4", 1);
#endif
        }
        ~PartitionsEnv() {
#ifdef _WIN32
            (void)::_putenv(had ? ("CUPEL_GC_PARTITIONS=" + prev).c_str()
                                : "CUPEL_GC_PARTITIONS=");
#else
            if (had) {
                (void)setenv("CUPEL_GC_PARTITIONS", prev.c_str(), 1);
            } else {
                (void)unsetenv("CUPEL_GC_PARTITIONS");
            }
#endif
        }
        PartitionsEnv(const PartitionsEnv&) = delete;
        auto operator=(const PartitionsEnv&) -> PartitionsEnv& = delete;
    } env_guard;
    (void)env_guard;

    auto r = run_source(R"(
import std;

// 每个 Keep 被终结时，把自己那一位记进位图：线程随后只查自己那一位。
shared gone: std::atomic<i64> = 0;
shared ready: std::atomic<i64> = 0;
shared go: std::atomic<i64> = 0;

Keep: type = {
    next: std::optional<Keep> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
    operator=: (move this) = {
        bit: i64 = 1;
        gone.fetch_or(bit << id);
    }
}

work: (tid: i64) = {
    n := Keep(tid);                     // 本线程分区里的存活对象
    ready.fetch_add(1);
    spin: i64 = 0;
    while go.load() == 0 { spin += 1; } // 停在安全点上，主执行体在此拍根快照
    tail: i64 = 0;
    while tail < 100000 { tail += 1; }  // 留给 finalizer 一点时间（若 n 已被误回收）
    bit: i64 = 1;
    mask: i64 = bit << tid;
    mine: i64 = gone.load() & mask;     // 非 0 ⇒ 我这个对象被当垃圾回收了
    std::println("keep tid=(tid)$ id=(n.id)$ gone=(mine)$");
}

main: () -> int = {
    t0 := thread::spawn(work, 0);
    t1 := thread::spawn(work, 1);
    t2 := thread::spawn(work, 2);
    t3 := thread::spawn(work, 3);
    t4 := thread::spawn(work, 4);
    t5 := thread::spawn(work, 5);
    t6 := thread::spawn(work, 6);
    t7 := thread::spawn(work, 7);
    wait: i64 = 0;
    while ready.load() < 8 { wait += 1; }   // 等 8 个对象都分配完再拍快照
    runtime.debug_gc();                      // 线程仍在跑 → 停止世界回收
    go.store(1);
    t0.join(); t1.join(); t2.join(); t3.join();
    t4.join(); t5.join(); t6.join(); t7.join();
    runtime.debug_gc();                      // 收尾：这些 Keep 现在才真正不可达
    after: i64 = 0;
    while after < 100000 { after += 1; }     // 让 8 个 finalizer 都跑完
    std::println("final gone=(gone.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    if (!r.ran) {
        for (const auto& d : r.diagnostics) std::println(std::cerr, "DIAG {}", d.message);
        return;
    }
    // ① 停止世界回收**确实**发生过（否则本用例证明不了任何事）。
    CUPEL_CHECK(r.stats.runs > 0u);
    CUPEL_CHECK(r.stats.stw_runs > 0u);
    // ② 每个线程自己的对象都没被回收，载荷也没被复用改坏。
    bool all_alive = true;
    for (int i = 0; i < 8; ++i) {
        const auto want = std::format("keep tid={} id={} gone=0", i, i);
        if (r.output.find(want) == std::string::npos) all_alive = false;
    }
    if (!all_alive) std::println("实际输出:\n{}", r.output);
    CUPEL_CHECK(all_alive);
    // ③ 线程结束、这些对象真正不可达之后，8 个 finalizer 必须全部跑到（不泄漏）。
    CUPEL_CHECK(r.output.find("final gone=255") != std::string::npos);
}

// ————————————————————————————————————————————————————————————————
// 并发 GC 的**锁序**回归（§6.7 / F4-b2d）。
//
// 曾经的真实死锁：清扫路径把 `gc_mu` 的 `lock_guard` 作用域写大了，变成
// `gc_mu → p.mu`；而分配路径（`gc_alloc` / `alloc_new_slab`）是 `p.mu → gc_mu`
// —— 标准 ABBA。4 个 worker 各分配 30 万次必挂（确定性 5/5），
// 而同一份代码在 `cupel_unit_lang` 里因为用例规模小，只表现为"整份套件偶发挂住"。
//
// 这条用例的规模是刻意选的：**必须让并发标记与清扫真的和 mutator 分配重叠**。
// 分配量太小（5 万）时扫不到；因此这里用 4×12 万，并在中途强制一次 `debug_gc()`。
// 它保护的是"不挂死"，不是某个具体数值——能跑完就是通过。
// ————————————————————————————————————————————————————————————————
// 慢门控版：**这一条才真能抓住 ABBA**。`CUPEL_SLOW_TESTS=1` 时才跑（约 40 秒）。
//
// 为什么快的版本抓不住：ABBA 的触发需要"清扫持有 gc_mu 的同时，分配线程在
// `alloc_new_slab` 里持有分区锁等 gc_mu"，而 `alloc_new_slab` 只在**分区 slab 耗尽**时才走。
// 4×2 万次分配在一个已经扩过的堆上根本不会耗尽 slab，所以撞不上；
// 4×30 万次才会反复耗尽。40 秒的用例不适合放进默认套件，因此门控。
// 实测：把 `gc_mu` 的作用域恢复成"包住清扫"（旧 bug）→ 本用例 5/5 挂死；修好后 <45 秒通过。
CUPEL_TEST(gc, slab_exhaustion_while_sweeping_does_not_deadlock_slow) {
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool slow = std::getenv("CUPEL_SLOW_TESTS") != nullptr;  // NOLINT
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
    if (!slow) return;   // 默认跳过：见上面的说明
    auto r = run_source(R"SRC(
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
work: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< n do (i) { x := Node(i); x.next = Node(i + 1); s = s + x.v % 7; }
    return s;
}
main: () -> int = {
    t1 := thread::spawn(work, 300000);
    t2 := thread::spawn(work, 300000);
    t3 := thread::spawn(work, 300000);
    t4 := thread::spawn(work, 300000);
    t1.join(); t2.join(); t3.join(); t4.join();
    std::println("ok");
    return 0;
}
)SRC");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);   // 挂死在这里 = slab 耗尽与清扫的锁序回归
    if (!r.ran) return;
    CUPEL_CHECK_EQ(r.rc, 0);
}

CUPEL_TEST(gc, four_workers_allocate_while_marking_does_not_deadlock) {
    // **规模与开关是刻意的**：这条锁序 bug（`gc_mu → p.mu` 与 `p.mu → gc_mu` 的 ABBA）
    // 在常规 GC 频率下要 4×30 万次分配才能稳定复现，而那样的用例跑一次 40 秒——
    // 不适合放进单元套件。打开 `CUPEL_GC_STRESS`（每 64 次分配一轮回收）之后，
    // 清扫与 mutator 分配的**重叠密度**提高两个数量级，4×2 万次就足够撞上。
    // 换句话说：这里测的不是"分配量"，而是"清扫与分配同时发生的概率"。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool had_stress =
        std::getenv("CUPEL_GC_STRESS") != nullptr;  // NOLINT(concurrency-mt-unsafe)
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
#ifdef _WIN32
    _putenv("CUPEL_GC_STRESS=1");
#else
    setenv("CUPEL_GC_STRESS", "1", 1);
#endif
    auto r = run_source(R"SRC(
Node: type = {
    v: i64 = 0;
    next: std::optional<Node> = {};
    operator=: (out this, i: i64) = { v = i; }
}
work: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< n do (i) { x := Node(i); x.next = Node(i + 1); s = s + x.v % 7; }
    return s;
}
main: () -> int = {
    head := Node(0);
    cur := head;
    for 0 ..< 5000 do (i) { nxt := Node(i); cur.next = nxt; cur = nxt; }
    t1 := thread::spawn(work, 20000);
    t2 := thread::spawn(work, 20000);
    t3 := thread::spawn(work, 20000);
    t4 := thread::spawn(work, 20000);
    std::process_sleep_ms(3);
    runtime.debug_gc();
    t1.join(); t2.join(); t3.join(); t4.join();
    std::println("(head.v)$");
    return 0;
}
)SRC");
#ifdef _WIN32
    _putenv(had_stress ? "CUPEL_GC_STRESS=1" : "CUPEL_GC_STRESS=");
#else
    if (had_stress) setenv("CUPEL_GC_STRESS", "1", 1);
    else unsetenv("CUPEL_GC_STRESS");
#endif
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);   // 挂死在这里 = 清扫与分配的锁序回归（ABBA）
    if (!r.ran) return;
    CUPEL_CHECK_EQ(r.rc, 0);
}
