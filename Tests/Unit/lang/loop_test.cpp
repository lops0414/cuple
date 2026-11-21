// 循环控制流的行为口径（FEAT-LOOP-001/002）。
//
// 为什么要单独一个文件：`continue` 的落点是**降级布局**问题而不是语法问题。
// `for 0 ..< n do (i)` 的自增指令排在循环体之后，continue 若直接跳回 loop 头，
// 就会跳过自增——表现是"打印两行之后原地死循环"，而语法、语义、校验全部通过。
// 这类 bug 只有跑起来才看得见，所以这里全部是 e2e 断言。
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
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<loop>");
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

// FEAT-LOOP-001：整数范围循环里的 continue 必须仍然自增（不能原地死循环）。
CUPEL_TEST(loop, continue_in_range_still_increments) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    for 0 ..< 5 do (i) {
        if i == 2 { continue; }
        std::println("i = (i)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"i = 0\ni = 1\ni = 3\ni = 4\n"}));
}

// FEAT-LOOP-001：break 与 continue 一起用，退出点不是循环体末尾。
CUPEL_TEST(loop, break_and_continue_together) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    for 0 ..< 10 do (i) {
        if i == 2 { continue; }
        if i == 5 { break; }
        std::println("i = (i)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"i = 0\ni = 1\ni = 3\ni = 4\n"}));
}

// FEAT-LOOP-003：`for a ..< b` 的**起点**必须生效（不是把下标写死成 0）。
CUPEL_TEST(loop, range_start_is_honored) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    for 3 ..< 6 do (i) { std::println("i = (i)$"); }
    // 起点也可以是变量（单记号形态）
    lo := 8;
    for lo ..< 10 do (k) { std::println("k = (k)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"i = 3\ni = 4\ni = 5\nk = 8\nk = 9\n"}));
}

// FEAT-LOOP-002：while 里的 continue 落回条件判定（不是体的开头）。
CUPEL_TEST(loop, continue_in_while_rechecks_condition) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    i: i32 = 0;
    sum: i32 = 0;
    while i < 5 {
        i += 1;
        if i == 3 { continue; }
        sum += i;
    }
    std::println("sum = (sum)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 1 + 2 + 4 + 5 = 12（跳过 3）
    CUPEL_CHECK_EQ(r.output, (std::string{"sum = 12\n"}));
}

// 闭区间 `a ..= b`（§2.1）：终点含在循环里；`a ..< b` 不含。
// 两者共用同一套计数循环，`..=` 只是在降级时把排他上界加一。
CUPEL_TEST(loop, inclusive_range_includes_endpoint) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    sum: i64 = 0;
    for 1 ..= 3 do (i) { sum += i; }
    std::println("sum = (sum)$");
    n: i64 = 0;
    for 0 ..= 0 do (i) { n += 1; }
    std::println("hits = (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"sum = 6\nhits = 1\n"}));
}

// 标签循环（Cpp1 形态）：`outer: for ...` + `break outer;` 从内层直接跳出外层。
CUPEL_TEST(loop, labeled_break_leaves_outer_loop) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    total: i64 = 0;
    outer: for 0 ..< 3 do (i) {
        for 0 ..< 3 do (j) {
            if j == 1 { break outer; }
            total += 1;
        }
    }
    std::println("total = (total)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"total = 1\n"}));
}

// `continue outer` 跳到外层循环的 continue 落点（自增之前），内层剩余轮次被跳过。
CUPEL_TEST(loop, labeled_continue_targets_outer) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    total: i64 = 0;
    outer: for 0 ..< 3 do (i) {
        for 0 ..< 3 do (j) {
            if j == 1 { continue outer; }
            total += 1;
        }
    }
    std::println("total = (total)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, (std::string{"total = 3\n"}));
}

// 标签写错必须是编译期诊断，而不是悄悄跳到最内层循环。
CUPEL_TEST(loop, unknown_loop_label_is_rejected) {
    auto r = run_source(R"(
main: () -> int = {
    outer: while true {
        break nowhere;
    }
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}
