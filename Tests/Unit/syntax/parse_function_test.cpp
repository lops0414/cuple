// 函数声明与函数体的各种写法（§2.1：`= expr` 简写、`= { }` 块体、参数修饰符、返回类型）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;
using namespace cupel_test;

CUPEL_TEST(parse_function, expression_body_becomes_return_value) {
    // cpp2 的 `f: () -> int = 42;` 等价于 `{ return 42; }`
    Parsed p{"f: () -> int = 42;"};
    CUPEL_CHECK(p.ok());
    // 解析器把简写体统一规范成 block + 表达式语句（lower 才决定要不要 return）
    const auto body = p.body_of_first_func();
    CUPEL_CHECK(p.kind(body) == NodeKind::block);
    const auto stmt = p.child(body, 0);
    CUPEL_CHECK(p.kind(stmt) == NodeKind::expr_stmt);
    CUPEL_CHECK(p.kind(p.child(stmt, 0)) == NodeKind::int_lit);
    CUPEL_CHECK_EQ(p.int_value(p.child(stmt, 0)), 42);
}

CUPEL_TEST(parse_function, block_body_with_return) {
    Parsed p{"f: () -> int = { return 7; }"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    CUPEL_CHECK(p.kind(body) == NodeKind::block);
    const auto stmt = p.child(body, 0);
    CUPEL_CHECK(p.kind(stmt) == NodeKind::return_stmt);
}

CUPEL_TEST(parse_function, void_function_has_no_return_type) {
    Parsed p{"g: () = { }"};
    CUPEL_CHECK(p.ok());
    const auto fn = p.item(0);
    CUPEL_CHECK(p.kind(fn) == NodeKind::func_decl);
    CUPEL_CHECK_EQ(p.name(fn), std::string_view{"g"});
}

CUPEL_TEST(parse_function, parameter_modifiers_are_preserved) {
    Parsed p{"h: (a: int, inout b: int, move c: int, out d: int) = { }"};
    CUPEL_CHECK(p.ok());
    const auto fn = p.item(0);
    std::vector<syntax::Pass> passes;
    for (auto c : p.ast().children(fn)) {
        if (p.kind(c) == NodeKind::param) passes.push_back(p.ast().node(c).pass);
    }
    CUPEL_CHECK_EQ(passes.size(), std::size_t{4});
    if (passes.size() == 4) {
        CUPEL_CHECK(passes[0] == syntax::Pass::copy);  // v0.20：无修饰符默认 copy
        CUPEL_CHECK(passes[1] == syntax::Pass::inout);
        CUPEL_CHECK(passes[2] == syntax::Pass::move_);
        CUPEL_CHECK(passes[3] == syntax::Pass::out);
    }
}

CUPEL_TEST(parse_function, local_function_inside_body) {
    Parsed p{
        "outer: () -> int = {\n"
        "    inner: (n: int) -> int = { return n + 1; }\n"
        "    return inner(1);\n"
        "}"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto first_stmt = p.child(body, 0);
    CUPEL_CHECK(p.kind(first_stmt) == NodeKind::func_decl);
    CUPEL_CHECK_EQ(p.name(first_stmt), std::string_view{"inner"});
}

CUPEL_TEST(parse_function, unsafe_body_is_accepted) {
    // `= unsafe { ... }`：整个函数体都是 unsafe 的（§2.1）
    Parsed p{"f: (p: int) -> int = unsafe { return p; }"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    CUPEL_CHECK(p.kind(body) == NodeKind::unsafe_block);
}

CUPEL_TEST(parse_function, forward_reference_is_a_parse_time_non_issue) {
    // 解析层不关心声明顺序（语义层才做符号解析），这里只断言两个声明都在
    Parsed p{
        "a: () -> int = { return b(); }\n"
        "b: () -> int = { return 1; }\n"};
    CUPEL_CHECK(p.ok());
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{2});
}

CUPEL_TEST(parse_function, call_with_multiple_arguments) {
    Parsed p{"f: () -> int = { return g(1, 2, 3); }"};
    CUPEL_CHECK(p.ok());
    const auto body = p.body_of_first_func();
    const auto ret = p.child(body, 0);
    const auto call = p.child(ret, 0);
    CUPEL_CHECK(p.kind(call) == NodeKind::call);
    CUPEL_CHECK_EQ(p.ast().children(call).size(), std::size_t{4});  // callee + 3 实参
}

CUPEL_TEST(parse_function, declaration_without_body_is_e_low_0300) {
    // Cpp2 允许前置声明，但 v0.1 没有链接期符号表，因此明确报"尚未实现"，
    // 而不是悄悄产出一个没有 body 的函数节点（那会在 lower 里变成空函数，静默改变语义）。
    Parsed p{"f: () -> int;"};
    CUPEL_CHECK(!p.ok());
    CUPEL_CHECK(p.diags().front().code == ErrCode::low_unsupported);
    CUPEL_CHECK_EQ(p.nodes().size(), std::size_t{0});
}

// v0.17 ㉞：cpp2 的 lambda 形态是 `:(...) -> T = { ... }`（无捕获列表），
// 不是 Cpp1 的 `[](...) {}`。语法层把它提升成挂在当前函数下的合成函数。
CUPEL_TEST(parse_function, cpp2_lambda_with_leading_colon) {
    Parsed p{
        "f: () = {\n"
        "    pred := :(x: int) -> bool = { return x > 0; };\n"
        "}"};
    CUPEL_CHECK(p.ok());
    bool found = false;
    for (auto c : p.ast().children(p.item(0))) {
        if (p.kind(c) == NodeKind::func_decl && p.name(c).starts_with("_lambda_")) found = true;
    }
    CUPEL_CHECK(found);
}

// §2.6：`operator+` / `operator[]` 这类声明名在词法/语法层合并成单个标识符
// （cppfront 的 lex.h:768-824 行为；cpp2 里运算符就是普通函数名）。
CUPEL_TEST(parse_function, operator_overload_names_are_merged) {
    Parsed p{
        "T: type = {\n"
        "    operator+: (this, that: T) -> T = { return that; }\n"
        "    operator[]: (this, i: int) -> int = { return i; }\n"
        "    operator<=>: (this, that: T) -> std::strong_ordering;\n"
        "}"};
    CUPEL_CHECK(p.ok());
    std::vector<std::string_view> names;
    for (auto c : p.ast().children(p.item(0))) {
        if (p.kind(c) == NodeKind::func_decl) names.push_back(p.name(c));
    }
    CUPEL_CHECK(std::ranges::find(names, std::string_view{"operator+"}) != names.end());
    CUPEL_CHECK(std::ranges::find(names, std::string_view{"operator[]"}) != names.end());
    CUPEL_CHECK(std::ranges::find(names, std::string_view{"operator<=>"}) != names.end());
}
