// 校验层：类型栈一致性、索引合法性、内存存在性、控制结构配对（§3.3）。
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

// ————————————————————————————————————————————————————————————————
// §3.3.7 全局初值：`extended-const` 必须**真的被求值**
//
// 已登记偏差（docs/deviations.md 2026-11-28 §3.3.7）：`Global::init` 原先只在初值是
// "单条 `t.const` / 单条 `global.get`"时才填值；`i32`/`i64` 的 add·sub·mul 串起来
// （extended-const）虽然**校验合法**、`init` 却恒为 0。解释器实例化时只读
// `init`（`globals_[i] = module->globals[i].init`），于是一个**合法**模块被读成 0。
// 现在 decode 期对 `init_expr` 做常量折叠，`init_expr` 原样保留。
// 每条都带逆向验证：把折叠去掉，这些断言立刻红。
// ————————————————————————————————————————————————————————————————

namespace {

void push_i32_const(std::vector<std::byte>& out, std::int32_t v) {
    out.push_back(0x41_b);
    push_sleb(out, v);
}
void push_i64_const(std::vector<std::byte>& out, std::int64_t v) {
    out.push_back(0x42_b);
    push_sleb(out, v);
}
void push_op(std::vector<std::byte>& out, Op op) { out.push_back(static_cast<std::byte>(op)); }
void push_global_get(std::vector<std::byte>& out, std::uint32_t idx) {
    out.push_back(0x23_b);
    push_uleb(out, idx);
}

/// 一个 global（初值按原始字节给）+ 一个导出函数 "get"（体是 `global.get 0`）。
/// 用途：证明折算出来的值**真的进了解释器**，而不是只改了解码后的结构体字段。
auto module_with_global_getter(ValType type, const std::vector<std::byte>& init)
    -> std::vector<std::byte> {
    auto section = [](std::vector<std::byte>& out, std::uint8_t id,
                      const std::vector<std::byte>& body) {
        out.push_back(static_cast<std::byte>(id));
        push_uleb(out, static_cast<std::uint32_t>(body.size()));
        out.insert(out.end(), body.begin(), body.end());
    };
    std::vector<std::byte> out = cupel_test::wasm_header();
    // type 段：1 个类型 () -> type
    std::vector<std::byte> tb{};
    push_uleb(tb, 1);
    tb.push_back(0x60_b);
    push_uleb(tb, 0);
    push_uleb(tb, 1);
    tb.push_back(static_cast<std::byte>(type));
    section(out, 0x01, tb);
    // function 段：1 个函数，类型 0
    std::vector<std::byte> fb{};
    push_uleb(fb, 1);
    push_uleb(fb, 0);
    section(out, 0x03, fb);
    // global 段：1 条
    std::vector<std::byte> gb{0x01_b};
    append_raw_global(gb, type, false, init);
    section(out, 0x06, gb);
    // export 段："get" -> func 0
    std::vector<std::byte> eb{};
    push_uleb(eb, 1);
    push_uleb(eb, 3);
    for (const char c : std::string_view{"get"}) eb.push_back(static_cast<std::byte>(c));
    eb.push_back(0x00_b);
    push_uleb(eb, 0);
    section(out, 0x07, eb);
    // code 段：0 个局部 + global.get 0
    std::vector<std::byte> body{};
    push_uleb(body, 0);
    push_global_get(body, 0);
    body.push_back(0x0B_b);
    std::vector<std::byte> cb{};
    push_uleb(cb, 1);
    push_uleb(cb, static_cast<std::uint32_t>(body.size()));
    cb.insert(cb.end(), body.begin(), body.end());
    section(out, 0x0A, cb);
    return out;
}

/// 装载 + 校验通过 + 调 "get" 拿到的值（失败返回 nullopt）。
auto load_and_get(std::vector<std::byte> bytes) -> std::optional<std::uint64_t> {
    auto vm = interp::Vm::load(std::move(bytes));
    if (!vm) return std::nullopt;
    const std::vector<std::uint64_t> no_args{};
    auto r = vm->invoke(0, no_args);
    if (!r) return std::nullopt;
    return std::optional<std::uint64_t>{*r};
}

}  // namespace

// ① 平坦写法：`(global i32 (i32.const 1) (i32.const 2) (i32.add))` 装载后 init == 3。
CUPEL_TEST(wasm_global_init, extended_const_flat_add_folds_to_value) {
    std::vector<std::byte> init{};
    push_i32_const(init, 1);
    push_i32_const(init, 2);
    push_op(init, Op::i32_add);

    const auto bytes = module_with_global(ValType::i32, false, init);
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->globals.size(), std::size_t{1});
    if (m->globals.empty()) return;
    CUPEL_CHECK_EQ(m->globals[0].init, std::uint64_t{3});
    // `init_expr` 必须原样保留（诊断 / 反汇编仍要看原始指令序列）。
    CUPEL_CHECK_EQ(m->globals[0].init_expr.size(), std::size_t{3});

    // 端到端：解释器实例化只读 `Global::init`，所以它读到的也必须是 3。
    const auto got = load_and_get(module_with_global_getter(ValType::i32, init));
    CUPEL_CHECK(got.has_value());
    if (got) CUPEL_CHECK_EQ(*got, std::uint64_t{3});
}

// ② 前序全局参与：`(global.get 0) (i32.const 1) (i32.add)` 要按前一条的值算。
CUPEL_TEST(wasm_global_init, extended_const_reads_preceding_immutable_global) {
    std::vector<std::byte> body{0x02_b};  // 两个全局
    append_raw_global(body, ValType::i32, false, init_i32_const(5));
    std::vector<std::byte> init{};
    push_global_get(init, 0);
    push_i32_const(init, 1);
    push_op(init, Op::i32_add);
    append_raw_global(body, ValType::i32, false, init);

    auto m = decode(module_with_globals(std::move(body)));
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->globals.size(), std::size_t{2});
    if (m->globals.size() < 2) return;
    CUPEL_CHECK_EQ(m->globals[0].init, std::uint64_t{5});
    CUPEL_CHECK_EQ(m->globals[1].init, std::uint64_t{6});
}

// 位宽语义：i32/i64 的 add·sub·mul 必须按目标位宽**回绕**（wasm 整数运算无 UB、
// 不饱和），并且 global.wast:19-20 的 z3/z4 形状要算出规范给的值（42 / 43）。
CUPEL_TEST(wasm_global_init, extended_const_wraps_at_target_width) {
    // global.wast:19 = 20*2 - 2 + 4 = 42
    std::vector<std::byte> z3{};
    push_i32_const(z3, 20);
    push_i32_const(z3, 2);
    push_op(z3, Op::i32_mul);
    push_i32_const(z3, 2);
    push_op(z3, Op::i32_sub);
    push_i32_const(z3, 4);
    push_op(z3, Op::i32_add);
    auto m32 = decode(module_with_global(ValType::i32, false, z3));
    CUPEL_CHECK(m32.has_value());
    if (m32 && !m32->globals.empty()) {
        CUPEL_CHECK_EQ(m32->globals[0].init, std::uint64_t{42});
    }

    // global.wast:20 = 20*2 - 2 + 5 = 43（i64 同形）
    std::vector<std::byte> z4{};
    push_i64_const(z4, 20);
    push_i64_const(z4, 2);
    push_op(z4, Op::i64_mul);
    push_i64_const(z4, 2);
    push_op(z4, Op::i64_sub);
    push_i64_const(z4, 5);
    push_op(z4, Op::i64_add);
    auto m64 = decode(module_with_global(ValType::i64, false, z4));
    CUPEL_CHECK(m64.has_value());
    if (m64 && !m64->globals.empty()) {
        CUPEL_CHECK_EQ(m64->globals[0].init, std::uint64_t{43});
    }

    // 回绕：i32 的 0x4000'0000 * 4 = 2^32 → 0（不能是 UB，也不能饱和成 0xFFFF'FFFF）
    std::vector<std::byte> wrap32{};
    push_i32_const(wrap32, 0x40000000);
    push_i32_const(wrap32, 4);
    push_op(wrap32, Op::i32_mul);
    auto mw32 = decode(module_with_global(ValType::i32, false, wrap32));
    CUPEL_CHECK(mw32.has_value());
    if (mw32 && !mw32->globals.empty()) {
        CUPEL_CHECK_EQ(mw32->globals[0].init, std::uint64_t{0});
    }

    // 回绕：i64 的 (-1) + 1 = 0，再 - 1 = 0xFFFF'FFFF'FFFF'FFFF
    std::vector<std::byte> wrap64{};
    push_i64_const(wrap64, -1);
    push_i64_const(wrap64, 1);
    push_op(wrap64, Op::i64_add);
    push_i64_const(wrap64, 1);
    push_op(wrap64, Op::i64_sub);
    auto mw64 = decode(module_with_global(ValType::i64, false, wrap64));
    CUPEL_CHECK(mw64.has_value());
    if (mw64 && !mw64->globals.empty()) {
        CUPEL_CHECK_EQ(mw64->globals[0].init, std::uint64_t{0xFFFF'FFFF'FFFF'FFFFull});
    }
}

// ③ 负向回归：`global.get` 只能指**前序**且**不可变**的全局。
// 折叠器不许"猜"——折不出来就保留 0，并且 validate 仍要拒（规则没被放宽）。
CUPEL_TEST(wasm_global_init, extended_const_global_get_must_be_prior_and_immutable) {
    // 指向前序**可变**全局：#1 折不出来（保持 0），validate 拒。
    {
        std::vector<std::byte> body{0x02_b};
        append_raw_global(body, ValType::i32, true, init_i32_const(7));  // #0 可变
        std::vector<std::byte> init{};
        push_global_get(init, 0);
        push_i32_const(init, 1);
        push_op(init, Op::i32_add);
        append_raw_global(body, ValType::i32, false, init);  // #1 引用 #0
        auto m = decode(module_with_globals(std::move(body)));
        CUPEL_CHECK(m.has_value());
        if (!m) return;
        if (m->globals.size() >= 2) {
            CUPEL_CHECK_EQ(m->globals[1].init, std::uint64_t{0});  // 不许把 7+1 算出来
        }
        const auto st = validate(*m);
        CUPEL_CHECK(st.has_value());
        if (st) CUPEL_CHECK(st->message.contains("可变全局"));
    }
    // 指向**后面**的全局（此时它还不在索引空间里）：validate 拒（unknown global）。
    {
        std::vector<std::byte> body{0x02_b};
        std::vector<std::byte> init{};
        push_global_get(init, 1);  // #0 引用 #1（后序）
        push_i32_const(init, 1);
        push_op(init, Op::i32_add);
        append_raw_global(body, ValType::i32, false, init);
        append_raw_global(body, ValType::i32, false, init_i32_const(0));
        auto m = decode(module_with_globals(std::move(body)));
        CUPEL_CHECK(m.has_value());
        if (!m) return;
        if (!m->globals.empty()) {
            CUPEL_CHECK_EQ(m->globals[0].init, std::uint64_t{0});
        }
        const auto st = validate(*m);
        CUPEL_CHECK(st.has_value());
        if (st) CUPEL_CHECK(st->message.contains("未知全局"));
    }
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

// ————————————————————————————————————————————————————————————————
// 导出与段语义（spec: exports.wast / elem.wast / data.wast / table.wast）
//
// 这组用例覆盖的是"模块级"规则，不是函数体内的类型栈：
//   · 导出（§3.4.5）：名字唯一 + 索引落在各自索引空间；
//   · 段（§3.4.9 / §3.4.10）：目标表/内存必须存在、偏移必须是 i32 常量表达式；
//   · 实例化（§4.5.4）：段越界是**实例化期 trap**，不是模块非法。
// 每条都带"逆向验证"：把违规点改回合法后，同一形状必须通过——证明拒绝/生效的
// 确实是被测那条规则，而不是别的检查凑巧先挂。
// ————————————————————————————————————————————————————————————————

namespace {

/// 一条空函数（无参无结果），给导出/元素段当索引用。
auto add_empty_func(ModuleBuilder& mb) -> std::uint32_t {
    const auto f = mb.declare_func(FuncType{});
    CodeBuilder cb{};
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    return f;
}

/// 断言"解码成功、校验失败，且理由里出现 substr"。
void check_invalid_reason(const std::vector<std::byte>& bytes, std::string_view substr) {
    auto m = decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    const auto st = validate(*m);
    CUPEL_CHECK(st.has_value());
    if (!st) return;
    CUPEL_CHECK(st->code == ErrCode::wasm_validate_failed);
    CUPEL_CHECK(st->message.contains(substr));
}

/// 造一个"memory 段（可选）+ 一个 active data 段"的模块。
/// data 段用 flags=2（显式 memory 索引）编码，偏移表达式按原始字节给：
/// ModuleBuilder 只会写 flags=0 + 单条 i32.const，覆盖不到这两类非法形态。
auto module_with_active_data(bool with_memory, std::uint32_t memory_index,
                             const std::vector<std::byte>& offset_expr)
    -> std::vector<std::byte> {
    std::vector<std::byte> out = cupel_test::wasm_header();
    if (with_memory) {
        out.push_back(0x05_b);  // memory section
        push_uleb(out, 3);
        push_uleb(out, 1);      // 1 个内存
        out.push_back(0x00_b);  // limits：只有 min
        push_uleb(out, 1);      // 1 页
    }
    std::vector<std::byte> body{};
    push_uleb(body, 1);   // 1 个 data 段
    push_uleb(body, 2);   // flags=2：active + memoryidx
    push_uleb(body, memory_index);
    body.insert(body.end(), offset_expr.begin(), offset_expr.end());
    body.push_back(0x0B_b);  // 偏移表达式收尾
    push_uleb(body, 0);      // 空 vec(byte)
    out.push_back(0x0B_b);   // data section
    push_uleb(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

/// 造一个"table 段 + 一个 active elem 段"的模块：elem 用 flags=2 显式给表下标，
/// 偏移表达式按原始字节给（覆盖"偏移不是单条 i32.const"的非法形态）。
auto module_with_active_elem(std::uint32_t table_index,
                             const std::vector<std::byte>& offset_expr, std::uint32_t table_size)
    -> std::vector<std::byte> {
    std::vector<std::byte> out = cupel_test::wasm_header();
    // table section：count=1，reftype=funcref，limits(min,max)
    std::vector<std::byte> tables{};
    push_uleb(tables, 1);
    tables.push_back(0x70_b);  // funcref
    tables.push_back(0x01_b);  // limits：min + max
    push_uleb(tables, table_size);
    push_uleb(tables, table_size);
    out.push_back(0x04_b);
    push_uleb(out, static_cast<std::uint32_t>(tables.size()));
    out.insert(out.end(), tables.begin(), tables.end());
    // elem section：count=1，flags=2，tableidx，offset expr，elemkind=0，vec(funcidx)=0
    std::vector<std::byte> body{};
    push_uleb(body, 1);
    push_uleb(body, 2);
    push_uleb(body, table_index);
    body.insert(body.end(), offset_expr.begin(), offset_expr.end());
    body.push_back(0x0B_b);  // 偏移表达式收尾
    body.push_back(0x00_b);  // elemkind = funcref
    push_uleb(body, 0);      // 空 vec(funcidx)
    out.push_back(0x09_b);
    push_uleb(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
    return out;
}

}  // namespace

// exports.wast:57-93 "duplicate export name"：同一名字导出两次即非法，
// 哪怕两次指向同一个索引（所以不能靠"索引去重"通过）。
CUPEL_TEST(wasm_exports, duplicate_export_name_rejected) {
    ModuleBuilder bad{};
    const auto f = add_empty_func(bad);
    bad.add_export("a", ExternKind::func, f);
    bad.add_export("a", ExternKind::func, f);
    check_invalid_reason(bad.finish(), "duplicate export name");

    // 逆向验证：只把第二个名字改掉，同一形状必须通过。
    ModuleBuilder ok{};
    const auto g = add_empty_func(ok);
    ok.add_export("a", ExternKind::func, g);
    ok.add_export("b", ExternKind::func, g);
    check_valid(ok.finish());
}

// exports.wast:150-162 "unknown table"：导出索引越界。
CUPEL_TEST(wasm_exports, table_export_index_out_of_bounds_rejected) {
    ModuleBuilder bad{};
    (void)bad.add_table(Table{ValType::funcref, 0, 0});
    bad.add_export("a", ExternKind::table, 1);
    check_invalid_reason(bad.finish(), "unknown table");

    ModuleBuilder ok{};
    (void)ok.add_table(Table{ValType::funcref, 0, 0});
    ok.add_export("a", ExternKind::table, 0);
    check_valid(ok.finish());
}

// exports.wast:206-218 "unknown memory"：v0.2 只有 0 号内存，导出 1 号即越界。
CUPEL_TEST(wasm_exports, memory_export_index_out_of_bounds_rejected) {
    ModuleBuilder bad{};
    bad.set_memory(0, 0);
    bad.add_export("a", ExternKind::memory, 1);
    check_invalid_reason(bad.finish(), "unknown memory");

    ModuleBuilder ok{};
    ok.set_memory(0, 0);
    ok.add_export("a", ExternKind::memory, 0);
    check_valid(ok.finish());
}

// exports.wast:190-200 "unknown global"：全局索引越界。
CUPEL_TEST(wasm_exports, global_export_index_out_of_bounds_rejected) {
    Global g{};
    g.type = ValType::i32;
    g.init = 0;
    g.init_expr = {};

    ModuleBuilder bad{};
    (void)bad.add_global(g);
    bad.add_export("a", ExternKind::global, 1);
    check_invalid_reason(bad.finish(), "unknown global");

    ModuleBuilder ok{};
    (void)ok.add_global(g);
    ok.add_export("a", ExternKind::global, 0);
    check_valid(ok.finish());
}

// data.wast:336-348 "unknown memory 1"：active 段的 memory 索引必须是 0 号内存。
CUPEL_TEST(wasm_segments, data_segment_memory_index_out_of_bounds_rejected) {
    check_invalid_reason(module_with_active_data(true, 1, init_i32_const(0)), "unknown memory");
    // 逆向验证：memory 索引改回 0，同一字节形状必须通过。
    check_valid(module_with_active_data(true, 0, init_i32_const(0)));
}

// data.wast:412-444：偏移必须是"恰好产生 1 个 i32 的常量表达式"。
CUPEL_TEST(wasm_segments, data_offset_must_be_single_i32_const_expression) {
    auto two_values = init_i32_const(0);
    const auto second = init_i32_const(0);
    two_values.insert(two_values.end(), second.begin(), second.end());
    check_invalid_reason(module_with_active_data(true, 0, two_values), "产生 2 个值");

    // 空表达式（只有收尾 end）同样非法。
    check_invalid_reason(module_with_active_data(true, 0, {}), "产生 0 个值");
}

// data.wast:446-478 "constant expression required"：nop 不是常量指令。
CUPEL_TEST(wasm_segments, data_offset_nop_rejected) {
    std::vector<std::byte> expr{0x01_b};  // nop
    const auto c = init_i32_const(0);
    expr.insert(expr.end(), c.begin(), c.end());
    check_invalid_reason(module_with_active_data(true, 0, expr), "constant expression required");
}

// table.wast:23-24 / elem.wast:721 "unknown table"：没有表却有主动元素段。
CUPEL_TEST(wasm_segments, elem_segment_without_table_rejected) {
    ModuleBuilder bad{};
    const auto f = add_empty_func(bad);
    bad.add_elem(ElemSegment{0, 0, {f}});
    check_invalid_reason(bad.finish(), "unknown table");

    // 逆向验证：补一张表就合法。
    ModuleBuilder ok{};
    const auto g = add_empty_func(ok);
    (void)ok.add_table(Table{ValType::funcref, 1, 1});
    ok.add_elem(ElemSegment{0, 0, {g}});
    check_valid(ok.finish());
}

// elem.wast:748-756 "type mismatch" / 786-808 "constant expression required"：
// 元素段偏移也必须是"恰好 1 个 i32 的常量表达式"。
CUPEL_TEST(wasm_segments, elem_offset_must_be_single_i32_const_expression) {
    auto two_values = init_i32_const(0);
    const auto second = init_i32_const(0);
    two_values.insert(two_values.end(), second.begin(), second.end());
    check_invalid_reason(module_with_active_elem(0, two_values, 1), "产生 2 个值");
    check_invalid_reason(module_with_active_elem(0, {}, 1), "产生 0 个值");

    std::vector<std::byte> nop_expr{0x01_b};  // nop
    const auto c = init_i32_const(0);
    nop_expr.insert(nop_expr.end(), c.begin(), c.end());
    check_invalid_reason(module_with_active_elem(0, nop_expr, 1), "constant expression required");

    // 逆向验证：同一形状配单条 i32.const 必须通过。
    check_valid(module_with_active_elem(0, init_i32_const(0), 1));
}

// elem.wast:721 / table.wast:23 "unknown table"：元素段指向不存在的表。
CUPEL_TEST(wasm_segments, elem_segment_table_index_out_of_bounds_rejected) {
    ModuleBuilder bad{};
    const auto f = add_empty_func(bad);
    (void)bad.add_table(Table{ValType::funcref, 1, 1});
    bad.add_elem(ElemSegment{1, 0, {f}});  // 只有 0 号表
    check_invalid_reason(bad.finish(), "unknown table");

    // 逆向验证：两张表时指向 1 号表是合法的。
    ModuleBuilder ok{};
    const auto g = add_empty_func(ok);
    (void)ok.add_table(Table{ValType::funcref, 1, 1});
    (void)ok.add_table(Table{ValType::funcref, 1, 1});
    ok.add_elem(ElemSegment{1, 0, {g}});
    check_valid(ok.finish());
}

// table.wast:26-33 "size minimum must not be greater than maximum"。
CUPEL_TEST(wasm_segments, table_limits_min_gt_max_rejected) {
    ModuleBuilder bad{};
    (void)bad.add_table(Table{ValType::funcref, 1, 0});
    check_invalid_reason(bad.finish(), "minimum must not be greater");

    // 逆向验证：min == max 是合法的（闭区间）。
    ModuleBuilder ok{};
    (void)ok.add_table(Table{ValType::funcref, 1, 1});
    check_valid(ok.finish());
}

// elem.wast（"out of bounds table access"）：元素段越出表范围是**实例化期 trap**，
// 不是模块非法——validate 必须放行，Vm::load 必须失败且错误码是 rt_oob。
CUPEL_TEST(wasm_segments, elem_out_of_bounds_traps_at_instantiation) {
    ModuleBuilder bad{};
    const auto f = add_empty_func(bad);
    (void)bad.add_table(Table{ValType::funcref, 0, 0});  // 表容量 0
    bad.add_elem(ElemSegment{0, 0, {f}});                 // 却写 1 项
    const auto bad_bytes = bad.finish();
    // 先证明 validate 放行（trap 属于实例化阶段，不属于校验阶段）。
    check_valid(bad_bytes);
    auto vm = interp::Vm::load(bad_bytes);
    CUPEL_CHECK(!vm.has_value());
    if (!vm) {
        CUPEL_CHECK_EQ(vm.error().code, ErrCode::rt_oob);
        CUPEL_CHECK(vm.error().message.contains("表"));
    }

    // 逆向验证：表容量够时同一模块必须装得进去，且槽位真的被填上。
    ModuleBuilder ok{};
    const auto g = add_empty_func(ok);
    (void)ok.add_table(Table{ValType::funcref, 1, 1});
    ok.add_elem(ElemSegment{0, 0, {g}});
    CUPEL_CHECK(interp::Vm::load(ok.finish()).has_value());
}

// data.wast:270-325 "out of bounds memory access"：数据段越界同样是实例化期 trap。
CUPEL_TEST(wasm_segments, data_out_of_bounds_traps_at_instantiation) {
    ModuleBuilder bad{};
    bad.set_memory(1, 0);
    bad.add_data(65536, {0x61});  // 1 页 = 65536 字节，偏移 65536 已越界
    const auto bad_bytes = bad.finish();
    check_valid(bad_bytes);  // 校验期不看运行期大小
    auto vm = interp::Vm::load(bad_bytes);
    CUPEL_CHECK(!vm.has_value());
    if (!vm) {
        CUPEL_CHECK_EQ(vm.error().code, ErrCode::rt_oob);
        CUPEL_CHECK(vm.error().message.contains("内存"));
    }

    // 逆向验证：偏移 65535 是最后一个合法字节，必须装得进去。
    ModuleBuilder ok{};
    ok.set_memory(1, 0);
    ok.add_data(65535, {0x61});
    auto good = interp::Vm::load(ok.finish());
    CUPEL_CHECK(good.has_value());
}

// data.wast（多段重叠）：段按**声明顺序**写入，后面的覆盖前面的。
// 这条钉住"多 data 段重叠"的语义：不是合并、不是报错，而是后者胜。
CUPEL_TEST(wasm_segments, overlapping_data_segments_last_wins) {
    ModuleBuilder mb{};
    mb.set_memory(1, 0);
    mb.add_data(0, {0x41, 0x42});        // "AB" → memory[0]=A memory[1]=B
    mb.add_data(1, {0x43, 0x44});        // "CD" → memory[1]=C memory[2]=D（覆盖 B）
    auto vm = interp::Vm::load(mb.finish());
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    const auto mem = vm->memory();
    CUPEL_CHECK(!mem.empty());
    if (mem.size() < 3) return;
    CUPEL_CHECK_EQ(mem[0], std::uint8_t{0x41});
    CUPEL_CHECK_EQ(mem[1], std::uint8_t{0x43});  // 后声明的段覆盖前一段
    CUPEL_CHECK_EQ(mem[2], std::uint8_t{0x44});
}
// ————————————————————————————————————————————————————————————————
// 校验与解码的分工：**索引范围**归 validate，字节形状归 decode。
// 这组用例钉住 spec 的"decode 成功、validate 拒绝"口径（§3.3.2），
// 也正是 func_ptrs.wast:48/49、binary.wast:1237 依赖的行为。
// ————————————————————————————————————————————————————————————————

namespace {

auto append_bytes(std::vector<std::byte>& out, std::initializer_list<int> bytes) -> void {
    for (int b : bytes) out.push_back(static_cast<std::byte>(b));
}

/// 断言"decode 成功、validate 失败"，并且**失败原因**含 `want`。
/// 只断言"失败了"不够：指令整体不被支持时也会失败，那会把回归伪装成通过。
void check_invalid_with(const std::vector<std::byte>& bytes, std::string_view want) {
    auto m = decode(bytes);
    if (!m) {
        ::cupel::test::check(false, "decode 本应成功", __FILE__, __LINE__);
        return;
    }
    auto st = validate(*m);
    ::cupel::test::check(st.has_value(), "validate 本应失败", __FILE__, __LINE__);
    if (!st) return;
    ::cupel::test::check(st->code == ErrCode::wasm_validate_failed,
                         "错误码本应为 E_WASM_0304", __FILE__, __LINE__);
    ::cupel::test::check(st->message.contains(want),
                         std::string{"诊断里应含 '"} + std::string{want} + "'，实际：" + st->message,
                         __FILE__, __LINE__);
}

}  // namespace

CUPEL_TEST(validate_stack, func_type_index_out_of_range_is_validation_error) {
    // 函数段引用不存在的 type #5：解码只认字节形状，索引越界必须由 validate 拒绝。
    // 旧实现让 decode 直接失败，驱动只能把这种用例记成 decode-rejected-invalid，
    // 而规范要求的是 assert_invalid（well-formed but invalid）。
    auto bytes = cupel_test::wasm_header();
    append_bytes(bytes, {0x01, 0x04, 0x01, 0x60, 0x00, 0x00});  // type 段：1 个 ()->()
    append_bytes(bytes, {0x03, 0x02, 0x01, 0x05});              // function 段：type #5
    append_bytes(bytes, {0x0A, 0x04, 0x01, 0x02, 0x00, 0x0B});  // code 段：空函数体
    // 先断言 decode 成功，再断言 validate 以"类型索引越界"拒绝。
    check_invalid_with(bytes, "类型索引越界");
}

CUPEL_TEST(validate_stack, type_section_ref_null_huge_heap_type_rejected) {
    // binary.wast:1237：`(func (param (ref null 0x8000_0000)))`。堆类型是 s33，
    // 解码必须**吃掉整条 s33**（旧实现把后面的 LEB 当成"结果个数"，读出 2^31 个结果、
    // 空转到 2GB），然后把"索引是否存在"留给 validate 判 unknown type。
    auto bytes = cupel_test::wasm_header();
    append_bytes(bytes, {0x01, 0x0A, 0x01, 0x60, 0x01, 0x63, 0x80, 0x80, 0x80, 0x80, 0x08, 0x00});
    auto decoded = decode(bytes);
    CUPEL_CHECK(decoded.has_value());
    if (!decoded) return;
    // 解码结果本身也要对：恰好 1 个类型、1 个参数、0 个结果。
    CUPEL_CHECK_EQ(decoded->types.size(), std::size_t{1});
    if (decoded->types.size() == 1) {
        CUPEL_CHECK_EQ(decoded->types[0].params.size(), std::size_t{1});
        CUPEL_CHECK_EQ(decoded->types[0].results.size(), std::size_t{0});
    }
    // 越界的堆类型索引 → validate 必须拒绝。
    auto st = validate(*decoded);
    CUPEL_CHECK(st.has_value());
    if (st) CUPEL_CHECK(st->message.contains("unknown type"));
}

CUPEL_TEST(validate_stack, br_if_after_unreachable_pushes_declared_label_type) {
    // unreached-invalid.wast:686：
    //   func (result i64) { unreachable; br_if 0; i64.extend_i32_u }
    // `br_if 0` 的目标是函数标签（i64）。规范 §3.3.2.9 的 br_if 是 [t* i32] → [t*]：
    // 弹出的值要按**目标标签声明的类型**重新压栈，而不是保留不可达区的"未知类型"。
    // 因此 br_if 之后栈上是 i64，紧接着的 i64.extend_i32_u 需要 i32 → type mismatch。
    // 旧实现把 kBot 原样压回，于是整条被误判为合法。
    check_invalid(cupel_test::single_func_module({}, {ValType::i64}, {}, [](CodeBuilder& cb) {
        cb.op(Op::unreachable);
        cb.br_if(0);
        cb.op(Op::i64_extend_i32_u);
    }));
}

// ————————————————————————————————————————————————————————————————
// bulk memory：被动数据段 + memory.init / data.drop（§3.3.1.9）
// ————————————————————————————————————————————————————————————————

namespace {

/// (memory 1) + 一个被动数据段 + `_start`：memory.init 把段里 1 字节拷到 16 号地址，
/// 再 i32.load8_u(16) 读回来（data.wast:532-543 的最小形态）。
auto memory_init_module(std::uint32_t data_index) -> std::vector<std::byte> {
    ModuleBuilder mb{};
    mb.set_memory(1, 1);
    mb.add_passive_data({0xAB, 0xCD});
    const auto f = mb.declare_func(FuncType{{}, {ValType::i32}});
    CodeBuilder cb{};
    cb.i32_const(16);   // dst
    cb.i32_const(1);    // src
    cb.i32_const(1);    // n
    cb.memory_init(data_index);
    cb.i32_const(16);
    cb.load(Op::i32_load8_u, 0, 0);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);
    return mb.finish();
}

}  // namespace

CUPEL_TEST(validate_stack, memory_init_with_valid_data_index_passes) {
    check_valid(memory_init_module(0));
}

CUPEL_TEST(validate_stack, memory_init_with_unknown_data_index_rejected) {
    // 只有 1 个数据段（#0），引用 #1 必须被拒——且拒绝理由必须是"未知数据段"，
    // 不能是"指令整体不支持"。
    check_invalid_with(memory_init_module(1), "未知数据段");
}
