// cupel.rt:memory —— 线性内存（wasm 64 KiB 页语义，§3.4/§4.3）。
//
// 为什么单独成域：这是"offset 越界"唯一可能发生的地址空间（§21.6 称之为本项目最大的盲区）。
// 所有指令级访存都必须经这里做一次边界判定，而不是直接索引 vector。
//
// ASan 可见性：线性内存同样是"一次巨大 malloc"，越界读写在 ASan 眼里完全合法。
// 因此额外分配一页 slack 并把 slack 毒化：越界偏移在"越过末尾 64 KiB 以内"这个最常见区间
// （off-by-one / off-by-a-few / 忘减 1）会被立刻抓到，而不是静默读到别人的数据。
export module cupel.rt:memory;

import std;
import cupel.core;

export namespace cupel::rt {

/// wasm 页大小（规范固定 64 KiB）。
inline constexpr std::size_t kPageSize = 64 * 1024;

/// wasm32 内存上限 65536 页 = 4 GiB（§4.3：与 4 字节指针一致）。
inline constexpr std::uint32_t kMaxPages = 65536;

/// 末尾警戒页：刻意多分配一页并毒化，用于抓"越过末尾一点点"的越界（§21.6）。
inline constexpr std::size_t kGuardBytes = kPageSize;

/// 线性内存。单线程访问；多线程需要 shared 标志 + 原子指令（§6.4）。
class LinearMemory {
public:
    LinearMemory() = default;

    explicit LinearMemory(std::uint32_t initial_pages, std::uint32_t max_pages = kMaxPages)
        : pages_(initial_pages > max_pages ? max_pages : initial_pages),
          max_pages_(max_pages > kMaxPages ? kMaxPages : max_pages) {
        reserve(pages_);
    }

    LinearMemory(const LinearMemory&) = delete;
    auto operator=(const LinearMemory&) -> LinearMemory& = delete;

    LinearMemory(LinearMemory&& other) noexcept { swap(other); }
    auto operator=(LinearMemory&& other) noexcept -> LinearMemory& {
        if (this != &other) {
            release();
            swap(other);
        }
        return *this;
    }

    ~LinearMemory() { release(); }

    [[nodiscard]] auto pages() const noexcept -> std::uint32_t { return pages_; }
    [[nodiscard]] auto max_pages() const noexcept -> std::uint32_t { return max_pages_; }
    [[nodiscard]] auto size_bytes() const noexcept -> std::size_t {
        return static_cast<std::size_t>(pages_) * kPageSize;
    }

    /// 增长 `delta` 页：成功返回**增长前的页数**，失败返回 -1（规范 memory.grow 语义）。
    [[nodiscard]] auto grow(std::uint32_t delta) -> std::int32_t {
        const auto old = pages_;
        const std::uint64_t want = static_cast<std::uint64_t>(old) + delta;
        if (want > max_pages_) return -1;
        if (delta == 0) return static_cast<std::int32_t>(old);
        reserve(static_cast<std::uint32_t>(want));
        return static_cast<std::int32_t>(old);
    }

    /// 访存边界判定：先比地址再比长度，**不做** `addr + n` 这种可能回绕的加法（§21.6）。
    [[nodiscard]] auto in_bounds(std::uint64_t addr, std::uint32_t n) const noexcept -> bool {
        const auto size = static_cast<std::uint64_t>(size_bytes());
        if (addr > size) return false;
        return n <= size - addr;
    }

    [[nodiscard]] auto bytes() noexcept -> std::span<std::uint8_t> {
        return {raw_, size_bytes()};
    }
    [[nodiscard]] auto bytes() const noexcept -> std::span<const std::uint8_t> {
        return {raw_, size_bytes()};
    }

    /// 小端读 n 字节（n ∈ {1,2,4,8}）；调用方必须先 in_bounds。
    [[nodiscard]] auto read(std::uint64_t addr, std::uint32_t n) const noexcept -> std::uint64_t {
        std::uint64_t v = 0;
        for (std::uint32_t i = 0; i < n; ++i) {
            v |= static_cast<std::uint64_t>(raw_[addr + i]) << (8 * i);
        }
        return v;
    }

    /// 小端写 n 字节；调用方必须先 in_bounds。
    void write(std::uint64_t addr, std::uint32_t n, std::uint64_t v) noexcept {
        for (std::uint32_t i = 0; i < n; ++i) {
            raw_[addr + i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xFF);
        }
    }

    void write_bytes(std::uint64_t addr, std::span<const std::uint8_t> src) noexcept {
        for (std::size_t i = 0; i < src.size(); ++i) raw_[addr + i] = src[i];
    }

    /// 清零但保留容量（reset / 实例化前复用）。
    void clear() noexcept {
        if (raw_ != nullptr) std::memset(raw_, 0, size_bytes());
    }

private:
    void swap(LinearMemory& other) noexcept {
        std::swap(raw_, other.raw_);
        std::swap(capacity_, other.capacity_);
        std::swap(pages_, other.pages_);
        std::swap(max_pages_, other.max_pages_);
    }

    /// 保证容量 ≥ pages*64KiB + 警戒页；新内存整体毒化后只解锁有效页。
    void reserve(std::uint32_t pages) {
        const std::size_t want = static_cast<std::size_t>(pages) * kPageSize + kGuardBytes;
        if (want > capacity_) {
            auto* fresh = static_cast<std::uint8_t*>(std::malloc(want));
            if (fresh == nullptr) throw std::bad_alloc();
            std::memset(fresh, 0, want);
            if (raw_ != nullptr) {
                std::memcpy(fresh, raw_, size_bytes());
                san::poison(raw_, capacity_);
                std::free(raw_);
            }
            raw_ = fresh;
            capacity_ = want;
        }
        pages_ = pages;
        // 有效页解锁、警戒页毒化：越界偏移（末尾 64 KiB 内）立刻可见
        san::unpoison(raw_, size_bytes());
        san::poison(raw_ + size_bytes(), kGuardBytes);
    }

    void release() noexcept {
        if (raw_ == nullptr) return;
        san::poison(raw_, capacity_);
        std::free(raw_);
        raw_ = nullptr;
        capacity_ = 0;
        pages_ = 0;
    }

    std::uint8_t* raw_{nullptr};
    std::size_t capacity_{0};   ///< raw_ 的实际字节数（含警戒页）
    std::uint32_t pages_{0};
    std::uint32_t max_pages_{kMaxPages};
};

}  // namespace cupel::rt
