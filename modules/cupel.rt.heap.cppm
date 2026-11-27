// cupel.rt:heap —— 对象堆：64 KiB Slab 分段 bump 分配 + poison 协议（§4.1 / §21.2 / §21.3）。
//
// 为什么不是 malloc/free 的包装：
//   1. 脚本对象必须能拿到"4 字节句柄 + 8 字节对象头"的连续布局（§4.2/§4.3）；
//   2. 清除阶段按 Slab/区间整块回收，天然适合并发（§5.1）；
//   3. 对象生存期由 GC 决定，不走 RAII，因此不能依赖 delete。
//
// ASan 可见性（§21.1：这是本模块存在的第二理由）：
//   slab 在 ASan 眼里是"一次巨大 malloc，内部从不 free"，因此所有对象内越界与 UAF 都会静默。
//   这里用四条措施把边界重新告知 ASan：
//     ① 分配时 unpoison 对象体、poison 前后红区与对齐填充；
//     ② 回收时**第一步**就 poison 对象体（§21.2 规则 3：延迟毒化等于给 bug 存活窗口）；
//     ③ 自建 quarantine（§21.3）：被回收的地址在队列溢出前绝不重用；
//     ④ 红区里写魔数并盖"已回收"戳，于是越界写与重复回收在没有 ASan 的构建里也能被抓到。
//
// bump 何时能回退（F-1 的正确解法）：
//   bump 只能回退到"最后一个仍未释放的块"之后。块有三种状态：live / quarantined / free，
//   只有从栈顶开始连续为 free 的块才能被弹出并回退 bump；quarantined 与 live 都会挡住回退。
//   这就是为什么需要 blocks_ 这张分配顺序表，而不是 §21.2 伪代码里那个过于乐观的
//   `if (p == bump.top()) rewind()`——那个写法在 quarantine 存在时会把仍活着的对象覆盖掉。
export module cupel.rt:heap;

import std;
import cupel.core;
import :object;

export namespace cupel::rt {

/// Slab 默认尺寸（§4.1：64 KiB）。
inline constexpr std::size_t kDefaultSlabBytes = 64 * 1024;

/// 对象前后红区宽度（§21.2 第 ② 条：抓"对象内溢出"）。
/// 非 ASan 构建也保留：红区里写的是魔数，越界写会破坏魔数，回收时比对即可发现。
inline constexpr std::size_t kRedzoneBytes = 16;

/// quarantine 默认预算（§21.3：256 个对象 / 4 MiB，**取大者**）。
/// 「取大者」的判据是**两个上限都超过**才淘汰：小对象由 4 MiB 兜底（可滞留远多于 256 个），
/// 大对象由 256 个兜底（可滞留远多于 4 MiB）。任一条未超就继续推迟复用。
inline constexpr std::size_t kDefaultQuarantineObjects = 256;
inline constexpr std::size_t kDefaultQuarantineBytes = 4 * 1024 * 1024;

/// `CUPEL_QUARANTINE_MB` 覆盖字节预算（§21.3：可调；asan-strict 预设拉到 64 MiB）。
/// 未设置 / 空串 / 非纯数字 → 默认 4 MiB；0 是合法值（等价于立即淘汰，用于复用路径测试）。
[[nodiscard]] inline auto quarantine_bytes_from_env() noexcept -> std::size_t {
    constexpr std::uint64_t kMiB = 1024ull * 1024ull;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读环境变量、不写缓冲；/WX 下必须显式豁免（同 driver 的既有写法）
#endif
    const char* raw = std::getenv("CUPEL_QUARANTINE_MB");
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    if (raw == nullptr || *raw == '\0') return kDefaultQuarantineBytes;
    std::uint64_t mb = 0;
    for (const char* p = raw; *p != '\0'; ++p) {
        if (*p < '0' || *p > '9') return kDefaultQuarantineBytes;  // 非法 → 默认
        if (mb > (std::numeric_limits<std::uint64_t>::max() - 9ull) / 10ull) {
            return std::numeric_limits<std::size_t>::max();
        }
        mb = mb * 10ull + static_cast<std::uint64_t>(*p - '0');
    }
    if (mb > static_cast<std::uint64_t>(std::numeric_limits<std::size_t>::max() / kMiB)) {
        return std::numeric_limits<std::size_t>::max();
    }
    return static_cast<std::size_t>(mb * kMiB);
}

/// 堆统计（GC 触发门槛「上次存活 × GOGC」与 STW 报告都读这里，§5.2）。
struct HeapStats {
    std::size_t slabs{};                ///< 当前 slab 数
    std::size_t slab_bytes{};           ///< slab 总容量
    std::size_t bump_bytes{};           ///< bump 指针已推进的字节（含红区与填充）
    std::size_t live_bytes{};           ///< 用户可见的存活对象体字节
    std::size_t peak_live_bytes{};      ///< 存活字节峰值
    std::size_t allocations{};          ///< 累计分配次数
    std::size_t deallocations{};        ///< 累计回收次数
    std::size_t lifo_rewinds{};         ///< bump 真正回退过多少次（栈顶块被弹栈的次数）
    std::size_t reclaimable_bytes{};    ///< 已彻底释放的字节（非栈顶块要等 reset，见 §21.3 的 LIFO 限制）
    std::size_t quarantined_objects{};  ///< 当前 quarantine 内对象数
    std::size_t quarantined_bytes{};    ///< 当前 quarantine 内字节
};

/// 红区被破坏时的报告（§21.10 第 12 条：双重释放/越界必须被挡住）。
struct RedzoneViolation {
    void* payload{};     ///< 对象体首地址
    std::size_t size{};  ///< 调用方声明的对象体大小
    bool front{};        ///< 前红区（下溢，或重复回收）还是后红区（上溢）
};

/// 对象堆。单线程使用（多线程分配走 TLAB，见 §6.7；TLAB 属于 sched 域）。
class Heap {
public:
    explicit Heap(std::size_t slab_bytes = kDefaultSlabBytes,
                  std::size_t quarantine_objects = kDefaultQuarantineObjects,
                  std::size_t quarantine_bytes = quarantine_bytes_from_env())
        : slab_bytes_(slab_bytes < 1024 ? 1024 : slab_bytes),
          quarantine_objects_(quarantine_objects),
          quarantine_bytes_(quarantine_bytes) {
        push_slab(slab_bytes_);
    }

    Heap(const Heap&) = delete;
    auto operator=(const Heap&) -> Heap& = delete;

    ~Heap() {
        for (auto& s : slabs_) std::free(s.raw);
    }

    /// 分配 `size` 字节、按 `align` 对齐的对象体存储。
    /// 返回的指针指向**对象体**首址。本类**不预留 §4.2 的对象头**：对象头由 GC 分配路径
    /// (`interp::gc_alloc`：`host_alloc(size + abi::kGcHeaderBytes)`、载荷 = 基址 + 16B)
    /// 在线性内存里预留；这里的前 16B 是**红区**，不是对象头，`rt::header_of()` 不能用于
    /// `Heap::make` 返回的指针（那会写进红区并触发越界检测）。
    [[nodiscard]] auto allocate(std::size_t size, std::size_t align = alignof(std::max_align_t))
        -> void* {
        if (size == 0) size = 1;
        if (align < 1) align = 1;

        if (!fits(size, align)) {
            // 单个对象就超过当前 slab：按需开更大的 slab
            const std::size_t want = kRedzoneBytes + size + kRedzoneBytes + align + kRedzoneBytes;
            push_slab(want > slab_bytes_ ? want : slab_bytes_);
        }

        auto& s = slabs_.back();
        auto* base = s.raw + s.used;
        auto* obj = reinterpret_cast<std::byte*>(
            align_up(reinterpret_cast<std::uintptr_t>(base) + kRedzoneBytes, align));
        const std::size_t pad = static_cast<std::size_t>(obj - base) - kRedzoneBytes;
        const std::size_t span = static_cast<std::size_t>(obj - base) + size + kRedzoneBytes;

        // ① 先让 [base, base+span) 全部可寻址（上一轮可能留了 poisoned 尾部）
        san::unpoison(base, span);
        // ② 写对齐填充与红区魔数（此时都还没毒化，不会误报）
        if (pad != 0) std::memset(base, kPadByteInt, pad);
        std::memset(obj - kRedzoneBytes, kRedzoneByteInt, kRedzoneBytes);
        std::memset(obj + size, kRedzoneByteInt, kRedzoneBytes);
        // ③ 毒化填充与红区：越界写立刻被 ASan 抓到（非 ASan 构建由魔数比对兜底）
        if (pad != 0) san::poison(base, pad);
        san::poison(obj - kRedzoneBytes, kRedzoneBytes);
        san::poison(obj + size, kRedzoneBytes);

        s.used += span;
        const auto abs_offset = s.base_offset + static_cast<std::uint64_t>(obj - s.raw);
        blocks_.push_back(Block{abs_offset, size, State::live});
        block_index_.emplace(abs_offset, blocks_.size() - 1);

        stats_.allocations += 1;
        stats_.live_bytes += size;
        if (stats_.live_bytes > stats_.peak_live_bytes) stats_.peak_live_bytes = stats_.live_bytes;
        refresh_stats();
        return obj;
    }

    /// 回收：先校验红区、盖"已回收"戳，再**立刻**毒化对象体；非 ASan 构建额外把对象体
    /// 填成 `kFreedByteInt`（那里的毒化是空操作，靠确定字节暴露残留引用），最后进 quarantine。
    /// 返回非空表示红区已被破坏（越界写/重复回收被抓到）。
    auto deallocate(void* p, std::size_t size) noexcept -> std::optional<RedzoneViolation> {
        if (p == nullptr) return std::nullopt;
        auto* obj = static_cast<std::byte*>(p);
        if (auto v = check_redzone(obj, size)) return v;
        const auto* owner = slab_of_extent(obj);
        if (owner == nullptr) return std::nullopt;  // 不是本堆的指针

        // §21.2 规则 3：毒化必须是生命周期终点后的第一个动作。
        mark_freed(obj);
        san::poison(obj, size);
        // 无 ASan 的构建里 poison 是 no-op：补写"已回收"魔数 0xFF，让残留引用读到确定值，
        // 而不是上一位租客的脏数据。ASan 构建不写——毒化后再写对象体本身会被判成 UAF。
        if constexpr (!san::kEnabled) {
            std::memset(obj, kFreedByteInt, size);
        }

        stats_.deallocations += 1;
        stats_.live_bytes = stats_.live_bytes > size ? stats_.live_bytes - size : 0;

        // 句柄空间偏移 = 所属 slab 的基址 + slab 内偏移；不能用 `obj - slabs_.front().raw`
        // （多个 slab 是各自 malloc 的，地址差不等于逻辑偏移，跨 slab 对象会查不到块）。
        const auto abs_offset =
            owner->base_offset + static_cast<std::uint64_t>(obj - owner->raw);
        const auto it = block_index_.find(abs_offset);
        if (it == block_index_.end()) return std::nullopt;  // 未登记块：只毒化，不记账

        blocks_[it->second].state = State::quarantined;
        // §21.3：进 quarantine，期间既不重用也不回退 bump；淘汰后才由 apply_top_rewind 回收
        push_quarantine(it->second, size);
        apply_top_rewind();
        return std::nullopt;
    }

    /// 一次性回收全部内存（v0.1 的"泄漏式 arena"语义，§13）。
    void reset() noexcept {
        while (slabs_.size() > 1) {
            auto& s = slabs_.back();
            san::poison(s.raw, s.used);  // 释放前毒化：残留引用任何访问都必崩
            std::free(s.raw);
            slabs_.pop_back();
        }
        auto& only = slabs_.back();
        san::poison(only.raw, only.used);
        only.used = 0;
        blocks_.clear();
        block_index_.clear();
        quarantine_.clear();
        stats_.live_bytes = 0;
        stats_.quarantined_objects = 0;
        stats_.quarantined_bytes = 0;
        stats_.slabs = slabs_.size();
        refresh_stats();
    }

    /// 指针是否落在本堆已分配过的区间内（GC 判根、互操作句柄校验都要用）。
    [[nodiscard]] auto contains(const void* p) const noexcept -> bool {
        return slab_of_used(static_cast<const std::byte*>(p)) != nullptr;
    }

    /// 4 字节堆内偏移句柄（§4.3）。超出 4 GiB 或不在堆内 → kInvalidHandle。
    [[nodiscard]] auto to_handle(const void* p) const noexcept -> std::uint32_t {
        const auto* b = static_cast<const std::byte*>(p);
        if (slab_of_used(b) == nullptr) return kInvalidHandle;
        const auto off = static_cast<std::uint64_t>(b - slabs_.front().raw);
        if (off >= kInvalidHandle) return kInvalidHandle;
        return static_cast<std::uint32_t>(off);
    }

    [[nodiscard]] auto from_handle(std::uint32_t h) const noexcept -> void* {
        if (h == kInvalidHandle) return nullptr;
        auto* b = slabs_.front().raw + h;
        return contains(b) ? static_cast<void*>(b) : nullptr;
    }

    [[nodiscard]] auto stats() const noexcept -> const HeapStats& { return stats_; }
    [[nodiscard]] auto slab_count() const noexcept -> std::size_t { return slabs_.size(); }

    /// §21.4 的建对象契约：分配 → 断言未毒化 → 逐位归零 → start_lifetime_as → 赋值。
    template <class T, class... Args>
        requires(std::is_aggregate_v<T> || std::is_trivially_copyable_v<T>)
    auto make(Args&&... args) -> T* {
        void* raw = allocate(sizeof(T), alignof(T));
        // 契约一：构造前区域必须 unpoisoned，否则首次访问会误报（§21.4）
        if (san::is_poisoned(raw)) std::abort();
        // 契约二：start_lifetime_as 不写字节，必须先归零，否则读到上一位租客的脏数据
        std::memset(raw, 0, sizeof(T));
        T* obj = std::start_lifetime_as<T>(raw);
        if constexpr (sizeof...(Args) > 0) {
            *obj = T{std::forward<Args>(args)...};
        }
        return obj;
    }

private:
    enum class State : std::uint8_t { live, quarantined, free };

    struct Slab {
        std::byte* raw{};
        std::size_t cap{};
        std::size_t used{};
        std::uint64_t base_offset{};  ///< 该 slab 在堆地址空间（句柄空间）中的起始偏移
    };

    /// 分配顺序表：offset 单调递增，deallocate 用 map 索引，栈顶回收用 back()。
    struct Block {
        std::uint64_t offset{};  ///< 对象体在堆地址空间中的绝对偏移
        std::size_t size{};
        State state{State::live};
    };

    /// quarantine 队列项：指向 blocks_ 的下标（淘汰时把块标成 free）。
    struct QuarantineEntry {
        std::size_t index{};
        std::size_t size{};
    };

    static constexpr unsigned char kRedzoneByteInt = 0xFD;  ///< 红区魔数（对齐 ASan 的 0xFD 系）
    static constexpr unsigned char kPadByteInt = 0xFC;      ///< 对齐填充魔数
    static constexpr unsigned char kFreedByteInt = 0xFF;    ///< "已回收"戳，用于抓重复回收

    [[nodiscard]] static constexpr auto align_up(std::uintptr_t addr, std::size_t align) noexcept
        -> std::uintptr_t {
        return (addr + (align - 1)) & ~static_cast<std::uintptr_t>(align - 1);
    }

    /// 当前 slab 尾部是否还放得下一个 size/align 的对象。
    [[nodiscard]] auto fits(std::size_t size, std::size_t align) const noexcept -> bool {
        const auto& s = slabs_.back();
        const std::uintptr_t base = reinterpret_cast<std::uintptr_t>(s.raw + s.used);
        const std::uintptr_t obj = align_up(base + kRedzoneBytes, align);
        const std::size_t span = static_cast<std::size_t>(obj - base) + size + kRedzoneBytes;
        return s.used + span <= s.cap;
    }

    /// 按"已使用区间"判定（句柄合法性的口径）。
    [[nodiscard]] auto slab_of_used(const std::byte* p) const noexcept -> const Slab* {
        for (const auto& s : slabs_) {
            if (p >= s.raw && p < s.raw + s.used) return &s;
        }
        return nullptr;
    }

    /// 按"整块容量"判定（回收时的口径：对象可能落在刚被回退的区域之外）。
    [[nodiscard]] auto slab_of_extent(const std::byte* p) const noexcept -> const Slab* {
        for (const auto& s : slabs_) {
            if (p >= s.raw && p < s.raw + s.cap) return &s;
        }
        return nullptr;
    }

    void push_slab(std::size_t cap) {
        auto* raw = static_cast<std::byte*>(std::malloc(cap));
        if (raw == nullptr) throw std::bad_alloc();
        // 新 slab 整块毒化：任何未分配区域的访问都立刻可见
        san::poison(raw, cap);
        std::uint64_t base_offset = 0;
        if (!slabs_.empty()) {
            const auto& prev = slabs_.back();
            base_offset = prev.base_offset + prev.cap;
        }
        slabs_.push_back(Slab{raw, cap, 0, base_offset});
        stats_.slabs = slabs_.size();
        stats_.slab_bytes += cap;
    }

    /// 前红区盖"已回收"戳（§21.10 第 12 条）。
    /// 没有这一步，bump 回退后原地址上的红区魔数仍然完好，重复回收会被当成正常回收。
    void mark_freed(std::byte* obj) noexcept {
        auto* zone = obj - kRedzoneBytes;
        san::unpoison(zone, kRedzoneBytes);
        std::memset(zone, kFreedByteInt, kRedzoneBytes);
        san::poison(zone, kRedzoneBytes);
    }

    [[nodiscard]] auto check_redzone(std::byte* obj, std::size_t size) noexcept
        -> std::optional<RedzoneViolation> {
        const auto damaged = [](std::byte* zone) {
            // 读之前必须解除毒化，否则 ASan 会把"我们自己的校验读"报成越界
            san::unpoison(zone, kRedzoneBytes);
            bool bad = false;
            for (std::size_t i = 0; i < kRedzoneBytes; ++i) {
                if (static_cast<unsigned char>(zone[i]) != kRedzoneByteInt) {
                    bad = true;
                    break;
                }
            }
            san::poison(zone, kRedzoneBytes);
            return bad;
        };
        if (damaged(obj - kRedzoneBytes)) return RedzoneViolation{obj, size, true};
        if (damaged(obj + size)) return RedzoneViolation{obj, size, false};
        return std::nullopt;
    }

    void push_quarantine(std::size_t index, std::size_t size) {
        quarantine_.push_back(QuarantineEntry{index, size});
        stats_.quarantined_objects += 1;
        stats_.quarantined_bytes += size;
        // §21.3「默认 256 个对象 / 4 MiB，取大者」：两个预算**都**超过才淘汰最旧的。
        // 只超一个说明另一个预算还容得下（小对象靠 4 MiB、大对象靠 256 个封顶）。
        while (!quarantine_.empty() && stats_.quarantined_objects > quarantine_objects_ &&
               stats_.quarantined_bytes > quarantine_bytes_) {
            const auto oldest = quarantine_.front();
            quarantine_.pop_front();
            blocks_[oldest.index].state = State::free;
            stats_.quarantined_bytes -= oldest.size;
            stats_.quarantined_objects -= 1;
        }
    }

    /// 栈顶回收：只要最顶上的块已经 free，就弹掉它并把 bump 收回其前红区之前。
    /// live / quarantined 的块都会挡住回退 —— 这是 F-1 的关键约束。
    void apply_top_rewind() noexcept {
        for (;;) {
            if (blocks_.empty()) break;
            const auto& top = blocks_.back();
            if (top.state != State::free) break;
            auto& s = slabs_.back();
            if (top.offset < s.base_offset) break;  // 属于更早的 slab：不在本 slab 回退
            const std::uint64_t new_used = top.offset - s.base_offset - kRedzoneBytes;
            if (new_used >= s.used) break;
            s.used = static_cast<std::size_t>(new_used);
            block_index_.erase(top.offset);
            blocks_.pop_back();
            stats_.lifo_rewinds += 1;
        }
        refresh_stats();
    }

    void refresh_stats() noexcept {
        std::uint64_t bump = 0;
        for (const auto& s : slabs_) bump += s.used;
        stats_.bump_bytes = static_cast<std::size_t>(bump);
        std::size_t free_bytes = 0;
        for (const auto& b : blocks_) {
            if (b.state == State::free) free_bytes += b.size;
        }
        stats_.reclaimable_bytes = free_bytes;
    }

    std::size_t slab_bytes_{};
    std::size_t quarantine_objects_{};
    std::size_t quarantine_bytes_{};
    std::vector<Slab> slabs_{};
    std::vector<Block> blocks_{};
    std::unordered_map<std::uint64_t, std::size_t> block_index_{};
    std::deque<QuarantineEntry> quarantine_{};
    HeapStats stats_{};
};

}  // namespace cupel::rt
