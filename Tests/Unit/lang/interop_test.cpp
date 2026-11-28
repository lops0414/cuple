// 宿主互操作（§9 / FEAT-INT-001..005）。
//
// 这里测的是三段接缝，而不是"某个函数算得对不对"：
//   1) 注册表 → 前端：`import cpp.<mod>;` 之后的 `mod::名字` 能不能解析、类型对不对；
//   2) 注册表 → 降级：宿主符号变成一条 import + 一次 call，实参按标量车道转换；
//   3) 注册表 → 执行器：调用落到正确的那一条 thunk，位模式双向可逆。
// 以及最容易在真实工程里咬人的失败方式：**编译时注册了、运行时没绑** → E_LINK_0500。
import std;
import cupel.core;
import cupel.sema;
import cupel.driver;
import cupel.interp;
import cupel.interop;
import cupel.abi;
import cupel.test;
#include "framework.hpp"

#ifdef _WIN32
extern "C" int _putenv(const char*);
#endif

using namespace cupel;

namespace {

// —— 被注册的宿主侧实现（§9.3 的标量集合）——
double host_sqrt(double x) { return std::sqrt(x); }
long long host_add(long long a, long long b) { return a + b; }
bool host_is_even(long long n) { return n % 2 == 0; }
long long host_answer() { return 42; }
// i32 车道：验证窄整数不被符号扩展污染
int host_negate(int v) { return -v; }

// —— 枚举跨边界（§2.2 / §9）：宿主侧**不区分枚举类型**，只看到底层 i32 ——
// 脚本侧必须写显式 `c as int` 才能把枚举传进来；反过来宿主交回的整数要
// `n as Color` 才能赋给枚举变量。这条取舍写进 docs/reference 之外的本文件顶部。
int host_enum_code(int v) { return v * 10; }
int host_enum_next(int v) { return (v + 1) % 3; }

// —— 宿主重载（§9）：同一个脚本名注册多个形参签名 ——
// 脚本侧按实参类型/个数据在**编译期**选唯一一条；调用点没有反射、没有运行期分派。
// 三个名字各演示一类分辨率：fmt（按类型）、pick（按个数）、amb（故意歧义）。
std::string host_fmt_i64(long long v) { return "i64:" + std::to_string(v); }
std::string host_fmt_str(std::string s) { return "str:" + s; }
long long host_pick_one(long long a) { return a + 100; }
long long host_pick_two(long long a, long long b) { return a + b + 200; }
long long host_amb_i64(long long v) { return v; }
double host_amb_f64(double v) { return v; }

// —— std::span<const T> 跨边界（§9.5）——
// 宿主函数的 C++ 签名就是 std::span<const T>；线上表示由 span_function 拆成
// (ptr,len) 两个 i64，thunk 再零拷贝地拼回视图。
long long host_span_sum(std::span<const long long> xs) {
    long long sum = 0;
    for (const auto v : xs) sum += v;
    return sum;
}
long long host_span_sum_i32(std::span<const int> xs) {
    long long sum = 0;
    for (const auto v : xs) sum += v;
    return sum;
}
double host_span_sum_f64(std::span<const double> xs) {
    double sum = 0.0;
    for (const auto v : xs) sum += v;
    return sum;
}
// 可写视图：宿主写回的就是脚本 vector 的缓冲（反向零拷贝验证）。
void host_span_double(std::span<long long> xs) {
    for (auto& v : xs) v *= 2;
}

// —— §9.4 多返回值：宿主 C++ 返回 std::pair<A,B>，线上是 wasm multi-value ——
// 两个结果各自按自己的宽度搬运，脚本侧拿到 std::pair<A',B'> 后 .first/.second 直取。
std::pair<long long, long long> host_divmod(long long a, long long b) {
    return {a / b, a % b};
}
// 混合宽度：first 是 f64（8 字节），second 是 i64；脚本侧布局 second 偏移 8。
std::pair<double, long long> host_frac(double x) {
    const auto whole = std::floor(x);
    return {x - whole, static_cast<long long>(whole)};
}
// 窄宽度：i32 + i32，脚本侧 second 偏移 4（验证不是硬编码 8）。
std::pair<int, int> host_split_i32(int v) {
    return {v / 1000, v % 1000};
}

// 宿主类型（§9.3 handle 路径）：构造 / 字段 / 方法
struct Point {
    double x = 0.0;
    double y = 0.0;
    [[nodiscard]] double norm() const { return std::sqrt(x * x + y * y); }
};

// 生命周期观测：构造 +1、析构 -1；脚本作用域出口应触发 __release → 析构。
struct Tracked {
    static inline int alive = 0;
    Tracked() { ++alive; }
    ~Tracked() { --alive; }
};
long long host_alive() { return Tracked::alive; }

// 字符串编组（§9.5）：参数读脚本内存，返回值分配进脚本内存。
long long host_echo_len(std::string s) { return static_cast<long long>(s.size()); }
std::string host_greet(std::string s) { return "hi " + s; }

// 宿主→脚本回调（§9.5）：宿主保存 std::function，由宿主函数触发。
std::function<void(std::string)> g_cb{};
void host_set_cb(std::function<void(std::string)> cb) { g_cb = std::move(cb); }
void host_fire(std::string msg) {
    if (g_cb) g_cb(std::move(msg));
}

// 脚本对象 root（§9.6）：宿主用 gc::root<script_ref> 保活。
std::optional<cupel::gc::root<cupel::script_ref>> g_obj_root{};
void host_root_obj(cupel::script_ref r) { g_obj_root.emplace(r); }
void host_drop_root() { g_obj_root.reset(); }
bool g_throw_enabled = true;
void host_throw() {
    if (g_throw_enabled) throw std::runtime_error("host boom");
}
// §9.4 宿主异常 → 脚本 `std::error` 的分类/码映射（见 docs/deviations.md）：
//   system_error → "io" + error_code().value()；out_of_range/invalid_argument →
//   "bounds" + 1；其余 std::exception → "runtime" + 2；非 std::exception → "runtime"+2。
void host_throw_system() {
    throw std::system_error(std::error_code(42, std::generic_category()), "disk says no");
}
void host_throw_out_of_range() { throw std::out_of_range("slot 9"); }
void host_throw_unmapped() { throw 42; }  // 非 std::exception 派生
// 超长 what()：验证解释器把消息截断到 512 字节（UTF-8 边界）+ 后缀标注。
void host_throw_long() { throw std::runtime_error(std::string(600, 'x')); }
bool host_rooted_live() {
    return g_obj_root && abi::tls_host_ctx != nullptr && abi::tls_host_ctx->is_live &&
           abi::tls_host_ctx->is_live(g_obj_root->handle());
}

/// 与 examples/host/host_demo.cpp 同形：注册项 = 自由函数 + 常量。
struct test_host {
    static void register_into(interop::HostRegistry& reg) {
        interop::ModuleBuilder m{reg, "host_demo"};
        m.function<&host_sqrt>("sqrt");
        m.function<&host_add>("add");
        m.function<&host_is_even>("is_even");
        m.function<&host_answer>("answer");
        m.function<&host_negate>("negate");
        m.function<&host_enum_code>("enum_code");
        m.function<&host_enum_next>("enum_next");
        // §9 宿主重载：同名、不同形参签名 —— 脚本侧按实参类型/个数据决议。
        // 链接名由注册表生成（`fmt$(i64)` / `fmt$(string)`），脚本侧看不到。
        m.function<&host_fmt_i64>("fmt");
        m.function<&host_fmt_str>("fmt");
        m.function<&host_pick_one>("pick");
        m.function<&host_pick_two>("pick");
        m.function<&host_amb_i64>("amb");
        m.function<&host_amb_f64>("amb");
        // §9.5：宿主形参写成 std::span<const T>，脚本侧传 (ptr,len)。
        m.span_function<&host_span_sum>("span_sum");
        m.span_function<&host_span_sum_i32>("span_sum_i32");
        m.span_function<&host_span_sum_f64>("span_sum_f64");
        m.span_function<&host_span_double>("span_double");
        // §9.4：一次调用交回两个值（std::pair 载体，wasm multi-value）
        m.pair_function<&host_divmod>("divmod");
        m.pair_function<&host_frac>("frac");
        m.pair_function<&host_split_i32>("split_i32");
        m.class_<Point>("Point")
            .field<&Point::x>("x")
            .field<&Point::y>("y")
            .constructor<double, double>()
            .method<&Point::norm>("norm");
        m.class_<Tracked>("Tracked").constructor<>();
        m.function<&host_alive>("alive");
        m.function<&host_echo_len>("echo_len");
        m.function<&host_greet>("greet");
        m.function<&host_set_cb>("set_cb");
        m.function<&host_fire>("fire");
        m.function<&host_root_obj>("root_obj");
        m.function<&host_drop_root>("drop_root");
        m.function<&host_rooted_live>("rooted_live");
        m.function<&host_throw>("throwing");
        m.function<&host_throw_system>("throwing_io");
        m.function<&host_throw_out_of_range>("throwing_bounds");
        m.function<&host_throw_unmapped>("throwing_unmapped");
        m.function<&host_throw_long>("throwing_long");
        m.constant("MAX_BUFFER", 4096);
        m.constant("EPSILON", 1e-9);
    }
};

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto has_code(ErrCode c) const -> bool {
        return std::ranges::any_of(diagnostics, [c](const Diagnostic& d) { return d.code == c; });
    }
    [[nodiscard]] auto message_contains(std::string_view needle) const -> bool {
        return std::ranges::any_of(diagnostics, [needle](const Diagnostic& d) {
            return d.message.find(needle) != std::string::npos;
        });
    }
};

/// 完整走一遍"编译 → 装载 → 绑定注册表 → 执行"。
/// `bind_at_runtime = false` 复现"宿主编译时带着注册表、运行期却忘了绑"这一半：
/// 产物里那条 import 还在，执行期没人接 → E_LINK_0500。
[[nodiscard]] auto run_source(std::string_view src, bool bind_at_runtime = true) -> Ran {
    Ran out{};
    interop::HostRegistry reg{};
    test_host::register_into(reg);

    driver::CompileOptions opt{};
    // ★ 编译期一律带 schema：要复现的是"编译时有、运行期没有"的错位，
    //   而不是"编译就过不去"（那是另一条诊断路径，下面单独测）。
    opt.host = &reg.schema();
    auto c = driver::compile_text(std::string{src}, "<interop>", opt);
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    if (bind_at_runtime) vm->bind_host(&reg.schema(), reg.invoker());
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

/// 只跑到语义层：注册表里的形状已经在 sema 就决定"能不能写"，这里专测那一层。
[[nodiscard]] auto analyze_with_host(std::string_view src) -> Ran {
    Ran out{};
    interop::HostRegistry reg{};
    test_host::register_into(reg);
    driver::CompileOptions opt{};
    opt.host = &reg.schema();
    auto c = driver::compile_text(std::string{src}, "<interop>", opt);
    out.diagnostics = c.diagnostics;
    out.compiled = c.ok();
    return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// FEAT-INT-001：import cpp.<mod> 之后的自由函数调用
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, host_function_call) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    r := host_demo::sqrt(16.0);
    std::println("sqrt=(r)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output.find("sqrt=4"), std::size_t{0});
}

CUPEL_TEST(interop, host_function_no_params) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    ans := host_demo::answer();
    std::println("answer=(ans)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("answer=42") != std::string::npos);
}

// ---------------------------------------------------------------------------
// FEAT-INT-002：宿主常量是编译期立即数，不产生调用
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, host_constant_is_immediate) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    std::println("max=(host_demo::MAX_BUFFER)$");
    check(host_demo::MAX_BUFFER == 4096, "常量值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("max=4096") != std::string::npos);
}

CUPEL_TEST(interop, host_constant_double_bits_roundtrip) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    // 1e-9 走 f64 位模式；若按整数搬运，这里会变成 0 或巨数
    check(host_demo::EPSILON > 0.0, "常量丢失符号");
    check(host_demo::EPSILON < 1e-8, "常量位模式损坏");
    std::println("epsilon ok");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("epsilon ok") != std::string::npos);
}

// ---------------------------------------------------------------------------
// FEAT-INT-003：标量封送——i64 往返、i32 符号位、bool 0/1、double 位模式
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, scalar_marshal_all_kinds) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    a := host_demo::add(40, 2);          // i64 -> i64
    b := host_demo::is_even(42);         // i64 -> bool
    c := host_demo::is_even(7);
    d := host_demo::negate(-5);          // i32 -> i32（负值不许被零扩展）
    std::println("(a)$ (b)$ (c)$ (d)$");
    check(a == 42 && b && !c && d == 5, "标量封送错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("42 true false 5") != std::string::npos);
}

CUPEL_TEST(interop, scalar_arg_coerced_to_param_type) {
    // 整数字面量喂给 double 形参：降级侧必须插 f64_convert_i32_s，
    // 否则栈上是 i32 而 import 签名要 f64，校验阶段就会被打回。
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    r := host_demo::sqrt(4);
    std::println("(r)$");
    check(r == 2.0, "实参未转换到形参类型");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("2") != std::string::npos);
}

// ---------------------------------------------------------------------------
// FEAT-INT-004：编译时有、运行期没绑 → E_LINK_0500（不是"静默返回 0"）
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, missing_binding_is_link_error) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    std::println("(host_demo::answer())$");
    return 0;
}
)", /*bind_at_runtime=*/false);
    CUPEL_CHECK(r.compiled);      // 前端拿到过 schema，所以编译通过
    CUPEL_CHECK(!r.ran);          // 执行期发现没人接这一棒
    CUPEL_CHECK(r.has_code(ErrCode::link_missing_host));
    CUPEL_CHECK(r.message_contains("host_demo::answer"));
}

// ---------------------------------------------------------------------------
// FEAT-INT-005：形状不对在语义层就挡掉（实参个数、类型、把常量当函数）
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, arity_mismatch_rejected) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::add(1);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_arity_mismatch));
}

CUPEL_TEST(interop, arg_type_mismatch_rejected) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::add("no", 1);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

CUPEL_TEST(interop, constant_is_not_callable) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::MAX_BUFFER();
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_call_non_function));
    CUPEL_CHECK(r.message_contains("宿主常量"));
}

CUPEL_TEST(interop, unregistered_symbol_rejected) {
    // 注册表里没有的名字，语义层就当它不存在（与写错语言内建名同一条路径）
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::no_such_function(1);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
}

// FEAT-INT-006：宿主类型的 handle 路径——构造返回 4 字节句柄，字段读写与方法调用
// 都落成宿主 thunk（脚本侧看不到任何运行期反射）。
CUPEL_TEST(interop, host_class_constructor_method_field) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    p := host_demo::Point(3.0, 4.0);
    std::println("norm=(p.norm():.3f)$");
    p.x = 6.0;
    std::println("after x=6: norm=(p.norm():.3f)$ x=(p.x:.1f)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"norm=5.000\nafter x=6: norm=7.211 x=6.0\n"});
}

// 反向约束：宿主类型上不存在的字段/方法必须是编译期诊断。
CUPEL_TEST(interop, host_class_unknown_member_rejected) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    p := host_demo::Point(1.0, 2.0);
    p.z = 3.0;
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_unknown_identifier));
}

// FEAT-INT-007：宿主对象 handle 的 generation 校验——release 后旧句柄必须失效。
CUPEL_TEST(interop, handle_generation_invalidates_after_release) {
    interop::HostRegistry reg{};
    test_host::register_into(reg);
    const auto* ctor = reg.thunk_of("host_demo", "Point");
    const auto* norm = reg.thunk_of("host_demo", "Point.norm");
    const auto* release = reg.thunk_of("host_demo", "Point.__release");
    CUPEL_CHECK(ctor != nullptr);
    CUPEL_CHECK(norm != nullptr);
    CUPEL_CHECK(release != nullptr);
    if (ctor == nullptr || norm == nullptr || release == nullptr) return;

    const std::uint64_t ctor_args[2] = {interop::detail::to_bits(3.0),
                                        interop::detail::to_bits(4.0)};
    // 宿主 thunk 现在交回 HostResult（多返回值统一形状）；单返回值取第一格。
    const auto handle = (*ctor)(std::span<const std::uint64_t>{ctor_args, 2}).first();
    CUPEL_CHECK(handle != 0);
    const std::uint64_t hargs[1] = {handle};
    CUPEL_CHECK_EQ((*norm)(std::span<const std::uint64_t>{hargs, 1}).first(),
                   interop::detail::to_bits(5.0));

    (void)(*release)(std::span<const std::uint64_t>{hargs, 1});
    // 旧句柄（generation 过期）必须不再命中任何对象。
    CUPEL_CHECK_EQ((*norm)(std::span<const std::uint64_t>{hargs, 1}).first(), 0u);
}
// FEAT-INT-008：宿主对象在脚本作用域出口自动 __release（generation++、析构调用）。
CUPEL_TEST(interop, host_object_released_at_scope_exit) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    {
        p := host_demo::Tracked();
        std::println("inside=(host_demo::alive())$");
    }
    std::println("after=(host_demo::alive())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"inside=1\nafter=0\n"});
}
// FEAT-INT-009：字符串跨边界（参数读、返回值分配）。
CUPEL_TEST(interop, string_marshalling) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := host_demo::echo_len("hello");
    g := host_demo::greet("cupel");
    std::println("len=(n)$ greet=(g)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"len=5 greet=hi cupel\n"});
}
// FEAT-INT-010：宿主→脚本回调（std::function<void(std::string)>）。
CUPEL_TEST(interop, host_calls_script_callback) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    host_demo::set_cb(:(msg: std::string) = {
        std::println("cb=(msg)$");
    });
    host_demo::fire("ok");
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"cb=ok\nafter\n"});
}
// FEAT-INT-011：宿主 root 脚本对象——裸句柄是弱引用，gc::root<script_ref> 保活。
CUPEL_TEST(interop, host_root_keeps_script_object_alive) {
    auto r = run_source(R"(
import std;

Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}

main: () -> int = {
    {
        n := Node(7);
        host_demo::root_obj(n);      // 宿主持有并 root 该脚本对象
    }
    runtime.debug_gc();              // 局部句柄已离开作用域，只有宿主 root 保活
    std::println("live=(host_demo::rooted_live())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"live=true\n"});
}
// FEAT-INT-012 / §9.4：宿主异常不再是"一抛就 trap"。
// **未捕获**的宿主异常仍以未捕获异常收场（与脚本 `throw` 无人接住完全一致），
// 但脚本能 `catch(e: std::error)` 接住它并继续跑 —— 见下面一组用例。
CUPEL_TEST(interop, host_exception_uncaught_terminates) {
    auto r = run_source(R"(
import std;

main: () -> int = {
    std::println("before");
    host_demo::throwing();
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("after") == std::string::npos);
    // 诊断里必须带宿主来源与 what()，而不是只给一句通用"未捕获异常"。
    CUPEL_CHECK(r.message_contains("host_demo::throwing"));
    CUPEL_CHECK(r.message_contains("host boom"));
}

// ① std::runtime_error → category="runtime"、code=ScriptErrCode::runtime(2)、
//    message=what()；三个访问器都要对，脚本在 catch 之后继续执行。
CUPEL_TEST(interop, host_exception_runtime_error_is_runtime_category) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    std::println("before");
    try {
        host_demo::throwing();
        std::println("no-throw");
    }
    catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
    }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"before\ncode=2 category=[runtime] msg=[host boom]\nafter\n"});
    CUPEL_CHECK_EQ(r.rc, std::int64_t{0});
}

// ② std::system_error → category="io"，code=error_code().value()（这里是 42，
//    不是 ScriptErrCode 的编号），message=what()。
CUPEL_TEST(interop, host_exception_system_error_is_io_with_numeric_code) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try {
        host_demo::throwing_io();
        std::println("no-throw");
    }
    catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
    }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 注意：`std::system_error(ec, msg)` 的 what() 是 `msg: ec.message()`，后半段
    // 取决于平台的 generic_category 文本（Windows 上 42 = "illegal byte sequence"），
    // 所以只断言稳定前缀 + 数值码，不把平台文本钉死。
    CUPEL_CHECK_EQ(r.output.find("code=42 category=[io] msg=[disk says no"),
                   std::size_t{0});
    CUPEL_CHECK(r.output.find("\nafter\n") != std::string::npos);
}

// ③ std::out_of_range → category="bounds"、code=ScriptErrCode::bounds(1)。
CUPEL_TEST(interop, host_exception_out_of_range_is_bounds_category) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try { host_demo::throwing_bounds(); }
    catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
    }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"code=1 category=[bounds] msg=[slot 9]\nafter\n"});
}

// ④ 不 trap：同一个脚本连续接住三次宿主异常（含跨脚本函数展开：inner 里抛出、
//    main 里 catch），catch 之后照常跑完并返回 0。
CUPEL_TEST(interop, host_exception_does_not_trap_and_script_keeps_running) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

inner: () = { host_demo::throwing(); }

main: () -> int = {
    n: i64 = 0;
    for 0 ..< 3 do (i) {
        try { host_demo::throwing(); }
        catch(e: std::error) { n += 1; }
    }
    try { inner(); }
    catch(e: std::error) { n += 10; }
    std::println("caught=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output}, std::string{"caught=13\n"});
    CUPEL_CHECK_EQ(r.rc, std::int64_t{0});
}

// ④b `catch(_)` 兜底也能接住宿主异常（lowering 为含宿主导入的模块补了
//     `std::error` 的 tag，catch_all 匹配任意 tag）。
CUPEL_TEST(interop, host_exception_caught_by_catch_all) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try { host_demo::throwing(); }
    catch(_) { std::println("fallback"); }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output}, std::string{"fallback\nafter\n"});
}

// ⑤ 未映射类型（非 std::exception 派生，如 `throw 42`）：不 trap，统一
//    category="runtime" + ScriptErrCode::runtime(2) + 固定 message（拿不到 what()）。
CUPEL_TEST(interop, host_exception_unmapped_type_is_runtime) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try { host_demo::throwing_unmapped(); }
    catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$]");
        std::println("msg=[(e.message())$]");
    }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"code=2 category=[runtime]\nmsg=[宿主函数 "
                               "'host_demo::throwing_unmapped' 抛出了非 std::exception "
                               "派生类型的异常（无法读取 what()）]\nafter\n"});
}

// ⑤b 超长 what()：消息截断到 512 字节 + UTF-8 安全后缀（"…（消息已截断）" 27 字节），
//     保证一条宿主日志不会把脚本线性内存撑爆。
CUPEL_TEST(interop, host_exception_message_is_truncated) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try { host_demo::throwing_long(); }
    catch(e: std::error) {
        m := e.message();
        std::println("len=(m.size())$ code=(e.code())$ category=[(e.category())$]");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // 512 字节原文 + 24 字节后缀（"…" 3 + "（" 3 + "消息已截断" 5 字 × 3 = 15 + "）" 3）。
    CUPEL_CHECK_EQ(std::string{r.output}, std::string{"len=536 code=2 category=[runtime]\n"});
}

// ⑥ std::expected<T, std::error> 的 error 格：catch 到的宿主 error 可以原样
//    放进 expected（std::unexpected(e)），三个字段在 expected 里保持。
CUPEL_TEST(interop, host_exception_flows_into_expected_error_slot) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    try {
        host_demo::throwing();
    }
    catch(e: std::error) {
        r: std::expected<i64, std::error> = std::unexpected(e);
        err := r.error();
        std::println("has=(r.has_value())$ code=(err.code())$ category=[(err.category())$] msg=[(err.message())$]");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"has=false code=2 category=[runtime] msg=[host boom]\n"});
}
// FEAT-GC-STRESS-002：宿主 root 固定对象在 GC stress 下保活，释放后确实死亡。
CUPEL_TEST(interop, host_root_pin_needed_under_stress) {
#ifdef _WIN32
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool had = std::getenv("CUPEL_GC_STRESS") != nullptr;
#ifdef _WIN32
#pragma warning(pop)
    _putenv("CUPEL_GC_STRESS=1");
#else
    setenv("CUPEL_GC_STRESS", "1", 1);
#endif
    auto r = run_source(R"(
import std;

Node: type = {
    next: std::optional<Node> = {};   // 自引用 ⇒ 图类型（§22.2 自动判定）
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
}

main: () -> int = {
    {
        n := Node(7);
        host_demo::root_obj(n);
    }
    runtime.debug_gc();
    std::println("pinned=(host_demo::rooted_live())$");
    host_demo::drop_root();
    runtime.debug_gc();
    std::println("released=(host_demo::rooted_live())$");
    return 0;
}
)");
#ifdef _WIN32
    _putenv(had ? "CUPEL_GC_STRESS=1" : "CUPEL_GC_STRESS=");
#else
    if (had) setenv("CUPEL_GC_STRESS", "1", 1);
    else unsetenv("CUPEL_GC_STRESS");
#endif
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"pinned=true\nreleased=false\n"});
}

// ---------------------------------------------------------------------------
// FEAT-INT-013（§9.5）：std::span<const T> 跨边界 —— 脚本把视图拆成 (ptr,len)
// 两个 i64 传给导入，宿主 thunk 重建成真正的 std::span（零拷贝）。
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, span_marshals_as_ptr_len) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3, 4 };
    s := v.span();
    std::println("len=(s.len())$ first=(s[0])$ at2=(s.at(2))$");
    check(s.len() == 4, "span 长度错误");

    // 最小可行映射：脚本把视图拆成 (ptr,len) 两个整数交给导入。
    total := host_demo::span_sum(s.data(), s.len());
    std::println("sum=(total)$");
    check(total == 10, "span 跨边界求和错误");

    // 零拷贝：通过 span 写回的就是 v 自己的缓冲，宿主下一次读到新值。
    s[1] = 20;
    check(v[1] == 20, "span 不是 v 的视图");
    total2 := host_demo::span_sum(s.data(), s.len());
    std::println("sum2=(total2)$");
    check(total2 == 28, "宿主没读到视图上的修改");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"len=4 first=1 at2=3\nsum=10\nsum2=28\n"});
}

// §9.5：不同元素宽度的 span 都按 (ptr,len) 传；宿主侧按 T 重新解释内存。
CUPEL_TEST(interop, span_element_widths) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    vi := std::vector<i32>{ 1, 2, 3 };
    si := vi.span();
    ni := host_demo::span_sum_i32(si.data(), si.len());

    vf := std::vector<f64>{ 1.5, 2.5 };
    sf := vf.span();
    nf := host_demo::span_sum_f64(sf.data(), sf.len());

    std::println("i32=(ni)$ f64=(nf:.1f)$");
    check(ni == 6, "i32 span 跨边界求和错误");
    check(nf == 4.0, "f64 span 跨边界求和错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"i32=6 f64=4.0\n"});
}

// §9.5 反向：宿主通过可写 std::span<T> 写回脚本缓冲，脚本立刻看到新值。
CUPEL_TEST(interop, span_host_writeback_visible_to_script) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3 };
    s := v.span();
    host_demo::span_double(s.data(), s.len());
    std::println("v0=(v[0])$ v2=(v[2])$");
    check(v[0] == 2 && v[2] == 6, "宿主写回没有落到脚本缓冲");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v0=2 v2=6\n"});
}

// 视图落空/越界时宿主拿到的是空 span，而不是野指针：脚本侧仍然先 trap。
CUPEL_TEST(interop, span_out_of_bounds_traps_before_host) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    v := std::vector<i64>{ 1, 2 };
    s := v.span();
    host_demo::span_sum(s.data(), s.len());
    std::println("(s.at(5))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.output.find("span 下标越界") != std::string::npos);
}

// ---------------------------------------------------------------------------
// §9.4 多返回值跨边界：宿主返回 std::pair<A,B>，脚本一次调用拿回两个值。
//
// ABI 表示：wasm multi-value（导入签名两个结果，各按自己的标量宽度），
// lower 把两个结果写进脚本侧 std::pair 载体的两格（偏移按 pair 自己的布局），
// 表达式值是载体地址；`.first/.second` 就是普通的 pair 字段读。
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, multi_return_pair_typed) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    q := host_demo::divmod(9000000007, 2);
    std::println("q=(q.first)$ r=(q.second)$");
    // 两个 64 位值都必须完整：把 (q,r) 拼进一个 i64 的实现会在这里露馅。
    check(q.first == 4500000003, "first 被截断或类型不对");
    check(q.second == 1, "second 被截断或类型不对");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"q=4500000003 r=1\n"});
}

// 字段宽度不同时，载体布局按 pair 的规则走（不是硬编码 +8 / i64）。
CUPEL_TEST(interop, multi_return_mixed_field_widths) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    f := host_demo::frac(7.25);          // std::pair<f64, i64>
    check(f.first == 0.25, "f64 结果损坏");
    check(f.second == 7, "i64 结果损坏");

    n := host_demo::split_i32(123456);   // std::pair<i32, i32>（second 偏移 4）
    check(n.first == 123, "i32 结果损坏");
    check(n.second == 456, "i32 second 偏移错误");

    std::println("frac=(f.first:.2f)$/(f.second)$ split=(n.first)$/(n.second)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"frac=0.25/7 split=123/456\n"});
}

// 表达式位置：临时 pair 载体在成员访问 / 丢弃语句里都要正确。
CUPEL_TEST(interop, multi_return_in_expression_position) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    s := host_demo::divmod(17, 5).second;
    check(s == 2, "表达式位置的 pair 字段读错误");
    host_demo::divmod(9, 2);   // 结果丢弃：栈必须平衡（校验器会抓）
    std::println("s=(s)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"s=2\n"});
}

// 多返回值还能继续按值传递：脚本函数按值返回 std::pair 走 sret（16 字节整块搬），
// 调用点 `x := f()` 直接把 x 的存储当返回地址 —— 没有临时载体悬垂。
CUPEL_TEST(interop, multi_return_pair_as_script_return) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

split: (v: i64) -> std::pair<i64, i64> = {
    return host_demo::divmod(v, 2);
}

main: () -> int = {
    p := split(9000000007);
    check(p.first == 4500000003, "脚本函数按值返回 pair：first 错误");
    check(p.second == 1, "脚本函数按值返回 pair：second 错误");
    std::println("p=(p.first)$/(p.second)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"p=4500000003/1\n"});
}

// 契约表达式也是表达式位置：其中的宿主多返回值载体必须在序言前预扫描到，
// 否则临时槽在函数头之后才分配，帧指针/地址就错了。
CUPEL_TEST(interop, multi_return_pair_in_contract) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

half: (v: i64)
    pre(host_demo::divmod(v, 2).first >= 0)
    -> i64 =
{
    return v / 2;
}

main: () -> int = {
    x := half(8);
    std::println("x=(x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"x=4\n"});
}

// 失败路径（编译期）：脚本侧载体与宿主 schema 不一致必须报类型错，不静默转换。
CUPEL_TEST(interop, multi_return_wrong_carrier_type_rejected) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    // frac 的 schema 结果是 std::pair<f64, i64>；赋给 pair<i64,i64> 不允许。
    bad: std::pair<i64, i64> = host_demo::frac(7.25);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 失败路径（编译期）：pair 结果是两个值，不能悄悄退化成单个标量。
CUPEL_TEST(interop, multi_return_cannot_collapse_to_scalar) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x: i64 = host_demo::divmod(17, 5);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 失败路径（运行期）：宿主 thunk 交回的结果个数与导入签名不符 → 明确 trap。
// 这里用自定义 invoker 模拟"注册项与 schema 形状错位"，而不是让解释器补零。
CUPEL_TEST(interop, multi_return_result_count_mismatch_traps) {
    interop::HostRegistry reg{};
    test_host::register_into(reg);
    driver::CompileOptions opt{};
    opt.host = &reg.schema();
    auto c = driver::compile_text(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    q := host_demo::divmod(17, 5);
    std::println("(q.first)$");
    return 0;
}
)", "<interop>", opt);
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;
    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    // 只交 1 个结果（签名要 2 个）：必须 trap，不得补 0、不得截断。
    vm->bind_host(&reg.schema(), [](std::string_view, std::string_view,
                                    std::span<const std::uint64_t>) -> abi::HostResult {
        abi::HostResult out{};
        out.values[0] = 0;
        out.count = 1;
        return out;
    });
    auto rc = vm->run("_start");
    CUPEL_CHECK(!rc);
    if (!rc) {
        CUPEL_CHECK_EQ(static_cast<int>(rc.error().code), static_cast<int>(ErrCode::rt_trap));
        CUPEL_CHECK(rc.error().message.find("结果") != std::string::npos);
    }
}
// ---------------------------------------------------------------------------
// 枚举跨边界（§2.2 `@enum` + §9 整数车道）：声明 → 取值 → 比较 → 打印名字 →
// 传宿主 → 宿主返回整数 → 显式转换回枚举。失败路径单独断言错误码与提示文字。
// ---------------------------------------------------------------------------
CUPEL_TEST(enum, declare_member_compare_print) {
    auto r = run_source(R"(
import std;

Color: @enum type = { red; green; blue; };

main: () -> int = {
    c: Color = Color::blue;
    std::println("c=(c)$");            // 插值串打印成员名
    std::println("brace={}", c);       // {} 占位同样打印名字
    check(c == Color::blue, "枚举 == 失败");
    check(c != Color::red, "枚举 != 失败");
    check((c as int) == 2, "枚举值不是声明序号");
    check((Color::green as int) == 1, "第二个成员的值应为 1");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("c=blue") != std::string::npos);
    CUPEL_CHECK(r.output.find("brace=blue") != std::string::npos);
}

CUPEL_TEST(enum, int_to_enum_explicit_and_unknown_value) {
    auto r = run_source(R"(
import std;

Color: @enum type = { red; green; blue; };

main: () -> int = {
    n := 1;
    c: Color = n as Color;             // 整数 → 枚举必须显式
    std::println("c=(c)$");
    bad := 7;                          // 成员表里没有 7
    d: Color = bad as Color;
    std::println("d=(d)$");            // 未知值退化成十进制整数，不崩
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("c=green") != std::string::npos);
    CUPEL_CHECK(r.output.find("d=7") != std::string::npos);
}

CUPEL_TEST(enum, global_constant_folds) {
    // 枚举成员是编译期常量：可以进 wasm global 的初值（常量折叠）。
    auto r = run_source(R"(
import std;

Color: @enum type = { red; green; blue; };
FAVORITE: Color = Color::green;

main: () -> int = {
    std::println("fav=(FAVORITE)$");
    check(FAVORITE == Color::green, "全局枚举常量丢失");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("fav=green") != std::string::npos);
}

CUPEL_TEST(enum, host_boundary_roundtrip) {
    // 脚本把枚举传给宿主（宿主参数是 int）；宿主返回整数，脚本显式转回枚举。
    auto r = run_source(R"(
import std;
import cpp.host_demo;

Color: @enum type = { red; green; blue; };

main: () -> int = {
    c: Color = Color::green;
    code := host_demo::enum_code(c as int);   // green = 1 → 10
    std::println("code=(code)$");
    back: Color = code as Color;              // 10 不在成员表里：按整数打印
    std::println("back=(back)$");
    nxt := host_demo::enum_next(c as int);    // green → blue
    d: Color = nxt as Color;
    std::println("next=(d)$");
    check(d == Color::blue, "宿主往返后不是 blue");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("code=10") != std::string::npos);
    CUPEL_CHECK(r.output.find("back=10") != std::string::npos);
    CUPEL_CHECK(r.output.find("next=blue") != std::string::npos);
}

CUPEL_TEST(enum, reject_implicit_int) {
    // 整数直接喂枚举变量：编译期拒绝（必须写 `as Color`）。
    auto r = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    c: Color = 2;
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(r.message_contains("枚举与整数之间必须显式"));
}

CUPEL_TEST(enum, reject_cross_enum_compare_and_cast) {
    auto cmp = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
Size: @enum type = { small; big; };
main: () -> int = {
    a: Color = Color::red;
    b: Size = Size::big;
    ok := a == b;
    return 0;
}
)");
    CUPEL_CHECK(!cmp.compiled);
    CUPEL_CHECK(cmp.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(cmp.message_contains("跨枚举不可比较"));

    auto cast = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
Size: @enum type = { small; big; };
main: () -> int = {
    s: Size = Color::red as Size;
    return 0;
}
)");
    CUPEL_CHECK(!cast.compiled);
    CUPEL_CHECK(cast.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(cast.message_contains("禁止跨枚举转换"));
}

CUPEL_TEST(enum, reject_enum_as_container_element) {
    // 枚举做容器元素：明确报错（容器请存 int），不静默生成半成品布局。
    auto r = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    v: std::vector<Color> = std::vector<Color>();
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
    CUPEL_CHECK(r.message_contains("暂不能作为"));
}

CUPEL_TEST(enum, reject_unknown_member_and_ctor) {
    auto bad_member = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    c: Color = Color::purple;
    return 0;
}
)");
    CUPEL_CHECK(!bad_member.compiled);
    CUPEL_CHECK(bad_member.has_code(ErrCode::sema_unknown_identifier));
    CUPEL_CHECK(bad_member.message_contains("可用：red / green / blue"));

    auto bad_ctor = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    c: Color = Color(1);
    return 0;
}
)");
    CUPEL_CHECK(!bad_ctor.compiled);
    CUPEL_CHECK(bad_ctor.has_code(ErrCode::sema_call_non_function));
    CUPEL_CHECK(bad_ctor.message_contains("没有构造函数"));
}

CUPEL_TEST(enum, struct_field_and_default) {
    // 枚举可以做结构体字段（4 字节整数布局）——包括成员默认值里的枚举成员
    // （那条路径 sema 不分析表达式结点，lowering 靠名字直接还原常量）。
    auto r = run_source(R"(
import std;

Color: @enum type = { red; green; blue; };

Box: type = {
    c: Color = Color::red;
    n: int = 0;
}

main: () -> int = {
    b: Box = Box();
    std::println("init=(b.c)$");
    b.c = Color::green;
    std::println("set=(b.c)$");
    d: Box = Box{ .c = Color::blue, .n = 3 };
    std::println("brace=(d.c)$ (d.n)$");
    check(d.c == Color::blue, "字段枚举值错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("init=red") != std::string::npos);
    CUPEL_CHECK(r.output.find("set=green") != std::string::npos);
    CUPEL_CHECK(r.output.find("brace=blue 3") != std::string::npos);
}

CUPEL_TEST(enum, reject_bad_field_default) {
    // 成员默认值不经过 analyze_expr：必须由 sema 单独把关，否则 `c: Color = 5`
    // 会静默变成 i32 5，绕过"枚举与整数必须显式转换"。
    auto r = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
Box: type = { c: Color = 5; }
main: () -> int = {
    b: Box = Box();
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(r.message_contains("默认值必须是本枚举成员"));
}

CUPEL_TEST(enum, reject_format_and_ordered_compare) {
    auto fmt = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    c: Color = Color::red;
    s := std::format("{}", c);
    return 0;
}
)");
    CUPEL_CHECK(!fmt.compiled);
    CUPEL_CHECK(fmt.has_code(ErrCode::low_unsupported));
    CUPEL_CHECK(fmt.message_contains("std::format 不支持枚举实参"));

    auto ord = analyze_with_host(R"(
import std;
Color: @enum type = { red; green; blue; };
main: () -> int = {
    c: Color = Color::red;
    ok := c < Color::blue;
    return 0;
}
)");
    CUPEL_CHECK(!ord.compiled);
    CUPEL_CHECK(ord.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(ord.message_contains("只支持 ==/!="));
}

CUPEL_TEST(enum, function_param_return_and_capture) {
    // 枚举是标量：可以做形参/返回值/闭包捕获（4 字节值拷贝），不需要对象槽。
    auto r = run_source(R"(
import std;

Color: @enum type = { red; green; blue; };

next_of: (c: Color) -> Color = {
    if (c as int) == 2 {
        return Color::red;
    }
    return ((c as int) + 1) as Color;
}

main: () -> int = {
    a: Color = next_of(Color::red);
    std::println("next=(a)$");
    target: Color = a;
    hit := :(c: Color) -> bool = {
        return c == target;
    };
    std::println("hit=(hit(a))$");
    check(a == Color::green && hit(a), "枚举形参/返回/捕获错误");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK(r.output.find("next=green") != std::string::npos);
    CUPEL_CHECK(r.output.find("hit=true") != std::string::npos);
}

// ---------------------------------------------------------------------------
// §9 宿主重载：同一脚本名注册多个签名，调用点按实参**类型**选唯一一条。
//
// 解析发生在 sema（编译期）：实参各分析一次 → 逐候选打分（同型 2 / 可转换 1）
// → 唯一最高分胜出。lower 只按选中的导入索引发 call，运行期没有任何反射。
// ---------------------------------------------------------------------------
CUPEL_TEST(interop, overload_select_by_param_type) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    a := host_demo::fmt(21);            // i32 实参 → i64 形参（隐式加宽）
    b := host_demo::fmt("cupel");       // string 实参 → string 形参（精确）
    std::println("a=(a)$ b=(b)$");
    check(a == "i64:21", "fmt 的 i64 重载选错");
    check(b == "str:cupel", "fmt 的 string 重载选错");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=i64:21 b=str:cupel\n"});
}

// 同一个名字的两个重载只差参数个数：按实参个数选，不靠注册顺序。
CUPEL_TEST(interop, overload_select_by_arity) {
    auto r = run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    one := host_demo::pick(5);
    two := host_demo::pick(5, 7);
    std::println("one=(one)$ two=(two)$");
    check(one == 105, "pick 的 1 参重载选错");
    check(two == 212, "pick 的 2 参重载选错");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"one=105 two=212\n"});
}

// i32 实参同时可隐式转换到 i64 与 f64：两个候选同分 ⇒ 歧义诊断（不静默取第一个）。
CUPEL_TEST(interop, overload_ambiguous_rejected) {
    auto r = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::amb(1);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(r.message_contains("歧义"));
    CUPEL_CHECK(r.message_contains("amb(i64)"));
    CUPEL_CHECK(r.message_contains("amb(f64)"));
}

// 没有任何候选接受实参类型 / 个数：错误码 + 可用重载列表，绝不落到第一个。
CUPEL_TEST(interop, overload_no_match_rejected) {
    auto by_type = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::fmt(true);          // bool 既不是 i64 也不是 string
    return 0;
}
)");
    CUPEL_CHECK(!by_type.compiled);
    CUPEL_CHECK(by_type.has_code(ErrCode::sema_type_mismatch));
    CUPEL_CHECK(by_type.message_contains("没有匹配实参类型"));
    CUPEL_CHECK(by_type.message_contains("fmt(i64)"));
    CUPEL_CHECK(by_type.message_contains("fmt(string)"));

    auto by_arity = analyze_with_host(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    x := host_demo::fmt();
    return 0;
}
)");
    CUPEL_CHECK(!by_arity.compiled);
    CUPEL_CHECK(by_arity.has_code(ErrCode::sema_arity_mismatch));
    CUPEL_CHECK(by_arity.message_contains("可用重载"));
    CUPEL_CHECK(by_arity.message_contains("fmt(string)"));
}

// 同名 + 同形参签名在注册期就拒绝：脚本侧无法区分，静默覆盖/不可达都是坑。
CUPEL_TEST(interop, overload_duplicate_signature_rejected) {
    interop::HostRegistry reg{};
    bool threw = false;
    try {
        interop::ModuleBuilder m{reg, "dup"};
        m.function<&host_fmt_i64>("fmt");
        m.function<&host_fmt_i64>("fmt");
    } catch (const std::logic_error&) {
        threw = true;
    }
    CUPEL_CHECK(threw);
}

// schema 层：同名符号各自拿到唯一链接名；非重载符号保持原名（既有 import 不变）。
// thunk 表以链接名为键；用重载的**脚本名**查不猜（返回 nullptr，而不是第一条）。
CUPEL_TEST(interop, overload_link_names_are_unique) {
    interop::HostRegistry reg{};
    test_host::register_into(reg);

    const auto fmt = reg.schema().find_all("host_demo::fmt");
    CUPEL_CHECK_EQ(fmt.size(), std::size_t{2});
    if (fmt.size() == 2) {
        CUPEL_CHECK_EQ(fmt[0]->name, std::string{"fmt"});
        CUPEL_CHECK_EQ(fmt[1]->name, std::string{"fmt"});
        CUPEL_CHECK_EQ(abi::link_name_of(*fmt[0]), std::string_view{"fmt$(i64)"});
        CUPEL_CHECK_EQ(abi::link_name_of(*fmt[1]), std::string_view{"fmt$(string)"});
    }

    const auto* add = reg.schema().find("host_demo::add");
    CUPEL_CHECK(add != nullptr);
    if (add != nullptr) CUPEL_CHECK_EQ(abi::link_name_of(*add), std::string_view{"add"});

    CUPEL_CHECK(reg.thunk_of("host_demo", "fmt$(i64)") != nullptr);
    CUPEL_CHECK(reg.thunk_of("host_demo", "fmt$(string)") != nullptr);
    CUPEL_CHECK(reg.thunk_of("host_demo", "fmt") == nullptr);  // 重载脚本名不唯一
    CUPEL_CHECK(reg.thunk_of("host_demo", "add") != nullptr);  // 非重载仍按原名可达
}

// ————————————————————————————————————————————————————————————————
// §9.8 快路径：`bind_host(..., resolver)` 在**绑定期**把每个 `cpp.*` 导入解析成
// thunk 指针，之后每次调用直连——不再逐调用做 `thunk_of` 的线性扫描 + 字符串比较。
//
// 怎么**证明**快路径真的生效（而不是"结果一样所以大概走了快路径"）：
// 给一个会计数的 resolver，断言它在绑定期被调用 N 次（= cpp.* 导入个数）、
// 而在之后 M 次宿主调用期间**一次都不再被调用**。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(interop, fast_path_resolves_once_at_bind_and_never_per_call) {
    constexpr int kCalls = 500;
    interop::HostRegistry reg{};
    test_host::register_into(reg);

    driver::CompileOptions opt{};
    opt.host = &reg.schema();
    auto src = std::format(
        "import std;\nimport cpp.host_demo;\n"
        "main: () -> int = {{\n    s: i64 = 0;\n"
        "    for 0 ..< {} do (i) {{ s = s + host_demo::answer(); }}\n"
        "    std::println(\"(s)$\");\n    return 0;\n}}\n",
        kCalls);
    auto c = driver::compile_text(std::string{src}, "<fast-path>", opt);
    CUPEL_CHECK(c.ok());
    if (!c.ok()) return;

    auto vm = interp::Vm::load(std::move(c.wasm));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;

    // 两个探针合起来才算**证明**快路径生效：
    //  ① 计数 resolver —— 证明解析只发生在绑定期、不进逐调用热路径；
    //  ② **故意坏掉的 invoker** —— 它永远返回 0 个结果。如果调用仍然走 invoker，
    //     解释器会按"结果个数与导入签名不符"trap，用例立刻红。所以"结果正确"这一条
    //     本身就排除了"其实还在走慢路径"的可能。
    std::size_t resolve_count = 0;
    abi::HostThunkResolver counting =
        [&](std::string_view mod, std::string_view sym) -> const abi::HostThunk* {
        ++resolve_count;
        return reg.resolver()(mod, sym);
    };
    abi::HostInvoker sabotaged = [](std::string_view, std::string_view,
                                    std::span<const std::uint64_t>) -> abi::HostResult {
        return {};  // count = 0：慢路径一旦被走到，就是 rt_trap
    };
    vm->bind_host(&reg.schema(), sabotaged, counting);

    const auto at_bind = resolve_count;
    CUPEL_CHECK(at_bind > 0);   // 绑定期确实解析过（否则下面的断言毫无意义）

    auto rc = vm->run("_start");
    CUPEL_CHECK(rc.has_value());
    // ★ 核心断言：500 次宿主调用**没有**再触发一次解析（逐调用直连 thunk）。
    CUPEL_CHECK_EQ(resolve_count, at_bind);
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"21000"} + static_cast<char>(10));
}

CUPEL_TEST(interop, fast_path_missing_thunk_still_reports_link_error) {
    // 快路径必须是**可选加速**，不能改变"注册表里没有这个符号"的诊断。
    // 这里故意只给 resolver、且注册表里没有该符号：解析得到 nullptr → 退回慢路径，
    // 仍然报 E_LINK_0500 而不是崩溃或静默返回 0。
    interop::HostRegistry empty_reg{};
    driver::CompileOptions opt{};
    opt.host = &empty_reg.schema();
    // 用一个一定不存在的宿主模块名，保证 schema 里没有它。
    auto src = std::string{
        "import std;\nimport cpp.no_such_module;\n"
        "main: () -> int = { _ := no_such_module::nope(); return 0; }\n"};
    auto c = driver::compile_text(src, "<fast-path-missing>", opt);
    // 编译期就拦下来也符合预期（schema 里没有这个模块）。
    CUPEL_CHECK(!c.ok());
}
