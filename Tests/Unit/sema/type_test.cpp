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
