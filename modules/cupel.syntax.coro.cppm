// cupel.syntax:coro —— 前端协程基础设施：Arena / Task<T> / Generator<T>。
// 设计依据：draft §2.4.6-B（三件基础设施）与 §2.4.6-F（相对原型 CoroExpr 的 5 处修正）。
// 本分区对外不导出（伞模块不含它），只服务 :lex 与 :parser。
export module cupel.syntax:coro;

import std;
import cupel.core;

export namespace cupel::syntax::coro {

/// 分段 arena：256 KiB 自适应 chunk（F-3：原型固定 16 MiB 过粗）。
/// - LIFO 归还走快路径（指针回退 O(1)）
/// - 非 LIFO 归还记入 chunk 的 graveyard 账，chunk 弹栈时统一释放（F-1：原型静默泄漏）
/// - reset() 一次性归还全部 chunk
class Arena {
public:
    explicit Arena(std::size_t chunk_size = 256 * 1024) : chunk_size_(chunk_size) {
        push_chunk(chunk_size_);
    }

    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    ~Arena() {
        for (auto& c : chunks_) std::free(c.raw);
    }

    /// 分配 n 字节，按 align 对齐（align 必须为 2 的幂）。
    [[nodiscard]] auto allocate(std::size_t n, std::size_t align = 16) -> void* {
        if (n == 0) n = 1;
        if (align == 0) align = 16;
        auto& c = chunks_.back();
        const std::size_t addr = reinterpret_cast<std::size_t>(c.base) + c.used;
        const std::size_t aligned = (addr + (align - 1)) & ~(align - 1);
        const std::size_t pad = aligned - addr;
        if (c.used + pad + n <= c.cap) {
            c.used += pad;
            void* p = c.base + c.used;
            c.used += n;
            used_ += pad + n;
            if (used_ > peak_) peak_ = used_;
            san::unpoison(p, n);
            return p;
        }
        // 当前 chunk 放不下：开新 chunk（大小自适应，至少容纳本次请求）
        const std::size_t want = (n + align + 64) > chunk_size_ ? (n + align + 64) : chunk_size_;
        push_chunk(want);
        return allocate(n, align);
    }

    /// 归还：LIFO 快路径回退指针；否则记账到 graveyard（内存留到 chunk 弹栈）。
    void deallocate(void* p, std::size_t n) noexcept {
        if (p == nullptr || n == 0) return;
        auto& c = chunks_.back();
        auto* bytes = static_cast<std::byte*>(p);
        if (bytes + n == c.base + c.used) {
            san::poison(p, n);
            c.used -= n;
            used_ -= n;
            return;
        }
        san::poison(p, n);       // 非 LIFO 也立刻毒化：UAF 必须立即可见（§21.5）
        c.graveyard += n;
        graveyard_ += n;
    }

    /// 释放除首个 chunk 外的全部内存（ParseContext 结束时调用）。
    void reset() noexcept {
        while (chunks_.size() > 1) {
            auto& c = chunks_.back();
            san::poison(c.base, c.used);
            std::free(c.raw);
            chunks_.pop_back();
        }
        auto& first = chunks_.back();
        san::poison(first.base, first.used);
        first.used = 0;
        first.graveyard = 0;
        used_ = 0;
        graveyard_ = 0;
    }

    [[nodiscard]] auto bytes_used() const noexcept -> std::size_t { return used_; }
    [[nodiscard]] auto bytes_peak() const noexcept -> std::size_t { return peak_; }
    [[nodiscard]] auto chunk_count() const noexcept -> std::size_t { return chunks_.size(); }
    [[nodiscard]] auto graveyard_bytes() const noexcept -> std::size_t { return graveyard_; }

private:
    struct Chunk {
        std::byte* raw{};
        std::byte* base{};
        std::size_t cap{};
        std::size_t used{};
        std::size_t graveyard{};
    };

    void push_chunk(std::size_t want) {
        constexpr std::size_t kAlign = 64;
        auto* raw = static_cast<std::byte*>(std::malloc(want + kAlign));
        if (raw == nullptr) throw std::bad_alloc{};
        const std::size_t addr = reinterpret_cast<std::size_t>(raw);
        const std::size_t aligned = (addr + (kAlign - 1)) & ~(kAlign - 1);
        Chunk c{};
        c.raw = raw;
        c.base = reinterpret_cast<std::byte*>(aligned);
        c.cap = want;
        san::poison(c.base, c.cap);   // chunk 原始状态：全部毒化，分配时逐块解锁
        chunks_.push_back(c);
    }

    std::vector<Chunk> chunks_{};
    std::size_t chunk_size_{};
    std::size_t used_{};
    std::size_t peak_{};
    std::size_t graveyard_{};
};

/// 当前活跃 arena（协程帧的 operator new 需要它）。
inline thread_local Arena* t_active_arena = nullptr;

/// RAII：为一段解析过程绑定 arena（可嵌套，恢复上一个）。
class ArenaScope {
public:
    explicit ArenaScope(Arena& a) noexcept : prev_(t_active_arena) { t_active_arena = &a; }
    ArenaScope(const ArenaScope&) = delete;
    ArenaScope& operator=(const ArenaScope&) = delete;
    ~ArenaScope() { t_active_arena = prev_; }

private:
    Arena* prev_;
};

namespace detail {

/// 兜底 arena：协程在没有任何 ParseContext 时被创建（例如单测直接调用产生式）。
[[nodiscard]] inline auto fallback_arena() -> Arena& {
    static Arena a{64 * 1024};
    return a;
}

[[nodiscard]] inline auto current_arena() noexcept -> Arena& {
    return t_active_arena != nullptr ? *t_active_arena : fallback_arena();
}

}  // namespace detail

/// 惰性 Task：下行用对称转移（await_suspend 直接返回被调协程 handle），
/// 上行在 final_suspend 把控制权交回 continuation —— 全程不增长原生栈（§2.4.6-B-2）。
template <class T>
class Task {
public:
    struct promise_type {
        T value{};
        std::coroutine_handle<> cont{};

        auto get_return_object() noexcept -> Task {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        auto initial_suspend() noexcept -> std::suspend_always { return {}; }

        struct FinalAwaiter {
            [[nodiscard]] auto await_ready() const noexcept -> bool { return false; }
            auto await_suspend(std::coroutine_handle<promise_type> h) noexcept
                -> std::coroutine_handle<> {
                auto c = h.promise().cont;
                return c ? c : std::noop_coroutine();
            }
            void await_resume() const noexcept {}
        };
        auto final_suspend() noexcept -> FinalAwaiter { return {}; }

        void return_value(T v) noexcept { value = v; }
        void unhandled_exception() noexcept { std::terminate(); }  // 只兜 OOM/内部断言（F-4）

        static auto operator new(std::size_t n) -> void* {
            return detail::current_arena().allocate(n, 16);
        }
        static void operator delete(void* p, std::size_t n) noexcept {
            detail::current_arena().deallocate(p, n);
        }
    };

    Task() = default;
    explicit Task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
    Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    Task& operator=(Task&& o) noexcept {
        if (this != &o) {
            destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;

    ~Task() { destroy(); }

    /// 供 co_await 使用：把调用者设为 continuation，然后直接跳到被调协程。
    struct Awaiter {
        std::coroutine_handle<promise_type> h;
        [[nodiscard]] auto await_ready() const noexcept -> bool { return false; }
        auto await_suspend(std::coroutine_handle<> caller) noexcept -> std::coroutine_handle<> {
            h.promise().cont = caller;
            return h;
        }
        auto await_resume() noexcept -> T { return std::move(h.promise().value); }
    };

    auto operator co_await() && noexcept -> Awaiter { return Awaiter{h_}; }

    /// 同步驱动到完成（顶层入口用）。协程链在单次 resume 内跑完。
    auto run() -> T {
        if (!h_) return T{};
        h_.resume();
        return std::move(h_.promise().value);
    }

    [[nodiscard]] auto handle() const noexcept -> std::coroutine_handle<promise_type> { return h_; }

private:
    void destroy() noexcept {
        if (h_) {
            h_.destroy();
            h_ = {};
        }
    }

    std::coroutine_handle<promise_type> h_{};
};

/// 词法流的懒产出（§2.4.6-C 流式模式）；帧同样走 arena。
template <class T>
class Generator {
public:
    struct promise_type {
        T value{};
        auto get_return_object() noexcept -> Generator {
            return Generator{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        auto initial_suspend() noexcept -> std::suspend_always { return {}; }
        auto final_suspend() noexcept -> std::suspend_always { return {}; }
        auto yield_value(T v) noexcept -> std::suspend_always {
            value = v;
            return {};
        }
        void return_void() noexcept {}
        void unhandled_exception() noexcept { std::terminate(); }
        static auto operator new(std::size_t n) -> void* {
            return detail::current_arena().allocate(n, 16);
        }
        static void operator delete(void* p, std::size_t n) noexcept {
            detail::current_arena().deallocate(p, n);
        }
    };

    Generator() = default;
    explicit Generator(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
    Generator(Generator&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    Generator& operator=(Generator&& o) noexcept {
        if (this != &o) {
            if (h_) h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    Generator(const Generator&) = delete;
    Generator& operator=(const Generator&) = delete;
    ~Generator() {
        if (h_) h_.destroy();
    }

    [[nodiscard]] auto next() -> std::optional<T> {
        if (!h_ || h_.done()) return std::nullopt;
        h_.resume();
        if (h_.done()) return std::nullopt;
        return h_.promise().value;
    }

private:
    std::coroutine_handle<promise_type> h_{};
};

}  // namespace cupel::syntax::coro
