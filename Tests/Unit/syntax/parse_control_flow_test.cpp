// 控制流解析：if 作为表达式、while、return/break/continue、嵌套（§2.1 / §2.2）。
// 注意：`is` / `as` 属 cpp2 的契约/转换运算，v0.1 尚未实现（feature_map 中登记为 pending）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;
using namespace cupel_test;

CUPEL_TEST(parse_control, if_without_else_is_if_expr) {
    Parsed p{"f: (c: bool) -> int = { return if c { 1; }; }"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto ret = p.child(body, 0);
    const auto if_node = p.child(ret, 0);
    CUPEL_CHECK(p.kind(if_node) == NodeKind::if_expr);
    CUPEL_CHECK_EQ(p.ast().children(if_node).size(), std::size_t{2});  // 条件 + then
}

CUPEL_TEST(parse_control, if_else_records_both_branches) {
    Parsed p{"f: (c: bool) -> int = { return if c { 1; } else { 2; }; }"};
    CUPEL_CHECK(p.ok());
    const auto if_node = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(if_node) == NodeKind::if_expr);
    CUPEL_CHECK_EQ(p.ast().children(if_node).size(), std::size_t{3});  // 条件 + then + else
    CUPEL_CHECK(p.kind(p.child(if_node, 2)) == NodeKind::block);
}

CUPEL_TEST(parse_control, if_else_if_chain_is_left_nested) {
    Parsed p{
        "f: (a: bool, b: bool) -> int = {\n"
        "    return if a { 1; } else if b { 2; } else { 3; };\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto outer = p.child(p.child(p.body_of_first_func(), 0), 0);
    CUPEL_CHECK(p.kind(outer) == NodeKind::if_expr);
    const auto else_branch = p.child(outer, 2);
    CUPEL_CHECK(p.kind(else_branch) == NodeKind::if_expr);  // else-if 是嵌套 if 表达式
}

CUPEL_TEST(parse_control, while_loop_wraps_body) {
    Parsed p{
        "f: () = {\n"
        "    x := 0;\n"
        "    while x < 3 { x = x + 1; }\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto loop = p.child(body, 1);
    CUPEL_CHECK(p.kind(loop) == NodeKind::while_stmt);
    CUPEL_CHECK_EQ(p.ast().children(loop).size(), std::size_t{2});  // 条件 + 体
}

CUPEL_TEST(parse_control, break_and_continue_are_statements) {
    Parsed p{
        "f: () = {\n"
        "    while true {\n"
        "        continue;\n"
        "        break;\n"
        "    }\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto loop = p.child(p.body_of_first_func(), 0);
    const auto body = p.child(loop, 1);
    CUPEL_CHECK(p.kind(p.child(body, 0)) == NodeKind::continue_stmt);
    CUPEL_CHECK(p.kind(p.child(body, 1)) == NodeKind::break_stmt);
}

CUPEL_TEST(parse_control, bare_if_at_block_tail_is_the_block_value) {
    // cpp2 的块尾值：裸的 if 表达式就是块的值（不带 return）
    Parsed p{"f: (c: bool) -> int = { if c { 1; } else { 2; } }"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto last = p.child(body, 0);
    CUPEL_CHECK(p.kind(last) == NodeKind::if_expr);
}

CUPEL_TEST(parse_control, nested_loops_and_ifs_parse) {
    Parsed p{
        "f: () = {\n"
        "    while true {\n"
        "        while true {\n"
        "            if true { break; }\n"
        "        }\n"
        "    }\n"
        "}"};
    CUPEL_CHECK(p.ok());
}

CUPEL_TEST(parse_control, return_without_value) {
    Parsed p{"f: () = { return; }"};
    CUPEL_CHECK(p.ok());
    const auto ret = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(ret) == NodeKind::return_stmt);
    CUPEL_CHECK_EQ(p.ast().children(ret).size(), std::size_t{0});
}

CUPEL_TEST(parse_control, is_operator_parses) {
    Parsed p{"f: (x: int) -> bool = { return x is int; }"};
    CUPEL_CHECK(p.ok());
    const auto ret = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(ret) == NodeKind::return_stmt);
    const auto expr = p.child(ret, 0);
    CUPEL_CHECK(p.kind(expr) == NodeKind::is_expr);
}

// 闭区间 `..=` 与开区间 `..<` 的差别落在 range_expr 的标志位上，
// 语法层只记录，不在这里做 +1（降级层才把终点改成排他上界）。
CUPEL_TEST(parse_control, inclusive_range_sets_flag) {
    Parsed p{
        "f: (n: int) = {\n"
        "    for 1 ..= n do (i) { }\n"
        "    for 1 ..< n do (j) { }\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto incl = p.child(body, 0);
    const auto excl = p.child(body, 1);
    CUPEL_CHECK(p.kind(incl) == NodeKind::for_range);
    CUPEL_CHECK(p.kind(excl) == NodeKind::for_range);
    const auto incl_range = p.child(incl, 0);
    const auto excl_range = p.child(excl, 0);
    CUPEL_CHECK((p.ast().node(incl_range).flags & kFlagRangeInclusive) != 0);
    CUPEL_CHECK((p.ast().node(excl_range).flags & kFlagRangeInclusive) == 0);
}

// 标签循环与带标签的 break：标签名同时出现在 while 节点与 break 节点上。
CUPEL_TEST(parse_control, labeled_loop_and_labeled_break) {
    Parsed p{
        "f: () = {\n"
        "    outer: while true {\n"
        "        break outer;\n"
        "    }\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto loop = p.child(body, 0);
    CUPEL_CHECK(p.kind(loop) == NodeKind::while_stmt);
    CUPEL_CHECK((p.ast().node(loop).flags & kFlagHasLabel) != 0);
    CUPEL_CHECK_EQ(p.name(loop), std::string_view{"outer"});
    const auto inner = p.child(loop, 1);
    const auto brk = p.child(inner, 0);
    CUPEL_CHECK(p.kind(brk) == NodeKind::break_stmt);
    CUPEL_CHECK((p.ast().node(brk).flags & kFlagHasLabel) != 0);
    CUPEL_CHECK_EQ(p.name(brk), std::string_view{"outer"});
}
