// cupel.rt:memory 单元测试（§3.4 wasm 64 KiB 页语义、§21.6 越界是最大盲区）。
import std;
import cupel.core;
import cupel.rt;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

CUPEL_TEST(rt_memory, pages_and_size) {
    rt::LinearMemory mem{2};
    CUPEL_CHECK_EQ(mem.pages(), 2u);
    CUPEL_CHECK_EQ(mem.size_bytes(), std::size_t{2} * rt::kPageSize);
    CUPEL_CHECK_EQ(mem.size_bytes(), std::size_t{131072});
    CUPEL_CHECK_EQ(mem.max_pages(), rt::kMaxPages);
}

CUPEL_TEST(rt_memory, fresh_memory_is_zeroed) {
    rt::LinearMemory mem{1};
    auto bytes = mem.bytes();
    CUPEL_CHECK_EQ(bytes.size(), rt::kPageSize);
    for (std::uint8_t b : bytes) {
        if (b != 0) {
            CUPEL_CHECK(false);
            return;
        }
    }
    CUPEL_CHECK(true);
}

CUPEL_TEST(rt_memory, grow_returns_previous_page_count) {
    rt::LinearMemory mem{1};
    CUPEL_CHECK_EQ(mem.grow(1), std::int32_t{1});
    CUPEL_CHECK_EQ(mem.pages(), 2u);
    CUPEL_CHECK_EQ(mem.grow(0), std::int32_t{2});  // delta=0 也返回旧页数（规范）
    CUPEL_CHECK_EQ(mem.pages(), 2u);
}

CUPEL_TEST(rt_memory, grow_beyond_max_returns_minus_one) {
    rt::LinearMemory mem{1, 2};
    CUPEL_CHECK_EQ(mem.max_pages(), 2u);
    CUPEL_CHECK_EQ(mem.grow(1), std::int32_t{1});
    CUPEL_CHECK_EQ(mem.grow(1), std::int32_t{-1});
    CUPEL_CHECK_EQ(mem.pages(), 2u);
    CUPEL_CHECK_EQ(mem.size_bytes(), std::size_t{2} * rt::kPageSize);
}

CUPEL_TEST(rt_memory, grow_preserves_existing_content) {
    rt::LinearMemory mem{1};
    mem.write(0, 4, 0xDEADBEEFu);
    mem.write(rt::kPageSize - 1, 1, 0x7Fu);
    CUPEL_CHECK_EQ(mem.grow(1), std::int32_t{1});
    CUPEL_CHECK_EQ(mem.read(0, 4), std::uint64_t{0xDEADBEEF});
    CUPEL_CHECK_EQ(mem.read(rt::kPageSize - 1, 1), std::uint64_t{0x7F});
    CUPEL_CHECK_EQ(mem.pages(), 2u);
}

CUPEL_TEST(rt_memory, bounds_check_rejects_tail) {
    rt::LinearMemory mem{1};
    const auto size = mem.size_bytes();
    CUPEL_CHECK(mem.in_bounds(0, 4));
    CUPEL_CHECK(mem.in_bounds(size - 4, 4));
    CUPEL_CHECK(!mem.in_bounds(size - 3, 4));   // 尾部跨界
    CUPEL_CHECK(!mem.in_bounds(size, 1));
}

CUPEL_TEST(rt_memory, bounds_check_rejects_address_wraparound) {
    // i32 地址 + 长度必须按 64 位算，否则 0xFFFFFFFF + 4 会回绕成 3 而"通过"检查（§21.6）
    rt::LinearMemory mem{1};
    CUPEL_CHECK(!mem.in_bounds(0xFFFF'FFFFull, 4));
    CUPEL_CHECK(!mem.in_bounds(0xFFFF'FFFF'FFFF'FFFFull, 1));
}

CUPEL_TEST(rt_memory, read_write_is_little_endian) {
    rt::LinearMemory mem{1};
    mem.write(16, 8, 0x0102'0304'0506'0708ull);
    CUPEL_CHECK_EQ(mem.read(16, 1), std::uint64_t{0x08});
    CUPEL_CHECK_EQ(mem.read(16, 2), std::uint64_t{0x0708});
    CUPEL_CHECK_EQ(mem.read(20, 4), std::uint64_t{0x0102'0304});
    CUPEL_CHECK_EQ(mem.read(16, 8), std::uint64_t{0x0102'0304'0506'0708});
}

CUPEL_TEST(rt_memory, write_bytes_copies_segment) {
    rt::LinearMemory mem{1};
    const std::vector<std::uint8_t> src{1, 2, 3, 4, 5};
    mem.write_bytes(100, src);
    auto bytes = mem.bytes();
    CUPEL_CHECK_EQ(bytes[100], std::uint8_t{1});
    CUPEL_CHECK_EQ(bytes[104], std::uint8_t{5});
    CUPEL_CHECK_EQ(bytes[105], std::uint8_t{0});
}

CUPEL_TEST(rt_memory, move_keeps_content_and_pages) {
    rt::LinearMemory a{1};
    a.write(8, 4, 0xAABBCCDDu);
    rt::LinearMemory b{std::move(a)};
    CUPEL_CHECK_EQ(b.pages(), 1u);
    CUPEL_CHECK_EQ(b.read(8, 4), std::uint64_t{0xAABBCCDD});
}

CUPEL_TEST(rt_memory, zero_pages_memory_allocates_nothing_visible) {
    // 无 memory 段的模块：LinearMemory{0} 的尺寸为 0，任何访问都必须越界
    rt::LinearMemory mem{0};
    CUPEL_CHECK_EQ(mem.size_bytes(), std::size_t{0});
    CUPEL_CHECK(!mem.in_bounds(0, 1));
}

CUPEL_TEST(rt_memory, guard_page_is_poisoned_beyond_valid_size) {
    rt::LinearMemory mem{1};
    // 有效页之外的一页是剧毒的警戒区（§21.6）：抓"越过末尾一点点"的越界
    if constexpr (san::kEnabled) {
        auto* base = mem.bytes().data();
        CUPEL_CHECK(!san::is_poisoned(base + mem.size_bytes() - 1));
        CUPEL_CHECK(san::is_poisoned(base + mem.size_bytes()));
    }
    CUPEL_CHECK_EQ(mem.size_bytes(), rt::kPageSize);
}
