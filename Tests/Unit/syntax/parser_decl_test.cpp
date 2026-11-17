// 声明与函数形态：类型右置 / := / 参数修饰符 / 表达式体（§18.1 parse_decl_test.cpp）
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;

#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;

CUPEL_TEST(parse_decl, typed_declaration) {
    cupel_test::Parsed p{"x: int = 42;"};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{1});
    auto d = p.item(0);
    CUPEL_CHECK(p.kind(d) == NodeKind::decl);
    CUPEL_CHECK_EQ(std::string{p.name(d)}, std::string{"x"});
    CUPEL_CHECK(p.ast().type(p.ast().node(d).b).prim == Prim::int32);
    CUPEL_CHECK_EQ(p.int_value(p.child(d, 0)), std::int64_t{42});
}

CUPEL_TEST(parse_decl, deduced_declaration) {
    cupel_test::Parsed p{"y := 42;"};
    CUPEL_CHECK(p.ok());
    auto d = p.item(0);
    CUPEL_CHECK(p.kind(d) == NodeKind::decl);
    CUPEL_CHECK((p.ast().node(d).flags & 1u) != 0);  // 推导标记
}

CUPEL_TEST(parse_decl, function_expression_body) {
    cupel_test::Parsed p{"g: (x: int) -> x * x;"};
    CUPEL_CHECK(p.ok());
    auto f = p.item(0);
    CUPEL_CHECK(p.kind(f) == NodeKind::func_decl);
    CUPEL_CHECK_EQ(std::string{p.name(f)}, std::string{"g"});
    auto body = p.child(f, 1);  // 0 = 参数，1 = 函数体块
    CUPEL_CHECK(p.kind(body) == NodeKind::block);
    auto stmt = p.child(body, 0);
    CUPEL_CHECK(p.kind(stmt) == NodeKind::expr_stmt);
    CUPEL_CHECK(p.kind(p.child(stmt, 0)) == NodeKind::binary);
    CUPEL_CHECK(p.op(p.child(stmt, 0)) == Op::mul);
}

CUPEL_TEST(parse_decl, function_block_body_with_return) {
    cupel_test::Parsed p{"f: (x: int) -> int = { return x * 2; }"};
    CUPEL_CHECK(p.ok());
    auto ret = p.child(p.body_of_first_func(), 0);
    CUPEL_CHECK(p.kind(ret) == NodeKind::return_stmt);
    CUPEL_CHECK(p.op(p.child(ret, 0)) == Op::mul);
}

CUPEL_TEST(parse_decl, parameter_modifiers) {
    cupel_test::Parsed p{"add_one: (inout x: int) = { x += 1; }"};
    CUPEL_CHECK(p.ok());
    auto param = p.child(p.item(0), 0);
    CUPEL_CHECK(p.kind(param) == NodeKind::param);
    CUPEL_CHECK(p.ast().node(param).pass == Pass::inout);
    CUPEL_CHECK_EQ(std::string{p.name(param)}, std::string{"x"});
}

CUPEL_TEST(parse_decl, multiple_parameters) {
    cupel_test::Parsed p{"a: (x: int, y: float64) -> float64 = { return y; }"};
    CUPEL_CHECK(p.ok());
    auto f = p.item(0);
    CUPEL_CHECK_EQ(p.ast().child_count(f), 3u);  // x, y, body
}

CUPEL_TEST(parse_decl, import_and_module_are_accepted) {
    cupel_test::Parsed p{"module;\nimport std;\nmain: () -> int = { return 0; }"};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{2});  // import + main
    CUPEL_CHECK(p.kind(p.item(0)) == NodeKind::import_decl);
    CUPEL_CHECK_EQ(std::string{p.name(p.item(0))}, std::string{"std"});
    CUPEL_CHECK(p.kind(p.item(1)) == NodeKind::func_decl);
}

CUPEL_TEST(parse_decl, qualified_import_name) {
    cupel_test::Parsed p{"import std.thread;"};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(std::string{p.name(p.item(0))}, std::string{"std.thread"});
}

CUPEL_TEST(parse_decl, local_function_declaration) {
    cupel_test::Parsed p{
        "main: () -> int = {\n"
        "    fib: (n: int) -> int = { return if n < 2 { n } else { fib(n-1) + fib(n-2); }; };\n"
        "    return fib(10);\n"
        "}\n"};
    CUPEL_CHECK(p.ok());
    auto body = p.body_of_first_func();
    CUPEL_CHECK_EQ(p.ast().child_count(body), 2u);
    CUPEL_CHECK(p.kind(p.child(body, 0)) == NodeKind::func_decl);
}

CUPEL_TEST(parse_decl, missing_semicolon_reports_expected_token) {
    cupel_test::Parsed p{"x: int = 42"};
    CUPEL_CHECK(!p.ok());
    CUPEL_CHECK(p.diags().front().code == ErrCode::syn_expected_token);
}

// 类型名解析：parser 不做"类型是否存在"的判定（用户类型可以在文件后面定义），
// 该判定属于 sema（见 sema/type_test.cpp 的 unknown_user_type_is_rejected）。
CUPEL_TEST(parse_decl, user_type_name_is_kept_for_sema) {
    cupel_test::Parsed p{"x: Widget = 1;"};
    CUPEL_CHECK(p.ok());
}
