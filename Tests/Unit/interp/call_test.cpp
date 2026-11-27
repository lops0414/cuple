// 解释器：函数调用、递归、宿主导入（print 系列）与导入错误（§7 / §9）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.abi;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using cupel::interp::Vm;

CUPEL_TEST(interp_call, caller_passes_arguments) {
    ModuleBuilder mb{};
    const auto callee = mb.declare_func(FuncType{{ValType::i32, ValType::i32}, {ValType::i32}});
    const auto caller = mb.declare_func(FuncType{{}, {ValType::i32}});

    CodeBuilder c0{};
    c0.local_get(0);
    c0.local_get(1);
    c0.op(Op::i32_add);
    c0.end();
    mb.define_func(callee, {}, std::move(c0).take());

    CodeBuilder c1{};
    c1.i32_const(20);
    c1.i32_const(22);
    c1.call(callee);
    c1.end();
    mb.define_func(caller, {}, std::move(c1).take());
    mb.add_export("_start", ExternKind::func, caller);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(caller, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{42});
    CUPEL_CHECK_EQ(vm->run_stats().max_frames, 2u);
}

CUPEL_TEST(interp_call, recursion_computes_factorial) {
    ModuleBuilder mb{};
    const auto fact = mb.declare_func(FuncType{{ValType::i32}, {ValType::i32}});
    CodeBuilder cb{};
    // if (n < 2) return 1; else return n * fact(n - 1);
    cb.local_get(0);
    cb.i32_const(2);
    cb.op(Op::i32_lt_s);
    cb.if_(ValType::i32);
    cb.i32_const(1);
    cb.else_();
    cb.local_get(0);
    cb.local_get(0);
    cb.i32_const(1);
    cb.op(Op::i32_sub);
    cb.call(fact);
    cb.op(Op::i32_mul);
    cb.end();
    cb.end();
    mb.define_func(fact, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, fact);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> args{10};
    auto r = vm->invoke(fact, args);
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{3628800});
    CUPEL_CHECK_EQ(vm->run_stats().max_frames, 10u);  // fact(10) 递到 fact(1)，共 10 帧
}

CUPEL_TEST(interp_call, unbounded_recursion_hits_frame_budget) {
    ModuleBuilder mb{};
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.call(f);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    cupel::interp::RunOptions opt{};
    opt.max_frames = 500;
    auto r = vm->invoke(f, {}, opt);
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_stack_overflow);
}

CUPEL_TEST(interp_call, host_print_i32_writes_output) {
    ModuleBuilder mb{};
    const auto print_i32 = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_i32)},
        cupel::abi::rt_type(cupel::abi::Rt::print_i32));
    const auto main_fn = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(42);
    cb.call(print_i32);
    cb.end();
    mb.define_func(main_fn, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, main_fn);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run();
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(vm->output(), std::string_view{"42"});
}

CUPEL_TEST(interp_call, host_print_str_reads_length_header) {
    ModuleBuilder mb{};
    mb.set_memory(1, 0);
    const auto print_str = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_str)},
        cupel::abi::rt_type(cupel::abi::Rt::print_str));
    // 头部：[u32 长度 = 3][h e y][0]
    mb.add_data(1024, {3, 0, 0, 0,
                       static_cast<std::uint8_t>('h'), static_cast<std::uint8_t>('e'),
                       static_cast<std::uint8_t>('y'), 0});
    const auto main_fn = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(1024);
    cb.call(print_str);
    cb.end();
    mb.define_func(main_fn, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, main_fn);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run();
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(vm->output(), std::string_view{"hey"});
}

CUPEL_TEST(interp_call, host_print_str_bad_header_traps) {
    ModuleBuilder mb{};
    mb.set_memory(1, 0);
    const auto print_str = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_str)},
        cupel::abi::rt_type(cupel::abi::Rt::print_str));
    // 长度头部声称 1000 字节，但紧随其后就到内存末尾 → 越界
    mb.add_data(65530, {250, 3, 0, 0});
    const auto main_fn = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(65530);
    cb.call(print_str);
    cb.end();
    mb.define_func(main_fn, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, main_fn);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run();
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_oob);
}

CUPEL_TEST(interp_call, print_nl_and_bool_and_f64) {
    ModuleBuilder mb{};
    const auto p_bool = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_bool)},
        cupel::abi::rt_type(cupel::abi::Rt::print_bool));
    const auto p_f64 = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_f64)},
        cupel::abi::rt_type(cupel::abi::Rt::print_f64));
    const auto p_nl = mb.import_func(
        std::string{cupel::abi::kRuntimeModule}, std::string{cupel::abi::rt_name(cupel::abi::Rt::print_nl)},
        cupel::abi::rt_type(cupel::abi::Rt::print_nl));
    const auto main_fn = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(1);
    cb.call(p_bool);
    cb.f64_const(1.5);
    cb.call(p_f64);
    cb.call(p_nl);
    cb.end();
    mb.define_func(main_fn, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, main_fn);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run();
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(vm->output(), std::string_view{"true1.5\n"});
}

CUPEL_TEST(interp_call, unknown_import_module_is_rejected_at_runtime) {
    ModuleBuilder mb{};
    const auto f0 = mb.import_func("other", "print_i32", FuncType{{ValType::i32}, {}});
    const auto main_fn = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(1);
    cb.call(f0);
    cb.end();
    mb.define_func(main_fn, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, main_fn);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run();
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_missing_import);
}

CUPEL_TEST(interp_call, missing_entry_export_is_reported) {
    ModuleBuilder mb{};
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("other", ExternKind::func, f);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run("_start");
    CUPEL_CHECK(!r.has_value());
}

CUPEL_TEST(interp_call, i32_return_is_sign_extended) {
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(-5);
    });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->run("_start");
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::int64_t{-5});
}

// F22 上限 16：16 个 wasm 结果必须**逐个按序**穿过 finish_frame 的定长搬运数组。
// 旧实现是 8 元数组（`i < rv.size()` 会静默截断），这里用 16 个互不相同的值 +
// 逐位比较（返回第一个错位分量的下标 + 1），丢值、错序、截断都会失败。
CUPEL_TEST(interp_call, sixteen_results_roundtrip) {
    constexpr std::uint32_t kResults = wasm::kMaxFuncResults;
    static_assert(kResults == 16, "本用例锁定的就是 16 个结果的上限");

    ModuleBuilder mb{};
    const auto sixteen = mb.declare_func(FuncType{{}, std::vector<ValType>(kResults, ValType::i32)});
    const auto verify = mb.declare_func(FuncType{{}, {ValType::i32}});

    CodeBuilder c0{};
    for (std::uint32_t i = 0; i < kResults; ++i) {
        c0.i32_const(static_cast<std::int32_t>(0x100 + i));
    }
    c0.end();
    mb.define_func(sixteen, {}, std::move(c0).take());

    CodeBuilder c1{};
    c1.call(sixteen);
    // 结果按序留在栈上（最后一个在栈顶）：逆序落进 16 个局部。
    for (std::uint32_t i = kResults; i-- > 0;) c1.local_set(i);
    // acc = OR over (局部 i != 期望值)，命中时 acc = i + 1。
    c1.i32_const(0);
    for (std::uint32_t i = 0; i < kResults; ++i) {
        c1.local_get(i);
        c1.i32_const(static_cast<std::int32_t>(0x100 + i));
        c1.op(Op::i32_ne);
        c1.if_(ValType::i32);
        c1.i32_const(static_cast<std::int32_t>(i + 1));
        c1.else_();
        c1.i32_const(0);
        c1.end();
        c1.op(Op::i32_or);
    }
    c1.end();
    mb.define_func(verify, std::vector<ValType>(kResults, ValType::i32), std::move(c1).take());
    mb.add_export("_start", ExternKind::func, verify);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(verify, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{0});
}
