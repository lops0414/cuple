// 二进制层：完整模块（导入/内存/全局/数据/导出）往返 + 反汇编文本（§3.4 / §17.3 :disasm）。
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

/// 构造一个"麻雀虽小五脏俱全"的模块：导入 + 函数 + 内存 + 全局 + 数据 + 导出。
[[nodiscard]] auto build_full_module() -> std::vector<std::byte> {
    ModuleBuilder mb{};
    const auto print_i32 =
        mb.import_func("cupel", "print_i32", FuncType{{ValType::i32}, {}});
    mb.set_memory(1, 2);
    (void)mb.add_global(Global{ValType::i32, false, 5});
    (void)mb.add_data(16, {static_cast<std::uint8_t>('h'), static_cast<std::uint8_t>('i'),
                           static_cast<std::uint8_t>(0)});

    const auto start = mb.declare_func(FuncType{{}, {}});
    CodeBuilder cb{};
    cb.i32_const(42);
    cb.call(print_i32);
    cb.end();
    mb.define_func(start, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, start);
    return mb.finish();
}

}  // namespace

CUPEL_TEST(module_roundtrip, all_sections_survive) {
    auto m = expect_decode(build_full_module());
    CUPEL_CHECK(m.has_value());
    if (!m) return;

    // 导入
    CUPEL_CHECK_EQ(m->imports.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->imports[0].module, std::string{"cupel"});
    CUPEL_CHECK_EQ(m->imports[0].name, std::string{"print_i32"});
    CUPEL_CHECK_EQ(m->imports[0].type.params.size(), std::size_t{1});
    CUPEL_CHECK(m->imports[0].type.results.empty());

    // 函数与索引空间
    CUPEL_CHECK_EQ(m->funcs.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->imported_func_count(), 1u);
    CUPEL_CHECK(m->func_type(1).params.empty());  // 本地函数索引 = 导入数 + 序号

    // 内存 / 全局 / 数据
    CUPEL_CHECK(m->has_memory);
    CUPEL_CHECK_EQ(m->memory_min_pages, 1u);
    CUPEL_CHECK_EQ(m->memory_max_pages, 2u);
    CUPEL_CHECK_EQ(m->globals.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->globals[0].init, std::uint64_t{5});
    CUPEL_CHECK_EQ(m->data.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->data[0].offset, 16u);
    CUPEL_CHECK_EQ(m->data[0].bytes.size(), std::size_t{3});

    // 导出
    const auto* e = m->find_export("_start");
    CUPEL_CHECK(e != nullptr);
    if (e != nullptr) {
        CUPEL_CHECK(e->kind == ExternKind::func);
        CUPEL_CHECK_EQ(e->index, 1u);
    }
}

CUPEL_TEST(module_roundtrip, full_module_validates) {
    auto m = expect_decode(build_full_module());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    auto st = validate(*m);
    if (st) {
        CUPEL_CHECK(false);
        ::cupel::test::check(false, std::string{"校验失败："} + st->message, __FILE__, __LINE__);
    } else {
        CUPEL_CHECK(true);
    }
}

CUPEL_TEST(module_roundtrip, disassembly_is_stable_and_readable) {
    auto m = expect_decode(build_full_module());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    const auto wat = disassemble(*m);

    CUPEL_CHECK(wat.starts_with("(module\n"));
    CUPEL_CHECK(wat.ends_with(")\n"));
    CUPEL_CHECK(wat.find("(import \"cupel\" \"print_i32\"") != std::string::npos);
    CUPEL_CHECK(wat.find("(memory 1 2)") != std::string::npos);
    CUPEL_CHECK(wat.find("i32.const 42") != std::string::npos);
    CUPEL_CHECK(wat.find("call $0") != std::string::npos);
    CUPEL_CHECK(wat.find("(export \"_start\" (func 1))") != std::string::npos);
    CUPEL_CHECK(wat.find("3 bytes") != std::string::npos);

    // 反汇编必须是纯函数：两次调用逐字节一致
    CUPEL_CHECK_EQ(disassemble(*m), wat);
}

CUPEL_TEST(module_roundtrip, shared_memory_flag_roundtrip) {
    ModuleBuilder mb{};
    mb.set_memory(1, 1, /*shared=*/true);
    auto m = expect_decode(mb.finish());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK(m->has_memory);
    CUPEL_CHECK(m->shared_memory);
}

CUPEL_TEST(module_roundtrip, func_type_lookup_matches_signature) {
    ModuleBuilder mb{};
    (void)mb.import_func("cupel", "print_str", FuncType{{ValType::i32}, {}});
    const auto f = mb.declare_func(FuncType{{ValType::i32, ValType::i32}, {ValType::i32}});
    CodeBuilder cb{};
    cb.local_get(0);
    cb.local_get(1);
    cb.op(Op::i32_add);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto m = expect_decode(mb.finish());
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    CUPEL_CHECK_EQ(m->func_type(1).params.size(), std::size_t{2});
    CUPEL_CHECK_EQ(m->func_type(1).results.size(), std::size_t{1});
    CUPEL_CHECK_EQ(m->func_type(1).to_string(), std::string{"(i32,i32) -> i32"});
}
