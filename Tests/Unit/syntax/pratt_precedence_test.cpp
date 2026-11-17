// Pratt 优先级与结合性：逐级对照 cppfront 表达式表（§18.1 pratt_precedence_test.cpp）
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;

#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel::syntax;

namespace {

/// 解析 "f: () -> int = { return <expr>; }" 并返回 return 的表达式节点。
auto expr_of(std::string_view e) -> cupel_test::Parsed {
    std::string src = "f: () -> int = { return ";
    src += std::string{e};
    src += "; }";
    return cupel_test::Parsed{src};
}

}  // namespace

CUPEL_TEST(pratt, mul_binds_tighter_than_add) {
    auto p = expr_of("1 + 2 * 3");
    CUPEL_CHECK(p.ok());
    auto ret = p.child(p.body_of_first_func(), 0);
    auto root = p.child(ret, 0);
    CUPEL_CHECK(p.op(root) == Op::add);
    auto rhs = p.child(root, 1);
    CUPEL_CHECK(p.op(rhs) == Op::mul);
}

CUPEL_TEST(pratt, add_is_left_associative) {
    auto p = expr_of("1 - 2 - 3");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::sub);
    CUPEL_CHECK(p.op(p.child(root, 0)) == Op::sub);  // (1-2)-3
    CUPEL_CHECK_EQ(p.int_value(p.child(root, 1)), std::int64_t{3});
}

CUPEL_TEST(pratt, comparison_lower_than_arithmetic) {
    auto p = expr_of("1 + 2 < 4 * 5");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::lt);
    CUPEL_CHECK(p.op(p.child(root, 0)) == Op::add);
    CUPEL_CHECK(p.op(p.child(root, 1)) == Op::mul);
}

CUPEL_TEST(pratt, logical_and_binds_tighter_than_or) {
    auto p = expr_of("a || b && c");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::logical_or);
    CUPEL_CHECK(p.op(p.child(root, 1)) == Op::logical_and);
}

CUPEL_TEST(pratt, bit_or_lower_than_bit_and) {
    auto p = expr_of("a | b & c");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::bit_or);
    CUPEL_CHECK(p.op(p.child(root, 1)) == Op::bit_and);
}

CUPEL_TEST(pratt, shift_lower_than_add) {
    auto p = expr_of("a << 1 + 2");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::shl);
    CUPEL_CHECK(p.op(p.child(root, 1)) == Op::add);
}

CUPEL_TEST(pratt, unary_binds_tighter_than_mul) {
    auto p = expr_of("-a * b");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::mul);
    CUPEL_CHECK(p.kind(p.child(root, 0)) == NodeKind::unary);
}

CUPEL_TEST(pratt, call_binds_tighter_than_unary) {
    auto p = expr_of("-f(1)");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(root) == NodeKind::unary);
    CUPEL_CHECK(p.kind(p.child(root, 0)) == NodeKind::call);
}

CUPEL_TEST(pratt, call_chain_is_flat_loop) {
    auto p = expr_of("a.b(1).c(2)");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(root) == NodeKind::call);
    auto callee = p.child(root, 0);
    CUPEL_CHECK(p.kind(callee) == NodeKind::member);
    CUPEL_CHECK(p.kind(p.child(callee, 0)) == NodeKind::call);
}

CUPEL_TEST(pratt, parenthesized_overrides) {
    auto p = expr_of("(1 + 2) * 3");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.op(root) == Op::mul);
    CUPEL_CHECK(p.op(p.child(root, 0)) == Op::add);
}

CUPEL_TEST(pratt, assignment_is_right_associative) {
    cupel_test::Parsed p{"main: () -> int = { a := 0; b := 0; a = b = 3; return a; }"};
    CUPEL_CHECK(p.ok());
    auto body = p.body_of_first_func();
    auto assign = p.child(p.child(body, 2), 0);
    CUPEL_CHECK(p.kind(assign) == NodeKind::assign);
    CUPEL_CHECK(p.kind(p.child(assign, 1)) == NodeKind::assign);  // b = 3 在右侧
}

CUPEL_TEST(pratt, index_and_member_chain) {
    auto p = expr_of("m.items[0]");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(root) == NodeKind::index);
    CUPEL_CHECK(p.kind(p.child(root, 0)) == NodeKind::member);
}

CUPEL_TEST(pratt, if_expression_as_prefix) {
    auto p = expr_of("if a { 1 } else { 2 }");
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(root) == NodeKind::if_expr);
    CUPEL_CHECK_EQ(p.ast().child_count(root), 3u);  // 条件 / then / else
}

CUPEL_TEST(pratt, nested_parens_2000_deep_does_not_crash) {
    std::string src = "f: () -> int = { return ";
    src.append(2000, '(');
    src += "1";
    src.append(2000, ')');
    src += "; }";
    cupel_test::Parsed p{src};
    CUPEL_CHECK(p.ok());
    auto root = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(root) == NodeKind::int_lit);
}

CUPEL_TEST(pratt, depth_budget_reports_e_syn_0102) {
    std::string src = "f: () -> int = { return ";
    src.append(200, '(');
    src += "1";
    src.append(200, ')');
    src += "; }";
    cupel::syntax::ParseOptions opt{};
    opt.max_depth = 50;
    auto r = cupel::syntax::parse(std::make_shared<cupel::SourceFile>(std::move(src), "<test>"),
                                  opt);
    CUPEL_CHECK(!r.ok());
    CUPEL_CHECK(r.diagnostics.front().code == cupel::ErrCode::syn_nesting_too_deep);
}
