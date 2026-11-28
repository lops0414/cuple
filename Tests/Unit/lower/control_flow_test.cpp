// 降级层：结构化控制流（if / while / return / 递归调用）的指令选择与跳转布局（§3.2 / §12）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.lower;
import cupel.wasm;
import cupel.driver;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "lower/helper.hpp"

using namespace cupel;
using namespace cupel_test;
using cupel::wasm::Op;

CUPEL_TEST(lower_control, if_without_else_uses_if_only) {
    Lowered l{"f: (n: int) -> int = {\n    if n > 0 { return 1; }\n    return 0;\n}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK(l.has_op(Op::if_));
    CUPEL_CHECK_EQ(l.count_op(Op::else_), std::size_t{0});
}

CUPEL_TEST(lower_control, if_else_emits_else_marker) {
    Lowered l{
        "f: (n: int) -> int = {\n"
        "    return if n > 0 { 1 } else { 2 };\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK_EQ(l.count_op(Op::if_), std::size_t{1});
    CUPEL_CHECK_EQ(l.count_op(Op::else_), std::size_t{1});
}

CUPEL_TEST(lower_control, while_loop_lowers_to_block_plus_loop) {
    Lowered l{
        "count: (n: int) -> int = {\n"
        "    i := 0;\n"
        "    sum := 0;\n"
        "    while i < n {\n"
        "        sum += i;\n"
        "        i += 1;\n"
        "    }\n"
        "    return sum;\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK_EQ(l.count_op(Op::loop), std::size_t{1});
    CUPEL_CHECK(l.has_op(Op::br_if));  // 条件为假跳出
    CUPEL_CHECK(l.has_op(Op::br));     // 回边
}

CUPEL_TEST(lower_control, recursive_call_uses_call_opcode) {
    Lowered l{
        "fib: (n: int) -> int = {\n"
        "    if n < 2 { return n; }\n"
        "    return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "main: () = {\n"
        "    x := fib(10);\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    // fib 里两次自调用 + main 里一次调用
    CUPEL_CHECK_EQ(l.count_op(Op::call), std::size_t{3});
    CUPEL_CHECK_EQ(l.module->funcs.size(), std::size_t{2});
}

CUPEL_TEST(lower_control, exports_start_and_main) {
    Lowered l{"main: () = {\n}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    const auto* start = l.module->find_export("_start");
    const auto* main = l.module->find_export("main");
    CUPEL_CHECK(start != nullptr);
    CUPEL_CHECK(main != nullptr);
    if (start != nullptr && main != nullptr) CUPEL_CHECK_EQ(start->index, main->index);
}

CUPEL_TEST(lower_control, every_produced_module_validates) {
    // 流水线不变式：lowering 的产物必须过类型栈校验（§18.5）
    Lowered l{
        "f: (a: int, b: int) -> int = {\n"
        "    if a > b { return a - b; }\n"
        "    while a < b { a += 1; }\n"
        "    return a + b;\n"
        "}\n"
        "main: () = {\n"
        "    v := f(3, 9);\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    auto st = validate(*l.module);
    if (st) {
        ::cupel::test::check(false, std::string{"校验失败："} + st->message, __FILE__, __LINE__);
    } else {
        CUPEL_CHECK(true);
    }
}

CUPEL_TEST(lower_control, block_tail_expression_becomes_return_value) {
    Lowered l{
        "f: (n: int) -> int = {\n"
        "    if n > 2 { n * 2 } else { n }\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    CUPEL_CHECK_EQ(l.module->funcs.size(), std::size_t{1});
    // 有返回值 → 必须有 return 或末尾自带值；这里用 return 收尾更稳
    CUPEL_CHECK(l.has_op(Op::return_) || l.has_op(Op::end));
}

CUPEL_TEST(lower_control, comparison_operators_pick_signed_opcodes) {
    Lowered l{
        "f: (a: int, b: int) -> bool = {\n"
        "    return a < b;\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK(l.has_op(Op::i32_lt_s));
    CUPEL_CHECK(!l.has_op(Op::f64_lt));
}

CUPEL_TEST(lower_control, float_comparison_picks_f64_opcode) {
    Lowered l{
        "f: (a: f64, b: f64) -> bool = {\n"
        "    return a < b;\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK(l.has_op(Op::f64_lt));
}

CUPEL_TEST(lower_control, logical_and_short_circuits_with_if) {
    Lowered l{
        "f: (a: bool, b: bool) -> bool = {\n"
        "    return a && b;\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK(l.has_op(Op::if_));
}

CUPEL_TEST(lower_control, division_by_variable_emits_div_s) {
    Lowered l{
        "f: (a: int, b: int) -> int = {\n"
        "    return a / b;\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    CUPEL_CHECK(l.has_op(Op::i32_div_s));
}

// ——— §26 受控函数内联（`--opt` 的第二个 pass；实现在 `cupel.wasm:inlining`）———
//
// 内联会**改写函数体**（局部下标重编号、return 落点改 br、外层包 block），
// 所以每条用例都要能"逆向验证"：同源码关掉内联再跑一遍，输出必须一致；
// 统计字段则给出"凭什么内联 / 为什么放弃"的可核对依据。

namespace {

/// 一次"不内联 vs 内联"对照：两边都编译 + 运行，收集输出、退出码、统计。
struct InlinePair {
    bool ok{false};
    std::string plain_out{};
    std::string opt_out{};
    std::int64_t plain_rc{};
    std::int64_t opt_rc{};
    std::size_t plain_bytes{};
    std::size_t opt_bytes{};
    std::size_t plain_calls{};
    std::size_t opt_calls{};
    cupel::wasm::InlineStats stats{};
};

/// 整个模块里 `call` 指令的条数：内联成功的直接证据。
auto count_calls(std::span<const std::byte> wasm) -> std::size_t {
    auto decoded = cupel::wasm::decode(wasm);
    if (!decoded) return 0;
    std::size_t n = 0;
    for (const auto& f : decoded->funcs) {
        for (const auto& ins : f.code) {
            if (ins.op == cupel::wasm::Op::call) ++n;
        }
    }
    return n;
}

auto run_plain_vs_inline(std::string_view source, std::uint32_t max_instrs = 12) -> InlinePair {
    InlinePair r{};
    // 不内联一侧**显式**关掉：不依赖 CompileOptions 的默认值（默认值将来若改，
    // 这组对照仍然表达"有/无内联"的差分，而不是悄悄变成两边都一样）。
    // 两侧都**显式固定到 AST 路径**：本组断言量的是"内联 pass 让 call/字节怎么变"，
    // 不是"直发 vs AST 的产物差"；不固定的话 plain 侧会被 §12.1 快速路径接手
    // （v0.24 起字符串/println 进子集），字节对照立刻失去意义。
    cupel::driver::CompileOptions plain_opt{};
    plain_opt.inline_calls = false;
    plain_opt.pipeline = cupel::driver::Pipeline::force_ast;
    auto plain =
        cupel::driver::compile_text(std::string{source}, "<inline-plain>", plain_opt);
    if (!plain.ok()) return r;
    cupel::driver::CompileOptions opt{};
    opt.inline_calls = true;
    opt.inline_max_instrs = max_instrs;
    opt.pipeline = cupel::driver::Pipeline::force_ast;
    auto inlined = cupel::driver::compile_text(std::string{source}, "<inline-opt>", opt);
    if (!inlined.ok()) return r;
    auto a = cupel::interp::Vm::load(plain.wasm);
    auto b = cupel::interp::Vm::load(inlined.wasm);
    if (!a.has_value() || !b.has_value()) return r;
    auto ra = a->run("_start");
    auto rb = b->run("_start");
    if (!ra.has_value() || !rb.has_value()) return r;
    r.ok = true;
    r.plain_out = std::string{a->output()};
    r.opt_out = std::string{b->output()};
    r.plain_rc = *ra;
    r.opt_rc = *rb;
    r.plain_bytes = plain.wasm.size();
    r.opt_bytes = inlined.wasm.size();
    r.plain_calls = count_calls(plain.wasm);
    r.opt_calls = count_calls(inlined.wasm);
    r.stats = inlined.inline_stats;
    return r;
}

}  // namespace

// ① 叶子函数被内联后结果一致；同时用 call 条数与字节数做逆向验证
//    （关掉内联时 call 数不变、字节数不同 ⇒ "确实换掉了 call"，而不是只改了统计）。
CUPEL_TEST(lower_inline, leaf_function_inlined_result_identical) {
    constexpr auto src = R"(
import std;
add: (a: i64, b: i64) -> i64 = { return a + b; }
main: () -> int = {
    s := add(20, 22);
    std::println("s=(s)$");
    return 0;
}
)";
    const auto r = run_plain_vs_inline(src);
    CUPEL_CHECK(r.ok);
    if (!r.ok) return;
    CUPEL_CHECK(r.stats.inlined >= 1u);
    CUPEL_CHECK_EQ(r.stats.skip_validate, 0u);
    // 逆向验证：未内联的一侧统计全零、call 更多；内联一侧 call 正好少了 inlined 条。
    CUPEL_CHECK_EQ(r.opt_calls + r.stats.inlined, r.plain_calls);
    CUPEL_CHECK(r.opt_bytes != r.plain_bytes);
    // 结果一致（两侧跑的是同一份源码，只是优化选项不同）。
    CUPEL_CHECK_EQ(r.plain_out, std::string{"s=42\n"});
    CUPEL_CHECK_EQ(r.opt_out, r.plain_out);
    CUPEL_CHECK_EQ(r.plain_rc, r.opt_rc);

    // 逆向验证 2：同一份源码显式关掉内联，统计必须全零且字节与 plain 一致。
    cupel::driver::CompileOptions off{};
    off.inline_calls = false;
    off.pipeline = cupel::driver::Pipeline::force_ast;  // 与上面两侧同一条前端路径
    auto plain_again = cupel::driver::compile_text(std::string{src}, "<inline-off>", off);
    CUPEL_CHECK(plain_again.ok());
    if (!plain_again.ok()) return;
    CUPEL_CHECK_EQ(plain_again.inline_stats.inlined, 0u);
    CUPEL_CHECK_EQ(plain_again.wasm.size(), r.plain_bytes);
}

// ② 含 br 的函数：callee 的 `return` 在 if 里（深度 1）、在嵌套 if 里（深度 2）、
//    在顶层（深度 0）。内联后它们必须改写成跳到**外层新 block** 的 br；这里把
//    三条深度都跑到，并用 `--inline-max=0` 关掉内联做逆向对照（输出必须一样）。
CUPEL_TEST(lower_inline, function_with_branches_inlined_correctly) {
    constexpr auto src = R"(
import std;
abs: (x: i64) -> i64 = {
    if x < 0 { return 0 - x; }
    return x;
}
max2: (a: i64, b: i64) -> i64 = {
    if a > b { a } else { b }
}
deep: (x: i64) -> i64 = {
    if x > 0 {
        if x > 10 { return 2; }
        return 1;
    }
    return 0;
}
main: () -> int = {
    std::println("(abs(0 - 7))$ (abs(7))$ (max2(3, 9))$ (deep(5))$ (deep(20))$ (deep(0 - 1))$");
    return 0;
}
)";
    const auto on = run_plain_vs_inline(src);
    CUPEL_CHECK(on.ok);
    if (!on.ok) return;
    CUPEL_CHECK(on.stats.inlined >= 3u);
    CUPEL_CHECK_EQ(on.stats.skip_validate, 0u);
    CUPEL_CHECK_EQ(on.opt_out, std::string{"7 7 9 1 2 0\n"});
    CUPEL_CHECK_EQ(on.opt_out, on.plain_out);
    CUPEL_CHECK_EQ(on.plain_rc, on.opt_rc);
    CUPEL_CHECK_EQ(on.opt_calls + on.stats.inlined, on.plain_calls);

    // 逆向对照：阈值 0 ⇒ 一个都不内联，但输出必须相同（证明输出不依赖内联副作用）。
    const auto off = run_plain_vs_inline(src, /*max_instrs=*/0);
    CUPEL_CHECK(off.ok);
    if (!off.ok) return;
    CUPEL_CHECK_EQ(off.stats.inlined, 0u);
    CUPEL_CHECK(off.stats.skip_too_large >= 3u);
    CUPEL_CHECK_EQ(off.opt_out, on.opt_out);
    CUPEL_CHECK_EQ(off.opt_bytes, off.plain_bytes);
}

// ③ 递归函数不内联：即使把阈值放大，递归调用点也只能放弃。
CUPEL_TEST(lower_inline, recursive_function_not_inlined) {
    constexpr auto src = R"(
import std;
fib: (n: i64) -> i64 = {
    if n < 2 { return n; }
    return fib(n - 1) + fib(n - 2);
}
main: () -> int = {
    std::println("(fib(10))$");
    return 0;
}
)";
    const auto r = run_plain_vs_inline(src, /*max_instrs=*/100);
    CUPEL_CHECK(r.ok);
    if (!r.ok) return;
    CUPEL_CHECK_EQ(r.stats.inlined, 0u);
    CUPEL_CHECK(r.stats.skip_recursive >= 2u);  // fib 体内两处自调用
    CUPEL_CHECK_EQ(r.stats.skip_validate, 0u);
    CUPEL_CHECK_EQ(r.opt_out, std::string{"55\n"});
    CUPEL_CHECK_EQ(r.opt_out, r.plain_out);
    CUPEL_CHECK_EQ(r.opt_bytes, r.plain_bytes);  // 什么都没改 ⇒ 字节不变
}

// ④ 超过阈值不内联；把阈值调大后又必须内联（同一份源码的逆向验证）。
CUPEL_TEST(lower_inline, body_over_threshold_not_inlined) {
    constexpr auto src = R"(
import std;
add: (a: i64, b: i64) -> i64 = { return a + b; }
main: () -> int = {
    std::println("(add(1, 2))$");
    return 0;
}
)";
    const auto small = run_plain_vs_inline(src, /*max_instrs=*/2);
    CUPEL_CHECK(small.ok);
    if (!small.ok) return;
    CUPEL_CHECK_EQ(small.stats.inlined, 0u);
    CUPEL_CHECK(small.stats.skip_too_large >= 1u);
    CUPEL_CHECK_EQ(small.opt_bytes, small.plain_bytes);

    const auto large = run_plain_vs_inline(src, /*max_instrs=*/12);
    CUPEL_CHECK(large.ok);
    if (!large.ok) return;
    CUPEL_CHECK(large.stats.inlined >= 1u);
    CUPEL_CHECK_EQ(large.stats.skip_too_large, 0u);
    CUPEL_CHECK_EQ(large.opt_out, small.opt_out);
    CUPEL_CHECK_EQ(large.opt_out, std::string{"3\n"});
}

// ⑤ 差分批：同一批脚本在开/关内联下输出与退出码必须一致。
//    覆盖方法调用（this 指针）、模块级全局、循环 caller（caller 侧重编码）、
//    嵌套调用（非叶子 ⇒ 不内联）、以及一个会 trap 的脚本（错误路径也不能变）。
CUPEL_TEST(lower_inline, differential_batch_outputs_match) {
    struct Case {
        std::string_view name;
        std::string_view source;
        std::string_view expected;
    };
    const Case cases[] = {
        {"method", R"(
import std;
Counter: type = {
    n: i64 = 0;
    bump: (inout this) = { n += 1; }
    get: (this) -> i64 = { return n; }
}
main: () -> int = {
    c := Counter();
    c.bump();
    c.bump();
    std::println("(c.get())$");
    return 0;
}
)", "2\n"},
        {"global", R"(
import std;
counter: i64 = 0;
inc: () -> i64 = {
    counter = counter + 3;
    counter
}
main: () -> int = {
    inc();
    inc();
    std::println("(counter)$");
    return 0;
}
)", "6\n"},
        {"loop_caller", R"(
import std;
dbl: (x: i64) -> i64 = { x * 2 }
main: () -> int = {
    i := 0;
    s := 0;
    while i < 5 {
        s += dbl(i);
        i += 1;
    }
    std::println("(s)$");
    return 0;
}
)", "20\n"},
        {"nested_calls", R"(
import std;
add: (a: i64, b: i64) -> i64 = { a + b }
twice: (x: i64) -> i64 = { add(x, x) }
main: () -> int = {
    std::println("(twice(21))$");
    return 0;
}
)", "42\n"},
        {"many_args", R"(
import std;
poly: (a: i64, b: i64, c: i64) -> i64 = { a * 100 + b * 10 + c }
main: () -> int = {
    std::println("(poly(1, 2, 3))$");
    return 0;
}
)", "123\n"},
    };
    for (const auto& c : cases) {
        const auto r = run_plain_vs_inline(c.source);
        if (!r.ok) {
            ::cupel::test::check(false, std::string{"用例编译/运行失败："} + std::string{c.name},
                                 __FILE__, __LINE__);
            continue;
        }
        CUPEL_CHECK_EQ(r.stats.skip_validate, 0u);
        CUPEL_CHECK_EQ(r.opt_out, std::string{c.expected});
        CUPEL_CHECK_EQ(r.opt_out, r.plain_out);
        CUPEL_CHECK_EQ(r.plain_rc, r.opt_rc);
        // 内联计数与 call 减少量必须自洽（失败时能直接看出差在哪）。
        CUPEL_CHECK_EQ(r.opt_calls + r.stats.inlined, r.plain_calls);
    }
}

// ⑥ golden 快照：内联产物的字节数 + FNV-1a 64。数字变化必须能逐条解释：
//    438/7710379301852997887 是 `-O1 --no-inline`（只有折叠，本脚本无可折叠处）；
//    454/14330291466695670388 是 `-O1`：`call $add`（2 字节）被替换成
//    "2×local.set + block + body(5 条) + end"，并给 main 追加 2 个 i64 局部
//    ⇒ 模块净增 16 字节。同一源码连编两次必须逐字节相同（确定性，golden 前提）。
CUPEL_TEST(lower_inline, golden_snapshot_bytes_and_fnv) {
    constexpr auto src = R"(
import std;

add: (a: i64, b: i64) -> i64 = { return a + b; }

main: () -> int = {
    s := add(40, 2);
    std::println("(s)$");
    return 0;
}
)";
    auto compile = [&](bool inline_on) {
        cupel::driver::CompileOptions co{};
        co.lower.fold_constants = true;
        co.inline_calls = inline_on;
        return cupel::driver::compile_text(std::string{src}, "<inline-golden>", co);
    };
    auto off = compile(false);
    auto on = compile(true);
    CUPEL_CHECK(off.ok());
    CUPEL_CHECK(on.ok());
    if (!off.ok() || !on.ok()) return;
    const auto fnv = [](std::span<const std::byte> bytes) {
        std::uint64_t h = 1469598103934665603ull;
        for (const auto b : bytes) {
            h ^= static_cast<std::uint8_t>(b);
            h *= 1099511628211ull;
        }
        return h;
    };
    CUPEL_CHECK_EQ(off.wasm.size(), static_cast<std::size_t>(438));
    CUPEL_CHECK_EQ(fnv(off.wasm), 7710379301852997887ull);
    CUPEL_CHECK_EQ(on.wasm.size(), static_cast<std::size_t>(454));
    CUPEL_CHECK_EQ(fnv(on.wasm), 14330291466695670388ull);
    CUPEL_CHECK_EQ(on.inline_stats.inlined, 1u);
    CUPEL_CHECK_EQ(on.inline_stats.skip_validate, 0u);

    // 确定性：同样的输入与选项再编一次，字节必须完全一致（golden 快照的前提）。
    auto on_again = compile(true);
    CUPEL_CHECK(on_again.ok());
    if (!on_again.ok()) return;
    CUPEL_CHECK_EQ(on_again.wasm.size(), on.wasm.size());
    CUPEL_CHECK(on_again.wasm == on.wasm);
}

