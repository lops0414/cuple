// unsafe 块的边界（§2.1）：块内允许指针运算，块外必须报 E_SEMA_0206。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"
#include "sema/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;
using namespace cupel_test;

// —— 解析层：unsafe 的结构形态 ——

CUPEL_TEST(parse_unsafe, unsafe_block_is_statement_node) {
    Parsed p{"f: () = { unsafe { } }"};
    CUPEL_CHECK(p.ok());
    const auto stmt = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(stmt) == NodeKind::unsafe_block);
}

CUPEL_TEST(parse_unsafe, unsafe_wraps_exactly_one_inner_block) {
    Parsed p{
        "f: () = {\n"
        "    unsafe {\n"
        "        x := 1;\n"
        "    }\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto stmt = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(stmt) == NodeKind::unsafe_block);
    CUPEL_CHECK_EQ(p.ast().children(stmt).size(), std::size_t{1});
    CUPEL_CHECK(p.kind(p.child(stmt, 0)) == NodeKind::block);
}

CUPEL_TEST(parse_unsafe, unsafe_as_expression_position_is_rejected_without_hanging) {
    // 表达式位置出现 unsafe：必须报"只能出现在语句位置"，且游标必须前进（否则死循环）
    Parsed p{"f: () -> int = { return unsafe { 1; }; }"};
    CUPEL_CHECK(!p.ok());
    bool saw_low_unsupported = false;
    for (const auto& d : p.diags()) {
        if (d.code == ErrCode::low_unsupported) saw_low_unsupported = true;
    }
    CUPEL_CHECK(saw_low_unsupported);
}

CUPEL_TEST(parse_unsafe, pointer_syntax_parses_without_semantic_judgement) {
    // 解析层不判断 unsafe：`*p` 与 `&x` 在块内外都能解析出来
    Parsed p{
        "f: (p: int) -> int = {\n"
        "    return *p;\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto ret = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(p.child(ret, 0)) == NodeKind::deref);
}

// —— 语义层：unsafe 隔离 ——

CUPEL_TEST(parse_unsafe, deref_outside_unsafe_is_e_sema_0206) {
    Analyzed a{"f: () = {\n    x := 1;\n    *x;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unsafe_required));
}

CUPEL_TEST(parse_unsafe, deref_inside_unsafe_is_allowed) {
    Analyzed a{
        "f: () = unsafe {\n"
        "    x := 1;\n"
        "    p := &x;\n"
        "    *p;\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
}

CUPEL_TEST(parse_unsafe, address_of_outside_unsafe_is_e_sema_0206) {
    Analyzed a{"f: () = {\n    x := 1;\n    &x;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unsafe_required));
}

CUPEL_TEST(parse_unsafe, unprotected_section_does_not_leak_out_of_the_block) {
    // unsafe 的作用域必须局限在块内：块外再解引用仍然报错
    Analyzed a{
        "f: () = {\n"
        "    x := 1;\n"
        "    unsafe { }\n"
        "    *x;\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_unsafe_required));
}
