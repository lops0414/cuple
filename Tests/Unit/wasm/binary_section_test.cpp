// 二进制层：模块头、section 顺序、截断、非法 opcode（§3.1 / §18.1）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using namespace cupel_test;

CUPEL_TEST(binary_section, empty_module_decodes) {
    ModuleBuilder mb{};
    const auto bytes = mb.finish();
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    CUPEL_CHECK(m->types.empty());
    CUPEL_CHECK(m->funcs.empty());
    CUPEL_CHECK(m->exports.empty());
    CUPEL_CHECK(!m->has_memory);
}

CUPEL_TEST(binary_section, header_is_spec_exact) {
    ModuleBuilder mb{};
    const auto bytes = mb.finish();
    CUPEL_CHECK_EQ(bytes.size(), std::size_t{8});
    const auto expected = cupel_test::wasm_header();
    for (std::size_t i = 0; i < expected.size(); ++i) {
        CUPEL_CHECK(bytes[i] == expected[i]);
    }
}

CUPEL_TEST(binary_section, bad_magic_is_rejected) {
    auto bytes = cupel_test::wasm_header();
    bytes[1] = std::byte{'x'};
    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_magic_mismatch);
}

CUPEL_TEST(binary_section, bad_version_is_rejected) {
    auto bytes = cupel_test::wasm_header();
    bytes[4] = std::byte{0x02};
    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_magic_mismatch);
}

CUPEL_TEST(binary_section, too_short_is_truncated) {
    std::vector<std::byte> bytes{std::byte{0x00}, std::byte{0x61}};
    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_truncated);
}

CUPEL_TEST(binary_section, duplicate_type_section_is_out_of_order) {
    auto bytes = cupel_test::wasm_header();
    // section 1（type）：长度 1，内容 count=0
    bytes.push_back(std::byte{0x01});
    bytes.push_back(std::byte{0x01});
    bytes.push_back(std::byte{0x00});
    // 再来一次 section 1 → 违反"id 严格递增"
    bytes.push_back(std::byte{0x01});
    bytes.push_back(std::byte{0x01});
    bytes.push_back(std::byte{0x00});

    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_bad_section);
}

CUPEL_TEST(binary_section, section_size_overflow_is_rejected) {
    auto bytes = cupel_test::wasm_header();
    bytes.push_back(std::byte{0x01});  // type
    bytes.push_back(std::byte{0x7F});  // 声称 127 字节，实际没有
    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_bad_section);
}

CUPEL_TEST(binary_section, unknown_opcode_is_rejected) {
    // 0x06 不在实现的 177 条指令里（§3.3 未实现扩展一律非法）
    auto bytes = cupel_test::single_func_module({}, {}, {}, [](CodeBuilder& cb) {
        cb.op(static_cast<Op>(0x06));
    });
    auto m = decode(bytes);
    CUPEL_CHECK(!m.has_value());
    CUPEL_CHECK(m.error().code == ErrCode::wasm_bad_opcode);
}

CUPEL_TEST(binary_section, custom_section_is_ignored) {
    ModuleBuilder mb{};
    mb.add_custom_section("cupel.gcmap", {0x00, 0x01, 0x02});
    const auto bytes = mb.finish();
    auto m = expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    CUPEL_CHECK(m->funcs.empty());
}

CUPEL_TEST(binary_section, opcode_table_matches_spec_bytes) {
    // 枚举值即 opcode：抽查关键锚点，防止有人"顺手改成序号"
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::unreachable), std::uint8_t{0x00});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::nop), std::uint8_t{0x01});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::block), std::uint8_t{0x02});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::loop), std::uint8_t{0x03});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::if_), std::uint8_t{0x04});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::else_), std::uint8_t{0x05});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::end), std::uint8_t{0x0B});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::br), std::uint8_t{0x0C});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::call), std::uint8_t{0x10});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::local_get), std::uint8_t{0x20});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::i32_load), std::uint8_t{0x28});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::i32_store), std::uint8_t{0x36});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::i32_const), std::uint8_t{0x41});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::i32_add), std::uint8_t{0x6A});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::f64_sqrt), std::uint8_t{0x9F});
    CUPEL_CHECK_EQ(static_cast<std::uint8_t>(Op::i64_extend32_s), std::uint8_t{0xC4});
    // 已知区间之外一律未实现
    CUPEL_CHECK(!op_is_known(0x06));
    CUPEL_CHECK(!op_is_known(0xC5));
    CUPEL_CHECK(!op_is_known(0xFF));
    CUPEL_CHECK(op_is_known(0x6A));
}
