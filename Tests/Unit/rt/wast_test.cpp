// 驱动自己的解析层单测（§18.4）：只吃几行内联 .wast，不跑大语料。
// 判据：断言条数、类型、值位模式、行号；不在这里触达解释器。
import std;
import cupel.test;
#include "framework.hpp"
import cupel.wast.driver;
import cupel.wast.malformed;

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

// ————————————————————————————————————————————————————————————————
// assert_malformed 的判定（§18.4）：策略在模块 `cupel.wast.malformed`，
// 驱动与单测吃的是同一份实现，所以这里的结论就是驱动跑语料时的结论。
// ————————————————————————————————————————————————————————————————

// ① 畸形 quote：文本层就能判死（括号未闭合）→ verdict = pass（"期望失败"成立）。
//    逆向：补上右括号后不能再判 pass，必须继续走编译。
CUPEL_TEST(wast_malformed, quote_text_level_rejection) {
    const auto bad = wast::precheck_malformed_quote("(func (i32.const 0)");
    CUPEL_CHECK(bad.verdict == wast::MalformedVerdict::pass);
    CUPEL_CHECK(bad.reason.contains("畸形"));

    const auto ok = wast::precheck_malformed_quote("(func (i32.const 0))");
    CUPEL_CHECK(ok.verdict == wast::MalformedVerdict::needs_compile);

    // 粘连 token（`(data"a")`）在 WAT 文本格式里是畸形，严格模式下必须被拒。
    const auto glued = wast::precheck_malformed_quote("(data\"a\")");
    CUPEL_CHECK(glued.verdict == wast::MalformedVerdict::pass);

    // 逆向：加一个空格就不再是畸形。
    const auto spaced = wast::precheck_malformed_quote("(data \"a\")");
    CUPEL_CHECK(spaced.verdict == wast::MalformedVerdict::needs_compile);
}

// ② 用了驱动**没实现**的语法（注解提案）→ 必须 skip，不能算 pass。
//    逆向：把注解换成普通字段后不能是 skip。
CUPEL_TEST(wast_malformed, unsupported_syntax_is_skip_not_pass) {
    const auto ann = wast::precheck_malformed_quote("(func (@custom \"x\"))");
    CUPEL_CHECK(ann.verdict == wast::MalformedVerdict::skip);
    CUPEL_CHECK(ann.reason.contains("driver-unsupported"));

    const auto plain = wast::precheck_malformed_quote("(func)");
    CUPEL_CHECK(plain.verdict == wast::MalformedVerdict::needs_compile);
}

// ③ binary 载体：合法字节 → 判定 fail（期望失败但被接受了，是解码器缺陷）；
//    畸形字节 → 判定 pass（确实失败）。两条互为逆向，且走的是**真的** wasm::decode。
CUPEL_TEST(wast_malformed, binary_verdicts) {
    const auto bytes = [](std::initializer_list<unsigned> xs) {
        std::vector<std::byte> out;
        for (unsigned x : xs) out.push_back(static_cast<std::byte>(x));
        return out;
    };
    // 最小的合法模块：magic + version。
    const auto valid = bytes({0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00});
    const auto accepted = wast::judge_malformed_binary(valid);
    CUPEL_CHECK(accepted.verdict == wast::MalformedVerdict::fail);
    CUPEL_CHECK(accepted.reason.contains("接受了"));

    // 同样的字节，魔数被改坏 → 解码期拒绝 → 判定 pass。
    auto broken = valid;
    broken[0] = std::byte{0x01};
    const auto rejected = wast::judge_malformed_binary(broken);
    CUPEL_CHECK(rejected.verdict == wast::MalformedVerdict::pass);

    // 截断的版本号同样必须被判 pass（解码器不能"读多少算多少"）。
    auto truncated = valid;
    truncated.pop_back();
    CUPEL_CHECK(wast::judge_malformed_binary(truncated).verdict ==
                wast::MalformedVerdict::pass);
}