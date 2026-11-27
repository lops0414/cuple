// 泛型（§2.9）：deduced 参数 / `-> _` / `<T: type>` / 泛型类型单态化。
// 每个使用点独立实例化，实例之间没有运行期分发或类型擦除。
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
    auto c = driver::compile_text(std::string{src}, "<generics>");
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

// FEAT-GEN-001：省略类型的参数 + `-> _`：每个调用点按实参类型实例化一份代码。
CUPEL_TEST(generics, deduced_parameters_and_return) {
    auto r = run_source(R"(
import std;

larger: (a, b) -> _ = {
    if a < b { return b; }
    return a;
}

main: () -> int = {
    i := larger(3, 7);
    d := larger(1.5, 2.5);
    std::println("i=(i)$ d=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i=7 d=2.5\n"});
}

// FEAT-GEN-002：显式类型参数表 `<T: type>`；两个参数必须是同一个 T。
CUPEL_TEST(generics, explicit_type_parameter) {
    auto r = run_source(R"(
import std;

add_same: <T: type> (a: T, b: T) -> T = { return a + b; }

main: () -> int = {
    s := add_same(10, 20);
    std::println("s=(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"s=30\n"});
}

// 反向约束：同一 T 的实参类型不一致必须在实例化点编译期报错。
CUPEL_TEST(generics, mismatched_type_arguments_rejected) {
    auto r = run_source(R"(
import std;

add_same: <T: type> (a: T, b: T) -> T = { return a + b; }

main: () -> int = {
    s := add_same(10, 2.5);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// FEAT-GEN-003：泛型类型 `Stack<T>` 单态化：成员/方法都按具体 T 克隆。
// 同一类型在两个 T 上实例化互不影响。
CUPEL_TEST(generics, generic_type_monomorphization) {
    auto r = run_source(R"(
import std;

Stack: <T: type> type = {
    v: std::vector<T> = ();
    push: (inout this, x: T) = { v.push_back(x); }
    pop:  (inout this) -> T = {
        t := v[v.size()-1];
        v.pop_back();
        return t;
    }
    size: (this) -> int = { return v.size(); }
}

main: () -> int = {
    a := Stack<i64>();
    a.push(1);
    a.push(2);
    b := Stack<double>();
    b.push(1.5);
    std::println("a=(a.pop())$ size=(a.size())$ b=(b.pop())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=2 size=1 b=1.5\n"});
}

// FEAT-GEN-004：`-> _` 按第一个参数推导返回类型后，return 表达式类型必须与之一致，
// 不能用隐式转换静默截断（曾静默把 f64 转成 i32）。
// FEAT-GEN-005：`-> _` 从全部 return 统一推导——i64 与 f64 统一为 f64（以前会被拒绝）。
CUPEL_TEST(generics, deduced_return_unifies_numeric) {
    auto r = run_source(R"(
import std;
larger: (a, b) -> _ = { if a < b { return b; } return a; }
main: () -> int = {
    x := larger(3, 2.5);
    std::println("(x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"});
}

// FEAT-GEN-005：无法统一的返回类型（i64 与 string）仍然必须报错。
CUPEL_TEST(generics, deduced_return_incompatible_rejected) {
    auto r = run_source(R"(
import std;
mix: (flag: bool) -> _ = { if flag { return 1; } return "x"; }
main: () -> int = {
    y := mix(true);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// —— concept 定义 / `<T: C>` 约束 / is 表达式（§2.9）——
// FEAT-CONCEPT-003：cpp2 形态的概念定义 `C: concept = (T) -> bool = { ... };`。
// 概念体是一条 `return <类型谓词>;`，在实例化点用实参类型求值。
CUPEL_TEST(generic, concept_definition_cpp2_signature) {
    auto r = run_source(R"(
import std;

IsInteger: concept = (T) -> bool = { return T is integer; };

keep: <T: IsInteger>(x: T) -> T = { return x; }

main: () -> int = {
    std::println("(keep(42))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n"});
}

// 带类型标注的形态 `(T: type) -> bool`；不满足约束时必须是稳定错误码 E_SEMA_0213。
CUPEL_TEST(generic, concept_constraint_violation_rejected) {
    auto bad = run_source(R"(
import std;

IsInteger: concept = (T: type) -> bool = { return T is integer; };

keep: <T: IsInteger>(x: T) -> T = { return x; }

main: () -> int = {
    y := keep(2.5);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}

// FEAT-CONCEPT-003：编译期成员检测 `has_member(T, v)`：有成员通过、无成员在实例化点拒绝。
CUPEL_TEST(generic, concept_has_member_predicate) {
    auto ok = run_source(R"(
import std;

HasV: concept = (T) -> bool = { return has_member(T, v); };

WithV: @value type = { v: i64 = 1; }

keep: <T: HasV>(x: T) -> T = { return x; }

main: () -> int = {
    w := WithV{};
    z := keep(w);
    std::println("(z.v)$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"1\n"});

    auto bad = run_source(R"(
import std;

HasV: concept = (T) -> bool = { return has_member(T, v); };

WithoutV: @value type = { w: i64 = 2; }

keep: <T: HasV>(x: T) -> T = { return x; }

main: () -> int = {
    z := WithoutV{};
    q := keep(z);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}

// FEAT-CONCEPT-005：签名式概念体里的 `sizeof(T)`：取实参类型尺寸，编译期求值。
CUPEL_TEST(generic, concept_sizeof_predicate_in_body) {
    auto ok = run_source(R"(
import std;

FourBytes: concept = (T) -> bool = { return sizeof(T) == 4; };

keep: <T: FourBytes>(x: T) -> T = { return x; }

main: () -> int = {
    std::println("(keep(1))$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"1\n"});

    auto bad = run_source(R"(
import std;

FourBytes: concept = (T) -> bool = { return sizeof(T) == 4; };

keep: <T: FourBytes>(x: T) -> T = { return x; }

main: () -> int = {
    y := keep(2.5);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}

// FEAT-CONCEPT-003：内置 concept 名 `integer`（不写用户定义）也能直接约束。
CUPEL_TEST(generic, concept_builtin_integer_constraint) {
    auto ok = run_source(R"(
import std;

keep: <T: integer>(x: T) -> T = { return x; }

main: () -> int = {
    std::println("(keep(7))$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"7\n"});

    auto bad = run_source(R"(
import std;

keep: <T: integer>(x: T) -> T = { return x; }

main: () -> int = {
    y := keep(2.5);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}

// FEAT-IS-001：is 表达式的正负两种情况：同一值语义类型为 true，不同类型为 false。
CUPEL_TEST(generic, is_expr_static_true_and_false) {
    auto r = run_source(R"(
import std;

P: @value type = { x: i64 = 1; }
// Q 带虚函数（有自己的方法表）：`p is Q` 仍是编译期可判定的 false，
// lower 不能把 P 的第一个字段当 vptr 去比较。
Q: type = {
    y: i64 = 2;
    f: (virtual this) -> i64 = { return 7; }
}

main: () -> int = {
    p := P{};
    a := p is P;
    b := p is Q;
    c := 5 is i32;
    d := 5 is i64;
    std::println("a=(a)$ b=(b)$ c=(c)$ d=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=true b=false c=true d=false\n"});
}

// is 在泛型实例化后按具体 T 静态判定：同一个函数对 i32 为 true、对 f64 为 false。
CUPEL_TEST(generic, is_expr_in_generic_instantiation) {
    auto r = run_source(R"(
import std;

is_i32: <T: type>(x: T) -> bool = { return x is i32; }

main: () -> int = {
    std::println("(is_i32(7))$ (is_i32(2.5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
