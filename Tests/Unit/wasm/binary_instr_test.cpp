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
    const auto& ci = f->ctrl[1];  // ctrl[0] 是函数体的隐式 label
    CUPEL_CHECK(ci.kind == CtrlInfo::Kind::if_);
    CUPEL_CHECK_EQ(ci.arity, 1u);
    // pc: 0=i32.const(cond) 1=if 2=i32.const 3=else 4=i32.const 5=end 6=end(func)
    CUPEL_CHECK_EQ(f->ctrl.size(), std::size_t{2});
    CUPEL_CHECK_EQ(f->ctrl[0].kind, CtrlInfo::Kind::block);  // 函数体隐式 label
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
    CUPEL_CHECK_EQ(f->code[2].a, f->ctrl[1].jump_pc);  // 已解析落点
    CUPEL_CHECK_EQ(f->code[2].a, 4u);
    CUPEL_CHECK_EQ(f->ctrl[1].end_pc, 3u);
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
    CUPEL_CHECK(f->ctrl[1].kind == CtrlInfo::Kind::loop);
    CUPEL_CHECK_EQ(f->ctrl[1].jump_pc, 1u);  // loop 的 br 落点是循环体首条指令
    CUPEL_CHECK_EQ(f->ctrl[1].end_pc, 3u);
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

// ————————————————————————————————————————————————————————————————
// 规范符合项 ①：函数体自身的隐式 label（spec §3.3 valid/instructions.rst）
// 函数体是一个 label，所以 `br 0` 在函数最外层合法（= 跳到函数末尾，等价 return）。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(wasm_binary, implicit_function_label_br0_at_function_top_level) {
    // 最小复现：(module (func (export "f") (br 0)))；修复前是 E_WASM_0303。
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(7);
        cb.br(0);  // 目标 = 函数体 label
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;

    // ctrl[0] 恒为函数体的隐式 label，arity/结果类型来自函数签名。
    CUPEL_CHECK_EQ(f->ctrl.size(), std::size_t{1});
    CUPEL_CHECK(f->ctrl[0].kind == CtrlInfo::Kind::block);
    CUPEL_CHECK_EQ(f->ctrl[0].arity, 1u);
    CUPEL_CHECK(f->ctrl[0].result == ValType::i32);

    // pc: 0=i32.const 1=br 2=end(func)
    CUPEL_CHECK_EQ(f->code[1].op, Op::br);
    CUPEL_CHECK_EQ(f->code[1].b, 0u);  // 编码里的深度
    // 落点必须是收尾 end 本身（不是 end+1：那已经在函数体之外，解释器会 pc 越界）。
    CUPEL_CHECK_EQ(f->code[1].a, f->ctrl[0].end_pc);
    CUPEL_CHECK_EQ(f->code[1].a, 2u);
}

CUPEL_TEST(wasm_binary, implicit_function_label_counts_as_outermost_block) {
    // 一层 block 里的 `br 1` 指向函数体的 label；`br 2` 仍然越界。
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::empty);
        cb.br(1);
        cb.end();
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    // pc: 0=block 1=br 2=end(block) 3=end(func)
    CUPEL_CHECK_EQ(f->ctrl.size(), std::size_t{2});
    CUPEL_CHECK_EQ(f->code[1].op, Op::br);
    CUPEL_CHECK_EQ(f->code[1].b, 1u);
    CUPEL_CHECK_EQ(f->code[1].a, f->ctrl[0].end_pc);  // 函数 label 的落点
    CUPEL_CHECK_EQ(f->code[1].a, 3u);

    auto bad = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::empty);
        cb.br(2);  // 只有 block + 函数 label 两层
        cb.end();
    });
    // 越界深度**不在解码期失败**：规范的 assert_invalid 要求 decode 成功、validate 拒绝
    //（test/core/br.wast:646 "unknown label"）。落点打"未解析"哨兵，不是合法 pc。
    auto rejected = decode(bad);
    CUPEL_CHECK(rejected.has_value());
    if (rejected) {
        const auto* bf = cupel_test::first_func(*rejected);
        CUPEL_CHECK(bf != nullptr);
        if (bf != nullptr) {
            CUPEL_CHECK_EQ(bf->code[1].op, Op::br);
            CUPEL_CHECK_EQ(bf->code[1].b, 2u);            // 原始深度原样保留
            CUPEL_CHECK_EQ(bf->code[1].a, 0xFFFF'FFFFu);  // 未解析哨兵
        }
        CUPEL_CHECK(validate(*rejected).has_value());
    }
}

CUPEL_TEST(wasm_binary, implicit_function_label_br_table_default) {
    // `br_table` 的标签表与 default 也共享同一个标签空间。
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(9);  // 分支值
        cb.i32_const(0);  // 索引
        cb.op(Op::br_table);
        cb.u32(0);  // 标签数
        cb.u32(0);  // default = 函数体 label
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->br_tables.size(), std::size_t{1});
    CUPEL_CHECK_EQ(f->br_tables[0].size(), std::size_t{1});
    CUPEL_CHECK_EQ(f->br_tables[0][0], 0u);
    CUPEL_CHECK_EQ(f->code[2].op, Op::br_table);
    CUPEL_CHECK_EQ(f->code[2].b, 0u);  // default 深度
}

// ————————————————————————————————————————————————————————————————
// 规范符合项 ②：浮点常量按位搬运（signaling NaN 不得被 quiet）
// `(f32.const nan:0x0f1e2)` 的位型是 0x7f80f1e2；经 float 中转会变成 0x7fc0f1e2。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(wasm_binary, f32_snan_roundtrip_preserves_bits) {
    constexpr std::uint32_t kPosSnan = 0x7F80'F1E2u;  // quiet 位为 0 的 NaN
    constexpr std::uint32_t kNegSnan = 0xFF80'F1E2u;
    auto bytes = cupel_test::single_func_module({}, {ValType::f32}, {}, [&](CodeBuilder& cb) {
        cb.f32_const(std::bit_cast<float>(kPosSnan));
        cb.op(Op::drop);
        cb.f32_const(std::bit_cast<float>(kNegSnan));
    });

    // 编码侧：`f32.const` 的立即数必须是原样小端 4 字节。
    bool encoded_raw = false;
    for (std::size_t i = 0; i + 4 < bytes.size(); ++i) {
        if (bytes[i] == std::byte{0x43} && bytes[i + 1] == std::byte{0xE2} &&
            bytes[i + 2] == std::byte{0xF1} && bytes[i + 3] == std::byte{0x80} &&
            bytes[i + 4] == std::byte{0x7F}) {
            encoded_raw = true;
            break;
        }
    }
    CUPEL_CHECK(encoded_raw);

    // 解码侧：常量池里的位型一字不差。
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->code[0].op, Op::f32_const);
    CUPEL_CHECK_EQ(f->consts.get_f32_bits(f->code[0].a), kPosSnan);
    CUPEL_CHECK_EQ(f->consts.get_f32_bits(f->code[2].a), kNegSnan);
}

CUPEL_TEST(wasm_binary, f32_snan_roundtrip_f64_counterpart_also_exact) {
    // f64 走的是同一条"按位搬运"路径（不能经 double 中转）；位型取自
    // ref 语料 float_misc.wast 里的 `f64.const nan:0x0f1e27a6b`。
    constexpr std::uint64_t kSnan64 = 0x7FF0'0F1E'27A6'B000ull;
    auto bytes = cupel_test::single_func_module({}, {ValType::f64}, {}, [&](CodeBuilder& cb) {
        cb.f64_const(std::bit_cast<double>(kSnan64));
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->code[0].op, Op::f64_const);
    CUPEL_CHECK_EQ(f->consts.get_f64_bits(f->code[0].a), kSnan64);
}

// 尾调用提案（tail-call）：0x12 = return_call（u32 funcidx）、
// 0x13 = return_call_indirect（u32 typeidx + u32 tableidx）。这两条指令以前被当成
// "未知 opcode"，解码器的 `op_is_known` 表与 `imm_of` 分类都必须登记它们。
CUPEL_TEST(binary_instr, tail_call_opcodes_decode_immediates) {
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.return_call(0);  // 自尾调用：funcidx = 0
    });
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    const auto* f = cupel_test::first_func(*m);
    if (f == nullptr) return;
    CUPEL_CHECK_EQ(f->code.size(), std::size_t{3});  // i32.const + return_call + end
    CUPEL_CHECK(f->code[1].op == Op::return_call);
    CUPEL_CHECK_EQ(f->code[1].a, 0u);  // funcidx 原样保留
    CUPEL_CHECK_EQ(f->code[2].op, Op::end);

    auto bytes2 = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0);                  // 表槽下标
        cb.return_call_indirect(0, 1);    // typeidx=0, tableidx=1
    });
    auto m2 = expect_decode(bytes2);
    CUPEL_CHECK(m2.has_value());
    if (!m2) return;
    const auto* f2 = cupel_test::first_func(*m2);
    if (f2 == nullptr) return;
    CUPEL_CHECK(f2->code[1].op == Op::return_call_indirect);
    CUPEL_CHECK_EQ(f2->code[1].a, 0u);  // typeidx
    CUPEL_CHECK_EQ(f2->code[1].b, 1u);  // tableidx
}

// ④ 校验：`return_call` 的结果类型必须与**当前函数**的返回类型完全一致。
// （spec return_call.wast:146-167 的 "type mismatch"；这里当前函数返回 i32，
// 被调函数返回 i64 ⇒ decode 成功、validate 必须拒。）
CUPEL_TEST(wasm_validate, return_call_result_type_mismatch_rejected) {
    ModuleBuilder mb{};
    const auto callee = mb.declare_func(FuncType{{}, {ValType::i64}});
    const auto caller = mb.declare_func(FuncType{{}, {ValType::i32}});
    CodeBuilder c0{};
    c0.i64_const(1);
    c0.end();
    mb.define_func(callee, {}, std::move(c0).take());
    CodeBuilder c1{};
    c1.return_call(callee);
    c1.end();
    mb.define_func(caller, {}, std::move(c1).take());
    mb.add_export("_start", ExternKind::func, caller);

    auto m = decode(mb.finish());
    CUPEL_CHECK(m.has_value());  // decode 必须成功——错的是类型，不是编码
    if (!m) return;
    const auto st = validate(*m);
    CUPEL_CHECK(st.has_value());
    if (st) {
        CUPEL_CHECK_EQ(st->code, ErrCode::wasm_validate_failed);
        // 拒绝理由必须是"结果类型不一致"，不能是别的检查凑巧先失败。
        CUPEL_CHECK(st->message.contains("结果类型"));
    }
}

// ④' 校验：`return_call_indirect` 的 typeidx 必须存在、table 必须存在。
CUPEL_TEST(wasm_validate, return_call_indirect_unknown_type_or_table_rejected) {
    // (a) typeidx 越界：模块只有一个类型，指令却用 type 7。
    auto bytes = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0);
        cb.return_call_indirect(7, 0);
    });
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (m) {
        const auto st = validate(*m);
        CUPEL_CHECK(st.has_value());
        if (st) CUPEL_CHECK(st->message.contains("类型索引越界"));
    }

    // (b) table 不存在：模块没有任何表。
    auto bytes2 = cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0);
        cb.return_call_indirect(0, 0);
    });
    auto m2 = decode(bytes2);
    CUPEL_CHECK(m2.has_value());
    if (m2) {
        const auto st = validate(*m2);
        CUPEL_CHECK(st.has_value());
        if (st) CUPEL_CHECK(st->message.contains("表索引越界"));
    }
}

// 可通过校验；名字、宽度表、自然对齐三者一致。这是一条"漏登记"哨兵：将来新增
// 某条窄形态却忘了接进解码器 / 校验器时，这里会立刻变红。
CUPEL_TEST(binary_instr, all_atomic_opcodes_decode_and_validate) {
    for (std::uint16_t sub = 0x10; sub <= 0x4E; ++sub) {
        const auto op = static_cast<Op>(0xFE00u | sub);
        CUPEL_CHECK(op_name(op) != std::string_view{"?"});
        const auto width = atomic_mem_width(op);
        CUPEL_CHECK(width == 1u || width == 2u || width == 4u || width == 8u);
        const auto want_align = width == 1u ? 0u : width == 2u ? 1u : width == 4u ? 2u : 3u;
        CUPEL_CHECK_EQ(atomic_natural_align(op), want_align);

        const auto vt = atomic_value_type(op);
        auto bytes = cupel_test::single_func_module_with_memory(
            {}, {}, {}, 1, [&](CodeBuilder& cb) {
                cb.i32_const(0);  // addr
                if (atomic_is_cmpxchg(op)) {
                    // 栈序 [addr, expected, replacement]：两个操作数同类型。
                    if (vt == ValType::i64) {
                        cb.i64_const(1);
                        cb.i64_const(2);
                    } else {
                        cb.i32_const(1);
                        cb.i32_const(2);
                    }
                } else if (!atomic_is_load(op)) {
                    if (vt == ValType::i64) cb.i64_const(1);
                    else cb.i32_const(1);
                }
                cb.op(op);
                cb.u32(want_align);
                cb.u32(0);
                if (!atomic_is_store(op)) cb.op(Op::drop);  // 函数无返回值：丢弃结果
            });
        auto m = expect_decode(bytes);
        CUPEL_CHECK(m.has_value());
        if (!m) continue;
        const auto st = validate(*m);
        CUPEL_CHECK(!st.has_value());
        if (st) {
            ::cupel::test::check(false,
                                 std::format("{} 校验失败：{}", op_name(op), st->message),
                                 __FILE__, __LINE__);
        }
    }
}
