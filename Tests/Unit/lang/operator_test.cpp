// 类的运算符重载（§2.6）：`operator@` 是普通成员函数，调用点按运算符记法派发。
// 这里覆盖：算术/复合赋值/下标、无体 <=> 的 memberwise 生成、以及缺重载时的编译期诊断。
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

    [[nodiscard]] auto has_code(ErrCode c) const -> bool {
        for (const auto& d : diagnostics) {
            if (d.code == c) return true;
        }
        return false;
    }
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<operator>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    out.output = std::string{vm->output()};
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    return out;
}

constexpr std::string_view kVec2 = R"(
import std;

Vec2: type = {
    x: double = 0.0;
    y: double = 0.0;

    operator=: (out this, x_: double, y_: double) = { x = x_; y = y_; }
    operator+: (this, that: Vec2) -> Vec2 = { return Vec2(x + that.x, y + that.y); }
    operator+=: (inout this, that: Vec2) = { x += that.x; y += that.y; }
    operator[]: (this, i: int) -> double = {
        if i == 0 { return x; }
        return y;
    }
}
)";

}  // namespace

// FEAT-OPS-001：operator+ / operator+= 按成员函数派发，调用点没有运行期魔法。
CUPEL_TEST(operator, arithmetic_and_compound_assign) {
    auto r = run_source(std::string{kVec2} + R"(
main: () -> int = {
    a := Vec2(1.0, 2.0);
    b := Vec2(10.0, 20.0);
    c := a + b;
    std::println("c = (c.x)$, (c.y)$");
    a += c;
    std::println("a = (a.x)$, (a.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"c = 11, 22\na = 12, 24\n"}));
}

// FEAT-OPS-002：operator[] 是后缀下标，返回类型由声明决定。
CUPEL_TEST(operator, subscript_returns_declared_type) {
    auto r = run_source(std::string{kVec2} + R"(
main: () -> int = {
    a := Vec2(3.0, 4.0);
    std::println("a[0] = (a[0])$, a[1] = (a[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"a[0] = 3, a[1] = 4\n"}));
}

// FEAT-OPS-003：`operator<=>` / `operator==` 省略函数体 ⇒ memberwise 生成。
// 当前实现把这两个形态直接映射到"成员逐个字典序比较"，不产生调用。
CUPEL_TEST(operator, memberwise_comparison_when_body_is_omitted) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: double = 0.0;
    y: double = 0.0;
    operator=: (out this, x_: double, y_: double) = { x = x_; y = y_; }
    operator<=>: (this, that: Vec2) -> std::strong_ordering;
    operator==: (this, that: Vec2) -> bool;
}

main: () -> int = {
    a := Vec2(1.0, 2.0);
    b := Vec2(1.0, 2.0);
    c := Vec2(1.0, 3.0);
    if a == b { std::println("a == b"); }
    if a < c { std::println("a < c"); }
    if !(c < a) { std::println("not c < a"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"a == b\na < c\nnot c < a\n"}));
}

// 反向约束：用户类型没有 operator+ 时必须编译期报错，不能静默当成数值运算。
CUPEL_TEST(operator, missing_operator_is_rejected) {
    auto r = run_source(R"(
import std;

Plain: type = {
    x: double = 0.0;
    operator=: (out this, x_: double) = { x = x_; }
}

main: () -> int = {
    a := Plain(1.0);
    b := Plain(2.0);
    c := a + b;
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 反向约束：`operator[]` 缺声明时也必须是编译期诊断（不能落到 vector 路径）。
CUPEL_TEST(operator, missing_subscript_is_rejected) {
    auto r = run_source(R"(
Plain: type = {
    x: i64 = 0;
    operator=: (out this, x_: i64) = { x = x_; }
}

main: () -> int = {
    a := Plain(1);
    return a[0];
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}