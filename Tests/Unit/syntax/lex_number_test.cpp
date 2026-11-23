// 数字字面量：整/浮/十六进制/二进制/八进制/分隔符/溢出（§18.1 syntax/lex_number_test.cpp）
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;

#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;

CUPEL_TEST(lex_number, decimal_integer) {
    auto ts = cupel_test::lex_only("42");
    CUPEL_CHECK_EQ(ts.tokens.size(), std::size_t{2});  // 字面量 + eof
    CUPEL_CHECK(ts.tokens[0].kind == Tok::int_lit);
    CUPEL_CHECK_EQ(std::string{ts.text_of(ts.tokens[0])}, std::string{"42"});
}

CUPEL_TEST(lex_number, digit_separator_flag) {
    auto ts = cupel_test::lex_only("1_000_000");
    CUPEL_CHECK(ts.tokens[0].kind == Tok::int_lit);
    CUPEL_CHECK((ts.tokens[0].flags & kTokHasSeparator) != 0);
    std::int64_t v = 0;
    CUPEL_CHECK(parse_int_literal(ts.text_of(ts.tokens[0]), v) == ErrCode::none);
    CUPEL_CHECK_EQ(v, std::int64_t{1000000});
}

// C++14 风格数字分隔符：`1'000` / `0xFF'FF` / `1.5'2`（cppfront common.md:163）
CUPEL_TEST(lex_number, quote_digit_separator) {
    for (auto [text, expected] : {std::pair{"1'000'000", 1000000},
                                   std::pair{"0xFF'FF", 65535},
                                   std::pair{"0b1111'0000", 240}}) {
        auto ts = cupel_test::lex_only(text);
        CUPEL_CHECK(ts.ok());
        CUPEL_CHECK((ts.tokens[0].flags & kTokHasSeparator) != 0);
        std::int64_t v = 0;
        CUPEL_CHECK(parse_int_literal(ts.text_of(ts.tokens[0]), v) == ErrCode::none);
        CUPEL_CHECK_EQ(v, std::int64_t{expected});
    }
    auto f = cupel_test::lex_only("1.5'2");
    CUPEL_CHECK(f.ok());
    double d = 0;
    CUPEL_CHECK(parse_float_literal(f.text_of(f.tokens[0]), d) == ErrCode::none);
    CUPEL_CHECK(d > 1.51 && d < 1.53);
}

CUPEL_TEST(lex_number, hex_bin_oct) {
    for (auto [text, expected] : {std::pair{"0xFF", 255}, std::pair{"0b1010", 10},
                                  std::pair{"0o17", 15}, std::pair{"0x7FFF", 32767}}) {
        std::int64_t v = 0;
        CUPEL_CHECK(parse_int_literal(text, v) == ErrCode::none);
        CUPEL_CHECK_EQ(v, std::int64_t{expected});
    }
}

CUPEL_TEST(lex_number, float_forms) {
    for (std::string_view text : {"3.14", "1e10", "1.5e-3", "0.0"}) {
        auto ts = cupel_test::lex_only(text);
        CUPEL_CHECK(ts.tokens[0].kind == Tok::float_lit);
        CUPEL_CHECK(ts.ok());
    }
}

CUPEL_TEST(lex_number, float_suffix_f32) {
    auto ts = cupel_test::lex_only("1.5f32");
    CUPEL_CHECK(ts.tokens[0].kind == Tok::float_lit);
    CUPEL_CHECK((ts.tokens[0].flags & kTokIsFloatSuffix) != 0);
    double v = 0;
    CUPEL_CHECK(parse_float_literal(ts.text_of(ts.tokens[0]), v) == ErrCode::none);
    CUPEL_CHECK_EQ(v, 1.5);
}

CUPEL_TEST(lex_number, range_operator_is_not_float) {
    // '1..2' 必须是 int '..' int，而不是 1. .2
    auto ts = cupel_test::lex_only("1..2");
    CUPEL_CHECK(ts.tokens[0].kind == Tok::int_lit);
    CUPEL_CHECK(ts.tokens[1].kind == Tok::dot_dot);
    CUPEL_CHECK(ts.tokens[2].kind == Tok::int_lit);
}

CUPEL_TEST(lex_number, overflow_reports_e_lex_0002) {
    auto ts = cupel_test::lex_only("99999999999999999999999");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_number_overflow);
    CUPEL_CHECK_EQ(ts.diagnostics.front().pos.line, 1u);
    CUPEL_CHECK(ts.tokens[0].kind == Tok::error);
}

CUPEL_TEST(lex_number, hex_without_digits_reports_e_lex_0005) {
    auto ts = cupel_test::lex_only("0x");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_bad_number);
}

CUPEL_TEST(lex_number, int64_max_is_ok) {
    std::int64_t v = 0;
    CUPEL_CHECK(parse_int_literal("9223372036854775807", v) == ErrCode::none);
    CUPEL_CHECK_EQ(v, std::numeric_limits<std::int64_t>::max());
    CUPEL_CHECK(parse_int_literal("9223372036854775808", v) == ErrCode::lex_number_overflow);
}

CUPEL_TEST(lex_number, line_tracking) {
    auto ts = cupel_test::lex_only("\n\n  7");
    CUPEL_CHECK_EQ(ts.tokens[0].line, 3u);
}
