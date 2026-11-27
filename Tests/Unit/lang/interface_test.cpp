// 动态多态（§2.1 @interface / §8 方法表 / §22 FEAT-VAL-005 unique_ptr）。
// 这些用例同样跑"源码 → 编译 → VM 执行"的完整通路：方法表的槽号、虚析构的落点、
// 容器逐元素析构的次序，全都只有真跑一遍才看得见。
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
    auto c = driver::compile_text(std::string{src}, "<iface>");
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

// FEAT-IFACE-001/002/003：接口 + `this: Base` + `override this`，
// 通过基类引用派发到派生实现（槽号 = 接口里虚函数的声明顺序）。
CUPEL_TEST(iface, virtual_dispatch_through_base) {
    auto r = run_source(R"(
Shape: @interface type = {
    name: (this) -> std::string;
    area: (this) -> f64;
}
Circle: type = {
    this: Shape = ();
    r: f64 = 0.0;
    operator=: (out this, radius: f64) = { r = radius; }
    name: (override this) -> std::string = { return "circle"; }
    area: (override this) -> f64 = { return 3.0 * r * r; }
}
Rect: type = {
    this: Shape = ();
    w: f64 = 0.0;
    h: f64 = 0.0;
    operator=: (out this, w_: f64, h_: f64) = { w = w_; h = h_; }
    name: (override this) -> std::string = { return "rect"; }
    area: (override this) -> f64 = { return w * h; }
}
describe: (in s: Shape) -> std::string = { return s.name(); }

main: () -> int = {
    c := Circle(2.0);
    std::println("(describe(c))$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"circle\n"});
}

// 漏写 override 实现 = 类型错误（不是运行期才炸）。
CUPEL_TEST(iface, missing_override_is_compile_error) {
    auto r = run_source(R"(
Shape: @interface type = {
    area: (this) -> f64;
}
Circle: type = {
    this: Shape = ();
    r: f64 = 0.0;
}
main: () -> int = { return 0; }
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// FEAT-VAL-005：unique_ptr 的析构走**虚析构** —— 派生类析构真的跑了一次。
CUPEL_TEST(iface, virtual_dtor_through_unique_ptr) {
    auto r = run_source(R"(
Shape: @interface type = { area: (this) -> f64; }
dtor_count: i64 = 0;
Circle: type = {
    this: Shape = ();
    r: f64 = 0.0;
    operator=: (out this, radius: f64) = { r = radius; }
    operator=: (move this) = { dtor_count += 1; }
    area: (override this) -> f64 = { return r; }
}
main: () -> int = {
    {
        p: std::unique_ptr<Shape> = std::make_unique<Circle>(2.0);
        std::println("area=(p->area())$");
    }
    std::println("destroyed=(dtor_count)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"area=2\ndestroyed=1\n"});
}

// 空 unique_ptr：不调用析构、不 trap（0 是"空"，不是"地址 0"）。
CUPEL_TEST(iface, empty_unique_ptr_skips_dtor) {
    auto r = run_source(R"(
Shape: @interface type = { area: (this) -> f64; }
dtor_count: i64 = 0;
Circle: type = {
    this: Shape = ();
    operator=: (out this) = { dtor_count += 10; }
    operator=: (move this) = { dtor_count += 1; }
    area: (override this) -> f64 = { return 1.0; }
}
main: () -> int = {
    {
        p: std::unique_ptr<Shape> = ();
        std::println("empty");
    }
    std::println("destroyed=(dtor_count)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"empty\ndestroyed=0\n"});
}

// 容器逐元素虚析构：vector<unique_ptr<Base>> 的析构必须把每个派生对象都删掉。
CUPEL_TEST(iface, vector_of_unique_ptr_destroys_each_element) {
    auto r = run_source(R"(
Shape: @interface type = { area: (this) -> f64; }
dtor_count: i64 = 0;
Circle: type = {
    this: Shape = ();
    r: f64 = 0.0;
    operator=: (out this, radius: f64) = { r = radius; }
    operator=: (move this) = { dtor_count += 1; }
    area: (override this) -> f64 = { return r; }
}
main: () -> int = {
    {
        xs := std::vector<std::unique_ptr<Shape>>();
        xs.push_back(std::make_unique<Circle>(1.0));
        xs.push_back(std::make_unique<Circle>(2.0));
        xs.push_back(std::make_unique<Circle>(3.0));
        sum: f64 = 0.0;
        for xs do (s) { sum += s->area(); }
        std::println("sum=(sum)$ n=(xs.size())$");
    }
    std::println("destroyed=(dtor_count)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sum=6 n=3\ndestroyed=3\n"});
}

// 范围 for 的循环变量是元素的**引用**：改它就是改容器里的元素，且不额外构造/析构。
CUPEL_TEST(iface, range_for_binds_element_by_reference) {
    auto r = run_source(R"(
Point: @value type = { x: i64 = 0; }

main: () -> int = {
    ps := std::vector<Point>();
    ps.push_back(Point{ .x = 1 });
    ps.push_back(Point{ .x = 2 });
    total: i64 = 0;
    for ps do (p) { total += p.x; }
    std::println("total=(total)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"total=3\n"});
}

// 嵌套泛型实参的收尾 `>>`：词法上是右移，语法层必须能拆成两个 `>`。
CUPEL_TEST(iface, nested_generic_close_parses) {
    auto r = run_source(R"(
main: () -> int = {
    xs := std::vector<std::vector<i32>>();
    std::println("size=(xs.size())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
}

// unique_ptr 是 move-only：同型拷贝必须编译期拒绝（否则就是双重所有权）。
CUPEL_TEST(iface, unique_ptr_copy_is_rejected) {
    auto r = run_source(R"(
Shape: @interface type = { area: (this) -> f64; }
Circle: type = {
    this: Shape = ();
    area: (override this) -> f64 = { return 1.0; }
}
main: () -> int = {
    p: std::unique_ptr<Shape> = std::make_unique<Circle>();
    q: std::unique_ptr<Shape> = p;
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// 插值的格式说明符 `(x:.2f)$`：定点位数由说明符给（默认 `{}` 会丢小数）。
CUPEL_TEST(iface, interp_fixed_precision) {
    auto r = run_source(R"(
main: () -> int = {
    x: f64 = 3.14159;
    std::println("pi=(x:.2f)$ raw=(x)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"pi=3.14 raw=3.14159\n"});
}

// 不支持的格式说明符必须报错，不能静默当普通值打印。
CUPEL_TEST(iface, unsupported_format_spec_rejected) {
    auto r = run_source(R"(
main: () -> int = {
    x: f64 = 1.0;
    std::println("x=(x:d)$");
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// FEAT-IFACE-010（§22 v0.20：**Base 是任意类**）：普通类也能声明 `virtual this`，
// 它就是多态基类——对象首位放 vptr、调用走 table 0 的 call_indirect。
// 旧实现只允许 `@interface` 当基类（`E_SEMA_0201 基类不是 @interface`）。
CUPEL_TEST(iface, plain_class_virtual_dispatch) {
    auto r = run_source(R"(
import std;
Shape: type = {
    value: (virtual this) -> i64 = { return 1; }
}
Circle: type = {
    this: Shape = ();
    r: i64 = 5;
    value: (override this) -> i64 = { return r * r; }
}
main: () -> int = {
    c := Circle();
    std::println("direct=(c.value())$");
    p: std::unique_ptr<Shape> = std::make_unique<Circle>();
    std::println("via_ptr=(p->value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"direct=25"} + static_cast<char>(10) + "via_ptr=25" + static_cast<char>(10));
}

// 基类虚函数**有函数体**时，派生类不写 override 就继承基类实现（不像 @interface 是纯虚）。
CUPEL_TEST(iface, plain_virtual_inherits_base_impl) {
    auto r = run_source(R"(
import std;
Shape: type = {
    value: (virtual this) -> i64 = { return 7; }
}
Plain: type = {
    this: Shape = ();
    extra: i64 = 1;
}
main: () -> int = {
    p := Plain();
    std::println("(p.value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7"} + static_cast<char>(10));
}

// 按值把派生对象赋给基类 = 切片（C++ 语义）：拷贝的是基类子对象，vptr 归位到基类表，
// 因此调的是基类实现而不是派生实现。
CUPEL_TEST(iface, plain_virtual_value_slicing) {
    auto r = run_source(R"(
import std;
Shape: type = {
    value: (virtual this) -> i64 = { return 1; }
}
Circle: type = {
    this: Shape = ();
    r: i64 = 5;
    value: (override this) -> i64 = { return r * r; }
}
main: () -> int = {
    c := Circle();
    s: Shape = c;
    std::println("(s.value())$ (c.value())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"1 25"} + static_cast<char>(10));
}

// FEAT-IFACE-011（§22 "Base 是任意类" 的最后一块）：**带数据成员的基类**也能继承。
// 基类子对象占 offset 0 起的 base.size 字节，派生字段排在它后面；基类字段的默认值
// 由构造路径递归写入（旧实现只写派生自己的成员，基类字段永远是零）。
CUPEL_TEST(iface, base_with_data_is_inheritable) {
    auto plain = run_source(R"(
import std;
Base: type = { tag: i64 = 9; }
Derived: type = {
    this: Base = ();
    extra: i64 = 3;
}
main: () -> int = {
    d := Derived();
    std::println("(d.tag)$ (d.extra)$");
    return 0;
}
)");
    CUPEL_CHECK(plain.compiled);
    if (!plain.compiled) return;
    CUPEL_CHECK(plain.ran);
    CUPEL_CHECK_EQ(plain.output, std::string{"9 3"} + char(10));

    // 带数据 + 虚函数：基类字段可读、虚派发经 vptr 走派生实现、`unique_ptr<Base>` 上转型。
    auto poly = run_source(R"(
import std;
Base: type = {
    tag: i64 = 9;
    ident: (virtual this) -> i64 = { return tag; }
}
Derived: type = {
    this: Base = ();
    extra: i64 = 3;
    ident: (override this) -> i64 = { return tag + extra; }
}
main: () -> int = {
    d := Derived();
    std::println("(d.tag)$ (d.ident())$");
    p: std::unique_ptr<Base> = std::make_unique<Derived>();
    std::println("(p->ident())$");
    return 0;
}
)");
    CUPEL_CHECK(poly.compiled);
    if (!poly.compiled) return;
    CUPEL_CHECK(poly.ran);
    CUPEL_CHECK_EQ(poly.output, std::string{"9 12"} + char(10) + "12" + char(10));
}

// FEAT-IFACE-012（§22）：派生构造要先构造**基类子对象**——基类的零参构造函数必须被调用，
// 否则只写了字段默认值，基类构造函数里的逻辑全被跳过。
CUPEL_TEST(iface, base_ctor_runs_before_derived) {
    auto r = run_source(R"(
import std;
Base: type = {
    tag: i64 = 0;
    operator=: (out this) = { tag = 42; }
}
Derived: type = {
    this: Base = ();
    extra: i64 = 7;
}
main: () -> int = {
    d := Derived();
    std::println("(d.tag)$ (d.extra)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"42 7"} + char(10));
}

// FEAT-IFACE-013（§22）：`this: Base = (a, b)` 把实参转给基类构造函数。
// 旧实现在**语法层**就拒了（声明初始化器走普通表达式解析，`(5, 6)` 不是合法表达式），
// 单参数 `this: Base = (5)` 更糟：被当成标量初始化值，基类构造函数静默不执行。
CUPEL_TEST(iface, base_ctor_takes_arguments) {
    auto r = run_source(R"(
import std;
Base: type = {
    a: i64 = 0;
    b: i64 = 0;
    operator=: (out this, x: i64, y: i64) = { a = x * 2; b = y * 3; }
}
Derived: type = {
    this: Base = (5, 6);
    extra: i64 = 7;
}
main: () -> int = {
    d := Derived();
    std::println("(d.a)$ (d.b)$ (d.extra)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    if (!r.compiled) return;
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 18 7"} + char(10));
}
