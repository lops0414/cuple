// 脚本函数的真多值返回（F22）：`-> (q: T, r: U)` + `return (a, b);` + `(q, r) := f(...)`。
//
// 与 §9.4 的宿主多返回值不同：宿主 schema 的两个结果由 lower 打包进脚本侧
// `std::pair` 载体；这里的脚本函数把 N 个结果直接写进 wasm 函数签名的 results，
// 调用点一次 `call` 后按序落进 N 个局部 —— 没有打包/拆包，也没有 sret。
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
        return std::ranges::any_of(diagnostics, [c](const Diagnostic& d) { return d.code == c; });
    }

    /// 第一条该错误码的诊断所在行（0 = 没有该诊断）。
    [[nodiscard]] auto line_of(ErrCode c) const -> unsigned {
        for (const auto& d : diagnostics) {
            if (d.code == c) return d.pos.line;
        }
        return 0;
    }
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<func>");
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

}  // namespace

// 两个 i64 分量：声明、return、调用点解包全链路。
CUPEL_TEST(func, multi_return_two_i64) {
    auto r = run_source(R"(
import std;

divmod: (a: i64, b: i64) -> (q: i64, r: i64) = {
    return (a / b, a % b);
}

main: () -> int = {
    (q, r) := divmod(9, 4);
    std::println("(q)$ (r)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 1\n"});
}

// 混合分量类型：i64 + f64（两个结果各自按自己的 wasm 车道搬运）。
CUPEL_TEST(func, multi_return_mixed_i64_f64) {
    auto r = run_source(R"(
import std;

split: (a: i64, b: i64) -> (whole: i64, frac: f64) = {
    return (a / b, (a % b) as f64 / b as f64);
}

main: () -> int = {
    (w, f) := split(9, 4);
    std::println("(w)$ (f)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 0.25\n"});
}

// 解包后的名字是普通局部：能参与算术、能再次作为多值调用的实参。
CUPEL_TEST(func, multi_return_values_are_ordinary_locals) {
    auto r = run_source(R"(
import std;

divmod: (a: i64, b: i64) -> (q: i64, r: i64) = {
    return (a / b, a % b);
}

main: () -> int = {
    (q, r) := divmod(17, 5);
    sum := q + r;
    (q2, r2) := divmod(sum, 3);
    std::println("(q)$ (r)$ (sum)$ (q2)$ (r2)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 2 5 1 2\n"});
}

// 转发：`return g(...)` 把另一个同形多值调用的结果原样交回（零打包）。
CUPEL_TEST(func, multi_return_forwarding_call) {
    auto r = run_source(R"(
import std;

divmod: (a: i64, b: i64) -> (q: i64, r: i64) = {
    return (a / b, a % b);
}

pass_through: (a: i64, b: i64) -> (q: i64, r: i64) = {
    return divmod(a, b);
}

main: () -> int = {
    (q, r) := pass_through(7, 3);
    std::println("(q)$ (r)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 1\n"});
}

// if/else 两臂各自 return 多值：函数末尾的校验形状不能要求"落空"再给结果。
CUPEL_TEST(func, multi_return_branched_returns) {
    auto r = run_source(R"(
import std;

choose: (c: bool) -> (x: i64, y: f64) = {
    if c {
        return (1, 1.5);
    } else {
        return (2, 2.5);
    }
}

main: () -> int = {
    (x, y) := choose(false);
    std::println("(x)$ (y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 2.5\n"});
}

// 泛型函数的多值返回：分量里的类型参数在实例化点被替换（`subst_type` 走 args）。
CUPEL_TEST(func, multi_return_generic_instantiation) {
    auto r = run_source(R"(
import std;

pair_of: <T: type> (a: T, b: T) -> (x: T, y: T) = {
    return (a, b);
}

main: () -> int = {
    (p, q) := pair_of(3, 4);
    std::println("(p)$ (q)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 4\n"});
}

// 负向：分量个数与声明不符 → E_SEMA_0202，位置指向 return 语句。
CUPEL_TEST(func, multi_return_component_count_mismatch) {
    auto r = run_source(R"(
import std;

two: () -> (a: i64, b: i64) = {
    return (1);
}

main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_arity_mismatch));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::sema_arity_mismatch), 5u);
}

// 负向：非标量分量（std::string）明确拒绝，不静默按句柄位型返回。
CUPEL_TEST(func, multi_return_non_scalar_component_rejected) {
    auto r = run_source(R"(
import std;

bad: () -> (a: i64, b: std::string) = {
    return (1, "x");
}

main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::low_unsupported), 4u);
}

// 负向：多值结果被当单值用（`x := f(...)`）→ E_SEMA_0201，提示先解包。
CUPEL_TEST(func, multi_return_as_single_value_rejected) {
    auto r = run_source(R"(
import std;

divmod: (a: i64, b: i64) -> (q: i64, r: i64) = {
    return (a / b, a % b);
}

main: () -> int = {
    x := divmod(9, 4);
    std::println("(x)$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::sema_type_mismatch), 9u);
}