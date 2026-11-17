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
