// 语法层：字符串插值 `"前(expr)$后"` 的拆分（§2.1 / §25 示例 01 的前端保证）。
// 插值在**解析期**就展开成 interp_string 节点，子节点按"字面块 / 表达式"交替排列；
// 这样语义分析与降级都不需要再回头扫字符串内容，也不会出现"半个表达式"。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;

CUPEL_TEST(syn_interp, plain_string_has_no_interp_node) {
    cupel_test::Parsed p{"f: () = {\n    s := \"hello\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto block = p.body_of_first_func();
    auto stmt = p.child(block, 0);
    auto init = p.child(stmt, 0);
    CUPEL_CHECK(p.kind(init) == NodeKind::string_lit);
}

CUPEL_TEST(syn_interp, single_expression_is_split_into_chunks) {
    cupel_test::Parsed p{"f: () = {\n    s := \"hi, (name)$!\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto init = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(init) == NodeKind::interp_string);
    auto parts = p.ast().children(init);
    CUPEL_CHECK_EQ(parts.size(), std::size_t{3});
    CUPEL_CHECK(p.kind(parts[0]) == NodeKind::string_lit);
    CUPEL_CHECK(p.kind(parts[1]) == NodeKind::name);
    CUPEL_CHECK_EQ(p.name(parts[1]), std::string_view{"name"});
    CUPEL_CHECK(p.kind(parts[2]) == NodeKind::string_lit);
}

CUPEL_TEST(syn_interp, expression_may_contain_operators_and_parens) {
    cupel_test::Parsed p{"f: () = {\n    s := \"sum = (a + (b * 2))$.\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto init = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(init) == NodeKind::interp_string);
    auto parts = p.ast().children(init);
    CUPEL_CHECK_EQ(parts.size(), std::size_t{3});
    CUPEL_CHECK(p.kind(parts[1]) == NodeKind::binary);
}

CUPEL_TEST(syn_interp, leading_expression_needs_no_prefix_chunk) {
    cupel_test::Parsed p{"f: () = {\n    s := \"(x)$ tail\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto init = p.child(p.child(p.body_of_first_func(), 0), 0);
    auto parts = p.ast().children(init);
    CUPEL_CHECK_EQ(parts.size(), std::size_t{2});
    CUPEL_CHECK(p.kind(parts[0]) == NodeKind::name);
    CUPEL_CHECK(p.kind(parts[1]) == NodeKind::string_lit);
}

CUPEL_TEST(syn_interp, parentheses_without_dollar_stay_literal) {
    // `(a)` 没有 `$`：不是插值，整串是普通字面量
    cupel_test::Parsed p{"f: () = {\n    s := \"see (a) here\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto init = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(init) == NodeKind::string_lit);
}

CUPEL_TEST(syn_interp, multiple_expressions_keep_source_order) {
    cupel_test::Parsed p{"f: () = {\n    s := \"(a)$-(b)$-(c)$\";\n}\n"};
    CUPEL_CHECK(p.ok());
    auto init = p.child(p.child(p.body_of_first_func(), 0), 0);
    auto parts = p.ast().children(init);
    // a '-' b '-' c，共 5 个：name / lit / name / lit / name
    CUPEL_CHECK_EQ(parts.size(), std::size_t{5});
    CUPEL_CHECK_EQ(p.name(parts[0]), std::string_view{"a"});
    CUPEL_CHECK_EQ(p.name(parts[2]), std::string_view{"b"});
    CUPEL_CHECK_EQ(p.name(parts[4]), std::string_view{"c"});
}

CUPEL_TEST(syn_interp, bad_fragment_reports_diagnostic_not_crash) {
    cupel_test::Parsed p{"f: () = {\n    s := \"x (1 + )$ y\";\n}\n"};
    CUPEL_CHECK(!p.ok());
}
