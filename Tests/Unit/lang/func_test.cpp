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

// ===========================================================================
// 标量 `out` 参数（§22.3.1 第 5 条）：形参不在 wasm 参数表里，而是当作额外的
// 返回值追加在 results 末尾；调用点 `f(..., a, b)`（与用户类型 out 同一写法，
// 不带 `out` 标记）在 call 之后按逆序把结果写回实参变量。
// ===========================================================================

// 两个 i64 out：赋值 → 返回 → 调用点写回全链路。
CUPEL_TEST(func, out_param_two_i64) {
    auto r = run_source(R"(
import std;

split: (x: i64, out q: i64, out r: i64) = {
    q = x / 2;
    r = x % 2;
}

main: () -> int = {
    a: i64 = 0;
    b: i64 = 0;
    split(9, a, b);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 1\n"});
}

// 混合车道：i32 + f64 + bool 各自按自己的 wasm 类型写回（没有位拼接/截断）。
CUPEL_TEST(func, out_param_mixed_i32_f64_bool) {
    auto r = run_source(R"(
import std;

classify: (n: i64, out small: i32, out scaled: f64, out positive: bool) = {
    small = n as i32;
    scaled = n as f64 / 4.0;
    positive = n > 0;
}

main: () -> int = {
    s: i32 = 0;
    f: f64 = 0.0;
    p: bool = false;
    classify(9, s, f, p);
    std::println("(s)$ (f)$ (p)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"9 2.25 true\n"});
}

// 显式标量返回值 + out：wasm 结果序是 [返回值, out...]，调用点先写回 out，
// 返回值仍留在栈上作为表达式值。
CUPEL_TEST(func, out_param_with_scalar_return) {
    auto r = run_source(R"(
import std;

find_max: (a: i64, b: i64, out which: i64) -> i64 = {
    if a >= b {
        which = 0;
        return a;
    }
    which = 1;
    return b;
}

main: () -> int = {
    w: i64 = -1;
    m := find_max(3, 7, w);
    std::println("(m)$ (w)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 1\n"});
}

// void 函数没有显式 return：函数体末尾（含 if/else 两条路径）统一把 out 局部
// 压栈交回。两条路径都走隐式落尾，验证块合并后的栈形状。
CUPEL_TEST(func, out_param_implicit_fallthrough_branches) {
    auto r = run_source(R"(
import std;

compute: (n: i64, out a: i64, out b: i64) = {
    if n > 0 {
        a = n;
        b = n * 2;
    } else {
        a = 0 - n;
        b = 0;
    }
}

main: () -> int = {
    x: i64 = -1;
    y: i64 = -1;
    compute(-3, x, y);
    std::println("(x)$ (y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 0\n"});
}

// 提前 `return;`（void + out）：同样要把 out 值带上，不能走"裸 return"。
CUPEL_TEST(func, out_param_early_return_void) {
    auto r = run_source(R"(
import std;

early: (out v: i64) = {
    v = 1;
    if v > 0 {
        return;
    }
    v = 2;
}

main: () -> int = {
    x: i64 = -1;
    early(x);
    std::println("(x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1\n"});
}

// 写回目标是**模块级变量**：多值结果是局部、写回却要走 wasm global。
CUPEL_TEST(func, out_param_targets_global) {
    auto r = run_source(R"(
import std;

g: i64 = 0;

set_global: (out v: i64) = {
    v = 42;
}

main: () -> int = {
    set_global(g);
    std::println("(g)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n"});
}

// `inout`（用户类型按地址回写）与标量 `out`（多值返回）在同一次调用里共存：
// 两条通路互不干扰，用户类型 out 继续按地址传。
CUPEL_TEST(func, out_param_coexists_with_inout_user_type) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i32;
    y: i32;
}

scale: (inout v: Vec2, out total: i64) = {
    v.x = v.x * 2;
    v.y = v.y * 3;
    total = (v.x + v.y) as i64;
}

main: () -> int = {
    v: Vec2 = ();
    v.x = 2;
    v.y = 5;
    t: i64 = 0;
    scale(v, t);
    std::println("(v.x)$ (v.y)$ (t)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 15 19\n"});
}

// 用户类型 `out` 保持现状（调用方给存储、按地址回写），不被标量 out 的改动影响。
CUPEL_TEST(func, out_param_user_type_still_address) {
    auto r = run_source(R"(
import std;

G: type = {
    n: i64 = 0;
}

fill: (out g: G) = {
    g.n = 7;
}

main: () -> int = {
    o: G = ();
    fill(o);
    std::println("(o.n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7\n"});
}

// 函数体以尾表达式给返回值（没有显式 `return`）：显式返回值先留在栈上，
// out 值在帧恢复之后再压栈，栈序仍是 [返回值, out...]。
CUPEL_TEST(func, out_param_with_tail_expression_return) {
    auto r = run_source(R"(
import std;

ratio: (x: i64, out rem: i64) -> f64 = {
    rem = x % 4;
    x as f64 / 4.0
}

main: () -> int = {
    rem: i64 = -1;
    q := ratio(9, rem);
    std::println("(q)$ (rem)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.25 1\n"});
}

// post(r: ...) 与 out 的顺序：r 必须绑定**显式返回值**，不能被随后压栈的
// out 值顶掉（否则 local_tee 会把 out 值写进 r，契约判错）。
CUPEL_TEST(func, out_param_with_post_contract) {
    auto r = run_source(R"(
import std;

keep: (a: i64, out seen: i64)
    post(r: r == a)
    -> i64 =
{
    seen = a + 1;
    return a;
}

main: () -> int = {
    s: i64 = 0;
    m := keep(5, s);
    std::println("(m)$ (s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 6\n"});
}

// out 形参**不必尾随**：槽序是「wasm 形参 → 隐藏 sret → out 局部」，
// 调用点按源语言形参顺序求值，所以 `(out a, x, out b)` 也能正确写回。
CUPEL_TEST(func, out_param_interleaved_with_in_param) {
    auto r = run_source(R"(
import std;

mix: (out a: i64, x: i64, out b: i64) = {
    a = x + 1;
    b = x + 2;
}

main: () -> int = {
    p: i64 = 0;
    q: i64 = 0;
    mix(p, 10, q);
    std::println("(p)$ (q)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"11 12\n"});
}

// 泛型函数的标量 out：模板实例化后形参类型是具体标量，走同一条多值返回通路。
CUPEL_TEST(func, out_param_generic_instantiation) {
    auto r = run_source(R"(
import std;

setv: <T: type> (out x: T, v: T) = {
    x = v;
}

main: () -> int = {
    a: i64 = 0;
    b: f64 = 0.0;
    setv(a, 7);
    setv(b, 1.5);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 1.5\n"});
}

// 负向：泛型实例化同样要求 out 实参是变量（这条路径不走 check_call_args）。
CUPEL_TEST(func, out_param_generic_requires_lvalue) {
    auto r = run_source(R"(
import std;

setv: <T: type> (out x: T, v: T) = {
    x = v;
}

main: () -> int = {
    setv(5, 7);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::syn_bad_assignment_target));
}

// 展开保护路径（帧内有对象槽 + 可能抛）：显式返回值走 $done 块带出，
// out 值等块结束后再从局部压栈——两者都不能丢。
CUPEL_TEST(func, out_param_with_unwind_protection) {
    auto r = run_source(R"(
import std;

G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
}

compute: (out x: i64, out y: i64) -> i64 = {
    g: G = G(1);
    x = 10;
    y = 20;
    if x > 0 {
        return 7;
    } else {
        throw(1);
    }
    return 0;
}

main: () -> int = {
    a: i64 = 0;
    b: i64 = 0;
    std::println("(compute(a, b))$ (a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 10 20\n"});
}

// 负向：标量 out 实参必须是变量（字面量没有可写回的存储）。
CUPEL_TEST(func, out_param_requires_lvalue) {
    auto r = run_source(R"(
import std;

split: (x: i64, out q: i64, out r: i64) = {
    q = x / 2;
    r = x % 2;
}

main: () -> int = {
    b: i64 = 0;
    split(9, 3, b);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::syn_bad_assignment_target));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::syn_bad_assignment_target), 11u);
}

// 负向：标量 out 目前只支持自由函数（成员函数的调用约定还没接多值结果）。
CUPEL_TEST(func, out_param_member_function_rejected) {
    auto r = run_source(R"(
import std;

C: type = {
    n: i64 = 0;
    put: (out x: i64) = { x = 1; }
}

main: () -> int = {
    c: C = ();
    v: i64 = 0;
    c.put(v);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：标量 out 与显式多值返回不组合（都会占用 wasm 多结果位，调用点无法区分）。
CUPEL_TEST(func, out_param_with_multi_return_rejected) {
    auto r = run_source(R"(
import std;

both: (out x: i64) -> (a: i64, b: i64) = {
    x = 0;
    return (1, 2);
}

main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}