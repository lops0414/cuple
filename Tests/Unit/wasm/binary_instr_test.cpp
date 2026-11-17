// 二进制层：指令立即数、常量池、控制结构回填、LEB128 边界（§3.2 / §19.5-①）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using namespace cupel_test;

CUPEL_TEST(binary_instr, arithmetic_sequence_and_const_pool) {
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(2);
        cb.i32_const(3);
        cb.op(Op::i32_add);
        cb.i32_const(4);
        cb.op(Op::i32_mul);
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    CUPEL_CHECK(f != nullptr);
    if (f == nullptr) return;

    // 5 条指令 + 收尾 end
    CUPEL_CHECK_EQ(f->code.size(), std::size_t{6});
    CUPEL_CHECK(f->code[0].op == Op::i32_const);
    CUPEL_CHECK(f->code[2].op == Op::i32_add);
    CUPEL_CHECK(f->code[3].op == Op::i32_const);
    CUPEL_CHECK(f->code[4].op == Op::i32_mul);
    CUPEL_CHECK(f->code[5].op == Op::end);

    // 常量池按发射顺序去重前的原始存放
    CUPEL_CHECK_EQ(f->consts.bits.size(), std::size_t{3});
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[0].a), 2);
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[1].a), 3);
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[3].a), 4);
}

CUPEL_TEST(binary_instr, i32_const_negative_and_extremes) {
    auto bytes =
        cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.i32_const(-1);
            cb.i32_const(std::numeric_limits<std::int32_t>::min());
            cb.i32_const(std::numeric_limits<std::int32_t>::max());
            cb.op(Op::drop);
            cb.op(Op::drop);
        });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[0].a), -1);
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[1].a), std::numeric_limits<std::int32_t>::min());
    CUPEL_CHECK_EQ(f->consts.get_i32(f->code[2].a), std::numeric_limits<std::int32_t>::max());
}

CUPEL_TEST(binary_instr, i64_const_roundtrip_high_bits) {
    constexpr std::int64_t kBig = 0x0123'4567'89AB'CDEFLL;
    auto bytes = cupel_test::single_func_module({}, {ValType::i64}, {}, [](CodeBuilder& cb) {
        cb.i64_const(kBig);
        cb.i64_const(std::numeric_limits<std::int64_t>::min());
        cb.op(Op::drop);
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->consts.get_i64(f->code[0].a), kBig);
    CUPEL_CHECK_EQ(f->consts.get_i64(f->code[1].a), std::numeric_limits<std::int64_t>::min());
}

CUPEL_TEST(binary_instr, f64_const_is_bit_exact) {
    auto bytes = cupel_test::single_func_module({}, {ValType::f64}, {}, [](CodeBuilder& cb) {
        cb.f64_const(-0.0);
        cb.op(Op::drop);
        cb.f64_const(1.0 / 3.0);
        cb.op(Op::drop);
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;

    const auto neg_zero = f->consts.get_f64(f->code[0].a);
    CUPEL_CHECK(neg_zero == 0.0);
    CUPEL_CHECK(std::signbit(neg_zero));  // -0.0 的符号位必须保住
    CUPEL_CHECK_EQ(f->consts.get_f64(f->code[2].a), 1.0 / 3.0);
}

CUPEL_TEST(binary_instr, block_else_end_targets_are_backpatched) {
    // if (i32) { 1 } else { 2 }  —— 结果 i32，紧跟函数收尾 end
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.if_(ValType::i32);
        cb.i32_const(1);
        cb.else_();
        cb.i32_const(2);
        cb.end();
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr || f->ctrl.empty()) {
        CUPEL_CHECK(false);
        return;
    }
    const auto& ci = f->ctrl[0];
    CUPEL_CHECK(ci.kind == CtrlInfo::Kind::if_);
    CUPEL_CHECK_EQ(ci.arity, 1u);
    // pc: 0=i32.const(cond) 1=if 2=i32.const 3=else 4=i32.const 5=end 6=end(func)
    CUPEL_CHECK_EQ(f->ctrl.size(), std::size_t{1});
    CUPEL_CHECK_EQ(ci.else_pc, 3u);
    CUPEL_CHECK_EQ(ci.end_pc, 5u);
    CUPEL_CHECK_EQ(ci.jump_pc, 6u);
    CUPEL_CHECK_EQ(f->code[3].a, ci.end_pc);  // else 的跳转目标 = end_pc
}

CUPEL_TEST(binary_instr, br_target_is_resolved_to_jump_pc) {
    // block (i32) { br 0 }  —— br 的目标应直接回填成 end+1
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.i32_const(7);
        cb.br(0);
        cb.end();
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr || f->ctrl.empty()) {
        CUPEL_CHECK(false);
        return;
    }
    // pc: 0=block 1=i32.const 2=br 3=end 4=end(func)
    CUPEL_CHECK_EQ(f->code[2].op, Op::br);
    CUPEL_CHECK_EQ(f->code[2].b, 0u);            // 标签深度
    CUPEL_CHECK_EQ(f->code[2].a, f->ctrl[0].jump_pc);  // 已解析落点
    CUPEL_CHECK_EQ(f->code[2].a, 4u);
    CUPEL_CHECK_EQ(f->ctrl[0].end_pc, 3u);
}

CUPEL_TEST(binary_instr, loop_jump_target_is_start_plus_one) {
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.loop(ValType::empty);
        cb.nop();
        cb.br(0);
        cb.end();
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr || f->ctrl.empty()) {
        CUPEL_CHECK(false);
        return;
    }
    // pc: 0=loop 1=nop 2=br 3=end 4=end(func)
    CUPEL_CHECK(f->ctrl[0].kind == CtrlInfo::Kind::loop);
    CUPEL_CHECK_EQ(f->ctrl[0].jump_pc, 1u);  // loop 的 br 落点是循环体首条指令
    CUPEL_CHECK_EQ(f->ctrl[0].end_pc, 3u);
    CUPEL_CHECK_EQ(f->code[2].a, 1u);
}

CUPEL_TEST(binary_instr, memarg_offset_lands_in_instr_a) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.load(Op::i32_load, 2, 1024);
        });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    CUPEL_CHECK(m->has_memory);
    CUPEL_CHECK_EQ(m->memory_min_pages, 1u);
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->code[1].op, Op::i32_load);
    CUPEL_CHECK_EQ(f->code[1].a, 1024u);  // a = offset
    CUPEL_CHECK_EQ(f->code[1].b, 2u);     // b = align（仅供校验）
}

CUPEL_TEST(binary_instr, local_index_beyond_one_byte_leb) {
    std::vector<ValType> locals(200, ValType::i32);
    auto bytes =
        cupel_test::single_func_module({}, {ValType::i32}, locals, [](CodeBuilder& cb) {
            cb.i32_const(1);
            cb.local_set(199);
            cb.local_get(199);
        });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->locals.size(), std::size_t{200});
    CUPEL_CHECK_EQ(f->local_types_flat.size(), std::size_t{200});
    // pc: 0=const 1=local.set 2=local.get 3=end
    CUPEL_CHECK_EQ(f->code[1].a, 199u);
    CUPEL_CHECK_EQ(f->code[2].a, 199u);
}

CUPEL_TEST(binary_instr, params_precede_locals_in_index_space) {
    auto bytes = cupel_test::single_func_module(
        {ValType::i32, ValType::i64}, {ValType::i32}, {ValType::f64}, [](CodeBuilder& cb) {
            cb.local_get(0);
        });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->type.params.size(), std::size_t{2});
    CUPEL_CHECK_EQ(f->locals.size(), std::size_t{1});
    CUPEL_CHECK_EQ(f->total_locals(), 3u);
    CUPEL_CHECK(f->local_types_flat[0] == ValType::i32);
    CUPEL_CHECK(f->local_types_flat[1] == ValType::i64);
    CUPEL_CHECK(f->local_types_flat[2] == ValType::f64);
}
