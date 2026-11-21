// 语义层：类型一致性、实参个数、可调用性、void 使用（§2.2 类型规则）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.test;
#include "framework.hpp"
#include "sema/helper.hpp"

using namespace cupel;
using namespace cupel_test;

CUPEL_TEST(sema_type, int_from_float_literal_is_mismatch) {
    Analyzed a{"f: () = {\n    x: int = 1.5;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_type_mismatch));
}

CUPEL_TEST(sema_type, float_from_int_literal_is_allowed) {
    Analyzed a{"f: () = {\n    x: f64 = 1;\n}\n"};
    CUPEL_CHECK(a.ok());
}

CUPEL_TEST(sema_type, declared_int_initializer_keeps_i32) {
    Analyzed a{"f: () = {\n    x: int = 7;\n}\n"};
    CUPEL_CHECK(a.ok());
    const auto& fi = a.sema.funcs.front();
    CUPEL_CHECK_EQ(fi.local_count, 1u);
    CUPEL_CHECK_EQ(fi.slot_types.size(), std::size_t{1});
    CUPEL_CHECK(fi.slot_types[0] == cupel::wasm::ValType::i32);
}

CUPEL_TEST(sema_type, i64_local_maps_to_i64) {
    Analyzed a{"f: () = {\n    x: i64 = 1;\n}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK(a.sema.funcs.front().slot_types[0] == cupel::wasm::ValType::i64);
}

CUPEL_TEST(sema_type, f64_local_maps_to_f64) {
    Analyzed a{"f: () = {\n    x: f64 = 1.0;\n}\n"};
    CUPEL_CHECK(a.ok());
    CUPEL_CHECK(a.sema.funcs.front().slot_types[0] == cupel::wasm::ValType::f64);
}

CUPEL_TEST(sema_type, argument_count_mismatch) {
    Analyzed a{
        "g: (x: int) = {\n}\n"
        "f: () = {\n    g();\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_arity_mismatch));
}

CUPEL_TEST(sema_type, calling_a_non_function) {
    Analyzed a{"f: () = {\n    x := 1;\n    x();\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_call_non_function));
}

CUPEL_TEST(sema_type, unknown_type_name) {
    Analyzed a{"f: () = {\n    x: foo = 1;\n}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_type_mismatch));
}

CUPEL_TEST(sema_type, return_value_type_must_match) {
    Analyzed a{
        "f: () -> int = {\n"
        "    return 1.5;\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_type_mismatch));
}

CUPEL_TEST(sema_type, non_void_function_needs_return) {
    Analyzed a{
        "f: () -> int = {\n"
        "    x := 1;\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
    CUPEL_CHECK(a.has(ErrCode::sema_missing_return));
}

CUPEL_TEST(sema_type, if_expression_unifies_branches) {
    Analyzed a{
        "f: (n: int) -> int = {\n"
        "    return if n > 0 { 1 } else { 2 };\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
}

CUPEL_TEST(sema_type, if_expression_branch_mismatch) {
    Analyzed a{
        "f: (n: int) -> int = {\n"
        "    return if n > 0 { 1 } else { 1.5 };\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
}

CUPEL_TEST(sema_type, println_accepts_scalars) {
    Analyzed a{
        "main: () = {\n"
        "    std::println(\"a={} b={} c={}\", 1, 2.5, true);\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
}

CUPEL_TEST(sema_type, println_rejects_non_literal_format) {
    Analyzed a{
        "main: () = {\n"
        "    s := \"x\";\n"
        "    std::println(s);\n"
        "}\n"};
    CUPEL_CHECK(!a.ok());
}

// §2.3 / common.md「Fundamental data types」：cpp2 直接用 Cpp1 单字类型名，
// 宽度按 wasm32 目标 ABI（long = 32 位、longlong = 64 位）。
CUPEL_TEST(sema_type, cpp1_fundamental_type_names_map_to_wasm_slots) {
    Analyzed a{
        "f: () = {\n"
        "    x: double = 1.0;\n"
        "    y: float = 1.0;\n"
        "    a: short = 1;\n"
        "    b: ushort = 1;\n"
        "    c: long = 1;\n"
        "    d: ulong = 1;\n"
        "    e: longlong = 1;\n"
        "    g: ulonglong = 1;\n"
        "    h: char;\n"
        "    i: char8_t;\n"
        "    j: char16_t;\n"
        "}\n"};
    CUPEL_CHECK(a.ok());
    const auto& slots = a.sema.funcs.front().slot_types;
    CUPEL_CHECK_EQ(slots.size(), std::size_t{11});
    const auto want = std::array{
        cupel::wasm::ValType::f64, cupel::wasm::ValType::f32,
        cupel::wasm::ValType::i32, cupel::wasm::ValType::i32,
        cupel::wasm::ValType::i32, cupel::wasm::ValType::i32,
        cupel::wasm::ValType::i64, cupel::wasm::ValType::i64,
        cupel::wasm::ValType::i32, cupel::wasm::ValType::i32,
        cupel::wasm::ValType::i32,
    };
    for (std::size_t k = 0; k < want.size(); ++k) CUPEL_CHECK(slots[k] == want[k]);
}

// 单字别名是 cpp2 唯一允许的写法：多字名在词法层就被拆成两个关键字，
// `unsigned int` 不应被当成一个类型（收集到第一个关键字后语法错）。
CUPEL_TEST(sema_type, multiword_cpp1_type_name_is_rejected) {
    Analyzed a{"f: () = {\n    x: unsigned int = 1;\n}\n"};
    CUPEL_CHECK(!a.ok());
}
