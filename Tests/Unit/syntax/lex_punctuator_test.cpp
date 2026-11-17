// 标点最长 munch：':=' 先于 ':'，'->' 先于 '-'，'<=>'、'<<'、'...'（§18.1 lex_punctuator_test.cpp）
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;

#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;

namespace {

auto kinds(std::string_view code) -> std::vector<Tok> {
    auto ts = cupel_test::lex_only(code);
    std::vector<Tok> out;
    for (auto& t : ts.tokens) {
        if (t.kind == Tok::eof) break;
        out.push_back(t.kind);
    }
    return out;
}

}  // namespace

CUPEL_TEST(lex_punct, colon_eq_beats_colon) {
    auto k = kinds(":=");
    CUPEL_CHECK_EQ(k.size(), std::size_t{1});
    CUPEL_CHECK(k[0] == Tok::colon_eq);
}

CUPEL_TEST(lex_punct, declaration_forms) {
    auto k = kinds("x:=1");
    CUPEL_CHECK_EQ(k.size(), std::size_t{3});
    CUPEL_CHECK(k[0] == Tok::identifier);
    CUPEL_CHECK(k[1] == Tok::colon_eq);
    CUPEL_CHECK(k[2] == Tok::int_lit);
}

CUPEL_TEST(lex_punct, arrow_beats_minus) {
    auto k = kinds("->");
    CUPEL_CHECK_EQ(k.size(), std::size_t{1});
    CUPEL_CHECK(k[0] == Tok::arrow);
}

CUPEL_TEST(lex_punct, spaceship_is_three_chars) {
    auto k = kinds("<=>");
    CUPEL_CHECK_EQ(k.size(), std::size_t{1});
    CUPEL_CHECK(k[0] == Tok::spaceship);
}

CUPEL_TEST(lex_punct, shift_operators) {
    auto k = kinds("<< >>");
    CUPEL_CHECK_EQ(k.size(), std::size_t{2});
    CUPEL_CHECK(k[0] == Tok::shl);
    CUPEL_CHECK(k[1] == Tok::shr);
}

CUPEL_TEST(lex_punct, ellipsis_beats_dot_dot) {
    auto k = kinds("... ..");
    CUPEL_CHECK_EQ(k.size(), std::size_t{2});
    CUPEL_CHECK(k[0] == Tok::ellipsis);
    CUPEL_CHECK(k[1] == Tok::dot_dot);
}

CUPEL_TEST(lex_punct, compound_assignments) {
    auto k = kinds("+= -= *= /= %=");
    CUPEL_CHECK_EQ(k.size(), std::size_t{5});
    CUPEL_CHECK(k[0] == Tok::plus_eq);
    CUPEL_CHECK(k[1] == Tok::minus_eq);
    CUPEL_CHECK(k[2] == Tok::star_eq);
    CUPEL_CHECK(k[3] == Tok::slash_eq);
    CUPEL_CHECK(k[4] == Tok::percent_eq);
}

CUPEL_TEST(lex_punct, comparison_not_confused_with_shift) {
    auto k = kinds("<= >= == !=");
    CUPEL_CHECK_EQ(k.size(), std::size_t{4});
    CUPEL_CHECK(k[0] == Tok::lt_eq);
    CUPEL_CHECK(k[1] == Tok::gt_eq);
    CUPEL_CHECK(k[2] == Tok::eq_eq);
    CUPEL_CHECK(k[3] == Tok::bang_eq);
}

CUPEL_TEST(lex_punct, qualified_name) {
    auto k = kinds("std::println");
    CUPEL_CHECK_EQ(k.size(), std::size_t{3});
    CUPEL_CHECK(k[1] == Tok::colon_colon);
}

CUPEL_TEST(lex_punct, illegal_char_is_reported_and_skipped) {
    auto ts = cupel_test::lex_only("x $ y");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_illegal_char);
    // 恢复：非法字符产出 error token 后继续扫描
    CUPEL_CHECK(ts.tokens[0].kind == Tok::identifier);
    CUPEL_CHECK(ts.tokens[1].kind == Tok::error);
    CUPEL_CHECK(ts.tokens[2].kind == Tok::identifier);
}

CUPEL_TEST(lex_punct, block_comment_unterminated) {
    auto ts = cupel_test::lex_only("/* never closed");
    CUPEL_CHECK(!ts.ok());
    CUPEL_CHECK(ts.diagnostics.front().code == ErrCode::lex_unterminated_comment);
}
