// cupel.rt:heap / :object 单元测试（§4.1 分配器骨架、§4.2 对象头、§21.2/§21.3 poison 与 quarantine）。
import std;
import cupel.abi;
import cupel.core;
import cupel.rt;
import cupel.test;
#include "framework.hpp"

#ifdef _WIN32
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4273)  // 自带声明与 ucrt 的 _putenv 链接属性不一致；这里只做测试用环境变量设置
#endif
extern "C" int _putenv(const char*);
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#else
extern "C" int setenv(const char*, const char*, int);
extern "C" int unsetenv(const char*);
#endif

using namespace cupel;

namespace {

struct Point {
    int x;
    int y;
};

[[nodiscard]] auto all_bytes_are(const std::byte* p, std::size_t n, unsigned char v) -> bool {
    for (std::size_t i = 0; i < n; ++i) {
        if (static_cast<unsigned char>(p[i]) != v) return false;
    }
    return true;
}

/// 设置/恢复环境变量（`CUPEL_QUARANTINE_MB` 的用例用；空值 = 删除）。
void set_env(const char* name, const char* value) {
#ifdef _WIN32
    const std::string kv = std::string{name} + "=" + value;
    (void)_putenv(kv.c_str());
#else
    if (*value == '\0') {
        (void)unsetenv(name);
    } else {
        (void)setenv(name, value, 1);
    }
#endif
}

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

CUPEL_TEST(heap, slab_object_header_is_owned_by_gc_path) {
    // §4.2「对象头藏在脚本指针之前」在本实现里由 **GC 分配路径**负责，不是 rt::Heap：
    //   interp::gc_alloc：base = host_alloc(size + abi::kGcHeaderBytes)；payload = base + 16
    //   abi::kGcHeaderBytes 的布局：+0 size / +4 mark / +8 finalizer / +12 reserved。
    // 这里把"16 字节预留 + 8 字节 §4.2 头在 Heap 侧不实现"两件事钉住，避免重复造头。
    CUPEL_CHECK_EQ(abi::kGcHeaderBytes, std::uint32_t{16});
    CUPEL_CHECK_EQ(rt::kHeaderBytes, std::size_t{8});
    CUPEL_CHECK_EQ(rt::kRedzoneBytes, std::size_t{16});

    // Heap::make 只给对象体：载荷前 8B 落在**前红区**里（毒化 + 0xFD 魔数），
    // 不是可写的 ObjectHeader；谁把 rt::header_of() 用在 make 的对象上就会踩红区。
    rt::Heap heap{};
    auto* p = static_cast<std::byte*>(static_cast<void*>(heap.make<Point>(1, 2)));
    if constexpr (san::kEnabled) {
        CUPEL_CHECK(san::is_poisoned(p - rt::kHeaderBytes));
    } else {
        CUPEL_CHECK(all_bytes_are(p - rt::kHeaderBytes, rt::kHeaderBytes, 0xFD));
    }
}

CUPEL_TEST(heap, slab_storage_always_comes_from_the_heap_slabs) {
    // §4.1「零 new/delete」的可观测形态：对象存储全部来自 Slab，不会"每个对象一次独立分配"。
    rt::Heap heap{};
    std::vector<Point*> objects;
    for (int i = 0; i < 64; ++i) objects.push_back(heap.make<Point>(i, i));
    CUPEL_CHECK_EQ(heap.slab_count(), std::size_t{1});
    for (const auto* p : objects) CUPEL_CHECK(heap.contains(p));
}

CUPEL_TEST(rt_heap, allocation_is_aligned) {
    rt::Heap heap{};
    for (std::size_t align : {8u, 16u, 32u, 64u}) {
        void* p = heap.allocate(24, align);
        CUPEL_CHECK_EQ(reinterpret_cast<std::uintptr_t>(p) % align, std::uintptr_t{0});
    }
}

CUPEL_TEST(rt_heap, quarantine_drains_then_bump_rewinds) {
    // quarantine 预算「取大者」（§21.3）：对象预算 1、字节预算 0 → 由对象预算生效。
    // 第二块回收时把第一块挤出队列，下界抬高 → bump 才允许回退。
    // 这正是 §21.3「期间不重用、溢出后才回收到可分配池」的可观测形态。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/1, /*quarantine_bytes=*/0};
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

CUPEL_TEST(heap, slab_reset_reclaims_free_and_quarantined_intervals) {
    // §4.1「清除阶段整 Slab/区间回收」：reset() 一次回收整个已用区间，不要求块是 free。
    // quarantine 里没淘汰的对象、以及被淘汰的非栈顶 free 块，都在这一刻一起归还。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/1, /*quarantine_bytes=*/0};
    void* a = heap.allocate(64, 8);
    void* b = heap.allocate(64, 8);
    (void)heap.deallocate(a, 64);  // a 进 quarantine
    (void)heap.deallocate(b, 64);  // b 入队、a 被挤出 → a 变 free（非栈顶，不回车）
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().reclaimable_bytes, std::size_t{64});

    heap.reset();
    CUPEL_CHECK_EQ(heap.stats().bump_bytes, std::size_t{0});
    CUPEL_CHECK_EQ(heap.stats().reclaimable_bytes, std::size_t{0});
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{0});

    // reset 后从 slab 头重新 bump：同一地址可再次分配（ASan 下 unpoison 必须同步发生）
    void* c = heap.allocate(64, 8);
    CUPEL_CHECK_EQ(c, a);
    CUPEL_CHECK(!san::is_poisoned(c));
}

CUPEL_TEST(heap, slab_deallocate_tracks_object_in_later_slab) {
    // 多 slab：每个 slab 各自 malloc，地址差 ≠ 逻辑偏移。回收必须按"所属 slab 基址 + 内偏移"
    // 查分配顺序表，否则第二块 slab 里的对象查不到块：既不进 quarantine 也不记账。
    rt::Heap heap{};
    const std::size_t big = 200 * 1024;
    auto* p = static_cast<std::byte*>(heap.allocate(big, 16));
    CUPEL_CHECK_EQ(heap.slab_count(), std::size_t{2});
    CUPEL_CHECK(!heap.deallocate(p, big).has_value());
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{1});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, big);
    CUPEL_CHECK_EQ(heap.stats().live_bytes, std::size_t{0});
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

CUPEL_TEST(heap, poison_freed_body_is_filled_with_freed_magic) {
    // §21.2 规则 3 + §21.3：无 ASan 的构建里 poison 是 no-op，释放必须同时把对象体写成
    // kFreedByteInt(0xFF)，否则"读已回收对象"会读到上一位租客的脏数据（静默）。
    if constexpr (san::kEnabled) return;  // ASan 下读已回收区会直接报 UAF，由上面的用例覆盖
    rt::Heap heap{};
    auto* p = static_cast<std::byte*>(heap.allocate(32, 8));
    std::memset(p, 0xAB, 32);
    CUPEL_CHECK(!heap.deallocate(p, 32).has_value());
    CUPEL_CHECK(all_bytes_are(p, 32, 0xFF));
    // quarantine 窗口内不得被"回收成可复用"：块状态仍是 quarantined，不计入 reclaimable
    CUPEL_CHECK_EQ(heap.stats().reclaimable_bytes, std::size_t{0});
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{1});
}

CUPEL_TEST(heap, poison_allocation_writes_redzone_and_pad_magic) {
    // §21.2 第 ② 条：分配时写 kRedzoneByteInt(0xFD) 与 kPadByteInt(0xFC)。
    // 这条用例只可能在非 ASan 构建里读魔数；ASan 下红区被毒化，读它本身就会报错。
    if constexpr (san::kEnabled) return;
    rt::Heap heap{};
    auto* a = static_cast<std::byte*>(heap.allocate(3, 1));
    auto* b = static_cast<std::byte*>(heap.allocate(8, 8));
    CUPEL_CHECK(all_bytes_are(a - 16, 16, 0xFD));  // a 前红区
    CUPEL_CHECK(all_bytes_are(a + 3, 16, 0xFD));   // a 后红区
    CUPEL_CHECK(all_bytes_are(b - 16, 16, 0xFD));  // b 前红区（已覆盖 a 后红区之后）
    CUPEL_CHECK(all_bytes_are(b + 8, 16, 0xFD));   // b 后红区
    // 对齐填充：b 的分配区间起点 = a 之后的后红区结束处；b-16 之前到该起点是 pad。
    auto* b_span_begin = a + 3 + 16;
    CUPEL_CHECK(b - 16 > b_span_begin);  // 对齐到 8 必然产生 pad（malloc 基址按 16 对齐）
    CUPEL_CHECK(all_bytes_are(b_span_begin, static_cast<std::size_t>(b - 16 - b_span_begin), 0xFC));
}

CUPEL_TEST(heap, poison_reuse_restores_magic_and_make_zeroes) {
    // 复用路径要同时满足三件事：unpoison（ASan 下新对象首次写不误报）、红区魔数重写、
    // make 的 §21.4 契约二（逐位归零）。quarantine 预算 0 → 回收即回退 bump，可确定复用同址。
    if constexpr (san::kEnabled) return;  // 读已回收区在 ASan 下会报 UAF
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/0, /*quarantine_bytes=*/0};
    auto* p = static_cast<std::byte*>(heap.allocate(32, 8));
    std::memset(p, 0xAB, 32);
    CUPEL_CHECK(!heap.deallocate(p, 32).has_value());
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{0});  // 预算 0：立即淘汰
    CUPEL_CHECK(all_bytes_are(p, 32, 0xFF));                          // 释放后是 0xFF

    auto* q = static_cast<std::byte*>(heap.allocate(32, 8));
    CUPEL_CHECK_EQ(q, p);                        // bump 回退 → 地址被复用
    CUPEL_CHECK(all_bytes_are(q, 32, 0xFF));     // 裸 allocate 不归零：仍是上一轮的 0xFF
    CUPEL_CHECK(all_bytes_are(q - 16, 16, 0xFD));  // 前红区魔数在分配时被重写
    CUPEL_CHECK(all_bytes_are(q + 32, 16, 0xFD));  // 后红区同理

    // make 复用同一地址：契约二要求逐位归零（覆盖复用前残留的 0xFF）
    (void)heap.deallocate(q, 32);
    Point* pt = heap.make<Point>();
    CUPEL_CHECK_EQ(static_cast<void*>(pt), static_cast<void*>(q));
    CUPEL_CHECK_EQ(pt->x, 0);
    CUPEL_CHECK_EQ(pt->y, 0);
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
    // 两个预算都超过才淘汰（§21.3「取大者」）：10×64B = 640B > 256B 且 10 > 4。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/4, /*quarantine_bytes=*/256};
    std::vector<void*> ptrs;
    for (int i = 0; i < 10; ++i) ptrs.push_back(heap.allocate(64, 8));
    for (auto* p : ptrs) (void)heap.deallocate(p, 64);
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{4});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, std::size_t{256});
    // 被挤出队列的 6 块变成 free（可回收），但仍留在分配顺序表里等栈顶回退
    CUPEL_CHECK_EQ(heap.stats().reclaimable_bytes, std::size_t{6 * 64});
}

CUPEL_TEST(heap, slab_quarantine_takes_larger_of_two_limits) {
    // §21.3「默认 256 个对象 / 4 MiB，取大者」：对象预算 4、字节预算 4096 时，
    // 10×64B = 640B 远未超字节预算 → 即使对象数 > 4 也不得淘汰（旧实现的 OR 判据会错杀到 4 个）。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/4, /*quarantine_bytes=*/4096};
    std::vector<void*> ptrs;
    for (int i = 0; i < 10; ++i) ptrs.push_back(heap.allocate(64, 8));
    for (auto* p : ptrs) (void)heap.deallocate(p, 64);
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{10});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, std::size_t{640});
}

CUPEL_TEST(heap, slab_quarantine_keeps_entries_at_exact_budget) {
    // 判据是「超过」而不是「达到」：恰好在两个上限上时必须继续保留（§21.3 的取大者边界）。
    rt::Heap heap{rt::kDefaultSlabBytes, /*quarantine_objects=*/2, /*quarantine_bytes=*/128};
    void* a = heap.allocate(64, 8);
    void* b = heap.allocate(64, 8);
    (void)heap.deallocate(a, 64);
    (void)heap.deallocate(b, 64);
    CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{2});
    CUPEL_CHECK_EQ(heap.stats().quarantined_bytes, std::size_t{128});
}

CUPEL_TEST(heap, slab_quarantine_defaults_match_draft) {
    // §21.3 的默认值本身也要钉住：256 个对象 / 4 MiB（取大者）。
    CUPEL_CHECK_EQ(rt::kDefaultQuarantineObjects, std::size_t{256});
    CUPEL_CHECK_EQ(rt::kDefaultQuarantineBytes, std::size_t{4 * 1024 * 1024});
}

CUPEL_TEST(heap, slab_quarantine_env_overrides_byte_budget) {
    // §21.3：`CUPEL_QUARANTINE_MB` 可调；非法值回落默认。
    std::string saved;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读；/WX 预设下必须显式豁免（同 driver/heap 的既有写法）
#endif
    if (const char* old = std::getenv("CUPEL_QUARANTINE_MB"); old != nullptr) saved = old;
#ifdef _MSC_VER
#pragma warning(pop)
#endif

    set_env("CUPEL_QUARANTINE_MB", "1");
    CUPEL_CHECK_EQ(rt::quarantine_bytes_from_env(), std::size_t{1} * 1024 * 1024);
    set_env("CUPEL_QUARANTINE_MB", "64");
    CUPEL_CHECK_EQ(rt::quarantine_bytes_from_env(), std::size_t{64} * 1024 * 1024);
    set_env("CUPEL_QUARANTINE_MB", "");
    CUPEL_CHECK_EQ(rt::quarantine_bytes_from_env(), rt::kDefaultQuarantineBytes);
    set_env("CUPEL_QUARANTINE_MB", "not-a-number");
    CUPEL_CHECK_EQ(rt::quarantine_bytes_from_env(), rt::kDefaultQuarantineBytes);

    // 默认构造必须真的采用 env 预算：env=0 时第 257 个对象入队即挤掉最旧的一个
    // （对象上限 256 未超，只有字节预算 0 被超 → 两个都超才淘汰的「取大者」仍成立）。
    set_env("CUPEL_QUARANTINE_MB", "0");
    {
        rt::Heap heap{};
        std::vector<void*> ptrs;
        for (int i = 0; i < 257; ++i) ptrs.push_back(heap.allocate(32, 8));
        for (auto* p : ptrs) (void)heap.deallocate(p, 32);
        CUPEL_CHECK_EQ(heap.stats().quarantined_objects, std::size_t{256});
    }

    set_env("CUPEL_QUARANTINE_MB", saved.c_str());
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
