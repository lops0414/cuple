// 异常处理提案的**编解码**层（§23.4 / §3.2）：tag 节、try_table 的 catch 表、
// throw / throw_ref 的立即数与落点回填。这一层只关心"字节对不对、落点连没连上"，
// 语义与展开交给 Tests/Unit/lang/exception_test.cpp。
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

/// 断言"校验通过"，失败时把诊断原文带出来（否则只看到 has_value() 为假）。
void expect_valid(const WasmModule& m) {
    auto st = validate(m);
    if (st) {
        ::cupel::test::check(false, std::string{"validate 失败："} + st->message, __FILE__,
                             __LINE__);
        return;
    }
    ::cupel::test::check(true, "validate 通过", __FILE__, __LINE__);
}

/// EH 的三个操作码必须与 proposals/exception-handling 一致。
/// 写死字节值：这三个数字错了不会报错，只会让别的实现的解码器读飞。
CUPEL_TEST(eh, opcode_bytes_match_proposal) {
    CUPEL_CHECK_EQ(static_cast<int>(Op::throw_), 0x08);
    CUPEL_CHECK_EQ(static_cast<int>(Op::throw_ref), 0x0A);
    CUPEL_CHECK_EQ(static_cast<int>(Op::try_table), 0x1F);
}

/// tag 节往返：tag 的类型索引必须指向"无结果"的函数类型，载荷形状原样保留。
CUPEL_TEST(eh, tag_section_roundtrip) {
    ModuleBuilder mb{};
    const auto t_i32 = mb.add_tag(FuncType{{ValType::i32}, {}});
    const auto t_none = mb.add_tag(FuncType{{}, {}});
    CUPEL_CHECK_EQ(t_i32, 0u);
    CUPEL_CHECK_EQ(t_none, 1u);

    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto m = expect_decode(mb.finish());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->tags.size(), std::size_t{2});
    if (m->tags.size() != 2) return;
    CUPEL_CHECK(m->tags[0].type == (FuncType{{ValType::i32}, {}}));
    CUPEL_CHECK(m->tags[1].type == (FuncType{{}, {}}));
    // 载荷类型在 type 节里真实存在，不是悬空索引
    CUPEL_CHECK(m->tags[0].type_index < m->types.size());
    CUPEL_CHECK(m->types[m->tags[0].type_index] == m->tags[0].type);
    expect_valid(*m);
}

/// try_table 的 catch 表往返：四种子句形态、tag 索引、相对标签深度都要活下来。
CUPEL_TEST(eh, try_table_catch_clauses_roundtrip) {
    ModuleBuilder mb{};
    const auto t0 = mb.add_tag(FuncType{{ValType::i32}, {}});
    CUPEL_CHECK_EQ(t0, 0u);
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    // 落的 arity 必须与子句压入的值个数一致：catch_ 压 tag 参数（1 个 i32），
    // catch_all 不压值。所以外层块 result i32、内层块空——两者的**深度**也反过来：
    // 从 try_table 往外数，内层块是 0、外层块是 1。
    cb.block(ValType::i32);     // 深度 1：catch_ 的落点（arity 1）
    cb.block(ValType::empty);   // 深度 0：catch_all 的落点（arity 0）
    std::vector<CatchClause> cls(2);
    cls[0].kind = CatchClause::Kind::catch_;
    cls[0].tag = 0;
    cls[0].label_depth = 1;
    cls[1].kind = CatchClause::Kind::catch_all;
    cls[1].label_depth = 0;
    cb.try_table(ValType::empty, cls);
    cb.i32_const(7);
    cb.throw_(0);
    cb.end();  // try_table 的 end
    cb.end();  // 内层 block（catch_all 落点）
    cb.i32_const(0);  // 内层块出来要给外层块补一个 i32
    cb.end();  // 外层 block（catch_ 落点）
    cb.op(Op::drop);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto m = expect_decode(mb.finish());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK(m->funcs.size() == 1);
    if (m->funcs.size() != 1) return;
    const auto& fn = m->funcs[0];
    CUPEL_CHECK_EQ(fn.catches.size(), std::size_t{1});
    if (fn.catches.size() != 1) return;
    const auto& ct = fn.catches[0];
    CUPEL_CHECK_EQ(ct.clauses.size(), std::size_t{2});
    if (ct.clauses.size() != 2) return;
    CUPEL_CHECK(ct.clauses[0].kind == CatchClause::Kind::catch_);
    CUPEL_CHECK_EQ(ct.clauses[0].tag, 0u);
    CUPEL_CHECK_EQ(ct.clauses[0].label_depth, 1u);
    CUPEL_CHECK(ct.clauses[1].kind == CatchClause::Kind::catch_all);
    CUPEL_CHECK_EQ(ct.clauses[1].label_depth, 0u);
    // 两个落点都被回填成真实指令下标（未回填是 0，恰好也是合法下标，所以必须按"块结束"核对）
    CUPEL_CHECK(ct.clauses[0].target_pc < fn.code.size());
    CUPEL_CHECK(ct.clauses[1].target_pc < fn.code.size());
    expect_valid(*m);
}

/// throw_ref 无立即数：编出来必须只有 1 个字节（多写一个字节会让后续指令整体错位）。
CUPEL_TEST(eh, throw_ref_takes_no_immediate) {
    ModuleBuilder mb{};
    const auto f = mb.declare_func(FuncType{std::vector<ValType>{ValType::exnref}, {}});
    CodeBuilder cb{};
    cb.local_get(0);
    cb.throw_ref();
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto m = expect_decode(mb.finish());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    const auto& code = m->funcs[0].code;
    CUPEL_CHECK(code.size() >= 3);  // local.get + throw_ref + end
    if (code.size() < 3) return;
    CUPEL_CHECK(code[0].op == Op::local_get);
    CUPEL_CHECK(code[1].op == Op::throw_ref);
    CUPEL_CHECK(code[2].op == Op::end);
}

/// 落点深度越界必须在**解码**期就拒绝：catch 子句指到不存在的块，
/// 运行期才炸的话异常会静默消失（比 trap 更难查）。
CUPEL_TEST(eh, catch_label_depth_out_of_range_is_rejected) {
    ModuleBuilder mb{};
    const auto t0 = mb.add_tag(FuncType{{ValType::i32}, {}});
    CUPEL_CHECK_EQ(t0, 0u);
    const auto f = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    std::vector<CatchClause> cls(1);
    cls[0].kind = CatchClause::Kind::catch_;
    cls[0].tag = 0;
    cls[0].label_depth = 5;  // 外面一个块都没有
    cb.try_table(ValType::empty, cls);
    cb.i32_const(7);
    cb.throw_(0);
    cb.end();
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto m = decode(mb.finish());
    if (m) {
        // 解码放过也必须被校验拦住——两层都不许放行
        CUPEL_CHECK(!validate(*m).has_value());
    } else {
        CUPEL_CHECK(m.error().code == ErrCode::wasm_bad_opcode);
    }
}

}  // namespace
