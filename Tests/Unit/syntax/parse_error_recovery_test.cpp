// 错误恢复：一次编译报告多个错误、同步集、以及"任何畸形输入都不得死循环"（§2.4.4）。
// 这一组用例是本前端最重要的一类回归护栏：诊断路径一旦不消耗 token，就会变成死循环。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;
using namespace cupel_test;

namespace {

[[nodiscard]] auto count_code(const std::vector<Diagnostic>& diags, ErrCode code) -> std::size_t {
    std::size_t n = 0;
    for (const auto& d : diags) {
        if (d.code == code) ++n;
    }
    return n;
}

}  // namespace

CUPEL_TEST(parse_recovery, two_broken_expressions_are_both_reported) {
    Parsed p{
        "f: () = { x := ; }\n"
        "g: () = { y := ; }\n"};
    CUPEL_CHECK(!p.ok());
    CUPEL_CHECK(p.diags().size() >= 2);  // 一次编译报告多个错误（不是见到第一个就停）
}

CUPEL_TEST(parse_recovery, error_does_not_swallow_following_declarations) {
    // 第一个函数里有语法错误，第二个函数仍然必须被解析出来
    Parsed p{
        "broken: () = { x := ; }\n"
        "ok_func: () = { y := 1; }\n"};
    CUPEL_CHECK(!p.ok());
    bool saw_ok_func = false;
    for (auto item : p.nodes()) {
        if (p.kind(item) == NodeKind::func_decl &&
            p.name(item) == std::string_view{"ok_func"}) {
            saw_ok_func = true;
        }
    }
    CUPEL_CHECK(saw_ok_func);
}

CUPEL_TEST(parse_recovery, stray_token_at_top_level_advances) {
    // 顶层出现无法开始任何声明的 token：必须报错并前进，不能原地重试
    Parsed p{"???"};
    CUPEL_CHECK(!p.ok());
}

CUPEL_TEST(parse_recovery, unclosed_brace_reports_unexpected_eof) {
    Parsed p{"f: () = { x := 1;"};
    CUPEL_CHECK(!p.ok());
    CUPEL_CHECK(count_code(p.diags(), ErrCode::syn_unexpected_eof) >= 1 ||
                count_code(p.diags(), ErrCode::syn_expected_token) >= 1);
}

CUPEL_TEST(parse_recovery, malformed_if_condition_is_diagnosed) {
    Parsed p{"f: () = { if { } }"};
    CUPEL_CHECK(!p.ok());
}

CUPEL_TEST(parse_recovery, unknown_type_is_kept_for_sema) {
    // 类型存在性不是 parser 的事（§2.2）：先声明后使用、跨模块类型都要求
    // parser 把名字原样保留，由 sema 判"未知类型"。parser 在这里报错反而是越权。
    Parsed p{
        "f: () = { a: foo = 1; }\n"
        "g: () = { b: bar = 2; }\n"};
    CUPEL_CHECK(p.ok());
    const auto text = p.ast().dump();
    CUPEL_CHECK(text.contains("foo"));
    CUPEL_CHECK(text.contains("bar"));
}

CUPEL_TEST(parse_recovery, empty_input_is_valid) {
    Parsed p{""};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{0});
}

CUPEL_TEST(parse_recovery, only_comments_is_valid) {
    Parsed p{"// 只有注释\n/* 还是没有代码 */\n"};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{0});
}

CUPEL_TEST(parse_recovery, diagnostics_carry_line_and_column) {
    Parsed p{
        "f: () = {\n"
        "    x := 1\n"
        "}\n"};
    CUPEL_CHECK(!p.ok());
    if (!p.diags().empty()) {
        const auto pos = p.diags().front().pos;
        CUPEL_CHECK(pos.line >= 2u);  // 位置必须真实指向出错行，而不是永远 1:1
    }
}

CUPEL_TEST(parse_recovery, pathological_input_terminates_quickly) {
    // 一串只由运算符组成的垃圾输入：解析必须在有限步内收敛（进度不变式）
    std::string src;
    for (int i = 0; i < 500; ++i) src += "+ - * / = ";
    Parsed p{src};
    CUPEL_CHECK(!p.ok());
    CUPEL_CHECK(p.diags().size() < 10'000);  // 有诊断上限，不会爆量
}
