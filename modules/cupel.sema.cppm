// cupel.sema —— 语义分析：名字解析、类型推导/检查、unsafe 隔离、参数修饰符检查。
// 输出「节点 → 符号」映射供 lowering 直接使用（lowering 不再重做作用域逻辑）。
export module cupel.sema;

import std;
import cupel.core;
import cupel.syntax;
import cupel.wasm;
import cupel.abi;

export namespace cupel::sema {

/// 名字解析结果类别。
enum class SymKind : std::uint8_t {
    none = 0,
    local,    // 参数/局部变量 → index 是帧内槽号
    func,     // 用户函数 → index 是函数声明的 NodeId（wasm 索引在 lowering 分配）
    builtin,  // 内建（std::println 等）→ index 是 Builtin 枚举值
    global,   // 模块级变量（v0.1 用 wasm global 承载）
    /// 闭包捕获（§2.9）：index 是**环境记录内的字节偏移**，类型取自节点。
    /// v0.1 语义是"创建闭包时按值拷贝"，闭包体里读这份拷贝（只读快照）。
    capture,
    host,     // 宿主注册的符号（§9）：index 是 SemaResult.host_refs 的下标
    member,   // 成员变量 → index 是类型内的字段序号
    method,   // 成员函数（隐式 this）→ index 是函数声明的 NodeId
    ctor,     // 构造调用 → index 是选中的 `operator=(out this, ...)` 声明（0 = 全部默认）
    /// 枚举成员常量（`Color::red`）→ index 是**整数值**（i32 位型）。
    /// 它是编译期常量：不能作为赋值目标、不占帧槽，降级期直接发 i32 立即数。
    enum_const,
};

struct Symbol {
    SymKind kind{SymKind::none};
    std::uint32_t index{0};
    bool is_const{false};
};

/// 内建函数表（v0.1 只有输出与少量数学函数；其余在 stdlib 里程碑接入）。
enum class Builtin : std::uint8_t {
    none = 0,
    println,
    format_call,
    print,
    sqrt_f64,
    to_string,  // std::to_string(x) -> string（整数/浮点/布尔/字符串）
    to_i64,     // std::to_i64(s) -> i64（字符串解析，失败即运行时陷阱）
    to_f64,     // std::to_f64(s) -> f64（同上）
    unchecked_cmp_less,     // unchecked_cmp_less(a,b) -> bool（显式标注：不额外检查）
    unchecked_cmp_greater,  // unchecked_cmp_greater(a,b) -> bool
    unchecked_div,          // unchecked_div(a,b) -> 数值（整数除零仍是 wasm trap）
    min_value,  // std::min(a,b) -> 同类型
    max_value,  // std::max(a,b) -> 同类型
    abs_value,  // std::abs(x) -> 同类型
    // 宿主句柄类型的内建操作（§8 标准库映射；§9 互操作 ABI）
    file_open,     // std::fs::File.open(path) -> File
    file_write,    // file.write(s) -> void
    file_close,    // file.close() -> void
    file_is_open,  // file.is_open() -> bool
    string_size,
    string_empty,   // s.empty() -> bool
    string_repeat,  // s.repeat(n) -> string
    string_rfind,   // s.rfind(needle) -> i64
    string_trim_left,
    string_trim_right,
    string_count,
    string_replace_first,
    string_compare,
    string_message,
    string_replace_last,
    string_find_last_of,
    string_find_first_of,
    string_find_first_not_of,
    string_find_last_not_of,
    string_find,   // s.find(needle) -> i64（-1 = 不存在）
    string_substr, // s.substr(start,len) -> string
    string_starts_with,  // s.starts_with(prefix) -> bool
    string_ends_with,    // s.ends_with(suffix) -> bool
    string_contains,     // s.contains(needle) -> bool
    string_replace,      // s.replace(from,to) -> string（替换全部）
    string_append,       // s.append(t) -> string（拼接，返回新串）
    string_trim,         // s.trim() -> string（去首尾空白）
    string_upper,        // s.to_upper() -> string
    string_lower,        // s.to_lower() -> string
    string_insert,       // s.insert(pos, text) -> string
    string_erase,        // s.erase(pos, len) -> string
    string_split,        // s.split(sep) -> vector<string>
    mutex_new,     // std::mutex() -> mutex
    mutex_lock,    // m.lock() -> void
    mutex_unlock,  // m.unlock() -> void
    lock_new,      // std::unique_lock(m) -> unique_lock（构造即加锁，析构即解锁）
    // std::expected（§23.5）：宿主堆上的三格 { flag, value, error }
    expected_has_value,  // e.has_value() -> bool
    expected_value,      // e.value() -> T
    expected_error,      // e.error() -> E
    expected_value_or,   // e.value_or(default) -> T
    expected_error_or,   // e.error_or(default) -> E
    expected_emplace,    // e.emplace(v) -> ()
    optional_reset,      // o.reset() -> ()
    optional_emplace,    // o.emplace(v) -> ()
    optional_has_value,  // optional<T>.has_value() -> bool
    optional_value,     // o.value() -> T（空则 trap）
    optional_value_or,  // o.value_or(v)   // optional<T>.value_or(default) -> T
    make_unexpected,     // std::unexpected(x) -> std::unexpected（只在 expected 上下文里被吸收）
    rethrow_ref,         // rethrow()：重抛当前 catch 的异常（§23.1：cpp2 不允许裸 throw;）
    // std::vector<T>（§8 标准库映射、§15.4）：帧内 {ptr,len,cap}，元素在宿主堆上
    vector_push,         // v.push_back(x) -> void（容量增长 + 元素拷贝构造）
    vector_size,         // v.size() -> int
    vector_sort,         // v.sort(cmp) -> void（冒泡排序，cmp 是无捕获 lambda / 函数名）
    // GC（§5）：脚本侧没有手动 GC API（§5.2）；只有调试入口 `runtime.debug_gc()`。
    // 统计/相位只通过 C++ 层 Vm::gc_stats() 暴露给单测，不进入语言表面。
    runtime_debug_gc,  // runtime.debug_gc() -> void
    // —— 并发（§6.2）——
    atomic_fetch_add,  // a.fetch_add(v[, mo]) -> i64（返回旧值，与 std::atomic 一致）
    atomic_fetch_sub,  // a.fetch_sub(v) -> i64
    atomic_load,       // a.load([mo]) -> i64
    atomic_store,      // a.store(v[, mo]) -> void
    atomic_wait,       // a.wait(expected[, timeout_ms]) -> void
    atomic_notify_one, // a.notify_one() -> void
    atomic_notify_all, // a.notify_all() -> void
    atomic_exchange,   // a.exchange(v) -> i64
    atomic_cas,        // a.compare_exchange(expected, desired) -> bool
    atomic_fetch_and,  // a.fetch_and(v) -> i64
    atomic_fetch_or,   // a.fetch_or(v) -> i64
    atomic_fetch_xor,  // a.fetch_xor(v) -> i64
    cv_wait,           // cv.wait(guard, pred) -> void
    cv_notify_one,     // cv.notify_one() -> void
    thread_spawn,      // thread::spawn(f, args...) -> thread
    thread_join,       // t.join() -> void
    thread_detach,     // t.detach() -> void（§6.1/§6.3：线程结束自动回收）
    thread_joinable,   // t.joinable() -> bool
    thread_id,         // t.id() -> i64（§6.9 可观测性）
    thread_current_id, // thread::current_id() -> i64（当前宿主线程）
    thread_list,       // thread::list() -> string（§6.9 可观测性）
    thread_name,       // t.name() -> string
    thread_set_name,   // t.set_name(s)
    thread_park,       // t.park() -> void：阻塞**当前**线程，直到 t.unpark()（许可可提前给）
    thread_unpark,     // t.unpark() -> void：唤醒等待 t 的线程（幂等，许可上限 1）
    thread_cancel,     // t.cancel() -> void：置取消标志（协作式，取消检查点生效）
    thread_blocking,   // t.blocking() -> void：当前线程申报进入系统调用（entersyscall）
    check_assert,
    panic_fatal,      // check(cond, msg)：断言（失败打印 msg 并陷阱 → 退出码 1）
    // —— 通道（§6.3）——
    chan_close,        // ch.close() -> void（关闭后仍可把残值读完）
    chan_len,          // ch.len() -> int
    chan_cap,          // ch.cap() -> int
    /// `std::after(ms)`：到点后可接收一次的定时通道（select 超时惯用法）。
    timer_after,
    /// `std::map<K,V>` 的宿主侧操作（§8）
    map_size,
    map_contains,
    map_get_or,
    map_erase,
    map_clear,
    map_empty,
    map_keys,
    map_values,
    /// `std::set<T>` 的宿主侧操作（§8）
    set_insert,
    set_contains,
    set_size,
    set_empty,
    set_erase,
    set_clear,
    set_values,
    /// `string.split_whitespace()`：按空白切分成 `std::vector<std::string>`
    str_split_ws,
    /// `File.read_all()`
    file_read_all,
    fs_exists,
    fs_is_directory,
    fs_current_path,
    fs_file_size,
    fs_create_directory,
    fs_remove,
    fs_read_text,
    fs_write_text,
    fs_read_dir,
    fs_read_lines,
    fs_append_text,
    fs_write_lines,
    fs_join,
    fs_parent,
    fs_filename,
    fs_extension,
    fs_stem,
    fs_absolute,
    fs_is_file,
    fs_relative,
    fs_canonical,
    fs_temp_directory,
    fs_remove_all,
    fs_copy_directory,
    fs_create_directories,
    fs_hard_link,
    fs_resize_file,
    fs_last_write_ms,
    fs_is_symlink,
    fs_read_symlink,
    fs_is_empty,
    fs_set_current_path,
    net_hostname,
    fs_rename,
    fs_copy_file,
    env_get,
    env_names,
    env_remove,
    env_has,
    env_set,
    process_id,
    process_sleep_ms,
    time_now_ms,
    time_unix_ms,
    // —— 网络映射（§8）——
    net_resolve,
    net_tcp_connect,
    net_tcp_listen,
    net_tcp_accept,
    net_tcp_send,
    net_tcp_recv,
    net_tcp_close,
    net_tcp_port,
    net_poll,
    /// `vector.resize(n)`：v0.3 只做截断（放大需要逐元素默认构造，未交付）
    vector_resize,
    /// `vector.pop_back()`：v0.3 只做 len -= 1（标量元素无析构）
    vector_pop,
    vector_clear,
    vector_empty,
    vector_first,
    vector_last,
    vector_index_of,
    vector_contains,
    vector_capacity,
    vector_reserve,
    vector_insert,
    vector_erase,
    vector_shrink,
    vector_reverse,
    vector_swap,
    vector_assign,
    vector_fill,
    // —— §8：vector 的其余常用算法（**自由函数**形式 `std::xxx(v, ...)`）——
    // 成员形式（v.sort()/v.reverse()/v.fill()）保持不变，这里是补上算法库惯用的
    // "容器作为第一个实参" 形态，并新增一批只在自由函数形态下提供的算法。
    vector_stable_sort,  // std::stable_sort(v[, cmp]) -> void（稳定：相等元素保持原相对序）
    vector_unique,       // std::unique(v) -> i64（相邻去重后的新长度）
    vector_find,         // std::find(v, x) -> optional<i64>（下标；空 optional = 未找到）
    vector_count,        // std::count(v, x) -> i64
    vector_sum,          // std::sum(v) -> T（T = 元素类型；只接受数值元素）
    vector_min_element,  // std::min_element(v) -> optional<T>（空容器给空）
    vector_max_element,  // std::max_element(v) -> optional<T>（空容器给空）
    vector_take,         // std::take(v, n) -> std::vector<T>（**元素拷贝**，不是视图）
    vector_skip,         // std::skip(v, n) -> std::vector<T>（同上，从下标 n 起）
    vector_for_each,     // std::for_each(v, f) -> void（f 为无捕获 lambda / 函数名）
    // —— std::span<T>（§9.5 跨边界参数映射）——
    /// `v.span()`：从 std::vector<T> 取一个非拥有视图（不复制元素、不接管所有权）。
    vector_span,
    /// `s.at(i)`：带边界检查的元素读取（越界即陷阱，与 `s[i]` 同码）。
    span_at,
    /// `s.data()` / `s.ptr()`：视图底层缓冲的线性内存地址（i64）。
    /// 与 `s.len()` 一起构成宿主互操作所需的 `(ptr,len)` 双值。
    span_data,
    // —— std::error（§10 错误模型）：稳定错误码 + 分类 ——
    // `std::error` 在 v0.23 起是独立类型（宿主堆 16 字节块 {code,category,message} 的句柄）。
    // 三个方法都只读对象，不改它，所以不能是 `string` 上的方法（那会把 code/category
    // 泄漏给所有字符串，等于没有类型区分）。
    error_code,      // e.code() -> i64（稳定整数码）
    error_category,  // e.category() -> string（"user" / "bounds" / "runtime" / ...）
    error_message,   // e.message() -> string（与 v0.22 的 message 语义一致）
};

/// 一条闭包捕获（§2.9）。v0.1 的捕获是**创建时刻的值拷贝**：lambda 体里读的是
/// 环境记录里的那份副本，外层变量之后怎么变都与它无关（也写不回去）。
struct Capture {
    std::uint32_t name{};              // 诊断用
    cupel::syntax::TypeId type{};
    std::uint32_t offset{};            // 相对环境记录起点（记录 + 8）的字节偏移
    SymKind src_kind{SymKind::local};  // 创建点上该名字的绑定：局部帧槽 / 上级环境
    std::uint32_t src_slot{};          // local：帧槽号；capture：上级环境的字节偏移
};

/// 一个被编译函数的元信息（lowering 据此建帧）。
struct FuncInfo {
    cupel::syntax::NodeId decl{};
    std::uint32_t function_index{0};      // wasm 函数索引
    std::uint32_t param_count{0};
    std::uint32_t local_count{0};          // 含参数的总槽数
    cupel::syntax::TypeId return_type{};
    /// F22 **多值返回**（`-> (a: T, b: U)`）：分量类型按声明顺序。
    /// 非空时 `return_type` 是 `Prim::multi_` 的聚合类型（`args` 与这里同序），
    /// 并且**一定** `has_sret == false`——多值走 wasm 函数签名的多个 result，
    /// 与 `std::pair` 的 sret 通路是两条互斥的降级路径。
    std::vector<cupel::syntax::TypeId> return_types{};
    /// §22.3.1 第 5 条：**标量 `out` 形参**，按声明顺序。
    /// 这些形参不在 wasm 参数表里（调用方不传值），而是当作"额外的返回值"：
    /// 追加在 results 末尾（显式返回值在前），调用点一次 `call` 后写回实参变量。
    /// 与 `return_types` 互斥——"多值返回 + 标量 out"的组合 sema 明确拒绝。
    /// 用户类型/容器的 out 仍走地址（`inout` 同一条通路），不登记在这里。
    std::vector<cupel::syntax::NodeId> out_params{};
    /// F22 最后一项：**标量 `inout` 形参**，按声明顺序。
    /// 与 `out` 的差别只有"进"这一半：形参**占一个 wasm 参数位**（调用方把实参的
    /// 当前值读进来），函数内可读可写；结束时的局部值作为额外 result 交回，调用点
    /// 写回实参变量。结果序固定为 `[显式返回值?, out1..outM, inout1..inoutN]`
    /// ——out 组在前、inout 组在后，各组内按声明顺序（调用点逆序写回）。
    /// 用户类型/容器的 inout 仍走地址（不登记在这里）。
    std::vector<cupel::syntax::NodeId> inout_params{};
    std::vector<cupel::wasm::ValType> slot_types{};  // 槽号 → wasm 类型
    std::vector<cupel::syntax::TypeId> slot_ast_types{};
    std::uint32_t owner_type{0xFFFFFFFFu};  // 成员函数：所属类型下标（npos = 自由函数）
    /// §2.9：这是 lambda 提升出来的合成函数（名字形如 `_lambda_N`）。
    bool is_lambda{false};
    /// §2.9 闭包环境：捕获按首次使用时序排列；`env_bytes` 是环境载荷字节数。
    std::vector<Capture> captures{};
    std::uint32_t env_bytes{0};
    /// 按值返回用户类型（聚合）时走 sret：wasm MVP 只有一个返回值，聚合按值返回要靠
    /// "调用者提供目的地址"。此时参数列表末尾多一个隐藏的 i32 形参（返回地址），
    /// 函数本身的 wasm 返回值是 void（§15.4 施工差异）。
    bool has_sret{false};
    std::uint32_t sret_slot{0};            // 隐藏形参的槽号（= param_count - 1）
    cupel::syntax::TypeId sret_type{};     // 目的对象的类型（= return_type）
};

/// 一个成员变量的布局（§4 对象模型：字段按声明顺序、自然对齐）。
struct MemberLayout {
    std::uint32_t name{};
    cupel::syntax::TypeId type{};
    std::uint32_t offset{};
    std::uint32_t size{};
    cupel::syntax::NodeId init{};
    /// 来自基类子对象（§22 "Base 是任意类"）：偏移相对**对象起点**，与基类里的相同。
    /// 它被复制进派生类的 members 表，好处是成员访问/lowering 的 `members[index]`
    /// 在派生类型上也能直接命中继承来的字段（否则索引会落到基类的表里、越界）。
    bool inherited{false};
};

/// 一个枚举成员（§2.2 `@enum`）：名字 + 编译期整数值（按声明顺序从 0 递增）。
/// 值不可重复，因此 `值 → 名字` 的打印映射是单值的（lower 靠它实现 `(c)$` 打名字）。
struct EnumValue {
    std::uint32_t name{};
    std::int32_t value{0};
};

/// 一个用户类型（`T: type = { ... }`）的元信息。
struct TypeInfo {
    cupel::syntax::NodeId decl{};
    std::uint32_t name{};
    std::uint32_t size{0};
    std::uint32_t align{1};
    bool is_value{false};      // @value：值语义（拷贝/移动由编译器生成）
    bool is_interface{false};  // @interface：动态派发（v0.4 交付，v0.1 只登记）
    /// §22：含虚函数的类型（不只是 @interface）——对象首位是 vptr，调用走 call_indirect。
    bool is_polymorphic{false};
    /// @managed（§5/§22.5）：引用语义 + 由 GC 回收。变量与成员里存的是 4 字节句柄，
    /// `size/align` 仍然是**对象载荷**尺寸（分配器要用），但 `size_align_of` 对
    /// 托管类型的引用返回 {4,4}——两者必须分开看，否则帧会为句柄留出整个对象。
    bool is_managed{false};
    /// §22.2 图类型：引用图含自环/SCC>1，由编译器自动判定（v0.21 起用户不标注）。
    /// 与 `is_managed` 同时为真——后者继续驱动"4 字节句柄"的既有布局/降级通路。
    bool is_graph{false};
    /// §22.2 资源类型：字段图含资源（fd/锁/不可拷贝句柄），仅可移动、必须静态终点。
    bool is_resource{false};
    bool laid_out{false};
    bool laying_out{false};
    /// 枚举（§2.2）：底层是 4 字节有符号整数，布局固定 {4, 4}；没有字段/方法/析构。
    /// 成员名与值在 `enum_values`（值即声明序号）。
    bool is_enum{false};
    std::vector<EnumValue> enum_values{};
    std::vector<MemberLayout> members{};
    std::vector<cupel::syntax::NodeId> methods{};  // 全部成员函数（不含 ctor/dtor）
    std::vector<cupel::syntax::NodeId> ctors{};    // `operator=(out this, ...)`
    cupel::syntax::NodeId dtor{};                  // `operator=(move this)`
    // —— 动态派发（§2.1 @interface / §8）——
    /// 基类（`this: Base = ();` 的成员），0xFFFFFFFF 表示没有基类（= kNoType）。
    cupel::syntax::TypeId base{0xFFFF'FFFFu};
    /// 接口的虚函数，按声明顺序；槽位即下标（末尾固定跟一个虚析构槽）。
    std::vector<cupel::syntax::NodeId> virtuals{};
    /// 具体类型的方法表实现（与 base 的 virtuals 一一对应，末尾是析构）。
    /// 元素是函数声明结点；kNoNode 表示"用编译器合成的成员析构"。
    std::vector<cupel::syntax::NodeId> vtable{};
};

inline constexpr std::uint32_t kNoType = 0xFFFFFFFFu;

/// 语义分析产物。
/// 模块级变量（v0.1 用可变 wasm global 承载，§6.3 的"每线程一份"由未来线程域负责）。
struct GlobalInfo {
    std::uint32_t name{};
    cupel::syntax::TypeId type{};
    cupel::syntax::NodeId decl{};
    std::uint64_t init_bits{0};  ///< 初值的位模式（v0.1 只接受字面量常量）
    /// `shared`（§6.3）：跨线程共享。未标 shared 的全局默认**每线程一份**，
    /// 由 `thread::spawn` 在进入新执行体时重置、返回时恢复（FEAT-THR-006）。
    bool is_shared{false};
    /// 常量全局（`T' = v` 或对象别名 `T == v`）：赋值是编译期错误。
    bool is_const{false};
    /// 这是函数体里的 `static` 局部（§22.3.1 第 6 条），不是文件作用域的模块级变量。
    /// 存储仍是模块级 wasm global（帧会回收），但**名字只在该块内可见**，
    /// 且 lowering 会为它额外生成一个 guard 全局 + 一次性初始化控制流。
    /// 这类全局一律是 `is_shared = true`（进程内一份，跨线程可见）。
    bool is_static_local{false};
};

/// 宿主符号引用（§9）：只记"哪个模块的哪个符号"，签名回注册表查。
/// 不在这里复制签名，是为了让 `abi::HostSchema` 保持唯一事实来源。
struct HostRef {
    std::string module{};
    /// 脚本侧名字（重载时同一个名字会对应多条 HostRef）。
    std::string name{};
    /// 模块内唯一链接名（`HostSymbol::link_name`）：lower 发 import 与 thunk 查表都用它。
    std::string link_name{};
    bool is_constant{false};
};

struct SemaResult {
    std::vector<Symbol> symbols{};        // 按 NodeId 索引
    std::vector<HostRef> host_refs{};     // 宿主符号引用（去重，下标即 Symbol.index）
    /// 宿主类名 → `Class.__release` 的 host_refs 下标（lower 在作用域出口调用）。
    std::unordered_map<std::string, std::uint32_t> host_release_refs{};
    std::vector<FuncInfo> funcs{};
    std::vector<TypeInfo> types{};        // 用户类型表
    std::vector<GlobalInfo> globals{};    // 模块级变量（下标即 lowering 的声明顺序）
    std::vector<Diagnostic> diagnostics{};
    bool has_main{false};

    /// 名字 → 类型下标（找不到返回 kNoType）。
    [[nodiscard]] auto type_of_name(std::uint32_t name) const noexcept -> std::uint32_t {
        for (std::uint32_t i = 0; i < types.size(); ++i) {
            if (types[i].name == name) return i;
        }
        return kNoType;
    }

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 分析整棵 AST（就地写入 node.type，并返回符号表）。
/// `host` 为宿主注册表（§9）：`import cpp.mod;` 之后的 `mod::符号` 靠它解析。
[[nodiscard]] auto analyze(cupel::syntax::Ast& ast, const cupel::SourceFile* src = nullptr,
                           const cupel::abi::HostSchema* host = nullptr) -> SemaResult;

/// 类型工具：是否数值、是否整数、wasm 映射、名字。
[[nodiscard]] auto is_numeric(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto is_integer(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto is_float(const cupel::syntax::TypeRef& t) noexcept -> bool;
/// `std::optional<T>` 的载荷集合（与 lower 的 `is_optional_payload` 一一对应）：
/// 能按「元素真实宽度 + 位型」装进 16 字节箱的标量 / 句柄
/// （i8..u64 / bool / char8 / char16 / f32 / f64 / std::string / 指针）。
[[nodiscard]] auto is_optional_payload(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto to_valtype(const cupel::syntax::TypeRef& t) noexcept -> cupel::wasm::ValType;
/// 类型 id 的可读名字（诊断、REPL `:type` 共用）。非法/未定型 id 返回 "<invalid>"。
[[nodiscard]] auto type_name(const cupel::syntax::Ast& ast, cupel::syntax::TypeId id)
    -> std::string;

}  // namespace cupel::sema

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace cupel::sema {

using namespace cupel::syntax;

auto is_numeric(const TypeRef& t) noexcept -> bool {
    switch (t.prim) {
        case Prim::int8:
        case Prim::int16:
        case Prim::int32:
        case Prim::int64:
        case Prim::uint8:
        case Prim::uint16:
        case Prim::uint32:
        case Prim::uint64:
        case Prim::float32:
        case Prim::float64: return true;
        default: return false;
    }
}

auto is_integer(const TypeRef& t) noexcept -> bool {
    return is_numeric(t) && t.prim != Prim::float32 && t.prim != Prim::float64;
}

auto is_float(const TypeRef& t) noexcept -> bool {
    return t.prim == Prim::float32 || t.prim == Prim::float64;
}

auto type_name(const Ast& ast, TypeId id) -> std::string {
    if (id == kInvalidType || id >= ast.type_count()) return "<invalid>";
    const auto t = ast.type(id);
    switch (t.prim) {
        case Prim::void_: return "void";
        case Prim::bool_: return "bool";
        case Prim::int8: return "int8";
        case Prim::int16: return "int16";
        case Prim::int32: return "int32";
        case Prim::int64: return "int64";
        case Prim::uint8: return "uint8";
        case Prim::uint16: return "uint16";
        case Prim::uint32: return "uint32";
        case Prim::uint64: return "uint64";
        case Prim::float32: return "float32";
        case Prim::float64: return "float64";
        case Prim::char8: return "char8";
        case Prim::char16: return "char16";
        case Prim::string_: return "string";
        case Prim::pointer: return "*" + type_name(ast, t.pointee);
        case Prim::type_: return "type";
        case Prim::user: return std::string{ast.name_text(t.pointee)};
        case Prim::enum_: return std::string{ast.name_text(t.pointee)};
        case Prim::file_: return "std::fs::File";
        case Prim::mutex_: return "std::mutex";
        case Prim::lock_: return "std::unique_lock";
        case Prim::unexpected_: return "std::unexpected";
        case Prim::error_: return "std::error";
        case Prim::condvar_: return "std::condition_variable";
        case Prim::thread_: return "thread";
        case Prim::host_object_: return std::string{ast.name_text(t.pointee)};
        case Prim::expected_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 2) return "std::expected<?, ?>";
            return std::format("std::expected<{}, {}>", type_name(ast, args[0]),
                               type_name(ast, args[1]));
        }
        case Prim::vector_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::vector<?>";
            return std::format("std::vector<{}>", type_name(ast, args[0]));
        }
        case Prim::span_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::span<?>";
            return std::format("std::span<{}>", type_name(ast, args[0]));
        }
        case Prim::unique_ptr_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::unique_ptr<?>";
            return std::format("std::unique_ptr<{}>", type_name(ast, args[0]));
        }
        case Prim::atomic_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::atomic<?>";
            return std::format("std::atomic<{}>", type_name(ast, args[0]));
        }
        case Prim::chan_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "chan<?>";
            return std::format("chan<{}>", type_name(ast, args[0]));
        }
        case Prim::optional_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::optional<?>";
            return std::format("std::optional<{}>", type_name(ast, args[0]));
        }
        case Prim::pair_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 2) return "std::pair<?>";
            return std::format("std::pair<{}, {}>", type_name(ast, args[0]),
                               type_name(ast, args[1]));
        }
        case Prim::map_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 2) return "std::map<?>";
            return std::format("std::map<{}, {}>", type_name(ast, args[0]),
                               type_name(ast, args[1]));
        }
        case Prim::set_: {
            const auto args = ast.type_args_at(t.args);
            if (args.size() != 1) return "std::set<?>";
            return std::format("std::set<{}>", type_name(ast, args[0]));
        }
        case Prim::multi_: {
            const auto args = ast.type_args_at(t.args);
            std::string s{"("};
            for (std::size_t i = 0; i < args.size(); ++i) {
                if (i != 0) s += ", ";
                s += type_name(ast, args[i]);
            }
            s += ')';
            return s;
        }
        case Prim::function_: {
            // 函数类型：`(T1, T2) -> R`（最后一格是返回类型）。
            const auto args = ast.type_args_at(t.args);
            if (args.empty()) return "() -> <invalid>";
            std::string s{"("};
            for (std::size_t i = 0; i + 1 < args.size(); ++i) {
                if (i != 0) s += ", ";
                s += type_name(ast, args[i]);
            }
            s += ") -> ";
            s += type_name(ast, args.back());
            return s;
        }
        case Prim::invalid: break;
    }
    return "<invalid>";
}

/// §22.3.1 第 5 条：可以按"多值返回"写回的标量 `out` / `inout` 形参类型。
/// 只收 wasm 单槽标量（i8..u64 / f32 / f64 / bool / char / enum）；
/// 字符串/容器/用户类型不在这里——用户类型的 `out` / `inout` 仍走地址通路，
/// 其余聚合按值写回需要拷贝/析构约定，v0.1 明确不支持。
auto is_scalar_out_type(const TypeRef& t) noexcept -> bool {
    return is_integer(t) || is_float(t) || t.prim == Prim::bool_ ||
           t.prim == Prim::char8 || t.prim == Prim::char16 || t.prim == Prim::enum_;
}

auto is_optional_payload(const TypeRef& t) noexcept -> bool {
    switch (t.prim) {
        case Prim::int8:
        case Prim::int16:
        case Prim::int32:
        case Prim::int64:
        case Prim::uint8:
        case Prim::uint16:
        case Prim::uint32:
        case Prim::uint64:
        case Prim::float32:
        case Prim::float64:
        case Prim::bool_:
        case Prim::char8:
        case Prim::char16:
        case Prim::string_:
        case Prim::pointer: return true;
        default: return false;
    }
}

auto to_valtype(const TypeRef& t) noexcept -> cupel::wasm::ValType {
    using V = cupel::wasm::ValType;
    switch (t.prim) {
        case Prim::float32: return V::f32;
        case Prim::float64: return V::f64;
        case Prim::int64:
        case Prim::uint64:
        case Prim::atomic_: return V::i64;   // v0.3 只支持 atomic<i64>
        default: return V::i32;  // 其余整数/bool/char/指针/string/void 都用 i32 承载
    }
}

namespace {

constexpr TypeId kInvalidTypeId = 0;

struct SlotBinding {
    std::uint32_t slot{};
    TypeId type{};
    bool is_param{};
    bool is_const{};
    SymKind kind{SymKind::local};
    /// §2.9 泛型 lambda 的绑定：非 0 时指向 `f := :(x: _) -> _ = {...}` 的 **decl 结点**。
    /// 此时 `type` 是占位函数类型（形参/返回位是 kInvalidTypeId），要等第一次调用点定型。
    NodeId pending_lambda{kNoNode};
};

/// §2.9 泛型 lambda 值绑定的待定信息（`f := :(x: _) -> _ = {...};` 的 `f`）。
/// 实参类型只有在调用点才存在，所以绑定先拿到一个占位函数类型，第一次调用时
/// 单态化并把 `decl` / 初始化器名字结点 / 作用域绑定一起回填成具体签名。
struct PendingGenericLambdaValue {
    NodeId decl{kNoNode};        // `decl` 语句结点（回填 b/type）
    NodeId init{kNoNode};        // 初始化器里的 `name` 结点（改指单态化克隆）
    NodeId templ{kNoNode};       // lambda 的模板声明（形参/返回允许留空）
    TypeId sig{kInvalidTypeId};  // 定型后的函数类型；0 = 还没定型
    /// 创建点的可见名字快照（名字 → 槽号）：lambda 体只允许捕获**创建时**就在作用域里的
    /// 那一份绑定（否则闭包会在创建点读一个还没赋值的槽，属于静默错误）。存槽号而不是
    /// 只存名字，是为了在"同名局部在 lambda 之后才声明（遮蔽）"时也能拒绝。
    std::unordered_map<std::uint32_t, std::uint32_t> visible_slots{};
};

class Analyzer {
public:
    explicit Analyzer(Ast& ast) : ast_(ast) {
        result_.symbols.assign(ast.node_count(), Symbol{});
    }

    [[nodiscard]] auto run() -> SemaResult {
        // 位置校验先做：`static` 只允许出现在函数体内的变量声明上。放在所有收集之前，
        // 这样 collect_globals / 类型布局都不必再各自猜一遍（它们只负责跳过）。
        validate_static_decls(ast_.root(), /*in_function_body=*/false);
        collect_types();
        collect_functions();
        collect_globals();
        collect_concepts();
        check_main();
        // 成员默认值（`x: i64 = <expr>`）必须在类型池/布局、模块级名字、函数签名都
        // 就绪之后、函数体分析之前分析：默认值可以引用模块级常量、调用函数、构造
        // 别的类型，而 lowering 直接消费 `ast_.node(init).type`（optional 装箱等通路）。
        analyze_member_defaults();
        // 成员函数与自由函数用同一套分析流程，区别只在 this 绑定与成员名查找
        for (std::size_t fi = 0; fi < func_order_.size(); ++fi) {
            // 实例化会在分析过程中追加模板实例，所以按索引遍历（size 每轮重取）
            const auto fn = func_order_[fi];
            // 纯虚成员（@interface 的成员）没有函数体，不产生 wasm 函数
            if ((ast_.node(fn).flags & kFlagNoBody) != 0) continue;
            // §2.9 lambda：由**创建点**内联分析（捕获要把外层作用域带进来）。
            // 没被任何表达式引用的 lambda 也就没有创建点，自然不必分析。
            if (is_lambda_decl(fn)) continue;
            analyze_function(fn, owner_type_of(fn));
        }
        // 分析函数体的过程中可能实例化泛型类型：那些克隆出来的类型体同样带成员
        // 默认值，之前没有任何人分析过。这里补一遍（已分析过的类型按下标跳过）。
        analyze_member_defaults();
        // §2.9：从未被调用过的泛型 lambda 绑定永远定不了型（lower 也没有签名可降级）——
        // 明确报错，而不是留一个占位类型让 lowering 静默生成错代码。
        for (const auto& [decl, pv] : pending_lambdas_) {
            if (pv.sig != kInvalidTypeId) continue;
            error_at(ErrCode::sema_type_mismatch, decl,
                     "泛型 lambda 绑定的类型无法确定：它从未在调用点单态化；"
                     "请至少调用一次，或把它作为期望函数类型的实参传入");
        }
        return std::move(result_);
    }

private:
    // —— 诊断 ——
    void error(ErrCode code, Span span, std::string msg) {
        if (diags_full()) return;
        result_.diagnostics.push_back(Diagnostic{code, SourcePos{}, span, std::move(msg)});
    }

    void error_at(ErrCode code, NodeId id, std::string msg) {
        if (id == kNoNode) return;
        auto pos = pos_of(ast_.node(id).span.begin);
        if (diags_full()) return;
        result_.diagnostics.push_back(
            Diagnostic{code, pos, ast_.node(id).span, std::move(msg)});
    }

    [[nodiscard]] auto diags_full() const noexcept -> bool {
        return result_.diagnostics.size() >= 64;
    }

    [[nodiscard]] auto pos_of(std::uint32_t offset) const -> SourcePos {
        return src_ ? src_->pos_of(offset) : SourcePos{};
    }

    // —— `static` 局部的位置校验 ——
    /// 只有「函数体内的变量声明」可以带 kFlagStatic。文件作用域的变量、类型/函数/
    /// namespace 声明、类型体里的成员都不行——这些不是"实现不了"，而是没有意义：
    /// 把它们静默当成普通声明会让 `static` 看起来生效、实际却没有一次性语义。
    void validate_static_decls(NodeId id, bool in_function_body) {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto& n = ast_.node(c);
            const bool child_in_body = in_function_body || n.kind == NodeKind::func_decl;
            // flags 的 16 位按**结点种类**复用：位 15 在 `param`/`type_param` 上是
            // `kFlagVariadic`（`xs...: T`）。所以只有下面四类声明结点才把该位当
            // `kFlagStatic` 解释，否则 `count: <Ts...: type>(...)` 会被误判成 static。
            const bool static_capable_kind =
                n.kind == NodeKind::decl || n.kind == NodeKind::func_decl ||
                n.kind == NodeKind::type_decl || n.kind == NodeKind::namespace_decl;
            if (static_capable_kind && (n.flags & kFlagStatic) != 0 &&
                !(n.kind == NodeKind::decl && child_in_body)) {
                error_at(ErrCode::sema_type_mismatch, c,
                         "static 只能用于函数体内的变量声明（例如 `static n: i64 = 0;`）；"
                         "模块级变量用 `shared` 表达跨线程共享");
            }
            validate_static_decls(c, child_in_body);
        }
    }

    // —— 类型池 ——
    [[nodiscard]] auto t_prim(Prim p) -> TypeId {
        TypeRef r{};
        r.prim = p;
        return ast_.add_type(r);
    }
    [[nodiscard]] auto t_void() -> TypeId { return t_prim(Prim::void_); }
    [[nodiscard]] auto t_bool() -> TypeId { return t_prim(Prim::bool_); }
    [[nodiscard]] auto t_i32() -> TypeId { return t_prim(Prim::int32); }
    [[nodiscard]] auto t_ptr(TypeId pointee) -> TypeId {
        TypeRef r{};
        r.prim = Prim::pointer;
        r.pointee = pointee;
        return ast_.add_type(r);
    }
    /// 宿主类型实例（`mod::Class`）：4 字节句柄，pointee 存限定类名。
    [[nodiscard]] auto t_host_object(std::string_view qualified) -> TypeId {
        TypeRef r{};
        r.prim = Prim::host_object_;
        r.pointee = ast_.intern(qualified);
        return ast_.add_type(r);
    }

    // —— 宿主互操作（§9）——

    static constexpr std::uint32_t kNoHost = 0xFFFF'FFFFu;

    /// `abi::Scalar` → 脚本侧类型（宿主与脚本之间唯一的类型公约）。
    [[nodiscard]] auto scalar_type(abi::Scalar sc) -> TypeId {
        switch (sc) {
            case abi::Scalar::i32: return t_i32();
            case abi::Scalar::i64: return t_prim(Prim::int64);
            case abi::Scalar::f64: return t_prim(Prim::float64);
            case abi::Scalar::boolean: return t_bool();
            case abi::Scalar::string: return t_prim(Prim::string_);
            case abi::Scalar::callback: return t_i32();
            case abi::Scalar::handle: return t_i32();
        }
        return kInvalidTypeId;
    }

    /// `std::pair<A, B>` 的规范 TypeId（`add_type` 去重：与脚本里手写的同一个实例，
    /// 因此 `x: std::pair<i64,i64> = mod::f()` 的赋值检查走普通 `assignable`）。
    [[nodiscard]] auto t_pair(TypeId a, TypeId b) -> TypeId {
        TypeRef r{};
        r.prim = Prim::pair_;
        r.args = ast_.add_type_args({a, b});
        return ast_.add_type(r);
    }

    /// 宿主符号的结果类型（§9.4）：0 → void（`kInvalidTypeId` 哨兵），1 → 标量，
    /// 2 → `std::pair<A, B>` 载体。>2 个结果说明注册表用了脚本侧不存在的载体，
    /// 编译期直接报诊断——**不**退化成"塞进 i64"或截断。
    [[nodiscard]] auto host_result_type(const abi::HostSymbol& hs, NodeId at,
                                        std::string_view qualified) -> TypeId {
        if (hs.results.empty()) return kInvalidTypeId;
        if (hs.results.size() == 1) return scalar_type(hs.results[0]);
        if (hs.results.size() == 2) {
            return t_pair(scalar_type(hs.results[0]), scalar_type(hs.results[1]));
        }
        error_at(ErrCode::sema_type_mismatch, at,
                 std::format("宿主符号 '{}' 返回 {} 个值；脚本侧载体只支持 1 个标量或 "
                             "2 个值的 std::pair",
                             qualified, hs.results.size()));
        return kInvalidTypeId;
    }

    /// 常量 / 字段 getter 这类"schema 保证单结果"的读取。
    [[nodiscard]] auto single_host_result(const abi::HostSymbol& hs) -> TypeId {
        return hs.results.empty() ? t_void() : scalar_type(hs.results[0]);
    }

    /// 宿主符号 → host_refs 下标（同一**链接名**只记一条：lower 按它发 import）。
    /// 同名重载是不同的链接名，因此各自占一条（否则两个重载会塌成同一个 import）。
    [[nodiscard]] auto host_index(const abi::HostSymbol& sym, std::string_view qualified)
        -> std::uint32_t {
        const auto pos = qualified.find("::");
        std::string mod{qualified.substr(0, pos)};
        const std::string link{abi::link_name_of(sym)};
        for (std::uint32_t i = 0; i < result_.host_refs.size(); ++i) {
            if (result_.host_refs[i].module == mod && result_.host_refs[i].link_name == link) {
                return i;
            }
        }
        result_.host_refs.push_back(HostRef{mod, sym.name, link, sym.is_constant});
        return static_cast<std::uint32_t>(result_.host_refs.size() - 1);
    }

    /// 该调用点的同名宿主符号候选（注册顺序）。
    [[nodiscard]] auto host_candidates(std::string_view qualified) const
        -> std::vector<const abi::HostSymbol*> {
        if (host_ == nullptr) return {};
        return host_->find_all(qualified);
    }

    /// 一个宿主符号的可读签名：`fmt(i64) -> i64` / `fmt() -> void`。
    /// `drop_head` 用于方法：跳过隐藏的对象句柄（脚本侧看不到它）。
    [[nodiscard]] static auto host_signature(const abi::HostSymbol& hs,
                                             std::size_t drop_head = 0) -> std::string {
        std::string out = hs.name;
        out += '(';
        for (std::size_t i = drop_head; i < hs.params.size(); ++i) {
            if (i != drop_head) out += ", ";
            out += abi::scalar_name(hs.params[i]);
        }
        out += ')';
        if (!hs.results.empty()) {
            out += " -> ";
            if (hs.results.size() == 1) {
                out += abi::scalar_name(hs.results[0]);
            } else {
                out += '(';
                for (std::size_t i = 0; i < hs.results.size(); ++i) {
                    if (i != 0) out += ", ";
                    out += abi::scalar_name(hs.results[i]);
                }
                out += ')';
            }
        }
        return out;
    }

    /// 诊断里的「可用重载」列表（注册顺序，最多 8 条，避免刷屏）。
    [[nodiscard]] static auto host_overload_list(
        const std::vector<const abi::HostSymbol*>& cands, std::size_t drop_head) -> std::string {
        std::string out{};
        std::size_t shown = 0;
        for (const auto* hs : cands) {
            if (hs->is_constant) continue;
            if (shown != 0) out += "、";
            out += host_signature(*hs, drop_head);
            if (++shown == 8) break;
        }
        return out.empty() ? std::string{"（无）"} : out;
    }

    /// 宿主重载决议（§9）：编译期按实参类型/个数选唯一最佳，调用点零反射。
    ///
    /// 打分（每个实参）：类型完全相同 2 分，可隐式转换 1 分；`handle` / `callback`
    /// 形参在脚本侧没有更细的类型信息，记 1 分。总分唯一最高者胜出；并列即歧义。
    /// 选不出来时**不静默取第一个**：
    /// - 有候选接受这个个数但类型都不匹配 → `E_SEMA_0201` + 可用重载列表；
    /// - 没有任何候选接受这个个数 → `E_SEMA_0202` + 可用重载列表；
    /// - 并列 → `E_SEMA_0201` 歧义 + 可用重载列表。
    ///
    /// `cs` 是调用结点的子结点（`cs[0]` 被调者，实参从 `cs[1]` 开始）；
    /// `ats[i]` 是 `cs[i + 1]` 的**已分析**类型（调用者只分析一次，避免重复副作用）；
    /// `drop_head` 跳过方法隐藏的对象句柄形参。
    ///
    /// 返回 nullptr 表示"已报错且个数完全不匹配"，调用点不要再做逐实参检查
    /// （否则会叠加错位的误导诊断）。
    [[nodiscard]] auto choose_host_overload(NodeId call, const std::vector<NodeId>& cs,
                                            const std::vector<TypeId>& ats, std::size_t drop_head,
                                            std::string_view qualified)
        -> const abi::HostSymbol* {
        const auto cands = host_candidates(qualified);
        if (cands.empty()) return nullptr;
        const auto argc = ats.size();
        const abi::HostSymbol* best = nullptr;
        const abi::HostSymbol* arity_fallback = nullptr;  // 个数对、类型不对的第一条
        int best_score = -1;
        bool ambiguous = false;
        bool has_unknown_arg = false;
        for (const auto at : ats) {
            if (at == kInvalidTypeId) has_unknown_arg = true;
        }
        for (const auto* hs : cands) {
            if (hs->is_constant) continue;  // 常量在调用点另行报错
            if (hs->params.size() < drop_head) continue;
            if (hs->params.size() - drop_head != argc) continue;
            if (arity_fallback == nullptr) arity_fallback = hs;
            bool ok = true;
            int score = 0;
            for (std::size_t i = 0; i < argc && ok; ++i) {
                const auto kind = hs->params[i + drop_head];
                if (kind == abi::Scalar::handle) {
                    ++score;  // 具体是否 @managed 由 check_host_args 判定
                    continue;
                }
                if (kind == abi::Scalar::callback) {
                    const auto arg = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
                    const bool is_fn = arg != kNoNode && ast_.node(arg).kind == NodeKind::name &&
                                       result_.symbols[arg].kind == SymKind::func;
                    if (!is_fn) {
                        ok = false;
                        break;
                    }
                    ++score;
                    continue;
                }
                const auto got = ats[i];
                if (got == kInvalidTypeId) continue;  // 之前已报过错，不连锁
                const auto want = scalar_type(kind);
                if (want == kInvalidTypeId || !assignable(want, got)) {
                    ok = false;
                    break;
                }
                score += (want == got) ? 2 : 1;
            }
            if (!ok) continue;
            if (score > best_score) {
                best = hs;
                best_score = score;
                ambiguous = false;
            } else if (score == best_score) {
                ambiguous = true;
            }
        }
        if (best != nullptr) {
            if (ambiguous && !has_unknown_arg) {
                error_at(ErrCode::sema_type_mismatch, call,
                         std::format("宿主函数 '{}' 的重载决议有歧义；可用重载：{}", qualified,
                                     host_overload_list(cands, drop_head)));
            }
            return best;
        }
        if (arity_fallback != nullptr) {
            error_at(ErrCode::sema_type_mismatch, call,
                     std::format("宿主函数 '{}' 没有匹配实参类型的重载；可用重载：{}", qualified,
                                 host_overload_list(cands, drop_head)));
            return arity_fallback;
        }
        error_at(ErrCode::sema_arity_mismatch, call,
                 std::format("宿主函数 '{}' 没有接受 {} 个实参的重载；可用重载：{}", qualified,
                             argc, host_overload_list(cands, drop_head)));
        return nullptr;
    }

    /// 按选中的宿主签名逐个检查实参（`ats[i]` 是 `cs[i + 1]` 的已分析类型）。
    /// `drop_head` 跳过方法隐藏的对象句柄形参。
    auto check_host_args(NodeId call, const std::vector<NodeId>& cs, const abi::HostSymbol& hs,
                         std::string_view qualified, const std::vector<TypeId>& ats,
                         std::size_t drop_head) -> void {
        (void)call;
        for (std::size_t i = 0; i < ats.size(); ++i) {
            const auto p = i + drop_head;
            if (p >= hs.params.size()) break;
            const auto kind = hs.params[p];
            const auto arg = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
            const auto got = ats[i];
            if (kind == abi::Scalar::handle) {
                // 宿主持有的脚本对象句柄：实参必须是 @managed / optional<@managed>。
                const auto gt = ast_.type(got);
                bool ok = false;
                if (gt.prim == Prim::user) {
                    ok = is_managed_type(got);
                } else if (gt.prim == Prim::optional_) {
                    const auto args = ast_.type_args_at(gt.args);
                    ok = args.size() == 1 && is_managed_type(args[0]);
                }
                if (got != kInvalidTypeId && !ok) {
                    error_at(ErrCode::sema_type_mismatch, arg,
                             "宿主 handle 形参需要 @managed 对象实参");
                }
                continue;
            }
            if (kind == abi::Scalar::callback) {
                // 宿主→脚本回调形参：实参必须是无捕获 lambda / 函数名。
                // 实参已在决议前分析过，这里只看符号表（lambda 已提升成函数声明）。
                if (arg == kNoNode || ast_.node(arg).kind != NodeKind::name) {
                    error_at(ErrCode::sema_type_mismatch, arg,
                             "宿主回调实参必须是无捕获 lambda 或函数名");
                    continue;
                }
                if (result_.symbols[arg].kind != SymKind::func) {
                    error_at(ErrCode::sema_type_mismatch, arg,
                             "宿主回调实参必须是已声明的函数（v0.3 只支持无捕获 lambda）");
                } else if (has_captures(result_.symbols[arg].index)) {
                    // 回调由宿主侧按"裸函数指针"调用，没有闭包环境可传（§2.9 v0.1 边界）。
                    error_at(ErrCode::sema_closure_context, arg,
                             "宿主回调不能是带捕获的闭包（宿主侧调用不经过闭包环境）");
                }
                continue;
            }
            const auto want = scalar_type(kind);
            if (want != kInvalidTypeId && got != kInvalidTypeId && !assignable(want, got)) {
                error_at(ErrCode::sema_type_mismatch, arg,
                         std::format("宿主函数 '{}' 的第 {} 个实参应为 {}，实际 {}", qualified,
                                     i + 1, tname(want), tname(got)));
            }
        }
    }

    /// 宿主注册的调用：选中的签名已由 `choose_host_overload` 决定，
    /// 这里只做逐实参检查并登记 import 引用。
    auto analyze_host_call(NodeId call, NodeId callee, const std::vector<NodeId>& cs,
                           const abi::HostSymbol& hs, std::string_view qualified,
                           const std::vector<TypeId>& ats) -> TypeId {
        check_host_args(call, cs, hs, qualified, ats, 0);
        result_.symbols[callee] = Symbol{SymKind::host, host_index(hs, qualified)};
        const auto t = host_result_type(hs, call, qualified);
        ast_.node(call).type = (t == kInvalidTypeId && hs.results.empty()) ? t_void() : t;
        return t;
    }

    [[nodiscard]] auto is_scalar(TypeId id) -> bool {
        const auto t = ast_.type(id);
        return is_integer(t) || is_float(t) || t.prim == Prim::bool_ || t.prim == Prim::string_;
    }

    /// `chan<T>` 的元素类型（非通道返回 kInvalidTypeId）。
    [[nodiscard]] auto chan_elem_of(TypeId id) -> TypeId {
        if (id == kInvalidTypeId) return kInvalidTypeId;
        const auto t = ast_.type(id);
        if (t.prim != Prim::chan_) return kInvalidTypeId;
        const auto args = ast_.type_args_at(t.args);
        return args.empty() ? kInvalidTypeId : args[0];
    }

    /// 通道值要能上栈：整数/布尔之外的元素类型在 v0.3 无法单值承载。
    [[nodiscard]] auto is_chan_elem(TypeId id) -> bool {
        if (id == kInvalidTypeId) return false;
        const auto t = ast_.type(id);
        return is_integer(t) || t.prim == Prim::bool_;
    }

    [[nodiscard]] auto tname(TypeId id) -> std::string {
        return cupel::sema::type_name(ast_, id);
    }

    /// 数值提升：同族取宽者；int 与 float 混合时提升到 float（与 C++ 算术转换一致）。
    [[nodiscard]] auto unify_numeric(TypeId a, TypeId b) -> TypeId {
        const auto ta = ast_.type(a);
        const auto tb = ast_.type(b);
        if (a == b) return a;
        if (is_float(ta) && is_float(tb)) {
            return (ta.prim == Prim::float64 || tb.prim == Prim::float64) ? t_prim(Prim::float64)
                                                                          : t_prim(Prim::float32);
        }
        if (is_float(ta)) return a;
        if (is_float(tb)) return b;
        // 整数：宽度大者胜
        auto width = [](Prim p) {
            switch (p) {
                case Prim::int8:
                case Prim::uint8: return 1;
                case Prim::int16:
                case Prim::uint16: return 2;
                case Prim::int32:
                case Prim::uint32: return 4;
                default: return 8;
            }
        };
        return width(ta.prim) >= width(tb.prim) ? a : b;
    }

    // —— 作用域 ——
    struct Scope {
        std::unordered_map<std::uint32_t, SlotBinding> names{};
    };

    [[nodiscard]] auto lookup(std::uint32_t name) -> std::optional<SlotBinding> {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (auto f = it->names.find(name); f != it->names.end()) return f->second;
        }
        return std::nullopt;
    }

    /// 可写的名字查找：泛型 lambda 的绑定要在第一次调用点把占位类型回填成具体签名。
    [[nodiscard]] auto lookup_mut(std::uint32_t name) -> SlotBinding* {
        for (auto it = scopes_.rbegin(); it != scopes_.rend(); ++it) {
            if (auto f = it->names.find(name); f != it->names.end()) return &f->second;
        }
        return nullptr;
    }

    auto declare(std::uint32_t name, TypeId type, bool is_param, NodeId decl,
                 bool is_const = false) -> std::uint32_t {
        auto& scope = scopes_.back();
        if (scope.names.contains(name)) {
            error_at(ErrCode::sema_duplicate_symbol, decl,
                     std::format("同一作用域内重复声明 '{}'", ast_.name_text(name)));
        }
        const auto slot = static_cast<std::uint32_t>(cur_func().slot_types.size());
        cur_func().slot_types.push_back(to_valtype(ast_.type(type)));
        cur_func().slot_ast_types.push_back(type);
        cur_func().local_count = static_cast<std::uint32_t>(cur_func().slot_types.size());
        scope.names.emplace(name, SlotBinding{slot, type, is_param, is_const});
        result_.symbols[decl] = Symbol{SymKind::local, slot};
        return slot;
    }

    /// `static` 局部允许的存储类型：标量、`std::string`、枚举，以及**非托管的用户类型**
    /// （§22.3.1 第 6 条 / F22：静态对象槽 + 退出期逆序析构）。
    ///
    /// 判据（与 lower 的静态槽通路一一对应）：
    ///   - 标量/string/枚举：模块级 wasm global 直接承载（既有通路）；
    ///   - `Prim::user` 且 `TypeInfo::is_managed == false`：数据区里的静态对象槽，
    ///     global 存槽地址；lowering 在 guard 的成功分支里就地构造，并把
    ///     `(槽地址, 析构函数索引)` 登记进退出期 LIFO 表；
    ///   - **图类型**（`TypeInfo::is_managed == true`）仍拒绝：它的销毁终点是 GC
    ///     回收点（§22.6），没有"退出期析构"可登记；变量里只是 4 字节句柄，
    ///     也没有静态对象槽可用。
    ///   - 容器（vector/map/set/optional/pair/unique_ptr/…）仍拒绝：它们是 12/4 字节
    ///     控制块，静态槽布局与析构登记还没接（不在本轮范围）。
    [[nodiscard]] auto static_local_storage_ok(const TypeRef& t) const noexcept -> bool {
        switch (t.prim) {
            case Prim::bool_:
            case Prim::int8:
            case Prim::int16:
            case Prim::int32:
            case Prim::int64:
            case Prim::uint8:
            case Prim::uint16:
            case Prim::uint32:
            case Prim::uint64:
            case Prim::float32:
            case Prim::float64:
            case Prim::char8:
            case Prim::char16:
            case Prim::string_:
            case Prim::enum_: return true;
            case Prim::user: {
                const auto idx = result_.type_of_name(t.pointee);
                return idx != kNoType && !result_.types[idx].is_managed;
            }
            default: return false;
        }
    }

    /// 把一个 `static` 局部登记成模块级全局（真正可见性仍由作用域管）：
    /// `GlobalInfo` 追加一条 `is_static_local` 记录，作用域里绑成 `SymKind::global`。
    /// 这样读/写/复合赋值直接复用既有的"模块级变量走 wasm global"降级通路，
    /// 不需要在 lower 里再造一套局部变量语义。
    void add_static_local(NodeId decl, std::uint32_t name, TypeId type) {
        auto& scope = scopes_.back();
        if (scope.names.contains(name)) {
            error_at(ErrCode::sema_duplicate_symbol, decl,
                     std::format("同一作用域内重复声明 '{}'", ast_.name_text(name)));
            return;
        }
        const auto gi = static_cast<std::uint32_t>(result_.globals.size());
        const bool is_const = ast_.node(decl).pass == Pass::const_;
        // static 局部是**进程内一份**（C++ magic statics）：存的是共享全局，
        // 既参与 `cupel.threads` 的 shared 集合，也让 atomic guard 落在共享单元上。
        result_.globals.push_back(GlobalInfo{name, type, decl, /*init_bits=*/0,
                                             /*is_shared=*/true, is_const,
                                             /*is_static_local=*/true});
        scope.names.emplace(name, SlotBinding{gi, type, false, is_const, SymKind::global});
        result_.symbols[decl] = Symbol{SymKind::global, gi, is_const};
    }

    // —— 类型表（§2.1 类型定义；§4 布局）——
    void collect_types() {
        collect_types_in(ast_.root());
        // 枚举类型规范化必须在 layout_type 之前：布局按 prim 判定标量/聚合，
        // 池里还是 `user` 的枚举会被当成用户对象（要对象槽、要析构）。
        canonicalize_enums();
        classify_graph_types();  // §22.2：图类型由类型引用图自动判定（v0.21 起没有 @managed）
        for (std::uint32_t i = 0; i < result_.types.size(); ++i) layout_type(i);
        for (std::uint32_t i = 0; i < result_.types.size(); ++i) build_vtable(i);
    }

    // —— 成员默认值（§4：`T: type = { x: i64 = <expr>; }`）——

    /// 把成员默认值表达式送进 `analyze_expr`。
    ///
    /// 默认值不写在任何函数体里，旧实现整个跳过分析，于是：
    ///   * 类型错误要等 lowering 才暴露（甚至静默）；
    ///   * `o: std::optional<i64> = 5` 的 `5` 不会被识别成"载荷"，lowering 的装箱
    ///     判定（看 `ast_.node(arg).type`）拿不到正确类型，读回 `value()` 得 0；
    ///   * 默认值里引用的全局/常量没有符号，lowering 按名字还原不了。
    ///
    /// 可见名字（与"默认值在对象构造前求值"的语义一致）：
    ///   * 模块级变量/常量、枚举成员、函数（含宿主函数）、类型名（构造）；
    ///   * **不可见**：`this` 与本类型的成员/方法——没有接收者（C++ 同样禁止），
    ///     命中即报错，而不是让它在 lowering 里静默变成别的意思。
    ///
    /// 时机：`collect_types()`（类型池 + 布局）、`collect_globals()`（模块级名字）
    /// 之后、函数体分析之前——默认值可以引用全局常量、调用函数、构造别的类型。
    /// 泛型类型实例在分析过程中才会被克隆，所以 `run()` 末尾还会补一遍（按下标去重）。
    void analyze_member_defaults() {
        // 分析期间可能实例化泛型类型/函数，会重置分析器状态：先保存再恢复。
        auto saved_scopes = std::move(scopes_);
        const auto saved_type = current_type_;
        const auto saved_return = current_return_;
        const auto saved_func = current_func_index_;
        const auto saved_outer = capture_outer_;
        const bool saved_unsafe = in_unsafe_;
        // `declare()` 需要一个 FuncInfo 承载槽位（默认值里可以有块表达式）；
        // 分析结束就移除它——它不是真的 wasm 函数，不能进产物。
        result_.funcs.push_back(FuncInfo{});
        const auto scratch = static_cast<std::uint32_t>(result_.funcs.size()) - 1u;
        current_func_index_ = scratch;
        current_return_ = kInvalidTypeId;
        capture_outer_ = kNoOuter;
        scopes_.clear();
        scopes_.emplace_back();

        // 按索引遍历（size 每轮重取）：分析可能实例化泛型类型、让 vector 重新分配。
        for (std::uint32_t i = 0; i < result_.types.size(); ++i) {
            if (!analyzed_defaults_.insert(i).second) continue;
            if (result_.types[i].is_enum) continue;  // 枚举没有字段
            // 让裸名字按"类作用域"解析，才能识别出"引用了成员/方法"并明确拒绝。
            current_type_ = i;
            // 成员表按值拷一份：analyze_expr 可能让 `result_.types` 重分配。
            const auto members = result_.types[i].members;
            for (const auto& m : members) {
                if (m.inherited || m.init == kNoNode) continue;
                analyze_one_member_default(m);
            }
        }

        current_func_index_ = saved_func;
        result_.funcs.erase(result_.funcs.begin() + static_cast<std::ptrdiff_t>(scratch));
        current_type_ = saved_type;
        current_return_ = saved_return;
        capture_outer_ = saved_outer;
        in_unsafe_ = saved_unsafe;
        scopes_ = std::move(saved_scopes);
    }

    /// 一个成员默认值：分析 + 类型检查 + 明确拒绝 `this`/成员引用。
    void analyze_one_member_default(const MemberLayout& m) {
        const auto init = m.init;
        const auto mname = ast_.name_text(m.name);
        // `this` 没有接收者可用。先给一条明确诊断，并跳过该默认值的分析——否则还会
        // 跟一条"未声明的标识符 this"，反而看不出真正原因。
        if (contains_name(init, "this")) {
            error_at(ErrCode::sema_type_mismatch, init,
                     std::format("成员 '{}' 的默认值不能引用 this"
                                 "（默认值在对象构造前求值，没有接收者）",
                                 mname));
            return;
        }
        const auto vt = analyze_expr(init, m.type);
        // 本类型的成员/方法同样不可见（旧实现能"过"，只是因为它根本没分析）。
        if (report_member_refs_in_default(init, mname)) return;
        if (vt == kInvalidTypeId) return;
        // `()` / `T()` 默认构造：目标类型由成员声明给出，不做 assignable 判定
        // （与局部声明 `x: T = ()` 的规则一致）。
        if (ast_.node(init).kind == NodeKind::default_init) return;
        // 枚举字段的默认值由 layout_type 里的专门校验负责（它会给出"必须是本枚举
        // 成员，例如 `Color::red`"这种可操作的改写建议）；这里不再叠一条泛化的
        // 类型不符，避免同一个错误报两遍。
        if (ast_.type(m.type).prim == Prim::enum_) return;
        if (!assignable(m.type, vt)) {
            error_at(ErrCode::sema_type_mismatch, init,
                     std::format("成员 '{}' 的默认值类型应为 {}，实际 {}", mname,
                                 tname(m.type), tname(vt)));
        }
    }

    /// 子树里是否出现某个名字（`this` 的显式拒绝用；与解析结果无关）。
    [[nodiscard]] auto contains_name(NodeId e, std::string_view text) const -> bool {
        if (e == kNoNode) return false;
        if (ast_.node(e).kind == NodeKind::name && ast_.name_text(ast_.node(e).a) == text) {
            return true;
        }
        for (auto c : ast_.children(e)) {
            if (contains_name(c, text)) return true;
        }
        return false;
    }

    /// 默认值里出现"本类型成员/方法"就报错。判据是名字解析结果：普通名字查找里
    /// 局部/全局先于成员，所以这里不会把同名的全局误判成成员。
    auto report_member_refs_in_default(NodeId e, std::string_view mname) -> bool {
        bool bad = false;
        std::function<void(NodeId)> walk = [&](NodeId id) {
            if (id == kNoNode) return;
            if (ast_.node(id).kind == NodeKind::name) {
                const auto kind = result_.symbols[id].kind;
                if (kind == SymKind::member || kind == SymKind::method) {
                    error_at(ErrCode::sema_type_mismatch, id,
                             std::format("成员 '{}' 的默认值不能引用成员或方法 '{}'"
                                         "（默认值在对象构造前求值，没有 this）",
                                         mname, ast_.name_text(ast_.node(id).a)));
                    bad = true;
                }
            }
            for (auto c : ast_.children(id)) walk(c);
        };
        walk(e);
        return bad;
    }

    /// 具体类型的方法表：对基类（接口）的每个虚函数找 `override` 实现。
    /// 虚析构固定占最后一个槽：unique_ptr 通过基类指针销毁派生对象就靠它（§22.7）。
    void build_vtable(std::uint32_t idx) {
        if (idx >= result_.types.size()) return;
        auto& ti = result_.types[idx];
        if (ti.base == kNoType) {
            // 没有基类但自己声明了虚函数：方法表 = 自己的虚函数 + 虚析构槽。
            // **@interface 例外**：它是纯虚集合、从不实例化，不该有自己的方法表
            // （给它建表会把 table 0 的槽位错开，接口派发立刻错类型）。
            if (!ti.is_interface && !ti.virtuals.empty()) {
                ti.vtable = ti.virtuals;
                ti.vtable.push_back(ti.dtor);
            }
            return;
        }
        const auto bi = type_index_of(ti.base);
        if (bi == kNoType) return;
        auto& base = result_.types[bi];
        if (!base.is_interface && !base.is_polymorphic) {
            // 纯数据基类（没有虚函数）：继承就是"基类子对象 + 派生字段"的值组合，
            // 不需要方法表。派生类本来也不需要 vptr。
            ti.vtable.clear();
            return;
        }
        ti.vtable.clear();
        for (auto v : base.virtuals) {
            const auto vn = ast_.name_text(ast_.node(v).a);
            NodeId impl = kNoNode;
            for (auto m : ti.methods) {
                if (ast_.name_text(ast_.node(m).a) != vn) continue;
                if ((ast_.node(m).flags & kFlagOverride) == 0) continue;
                impl = m;
                break;
            }
            if (impl == kNoNode) {
                // §22：普通基类的虚函数**有函数体**时可以直接继承（不像 @interface 是纯虚）。
                if (!base.is_interface && (ast_.node(v).flags & kFlagNoBody) == 0) {
                    impl = v;
                } else {
                    error_at(ErrCode::sema_type_mismatch, ti.decl,
                             std::format("类型 '{}' 没有实现接口 '{}' 的虚函数 '{}'（要标 override）",
                                         ast_.name_text(ti.name), ast_.name_text(base.name), vn));
                }
            }
            if (impl != kNoNode) {
                // final：基类已把该虚函数标 final 的，这里不能再 override（§2.2）
                const auto vpos = std::ranges::find(base.virtuals, v);
                if (vpos != base.virtuals.end()) {
                    const auto slot = static_cast<std::size_t>(vpos - base.virtuals.begin());
                    if (slot < base.vtable.size()) {
                        const auto base_impl = base.vtable[slot];
                        if (base_impl != kNoNode &&
                            (ast_.node(base_impl).flags & kFlagFinal) != 0) {
                            error_at(ErrCode::sema_type_mismatch, impl,
                                     std::format("虚函数 '{}' 在 '{}' 里已标 final，不能再 override",
                                                 vn, ast_.name_text(base.name)));
                        }
                    }
                }
            }
            ti.vtable.push_back(impl);
        }
        ti.vtable.push_back(ti.dtor);  // 虚析构槽（kNoNode = 用合成的成员析构）
    }

    void collect_types_in(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::type_decl) {
                auto& n = ast_.node(c);
                if ((n.flags & kFlagForward) != 0) continue;
                // 类型别名（`name : type == Target`）在 parser 已展开，这里不建 TypeInfo。
                if (n.b != kInvalidType) continue;
                // 枚举（`T: @enum type = { red; green; blue; }`，§2.2）：
                // 成员名按声明顺序从 0 编号；值不可重复（打印名字要做 值→名字 映射）。
                // 枚举不走泛型/图类型/布局的常规通路（没有字段、没有方法、没有析构）。
                const bool is_enum = (n.flags & kFlagEnum) != 0;
                if (is_enum) {
                    TypeInfo et{};
                    et.decl = c;
                    et.name = n.a;
                    et.is_enum = true;
                    et.size = 4;
                    et.align = 4;
                    et.laid_out = true;
                    for (auto m : ast_.children(c)) {
                        const auto& mn = ast_.node(m);
                        if (mn.kind == NodeKind::enum_member) {
                            for (const auto& ev : et.enum_values) {
                                if (ev.name == mn.a) {
                                    error_at(ErrCode::sema_duplicate_symbol, m,
                                             std::format("枚举成员 '{}' 重复声明",
                                                         ast_.name_text(mn.a)));
                                }
                            }
                            et.enum_values.push_back(EnumValue{
                                mn.a, static_cast<std::int32_t>(et.enum_values.size())});
                            continue;
                        }
                        if (mn.kind == NodeKind::type_param) {
                            error_at(ErrCode::low_unsupported, m,
                                     "不支持泛型枚举：枚举成员是编译期常量，不能依赖类型参数");
                            continue;
                        }
                        if (mn.kind == NodeKind::requires_clause) {
                            error_at(ErrCode::low_unsupported, m,
                                     "枚举不支持 requires 特化");
                            continue;
                        }
                        // 其余子节点（成员变量/成员函数）在 parser 已经被拒；
                        // 走到这里说明有一条我没料到的解析路径，明说而不是静默忽略。
                        error_at(ErrCode::sema_type_mismatch, m,
                                 std::format("枚举 '{}' 的体内只允许成员名（`red; green; ...`）",
                                             ast_.name_text(n.a)));
                    }
                    if (et.enum_values.empty()) {
                        error_at(ErrCode::sema_type_mismatch, c,
                                 std::format("枚举 '{}' 至少要有一个成员", ast_.name_text(n.a)));
                    }
                    if (types_by_name_.contains(n.a)) {
                        error_at(ErrCode::sema_duplicate_symbol, c,
                                 std::format("类型 '{}' 重复定义", ast_.name_text(n.a)));
                        continue;
                    }
                    const auto idx = static_cast<std::uint32_t>(result_.types.size());
                    types_by_name_.emplace(n.a, idx);
                    type_by_decl_.emplace(c, idx);
                    result_.types.push_back(std::move(et));
                    continue;
                }
                // 泛型类型声明只登记，等实例化点克隆（§2.9）
                bool is_generic = false;
                for (auto m : ast_.children(c)) {
                    if (ast_.node(m).kind == NodeKind::type_param) is_generic = true;
                }
                if (is_generic) {
                    // 同名多声明（主模板 + 带 `requires` 的特化）按声明顺序收集，
                    // 实例化时优先选满足条件的特化（FEAT-SPEC-002）。
                    generic_types_[n.a].push_back(c);
                    continue;
                }
                if (types_by_name_.contains(n.a)) {
                    error_at(ErrCode::sema_duplicate_symbol, c,
                             std::format("类型 '{}' 重复定义", ast_.name_text(n.a)));
                    continue;
                }
                TypeInfo ti{};
                ti.decl = c;
                ti.name = n.a;
                ti.is_value = (n.flags & kFlagValueType) != 0;
                ti.is_interface = (n.flags & kFlagInterface) != 0;
                // §22.2（v0.21）：`@managed` 已删除——图类型由类型引用图自动判定
                // （自环 / SCC > 1），用户不标注。保留报错而不是静默忽略：旧写法看起来
                // "还在生效"会让人误判语义（真判定已改为形状驱动）。
                if ((n.flags & kFlagManaged) != 0) {
                    error_at(ErrCode::sema_type_mismatch, c,
                             "@managed 已在 v0.21 删除：图类型由类型引用图自动判定（§22.2），"
                             "写成自引用字段即可（例如 next: std::optional<T>）");
                }
                const auto idx = static_cast<std::uint32_t>(result_.types.size());
                types_by_name_.emplace(n.a, idx);
                type_by_decl_.emplace(c, idx);
                result_.types.push_back(std::move(ti));
                for (auto m : ast_.children(c)) {
                    if (ast_.node(m).kind != NodeKind::func_decl) continue;
                    func_owner_.emplace(m, idx);
                    func_order_.push_back(m);  // 成员函数同样要过一遍分析流程
                }
            }
            collect_types_in(c);
        }
    }

    [[nodiscard]] auto owner_type_of(NodeId fn) const -> std::uint32_t {
        if (auto it = func_owner_.find(fn); it != func_owner_.end()) return it->second;
        return kNoType;
    }

    /// 把类型池里 `Prim::user` + 枚举名的条目**就地**改写成 `Prim::enum_`（§2.2）。
    ///
    /// 为什么必须改池里那一格而不是"用的时候再判"：TypeId 的身份在 sema/lowering 里
    /// 到处当键用（槽类型、`to == from`、`lt == rt`、泛型实参），同一种类型只能有一个 id。
    /// parser 不知道某个名字日后会被声明成枚举，先建成 `user`；sema 认识类型声明之后就
    /// 地纠正，之后 `add_type({enum_, Color})` 的去重会命中同一格。
    /// 前提：枚举名不能同时是泛型实例（`args == 0`），由"不支持泛型枚举"保证。
    void canonicalize_enums() {
        for (std::uint32_t i = 1; i < ast_.type_count(); ++i) {
            const auto t = ast_.type(static_cast<TypeId>(i));
            if (t.prim != Prim::user || t.args != 0) continue;
            const auto it = types_by_name_.find(t.pointee);
            if (it == types_by_name_.end() || !result_.types[it->second].is_enum) continue;
            TypeRef e{};
            e.prim = Prim::enum_;
            e.pointee = t.pointee;
            ast_.set_type(static_cast<TypeId>(i), e);
        }
    }

    /// 枚举类型的规范 TypeId（`pointee` 是枚举名）；非枚举名会得到一个普通 `user` id。
    [[nodiscard]] auto t_enum(std::uint32_t name) -> TypeId {
        TypeRef r{};
        r.prim = Prim::enum_;
        r.pointee = name;
        return ast_.add_type(r);
    }

    /// TypeId → 枚举类型下标（不是枚举返回 kNoType）。
    [[nodiscard]] auto enum_index_of(TypeId t) const -> std::uint32_t {
        const auto r = ast_.type(t);
        if (r.prim != Prim::enum_) return kNoType;
        if (auto it = types_by_name_.find(r.pointee); it != types_by_name_.end()) {
            return it->second;
        }
        return kNoType;
    }

    /// 名字 → 枚举类型下标（不是枚举或不存在返回 kNoType）。
    [[nodiscard]] auto enum_index_by_name(std::uint32_t name) const -> std::uint32_t {
        if (auto it = types_by_name_.find(name); it != types_by_name_.end()) {
            return result_.types[it->second].is_enum ? it->second : kNoType;
        }
        return kNoType;
    }

    /// `Color::red` → 枚举成员查找结果。
    struct EnumMemberLookup {
        bool prefix_is_enum{false};  // `::` 左边确实声明成了枚举
        bool found{false};           // 成员命中
        std::uint32_t enum_name{0};  // 枚举名（名字池 id）
        std::int32_t value{0};
    };

    /// 按整名（`Color::red`）查枚举成员。**不 intern**（sema 里避免动名字池）。
    [[nodiscard]] auto lookup_enum_member(std::uint32_t full_name) const -> EnumMemberLookup {
        EnumMemberLookup r{};
        const auto text = ast_.name_text(full_name);
        const auto sep = text.rfind("::");
        if (sep == std::string_view::npos) return r;
        const auto prefix = text.substr(0, sep);
        const auto member = text.substr(sep + 2);
        for (const auto& [nm, idx] : types_by_name_) {
            if (!result_.types[idx].is_enum) continue;
            if (ast_.name_text(nm) != prefix) continue;
            r.prefix_is_enum = true;
            r.enum_name = nm;
            for (const auto& ev : result_.types[idx].enum_values) {
                if (ast_.name_text(ev.name) == member) {
                    r.found = true;
                    r.value = ev.value;
                    return r;
                }
            }
            return r;
        }
        return r;
    }

    /// 枚举成员列表（诊断用）：`red / green / blue`。
    [[nodiscard]] auto enum_member_list(std::uint32_t enum_idx) const -> std::string {
        std::string out;
        if (enum_idx >= result_.types.size()) return out;
        for (const auto& ev : result_.types[enum_idx].enum_values) {
            if (!out.empty()) out += " / ";
            out += ast_.name_text(ev.name);
        }
        return out;
    }

    [[nodiscard]] auto type_index_of(TypeId t) const -> std::uint32_t {
        const auto r = ast_.type(t);
        if (r.prim != Prim::user) return kNoType;
        if (auto it = types_by_name_.find(r.pointee); it != types_by_name_.end()) return it->second;
        return kNoType;
    }

    /// `@managed` 类型的引用（变量/成员/形参/返回值）：语义上是一个 GC 句柄。
    [[nodiscard]] auto is_managed_type(TypeId t) const -> bool {
        const auto idx = type_index_of(t);
        return idx != kNoType && result_.types[idx].is_managed;
    }

    [[nodiscard]] static auto prim_size(Prim p) noexcept -> std::uint32_t {
        switch (p) {
            case Prim::bool_:
            case Prim::int8:
            case Prim::uint8:
            case Prim::char8: return 1;
            case Prim::int16:
            case Prim::uint16:
            case Prim::char16: return 2;
            case Prim::int64:
            case Prim::uint64:
            case Prim::float64: return 8;
            case Prim::void_: return 0;
            default: return 4;
        }
    }

    /// 大小与对齐（用户类型按布局递归求值；未定义类型按句柄宽度占位）。
    [[nodiscard]] auto size_align_of(TypeId t) -> std::pair<std::uint32_t, std::uint32_t> {
        const auto r = ast_.type(t);
        if (r.prim == Prim::user) {
            auto it = types_by_name_.find(r.pointee);
            if (it == types_by_name_.end()) return {4, 4};
            // @managed 的引用只有 4 字节句柄：成员/局部/形参都按这个宽度排布。
            // 对象载荷尺寸由 layout_type 单独给出（分配器读 ti.size）。
            layout_type(it->second);
            if (result_.types[it->second].is_managed) return {4, 4};
            return {result_.types[it->second].size, result_.types[it->second].align};
        }
        if (r.prim == Prim::atomic_) return {8, 8};  // v0.3 只支持 atomic<i64>
        if (r.prim == Prim::vector_) return {12, 4};  // {ptr,len,cap} 三格
        if (r.prim == Prim::span_) return {12, 4};    // {ptr,len,cap=0}，cap 不用
        if (r.prim == Prim::map_) return {4, 4};     // 宿主侧有序表的句柄
        if (r.prim == Prim::set_) return {4, 4};     // 宿主侧有序集合的句柄
        if (r.prim == Prim::host_object_) return {4, 4};  // 宿主对象句柄
        if (r.prim == Prim::pair_) {
            const auto args = ast_.type_args_at(r.args);
            if (args.size() != 2) return {4, 4};
            const auto [s0, a0] = size_align_of(args[0]);
            const auto [s1, a1] = size_align_of(args[1]);
            const auto align = std::max(a0, a1);
            const auto off1 = (s0 + a1 - 1) / a1 * a1;
            const auto size = (off1 + s1 + align - 1) / align * align;
            return {size, align};
        }
        const auto sz = prim_size(r.prim);
        const auto al = std::max<std::uint32_t>(sz, 1);
        return {sz, al};
    }

    /// 把 `TypeId` 里出现的用户类型收集进 `out`（穿过容器/optional/pair/unique_ptr/指针）。
    void collect_ref_users(TypeId t, std::vector<std::uint32_t>& out) {
        const auto r = ast_.type(t);
        if (r.prim == Prim::user) {
            if (auto it = types_by_name_.find(r.pointee); it != types_by_name_.end()) {
                out.push_back(it->second);
            }
            return;
        }
        // 枚举是 4 字节标量：`pointee` 是**名字池 id**，不是 TypeId，绝不能当引用边递归
        // （否则会把名字 id 当 TypeId 查出一个无关类型，凭空造出 SCC 把类型标成图类型）。
        if (r.prim == Prim::enum_) return;
        if (r.pointee != 0 && r.pointee != kNoNode) {
            // `*T` / `unique_ptr<T>`：pointee 里存的是元素/被指类型
            collect_ref_users(r.pointee, out);
        }
        for (const auto a : ast_.type_args_at(r.args)) collect_ref_users(a, out);
    }

    /// §22.2：按**类型引用图**自动判定图类型（v0.21 删除了 `@managed`）。
    ///
    /// 规则：内联字段（值类型成员、容器元素、optional 元素）与 `*T` 字段都算边；
    /// 若类型 `T` 在图中可达自身（自环或所在 SCC > 1），则整条 SCC 都是**图类型**：
    /// 引用语义、4 字节句柄、由 GC 回收。其余是值类型（字段图含资源则为资源类型）。
    ///
    /// 这一步必须在 `layout_type` 之前跑：布局靠 `is_managed` 决定字段是 4 字节句柄
    /// 还是内联本体，否则自引用类型会按内联布局无限展开（曾经表现为 0xC0000005）。
    void classify_graph_types() {
        const auto n = static_cast<std::uint32_t>(result_.types.size());
        if (n == 0) return;
        std::vector<std::vector<std::uint32_t>> adj(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto& ti = result_.types[i];
            if (ti.is_interface) continue;  // 接口无数据成员
            for (auto m : ast_.children(ti.decl)) {
                const auto& mn = ast_.node(m);
                if (mn.kind != NodeKind::decl || mn.b == kInvalidType) continue;
                collect_ref_users(mn.b, adj[i]);
            }
            if (ti.base != kNoType) {
                if (const auto bi = type_index_of(ti.base); bi != kNoType) adj[i].push_back(bi);
            }
            // 去重 + 去自环（自环单独记，用作"SCC 大小为 1 但成环"的判据）
            std::sort(adj[i].begin(), adj[i].end());
            adj[i].erase(std::unique(adj[i].begin(), adj[i].end()), adj[i].end());
        }

        // Tarjan SCC（迭代式，避免深递归）
        std::vector<std::int32_t> index(n, -1), low(n, 0), comp(n, -1);
        std::vector<bool> on_stack(n, false);
        std::vector<std::uint32_t> stack{}, visit{};
        std::int32_t next_index = 0, comp_count = 0;
        for (std::uint32_t root = 0; root < n; ++root) {
            if (index[root] != -1) continue;
            visit.clear();
            visit.push_back(root);
            while (!visit.empty()) {
                const auto v = visit.back();
                if (index[v] == -1) {
                    index[v] = low[v] = next_index++;
                    stack.push_back(v);
                    on_stack[v] = true;
                }
                bool pushed_child = false;
                for (const auto w : adj[v]) {
                    if (index[w] == -1) {
                        visit.push_back(w);
                        pushed_child = true;
                        break;
                    }
                    if (on_stack[w]) low[v] = std::min(low[v], index[w]);
                }
                if (pushed_child) continue;
                if (low[v] == index[v]) {
                    while (true) {
                        const auto w = stack.back();
                        stack.pop_back();
                        on_stack[w] = false;
                        comp[w] = comp_count;
                        low[w] = index[v];
                        if (w == v) break;
                    }
                    ++comp_count;
                }
                visit.pop_back();
                if (!visit.empty()) {
                    const auto parent = visit.back();
                    low[parent] = std::min(low[parent], low[v]);
                }
            }
        }

        std::vector<std::uint32_t> comp_size(static_cast<std::size_t>(comp_count), 0);
        for (std::uint32_t i = 0; i < n; ++i) ++comp_size[static_cast<std::size_t>(comp[i])];
        for (std::uint32_t i = 0; i < n; ++i) {
            const auto c = static_cast<std::size_t>(comp[i]);
            bool cyclic = comp_size[c] > 1;
            if (!cyclic) {
                for (const auto w : adj[i]) {
                    if (w == i) {
                        cyclic = true;
                        break;
                    }
                }
            }
            if (!cyclic) continue;
            auto& ti = result_.types[i];
            if (ti.is_interface) continue;
            ti.is_graph = true;
            ti.is_managed = true;  // 布局/降级沿用图类型的既有通路（4 字节句柄）
        }

        // 资源类型：不是图类型、但字段图（递归）里含 fd/锁 ⇒ 仅可移动、必须静态终点。
        for (std::uint32_t i = 0; i < n; ++i) {
            auto& ti = result_.types[i];
            if (ti.is_graph || ti.is_interface) continue;
            ti.is_resource = graph_holds_resource(i, {});
        }

        // §22.5（I3）：图类型不得持有资源字段（fd / socket / 锁 / 不可拷贝句柄）——
        // 图类型的析构在 GC 回收点执行、时机不确定，"确定时刻释放"的资源必须走静态终点。
        // 这是编译期硬约束：不是警告，也不是运行期检查。
        for (std::uint32_t i = 0; i < n; ++i) {
            auto& ti = result_.types[i];
            if (!ti.is_graph) continue;
            if (graph_holds_resource(i, {})) {
                error_at(ErrCode::sema_type_mismatch, ti.decl,
                         std::format("图类型 '{}' 不能持有资源字段：fd/锁/不可拷贝句柄的释放"
                                     "时刻必须确定，而图类型的析构在 GC 回收点执行（§22.5）",
                                     ast_.name_text(ti.name)));
            }
        }
    }

    /// 类型 `idx` 的内联字段图里是否含资源类型（§22.1 的资源类型：fd/锁/不可拷贝句柄）。
    /// 只走**内联**边（字段本体），指针/optional 指向的对象不算"持有资源"。
    auto graph_holds_resource(std::uint32_t idx, std::vector<bool> seen) -> bool {
        if (idx >= result_.types.size()) return false;
        if (seen.size() <= idx) seen.resize(result_.types.size(), false);
        if (seen[idx]) return false;
        seen[idx] = true;
        const auto& ti = result_.types[idx];
        for (auto m : ast_.children(ti.decl)) {
            const auto& mn = ast_.node(m);
            if (mn.kind != NodeKind::decl || mn.b == kInvalidType) continue;
            const auto r = ast_.type(mn.b);
            if (r.prim == Prim::file_ || r.prim == Prim::mutex_ || r.prim == Prim::lock_) {
                return true;
            }
            // 内联的容器/optional/pair：元素也按内联看待（vector<T> 的元素在 GC 堆上，
            // 但这里只关心"资源本体的释放时刻"——资源不放容器里，保守起见仍然递归）
            if (r.prim == Prim::user) {
                if (const auto fi = type_index_of(mn.b); fi != kNoType &&
                                                       graph_holds_resource(fi, seen)) {
                    return true;
                }
            } else if (r.prim == Prim::pair_ || r.prim == Prim::vector_ ||
                       r.prim == Prim::optional_) {
                for (const auto a : ast_.type_args_at(r.args)) {
                    const auto ar = ast_.type(a);
                    if (ar.prim == Prim::file_ || ar.prim == Prim::mutex_ ||
                        ar.prim == Prim::lock_) {
                        return true;
                    }
                    if (ar.prim == Prim::user) {
                        if (const auto fi = type_index_of(a); fi != kNoType &&
                                                             graph_holds_resource(fi, seen)) {
                            return true;
                        }
                    }
                }
            }
        }
        return false;
    }

    void layout_type(std::uint32_t idx) {
        if (idx >= result_.types.size()) return;
        auto& ti = result_.types[idx];
        if (ti.laid_out || ti.laying_out) return;
        ti.laying_out = true;
        // @interface：没有数据成员，唯一的隐式字段是方法表指针（vptr，4 字节）。
        // 所有函数都是纯虚，槽位 = 声明顺序。
        if (ti.is_interface) {
            for (auto m : ast_.children(ti.decl)) {
                if (ast_.node(m).kind != NodeKind::func_decl) continue;
                if ((ast_.node(m).flags & kFlagNoBody) == 0) {
                    error_at(ErrCode::sema_type_mismatch, m,
                             std::format("@interface '{}' 的成员函数必须是纯虚（只有声明）",
                                         ast_.name_text(ti.name)));
                }
                ti.virtuals.push_back(m);
                ti.methods.push_back(m);  // 让成员调用解析能在接口上找到它们
            }
            ti.size = 4;
            ti.align = 4;
            ti.laying_out = false;
            ti.laid_out = true;
            return;
        }
        // §22（v0.20）：**任意类**都可以有虚函数——不只是 @interface。
        // 含虚函数的类型是多态的：对象首位放 vptr（4 字节），走 table 0 的 call_indirect。
        for (auto m : ast_.children(ti.decl)) {
            if (ast_.node(m).kind != NodeKind::func_decl) continue;
            if ((ast_.node(m).flags & kFlagVirtual) == 0) continue;
            ti.virtuals.push_back(m);
            ti.is_polymorphic = true;
        }

        std::uint32_t off = 0;
        std::uint32_t align = 1;
        if (ti.is_polymorphic) {
            off = 4;  // vptr
            align = 4;
        }
        for (auto m : ast_.children(ti.decl)) {
            auto& mn = ast_.node(m);
            if (mn.kind == NodeKind::func_decl) {
                classify_member_function(idx, m);
                continue;
            }
            if (mn.kind != NodeKind::decl) continue;
            // 类型体里的 `static` 不是成员：位置校验已报错，这里不建字段（否则
            // 它会以成员身份进入布局/构造/析构，错误会以更远的形式暴露）。
            if ((mn.flags & kFlagStatic) != 0) continue;
            if (mn.b == kInvalidType) {
                error_at(ErrCode::sema_type_mismatch, m, "成员变量缺少类型");
                continue;
            }
            auto [sz, al] = size_align_of(mn.b);
            for (const auto& e : ti.members) {
                if (e.name == mn.a) {
                    error_at(ErrCode::sema_duplicate_symbol, m,
                             std::format("成员 '{}' 重复声明", ast_.name_text(mn.a)));
                }
            }
            align = std::max(align, al);
            off = (off + al - 1) / al * al;
            // `this: Base = ();`：基类子对象必须是第一个字段（vptr 必须在 offset 0，
            // 否则通过基类指针派发就读不到正确的方法表）。
            if (ast_.name_text(mn.a) == "this") {
                if (ast_.type(mn.b).prim != Prim::user) {
                    error_at(ErrCode::sema_type_mismatch, m, "基类必须是用户类型");
                    continue;
                }
                if (off != 0) {
                    error_at(ErrCode::sema_type_mismatch, m,
                             "基类子对象 `this: Base` 必须是第一个成员");
                }
                const auto base_idx = type_index_of(mn.b);
                if (base_idx != kNoType) ti.base = mn.b;
                // 基类子对象占 **base 的实际尺寸**：@interface 只有 vptr（4 字节），
                // 普通多态基类是 vptr + 自己的字段，纯数据基类则只有字段。
                // 旧实现硬编码 `off = 4`，等于假设"基类只能是接口"。
                const auto* bti = base_idx != kNoType ? &result_.types[base_idx] : nullptr;
                const auto base_size = bti != nullptr ? bti->size : 4u;
                const auto base_align = bti != nullptr ? bti->align : 4u;
                off = base_size;
                align = std::max(align, base_align);
                continue;
            }
            MemberLayout ml{};
            ml.name = mn.a;
            ml.type = mn.b;
            // 枚举字段的默认值只接受本枚举成员（或 `()`）：
            // 成员默认值**不经过** analyze_expr（它在类型声明里、不在函数体里），
            // 不在这里把关的话 `c: Color = 5;` 会绕过"枚举与整数必须显式转换"，
            // 变成静默接受的 i32 —— 正是本轮要避免的那种"看起来能过"。
            if (ast_.type(mn.b).prim == Prim::enum_ && mn.first_child != kNoNode) {
                const auto& init = ast_.node(mn.first_child);
                bool default_ok = init.kind == NodeKind::default_init;
                if (!default_ok && init.kind == NodeKind::name) {
                    const auto em = lookup_enum_member(init.a);
                    default_ok = em.found && ast_.type(mn.b).pointee == em.enum_name;
                }
                if (!default_ok) {
                    error_at(ErrCode::sema_type_mismatch, mn.first_child,
                             std::format("枚举字段 '{}' 的默认值必须是本枚举成员"
                                         "（例如 `{}::red`）或 `()`",
                                         ast_.name_text(mn.a),
                                         ast_.name_text(ast_.type(mn.b).pointee)));
                }
            }
            ml.offset = off;
            ml.size = sz;
            ml.init = mn.first_child;
            ti.members.push_back(ml);
            off += sz;
        }
        ti.align = align;
        ti.size = (off + align - 1) / align * align;
        if (ti.size == 0) ti.size = align;
        // §22：把基类链上的字段**展开**进本类型的 members（带 inherited 标记）。
        // 这样 `d.tag` 在派生类型上查表就能命中，偏移与基类里的完全一致
        // （基类子对象在 offset 0）。不展开的话索引会落到基类的表里、越界。
        if (ti.base != kNoType) {
            const auto bi = type_index_of(ti.base);
            if (bi != kNoType) {
                for (const auto& bm : result_.types[bi].members) {
                    auto copy = bm;
                    copy.inherited = true;
                    ti.members.push_back(copy);
                }
            }
        }
        ti.laying_out = false;
        ti.laid_out = true;
    }

    /// `operator=` 的重载按 this 修饰符分流：out=构造，move=析构，其余=赋值/观察。
    void classify_member_function(std::uint32_t idx, NodeId fn) {
        auto& ti = result_.types[idx];
        const auto fname = ast_.name_text(ast_.node(fn).a);
        auto params = param_nodes(fn);
        const bool first_is_this = !params.empty() &&
                                   (ast_.node(params[0]).flags & kFlagThisParam) != 0;
        if (!first_is_this) {
            if (fname == "operator=") {
                error_at(ErrCode::sema_type_mismatch, fn,
                         "operator= 的第一个参数必须是 this");
            }
            ti.methods.push_back(fn);
            return;
        }
        if (fname != "operator=") {
            ti.methods.push_back(fn);
            return;
        }
        switch (ast_.node(params[0]).pass) {
            case Pass::out: ti.ctors.push_back(fn); break;
            case Pass::move_: ti.dtor = fn; break;
            default: ti.methods.push_back(fn); break;  // inout this / in this：赋值算普通成员函数
        }
    }

    [[nodiscard]] auto param_nodes(NodeId fn) const -> std::vector<NodeId> {
        std::vector<NodeId> out;
        for (auto c = ast_.node(fn).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::param) out.push_back(c);
        }
        return out;
    }

    [[nodiscard]] auto find_member(std::uint32_t tidx, std::uint32_t name) const
        -> const MemberLayout* {
        if (tidx == kNoType || tidx >= result_.types.size()) return nullptr;
        for (const auto& m : result_.types[tidx].members) {
            if (m.name == name) return &m;
        }
        // 基类子对象在偏移 0，字段偏移可直接复用（§22 的布局约定）。
        if (const auto bi = type_index_of(result_.types[tidx].base); bi != kNoType) {
            return find_member(bi, name);
        }
        return nullptr;
    }

    /// 按"实参个数"选成员函数（v0.1 不做重载决议，同元数多选一）。
    [[nodiscard]] auto find_method(std::uint32_t tidx, std::uint32_t name, std::size_t argc,
                                   bool skip_this) const -> NodeId {
        if (tidx == kNoType || tidx >= result_.types.size()) return kNoNode;
        NodeId fallback = kNoNode;
        for (auto m : result_.types[tidx].methods) {
            if (ast_.node(m).a != name) continue;
            auto params = param_nodes(m);
            if (skip_this && !params.empty() &&
                (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                params.erase(params.begin());
            }
            if (params.size() == argc) return m;
            if (fallback == kNoNode) fallback = m;
        }
        // §22：基类的方法对派生类可见（继承后可以直接调用，不必写转发的 wrapper）。
        if (const auto bi = type_index_of(result_.types[tidx].base); bi != kNoType) {
            const auto inherited = find_method(bi, name, argc, skip_this);
            if (inherited != kNoNode) return inherited;
        }
        return fallback;
    }

    [[nodiscard]] auto find_any_method(std::uint32_t tidx, std::uint32_t name) const -> NodeId {
        if (tidx == kNoType || tidx >= result_.types.size()) return kNoNode;
        for (auto m : result_.types[tidx].methods) {
            if (ast_.node(m).a == name) return m;
        }
        if (const auto bi = type_index_of(result_.types[tidx].base); bi != kNoType) {
            return find_any_method(bi, name);
        }
        return kNoNode;
    }

    /// 按实参个数选构造函数；0 个实参且没有匹配的 ctor 时返回 kNoNode（走默认初始化）。
    [[nodiscard]] auto find_ctor(std::uint32_t tidx, std::size_t argc) const -> NodeId {
        if (tidx == kNoType || tidx >= result_.types.size()) return kNoNode;
        for (auto c : result_.types[tidx].ctors) {
            auto params = param_nodes(c);
            if (!params.empty() && (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                params.erase(params.begin());
            }
            if (params.size() == argc) return c;
        }
        return kNoNode;
    }

    /// 类型名必须在文件里定义过（`std::` 句柄类型由 parser 已归一为 Prim）。
    void check_declared_type(TypeId t, NodeId at) {
        if (t == kInvalidType) return;
        const auto r = ast_.type(t);
        if (r.prim == Prim::multi_) {
            // 多值返回类型只能出现在函数返回类型位置；落变量/参数/成员都没有表示。
            error_at(ErrCode::sema_type_mismatch, at,
                     "多值返回类型不能用作变量/参数/成员类型："
                     "请在调用点写成 `(a, b) := f(...)` 解包");
            for (auto a : ast_.type_args_at(r.args)) check_declared_type(a, at);
            return;
        }
        if (r.prim == Prim::function_) {
            // 函数类型已可用：值是 funcref 表的槽号（i32），调用走 call_indirect。
            // 参数与返回类型也要各自可声明。
            for (auto a : ast_.type_args_at(r.args)) check_declared_type(a, at);
            return;
        }
        if (r.prim == Prim::pointer) {
            if (r.pointee != kInvalidType) check_declared_type(r.pointee, at);
            return;
        }
        if (r.prim == Prim::vector_ || r.prim == Prim::span_ || r.prim == Prim::unique_ptr_ ||
            r.prim == Prim::expected_ || r.prim == Prim::atomic_ ||
            r.prim == Prim::optional_ || r.prim == Prim::pair_ || r.prim == Prim::map_ ||
            r.prim == Prim::set_ || r.prim == Prim::chan_) {
            for (auto a : ast_.type_args_at(r.args)) {
                // 枚举做容器/泛型实参明确拒绝（本轮边界）：元素访问/拷贝/宿主边界都还
                // 没有对应的表示约定，放行会变成"能编译但语义没定义"。
                if (ast_.type(a).prim == Prim::enum_) {
                    error_at(ErrCode::low_unsupported, at,
                             std::format("枚举 '{}' 暂不能作为 {} 的元素/类型实参"
                                         "（边界：枚举只能当独立标量；容器请存 int）",
                                         tname(a), tname(t)));
                }
                check_declared_type(a, at);
            }
            return;
        }
        if (r.prim != Prim::user) return;
        if (types_by_name_.contains(r.pointee)) return;
        error_at(ErrCode::sema_type_mismatch, at,
                 std::format("未知类型 '{}'", ast_.name_text(r.pointee)));
    }

    [[nodiscard]] auto t_user(std::uint32_t tidx) -> TypeId {
        TypeRef r{};
        // 枚举与用户类型共用 `pointee = 名字` 的形态，但 prim 不同：
        // 用同一个入口避免"把枚举当聚合"的 TypeId 混进来（见 canonicalize_enums）。
        r.prim = result_.types[tidx].is_enum ? Prim::enum_ : Prim::user;
        r.pointee = result_.types[tidx].name;
        return ast_.add_type(r);
    }

    /// 整数类型（范围 for 的下标检查用）。
    [[nodiscard]] auto is_integer_type(TypeId t) -> bool {
        switch (ast_.type(t).prim) {
            case Prim::int32: case Prim::int64: case Prim::uint64:
            case Prim::uint32: return true;
            default: return false;
        }
    }

    /// vector 元素的三类之一：标量数值（直接存取，无构造/析构）。
    [[nodiscard]] static auto is_scalar_elem(Prim p) noexcept -> bool {
        switch (p) {
            case Prim::int32: case Prim::int64: case Prim::uint32: case Prim::uint64:
            case Prim::float32: case Prim::float64: case Prim::bool_: return true;
            default: return false;
        }
    }

    [[nodiscard]] auto t_vector_of(TypeId elem) -> TypeId {
        TypeRef r{};
        r.prim = Prim::vector_;
        r.args = ast_.add_type_args(std::vector<TypeId>{elem});
        return ast_.add_type(r);
    }

    [[nodiscard]] auto t_span_of(TypeId elem) -> TypeId {
        TypeRef r{};
        r.prim = Prim::span_;
        r.args = ast_.add_type_args(std::vector<TypeId>{elem});
        return ast_.add_type(r);
    }

    /// `std::optional<T>`（值类型）：16 字节装箱，句柄 0 = 空。
    [[nodiscard]] auto t_optional_of(TypeId inner) -> TypeId {
        TypeRef r{};
        r.prim = Prim::optional_;
        r.args = ast_.add_type_args(std::vector<TypeId>{inner});
        return ast_.add_type(r);
    }

    /// `std::span<T>` 的 T（非 span 返回 kInvalidTypeId）。
    [[nodiscard]] auto span_elem_of(TypeId id) -> TypeId {
        if (id == kInvalidTypeId) return kInvalidTypeId;
        const auto r = ast_.type(id);
        if (r.prim != Prim::span_) return kInvalidTypeId;
        const auto args = ast_.type_args_at(r.args);
        return args.size() == 1 ? args[0] : kInvalidTypeId;
    }

    /// span 的元素限制：必须是标量（§9.5 的最小可行面：i64/f64/i32/byte）。
    /// 用户类型 / 嵌套容器没有 "(ptr,len)" 之外的尺寸信息，暂不支持。
    [[nodiscard]] auto is_span_elem(TypeId elem) -> bool {
        if (elem == kInvalidTypeId) return false;
        const auto r = ast_.type(elem);
        if (is_numeric(r)) return true;
        return r.prim == Prim::bool_ || r.prim == Prim::char8 || r.prim == Prim::char16;
    }

    [[nodiscard]] auto t_unique_ptr(TypeId elem) -> TypeId {
        TypeRef r{};
        r.prim = Prim::unique_ptr_;
        r.args = ast_.add_type_args(std::vector<TypeId>{elem});
        return ast_.add_type(r);
    }

    /// `derived` 是否（直接或间接）以 `base` 为基类。`unique_ptr<D>` → `unique_ptr<B>`
    /// 的上转型靠它判定（§2.1 @interface 的动态多态）。
    [[nodiscard]] auto derives_from(TypeId derived, TypeId base) const -> bool {
        auto cur = derived;
        for (int guard = 0; guard < 64; ++guard) {
            const auto ci = type_index_of(cur);
            if (ci == kNoType) return false;
            const auto& ti = result_.types[ci];
            if (ti.base == kNoType) return false;
            if (ti.base == base) return true;
            cur = ti.base;
        }
        return false;
    }

    // —— 预扫描：所有函数声明（支持前向引用与递归）——
    void collect_functions() {
        collect_functions_in(ast_.root());
    }

    /// 模块级变量：只扫文件顶层的 `name: T = 字面量;`（函数体里的 decl 是局部变量）。
    /// v0.1 的初值必须是字面量常量——wasm global 的初值只能是常量表达式，
    /// 想在初值里调函数需要 start 函数，留给后续里程碑。
    void collect_globals_in(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode;
             c = ast_.node(c).next_sibling) {
            auto& n = ast_.node(c);
            // namespace 块：成员（名字已带 `n::` 前缀）按普通模块级声明收集
            if (n.kind == NodeKind::namespace_decl) {
                collect_globals_in(c);
                continue;
            }
            if (n.kind != NodeKind::decl) continue;
            // 文件作用域的 `static` 已经由 validate_static_decls 报错；这里跳过，
            // 避免再叠一条"模块级变量初值必须是字面量"的噪声诊断。
            if ((n.flags & kFlagStatic) != 0) continue;
            const auto init = n.first_child;
            TypeId declared = n.b;
            std::uint64_t bits = 0;
            bool ok = true;
            if (init == kNoNode) {
                error_at(ErrCode::sema_type_mismatch, c,
                         std::format("模块级变量 '{}' 需要初始化器", ast_.name_text(n.a)));
                ok = false;
            } else {
                const auto& in = ast_.node(init);
                switch (in.kind) {
                    case NodeKind::int_lit: {
                        const auto v = ast_.int_at(in.a);
                        bits = static_cast<std::uint64_t>(v);
                        if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) {
                            declared = (v > std::numeric_limits<std::int32_t>::max() ||
                                        v < std::numeric_limits<std::int32_t>::min())
                                           ? t_prim(Prim::int64)
                                           : t_i32();
                        }
                        break;
                    }
                    case NodeKind::float_lit:
                        bits = std::bit_cast<std::uint64_t>(ast_.float_at(in.a));
                        if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) {
                            declared = t_prim(Prim::float64);
                        }
                        break;
                    case NodeKind::bool_lit:
                        bits = in.a ? 1u : 0u;
                        if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) declared = t_bool();
                        break;
                    case NodeKind::name: {
                        // 枚举成员做模块级常量初值（`c: Color = Color::red;`）：
                        // 它是编译期整数常量，可以进 wasm global 的初值（常量折叠）。
                        const auto em = lookup_enum_member(in.a);
                        if (!em.found) {
                            error_at(ErrCode::sema_type_mismatch, init,
                                     "v0.1 的模块级变量初值必须是整型/浮点/布尔字面量或枚举成员");
                            ok = false;
                            declared = t_i32();
                            break;
                        }
                        bits = static_cast<std::uint64_t>(static_cast<std::int64_t>(em.value));
                        const auto et = t_enum(em.enum_name);
                        if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) {
                            declared = et;
                        } else if (declared != et) {
                            error_at(ErrCode::sema_type_mismatch, init,
                                     std::format("枚举成员 '{}' 的类型是 {}，与声明的 {} 不符",
                                                 ast_.name_text(in.a),
                                                 ast_.name_text(em.enum_name), tname(declared)));
                            ok = false;
                        }
                        break;
                    }
                    case NodeKind::default_init: {
                        // `shared m: std::mutex = ();` / `shared cv: std::condition_variable = ();`
                        // 宿主资源句柄的初值只有"空"一种；`std::atomic<i64> = ();` 是 0。
                        const auto pc = declared == kInvalidTypeId ? Prim::invalid
                                                                   : ast_.type(declared).prim;
                        // §22.3.1 第 6 条：用户类型全局变量的 `()` 是"默认初始化"，
                        // 对象本体放在静态槽里（零初始化），析构在入口函数退出时执行。
                        if (pc != Prim::mutex_ && pc != Prim::condvar_ && pc != Prim::lock_ &&
                            pc != Prim::atomic_ && pc != Prim::user) {
                            error_at(ErrCode::sema_type_mismatch, init,
                                     "模块级变量的 `()` 初值只用于资源句柄、atomic 与用户类型");
                            ok = false;
                        }
                        break;
                    }
                    default:
                        error_at(ErrCode::sema_type_mismatch, init,
                                 "v0.1 的模块级变量初值必须是整型/浮点/布尔字面量");
                        ok = false;
                        declared = t_i32();
                        break;
                }
            }
            if (declared == kInvalidTypeId) declared = t_i32();
            check_declared_type(declared, c);
            n.type = declared;
            if (!ok) continue;
            if (globals_by_name_.contains(n.a)) {
                error_at(ErrCode::sema_duplicate_symbol, c,
                         std::format("重复的模块级变量 '{}'", ast_.name_text(n.a)));
                continue;
            }
            const auto gi = static_cast<std::uint32_t>(result_.globals.size());
            globals_by_name_.emplace(n.a, gi);
            result_.symbols[c] = Symbol{SymKind::global, gi};
            result_.globals.push_back(GlobalInfo{n.a, declared, c, bits,
                                                 (n.flags & kFlagShared) != 0,
                                                 n.pass == Pass::const_});
        }
    }

    void collect_globals() { collect_globals_in(ast_.root()); }

    /// 深度优先遍历整棵树：局部函数也必须在全局符号表里（cpp2 里函数声明是静态的）。
    /// **后序**登记：内层函数（lambda 提升）先于外层函数拿到 FuncInfo ——
    /// 外层体里 `sort(lambda)` 的比较器校验要求 lambda 已经分析过。
    void collect_functions_in(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::type_decl) continue;  // 成员函数不是自由函数
            collect_functions_in(c);  // 先递归：内层先登记
            if (ast_.node(c).kind == NodeKind::func_decl) {
                // `requires <条件>`（declarations.md）：编译期求值；false ⇒ 该声明不可用，
                // 不登记（调用点自然是「未声明的函数」，符合"就像没声明"）。
                bool constraint_failed = false;
                for (auto ch = ast_.node(c).first_child; ch != kNoNode;
                     ch = ast_.node(ch).next_sibling) {
                    if (ast_.node(ch).kind != NodeKind::requires_clause) continue;
                    bool ok = false;
                    const bool v = eval_const_bool(ast_.node(ch).first_child, ok);
                    if (!ok) {
                        error_at(ErrCode::sema_type_mismatch, ch,
                                 "requires 的条件目前只支持编译期常量（布尔字面量、整数比较、&&/||/!）");
                        constraint_failed = true;
                        continue;
                    }
                    if (!v) {
                        error_at(ErrCode::sema_type_mismatch, ch,
                                 std::format("requires 约束不满足：'{}' 不可用",
                                             ast_.name_text(ast_.node(c).a)));
                        constraint_failed = true;
                    }
                }
                if (constraint_failed) continue;
                const auto name = ast_.node(c).a;
                // 模板函数（§2.9）：带 `<T: type>`、有省略类型的参数或 `-> _`。
                bool is_template = false;
                for (auto ch : ast_.children(c)) {
                    if (ast_.node(ch).kind == NodeKind::type_param) is_template = true;
                    if (ast_.node(ch).kind == NodeKind::param && ast_.node(ch).b == kInvalidTypeId) {
                        is_template = true;
                    }
                }
                if (ast_.node(c).b == kInvalidTypeId) is_template = true;
                if (is_template) {
                    templates_.emplace(name, c);
                    continue;
                }
                auto& overloads = functions_[name];
                bool same_sig = false;
                auto params_new = param_nodes(c);
                for (auto prev : overloads) {
                    auto params_prev = param_nodes(prev);
                    if (params_prev.size() != params_new.size()) continue;
                    bool same = true;
                    for (std::size_t i = 0; i < params_prev.size(); ++i) {
                        if (ast_.node(params_prev[i]).b != ast_.node(params_new[i]).b) {
                            same = false;
                            break;
                        }
                    }
                    if (same) same_sig = true;
                }
                if (same_sig) {
                    error_at(ErrCode::sema_duplicate_symbol, c,
                             std::format("函数 '{}' 的相同签名重复定义", ast_.name_text(name)));
                } else {
                    overloads.push_back(c);
                    func_order_.push_back(c);
                }
            }
        }
    }

    void check_main() {
        for (auto& [name, decls] : functions_) {
            if (ast_.name_text(name) != "main") continue;
            if (decls.size() != 1) {
                error_at(ErrCode::sema_bad_main, decls.front(), "main 不能重载");
            }
            const auto decl = decls.front();
            result_.has_main = true;
            const auto ret = ast_.node(decl).b;
            auto ret_ref = ast_.type(ret);
            if (ret_ref.prim != Prim::int32 && ret_ref.prim != Prim::void_) {
                error_at(ErrCode::sema_bad_main, decl,
                         "main 的返回类型必须是 int（或 void）");
            }
            for (auto c = ast_.node(decl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                if (ast_.node(c).kind != NodeKind::param) continue;
                const auto pt = ast_.node(c).b;
                const auto t = ast_.type(pt);
                const auto args = ast_.type_args_at(t.args);
                const bool argv_param =
                    t.prim == Prim::vector_ && args.size() == 1 &&
                    ast_.type(args[0]).prim == Prim::string_;
                if (!argv_param) {
                    error_at(ErrCode::sema_bad_main, c,
                             "main 唯一允许的参数是 std::vector<std::string>（argv）");
                }
            }
        }
    }

    // —— 闭包（§2.9）——

    /// 这个声明是不是 lambda 提升出来的合成函数（parser 的命名约定 `_lambda_N`）。
    [[nodiscard]] auto is_lambda_decl(NodeId decl) const -> bool {
        if (decl == kNoNode || ast_.node(decl).kind != NodeKind::func_decl) return false;
        return ast_.name_text(ast_.node(decl).a).starts_with("_lambda_");
    }

    /// 模板声明判定（与 collect_functions_in 的规则**必须**一致）：
    /// 带 `<T: type>`、有省略类型的形参、或返回类型留空（`-> _`）。
    /// 泛型 lambda 就落在后两类上，所以它在 collect_functions 里不进 `functions_`。
    [[nodiscard]] auto is_template_decl(NodeId decl) const -> bool {
        if (decl == kNoNode || ast_.node(decl).kind != NodeKind::func_decl) return false;
        for (auto c = ast_.node(decl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::type_param) return true;
            if (ast_.node(c).kind == NodeKind::param && ast_.node(c).b == kInvalidTypeId) {
                return true;
            }
        }
        return ast_.node(decl).b == kInvalidTypeId;
    }

    /// §2.9 泛型 lambda / 实例克隆：在**当前函数自己的子声明**里找 `_lambda_N`。
    /// 模板（含泛型函数）实例化会把整棵函数子树克隆一份，克隆体里的 lambda 与模板里
    /// 的原始声明**同名但类型不同**（T 已替换成具体类型）。`functions_` 是全局名字表，
    /// 只能拿到原始的模板那一份，所以 lambda 引用必须先按「当前函数」解析。
    [[nodiscard]] auto find_lambda_child(NodeId func_decl, std::uint32_t name) const -> NodeId {
        if (func_decl == kNoNode) return kNoNode;
        for (auto c = ast_.node(func_decl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::func_decl) continue;
            if (ast_.node(c).a != name) continue;
            if (!is_lambda_decl(c)) continue;
            return c;
        }
        return kNoNode;
    }

    /// 某个函数目前登记到的捕获表（找不到返回 nullptr）。
    [[nodiscard]] auto captures_of(NodeId decl) const -> const std::vector<Capture>* {
        for (const auto& fi : result_.funcs) {
            if (fi.decl == decl) return &fi.captures;
        }
        return nullptr;
    }

    [[nodiscard]] auto has_captures(NodeId decl) const -> bool {
        const auto* c = captures_of(decl);
        return c != nullptr && !c->empty();
    }

    /// 声明里是否有**标量** `inout` 形参（用户类型/容器走地址通路，不受影响）。
    /// 标量 inout 的写回依赖"调用方局部"这一层关系：成员函数、闭包、函数值
    /// （call_indirect）都没有这个约定，调用点因此必须明确拒绝。
    [[nodiscard]] auto has_scalar_inout_params(NodeId decl) const -> bool {
        if (decl == kNoNode || ast_.node(decl).kind != NodeKind::func_decl) return false;
        for (auto c = ast_.node(decl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            if (ast_.node(c).pass != Pass::inout) continue;
            const auto t = ast_.node(c).b;
            if (t != kInvalidTypeId && ast_.type(t).prim != Prim::user) return true;
        }
        return false;
    }

    /// v0.1 能捕获的值：标量 + 字符串句柄（+ 指针/函数值，都是 4 字节标量语义）。
    /// 用户类型 / 容器 / 独占句柄 / 宿主资源句柄一律拒绝（E_SEMA_0210）：
    /// 按值拷贝它们要么双析构、要么共享所有权，都不是"最小可用"的语义。
    [[nodiscard]] auto capture_supported(TypeId t) const -> bool {
        switch (ast_.type(t).prim) {
            case Prim::int8:
            case Prim::int16:
            case Prim::int32:
            case Prim::int64:
            case Prim::uint8:
            case Prim::uint16:
            case Prim::uint32:
            case Prim::uint64:
            case Prim::float32:
            case Prim::float64:
            case Prim::char8:
            case Prim::char16:
            case Prim::bool_:
            case Prim::string_:
            case Prim::pointer:
            case Prim::function_:
            case Prim::enum_: return true;  // 枚举是 4 字节整数，按值捕获没有所有权问题
            default: return false;
        }
    }

    /// 捕获值在环境记录里的宽度：i64/f64 占 8 字节，其余按 4 字节。
    [[nodiscard]] auto capture_bytes(TypeId t) const -> std::uint32_t {
        const auto p = ast_.type(t).prim;
        return (p == Prim::int64 || p == Prim::uint64 || p == Prim::float64) ? 8u : 4u;
    }

    /// 外层作用域里是否有这个名字（只看不登记，用于调用点的间接调用判定）。
    [[nodiscard]] auto peek_outer(std::uint32_t name) const -> bool {
        if (capture_outer_ == kNoOuter) return false;
        for (std::size_t lev = capture_outer_ + 1; lev-- > 0;) {
            const auto& scopes = outer_scopes_[lev].scopes;
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                if (it->names.contains(name)) return true;
            }
        }
        return false;
    }

    /// lambda 体里引用外层函数里的 `static` 局部：它**不是**捕获——没有环境记录可拷，
    /// 用的就是同一个模块级全局。`resolve_capture` 若把它当捕获，lower 会按"从环境记录
    /// 拷贝"降级，读到一个没人写过的槽。这里先按作用域就近找：最近的绑定确实是
    /// `static` 局部（kind = global）才返回 true；遇到更近的普通局部则交回原捕获规则。
    [[nodiscard]] auto find_outer_static(std::uint32_t name, SlotBinding& out) const -> bool {
        if (capture_outer_ == kNoOuter) return false;
        for (std::size_t lev = capture_outer_ + 1; lev-- > 0;) {
            const auto& scopes = outer_scopes_[lev].scopes;
            for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
                const auto f = it->names.find(name);
                if (f == it->names.end()) continue;
                if (f->second.kind == SymKind::global) {
                    out = f->second;
                    return true;
                }
                return false;
            }
        }
        return false;
    }

    /// 给某个函数登记一条捕获（相同来源已有则复用），返回环境内的字节偏移。
    auto add_capture(FuncInfo& info, std::uint32_t name, const SlotBinding& src)
        -> std::uint32_t {
        for (const auto& c : info.captures) {
            if (c.name == name && c.src_kind == src.kind && c.src_slot == src.slot) {
                return c.offset;
            }
        }
        const auto sz = capture_bytes(src.type);
        const auto off = (info.env_bytes + sz - 1) / sz * sz;
        info.captures.push_back(Capture{name, src.type, off, src.kind, src.slot});
        info.env_bytes = off + sz;
        return off;
    }

    /// §2.9 捕获解析：从最近的**外层 lambda** 逐层往外找 `name`。
    /// 命中第 k 层时，把 k+1..直接外层 的每一层都补上这条捕获（闭包转换的
    /// 「捕获向上传播」——否则内层拿不到祖父层的局部），当前 lambda 再从直接外层取。
    /// 返回 true 时 `out` 是当前 lambda 该拷贝的来源绑定。
    auto resolve_capture(std::uint32_t name, NodeId use, SlotBinding& out) -> bool {
        for (std::size_t lev = capture_outer_ + 1; lev-- > 0;) {
            auto& level = outer_scopes_[lev];
            std::optional<SlotBinding> hit{};
            for (auto it = level.scopes.rbegin(); it != level.scopes.rend(); ++it) {
                const auto f = it->names.find(name);
                if (f != it->names.end()) {
                    hit = f->second;
                    break;
                }
            }
            if (!hit) continue;
            // 泛型 lambda 在**调用点**才单态化（创建点之后）：只允许捕获创建点已经
            // 可见的那一份绑定（名字 + 槽号都要对上）。否则闭包会在创建点读一个
            // 还没赋值的槽（静默错误），这里按"名字不存在"处理，让 lambda 体报
            // 未声明标识符。
            if (lev == 0 && capture_visible_.has_value()) {
                const auto it = capture_visible_->find(name);
                if (it == capture_visible_->end() || it->second != hit->slot) return false;
            }
            if (!capture_supported(hit->type)) {
                error_at(ErrCode::sema_closure_capture_type, use,
                         std::format("闭包不能捕获 '{}'（{}）：v0.1 只支持标量"
                                     "与字符串句柄（用户类型/容器未支持）",
                                     ast_.name_text(name), tname(hit->type)));
                return false;
            }
            SlotBinding src = *hit;
            // found_level + 1 .. 直接外层：逐层补捕获（最外层的来源是真实局部）。
            for (std::size_t j = lev + 1; j <= capture_outer_; ++j) {
                auto& mid = outer_scopes_[j];
                auto& info = result_.funcs[mid.func_index];
                const auto off = add_capture(info, name, src);
                SlotBinding b{off, src.type, false, src.is_const, SymKind::capture};
                mid.scopes.back().names[name] = b;
                src = b;
            }
            out = src;
            return true;
        }
        return false;
    }

    /// §2.9：在**创建点**内联分析 lambda 提升出来的合成函数。
    /// lambda 体里引用的外层局部只在创建点才在作用域里可见（普通逐函数分析时
    /// 外层的 scopes_ 早已清空），所以这里把外层作用域快照进 `outer_scopes_`，
    /// lambda 体的名字查找在失败时回退到快照并登记一条捕获。
    void analyze_lambda_inline(NodeId fn) {
        if (analyzed_.contains(fn)) return;
        auto outer = std::move(scopes_);
        const auto saved_func_index = current_func_index_;
        outer_scopes_.push_back(OuterLevel{std::move(outer), saved_func_index});
        const auto prev_outer = capture_outer_;
        capture_outer_ = outer_scopes_.size() - 1;
        const auto saved_return = current_return_;
        const auto saved_type = current_type_;
        const bool saved_unsafe = in_unsafe_;
        analyze_function(fn, kNoType);
        current_return_ = saved_return;
        current_type_ = saved_type;
        current_func_index_ = saved_func_index;
        in_unsafe_ = saved_unsafe;
        // 先取回外层作用域，再复位 capture_outer_（它指向的就是这一格）。
        scopes_ = std::move(outer_scopes_.back().scopes);
        outer_scopes_.pop_back();
        capture_outer_ = prev_outer;
    }

    void analyze_function(NodeId fn, std::uint32_t owner) {
        // 幂等：泛型实例化会「立即分析」克隆，run() 的循环稍后还会再遇到同一个 clone。
        if (!analyzed_.insert(fn).second) return;
        // §2.9：只有 lambda 才允许从「创建点的外层作用域」解析捕获。泛型实例化等
        // 顺带分析出来的函数绝不能继承当前的捕获上下文（否则会把无关的局部
        // 静默登记成捕获，产物拿到一个没人设置的环境指针）。
        const auto saved_outer = capture_outer_;
        struct OuterRestore {
            Analyzer* self;
            std::size_t saved;
            ~OuterRestore() { self->capture_outer_ = saved; }
        } outer_guard{this, saved_outer};
        if (!is_lambda_decl(fn)) capture_outer_ = kNoOuter;
        FuncInfo info{};
        info.decl = fn;
        info.is_lambda = is_lambda_decl(fn);
        info.return_type = ast_.node(fn).b;
        info.owner_type = owner;
        result_.funcs.push_back(std::move(info));
        current_func_index_ = static_cast<std::uint32_t>(result_.funcs.size()) - 1u;
        current_return_ = ast_.node(fn).b;
        current_type_ = owner;

        // F22 多值返回：`-> (q: i64, r: i64)`。分量类型存进 FuncInfo::return_types，
        // `return_type` 继续指向 `Prim::multi_` 聚合类型（args 同序）。
        // 边界（诚实）：只支持**自由函数**，分量只支持数值/布尔标量；
        // 方法/闭包/容器分量/用户类型分量都明确报错，不静默降级。
        if (ast_.type(current_return_).prim == Prim::multi_) {
            const auto parts = ast_.type_args_at(ast_.type(current_return_).args);
            if (owner != kNoType || is_lambda_decl(fn)) {
                error_at(ErrCode::low_unsupported, fn,
                         "多值返回目前只支持自由函数（成员函数/闭包还没接通对应的调用约定）");
            }
            if (parts.size() < 2 || parts.size() > cupel::wasm::kMaxFuncResults) {
                error_at(ErrCode::low_unsupported, fn,
                         std::format("多值返回的分量个数必须在 2..{} 之间，实际 {}",
                                     cupel::wasm::kMaxFuncResults, parts.size()));
            }
            for (const auto pt : parts) {
                const auto pr = ast_.type(pt);
                if (!(is_integer(pr) || is_float(pr) || pr.prim == Prim::bool_)) {
                    error_at(ErrCode::low_unsupported, fn,
                             std::format("多值返回的分量目前只支持数值/布尔标量"
                                         "（i8..u64 / f32 / f64 / bool），不支持 {}",
                                         tname(pt)));
                }
            }
            cur_func().return_types = parts;
        }

        scopes_.clear();
        scopes_.emplace_back();  // 参数作用域
        // 标量 out 形参不在 wasm 参数表里：等 sret 槽定下来之后再声明成局部
        // （槽序必须是「wasm 形参 → 隐藏 sret → out 局部」，否则 lower 的
        // 形参下标与槽号对不上）。标量 inout 形参**占 wasm 参数位**，在循环里
        // 就地 declare，只是额外登记一张"要写回"的名单。
        std::vector<NodeId> pending_scalar_outs{};
        std::vector<NodeId> pending_scalar_inouts{};
        for (auto c = ast_.node(fn).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            if ((ast_.node(c).flags & kFlagThisParam) != 0) {
                // `this`：隐式接收者，类型 = 指向所属类型的指针（§2.1）
                if (current_type_ == kNoType) {
                    error_at(ErrCode::sema_type_mismatch, c, "this 只能出现在成员函数里");
                    continue;
                }
                if (cur_func().param_count != 0) {
                    error_at(ErrCode::sema_type_mismatch, c, "this 必须是第一个参数");
                }
                if (!param_nodes(fn).empty() && param_nodes(fn)[0] != c) {
                    error_at(ErrCode::sema_type_mismatch, c, "this 必须是第一个参数");
                }
                // @managed 的 `this` 就是 4 字节句柄（值语义），不是指向对象的指针；
                // 其它类型的 this 仍按地址（指针）处理。
                const auto pt = is_managed_type(t_user(current_type_))
                                    ? t_user(current_type_)
                                    : t_ptr(t_user(current_type_));
                ast_.node(c).b = pt;
                ++cur_func().param_count;
                declare(ast_.node(c).a, pt, true, c);
                continue;
            }
            auto ptype = ast_.node(c).b;
            // 类型包形参：模板声明本身没有具体类型，实例化时由 expand_pack_params 展开
            if (ptype == kInvalidTypeId && (ast_.node(c).flags & kFlagVariadic) != 0) {
                continue;
            }
            if (ptype == kInvalidTypeId) {
                // cpp2 的特殊成员函数允许省略类型：`operator=: (out this, that)`
                // 里的 `that` 就是同类对象（§2.1：@value 生成的四个特殊函数同形）。
                if (current_type_ != kNoType) {
                    ptype = t_user(current_type_);
                    ast_.node(c).b = ptype;
                } else {
                    error_at(ErrCode::sema_type_mismatch, c, "参数缺少类型");
                    continue;
                }
            }
            // 变长参数 `xs...: T`：槽里是 std::vector<T> 的指针（与普通容器参数同形）
            if ((ast_.node(c).flags & kFlagVariadic) != 0) {
                ptype = t_vector_of(ptype);
                ast_.node(c).b = ptype;
            }
            check_declared_type(ptype, c);
            // §22.3.1 第 5 条：标量 `out` 靠"多值返回"写回，不是 wasm 形参。
            // 用户类型/容器的 out 继续按地址传（与 inout 同一条通路）。
            const bool scalar_out =
                ast_.node(c).pass == Pass::out && ast_.type(ptype).prim != Prim::user;
            if (!scalar_out) ++cur_func().param_count;
            // 特殊成员函数的 `that` 是**引用语义**：若按默认 copy 深拷贝，拷贝构造/赋值
            // 会递归调用自身（copy ctor 的 that 再拷贝 → 无限递归）。
            if (current_type_ != kNoType && ast_.node(c).pass == Pass::copy) {
                const auto ps = param_nodes(cur_func().decl);
                if (ast_.name_text(ast_.node(cur_func().decl).a) == "operator=") {
                    if (ps.size() >= 2 && ps[1] == c) ast_.node(c).pass = Pass::in;
                }
            }
            // 传参语义：in / move 按值；用户类型 inout / out 按地址；标量 out / inout 走
            // wasm 多结果——out 只占结果位（不读入），inout **既占参数位也占结果位**
            // （先读入、结束写回）。两者混用时结果序固定为
            // `[显式返回值?, out..., inout...]`。
            switch (ast_.node(c).pass) {
                case Pass::in:
                case Pass::move_:
                    break;
                case Pass::inout:
                    // 用户类型按地址传：写回天然成立（§2.1 传参表）。
                    // 标量 inout（F22 最后一项）：**占一个 wasm 参数位**（调用前把实参的
                    // 当前值读进来），函数内是普通可写局部；结束时的值作为额外 result
                    // 交回，调用点写回实参变量。与 out 的区别只在"进"这一半：out 不读
                    // 入、inout 要读入。两者混用时结果序见 FuncInfo::inout_params 注释。
                    if (ast_.type(ptype).prim == Prim::user) break;
                    if (owner != kNoType || is_lambda_decl(fn)) {
                        error_at(ErrCode::low_unsupported, c,
                                 "标量 inout 参数目前只支持自由函数"
                                 "（成员函数/构造/闭包的调用约定还没接通多值结果）");
                    }
                    if (ast_.name_text(ast_.node(fn).a) == "main") {
                        error_at(ErrCode::low_unsupported, c,
                                 "main 不能有标量 inout 参数（_start 包装器只接收一个返回值）");
                    }
                    if (!is_scalar_out_type(ast_.type(ptype))) {
                        error_at(ErrCode::low_unsupported, c,
                                 std::format("标量 inout 参数只支持数值/布尔标量"
                                             "（i8..u64 / f32 / f64 / bool / char / enum），"
                                             "不支持 {}；字符串/容器/用户类型请用用户类型"
                                             "地址通路或返回值",
                                             tname(ptype)));
                    }
                    if (ast_.node(fn).b != kInvalidTypeId &&
                        ast_.type(current_return_).prim == Prim::multi_) {
                        error_at(ErrCode::low_unsupported, c,
                                 "标量 inout 不能与多值返回（`-> (a, b)`）组合："
                                 "两条通路都靠 wasm 多结果，叠加后调用点无法区分"
                                 "“显式返回值”与“inout 回写值”");
                    }
                    pending_scalar_inouts.push_back(c);
                    break;
                case Pass::out:
                    // §22.3.1 第 3 条：`out` 参数由**调用方**提供存储、被调用方在其中构造。
                    // 用户类型本来就按地址传（与 inout 同一条通路），所以直接支持；
                    // §22.3.1 第 5 条：**标量 out 走多值返回**——形参不在 wasm 参数表里，
                    // 函数把它当额外的返回值交回，调用点再写进实参变量。
                    if (!scalar_out || ast_.type(ptype).prim == Prim::user) break;
                    if (owner != kNoType || is_lambda_decl(fn)) {
                        error_at(ErrCode::low_unsupported, c,
                                 "标量 out 参数目前只支持自由函数"
                                 "（成员函数/闭包的调用约定还没接通多值结果）");
                    }
                    if (ast_.name_text(ast_.node(fn).a) == "main") {
                        error_at(ErrCode::low_unsupported, c,
                                 "main 不能有标量 out 参数（_start 包装器只接收一个返回值）");
                    }
                    if (!is_scalar_out_type(ast_.type(ptype))) {
                        error_at(ErrCode::low_unsupported, c,
                                 std::format("标量 out 参数只支持数值/布尔标量"
                                             "（i8..u64 / f32 / f64 / bool / char / enum），"
                                             "不支持 {}",
                                             tname(ptype)));
                    }
                    if (ast_.node(fn).b != kInvalidTypeId) {
                        const auto rt = ast_.type(current_return_);
                        if (rt.prim == Prim::multi_) {
                            error_at(ErrCode::low_unsupported, c,
                                     "标量 out 不能与多值返回（`-> (a, b)`）组合："
                                     "两条通路都靠 wasm 多结果，叠加后调用点无法区分"
                                     "“显式返回值”与“out 回写值”");
                        } else if (rt.prim != Prim::void_ && !is_scalar_out_type(rt)) {
                            error_at(ErrCode::low_unsupported, c,
                                     std::format("带标量 out 参数的函数只能返回 void 或标量，"
                                                 "实际 {}；用户类型/容器/多值返回请改用别的写法",
                                                 tname(current_return_)));
                        }
                    }
                    pending_scalar_outs.push_back(c);
                    break;
                case Pass::forward:
                    error_at(ErrCode::low_unsupported, c,
                             "forward 参数在 v0.1 子集中尚未实现（用 in 替代）");
                    break;
                case Pass::copy:
                    // 标量/字符串天然按值；用户类型/容器在 lower 序言深拷贝到本帧（§22.11）。
                    // 资源类型只有移动语义（§22.2）：copy 会得到两个所有者。
                    if (ast_.type(ptype).prim == Prim::unique_ptr_ ||
                        ast_.type(ptype).prim == Prim::lock_) {
                        error_at(ErrCode::low_unsupported, c,
                                 "copy 参数不能是 move-only 类型（unique_ptr / 锁守卫）："
                                 "用 move 传入所有权，或改用 inout");
                    }
                    break;
            }
            if (!scalar_out) declare(ast_.node(c).a, ptype, true, c);
        }

        // 参数默认值（v0.20）：在参数作用域内分析；当前只允许不引用名字的表达式。
        for (auto c = ast_.node(fn).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            const auto def = ast_.node(c).first_child;
            if (def == kNoNode) continue;
            // out 是"调用方给存储、被调用方写"的方向；inout 是"读入 + 写回"，
            // 默认值会让写回落在一个没有存储的表达式上。两者都属于入参语义之外的
            // 特例，明确拒绝。
            if (ast_.node(c).pass == Pass::out) {
                error_at(ErrCode::low_unsupported, def,
                         "out 参数不能有默认值（out 的值由被调用方写回，不是入参）");
                continue;
            }
            if (ast_.node(c).pass == Pass::inout && ast_.node(c).b != kInvalidTypeId &&
                ast_.type(ast_.node(c).b).prim != Prim::user) {
                error_at(ErrCode::low_unsupported, def,
                         "标量 inout 参数不能有默认值（inout 要写回实参变量）");
                continue;
            }
            bool has_name = false;
            std::function<void(NodeId)> scan_names = [&](NodeId id) {
                if (id == kNoNode) return;
                if (ast_.node(id).kind == NodeKind::name) has_name = true;
                for (auto ch : ast_.children(id)) scan_names(ch);
            };
            scan_names(def);
            if (has_name) {
                error_at(ErrCode::low_unsupported, def,
                         "参数默认值暂不支持引用名字（只能是字面量/常量表达式）");
            }
            const auto dt = analyze_expr(def, ast_.node(c).b);
            if (dt != kInvalidTypeId && ast_.node(c).b != kInvalidTypeId &&
                !assignable(ast_.node(c).b, dt)) {
                error_at(ErrCode::sema_type_mismatch, def,
                         std::format("参数默认值类型应为 {}，实际 {}",
                                     tname(ast_.node(c).b), tname(dt)));
            }
        }

        // `-> _`（GEN-005）：先用一遍轻量扫描收集所有 return 的类型，再定返回类型——
        // 否则 sret 判断与槽布局会在错误的类型上定型。扫描期的诊断全部丢弃（正式分析会重报）。
        if (ast_.node(fn).b == kInvalidTypeId && !pending_scalar_outs.empty()) {
            // out 形参此刻还没声明（要等 sret 槽定下来），`-> _` 的返回扫描会把它当
            // 未声明名字。out 函数的返回类型必须显式标注，别让推导猜。
            error_at(ErrCode::low_unsupported, fn,
                     "带标量 out 参数的函数必须显式标注返回类型（`-> _` 推导不处理 out）");
            ast_.node(fn).b = t_void();
            current_return_ = t_void();
            cur_func().return_type = t_void();
        }
        if (ast_.node(fn).b == kInvalidTypeId) {
            const auto diag_mark = result_.diagnostics.size();
            std::vector<TypeId> rets{};
            bool saw_multi = false;
            collect_return_types(fn, rets, saw_multi);
            if (result_.diagnostics.size() > diag_mark) result_.diagnostics.resize(diag_mark);
            if (saw_multi) {
                error_at(ErrCode::low_unsupported, fn,
                         "多值返回必须显式标注返回类型：`-> (a: T, b: U)`"
                         "（`-> _` 只推导单值返回）");
            }
            TypeId common = kInvalidTypeId;
            for (const auto t : rets) {
                if (t == kInvalidTypeId) continue;
                common = (common == kInvalidTypeId) ? t : common_numeric(common, t);
            }
            if (common != kInvalidTypeId) {
                ast_.node(fn).b = common;
                current_return_ = common;
                cur_func().return_type = common;
            } else if (!rets.empty()) {
                // 各 return 的类型无法统一（如 i64 与 string）：必须报错，不能猜一个。
                error_at(ErrCode::sema_type_mismatch, fn,
                         "`-> _` 的返回类型无法从全部 return 表达式统一（请显式标注返回类型）");
            }
        }

        // 按值返回用户类型 → sret。托管类型（@managed）返回的是 4 字节句柄，
        // 不是对象副本，因此**不走** sret：句柄天然就是一个标量返回值。
        // std::vector<T> 也是聚合（12 字节头），按值返回同样走 sret。
        // std::span<T> 同样是 12 字节头（ptr,len,cap=0），但视图不拥有缓冲：
        // 返回它只复制头，底层数据仍归原 vector（调用方要保证原 vector 还活着）。
        // std::pair<A,B>（§9.4 多返回值载体）也是 16 字节聚合：按值返回走 sret，
        // 否则"返回地址"会指向被调方帧内的临时载体。
        if ((ast_.type(current_return_).prim == Prim::user &&
             !is_managed_type(current_return_)) ||
            ast_.type(current_return_).prim == Prim::vector_ ||
            ast_.type(current_return_).prim == Prim::span_ ||
            ast_.type(current_return_).prim == Prim::pair_) {
            cur_func().has_sret = true;
            cur_func().sret_type = current_return_;
            cur_func().sret_slot = cur_func().param_count;
            ++cur_func().param_count;
            cur_func().slot_types.push_back(cupel::wasm::ValType::i32);
            cur_func().slot_ast_types.push_back(t_ptr(current_return_));
            cur_func().local_count = static_cast<std::uint32_t>(
                cur_func().slot_types.size());
        }

        // 标量 out 形参的槽：必须在 sret 之后追加（wasm 形参下标 0..param_count-1
        // 与槽号一一对应）。它们在函数体里是普通局部：可读可写，返回时由 lower
        // 压进 results 末尾交回调用方。
        for (auto c : pending_scalar_outs) {
            declare(ast_.node(c).a, ast_.node(c).b, true, c);
            cur_func().out_params.push_back(c);
        }
        // 标量 inout 形参的槽已在参数循环里 declare（它们是 wasm 形参，读入值直接
        // 落在槽里）；这里只登记"结束时追加到 results"的名单。顺序 = 声明顺序。
        cur_func().inout_params = pending_scalar_inouts;
        const auto extra_results =
            pending_scalar_outs.size() + pending_scalar_inouts.size();
        if (extra_results != 0) {
            // wasm 校验器把函数结果上限卡在 `wasm::kMaxFuncResults`（16，见 wasm.validate）；
            // 显式返回值（sret 不算 wasm result）占 1 个，其余全给 out / inout。
            const auto explicit_results =
                cur_func().has_sret || ast_.type(current_return_).prim == Prim::void_
                    ? 0u
                    : 1u;
            if (explicit_results + extra_results > cupel::wasm::kMaxFuncResults) {
                error_at(ErrCode::low_unsupported, fn,
                         std::format("标量 out/inout 参数过多：显式返回值 {} 个 + out {} 个"
                                     " + inout {} 个超过 wasm 的 {} 个结果上限",
                                     explicit_results, pending_scalar_outs.size(),
                                     pending_scalar_inouts.size(),
                                     cupel::wasm::kMaxFuncResults));
            }
        }
        if (extra_results != 0) {
            // 变长实参走"收进临时 vector 再传一个头地址"的调用约定，与 out / inout 的
            // 多值回写不共存；明确拒绝而不是降级成错误语义。
            for (auto c = ast_.node(fn).first_child; c != kNoNode;
                 c = ast_.node(c).next_sibling) {
                if (ast_.node(c).kind == NodeKind::param &&
                    (ast_.node(c).flags & kFlagVariadic) != 0) {
                    error_at(ErrCode::low_unsupported, c,
                             "标量 out/inout 参数不能与变长参数（`xs...`）组合");
                    break;
                }
            }
        }

        // 契约条件（§2.1）：pre/post 在独立作用域里分析（条件可以引用形参；
        // post(r: ...) 的 r 只在条件里可见，函数体看不到它）。
        // 必须是 bool。sret 函数的 r 直接别名隐藏形参（目的地址 = 返回对象），
        // 不另占槽；标量返回的 r 是一个普通局部，return 时用 tee 写入。
        for (auto c = ast_.node(fn).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::contract) continue;
            auto cs = ast_.children(c);
            const bool binding = (ast_.node(c).flags & 4u) != 0;
            scopes_.push_back(Scope{});
            if (binding) {
                if (ast_.type(current_return_).prim == Prim::multi_) {
                    error_at(ErrCode::low_unsupported, c,
                             "多值返回暂不支持 `post(r: ...)` 绑定（r 应该代表哪一个分量？"
                             "请改成对解包后的局部变量做断言）");
                } else if (cur_func().has_sret) {
                    scopes_.back().names.emplace(
                        ast_.node(c).a,
                        SlotBinding{cur_func().sret_slot, current_return_, false});
                    result_.symbols[c] = Symbol{SymKind::local, cur_func().sret_slot};
                } else {
                    declare(ast_.node(c).a, current_return_, false, c);
                }
            }
            const auto t = analyze_expr(cs[0], t_bool());
            if (t != kInvalidTypeId && ast_.type(t).prim != Prim::bool_) {
                error_at(ErrCode::sema_type_mismatch, cs[0],
                         std::format("契约条件必须是 bool，实际 {}", tname(t)));
            }
            scopes_.pop_back();
        }

        // 函数体：最后一个子节点（前面都是参数）。允许 `= unsafe { ... }` 形态。
        auto children = ast_.children(fn);
        NodeId body = kNoNode;
        bool body_unsafe = false;
        for (auto c : children) {
            const auto k = ast_.node(c).kind;
            if (k == NodeKind::block) {
                body = c;
                body_unsafe = false;
            } else if (k == NodeKind::unsafe_block) {
                auto inner = ast_.children(c);
                body = inner.empty() ? kNoNode : inner.front();
                body_unsafe = true;
            }
        }
        if (body != kNoNode) {
            const bool prev_unsafe = in_unsafe_;
            if (body_unsafe) in_unsafe_ = true;
            const auto body_type = analyze_block(body, /*value_position=*/true);
            in_unsafe_ = prev_unsafe;
            const auto ret = ast_.type(current_return_);
            if (ret.prim == Prim::multi_) {
                // 多值返回必须用显式 `return (a, b);`（或转发另一个多值调用）；
                // 块尾表达式作值没有"多值栈"的落点，明确拒绝而不是猜。
                if (body_type != kInvalidTypeId) {
                    error_at(ErrCode::sema_type_mismatch, body,
                             "多值返回函数必须用 `return (a, b);` 显式返回值");
                } else if (!always_returns(body)) {
                    error_at(ErrCode::sema_missing_return, fn,
                             std::format("多值返回函数 '{}' 缺少 return（需要返回 {} 个分量）",
                                         ast_.name_text(ast_.node(fn).a),
                                         cur_func().return_types.size()));
                }
            } else if (ret.prim != Prim::void_) {
                if (body_type == kInvalidTypeId) {
                    if (!always_returns(body)) {
                        error_at(ErrCode::sema_missing_return, fn,
                                 std::format("函数 '{}' 缺少返回值",
                                             ast_.name_text(ast_.node(fn).a)));
                    }
                } else if (!assignable(current_return_, body_type)) {
                    error_at(ErrCode::sema_type_mismatch, body,
                             std::format("函数返回 {}，函数体给出 {}", tname(current_return_),
                                         tname(body_type)));
                }
            }
        }
        current_func_index_ = kNoFuncIndex;
        scopes_.clear();
    }

    /// concept 求值：`is` 类型谓词 / `is_type_test` 比较实参类型；`&&`/`||`/`!` 递归；
    /// `has_member(T, v)` 查类型布局；`sizeof(T)` 比较走 eval_concept_int；其余走常量布尔。
    /// tparam：概念声明的类型参数名（老形态为 0）。非 0 时，谓词里的名字必须是它。
    auto eval_concept(NodeId e, TypeId actual, std::uint32_t tparam = 0) -> bool {
        if (e == kNoNode) return false;
        const auto& n = ast_.node(e);
        if (n.kind == NodeKind::is_type_test) return type_matches(n.b, actual);
        if (n.kind == NodeKind::is_expr) {
            // `return T is X;`：只接受「概念参数名 is 目标类型」。
            const auto subject = n.first_child;
            if (subject == kNoNode || ast_.node(subject).kind != NodeKind::name) return false;
            if (tparam != 0 && ast_.node(subject).a != tparam) return false;
            return type_matches(n.b, actual);
        }
        if (n.kind == NodeKind::unary && n.op == Op::logical_not) {
            return !eval_concept(n.first_child, actual, tparam);
        }
        if (n.kind == NodeKind::binary &&
            (n.op == Op::logical_and || n.op == Op::logical_or)) {
            const auto lhs = n.first_child;
            const auto rhs = ast_.node(lhs).next_sibling;
            const bool l = eval_concept(lhs, actual, tparam);
            if (n.op == Op::logical_and) return l && eval_concept(rhs, actual, tparam);
            return l || eval_concept(rhs, actual, tparam);
        }
        // 比较：两侧都可以是 `sizeof(T)` / 整数字面量（顺序不再要求 sizeof 在左边）。
        if (n.kind == NodeKind::binary &&
            (n.op == Op::eq || n.op == Op::ne || n.op == Op::lt || n.op == Op::le ||
             n.op == Op::gt || n.op == Op::ge)) {
            const auto lhs = n.first_child;
            const auto rhs = ast_.node(lhs).next_sibling;
            const auto lv = eval_concept_int(lhs, actual, tparam);
            const auto rv = eval_concept_int(rhs, actual, tparam);
            if (lv && rv) return compare_ints(n.op, *lv, *rv);
        }
        // `has_member(T, v)`：编译期查类型布局；也接受一参形式 `has_member(v)`。
        if (n.kind == NodeKind::call) {
            const auto cs = ast_.children(e);
            if (cs.empty() || ast_.node(cs[0]).kind != NodeKind::name) return false;
            if (ast_.name_text(ast_.node(cs[0]).a) != "has_member") return false;
            NodeId member = kNoNode;
            if (cs.size() == 2) {
                member = cs[1];
            } else if (cs.size() == 3) {
                if (ast_.node(cs[1]).kind != NodeKind::name) return false;
                if (tparam != 0 && ast_.node(cs[1]).a != tparam) return false;
                member = cs[2];
            } else {
                return false;
            }
            if (ast_.node(member).kind != NodeKind::name) return false;
            const auto tidx = type_index_of(actual);
            return tidx != kNoType && find_member(tidx, ast_.node(member).a) != nullptr;
        }
        bool ok = false;
        const bool v = eval_const_bool(e, ok);
        return ok && v;
    }

    /// concept 里的整数值：`sizeof(T)`（取实参类型尺寸）、`sizeof(<标量>)`、整数字面量。
    [[nodiscard]] auto eval_concept_int(NodeId e, TypeId actual, std::uint32_t tparam)
        -> std::optional<std::int64_t> {
        if (e == kNoNode) return std::nullopt;
        const auto& n = ast_.node(e);
        if (n.kind == NodeKind::int_lit) return ast_.int_at(n.a);
        if (n.kind == NodeKind::sizeof_type) {
            if (n.b != 0) return static_cast<std::int64_t>(prim_size(static_cast<Prim>(n.b)));
            if (actual == kInvalidTypeId) return std::nullopt;
            return static_cast<std::int64_t>(concept_size_of(actual));
        }
        if (n.kind == NodeKind::call) {
            const auto cs = ast_.children(e);
            if (cs.size() == 2 && ast_.node(cs[0]).kind == NodeKind::name &&
                ast_.name_text(ast_.node(cs[0]).a) == "sizeof" &&
                ast_.node(cs[1]).kind == NodeKind::name) {
                // `sizeof(T)`：T 必须是概念参数名；具体标量名（`sizeof(i32)`）在表达式
                // 语法里不是合法实参，老形态的 `C: concept = sizeof(i32) == 4;` 仍支持。
                if (tparam != 0 && ast_.node(cs[1]).a == tparam &&
                    actual != kInvalidTypeId) {
                    return static_cast<std::int64_t>(concept_size_of(actual));
                }
            }
        }
        return std::nullopt;
    }

    /// 类型谓词：精确类型 / 派生（is-a）/ 内置类型类（integer/floating/numeric/bool/string）。
    [[nodiscard]] auto type_matches(TypeId target, TypeId actual) -> bool {
        if (target == kInvalidTypeId || actual == kInvalidTypeId) return false;
        if (actual == target) return true;
        const auto tr = ast_.type(target);
        const auto ar = ast_.type(actual);
        if (tr.prim == Prim::user && ar.prim == Prim::user && derives_from(actual, target)) {
            return true;
        }
        if (tr.prim != Prim::user || tr.args != 0) return false;
        // 用户定义了同名类型 → 它就是普通类型，不能被内置类型类顶替。
        if (types_by_name_.contains(tr.pointee)) return false;
        const auto name = ast_.name_text(tr.pointee);
        if (name == "integer" || name == "integral") return is_integer(ar);
        if (name == "floating" || name == "floating_point") return is_float(ar);
        if (name == "numeric" || name == "number") return is_numeric(ar);
        if (name == "bool") return ar.prim == Prim::bool_;
        if (name == "string") return ar.prim == Prim::string_;
        if (name == "signed") {
            switch (ar.prim) {
                case Prim::int8: case Prim::int16: case Prim::int32: case Prim::int64:
                    return true;
                default: return false;
            }
        }
        if (name == "unsigned") {
            switch (ar.prim) {
                case Prim::uint8: case Prim::uint16: case Prim::uint32: case Prim::uint64:
                    return true;
                default: return false;
            }
        }
        return false;
    }

    /// 约束名求值：用户 concept 优先，其次内置 concept 名。
    /// 返回 nullopt 表示名字未定义（调用方报 E_SEMA_0200）。
    [[nodiscard]] auto eval_named_constraint(std::uint32_t cname, TypeId actual)
        -> std::optional<bool> {
        if (auto cit = concepts_.find(cname); cit != concepts_.end()) {
            const auto decl = cit->second;
            return eval_concept(ast_.node(decl).first_child, actual, ast_.node(decl).b);
        }
        if (actual == kInvalidTypeId) return std::nullopt;
        const auto name = ast_.name_text(cname);
        const auto ar = ast_.type(actual);
        if (name == "integer" || name == "integral") return is_integer(ar);
        if (name == "floating" || name == "floating_point") return is_float(ar);
        if (name == "numeric" || name == "number") return is_numeric(ar);
        if (name == "bool") return ar.prim == Prim::bool_;
        if (name == "string") return ar.prim == Prim::string_;
        return std::nullopt;
    }

    /// concept 里 `sizeof(T)` 的尺寸：复用 size_align_of（标量按字节、托管引用按 4 字节句柄、
    /// 用户类型按布局），保证和 lower 的帧布局看到的是同一个数字。
    [[nodiscard]] auto concept_size_of(TypeId t) -> std::uint32_t {
        return size_align_of(t).first;
    }

    /// 整数比较（sizeof 谓词用）：op 只可能是六种比较运算之一。
    [[nodiscard]] static auto compare_ints(Op op, std::int64_t l, std::int64_t r) -> bool {
        switch (op) {
            case Op::eq: return l == r;
            case Op::ne: return l != r;
            case Op::lt: return l < r;
            case Op::le: return l <= r;
            case Op::gt: return l > r;
            case Op::ge: return l >= r;
            default: return false;
        }
    }

    /// 收集 concept 声明（`C: concept = <条件>;`）：名字 → 声明节点。
    void collect_concepts() {
        for (auto c = ast_.node(ast_.root()).first_child; c != kNoNode;
             c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::concept_decl) continue;
            concepts_[ast_.node(c).a] = c;
        }
    }

    /// 收集函数体里所有 `return` 表达式的类型（`-> _` 推导用，GEN-005）。
    /// saw_multi：出现多值 return（`return (a, b);`）时为 true —— `-> _` 不推导多值，
    /// 调用方据此报"必须显式标注返回类型"（否则只会拿第一个分量猜，语义是错的）。
    void collect_return_types(NodeId fn, std::vector<TypeId>& out, bool& saw_multi) {
        std::vector<NodeId> stack{};
        for (auto c = ast_.node(fn).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto k = ast_.node(c).kind;
            if (k == NodeKind::param || k == NodeKind::contract) continue;
            stack.push_back(c);
        }
        while (!stack.empty()) {
            const auto n = stack.back();
            stack.pop_back();
            if (ast_.node(n).kind == NodeKind::return_stmt) {
                const auto e = ast_.node(n).first_child;
                if (e != kNoNode && ast_.node(e).next_sibling != kNoNode) {
                    saw_multi = true;
                    continue;
                }
                out.push_back(e == kNoNode ? kInvalidTypeId : analyze_expr(e, kInvalidTypeId));
                continue;
            }
            for (auto c = ast_.node(n).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                stack.push_back(c);
            }
        }
    }

    /// 若干 return 类型的公共类型：全同 → 自身；都是数值 → 最宽者；否则无法统一。
    [[nodiscard]] auto common_numeric(TypeId a, TypeId b) -> TypeId {
        if (a == b) return a;
        const auto ta = ast_.type(a);
        const auto tb = ast_.type(b);
        if (!is_numeric(ta) || !is_numeric(tb)) return kInvalidTypeId;
        const auto rank = [](Prim p) {
            switch (p) {
                case Prim::float64: return 3;
                case Prim::int64:
                case Prim::uint64: return 2;
                default: return 1;
            }
        };
        return rank(ta.prim) >= rank(tb.prim) ? a : b;
    }

    /// 是否允许隐式转换。规则（§2.2）：同类型恒可；数值之间允许宽度变化；
    /// **浮点 → 整数禁止**（会静默丢小数，必须显式转换）。
    [[nodiscard]] auto assignable(TypeId to, TypeId from) -> bool {
        // 独占句柄（§22 FEAT-VAL-005）：拷贝是**错误**，只有"派生 → 基类"的上转允许
        // （它同时就是所有权转交；调用点会把源置空）。放在 `to == from` 之前，
        // 否则同型 unique_ptr 的拷贝会被静默放行 —— 那就是双重所有权。
        if (ast_.type(to).prim == Prim::unique_ptr_ || ast_.type(from).prim == Prim::unique_ptr_) {
            if (ast_.type(to).prim != ast_.type(from).prim) return false;
            const auto ta = ast_.type_args_at(ast_.type(to).args);
            const auto fa = ast_.type_args_at(ast_.type(from).args);
            if (ta.size() != 1 || fa.size() != 1) return false;
            if (ta[0] == fa[0]) return false;              // 同型 → 拷贝，禁止
            return derives_from(fa[0], ta[0]);             // 派生 → 基类，允许
        }
        if (to == from) return true;
        // 枚举（§2.2）：只允许**同枚举**隐式赋值/传参（上面已处理）。
        // 与整数、与其它枚举之间一律不隐式转换：C++ 里 enum 能悄悄退化成 int 是
        // 一大类 bug 来源（跨枚举越界值、把 3 当 Color::blue），这里必须写显式 `as`。
        if (ast_.type(to).prim == Prim::enum_ || ast_.type(from).prim == Prim::enum_) return false;
        // 句柄类（容器/expected/宿主资源）：只有完全同一实例才能互相赋值
        if (ast_.type(to).prim == Prim::vector_ || ast_.type(from).prim == Prim::vector_) {
            return false;
        }
        const auto t = ast_.type(to);
        const auto f = ast_.type(from);
        // `std::optional<T>`（v0.3：T 限 @managed）：可以吸收一个 T 的句柄，
        // 也可以与同型 optional 互赋（同型已在上面处理）；0 = 空。
        if (t.prim == Prim::optional_) {
            const auto args = ast_.type_args_at(t.args);
            if (args.size() == 1 && f.prim == Prim::user && is_managed_type(args[0])) {
                return args[0] == from;
            }
            // 值类型 optional<标量>：数值之间按隐式提升吸收；bool / char / 指针 /
            // string 等要求**同型**（与语言其余位置的标量赋值规则一致）。
            // 旧实现只放行 is_numeric，于是 `optional<bool>` 连初始化都被拒绝。
            if (args.size() == 1 && is_numeric(ast_.type(args[0])) && is_numeric(f)) {
                return true;
            }
            if (args.size() == 1 && args[0] == from && is_optional_payload(ast_.type(args[0]))) {
                return true;
            }
            // optional<string>：从 string 吸收。
            if (args.size() == 1 && ast_.type(args[0]).prim == Prim::string_ &&
                f.prim == Prim::string_) {
                return true;
            }
            return false;
        }
        if (f.prim == Prim::optional_) return false;
        // `expected<T, E>` 吸收三样东西：同型句柄、T（成功值）、std::unexpected(E)（失败值）
        if (t.prim == Prim::expected_) {
            if (f.prim == Prim::unexpected_) return true;
            const auto args = ast_.type_args_at(t.args);
            if (args.size() == 2 && args[0] == from) return true;
            // 数值成功值允许隐式提升：`expected<i64, E>` 收 i32 字面量
            if (args.size() == 2 && is_numeric(ast_.type(args[0])) && is_numeric(f) &&
                !(is_float(f) && is_integer(ast_.type(args[0])))) {
                return true;
            }
            return false;
        }
        // 子类型：派生对象可以交给**接口**视图（`in s: Shape` 收一个 Circle）。
        // 接口只有 vptr、没有数据成员，所以"切成基类"在这里不丢任何东西；
        // 具体类作基类时不放行 —— 那会真的切片，必须显式转换。
        if (t.prim == Prim::user && f.prim == Prim::user) {
            const auto tidx = type_index_of(to);
            // §22：上转型的判定不只看 @interface——含虚函数的普通类同样是多态基类。
            if (tidx != kNoType &&
                (result_.types[tidx].is_interface || result_.types[tidx].is_polymorphic)) {
                return derives_from(from, to);
            }
            return false;
        }
        // unique_ptr 向上转换：unique_ptr<Derived> → unique_ptr<Base>（指针表示相同，零成本）
        if (t.prim == Prim::unique_ptr_ && f.prim == Prim::unique_ptr_) {
            const auto ta = ast_.type_args_at(t.args);
            const auto fa = ast_.type_args_at(f.args);
            if (ta.size() == 1 && fa.size() == 1) {
                return ta[0] == fa[0] || derives_from(fa[0], ta[0]);
            }
            return false;
        }
        if (!is_numeric(t) || !is_numeric(f)) return false;
        if (is_float(f) && is_integer(t)) return false;
        return true;
    }

    /// `requires` 的编译期常量求值：布尔/整数字面量、整数比较、`&&`/`||`/`!`。
    /// 其它形态返回 ok=false（报「只支持编译期常量」而不是瞎猜）。
    auto eval_const_bool(NodeId e, bool& ok) -> bool {
        ok = false;
        if (e == kNoNode) return false;
        const auto& n = ast_.node(e);
        switch (n.kind) {
            case NodeKind::bool_lit:
                ok = true;
                return n.a != 0;
            case NodeKind::int_lit:
                ok = true;
                return ast_.int_at(n.a) != 0;
            case NodeKind::unary: {
                if (n.op != Op::logical_not) return false;
                bool inner_ok = false;
                const bool v = eval_const_bool(n.first_child, inner_ok);
                if (!inner_ok) return false;
                ok = true;
                return !v;
            }
            case NodeKind::binary: {
                const auto l = n.first_child;
                const auto r = l == kNoNode ? kNoNode : ast_.node(l).next_sibling;
                if (n.op == Op::logical_and || n.op == Op::logical_or) {
                    bool lok = false;
                    bool rok = false;
                    const bool lv = eval_const_bool(l, lok);
                    const bool rv = eval_const_bool(r, rok);
                    if (!lok || !rok) return false;
                    ok = true;
                    return n.op == Op::logical_and ? (lv && rv) : (lv || rv);
                }
                if (ast_.node(l).kind != NodeKind::int_lit ||
                    ast_.node(r).kind != NodeKind::int_lit) {
                    return false;
                }
                const auto li = ast_.int_at(ast_.node(l).a);
                const auto ri = ast_.int_at(ast_.node(r).a);
                ok = true;
                switch (n.op) {
                    case Op::eq: return li == ri;
                    case Op::ne: return li != ri;
                    case Op::lt: return li < ri;
                    case Op::le: return li <= ri;
                    case Op::gt: return li > ri;
                    case Op::ge: return li >= ri;
                    default: ok = false; return false;
                }
            }
            default: return false;
        }
    }

    /// 该语句是否"必然返回"：避免把 `{ if c { return a; } return b; }` 误判为缺少返回值。
    [[nodiscard]] auto always_returns(NodeId s) -> bool {
        if (s == kNoNode) return false;
        const auto& n = ast_.node(s);
        switch (n.kind) {
            case NodeKind::return_stmt: return true;
            case NodeKind::block:
            case NodeKind::unsafe_block: {
                auto cs = ast_.children(s);
                if (cs.empty()) return false;
                const auto& last = ast_.node(cs.back());
                if (last.kind == NodeKind::expr_stmt) {
                    const auto e = last.first_child;
                    if (e != kNoNode && ast_.node(e).kind == NodeKind::if_expr) {
                        return always_returns(e);
                    }
                }
                return always_returns(cs.back());
            }
            case NodeKind::if_expr: {
                // 只有"if + else 两支都必然返回"才算
                auto cs = ast_.children(s);
                if (cs.size() < 3) return false;
                return always_returns(cs[cs.size() - 2]) && always_returns(cs.back());
            }
            default: return false;
        }
    }

    /// 块求值；value_position=true 时最后一条表达式语句作为块的值。
    auto analyze_block(NodeId block, bool value_position) -> TypeId {
        scopes_.emplace_back();
        TypeId last = kInvalidTypeId;
        auto stmts = ast_.children(block);
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const auto s = stmts[i];
            const bool is_last = (i + 1 == stmts.size());
            const auto t = analyze_stmt(s, value_position && is_last);
            if (is_last && value_position) {
                // 块尾值有两种写法：表达式语句，或裸的 if 表达式（cpp2 的 if-as-value）
                const auto k = ast_.node(s).kind;
                if (k == NodeKind::expr_stmt || k == NodeKind::if_expr) last = t;
            }
        }
        scopes_.pop_back();
        return last;
    }

    auto analyze_stmt(NodeId s, bool value_position) -> TypeId {
        auto& n = ast_.node(s);
        switch (n.kind) {
            case NodeKind::decl: {
                // 同一个 static 声明被重复分析（泛型实例化/内联 lambda 的幂等保护失效时）
                // 会重复追加全局；按符号表判断，命中即跳过。
                if ((n.flags & kFlagStatic) != 0 &&
                    result_.symbols[s].kind == SymKind::global &&
                    result_.symbols[s].index < result_.globals.size() &&
                    result_.globals[result_.symbols[s].index].is_static_local) {
                    return kInvalidTypeId;
                }
                const auto name = n.a;
                TypeId declared = n.b;
                NodeId init = ast_.node(s).first_child;
                TypeId init_type = kInvalidTypeId;
                // §2.9 泛型 lambda 的绑定（`f := :(x: _) -> _ = {...};`）：实参类型只在
                // 调用点存在，这里先登记**占位**函数类型 + 待定信息；第一次调用时
                // 单态化并回填 decl / 作用域绑定 / 初始化器名字结点（见
                // analyze_pending_lambda_call）。只有"未标注类型"的绑定走这条路。
                if (init != kNoNode && (declared == kInvalidTypeId || (n.flags & 1u) != 0) &&
                    (n.flags & kFlagStatic) == 0 && ast_.node(init).kind == NodeKind::name &&
                    current_func_index_ != kNoFuncIndex) {
                    const auto lam = find_lambda_child(cur_func().decl, ast_.node(init).a);
                    if (lam != kNoNode && is_template_decl(lam)) {
                        const auto deferred = make_function_type(
                            std::vector<TypeId>(param_nodes(lam).size(), kInvalidTypeId),
                            kInvalidTypeId);
                        PendingGenericLambdaValue pv{};
                        pv.decl = s;
                        pv.init = init;
                        pv.templ = lam;
                        // 创建点的可见绑定（名字 → 槽号）：声明顺序在 lambda 之后的局部
                        // 不能被它捕获，否则闭包会在创建点读未赋值的槽。内层遮蔽外层时
                        // 快照记内层那一份（scopes_ 从外到内遍历，后写覆盖先写）。
                        for (const auto& sc : scopes_) {
                            for (const auto& [visible_name, binding] : sc.names) {
                                pv.visible_slots.insert_or_assign(visible_name, binding.slot);
                            }
                        }
                        n.b = deferred;
                        n.type = deferred;
                        declare(name, deferred, false, s, n.pass == Pass::const_);
                        if (n.pass == Pass::const_) result_.symbols[s].is_const = true;
                        if (auto* b = lookup_mut(name); b != nullptr) b->pending_lambda = s;
                        pending_lambdas_.emplace(s, std::move(pv));
                        ast_.node(init).type = deferred;
                        return kInvalidTypeId;
                    }
                }
                // 把声明类型作为"期望类型"传下去：`x: T = ()` 这类没有自身类型的
                // 初始化器（默认构造）只有靠它才定得下来。
                if (init != kNoNode) init_type = analyze_expr(init, declared);
                if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) {
                    if (init_type == kInvalidTypeId) {
                        error_at(ErrCode::sema_type_mismatch, s,
                                 std::format("'{}' 缺少类型且无法从初始化器推导", ast_.name_text(name)));
                        declared = t_i32();
                    } else {
                        declared = init_type;
                        n.b = declared;
                    }
                } else if (init_type != kInvalidTypeId && !assignable(declared, init_type) &&
                           ast_.node(init).kind != NodeKind::default_init) {
                    if (ast_.type(declared).prim == Prim::unique_ptr_ &&
                        declared == init_type) {
                        error_at(ErrCode::sema_type_mismatch, s,
                                 std::format("'{}' 是 {}（独占所有权，move-only）：不能拷贝，"
                                             "让它成为最后一次使用，或用 move()",
                                             ast_.name_text(name), tname(declared)));
                    } else {
                        error_at(ErrCode::sema_type_mismatch, s,
                                 std::format("'{}' 声明为 {}，初始化器是 {}{}", ast_.name_text(name),
                                             tname(declared), tname(init_type),
                                             ast_.type(declared).prim == Prim::enum_
                                                 ? "（枚举与整数之间必须显式 `as`："
                                                   "`Color::red`，或 `n as Color`）"
                                                 : ""));
                    }
                }
                check_declared_type(declared, s);
                n.type = declared;
                // `static` 局部：存储落到模块级全局（帧会回收），名字仍只在当前块可见。
                // 首次执行到该声明时求值一次初值，之后复用（lowering 的 guard 控制流）。
                if ((n.flags & kFlagStatic) != 0) {
                    if (static_local_storage_ok(ast_.type(declared))) {
                        add_static_local(s, name, declared);
                        return kInvalidTypeId;
                    }
                    error_at(ErrCode::low_unsupported, s,
                             std::format("static 局部 '{}' 的存储类型 {} 尚未支持：目前只支持"
                                         "标量（i8..u64 / bool / f32 / f64 / char / 枚举）、"
                                         "std::string 与非托管的用户值类型；图类型（GC 回收点"
                                         "销毁，无退出期析构）与容器（vector/map/set/"
                                         "optional/pair/…，没有静态存储布局）仍不支持",
                                         ast_.name_text(name), tname(declared)));
                    // 编译已经失败；回退成普通局部只是为了让后续语句继续分析，
                    // 避免级联成一片"未声明的标识符"。
                }
                declare(name, declared, false, s, n.pass == Pass::const_);
                if (n.pass == Pass::const_) result_.symbols[s].is_const = true;
                return kInvalidTypeId;
            }
            case NodeKind::multi_decl: {
                // F22：`(q, r) := f(...);` —— 一次调用、多个结果。
                auto cs = ast_.children(s);
                if (cs.size() < 2) {
                    error_at(ErrCode::sema_arity_mismatch, s, "多值解包缺少初始化表达式");
                    return kInvalidTypeId;
                }
                const auto init = cs.back();
                const auto t = analyze_multi_value(init);
                std::vector<TypeId> parts{};
                if (t != kInvalidTypeId) {
                    if (ast_.type(t).prim != Prim::multi_) {
                        error_at(ErrCode::sema_type_mismatch, init,
                                 std::format("右侧不是多值返回调用（类型 {}），不能解包",
                                             tname(t)));
                    } else {
                        parts = ast_.type_args_at(ast_.type(t).args);
                    }
                }
                const auto n_names = cs.size() - 1;
                if (!parts.empty() && parts.size() != n_names) {
                    error_at(ErrCode::sema_arity_mismatch, s,
                             std::format("解包需要 {} 个名字，实际 {}", parts.size(), n_names));
                }
                for (std::size_t i = 0; i < n_names; ++i) {
                    // 出错时也把名字声明成 i32：避免后续语句级联成"未声明的标识符"。
                    const auto ty = i < parts.size() ? parts[i] : t_i32();
                    declare(ast_.node(cs[i]).a, ty, false, cs[i]);
                    ast_.node(cs[i]).type = ty;
                }
                return kInvalidTypeId;
            }
            case NodeKind::return_stmt: {
                const auto mrt = ast_.type(current_return_);
                if (mrt.prim == Prim::multi_) {
                    // F22：多值返回。两种合法形态：
                    //   ① `return (a, b);` —— child 逐个对应分量；
                    //   ② `return f(...);`  —— 转发另一个同形多值调用。
                    const auto parts = ast_.type_args_at(mrt.args);
                    auto cs = ast_.children(s);
                    if (cs.size() == 1 && ast_.node(cs[0]).kind != NodeKind::call) {
                        // `return (1);` 这类：只有一个标量值，不可能是多值转发。
                        error_at(ErrCode::sema_arity_mismatch, s,
                                 std::format("多值返回需要 {} 个分量，实际 1", parts.size()));
                        (void)analyze_expr(cs[0], kInvalidTypeId);
                        return kInvalidTypeId;
                    }
                    if (cs.size() == 1) {
                        const auto t = analyze_multi_value(cs[0]);
                        if (t != kInvalidTypeId) {
                            if (ast_.type(t).prim != Prim::multi_) {
                                error_at(ErrCode::sema_arity_mismatch, s,
                                         std::format("多值返回需要 {} 个分量，实际 1 个",
                                                     parts.size()));
                            } else if (ast_.type_args_at(ast_.type(t).args).size() !=
                                       parts.size()) {
                                error_at(ErrCode::sema_arity_mismatch, s,
                                         std::format("多值返回需要 {} 个分量，转发调用给出 {} 个",
                                                     parts.size(),
                                                     ast_.type_args_at(ast_.type(t).args)
                                                         .size()));
                            }
                        }
                        return kInvalidTypeId;
                    }
                    if (cs.size() != parts.size()) {
                        error_at(ErrCode::sema_arity_mismatch, s,
                                 std::format("多值返回需要 {} 个分量，实际 {}", parts.size(),
                                             cs.size()));
                    }
                    for (std::size_t i = 0; i < cs.size(); ++i) {
                        if (i < parts.size()) {
                            const auto t = analyze_expr(cs[i], parts[i]);
                            if (t != kInvalidTypeId && !assignable(parts[i], t)) {
                                error_at(ErrCode::sema_type_mismatch, cs[i],
                                         std::format("返回的第 {} 个分量应为 {}，实际 {}", i + 1,
                                                     tname(parts[i]), tname(t)));
                            }
                        } else {
                            (void)analyze_expr(cs[i], kInvalidTypeId);  // 已报个数不符
                        }
                    }
                    return kInvalidTypeId;
                }
                NodeId e = n.first_child;
                TypeId t = kInvalidTypeId;
                if (e != kNoNode) t = analyze_expr(e, current_return_);
                const auto ret = ast_.type(current_return_);
                if (ret.prim == Prim::void_) {
                    if (e != kNoNode) {
                        error_at(ErrCode::sema_void_misuse, s, "void 函数不应返回值");
                    }
                } else if (e == kNoNode) {
                    error_at(ErrCode::sema_missing_return, s, "return 缺少返回值");
                } else if (!assignable(current_return_, t)) {
                    error_at(ErrCode::sema_type_mismatch, s,
                             std::format("返回值应为 {}，实际 {}", tname(current_return_), tname(t)));
                }
                return kInvalidTypeId;
            }
            case NodeKind::expr_stmt: {
                NodeId e = n.first_child;
                const auto t = analyze_expr(e, kInvalidTypeId);
                (void)value_position;
                return t;
            }
            case NodeKind::while_stmt: {
                auto cs = ast_.children(s);
                if (!cs.empty()) {
                    const auto cond = analyze_expr(cs[0], kInvalidTypeId);
                    if (cond != kInvalidTypeId && ast_.type(cond).prim != Prim::bool_) {
                        error_at(ErrCode::sema_type_mismatch, cs[0], "while 的条件必须是 bool");
                    }
                }
                if (cs.size() > 1) analyze_block(cs[1], false);
                return kInvalidTypeId;
            }
            case NodeKind::for_range: {
                // `for xs do (i) { ... }`（容器）或 `for a ..< b do (i) { ... }`（整数范围）。
                auto cs = ast_.children(s);
                if (cs.size() < 3) return kInvalidTypeId;
                if (ast_.node(cs[0]).kind == NodeKind::range_expr) {
                    auto rs = ast_.children(cs[0]);
                    const auto st = analyze_expr(rs[0], kInvalidTypeId);
                    const auto en = analyze_expr(rs[1], kInvalidTypeId);
                    if (st != kInvalidTypeId && !is_integer_type(st)) {
                        error_at(ErrCode::sema_type_mismatch, rs[0],
                                 std::format("整数范围的起点必须是整数，实际 {}", tname(st)));
                    }
                    if (en != kInvalidTypeId && !is_integer_type(en)) {
                        error_at(ErrCode::sema_type_mismatch, rs[1],
                                 std::format("整数范围的终点必须是整数，实际 {}", tname(en)));
                    }
                    // 循环变量取终点类型：`for 0 ..< nums.size() do (i)` 里 i 与
                    // size() 同型，nums[i] 的下标检查自然通过。
                    const auto vt = en != kInvalidTypeId ? en : st;
                    ast_.node(cs[1]).type = vt;
                    scopes_.push_back(Scope{});
                    if (vt != kInvalidTypeId) declare(ast_.node(cs[1]).a, vt, false, cs[1]);
                    analyze_block(cs[2], false);
                    scopes_.pop_back();
                    return kInvalidTypeId;
                }
                const auto rt = analyze_expr(cs[0], kInvalidTypeId);
                TypeId elem = kInvalidTypeId;
                if (rt != kInvalidTypeId) {
                    const auto r = ast_.type(rt);
                    if (r.prim == Prim::vector_) {
                        const auto args = ast_.type_args_at(r.args);
                        if (!args.empty()) elem = args[0];
                    } else if (r.prim == Prim::chan_) {
                        // `for ch do (v)`（§6.3）：把通道里的值一个个取完，
                        // 收口条件是"已关闭且缓冲已空"（lower 的循环条件据此生成）。
                        elem = chan_elem_of(rt);
                        n.flags |= kFlagChanRange;
                    } else if (r.prim == Prim::map_) {
                        // `for m do (kv)`：按索引顺序产出 std::pair<K, V>（值语义快照）。
                        const auto args = ast_.type_args_at(r.args);
                        if (args.size() == 2 &&
                            (ast_.type(args[0]).prim == Prim::string_ ||
                             ast_.type(args[0]).prim == Prim::int64 ||
                             ast_.type(args[0]).prim == Prim::float64 ||
                             ast_.type(args[0]).prim == Prim::bool_) &&
                            (is_scalar_elem(ast_.type(args[1]).prim) ||
                             ast_.type(args[1]).prim == Prim::string_)) {
                            TypeRef pr{};
                            pr.prim = Prim::pair_;
                            pr.args = ast_.add_type_args(args);
                            elem = ast_.add_type(pr);
                            n.b = 1;
                        } else {
                            error_at(ErrCode::low_unsupported, cs[0],
                                     "map 迭代目前只支持 map<std::string|i64|f64|bool, 标量>");
                        }
                    } else if (r.prim == Prim::set_) {
                        // `for s do (v)`：按有序索引产出 i64（node.b = 2 标记 set 迭代）。
                        const auto args = ast_.type_args_at(r.args);
                        // 元素类型支持 i64 与 f64（f64 以位型存放，迭代时再回到 f64）。
                        if (args.size() == 1 &&
                            (ast_.type(args[0]).prim == Prim::int64 ||
                             ast_.type(args[0]).prim == Prim::float64 ||
                             ast_.type(args[0]).prim == Prim::bool_)) {
                            elem = args[0];
                            n.b = 2;
                        } else {
                            error_at(ErrCode::low_unsupported, cs[0],
                                     "set 迭代目前只支持 std::set<i64> / std::set<f64> / std::set<bool>");
                        }
                    } else {
                        error_at(ErrCode::low_unsupported, cs[0],
                                 std::format("for 的范围表达式必须是 std::vector<T> 或 chan<T>，"
                                             "实际 {}",
                                             tname(rt)));
                    }
                }
                // 循环变量只在体内可见，而且**不是独立对象**：它是元素的引用，
                // 所以不参与析构（lowering 不会给它建对象槽）。
                ast_.node(cs[1]).type = elem;
                scopes_.push_back(Scope{});
                if (elem != kInvalidTypeId) declare(ast_.node(cs[1]).a, elem, false, cs[1]);
                analyze_block(cs[2], false);
                scopes_.pop_back();
                return kInvalidTypeId;
            }
            case NodeKind::fiber_stmt: {
                // `fiber f(args);`（§6.3，v0.14 起关键字更名）：被调必须是**具名函数**
                // （v0.3 没有函数值），实参在进入新执行体后求值。返回类型丢弃。
                auto cs = ast_.children(s);
                if (cs.empty()) {
                    error_at(ErrCode::sema_arity_mismatch, s, "fiber 缺少被调用的函数");
                    return kInvalidTypeId;
                }
                const auto call = cs[0];
                const auto callee = ast_.node(call).first_child;
                if (callee == kNoNode || ast_.node(callee).kind != NodeKind::name) {
                    error_at(ErrCode::low_unsupported, s,
                             "fiber 的目标必须是具名函数调用：fiber f(args);"
                             "（函数值/闭包随 §17.2 交付）");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(call, kInvalidTypeId);
                if (result_.symbols[callee].kind != SymKind::func) {
                    error_at(ErrCode::sema_call_non_function, callee,
                             "fiber 的目标必须是已声明的函数");
                }
                return kInvalidTypeId;
            }
            case NodeKind::delete_stmt: {
                auto cs = ast_.children(s);
                if (cs.empty()) {
                    error_at(ErrCode::sema_arity_mismatch, s, "delete 需要操作数");
                    return kInvalidTypeId;
                }
                const auto t = analyze_expr(cs[0], kInvalidTypeId);
                if (t != kInvalidTypeId && ast_.type(t).prim != Prim::unique_ptr_) {
                    error_at(ErrCode::sema_type_mismatch, cs[0],
                             "delete 的操作数必须是 std::unique_ptr<T>");
                }
                return kInvalidTypeId;
            }
            case NodeKind::inspect_stmt: {
                // `inspect (e) { is 模式 => 块 ... }`（§2.4）：按书写顺序第一个匹配分支。
                auto cs = ast_.children(s);
                if (cs.empty()) {
                    error_at(ErrCode::sema_arity_mismatch, s, "inspect 需要被检表达式");
                    return kInvalidTypeId;
                }
                const auto subj = analyze_expr(cs[0], kInvalidTypeId);
                bool saw_catchall = false;
                for (std::size_t i = 1; i < cs.size(); ++i) {
                    const auto arm = cs[i];
                    auto acs = ast_.children(arm);
                    const auto kind = static_cast<InspectPatternKind>(ast_.node(arm).a);
                    if (kind == InspectPatternKind::catchall) {
                        if (saw_catchall) {
                            error_at(ErrCode::sema_type_mismatch, arm,
                                     "inspect 只能有一个 `is _` 分支");
                        }
                        saw_catchall = true;
                    } else if (kind == InspectPatternKind::literal && !acs.empty()) {
                        const auto pt = analyze_expr(acs[0], subj);
                        if (subj != kInvalidTypeId && pt != kInvalidTypeId &&
                            !(assignable(subj, pt) || assignable(pt, subj))) {
                            error_at(ErrCode::sema_type_mismatch, acs[0],
                                     std::format("inspect 模式类型 {} 与被检表达式 {} 不匹配",
                                                 tname(pt), tname(subj)));
                        }
                    } else if (kind == InspectPatternKind::type) {
                        // `is T`：静态类型直接判定；unique_ptr<@interface> 走运行时 vptr 比较
                        const auto tt = ast_.node(arm).b;
                        // parser 只能把 `is Color::red` 解析成"类型模式"（成员名长得像限定类型名）。
                        // 不在这里报错的话，这条分支永远匹配不上 —— 静默的错误行为。
                        const auto tr = ast_.type(tt);
                        if (tr.prim == Prim::user && !types_by_name_.contains(tr.pointee)) {
                            if (const auto em = lookup_enum_member(tr.pointee);
                                em.prefix_is_enum) {
                                error_at(ErrCode::low_unsupported, arm,
                                         "inspect 暂不支持枚举成员模式（`is Color::red`）；"
                                         "请写 `if x == Color::red`");
                            } else {
                                error_at(ErrCode::sema_unknown_identifier, arm,
                                         std::format("未知类型 '{}'",
                                                     ast_.name_text(tr.pointee)));
                            }
                        }
                        const bool yes = subj != kInvalidTypeId && tt != kInvalidTypeId &&
                                         (subj == tt || derives_from(subj, tt));
                        bool runtime = false;
                        if (!yes && subj != kInvalidTypeId) {
                            const auto sr = ast_.type(subj);
                            if (sr.prim == Prim::unique_ptr_) {
                                const auto args = ast_.type_args_at(sr.args);
                                if (args.size() == 1) {
                                    const auto idx = type_index_of(args[0]);
                                    if (idx != kNoType && result_.types[idx].is_interface) {
                                        runtime = true;
                                    }
                                }
                            }
                        }
                        if (yes) ast_.node(arm).flags |= 1u;
                        if (runtime) ast_.node(arm).flags |= 2u;
                    }
                    if (!acs.empty()) analyze_block(acs.back(), false);
                }
                return kInvalidTypeId;
            }
            case NodeKind::select_stmt: {
                // `select { case ... }`（§6.3）：多路复用。语义是"按书写顺序取第一个
                // 就绪分支"（v0.3 没有抢占式调度，随机化选择只会让输出不可复现）。
                auto cases = ast_.children(s);
                if (cases.empty()) {
                    error_at(ErrCode::sema_arity_mismatch, s, "select 至少需要一个 case");
                    return kInvalidTypeId;
                }
                bool saw_default = false;
                for (auto c : cases) {
                    auto& cn = ast_.node(c);
                    auto ccs = ast_.children(c);
                    const auto kind = static_cast<SelectCaseKind>(cn.a);
                    if (kind == SelectCaseKind::default_) {
                        if (saw_default) {
                            error_at(ErrCode::sema_type_mismatch, c,
                                     "select 只能有一个 default 分支");
                        }
                        saw_default = true;
                        if (!ccs.empty()) analyze_block(ccs.back(), false);
                        continue;
                    }
                    if (kind == SelectCaseKind::recv_discard) {
                        const auto ct = analyze_expr(ccs[0], kInvalidTypeId);
                        if (ct != kInvalidTypeId && ast_.type(ct).prim != Prim::chan_) {
                            error_at(ErrCode::sema_type_mismatch, ccs[0],
                                     std::format("select 的 `<-` 操作数必须是 chan<T>，实际 {}",
                                                 tname(ct)));
                        }
                        analyze_block(ccs.back(), false);
                        continue;
                    }
                    // pending：`case X <- Y:`，方向看哪一侧是通道。
                    // 先看右侧——接收是主用法，且右侧是通道时左侧名字可能**还没声明**
                    // （`case v <- ch:` 就地声明 v，Go 风格），先求值它就会报"未声明"。
                    const auto yt = analyze_expr(ccs[1], kInvalidTypeId);
                    const bool y_is_chan =
                        yt != kInvalidTypeId && ast_.type(yt).prim == Prim::chan_;
                    if (y_is_chan) {
                        // 接收分支：左侧若无声明，就地声明为该 case 作用域里的局部变量
                        cn.a = static_cast<std::uint32_t>(SelectCaseKind::recv);
                        const auto elem = chan_elem_of(yt);
                        const bool is_name = ast_.node(ccs[0]).kind == NodeKind::name;
                        if (!is_name) {
                            error_at(ErrCode::sema_type_mismatch, ccs[0],
                                     "select 接收分支的绑定目标必须是变量名：`case v <- ch:`");
                            analyze_block(ccs.back(), false);
                            continue;
                        }
                        scopes_.emplace_back();  // 绑定变量只在分支体内可见
                        const auto& sym = result_.symbols[ccs[0]];
                        if (sym.kind == SymKind::none) {
                            if (elem != kInvalidTypeId) {
                                declare(ast_.node(ccs[0]).a, elem, false, ccs[0]);
                            }
                        } else {
                            // 已声明：走正常表达式解析（顺带把 node.symbol 绑上），
                            // 再检查元素类型能不能写进它。
                            const auto xt = analyze_expr(ccs[0], kInvalidTypeId);
                            if (elem != kInvalidTypeId && xt != kInvalidTypeId &&
                                !assignable(elem, xt)) {
                                error_at(ErrCode::sema_type_mismatch, ccs[0],
                                         std::format("通道元素是 {}，绑定变量是 {}",
                                                     tname(elem), tname(xt)));
                            }
                        }
                        ast_.node(ccs[0]).type = elem;
                        analyze_block(ccs.back(), false);
                        scopes_.pop_back();
                        continue;
                    }
                    // 剩下的只可能是发送：左侧必须是通道
                    const auto xt = analyze_expr(ccs[0], kInvalidTypeId);
                    if (xt == kInvalidTypeId || ast_.type(xt).prim != Prim::chan_) {
                        error_at(ErrCode::sema_type_mismatch, c,
                                 "select 分支要求恰好一侧是 chan<T>："
                                 "`case v <- ch:`（收）/ `case ch <- v:`（发）");
                        analyze_block(ccs.back(), false);
                        continue;
                    }
                    cn.a = static_cast<std::uint32_t>(SelectCaseKind::send);
                    const auto elem = chan_elem_of(xt);
                    if (elem != kInvalidTypeId && yt != kInvalidTypeId &&
                        !assignable(elem, yt)) {
                        error_at(ErrCode::sema_type_mismatch, ccs[1],
                                 std::format("通道元素是 {}，发送的是 {}", tname(elem),
                                             tname(yt)));
                    }
                    analyze_block(ccs.back(), false);
                }
                return kInvalidTypeId;
            }
            case NodeKind::block: {
                // 裸块语句：子节点**就是**语句列表，不能再往下取一层
                // （取 cs[0] 会把第一条语句当块，块内其余语句全部被跳过）。
                const auto t = analyze_block(s, value_position);
                n.type = t;
                return t;
            }
            case NodeKind::unsafe_block: {
                // unsafe 块是"包一层"的：cs[0] 才是里面的块。
                const bool prev_unsafe = in_unsafe_;
                in_unsafe_ = true;
                auto cs = ast_.children(s);
                const auto t = cs.empty() ? kInvalidTypeId : analyze_block(cs[0], value_position);
                in_unsafe_ = prev_unsafe;
                n.type = t;
                return t;
            }
            case NodeKind::throw_stmt: {
                // §23.2：throw 必须带括号（parser 已保证），且必须抛一个值。
                auto e = n.first_child;
                if (e == kNoNode) {
                    error_at(ErrCode::sema_type_mismatch, s, "throw 需要一个异常对象：throw(expr)");
                    return kInvalidTypeId;
                }
                const auto t = analyze_expr(e, kInvalidTypeId);
                if (t != kInvalidTypeId) {
                    const auto& tr = ast_.type(t);
                    if (tr.prim == cupel::syntax::Prim::void_) {
                        error_at(ErrCode::sema_void_misuse, e, "不能抛出 void 表达式");
                    } else if (tr.prim == cupel::syntax::Prim::user) {
                        // 用户类型按值装箱（§23.4 施工差异）：载荷进 tag 参数的是箱地址（i32），
                        // 捕获方从箱里拷回自己的对象槽。箱子不回收（与 expected 同策略）。
                        if (type_index_of(t) == kNoType) {
                            error_at(ErrCode::low_unsupported, e,
                                     "只有 @value 用户类型可以作为异常载荷");
                        }
                    }
                }
                return kInvalidTypeId;
            }
            case NodeKind::try_stmt: {
                auto cs = ast_.children(s);
                if (cs.empty()) return kInvalidTypeId;
                (void)analyze_stmt(cs[0], false);
                for (std::size_t i = 1; i < cs.size(); ++i) {
                    const auto& cl = ast_.node(cs[i]);
                    scopes_.emplace_back();
                    if ((cl.flags & cupel::syntax::kFlagCatchAll) == 0) {
                        check_declared_type(cl.b, cs[i]);
                        if (cl.a != 0) declare(cl.a, cl.b, false, cs[i]);
                    }
                    auto body = ast_.children(cs[i]);
                    if (!body.empty()) (void)analyze_stmt(body[0], false);
                    scopes_.pop_back();
                }
                return kInvalidTypeId;
            }
            case NodeKind::break_stmt:
            case NodeKind::continue_stmt: return kInvalidTypeId;
            case NodeKind::func_decl: {
                // 局部函数：v0.1 允许声明（闭包捕获不支持的语义在 lowering 阶段限制）
                return kInvalidTypeId;
            }
            case NodeKind::if_expr: {
                const auto t = analyze_expr(s, kInvalidTypeId);
                return value_position ? t : kInvalidTypeId;
            }
            default: {
                const auto t = analyze_expr(s, kInvalidTypeId);
                return t;
            }
        }
    }

    /// §2.9 泛型：把类型里的类型参数替换成具体类型。
    /// 类型参数替换：普通参数放 single；类型包（`Ts...: type`）放 pack。
    /// 包必须在展开位置消费（`Ts...`），这里遇到包直接报「不能当单个类型用」由调用方兜底。
    struct SubstEntry {
        TypeId single{kInvalidTypeId};
        std::vector<TypeId> pack{};
        bool is_pack{false};
    };
    using SubstMap = std::unordered_map<std::uint32_t, SubstEntry>;

    [[nodiscard]] auto subst_type(TypeId t, const SubstMap& subst) -> TypeId {
        if (t == kInvalidTypeId) return t;
        const TypeRef r = ast_.type(t);
        if (r.prim == Prim::user && r.args == 0) {
            if (auto it = subst.find(r.pointee); it != subst.end()) {
                return it->second.is_pack ? kInvalidTypeId : it->second.single;
            }
        }
        if (r.args != 0) {
            const auto args = ast_.type_args_at(r.args);
            std::vector<TypeId> na{};
            na.reserve(args.size());
            bool changed = false;
            for (auto a : args) {
                auto s = subst_type(a, subst);
                na.push_back(s);
                if (s != a) changed = true;
            }
            if (!changed) return t;
            TypeRef nr = r;
            nr.args = ast_.add_type_args(std::move(na));
            return ast_.add_type(nr);
        }
        if (r.prim == Prim::pointer && r.pointee != kInvalidTypeId) {
            const auto p = subst_type(r.pointee, subst);
            if (p == r.pointee) return t;
            TypeRef nr = r;
            nr.pointee = p;
            return ast_.add_type(nr);
        }
        return t;
    }

    /// 深拷贝一棵声明子树，同时做类型替换；pinject 用于给省略类型的参数落具体类型。
    auto clone_tree(NodeId src, const SubstMap& subst,
                    const std::unordered_map<NodeId, TypeId>& pinject) -> NodeId {
        const Node sn = ast_.node(src);  // 拷贝：make/递归会让节点池重分配
        const auto nid = ast_.make(sn.kind, sn.span);
        {
            auto& dn = ast_.node(nid);
            dn.a = sn.a;
            dn.op = sn.op;
            dn.pass = sn.pass;
            dn.flags = sn.flags;
            dn.b = (sn.b == kInvalidTypeId) ? kInvalidTypeId : subst_type(sn.b, subst);
            dn.type = (sn.type == kInvalidTypeId) ? kInvalidTypeId : subst_type(sn.type, subst);
            if (auto it = pinject.find(src); it != pinject.end()) dn.b = it->second;
        }
        for (auto c = ast_.node(src).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::type_param) continue;
            ast_.add_child(nid, clone_tree(c, subst, pinject));
        }
        return nid;
    }

    /// 展开类型包形参：把「类型是类型包名」的 param 节点替换成 N 个具体类型的 param。
    void expand_pack_params(NodeId clone, const SubstMap& subst) {
        NodeId prev = kNoNode;
        NodeId target = kNoNode;
        for (auto c = ast_.node(clone).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::param) { prev = c; continue; }
            const auto pt = ast_.node(c).b;
            if (pt == kInvalidTypeId) { prev = c; continue; }
            const auto pr = ast_.type(pt);
            if (pr.prim != Prim::user || pr.args != 0) { prev = c; continue; }
            const auto it = subst.find(pr.pointee);
            if (it == subst.end() || !it->second.is_pack) { prev = c; continue; }
            target = c;
            break;
        }
        if (target == kNoNode) return;
        const auto pr = ast_.type(ast_.node(target).b);
        const auto& pack = subst.at(pr.pointee).pack;
        const auto after = ast_.node(target).next_sibling;
        const Node tmpl = ast_.node(target);
        NodeId first_new = kNoNode;
        NodeId last_new = kNoNode;
        for (std::size_t i = 0; i < pack.size(); ++i) {
            const auto np = ast_.make(NodeKind::param, tmpl.span);
            {
                auto& d = ast_.node(np);
                d.a = tmpl.a;
                d.b = pack[i];
                d.pass = tmpl.pass;
                d.flags = static_cast<std::uint16_t>(tmpl.flags & ~kFlagVariadic);
                d.next_sibling = kNoNode;
            }
            if (first_new == kNoNode) { first_new = np; } else { ast_.node(last_new).next_sibling = np; }
            last_new = np;
        }
        if (first_new == kNoNode) {
            if (prev == kNoNode) { ast_.node(clone).first_child = after; } else { ast_.node(prev).next_sibling = after; }
            return;
        }
        if (prev == kNoNode) { ast_.node(clone).first_child = first_new; } else { ast_.node(prev).next_sibling = first_new; }
        ast_.node(last_new).next_sibling = after;
    }
    /// 在调用点实例化一个泛型函数（编译期单态化：克隆声明 + 类型替换 + 排队分析）。
    auto instantiate_function_call(NodeId call, NodeId callee, const std::vector<NodeId>& cs,
                                   NodeId tdecl) -> TypeId {
        std::vector<std::uint32_t> tnames{};
        std::vector<bool> tpack{};
        std::vector<std::uint32_t> tconcept{};  // 每个类型参数的约束名（0 = 无）
        for (auto c = ast_.node(tdecl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind != NodeKind::type_param) continue;
            tnames.push_back(ast_.node(c).a);
            tpack.push_back((ast_.node(c).flags & kFlagVariadic) != 0);
            tconcept.push_back(ast_.node(c).b);
            // 约束的求值推迟到 `subst` 建好之后：只有那里才同时拿到
            // 每个类型参数的实参类型（含只出现在返回类型里的参数）。
        }
        const auto params = param_nodes(tdecl);
        std::vector<TypeId> argt{};
        for (std::size_t i = 1; i < cs.size(); ++i) {
            argt.push_back(analyze_expr(cs[i], kInvalidTypeId));
        }
        SubstMap subst{};
        std::unordered_map<NodeId, TypeId> pinject{};
        std::vector<TypeId> effective{};
        for (std::size_t i = 0; i < params.size(); ++i) {
            const TypeId pt = ast_.node(params[i]).b;
            const TypeId at = i < argt.size() ? argt[i] : kInvalidTypeId;
            if (pt == kInvalidTypeId) {
                pinject.emplace(params[i], at);
                effective.push_back(at);
                continue;
            }
            const TypeRef pr = ast_.type(pt);
            if (pr.prim == Prim::user && pr.args == 0 &&
                std::ranges::find(tnames, pr.pointee) != tnames.end()) {
                const auto ti = static_cast<std::size_t>(
                    std::ranges::find(tnames, pr.pointee) - tnames.begin());
                // 类型包展开形参：收集剩余实参类型进包
                if (ti < tpack.size() && tpack[ti]) {
                    std::vector<TypeId> pack{};
                    for (std::size_t k = i; k < argt.size(); ++k) pack.push_back(argt[k]);
                    subst.emplace(pr.pointee, SubstEntry{kInvalidTypeId, std::move(pack), true});
                    break;
                }
                if (ti < tpack.size() && tpack[ti]) {
                    // 类型包（`Ts...: type`）目前只在语法层被接受：展开位置还没实现，
                    // 所以「把包当单个类型用」必须明确报错，不能静默当成普通参数。
                    error_at(ErrCode::sema_type_mismatch, tdecl,
                             std::format("类型参数包 '{}' 还不能当单个类型使用（展开尚未实现，"
                                         "见 docs/internals/generics-plan.md §4）",
                                         ast_.name_text(pr.pointee)));
                    return kInvalidTypeId;
                }
                subst.emplace(pr.pointee, SubstEntry{at, {}, false});
            }
            effective.push_back(subst_type(pt, subst));
        }
        // `<T: C>`：在实例化点用每个类型参数的实际类型求值。所有参数（含只出现在
        // 返回类型里的 T）都在 `subst` 里，避免漏检；类型包暂不参与约束。
        for (std::size_t i = 0; i < tnames.size() && i < tconcept.size(); ++i) {
            if (tconcept[i] == 0) continue;
            const auto sit = subst.find(tnames[i]);
            if (sit == subst.end() || sit->second.is_pack ||
                sit->second.single == kInvalidTypeId) {
                continue;
            }
            const auto cname = tconcept[i];
            const auto sat = eval_named_constraint(cname, sit->second.single);
            if (!sat.has_value()) {
                error_at(ErrCode::sema_unknown_identifier, tdecl,
                         std::format("未定义的 concept 约束 '{}'", ast_.name_text(cname)));
                return kInvalidTypeId;
            }
            if (!*sat) {
                error_at(ErrCode::sema_concept_unsatisfied, tdecl,
                         std::format("类型 '{}' 不满足约束 '{}'",
                                     tname(sit->second.single), ast_.name_text(cname)));
                return kInvalidTypeId;
            }
        }
        // `-> _`（GEN-005）：**不再**用「第一个参数类型」猜——把返回类型留空，
        // 克隆后立即分析函数体，由全部 return 表达式推导（见下面的立即分析）。
        const bool ret_pending = ast_.node(tdecl).b == kInvalidTypeId;
        TypeId ret = ret_pending ? kInvalidTypeId : subst_type(ast_.node(tdecl).b, subst);

        const auto clone = clone_tree(tdecl, subst, pinject);
        expand_pack_params(clone, subst);
        if (!ret_pending) ast_.node(clone).b = ret;
        if (ret_pending) deduced_ret_funcs_.insert(clone);
        ast_.add_child(ast_.root(), clone);
        if (result_.symbols.size() < ast_.node_count()) result_.symbols.resize(ast_.node_count());
        func_order_.push_back(clone);
        result_.symbols[callee] = Symbol{SymKind::func, clone};
        const auto cparams = param_nodes(clone);
        for (std::size_t i = 0; i < cparams.size() && i < argt.size(); ++i) {
            const auto want = ast_.node(cparams[i]).b;
            if (want != kInvalidTypeId && argt[i] != kInvalidTypeId && !assignable(want, argt[i])) {
                error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                         std::format("第 {} 个实参应为 {}，实际 {}", i + 1, tname(want),
                                     tname(argt[i])));
            }
            // 泛型实例化不走 check_call_args，标量 out / inout 的"实参必须是写回目标"
            // 要在这里补。
            const auto pass = ast_.node(cparams[i]).pass;
            if ((pass == Pass::out || pass == Pass::inout) && want != kInvalidTypeId &&
                ast_.type(want).prim != Prim::user) {
                const auto argn = cs[i + 1];
                bool lvalue = ast_.node(argn).kind == NodeKind::name;
                if (lvalue) {
                    const auto s = result_.symbols[argn];
                    lvalue = (s.kind == SymKind::local || s.kind == SymKind::global) &&
                             !s.is_const;
                }
                if (!lvalue) {
                    error_at(ErrCode::syn_bad_assignment_target, argn,
                             pass == Pass::out
                                 ? "标量 out 实参必须是变量（局部/全局），不能是字面量、"
                                   "成员访问或临时值"
                                 : "标量 inout 实参必须是变量（局部/全局），不能是字面量、"
                                   "成员访问或临时值");
                }
            }
        }
        // `-> _`：立即分析克隆（拿推导出的返回类型），再回填调用点。
        // 分析会重置分析器状态（作用域/当前函数/返回类型），所以先保存再恢复。
        if (ret_pending) {
            auto saved_scopes = std::move(scopes_);
            const auto saved_return = current_return_;
            const auto saved_type = current_type_;
            const auto saved_func_index = current_func_index_;
            const bool saved_unsafe = in_unsafe_;
            analyze_function(clone, owner_type_of(clone));
            scopes_ = std::move(saved_scopes);
            current_return_ = saved_return;
            current_type_ = saved_type;
            current_func_index_ = saved_func_index;
            in_unsafe_ = saved_unsafe;
            ret = ast_.node(clone).b;
            if (ret == kInvalidTypeId) {
                error_at(ErrCode::sema_type_mismatch, tdecl,
                         "`-> _` 的返回类型无法从 return 表达式推导（请显式标注）");
                return kInvalidTypeId;
            }
        }
        ast_.node(call).type = ret;
        return ast_.type(ret).prim == Prim::void_ ? kInvalidTypeId : ret;
    }

    // —— §2.9 泛型 lambda：调用点 / 期望类型的单态化 ——
    //
    // 仓库的 lambda 是 parser 就做 λ-lifting 的**具名函数声明**（`_lambda_N`），
    // 表达式位置只留一个指向它的 name 结点。所以「泛型 lambda」= 一个按 is_template
    // 规则被收进 templates_ 的局部函数声明：
    //   - 形参写 `x: _`（parser 归一成空类型）⇒ 形参类型由实参定；
    //   - 返回写 `-> _` ⇒ 返回类型由 lambda 体的 return 收集（同泛型函数）。
    // 单态化只做两件事：clone_tree + 类型注入，然后在**创建点作用域**里
    // analyze_lambda_inline——后续完全复用既有的 lambda 降级（无捕获=funcref 槽号，
    // 有捕获=closure_env_new 环境记录），没有第二条通路。

    /// 「形参类型表 + 返回类型」→ function_ 类型；占位用 kInvalidTypeId 表示未定型。
    [[nodiscard]] auto make_function_type(const std::vector<TypeId>& params, TypeId ret) -> TypeId {
        std::vector<TypeId> sig = params;
        sig.push_back(ret);
        TypeRef fr{};
        fr.prim = Prim::function_;
        fr.args = ast_.add_type_args(std::move(sig));
        return ast_.add_type(fr);
    }

    /// 函数声明作为值时的类型（形参类型 + 返回类型）。
    auto function_decl_value_type(NodeId e, NodeId decl) -> TypeId {
        std::vector<TypeId> params{};
        for (auto p : param_nodes(decl)) params.push_back(ast_.node(p).b);
        const auto ft = make_function_type(params, ast_.node(decl).b);
        ast_.node(e).type = ft;
        return ft;
    }

    /// lambda 体里有没有**带值**的 `return expr;`（`return;` 不算）。用于 `-> _`：
    /// 没有值 return ⇒ 返回类型就是 void（否则"缺少返回值"检查会误报）。
    /// 不下降进嵌套的 lambda 声明（它们的 return 属于它们自己）。
    [[nodiscard]] auto has_value_return(NodeId id) const -> bool {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto k = ast_.node(c).kind;
            if (k == NodeKind::func_decl || k == NodeKind::type_decl) continue;
            if (k == NodeKind::return_stmt) {
                if (ast_.node(c).first_child != kNoNode) return true;
                continue;
            }
            if (has_value_return(c)) return true;
        }
        return false;
    }

    /// 单态化一个泛型 lambda：空类型形参注入 `argt[i]`，克隆声明后在**当前创建点
    /// 作用域**里内联分析（捕获解析走既有的 analyze_lambda_inline）。返回克隆声明。
    /// 已标注类型的形参照原样保留（实参只要求可隐式转换，调用点 lower 负责 coerce）；
    /// 「按期望函数类型定型」那条路上的一致性由 analyze_generic_lambda_value 逐位校验。
    auto instantiate_generic_lambda(NodeId templ, const std::vector<TypeId>& argt, NodeId at)
        -> NodeId {
        const auto params = param_nodes(templ);
        if (params.size() != argt.size()) {
            error_at(ErrCode::sema_arity_mismatch, at,
                     std::format("泛型 lambda 需要 {} 个形参，实际注入 {} 个类型",
                                 params.size(), argt.size()));
            return kNoNode;
        }
        std::unordered_map<NodeId, TypeId> pinject{};
        const SubstMap subst{};  // lambda 没有 `<T: type>`（parser 不接），类型全部靠注入
        for (std::size_t i = 0; i < params.size(); ++i) {
            const auto pt = ast_.node(params[i]).b;
            if (pt == kInvalidTypeId) {
                pinject.emplace(params[i], argt[i]);
            } else if (argt[i] != kInvalidTypeId && !assignable(pt, argt[i])) {
                // 已标注类型的形参保持原类型；调用点按既有规则做隐式提升
                //（`(x: i64, k: _)` 收 i32 字面量是合法的，lower 负责 coerce）。
                error_at(ErrCode::sema_type_mismatch, params[i],
                         std::format("泛型 lambda 的形参已标注为 {}，无法按 {} 单态化",
                                     tname(pt), tname(argt[i])));
                return kNoNode;
            }
        }
        const auto clone = clone_tree(templ, subst, pinject);
        ast_.add_child(ast_.root(), clone);
        if (result_.symbols.size() < ast_.node_count()) result_.symbols.resize(ast_.node_count());
        // `-> _` 且 lambda 体里**没有带值的 return**：返回类型就是 void。不先定型的话，
        // analyze_function 的"缺少返回值"检查会把 `-> _ = { print(...); }` 误判成缺值。
        if (ast_.node(clone).b == kInvalidTypeId && !has_value_return(clone)) {
            ast_.node(clone).b = t_void();
        }
        analyze_lambda_inline(clone);
        // `-> _` 且函数体没有返回值：就是 void。也覆盖"return 类型无法统一"的失败
        // 路径（诊断已经报过），保证后续不会拿哨兵 0 当类型继续算。
        if (ast_.node(clone).b == kInvalidTypeId) {
            ast_.node(clone).b = t_void();
            for (auto& fi : result_.funcs) {
                if (fi.decl == clone) fi.return_type = t_void();
            }
        }
        return clone;
    }

    /// 把一个泛型 lambda 的待定绑定按「形参类型表 argt」定型并回填。已经定型过则
    /// 直接返回原签名（一个绑定只有一种类型，不会再造第二份）。
    /// 回填三处：① decl 语句类型（lower 据此决定槽宽/闭包构建）；
    ///           ② 作用域绑定由调用方按名字回填；
    ///           ③ 初始化器 name 结点 ⇒ 指向单态化克隆（lower 在创建点生成函数值/闭包）。
    auto specialize_pending_lambda(NodeId decl_id, const std::vector<TypeId>& argt, NodeId at)
        -> TypeId {
        auto it = pending_lambdas_.find(decl_id);
        if (it == pending_lambdas_.end()) {
            error_at(ErrCode::sema_type_mismatch, at, "内部错误：泛型 lambda 待定信息丢失");
            return kInvalidTypeId;
        }
        if (it->second.sig != kInvalidTypeId) return it->second.sig;
        const auto templ = it->second.templ;
        // 捕获裁剪：只允许捕获**创建点**已经可见的那一份绑定（名字 + 槽号）。
        const auto visible = it->second.visible_slots;  // 拷贝：分析期间作用域会动
        auto saved_visible = std::move(capture_visible_);
        capture_visible_ = visible;
        const auto clone = instantiate_generic_lambda(templ, argt, at);
        capture_visible_ = std::move(saved_visible);
        if (clone == kNoNode) return kInvalidTypeId;
        std::vector<TypeId> cps{};
        for (auto pc : param_nodes(clone)) cps.push_back(ast_.node(pc).b);
        const auto sig = make_function_type(cps, ast_.node(clone).b);
        it = pending_lambdas_.find(decl_id);
        it->second.sig = sig;
        ast_.node(it->second.decl).b = sig;
        ast_.node(it->second.decl).type = sig;
        ast_.node(it->second.init).type = sig;
        result_.symbols[it->second.init] = Symbol{SymKind::func, clone};
        return sig;
    }

    /// 通过**绑定名**调用泛型 lambda 值（`f := :(x: _) -> _ = {...}; f(21)`）。
    /// 第一次调用按实参类型把绑定单态化；之后该绑定永久固定为这个签名。
    /// 换类型必须另写一个绑定（明确报错，不静默降级）。
    auto analyze_pending_lambda_call(NodeId e, const std::vector<NodeId>& cs,
                                     std::uint32_t callee_name) -> TypeId {
        const auto bind0 = lookup(callee_name);
        if (!bind0.has_value() || bind0->pending_lambda == kNoNode) {
            error_at(ErrCode::sema_type_mismatch, e, "内部错误：泛型 lambda 绑定丢失");
            return kInvalidTypeId;
        }
        const auto decl_id = bind0->pending_lambda;
        const auto it0 = pending_lambdas_.find(decl_id);
        if (it0 == pending_lambdas_.end()) {
            error_at(ErrCode::sema_type_mismatch, e, "内部错误：泛型 lambda 待定信息丢失");
            return kInvalidTypeId;
        }
        const auto params = param_nodes(it0->second.templ);
        const auto nargs = cs.size() - 1;
        if (nargs != params.size()) {
            error_at(ErrCode::sema_arity_mismatch, e,
                     std::format("泛型 lambda 需要 {} 个实参，实际 {}", params.size(), nargs));
            return kInvalidTypeId;
        }
        // 实参只分析一次（没有期望类型）：定型与检查共用这份类型。
        std::vector<TypeId> argt{};
        argt.reserve(nargs);
        for (std::size_t i = 0; i < nargs; ++i) {
            argt.push_back(analyze_expr(cs[i + 1], kInvalidTypeId));
        }
        const auto sig = specialize_pending_lambda(decl_id, argt, e);
        if (sig == kInvalidTypeId) return kInvalidTypeId;
        if (auto* mb = lookup_mut(callee_name); mb != nullptr) mb->type = sig;
        const auto sig_args = ast_.type_args_at(ast_.type(sig).args);
        for (std::size_t i = 0; i < nargs && i < sig_args.size(); ++i) {
            if (argt[i] == kInvalidTypeId) continue;
            if (!assignable(sig_args[i], argt[i])) {
                error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                         std::format("泛型 lambda 值 '{}' 已经按 {} 单态化，不能再接受 {} 类型的实参"
                                     "（v0.1 边界：一个绑定只能一种类型；不同类型请各写一个绑定）",
                                     ast_.name_text(callee_name), tname(sig), tname(argt[i])));
            }
        }
        // callee 结点显式回填：lower 的间接调用按 SymKind::local + function_ 类型降级。
        ast_.node(cs[0]).type = sig;
        result_.symbols[cs[0]] = Symbol{SymKind::local, bind0->slot};
        const auto ret = sig_args.empty() ? t_void() : sig_args.back();
        ast_.node(e).type = ret;
        return ast_.type(ret).prim == Prim::void_ ? kInvalidTypeId : ret;
    }

    /// 这个表达式是不是「当前函数里声明的泛型 lambda」的名字（还没有类型可控）。
    /// 重载决议阶段据此跳过预分析，把定型留给用**期望形参类型**的那一次检查。
    [[nodiscard]] auto is_generic_lambda_name(NodeId a) -> bool {
        if (current_func_index_ == kNoFuncIndex) return false;
        if (ast_.node(a).kind != NodeKind::name) return false;
        const auto lam = find_lambda_child(cur_func().decl, ast_.node(a).a);
        return lam != kNoNode && is_template_decl(lam);
    }

    /// 泛型 lambda 出现在**期望函数类型**的位置（显式标注的绑定、sort/for_each 的
    /// 比较器、函数值实参）：直接按期望签名单态化；创建点就是这里。
    auto analyze_generic_lambda_value(NodeId e, NodeId templ, TypeId expected) -> TypeId {
        if (expected == kInvalidTypeId || ast_.type(expected).prim != Prim::function_) {
            error_at(ErrCode::sema_type_mismatch, e,
                     "泛型 lambda 的类型需要调用点实参或期望的函数类型才能定型"
                     "（例如把它作为形参类型是 `(i64) -> i64` 的函数实参传入，"
                     "或先绑定成变量再在调用点直接调用）；"
                     "泛型 lambda 的函数值不能存进容器，也不能作宿主回调");
            return kInvalidTypeId;
        }
        const auto expected_sig = ast_.type_args_at(ast_.type(expected).args);
        const auto params = param_nodes(templ);
        if (expected_sig.size() != params.size() + 1) {
            error_at(ErrCode::sema_arity_mismatch, e,
                     std::format("期望的函数类型需要 {} 个形参，泛型 lambda 有 {} 个",
                                 expected_sig.empty() ? 0 : expected_sig.size() - 1,
                                 params.size()));
            return kInvalidTypeId;
        }
        std::vector<TypeId> argt(expected_sig.begin(), expected_sig.end() - 1);
        const auto clone = instantiate_generic_lambda(templ, argt, e);
        if (clone == kNoNode) return kInvalidTypeId;
        // 期望类型就是**调用签名**（call_indirect 逐位比对），所以克隆的形参类型必须
        // 与期望完全一致——不能用 assignable 的隐式提升（那会生成签名不符的模块）。
        std::vector<TypeId> cps{};
        for (auto pc : param_nodes(clone)) cps.push_back(ast_.node(pc).b);
        for (std::size_t i = 0; i < cps.size() && i + 1 < expected_sig.size(); ++i) {
            if (cps[i] != expected_sig[i]) {
                error_at(ErrCode::sema_type_mismatch, e,
                         std::format("泛型 lambda 的第 {} 个形参类型为 {}，与期望函数类型的 {} 不一致",
                                     i + 1, tname(cps[i]), tname(expected_sig[i])));
                return kInvalidTypeId;
            }
        }
        const auto got_ret = ast_.node(clone).b;
        if (got_ret != expected_sig.back()) {
            error_at(ErrCode::sema_type_mismatch, e,
                     std::format("泛型 lambda 的返回类型推导为 {}，与期望的 {} 不一致",
                                 tname(got_ret), tname(expected_sig.back())));
            return kInvalidTypeId;
        }
        const auto sig = make_function_type(cps, got_ret);
        result_.symbols[e] = Symbol{SymKind::func, clone};
        ast_.node(e).type = sig;
        return sig;
    }

    /// 实例化一个泛型类型（`Stack<i64>`）：克隆类型体 + 子类型替换 + 布局 + 排队分析方法。
    [[nodiscard]] auto instantiate_generic_type(const TypeRef& ref) -> std::uint32_t {
        const auto args = ast_.type_args_at(ref.args);
        std::string key{ast_.name_text(ref.pointee)};
        for (auto a : args) key += "#" + std::to_string(a);
        if (auto it = generic_inst_.find(key); it != generic_inst_.end()) return it->second;
        const auto git = generic_types_.find(ref.pointee);
        if (git == generic_types_.end()) return kNoType;
        // 选声明：优先「带 requires 且条件满足」的特化，否则用主模板（无 requires 的那个）。
        NodeId decl = kNoNode;
        NodeId fallback = kNoNode;
        for (const auto cand : git->second) {
            NodeId cond = kNoNode;
            for (auto c = ast_.node(cand).first_child; c != kNoNode;
                 c = ast_.node(c).next_sibling) {
                if (ast_.node(c).kind == NodeKind::requires_clause) {
                    cond = ast_.node(c).first_child;
                    break;
                }
            }
            if (cond == kNoNode) {
                if (fallback == kNoNode) fallback = cand;
                continue;
            }
            // 条件对「第一个类型实参」求值（cupel 的特化就按这一位匹配）。
            const bool pass = eval_concept(cond, args.empty() ? kInvalidTypeId : args.front());
            if (pass) {
                decl = cand;
                break;
            }
        }
        if (decl == kNoNode) decl = fallback;
        if (decl == kNoNode) {
            error_at(ErrCode::sema_type_mismatch, ast_.node(ast_.root()).first_child,
                     std::format("类型 '{}' 没有匹配的声明（特化条件都不满足）",
                                 ast_.name_text(ref.pointee)));
            return kNoType;
        }
        std::vector<std::uint32_t> tnames{};
        std::vector<std::uint32_t> tconcepts{};
        for (auto c = ast_.node(decl).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::type_param) {
                tnames.push_back(ast_.node(c).a);
                tconcepts.push_back(ast_.node(c).b);
            }
        }
        if (tnames.size() != args.size()) {
            error_at(ErrCode::sema_type_mismatch, decl,
                     "泛型类型的实参个数与类型参数表不一致");
            return kNoType;
        }
        SubstMap subst{};
        for (std::size_t i = 0; i < tnames.size(); ++i) {
            subst.emplace(tnames[i], SubstEntry{args[i], {}, false});
        }
        // 泛型类型同样在实例化点检查 `<T: C>` 约束（与泛型函数共用求值器）。
        for (std::size_t i = 0; i < tnames.size() && i < tconcepts.size(); ++i) {
            if (tconcepts[i] == 0 || args[i] == kInvalidTypeId) continue;
            const auto sat = eval_named_constraint(tconcepts[i], args[i]);
            if (!sat.has_value()) {
                error_at(ErrCode::sema_unknown_identifier, decl,
                         std::format("未定义的 concept 约束 '{}'",
                                     ast_.name_text(tconcepts[i])));
                return kNoType;
            }
            if (!*sat) {
                error_at(ErrCode::sema_concept_unsatisfied, decl,
                         std::format("类型 '{}' 不满足约束 '{}'", tname(args[i]),
                                     ast_.name_text(tconcepts[i])));
                return kNoType;
            }
        }
        const auto clone = clone_tree(decl, subst, {});
        std::string disp{ast_.name_text(ref.pointee)};
        disp += "<";
        for (std::size_t i = 0; i < args.size(); ++i) {
            if (i != 0) disp += ", ";
            disp += tname(args[i]);
        }
        disp += ">";
        const auto name_id = ast_.intern(disp);
        ast_.node(clone).a = name_id;
        ast_.add_child(ast_.root(), clone);
        if (result_.symbols.size() < ast_.node_count()) result_.symbols.resize(ast_.node_count());

        TypeInfo ti{};
        ti.decl = clone;
        ti.name = name_id;
        const auto idx = static_cast<std::uint32_t>(result_.types.size());
        result_.types.push_back(std::move(ti));
        type_by_decl_.emplace(clone, idx);
        types_by_name_.emplace(name_id, idx);
        generic_inst_.emplace(key, idx);
        layout_type(idx);
        for (auto m : ast_.children(clone)) {
            if (ast_.node(m).kind != NodeKind::func_decl) continue;
            func_owner_.emplace(m, idx);
            func_order_.push_back(m);
        }
        return idx;
    }

    /// 期望类型 expected 用于双向推导（字面量在不同上下文里取不同类型）。
    /// 多值返回（F22）的统一拦截层：`Prim::multi_` 的表达式只在
    /// 「解包 RHS / 多值 return 生产者」这一层合法，其它任何位置都是单值语境。
    auto analyze_expr(NodeId e, TypeId expected) -> TypeId {
        const auto t = analyze_expr_impl(e, expected);
        if (t != kInvalidTypeId && ast_.type(t).prim == Prim::multi_ && multi_sink_ == 0) {
            error_at(ErrCode::sema_type_mismatch, e,
                     "多值返回只能立即解包：`(a, b) := f(...)`，或写成 `return (a, b);`；"
                     "不能当单值表达式使用");
            return kInvalidTypeId;
        }
        return t;
    }

    /// 分析一个「整值多值结果」表达式（解包 RHS / 多值 return 的转发）。
    /// 目前只接受调用；其它形态没有多值表示，明确报错。
    auto analyze_multi_value(NodeId e) -> TypeId {
        if (e == kNoNode) return kInvalidTypeId;
        if (ast_.node(e).kind != NodeKind::call) {
            error_at(ErrCode::sema_type_mismatch, e, "多值结果只能来自函数调用");
            (void)analyze_expr(e, kInvalidTypeId);
            return kInvalidTypeId;
        }
        ++multi_sink_;
        const auto t = analyze_expr(e, kInvalidTypeId);
        --multi_sink_;
        return t;
    }

    auto analyze_expr_impl(NodeId e, TypeId expected) -> TypeId {
        if (e == kNoNode) return kInvalidTypeId;
        auto& n = ast_.node(e);
        switch (n.kind) {
            case NodeKind::chan_new: {
                // `chan<T>(cap)`（§6.3）：元素是 4/8 字节标量或 4 字节句柄（string/通道）。
                // 聚合元素仍需要逐元素构造/析构，随 §6.3 完整通道交付。
                const auto elem = n.b;
                const auto ep = ast_.type(elem);
                if (elem != kInvalidTypeId && !is_integer(ep) && ep.prim != Prim::bool_ &&
                    ep.prim != Prim::string_ && ep.prim != Prim::chan_) {
                    error_at(ErrCode::low_unsupported, e,
                             std::format("chan<T> 的元素类型必须是整数/bool/字符串句柄，实际 {}"
                                         "（聚合元素随 §6.3 完整通道交付）",
                                         tname(elem)));
                }
                auto cs = ast_.children(e);
                if (cs.empty()) {
                    error_at(ErrCode::sema_arity_mismatch, e,
                             "chan<T> 需要容量实参：chan<T>(cap)");
                } else {
                    const auto ct = analyze_expr(cs[0], t_i32());
                    if (ct != kInvalidTypeId && !is_integer(ast_.type(ct))) {
                        error_at(ErrCode::sema_type_mismatch, cs[0],
                                 std::format("通道容量必须是整数，实际 {}", tname(ct)));
                    }
                }
                return n.type;
            }
            case NodeKind::chan_send: {
                // `ch <- v`：发送。左侧必须是 chan<T>，右侧可赋给 T。
                auto cs = ast_.children(e);
                if (cs.size() != 2) return kInvalidTypeId;
                const auto ct = analyze_expr(cs[0], kInvalidTypeId);
                if (ct == kInvalidTypeId) {
                    (void)analyze_expr(cs[1], kInvalidTypeId);
                    return kInvalidTypeId;
                }
                if (ast_.type(ct).prim != Prim::chan_) {
                    // 右侧才是通道？那是"接收"的反向写法（草案的 `v <- ch`）。
                    // 落地口径只保留前缀接收，这里给一句明确的改写提示。
                    const auto rt = analyze_expr(cs[1], kInvalidTypeId);
                    if (rt != kInvalidTypeId && ast_.type(rt).prim == Prim::chan_) {
                        error_at(ErrCode::sema_type_mismatch, e,
                                 "接收请写成前缀形式：v := <-ch（`v <- ch` 不是接收）");
                    } else {
                        error_at(ErrCode::sema_type_mismatch, cs[0],
                                 std::format("`<-` 的左侧必须是 chan<T>，实际 {}", tname(ct)));
                    }
                    return kInvalidTypeId;
                }
                const auto elem = chan_elem_of(ct);
                const auto vt = analyze_expr(cs[1], elem);
                if (elem != kInvalidTypeId && vt != kInvalidTypeId &&
                    !assignable(elem, vt)) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("通道元素是 {}，发送的是 {}", tname(elem), tname(vt)));
                }
                n.type = t_void();
                return kInvalidTypeId;
            }
            case NodeKind::chan_recv: {
                // `<-ch`：接收，表达式值就是元素。
                auto cs = ast_.children(e);
                if (cs.empty()) return kInvalidTypeId;
                const auto ct = analyze_expr(cs[0], kInvalidTypeId);
                if (ct == kInvalidTypeId) return kInvalidTypeId;
                if (ast_.type(ct).prim != Prim::chan_) {
                    error_at(ErrCode::sema_type_mismatch, cs[0],
                             std::format("`<-` 的操作数必须是 chan<T>，实际 {}", tname(ct)));
                    return kInvalidTypeId;
                }
                n.type = chan_elem_of(ct);
                return n.type;
            }
            case NodeKind::brace_init: {
                // `T{ .f = v, ... }`（§2.1 指定初始化）：类型必须是已定义的用户类型，
                // 每个字段都必须存在，值必须可赋给字段类型。
                auto cs = ast_.children(e);
                if (cs.empty()) return kInvalidTypeId;
                const auto name = ast_.node(cs[0]).a;
                // `std::error{ .code = ..., .category = ..., .message = ... }`（§10）：
                // 它是内建句柄类型、没有 type_decl 可查，字段表在这里写死，与运行期布局
                // （lower 的 kError*Off）必须保持一致。三个字段都可省：
                // 省 code → 0，省 category → "user"（旧 message-only 形态），省 message → ""。
                if (ast_.name_text(name) == "std::error") {
                    bool seen_code = false;
                    bool seen_category = false;
                    bool seen_message = false;
                    for (std::size_t i = 1; i + 1 < cs.size(); i += 2) {
                        const auto fname = ast_.name_text(ast_.node(cs[i]).a);
                        TypeId want = kInvalidTypeId;
                        bool* seen = nullptr;
                        if (fname == "code") {
                            want = t_prim(Prim::int64);
                            seen = &seen_code;
                        } else if (fname == "category") {
                            want = t_prim(Prim::string_);
                            seen = &seen_category;
                        } else if (fname == "message") {
                            want = t_prim(Prim::string_);
                            seen = &seen_message;
                        } else {
                            error_at(ErrCode::sema_unknown_identifier, cs[i],
                                     std::format("'std::error' 没有成员 '{}'"
                                                 "（只有 code / category / message）",
                                                 fname));
                            continue;
                        }
                        if (*seen) {
                            error_at(ErrCode::sema_duplicate_symbol, cs[i],
                                     std::format("'std::error' 的成员 '{}' 重复初始化", fname));
                        }
                        *seen = true;
                        const auto vt = analyze_expr(cs[i + 1], want);
                        if (vt != kInvalidTypeId && !assignable(want, vt)) {
                            error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                                     std::format("'std::error' 的成员 '{}' 声明为 {}，初始化器是 {}",
                                                 fname, tname(want), tname(vt)));
                        }
                    }
                    const auto tid = t_prim(Prim::error_);
                    n.type = tid;
                    return tid;
                }
                const auto it = types_by_name_.find(name);
                if (it == types_by_name_.end()) {
                    error_at(ErrCode::sema_unknown_identifier, cs[0],
                             std::format("未知类型 '{}'", ast_.name_text(name)));
                    return kInvalidTypeId;
                }
                // `Color{...}`：枚举没有字段，也不做聚合初始化（取成员写 `Color::red`）。
                if (result_.types[it->second].is_enum) {
                    error_at(ErrCode::sema_type_mismatch, cs[0],
                             std::format("枚举 '{}' 不能做花括号初始化：取成员写 `{}::成员名`，"
                                         "整数转枚举写 `n as {}`",
                                         ast_.name_text(name), ast_.name_text(name),
                                         ast_.name_text(name)));
                    const auto eid = t_user(it->second);
                    n.type = eid;
                    return eid;
                }
                const auto ti = it->second;
                for (std::size_t i = 1; i + 1 < cs.size(); i += 2) {
                    const auto fname = ast_.node(cs[i]).a;
                    const MemberLayout* found = nullptr;
                    for (const auto& m : result_.types[ti].members) {
                        if (m.name == fname) {
                            found = &m;
                            break;
                        }
                    }
                    if (found == nullptr) {
                        error_at(ErrCode::sema_unknown_identifier, cs[i],
                                 std::format("类型 '{}' 没有成员 '{}'", ast_.name_text(name),
                                             ast_.name_text(fname)));
                        continue;
                    }
                    const auto vt = analyze_expr(cs[i + 1], found->type);
                    if (vt != kInvalidTypeId && !assignable(found->type, vt)) {
                        error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                                 std::format("成员 '{}' 声明为 {}，初始化器是 {}",
                                             ast_.name_text(fname), tname(found->type), tname(vt)));
                    }
                }
                const auto tid = t_user(ti);
                n.type = tid;
                return tid;
            }
            case NodeKind::is_expr: {
                auto cs = ast_.children(e);
                if (cs.empty()) return kInvalidTypeId;
                const auto from = analyze_expr(cs[0], kInvalidTypeId);
                const auto to = n.b;
                if (from == kInvalidTypeId || to == kInvalidTypeId) return kInvalidTypeId;
                const bool yes = from == to || derives_from(from, to);
                n.a = yes ? 1u : 0u;
                n.type = t_bool();
                return n.type;
            }
            case NodeKind::as_expr: {
                // `x as T`（§2.4）：v0.1 允许「标量↔标量」与「string → 整数」两种组合。
                // 后者是唯一会失败的转换，失败即运行时错误（§23.5 的四通道之外，
                // 因为 as 不产生 expected，也不进入异常表）。
                auto cs = ast_.children(e);
                if (cs.empty()) return kInvalidTypeId;
                const auto from = analyze_expr(cs[0], kInvalidTypeId);
                const auto to = n.b;
                if (from == kInvalidTypeId) return kInvalidTypeId;
                // 枚举（§2.2）：唯一被允许的显式转换是「整数 ↔ 枚举」与「同枚举恒等」。
                // 跨枚举即使写 `as` 也拒绝——两个枚举的成员集互不相干，静默按整数转
                // 等于允许 `Size::big` 变成 `Color::blue`，这正是要防的那类 bug。
                const bool to_enum = ast_.type(to).prim == Prim::enum_;
                const bool from_enum = ast_.type(from).prim == Prim::enum_;
                if (to_enum || from_enum) {
                    if (from == to) {
                        n.type = to;
                        return to;
                    }
                    const bool from_int = is_integer(ast_.type(from));
                    const bool to_int = is_integer(ast_.type(to));
                    if ((to_enum && from_int) || (from_enum && to_int)) {
                        n.type = to;
                        return to;
                    }
                    error_at(ErrCode::sema_type_mismatch, e,
                             (to_enum && from_enum)
                                 ? std::format("禁止跨枚举转换（{} → {}）：枚举只能与整数显式互转",
                                               tname(from), tname(to))
                                 : std::format("不支持从 {} 到 {} 的 as 转换（枚举只能与整数互转）",
                                               tname(from), tname(to)));
                    return kInvalidTypeId;
                }
                if (!is_scalar(to)) {
                    error_at(ErrCode::sema_type_mismatch, e,
                             std::format("as 的目标类型必须是标量，实际是 {}", tname(to)));
                    return kInvalidTypeId;
                }
                const bool scalar_from = is_scalar(from);
                const bool str_to_int =
                    ast_.type(from).prim == Prim::string_ &&
                    (ast_.type(to).prim == Prim::int64 || ast_.type(to).prim == Prim::int32);
                if (!scalar_from && !str_to_int) {
                    error_at(ErrCode::sema_type_mismatch, e,
                             std::format("不支持从 {} 到 {} 的 as 转换", tname(from), tname(to)));
                    return kInvalidTypeId;
                }
                n.type = to;
                return to;
            }
            case NodeKind::default_init: {
                // `std::vector<T>()` 自带类型（泛型默认构造）；裸 `()` 取上下文要求的类型。
                // 用户泛型类型 `Stack<i64>()`：实例化后把节点类型收敛成具体类型。
                if (n.type != kInvalidTypeId && ast_.type(n.type).prim == Prim::user &&
                    ast_.type(n.type).args != 0) {
                    if (const auto idx = instantiate_generic_type(ast_.type(n.type));
                        idx != kNoType) {
                        n.type = t_user(idx);
                        return n.type;
                    }
                    return kInvalidTypeId;
                }
                if (n.type != kInvalidTypeId && ast_.type(n.type).prim != Prim::invalid) {
                    return n.type;
                }
                if (expected == kInvalidTypeId) {
                    error_at(ErrCode::sema_type_mismatch, e,
                             "`()` 默认构造缺少目标类型（写 `x: T = ()` 或标注返回类型）");
                }
                n.type = expected;
                return expected;
            }
            case NodeKind::format_spec: {
                // 插值里的格式说明符 `(x:.2f)$`：值本身照常分析，说明符只做语法校验。
                // v0.1 只认 `:.<N>f`（定点浮点）—— 别的写法明确拒绝，不静默忽略。
                auto cs = ast_.children(e);
                const auto t = cs.empty() ? kInvalidTypeId : analyze_expr(cs[0], expected);
                const auto spec = ast_.string_at(n.a);
                const bool ok = spec.size() >= 4 && spec[0] == ':' && spec[1] == '.' &&
                                spec.back() == 'f';
                if (!ok) {
                    error_at(ErrCode::low_unsupported, e,
                             std::format("不支持的格式说明符 '{}'（v0.1 只有 :.Nf）", spec));
                }
                n.type = t;
                return t;
            }
            case NodeKind::int_lit: {
                const auto v = ast_.int_at(n.a);
                TypeId t = t_i32();
                if (v > std::numeric_limits<std::int32_t>::max() ||
                    v < std::numeric_limits<std::int32_t>::min()) {
                    t = t_prim(Prim::int64);
                }
                if (expected != kInvalidTypeId && is_numeric(ast_.type(expected))) {
                    const auto pe = ast_.type(expected).prim;
                    if (pe == Prim::float32 || pe == Prim::float64 || pe == Prim::int64 ||
                        pe == Prim::uint64) {
                        t = expected;
                    }
                }
                n.type = t;
                return t;
            }
            case NodeKind::float_lit: {
                n.type = t_prim(Prim::float64);
                if (expected != kInvalidTypeId && ast_.type(expected).prim == Prim::float32) {
                    n.type = expected;
                }
                return n.type;
            }
            case NodeKind::bool_lit:
                n.type = t_bool();
                return n.type;
            case NodeKind::string_lit:
                n.type = t_prim(Prim::string_);
                return n.type;
            case NodeKind::interp_string: {
                // 插值串的类型是 string；子节点交替是"字面块 | 表达式"，
                // 表达式子节点各自独立求类型（不需要上下文期望类型）。
                for (auto c = ast_.node(e).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                    if (ast_.node(c).kind == NodeKind::string_lit) continue;
                    const auto t = analyze_expr(c, kInvalidTypeId);
                    if (t != kInvalidTypeId && ast_.type(t).prim == Prim::void_) {
                        error_at(ErrCode::sema_void_misuse, c,
                                 "字符串插值里不能是 void 表达式");
                    }
                }
                n.type = t_prim(Prim::string_);
                return n.type;
            }
            case NodeKind::name: {
                const auto name = n.a;
                // `std::memory_order::relaxed` 等（§6.2）：v0.3 的执行体是单线程确定性调度，
                // 内存序参数被接受并原样忽略（语义登记在 docs/deviations.md）。值是 i32 常量。
                if (ast_.name_text(name).starts_with("std::memory_order::")) {
                    n.type = t_i32();
                    return n.type;
                }
                // 枚举成员 `Color::red`（§2.2）：编译期常量，值是声明顺序（i32 立即数）。
                // 只在 `::` 左边确实是一个**枚举类型**时接管；否则（`mod::f` / `ns::g` /
                // 宿主常量 `mod::Color::Red`）继续走后面的普通查找。
                if (const auto em = lookup_enum_member(name); em.prefix_is_enum) {
                    if (!em.found) {
                        const auto ei = enum_index_by_name(em.enum_name);
                        error_at(ErrCode::sema_unknown_identifier, e,
                                 std::format("枚举 '{}' 没有成员 '{}'（可用：{}）",
                                             ast_.name_text(em.enum_name),
                                             ast_.name_text(name).substr(
                                                 ast_.name_text(name).rfind("::") + 2),
                                             enum_member_list(ei)));
                        return kInvalidTypeId;
                    }
                    result_.symbols[e] =
                        Symbol{SymKind::enum_const, static_cast<std::uint32_t>(em.value), true};
                    n.type = t_enum(em.enum_name);
                    return n.type;
                }
                if (auto b = lookup(name)) {
                    // §2.9 泛型 lambda 绑定出现在**期望函数类型**的位置（函数实参等）：
                    // 按期望签名单态化，创建点的捕获可见性用登记时的快照裁剪。
                    if (b->pending_lambda != kNoNode && b->kind == SymKind::local &&
                        expected != kInvalidTypeId &&
                        ast_.type(expected).prim == Prim::function_) {
                        const auto decl_id = b->pending_lambda;
                        const auto pit = pending_lambdas_.find(decl_id);
                        if (pit != pending_lambdas_.end()) {
                            const auto esig = ast_.type_args_at(ast_.type(expected).args);
                            if (esig.size() != param_nodes(pit->second.templ).size() + 1) {
                                error_at(ErrCode::sema_arity_mismatch, e,
                                         std::format("期望的函数类型需要 {} 个形参，泛型 lambda 有 {} 个",
                                                     esig.empty() ? 0 : esig.size() - 1,
                                                     param_nodes(pit->second.templ).size()));
                            } else {
                                const std::vector<TypeId> argt(esig.begin(), esig.end() - 1);
                                const auto sig = specialize_pending_lambda(decl_id, argt, e);
                                if (sig != kInvalidTypeId && sig != expected) {
                                    error_at(ErrCode::sema_type_mismatch, e,
                                             std::format("泛型 lambda 的单态化类型是 {}，与期望的 {} 不一致",
                                                         tname(sig), tname(expected)));
                                }
                                if (sig != kInvalidTypeId) {
                                    if (auto* mb = lookup_mut(name); mb != nullptr) {
                                        mb->type = sig;
                                    }
                                    result_.symbols[e] = Symbol{SymKind::local, b->slot};
                                    ast_.node(e).type = sig;
                                    return sig;
                                }
                            }
                        }
                    }
                    // kind 通常是 local；闭包捕获在 lambda 自己的作用域里也登记成
                    // SlotBinding（kind = capture，slot = 环境字节偏移），必须原样传递。
                    result_.symbols[e] = Symbol{b->kind, b->slot};
                    n.type = b->type;
                    return n.type;
                }
                // §2.9 闭包捕获：lambda 体里查不到的名字，回落到**创建点**的外层作用域。
                // 命中即登记一条捕获（值语义：创建时把值拷进环境记录），并在 lambda 的
                // 作用域里绑定成 capture（index = 环境内字节偏移）。祖父层的变量会先
                // 在中间各层补上捕获（见 resolve_capture）。
                if (capture_outer_ != kNoOuter) {
                    // 外层 `static` 局部：同一个模块级全局，不是值快照捕获。
                    SlotBinding g{};
                    if (find_outer_static(name, g)) {
                        scopes_.back().names.emplace(name, g);
                        result_.symbols[e] = Symbol{SymKind::global, g.slot, g.is_const};
                        n.type = g.type;
                        return n.type;
                    }
                    SlotBinding src{};
                    if (resolve_capture(name, e, src)) {
                        auto& info = cur_func();
                        const auto off = add_capture(info, name, src);
                        scopes_.back().names.emplace(
                            name, SlotBinding{off, src.type, false, src.is_const,
                                              SymKind::capture});
                        result_.symbols[e] = Symbol{SymKind::capture, off};
                        n.type = src.type;
                        return n.type;
                    }
                }
                if (globals_by_name_.contains(name)) {
                    const auto gi = globals_by_name_.at(name);
                    result_.symbols[e] = Symbol{SymKind::global, gi};
                    n.type = result_.globals[gi].type;
                    return n.type;
                }
                // 成员函数里的裸名字：先成员，再方法（cpp2 的隐式 this，§2.1）
                if (current_type_ != kNoType) {
                    if (const auto* m = find_member(current_type_, name)) {
                        result_.symbols[e] = Symbol{
                            SymKind::member,
                            static_cast<std::uint32_t>(m - result_.types[current_type_].members.data())};
                        n.type = m->type;
                        return n.type;
                    }
                    if (auto md = find_any_method(current_type_, name); md != kNoNode) {
                        result_.symbols[e] = Symbol{SymKind::method, md};
                        n.type = kInvalidTypeId;
                        return kInvalidTypeId;
                    }
                }
                // §2.9 lambda 引用：先看**当前函数自己的** `_lambda_N` 子声明。
                // 模板（含泛型函数）实例化会克隆整棵函数子树，克隆体里的 lambda 与
                // 模板里的原始声明同名但类型不同（T 已替换），全局名字表只能拿到原始
                // 那一份，所以必须按「当前函数」解析。
                if (current_func_index_ != kNoFuncIndex) {
                    if (const auto lam = find_lambda_child(cur_func().decl, name);
                        lam != kNoNode) {
                        if (is_template_decl(lam)) {
                            // 泛型 lambda：只能用期望的函数类型（或调用点实参）定型。
                            return analyze_generic_lambda_value(e, lam, expected);
                        }
                        result_.symbols[e] = Symbol{SymKind::func, lam};
                        // §2.9：lambda 在**创建点**内联分析（捕获需要外层作用域）。
                        analyze_lambda_inline(lam);
                        // 其余与下面的函数名作值完全同一条通路。
                        if (expected != kInvalidTypeId &&
                            ast_.type(expected).prim == Prim::function_) {
                            n.type = expected;
                            return expected;
                        }
                        if (expected == kInvalidTypeId) return function_decl_value_type(e, lam);
                        n.type = kInvalidTypeId;
                        return kInvalidTypeId;
                    }
                }
                if (auto f = functions_.find(name); f != functions_.end()) {
                    // 函数名作为值：v0.1 允许直接调用与作为比较器传给 sort；
                    // symbol.index 带上 decl，调用点/比较器各自解读
                    if (f->second.size() > 1) {
                        error_at(ErrCode::sema_type_mismatch, e,
                                 std::format("重载函数 '{}' 作为值使用时无法确定签名",
                                             ast_.name_text(name)));
                    }
                    const auto decl = f->second.front();
                    result_.symbols[e] = Symbol{SymKind::func, decl};
                    // §2.9：lambda 在**创建点**内联分析（捕获需要外层作用域）。
                    if (is_lambda_decl(decl)) {
                        analyze_lambda_inline(decl);
                    }
                    // F22 标量 inout：写回需要调用方的局部变量。函数值经
                    // `call_indirect` 调用时没有这个约定（签名也表达不出 pass 模式），
                    // 明确拒绝；否则调用点会错误地按单返回值约定发射。
                    if (has_scalar_inout_params(f->second.front())) {
                        error_at(ErrCode::low_unsupported, e,
                                 std::format("带标量 inout 参数的函数 '{}' 不能作为函数值使用"
                                             "（间接调用无法把值写回实参变量）",
                                             ast_.name_text(name)));
                    }
                    // 期望类型是函数类型时，函数名就是一个**函数值**（funcref 槽号）：
                    // 类型直接取期望的签名（arity/类型匹配留待 assignable 检查）。
                    if (expected != kInvalidTypeId &&
                        ast_.type(expected).prim == Prim::function_) {
                        n.type = expected;
                        return expected;
                    }
                    // 没有期望类型（如 `f := dbl;`）：按声明本身构造函数类型，
                    // 这样函数值可以存进变量、再间接调用。
                    if (expected == kInvalidTypeId) return function_decl_value_type(e, decl);
                    n.type = kInvalidTypeId;
                    return kInvalidTypeId;
                }
                if (auto bi = builtin_of(ast_.name_text(name))) {
                    result_.symbols[e] = Symbol{SymKind::builtin,
                                                static_cast<std::uint32_t>(*bi)};
                    n.type = kInvalidTypeId;
                    return kInvalidTypeId;
                }
                // 宿主注册的常量 / 函数（§9）：`import cpp.mod;` 之后的 `mod::NAME`
                if (host_ != nullptr) {
                    const auto text = ast_.name_text(name);
                    const auto cands = host_candidates(text);
                    const abi::HostSymbol* constant = nullptr;
                    for (const auto* c : cands) {
                        if (c->is_constant) {
                            constant = c;
                            break;
                        }
                    }
                    if (constant != nullptr) {
                        result_.symbols[e] = Symbol{SymKind::host, host_index(*constant, text)};
                        n.type = single_host_result(*constant);
                        return n.type;
                    }
                    if (!cands.empty()) {
                        error_at(ErrCode::sema_call_non_function, e,
                                 std::format("'{}' 是宿主函数，只能调用", text));
                        return kInvalidTypeId;
                    }
                }
                error_at(ErrCode::sema_unknown_identifier, e,
                         std::format("未声明的标识符 '{}'", ast_.name_text(name)));
                return kInvalidTypeId;
            }
            case NodeKind::unary: {
                NodeId operand = n.first_child;
                const auto t = analyze_expr(operand, expected);
                const auto ti = ast_.type(t);
                switch (n.op) {
                    case Op::neg:
                        if (!is_numeric(ti)) {
                            error_at(ErrCode::sema_type_mismatch, e, "一元 '-' 需要数值操作数");
                        }
                        n.type = t;
                        break;
                    case Op::logical_not:
                        if (ti.prim != Prim::bool_) {
                            error_at(ErrCode::sema_type_mismatch, e, "一元 '!' 需要 bool 操作数");
                        }
                        n.type = t_bool();
                        break;
                    case Op::bit_not:
                        if (!is_integer(ti)) {
                            error_at(ErrCode::sema_type_mismatch, e, "一元 '~' 需要整数操作数");
                        }
                        n.type = t;
                        break;
                    default: n.type = t; break;
                }
                return n.type;
            }
            case NodeKind::binary: {
                NodeId l = n.first_child;
                NodeId r = ast_.node(l).next_sibling;
                const auto lt = analyze_expr(l, expected);
                const auto rt = analyze_expr(r, lt);
                const auto tl = ast_.type(lt);
                const auto tr = ast_.type(rt);
                // 用户类型的运算符重载（§2.6）：运算符就是名为 `operator@` 的普通成员函数，
                // 命中即用、编译期定案。<=>/== 允许"只声明不定义"（memberwise 生成），
                // 那种形态不在这里改写，落到下面的内建比较路径。
                if (tl.prim == Prim::user) {
                    const auto tidx = type_index_of(lt);
                    if (tidx != kNoType) {
                        const auto oname = ast_.intern(std::string{"operator"} + std::string{op_text(n.op)});
                        auto md = find_method(tidx, oname, 1, true);
                        if (md != kNoNode && (ast_.node(md).flags & kFlagNoBody) == 0) {
                            auto params = param_nodes(md);
                            if (!params.empty() &&
                                (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                                params.erase(params.begin());
                            }
                            if (params.size() == 1 && assignable(ast_.node(params[0]).b, rt)) {
                                n.b = md;
                                n.flags |= kFlagOperatorCall;
                                n.type = ast_.node(md).b;
                                return n.type;
                            }
                        }
                    }
                }
                switch (n.op) {
                    case Op::add:
                    case Op::sub:
                    case Op::mul:
                    case Op::div:
                    case Op::mod: {
                        // 字符串拼接：`"a" + s`（host 侧 str_concat 分配新串）
                        if (n.op == Op::add && tl.prim == Prim::string_ &&
                            tr.prim == Prim::string_) {
                            n.type = t_prim(Prim::string_);
                            break;
                        }
                        if (!is_numeric(tl) || !is_numeric(tr)) {
                            error_at(ErrCode::sema_type_mismatch, e,
                                     std::format("运算符 '{}' 需要数值操作数（实际 {} 与 {}）",
                                                 op_text(n.op), tname(lt), tname(rt)));
                            n.type = t_i32();
                            break;
                        }
                        if (n.op == Op::mod && (is_float(tl) || is_float(tr))) {
                            error_at(ErrCode::sema_type_mismatch, e, "'%' 不支持浮点操作数");
                        }
                        n.type = unify_numeric(lt, rt);
                        break;
                    }
                    case Op::shl:
                    case Op::shr:
                    case Op::bit_and:
                    case Op::bit_or:
                    case Op::bit_xor: {
                        if (!is_integer(tl) || !is_integer(tr)) {
                            error_at(ErrCode::sema_type_mismatch, e, "位运算需要整数操作数");
                        }
                        n.type = unify_numeric(lt, rt);
                        break;
                    }
                    case Op::eq:
                    case Op::ne:
                    case Op::lt:
                    case Op::le:
                    case Op::gt:
                    case Op::ge: {
                        // 枚举（§2.2）：只允许**同一枚举**的 ==/!=。顺序比较（< <= > >=）
                        // 依赖"成员声明顺序即大小"这一约定，语义上容易与显式值冲突，
                        // 本轮明确拒绝；跨枚举 / 枚举与整数也不放行（要比较先 `as int`）。
                        if (tl.prim == Prim::enum_ || tr.prim == Prim::enum_) {
                            const bool same = lt == rt;
                            if (same && (n.op == Op::eq || n.op == Op::ne)) {
                                n.type = t_bool();
                                break;
                            }
                            if (same) {
                                error_at(ErrCode::sema_type_mismatch, e,
                                         std::format("枚举 '{}' 只支持 ==/!= 比较", tname(lt)));
                            } else if (tl.prim == Prim::enum_ && tr.prim == Prim::enum_) {
                                error_at(ErrCode::sema_type_mismatch, e,
                                         std::format("跨枚举不可比较：'{}' 与 '{}'"
                                                     "（先各自 `as int` 再比）",
                                                     tname(lt), tname(rt)));
                            } else {
                                // 只有一侧是枚举：枚举与整数之间没有隐式等价
                                const auto en = tl.prim == Prim::enum_ ? lt : rt;
                                const auto ot = tl.prim == Prim::enum_ ? rt : lt;
                                error_at(ErrCode::sema_type_mismatch, e,
                                         std::format("枚举 '{}' 不能与 {} 直接比较"
                                                     "（先 `as int`，或把整数 `as {}`）",
                                                     tname(en), tname(ot), tname(en)));
                            }
                            n.type = t_bool();
                            break;
                        }
                        // 字符串只支持相等性比较（顺序比较需要 locale 语义，v0.1 不做）
                        if (tl.prim == Prim::string_ && tr.prim == Prim::string_) {
                            // 顺序比较按字节字典序（运行期 str_cmp），相等性同一条路径
                            n.type = t_bool();
                            break;
                        }
                        // 同型用户类型：@value 生成的 <=>（成员字典序，§2.1）
                        if (tl.prim == Prim::user && tr.prim == Prim::user && lt == rt) {
                            n.type = t_bool();
                            break;
                        }
                        // bool 只支持相等性比较（`b == false` 这类写法必须能过）
                        if (tl.prim == Prim::bool_ && tr.prim == Prim::bool_) {
                            if (n.op != Op::eq && n.op != Op::ne) {
                                error_at(ErrCode::sema_type_mismatch, e,
                                         "bool 只支持 ==/!= 比较");
                            }
                            n.type = t_bool();
                            break;
                        }
                        if (!is_numeric(tl) || !is_numeric(tr)) {
                            error_at(ErrCode::sema_type_mismatch, e, "比较运算需要数值操作数");
                        }
                        n.type = t_bool();
                        break;
                    }
                    case Op::logical_and:
                    case Op::logical_or: {
                        if (tl.prim != Prim::bool_ || tr.prim != Prim::bool_) {
                            error_at(ErrCode::sema_type_mismatch, e, "逻辑运算需要 bool 操作数");
                        }
                        n.type = t_bool();
                        break;
                    }
                    default:
                        error_at(ErrCode::sema_type_mismatch, e, "未知二元运算符");
                        n.type = t_i32();
                        break;
                }
                return n.type;
            }
            case NodeKind::assign: {
                NodeId l = n.first_child;
                NodeId r = ast_.node(l).next_sibling;
                auto& ln = ast_.node(l);
                if (ln.kind != NodeKind::name && ln.kind != NodeKind::deref &&
                    ln.kind != NodeKind::member && ln.kind != NodeKind::index) {
                    error_at(ErrCode::syn_bad_assignment_target, l, "赋值左侧必须是变量");
                    return kInvalidTypeId;
                }
                if (ln.kind == NodeKind::name) {
                    const auto b = lookup(ln.a);
                    if (b && b->is_const) {
                        error_at(ErrCode::syn_bad_assignment_target, l,
                                 std::format("'{}' 是常量（v0.20 `T'` 声明），不能赋值",
                                             ast_.name_text(ln.a)));
                        return kInvalidTypeId;
                    }
                    // 模块级常量（对象别名 `name : T == v`）同样不可赋值
                    if (auto g = globals_by_name_.find(ln.a); g != globals_by_name_.end() &&
                                                              result_.globals[g->second].is_const) {
                        error_at(ErrCode::syn_bad_assignment_target, l,
                                 std::format("'{}' 是模块级常量（对象别名 `==`），不能赋值",
                                             ast_.name_text(ln.a)));
                        return kInvalidTypeId;
                    }
                }
                // 宿主对象字段写：`p.x = 6.0` → 宿主侧 setter（§9.3）
                if (ln.kind == NodeKind::member) {
                    const auto recv = analyze_expr(ln.first_child, kInvalidTypeId);
                    if (ast_.type(recv).prim == Prim::host_object_) {
                        const auto cls = std::string{ast_.name_text(ast_.type(recv).pointee)};
                        const auto fname = std::string{ast_.name_text(ln.a)};
                        const auto qual = cls + "." + fname + ".set";
                        const auto* hs = host_ != nullptr ? host_->find(qual) : nullptr;
                        if (hs == nullptr) {
                            error_at(ErrCode::sema_unknown_identifier, l,
                                     std::format("宿主类型 '{}' 没有可写字段 '{}'", cls, fname));
                            return kInvalidTypeId;
                        }
                        const auto want = hs->params.size() >= 2
                                              ? scalar_type(hs->params[1])
                                              : kInvalidTypeId;
                        const auto rt = analyze_expr(r, want);
                        if (want != kInvalidTypeId && rt != kInvalidTypeId &&
                            !assignable(want, rt)) {
                            error_at(ErrCode::sema_type_mismatch, e,
                                     std::format("字段 '{}' 应为 {}，实际 {}", qual, tname(want),
                                                 tname(rt)));
                        }
                        result_.symbols[l] = Symbol{SymKind::host, host_index(*hs, qual)};
                        n.type = want;
                        return n.type;
                    }
                }
                const auto lt = analyze_expr(l, kInvalidTypeId);
                // 枚举成员（`Color::red = ...`）是编译期常量，不能赋值。
                if (ln.kind == NodeKind::name &&
                    result_.symbols[l].kind == SymKind::enum_const) {
                    error_at(ErrCode::syn_bad_assignment_target, l,
                             std::format("'{}' 是枚举成员常量，不能赋值",
                                         ast_.name_text(ln.a)));
                    return kInvalidTypeId;
                }
                // §2.9：捕获是创建时刻的**只读快照**（v0.1 值语义）。允许写副本只会让
                // 程序看起来"改了外层变量"而实际没有，这里明确拒绝。
                if (ast_.node(l).kind == NodeKind::name &&
                    result_.symbols[l].kind == SymKind::capture) {
                    error_at(ErrCode::sema_closure_capture_write, l,
                             std::format("'{}' 是闭包捕获的只读快照：v0.1 在创建闭包时按值"
                                         "拷贝，不能写回外层变量",
                                         ast_.name_text(ast_.node(l).a)));
                    return kInvalidTypeId;
                }
                const auto rt = analyze_expr(r, lt);
                if (ln.kind == NodeKind::name && lt == kInvalidTypeId) {
                    return kInvalidTypeId;
                }
                if (!assignable(lt, rt)) {
                    error_at(ErrCode::sema_type_mismatch, e,
                             std::format("赋值类型不符：左 {} 右 {}", tname(lt), tname(rt)));
                }
                if (n.op != Op::assign) {
                    if (ast_.type(lt).prim == Prim::user) {
                        // `a += b` → 成员 `operator+=`（§2.6），与二元重载同一套查找。
                        const auto tidx = type_index_of(lt);
                        auto md = tidx != kNoType
                                      ? find_method(tidx, ast_.intern(std::string{"operator"} +
                                                                      std::string{op_text(n.op)}),
                                                    1, true)
                                      : kNoNode;
                        auto params = md != kNoNode ? param_nodes(md) : std::vector<NodeId>{};
                        if (!params.empty() &&
                            (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                            params.erase(params.begin());
                        }
                        if (md != kNoNode && params.size() == 1 &&
                            assignable(ast_.node(params[0]).b, rt)) {
                            n.b = md;
                            n.flags |= kFlagOperatorCall;
                            n.type = lt;
                            return lt;
                        }
                        error_at(ErrCode::sema_type_mismatch, e,
                                 std::format("类型 '{}' 没有可用的 operator{}",
                                             tname(t_user(tidx)), op_text(n.op)));
                        n.type = lt;
                        return lt;
                    }
                    if (!is_numeric(ast_.type(lt))) {
                        error_at(ErrCode::sema_type_mismatch, e, "复合赋值需要数值目标");
                    }
                }
                n.type = lt;
                return lt;
            }
            case NodeKind::call: {
                auto cs = ast_.children(e);
                if (cs.empty()) return kInvalidTypeId;
                // `f(x)`：callee 是函数类型的局部变量 → 间接调用（lower 走 call_indirect）。
                // 只对**局部变量**走这条路：类型名/函数名/模板名的构造与调用不能先 analyze_expr，
                // 否则类型名会被当成「未声明的标识符」报错（构造调用因此回归）。
                if (ast_.node(cs[0]).kind == NodeKind::name &&
                    (lookup(ast_.node(cs[0]).a).has_value() ||
                     peek_outer(ast_.node(cs[0]).a))) {
                    // §2.9 泛型 lambda 值：第一次调用点按实参单态化（回填绑定类型）。
                    if (const auto pv = lookup(ast_.node(cs[0]).a);
                        pv.has_value() && pv->pending_lambda != kNoNode) {
                        return analyze_pending_lambda_call(e, cs, ast_.node(cs[0]).a);
                    }
                    (void)analyze_expr(cs[0], kInvalidTypeId);
                    const auto callee_kind = result_.symbols[cs[0]].kind;
                    // 局部变量或闭包捕获的函数值都走间接调用（lower 走 call_indirect）。
                    if ((callee_kind == SymKind::local || callee_kind == SymKind::capture) &&
                        ast_.type(ast_.node(cs[0]).type).prim == Prim::function_) {
                        const auto ft = ast_.type(ast_.node(cs[0]).type);
                        const auto sig = ast_.type_args_at(ft.args);
                        // 占位函数类型（仍含 kInvalidTypeId）说明这是一个**还没单态化**的
                        // 泛型 lambda 值被当作值转手（赋给别名 / 被捕获 / 进容器）：
                        // 拿哨兵 0 去 call_indirect 会静默生成错签名，必须明确拒绝。
                        if (std::ranges::find(sig, kInvalidTypeId) != sig.end()) {
                            error_at(ErrCode::sema_type_mismatch, cs[0],
                                     "泛型 lambda 的函数值只能直接调用：它还没有具体签名"
                                     "（不能先赋给另一个变量、被捕获或存进容器后再调用）");
                            return kInvalidTypeId;
                        }
                        const auto nargs = cs.size() - 1;
                        if (sig.empty() || nargs + 1 != sig.size()) {
                            error_at(ErrCode::sema_arity_mismatch, e,
                                     std::format("函数值需要 {} 个实参，实际 {}",
                                                 sig.empty() ? 0 : sig.size() - 1, nargs));
                            return kInvalidTypeId;
                        }
                        for (std::size_t i = 0; i < nargs; ++i) {
                            const auto got = analyze_expr(cs[i + 1], sig[i]);
                            if (got != kInvalidTypeId && !assignable(sig[i], got)) {
                                error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                                         std::format("第 {} 个实参应为 {}，实际 {}", i + 1,
                                                     tname(sig[i]), tname(got)));
                            }
                        }
                        const auto ret = sig.back();
                        ast_.node(e).type = ret;
                        return ret;
                    }
                }
                // 显式泛型调用（`n.b` 是类型实参）：v1 只支持 unchecked_narrow<T>(x) 与
                // unchecked_cast<T>(x)，语义等同 `x as T`（显式标注不安全转换）。
                if (n.b != kInvalidTypeId) {
                    const auto fname = ast_.name_text(ast_.node(cs[0]).a);
                    if ((fname != "unchecked_narrow" && fname != "unchecked_cast") ||
                        cs.size() != 2) {
                        error_at(ErrCode::sema_type_mismatch, e,
                                 "显式泛型调用目前只支持 unchecked_narrow<T>(x) / "
                                 "unchecked_cast<T>(x)");
                        return kInvalidTypeId;
                    }
                    const auto from = analyze_expr(cs[1], n.b);
                    if (from != kInvalidTypeId && !is_scalar(from)) {
                        error_at(ErrCode::sema_type_mismatch, cs[1],
                                 "unchecked_* 只支持标量转换");
                    }
                    // 改写成 as 表达式：lower 直接复用既有的转换降级
                    n.kind = NodeKind::as_expr;
                    n.b = n.b;
                    n.first_child = cs[1];
                    n.last_child = cs[1];
                    ast_.node(cs[1]).next_sibling = kNoNode;
                    n.type = n.b;
                    return n.b;
                }
                const auto callee = cs[0];
                auto& cn = ast_.node(callee);
                const auto argc = cs.size() - 1;

                // obj.m(...) / Type.m(...)
                if (cn.kind == NodeKind::member) return analyze_member_call(e, callee, cs);
                if (cn.kind != NodeKind::name) {
                    error_at(ErrCode::sema_call_non_function, callee,
                             "v0.1 只支持按名字调用函数、构造类型或成员函数");
                    return kInvalidTypeId;
                }
                const auto name = cn.a;

                // `thread(f, args...)`：`thread` 是类，这是它的构造写法；
                // 与 `thread::spawn(f, args...)` 完全等价（后者是语法糖，两者都必须支持）。
                if (ast_.name_text(name) == "thread") {
                    return analyze_builtin_call(e, Builtin::thread_spawn, cs, expected);
                }
                // 宿主句柄类型的构造：std::mutex() / std::unique_lock(m)
                if (is_host_type_name(name)) return analyze_host_ctor(e, callee, cs);

                // T(...)：构造（cpp2 里构造就是调用类型名）
                if (auto t = types_by_name_.find(name); t != types_by_name_.end()) {
                    return analyze_ctor_call(e, t->second, cs);
                }

                // 未限定的成员函数调用（隐式 this）
                if (current_type_ != kNoType) {
                    if (auto md = find_method(current_type_, name, argc, true); md != kNoNode) {
                        result_.symbols[callee] = Symbol{SymKind::method, md};
                        check_call_args(e, md, cs, true);
                        const auto ret = ast_.node(md).b;
                        n.type = ret;
                        return ast_.type(ret).prim == Prim::void_ ? kInvalidTypeId : ret;
                    }
                }

                // 宿主注册的自由函数（§9）：同名多签名按实参类型/个数决议
                if (host_ != nullptr) {
                    const auto text = ast_.name_text(name);
                    const auto cands = host_candidates(text);
                    if (!cands.empty()) {
                        bool any_callable = false;
                        for (const auto* c : cands) {
                            if (!c->is_constant) {
                                any_callable = true;
                                break;
                            }
                        }
                        if (!any_callable) {
                            error_at(ErrCode::sema_call_non_function, callee,
                                     std::format("'{}' 是宿主常量，不能调用", text));
                            return kInvalidTypeId;
                        }
                        // 实参只分析一次（重载没有唯一期望类型）；决议与检查共用这份类型。
                        std::vector<TypeId> ats{};
                        ats.reserve(cs.size() - 1);
                        for (std::size_t i = 1; i < cs.size(); ++i) {
                            ats.push_back(analyze_expr(cs[i], kInvalidTypeId));
                        }
                        const auto* hs = choose_host_overload(e, cs, ats, 0, text);
                        if (hs == nullptr) return kInvalidTypeId;  // 个数不符，诊断已给
                        const auto ret = analyze_host_call(e, callee, cs, *hs, text, ats);
                        if (hs->is_constructor) {
                            // `mod::Point(3.0, 4.0)` → 宿主对象句柄（§9.3）
                            const auto pos = text.find("::");
                            const std::string cls = std::string{text.substr(0, pos)} + "::" +
                                                    hs->class_name;
                            const auto ht = t_host_object(cls);
                            ast_.node(e).type = ht;
                            // 预留 release：脚本作用域出口要能调用 `Class.__release`。
                            const auto rel_qual = cls + ".__release";
                            if (const auto* rel = host_->find(rel_qual); rel != nullptr) {
                                result_.host_release_refs[cls] = host_index(*rel, rel_qual);
                            }
                            return ht;
                        }
                        return ret;
                    }
                }

                if (auto t = templates_.find(name); t != templates_.end()) {
                    return instantiate_function_call(e, callee, cs, t->second);
                }
                const auto f = functions_.find(name);
                if (f == functions_.end()) {
                    if (auto bi = builtin_of(ast_.name_text(name))) {
                        return analyze_builtin_call(e, *bi, cs, expected);
                    }
                    if (auto b = lookup(name)) {
                        error_at(ErrCode::sema_call_non_function, callee,
                                 std::format("'{}' 不是函数", ast_.name_text(name)));
                        (void)b;
                        return kInvalidTypeId;
                    }
                    error_at(ErrCode::sema_unknown_identifier, callee,
                             std::format("未声明的函数 '{}'", ast_.name_text(name)));
                    return kInvalidTypeId;
                }
                const auto decl = choose_overload(e, f->second, cs);
                result_.symbols[callee] = Symbol{SymKind::func, decl};
                // §2.9：带捕获的 lambda 只能作为**函数值**经 call_indirect 调用；
                // 直接按名字调用没有创建点，也就没有环境记录（v0.1 边界）。
                if (has_captures(decl)) {
                    error_at(ErrCode::sema_closure_context, callee,
                             "带捕获的闭包只能通过函数值间接调用（不能按名字直接调用）");
                }
                check_call_args(e, decl, cs, false);
                const auto ret = ast_.node(decl).b;
                n.type = ret;
                if (ast_.type(ret).prim == Prim::void_) return kInvalidTypeId;
                return ret;
            }
            case NodeKind::if_expr: {
                auto cs = ast_.children(e);
                if (cs.size() < 2) return kInvalidTypeId;
                const auto cond = analyze_expr(cs[0], t_bool());
                if (cond != kInvalidTypeId && ast_.type(cond).prim != Prim::bool_) {
                    error_at(ErrCode::sema_type_mismatch, cs[0], "if 的条件必须是 bool");
                }
                TypeId then_t = kInvalidTypeId;
                TypeId else_t = kInvalidTypeId;
                if (cs.size() > 1) then_t = analyze_branch_value(cs[1], expected);
                if (cs.size() > 2) {
                    auto& en = ast_.node(cs[2]);
                    if (en.kind == NodeKind::if_expr) {
                        else_t = analyze_expr(cs[2], expected);
                    } else {
                        else_t = analyze_branch_value(cs[2], expected);
                    }
                }
                TypeId unified = kInvalidTypeId;
                if (then_t != kInvalidTypeId && else_t != kInvalidTypeId) {
                    if (then_t == else_t) {
                        unified = then_t;
                    } else if (is_numeric(ast_.type(then_t)) && is_numeric(ast_.type(else_t))) {
                        unified = unify_numeric(then_t, else_t);
                    } else {
                        error_at(ErrCode::sema_type_mismatch, e,
                                 std::format("if 两支类型不同（{} / {}）", tname(then_t),
                                             tname(else_t)));
                        unified = then_t;
                    }
                } else {
                    unified = (then_t != kInvalidTypeId) ? then_t : else_t;
                }
                n.type = unified != kInvalidTypeId ? unified : t_void();
                return unified;
            }
            case NodeKind::ternary_expr: {
                auto cs = ast_.children(e);
                if (cs.size() < 3) return kInvalidTypeId;
                const auto cond = analyze_expr(cs[0], t_bool());
                if (cond != kInvalidTypeId && ast_.type(cond).prim != Prim::bool_) {
                    error_at(ErrCode::sema_type_mismatch, cs[0], "?: 的条件必须是 bool");
                }
                const auto then_t = analyze_expr(cs[1], expected);
                const auto else_t = analyze_expr(cs[2], expected);
                TypeId unified = kInvalidTypeId;
                if (then_t != kInvalidTypeId && else_t != kInvalidTypeId) {
                    if (then_t == else_t) {
                        unified = then_t;
                    } else if (is_numeric(ast_.type(then_t)) && is_numeric(ast_.type(else_t))) {
                        unified = unify_numeric(then_t, else_t);
                    } else if (assignable(then_t, else_t)) {
                        unified = then_t;
                    } else if (assignable(else_t, then_t)) {
                        unified = else_t;
                    } else {
                        error_at(ErrCode::sema_type_mismatch, e,
                                 std::format("?: 两支类型不同（{} / {}）", tname(then_t),
                                             tname(else_t)));
                        unified = then_t;
                    }
                } else {
                    unified = then_t != kInvalidTypeId ? then_t : else_t;
                }
                n.type = unified != kInvalidTypeId ? unified : t_void();
                return unified;
            }
            case NodeKind::deref: {
                if (!in_unsafe_) {
                    error_at(ErrCode::sema_unsafe_required, e,
                             "解引用只能在 unsafe 块内进行（§2.1 unsafe 隔离）");
                }
                const auto t = analyze_expr(n.first_child, kInvalidTypeId);
                const auto ti = ast_.type(t);
                if (ti.prim != Prim::pointer) {
                    error_at(ErrCode::sema_type_mismatch, e, "解引用的操作数必须是指针");
                    return kInvalidTypeId;
                }
                n.type = ti.pointee;
                return n.type;
            }
            case NodeKind::address_of: {
                if (!in_unsafe_) {
                    error_at(ErrCode::sema_unsafe_required, e,
                             "取地址只能在 unsafe 块内进行（§2.1 unsafe 隔离）");
                }
                const auto t = analyze_expr(n.first_child, kInvalidTypeId);
                n.type = t_ptr(t);
                return n.type;
            }
            case NodeKind::member: {
                const auto lhs = n.first_child;
                // 静态形式（Type.member）只允许出现在调用位置
                if (ast_.node(lhs).kind == NodeKind::name) {
                    const auto lname = ast_.node(lhs).a;
                    if (types_by_name_.contains(lname) || is_host_type_name(lname)) {
                        error_at(ErrCode::sema_call_non_function, e,
                                 "类型成员只能以调用形式使用（Type.method(...)）");
                        return kInvalidTypeId;
                    }
                }
                const auto lt = receiver_type(e, analyze_expr(lhs, kInvalidTypeId));
                if (ast_.type(lt).prim == Prim::host_object_) {
                    // 宿主对象字段读：`p.x` → 宿主侧 getter（§9.3）
                    const auto cls = std::string{ast_.name_text(ast_.type(lt).pointee)};
                    const auto mname = std::string{ast_.name_text(n.a)};
                    const auto qual = cls + "." + mname + ".get";
                    if (const auto* hs = host_ != nullptr ? host_->find(qual) : nullptr;
                        hs != nullptr) {
                        result_.symbols[e] = Symbol{SymKind::host, host_index(*hs, qual)};
                        n.type = single_host_result(*hs);
                        return n.type;
                    }
                    error_at(ErrCode::sema_unknown_identifier, e,
                             std::format("宿主类型 '{}' 没有字段 '{}'", cls, mname));
                    return kInvalidTypeId;
                }
                // `std::pair<A, B>` 的 first / second：字段下标就是 0 / 1。
                if (ast_.type(lt).prim == Prim::pair_) {
                    const auto args = ast_.type_args_at(ast_.type(lt).args);
                    const auto text = ast_.name_text(n.a);
                    const auto idx = text == "first" ? 0u : (text == "second" ? 1u : 2u);
                    if (args.size() == 2 && idx < 2) {
                        result_.symbols[e] = Symbol{SymKind::member, idx};
                        n.type = args[idx];
                        return n.type;
                    }
                    error_at(ErrCode::sema_unknown_identifier, e,
                             std::format("std::pair 没有成员 '{}'", text));
                    return kInvalidTypeId;
                }
                if (const auto eidx = enum_index_of(lt); eidx != kNoType) {
                    error_at(ErrCode::sema_unknown_identifier, e,
                             std::format("枚举 '{}' 没有成员 '{}'（枚举值写 `{}::名字`，"
                                         "转整数写 `x as int`）",
                                         ast_.name_text(result_.types[eidx].name),
                                         ast_.name_text(n.a),
                                         ast_.name_text(result_.types[eidx].name)));
                    return kInvalidTypeId;
                }
                const auto tidx = type_index_of(lt);
                if (tidx != kNoType) {
                    if (const auto* m = find_member(tidx, n.a)) {
                        result_.symbols[e] = Symbol{
                            SymKind::member,
                            static_cast<std::uint32_t>(
                                m - result_.types[tidx].members.data())};
                        n.type = m->type;
                        return n.type;
                    }
                    error_at(ErrCode::sema_unknown_identifier, e,
                             std::format("类型 '{}' 没有成员 '{}'",
                                         tname(t_user(tidx)), ast_.name_text(n.a)));
                    return kInvalidTypeId;
                }
                // 宿主句柄的内建方法：file.write / s.size —— 由调用点处理
                if (host_method(ast_.type(lt), ast_.name_text(n.a))) {
                    n.type = kInvalidTypeId;
                    return kInvalidTypeId;
                }
                error_at(ErrCode::low_unsupported, e,
                         "对非聚合类型的成员访问在 v0.1 子集中尚未实现");
                return kInvalidTypeId;
            }
            case NodeKind::make_unique: {
                // `std::make_unique<T>(args...)`（§22 FEAT-VAL-005）：结果类型是
                // `std::unique_ptr<T>`，实参喂给 T 的构造函数。
                const auto elem = n.b;
                auto cs = ast_.children(e);
                if (ast_.type(elem).prim != Prim::user) {
                    error_at(ErrCode::low_unsupported, e,
                             "v0.1 的 std::make_unique<T> 只支持用户类型"
                             "（标量随 §17.2 的 cupel.stdlib 交付）");
                    for (auto a : cs) (void)analyze_expr(a, kInvalidTypeId);
                    return kInvalidTypeId;
                }
                const auto tidx = type_index_of(elem);
                if (tidx != kNoType) {
                    const auto ctor = find_ctor(tidx, cs.size());
                    if (ctor == kNoNode && !cs.empty()) {
                        error_at(ErrCode::sema_arity_mismatch, e,
                                 std::format("类型 '{}' 没有接受 {} 个实参的构造函数",
                                             tname(elem), cs.size()));
                        for (auto a : cs) (void)analyze_expr(a, kInvalidTypeId);
                    } else if (ctor != kNoNode) {
                        auto params = param_nodes(ctor);
                        if (!params.empty() &&
                            (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                            params.erase(params.begin());  // this 不是源语言实参
                        }
                        for (std::size_t i = 0; i < cs.size(); ++i) {
                            const auto want =
                                i < params.size() ? ast_.node(params[i]).b : kInvalidTypeId;
                            const auto got = analyze_expr(cs[i], want);
                            if (want != kInvalidTypeId && got != kInvalidTypeId &&
                                !assignable(want, got)) {
                                error_at(ErrCode::sema_type_mismatch, cs[i],
                                         std::format("构造函数第 {} 个实参应为 {}，实际 {}", i + 1,
                                                     tname(want), tname(got)));
                            }
                        }
                    } else {
                        for (auto a : cs) (void)analyze_expr(a, kInvalidTypeId);
                    }
                }
                const auto t = t_unique_ptr(elem);
                n.type = t;
                return t;
            }
            case NodeKind::index: {
                // `xs[i]`（§8 容器）：目标必须是 std::vector<T>，下标必须是整数。
                // 越界是**陷阱**不是异常（§4.4.8）——在降级期发射边界检查。
                auto cs = ast_.children(e);
                const auto lt = analyze_expr(cs[0], kInvalidTypeId);
                const auto it = analyze_expr(cs[1], kInvalidTypeId);
                if (lt == kInvalidTypeId) return kInvalidTypeId;
                const auto r = ast_.type(lt);
                if (r.prim == Prim::map_) {
                    // `m[key]`：键类型由 map<K,V> 的 K 决定，结果类型是 V（左值语义由 lower 处理）
                    const auto args = ast_.type_args_at(r.args);
                    if (args.size() != 2) {
                        error_at(ErrCode::sema_type_mismatch, e, "std::map 缺少类型实参");
                        return kInvalidTypeId;
                    }
                    if (it != kInvalidTypeId && !assignable(args[0], it)) {
                        error_at(ErrCode::sema_type_mismatch, cs[1],
                                 std::format("map 的键应为 {}，实际 {}", tname(args[0]),
                                             tname(it)));
                    }
                    n.type = args[1];
                    return args[1];
                }
                if (it != kInvalidTypeId && !is_integer_type(it)) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("下标必须是整数，实际 {}", tname(it)));
                }
                if (r.prim == Prim::user) {
                    // `a[i]` → 成员 `operator[]`（§2.6），返回类型由声明决定。
                    const auto tidx = type_index_of(lt);
                    auto md = tidx != kNoType
                                  ? find_method(tidx, ast_.intern("operator[]"), 1, true)
                                  : kNoNode;
                    auto params = md != kNoNode ? param_nodes(md) : std::vector<NodeId>{};
                    if (!params.empty() &&
                        (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                        params.erase(params.begin());
                    }
                    if (md != kNoNode && params.size() == 1 &&
                        assignable(ast_.node(params[0]).b, it)) {
                        n.b = md;
                        n.flags |= kFlagOperatorCall;
                        n.type = ast_.node(md).b;
                        return n.type;
                    }
                    error_at(ErrCode::sema_type_mismatch, e,
                             std::format("类型 '{}' 没有可用的 operator[]", tname(lt)));
                    return kInvalidTypeId;
                }
                if (r.prim != Prim::vector_ && r.prim != Prim::span_) {
                    error_at(ErrCode::sema_type_mismatch, cs[0],
                             std::format("下标访问的目标必须是 std::vector 或 std::span，实际 {}",
                                         tname(lt)));
                    return kInvalidTypeId;
                }
                const auto args = ast_.type_args_at(r.args);
                if (args.empty()) return kInvalidTypeId;
                n.type = args[0];
                return args[0];
            }
            case NodeKind::vector_init: {
                // `std::vector<T>{ e1, e2, ... }`：逐元素检查可赋值性。
                const auto elem = n.b;
                if (elem == kInvalidTypeId) return kInvalidTypeId;
                for (auto c = ast_.node(e).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                    const auto t = analyze_expr(c, elem);
                    if (t != kInvalidTypeId && !assignable(elem, t)) {
                        error_at(ErrCode::sema_type_mismatch, c,
                                 std::format("初始化列表的元素应为 {}，实际 {}",
                                             tname(elem), tname(t)));
                    }
                }
                n.type = n.type != kInvalidTypeId ? n.type : expected;
                return n.type;
            }
            case NodeKind::block:
            case NodeKind::unsafe_block: {
                const bool prev = in_unsafe_;
                if (n.kind == NodeKind::unsafe_block) in_unsafe_ = true;
                const auto t = analyze_block(e, true);
                in_unsafe_ = prev;
                n.type = t;
                return t;
            }
            default: return kInvalidTypeId;
        }
    }

    /// if 的一个分支：块取值，或单个表达式。
    auto analyze_branch_value(NodeId branch, TypeId expected) -> TypeId {
        if (ast_.node(branch).kind == NodeKind::block) return analyze_block(branch, true);
        return analyze_expr(branch, expected);
    }

    // —— 调用检查（自由函数 / 成员函数 / 构造函数共用）——
    /// 重载决议阶段的实参预分析：裸 `()`（`NodeKind::default_init`）没有自带的
    /// 目标类型，不能在这里报"缺少目标类型"——它的类型由**选中的形参**在
    /// `check_call_args` 里给出（`f(())` 传给 `std::optional<T>` 就是空箱）。
    /// 已带类型的 `T()` 仍按普通表达式参与打分。
    auto analyze_overload_arg(NodeId a) -> TypeId {
        const auto& n = ast_.node(a);
        if (n.kind == NodeKind::default_init && n.type == kInvalidTypeId) {
            return kInvalidTypeId;
        }
        // §2.9 泛型 lambda 实参自身没有类型：这里预分析只会得到"无法定型"，留给
        // check_call_args 用**期望形参类型**定型。重载多于一个时按"无类型"参与打分，
        // 同分即报歧义（这是诚实的：没有实参类型就没法挑重载）。
        if (is_generic_lambda_name(a)) return kInvalidTypeId;
        return analyze_expr(a, kInvalidTypeId);
    }

    /// 自由函数重载决议：按实参类型选唯一最佳；同分即报歧义。
    auto choose_overload(NodeId call, const std::vector<NodeId>& cands,
                         const std::vector<NodeId>& cs) -> NodeId {
        const auto argc = cs.size() - 1;
        std::vector<TypeId> ats{};
        ats.reserve(argc);
        for (std::size_t i = 0; i < argc; ++i) ats.push_back(analyze_overload_arg(cs[i + 1]));
        NodeId arity_fallback = kNoNode;
        NodeId best = kNoNode;
        int best_score = -1;
        bool ambiguous = false;
        for (auto cand : cands) {
            auto params = param_nodes(cand);
            if (argc > params.size()) continue;
            bool defaults_ok = true;
            for (std::size_t i = argc; i < params.size(); ++i) {
                if (ast_.node(params[i]).first_child == kNoNode) defaults_ok = false;
            }
            if (!defaults_ok) continue;
            if (arity_fallback == kNoNode) arity_fallback = cand;
            bool ok = true;
            int score = 0;
            for (std::size_t i = 0; i < argc; ++i) {
                const auto pt = ast_.node(params[i]).b;
                if (pt != kInvalidTypeId && ats[i] != kInvalidTypeId && !assignable(pt, ats[i])) {
                    ok = false;
                    break;
                }
                if (pt == ats[i]) ++score;
            }
            if (!ok) continue;
            if (score > best_score) {
                best_score = score;
                best = cand;
                ambiguous = false;
            } else if (score == best_score) {
                ambiguous = true;
            }
        }
        if (best != kNoNode && ambiguous) {
            error_at(ErrCode::sema_type_mismatch, call,
                     std::format("函数 '{}' 的重载决议有歧义", ast_.name_text(ast_.node(call).first_child)));
        }
        if (best != kNoNode) return best;
        if (arity_fallback != kNoNode) return arity_fallback;
        return cands.front();
    }

    /// UFCS 回退：`x.f(a, b)` → 自由函数 `f(x, a, b)`。返回选中的函数声明（kNoNode=无）。
    /// 只接受参数个数恰好 = 1 + 实参数、且第一个参数能接受 receiver 的候选。
    auto find_ufcs(std::uint32_t name, TypeId recv, const std::vector<NodeId>& cs) -> NodeId {
        auto it = functions_.find(name);
        if (it == functions_.end() || recv == kInvalidTypeId) return kNoNode;
        const auto argc = cs.size() - 1;
        NodeId best = kNoNode;
        for (auto cand : it->second) {
            auto params = param_nodes(cand);
            if (params.size() != argc + 1) continue;
            const auto p0 = ast_.node(params[0]).b;
            if (p0 != kInvalidTypeId && !assignable(p0, recv)) continue;
            bool ok = true;
            for (std::size_t i = 0; i < argc; ++i) {
                const auto want = ast_.node(params[i + 1]).b;
                const auto got = analyze_expr(cs[i + 1], want);
                if (want != kInvalidTypeId && got != kInvalidTypeId && !assignable(want, got)) {
                    ok = false;
                    break;
                }
            }
            if (ok) best = cand;  // 同名同形多个候选时取最后一个（与 overload 表顺序一致）
        }
        return best;
    }

    /// 成员函数重载决议：跳过 this，按实参类型/默认值选唯一最佳。
    auto choose_method_overload(NodeId call, std::uint32_t tidx, std::uint32_t name,
                                const std::vector<NodeId>& cs) -> NodeId {
        if (tidx == kNoType || tidx >= result_.types.size()) return kNoNode;
        const auto argc = cs.size() - 1;
        std::vector<TypeId> ats{};
        ats.reserve(argc);
        for (std::size_t i = 0; i < argc; ++i) ats.push_back(analyze_overload_arg(cs[i + 1]));
        NodeId best = kNoNode;
        NodeId fallback = kNoNode;
        int best_score = -1;
        bool ambiguous = false;
        for (auto m : result_.types[tidx].methods) {
            if (ast_.node(m).a != name) continue;
            auto params = param_nodes(m);
            if (!params.empty() && (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
                params.erase(params.begin());
            }
            if (argc > params.size()) continue;
            bool defaults_ok = true;
            for (std::size_t i = argc; i < params.size(); ++i) {
                if (ast_.node(params[i]).first_child == kNoNode) defaults_ok = false;
            }
            if (!defaults_ok) continue;
            if (fallback == kNoNode) fallback = m;
            bool ok = true;
            int score = 0;
            for (std::size_t i = 0; i < argc; ++i) {
                const auto pt = ast_.node(params[i]).b;
                if (pt != kInvalidTypeId && ats[i] != kInvalidTypeId && !assignable(pt, ats[i])) {
                    ok = false;
                    break;
                }
                if (pt == ats[i]) ++score;
            }
            if (!ok) continue;
            if (score > best_score) {
                best_score = score;
                best = m;
                ambiguous = false;
            } else if (score == best_score) {
                ambiguous = true;
            }
        }
        if (best != kNoNode && ambiguous) {
            error_at(ErrCode::sema_type_mismatch, call,
                     std::format("成员函数 '{}' 的重载决议有歧义", ast_.name_text(name)));
        }
        if (best != kNoNode) return best;
        if (fallback != kNoNode) return fallback;
        // §22：基类的方法对派生类可见——沿基类链继续找。
        if (const auto bi = type_index_of(result_.types[tidx].base); bi != kNoType) {
            return choose_method_overload(call, bi, name, cs);
        }
        return kNoNode;
    }

    void check_call_args(NodeId call, NodeId fn, const std::vector<NodeId>& cs, bool skip_this) {
        auto params = param_nodes(fn);
        if (skip_this && !params.empty() &&
            (ast_.node(params[0]).flags & kFlagThisParam) != 0) {
            params.erase(params.begin());
        }
        const auto argc = cs.size() - 1;
        // 变长参数（xs...: T）：接受任意个实参，逐个按元素类型检查
        const bool variadic =
            !params.empty() && (ast_.node(params.back()).flags & kFlagVariadic) != 0;
        if (variadic) {
            const auto vt = ast_.type(ast_.node(params.back()).b);
            const auto args = ast_.type_args_at(vt.args);
            const auto elem = args.empty() ? kInvalidTypeId : args[0];
            for (std::size_t i = 0; i < argc; ++i) {
                const auto at = analyze_expr(cs[i + 1], elem);
                if (elem != kInvalidTypeId && at != kInvalidTypeId && !assignable(elem, at)) {
                    error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                             std::format("第 {} 个变长实参应为 {}，实际 {}", i + 1, tname(elem),
                                         tname(at)));
                }
            }
            return;
        }
        if (argc > params.size()) {
            error_at(ErrCode::sema_arity_mismatch, call,
                     std::format("'{}' 最多需要 {} 个实参，实际 {}", ast_.name_text(ast_.node(fn).a),
                                 params.size(), argc));
        }
        for (std::size_t i = argc; i < params.size(); ++i) {
            if (ast_.node(params[i]).first_child == kNoNode) {
                error_at(ErrCode::sema_arity_mismatch, call,
                         std::format("'{}' 缺少第 {} 个实参，且该参数没有默认值",
                                     ast_.name_text(ast_.node(fn).a), i + 1));
            }
        }
        for (std::size_t i = 0; i < argc; ++i) {
            const auto ptype = (i < params.size()) ? ast_.node(params[i]).b : kInvalidTypeId;
            const auto at = analyze_expr(cs[i + 1], ptype);
            if (i < params.size() && ptype != kInvalidTypeId && at != kInvalidTypeId &&
                !assignable(ptype, at)) {
                error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                         std::format("第 {} 个实参应为 {}，实际 {}", i + 1, tname(ptype), tname(at)));
            }
            if (i < params.size() && ast_.node(params[i]).pass == Pass::inout &&
                ast_.node(cs[i + 1]).kind != NodeKind::name) {
                error_at(ErrCode::sema_inout_const, cs[i + 1],
                         "inout 实参必须是变量（局部/全局），不能是字面量、临时值、"
                         "成员访问或下标");
            }
            // 标量 inout（F22）：实参既要**读入**也要**写回**，必须绑定到可写变量；
            // 用户类型 inout 只借用地址，沿用上面那条"是名字即可"的检查。
            if (i < params.size() && ast_.node(params[i]).pass == Pass::inout &&
                ptype != kInvalidTypeId && ast_.type(ptype).prim != Prim::user &&
                ast_.node(cs[i + 1]).kind == NodeKind::name) {
                const auto s = result_.symbols[cs[i + 1]];
                if (s.kind != SymKind::local && s.kind != SymKind::global) {
                    error_at(ErrCode::syn_bad_assignment_target, cs[i + 1],
                             "标量 inout 实参必须绑定到局部变量或模块级变量");
                } else if (s.is_const) {
                    error_at(ErrCode::syn_bad_assignment_target, cs[i + 1],
                             std::format("'{}' 是常量，不能作为 inout 实参",
                                         ast_.name_text(ast_.node(cs[i + 1]).a)));
                }
            }
            // §22.3.1 第 5 条：标量 out 的实参是**写回目标**，必须是有存储的变量；
            // 用户类型 out 仍按地址传（对象表达式本身即可），不走这条检查。
            if (i < params.size() && ast_.node(params[i]).pass == Pass::out &&
                ptype != kInvalidTypeId && ast_.type(ptype).prim != Prim::user) {
                const auto arg = cs[i + 1];
                if (ast_.node(arg).kind != NodeKind::name) {
                    error_at(ErrCode::syn_bad_assignment_target, arg,
                             "标量 out 实参必须是变量（局部/全局），不能是字面量、成员访问或临时值");
                } else {
                    const auto s = result_.symbols[arg];
                    if (s.kind != SymKind::local && s.kind != SymKind::global) {
                        error_at(ErrCode::syn_bad_assignment_target, arg,
                                 "标量 out 实参必须绑定到局部变量或模块级变量");
                    } else if (s.is_const) {
                        error_at(ErrCode::syn_bad_assignment_target, arg,
                                 std::format("'{}' 是常量，不能作为 out 实参",
                                             ast_.name_text(ast_.node(arg).a)));
                    }
                }
            }
        }
    }

    [[nodiscard]] auto is_host_type_name(std::uint32_t name) const -> bool {
        const auto text = ast_.name_text(name);
        return text == "std::mutex" || text == "std::unique_lock" || text == "std::scoped_lock";
    }

    [[nodiscard]] static auto host_method(const TypeRef& t, std::string_view name)
        -> std::optional<Builtin> {
        switch (t.prim) {
            case Prim::file_:
                if (name == "write") return Builtin::file_write;
                if (name == "close") return Builtin::file_close;
                if (name == "is_open") return Builtin::file_is_open;
                if (name == "read_all") return Builtin::file_read_all;
        if (name == "std::fs_exists") return Builtin::fs_exists;
                return std::nullopt;
            case Prim::string_:
                if (name == "size" || name == "length") return Builtin::string_size;
                if (name == "empty") return Builtin::string_empty;
                if (name == "repeat") return Builtin::string_repeat;
                if (name == "rfind") return Builtin::string_rfind;
                if (name == "trim_start" || name == "trim_left") return Builtin::string_trim_left;
                if (name == "trim_end" || name == "trim_right") return Builtin::string_trim_right;
                if (name == "count") return Builtin::string_count;
                if (name == "replace_first") return Builtin::string_replace_first;
                if (name == "compare") return Builtin::string_compare;
                if (name == "message") return Builtin::string_message;
                if (name == "replace_last") return Builtin::string_replace_last;
                if (name == "find_last_of") return Builtin::string_find_last_of;
                if (name == "find_first_of") return Builtin::string_find_first_of;
                if (name == "find_first_not_of") return Builtin::string_find_first_not_of;
                if (name == "find_last_not_of") return Builtin::string_find_last_not_of;
                if (name == "find") return Builtin::string_find;
                if (name == "substr") return Builtin::string_substr;
                if (name == "starts_with") return Builtin::string_starts_with;
                if (name == "ends_with") return Builtin::string_ends_with;
                if (name == "contains") return Builtin::string_contains;
                if (name == "replace") return Builtin::string_replace;
                if (name == "replace_all") return Builtin::string_replace;
                if (name == "append") return Builtin::string_append;
                if (name == "trim") return Builtin::string_trim;
                if (name == "to_upper") return Builtin::string_upper;
                if (name == "to_lower") return Builtin::string_lower;
                if (name == "insert") return Builtin::string_insert;
                if (name == "erase") return Builtin::string_erase;
                if (name == "split") return Builtin::string_split;
                if (name == "split_whitespace") return Builtin::str_split_ws;
                return std::nullopt;
            case Prim::error_:
                // §10：std::error 的三个只读访问器。对象布局见 lower 的 kError* 常量。
                if (name == "code") return Builtin::error_code;
                if (name == "category") return Builtin::error_category;
                if (name == "message") return Builtin::error_message;
                return std::nullopt;
            case Prim::mutex_:
                if (name == "lock") return Builtin::mutex_lock;
                if (name == "unlock") return Builtin::mutex_unlock;
                return std::nullopt;
            case Prim::vector_:
                if (name == "push_back" || name == "emplace_back") return Builtin::vector_push;
                if (name == "size" || name == "length") return Builtin::vector_size;
                if (name == "sort") return Builtin::vector_sort;
                if (name == "resize") return Builtin::vector_resize;
                if (name == "pop_back") return Builtin::vector_pop;
                if (name == "clear") return Builtin::vector_clear;
                if (name == "empty") return Builtin::vector_empty;
                if (name == "first" || name == "front") return Builtin::vector_first;
                if (name == "last" || name == "back") return Builtin::vector_last;
                if (name == "index_of") return Builtin::vector_index_of;
                if (name == "contains") return Builtin::vector_contains;
                if (name == "capacity") return Builtin::vector_capacity;
                if (name == "reserve") return Builtin::vector_reserve;
                if (name == "insert") return Builtin::vector_insert;
                if (name == "erase") return Builtin::vector_erase;
                if (name == "shrink_to_fit") return Builtin::vector_shrink;
                if (name == "reverse") return Builtin::vector_reverse;
                if (name == "swap") return Builtin::vector_swap;
                if (name == "assign") return Builtin::vector_assign;
                if (name == "fill") return Builtin::vector_fill;
                // `v.span()`：取非拥有视图（§9.5）；元素本体仍在 v 的缓冲里。
                if (name == "span" || name == "view") return Builtin::vector_span;
                return std::nullopt;
            case Prim::span_:
                if (name == "size" || name == "length" || name == "len") return Builtin::vector_size;
                if (name == "empty") return Builtin::vector_empty;
                if (name == "at") return Builtin::span_at;
                if (name == "data" || name == "ptr") return Builtin::span_data;
                return std::nullopt;
            case Prim::map_:
                if (name == "size" || name == "length") return Builtin::map_size;
                if (name == "contains") return Builtin::map_contains;
                if (name == "get_or") return Builtin::map_get_or;
                if (name == "erase") return Builtin::map_erase;
                if (name == "clear") return Builtin::map_clear;
                if (name == "empty") return Builtin::map_empty;
                if (name == "keys") return Builtin::map_keys;
                if (name == "values") return Builtin::map_values;
                return std::nullopt;
            case Prim::set_:
                if (name == "insert") return Builtin::set_insert;
                if (name == "contains") return Builtin::set_contains;
                if (name == "erase") return Builtin::set_erase;
                if (name == "clear") return Builtin::set_clear;
                if (name == "values") return Builtin::set_values;
                if (name == "size" || name == "length") return Builtin::set_size;
                if (name == "empty") return Builtin::set_empty;
                return std::nullopt;
            case Prim::expected_:
                if (name == "has_value") return Builtin::expected_has_value;
                if (name == "value") return Builtin::expected_value;
                if (name == "error") return Builtin::expected_error;
                if (name == "value_or") return Builtin::expected_value_or;
                if (name == "error_or") return Builtin::expected_error_or;
                if (name == "emplace") return Builtin::expected_emplace;
                return std::nullopt;
            case Prim::optional_:
                if (name == "has_value") return Builtin::optional_has_value;
                if (name == "value_or") return Builtin::optional_value_or;
                if (name == "value") return Builtin::optional_value;
                if (name == "reset") return Builtin::optional_reset;
                if (name == "emplace") return Builtin::optional_emplace;
                return std::nullopt;
            case Prim::atomic_:
                if (name == "fetch_add") return Builtin::atomic_fetch_add;
                    if (name == "fetch_sub") return Builtin::atomic_fetch_sub;
                if (name == "load") return Builtin::atomic_load;
                if (name == "store") return Builtin::atomic_store;
                if (name == "wait") return Builtin::atomic_wait;
                if (name == "notify_one") return Builtin::atomic_notify_one;
                if (name == "notify_all") return Builtin::atomic_notify_all;
                if (name == "exchange") return Builtin::atomic_exchange;
                if (name == "compare_exchange") return Builtin::atomic_cas;
                if (name == "fetch_and") return Builtin::atomic_fetch_and;
                if (name == "fetch_or") return Builtin::atomic_fetch_or;
                if (name == "fetch_xor") return Builtin::atomic_fetch_xor;
                return std::nullopt;
            case Prim::condvar_:
                if (name == "wait") return Builtin::cv_wait;
                if (name == "notify_one") return Builtin::cv_notify_one;
                return std::nullopt;
            case Prim::thread_:
                if (name == "join") return Builtin::thread_join;
                if (name == "detach") return Builtin::thread_detach;
                if (name == "joinable") return Builtin::thread_joinable;
                if (name == "id") return Builtin::thread_id;
                if (name == "name") return Builtin::thread_name;
                if (name == "set_name") return Builtin::thread_set_name;
                if (name == "park") return Builtin::thread_park;
                if (name == "unpark") return Builtin::thread_unpark;
                if (name == "cancel") return Builtin::thread_cancel;
                if (name == "blocking") return Builtin::thread_blocking;
                return std::nullopt;
            case Prim::chan_:
                if (name == "close") return Builtin::chan_close;
                if (name == "len") return Builtin::chan_len;
                if (name == "cap") return Builtin::chan_cap;
                return std::nullopt;
            default: return std::nullopt;
        }
    }

    /// 宿主方法实参个数区间（lo, hi）——集中一处，避免"加了方法忘了改 arity"。
    [[nodiscard]] static auto host_method_arity(Builtin b) noexcept
        -> std::pair<std::size_t, std::size_t> {
        switch (b) {
            case Builtin::file_write:
            case Builtin::vector_push:
            case Builtin::vector_resize:
            case Builtin::atomic_store: return {1, 1};
            case Builtin::atomic_fetch_add: return {1, 2};
            case Builtin::atomic_fetch_sub: return {1, 1};
            case Builtin::atomic_fetch_and: return {1, 1};
            case Builtin::atomic_fetch_or: return {1, 1};
            case Builtin::atomic_fetch_xor: return {1, 1};
            case Builtin::atomic_load: return {0, 1};
            case Builtin::vector_sort: return {0, 1};
            case Builtin::atomic_wait: return {1, 2};
            case Builtin::atomic_notify_one: return {0, 0};
            case Builtin::atomic_notify_all: return {0, 0};
            case Builtin::atomic_exchange: return {1, 1};
            case Builtin::atomic_cas: return {2, 2};
            case Builtin::string_find: return {1, 2};
            case Builtin::set_insert: return {1, 1};
            case Builtin::set_contains: return {1, 1};
            case Builtin::set_erase: return {1, 1};
            case Builtin::set_clear: return {0, 0};
            case Builtin::fs_exists: return {1, 1};
            case Builtin::fs_is_directory: return {1, 1};
            case Builtin::fs_current_path: return {0, 0};
            case Builtin::fs_file_size: return {1, 1};
            case Builtin::fs_create_directory: return {1, 1};
            case Builtin::fs_remove: return {1, 1};
            case Builtin::fs_read_text: return {1, 1};
            case Builtin::fs_write_text: return {2, 2};
            case Builtin::fs_read_dir: return {1, 1};
            case Builtin::fs_read_lines: return {1, 1};
            case Builtin::fs_append_text: return {2, 2};
            case Builtin::fs_write_lines: return {2, 2};
            case Builtin::fs_join: return {2, 2};
            case Builtin::fs_parent: return {1, 1};
            case Builtin::fs_filename: return {1, 1};
            case Builtin::fs_extension: return {1, 1};
            case Builtin::fs_stem: return {1, 1};
            case Builtin::fs_absolute: return {1, 1};
            case Builtin::fs_is_file: return {1, 1};
            case Builtin::fs_relative: return {2, 2};
            case Builtin::fs_canonical: return {1, 1};
            case Builtin::fs_temp_directory: return {0, 0};
            case Builtin::fs_remove_all: return {1, 1};
            case Builtin::fs_copy_directory: return {2, 2};
            case Builtin::fs_create_directories: return {1, 1};
            case Builtin::fs_hard_link: return {2, 2};
            case Builtin::fs_resize_file: return {2, 2};
            case Builtin::fs_last_write_ms: return {1, 1};
            case Builtin::fs_is_symlink: return {1, 1};
            case Builtin::fs_read_symlink: return {1, 1};
            case Builtin::fs_is_empty: return {1, 1};
            case Builtin::fs_set_current_path: return {1, 1};
            case Builtin::net_hostname: return {0, 0};
            case Builtin::net_resolve: return {1, 1};
            case Builtin::net_tcp_connect: return {2, 2};
            case Builtin::net_tcp_listen: return {2, 2};
            case Builtin::net_tcp_accept: return {1, 1};
            case Builtin::net_tcp_send: return {2, 2};
            case Builtin::net_tcp_recv: return {2, 2};
            case Builtin::net_tcp_close: return {1, 1};
            case Builtin::net_tcp_port: return {1, 1};
            case Builtin::net_poll: return {2, 2};
            case Builtin::fs_rename: return {2, 2};
            case Builtin::fs_copy_file: return {2, 2};
            case Builtin::env_get: return {1, 1};
            case Builtin::env_names: return {0, 0};
            case Builtin::env_remove: return {1, 1};
            case Builtin::env_has: return {1, 1};
            case Builtin::env_set: return {2, 2};
            case Builtin::process_id: return {0, 0};
            case Builtin::process_sleep_ms: return {1, 1};
            case Builtin::time_now_ms: return {0, 0};
            case Builtin::thread_id:
            case Builtin::thread_joinable:
            case Builtin::thread_name:
            case Builtin::thread_park:
            case Builtin::thread_unpark:
            case Builtin::thread_cancel:
            case Builtin::thread_blocking: return {0, 0};
            case Builtin::thread_set_name: return {1, 1};
            case Builtin::time_unix_ms: return {0, 0};
            case Builtin::set_values: return {0, 0};
            case Builtin::set_size: return {0, 0};
            case Builtin::set_empty: return {0, 0};
            case Builtin::optional_has_value: return {0, 0};
            case Builtin::expected_value_or: return {1, 1};
            case Builtin::expected_error_or: return {1, 1};
            case Builtin::expected_emplace: return {1, 1};
            case Builtin::optional_reset: return {0, 0};
            case Builtin::optional_emplace: return {1, 1};
            case Builtin::optional_value_or: return {1, 1};
            case Builtin::optional_value: return {0, 0};
            case Builtin::vector_clear: return {0, 0};
            case Builtin::vector_empty: return {0, 0};
            case Builtin::string_empty: return {0, 0};
            case Builtin::string_repeat: return {1, 1};
            case Builtin::string_rfind: return {1, 1};
            case Builtin::string_trim_left: return {0, 0};
            case Builtin::string_trim_right: return {0, 0};
            case Builtin::string_count: return {1, 1};
            case Builtin::string_replace_first: return {2, 2};
            case Builtin::string_compare: return {1, 1};
            case Builtin::string_message: return {0, 0};
            case Builtin::error_code:
            case Builtin::error_category:
            case Builtin::error_message: return {0, 0};
            case Builtin::string_replace_last: return {2, 2};
            case Builtin::string_find_last_of: return {1, 1};
            case Builtin::string_find_first_of: return {1, 1};
            case Builtin::string_find_first_not_of: return {1, 1};
            case Builtin::string_find_last_not_of: return {1, 1};
            case Builtin::vector_first: return {0, 0};
            case Builtin::vector_last: return {0, 0};
            case Builtin::vector_index_of: return {1, 1};
            case Builtin::vector_contains: return {1, 1};
            case Builtin::vector_capacity: return {0, 0};
            case Builtin::vector_reserve: return {1, 1};
            case Builtin::vector_insert: return {2, 2};
            case Builtin::vector_erase: return {1, 1};
            case Builtin::vector_shrink: return {0, 0};
            case Builtin::vector_reverse: return {0, 0};
            case Builtin::vector_swap: return {1, 1};
            case Builtin::vector_assign: return {2, 2};
            case Builtin::vector_fill: return {1, 1};
            case Builtin::span_at: return {1, 1};
            case Builtin::vector_span:
            case Builtin::span_data: return {0, 0};
            case Builtin::map_contains: return {1, 1};
            case Builtin::map_get_or: return {2, 2};
            case Builtin::map_erase: return {1, 1};
            case Builtin::map_clear: return {0, 0};
            case Builtin::map_empty: return {0, 0};
            case Builtin::map_keys: return {0, 0};
            case Builtin::map_values: return {0, 0};
            case Builtin::string_substr: return {1, 2};
            case Builtin::string_starts_with:
            case Builtin::string_ends_with:
            case Builtin::string_contains: return {1, 1};
            case Builtin::string_replace: return {2, 2};
            case Builtin::string_append: return {1, 1};
            case Builtin::string_trim: return {0, 0};
            case Builtin::string_upper: return {0, 0};
            case Builtin::string_lower: return {0, 0};
            case Builtin::string_insert: return {2, 2};
            case Builtin::string_erase: return {2, 2};
            case Builtin::string_split: return {1, 2};
            case Builtin::cv_wait: return {2, 2};
            default: return {0, 0};
        }
    }

    [[nodiscard]] auto builtin_type(Builtin b) -> TypeId {
        switch (b) {
            case Builtin::file_is_open: return t_bool();
            case Builtin::expected_has_value: return t_bool();
            case Builtin::expected_emplace: return t_void();
            case Builtin::expected_value_or: return kInvalidTypeId;
            case Builtin::optional_value: return kInvalidTypeId;
            case Builtin::optional_has_value: return t_bool();
            case Builtin::optional_value_or: return kInvalidTypeId;  // 由成员类型实参给出
            case Builtin::optional_reset: return t_void();
            case Builtin::optional_emplace: return t_void();
            case Builtin::string_size: return t_i32();
            case Builtin::string_empty: return t_bool();
            case Builtin::string_repeat: return t_prim(Prim::string_);
            case Builtin::string_rfind: return t_prim(Prim::int64);
            case Builtin::string_trim_left: return t_prim(Prim::string_);
            case Builtin::string_trim_right: return t_prim(Prim::string_);
            case Builtin::string_count: return t_prim(Prim::int64);
            case Builtin::string_replace_first: return t_prim(Prim::string_);
            case Builtin::string_compare: return t_prim(Prim::int64);
            case Builtin::string_message: return t_prim(Prim::string_);
            // §10：`std::error` 的稳定错误码是 i64；分类与消息是字符串。
            case Builtin::error_code: return t_prim(Prim::int64);
            case Builtin::error_category: return t_prim(Prim::string_);
            case Builtin::error_message: return t_prim(Prim::string_);
            case Builtin::string_replace_last: return t_prim(Prim::string_);
            case Builtin::string_find_last_of: return t_prim(Prim::int64);
            case Builtin::string_find_first_of: return t_prim(Prim::int64);
            case Builtin::string_find_first_not_of: return t_prim(Prim::int64);
            case Builtin::string_find_last_not_of: return t_prim(Prim::int64);
            case Builtin::string_find: return t_prim(Prim::int64);
            case Builtin::string_substr: return t_prim(Prim::string_);
            case Builtin::string_starts_with:
            case Builtin::string_ends_with:
            case Builtin::string_contains: return t_bool();
            case Builtin::string_replace: return t_prim(Prim::string_);
            case Builtin::string_append: return t_prim(Prim::string_);
            case Builtin::string_trim: return t_prim(Prim::string_);
            case Builtin::string_upper: return t_prim(Prim::string_);
            case Builtin::string_lower: return t_prim(Prim::string_);
            case Builtin::string_insert: return t_prim(Prim::string_);
            case Builtin::string_erase: return t_prim(Prim::string_);
            case Builtin::vector_size: return t_i32();
            case Builtin::vector_clear: return t_void();
            case Builtin::vector_empty: return t_bool();
            case Builtin::vector_first: return kInvalidTypeId;
            case Builtin::vector_last: return kInvalidTypeId;
            case Builtin::vector_index_of: return t_prim(Prim::int64);
            case Builtin::vector_contains: return t_bool();
            case Builtin::vector_capacity: return t_i32();
            case Builtin::vector_reserve: return t_void();
            case Builtin::vector_insert: return t_void();
            case Builtin::vector_erase: return t_void();
            case Builtin::vector_shrink: return t_void();
            case Builtin::vector_reverse: return t_void();
            case Builtin::vector_swap: return t_void();
            case Builtin::vector_assign: return t_void();
            case Builtin::vector_fill: return t_void();
            case Builtin::span_data: return t_prim(Prim::int64);
            case Builtin::span_at: return kInvalidTypeId;      // 由 span 的元素类型给出
            case Builtin::vector_span: return kInvalidTypeId;  // 由 vector 的元素类型给出
            case Builtin::vector_sort: return t_void();
            case Builtin::runtime_debug_gc: return t_void();
            case Builtin::atomic_fetch_add:
            case Builtin::atomic_fetch_sub:
            case Builtin::atomic_fetch_and:
            case Builtin::atomic_fetch_or:
            case Builtin::atomic_fetch_xor:
            case Builtin::atomic_load: return t_prim(Prim::int64);
            case Builtin::atomic_exchange: return t_prim(Prim::int64);
            case Builtin::atomic_cas: return t_bool();
            case Builtin::thread_spawn: return t_prim(Prim::thread_);
            case Builtin::thread_id:
            case Builtin::thread_current_id: return t_prim(Prim::int64);
            case Builtin::thread_list:
            case Builtin::thread_name: return t_prim(Prim::string_);
            case Builtin::thread_set_name:
            case Builtin::thread_park:
            case Builtin::thread_unpark:
            case Builtin::thread_cancel:
            case Builtin::thread_blocking: return t_void();

            case Builtin::chan_len:
            case Builtin::chan_cap: return t_i32();
            case Builtin::map_size: return t_i32();
            case Builtin::map_contains: return t_bool();
            case Builtin::map_get_or: return kInvalidTypeId;
            case Builtin::map_erase: return t_void();
            case Builtin::map_clear: return t_void();
            case Builtin::map_empty: return t_bool();
            case Builtin::map_keys: return kInvalidTypeId;
            case Builtin::map_values: return kInvalidTypeId;
            case Builtin::set_size: return t_i32();
            case Builtin::set_empty: return t_bool();
            case Builtin::set_insert: return t_void();
            case Builtin::set_contains: return t_bool();
            case Builtin::set_erase: return t_void();
            case Builtin::set_clear: return t_void();
            case Builtin::set_values: return kInvalidTypeId;
            case Builtin::file_read_all: return t_prim(Prim::string_);
            case Builtin::fs_exists: return t_bool();
            case Builtin::fs_is_directory: return t_bool();
            case Builtin::fs_current_path: return t_prim(Prim::string_);
            case Builtin::fs_file_size: return t_prim(Prim::int64);
            case Builtin::fs_create_directory: return t_bool();
            case Builtin::fs_remove: return t_bool();
            case Builtin::fs_read_text: return t_prim(Prim::string_);
            case Builtin::fs_write_text: return t_bool();
            case Builtin::fs_read_dir: return t_vector_of(t_prim(Prim::string_));
            case Builtin::fs_read_lines: return t_vector_of(t_prim(Prim::string_));
            case Builtin::fs_append_text: return t_bool();
            case Builtin::fs_write_lines: return t_bool();
            case Builtin::fs_join: return t_prim(Prim::string_);
            case Builtin::fs_parent: return t_prim(Prim::string_);
            case Builtin::fs_filename: return t_prim(Prim::string_);
            case Builtin::fs_extension: return t_prim(Prim::string_);
            case Builtin::fs_stem: return t_prim(Prim::string_);
            case Builtin::fs_absolute: return t_prim(Prim::string_);
            case Builtin::fs_is_file: return t_bool();
            case Builtin::fs_relative: return t_prim(Prim::string_);
            case Builtin::fs_canonical: return t_prim(Prim::string_);
            case Builtin::fs_temp_directory: return t_prim(Prim::string_);
            case Builtin::fs_remove_all: return t_prim(Prim::int64);
            case Builtin::fs_copy_directory: return t_bool();
            case Builtin::fs_create_directories: return t_bool();
            case Builtin::fs_hard_link: return t_bool();
            case Builtin::fs_resize_file: return t_bool();
            case Builtin::fs_last_write_ms: return t_prim(Prim::int64);
            case Builtin::fs_is_symlink: return t_bool();
            case Builtin::fs_read_symlink: return t_prim(Prim::string_);
            case Builtin::fs_is_empty: return t_bool();
            case Builtin::fs_set_current_path: return t_bool();
            case Builtin::net_hostname: return t_prim(Prim::string_);
            case Builtin::net_resolve: return t_vector_of(t_prim(Prim::string_));
            case Builtin::net_tcp_connect: return t_prim(Prim::int64);
            case Builtin::net_tcp_listen: return t_prim(Prim::int64);
            case Builtin::net_tcp_accept: return t_prim(Prim::int64);
            case Builtin::net_tcp_send: return t_prim(Prim::int64);
            case Builtin::net_tcp_recv: return t_prim(Prim::string_);
            case Builtin::net_tcp_close: return t_bool();
            case Builtin::net_tcp_port: return t_prim(Prim::int64);
            case Builtin::net_poll: return t_vector_of(t_prim(Prim::int64));
            case Builtin::fs_rename: return t_bool();
            case Builtin::fs_copy_file: return t_bool();
            case Builtin::env_get: return t_prim(Prim::string_);
            case Builtin::env_names: return t_vector_of(t_prim(Prim::string_));
            case Builtin::env_remove: return t_bool();
            case Builtin::env_has: return t_bool();
            case Builtin::env_set: return t_bool();
            case Builtin::process_id: return t_prim(Prim::int64);
            case Builtin::process_sleep_ms: return t_void();
            case Builtin::time_now_ms: return t_prim(Prim::int64);
            case Builtin::time_unix_ms: return t_prim(Prim::int64);
            case Builtin::vector_resize:
            case Builtin::vector_pop:
            case Builtin::str_split_ws:
            case Builtin::string_split: {
                if (b == Builtin::str_split_ws || b == Builtin::string_split) {
                    TypeRef r{};
                    r.prim = Prim::vector_;
                    r.args = ast_.add_type_args(std::vector<TypeId>{t_prim(Prim::string_)});
                    return ast_.add_type(r);
                }
                return t_void();
            }
            case Builtin::chan_close:
            case Builtin::cv_wait:
            case Builtin::cv_notify_one:
            case Builtin::thread_join:
            case Builtin::thread_detach:
            case Builtin::atomic_store:
            case Builtin::atomic_wait:
            case Builtin::atomic_notify_one:
            case Builtin::atomic_notify_all:
            case Builtin::check_assert: return t_void();
            case Builtin::panic_fatal: return t_void();
            case Builtin::file_open: return t_prim(Prim::file_);
            case Builtin::mutex_new: return t_prim(Prim::mutex_);
            case Builtin::lock_new: return t_prim(Prim::lock_);
            default: return t_void();
        }
    }

    /// `T(...)`：按实参个数选构造；没有匹配且实参为 0 时走默认初始化。
    auto analyze_ctor_call(NodeId call, std::uint32_t tidx, const std::vector<NodeId>& cs)
        -> TypeId {
        const auto callee = cs[0];
        const auto argc = cs.size() - 1;
        // `Color(...)`：枚举没有构造函数。两个合法写法：`Color::red`（成员）与
        // `n as Color`（显式整数转换）——把它们写在诊断里，避免"到底该怎么写"的猜谜。
        if (result_.types[tidx].is_enum) {
            const auto en = ast_.name_text(result_.types[tidx].name);
            error_at(ErrCode::sema_call_non_function, call,
                     std::format("枚举 '{}' 没有构造函数：取成员写 `{}::成员名`，"
                                 "整数转枚举写 `n as {}`",
                                 en, en, en));
            for (std::size_t i = 1; i < cs.size(); ++i) (void)analyze_expr(cs[i], kInvalidTypeId);
            const auto t = t_user(tidx);
            ast_.node(call).type = t;
            return t;
        }
        const auto ctor = find_ctor(tidx, argc);
        if (ctor == kNoNode && argc != 0) {
            error_at(ErrCode::sema_arity_mismatch, call,
                     std::format("类型 '{}' 没有接受 {} 个实参的构造函数",
                                 ast_.name_text(result_.types[tidx].name), argc));
            for (std::size_t i = 1; i < cs.size(); ++i) (void)analyze_expr(cs[i], kInvalidTypeId);
        } else if (ctor != kNoNode) {
            result_.symbols[callee] = Symbol{SymKind::ctor, ctor};
            check_call_args(call, ctor, cs, true);
        } else {
            result_.symbols[callee] = Symbol{SymKind::ctor, kNoNode};
        }
        const auto t = t_user(tidx);
        ast_.node(call).type = t;
        return t;
    }

    /// 宿主句柄类型构造：std::mutex() / std::unique_lock(m)
    auto analyze_host_ctor(NodeId call, NodeId callee, const std::vector<NodeId>& cs) -> TypeId {
        const auto text = ast_.name_text(ast_.node(callee).a);
        Builtin bi = Builtin::none;
        if (text == "std::mutex") bi = Builtin::mutex_new;
        else if (text == "std::unique_lock" || text == "std::scoped_lock") bi = Builtin::lock_new;
        result_.symbols[callee] = Symbol{SymKind::builtin, static_cast<std::uint32_t>(bi)};
        const auto argc = cs.size() - 1;
        const std::size_t want = (bi == Builtin::mutex_new) ? 0 : 1;
        if (argc != want) {
            error_at(ErrCode::sema_arity_mismatch, call,
                     std::format("'{}' 需要 {} 个实参，实际 {}", text, want, argc));
        }
        for (std::size_t i = 1; i < cs.size(); ++i) (void)analyze_expr(cs[i], kInvalidTypeId);
        const auto t = builtin_type(bi);
        ast_.node(call).type = t;
        return t;
    }

    /// `p->m` 的接收者**静态类型**：`std::unique_ptr<T>` 取 `T`。
    /// `x.m` 原样返回；`->` 在语义上就是"先解引用再取成员"，但它不要求 unsafe
    /// （指针来自 unique_ptr，所有权已经由类型系统担保，§2.1/§22）。
    [[nodiscard]] auto receiver_type(NodeId member_node, TypeId lhs_type) const -> TypeId {
        if ((ast_.node(member_node).flags & kFlagArrowAccess) == 0) return lhs_type;
        const auto r = ast_.type(lhs_type);
        if (r.prim != Prim::unique_ptr_) return lhs_type;
        const auto args = ast_.type_args_at(r.args);
        return args.empty() ? lhs_type : args[0];
    }

    /// `obj.m(...)` / `Type.m(...)`：用户类型方法、静态构造、宿主句柄方法。
    auto analyze_member_call(NodeId call, NodeId callee, const std::vector<NodeId>& cs) -> TypeId {
        const auto mname = ast_.node(callee).a;
        const auto lhs = ast_.node(callee).first_child;
        const auto argc = cs.size() - 1;

        // 静态形式：std::fs::File.open(path)
        if (ast_.node(lhs).kind == NodeKind::name) {
            const auto ltext = ast_.name_text(ast_.node(lhs).a);
            if (ltext == "runtime" && ast_.name_text(mname) == "debug_gc") {
                // §5.2 唯一调试入口：runtime.debug_gc()（脚本侧没有手动 GC API）
                if (argc != 0) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "runtime.debug_gc() 不接受实参");
                }
                result_.symbols[callee] =
                    Symbol{SymKind::builtin, static_cast<std::uint32_t>(Builtin::runtime_debug_gc)};
                ast_.node(call).type = t_void();
                return kInvalidTypeId;
            }
            if (ltext == "std::fs::File" && ast_.name_text(mname) == "open") {
                result_.symbols[callee] =
                    Symbol{SymKind::builtin, static_cast<std::uint32_t>(Builtin::file_open)};
                if (argc != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call, "File.open 需要 1 个路径实参");
                }
                for (std::size_t i = 1; i < cs.size(); ++i) (void)analyze_expr(cs[i], t_prim(Prim::string_));
                const auto t = t_prim(Prim::file_);
                ast_.node(call).type = t;
                return t;
            }
        }

        const auto lt = receiver_type(callee, analyze_expr(lhs, kInvalidTypeId));
        if (ast_.type(lt).prim == Prim::host_object_) {
            // 宿主对象方法：`p.norm()` → 宿主侧 thunk（句柄作为隐藏的第一个实参）。
            // 同名方法可以有多个签名：按实参类型/个数据决议（drop_head = 1 跳过句柄）。
            const auto cls = std::string{ast_.name_text(ast_.type(lt).pointee)};
            const auto method = std::string{ast_.name_text(mname)};
            const auto qual = cls + "." + method;
            if (host_candidates(qual).empty()) {
                error_at(ErrCode::sema_unknown_identifier, callee,
                         std::format("宿主类型 '{}' 没有方法 '{}'", cls, method));
                return kInvalidTypeId;
            }
            std::vector<TypeId> ats{};
            ats.reserve(argc);
            for (std::size_t i = 0; i < argc; ++i) {
                ats.push_back(analyze_expr(cs[i + 1], kInvalidTypeId));
            }
            const auto* hs = choose_host_overload(call, cs, ats, 1, qual);
            if (hs == nullptr) return kInvalidTypeId;  // 个数不符，诊断已给
            check_host_args(call, cs, *hs, qual, ats, 1);
            result_.symbols[callee] = Symbol{SymKind::host, host_index(*hs, qual)};
            const auto t = host_result_type(*hs, call, qual);
            ast_.node(call).type = (t == kInvalidTypeId && hs->results.empty()) ? t_void() : t;
            return t;
        }
        if (const auto tidx = type_index_of(lt); tidx != kNoType) {
            auto md = choose_method_overload(call, tidx, mname, cs);
            if (md == kNoNode) {
                // UFCS 回退（§2.4 expressions.md）：`x.f(a)` 成员未命中 → 找 `f(x, a)`。
                if (auto uf = find_ufcs(mname, lt, cs); uf != kNoNode) {
                    result_.symbols[callee] = Symbol{SymKind::func, uf};
                    // UFCS 的实参序是 `(receiver, cs[1..])`，所以 check_call_args 那条
                    // 按 `cs[i+1]` 对齐的检查不适用；标量 out / inout 的写回目标必须
                    // 是裸变量这一点要在这里按同一套映射再查一遍。
                    const auto ufparams = param_nodes(uf);
                    for (std::size_t i = 0; i < ufparams.size(); ++i) {
                        const auto pass = ast_.node(ufparams[i]).pass;
                        if (pass != Pass::out && pass != Pass::inout) continue;
                        const auto pt = ast_.node(ufparams[i]).b;
                        if (pt == kInvalidTypeId || ast_.type(pt).prim == Prim::user) continue;
                        const auto arg = (i == 0) ? lhs
                                                  : (i < cs.size() ? cs[i] : kNoNode);
                        bool lvalue = arg != kNoNode && ast_.node(arg).kind == NodeKind::name;
                        if (lvalue) {
                            const auto s = result_.symbols[arg];
                            lvalue = (s.kind == SymKind::local || s.kind == SymKind::global) &&
                                     !s.is_const;
                        }
                        if (!lvalue) {
                            error_at(ErrCode::syn_bad_assignment_target,
                                     arg == kNoNode ? call : arg,
                                     std::format("标量 {} 实参必须是变量（局部/全局），"
                                                 "不能是字面量、成员访问或临时值",
                                                 pass == Pass::out ? "out" : "inout"));
                        }
                    }
                    const auto ret = ast_.node(uf).b;
                    ast_.node(call).type = ret;
                    return ast_.type(ret).prim == Prim::void_ ? kInvalidTypeId : ret;
                }
                error_at(ErrCode::sema_unknown_identifier, callee,
                         std::format("类型 '{}' 没有成员函数 '{}'", tname(t_user(tidx)),
                                     ast_.name_text(mname)));
                return kInvalidTypeId;
            }
            result_.symbols[callee] = Symbol{SymKind::method, md};
            check_call_args(call, md, cs, true);
            const auto ret = ast_.node(md).b;
            ast_.node(call).type = ret;
            return ast_.type(ret).prim == Prim::void_ ? kInvalidTypeId : ret;
        }

        if (auto bi = host_method(ast_.type(lt), ast_.name_text(mname)); bi) {
            result_.symbols[callee] = Symbol{SymKind::builtin, static_cast<std::uint32_t>(*bi)};
            const auto [lo, hi] = host_method_arity(*bi);
            if (argc < lo || argc > hi) {
                if (lo == hi) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("'{}.{}' 需要 {} 个实参，实际 {}", tname(lt),
                                         ast_.name_text(mname), lo, argc));
                } else {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("'{}.{}' 需要 {}..{} 个实参，实际 {}", tname(lt),
                                         ast_.name_text(mname), lo, hi, argc));
                }
            }
            // 裸 `()` 自身没有目标类型，由**元素类型**定型（optional 元素 = 空箱）：
            // push_back / fill / insert / assign 写的是 optional 元素槽（4 字节箱句柄），
            // 三者的值实参都要靠这条 hint 才能接受 `()`。其余位置仍按"无期望类型"
            // 分析，不改变既有的字面量/重载规则。
            const auto elem_value_hint = [&](std::size_t argi) -> TypeId {
                // sort 的比较器：给出 `(T, T) -> bool` 期望签名，泛型 lambda 的 `_`
                // 形参（`v.sort([](a: _, b: _) -> bool = ...)`）才能在这里定型。
                if (*bi == Builtin::vector_sort || *bi == Builtin::vector_stable_sort) {
                    if (argi != 1) return kInvalidTypeId;
                    const auto va = ast_.type_args_at(ast_.type(lt).args);
                    if (va.size() != 1) return kInvalidTypeId;
                    return make_function_type({va[0], va[0]}, t_bool());
                }
                std::size_t value_index = 0;
                switch (*bi) {
                    case Builtin::vector_push:
                    case Builtin::vector_fill: value_index = 1; break;
                    case Builtin::vector_insert:
                    case Builtin::vector_assign: value_index = 2; break;
                    default: return kInvalidTypeId;
                }
                if (argi != value_index) return kInvalidTypeId;
                const auto va = ast_.type_args_at(ast_.type(lt).args);
                if (va.size() != 1 || ast_.type(va[0]).prim != Prim::optional_) {
                    return kInvalidTypeId;
                }
                return va[0];
            };
            for (std::size_t i = 1; i < cs.size(); ++i) {
                (void)analyze_expr(cs[i], elem_value_hint(i));
            }
            // §2.9：cv.wait 的谓词在 lower 里是**直接 call**（重试循环内），没有闭包环境。
            if (*bi == Builtin::cv_wait && cs.size() > 2) {
                const auto& ps = result_.symbols[cs[2]];
                if (ps.kind == SymKind::func && has_captures(ps.index)) {
                    error_at(ErrCode::sema_closure_context, cs[2],
                             "cv.wait 的谓词不能是带捕获的闭包（谓词走直接调用，"
                             "不经过闭包环境；v0.1 边界）");
                }
            }
            if (*bi == Builtin::vector_sort && cs.size() > 1) {
                check_sort_comparator(call, cs[1], "sort");
                const auto vargs = ast_.type_args_at(ast_.type(lt).args);
                if (vargs.size() == 1 &&
                    !is_scalar_elem(ast_.type(vargs[0]).prim) &&
                    ast_.type(vargs[0]).prim != Prim::pair_ &&
                    ast_.type(vargs[0]).prim != Prim::string_) {
                    error_at(ErrCode::low_unsupported, call,
                             "v0.1 的 sort 只支持标量或 std::pair 元素");
                }
            }
            if (*bi == Builtin::vector_push && cs.size() > 1) {
                const auto vargs = ast_.type_args_at(ast_.type(lt).args);
                if (vargs.size() != 1) {
                    error_at(ErrCode::sema_type_mismatch, call,
                             std::format("'{}' 的元素类型不完整", tname(lt)));
                    return kInvalidTypeId;
                }
                // 四种元素：用户类型（逐元素构造/析构）、std::unique_ptr<T>（虚析构）、
                // 标量数值（直接存取，无构造/析构）、嵌套容器（内层 12 字节头）。
                // 第五种：`std::optional<T>`（元素槽 = 4 字节**箱句柄**，0 = 空箱；
                // 与 std::string 元素同一模式：元素是句柄值，不是对象本体）。
                // 嵌套容器只放行"内层元素没有析构责任"的形态（见下）：容器 buffer 在 v0.4
                // 只由 alloc 取出、没有 free 导入，所以内层析构不需要释放任何东西；
                // 但内层元素若有 dtor，销毁就得递归进两层，那套簿记还没做。
                if (const auto ep = ast_.type(vargs[0]).prim;
                    ep != Prim::user && ep != Prim::unique_ptr_ &&
                    ep != Prim::vector_ && ep != Prim::pair_ && ep != Prim::string_ &&
                    ep != Prim::optional_ && !is_scalar_elem(ep)) {
                    error_at(ErrCode::low_unsupported, call,
                             std::format("std::vector<T> 的元素类型 {} 暂不支持"
                                         "（用户类型 / unique_ptr / 数值标量 / 嵌套容器 / "
                                         "optional 之外，随 §17.2 交付）",
                                         tname(vargs[0])));
                    return kInvalidTypeId;
                }
                // optional 元素的载荷边界与 `optional<T>` 的装箱通道同源：
                // 只有能装进 16 字节箱的标量 / string / 指针（is_optional_payload），
                // 或 @managed（句柄本身即值、不装箱）可以当元素。用户值类型 / 容器的
                // optional 还没有"箱里怎么放"的约定，明确拒绝而不是写出半套表示。
                if (ast_.type(vargs[0]).prim == Prim::optional_) {
                    const auto oa = ast_.type_args_at(ast_.type(vargs[0]).args);
                    const bool payload_ok =
                        oa.size() == 1 &&
                        (is_optional_payload(ast_.type(oa[0])) ||
                         (ast_.type(oa[0]).prim == Prim::user && is_managed_type(oa[0])));
                    if (!payload_ok) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("std::vector<{}> 暂不支持：optional 的载荷目前"
                                             "只能是标量 / std::string / 指针 / @managed",
                                             tname(vargs[0])));
                        return kInvalidTypeId;
                    }
                }
                if (ast_.type(vargs[0]).prim == Prim::vector_) {
                    // 往里走到最内层：中间只能是容器，最内层必须是数值标量
                    auto cur = vargs[0];
                    bool inner_ok = false;
                    for (int depth = 0; depth < 8; ++depth) {
                        const auto p = ast_.type(cur).prim;
                        if (is_scalar_elem(p)) {
                            inner_ok = true;
                            break;
                        }
                        if (p != Prim::vector_) break;
                        const auto a = ast_.type_args_at(ast_.type(cur).args);
                        if (a.size() != 1) break;
                        cur = a[0];
                    }
                    if (!inner_ok) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("容器套容器目前只支持最内层元素是数值标量"
                                             "（{} 的内层元素带析构责任，递归销毁尚未实现）",
                                             tname(vargs[0])));
                        return kInvalidTypeId;
                    }
                    if (ast_.type(ast_.node(cs[1]).type).prim != Prim::vector_) {
                        error_at(ErrCode::sema_type_mismatch, cs[1],
                                 std::format("push_back 需要 {}，实际 {}", tname(vargs[0]),
                                             tname(ast_.node(cs[1]).type)));
                        return kInvalidTypeId;
                    }
                }
                if (ast_.type(vargs[0]).prim == Prim::unique_ptr_ &&
                    ast_.type(ast_.node(cs[1]).type).prim != Prim::unique_ptr_) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("push_back 需要 {}，实际 {}", tname(vargs[0]),
                                         tname(ast_.node(cs[1]).type)));
                    return kInvalidTypeId;
                }
                const auto at = ast_.node(cs[1]).type;
                if (at != kInvalidTypeId && !assignable(vargs[0], at)) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("push_back 需要 {}，实际 {}",
                                         tname(vargs[0]), tname(at)));
                }
            }
            // 整段填值类算法（fill / insert / assign）的运行时值通道是**裸 i64**
            // （运行时只按位写 esize 字节，见 lower 的 vector_fill 等）。optional
            // 元素的元素槽是 4 字节**箱句柄**，所以 lowering 在调用运行时之前把
            // 值实参走 lower_value_as 装箱（裸 T → optional_new 箱、现成 optional
            // → 句柄、`()` → 0），与 push_back / `v[i] = 值` 同一条通路。
            // 这里只保留**确实无法装箱**的形态（载荷没有 16 字节箱表示）的拒绝。
            if (*bi == Builtin::vector_fill || *bi == Builtin::vector_insert ||
                *bi == Builtin::vector_assign) {
                const auto vargs = ast_.type_args_at(ast_.type(lt).args);
                if (vargs.size() == 1 && ast_.type(vargs[0]).prim == Prim::optional_) {
                    const auto oa = ast_.type_args_at(ast_.type(vargs[0]).args);
                    const bool boxable =
                        oa.size() == 1 &&
                        (is_optional_payload(ast_.type(oa[0])) ||
                         (ast_.type(oa[0]).prim == Prim::user && is_managed_type(oa[0])));
                    if (!boxable) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("'{}.{}' 不支持 {}：optional 的载荷目前"
                                             "只能是标量 / std::string / 指针 / @managed"
                                             "（没有 16 字节箱表示）",
                                             tname(lt), ast_.name_text(mname), tname(lt)));
                        return kInvalidTypeId;
                    }
                    // 值实参类型检查：允许同型 optional<T>、裸 T（装箱）与 `()`。
                    const std::size_t vi =
                        (*bi == Builtin::vector_fill) ? 1u : 2u;
                    if (cs.size() > vi) {
                        const auto at = ast_.node(cs[vi]).type;
                        if (at != kInvalidTypeId && !assignable(vargs[0], at)) {
                            error_at(ErrCode::sema_type_mismatch, cs[vi],
                                     std::format("'{}.{}' 的值实参需要 {} 或 {}，实际 {}",
                                                 tname(lt), ast_.name_text(mname),
                                                 tname(vargs[0]),
                                                 tname(oa.empty() ? vargs[0] : oa[0]),
                                                 tname(at)));
                        }
                    }
                }
            }
            // expected 的 value()/error() 返回类型来自泛型实参，不能只查 Builtin
            TypeId t = kInvalidTypeId;
            if (*bi == Builtin::expected_value || *bi == Builtin::expected_error) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) {
                    t = (*bi == Builtin::expected_value) ? args[0] : args[1];
                }
            } else if (*bi == Builtin::expected_value_or) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) t = args[0];
            } else if (*bi == Builtin::expected_error_or) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) t = args[1];
            } else if (*bi == Builtin::optional_value_or || *bi == Builtin::optional_value) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 1) t = args[0];
            } else if (*bi == Builtin::vector_first || *bi == Builtin::vector_last) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 1) t = args[0];
            } else if (*bi == Builtin::vector_span) {
                // `v.span()`：结果类型由 vector 元素给出；元素必须是标量
                // （用户类型/嵌套容器没有可跨边界的定宽元素表示）。
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() != 1) {
                    error_at(ErrCode::sema_type_mismatch, call,
                             std::format("'{}' 的泛型实参不完整", tname(lt)));
                    return kInvalidTypeId;
                }
                if (!is_span_elem(args[0])) {
                    error_at(ErrCode::low_unsupported, call,
                             std::format("std::span<T> 目前只支持标量元素"
                                         "（i64/f64/i32/byte 等），实际 {}",
                                         tname(args[0])));
                    return kInvalidTypeId;
                }
                t = t_span_of(args[0]);
            } else if (*bi == Builtin::span_at) {
                // `s.at(i)`：返回元素类型；下标必须是整数（与 `s[i]` 同一规则）。
                const auto elem = span_elem_of(lt);
                if (elem == kInvalidTypeId) {
                    error_at(ErrCode::sema_type_mismatch, call,
                             std::format("'{}' 的泛型实参不完整", tname(lt)));
                    return kInvalidTypeId;
                }
                if (cs.size() > 1) {
                    const auto it = ast_.node(cs[1]).type;
                    if (it != kInvalidTypeId && !is_integer_type(it)) {
                        error_at(ErrCode::sema_type_mismatch, cs[1],
                                 std::format("下标必须是整数，实际 {}", tname(it)));
                    }
                }
                t = elem;
            } else if (*bi == Builtin::map_get_or) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) t = args[1];
            } else if (*bi == Builtin::set_values) {
                // 元素类型跟随集合元素：set<i64> → vector<i64>、set<f64> → vector<f64>
                // （运行时按 8 字节存放；f64 元素存的就是位型，2026-11-26 修）。
                const auto sargs = ast_.type_args_at(ast_.type(lt).args);
                auto elem_t = t_prim(Prim::int64);
                if (sargs.size() == 1 && ast_.type(sargs[0]).prim == Prim::float64) {
                    elem_t = sargs[0];
                }
                TypeRef vr{};
                vr.prim = Prim::vector_;
                vr.args = ast_.add_type_args(std::vector<TypeId>{elem_t});
                t = ast_.add_type(vr);
            } else if (*bi == Builtin::map_keys) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) {
                    TypeRef vr{};
                    vr.prim = Prim::vector_;
                    vr.args = ast_.add_type_args(std::vector<TypeId>{args[0]});
                    t = ast_.add_type(vr);
                }
            } else if (*bi == Builtin::map_values) {
                const auto args = ast_.type_args_at(ast_.type(lt).args);
                if (args.size() == 2) {
                    TypeRef vr{};
                    vr.prim = Prim::vector_;
                    vr.args = ast_.add_type_args(std::vector<TypeId>{args[1]});
                    t = ast_.add_type(vr);
                }
            } else {
                t = builtin_type(*bi);
            }
            if (t == kInvalidTypeId) {
                error_at(ErrCode::sema_type_mismatch, call,
                         std::format("'{}' 的泛型实参不完整", tname(lt)));
                return kInvalidTypeId;
            }
            ast_.node(call).type = t;
            return ast_.type(t).prim == Prim::void_ ? kInvalidTypeId : t;
        }

        error_at(ErrCode::sema_unknown_identifier, callee,
                 std::format("'{}' 没有成员函数 '{}'", tname(lt), ast_.name_text(mname)));
        return kInvalidTypeId;
    }

    /// 自由函数形式的容器算法：取第一个实参的 vector 元素类型。
    /// 不是 vector / 泛型实参不完整时当场报错并返回 kInvalidTypeId。
    [[nodiscard]] auto algo_vec_elem(NodeId call, NodeId vec_expr, std::string_view api) -> TypeId {
        const auto vt = analyze_expr(vec_expr, kInvalidTypeId);
        if (vt == kInvalidTypeId) return kInvalidTypeId;
        if (ast_.type(vt).prim != Prim::vector_) {
            error_at(ErrCode::sema_type_mismatch, vec_expr,
                     std::format("{} 的第一个实参必须是 std::vector<T>，实际 {}", api,
                                 tname(vt)));
            return kInvalidTypeId;
        }
        const auto vargs = ast_.type_args_at(ast_.type(vt).args);
        if (vargs.size() != 1) {
            error_at(ErrCode::sema_type_mismatch, call,
                     std::format("'{}' 的元素类型不完整", tname(vt)));
            return kInvalidTypeId;
        }
        return vargs[0];
    }

    /// 元素能否用于"按值比较"的算法：数值标量 / 布尔（可选 string）。
    [[nodiscard]] auto algo_elem_ok(TypeId elem, bool allow_string) const -> bool {
        if (elem == kInvalidTypeId) return false;
        const auto p = ast_.type(elem).prim;
        if (is_scalar_elem(p)) return true;
        return allow_string && p == Prim::string_;
    }

    /// 比较器校验：无捕获 lambda / 函数名，且必须是 `(T, T) -> bool`。
    /// sort / stable_sort 共用（lower 里都是**直接 call**，没有闭包环境可设）。
    void check_sort_comparator(NodeId call, NodeId cmp_expr, std::string_view api) {
        const auto& asy = result_.symbols[cmp_expr];
        if (asy.kind != SymKind::func) {
            error_at(ErrCode::sema_type_mismatch, cmp_expr,
                     std::format("{} 的比较器必须是无捕获 lambda（[](a, b) -> bool = {{ ... }})"
                                 "或函数名",
                                 api));
            return;
        }
        if (has_captures(asy.index)) {
            error_at(ErrCode::sema_closure_context, cmp_expr,
                     std::format("{} 的比较器不能是带捕获的闭包（比较器走直接调用，"
                                 "不经过闭包环境；v0.1 边界）",
                                 api));
            return;
        }
        for (const auto& fi : result_.funcs) {
            if (fi.decl != asy.index) continue;
            if (ast_.type(fi.return_type).prim != Prim::bool_ || fi.param_count != 2) {
                error_at(ErrCode::sema_type_mismatch, cmp_expr,
                         std::format("{} 的比较器必须是 (T, T) -> bool（两个参数、返回 bool）",
                                     api));
            }
            break;
        }
        (void)call;
    }

    auto analyze_builtin_call(NodeId call, Builtin bi, const std::vector<NodeId>& cs,
                              TypeId expected = kInvalidTypeId) -> TypeId {
        auto& n = ast_.node(call);
        result_.symbols[n.first_child] = Symbol{SymKind::builtin, static_cast<std::uint32_t>(bi)};
        switch (bi) {
            case Builtin::format_call: {
                if (cs.size() < 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::format 至少需要一个格式串");
                    return kInvalidTypeId;
                }
                const auto fmt = cs[1];
                if (ast_.node(fmt).kind != NodeKind::string_lit) {
                    error_at(ErrCode::sema_type_mismatch, fmt,
                             "std::format 的格式串必须是字符串字面量");
                }
                for (std::size_t i = 2; i < cs.size(); ++i) {
                    const auto at = analyze_expr(cs[i], kInvalidTypeId);
                    // 枚举在 std::format 里没有"名字 or 整数"的既定语义：明确拒绝并给
                    // 两条改写路径，而不是让 lowering 落到通用错误上（那里不知道类型）。
                    if (at != kInvalidTypeId && ast_.type(at).prim == Prim::enum_) {
                        error_at(ErrCode::low_unsupported, cs[i],
                                 "std::format 不支持枚举实参：要名字用 std::println 直接"
                                 "打印，要整数写 `x as int`");
                    }
                }
                return t_prim(Prim::string_);
            }
            case Builtin::println:
            case Builtin::print: {
                // 第一个实参必须是字符串字面量（格式串），其余任意标量
                if (cs.size() < 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "println/print 至少需要一个格式串");
                    return kInvalidTypeId;
                }
                const auto fmt = cs[1];
                if (ast_.node(fmt).kind != NodeKind::string_lit &&
                    ast_.node(fmt).kind != NodeKind::interp_string) {
                    error_at(ErrCode::sema_type_mismatch, fmt,
                             "v0.1 的 println 只接受字符串字面量作为格式串");
                } else if (ast_.node(fmt).kind == NodeKind::interp_string) {
                    // 插值串本身要过一遍分析，否则里面的表达式没有类型信息
                    (void)analyze_expr(fmt, kInvalidTypeId);
                }
                for (std::size_t i = 2; i < cs.size(); ++i) {
                    const auto t = analyze_expr(cs[i], kInvalidTypeId);
                    if (t != kInvalidTypeId && !is_numeric(ast_.type(t)) &&
                        ast_.type(t).prim != Prim::bool_ && ast_.type(t).prim != Prim::string_ &&
                        ast_.type(t).prim != Prim::enum_) {
                        error_at(ErrCode::sema_type_mismatch, cs[i],
                                 "println 的参数必须是标量或字符串（枚举按成员名打印）");
                    }
                }
                return kInvalidTypeId;
            }
            case Builtin::thread_current_id: {
                // 自由函数形式：结果类型必须在这里给（`builtin_type` 只管成员调用路径）。
                n.type = t_prim(Prim::int64);
                return n.type;
            }
            case Builtin::thread_list: {
                n.type = t_prim(Prim::string_);
                return n.type;
            }
            case Builtin::sqrt_f64: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::sqrt 需要 1 个实参");
                    return t_prim(Prim::float64);
                }
                (void)analyze_expr(cs[1], t_prim(Prim::float64));
                n.type = t_prim(Prim::float64);
                return n.type;
            }
            case Builtin::min_value:
            case Builtin::max_value: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::min/std::max 需要 2 个实参");
                    n.type = t_i32();
                    return n.type;
                }
                const auto ta = analyze_expr(cs[1], kInvalidTypeId);
                const auto tb = analyze_expr(cs[2], ta);
                if (ta != kInvalidTypeId && !is_numeric(ast_.type(ta))) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             "std::min/std::max 的实参必须是数字");
                }
                (void)tb;
                n.type = ta;
                return n.type;
            }
            case Builtin::abs_value: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::abs 需要 1 个实参");
                    n.type = t_i32();
                    return n.type;
                }
                const auto ta = analyze_expr(cs[1], kInvalidTypeId);
                if (ta != kInvalidTypeId && !is_numeric(ast_.type(ta))) {
                    error_at(ErrCode::sema_type_mismatch, cs[1], "std::abs 的实参必须是数字");
                }
                n.type = ta;
                return n.type;
            }
            case Builtin::unchecked_cmp_less:
            case Builtin::unchecked_cmp_greater: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call, "unchecked_cmp_* 需要 2 个实参");
                    n.type = t_bool();
                    return n.type;
                }
                const auto ta = analyze_expr(cs[1], kInvalidTypeId);
                (void)analyze_expr(cs[2], ta);
                if (ta != kInvalidTypeId && !is_numeric(ast_.type(ta))) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             "unchecked_cmp_* 的实参必须是数字");
                }
                n.type = t_bool();
                return n.type;
            }
            case Builtin::unchecked_div: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call, "unchecked_div 需要 2 个实参");
                    n.type = t_i32();
                    return n.type;
                }
                const auto ta = analyze_expr(cs[1], kInvalidTypeId);
                (void)analyze_expr(cs[2], ta);
                n.type = ta;
                return n.type;
            }
            case Builtin::to_f64: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::to_f64 需要 1 个实参");
                    n.type = t_prim(Prim::float64);
                    return n.type;
                }
                const auto at = analyze_expr(cs[1], t_prim(Prim::string_));
                if (at != kInvalidTypeId && ast_.type(at).prim != Prim::string_) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             "std::to_f64 的实参必须是字符串");
                }
                n.type = t_prim(Prim::float64);
                return n.type;
            }
            case Builtin::to_i64: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::to_i64 需要 1 个实参");
                    n.type = t_prim(Prim::int64);
                    return n.type;
                }
                const auto at = analyze_expr(cs[1], t_prim(Prim::string_));
                if (at != kInvalidTypeId && ast_.type(at).prim != Prim::string_) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             "std::to_i64 的实参必须是字符串");
                }
                n.type = t_prim(Prim::int64);
                return n.type;
            }
            case Builtin::to_string: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::to_string 需要 1 个实参");
                    n.type = t_prim(Prim::string_);
                    return n.type;
                }
                const auto at = analyze_expr(cs[1], kInvalidTypeId);
                if (at != kInvalidTypeId) {
                    const auto p = ast_.type(at).prim;
                    const bool ok = p == Prim::string_ || p == Prim::bool_ || is_numeric(ast_.type(at));
                    if (!ok) {
                        error_at(ErrCode::sema_type_mismatch, cs[1],
                                 "std::to_string 的参数必须是数字、布尔或字符串");
                    }
                }
                n.type = t_prim(Prim::string_);
                return n.type;
            }
            case Builtin::rethrow_ref: {
                // `rethrow()`：保留原异常对象与身份，不产生拷贝（§23.1）
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call, "rethrow() 不接受实参");
                }
                n.type = t_prim(Prim::void_);
                return kInvalidTypeId;
            }
            case Builtin::make_unexpected: {
                // `std::unexpected(e)`（§23.5）：载荷类型由上下文（expected<T, E> 的 E）给出
                TypeId payload = kInvalidTypeId;
                if (expected != kInvalidTypeId && ast_.type(expected).prim == Prim::expected_) {
                    const auto args = ast_.type_args_at(ast_.type(expected).args);
                    if (args.size() == 2) payload = args[1];
                }
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call, "std::unexpected 需要 1 个实参");
                    return kInvalidTypeId;
                }
                const auto at = analyze_expr(cs[1], payload);
                // 兼容 v0.22：`std::error` 当时就是 message 字符串的别名，所以
                // `std::unexpected("bad")`（E = std::error）必须继续可用。
                // lowering 在装箱前会补一个 {code:0, category:"user", message:"bad"} 的对象 ——
                // 这是**唯一**允许 string 隐式变成 std::error 的位置（其它位置请写
                // `std::error{ .message = ... }`，免得"字符串句柄当 error 句柄"静默串型）。
                const bool legacy_error_message =
                    payload != kInvalidTypeId && at != kInvalidTypeId &&
                    ast_.type(payload).prim == Prim::error_ &&
                    ast_.type(at).prim == Prim::string_;
                if (payload != kInvalidTypeId && at != kInvalidTypeId &&
                    !legacy_error_message && !assignable(payload, at)) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("unexpected 的载荷应为 {}，实际 {}", tname(payload),
                                         tname(at)));
                }
                TypeRef r{};
                r.prim = Prim::unexpected_;
                r.pointee = payload != kInvalidTypeId ? payload : at;
                n.type = ast_.add_type(r);
                return n.type;
            }
            case Builtin::thread_spawn: {
                // `thread::spawn(f, args...)`：第一个实参是**函数名**（不是函数值），
                // 其余实参在进入新执行体后交给 f。
                if (cs.size() < 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "thread::spawn 至少需要 1 个实参（要运行的函数）");
                } else {
                    const auto fref = cs[1];
                    if (ast_.node(fref).kind != NodeKind::name) {
                        error_at(ErrCode::sema_type_mismatch, fref,
                                 "thread::spawn 的第一个实参必须是函数名（v0.3 不支持函数值）");
                    } else {
                        (void)analyze_expr(fref, kInvalidTypeId);
                        if (result_.symbols[fref].kind != SymKind::func) {
                            error_at(ErrCode::sema_type_mismatch, fref,
                                     "thread::spawn 的第一个实参必须是已声明的函数");
                        } else if (has_scalar_inout_params(result_.symbols[fref].index)) {
                            // 新执行体没有"调用方局部"这层关系：inout 的写回无处可去。
                            error_at(ErrCode::low_unsupported, fref,
                                     "thread::spawn 的入口不能有标量 inout 参数"
                                     "（跨执行体没有调用方局部可写回）");
                        } else if (has_captures(result_.symbols[fref].index)) {
                            // 新执行体按函数索引直接进入，没有创建点的闭包环境。
                            error_at(ErrCode::sema_closure_context, fref,
                                     "thread::spawn 的入口不能是带捕获的闭包"
                                     "（新执行体没有闭包环境；v0.1 边界）");
                        }
                    }
                    for (std::size_t i = 2; i < cs.size(); ++i) {
                        (void)analyze_expr(cs[i], kInvalidTypeId);
                    }
                }
                n.type = t_prim(Prim::thread_);
                return n.type;
            }
            case Builtin::check_assert: {
                // `check(cond, msg)`：断言不参与逐字节输出比对，失败即"消息 + 陷阱"。
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call, "check 需要 2 个实参");
                } else {
                    const auto c = analyze_expr(cs[1], t_bool());
                    if (c != kInvalidTypeId && ast_.type(c).prim != Prim::bool_) {
                        error_at(ErrCode::sema_type_mismatch, cs[1], "check 的条件必须是 bool");
                    }
                    (void)analyze_expr(cs[2], t_prim(Prim::string_));
                }
                return kInvalidTypeId;
            }
            case Builtin::timer_after: {
                // `std::after(ms)`（select 超时）：结果是 chan<i64>，到点后可接收一次。
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::after 需要 1 个毫秒实参");
                    return kInvalidTypeId;
                }
                const auto t = analyze_expr(cs[1], t_i32());
                if (t != kInvalidTypeId && !is_integer(ast_.type(t))) {
                    error_at(ErrCode::sema_type_mismatch, cs[1],
                             std::format("std::after 的毫秒数必须是整数，实际 {}", tname(t)));
                }
                TypeRef r{};
                r.prim = Prim::chan_;
                r.args = ast_.add_type_args(std::vector<TypeId>{t_prim(Prim::int64)});
                n.type = ast_.add_type(r);
                return n.type;
            }
            case Builtin::atomic_fetch_add:
            case Builtin::atomic_load:
            case Builtin::atomic_store:
            case Builtin::atomic_wait:
            case Builtin::atomic_notify_one:
            case Builtin::atomic_notify_all:
            case Builtin::cv_wait:
            case Builtin::cv_notify_one:
            case Builtin::thread_join:
            case Builtin::thread_cancel:
            case Builtin::thread_blocking:
            case Builtin::chan_close:
            case Builtin::chan_len:
            case Builtin::chan_cap:
                // 这些只以成员调用形式出现，走到这里说明被当成了自由函数
                error_at(ErrCode::sema_call_non_function, call,
                         "该内建只能以成员调用形式使用（obj.method(...)）");
                return kInvalidTypeId;
            case Builtin::none: break;
            case Builtin::time_unix_ms: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::time_unix_ms 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::int64);
            }
            case Builtin::time_now_ms: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::time_now_ms 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::int64);
            }
            case Builtin::process_sleep_ms: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::process_sleep_ms 需要 1 个毫秒实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::int64));
                return t_void();
            }
            case Builtin::process_id: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::process_id 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::int64);
            }
            case Builtin::env_has: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::env_has 需要 1 个变量名实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::env_remove: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::env_remove 需要 1 个变量名实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::env_names: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::env_names 不接受实参");
                    return kInvalidTypeId;
                }
                return t_vector_of(t_prim(Prim::string_));
            }
            case Builtin::env_set: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::env_set 需要 变量名 + 值 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::env_get: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::env_get 需要 1 个变量名实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_copy_file: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_copy_file 需要 from + to 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_write_lines: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_write_lines 需要 路径 + vector<string> 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_vector_of(t_prim(Prim::string_)));
                return t_bool();
            }
            case Builtin::fs_append_text: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_append_text 需要 路径 + 文本 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_read_lines: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_read_lines 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_vector_of(t_prim(Prim::string_));
            }
            case Builtin::fs_read_dir: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_read_dir 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_vector_of(t_prim(Prim::string_));
            }
            case Builtin::net_hostname: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_hostname 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::string_);
            }
            case Builtin::net_resolve: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_resolve 需要 1 个主机名实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_vector_of(t_prim(Prim::string_));
            }
            case Builtin::net_tcp_connect:
            case Builtin::net_tcp_listen: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_tcp_connect/listen 需要 host + port 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::int64));
                return t_prim(Prim::int64);
            }
            case Builtin::net_tcp_accept:
            case Builtin::net_tcp_port: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_tcp_accept/port 需要 1 个句柄实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::int64));
                return t_prim(Prim::int64);
            }
            case Builtin::net_tcp_close: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_tcp_close 需要 1 个句柄实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::int64));
                return t_bool();
            }
            case Builtin::net_tcp_send: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_tcp_send 需要 fd + text 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::int64));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_prim(Prim::int64);
            }
            case Builtin::net_tcp_recv: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_tcp_recv 需要 fd + max_bytes 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::int64));
                (void)analyze_expr(cs[2], t_prim(Prim::int64));
                return t_prim(Prim::string_);
            }
            case Builtin::net_poll: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::net_poll 需要 fds + timeout_ms 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_vector_of(t_prim(Prim::int64)));
                (void)analyze_expr(cs[2], t_prim(Prim::int64));
                return t_vector_of(t_prim(Prim::int64));
            }
            case Builtin::fs_set_current_path: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_set_current_path 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_is_empty: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_is_empty 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_read_symlink: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_read_symlink 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_is_symlink: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_is_symlink 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_last_write_ms: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_last_write_ms 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::int64);
            }
            case Builtin::fs_resize_file: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_resize_file 需要 path + size 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::int64));
                return t_bool();
            }
            case Builtin::fs_hard_link: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_hard_link 需要 from + to 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_create_directories: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_create_directories 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_copy_directory: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_copy_directory 需要 from + to 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_remove_all: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_remove_all 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::int64);
            }
            case Builtin::fs_temp_directory: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_temp_directory 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::string_);
            }
            case Builtin::fs_canonical: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_canonical 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_relative: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_relative 需要 path + base 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_is_file: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_is_file 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_absolute: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_absolute 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_stem: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_stem 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_extension: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_extension 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_filename: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_filename 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_parent: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_parent 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_join: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_join 需要 2 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_rename: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_rename 需要 from + to 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_write_text: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_write_text 需要 路径 + 文本 两个实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                (void)analyze_expr(cs[2], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_read_text: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_read_text 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::string_);
            }
            case Builtin::fs_remove: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_remove 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_create_directory: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_create_directory 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_file_size: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_file_size 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_prim(Prim::int64);
            }
            case Builtin::fs_current_path: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_current_path 不接受实参");
                    return kInvalidTypeId;
                }
                return t_prim(Prim::string_);
            }
            case Builtin::fs_is_directory: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_is_directory 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::fs_exists: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::fs_exists 需要 1 个路径实参");
                    return kInvalidTypeId;
                }
                (void)analyze_expr(cs[1], t_prim(Prim::string_));
                return t_bool();
            }
            case Builtin::runtime_debug_gc: {
                if (cs.size() != 1) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("'{}' 不接受实参", ast_.name_text(ast_.node(cs[0]).a)));
                }
                n.type = t_void();
                return kInvalidTypeId;
            }
            // —— §8：vector 算法的自由函数形态（容器作为第一个实参）——
            case Builtin::vector_sort:
            case Builtin::vector_stable_sort: {
                const bool stable = bi == Builtin::vector_stable_sort;
                const std::string_view api = stable ? "std::stable_sort" : "std::sort";
                if (cs.size() < 2 || cs.size() > 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("{} 需要 1..2 个实参（vector[, cmp]）", api));
                    return kInvalidTypeId;
                }
                // 实参先全部分析（lambda 比较器要先完成提升），再校验比较器。
                const auto elem = algo_vec_elem(call, cs[1], api);
                if (cs.size() == 3) {
                    // 比较器带期望签名：泛型 lambda（`(a: _, b: _) -> bool`）靠它定型。
                    const auto cmp_t = elem != kInvalidTypeId
                                           ? make_function_type({elem, elem}, t_bool())
                                           : kInvalidTypeId;
                    (void)analyze_expr(cs[2], cmp_t);
                    check_sort_comparator(call, cs[2], api);
                }
                if (elem != kInvalidTypeId) {
                    const auto ep = ast_.type(elem).prim;
                    if (!is_scalar_elem(ep) && ep != Prim::string_ && ep != Prim::pair_) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("{} 只支持标量 / std::string / std::pair 元素", api));
                    }
                }
                n.type = t_void();
                return kInvalidTypeId;
            }
            case Builtin::vector_reverse:
            case Builtin::vector_fill: {
                const bool fill = bi == Builtin::vector_fill;
                const std::string_view api = fill ? "std::fill" : "std::reverse";
                const std::size_t want = fill ? 3 : 2;
                if (cs.size() != want) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("{} 需要 {} 个实参（vector{})", api, want - 1,
                                         fill ? ", value" : ""));
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], api);
                if (fill && elem != kInvalidTypeId) {
                    // optional 元素：lowering 在调用 vector_fill 之前把值实参装箱
                    // （裸 T → 箱句柄、现成 optional → 句柄、`()` → 0）。
                    // 只有"载荷没有 16 字节箱表示"的形态仍然拒绝。
                    if (ast_.type(elem).prim == Prim::optional_) {
                        const auto oa = ast_.type_args_at(ast_.type(elem).args);
                        const bool boxable =
                            oa.size() == 1 &&
                            (is_optional_payload(ast_.type(oa[0])) ||
                             (ast_.type(oa[0]).prim == Prim::user && is_managed_type(oa[0])));
                        if (!boxable) {
                            error_at(ErrCode::low_unsupported, call,
                                     std::format("std::fill 不支持 {}：optional 的载荷目前"
                                                 "只能是标量 / std::string / 指针 / @managed"
                                                 "（没有 16 字节箱表示）",
                                                 tname(elem)));
                        }
                    }
                    // 值实参按元素类型检查（与 `v.fill(x)` 同一条规则）
                    (void)analyze_expr(cs[2], elem);
                    const auto at = ast_.node(cs[2]).type;
                    if (at != kInvalidTypeId && !assignable(elem, at)) {
                        error_at(ErrCode::sema_type_mismatch, cs[2],
                                 std::format("std::fill 的值实参需要 {}，实际 {}", tname(elem),
                                             tname(at)));
                    }
                }
                n.type = t_void();
                return kInvalidTypeId;
            }
            case Builtin::vector_unique: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::unique 需要 1 个实参（vector）");
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], "std::unique");
                if (!algo_elem_ok(elem, /*allow_string=*/true)) {
                    if (elem != kInvalidTypeId) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("std::unique 只支持数值 / 布尔 / 字符串元素，实际 {}",
                                             tname(elem)));
                    }
                }
                n.type = t_prim(Prim::int64);
                return n.type;
            }
            case Builtin::vector_find:
            case Builtin::vector_count: {
                const bool find = bi == Builtin::vector_find;
                const std::string_view api = find ? "std::find" : "std::count";
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("{} 需要 2 个实参（vector, value）", api));
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], api);
                if (elem != kInvalidTypeId) {
                    if (!algo_elem_ok(elem, /*allow_string=*/true)) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("{} 只支持数值 / 布尔 / 字符串元素，实际 {}", api,
                                             tname(elem)));
                    }
                    (void)analyze_expr(cs[2], elem);  // 期望类型只用于引导字面量
                    // analyze_expr 的"期望类型"不强制（字面量可以不理它），所以再做一次
                    // 可赋值性检查：`std::find(v_i64, "x")` 必须在编译期拒绝，不能把
                    // 字符串句柄当整数去比。
                    const auto at = ast_.node(cs[2]).type;
                    if (at != kInvalidTypeId && !assignable(elem, at)) {
                        error_at(ErrCode::sema_type_mismatch, cs[2],
                                 std::format("{} 的值实参需要 {}，实际 {}", api, tname(elem),
                                             tname(at)));
                    }
                }
                // find 的载荷是**下标**（optional<i64>），不是元素值：调用方拿它去
                // 下标访问/切片，比拿元素副本更通用（元素类型不必可比较装箱）。
                n.type = find ? t_optional_of(t_prim(Prim::int64)) : t_prim(Prim::int64);
                return n.type;
            }
            case Builtin::vector_sum: {
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::sum 需要 1 个实参（vector）");
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], "std::sum");
                if (elem != kInvalidTypeId) {
                    if (!is_numeric(ast_.type(elem))) {
                        error_at(ErrCode::sema_type_mismatch, call,
                                 std::format("std::sum 需要数值元素（整数或浮点），实际 {}",
                                             tname(elem)));
                        n.type = t_prim(Prim::int64);
                        return n.type;
                    }
                }
                // 累加结果的类型跟随元素类型（i64 → i64、f64 → f64）
                n.type = elem != kInvalidTypeId ? elem : t_prim(Prim::int64);
                return n.type;
            }
            case Builtin::vector_min_element:
            case Builtin::vector_max_element: {
                const bool want_max = bi == Builtin::vector_max_element;
                const std::string_view api = want_max ? "std::max_element" : "std::min_element";
                if (cs.size() != 2) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("{} 需要 1 个实参（vector）", api));
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], api);
                if (elem != kInvalidTypeId) {
                    const auto ep = ast_.type(elem).prim;
                    // 结果类型是 optional<T>：载荷由 lower 按**元素真实宽度/位型**
                    // 存取（见 is_optional_payload），所以标量全部放行。
                    // 只拒绝没有 ABI 元素编码的类型（用户类型 / 嵌套容器 / unique_ptr）。
                    const bool ok = is_numeric(ast_.type(elem)) || ep == Prim::bool_ ||
                                    ep == Prim::char8 || ep == Prim::char16 ||
                                    ep == Prim::string_;
                    if (!ok) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("{} 返回 optional<T>，目前只支持标量元素"
                                             "（i8..u64 / bool / char / f32 / f64）与 "
                                             "std::string（实际 {}）",
                                             api, tname(elem)));
                        n.type = t_optional_of(t_prim(Prim::int64));
                        return n.type;
                    }
                }
                n.type = elem != kInvalidTypeId ? t_optional_of(elem)
                                                : t_optional_of(t_prim(Prim::int64));
                return n.type;
            }
            case Builtin::vector_take:
            case Builtin::vector_skip: {
                const bool take = bi == Builtin::vector_take;
                const std::string_view api = take ? "std::take" : "std::skip";
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             std::format("{} 需要 2 个实参（vector, n）", api));
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], api);
                if (elem != kInvalidTypeId) {
                    if (!algo_elem_ok(elem, /*allow_string=*/true)) {
                        error_at(ErrCode::low_unsupported, call,
                                 std::format("{} 只支持数值 / 布尔 / 字符串元素，实际 {}", api,
                                             tname(elem)));
                    }
                    const auto nt = analyze_expr(cs[2], t_prim(Prim::int64));
                    if (nt != kInvalidTypeId && !is_integer(ast_.type(nt))) {
                        error_at(ErrCode::sema_type_mismatch, cs[2],
                                 std::format("{} 的第二个实参必须是整数，实际 {}", api, tname(nt)));
                    }
                }
                n.type = elem != kInvalidTypeId ? t_vector_of(elem) : t_vector_of(t_prim(Prim::int64));
                return n.type;
            }
            case Builtin::vector_for_each: {
                if (cs.size() != 3) {
                    error_at(ErrCode::sema_arity_mismatch, call,
                             "std::for_each 需要 2 个实参（vector, f）");
                    return kInvalidTypeId;
                }
                const auto elem = algo_vec_elem(call, cs[1], "std::for_each");
                // 期望签名 `(T) -> void`：泛型 lambda 的 `_` 形参在这里定型。
                const auto each_t = elem != kInvalidTypeId
                                        ? make_function_type({elem}, t_void())
                                        : kInvalidTypeId;
                (void)analyze_expr(cs[2], each_t);  // 让 lambda 先在符号表里落地
                const auto& fsym = result_.symbols[cs[2]];
                if (fsym.kind != SymKind::func) {
                    error_at(ErrCode::sema_type_mismatch, cs[2],
                             "std::for_each 的第二个实参必须是无捕获 lambda 或函数名"
                             "（带捕获的闭包跨宿主边界尚未支持）");
                } else if (has_captures(fsym.index)) {
                    error_at(ErrCode::sema_closure_context, cs[2],
                             "std::for_each 的函数不能是带捕获的闭包（逐元素调用走直接调用，"
                             "不经过闭包环境；v0.1 边界）");
                } else if (elem != kInvalidTypeId) {
                    bool ok = false;
                    bool param_ok = true;
                    for (const auto& fi : result_.funcs) {
                        if (fi.decl != fsym.index) continue;
                        ok = fi.param_count == 1 &&
                             ast_.type(fi.return_type).prim == Prim::void_ &&
                             // 标量 out 形参不在 wasm 参数表里、标量 inout 还要
                             // 回写：for_each 的 `(头地址, 下标)` 直接调用都对不上签名。
                             fi.out_params.empty() && fi.inout_params.empty();
                        if (ok) {
                            for (auto pc : ast_.children(fi.decl)) {
                                if (ast_.node(pc).kind != NodeKind::param) continue;
                                if ((ast_.node(pc).flags & kFlagThisParam) != 0) continue;
                                // 形参类型必须能接收元素（否则 wasm 调用签名对不上）
                                param_ok = assignable(ast_.node(pc).b, elem);
                                break;
                            }
                        }
                        break;
                    }
                    if (!ok) {
                        error_at(ErrCode::sema_type_mismatch, cs[2],
                                 std::format("std::for_each 的函数必须是 ({}) -> void"
                                             "（一个参数、返回 void）",
                                             tname(elem)));
                    } else if (!param_ok) {
                        error_at(ErrCode::sema_type_mismatch, cs[2],
                                 std::format("std::for_each 的函数形参类型必须能接收元素 {}",
                                             tname(elem)));
                    }
                }
                n.type = t_void();
                return kInvalidTypeId;
            }
        }
        return kInvalidTypeId;
    }

    [[nodiscard]] static auto builtin_of(std::string_view name) -> std::optional<Builtin> {
        if (name == "std::println") return Builtin::println;
        if (name == "std::format") return Builtin::format_call;
        if (name == "std::print") return Builtin::print;
        if (name == "std::sqrt") return Builtin::sqrt_f64;
        if (name == "std::to_string") return Builtin::to_string;
        if (name == "std::to_i64") return Builtin::to_i64;
        if (name == "std::to_f64") return Builtin::to_f64;
        if (name == "unchecked_cmp_less") return Builtin::unchecked_cmp_less;
        if (name == "unchecked_cmp_greater") return Builtin::unchecked_cmp_greater;
        if (name == "unchecked_div") return Builtin::unchecked_div;
        if (name == "std::min") return Builtin::min_value;
        if (name == "std::max") return Builtin::max_value;
        if (name == "std::abs") return Builtin::abs_value;
        // vector 算法的自由函数形态（§8）：容器是第一个实参。
        if (name == "std::sort") return Builtin::vector_sort;
        if (name == "std::stable_sort") return Builtin::vector_stable_sort;
        if (name == "std::reverse") return Builtin::vector_reverse;
        if (name == "std::fill") return Builtin::vector_fill;
        if (name == "std::unique") return Builtin::vector_unique;
        if (name == "std::find") return Builtin::vector_find;
        if (name == "std::count") return Builtin::vector_count;
        if (name == "std::sum") return Builtin::vector_sum;
        if (name == "std::min_element") return Builtin::vector_min_element;
        if (name == "std::max_element") return Builtin::vector_max_element;
        if (name == "std::take") return Builtin::vector_take;
        if (name == "std::skip") return Builtin::vector_skip;
        if (name == "std::for_each") return Builtin::vector_for_each;
        if (name == "std::fs_exists") return Builtin::fs_exists;
        if (name == "std::fs_is_directory") return Builtin::fs_is_directory;
        if (name == "std::fs_current_path") return Builtin::fs_current_path;
        if (name == "std::fs_file_size") return Builtin::fs_file_size;
        if (name == "std::fs_create_directory") return Builtin::fs_create_directory;
        if (name == "std::fs_remove") return Builtin::fs_remove;
        if (name == "std::fs_read_text") return Builtin::fs_read_text;
        if (name == "std::fs_write_text") return Builtin::fs_write_text;
        if (name == "std::fs_read_dir") return Builtin::fs_read_dir;
        if (name == "std::fs_read_lines") return Builtin::fs_read_lines;
        if (name == "std::fs_append_text") return Builtin::fs_append_text;
        if (name == "std::fs_write_lines") return Builtin::fs_write_lines;
        if (name == "std::fs_join") return Builtin::fs_join;
        if (name == "std::fs_parent") return Builtin::fs_parent;
        if (name == "std::fs_filename") return Builtin::fs_filename;
        if (name == "std::fs_extension") return Builtin::fs_extension;
        if (name == "std::fs_stem") return Builtin::fs_stem;
        if (name == "std::fs_absolute") return Builtin::fs_absolute;
        if (name == "std::fs_is_file") return Builtin::fs_is_file;
        if (name == "std::fs_relative") return Builtin::fs_relative;
        if (name == "std::fs_canonical") return Builtin::fs_canonical;
        if (name == "std::fs_temp_directory") return Builtin::fs_temp_directory;
        if (name == "std::fs_remove_all") return Builtin::fs_remove_all;
        if (name == "std::fs_copy_directory") return Builtin::fs_copy_directory;
        if (name == "std::fs_create_directories") return Builtin::fs_create_directories;
        if (name == "std::fs_hard_link") return Builtin::fs_hard_link;
        if (name == "std::fs_resize_file") return Builtin::fs_resize_file;
        if (name == "std::fs_last_write_ms") return Builtin::fs_last_write_ms;
        if (name == "std::fs_is_symlink") return Builtin::fs_is_symlink;
        if (name == "std::fs_read_symlink") return Builtin::fs_read_symlink;
        if (name == "std::fs_is_empty") return Builtin::fs_is_empty;
        if (name == "std::fs_set_current_path") return Builtin::fs_set_current_path;
        if (name == "std::net_hostname") return Builtin::net_hostname;
        if (name == "std::fs_rename") return Builtin::fs_rename;
        if (name == "std::fs_copy_file") return Builtin::fs_copy_file;
        if (name == "std::env_get") return Builtin::env_get;
        if (name == "std::env_names") return Builtin::env_names;
        if (name == "std::env_remove") return Builtin::env_remove;
        if (name == "std::env_has") return Builtin::env_has;
        if (name == "std::env_set") return Builtin::env_set;
        if (name == "std::process_id") return Builtin::process_id;
        if (name == "std::process_sleep_ms") return Builtin::process_sleep_ms;
        if (name == "std::time_now_ms") return Builtin::time_now_ms;
        if (name == "std::time_unix_ms") return Builtin::time_unix_ms;
        if (name == "std::net_resolve") return Builtin::net_resolve;
        if (name == "std::net_tcp_connect") return Builtin::net_tcp_connect;
        if (name == "std::net_tcp_listen") return Builtin::net_tcp_listen;
        if (name == "std::net_tcp_accept") return Builtin::net_tcp_accept;
        if (name == "std::net_tcp_send") return Builtin::net_tcp_send;
        if (name == "std::net_tcp_recv") return Builtin::net_tcp_recv;
        if (name == "std::net_tcp_close") return Builtin::net_tcp_close;
        if (name == "std::net_tcp_port") return Builtin::net_tcp_port;
        if (name == "std::net_poll") return Builtin::net_poll;
        if (name == "std::unexpected") return Builtin::make_unexpected;
        if (name == "rethrow") return Builtin::rethrow_ref;
        if (name == "runtime.debug_gc") return Builtin::runtime_debug_gc;
        if (name == "thread::spawn") return Builtin::thread_spawn;
        if (name == "thread::current_id") return Builtin::thread_current_id;
        if (name == "thread::list") return Builtin::thread_list;
        if (name == "std::after") return Builtin::timer_after;
        if (name == "check") return Builtin::check_assert;
        if (name == "panic" || name == "std::panic") return Builtin::panic_fatal;
        return std::nullopt;
    }

    [[nodiscard]] static auto op_text(Op op) -> std::string_view {
        switch (op) {
            case Op::add: return "+";
            case Op::sub: return "-";
            case Op::mul: return "*";
            case Op::div: return "/";
            case Op::mod: return "%";
            case Op::add_assign: return "+=";
            case Op::sub_assign: return "-=";
            case Op::mul_assign: return "*=";
            case Op::div_assign: return "/=";
            case Op::mod_assign: return "%=";
            case Op::eq: return "==";
            case Op::ne: return "!=";
            case Op::lt: return "<";
            case Op::le: return "<=";
            case Op::gt: return ">";
            case Op::ge: return ">=";
            default: return "?";
        }
    }

public:
    /// 源文件用于把 offset 换成行列（可为空，此时位置字段为默认值）。
    void attach_source(const SourceFile* src) { src_ = src; }
    /// 宿主注册表（§9，可为空 = 没有注册任何宿主符号）。
    void attach_host(const abi::HostSchema* host) { host_ = host; }

private:
    Ast& ast_;
    SemaResult result_{};
    const SourceFile* src_{};
    const abi::HostSchema* host_{nullptr};
    std::unordered_map<std::uint32_t, std::vector<NodeId>> functions_{};

    /// 泛型函数/类型模板（§2.9）：声明名 → 声明；实例化后追加进 func_order_
    std::unordered_map<std::uint32_t, NodeId> templates_{};
    std::unordered_map<std::uint32_t, std::vector<NodeId>> generic_types_{};
    /// 泛型类型实例键（`Stack<i64>` 的类型实参 id 串）→ 具体类型下标
    std::unordered_map<std::string, std::uint32_t> generic_inst_{};
    std::unordered_map<std::uint32_t, std::uint32_t> globals_by_name_{};
    std::vector<NodeId> func_order_{};
    /// 已分析过的函数声明（立即分析 + run() 循环会重复遇到同一个 clone）
    std::unordered_set<NodeId> analyzed_{};
    /// 已分析过成员默认值的类型下标（泛型实例会在函数体分析期间才出现，run() 末尾补跑）
    std::unordered_set<std::uint32_t> analyzed_defaults_{};
    /// concept 声明：名字 → 节点（条件在 child0）
    std::unordered_map<std::uint32_t, NodeId> concepts_{};
    std::unordered_map<std::uint32_t, std::uint32_t> types_by_name_{};  // 名 → 类型下标
    std::unordered_map<NodeId, std::uint32_t> type_by_decl_{};          // 声明 → 类型下标
    std::unordered_map<NodeId, std::uint32_t> func_owner_{};            // 成员函数 → 类型下标
    std::uint32_t current_type_{kNoType};
    std::vector<Scope> scopes_{};
    /// 当前正在分析的函数：存**下标**而不是指针——立即分析（递归实例化）会让
    /// `result_.funcs` 重分配，指针会失效（docs/internals/generics-plan.md §2）。
    static constexpr std::uint32_t kNoFuncIndex = 0xFFFF'FFFFu;
    std::uint32_t current_func_index_{kNoFuncIndex};
    [[nodiscard]] auto cur_func() -> FuncInfo& { return result_.funcs[current_func_index_]; }
    /// `-> _` 实例化的函数：返回类型只按第一个参数推导，return 表达式类型必须
    /// 与它**完全一致**（不能用 assignable 的隐式转换，否则会静默截断）。
    std::unordered_set<NodeId> deduced_ret_funcs_{};
    TypeId current_return_{};
    /// F22：多值返回表达式只允许在「解包/多值 return」这一层作为整值出现。
    /// 0 = 普通上下文；>0 = 正在分析多值结果的生产者（sema 的 `analyze_expr` 包装器
    /// 据此决定是否把 `Prim::multi_` 当作单值误用报错）。
    std::uint32_t multi_sink_{0};
    bool in_unsafe_{false};
    /// §2.9：内联分析 lambda 时外层作用域的快照栈（捕获解析的兜底）。
    /// 用**下标**而不是指针标记当前层：嵌套 lambda 会让栈重新分配。
    /// 每层还记住该层自己的 FuncInfo 下标：内层捕获祖父层变量时，要把捕获
    /// 逐层补进中间各层的环境里。
    struct OuterLevel {
        std::vector<Scope> scopes{};
        std::uint32_t func_index{0};
    };
    std::vector<OuterLevel> outer_scopes_{};
    static constexpr std::size_t kNoOuter = static_cast<std::size_t>(-1);
    std::size_t capture_outer_{kNoOuter};
    /// §2.9 泛型 lambda 值绑定：decl 结点 → 待定信息（第一次调用点定型）。
    std::unordered_map<NodeId, PendingGenericLambdaValue> pending_lambdas_{};
    /// 非空时表示"正在单态化某个泛型 lambda"：resolve_capture 只允许捕获创建点
    /// 快照里的那些绑定（名字 → 槽号），防止闭包捕获声明顺序在它之后的局部变量。
    std::optional<std::unordered_map<std::uint32_t, std::uint32_t>> capture_visible_{};
};

}  // namespace

auto analyze(Ast& ast, const SourceFile* src, const abi::HostSchema* host) -> SemaResult {
    Analyzer a{ast};
    a.attach_source(src);
    a.attach_host(host);
    return a.run();
}

}  // namespace cupel::sema
