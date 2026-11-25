// 降级层：println 内建 → 运行时导入序列 + 字符串池布局（§8.2 / §9 ABI）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.lower;
import cupel.wasm;
import cupel.test;
#include "framework.hpp"
#include "lower/helper.hpp"

using namespace cupel;
using namespace cupel_test;

namespace {

[[nodiscard]] auto contains(const std::vector<std::string>& v, std::string_view s) -> bool {
    for (const auto& e : v) {
        if (e == s) return true;
    }
    return false;
}

}  // namespace

CUPEL_TEST(lower_print, println_with_one_int_arg) {
    Lowered l{"main: () = {\n    std::println(\"v={}\", 42);\n}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;

    const auto names = l.import_names();
    // 一次 print/println = 一次原子输出事务：多两个导入（out_begin/out_end）。
    CUPEL_CHECK_EQ(names.size(), std::size_t{5});
    CUPEL_CHECK(contains(names, "print_str"));
    CUPEL_CHECK(contains(names, "print_i32"));
    CUPEL_CHECK(contains(names, "print_nl"));
    CUPEL_CHECK(contains(names, "out_begin"));
    CUPEL_CHECK(contains(names, "out_end"));
}

CUPEL_TEST(lower_print, string_pool_has_length_prefixed_layout) {
    Lowered l{"main: () = {\n    std::println(\"v={}\", 42);\n}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    CUPEL_CHECK(!l.module->data.empty());
    const auto& seg = l.module->data.front();
    // 头部：[u32 小端长度][UTF-8][0]
    CUPEL_CHECK(seg.bytes.size() >= 6);
    const auto len = static_cast<std::uint32_t>(seg.bytes[0]) |
                     (static_cast<std::uint32_t>(seg.bytes[1]) << 8) |
                     (static_cast<std::uint32_t>(seg.bytes[2]) << 16) |
                     (static_cast<std::uint32_t>(seg.bytes[3]) << 24);
    // 格式串在 '{}' 处切分：第一段字面量为 "v="
    CUPEL_CHECK_EQ(len, 2u);
    CUPEL_CHECK_EQ(std::string(reinterpret_cast<const char*>(&seg.bytes[4]), 2),
                   std::string{"v="});
    CUPEL_CHECK_EQ(seg.bytes[6], std::uint8_t{0});  // 结尾 NUL
}

CUPEL_TEST(lower_print, plain_string_argument_produces_single_print_str) {
    Lowered l{"main: () = {\n    std::println(\"hello\");\n}\n"};
    CUPEL_CHECK(l.ok());
    const auto names = l.import_names();
    CUPEL_CHECK_EQ(names.size(), std::size_t{4});  // print_str + print_nl + out_begin/out_end
}

CUPEL_TEST(lower_print, print_without_newline_skips_print_nl) {
    Lowered l{"main: () = {\n    std::print(\"hi\");\n}\n"};
    CUPEL_CHECK(l.ok());
    const auto names = l.import_names();
    CUPEL_CHECK_EQ(names.size(), std::size_t{3});  // print_str + out_begin/out_end
    CUPEL_CHECK(contains(names, "print_str"));
    CUPEL_CHECK(!contains(names, "print_nl"));
}

CUPEL_TEST(lower_print, escaped_brace_emits_literal) {
    Lowered l{"main: () = {\n    std::println(\"{{{}}}\", 7);\n}\n"};
    CUPEL_CHECK(l.ok());
    if (!l.module) return;
    // "{{" → 字面 '{'，然后 "{}" 填一个参数 → 一共两次 print_str
    const auto names = l.import_names();
    CUPEL_CHECK(contains(names, "print_i32"));
    CUPEL_CHECK(contains(names, "print_str"));
}

CUPEL_TEST(lower_print, mixed_argument_types_pick_matching_imports) {
    Lowered l{"main: () = {\n    std::println(\"{} {} {}\", 1, 2.5, true);\n}\n"};
    CUPEL_CHECK(l.ok());
    const auto names = l.import_names();
    CUPEL_CHECK(contains(names, "print_i32"));
    CUPEL_CHECK(contains(names, "print_f64"));
    CUPEL_CHECK(contains(names, "print_bool"));
}

CUPEL_TEST(lower_print, main_imports_are_deduplicated) {
    Lowered l{
        "main: () = {\n"
        "    std::println(\"a={}\", 1);\n"
        "    std::println(\"b={}\", 2);\n"
        "}\n"};
    CUPEL_CHECK(l.ok());
    const auto names = l.import_names();
    // 同样的导入名只声明一次（索引空间不重复膨胀）
    std::size_t count = 0;
    for (const auto& n : names) {
        if (n == "print_i32") ++count;
    }
    CUPEL_CHECK_EQ(count, std::size_t{1});
}
