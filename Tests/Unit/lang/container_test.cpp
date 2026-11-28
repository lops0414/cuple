// 容器 + 契约 + lambda（§2.1 / §8 / FEAT-STD-001..002 / FEAT-CONTRACT-001 /
// FEAT-LAMBDA-001）。同样是"源码 → 编译 → VM 执行"全通路：标量元素的存储宽度、
// 排序比较器的调用序、契约检查点的落点，都只有真跑一遍才看得见。
import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.interop;
import cupel.test;
#include "framework.hpp"

#ifdef _WIN32
extern "C" int _putenv(const char*);
#endif

using namespace cupel;

namespace {

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::uint64_t context_switches{};  // F4 可观测性：让出后成功切换执行体的次数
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
    out.context_switches = vm->context_switches();
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    return out;
}

// —— §9.4 多返回值：成员默认值里调用宿主多返回值函数，同样要在本帧要一块 pair 载体 ——
std::pair<long long, long long> host_divmod(long long a, long long b) { return {a / b, a % b}; }

struct HostFixture {
    interop::HostRegistry reg{};
    HostFixture() {
        interop::ModuleBuilder m{reg, "host_demo"};
        m.pair_function<&host_divmod>("divmod");
    }
};

[[nodiscard]] auto host_registry() -> interop::HostRegistry& {
    static HostFixture fx{};
    return fx.reg;
}

/// 与 run_source 同一条通路，只是编译期带 schema、装载后绑 invoker。
[[nodiscard]] auto run_source_host(std::string_view src) -> Ran {
    Ran out{};
    auto& reg = host_registry();
    driver::CompileOptions opt{};
    opt.host = &reg.schema();
    auto c = driver::compile_text(std::string{src}, "<container>", opt);
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    vm->bind_host(&reg.schema(), reg.invoker());
    auto rc = vm->run("_start");
    out.output = std::string{vm->output()};
    out.context_switches = vm->context_switches();
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    return out;
}

/// "折叠/内联让产物更小"这类对照的**基线**：固定走 AST 慢速路径。
///
/// 为什么必须固定：`--opt` 档按 §12.1 的推论直接走 AST（直发器不做优化），而默认路径
/// 自 v0.24 起会接手子集内的脚本（字符串 / 插值 / `std::println`）。若基线不固定，
/// 比的就不是"折叠 pass 让字节变少"，而是"直发产物 vs AST 产物"——两个不同的问题，
/// 且方向可能反过来（直发本来就更小）。固定在同一条前端路径上，断言才在量它该量的东西。
[[nodiscard]] auto compile_ast_baseline(std::string_view src, std::string_view name)
    -> driver::CompileResult {
    driver::CompileOptions po{};
    po.pipeline = driver::Pipeline::force_ast;
    return driver::compile_text(std::string{src}, std::string{name}, po);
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

// §9.5 / FEAT-STD-014：std::span<T> —— 从 vector 取非拥有视图；len/[]/at 可用，
// 通过视图写回的就是 vector 的缓冲；视图离开作用域不释放缓冲（不拥有存储）。
CUPEL_TEST(container, span_view_roundtrip) {
    auto r = run_source(R"(
main: () -> int = {
    v := std::vector<i64>{ 10, 20, 30, 40 };
    {
        s := v.span();
        std::println("len=(s.len())$ size=(s.size())$ empty=(s.empty())$");
        std::println("s0=(s[0])$ at2=(s.at(2))$ last=(s[3])$");
        check(s.len() == 4, "span 长度错误");
        check(s[1] == 20 && s.at(2) == 30, "span 读取错误");
        s[1] = 21;                       // 视图可写：改的是 v 的缓冲
        check(v[1] == 21, "span 不是 v 的视图");
        check(s.data() != 0, "span.data() 为空");
    }                                    // 视图在这里销毁：不许释放 v 的缓冲
    std::println("after n=(v.size())$ v1=(v[1])$ v3=(v[3])$");
    check(v.size() == 4 && v[1] == 21 && v[3] == 40, "视图析构破坏了底层缓冲");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"len=4 size=4 empty=false\ns0=10 at2=30 last=40\n"
                               "after n=4 v1=21 v3=40\n"});
}

// §9.5：span 越界与 vector 同一条通路（§4.4.8：进程停，不是静默读脏数据）。
CUPEL_TEST(container, span_index_out_of_bounds_traps) {
    auto r = run_source(R"(
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    s := v.span();
    std::println("(s[5])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("span 下标越界") != std::string::npos);
}

CUPEL_TEST(container, span_at_out_of_bounds_traps) {
    auto r = run_source(R"(
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    s := v.span();
    std::println("(s.at(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("span 下标越界") != std::string::npos);
}

// §9.5：f64 / i32 元素同样支持（元素宽度由 T 决定，读出来不是位型）。
CUPEL_TEST(container, span_float_and_i32_views) {
    auto r = run_source(R"(
main: () -> int = {
    vf := std::vector<f64>{ 1.5, 2.5, 3.75 };
    sf := vf.span();
    vi := std::vector<i32>{ 7, 8, 9 };
    si := vi.span();
    std::println("f=(sf.at(2):.2f)$ i=(si[1])$");
    check(sf[0] == 1.5 && sf.len() == 3, "f64 span 错误");
    check(si.len() == 3 && si.at(2) == 9, "i32 span 错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"f=3.75 i=8\n"});
}

// §9.5：span 作形参（copy 参数：复制 12 字节头，不复制元素）与返回值（sret）。
CUPEL_TEST(container, span_param_and_return) {
    auto r = run_source(R"(
sum_span: (s: std::span<i64>) -> i64 = {
    total: i64 = 0;
    for 0 ..< s.len() do (i) { total += s.at(i); }
    return total;
}

identity: (s: std::span<i64>) -> std::span<i64> = {
    return s;
}

main: () -> int = {
    v := std::vector<i64>{ 5, 6, 7 };
    n := sum_span(v.span());
    s := identity(v.span());
    std::println("n=(n)$ len=(s.len())$ s2=(s[2])$");
    check(n == 18 && s.len() == 3 && s[2] == 7, "span 形参/返回值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=18 len=3 s2=7\n"});
}

// §9.5：span 作为用户类型字段（12 字节内联头），同样不拥有底层缓冲。
CUPEL_TEST(container, span_as_field) {
    auto r = run_source(R"(
Holder: type = {
    tag: i64 = 0;
    s: std::span<i64> = ();
}

main: () -> int = {
    v := std::vector<i64>{ 9, 8 };
    h := Holder{ .tag = 1, .s = v.span() };
    std::println("len=(h.s.len())$ s0=(h.s[0])$ tag=(h.tag)$");
    check(h.s.len() == 2 && h.s.at(1) == 8 && h.tag == 1, "span 字段错误");
    h.s[0] = 90;
    check(v[0] == 90, "span 字段不是视图");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"len=2 s0=9 tag=1\n"});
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

// §8 容器套容器：外层元素是**内层容器的 12 字节头**（ptr/len/cap）。
// 曾经在 sema 就被拒（"元素类型暂不支持"），现在通了——验证尺寸、两层下标、
// 通过外层元素改写内层，以及 push_back 的元素深拷贝（§22.11）。
CUPEL_TEST(container, nested_vector_basic) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    g: std::vector<std::vector<i64>>;
    a: std::vector<i64> = std::vector<i64>{ 1, 2, 3 };
    b: std::vector<i64> = std::vector<i64>{ 10, 20 };
    g.push_back(a);
    g.push_back(b);
    std::println("rows=(g.size())$ r0=(g[0].size())$ r1=(g[1].size())$");
    std::println("g10=(g[1][0])$ g02=(g[0][2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"rows=2 r0=3 r1=2\ng10=10 g02=3\n"});
}

// push_back 的元素按**自身拷贝语义**深拷贝（§22.11）：源容器保持完整，
// 行与源完全独立——改容器里的行不影响源，改源也不影响行（不是别名、不是搬头）。
CUPEL_TEST(container, nested_vector_push_deep_copies) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    g: std::vector<std::vector<i64>>;
    a: std::vector<i64> = std::vector<i64>{ 1, 2 };
    g.push_back(a);
    std::println("source size=(a.size())$");
    g[0].push_back(9);
    a.push_back(7);
    std::println("row size=(g[0].size())$ last=(g[0][2])$ src=(a.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"source size=2\nrow size=3 last=9 src=3\n"});
}

// FEAT-COPY-006：元素是"含 vector 成员的值类型"时，push_back 逐成员深拷贝：
// 容器里的对象与源对象完全独立（§22.11 值类型元素的拷贝语义）。
CUPEL_TEST(container, push_back_value_type_with_vector_deep) {
    auto r = run_source(R"(
import std;
Box: type = { xs: std::vector<i64> = {}; }
main: () -> int = {
    g := std::vector<Box>();
    b := Box();
    b.xs.push_back(1);
    g.push_back(b);
    g[0].xs.push_back(2);
    b.xs.push_back(3);
    std::println("g0=(g[0].xs.size())$ b=(b.xs.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"g0=2 b=2\n"});
}
// FEAT-COPY-007：资源类型是 move-only，push_back 只接受临时对象（make_unique）；
// 具名 unique_ptr 的隐式转移会让源变成悬垂，编译期拒绝（§22.2 / §22.11）。
CUPEL_TEST(container, push_back_named_unique_ptr_rejected) {
    auto r = run_source(R"(
import std;
Shape: @interface type = { area: (this) -> f64; }
Circle: type = {
    this: Shape = ();
    r: f64 = 0.0;
    operator=: (out this, radius: f64) = { r = radius; }
    area: (override this) -> f64 = { return r; }
}
main: () -> int = {
    p := std::make_unique<Circle>(1.0);
    xs := std::vector<std::unique_ptr<Shape>>();
    xs.push_back(p);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    bool said{false};
    for (const auto& d : r.diagnostics) {
        if (d.message.find("具名 unique_ptr 不能隐式转移") != std::string::npos) said = true;
    }
    CUPEL_CHECK(said);
}
// 外层扩容（cap 4 → 8）必须整块搬 12 字节头；若按 4 字节搬，
// 第 1 行的 len/cap 会被写进第 2 行的 ptr 里，读出来是野指针。
CUPEL_TEST(container, nested_vector_survives_realloc) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    g: std::vector<std::vector<i64>>;
    i: i64 = 0;
    while i < 6 {
        row: std::vector<i64>;
        j: i64 = 0;
        while j <= i {
            row.push_back(j);
            j += 1;
        }
        g.push_back(row);
        i += 1;
    }
    total: i64 = 0;
    for g do (r) {
        for r do (v) {
            total += v;
        }
    }
    std::println("rows=(g.size())$ total=(total)$ r5=(g[5].size())$ v=(g[5][5])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"rows=6 total=35 r5=6 v=5\n"});
}

// 表达式位置的容器字面量：`g.push_back(std::vector<i64>{ 1, 2 })`。
// 头先建在帧内地址槽，再按元素拷贝语义深拷贝——之前这种写法直接报"该表达式尚未实现"。
CUPEL_TEST(container, nested_vector_inline_literal) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    g: std::vector<std::vector<i64>>;
    g.push_back(std::vector<i64>{ 1, 2 });
    g.push_back(std::vector<i64>{ 3 });
    std::println("rows=(g.size())$ a=(g[0].size())$ b=(g[1].size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"rows=2 a=2 b=1\n"});
}

// 三层：内层全是标量，所以最里面的容器仍然没有析构责任，不需要递归销毁。
CUPEL_TEST(container, nested_vector_three_levels) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    cube: std::vector<std::vector<std::vector<i64>>>;
    plane: std::vector<std::vector<i64>>;
    row: std::vector<i64>;
    row.push_back(7);
    plane.push_back(row);
    cube.push_back(plane);
    std::println("d0=(cube.size())$ d1=(cube[0].size())$ d2=(cube[0][0].size())$ v=(cube[0][0][0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"d0=1 d1=1 d2=1 v=7\n"});
}

// 内层元素带析构责任（用户类型）时必须**报错而不是硬跑**：
// 那需要"销毁时递归进内层、逐元素跑 dtor"，这套簿记还没做，
// 静默放行会得到"能编译、泄漏/漏析构"的程序。
CUPEL_TEST(container, nested_vector_rejects_inner_dtor) {
    auto r = run_source(R"(
import std;

Vec2: @value type = {
    x: i64 = 0;
    operator=: (out this, a: i64) = { x = a; }
}

main: () -> int = {
    g: std::vector<std::vector<Vec2>>;
    inner: std::vector<Vec2>;
    g.push_back(inner);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    bool said{false};
    for (const auto& d : r.diagnostics) {
        if (d.message.find("最内层元素是数值标量") != std::string::npos) said = true;
    }
    CUPEL_CHECK(said);
}

// 容器字面量里的聚合元素同样明确报错（不写出一半的字节）。
CUPEL_TEST(container, aggregate_element_literal_is_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    g: std::vector<std::vector<i64>> = std::vector<std::vector<i64>>{ std::vector<i64>{ 1 } };
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    bool said{false};
    for (const auto& d : r.diagnostics) {
        if (d.message.find("容器字面量暂不支持聚合元素") != std::string::npos) said = true;
    }
    CUPEL_CHECK(said);
}

// std::map<std::string, i64>：operator[] 计数（缺失键从 0 起）、size、按索引迭代出 pair。
CUPEL_TEST(container, map_index_count_and_iterate) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    counts := std::map<std::string, i64>();
    k := "the";
    counts[k] += 2;
    counts["fox"] += 1;
    counts[k] += 1;
    std::println("size=(counts.size())$ the=(counts[k])$");
    for counts do (kv) {
        std::println("(kv.first)$=(kv.second)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"size=2 the=3\nfox=1\nthe=3\n"});
}

// string.split_whitespace()：返回 std::vector<std::string>（12 字节头落帧内临时槽），
// 表达式位置可直接被 for 消费。
CUPEL_TEST(container, split_whitespace_returns_vector) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    text := "  the quick   brown fox ";
    words := text.split_whitespace();
    std::println("n=(words.size())$ first=(words[0])$ last=(words[3])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=4 first=the last=fox\n"});
}

// vector.resize(n)：v0.3 只做截断（len = min(len, n)）。
CUPEL_TEST(container, vector_resize_truncates) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<i64>{ 10, 20, 30, 40 };
    v.resize(2);
    std::println("size=(v.size())$ v0=(v[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"size=2 v0=10\n"});
}

// FEAT-STD-007：string.find / string.substr。
CUPEL_TEST(container, string_find_and_substr) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "hello world";
    p := s.find("world");
    q := s.find("nope");
    t := s.substr(0, 5);
    u := s.substr(6, 100);
    std::println("(p)$ (q)$ (t)$ (u)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"6 -1 hello world\n"});
}
// FEAT-STD-008：string.starts_with / ends_with / contains / replace。
CUPEL_TEST(container, string_predicates_and_replace) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "hello";
    a := s.starts_with("he");
    b := s.ends_with("lo");
    c := s.contains("ell");
    d := s.replace("l", "L");
    std::println("(a)$ (b)$ (c)$ (d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true true true heLLo\n"});
}
// FEAT-STD-009：string.trim / string.append。
CUPEL_TEST(container, string_trim_and_append) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "  hi  ";
    t := s.trim();
    u := t.append("!");
    std::println("[(t)$] [(u)$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[hi] [hi!]\n"});
}
// FEAT-STD-010：std::set<i64> 的 insert / contains / size。
CUPEL_TEST(container, set_insert_contains_size) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::set<i64>();
    s.insert(3);
    s.insert(1);
    s.insert(3);
    a := s.size();
    b := s.contains(3);
    c := s.contains(2);
    std::println("size=(a)$ has3=(b)$ has2=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"size=2 has3=true has2=false\n"});
}
// FEAT-STD-011：std::set<i64> 有序迭代。
CUPEL_TEST(container, set_range_iteration) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::set<i64>();
    s.insert(3);
    s.insert(1);
    s.insert(2);
    for s do (v) { std::println("(v)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1\n2\n3\n"});
}
// FEAT-STD-012：std::map contains / erase。
CUPEL_TEST(container, map_contains_and_erase) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] += 1;
    m["b"] += 2;
    a := m.contains("a");
    m.erase("a");
    b := m.contains("a");
    n := m.size();
    std::println("a=(a)$ b=(b)$ size=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=true b=false size=1\n"});
}
// FEAT-STD-013：std::map 下标直接赋值。
CUPEL_TEST(container, map_subscript_assignment) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] = 7;
    m["b"] = 9;
    m["a"] += 1;
    a := m["a"];
    b := m["b"];
    n := m.size();
    std::println("a=(a)$ b=(b)$ size=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=8 b=9 size=2\n"});
}
// FEAT-STD-014：vector.clear / vector.empty。
CUPEL_TEST(container, vector_clear_and_empty) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    a := v.empty();
    v.clear();
    b := v.empty();
    n := v.size();
    std::println("a=(a)$ b=(b)$ n=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=false b=true n=0\n"});
}
// FEAT-STD-015：set.erase / set.clear。
CUPEL_TEST(container, set_erase_and_clear) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::set<i64>();
    s.insert(1);
    s.insert(2);
    s.erase(1);
    a := s.size();
    b := s.contains(1);
    s.clear();
    c := s.size();
    std::println("a=(a)$ b=(b)$ c=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=1 b=false c=0\n"});
}
// FEAT-STD-016：optional<@managed>.has_value / value_or。
CUPEL_TEST(container, optional_has_value_and_value_or) {
    auto r = run_source(R"(
import std;
Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}
main: () -> int = {
    o: std::optional<Node> = {};
    a := o.has_value();
    fallback := Node(1);
    v := o.value_or(fallback);
    o = Node(7);
    b := o.has_value();
    w := o.value_or(fallback);
    std::println("a=(a)$ v=(v.id)$ b=(b)$ w=(w.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=false v=1 b=true w=7\n"});
}
// FEAT-STD-017：string.to_upper / to_lower（ASCII）。
CUPEL_TEST(container, string_to_upper_lower) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "Hello, Cupel!";
    a := s.to_upper();
    b := s.to_lower();
    std::println("(a)$");
    std::println("(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"HELLO, CUPEL!\nhello, cupel!\n"});
}
// FEAT-STD-018：string.insert / string.erase。
CUPEL_TEST(container, string_insert_and_erase) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "hello";
    a := s.insert(2, "XX");
    b := s.erase(1, 3);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"heXXllo ho\n"});
}
// FEAT-STD-019：string.split(sep) -> vector<string>（保留空段）。
CUPEL_TEST(container, string_split_by_separator) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "a,b,,c";
    v := s.split(",");
    n := v.size();
    std::println("n=(n)$");
    for v do (w) { std::println("[(w)$]"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=4\n[a]\n[b]\n[]\n[c]\n"});
}
// FEAT-IS-001：`x is T` 静态类型判断（标量/精确用户类型）。
CUPEL_TEST(container, is_operator_static) {
    auto r = run_source(R"(
import std;
P: @value type = { x: i64 = 1; }
Q: @value type = { y: i64 = 2; }
main: () -> int = {
    p := P{};
    a := p is P;
    b := p is Q;
    c := 5 is i32;
    std::println("a=(a)$ b=(b)$ c=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=true b=false c=true\n"});
}
// FEAT-STD-020：vector.first / vector.last。
CUPEL_TEST(container, vector_first_and_last) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(10);
    v.push_back(20);
    v.push_back(30);
    a := v.first();
    b := v.last();
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=10 b=30\n"});
}
// FEAT-STD-021：map.empty / map.clear。
CUPEL_TEST(container, map_empty_and_clear) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    a := m.empty();
    m["x"] = 1;
    b := m.empty();
    m.clear();
    c := m.empty();
    n := m.size();
    std::println("a=(a)$ b=(b)$ c=(c)$ n=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=true b=false c=true n=0\n"});
}

// FEAT-IS-002：`is` 的运行时向下判断（对象 vptr vs 目标类型方法表）。
CUPEL_TEST(container, is_operator_dynamic_downcast) {
    auto r = run_source(R"(
import std;
Shape: @interface type = {
    area: (this) -> double;
}
Circle: type = {
    this: Shape = ();
    r: double = 0.0;
    operator=: (out this, radius: double) = { r = radius; }
    area: (override this) -> double = { return 3.0 * r * r; }
}
Rect: type = {
    this: Shape = ();
    w: double = 0.0;
    h: double = 0.0;
    operator=: (out this, w_: double, h_: double) = { w = w_; h = h_; }
    area: (override this) -> double = { return w * h; }
}
is_circle: (in s: Shape) -> bool = { return s is Circle; }
main: () -> int = {
    c := Circle(2.0);
    r := Rect(2.0, 3.0);
    a := is_circle(c);
    b := is_circle(r);
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=true b=false\n"});
}
// FEAT-CLI-ARGV-001：main(args) 注入命令行参数。
CUPEL_TEST(container, main_receives_argv) {
    auto c = driver::compile_text(R"(
import std;
main: (args: std::vector<std::string>) -> int = {
    std::println("n=(args.size())$");
    for args do (a) { std::println("[(a)$]"); }
    return 0;
}
)",
                                  "<argv>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(c.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    vm->set_argv({"one", "two"});
    auto rc = vm->run();
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"n=2\n[one]\n[two]\n"});
}
// FEAT-STD-022：值类型 optional<i64>（装箱 flag/value，has_value/value_or）。
CUPEL_TEST(container, optional_value_type) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    o: std::optional<i64> = ();
    a := o.has_value();
    b := o.value_or(9);
    o = 5;
    c := o.has_value();
    d := o.value_or(9);
    p: std::optional<i64> = 5;
    e := p.value_or(0);
    std::println("a=(a)$ b=(b)$ c=(c)$ d=(d)$ e=(e)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=false b=9 c=true d=5 e=5\n"});
}
// FEAT-STD-023：值类型 optional<std::string>。
CUPEL_TEST(container, optional_string_value_type) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    o: std::optional<std::string> = ();
    a := o.has_value();
    b := o.value_or("d");
    o = "x";
    c := o.has_value();
    d := o.value_or("d");
    std::println("a=(a)$ b=(b)$ c=(c)$ d=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=false b=d c=true d=x\n"});
}
// FEAT-STD-024：map/set 的拷贝 = 整体深拷贝（声明与赋值）。
CUPEL_TEST(container, map_set_deep_copy) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m1 := std::map<std::string, i64>();
    m1["a"] = 1;
    m2 := m1;
    m2["a"] = 9;
    m3 := std::map<std::string, i64>();
    m3 = m1;
    m3["a"] = 7;

    s1 := std::set<i64>();
    s1.insert(1);
    s2 := s1;
    s2.insert(2);

    a := m1["a"];
    b := m2["a"];
    c := m3["a"];
    d := s1.size();
    e := s2.size();
    std::println("(a)$ (b)$ (c)$ (d)$ (e)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 9 7 1 2\n"});
}
// FEAT-STD-025：vector.index_of / vector.contains。
CUPEL_TEST(container, vector_index_of_and_contains) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(10);
    v.push_back(20);
    a := v.index_of(20);
    b := v.contains(10);
    c := v.index_of(99);
    d := v.contains(99);
    std::println("a=(a)$ b=(b)$ c=(c)$ d=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=1 b=true c=-1 d=false\n"});
}
// FEAT-STD-026：vector.capacity / vector.reserve。
CUPEL_TEST(container, vector_capacity_and_reserve) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(10);
    v.push_back(20);
    a := v.capacity();
    v.reserve(16);
    b := v.capacity();
    c := v.size();
    x := v[0];
    y := v[1];
    std::println("a=(a)$ b=(b)$ c=(c)$ x=(x)$ y=(y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=4 b=16 c=2 x=10 y=20\n"});
}
// FEAT-ELIF-001：elif 展开为 else if（v0.20 语法糖）。
CUPEL_TEST(container, elif_chain) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    x := 2;
    if x == 1 { std::println("one"); }
    elif x == 2 { std::println("two"); }
    else { std::println("other"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"two\n"});
}
// FEAT-TERNARY-001：v0.20 `?:` 三元表达式（含右结合嵌套）。
CUPEL_TEST(container, ternary_expression) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    x := 2;
    a := x == 2 ? 10 : 20;
    b := x == 1 ? 1 : x == 2 ? 2 : 3;
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=10 b=2\n"});
}
// FEAT-STD-027：string.empty。
CUPEL_TEST(container, string_empty) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "x".empty();
    b := "".empty();
    s := "";
    c := s.empty();
    std::println("a=(a)$ b=(b)$ c=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=false b=true c=true\n"});
}
// FEAT-CONST-001：v0.20 类型后缀 `'` 声明常量；赋值必须编译期报错。
CUPEL_TEST(container, const_type_suffix) {
    auto ok = run_source(R"(
import std;
main: () -> int = {
    c: i64' = 5;
    std::println("c=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"c=5\n"});

    auto bad = run_source(R"(
import std;
main: () -> int = {
    c: i64' = 5;
    c = 6;
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
}
// FEAT-STD-028：map.get_or(key, default)。
CUPEL_TEST(container, map_get_or) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] = 7;
    a := m.get_or("a", 0);
    b := m.get_or("b", 42);
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=7 b=42\n"});
}
// FEAT-DEFAULT-001：v0.20 参数默认值（自由函数与成员函数）。
CUPEL_TEST(container, parameter_defaults) {
    auto r = run_source(R"(
import std;
f: (x: i64, y: i64 = 2) -> i64 = { return x + y; }
C: type = {
    v: i64 = 1;
    add: (this, x: i64 = 5) -> i64 = { return v + x; }
}
main: () -> int = {
    a := f(1);
    b := f(1, 3);
    c := C();
    d := c.add();
    e := c.add(2);
    std::println("(a)$ (b)$ (d)$ (e)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 4 6 3\n"});

    auto bad = run_source(R"(
import std;
g: (x: i64) -> i64 = { return x; }
main: () -> int = { return g(); }
)");
    CUPEL_CHECK(!bad.compiled);
}
// FEAT-PARAMSUGAR-001：v0.20 参数后缀糖 T' / T& / T&&。
CUPEL_TEST(container, parameter_suffix_sugar) {
    auto r = run_source(R"(
import std;
Counter: type = {
    n: i64 = 0;
    bump: (inout this) = { n += 1; }
}
inc: (c: Counter&) = { c.n += 10; }
read: (c: Counter') -> i64 = { return c.n; }
main: () -> int = {
    c := Counter();
    inc(c);
    c.bump();
    std::println("n=(read(c))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=11\n"});
}
// FEAT-OVERLOAD-001：v0.20 自由函数重载（按参数个数/类型决议）。
CUPEL_TEST(container, function_overloads) {
    auto r = run_source(R"(
import std;
f: (x: i64) -> i64 = { return x + 1; }
f: (s: std::string) -> i64 = { return s.size(); }
f: (a: i64, b: i64) -> i64 = { return a + b; }
main: () -> int = {
    a := f(4);
    b := f("abc");
    c := f(2, 3);
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 3 5\n"});

    auto dup = run_source(R"(
import std;
g: (x: i64) -> i64 = { return x; }
g: (y: i64) -> i64 = { return y + 1; }
main: () -> int = { return g(1); }
)");
    CUPEL_CHECK(!dup.compiled);
}
// FEAT-OVERLOAD-002：v0.20 成员函数重载（跳过 this，按实参类型/默认值决议）。
CUPEL_TEST(container, method_overloads) {
    auto r = run_source(R"(
import std;
C: type = {
    v: i64 = 1;
    get: (this) -> i64 = { return v; }
    get: (this, x: i64) -> i64 = { return v + x; }
    get: (this, s: std::string) -> i64 = { return s.size(); }
}
main: () -> int = {
    c := C();
    a := c.get();
    b := c.get(2);
    d := c.get("abc");
    std::println("(a)$ (b)$ (d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 3 3\n"});
}
// FEAT-FORWARD-001：v0.20 省略参数类型的 `(x)` = forward（按实参实例化）。
CUPEL_TEST(container, forward_parameter) {
    auto r = run_source(R"(
import std;
id: (x) -> _ = { return x; }
any_of: (x) = { std::println("[(x)$]"); }
main: () -> int = {
    a := id(5);
    b := id("s");
    any_of(7);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[7]\n5 s\n"});
}
// FEAT-COPY-001：v0.20 无修饰符默认 copy；显式 inout 才写穿。
CUPEL_TEST(container, default_parameter_copy) {
    auto r = run_source(R"(
import std;
Counter: type = { n: i64 = 0; }
mut: (c: Counter) = { c.n = 99; }
mut_ref: (inout c: Counter) = { c.n = 77; }
main: () -> int = {
    c := Counter();
    mut(c);
    a := c.n;
    mut_ref(c);
    b := c.n;
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=0 b=77\n"});
}
// FEAT-COPY-002：copy 参数的 vector 是独立深拷贝（§2.1 / §22.11）——
// 被调方改元素/扩容都不能写穿调用者，出口各自释放自己的缓冲。
CUPEL_TEST(container, copy_param_vector_deep) {
    auto r = run_source(R"(
import std;
touch: (v: std::vector<i64>) = { v[0] = 7; v.push_back(9); std::println("in=(v.size())$ (v[0])$"); }
main: () -> int = {
    v := std::vector<i64>{1, 2, 3};
    touch(v);
    std::println("out=(v.size())$ (v[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"in=4 7\nout=3 1\n"});
}
// FEAT-COPY-003：copy 参数的 map/set 克隆出新表，写入不写穿调用者（§22.11）。
CUPEL_TEST(container, copy_param_map_set_deep) {
    auto r = run_source(R"(
import std;
mut_map: (m: std::map<std::string, i64>) = { m["x"] = 5; }
mut_set: (s: std::set<i64>) = { s.insert(9); }
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] = 1;
    mut_map(m);
    s := std::set<i64>();
    s.insert(1);
    mut_set(s);
    std::println("(m.size())$ (s.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 1\n"});
}
// FEAT-COPY-004：值类型整体拷贝（构造/赋值/copy 参数）对 vector 成员递归深拷贝；
// 嵌套值类型同样逐层克隆（§22.11：两个所有者不能共享同一元素缓冲）。
CUPEL_TEST(container, value_type_vector_member_deep) {
    auto r = run_source(R"(
import std;
Box: type = { n: i64 = 0; xs: std::vector<i64> = {}; }
Outer: type = { b: Box = {}; k: i64 = 0; }
bump: (b: Box) = { b.xs.push_back(9); }
main: () -> int = {
    b := Box();
    b.n = 5;
    b.xs.push_back(1);
    c := b;
    c.xs.push_back(2);
    bump(b);
    o := Outer();
    o.k = 3;
    o.b.xs.push_back(1);
    p := o;
    p.b.xs.push_back(2);
    std::println("b=(b.n)$ (b.xs.size())$ c=(c.xs.size())$ o=(o.b.xs.size())$ p=(p.b.xs.size())$ k=(p.k)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"b=5 1 c=2 o=1 p=2 k=3\n"});
}
// FEAT-ELIF-002：elif 链的**所有分支都 return** 且 if 是块尾时，占位值只能补一次
// （曾因 lower_block_value 少置 emitted 而多压一个 i32，E_WASM_0304）。
CUPEL_TEST(container, elif_all_branches_return) {
    auto r = run_source(R"(
import std;
classify: (n: i64) -> std::string = {
    if n < 0 { return "neg"; }
    elif n == 0 { return "zero"; }
    else { return "pos"; }
}
sign: (n: i64) -> i64 = {
    if n < 0 { return -1; }
    elif n == 0 { return 0; }
    else { return 1; }
}
main: () -> int = {
    std::println("(classify(-2))$ (classify(0))$ (classify(9))$ (sign(-3))$ (sign(0))$ (sign(3))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"neg zero pos -1 0 1\n"});
}
// FEAT-COPY-008：copy 参数的"用户值类型"调用用户自定义拷贝构造
// （operator=(out this, that)，§22.2），而不是绕过它逐成员位拷贝。
CUPEL_TEST(container, copy_param_calls_user_copy_ctor) {
    auto r = run_source(R"(
import std;
copies: i64 = 0;
Box: type = {
    id: i64 = 0;
    operator=: (out this, that) = { id = that.id; copies += 1; }
}
take: (b: Box) = { std::println("inside=(b.id)$"); }
main: () -> int = {
    b := Box();
    b.id = 7;
    take(b);
    std::println("copies=(copies)$ outside=(b.id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"inside=7\ncopies=1 outside=7\n"});
}
// FEAT-COPY-009：用户值类型赋值是"拷贝本体"，不能把 rhs 的地址存进 lhs（别名校验）；
// 有 operator=(inout this, that) 时调用它。
CUPEL_TEST(container, user_assignment_is_copy_not_alias) {
    auto r = run_source(R"(
import std;
assigns: i64 = 0;
V: type = {
    n: i64 = 0;
    operator=: (inout this, that) = { n = that.n; assigns += 1; }
}
main: () -> int = {
    a := V();
    a.n = 1;
    b := V();
    b.n = 2;
    a = b;
    b.n = 99;
    std::println("a=(a.n)$ b=(b.n)$ assigns=(assigns)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=2 b=99 assigns=1\n"});
}
// FEAT-COPY-010：聚合成员赋值（obj.m = v）对含容器成员的值类型是深拷贝，
// 不能和 rhs 共享元素缓冲（§22.11）。
CUPEL_TEST(container, member_assignment_deep_copies) {
    auto r = run_source(R"(
import std;
Box: type = { xs: std::vector<i64> = {}; }
Outer: type = { b: Box = {}; }
main: () -> int = {
    o := Outer();
    o.b.xs.push_back(1);
    p := Outer();
    p.b.xs.push_back(2);
    o.b = p.b;
    p.b.xs[0] = 99;
    std::println("o0=(o.b.xs[0])$ p0=(p.b.xs[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"o0=2 p0=99\n"});
}
// FEAT-COPY-011：std::vector<用户类型> 的整体拷贝逐元素调用用户拷贝构造，
// 拷贝后两个容器完全独立（§22.11）。
CUPEL_TEST(container, vector_of_user_type_copy_uses_copy_ctor) {
    auto r = run_source(R"(
import std;
copies: i64 = 0;
Box: type = {
    id: i64 = 0;
    operator=: (out this, that) = { id = that.id; copies += 1; }
}
main: () -> int = {
    v := std::vector<Box>();
    b := Box();
    b.id = 1;
    v.push_back(b);
    b.id = 2;
    v.push_back(b);
    w := v;
    std::println("copies=(copies)$ w0=(w[0].id)$ w1=(w[1].id)$");
    v[0].id = 99;
    std::println("v0=(v[0].id)$ w0=(w[0].id)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"copies=4 w0=1 w1=2\nv0=99 w0=1\n"});
}
// FEAT-COPY-005：资源类型（unique_ptr）只有移动语义，copy 参数必须在编译期拒绝
// （§22.2：两个所有者 = 两个析构）。
CUPEL_TEST(container, copy_param_move_only_rejected) {
    auto r = run_source(R"(
import std;
take: (u: std::unique_ptr<i64>) = { std::println("x"); }
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}
// FEAT-STD-029：map<string, f64> 标量值（含 get_or）。
CUPEL_TEST(container, map_f64_values) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, f64>();
    m["pi"] = 3.5;
    m["e"] = 2.25;
    a := m["pi"];
    b := m.get_or("e", 0.0);
    c := m.get_or("x", 9.5);
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3.5 2.25 9.5\n"});
}
// FEAT-STD-030：std::format 基础 {} 占位（字符串/整数）。
CUPEL_TEST(container, std_format_basic) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::format("a={} b={} c={}", 1, "x", 42);
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=1 b=x c=42\n"});
}
// FEAT-STD-031：std::format 浮点/布尔实参。
CUPEL_TEST(container, std_format_float_bool) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::format("x={} b={} c={}", 3.5, true, 7);
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"x=3.5 b=true c=7\n"});
}
// FEAT-STD-032：vector.insert(index,value) / vector.erase(index)。
CUPEL_TEST(container, vector_insert_erase) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(10);
    v.push_back(20);
    v.push_back(30);
    v.insert(1, 15);
    a := v.size();
    v.erase(2);
    b := v.size();
    x := v[0];
    y := v[1];
    z := v[2];
    std::println("(a)$ (b)$ (x)$ (y)$ (z)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 3 10 15 30\n"});
}
// FEAT-STD-033：string.repeat(n)。
CUPEL_TEST(container, string_repeat) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "ab".repeat(3);
    b := "x".repeat(0);
    std::println("(a)$ [(b)$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ababab []\n"});
}
// FEAT-STD-034：map<string,string> 值（句柄按 i32 存取）。
CUPEL_TEST(container, map_string_values) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, std::string>();
    m["a"] = "one";
    m["b"] = "two";
    x := m["a"];
    y := m.get_or("b", "none");
    z := m.get_or("c", "none");
    std::println("(x)$ (y)$ (z)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"one two none\n"});
}
// FEAT-STD-035：map 迭代支持 string / f64 值。
CUPEL_TEST(container, map_iteration_string_float_values) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, std::string>();
    m["a"] = "one";
    m["b"] = "two";
    for m do (kv) { std::println("(kv.first)$=(kv.second)$"); }

    f := std::map<std::string, f64>();
    f["x"] = 1.5;
    for f do (kv) { std::println("(kv.first)$=(kv.second)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=one\nb=two\nx=1.5\n"});
}
// FEAT-STD-036：map<i64,V>：整数键按十进制串编码，迭代还原为 i64。
CUPEL_TEST(container, map_i64_keys) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<i64, i64>();
    m[1] = 10;
    m[2] = 20;
    m[-3] = 30;
    a := m[1];
    b := m[2];
    c := m[-3];
    d := m.get_or(7, 70);
    n := m.size();
    std::println("(a)$ (b)$ (c)$ (d)$ n=(n)$");
    for m do (kv) { std::println("(kv.first)$=(kv.second)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"10 20 30 70 n=3\n-3=30\n1=10\n2=20\n"});
}
// FEAT-OPT-001：--opt 常量折叠（表达式中字面量算术折叠，产物更小、行为不变）。
CUPEL_TEST(container, constant_folding_opt) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    x := 1 + 2 * 3 + (10 - 4);
    std::println("(x)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());

    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"13\n"});
}
// FEAT-OPT-002：--opt 常量条件分支消除。
CUPEL_TEST(container, constant_branch_elimination) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    if 1 + 1 == 2 { std::println("yes"); } else { std::println("no"); }
    x := 3 * 4 > 10 ? 1 : 2;
    std::println("(x)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt2-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt2-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"yes\n1\n"});
}
// FEAT-OPT-003：--opt 常量三元/逻辑折叠。
CUPEL_TEST(container, constant_ternary_logical_opt) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    x := 3 * 4 > 10 ? 1 : 2;
    y := true && (1 + 1 == 2) ? 5 : 6;
    std::println("(x)$ (y)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt3-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt3-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"1 5\n"});
}
// FEAT-STD-037：optional<T>.value()（空则 trap）。
CUPEL_TEST(container, optional_value_access) {
    auto good = run_source(R"(
import std;
main: () -> int = {
    o: std::optional<i64> = 5;
    a := o.value();
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(good.compiled);
    CUPEL_CHECK(good.ran);
    CUPEL_CHECK_EQ(good.output, std::string{"5\n"});

    auto bad = run_source(R"(
import std;
main: () -> int = {
    o: std::optional<i64> = ();
    a := o.value();
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(bad.compiled);
    CUPEL_CHECK(!bad.ran);
}
// FEAT-STD-038：std::format 的 {{ / }} 转义。
CUPEL_TEST(container, std_format_escaped_braces) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{{x}} = {}", 7);
    b := std::format("{{{}}}", "y");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"{x} = 7 {y}\n"});
}
// FEAT-STD-039：vector.shrink_to_fit（容量降到 size）。
CUPEL_TEST(container, vector_shrink_to_fit) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    a := v.capacity();
    v.shrink_to_fit();
    b := v.capacity();
    n := v.size();
    std::println("(a)$ (b)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 2 2\n"});
}
// FEAT-STD-040：std::format 的 {:x} / {:.Nf} 说明符。
CUPEL_TEST(container, std_format_specifiers) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:x} {:.2f}", 255, 3.14159);
    b := std::format("{:x}", 16);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ff 3.14 10\n"});
}
// FEAT-STD-041：std::format 宽度/对齐（{:N} / {:<N} / {:>N} / {:^N}）。
CUPEL_TEST(container, std_format_width_align) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::format("[{:<5}][{:>5}][{:^5}]", "ab", "cd", "ef");
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[ab   ][   cd][ ef  ]\n"});
}
// FEAT-STD-042：vector.reverse。
CUPEL_TEST(container, vector_reverse) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    v.push_back(3);
    v.reverse();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 2 1\n"});
}
// FEAT-STD-043：string.rfind。
CUPEL_TEST(container, string_rfind) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abab".rfind("ab");
    b := "abc".rfind("z");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 -1\n"});
}
// FEAT-STD-044：vector.sort() 无比较器默认升序（整数/布尔元素）。
CUPEL_TEST(container, vector_sort_default) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(3);
    v.push_back(1);
    v.push_back(2);
    v.sort();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2 3\n"});
}
// FEAT-STD-045：vector<f64>.sort() 默认升序。
CUPEL_TEST(container, vector_sort_float) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<f64>();
    v.push_back(3.5);
    v.push_back(1.5);
    v.push_back(2.5);
    v.sort();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1.5 2.5 3.5\n"});
}
// FEAT-STD-046：vector.emplace_back 作为 push_back 的别名。
CUPEL_TEST(container, vector_emplace_back) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.emplace_back(9);
    std::println("(v[0])$ n=(v.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"9 n=1\n"});
}
// FEAT-STD-047：map.keys() -> vector<K>（string / i64 键）。
CUPEL_TEST(container, map_keys_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["b"] = 2;
    m["a"] = 1;
    ks := m.keys();
    std::println("n=(ks.size())$ (ks[0])$ (ks[1])$");

    mi := std::map<i64, i64>();
    mi[2] = 20;
    mi[1] = 10;
    ki := mi.keys();
    std::println("n=(ki.size())$ (ki[0])$ (ki[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=2 a b\nn=2 1 2\n"});
}
// FEAT-STD-048：map.values() -> vector<V>（i64/f64/string 值）。
CUPEL_TEST(container, map_values_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] = 10;
    m["b"] = 20;
    vs := m.values();
    std::println("n=(vs.size())$ (vs[0])$ (vs[1])$");

    f := std::map<std::string, f64>();
    f["x"] = 1.5;
    fv := f.values();
    std::println("(fv[0])$");

    s := std::map<std::string, std::string>();
    s["k"] = "v";
    sv := s.values();
    std::println("(sv[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=2 10 20\n1.5\nv\n"});
}
// FEAT-OPT-004：--opt 消除 `while false`。
CUPEL_TEST(container, constant_while_false_elimination) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    x := 0;
    while false { x += 1; std::println("never"); }
    std::println("x=(x)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt4-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt4-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"x=0\n"});
}
// FEAT-STD-049：vector.swap（交换 12 字节头）。
CUPEL_TEST(container, vector_swap) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::vector<i64>();
    a.push_back(1);
    b := std::vector<i64>();
    b.push_back(9);
    b.push_back(8);
    a.swap(b);
    std::println("a=(a.size())$ b=(b.size())$ a0=(a[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=2 b=1 a0=9\n"});
}
// FEAT-STD-050：vector.assign(n, value)。
CUPEL_TEST(container, vector_assign) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.assign(4, 7);
    std::println("n=(v.size())$ (v[0])$ (v[3])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=4 7 7\n"});
}
// FEAT-STD-051：string.substr(pos) 默认到末尾。
CUPEL_TEST(container, string_substr_to_end) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abcdef".substr(2);
    b := "abcdef".substr(1, 3);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"cdef bcd\n"});
}
// FEAT-STD-052：string.find(needle, start)。
CUPEL_TEST(container, string_find_from) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abab".find("ab");
    b := "abab".find("ab", 1);
    c := "abab".find("z", 0);
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0 2 -1\n"});
}
// FEAT-STD-053：string.trim_start / trim_end。
CUPEL_TEST(container, string_trim_start_end) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "  x  ".trim_start();
    b := "  x  ".trim_end();
    c := "  x  ".trim();
    std::println("[(a)$][(b)$][(c)$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[x  ][  x][x]\n"});
}
// FEAT-STD-054：string.count(needle)（非重叠匹配数）。
CUPEL_TEST(container, string_count) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abababa".count("ab");
    b := "abc".count("z");
    c := "aaa".count("aa");
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 0 1\n"});
}
// FEAT-STD-055：string.replace_first(from, to)。
CUPEL_TEST(container, string_replace_first) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "aaa".replace_first("a", "b");
    b := "abc".replace_first("z", "y");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"baa abc\n"});
}
// FEAT-STD-056：std::format 的 {:d} 显式十进制说明符。
CUPEL_TEST(container, std_format_decimal_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:d} {:d}", 42, -7);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 -7\n"});
}
// FEAT-STD-057：std::format 的 {:b} 二进制说明符。
CUPEL_TEST(container, std_format_binary_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:b} {:b}", 5, 0);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"101 0\n"});
}
// FEAT-STD-058：std::format 的 {:o} 八进制说明符。
CUPEL_TEST(container, std_format_octal_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:o} {:o}", 8, 0);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 0\n"});
}
// FEAT-STD-059：std::format 填充字符（{:0>5} / {:*^7}）。
CUPEL_TEST(container, std_format_fill_char) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:0>5}", 42);
    b := std::format("{:*^7}", "ab");
    c := std::format("[{:<5}]", "x");
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"00042 **ab*** [x    ]\n"});
}
// FEAT-STD-060：std::format 的 {:+} 符号说明符。
CUPEL_TEST(container, std_format_sign_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:+} {:+} {:+d}", 5, -7, 0);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"+5 -7 +0\n"});
}
// FEAT-STD-061：std::format 的 {:#x} 十六进制前缀说明符。
CUPEL_TEST(container, std_format_hex_prefix_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:#x} {:#x}", 255, 0);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0xff 0x0\n"});
}
// FEAT-STD-062：std::format 的 {:e} 科学计数法说明符。
CUPEL_TEST(container, std_format_scientific_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:e}", 1234.5);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1.234500e+03\n"});
}
// FEAT-STD-063：set.values() -> vector<i64>（升序快照）。
CUPEL_TEST(container, set_values_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::set<i64>();
    s.insert(3);
    s.insert(1);
    s.insert(2);
    v := s.values();
    std::println("n=(v.size())$ (v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=3 1 2 3\n"});
}
// FEAT-OPT-005：--opt 折叠字符串字面量拼接。
CUPEL_TEST(container, constant_string_concat_fold) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    s := "a" + "b" + "c";
    std::println("(s)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt5-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt5-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    CUPEL_CHECK(opt.opt_folds >= 2u);
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"abc\n"});
}
// FEAT-STD-064：std::format 的 {:g} 通用浮点说明符。
CUPEL_TEST(container, std_format_general_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:g} {:g}", 1234.5, 0.0001);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1234.5 0.0001\n"});
}
// FEAT-STD-065：std::format 的 {:f} 定点说明符（默认 6 位）。
CUPEL_TEST(container, std_format_fixed_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:f}", 3.14159);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3.141590\n"});
}
// FEAT-STD-066：string.compare（-1/0/1 语义，来自 string_view::compare 符号）。
CUPEL_TEST(container, string_compare) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "a".compare("b");
    b := "b".compare("a");
    c := "x".compare("x");
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"-1 1 0\n"});
}
// FEAT-STD-067：vector.resize 放大零填充 / 截断。
CUPEL_TEST(container, vector_resize_growth) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    v.resize(5);
    std::println("n=(v.size())$ (v[1])$ (v[4])$");
    v.resize(1);
    std::println("m=(v.size())$ (v[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=5 2 0\nm=1 1\n"});
}
// FEAT-STD-068：std::format 组合宽度+精度（{:>8.2f} / {:<8.1f}）。
CUPEL_TEST(container, std_format_width_precision) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("[{:>8.2f}]", 3.14159);
    b := std::format("[{:<8.1f}]", 2.5);
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[    3.14] [2.5     ]\n"});
}
// FEAT-STD-069：vector<std::string> 的 push_back 与带比较器 sort。
CUPEL_TEST(container, vector_string_push_sort) {
    auto r = run_source(R"(
import std;
cmp: (a: std::string, b: std::string) -> bool = { return a < b; }
main: () -> int = {
    v := std::vector<std::string>();
    v.push_back("b");
    v.push_back("a");
    v.sort(cmp);
    std::println("(v[0])$ (v[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a b\n"});
}
// FEAT-STD-070：vector<i32> 默认升序（4 字节元素换位路径）。
CUPEL_TEST(container, vector_i32_sort) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i32>();
    v.push_back(3);
    v.push_back(1);
    v.push_back(2);
    v.sort();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2 3\n"});
}
// FEAT-STD-071：vector<f32> 默认升序（f32 换位暂存）。
CUPEL_TEST(container, vector_f32_sort) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<f32>();
    v.push_back(3.5);
    v.push_back(1.5);
    v.push_back(2.5);
    v.sort();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1.5 2.5 3.5\n"});
}
// FEAT-STD-072：vector<std::string> 无比较器默认字典序升序。
CUPEL_TEST(container, vector_string_sort_default) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<std::string>();
    v.push_back("b");
    v.push_back("c");
    v.push_back("a");
    v.sort();
    std::println("(v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a b c\n"});
}
// FEAT-STD-073：vector<string>.contains/index_of 按内容比较。
CUPEL_TEST(container, vector_string_contains) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<std::string>();
    v.push_back("a");
    v.push_back("b");
    c1 := v.contains("a");
    c2 := v.contains("z");
    i1 := v.index_of("b");
    i2 := v.index_of("z");
    std::println("(c1)$ (c2)$ (i1)$ (i2)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false 1 -1\n"});
}
// FEAT-STD-074：string.split(sep, limit) 最多切出 limit 段。
CUPEL_TEST(container, string_split_limit) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := "a,b,c".split(",", 2);
    std::println("n=(v.size())$ (v[0])$ (v[1])$");
    w := "a,b".split(",");
    std::println("m=(w.size())$ (w[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=2 a b,c\nm=2 b\n"});
}
// FEAT-STD-075：vector<string>.insert 中间插入。
CUPEL_TEST(container, vector_string_insert) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<std::string>();
    v.push_back("a");
    v.push_back("c");
    v.insert(1, "b");
    std::println("n=(v.size())$ (v[0])$ (v[1])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=3 a b c\n"});
}
// FEAT-STD-076：std::format 组合宽度+整数进制（{:>5d} / {:<5x} / {:^5b}）。
CUPEL_TEST(container, std_format_int_width_base) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("[{:>5d}] [{:<5x}] [{:^5b}]", 42, 255, 5);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[   42] [ff   ] [ 101 ]\n"});
}
// FEAT-STD-077：std::format 组合宽度+字符串（{:>5s} / {:<5s} / {:^5s}）。
CUPEL_TEST(container, std_format_string_width) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("[{:>5s}] [{:<5s}] [{:^5s}]", "ab", "cd", "ef");
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[   ab] [cd   ] [ ef  ]\n"});
}
// FEAT-STD-078：空 map 的 keys()/values() 快照。
CUPEL_TEST(container, map_empty_snapshots) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    ks := m.keys();
    vs := m.values();
    std::println("(ks.size())$ (vs.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0 0\n"});
}
// FEAT-STD-079：vector.fill(value) 全区间填充。
CUPEL_TEST(container, vector_fill) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    v.push_back(3);
    v.fill(8);
    std::println("n=(v.size())$ (v[0])$ (v[2])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=3 8 8\n"});
}
// FEAT-STD-080：string.replace_last(from,to) 只替换最后一处。
CUPEL_TEST(container, string_replace_last) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "aaa".replace_last("a", "b");
    b := "abc".replace_last("z", "y");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"aab abc\n"});
}
// FEAT-STD-081：string.find_last_of(chars)。
CUPEL_TEST(container, string_find_last_of) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abcabc".find_last_of("bc");
    b := "abc".find_last_of("z");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 -1\n"});
}
// FEAT-STD-082：string.find_first_of(chars)。
CUPEL_TEST(container, string_find_first_of) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "abcabc".find_first_of("bc");
    b := "abc".find_first_of("z");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 -1\n"});
}
// FEAT-STD-083：string.find_first_not_of / find_last_not_of。
CUPEL_TEST(container, string_find_not_of) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := "xxabc".find_first_not_of("x");
    b := "abcxx".find_last_not_of("x");
    c := "xxx".find_first_not_of("x");
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 2 -1\n"});
}
// FEAT-STD-084：std::format 的 {:#b} / {:#o} 前缀说明符。
CUPEL_TEST(container, std_format_bin_oct_prefix) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:#b} {:#o}", 5, 8);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0b101 010\n"});
}
// FEAT-OPT-006：--opt 代数恒等式 x+0/x-0/x*1/x/1。
CUPEL_TEST(container, algebraic_identity_opt) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    x := 7;
    a := x + 0;
    b := x * 1;
    c := x - 0;
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt6-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt6-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    CUPEL_CHECK(opt.opt_folds >= 3u);
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"7 7 7\n"});
}
// FEAT-OPT-007：--opt 删除 panic 之后的不可达语句。
CUPEL_TEST(container, dead_code_after_panic_opt) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    std::println("before");
    panic("boom");
    std::println("after");
    return 0;
}
)";
    auto plain = compile_ast_baseline(src, "<opt7-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt7-on>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    CUPEL_CHECK(opt.wasm.size() < plain.wasm.size());
    auto vm = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(!vm->run().has_value());
}
// FEAT-STD-085：std::format 的 {:c} 字符说明符。
CUPEL_TEST(container, std_format_char_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:c}{:c}", 65, 66);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"AB\n"});
}
// FEAT-STD-086：expected.error_or + 直接初始化（T / unexpected）。
CUPEL_TEST(container, expected_error_or) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a: std::expected<i64, std::string> = 7;
    b: std::expected<i64, std::string> = std::unexpected("bad");
    std::println("(a.has_value())$ (b.has_value())$");
    std::println("a=[(a.error_or(\"none\"))$] b=[(b.error_or(\"none\"))$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"true false\na=[none] b=[bad]\n"});
}
// FEAT-STD-087：std::format 组合宽度+字符（{:>3c}）。
CUPEL_TEST(container, std_format_char_width) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("[{:>3c}]", 65);
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[  A]\n"});
}
// FEAT-STD-088：std::error 最小消息类型 + expected.error().message()。
CUPEL_TEST(container, std_error_message) {
    auto r = run_source(R"(
import std;
fail: () -> std::expected<i64, std::error> = {
    return std::unexpected("bad");
}
main: () -> int = {
    e := fail();
    std::println("error=[(e.error().message())$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"error=[bad]\n"});
}
// FEAT-STD-089：std::fs_exists(path)。
CUPEL_TEST(container, fs_exists) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::fs_exists(".");
    b := std::fs_exists("__cupel_definitely_missing__");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-090：std::fs_is_directory(path)。
CUPEL_TEST(container, fs_is_directory) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::fs_is_directory(".");
    b := std::fs_is_directory("__cupel_definitely_missing__");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-091：std::fs_current_path()。
CUPEL_TEST(container, fs_current_path) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_current_path();
    std::println("ok=(p.size() > 0)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-092：std::fs_file_size(path)（成功=字节数，失败=-1）。
CUPEL_TEST(container, fs_file_size) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_size_test.txt";
    {
        std::ofstream f{path, std::ios::binary};
        f << "abcde";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_file_size("{}");
    b := std::fs_file_size("__cupel_definitely_missing__");
    std::println("(a)$ (b)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 -1\n"});
}
// FEAT-STD-093：std::fs_create_directory(path)。
CUPEL_TEST(container, fs_create_directory) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_mkdir_test";
    std::error_code ec{};
    std::filesystem::remove_all(path, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_create_directory("{}");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    const bool made = std::filesystem::is_directory(path, ec);
    std::filesystem::remove_all(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(made);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-094：std::fs_remove(path)。
CUPEL_TEST(container, fs_remove) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_remove_test.txt";
    {
        std::ofstream f{path, std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_remove("{}");
    b := std::fs_remove("__cupel_definitely_missing__");
    std::println("(a)$ (b)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::error_code ec{};
    const bool gone = !std::filesystem::exists(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(gone);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-095：std::fs_read_text(path)。
CUPEL_TEST(container, fs_read_text) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_read_test.txt";
    {
        std::ofstream f{path, std::ios::binary};
        f << "hello";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    t := std::fs_read_text("{}");
    std::println("(t)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hello\n"});
}
// FEAT-STD-096：std::fs_write_text(path, text)。
CUPEL_TEST(container, fs_write_text) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_write_test.txt";
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_write_text("{}", "hello");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{path, std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"hello"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-097：std::fs_rename(from, to)。
CUPEL_TEST(container, fs_rename) {
    const auto from = std::filesystem::temp_directory_path() / "cupel_fs_rename_a.txt";
    const auto to = std::filesystem::temp_directory_path() / "cupel_fs_rename_b.txt";
    std::error_code ec{};
    {
        std::ofstream f{from, std::ios::binary};
        f << "x";
    }
    std::filesystem::remove(to, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_rename("{}", "{}");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           from.generic_string(), to.generic_string());
    auto r = run_source(src);
    const bool moved = std::filesystem::exists(to, ec) && !std::filesystem::exists(from, ec);
    std::filesystem::remove(to, ec);
    std::filesystem::remove(from, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(moved);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-098：std::fs_copy_file(from, to)。
CUPEL_TEST(container, fs_copy_file) {
    const auto from = std::filesystem::temp_directory_path() / "cupel_fs_copy_a.txt";
    const auto to = std::filesystem::temp_directory_path() / "cupel_fs_copy_b.txt";
    std::error_code ec{};
    {
        std::ofstream f{from, std::ios::binary};
        f << "hello";
    }
    std::filesystem::remove(to, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_copy_file("{}", "{}");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           from.generic_string(), to.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{to, std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove(from, ec);
    std::filesystem::remove(to, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"hello"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-099：std::env_get(name)。
CUPEL_TEST(container, env_get) {
#ifdef _WIN32
    _putenv("CUPEL_ENV_TEST=hello");
#else
    setenv("CUPEL_ENV_TEST", "hello", 1);
#endif
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::env_get("CUPEL_ENV_TEST");
    b := std::env_get("CUPEL_ENV_DEFINITELY_MISSING");
    std::println("(a)$ [(b)$]");
    return 0;
}
)");
#ifdef _WIN32
    _putenv("CUPEL_ENV_TEST=");
#else
    unsetenv("CUPEL_ENV_TEST");
#endif
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hello []\n"});
}
// FEAT-STD-100：std::env_set(name, value)。
CUPEL_TEST(container, env_set) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ok := std::env_set("CUPEL_ENV_SET_TEST", "world");
    v := std::env_get("CUPEL_ENV_SET_TEST");
    std::println("(ok)$ (v)$");
    return 0;
}
)");
    auto clear = std::format(R"(
import std;
main: () -> int = {{
    _ := std::env_set("CUPEL_ENV_SET_TEST", "");
    return 0;
}}
)");
    auto c = run_source(clear);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(c.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true world\n"});
}
// FEAT-STD-101：std::process_id()。
CUPEL_TEST(container, process_id) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    pid := std::process_id();
    std::println("ok=(pid > 0)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-102：std::process_sleep_ms(ms)。
CUPEL_TEST(container, process_sleep_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::process_sleep_ms(30);
    std::println("ok");
    return 0;
}
)");
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - t0)
                             .count();
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(elapsed >= 10);
    CUPEL_CHECK_EQ(r.output, std::string{"ok\n"});
}
// FEAT-STD-103：std::time_now_ms() 单调时钟。
CUPEL_TEST(container, time_now_ms) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::time_now_ms();
    std::process_sleep_ms(5);
    b := std::time_now_ms();
    std::println("ok=(b >= a)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-104：std::time_unix_ms() 墙钟毫秒。
CUPEL_TEST(container, time_unix_ms) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    t := std::time_unix_ms();
    std::println("ok=(t > 1600000000000)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-105：std::fs_read_dir(path) -> vector<string>。
CUPEL_TEST(container, fs_read_dir) {
    const auto dir = std::filesystem::temp_directory_path() / "cupel_fs_dir_test";
    std::error_code ec{};
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    {
        std::ofstream a{dir / "a.txt", std::ios::binary};
        a << "a";
        std::ofstream b{dir / "b.txt", std::ios::binary};
        b << "b";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    v := std::fs_read_dir("{}");
    std::println("n=(v.size())$");
    return 0;
}}
)",
                           dir.generic_string());
    auto r = run_source(src);
    std::filesystem::remove_all(dir, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=2\n"});
}
// FEAT-STD-106：std::fs_join(a, b)。
CUPEL_TEST(container, fs_join) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_join("a", "b");
    std::println("(p)$");
    return 0;
}
)");
    const auto expected = (std::filesystem::path{"a"} / "b").string() + "\n";
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-107：std::fs_parent(path)。
CUPEL_TEST(container, fs_parent) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_parent("a/b");
    std::println("(p)$");
    return 0;
}
)");
    const auto expected = std::filesystem::path{"a/b"}.parent_path().string() + "\n";
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-108：std::fs_filename(path)。
CUPEL_TEST(container, fs_filename) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_filename("a/b.txt");
    std::println("(p)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"b.txt\n"});
}
// FEAT-STD-109：std::fs_extension(path)。
CUPEL_TEST(container, fs_extension) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_extension("a/b.txt");
    q := std::fs_extension("a/noext");
    std::println("(p)$ [(q)$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{".txt []\n"});
}
// FEAT-STD-110：std::fs_stem(path)。
CUPEL_TEST(container, fs_stem) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_stem("a/b.txt");
    std::println("(p)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"b\n"});
}
// FEAT-STD-111：std::fs_absolute(path)。
CUPEL_TEST(container, fs_absolute) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_absolute(".");
    std::println("(p)$");
    return 0;
}
)");
    const auto expected = std::filesystem::absolute(".").string() + "\n";
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-112：std::fs_is_file(path)。
CUPEL_TEST(container, fs_is_file) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_isfile_test.txt";
    {
        std::ofstream f{path, std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_is_file("{}");
    b := std::fs_is_file("{}");
    std::println("(a)$ (b)$");
    return 0;
}}
)",
                           path.generic_string(), path.parent_path().generic_string());
    auto r = run_source(src);
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-113：std::fs_relative(path, base)。
CUPEL_TEST(container, fs_relative) {
    const auto root = std::filesystem::temp_directory_path() / "cupel_fs_rel_test";
    std::error_code ec{};
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "a", ec);
    {
        std::ofstream f{root / "a" / "b.txt", std::ios::binary};
        f << "x";
    }
    const auto path = root / "a" / "b.txt";
    const auto base = root / "a";
    auto src = std::format(R"(
import std;
main: () -> int = {{
    p := std::fs_relative("{}", "{}");
    std::println("(p)$");
    return 0;
}}
)",
                           path.generic_string(), base.generic_string());
    auto r = run_source(src);
    const auto expected = std::filesystem::relative(path, base, ec).string() + "\n";
    std::filesystem::remove_all(root, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-114：std::fs_canonical(path)。
CUPEL_TEST(container, fs_canonical) {
    const auto root = std::filesystem::temp_directory_path() / "cupel_fs_canon_test";
    std::error_code ec{};
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    p := std::fs_canonical("{}");
    std::println("(p)$");
    return 0;
}}
)",
                           root.generic_string());
    auto r = run_source(src);
    const auto expected = std::filesystem::canonical(root, ec).string() + "\n";
    std::filesystem::remove_all(root, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-115：std::fs_temp_directory()。
CUPEL_TEST(container, fs_temp_directory) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    p := std::fs_temp_directory();
    std::println("(p)$");
    return 0;
}
)");
    std::error_code ec{};
    const auto expected = std::filesystem::temp_directory_path(ec).string() + "\n";
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, expected);
}
// FEAT-STD-116：std::fs_remove_all(path)。
CUPEL_TEST(container, fs_remove_all) {
    const auto root = std::filesystem::temp_directory_path() / "cupel_fs_rmall_test";
    std::error_code ec{};
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "sub", ec);
    {
        std::ofstream a{root / "a.txt", std::ios::binary};
        a << "a";
        std::ofstream b{root / "sub" / "b.txt", std::ios::binary};
        b << "b";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    n := std::fs_remove_all("{}");
    std::println("(n)$");
    return 0;
}}
)",
                           root.generic_string());
    auto r = run_source(src);
    std::filesystem::remove_all(root, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4\n"});
}
// FEAT-STD-117：std::fs_copy_directory(from, to)。
CUPEL_TEST(container, fs_copy_directory) {
    const auto src_dir = std::filesystem::temp_directory_path() / "cupel_fs_copydir_src";
    const auto dst_dir = std::filesystem::temp_directory_path() / "cupel_fs_copydir_dst";
    std::error_code ec{};
    std::filesystem::remove_all(src_dir, ec);
    std::filesystem::remove_all(dst_dir, ec);
    std::filesystem::create_directories(src_dir / "sub", ec);
    {
        std::ofstream f{src_dir / "sub" / "a.txt", std::ios::binary};
        f << "hello";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_copy_directory("{}", "{}");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           src_dir.generic_string(), dst_dir.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{dst_dir / "sub" / "a.txt", std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove_all(src_dir, ec);
    std::filesystem::remove_all(dst_dir, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"hello"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-118：std::fs_create_directories(path)。
CUPEL_TEST(container, fs_create_directories) {
    const auto root = std::filesystem::temp_directory_path() / "cupel_fs_mkdirs_test";
    std::error_code ec{};
    std::filesystem::remove_all(root, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_create_directories("{}/a/b/c");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           root.generic_string());
    auto r = run_source(src);
    const bool made = std::filesystem::is_directory(root / "a" / "b" / "c", ec);
    std::filesystem::remove_all(root, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(made);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-119：std::fs_hard_link(from, to)。
CUPEL_TEST(container, fs_hard_link) {
    const auto from = std::filesystem::temp_directory_path() / "cupel_fs_link_a.txt";
    const auto to = std::filesystem::temp_directory_path() / "cupel_fs_link_b.txt";
    std::error_code ec{};
    std::filesystem::remove(from, ec);
    std::filesystem::remove(to, ec);
    {
        std::ofstream f{from, std::ios::binary};
        f << "hello";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_hard_link("{}", "{}");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           from.generic_string(), to.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{to, std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove(from, ec);
    std::filesystem::remove(to, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"hello"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-120：std::fs_resize_file(path, size)。
CUPEL_TEST(container, fs_resize_file) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_resize_test.txt";
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    {
        std::ofstream f{path, std::ios::binary};
        f << "abc";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_resize_file("{}", 5);
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    const auto size = std::filesystem::file_size(path, ec);
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(size, static_cast<std::uintmax_t>(5));
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-121：std::fs_last_write_ms(path)。
CUPEL_TEST(container, fs_last_write_ms) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_mtime_test.txt";
    std::error_code ec{};
    {
        std::ofstream f{path, std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    t := std::fs_last_write_ms("{}");
    std::println("(t)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    std::int64_t got = 0;
    std::from_chars(r.output.data(), r.output.data() + r.output.size(), got);
    const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::system_clock::now().time_since_epoch())
                         .count();
    CUPEL_CHECK(got > 0);
    CUPEL_CHECK(got <= now + 60'000);
    CUPEL_CHECK(got >= now - 3'600'000);
}
// FEAT-STD-122：std::fs_is_symlink(path)。
CUPEL_TEST(container, fs_is_symlink) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_symlink_test.txt";
    std::error_code ec{};
    {
        std::ofstream f{path, std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_is_symlink("{}");
    b := std::fs_is_symlink("__cupel_definitely_missing__");
    std::println("(a)$ (b)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"false false\n"});
}
// FEAT-STD-123：std::fs_read_symlink(path)。
CUPEL_TEST(container, fs_read_symlink) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_readlink_test.txt";
    std::error_code ec{};
    {
        std::ofstream f{path, std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_read_symlink("{}");
    b := std::fs_read_symlink("__cupel_definitely_missing__");
    std::println("[(a)$][(b)$]");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"[][]\n"});
}
// FEAT-STD-124：std::fs_is_empty(path)。
CUPEL_TEST(container, fs_is_empty) {
    const auto root = std::filesystem::temp_directory_path() / "cupel_fs_empty_test";
    std::error_code ec{};
    std::filesystem::remove_all(root, ec);
    std::filesystem::create_directories(root / "empty", ec);
    std::filesystem::create_directories(root / "full", ec);
    {
        std::ofstream f{root / "full" / "a.txt", std::ios::binary};
        f << "x";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    a := std::fs_is_empty("{}/empty");
    b := std::fs_is_empty("{}/full");
    std::println("(a)$ (b)$");
    return 0;
}}
)",
                           root.generic_string(), root.generic_string());
    auto r = run_source(src);
    std::filesystem::remove_all(root, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-125：std::optional<T>::reset()。
CUPEL_TEST(container, optional_reset) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a: std::optional<i64> = 5;
    b: std::optional<std::string> = "x";
    a.reset();
    b.reset();
    std::println("(a.has_value())$ (b.has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"false false\n"});
}
// FEAT-STD-126：std::optional<T>::emplace(v)。
CUPEL_TEST(container, optional_emplace) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a: std::optional<i64> = std::optional<i64>();
    b: std::optional<std::string> = std::optional<std::string>();
    a.emplace(7);
    b.emplace("x");
    std::println("(a.has_value())$ (a.value_or(0))$ (b.has_value())$ (b.value_or(\"\"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true 7 true x\n"});
}
// FEAT-STD-127：std::expected<T,E>::emplace(v)。
CUPEL_TEST(container, expected_emplace) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    e: std::expected<i64, std::string> = std::unexpected("bad");
    e.emplace(9);
    std::println("(e.has_value())$ (e.value_or(0))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true 9\n"});
}
// FEAT-STD-128：std::fs_set_current_path(path)。
CUPEL_TEST(container, fs_set_current_path) {
    const auto old = std::filesystem::current_path();
    const auto dir = std::filesystem::temp_directory_path() / "cupel_fs_chdir_test";
    std::error_code ec{};
    std::filesystem::remove_all(dir, ec);
    std::filesystem::create_directories(dir, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_set_current_path("{}");
    p := std::fs_current_path();
    std::println("(ok)$ (p)$");
    return 0;
}}
)",
                           dir.generic_string());
    auto r = run_source(src);
    std::filesystem::current_path(old, ec);
    std::filesystem::remove_all(dir, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::format("true {}\n", dir.string()));
}
// FEAT-STD-129：std::net_hostname()。
CUPEL_TEST(container, net_hostname) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    h := std::net_hostname();
    std::println("ok=(h.size() > 0)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-130：std::fs_read_lines(path) -> vector<string>。
CUPEL_TEST(container, fs_read_lines) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_lines_test.txt";
    std::error_code ec{};
    {
        std::ofstream f{path, std::ios::binary};
        f << "a\nb\nc";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    v := std::fs_read_lines("{}");
    std::println("n=(v.size())$ first=(v[0])$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=3 first=a\n"});
}
// FEAT-STD-131：std::fs_append_text(path, text)。
CUPEL_TEST(container, fs_append_text) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_append_test.txt";
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    {
        std::ofstream f{path, std::ios::binary};
        f << "a";
    }
    auto src = std::format(R"(
import std;
main: () -> int = {{
    ok := std::fs_append_text("{}", "b");
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{path, std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"ab"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-132：std::fs_write_lines(path, vector<string>)。
CUPEL_TEST(container, fs_write_lines) {
    const auto path = std::filesystem::temp_directory_path() / "cupel_fs_wlines_test.txt";
    std::error_code ec{};
    std::filesystem::remove(path, ec);
    auto src = std::format(R"(
import std;
main: () -> int = {{
    v := std::vector<std::string>();
    v.push_back("a");
    v.push_back("b");
    ok := std::fs_write_lines("{}", v);
    std::println("ok=(ok)$");
    return 0;
}}
)",
                           path.generic_string());
    auto r = run_source(src);
    std::string content{};
    if (std::ifstream f{path, std::ios::binary}) {
        content.assign(std::istreambuf_iterator<char>{f}, std::istreambuf_iterator<char>{});
    }
    std::filesystem::remove(path, ec);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(content, std::string{"a\nb"});
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-133：std::env_names()。
CUPEL_TEST(container, env_names) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::env_names();
    std::println("ok=(v.size() > 0)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok=true\n"});
}
// FEAT-STD-134：std::env_remove(name)。
CUPEL_TEST(container, env_remove) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    _ := std::env_set("CUPEL_ENV_REMOVE_TEST", "x");
    ok := std::env_remove("CUPEL_ENV_REMOVE_TEST");
    v := std::env_get("CUPEL_ENV_REMOVE_TEST");
    std::println("(ok)$ [(v)$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true []\n"});
}
// FEAT-STD-135：std::env_has(name)。
CUPEL_TEST(container, env_has) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::env_set("CUPEL_ENV_HAS_TEST", "1");
    a := std::env_has("CUPEL_ENV_HAS_TEST");
    b := std::env_has("CUPEL_ENV_HAS_MISSING");
    std::env_remove("CUPEL_ENV_HAS_TEST");
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-STD-136：std::string::replace_all(old, new)。
CUPEL_TEST(container, string_replace_all) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "a-b-a";
    std::println("(s.replace_all(\"-\", \"+\"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a+b+a\n"});
}
// FEAT-STD-137：std::set<T>::empty()。
CUPEL_TEST(container, set_empty) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := std::set<i64>();
    a := s.empty();
    s.insert(1);
    b := s.empty();
    std::println("(a)$ (b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false\n"});
}
// FEAT-OPT-008：--opt 与未优化的差分冒烟（同源码输出必须一致）。
CUPEL_TEST(container, opt_differential_smoke) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    sum := 0;
    i := 0;
    while i < 100 {
        sum += i * 2 + 0;
        i += 1;
    }
    if sum > 0 {
        std::println("sum=(sum)$");
    } else {
        std::println("neg");
    }
    v := std::vector<i64>();
    v.push_back(1);
    v.push_back(2);
    v.push_back(3);
    v.push_back(4);
    std::println("n=(v.size())$ last=(v[3])$");
    return 0;
}
)";
    auto plain = driver::compile_text(src, "<diff-plain>");
    CUPEL_CHECK(plain.ok());
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<diff-opt>", co);
    CUPEL_CHECK(opt.ok());
    if (!plain.ok() || !opt.ok()) return;
    auto a = interp::Vm::load(plain.wasm);
    auto b = interp::Vm::load(opt.wasm);
    CUPEL_CHECK(a.has_value());
    CUPEL_CHECK(b.has_value());
    if (!a || !b) return;
    auto ra = a->run("_start");
    auto rb = b->run("_start");
    CUPEL_CHECK(ra.has_value());
    CUPEL_CHECK(rb.has_value());
    if (!ra || !rb) return;
    CUPEL_CHECK_EQ(*ra, *rb);
    CUPEL_CHECK_EQ(std::string{a->output()}, std::string{b->output()});
    CUPEL_CHECK_EQ(std::string{a->output()}, std::string{"sum=9900\nn=4 last=4\n"});
}
// FEAT-OPT-009：--opt 产物 golden 快照（字节数 + FNV-1a 64）。
CUPEL_TEST(container, opt_golden_snapshot) {
    constexpr auto src = R"(
import std;
main: () -> int = {
    x := 7;
    a := x + 0;
    std::println("(a)$");
    return 0;
}
)";
    cupel::driver::CompileOptions co{};
    co.lower.fold_constants = true;
    auto opt = driver::compile_text(src, "<opt-golden>", co);
    CUPEL_CHECK(opt.ok());
    if (!opt.ok()) return;
    std::uint64_t h = 1469598103934665603ull;
    for (const auto b : opt.wasm) {
        h ^= static_cast<std::uint8_t>(b);
        h *= 1099511628211ull;
    }
    // 262 → 284：恒建 vtable 表 + funcref 表 + elem 段；284 → 323：println 输出事务
    // 增加 out_begin/out_end；323 → 349：插值作为值登记 str_from_f64；349 → 381：
    // 值上下文说明符登记 str_from_f64_prec（2026-11-26）；381 → 383：
    // 线性内存上限从 `min+16` 改成 wasm 规范上限 65536 页（LEB128 多两个字节，2026-11-27）。
    CUPEL_CHECK_EQ(opt.wasm.size(), static_cast<std::size_t>(383));
}

// FEAT-ERR-002：--checked-bounds 插桩模式把越界从 trap 变成可捕获的 std::error；
// 默认模式仍是 wasm trap（不可捕获，§23.5）。
CUPEL_TEST(container, checked_bounds_is_catchable) {
    const std::string src = R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    try {
        x := v[5];
        std::println("no-throw=(x)$");
    } catch(e: std::error) {
        std::println("caught=(e.message())$");
    }
    return 0;
}
)";
    // 默认：越界 = trap
    auto plain = run_source(src);
    CUPEL_CHECK(plain.compiled);
    CUPEL_CHECK(!plain.ran);
    CUPEL_CHECK(plain.has_code(ErrCode::rt_trap));

    // --checked-bounds：越界可被 catch 接住
    driver::CompileOptions co{};
    co.lower.checked_bounds = true;
    auto c = driver::compile_text(src, "<checked-bounds>", co);
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()},
                   std::string{"caught=vector 下标越界（--checked-bounds 插桩，可被 catch(e: "
                               "std::error) 捕获）\n"});
}

// FEAT-USING-001：`using n::f;` 名字导入（含插值表达式里的短名）。
CUPEL_TEST(container, using_name_import) {
    auto r = run_source(R"(
import std;
util: namespace = {
    double_it: (x: i64) -> i64 = { return x * 2; }
}
using util::double_it;
main: () -> int = {
    a := double_it(21);
    std::println("(a)$ (double_it(10))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 20\n"});
}
// FEAT-IMPLICIT-001：`implicit` 修饰符接受（cupel 无隐式转换，仅语法兼容）。
CUPEL_TEST(container, implicit_modifier_accepted) {
    auto r = run_source(R"(
import std;
Box: type = {
    v: i64 = 0;
    operator=: (implicit out this, val: i64) = { v = val; }
}
main: () -> int = {
    b := Box(5);
    std::println("v=(b.v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v=5\n"});
}
// FEAT-UNCHECKED-002：`unchecked_cmp_less/greater` 与 `unchecked_div`（显式标注无额外检查）。
CUPEL_TEST(container, unchecked_cmp_div) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := unchecked_cmp_less(1, 2);
    b := unchecked_cmp_greater(1, 2);
    c := unchecked_div(7, 2);
    d := unchecked_div(7.0, 2.0);
    std::println("(a)$ (b)$ (c)$ (d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true false 3 3.5\n"});
}
// FEAT-UNCHECKED-001：`unchecked_narrow<T>(x)` / `unchecked_cast<T>(x)`（显式泛型调用，语义同 as）。
CUPEL_TEST(container, unchecked_narrow_cast) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    x := 300;
    y := unchecked_narrow<i16>(x);
    z := unchecked_cast<i8>(x);
    w: i16 = unchecked_narrow<i16>(7);
    std::println("(y)$ (z)$ (w)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"300 300 7\n"});
}
// FEAT-DEL-001：`delete p;` 提前析构 unique_ptr 指向的对象并置空（dtor 在 delete 处运行）。
CUPEL_TEST(container, delete_stmt) {
    auto r = run_source(R"(
import std;
Box: type = {
    v: i64 = 0;
    operator=: (move this) = { std::println("dtor"); }
}
main: () -> int = {
    p := new Box();
    p->v = 3;
    std::println("v=(p->v)$");
    delete p;
    std::println("after delete");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v=3\ndtor\nafter delete\n"});
}
// FEAT-ARROW-001：`p->v = x`（unique_ptr 的箭头成员赋值）按 pointee 布局写入。
CUPEL_TEST(container, arrow_member_assign) {
    auto r = run_source(R"(
import std;
Box: type = {
    v: i64 = 0;
}
main: () -> int = {
    p := new Box();
    p->v = 3;
    std::println("v=(p->v)$");
    p->v += 4;
    std::println("v2=(p->v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v=3\nv2=7\n"});
}
// FEAT-NEW-001：`new T(args)` 映射为 `std::make_unique<T>(args)`（cupel 无裸指针）。
CUPEL_TEST(container, new_maps_to_make_unique) {
    auto r = run_source(R"(
import std;
Box: type = {
    v: i64 = 0;
    operator=: (out this, val: i64) = { v = val; }
}
main: () -> int = {
    b := new Box(7);
    std::println("v=(b->v)$");
    d := new Box();
    std::println("d=(d->v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v=7\nd=0\n"});
}
// FEAT-FNVAL-004：嵌套函数类型返回值 `() -> ((i64) -> i64)`——返回一个函数值并调用它。
// 修复前：`parse_type` 把外层 `(` 当参数表、`type_starts_at` 也把 `((` 当表达式，直接报语法错误。
CUPEL_TEST(container, function_value_returned) {
    auto r = run_source(R"(
import std;

dbl: (x: i64) -> i64 = { return x * 2; }

mk: () -> ((i64) -> i64) = { return dbl; }

main: () -> int = {
    f := mk();
    std::println("(f(21))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42"} + static_cast<char>(10));
}

// FEAT-FNVAL-003：函数值存进变量（`f := dbl`）后间接调用。
//
// 注意：`() -> ((i64) -> i64)` 这种嵌套函数类型返回值自 2026-11-26 起支持（FEAT-FNVAL-004）：
// `parse_type` 把“`(` 后紧跟 `(`”识别为**分组**函数类型，`type_starts_at` 同步。
CUPEL_TEST(container, function_value_in_variable) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
main: () -> int = {
    f := dbl;
    std::println("(f(21))$ (f(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 10\n"});
}
// FEAT-FNVAL-002：通过函数值间接调用（`call_indirect`，表 1 = funcref）。
CUPEL_TEST(container, function_value_indirect_call) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
add3: (x: i64) -> i64 = { return x + 3; }
apply: (f: (i64) -> i64, x: i64) -> i64 = { return f(x); }
main: () -> int = {
    std::println("(apply(dbl, 21))$ (apply(add3, 39))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 42\n"});
}
// FEAT-FNVAL-001：函数名作为值（funcref 槽号）传给函数类型的形参。
CUPEL_TEST(container, function_name_as_value) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
apply: (f: (i64) -> i64, x: i64) -> i64 = { return x; }
main: () -> int = {
    y := apply(dbl, 21);
    std::println("(y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"21\n"});
}
// FEAT-FNVAL-000：函数类型 `(T) -> R` 语法被接受；值表示未实现，声明处明确拒绝。
CUPEL_TEST(container, function_type_syntax_and_guard) {
    auto r = run_source(R"(
import std;
apply: (f: (i64) -> i64, x: i64) -> i64 = { return x; }
main: () -> int = {
    std::println("(apply(1, 2))$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// —— 闭包（§2.9）：带捕获 lambda 的一等函数值 ——
//
// v0.1 取舍（有意为之）：捕获是**创建闭包那一刻的值拷贝**，不是引用捕获。
// 环境记录放在运行时堆上（`cupel.rt.closure_env_new`，计入 §22.1 第三本账
// `runtime_bytes`），记录里是「代码入口 + 捕获值」；函数值本身是 32 位 tagged 句柄
// （bit31 置位 = 闭包记录，否则仍是 funcref 表槽）。调用点先把环境写进模块全局再
// `call_indirect`，闭包体序言把环境读进局部——签名不变、热路径不装箱。

// 捕获外层局部：`x + n`（n 是 i32，按 i64 提升后相加）。
CUPEL_TEST(closure, capture_outer_local) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := 10;
    f := :(x: i64) -> i64 = { return x + n; };
    std::println("(f(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15\n"});
}

// 值语义：闭包持有创建时的快照；外层之后改 n 不会改到闭包里那一份。
CUPEL_TEST(closure, capture_is_value_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := 10;
    f := :(x: i64) -> i64 = { return x + n; };
    n = 100;
    std::println("(f(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15\n"});
}

// 同一个 lambda 表达式分别用不同捕获值创建两次：两个环境互不影响
// （环境在堆上、随创建点各分配一份）。
CUPEL_TEST(closure, two_instances_have_independent_env) {
    auto r = run_source(R"(
import std;
make_adder: (n: i64) -> ((i64) -> i64) = {
    return :(x: i64) -> i64 = { return x + n; };
}
main: () -> int = {
    a := make_adder(10);
    b := make_adder(100);
    std::println("(a(5))$ (b(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"15 105\n"});
}

// 闭包作为实参传递，并在被调函数里间接调用。
CUPEL_TEST(closure, capture_passed_as_argument) {
    auto r = run_source(R"(
import std;
apply: (f: (i64) -> i64, x: i64) -> i64 = { return f(x); }
main: () -> int = {
    n := 3;
    addn := :(x: i64) -> i64 = { return x + n; };
    std::println("(apply(addn, 39))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42\n"});
}

// 捕获 f64 / bool / string 句柄（后两者都是 4 字节标量语义）。
CUPEL_TEST(closure, capture_f64_bool_string) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    k := 2.5;
    ok := true;
    tag := "n=";
    scale := :(x: f64) -> f64 = { return x * k; };
    show := :(x: i64) -> i64 = {
        if !ok { return 0; }
        std::print("(tag)$");
        return x;
    };
    std::println("(scale(1.0))$");
    std::println("(show(7))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.5\nn=7\n"});
}

// 嵌套闭包：内层同时捕获外层 lambda 的参数（b）和外层再捕获的变量（a）。
CUPEL_TEST(closure, nested_capture_of_capture) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := 100;
    outer := :(b: i64) -> i64 = {
        inner := :(c: i64) -> i64 = { return a + b + c; };
        return inner(10);
    };
    std::println("(outer(1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"111\n"});
}

// 捕获是只读快照：写它没有意义（写的是副本），必须明确报错而不是静默。
CUPEL_TEST(closure, capture_write_is_rejected) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := 1;
    f := :(x: i64) -> i64 = { n = x; return n; };
    std::println("(f(5))$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_closure_capture_write));
}

// 容器 / 用户类型不作为捕获形态：明确报错（稳定码 E_SEMA_0210），不静默降级。
CUPEL_TEST(closure, capture_container_is_rejected) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    f := :(x: i64) -> i64 = { return x + v.size(); };
    std::println("(f(5))$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_closure_capture_type));
}

// 带捕获的闭包不能当 sort 比较器（比较器在 lower 里是直接 call，没有环境可设）。
CUPEL_TEST(closure, capturing_comparator_is_rejected) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    nums := std::vector<i64>{ 3, 1 };
    limit := 5;
    nums.sort([](a: i64, b: i64) -> bool = { return a < b && limit > 0; });
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_closure_context));
}

// 捕获一个**函数值**：闭包里调用外层捕获到的函数值（4 字节句柄，从环境读出）。
CUPEL_TEST(closure, capture_function_value) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
main: () -> int = {
    g := dbl;
    f := :(x: i64) -> i64 = { return g(x) + 1; };
    std::println("(f(20))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"41\n"});
}

// §22.1 三本账：闭包环境记在**第三本账** runtime_bytes（运行时内部对象），
// 不是用户图对象（graph_bytes），也不是容器存储（storage_bytes）。
CUPEL_TEST(closure, env_counts_as_runtime_bytes) {
    auto c = driver::compile_text(R"(
import std;
main: () -> int = {
    n := 10;
    f := :(x: i64) -> i64 = { return x + n; };
    std::println("(f(5))$");
    return 0;
}
)",
                                  "<closure-env>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    const auto st = vm->gc_stats();
    // 一条 i32 捕获：记录头 8 字节 + 4 字节载荷（i64/f64 载荷则是 8 字节）。
    CUPEL_CHECK(st.runtime_bytes >= 12u);
    CUPEL_CHECK_EQ(st.graph_bytes, 0u);
}

// 同一模块里混用「普通函数值（表槽）」与「闭包记录」：调用点的标签判定两条分支
// 都要对（非闭包分支多读的 mem[槽号] 必须被 select 丢掉）。
CUPEL_TEST(closure, mixed_plain_and_closure_values) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
apply: (f: (i64) -> i64, x: i64) -> i64 = { return f(x); }
main: () -> int = {
    n := 1;
    f := :(x: i64) -> i64 = { return x + n; };
    g := dbl;
    std::println("(f(1))$ (g(21))$ (apply(f, 9))$ (apply(g, 9))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 42 10 18\n"});
}

// 无捕获 lambda / 普通函数值保持原路径（表槽 + 精确类型匹配），不回归。
CUPEL_TEST(closure, plain_function_values_still_work) {
    auto r = run_source(R"(
import std;
dbl: (x: i64) -> i64 = { return x * 2; }
main: () -> int = {
    f := :(x: i64) -> i64 = { return x + 1; };
    g := dbl;
    std::println("(f(1))$ (g(20))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 40\n"});
}
// FEAT-CONCEPT-004：组合类型谓词 `T is i32 || T is f64`。
CUPEL_TEST(container, concept_combined_predicate) {
    auto r = run_source(R"(
import std;
NumOrBool: concept = T is i32 || T is f64;
f: <T: NumOrBool>(x: T) -> T = { return x; }
main: () -> int = {
    std::println("(f(1))$ (f(2.5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2.5\n"});

    auto bad = run_source(R"(
import std;
NumOrBool: concept = T is i32 || T is f64;
f: <T: NumOrBool>(x: T) -> T = { return x; }
main: () -> int = {
    y := f("s");
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
}
// FEAT-CONCEPT-003：类型谓词 `T is X` 的 concept 求值（i32 通过、f64 拒绝）。
CUPEL_TEST(container, concept_type_predicate) {
    auto ok = run_source(R"(
import std;
OnlyInt: concept = T is i32;
f: <T: OnlyInt>(x: T) -> T = { return x; }
main: () -> int = {
    std::println("(f(1))$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"1\n"});

    auto bad = run_source(R"(
import std;
OnlyInt: concept = T is i32;
f: <T: OnlyInt>(x: T) -> T = { return x; }
main: () -> int = {
    y := f(2.5);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}
// FEAT-CONCEPT-002：concept 注册与求值（常量布尔体）：`<T: Always>` 通过、`<T: Never>` 报错。
CUPEL_TEST(container, concept_constraint_evaluated) {
    auto ok = run_source(R"(
import std;
Always: concept = true;
f: <T: Always>(x: T) -> T = { return x; }
main: () -> int = {
    y := f(1);
    std::println("(y)$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"1\n"});

    auto bad = run_source(R"(
import std;
Never: concept = false;
g: <T: Never>(x: T) -> T = { return x; }
main: () -> int = {
    y := g(1);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_concept_unsatisfied));
}
// FEAT-CONCEPT-001：`C: concept = <常量布尔>;` 定义语法被接受（求值待接）。
CUPEL_TEST(container, concept_definition_syntax) {
    auto r = run_source(R"(
import std;
Always: concept = true;
main: () -> int = { return 0; }
)");
    // 定义本身被接受；带约束的实例化目前仍报「还不能求值」（下一步接常量布尔求值）
    CUPEL_CHECK(r.compiled || r.has_code(ErrCode::sema_type_mismatch));
}
// FEAT-CONCEPT-000：`<T: C>` 约束语法被接受；求值需要类型层表达式，当前明确拒绝。
CUPEL_TEST(container, concept_constraint_syntax_and_guard) {
    auto r = run_source(R"(
import std;
f: <T: Small>(x: T) -> T = { return x; }
main: () -> int = {
    y := f(1);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
}
// FEAT-F4-MIGRATE-003：steal_and_resume 在池空时安全返回 false（不误跑、不崩）。
CUPEL_TEST(container, steal_and_resume_empty_pool) {
    auto c = driver::compile_text(R"(
import std;
main: () -> int = { return 0; }
)", "<resume>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    // 池空：返回 false，且不改变任何状态
    CUPEL_CHECK(!vm->steal_and_resume(interp::RunOptions{}));
    CUPEL_CHECK_EQ(vm->steal_pool_size(), static_cast<std::size_t>(0));
}
// FEAT-F4-MIGRATE-002：跨 worker 待取池的 push/take（裸指针 + 所有权转移，低频路径）。
CUPEL_TEST(container, steal_pool_push_and_take) {
    auto c = driver::compile_text(R"(
import std;
main: () -> int = { return 0; }
)", "<steal>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK_EQ(vm->steal_pool_size(), static_cast<std::size_t>(0));
    CUPEL_CHECK(vm->steal_take() == nullptr);   // 空池
    auto f = interp::Vm::make_fiber();
    auto* raw = f.get();
    vm->steal_push(raw);
    CUPEL_CHECK_EQ(vm->steal_pool_size(), static_cast<std::size_t>(1));
    CUPEL_CHECK(vm->steal_take() == raw);       // 取回同一个执行体
    CUPEL_CHECK_EQ(vm->steal_pool_size(), static_cast<std::size_t>(0));
}
// FEAT-F4-MIGRATE-001：执行体可被摘出再放回（迁移的前提），槽位与运行结果都不受影响。
CUPEL_TEST(container, fiber_can_be_taken_and_adopted) {
    auto c = driver::compile_text(R"(
import std;
worker: (n: i64) = { std::println("worker (n)$"); }
main: () -> int = {
    fiber worker(7);
    return 0;
}
)", "<mig>");
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    // fiber 要到 run() 时才创建（load 之后队列是空的），这里验证接口本身：
    // 越界槽返回 nullptr；adopt 一个新建的空执行体会让槽数 +1（无损搬动的载体）。
    CUPEL_CHECK_EQ(vm->fiber_slots(), static_cast<std::size_t>(0));
    CUPEL_CHECK(vm->take_fiber(0) == nullptr);
    CUPEL_CHECK(vm->take_fiber(9999) == nullptr);
    auto fresh = interp::Vm::make_fiber();
    const auto slot = vm->adopt_fiber(std::move(fresh));
    CUPEL_CHECK_EQ(vm->fiber_slots(), static_cast<std::size_t>(1));
    CUPEL_CHECK_EQ(slot, static_cast<std::uint32_t>(0));
}
// FEAT-F4-OBS-004：通道满时让出并切换执行体——切换数 > 0、阻塞数 0。
CUPEL_TEST(container, context_switches_positive_on_chan_full) {
    auto r = run_source(R"(
import std;
produce: (ch: chan<i64>) = {
    for 0 ..< 3 do (i) { ch <- i; }
}
consume: (ch: chan<i64>) = {
    v1 := <-ch;
    v2 := <-ch;
    v3 := <-ch;
    std::println("(v1)$ (v2)$ (v3)$");
}
main: () -> int = {
    ch := chan<i64>(1);
    fiber produce(ch);
    fiber consume(ch);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0 1 2\n"});
    CUPEL_CHECK(r.context_switches > 0);
}
// FEAT-SPEC-002：特化按 `requires` 条件优先选择——`Box<i32>` 用特化（2）、`Box<f64>` 用主模板（1）。
CUPEL_TEST(container, type_specialization_selected) {
    auto r = run_source(R"(
import std;
Box: <T: type> type = {
    v: T = 0;
    kind: (this) -> i64 = { return 1; }
}
Box: <T: type> type requires T is i32 = {
    w: T = 0;
    kind: (this) -> i64 = { return 2; }
}
main: () -> int = {
    a := Box<i32>();
    b := Box<f64>();
    std::println("(a.kind())$ (b.kind())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 1\n"});
}
// FEAT-SPEC-001：类型声明的 `requires` 条件（特化）语法被接受；同名多声明可共存。
CUPEL_TEST(container, type_specialization_syntax) {
    auto r = run_source(R"(
import std;
Box: <T: type> type = {
    v: T = 0;
}
Box: <T: type> type requires T is i32 = {
    w: T = 0;
}
main: () -> int = { return 0; }
)");
    // 语法接受、同名声明共存（分组与挑选框架已就绪，选择逻辑还在调）
    CUPEL_CHECK(r.compiled);
}
// FEAT-PACK-002：类型包展开 `xs: Ts...` 端到端——按实参个数展开成 N 个具体类型的参数。
CUPEL_TEST(container, type_pack_expands_params) {
    auto r = run_source(R"(
import std;
count: <Ts...: type>(xs: Ts...) -> i64 = { return 0; }
main: () -> int = {
    std::println("(count(1, 2.5, 3))$ (count())$ (count(1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"0 0 0\n"});
}
// FEAT-PACK-001：类型参数包 `Ts...: type` 语法被接受；把包当单个类型用会明确报错（展开未实现）。
CUPEL_TEST(container, type_pack_syntax_and_guard) {
    // 1) 声明但不使用：编译通过
    auto ok = run_source(R"(
import std;
unused: <Ts...: type>(a: i64, b: i64) -> i64 = { return a + b; }
main: () -> int = {
    std::println("(unused(1, 2))$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"3\n"});

    // 2) 把包当单个类型用：必须拒绝（而不是静默当成普通类型参数）
    auto bad = run_source(R"(
import std;
f: <Ts...: type>(x: Ts) -> i64 = { return 1; }
main: () -> int = {
    y := f(1);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_type_mismatch));
}
// FEAT-GEN-005：`-> _` 从**全部 return 表达式**推导返回类型（不再按第一个参数猜）。
CUPEL_TEST(container, deduced_return_from_all_returns) {
    auto r = run_source(R"(
import std;
pick: (a: i64, b: f64, flag: bool) -> _ = {
    if flag { return b; }
    return a;
}
same: (x: i64) -> _ = { return x + 1; }
main: () -> int = {
    std::println("(pick(1, 2.5, true))$ (pick(3, 4.5, false))$ (same(6))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.5 3 7\n"});
}

// FEAT-GEN-005：返回类型无法统一时（i64 与 string）必须报错，而不是静默挑一个。
CUPEL_TEST(container, deduced_return_conflict_is_error) {
    auto r = run_source(R"(
import std;
mix: (flag: bool) -> _ = {
    if flag { return 1; }
    return "x";
}
main: () -> int = {
    y := mix(true);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
}
// FEAT-STD-144：`std::to_f64(s)` 字符串解析（小数/负号/科学计数法）。
CUPEL_TEST(container, to_f64_builtin) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::to_f64("2.5");
    b := std::to_f64("-1.25");
    c := std::to_f64("1e3");
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.5 -1.25 1000\n"});
}
// FEAT-STD-143：`std::to_i64(s)` 字符串解析（正负号）。
CUPEL_TEST(container, to_i64_builtin) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := std::to_i64("123");
    m := std::to_i64("-45");
    std::println("n=(n)$ m=(m)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=123 m=-45\n"});
}
// FEAT-STD-142：std::println 的 `{:spec}` 还支持宽度/对齐（str_pad）。
CUPEL_TEST(container, println_width_align) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::println("pad=[{:5d}] left=[{:<5d}] right=[{:>5d}] center=[{:^5d}]", 42, 42, 42, 42);
    std::println("hexpad=[{:5x}]", 255);
    std::println("fpad=[{:8.2f}]", 2.5);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"pad=[   42] left=[42   ] right=[   42] center=[ 42  ]\nhexpad=[   ff]\nfpad=[    2.50]\n"});
}
// FEAT-STD-141：std::println/std::print 的 `{:spec}` 占位（进制与浮点精度）。
CUPEL_TEST(container, println_format_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::println("hex={:x} bin={:b} oct={:o}", 255, 255, 255);
    std::println("fixed={:.2f} plain={}", 2.5, 7);
    std::println("esc={{}} and {}", 1);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hex=ff bin=11111111 oct=377\nfixed=2.50 plain=7\nesc={} and 1\n"});
}
// FEAT-STD-140：std::format 的整数进制（{:x}/{:b}/{:o}）与宽度/对齐（{:5d}）。
CUPEL_TEST(container, format_int_bases_and_width) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::format("{:x}", 255);
    b := std::format("{:b}", 255);
    c := std::format("{:o}", 255);
    d := std::format("{:5d}", 42);
    std::println("hex=(a)$ bin=(b)$ oct=(c)$ pad=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"hex=ff bin=11111111 oct=377 pad=   42\n"});
}
// FEAT-STR-INTERP-004：插值表达式里可以内嵌字符串字面量（按普通字符串规则用 \" 转义）。
CUPEL_TEST(container, interp_nested_string_escaped) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m := std::map<std::string, i64>();
    m["a"] = 1;
    std::println("has=(m.contains(\"a\"))$ a=(m[\"a\"])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"has=true a=1\n"});
}
// FEAT-VAR-001：变长参数 `xs...: T`（函数内是 vector<T>，调用点收集实参，支持空变长）。
CUPEL_TEST(container, variadic_params) {
    auto r = run_source(R"(
import std;
sum: (xs...: i64) -> i64 = {
    s: i64 = 0;
    for xs do (x) { s += x; }
    return s;
}
join: (names...: std::string) -> std::string = {
    acc := "";
    for names do (n) { acc = acc + n; }
    return acc;
}
main: () -> int = {
    std::println("sum=(sum(1, 2, 3))$ sum0=(sum())$");
    g := join("a", "b", "c");
    std::println("join=(g)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sum=6 sum0=0\njoin=abc\n"});
}
// FEAT-STD-139：`std::min` / `std::max` / `std::abs`（整数走 select，浮点走 f64.min/max/abs）。
CUPEL_TEST(container, min_max_abs_builtins) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::min(3, 5);
    b := std::max(3, 5);
    c := std::abs(-7);
    d := std::min(2.5, 1.5);
    e := std::max(2.5, 1.5);
    f := std::abs(-2.5);
    std::println("(a)$ (b)$ (c)$ (d)$ (e)$ (f)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 5 7 1.5 2.5 2.5\n"});
}
// FEAT-STD-138：`std::to_string(x)`（整数/浮点/布尔/字符串）。
CUPEL_TEST(container, to_string_builtin) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::to_string(42);
    b := std::to_string(2.5);
    c := std::to_string(true);
    d := std::to_string("hi");
    std::println("a=(a)$ b=(b)$ c=(c)$ d=(d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=42 b=2.5 c=true d=hi\n"});
}
// FEAT-VIRT-001：`final this` 等价于 override（final override）；`virtual this` 接受语法。
CUPEL_TEST(container, final_this_is_override) {
    auto r = run_source(R"(
import std;
Shape: @interface type = { area: (this) -> i64; }
Square: type = {
    this: Shape = ();
    s: i64 = 5;
    area: (final this) -> i64 = { return s * s; }
}
main: () -> int = {
    p: std::unique_ptr<Shape> = std::make_unique<Square>();
    std::println("(p->area())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"25\n"});
}
// FEAT-REQ-001：`requires <条件>` 编译期约束（true 通过、false 拒绝、整数比较可求值）。
CUPEL_TEST(container, requires_constraint) {
    auto ok = run_source(R"(
import std;
f: (x: i64) -> i64 requires 2 >= 1 = { return x + 1; }
main: () -> int = {
    std::println("(f(1))$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"2\n"});

    auto bad = run_source(R"(
import std;
g: () -> int requires false = { return 1; }
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::sema_type_mismatch));
}
// FEAT-NS-001：限定名声明 `n::f: ...` / `n::k: ... == v`（模块级，按整名登记）
CUPEL_TEST(container, namespace_qualified_decl) {
    auto r = run_source(R"(
import std;
n::f: () -> int = { return 1; }
n::k: i64 == 42;
main: () -> int = {
    std::println("(n::f())$ (n::k)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 42\n"});
}
// FEAT-NS-002：`n: namespace = { ... }` 块（成员名加前缀，不做作用域嵌套）
CUPEL_TEST(container, namespace_block) {
    auto r = run_source(R"(
import std;
n: namespace = {
    double_it: (x: i64) -> i64 = { return x * 2; }
    k: i64 == 7;
}
main: () -> int = {
    std::println("(n::double_it(21))$ (n::k)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 7\n"});
}
// FEAT-INSPECT-003：inspect 的运行时向下判断（unique_ptr<@interface> + 派生类）。
CUPEL_TEST(container, inspect_runtime_type_pattern) {
    auto r = run_source(R"(
import std;
Shape: @interface type = {
    area: (this) -> i64;
}
Circle: type = {
    this: Shape = ();
    r: i64 = 0;
    area: (override this) -> i64 = { return r * r; }
}
Square: type = {
    this: Shape = ();
    s: i64 = 0;
    area: (override this) -> i64 = { return s * s; }
}
main: () -> int = {
    p: std::unique_ptr<Shape> = std::make_unique<Circle>();
    inspect (p) {
        is Circle => { std::println("Circle"); }
        is _ => { std::println("other"); }
    }
    q: std::unique_ptr<Shape> = std::make_unique<Square>();
    inspect (q) {
        is Circle => { std::println("Circle"); }
        is Square => { std::println("Square"); }
        is _ => { std::println("other"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"Circle\nSquare\n"});
}
// FEAT-INSPECT-002：inspect 的 `is 类型` 模式（编译期静态判定；不匹配的分支整支跳过）。
CUPEL_TEST(container, inspect_type_pattern) {
    auto r = run_source(R"(
import std;
Box: type = { v: i64 = 0; }
main: () -> int = {
    b := Box();
    inspect (b) {
        is Box => { std::println("is Box"); }
        is _ => { std::println("other"); }
    }
    x: i64 = 1;
    inspect (x) {
        is std::string => { std::println("string"); }
        is i64 => { std::println("i64"); }
        is _ => { std::println("fallback"); }
    }
    y := 1;
    inspect (y) {
        is i64 => { std::println("i64"); }
        is _ => { std::println("not-i64"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"is Box\ni64\nnot-i64\n"});
}
// FEAT-INSPECT-001：inspect 模式匹配（字面量 + is _，按书写顺序取第一个匹配）。
CUPEL_TEST(container, inspect_pattern_match) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    x := 2;
    inspect (x) {
        is 1 => { std::println("one"); }
        is 2 => { std::println("two"); }
        is _ => { std::println("other"); }
    }
    s := "b";
    inspect (s) {
        is "a" => { std::println("A"); }
        is "b" => { std::println("B"); }
        is _ => { std::println("?"); }
    }
    y := 9;
    inspect (y) {
        is 1 => { std::println("one"); }
        is _ => { std::println("fallback"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"two\nB\nfallback\n"});
}
// FEAT-ALIAS-002：对象别名 `name : type == value`（模块级常量；浮点全局初值也要正确）。
CUPEL_TEST(container, object_alias_constant) {
    auto r = run_source(R"(
import std;
pi: f64 == 3.14159;
limit: i64 == 100;
main: () -> int = {
    std::println("pi=(pi:.5f)$ limit=(limit)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"pi=3.14159 limit=100\n"});

    // 常量不可赋值
    auto bad = run_source(R"(
import std;
limit: i64 == 100;
main: () -> int = {
    limit = 5;
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::syn_bad_assignment_target));
}
// FEAT-ALIAS-001：类型别名 `name : type == Target;`（内建/用户类型/别名链）。
CUPEL_TEST(container, type_alias) {
    auto r = run_source(R"(
import std;
MyInt : type == i64;
Box: type = { v: i64 = 0; }
BoxAlias : type == Box;
BoxAlias2 : type == BoxAlias;
main: () -> int = {
    x: MyInt = 5;
    y := x + 2;
    b: BoxAlias2 = Box();
    b.v = 9;
    std::println("x=(x)$ y=(y)$ v=(b.v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"x=5 y=7 v=9\n"});
}
// FEAT-UFCS-002：`x.f(a)` 成员未命中时回退自由函数 `f(x, a)`（§2.4 UFCS）。
CUPEL_TEST(container, ufcs_fallback) {
    auto r = run_source(R"(
import std;
Box: type = { v: i64 = 0; }
size_of: (b: Box) -> i64 = { return b.v; }
scaled: (b: Box, k: i64) -> i64 = { return b.v * k; }
main: () -> int = {
    b := Box();
    b.v = 7;
    a := b.size_of();
    c := b.scaled(3);
    std::println("a=(a)$ c=(c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=7 c=21\n"});
}
// FEAT-UFCS-001：`x..f()` 仅成员调用（与 `x.f()` 同义；自由函数回退尚未实现）。
CUPEL_TEST(container, only_member_call_syntax) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s := "abcd";
    a := s..size();
    b := s.size();
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=4 b=4\n"});
}

// FEAT-STD-145：`std::map<f64, V>` 的键按格式化文本区分（1.5 与 2.5 不再塌成一个键）。
// 旧实现把 f64 当 i32 句柄走，两个键的低 32 位都是 0 → 静默互相覆盖。
CUPEL_TEST(container, map_f64_keys_are_distinct) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m: std::map<f64, i64> = {};
    m[1.5] = 7;
    m[2.5] = 9;
    std::println("(m[1.5])$ (m[2.5])$ (m.contains(1.5))$ (m.contains(3.5))$ (m.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 9 true false 2"} + static_cast<char>(10));
}

// FEAT-STD-146：`std::map<bool, V>` 的 true/false 是两个不同的键（旧实现同样塌成一个）。
CUPEL_TEST(container, map_bool_keys_are_distinct) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    b: std::map<bool, i64> = {};
    b[true] = 1;
    b[false] = 2;
    std::println("(b[true])$ (b[false])$ (b.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2 2"} + static_cast<char>(10));
}

// FEAT-CONCEPT-005：`sizeof(T)` 尺寸谓词驱动泛型约束选择（i32 走 Small、i64 走 Big）。
CUPEL_TEST(container, concept_sizeof_param) {
    auto r = run_source(R"(
import std;

Small: concept = sizeof(T) == 4;
Big: concept = sizeof(T) == 8;

f: <T: Small> (x: T) -> i64 = { return 1; }
g: <T: Big> (x: T) -> i64 = { return 2; }

main: () -> int = {
    a: i32 = 5;
    b: i64 = 7;
    std::println("(f(a))$ (g(b))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2"} + static_cast<char>(10));
}

// FEAT-CONCEPT-006：`sizeof(<具体标量类型>)` 常量谓词——`sizeof(i32) == 4` 成立，
// `sizeof(i32) == 8` 不成立（约束不满足时报错，而不是静默放过）。
CUPEL_TEST(container, concept_sizeof_concrete) {
    auto ok = run_source(R"(
import std;
Fixed: concept = sizeof(i32) == 4;
f: <T: Fixed> (x: T) -> i64 = { return 1; }
main: () -> int = { a: i32 = 1; std::println("(f(a))$"); return 0; }
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    CUPEL_CHECK_EQ(ok.output, std::string{"1"} + static_cast<char>(10));

    auto bad = run_source(R"(
import std;
Wrong: concept = sizeof(i32) == 8;
f: <T: Wrong> (x: T) -> i64 = { return 1; }
main: () -> int = { a: i32 = 1; std::println("(f(a))$"); return 0; }
)");
    CUPEL_CHECK(!bad.compiled);
}

// FEAT-STD-147：`std::set<f64>` 的元素按位型存（i64.reinterpret_f64），1.5/1.6 不再被
// 数值截断成同一个元素（旧实现插 1.5/1.6/2.5 后 size=2，是静默错误）。
CUPEL_TEST(container, set_f64_elements_are_distinct) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s: std::set<f64> = {};
    s.insert(1.5);
    s.insert(1.6);
    s.insert(2.5);
    std::println("(s.size())$ (s.contains(1.5))$ (s.contains(1.6))$ (s.contains(1.7))$");
    s.erase(1.6);
    std::println("(s.size())$ (s.contains(1.6))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"3 true true false"} + nl + "2 false" + nl);
}

// FEAT-STD-148：`for s do (v)` 支持 `std::set<f64>`（元素以位型存放，迭代时还原为 f64，按值排序）。
CUPEL_TEST(container, set_f64_iteration) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s: std::set<f64> = {};
    s.insert(2.5);
    s.insert(1.5);
    s.insert(1.6);
    for s do (v) { std::println("(v:.1f)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"1.5"} + nl + "1.6" + nl + "2.5" + nl);
}

// FEAT-STD-149：`std::optional<f64>`——声明/赋值/emplace/value/value_or 全链路按位型存取。
// 旧实现把 f64 装箱时数值 coerce 到 i64（1.75→1），value_or 也在 i64 通道上截断。
CUPEL_TEST(container, optional_f64_end_to_end) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    o: std::optional<f64> = {};
    std::println("(o.has_value())$ (o.value_or(9.25))$");
    o = 1.75;
    std::println("(o.value())$ (o.has_value())$");
    q: std::optional<f64> = 2.5;
    std::println("(q.value())$");
    q.emplace(3.75);
    std::println("(q.value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"false 9.25"} + nl + "1.75 true" + nl + "2.5" + nl +
                                 "3.75" + nl);
}

// 通用载荷通路（2026-11-27）：`std::optional<T>` 的声明/赋值/emplace/return 与
// value()/value_or() 对**所有标量**按元素真实宽度/位型存取箱内 +8 载荷
// （箱子布局 [flag @0][payload @8]，句柄 0 = 空）。
// 旧缺陷：只有 i64/f64/string 三条装箱通路，其余 `optional<T> = v` 根本不装箱
// （裸值被当箱句柄解引用）：`optional<i32>` 的 value() 读到线性内存垃圾、
// u32 大值直接越界；`optional<f32>` 的 1.5 被数值截断成 1.0。
CUPEL_TEST(container, optional_scalar_payload_generic) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a: std::optional<i32> = 42;
    std::println("(a.value())$ (a.has_value())$ (a.value_or(-1))$");
    b: std::optional<i32> = ();
    std::println("(b.has_value())$ (b.value_or(-1))$");
    c: std::optional<f32> = 1.5;
    std::println("(c.value():.2f)$ (c.has_value())$ (c.value_or(9.5):.2f)$");
    d: std::optional<f32> = ();
    std::println("(d.has_value())$ (d.value_or(9.5):.2f)$");
    e: std::optional<bool> = true;
    std::println("(e.value())$ (e.has_value())$ (e.value_or(false))$");
    f: std::optional<bool> = ();
    std::println("(f.has_value())$ (f.value_or(false))$");
    g: std::optional<i32> = ();
    g.emplace(-7);
    std::println("(g.value())$ (g.has_value())$");
    h: std::optional<f32> = ();
    h.emplace(3.25);
    std::println("(h.value():.2f)$");
    i: std::optional<i32> = ();
    i = -3;
    std::println("(i.value())$ (i.has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 true 42\nfalse -1\n1.50 true 1.50\nfalse 9.50\n"
                                         "true true true\nfalse false\n-7 true\n3.25\n-3 true\n"});
}

// 同一个通用通路也覆盖"返回 optional<T> 的函数"：`return 标量` 在 return 处装箱，
// 调用方拿到的是箱句柄（旧实现直接把裸值当 optional 返回）。
CUPEL_TEST(container, optional_scalar_return_value) {
    auto r = run_source(R"(
import std;
pick: (x: i32) -> std::optional<i32> = { return x; }
main: () -> int = {
    a := pick(5);
    b := pick(0);
    std::println("(a.value())$ (a.has_value())$ (b.value())$");
    std::println("(a.value_or(-1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 true 0\n5\n"});
}
// FEAT-STD-150：`for m do (kv)` 支持 `map<f64, V>`：键按文本存表，迭代时解析回 f64
// 并写进 pair 快照的 8 字节字段（按文本顺序迭代）。
CUPEL_TEST(container, map_f64_iteration) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m: std::map<f64, i64> = {};
    m[2.5] = 9;
    m[1.5] = 7;
    for m do (kv) { std::println("(kv.first:.1f)$:(kv.second)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"1.5:7"} + nl + "2.5:9" + nl);
}

// FEAT-COPY-012：嵌套容器的边界——标量嵌套（`vector<vector<i64>>`）可整体深拷贝；
// 最内层是**带析构责任的用户类型**时在**构造处**就报错（不是静默位拷贝）。
// 这条把 §22.11 的"未实现"变成"明确拒绝"，同时锁住上面的标量路径。
CUPEL_TEST(container, nested_container_scalar_copy_and_user_reject) {
    auto ok = run_source(R"(
import std;
main: () -> int = {
    a: std::vector<i64> = {};
    a.push_back(1);
    b: std::vector<std::vector<i64>> = {};
    b.push_back(a);
    cp := b;
    std::println("(cp.size())$ (cp[0].size())$ (cp[0][0])$");
    return 0;
}
)");
    CUPEL_CHECK(ok.compiled);
    CUPEL_CHECK(ok.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(ok.output, std::string{"1 1 1"} + nl);

    auto bad = run_source(R"(
import std;
Box: type = {
    id: i64 = 0;
    operator=: (out this, that) = { id = that.id; }
}
main: () -> int = {
    inner: std::vector<Box> = {};
    b := Box();
    inner.push_back(b);
    outer: std::vector<std::vector<Box>> = {};
    outer.push_back(inner);
    return 0;
}
)");
    CUPEL_CHECK(!bad.compiled);
    CUPEL_CHECK(bad.has_code(ErrCode::low_unsupported));
}

// FEAT-STD-151：`map<f64,V>.keys()` 返回真正的 f64 值（文本解析回 double 位型），
// 旧实现交回字符串句柄，被当 f64 读成 0.0（静默错误）。
CUPEL_TEST(container, map_f64_keys_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m: std::map<f64, i64> = {};
    m[1.5] = 7;
    m[2.5] = 9;
    ks := m.keys();
    vs := m.values();
    std::println("(ks[0]:.1f)$ (ks[1]:.1f)$ (vs[0])$ (vs[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"1.5 2.5 7 9"} + nl);
}

// FEAT-STD-152：`vector<f64>.index_of/contains` 按位型比较（旧实现把查找值数值截断成 i64，
// 2.5 变 2，与元素位型永不相等：index_of 恒 -1、contains 恒 false）。
CUPEL_TEST(container, vector_f64_index_of_and_contains) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v: std::vector<f64> = {};
    v.push_back(1.5);
    v.push_back(2.5);
    std::println("(v.index_of(2.5))$ (v.contains(1.5))$ (v.index_of(3.5))$ (v.contains(3.5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"1 true -1 false"} + nl);
}

// FEAT-STD-153：插值作为**值**时支持 f64 段（`s := "v=(x)$"`）。
// 旧实现只允许字符串/整数段，浮点直接报 E_LOW_0300。
CUPEL_TEST(container, interp_value_supports_f64) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    x: f64 = 1.5;
    s := "v=(x)$ ok";
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"v=1.5 ok"} + nl);
}

// FEAT-STD-154：值上下文插值说明符 `s := "x=(v:.2f)$"`（浮点按精度生成文本）。
CUPEL_TEST(container, interp_value_supports_float_spec) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v: f64 = 1.5;
    t := "x=(v:.2f)$";
    std::println("(t)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"x=1.50"} + nl);
}

// FEAT-STD-155：`map<bool,V>.keys()` 返回真正的布尔快照（旧实现走字符串句柄档，
// 被当 bool 读出来两个都是 true）。
CUPEL_TEST(container, map_bool_keys_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    b: std::map<bool, i64> = {};
    b[true] = 1;
    b[false] = 2;
    ks := b.keys();
    std::println("(ks.size())$ (ks[0])$ (ks[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"2 false true"} + nl);
}

// FEAT-STD-156：`for m do (kv)` 支持 `map<bool, V>`（键以 "0"/"1" 文本存表，
// 迭代时解析回收窄成 1 字节布尔字段；按文本序 false → true）。
CUPEL_TEST(container, map_bool_iteration) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    b: std::map<bool, i64> = {};
    b[true] = 1;
    b[false] = 2;
    for b do (kv) { std::println("(kv.first)$:(kv.second)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"false:2"} + nl + "true:1" + nl);
}

// FEAT-STD-157：`set<f64>.values()` 的元素类型跟随集合元素（vector<f64>）。
// 旧实现恒返回 vector<i64>，用户拿到的是 1.5 的 IEEE 位型（4609434218613702656）。
CUPEL_TEST(container, set_f64_values_snapshot) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s: std::set<f64> = {};
    s.insert(1.5);
    s.insert(2.5);
    vs := s.values();
    std::println("(vs.size())$ (vs[0]:.1f)$ (vs[1]:.1f)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"2 1.5 2.5"} + nl);
}

// FEAT-STD-158：格式说明符的零填充 `{:08}` / `{:08x}` / `{:>06}` / `{:<06}`。
// 旧实现只按空格填充（`{:08}` 打出 "       7"），与 C++/cpp2 语义不符。
CUPEL_TEST(container, format_zero_padding) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::println("[{:08x}] [{:>06}] [{:<06}] [{:08}]", 255, 7, 7, 7);
    t := std::format("[{:08}] [{:08x}]", 7, 255);
    std::println("(t)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"[000000ff] [000007] [700000] [00000007]"} + nl +
                                 "[00000007] [000000ff]" + nl);
}

// FEAT-STD-159：`for s do (v)` 支持 `std::set<bool>`（集合按 8 字节存 0/1，
// 迭代时收窄回 i32 布尔槽；按文本序 false → true）。
CUPEL_TEST(container, set_bool_iteration) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    s: std::set<bool> = {};
    s.insert(true);
    s.insert(false);
    std::println("(s.size())$ (s.contains(true))$");
    for s do (v) { std::println("(v)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"2 true"} + nl + "false" + nl + "true" + nl);
}

// FEAT-STD-160：插值表达式里可以出现字符串字面量（`"[(m["a"])$]"`）。
// 旧词法器扫到内层引号就结束外层字符串，表达式被截成 `m[`，直接语法错误。
CUPEL_TEST(container, interp_allows_nested_string_literal) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    m: std::map<std::string, std::string> = {};
    m["a"] = "x";
    s := "v=[(m["a"])$]";
    std::println("(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK_EQ(r.output, std::string{"v=[x]"} + nl);
}

// ===========================================================================
// §8：vector 的其余常用算法（自由函数形态 `std::xxx(v, ...)`）
// 容器算法的**容器**是第一个实参；成员形态（v.sort()/v.reverse()/v.fill()）保持不变。
// ===========================================================================

// std::sort(v) / std::sort(v, cmp)：自由函数形态，与 v.sort(...) 同一条降级路径。
// 边界：空容器直接跳过（不越界读）。f64 元素走 f64 换位暂存。
CUPEL_TEST(container, algo_sort_free_function) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := std::vector<i64>{ 5, 3, 9, 1 };
    std::sort(a);
    b := std::vector<f64>{ 2.5, 1.5, 3.5 };
    std::sort(b);
    c := std::vector<i64>{};
    std::sort(c);
    std::println("(a[0])$ (a[1])$ (a[2])$ (a[3])$");
    std::println("(b[0]:.1f)$ (b[1]:.1f)$ (b[2]:.1f)$");
    std::println("(c.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"1 3 5 9\n1.5 2.5 3.5\n0\n"});
}

// std::stable_sort(v[, cmp])：只在**严格逆序**时换位，相等元素保持原相对次序。
// 用"按奇偶分组"的比较器把稳定性变成可观测的：偶 2/4 与奇 1/3/5 各自保持原序。
// 不稳定冒泡（等价于 `!cmp(a,b)` 换位）会给出 4 2 5 3 1 之类的乱序。
CUPEL_TEST(container, algo_stable_sort_is_stable) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 3, 5, 2, 4 };
    std::stable_sort(v, [](a: i64, b: i64) -> bool = { return a % 2 < b % 2; });
    std::println("(v[0])$ (v[1])$ (v[2])$ (v[3])$ (v[4])$");
    w := std::vector<std::string>();
    w.push_back("b");
    w.push_back("a");
    w.push_back("c");
    std::stable_sort(w);
    std::println("(w[0])$ (w[1])$ (w[2])$");
    e := std::vector<i64>{};
    std::stable_sort(e);
    std::println("(e.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 4 1 3 5\na b c\n0\n"});
}

// std::reverse(v)：原地按元素宽度交换；空容器不做事。
CUPEL_TEST(container, algo_reverse_free_function) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3 };
    std::reverse(v);
    f := std::vector<f64>{ 1.5, 2.5 };
    std::reverse(f);
    e := std::vector<i64>{};
    std::reverse(e);
    std::println("(v[0])$ (v[2])$ (f[0]:.1f)$ (e.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 1 2.5 0\n"});
}

// std::unique(v) -> i64：**相邻**去重（保留每段第一个），返回新长度并截短 len。
// 边界：不排序时不相邻的重复不会被合并（1 ... 1 仍是两个）；空容器返回 0。
CUPEL_TEST(container, algo_unique_adjacent_dedup) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 1, 2, 2, 2, 3, 1 };
    n := std::unique(v);
    s := std::vector<std::string>();
    s.push_back("a");
    s.push_back("a");
    s.push_back("b");
    s.push_back("b");
    s.push_back("a");
    m := std::unique(s);
    e := std::vector<i64>{};
    z := std::unique(e);
    std::println("(n)$ (v.size())$ (v[0])$ (v[1])$ (v[2])$ (v[3])$");
    std::println("(m)$ (s[0])$ (s[1])$ (s[2])$");
    std::println("(z)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4 4 1 2 3 1\n3 a b a\n0\n"});
}

// std::fill(v, value)：全区间写入；f64 值按位型写（1.5 不会塌成 1）。
CUPEL_TEST(container, algo_fill_free_function) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3 };
    std::fill(v, 7);
    f := std::vector<f64>{ 1.0, 2.0 };
    std::fill(f, 2.5);
    e := std::vector<i64>{};
    std::fill(e, 9);
    std::println("(v[0])$ (v[2])$ (f[0]:.1f)$ (f[1]:.1f)$ (e.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 7 2.5 2.5 0\n"});
}

// std::find(v, value) -> optional<i64>：命中给**下标**，未命中/空容器给空 optional。
// i64 / f64 / string 三种元素都按"值"比较（f64 是数值相等，不是位型相等）。
CUPEL_TEST(container, algo_find_index) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 10, 20, 30 };
    a := std::find(v, 20);
    b := std::find(v, 99);
    e := std::vector<i64>{};
    c := std::find(e, 1);
    f := std::vector<f64>{ 1.5, 2.5 };
    d := std::find(f, 2.5);
    s := std::vector<std::string>();
    s.push_back("x");
    s.push_back("y");
    g := std::find(s, "y");
    std::println("(a.has_value())$ (a.value_or(-1))$ (b.has_value())$ (b.value_or(-1))$");
    std::println("(c.has_value())$ (d.value_or(-1))$ (g.value_or(-1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true 1 false -1\nfalse 1 1\n"});
}

// std::count(v, value) -> i64：与 std::find 同一套比较语义；空容器为 0。
CUPEL_TEST(container, algo_count) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 7, 7, 1, 7 };
    a := std::count(v, 7);
    b := std::count(v, 5);
    e := std::vector<i64>{};
    c := std::count(e, 0);
    f := std::vector<f64>{ 1.5, 1.5, 2.5 };
    d := std::count(f, 1.5);
    std::println("(a)$ (b)$ (c)$ (d)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3 0 0 2\n"});
}

// std::sum(v) -> T：结果类型跟随元素类型（i64 -> i64、f64 -> f64）；空容器为 0。
CUPEL_TEST(container, algo_sum) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3, 4 };
    a := std::sum(v);
    f := std::vector<f64>{ 1.5, 2.5 };
    b := std::sum(f);
    e := std::vector<i64>{};
    c := std::sum(e);
    std::println("(a)$ (b:.1f)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 4.0 0\n"});
}

// std::min_element / std::max_element -> optional<T>：空容器给空 optional；
// 相同元素取**先出现**的那个（严格比较，相等不替换）。字符串按字典序。
CUPEL_TEST(container, algo_min_max_element) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 3, 1, 4, 1, 5 };
    a := std::min_element(v);
    b := std::max_element(v);
    f := std::vector<f64>{ 2.5, -1.5, 3.5 };
    c := std::min_element(f);
    d := std::max_element(f);
    e := std::vector<i64>{};
    g := std::min_element(e);
    s := std::vector<std::string>();
    s.push_back("pear");
    s.push_back("apple");
    s.push_back("z");
    h := std::max_element(s);
    c1 := c.value_or(0.0);
    d1 := d.value_or(0.0);
    std::println("(a.value_or(-1))$ (b.value_or(-1))$ (c1:.1f)$ (d1:.1f)$");
    std::println("(g.has_value())$ (h.value_or("?"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 5 -1.5 3.5\nfalse z\n"});
}

// std::min_element / std::max_element 的元素类型放开到所有标量（2026-11-27）：
// 运行时把元素**位型**写进 optional 箱的 +8 载荷格，value()/value_or() 按元素
// 真实宽度读回（旧实现只认 i64/f64/string，i32/f32/bool 在 sema 被显式拒绝）。
// 空容器仍然是空 optional（has_value=false、value_or 给默认值）。
CUPEL_TEST(container, algo_min_max_element_scalar_elems) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i32>{ 3, 1, 4, 1, 5 };
    a := std::min_element(v);
    b := std::max_element(v);
    f := std::vector<f32>{ 2.5, -1.5, 3.5 };
    c := std::min_element(f);
    d := std::max_element(f);
    bv := std::vector<bool>{ true, false };
    e := std::min_element(bv);
    g := std::max_element(bv);
    em := std::vector<i32>{};
    h := std::min_element(em);
    i := std::max_element(em);
    std::println("(a.value())$ (b.value())$ (a.value_or(-1))$ (b.value_or(-1))$");
    std::println("(c.value():.2f)$ (d.value():.2f)$ (c.value_or(0.0):.2f)$");
    std::println("(e.value())$ (g.value())$");
    std::println("(h.has_value())$ (h.value_or(-7))$ (i.has_value())$ (i.value_or(-7))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 5 1 5\n-1.50 3.50 -1.50\nfalse true\n"
                                         "false -7 false -7\n"});
}

// std::take(v, n) / std::skip(v, n) -> std::vector<T>：**新 vector 的拷贝**
// （新缓冲 + 帧内 12 字节头），不是零拷贝视图。n 钳位：负数当 0、超长当 len。
// 拷贝语义：改结果不影响源容器。
CUPEL_TEST(container, algo_take_skip) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 10, 20, 30, 40 };
    a := std::take(v, 2);
    b := std::take(v, 99);
    c := std::take(v, -1);
    d := std::take(v, 0);
    e := std::skip(v, 1);
    f := std::skip(v, 99);
    g := std::skip(v, -1);
    a[0] = 999;
    fv := std::vector<f64>{ 1.5, 2.5, 3.5 };
    h := std::skip(fv, 1);
    sv := std::vector<std::string>();
    sv.push_back("a");
    sv.push_back("b");
    sv.push_back("c");
    t := std::take(sv, 2);
    std::println("(a.size())$ (a[1])$ (v[0])$");
    std::println("(b.size())$ (c.size())$ (d.size())$");
    std::println("(e.size())$ (e[0])$ (e[2])$ (f.size())$ (g.size())$ (g[0])$");
    std::println("(h.size())$ (h[0]:.1f)$ (t.size())$ (t[1])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"2 20 10\n4 0 0\n3 20 40 0 4 10\n2 2.5 2 b\n"});
}

// std::for_each(v, f)：f 是**无捕获** lambda 或函数名，按 (T) -> void 直接调用。
// 覆盖 i64/f64/string 元素与空容器（空容器一次都不调）。
CUPEL_TEST(container, algo_for_each) {
    auto r = run_source(R"(
import std;
show: (x: i64) -> void = { std::println("i=(x)$"); }
main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3 };
    std::for_each(v, show);
    e := std::vector<i64>{};
    std::for_each(e, show);
    fs := std::vector<f64>{ 1.5 };
    std::for_each(fs, [](x: f64) -> void = { std::println("f=(x:.1f)$"); });
    ss := std::vector<std::string>();
    ss.push_back("a");
    ss.push_back("b");
    std::for_each(ss, [](s: std::string) -> void = { std::println("s=(s)$"); });
    std::println("done");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i=1\ni=2\ni=3\nf=1.5\ns=a\ns=b\ndone\n"});
}

// std::for_each 的函数必须是"无捕获 + (T) -> void"：
// 带捕获的闭包走不了直接调用（跨宿主边界的闭包环境尚未支持），签名不对也要拒绝。
CUPEL_TEST(container, algo_for_each_rejects_bad_function) {
    auto cap = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    y := 3;
    std::for_each(v, [](x: i64) -> void = { std::println("(x)$ (y)$"); });
    return 0;
}
)");
    CUPEL_CHECK(!cap.compiled);
    CUPEL_CHECK(cap.has_code(ErrCode::sema_closure_context));

    auto sig = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    std::for_each(v, [](x: i64) -> i64 = { return x; });
    return 0;
}
)");
    CUPEL_CHECK(!sig.compiled);
    CUPEL_CHECK(sig.has_code(ErrCode::sema_type_mismatch));
}

// std::min_element / std::max_element 的结果是 optional<T>：标量（i8..u64 / bool /
// char / f32 / f64）与 std::string 都有通用载荷通路，**没有** ABI 元素编码的类型
// （用户类型本体、嵌套容器、unique_ptr）仍然必须**编译期**拒绝，
// 而不是给一个越界读出来的垃圾值。
CUPEL_TEST(container, algo_min_max_element_rejects_unsupported_elem) {
    auto r = run_source(R"(
import std;
Box: type = {
    id: i64 = 0;
    operator=: (out this, that) = { id = that.id; }
}
main: () -> int = {
    v := std::vector<Box>{};
    b := Box();
    b.id = 1;
    v.push_back(b);
    m := std::min_element(v);
    std::println("(m.has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}
// std::find / std::count 的值实参必须能赋给元素类型：`std::find(v_i64, "x")` 在编译期
// 拒绝（否则字符串句柄会被当整数比较，静默给出错误下标）。
CUPEL_TEST(container, algo_find_rejects_value_type_mismatch) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    a := std::find(v, "x");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 缺口一（2026-11-27）：裸标量传给 `optional<T>` 形参必须在**调用点装箱**。
// 旧实现只做 `lower_expr(arg, i32)`，把 7 当箱句柄传进去，被调用方
// `has_value()` 读到 0（空箱）。装箱走与局部声明 / return 同源的
// `emit_optional_store`（按 T 的真实宽度/位型写 +8 载荷），不是 i64 专属补丁：
// 这里同时覆盖 i32，并覆盖自由函数 / 成员方法 / 契约表达式（pre 里的
// `has_value()`）三条调用路径——它们都走同一个 `lower_value_as`。
CUPEL_TEST(container, optional_bare_scalar_argument) {
    auto r = run_source(R"(
import std;

show64: (o: std::optional<i64>) pre(o.has_value()) -> void = {
    std::println("i64 (o.has_value())$ (o.value())$ (o.value_or(-1))$");
}

show32: (o: std::optional<i32>) -> void = {
    std::println("i32 (o.has_value())$ (o.value())$");
}

Holder: type = {
    tag: i64 = 0;
    mark: (this, o: std::optional<i64>) -> void = {
        std::println("method (o.has_value())$ (o.value())$");
    }
}

main: () -> int = {
    show64(7);
    show64(0);
    show32(42);
    show32(-5);
    h := Holder();
    h.mark(11);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i64 true 7 7\ni64 true 0 0\ni32 true 42\n"
                                         "i32 true -5\nmethod true 11\n"});
}

// 缺口一的另一面：`()` 与现成空箱传给 `optional<T>` 形参时**不装箱**，
// 句柄 0 = 空（不能把 0 当载荷再包一层）。`f(())` 的 `()` 由形参类型定型
// （重载决议阶段先留作未知，见 sema 的 analyze_overload_arg）。
CUPEL_TEST(container, optional_empty_argument) {
    auto r = run_source(R"(
import std;

show: (o: std::optional<i64>) -> void = {
    std::println("(o.has_value())$ (o.value_or(-1))$");
}

main: () -> int = {
    e: std::optional<i64> = ();
    show(());
    show(e);
    show(std::optional<i64>());
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"false -1\nfalse -1\nfalse -1\n"});
}

// 缺口二（2026-11-27）：`optional<T>` 作为**结构体成员**赋值。旧实现在
// `lower_member_assign` 里对 optional 槽发 gc_barrier，但导入预扫描只在
// "定义了 @managed 类型"时登记 gc_barrier，于是纯值类型里的 `b.o = 5`
// 报"导入 'gc_barrier' 在函数声明之后才登记"。修好后值还必须真的装箱
// （成员槽写与实参走同一个 `lower_value_as`），否则读回仍是空的。
// 覆盖 i64 / f64 / string 三种载荷与重置成空箱。
CUPEL_TEST(container, optional_member_assign) {
    auto r = run_source(R"(
import std;

Box: type = {
    o: std::optional<i64> = ();
    f: std::optional<f64> = ();
    s: std::optional<std::string> = ();
}

main: () -> int = {
    b := Box();
    std::println("init (b.o.has_value())$ (b.f.has_value())$ (b.s.has_value())$");
    b.o = 5;
    b.f = 1.75;
    b.s = "hi";
    std::println("i64 (b.o.has_value())$ (b.o.value())$ (b.o.value_or(-1))$");
    std::println("f64 (b.f.has_value())$ (b.f.value():.2f)$ (b.f.value_or(0.0):.2f)$");
    std::println("str (b.s.has_value())$ (b.s.value())$ (b.s.value_or("?"))$");
    b.o = ();
    std::println("reset (b.o.has_value())$ (b.o.value_or(-7))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"init false false false\n"
                                         "i64 true 5 5\n"
                                         "f64 true 1.75 1.75\n"
                                         "str true hi hi\n"
                                         "reset false -7\n"});
}

// —— `std::vector<std::optional<T>>`（容器元素编码，2026-11-27）——
// 元素表示：元素槽里存 **4 字节箱句柄**（0 = 空箱），与 std::string 元素同一模式；
// 装箱本身是 optional_new 的 16 字节堆箱。所以裸 T 必须经过 lower_value_as
// 在**写入元素槽之前**装箱，否则 7 被当成句柄写进去、读回的是垃圾箱。
// 本组覆盖：初始化列表含空箱 / push_back 裸值与现成 optional / 元素读回 /
// 元素赋值覆盖与重置 / 整段填值类算法（fill / insert / assign，含自由函数 std::fill）。
CUPEL_TEST(container, vec_of_optional_init_list) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 7, (), 9 };
    std::println("(v.size())$");
    std::println("(v[0].has_value())$ (v[0].value())$ (v[0].value_or(-1))$");
    std::println("(v[1].has_value())$ (v[1].value_or(-1))$");
    std::println("(v[2].has_value())$ (v[2].value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"
                                         "true 7 7\n"
                                         "false -1\n"
                                         "true 9\n"});
}

// push_back 三种来源：裸 T（自动装箱）、现成 optional<T>、空箱 `()` / 空 optional。
// 裸 `()` 由元素类型定型（sema 的 push_elem_hint），不能报"缺少目标类型"。
CUPEL_TEST(container, vec_of_optional_push_back) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{};
    v.push_back(11);
    o: std::optional<i64> = 22;
    v.push_back(o);
    e: std::optional<i64> = ();
    v.push_back(e);
    v.push_back(());
    std::println("(v.size())$");
    std::println("(v[0].has_value())$ (v[0].value())$");
    std::println("(v[1].has_value())$ (v[1].value())$");
    std::println("(v[2].has_value())$ (v[2].value_or(-1))$");
    std::println("(v[3].has_value())$ (v[3].value_or(-1))$");
    v[0] = ();                    // 元素覆盖：句柄换回空
    v[2] = 33;                    // 元素覆盖：空槽写入裸值（装箱）
    std::println("(v[0].has_value())$ (v[2].has_value())$ (v[2].value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4\n"
                                         "true 11\n"
                                         "true 22\n"
                                         "false -1\n"
                                         "false -1\n"
                                         "false true 33\n"});
}

// 元素赋值覆盖：v[i] = 裸 T（装箱）/ v[i] = ()（空箱）/ v[i] = 现成 optional。
CUPEL_TEST(container, vec_of_optional_element_assign) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, (), 3 };
    v[0] = 10;
    v[1] = 20;
    v[2] = ();
    std::println("(v[0].has_value())$ (v[0].value())$");
    std::println("(v[1].has_value())$ (v[1].value())$");
    std::println("(v[2].has_value())$ (v[2].value_or(-1))$");
    o: std::optional<i64> = 99;
    v[0] = o;                     // 现成 optional：句柄直接覆盖
    std::println("(v[0].value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"true 10\ntrue 20\nfalse -1\n99\n"});
}

// 载荷宽度/位型：i32 / f64 / string 三种 T 的初始化列表 + range-for 逐元素读回。
CUPEL_TEST(container, vec_of_optional_payloads) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    a := std::vector<std::optional<i32>>{ 42, (), -5 };
    b := std::vector<std::optional<f64>>{ 1.5, (), 2.5 };
    c := std::vector<std::optional<std::string>>{ "x", (), "z" };
    std::println("(a[0].value())$ (a[2].value())$ (a[1].has_value())$");
    std::println("(b[0].value():.2f)$ (b[2].value():.2f)$ (b[1].has_value())$");
    std::println("(c[0].value())$ (c[2].value())$ (c[1].value_or("?"))$");
    d := std::vector<std::optional<f64>>{};
    d.push_back(2.25);
    d.push_back(());
    for d do (x) {
        std::println("[(x.has_value())$:(x.value_or(-1.0):.2f)$]");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 -5 false\n"
                                         "1.50 2.50 false\n"
                                         "x z ?\n"
                                         "[true:2.25]\n"
                                         "[false:-1.00]\n"});
}

// 边界：optional 的载荷没有"装进 16 字节箱"的约定时（用户值类型），
// push_back 明确拒绝而不是把对象地址当箱句柄存进去。
CUPEL_TEST(container, vec_of_optional_unsupported_payload) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i64 = 0;
    y: i64 = 0;
}

main: () -> int = {
    v := std::vector<std::optional<Vec2>>{};
    v.push_back(Vec2());
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// 上一轮这里是"拒绝"用例（E_LOW_0300：值通道是裸 i64、没有装箱环节）。
// 现在 lowering 在调用 vector_fill 之前把值实参走 lower_value_as 装箱，
// 现成 optional<T> 的句柄原样传（0 = 空箱），所以这里改成正向用例。
CUPEL_TEST(container, vec_of_optional_fill_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2 };
    o: std::optional<i64> = 5;
    v.fill(o);
    std::println("(v.size())$");
    std::println("(v[0].has_value())$ (v[0].value())$");
    std::println("(v[1].has_value())$ (v[1].value())$");
    v.fill(());
    std::println("(v[0].has_value())$ (v[0].value_or(-1))$");
    std::println("(v[1].has_value())$ (v[1].value_or(-1))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2\n"
                                         "true 5\n"
                                         "true 5\n"
                                         "false -1\n"
                                         "false -1\n"});
}

// 同一条装箱通路的自由函数形态：`std::fill(v, x)`（裸 T / 现成 optional / `()`）。
CUPEL_TEST(container, vec_of_optional_fill_free_fn_rejected) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2, 3 };
    std::fill(v, 9);
    std::println("(v.size())$");
    std::println("(v[0].value())$ (v[1].value())$ (v[2].value())$");
    o: std::optional<i64> = 42;
    std::fill(v, o);
    std::println("(v[0].value())$ (v[2].value())$");
    std::fill(v, ());
    std::println("(v[0].has_value())$ (v[1].has_value())$ (v[2].has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"
                                         "9 9 9\n"
                                         "42 42\n"
                                         "false false false\n"});
}

// 成员默认值（2026-11-27）：`T: type = { o: std::optional<i64> = 5; }` 这类
// **裸载荷**默认值必须与局部声明/成员赋值走同一条装箱通路。旧实现里
// `MemberLayout::init` 完全不经过 sema 的 analyze_expr，lowering 拿不到
// "这是 i64 载荷"的类型信息，5 被当成箱句柄直接写进成员槽 —— `has_value()` 读到 0。
CUPEL_TEST(container, member_default_optional_boxes) {
    auto r = run_source(R"(
import std;

Box: type = {
    o: std::optional<i64> = 5;
    f: std::optional<f64> = 1.75;
    s: std::optional<std::string> = "hi";
    e: std::optional<i64> = ();
}

main: () -> int = {
    b := Box();
    std::println("i64 (b.o.has_value())$ (b.o.value())$");
    std::println("f64 (b.f.has_value())$ (b.f.value():.2f)$");
    std::println("str (b.s.has_value())$ (b.s.value())$");
    std::println("empty (b.e.has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i64 true 5\n"
                                         "f64 true 1.75\n"
                                         "str true hi\n"
                                         "empty false\n"});
}

// 默认值的类型错误必须在**编译期**（sema）报，而不是拖到 lowering 甚至静默。
// 位置还要指向默认值表达式本身（第 4 行），否则等于没定位。
CUPEL_TEST(container, member_default_type_error_is_compile_time) {
    auto r = run_source(R"(
import std;

Bad: type = { n: i64 = "text"; }

main: () -> int = { b := Bad(); return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    bool at_init = false;
    for (const auto& d : r.diagnostics) {
        if (d.code == ErrCode::sema_type_mismatch && d.pos.line == 4u) at_init = true;
    }
    CUPEL_CHECK(at_init);
}

// 默认值里引用**未声明**的名字：编译期报 sema_unknown_identifier（位置指向名字）。
CUPEL_TEST(container, member_default_unknown_name_is_reported) {
    auto r = run_source(R"(
import std;

Bad: type = { n: i64 = nope; }

main: () -> int = { b := Bad(); return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
    bool at_init = false;
    for (const auto& d : r.diagnostics) {
        if (d.code == ErrCode::sema_unknown_identifier && d.pos.line == 4u) at_init = true;
    }
    CUPEL_CHECK(at_init);
}

// 默认值可以引用**已声明的**模块级常量（sema 分析后 lowering 有 global 符号）。
CUPEL_TEST(container, member_default_reads_global_constant) {
    auto r = run_source(R"(
import std;

Limit: i64 == 100;

Box: type = { n: i64 = Limit; }

main: () -> int = {
    b := Box();
    std::println("n=(b.n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=100\n"});
}

// 默认值里可以调用已声明的函数（构造点内联展开，与手写在该处等价）。
CUPEL_TEST(container, member_default_calls_function) {
    auto r = run_source(R"(
import std;

base: () -> i64 = { return 3; }

Box: type = { n: i64 = base() * 2; }

main: () -> int = {
    b := Box();
    std::println("n=(b.n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=6\n"});
}

// 默认值在对象存在之前求值：本类型的成员/方法与 `this` 都不可见（C++ 同样禁止）。
// 旧实现能"过"是因为根本没分析；现在必须明确报错，而不是让 lowering 事后乱解释。
CUPEL_TEST(container, member_default_cannot_use_members_or_this) {
    auto member = run_source(R"(
import std;

Bad: type = {
    x: i64 = 1;
    y: i64 = x + 1;
}

main: () -> int = { b := Bad(); return 0; }
)");
    CUPEL_CHECK(!member.compiled);
    CUPEL_CHECK(member.has_code(ErrCode::sema_type_mismatch));

    auto self = run_source(R"(
import std;

Bad: type = {
    x: i64 = 1;
    y: i64 = this.x;
}

main: () -> int = { b := Bad(); return 0; }
)");
    CUPEL_CHECK(!self.compiled);
    CUPEL_CHECK(self.has_code(ErrCode::sema_type_mismatch));
}

// —— fill / insert / assign 对 `std::vector<std::optional<T>>` 元素（2026-11-27）——
// 这三条运行时通道的值参数是裸 i64（`vector_fill`/`vector_insert`/`vector_assign`
// 按位把低 esize 字节写进元素槽）。元素槽是 4 字节箱句柄，所以 lowering 在调用
// 运行时之前走 lower_value_as 装箱，再把句柄零扩展到 i64；现成 optional 的句柄
// 原样传，`()` 给 0（空箱）。
// 裸值 fill：每个元素都必须是非空箱且 value() 等于写入值；覆盖 i64/i32/f64/string/bool
// 的载荷宽度与位型（宽度错了会把 7 截断或把句柄当数值）。
CUPEL_TEST(container, vec_of_optional_fill_raw_value) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2, 3 };
    v.fill(7);
    std::println("(v.size())$");
    for v do (x) {
        std::println("(x.has_value())$ (x.value())$");
    }
    a := std::vector<std::optional<i32>>{ 1 };
    a.push_back(());
    a.fill(-5);
    std::println("(a[0].value())$ (a[1].value())$");
    b := std::vector<std::optional<f64>>{ 1.5, 2.5 };
    b.fill(3.25);
    std::println("(b[0].value():.2f)$ (b[1].value():.2f)$");
    c := std::vector<std::optional<std::string>>{ "a" };
    c.push_back(());
    c.fill("hi");
    std::println("(c[0].value())$ (c[1].value())$");
    d := std::vector<std::optional<bool>>{ false };
    d.push_back(());
    d.fill(true);
    std::println("(d[0].value())$ (d[1].value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"
                                         "true 7\n"
                                         "true 7\n"
                                         "true 7\n"
                                         "-5 -5\n"
                                         "3.25 3.25\n"
                                         "hi hi\n"
                                         "true true\n"});
}

// `v.fill(())`：每个元素都是**空箱**。`()` 由元素类型定型（sema 的 elem_value_hint），
// lowering 得到 0 = 空箱句柄；旧实现会把 i64 的 0 按位写进 4 字节槽——
// 这里同时覆盖 i64 / f64 / string 三种元素宽度。
CUPEL_TEST(container, vec_of_optional_fill_empty) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2, 3 };
    v.fill(());
    std::println("(v.size())$");
    for v do (x) {
        std::println("(x.has_value())$ (x.value_or(-1))$");
    }
    b := std::vector<std::optional<f64>>{ 1.5, 2.5 };
    b.fill(());
    std::println("(b[0].has_value())$ (b[1].has_value())$ (b[1].value_or(-1.0):.1f)$");
    c := std::vector<std::optional<std::string>>{ "x", "y" };
    c.fill(());
    std::println("(c[0].has_value())$ (c[1].has_value())$ (c[0].value_or("?"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3\n"
                                         "false -1\n"
                                         "false -1\n"
                                         "false -1\n"
                                         "false false -1.0\n"
                                         "false false ?\n"});
}

// `v.fill(现成 optional)`：每个元素写入的是同一个箱句柄（值相等）。
// 槽赋值 `v[0] = 99` 换的是**槽里的句柄**、不是箱内载荷，所以其余槽不受影响
// ——这条同时验证"共享句柄"在现有语义下不可观测（没有 in-place 载荷写入的入口）。
CUPEL_TEST(container, vec_of_optional_fill_existing_optional) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2, 3 };
    o: std::optional<i64> = 5;
    v.fill(o);
    std::println("(v[0].value())$ (v[1].value())$ (v[2].value())$");
    v[0] = 99;
    std::println("(v[0].value())$ (v[1].value())$ (v[2].value())$");
    e: std::optional<i64> = ();
    v.fill(e);
    std::println("(v[0].has_value())$ (v[1].has_value())$ (v[2].has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5 5 5\n"
                                         "99 5 5\n"
                                         "false false false\n"});
}

// `v.insert(i, 值)`：索引位置插入一个装箱元素（裸值 / `()`），其余元素右移。
CUPEL_TEST(container, vec_of_optional_insert_value) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2 };
    v.insert(1, 7);
    v.insert(0, ());
    v.insert(4, 9);
    std::println("(v.size())$");
    for v do (x) {
        std::println("(x.has_value())$ (x.value_or(-1))$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"5\n"
                                         "false -1\n"
                                         "true 1\n"
                                         "true 7\n"
                                         "true 2\n"
                                         "true 9\n"});
}

// `v.assign(n, 值)`：重设长度为 n 且每个元素都装箱（裸值 / `()`）。
CUPEL_TEST(container, vec_of_optional_assign_value) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    v := std::vector<std::optional<i64>>{ 1, 2, 3, 4 };
    v.assign(2, 8);
    std::println("(v.size())$ (v[0].value())$ (v[1].value())$");
    v.assign(3, ());
    std::println("(v.size())$ (v[0].has_value())$ (v[2].has_value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 8 8\n"
                                         "3 false false\n"});
}

// 保留的边界：optional 的载荷没有 16 字节箱表示（用户值类型）时，
// fill / insert / assign 仍然在 sema 明确拒绝，而不是把对象地址当箱句柄写进去。
CUPEL_TEST(container, vec_of_optional_fill_unboxable_payload) {
    auto r = run_source(R"(
import std;

Vec2: type = {
    x: i64 = 0;
    y: i64 = 0;
}

main: () -> int = {
    v := std::vector<std::optional<Vec2>>{};
    v.fill(Vec2());
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}


// 旧实现只预扫描函数体，临时槽在 locals 定稿之后才分配 → E_WASM_0304「局部索引越界」。
CUPEL_TEST(container, member_default_user_type_ctor) {
    auto r = run_source(R"(
import std;

Pt: type = { x: i64 = 3; y: i64 = 4; }

Holder: type = { p: Pt = Pt(); }

main: () -> int = {
    a := Holder();
    std::println("p=(a.p.x)$,(a.p.y)$");
    // 同一类型构造两次：默认值表达式被发射两次（临时槽按结点去重，不能因此错位）
    b := Holder();
    check(b.p.x == 3, "第二个实例的 x 默认值错误");
    check(b.p.y == 4, "第二个实例的 y 默认值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"p=3,4\n"});
}

// 花括号形态同样要过：`p: Point = Point{ .x = 1, .y = 2 }`。
// 16 字节的值类型成员不能按单格 store 写（只会写掉前 4 字节），必须走值拷贝通道。
CUPEL_TEST(container, member_default_user_type_brace_init) {
    auto r = run_source(R"(
import std;

Pt: type = { x: i64 = 0; y: i64 = 0; }

Holder: type = { p: Pt = Pt{ .x = 1, .y = 2 }; }

main: () -> int = {
    h := Holder();
    std::println("p=(h.p.x)$,(h.p.y)$");
    check(h.p.x == 1, "花括号默认值的 x 错误");
    check(h.p.y == 2, "花括号默认值的 y 错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"p=1,2\n"});
}

// 默认值里逐层构造：Holder 的默认值构造 Inner，Inner 的默认值再构造 Pt。
// 预扫描必须做传递闭包（否则只有第一层有临时槽），且同一函数里出现多个成员时
// 每个表达式各自有槽（不能相互踩）。
CUPEL_TEST(container, member_default_user_type_nested) {
    auto r = run_source(R"(
import std;

Pt: type = { x: i64 = 5; y: i64 = 6; }

Inner: type = { p: Pt = Pt(); }

Holder: type = { i: Inner = Inner(); q: Pt = Pt{ .x = 7, .y = 8 }; }

main: () -> int = {
    h := Holder();
    std::println("i=(h.i.p.x)$,(h.i.p.y)$ q=(h.q.x)$,(h.q.y)$");
    check(h.i.p.x == 5 && h.i.p.y == 6, "传递闭包里的默认值错误");
    check(h.q.x == 7 && h.q.y == 8, "同一对象第二个成员的默认值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i=5,6 q=7,8\n"});
}

// §9.4：成员默认值里调用**宿主多返回值**函数 —— pair 载体与两个结果暂存同样是本帧的，
// 少了它们会在 lowering 报"预扫描没算够"。构造两次还顺带验证"按发射次数加权"：
// scratch 池不回收，两次发射各要一份槽，漏加权就会在第二次构造处炸。
CUPEL_TEST(container, member_default_host_multi_return) {
    auto r = run_source_host(R"(
import std;
import cpp.host_demo;

Box: type = { p: std::pair<i64, i64> = host_demo::divmod(9000000007, 2); }

main: () -> int = {
    b := Box();
    c := Box();
    std::println("first=(b.p.first)$ second=(b.p.second)$");
    check(b.p.first == 4500000003, "宿主多返回值的第一个结果被截断");
    check(b.p.second == 1, "宿主多返回值的第二个结果错误");
    check(c.p.first == 4500000003 && c.p.second == 1, "第二次构造的默认值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"first=4500000003 second=1\n"});
}

// FEAT-RT-SLA-001（§4.1 类型化访问）：元素存储是同构数组，运行时按元素宽度取
// `std::start_lifetime_as_array<T>` 的类型化视图后直接下标读（而不是每元素一次字节读写）。
// 这条用例把**所有可用宽度**各走一遍——宽度选错会立刻表现成"读到的值不对"，而不是性能问题。
// 注：`vector<i8>`/`vector<i16>` 目前不在 sema 的元素白名单里（既有边界，见 TODO），
// 所以宽度覆盖取 i32 / i64 / f32 / f64 / bool / string 六种。
CUPEL_TEST(container, algo_typed_element_reads_cover_widths) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    b := std::vector<bool>();
    b.push_back(true); b.push_back(false); b.push_back(true);
    i32v := std::vector<i32>();
    i32v.push_back(70000); i32v.push_back(-7);
    i64v := std::vector<i64>();
    i64v.push_back(5000000000); i64v.push_back(-7);
    f32v := std::vector<f32>();
    f32v.push_back(1.5); f32v.push_back(-2.5);
    f64v := std::vector<f64>();
    f64v.push_back(2.25); f64v.push_back(-3.5);
    sv := std::vector<std::string>();
    sv.push_back("a"); sv.push_back("bb");
    std::println("bool=(std::count(b, true))$");
    std::println("i32=(std::find(i32v, -7).value_or(-9))$ sum32=(std::sum(i32v))$");
    std::println("i64=(std::find(i64v, -7).value_or(-9))$ sum64=(std::sum(i64v))$");
    std::println("f32=(std::count(f32v, -2.5))$ sumf32=(std::sum(f32v))$");
    std::println("f64=(std::find(f64v, -3.5).value_or(-9.0))$ sumf64=(std::sum(f64v))$");
    std::println("str=(std::count(sv, "bb"))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK(r.output.find(std::string{"bool=2"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"i32=1 sum32=69993"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"i64=1 sum64=4999999993"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"f32=1 sumf32=-1"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"f64=1 sumf64=-1.25"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"str=1"} + nl) != std::string::npos);
}

// FEAT-RT-SLA-002（§4.1 写路径）：`fill`/`reverse`/`assign`/`insert`/`erase`/`swap` 这些
// "整段同构元素"的操作原先逐字节 load/store（每字节一次边界检查），现在走类型化视图或 memcpy/memmove。
// 这条用例一次覆盖它们的**语义**（性能在 performance.md 里另有 A/B 数据）。
CUPEL_TEST(container, bulk_ops_use_typed_paths) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    for 0 ..< 6 do (i) { v.push_back(i); }
    v.reverse();
    std::println("rev=(v[0])$ (v[5])$");
    v.fill(9);
    std::println("fill=(v[0])$ (v[3])$");
    v.assign(4, 5);
    std::println("assign=(v.size())$ (v[0])$");
    v.insert(1, 7);
    std::println("insert=(v.size())$ (v[1])$ (v[2])$");
    v.erase(1);
    std::println("erase=(v.size())$ (v[1])$");
    w := std::vector<i64>();
    for 0 ..< 3 do (i) { w.push_back(i * 10); }
    v.swap(w);
    std::println("swap=(v.size())$ (v[2])$ (w.size())$ (w[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    const auto nl = static_cast<char>(10);
    CUPEL_CHECK(r.output.find(std::string{"rev=5 0"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"fill=9 9"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"assign=4 5"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"insert=5 7 5"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"erase=4 5"} + nl) != std::string::npos);
    CUPEL_CHECK(r.output.find(std::string{"swap=3 20 4 5"} + nl) != std::string::npos);
}

// —— `static` 局部的一次性初始化（§22.3.1 第 6 条，C++11 magic statics）——
// 判据全部走"源码 → 编译 → VM 执行"全通路：初始化时机、副作用次数、
// 跨线程 do-await 都必须真跑一遍才看得见。

// ① 只初始化一次：两次调用拿到递增值（0 只在首次进入时写进去一次）。
CUPEL_TEST(sema, static_local_initialized_once_then_increments) {
    auto r = run_source(R"(
import std;
counter: () -> i64 = {
    static n: i64 = 0;
    n += 1;
    return n;
}
main: () -> int = {
    std::println("(counter())$ (counter())$ (counter())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 2 3\n"});
}

// ② 初值表达式有副作用（调用函数）时只执行一次；未执行到声明就没有任何副作用。
CUPEL_TEST(sema, static_local_initializer_runs_exactly_once) {
    auto r = run_source(R"(
import std;
seed: i64 = 0;
next_seed: () -> i64 = {
    seed += 1;
    return seed * 10;
}
f: () -> i64 = {
    static v: i64 = next_seed();
    return v;
}
main: () -> int = {
    std::println("(f())$ (f())$ (f())$ seed=(seed)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 10 10 seed=1\n"});
}

// ③ 从未执行到那一行时，初值表达式（带打印副作用）不得被求值。
CUPEL_TEST(sema, static_local_untouched_never_initializes) {
    auto r = run_source(R"(
import std;
tell: () -> i64 = {
    std::println("init!");
    return 1;
}
never_called: () -> i64 = {
    static v: i64 = tell();
    return v;
}
main: () -> int = {
    std::println("done");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"done\n"});
}

// ④ 标量（f64）与 std::string 都支持，并且在 static 上可以正常读写。
CUPEL_TEST(sema, static_local_scalar_and_string) {
    auto r = run_source(R"(
import std;
f: () -> f64 = {
    static x: f64 = 1.5;
    x = x + 1.0;
    return x;
}
s: () -> std::string = {
    static t: std::string = "hi";
    t = t + "!";
    return t;
}
g: () -> i64 = {
    static b: bool = true;
    if b { b = false; return 1; }
    return 2;
}
main: () -> int = {
    std::println("(f())$ (f())$ (s())$ (s())$ (g())$ (g())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2.5 3.5 hi! hi!! 1 2\n"});
}

// ⑤ 上下文关键字：名字就叫 static 的模块级/局部变量仍然可用，且 `static x := ...`
//    这种推导声明也保留 static 语义。
CUPEL_TEST(sema, static_local_is_context_keyword) {
    auto r = run_source(R"(
import std;
static: i64 = 41;
bump: () -> i64 = {
    static n := 5;
    n += 1;
    return n;
}
main: () -> int = {
    static: i64 = 1;
    static = static + 1;
    std::println("(static)$ (bump())$ (bump())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"2 6 7\n"});
}

// ⑥ 用户类型现在**支持**（§22.3.1 第 6 条补齐：静态对象槽 + 退出期逆序析构）；
//    容器仍然没有静态存储布局，必须给稳定错误码，不能静默按普通局部处理。
CUPEL_TEST(sema, static_local_storage_rules) {
    // ① 非托管用户类型：静态槽在数据区，`p.x = 5` 通过对象地址写，退出期走析构。
    auto r1 = run_source(R"(
import std;
Point: type = { x: i64 = 0; }
main: () -> int = {
    static p: Point = Point();
    p.x = 5;
    std::println("(p.x)$");
    return 0;
}
)");
    CUPEL_CHECK(r1.compiled);
    if (!r1.compiled) return;
    CUPEL_CHECK(r1.ran);
    CUPEL_CHECK_EQ(r1.output, std::string{"5\n"});

    auto r2 = run_source(R"(
import std;
main: () -> int = {
    static v: std::vector<i64> = std::vector<i64>{};
    return 0;
}
)");
    CUPEL_CHECK(!r2.compiled);
    CUPEL_CHECK(r2.has_code(ErrCode::low_unsupported));

    // 位置校验：文件作用域的 static 没有意义（模块级共享用 `shared`）。
    auto r3 = run_source(R"(
import std;
static g: i64 = 0;
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r3.compiled);
    CUPEL_CHECK(r3.has_code(ErrCode::sema_type_mismatch));
}

// ⑦ 多线程 do-await：两个真实 OS 线程同时首次进入同一 static，初值只能求值一次，
//    另一个线程必须等它完成（而不是读到未初始化的默认值 0）。
//    用 `entered` 握手把竞争窗口做成确定性的：初始化者先等第二个线程走到 probe
//    门口，再继续跑 20 万次循环——这期间第二个线程必然已在 once_begin 里等待。
//    断言只依赖语义（初值一次 + 两边都看到 7），不依赖交错先后，不会 flaky。
CUPEL_TEST(sema, static_local_multithread_initializes_once) {
    auto r = run_source(R"(
import std;
shared inits: std::atomic<i64> = 0;
shared entered: std::atomic<i64> = 0;
shared seen1: std::atomic<i64> = 0;
shared seen2: std::atomic<i64> = 0;
slow_seed: () -> i64 = {
    inits.fetch_add(1, std::memory_order::relaxed);
    // 等第二个线程走到 probe 门口（它随后会进 once_begin 等待本线程完成）。
    while entered.load() == 0 { }
    s: i64 = 0;
    for 0 ..< 200000 do (i) { s = s + i; }
    return 7;
}
probe: () -> i64 = {
    static v: i64 = slow_seed();
    return v;
}
worker1: () = {
    v := probe();
    seen1.store(v);
}
worker2: () = {
    entered.fetch_add(1, std::memory_order::relaxed);
    v := probe();
    seen2.store(v);
}
main: () -> int = {
    t1 := thread::spawn(worker1);
    t2 := thread::spawn(worker2);
    t1.join();
    t2.join();
    std::println("inits=(inits.load())$ v1=(seen1.load())$ v2=(seen2.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"inits=1 v1=7 v2=7\n"});
}

// ⑧ 初值抛异常：guard 必须回滚到 0（对齐 C++ 的 `__cxa_guard_abort`），下一次进入
//    重试。不回滚时第二次进入会等满 30s 兜底（用例本身就会因此变慢/超时）。
//    同时验证：异常确实中断了初值求值（第一次没有把任何值写进 static），
//    并且重抛保持了原异常（`catch(e: std::string)` 照常按 tag 接住）。
CUPEL_TEST(sema, static_local_retries_after_init_throws) {
    auto r = run_source(R"(
import std;
attempts: i64 = 0;
seed: () -> i64 = {
    attempts += 1;
    if attempts == 1 {
        throw("boom");
    }
    return 42;
}
probe: () -> i64 = {
    static v: i64 = seed();
    return v;
}
main: () -> int = {
    try { x := probe(); std::println("unexpected (x)$"); }
    catch(e: std::string) { std::println("caught (e)$"); }
    v := probe();
    std::println("v=(v)$ attempts=(attempts)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"caught boom\nv=42 attempts=2\n"});

    // 同一个回滚路径不关心载荷类型：`std::error` 传播（§23.5）走的是同一个 throw，
    // 重抛后仍按 tag 被 `catch(e: std::error)` 接住，下一次进入同样能重试。
    auto r2 = run_source(R"(
import std;
attempts: i64 = 0;
seed: () -> i64 = {
    attempts += 1;
    if attempts == 1 {
        throw(std::error{ .code = 7, .category = "io", .message = "disk" });
    }
    return 9;
}
probe: () -> i64 = {
    static v: i64 = seed();
    return v;
}
main: () -> int = {
    try { x := probe(); std::println("unexpected (x)$"); }
    catch(e: std::error) { std::println("err (e.message())$"); }
    v := probe();
    std::println("v=(v)$ attempts=(attempts)$");
    return 0;
}
)");
    CUPEL_CHECK(r2.compiled);
    if (!r2.compiled) return;
    CUPEL_CHECK(r2.ran);
    CUPEL_CHECK_EQ(r2.output, std::string{"err disk\nv=9 attempts=2\n"});
}

// ⑨ 两个真线程同时首次进入、初值抛一次：回滚后**只有一个**重试者（重试同样走
//    guard 的 0→1 CAS），两边最终都拿到同一个值。`attempts` 恰好 2 就是"没有
//    两个线程同时重试"的直接证据（若并行重试，第二次初值求值会被跑两遍）。
CUPEL_TEST(sema, static_local_concurrent_retry_has_single_winner) {
    auto r = run_source(R"(
import std;
shared attempts: std::atomic<i64> = 0;
shared seen1: std::atomic<i64> = 0;
shared seen2: std::atomic<i64> = 0;
seed: () -> i64 = {
    n := attempts.fetch_add(1, std::memory_order::relaxed) + 1;
    if n == 1 {
        throw("boom");
    }
    return 77;
}
probe: () -> i64 = {
    static v: i64 = seed();
    return v;
}
worker1: () = {
    ok: i64 = 0;
    while ok == 0 {
        try { v := probe(); seen1.store(v); ok = 1; }
        catch(e: std::string) { }
    }
}
worker2: () = {
    ok: i64 = 0;
    while ok == 0 {
        try { v := probe(); seen2.store(v); ok = 1; }
        catch(e: std::string) { }
    }
}
main: () -> int = {
    t1 := thread::spawn(worker1);
    t2 := thread::spawn(worker2);
    t1.join();
    t2.join();
    std::println("attempts=(attempts.load())$ v1=(seen1.load())$ v2=(seen2.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"attempts=2 v1=77 v2=77\n"});
}

// ⑩ 递归初始化：同一执行体在自己的初值求值过程中又执行到同一声明。
//    C++ 里是未定义行为/死锁；我们给确定性错误 E_RT_0409，**不**落到 30s 兜底
//    （若走兜底，这个用例会慢到肉眼可见）。
CUPEL_TEST(sema, static_local_recursive_init_is_deterministic_error) {
    auto r = run_source(R"(
import std;
f: (n: i64) -> i64 = {
    static v: i64 = f(1);
    return v + n;
}
main: () -> int = {
    x := f(0);
    std::println("unreachable (x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_static_recursion));
}

// ⑪ 初值被 **trap**（不是 throw）打断：wasm trap 不是异常，lowering 的 catch 清理块
//    不会运行，所以回滚必须发生在执行体终止的收口处。子线程在初值里除零 trap，
//    主线程 join 之后重试必须成功（guard 已回 0，而不是停 1 等 30s）。
CUPEL_TEST(sema, static_local_rolls_back_after_init_traps) {
    auto r = run_source(R"(
import std;
shared attempts: std::atomic<i64> = 0;
shared unused: std::atomic<i64> = 0;
seed: () -> i64 = {
    n := attempts.fetch_add(1, std::memory_order::relaxed) + 1;
    if n == 1 {
        z: i64 = 0;
        return 1 / z;
    }
    return 5;
}
probe: () -> i64 = {
    static v: i64 = seed();
    return v;
}
boom: () = {
    v := probe();
    unused.store(v);
}
main: () -> int = {
    t := thread::spawn(boom);
    t.join();
    w := probe();
    std::println("w=(w)$ attempts=(attempts.load())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"w=5 attempts=2\n"});
}

// ⑫ 初值抛异常时「static 回滚块」与「外层栈展开」的交互：函数级 catch_all_ref
//    照常按 LIFO 析构局部对象，随后 static 的清理块把 guard 回滚，异常再原样
//    到达调用方的 catch。两个 try_table 嵌套，顺序必须是"先析构、后捕获"。
CUPEL_TEST(sema, static_local_throw_unwind_still_runs_scope_dtors) {
    auto r = run_source(R"(
import std;
Guard: @value type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}
attempts: i64 = 0;
boom: () -> i64 = {
    attempts += 1;
    throw("bang");
    return 0;
}
f: () -> i64 = {
    g := Guard("f");
    static v: i64 = boom();
    return v;
}
main: () -> int = {
    try { x := f(); std::println("unexpected (x)$"); }
    catch(e: std::string) { std::println("caught (e)$ attempts=(attempts)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"dtor f\ncaught bang attempts=1\n"});
}

// —— F22 / §22.3.1 第 6 条：`static` 用户对象的退出期逆序析构 ——
// 旧实现只允许标量/string 作 static，且"退出期析构"被论证为"无可观测语义"；
// 现在用户类型可以作 static（静态对象槽），首次初始化成功后把
// (槽地址, 析构函数索引) 压进运行期 LIFO 表，`_start` 返回后逆序销毁。
// 下面四条各自用**可观测副作用**（析构里的 println）证明语义，而不是只看编译通过。

// ① 单个 static 用户对象：程序退出时析构真的跑（main 返回之后）。
CUPEL_TEST(sema, static_user_object_dtor_runs_at_exit) {
    auto r = run_source(R"(
import std;
Guard: type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}
main: () -> int = {
    static g: Guard = Guard("solo");
    std::println("main end");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 顺序：main 先返回，析构在其后（退出期），所以 "dtor solo" 必须在最后。
    CUPEL_CHECK_EQ(r.output, std::string{"main end\ndtor solo\n"});
}

// ② 多个 static：销毁顺序 = **初始化顺序的逆序**（不是源码声明顺序）。
//    这里故意让 "second"(b) 先初始化、"first"(a) 后初始化：LIFO 应打印
//    dtor first 再 dtor second；若按源码声明顺序销毁（a 在前）就会反过来。
CUPEL_TEST(sema, static_user_objects_destroy_in_reverse_init_order) {
    auto r = run_source(R"(
import std;
Guard: type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}
first: () = { static a: Guard = Guard("first"); }
second: () = { static b: Guard = Guard("second"); }
main: () -> int = {
    second();
    first();
    std::println("main end");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"main end\ndtor first\ndtor second\n"});
}

// ③ trap 终止：只销毁**已成功初始化**的 static，仍按 LIFO。
//    b 的声明在 panic 之后，永不执行 ⇒ 不登记、不析构。
CUPEL_TEST(sema, static_user_objects_after_trap_only_initialized_are_destroyed) {
    auto r = run_source(R"(
import std;
Guard: type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}
main: () -> int = {
    static a: Guard = Guard("a");
    panic("stop\n");
    static b: Guard = Guard("b");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(!r.ran);  // trap 终止
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    CUPEL_CHECK_EQ(r.output, std::string{"stop\ndtor a\n"});
    CUPEL_CHECK(r.output.find("dtor b") == std::string::npos);
}

// ④ static 对象持有资源（`std::vector<Tracked>` 成员）：退出期析构必须真的
//    逐元素跑 Tracked 的析构，再跑 Bag 自己的析构——只发 "~Bag" 而不发元素析构
//    就是"资源没释放"。
//    注意 push_back 是**值语义拷贝**：`Tracked(7)` 临时对象在 main 作用域出口
//    先析构一次（8、7），静态对象里的两份拷贝在退出期析构（7、8，按元素顺序）。
CUPEL_TEST(sema, static_object_with_vector_member_releases_at_exit) {
    auto r = run_source(R"(
import std;
Tracked: type = {
    id: i64 = 0;
    operator=: (out this, v: i64) = { id = v; }
    operator=: (move this) = { std::println("~Tracked (id)$"); }
}
Bag: type = {
    xs: std::vector<Tracked> = {};
    operator=: (move this) = { std::println("~Bag"); }
}
main: () -> int = {
    static b: Bag = Bag();
    b.xs.push_back(Tracked(7));
    b.xs.push_back(Tracked(8));
    std::println("main end");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    // 静态对象的销毁段：元素 7、8 各一次，然后 Bag 自身。
    const auto tail = r.output.find("~Tracked 7\n~Tracked 8\n~Bag\n");
    CUPEL_CHECK(tail != std::string::npos);
    if (tail == std::string::npos) {
        std::println("static vector member destroy output: [{}]", r.output);
    }
    CUPEL_CHECK(r.output.find("main end\n") != std::string::npos);
}
// ⑤ 归属（worker Vm 不能各销毁一份）：static 在 worker 线程里首次初始化，
//    登记落在 SharedState 上；收尾只由**拥有** SharedState 的主 Vm 做一次。
//    若 worker Vm 的析构也跑 finalize，这里会出现两条 "dtor worker"。
CUPEL_TEST(sema, static_in_worker_thread_is_destroyed_once_at_exit) {
    auto r = run_source(R"(
import std;
Guard: type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}
worker: () = { static w: Guard = Guard("worker"); }
main: () -> int = {
    t := thread::spawn(worker);
    t.join();
    std::println("joined");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"joined\ndtor worker\n"});
}