// cupel.wasm:types —— 字节码层公共定义：值类型、指令集（1:1 复刻 Core 规范 opcode）、
// 解码后的平坦化模块表示。
// spec: wasm-spec/document/core/binary/instructions.rst（opcode 字节值逐条照抄）
// spec: wasm-spec/document/core/binary/types.rst（valtype / functype 编码）
export module cupel.wasm:types;

import std;
import cupel.core;

export namespace cupel::wasm {

/// 值类型。字节值与规范一致（负数 SLEB 的短编码）。
enum class ValType : std::uint8_t {
    i32 = 0x7F,
    i64 = 0x7E,
    f32 = 0x7D,
    f64 = 0x7C,
    empty = 0x40,  // 块类型 "无结果"
    // 异常处理提案的异常引用（§23.4）：只在 catch_all_ref / throw_ref 之间流转，
    // 不进用户可见类型系统（sema 永远不会产出它）。
    exnref = 0x69,
    // 函数引用（§4 对象模型 / §8 动态派发）：只出现在 table 与 call_indirect 里，
    // 不进用户可见类型系统。
    funcref = 0x70,
};

/// exnref 只能作为"异常传播中的不透明句柄"出现在栈上，不能存进局部/全局/字段。
[[nodiscard]] constexpr auto is_ref_type(ValType t) noexcept -> bool {
    return t == ValType::exnref;
}

[[nodiscard]] auto valtype_name(ValType t) noexcept -> std::string_view;
[[nodiscard]] auto valtype_byte(ValType t) noexcept -> std::uint8_t;

/// 核心指令集。**枚举值即 opcode 字节**（0xFE 前缀的 threads 指令编码为
/// `0xFE00 | 子操作码`），因此编译期即对齐规范，无需查表。
enum class Op : std::uint16_t {
    unreachable = 0x00,
    nop = 0x01,
    block = 0x02,
    loop = 0x03,
    if_ = 0x04,
    else_ = 0x05,
    throw_ = 0x08,
    throw_ref = 0x0A,
    end = 0x0B,
    br = 0x0C,
    br_if = 0x0D,
    br_table = 0x0E,
    return_ = 0x0F,
    call = 0x10,
    call_indirect = 0x11,
    // 尾调用提案（tail-call，§3.3.2.7）：`return_call` / `return_call_indirect` 与
    // `call` / `call_indirect` 参数一致，但**替换当前帧**而不是压新帧。
    return_call = 0x12,
    return_call_indirect = 0x13,
    drop = 0x1A,
    select = 0x1B,
    try_table = 0x1F,
    local_get = 0x20,
    local_set = 0x21,
    local_tee = 0x22,
    global_get = 0x23,
    global_set = 0x24,
    i32_load = 0x28,
    i64_load = 0x29,
    f32_load = 0x2A,
    f64_load = 0x2B,
    i32_load8_s = 0x2C,
    i32_load8_u = 0x2D,
    i32_load16_s = 0x2E,
    i32_load16_u = 0x2F,
    i64_load8_s = 0x30,
    i64_load8_u = 0x31,
    i64_load16_s = 0x32,
    i64_load16_u = 0x33,
    i64_load32_s = 0x34,
    i64_load32_u = 0x35,
    i32_store = 0x36,
    i64_store = 0x37,
    f32_store = 0x38,
    f64_store = 0x39,
    i32_store8 = 0x3A,
    i32_store16 = 0x3B,
    i64_store8 = 0x3C,
    i64_store16 = 0x3D,
    i64_store32 = 0x3E,
    memory_size = 0x3F,
    memory_grow = 0x40,
    i32_const = 0x41,
    i64_const = 0x42,
    f32_const = 0x43,
    f64_const = 0x44,
    i32_eqz = 0x45,
    i32_eq = 0x46,
    i32_ne = 0x47,
    i32_lt_s = 0x48,
    i32_lt_u = 0x49,
    i32_gt_s = 0x4A,
    i32_gt_u = 0x4B,
    i32_le_s = 0x4C,
    i32_le_u = 0x4D,
    i32_ge_s = 0x4E,
    i32_ge_u = 0x4F,
    i64_eqz = 0x50,
    i64_eq = 0x51,
    i64_ne = 0x52,
    i64_lt_s = 0x53,
    i64_lt_u = 0x54,
    i64_gt_s = 0x55,
    i64_gt_u = 0x56,
    i64_le_s = 0x57,
    i64_le_u = 0x58,
    i64_ge_s = 0x59,
    i64_ge_u = 0x5A,
    f32_eq = 0x5B,
    f32_ne = 0x5C,
    f32_lt = 0x5D,
    f32_gt = 0x5E,
    f32_le = 0x5F,
    f32_ge = 0x60,
    f64_eq = 0x61,
    f64_ne = 0x62,
    f64_lt = 0x63,
    f64_gt = 0x64,
    f64_le = 0x65,
    f64_ge = 0x66,
    i32_clz = 0x67,
    i32_ctz = 0x68,
    i32_popcnt = 0x69,
    i32_add = 0x6A,
    i32_sub = 0x6B,
    i32_mul = 0x6C,
    i32_div_s = 0x6D,
    i32_div_u = 0x6E,
    i32_rem_s = 0x6F,
    i32_rem_u = 0x70,
    i32_and = 0x71,
    i32_or = 0x72,
    i32_xor = 0x73,
    i32_shl = 0x74,
    i32_shr_s = 0x75,
    i32_shr_u = 0x76,
    i32_rotl = 0x77,
    i32_rotr = 0x78,
    i64_clz = 0x79,
    i64_ctz = 0x7A,
    i64_popcnt = 0x7B,
    i64_add = 0x7C,
    i64_sub = 0x7D,
    i64_mul = 0x7E,
    i64_div_s = 0x7F,
    i64_div_u = 0x80,
    i64_rem_s = 0x81,
    i64_rem_u = 0x82,
    i64_and = 0x83,
    i64_or = 0x84,
    i64_xor = 0x85,
    i64_shl = 0x86,
    i64_shr_s = 0x87,
    i64_shr_u = 0x88,
    i64_rotl = 0x89,
    i64_rotr = 0x8A,
    f32_abs = 0x8B,
    f32_neg = 0x8C,
    f32_ceil = 0x8D,
    f32_floor = 0x8E,
    f32_trunc = 0x8F,
    f32_nearest = 0x90,
    f32_sqrt = 0x91,
    f32_add = 0x92,
    f32_sub = 0x93,
    f32_mul = 0x94,
    f32_div = 0x95,
    f32_min = 0x96,
    f32_max = 0x97,
    f32_copysign = 0x98,
    f64_abs = 0x99,
    f64_neg = 0x9A,
    f64_ceil = 0x9B,
    f64_floor = 0x9C,
    f64_trunc = 0x9D,
    f64_nearest = 0x9E,
    f64_sqrt = 0x9F,
    f64_add = 0xA0,
    f64_sub = 0xA1,
    f64_mul = 0xA2,
    f64_div = 0xA3,
    f64_min = 0xA4,
    f64_max = 0xA5,
    f64_copysign = 0xA6,
    i32_wrap_i64 = 0xA7,
    i32_trunc_f32_s = 0xA8,
    i32_trunc_f32_u = 0xA9,
    i32_trunc_f64_s = 0xAA,
    i32_trunc_f64_u = 0xAB,
    i64_extend_i32_s = 0xAC,
    i64_extend_i32_u = 0xAD,
    i64_trunc_f32_s = 0xAE,
    i64_trunc_f32_u = 0xAF,
    i64_trunc_f64_s = 0xB0,
    i64_trunc_f64_u = 0xB1,
    f32_convert_i32_s = 0xB2,
    f32_convert_i32_u = 0xB3,
    f32_convert_i64_s = 0xB4,
    f32_convert_i64_u = 0xB5,
    f32_demote_f64 = 0xB6,
    f64_convert_i32_s = 0xB7,
    f64_convert_i32_u = 0xB8,
    f64_convert_i64_s = 0xB9,
    f64_convert_i64_u = 0xBA,
    f64_promote_f32 = 0xBB,
    i32_reinterpret_f32 = 0xBC,
    i64_reinterpret_f64 = 0xBD,
    f32_reinterpret_i32 = 0xBE,
    f64_reinterpret_i64 = 0xBF,
    i32_extend8_s = 0xC0,
    i32_extend16_s = 0xC1,
    i64_extend8_s = 0xC2,
    i64_extend16_s = 0xC3,
    i64_extend32_s = 0xC4,

    // —— 非陷阱饱和转换：0xFC 前缀 + 子操作码（§3.3.1.8，encoding 0xFC 0x00..0x07）——
    // 内部枚举值 = 0xFC00 | 子操作码，与 0xFE 前缀的表示法一致；`CodeBuilder::op`
    // 按高字节选前缀，所以调用方只需写 `Op::i32_trunc_sat_f32_s`。
    i32_trunc_sat_f32_s = 0xFC00,
    i32_trunc_sat_f32_u = 0xFC01,
    i32_trunc_sat_f64_s = 0xFC02,
    i32_trunc_sat_f64_u = 0xFC03,
    i64_trunc_sat_f32_s = 0xFC04,
    i64_trunc_sat_f32_u = 0xFC05,
    i64_trunc_sat_f64_s = 0xFC06,
    i64_trunc_sat_f64_u = 0xFC07,

    // —— bulk memory（§3.3.1.9，encoding 0xFC 0x08..0x0B）——
    // v0.2 只落地 memory.init / data.drop（被动数据段是它们的存在理由）：
    //   memory.init dataidx memidx : [i32 i32 i32] -> []
    //   data.drop   dataidx        : [] -> []
    // table.init / elem.drop / table.copy 仍未实现（元素段被动形态只解码、不执行）。
    memory_init = 0xFC08,
    data_drop = 0xFC09,

    // —— threads 提案：0xFE 前缀的线性内存原子/等待指令（§6.4）——
    // 编码 = 0xFE00 | 子操作码（子操作码本身按 u32 LEB 编码，取值都 < 0x80）。
    // 0x10..0x4E 是原子访存段，按 **7 条一组** 重复，组内顺序固定：
    //   [i32(4B), i64(8B), i32/8_u, i32/16_u, i64/8_u, i64/16_u, i64/32_u]
    // 组序：load(0x10)、store(0x17)、rmw.add(0x1E)、rmw.sub(0x25)、rmw.and(0x2C)、
    //       rmw.or(0x33)、rmw.xor(0x3A)、rmw.xchg(0x41)、rmw.cmpxchg(0x48)。
    // 窄形态只有 `_u`（零扩展）一种：threads 提案没有 atomic.load8_s。
    memory_atomic_notify = 0xFE00,
    memory_atomic_wait32 = 0xFE01,
    memory_atomic_wait64 = 0xFE02,
    memory_atomic_fence = 0xFE03,

    i32_atomic_load = 0xFE10,
    i64_atomic_load = 0xFE11,
    i32_atomic_load8_u = 0xFE12,
    i32_atomic_load16_u = 0xFE13,
    i64_atomic_load8_u = 0xFE14,
    i64_atomic_load16_u = 0xFE15,
    i64_atomic_load32_u = 0xFE16,

    i32_atomic_store = 0xFE17,
    i64_atomic_store = 0xFE18,
    i32_atomic_store8 = 0xFE19,
    i32_atomic_store16 = 0xFE1A,
    i64_atomic_store8 = 0xFE1B,
    i64_atomic_store16 = 0xFE1C,
    i64_atomic_store32 = 0xFE1D,

    i32_atomic_rmw_add = 0xFE1E,
    i64_atomic_rmw_add = 0xFE1F,
    i32_atomic_rmw8_add_u = 0xFE20,
    i32_atomic_rmw16_add_u = 0xFE21,
    i64_atomic_rmw8_add_u = 0xFE22,
    i64_atomic_rmw16_add_u = 0xFE23,
    i64_atomic_rmw32_add_u = 0xFE24,

    i32_atomic_rmw_sub = 0xFE25,
    i64_atomic_rmw_sub = 0xFE26,
    i32_atomic_rmw8_sub_u = 0xFE27,
    i32_atomic_rmw16_sub_u = 0xFE28,
    i64_atomic_rmw8_sub_u = 0xFE29,
    i64_atomic_rmw16_sub_u = 0xFE2A,
    i64_atomic_rmw32_sub_u = 0xFE2B,

    i32_atomic_rmw_and = 0xFE2C,
    i64_atomic_rmw_and = 0xFE2D,
    i32_atomic_rmw8_and_u = 0xFE2E,
    i32_atomic_rmw16_and_u = 0xFE2F,
    i64_atomic_rmw8_and_u = 0xFE30,
    i64_atomic_rmw16_and_u = 0xFE31,
    i64_atomic_rmw32_and_u = 0xFE32,

    i32_atomic_rmw_or = 0xFE33,
    i64_atomic_rmw_or = 0xFE34,
    i32_atomic_rmw8_or_u = 0xFE35,
    i32_atomic_rmw16_or_u = 0xFE36,
    i64_atomic_rmw8_or_u = 0xFE37,
    i64_atomic_rmw16_or_u = 0xFE38,
    i64_atomic_rmw32_or_u = 0xFE39,

    i32_atomic_rmw_xor = 0xFE3A,
    i64_atomic_rmw_xor = 0xFE3B,
    i32_atomic_rmw8_xor_u = 0xFE3C,
    i32_atomic_rmw16_xor_u = 0xFE3D,
    i64_atomic_rmw8_xor_u = 0xFE3E,
    i64_atomic_rmw16_xor_u = 0xFE3F,
    i64_atomic_rmw32_xor_u = 0xFE40,

    i32_atomic_rmw_xchg = 0xFE41,
    i64_atomic_rmw_xchg = 0xFE42,
    i32_atomic_rmw8_xchg_u = 0xFE43,
    i32_atomic_rmw16_xchg_u = 0xFE44,
    i64_atomic_rmw8_xchg_u = 0xFE45,
    i64_atomic_rmw16_xchg_u = 0xFE46,
    i64_atomic_rmw32_xchg_u = 0xFE47,

    i32_atomic_rmw_cmpxchg = 0xFE48,
    i64_atomic_rmw_cmpxchg = 0xFE49,
    i32_atomic_rmw8_cmpxchg_u = 0xFE4A,
    i32_atomic_rmw16_cmpxchg_u = 0xFE4B,
    i64_atomic_rmw8_cmpxchg_u = 0xFE4C,
    i64_atomic_rmw16_cmpxchg_u = 0xFE4D,
    i64_atomic_rmw32_cmpxchg_u = 0xFE4E,

    // —— 解释器内部"超指令"（§19.5 解释器 peephole 融合）——
    // **只存在于 `interp` 解码后的解释器副本里**：加载期把相邻两条指令合成一条，
    // 绝不写回 wasm 字节，也不会出现在 `decode`/`validate`/反汇编/产物中。
    // 取值放在 0xFF00 段，与本模块所有真实 opcode（≤ 0xFE49）不相交；`is_valid_opcode`
    // 与 `op_name` 都不认识它们，因此任何把它们当真实指令的代码路径都会立刻失败，
    // 而不是静默产出错误结果。
    fused_get_get = 0xFF00,           // a = local1, b = local2
    fused_get_i32const = 0xFF01,      // a = local,  b = 常量池下标
    fused_get_i64const = 0xFF02,      // a = local,  b = 常量池下标
    fused_get_i32load = 0xFF03,       // a = local,  b = 访存偏移
    fused_get_i64load = 0xFF04,       // a = local,  b = 访存偏移
    fused_get_i32bin = 0xFF05,        // a = local,  b = 二元运算 opcode
    fused_get_i64bin = 0xFF06,        // a = local,  b = 二元运算 opcode
    fused_get_i32cmp = 0xFF07,        // a = local,  b = 比较 opcode
    fused_get_i64cmp = 0xFF08,        // a = local,  b = 比较 opcode
    fused_get_set = 0xFF09,           // a = get 的 local, b = set 的 local
    fused_set_get = 0xFF0A,           // a = set 的 local, b = get 的 local
    fused_i32const_bin = 0xFF0B,      // a = 常量池下标, b = 二元运算 opcode
    fused_i64const_bin = 0xFF0C,      // a = 常量池下标, b = 二元运算 opcode
    fused_i32const_cmp = 0xFF0D,      // a = 常量池下标, b = 比较 opcode
    fused_i64const_cmp = 0xFF0E,      // a = 常量池下标, b = 比较 opcode
    fused_i32bin_set = 0xFF0F,        // a = local,  b = 二元运算 opcode
    fused_i64bin_set = 0xFF10,        // a = local,  b = 二元运算 opcode
    fused_i32bin_store = 0xFF11,      // a = 访存偏移, b = 二元运算 opcode
    fused_i64bin_store = 0xFF12,      // a = 访存偏移, b = 二元运算 opcode
    fused_i32load_drop = 0xFF13,      // a = 访存偏移
    fused_i64load_drop = 0xFF14,      // a = 访存偏移
    fused_tee_drop = 0xFF15,          // a = local
    fused_i32store_get = 0xFF16,      // a = 访存偏移, b = local
    fused_i64store_get = 0xFF17,      // a = 访存偏移, b = local
    fused_i64load_i64const = 0xFF18,  // a = 访存偏移, b = 常量池下标
    fused_i32const_set = 0xFF19,      // a = 常量池下标, b = local
    fused_i32const_i32const = 0xFF1A, // a = 常量池下标, b = 常量池下标
    fused_cmp_if = 0xFF1B,            // a = if 的 ctrl 下标, b = 比较 opcode
    fused_cmp_br_if = 0xFF1C,         // a = 落点 pc, b = (标签深度 << 16) | 比较 opcode
    fused_drop_get = 0xFF1D,          // a = 后续 local.get 的 local
    fused_get_i32store = 0xFF1E,      // a = local, b = 访存偏移
    fused_get_i64store = 0xFF1F,      // a = local, b = 访存偏移
    fused_i32const_store = 0xFF20,    // a = 常量池下标, b = 访存偏移
    fused_i64const_store = 0xFF21,    // a = 常量池下标, b = 访存偏移
    fused_i32load_set = 0xFF22,       // a = 访存偏移, b = local
    fused_i64load_set = 0xFF23,       // a = 访存偏移, b = local
    fused_set_set = 0xFF24,           // a = 第一条的 local, b = 第二条的 local
    fused_if_get = 0xFF25,            // a = if 的 ctrl 下标, b = local.get 的 local
};

/// 指令名（wat 反汇编与诊断共用）。
[[nodiscard]] auto op_name(Op op) noexcept -> std::string_view;

/// 该字节是否是已实现的合法 opcode（未实现的扩展一律视为非法，见 §3.3）。
[[nodiscard]] auto op_is_known(std::uint8_t byte) noexcept -> bool;

/// 脚本侧 wasm 函数多值返回的**结果个数上限**（F22）。
///
/// 这是本实现的明确边界，不是规范限制：
///   - 解释器 `Vm::finish_frame` 用定长数组把被调帧的结果搬回调用帧，16 即该数组容量；
///     超过 16 在校验期直接拒绝（`E_WASM_0304`），而不是截断或每次返回都动态分配；
///   - 16 恰好覆盖 wasm-spec `func.wast` 的 16 返回值用例；再往上没有实际需求，
///     继续放大只会增加每帧搬运的固定成本。
///
/// **与宿主 ABI 无关**：宿主 thunk 走 `abi::HostResult`（定长 4 元，
/// `abi::kMaxHostResults = 4`），那是宿主返回类型 schema 的打包上限；
/// 脚本函数走 wasm multi-value，二者可以不同，见 `finish_frame` 的注释。
inline constexpr std::size_t kMaxFuncResults = 16;

/// 函数类型：(param...) -> (result...)（v0.1 最多 1 个返回值，多值留给 v0.2）。
struct FuncType {
    std::vector<ValType> params{};
    std::vector<ValType> results{};

    [[nodiscard]] auto operator==(const FuncType&) const noexcept -> bool = default;
    [[nodiscard]] auto to_string() const -> std::string;
};

/// 平坦化指令：a/b 是预解析后的立即数（local 索引、跳转目标、常量池下标等）。
/// 加载期一次性解码（§19.5 优化 ①），运行期不再碰 LEB128。
struct Instr {
    Op op{Op::nop};
    std::uint32_t a{};
    std::uint32_t b{};
};

/// 控制结构元信息（block/loop/if/else 共享，按 Instr.a 索引）。
struct CtrlInfo {
    enum class Kind : std::uint8_t { block, loop, if_, else_ } kind{Kind::block};
    std::uint32_t end_pc{};      // 'end' 指令下标
    std::uint32_t else_pc{0};    // if 的 else 指令下标（0 表示没有 else）
    std::uint32_t jump_pc{};     // 作为 br 目标时的落点（block/if = end+1，loop = 起始+1）
    std::uint32_t arity{};       // 该结构的结果个数（0 或 1）
    ValType result{ValType::empty};  // 该结构的 blocktype（arity 为 1 时即结果类型）
};

/// 常量池：i32/i64/f32/f64 常量统一放这里，Instr.a 存池下标。
struct ConstPool {
    std::vector<std::uint64_t> bits{};  // 按位存储，按需 reinterpret

    [[nodiscard]] auto get_i32(std::uint32_t i) const noexcept -> std::int32_t {
        return static_cast<std::int32_t>(static_cast<std::uint32_t>(bits[i]));
    }
    [[nodiscard]] auto get_i64(std::uint32_t i) const noexcept -> std::int64_t {
        return static_cast<std::int64_t>(bits[i]);
    }
    [[nodiscard]] auto get_f32(std::uint32_t i) const noexcept -> float {
        const auto u = static_cast<std::uint32_t>(bits[i]);
        float f{};
        std::memcpy(&f, &u, sizeof f);
        return f;
    }
    [[nodiscard]] auto get_f64(std::uint32_t i) const noexcept -> double {
        double d{};
        const auto u = bits[i];
        std::memcpy(&d, &u, sizeof d);
        return d;
    }
    /// 位型直通：wasm 的浮点常量必须按位搬运。经 `float`/`double` 中转会让硬件把
    /// signaling NaN quiet 掉（`f32.const nan:0x0f1e2` → `0x7fc0f1e2`），
    /// 而规范要求常量位型原样进栈（spec：test/core/float_misc.wast 的 f32.abs 用例）。
    [[nodiscard]] auto get_f32_bits(std::uint32_t i) const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(bits[i]);
    }
    [[nodiscard]] auto get_f64_bits(std::uint32_t i) const noexcept -> std::uint64_t {
        return bits[i];
    }
    [[nodiscard]] auto add_i32(std::int32_t v) -> std::uint32_t {
        bits.push_back(static_cast<std::uint32_t>(v));
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
    [[nodiscard]] auto add_i64(std::int64_t v) -> std::uint32_t {
        bits.push_back(static_cast<std::uint64_t>(v));
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
    [[nodiscard]] auto add_f32(float v) -> std::uint32_t {
        std::uint32_t u{};
        std::memcpy(&u, &v, sizeof u);
        bits.push_back(u);
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
    [[nodiscard]] auto add_f64(double v) -> std::uint32_t {
        std::uint64_t u{};
        std::memcpy(&u, &v, sizeof u);
        bits.push_back(u);
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
    /// 位型直通（解码器专用）：不减精、不 quiet，见 `get_f32_bits`。
    [[nodiscard]] auto add_f32_bits(std::uint32_t u) -> std::uint32_t {
        bits.push_back(u);
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
    [[nodiscard]] auto add_f64_bits(std::uint64_t u) -> std::uint32_t {
        bits.push_back(u);
        return static_cast<std::uint32_t>(bits.size() - 1);
    }
};

/// 导入项（v0.1 只有函数导入：std::println 系列走这里）。
struct Import {
    std::string module{};
    std::string name{};
    FuncType type{};
};

/// 异常标签（§23.4）：异常类型即 tag，tag 的类型必须是无结果的函数类型。
struct TagType {
    std::uint32_t type_index{};
    FuncType type{};

    [[nodiscard]] auto operator==(const TagType&) const noexcept -> bool = default;
    [[nodiscard]] auto to_string() const -> std::string { return type.to_string(); }
};

/// try_table 的一条 catch 子句（1:1 对齐 instructions.rst 的四种形态）。
struct CatchClause {
    enum class Kind : std::uint8_t {
        catch_ = 0x00,        // 捕获指定 tag，压入 tag 参数
        catch_ref = 0x01,     // 捕获指定 tag，压入参数 + exnref
        catch_all = 0x02,     // 捕获一切，不压值
        catch_all_ref = 0x03, // 捕获一切，压入 exnref
    };
    Kind kind{Kind::catch_all};
    std::uint32_t tag{};          // catch_/catch_ref 才有意义
    std::uint32_t label_depth{};  // 相对 try_table 的标签深度（编码与执行用）
    std::uint32_t target_pc{};    // 解码时回填：命中后跳到哪里
    std::uint32_t target_ctrl{};  // 解码期中间态：目标 CtrlInfo 下标
};

/// 一个 try_table 的 catch 表（按 Instr.a 索引）。
struct CatchTable {
    std::uint32_t end_pc{};  // 该 try_table 的 end 指令下标
    std::vector<CatchClause> clauses{};
};

/// 一个已解码函数的全部内容。
struct Func {
    std::uint32_t type_index{};
    FuncType type{};
    std::vector<ValType> locals{};      // 不含参数（参数在 locals 之前）
    std::vector<Instr> code{};
    std::vector<CtrlInfo> ctrl{};
    std::vector<CatchTable> catches{};  // try_table 的 catch 表
    /// `br_table` 的标签表旁路池：`Instr.a` 是这里的下标，`Instr.b` 是 default 标签。
    /// 每条 br_table 占一项，末尾元素即 default（与 wasm 的编码顺序一致）。
    std::vector<std::vector<std::uint32_t>> br_tables{};
    ConstPool consts{};
    std::vector<ValType> local_types_flat{};  // 参数 + 局部，便于运行期建帧
    /// 访存指令的 offset 立即数在二进制里是 u64；32 位线性内存要求 offset < 2^32，
    /// 超出者是**合法解码、非法校验**的模块（spec test/core/align.wast 的
    /// "offset out of range"）。解码器只置位，由 validator 拒绝；执行期看不到这种模块。
    bool memarg_offset_overflow{};

    [[nodiscard]] auto total_locals() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(type.params.size() + locals.size());
    }
};

/// 导出项。
enum class ExternKind : std::uint8_t { func = 0, table = 1, memory = 2, global = 3 };

struct Export {
    std::string name{};
    ExternKind kind{ExternKind::func};
    std::uint32_t index{};
};

/// 全局变量（v0.1 只支持 i32 初值常量）。
struct Global {
    ValType type{ValType::i32};
    bool mut{};
    /// 初值**折叠后的值**（按目标类型位宽存放；i32 是零扩展的 32 位）。
    /// 解释器实例化时只读这个字段（`globals_[i] = module->globals[i].init`），
    /// 所以 `extended-const` 形态（多条 t.const / global.get / i32·i64 add·sub·mul）
    /// 必须在 decode 期折算进来——见 `cupel.wasm.binary` 的 `fold_const_init`。
    /// 折不出来（非法常量指令 / global.get 越界或指向可变全局 / 栈形状不对）时保持 0，
    /// 该模块由 validate 拒绝。**不是**合法性依据：合法性看 `init_expr`。
    std::uint64_t init{};
    /// 初值表达式的**平坦化指令序列**（不含收尾 `end`），解码期填。
    /// 解码器不判它合不合法：规范要求"decode 成功、validate 拒绝"（§3.3.7 常量表达式，
    /// test/core/global.wast 的 assert_invalid 就是这样断言的），所以形状要交给
    /// validate 判。空 = 初值表达式没有指令。
    /// 编码器（ModuleBuilder）不看这个字段：它只产出单条 const 形式的初值。
    std::vector<Instr> init_expr{};
};

/// 数据段：线性内存 [offset, offset+bytes)。
struct DataSegment {
    std::uint32_t offset{};
    std::vector<std::uint8_t> bytes{};
    /// 目标内存下标（active 段）。v0.2 只有 0 号内存，非 0 由 validate 拒绝
    /// （data.wast:336-409 的 "unknown memory 1"）。
    std::uint32_t memory_index{};
    /// passive 段（flags=1）：实例化**不写入**内存，只供 memory.init 使用。
    bool passive{};
    /// 偏移表达式的平坦化指令（不含收尾 end）。解码器不判合法性，交给 validate
    /// 按 §3.3.7 常量表达式判（data.wast:412-500 的 assert_invalid 依赖这点）。
    /// `offset` 只是"单条 i32.const"时的便捷值，**不是**合法性依据。
    std::vector<Instr> offset_expr{};
};

/// 函数表（table section，id 4）：call_indirect 的间接调用目标。
struct Table {
    ValType elem_type{ValType::funcref};
    std::uint32_t min{0};
    std::uint32_t max{0};
};

/// 元素段（elem section，id 9）：把函数索引写进表的连续槽位。
/// v0.2 支持 MVP 形态（tableidx + i32.const 偏移 + 显式函数索引列表）以及
/// passive / declarative 形态（只为"能解码、实例化时不写入"；table.init 仍未实现）。
struct ElemSegment {
    std::uint32_t table_index{};  // 目标表（0 = vtable；1 = 函数值表）
    std::uint32_t offset{};
    std::vector<std::uint32_t> funcs{};
    /// passive（flags=1）/ declarative（flags=3）：实例化时不写表。
    bool passive{};
    bool declarative{};
    /// 偏移表达式的平坦化指令（不含收尾 end）；合法性由 validate 判（§3.3.7）。
    std::vector<Instr> offset_expr{};
};

/// 解码后的完整模块（运行期与校验器共用同一表示）。
struct GcFieldDesc {
    std::uint32_t offset{};
    std::uint8_t kind{};  ///< 0 = handle；1 = vector<handle>；2 = 嵌套 vector<…handle>
    std::uint8_t depth{};  ///< kind==2 时的嵌套层数
};

/// 每个函数的句柄局部槽列表（gcmap 的局部根位图）。
struct GcFuncLocals {
    std::uint32_t func_index{};
    std::vector<std::uint32_t> slots{};
};

struct WasmModule {
    std::vector<FuncType> types{};
    std::vector<Import> imports{};
    std::vector<Func> funcs{};
    std::vector<Export> exports{};
    std::vector<Global> globals{};
    std::vector<TagType> tags{};   // 异常标签（tag section，id 13）
    std::vector<Table> tables{};   // 函数表（table section，id 4）
    std::vector<ElemSegment> elems{};  // 元素段（elem section，id 9）
    std::vector<DataSegment> data{};
    /// 类型段的参数/结果里出现的 typed-refs 堆类型（GC 提案的 `(ref null ht)` / `(ref ht)`）。
    /// 非负 = 具体类型索引（校验期要求 < types.size()，否则 "unknown type"）；
    /// `kAbstractHeapType` = 抽象堆类型（func/extern/any…，二进制里编码为负的 s33），本身合法。
    /// 本实现的类型系统不表示引用类型：解码期把这些位置按 i32 占位，只为让 decode 成功、
    /// 把"索引是否存在"这项判断留给 validate（binary.wast:1237 依赖这个分工）。
    static constexpr std::uint32_t kAbstractHeapType = 0xFFFF'FFFFu;
    std::vector<std::uint32_t> typed_ref_heap_types{};
    std::uint32_t memory_min_pages{0};
    std::uint32_t memory_max_pages{0};
    /// 内存是否**声明了**上限（flags 的 bit0）。不能拿 `memory_max_pages != 0` 代替：
    /// `(memory 1 0)` 是"上限声明为 0"的非法内存，不是"无上限"。
    bool memory_has_max{false};
    bool has_memory{false};
    bool shared_memory{false};
    /// `cupel.threads` 自定义节：标了 `shared` 的全局索引（§6.3）。
    /// 解释器只对**不在**这张表里的全局做"进入执行体时重置 / 退出时恢复"。
    std::vector<std::uint32_t> shared_globals{};
    /// `cupel.gcmap`：按 sema 类型下标排列的字段位图（layout id = 下标 + 1）。
    std::vector<std::vector<GcFieldDesc>> gc_layouts{};
    /// gcmap 的全局根位图：present 时只扫描列表里的全局句柄槽。
    bool gc_global_map{false};
    std::vector<std::uint32_t> gc_global_handles{};
    std::vector<GcFuncLocals> gc_func_locals{};
    /// `cupel.names`：函数索引 → 脚本函数名（panic 回溯符号化用）。
    std::vector<std::string> func_names{};
    /// `std::error` 的异常 tag 下标（`cupel.err` 自定义节），`kNoErrorTag` = 没有。
    /// §9.4：宿主 thunk 抛出的 C++ 异常要在解释器里变成脚本可捕获的 `std::error`，
    /// 而 wasm 的 `throw` 只能按 **tag 下标** 匹配 `catch`。tag 是按源类型在 lowering
    /// 里分配的，编译产物只剩二进制，所以下标必须随模块一起带过来。
    /// 没有这个 tag 时宿主异常只能退化成 trap（没有可匹配的 catch 通道）。
    static constexpr std::uint32_t kNoErrorTag = 0xFFFF'FFFFu;
    std::uint32_t error_tag{kNoErrorTag};

    /// 导入函数的起始索引 = 0，本地函数紧随其后（规范 §3.4 索引空间）。
    [[nodiscard]] auto imported_func_count() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(imports.size());
    }

    [[nodiscard]] auto func_type(std::uint32_t func_index) const -> const FuncType& {
        if (func_index < imports.size()) return imports[func_index].type;
        return funcs[func_index - imports.size()].type;
    }

    [[nodiscard]] auto find_export(std::string_view name) const -> const Export* {
        for (const auto& e : exports) {
            if (e.name == name) return &e;
        }
        return nullptr;
    }
};

}  // namespace cupel::wasm

export namespace cupel::wasm {

auto valtype_name(ValType t) noexcept -> std::string_view {
    switch (t) {
        case ValType::i32: return "i32";
        case ValType::i64: return "i64";
        case ValType::f32: return "f32";
        case ValType::f64: return "f64";
        case ValType::exnref: return "exnref";
        case ValType::empty: return "()";
    }
    return "?";
}

auto valtype_byte(ValType t) noexcept -> std::uint8_t { return static_cast<std::uint8_t>(t); }

auto op_name(Op op) noexcept -> std::string_view {
    switch (op) {
        case Op::unreachable: return "unreachable";
        case Op::nop: return "nop";
        case Op::block: return "block";
        case Op::loop: return "loop";
        case Op::if_: return "if";
        case Op::else_: return "else";
        case Op::throw_: return "throw";
        case Op::throw_ref: return "throw_ref";
        case Op::end: return "end";
        case Op::br: return "br";
        case Op::br_if: return "br_if";
        case Op::br_table: return "br_table";
        case Op::return_: return "return";
        case Op::call: return "call";
        case Op::call_indirect: return "call_indirect";
        case Op::return_call: return "return_call";
        case Op::return_call_indirect: return "return_call_indirect";
        case Op::drop: return "drop";
        case Op::select: return "select";
        case Op::try_table: return "try_table";
        case Op::local_get: return "local_get";
        case Op::local_set: return "local_set";
        case Op::local_tee: return "local_tee";
        case Op::global_get: return "global_get";
        case Op::global_set: return "global_set";
        case Op::i32_load: return "i32.load";
        case Op::i64_load: return "i64.load";
        case Op::f32_load: return "f32.load";
        case Op::f64_load: return "f64.load";
        case Op::i32_load8_s: return "i32.load8_s";
        case Op::i32_load8_u: return "i32.load8_u";
        case Op::i32_load16_s: return "i32.load16_s";
        case Op::i32_load16_u: return "i32.load16_u";
        case Op::i64_load8_s: return "i64.load8_s";
        case Op::i64_load8_u: return "i64.load8_u";
        case Op::i64_load16_s: return "i64.load16_s";
        case Op::i64_load16_u: return "i64.load16_u";
        case Op::i64_load32_s: return "i64.load32_s";
        case Op::i64_load32_u: return "i64.load32_u";
        case Op::i32_store: return "i32.store";
        case Op::i64_store: return "i64.store";
        case Op::f32_store: return "f32.store";
        case Op::f64_store: return "f64.store";
        case Op::i32_store8: return "i32.store8";
        case Op::i32_store16: return "i32.store16";
        case Op::i64_store8: return "i64.store8";
        case Op::i64_store16: return "i64.store16";
        case Op::i64_store32: return "i64.store32";
        case Op::memory_size: return "memory_size";
        case Op::memory_grow: return "memory_grow";
        case Op::i32_const: return "i32.const";
        case Op::i64_const: return "i64.const";
        case Op::f32_const: return "f32.const";
        case Op::f64_const: return "f64.const";
        case Op::i32_eqz: return "i32.eqz";
        case Op::i32_eq: return "i32.eq";
        case Op::i32_ne: return "i32.ne";
        case Op::i32_lt_s: return "i32.lt_s";
        case Op::i32_lt_u: return "i32.lt_u";
        case Op::i32_gt_s: return "i32.gt_s";
        case Op::i32_gt_u: return "i32.gt_u";
        case Op::i32_le_s: return "i32.le_s";
        case Op::i32_le_u: return "i32.le_u";
        case Op::i32_ge_s: return "i32.ge_s";
        case Op::i32_ge_u: return "i32.ge_u";
        case Op::i64_eqz: return "i64.eqz";
        case Op::i64_eq: return "i64.eq";
        case Op::i64_ne: return "i64.ne";
        case Op::i64_lt_s: return "i64.lt_s";
        case Op::i64_lt_u: return "i64.lt_u";
        case Op::i64_gt_s: return "i64.gt_s";
        case Op::i64_gt_u: return "i64.gt_u";
        case Op::i64_le_s: return "i64.le_s";
        case Op::i64_le_u: return "i64.le_u";
        case Op::i64_ge_s: return "i64.ge_s";
        case Op::i64_ge_u: return "i64.ge_u";
        case Op::f32_eq: return "f32.eq";
        case Op::f32_ne: return "f32.ne";
        case Op::f32_lt: return "f32.lt";
        case Op::f32_gt: return "f32.gt";
        case Op::f32_le: return "f32.le";
        case Op::f32_ge: return "f32.ge";
        case Op::f64_eq: return "f64.eq";
        case Op::f64_ne: return "f64.ne";
        case Op::f64_lt: return "f64.lt";
        case Op::f64_gt: return "f64.gt";
        case Op::f64_le: return "f64.le";
        case Op::f64_ge: return "f64.ge";
        case Op::i32_clz: return "i32.clz";
        case Op::i32_ctz: return "i32.ctz";
        case Op::i32_popcnt: return "i32.popcnt";
        case Op::i32_add: return "i32.add";
        case Op::i32_sub: return "i32.sub";
        case Op::i32_mul: return "i32.mul";
        case Op::i32_div_s: return "i32.div_s";
        case Op::i32_div_u: return "i32.div_u";
        case Op::i32_rem_s: return "i32.rem_s";
        case Op::i32_rem_u: return "i32.rem_u";
        case Op::i32_and: return "i32.and";
        case Op::i32_or: return "i32.or";
        case Op::i32_xor: return "i32.xor";
        case Op::i32_shl: return "i32.shl";
        case Op::i32_shr_s: return "i32.shr_s";
        case Op::i32_shr_u: return "i32.shr_u";
        case Op::i32_rotl: return "i32.rotl";
        case Op::i32_rotr: return "i32.rotr";
        case Op::i64_clz: return "i64.clz";
        case Op::i64_ctz: return "i64.ctz";
        case Op::i64_popcnt: return "i64.popcnt";
        case Op::i64_add: return "i64.add";
        case Op::i64_sub: return "i64.sub";
        case Op::i64_mul: return "i64.mul";
        case Op::i64_div_s: return "i64.div_s";
        case Op::i64_div_u: return "i64.div_u";
        case Op::i64_rem_s: return "i64.rem_s";
        case Op::i64_rem_u: return "i64.rem_u";
        case Op::i64_and: return "i64.and";
        case Op::i64_or: return "i64.or";
        case Op::i64_xor: return "i64.xor";
        case Op::i64_shl: return "i64.shl";
        case Op::i64_shr_s: return "i64.shr_s";
        case Op::i64_shr_u: return "i64.shr_u";
        case Op::i64_rotl: return "i64.rotl";
        case Op::i64_rotr: return "i64.rotr";
        case Op::f32_abs: return "f32.abs";
        case Op::f32_neg: return "f32.neg";
        case Op::f32_ceil: return "f32.ceil";
        case Op::f32_floor: return "f32.floor";
        case Op::f32_trunc: return "f32.trunc";
        case Op::f32_nearest: return "f32.nearest";
        case Op::f32_sqrt: return "f32.sqrt";
        case Op::f32_add: return "f32.add";
        case Op::f32_sub: return "f32.sub";
        case Op::f32_mul: return "f32.mul";
        case Op::f32_div: return "f32.div";
        case Op::f32_min: return "f32.min";
        case Op::f32_max: return "f32.max";
        case Op::f32_copysign: return "f32.copysign";
        case Op::f64_abs: return "f64.abs";
        case Op::f64_neg: return "f64.neg";
        case Op::f64_ceil: return "f64.ceil";
        case Op::f64_floor: return "f64.floor";
        case Op::f64_trunc: return "f64.trunc";
        case Op::f64_nearest: return "f64.nearest";
        case Op::f64_sqrt: return "f64.sqrt";
        case Op::f64_add: return "f64.add";
        case Op::f64_sub: return "f64.sub";
        case Op::f64_mul: return "f64.mul";
        case Op::f64_div: return "f64.div";
        case Op::f64_min: return "f64.min";
        case Op::f64_max: return "f64.max";
        case Op::f64_copysign: return "f64.copysign";
        case Op::i32_wrap_i64: return "i32.wrap_i64";
        case Op::i32_trunc_f32_s: return "i32.trunc_f32.s";
        case Op::i32_trunc_f32_u: return "i32.trunc_f32.u";
        case Op::i32_trunc_f64_s: return "i32.trunc_f64.s";
        case Op::i32_trunc_f64_u: return "i32.trunc_f64.u";
        case Op::i64_extend_i32_s: return "i64.extend_i32.s";
        case Op::i64_extend_i32_u: return "i64.extend_i32.u";
        case Op::i64_trunc_f32_s: return "i64.trunc_f32.s";
        case Op::i64_trunc_f32_u: return "i64.trunc_f32.u";
        case Op::i64_trunc_f64_s: return "i64.trunc_f64.s";
        case Op::i64_trunc_f64_u: return "i64.trunc_f64.u";
        case Op::f32_convert_i32_s: return "f32.convert_i32.s";
        case Op::f32_convert_i32_u: return "f32.convert_i32.u";
        case Op::f32_convert_i64_s: return "f32.convert_i64.s";
        case Op::f32_convert_i64_u: return "f32.convert_i64.u";
        case Op::f32_demote_f64: return "f32.demote_f64";
        case Op::f64_convert_i32_s: return "f64.convert_i32.s";
        case Op::f64_convert_i32_u: return "f64.convert_i32.u";
        case Op::f64_convert_i64_s: return "f64.convert_i64.s";
        case Op::f64_convert_i64_u: return "f64.convert_i64.u";
        case Op::f64_promote_f32: return "f64.promote_f32";
        case Op::i32_reinterpret_f32: return "i32.reinterpret_f32";
        case Op::i64_reinterpret_f64: return "i64.reinterpret_f64";
        case Op::f32_reinterpret_i32: return "f32.reinterpret_i32";
        case Op::f64_reinterpret_i64: return "f64.reinterpret_i64";
        case Op::i32_extend8_s: return "i32.extend8_s";
        case Op::i32_extend16_s: return "i32.extend16_s";
        case Op::i64_extend8_s: return "i64.extend8_s";
        case Op::i64_extend16_s: return "i64.extend16_s";
        case Op::i64_extend32_s: return "i64.extend32_s";
        case Op::i32_trunc_sat_f32_s: return "i32.trunc_sat_f32_s";
        case Op::i32_trunc_sat_f32_u: return "i32.trunc_sat_f32_u";
        case Op::i32_trunc_sat_f64_s: return "i32.trunc_sat_f64_s";
        case Op::i32_trunc_sat_f64_u: return "i32.trunc_sat_f64_u";
        case Op::i64_trunc_sat_f32_s: return "i64.trunc_sat_f32_s";
        case Op::i64_trunc_sat_f32_u: return "i64.trunc_sat_f32_u";
        case Op::i64_trunc_sat_f64_s: return "i64.trunc_sat_f64_s";
        case Op::i64_trunc_sat_f64_u: return "i64.trunc_sat_f64_u";
        case Op::memory_init: return "memory.init";
        case Op::data_drop: return "data.drop";
        case Op::memory_atomic_notify: return "memory.atomic.notify";
        case Op::memory_atomic_wait32: return "memory.atomic.wait32";
        case Op::memory_atomic_wait64: return "memory.atomic.wait64";
        case Op::i32_atomic_load: return "i32.atomic.load";
        case Op::i64_atomic_load: return "i64.atomic.load";
        case Op::i32_atomic_load8_u: return "i32.atomic.load8_u";
        case Op::i32_atomic_load16_u: return "i32.atomic.load16_u";
        case Op::i64_atomic_load8_u: return "i64.atomic.load8_u";
        case Op::i64_atomic_load16_u: return "i64.atomic.load16_u";
        case Op::i64_atomic_load32_u: return "i64.atomic.load32_u";
        case Op::i32_atomic_store: return "i32.atomic.store";
        case Op::i64_atomic_store: return "i64.atomic.store";
        case Op::i32_atomic_store8: return "i32.atomic.store8";
        case Op::i32_atomic_store16: return "i32.atomic.store16";
        case Op::i64_atomic_store8: return "i64.atomic.store8";
        case Op::i64_atomic_store16: return "i64.atomic.store16";
        case Op::i64_atomic_store32: return "i64.atomic.store32";
        case Op::i32_atomic_rmw_add: return "i32.atomic.rmw.add";
        case Op::i64_atomic_rmw_add: return "i64.atomic.rmw.add";
        case Op::i32_atomic_rmw8_add_u: return "i32.atomic.rmw8.add_u";
        case Op::i32_atomic_rmw16_add_u: return "i32.atomic.rmw16.add_u";
        case Op::i64_atomic_rmw8_add_u: return "i64.atomic.rmw8.add_u";
        case Op::i64_atomic_rmw16_add_u: return "i64.atomic.rmw16.add_u";
        case Op::i64_atomic_rmw32_add_u: return "i64.atomic.rmw32.add_u";
        case Op::i32_atomic_rmw_sub: return "i32.atomic.rmw.sub";
        case Op::i64_atomic_rmw_sub: return "i64.atomic.rmw.sub";
        case Op::i32_atomic_rmw8_sub_u: return "i32.atomic.rmw8.sub_u";
        case Op::i32_atomic_rmw16_sub_u: return "i32.atomic.rmw16.sub_u";
        case Op::i64_atomic_rmw8_sub_u: return "i64.atomic.rmw8.sub_u";
        case Op::i64_atomic_rmw16_sub_u: return "i64.atomic.rmw16.sub_u";
        case Op::i64_atomic_rmw32_sub_u: return "i64.atomic.rmw32.sub_u";
        case Op::i32_atomic_rmw_and: return "i32.atomic.rmw.and";
        case Op::i64_atomic_rmw_and: return "i64.atomic.rmw.and";
        case Op::i32_atomic_rmw8_and_u: return "i32.atomic.rmw8.and_u";
        case Op::i32_atomic_rmw16_and_u: return "i32.atomic.rmw16.and_u";
        case Op::i64_atomic_rmw8_and_u: return "i64.atomic.rmw8.and_u";
        case Op::i64_atomic_rmw16_and_u: return "i64.atomic.rmw16.and_u";
        case Op::i64_atomic_rmw32_and_u: return "i64.atomic.rmw32.and_u";
        case Op::i32_atomic_rmw_or: return "i32.atomic.rmw.or";
        case Op::i64_atomic_rmw_or: return "i64.atomic.rmw.or";
        case Op::i32_atomic_rmw8_or_u: return "i32.atomic.rmw8.or_u";
        case Op::i32_atomic_rmw16_or_u: return "i32.atomic.rmw16.or_u";
        case Op::i64_atomic_rmw8_or_u: return "i64.atomic.rmw8.or_u";
        case Op::i64_atomic_rmw16_or_u: return "i64.atomic.rmw16.or_u";
        case Op::i64_atomic_rmw32_or_u: return "i64.atomic.rmw32.or_u";
        case Op::i32_atomic_rmw_xor: return "i32.atomic.rmw.xor";
        case Op::i64_atomic_rmw_xor: return "i64.atomic.rmw.xor";
        case Op::i32_atomic_rmw8_xor_u: return "i32.atomic.rmw8.xor_u";
        case Op::i32_atomic_rmw16_xor_u: return "i32.atomic.rmw16.xor_u";
        case Op::i64_atomic_rmw8_xor_u: return "i64.atomic.rmw8.xor_u";
        case Op::i64_atomic_rmw16_xor_u: return "i64.atomic.rmw16.xor_u";
        case Op::i64_atomic_rmw32_xor_u: return "i64.atomic.rmw32.xor_u";
        case Op::memory_atomic_fence: return "atomic.fence";
        case Op::i32_atomic_rmw_xchg: return "i32.atomic.rmw.xchg";
        case Op::i64_atomic_rmw_xchg: return "i64.atomic.rmw.xchg";
        case Op::i32_atomic_rmw8_xchg_u: return "i32.atomic.rmw8.xchg_u";
        case Op::i32_atomic_rmw16_xchg_u: return "i32.atomic.rmw16.xchg_u";
        case Op::i64_atomic_rmw8_xchg_u: return "i64.atomic.rmw8.xchg_u";
        case Op::i64_atomic_rmw16_xchg_u: return "i64.atomic.rmw16.xchg_u";
        case Op::i64_atomic_rmw32_xchg_u: return "i64.atomic.rmw32.xchg_u";
        case Op::i32_atomic_rmw_cmpxchg: return "i32.atomic.rmw.cmpxchg";
        case Op::i64_atomic_rmw_cmpxchg: return "i64.atomic.rmw.cmpxchg";
        case Op::i32_atomic_rmw8_cmpxchg_u: return "i32.atomic.rmw8.cmpxchg_u";
        case Op::i32_atomic_rmw16_cmpxchg_u: return "i32.atomic.rmw16.cmpxchg_u";
        case Op::i64_atomic_rmw8_cmpxchg_u: return "i64.atomic.rmw8.cmpxchg_u";
        case Op::i64_atomic_rmw16_cmpxchg_u: return "i64.atomic.rmw16.cmpxchg_u";
        case Op::i64_atomic_rmw32_cmpxchg_u: return "i64.atomic.rmw32.cmpxchg_u";
    }
    return "?";
}

auto op_is_known(std::uint8_t byte) noexcept -> bool {
    static constexpr bool kKnown[256] = {
    true , true , true , true , true , true , false, false,
    true , false, true , true , true , true , true , true ,
    true , true , true , true , false, false, false, false,
    false, false, true , true , false, false, false, true ,
    true , true , true , true , true , false, false, false,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , true , true , true ,
    true , true , true , true , true , false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false,
    false, false, false, false, true , false, true , false,   // 0xFC：饱和转换前缀；0xFE：原子前缀
};
    return kKnown[byte];
}

/// 原子访存指令（0xFE 0x10..0x4E）是否是 load 形态（栈 [i32] -> [t]）。
[[nodiscard]] constexpr auto atomic_is_load(Op op) noexcept -> bool {
    const auto sub = static_cast<std::uint16_t>(op) & 0xFFu;
    return static_cast<std::uint16_t>(op) >= 0xFE10 && sub <= 0x16;
}

/// 原子访存指令是否是 store 形态（栈 [i32, t] -> []）。
[[nodiscard]] constexpr auto atomic_is_store(Op op) noexcept -> bool {
    const auto sub = static_cast<std::uint16_t>(op) & 0xFFu;
    return static_cast<std::uint16_t>(op) >= 0xFE10 && sub >= 0x17 && sub <= 0x1D;
}

/// 原子访存指令是否是 cmpxchg 形态（栈 [i32, t, t] -> [t]）。
[[nodiscard]] constexpr auto atomic_is_cmpxchg(Op op) noexcept -> bool {
    const auto raw = static_cast<std::uint16_t>(op);
    return raw >= 0xFE48 && raw <= 0xFE4E;
}

/// 原子访存的访问宽度（字节，1/2/4/8）；**非** 0xFE10..0x4E 的指令返回 0。
///
/// 0x10..0x4E 按 7 条一组重复，组内序号 k 决定"i32 还是 i64"和"访问多宽"。
/// 宽度表 {4,8,1,2,1,2,4} 与类型表 {i32,i64,i32,i32,i64,i64,i64} 对
/// load / store / rmw 三组是同一套（见 types 里的编码注释）。
[[nodiscard]] constexpr auto atomic_kind_index(Op op) noexcept -> std::uint32_t {
    const auto raw = static_cast<std::uint16_t>(op);
    if (raw < 0xFE10 || raw > 0xFE4E) return 0xFFFF'FFFFu;  // 非原子访存
    const auto sub = raw & 0xFFu;
    if (sub <= 0x16) return sub - 0x10;                    // load 组
    if (sub <= 0x1D) return sub - 0x17;                    // store 组
    return (sub - 0x1E) % 7;                               // rmw 组（add/sub/and/or/xor/xchg/cmpxchg）
}

[[nodiscard]] constexpr auto atomic_mem_width(Op op) noexcept -> std::uint32_t {
    const auto k = atomic_kind_index(op);
    if (k == 0xFFFF'FFFFu) return 0;
    constexpr std::uint32_t kWidth[7] = {4, 8, 1, 2, 1, 2, 4};
    return kWidth[k];
}

/// 原子访存的操作数/结果类型：i32 或 i64（与同组序号绑定，不看访问宽度）。
[[nodiscard]] constexpr auto atomic_value_type(Op op) noexcept -> ValType {
    const auto k = atomic_kind_index(op);
    // k ∈ {0,2,3} 是 i32 形态（i32.load / i32.load8 / i32.load16 …），
    // k ∈ {1,4,5,6} 是 i64 形态（i64.load / i64.load8 / i64.load16 / i64.load32 …）。
    if (k == 0 || k == 2 || k == 3) return ValType::i32;
    return ValType::i64;
}

/// 原子访存的自然对齐指数（log2(宽度)）。校验期要求 align **恰好等于** 它
/// （threads 提案：原子访问不允许非对齐提示，见 valid/instructions.rst）。
[[nodiscard]] constexpr auto atomic_natural_align(Op op) noexcept -> std::uint32_t {
    switch (atomic_mem_width(op)) {
        case 1: return 0;
        case 2: return 1;
        case 8: return 3;
        default: return 2;  // 4 字节，以及非原子访存（由调用方保证只在原子路径使用）
    }
}

auto FuncType::to_string() const -> std::string {
    std::string out{"("};
    for (std::size_t i = 0; i < params.size(); ++i) {
        if (i != 0) out += ',';
        out += valtype_name(params[i]);
    }
    out += ") -> ";
    if (results.empty()) {
        out += "()";
    } else if (results.size() == 1) {
        out += valtype_name(results[0]);
    } else {
        out += "(";
        for (std::size_t i = 0; i < results.size(); ++i) {
            if (i != 0) out += ',';
            out += valtype_name(results[i]);
        }
        out += ")";
    }
    return out;
}

}  // namespace cupel::wasm
