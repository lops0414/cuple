// 端到端：源码 → 词法/语法 → 语义 → wasm → 内置 VM 执行 → stdout（§1.3 解释通路）。
import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::vector<Diagnostic> diagnostics{};
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<e2e>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    out.output = std::string{vm->output()};
    return out;
}

}  // namespace

CUPEL_TEST(e2e, hello_world_prints_one_line) {
    auto r = run_source("main: () = {\n    std::println(\"hello\");\n}\n");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hello\n"});
}

CUPEL_TEST(e2e, println_substitutes_arguments_in_order) {
    auto r = run_source(
        "main: () = {\n"
        "    std::println(\"x={} y={}\", 42, 7);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"x=42 y=7\n"});
}

// 格式串只有 `{}` 占位与 `{{` / `}}` 两种元语法；转义必须就地展开成字面量，
// 否则 `"{{}}"` 会被拆成"残缺占位符 + 多余右花括号"。
CUPEL_TEST(e2e, println_brace_escapes_are_literal) {
    auto r = run_source(
        "main: () = {\n"
        "    std::println(\"{{}} literal\");\n"
        "    std::println(\"{{{}}}\", 1);\n"
        "    std::println(\"tail }}\");\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"{} literal\n{1}\ntail }\n"});
}

CUPEL_TEST(e2e, println_prints_each_scalar_type) {
    auto r = run_source(
        "main: () = {\n"
        "    std::println(\"{} {} {} {}\", 42, 9000000000, 1.5, true);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 9000000000 1.5 true\n"});
}

CUPEL_TEST(e2e, arithmetic_expression_folds_at_runtime) {
    auto r = run_source(
        "main: () = {\n"
        "    x := 3 * 4 + 2;\n"
        "    std::println(\"{}\", x);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"14\n"});
}

CUPEL_TEST(e2e, recursive_fib_returns_55) {
    auto r = run_source(
        "fib: (n: int) -> int = {\n"
        "    if n < 2 { return n; }\n"
        "    return fib(n - 1) + fib(n - 2);\n"
        "}\n"
        "main: () = {\n"
        "    std::println(\"fib(10)={}\", fib(10));\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"fib(10)=55\n"});
}

CUPEL_TEST(e2e, while_loop_accumulates) {
    auto r = run_source(
        "main: () = {\n"
        "    sum := 0;\n"
        "    i := 0;\n"
        "    while i < 10 {\n"
        "        sum += i;\n"
        "        i += 1;\n"
        "    }\n"
        "    std::println(\"sum={}\", sum);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sum=45\n"});
}

CUPEL_TEST(e2e, if_else_expression_value) {
    auto r = run_source(
        "sign: (n: int) -> int = {\n"
        "    return if n < 0 { 0 - 1 } else { 1 };\n"
        "}\n"
        "main: () = {\n"
        "    std::println(\"{} {}\", sign(-4), sign(9));\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"-1 1\n"});
}

CUPEL_TEST(e2e, bool_argument_prints_true_false) {
    auto r = run_source(
        "main: () = {\n"
        "    b := 1 < 2;\n"
        "    std::println(\"{}\", b);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true\n"});
}

CUPEL_TEST(e2e, sqrt_builtin_returns_integral_double) {
    auto r = run_source(
        "main: () = {\n"
        "    r := std::sqrt(9.0);\n"
        "    std::println(\"{}\", r);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"});
}

CUPEL_TEST(e2e, i64_variables_keep_64_bit_precision) {
    auto r = run_source(
        "main: () = {\n"
        "    big: i64 = 4000000000;\n"
        "    big += 1000000000;\n"
        "    std::println(\"{}\", big);\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5000000000\n"});
}

CUPEL_TEST(e2e, multiple_functions_compose) {
    auto r = run_source(
        "add: (a: int, b: int) -> int = {\n"
        "    return a + b;\n"
        "}\n"
        "twice: (x: int) -> int = {\n"
        "    return add(x, x);\n"
        "}\n"
        "main: () = {\n"
        "    std::println(\"{}\", twice(21));\n"
        "}\n");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n"});
}

CUPEL_TEST(e2e, syntax_error_is_reported_not_crashed) {
    auto r = run_source("main: () = {\n    x := ;\n}\n");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(!r.diagnostics.empty());
}

CUPEL_TEST(e2e, sema_error_is_reported_not_crashed) {
    auto r = run_source("main: () = {\n    undefined_name;\n}\n");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(!r.diagnostics.empty());
    bool found = false;
    for (const auto& d : r.diagnostics) {
        if (d.code == ErrCode::sema_unknown_identifier) found = true;
    }
    CUPEL_CHECK(found);
}
