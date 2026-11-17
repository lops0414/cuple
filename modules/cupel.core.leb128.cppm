// cupel.core:leb128 —— LEB128 编解码（与 wasm 规范逐字节一致）。
// spec: wasm-spec/document/core/binary/values.rst（无符号/有符号 LEB128 的长度上限与冗余编码规则）
export module cupel.core:leb128;

import std;
import :types;

export namespace cupel::leb128 {

/// 无符号 LEB128 最大字节数：u32 → 5，u64 → 10。
inline constexpr std::size_t kMaxU32Bytes = 5;
inline constexpr std::size_t kMaxU64Bytes = 10;

/// 追加编码结果到 out。
inline void encode_u32(std::vector<std::byte>& out, std::uint32_t v) {
    do {
        auto byte = static_cast<std::byte>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) byte |= std::byte{0x80};
        out.push_back(byte);
    } while (v != 0);
}

inline void encode_u64(std::vector<std::byte>& out, std::uint64_t v) {
    do {
        auto byte = static_cast<std::byte>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) byte |= std::byte{0x80};
        out.push_back(byte);
    } while (v != 0);
}

/// 有符号 LEB128：注意终止条件里必须检查符号位（规范 §5.2.2）。
inline void encode_s32(std::vector<std::byte>& out, std::int32_t value) {
    std::int64_t v = value;
    bool more = true;
    while (more) {
        auto byte = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;  // 算术右移；C++20 起有符号右移为算术移位
        const bool sign_bit = (byte & 0x40) != 0;
        if ((v == 0 && !sign_bit) || (v == -1 && sign_bit)) {
            more = false;
        } else {
            byte |= 0x80;
        }
        out.push_back(static_cast<std::byte>(byte));
    }
}

inline void encode_s64(std::vector<std::byte>& out, std::int64_t value) {
    std::int64_t v = value;
    bool more = true;
    while (more) {
        auto byte = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        const bool sign_bit = (byte & 0x40) != 0;
        if ((v == 0 && !sign_bit) || (v == -1 && sign_bit)) {
            more = false;
        } else {
            byte |= 0x80;
        }
        out.push_back(static_cast<std::byte>(byte));
    }
}

/// 解码结果：value 是原始位模式（有符号解码时已做符号扩展）。
struct Decoded {
    std::uint64_t value{};
    std::uint32_t bytes{};
    bool ok{};
    ErrCode code{ErrCode::none};
};

namespace detail {

[[nodiscard]] inline auto byte_at(std::span<const std::byte> in, std::uint32_t at) noexcept
    -> std::optional<std::uint8_t> {
    if (at >= in.size()) return std::nullopt;
    return static_cast<std::uint8_t>(in[at]);
}

}  // namespace detail

/// 无符号解码，最多 max_bytes 字节（超出视为非法：规范要求编码长度受限）。
[[nodiscard]] inline auto decode_u32(std::span<const std::byte> in, std::uint32_t offset = 0) noexcept
    -> Decoded {
    std::uint64_t result = 0;
    std::uint32_t shift = 0;
    std::uint32_t consumed = 0;
    while (true) {
        auto b = detail::byte_at(in, offset + consumed);
        if (!b) return Decoded{0, consumed, false, ErrCode::wasm_truncated};
        ++consumed;
        result |= static_cast<std::uint64_t>(*b & 0x7F) << shift;
        if ((*b & 0x80) == 0) break;
        shift += 7;
        if (consumed == kMaxU32Bytes) return Decoded{0, consumed, false, ErrCode::wasm_bad_section};
    }
    if (result > 0xFFFF'FFFFull) return Decoded{0, consumed, false, ErrCode::wasm_bad_section};
    return Decoded{result, consumed, true, ErrCode::none};
}

[[nodiscard]] inline auto decode_u64(std::span<const std::byte> in, std::uint32_t offset = 0) noexcept
    -> Decoded {
    std::uint64_t result = 0;
    std::uint32_t shift = 0;
    std::uint32_t consumed = 0;
    while (true) {
        auto b = detail::byte_at(in, offset + consumed);
        if (!b) return Decoded{0, consumed, false, ErrCode::wasm_truncated};
        ++consumed;
        result |= static_cast<std::uint64_t>(*b & 0x7F) << shift;
        if ((*b & 0x80) == 0) break;
        shift += 7;
        if (consumed == kMaxU64Bytes) return Decoded{0, consumed, false, ErrCode::wasm_bad_section};
    }
    return Decoded{result, consumed, true, ErrCode::none};
}

/// 有符号解码：第 n 位的符号扩展按规范进行。
[[nodiscard]] inline auto decode_s32(std::span<const std::byte> in, std::uint32_t offset = 0) noexcept
    -> Decoded {
    std::uint64_t result = 0;
    std::uint32_t shift = 0;
    std::uint32_t consumed = 0;
    std::uint8_t b = 0;
    do {
        auto nb = detail::byte_at(in, offset + consumed);
        if (!nb) return Decoded{0, consumed, false, ErrCode::wasm_truncated};
        b = *nb;
        ++consumed;
        result |= static_cast<std::uint64_t>(b & 0x7F) << shift;
        shift += 7;
        // 第 5 字节仍带续位 => 超出 u32 的编码长度上限（规范不允许）
        if (consumed == kMaxU32Bytes && (b & 0x80) != 0) {
            return Decoded{0, consumed, false, ErrCode::wasm_bad_section};
        }
    } while ((b & 0x80) != 0);
    if (shift < 64 && (b & 0x40) != 0) result |= (~0ull) << shift;  // 符号扩展
    return Decoded{result, consumed, true, ErrCode::none};
}

[[nodiscard]] inline auto decode_s64(std::span<const std::byte> in, std::uint32_t offset = 0) noexcept
    -> Decoded {
    std::uint64_t result = 0;
    std::uint32_t shift = 0;
    std::uint32_t consumed = 0;
    std::uint8_t b = 0;
    do {
        auto nb = detail::byte_at(in, offset + consumed);
        if (!nb) return Decoded{0, consumed, false, ErrCode::wasm_truncated};
        b = *nb;
        ++consumed;
        result |= static_cast<std::uint64_t>(b & 0x7F) << shift;
        shift += 7;
        if (consumed == kMaxU64Bytes && (b & 0x80) != 0) {
            return Decoded{0, consumed, false, ErrCode::wasm_bad_section};
        }
    } while ((b & 0x80) != 0);
    if (shift < 64 && (b & 0x40) != 0) result |= (~0ull) << shift;
    return Decoded{result, consumed, true, ErrCode::none};
}

/// 编码为独立字节串（测试与 wat 输出用）。
[[nodiscard]] inline auto encode_u32_to_bytes(std::uint32_t v) -> std::vector<std::byte> {
    std::vector<std::byte> out;
    encode_u32(out, v);
    return out;
}

}  // namespace cupel::leb128
