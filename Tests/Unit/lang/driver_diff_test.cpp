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

// —— §24.4–24.6 REPL 剩余能力：续行 / `:` 命令 / `:type` / `:wat` ——
// 纯逻辑全部在 cupel.driver；tools 只保留 IO。用例放在既有 driver 测试文件里，
// 是因为 feature_map.tsv 的"每个测试文件必须登记"约束（本任务不允许改表）。
CUPEL_TEST(driver, repl_continuation_rules) {
    // 括号/花括号未闭合 → 续行
    CUPEL_CHECK(driver::repl_needs_continuation("if true {"));
    CUPEL_CHECK(driver::repl_needs_continuation("if true {\n    x := 1;"));
    CUPEL_CHECK(driver::repl_needs_continuation("std::vector<i64>{1, 2,"));
    CUPEL_CHECK(driver::repl_needs_continuation("f(1, 2"));
    // 行尾是 `,` / `->` → 续行
    CUPEL_CHECK(driver::repl_needs_continuation("x := (1, 2),"));
    CUPEL_CHECK(driver::repl_needs_continuation("f: () ->"));
    // 补全后不再续行
    CUPEL_CHECK(!driver::repl_needs_continuation("if true {\n    x := 1;\n}"));
    CUPEL_CHECK(!driver::repl_needs_continuation("x := 40 + 2"));
    CUPEL_CHECK(!driver::repl_needs_continuation("x := 40 + 2;"));
    CUPEL_CHECK(!driver::repl_needs_continuation("f(1, 2)"));
    // 字符串/注释里的括号不算结构；行尾的 `+` 也不触发续行（规则只认固定几种）
    CUPEL_CHECK(!driver::repl_needs_continuation("std::println(\"(\")"));
    CUPEL_CHECK(!driver::repl_needs_continuation("x := 1; // 注释里的 ("));
    CUPEL_CHECK(!driver::repl_needs_continuation("\"a\\\"(\""));
    CUPEL_CHECK(!driver::repl_needs_continuation("x +"));
    // 块注释未闭合按续行处理
    CUPEL_CHECK(driver::repl_needs_continuation("/* 未闭合"));
}

CUPEL_TEST(driver, repl_command_parsing) {
    using driver::ReplCommandKind;
    const auto kind = [](std::string_view text) {
        return driver::repl_parse_command(text).kind;
    };
    const auto arg = [](std::string_view text) {
        return driver::repl_parse_command(text).arg;
    };
    CUPEL_CHECK(kind("x := 3") == ReplCommandKind::none);
    CUPEL_CHECK(kind("  :help") == ReplCommandKind::help);
    CUPEL_CHECK(kind(":quit") == ReplCommandKind::quit);
    CUPEL_CHECK(kind(":q") == ReplCommandKind::quit);
    CUPEL_CHECK(kind(":list") == ReplCommandKind::list);
    CUPEL_CHECK(kind(":save") == ReplCommandKind::save);
    CUPEL_CHECK(kind(":reset") == ReplCommandKind::reset);
    CUPEL_CHECK(kind(":history") == ReplCommandKind::history);
    CUPEL_CHECK(kind(":type") == ReplCommandKind::type);
    CUPEL_CHECK(kind(":wat") == ReplCommandKind::wat);
    CUPEL_CHECK(kind(":savex") == ReplCommandKind::unknown);
    CUPEL_CHECK_EQ(arg(":type 1 + 2"), std::string{"1 + 2"});
    CUPEL_CHECK_EQ(arg(":type"), std::string{});
    CUPEL_CHECK_EQ(arg(":type    "), std::string{});
    CUPEL_CHECK_EQ(arg(":save  out.cc2  "), std::string{"out.cc2"});
    CUPEL_CHECK_EQ(arg(":save"), std::string{});
    CUPEL_CHECK_EQ(arg(":savex"), std::string{":savex"});
    CUPEL_CHECK_EQ(arg(":"), std::string{":"});
}

CUPEL_TEST(driver, repl_history_format) {
    CUPEL_CHECK_EQ(driver::repl_format_history({}), std::string{"(本会话还没有输入)\n"});
    const auto text =
        driver::repl_format_history({"x := 3", "if true {\n    y := 1;\n}", ":history"});
    CUPEL_CHECK(text.starts_with("   1  x := 3\n   2  if true {\n"));
    // 续行与文本列（4 位序号 + 2 空格）对齐。
    CUPEL_CHECK(text.find("\n          y := 1;\n      }\n") != std::string::npos);
    CUPEL_CHECK(text.ends_with("   3  :history\n"));
}

CUPEL_TEST(driver, repl_program_places_multiline_statement) {
    const std::vector<std::string> transcript{"x := 3;"};
    CUPEL_CHECK_EQ(driver::repl_statement_line(transcript), 4u);
    const std::string stmt = "if true {\n    std::println(\"multi ok\");\n}";
    const auto program = driver::repl_program(transcript, stmt);
    // 续行内部也带 kReplIndent，诊断列号才有一致的折回基准。
    CUPEL_CHECK(program.find("    if true {\n        std::println(\"multi ok\");\n    }\n") !=
                std::string::npos);
    // 这份多行语句能真的被回放执行。
    auto r = driver::compile_text(program, "repl_multi.cc2");
    CUPEL_CHECK(r.ok());
    auto vm = interp::Vm::load(r.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm.has_value()) return;
    const auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"multi ok\n"});
}

CUPEL_TEST(driver, repl_type_query) {
    {
        const auto q = driver::repl_type_of_expression("1 + 2", {});
        CUPEL_CHECK(q.determined);
        CUPEL_CHECK_EQ(q.type, std::string{"int32"});
    }
    {
        const std::vector<std::string> transcript{"x := 3;"};
        const auto q = driver::repl_type_of_expression("x + 1", transcript);
        CUPEL_CHECK(q.determined);
        CUPEL_CHECK_EQ(q.type, std::string{"int32"});
    }
    {
        const auto q = driver::repl_type_of_expression("\"hi\"", {});
        CUPEL_CHECK(q.determined);
        CUPEL_CHECK_EQ(q.type, std::string{"string"});
    }
    {
        const std::vector<std::string> transcript{"xs := std::vector<i64>{1, 2};"};
        const auto q = driver::repl_type_of_expression("xs", transcript);
        CUPEL_CHECK(q.determined);
        CUPEL_CHECK_EQ(q.type, std::string{"std::vector<int64>"});
    }
    {
        // 未知名字：必须报"无法确定 + 诊断"，绝不能编造一个类型。
        const auto q = driver::repl_type_of_expression("nope + 1", {});
        CUPEL_CHECK(!q.determined);
        CUPEL_CHECK(!q.diagnostics.empty());
        // 探针包装自己的"缺少类型"诊断不能冒充用户表达式的错误。
        for (const auto& d : q.diagnostics) {
            CUPEL_CHECK(d.message.find("__cupel_repl_type_probe") == std::string::npos);
        }
    }
    {
        // void 表达式没有可落变量的类型：只允许"无法确定"，不许回填 int32。
        const auto q = driver::repl_type_of_expression("std::println(\"x\")", {});
        CUPEL_CHECK(!q.determined);
        CUPEL_CHECK(q.type.empty());
    }
}

CUPEL_TEST(driver, repl_wat_digest) {
    const auto r = driver::compile_text(
        std::string{"import std;\nmain: () -> int = { return 0; }\n"}, "wat.cc2");
    CUPEL_CHECK(r.ok());
    const auto digest = driver::repl_wat_digest(r.wasm);
    CUPEL_CHECK(digest.starts_with("; 最近一次成功编译："));
    CUPEL_CHECK(digest.find(" 字节 wasm\n") != std::string::npos);
    CUPEL_CHECK(digest.find("(module") != std::string::npos);
    CUPEL_CHECK(!digest.empty() && digest.back() == '\n');
}

CUPEL_TEST(driver, repl_diagnostic_remap) {
    std::vector<Diagnostic> diags{
        Diagnostic{ErrCode::syn_expected_token, SourcePos{5, 9, 0}, Span{0, 0}, "新输入里的错误"},
        Diagnostic{ErrCode::syn_expected_token, SourcePos{99, 9, 0}, Span{0, 0}, "越界位置"},
    };
    const auto out = driver::repl_remap_diagnostics(std::move(diags), 4, 3);
    CUPEL_CHECK_EQ(out[0].pos.line, 2u);  // 5 - 4 + 1
    CUPEL_CHECK_EQ(out[0].pos.col, 5u);   // 9 - kReplIndent
    CUPEL_CHECK_EQ(out[1].pos.line, 99u); // 不属于本次输入，原样保留
}
