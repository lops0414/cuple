// cupel.abi —— 脚本与运行时之间的导入 ABI 约定（lowering 产生，VM 实现）。
// 单独成模块的原因：lower（编译期）与 interp（运行期）必须共享同一份名字与签名；
// 任何一方改动都会立刻被另一方发现（§9.4「签名指纹」思路的最小落地）。
export module cupel.abi;

import std;
import cupel.core;
import cupel.wasm;

export namespace cupel::abi {

/// 导入模块名：所有运行时内置导入都挂在这个模块下。
inline constexpr std::string_view kRuntimeModule = "cupel";

/// 运行时内建函数。字符串约定：线性内存中 [u32 长度（小端）][UTF-8 字节][0]，
/// 导入只接收头部偏移（i32），由 VM 负责取长度与边界校验。
enum class Rt : std::uint8_t {
    print_str = 0,   // (i32 hdr) -> ()
    print_i32 = 1,   // (i32) -> ()
    print_i64 = 2,   // (i64) -> ()
    print_f64 = 3,   // (f64) -> ()
    print_bool = 4,  // (i32) -> ()
    print_nl = 5,    // () -> ()
    trap = 6,        // (i32 code) -> ()  显式 trap（调试用）
};

/// 导入函数名（wasm import 的 field 名）。
[[nodiscard]] constexpr auto rt_name(Rt r) noexcept -> std::string_view {
    switch (r) {
        case Rt::print_str: return "print_str";
        case Rt::print_i32: return "print_i32";
        case Rt::print_i64: return "print_i64";
        case Rt::print_f64: return "print_f64";
        case Rt::print_bool: return "print_bool";
        case Rt::print_nl: return "print_nl";
        case Rt::trap: return "trap";
    }
    return "?";
}

/// 导入函数类型（单一事实来源）。
[[nodiscard]] inline auto rt_type(Rt r) -> cupel::wasm::FuncType {
    using V = cupel::wasm::ValType;
    switch (r) {
        case Rt::print_str:
        case Rt::print_i32:
        case Rt::print_bool:
        case Rt::trap: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::print_i64: return cupel::wasm::FuncType{{V::i64}, {}};
        case Rt::print_f64: return cupel::wasm::FuncType{{V::f64}, {}};
        case Rt::print_nl: return cupel::wasm::FuncType{{}, {}};
    }
    return cupel::wasm::FuncType{};
}

/// 线性内存中的字符串头布局：前 4 字节是小端长度。
inline constexpr std::uint32_t kStringLenBytes = 4;

}  // namespace cupel::abi
