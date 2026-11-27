// 语言级异常语义（§23）：throw/catch 顺序、兜底、展开析构、重抛身份、未捕获诊断。
// 这些用例跑的是"源码 → 编译 → VM 执行 → stdout/退出码"的完整通路（§1.3），
// 因为展开与 catch 落点只有在真跑的时候才看得出来。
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
    auto c = driver::compile_text(std::string{src}, "<exc>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    out.output = std::string{vm->output()};
    return out;
}

/// 同上，但带编译选项（`--checked-bounds` 插桩等）。
[[nodiscard]] auto run_source_with(std::string_view src, driver::CompileOptions co) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<exc-opt>", co);
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    out.output = std::string{vm->output()};
    return out;
}

}  // namespace

// §23.1 throw(x) / catch(e: T)：标量载荷走 tag 参数，捕获变量拿到原值。
// 注意 tag 是**按静态类型**分配的（i32 字面量与 i64 是两个 tag），catch 必须写同一个类型。
CUPEL_TEST(exc, throw_and_catch_scalar) {
    auto r = run_source(R"(
main: () -> int = {
    v: i64 = 42;
    try { throw(v); }
    catch(e: i64) { std::println("caught (e)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"caught 42\n"});
}

// §23.4 catch 子句按**书写顺序**匹配第一个 tag，先写 i64 就先接 i64。
CUPEL_TEST(exc, catch_clauses_match_in_source_order) {
    auto r = run_source(R"(
main: () -> int = {
    try { throw(7); }
    catch(e: i32) { std::println("int branch (e)$"); }
    catch(_) { std::println("catch all"); }
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"int branch 7\n"});
}

// §23.1 catch(_)：兜底分支接住任何 tag（含字符串载荷）。
CUPEL_TEST(exc, catch_all_takes_string_payload) {
    auto r = run_source(R"(
main: () -> int = {
    try { throw("boom"); }
    catch(_) { std::println("fallback"); }
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"fallback\n"});
}

// §23.4 栈展开：throw 穿过两个作用域，两层的析构都要按 LIFO 跑完才进 catch。
CUPEL_TEST(exc, dtors_run_in_lifo_order_during_unwind) {
    auto r = run_source(R"(
Guard: @value type = {
    name: std::string = "";
    operator=: (out this, n: std::string) = { name = n; }
    operator=: (move this) = { std::println("dtor (name)$"); }
}

nested: () = {
    a := Guard("outer");
    b := Guard("inner");
    throw(1);
}

main: () -> int = {
    try { nested(); }
    catch(e: i32) { std::println("caught"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"dtor inner\ndtor outer\ncaught\n"});
}

// §23.1 rethrow()：载荷原样再抛一次，异常对象身份不变（同值同址）。
CUPEL_TEST(exc, rethrow_preserves_payload_identity) {
    auto r = run_source(R"(
inner: () = {
    try { throw(99); }
    catch(e: i32) {
        std::println("inner saw (e)$");
        rethrow();
    }
}

main: () -> int = {
    try { inner(); }
    catch(e: i32) { std::println("outer saw (e)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"inner saw 99\nouter saw 99\n"});
}

// §23.1 cppfront 明文禁止裸 `throw x;`：必须带括号（负向用例，断言错误码而非文案）。
CUPEL_TEST(exc, bare_throw_is_rejected) {
    auto r = run_source("main: () = {\n    throw 1;\n}\n");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::syn_expected_token));
}

// §23.7 未捕获异常必须报运行时错误（不是静默退出，也不是 trap 崩溃）。
CUPEL_TEST(exc, uncaught_exception_reports_runtime_error) {
    auto r = run_source("main: () = {\n    throw(5);\n}\n");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(!r.diagnostics.empty());
}

// §23.5 双通道：expected 走返回值（无 try），同一个函数里 throw 仍走异常通道。
CUPEL_TEST(exc, expected_value_and_error_channels) {
    auto r = run_source(R"(
read_port: (s: std::string) -> std::expected<i64, std::string> = {
    if s == "http" { return 80; }
    return std::unexpected("unknown: " + s);
}

main: () -> int = {
    ok := read_port("http");
    bad := read_port("gopher");
    if ok.has_value() { std::println("ok (ok.value())$"); }
    if bad.has_value() == false { std::println("err (bad.error())$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"ok 80\nerr unknown: gopher\n"});
}

// §2.1 指定初始化：字段按名字落位，未点名的字段保留默认成员值。
CUPEL_TEST(exc, designated_init_fills_named_fields) {
    auto r = run_source(R"(
Point: @value type = {
    x: i64 = 1;
    y: i64 = 2;
}

main: () -> int = {
    p := Point{ .y = 9 };
    std::println("(p.x)$,(p.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1,9\n"});
}

// §2.1 `T{}` 值初始化：零初始化 + 成员默认值（与 `T()` 同义，但写成花括号）。
CUPEL_TEST(exc, value_init_with_empty_braces_uses_member_defaults) {
    auto r = run_source(R"(
P: @value type = {
    x: i64 = 7;
    y: i64 = 8;
}

main: () -> int = {
    p := P{};
    std::println("(p.x)$,(p.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7,8\n"});
}

// §6.3 模块级变量：可变 wasm global，跨函数累加（v0.1 只有一份，线程私有留给 §6.4）。
CUPEL_TEST(exc, global_variable_accumulates_across_calls) {
    auto r = run_source(R"(
counter: i64 = 0;
bump: () = { counter += 2; }

main: () -> int = {
    bump();
    bump();
    std::println("counter=(counter)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"counter=4\n"});
}

// §2.1 用户类型 inout：按地址传，写回天然成立（标量 inout 才需要多值返回）。
CUPEL_TEST(exc, inout_user_type_writes_back) {
    auto r = run_source(R"(
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
}
scale: (inout v: Vec2, k: f64) = { v.x *= k; v.y *= k; }

main: () -> int = {
    a := Vec2{ .x = 3.0, .y = 4.0 };
    scale(a, 2.0);
    std::println("(a.x)$,(a.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"6,8\n"});
}

// §2.1 @value 生成的 <=>：成员逐个字典序比较，第一个不等的成员决定结果。
CUPEL_TEST(exc, value_three_way_comparison_is_memberwise) {
    auto r = run_source(R"(
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
}

main: () -> int = {
    a := Vec2{ .x = 3.0, .y = 4.0 };
    b := Vec2{ .x = 1.0, .y = 2.0 };
    if a < b { std::println("lt"); }
    if a > b { std::println("gt"); }
    if a == a { std::println("eq"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"gt\neq\n"});
}

// §15.4 sret：wasm MVP 只有一个返回值，按值返回聚合要靠"调用者给目的地址"。
// 调用点是 `x := f()` 时直接把 x 的存储交给 f（NRVO），没有临时对象、没有搬移。
CUPEL_TEST(exc, sret_returns_aggregate_by_value) {
    auto r = run_source(R"(
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
}
make_vec: (x: f64, y: f64) -> Vec2 = {
    return Vec2{ .x = x, .y = y };
}

main: () -> int = {
    a := make_vec(3.0, 4.0);
    std::println("(a.x)$,(a.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"3,4\n"});
}

// 表达式体（无 return）的 sret：最后一条表达式就是"写到目的地址"的值。
CUPEL_TEST(exc, sret_expression_body_writes_through) {
    auto r = run_source(R"(
Vec2: @value type = {
    x: f64 = 0.0;
    y: f64 = 0.0;
}
origin: () -> Vec2 = Vec2{ .x = 1.0, .y = 2.0 };

main: () -> int = {
    o := origin();
    std::println("(o.x)$,(o.y)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1,2\n"});
}

// §8 std::vector<T>：帧内只有 {ptr,len,cap}，元素本体在宿主堆上。
CUPEL_TEST(exc, vector_push_back_and_size) {
    auto r = run_source(R"(
P: @value type = { id: i64 = 0; }

main: () -> int = {
    xs := std::vector<P>();
    std::println("empty=(xs.size())$");
    xs.push_back(P{ .id = 1 });
    xs.push_back(P{ .id = 2 });
    xs.push_back(P{ .id = 3 });
    std::println("size=(xs.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"empty=0\nsize=3\n"});
}

// §8 + §22.7：容器析构时逐元素调用用户析构 ⇒ 构造数必然等于析构数（RAII 可观测定义）。
CUPEL_TEST(exc, vector_destroys_elements_at_scope_exit) {
    auto r = run_source(R"(
ctors: i64 = 0;
dtors: i64 = 0;
T: type = {
    id: i64 = 0;
    operator=: (out this) = { id = 0; ctors += 1; }
    operator=: (out this, that) = { id = that.id; ctors += 1; }
    operator=: (move this) = { dtors += 1; }
}

main: () -> int = {
    {
        xs := std::vector<T>();
        xs.push_back(T{});
        xs.push_back(T{});
    }
    std::println("(ctors)$==(dtors)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"4==4\n"});
}

// 实参位置的构造（`f(T())`）：需要一个帧内临时对象，不能只允许出现在声明里。
CUPEL_TEST(exc, ctor_in_argument_position) {
    auto r = run_source(R"(
P: @value type = { id: i64 = 7; }

main: () -> int = {
    xs := std::vector<P>();
    xs.push_back(P());
    std::println("size=(xs.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"size=1\n"});
}

// ---------------------------------------------------------------------------
// 用户类型载荷的三条抛法（回归：这三条曾经都编出非法产物）
//
// 病根不在 throw 本身，而在**导入预扫描漏了 alloc**：`rt_index_` 的默认值是 0，
// 而 0 是合法 funcidx（print_str）。于是"throw 用户类型 → 装箱 → alloc"这一路
// 悄悄调到了 print_str，产物在几十行之外报"栈类型不符"。
// 两条修正：rt_index_ 初值填 kNoImport（漏登记当场变成可读诊断）+ 预扫描登记 alloc。
// ---------------------------------------------------------------------------
CUPEL_TEST(exc, throw_user_payload_from_brace_init) {
    auto r = run_source(R"(
import std;

Err: @value type = { code: i32 = 0; }

main: () -> int = {
    try {
        throw(Err{ .code = 9 });
    }
    catch(e: Err) {
        std::println("caught: (e.code)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"caught: 9\n"});
}

CUPEL_TEST(exc, throw_user_payload_in_void_function) {
    auto r = run_source(R"(
import std;

Err: @value type = { what: std::string = ""; }

nested: () = {
    throw(Err{ .what = "nested fail" });
}

main: () -> int = {
    try {
        nested();
    }
    catch(e: Err) {
        std::println("caught: (e.what)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"caught: nested fail\n"});
}

// 表达式位置的 sret 调用（`throw(f())` / `g(f())`）需要调用者提供帧内存储。
// 这条曾经报"local_get 局部索引越界"：局部声明必须在函数头一次给全，
// 而降级期才现加的槽没有出现在函数头里。
CUPEL_TEST(exc, throw_call_returning_user_type) {
    auto r = run_source(R"(
import std;

Err: @value type = { code: i32 = 0; }

make_err: () -> Err = { return Err{ .code = 9 }; }

main: () -> int = {
    try {
        throw(make_err());
    }
    catch(e: Err) {
        std::println("caught: (e.code)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"caught: 9\n"});
}

CUPEL_TEST(exc, sret_call_in_argument_position) {
    auto r = run_source(R"(
import std;

Err: @value type = { code: i32 = 0; }

make_err: () -> Err = { return Err{ .code = 7 }; }
take: (e: Err) -> i32 = { return e.code; }

main: () -> int = {
    std::println("code = (take(make_err()))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"code = 7\n"});
}

// §22.11：容器整体拷贝是**深拷贝**，不是共享同一份元素缓冲。
CUPEL_TEST(exc, vector_whole_copy_is_deep) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    v := std::vector<i64>{ 1, 2, 3 };
    w := v;
    v[0] = 9;
    std::println("w0=(w[0])$ wsize=(w.size())$ v0=(v[0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"w0=1 wsize=3 v0=9\n"});
}

// 嵌套容器的整体拷贝要递归克隆内层缓冲，不能只搬 12 字节头。
CUPEL_TEST(exc, nested_vector_whole_copy_is_deep) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    inner := std::vector<i64>{ 1, 2 };
    a: std::vector<std::vector<i64>> = ();
    a.push_back(inner);
    b := a;
    a[0][0] = 9;
    std::println("b00=(b[0][0])$ a00=(a[0][0])$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"b00=1 a00=9\n"});
}

// §23.4 try 体**自己**作用域里的对象：异常跳进 handler 时没有作用域出口可走，
// 必须由 handler 入口补一次逆序销毁。曾经的缺陷是只有跨函数展开才析构，
// 同一个 try 体里声明的对象被整段跳过。
CUPEL_TEST(exc, dtors_of_try_body_run_before_handler) {
    auto r = run_source(R"(
import std;
Res: @value type = {
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
    operator=: (move this) = { std::println("dtor (id)$"); }
}

main: () -> int = {
    a := Res(9);
    try {
        b := Res(1);
        c := Res(2);
        throw("boom");
    }
    catch(e: std::string) { std::println("caught (e)$"); }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    // c 先于 b（LIFO），且两者都在 handler 之前；a 不在 try 体内，活到函数出口
    CUPEL_CHECK_EQ(r.output, std::string{"dtor 2\ndtor 1\ncaught boom\nafter\ndtor 9\n"});
}

// §23.4 catch 变量自己也有清理责任：handler 结束就该析构。
// 放在循环里最能看出来——每轮重新绑定同一个槽，析构必须每轮各一次。
CUPEL_TEST(exc, catch_variable_is_destroyed_at_handler_exit) {
    auto r = run_source(R"(
import std;
Err: @value type = {
    code: i64 = 0;
    operator=: (out this, c: i64) = { code = c; }
    operator=: (move this) = { std::println("dtor err (code)$"); }
}

main: () -> int = {
    i: i64 = 0;
    while i < 2 {
        try { throw(Err(i)); }
        catch(e: Err) { std::println("caught (e.code)$"); }
        i += 1;
    }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"caught 0\ndtor err 0\ncaught 1\ndtor err 1\nafter\n"});
}

// §23.4 嵌套 try + 重抛：每一层只销毁"属于自己 try 体"的对象，
// 既不能提前销毁外层的，也不能把内层已经销毁的再销毁一次。
CUPEL_TEST(exc, nested_try_destroys_only_its_own_scope) {
    auto r = run_source(R"(
import std;
Res: @value type = {
    id: i64 = 0;
    operator=: (out this, i: i64) = { id = i; }
    operator=: (move this) = { std::println("dtor (id)$"); }
}

deep: () = {
    z := Res(30);
    throw("deep");
}

main: () -> int = {
    a := Res(10);
    try {
        b := Res(20);
        try { deep(); }
        catch(e: std::string) { std::println("inner caught (e)$"); throw("re"); }
    }
    catch(e: std::string) { std::println("outer caught (e)$"); }
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"dtor 30\ninner caught deep\ndtor 20\nouter caught re\nafter\ndtor 10\n"});
}

// ERR-EXPECTED-001（补充）：expected.value_or 的有值/错误两分支。
CUPEL_TEST(exc, expected_value_or) {
    auto r = run_source(R"(
import std;
f: (ok: bool) -> std::expected<i64, std::string> = {
    if ok { return 5; }
    return std::unexpected("e");
}
main: () -> int = {
    a := f(true).value_or(9);
    b := f(false).value_or(9);
    std::println("a=(a)$ b=(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=5 b=9\n"});
}
// ERR-EXPECTED-001（补充）：value()/error() 用错通道时 trap。
CUPEL_TEST(exc, expected_wrong_channel_traps) {
    auto good = run_source(R"(
import std;
f: (ok: bool) -> std::expected<i64, std::string> = {
    if ok { return 5; }
    return std::unexpected("e");
}
main: () -> int = {
    std::println("(f(true).value())$ (f(false).error())$");
    return 0;
}
)");
    CUPEL_CHECK(good.compiled);
    CUPEL_CHECK(good.ran);
    CUPEL_CHECK_EQ(good.output, std::string{"5 e\n"});

    auto bad = run_source(R"(
import std;
f: (ok: bool) -> std::expected<i64, std::string> = {
    if ok { return 5; }
    return std::unexpected("e");
}
main: () -> int = {
    a := f(false).value();
    std::println("(a)$");
    return 0;
}
)");
    CUPEL_CHECK(bad.compiled);
    CUPEL_CHECK(!bad.ran);
}
// FEAT-PANIC-001：panic([msg]) 打印消息后终止（运行时失败）。
CUPEL_TEST(exc, panic_terminates) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    std::println("before");
    panic("boom");
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
}
// FEAT-ERR-BT-001：panic/trap 的逻辑回溯（帧索引）。
CUPEL_TEST(exc, panic_backtrace_frames) {
    auto r = run_source(R"(
import std;
boom: () = { panic("boom"); }
main: () -> int = { boom(); return 0; }
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(!r.diagnostics.empty());
    if (r.diagnostics.empty()) return;
    const auto& msg = r.diagnostics.front().message;
    CUPEL_CHECK(msg.find("at boom") != std::string::npos);
    CUPEL_CHECK(msg.find("at main") != std::string::npos);
}

// —— 脚本侧 std::error 的错误码/分类（§10 错误模型）——
// 期望值来自 modules/cupel.core.types.cppm 的 ScriptErrCode：
// user=0 / bounds=1 / runtime=2 / io=3 / parse=4。

// 运行时插桩产生的越界 error：分类 "bounds"、码 ScriptErrCode::bounds（1），
// message 与 v0.22 完全一致（既有用例 assert 过那句原文）。
CUPEL_TEST(err, error_code_bounds_from_checked_bounds) {
    driver::CompileOptions co{};
    co.lower.checked_bounds = true;
    auto r = run_source_with(R"(
import std;
main: () -> int = {
    v := std::vector<i64>();
    v.push_back(1);
    try {
        x := v[5];
        std::println("no-throw=(x)$");
    } catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
    }
    return 0;
}
)",
                            co);
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"code=1 category=[bounds] msg=[vector 下标越界（--checked-bounds "
                               "插桩，可被 catch(e: std::error) 捕获）]\n"});
}

// 用户 throw 的 error：码与分类都由用户给定，message() 行为不变。
CUPEL_TEST(err, error_code_user_throw_carries_code_and_category) {
    auto r = run_source(R"(
import std;
fail: () = {
    throw(std::error{ .code = 7, .category = "io", .message = "boom" });
}
main: () -> int = {
    try {
        fail();
        std::println("no-throw");
    } catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
        // 直接打印 error 打印的是消息（v0.22 观感不变），不是句柄数字。
        std::println("direct=[(e)$]");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"code=7 category=[io] msg=[boom]\ndirect=[boom]\n"});
}

// 旧形态：只给 message 的 std::error → 码 0、分类 "user"（不破坏 v0.22 的写法）。
CUPEL_TEST(err, error_code_message_only_defaults_to_user) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    try {
        throw(std::error{ .message = "just a message" });
    } catch(e: std::error) {
        std::println("code=(e.code())$ category=[(e.category())$] msg=[(e.message())$]");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"code=0 category=[user] msg=[just a message]\n"});
}

// 旧形态（v0.22 的真实用法）：expected<T, std::error> + std::unexpected("msg")。
// string 隐式变成 std::error 只允许在这一个位置（sema 的白名单），且必须补
// code=0 / category="user"。
CUPEL_TEST(err, error_code_expected_unexpected_string_legacy) {
    auto r = run_source(R"(
import std;
fail: () -> std::expected<i64, std::error> = {
    return std::unexpected("bad");
}
main: () -> int = {
    e := fail();
    err := e.error();
    std::println("has=(e.has_value())$ code=(err.code())$ category=[(err.category())$] msg=[(err.message())$]");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(std::string{r.output},
                   std::string{"has=false code=0 category=[user] msg=[bad]\n"});
}

// 回归：`expected<T,E>` 作为**局部声明**（函数本身不返回 expected）时，lowering 也需要
// 一个 scratch 暂存箱句柄。旧实现只在 `return_stmt` 预留，于是"循环体内声明一次 expected"
// 会直接报内部错误 `E_WASM_0304 局部索引越界`——那种错误用户根本无从下手。
CUPEL_TEST(err, expected_local_decl_needs_scratch) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n: i64 = 0;
    for 0 ..< 10 do (i) {
        e: std::expected<i64, std::string> = std::unexpected("bad");
        if !e.has_value() { n += 1; }
        g: std::expected<i64, std::string> = std::unexpected("no");
        if g.has_value() { n += 100; }
    }
    std::println("n=(n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=10"} + char(10));
    // 记账归位（期望箱进第三本账）由 gc.three_accounts_repartition 覆盖，这里只验语义。
}
