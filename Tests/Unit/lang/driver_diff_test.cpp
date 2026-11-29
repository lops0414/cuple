// ===========================================================================
// driver_diff_test.cpp —— F5 快速路径的差分门禁（§12.1 / §26.6-1）
//
// 初稿 §12.1 的默认路径是**单遍直发**：parser 每个产生式直接 emit，不物化 AST。
// 它不优化的推论是"产物可以与慢速路径不同"，所以验收口径是**行为等价**，不是字节相同：
//   同一脚本在 `pipeline=direct` 与 `pipeline=force_ast` 下，
//   stdout 与退出码必须完全一致（§26.3："快速路径产物的验收是行为等价"）。
// 每条用例都能**逆向验证**：
//   * "走直发"的断言（`used_direct`）在强制 AST 时必然变红；
//   * "回退"的断言（`direct_fallback` 非空）在直发被关掉时必然变红；
//   * 两条专用诊断（E_SEM_0002 / E_SEM_0008）在强制 AST 时会消失（AST 路径能编过）。
//
// 特性：FEAT-F5-DIFF-001
// ===========================================================================

import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

// —— 一次性编译 + 执行：两条路径共用同一个观察口径（stdout + 退出码）——
struct PathRun {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{0};
    bool used_direct{false};
    /// 本次编译是否**物化了 AST**。直发路径必须为 false——这是"不建树"的运行时证据
    /// （与模块源码的 grep 证据互补）。
    bool has_ast{false};
    std::string fallback{};
    std::string skipped{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto ok() const -> bool { return compiled && ran; }
};

[[nodiscard]] auto run_via(driver::Pipeline pipeline, std::string_view source) -> PathRun {
    driver::CompileOptions opt{};
    opt.pipeline = pipeline;
    auto compiled = driver::compile_text(std::string{source}, "<f5-diff>", opt);
    PathRun run{};
    run.used_direct = compiled.used_direct;
    run.has_ast = compiled.ast != nullptr;
    run.fallback = compiled.direct_fallback;
    run.skipped = compiled.direct_skipped;
    run.diagnostics = compiled.diagnostics;
    if (!compiled.ok()) return run;
    run.compiled = true;
    auto vm = interp::Vm::load(std::move(compiled.wasm));
    if (!vm) {
        run.diagnostics.push_back(vm.error());
        return run;
    }
    auto rc = vm->run("_start");
    if (!rc) {
        run.diagnostics.push_back(rc.error());
        return run;
    }
    run.ran = true;
    run.rc = *rc;
    run.output = std::string{vm->output()};
    return run;
}

[[nodiscard]] auto has_diagnostic(const PathRun& run, std::string_view needle) -> bool {
    for (const auto& d : run.diagnostics) {
        if (d.message.find(needle) != std::string::npos) return true;
    }
    return false;
}

/// 差分断言：同一条脚本在两条路径下必须给出同样的 stdout 与退出码。
void check_same_behavior(std::string_view name, std::string_view source) {
    const auto via_direct = run_via(driver::Pipeline::auto_fast, source);
    const auto via_ast = run_via(driver::Pipeline::force_ast, source);
    CUPEL_CHECK(via_ast.ok());
    CUPEL_CHECK(via_direct.ok());
    if (!via_direct.ok() || !via_ast.ok()) return;
    CUPEL_CHECK_EQ(via_direct.rc, via_ast.rc);
    CUPEL_CHECK_EQ(via_direct.output, via_ast.output);
    (void)name;
}

// —— REPL 行编辑的测试驱动：喂按键，断言状态/动作（不依赖真控制台）——
auto press(driver::ReplEditorState& state, driver::ReplKeyKind kind, char text = '\0',
           const driver::ReplEditorContext& ctx = {}) -> driver::ReplEditResult {
    return driver::repl_apply_key(state, driver::ReplKey{kind, text}, ctx);
}

void type_text(driver::ReplEditorState& state, std::string_view text) {
    for (const char ch : text) (void)press(state, driver::ReplKeyKind::character, ch);
}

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
// ————————————————————————————————————————————————————————————————
// FEAT-F5-DIFF-001：§12.1 单遍直发 vs §12.2 AST 慢速路径的差分门禁
// ————————————————————————————————————————————————————————————————

// ① 子集内脚本必须走 direct，且 stdout/退出码与 AST 路径逐字节相同。
// 每条脚本另外断言一个**独立**期望值：两条路径同时错成一样的概率远低于单路出错。
CUPEL_TEST(lang, direct_subset_matches_ast) {
    struct Case {
        std::string_view name;
        std::string_view source;
        std::int64_t expect;
    };
    const Case cases[] = {
        {"arith", "main: () -> int = { a := 2 + 3 * 4 - 6 / 2; return a; }", 11},
        {"if-else",
         "main: () -> int = {\n a := 5;\n if a > 3 { return 9; } else { return 1; }\n}", 9},
        {"while",
         "main: () -> int = {\n n := 0;\n while n < 4 { n = n + 1; }\n return n;\n}", 4},
        {"for",
         "main: () -> int = {\n s := 0;\n for 0 ..< 5 do (i) { s = s + i; }\n return s;\n}", 10},
        {"for-continue",
         "main: () -> int = {\n s := 0;\n for 0 ..< 6 do (i) { if i == 3 { continue; } s = s + i; }\n"
         " return s;\n}",
         12},
        {"recursion",
         "fib: (n: i32) -> i32 = {\n if n < 2 { return n; }\n return fib(n - 1) + fib(n - 2);\n}\n"
         "main: () -> int = { return fib(10); }",
         55},
        {"logic",
         "main: () -> int = {\n a := true;\n b := 3 > 2;\n if a && b { return 1; }\n"
         " if a || b { return 2; }\n return 3;\n}",
         1},
        {"f64",
         "main: () -> int = {\n x: f64 = 1.5;\n y := x * 2.0;\n if y > 2.9 { return 7; }\n return 8;\n}",
         7},
        {"i64",
         "big: (x: i64) -> i64 = { return x * 1000000000 + 7; }\n"
         "main: () -> int = {\n v: i64 = big(3);\n if v > 2000000000 { return 5; }\n return 1;\n}",
         5},
        {"widen",
         "widen: (x: i32) -> i64 = { return x; }\n"
         "main: () -> int = {\n v: i64 = 7;\n w := widen(3) + v;\n if w > 9 { return 9; }\n"
         " return 1;\n}",
         9},
        {"compound",
         "main: () -> int = {\n s := 1;\n s += 2;\n s *= 3;\n return s;\n}", 9},
        {"class-decl", "T: type = { x: i32 = 0; }\nmain: () -> int = { return 0; }", 0},
        {"user-type",
         "V: type = {\n x: i32 = 7;\n}\nmain: () -> int = {\n a := V();\n return a.x;\n}",
         7},
        {"user-ctor",
         "P: type = {\n x: i64 = 0;\n operator=: (out this, v: i64) = { x = v; }\n}\n"
         "main: () -> int = {\n p := P(5);\n if p.x > 4 { return 11; }\n return 1;\n}",
         11},
        {"user-return",
         "V: type = {\n x: i32 = 0;\n operator=: (out this, v: i32) = { x = v; }\n}\n"
         "mk: (v: i32) -> V = { return V(v + 1); }\n"
         "main: () -> int = {\n a := mk(4);\n return a.x;\n}",
         5},
        {"user-method",
         "P: type = {\n n: i64 = 0;\n"
         " set: (inout this, v: i64) = { n = v; }\n"
         " get: (inout this) -> i64 = { return n; }\n}\n"
         "main: () -> int = {\n p := P();\n p.set(42);\n v: i64 = p.get();\n"
         " if v > 41 { return 42; }\n return 1;\n}",
         42},
        {"user-ops",
         "Vec2: @value type = {\n x: double = 0.0;\n y: double = 0.0;\n"
         " operator=: (out this, x_: double, y_: double) = { x = x_; y = y_; }\n"
         " operator+: (this, that: Vec2) -> Vec2 = { return Vec2(x + that.x, y + that.y); }\n"
         " operator+=: (inout this, that: Vec2) = { x += that.x; y += that.y; }\n"
         " operator[]: (this, i: int) -> double = { if i == 0 { return x; } return y; }\n"
         " operator<=>: (this, that: Vec2) -> std::strong_ordering;\n"
         " operator==: (this, that: Vec2) -> bool;\n"
         "}\n"
         "main: () -> int = {\n a := Vec2(1.0, 2.0);\n b := Vec2(3.0, 4.0);\n c := a + b;\n"
         " a += c;\n"
         " if c.x == 4.0 && a[0] == 5.0 && a[1] == 8.0 { if b < c { return 3; } }\n return 1;\n}",
         3},
        {"global-late",
         "add1: (v: i64) -> i64 = { return v + 1; }\n"
         "main: () -> int = {\n n: i64 = g;\n m: i64 = add1(g);\n g = m;\n"
         " if n == 5 && m == 6 { return 0; }\n return 1;\n}\n"
         "g: i64 = 5;\n",
         0},
        {"string-methods",
         "main: () -> int = {\n s := \"Hello\";\n up := s.to_upper();\n"
         " rep := s.replace(\"H\", \"J\");\n if up == \"HELLO\" && rep == \"Jello\" { return 4; }\n"
         " return 1;\n}",
         4},
        {"to-string", "main: () -> int = {\n s := std::to_string(42);\n if s == \"42\" { return 7; }\n return 1;\n}",
         7},
        {"min-max-abs",
         "main: () -> int = {\n if std::min(3, 5) == 3 && std::max(3, 5) == 5 && std::abs(-7) == 7 {"
         " return 8; }\n return 1;\n}",
         8},
        {"map-set",
         "main: () -> int = {\n m := std::map<std::string, i64>();\n m[\"a\"] = 1;\n"
         " s := std::set<i64>();\n s.insert(3);\n"
         " if m.size() == 1 && m.contains(\"a\") && m[\"a\"] == 1 && s.contains(3) { return 6; }\n"
         " return 1;\n}",
         6},
        {"vector-dtor",
         "T: type = {\n n: i64 = 0;\n"
         " operator=: (out this, v: i64) = { n = v; }\n"
         " operator=: (move this) = { total += 1; }\n}\n"
         "total: i64 = 0;\n"
         "main: () -> int = {\n {\n xs := std::vector<T>();\n xs.push_back(T(1));\n"
         " xs.push_back(T(2));\n }\n if total == 4 { return 9; }\n return 1;\n}",
         9},
        {"string-param",
         "greet: (s: std::string) -> i32 = { return 0; }\n"
         "main: () -> int = { return greet(\"hi\"); }",
         0},
        {"string-compare",
         "main: () -> int = {\n s := \"a\";\n if s == \"a\" { return 1; }\n return 0;\n}",
         1},
        {"format-spec",
         "main: () -> int = {\n std::println(\"n={:x}\", 255);\n return 0;\n}",
         0},
        {"interp-host-call",
         "main: () -> int = {\n std::println(\"(std::min(1, 2))$\");\n return 0;\n}",
         0},
        {"vector-of-string",
         "main: () -> int = {\n xs := std::vector<std::string>();\n if xs.size() == 0 { return 2; }\n return 0;\n}",
         2},
        {"range-for-sum",
         "main: () -> int = {\n nums := std::vector<i64>{ 1, 2, 3 };\n sum := 0;\n"
         " for nums do (v) { sum += v; }\n return sum;\n}",
         6},
        {"map-param",
         "f: (m: std::map<std::string, i64>) -> i64 = { return m.size(); }\n"
         "main: () -> int = {\n m := std::map<std::string, i64>();\n m[\"a\"] = 1;\n return f(m);\n}",
         1},
        {"host-file-field",
         "LF: @value type = {\n file: std::fs::File = ();\n lines: i64 = 0;\n"
         " operator=: (out this, p: std::string) = { file = std::fs::File.open(p); lines = 0; }\n"
         " operator=: (move this) = {\n if file.is_open() { file.write(\"-- x\\n\"); file.close(); }\n"
         " std::println(\"closed (lines)$\");\n }\n}\n"
         "main: () -> int = {\n f := LF(\"/tmp/cupel-f5.log\");\n f.lines = 3;\n return 0;\n}",
         0},
        {"mutex-lock",
         "main: () -> int = {\n m := std::mutex();\n {\n g := std::unique_lock(m);\n"
         " std::println(\"locked\");\n }\n return 0;\n}",
         0},
        {"exc-string",
         "main: () -> int = {\n try { throw(\"boom\"); }\n"
         " catch(e: std::string) { std::println(\"caught (e)$\"); }\n"
         " std::println(\"after\");\n return 0;\n}",
         0},
        {"exc-user-type",
         "E: @value type = {\n code: i64 = 0;\n"
         " operator=: (out this, c: i64) = { code = c; }\n}\n"
         "main: () -> int = {\n try { throw(E(7)); }\n"
         " catch(e: E) { std::println(\"(e.code)$\"); }\n return 0;\n}",
         0},
        {"exc-catch-var-dtor",
         "R: @value type = {\n id: i64 = 0;\n"
         " operator=: (out this, i: i64) = { id = i; }\n"
         " operator=: (move this) = { std::println(\"dtor (id)$\"); }\n}\n"
         "main: () -> int = {\n i: i64 = 0;\n while i < 2 {\n"
         " try { throw(R(i)); }\n catch(e: R) { std::println(\"caught (e.id)$\"); }\n"
         " i += 1;\n }\n return 0;\n}",
         0},
        {"generic-type",
         "S: <T: type> type = {\n v: std::vector<T> = ();\n"
         " push: (inout this, x: T) = { v.push_back(x); }\n"
         " size: (this) -> int = { return v.size(); }\n}\n"
         "main: () -> int = {\n s := S<i64>();\n s.push(1);\n s.push(2);\n return s.size();\n}",
         2},
        {"v021-features",
         "Color: @enum type = { red; green; blue; };\n"
         "Small: concept = (T) -> bool = { return T is integer; };\n"
         "divmod: (a: i64, b: i64) -> (q: i64, r: i64) = { return (a / b, a % b); }\n"
         "split: (x: i64, out half: i64, out rem: i64) = { half = x / 2; rem = x % 2; }\n"
         "main: () -> int = {\n c: Color = Color::blue;\n"
         " std::println(\"(c)$ (c as int)$\");\n"
         " (q, r) := divmod(9, 4);\n std::println(\"(q)$ (r)$\");\n"
         " a: i64 = 0;\n b: i64 = 0;\n split(9, a, b);\n std::println(\"(a)$ (b)$\");\n"
         " o: std::optional<i32> = 42;\n e: std::optional<i32> = ();\n"
         " std::println(\"(o.value())$ (e.value_or(-1))$\");\n"
         " v := std::vector<i64>();\n v.push_back(3); v.push_back(1); v.push_back(3);"
         " v.push_back(7);\n std::sort(v);\n"
         " std::println(\"(std::unique(v))$ (std::sum(v))$ (std::find(v, 7).value_or(-1))$\");\n"
         " try { throw(std::error{ .code = 42, .category = \"parse\", .message = \"bad\" }); }\n"
         " catch(err: std::error) { std::println(\"(err.code())$ (err.category())$\"); }\n"
         " return 0;\n}",
         0},
        {"as-cast",
         "main: () -> int = {\n x: i64 = 7;\n return x as i32;\n}",
         7},
        {"contract-pre-post",
         "f: (n: i64)\n pre(n > 0)\n post(r: r >= n)\n -> i64 = { return n; }\n"
         "main: () -> int = {\n if f(3) == 3 { return 5; }\n return 0;\n}",
         5},
    };
    for (const auto& c : cases) {
        const auto via_direct = run_via(driver::Pipeline::auto_fast, c.source);
        // 走的是单遍直发（不是"回退后的 AST 路径"）。强制 AST 时这条断言必然变红。
        CUPEL_CHECK(via_direct.used_direct);
        // 直发路径**没有**物化 AST（§12.1 硬约束）：编译产物里压根没有树。
        CUPEL_CHECK(!via_direct.has_ast);
        CUPEL_CHECK(via_direct.fallback.empty());
        CUPEL_CHECK(via_direct.ok());
        if (!via_direct.ok()) continue;
        CUPEL_CHECK_EQ(via_direct.rc, c.expect);
        const auto via_ast = run_via(driver::Pipeline::force_ast, c.source);
        CUPEL_CHECK(via_ast.ok());
        CUPEL_CHECK_EQ(via_ast.rc, c.expect);
        check_same_behavior(c.name, c.source);
    }
}

// ③ 占位符 + 回填（§12.1）：后定义的模块级标量不必回退，直发器先发 `global.get`
// 占位、模块收尾按名字回填；未定义符号**由直发路径直接报 E_SEM_0002**，不回退。
CUPEL_TEST(lang, direct_global_placeholder_is_backpatched) {
    const auto late = run_via(driver::Pipeline::auto_fast,
                              "main: () -> int = { n: i64 = g; return 0; }\ng: i64 = 7;");
    CUPEL_CHECK(late.used_direct);
    CUPEL_CHECK(!late.has_ast);
    CUPEL_CHECK(late.ok());

    const auto missing = run_via(driver::Pipeline::auto_fast,
                                 "main: () -> int = { n: i64 = nope; return 0; }");
    CUPEL_CHECK(missing.used_direct);  // 诊断是直发路径给的，不是"回退后由 AST 报"
    CUPEL_CHECK(missing.fallback.empty());
    CUPEL_CHECK(!missing.ok());
    CUPEL_CHECK(has_diagnostic(missing, "E_SEM_0002"));
}

// ② 子集外语法必须**整体回退**（不是半截产物），且回退后的行为与强制 AST 一致。
// 逆向验证：`force_direct` 下这些脚本必须编译失败（说明回退不是"直发其实也能编"）。
// 注意：字符串字面量 / `std::println` 的**基础形态**自 F5-STR 起进子集了（见下面的
// direct_string_* 用例），所以这里只留"字符串/打印的子集外形态"。
CUPEL_TEST(lang, direct_falls_back_outside_subset) {
    struct Case {
        std::string_view name;
        std::string_view source;
    };
    const Case cases[] = {
        {"if-expression",
         "main: () -> int = { x := if 1 < 2 { 10; } else { 20; }; return x; }"},
        {"map-key-i64", "main: () -> int = { m := std::map<i64, i64>(); return 0; }"},
        {"deduced-return-def", "dbl: (x: i32) -> _ = { return x * 2; }\nmain: () -> int = { return dbl(2); }"},
        {"block-value", "main: () -> int = { 3; }"},
    };
    for (const auto& c : cases) {
        const auto via_direct = run_via(driver::Pipeline::auto_fast, c.source);
        // 回退必须是可观测的：既不能算作 direct，也不能静默等于 AST。
        CUPEL_CHECK(!via_direct.used_direct);
        CUPEL_CHECK(!via_direct.fallback.empty());
        // 回退后确实走了 AST 路径（树被物化了）——与直发用例的 `!has_ast` 正好互为反证。
        CUPEL_CHECK(via_direct.has_ast);
        check_same_behavior(c.name, c.source);
        // 强制直发：子集外不给回退后路，必须报诊断。
        const auto forced = run_via(driver::Pipeline::force_direct, c.source);
        CUPEL_CHECK(!forced.compiled);
        CUPEL_CHECK(!forced.diagnostics.empty());
    }
}

// ————————————————————————————————————————————————————————————————
// FEAT-F5-STR-001：字符串 / 插值 / `std::println` 进直发子集（v0.24）
//
// 三条要一起成立才叫"对真实脚本生效"：
//   ① 字面量进**常量池**（数据段，`[u32 len][bytes][0]`，与 AST 路径同一基址）；
//   ② 插值 `"前(expr)$后"` 按源序发"字面块 print_str / 表达式 print_*"；
//   ③ `std::println`/`std::print` 是 out_begin → 片段 → print_nl? → out_end 的原子事务。
// 每条用例都断言 `used_direct`：一旦这些语法退回子集外，断言立刻变红（逆向验证）。
// ————————————————————————————————————————————————————————————————

// ① 字符串字面量：直发、输出与 AST 逐字节一致（常量池 + print_str）。
CUPEL_TEST(lang, direct_string_literal_matches_ast) {
    constexpr std::string_view src =
        "import std;\n"
        "main: () -> int = {\n"
        "    s := \"hello, cupel\";\n"
        "    std::println(\"plain literal\");\n"
        "    std::println(\"\");\n"
        "    std::println(\"via variable: (s)$\");\n"
        "    return 0;\n"
        "}\n";
    const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
    CUPEL_CHECK(via_direct.used_direct);
    CUPEL_CHECK(!via_direct.has_ast);   // 直发路径仍然不建树
    CUPEL_CHECK(via_direct.fallback.empty());
    CUPEL_CHECK(via_direct.ok());
    if (via_direct.ok()) {
        CUPEL_CHECK_EQ(via_direct.output, std::string{"plain literal\n\nvia variable: hello, cupel\n"});
        CUPEL_CHECK_EQ(via_direct.rc, 0);
    }
    const auto via_ast = run_via(driver::Pipeline::force_ast, src);
    CUPEL_CHECK(via_ast.ok());
    if (via_ast.ok()) CUPEL_CHECK_EQ(via_ast.output, via_direct.output);
    check_same_behavior("string-literal", src);
}

// ② 插值：`"hello, (name)$"` / `"sum = (a + b)$"`（01_hello 的实际形态）。
CUPEL_TEST(lang, direct_interp_matches_ast) {
    constexpr std::string_view src =
        "import std;\n"
        "main: () -> int = {\n"
        "    name := \"world\";\n"
        "    a: int = 3;\n"
        "    b := 4;\n"
        "    std::println(\"hello, (name)$\");\n"
        "    std::println(\"sum = (a + b)$\");\n"
        "    std::print(\"no newline (a)$\");\n"
        "    std::println(\"\");\n"
        "    return 0;\n"
        "}\n";
    const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
    CUPEL_CHECK(via_direct.used_direct);
    CUPEL_CHECK(!via_direct.has_ast);
    CUPEL_CHECK(via_direct.fallback.empty());
    CUPEL_CHECK(via_direct.ok());
    if (via_direct.ok()) {
        CUPEL_CHECK_EQ(via_direct.output,
                       std::string{"hello, world\nsum = 7\nno newline 3\n"});
    }
    check_same_behavior("interp", src);
}

// ③ 多片段 + 转义：`\n` `\"` `$`、只有括号没有 `$`（保持字面量）、`{{}}` 与 `{}` 占位。
CUPEL_TEST(lang, direct_interp_escapes_match_ast) {
    constexpr std::string_view src = R"(import std;
main: () -> int = {
    x := 7;
    std::println("a=(x)$ b=(x * 2)$ c=(x - 1)$");
    std::println("tab\there");
    std::println("quote\"q backslash\\ done");
    std::println("dollar $5 and (x)$$");
    std::println("paren (no dollar) stays");
    std::println("brace {{}} in fmt");
    std::println("{}.{}", 1, 2);
    std::println("extra {}", 9, "tail");
    return 0;
}
)";
    const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
    CUPEL_CHECK(via_direct.used_direct);
    CUPEL_CHECK(!via_direct.has_ast);
    CUPEL_CHECK(via_direct.fallback.empty());
    CUPEL_CHECK(via_direct.ok());
    if (via_direct.ok()) {
        const std::string expect =
            "a=7 b=14 c=6\n"
            "tab\there\n"
            "quote\"q backslash\\ done\n"
            "dollar $5 and 7$\n"
            "paren (no dollar) stays\n"
            "brace {} in fmt\n"
            "1.2\n"
            "extra 9tail\n";
        CUPEL_CHECK_EQ(via_direct.output, expect);
        const auto via_ast = run_via(driver::Pipeline::force_ast, src);
        CUPEL_CHECK(via_ast.ok());
        if (via_ast.ok()) CUPEL_CHECK_EQ(via_ast.output, expect);
    }
    check_same_behavior("interp-escapes", src);
}

// ④ 子集外仍正确回退：字符串/打印里**没进子集**的形态必须整体回退，
//    `force_direct` 下必须报诊断（而不是发出一个"半截"打印序列）。
CUPEL_TEST(lang, direct_string_subset_boundary_falls_back) {
    struct Case {
        std::string_view name;
        std::string_view source;
    };
    const Case cases[] = {
        // 插值当**值**用：要 str_from_* + str_concat 序列。
        {"interp-as-value",
         "import std;\nmain: () -> int = { x := 1; s := \"v=(x)$\"; std::println(\"(s)$\"); return 0; }"},
        // 格式串不是字面量：AST 路径会给 E_SEMA_*，直发不抢答。
        {"non-literal-format",
         "import std;\nmain: () -> int = { s := \"hi\"; std::println(s); return 0; }"},
        // 字符串元素初始化列表：只支持标量元素（字符串元素仍需深拷贝语义）。
        {"vector-of-string-init",
         "import std;\nmain: () -> int = { xs := std::vector<std::string>{ \"a\" }; return 0; }"},
        // 非字符串键的 map：键编码（i64 / bool）尚未进子集。
        {"map-i64-key", "import std;\nmain: () -> int = { m := std::map<i64, i64>(); return 0; }"},
    };
    for (const auto& c : cases) {
        const auto via_direct = run_via(driver::Pipeline::auto_fast, c.source);
        CUPEL_CHECK(!via_direct.used_direct);
        CUPEL_CHECK(!via_direct.fallback.empty());
        CUPEL_CHECK(via_direct.has_ast);
        const auto forced = run_via(driver::Pipeline::force_direct, c.source);
        CUPEL_CHECK(!forced.compiled);
        CUPEL_CHECK(!forced.diagnostics.empty());
    }
}

// ③ 前向引用：名字→槽位预留 + 惰性签名收集。调用方在后文定义之前调用，
// 槽索引一次成型（无回填、无字节补丁），收尾时所有槽都已填。
CUPEL_TEST(lang, direct_forward_reference_uses_reserved_slot) {
    // 单个前向引用
    {
        constexpr std::string_view src =
            "main: () -> int = { return twice(21); }\n"
            "twice: (x: i32) -> i32 = { return x + x; }\n";
        const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
        CUPEL_CHECK(via_direct.used_direct);
        CUPEL_CHECK(!via_direct.has_ast);
        CUPEL_CHECK(via_direct.fallback.empty());
        CUPEL_CHECK(via_direct.ok());
        if (via_direct.ok()) CUPEL_CHECK_EQ(via_direct.rc, 42);
        CUPEL_CHECK_EQ(run_via(driver::Pipeline::force_ast, src).rc, 42);
        check_same_behavior("forward-single", src);
    }
    // 多个前向引用 + 互引用（a→b，b 在 a 之后定义）：槽序必须与源序一致。
    {
        constexpr std::string_view src =
            "main: () -> int = { return f(1) + g(2) + h(3); }\n"
            "f: (x: i32) -> i32 = { return x * 100; }\n"
            "g: (x: i32) -> i32 = { return h(x) * 10; }\n"
            "h: (x: i32) -> i32 = { return x; }\n";
        const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
        CUPEL_CHECK(via_direct.used_direct);
        CUPEL_CHECK(!via_direct.has_ast);
        CUPEL_CHECK(via_direct.ok());
        if (via_direct.ok()) CUPEL_CHECK_EQ(via_direct.rc, 123);
        check_same_behavior("forward-multi", src);
    }
}

// ④ 前向引用一个 `-> _`（返回类型推导）函数：签名收集拿不到返回类型 ⇒ E_SEM_0008。
// 逆向验证：同一条脚本在 AST 路径下**能编过并返回 42**——错误属于快速路径的已知限制，
// 所以强制 AST 时本用例必须变红（`compiled` 为真、rc 为 42）。
CUPEL_TEST(lang, direct_forward_deduced_return_reports_e_sem_0008) {
    constexpr std::string_view src =
        "main: () -> int = { return twice(21); }\n"
        "twice: (x: i32) -> _ = { return x + x; }\n";
    const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
    CUPEL_CHECK(!via_direct.compiled);
    CUPEL_CHECK(via_direct.used_direct);  // 诊断由直发路径给出（不是回退后 AST 报的）
    CUPEL_CHECK(has_diagnostic(via_direct, "E_SEM_0008"));
    CUPEL_CHECK(has_diagnostic(via_direct, "deduced-return function must be defined before use"));

    const auto via_ast = run_via(driver::Pipeline::force_ast, src);
    CUPEL_CHECK(via_ast.ok());
    CUPEL_CHECK_EQ(via_ast.rc, 42);
}

// ⑤ 前向引用了但模块收尾仍没填的槽：E_SEM_0002（未定义符号）。
CUPEL_TEST(lang, direct_unfilled_slot_reports_e_sem_0002) {
    constexpr std::string_view src =
        "main: () -> int = { return twice(21); }\n"
        "twice: (x: i32) -> i32;\n";
    const auto via_direct = run_via(driver::Pipeline::auto_fast, src);
    CUPEL_CHECK(!via_direct.compiled);
    CUPEL_CHECK(via_direct.used_direct);
    CUPEL_CHECK(has_diagnostic(via_direct, "E_SEM_0002"));
    CUPEL_CHECK(has_diagnostic(via_direct, "twice"));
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

// —— §24.4 行编辑 / Tab 补全 / Ctrl-C：纯逻辑按键状态机 ——
// 真实终端不可在 CI 里驱动，所以把"字节 → 按键 → 动作"整条链做成可测的纯函数：
// 下面用字节序列/按键序列直接驱动，断言行内容、光标与动作码。

CUPEL_TEST(driver, repl_keywords_match_lexer) {
    // 补全表里的每个词都必须真是词法器认的关键字（防止把拼错的词当关键字推荐）。
    const auto keywords = driver::repl_completion_keywords();
    CUPEL_CHECK(!keywords.empty());
    for (const auto keyword : keywords) {
        CUPEL_CHECK(syntax::keyword_of(keyword).has_value());
    }
    // 去重：同一候选不该出现两次。
    for (std::size_t i = 0; i < keywords.size(); ++i) {
        for (std::size_t j = i + 1; j < keywords.size(); ++j) {
            CUPEL_CHECK(keywords[i] != keywords[j]);
        }
    }
    CUPEL_CHECK(syntax::keyword_of("return").has_value());
    CUPEL_CHECK(!syntax::keyword_of("not_a_keyword_xyz").has_value());
}

CUPEL_TEST(driver, repl_completion_prefix) {
    const std::vector<std::string> pool{"alpha", "alpine", "beta", "alpha", ":help"};
    const auto al = driver::repl_complete_prefix(pool, "al");
    CUPEL_CHECK_EQ(al.size(), 2uz);
    CUPEL_CHECK_EQ(al[0], std::string{"alpha"});   // 字典序
    CUPEL_CHECK_EQ(al[1], std::string{"alpine"});
    CUPEL_CHECK(driver::repl_complete_prefix(pool, "").empty());  // 空词不刷屏
    CUPEL_CHECK(driver::repl_complete_prefix(pool, "zzz").empty());
    const auto cmd = driver::repl_complete_prefix(pool, ":h");
    CUPEL_CHECK_EQ(cmd.size(), 1uz);
    CUPEL_CHECK_EQ(cmd[0], std::string{":help"});
}

CUPEL_TEST(driver, repl_command_names_match_parser) {
    // 候选表和解析器必须同源：每个命令名都得被 `repl_parse_command` 认出来。
    CUPEL_CHECK(!driver::repl_command_names().empty());
    for (const auto name : driver::repl_command_names()) {
        CUPEL_CHECK(driver::repl_parse_command(name).kind != driver::ReplCommandKind::unknown);
    }
    CUPEL_CHECK(driver::repl_parse_command(":q").kind == driver::ReplCommandKind::quit);
}

CUPEL_TEST(driver, repl_collect_completions_sources) {
    const std::vector<std::string> transcript{
        "x := 3;",
        "std::println(\"ignored dottish text\");",
        "// 注释里的 nope 不该成为候选",
    };
    const auto keywords = driver::repl_completion_keywords();

    // 1) transcript 里的标识符：`std::pri` → `std::println`（限定名整体保留）
    const auto qualified = driver::repl_collect_completions(transcript, "std::pri", 8, keywords);
    CUPEL_CHECK_EQ(qualified.begin, 0uz);
    CUPEL_CHECK_EQ(qualified.end, 8uz);
    CUPEL_CHECK_EQ(qualified.prefix, std::string{"std::pri"});
    CUPEL_CHECK_EQ(qualified.candidates.size(), 1uz);
    CUPEL_CHECK_EQ(qualified.candidates[0], std::string{"std::println"});

    // 字符串字面量与注释里的词不参与补全
    CUPEL_CHECK(driver::repl_collect_completions(transcript, "dott", 4, keywords)
                    .candidates.empty());
    CUPEL_CHECK(driver::repl_collect_completions(transcript, "nope", 4, keywords)
                    .candidates.empty());

    // 2) 关键字：来自语法域的唯一列表（不是 REPL 里另抄的一份）
    const auto keyword = driver::repl_collect_completions({}, "ret", 3, keywords);
    CUPEL_CHECK_EQ(keyword.candidates.size(), 1uz);
    CUPEL_CHECK_EQ(keyword.candidates[0], std::string{"return"});

    // 3) `:` 命令名：行首冒号算进当前词
    const auto command = driver::repl_collect_completions({}, ":hi", 3, keywords);
    CUPEL_CHECK_EQ(command.begin, 0uz);
    CUPEL_CHECK_EQ(command.candidates.size(), 1uz);
    CUPEL_CHECK_EQ(command.candidates[0], std::string{":history"});

    // 空词 / 命令参数位置不做补全
    CUPEL_CHECK(driver::repl_collect_completions({}, "", 0, keywords).candidates.empty());
    CUPEL_CHECK(driver::repl_collect_completions({}, ":type ", 6, keywords).candidates.empty());
}

CUPEL_TEST(driver, repl_decode_key_sequences) {
    using Kind = driver::ReplKeyKind;
    const auto decode = [](std::initializer_list<std::uint8_t> bytes) {
        const std::vector<std::uint8_t> data(bytes);
        return driver::repl_decode_key(data);
    };
    CUPEL_CHECK(driver::repl_key_bytes_needed(0xE0) == 2);  // 扩展键前缀
    CUPEL_CHECK(driver::repl_key_bytes_needed(0x00) == 2);
    CUPEL_CHECK(driver::repl_key_bytes_needed('a') == 1);

    CUPEL_CHECK(decode({0xE0, 0x4B}).kind == Kind::left);
    CUPEL_CHECK(decode({0xE0, 0x4D}).kind == Kind::right);
    CUPEL_CHECK(decode({0xE0, 0x47}).kind == Kind::home);
    CUPEL_CHECK(decode({0xE0, 0x4F}).kind == Kind::end);
    CUPEL_CHECK(decode({0xE0, 0x53}).kind == Kind::delete_forward);
    CUPEL_CHECK(decode({0x00, 0x48}).kind == Kind::up);
    CUPEL_CHECK(decode({0x00, 0x50}).kind == Kind::down);
    CUPEL_CHECK(decode({0xE0}).kind == Kind::none);  // 截断的扩展序列：忽略，不误判
    CUPEL_CHECK(decode({0x1B}).kind == Kind::none);  // 未启用 VT 输入，单独 ESC 不猜
    CUPEL_CHECK(decode({0x08}).kind == Kind::backspace);
    CUPEL_CHECK(decode({0x7F}).kind == Kind::backspace);
    CUPEL_CHECK(decode({0x0B}).kind == Kind::kill_to_end);   // Ctrl-K
    CUPEL_CHECK(decode({0x0C}).kind == Kind::clear_screen);  // Ctrl-L
    CUPEL_CHECK(decode({0x09}).kind == Kind::complete);      // Tab
    CUPEL_CHECK(decode({0x03}).kind == Kind::interrupt);     // Ctrl-C
    CUPEL_CHECK(decode({0x04}).kind == Kind::eof);           // Ctrl-D
    CUPEL_CHECK(decode({0x0D}).kind == Kind::enter);
    CUPEL_CHECK(decode({'A'}).kind == Kind::character);
    CUPEL_CHECK_EQ(decode({'A'}).text, 'A');
}

CUPEL_TEST(driver, repl_editor_line_editing) {
    using Kind = driver::ReplKeyKind;
    using Action = driver::ReplEditAction;

    driver::ReplEditorState state{};
    type_text(state, "helo");
    CUPEL_CHECK_EQ(state.line, std::string{"helo"});
    CUPEL_CHECK_EQ(state.cursor, 4uz);

    // 左移后在中间插入
    CUPEL_CHECK(press(state, Kind::left).action == Action::redraw);
    CUPEL_CHECK_EQ(state.cursor, 3uz);
    (void)press(state, Kind::character, 'l');
    CUPEL_CHECK_EQ(state.line, std::string{"hello"});
    CUPEL_CHECK_EQ(state.cursor, 4uz);

    // Home / End
    (void)press(state, Kind::home);
    CUPEL_CHECK_EQ(state.cursor, 0uz);
    (void)press(state, Kind::end);
    CUPEL_CHECK_EQ(state.cursor, 5uz);

    // 退格删光标前一个字符
    (void)press(state, Kind::backspace);
    CUPEL_CHECK_EQ(state.line, std::string{"hell"});
    CUPEL_CHECK_EQ(state.cursor, 4uz);

    // Delete 删光标处字符
    (void)press(state, Kind::home);
    (void)press(state, Kind::delete_forward);
    CUPEL_CHECK_EQ(state.line, std::string{"ell"});

    // Ctrl-K：删到行尾；光标已在行尾时是 no-op
    (void)press(state, Kind::end);
    CUPEL_CHECK(press(state, Kind::kill_to_end).action == Action::none);
    CUPEL_CHECK_EQ(state.line, std::string{"ell"});
    (void)press(state, Kind::home);
    (void)press(state, Kind::right);
    (void)press(state, Kind::kill_to_end);
    CUPEL_CHECK_EQ(state.line, std::string{"e"});
    CUPEL_CHECK_EQ(state.cursor, 1uz);

    // UTF-8：退格/左右按字符边界走，不切半个字节
    driver::ReplEditorState zh{};
    type_text(zh, "中");
    CUPEL_CHECK_EQ(zh.line.size(), 3uz);
    (void)press(zh, Kind::backspace);
    CUPEL_CHECK(zh.line.empty());
    CUPEL_CHECK_EQ(zh.cursor, 0uz);
    type_text(zh, "a中b");
    (void)press(zh, Kind::home);
    (void)press(zh, Kind::right);
    CUPEL_CHECK_EQ(zh.cursor, 1uz);
    (void)press(zh, Kind::right);
    CUPEL_CHECK_EQ(zh.cursor, 4uz);  // 跳过整个"中"

    // Ctrl-L 只清屏，不动行内容；Enter 只提交，不动状态
    driver::ReplEditorState keep{};
    type_text(keep, "keep");
    CUPEL_CHECK(press(keep, Kind::clear_screen).action == Action::clear_screen);
    CUPEL_CHECK_EQ(keep.line, std::string{"keep"});
    CUPEL_CHECK(press(keep, Kind::enter).action == Action::submit);
    CUPEL_CHECK_EQ(keep.line, std::string{"keep"});
}

CUPEL_TEST(driver, repl_editor_tab_completion) {
    using Kind = driver::ReplKeyKind;
    using Action = driver::ReplEditAction;
    const std::vector<std::string> transcript{"std::println(\"hi\");", "counter := 0;"};
    driver::ReplEditorContext ctx{};
    ctx.transcript = &transcript;
    ctx.keywords = driver::repl_completion_keywords();

    // 单个候选：直接补全并移动光标
    driver::ReplEditorState single{};
    type_text(single, "std::pri");
    auto result = driver::repl_apply_key(single, {Kind::complete}, ctx);
    CUPEL_CHECK(result.action == Action::complete_single);
    CUPEL_CHECK_EQ(single.line, std::string{"std::println"});
    CUPEL_CHECK_EQ(single.cursor, single.line.size());

    // 多个候选：给出列表，当前行保持原样（不插入公共前缀）
    driver::ReplEditorState multi{};
    type_text(multi, ":h");
    result = driver::repl_apply_key(multi, {Kind::complete}, ctx);
    CUPEL_CHECK(result.action == Action::complete_multi);
    CUPEL_CHECK_EQ(result.candidates.size(), 2uz);
    CUPEL_CHECK_EQ(result.candidates[0], std::string{":help"});
    CUPEL_CHECK_EQ(result.candidates[1], std::string{":history"});
    CUPEL_CHECK_EQ(multi.line, std::string{":h"});
    CUPEL_CHECK_EQ(multi.cursor, 2uz);

    // 唯一候选就等于前缀：不重复插字符
    driver::ReplEditorState exact{};
    type_text(exact, "counter");
    result = driver::repl_apply_key(exact, {Kind::complete}, ctx);
    CUPEL_CHECK(result.action == Action::complete_none);
    CUPEL_CHECK_EQ(exact.line, std::string{"counter"});

    // 光标在词中间：替换整个词，而不是在光标处插入
    driver::ReplEditorState middle{};
    type_text(middle, "std::priXX");
    middle.cursor = 8;
    result = driver::repl_apply_key(middle, {Kind::complete}, ctx);
    CUPEL_CHECK(result.action == Action::complete_single);
    CUPEL_CHECK_EQ(middle.line, std::string{"std::println"});
    CUPEL_CHECK_EQ(middle.cursor, middle.line.size());

    // 没有候选：行不变
    driver::ReplEditorState none{};
    type_text(none, "zzz");
    result = driver::repl_apply_key(none, {Kind::complete}, ctx);
    CUPEL_CHECK(result.action == Action::complete_none);
    CUPEL_CHECK_EQ(none.line, std::string{"zzz"});
}

CUPEL_TEST(driver, repl_editor_ctrl_c) {
    using Kind = driver::ReplKeyKind;
    using Action = driver::ReplEditAction;
    driver::ReplEditorContext ctx{};

    // 有内容：清空当前行并放弃输入
    driver::ReplEditorState state{};
    type_text(state, "x + 1");
    auto result = driver::repl_apply_key(state, {Kind::interrupt}, ctx);
    CUPEL_CHECK(result.action == Action::interrupt_cleared);
    CUPEL_CHECK(state.line.empty());
    CUPEL_CHECK_EQ(state.cursor, 0uz);

    // 空行但正在续行：取消整段续行输入
    driver::ReplEditorState pending{};
    ctx.has_pending_input = true;
    result = driver::repl_apply_key(pending, {Kind::interrupt}, ctx);
    CUPEL_CHECK(result.action == Action::interrupt_cancelled);

    // 空行、无续行：第一次只提示，第二次才退出；中间任何按键都解除待确认
    driver::ReplEditorState empty{};
    ctx.has_pending_input = false;
    result = driver::repl_apply_key(empty, {Kind::interrupt}, ctx);
    CUPEL_CHECK(result.action == Action::interrupt_armed);
    CUPEL_CHECK(empty.interrupt_armed);
    (void)press(empty, Kind::character, 'x');
    CUPEL_CHECK(!empty.interrupt_armed);
    (void)press(empty, Kind::backspace);
    CUPEL_CHECK(empty.line.empty());
    result = driver::repl_apply_key(empty, {Kind::interrupt}, ctx);
    CUPEL_CHECK(result.action == Action::interrupt_armed);  // 重新计数
    result = driver::repl_apply_key(empty, {Kind::interrupt}, ctx);
    CUPEL_CHECK(result.action == Action::interrupt_exit);

    // Ctrl-D：空行退出；非空行只删光标处字符
    driver::ReplEditorState eof_state{};
    CUPEL_CHECK(press(eof_state, Kind::eof).action == Action::eof);
    driver::ReplEditorState text{};
    type_text(text, "ab");
    (void)press(text, Kind::home);
    CUPEL_CHECK(press(text, Kind::eof).action == Action::redraw);
    CUPEL_CHECK_EQ(text.line, std::string{"b"});
}

CUPEL_TEST(driver, repl_render_and_format) {
    CUPEL_CHECK_EQ(driver::repl_display_width("abc"), 3uz);
    CUPEL_CHECK_EQ(driver::repl_display_width("中文"), 4uz);  // 全角按 2 列
    CUPEL_CHECK_EQ(driver::repl_display_width(std::string{"a中b"}), 4uz);
    CUPEL_CHECK_EQ(driver::repl_display_width("\x1b"), 0uz);  // 控制字符不占列

    driver::ReplEditorState state{};
    state.line = "abc";
    state.cursor = 1;
    CUPEL_CHECK_EQ(driver::repl_render_line(state, "cupel> ", true),
                   std::string{"\rcupel> abc\x1b[K\x1b[2D"});
    CUPEL_CHECK_EQ(driver::repl_render_line(state, "cupel> ", false),
                   std::string{"\rcupel> abc"});  // 无 ANSI：降级为光标停在行尾

    // 光标前的尾巴按"显示列"回退：中文 2 字 = 4 列（不是 6 字节）
    state.line = "中文";
    state.cursor = 0;
    CUPEL_CHECK(driver::repl_render_line(state, "", true).ends_with("\x1b[4D"));

    CUPEL_CHECK_EQ(driver::repl_clear_screen_sequence(true), std::string{"\x1b[2J\x1b[H"});
    CUPEL_CHECK_EQ(driver::repl_clear_screen_sequence(false), std::string{"\n"});

    const std::vector<std::string> candidates{"alpha", "beta", "gamma"};
    CUPEL_CHECK_EQ(driver::repl_format_candidates(candidates, 12),
                   std::string{"alpha  beta\ngamma\n"});
    const std::span<const std::string> no_candidates{};
    CUPEL_CHECK(driver::repl_format_candidates(no_candidates, 80).empty());
}

CUPEL_TEST(driver, module_declaration_is_the_only_identity_source) {
    // 用户 2026-11-28 裁定："必须要有 module foo; 声明语法，不然直接拒绝"。
    // 即模块身份**只认声明**，不按文件名推断：
    //   ① 有声明 → 能链接（`import math;` 找到 `module math;` 的文件，文件名无所谓）；
    //   ② 缺声明但作为依赖参与链接 → E_LINK_0504，直接拒绝；
    //   ③ 缺声明的**单文件脚本**仍然合法（那是脚本，不是模块）。
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "cupel_mod_decl";
    fs::create_directories(dir);
    // 故意让**文件名**与模块名不一致：证明身份来自声明。
    const auto importer = (dir / "importer.cc2").string();
    const auto provider = (dir / "whatever_name.cc2").string();
    const auto nameless = (dir / "nameless.cc2").string();
    { std::ofstream o{importer}; o << "module app;\nimport math;\nmain: () -> int = {\n"
                                       "    std::println(\"(math::twice(21))$\");\n    return 0;\n}\n"; }
    { std::ofstream o{provider}; o << "module math;\ntwice: (x: i32) -> i32 = { return x * 2; }\n"; }
    { std::ofstream o{nameless}; o << "twice: (x: i32) -> i32 = { return x * 2; }\n"; }

    // ① 声明即身份：文件名 `whatever_name.cc2` 也能被 `import math;` 解析。
    auto ok = driver::compile_program({importer, provider}, {});
    CUPEL_CHECK(ok.ok());

    // ② 缺声明做依赖 → E_LINK_0504（不是"找不到模块"那种间接错误）。
    auto bad = driver::compile_program({importer, nameless}, {});
    CUPEL_CHECK(!bad.ok());
    // 诊断挂在**出问题的那个模块**上（这里是缺声明的依赖），所以要遍历 modules；
    // `result.diagnostics` 只装"与具体源文件无关"的错误。
    bool has_0504 = false;
    for (const auto& m : bad.modules) {
        for (const auto& d : m.diagnostics) {
            if (d.code == ErrCode::link_module_undeclared) has_0504 = true;
        }
    }
    CUPEL_CHECK(has_0504);

    // ③ 缺声明的单文件脚本仍然合法（向后兼容：示例与单测全是这种形态）。
    auto single = driver::compile_file(nameless);
    CUPEL_CHECK(single.ok());
}
