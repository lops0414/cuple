// 容器 + 契约 + lambda（§2.1 / §8 / FEAT-STD-001..002 / FEAT-CONTRACT-001 /
// FEAT-LAMBDA-001）。同样是"源码 → 编译 → VM 执行"全通路：标量元素的存储宽度、
// 排序比较器的调用序、契约检查点的落点，都只有真跑一遍才看得见。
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
    auto c = driver::compile_text(std::string{src}, "<container>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    // 陷阱路径也要带回已产出的输出：契约违反的消息本身就打印在陷阱前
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

// FEAT-STD-001：标量元素的 vector —— 初始化列表一次定容、push_back 扩容、
// 下标读写（i64 元素按 8 字节存取，宽度错了栈校验当场就爆）。
CUPEL_TEST(container, scalar_vector_roundtrip) {
    auto r = run_source(R"(
main: () -> int = {
    nums := std::vector<i64>{ 5, 3, 9, 1 };
    nums.push_back(2);
    nums[0] += 1;
    std::println("n=(nums.size())$ first=(nums[0])$ last=(nums[4])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=5 first=6 last=2\n"});
}

// FEAT-STD-002：容器 for（值拷贝语义）+ 整数范围 for（终点只求值一次）。
CUPEL_TEST(container, for_forms) {
    auto r = run_source(R"(
n_evals: int = 0;
side: () -> int = { n_evals += 1; return 3; }
main: () -> int = {
    nums := std::vector<i64>{ 10, 20, 30 };
    sum: i64 = 0;
    for nums do (v) { sum += v; }
    total: i64 = 0;
    for 0 ..< side() do (i) { total += nums[i]; }
    std::println("sum=(sum)$ total=(total)$ evals=(n_evals)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 终点只求值一次：n_evals 必须是 1，不是 4
    CUPEL_CHECK_EQ(r.output, std::string{"sum=60 total=60 evals=1\n"});
}

// 下标越界 = 陷阱（§4.4.8），不是异常：进程必须停，不能静默读脏数据。
CUPEL_TEST(container, index_out_of_bounds_traps) {
    auto r = run_source(R"(
main: () -> int = {
    nums := std::vector<i64>{ 1, 2 };
    std::println("(nums[5])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);  // 陷阱 = run 失败
}

// FEAT-LAMBDA-001：无捕获 lambda 传给 sort，升序/降序由比较器决定。
CUPEL_TEST(container, sort_with_lambda_comparator) {
    auto r = run_source(R"(
main: () -> int = {
    nums := std::vector<i64>{ 5, 3, 9, 1 };
    nums.sort([](a: i64, b: i64) -> bool = { return a < b; });
    std::print("asc:");
    for nums do (v) { std::print(" (v)$"); }
    std::println("");
    nums.sort([](a: i64, b: i64) -> bool = { return a > b; });
    std::print("desc:");
    for nums do (v) { std::print(" (v)$"); }
    std::println("");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"asc: 1 3 5 9\ndesc: 9 5 3 1\n"});
}

// 比较器签名不对必须报错：(T,T)->bool 是 sort 的硬性要求。
CUPEL_TEST(container, sort_rejects_bad_comparator) {
    auto r = run_source(R"(
main: () -> int = {
    nums := std::vector<i64>{ 3, 1 };
    nums.sort([](a: i64) -> bool = { return true; });
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// FEAT-CONTRACT-001：pre 在体前求值、post(r: ...) 在 return 路径上检查。
CUPEL_TEST(contract, pre_and_post_with_return_binding) {
    auto r = run_source(R"(
clip: (v: i64, lo: i64, hi: i64)
    pre(lo <= hi)
    post(r: lo <= r && r <= hi)
    -> i64 =
{
    if v < lo { return lo; }
    if v > hi { return hi; }
    return v;
}
main: () -> int = {
    std::println("a=(clip(5, 0, 10))$ b=(clip(-3, 0, 10))$ c=(clip(99, 0, 10))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=5 b=0 c=10\n"});
}

// pre 违反：打印 `contract pre violated: <函数名>` 后陷阱，后续输出不存在。
CUPEL_TEST(contract, pre_violation_traps_with_message) {
    auto r = run_source(R"(
f: (x: i64) pre(x > 0) -> i64 = { return x; }
main: () -> int = {
    std::println("before");
    std::println("(f(-1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("contract pre violated: f") != std::string::npos);
    CUPEL_CHECK(r.output.find("before") != std::string::npos);
    CUPEL_CHECK(r.output.find("-1") == std::string::npos);  // 没走到 println 的值
}

// post 违反：值已经算完、print 还没发生 —— post 是 return 的最后一道门。
CUPEL_TEST(contract, post_violation_traps_with_message) {
    auto r = run_source(R"(
bad: (x: i64) post(r: r < 10) -> i64 = { return 42; }
main: () -> int = {
    std::println("x=(bad(1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("contract post violated: bad") != std::string::npos);
    CUPEL_CHECK(r.output.find("42") == std::string::npos);
}

// 契约条件必须是 bool；pre 不能绑定返回值。
CUPEL_TEST(contract, rejects_non_bool_and_pre_binding) {
    auto r1 = run_source(R"(
f: (x: i64) pre(x) -> i64 = { return x; }
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r1.compiled);
    CUPEL_CHECK(r1.has_code(ErrCode::sema_type_mismatch));

    auto r2 = run_source(R"(
f: (x: i64) pre(r: x > 0) -> i64 = { return x; }
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r2.compiled);
    CUPEL_CHECK(r2.has_code(ErrCode::syn_unexpected_token));
}

// post 条件里形参仍然可见（r 只在 post 里有意义）。
CUPEL_TEST(contract, post_can_reference_params) {
    auto r = run_source(R"(
f: (n: i64) post(r: r <= n) -> i64 = {
    if n > 3 { return 3; }
    return n;
}
main: () -> int = {
    std::println("(f(7))$ (f(2))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 2\n"});
}

// §8 聚合元素的 vector：元素块里存的是**对象本体**，所以 `xs[i]` 的"值"是元素地址。
// 曾经的缺陷：读元素时又按元素宽度 load 了一次，`vs[0].x` 读到的是 x 的低 4 字节，
// 于是用户类型元素的下标访问恒为 0。
CUPEL_TEST(container, user_type_element_index_reads_address) {
    auto r = run_source(R"(
import std;
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
    operator=: (out this, a: f64, b: f64) = { x = a; y = b; }
}
len_sq: (v: Vec2) -> f64 = { return v.x*v.x + v.y*v.y; }

main: () -> int = {
    vs: std::vector<Vec2>;
    vs.push_back(Vec2(3.0, 4.0));
    vs.push_back(Vec2(1.0, 2.0));
    std::println("a=(vs[0].x)$ (vs[0].y)$");
    std::println("b=(vs[1].x)$ (vs[1].y)$");
    std::println("len_sq=(len_sq(vs[0]))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"a=3 4\nb=1 2\nlen_sq=25\n"});
}

// §8 聚合元素只能整体覆盖：按位搬 sizeof(T) 字节。
// 曾经写成单条 store，只写了首字段的低 4 字节——f64 的后半截留在原地，读出来是垃圾。
CUPEL_TEST(container, user_type_element_whole_assign) {
    auto r = run_source(R"(
import std;
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
    operator=: (out this, a: f64, b: f64) = { x = a; y = b; }
}

main: () -> int = {
    vs: std::vector<Vec2>;
    vs.push_back(Vec2(1.0, 2.0));
    vs.push_back(Vec2(3.0, 4.0));
    vs[1] = Vec2(5.0, 6.0);
    std::println("(vs[1].x)$ (vs[1].y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 6\n"});
}

// §8 `c := vs[0]`：@value 的值语义 = 拷贝构造。源元素仍归容器，改 c 不影响它。
CUPEL_TEST(container, copy_init_from_element) {
    auto r = run_source(R"(
import std;
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
    operator=: (out this, a: f64, b: f64) = { x = a; y = b; }
}

main: () -> int = {
    vs: std::vector<Vec2>;
    vs.push_back(Vec2(3.0, 4.0));
    c := vs[0];
    c.x = 100.0;
    std::println("c=(c.x)$ element=(vs[0].x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"c=100 element=3\n"});
}
