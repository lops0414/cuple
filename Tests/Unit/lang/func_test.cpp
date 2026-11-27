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

// F22 上限 16：声明、return、解包全链路（脚本侧 wasm multi-value，不经宿主 ABI）。
// 16 是 `cupel::wasm::kMaxFuncResults`：解释器用定长 16 元数组搬结果。
CUPEL_TEST(func, multi_return_sixteen_components) {
    auto r = run_source(R"(
import std;

sixteen: () -> (a: i64, b: i64, c: i64, d: i64, e: i64, f: i64, g: i64, h: i64,
                i: i64, j: i64, k: i64, l: i64, m: i64, n: i64, o: i64, p: i64) = {
    return (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16);
}

main: () -> int = {
    (a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p) := sixteen();
    std::println("(a)$ (b)$ (c)$ (d)$ (e)$ (f)$ (g)$ (h)$ (i)$ (j)$ (k)$ (l)$ (m)$ (n)$ (o)$ (p)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16\n"});
}

// 负向：分量个数超过 16。上限是明确的 16，不是"无限"：解释器的定长搬运数组
// 与每帧固定成本决定了这个边界，超出必须在校验期/语义期明确拒绝。
CUPEL_TEST(func, multi_return_seventeen_components_rejected) {
    auto r = run_source(R"(
import std;

too_many: () -> (a: i64, b: i64, c: i64, d: i64, e: i64, f: i64, g: i64, h: i64,
                 i: i64, j: i64, k: i64, l: i64, m: i64, n: i64, o: i64, p: i64,
                 q: i64) = {
    return (1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17);
}

main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::low_unsupported), 4u);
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

// ===========================================================================
// 标量 `inout` 参数（F22 最后一项）：调用前把实参值**读入**一个普通 wasm 形参，
// 函数内可读可写；函数结束时的局部值作为额外 result 交回，调用点写回实参变量。
// 结果序 = `[显式返回值?, out1..outM, inout1..inoutN]`（out 组在前、inout 组在后，
// 各组内按声明顺序；调用点逆序写回）。用户类型/容器的 inout 仍走地址通路
// （按"是不是标量"分派），两者可以在同一次调用里共存。
// ===========================================================================

// 读入 + 写回：`x += 1` 必须基于**调用前**的值（若只写不读，n 会变成 1）。
CUPEL_TEST(func, inout_param_read_and_write_back) {
    auto r = run_source(R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    n: i64 = 41;
    bump(n);
    std::println("n=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=42\n"});
}

// 读入这一半单独钉住：累加必须看到实参的原值（10 + 5 = 15，不是 5）。
CUPEL_TEST(func, inout_param_reads_initial_value) {
    auto r = run_source(R"(
import std;

add: (inout x: i64, d: i64) = { x = x + d; }

main: () -> int = {
    n: i64 = 10;
    add(n, 5);
    std::println("(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15\n"});
}

// 与显式返回值组合：结果序 [返回, x]。`return old` 交回旧值，x 被写回新值。
CUPEL_TEST(func, inout_param_with_scalar_return) {
    auto r = run_source(R"(
import std;

take: (inout x: i64, d: i64) -> i64 = {
    old := x;
    x = x + d;
    return old;
}

main: () -> int = {
    n: i64 = 7;
    prev := take(n, 5);
    std::println("(prev)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 12\n"});
}

// 与 out 混用：out 只写、inout 读写；结果序固定为 [返回, out 组, inout 组]，
// 与形参在**源语言里的先后**无关（下面两个声明顺序给出同一组值）。
CUPEL_TEST(func, inout_param_mixed_with_out) {
    auto r = run_source(R"(
import std;

mix: (out a: i64, inout b: i64) -> i64 = {
    a = b * 2;
    b = b + 1;
    return a + b;
}

mix_reversed: (inout b: i64, out a: i64) -> i64 = {
    a = b * 2;
    b = b + 1;
    return a + b;
}

main: () -> int = {
    b: i64 = 4;
    a: i64 = 0;
    r := mix(a, b);
    std::println("(r)$ (a)$ (b)$");

    b2: i64 = 4;
    a2: i64 = 0;
    r2 := mix_reversed(b2, a2);
    std::println("(r2)$ (a2)$ (b2)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"13 8 5\n13 8 5\n"});
}

// 混合车道：f64 按 f64 车道、bool 按 i32 车道各自读入/写回，没有位拼接。
CUPEL_TEST(func, inout_param_f64_bool_components) {
    auto r = run_source(R"(
import std;

adjust: (inout f: f64, inout flag: bool) = {
    f = f * 2.0;
    flag = f > 2.0;
}

main: () -> int = {
    x: f64 = 1.25;
    b: bool = false;
    adjust(x, b);
    std::println("(x)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.5 true\n"});
}

// 提前 `return`（带显式返回值）：每条 return 路径都要把 inout 值带上。
CUPEL_TEST(func, inout_param_early_return_paths) {
    auto r = run_source(R"(
import std;

clamp: (inout x: i64) -> i64 = {
    if x > 100 {
        x = 100;
        return 1;
    }
    if x < 0 {
        x = 0;
        return -1;
    }
    return 0;
}

main: () -> int = {
    c1: i64 = 150;
    rc1 := clamp(c1);
    c2: i64 = -5;
    rc2 := clamp(c2);
    c3: i64 = 50;
    rc3 := clamp(c3);
    std::println("(rc1)$ (c1)$ (rc2)$ (c2)$ (rc3)$ (c3)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 100 -1 0 0 50\n"});
}

// void 函数 + 提前 `return;` 与 if/else 落尾：两条路径都在帧恢复后压 inout 值。
CUPEL_TEST(func, inout_param_void_early_return_and_fallthrough) {
    auto r = run_source(R"(
import std;

step: (inout x: i64, n: i64) = {
    if n > 0 {
        x = x + n;
        return;
    }
    x = x - 1;
}

main: () -> int = {
    a: i64 = 10;
    step(a, 5);
    b: i64 = 10;
    step(b, 0);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15 9\n"});
}

// 写回目标是**模块级变量**：结果写回要走 wasm global，而不是局部槽。
CUPEL_TEST(func, inout_param_targets_global) {
    auto r = run_source(R"(
import std;

g: i64 = 10;

bump_global: (inout x: i64) = { x += 1; }

main: () -> int = {
    bump_global(g);
    std::println("(g)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"11\n"});
}

// 同一次调用里标量 inout（多值返回写回）与用户类型 inout（地址写回）共存：
// 按"是不是标量"分派，两条通路互不干扰。
CUPEL_TEST(func, inout_param_coexists_with_user_type_address) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i32;
    y: i32;
}

scale: (inout v: Vec2, inout n: i64) = {
    v.x = v.x * 2;
    v.y = v.y * 3;
    n = n + (v.x + v.y) as i64;
}

main: () -> int = {
    v: Vec2 = ();
    v.x = 2;
    v.y = 5;
    n: i64 = 100;
    scale(v, n);
    std::println("(v.x)$ (v.y)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 15 119\n"});
}

// 泛型实例化：模板体的 `inout x: T` 在实例化后是具体标量，走同一条多值返回通路。
CUPEL_TEST(func, inout_param_generic_instantiation) {
    auto r = run_source(R"(
import std;

setv: <T: type> (inout x: T, v: T) = { x = v; }

main: () -> int = {
    a: i64 = 1;
    b: f64 = 1.0;
    setv(a, 7);
    setv(b, 2.5);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 2.5\n"});
}

// 循环里多次调用：每次都重新读入、写回同一个变量（不是只写回一次）。
CUPEL_TEST(func, inout_param_called_repeatedly) {
    auto r = run_source(R"(
import std;

bump5: (inout x: i64) = { x += 5; }

main: () -> int = {
    n: i64 = 0;
    i: i64 = 0;
    while i < 3 {
        bump5(n);
        i += 1;
    }
    std::println("(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15\n"});
}

// 按值返回用户类型（sret）+ inout：wasm results 只有 inout 那一个（显式返回值
// 走隐藏形参），写回之后表达式值仍是对象地址。
CUPEL_TEST(func, inout_param_with_sret_return) {
    auto r = run_source(R"(
import std;

G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
}

make: (inout x: i64) -> G = {
    x = x + 1;
    return G(x);
}

main: () -> int = {
    n: i64 = 4;
    obj := make(n);
    std::println("(obj.n)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 5\n"});
}

// 展开保护路径（帧内有对象槽 + 可能抛）：显式返回值走 $done 块带出，
// inout 值等块结束后从局部压栈——两者都不能丢。
CUPEL_TEST(func, inout_param_with_unwind_protection) {
    auto r = run_source(R"(
import std;

G: type = {
    n: i64 = 0;
    operator=: (out this, x: i64) = { n = x; }
}

unwind: (inout x: i64) -> i64 = {
    g: G = G(1);
    x = 10;
    if x > 0 {
        return 7;
    } else {
        throw(1);
    }
    return 0;
}

main: () -> int = {
    m: i64 = 0;
    r := unwind(m);
    std::println("(r)$ (m)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 10\n"});
}

// 负向：inout 实参既要读入也要写回，必须是**可写变量**；字面量 / 临时值 /
// 成员访问 / 下标都没有可写回的裸存储。
CUPEL_TEST(func, inout_param_requires_lvalue) {
    const char* const cases[] = {
        R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = { bump(41); return 0; }
)",
        R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = { bump(1 + 2); return 0; }
)",
        R"(
import std;

P: type = { n: i64 = 0; }

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    p: P = ();
    bump(p.n);
    return 0;
}
)",
        R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    v: std::vector<i64> = ();
    v.push_back(1);
    bump(v[0]);
    return 0;
}
)",
    };
    for (const auto* src : cases) {
        auto r = run_source(src);
        CUPEL_CHECK(!r.compiled);
        CUPEL_CHECK(r.has_code(ErrCode::sema_inout_const));
    }
}

// 负向：标量 inout 只支持自由函数——成员函数与构造函数的调用约定都还没接通
// 多值结果，明确拒绝而不是静默丢写回。
CUPEL_TEST(func, inout_param_member_function_rejected) {
    auto member = run_source(R"(
import std;

C: type = {
    n: i64 = 0;
    add_to: (inout x: i64) = { x += n; }
}

main: () -> int = {
    c: C = ();
    v: i64 = 1;
    c.add_to(v);
    return 0;
}
)");
    CUPEL_CHECK(!member.compiled);
    CUPEL_CHECK(member.has_code(ErrCode::low_unsupported));

    auto ctor = run_source(R"(
import std;

C: type = {
    n: i64 = 0;
    operator=: (out this, inout x: i64) = { n = x; }
}

main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!ctor.compiled);
    CUPEL_CHECK(ctor.has_code(ErrCode::low_unsupported));
}

// 负向：闭包体内的标量 inout 同样没有写回约定。
CUPEL_TEST(func, inout_param_closure_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    bump := :(inout x: i64) = { x += 1; };
    n: i64 = 1;
    bump(n);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：函数值经 call_indirect 调用时签名表达不出 pass 模式，无法写回；
// 把带标量 inout 的函数当值使用（含间接调用）必须编译期报错。
CUPEL_TEST(func, inout_param_function_value_rejected) {
    auto r = run_source(R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    f := bump;
    n: i64 = 1;
    f(n);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：thread::spawn 的入口在新执行体里跑，没有"调用方局部"可写回。
CUPEL_TEST(func, inout_param_thread_spawn_rejected) {
    auto r = run_source(R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    n: i64 = 1;
    t := thread::spawn(bump, n);
    t.join();
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：fiber 目标同理（执行体切换后没有调用方局部）。
CUPEL_TEST(func, inout_param_fiber_rejected) {
    auto r = run_source(R"(
import std;

bump: (inout x: i64) = { x += 1; }

main: () -> int = {
    n: i64 = 1;
    fiber bump(n);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：变长实参走"收进临时 vector 再传头地址"的约定，与多值写回不共存。
CUPEL_TEST(func, inout_param_with_variadic_rejected) {
    auto r = run_source(R"(
import std;

sum: (inout x: i64, xs...: i64) = { x = x + 1; }

main: () -> int = {
    n: i64 = 0;
    sum(n, 1, 2);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：标量 inout 与显式多值返回不组合（叠加后调用点无法区分结果位）。
CUPEL_TEST(func, inout_param_with_multi_return_rejected) {
    auto r = run_source(R"(
import std;

both: (inout x: i64) -> (a: i64, b: i64) = {
    x = 1;
    return (1, 2);
}

main: () -> int = {
    n: i64 = 0;
    (a, b) := both(n);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：wasm 结果上限 16。显式返回值 1 + out 15 + inout 1 = 17，必须明确报错。
CUPEL_TEST(func, inout_param_result_limit_exceeded) {
    auto r = run_source(R"(
import std;

too_many: (out a: i64, out b: i64, out c: i64, out d: i64, out e: i64,
           out f: i64, out g: i64, out h: i64, out i: i64, out j: i64,
           out k: i64, out l: i64, out m: i64, out n: i64, out o: i64,
           inout p: i64) -> i64 = {
    a = 1;
    b = 2;
    c = 3;
    d = 4;
    e = 5;
    f = 6;
    g = 7;
    h = 8;
    i = 9;
    j = 10;
    k = 11;
    l = 12;
    m = 13;
    n = 14;
    o = 15;
    p = p + 1;
    return 0;
}

main: () -> int = {
    a: i64 = 0;
    b: i64 = 0;
    c: i64 = 0;
    d: i64 = 0;
    e: i64 = 0;
    f: i64 = 0;
    g: i64 = 0;
    h: i64 = 0;
    i: i64 = 0;
    j: i64 = 0;
    k: i64 = 0;
    l: i64 = 0;
    m: i64 = 0;
    n: i64 = 0;
    o: i64 = 0;
    p: i64 = 0;
    too_many(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::low_unsupported), 4u);
}

// 负向：非数值标量（string/容器）的 inout 不走多值写回；用户类型走地址，
// 其余明确拒绝而不是静默按值拷贝。
CUPEL_TEST(func, inout_param_non_scalar_type_rejected) {
    auto r = run_source(R"(
import std;

f: (inout s: std::string) = { s = s + "x"; }

main: () -> int = {
    s := "a";
    f(s);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// UFCS 写法 `v.scale(n)`（解析成自由函数 `scale(v, n)`）：两个 inout 各自走
// 自己的通路——用户类型按地址、标量按多值返回。
CUPEL_TEST(func, inout_param_ufcs_call) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i32;
    y: i32;
}

scale: (inout v: Vec2, inout n: i64) = {
    v.x = v.x * 2;
    v.y = v.y * 3;
    n = n + (v.x + v.y) as i64;
}

main: () -> int = {
    v: Vec2 = ();
    v.x = 2;
    v.y = 5;
    n: i64 = 100;
    v.scale(n);
    std::println("(v.x)$ (v.y)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 15 119\n"});
}

// 负向：UFCS 形式的标量 inout 实参同样必须是裸变量（这条路径不走
// check_call_args，由 UFCS 分支自己的映射检查兜住）。
CUPEL_TEST(func, inout_param_ufcs_requires_lvalue) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i32;
    y: i32;
}

scale: (inout v: Vec2, inout n: i64) = {
    v.x = v.x * 2;
    n = n + (v.x + v.y) as i64;
}

main: () -> int = {
    v: Vec2 = ();
    v.scale(42);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::syn_bad_assignment_target));
}


// f64 调用，各自单态化一份实现（一个绑定只能一种类型，见下面的负向用例）。
CUPEL_TEST(lambda, generic_deduced_param_two_types) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    double_it := :(x: _) -> _ = { return x + x; };
    halve := :(x: _) -> _ = { return x / 2.0; };
    std::println("(double_it(21))$");
    std::println("(halve(5.0))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n2.5\n"});
}

// 泛型 lambda 与捕获组合：lambda 体读外层局部（创建时刻的值拷贝），实参 i64 定型。
// 降级走既有的 closure_env_new + call_indirect 通路。
CUPEL_TEST(lambda, generic_with_capture) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    base := 100;
    add_base := :(x: _) -> _ = { return x + base; };
    std::println("(add_base(23))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"123\n"});
}

// 在泛型函数体内定义并调用泛型 lambda：每个 T 实例各克隆一份（T 已替换），
// i64 与 f64 各走一次单态化。
CUPEL_TEST(lambda, generic_inside_generic_function) {
    auto r = run_source(R"(
import std;

apply_twice: <T: type>(v: T) -> T = {
    twice := :(x: _) -> _ = { return x + x; };
    return twice(v);
}

main: () -> int = {
    std::println("(apply_twice(10))$");
    std::println("(apply_twice(1.25))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"20\n2.5\n"});
}

// 形态 B：泛型函数返回「用 T 的闭包」。T 在实例化时被替换，返回体里的 lambda
// 与它的名字引用都必须解析到**这个实例自己**的那份克隆（同名但类型不同）；
// 第二行用 `_` 让返回的 lambda 再按调用点定型一次。
CUPEL_TEST(lambda, generic_function_returning_closure) {
    auto r = run_source(R"(
import std;

make_adder: <T: type>(v: T) -> ((T) -> T) = { return :(x: T) -> T = { return x + v; }; }
make_mul: <T: type>(v: T) -> ((T) -> T) = { return :(x: _) -> _ = { return x * v; }; }

main: () -> int = {
    a := make_adder(10);
    b := make_mul(2.0);
    std::println("(a(5))$");
    std::println("(b(1.25))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15\n2.5\n"});
}

// 泛型 lambda 直接作为**期望函数类型**的实参：定型点是这个实参位置，
// 捕获在创建点（也就是实参位置）解析，不需要额外标注。
CUPEL_TEST(lambda, generic_as_function_argument) {
    auto r = run_source(R"(
import std;

apply: (g: (i64) -> i64, v: i64) -> i64 = { return g(v); }

main: () -> int = {
    base := 10;
    r := apply(:(x: _) -> _ = { return x + base; }, 32);
    s := apply(:(x: _) -> _ = { return x * 2; }, 21);
    std::println("(r)$");
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n42\n"});
}

// sort / for_each 的比较器/迭代器也能写 `_`：期望签名（元素类型）由调用点给出，
// 单态化后仍走既有的"直接 call、无闭包环境"比较器通路。
CUPEL_TEST(lambda, generic_comparator_and_for_each) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    nums := std::vector<i64>{ 3, 1, 2 };
    std::for_each(nums, :(x: _) -> void = { std::println("(x)$"); });
    nums.sort([](a: _, b: _) -> bool = { return a < b; });
    std::println("(nums[0])$ (nums[1])$ (nums[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n1\n2\n1 2 3\n"});
}

// `-> _` 且 lambda 体里没有带值 return ⇒ 返回 void（不能误报"缺少返回值"）。
CUPEL_TEST(lambda, generic_void_return_deduced) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    say := :(x: _) -> _ = { std::println("(x)$"); };
    say(1);
    say(2);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1\n2\n"});
}

// 混合形态：一个形参已标注 i64、另一个 `_`。字面量 3 先按 i32 推导，
// 传给已标注的 i64 形参按既有赋值规则隐式提升（lower 负责 coerce）。
CUPEL_TEST(lambda, generic_mixed_typed_and_deduced_param) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    n := 5;
    f := :(x: _, k: i64) -> _ = { return x * k + n; };
    std::println("(f(3, 2))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"11\n"});
}

// 负向（明确拒绝，不静默）：同一个绑定换一种类型调用。v0.1 没有运行期分发，
// 一个绑定只保留第一次定型的那份实现，第二次必须报"只能一种类型"。
CUPEL_TEST(lambda, generic_two_types_on_one_binding_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    f := :(x: _) -> _ = { return x + x; };
    y := f(21);
    std::println("(y)$");
    z := f(2.5);
    std::println("(z)$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK_EQ(r.line_of(ErrCode::sema_type_mismatch), 8u);
}

// 负向：先赋给另一个变量再调用。类型在别名处还没定型，别名也就不可能带上签名——
// 明确拒绝（而不是拿占位类型去 call_indirect 生成错签名）。
CUPEL_TEST(lambda, generic_alias_then_call_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    f := :(x: _) -> _ = { return x + x; };
    g := f;
    y := g(21);
    std::println("(y)$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 负向：泛型 lambda 存进容器。容器元素类型本身不支持函数值（v0.1 边界），
// 这里确认它是明确的编译期诊断，而不是"能编译但跑出垃圾"。
CUPEL_TEST(lambda, generic_stored_in_container_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v: std::vector<(i64) -> i64> = ();
    f := :(x: _) -> _ = { return x + x; };
    v.push_back(f);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 负向：lambda 体捕获**声明顺序在它之后**的局部。泛型 lambda 在调用点才单态化，
// 若不按创建点的可见集合裁剪，就会登记一条"创建时还没赋值"的捕获（静默读到 0）。
CUPEL_TEST(lambda, generic_capture_after_declaration_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    f := :(x: _) -> _ = { return x + later; };
    later := 100;
    y := f(1);
    std::println("(y)$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
}

// 负向：同一行语义的遮蔽变体——内层同名局部在 lambda **之后**声明。快照按
// 「名字 + 槽号」比对，所以这里同样拒绝（不能拿到内层那份未赋值的槽）。
CUPEL_TEST(lambda, generic_capture_shadowed_after_declaration_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    n := 1;
    f := :(x: _) -> _ = { return x + n; };
    if true {
        n := 100;
        y := f(1);
        std::println("(y)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
}

// 负向：从未在调用点（或期望函数类型的位置）出现过的泛型 lambda 绑定没有类型，
// 必须明确报错——不能留一个占位类型给 lowering。
CUPEL_TEST(lambda, generic_unused_binding_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    f := :(x: _) -> _ = { return x + x; };
    std::println("no call");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}
