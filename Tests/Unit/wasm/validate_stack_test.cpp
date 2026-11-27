// 校验层：类型栈一致性、索引合法性、内存存在性、控制结构配对（§3.3）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using namespace cupel_test;

namespace {

/// 断言"解码成功但校验失败"。
void check_invalid(const std::vector<std::byte>& bytes) {
    auto m = decode(bytes);
    if (!m) {
        ::cupel::test::check(false, "decode 本应成功", __FILE__, __LINE__);
        return;
    }
    auto st = validate(*m);
    ::cupel::test::check(st.has_value(), "validate 本应失败", __FILE__, __LINE__);
    if (st) {
        ::cupel::test::check(st->code == ErrCode::wasm_validate_failed, "错误码本应为 E_WASM_0304",
                             __FILE__, __LINE__);
    }
}

/// 断言"解码成功且校验通过"。
void check_valid(const std::vector<std::byte>& bytes) {
    auto m = decode(bytes);
    if (!m) {
        ::cupel::test::check(false, "decode 失败", __FILE__, __LINE__);
        return;
    }
    auto st = validate(*m);
    if (st) {
        ::cupel::test::check(false, std::string{"validate 失败："} + st->message, __FILE__,
                             __LINE__);
    } else {
        ::cupel::test::check(true, "validate 通过", __FILE__, __LINE__);
    }
}

}  // namespace

CUPEL_TEST(validate_stack, well_typed_add_passes) {
    check_valid(cupel_test::single_func_module(
        {ValType::i32, ValType::i32}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.local_get(1);
            cb.op(Op::i32_add);
        }));
}

CUPEL_TEST(validate_stack, mixed_operand_types_rejected) {
    // f64 与 i32 相加：类型栈不一致
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.f64_const(1.0);
        cb.i32_const(2);
        cb.op(Op::i32_add);
    }));
}

CUPEL_TEST(validate_stack, stack_underflow_rejected) {
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.op(Op::i32_add);  // 只有 1 个操作数
    }));
}

CUPEL_TEST(validate_stack, missing_return_value_rejected) {
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.nop();
    }));
}

CUPEL_TEST(validate_stack, local_index_out_of_range_rejected) {
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.local_get(3);
    }));
}

CUPEL_TEST(validate_stack, load_without_memory_rejected) {
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0);
        cb.load(Op::i32_load, 2, 0);
    }));
}

CUPEL_TEST(validate_stack, load_with_memory_passes) {
    check_valid(cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.load(Op::i32_load, 2, 0);
        }));
}

CUPEL_TEST(validate_stack, call_arity_mismatch_rejected) {
    ModuleBuilder mb{};
    const auto callee = mb.declare_func(FuncType{{ValType::i32}, {ValType::i32}});
    const auto caller = mb.declare_func(FuncType{{}, {ValType::i32}});

    CodeBuilder c0{};
    c0.local_get(0);
    c0.end();
    mb.define_func(callee, {}, std::move(c0).take());

    CodeBuilder c1{};
    c1.call(callee);  // 少传一个实参
    c1.end();
    mb.define_func(caller, {}, std::move(c1).take());
    mb.add_export("_start", ExternKind::func, caller);

    check_invalid(mb.finish());
}

CUPEL_TEST(validate_stack, call_index_out_of_range_rejected) {
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) { cb.call(9); });
    check_invalid(bytes);
}

CUPEL_TEST(validate_stack, block_result_must_be_produced) {
    // block 声明 i32 结果却什么也不留
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.end();
    }));
}

CUPEL_TEST(validate_stack, block_result_correct_passes) {
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.i32_const(5);
        cb.end();
    }));
}

CUPEL_TEST(validate_stack, unreachable_makes_stack_polymorphic) {
    // unreachable 之后是"死代码"，规范允许缺少操作数
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.op(Op::unreachable);
        cb.op(Op::i32_add);
    }));
}

CUPEL_TEST(validate_stack, br_arity_mismatch_rejected) {
    // block 无结果，但 br 时栈上多留了一个值 → 不合规（分支后栈高度必须等于目标 arity）
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::empty);
        cb.i32_const(1);
        cb.br(0);
        cb.end();
    }));
}

// ————————————————————————————————————————————————————————————————
// 规范符合项：函数体的隐式 label（spec §3.3 valid/instructions.rst）
// 校验器的标签空间必须和解码器一致：最外层那一层就是函数体自己。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(wasm_binary, implicit_function_label_br0_with_result_is_valid) {
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(7);
        cb.br(0);  // 跳到函数末尾（= return），值是函数结果
    }));
}

CUPEL_TEST(wasm_binary, implicit_function_label_br0_result_type_is_checked) {
    // 函数结果 i32，却拿 f32 分支到函数 label → 类型不符。
    // 修复前校验器把函数 label 的 arity 当 0，这类错误会被放过。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.f32_const(1.0);
        cb.br(0);
    }));
}

CUPEL_TEST(wasm_binary, implicit_function_label_br_table_function_targets_valid) {
    // br_table 的标签与 default 都能指向函数 label（最外层）。
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(7);  // 分支值（函数 label 的 arity = 1）
        cb.i32_const(0);  // br_table 索引
        cb.op(Op::br_table);
        cb.u32(1);  // 标签数
        cb.u32(0);  // label[0] = 函数 label
        cb.u32(0);  // default  = 函数 label
    }));
}

CUPEL_TEST(wasm_binary, implicit_function_label_br_table_beyond_function_label_rejected) {
    // 函数体最外层只有 1 层标签，深度 1 必须越界。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(7);
        cb.i32_const(0);
        cb.op(Op::br_table);
        cb.u32(0);  // 标签数
        cb.u32(1);  // default 深度 1 = 越界
    }));
}

CUPEL_TEST(wasm_binary, implicit_function_label_unreachable_tail_keeps_result_type) {
    // 复刻 ref 语料 br.wast 的 "as-compare-right"：
    //   (block (result i32) (f32.ne (f32.const 10) (br 0 (i32.const 42))))
    // `br 0` 之后的不可达尾把 f32 留在栈上；block 的 end 必须按**声明的结果类型**
    // 收敛栈（i32），否则会把残留的 f32 当成 block 结果，进而误报函数返回值不符。
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.f32_const(10.0f);
        cb.i32_const(42);
        cb.br(0);         // 跳到 block 末尾
        cb.op(Op::f32_ne);  // 不可达尾：留下一个 i32（但栈底有 f32）
        cb.end();
    }));
}

// 多态栈（polymorphic stack）与分支元数（branch arity）的定向用例。
//
// 每条都对应 wasm 规范测试里的一条真实断言（文件与行号写在注释里），并且都能
// 用逆向验证：把 cupel.wasm.validate.cppm 回到旧实现（全局 poly/poly_height、
// 用 loop 的结果元数当分支元数、end 不查精确栈高），下面 14 条全部变红。
//
// 放在本文件而不是新建 validate_test.cpp：§18.3 的 feature_map 门禁要求
// `Tests/Unit/**/*_test.cpp` 每个文件都在 Tests/Unit/feature_map.tsv 登记，
// 而本任务的约束不允许改 feature_map.tsv；本文件已登记（WASM-VAL-*）。
// 用例名仍按 wasm_validate.* 命名，便于 `--filter=wasm_validate` 单跑。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(wasm_validate, polymorphic_select_missing_operand_is_unknown) {
    // 复现：(func (unreachable) (f32.const 0) (i32.const 0) (select) (drop))
    // 条件 i32 已知；两个值操作数里只有 f32，另一个低于帧底 ⇒ 未知类型。
    // 旧实现把未知默认成 i32，于是与 f32 "两侧类型不同" 被误拒。
    check_valid(cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.unreachable();
        cb.f32_const(0.0f);
        cb.i32_const(0);
        cb.select();
        cb.drop();
    }));
}

CUPEL_TEST(wasm_validate, polymorphic_select_both_unknown_stays_unknown) {
    // (block (result i64) (select (unreachable) (unreachable) (unreachable)))
    // 三个操作数都未知时 select 的结果仍是未知类型（不能钉成 i32）：
    // 于是它能被当作 i64 用，而旧实现会在 i64.eqz 上误报。
    check_valid(cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.unreachable();
        cb.select();
        cb.op(Op::i64_eqz);
        cb.drop();
    }));
}

CUPEL_TEST(wasm_validate, polymorphic_select_result_not_defaulted_i32) {
    // block.wast:731 的变体：select 在不可达区里产出的未知类型不能当 i32
    // 混过 block 的结果检查（i64 结果要由 end 补形，而不是由 select 冒充 i32）。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i64);
        cb.unreachable();
        cb.select();
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, polymorphic_br_end_uses_block_result_type) {
    // 复现：(func (result i32 i64) (i32.const 2)
    //         (block (result i64) (br 0 (i32.const 1) (i64.const 7))))
    // br 弹出 i64 后整帧不可达；block 的 end 必须补 i64（而不是留下 br 前那个 i32）。
    // 旧实现 end 时 resize 到 height+arity 只是"截断"，栈顶仍是 i32 ⇒ 函数末尾报错。
    check_valid(cupel_test::single_func_module(
        {}, {ValType::i32, ValType::i64}, {}, [](CodeBuilder& cb) {
            cb.i32_const(2);
            cb.block(ValType::i64);
            cb.i32_const(1);
            cb.i64_const(7);
            cb.br(0);
            cb.end();
        }));
}

CUPEL_TEST(wasm_validate, polymorphic_br_to_block_checks_result_type) {
    // 已达不可达状态（函数开头 unreachable）但栈上是已知类型时，br 仍要按目标的
    // 结果类型做类型检查（规范附录的 note：Bot 不吞掉已知类型）。旧实现 poly 时
    // 整段跳过检查，于是把 i32 当成 i64 跳出去也能过。
    check_invalid(cupel_test::single_func_module({}, {ValType::i64}, {}, [](CodeBuilder& cb) {
        cb.unreachable();
        cb.block(ValType::i64);
        cb.i32_const(0);  // 已知 i32，被当作 block 的 i64 结果
        cb.br(0);
        cb.end();
        cb.drop();
        cb.i64_const(0);
    }));
}

CUPEL_TEST(wasm_validate, loop_branch_arity_uses_param_arity) {
    // 复现：(func (result i32) (loop (result i32) (loop (result i32) (br 1))))
    // br 1 的目标是外层 loop：分支元数 = 参数元数 = 0，不需要 i32。
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.loop(ValType::i32);
        cb.loop(ValType::i32);
        cb.br(1);
        cb.end();
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, loop_branch_arity_does_not_require_result) {
    // (func (result i32) (loop (result i32) (br 0)))：br 0 跳回循环开头，
    // 不需要为 loop 的 i32 结果提供值（结果由 loop 的 end 补形）。
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.loop(ValType::i32);
        cb.br(0);
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, loop_branch_arity_discards_extra_value) {
    // (func (result i32) (loop (result i32) (f32.const 1) (br 0)))
    // 栈顶的 f32 与 loop 的结果类型 i32 无关：跳转时随帧丢弃。
    // 旧实现按结果元数校验，会报"跳转目标的结果类型不符"。
    check_valid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.loop(ValType::i32);
        cb.f32_const(1.0f);
        cb.br(0);
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, block_end_height_rejects_extra_value) {
    // block.wast:724 (block (result i32) (i32.const 1) (i32.const 2))
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.i32_const(1);
        cb.i32_const(2);
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, block_end_height_checks_if_then_branch) {
    // if.wast:1076 then 分支多留一个值：else 处必须回到帧底。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.if_(ValType::i32);
        cb.i32_const(1);
        cb.i32_const(1);
        cb.else_();
        cb.i32_const(1);
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, block_end_height_if_without_else_result_rejected) {
    // if.wast:965 (if (result i32) (i32.const 1) (then (i32.const 1)))
    // 无 else 时 then 与（空）else 的类型必须一致 ⇒ 结果元数只能为 0。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.if_(ValType::i32);
        cb.i32_const(1);
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, block_end_height_function_body_exact) {
    // unreached-invalid.wast: (func (unreachable) (i32.const 0))
    // 不可达区里多留的值也要被函数末尾的 end 拒绝（旧实现 poly 时直接放过）。
    check_invalid(cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.unreachable();
        cb.i32_const(0);
    }));
}

CUPEL_TEST(wasm_validate, branch_operand_depth_return_cannot_cross_block) {
    // return.wast:314 (func (result i32) (i32.const 0) (block (return)))
    // block 外的 i32 不算数：return 的可用深度到 block 的帧底为止。
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0);
        cb.block(ValType::empty);
        cb.return_();
        cb.end();
    }));
}

CUPEL_TEST(wasm_validate, branch_operand_depth_br_cannot_cross_inner_block) {
    // br.wast 的 type-arg-void-vs-num-nested：
    // (func (result i32) (block (result i32) (i32.const 0) (block (br 1))))
    check_invalid(cupel_test::single_func_module({}, {ValType::i32}, {}, [](CodeBuilder& cb) {
        cb.block(ValType::i32);
        cb.i32_const(0);  // 位于外层 block 内、内层 block 外
        cb.block(ValType::empty);
        cb.br(1);  // 目标要 1 个 i32，但内层帧底以上的栈是空的
        cb.end();
        cb.end();
    }));
}

namespace {

constexpr auto operator""_b(unsigned long long v) noexcept -> std::byte {
    return static_cast<std::byte>(static_cast<std::uint8_t>(v));
}

/// 有符号 LEB128（i32/i64.const 的立即数）。
void push_sleb(std::vector<std::byte>& out, std::int64_t v) {
    bool more = true;
    while (more) {
        auto byte = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        const bool sign = (byte & 0x40) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) more = false;
        else byte |= 0x80;
        out.push_back(static_cast<std::byte>(byte));
    }
}

/// 无符号 LEB128（section 长度等）。
void push_uleb(std::vector<std::byte>& out, std::uint32_t v) {
    for (;;) {
        auto byte = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        if (v != 0) byte |= 0x80;
        out.push_back(static_cast<std::byte>(byte));
        if (v == 0) break;
    }
}

/// 初值表达式片段：i32.const v。
auto init_i32_const(std::int32_t v) -> std::vector<std::byte> {
    std::vector<std::byte> out{0x41_b};
    push_sleb(out, v);
    return out;
}

/// 初值表达式片段：f32.const bits（位型直通，避免 NaN 干扰）。
auto init_f32_const(std::uint32_t bits) -> std::vector<std::byte> {
    std::vector<std::byte> out{0x43_b};
    for (int i = 0; i < 4; ++i) {
        out.push_back(static_cast<std::byte>((bits >> (8 * i)) & 0xFF));
    }
    return out;
}

/// 往 global 段体里追加一条 global（初值按原始字节给，本函数补收尾 end）。
void append_raw_global(std::vector<std::byte>& body, ValType type, bool mut,
                       const std::vector<std::byte>& init) {
    body.push_back(static_cast<std::byte>(type));
    body.push_back(mut ? 0x01_b : 0x00_b);
    body.insert(body.end(), init.begin(), init.end());
    body.push_back(0x0B_b);
}

/// 只有一个 global 段的模块。ModuleBuilder 做不到：它只编码单条 const 形式的初值，
/// 而这里要测的恰好是"初值不是单条合法 const"的模块（§3.3.7）。
auto module_with_globals(std::vector<std::byte> globals_body) -> std::vector<std::byte> {
    std::vector<std::byte> out = cupel_test::wasm_header();
    out.push_back(0x06_b);  // global section
    push_uleb(out, static_cast<std::uint32_t>(globals_body.size()));
    out.insert(out.end(), globals_body.begin(), globals_body.end());
    return out;
}

/// 单条 global 的模块。
auto module_with_global(ValType type, bool mut, const std::vector<std::byte>& init)
    -> std::vector<std::byte> {
    std::vector<std::byte> body{0x01_b};
    append_raw_global(body, type, mut, init);
    return module_with_globals(std::move(body));
}



}  // namespace

// F22 上限 16：16 个结果的函数签名必须被接受（wasm-spec func.wast 的 16 返回值用例）。
CUPEL_TEST(wasm_validate, sixteen_results_accepted) {
    check_valid(cupel_test::single_func_module(
        {}, std::vector<ValType>(kMaxFuncResults, ValType::i32), {}, [](CodeBuilder& cb) {
            for (std::uint32_t i = 0; i < kMaxFuncResults; ++i) {
                cb.i32_const(static_cast<std::int32_t>(i));
            }
        }));
}

CUPEL_TEST(wasm_validate, strict_br_unbound_label_decodes_then_validate_rejects) {
    // br.wast:646 (func (branch "unbound-label" (br 1))) "unknown label"：
    // 函数最外层只有函数 label 一层，br 1 越界。**解码期不得失败**——规范要求
    // decode 成功、validate 拒绝；落点必须打哨兵，不能留 0（会变成跳到函数开头）。
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) { cb.br(1); });
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());  // 旧实现：这里就 ErrCode::wasm_bad_section/0303 失败
    if (!m) return;
    CUPEL_CHECK_EQ(m->funcs.size(), std::size_t{1});
    if (m->funcs.empty()) return;
    const auto& code = m->funcs[0].code;
    CUPEL_CHECK_EQ(code.size(), std::size_t{2});  // br + end
    if (code.size() >= 1) {
        // 落点必须是"未解析"哨兵：不能指向 pc 0 之类的合法位置（否则执行期会静默跳错）。
        CUPEL_CHECK_EQ(code[0].a, 0xFFFF'FFFFu);
        CUPEL_CHECK_EQ(code[0].b, 1u);  // 原始深度原样保留给 validate
    }
    const auto st = validate(*m);
    CUPEL_CHECK(st.has_value());
    if (st) {
        CUPEL_CHECK_EQ(st->code, ErrCode::wasm_validate_failed);
        // 拒绝理由必须是"标签深度"本身，不能是别的检查凑巧先失败。
        CUPEL_CHECK(st->message.contains("跳转深度越界"));
    }
}

CUPEL_TEST(wasm_validate, strict_br_if_unbound_label_decodes_then_validate_rejects) {
    // br_if.wast:653 (func (branch "unbound-label" (br_if 1 (i32.const 1)))) "unknown label"：
    // 条件本身是 i32（不触发别的检查），被拒的理由必须是标签深度。
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.i32_const(1);
        cb.br_if(1);
    });
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    const auto st = validate(*m);
    CUPEL_CHECK(st.has_value());
    if (st) {
        CUPEL_CHECK_EQ(st->code, ErrCode::wasm_validate_failed);
        CUPEL_CHECK(st->message.contains("跳转深度越界"));
    }
}

CUPEL_TEST(wasm_validate, strict_br_unbound_label_huge_depth_rejected) {
    // br.wast:654 (br 0x10000001)：深度是 u32，必须原样保留到校验期（不能截断成小数字，
    // 否则会被误判成"某个合法深度")。
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.br(0x10000001u);
    });
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->funcs[0].code[0].b, 0x10000001u);
    CUPEL_CHECK(validate(*m).has_value());
}

CUPEL_TEST(wasm_validate, strict_global_init_non_const_rejected) {
    // global.wast:298 (global f32 (f32.neg (f32.const 0))) "constant expression required"：
    // 初值只有 const / global.get / extended-const 算术是常量指令，f32.neg 不是。
    auto init = init_f32_const(0);
    init.push_back(static_cast<std::byte>(Op::f32_neg));
    check_invalid(module_with_global(ValType::f32, false, init));
}

CUPEL_TEST(wasm_validate, strict_global_init_type_mismatch_rejected) {
    // global.wast:328 (global i32 (f32.const 0)) "type mismatch"
    check_invalid(module_with_global(ValType::i32, false, init_f32_const(0)));
}

CUPEL_TEST(wasm_validate, strict_global_init_empty_rejected) {
    // global.wast:338 (global i32 (;empty instruction sequence;)) "type mismatch"：
    // 初值表达式产生 0 个值。
    check_invalid(module_with_global(ValType::i32, false, {}));
}

CUPEL_TEST(wasm_validate, strict_global_init_two_values_rejected) {
    // global.wast:333 (global i32 (i32.const 0) (i32.const 0)) "type mismatch"：
    // 两条指令留 2 个值；解码期旧实现只读第一条，剩下的字节直接把 end 吃掉。
    auto init = init_i32_const(0);
    const auto second = init_i32_const(0);
    init.insert(init.end(), second.begin(), second.end());
    check_invalid(module_with_global(ValType::i32, false, init));
}

CUPEL_TEST(wasm_validate, strict_global_init_unknown_global_rejected) {
    // global.wast:358 (global i32 (global.get 0)) 且模块里没有别的全局 "unknown global"
    std::vector<std::byte> init{0x23_b};  // global.get
    push_uleb(init, 0);
    check_invalid(module_with_global(ValType::i32, false, init));
}

CUPEL_TEST(wasm_validate, strict_global_init_mutable_global_rejected) {
    // global.wast:377 引用可变全局 ⇒ "constant expression required"（§3.3.7 要求不可变）。
    std::vector<std::byte> body{0x02_b};  // 两个全局
    append_raw_global(body, ValType::i32, true, init_i32_const(0));   // #0 可变
    std::vector<std::byte> ref{0x23_b};
    push_uleb(ref, 0);                                                // global.get 0
    append_raw_global(body, ValType::i32, false, ref);                // #1 引用 #0
    check_invalid(module_with_globals(std::move(body)));
}

CUPEL_TEST(wasm_validate, strict_global_init_prior_immutable_global_passes) {
    // global.wast:373 (module (global i32 (i32.const 0)) (global i32 (global.get 0)))：
    // 引用**定义在前**的不可变全局是合法的（extended-const 放宽后的规则）——
    // 严格化不能把这条一起打掉。
    std::vector<std::byte> body{0x02_b};
    append_raw_global(body, ValType::i32, false, init_i32_const(0));
    std::vector<std::byte> ref{0x23_b};
    push_uleb(ref, 0);
    append_raw_global(body, ValType::i32, false, ref);
    check_valid(module_with_globals(std::move(body)));
}

CUPEL_TEST(wasm_validate, strict_global_init_extended_const_passes) {
    // global.wast:19 (global $z3 i32 (i32.add (i32.sub (i32.mul 20 2) 2) 4)))：
    // extended-const 的 i32/i64 add/sub/mul 是常量指令，不能被"只允许单条 const"误杀。
    // 编码顺序：20 2 mul 2 sub 4 add（= 42，与 global.wast 同形）。
    auto init = init_i32_const(20);
    for (const auto [v, op] : {std::pair{2, Op::i32_mul}, std::pair{2, Op::i32_sub},
                               std::pair{4, Op::i32_add}}) {
        const auto part = init_i32_const(v);
        init.insert(init.end(), part.begin(), part.end());
        init.push_back(static_cast<std::byte>(op));
    }
    check_valid(module_with_global(ValType::i32, false, init));
}

CUPEL_TEST(wasm_validate, strict_data_without_memory_rejected) {
    // memory.wast:18-20 (module (data (i32.const 0))) "unknown memory"：
    // data 段只能初始化已声明的内存。
    ModuleBuilder mb{};
    mb.add_data(0, std::vector<std::uint8_t>{0x78});
    check_invalid(mb.finish());
}

CUPEL_TEST(wasm_validate, strict_memory_limits_min_gt_max_rejected) {
    // memory.wast:48 (memory 1 0) "size minimum must not be greater than maximum"
    ModuleBuilder mb{};
    mb.set_memory(2, 1);
    check_invalid(mb.finish());
}

CUPEL_TEST(wasm_validate, strict_memory_limits_min_over_65536_pages_rejected) {
    // memory.wast:52-60 (memory 65537/2^31/2^32-1) "memory size must be at most 65536 pages"
    for (const std::uint32_t pages : {65537u, 2147483648u, 4294967295u}) {
        ModuleBuilder mb{};
        mb.set_memory(pages, 0);
        check_invalid(mb.finish());
    }
}

CUPEL_TEST(wasm_validate, strict_memory_limits_max_over_65536_pages_rejected) {
    // memory.wast:64-72 (memory 0 65537/2^31/2^32-1)
    for (const std::uint32_t pages : {65537u, 2147483648u, 4294967295u}) {
        ModuleBuilder mb{};
        mb.set_memory(0, pages);
        check_invalid(mb.finish());
    }
}

CUPEL_TEST(wasm_validate, strict_memory_limits_65536_pages_passes) {
    // 上限是**闭区间**：正好 65536 页（4 GiB）合法，min == max 也合法。
    ModuleBuilder mb{};
    mb.set_memory(65536, 65536);
    check_valid(mb.finish());
}
