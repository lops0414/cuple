// 解释器：结构化控制流（block/loop/if/else/br/br_if/unreachable）（§7）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using cupel::interp::Vm;

CUPEL_TEST(interp_control, loop_accumulates_0_to_9) {
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {ValType::i32, ValType::i32},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(0);
                                                    cb.local_set(0);  // i = 0
                                                    cb.i32_const(0);
                                                    cb.local_set(1);  // sum = 0
                                                    cb.block(ValType::empty);
                                                    cb.loop(ValType::empty);
                                                    cb.local_get(0);
                                                    cb.i32_const(10);
                                                    cb.op(Op::i32_lt_s);
                                                    cb.op(Op::i32_eqz);
                                                    cb.br_if(1);  // i >= 10 → 跳出 block
                                                    cb.local_get(1);
                                                    cb.local_get(0);
                                                    cb.op(Op::i32_add);
                                                    cb.local_set(1);  // sum += i
                                                    cb.local_get(0);
                                                    cb.i32_const(1);
                                                    cb.op(Op::i32_add);
                                                    cb.local_set(0);  // i += 1
                                                    cb.br(0);         // 回边
                                                    cb.end();
                                                    cb.end();
                                                    cb.local_get(1);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{45});
    // 预算统计：循环 10 次，步数应在合理范围（远小于预算）
    CUPEL_CHECK(vm->run_stats().steps > 0);
    CUPEL_CHECK(vm->run_stats().steps < 1000);
}

CUPEL_TEST(interp_control, if_else_takes_both_paths) {
    auto bytes = cupel_test::single_func_module({ValType::i32}, {ValType::i32}, {},
                                                [](CodeBuilder& cb) {
                                                    cb.local_get(0);
                                                    cb.if_(ValType::i32);
                                                    cb.i32_const(1);
                                                    cb.else_();
                                                    cb.i32_const(2);
                                                    cb.end();
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> t{1};
    std::array<std::uint64_t, 1> f{0};
    auto rt = vm->invoke(0, t);
    auto rf = vm->invoke(0, f);
    CUPEL_CHECK(rt.has_value());
    CUPEL_CHECK(rf.has_value());
    if (rt) CUPEL_CHECK_EQ(*rt, std::uint64_t{1});
    if (rf) CUPEL_CHECK_EQ(*rf, std::uint64_t{2});
}

CUPEL_TEST(interp_control, if_without_else_skips_then_branch) {
    // if (cond) { x = 1 } —— cond 为假时 x 保持 0
    // 索引空间：参数 0 = cond，局部 1 = x
    auto bytes = cupel_test::single_func_module({ValType::i32}, {ValType::i32}, {ValType::i32},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(0);
                                                    cb.local_set(1);  // x = 0
                                                    cb.local_get(0);  // cond
                                                    cb.if_(ValType::empty);
                                                    cb.i32_const(1);
                                                    cb.local_set(1);  // x = 1
                                                    cb.end();
                                                    cb.local_get(1);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> t{1};
    std::array<std::uint64_t, 1> f{0};
    auto rt = vm->invoke(0, t);
    auto rf = vm->invoke(0, f);
    CUPEL_CHECK(rt.has_value());
    CUPEL_CHECK(rf.has_value());
    if (rt) CUPEL_CHECK_EQ(*rt, std::uint64_t{1});
    if (rf) CUPEL_CHECK_EQ(*rf, std::uint64_t{0});
}

CUPEL_TEST(interp_control, br_one_breaks_two_levels) {
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {ValType::i32},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(0);
                                                    cb.local_set(0);
                                                    cb.block(ValType::empty);
                                                    cb.block(ValType::empty);
                                                    cb.i32_const(1);
                                                    cb.local_set(0);
                                                    cb.br(1);  // 直接跳出外层 block
                                                    cb.end();
                                                    cb.i32_const(2);  // 死代码
                                                    cb.local_set(0);
                                                    cb.end();
                                                    cb.local_get(0);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{1});
}

CUPEL_TEST(interp_control, br_with_value_carries_result) {
    // block (i32) { i32.const 9; br 0 } —— br 把栈顶值作为 block 的结果带走
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.i32_const(9);
        cb.br(0);
        cb.end();
    });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{9});
}

CUPEL_TEST(interp_control, unreachable_traps) {
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.op(Op::unreachable);
    });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_trap);
}

CUPEL_TEST(interp_control, instruction_budget_stops_infinite_loop) {
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.loop(ValType::empty);
        cb.br(0);
        cb.end();
    });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;

    cupel::interp::RunOptions opt{};
    opt.max_steps = 1000;
    auto r = vm->invoke(0, {}, opt);
    CUPEL_CHECK(!r.has_value());
    if (!r) {
        CUPEL_CHECK(r.error().code == ErrCode::rt_trap);
        CUPEL_CHECK(r.error().message.find("预算") != std::string::npos);
    }
    CUPEL_CHECK(vm->run_stats().steps >= 1000);
}

CUPEL_TEST(interp_control, nested_loop_with_continue) {
    // 求 1..10 中奇数之和：if (i % 2 == 0) continue;
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {ValType::i32, ValType::i32},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(0);
                                                    cb.local_set(0);
                                                    cb.i32_const(0);
                                                    cb.local_set(1);
                                                    cb.block(ValType::empty);
                                                    cb.loop(ValType::empty);
                                                    cb.local_get(0);
                                                    cb.i32_const(10);
                                                    cb.op(Op::i32_ge_s);
                                                    cb.br_if(1);  // i >= 10 → 结束（保证 i 只跑到 10）
                                                    cb.local_get(0);
                                                    cb.i32_const(1);
                                                    cb.op(Op::i32_add);
                                                    cb.local_set(0);  // ++i
                                                    cb.local_get(0);
                                                    cb.i32_const(2);
                                                    cb.op(Op::i32_rem_u);
                                                    cb.op(Op::i32_eqz);
                                                    cb.if_(ValType::empty);
                                                    cb.br(1);  // continue：回到 loop 头
                                                    cb.end();
                                                    cb.local_get(1);
                                                    cb.local_get(0);
                                                    cb.op(Op::i32_add);
                                                    cb.local_set(1);
                                                    cb.br(0);
                                                    cb.end();
                                                    cb.end();
                                                    cb.local_get(1);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    // 1..10 的奇数：1+3+5+7+9 = 25
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{25});
}

// INT-CTRL-006：br_table 解码 + 分支（标签表 + default，覆盖单层与跨两层）。
// 修复前：解码正常但一调用就 trap「pc 超出函数体范围（缺少 end）」——解释器
// br_table 的落点/ctrl 栈收缩与 do_br 不一致（非 loop 目标没弹掉目标帧）。
CUPEL_TEST(interp_control, br_table_decodes_and_branches) {
    // 单层标签：x==0 → br 0；其它 → default 0；都落到块末的 10。
    auto single = cupel_test::single_func_module({ValType::i32}, {ValType::i32}, {},
                                                 [](CodeBuilder& cb) {
                                                     cb.block(ValType::empty);
                                                     cb.local_get(0);
                                                     cb.op(Op::br_table);
                                                     cb.u32(1);
                                                     cb.u32(0);
                                                     cb.u32(0);
                                                     cb.end();
                                                     cb.i32_const(10);
                                                 });
    auto v1 = Vm::load(std::move(single));
    CUPEL_CHECK(v1.has_value());
    if (v1) {
        std::array<std::uint64_t, 1> a{0};
        std::array<std::uint64_t, 1> b{9};
        auto ra = v1->invoke(0, a);
        auto rb = v1->invoke(0, b);
        CUPEL_CHECK(ra.has_value());
        CUPEL_CHECK(rb.has_value());
        if (ra) CUPEL_CHECK_EQ(*ra, std::uint64_t{10});
        if (rb) CUPEL_CHECK_EQ(*rb, std::uint64_t{10});
    }

    // 跨两层：[0,1] 表、default 1。x==0 → br 0（出内层）→ 10；x>=1 → br 1（出外层）→ 20。
    auto nested = cupel_test::single_func_module({ValType::i32}, {ValType::i32}, {},
                                                 [](CodeBuilder& cb) {
                                                     cb.block(ValType::empty);  // 外层
                                                     cb.block(ValType::empty);  // 内层
                                                     cb.local_get(0);
                                                     cb.op(Op::br_table);
                                                     cb.u32(2);
                                                     cb.u32(0);
                                                     cb.u32(1);
                                                     cb.u32(1);  // default
                                                     cb.end();   // 内层出口
                                                     cb.i32_const(10);
                                                     cb.op(Op::return_);
                                                     cb.end();  // 外层出口
                                                     cb.i32_const(20);
                                                 });
    auto v2 = Vm::load(std::move(nested));
    CUPEL_CHECK(v2.has_value());
    if (v2) {
        std::array<std::uint64_t, 1> a{0};
        std::array<std::uint64_t, 1> b{1};
        std::array<std::uint64_t, 1> c{9};
        auto ra = v2->invoke(0, a);
        auto rb = v2->invoke(0, b);
        auto rc = v2->invoke(0, c);
        CUPEL_CHECK(ra.has_value());
        CUPEL_CHECK(rb.has_value());
        CUPEL_CHECK(rc.has_value());
        if (ra) CUPEL_CHECK_EQ(*ra, std::uint64_t{10});
        if (rb) CUPEL_CHECK_EQ(*rb, std::uint64_t{20});
        if (rc) CUPEL_CHECK_EQ(*rc, std::uint64_t{20});
    }
}

CUPEL_TEST(interp_control, br_to_loop_header_takes_no_operand) {
    // labels.wast:292（loop1）的最小形态：loop 的块类型是 (result i32)，但 **loop 标签**
    // 的类型是参数（本实现不接受块参数 ⇒ 0 个），所以 `br 0` 跳回循环头时一个值都不带，
    // 只把操作数栈截回 loop 的高度。旧实现按 loop 的**结果**元数（1）取操作数，
    // 于是这里误报 E_RT_0400「br 目标缺少结果值」。
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {ValType::i32},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(0);
                                                    cb.local_set(0);  // i = 0
                                                    cb.block(ValType::i32);
                                                    cb.loop(ValType::i32);
                                                    cb.local_get(0);
                                                    cb.i32_const(1);
                                                    cb.op(Op::i32_add);
                                                    cb.local_set(0);  // i += 1（推到 i==3）
                                                    cb.local_get(0);
                                                    cb.i32_const(3);
                                                    cb.op(Op::i32_eq);
                                                    cb.if_(ValType::empty);
                                                    cb.local_get(0);
                                                    cb.br(2);  // 带值跳出 block（result i32）：深度 2 = if→loop→block
                                                    cb.end();  // if
                                                    cb.br(0);  // 不带值跳回 loop 头
                                                    cb.end();  // loop
                                                    cb.end();  // block
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{3});
}

// bulk memory：data.wast:532-543 —— 被动段 + memory.init 真把字节写进线性内存。
CUPEL_TEST(interp_control, memory_init_copies_passive_segment) {
    ModuleBuilder mb{};
    mb.set_memory(1, 1);
    mb.add_passive_data({0xAB, 0xCD});
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(16);  // dst
    cb.i32_const(1);   // src（段里的 0xCD）
    cb.i32_const(1);   // n
    cb.memory_init(0);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    // 实例化不写被动段：dst 仍是 0。
    const auto before = vm->memory();
    CUPEL_CHECK(before.size() > 16);
    if (before.size() > 16) CUPEL_CHECK_EQ(before[16], std::uint8_t{0});
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    const auto after = vm->memory();
    if (after.size() > 16) CUPEL_CHECK_EQ(after[16], std::uint8_t{0xCD});
}

// data.drop 之后的 memory.init 视该段长度为 0：取任何非零字节数都是越界 trap。
CUPEL_TEST(interp_control, memory_init_after_data_drop_traps) {
    ModuleBuilder mb{};
    mb.set_memory(1, 1);
    mb.add_passive_data({0xAB});
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.data_drop(0);
    cb.i32_const(0);  // dst
    cb.i32_const(0);  // src
    cb.i32_const(1);  // n
    cb.memory_init(0);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto vm = Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK_EQ(r.error().code, ErrCode::rt_oob);
}
