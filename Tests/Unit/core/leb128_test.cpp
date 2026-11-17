// LEB128 编解码边界（§18.1 core/leb128_test.cpp）
import std;
import cupel.core;
import cupel.test;

#include "framework.hpp"

namespace {

auto bytes(std::initializer_list<unsigned> xs) -> std::vector<std::byte> {
    std::vector<std::byte> v;
    for (auto x : xs) v.push_back(static_cast<std::byte>(x));
    return v;
}

}  // namespace

CUPEL_TEST(leb128, u32_zero) {
    auto e = cupel::leb128::encode_u32_to_bytes(0);
    CUPEL_CHECK_EQ(e.size(), std::size_t{1});
    CUPEL_CHECK_EQ(static_cast<unsigned>(e[0]), 0u);
    auto d = cupel::leb128::decode_u32(e);
    CUPEL_CHECK(d.ok);
    CUPEL_CHECK_EQ(d.value, 0u);
    CUPEL_CHECK_EQ(d.bytes, 1u);
}

CUPEL_TEST(leb128, u32_boundary_127) {
    auto e = cupel::leb128::encode_u32_to_bytes(127);
    CUPEL_CHECK_EQ(static_cast<unsigned>(e[0]), 0x7Fu);  // 单字节，最高位不置位
    CUPEL_CHECK_EQ(cupel::leb128::decode_u32(e).value, 127u);
}

CUPEL_TEST(leb128, u32_boundary_128) {
    auto e = cupel::leb128::encode_u32_to_bytes(128);
    CUPEL_CHECK_EQ(e.size(), std::size_t{2});
    CUPEL_CHECK_EQ(static_cast<unsigned>(e[0]), 0x80u);
    CUPEL_CHECK_EQ(static_cast<unsigned>(e[1]), 0x01u);
    CUPEL_CHECK_EQ(cupel::leb128::decode_u32(e).value, 128u);
}

CUPEL_TEST(leb128, u32_max) {
    auto e = cupel::leb128::encode_u32_to_bytes(0xFFFF'FFFFu);
    CUPEL_CHECK_EQ(e.size(), std::size_t{5});
    auto d = cupel::leb128::decode_u32(e);
    CUPEL_CHECK(d.ok);
    CUPEL_CHECK_EQ(d.value, 0xFFFF'FFFFull);
}

CUPEL_TEST(leb128, u32_reject_overlong) {
    // 6 字节编码：规范不允许（u32 最多 5 字节）
    auto bad = bytes({0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x01});
    auto d = cupel::leb128::decode_u32(bad);
    CUPEL_CHECK(!d.ok);
    CUPEL_CHECK(d.code == cupel::ErrCode::wasm_bad_section);
}

CUPEL_TEST(leb128, u32_truncated) {
    auto bad = bytes({0x80, 0x80});
    auto d = cupel::leb128::decode_u32(bad);
    CUPEL_CHECK(!d.ok);
    CUPEL_CHECK(d.code == cupel::ErrCode::wasm_truncated);
}

CUPEL_TEST(leb128, s32_negative_roundtrip) {
    for (std::int32_t v : {-1, -2, -64, -65, -128, -129, -100000, std::numeric_limits<std::int32_t>::min(), std::numeric_limits<std::int32_t>::max()}) {
        std::vector<std::byte> buf;
        cupel::leb128::encode_s32(buf, v);
        auto d = cupel::leb128::decode_s32(buf);
        CUPEL_CHECK(d.ok);
        CUPEL_CHECK_EQ(static_cast<std::int32_t>(d.value), v);
        CUPEL_CHECK_EQ(d.bytes, static_cast<unsigned>(buf.size()));
    }
}

CUPEL_TEST(leb128, s32_min_single_byte_encoding) {
    // -1 编码为 0x7F（单字节）
    std::vector<std::byte> buf;
    cupel::leb128::encode_s32(buf, -1);
    CUPEL_CHECK_EQ(buf.size(), std::size_t{1});
    CUPEL_CHECK_EQ(static_cast<unsigned>(buf[0]), 0x7Fu);
}

CUPEL_TEST(leb128, s64_extremes) {
    for (std::int64_t v : {std::numeric_limits<std::int64_t>::min(),
                           std::numeric_limits<std::int64_t>::min() + 1,
                           std::int64_t{-1}, std::int64_t{0}, std::int64_t{1},
                           std::numeric_limits<std::int64_t>::max()}) {
        std::vector<std::byte> buf;
        cupel::leb128::encode_s64(buf, v);
        auto d = cupel::leb128::decode_s64(buf);
        CUPEL_CHECK(d.ok);
        CUPEL_CHECK_EQ(static_cast<std::int64_t>(d.value), v);
    }
}

CUPEL_TEST(leb128, u64_extremes) {
    for (std::uint64_t v : {0ull, 1ull, 0x80ull, 0xFFFF'FFFF'FFFF'FFFFull}) {
        std::vector<std::byte> buf;
        cupel::leb128::encode_u64(buf, v);
        auto d = cupel::leb128::decode_u64(buf);
        CUPEL_CHECK(d.ok);
        CUPEL_CHECK_EQ(d.value, v);
    }
}

CUPEL_TEST(leb128, decode_offset_is_honored) {
    std::vector<std::byte> buf{std::byte{0xAA}, std::byte{0xBB}};
    cupel::leb128::encode_u32(buf, 300);
    auto d = cupel::leb128::decode_u32(buf, 2);
    CUPEL_CHECK(d.ok);
    CUPEL_CHECK_EQ(d.value, 300u);
}
