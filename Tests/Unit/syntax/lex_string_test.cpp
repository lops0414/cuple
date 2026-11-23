// 字符串字面量：转义、原始字符串、非法转义负向（§18.1 lex_string_test.cpp）
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;

#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;

CUPEL_TEST(lex_string, simple) {
    auto ts = cupel_test::lex_only(R"("hello")");
    CUPEL_CHECK(ts.ok());
    CUPEL_CHECK(ts.tokens[0].kind == cupel::syntax::Tok::string_lit);
}

CUPEL_TEST(lex_string, escapes_decode) {
    std::string out;
    CUPEL_CHECK(unescape_string(R"(a\nb\tc\\d\"e)", out) == ErrCode::none);
    CUPEL_CHECK_EQ(out, std::string{"a\nb\tc\\d\"e"});
}

CUPEL_TEST(lex_string, hex_escape) {
    std::string out;
    CUPEL_CHECK(unescape_string(R"(\x41\x42)", out) == ErrCode::none);
    CUPEL_CHECK_EQ(out, std::string{"AB"});
}

CUPEL_TEST(lex_string, bad_escape_reports_e_lex_0004) {
    auto ts = cupel_test::lex_only(R"("a\qb")");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_bad_escape);
    CUPEL_CHECK(ts.tokens[0].kind == cupel::syntax::Tok::error);
}

CUPEL_TEST(lex_string, unterminated_reports_e_lex_0003) {
    auto ts = cupel_test::lex_only("\"abc");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_unterminated_string);
}

// C++ 风格 raw string：R"(...)" 与自定义分隔符 R"delim(...)delim"（cppfront common.md:163）
CUPEL_TEST(lex_string, cpp_raw_string) {
    auto ts = cupel_test::lex_only("R\"(hello \\n (world))\"");
    CUPEL_CHECK(ts.ok());
    CUPEL_CHECK(ts.tokens[0].kind == Tok::string_lit);
    CUPEL_CHECK((ts.tokens[0].flags & kTokIsRawCpp) != 0);
    CUPEL_CHECK((ts.tokens[0].flags & kTokIsRawString) != 0);

    auto ts2 = cupel_test::lex_only("R\"delim(a )\" b)delim\"");
    CUPEL_CHECK(ts2.ok());
    CUPEL_CHECK((ts2.tokens[0].flags & kTokIsRawCpp) != 0);
}

CUPEL_TEST(lex_string, raw_string_keeps_backslash) {
    auto ts = cupel_test::lex_only(R"(r"a\nb")");
    CUPEL_CHECK(ts.ok());
    CUPEL_CHECK((ts.tokens[0].flags & cupel::syntax::kTokIsRawString) != 0);
    std::string out;
    CUPEL_CHECK(unescape_string("a\\nb", out, true) == ErrCode::none);
    CUPEL_CHECK_EQ(out, std::string{"a\\nb"});
}

CUPEL_TEST(lex_string, u8_prefix_is_accepted) {
    auto ts = cupel_test::lex_only(R"(u8"中文")");
    CUPEL_CHECK(ts.ok());
    CUPEL_CHECK(ts.tokens[0].kind == cupel::syntax::Tok::string_lit);
}
