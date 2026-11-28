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
    gc_alloc = 21,        // (i32 size, i32 fin_func, i32 layout) -> i32 handle
    gc_collect = 22,      // () -> ()            显式触发一次标记-清除
    gc_live_bytes = 23,   // () -> i32           当前存活载荷字节
    gc_total_bytes = 24,  // () -> i32           累计分配载荷字节
    gc_count = 25,        // () -> i32           已完成的回收次数
    // —— 并发（§6.2）：v0.3 的执行体是确定性顺序调度，见 docs/deviations.md 登记 ——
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
    /// `std::after(ms)`：创建一个到点后可接收一次的定时通道（select 超时惯用法）。
    /// 顺序执行体下"等待"表现为就绪检查时睡到截止点（见 docs/deviations.md 的诚实边界）。
    timer_after = 39,    // (i32 ms) -> i32 handle
    /// 整数字符串化（字符串插值 `(x)$` 的非 print 上下文）：分配新串。
    str_from_i64 = 40,   // (i64 v) -> i32 新串头部
    // —— std::map / 字符串切分 / 文件读取（§8：宿主侧有序表与标准库辅助）——
    map_new = 41,        // () -> i32 句柄
    map_size = 42,       // (i32 h) -> i32
    map_add = 43,        // (i32 h, i32 key, i64 delta) -> i64 新值（缺失键先插 0）
    map_get = 44,        // (i32 h, i32 key) -> i64（缺失键先插 0）
    map_key_at = 45,     // (i32 h, i32 i) -> i32 键字符串句柄（按索引顺序）
    map_val_at = 46,     // (i32 h, i32 i) -> i64
    /// `text.split_whitespace()`：把结果 12 字节头（ptr/len/cap）写到给定地址，
    /// 缓冲里是 string 句柄（每个 4 字节）。
    str_split_ws = 47,   // (i32 text, i32 header_addr) -> ()
    /// `File.read_all()`：把整个文件读成新字符串（调用后文件位置回到开头）。
    file_read_all = 48,  // (i32 file) -> i32 string
    /// 字符串三路比较（`< <= > >=`）：-1 / 0 / 1。
    str_cmp = 49,        // (i32 a, i32 b) -> i32
    /// 当前 GC 相位（只读诊断）：0 idle / 1 marking / 2 sweeping。
    gc_phase = 50,             // () -> i32
    /// 已完成且确实与 mutator 重叠执行的回收轮数（异步行为的可观测证据）。
    gc_concurrent_cycles = 51, // () -> i32
    /// 容器深拷贝（§22.11）：dst/src 是 12 字节 vector 头地址。
    /// elem_size 外层元素字节数，nesting 容器嵌套层数（1 = vector<标量>），
    /// scalar_size 最内层标量字节数。
    vector_clone = 52,  // (i32 dst, i32 src, i32 elem_size, i32 nesting, i32 scalar_size) -> ()
    /// 句柄标记（F3 动态栈位图）：把 i32 值原样返回，但让解释器把结果标为"可能是句柄"。
    gc_tag_handle = 53,  // (i32 v) -> i32
    /// 创建协作式执行体（§6.3）：args 缓冲区里是 nargs 个 8 字节槽。
    fiber_new = 54,  // (i32 args, i32 func, i32 nargs, i32 is_thread) -> i32 token
    /// select 等待：cases 缓冲每项 8 字节 [chan:i32, kind:i32(0=recv,1=send)]。
    select_wait = 55,  // (i32 cases, i32 n) -> i32
    /// join：等待 token 对应执行体结束（协作式让出）。
    fiber_join = 56,  // (i32 token) -> i32
    /// 原子 RMW（协作调度下必须单条指令完成，避免 get/set 之间被切换）。
    atomic_rmw = 57,  // (i32 global_index, i64 delta) -> i64 old
    /// 字符串查找：返回字节下标，找不到 -1。
    str_find = 58,     // (i32 hay, i32 needle) -> i64
    /// 字符串截取：start/len 按字节，越界自动截断，返回新串头。
    str_substr = 59,   // (i32 s, i32 start, i32 len) -> i32
    str_starts_with = 60,  // (i32 s, i32 prefix) -> i32
    str_ends_with = 61,    // (i32 s, i32 suffix) -> i32
    str_contains = 62,     // (i32 s, i32 needle) -> i32
    str_replace = 63,      // (i32 s, i32 from, i32 to) -> i32 新串
    /// 去掉首尾空白，返回新串。
    str_trim = 64,        // (i32 s) -> i32
    set_new = 65,         // () -> i32
    set_insert = 66,      // (i32 set, i64 v) -> ()
    set_contains = 67,    // (i32 set, i64 v) -> i32
    set_size = 68,        // (i32 set) -> i32
    set_value_at = 69,    // (i32 set, i32 index) -> i64
    map_contains = 70,    // (i32 map, i32 key_hdr) -> i32
    map_erase = 71,       // (i32 map, i32 key_hdr) -> ()
    map_set = 72,         // (i32 map, i32 key_hdr, i64 v) -> i64（返回写入值）
    vector_clear = 73,    // (i32 vec_hdr) -> ()
    vector_empty = 74,    // (i32 vec_hdr) -> i32
    set_erase = 75,       // (i32 set, i64 v) -> ()
    set_clear = 76,       // (i32 set) -> ()
    str_upper = 77,       // (i32 s) -> i32
    str_lower = 78,       // (i32 s) -> i32
    str_insert = 79,      // (i32 s, i32 pos, i32 text) -> i32
    str_erase = 80,       // (i32 s, i32 pos, i32 len) -> i32
    /// 按分隔符切分：结果 vector<string> 的 12 字节头写入 header_addr。
    str_split_sep = 81,   // (i32 text, i32 sep, i32 header_addr) -> ()
    map_clear = 82,       // (i32 map) -> ()
    /// 脚本 main(args) 的命令行参数：返回 vector<string> 的 12 字节头地址。
    argv_vector = 83,     // () -> i32
    /// 值类型 optional<T> 的装箱：16 字节 [flag:u32, pad, value:i64]。
    optional_new = 84,    // (i64 value) -> i32 handle
    map_clone = 85,       // (i32 map) -> i32 cloned map
    set_clone = 86,       // (i32 set) -> i32 cloned set
    vector_index_of = 87, // (i32 vec, i64 value, i32 esize) -> i64 index/-1
    vector_contains = 88, // (i32 vec, i64 value, i32 esize) -> i32
    vector_reserve = 89,  // (i32 vec_hdr, i32 new_cap, i32 esize) -> ()
    map_get_or = 90,      // (i32 map, i32 key, i64 def) -> i64
    str_from_f64 = 91,    // (f64 v) -> i32 新串头部
    vector_insert = 92,   // (i32 vec, i32 index, i64 value, i32 esize) -> ()
    vector_erase = 93,    // (i32 vec, i32 index, i32 esize) -> ()
    str_repeat = 94,      // (i32 str, i32 count) -> i32
    atomic_wait = 95,     // (i32 global_idx, i64 expected, i32 timeout_ms) -> ()
    atomic_notify = 96,   // (i32 global_idx, i32 count) -> ()
    atomic_exchange = 97, // (i32 gi, i64 v) -> i64 old
    atomic_cas = 98,      // (i32 gi, i64 expected, i64 desired) -> i32
    str_from_i64_hex = 99,   // (i64 v) -> i32
    str_from_f64_prec = 100, // (f64 v, i32 precision) -> i32
    str_pad = 101,           // (i32 str, i32 width, i32 align) -> i32
    vector_reverse = 102,    // (i32 vec, i32 esize) -> ()
    str_rfind = 103,         // (i32 s, i32 needle) -> i64
    atomic_and = 104,        // (i32 gi, i64 v) -> i64 old
    atomic_or = 105,         // (i32 gi, i64 v) -> i64 old
    atomic_xor = 106,        // (i32 gi, i64 v) -> i64 old
    map_keys = 107,          // (i32 map, i32 key_is_i64) -> i32 vector header addr
    map_values = 108,        // (i32 map, i32 kind) -> i32 vector header addr
    vector_swap = 109,       // (i32 hdr_a, i32 hdr_b) -> ()
    vector_assign = 110,     // (i32 vec, i32 n, i64 value, i32 esize) -> ()
    str_find_from = 111,     // (i32 s, i32 needle, i32 start) -> i64
    str_trim_left = 112,     // (i32 s) -> i32
    str_trim_right = 113,    // (i32 s) -> i32
    str_count = 114,         // (i32 s, i32 needle) -> i64
    str_replace_first = 115, // (i32 s, i32 from, i32 to) -> i32
    str_from_i64_bin = 116,  // (i64 v) -> i32
    str_from_i64_oct = 117,  // (i64 v) -> i32
    str_pad_fill = 118,      // (i32 s, i32 width, i32 align, i32 fill) -> i32
    str_from_i64_sign = 119, // (i64 v) -> i32
    str_from_i64_hex_prefix = 120, // (i64 v) -> i32
    str_from_f64_sci = 121,  // (f64 v) -> i32
    set_values = 122,        // (i32 set) -> i32 vector header addr
    str_from_f64_general = 123, // (f64 v) -> i32
    str_from_f64_fixed = 124,   // (f64 v) -> i32
    str_compare = 125,          // (i32 a, i32 b) -> i64
    vector_grow = 126,       // (i32 vec, i32 n, i32 esize) -> ()
    vector_contains_str = 127, // (i32 vec, i32 needle) -> i32
    vector_index_of_str = 128, // (i32 vec, i32 needle) -> i64
    str_split_limit = 129,   // (i32 s, i32 sep, i32 limit, i32 addr) -> ()
    vector_fill = 130,       // (i32 vec, i64 value, i32 esize) -> ()
    str_replace_last = 131,  // (i32 s, i32 from, i32 to) -> i32
    str_find_last_of = 132,  // (i32 s, i32 chars) -> i64
    str_find_first_of = 133, // (i32 s, i32 chars) -> i64
    str_find_first_not_of = 134, // (i32 s, i32 chars) -> i64
    str_find_last_not_of = 135,  // (i32 s, i32 chars) -> i64
    str_from_i64_bin_prefix = 136, // (i64 v) -> i32
    str_from_i64_oct_prefix = 137, // (i64 v) -> i32
    str_from_i64_char = 138,   // (i64 v) -> i32
    fs_exists = 139,           // (i32 path) -> i32
    fs_is_directory = 140,     // (i32 path) -> i32
    fs_current_path = 141,     // () -> i32
    fs_file_size = 142,        // (i32 path) -> i64
    fs_create_directory = 143, // (i32 path) -> i32
    fs_remove = 144,           // (i32 path) -> i32
    fs_read_text = 145,        // (i32 path) -> i32
    fs_write_text = 146,       // (i32 path, i32 text) -> i32
    fs_rename = 147,           // (i32 from, i32 to) -> i32
    fs_copy_file = 148,        // (i32 from, i32 to) -> i32
    env_get = 149,             // (i32 name) -> i32
    env_set = 150,             // (i32 name, i32 value) -> i32
    process_id = 151,          // () -> i64
    process_sleep_ms = 152,    // (i64 ms) -> ()
    time_now_ms = 153,         // () -> i64
    time_unix_ms = 154,        // () -> i64
    fs_read_dir = 155,         // (i32 path, i32 addr) -> ()
    fs_join = 156,             // (i32 a, i32 b) -> i32
    fs_parent = 157,           // (i32 path) -> i32
    fs_filename = 158,         // (i32 path) -> i32
    fs_extension = 159,        // (i32 path) -> i32
    fs_stem = 160,             // (i32 path) -> i32
    fs_absolute = 161,         // (i32 path) -> i32
    fs_is_file = 162,          // (i32 path) -> i32
    fs_relative = 163,         // (i32 path, i32 base) -> i32
    fs_canonical = 164,        // (i32 path) -> i32
    fs_temp_directory = 165,   // () -> i32
    fs_remove_all = 166,       // (i32 path) -> i64
    fs_copy_directory = 167,   // (i32 from, i32 to) -> i32
    fs_create_directories = 168, // (i32 path) -> i32
    fs_hard_link = 169,        // (i32 from, i32 to) -> i32
    fs_resize_file = 170,      // (i32 path, i64 size) -> i32
    fs_last_write_ms = 171,    // (i32 path) -> i64
    fs_is_symlink = 172,       // (i32 path) -> i32
    fs_read_symlink = 173,     // (i32 path) -> i32
    fs_is_empty = 174,         // (i32 path) -> i32
    fs_set_current_path = 175, // (i32 path) -> i32
    net_hostname = 176,        // () -> i32
    fs_read_lines = 177,       // (i32 path, i32 addr) -> ()
    fs_append_text = 178,      // (i32 path, i32 text) -> i32
    fs_write_lines = 179,      // (i32 path, i32 vec) -> i32
    env_names = 180,           // (i32 addr) -> ()
    env_remove = 181,          // (i32 name) -> i32
    env_has = 182,             // (i32 name) -> i32
    // —— 网络映射（§8）：TCP 客户端/服务端 + DNS。句柄 1 起，0/-1 表示无效 ——
    net_resolve = 183,         // (i32 host, i32 addr) -> ()
    net_tcp_connect = 184,     // (i32 host, i64 port) -> i64
    net_tcp_listen = 185,      // (i32 host, i64 port) -> i64
    net_tcp_accept = 186,      // (i64 fd) -> i64
    net_tcp_send = 187,        // (i64 fd, i32 text) -> i64
    net_tcp_recv = 188,        // (i64 fd, i64 max) -> i32（string 句柄）
    net_tcp_close = 189,       // (i64 fd) -> i32
    net_tcp_port = 190,        // (i64 fd) -> i64（getsockname 的实际端口）
    net_poll = 191,            // (i32 fds_vec, i64 timeout_ms) -> i32（就绪 fd 的 vector 头）
    str_to_f64 = 192,          // (i32 s) -> f64（字符串解析，std::to_f64）
    // —— 输出事务（2026-11-26）：让"一次 print/println 的全部片段"成为一次原子写 ——
    // 多 worker 并发打印时，逐片段 print 会交错到单词内部（实测 "worker worker 21"）。
    out_begin = 193,           // () -> ()  取得输出锁（本线程持有期间的 append 直写）
    out_end = 194,             // () -> ()  释放输出锁
    // §5.1 SATB 写屏障：在覆盖一个"可能是 GC 句柄"的槽**之前**调用，
    // 把旧值记进屏障缓冲（并发标记据此保证不丢对象）。参数 = 槽地址 + 字节数。
    gc_barrier = 195,          // (i32 addr, i32 n) -> ()
    thread_detach = 196,       // (i32 token) -> ()      分离线程（§6.3）
    thread_joinable = 197,     // (i32 token) -> i32     还能 join 吗
    thread_id = 198,           // (i32 token) -> i64     线程 id（§6.9）
    thread_current_id = 199,   // () -> i64              当前宿主线程 id
    thread_list = 200,         // () -> i32              线程清单（字符串句柄，§6.9）
    thread_name = 201,         // (i32 token) -> i32     线程名
    thread_set_name = 202,     // (i32 token, i32 str) -> ()
    // §6.1 park/unpark：许可上限 1（Go 语义，unpark 可以先于 park 给"许可"）。
    thread_park = 203,         // (i32 token) -> ()      阻塞当前线程，直到 token 的许可可用
    thread_unpark = 204,       // (i32 token) -> ()      给目标线程一个许可（幂等）
    /// 闭包环境记录（§2.9）：`[code_slot:i32][pad:i32][captures...]`，返回 8 字节对齐的
    /// 记录地址。计入 §22.1 第三本账 `runtime_bytes`（运行时内部对象，不是容器存储）。
    closure_env_new = 205,     // (i32 size) -> i32 记录地址
    // —— std::vector 的其余常用算法（§8）——
    // 元素类型不进入导入签名：`kind` 用一个小整数编码元素的**比较语义**
    // （0 = 有符号整数，1 = 无符号整数/布尔，2 = f64，3 = f32，4 = string 句柄），
    // `esize` 给元素字节宽度。这样 vector<i64>/<i32>/<f64>/<f32>/<bool>/<string>
    // 共用同一组导入，不会为每种元素再长一份 ABI（也就不会漏实现）。
    /// `std::find(v, x)`：命中时返回 optional<i64> 箱（16 字节，载荷 @8 = 下标），
    /// 未命中返回 0（空 optional）。箱子从宿主堆分配，与 `optional_new` 同布局。
    vector_find = 206,    // (i32 vec, i64 needle, i32 esize, i32 kind) -> i32
    /// `std::count(v, x)`：按同一比较语义数出现次数。
    vector_count = 207,   // (i32 vec, i64 needle, i32 esize, i32 kind) -> i64
    /// `std::sum(v)`（整数元素）：按 i64 累加（无符号元素按 u64 位型累加，结果位型一致）。
    vector_sum_i64 = 208, // (i32 vec, i32 esize, i32 kind) -> i64
    /// `std::sum(v)`（浮点元素）：按 f64 累加（f32 元素先提升）。
    vector_sum_f64 = 209, // (i32 vec, i32 esize, i32 kind) -> f64
    /// `std::min_element` / `std::max_element`：返回 optional<T> 箱（载荷按元素位型存），
    /// 空容器返回 0。want_max = 0 取最小、1 取最大；相同元素取**第一个**。
    vector_min_max = 210, // (i32 vec, i32 esize, i32 kind, i32 want_max) -> i32
    /// `std::unique(v)`：就地相邻去重（保留每段第一个），返回去重后的新长度。
    vector_unique = 211,  // (i32 vec, i32 esize, i32 kind) -> i64
    /// `std::take(v, n)`：把 [0, min(max(n,0), len)) 的**元素拷贝**写进 dst_hdr 的 12 字节头。
    /// 结果是新 vector（新缓冲），不是零拷贝视图。
    vector_take = 212,    // (i32 vec, i64 n, i32 esize, i32 dst_hdr) -> ()
    /// `std::skip(v, n)`：同样的拷贝语义，从下标 min(max(n,0), len) 开始取到末尾。
    vector_skip = 213,    // (i32 vec, i64 n, i32 esize, i32 dst_hdr) -> ()
    // —— `static` 局部的一次性初始化（§22.3.1 第 6 条，C++11 magic statics）——
    // guard 是**另一个 wasm 全局**（i32）：0 = 未初始化 / 1 = 正在初始化 / 2 = 完成。
    // 状态机放在运行时而不是 wasm 侧，原因：等待需要跨线程阻塞/协作让出，
    // 脚本子集没有可移植的 futex 语义（且要让出必须回退 pc 重放导入，见 interp）。
    /// (i32 guard_gi) -> i32：1 = 本调用者负责初始化；0 = 已完成（等待到 2 才返回）。
    once_begin = 214,
    /// (i32 guard_gi) -> ()：写 2（release）+ 唤醒等待方。由初始化者求值完初值后调用。
    once_end = 215,
    // 初值失败后的回滚入口 `once_abort` 属于本组，但编号是 219（号段冻结，只能追加）——
    // 声明在枚举末尾，见那里的注释。
    // —— §22.1 第三本账：运行时内部对象专用分配 ——
    /// (i32 size) -> i32：在宿主堆上分配一块**运行时内部对象**的载荷（无对象头、
    /// 不被 GC 扫描），并把 size 累加进 `stats_runtime_bytes`（累计语义，与
    /// `runtime_bytes` 一致）。与 `alloc` 的区别**只在记账口径**：`alloc` 记第二本账
    /// `storage_bytes`（容器/字符串存储），本入口记第三本账 `runtime_bytes`。
    /// 当前使用方（lower 侧全部「脚本不持有地址」的内部表示对象）：
    ///   `expected<T,E>` 的 24 字节箱子（§23.5，`emit_expected_box`）、`std::error` 的
    ///   16 字节块（`emit_error_object`）、throw 用户类型载荷箱、fiber / `thread::spawn`
    ///   的实参缓冲（`nargs×8`）、`select` 的等待表（`branches×8`）。
    /// 记账走 `note_runtime_alloc`：累计与 `runtime_live_bytes`（当前占用）**同时**加——
    /// 它们 v0.1 不回收，与闭包环境 / optional 箱子同策略。
    alloc_runtime = 216,  // (i32 size) -> i32
    // —— §6.9 线程剩余 API：协作式取消 + entersyscall 申报 ——
    /// (i32 token) -> ()：置目标线程的**取消标志**（幂等）。目标线程在解释器主循环的
    /// 取消检查点（每 32 条指令一次）看到标志后，以 `E_RT_0408 rt_thread_cancelled`
    /// 结束本次 `run()`/`invoke()`；`join()` 照常返回（不挂死、槽位不泄漏）。
    /// 取消是**协作式**的：阻塞在宿主调用里的线程要等该调用返回才生效（§6.9）。
    thread_cancel = 217,
    /// (i32 token) -> ()：声明**当前线程**进入系统调用（Go 的 `entersyscall`）。
    /// 申报面向"紧随其后的那一次宿主导入调用"：该调用期间本线程不参与世界停止
    /// （STW）的停车协议（它承诺不碰线性内存/GC 对象）；调用返回即 `leavesyscall`，
    /// 先补一次停车应答再回到解释器循环。参数 token 只提供 API 形状（与
    /// `thread_park` 一致：动作作用于当前线程；线程自己的 token 在 spawn 返回前不可得）。
    thread_blocking = 218,
    // —— `static` 局部的初始化失败回滚（§22.3.1 第 6 条）——
    // 语义上属于 214/215 那一组，但 ABI 编号一经发布即冻结，新入口只能往后追加。
    /// (i32 guard_gi) -> ()：初值求值**失败**（throw / 栈展开）时把 guard 从 1 回滚到 0
    /// 并唤醒等待方，允许**下一次**进入重试——对齐 C++ 的 `__cxa_guard_abort`。
    /// 由 lowering 在初值的 `catch_all_ref` 清理块里调用，随后 `throw_ref` 原样重抛；
    /// 只做 1→0 的 CAS（若已被别人推进就不动），所以不会出现"两个赢家同时重试"。
    once_abort = 219,
    // —— §22.1 第一本账：**用户语义账**的专用分配入口 ——
    /// (i32 size, i32 fin, i32 layout) -> i32：分配**带对象头**的用户图类型对象载荷。
    /// 与 `gc_alloc` 走同一个 GC 堆（对象头 = 16 字节 `abi::kGcHeaderBytes`，载荷被
    /// GC 扫描/回收），区别只在**记账**：本入口把载荷字节累加进 `graph_bytes`
    /// （用户语义账），而 `gc_alloc` 是 GC 的原始分配原语、不写任何"用户账"。
    ///
    /// 语义边界（§22.1 I1：同一个对象只能有一种清理机制）：
    ///   - `std::make_unique<T>` **自己**是对象的静态终点（作用域出口调用 T 的析构），
    ///     因此这里 `fin` 传 0——GC 回收点不再调用第二次析构；
    ///   - lower 的 `@managed` 构造点（T 是图类型、变量里存 4 字节句柄）传真实的
    ///     析构索引 `fin`，销毁终点是 GC（§22.6），与 `gc_alloc` 完全一致。
    /// `layout` 是 `cupel.gcmap` 的 layout id（0 = 保守扫描整块载荷）。
    alloc_graph = 220,
    // —— §22.3.1 第 6 条：`static` 局部的退出期逆序析构登记 ——
    /// (i32 slot_addr, i32 dtor_fn) -> ()：首次初始化**成功后**把"静态槽地址 +
    /// 析构函数索引"压进本实例的初始化顺序栈（运行期在 `SharedState` 上，见
    /// `Vm::finalize_statics`）。`_start` 正常返回后 / trap 收口时按 **LIFO** 调用。
    static_register = 221,
};

/// 导入项总数（下标上限 + 1）。表驱动代码用它定数组长度，避免"加了一行忘了改 7"。
// 必须是**枚举值最大者**的 +1：lower 的 needed_ 数组按它开大小，
// 新增 Rt 忘记同步会直接越界（Debug 下 assert，Release 下写坏内存）。
// 目前最大枚举值 = 最后声明的 `static_register = 221`；将来追加更大的编号时要同步这里。
inline constexpr std::size_t kRtCount = static_cast<std::size_t>(Rt::static_register) + 1;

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
        case Rt::alloc_runtime: return "alloc_runtime";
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
        case Rt::timer_after: return "timer_after";
        case Rt::str_from_i64: return "str_from_i64";
        case Rt::map_new: return "map_new";
        case Rt::map_size: return "map_size";
        case Rt::map_add: return "map_add";
        case Rt::map_get: return "map_get";
        case Rt::map_key_at: return "map_key_at";
        case Rt::map_val_at: return "map_val_at";
        case Rt::str_split_ws: return "str_split_ws";
        case Rt::file_read_all: return "file_read_all";
        case Rt::str_cmp: return "str_cmp";
        case Rt::gc_phase: return "gc_phase";
        case Rt::gc_concurrent_cycles: return "gc_concurrent_cycles";
        case Rt::vector_clone: return "vector_clone";
        case Rt::gc_tag_handle: return "gc_tag_handle";
        case Rt::fiber_new: return "fiber_new";
        case Rt::select_wait: return "select_wait";
        case Rt::fiber_join: return "fiber_join";
        case Rt::atomic_rmw: return "atomic_rmw";
        case Rt::str_find: return "str_find";
        case Rt::str_substr: return "str_substr";
        case Rt::str_starts_with: return "str_starts_with";
        case Rt::str_ends_with: return "str_ends_with";
        case Rt::str_contains: return "str_contains";
        case Rt::str_replace: return "str_replace";
        case Rt::str_trim: return "str_trim";
        case Rt::set_new: return "set_new";
        case Rt::set_insert: return "set_insert";
        case Rt::set_contains: return "set_contains";
        case Rt::set_size: return "set_size";
        case Rt::set_value_at: return "set_value_at";
        case Rt::map_contains: return "map_contains";
        case Rt::map_erase: return "map_erase";
        case Rt::map_set: return "map_set";
        case Rt::vector_clear: return "vector_clear";
        case Rt::vector_empty: return "vector_empty";
        case Rt::set_erase: return "set_erase";
        case Rt::set_clear: return "set_clear";
        case Rt::str_upper: return "str_upper";
        case Rt::str_lower: return "str_lower";
        case Rt::str_insert: return "str_insert";
        case Rt::str_erase: return "str_erase";
        case Rt::str_split_sep: return "str_split_sep";
        case Rt::map_clear: return "map_clear";
        case Rt::argv_vector: return "argv_vector";
        case Rt::optional_new: return "optional_new";
        case Rt::map_clone: return "map_clone";
        case Rt::set_clone: return "set_clone";
        case Rt::vector_index_of: return "vector_index_of";
        case Rt::vector_contains: return "vector_contains";
        case Rt::vector_reserve: return "vector_reserve";
        case Rt::map_get_or: return "map_get_or";
        case Rt::str_from_f64: return "str_from_f64";
        case Rt::vector_insert: return "vector_insert";
        case Rt::vector_erase: return "vector_erase";
        case Rt::str_repeat: return "str_repeat";
        case Rt::atomic_wait: return "atomic_wait";
        case Rt::atomic_notify: return "atomic_notify";
        case Rt::atomic_exchange: return "atomic_exchange";
        case Rt::atomic_cas: return "atomic_cas";
        case Rt::str_from_i64_hex: return "str_from_i64_hex";
        case Rt::str_from_f64_prec: return "str_from_f64_prec";
        case Rt::str_pad: return "str_pad";
        case Rt::vector_reverse: return "vector_reverse";
        case Rt::str_rfind: return "str_rfind";
        case Rt::atomic_and: return "atomic_and";
        case Rt::atomic_or: return "atomic_or";
        case Rt::atomic_xor: return "atomic_xor";
        case Rt::map_keys: return "map_keys";
        case Rt::map_values: return "map_values";
        case Rt::vector_swap: return "vector_swap";
        case Rt::vector_assign: return "vector_assign";
        case Rt::str_find_from: return "str_find_from";
        case Rt::str_trim_left: return "str_trim_left";
        case Rt::str_trim_right: return "str_trim_right";
        case Rt::str_count: return "str_count";
        case Rt::str_replace_first: return "str_replace_first";
        case Rt::str_from_i64_bin: return "str_from_i64_bin";
        case Rt::str_from_i64_oct: return "str_from_i64_oct";
        case Rt::str_pad_fill: return "str_pad_fill";
        case Rt::str_from_i64_sign: return "str_from_i64_sign";
        case Rt::str_from_i64_hex_prefix: return "str_from_i64_hex_prefix";
        case Rt::str_from_f64_sci: return "str_from_f64_sci";
        case Rt::set_values: return "set_values";
        case Rt::str_from_f64_general: return "str_from_f64_general";
        case Rt::str_from_f64_fixed: return "str_from_f64_fixed";
        case Rt::str_compare: return "str_compare";
        case Rt::vector_grow: return "vector_grow";
        case Rt::vector_contains_str: return "vector_contains_str";
        case Rt::vector_index_of_str: return "vector_index_of_str";
        case Rt::str_split_limit: return "str_split_limit";
        case Rt::vector_fill: return "vector_fill";
        case Rt::str_replace_last: return "str_replace_last";
        case Rt::str_find_last_of: return "str_find_last_of";
        case Rt::str_find_first_of: return "str_find_first_of";
        case Rt::str_find_first_not_of: return "str_find_first_not_of";
        case Rt::str_find_last_not_of: return "str_find_last_not_of";
        case Rt::str_from_i64_bin_prefix: return "str_from_i64_bin_prefix";
        case Rt::str_from_i64_oct_prefix: return "str_from_i64_oct_prefix";
        case Rt::str_from_i64_char: return "str_from_i64_char";
        case Rt::fs_exists: return "fs_exists";
        case Rt::fs_is_directory: return "fs_is_directory";
        case Rt::fs_current_path: return "fs_current_path";
        case Rt::fs_file_size: return "fs_file_size";
        case Rt::fs_create_directory: return "fs_create_directory";
        case Rt::fs_remove: return "fs_remove";
        case Rt::fs_read_text: return "fs_read_text";
        case Rt::fs_write_text: return "fs_write_text";
        case Rt::fs_rename: return "fs_rename";
        case Rt::fs_copy_file: return "fs_copy_file";
        case Rt::env_get: return "env_get";
        case Rt::env_set: return "env_set";
        case Rt::process_id: return "process_id";
        case Rt::process_sleep_ms: return "process_sleep_ms";
        case Rt::time_now_ms: return "time_now_ms";
        case Rt::time_unix_ms: return "time_unix_ms";
        case Rt::fs_read_dir: return "fs_read_dir";
        case Rt::fs_join: return "fs_join";
        case Rt::fs_parent: return "fs_parent";
        case Rt::fs_filename: return "fs_filename";
        case Rt::fs_extension: return "fs_extension";
        case Rt::fs_stem: return "fs_stem";
        case Rt::fs_absolute: return "fs_absolute";
        case Rt::fs_is_file: return "fs_is_file";
        case Rt::fs_relative: return "fs_relative";
        case Rt::fs_canonical: return "fs_canonical";
        case Rt::fs_temp_directory: return "fs_temp_directory";
        case Rt::fs_remove_all: return "fs_remove_all";
        case Rt::fs_copy_directory: return "fs_copy_directory";
        case Rt::fs_create_directories: return "fs_create_directories";
        case Rt::fs_hard_link: return "fs_hard_link";
        case Rt::fs_resize_file: return "fs_resize_file";
        case Rt::fs_last_write_ms: return "fs_last_write_ms";
        case Rt::fs_is_symlink: return "fs_is_symlink";
        case Rt::fs_read_symlink: return "fs_read_symlink";
        case Rt::fs_is_empty: return "fs_is_empty";
        case Rt::fs_set_current_path: return "fs_set_current_path";
        case Rt::net_hostname: return "net_hostname";
        case Rt::fs_read_lines: return "fs_read_lines";
        case Rt::fs_append_text: return "fs_append_text";
        case Rt::fs_write_lines: return "fs_write_lines";
        case Rt::env_names: return "env_names";
        case Rt::net_resolve: return "net_resolve";
        case Rt::net_tcp_connect: return "net_tcp_connect";
        case Rt::net_tcp_listen: return "net_tcp_listen";
        case Rt::net_tcp_accept: return "net_tcp_accept";
        case Rt::net_tcp_send: return "net_tcp_send";
        case Rt::net_tcp_recv: return "net_tcp_recv";
        case Rt::net_tcp_close: return "net_tcp_close";
        case Rt::net_tcp_port: return "net_tcp_port";
        case Rt::net_poll: return "net_poll";
        case Rt::str_to_f64: return "str_to_f64";
        case Rt::out_begin: return "out_begin";
        case Rt::out_end: return "out_end";
        case Rt::gc_barrier: return "gc_barrier";
        case Rt::thread_detach: return "thread_detach";
        case Rt::thread_joinable: return "thread_joinable";
        case Rt::thread_id: return "thread_id";
        case Rt::thread_current_id: return "thread_current_id";
        case Rt::thread_list: return "thread_list";
        case Rt::thread_name: return "thread_name";
        case Rt::thread_set_name: return "thread_set_name";
        case Rt::thread_park: return "thread_park";
        case Rt::thread_unpark: return "thread_unpark";
        case Rt::thread_cancel: return "thread_cancel";
        case Rt::thread_blocking: return "thread_blocking";
        case Rt::closure_env_new: return "closure_env_new";
        case Rt::vector_find: return "vector_find";
        case Rt::vector_count: return "vector_count";
        case Rt::vector_sum_i64: return "vector_sum_i64";
        case Rt::vector_sum_f64: return "vector_sum_f64";
        case Rt::vector_min_max: return "vector_min_max";
        case Rt::vector_unique: return "vector_unique";
        case Rt::vector_take: return "vector_take";
        case Rt::vector_skip: return "vector_skip";
        case Rt::env_remove: return "env_remove";
        case Rt::env_has: return "env_has";
        case Rt::once_begin: return "once_begin";
        case Rt::once_end: return "once_end";
        case Rt::once_abort: return "once_abort";
        case Rt::alloc_graph: return "alloc_graph";
        case Rt::static_register: return "static_register";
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
        case Rt::gc_alloc: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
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
        case Rt::timer_after: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_from_i64: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::map_new: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::map_size: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::map_add: return cupel::wasm::FuncType{{V::i32, V::i32, V::i64}, {V::i64}};
        case Rt::map_get: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::map_key_at: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::map_val_at: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_split_ws: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::file_read_all: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_cmp: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::gc_phase: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::gc_concurrent_cycles: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::vector_clone:
            return cupel::wasm::FuncType{{V::i32, V::i32, V::i32, V::i32, V::i32}, {}};
        case Rt::gc_tag_handle: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fiber_new: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::select_wait: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fiber_join: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::atomic_rmw: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::str_find: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_substr: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_starts_with: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::str_ends_with: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::str_contains: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::str_replace: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_trim: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::set_new: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::set_insert: return cupel::wasm::FuncType{{V::i32, V::i64}, {}};
        case Rt::set_contains: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i32}};
        case Rt::set_size: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::set_value_at: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::map_contains: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::map_erase: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::map_set: return cupel::wasm::FuncType{{V::i32, V::i32, V::i64}, {V::i64}};
        case Rt::vector_clear: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::vector_empty: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::set_erase: return cupel::wasm::FuncType{{V::i32, V::i64}, {}};
        case Rt::set_clear: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::str_upper: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_lower: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_insert: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_erase: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_split_sep: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
        case Rt::map_clear: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::argv_vector: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::optional_new: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::map_clone: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::set_clone: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::vector_index_of: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32}, {V::i64}};
        case Rt::vector_contains: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32}, {V::i32}};
        case Rt::vector_reserve: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
        case Rt::map_get_or: return cupel::wasm::FuncType{{V::i32, V::i32, V::i64}, {V::i64}};
        case Rt::str_from_f64: return cupel::wasm::FuncType{{V::f64}, {V::i32}};
        case Rt::vector_insert: return cupel::wasm::FuncType{{V::i32, V::i32, V::i64, V::i32}, {}};
        case Rt::vector_erase: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
        case Rt::str_repeat: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::atomic_wait: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32}, {}};
        case Rt::atomic_notify: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::atomic_exchange: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::atomic_cas: return cupel::wasm::FuncType{{V::i32, V::i64, V::i64}, {V::i32}};
        case Rt::str_from_i64_hex: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_f64_prec: return cupel::wasm::FuncType{{V::f64, V::i32}, {V::i32}};
        case Rt::str_pad: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::vector_reverse: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::str_rfind: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::atomic_and: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::atomic_or: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::atomic_xor: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::map_keys: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::map_values: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::vector_swap: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::vector_assign: return cupel::wasm::FuncType{{V::i32, V::i32, V::i64, V::i32}, {}};
        case Rt::str_find_from: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i64}};
        case Rt::str_trim_left: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_trim_right: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_count: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_replace_first: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_from_i64_bin: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_i64_oct: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_pad_fill: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_from_i64_sign: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_i64_hex_prefix: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_f64_sci: return cupel::wasm::FuncType{{V::f64}, {V::i32}};
        case Rt::set_values: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_from_f64_general: return cupel::wasm::FuncType{{V::f64}, {V::i32}};
        case Rt::str_from_f64_fixed: return cupel::wasm::FuncType{{V::f64}, {V::i32}};
        case Rt::str_compare: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::vector_grow: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
        case Rt::vector_contains_str: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::vector_index_of_str: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_split_limit: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32, V::i32}, {}};
        case Rt::vector_fill: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32}, {}};
        case Rt::str_replace_last: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::str_find_last_of: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_find_first_of: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_find_first_not_of: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_find_last_not_of: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i64}};
        case Rt::str_from_i64_bin_prefix: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_i64_oct_prefix: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::str_from_i64_char: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::fs_exists: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_is_directory: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_current_path: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::fs_file_size: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::fs_create_directory: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_remove: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_read_text: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_write_text: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_rename: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_copy_file: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::env_get: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::env_set: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::process_id: return cupel::wasm::FuncType{{}, {V::i64}};
        case Rt::process_sleep_ms: return cupel::wasm::FuncType{{V::i64}, {}};
        case Rt::time_now_ms: return cupel::wasm::FuncType{{}, {V::i64}};
        case Rt::time_unix_ms: return cupel::wasm::FuncType{{}, {V::i64}};
        case Rt::fs_read_dir: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::fs_join: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_parent: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_filename: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_extension: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_stem: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_absolute: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_is_file: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_relative: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_canonical: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_temp_directory: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::fs_remove_all: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::fs_copy_directory: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_create_directories: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_hard_link: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_resize_file: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i32}};
        case Rt::fs_last_write_ms: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::fs_is_symlink: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_read_symlink: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_is_empty: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::fs_set_current_path: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::net_hostname: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::fs_read_lines: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::fs_append_text: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::fs_write_lines: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::env_names: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::net_resolve: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::net_tcp_connect:
        case Rt::net_tcp_listen: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i64}};
        case Rt::net_tcp_accept: return cupel::wasm::FuncType{{V::i64}, {V::i64}};
        case Rt::net_tcp_send: return cupel::wasm::FuncType{{V::i64, V::i32}, {V::i64}};
        case Rt::net_tcp_recv: return cupel::wasm::FuncType{{V::i64, V::i64}, {V::i32}};
        case Rt::net_tcp_close: return cupel::wasm::FuncType{{V::i64}, {V::i32}};
        case Rt::net_tcp_port: return cupel::wasm::FuncType{{V::i64}, {V::i64}};
        case Rt::net_poll: return cupel::wasm::FuncType{{V::i32, V::i64}, {V::i32}};
        case Rt::str_to_f64: return cupel::wasm::FuncType{{V::i32}, {V::f64}};
        case Rt::out_begin:
        case Rt::out_end: return cupel::wasm::FuncType{{}, {}};
        case Rt::gc_barrier: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::thread_detach: return cupel::wasm::FuncType{{V::i32}, {}};
        case Rt::thread_joinable: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::thread_id: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::thread_current_id: return cupel::wasm::FuncType{{}, {V::i64}};
        case Rt::thread_list: return cupel::wasm::FuncType{{}, {V::i32}};
        case Rt::thread_name: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::thread_set_name: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
        case Rt::thread_park:
        case Rt::thread_unpark:
        case Rt::thread_cancel:
        case Rt::thread_blocking: return cupel::wasm::FuncType{{V::i32}, {}};
        // 闭包环境记录：分配 size 字节（8 字节对齐），返回记录地址。
        case Rt::closure_env_new: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        // vector 算法：kind 编码比较语义（0 有符号 / 1 无符号或布尔 / 2 f64 / 3 f32 / 4 string）
        case Rt::vector_find: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32, V::i32}, {V::i32}};
        case Rt::vector_count: return cupel::wasm::FuncType{{V::i32, V::i64, V::i32, V::i32}, {V::i64}};
        case Rt::vector_sum_i64: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i64}};
        case Rt::vector_sum_f64: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::f64}};
        case Rt::vector_min_max:
            return cupel::wasm::FuncType{{V::i32, V::i32, V::i32, V::i32}, {V::i32}};
        case Rt::vector_unique: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i64}};
        case Rt::vector_take:
        case Rt::vector_skip:
            return cupel::wasm::FuncType{{V::i32, V::i64, V::i32, V::i32}, {}};
        case Rt::env_remove: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::env_has: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        // static 局部一次性初始化：guard 是共享全局下标，i32 状态机在运行时里。
        case Rt::once_begin: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::once_end:
        case Rt::once_abort: return cupel::wasm::FuncType{{V::i32}, {}};
        // 用户语义账分配：与 gc_alloc 同形（size, finalizer, layout），另记 graph_bytes。
        case Rt::alloc_graph: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {V::i32}};
        // 退出期析构登记：静态槽地址 + 析构函数索引。
        case Rt::static_register: return cupel::wasm::FuncType{{V::i32, V::i32}, {}};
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
        case Rt::alloc:
        case Rt::alloc_runtime: return cupel::wasm::FuncType{{V::i32}, {V::i32}};
        case Rt::str_concat:
        case Rt::str_eq: return cupel::wasm::FuncType{{V::i32, V::i32}, {V::i32}};
        case Rt::str_to_i64: return cupel::wasm::FuncType{{V::i32}, {V::i64}};
        case Rt::mem_copy: return cupel::wasm::FuncType{{V::i32, V::i32, V::i32}, {}};
    }
    return cupel::wasm::FuncType{};
}

/// 线性内存中的字符串头布局：前 4 字节是小端长度。
inline constexpr std::uint32_t kStringLenBytes = 4;

// ————————————————————————————————————————————————————————————————————————
// 宿主互操作（§9）：注册表的**描述部分**
//
// 只描述"形状"，不含实现：sema 用它在编译期做类型检查，lower 用它发 import，
// interp 用它判断"这个导入该不该存在"。可调用部分在 cupel.interop（宿主侧）。
// 分成两半是依赖图的要求：interop 在 interp 之上，前端**不能**反向依赖它。
// ————————————————————————————————————————————————————————————————————————

/// 宿主与脚本之间唯一的标量公约（§9.3 的 inline 路径只走这几类）。
enum class Scalar : std::uint8_t { i32 = 0, i64, f64, boolean, string, callback, handle };

[[nodiscard]] constexpr auto scalar_name(Scalar s) noexcept -> std::string_view {
    switch (s) {
        case Scalar::i32: return "i32";
        case Scalar::i64: return "i64";
        case Scalar::f64: return "f64";
        case Scalar::boolean: return "bool";
        case Scalar::string: return "string";
        case Scalar::callback: return "callback";
        case Scalar::handle: return "handle";
    }
    return "?";
}

[[nodiscard]] constexpr auto scalar_bytes(Scalar s) noexcept -> std::uint32_t {
    switch (s) {
        case Scalar::i32:
        case Scalar::boolean:
        case Scalar::string: return 4;
        case Scalar::callback: return 4;
        case Scalar::handle: return 4;
        case Scalar::i64:
        case Scalar::f64: return 8;
    }
    return 4;
}

/// 一个被注册的宿主符号：自由函数或常量。
///
/// **同名重载**（§9）：同一模块内 `name` 可以重复出现，只要形参签名不同。
/// 脚本侧按实参类型/个数据在编译期选出唯一一条，调用点因此不需要任何反射。
struct HostSymbol {
    /// 脚本侧可见的名字（`mod::fmt` 里的 `fmt`）。可以重复 = 重载。
    std::string name{};
    /// 模块内**唯一**的链接名：wasm import 的 field，也是宿主 thunk 表的键。
    /// - 非重载符号：等于 `name`（既有宿主代码与 wasm 产物逐字节不变）；
    /// - 重载符号：注册结束时由 `ModuleBuilder` 生成为 `名字$(形参签名)`，例如
    ///   `fmt$(i64)` / `fmt$(string)`。脚本侧**看不到**这个名字。
    /// 手写 schema 可以留空，消费者会退回 `name`（见 `link_name_of`）。
    std::string link_name{};
    bool is_constant{false};
    /// 宿主类型构造：脚本侧 `mod::Point(...)` 的结果是 `host_object` 句柄。
    bool is_constructor{false};
    /// 构造函数所属的宿主类名（`Point`）；其余符号为空。
    std::string class_name{};
    std::vector<Scalar> params{};
    /// 结果形状（§9.4 多返回值）：空 = void，1 个 = 单标量，2 个 = `std::pair<A,B>`
    /// 载体。**顺序即脚本侧 first/second 的顺序**，也即 wasm multi-value 的结果顺序。
    /// 类型只在 schema 里出现一次：lower 据此发导入签名，sema 据此定调用点类型，
    /// 不得再由宿主 thunk 自己"约定"一遍（那是静默截断的来源）。
    std::vector<Scalar> results{};
    /// 常量的位模式（按 `results[0]` 解释；i64/f64 用满 64 位）。
    std::uint64_t const_bits{0};
};

/// 符号实际使用的链接名：手写 schema 没填 `link_name` 时退回 `name`。
[[nodiscard]] inline auto link_name_of(const HostSymbol& sym) noexcept -> std::string_view {
    return sym.link_name.empty() ? std::string_view{sym.name} : std::string_view{sym.link_name};
}

struct HostClassField {
    std::string name{};
    Scalar type{Scalar::i32};
};

/// 宿主类（§9.3 handle 路径）：字段/方法都摊平成符号（`Point.norm` 等），
/// 运行时按 1 起的对象句柄访问。
struct HostClass {
    std::string name{};
    std::vector<HostClassField> fields{};
};

struct HostModuleDesc {
    std::string name{};  ///< 脚本侧前缀：`import cpp.<name>;` 之后写 `<name>::f(...)`
    std::vector<HostSymbol> symbols{};
    std::vector<HostClass> classes{};
};

/// 一个 VM 实例可见的全部宿主符号（由 HostRegistry 生成的只读视图）。
struct HostSchema {
    std::vector<HostModuleDesc> modules{};

    [[nodiscard]] auto find_module(std::string_view name) const -> const HostModuleDesc* {
        for (const auto& m : modules) {
            if (m.name == name) return &m;
        }
        return nullptr;
    }

    /// `"mod::name"` → 第一条同名符号（没有 `::` 或找不到都返回 nullptr）。
    ///
    /// 只适用于「唯一名字」的上下文（常量、字段 getter/setter、类名）。
    /// **调用点必须用 `find_all`**：同名重载时这里只返回注册顺序中的第一条，
    /// 直接拿它做决议就是"静默选第一个"。
    [[nodiscard]] auto find(std::string_view qualified) const -> const HostSymbol* {
        const auto pos = qualified.find("::");
        if (pos == std::string_view::npos) return nullptr;
        const auto* m = find_module(qualified.substr(0, pos));
        if (m == nullptr) return nullptr;
        const auto sym = qualified.substr(pos + 2);
        for (const auto& s : m->symbols) {
            if (s.name == sym) return &s;
        }
        return nullptr;
    }

    /// `"mod::name"` → **全部**同名符号（注册顺序）。宿主重载决议的入口（§9）。
    [[nodiscard]] auto find_all(std::string_view qualified) const
        -> std::vector<const HostSymbol*> {
        std::vector<const HostSymbol*> out{};
        const auto pos = qualified.find("::");
        if (pos == std::string_view::npos) return out;
        const auto* m = find_module(qualified.substr(0, pos));
        if (m == nullptr) return out;
        const auto sym = qualified.substr(pos + 2);
        for (const auto& s : m->symbols) {
            if (s.name == sym) out.push_back(&s);
        }
        return out;
    }

    /// 模块内唯一链接名 → 符号。wasm import 的 field 与宿主 thunk 表的键都用它；
    /// 非重载符号的链接名等于脚本名，因此既有的 `find` 语义不受影响。
    [[nodiscard]] auto find_link(std::string_view module, std::string_view link) const
        -> const HostSymbol* {
        const auto* m = find_module(module);
        if (m == nullptr) return nullptr;
        for (const auto& s : m->symbols) {
            if (link_name_of(s) == link) return &s;
        }
        return nullptr;
    }

    /// `"mod::Class"` → 宿主类描述（没有 `::` 或找不到返回 nullptr）。
    [[nodiscard]] auto find_class(std::string_view qualified) const -> const HostClass* {
        const auto pos = qualified.find("::");
        if (pos == std::string_view::npos) return nullptr;
        const auto* m = find_module(qualified.substr(0, pos));
        if (m == nullptr) return nullptr;
        const auto cls = qualified.substr(pos + 2);
        for (const auto& c : m->classes) {
            if (c.name == cls) return &c;
        }
        return nullptr;
    }

    /// wasm import 的模块名：`cpp.<mod>`（脚本侧写 `import cpp.<mod>;`）
    [[nodiscard]] static auto import_module(std::string_view mod) -> std::string {
        std::string out{"cpp."};
        out += mod;
        return out;
    }
};

/// 宿主分发：把实参位模式交给宿主实现，返回结果位模式。
/// 参数顺序与 `HostSymbol::params` 一致；结果顺序与 `HostSymbol::results` 一致
///（0 个 / 1 个 / 2 个；2 个即 `std::pair` 载体）。
/// 宿主调用上下文（§9.5）：字符串编组与脚本回调的唯一库内入口。
struct HostContext {
    /// 读取脚本字符串（参数是线性内存里的字符串头偏移）。
    std::function<std::string(std::uint32_t)> read_string{};
    /// 脚本线性内存的当前视图（§9.5 span 互操作）：宿主 thunk 用 (ptr,len)
    /// 重新拼 `std::span`，零拷贝读到脚本缓冲。只在本次宿主调用期间有效
    ///（宿主返回后 VM 可能 memory.grow，视图随之失效）。
    std::function<std::span<std::uint8_t>()> memory{};
    /// 在脚本线性内存里构造字符串，返回头偏移（宿主返回值/回调实参用）。
    std::function<std::uint32_t(std::string_view)> alloc_string{};
    /// 宿主 → 脚本回调：把 (函数索引, 位模式实参) 投递到 VM 的回调队列，
    /// 由解释器在安全点执行（避免宿主 thunk 重入解释器）。
    std::function<void(std::uint32_t, std::span<const std::uint64_t>)> post_callback{};
    /// 脚本对象根协议（§9.6）：宿主持有的 managed 句柄必须登记为 root。
    std::function<void(std::uint32_t)> root_handle{};
    std::function<void(std::uint32_t)> unroot_handle{};
    std::function<bool(std::uint32_t)> is_live{};
};

/// VM 在调用宿主 thunk 期间设置的线程局部上下文（thunk 不暴露参数，保持 ABI 简单）。
inline thread_local HostContext* tls_host_ctx = nullptr;

/// 宿主一次调用交回的结果集合（§9.4 多返回值）。
///
/// 线上表示就是 wasm 的多返回值：`HostSymbol::results` 有几个，导入签名就有几个结果，
/// 解释器把 `values[0..count)` 按顺序压栈。宿主 thunk 与 schema 由同一个 C++ 返回类型
/// 生成（`m.function` / `m.pair_function`），因此类型不会在两侧各写一遍。
inline constexpr std::size_t kMaxHostResults = 4;

struct HostResult {
    std::uint64_t values[kMaxHostResults]{};
    /// 有效结果个数。与导入签名的结果个数不一致时，解释器报 `rt_trap`（ABI 错位），
    /// **不**做补零/截断。
    std::uint32_t count{0};

    HostResult() = default;
    /// 单返回值：让既有 thunk 的 `return to_bits(...);` / `return 0;` 保持原样。
    HostResult(std::uint64_t v) : values{v}, count{1} {}  // NOLINT(google-explicit-constructor)
    [[nodiscard]] auto first() const noexcept -> std::uint64_t { return values[0]; }
};

using HostInvoker =
    std::function<HostResult(std::string_view mod, std::string_view sym,
                             std::span<const std::uint64_t> args)>;

/// 单个宿主符号的实现（不带名字参数——名字在 `bind_host` 时已经解析掉了）。
///
/// 这个别名放在 `abi` 而不是 `interop`：`interp` 只依赖 `abi`（`interop` 反过来依赖 `interp`），
/// 而 §9.8 的快路径要求解释器**逐调用不再按名字查表**，所以它必须能持有 thunk 指针。
/// `interop::HostThunk` 是它的别名，两边是同一个类型。
using HostThunk = std::function<HostResult(std::span<const std::uint64_t> args)>;

/// 把 (模块名, 链接名) 解析成 thunk 指针。**只在 `bind_host` 时逐导入调用一次**，
/// 不进每次调用的热路径——这正是 §9.8 预算里"逐调用固定成本"的主要来源。
using HostThunkResolver =
    std::function<const HostThunk*(std::string_view mod, std::string_view sym)>;

/// `std::expected<T, E>` 的装箱布局（§23.5：一个 bool + 一个联合体）。
/// 脚本侧只持有这 24 字节箱子的地址（i32 句柄），因此 expected 是值语义的标量。
/// §22.1 口径：箱子是**运行时内部对象**，由 `alloc_runtime` 分配、计入第三本账
/// `runtime_bytes`（不是容器存储 `storage_bytes`）。
///   +0   u32  flag：1 = 有值，0 = 有错
///   +8   载荷（T 或 E，8 字节对齐，容纳 i64/f64）
///   +16  次要载荷（E 为字符串/标量时用这一格；T 与 E 同时存在时二者各占一格）
inline constexpr std::uint32_t kExpectedFlagOffset = 0;
inline constexpr std::uint32_t kExpectedValueOffset = 8;
inline constexpr std::uint32_t kExpectedErrorOffset = 16;
inline constexpr std::uint32_t kExpectedSize = 24;

}  // namespace cupel::abi
