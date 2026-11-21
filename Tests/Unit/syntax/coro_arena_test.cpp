// 协程前端基础设施：分段 arena / 对称转移 Task / Generator（§2.4.6-B、§21.5）。
// :coro 通过 cupel.syntax 伞模块可达（理由见 modules/cupel.syntax.cppm 与 docs/deviations.md）。
import std;
import cupel.core;
import cupel.syntax;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace coro = cupel::syntax::coro;
using coro::Arena;
using coro::ArenaScope;

namespace {

coro::Task<int> add_task(int a, int b) { co_return a + b; }

coro::Task<int> nested_task(int a) {
    const auto inner = co_await add_task(a, 1);   // 对称转移：下行不增长原生栈
    const auto inner2 = co_await add_task(inner, 1);
    co_return inner2;
}

coro::Generator<int> count_up(int n) {
    for (int i = 0; i < n; ++i) co_yield i;
}

/// 深链：10k 层 co_await，验证"零原生栈增长"（§2.4.6-B-2）。
coro::Task<int> chain(int depth) {
    if (depth == 0) co_return 0;
    co_return 1 + co_await chain(depth - 1);
}

}  // namespace

// ——————————————————————————————————————————————————————————————
// Arena
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(coro_arena, allocate_is_aligned_and_unpoisoned) {
    Arena arena{64 * 1024};
    void* p = arena.allocate(64, 16);
    CUPEL_CHECK_EQ(reinterpret_cast<std::uintptr_t>(p) % 16, std::uintptr_t{0});
    CUPEL_CHECK(!san::is_poisoned(p));  // 分配后必须解锁，否则首次写入即误报（§21.2 规则 1）
    CUPEL_CHECK(arena.bytes_used() >= 64);
}

CUPEL_TEST(coro_arena, lifo_deallocate_rewinds_pointer) {
    Arena arena{64 * 1024};
    void* a = arena.allocate(128, 16);
    const auto used_after_a = arena.bytes_used();
    void* b = arena.allocate(128, 16);
    CUPEL_CHECK(arena.bytes_used() > used_after_a);

    arena.deallocate(b, 128);
    CUPEL_CHECK_EQ(arena.bytes_used(), used_after_a);
    CUPEL_CHECK_EQ(arena.graveyard_bytes(), std::size_t{0});
    (void)a;
}

CUPEL_TEST(coro_arena, non_lifo_deallocate_is_accounted_not_leaked_silently) {
    Arena arena{64 * 1024};
    void* a = arena.allocate(128, 16);
    (void)arena.allocate(128, 16);
    const auto used_before = arena.bytes_used();

    arena.deallocate(a, 128);  // 非栈顶：不能回退指针
    CUPEL_CHECK_EQ(arena.bytes_used(), used_before);
    CUPEL_CHECK(arena.graveyard_bytes() > 0);  // F-1：原型静默泄漏，这里必须记账
}

CUPEL_TEST(coro_arena, grows_chunks_when_single_request_exceeds_chunk) {
    Arena arena{1024};
    CUPEL_CHECK_EQ(arena.chunk_count(), std::size_t{1});
    void* big = arena.allocate(8 * 1024, 16);
    CUPEL_CHECK(arena.chunk_count() >= 2);
    CUPEL_CHECK(!san::is_poisoned(big));
}

CUPEL_TEST(coro_arena, reset_returns_to_single_chunk) {
    Arena arena{1024};
    (void)arena.allocate(4 * 1024, 16);
    CUPEL_CHECK(arena.chunk_count() >= 2);
    arena.reset();
    CUPEL_CHECK_EQ(arena.chunk_count(), std::size_t{1});
    CUPEL_CHECK_EQ(arena.bytes_used(), std::size_t{0});
    CUPEL_CHECK_EQ(arena.graveyard_bytes(), std::size_t{0});
}

CUPEL_TEST(coro_arena, peak_tracks_high_water_mark) {
    Arena arena{64 * 1024};
    (void)arena.allocate(1000, 16);
    const auto peak = arena.bytes_peak();
    CUPEL_CHECK(peak >= 1000);
    arena.reset();
    CUPEL_CHECK_EQ(arena.bytes_peak(), peak);  // 峰值不因 reset 回退
}

// ——————————————————————————————————————————————————————————————
// 对称转移 Task / Generator
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(coro_task, simple_task_returns_value) {
    auto t = add_task(20, 22);
    CUPEL_CHECK_EQ(t.run(), 42);
}

CUPEL_TEST(coro_task, nested_await_chains_symmetric_transfer) {
    auto t = nested_task(40);
    CUPEL_CHECK_EQ(t.run(), 42);
}

CUPEL_TEST(coro_task, generator_yields_in_order) {
    auto g = count_up(3);
    std::vector<int> got;
    while (auto v = g.next()) got.push_back(*v);
    CUPEL_CHECK_EQ(got.size(), std::size_t{3});
    if (got.size() == 3) {
        CUPEL_CHECK_EQ(got[0], 0);
        CUPEL_CHECK_EQ(got[1], 1);
        CUPEL_CHECK_EQ(got[2], 2);
    }
}

CUPEL_TEST(coro_task, two_thousand_deep_chain_does_not_overflow_native_stack) {
    // 若 await_suspend 不是"直接返回被调协程 handle"，这里会以 2k 层原生栈递归崩掉。
    auto t = chain(2'000);
    CUPEL_CHECK_EQ(t.run(), 2'000);
}

// ——————————————————————————————————————————————————————————————
// 当前 arena 的绑定（§2.4.6-B-4）
// ——————————————————————————————————————————————————————————————

CUPEL_TEST(coro_arena, arena_scope_binds_current_arena) {
    Arena first{16 * 1024};
    CUPEL_CHECK_NE(&coro::detail::current_arena(), &first);  // 作用域外不是它
    {
        ArenaScope scope{first};
        CUPEL_CHECK_EQ(&coro::detail::current_arena(), &first);
    }
    CUPEL_CHECK_NE(&coro::detail::current_arena(), &first);  // 退出后恢复
}

CUPEL_TEST(coro_arena, arena_scope_is_nestable) {
    Arena first{16 * 1024};
    Arena second{16 * 1024};
    {
        ArenaScope outer{first};
        CUPEL_CHECK_EQ(&coro::detail::current_arena(), &first);
        {
            ArenaScope inner{second};
            CUPEL_CHECK_EQ(&coro::detail::current_arena(), &second);
        }
        CUPEL_CHECK_EQ(&coro::detail::current_arena(), &first);  // 内层退出恢复外层
    }
}

CUPEL_TEST(coro_arena, fallback_arena_is_stable_outside_any_scope) {
    // 没有任何 ParseContext 时（例如单测直接调用产生式）必须有一个稳定的兜底 arena
    auto& a = coro::detail::current_arena();
    auto& b = coro::detail::current_arena();
    CUPEL_CHECK_EQ(&a, &b);
}
