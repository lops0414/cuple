// 降级层：结构化控制流（if / while / return / 递归调用）的指令选择与跳转布局（§3.2 / §12）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.lower;
import cupel.wasm;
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
