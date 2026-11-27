// 解释器里的异常执行（§23.4）：try_table 的分派、throw_ref 跨帧重抛、
// 未捕获异常的诊断。这里用**手写 wasm** 而不是源码，因为要测的是解释器对
// tag / exnref 的处理本身——源码那条通路在 Tests/Unit/lang/exception_test.cpp 里。
import std;
import cupel.core;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "../wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using namespace cupel_test;

namespace {

struct Ran {
    bool loaded{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::optional<Diagnostic> error{};
};

[[nodiscard]] auto run_bytes(std::vector<std::byte> bytes, std::string_view entry = "_start")
    -> Ran {
    Ran out{};
    auto vm = interp::Vm::load(std::move(bytes));
    if (!vm) {
        out.error = vm.error();
        return out;
    }
    out.loaded = true;
    auto rc = vm->run(std::string{entry});
    if (!rc) {
        out.error = rc.error();
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    out.output = std::string{vm->output()};
    return out;
}

void expect_loaded(const Ran& r) {
    if (r.loaded) {
        ::cupel::test::check(true, "载入成功", __FILE__, __LINE__);
        return;
    }
    ::cupel::test::check(false,
                         std::string{"载入/校验失败："} + (r.error ? r.error->message : "(无诊断)"),
                         __FILE__, __LINE__);
}

}  // namespace

// §23.4 try_table (catch $e @L)：抛出后控制流落到 L 指向的块结尾，
// tag 的载荷出现在栈上。返回 7 + 0 证明 catch 分支真的被执行了，而不是 trap。
CUPEL_TEST(interp_eh, try_table_dispatches_to_catch_label) {
    ModuleBuilder mb{};
    const auto tag = mb.add_tag(FuncType{{ValType::i32}, {}});
    const auto f = mb.declare_func(FuncType{{}, {ValType::i32}});
    CodeBuilder cb{};
    cb.block(ValType::i32);  // 深度 0：catch 的落点，arity 1（tag 载荷）
    std::vector<CatchClause> cls(1);
    cls[0].kind = CatchClause::Kind::catch_;
    cls[0].tag = tag;
    cls[0].label_depth = 0;
    cb.try_table(ValType::empty, cls);
    cb.i32_const(99);  // 本应被抛出的载荷
    cb.throw_(tag);
    // 死代码：throw 之后不可能到这里。保持栈收支平衡（规范 §3.3 的 end 要求精确
    // 栈高；旧校验器在多态栈下放过了"死代码多留一个值"）。若解释器真的落下来，
    // 这里会再抛一次载荷 1，rc 就不是 99，测试照样抓住。
    cb.i32_const(1);
    cb.throw_(tag);
    cb.end();         // try_table 的 end
    cb.end();         // catch 落点块
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("run", ExternKind::func, f);

    auto r = run_bytes(mb.finish(), "run");
    expect_loaded(r);
    CUPEL_CHECK(r.ran);
    // 载荷 99 被 catch 落到块值上，函数原样返回它
    CUPEL_CHECK_EQ(r.rc, std::int64_t{99});
    CUPEL_CHECK_EQ(r.output, std::string{});
}

// §23.4 catch_all_ref + throw_ref：把异常原样交给上一层。
// 内层函数 catch 住（拿到 exnref）但选择不处理，用 throw_ref 重抛；
// 外层再 catch 一次。两层的载荷必须是同一个值——这正是"身份不变"的可观测证据。
CUPEL_TEST(interp_eh, throw_ref_rethrows_same_exception_across_frames) {
    ModuleBuilder mb{};
    const auto tag = mb.add_tag(FuncType{{ValType::i32}, {}});

    // inner: 抛 42，但先被自己的 catch_all_ref 接住，然后 throw_ref 抛给调用者
    // inner: 抛 42，但先被自己的 catch_all_ref 接住（拿到 exnref），
    // 然后 throw_ref 把**同一个异常对象**抛给调用者——不拷贝、不换身份。
    const auto inner = mb.declare_func(FuncType{{}, {}});
    {
        CodeBuilder cb{};
        cb.block(ValType::exnref);  // 深度 0：catch_all_ref 的落点，arity 1
        std::vector<CatchClause> cls(1);
        cls[0].kind = CatchClause::Kind::catch_all_ref;
        cls[0].label_depth = 0;
        cb.try_table(ValType::empty, cls);
        cb.i32_const(42);
        cb.throw_(tag);
        cb.end();  // try_table（体以 throw 结束，之后不可达）
        cb.end();  // 落点块 → exnref 在栈上
        cb.throw_ref();
        cb.end();
        mb.define_func(inner, {}, std::move(cb).take());
    }

    // outer: 再接一次，返回载荷。注意 try_table 的 blocktype 是空的——
    // 正常路径要自己"跳出"到落点块（br 0），不能靠 try_table 留下值。
    const auto outer = mb.declare_func(FuncType{{}, {ValType::i32}});
    {
        CodeBuilder cb{};
        cb.block(ValType::i32);  // 深度 0：catch 的落点
        std::vector<CatchClause> cls(1);
        cls[0].kind = CatchClause::Kind::catch_;
        cls[0].tag = tag;
        cls[0].label_depth = 0;
        cb.try_table(ValType::empty, cls);
        cb.call(inner);
        cb.i32_const(0);  // inner 正常返回（本例走不到）时的块值
        cb.br(0);
        cb.end();  // try_table
        cb.end();  // 落点块 → 载荷在栈上
        cb.end();
        mb.define_func(outer, {}, std::move(cb).take());
    }
    mb.add_export("run", ExternKind::func, outer);

    auto r = run_bytes(mb.finish(), "run");
    expect_loaded(r);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.rc, std::int64_t{42});
}

// §23.7 没人接的异常：报 E_RT_0400，而不是静默把函数当"正常返回"。
CUPEL_TEST(interp_eh, uncaught_exception_is_runtime_error) {
    ModuleBuilder mb{};
    const auto tag = mb.add_tag(FuncType{{ValType::i32}, {}});
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(5);
    cb.throw_(tag);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("run", ExternKind::func, f);

    auto r = run_bytes(mb.finish(), "run");
    expect_loaded(r);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.error.has_value());
    if (r.error) CUPEL_CHECK(r.error->code == ErrCode::rt_trap);
}

// §23.4 catch 的匹配是"按子句顺序找第一个 tag 相同的"：第二子句命中不了第一子句的 tag，
// 但同一个异常落在第二个子句上，说明分派不是"只看第一个"。
CUPEL_TEST(interp_eh, catch_clauses_are_tried_in_order) {
    ModuleBuilder mb{};
    const auto tag_a = mb.add_tag(FuncType{{ValType::i32}, {}});
    const auto tag_b = mb.add_tag(FuncType{{ValType::i32}, {}});
    const auto f = mb.declare_func(FuncType{{}, {ValType::i32}});
    CodeBuilder cb{};
    // 由内到外：tag_b 的落点在内层（深度 1），tag_a 的落点在外层（深度 0）
    std::vector<CatchClause> cls(2);
    cls[0].kind = CatchClause::Kind::catch_;
    cls[0].tag = tag_a;
    cls[0].label_depth = 0;
    cls[1].kind = CatchClause::Kind::catch_;
    cls[1].tag = tag_b;
    cls[1].label_depth = 1;
    cb.block(ValType::i32);  // 深度 0：tag_a
    cb.block(ValType::i32);  // 深度 1：tag_b
    cb.try_table(ValType::empty, cls);
    cb.i32_const(1);
    cb.throw_(tag_b);
    // 死代码：同样保持栈收支平衡（end 要求精确栈高）。落下来会再抛一个 0，
    // 于是 rc 变成 0 而不是 1，测试能分辨。
    cb.i32_const(0);
    cb.throw_(tag_b);
    cb.end();  // try_table
    cb.end();  // 内层落点（tag_b 命中后从这里出来）
    cb.end();  // 外层落点
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("run", ExternKind::func, f);

    auto r = run_bytes(mb.finish(), "run");
    expect_loaded(r);
    CUPEL_CHECK(r.ran);
    // 抛的是 tag_b、值是 1；若错落到 tag_a 上，块值会变成未定义/0
    CUPEL_CHECK_EQ(r.rc, std::int64_t{1});
}
