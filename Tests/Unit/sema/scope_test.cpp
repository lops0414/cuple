// 语义层：作用域、重复声明、inout 绑定、unsafe 隔离、main 签名（§2.1 / §10）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.test;
#include "framework.hpp"
#include "sema/helper.hpp"

using namespace cupel;
using namespace cupel_test;

CUPEL_TEST(sema_scope, empty_program_is_ok) {
    Analyzed a{""};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK(!a.sema.has_main);
}

CUPEL_TEST(sema_scope, unknown_identifier_is_reported) {
    Analyzed a{"f: () = {\n    y;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unknown_identifier));
    CUPEL_CHECK(a.diags().front().pos.line == 2u);
}

CUPEL_TEST(sema_scope, duplicate_declaration_in_same_scope) {
    Analyzed a{"f: () = {\n    x := 1;\n    x := 2;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_duplicate_symbol));
    CUPEL_CHECK(a.diags().front().pos.line == 3u);
}

CUPEL_TEST(sema_scope, shadowing_in_inner_block_is_allowed) {
    Analyzed a{"f: () = {\n    x := 1;\n    if x > 0 { x := 2; }\n}\n"};
    CUPEL_CHECK(a.ok());
}

// 传参语义的门禁：**只允许明确支持的**，其余必须编译期拒绝——静默接受会让调用点拿到
// "调用成功但值没写回"的坏程序，比编译失败难查得多。
//
// 当前状态（2026-11-28）：`out` 的**标量**形态已按多值返回实现（FEAT-FUNC-011），
// 因此从"拒绝"名单移到"接受"名单；`inout` 的**标量**形态仍未实现
//（用户类型/容器走地址那条已有），`forward` 也仍未实现——这两者继续拒绝。
CUPEL_TEST(sema_scope, unimplemented_pass_modes_are_rejected) {
    for (const auto* pass : {"inout", "forward"}) {
        Analyzed a{std::format("f: ({} x: int) = {{\n    x = 1;\n}}\n", pass)};
        CUPEL_CHECK(!a.ok());
        CUPEL_CHECK(a.has(ErrCode::low_unsupported));
    }
}

CUPEL_TEST(sema_scope, implemented_pass_modes_are_accepted) {
    for (const auto* pass : {"in", "move", "copy", "out"}) {
        Analyzed a{std::format(
            "f: ({} x: int) = {{\n"
            "    y := x;\n"
            "}}\n",
            pass)};
        CUPEL_CHECK(a.ok());
    }
}

CUPEL_TEST(sema_scope, parameter_without_pass_modifier_is_in) {
    Analyzed a{"f: (x: int) = {\n    y := x;\n}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK_EQ(a.sema.funcs[0].param_count, 1u);
}

CUPEL_TEST(sema_scope, deref_outside_unsafe_is_rejected) {
    Analyzed a{"f: () = {\n    x := 1;\n    *x;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unsafe_required));
}

CUPEL_TEST(sema_scope, address_of_outside_unsafe_is_rejected) {
    Analyzed a{"f: () = {\n    x := 1;\n    &x;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unsafe_required));
}

CUPEL_TEST(sema_scope, unsafe_block_permits_pointer_ops) {
    Analyzed a{
        "f: () = unsafe {\n"
        "    x := 1;\n"
        "    p := &x;\n"
        "    *p;\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
}

CUPEL_TEST(sema_scope, main_is_detected) {
    Analyzed a{"main: () = {\n}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK(a.sema.has_main);
}

CUPEL_TEST(sema_scope, main_with_parameters_is_rejected) {
    Analyzed a{"main: (argc: int) = {\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_bad_main));
}

CUPEL_TEST(sema_scope, functions_are_callable_before_definition) {
    // 递归 + 前向引用都要能在同一次分析里解析
    Analyzed a{
        "fib: (n: int) -> int = {\n"
        "    if n < 2 { return n; }\n"
        "    return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "main: () = {\n"
        "    x := fib(10);\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK_EQ(a.sema.funcs.size(), std::size_t{2});
    CUPEL_CHECK_EQ(a.sema.funcs[0].param_count, 1u);
    CUPEL_CHECK_EQ(a.sema.funcs[0].local_count, 1u);
}

CUPEL_TEST(sema_scope, nested_bare_block_is_analyzed) {
    // 回归：裸块语句的子节点就是语句列表。曾经这里多取了一层 cs[0]，
    // 于是"块内除第一条以外的语句"全部没被分析，降级期才以 local_set 越界的形式炸出来。
    Analyzed a{
        "f: () = {\n"
        "    {\n"
        "        x: int = 1.5;\n"
        "    }\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_type_mismatch));
}

CUPEL_TEST(sema_scope, nested_block_decl_allocates_slot_in_own_function) {
    // 块内声明必须落在**当前函数**的槽位上，否则 lower 会给出无效局部索引。
    Analyzed a{
        "f: () = {\n"
        "    {\n"
        "        g := 1;\n"
        "    }\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK_EQ(a.sema.funcs.size(), std::size_t{1});
    CUPEL_CHECK_EQ(a.sema.funcs[0].local_count, 1u);
}
