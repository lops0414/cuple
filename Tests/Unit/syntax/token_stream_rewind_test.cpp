// TokenStream：前瞻 1–3 个 token 与 O(1) 回退（§2.4.2）。
// 设计前提：token 是扁平数组（以 eof 结尾），游标只是下标，因此"回退"没有额外成本；
// parse_tokens 按值接收 TokenStream，天然支持"同一份 token 流反复解析"。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"
#include "syntax/helper.hpp"

using namespace cupel;
using namespace cupel::syntax;
using namespace cupel_test;

CUPEL_TEST(token_stream, tokens_form_flat_array_with_eof_sentinel) {
    auto ts = lex_only("x := 1;");
    CUPEL_CHECK(ts.ok());
    CUPEL_CHECK(!ts.tokens.empty());
    CUPEL_CHECK(ts.tokens.back().kind == syntax::Tok::eof);
    // 前缀看不到 eof 之外的"越界哨兵"
    CUPEL_CHECK(ts.tokens.front().kind == syntax::Tok::identifier);
}

CUPEL_TEST(token_stream, three_token_lookahead_is_indexed) {
    auto ts = lex_only("a := b + c;");
    // 前瞻 1–3 个 token：直接下标访问，必须是同一批 token 而不是重新扫描
    CUPEL_CHECK_EQ(ts.text_of(ts.tokens[0]), std::string_view{"a"});
    CUPEL_CHECK(ts.tokens[1].kind == syntax::Tok::colon_eq);
    CUPEL_CHECK_EQ(ts.text_of(ts.tokens[2]), std::string_view{"b"});
    CUPEL_CHECK(ts.tokens[3].kind == syntax::Tok::plus);
}

CUPEL_TEST(token_stream, cursor_rewind_is_index_assignment) {
    auto ts = lex_only("a := 1; b := 2;");
    std::size_t cursor = 0;
    const auto first = ts.text_of(ts.tokens[cursor]);
    ++cursor;
    ++cursor;
    CUPEL_CHECK_NE(ts.text_of(ts.tokens[cursor]), first);
    cursor = 0;  // O(1) 回退
    CUPEL_CHECK_EQ(ts.text_of(ts.tokens[cursor]), first);
}

CUPEL_TEST(token_stream, line_and_column_positions_are_recoverable) {
    auto ts = lex_only("a := 1;\nb := 2;\n");
    const auto second_line_b = ts.tokens[4];  // a := 1 ; b
    const auto pos = ts.pos_of(second_line_b);
    CUPEL_CHECK_EQ(pos.line, 2u);
    CUPEL_CHECK_EQ(pos.col, 1u);
}

CUPEL_TEST(token_stream, parse_tokens_is_repeatable_on_the_same_stream) {
    // 回退能力的最高级形态：把同一份 token 流解析两遍，结果必须完全一致
    auto ts = lex_only("f: () -> int = { return 1 + 2 * 3; }");
    auto r1 = syntax::parse_tokens(ts);
    auto r2 = syntax::parse_tokens(ts);
    CUPEL_CHECK(r1.ok());
    CUPEL_CHECK(r2.ok());
    CUPEL_CHECK(r1.ast && r2.ast);
    if (r1.ast && r2.ast) CUPEL_CHECK_EQ(r1.ast->dump(), r2.ast->dump());
}

CUPEL_TEST(token_stream, dump_is_stable_and_carries_text) {
    auto ts = lex_only("x := 42;");
    const auto text = ts.dump();
    CUPEL_CHECK(text.find("identifier:x") != std::string::npos);
    CUPEL_CHECK(text.find("int-literal:42") != std::string::npos);
    CUPEL_CHECK_EQ(ts.dump(), text);  // 幂等
}
