// 驱动自己的解析层单测（§18.4）：只吃几行内联 .wast，不跑大语料。
// 判据：断言条数、类型、值位模式、行号；不在这里触达解释器。
import std;
import cupel.test;
#include "framework.hpp"
import cupel.wast.driver;

using namespace cupel;

CUPEL_TEST(wast_parse, counts_and_kinds) {
    constexpr std::string_view text = R"wast(
(module (func (export "f") (result i32) (i32.const 1)))
(assert_return (invoke "f") (i32.const 1))
(assert_return (invoke "f") (f32.const nan:canonical))
(assert_trap (invoke "f") "unreachable")
(assert_invalid (module (func (result i32))) "type mismatch")
(assert_malformed (module quote "(func") "unexpected end")
)wast";
    const auto f = wast::parse_file("inline.wast", text);
    CUPEL_CHECK_EQ(f.error_count, std::size_t{0});
    CUPEL_CHECK_EQ(f.cases.size(), std::size_t{6});
    CUPEL_CHECK_EQ(f.count(wast::CaseKind::module), std::size_t{1});
    CUPEL_CHECK_EQ(f.count(wast::CaseKind::assert_return), std::size_t{2});
    CUPEL_CHECK_EQ(f.count(wast::CaseKind::assert_trap), std::size_t{1});
    CUPEL_CHECK_EQ(f.count(wast::CaseKind::assert_invalid), std::size_t{1});
    CUPEL_CHECK_EQ(f.count(wast::CaseKind::assert_malformed), std::size_t{1});
    CUPEL_CHECK_EQ(f.assertion_count(), std::size_t{5});

    // 第 2 行是第一个 assert_return；行号必须指向断言本身。
    CUPEL_CHECK_EQ(f.cases[1].line, 3);
    CUPEL_CHECK(f.cases[1].action.valid);
    CUPEL_CHECK_EQ(f.cases[1].action.name, std::string{"f"});
    CUPEL_CHECK_EQ(f.cases[1].expected.size(), std::size_t{1});
    CUPEL_CHECK(f.cases[1].expected[0].kind == wast::ValueKind::i32);
    CUPEL_CHECK_EQ(f.cases[1].expected[0].bits, std::uint64_t{1});

    CUPEL_CHECK(f.cases[2].expected[0].kind == wast::ValueKind::nan_canonical);
    CUPEL_CHECK_EQ(f.cases[3].expect_msg, std::string{"unreachable"});
    CUPEL_CHECK(f.cases[4].module.is_list("module"));
    CUPEL_CHECK(f.cases[5].module.is_list("module"));
}

CUPEL_TEST(wast_parse, values_and_nan) {
    constexpr std::string_view text = R"wast(
(assert_return
  (invoke "f" (i32.const -1) (i64.const 0x8000000000000000)
                (f32.const -0x0p+0) (f64.const 0x1.8p+1))
  (f64.const nan:arithmetic))
)wast";
    const auto f = wast::parse_file("values.wast", text);
    CUPEL_CHECK_EQ(f.error_count, std::size_t{0});
    CUPEL_CHECK_EQ(f.cases.size(), std::size_t{1});
    const auto& c = f.cases[0];
    CUPEL_CHECK(c.well_formed);
    CUPEL_CHECK_EQ(c.action.args.size(), std::size_t{4});
    CUPEL_CHECK_EQ(c.action.args[0].bits, std::uint64_t{0xFFFF'FFFFull});
    CUPEL_CHECK_EQ(c.action.args[1].bits, std::uint64_t{0x8000'0000'0000'0000ull});
    CUPEL_CHECK_EQ(c.action.args[2].bits, std::uint64_t{0x8000'0000ull});
    CUPEL_CHECK_EQ(c.action.args[3].bits, std::uint64_t{0x4008'0000'0000'0000ull});
    CUPEL_CHECK(c.expected[0].kind == wast::ValueKind::nan_arithmetic);
}

CUPEL_TEST(wast_parse, rejects_unknown_expected) {
    constexpr std::string_view text =
        "(assert_return (invoke \"f\") (ref.null extern))\n";
    const auto f = wast::parse_file("bad.wast", text);
    CUPEL_CHECK_EQ(f.cases.size(), std::size_t{1});
    CUPEL_CHECK(!f.cases[0].well_formed);
}