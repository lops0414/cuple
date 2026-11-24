// 表与间接调用：table section（id 4）+ elem section（id 9）+ call_indirect（§3.2 / §8）。
// 这是动态派发（@interface）的字节码底座，必须先单独钉死。
import std;
import cupel.core;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using namespace cupel_test;

namespace {

/// 造一个"两张函数 + 一张表"的模块：
///   func0(x) = x + 1     ← 表槽 0
///   func1(x) = x * 2     ← 表槽 1
///   _start(sel, x) = call_indirect(sel, x)
[[nodiscard]] auto table_module_bytes() -> std::vector<std::byte> {
    ModuleBuilder mb{};
    const FuncType unary{{ValType::i32}, {ValType::i32}};
    const auto unary_idx = mb.add_type(unary);  // 去重：后面 declare_func 会复用同一个索引
    const auto f_add = mb.declare_func(unary);
    const auto f_dbl = mb.declare_func(unary);

    CodeBuilder cb0{};
    cb0.local_get(0);
    cb0.i32_const(1);
    cb0.op(Op::i32_add);
    cb0.end();
    mb.define_func(f_add, {}, std::move(cb0).take());

    CodeBuilder cb1{};
    cb1.local_get(0);
    cb1.i32_const(2);
    cb1.op(Op::i32_mul);
    cb1.end();
    mb.define_func(f_dbl, {}, std::move(cb1).take());

    // _start(sel, x)：实参先入栈，索引最后入栈（规范 §3.3.2.7）
    const auto f_start = mb.declare_func(FuncType{{ValType::i32, ValType::i32}, {ValType::i32}});
    CodeBuilder cs{};
    cs.local_get(1);        // x
    cs.local_get(0);        // sel（表槽下标）
    cs.call_indirect(unary_idx);
    cs.end();
    mb.define_func(f_start, {}, std::move(cs).take());
    mb.add_export("_start", ExternKind::func, f_start);

    (void)mb.add_table(Table{ValType::funcref, 2, 2});
    (void)mb.add_elem(ElemSegment{0, 0, {f_add, f_dbl}});  // table 0
    return mb.finish();
}

}  // namespace

CUPEL_TEST(table, roundtrip_keeps_table_and_elem) {
    auto m = expect_decode(table_module_bytes());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->tables.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->tables[0].elem_type, ValType::funcref);
    CUPEL_CHECK_EQ(m->tables[0].min, 2u);
    CUPEL_CHECK_EQ(m->elems.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->elems[0].funcs.size(), std::size_t{2});
}

namespace {

[[nodiscard]] auto start_index(const interp::Vm& vm) -> std::uint32_t {
    for (const auto& e : vm.module().exports) {
        if (e.name == "_start") return e.index;
    }
    return 0xFFFF'FFFFu;
}

}  // namespace

CUPEL_TEST(table, call_indirect_dispatches_to_slot) {
    auto vm = interp::Vm::load(table_module_bytes());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    const auto idx = start_index(*vm);
    const std::array<std::uint64_t, 2> a0{0, 10};  // 槽 0 → x+1
    const std::array<std::uint64_t, 2> a1{1, 10};  // 槽 1 → x*2
    auto r0 = vm->invoke(idx, a0);
    CUPEL_CHECK(r0.has_value());
    if (r0) CUPEL_CHECK_EQ(*r0, std::uint64_t{11});
    auto r1 = vm->invoke(idx, a1);
    CUPEL_CHECK(r1.has_value());
    if (r1) CUPEL_CHECK_EQ(*r1, std::uint64_t{20});
}

CUPEL_TEST(table, call_indirect_out_of_range_traps) {
    auto vm = interp::Vm::load(table_module_bytes());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    const std::array<std::uint64_t, 2> bad{7, 1};
    auto r = vm->invoke(start_index(*vm), bad);
    CUPEL_CHECK(!r.has_value());  // §4.4.8：表槽越界必须 trap，不能静默返回
}
