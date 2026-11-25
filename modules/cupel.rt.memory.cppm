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

/// 扩容时一次性多预留的虚拟容量（64 MiB）：多 worker 并行访存时**不能搬移**已有内存
/// （另一个线程手里的 `bytes()` span 会立刻悬垂），所以扩容必须在容量内完成；
/// 只有超出容量才重新分配，一次留到 64 MiB，把"搬移"压到几乎不发生（§6.7 阶段 A）。
/// 预留区**不预清零**（只清零新暴露的页），因此不增加实际提交/初始化成本。
inline constexpr std::size_t kGrowSlack = 64 * 1024 * 1024;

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
        std::swap(used_, other.used_);
        std::swap(pages_, other.pages_);
        std::swap(max_pages_, other.max_pages_);
    }

    /// 保证容量 ≥ pages*64KiB + 警戒页。**容量内只解锁新页、绝不搬移**：
    /// 多 worker 并行访存时搬移会让另一个线程手里的 `bytes()` span 悬垂（§6.7）。
    /// 只有超出容量才重新分配；预留的容量不预清零（未暴露的页脚本不可见）。
    void reserve(std::uint32_t pages) {
        // `pages_` 在构造函数的初始化列表里就已是新值，所以"旧数据量"用 `used_`。
        const std::size_t old_size = used_;
        const std::size_t want = static_cast<std::size_t>(pages) * kPageSize;
        if (want + kGuardBytes > capacity_) {
            const std::size_t cap = want + kGuardBytes + kGrowSlack;
            auto* fresh = static_cast<std::uint8_t*>(std::malloc(cap));
            if (fresh == nullptr) throw std::bad_alloc();
            if (raw_ != nullptr) {
                std::memcpy(fresh, raw_, old_size);
                san::poison(raw_, capacity_);
                std::free(raw_);
            }
            // 只清零"新暴露的页"，预留区保持未初始化（读取前必先 grow 再清零）。
            std::memset(fresh + old_size, 0, want - old_size);
            raw_ = fresh;
            capacity_ = cap;
        } else if (want > old_size) {
            san::unpoison(raw_ + old_size, want - old_size);
            std::memset(raw_ + old_size, 0, want - old_size);
        }
        pages_ = pages;
        used_ = want;
        // 只毒化**未暴露**的容量，绝不先毒化整块再解锁有效页：
        // 多 worker 并发访存时，那个“先毒化”的窗口会让另一个线程写有效区时
        // 撞上 ASan 的 use-after-poison（2026-11-26 实测 FEAT-F4-GC-001 路径复现）。
        san::unpoison(raw_, size_bytes());
        if (capacity_ > size_bytes()) {
            san::poison(raw_ + size_bytes(), capacity_ - size_bytes());
        }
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
    std::size_t capacity_{0};   ///< raw_ 的实际字节数（含预留与警戒）
    std::size_t used_{0};       ///< 已提交（脚本可见）的字节数
    std::uint32_t pages_{0};
    std::uint32_t max_pages_{kMaxPages};
};

}  // namespace cupel::rt
