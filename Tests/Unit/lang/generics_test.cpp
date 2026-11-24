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
