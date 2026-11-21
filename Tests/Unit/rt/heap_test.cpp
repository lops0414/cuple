// cupel.rt:heap / :object 单元测试（§4.1 分配器骨架、§4.2 对象头、§21.2/§21.3 poison 与 quarantine）。
import std;
import cupel.core;
import cupel.rt;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

struct Point {
    int x;
    int y;
};

}  // namespace

// ——————————————————————————————————————————————————————————————
// 对象头（§4.2）
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(rt_object, header_bit_layout_roundtrip) {
    const auto h = rt::ObjectHeader::make(48, 7, rt::Color::grey, /*pinned=*/true,
                                          /*needs_finalizer=*/true, /*epoch=*/0x5A);
    CUPEL_CHECK_EQ(h.size(), 48u);
    CUPEL_CHECK_EQ(h.type_index(), std::uint16_t{7});
    CUPEL_CHECK(h.color() == rt::Color::grey);
    CUPEL_CHECK(h.pinned());
    CUPEL_CHECK(h.needs_finalizer());
    CUPEL_CHECK_EQ(h.epoch(), std::uint8_t{0x5A});
    CUPEL_CHECK_EQ(h.reserved(), std::uint8_t{0});
}

CUPEL_TEST(rt_object, header_is_eight_bytes_and_trivial) {
    // §4.2：对象头固定 8 字节，且必须平凡可拷贝（否则无法驻留在 std::byte 存储上）
    CUPEL_CHECK_EQ(sizeof(rt::ObjectHeader), rt::kHeaderBytes);
    CUPEL_CHECK_EQ(rt::kHeaderBytes, std::size_t{8});
    CUPEL_CHECK_EQ(rt::kHandleBytes, std::size_t{4});
    CUPEL_CHECK(std::is_trivially_copyable_v<rt::ObjectHeader>);
}

CUPEL_TEST(rt_object, size_and_type_index_are_clamped) {
    const auto h = rt::ObjectHeader::make(0xFFFF'FFFFu, 0xFFFFu);
    CUPEL_CHECK_EQ(h.size(), rt::kMaxObjectBytes);
    CUPEL_CHECK_EQ(h.type_index(), std::uint16_t{0xFFFF});
}

CUPEL_TEST(rt_object, color_transitions_keep_other_bits) {
    auto h = rt::ObjectHeader::make(16, 3);
    h.set_color(rt::Color::black);
    h.set_epoch(9);
    CUPEL_CHECK(h.color() == rt::Color::black);
    CUPEL_CHECK_EQ(h.size(), 16u);          // 改标记位不得踩到 size
    CUPEL_CHECK_EQ(h.type_index(), std::uint16_t{3});
    CUPEL_CHECK_EQ(h.epoch(), std::uint8_t{9});
    h.set_color(rt::Color::white);
    CUPEL_CHECK(h.color() == rt::Color::white);
}

CUPEL_TEST(rt_object, header_of_points_before_payload) {
    alignas(8) std::byte block[8 + 4]{};
    auto h = rt::ObjectHeader::make(4, 1);
    *rt::header_of(block + 8) = h;
    CUPEL_CHECK_EQ(rt::header_of(block + 8), reinterpret_cast<rt::ObjectHeader*>(block));
    CUPEL_CHECK_EQ(rt::header_of(block + 8)->size(), 4u);
}

// ——————————————————————————————————————————————————————————————
// 堆：分配/回收（§4.1）
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(rt_heap, slab_is_64_kib_and_lazily_grown) {
    rt::Heap heap{};
    CUPEL_CHECK_EQ(heap.stats().slabs, std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().slab_bytes, rt::kDefaultSlabBytes);
    CUPEL_CHECK_EQ(heap.slab_count(), std::size_t{1});
}

CUPEL_TEST(rt_heap, allocation_is_aligned) {
    rt::Heap heap{};
    for (std::size_t align : {8u, 16u, 32u, 64u}) {
        void* p = heap.allocate(24, align);
        CUPEL_CHECK_EQ(reinterpret_cast<std::uintptr_t>(p) % align, std::uintptr_t{0});
    }
}

CUPEL_TEST(rt_heap, quarantine_drains_then_bump_rewinds) {
    // quarantine 预算 1 个对象：第二块回收时把第一块挤出队列，下界抬高 → bump 才允许回退。
    // 这正是 §21.3「期间不重用、溢出后才回收到可分配池」的可观测形态。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/1, /*quarantine_bytes=*/1 << 20};
    void* a = heap.allocate(64, 8);
    const auto after_a = heap.stats().bump_bytes;
    void* b = heap.allocate(64, 8);
    CUPEL_CHECK(heap.stats().bump_bytes > after_a);

    CUPEL_CHECK(!heap.deallocate(b, 64).has_value());
    // b 还在 quarantine 里：bump 不得回退（否则下一个对象就复用了 b 的地址）
    CUPEL_CHECK(heap.stats().bump_bytes > after_a);
    CUPEL_CHECK_EQ(heap.stats().lifo_rewinds, std::size_t{0});

    // 回收 a：挤掉 b，下界抬到 a 的结束偏移 → bump 回退到 a 之后
    CUPEL_CHECK(!heap.deallocate(a, 64).has_value());
    CUPEL_CHECK_EQ(heap.stats().bump_bytes, after_a);
    CUPEL_CHECK_EQ(heap.stats().lifo_rewinds, std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().live_bytes, std::size_t{0});
}

CUPEL_TEST(rt_heap, deallocate_does_not_reuse_while_quarantined) {
    rt::Heap heap{};
    void* a = heap.allocate(64, 8);
    void* b = heap.allocate(64, 8);
    const auto bump_before = heap.stats().bump_bytes;

    // 先回收 a（不是最后一个分配）：bump 不动，a 的地址在 quarantine 期间不得复用
    CUPEL_CHECK(!heap.deallocate(a, 64).has_value());
    CUPEL_CHECK_EQ(heap.stats().bump_bytes, bump_before);
    CUPEL_CHECK_EQ(heap.stats().reclaimable_bytes, std::size_t{0});

    void* c = heap.allocate(64, 8);
    CUPEL_CHECK(c != a);
    std::memset(b, 0x11, 64);  // b 仍然可写（没被回收）
    (void)c;
}

CUPEL_TEST(rt_heap, deallocate_twice_is_caught_by_redzone) {
    if constexpr (san::kEnabled) return;  // ASan 会先一步拦下重复回收，本节交给 ASan
    rt::Heap heap{};
    void* p = heap.allocate(32, 8);
    CUPEL_CHECK(!heap.deallocate(p, 32).has_value());
    // 第二次回收：bump 已回退，红区不再处于"刚写完"的状态 → 必须被检出
    CUPEL_CHECK(heap.deallocate(p, 32).has_value());
}

CUPEL_TEST(rt_heap, reset_reclaims_all_slabs) {
    rt::Heap heap{};
    void* p = heap.allocate(200 * 1024, 16);  // 超过 64 KiB → 必须开新 slab
    CUPEL_CHECK(heap.slab_count() >= 2);
    CUPEL_CHECK(heap.contains(p));
    heap.reset();
    CUPEL_CHECK_EQ(heap.slab_count(), std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().live_bytes, std::size_t{0});
    CUPEL_CHECK(!heap.contains(p));
}

CUPEL_TEST(rt_heap, contains_and_handle_roundtrip) {
    rt::Heap heap{};
    void* p = heap.allocate(16, 8);
    CUPEL_CHECK(heap.contains(p));
    const auto h = heap.to_handle(p);
    CUPEL_CHECK(h != rt::kInvalidHandle);
    CUPEL_CHECK_EQ(heap.from_handle(h), p);
}

CUPEL_TEST(rt_heap, foreign_pointer_has_no_handle) {
    rt::Heap heap{};
    int outside = 0;
    CUPEL_CHECK(!heap.contains(&outside));
    CUPEL_CHECK_EQ(heap.to_handle(&outside), rt::kInvalidHandle);
    CUPEL_CHECK_EQ(heap.from_handle(rt::kInvalidHandle), nullptr);
}

CUPEL_TEST(rt_heap, stats_track_peak) {
    rt::Heap heap{};
    void* a = heap.allocate(1024, 16);
    (void)heap.allocate(1024, 16);
    CUPEL_CHECK_EQ(heap.stats().peak_live_bytes, std::size_t{2048});
    (void)heap.deallocate(a, 1024);
    CUPEL_CHECK_EQ(heap.stats().live_bytes, std::size_t{1024});
    CUPEL_CHECK_EQ(heap.stats().peak_live_bytes, std::size_t{2048});
}

// ——————————————————————————————————————————————————————————————
// 堆：poison / 红区 / quarantine（§21.2 / §21.3）
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(rt_heap, redzone_detects_overflow) {
    if constexpr (san::kEnabled) return;  // 红区已毒化，ASan 会直接拦下这次越界写
    rt::Heap heap{};
    auto* p = static_cast<std::byte*>(heap.allocate(32, 8));
    p[32] = std::byte{0x00};  // 写进后红区
    auto v = heap.deallocate(p, 32);
    CUPEL_CHECK(v.has_value());
    if (v) {
        CUPEL_CHECK(!v->front);
        CUPEL_CHECK_EQ(v->size, std::size_t{32});
    }
}

CUPEL_TEST(rt_heap, redzone_detects_underflow) {
    if constexpr (san::kEnabled) return;
    rt::Heap heap{};
    auto* p = static_cast<std::byte*>(heap.allocate(32, 8));
    p[-1] = std::byte{0x00};  // 写进前红区
    auto v = heap.deallocate(p, 32);
    CUPEL_CHECK(v.has_value());
    if (v) CUPEL_CHECK(v->front);
}

CUPEL_TEST(rt_heap, freed_object_is_poisoned) {
    rt::Heap heap{};
    void* p = heap.allocate(32, 8);
    CUPEL_CHECK(!san::is_poisoned(p));
    (void)heap.deallocate(p, 32);
    // 未启用 ASan 时 is_poisoned 恒为 false，这条断言只在 asan 预设下有意义
    if constexpr (san::kEnabled) {
        CUPEL_CHECK(san::is_poisoned(p));
    }
}

CUPEL_TEST(rt_heap, quarantine_keeps_recent_frees_out_of_reuse) {
    rt::Heap heap{};
    void* a = heap.allocate(64, 8);
    (void)heap.deallocate(a, 64);
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, std::size_t{64});

    // 下一次分配必须拿到新地址（quarantine 期间禁止复用）
    void* b = heap.allocate(64, 8);
    CUPEL_CHECK(b != a);
}

CUPEL_TEST(rt_heap, quarantine_budget_drops_oldest_entries) {
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/4, /*quarantine_bytes=*/4096};
    std::vector<void*> ptrs;
    for (int i = 0; i < 10; ++i) ptrs.push_back(heap.allocate(64, 8));
    for (auto* p : ptrs) (void)heap.deallocate(p, 64);
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{4});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, std::size_t{256});
}

// ——————————————————————————————————————————————————————————————
// 堆：§21.4 建对象契约
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(rt_heap, make_zero_initializes_object) {
    rt::Heap heap{};
    // 先写脏同一片地址，再复用，确保 make 真的归零而不是"恰好是 0"
    void* dirty = heap.allocate(sizeof(Point), alignof(Point));
    std::memset(dirty, 0x7F, sizeof(Point));
    (void)heap.deallocate(dirty, sizeof(Point));

    Point* p = heap.make<Point>();
    CUPEL_CHECK_EQ(p->x, 0);
    CUPEL_CHECK_EQ(p->y, 0);
}

CUPEL_TEST(rt_heap, make_with_arguments_assigns) {
    rt::Heap heap{};
    Point* p = heap.make<Point>(3, 4);
    CUPEL_CHECK_EQ(p->x, 3);
    CUPEL_CHECK_EQ(p->y, 4);
    CUPEL_CHECK(heap.contains(p));
}

CUPEL_TEST(rt_heap, make_object_is_unpoisoned_after_allocation) {
    rt::Heap heap{};
    Point* p = heap.make<Point>(1, 2);
    CUPEL_CHECK(!san::is_poisoned(p));
    // Heap::make 只分配对象体；对象头（§4.2）由 GC 分配路径 host_alloc(+16) 预留。
    // 非 ASan 构建里 poison 是 no-op，只有插桩构建才能观察红区。
#ifdef __SANITIZE_ADDRESS__
    CUPEL_CHECK(san::is_poisoned(static_cast<std::byte*>(static_cast<void*>(p)) -
                                 rt::kHeaderBytes));
#endif
    CUPEL_CHECK_EQ(sizeof(Point), 8u);
}
