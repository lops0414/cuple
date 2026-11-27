// 调度器 / 执行体迁移 / 多 worker GC（§5.4 / §6.6 / §6.7）的验收落点。
//
// 这里只放"必须多线程真跑一遍才看得见"的用例：跨 worker 的 GC 数据面、
// 执行体交出与接手、join 跨 worker 等待。语法层面的用例仍在 thread_test.cpp。
import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto has_code(ErrCode c) const -> bool {
        for (const auto& d : diagnostics) {
            if (d.code == c) return true;
        }
        return false;
    }
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<scheduler>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    out.output = std::string{vm->output()};
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    return out;
}

}  // namespace

// FEAT-F4-GC-001：多个 worker（各自私有 `Vm`、共享 `SharedState`）并发分配 `@managed`。
//
// 修复前：GC 数据面（`gc_objects` / `gc_free` / `gc_index`）的互斥量是**每个 Vm 一份**
// （`gc_thread_->mu`），而这些容器放在共享的 `SharedState` 里——两把不同的锁保护同一个
// vector，并发 `push_back` 直接堆损坏（0xC0000374）。本用例是当时的最小复现：
// 4 个 worker × 400 次 `Node()`，每次 16 字节载荷，总量低于 GOGC 阈值（64 KiB），
// 所以只在纯分配路径上竞争，不掺标记/清扫。
CUPEL_TEST(scheduler, concurrent_managed_alloc_across_workers) {
    auto r = run_source(R"(
import std;
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    value: i64 = 0;
}
worker: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< 400 do (i) {
        node := Node();
        node.value = i;
        s = s + node.value;
    }
    return 0;
}
main: () -> int = {
    t1 := thread::spawn(worker, 1);
    t2 := thread::spawn(worker, 2);
    t3 := thread::spawn(worker, 3);
    t4 := thread::spawn(worker, 4);
    t1.join();
    t2.join();
    t3.join();
    t4.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.rc, std::int64_t{0});
}

// FEAT-F4-GC-002：线程体**及其调用链**里分配 `@managed` 合法（v0.3 曾是编译期错误
// `E_SEMA_0201`，因为 GC 数据面不是线程安全的）。分配结果要能正常返回值。
CUPEL_TEST(scheduler, thread_body_managed_alloc_and_call_chain) {
    auto r = run_source(R"(
import std;
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    value: i64 = 0;
}
make_node: (v: i64) -> i64 = {
    n := Node();
    n.value = v;
    return n.value;
}
worker: (k: i64) -> i64 = {
    return make_node(k);
}
main: () -> int = {
    t := thread::spawn(worker, 7);
    t.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.rc, std::int64_t{0});
}

// FEAT-F4-GC-004：主执行体在 `join` 等待期间服务延迟回收。
// 修复前：worker 自己的分配只把 GC 记成 deferred，主执行体不分配就没人补做——
// 30 万次 Node() 分配换来 0 轮回收、存活 = 总量。修复后：join 每 1ms 轮询一次，
// 发现 deferred 且仍有 worker 活跃就发起一次停止世界回收。
CUPEL_TEST(scheduler, gc_serviced_while_joining) {
    auto c = driver::compile_text(R"(
import std;

Node: type = { v: i64 = 0; next: std::optional<Node> = {}; }  // 自引用 ⇒ 图类型

busy: (n: i64) -> i64 = {
    s: i64 = 0;
    for 0 ..< n do (i) { node := Node(); node.v = i; s = s + node.v % 3; }
    return s;
}

main: () -> int = {
    t := thread::spawn(busy, 300000);
    t.join();
    return 0;
}
)",
                                   "<gcjoin>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    if (!rc) return;
    const auto st = vm->gc_stats();
    CUPEL_CHECK(st.runs > 0);          // 等待期间确实回收过
    CUPEL_CHECK(st.live_bytes < st.total_bytes / 2);  // 垃圾被回收，不是全部堆积
}
