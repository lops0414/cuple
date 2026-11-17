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
