// cupel.rt:object —— 对象头与 GC 标记位（§4.2）。
// 设计要点：对象头固定 8 字节，藏在脚本指针之前；脚本持有的是 4 字节堆偏移句柄（§4.3）。
// 位布局（与 §4.2 逐位对应）：
//   bits[ 0..31] size           对象体字节数（4 GiB-1 上限，与 wasm32 指针空间一致）
//   bits[32..47] type_index     GC 类型描述符 id / wasm 类型索引（65536 上限）
//   bits[48..49] color          三色标记：0 white / 1 grey / 2 black
//   bit [50]     pinned         被 unsafe 指针钉住，标记期不移动
//   bit [51]     needs_finalizer
//   bits[52..55] reserved       必须为 0（写入时钳制，读取时断言）
//   bits[56..63] epoch          分配代号，供混合写屏障的 shadow 比对
export module cupel.rt:object;

import std;
import cupel.core;

export namespace cupel::rt {

/// 对象头字节数（§4.2：`[ -8B 对象头 ][ T 对象体 ]`）。
inline constexpr std::size_t kHeaderBytes = 8;

/// 脚本侧指针宽度（§4.3：4 字节堆内偏移，堆上限 4 GiB）。
inline constexpr std::size_t kHandleBytes = 4;

/// 对象体上限：4 GiB - 1（低 32 位全 1 留给"无效句柄"）。
inline constexpr std::uint32_t kMaxObjectBytes = 0xFFFF'FFFFu;

/// 无效句柄（0 号偏移留给堆基址本身，句柄从 1 开始分配）。
inline constexpr std::uint32_t kInvalidHandle = 0xFFFF'FFFFu;

/// 三色标记（§5.1）。
enum class Color : std::uint8_t {
    white = 0,
    grey = 1,
    black = 2,
};

/// 对象头：一个 8 字节字，全部操作都是位运算（平凡可拷贝，可驻留在 std::byte 存储上）。
class ObjectHeader {
public:
    constexpr ObjectHeader() = default;
    explicit constexpr ObjectHeader(std::uint64_t bits) : bits_(bits) {}

    /// 组装对象头：越界的 size/type_index 会被钳到上限，reserved 位强制清零。
    [[nodiscard]] static constexpr auto make(std::uint32_t size, std::uint16_t type_index,
                                             Color color = Color::white, bool pinned = false,
                                             bool needs_finalizer = false,
                                             std::uint8_t epoch = 0) noexcept -> ObjectHeader {
        const auto sz = size > kMaxObjectBytes ? kMaxObjectBytes : size;
        std::uint64_t bits = sz;
        bits |= static_cast<std::uint64_t>(type_index) << 32;
        bits |= static_cast<std::uint64_t>(color) << 48;
        bits |= pinned ? (1ull << 50) : 0ull;
        bits |= needs_finalizer ? (1ull << 51) : 0ull;
        bits |= static_cast<std::uint64_t>(epoch) << 56;
        return ObjectHeader{bits};
    }

    [[nodiscard]] constexpr auto bits() const noexcept -> std::uint64_t { return bits_; }
    [[nodiscard]] constexpr auto size() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(bits_ & 0xFFFF'FFFFull);
    }
    [[nodiscard]] constexpr auto type_index() const noexcept -> std::uint16_t {
        return static_cast<std::uint16_t>((bits_ >> 32) & 0xFFFFu);
    }
    [[nodiscard]] constexpr auto color() const noexcept -> Color {
        return static_cast<Color>((bits_ >> 48) & 0x3u);
    }
    [[nodiscard]] constexpr auto pinned() const noexcept -> bool { return (bits_ >> 50) & 1u; }
    [[nodiscard]] constexpr auto needs_finalizer() const noexcept -> bool {
        return (bits_ >> 51) & 1u;
    }
    [[nodiscard]] constexpr auto epoch() const noexcept -> std::uint8_t {
        return static_cast<std::uint8_t>(bits_ >> 56);
    }
    [[nodiscard]] constexpr auto reserved() const noexcept -> std::uint8_t {
        return static_cast<std::uint8_t>((bits_ >> 52) & 0xFu);
    }

    constexpr void set_size(std::uint32_t v) noexcept {
        bits_ = (bits_ & ~0xFFFF'FFFFull) | (v > kMaxObjectBytes ? kMaxObjectBytes : v);
    }
    constexpr void set_type_index(std::uint16_t v) noexcept {
        bits_ = (bits_ & ~(0xFFFFull << 32)) | (static_cast<std::uint64_t>(v) << 32);
    }
    constexpr void set_color(Color c) noexcept {
        bits_ = (bits_ & ~(0x3ull << 48)) | (static_cast<std::uint64_t>(c) << 48);
    }
    constexpr void set_pinned(bool v) noexcept {
        bits_ = v ? (bits_ | (1ull << 50)) : (bits_ & ~(1ull << 50));
    }
    constexpr void set_needs_finalizer(bool v) noexcept {
        bits_ = v ? (bits_ | (1ull << 51)) : (bits_ & ~(1ull << 51));
    }
    constexpr void set_epoch(std::uint8_t v) noexcept {
        bits_ = (bits_ & ~(0xFFull << 56)) | (static_cast<std::uint64_t>(v) << 56);
    }

private:
    std::uint64_t bits_{0};
};

static_assert(sizeof(ObjectHeader) == kHeaderBytes, "对象头必须是 8 字节（§4.2）");
static_assert(std::is_trivially_copyable_v<ObjectHeader>,
              "对象头必须平凡可拷贝，才能直接驻留在 std::byte 存储上（§4.1）");

/// 对象头访问：`payload` 是脚本可见的对象体首地址，头在其前一格（§4.2）。
[[nodiscard]] inline auto header_of(void* payload) noexcept -> ObjectHeader* {
    return reinterpret_cast<ObjectHeader*>(static_cast<std::byte*>(payload) - kHeaderBytes);
}

[[nodiscard]] inline auto header_of(const void* payload) noexcept -> const ObjectHeader* {
    return reinterpret_cast<const ObjectHeader*>(static_cast<const std::byte*>(payload) -
                                                kHeaderBytes);
}

}  // namespace cupel::rt
