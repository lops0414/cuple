// 线程表面 + 同步原语（§6 / FEAT-THR-001..006）。
// v0.3 的执行体是确定性顺序调度（§15.4）：spawn 在调用点跑完、join 是 no-op。
// 因此这里的断言能覆盖"语义"（共享 vs 线程局部、锁守卫、条件变量谓词），
// 覆盖不到"交错"——交错属于 §6.6 的抢占式调度器（测试届时补 TSAN/竞争用例）。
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
    interp::Vm::GcStats stats{};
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
    auto c = driver::compile_text(std::string{src}, "<thread>");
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
    out.stats = vm->gc_stats();
    return out;
}

}  // namespace

// FEAT-THR-014：`thread(f, args...)` 与 `thread::spawn(f, args...)` 两种写法等价。
CUPEL_TEST(thread, thread_ctor_is_sugar_for_spawn) {
    auto r = run_source(R"(
import std;
work: (n: i64) = { std::println("worker (n)$"); }
main: () -> int = {
    t1 := thread(work, 1);      // 构造式：thread 是类
    t2 := thread::spawn(work, 2);  // 语法糖
    t1.join();
    t2.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("worker 1\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("worker 2\n") != std::string::npos);
}
// FEAT-THR-001：spawn 创建执行体并返回 token；join 等待它结束（协作式调度）。
CUPEL_TEST(thread, spawn_runs_function_and_join) {
    auto r = run_source(R"(
import std;
worker: (n: i64) = { std::println("worker (n)$"); }
main: () -> int = {
    t := thread::spawn(worker, 7);
    std::println("after spawn");
    t.join();
    std::println("after join");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // worker 与主执行体并发，三次 println 的先后不作承诺；只要求三行都在。
    CUPEL_CHECK(r.output.find("after spawn\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("worker 7\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("after join\n") != std::string::npos);
    CUPEL_CHECK_EQ(std::count(r.output.begin(), r.output.end(), '\n'), 3);
}

// FEAT-THR-002：atomic<i64> 的 fetch_add 返回旧值，load 读到累计值。
CUPEL_TEST(thread, atomic_fetch_add_and_load) {
    auto r = run_source(R"(
import std;
shared total: std::atomic<i64> = 0;
main: () -> int = {
    old := total.fetch_add(5, std::memory_order::relaxed);
    total.fetch_add(7, std::memory_order::relaxed);
    std::println("old=(old)$ now=(total.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"old=0 now=12\n"});
}

// FEAT-THR-005 / FEAT-THR-006：shared 全局跨执行体可见；普通全局每执行体一份，
// 主线程看到的仍是自己的值（这正是"默认隔离"的可观测断言）。
CUPEL_TEST(thread, shared_vs_thread_local_globals) {
    auto r = run_source(R"(
import std;
hits: i64 = 0;
shared total: std::atomic<i64> = 0;
bump: (n: i64) = {
    for 0 ..< n do (_) {
        total.fetch_add(1, std::memory_order::relaxed);
        hits += 1;
    }
}
main: () -> int = {
    thread::spawn(bump, 10).join();
    std::println("total=(total.load())$ main_hits=(hits)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"total=10 main_hits=0\n"});
}

// 嵌套 spawn：快照按栈恢复，内层执行体不会破坏外层的线程局部值。
CUPEL_TEST(thread, nested_spawn_restores_globals) {
    auto r = run_source(R"(
import std;
level: i64 = 0;
shared seen: std::atomic<i64> = 0;
inner: () = {
    level += 100;
    seen.fetch_add(1, std::memory_order::relaxed);
}
outer: () = {
    level += 1;
    thread::spawn(inner).join();
    std::println("outer level=(level)$");
}
main: () -> int = {
    thread::spawn(outer).join();
    std::println("main level=(level)$ seen=(seen.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"outer level=1\nmain level=0 seen=1\n"});
}

// FEAT-THR-003：锁守卫是 RAII —— 作用域出口解锁，计数在并发累加里不丢。
CUPEL_TEST(thread, mutex_guard_raii) {
    auto r = run_source(R"(
import std;
shared m: std::mutex = ();
shared produced: i64 = 0;
bump: (n: i64) = {
    for 0 ..< n do (_) {
        guard := std::scoped_lock(m);
        produced += 1;
    }
}
main: () -> int = {
    thread::spawn(bump, 100).join();
    thread::spawn(bump, 100).join();
    std::println("produced=(produced)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"produced=200\n"});
}

// FEAT-THR-004：条件变量持锁等待；谓词成立即继续（顺序执行体下生产者已跑完）。
CUPEL_TEST(thread, condition_variable_predicate) {
    auto r = run_source(R"(
import std;
shared m: std::mutex = ();
shared cv: std::condition_variable = ();
shared produced: i64 = 0;
shared consumed: i64 = 0;
producer: (n: i64) = {
    for 0 ..< n do (_) {
        guard := std::scoped_lock(m);
        produced += 1;
    }
    cv.notify_one();
}
consumer: (n: i64) = {
    for 0 ..< n do (_) {
        guard := std::scoped_lock(m);
        cv.wait(guard, []() -> bool { return produced > consumed; });
        consumed += 1;
    }
}
main: () -> int = {
    thread::spawn(producer, 5).join();
    thread::spawn(consumer, 5).join();
    std::println("consumed=(consumed)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"consumed=5\n"});
}

// 谓词为假 + 没有别的执行体可跑 = 死锁：必须是可诊断的陷阱，而不是静默挂起。
CUPEL_TEST(thread, condvar_would_block_traps) {
    auto r = run_source(R"(
import std;
shared m: std::mutex = ();
shared cv: std::condition_variable = ();
shared flag: i64 = 0;
main: () -> int = {
    guard := std::scoped_lock(m);
    cv.wait(guard, []() -> bool { return flag > 0; });
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
}

// check()：条件失败要打印消息并以陷阱结束（示例门禁的判定基础）。
CUPEL_TEST(thread, check_assertion_fails_loudly) {
    auto ok = run_source(R"(
import std;
main: () -> int = {
    check(1 + 1 == 2, "数学坏了");
    std::println("passed");
    return 0;
}
)");
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"passed\n"});

    auto bad = run_source(R"(
import std;
main: () -> int = {
    check(1 + 1 == 3, "断言失败的消息");
    return 0;
}
)");
    CUPEL_CHECK(bad.compiled);
    CUPEL_CHECK(!bad.ran);
    CUPEL_CHECK(bad.has_code(ErrCode::rt_trap));
    CUPEL_CHECK_EQ(bad.output, std::string{"断言失败的消息"});
}

// atomic 只支持模块级变量：局部 atomic 必须显式报错，而不是悄悄不生效。
CUPEL_TEST(thread, atomic_requires_global) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    local: std::atomic<i64> = ();
    local.fetch_add(1, std::memory_order::relaxed);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// FEAT-CHAN-009：跨 worker 线程的通道阻塞（生产者线程 / 主线程消费者）。
CUPEL_TEST(thread, channel_across_threads) {
    auto r = run_source(R"(
import std;
producer: (in ch: chan<i64>) = {
    for 1 ..= 3 do (i) { ch <- i; }
    ch.close();
}
main: () -> int = {
    c := chan<i64>(1);
    t := thread::spawn(producer, c);
    sum := 0;
    for c do (v) { sum += v; }
    t.join();
    std::println("sum=(sum)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sum=6\n"});
}
// FEAT-THR-004：跨 worker 的条件变量等待（谓词循环 + 信号量唤醒）。
CUPEL_TEST(thread, condition_variable_across_threads) {
    auto r = run_source(R"(
import std;
shared ready: std::condition_variable = ();
shared flag: std::atomic<i64> = 0;
shared m: std::mutex = ();

setter: () = {
    flag.store(1);
    ready.notify_one();
}

waiter: () -> i64 = {
    guard := std::unique_lock(m);
    ready.wait(guard, :() -> bool = { return flag.load() == 1; });
    return flag.load();
}

main: () -> int = {
    t1 := thread::spawn(waiter);
    t2 := thread::spawn(setter);
    t2.join();
    t1.join();
    std::println("woke=(flag.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"woke=1\n"});
}
// FEAT-THR-008：worker 运行期间主动停止世界 GC（主线程 debug_gc）。
CUPEL_TEST(thread, stop_the_world_gc_while_worker_runs) {
    auto r = run_source(R"(
import std;
shared started: std::atomic<i64> = 0;
shared hits: std::atomic<i64> = 0;
worker: () = {
    started.store(1);
    for 0 ..< 2000000 do (_) { hits.fetch_add(1); }
}
main: () -> int = {
    t := thread::spawn(worker);
    while started.load() == 0 { }
    runtime.debug_gc();       // worker 仍在跑：停在安全点后扫描它的根
    t.join();
    std::println("hits=(hits.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hits=2000000\n"});
}
// FEAT-THR-009：多线程并发压测（8 线程 × 5 万原子累加，4 worker）。
CUPEL_TEST(thread, many_threads_stress) {
    auto r = run_source(R"(
import std;
shared total: std::atomic<i64> = 0;
worker: (n: i64) = {
    for 0 ..< n do (_) { total.fetch_add(1); }
}
main: () -> int = {
    t1 := thread::spawn(worker, 50000);
    t2 := thread::spawn(worker, 50000);
    t3 := thread::spawn(worker, 50000);
    t4 := thread::spawn(worker, 50000);
    t5 := thread::spawn(worker, 50000);
    t6 := thread::spawn(worker, 50000);
    t7 := thread::spawn(worker, 50000);
    t8 := thread::spawn(worker, 50000);
    t1.join(); t2.join(); t3.join(); t4.join();
    t5.join(); t6.join(); t7.join(); t8.join();
    std::println("total=(total.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"total=400000\n"});
}
// FEAT-SCHED-003：worker 池的本地队列 + 偷取路径（排空/计数正确）。
CUPEL_TEST(thread, worker_pool_completes_all_tasks) {
    cupel::interp::WorkerPool pool{4};
    std::atomic<int> count{0};
    for (int i = 0; i < 400; ++i) {
        pool.submit([&count] { count.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.wait_idle();
    CUPEL_CHECK_EQ(count.load(std::memory_order_relaxed), 400);
}
// FEAT-THR-010：std::atomic::wait / notify_one / notify_all。
CUPEL_TEST(thread, atomic_wait_notify) {
    auto r = run_source(R"(
import std;
shared flag: std::atomic<i64> = 0;
waiter: () = {
    flag.wait(0);
    std::println("woke");
}
main: () -> int = {
    t := thread::spawn(waiter);
    timer := std::after(5);
    _ := <-timer;
    flag.store(1);
    flag.notify_all();
    t.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"woke\n"});
}
// FEAT-THR-011：std::atomic::exchange / compare_exchange。
CUPEL_TEST(thread, atomic_exchange_cas) {
    auto r = run_source(R"(
import std;
shared a: std::atomic<i64> = 0;
main: () -> int = {
    ok1 := a.compare_exchange(0, 1);
    ok2 := a.compare_exchange(0, 2);
    old := a.exchange(5);
    now := a.load();
    std::println("(ok1)$ (ok2)$ (old)$ (now)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false 1 5\n"});
}
// FEAT-THR-012：std::atomic::fetch_sub。
CUPEL_TEST(thread, atomic_fetch_sub) {
    auto r = run_source(R"(
import std;
shared a: std::atomic<i64> = 10;
main: () -> int = {
    old := a.fetch_sub(3);
    now := a.load();
    std::println("(old)$ (now)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 7\n"});
}
// FEAT-THR-013：std::atomic::fetch_and / fetch_or / fetch_xor。
CUPEL_TEST(thread, atomic_bitwise_fetch) {
    auto r = run_source(R"(
import std;
shared a: std::atomic<i64> = 12;
main: () -> int = {
    o1 := a.fetch_and(10);
    o2 := a.fetch_or(1);
    o3 := a.fetch_xor(3);
    now := a.load();
    std::println("(o1)$ (o2)$ (o3)$ (now)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"12 8 9 10\n"});
}
// FEAT-SCHED-004：16 个 thread 的 worker 池压力（本地队列 + 偷取路径）。
CUPEL_TEST(thread, many_threads_work_stealing_stress) {
    auto r = run_source(R"(
import std;
shared total: std::atomic<i64> = 0;
worker: (n: i64) = {
    for 0 ..< n do (_) { total.fetch_add(1); }
}
main: () -> int = {
    t1 := thread::spawn(worker, 2000);
    t2 := thread::spawn(worker, 2000);
    t3 := thread::spawn(worker, 2000);
    t4 := thread::spawn(worker, 2000);
    t5 := thread::spawn(worker, 2000);
    t6 := thread::spawn(worker, 2000);
    t7 := thread::spawn(worker, 2000);
    t8 := thread::spawn(worker, 2000);
    t9 := thread::spawn(worker, 2000);
    t10 := thread::spawn(worker, 2000);
    t11 := thread::spawn(worker, 2000);
    t12 := thread::spawn(worker, 2000);
    t13 := thread::spawn(worker, 2000);
    t14 := thread::spawn(worker, 2000);
    t15 := thread::spawn(worker, 2000);
    t16 := thread::spawn(worker, 2000);
    t1.join(); t2.join(); t3.join(); t4.join();
    t5.join(); t6.join(); t7.join(); t8.join();
    t9.join(); t10.join(); t11.join(); t12.join();
    t13.join(); t14.join(); t15.join(); t16.join();
    std::println("total=(total.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"total=32000\n"});
}
// FEAT-SCHED-005：WorkerPool.wait_idle 可重复使用（两批任务 + 空等待）。
CUPEL_TEST(thread, worker_pool_wait_idle_reusable) {
    cupel::interp::WorkerPool pool{4};
    std::atomic<int> count{0};
    pool.wait_idle();  // 空等待不应阻塞
    for (int i = 0; i < 50; ++i) {
        pool.submit([&count] { count.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.wait_idle();
    CUPEL_CHECK_EQ(count.load(std::memory_order_relaxed), 50);
    for (int i = 0; i < 50; ++i) {
        pool.submit([&count] { count.fetch_add(1, std::memory_order_relaxed); });
    }
    pool.wait_idle();
    CUPEL_CHECK_EQ(count.load(std::memory_order_relaxed), 100);
    pool.wait_idle();  // 再次空等待
}
// FEAT-SCHED-006：WorkerPool 析构时排空未 wait 的任务。
CUPEL_TEST(thread, worker_pool_destructor_drains) {
    std::atomic<int> count{0};
    {
        cupel::interp::WorkerPool pool{4};
        for (int i = 0; i < 200; ++i) {
            pool.submit([&count] { count.fetch_add(1, std::memory_order_relaxed); });
        }
    }
    CUPEL_CHECK_EQ(count.load(std::memory_order_relaxed), 200);
}

// FEAT-THR-015：并发 `std::println` 是**逐行原子**的（out_begin/out_end 输出事务）。
// 修复前插值被拆成多次 print 调用，两个 worker 会交错到单词内部
// （压测 150 次出现 5 次，例如 "worker worker 21"）；修复后 200 次压测零交错。
CUPEL_TEST(thread, concurrent_println_is_atomic) {
    auto r = run_source(R"(
import std;

work: (n: i64) = {
    for 0 ..< 100 do (i) { std::println("worker (n)$ line (i)$"); }
}

main: () -> int = {
    t1 := thread(work, 1);
    t2 := thread(work, 2);
    t1.join();
    t2.join();
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 每行必须完整命中 "worker 1 line N" 或 "worker 2 line N"，且 200 行各出现一次。
    const auto nl = static_cast<char>(10);
    std::vector<bool> seen(200, false);
    std::size_t lines = 0;
    std::size_t pos = 0;
    bool ok = true;
    while (pos < r.output.size()) {
        const auto end = r.output.find(nl, pos);
        if (end == std::string::npos) { ok = false; break; }
        const auto line = r.output.substr(pos, end - pos);
        pos = end + 1;
        ++lines;
        const auto sp1 = line.find("worker ");
        const auto sp2 = line.find(" line ");
        if (sp1 != 0 || sp2 == std::string::npos) { ok = false; break; }
        const auto who = line.substr(7, sp2 - 7);
        const auto num = line.substr(sp2 + 6);
        if (who != "1" && who != "2") { ok = false; break; }
        const auto n = static_cast<std::size_t>(std::strtoul(num.c_str(), nullptr, 10));
        if (n >= 100) { ok = false; break; }
        const auto key = (who == "1" ? 0u : 100u) + n;
        if (seen[key]) { ok = false; break; }
        seen[key] = true;
    }
    CUPEL_CHECK(ok);
    CUPEL_CHECK_EQ(lines, static_cast<std::size_t>(200));
}

// FEAT-F4-THR-001（§6.1）：`thread::spawn` 是宿主 `std::thread` 的投影——
// 一个 spawn 一个真 OS 线程（旧实现投递到固定 worker 池，与初稿冲突）。
CUPEL_TEST(thread, spawn_is_a_real_os_thread) {
    auto r = run_source(R"(
import std;
spin: (n: i64) -> i64 = { s: i64 = 0; for 0 ..< n do (i) { s = s + i % 7; } return s; }
main: () -> int = {
    t1 := thread::spawn(spin, 2000);
    t2 := thread::spawn(spin, 2000);
    t3 := thread::spawn(spin, 2000);
    t4 := thread::spawn(spin, 2000);
    t1.join(); t2.join(); t3.join(); t4.join();
    std::println("done");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 每个 spawn 都落到**不同的宿主线程**上（池实现会复用固定数量的 worker）。
    CUPEL_CHECK(r.stats.distinct_threads >= 4u);
}

// FEAT-F4-THR-001（§6.1）：线程数上限 `CUPEL_MAX_THREADS`（默认 256）超限必须 trap，
// 而不是静默把任务塞进池里排队。用 `_putenv`（`std::getenv` 同源，`import std` 已提供）。
CUPEL_TEST(thread, max_threads_is_enforced) {
    (void)::_putenv("CUPEL_MAX_THREADS=2");
    auto r = run_source(R"(
import std;
spin: (n: i64) -> i64 = { s: i64 = 0; for 0 ..< n do (i) { s = s + i % 7; } return s; }
main: () -> int = {
    t1 := thread::spawn(spin, 2000);
    t2 := thread::spawn(spin, 2000);
    t3 := thread::spawn(spin, 2000);
    t1.join(); t2.join(); t3.join();
    std::println("done");
    return 0;
}
)");
    (void)::_putenv("CUPEL_MAX_THREADS=");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(!r.ran);  // 第 3 个 spawn 撞上限 → 运行期错误
    CUPEL_CHECK(!r.diagnostics.empty());
}

// FEAT-THR-020（§6.1/§6.3）：`detach()` 后线程自行回收；`joinable()` 由真变假；
// 进程/运行退出前必须等 detach 的线程跑完（否则 SharedState 先销毁、线程还在用）。
CUPEL_TEST(thread, detach_and_joinable) {
    auto r = run_source(R"(
import std;
work: (n: i64) = { std::println("worker (n)$"); }
main: () -> int = {
    t := thread::spawn(work, 7);
    std::println("joinable_before=(t.joinable())$");
    t.detach();
    std::println("joinable_after=(t.joinable())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // detach 之前 true、之后 false；且 detach 出去的线程在 run 结束前跑完（输出必须在）。
    CUPEL_CHECK(r.output.find("joinable_before=1") != std::string::npos);
    CUPEL_CHECK(r.output.find("joinable_after=0") != std::string::npos);
    CUPEL_CHECK(r.output.find("worker 7") != std::string::npos);
}

// FEAT-THR-021（§6.9 可观测性）：`thread::current_id()` 与 `t.id()`。
// `t.id()` 在线程启动后才非 0；两个不同线程的 id 必须不同。
CUPEL_TEST(thread, thread_ids_are_observable) {
    auto r = run_source(R"(
import std;
worker: (n: i64) = {
    me: i64 = thread::current_id();
    std::println("worker=(me)$");
}
main: () -> int = {
    a: i64 = thread::current_id();
    std::println("main=(a)$");
    t := thread::spawn(worker, 1);
    t.join();
    tid: i64 = t.id();
    std::println("tid_nonzero=(tid != 0)$");
    std::println("tid_differs=(tid != a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("tid_nonzero=true") != std::string::npos);
    CUPEL_CHECK(r.output.find("tid_differs=true") != std::string::npos);
}

// FEAT-THR-022（§6.9）：重复 `join` 必须 trap `E_RT_0407 thread_already_joined`。
// 旧实现第二次 join 会等一个已被消耗的信号量——直接死锁（实测挂住不返回）。
CUPEL_TEST(thread, double_join_traps) {
    auto r = run_source(R"(
import std;
work: (n: i64) = { }
main: () -> int = {
    t := thread::spawn(work, 1);
    t.join();
    t.join();
    std::println("second joined");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("second joined") == std::string::npos);
    CUPEL_CHECK(r.has_code(ErrCode::rt_thread_already_joined));
}

// FEAT-THR-023（§6.9 可观测性）：线程名（`set_name`/`name`）与 `thread::list()` 清单。
CUPEL_TEST(thread, names_and_listing) {
    auto r = run_source(R"(
import std;
worker: (n: i64) = { }
main: () -> int = {
    t := thread::spawn(worker, 1);
    t.set_name("worker-1");
    t.join();
    std::println("name=(t.name())$");
    listing: std::string = thread::list();
    std::println("has_name=(listing.contains(\"worker-1\"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("name=worker-1") != std::string::npos);
    CUPEL_CHECK(r.output.find("has_name=true") != std::string::npos);
}

// FEAT-THR-024（§6.1）：`t.park()` / `t.unpark()` 的许可语义——unpark 可以**先于**
// park 给许可（Go 的 park/unpark：许可计数上限 1，重复 unpark 不累积）。
// 验证方式：main 先连续两次 `t.unpark()`，随后 `t.park()` 必须立即返回（后续语句
// 执行 + 时间上界双重证据）。脚本层拿不到"worker 自己的句柄"（`thread::spawn` 的
// 返回值只在父线程可见，语言里也没有把 thread 句柄传进新线程的写法），因此实际
// 阻塞-唤醒路径无法在脚本里跨线程配对，这里只验证"许可可以先给"这一半。
CUPEL_TEST(thread, thread_park_unpark_wakes) {
    auto r = run_source(R"(
import std;
work: (n: i64) = { }
main: () -> int = {
    t := thread::spawn(work, 1);
    t.join();
    t.unpark();              // 许可先给：即使此刻没人 park 也要记住
    t.unpark();              // 幂等：不累积出第二个许可
    start: i64 = std::time_now_ms();
    t.park();                // 许可已给 → 立即返回（若实现错误这里会永久挂住）
    elapsed: i64 = std::time_now_ms() - start;
    std::println("park_returned");
    std::println("elapsed_lt_2000=(elapsed < 2000)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("park_returned") != std::string::npos);
    CUPEL_CHECK(r.output.find("elapsed_lt_2000=true") != std::string::npos);
}

// FEAT-THR-024（§6.1）边界：对已经 `detach()`（可能已结束）或已经 `join()` 的线程
// 调 `unpark()` 不得崩溃/陷阱；给出去的许可仍然生效（随后的 `park()` 立即返回）。
CUPEL_TEST(thread, thread_unpark_detached_is_safe) {
    auto r = run_source(R"(
import std;
work: (n: i64) = { }
main: () -> int = {
    t := thread::spawn(work, 1);
    t.detach();
    t.unpark();              // 已 detach 的线程：只是给许可，不得崩溃
    t.unpark();              // 幂等
    std::println("unpark_detached_ok");
    d := thread::spawn(work, 2);
    d.join();
    d.unpark();              // 已 join 的线程：槽位仍在，同样安全
    d.park();                // 许可已给 → 立即返回
    std::println("unpark_joined_ok");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("unpark_detached_ok") != std::string::npos);
    CUPEL_CHECK(r.output.find("unpark_joined_ok") != std::string::npos);
}

// §6.9 协作式取消：`t.cancel()` 置取消标志，目标线程在解释器主循环的**取消检查点**
// （每 32 条指令）看到它，以 `E_RT_0408 rt_thread_cancelled` 结束本次 run/invoke。
// 判据（全部确定性，无 sleep 断言）：
//   ① 用 shared atomic 握手保证"worker 已在长循环里"之后再 cancel；
//   ② `done` 必须仍是 0——证明 worker 是被中途取消的，不是自己跑完的；
//   ③ cancel 到 join 返回的时间上界 2s——证明线程有限时间内结束、join 不挂死。
CUPEL_TEST(thread, cancel_stops_target_and_join_returns) {
    auto r = run_source(R"(
import std;
shared go: std::atomic<i64> = 0;
shared done: std::atomic<i64> = 0;
worker: () = {
    go.store(1);
    n: i64 = 0;
    while n < 50000000 { n = n + 1; }
    done.store(1);            // 被取消的线程走不到这里
}
main: () -> int = {
    t := thread::spawn(worker);
    while go.load() == 0 { }  // 握手：worker 已经开始跑长循环
    start := std::time_now_ms();
    t.cancel();
    t.join();
    elapsed := std::time_now_ms() - start;
    std::println("done=(done.load())$");
    std::println("joinable=(t.joinable())$");
    std::println("join_elapsed_lt_2000=(elapsed < 2000)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("done=0\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("joinable=0\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("join_elapsed_lt_2000=true\n") != std::string::npos);
}

// §6.9 取消的边界：对**已 join**、**已 detach**、以及**正在跑**的线程重复调用
// `t.cancel()` 都必须安全（幂等：重复置 true 没有任何副作用），join 仍能正常返回。
CUPEL_TEST(thread, cancel_is_idempotent_and_safe_after_end) {
    auto r = run_source(R"(
import std;
work: () = { }
main: () -> int = {
    t := thread::spawn(work);
    t.join();
    t.cancel();                     // 已结束/已 join：槽位仍在，安全
    t.cancel();                     // 幂等
    std::println("cancel_after_join_ok");
    d := thread::spawn(work);
    d.detach();
    d.cancel();                     // detach 后（可能仍在跑）：安全
    std::println("cancel_detached_ok");
    l := thread::spawn(work);
    l.cancel();                     // 存活线程重复取消
    l.cancel();
    l.join();
    std::println("cancel_live_twice_ok");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("cancel_after_join_ok\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("cancel_detached_ok\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("cancel_live_twice_ok\n") != std::string::npos);
}

// §6.9 entersyscall（`.blocking()`）：申报"紧随其后的那次宿主调用是系统调用"。
// 窗口内该线程不参与 STW 的停车协议——它不跑解释器（`ctx_` 冻结，根照扫）、
// 也不碰堆，STW 不该为它等满 200ms 超时。
// 判据：主线程调 `runtime.debug_gc()`（真 STW）时，另一个线程正在 blocking 里睡眠；
//   - `stw_runs > 0`：这一轮确实发生了 STW（否则断言没有意义）；
//   - `stw_max_us < 100000`（100ms）：若 blocking 没被识别，STW 会等满 200ms 超时。
// 脚本层拿不到自己的 token（见上面 park 用例的注释）：sleeper 用一次嵌套 spawn 拿到
// 一个合法 thread 句柄充当 `blocking()` 的接收者——`blocking()` 作用于**当前线程**。
CUPEL_TEST(thread, blocking_sleep_does_not_stall_stw) {
    auto r = run_source(R"(
import std;
shared ready: std::atomic<i64> = 0;
noop: () = { }
sleeper: () = {
    d := thread::spawn(noop);     // 只为拿一个 thread 句柄（API 形状；动作作用于当前线程）
    ready.store(1);               // 告诉 main：马上进入 blocking 系统调用
    d.blocking();                 // entersyscall：下一次宿主调用被豁免停车协议
    std::process_sleep_ms(300);   // ← 被豁免的那次调用（窗口在这里）
    d.join();
}
main: () -> int = {
    t := thread::spawn(sleeper);
    while ready.load() == 0 { }   // 握手：sleeper 已就绪
    i: i64 = 0;
    while i < 4 { runtime.debug_gc(); i = i + 1; }
    t.join();
    std::println("blocking_join_ok");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("blocking_join_ok\n") != std::string::npos);
    CUPEL_CHECK(r.stats.stw_runs > 0);
    CUPEL_CHECK(r.stats.stw_max_us < 100'000);
}

// §6.9 entersyscall 边界：窗口只覆盖**紧随其后的那一次**宿主调用；调用返回即
// leavesyscall。这里验证窗口关闭后线程照常访问线性内存/GC 对象（string 存储、
// vector 缓冲）不受影响，且线程正常结束、join 正常返回。
CUPEL_TEST(thread, blocking_window_ends_after_the_call) {
    auto r = run_source(R"(
import std;
shared ready: std::atomic<i64> = 0;
noop: () = { }
sleeper: () = {
    d := thread::spawn(noop);
    d.blocking();
    std::process_sleep_ms(20);    // 被申报的窗口
    d.join();
    // 窗口已关闭：下面照常访问线性内存/GC 对象（string 存储 + vector 缓冲 + println）
    msg: std::string = "after-blocking";
    v: std::vector<i64> = ();
    v.push_back(42);
    std::println("(msg)$ v0=(v[0])$");
    ready.store(1);
}
main: () -> int = {
    t := thread::spawn(sleeper);
    while ready.load() == 0 { }
    t.join();
    std::println("blocking_window_closed_ok");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("after-blocking v0=42\n") != std::string::npos);
    CUPEL_CHECK(r.output.find("blocking_window_closed_ok\n") != std::string::npos);
}
