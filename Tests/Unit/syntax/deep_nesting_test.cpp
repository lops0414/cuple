// 深度压测：语法嵌套、块嵌套、调用链、顶层条目数量（§2.4.5 预算、§2.4.6-E 超限给诊断）。
// 目标不是"能跑"，而是"不崩栈、不 OOM、超限必须给 E_SYN_0102"。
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

[[nodiscard]] auto nest_parens(int depth) -> std::string {
    std::string src = "f: () -> int = { return ";
    src.append(static_cast<std::size_t>(depth), '(');
    src += "1";
    src.append(static_cast<std::size_t>(depth), ')');
    src += "; }";
    return src;
}

[[nodiscard]] auto nest_blocks(int depth) -> std::string {
    std::string src = "f: () -> int = { ";
    for (int i = 0; i < depth; ++i) src += "{ ";
    src += "return 1; ";
    for (int i = 0; i < depth; ++i) src += "} ";
    src += "}";
    return src;
}

}  // namespace

CUPEL_TEST(syntax_deep, one_thousand_parens_parses) {
    const auto src = nest_parens(1000);
    Parsed p{src};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK(p.result.max_depth_seen > 1000);
}

CUPEL_TEST(syntax_deep, fifty_thousand_parens_parses_without_native_stack_growth) {
    // 递归下降若直接跑在原生栈上，这个深度必崩；协程化之后只受 arena 预算约束。
    const auto src = nest_parens(50'000);
    syntax::ParseOptions opt{};
    opt.max_depth = 1'000'000;  // 本用例专门测"深"，预算放到足够大
    auto r = syntax::parse(std::make_shared<SourceFile>(src, "<test>"), opt);
    CUPEL_CHECK(r.ok());
    CUPEL_CHECK(r.max_depth_seen >= 50'000);
}

CUPEL_TEST(syntax_deep, nested_blocks_parse) {
    const auto src = nest_blocks(500);
    Parsed p{src};
    CUPEL_CHECK(p.ok());
}

CUPEL_TEST(syntax_deep, depth_budget_stops_runaway_nesting) {
    const auto src = nest_parens(500);
    cupel::syntax::ParseOptions opt{};
    opt.max_depth = 64;
    auto r = cupel::syntax::parse(std::make_shared<SourceFile>(src, "<test>"), opt);
    CUPEL_CHECK(!r.ok());
    CUPEL_CHECK(r.diagnostics.front().code == ErrCode::syn_nesting_too_deep);
    CUPEL_CHECK(r.max_depth_seen > opt.max_depth);
}

CUPEL_TEST(syntax_deep, long_call_chain_parses) {
    // f(f(f(...(1)...))) 2000 层：后缀 call 的平铺循环必须能承受这个规模
    std::string src = "f: () -> int = { return ";
    for (int i = 0; i < 2000; ++i) src += "f(";
    src += "1";
    for (int i = 0; i < 2000; ++i) src += ")";
    src += "; }";
    Parsed p{src};
    CUPEL_CHECK(p.ok());
}

CUPEL_TEST(syntax_deep, many_top_level_declarations_parse) {
    std::string src;
    for (int i = 0; i < 2000; ++i) {
        src += "g";
        src += std::to_string(i);
        src += ": () -> int = { return 1; }\n";
    }
    Parsed p{src};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{2000});
}

CUPEL_TEST(syntax_deep, unbalanced_parens_are_diagnosed_not_crashed) {
    std::string src = "f: () -> int = { return ";
    src.append(5000, '(');
    src += "1; }";  // 少了 5000 个 ')'
    Parsed p{src};
    CUPEL_CHECK(!p.ok());
    bool saw_syn = false;
    for (const auto& d : p.diags()) {
        if (d.code == ErrCode::syn_unexpected_token || d.code == ErrCode::syn_expected_token ||
            d.code == ErrCode::syn_unexpected_eof) {
            saw_syn = true;
        }
    }
    CUPEL_CHECK(saw_syn);
}
