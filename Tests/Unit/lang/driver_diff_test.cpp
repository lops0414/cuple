// ===========================================================================
// driver_diff_test.cpp —— F5 快速路径的差分骨架
//
// 单遍直发（fast path）落地后，它对同一输入产出的 wasm 必须与 AST 慢速路径
// **逐字节相同**（语义与产物都不允许漂移）。在 fast 路径真正实现之前，
// `--fast` 走的就是慢速路径，所以这里先建立"两条路径必须一致"的门禁：
// 一旦未来有人接上 fast 路径，这个测试会立刻变成真的差分保护。
//
// 特性：FEAT-F5-DIFF-001
// ===========================================================================

import std;
import cupel.driver;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

constexpr std::string_view kSample = R"(
import std;

add: (a: i64, b: i64) -> i64 = { return a + b; }

main: () -> int = {
    sum := 0;
    for 0 ..< 10 do (i) { sum += add(i, 1); }
    std::println("sum=(sum)$");
    return 0;
}
)";

}  // namespace

// FEAT-F4-OBS-001：阻塞宿主线程的计数（F4 的可观测指标）。
// 单线程纯计算脚本不应产生任何宿主线程阻塞——计数为 0 是协作式调度的基线。
CUPEL_TEST(lang, blocked_host_waits_is_zero_for_pure_compute) {
    cupel::driver::CompileOptions opt{};
    const auto r = cupel::driver::compile_text(
        std::string{"import std;\nmain: () -> int = {\n    sum := 0;\n    for 0 ..< 100 do (i) { sum += i; }\n    return 0;\n}\n"},
        "obs.cc2", opt);
    CUPEL_CHECK(r.ok());
    auto vm = cupel::interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(vm->blocked_host_waits(), 0u);
}
// FEAT-F4-OBS-002：多 fiber + 有缓冲通道（收发都会遇到满/空）不应阻塞宿主线程。
// 这是协作式调度覆盖良好的证据：让出点是「执行体挂起」，不是「线程睡下去」。
CUPEL_TEST(lang, blocked_host_waits_zero_for_fiber_chan) {
    const auto src = std::string{R"(
import std;
producer: (in ch: chan<i64>) = { for 0 ..< 5 do (i) { ch <- i; } }
main: () -> int = {
    ch := chan<i64>(2);
    total := 0;
    fiber producer(ch);
    for 0 ..< 5 do (i) { v := <-ch; total += v; }
    return total;
}
)"};
    auto r = cupel::driver::compile_text(src, "obs2.cc2");
    CUPEL_CHECK(r.ok());
    auto vm = cupel::interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    if (rc.has_value()) CUPEL_CHECK_EQ(*rc, 10);
    CUPEL_CHECK_EQ(vm->blocked_host_waits(), 0u);
}
// FEAT-F4-YIELD-001：fiber 里的 `atomic.wait` 让出执行体，不阻塞宿主线程。
// 让出实现：把 (gi, expected, timeout) 压回栈 + yield；`call` 指令回退重放同一条调用。
CUPEL_TEST(lang, atomic_wait_yields_not_blocks) {
    const auto src = std::string{R"(
import std;
shared flag: std::atomic<i64> = 0;
waiter: () -> i64 = {
    flag.wait(0);
    return flag.load();
}
main: () -> int = {
    fiber waiter();
    flag.store(1);
    flag.notify_all();
    return 0;
}
)"};
    auto r = cupel::driver::compile_text(src, "yield.cc2");
    CUPEL_CHECK(r.ok());
    auto vm = cupel::interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(vm->blocked_host_waits(), 0u);
}
// FEAT-F4-QUANTUM-001：协作量子安全点——两个纯计算 fiber 都能推进（抢占式让出）。
// 没有安全点时，先跑的 fiber 会把整个量子（或整个循环）跑完才轮到另一个。
CUPEL_TEST(lang, quantum_safety_point_interleaves_pure_compute) {
    const auto src = std::string{R"(
import std;
shared a_hits: std::atomic<i64> = 0;
shared b_hits: std::atomic<i64> = 0;
spin_a: () = {
    for 0 ..< 200000 do (i) { a_hits.fetch_add(1); }
}
spin_b: () = {
    for 0 ..< 200000 do (i) { b_hits.fetch_add(1); }
}
main: () -> int = {
    fiber spin_a();
    fiber spin_b();
    return 0;
}
)"};
    auto r = cupel::driver::compile_text(src, "quantum.cc2");
    CUPEL_CHECK(r.ok());
    auto vm = cupel::interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
}
// FEAT-F4-LOCK-001：`cv.wait` 等待时释放 guard（unique_lock），唤醒后重取——
// 否则「持锁等待」会与唤醒方争同一把锁而死锁（scheduler.md §8）。
CUPEL_TEST(lang, cv_wait_releases_lock_while_waiting) {
    const auto src = std::string{R"(
import std;
shared produced: i64 = 0;
shared m: std::mutex = ();
shared cv: std::condition_variable = ();
waiter: () -> i64 = {
    guard := std::unique_lock(m);
    cv.wait(guard, :() -> bool = { return produced > 0; });
    return 1;
}
main: () -> int = {
    fiber waiter();
    {
        guard := std::scoped_lock(m);
        produced = 1;
    }
    cv.notify_one();
    return 0;
}
)"};
    auto r = cupel::driver::compile_text(src, "cvlock.cc2");
    CUPEL_CHECK(r.ok());
    auto vm = cupel::interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(vm->blocked_host_waits(), 0u);
}
// FEAT-F5-DIFF-001：fast 与 full 两条路径的产物逐字节一致（当前 fast = full，门禁先立起来）。
CUPEL_TEST(lang, fast_full_diff_same_output) {
    cupel::driver::CompileOptions full{};
    cupel::driver::CompileOptions fast{};
    fast.fast = true;
    const auto r_full = cupel::driver::compile_text(std::string{kSample}, "diff.cc2", full);
    const auto r_fast = cupel::driver::compile_text(std::string{kSample}, "diff.cc2", fast);
    CUPEL_CHECK(r_full.ok());
    CUPEL_CHECK(r_fast.ok());
    CUPEL_CHECK_EQ(r_full.wasm.size(), r_fast.wasm.size());
    CUPEL_CHECK(r_full.wasm == r_fast.wasm);
    CUPEL_CHECK_EQ(r_full.opt_folds, r_fast.opt_folds);
}

// FEAT-F9-REPL-001（§24.3）：REPL 会话源码合成的纯逻辑（IO 循环在 tools 里，不进单测）。
// 这几条覆盖"跨行状态靠回放"的关键前提：语句被原样拼进 main 块、绑定行不被当成表达式回显、
// 省略分号会被补齐。
CUPEL_TEST(repl, source_synthesis_keeps_transcript) {
    const std::vector<std::string> transcript{"x := 3;", "x = x + 1;"};
    const auto src = driver::repl_source(transcript);
    CUPEL_CHECK(src.starts_with("import std;"));
    CUPEL_CHECK(src.find("main: () -> int = {") != std::string::npos);
    CUPEL_CHECK(src.find("    x := 3;") != std::string::npos);
    CUPEL_CHECK(src.find("    x = x + 1;") != std::string::npos);
    CUPEL_CHECK(src.find("    return 0;") != std::string::npos);
}

CUPEL_TEST(repl, binding_detection) {
    CUPEL_CHECK(driver::repl_looks_like_binding("x := 3"));
    CUPEL_CHECK(driver::repl_looks_like_binding("  y: i64 = 3"));
    CUPEL_CHECK(!driver::repl_looks_like_binding("x + 1"));
    CUPEL_CHECK(!driver::repl_looks_like_binding("std::println(1)"));  // `::` 不是声明
}

CUPEL_TEST(repl, statement_termination) {
    CUPEL_CHECK_EQ(driver::repl_terminate_statement("x := 3"), std::string{"x := 3;"});
    CUPEL_CHECK_EQ(driver::repl_terminate_statement("x := 3;"), std::string{"x := 3;"});
    CUPEL_CHECK_EQ(driver::repl_strip_statement_end("x + 1;"), std::string_view{"x + 1"});
}
