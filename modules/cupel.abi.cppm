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
    // —— 宿主资源（§8 标准库映射 / §9 互操作）——
    file_open = 7,     // (i32 path) -> i32 句柄（0 = 打开失败）
    file_write = 8,    // (i32 h, i32 str) -> ()
    file_close = 9,    // (i32 h) -> ()
    file_is_open = 10, // (i32 h) -> i32
    str_size = 11,     // (i32 str) -> i32
    mutex_new = 12,    // () -> i32
    mutex_lock = 13,   // (i32 m) -> ()
    mutex_unlock = 14, // (i32 m) -> ()
    // —— 线性内存堆（§23.5 expected 装箱 / 字符串拼接）——
    alloc = 15,        // (i32 size) -> i32 地址（8 字节对齐，不足时自动 memory.grow）
    // —— 字符串操作：全部由宿主实现，脚本侧只传头部偏移 ——
    str_concat = 16,   // (i32 a, i32 b) -> i32 新串头部
    str_eq = 17,       // (i32 a, i32 b) -> i32 (1/0)
    str_to_i64 = 18,   // (i32 s) -> i64（`as i64` 的失败即运行时错误）
    // —— 内存块搬运（§15.4 sret 与容器扩容）：语义等同 memmove ——
    mem_copy = 19,     // (i32 dst, i32 src, i32 bytes) -> ()
    /// 定点浮点打印（§2.1 插值里的 `(x:.2f)$`）：位数由脚本侧给。
    print_f64_fixed = 20,  // (f64 v, i32 decimals) -> ()
    // —— 托管堆（§5 GC：@managed 的唯一分配来源）——
    /// `@managed` 对象分配：返回载荷地址（4 字节句柄），16 字节对齐。
    /// 第二个实参是 finalizer 的 wasm 函数索引（0 = 没有 finalizer）。
    gc_alloc = 21,        // (i32 size, i32 fin_func) -> i32 handle
    gc_collect = 22,      // () -> ()            显式触发一次标记-清除
    gc_live_bytes = 23,   // () -> i32           当前存活载荷字节
    gc_total_bytes = 24,  // () -> i32           累计分配载荷字节
    gc_count = 25,        // () -> i32           已完成的回收次数
    // —— 并发（§6.2）：v0.3 的执行体是确定性顺序调度，见 §15.4 登记 ——
    /// 进入一个新执行体：保存非 shared 全局的值、重置为初值；返回恢复令牌。
    thread_begin = 26,   // () -> i32
    /// 离开执行体：按令牌恢复非 shared 全局。
    thread_end = 27,     // (i32 token) -> ()
    /// 条件变量等待：ready = 谓词求值结果；0 表示"需要挂起"（顺序执行体下即死锁）。
    cv_wait = 28,        // (i32 cv, i32 ready) -> ()
    cv_notify = 29,      // (i32 cv) -> ()
    // —— 通道（§6.3）：句柄是宿主侧不透明 i32，元素槽固定 8 字节（i64 承载）——
    // 元素宽度统一到 8 字节的原因：导入 ABI 只有标量，环形缓冲区的"一格"必须是定宽，
    // 否则每次收发都要多带一个宽度参数（那等于把类型信息搬到运行期，得不偿失）。
    chan_new = 30,       // (i32 cap) -> i32 handle
    /// 发送：满 / 已关闭时**由运行时自己陷阱**（消息里带原因），脚本侧不接返回值。
    chan_send = 31,      // (i32 h, i64 v) -> ()
    /// 接收：空且未关闭 → 陷阱（v0.3 无法挂起）；空且已关闭 → 返回 0（零值）。
    chan_recv = 32,      // (i32 h) -> i64
    chan_close = 33,     // (i32 h) -> ()
    chan_len = 34,       // (i32 h) -> i32
    chan_cap = 35,       // (i32 h) -> i32
    /// 可接收（缓冲非空，或已关闭——关闭后仍可把残值读完）：select 的分支就绪判定。
    chan_ready = 36,     // (i32 h) -> i32
    /// 可发送（未关闭且未满）：select 发送分支的就绪判定。
    chan_writable = 37,  // (i32 h) -> i32
    /// 已关闭且缓冲已空：`for ch do (v)` 的收尾条件。
    chan_done = 38,      // (i32 h) -> i32
};

/// 导入项总数（下标上限 + 1）。表驱动代码用它定数组长度，避免"加了一行忘了改 7"。
inline constexpr std::size_t kRtCount = static_cast<std::size_t>(Rt::chan_done) + 1;

/// 通道元素槽宽度（字节）。`chan<T>` 的 T 在 v0.3 限定为整数/布尔，
/// 上栈时统一宽度到 i64——见 chan_send/chan_recv 的签名。
inline constexpr std::uint32_t kChanElemBytes = 8;

/// 托管对象头（位于载荷之前，句柄 = 载荷地址）：
///   +0  u32 size      载荷字节
///   +4  u32 mark      标记位（1 = 本轮可达）
///   +8  u32 finalizer finalizer 的 wasm 函数索引（0 = 没有）
///   +12 u32 reserved  保留（对齐到 16 字节）
inline constexpr std::uint32_t kGcHeaderBytes = 16;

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
        case Rt::file_open: return "file_open";
        case Rt::file_write: return "file_write";
        case Rt::file_close: return "file_close";
        case Rt::file_is_open: return "file_is_open";
        case Rt::str_size: return "str_size";
        case Rt::mutex_new: return "mutex_new";
        case Rt::mutex_lock: return "mutex_lock";
        case Rt::mutex_unlock: return "mutex_unlock";
        case Rt::alloc: return "alloc";
        case Rt::str_concat: return "str_concat";
        case Rt::str_eq: return "str_eq";
        case Rt::str_to_i64: return "str_to_i64";
        case Rt::mem_copy: return "mem_copy";
        case Rt::print_f64_fixed: return "print_f64_fixed";
        case Rt::gc_alloc: return "gc_alloc";
        case Rt::gc_collect: return "gc_collect";
        case Rt::gc_live_bytes: return "gc_live_bytes";
        case Rt::gc_total_bytes: return "gc_total_bytes";
        case Rt::gc_count: return "gc_count";
        case Rt::thread_begin: return "thread_begin";
        case Rt::thread_end: return "thread_end";
        case Rt::cv_wait: return "cv_wait";
        case Rt::cv_notify: return "cv_notify";
        case Rt::chan_new: return "chan_new";
        case Rt::chan_send: return "chan_send";
        case Rt::chan_recv: return "chan_recv";
        case Rt::chan_close: return "chan_close";
        case Rt::chan_len: return "chan_len";
        case Rt::chan_cap: return "chan_cap";
        case Rt::chan_ready: return "chan_ready";
        case Rt::chan_writable: return "chan_writable";
        case Rt::chan_done: return "chan_done";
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
        case Rt::print_f64_fixed: return cupel::wasm::FuncType{{V::f64, V::i32}, {}};
        case Rt::print_nl: return cupel::wasm::FuncType{{}, {}};
        // GC：分配收 (size, finalizer)，查询/回收无参返回标量
        case Rt::gc_alloc: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::gc_collect: return cupel::wasm::FuncType{{}, {}};
        case Rt::gc_live_bytes:
        case Rt::gc_total_bytes:
        case Rt::gc_count: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::thread_begin: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::thread_end: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::cv_wait: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::cv_notify: return cupel::wasm::FuncType{{V::i32}, {}};
        // 通道：创建收容量、收发收/给 8 字节槽，查询全是 i32 布尔/长度
        case Rt::chan_new: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::chan_send: return cupel::wasm::FuncType{{V::i32, V::i64}, {}};
        case Rt::chan_recv: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::chan_close: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::chan_len:
        case Rt::chan_cap:
        case Rt::chan_ready:
        case Rt::chan_writable:
        case Rt::chan_done: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        // mutex_new 返回句柄（与 file_open 同形）：宿主分配后把句柄交回脚本
        case Rt::mutex_new: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::file_open: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        // 返回值：is_open / size 给 i32，其余关闭/解锁是纯副作用
        case Rt::file_is_open:
        case Rt::str_size: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::file_close:
        case Rt::mutex_lock:
        case Rt::mutex_unlock: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::file_write: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        // 堆与字符串操作：实参都是线性内存偏移，返回偏移或标量结果
        case Rt::alloc: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_concat:
        case Rt::str_eq: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::str_to_i64: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::mem_copy: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
    }
    return cupel::wasm::FuncType{};
}

/// 线性内存中的字符串头布局：前 4 字节是小端长度。
inline constexpr std::uint32_t kStringLenBytes = 4;

/// `std::expected<T, E>` 的装箱布局（§23.5：一个 bool + 一个联合体）。
/// 脚本侧只持有这 24 字节箱子的地址（i32 句柄），因此 expected 是值语义的标量。
///   +0   u32  flag：1 = 有值，0 = 有错
///   +8   载荷（T 或 E，8 字节对齐，容纳 i64/f64）
///   +16  次要载荷（E 为字符串/标量时用这一格；T 与 E 同时存在时二者各占一格）
inline constexpr std::uint32_t kExpectedFlagOffset = 0;
inline constexpr std::uint32_t kExpectedValueOffset = 8;
inline constexpr std::uint32_t kExpectedErrorOffset = 16;
inline constexpr std::uint32_t kExpectedSize = 24;

}  // namespace cupel::abi
