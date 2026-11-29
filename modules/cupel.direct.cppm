// cupel.direct —— 初稿 §12.1 快速路径：Parser 单遍直发，**不物化 AST**。
//
// 形态（Wren/Lua 同族）：
//
//   Lexer ──► 本模块（token 游标 + Pratt 归约即发射）──► wasm 栈式字节码
//
// 规范依据：draft/Cupel设计初稿.md 第 1704–1740 行。
//   * **无 AST、无 HIR、无 MIR**：本单元只用语法域的**词法产物**（Token / TokenStream /
//     `tokenize`；C++20 的具名分区不能跨模块 import，所以走伞模块，但不碰 AST 类型）——
//     源码里没有 NodeKind / NodeId / `ast_` 之类标识符（grep 可证），运行期
//     `CompileResult.ast` 为 null（`direct_subset_matches_ast` 单测可证）。
//   * Pratt 归约顺序 = 栈式字节码求值顺序；每个产生式直接 `emit_*`。
//   * 作用域闭合即发射 local 区段：本函数的 local 列表随函数体一起交给编码器
//     （`ModuleBuilder::define_func`），参数占 0..P-1，局部按声明顺序接在后面。
//   * **代码已发射即不可回删** ⇒ 快速路径不做 DCE、不做常量折叠（§12.1 推论）。
//   * 写屏障 / gcmap：本子集只有标量局部与标量调用（无堆对象、无指针 store），
//     所以"边发射边登记"的通道是空集——没有屏障序列、没有 gcmap 条目可登记；
//     一旦出现对象/容器（子集外），整体回退到 AST 路径，契约与 §12.2 第 7/8 步相同。
//
// 前向引用（§12.1 v0.18 裁决：槽位预留 + 惰性签名收集）：
//   ① 索引层：名字 → 槽表。引用未定义名字时在**函数索引空间开占位槽**，`call` 直接
//      用槽索引一次成型。wasm 的 `call` 不编码签名、`br` 操作数是标签深度而非字节偏移，
//      因此占位天然安全：**无回填 pass、无字节补丁**。模块收尾断言所有槽已填，
//      未填报 `E_SEM_0002`（本仓库现行码表映射：`ErrCode::sema_unknown_identifier`，
//      见 docs/reference/errors.md 的 E_SEMA_02xx 冻结编号；码表与 docs/ 本轮只读）。
//   ② 签名层：编译到第一个未解析前向引用时**才**触发一次 token 级顶层签名收集
//      （只收 `名字: 签名` 头，扫到 `= {` 就跳过函数体，不建 AST、不做 sema），
//      按源文件顺序枚举 ⇒ 与"定义出现顺序分配索引"天然一致，已发射部分的索引不变。
//      **无前向引用的文件零额外开销**——默认路径不为罕见场景买单。
//   返回类型推导（`-> _`）的函数被**前向引用**时，签名收集拿不到返回类型：
//     报 `E_SEM_0008: deduced-return function must be defined before use`
//     （同样映射到 `sema_unknown_identifier`，消息里保留初稿码号）。
//
// 字符串与宿主打印通道（v0.24 扩展，见 docs/deviations.md）：
//   ① 字符串字面量发射到**线性内存的常量池**（数据段主动段，起始地址与 AST 路径的
//      `kDataBase = 1024` 相同；直发子集没有对象全局槽 ⇒ obj_area_ = 0），布局逐字节
//      对齐 abi 的约定：`[u32 长度（小端）][UTF-8 字节][0]`，脚本侧拿到的就是这段的
//      **头偏移**（i32）。因此 print_str 的实参与 AST 路径完全同构，宿主侧不需要区分来源。
//   ② 字符串插值 `"前(expr)$后"`：切分规则与 `parser::make_string_node` 同构
//      （`(` 配平到 `)` 且紧跟 `$` 才算插值；解转义之后的文本上扫描）。每个字面块发
//      `print_str`，每个表达式按静态类型分派 `print_i32/i64/f64/bool/str`——与 lower 的
//      `emit_print_value` 一一对应，**不做 str_concat**（那条路只在"插值当值用"时需要）。
//   ③ `std::println` / `std::print`：`out_begin` → 片段序列 → （println 的）`print_nl`
//      → `out_end`，一次调用 = 一次原子输出事务，与 AST 路径相同的包裹顺序。
//      这些宿主导入的**名字/签名来自 abi 的单一事实来源**，但本模块不允许 import abi
//      （依赖白名单：core/syntax/wasm）——表由 driver 从 `abi::rt_name`/`rt_type` 填好，
//      经 `Options::host` 传进来。导入必须在任何本地函数声明**之前**登记（wasm 的 funcidx
//      空间导入在前），所以顶层先做一次 token 级预扫描决定"要不要打印通道"，一次登记齐。
//
// 子集边界：见 `Outcome::out_of_subset`。**子集外一律整体回退**——本模块绝不返回
// "半截产物"：字节只在成功时交给调用方，回退时全部丢弃。
export module cupel.direct;

import std;
import cupel.core;
import cupel.syntax;
import cupel.wasm;

export namespace cupel::direct {

/// 一次直发尝试的结局。调用方据此决定"用本产物"还是"整体回退到 AST 路径"。
enum class Outcome : std::uint8_t {
    compiled,       ///< 成功：wasm 已产出（调用方仍应做 decode+validate 自校验）
    out_of_subset,  ///< 子集外：丢弃产物，调用方整体回退到 AST 路径
    error,          ///< 子集内确实有错（前向引用未定义 / `-> _` 前向引用）：诊断即最终结果
};

/// 直发器用到的宿主导入。顺序固定：driver 按同一顺序从 abi 表填 `Options::host`。
enum class HostFn : std::uint8_t {
    print_str = 0,
    print_i32,
    print_i64,
    print_f64,
    print_bool,
    print_nl,
    out_begin,
    out_end,
    /// 线性内存堆：vector 扩容、对象块搬运。
    alloc,
    mem_copy,
    /// 字符串基础操作（成员/容器元素用）。
    str_size,
    str_concat,
    str_eq,
    str_from_i64,
    str_upper,
    str_lower,
    str_trim,
    str_contains,
    str_starts_with,
    str_ends_with,
    str_replace,
    str_repeat,
    str_substr,
    str_find,
    str_split_ws,
    str_cmp,
    str_to_i64,
    str_from_f64,
    str_from_i64_hex,
    str_from_f64_prec,
    str_pad,
    str_pad_fill,
    map_new,
    map_size,
    map_contains,
    map_get,
    map_set,
    map_add,
    map_key_at,
    map_val_at,
    set_new,
    set_insert,
    set_contains,
    set_size,
    set_value_at,
    file_open,
    file_write,
    file_close,
    file_is_open,
    file_read_all,
    map_clone,
    set_clone,
    vector_clone,
    vector_grow,
    alloc_runtime,
    mutex_new,
    mutex_lock,
    mutex_unlock,
    count,
};

/// 一格宿主导入（`abi` 的 `{kRuntimeModule, rt_name, rt_type}` 三元组）。
/// 直发器需要这些名字与签名，但不能 import abi——由 driver 填好送进来。
struct HostImport {
    std::string module{};
    std::string name{};
    wasm::FuncType type{};
};

/// 一个脚本模块（另一个 `.cc2`）导出的函数（初稿 §8：模块系统映射 wasm import/export
/// section，跨模块调用 = wasm `import` 函数 + 运行时链接器）。
///
/// 直发子集的形参/返回类型只有 i32/i64/f64/bool（`std::string` 形参根本不进子集），
/// 所以线上类型与脚本层类型一一对应，不需要额外的类型标签。跨模块调用**不共享线性内存**，
/// 因此本轮只允许标量：这不是限制偷懒，而是"字符串句柄在对方内存里没有意义"的直接后果。
struct ModuleExportSymbol {
    std::string name{};
    wasm::FuncType type{};
};

/// 一个可被 `import` 的脚本模块：名字 + 它的完整导出表。
struct ModuleInterface {
    std::string name{};
    std::vector<ModuleExportSymbol> exports{};
};

/// 直发选项。
struct Options {
    /// 递归深度上限。超限按"子集外"回退（AST 路径会给出规范的 E_SYN_0102）。
    std::uint32_t max_depth{4096};
    /// 是否把 `int` 当作 `i32` 的别名（语言本体如此，默认开）。
    bool allow_type_alias{true};
    /// 宿主模块符号的导入下标（"mod::link_name" → funcidx）。
    std::map<std::string, std::uint32_t> host_sym_funcidx_{};
    /// 宿主模块符号（§9）：`import cpp.<mod>;` 之后 `<mod>::name` 的调用/常量。
    struct HostSym {
        std::string module;      ///< "host_demo"（导入模块名是 "cpp." + module）
        std::string name;        ///< 脚本侧名字（重载时可能重复）
        std::string link_name;   ///< wasm import 的 field
        bool is_constant{false};
        bool is_constructor{false};
        std::vector<wasm::ValType> params{};
        std::vector<wasm::ValType> results{};
        std::uint64_t const_bits{0};
        wasm::ValType const_type{wasm::ValType::empty};
    };
    std::vector<HostSym> host_syms{};
    /// 宿主打印通道（`std::println`/`std::print` 的导入）。下标 = `HostFn` 的枚举值。
    /// 空表 ⇒ `std::print*` 不在子集内（整文件回退到 AST 路径，而不是发一个坏模块）。
    std::array<HostImport, static_cast<std::size_t>(HostFn::count)> host{};
    /// 本文件 `import` 的脚本模块（driver 按 import 声明填好）。空表 ⇒ 与既有行为逐字节一致。
    /// 只有出现在这张表里的模块才允许 `模块名::符号(...)`：没有 `import` 就调用是语义错误，
    /// 不允许"只要给了模块表就能调"。
    const std::vector<ModuleInterface>* modules{nullptr};
    /// 以**依赖模块**身份编译：把全部顶层自由函数导出（入口模块保持只导出 `_start`/`main`）。
    /// 导出集合由链接需求在 driver 侧决定——单文件编译（golden/示例）产物因此逐字节不变。
    bool export_all{false};
};

/// 直发结果。
struct Result {
    Outcome outcome{Outcome::out_of_subset};
    /// `out_of_subset` 时的可读原因（CLI `--dump-pipeline` 打到 stderr）。
    std::string fallback_reason{};
    /// 回退发生在哪个源码位置（强制直发时用来把诊断指到正确行列）。
    SourcePos fallback_pos{};
    /// `error` 时的诊断（非空 ⇒ outcome == error）。
    std::vector<Diagnostic> diagnostics{};
    /// `compiled` 时的模块字节。
    std::vector<std::byte> wasm{};
    bool has_main{false};
    /// 观测：函数槽数（含前向引用预留的槽）、局部槽数。
    std::uint32_t functions{0};
    std::uint32_t local_slots{0};
};

/// 从内存文本走**单遍直发**（内部先做一次词法切分，得到 token 流）。
/// `src` 必须非空；词法诊断会原样作为 `error` 返回（与 AST 路径同一份诊断）。
[[nodiscard]] auto compile(std::shared_ptr<const SourceFile> src, Options opt = {}) -> Result;

}  // namespace cupel::direct

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace cupel::direct {

namespace {

using syntax::Tok;
using syntax::Token;

constexpr std::uint32_t kNoSlot = 0xFFFF'FFFFu;

/// 字符串常量池的起始地址：与 `lower` 的 `kDataBase` 相同。直发子集没有对象全局槽，
/// 所以 `obj_area_ = 0` ⇒ 两边字符串池的绝对地址一致，"同布局"由此成立。
inline constexpr std::uint32_t kDataBase = 1024;

/// `std::vector<T>` 的元素描述：12 字节头 `{ptr,len,cap}` 存在线性内存里，
/// 元素块由宿主分配（`abi::Rt::alloc`），扩容时整块搬移（`mem_copy`）。
struct VecInfo {
    std::uint32_t elem_user{kNoSlot};                ///< 用户类型元素（`kNoSlot` = 标量）
    wasm::ValType elem_type{wasm::ValType::empty};   ///< 标量元素宽度
    std::uint32_t elem_size{0};
    bool elem_is_bool{false};
    bool elem_is_str{false};
    /// 元素是 `std::unique_ptr<T>`：句柄 i32。
    bool elem_is_ptr{false};
};

/// `std::map<K,V>` / `std::set<T>`：宿主侧有序表/集合的不透明 4 字节句柄。
struct MapInfo {
    bool is_set{false};
    bool key_is_str{true};
    bool key_is_i64{false};
    bool val_is_i64{true};
};

/// 表达式/初值的静态类型。`empty` = void（没有值）。
struct ValueTy {
    wasm::ValType type{wasm::ValType::empty};
    /// 字符串视图：`type == i32`，值 = 线性内存里 `[u32 len][bytes][0]` 的**头偏移**。
    /// 单独记一个标志的原因：wasm 里字符串和 i32 是同一格，但打印通道（print_str vs
    /// print_i32）与"能不能参与算术"完全不同，必须在编译期区分。
    bool is_str{false};
    /// bool（wasm 表示同为 i32，但打印走 print_bool，与 AST 路径的 bool_ 一致）。
    bool is_bool{false};
    /// 用户值类型的对象地址（`type == i32` 时有效；`kNoSlot` = 不是用户类型）。
    /// 用户类型在线性内存的帧区里有实体，栈上带的是它的 i32 绝对地址。
    std::uint32_t user_type{kNoSlot};
    /// 表达式结果是一个**新分配**的对象（构造 / sret 结果 / 运算符结果）：
    /// 绑定到局部时可以直接接管地址，不需要再拷贝一次。
    bool fresh{false};
    /// 若这是带生命周期标志的局部对象，这里是它的 live 局部（move 传参时置 0）。
    std::uint32_t src_live{kNoSlot};
    /// 临时对象的地址局部（构造/聚合初始化创建时记录，绑定或 move 传参时接管）。
    std::uint32_t temp_addr{kNoSlot};
    /// `std::vector<T>`：值 = 12 字节头的地址。
    std::optional<VecInfo> vec{};
    /// `std::map` / `std::set`：值 = 宿主句柄。
    std::optional<MapInfo> map{};
    /// `std::fs::File`：宿主句柄（i32）。
    bool is_file{false};
    /// `new` 的结果（unique_ptr 句柄：对象地址）。
    bool is_ptr{false};
    /// 宿主类 handle（§9.3）：类名（"Point"）；空 = 不是宿主对象。
    std::string host_class{};
    /// 插值格式说明符已经把值打印掉了（emit_interp_segments 不再重复打印）。
    bool printed{false};
    /// 宿主对象标记（File / mutex / unique_lock）。
    bool is_mutex{false};
    bool is_lock{false};
    /// `@enum` 值：打印成员名、`as` 后清标记。
    bool is_enum{false};
    std::uint32_t enum_type{kNoSlot};
    /// `std::unexpected(...)`：错误通道值（字符串句柄）。
    bool is_unexpected{false};
    /// 多值返回：调用结果的多个 wasm 类型（顺序 = 返回元组顺序）。
    std::vector<wasm::ValType> multi{};
};

/// 一个名字绑定：局部变量 = (local 索引, 类型)。
struct Binding {
    std::uint32_t index{};
    wasm::ValType type{wasm::ValType::empty};
    bool is_str{false};
    bool is_bool{false};
    /// 用户值类型：值为 i32 对象地址（`kNoSlot` = 不是用户类型）。
    std::uint32_t user_type{kNoSlot};
    /// unique_ptr 句柄（`new` / `make_unique`）。
    bool is_ptr{false};
    /// 宿主类 handle（§9.3）。
    std::string host_class{};
    /// 用户类型形参是只读借用（`in`/copy 参数）：方法体内写成字段 → 回退。
    bool readonly_object{false};
    /// 需要析构的局部对象：生命周期标志局部（1 = 仍需析构，0 = 已销毁/已移走）。
    std::uint32_t live_local{kNoSlot};
    /// `std::vector<T>` 局部：值是 12 字节头的地址。
    std::optional<VecInfo> vec{};
    /// `std::map` / `std::set` 局部：值是宿主句柄。
    std::optional<MapInfo> map{};
    /// `std::fs::File` 局部：宿主句柄。
    bool is_file{false};
    /// 绑定到模块级全局（`static` 局部）：index 是全局下标。
    bool is_global{false};
    /// 宿主对象标记。
    bool is_mutex{false};
    bool is_lock{false};
    /// `@enum` 值标记。
    bool is_enum{false};
    std::uint32_t enum_type{kNoSlot};
    /// `std::unexpected(...)`：错误通道值（字符串句柄）。
    bool is_unexpected{false};
};

/// 一个需要析构的对象（局部变量或语句级临时对象）。
struct ObjEntry {
    std::uint32_t addr_local{kNoSlot};
    std::uint32_t live_local{kNoSlot};
    std::uint32_t type{kNoSlot};
    /// 非空的 `type`：容器对象（按元素类型逐个析构）。
    std::optional<VecInfo> vec{};
    /// `std::unique_lock`：析构时解锁（地址局部里存 mutex 句柄）。
    bool is_lock{false};
};

/// 待回填的全局引用：函数体先发 `global.get/set` + 5 字节占位立即数，
/// 模块收尾时按名字回填真实 global 索引（全局允许定义在函数之后）。
struct PendingGlobalPatch {
    std::size_t pos{};
    std::string_view name{};
    wasm::ValType value_type{wasm::ValType::i32};
    SourcePos at{};
    bool is_write{false};
};

/// 一个延迟定稿的函数体：局部声明 + 指令字节 + 待回填的全局引用。
/// 延迟的理由：wasm 函数体一旦 `define_func` 就交出去了，之后无法再回填；
/// 而全局/类型可能在函数之后才定义（§12.1 占位符 + 回填，不回退 AST）。
/// vptr 的占位（`i32.const` 立即数 5 字节）→ 模块收尾按 vtable_addr_ 回填。
struct PendingVptr {
    std::size_t pos;      ///< i32.const 立即数在 code 里的偏移
    std::uint32_t type;   ///< 实现类型下标
};

struct DeferredBody {
    std::uint32_t funcidx{};
    std::vector<wasm::ValType> locals{};
    std::vector<std::byte> code{};
    std::vector<PendingGlobalPatch> globals{};
    std::vector<PendingVptr> vptrs{};
};

/// 词法作用域：名字 → 绑定。局部槽**不复用**（单遍直发下复用需要活跃性分析）。
struct Scope {
    std::vector<std::pair<std::string_view, Binding>> names{};
};

/// `this`/形参修饰符（cpp2：in 默认 / out 构造 / inout 赋值 / move 析构或所有权转交）。
/// 与 lower 一致：**四种形态在 wasm 里都是第一个 i32 形参（对象地址）**，
/// 区别只在调用点的语义（构造 = 初始化、move = 所有权转交）。
enum class ThisMode : std::uint8_t { none, in, out, inout, move_ };

/// 一个函数槽（wasm 函数索引空间里的一格）。
struct FnSlot {
    std::string_view name{};
    wasm::FuncType type{};
    /// 本函数在 **funcidx 空间**里的索引。注意它 ≠ `slots_` 的下标：宿主导入排在
    /// 本地函数之前（v0.24 起本子集会发 print_str 等导入），所以槽下标要单独记。
    std::uint32_t funcidx{};
    bool defined{false};  ///< 函数体已发射
    bool deduced{false};  ///< 签名收集看到 `-> _`（返回类型未知）
    /// 返回类型是 `bool`：wasm 签名里同样是 i32，但打印要走 print_bool。
    bool bool_result{false};
    /// 返回用户值类型：函数签名末尾多一个隐藏 i32 形参（目的地址），results 为空。
    std::uint32_t ret_user{kNoSlot};
    std::uint32_t ret_expected{kNoSlot};
    bool ret_is_str{false};
    bool has_sret{false};
    /// 形参的用户类型（`kNoSlot` = 标量）；与 `type.params` 一一对应。
    std::vector<std::uint32_t> param_users{};
    std::vector<bool> param_bools{};
    /// 形参的 pass 模式（in/copy 默认、inout、move）；与 `type.params` 一一对应。
    std::vector<ThisMode> param_modes{};
    std::vector<bool> param_is_str{};
    std::vector<std::optional<VecInfo>> param_vecs{};
    std::vector<std::optional<MapInfo>> param_maps{};
    std::optional<VecInfo> ret_vec{};
    std::optional<MapInfo> ret_map{};
    /// 多值返回（`-> (q: i64, r: i64)`）：results 顺序与类型。
    std::vector<wasm::ValType> multi_rets{};
    /// `out` 形参类型（结果顺序 = 声明顺序）。
    std::vector<wasm::ValType> out_types{};
    /// 变长参数：元素信息（空 = 无变长参数）。
    bool has_vararg{false};
    VecInfo vararg_vec{};
    /// 形参默认值（字面量）：每个非 out 形参一个 optional。
    std::vector<std::optional<std::pair<wasm::ValType, std::uint64_t>>> param_defaults{};
    SourcePos pos{};
};

/// 用户类型字段：标量（含 bool）、字符串句柄、或内嵌用户类型。
enum class FieldKind : std::uint8_t { scalar, str, user, host, vec };

/// 宿主对象种类（字段里只支持 File；局部支持 mutex/unique_lock）。
enum class HostKind : std::uint8_t { none, file, mutex, lock };

struct FieldDef {
    std::string_view name{};
    FieldKind kind{FieldKind::scalar};
    HostKind host{HostKind::none};           ///< kind == host 时的宿主对象种类
    wasm::ValType type{wasm::ValType::i32};  ///< scalar 的 wasm 宽度
    std::uint32_t user_type{kNoSlot};        ///< kind == user 时的类型下标
    std::uint32_t offset{0};
    std::uint32_t size{0};
    bool is_bool{false};
    /// kind == vec 时的元素信息（12 字节头在对象内存里）。
    std::optional<VecInfo> vec{};
    /// 成员默认值的 token 区间（`= <expr>;` 里的表达式）：构造时回放，不建 AST。
    std::size_t init_start{0};
    std::size_t init_end{0};
    bool has_init{false};
};

struct ParamSpec {
    std::string_view name{};
    wasm::ValType type{wasm::ValType::empty};
    std::uint32_t user_type{kNoSlot};
    bool is_bool{false};
    bool user_param{false};  ///< 用户类型形参：wasm 里是 i32 地址
    bool is_str{false};      ///< std::string 形参：wasm 里是 i32 句柄
    bool is_out{false};      ///< out 形参：不占形参，额外 result + 调用点写回
    bool is_vararg{false};   ///< 变长参数：函数内是 std::vector<T>
    /// 形参默认值（字面量）：`lo: i64 = 0`。
    bool has_default{false};
    wasm::ValType default_type{wasm::ValType::empty};
    std::uint64_t default_bits{0};
    ThisMode this_mode{ThisMode::none};  ///< this 的修饰符 / 普通形参的 pass 模式
    std::optional<VecInfo> vec{};    ///< `std::vector<T>` 形参：i32 头地址
    std::optional<MapInfo> map{};    ///< `std::map/set` 形参：i32 句柄
};

/// 一个成员函数：名字、wasm 函数槽、this 形态、返回类型、函数体的 token 起点。
struct MethodDef {
    std::string name{};
    std::uint32_t slot{kNoSlot};  ///< FnSlot 下标；`no_body` 时为 kNoSlot
    ThisMode this_mode{ThisMode::none};
    bool no_body{false};          ///< 原型（`;`）：无体运算符走内联比较
    std::uint32_t ret_user{kNoSlot};
    std::uint32_t ret_expected{kNoSlot};
    std::size_t body_start{0};    ///< `=` 之后的第一个 token（`{` 或表达式）
    std::vector<ParamSpec> params{};
    bool ret_strong_ordering{false};  ///< `-> std::strong_ordering`（只允许无体 `<=>`）
    bool ret_is_str{false};           ///< `-> std::string`：返回值是 i32 句柄
    wasm::ValType ret_scalar{wasm::ValType::empty};
    bool ret_is_bool{false};
};

/// 模块级标量（`ctor_count: i64 = 0;`）：可变 wasm global。每线程一份的语义由
/// 运行期 `cupel.threads` 节负责；直发器暂不生成该节（单线程示例行为一致，
/// 多线程的每线程快照/重置不在本阶段子集内——见 docs/deviations.md）。
struct GlobalVar {
    std::string_view name{};
    wasm::ValType type{wasm::ValType::i32};
    std::uint32_t index{kNoSlot};
    bool is_bool{false};
    bool is_const{false};  ///< 对象别名：不可赋值
};

/// 用户值类型的布局表（阶段 B1：标量成员 + 内嵌值类型；@value 与普通类型同布局）。
struct TypeDef {
    std::string_view name{};
    std::uint32_t size{0};
    std::uint32_t align{1};
    bool is_value{false};
    /// `@enum`：成员名 → 值（0,1,2...）；布局固定 i32。
    bool is_enum{false};
    std::vector<std::pair<std::string_view, std::int64_t>> enum_members{};
    /// @interface：纯虚接口（无字段，virtuals 是方法槽）。
    bool is_interface{false};
    /// 合成 `std::error`：code@0 + category@8 + message@16。
    bool is_error{false};
    /// 合成 `std::optional<T>`：tag@0 + value 内联。
    bool is_optional{false};
    wasm::ValType opt_elem{wasm::ValType::empty};
    bool defined{false};
    std::vector<FieldDef> fields{};
    std::vector<MethodDef> methods{};
    /// 是否含用户类型析构（`operator=: (move this)`）。有析构的类型在作用域出口
    /// 必须真的调用它，否则 RAII 行为与 AST 路径不一致；本轮先只支持无析构类型。
    bool has_dtor{false};
    std::uint32_t dtor_slot{kNoSlot};
    bool has_ctor2{false};  ///< 有 `(out this, that)` 拷贝构造
    std::uint32_t copy_ctor_slot{kNoSlot};
    bool has_assign_op{false};  ///< 有 `(inout this, that)` 赋值运算符
    std::uint32_t assign_slot{kNoSlot};
};

/// 直发器自己的递归上限。解析器的预算（默认 65536）靠**协程**分段扛深嵌套；
/// 直发器是普通递归，每层括号约 4 个 C++ 栈帧，压到 512 层把栈用量顶在 ~300KB，
/// 超限按"子集外"回退——AST 路径能编的深嵌套脚本仍然照常编，只是一次不多花时间。
inline constexpr std::uint32_t kMaxDirectDepth = 512;

/// 循环上下文：记录"退出标签"与"continue 标签"在控制栈里的**绝对**下标。
struct LoopCtx {
    std::uint32_t break_label{};
    std::uint32_t continue_label{};
    /// 循环体对象层在 `obj_scopes_` 里的起始下标：break/continue 要先逆序析构
    /// 从当前层到这一层的全部局部对象（离开作用域 = 析构）。
    std::size_t obj_base{0};
};

/// 中缀算符的绑定强度（0 = 不是本子集的中缀算符）。
[[nodiscard]] auto infix_bp(Tok k) -> int {
    switch (k) {
        case Tok::pipe_pipe: return 10;
        case Tok::amp_amp: return 20;
        case Tok::eq_eq:
        case Tok::bang_eq: return 30;
        case Tok::lt:
        case Tok::lt_eq:
        case Tok::gt:
        case Tok::gt_eq: return 40;
        case Tok::plus:
        case Tok::minus: return 50;
        case Tok::star:
        case Tok::slash:
        case Tok::percent: return 60;
        default: return 0;
    }
}

/// bool 在 wasm 里就是 i32；子集不做 bool/i32 的强区分（与 AST 路径的槽位一致）。
[[nodiscard]] auto is_bool_like(wasm::ValType t) -> bool { return t == wasm::ValType::i32; }

/// 单遍直发器。一个实例 = 一次编译尝试；失败即丢弃全部产物。
class Emitter {
public:
    Emitter(std::shared_ptr<const SourceFile> src, Options opt)
        : src_(std::move(src)), ts_(syntax::tokenize(src_)), opt_(opt) {
        host_idx_.fill(kNoSlot);
    }

    auto run() -> Result;

private:
    // ———— token 游标（零拷贝：token 只带偏移，文本从源码切片）————
    [[nodiscard]] auto toks() const -> const std::vector<Token>& { return ts_.tokens; }
    [[nodiscard]] auto at(std::size_t ahead = 0) const -> const Token& {
        const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
        const std::size_t i = std::min(cur_ + ahead, last);
        return toks()[i];
    }
    [[nodiscard]] auto kind(std::size_t ahead = 0) const -> Tok { return at(ahead).kind; }
    [[nodiscard]] auto text(std::size_t ahead = 0) const -> std::string_view {
        return ts_.text_of(at(ahead));
    }
    [[nodiscard]] auto pos_of(const Token& t) const -> SourcePos { return ts_.pos_of(t); }
    auto take() -> Token {
        const Token t = at();
        if (cur_ + 1 < toks().size()) ++cur_;
        return t;
    }
    [[nodiscard]] auto match(Tok k) -> bool {
        if (kind() != k) return false;
        (void)take();
        return true;
    }
    [[nodiscard]] auto at_end() const -> bool { return kind() == Tok::eof; }

    // ———— 中止 ——
    [[nodiscard]] auto failed() const noexcept -> bool { return outcome_ != Outcome::compiled; }
    /// 子集外：整体回退（第一个原因胜出）。原因带上"卡在哪个记号"，便于 `--dump-pipeline` 定位。
    auto bail(std::string reason) -> bool { return bail_at(pos_of(at()), text(), std::move(reason)); }
    /// 同上，但把回退位置/记号显式给定（插值片段等"子流"里失败时用：位置必须指回外层源码）。
    auto bail_at(SourcePos pos, std::string_view tok, std::string reason) -> bool {
        if (!failed()) {
            outcome_ = Outcome::out_of_subset;
            fallback_pos_ = pos;
            reason_ = std::format("{}:{} @ '{}': {}", pos.line, pos.col, tok, reason);
        }
        return false;
    }
    /// 子集内错误：不回退。
    auto fail_with(ErrCode code, const Token& tok, std::string msg) -> bool {
        if (!failed()) {
            outcome_ = Outcome::error;
            diags_.push_back(Diagnostic{code, pos_of(tok), Span{tok.off, tok.off + tok.len},
                                        std::move(msg)});
        }
        return false;
    }

    // ———— 类型 ————
    [[nodiscard]] auto builtin_type(Tok k) const -> std::optional<wasm::ValType>;
    auto scan_type_at(std::size_t& i, wasm::ValType& type) const -> bool;
    auto parse_type(wasm::ValType& type) -> bool;

    // ———— 发射原语（控制栈深度记账）————
    void open_block(wasm::ValType result) {
        cb_.block(result);
        ++open_labels_;
    }
    void open_loop(wasm::ValType result) {
        cb_.loop(result);
        ++open_labels_;
    }
    void open_if(wasm::ValType result) {
        cb_.if_(result);
        ++open_labels_;
    }
    void close_block() {
        cb_.end();
        --open_labels_;
    }
    /// 发一条 `br`：参数是标签在控制栈里的**绝对**下标（占位安全，见文件头）。
    void br_to(std::uint32_t label) { cb_.br(open_labels_ - 1 - label); }

    // ———— 作用域 / 局部 ————
    auto alloc_local(wasm::ValType type) -> std::uint32_t;
    void declare_name(std::string_view name, Binding binding);
    [[nodiscard]] auto lookup_local(std::string_view name) const -> const Binding*;
    [[nodiscard]] auto paren_has_top_level_comma() const -> bool;
    auto enter_expr() -> bool;
    /// `std::string` 作为**局部声明类型**（`s: std::string = "..."`）：消费三个记号。
    auto match_std_string_type() -> bool;

    // ———— 字符串常量池 / 宿主打印通道 ————
    /// 字符串进常量池，返回头偏移（与 AST 路径的 `intern_string` 同一布局）。
    auto intern_string(std::string_view s) -> std::uint32_t;
    /// 发"打印一个常量串"：`i32.const 头偏移; call print_str`。
    void emit_print_str(std::string_view s);
    /// 宿主导入的 funcidx；`kNoSlot` = 本次编译没有登记该导入（子集外）。
    [[nodiscard]] auto host_index(HostFn fn) const noexcept -> std::uint32_t;
    /// 顶层预扫描：出现 `std::println(` / `std::print(` 就立刻登记打印通道的全部导入。
    /// **必须在任何 declare_func 之前**（wasm 的 funcidx 空间导入在前，晚加会整体错位）。
    auto prescan_host() -> bool;
    /// 顶层预扫描：为 `Options::modules` 里每个模块的**每个导出**登记一条 wasm import。
    /// 与 `prescan_host` 一样必须在任何 `declare_func` 之前（funcidx 空间导入在前）。
    auto prescan_modules() -> bool;
    /// `模块名::符号(...)`：发一条 import 调用（实参按导出签名逐个发射）。
    auto emit_module_call(std::uint32_t module_index, std::uint32_t export_index,
                          const Token& callee_tok, ValueTy& out) -> bool;
    /// 第一段名字是否是一个被 `import` 的脚本模块；是则返回下标，否则 `kNoSlot`。
    [[nodiscard]] auto module_of(std::string_view name) const -> std::uint32_t;
    /// 字符串 token → 反转义后的内容（与 parser 的 `string_value` 同规则）。
    auto decode_string_token(const Token& t, std::string& out) -> bool;
    /// 文本里是否含 `(expr)$` 插值（与 parser 的判定同构）。
    [[nodiscard]] static auto contains_interp(std::string_view text) -> bool;
    /// 插值片段里的格式说明符 `(x:.2f)$`：本子集不发 str_from_*_prec/str_pad，直接回退。
    [[nodiscard]] static auto top_level_format_spec(std::string_view text) -> std::string_view;
    /// 在**子 token 流**上发射一个插值片段表达式（表达式必须恰好一个）。
    auto emit_interp_expr(std::string_view text, const Token& at_tok, ValueTy& out) -> bool;
    /// 插值串：按源序发"字面块 print_str / 表达式 print_*"。
    auto emit_interp_segments(std::string_view text, const Token& tok) -> bool;
    /// 普通格式串：`{}` 占位 + `{{`/`}}` 转义（与 lower 的扫描算法逐条一致）。
    auto emit_fmt_segments(std::string_view fmt) -> bool;
    /// 解析一个打印实参并按静态类型分派 print_*。
    auto emit_next_arg() -> bool;
    /// 把一个已在栈顶的值交给对应的 print_* 导入。
    auto emit_print_value(const ValueTy& value) -> bool;
    /// 一个格式说明符实参：字符串化（可选精度/进制）→ 可选宽度填充 → print_str。
    auto emit_print_spec(const ValueTy& value, char kind, std::uint32_t width, int align,
                         int prec) -> bool;
    /// `std::println(...)` / `std::print(...)`（`(` 已消费）。
    auto emit_print_call(std::string_view callee, ValueTy& out) -> bool;

    // ———— 用户值类型（阶段 B1：标量成员 + 内嵌值类型）————
    [[nodiscard]] auto type_index_of_name(std::string_view name) const -> std::uint32_t;
    /// 顶层 `Name: [@value] type = { ... }`：解析字段布局与方法签名，函数体只记 token 区间。
    auto parse_user_type_decl() -> bool;
    /// 解析类型体（从 `{` 之后开始）：字段/方法/布局/方法槽；`is_enum` 时解析枚举成员。
    auto parse_type_body(std::string_view name, bool is_value, bool is_enum,
                         bool is_interface) -> bool;
    /// 成员类型：内置标量名或已声明的用户类型名。
    auto parse_member_type(FieldDef& field) -> bool;
    /// 只看前方 token 是否是 `std::string`（用于给出"字符串成员待后续阶段"的明确回退）。
    [[nodiscard]] auto at_std_string_type() const -> bool;
    /// 从 `i` 扫到同层的 `;`（括号/花括号/方括号配平），成功时 `i` 指向 `;`。
    [[nodiscard]] auto scan_to_semicolon(std::size_t& i) const -> bool;
    /// 方法形参表：`(out this, that: Vec2)`；`that` 也可省略类型（= 所属类型）。
    auto parse_method_params(std::vector<ParamSpec>& params, ThisMode& this_mode,
                             std::uint32_t owner_type) -> bool;
    /// `operator` + 紧邻符号 → `operator@`（含 `operator[]`）。
    auto parse_operator_name(std::string& out) -> bool;
    /// 恢复帧指针（每个 return 路径与函数尾部都发）。
    void restore_frame();
    /// 方法返回类型：`-> T` / `-> std::strong_ordering`（无体比较）/ 无。
    auto parse_method_return(MethodDef& method) -> bool;
    /// 记录方法体的 token 区间（`= { ... }` / `= expr;` / `;`）。
    auto scan_method_body(MethodDef& method) -> bool;
    /// 在类型的方法表里按名字找（运算符名形如 `operator+`）。
    [[nodiscard]] auto find_method(std::uint32_t type, std::string_view name) const
        -> const MethodDef*;
    /// 类型解析完后，逐个回放记录下来的函数体 token 区间并发射。
    auto emit_method_bodies() -> bool;
    /// 发射一个方法体：调用前 `cur_` 已定位到 `{` 或表达式起点。
    auto emit_method_body(std::uint32_t slot_index, const std::vector<ParamSpec>& params,
                          std::uint32_t this_type, bool is_dtor) -> bool;
    /// 在当前帧里分配一个用户类型对象，返回它的地址局部（局部变量已 `local.set`）。
    auto alloc_object_slot(std::uint32_t type) -> std::uint32_t;
    /// 在当前帧里分配 `size` 字节（按 `align` 对齐），返回地址局部（已 `local.set`）。
    auto alloc_raw_slot(std::uint32_t size, std::uint32_t align) -> std::uint32_t;
    /// `std::vector<T>` 类型：解析 `std :: vector < T >`。
    auto parse_vec_type(VecInfo& info) -> bool;
    /// 消费 `std :: vector`（不消费 `<T>`）。
    auto match_std_vector_prefix() -> bool;
    /// 消费一个类型右尖括号：`>>` 拆成两个 `>`（嵌套模板 `vector<pair<...>>`）。
    auto consume_type_gt() -> bool;
    /// `std::vector<T>()`：12 字节头零初始化，返回值 = 头地址。
    auto emit_vec_new(const VecInfo& info, ValueTy& out) -> bool;
    /// `v.push_back(elem)`：容量不足翻倍扩容，再把元素拷贝构造/写入新槽。
    auto emit_vec_push(std::uint32_t vec_addr, const VecInfo& info, ValueTy& elem) -> bool;
    /// 容器析构：逆序（按 AST 路径是 0→len-1 的顺序）调用元素析构，再把 len 清零。
    void emit_vec_destroy(std::uint32_t vec_addr, const VecInfo& info);
    /// `v[i]`：元素地址 = ptr + i*esize；用户类型返回地址，标量返回值。
    auto emit_vec_index(std::uint32_t vec_addr, const VecInfo& info, ValueTy idx, ValueTy& out)
        -> bool;
    /// 消费 `std :: pair`（不含 `<K,V>`）。
    auto match_std_pair_prefix() -> bool;
    /// `std::pair<std::string, i64>`（06 用到的唯一形态）。
    auto parse_pair_type(std::uint32_t& out) -> bool;
    /// `std::expected<i64, std::string>`：合成为用户值类型（ok/v/e 三字段）。
    auto parse_expected_type(std::uint32_t& out) -> bool;
    auto ensure_expected_type() -> std::uint32_t;
    /// 把 `return 值;` / `return std::unexpected(s);` 构造成 expected 对象（ok/v/e）。
    auto emit_expected_return(ValueTy& value, std::uint32_t& obj_out) -> bool;
    /// 合成 pair 类型（复用用户类型的布局/字段访问/拷贝机制）。
    auto ensure_pair_type() -> std::uint32_t;
    /// 构造一个 pair 值（first=字符串句柄，second=i64），返回对象地址局部。
    auto emit_pair_new(std::uint32_t& addr_out) -> bool;
    /// 容器成员：`.push_back(e)` / `.size()` / `.empty()` / `.clear()` / `[i]`。
    auto emit_vec_member_chain(const VecInfo& info, std::uint32_t vec_addr, ValueTy& out) -> bool;
    /// 字符串成员：`.size()` / `.contains(s)` / `.to_upper()` / `.replace(a,b)` / ...
    auto emit_str_member_chain(std::uint32_t str_local, ValueTy& out) -> bool;
    /// 合成 `std::optional<T>` 类型（tag@0 + value 内联）。
    auto ensure_optional_type(wasm::ValType elem) -> std::uint32_t;
    /// 对堆上对象按 4 字节写零（make_unique 的零初始化）。
    auto emit_zero_at(std::uint32_t type, std::uint32_t addr_local) -> bool;
    /// 宿主类成员（§9.3）：方法 `cls.member`、字段 `cls.member.get/.set`。
    auto emit_host_member(const std::string& cls, std::uint32_t handle_local,
                          std::string_view member, ValueTy& out) -> bool;
    /// 合成 `std::error` 类型（code@0 + category@8 + message@16）。
    auto ensure_error_type() -> std::uint32_t;
    /// `std::sort/unique/sum/find`（对 `std::vector<i64>` 的自由函数）。
    auto emit_std_algo(std::string_view callee, ValueTy& out) -> bool;
    /// `std::fs::File` 成员：`read_all()` / `is_open()` / `write(s)` / `close()`。
    auto emit_file_member_chain(std::uint32_t handle, ValueTy& out) -> bool;
    /// 字符串值上的方法链：`s.repeat(2).substr(0, 4)`。
    auto emit_str_chain(std::uint32_t str_local, ValueTy& out) -> bool;
    /// `std::to_string(x)`：整数/浮点/布尔/字符串。
    auto emit_to_string(ValueTy& out) -> bool;
    /// `std::min(a,b)` / `std::max(a,b)` / `std::abs(x)`（标量）。
    auto emit_minmax_abs(std::string_view name, ValueTy& out) -> bool;
    /// `std::map<K,V>` 类型（键限 std::string，值限 i64）。
    auto parse_map_type(MapInfo& info) -> bool;
    /// `std::set<T>` 类型（元素限 i64）。
    auto parse_set_type(MapInfo& info) -> bool;
    /// `std::map<...>()` / `std::set<...>()`：宿主句柄。
    auto emit_map_new(const MapInfo& info, ValueTy& out) -> bool;
    /// map/set 成员：`[key]` / `.size()` / `.contains(k)`。
    auto emit_map_member_chain(const MapInfo& info, std::uint32_t handle, ValueTy& out) -> bool;
    /// `m[key] = v` / `m[key] += d`：下标赋值（语句层）。
    auto emit_map_assign() -> bool;
    /// 预判 `name [ ... ] =` / `name [ ... ] +=` 形态（不消费 token）。
    [[nodiscard]] auto looks_like_map_assign() const -> bool;
    /// 预判 `(a, b) := ...` 多值绑定形态。
    [[nodiscard]] auto looks_like_multi_bind() const -> bool;
    /// 多值绑定：`(q, r) := f(...)`。
    auto emit_multi_bind() -> bool;
    /// `static n: i64 = 0;`：模块级全局（一次初始化，跨调用持久）。
    auto emit_static_decl() -> bool;
    /// 把 `address_local` 指向的对象清零（按字段宽度逐段 store 0）。
    void emit_zero_init(std::uint32_t type, std::uint32_t address_local);
    /// 成员默认值：按字段声明序回放初值 token 并写入 `address_local`。
    auto emit_member_defaults(std::uint32_t type, std::uint32_t address_local) -> bool;
    /// 把 `src_local` 指向的对象逐字段复制到 `dst_local`（位拷贝）。
    void emit_copy_object(std::uint32_t type, std::uint32_t dst_local, std::uint32_t src_local);
    /// 把 `src_local` 指向的对象"按值"复制到 `dst_local`：有用户拷贝构造就调用它，
    /// 否则逐成员位拷贝（sret 返回仍走位拷贝，不在这里）。
    void emit_copy_value(std::uint32_t type, std::uint32_t dst_local, std::uint32_t src_local);
    /// `Type(...)`：临时对象 + 零初始化 + 成员默认值 + 匹配的构造函数。
    auto emit_construct_expr(std::uint32_t type, ValueTy& out) -> bool;
    /// `receiver.field` / `receiver.method(...)` / `receiver[i]` 的公共入口，
    /// `address_local` 里是接收者地址（已 `local.set`）。
    auto emit_member_chain(std::uint32_t type, std::uint32_t address_local, ValueTy& out) -> bool;
    /// 在已求值的接收者地址上调用方法：`(...)` 形参表或 `[i]` 下标形态。
    auto emit_method_invoke(std::uint32_t address_local, const MethodDef& method, bool bracket,
                            ValueTy& out) -> bool;
    /// 用户类型二元运算（`+ - * / == != < <= > >=`）；右值地址已在栈顶。
    auto emit_user_binary(Tok op, std::uint32_t type, std::uint32_t lhs_local, ValueTy& out) -> bool;
    /// 无体 `operator==` / `<=>` 的内联成员比较（结果 bool）。
    auto emit_member_compare(std::uint32_t type, Tok op, std::uint32_t lhs_local,
                             std::uint32_t rhs_local, ValueTy& out) -> bool;
    /// 把一个用户类型值（地址在 `src_local`）复制到 sret 目的地址（`sret_slot_`）。
    void emit_sret_store(std::uint32_t type, std::uint32_t src_local);
    /// 本函数返回用户类型时，在 `return expr;` 里把值交给 sret 目的地址。
    auto emit_user_return(ValueTy& value) -> bool;
    /// 顶层函数是否返回用户类型（签名收集时决定）。
    void apply_return_type(std::uint32_t slot_index, const Token& name_tok);

    // ———— 模块级标量 ————
    /// 顶层 `name: T = <字面量>;` → 可变 wasm global。
    auto parse_global_scalar() -> bool;
    [[nodiscard]] auto find_global(std::string_view name) const -> const GlobalVar*;

    // ———— 表达式（发射即求值顺序）————
    auto emit_expr(ValueTy& out, wasm::ValType expected) -> bool;
    auto emit_binary(int min_bp, ValueTy& out, wasm::ValType expected) -> bool;
    auto emit_unary(ValueTy& out, wasm::ValType expected) -> bool;
    auto emit_primary(ValueTy& out, wasm::ValType expected) -> bool;
    auto emit_call(std::string_view name, const Token& name_tok, ValueTy& out) -> bool;
    auto emit_binop(Tok op, ValueTy& out, const ValueTy& rhs) -> bool;
    /// 把栈顶值转成 `want`（empty 表示"不要求"）。只做隐式**加宽**，收窄一律回退。
    auto coerce(ValueTy& value, wasm::ValType want) -> bool;

    // ———— 语句 ————
    auto emit_block(bool& terminates) -> bool;
    auto emit_stmt(bool& terminates) -> bool;
    auto emit_if(bool& terminates) -> bool;
    /// `elif` 链（等价于 `else if`）。
    auto emit_elif(bool& terminates) -> bool;
    /// `inspect (x) { is 字面量 => {} is _ => {} }`（顺序匹配的 if 链）。
    auto emit_inspect(bool& terminates) -> bool;
    /// 前向用户类型：签名里出现未声明类型名 → 延迟回放（§12.1 占位/回填精神）。
    [[nodiscard]] auto signature_types_known() -> bool;
    /// 跳过 `( ... ) -> T [requires ...] = 体` 到体结束。
    auto skip_function_decl() -> bool;
    std::vector<std::pair<std::string, std::pair<std::size_t, std::size_t>>> deferred_funcs_{};
    /// 插值片段解析期间暂存的主流（泛型实例化回放 body 要用主流 token 空间）。
    syntax::TokenStream* main_ts_{nullptr};
    std::size_t main_cur_{0};
    /// 消费 `=>`（inspect 分支）。
    auto scan_fat_arrow() -> bool;
    /// 跳过一个 `{ ... }` 块（inspect 的静态分支体）。
    auto skip_balanced_brace() -> bool;
    auto emit_while() -> bool;
    auto emit_for() -> bool;
    /// `for <容器表达式> do (v) { ... }`：vector / map / set 迭代。
    auto emit_range_for() -> bool;
    /// `throw(expr);`：写 payload/type/flag，再走离开序列（析构 + 返回）。
    auto emit_throw() -> bool;
    /// `try { ... } catch(e: T) { ... }`（异常表 + 类型匹配 + 兜底）。
    auto emit_try() -> bool;
    /// `rethrow();`：保留 payload，重新置 flag 并离开当前函数。
    auto emit_rethrow() -> bool;
    /// 契约失败消息（`contract pre/post violated: <函数名>`）+ 换行，与 AST 路径同文。
    void emit_contract_message(std::string_view prefix);
    /// 语句后的异常传播检查：try 内 → br 到 try 退出块；否则 → 恢复帧 + return。
    auto emit_exn_check() -> bool;
    /// 展开到指定对象作用域深度（throw 在 try 内只展开 try 块的局部）。
    void destroy_scopes_to(std::size_t depth);
    /// 入口契约检查：条件为假 → trap（unreachable）。
    auto emit_pre_checks() -> bool;
    /// 返回契约检查：把返回值绑定为 `post(r: ...)` 的 r，条件为假 → trap。
    auto emit_post_checks(const Binding& ret) -> bool;
    /// 冒泡排序：`cmp(元素地址 a, 元素地址 b)` 为真则交换（与 lower 的 sort 一致）。
    auto emit_sort_call(std::uint32_t vec_addr, const VecInfo& info,
                        std::uint32_t cmp_funcidx) -> bool;
    /// 发射被提升的 lambda 函数体（模块收尾）。
    auto emit_lambda_bodies() -> bool;
    /// 通用 lambda（回调）：`:(params) [-> R] = { body }` → 内部函数 + funcref 槽号。
    auto parse_callback_lambda(ValueTy& out) -> bool;
    auto emit_return(bool& terminates) -> bool;
    auto emit_binding() -> bool;
    /// `a += b` 等复合赋值：用户类型走 `operator@=` 成员函数，标量走 load/op/store。
    auto emit_compound_assign() -> bool;
    auto emit_break_continue(bool is_break) -> bool;
    auto expect_semicolon() -> bool;

    // ———— 顶层 ————
    auto emit_toplevel_function() -> bool;
    auto finish_module() -> Result;
    [[nodiscard]] auto slot_of(std::string_view name) const -> std::uint32_t;
    /// 预扫描调用实参个数（`(` 到匹配 `)` 的顶层逗号数）。
    [[nodiscard]] auto count_call_args() const -> std::size_t;
    auto reserve_slot(std::string_view name, wasm::FuncType type, SourcePos pos, bool deduced)
        -> std::uint32_t;
    auto collect_signatures() -> bool;
    auto scan_one_signature(std::size_t i, std::string_view& name, wasm::FuncType& type,
                            bool& deduced, bool& bool_result, SourcePos& pos, std::size_t& next)
        const -> bool;
    auto skip_balanced(std::size_t& i, Tok open, Tok close) const -> bool;

    std::shared_ptr<const SourceFile> src_{};
    syntax::TokenStream ts_{};
    Options opt_{};

    Outcome outcome_{Outcome::compiled};
    std::string reason_{};
    SourcePos fallback_pos_{};
    std::vector<Diagnostic> diags_{};

    wasm::ModuleBuilder builder_{};
    wasm::CodeBuilder cb_{};
    std::vector<wasm::ValType> locals_{};
    std::vector<Scope> scopes_{};
    std::vector<LoopCtx> loops_{};
    std::vector<FnSlot> slots_{};
    std::unordered_map<std::string_view, std::uint32_t> by_name_{};

    std::size_t cur_{0};
    std::uint32_t open_labels_{0};
    std::uint32_t param_count_{0};
    std::uint32_t expr_depth_{0};
    std::uint32_t local_slots_total_{0};
    bool scan_done_{false};
    wasm::ValType fn_result_{wasm::ValType::empty};

    /// vtable：类型下标 → 数据段偏移（虚方法表：方法 funcidx + 虚析构）。
    std::map<std::uint32_t, std::uint32_t> vtable_addr_{};
    std::vector<PendingVptr> pending_vptr_{};
    /// funcref 表（槽 → funcidx；槽 0 留空，回调槽号从 1 开始）。
    std::vector<std::uint32_t> funcref_funcidxs_{};
    /// 字符串常量池（数据段）：与 AST 路径同布局，去重同 AST 的 `intern_string`。
    std::string string_blob_{};
    std::unordered_map<std::string, std::uint32_t> string_offsets_{};
    /// 宿主导入的 funcidx（`kNoSlot` = 未登记）。只在顶层预扫描里一次填满。
    std::array<std::uint32_t, static_cast<std::size_t>(HostFn::count)> host_idx_{};
    std::vector<std::string> host_modules_used_{};
    /// 宿主模块符号的导入下标（"mod::name" → funcidx）。
    std::map<std::string, std::uint32_t> host_sym_funcidx_{};
    /// 脚本模块导入的 funcidx：`module_funcidx_[模块下标][导出下标]`。
    /// 与宿主导入同一次预扫描里填满；`kNoSlot` = 未登记（不会发生，防御内部错序）。
    std::vector<std::vector<std::uint32_t>> module_funcidx_{};
    /// 是否已经声明过本地函数槽（= funcidx 空间里导入之后的部分已经开张）。
    /// 之后任何新导入都会让已发出的 `call` 立即数错位，必须当场报内部错误。
    bool funcs_declared_{false};

    // ———— 用户值类型（阶段 B1）————
    std::vector<TypeDef> types_{};
    std::unordered_map<std::string_view, std::uint32_t> type_by_name_{};
    /// 帧指针局部（`kNoSlot` = 本函数没有对象槽，不需要恢复 fp）。
    std::uint32_t fp_local_{kNoSlot};
    /// 返回用户类型时的隐藏 sret 形参槽（= 最后一个参数）。
    std::uint32_t sret_slot_{kNoSlot};
    /// 当前方法的 `this` 类型（裸成员名 `x` 用它换成 `this->x`）。
    std::uint32_t cur_this_type_{kNoSlot};
    /// 当前函数的返回用户类型（`kNoSlot` = 不是用户类型返回）。
    std::uint32_t fn_ret_user_{kNoSlot};
    /// 当前函数的多值返回类型（空 = 单值/void）。
    std::vector<wasm::ValType> fn_multi_rets_{};
    /// 当前函数的 out 形参结果类型（空 = 无 out）。
    std::vector<wasm::ValType> fn_out_types_{};
    std::optional<VecInfo> fn_ret_vec_{};
    std::optional<MapInfo> fn_ret_map_{};
    /// 当前函数返回 expected（合成类型下标）：返回路径要构造 ok/v/e。
    std::uint32_t fn_ret_expected_{kNoSlot};
    /// 本模块是否真的用到过帧区（决定 finish 时是否预留内存/全局 0）。
    bool frame_used_{false};
    /// 对象帧指针的 wasm 全局索引（0 号；`kNoSlot` = 没登记）。
    std::uint32_t fp_global_{kNoSlot};
    /// 顶层是否已解析过至少一个用户类型（`parse_user_type_decl` 在 run 里调用）。
    bool types_parsed_{false};
    /// 待发射的方法体：(类型下标, 方法下标)。
    std::vector<std::pair<std::uint32_t, std::uint32_t>> pending_methods_{};
    /// 成员默认值回放时的"当前地址局部"（成员默认值里访问其它字段时用）。
    std::uint32_t default_addr_local_{kNoSlot};
    /// 正在回放成员默认值（此时裸成员名解析为 `default_addr_local_ + offset`）。
    bool in_member_default_{false};

    // ———— 对象生命周期（析构）————
    /// 每层作用域里需要析构的局部对象；块退出逆序析构。
    std::vector<std::vector<ObjEntry>> obj_scopes_{};
    /// 当前语句里构造的临时对象；语句结束逆序析构（被绑定接管的除外）。
    std::vector<ObjEntry> stmt_temps_{};
    /// 类型是否需要析构（自身有 dtor，或某个内嵌值类型字段需要）。
    [[nodiscard]] auto type_needs_dtor(std::uint32_t type) const -> bool;
    /// 在对象上调用用户析构（带 live 守卫）；`kNoSlot` 类型的 dtor 直接跳过。
    void emit_destroy_object(const ObjEntry& entry);
    /// 一个需要析构的临时对象：登记到当前语句的待析构列表。
    void note_temp_object(std::uint32_t type, std::uint32_t addr_local);
    /// 逆序析构当前语句的临时对象（`mark` 之后的全部）。
    void flush_stmt_temps(std::size_t mark);
    /// 合成 pair 类型的类型下标（首次用到 `std::pair<std::string,i64>` 时创建）。
    struct PostClause {
        std::string name;
        std::size_t start{0};
        std::size_t end{0};
    };
    std::vector<std::pair<std::size_t, std::size_t>> pre_clauses_{};
    /// sort 的比较器 lambda：提升为内部函数（收尾统一发射）。
    struct PendingLambda {
        std::uint32_t slot{0};
        std::size_t start{0};
        std::size_t end{0};
        std::uint32_t user_type{kNoSlot};
        std::string p0{};
        std::string p1{};
        /// sort 比较器（pair 形态）；否则是通用 lambda（params/ret）。
        bool is_sort_cmp{false};
        std::vector<std::pair<std::string, wasm::ValType>> params{};
        wasm::ValType ret{wasm::ValType::empty};
    };
    std::vector<PendingLambda> pending_lambdas_{};
    std::vector<PostClause> post_clauses_{};
    /// `>>` 拆分状态：嵌套模板类型（`vector<pair<...>>`）用。
    bool type_gt_split_{false};
    /// 当前顶层函数名（契约失败消息用）。
    std::string_view cur_fn_name_{};
    /// 异常（§23.1）：flag/payload/type 三个模块全局（只有出现 throw/try 时才分配）。
    std::uint32_t exn_flag_{kNoSlot};
    std::uint32_t exn_payload_{kNoSlot};
    std::uint32_t exn_type_{kNoSlot};
    bool saw_exceptions_{false};
    /// 当前 try 块的退出标签（absolute open_labels_ 下标）。
    std::vector<std::size_t> try_exit_stack_{};
    /// 正在发射析构方法：析构是 noexcept（§23.3），不做异常传播检查。
    bool in_dtor_{false};
    /// 进入 try 时的对象作用域深度：throw 只展开到这一层（外层对象不动）。
    std::vector<std::size_t> try_obj_depth_{};
    /// 合成 expected 类型（`std::expected<i64, std::string>`）。
    std::uint32_t expected_type_{kNoSlot};
    /// 泛型函数定义（单态化：每个实参类型组合一份独立代码）。
    struct GenericFn {
        std::string_view name{};
        std::vector<std::string> type_params{};  ///< `<T: type>` 的名字
        std::vector<std::string> param_names{};
        std::vector<std::string> param_types{};  ///< 形参类型名（"T"/具体名）；deduced = ""
        std::vector<std::string> param_constraints{};  ///< 类型参数约束（"Small" 等；与 type_params 对齐）
        std::string ret_type{};                  ///< 返回类型名（"_" = 推导，"" = void）
        std::size_t body_start{0};
        std::size_t body_end{0};
        SourcePos pos{};
    };
    std::map<std::string, GenericFn> generic_fns_{};
    /// 实例缓存：键 = 函数名 + 类型键列表；值 = 槽下标。
    std::map<std::string, std::uint32_t> generic_instances_{};
    /// 泛型类型定义（`Name: <T: type> type = { ... }`）：使用点实例化。
    struct GenericType {
        std::string_view name{};
        std::vector<std::string> type_params{};
        std::size_t body_start{0};  ///< 指向 `{`
        SourcePos pos{};
    };
    /// concept 定义：`Name: concept = (T) -> bool = { return <pred>; };`
    struct ConceptDef {
        std::string_view name{};
        std::string_view param{};
        std::size_t body_start{0};  ///< 指向 '{'
    };
    std::map<std::string, ConceptDef> concepts_{};
    /// 解析 concept 定义（消费到 `;`）。
    auto parse_concept_decl() -> bool;
    /// 编译期求值 concept 约束（`T is integer` 等）；不满足返回 false。
    auto eval_concept(std::string_view name, wasm::ValType w, std::uint32_t u) -> bool;
    auto eval_concept_pred(std::string_view param, wasm::ValType w, std::uint32_t u, bool& out)
        -> bool;
    auto eval_concept_atom(std::string_view param, wasm::ValType w, std::uint32_t u, bool& out)
        -> bool;
    std::map<std::string, GenericType> generic_types_{};
    std::map<std::string, std::uint32_t> generic_type_instances_{};
    /// 合成 optional 类型（键 = 元素 wasm 类型）。
    std::map<wasm::ValType, std::uint32_t> optional_types_{};
    /// 合成 std::error 类型下标。
    std::uint32_t error_type_{kNoSlot};
    /// 类型别名（`name : type == Target`）：名字 → wasm 类型 / 用户类型下标。
    std::map<std::string, std::pair<wasm::ValType, std::uint32_t>> alias_types_{};
    /// 解析类型别名声明（消费到 `;`）。
    auto parse_type_alias() -> bool;
    /// namespace 前缀（`util::`），声明期拼接到函数名。
    std::string ns_prefix_{};
    /// 解析 namespace 块（成员名带前缀登记）。
    auto parse_namespace() -> bool;
    /// 解析对象别名声明（常量全局，消费到 `;`）。
    auto parse_object_alias() -> bool;
    /// requires 子句：编译期求值常量表达式（false → 声明不可用）。
    auto eval_const_bool(bool& out) -> bool;
    auto eval_const_int(std::int64_t& out) -> bool;
    /// 当前实例化的类型参数映射（本示例集只有一个类型参数 T）。
    std::string_view type_param_name_{};
    wasm::ValType type_param_wasm_{wasm::ValType::empty};
    std::uint32_t type_param_user_{kNoSlot};
    /// 实参值的类型键（实例化去重用）。
    auto type_key(const ValueTy& v) const -> std::string;

    /// 发射一个泛型函数的实例体（独立 CodeBuilder + 形参绑定 + 回放）。
    auto emit_generic_body(std::uint32_t slot, const GenericFn& gen,
                           const std::vector<wasm::ValType>& inst,
                           const std::vector<std::uint32_t>& inst_user, wasm::ValType ret,
                           std::uint32_t ret_user) -> bool;
    /// 泛型调用：实参求值 → 类型键 → 实例化 → 调用。
    auto emit_generic_call(std::string_view name, const Token& name_tok, ValueTy& out) -> bool;
    /// 泛型声明：记录类型参数表、形参名/类型名与函数体 token 区间（不发射）。
    auto emit_generic_function() -> bool;
    /// 泛型类型实例化：`Name<...>` 构造（创建实例 TypeDef 并默认构造）。
    auto emit_generic_type_construct(std::string_view name, ValueTy& out) -> bool;
    std::uint32_t pair_type_{kNoSlot};
    /// 合成类型的名字（TypeDef::name 是 string_view，必须指向稳定存储）。
    std::deque<std::string> synth_names_{};
    /// 逆序析构当前所有作用域的局部对象（return 离开全部作用域时用）。
    void destroy_all_scopes();
    /// 把一个临时对象从"语句级待析构"里移除（被绑定/返回值接管）。
    void take_stmt_temp(std::uint32_t addr_local);
    /// `Type{ .x = ..., .y = ... }`：花括号聚合初始化。
    auto emit_brace_init(std::uint32_t type, ValueTy& out) -> bool;
    /// `v.x *= k` / `v.x = k`：成员链赋值（含复合赋值）。
    auto emit_member_assign() -> bool;

    // ———— 模块级标量 ————
    std::vector<GlobalVar> globals_{};
    std::unordered_map<std::string_view, std::uint32_t> global_by_name_{};

    // ———— 占位符 + 回填（§12.1）————
    /// 当前函数里待回填的全局引用。
    std::vector<PendingGlobalPatch> cur_pending_globals_{};
    std::vector<PendingVptr> cur_pending_vptr_{};
    /// 已发射完、等模块收尾统一回填并 define 的函数体。
    std::vector<DeferredBody> deferred_bodies_{};
    /// 发一个 `global.get/set` 占位并登记回填项。
    void note_pending_global(std::string_view name, wasm::ValType value_type, SourcePos at, bool is_write);
};

// ————————————————————————————————————————————————————————————————
// 类型
// ————————————————————————————————————————————————————————————————

auto Emitter::builtin_type(Tok k) const -> std::optional<wasm::ValType> {
    switch (k) {
        case Tok::kw_i32:
        case Tok::kw_int32: return wasm::ValType::i32;
        case Tok::kw_i64:
        case Tok::kw_int64: return wasm::ValType::i64;
        case Tok::kw_f64:
        case Tok::kw_float64:
        case Tok::kw_double: return wasm::ValType::f64;
        case Tok::kw_bool: return wasm::ValType::i32;  // bool 在 wasm 里就是 i32
        case Tok::kw_int:
            if (opt_.allow_type_alias) return wasm::ValType::i32;
            return std::nullopt;
        default: return std::nullopt;
    }
}

auto Emitter::scan_type_at(std::size_t& i, wasm::ValType& type) const -> bool {
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    if (i > last) return false;
    const auto found = builtin_type(toks()[i].kind);
    if (!found) return false;
    type = *found;
    ++i;
    return true;
}

auto Emitter::parse_type(wasm::ValType& type) -> bool {
    // 类型别名：`MyInt : type == i64;` → 展开为 i64。
    if (kind() == Tok::identifier) {
        const auto it = alias_types_.find(std::string{text()});
        if (it != alias_types_.end()) {
            type = it->second.first;
            (void)take();
            return true;
        }
    }
    std::size_t i = cur_;
    if (!scan_type_at(i, type)) {
        return bail("类型名不在子集内（只支持 i32/i64/f64/bool 及其别名）");
    }
    cur_ = i;
    return true;
}

// ————————————————————————————————————————————————————————————————
// 作用域 / 局部
// ————————————————————————————————————————————————————————————————

auto Emitter::alloc_local(wasm::ValType type) -> std::uint32_t {
    const auto index = param_count_ + static_cast<std::uint32_t>(locals_.size());
    locals_.push_back(type);
    ++local_slots_total_;
    return index;
}

void Emitter::declare_name(std::string_view name, Binding binding) {
    if (!scopes_.empty()) scopes_.back().names.emplace_back(name, binding);
}

auto Emitter::lookup_local(std::string_view name) const -> const Binding* {
    for (auto scope = scopes_.rbegin(); scope != scopes_.rend(); ++scope) {
        for (auto it = scope->names.rbegin(); it != scope->names.rend(); ++it) {
            if (it->first == name) return &it->second;
        }
    }
    return nullptr;
}

auto Emitter::enter_expr() -> bool {
    if (++expr_depth_ > std::min(opt_.max_depth, kMaxDirectDepth)) {
        --expr_depth_;
        return bail("表达式嵌套超过直发器预算");
    }
    return true;
}

/// `return (a, b);` 才是多值返回；`return (x + 1);` 只是带括号的普通表达式。
/// 判定与解析器 `paren_has_top_level_comma` 同构：只看与当前 '(' 配对的括号内**顶层**逗号。
auto Emitter::paren_has_top_level_comma() const -> bool {
    if (kind() != Tok::l_paren) return false;
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    int depth = 0;
    for (std::size_t i = cur_; i <= last; ++i) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_paren || k == Tok::l_brace || k == Tok::l_square) {
            ++depth;
            continue;
        }
        if (k == Tok::r_paren || k == Tok::r_brace || k == Tok::r_square) {
            --depth;
            if (depth <= 0) return false;
            continue;
        }
        if (k == Tok::eof) return false;
        if (k == Tok::comma && depth == 1) return true;
    }
    return false;
}

// ————————————————————————————————————————————————————————————————
// 用户值类型（阶段 B1）：布局 / 对象帧 / 构造 / 拷贝
// ————————————————————————————————————————————————————————————————

namespace {

/// 向上取整到 `a` 的倍数（`a` 必须是 1/2/4/8）。
[[nodiscard]] auto align_up_u32(std::uint32_t v, std::uint32_t a) -> std::uint32_t {
    return a <= 1 ? v : (v + a - 1) / a * a;
}

/// 字段的 wasm 宽度（与 sema 的 prim_size 一致：bool=1、i32=4、i64/f64=8）。
[[nodiscard]] auto field_width(bool is_bool, wasm::ValType t) -> std::uint32_t {
    if (is_bool) return 1;
    return (t == wasm::ValType::i64 || t == wasm::ValType::f64) ? 8u : 4u;
}

[[nodiscard]] auto log2_of_width(std::uint32_t width) -> std::uint32_t {
    switch (width) {
        case 1: return 0;
        case 2: return 1;
        case 8: return 3;
        default: return 2;
    }
}

[[nodiscard]] auto scalar_load_op(bool is_bool, wasm::ValType t, std::uint32_t width) -> wasm::Op {
    if (is_bool || width == 1) return wasm::Op::i32_load8_u;
    if (width == 2) return wasm::Op::i32_load16_u;
    if (t == wasm::ValType::i64) return wasm::Op::i64_load;
    if (t == wasm::ValType::f64) return wasm::Op::f64_load;
    return wasm::Op::i32_load;
}

[[nodiscard]] auto scalar_store_op(bool is_bool, wasm::ValType t, std::uint32_t width) -> wasm::Op {
    if (is_bool || width == 1) return wasm::Op::i32_store8;
    if (width == 2) return wasm::Op::i32_store16;
    if (t == wasm::ValType::i64) return wasm::Op::i64_store;
    if (t == wasm::ValType::f64) return wasm::Op::f64_store;
    return wasm::Op::i32_store;
}

/// 标量字段的比较指令（用于无体 `operator==` / `<=>` 的内联比较）。
[[nodiscard]] auto scalar_eq_op(wasm::ValType t) -> wasm::Op {
    if (t == wasm::ValType::i64) return wasm::Op::i64_eq;
    if (t == wasm::ValType::f64) return wasm::Op::f64_eq;
    return wasm::Op::i32_eq;
}

[[nodiscard]] auto scalar_lt_op(wasm::ValType t) -> wasm::Op {
    if (t == wasm::ValType::i64) return wasm::Op::i64_lt_s;
    if (t == wasm::ValType::f64) return wasm::Op::f64_lt;
    return wasm::Op::i32_lt_s;
}

[[nodiscard]] auto scalar_gt_op(wasm::ValType t) -> wasm::Op {
    if (t == wasm::ValType::i64) return wasm::Op::i64_gt_s;
    if (t == wasm::ValType::f64) return wasm::Op::f64_gt;
    return wasm::Op::i32_gt_s;
}

}  // namespace

auto Emitter::type_index_of_name(std::string_view name) const -> std::uint32_t {
    if (!type_param_name_.empty() && name == type_param_name_ && type_param_user_ != kNoSlot) {
        return type_param_user_;
    }
    const auto it = type_by_name_.find(name);
    return it == type_by_name_.end() ? kNoSlot : it->second;
}

auto Emitter::find_method(std::uint32_t type, std::string_view name) const -> const MethodDef* {
    if (type >= types_.size()) return nullptr;
    for (const auto& m : types_[type].methods) {
        if (m.name == name) return &m;
    }
    return nullptr;
}

auto Emitter::parse_member_type(FieldDef& field) -> bool {
    if (const auto bt = builtin_type(kind())) {
        field.kind = FieldKind::scalar;
        field.type = *bt;
        field.is_bool = (kind() == Tok::kw_bool);
        field.size = field_width(field.is_bool, field.type);
        (void)take();
        return true;
    }
    if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
        kind(2) == Tok::identifier && text(2) == "vector") {
        VecInfo vi{};
        if (!parse_vec_type(vi)) return false;
        field.kind = FieldKind::vec;
        field.vec = vi;
        field.type = wasm::ValType::i32;
        field.size = 12;
        return true;
    }
    if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
        kind(2) == Tok::identifier && text(2) == "fs" && kind(3) == Tok::colon_colon &&
        kind(4) == Tok::identifier && text(4) == "File") {
        (void)take();
        (void)take();
        (void)take();
        (void)take();
        (void)take();
        field.kind = FieldKind::host;
        field.host = HostKind::file;
        field.type = wasm::ValType::i32;
        field.size = 4;
        return true;
    }
    if (at_std_string_type()) {
        if (!match_std_string_type()) return bail("`std::string` 成员解析失败");
        field.kind = FieldKind::str;
        field.type = wasm::ValType::i32;
        field.size = 4;
        return true;
    }
    if (kind() == Tok::identifier && text() == type_param_name_ && type_param_user_ == kNoSlot &&
        type_param_wasm_ != wasm::ValType::empty) {
        // 类型参数实例化为标量（`v: T` / `x: T`）。
        (void)take();
        field.kind = FieldKind::scalar;
        field.type = type_param_wasm_;
        field.size = field_width(false, type_param_wasm_);
        return true;
    }
    if (kind() == Tok::identifier) {
        const auto name = text();
        const auto ti = type_index_of_name(name);
        if (ti == kNoSlot) {
            return bail(std::format("成员类型 '{}' 不是已声明的用户值类型（顺序敏感：类型必须先定义）",
                                    name));
        }
        (void)take();
        field.kind = FieldKind::user;
        field.user_type = ti;
        field.size = types_[ti].size;
        return true;
    }
    return bail("成员类型不在子集内（只支持标量 / std::string / 已声明的用户值类型）");
}

/// 在当前帧里分配一个对象槽，把地址存进一个新的 i32 局部。
/// 帧指针（全局 0）就是 bump 指针：`addr = fp; fp += size`。函数返回前由
/// `emit_return`/函数尾部恢复 `fp`，所以递归与嵌套调用不会互相踩对象。
auto Emitter::alloc_raw_slot(std::uint32_t size, std::uint32_t align) -> std::uint32_t {
    if (fp_local_ == kNoSlot) {
        fp_local_ = alloc_local(wasm::ValType::i32);
        cb_.global_get(fp_global_);
        cb_.local_set(fp_local_);
    }
    frame_used_ = true;
    const auto slot = alloc_local(wasm::ValType::i32);
    const auto ulp = align_up_u32(size, align == 0 ? 1 : align);
    cb_.global_get(fp_global_);
    cb_.local_tee(slot);
    cb_.i32_const(static_cast<std::int32_t>(ulp));
    cb_.op(wasm::Op::i32_add);
    cb_.global_set(fp_global_);
    return slot;
}

auto Emitter::alloc_object_slot(std::uint32_t type) -> std::uint32_t {
    const auto& td = types_[type];
    return alloc_raw_slot(td.size, td.align);
}

// ————————————————————————————————————————————————————————————————
// std::vector<T>（12 字节头 {ptr,len,cap} + 宿主堆元素块）
// ————————————————————————————————————————————————————————————————

auto Emitter::match_std_vector_prefix() -> bool {
    if (kind() != Tok::identifier || text() != "std") return false;
    if (kind(1) != Tok::colon_colon) return false;
    if (kind(2) != Tok::identifier || text(2) != "vector") return false;
    (void)take();
    (void)take();
    (void)take();
    return true;
}

auto Emitter::consume_type_gt() -> bool {
    if (match(Tok::gt)) return true;
    if (kind() == Tok::shr) {
        if (type_gt_split_) {
            (void)take();
            type_gt_split_ = false;
            return true;
        }
        type_gt_split_ = true;  // 先从 `>>` 里剥掉一个 `>`，剩下的留给外层类型
        return true;
    }
    return false;
}

auto Emitter::parse_vec_type(VecInfo& info) -> bool {
    if (!match_std_vector_prefix()) return bail("不是 `std::vector<T>` 形态");
    if (!match(Tok::lt)) return bail("`std::vector` 缺少 `<`");
    if (at_std_string_type()) {
        if (!match_std_string_type()) return bail("`std::vector<std::string>` 元素解析失败");
        info.elem_is_str = true;
        info.elem_type = wasm::ValType::i32;
        info.elem_size = 4;
        if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
        return true;
    }
    if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
        kind(2) == Tok::identifier && text(2) == "pair") {
        std::uint32_t pt = kNoSlot;
        if (!parse_pair_type(pt)) return false;
        info.elem_user = pt;
        info.elem_size = types_[pt].size;
        if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
        return true;
    }
    if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
        kind(2) == Tok::identifier && text(2) == "unique_ptr") {
        (void)take();
        (void)take();
        (void)take();
        if (!match(Tok::lt)) return bail("unique_ptr 缺少 '<'");
        if (kind() != Tok::identifier) return bail("unique_ptr 的元素类型必须是用户类型");
        (void)take();
        if (!consume_type_gt()) return bail("unique_ptr 缺少 '>'");
        info.elem_is_ptr = true;
        info.elem_type = wasm::ValType::i32;
        info.elem_size = 4;
        if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
        return true;
    }
    if (kind() == Tok::identifier && text() == type_param_name_ && type_param_user_ == kNoSlot &&
        type_param_wasm_ != wasm::ValType::empty) {
        (void)take();
        info.elem_type = type_param_wasm_;
        info.elem_size = field_width(false, type_param_wasm_);
        if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
        return true;
    }
    if (kind() == Tok::identifier) {
        const auto ti = type_index_of_name(text());
        if (ti == kNoSlot) return bail("vector 元素类型不是已声明的用户值类型（顺序敏感）");
        (void)take();
        info.elem_user = ti;
        info.elem_size = types_[ti].size;
        if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
        return true;
    }
    const bool is_bool = (kind() == Tok::kw_bool);
    wasm::ValType t = wasm::ValType::empty;
    if (!parse_type(t)) return false;
    info.elem_type = t;
    info.elem_is_bool = is_bool;
    info.elem_size = field_width(is_bool, t);
    if (!consume_type_gt()) return bail("`std::vector<T>` 缺少 `>`");
    return true;
}

auto Emitter::emit_vec_new(const VecInfo& info, ValueTy& out) -> bool {
    const auto hdr = alloc_raw_slot(12, 4);
    for (std::uint32_t off = 0; off < 12; off += 4) {
        cb_.local_get(hdr);
        cb_.i32_const(0);
        cb_.load(wasm::Op::i32_store, 2, off);
    }
    cb_.local_get(hdr);
    out = ValueTy{wasm::ValType::i32};
    out.vec = info;
    out.fresh = true;
    return true;
}

auto Emitter::emit_vec_push(std::uint32_t vec_addr, const VecInfo& info, ValueTy& elem) -> bool {
    const auto esize = static_cast<std::int32_t>(info.elem_size);
    const auto alloc_fn = host_index(HostFn::alloc);
    const auto copy_fn = host_index(HostFn::mem_copy);
    if (alloc_fn == kNoSlot || copy_fn == kNoSlot) {
        return bail("宿主导入 alloc/mem_copy 未登记（容器需要）");
    }
    // 元素先落到局部：用户类型存地址，标量存值。
    std::uint32_t ea = kNoSlot;
    std::uint32_t ev = kNoSlot;
    if (info.elem_user != kNoSlot) {
        if (elem.user_type != info.elem_user) return bail("push_back 的元素类型不匹配");
        ea = alloc_local(wasm::ValType::i32);
        cb_.local_set(ea);
    } else {
        if (elem.user_type != kNoSlot) return bail("标量元素收到用户类型实参");
        if (!coerce(elem, info.elem_type)) return false;
        ev = alloc_local(info.elem_type);
        cb_.local_set(ev);
    }
    const auto ns = alloc_local(wasm::ValType::i32);
    const auto np = alloc_local(wasm::ValType::i32);
    // if (len == cap) { new_cap = cap ? cap*2 : 4; np = alloc(new_cap*esize);
    //                   if (len) mem_copy(np, ptr, len*esize); ptr = np; cap = new_cap; }
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 8);
    cb_.op(wasm::Op::i32_eq);
    open_if(wasm::ValType::empty);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 8);
    cb_.op(wasm::Op::i32_eqz);
    open_if(wasm::ValType::i32);
    cb_.i32_const(4);
    cb_.else_();
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 8);
    cb_.i32_const(2);
    cb_.op(wasm::Op::i32_mul);
    close_block();
    cb_.local_set(ns);
    cb_.local_get(ns);
    cb_.i32_const(esize);
    cb_.op(wasm::Op::i32_mul);
    cb_.call(alloc_fn);
    cb_.local_set(np);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    open_if(wasm::ValType::empty);
    cb_.local_get(np);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 0);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.i32_const(esize);
    cb_.op(wasm::Op::i32_mul);
    cb_.call(copy_fn);
    close_block();
    cb_.local_get(vec_addr);
    cb_.local_get(np);
    cb_.load(wasm::Op::i32_store, 2, 0);
    cb_.local_get(vec_addr);
    cb_.local_get(ns);
    cb_.load(wasm::Op::i32_store, 2, 8);
    close_block();
    // dest = ptr + len*esize
    const auto dest = alloc_local(wasm::ValType::i32);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 0);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.i32_const(esize);
    cb_.op(wasm::Op::i32_mul);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(dest);
    if (info.elem_user != kNoSlot) {
        const auto& td = types_[info.elem_user];
        if (td.has_ctor2 && td.copy_ctor_slot != kNoSlot) {
            cb_.local_get(dest);
            cb_.local_get(ea);
            cb_.call(slots_[td.copy_ctor_slot].funcidx);
        } else {
            cb_.local_get(dest);
            cb_.local_get(ea);
            cb_.i32_const(esize);
            cb_.call(copy_fn);
        }
    } else {
        cb_.local_get(dest);
        cb_.local_get(ev);
        cb_.load(scalar_store_op(info.elem_is_bool, info.elem_type, info.elem_size),
                 log2_of_width(info.elem_size), 0);
    }
    // len += 1
    cb_.local_get(vec_addr);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_add);
    cb_.load(wasm::Op::i32_store, 2, 4);
    return true;
}

void Emitter::emit_vec_destroy(std::uint32_t vec_addr, const VecInfo& info) {
    if (info.elem_user == kNoSlot) return;  // 标量/字符串元素不需要析构
    if (!type_needs_dtor(info.elem_user)) return;
    const auto& td = types_[info.elem_user];
    if (!td.has_dtor || td.dtor_slot == kNoSlot) return;
    const auto esize = static_cast<std::int32_t>(info.elem_size);
    const auto len = alloc_local(wasm::ValType::i32);
    const auto idx = alloc_local(wasm::ValType::i32);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.local_set(len);
    cb_.local_get(len);
    open_if(wasm::ValType::empty);
    cb_.i32_const(0);
    cb_.local_set(idx);
    open_block(wasm::ValType::empty);
    const auto exit_label = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto loop_label = open_labels_ - 1;
    cb_.local_get(idx);
    cb_.local_get(len);
    cb_.op(wasm::Op::i32_ge_s);
    cb_.br_if(open_labels_ - 1 - exit_label);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 0);
    cb_.local_get(idx);
    cb_.i32_const(esize);
    cb_.op(wasm::Op::i32_mul);
    cb_.op(wasm::Op::i32_add);
    cb_.call(slots_[td.dtor_slot].funcidx);
    cb_.local_get(idx);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(idx);
    br_to(loop_label);
    close_block();  // loop
    close_block();  // 退出块
    close_block();  // if
    // len = 0：再析构一次也不会重复跑。
    cb_.local_get(vec_addr);
    cb_.i32_const(0);
    cb_.load(wasm::Op::i32_store, 2, 4);
}

auto Emitter::emit_sort_call(std::uint32_t vec_addr, const VecInfo& info,
                             std::uint32_t cmp_funcidx) -> bool {
    const auto esize = static_cast<std::int32_t>(info.elem_size);
    const auto n = alloc_local(wasm::ValType::i32);
    const auto i = alloc_local(wasm::ValType::i32);
    const auto j = alloc_local(wasm::ValType::i32);
    const auto tmp = alloc_raw_slot(static_cast<std::uint32_t>(esize), 8);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.local_set(n);
    cb_.i32_const(0);
    cb_.local_set(i);
    open_block(wasm::ValType::empty);
    const auto outer_exit = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto outer_loop = open_labels_ - 1;
    cb_.local_get(i);
    cb_.local_get(n);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_sub);
    cb_.op(wasm::Op::i32_ge_s);
    cb_.br_if(open_labels_ - 1 - outer_exit);
    cb_.i32_const(0);
    cb_.local_set(j);
    open_block(wasm::ValType::empty);
    const auto inner_exit = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto inner_loop = open_labels_ - 1;
    cb_.local_get(j);
    cb_.local_get(n);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_sub);
    cb_.local_get(i);
    cb_.op(wasm::Op::i32_sub);
    cb_.op(wasm::Op::i32_ge_s);
    cb_.br_if(open_labels_ - 1 - inner_exit);
    // cmp(ptr + (j+1)*esize, ptr + j*esize)：为真则相邻交换。
    const auto push_elem = [&](std::uint32_t base_plus) {
        cb_.local_get(vec_addr);
        cb_.load(wasm::Op::i32_load, 2, 0);
        cb_.local_get(j);
        cb_.i32_const(esize);
        cb_.op(wasm::Op::i32_mul);
        if (base_plus != 0) {
            cb_.i32_const(base_plus);
            cb_.op(wasm::Op::i32_add);
        }
        cb_.op(wasm::Op::i32_add);
    };
    push_elem(esize);
    push_elem(0);
    cb_.call(cmp_funcidx);
    open_if(wasm::ValType::empty);
    const auto copy_fn = host_index(HostFn::mem_copy);
    if (copy_fn == kNoSlot) return bail("宿主导入 mem_copy 未登记（排序需要）");
    // tmp = elem[j]
    cb_.local_get(tmp);
    push_elem(0);
    cb_.i32_const(esize);
    cb_.call(copy_fn);
    // elem[j] = elem[j+1]
    push_elem(0);
    push_elem(esize);
    cb_.i32_const(esize);
    cb_.call(copy_fn);
    // elem[j+1] = tmp
    push_elem(esize);
    cb_.local_get(tmp);
    cb_.i32_const(esize);
    cb_.call(copy_fn);
    close_block();
    cb_.local_get(j);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(j);
    br_to(inner_loop);
    close_block();  // inner loop
    close_block();  // inner 退出块
    cb_.local_get(i);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(i);
    br_to(outer_loop);
    close_block();  // outer loop
    close_block();  // outer 退出块
    return true;
}

auto Emitter::emit_lambda_bodies() -> bool {
    for (const auto& pl : pending_lambdas_) {
        auto saved_cb = std::move(cb_);
        auto saved_locals = std::move(locals_);
        auto saved_scopes = std::move(scopes_);
        auto saved_obj_scopes = std::move(obj_scopes_);
        auto saved_temps = std::move(stmt_temps_);
        auto saved_loops = std::move(loops_);
        const auto saved_open = open_labels_;
        const auto saved_params = param_count_;
        const auto saved_depth = expr_depth_;
        const auto saved_result = fn_result_;
        const auto saved_fp = fp_local_;
        const auto saved_sret = sret_slot_;
        const auto saved_this = cur_this_type_;
        const auto saved_ret_user = fn_ret_user_;
        const auto saved_ret_vec = fn_ret_vec_;
        const auto saved_ret_map = fn_ret_map_;
        const auto saved_in_default = in_member_default_;
        const auto saved_default_addr = default_addr_local_;
        const auto saved_cur = cur_;
        const auto saved_fn_name = cur_fn_name_;
        auto saved_try_exit = std::move(try_exit_stack_);
        auto saved_try_depth = std::move(try_obj_depth_);

        cb_ = wasm::CodeBuilder{};
        locals_.clear();
        scopes_.clear();
        scopes_.emplace_back();
        obj_scopes_.clear();
        stmt_temps_.clear();
        loops_.clear();
        open_labels_ = 0;
        param_count_ = pl.is_sort_cmp ? 2u : static_cast<std::uint32_t>(pl.params.size());
        expr_depth_ = 0;
        fn_result_ = pl.is_sort_cmp ? wasm::ValType::i32 : pl.ret;
        fp_local_ = kNoSlot;
        sret_slot_ = kNoSlot;
        cur_this_type_ = kNoSlot;
        fn_ret_user_ = kNoSlot;
        fn_ret_vec_.reset();
        fn_ret_map_.reset();
        pre_clauses_.clear();
        post_clauses_.clear();
        in_member_default_ = false;
        default_addr_local_ = kNoSlot;
        cur_fn_name_ = {};
        try_exit_stack_.clear();
        try_obj_depth_.clear();

        if (pl.is_sort_cmp) {
            Binding a{0, wasm::ValType::i32};
            a.user_type = pl.user_type;
            a.readonly_object = true;
            declare_name(pl.p0, a);
            Binding b{1, wasm::ValType::i32};
            b.user_type = pl.user_type;
            b.readonly_object = true;
            declare_name(pl.p1, b);
        } else {
            for (std::uint32_t k = 0; k < pl.params.size(); ++k) {
                Binding pb{k, pl.params[k].second};
                declare_name(pl.params[k].first, pb);
            }
        }

        cur_ = pl.start;
        bool terminates = false;
        if (!emit_block(terminates)) return false;
        if (!terminates) cb_.op(wasm::Op::unreachable);
        cb_.end();  // 函数体结束

        DeferredBody body{};
        body.funcidx = slots_[pl.slot].funcidx;
        body.locals = locals_;
        body.code = std::move(cb_).take();
        deferred_bodies_.push_back(std::move(body));
        slots_[pl.slot].defined = true;

        cur_ = saved_cur;
        cb_ = std::move(saved_cb);
        locals_ = std::move(saved_locals);
        scopes_ = std::move(saved_scopes);
        obj_scopes_ = std::move(saved_obj_scopes);
        stmt_temps_ = std::move(saved_temps);
        loops_ = std::move(saved_loops);
        open_labels_ = saved_open;
        param_count_ = saved_params;
        expr_depth_ = saved_depth;
        fn_result_ = saved_result;
        fp_local_ = saved_fp;
        sret_slot_ = saved_sret;
        cur_this_type_ = saved_this;
        fn_ret_user_ = saved_ret_user;
        fn_ret_vec_ = saved_ret_vec;
        fn_ret_map_ = saved_ret_map;
        in_member_default_ = saved_in_default;
        default_addr_local_ = saved_default_addr;
    }
    return true;
}

auto Emitter::emit_vec_member_chain(const VecInfo& info, std::uint32_t vec_addr, ValueTy& out)
    -> bool {
    if (kind() == Tok::l_square) {
        (void)take();
        ValueTy idx{};
        if (!emit_expr(idx, wasm::ValType::empty)) return false;
        if (kind() == Tok::comma) return bail("vector 下标不支持逗号表达式");
        if (!match(Tok::r_square)) return bail("vector 下标缺少 ']'");
        return emit_vec_index(vec_addr, info, idx, out);
    }
    if (kind() != Tok::dot) return bail("容器成员访问形态不在子集内");
    (void)take();
    if (kind() != Tok::identifier) return bail("容器成员名必须是标识符");
    const auto member = text();
    (void)take();
    if (!match(Tok::l_paren)) return bail(std::format("容器方法 '{}' 不在子集内", member));
    if (member == "resize") {
        // `words.resize(n)`：只做截断（n < len 时 len = n）；扩容填充待后续阶段。
        ValueTy v{};
        if (!emit_expr(v, wasm::ValType::empty)) return false;
        if (v.user_type != kNoSlot || v.is_str || v.type == wasm::ValType::empty) {
            return bail("resize 的实参必须是整数");
        }
        const auto ns = alloc_local(wasm::ValType::i32);
        if (v.type == wasm::ValType::i64) cb_.op(wasm::Op::i32_wrap_i64);
        cb_.local_set(ns);
        if (!match(Tok::r_paren)) return bail("resize 缺少 ')'");
        // 截断：n < len 时 len = n。
        cb_.local_get(ns);
        cb_.local_get(vec_addr);
        cb_.load(wasm::Op::i32_load, 2, 4);
        cb_.op(wasm::Op::i32_lt_s);
        open_if(wasm::ValType::empty);
        cb_.local_get(vec_addr);
        cb_.local_get(ns);
        cb_.load(wasm::Op::i32_store, 2, 4);
        close_block();
        // 扩容：n > len 时保证容量并零填充新元素（标量/字符串元素；用户类型元素待后续）。
        cb_.local_get(ns);
        cb_.local_get(vec_addr);
        cb_.load(wasm::Op::i32_load, 2, 4);
        cb_.op(wasm::Op::i32_gt_s);
        open_if(wasm::ValType::empty);
        if (info.elem_user != kNoSlot) {
            // 用户类型元素的扩容（逐个构造）未实现：运行时 trap，绝不静默写坏数据。
            cb_.op(wasm::Op::unreachable);
        } else {
        const auto grow_fn = host_index(HostFn::vector_grow);
        if (grow_fn != kNoSlot) {
            cb_.local_get(vec_addr);
            cb_.local_get(ns);
            cb_.i32_const(static_cast<std::int32_t>(info.elem_size));
            cb_.call(grow_fn);
        } else {
            return bail("宿主导入 vector_grow 未登记");
        }
        const auto esize = static_cast<std::int32_t>(info.elem_size);
        const auto idx = alloc_local(wasm::ValType::i32);
        cb_.local_get(vec_addr);
        cb_.load(wasm::Op::i32_load, 2, 4);
        cb_.local_set(idx);
        open_block(wasm::ValType::empty);
        const auto exit_label = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto loop_label = open_labels_ - 1;
        cb_.local_get(idx);
        cb_.local_get(ns);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - exit_label);
        cb_.local_get(vec_addr);
        cb_.load(wasm::Op::i32_load, 2, 0);
        cb_.local_get(idx);
        cb_.i32_const(esize);
        cb_.op(wasm::Op::i32_mul);
        cb_.op(wasm::Op::i32_add);
        if (info.elem_type == wasm::ValType::i64) {
            cb_.i64_const(0);
        } else if (info.elem_type == wasm::ValType::f64) {
            cb_.f64_const(0.0);
        } else {
            cb_.i32_const(0);
        }
        cb_.load(scalar_store_op(info.elem_is_bool, info.elem_type, info.elem_size),
                 log2_of_width(info.elem_size), 0);
        cb_.local_get(idx);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(idx);
        br_to(loop_label);
        close_block();
        close_block();
        }  // else（标量/字符串元素的扩容）
        cb_.local_get(vec_addr);
        cb_.local_get(ns);
        cb_.load(wasm::Op::i32_store, 2, 4);
        close_block();
        out = ValueTy{};
        return true;
    }
    if (member == "sort") {
        // `words.sort(:(a: pair, b: pair) -> bool = { ... })`：lambda 提升为内部函数。
        if (!match(Tok::colon)) {
            return bail("sort 需要 lambda 比较器（`:(a: T, b: T) -> bool = { ... }`）");
        }
        if (!match(Tok::l_paren)) return bail("lambda 形参表缺少 '('");
        std::string p0{};
        std::string p1{};
        std::uint32_t pt = kNoSlot;
        for (int i = 0; i < 2; ++i) {
            if (kind() != Tok::identifier) return bail("lambda 形参必须是 `名字: 类型`");
            const auto nm = std::string{text()};
            (void)take();
            if (!match(Tok::colon)) return bail("lambda 形参缺少 ':'");
            if (!(kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
                  kind(2) == Tok::identifier && text(2) == "pair")) {
                return bail("sort 比较器形参只支持 `std::pair<std::string, i64>`");
            }
            if (!parse_pair_type(pt)) return false;
            if (i == 0) {
                p0 = nm;
            } else {
                p1 = nm;
            }
            if (i == 0 && !match(Tok::comma)) return bail("lambda 形参表缺少 ','");
        }
        if (!match(Tok::r_paren)) return bail("lambda 形参表缺少 ')'");
        if (!match(Tok::arrow)) return bail("lambda 缺少 `-> bool`");
        wasm::ValType bt = wasm::ValType::empty;
        if (!parse_type(bt)) return false;
        if (bt != wasm::ValType::i32) return bail("sort 比较器只支持 `-> bool`");
        if (!match(Tok::eq)) return bail("lambda 缺少 '='");
        const auto start = cur_;  // 指向 '{'（emit_block 从它开始）
        if (!match(Tok::l_brace)) return bail("lambda 缺少 '{'");
        int depth = 0;
        bool found = false;
        while (!at_end()) {
            const auto k = kind();
            if (k == Tok::l_brace) {
                ++depth;
            } else if (k == Tok::r_brace) {
                if (depth == 0) {
                    found = true;
                    break;
                }
                --depth;
            }
            (void)take();
        }
        if (!found) return bail("lambda 缺少 '}'");
        const auto end = cur_;
        (void)take();
        if (!match(Tok::r_paren)) return bail("sort 缺少 ')'");
        if (info.elem_user != pt) return bail("sort 的元素类型与比较器形参不一致");
        wasm::FuncType ft{};
        ft.params = {wasm::ValType::i32, wasm::ValType::i32};
        ft.results = {wasm::ValType::i32};
        synth_names_.push_back(std::format("__sort_cmp_{}", pending_lambdas_.size()));
        const auto slot = reserve_slot(synth_names_.back(), std::move(ft), pos_of(at()), false);
        PendingLambda plrec{slot, start, end, pt, p0, p1};
        plrec.is_sort_cmp = true;
        pending_lambdas_.push_back(std::move(plrec));
        if (!emit_sort_call(vec_addr, info, slots_[slot].funcidx)) return false;
        out = ValueTy{};
        return true;
    }
    if (member == "push_back") {
        ValueTy elem{};
        const auto want = (info.elem_user != kNoSlot) ? wasm::ValType::i32 : info.elem_type;
        if (!emit_expr(elem, want)) return false;
        if (!match(Tok::r_paren)) return bail("push_back 缺少 ')'");
        if (!emit_vec_push(vec_addr, info, elem)) return false;
        out = ValueTy{};
        return true;
    }
    if (match(Tok::r_paren)) {
        if (member == "size") {
            cb_.local_get(vec_addr);
            cb_.load(wasm::Op::i32_load, 2, 4);
            out = ValueTy{wasm::ValType::i32};
            return true;
        }
        if (member == "empty") {
            cb_.local_get(vec_addr);
            cb_.load(wasm::Op::i32_load, 2, 4);
            cb_.op(wasm::Op::i32_eqz);
            out = ValueTy{wasm::ValType::i32};
            out.is_bool = true;
            return true;
        }
        if (member == "clear") {
            cb_.local_get(vec_addr);
            cb_.i32_const(0);
            cb_.load(wasm::Op::i32_store, 2, 4);
            out = ValueTy{};
            return true;
        }
        if (member == "pop_back") {
            if (info.elem_user != kNoSlot) {
                return bail("pop_back 的用户类型元素析构待后续阶段（交给 AST 路径）");
            }
            // if (len > 0) { len -= 1 }
            cb_.local_get(vec_addr);
            cb_.load(wasm::Op::i32_load, 2, 4);
            cb_.i32_const(0);
            cb_.op(wasm::Op::i32_gt_s);
            open_if(wasm::ValType::empty);
            cb_.local_get(vec_addr);
            cb_.local_get(vec_addr);
            cb_.load(wasm::Op::i32_load, 2, 4);
            cb_.i32_const(1);
            cb_.op(wasm::Op::i32_sub);
            cb_.load(wasm::Op::i32_store, 2, 4);
            close_block();
            out = ValueTy{};
            return true;
        }
    }
    return bail(std::format("容器方法 '{}' 的重载形态不在子集内", member));
}

auto Emitter::emit_std_algo(std::string_view callee, ValueTy& out) -> bool {
    if (!match(Tok::l_paren)) return bail(std::format("std::{} 缺少 '('", callee));
    ValueTy vec{};
    if (!emit_expr(vec, wasm::ValType::empty)) return false;
    if (!vec.vec.has_value()) return bail(std::format("std::{} 需要 vector 实参", callee));
    const auto vi = *vec.vec;
    if (vi.elem_user != kNoSlot || vi.elem_is_str) {
        return bail(std::format("std::{} 只支持标量元素", callee));
    }
    const auto et = vi.elem_type;
    const auto esize = static_cast<std::int32_t>(vi.elem_size);
    const auto log2 = log2_of_width(vi.elem_size);
    const auto veca = alloc_local(wasm::ValType::i32);
    cb_.local_set(veca);
    const auto len = [&]() {
        cb_.local_get(veca);
        cb_.load(wasm::Op::i32_load, 2, 4);
    };
    const auto elem_at = [&](std::uint32_t idx_local) {
        cb_.local_get(veca);
        cb_.load(wasm::Op::i32_load, 2, 0);
        cb_.local_get(idx_local);
        cb_.i32_const(esize);
        cb_.op(wasm::Op::i32_mul);
        cb_.op(wasm::Op::i32_add);
    };
    const auto elem_load = [&](std::uint32_t idx_local) {
        elem_at(idx_local);
        cb_.load(scalar_load_op(false, et, vi.elem_size), log2, 0);
    };
    const auto elem_store = [&](std::uint32_t idx_local) {
        elem_at(idx_local);
        cb_.load(scalar_store_op(false, et, vi.elem_size), log2, 0);
    };
    const auto lt_op = (et == wasm::ValType::f64)   ? wasm::Op::f64_lt
                       : (et == wasm::ValType::i64) ? wasm::Op::i64_lt_s
                                                    : wasm::Op::i32_lt_s;
    const auto ne_op = (et == wasm::ValType::f64)   ? wasm::Op::f64_ne
                       : (et == wasm::ValType::i64) ? wasm::Op::i64_ne
                                                    : wasm::Op::i32_ne;
    const auto add_op = (et == wasm::ValType::f64)   ? wasm::Op::f64_add
                         : (et == wasm::ValType::i64) ? wasm::Op::i64_add
                                                     : wasm::Op::i32_add;
    if (callee == "sort") {
        if (!match(Tok::r_paren)) return bail("std::sort 只接受一个实参");
        const auto n = alloc_local(wasm::ValType::i32);
        const auto i = alloc_local(wasm::ValType::i32);
        const auto j = alloc_local(wasm::ValType::i32);
        const auto tmp = alloc_local(et);
        const auto sv = alloc_local(et);
        len();
        cb_.local_set(n);
        cb_.i32_const(0);
        cb_.local_set(i);
        open_block(wasm::ValType::empty);
        const auto outer_exit = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto outer_loop = open_labels_ - 1;
        cb_.local_get(i);
        cb_.local_get(n);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - outer_exit);
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(j);
        open_block(wasm::ValType::empty);
        const auto inner_exit = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto inner_loop = open_labels_ - 1;
        cb_.local_get(j);
        cb_.local_get(n);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - inner_exit);
        // if (elem[j] < elem[i]) swap(i, j)
        elem_load(j);
        elem_load(i);
        cb_.op(lt_op);
        open_if(wasm::ValType::empty);
        elem_load(i);
        cb_.local_set(tmp);
        elem_load(j);
        cb_.local_set(sv);
        elem_at(j);
        cb_.local_get(tmp);
        cb_.load(scalar_store_op(false, et, vi.elem_size), log2, 0);
        elem_at(i);
        cb_.local_get(sv);
        cb_.load(scalar_store_op(false, et, vi.elem_size), log2, 0);
        close_block();
        cb_.local_get(j);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(j);
        br_to(inner_loop);
        close_block();
        close_block();
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(i);
        br_to(outer_loop);
        close_block();
        close_block();
        out = ValueTy{};
        return true;
    }
    if (callee == "unique") {
        if (!match(Tok::r_paren)) return bail("std::unique 只接受一个实参");
        // 原地去重（相邻）：i=0；j=1..len-1；不同则 ++i 并写入；len=i+1；返回 len。
        const auto i = alloc_local(wasm::ValType::i32);
        const auto j = alloc_local(wasm::ValType::i32);
        const auto n = alloc_local(wasm::ValType::i32);
        len();
        cb_.local_set(n);
        cb_.i32_const(0);
        cb_.local_set(i);
        cb_.i32_const(1);
        cb_.local_set(j);
        open_block(wasm::ValType::empty);
        const auto exit_label = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto loop_label = open_labels_ - 1;
        cb_.local_get(j);
        cb_.local_get(n);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - exit_label);
        elem_load(j);
        elem_load(i);
        cb_.op(ne_op);
        open_if(wasm::ValType::empty);
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(i);
        // 先压目的地址，再压值（wasm store 吃 [addr, value]）。
        elem_at(i);
        elem_load(j);
        cb_.load(scalar_store_op(false, et, vi.elem_size), log2, 0);
        close_block();
        cb_.local_get(j);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(j);
        br_to(loop_label);
        close_block();
        close_block();
        cb_.local_get(veca);
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.load(wasm::Op::i32_store, 2, 4);
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        out = ValueTy{wasm::ValType::i32};
        return true;
    }
    if (callee == "sum") {
        if (!match(Tok::r_paren)) return bail("std::sum 只接受一个实参");
        const auto i = alloc_local(wasm::ValType::i32);
        const auto n = alloc_local(wasm::ValType::i32);
        const auto acc = alloc_local(et);
        len();
        cb_.local_set(n);
        cb_.i32_const(0);
        cb_.local_set(i);
        if (et == wasm::ValType::i64) {
            cb_.i64_const(0);
        } else if (et == wasm::ValType::f64) {
            cb_.f64_const(0.0);
        } else {
            cb_.i32_const(0);
        }
        cb_.local_set(acc);
        open_block(wasm::ValType::empty);
        const auto exit_label = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto loop_label = open_labels_ - 1;
        cb_.local_get(i);
        cb_.local_get(n);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - exit_label);
        cb_.local_get(acc);
        elem_load(i);
        cb_.op(add_op);
        cb_.local_set(acc);
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(i);
        br_to(loop_label);
        close_block();
        close_block();
        cb_.local_get(acc);
        out = ValueTy{et};
        return true;
    }
    if (callee == "find") {
        if (!match(Tok::comma)) return bail("std::find 需要两个实参");
        ValueTy needle{};
        if (!emit_expr(needle, et)) return false;
        if (!coerce(needle, et)) return false;
        const auto nv = alloc_local(et);
        cb_.local_set(nv);
        if (!match(Tok::r_paren)) return bail("std::find 缺少 ')'");
        const auto ot = ensure_optional_type(et);
        const auto addr = alloc_object_slot(ot);
        emit_zero_init(ot, addr);
        const auto i = alloc_local(wasm::ValType::i32);
        const auto n = alloc_local(wasm::ValType::i32);
        cb_.local_get(veca);
        cb_.load(wasm::Op::i32_load, 2, 4);
        cb_.local_set(n);
        cb_.i32_const(0);
        cb_.local_set(i);
        open_block(wasm::ValType::empty);
        const auto exit_label = open_labels_ - 1;
        open_loop(wasm::ValType::empty);
        const auto loop_label = open_labels_ - 1;
        cb_.local_get(i);
        cb_.local_get(n);
        cb_.op(wasm::Op::i32_ge_s);
        cb_.br_if(open_labels_ - 1 - exit_label);
        elem_load(i);
        cb_.local_get(nv);
        cb_.op(et == wasm::ValType::f64   ? wasm::Op::f64_eq
               : et == wasm::ValType::i64 ? wasm::Op::i64_eq
                                          : wasm::Op::i32_eq);
        open_if(wasm::ValType::empty);
        // 找到：tag=1、value=下标
        cb_.local_get(addr);
        cb_.i32_const(1);
        cb_.load(wasm::Op::i32_store, 2, 0);
        cb_.local_get(addr);
        cb_.local_get(i);
        cb_.op(wasm::Op::i64_extend_i32_s);
        cb_.load(wasm::Op::i64_store, 3, 8);
        br_to(exit_label);
        close_block();
        cb_.local_get(i);
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(i);
        br_to(loop_label);
        close_block();
        close_block();
        cb_.local_get(addr);
        out = ValueTy{wasm::ValType::i32};
        out.user_type = ot;
        return true;
    }
    return bail(std::format("std::{} 未实现", callee));
}

auto Emitter::emit_file_member_chain(std::uint32_t handle, ValueTy& out) -> bool {
    if (kind() != Tok::dot) return bail("File 成员访问形态不在子集内");
    (void)take();
    if (kind() != Tok::identifier) return bail("File 成员名必须是标识符");
    const auto name = text();
    (void)take();
    if (!match(Tok::l_paren)) return bail(std::format("File 方法 '{}' 不在子集内", name));
    if (name == "read_all") {
        if (!match(Tok::r_paren)) return bail("read_all 不接受实参");
        const auto fn = host_index(HostFn::file_read_all);
        if (fn == kNoSlot) return bail("宿主导入 file_read_all 未登记");
        cb_.local_get(handle);
        cb_.call(fn);
        out = ValueTy{wasm::ValType::i32};
        out.is_str = true;
        return true;
    }
    if (name == "is_open") {
        if (!match(Tok::r_paren)) return bail("is_open 不接受实参");
        const auto fn = host_index(HostFn::file_is_open);
        if (fn == kNoSlot) return bail("宿主导入 file_is_open 未登记");
        cb_.local_get(handle);
        cb_.call(fn);
        out = ValueTy{wasm::ValType::i32};
        out.is_bool = true;
        return true;
    }
    if (name == "close") {
        if (!match(Tok::r_paren)) return bail("close 不接受实参");
        const auto fn = host_index(HostFn::file_close);
        if (fn == kNoSlot) return bail("宿主导入 file_close 未登记");
        cb_.local_get(handle);
        cb_.call(fn);
        out = ValueTy{};
        return true;
    }
    if (name == "write") {
        ValueTy v{};
        if (!emit_expr(v, wasm::ValType::i32)) return false;
        if (!v.is_str) return bail("File.write 的实参必须是字符串");
        const auto sh = alloc_local(wasm::ValType::i32);
        cb_.local_set(sh);
        if (!match(Tok::r_paren)) return bail("write 缺少 ')'");
        const auto fn = host_index(HostFn::file_write);
        if (fn == kNoSlot) return bail("宿主导入 file_write 未登记");
        cb_.local_get(handle);
        cb_.local_get(sh);
        cb_.call(fn);
        out = ValueTy{};
        return true;
    }
    return bail(std::format("File 方法 '{}' 不在子集内", name));
}

auto Emitter::looks_like_multi_bind() const -> bool {
    if (kind() != Tok::l_paren) return false;
    int depth = 0;
    for (std::size_t i = cur_; i < toks().size(); ++i) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_paren) {
            ++depth;
        } else if (k == Tok::r_paren) {
            --depth;
            if (depth == 0) {
                return i + 1 < toks().size() && toks()[i + 1].kind == Tok::colon_eq;
            }
        } else if (k == Tok::eof) {
            return false;
        }
    }
    return false;
}

auto Emitter::emit_multi_bind() -> bool {
    (void)take();  // '('
    std::vector<std::string_view> names{};
    for (;;) {
        if (kind() != Tok::identifier) return bail("多值绑定名必须是标识符");
        names.push_back(ts_.text_of(at()));  // 指向 token 文本（稳定存储）
        (void)take();
        if (match(Tok::comma)) continue;
        break;
    }
    if (!match(Tok::r_paren)) return bail("多值绑定缺少 ')'");
    if (!match(Tok::colon_eq)) return bail("多值绑定缺少 ':='");
    if (kind() != Tok::identifier) return bail("多值绑定右侧必须是函数调用");
    const Token name_tok = at();
    const auto fname = std::string{text()};
    (void)take();
    ValueTy result{};
    if (!emit_call(fname, name_tok, result)) return false;
    if (result.multi.size() != names.size()) {
        return bail("多值绑定的个数与函数返回类型不符");
    }
    // 栈上依次是各返回值（第一个在栈底）：逆序存局部。
    std::vector<std::uint32_t> locs(names.size(), kNoSlot);
    for (std::size_t i = names.size(); i-- > 0;) {
        const auto l = alloc_local(result.multi[i]);
        cb_.local_set(l);
        locs[i] = l;
    }
    for (std::size_t i = 0; i < names.size(); ++i) {
        Binding b{locs[i], result.multi[i]};
        declare_name(names[i], b);
    }
    return expect_semicolon();
}

auto Emitter::emit_static_decl() -> bool {
    (void)take();  // static
    if (kind() != Tok::identifier) return bail("static 变量名必须是标识符");
    const auto name = ts_.text_of(at());  // 指向 token 文本（稳定存储）
    (void)take();
    if (!match(Tok::colon)) return bail("static 声明缺少 ':'");
    const bool is_bool = (kind() == Tok::kw_bool);
    wasm::ValType type = wasm::ValType::empty;
    if (!parse_type(type)) return false;
    if (!match(Tok::eq)) return bail("static 声明缺少 '='");
    std::uint64_t bits = 0;
    if (kind() == Tok::int_lit) {
        std::int64_t v = 0;
        if (syntax::parse_int_literal(ts_.text_of(at()), v) != ErrCode::none) {
            return bail("static 初值无法解析");
        }
        (void)take();
        if (type == wasm::ValType::f64) {
            bits = std::bit_cast<std::uint64_t>(static_cast<double>(v));
        } else if (type == wasm::ValType::i32) {
            bits = static_cast<std::uint64_t>(v) & 0xFFFF'FFFFull;
        } else {
            bits = static_cast<std::uint64_t>(v);
        }
    } else if (kind() == Tok::float_lit) {
        double d = 0.0;
        if (syntax::parse_float_literal(ts_.text_of(at()), d) != ErrCode::none) {
            return bail("static 初值无法解析");
        }
        (void)take();
        if (type != wasm::ValType::f64) return bail("浮点初值只能给 f64 static");
        bits = std::bit_cast<std::uint64_t>(d);
    } else if (kind() == Tok::kw_true || kind() == Tok::kw_false) {
        if (type != wasm::ValType::i32) return bail("bool 初值只能给 bool/i32 static");
        bits = (kind() == Tok::kw_true) ? 1ull : 0ull;
        (void)take();
    } else {
        return bail("static 初值必须是字面量（常量表达式待后续阶段）");
    }
    if (!match(Tok::semicolon)) return bail("static 声明缺少 ';'");
    const auto gi = builder_.add_global(wasm::Global{type, true, bits});
    Binding b{gi, type};
    b.is_global = true;
    b.is_bool = is_bool;
    declare_name(name, b);
    return true;
}

auto Emitter::emit_str_chain(std::uint32_t str_local, ValueTy& out) -> bool {
    if (!emit_str_member_chain(str_local, out)) return false;
    while (!failed() && kind() == Tok::dot) {
        const auto next = alloc_local(wasm::ValType::i32);
        cb_.local_set(next);
        if (!emit_str_member_chain(next, out)) return false;
    }
    return true;
}

auto Emitter::emit_to_string(ValueTy& out) -> bool {
    if (!match(Tok::l_paren)) return bail("`std::to_string` 缺少 '('");
    if (kind() == Tok::r_paren) return bail("`std::to_string` 需要实参");
    ValueTy arg{};
    if (!emit_expr(arg, wasm::ValType::empty)) return false;
    if (!match(Tok::r_paren)) return bail("`std::to_string` 缺少 ')'");
    if (arg.is_str) {
        out = arg;
        return true;
    }
    if (arg.user_type != kNoSlot) return bail("`std::to_string` 不支持用户类型");
    if (arg.type == wasm::ValType::i32 && arg.is_bool) {
        open_if(wasm::ValType::i32);
        cb_.i32_const(static_cast<std::int32_t>(intern_string("true")));
        cb_.else_();
        cb_.i32_const(static_cast<std::int32_t>(intern_string("false")));
        close_block();
        out = ValueTy{wasm::ValType::i32};
        out.is_str = true;
        return true;
    }
    const auto slot = alloc_local(arg.type);
    cb_.local_set(slot);
    cb_.local_get(slot);
    if (arg.type == wasm::ValType::i32) {
        cb_.op(wasm::Op::i64_extend_i32_s);
        const auto fn = host_index(HostFn::str_from_i64);
        if (fn == kNoSlot) return bail("宿主导入 str_from_i64 未登记");
        cb_.call(fn);
    } else if (arg.type == wasm::ValType::i64) {
        const auto fn = host_index(HostFn::str_from_i64);
        if (fn == kNoSlot) return bail("宿主导入 str_from_i64 未登记");
        cb_.call(fn);
    } else if (arg.type == wasm::ValType::f64) {
        const auto fn = host_index(HostFn::str_from_f64);
        if (fn == kNoSlot) return bail("宿主导入 str_from_f64 未登记");
        cb_.call(fn);
    } else {
        return bail("`std::to_string` 的实参类型不在子集内");
    }
    out = ValueTy{wasm::ValType::i32};
    out.is_str = true;
    return true;
}

auto Emitter::emit_minmax_abs(std::string_view name, ValueTy& out) -> bool {
    if (!match(Tok::l_paren)) return bail(std::format("`std::{}` 缺少 '('", name));
    ValueTy a{};
    if (!emit_expr(a, wasm::ValType::empty)) return false;
    if (a.user_type != kNoSlot || a.is_str || a.type == wasm::ValType::empty) {
        return bail(std::format("`std::{}` 只支持标量", name));
    }
    const auto slot_a = alloc_local(a.type);
    cb_.local_set(slot_a);
    if (name == "abs") {
        if (!match(Tok::r_paren)) return bail("`std::abs` 只接受一个实参");
        if (a.type == wasm::ValType::f64) {
            cb_.local_get(slot_a);
            cb_.op(wasm::Op::f64_abs);
        } else {
            cb_.local_get(slot_a);
            if (a.type == wasm::ValType::i64) {
                cb_.i64_const(0);
                cb_.op(wasm::Op::i64_lt_s);
            } else {
                cb_.i32_const(0);
                cb_.op(wasm::Op::i32_lt_s);
            }
            open_if(a.type);
            if (a.type == wasm::ValType::i64) {
                cb_.i64_const(0);
                cb_.local_get(slot_a);
                cb_.op(wasm::Op::i64_sub);
            } else {
                cb_.i32_const(0);
                cb_.local_get(slot_a);
                cb_.op(wasm::Op::i32_sub);
            }
            cb_.else_();
            cb_.local_get(slot_a);
            close_block();
        }
        out = ValueTy{a.type};
        return true;
    }
    if (!match(Tok::comma)) return bail(std::format("`std::{}` 需要两个实参", name));
    ValueTy b{};
    if (!emit_expr(b, a.type)) return false;
    if (!coerce(b, a.type)) return false;
    if (b.type != a.type) return bail(std::format("`std::{}` 两侧类型不一致", name));
    if (!match(Tok::r_paren)) return bail(std::format("`std::{}` 缺少 ')'", name));
    const auto slot_b = alloc_local(a.type);
    cb_.local_set(slot_b);
    cb_.local_get(slot_a);
    cb_.local_get(slot_b);
    const bool is_f64 = (a.type == wasm::ValType::f64);
    const bool is_i64 = (a.type == wasm::ValType::i64);
    const auto lt_op = is_f64 ? wasm::Op::f64_lt
                       : is_i64 ? wasm::Op::i64_lt_s
                                : wasm::Op::i32_lt_s;
    const auto gt_op = is_f64 ? wasm::Op::f64_gt
                       : is_i64 ? wasm::Op::i64_gt_s
                                : wasm::Op::i32_gt_s;
    cb_.op(name == "min" ? lt_op : gt_op);
    open_if(a.type);
    cb_.local_get(slot_a);
    cb_.else_();
    cb_.local_get(slot_b);
    close_block();
    out = ValueTy{a.type};
    return true;
}

auto Emitter::parse_map_type(MapInfo& info) -> bool {
    if (!match(Tok::lt)) return bail("`std::map` 缺少 `<`");
    info.is_set = false;
    if (at_std_string_type()) {
        if (!match_std_string_type()) return bail("`std::map` 键类型解析失败");
        info.key_is_str = true;
    } else if (match(Tok::kw_i64)) {
        info.key_is_i64 = true;
        return bail("`std::map<i64, V>` 待后续阶段（当前只支持字符串键）");
    } else {
        return bail("map 键类型不在子集内（只支持 std::string）");
    }
    if (!match(Tok::comma)) return bail("`std::map<K,V>` 缺少 ','");
    if (!match(Tok::kw_i64)) return bail("map 值类型只支持 i64");
    info.val_is_i64 = true;
    if (!consume_type_gt()) return bail("`std::map<K,V>` 缺少 `>`");
    return true;
}

auto Emitter::parse_set_type(MapInfo& info) -> bool {
    if (!match(Tok::lt)) return bail("`std::set` 缺少 `<`");
    info.is_set = true;
    if (!match(Tok::kw_i64)) return bail("set 元素类型只支持 i64");
    if (!consume_type_gt()) return bail("`std::set<T>` 缺少 `>`");
    return true;
}

auto Emitter::emit_map_new(const MapInfo& info, ValueTy& out) -> bool {
    const auto idx = host_index(info.is_set ? HostFn::set_new : HostFn::map_new);
    if (idx == kNoSlot) return bail("宿主导入 map_new/set_new 未登记");
    cb_.call(idx);
    out = ValueTy{wasm::ValType::i32};
    out.map = info;
    out.fresh = true;
    return true;
}

auto Emitter::looks_like_map_assign() const -> bool {
    if (kind() != Tok::identifier || kind(1) != Tok::l_square) return false;
    int depth = 0;
    for (std::size_t i = cur_; i < toks().size(); ++i) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_square || k == Tok::l_paren || k == Tok::l_brace) {
            ++depth;
        } else if (k == Tok::r_square || k == Tok::r_paren || k == Tok::r_brace) {
            --depth;
            if (depth == 0) {
                if (i + 1 >= toks().size()) return false;
                const auto next = toks()[i + 1].kind;
                return next == Tok::eq || next == Tok::plus_eq;
            }
        } else if (k == Tok::eof) {
            return false;
        }
    }
    return false;
}

auto Emitter::emit_map_assign() -> bool {
    const Token name_tok = at();
    const auto name = ts_.text_of(name_tok);
    const Binding* binding = lookup_local(name);
    if (binding == nullptr || !binding->map.has_value()) return bail("下标赋值目标不是 map 局部");
    const auto info = *binding->map;
    if (info.is_set) return bail("set 不支持下标赋值");
    const Binding target = *binding;
    (void)take();  // 名字
    (void)take();  // '['
    ValueTy key{};
    if (!emit_expr(key, wasm::ValType::i32)) return false;
    if (!key.is_str) return bail("map 键必须是字符串");
    const auto kh = alloc_local(wasm::ValType::i32);
    cb_.local_set(kh);
    if (!match(Tok::r_square)) return bail("map 下标缺少 ']'");
    const auto op_plus = kind() == Tok::plus_eq;
    if (!match(op_plus ? Tok::plus_eq : Tok::eq)) return bail("map 下标赋值只支持 `=` 与 `+=`");
    ValueTy value{};
    if (!emit_expr(value, wasm::ValType::i64)) return false;
    if (value.user_type != kNoSlot || value.is_str || value.type != wasm::ValType::i64) {
        return bail("map 的值必须是 i64");
    }
    const auto vh = alloc_local(wasm::ValType::i64);
    cb_.local_set(vh);
    cb_.local_get(target.index);
    cb_.local_get(kh);
    cb_.local_get(vh);
    const auto fn = host_index(op_plus ? HostFn::map_add : HostFn::map_set);
    if (fn == kNoSlot) return bail("宿主导入 map_set/map_add 未登记");
    cb_.call(fn);
    cb_.drop();  // 返回值（写入值）在语句位置丢弃
    return expect_semicolon();
}

auto Emitter::match_std_pair_prefix() -> bool {
    if (kind() != Tok::identifier || text() != "std") return false;
    if (kind(1) != Tok::colon_colon) return false;
    if (kind(2) != Tok::identifier || text(2) != "pair") return false;
    (void)take();
    (void)take();
    (void)take();
    return true;
}

auto Emitter::ensure_pair_type() -> std::uint32_t {
    if (pair_type_ != kNoSlot) return pair_type_;
    TypeDef td{};
    synth_names_.push_back("__pair_string_i64");
    td.name = synth_names_.back();
    td.is_value = true;
    td.defined = true;
    FieldDef first{};
    first.name = std::string_view{"first"};
    first.kind = FieldKind::str;
    first.type = wasm::ValType::i32;
    first.size = 4;
    first.offset = 0;
    FieldDef second{};
    second.name = std::string_view{"second"};
    second.kind = FieldKind::scalar;
    second.type = wasm::ValType::i64;
    second.size = 8;
    second.offset = 8;
    td.fields.push_back(first);
    td.fields.push_back(second);
    td.align = 8;
    td.size = 16;
    const auto idx = static_cast<std::uint32_t>(types_.size());
    type_by_name_.emplace(td.name, idx);
    types_.push_back(std::move(td));
    pair_type_ = idx;
    return idx;
}

auto Emitter::parse_pair_type(std::uint32_t& out) -> bool {
    if (!match_std_pair_prefix()) return bail("不是 `std::pair<K,V>` 形态");
    if (!match(Tok::lt)) return bail("`std::pair` 缺少 `<`");
    if (!at_std_string_type()) return bail("pair 的第一项只支持 std::string");
    if (!match_std_string_type()) return bail("pair 第一项解析失败");
    if (!match(Tok::comma)) return bail("`std::pair<K,V>` 缺少 ','");
    if (!match(Tok::kw_i64)) return bail("pair 的第二项只支持 i64");
    if (!consume_type_gt()) return bail("`std::pair<K,V>` 缺少 `>`");
    out = ensure_pair_type();
    return true;
}

auto Emitter::ensure_expected_type() -> std::uint32_t {
    if (expected_type_ != kNoSlot) return expected_type_;
    TypeDef td{};
    synth_names_.push_back("__expected_i64_string");
    td.name = synth_names_.back();
    td.is_value = true;
    td.defined = true;
    FieldDef ok{};
    ok.name = std::string_view{"ok"};
    ok.kind = FieldKind::scalar;
    ok.type = wasm::ValType::i32;
    ok.size = 4;
    ok.offset = 0;
    FieldDef v{};
    v.name = std::string_view{"v"};
    v.kind = FieldKind::scalar;
    v.type = wasm::ValType::i64;
    v.size = 8;
    v.offset = 8;
    FieldDef e{};
    e.name = std::string_view{"e"};
    e.kind = FieldKind::str;
    e.type = wasm::ValType::i32;
    e.size = 4;
    e.offset = 16;
    td.fields.push_back(ok);
    td.fields.push_back(v);
    td.fields.push_back(e);
    td.align = 8;
    td.size = 24;
    const auto idx = static_cast<std::uint32_t>(types_.size());
    type_by_name_.emplace(td.name, idx);
    types_.push_back(std::move(td));
    expected_type_ = idx;
    return idx;
}

auto Emitter::parse_expected_type(std::uint32_t& out) -> bool {
    if (!match(Tok::lt)) return bail("`std::expected` 缺少 `<`");
    if (!match(Tok::kw_i64)) return bail("expected 成功类型只支持 i64");
    if (!match(Tok::comma)) return bail("`std::expected<K,V>` 缺少 ','");
    if (!at_std_string_type()) return bail("expected 错误类型只支持 std::string");
    if (!match_std_string_type()) return bail("expected 错误类型解析失败");
    if (!consume_type_gt()) return bail("`std::expected<K,V>` 缺少 `>`");
    out = ensure_expected_type();
    return true;
}

auto Emitter::emit_expected_return(ValueTy& value, std::uint32_t& obj_out) -> bool {
    const auto type = ensure_expected_type();
    const auto obj = alloc_raw_slot(24, 8);
    emit_zero_init(type, obj);
    if (value.is_unexpected) {
        const auto h = alloc_local(wasm::ValType::i32);
        cb_.local_set(h);
        cb_.local_get(obj);
        cb_.local_get(h);
        cb_.load(wasm::Op::i32_store, 2, 16);
    } else {
        if (value.user_type != kNoSlot || value.is_str || value.type == wasm::ValType::empty) {
            return bail("expected 成功值只支持整数");
        }
        if (value.type == wasm::ValType::i32) {
            cb_.op(wasm::Op::i64_extend_i32_s);
        } else if (value.type != wasm::ValType::i64) {
            return bail("expected 成功值只支持整数");
        }
        const auto slot = alloc_local(wasm::ValType::i64);
        cb_.local_set(slot);
        cb_.local_get(obj);
        cb_.i32_const(1);
        cb_.load(wasm::Op::i32_store, 2, 0);
        cb_.local_get(obj);
        cb_.local_get(slot);
        cb_.load(wasm::Op::i64_store, 3, 8);
    }
    obj_out = obj;
    return true;
}

auto Emitter::emit_pair_new(std::uint32_t& addr_out) -> bool {
    const auto type = ensure_pair_type();
    const auto addr = alloc_raw_slot(16, 8);
    emit_zero_init(type, addr);
    // first = 字符串句柄，second = i64；先求值到局部再 store（避免块内栈高问题）。
    ValueTy first{};
    if (!emit_expr(first, wasm::ValType::i32)) return false;
    if (!first.is_str) return bail("pair.first 必须是字符串");
    const auto fh = alloc_local(wasm::ValType::i32);
    cb_.local_set(fh);
    if (!match(Tok::comma)) return bail("pair 构造缺少 ','");
    ValueTy second{};
    if (!emit_expr(second, wasm::ValType::i64)) return false;
    const auto sh = alloc_local(wasm::ValType::i64);
    cb_.local_set(sh);
    if (!match(Tok::r_paren)) return bail("pair 构造缺少 ')'");
    cb_.local_get(addr);
    cb_.local_get(fh);
    cb_.load(wasm::Op::i32_store, 2, 0);
    cb_.local_get(addr);
    cb_.local_get(sh);
    cb_.load(wasm::Op::i64_store, 3, 8);
    addr_out = addr;
    return true;
}

auto Emitter::emit_map_member_chain(const MapInfo& info, std::uint32_t handle, ValueTy& out)
    -> bool {
    if (kind() == Tok::l_square) {
        if (info.is_set) return bail("set 不支持下标读取");
        (void)take();
        ValueTy key{};
        if (!emit_expr(key, wasm::ValType::i32)) return false;
        if (!key.is_str) return bail("map 键必须是字符串");
        const auto kh = alloc_local(wasm::ValType::i32);
        cb_.local_set(kh);
        if (!match(Tok::r_square)) return bail("map 下标缺少 ']'");
        cb_.local_get(handle);
        cb_.local_get(kh);
        const auto fn = host_index(HostFn::map_get);
        if (fn == kNoSlot) return bail("宿主导入 map_get 未登记");
        cb_.call(fn);
        out = ValueTy{wasm::ValType::i64};
        return true;
    }
    if (kind() != Tok::dot) return bail("map/set 成员访问形态不在子集内");
    (void)take();
    if (kind() != Tok::identifier) return bail("map/set 成员名必须是标识符");
    const auto name = text();
    (void)take();
    if (!match(Tok::l_paren)) return bail(std::format("map/set 方法 '{}' 不在子集内", name));
    if (match(Tok::r_paren)) {
        if (name == "size") {
            cb_.local_get(handle);
            const auto fn = host_index(info.is_set ? HostFn::set_size : HostFn::map_size);
            if (fn == kNoSlot) return bail("宿主导入 map_size/set_size 未登记");
            cb_.call(fn);
            out = ValueTy{wasm::ValType::i32};
            return true;
        }
        return bail(std::format("map/set 方法 '{}' 的参数形态不在子集内", name));
    }
    if (name == "insert" && info.is_set) {
        ValueTy v{};
        if (!emit_expr(v, wasm::ValType::i64)) return false;
        if (v.user_type != kNoSlot || v.is_str) return bail("set.insert 的实参必须是 i64");
        const auto vh = alloc_local(wasm::ValType::i64);
        cb_.local_set(vh);
        if (!match(Tok::r_paren)) return bail("set.insert 缺少 ')'");
        const auto fn = host_index(HostFn::set_insert);
        if (fn == kNoSlot) return bail("宿主导入 set_insert 未登记");
        cb_.local_get(handle);
        cb_.local_get(vh);
        cb_.call(fn);
        out = ValueTy{};
        return true;
    }
    if (name == "contains") {
        const auto fn = host_index(info.is_set ? HostFn::set_contains : HostFn::map_contains);
        if (fn == kNoSlot) return bail("宿主导入 map_contains/set_contains 未登记");
        if (info.is_set) {
            ValueTy v{};
            if (!emit_expr(v, wasm::ValType::i64)) return false;
            if (v.user_type != kNoSlot || v.is_str) return bail("set 的 contains 实参必须是 i64");
            const auto vh = alloc_local(wasm::ValType::i64);
            cb_.local_set(vh);
            if (!match(Tok::r_paren)) return bail("contains 缺少 ')'");
            cb_.local_get(handle);
            cb_.local_get(vh);
            cb_.call(fn);
        } else {
            ValueTy k{};
            if (!emit_expr(k, wasm::ValType::i32)) return false;
            if (!k.is_str) return bail("map 的 contains 实参必须是字符串");
            const auto kh = alloc_local(wasm::ValType::i32);
            cb_.local_set(kh);
            if (!match(Tok::r_paren)) return bail("contains 缺少 ')'");
            cb_.local_get(handle);
            cb_.local_get(kh);
            cb_.call(fn);
        }
        out = ValueTy{wasm::ValType::i32};
        out.is_bool = true;
        return true;
    }
    return bail(std::format("map/set 方法 '{}' 不在子集内", name));
}

auto Emitter::emit_str_member_chain(std::uint32_t str_local, ValueTy& out) -> bool {
    if (kind() != Tok::dot && kind() != Tok::dot_dot) {
        return bail("字符串成员访问形态不在子集内");
    }
    (void)take();
    if (kind() != Tok::identifier) return bail("字符串成员名必须是标识符");
    const auto name = text();
    (void)take();
    if (!match(Tok::l_paren)) return bail(std::format("字符串方法 '{}' 不在子集内", name));

    const auto call_import = [&](HostFn fn) {
        const auto idx = host_index(fn);
        if (idx == kNoSlot) {
            (void)bail("宿主导入未登记（字符串方法需要 driver 传 abi 表）");
            return;
        }
        cb_.call(idx);
    };
    // 无参：size / to_upper / to_lower / trim / split_whitespace
    if (match(Tok::r_paren)) {
        if (name == "split_whitespace") {
            VecInfo vi{};
            vi.elem_is_str = true;
            vi.elem_type = wasm::ValType::i32;
            vi.elem_size = 4;
            const auto hdr = alloc_raw_slot(12, 4);
            for (std::uint32_t off = 0; off < 12; off += 4) {
                cb_.local_get(hdr);
                cb_.i32_const(0);
                cb_.load(wasm::Op::i32_store, 2, off);
            }
            const auto fn = host_index(HostFn::str_split_ws);
            if (fn == kNoSlot) return bail("宿主导入 str_split_ws 未登记");
            cb_.local_get(str_local);
            cb_.local_get(hdr);
            cb_.call(fn);
            cb_.local_get(hdr);
            out = ValueTy{wasm::ValType::i32};
            out.vec = vi;
            return true;
        }
        if (name == "size") {
            cb_.local_get(str_local);
            call_import(HostFn::str_size);
            out = ValueTy{wasm::ValType::i32};
            return true;
        }
        HostFn fn{};
        if (name == "to_upper") {
            fn = HostFn::str_upper;
        } else if (name == "to_lower") {
            fn = HostFn::str_lower;
        } else if (name == "trim") {
            fn = HostFn::str_trim;
        } else {
            return bail(std::format("字符串方法 '{}' 不在子集内", name));
        }
        cb_.local_get(str_local);
        call_import(fn);
        out = ValueTy{wasm::ValType::i32};
        out.is_str = true;
        return true;
    }
    // 一个字符串实参：contains / starts_with / ends_with / find
    if (name == "contains" || name == "starts_with" || name == "ends_with" || name == "find") {
        ValueTy arg{};
        if (!emit_expr(arg, wasm::ValType::i32)) return false;
        if (!arg.is_str) return bail("该方法需要字符串实参");
        const auto sa = alloc_local(wasm::ValType::i32);
        cb_.local_set(sa);
        if (!match(Tok::r_paren)) return bail("字符串方法缺少 ')'");
        cb_.local_get(str_local);
        cb_.local_get(sa);
        HostFn fn{};
        bool as_i64 = false;
        if (name == "contains") {
            fn = HostFn::str_contains;
        } else if (name == "starts_with") {
            fn = HostFn::str_starts_with;
        } else if (name == "ends_with") {
            fn = HostFn::str_ends_with;
        } else {
            fn = HostFn::str_find;
            as_i64 = true;
        }
        call_import(fn);
        out = ValueTy{as_i64 ? wasm::ValType::i64 : wasm::ValType::i32};
        if (!as_i64) out.is_bool = true;
        return true;
    }
    // 两个字符串实参：replace(a, b)
    if (name == "replace") {
        ValueTy a{};
        if (!emit_expr(a, wasm::ValType::i32)) return false;
        if (!a.is_str) return bail("replace 的第一个实参必须是字符串");
        const auto sa = alloc_local(wasm::ValType::i32);
        cb_.local_set(sa);
        if (!match(Tok::comma)) return bail("replace 缺少第二个实参");
        ValueTy b{};
        if (!emit_expr(b, wasm::ValType::i32)) return false;
        if (!b.is_str) return bail("replace 的第二个实参必须是字符串");
        const auto sb = alloc_local(wasm::ValType::i32);
        cb_.local_set(sb);
        if (!match(Tok::r_paren)) return bail("replace 缺少 ')'");
        cb_.local_get(str_local);
        cb_.local_get(sa);
        cb_.local_get(sb);
        call_import(HostFn::str_replace);
        out = ValueTy{wasm::ValType::i32};
        out.is_str = true;
        return true;
    }
    // 一个整数实参：repeat(n) / substr(start, len)
    if (name == "repeat" || name == "substr") {
        ValueTy a{};
        if (!emit_expr(a, wasm::ValType::empty)) return false;
        if (a.user_type != kNoSlot || a.is_str || a.type == wasm::ValType::empty) {
            return bail("该方法的实参必须是整数");
        }
        const auto ia = alloc_local(wasm::ValType::i32);
        if (a.type == wasm::ValType::i64) cb_.op(wasm::Op::i32_wrap_i64);
        cb_.local_set(ia);
        std::uint32_t ib = kNoSlot;
        if (name == "substr") {
            if (!match(Tok::comma)) return bail("substr 缺少 len");
            ValueTy b{};
            if (!emit_expr(b, wasm::ValType::empty)) return false;
            if (b.user_type != kNoSlot || b.is_str || b.type == wasm::ValType::empty) {
                return bail("substr 的 len 必须是整数");
            }
            ib = alloc_local(wasm::ValType::i32);
            if (b.type == wasm::ValType::i64) cb_.op(wasm::Op::i32_wrap_i64);
            cb_.local_set(ib);
        }
        if (!match(Tok::r_paren)) return bail("字符串方法缺少 ')'");
        cb_.local_get(str_local);
        cb_.local_get(ia);
        if (name == "repeat") {
            call_import(HostFn::str_repeat);
        } else {
            cb_.local_get(ib);
            call_import(HostFn::str_substr);
        }
        out = ValueTy{wasm::ValType::i32};
        out.is_str = true;
        return true;
    }
    return bail(std::format("字符串方法 '{}' 的参数形态不在子集内", name));
}

auto Emitter::emit_vec_index(std::uint32_t vec_addr, const VecInfo& info, ValueTy idx,
                             ValueTy& out) -> bool {
    const auto esize = static_cast<std::int32_t>(info.elem_size);
    if (idx.user_type != kNoSlot) return bail("vector 下标必须是整数");
    if (idx.type == wasm::ValType::i64) {
        cb_.op(wasm::Op::i32_wrap_i64);
    } else if (idx.type != wasm::ValType::i32) {
        return bail("vector 下标必须是整数");
    }
    const auto ia = alloc_local(wasm::ValType::i32);
    cb_.local_set(ia);
    // 越界 = 陷阱（§4.4.8）：无符号比较同时覆盖负下标。
    cb_.local_get(ia);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 4);
    cb_.op(wasm::Op::i32_ge_u);
    open_if(wasm::ValType::empty);
    cb_.op(wasm::Op::unreachable);
    close_block();
    const auto addr = alloc_local(wasm::ValType::i32);
    cb_.local_get(vec_addr);
    cb_.load(wasm::Op::i32_load, 2, 0);
    cb_.local_get(ia);
    cb_.i32_const(esize);
    cb_.op(wasm::Op::i32_mul);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(addr);
    if (info.elem_user != kNoSlot) {
        cb_.local_get(addr);
        out = ValueTy{wasm::ValType::i32};
        out.user_type = info.elem_user;
        return true;
    }
    cb_.local_get(addr);
    cb_.load(scalar_load_op(info.elem_is_bool, info.elem_type, info.elem_size),
             log2_of_width(info.elem_size), 0);
    out = ValueTy{info.elem_type};
    out.is_bool = info.elem_is_bool;
    out.is_str = info.elem_is_str;
    return true;
}

void Emitter::emit_zero_init(std::uint32_t type, std::uint32_t address_local) {
    const auto& td = types_[type];
    for (const auto& f : td.fields) {
        if (f.kind == FieldKind::user) {
            const auto child = alloc_local(wasm::ValType::i32);
            cb_.local_get(address_local);
            cb_.i32_const(static_cast<std::int32_t>(f.offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(child);
            emit_zero_init(f.user_type, child);
            continue;
        }
        if (f.kind == FieldKind::vec) {
            for (std::uint32_t off = 0; off < 12; off += 4) {
                cb_.local_get(address_local);
                cb_.i32_const(0);
                cb_.load(wasm::Op::i32_store, 2, f.offset + off);
            }
            continue;
        }
        cb_.local_get(address_local);
        if (f.is_bool || f.size == 1) {
            cb_.i32_const(0);
        } else if (f.type == wasm::ValType::i64) {
            cb_.i64_const(0);
        } else if (f.type == wasm::ValType::f64) {
            cb_.f64_const(0.0);
        } else {
            cb_.i32_const(0);
        }
        cb_.load(scalar_store_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
    }
}

auto Emitter::emit_member_defaults(std::uint32_t type, std::uint32_t address_local) -> bool {
    const auto& td = types_[type];
    for (const auto& f : td.fields) {
        if (!f.has_init) continue;
        if (f.kind == FieldKind::host) {
            // 宿主对象成员：默认值只支持 `()`（零初始化已把句柄置 0），不回放。
            continue;
        }
        if (f.kind == FieldKind::vec) {
            // vector 成员：默认值只支持 `()`（零初始化已把 12 字节头置 0），不回放。
            continue;
        }
        if (f.kind == FieldKind::user) {
            return bail("用户类型成员的默认值不在子集内（阶段 B2 交付）");
        }
        const auto saved_cur = cur_;
        const auto saved_default = in_member_default_;
        const auto saved_addr = default_addr_local_;
        cur_ = f.init_start;
        in_member_default_ = true;
        default_addr_local_ = address_local;
        cb_.local_get(address_local);
        ValueTy value{};
        if (!emit_expr(value, f.type)) {
            cur_ = saved_cur;
            in_member_default_ = saved_default;
            default_addr_local_ = saved_addr;
            return false;
        }
        cur_ = saved_cur;
        in_member_default_ = saved_default;
        default_addr_local_ = saved_addr;
        if (value.type == wasm::ValType::empty) return bail("成员默认值是 void 表达式");
        if (value.user_type != kNoSlot) return bail("用户类型成员默认值不在子集内");
        if (!coerce(value, f.type)) return false;
        cb_.load(scalar_store_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
    }
    return true;
}

void Emitter::emit_copy_object(std::uint32_t type, std::uint32_t dst_local, std::uint32_t src_local) {
    const auto& td = types_[type];
    for (const auto& f : td.fields) {
        if (f.kind == FieldKind::user) {
            const auto dst_child = alloc_local(wasm::ValType::i32);
            const auto src_child = alloc_local(wasm::ValType::i32);
            cb_.local_get(dst_local);
            cb_.i32_const(static_cast<std::int32_t>(f.offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(dst_child);
            cb_.local_get(src_local);
            cb_.i32_const(static_cast<std::int32_t>(f.offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(src_child);
            emit_copy_object(f.user_type, dst_child, src_child);
            continue;
        }
        if (f.kind == FieldKind::vec) {
            const auto copy_fn = host_index(HostFn::mem_copy);
            const auto d = alloc_local(wasm::ValType::i32);
            const auto s = alloc_local(wasm::ValType::i32);
            cb_.local_get(dst_local);
            cb_.i32_const(static_cast<std::int32_t>(f.offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(d);
            cb_.local_get(src_local);
            cb_.i32_const(static_cast<std::int32_t>(f.offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(s);
            cb_.local_get(d);
            cb_.local_get(s);
            cb_.i32_const(12);
            cb_.call(copy_fn);
            continue;
        }
        cb_.local_get(dst_local);
        cb_.local_get(src_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.load(scalar_store_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
    }
}

void Emitter::emit_copy_value(std::uint32_t type, std::uint32_t dst_local,
                              std::uint32_t src_local) {
    const auto& td = types_[type];
    if (td.has_ctor2 && td.copy_ctor_slot != kNoSlot) {
        cb_.local_get(dst_local);
        cb_.local_get(src_local);
        cb_.call(slots_[td.copy_ctor_slot].funcidx);
        return;
    }
    emit_copy_object(type, dst_local, src_local);
}
void Emitter::emit_sret_store(std::uint32_t type, std::uint32_t src_local) {
    if (sret_slot_ == kNoSlot) {
        (void)bail("内部错误：sret 目的地址缺失");
        return;
    }
    emit_copy_object(type, sret_slot_, src_local);
}

auto Emitter::emit_user_return(ValueTy& value) -> bool {
    if (value.user_type != fn_ret_user_) {
        return bail("return 表达式的用户类型与函数返回类型不一致");
    }
    const auto src = alloc_local(wasm::ValType::i32);
    cb_.local_set(src);
    emit_sret_store(fn_ret_user_, src);
    return true;
}

// ————————————————————————————————————————————————————————————————
// 用户值类型：声明解析 / 方法体回放
// ————————————————————————————————————————————————————————————————

auto Emitter::at_std_string_type() const -> bool {
    if (kind() != Tok::identifier || text() != "std") return false;
    if (kind(1) != Tok::colon_colon) return false;
    const auto k2 = kind(2);
    if (k2 != Tok::identifier && k2 != Tok::kw_string) return false;
    return text(2) == "string";
}

auto Emitter::scan_to_semicolon(std::size_t& i) const -> bool {
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    int depth = 0;
    while (i <= last) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_brace || k == Tok::l_paren || k == Tok::l_square) {
            ++depth;
        } else if (k == Tok::r_brace || k == Tok::r_paren || k == Tok::r_square) {
            if (depth == 0) return false;
            --depth;
        } else if (k == Tok::semicolon && depth == 0) {
            return true;
        } else if (k == Tok::eof) {
            return false;
        }
        ++i;
    }
    return false;
}

void Emitter::restore_frame() {
    if (fp_local_ == kNoSlot) return;
    cb_.local_get(fp_local_);
    cb_.global_set(fp_global_);
}

auto Emitter::parse_method_params(std::vector<ParamSpec>& params, ThisMode& this_mode,
                                  std::uint32_t owner_type) -> bool {
    if (!match(Tok::l_paren)) return bail("方法形参表缺少 '('");
    this_mode = ThisMode::none;
    bool first = true;
    if (kind() != Tok::r_paren) {
        for (;;) {
            ThisMode mode = ThisMode::none;
            if (match(Tok::kw_out)) {
                mode = ThisMode::out;
            } else if (match(Tok::kw_inout)) {
                mode = ThisMode::inout;
            } else if (match(Tok::kw_move)) {
                mode = ThisMode::move_;
            } else if (match(Tok::kw_in)) {
                mode = ThisMode::in;
            } else {
                (void)match(Tok::kw_copy);
                (void)match(Tok::kw_forward);
            }
            ParamSpec p{};
            // `final this` / `override this`：覆盖（final = 不虚，override = 虚覆盖）。
            if ((kind() == Tok::kw_override ||
                 (kind() == Tok::identifier && text() == "final")) &&
                kind(1) == Tok::kw_this) {
                (void)take();
            }
            if (kind() == Tok::kw_this) {
                (void)take();
                if (!first) return bail("`this` 必须是第一个形参");
                this_mode = (mode == ThisMode::none) ? ThisMode::in : mode;
                p.name = std::string_view{"this"};
                p.this_mode = this_mode;
                p.type = wasm::ValType::i32;  // 方法内部 this 是对象地址
            } else {
                if (kind() != Tok::identifier) return bail("形参名必须是标识符或 `this`");
                p.name = text();
                (void)take();
                if (!match(Tok::colon)) {
                    // cpp2 的简写：`that`（无类型）= 所属类型的值参数。
                    if (owner_type == kNoSlot) {
                        return bail("形参必须写成 `名字: 类型`（自由函数的简写参数不在子集内）");
                    }
                    p.user_type = owner_type;
                    p.user_param = true;
                    p.type = wasm::ValType::i32;
                    params.push_back(p);
                    first = false;
                    if (match(Tok::comma)) continue;
                    break;
                }
                if (at_std_string_type()) {
                    if (mode == ThisMode::inout || mode == ThisMode::out) {
                        return bail("字符串 `inout`/`out` 形参不在直发子集内（交给 AST 报 E_LOW_0300）");
                    }
                    if (!match_std_string_type()) return bail("`std::string` 形参解析失败");
                    p.is_str = true;
                    p.type = wasm::ValType::i32;
                    params.push_back(p);
                    first = false;
                    if (match(Tok::comma)) continue;
                    break;
                }
                FieldDef f{};
                if (!parse_member_type(f)) return false;
                if (f.kind == FieldKind::user) {
                    p.user_type = f.user_type;
                    p.user_param = true;
                    p.type = wasm::ValType::i32;
                } else {
                    if (mode == ThisMode::inout || mode == ThisMode::out) {
                        return bail("标量 `inout`/`out` 形参不在直发子集内（写回协议待后续阶段）");
                    }
                    p.type = f.type;
                    p.is_bool = f.is_bool;
                }
                p.this_mode = mode;
            }
            params.push_back(p);
            first = false;
            if (match(Tok::comma)) continue;
            break;
        }
    }
    if (!match(Tok::r_paren)) return bail("方法形参表缺少 ')'");
    return true;
}

auto Emitter::parse_operator_name(std::string& out) -> bool {
    const Token op_tok = take();  // `operator`
    if (ts_.text_of(op_tok) != "operator") return bail("内部错误：运算符名位置不是 operator");
    if (kind() == Tok::colon) return bail("`operator` 后缺少符号");
    if (op_tok.off + op_tok.len != at().off) {
        return bail("`operator` 与符号之间不能有空白（与 cppfront 的词法规则一致）");
    }
    if (kind() == Tok::l_square) {
        (void)take();
        if (!match(Tok::r_square)) return bail("`operator[]` 必须是紧邻的空方括号");
        out = "operator[]";
        return true;
    }
    std::string_view sym{};
    switch (kind()) {
        case Tok::plus: sym = "+"; break;
        case Tok::minus: sym = "-"; break;
        case Tok::star: sym = "*"; break;
        case Tok::slash: sym = "/"; break;
        case Tok::percent: sym = "%"; break;
        case Tok::eq: sym = "="; break;
        case Tok::eq_eq: sym = "=="; break;
        case Tok::bang_eq: sym = "!="; break;
        case Tok::lt: sym = "<"; break;
        case Tok::lt_eq: sym = "<="; break;
        case Tok::gt: sym = ">"; break;
        case Tok::gt_eq: sym = ">="; break;
        case Tok::spaceship: sym = "<=>"; break;
        case Tok::plus_eq: sym = "+="; break;
        case Tok::minus_eq: sym = "-="; break;
        case Tok::star_eq: sym = "*="; break;
        case Tok::slash_eq: sym = "/="; break;
        case Tok::percent_eq: sym = "%="; break;
        default: return bail("该运算符重载不在直发子集内");
    }
    (void)take();
    out = std::string{"operator"} + std::string{sym};
    return true;
}

auto Emitter::parse_method_return(MethodDef& method) -> bool {
    if (!match(Tok::arrow)) return true;  // void
    if (kind() == Tok::identifier && text() == "_") {
        return bail("返回类型推导 `-> _` 不在直发子集内");
    }
    if (at_std_string_type()) {
        if (!match_std_string_type()) return bail("`std::string` 返回类型解析失败");
        method.ret_is_str = true;
        method.ret_scalar = wasm::ValType::i32;
        return true;
    }
    if (kind() == Tok::identifier && text() == "std") {
        if (kind(1) == Tok::colon_colon && kind(2) == Tok::identifier) {
            const auto name = text(2);
            if (name == "strong_ordering" || name == "weak_ordering") {
                (void)take();
                (void)take();
                (void)take();
                method.ret_strong_ordering = true;
                return true;
            }
        }
        return bail("限定名返回类型不在直发子集内");
    }
    if (kind() == Tok::identifier && text() == type_param_name_ && type_param_user_ == kNoSlot &&
        type_param_wasm_ != wasm::ValType::empty) {
        // 类型参数实例化为标量（`-> T`）。
        (void)take();
        method.ret_scalar = type_param_wasm_;
        return true;
    }
    if (kind() == Tok::identifier) {
        const auto ti = type_index_of_name(text());
        if (ti == kNoSlot) return bail("返回类型名不是已声明的用户值类型（顺序敏感）");
        (void)take();
        method.ret_user = ti;
        return true;
    }
    const bool is_bool = (kind() == Tok::kw_bool);
    wasm::ValType rt = wasm::ValType::empty;
    if (!parse_type(rt)) return false;
    method.ret_scalar = rt;
    method.ret_is_bool = is_bool;
    return true;
}

auto Emitter::scan_method_body(MethodDef& method) -> bool {
    if (match(Tok::semicolon)) {
        method.no_body = true;
        return true;
    }
    if (!match(Tok::eq)) return bail("类型体成员既不是字段也不是方法（缺少 '=' 或 ';'）");
    method.body_start = cur_;
    if (kind() == Tok::l_brace) {
        std::size_t i = cur_;
        if (!skip_balanced(i, Tok::l_brace, Tok::r_brace)) return bail("方法体未闭合（缺少 '}'）");
        cur_ = i;
        return true;
    }
    std::size_t i = cur_;
    if (!scan_to_semicolon(i)) return bail("方法简写体缺少 ';'");
    cur_ = i;
    return true;
}

auto Emitter::parse_user_type_decl() -> bool {
    const Token name_tok = at();
    const auto name = ts_.text_of(name_tok);
    (void)take();
    if (!match(Tok::colon)) return bail("类型声明缺少 ':'");
    bool is_value = false;
    bool is_enum = false;
    bool is_interface = false;
    while (kind() == Tok::at) {
        (void)take();
        if (kind() != Tok::identifier) return bail("注解名必须是标识符");
        const auto ann = take();
        const auto ann_text = ts_.text_of(ann);
        if (ann_text == "value") {
            is_value = true;
        } else if (ann_text == "enum") {
            is_enum = true;
        } else if (ann_text == "interface") {
            is_interface = true;
        } else {
            return bail(std::format("注解 '@{}' 不在直发子集内", ann_text));
        }
    }
    if (!match(Tok::kw_type)) {
        return bail("类型声明缺少 `type`（子集只支持 `Name: [@value] type = { ... }`）");
    }
    if (!match(Tok::eq)) return bail("类型声明必须是 `Name: type = { ... }`");
    if (!match(Tok::l_brace)) return bail("类型体缺少 '{'");
    return parse_type_body(name, is_value, is_enum, is_interface);
}

auto Emitter::parse_type_body(std::string_view name, bool is_value, bool is_enum,
                              bool is_interface) -> bool {

    // 先注册占位类型：方法签名里的自引用（`-> Vec2` / `that: Vec2`）必须能解析。
    // 布局与字段在类型体解析完后回填；字段自引用（图类型）会按 size==0 拒绝。
    const auto idx = static_cast<std::uint32_t>(types_.size());
    type_by_name_.emplace(name, idx);
    types_.push_back(TypeDef{});
    types_[idx].name = name;

    TypeDef td{};
    td.name = name;
    td.is_value = true;
    td.is_enum = is_enum;
    td.is_interface = is_interface;
    td.defined = true;
    if (is_interface) {
        // @interface：接口子对象头 = type_id（8 字节含对齐）。
        td.size = 8;
        td.align = 4;
    }
    std::uint32_t off = 0;
    std::uint32_t max_align = 1;
    if (is_enum) {
        // `@enum`：成员列表 `name; name; ...`，值 0,1,2...
        std::int64_t next_value = 0;
        while (!failed() && kind() != Tok::r_brace) {
            if (at_end()) return bail("枚举体未闭合（缺少 '}'）");
            if (kind() != Tok::identifier) return bail("枚举成员必须是标识符");
            td.enum_members.emplace_back(text(), next_value++);
            (void)take();
            if (!match(Tok::semicolon)) return bail("枚举成员缺少 ';'");
        }
        if (!match(Tok::r_brace)) return bail("枚举体未闭合（缺少 '}'）");
        td.align = 4;
        td.size = 4;
        types_[idx] = std::move(td);
        types_[idx].name = name;
        (void)match(Tok::semicolon);
        types_parsed_ = true;
        return true;
    }

    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("类型体未闭合（缺少 '}'）");
        // 基类子对象：`this: Base = ();`（@interface 或普通基类）。
        if (kind() == Tok::kw_this) {
            (void)take();
            if (!match(Tok::colon)) return bail("基类子对象必须写成 `this: Base = ();`");
            if (kind() != Tok::identifier) return bail("基类名必须是标识符");
            const auto base = type_index_of_name(text());
            if (base == kNoSlot) return bail("基类类型名不是已声明的用户类型");
            (void)take();
            if (!match(Tok::eq)) return bail("基类子对象缺少默认值 `= ()`");
            if (!match(Tok::l_paren)) return bail("基类子对象默认值必须是 `()`");
            if (!match(Tok::r_paren)) return bail("基类子对象默认值必须是 `()`");
            if (!match(Tok::semicolon)) return bail("基类子对象声明缺少 ';'");
            FieldDef f{};
            synth_names_.push_back("this");
            f.name = synth_names_.back();
            f.kind = FieldKind::user;
            f.user_type = base;
            f.size = types_[base].size;
            const std::uint32_t falign =
                (types_[base].align == 0) ? 4u : types_[base].align;
            off = ((off + falign - 1) / falign) * falign;
            f.offset = off;
            off += f.size;
            if (falign > max_align) max_align = falign;
            td.fields.push_back(f);
            continue;
        }
        if (kind() != Tok::identifier) return bail("类型体成员形态不在子集内");

        // 运算符方法：`operator+ : (...) ...`
        if (text() == "operator" && kind(1) != Tok::colon) {
            MethodDef m{};
            if (!parse_operator_name(m.name)) return false;
            if (!match(Tok::colon)) return bail("运算符方法缺少 ':'");
            if (!parse_method_params(m.params, m.this_mode, idx)) return false;
            if (!parse_method_return(m)) return false;
            if (!scan_method_body(m)) return false;
            td.methods.push_back(std::move(m));
            continue;
        }
        // 普通方法：`name : ( ... ) ...`
        if (kind(1) == Tok::colon && kind(2) == Tok::l_paren) {
            MethodDef m{};
            m.name = std::string{text()};
            (void)take();  // 名字
            (void)take();  // ':'
            if (!parse_method_params(m.params, m.this_mode, idx)) return false;
            if (!parse_method_return(m)) return false;
            if (!scan_method_body(m)) return false;
            td.methods.push_back(std::move(m));
            continue;
        }

        // 数据成员：`name : type [= init] ;`
        const Token fname_tok = at();
        (void)take();
        if (!match(Tok::colon)) return bail("字段声明缺少 ':'");
        FieldDef f{};
        f.name = ts_.text_of(fname_tok);
        if (!parse_member_type(f)) return false;
        if (f.kind == FieldKind::user && f.size == 0) {
            return bail("字段类型是正在定义的类型或空类型（自引用/图类型不在阶段 B1 子集内）");
        }
        if (match(Tok::eq)) {
            f.init_start = cur_;
            f.has_init = true;
            std::size_t i = cur_;
            if (!scan_to_semicolon(i)) return bail("字段默认值缺少 ';'");
            f.init_end = i;
            cur_ = i;
        }
        if (!match(Tok::semicolon)) return bail("字段声明缺少 ';'");
        const auto a = (f.kind == FieldKind::user)
                           ? types_[f.user_type].align
                           : (f.kind == FieldKind::vec ? std::uint32_t{4} : f.size);
        if (a > max_align) max_align = a;
        off = align_up_u32(off, a);
        f.offset = off;
        off += f.size;
        td.fields.push_back(std::move(f));
    }
    if (!match(Tok::r_brace)) return bail("类型体未闭合（缺少 '}'）");
    td.align = max_align;
    td.size = align_up_u32(off, max_align);
    if (td.size == 0) td.size = td.align;

    for (const auto& m : td.methods) {
        if (m.name != "operator=") continue;
        if (m.this_mode == ThisMode::move_) {
            td.has_dtor = true;
        }
    }

    // 回填占位类型（前面按名字注册过，方法签名里的自引用已经用它解析）。
    // 实现类型：接口基类的虚方法必须全部覆盖（交给 AST 报 iface 诊断）。
    for (const auto& bf : td.fields) {
        if (bf.kind != FieldKind::user || bf.user_type == kNoSlot) continue;
        if (!types_[bf.user_type].is_interface) continue;
        for (const auto& v : types_[bf.user_type].methods) {
            bool overridden = false;
            for (const auto& m : td.methods) {
                if (m.name == v.name) {
                    overridden = true;
                    break;
                }
            }
            if (!overridden) {
                return bail("实现类型缺少接口方法的覆盖（交给 AST 的 iface 检查）");
            }
        }
    }
    types_[idx] = std::move(td);
    types_[idx].name = name;
    // 为每个有体方法预留 wasm 函数槽（`this` 恒为第一个 i32 形参；sret 追加为最后一项）。
    auto& def = types_[idx];
    for (std::uint32_t mi = 0; mi < def.methods.size(); ++mi) {
        auto& m = def.methods[mi];
        if (m.no_body) continue;
        wasm::FuncType ft{};
        ft.params.push_back(wasm::ValType::i32);
        for (std::size_t pi = 1; pi < m.params.size(); ++pi) {
            ft.params.push_back(m.params[pi].type);
        }
        if (m.ret_user != kNoSlot) {
            ft.params.push_back(wasm::ValType::i32);  // sret 目的地址
        } else if (m.ret_scalar != wasm::ValType::empty) {
            ft.results.push_back(m.ret_scalar);
        }
        const auto slot = reserve_slot(std::string_view{}, std::move(ft), pos_of(at()), false);
        slots_[slot].ret_user = m.ret_user;
        slots_[slot].ret_is_str = m.ret_is_str;
        slots_[slot].has_sret = (m.ret_user != kNoSlot);
        slots_[slot].bool_result = m.ret_is_bool;
        m.slot = slot;
        pending_methods_.emplace_back(idx, mi);
    }
    // 记下特殊函数的槽（构造 / 赋值 / 析构）。
    for (const auto& m : def.methods) {
        if (m.slot == kNoSlot) continue;
        if (m.name == "operator=" && m.this_mode == ThisMode::out && m.params.size() == 2 &&
            m.params[1].user_param && m.params[1].user_type == idx) {
            def.has_ctor2 = true;
            def.copy_ctor_slot = m.slot;
        } else if (m.name == "operator=" && m.this_mode == ThisMode::inout &&
                   m.params.size() == 2 && m.params[1].user_param &&
                   m.params[1].user_type == idx) {
            def.has_assign_op = true;
            def.assign_slot = m.slot;
        } else if (m.name == "operator=" && m.this_mode == ThisMode::move_) {
            def.has_dtor = true;
            def.dtor_slot = m.slot;
        }
    }
    (void)match(Tok::semicolon);
    types_parsed_ = true;
    return true;
}


auto Emitter::emit_method_body(std::uint32_t slot_index, const std::vector<ParamSpec>& params,
                               std::uint32_t this_type, bool is_dtor) -> bool {
    const FnSlot fn = slots_[slot_index];

    // 保存外层函数状态（方法体回放会临时换一套上下文）。
    auto saved_cb = std::move(cb_);
    auto saved_locals = std::move(locals_);
    auto saved_scopes = std::move(scopes_);
    auto saved_obj_scopes = std::move(obj_scopes_);
    auto saved_temps = std::move(stmt_temps_);
    auto saved_loops = std::move(loops_);
    const auto saved_open = open_labels_;
    const auto saved_params = param_count_;
    const auto saved_depth = expr_depth_;
    const auto saved_result = fn_result_;
    const auto saved_fp = fp_local_;
    const auto saved_sret = sret_slot_;
    const auto saved_this = cur_this_type_;
    const auto saved_ret_user = fn_ret_user_;
    const auto saved_in_default = in_member_default_;
    const auto saved_default_addr = default_addr_local_;
    const auto saved_fn_name = cur_fn_name_;
    const auto saved_in_dtor = in_dtor_;
    auto saved_try_exit = std::move(try_exit_stack_);
    auto saved_try_depth = std::move(try_obj_depth_);

    cb_ = wasm::CodeBuilder{};
    locals_.clear();
    scopes_.clear();
    scopes_.emplace_back();
    obj_scopes_.clear();
    stmt_temps_.clear();
    loops_.clear();
    open_labels_ = 0;
    expr_depth_ = 0;
    // 注意：wasm 局部索引从**全部形参**之后开始，sret 的隐藏 i32 也是形参。
    param_count_ = static_cast<std::uint32_t>(fn.type.params.size());
    fn_result_ = fn.type.results.empty() ? wasm::ValType::empty : fn.type.results[0];
    fp_local_ = kNoSlot;
    sret_slot_ = fn.has_sret ? static_cast<std::uint32_t>(params.size()) : kNoSlot;
    cur_this_type_ = this_type;
    fn_ret_user_ = fn.ret_user;
    pre_clauses_.clear();
    post_clauses_.clear();
    in_member_default_ = false;
    default_addr_local_ = kNoSlot;
    cur_fn_name_ = {};
    in_dtor_ = is_dtor;
    try_exit_stack_.clear();
    try_obj_depth_.clear();

    // 参数层：move 形参的对象在这里析构；方法体 emit_block 会再压一层。
    obj_scopes_.emplace_back();
    for (std::size_t p = 0; p < params.size(); ++p) {
        Binding b{static_cast<std::uint32_t>(p), params[p].type};
        b.is_bool = params[p].is_bool;
        b.is_str = params[p].is_str;
        b.user_type = params[p].user_type;
        b.readonly_object = (params[p].user_param && p != 0 &&
                             (params[p].this_mode == ThisMode::in ||
                              params[p].this_mode == ThisMode::none));
        if (p != 0 && params[p].user_param && params[p].this_mode == ThisMode::move_) {
            const auto live = alloc_local(wasm::ValType::i32);
            cb_.i32_const(1);
            cb_.local_set(live);
            b.live_local = live;
            obj_scopes_.back().push_back(
                ObjEntry{static_cast<std::uint32_t>(p), live, params[p].user_type});
        }
        declare_name(params[p].name, b);
    }

    bool terminates = false;
    if (kind() == Tok::l_brace) {
        if (!emit_block(terminates)) return false;
    } else {
        ValueTy value{};
        if (!emit_expr(value, fn_ret_user_ != kNoSlot ? wasm::ValType::i32 : fn_result_)) {
            return false;
        }
        if (fn_ret_user_ != kNoSlot) {
            if (!emit_user_return(value)) return false;
            restore_frame();
            cb_.return_();
        } else if (fn_result_ == wasm::ValType::empty) {
            if (value.type != wasm::ValType::empty) cb_.drop();
            restore_frame();
            cb_.return_();
        } else {
            if (!coerce(value, fn_result_)) return false;
            if (value.type != fn_result_) return bail("方法简写体类型与返回类型不一致");
            restore_frame();
            cb_.return_();
        }
        (void)match(Tok::semicolon);
        terminates = true;
    }
    if (!terminates) {
        // 落到函数末尾：sret / 值返回都必须已覆盖全部路径，否则回退。
        if (fn_ret_user_ != kNoSlot || fn_result_ != wasm::ValType::empty) {
            return bail("值函数的函数体没有显式 return（子集要求显式 return）");
        }
        // 方法体块已经析构并弹出自己那层；剩下的是参数层（move 形参）。
        for (auto s = obj_scopes_.rbegin(); s != obj_scopes_.rend(); ++s) {
            for (auto it = s->rbegin(); it != s->rend(); ++it) emit_destroy_object(*it);
        }
        restore_frame();
    }
    if (open_labels_ != 0) return bail("内部错误：方法体控制块未配平");
    if (terminates) cb_.unreachable();
    cb_.end();
    // 函数体先不 define：里面可能有待回填的全局引用（全局允许定义在函数之后）。
    // 收尾统一回填后再交给模块（§12.1 占位符 + 回填）。
    {
        DeferredBody body{};
        body.funcidx = fn.funcidx;
        body.locals = locals_;
        body.code = std::move(cb_).take();
        body.globals = std::move(cur_pending_globals_);
        cur_pending_globals_.clear();
        deferred_bodies_.push_back(std::move(body));
    }
    slots_[slot_index].defined = true;

    cb_ = std::move(saved_cb);
    locals_ = std::move(saved_locals);
    scopes_ = std::move(saved_scopes);
    obj_scopes_ = std::move(saved_obj_scopes);
    stmt_temps_ = std::move(saved_temps);
    loops_ = std::move(saved_loops);
    open_labels_ = saved_open;
    param_count_ = saved_params;
    expr_depth_ = saved_depth;
    fn_result_ = saved_result;
    fp_local_ = saved_fp;
    sret_slot_ = saved_sret;
    cur_this_type_ = saved_this;
    fn_ret_user_ = saved_ret_user;
    in_member_default_ = saved_in_default;
    default_addr_local_ = saved_default_addr;
    return true;
}

auto Emitter::emit_method_bodies() -> bool {
    for (const auto [ti, mi] : pending_methods_) {
        if (failed()) return false;
        auto& m = types_[ti].methods[mi];
        const auto saved_cur = cur_;
        cur_ = m.body_start;
        if (!emit_method_body(m.slot, m.params, ti, types_[ti].dtor_slot == m.slot)) {
            cur_ = saved_cur;
            return false;
        }
        cur_ = saved_cur;
    }
    return true;
}

// ————————————————————————————————————————————————————————————————
// 用户值类型：构造表达式 / 成员访问 / 运算符
// ————————————————————————————————————————————————————————————————

auto Emitter::emit_construct_expr(std::uint32_t type, ValueTy& out) -> bool {
    const auto& td = types_[type];
    // 先数一下实参个数（顶层逗号），再按 arity 选构造函数；多个同 arity → 回退。
    std::size_t argc = 0;
    bool has_args = false;
    {
        std::size_t i = cur_;
        int depth = 0;
        for (; i < toks().size(); ++i) {
            const auto k = toks()[i].kind;
            if (k == Tok::l_paren || k == Tok::l_brace || k == Tok::l_square) {
                ++depth;
            } else if (k == Tok::r_paren || k == Tok::r_brace || k == Tok::r_square) {
                --depth;
                if (depth == 0) break;
            } else if (k == Tok::comma && depth == 1) {
                ++argc;
                has_args = true;
            } else if (k == Tok::eof) {
                break;
            } else if (depth == 1 && !has_args) {
                has_args = true;
            }
        }
        if (has_args) ++argc;
    }
    const MethodDef* ctor = nullptr;
    std::size_t matches = 0;
    for (const auto& m : td.methods) {
        if (m.name != "operator=" || m.this_mode != ThisMode::out) continue;
        if (m.no_body) continue;
        if (m.params.size() == argc + 1) {
            ctor = &m;
            ++matches;
        }
    }
    if (matches > 1) return bail("同 arity 的构造函数重载不在直发子集内");

    if (!match(Tok::l_paren)) return bail("构造调用缺少 '('");
    const auto addr = alloc_object_slot(type);
    emit_zero_init(type, addr);
    if (!emit_member_defaults(type, addr)) return false;
    if (ctor == nullptr) {
        if (argc != 0) {
            return bail(std::format("类型 '{}' 没有匹配 {}-实参的构造函数", td.name, argc));
        }
        if (!match(Tok::r_paren)) return bail("构造调用缺少 ')'");
    } else {
        // 先求值实参到局部，再按 [this, args...] 顺序压栈（块内栈高更稳）。
        std::vector<std::uint32_t> arg_locals{};
        for (std::size_t pi = 1; pi < ctor->params.size(); ++pi) {
            if (pi > 1 && !match(Tok::comma)) return bail("构造实参个数与形参不符");
            ValueTy arg{};
            if (!emit_expr(arg, ctor->params[pi].type)) return false;
            if (ctor->params[pi].user_param) {
                if (arg.user_type != ctor->params[pi].user_type) {
                    return bail("构造实参的用户类型不匹配");
                }
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                const auto tmp = alloc_object_slot(arg.user_type);
                emit_copy_value(arg.user_type, tmp, src);
                arg_locals.push_back(tmp);
            } else {
                if (arg.user_type != kNoSlot) return bail("标量形参收到用户类型实参");
                if (!coerce(arg, ctor->params[pi].type)) return false;
                const auto slot = alloc_local(ctor->params[pi].type);
                cb_.local_set(slot);
                arg_locals.push_back(slot);
            }
        }
        if (match(Tok::comma)) return bail("构造实参多于形参");
        if (!match(Tok::r_paren)) return bail("构造调用缺少 ')'");
        cb_.local_get(addr);
        for (const auto slot : arg_locals) cb_.local_get(slot);
        cb_.call(slots_[ctor->slot].funcidx);
    }
    cb_.local_get(addr);
    out = ValueTy{wasm::ValType::i32};
    out.user_type = type;
    out.fresh = true;
    out.temp_addr = addr;
    note_temp_object(type, addr);
    return true;
}

auto Emitter::emit_method_invoke(std::uint32_t address_local, const MethodDef& method,
                                 bool bracket, ValueTy& out) -> bool {
    if (method.no_body) return bail("无体运算符不能作为普通方法调用");
    std::vector<std::uint32_t> arg_locals{};
    if (bracket) {
        if (method.params.size() != 2) return bail("`operator[]` 必须恰好一个下标形参");
        if (method.params[1].user_param) return bail("下标必须是标量");
        ValueTy arg{};
        if (!emit_expr(arg, method.params[1].type)) return false;
        if (arg.user_type != kNoSlot) return bail("下标必须是标量");
        if (!coerce(arg, method.params[1].type)) return false;
        const auto slot = alloc_local(method.params[1].type);
        cb_.local_set(slot);
        arg_locals.push_back(slot);
        if (!match(Tok::r_square)) return bail("下标表达式缺少 ']'");
    } else {
        if (!match(Tok::l_paren)) return bail("方法调用缺少 '('");
        for (std::size_t pi = 1; pi < method.params.size(); ++pi) {
            if (pi > 1 && !match(Tok::comma)) return bail("方法实参个数与形参不符");
            ValueTy arg{};
            if (!emit_expr(arg, method.params[pi].type)) return false;
            if (method.params[pi].user_param) {
                if (arg.user_type != method.params[pi].user_type) {
                    return bail("方法实参的用户类型不匹配");
                }
                if (method.params[pi].this_mode == ThisMode::move_) {
                    std::uint32_t passed = kNoSlot;
                    if (arg.src_live != kNoSlot) {
                        const auto src = alloc_local(wasm::ValType::i32);
                        cb_.local_set(src);
                        cb_.i32_const(0);
                        cb_.local_set(arg.src_live);
                        passed = src;
                    } else if (arg.fresh && arg.temp_addr != kNoSlot) {
                        cb_.drop();
                        take_stmt_temp(arg.temp_addr);
                        passed = arg.temp_addr;
                    } else {
                        return bail("move 实参必须是局部对象或临时对象");
                    }
                    arg_locals.push_back(passed);
                } else if (method.params[pi].this_mode == ThisMode::inout) {
                    const auto src = alloc_local(wasm::ValType::i32);
                    cb_.local_set(src);
                    arg_locals.push_back(src);
                } else {
                    const auto src = alloc_local(wasm::ValType::i32);
                    cb_.local_set(src);
                    const auto tmp = alloc_object_slot(arg.user_type);
                    emit_copy_value(arg.user_type, tmp, src);
                    arg_locals.push_back(tmp);
                }
            } else {
                if (arg.user_type != kNoSlot) return bail("标量形参收到用户类型实参");
                if (!coerce(arg, method.params[pi].type)) return false;
                const auto slot = alloc_local(method.params[pi].type);
                cb_.local_set(slot);
                arg_locals.push_back(slot);
            }
        }
        if (match(Tok::comma)) return bail("方法实参多于形参");
        if (!match(Tok::r_paren)) return bail("方法调用缺少 ')'");
    }
    std::uint32_t dst = kNoSlot;
    if (method.ret_user != kNoSlot) dst = alloc_object_slot(method.ret_user);
    cb_.local_get(address_local);
    for (const auto slot : arg_locals) cb_.local_get(slot);
    if (dst != kNoSlot) cb_.local_get(dst);
    cb_.call(slots_[method.slot].funcidx);
    if (method.ret_user != kNoSlot) {
        cb_.local_get(dst);
        out = ValueTy{wasm::ValType::i32};
        out.user_type = method.ret_user;
        out.fresh = true;
    } else if (method.ret_scalar != wasm::ValType::empty) {
        out = ValueTy{method.ret_scalar};
        out.is_bool = method.ret_is_bool;
        out.is_str = method.ret_is_str;
    } else {
        out = ValueTy{};
    }
    return true;
}

auto Emitter::emit_host_member(const std::string& cls, std::uint32_t handle_local,
                               std::string_view member, ValueTy& out) -> bool {
    const std::string base = cls + "." + std::string{member};
    const auto lookup_sym = [&](const std::string& q) -> const Options::HostSym* {
        for (const auto& s2 : opt_.host_syms) {
            if (s2.module + "::" + s2.name == q) return &s2;
        }
        return nullptr;
    };
    // 方法：`p.norm(...)` → `cls.member`（第 0 个形参是 handle）
    const auto m_it = host_sym_funcidx_.find(base);
    if (m_it != host_sym_funcidx_.end() && kind() == Tok::l_paren) {
        const auto* hs = lookup_sym(base);
        if (hs == nullptr) return bail("宿主方法的签名缺失");
        (void)take();  // '('
        std::vector<std::uint32_t> als{};
        for (std::size_t k = 1; k < hs->params.size(); ++k) {
            if (!match(Tok::comma)) return bail("宿主方法的实参不足");
            ValueTy a{};
            if (!emit_expr(a, hs->params[k])) return false;
            if (!coerce(a, hs->params[k])) return false;
            const auto l = alloc_local(hs->params[k]);
            cb_.local_set(l);
            als.push_back(l);
        }
        if (!match(Tok::r_paren)) return bail("宿主方法缺少 ')'");
        cb_.local_get(handle_local);
        for (const auto l : als) cb_.local_get(l);
        cb_.call(m_it->second);
        out = ValueTy{hs->results.empty() ? wasm::ValType::empty : hs->results[0]};
        return true;
    }
    // 字段：`p.x` → `cls.member.get`
    const auto g_it = host_sym_funcidx_.find(base + ".get");
    if (g_it != host_sym_funcidx_.end() && kind() != Tok::l_paren) {
        const auto* hs = lookup_sym(base + ".get");
        cb_.local_get(handle_local);
        cb_.call(g_it->second);
        out = ValueTy{(hs != nullptr && !hs->results.empty()) ? hs->results[0]
                                                              : wasm::ValType::i32};
        return true;
    }
    return bail("宿主成员形态不在子集内（只支持方法调用与字段 get）");
}

auto Emitter::emit_member_chain(std::uint32_t type, std::uint32_t address_local, ValueTy& out)
    -> bool {
    if (type < types_.size() && types_[type].is_error) {
        if (kind() != Tok::dot) return bail("std::error 成员访问形态不在子集内");
        (void)take();
        if (kind() != Tok::identifier) return bail("std::error 成员名必须是标识符");
        const auto member = text();
        (void)take();
        if (!match(Tok::l_paren)) return bail("std::error 方法缺少 '('");
        if (!match(Tok::r_paren)) return bail("std::error 方法不接受实参");
        const FieldDef* f = nullptr;
        for (const auto& ff : types_[type].fields) {
            if (ff.name == member) {
                f = &ff;
                break;
            }
        }
        if (f == nullptr) return bail(std::format("std::error 没有成员 '{}'", member));
        cb_.local_get(address_local);
        cb_.load(scalar_load_op(false, f->type, f->size), log2_of_width(f->size), f->offset);
        out = ValueTy{f->type};
        out.is_str = (f->kind == FieldKind::str);
        return true;
    }
    if (type < types_.size() && types_[type].is_optional) {
        if (kind() != Tok::dot) return bail("optional 成员访问形态不在子集内");
        (void)take();
        if (kind() != Tok::identifier) return bail("optional 成员名必须是标识符");
        const auto member = text();
        (void)take();
        if (!match(Tok::l_paren)) return bail("optional 方法缺少 '('");
        const auto elem = types_[type].opt_elem;
        const std::uint32_t esize =
            (elem == wasm::ValType::i64 || elem == wasm::ValType::f64) ? 8 : 4;
        const std::uint32_t voff = (4 + esize - 1) / esize * esize;
        const auto load_value = [&]() {
            cb_.local_get(address_local);
            cb_.load(scalar_load_op(false, elem, esize), log2_of_width(esize), voff);
        };
        if (member == "value") {
            if (!match(Tok::r_paren)) return bail("value 不接受实参");
            cb_.local_get(address_local);
            cb_.load(wasm::Op::i32_load, 2, 0);
            open_if(elem);
            load_value();
            cb_.else_();
            cb_.op(wasm::Op::unreachable);
            close_block();
            out = ValueTy{elem};
            return true;
        }
        if (member == "value_or") {
            ValueTy d{};
            if (!emit_expr(d, elem)) return false;
            if (!coerce(d, elem)) return false;
            const auto ds = alloc_local(elem);
            cb_.local_set(ds);
            if (!match(Tok::r_paren)) return bail("value_or 缺少 ')'");
            cb_.local_get(address_local);
            cb_.load(wasm::Op::i32_load, 2, 0);
            open_if(elem);
            load_value();
            cb_.else_();
            cb_.local_get(ds);
            close_block();
            out = ValueTy{elem};
            return true;
        }
        return bail(std::format("optional 方法 '{}' 不在子集内", member));
    }
    for (;;) {
        if (kind() == Tok::dot || kind() == Tok::dot_dot || kind() == Tok::arrow) {
            (void)take();
            if (kind() != Tok::identifier) return bail("成员名必须是标识符");
            const auto member = text();
            (void)take();
            if (type == expected_type_) {
                if (!match(Tok::l_paren)) return bail(std::format("expected 方法 '{}' 缺少 '('", member));
                if (member == "has_value") {
                    if (!match(Tok::r_paren)) return bail("has_value 不接受实参");
                    cb_.local_get(address_local);
                    cb_.load(wasm::Op::i32_load, 2, 0);
                    cb_.i32_const(0);
                    cb_.op(wasm::Op::i32_ne);
                    out = ValueTy{wasm::ValType::i32};
                    out.is_bool = true;
                    return true;
                }
                if (member == "value") {
                    if (!match(Tok::r_paren)) return bail("value 不接受实参");
                    cb_.local_get(address_local);
                    cb_.load(wasm::Op::i32_load, 2, 0);
                    open_if(wasm::ValType::i64);
                    cb_.local_get(address_local);
                    cb_.load(wasm::Op::i64_load, 3, 8);
                    cb_.else_();
                    cb_.op(wasm::Op::unreachable);  // 错误通道取 value：trap
                    close_block();
                    out = ValueTy{wasm::ValType::i64};
                    return true;
                }
                if (member == "error") {
                    if (!match(Tok::r_paren)) return bail("error 不接受实参");
                    cb_.local_get(address_local);
                    cb_.load(wasm::Op::i32_load, 2, 0);
                    cb_.op(wasm::Op::i32_eqz);
                    open_if(wasm::ValType::i32);
                    cb_.local_get(address_local);
                    cb_.load(wasm::Op::i32_load, 2, 16);
                    cb_.else_();
                    cb_.op(wasm::Op::unreachable);  // 成功通道取 error：trap
                    close_block();
                    out = ValueTy{wasm::ValType::i32};
                    out.is_str = true;
                    return true;
                }
                return bail(std::format("expected 方法 '{}' 不在子集内", member));
            }
            // 成员方法重载：按实参个数（不含 this）选第一个匹配的重载。
            const MethodDef* method = nullptr;
            if (kind() == Tok::l_paren) {
                const auto non_this_args = count_call_args();
                for (const auto& m : types_[type].methods) {
                    if (m.name != member) continue;
                    const auto non_this =
                        (m.this_mode != ThisMode::none && !m.params.empty())
                            ? m.params.size() - 1
                            : m.params.size();
                    if (non_this == non_this_args) {
                        method = &m;
                        break;
                    }
                }
            }
            if (method == nullptr) method = find_method(type, member);
            if (method != nullptr && kind() == Tok::l_paren) {
                return emit_method_invoke(address_local, *method, false, out);
            }
            const FieldDef* field = nullptr;
            for (const auto& f : types_[type].fields) {
                if (f.name == member) {
                    field = &f;
                    break;
                }
            }
            if (field == nullptr) {
                // UFCS：成员未命中 → 自由函数 `f(receiver)`（单参形态）。
                const auto fs = slot_of(member);
                if (fs != kNoSlot && slots_[fs].type.params.size() == 1 &&
                    !slots_[fs].has_sret) {
                    if (!match(Tok::l_paren)) return bail("UFCS 调用缺少 '('");
                    if (!match(Tok::r_paren)) return bail("UFCS 调用只支持无参成员形态");
                    cb_.local_get(address_local);
                    cb_.call(slots_[fs].funcidx);
                    out = ValueTy{slots_[fs].type.results.empty() ? wasm::ValType::empty
                                                                  : slots_[fs].type.results[0]};
                    out.is_bool = slots_[fs].bool_result;
                    out.user_type = slots_[fs].ret_user;
                    out.is_str = slots_[fs].ret_is_str;
                    return true;
                }
                return bail(std::format("类型 '{}' 没有成员 '{}'", types_[type].name, member));
            }
            if (field->kind == FieldKind::user) {
                const auto child = alloc_local(wasm::ValType::i32);
                cb_.local_get(address_local);
                cb_.i32_const(static_cast<std::int32_t>(field->offset));
                cb_.op(wasm::Op::i32_add);
                cb_.local_set(child);
                if (kind() == Tok::dot || kind() == Tok::l_square) {
                    type = field->user_type;
                    address_local = child;
                    continue;
                }
                cb_.local_get(child);
                out = ValueTy{wasm::ValType::i32};
                out.user_type = field->user_type;
                return true;
            }
            cb_.local_get(address_local);
            cb_.load(scalar_load_op(field->is_bool, field->type, field->size),
                     log2_of_width(field->size), field->offset);
            out = ValueTy{field->type};
            out.is_bool = field->is_bool;
            out.is_str = (field->kind == FieldKind::str);
            return true;
        }
        if (kind() == Tok::l_square) {
            (void)take();
            const MethodDef* method = find_method(type, "operator[]");
            if (method == nullptr) return bail("下标访问需要 `operator[]` 成员函数");
            return emit_method_invoke(address_local, *method, true, out);
        }
        return bail("成员访问形态不在子集内");
    }
}

auto Emitter::emit_user_binary(Tok op, std::uint32_t type, std::uint32_t lhs_local,
                               ValueTy& out) -> bool {
    // 右值地址已在栈顶。
    const auto rhs_local = alloc_local(wasm::ValType::i32);
    cb_.local_set(rhs_local);
    std::string_view op_name{};
    switch (op) {
        case Tok::plus: op_name = "operator+"; break;
        case Tok::minus: op_name = "operator-"; break;
        case Tok::star: op_name = "operator*"; break;
        case Tok::slash: op_name = "operator/"; break;
        case Tok::percent: op_name = "operator%"; break;
        case Tok::eq_eq: op_name = "operator=="; break;
        case Tok::bang_eq: op_name = "operator!="; break;
        case Tok::lt: op_name = "operator<"; break;
        case Tok::lt_eq: op_name = "operator<="; break;
        case Tok::gt: op_name = "operator>"; break;
        case Tok::gt_eq: op_name = "operator>="; break;
        default: return bail("该运算符不在用户类型子集内");
    }
    const auto* method = find_method(type, op_name);
    if (method != nullptr && !method->no_body) {
        if (method->params.size() != 2) return bail("二元运算符必须恰好一个实参");
        std::uint32_t arg_local = rhs_local;
        if (method->params[1].user_param) {
            if (method->params[1].user_type != type) {
                return bail("二元运算符的实参类型与接收者不一致");
            }
            const auto tmp = alloc_object_slot(type);
            emit_copy_value(type, tmp, rhs_local);
            arg_local = tmp;
        }
        std::uint32_t dst = kNoSlot;
        if (method->ret_user != kNoSlot) dst = alloc_object_slot(method->ret_user);
        cb_.local_get(lhs_local);
        cb_.local_get(arg_local);
        if (dst != kNoSlot) cb_.local_get(dst);
        cb_.call(slots_[method->slot].funcidx);
        if (dst != kNoSlot) {
            cb_.local_get(dst);
            out = ValueTy{wasm::ValType::i32};
            out.user_type = method->ret_user;
            out.fresh = true;
        } else if (method->ret_scalar != wasm::ValType::empty) {
            out = ValueTy{method->ret_scalar};
            out.is_bool = method->ret_is_bool;
        } else {
            out = ValueTy{};
        }
        return true;
    }
    // 无体运算符：`==`/`!=` 走成员相等；`<`/`<=`/`>`/`>=` 走 `<=>` 的字典序。
    if (op == Tok::eq_eq || op == Tok::bang_eq || op == Tok::lt || op == Tok::lt_eq ||
        op == Tok::gt || op == Tok::gt_eq) {
        return emit_member_compare(type, op, lhs_local, rhs_local, out);
    }
    return bail(std::format("类型 '{}' 没有可用的 {} 成员函数", types_[type].name, op_name));
}

auto Emitter::emit_member_compare(std::uint32_t type, Tok op, std::uint32_t lhs_local,
                                  std::uint32_t rhs_local, ValueTy& out) -> bool {
    const auto& td = types_[type];
    for (const auto& f : td.fields) {
        if (f.kind != FieldKind::scalar) {
            return bail("无体运算符的内联比较只支持标量成员（嵌套用户类型待后续阶段）");
        }
    }
    // 相等：逐字段 `eq` 相与（短路成 if 链，保持栈平衡）。
    auto push_eq_cond = [&](std::size_t index) -> void {
        const auto& f = td.fields[index];
        cb_.local_get(lhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.local_get(rhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.op(scalar_eq_op(f.type));
    };
    auto push_lt_cond = [&](std::size_t index) -> void {
        const auto& f = td.fields[index];
        cb_.local_get(lhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.local_get(rhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.op(scalar_lt_op(f.type));
    };
    auto push_gt_cond = [&](std::size_t index) -> void {
        const auto& f = td.fields[index];
        cb_.local_get(lhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.local_get(rhs_local);
        cb_.load(scalar_load_op(f.is_bool, f.type, f.size), log2_of_width(f.size), f.offset);
        cb_.op(scalar_gt_op(f.type));
    };
    // 字典序 `<`：`f0<g0 || (f0==g0 && rest)`。用 std::function 允许自递归；
    // 注意 if 的条件必须先压栈，所以 `open_if` 放在条件之后。
    std::function<void(std::size_t)> emit_lt;
    emit_lt = [&](std::size_t index) {
        if (index >= td.fields.size()) {
            cb_.i32_const(0);
            return;
        }
        push_lt_cond(index);
        open_if(wasm::ValType::i32);
        cb_.i32_const(1);
        cb_.else_();
        push_eq_cond(index);
        open_if(wasm::ValType::i32);
        emit_lt(index + 1);
        cb_.else_();
        cb_.i32_const(0);
        close_block();
        close_block();
    };
    std::function<void(std::size_t)> emit_gt;
    emit_gt = [&](std::size_t index) {
        if (index >= td.fields.size()) {
            cb_.i32_const(0);
            return;
        }
        push_gt_cond(index);
        open_if(wasm::ValType::i32);
        cb_.i32_const(1);
        cb_.else_();
        push_eq_cond(index);
        open_if(wasm::ValType::i32);
        emit_gt(index + 1);
        cb_.else_();
        cb_.i32_const(0);
        close_block();
        close_block();
    };
    std::function<void(std::size_t)> emit_eq_all;
    emit_eq_all = [&](std::size_t index) {
        if (index >= td.fields.size()) {
            cb_.i32_const(1);
            return;
        }
        // `fN==gN && rest`：if 本身带值，条件为假直接 0。
        push_eq_cond(index);
        open_if(wasm::ValType::i32);
        emit_eq_all(index + 1);
        cb_.else_();
        cb_.i32_const(0);
        close_block();
    };

    switch (op) {
        case Tok::eq_eq: emit_eq_all(0); break;
        case Tok::bang_eq:
            emit_eq_all(0);
            cb_.op(wasm::Op::i32_eqz);
            break;
        case Tok::lt: emit_lt(0); break;
        case Tok::gt: emit_gt(0); break;
        case Tok::lt_eq:
            emit_gt(0);
            cb_.op(wasm::Op::i32_eqz);
            break;
        case Tok::gt_eq:
            emit_lt(0);
            cb_.op(wasm::Op::i32_eqz);
            break;
        default: return bail("该比较运算符不在子集内");
    }
    out = ValueTy{wasm::ValType::i32};
    out.is_bool = true;
    return true;
}

// ————————————————————————————————————————————————————————————————
// 模块级标量
// ————————————————————————————————————————————————————————————————

auto Emitter::find_global(std::string_view name) const -> const GlobalVar* {
    const auto it = global_by_name_.find(name);
    return it == global_by_name_.end() ? nullptr : &globals_[it->second];
}

auto Emitter::emit_zero_at(std::uint32_t type, std::uint32_t addr_local) -> bool {
    const auto size = types_[type].size;
    for (std::uint32_t off = 0; off < size; off += 4) {
        cb_.local_get(addr_local);
        cb_.i32_const(0);
        cb_.load(wasm::Op::i32_store, 2, off);
    }
    return true;
}

auto Emitter::ensure_optional_type(wasm::ValType elem) -> std::uint32_t {
    const auto found = optional_types_.find(elem);
    if (found != optional_types_.end()) return found->second;
    TypeDef td{};
    const char* nm = (elem == wasm::ValType::i64)   ? "__optional_i64"
                     : (elem == wasm::ValType::f64) ? "__optional_f64"
                                                    : "__optional_i32";
    synth_names_.push_back(nm);
    td.name = synth_names_.back();
    td.is_value = true;
    td.is_optional = true;
    td.opt_elem = elem;
    td.defined = true;
    const std::uint32_t esize = (elem == wasm::ValType::i64 || elem == wasm::ValType::f64) ? 8 : 4;
    const std::uint32_t ealign = esize;
    const std::uint32_t voff = (4 + ealign - 1) / ealign * ealign;
    FieldDef tag{};
    tag.name = std::string_view{"tag"};
    tag.kind = FieldKind::scalar;
    tag.type = wasm::ValType::i32;
    tag.size = 4;
    tag.offset = 0;
    FieldDef val{};
    val.name = std::string_view{"value"};
    val.kind = FieldKind::scalar;
    val.type = elem;
    val.size = esize;
    val.offset = voff;
    td.fields.push_back(tag);
    td.fields.push_back(val);
    td.align = (ealign > 4) ? ealign : 4;
    td.size = align_up_u32(voff + esize, td.align);
    const auto idx = static_cast<std::uint32_t>(types_.size());
    type_by_name_.emplace(td.name, idx);
    types_.push_back(std::move(td));
    optional_types_[elem] = idx;
    return idx;
}

auto Emitter::ensure_error_type() -> std::uint32_t {
    if (error_type_ != kNoSlot) return error_type_;
    TypeDef td{};
    synth_names_.push_back("__std_error");
    td.name = synth_names_.back();
    td.is_value = true;
    td.is_error = true;
    td.defined = true;
    FieldDef code{};
    code.name = std::string_view{"code"};
    code.kind = FieldKind::scalar;
    code.type = wasm::ValType::i64;
    code.size = 8;
    code.offset = 0;
    FieldDef cat{};
    cat.name = std::string_view{"category"};
    cat.kind = FieldKind::str;
    cat.type = wasm::ValType::i32;
    cat.size = 4;
    cat.offset = 8;
    FieldDef msg{};
    msg.name = std::string_view{"message"};
    msg.kind = FieldKind::str;
    msg.type = wasm::ValType::i32;
    msg.size = 4;
    msg.offset = 16;
    td.fields.push_back(code);
    td.fields.push_back(cat);
    td.fields.push_back(msg);
    td.align = 8;
    td.size = 24;
    const auto idx = static_cast<std::uint32_t>(types_.size());
    type_by_name_.emplace(td.name, idx);
    types_.push_back(std::move(td));
    error_type_ = idx;
    return idx;
}

auto Emitter::eval_const_int(std::int64_t& out) -> bool {
    bool neg = false;
    if (match(Tok::minus)) neg = true;
    if (kind() == Tok::int_lit) {
        std::int64_t v = 0;
        if (syntax::parse_int_literal(ts_.text_of(at()), v) != ErrCode::none) {
            return bail("常量表达式里的整数字面量无法解析");
        }
        (void)take();
        out = neg ? -v : v;
        return true;
    }
    if (kind() == Tok::l_paren) {
        (void)take();
        bool b = false;
        if (!eval_const_bool(b)) return false;
        if (!match(Tok::r_paren)) return bail("常量表达式括号未闭合");
        out = b ? 1 : 0;
        return true;
    }
    return bail("requires 常量表达式不在子集内");
}

auto Emitter::eval_const_bool(bool& out) -> bool {
    std::int64_t lhs = 0;
    if (!eval_const_int(lhs)) return false;
    const auto k = kind();
    if (k == Tok::lt || k == Tok::lt_eq || k == Tok::gt || k == Tok::gt_eq ||
        k == Tok::eq_eq || k == Tok::bang_eq) {
        (void)take();
        std::int64_t rhs = 0;
        if (!eval_const_int(rhs)) return false;
        switch (k) {
            case Tok::lt: out = lhs < rhs; break;
            case Tok::lt_eq: out = lhs <= rhs; break;
            case Tok::gt: out = lhs > rhs; break;
            case Tok::gt_eq: out = lhs >= rhs; break;
            case Tok::eq_eq: out = lhs == rhs; break;
            default: out = lhs != rhs; break;
        }
        return true;
    }
    out = (lhs != 0);
    return true;
}

auto Emitter::parse_namespace() -> bool {
    const auto name = ts_.text_of(at());
    (void)take();
    (void)match(Tok::colon);
    if (kind() != Tok::identifier || text() != "namespace") {
        return bail("namespace 声明形态不在子集内");
    }
    (void)take();
    if (!match(Tok::eq)) return bail("namespace 声明缺少 '='");
    if (!match(Tok::l_brace)) return bail("namespace 体缺少 '{'");
    const auto saved = ns_prefix_;
    ns_prefix_ = std::string{name} + "::";
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("namespace 体未闭合");
        if (!emit_toplevel_function()) return false;
    }
    if (!match(Tok::r_brace)) return bail("namespace 体未闭合");
    (void)match(Tok::semicolon);
    ns_prefix_ = saved;
    return true;
}

auto Emitter::parse_type_alias() -> bool {
    const auto name = ts_.text_of(at());
    (void)take();
    if (!match(Tok::colon)) return bail("类型别名缺少 ':'");
    if (!match(Tok::kw_type)) return bail("类型别名缺少 `type`");
    if (!match(Tok::eq_eq)) return bail("类型别名缺少 '=='");
    wasm::ValType w = wasm::ValType::empty;
    std::uint32_t u = kNoSlot;
    if (kind() == Tok::identifier) {
        const auto ti = type_index_of_name(text());
        if (ti != kNoSlot) {
            w = wasm::ValType::i32;
            u = ti;
        } else if (const auto bt = builtin_type(kind())) {
            w = *bt;
        } else {
            return bail("类型别名的目标不在子集内");
        }
        (void)take();
    } else if (const auto bt = builtin_type(kind())) {
        w = *bt;
        (void)take();
    } else if (at_std_string_type()) {
        if (!match_std_string_type()) return false;
        w = wasm::ValType::i32;
    } else {
        return bail("类型别名的目标不在子集内");
    }
    if (!match(Tok::semicolon)) return bail("类型别名缺少 ';'");
    alias_types_[std::string{name}] = {w, u};
    return true;
}

auto Emitter::parse_object_alias() -> bool {
    const auto name = ts_.text_of(at());
    (void)take();
    if (!match(Tok::colon)) return bail("对象别名缺少 ':'");
    const bool is_bool = (kind() == Tok::kw_bool);
    wasm::ValType type = wasm::ValType::empty;
    if (!parse_type(type)) return false;
    if (!match(Tok::eq_eq)) return bail("对象别名缺少 '=='");
    std::uint64_t bits = 0;
    if (kind() == Tok::int_lit) {
        std::int64_t v = 0;
        if (syntax::parse_int_literal(ts_.text_of(at()), v) != ErrCode::none) {
            return bail("对象别名初值无法解析");
        }
        (void)take();
        if (type == wasm::ValType::f64) {
            bits = std::bit_cast<std::uint64_t>(static_cast<double>(v));
        } else if (type == wasm::ValType::i32) {
            bits = static_cast<std::uint64_t>(v) & 0xFFFF'FFFFull;
        } else {
            bits = static_cast<std::uint64_t>(v);
        }
    } else if (kind() == Tok::float_lit) {
        double d = 0.0;
        if (syntax::parse_float_literal(ts_.text_of(at()), d) != ErrCode::none) {
            return bail("对象别名初值无法解析");
        }
        (void)take();
        if (type != wasm::ValType::f64) return bail("浮点初值只能给 f64 别名");
        bits = std::bit_cast<std::uint64_t>(d);
    } else if (kind() == Tok::kw_true || kind() == Tok::kw_false) {
        if (type != wasm::ValType::i32) return bail("bool 初值只能给 bool 别名");
        bits = (kind() == Tok::kw_true) ? 1ull : 0ull;
        (void)take();
    } else {
        return bail("对象别名初值必须是字面量");
    }
    if (!match(Tok::semicolon)) return bail("对象别名缺少 ';'");
    const auto index = builder_.add_global(wasm::Global{type, true, bits});
    globals_.push_back(GlobalVar{name, type, index, is_bool, true});
    global_by_name_.emplace(name, globals_.size() - 1);
    return true;
}

auto Emitter::parse_global_scalar() -> bool {
    const Token name_tok = at();
    const auto name = ts_.text_of(name_tok);
    (void)take();
    if (!match(Tok::colon)) return bail("全局声明缺少 ':'");
    const bool is_bool = (kind() == Tok::kw_bool);
    wasm::ValType type = wasm::ValType::empty;
    if (!parse_type(type)) return false;
    (void)match(Tok::apostrophe);  // 类型后缀 `'`（常量）语义忽略
    if (!match(Tok::eq)) return bail("全局标量必须有初值（`name: T = <字面量>;`）");
    std::uint64_t bits = 0;
    if (kind() == Tok::int_lit) {
        std::int64_t v = 0;
        if (syntax::parse_int_literal(ts_.text_of(at()), v) != ErrCode::none) {
            return bail("全局初值无法解析");
        }
        (void)take();
        if (type == wasm::ValType::f64) {
            bits = std::bit_cast<std::uint64_t>(static_cast<double>(v));
        } else if (type == wasm::ValType::i32) {
            bits = static_cast<std::uint64_t>(v) & 0xFFFF'FFFFull;
        } else {
            bits = static_cast<std::uint64_t>(v);
        }
    } else if (kind() == Tok::float_lit) {
        double d = 0.0;
        if (syntax::parse_float_literal(ts_.text_of(at()), d) != ErrCode::none) {
            return bail("全局初值无法解析");
        }
        (void)take();
        if (type != wasm::ValType::f64) return bail("浮点初值只能给 f64 全局");
        bits = std::bit_cast<std::uint64_t>(d);
    } else if (kind() == Tok::kw_true || kind() == Tok::kw_false) {
        if (type != wasm::ValType::i32) return bail("bool 初值只能给 bool/i32 全局");
        bits = (kind() == Tok::kw_true) ? 1ull : 0ull;
        (void)take();
    } else {
        return bail("全局标量初值必须是字面量（常量表达式待后续阶段）");
    }
    if (!match(Tok::semicolon)) return bail("全局声明缺少 ';'");
    const auto index = builder_.add_global(wasm::Global{type, true, bits});
    globals_.push_back(GlobalVar{name, type, index, is_bool});
    global_by_name_.emplace(name, globals_.size() - 1);
    return true;
}

// ————————————————————————————————————————————————————————————————
// 对象生命周期（析构）/ 聚合初始化 / 成员链赋值
// ————————————————————————————————————————————————————————————————

auto Emitter::type_needs_dtor(std::uint32_t type) const -> bool {
    if (type >= types_.size()) return false;
    if (types_[type].has_dtor) return true;
    for (const auto& f : types_[type].fields) {
        if (f.kind == FieldKind::user && type_needs_dtor(f.user_type)) return true;
    }
    return false;
}

void Emitter::emit_destroy_object(const ObjEntry& entry) {
    if (entry.is_lock) {
        // unique_lock 析构：解锁（§2.2 块结束时时刻确定）。
        const auto fn = host_index(HostFn::mutex_unlock);
        if (fn == kNoSlot) return;
        cb_.local_get(entry.addr_local);
        cb_.call(fn);
        return;
    }
    if (entry.vec.has_value()) {
        // 容器：按元素类型逐个析构（元素是用户类型且带 dtor 时）；live 守卫防重入。
        if (entry.live_local != kNoSlot) {
            cb_.local_get(entry.live_local);
            open_if(wasm::ValType::empty);
            emit_vec_destroy(entry.addr_local, *entry.vec);
            cb_.i32_const(0);
            cb_.local_set(entry.live_local);
            close_block();
        } else {
            emit_vec_destroy(entry.addr_local, *entry.vec);
        }
        return;
    }
    if (entry.type == kNoSlot || !type_needs_dtor(entry.type)) return;
    const auto& td = types_[entry.type];
    if (td.has_dtor) {
        if (td.dtor_slot == kNoSlot) {
            (void)bail("内部错误：析构函数槽缺失");
            return;
        }
        cb_.local_get(entry.live_local);
        open_if(wasm::ValType::empty);
        cb_.local_get(entry.addr_local);
        cb_.call(slots_[td.dtor_slot].funcidx);
        cb_.i32_const(0);
        cb_.local_set(entry.live_local);
        close_block();
        return;
    }
    // 自身没有析构：成员逆序，递归析构内嵌值类型字段（父的 live 守卫已经保证构造成功）。
    for (auto it = td.fields.rbegin(); it != td.fields.rend(); ++it) {
        if (it->kind != FieldKind::user || !type_needs_dtor(it->user_type)) continue;
        const auto child = alloc_local(wasm::ValType::i32);
        cb_.local_get(entry.addr_local);
        cb_.i32_const(static_cast<std::int32_t>(it->offset));
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(child);
        emit_destroy_object(ObjEntry{child, entry.live_local, it->user_type});
    }
}

void Emitter::note_temp_object(std::uint32_t type, std::uint32_t addr_local) {
    if (type == kNoSlot || !type_needs_dtor(type)) return;
    const auto live = alloc_local(wasm::ValType::i32);
    cb_.i32_const(1);
    cb_.local_set(live);
    stmt_temps_.push_back(ObjEntry{addr_local, live, type});
}

void Emitter::flush_stmt_temps(std::size_t mark) {
    if (mark > stmt_temps_.size()) return;
    while (stmt_temps_.size() > mark) {
        emit_destroy_object(stmt_temps_.back());
        stmt_temps_.pop_back();
    }
}

void Emitter::destroy_all_scopes() {
    for (auto s = obj_scopes_.rbegin(); s != obj_scopes_.rend(); ++s) {
        for (auto it = s->rbegin(); it != s->rend(); ++it) emit_destroy_object(*it);
    }
}

void Emitter::take_stmt_temp(std::uint32_t addr_local) {
    for (auto it = stmt_temps_.begin(); it != stmt_temps_.end(); ++it) {
        if (it->addr_local == addr_local) {
            stmt_temps_.erase(it);
            return;
        }
    }
}

auto Emitter::emit_brace_init(std::uint32_t type, ValueTy& out) -> bool {
    const auto& td = types_[type];
    if (!match(Tok::l_brace)) return bail("聚合初始化缺少 '{'");
    const auto addr = alloc_object_slot(type);
    emit_zero_init(type, addr);
    if (!emit_member_defaults(type, addr)) return false;
    // 有无参构造 `(out this)` 时先调用它，再覆盖显式指定的成员（与 lower 的
    // brace-init 顺序一致：零初始化 → 成员默认值 → 构造函数 → 指定成员）。
    const MethodDef* ctor0 = nullptr;
    for (const auto& m : td.methods) {
        if (m.name == "operator=" && m.this_mode == ThisMode::out && !m.no_body &&
            m.params.size() == 1) {
            ctor0 = &m;
            break;
        }
    }
    if (ctor0 != nullptr) {
        cb_.local_get(addr);
        cb_.call(slots_[ctor0->slot].funcidx);
    }
    while (!failed() && kind() != Tok::r_brace) {
        if (kind() != Tok::dot) return bail("聚合初始化只支持 `.field = <expr>` 形态");
        (void)take();
        if (kind() != Tok::identifier) return bail("聚合初始化里的成员名必须是标识符");
        const auto member = text();
        (void)take();
        const FieldDef* field = nullptr;
        for (const auto& f : td.fields) {
            if (f.name == member) {
                field = &f;
                break;
            }
        }
        if (field == nullptr) return bail("聚合初始化里的成员名不存在");
        if (field->kind == FieldKind::user) {
            return bail("聚合初始化里的用户类型成员待后续阶段");
        }
        if (!match(Tok::eq)) return bail("聚合初始化成员缺少 '='");
        ValueTy value{};
        if (!emit_expr(value, field->type)) return false;
        if (value.user_type != kNoSlot) return bail("成员初值类型不匹配");
        if (!coerce(value, field->type)) return false;
        const auto slot = alloc_local(field->type);
        cb_.local_set(slot);
        cb_.local_get(addr);
        cb_.local_get(slot);
        cb_.load(scalar_store_op(field->is_bool, field->type, field->size),
                 log2_of_width(field->size), field->offset);
        if (!match(Tok::comma)) break;
    }
    if (!match(Tok::r_brace)) return bail("聚合初始化缺少 '}'");
    cb_.local_get(addr);
    out = ValueTy{wasm::ValType::i32};
    out.user_type = type;
    out.fresh = true;
    out.temp_addr = addr;
    note_temp_object(type, addr);
    return true;
}

auto Emitter::emit_member_assign() -> bool {
    const Token name_tok = at();
    const auto name = ts_.text_of(name_tok);
    const Binding* binding = lookup_local(name);
    if (binding != nullptr && !binding->host_class.empty()) {
        // 宿主字段赋值：`p.x = v` → `cls.x.set`。
        const auto target = *binding;
        (void)take();  // 名字
        if (!match(Tok::dot) && !match(Tok::arrow)) {
            return bail("宿主字段赋值缺少 '.'");
        }
        if (kind() != Tok::identifier) return bail("宿主字段名必须是标识符");
        const std::string base = target.host_class + "." + std::string{text()};
        (void)take();
        if (!match(Tok::eq)) return bail("宿主字段赋值缺少 '='");
        const auto it = host_sym_funcidx_.find(base + ".set");
        if (it == host_sym_funcidx_.end()) return bail("宿主字段没有 setter（交给 AST）");
        const auto* hs = [&]() -> const Options::HostSym* {
            for (const auto& s2 : opt_.host_syms) {
                if (s2.module + "::" + s2.name == base + ".set") return &s2;
            }
            return nullptr;
        }();
        if (hs == nullptr || hs->params.size() < 2) return bail("宿主字段 setter 签名缺失");
        ValueTy v{};
        if (!emit_expr(v, hs->params[1])) return false;
        if (!coerce(v, hs->params[1])) return false;
        const auto vl = alloc_local(hs->params[1]);
        cb_.local_set(vl);
        cb_.local_get(target.index);
        cb_.local_get(vl);
        cb_.call(it->second);
        return expect_semicolon();
    }
    if (binding == nullptr || binding->user_type == kNoSlot) {
        return bail("成员赋值的接收者必须是已声明的用户类型局部");
    }
    if (binding->readonly_object) return bail("不能给只读（in/copy）用户类型形参的成员赋值");
    const Binding target = *binding;
    (void)take();  // 名字
    if (!match(Tok::dot) && !match(Tok::arrow)) {
        return bail("成员赋值缺少 '.' 或 '->'");
    }
    if (kind() != Tok::identifier) return bail("成员名必须是标识符");
    const auto member = text();
    (void)take();
    const auto& td = types_[target.user_type];
    const FieldDef* field = nullptr;
    for (const auto& f : td.fields) {
        if (f.name == member) {
            field = &f;
            break;
        }
    }
    if (field == nullptr) return bail(std::format("类型 '{}' 没有成员 '{}'", td.name, member));
    if (field->kind == FieldKind::user) return bail("用户类型成员的链式赋值待后续阶段");
    if (field->is_bool) return bail("bool 成员的链式赋值不在子集内");
    const Token op_tok = take();
    const auto addr = alloc_local(wasm::ValType::i32);
    cb_.local_get(target.index);
    cb_.local_set(addr);
    if (op_tok.kind == Tok::eq) {
        ValueTy value{};
        if (!emit_expr(value, field->type)) return false;
        if (value.user_type != kNoSlot) return bail("用户类型值不能赋给标量成员");
        if ((field->kind == FieldKind::str) != value.is_str) {
            return bail("字符串成员与数值成员之间的赋值不在子集内");
        }
        if (!coerce(value, field->type)) return false;
        const auto slot = alloc_local(field->type);
        cb_.local_set(slot);
        cb_.local_get(addr);
        cb_.local_get(slot);
        cb_.load(scalar_store_op(field->is_bool, field->type, field->size),
                 log2_of_width(field->size), field->offset);
        return expect_semicolon();
    }
    wasm::Op scalar_op = wasm::Op::i32_add;
    switch (op_tok.kind) {
        case Tok::plus_eq:
            scalar_op = (field->type == wasm::ValType::f64) ? wasm::Op::f64_add
                        : (field->type == wasm::ValType::i64) ? wasm::Op::i64_add
                                                              : wasm::Op::i32_add;
            break;
        case Tok::minus_eq:
            scalar_op = (field->type == wasm::ValType::f64) ? wasm::Op::f64_sub
                        : (field->type == wasm::ValType::i64) ? wasm::Op::i64_sub
                                                              : wasm::Op::i32_sub;
            break;
        case Tok::star_eq:
            scalar_op = (field->type == wasm::ValType::f64) ? wasm::Op::f64_mul
                        : (field->type == wasm::ValType::i64) ? wasm::Op::i64_mul
                                                              : wasm::Op::i32_mul;
            break;
        case Tok::slash_eq:
            scalar_op = (field->type == wasm::ValType::f64) ? wasm::Op::f64_div
                        : (field->type == wasm::ValType::i64) ? wasm::Op::i64_div_s
                                                              : wasm::Op::i32_div_s;
            break;
        case Tok::percent_eq:
            scalar_op = (field->type == wasm::ValType::i64) ? wasm::Op::i64_rem_s
                                                            : wasm::Op::i32_rem_s;
            break;
        default: return bail("该成员复合赋值运算符不在子集内");
    }
    ValueTy rhs{};
    if (!emit_expr(rhs, field->type)) return false;
    if (rhs.user_type != kNoSlot) return bail("用户类型值不能参与标量复合赋值");
    if (!coerce(rhs, field->type)) return false;
    const auto slot = alloc_local(field->type);
    cb_.local_set(slot);
    cb_.local_get(addr);
    cb_.local_get(addr);
    cb_.load(scalar_load_op(field->is_bool, field->type, field->size),
             log2_of_width(field->size), field->offset);
    cb_.local_get(slot);
    cb_.op(scalar_op);
    cb_.load(scalar_store_op(field->is_bool, field->type, field->size),
             log2_of_width(field->size), field->offset);
    return expect_semicolon();
}

void Emitter::note_pending_global(std::string_view name, wasm::ValType value_type, SourcePos at,
                                  bool is_write) {
    cb_.op(is_write ? wasm::Op::global_set : wasm::Op::global_get);
    const auto pos = cb_.placeholder_u32();
    cur_pending_globals_.push_back(PendingGlobalPatch{pos, name, value_type, at, is_write});
}

// ————————————————————————————————————————————————————————————————
// 字符串常量池 / 宿主打印通道
// ————————————————————————————————————————————————————————————————

auto Emitter::intern_string(std::string_view s) -> std::uint32_t {
    if (const auto it = string_offsets_.find(std::string{s}); it != string_offsets_.end()) {
        return it->second;
    }
    const auto offset = static_cast<std::uint32_t>(kDataBase + string_blob_.size());
    const auto len = static_cast<std::uint32_t>(s.size());
    // abi 的字符串约定：`[u32 长度（小端）][UTF-8 字节][0]`，导入只收头偏移。
    string_blob_.push_back(static_cast<char>(len & 0xFFu));
    string_blob_.push_back(static_cast<char>((len >> 8) & 0xFFu));
    string_blob_.push_back(static_cast<char>((len >> 16) & 0xFFu));
    string_blob_.push_back(static_cast<char>((len >> 24) & 0xFFu));
    string_blob_.append(s);
    string_blob_.push_back('\0');
    string_offsets_.emplace(std::string{s}, offset);
    return offset;
}

void Emitter::emit_print_str(std::string_view s) {
    const auto index = host_index(HostFn::print_str);
    if (index == kNoSlot) {
        (void)bail("宿主导入 print_str 未登记（driver 未传 abi 表）");
        return;
    }
    cb_.i32_const(static_cast<std::int32_t>(intern_string(s)));
    cb_.call(index);
}

auto Emitter::host_index(HostFn fn) const noexcept -> std::uint32_t {
    const auto i = static_cast<std::size_t>(fn);
    return i < host_idx_.size() ? host_idx_[i] : kNoSlot;
}

auto Emitter::prescan_host() -> bool {
    // 特征扫描：决定哪些宿主函数需要导入。导入必须一次登记齐（wasm 导入排在本地函数
    // 之前，晚登记会让 funcidx 整体错位），所以先扫全 token，再按需登记。
    std::array<bool, static_cast<std::size_t>(HostFn::count)> need{};
    bool has_print = false;
    bool has_string = false;
    bool has_container = false;
    bool has_file = false;
    bool has_mutex = false;
    bool has_make_unique = false;
    for (std::size_t i = 0; i < toks().size(); ++i) {
        const auto& tok = toks()[i];
        if (tok.kind == Tok::string_lit) has_string = true;
        if (tok.kind != Tok::identifier) continue;
        const auto text = ts_.text_of(tok);
        const auto next = (i + 1 < toks().size()) ? toks()[i + 1].kind : Tok::eof;
        if (((text == "throw" || text == "rethrow" || text == "catch") && next == Tok::l_paren) ||
            (text == "try" && next == Tok::l_brace)) {
            saw_exceptions_ = true;
        }
        // 宿主模块导入：`import cpp.<mod>;`（§9.2 Facade）。
        if (tok.kind == Tok::kw_import && i + 3 < toks().size() &&
            ts_.text_of(toks()[i + 1]) == "cpp" && toks()[i + 2].kind == Tok::dot &&
            toks()[i + 3].kind == Tok::identifier) {
            host_modules_used_.push_back(std::string{ts_.text_of(toks()[i + 3])});
        }
        if (text == "std" && next == Tok::colon_colon && i + 2 < toks().size() &&
            toks()[i + 2].kind == Tok::identifier) {
            const auto name = ts_.text_of(toks()[i + 2]);
            if (name == "println" || name == "print") has_print = true;
            if (name == "vector" || name == "map" || name == "set" || name == "pair" ||
                name == "expected" || name == "unexpected") {
                has_container = true;
            }
            if (name == "fs") has_file = true;
            if (name == "mutex" || name == "unique_lock") has_mutex = true;
            if (name == "make_unique") has_make_unique = true;
        }
    }
    const auto set = [&](HostFn fn) { need[static_cast<std::size_t>(fn)] = true; };
    if (has_print || has_string) {
        set(HostFn::print_str);
        set(HostFn::print_i32);
        set(HostFn::print_i64);
        set(HostFn::print_f64);
        set(HostFn::print_bool);
        set(HostFn::print_nl);
        set(HostFn::out_begin);
        set(HostFn::out_end);
    }
    if (has_string) {
        set(HostFn::str_size);
        set(HostFn::str_concat);
        set(HostFn::str_eq);
        set(HostFn::str_from_i64);
        set(HostFn::str_to_i64);
        set(HostFn::str_from_f64);
        set(HostFn::str_upper);
        set(HostFn::str_lower);
        set(HostFn::str_trim);
        set(HostFn::str_contains);
        set(HostFn::str_starts_with);
        set(HostFn::str_ends_with);
        set(HostFn::str_replace);
        set(HostFn::str_repeat);
        set(HostFn::str_substr);
        set(HostFn::str_find);
        set(HostFn::str_split_ws);
        set(HostFn::str_cmp);
        set(HostFn::str_from_i64_hex);
        set(HostFn::str_from_f64_prec);
        set(HostFn::str_pad);
        set(HostFn::str_pad_fill);
    }
    if (has_container) {
        set(HostFn::alloc);
        set(HostFn::mem_copy);
        set(HostFn::vector_clone);
        set(HostFn::vector_grow);
        set(HostFn::map_new);
        set(HostFn::map_size);
        set(HostFn::map_contains);
        set(HostFn::map_get);
        set(HostFn::map_set);
        set(HostFn::map_add);
        set(HostFn::map_key_at);
        set(HostFn::map_val_at);
        set(HostFn::map_clone);
        set(HostFn::set_clone);
        set(HostFn::set_new);
        set(HostFn::set_insert);
        set(HostFn::set_contains);
        set(HostFn::set_size);
        set(HostFn::set_value_at);
    }
    if (has_file) {
        set(HostFn::file_open);
        set(HostFn::file_write);
        set(HostFn::file_close);
        set(HostFn::file_is_open);
        set(HostFn::file_read_all);
        set(HostFn::alloc);
        set(HostFn::mem_copy);
    }
    if (has_mutex) {
        set(HostFn::mutex_new);
        set(HostFn::mutex_lock);
        set(HostFn::mutex_unlock);
    }
    if (saw_exceptions_ || has_make_unique) set(HostFn::alloc_runtime);
    // 宿主模块符号：按 schema 一次性登记导入（wasm 导入排在本地函数之前）。
    for (const auto& mod : host_modules_used_) {
        for (const auto& hs : opt_.host_syms) {
            if (hs.module != mod) continue;
            wasm::FuncType ft{};
            for (const auto v : hs.params) ft.params.push_back(v);
            for (const auto v : hs.results) ft.results.push_back(v);
            const auto idx = builder_.import_func("cpp." + mod, hs.link_name, ft);
            host_sym_funcidx_[mod + "::" + hs.name] = idx;
        }
    }
    // 表必须由 driver 填满（名字/签名只有 abi 一份来源）。
    for (std::size_t k = 0; k < host_idx_.size(); ++k) {
        if (need[k] && opt_.host[k].name.empty()) {
            return bail("宿主导入表缺项（driver 未传 abi 表）");
        }
    }
    if (funcs_declared_) {
        return bail("内部错误：宿主导入在本地函数声明之后才登记（funcidx 会错位）");
    }
    host_idx_.fill(kNoSlot);
    for (std::size_t k = 0; k < host_idx_.size(); ++k) {
        if (!need[k]) continue;
        host_idx_[k] = builder_.import_func(opt_.host[k].module, opt_.host[k].name,
                                            opt_.host[k].type);
    }
    return true;
}

auto Emitter::module_of(std::string_view name) const -> std::uint32_t {
    if (opt_.modules == nullptr) return kNoSlot;
    for (std::size_t i = 0; i < opt_.modules->size(); ++i) {
        if ((*opt_.modules)[i].name == name) return static_cast<std::uint32_t>(i);
    }
    return kNoSlot;
}

auto Emitter::prescan_modules() -> bool {
    if (opt_.modules == nullptr || opt_.modules->empty()) return true;
    if (funcs_declared_) {
        // 与宿主导入同一条硬约束：导入永远排在本地函数之前，晚登记会让已发出的 `call`
        // 立即数整体错位。内部顺序错了就宁可回退，也不发一个错位的模块。
        return bail("内部错误：脚本模块导入在本地函数声明之后才登记（funcidx 会错位）");
    }
    module_funcidx_.assign(opt_.modules->size(), {});
    for (std::size_t mi = 0; mi < opt_.modules->size(); ++mi) {
        const auto& m = (*opt_.modules)[mi];
        auto& funcs = module_funcidx_[mi];
        funcs.reserve(m.exports.size());
        for (const auto& e : m.exports) {
            funcs.push_back(builder_.import_func(m.name, e.name, e.type));
        }
    }
    return true;
}

auto Emitter::emit_module_call(std::uint32_t module_index, std::uint32_t export_index,
                               const Token& callee_tok, ValueTy& out) -> bool {
    const auto& mod = (*opt_.modules)[module_index];
    const auto& sym = mod.exports[export_index];
    const auto& ft = sym.type;
    if (ft.results.size() > 1) {
        // 直发子集本来就不产出多返回值；跨模块这条通道先明确拒绝，免得静默截断。
        return fail_with(ErrCode::low_unsupported, callee_tok,
                         std::format("跨模块调用不支持多返回值（'{}::{}' 有 {} 个结果）",
                                     mod.name, sym.name, ft.results.size()));
    }
    if (module_index >= module_funcidx_.size() ||
        export_index >= module_funcidx_[module_index].size()) {
        return fail_with(ErrCode::low_unsupported, callee_tok,
                         "内部错误：脚本模块导入未登记（预扫描漏了导出）");
    }
    if (!match(Tok::l_paren)) return bail("调用缺少 '('");
    for (std::size_t p = 0; p < ft.params.size(); ++p) {
        if (p > 0 && !match(Tok::comma)) {
            return fail_with(ErrCode::sema_arity_mismatch, callee_tok,
                             std::format("调用 '{}::{}' 需要 {} 个实参，实际 {}",
                                         mod.name, sym.name, ft.params.size(), p));
        }
        ValueTy arg{};
        if (!emit_expr(arg, ft.params[p])) return false;
        if (arg.is_str) {
            // 字符串句柄是"本实例线性内存里的偏移"：跨模块实例没有意义，必须当场拒绝。
            return fail_with(ErrCode::sema_type_mismatch, callee_tok,
                             std::format("字符串不能跨模块传递（'{}::{}' 的第 {} 个"
                                         "实参；模块各有独立线性内存）",
                                         mod.name, sym.name, p + 1));
        }
        const auto want = ft.params[p];
        const bool convertible = arg.type == want ||
                                 (arg.type == wasm::ValType::i32 &&
                                  (want == wasm::ValType::i64 || want == wasm::ValType::f64)) ||
                                 (arg.type == wasm::ValType::i64 && want == wasm::ValType::f64);
        if (!convertible) {
            return fail_with(ErrCode::sema_type_mismatch, callee_tok,
                             std::format("调用 '{}::{}' 的第 {} 个实参应为 {}，实际 {}",
                                         mod.name, sym.name, p + 1, wasm::valtype_name(want),
                                         wasm::valtype_name(arg.type)));
        }
        if (!coerce(arg, want)) return false;
    }
    if (!match(Tok::r_paren)) {
        if (kind() == Tok::comma) {
            return fail_with(ErrCode::sema_arity_mismatch, callee_tok,
                             std::format("调用 '{}::{}' 需要 {} 个实参，实际更多",
                                         mod.name, sym.name, ft.params.size()));
        }
        return bail("调用缺少 ')'");
    }
    cb_.call(module_funcidx_[module_index][export_index]);
    out = ValueTy{};
    if (!ft.results.empty()) out.type = ft.results[0];
    return true;
}

auto Emitter::decode_string_token(const Token& t, std::string& out) -> bool {    auto text = ts_.text_of(t);
    if ((t.flags & syntax::kTokIsRawCpp) != 0) {
        return bail("C++ 原始字符串 R\"delim(...)\" 不在子集内");
    }
    if (text.size() >= 2 && text.front() == '"' && text.back() == '"') {
        text = text.substr(1, text.size() - 2);
    }
    const bool raw = (t.flags & syntax::kTokIsRawString) != 0;
    if (syntax::unescape_string(text, out, raw) != ErrCode::none) {
        return bail("字符串转义非法（AST 路径会给 E_LEX_*，这里整体回退）");
    }
    return true;
}

auto Emitter::contains_interp(std::string_view text) -> bool {
    // 与 `parser::make_string_node` 同构：`(` 配平到 `)` 且紧跟 `$` 才算插值；
    // 只有普通括号（`(a)`）按字面量处理。
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (text[i] != '(') continue;
        int depth = 0;
        std::size_t j = i;
        for (; j < text.size(); ++j) {
            if (text[j] == '(') {
                ++depth;
            } else if (text[j] == ')') {
                --depth;
                if (depth == 0) break;
            }
        }
        if (j >= text.size() || j + 1 >= text.size() || text[j + 1] != '$') continue;
        return true;
    }
    return false;
}

auto Emitter::top_level_format_spec(std::string_view text) -> std::string_view {
    // 与 `parser::split_format_spec` 同构：顶层（不在括号/方括号/尖括号里、不是 `::`）
    // 的第一个 `:` 之后就是说明符。`->` 的 `>` 不参与配平。
    int depth = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '-' && i + 1 < text.size() && text[i + 1] == '>') {
            ++i;
            continue;
        }
        if (c == '(' || c == '[' || c == '<') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '>') {
            --depth;
        } else if (c == ':' && depth == 0) {
            const bool prev_colon = i > 0 && text[i - 1] == ':';
            const bool next_colon = i + 1 < text.size() && text[i + 1] == ':';
            if (!prev_colon && !next_colon) return text.substr(i);
        }
    }
    return {};
}

auto Emitter::emit_interp_expr(std::string_view text, const Token& at_tok, ValueTy& out) -> bool {
    if (const auto spec = top_level_format_spec(text); !spec.empty()) {
        // 插值格式说明符：`(x:.1f)$` / `(n:5d)$` 等（与 println 的 `{:.1f}` 同构）。
        const auto colon = text.find(':');
        if (colon == std::string_view::npos) return bail("插值格式说明符缺少 ':'");
        const auto expr_text = text.substr(0, colon);
        std::string_view s = spec;
        if (!s.empty() && s[0] == ':') s.remove_prefix(1);
        std::size_t k = 0;
        int align = 1;
        if (k < s.size() && (s[k] == '<' || s[k] == '>' || s[k] == '^')) {
            align = (s[k] == '<') ? 0 : (s[k] == '^') ? 2 : 1;
            ++k;
        }
        std::uint32_t width = 0;
        while (k < s.size() && s[k] >= '0' && s[k] <= '9') {
            width = width * 10 + static_cast<std::uint32_t>(s[k] - '0');
            ++k;
        }
        std::uint32_t prec = 0;
        if (k < s.size() && s[k] == '.') {
            ++k;
            while (k < s.size() && s[k] >= '0' && s[k] <= '9') {
                prec = prec * 10 + static_cast<std::uint32_t>(s[k] - '0');
                ++k;
            }
        }
        char kind_ch = 0;
        if (k < s.size()) {
            kind_ch = s[k];
            ++k;
        }
        if (k != s.size()) {
            return bail_at(pos_of(at_tok), ts_.text_of(at_tok),
                           std::format("插值格式说明符 '{}' 不在子集内（交给 AST 路径）", spec));
        }
        ValueTy value{};
        if (!emit_interp_expr(expr_text, at_tok, value)) return false;
        if (value.type == wasm::ValType::empty) return bail("插值表达式没有值（void 不能插值）");
        // 说明符与值类型必须匹配（否则交给 AST 报 low_unsupported）。
        if (value.type == wasm::ValType::f64 && kind_ch != 0 && kind_ch != 'f') {
            return bail_at(pos_of(at_tok), ts_.text_of(at_tok),
                           std::format("插值格式说明符 '{}' 与 f64 不匹配（交给 AST）", spec));
        }
        if (value.type != wasm::ValType::f64 && kind_ch == 'f') {
            return bail_at(pos_of(at_tok), ts_.text_of(at_tok),
                           std::format("插值格式说明符 '{}' 与整数不匹配（交给 AST）", spec));
        }
        if (!emit_print_spec(value, kind_ch, width, align, prec)) return false;
        out = value;
        out.printed = true;  // 已按格式说明符打印，外层不再重复
        return true;
    }
    // 片段在**独立子 token 流**上解析：这就是"单遍"的边界——不建 AST，只换游标。
    auto sub_src = std::make_shared<SourceFile>(std::string{text}, "<interp>");
    auto sub = syntax::tokenize(sub_src);
    if (!sub.diagnostics.empty()) {
        return bail_at(pos_of(at_tok), ts_.text_of(at_tok),
                       std::format("插值片段 '{}' 有词法错误（AST 路径会报同样的 E_LEX_*）",
                                   text));
    }
    auto saved_stream = std::move(ts_);
    const auto saved_cur = cur_;
    ts_ = std::move(sub);
    cur_ = 0;
    // 主流暂存：片段里的泛型实例化需要回到主流的 token 空间回放 body。
    main_ts_ = &saved_stream;
    main_cur_ = saved_cur;
    ValueTy value{};
    bool ok = emit_expr(value, wasm::ValType::empty);
    if (ok && !at_end()) {
        ok = bail("插值片段必须是单个表达式（还有多余记号）");
    }
    main_ts_ = nullptr;
    ts_ = std::move(saved_stream);
    cur_ = saved_cur;
    if (!ok) {
        // 失败原因来自子流（位置是 `<interp>` 的偏移）：改回外层字符串记号，
        // 否则 `--dump-pipeline` / 强制直发诊断会指向一个不存在的文件。
        if (outcome_ == Outcome::out_of_subset) {
            const auto pos = pos_of(at_tok);
            reason_ = std::format("{}:{} @ 插值片段 '{}': {}", pos.line, pos.col, text, reason_);
            fallback_pos_ = pos;
        }
        return false;
    }
    out = value;
    return true;
}

auto Emitter::emit_interp_segments(std::string_view text, const Token& tok) -> bool {
    std::size_t chunk_start = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        if (text[i] != '(') {
            ++i;
            continue;
        }
        int depth = 0;
        std::size_t j = i;
        for (; j < text.size(); ++j) {
            if (text[j] == '(') {
                ++depth;
            } else if (text[j] == ')') {
                --depth;
                if (depth == 0) break;
            }
        }
        if (j >= text.size() || j + 1 >= text.size() || text[j + 1] != '$') {
            ++i;
            continue;
        }
        if (i > chunk_start) emit_print_str(text.substr(chunk_start, i - chunk_start));
        ValueTy value{};
        if (!emit_interp_expr(text.substr(i + 1, j - i - 1), tok, value)) return false;
        if (value.type == wasm::ValType::empty) {
            return bail("插值表达式没有值（void 不能插值）");
        }
        if (!value.printed && !emit_print_value(value)) return false;
        i = j + 2;
        chunk_start = i;
    }
    if (chunk_start < text.size()) emit_print_str(text.substr(chunk_start));
    return true;
}

auto Emitter::emit_fmt_segments(std::string_view fmt) -> bool {
    // 与 `lower` 的 println 分支逐条一致：`{}` 占位、`{{`/`}}` 转义、多余的实参照常输出。
    // 实参与字面块**按源序**交错求值（流式：每遇到占位符才去读下一个实参）。
    bool have_arg = (kind() == Tok::comma);
    std::size_t chunk_start = 0;
    for (std::size_t i = 0; i + 1 < fmt.size();) {
        if (fmt[i] == '{' && fmt[i + 1] == ':') {
            // 格式说明符：`{:x}` / `{:.2f}` / `{:5d}` / `{:<5d}`（与 lower 的 pad_spec 同构）。
            const auto close = fmt.find('}', i + 2);
            if (close == std::string_view::npos) {
                return bail("println 的格式说明符缺少 '}'");
            }
            const auto spec = fmt.substr(i + 2, close - i - 2);
            if (i > chunk_start) emit_print_str(fmt.substr(chunk_start, i - chunk_start));
            std::size_t k = 0;
            int align = 1;  // 0=左 1=右 2=居中（str_pad 的约定）
            if (k < spec.size() && (spec[k] == '<' || spec[k] == '>' || spec[k] == '^')) {
                align = spec[k] == '<' ? 0 : (spec[k] == '^' ? 2 : 1);
                ++k;
            }
            std::uint32_t width = 0;
            while (k < spec.size() && spec[k] >= '0' && spec[k] <= '9') {
                width = width * 10 + static_cast<std::uint32_t>(spec[k] - '0');
                ++k;
            }
            int prec = -1;
            if (k < spec.size() && spec[k] == '.') {
                ++k;
                int v = 0;
                while (k < spec.size() && spec[k] >= '0' && spec[k] <= '9') {
                    v = v * 10 + (spec[k] - '0');
                    ++k;
                }
                prec = v;
            }
            const char kind_ch = (k < spec.size()) ? spec[k] : '\0';
            if (kind_ch != '\0' && kind_ch != 'd' && kind_ch != 'x' && kind_ch != 'X' &&
                kind_ch != 'f') {
                return bail(std::format("println 的格式类型 '{}' 不在子集内", kind_ch));
            }
            if (have_arg) {
                (void)take();  // ','
                ValueTy value{};
                if (!emit_expr(value, wasm::ValType::empty)) return false;
                if (value.type == wasm::ValType::empty) return bail("打印实参是 void 表达式");
                if (!emit_print_spec(value, kind_ch, width, align, prec)) return false;
                have_arg = (kind() == Tok::comma);
            }
            i = close + 1;
            chunk_start = i;
            continue;
        }
        const bool placeholder = fmt[i] == '{' && fmt[i + 1] == '}';
        const bool escape_open = fmt[i] == '{' && fmt[i + 1] == '{';
        const bool escape_close = fmt[i] == '}' && fmt[i + 1] == '}';
        if (!placeholder && !escape_open && !escape_close) {
            ++i;
            continue;
        }
        if (i > chunk_start) emit_print_str(fmt.substr(chunk_start, i - chunk_start));
        if (placeholder) {
            // 实参不足：AST 路径对缺参的占位符**什么也不打印**，这里照抄。
            if (have_arg) {
                (void)take();  // ','
                if (!emit_next_arg()) return false;
                have_arg = (kind() == Tok::comma);
            }
        } else {
            emit_print_str(escape_open ? "{" : "}");
        }
        i += 2;
        chunk_start = i;
    }
    if (chunk_start < fmt.size()) emit_print_str(fmt.substr(chunk_start));
    // 多余的实参：lower 在格式串扫描完之后照常逐个输出。
    while (have_arg) {
        (void)take();  // ','
        if (!emit_next_arg()) return false;
        have_arg = (kind() == Tok::comma);
    }
    return !failed();
}

auto Emitter::emit_next_arg() -> bool {
    ValueTy value{};
    if (!emit_expr(value, wasm::ValType::empty)) return false;
    if (value.type == wasm::ValType::empty) return bail("打印实参是 void 表达式");
    return emit_print_value(value);
}

auto Emitter::emit_print_value(const ValueTy& value) -> bool {
    if (value.user_type != kNoSlot && types_[value.user_type].is_error) {
        // `std::error` 直接打印 message（v0.22 观感不变）。
        const auto fn = host_index(HostFn::print_str);
        if (fn == kNoSlot) return bail("宿主导入 print_str 未登记");
        cb_.load(wasm::Op::i32_load, 2, 16);
        cb_.call(fn);
        return true;
    }
    if (value.is_enum && value.enum_type != kNoSlot) {
        // 枚举值打印成员名：`if (v == 0) "red" else if (v == 1) "green" ...`
        const auto& members = types_[value.enum_type].enum_members;
        if (members.empty()) return bail("枚举类型没有成员");
        const auto slot = alloc_local(wasm::ValType::i32);
        cb_.local_set(slot);
        // 嵌套 else-if 链：if (v==0) "red" else if (v==1) "green" ... else "?"
        std::size_t depth = 0;
        for (const auto& [nm, ev] : members) {
            if (depth > 0) cb_.else_();
            cb_.local_get(slot);
            cb_.i32_const(static_cast<std::int32_t>(ev));
            cb_.op(wasm::Op::i32_eq);
            open_if(wasm::ValType::empty);
            ++depth;
            emit_print_str(nm);
        }
        cb_.else_();
        emit_print_str("?");
        for (; depth > 0; --depth) close_block();
        return true;
    }
    HostFn fn = HostFn::print_i32;
    if (value.is_str) {
        fn = HostFn::print_str;
    } else if (value.type == wasm::ValType::f64) {
        fn = HostFn::print_f64;
    } else if (value.type == wasm::ValType::i64) {
        fn = HostFn::print_i64;
    } else if (value.type == wasm::ValType::i32 && value.is_bool) {
        fn = HostFn::print_bool;
    } else if (value.type == wasm::ValType::i32) {
        fn = HostFn::print_i32;
    } else {
        return bail("打印实参的类型不在子集内（只支持字符串/整数/浮点/布尔）");
    }
    const auto index = host_index(fn);
    if (index == kNoSlot) return bail("宿主导入未登记（driver 未传 abi 表）");
    cb_.call(index);
    return true;
}

auto Emitter::emit_print_spec(const ValueTy& value, char kind, std::uint32_t width, int align,
                              int prec) -> bool {
    const auto print_str_fn = host_index(HostFn::print_str);
    const auto pad_fn = host_index(HostFn::str_pad);
    if (print_str_fn == kNoSlot) return bail("宿主导入 print_str 未登记");
    const auto call_pad = [&](std::uint32_t w) {
        cb_.i32_const(static_cast<std::int32_t>(w));
        cb_.i32_const(align);
        cb_.call(pad_fn);
    };
    if (value.is_enum) {
        return bail("枚举不支持格式说明符（交给 AST 报错）");
    }
    if (value.is_str) {
        const auto h = alloc_local(wasm::ValType::i32);
        cb_.local_set(h);
        cb_.local_get(h);
        if (width > 0) {
            if (pad_fn == kNoSlot) return bail("宿主导入 str_pad 未登记");
            call_pad(width);
        }
        cb_.call(print_str_fn);
        return true;
    }
    if (value.user_type != kNoSlot) return bail("用户类型不能直接按格式说明符打印");
    if (value.type == wasm::ValType::f64) {
        const auto slot = alloc_local(wasm::ValType::f64);
        cb_.local_set(slot);
        cb_.local_get(slot);
        if (prec >= 0) {
            const auto fn = host_index(HostFn::str_from_f64_prec);
            if (fn == kNoSlot) return bail("宿主导入 str_from_f64_prec 未登记");
            cb_.i32_const(prec);
            cb_.call(fn);
        } else {
            const auto fn = host_index(HostFn::str_from_f64);
            if (fn == kNoSlot) return bail("宿主导入 str_from_f64 未登记");
            cb_.call(fn);
        }
    } else if (value.type == wasm::ValType::i32 || value.type == wasm::ValType::i64) {
        const auto slot = alloc_local(value.type);
        cb_.local_set(slot);
        cb_.local_get(slot);
        if (value.type == wasm::ValType::i32) cb_.op(wasm::Op::i64_extend_i32_s);
        const auto fn = host_index((kind == 'x' || kind == 'X') ? HostFn::str_from_i64_hex
                                                                : HostFn::str_from_i64);
        if (fn == kNoSlot) return bail("宿主导入 str_from_i64 未登记");
        cb_.call(fn);
    } else {
        return bail("该实参类型不支持格式说明符");
    }
    if (width > 0) {
        if (pad_fn == kNoSlot) return bail("宿主导入 str_pad 未登记");
        call_pad(width);
    }
    cb_.call(print_str_fn);
    return true;
}

auto Emitter::emit_print_call(std::string_view callee, ValueTy& out) -> bool {
    const bool newline = callee == "println";
    if (host_index(HostFn::out_begin) == kNoSlot) {
        return bail("宿主导入表未提供（driver 未传 abi 表）");
    }
    if (kind() == Tok::r_paren) {
        return bail("println/print 至少需要一个字符串格式串（交给 AST 路径报 E_SEMA_*）");
    }
    if (kind() != Tok::string_lit) {
        return bail("println/print 的格式串必须是字符串字面量（v0.1 语义）");
    }
    const Token fmt_tok = take();
    std::string fmt;
    if (!decode_string_token(fmt_tok, fmt)) return false;

    cb_.call(host_index(HostFn::out_begin));
    if (contains_interp(fmt)) {
        if (!emit_interp_segments(fmt, fmt_tok)) return false;
        // 插值串自带实参；AST 路径对多余的实参**不降级**（静默丢弃），这里不猜，整体回退。
        if (kind() == Tok::comma) return bail("插值串形式后面不接受额外实参（交给 AST 路径）");
    } else if (!emit_fmt_segments(fmt)) {
        return false;
    }
    if (newline) cb_.call(host_index(HostFn::print_nl));
    cb_.call(host_index(HostFn::out_end));
    if (!match(Tok::r_paren)) return bail("println/print 调用缺少 ')'");
    out = ValueTy{};  // void
    return true;
}

auto Emitter::match_std_string_type() -> bool {
    // `string` 是关键字（Tok::kw_string），不是标识符——这里两种都收。
    if (kind() != Tok::identifier || ts_.text_of(at()) != "std") return false;
    if (kind(1) != Tok::colon_colon) return false;
    const bool string_tok = (kind(2) == Tok::identifier || kind(2) == Tok::kw_string);
    if (!string_tok || ts_.text_of(at(2)) != "string") return false;
    (void)take();
    (void)take();
    (void)take();
    return true;
}

// ————————————————————————————————————————————————————————————————
// 表达式
// ————————————————————————————————————————————————————————————————

auto Emitter::emit_expr(ValueTy& out, wasm::ValType expected) -> bool {
    if (!enter_expr()) return false;
    const bool ok = emit_binary(0, out, expected);
    --expr_depth_;
    if (!ok) return false;
    return coerce(out, expected);
}

auto Emitter::coerce(ValueTy& value, wasm::ValType want) -> bool {
    if (value.type == wasm::ValType::empty || want == wasm::ValType::empty) return true;
    if (value.is_str) {
        // 字符串句柄在 wasm 里是 i32：只接受"不要求具体数值类型"的位置。
        // 任何数值转换（i64/f64）都不成立——子集没有 `as`，也没有字符串拼接。
        if (want == wasm::ValType::i32) return true;
        return bail("字符串不能隐式转成数值（子集不含 `as` 与字符串拼接）");
    }
    if (value.type == want) return true;
    // 只做隐式加宽：cpp2 的隐式转换方向是 i32 → i64 → f64；收窄必须写 `as`（子集外）。
    if (value.type == wasm::ValType::i32 && want == wasm::ValType::i64) {
        cb_.op(wasm::Op::i64_extend_i32_s);
    } else if (value.type == wasm::ValType::i32 && want == wasm::ValType::f64) {
        cb_.op(wasm::Op::f64_convert_i32_s);
    } else if (value.type == wasm::ValType::i64 && want == wasm::ValType::f64) {
        cb_.op(wasm::Op::f64_convert_i64_s);
    } else if (value.type == wasm::ValType::i64 && want == wasm::ValType::i32) {
        // 收窄：与 AST 路径一致（按截断写回；cpp2 语义上应显式 `as`，见 deviations）。
        cb_.op(wasm::Op::i32_wrap_i64);
    } else if (value.type == wasm::ValType::f64 && want == wasm::ValType::i32) {
        cb_.op(wasm::Op::i32_trunc_f64_s);
    } else if (value.type == wasm::ValType::f64 && want == wasm::ValType::i64) {
        cb_.op(wasm::Op::i64_trunc_f64_s);
    } else {
        return bail("数值类型不匹配（子集只接受 i32→i64→f64 的隐式加宽）");
    }
    value.type = want;
    return true;
}

auto Emitter::emit_binary(int min_bp, ValueTy& out, wasm::ValType expected) -> bool {
    if (!emit_unary(out, expected)) return false;
    for (;;) {
        // `x as T`：显式转换（数值加宽/收窄 + 字符串→整数）。
        if (kind() == Tok::kw_as) {
            (void)take();
            wasm::ValType to = wasm::ValType::empty;
            if (!parse_type(to)) return false;
            if (out.is_str || out.user_type != kNoSlot) {
                if (out.user_type != kNoSlot) return bail("用户类型 `as` 不在子集内");
                const auto fn = host_index(HostFn::str_to_i64);
                if (fn == kNoSlot) return bail("宿主导入 str_to_i64 未登记");
                cb_.call(fn);
                out = ValueTy{wasm::ValType::i64};
                if (to == wasm::ValType::i32) {
                    cb_.op(wasm::Op::i32_wrap_i64);
                    out = ValueTy{wasm::ValType::i32};
                } else if (to != wasm::ValType::i64) {
                    return bail("字符串只支持 `as` 整数");
                }
                out.is_bool = (to == wasm::ValType::i32 && false);
                continue;
            }
            if (!coerce(out, to)) return false;
            out.is_enum = false;
            out.enum_type = kNoSlot;
            continue;
        }
        const int bp = infix_bp(kind());
        if (bp == 0 || bp < min_bp) break;
        const Token op = take();
        if (op.kind == Tok::amp_amp || op.kind == Tok::pipe_pipe) {
            // 短路求值：`&&` = if(lhs) rhs else 0；`||` = if(lhs) 1 else rhs。
            if (out.user_type != kNoSlot) return bail("用户类型不支持逻辑运算");
            if (out.is_str || !is_bool_like(out.type)) return bail("逻辑运算只支持 bool/i32 操作数");
            open_if(wasm::ValType::i32);
            ValueTy rhs{};
            if (op.kind == Tok::amp_amp) {
                if (!emit_binary(bp + 1, rhs, wasm::ValType::i32)) return false;
                if (rhs.is_str || !is_bool_like(rhs.type)) return bail("`&&` 右侧必须是 bool/i32");
                cb_.else_();
                cb_.i32_const(0);
            } else {
                cb_.i32_const(1);
                cb_.else_();
                if (!emit_binary(bp + 1, rhs, wasm::ValType::i32)) return false;
                if (rhs.is_str || !is_bool_like(rhs.type)) return bail("`||` 右侧必须是 bool/i32");
            }
            close_block();
            out = ValueTy{wasm::ValType::i32};
            out.is_bool = true;
            continue;
        }
        if (out.user_type != kNoSlot) {
            // 左值地址已在栈顶：先落到局部，再求右值，最后按 [lhs, rhs] 顺序调用成员运算符。
            const auto lhs_local = alloc_local(wasm::ValType::i32);
            cb_.local_set(lhs_local);
            ValueTy rhs{};
            if (!emit_binary(bp + 1, rhs, wasm::ValType::i32)) return false;
            if (rhs.user_type != out.user_type) {
                return bail("用户类型运算符两侧的类型不一致");
            }
            const auto lhs_type = out.user_type;
            if (!emit_user_binary(op.kind, lhs_type, lhs_local, out)) return false;
            continue;
        }
        ValueTy rhs{};
        if (!emit_binary(bp + 1, rhs, out.type)) return false;
        if (!emit_binop(op.kind, out, rhs)) return false;
    }
    if (min_bp == 0 && kind() == Tok::question) {
        // `cond ? a : b`：cond 已压栈。
        const auto cond = alloc_local(out.type == wasm::ValType::i32 ? wasm::ValType::i32
                                                                     : out.type);
        cb_.local_set(cond);
        (void)take();
        ValueTy then_v{};
        if (!emit_expr(then_v, wasm::ValType::empty)) return false;
        // then 的值立即落局部（后面 else 求值会覆盖栈顶）。
        const auto tl = alloc_local(then_v.type);
        cb_.local_set(tl);
        if (!match(Tok::colon)) return bail("三元缺少 ':'");
        ValueTy else_v{};
        if (!emit_expr(else_v, then_v.type)) return false;
        if (then_v.type != else_v.type) return bail("三元两个分支类型不一致（子集外）");
        const auto el = alloc_local(then_v.type);
        cb_.local_set(el);
        cb_.local_get(cond);
        open_if(then_v.type);
        cb_.local_get(tl);
        cb_.else_();
        cb_.local_get(el);
        close_block();
        out = then_v;
    }
    return true;
}

auto Emitter::emit_binop(Tok op, ValueTy& out, const ValueTy& rhs) -> bool {
    if (out.is_enum || rhs.is_enum) {
        if (op == Tok::lt || op == Tok::lt_eq || op == Tok::gt || op == Tok::gt_eq) {
            return bail("枚举不支持有序比较（交给 AST 报错）");
        }
        if (!out.is_enum || !rhs.is_enum || out.enum_type != rhs.enum_type) {
            return bail("枚举只能与同一枚举比较（跨枚举交给 AST 报错）");
        }
        out.is_enum = false;  // 比较结果是 bool
        out.enum_type = kNoSlot;
    }
    if (out.type == wasm::ValType::empty || rhs.type == wasm::ValType::empty) {
        return bail("void 表达式参与运算");
    }
    if (out.is_str || rhs.is_str) {
        if (!out.is_str || !rhs.is_str) return bail("字符串只能与字符串做运算");
        // 栈上已经是 [a, b]：直接调宿主字符串通道。
        if (op == Tok::plus) {
            const auto idx = host_index(HostFn::str_concat);
            if (idx == kNoSlot) return bail("宿主导入 str_concat 未登记");
            cb_.call(idx);
            out = ValueTy{wasm::ValType::i32};
            out.is_str = true;
            return true;
        }
        if (op == Tok::eq_eq || op == Tok::bang_eq) {
            const auto idx = host_index(HostFn::str_eq);
            if (idx == kNoSlot) return bail("宿主导入 str_eq 未登记");
            cb_.call(idx);
            if (op == Tok::bang_eq) cb_.op(wasm::Op::i32_eqz);
            out = ValueTy{wasm::ValType::i32};
            out.is_bool = true;
            return true;
        }
        if (op == Tok::lt || op == Tok::lt_eq || op == Tok::gt || op == Tok::gt_eq) {
            const auto idx = host_index(HostFn::str_cmp);
            if (idx == kNoSlot) return bail("宿主导入 str_cmp 未登记");
            cb_.call(idx);
            cb_.i32_const(0);
            cb_.op(op == Tok::lt    ? wasm::Op::i32_lt_s
                   : op == Tok::lt_eq ? wasm::Op::i32_le_s
                   : op == Tok::gt    ? wasm::Op::i32_gt_s
                                      : wasm::Op::i32_ge_s);
            out = ValueTy{wasm::ValType::i32};
            out.is_bool = true;
            return true;
        }
        return bail("字符串运算（拼接与比较之外）不在子集内");
    }
    // 两侧宽度不一致：较窄的一侧隐式加宽（i32→i64→f64）。右侧已压栈，左侧在栈里。
    if (rhs.type != out.type) {
        const auto widen = [&](wasm::ValType from, wasm::ValType to) {
            return (from == wasm::ValType::i32 && (to == wasm::ValType::i64 || to == wasm::ValType::f64)) ||
                   (from == wasm::ValType::i64 && to == wasm::ValType::f64);
        };
        if (widen(out.type, rhs.type)) {
            // 左侧更窄：先把右侧存回局部，把左（栈顶）加宽，再压回右。
            const auto rslot = alloc_local(rhs.type);
            cb_.local_set(rslot);
            if (!coerce(out, rhs.type)) return false;
            cb_.local_get(rslot);
        } else if (widen(rhs.type, out.type)) {
            ValueTy adjusted = rhs;
            if (!coerce(adjusted, out.type)) return false;
        } else {
            return bail("数值类型不匹配（子集只接受 i32→i64→f64 的隐式加宽）");
        }
    }
    const auto t = out.type;
    const bool i32 = t == wasm::ValType::i32;
    const bool i64 = t == wasm::ValType::i64;
    bool comparison = false;
    switch (op) {
        case Tok::plus:
            cb_.op(i32 ? wasm::Op::i32_add : i64 ? wasm::Op::i64_add : wasm::Op::f64_add);
            break;
        case Tok::minus:
            cb_.op(i32 ? wasm::Op::i32_sub : i64 ? wasm::Op::i64_sub : wasm::Op::f64_sub);
            break;
        case Tok::star:
            cb_.op(i32 ? wasm::Op::i32_mul : i64 ? wasm::Op::i64_mul : wasm::Op::f64_mul);
            break;
        case Tok::slash:
            cb_.op(i32 ? wasm::Op::i32_div_s : i64 ? wasm::Op::i64_div_s : wasm::Op::f64_div);
            break;
        case Tok::percent:
            if (!i32 && !i64) return bail("f64 没有取余指令");
            cb_.op(i32 ? wasm::Op::i32_rem_s : wasm::Op::i64_rem_s);
            break;
        case Tok::eq_eq:
            cb_.op(i32 ? wasm::Op::i32_eq : i64 ? wasm::Op::i64_eq : wasm::Op::f64_eq);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        case Tok::bang_eq:
            cb_.op(i32 ? wasm::Op::i32_ne : i64 ? wasm::Op::i64_ne : wasm::Op::f64_ne);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        case Tok::lt:
            cb_.op(i32 ? wasm::Op::i32_lt_s : i64 ? wasm::Op::i64_lt_s : wasm::Op::f64_lt);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        case Tok::lt_eq:
            cb_.op(i32 ? wasm::Op::i32_le_s : i64 ? wasm::Op::i64_le_s : wasm::Op::f64_le);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        case Tok::gt:
            cb_.op(i32 ? wasm::Op::i32_gt_s : i64 ? wasm::Op::i64_gt_s : wasm::Op::f64_gt);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        case Tok::gt_eq:
            cb_.op(i32 ? wasm::Op::i32_ge_s : i64 ? wasm::Op::i64_ge_s : wasm::Op::f64_ge);
            out.type = wasm::ValType::i32;
            comparison = true;
            break;
        default: return bail("运算符不在子集内");
    }
    // 比较结果是 bool：打印走 print_bool（与 AST 路径的 Prim::bool_ 一致）。
    if (comparison) out.is_bool = true;
    return true;
}

auto Emitter::emit_unary(ValueTy& out, wasm::ValType expected) -> bool {
    if (kind() == Tok::minus) {
        (void)take();
        if (!emit_unary(out, expected)) return false;
        if (out.type == wasm::ValType::i32) {
            cb_.i32_const(-1);
            cb_.op(wasm::Op::i32_mul);
        } else if (out.type == wasm::ValType::i64) {
            cb_.i64_const(-1);
            cb_.op(wasm::Op::i64_mul);
        } else if (out.type == wasm::ValType::f64) {
            cb_.op(wasm::Op::f64_neg);
        } else {
            return bail("一元 `-` 只支持数值");
        }
        return true;
    }
    if (kind() == Tok::bang) {
        (void)take();
        if (!emit_unary(out, wasm::ValType::i32)) return false;
        if (out.is_str || !is_bool_like(out.type)) return bail("一元 `!` 只支持 bool/i32");
        cb_.op(wasm::Op::i32_eqz);
        out = ValueTy{wasm::ValType::i32};
        out.is_bool = true;
        return true;
    }
    if (!emit_primary(out, expected)) return false;
    // postfix 成员链：`expr.method(...)`（表达式结果是 optional/用户类型）。
    while (!failed() && kind() == Tok::dot && out.user_type != kNoSlot) {
        const auto addr = alloc_local(wasm::ValType::i32);
        cb_.local_set(addr);
        if (!emit_member_chain(out.user_type, addr, out)) return false;
    }
    return true;
}

auto Emitter::emit_primary(ValueTy& out, wasm::ValType expected) -> bool {
    const Token tok = at();
    switch (tok.kind) {
        case Tok::int_lit: {
            (void)take();
            std::int64_t value = 0;
            if (syntax::parse_int_literal(ts_.text_of(tok), value) != ErrCode::none) {
                return bail("整数字面量无法解析");
            }
            if (expected == wasm::ValType::f64) {
                cb_.f64_const(static_cast<double>(value));
                out.type = wasm::ValType::f64;
                return true;
            }
            if (expected == wasm::ValType::i64 ||
                value < std::numeric_limits<std::int32_t>::min() ||
                value > std::numeric_limits<std::int32_t>::max()) {
                if (expected == wasm::ValType::i32) return bail("整数字面量超出 i32 范围");
                cb_.i64_const(value);
                out.type = wasm::ValType::i64;
                return true;
            }
            cb_.i32_const(static_cast<std::int32_t>(value));
            out.type = wasm::ValType::i32;
            return true;
        }
        case Tok::float_lit: {
            (void)take();
            double value = 0.0;
            if (syntax::parse_float_literal(ts_.text_of(tok), value) != ErrCode::none) {
                return bail("浮点字面量无法解析");
            }
            if (expected == wasm::ValType::i32 || expected == wasm::ValType::i64) {
                return bail("浮点字面量赋给整数类型需要显式转换（子集外）");
            }
            cb_.f64_const(value);
            out.type = wasm::ValType::f64;
            return true;
        }
        case Tok::kw_true:
        case Tok::kw_false: {
            (void)take();
            if (expected == wasm::ValType::i64 || expected == wasm::ValType::f64) {
                return bail("bool 字面量赋给数值类型需要显式转换（子集外）");
            }
            cb_.i32_const(tok.kind == Tok::kw_true ? 1 : 0);
            out = ValueTy{wasm::ValType::i32};
            out.is_bool = true;
            return true;
        }
        case Tok::string_lit: {
            std::string text;
            if (!decode_string_token(tok, text)) return false;
            (void)take();
            if (contains_interp(text)) {
                // 插值当**值**用要 str_from_* + str_concat 序列（AST 路径的 interp_string 降级），
                // 本子集只把插值发到 print 通道，所以这里整体回退。
                return bail("插值字符串只在 `std::println`/`std::print` 的实参位置进子集");
            }
            const auto offset = intern_string(text);
            cb_.i32_const(static_cast<std::int32_t>(offset));
            out = ValueTy{wasm::ValType::i32};
            out.is_str = true;
            if (kind() == Tok::dot) {
                const auto h = alloc_local(wasm::ValType::i32);
                cb_.local_set(h);
                return emit_str_chain(h, out);
            }
            return true;
        }
        case Tok::identifier: {
            const auto name = ts_.text_of(tok);
            // 宿主模块符号（§9）：`host_demo::sqrt(2.0)` / `host_demo::MAX_BUFFER`。
            if (kind(1) == Tok::colon_colon && kind(2) == Tok::identifier) {
                const std::string q = std::string{ts_.text_of(at())} + "::" +
                                      std::string{ts_.text_of(at(2))};
                const Options::HostSym* hs = nullptr;
                for (const auto& s2 : opt_.host_syms) {
                    if (s2.module + "::" + s2.name == q) {
                        hs = &s2;
                        break;
                    }
                }
                if (hs != nullptr && hs->is_constant) {
                    (void)take();
                    (void)take();
                    (void)take();
                    if (hs->const_type == wasm::ValType::i64) {
                        cb_.i64_const(static_cast<std::int64_t>(hs->const_bits));
                    } else if (hs->const_type == wasm::ValType::f64) {
                        cb_.f64_const(std::bit_cast<double>(hs->const_bits));
                    } else {
                        cb_.i32_const(static_cast<std::int32_t>(hs->const_bits));
                    }
                    out = ValueTy{hs->const_type};
                    return true;
                }
                if (hs != nullptr && host_sym_funcidx_.contains(q) && kind(3) == Tok::l_paren) {
                    (void)take();
                    (void)take();
                    (void)take();
                    if (!match(Tok::l_paren)) return bail("宿主调用缺少 '('");
                    std::vector<std::uint32_t> als{};
                    for (std::size_t k = 0; k < hs->params.size(); ++k) {
                        if (k > 0 && !match(Tok::comma)) {
                            return bail("宿主调用的实参个数与签名不符");
                        }
                        ValueTy a{};
                        if (!emit_expr(a, hs->params[k])) return false;
                        if (!coerce(a, hs->params[k])) return false;
                        const auto l = alloc_local(hs->params[k]);
                        cb_.local_set(l);
                        als.push_back(l);
                    }
                    if (!match(Tok::r_paren)) return bail("宿主调用缺少 ')'");
                    for (const auto l : als) cb_.local_get(l);
                    cb_.call(host_sym_funcidx_.at(q));
                    out = ValueTy{hs->results.empty() ? wasm::ValType::empty : hs->results[0]};
                    if (hs->is_constructor) out.host_class = hs->module + "::" + hs->name;
                    return true;
                }
            }
            if (kind(1) == Tok::colon_colon && kind(2) == Tok::identifier &&
                kind(3) == Tok::l_paren) {
                // 命名空间函数调用：`util::f(...)`
                const std::string full = std::string{ts_.text_of(at())} + "::" +
                                         std::string{ts_.text_of(at(2))};
                if (slot_of(full) != kNoSlot) {
                    (void)take();  // 名字
                    (void)take();  // ::
                    (void)take();  // callee
                    ValueTy dummy{};
                    return emit_call(full, tok, out);
                }
            }
            if (kind(1) == Tok::colon_colon && kind(2) == Tok::identifier) {
                // `Color::blue`：@enum 成员常量。
                const auto eti = type_index_of_name(name);
                if (eti != kNoSlot && types_[eti].is_enum) {
                    const auto member = ts_.text_of(at(2));
                    for (const auto& [en, ev] : types_[eti].enum_members) {
                        if (en == member) {
                            (void)take();
                            (void)take();
                            (void)take();
                            cb_.i32_const(static_cast<std::int32_t>(ev));
                            out = ValueTy{wasm::ValType::i32};
                            out.is_enum = true;
                            out.enum_type = eti;
                            return true;
                        }
                    }
                    return bail(std::format("枚举 '{}' 没有成员 '{}'", name, member));
                }
            }
            if (kind(1) == Tok::colon_colon) {
                // `std::fs::File.open(path)`：宿主文件句柄。
                if (kind(2) == Tok::identifier && ts_.text_of(at(2)) == "fs" &&
                    kind(3) == Tok::colon_colon && kind(4) == Tok::identifier &&
                    ts_.text_of(at(4)) == "File" && kind(5) == Tok::dot &&
                    kind(6) == Tok::identifier && ts_.text_of(at(6)) == "open" &&
                    kind(7) == Tok::l_paren) {
                    (void)take();  // std
                    (void)take();  // ::
                    (void)take();  // fs
                    (void)take();  // ::
                    (void)take();  // File
                    (void)take();  // .
                    (void)take();  // open
                    if (!match(Tok::l_paren)) return bail("File.open 缺少 '('");
                    ValueTy p{};
                    if (!emit_expr(p, wasm::ValType::i32)) return false;
                    if (!p.is_str) return bail("File.open 的路径必须是字符串");
                    const auto ph = alloc_local(wasm::ValType::i32);
                    cb_.local_set(ph);
                    if (!match(Tok::r_paren)) return bail("File.open 缺少 ')'");
                    const auto fn = host_index(HostFn::file_open);
                    if (fn == kNoSlot) return bail("宿主导入 file_open 未登记");
                    cb_.local_get(ph);
                    cb_.call(fn);
                    out = ValueTy{wasm::ValType::i32};
                    out.is_file = true;
                    return true;
                }
                // 限定名的两条合法形态：
                //   ① `std::println` / `std::print`（宿主导入通道）；
                //   ② `模块名::符号(...)`，模块必须是本文件 `import` 过的脚本模块（§8）。
                if (kind(2) == Tok::identifier &&
                    (kind(3) == Tok::l_paren ||
                     (name == "std" && (ts_.text_of(at(2)) == "vector" ||
                                        ts_.text_of(at(2)) == "map" ||
                                        ts_.text_of(at(2)) == "set")) ||
                     (name == "std" && ts_.text_of(at(2)) == "error" &&
                      kind(3) == Tok::l_brace) ||
                     (name == "std" && ts_.text_of(at(2)) == "make_unique" &&
                      kind(3) == Tok::lt))) {
                    const auto callee = ts_.text_of(at(2));
                    if (name == "std" && callee == "mutex") {
                        (void)take();
                        (void)take();
                        (void)take();
                        if (!match(Tok::l_paren)) return bail("std::mutex 构造缺少 '('");
                        if (!match(Tok::r_paren)) return bail("std::mutex 只支持无参构造");
                        const auto fn = host_index(HostFn::mutex_new);
                        if (fn == kNoSlot) return bail("宿主导入 mutex_new 未登记");
                        cb_.call(fn);
                        out = ValueTy{wasm::ValType::i32};
                        out.is_mutex = true;
                        return true;
                    }
                    if (name == "std" && callee == "unique_lock") {
                        (void)take();
                        (void)take();
                        (void)take();
                        if (!match(Tok::l_paren)) return bail("std::unique_lock 缺少 '('");
                        ValueTy m{};
                        if (!emit_expr(m, wasm::ValType::i32)) return false;
                        if (!m.is_mutex) return bail("unique_lock 需要 mutex 实参");
                        const auto mh = alloc_local(wasm::ValType::i32);
                        cb_.local_set(mh);
                        if (!match(Tok::r_paren)) return bail("std::unique_lock 缺少 ')'");
                        const auto fn = host_index(HostFn::mutex_lock);
                        if (fn == kNoSlot) return bail("宿主导入 mutex_lock 未登记");
                        cb_.local_get(mh);
                        cb_.call(fn);
                        // lock 的值 = mutex 句柄（析构时用它解锁）。
                        cb_.local_get(mh);
                        out = ValueTy{wasm::ValType::i32};
                        out.is_lock = true;
                        return true;
                    }
                    if (name == "std" && callee == "make_unique") {
                        (void)take();
                        (void)take();
                        (void)take();
                        if (!match(Tok::lt)) return bail("make_unique 缺少 '<'");
                        if (kind() != Tok::identifier) return bail("make_unique 的元素类型必须是用户类型");
                        const auto ut = type_index_of_name(text());
                        if (ut == kNoSlot) return bail("make_unique 的元素类型未声明");
                        (void)take();
                        if (!consume_type_gt()) return bail("make_unique 缺少 '>'");
                        if (!match(Tok::l_paren)) return bail("make_unique 缺少 '('");
                        if (!match(Tok::r_paren)) return bail("make_unique 只支持无参构造");
                        if (type_needs_dtor(ut)) {
                            return bail("make_unique 的元素类型带用户析构（GC 对象头交给 AST）");
                        }
                        // 只有"接口实现类型"走 direct（vptr 虚表）；普通对象走 GC 堆 → 交给 AST。
                        // 13/05 的 vptr 占位回填尚未打通（校验失败），暂回退。
                        return bail("std::make_unique 暂回退 AST（vptr 回填未打通）");
                        bool iface_impl = false;
                        for (const auto& f : types_[ut].fields) {
                            if (f.kind == FieldKind::user && f.user_type != kNoSlot &&
                                types_[f.user_type].is_interface) {
                                iface_impl = true;
                                break;
                            }
                        }
                        if (!iface_impl) {
                            return bail("std::make_unique 的普通对象（GC 记账）交给 AST");
                        }
                        // 普通类型：宿主 alloc_runtime（第三本账 runtime_bytes）+ 零初始化。
                        const auto ar = host_index(HostFn::alloc_runtime);
                        if (ar == kNoSlot) return bail("宿主导入 alloc_runtime 未登记");
                        cb_.i32_const(static_cast<std::int32_t>(types_[ut].size));
                        cb_.call(ar);
                        const auto addr = alloc_local(wasm::ValType::i32);
                        cb_.local_set(addr);
                        emit_zero_at(ut, addr);
                        // 接口子对象头：vptr = 实现的 vtable 偏移（offset 0）——占位 + 收尾回填。
                        cb_.local_get(addr);
                        cb_.op(wasm::Op::i32_const);
                        {
                            const auto pos = cb_.placeholder_u32();
                            cur_pending_vptr_.push_back(PendingVptr{pos, ut});
                        }
                        cb_.load(wasm::Op::i32_store, 2, 0);
                        cb_.local_get(addr);
                        out = ValueTy{wasm::ValType::i32};
                        out.user_type = ut;
                        out.is_ptr = true;
                        return true;
                    }
                    if (name == "std" && callee == "error") {
                        (void)take();
                        (void)take();
                        (void)take();
                        if (!match(Tok::l_brace)) return bail("std::error 需要 `{ .code = ..., ... }`");
                        const auto et = ensure_error_type();
                        const auto addr = alloc_object_slot(et);
                        emit_zero_init(et, addr);
                        bool given_cat = false;
                        while (kind() != Tok::r_brace) {
                            if (!match(Tok::dot)) return bail("std::error 字段初始化必须以 '.' 开始");
                            if (kind() != Tok::identifier) return bail("字段名必须是标识符");
                            const auto fname = text();
                            (void)take();
                            if (!match(Tok::eq)) return bail("字段初始化缺少 '='");
                            const FieldDef* f = nullptr;
                            for (const auto& ff : types_[et].fields) {
                                if (ff.name == fname) {
                                    f = &ff;
                                    break;
                                }
                            }
                            if (f == nullptr) {
                                return bail(std::format("std::error 没有字段 '{}'", fname));
                            }
                            if (fname == "category") given_cat = true;
                            ValueTy val{};
                            if (!emit_expr(val, f->type)) return false;
                            if (!coerce(val, f->type)) return false;
                            const auto vs = alloc_local(f->type);
                            cb_.local_set(vs);
                            cb_.local_get(addr);
                            cb_.local_get(vs);
                            cb_.load(scalar_store_op(false, f->type, f->size),
                                     log2_of_width(f->size), f->offset);
                            if (match(Tok::comma)) continue;
                            break;
                        }
                        if (!match(Tok::r_brace)) return bail("std::error 缺少 '}'");
                        if (!given_cat) {
                            // 未给 category：默认 "user"（与 AST 一致）。
                            cb_.local_get(addr);
                            cb_.i32_const(static_cast<std::int32_t>(intern_string("user")));
                            cb_.load(wasm::Op::i32_store, 2, 8);
                        }
                        cb_.local_get(addr);
                        out = ValueTy{wasm::ValType::i32};
                        out.user_type = et;
                        return true;
                    }
                    if (name == "std" && callee == "unexpected") {
                        (void)take();
                        (void)take();
                        (void)take();
                        if (!match(Tok::l_paren)) return bail("std::unexpected 缺少 '('");
                        ValueTy v{};
                        if (!emit_expr(v, wasm::ValType::i32)) return false;
                        if (!v.is_str) return bail("std::unexpected 只支持字符串");
                        if (!match(Tok::r_paren)) return bail("std::unexpected 缺少 ')'");
                        out = ValueTy{wasm::ValType::i32};
                        out.is_str = true;
                        out.is_unexpected = true;
                        return true;
                    }
                    if (name == "std" &&
                        (callee == "sort" || callee == "unique" || callee == "sum" ||
                         callee == "find")) {
                        (void)take();
                        (void)take();
                        (void)take();
                        return emit_std_algo(callee, out);
                    }
                    if (name == "std" && callee == "to_string") {
                        (void)take();
                        (void)take();
                        (void)take();
                        return emit_to_string(out);
                    }
                    if (name == "std" &&
                        (callee == "min" || callee == "max" || callee == "abs")) {
                        (void)take();
                        (void)take();
                        (void)take();
                        return emit_minmax_abs(callee, out);
                    }
                    if (name == "std" && (callee == "map" || callee == "set")) {
                        (void)take();  // std
                        (void)take();  // ::
                        (void)take();  // map/set
                        MapInfo mi{};
                        if (callee == "map") {
                            if (!parse_map_type(mi)) return false;
                        } else {
                            if (!parse_set_type(mi)) return false;
                        }
                        if (!match(Tok::l_paren)) return bail("map/set 构造缺少 '('");
                        if (!match(Tok::r_paren)) return bail("map/set 只支持空构造");
                        return emit_map_new(mi, out);
                    }
                    if (name == "std" && callee == "vector") {
                        // `std::vector<T>()` / `std::vector<T>{}`：空容器（12 字节头零初始化）。
                        VecInfo vi{};
                        if (!parse_vec_type(vi)) return false;
                        if (kind() == Tok::l_paren) {
                            (void)take();
                            if (!match(Tok::r_paren)) return bail("`std::vector<T>()` 只支持空构造");
                            return emit_vec_new(vi, out);
                        }
                        if (kind() == Tok::l_brace) {
                            (void)take();
                            if (kind() == Tok::r_brace) {
                                (void)take();
                                return emit_vec_new(vi, out);
                            }
                            if (vi.elem_user != kNoSlot || vi.elem_is_str) {
                                return bail("`std::vector<T>{...}` 初始化列表只支持标量元素");
                            }
                            const auto hdr = alloc_raw_slot(12, 4);
                            for (std::uint32_t off = 0; off < 12; off += 4) {
                                cb_.local_get(hdr);
                                cb_.i32_const(0);
                                cb_.load(wasm::Op::i32_store, 2, off);
                            }
                            for (;;) {
                                ValueTy elem{};
                                if (!emit_expr(elem, vi.elem_type)) return false;
                                if (!emit_vec_push(hdr, vi, elem)) return false;
                                if (match(Tok::comma)) continue;
                                break;
                            }
                            if (!match(Tok::r_brace)) return bail("`std::vector<T>{...}` 缺少 '}'");
                            cb_.local_get(hdr);
                            out = ValueTy{wasm::ValType::i32};
                            out.vec = vi;
                            out.fresh = true;
                            return true;
                        }
                        return bail("`std::vector<T>` 只作为构造表达式使用");
                    }
                    if (name == "std" && (callee == "println" || callee == "print")) {
                        (void)take();  // std
                        (void)take();  // ::
                        (void)take();  // println/print
                        if (!match(Tok::l_paren)) return bail("调用缺少 '('");
                        return emit_print_call(callee, out);
                    }
                    const auto mi = module_of(name);
                    if (mi != kNoSlot) {
                        const auto callee_tok = at(2);
                        const auto& mod = (*opt_.modules)[mi];
                        std::uint32_t ei = kNoSlot;
                        for (std::uint32_t i = 0; i < mod.exports.size(); ++i) {
                            if (mod.exports[i].name == callee) {
                                ei = i;
                                break;
                            }
                        }
                        if (ei == kNoSlot) {
                            // 模块存在但没导出这个符号：明确诊断，绝不静默按"未声明"处理。
                            return fail_with(
                                ErrCode::link_missing_export, callee_tok,
                                std::format("模块 '{}' 没有导出 '{}'（`import {};` "
                                            "已解析到该模块）",
                                            mod.name, callee, mod.name));
                        }
                        (void)take();  // 模块名
                        (void)take();  // ::
                        (void)take();  // 符号
                        return emit_module_call(mi, ei, callee_tok, out);
                    }
                }
                return bail("限定名（`a::b`）不在子集内");
            }
            // 聚合初始化：`Type{ .x = ..., .y = ... }`（也接受 `Type{}`）。
            if (kind(1) == Tok::l_brace) {
                const auto ti = type_index_of_name(name);
                if (ti != kNoSlot) {
                    (void)take();
                    return emit_brace_init(ti, out);
                }
            }
            // 构造表达式：`Type(...)`（类型名注册在类型表里，优先级高于同名顶层函数）。
            if (kind(1) == Tok::l_paren) {
                const auto ti = type_index_of_name(name);
                if (ti != kNoSlot) {
                    (void)take();
                    return emit_construct_expr(ti, out);
                }
            }
            if (kind(1) != Tok::l_paren) {
                const Binding* binding = lookup_local(name);
                if (binding != nullptr) {
                    (void)take();
                    if (binding->map.has_value() &&
                        (kind() == Tok::dot || kind() == Tok::l_square)) {
                        const auto h = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(h);
                        return emit_map_member_chain(*binding->map, h, out);
                    }
                    if (!binding->host_class.empty() &&
                        (kind() == Tok::dot || kind() == Tok::dot_dot ||
                         kind() == Tok::arrow)) {
                        const auto handle = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(handle);
                        (void)take();
                        if (kind() != Tok::identifier) {
                            return bail("宿主成员名必须是标识符");
                        }
                        const auto member = text();
                        (void)take();
                        return emit_host_member(binding->host_class, handle, member, out);
                    }
                    if (binding->is_file && kind() == Tok::dot) {
                        const auto h = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(h);
                        return emit_file_member_chain(h, out);
                    }
                    if (binding->is_str && (kind() == Tok::dot || kind() == Tok::dot_dot)) {
                        const auto h = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(h);
                        return emit_str_chain(h, out);
                    }
                    if (binding->vec.has_value() &&
                        (kind() == Tok::dot || kind() == Tok::l_square)) {
                        const auto addr = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(addr);
                        return emit_vec_member_chain(*binding->vec, addr, out);
                    }
                    if (binding->user_type != kNoSlot &&
                        (kind() == Tok::dot || kind() == Tok::dot_dot ||
                         kind() == Tok::arrow || kind() == Tok::l_square)) {
                        const auto addr = alloc_local(wasm::ValType::i32);
                        cb_.local_get(binding->index);
                        cb_.local_set(addr);
                        return emit_member_chain(binding->user_type, addr, out);
                    }
                    if (binding->is_global) {
                        cb_.global_get(binding->index);
                    } else {
                        cb_.local_get(binding->index);
                    }
                    out = ValueTy{binding->type};
                    out.is_str = binding->is_str;
                    out.is_bool = binding->is_bool;
                    out.user_type = binding->user_type;
                    out.vec = binding->vec;
                    out.map = binding->map;
                    out.is_file = binding->is_file;
                    out.is_mutex = binding->is_mutex;
                    out.is_lock = binding->is_lock;
                    out.is_enum = binding->is_enum;
                    out.enum_type = binding->enum_type;
                    out.host_class = binding->host_class;
                    out.src_live = binding->live_local;
                    return true;
                }
                // 裸成员名：方法体内 `x` → `this->x`；成员默认值里 → 默认地址 + offset。
                const auto owner = (cur_this_type_ != kNoSlot) ? cur_this_type_ : kNoSlot;
                if (owner != kNoSlot) {
                    const FieldDef* field = nullptr;
                    for (const auto& f : types_[owner].fields) {
                        if (f.name == name) {
                            field = &f;
                            break;
                        }
                    }
                    if (field != nullptr) {
                        // 成员默认值回放时 `this` 还不存在：cpp2 不允许默认值引用成员/this。
                        if (in_member_default_) {
                            return bail("成员默认值里引用其它成员/this 不在直发子集内（交给 AST 报诊断）");
                        }
                        (void)take();
                        const auto base = alloc_local(wasm::ValType::i32);
                        cb_.local_get(0);  // this
                        cb_.local_set(base);
                        if (field->kind == FieldKind::user) {
                            const auto addr = alloc_local(wasm::ValType::i32);
                            cb_.local_get(base);
                            cb_.i32_const(static_cast<std::int32_t>(field->offset));
                            cb_.op(wasm::Op::i32_add);
                            cb_.local_set(addr);
                            if (kind() == Tok::dot || kind() == Tok::l_square) {
                                return emit_member_chain(field->user_type, addr, out);
                            }
                            cb_.local_get(addr);
                            out = ValueTy{wasm::ValType::i32};
                            out.user_type = field->user_type;
                            return true;
                        }
                        if (field->kind == FieldKind::vec) {
                            const auto addr = alloc_local(wasm::ValType::i32);
                            cb_.local_get(base);
                            cb_.i32_const(static_cast<std::int32_t>(field->offset));
                            cb_.op(wasm::Op::i32_add);
                            cb_.local_set(addr);
                            if (kind() == Tok::dot || kind() == Tok::l_square) {
                                return emit_vec_member_chain(*field->vec, addr, out);
                            }
                            cb_.local_get(addr);
                            out = ValueTy{wasm::ValType::i32};
                            out.vec = field->vec;
                            return true;
                        }
                        if (field->kind == FieldKind::host && field->host == HostKind::file &&
                            kind() == Tok::dot) {
                            // 宿主字段的方法调用：取句柄再分派（字段值不再压栈）。
                            const auto h = alloc_local(wasm::ValType::i32);
                            cb_.local_get(base);
                            cb_.load(wasm::Op::i32_load, 2, field->offset);
                            cb_.local_set(h);
                            return emit_file_member_chain(h, out);
                        }
                        cb_.local_get(base);
                        cb_.load(scalar_load_op(field->is_bool, field->type, field->size),
                                 log2_of_width(field->size), field->offset);
                        out = ValueTy{field->type};
                        out.is_bool = field->is_bool;
                        out.is_str = (field->kind == FieldKind::str);
                        if (field->kind == FieldKind::host) {
                            out.is_file = (field->host == HostKind::file);
                            out.is_mutex = (field->host == HostKind::mutex);
                            out.is_lock = (field->host == HostKind::lock);
                        }
                        return true;
                    }
                }
                // 成员默认值回放时任何裸名字都只能来自"引用成员/this"——cpp2 禁止，
                // 交给 AST 报它的 E_SEMA_0201（这里不能再当全局占位）。
                if (in_member_default_) {
                    return bail("成员默认值里引用其它成员/this 不在直发子集内（交给 AST 报诊断）");
                }
                // 模块级标量：`global.get`。
                if (const auto* g = find_global(name); g != nullptr) {
                    (void)take();
                    cb_.global_get(g->index);
                    out = ValueTy{g->type};
                    out.is_bool = g->is_bool;
                    return true;
                }
                // 未知名字可能是**后定义**的模块级标量：在类型上下文已确定（expected 非空）
                // 时先发 global.get 占位，模块收尾按名字回填索引（§12.1 占位符 + 回填）。
                // 没有期望类型时不猜（推断会引入错误的 i32 假定），保持回退。
                if (expected != wasm::ValType::empty && kind(1) != Tok::l_paren &&
                    kind(1) != Tok::l_brace && kind(1) != Tok::dot &&
                    kind(1) != Tok::l_square) {
                    (void)take();
                    note_pending_global(name, expected, pos_of(tok), false);
                    out = ValueTy{expected};
                    return true;
                }
                if (kind(1) == Tok::lt && generic_types_.contains(std::string{name})) {
                    return emit_generic_type_construct(name, out);
                }
                return bail("未知名字（子集只支持已声明的局部变量、模块级标量与顶层函数）");
            }
            // 方法体内的隐式 this 方法调用：`write(s)` → `this.write(s)`。
            if (cur_this_type_ != kNoSlot) {
                if (const auto* m = find_method(cur_this_type_, name); m != nullptr) {
                    (void)take();
                    return emit_method_invoke(0, *m, false, out);
                }
            }
            // 重载：按实参个数选 `name$<n>`（不存在则回退普通名字）。
            if (kind(1) == Tok::l_paren) {
                const auto n_args = count_call_args();
                if (n_args > 0) {
                    const std::string ov =
                        std::string{ts_.text_of(at())} + "$" + std::to_string(n_args);
                    if (slot_of(ov) != kNoSlot) {
                        (void)take();
                        return emit_call(ov, tok, out);
                    }
                }
            }
            (void)take();  // 名字
            return emit_call(name, tok, out);
        }
        case Tok::kw_new: {
            // `new T()`：帧内分配 + 构造（unique_ptr 句柄）。
            (void)take();
            if (kind() != Tok::identifier) return bail("new 后必须是类型名");
            const auto ti = type_index_of_name(text());
            if (ti == kNoSlot) return bail("new 的类型名未声明");
            (void)take();
            if (!match(Tok::l_paren)) return bail("new 需要 `()`");
            if (!match(Tok::r_paren)) return bail("new 只支持无参构造");
            const auto addr = alloc_object_slot(ti);
            emit_zero_init(ti, addr);
            cb_.local_get(addr);
            out = ValueTy{wasm::ValType::i32};
            out.user_type = ti;
            out.is_ptr = true;
            return true;
        }
        case Tok::l_paren: {
            (void)take();
            if (kind() == Tok::r_paren) return bail("单位值 `()` 不在子集内");
            ValueTy inner{};
            if (!emit_expr(inner, expected)) return false;
            if (kind() == Tok::comma) return bail("元组/逗号表达式不在子集内");
            if (!match(Tok::r_paren)) return bail("括号未闭合");
            out = inner;
            return true;
        }
        default:
            return bail("表达式形态不在子集内（只支持字面量/变量/调用/算术比较逻辑）");
    }
}

auto Emitter::emit_call(std::string_view name, const Token& name_tok, ValueTy& out) -> bool {
    if (lookup_local(name) != nullptr) return bail("局部变量调用不在子集内");
    if (generic_fns_.contains(std::string{name})) {
        return emit_generic_call(name, name_tok, out);
    }
    if (!match(Tok::l_paren)) return bail("调用缺少 '('");
    std::uint32_t index = slot_of(name);
    if (index == kNoSlot) {
        // 第一次未解析前向引用：惰性触发一次 token 级签名收集。
        if (!collect_signatures()) return false;
        index = slot_of(name);
        if (index == kNoSlot) {
            return bail(std::format("调用目标 '{}' 不是本模块的顶层函数（子集只支持脚本函数调用）",
                                    name));
        }
    }
    const FnSlot& slot = slots_[index];
    if (slot.deduced) {
        return fail_with(
            ErrCode::sema_unknown_identifier, name_tok,
            std::format("E_SEM_0008: deduced-return function must be defined before use（'{}' 的返回"
                        "类型由函数体推导，前向引用时签名收集拿不到它）",
                        name));
    }
    // 拷贝签名：发射实参期间 `slots_` 可能再次增长（签名收集占用新槽），
    // 持有引用会悬垂。
    const wasm::FuncType fn_type = slot.type;
    // 返回类型是 bool 时打印要走 print_bool（wasm 签名里同样是 i32）。
    const bool bool_result = slot.bool_result;
    // `call` 的立即数是 funcidx（导入在前，与槽下标不同）。
    const auto funcidx = slot.funcidx;
    const auto ret_user = slot.ret_user;
    const auto ret_is_str = slot.ret_is_str;
    const bool has_sret = slot.has_sret;
    const auto param_users = slot.param_users;
    const auto param_bools = slot.param_bools;
    const auto param_modes = slot.param_modes;
    const auto param_vecs = slot.param_vecs;
    const auto param_maps = slot.param_maps;
    const auto ret_vec = slot.ret_vec;
    const auto ret_map = slot.ret_map;
    // 返回用户类型：调用点提供目的地址（隐藏尾参）；返回 vector 时目的地址是 12 字节头。
    std::uint32_t dst = kNoSlot;
    if (has_sret) {
        dst = ret_vec.has_value() ? alloc_raw_slot(12, 4) : alloc_object_slot(ret_user);
    }
    // 实参：先求值到局部，再按 [sret?, args...] 顺序压栈（块内栈高更稳）。
    std::vector<std::uint32_t> arg_locals{};
    const std::size_t real_params = has_sret ? (fn_type.params.size() - 1) : fn_type.params.size();
    for (std::size_t i = 0; i < real_params; ++i) {
        if (i > 0 && !match(Tok::comma)) {
            // 实参不足：用形参默认值补齐（字面量）。
            bool can_fill = true;
            for (std::size_t k = i; k < real_params && can_fill; ++k) {
                can_fill = k < slot.param_defaults.size() &&
                           slot.param_defaults[k].has_value();
            }
            if (!can_fill) {
                return bail(std::format("调用 '{}' 的实参个数与形参不符", name));
            }
            for (std::size_t k = i; k < real_params; ++k) {
                const auto& d = *slot.param_defaults[k];
                const auto dt = d.first;
                const auto bits = d.second;
                const auto l = alloc_local(dt);
                if (dt == wasm::ValType::i32) {
                    cb_.i32_const(static_cast<std::int32_t>(bits));
                } else if (dt == wasm::ValType::i64) {
                    cb_.i64_const(static_cast<std::int64_t>(bits));
                } else {
                    cb_.f64_const(std::bit_cast<double>(bits));
                }
                cb_.local_set(l);
                arg_locals.push_back(l);
            }
            break;
        }
        if (slot.has_vararg && i + 1 == real_params) {
            // 变长参数：剩余实参打包为 std::vector<T>（12 字节头 + push_back）。
            const auto vi = slot.vararg_vec;
            const auto hdr = alloc_raw_slot(12, 4);
            for (std::uint32_t off = 0; off < 12; off += 4) {
                cb_.local_get(hdr);
                cb_.i32_const(0);
                cb_.load(wasm::Op::i32_store, 2, off);
            }
            const auto hl = alloc_local(wasm::ValType::i32);
            cb_.local_set(hl);
            bool first_vararg = true;
            while (kind() != Tok::r_paren) {
                if (!first_vararg && !match(Tok::comma)) {
                    return bail(std::format("调用 '{}' 的变长实参缺少 ','", name));
                }
                first_vararg = false;
                ValueTy e{};
                if (!emit_expr(e, vi.elem_type)) return false;
                if (!coerce(e, vi.elem_type)) return false;
                if (!emit_vec_push(hl, vi, e)) return false;
            }
            arg_locals.push_back(hl);
            break;
        }
        const auto want = fn_type.params[i];
        ValueTy arg{};
        if (!emit_expr(arg, want)) return false;
        const auto user = i < param_users.size() ? param_users[i] : kNoSlot;
        const auto mode = i < param_modes.size() ? param_modes[i] : ThisMode::none;
        const auto pvec = i < param_vecs.size() ? param_vecs[i] : std::nullopt;
        const auto pmap = i < param_maps.size() ? param_maps[i] : std::nullopt;
        if (pvec.has_value()) {
            if (!arg.vec.has_value()) return bail("实参不是容器（形参是 `std::vector`）");
            const auto src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
            if (mode == ThisMode::in) {
                arg_locals.push_back(src);
            } else {
                // 值传递 = 深拷贝（§22.11）：dst 是新的 12 字节头，元素块由宿主克隆。
                if (pvec->elem_user != kNoSlot || pvec->elem_is_str) {
                    return bail("vector 值传递只支持标量元素（深拷贝）");
                }
                const auto clone_fn = host_index(HostFn::vector_clone);
                if (clone_fn == kNoSlot) return bail("宿主导入 vector_clone 未登记");
                const auto dst = alloc_raw_slot(12, 4);
                cb_.local_get(dst);
                cb_.local_get(src);
                cb_.i32_const(static_cast<std::int32_t>(pvec->elem_size));
                cb_.i32_const(0);
                cb_.i32_const(static_cast<std::int32_t>(pvec->elem_size));
                cb_.call(clone_fn);
                arg_locals.push_back(dst);
            }
        } else if (pmap.has_value()) {
            if (!arg.map.has_value()) return bail("实参不是 map/set（形参是 `std::map`/`std::set`）");
            const auto src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
            // 值传递 = 深拷贝（map/set 是引用语义，共享句柄会让被调方改动泄漏到调用方）。
            if (mode == ThisMode::in) {
                arg_locals.push_back(src);
            } else {
                const auto clone_fn = host_index(pmap->is_set ? HostFn::set_clone : HostFn::map_clone);
                if (clone_fn == kNoSlot) return bail("宿主导入 map_clone/set_clone 未登记");
                cb_.local_get(src);
                cb_.call(clone_fn);
                const auto dst = alloc_local(wasm::ValType::i32);
                cb_.local_set(dst);
                arg_locals.push_back(dst);
            }
        } else if (user != kNoSlot) {
            if (arg.user_type != user) return bail("实参的用户类型与形参不匹配");
            if (mode == ThisMode::move_) {
                // move 实参：所有权转交，调用方对象不再析构（live 置 0）。
                std::uint32_t passed = kNoSlot;
                if (arg.src_live != kNoSlot) {
                    const auto src = alloc_local(wasm::ValType::i32);
                    cb_.local_set(src);
                    cb_.i32_const(0);
                    cb_.local_set(arg.src_live);
                    passed = src;
                } else if (arg.fresh && arg.temp_addr != kNoSlot) {
                    cb_.drop();  // 栈上的地址值不再需要（临时对象的地址局部已知）
                    take_stmt_temp(arg.temp_addr);
                    passed = arg.temp_addr;
                } else {
                    return bail("move 实参必须是局部对象或临时对象");
                }
                arg_locals.push_back(passed);
            } else if (mode == ThisMode::inout) {
                // inout：直接传调用者对象的地址（借用），被调方的修改立即可见。
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                arg_locals.push_back(src);
            } else {
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                const auto tmp = alloc_object_slot(user);
                emit_copy_value(user, tmp, src);
                arg_locals.push_back(tmp);
            }
        } else {
            if (arg.user_type != kNoSlot) return bail("标量形参收到用户类型实参");
            if (!coerce(arg, want)) return false;
            const auto slot_local = alloc_local(want);
            cb_.local_set(slot_local);
            arg_locals.push_back(slot_local);
        }
    }
    // out 实参：调用点的局部变量，调用后写回。
    std::vector<std::uint32_t> out_targets{};
    for (std::size_t k = 0; k < slot.out_types.size(); ++k) {
        if (!match(Tok::comma)) return bail(std::format("调用 '{}' 的 out 实参不足", name));
        if (kind() != Tok::identifier) return bail("out 实参必须是局部变量");
        const Binding* ob = lookup_local(text());
        if (ob == nullptr) return bail("out 实参必须是已声明的局部");
        out_targets.push_back(ob->index);
        (void)take();
    }
    if (match(Tok::comma)) return bail(std::format("调用 '{}' 的实参多于形参", name));
    if (!match(Tok::r_paren)) return bail("调用缺少 ')'");
    // wasm 实参压栈顺序 = 形参顺序：普通实参在前，sret 目的地址是最后一个隐藏形参。
    for (const auto arg : arg_locals) cb_.local_get(arg);
    if (dst != kNoSlot) cb_.local_get(dst);
    cb_.call(funcidx);
    // out 结果写回调用点的局部（栈上按声明顺序，逆序 local_set）。
    for (std::size_t k = out_targets.size(); k-- > 0;) cb_.local_set(out_targets[k]);
    if (!out_targets.empty()) {
        // out 结果已被写回消费：该表达式没有剩余值。
        out = ValueTy{};
        return true;
    }
    if (dst != kNoSlot) {
        cb_.local_get(dst);
        if (ret_vec.has_value()) {
            out = ValueTy{wasm::ValType::i32};
            out.vec = ret_vec;
            out.fresh = true;
            return true;
        }
        out = ValueTy{wasm::ValType::i32};
        out.user_type = ret_user;
        out.fresh = true;
        return true;
    }
    out = ValueTy{fn_type.results.empty() ? wasm::ValType::empty : fn_type.results[0]};
    out.is_bool = bool_result;
    out.is_str = ret_is_str;
    if (fn_type.results.size() > 1) out.multi = fn_type.results;
    if (ret_map.has_value()) {
        out.map = ret_map;
        out.fresh = true;
    }
    return true;
}

// ————————————————————————————————————————————————————————————————
// 语句
// ————————————————————————————————————————————————————————————————

auto Emitter::expect_semicolon() -> bool {
    if (match(Tok::semicolon)) return true;
    return bail("语句缺少 ';'（或该语法不在子集内）");
}

auto Emitter::emit_block(bool& terminates) -> bool {
    if (!match(Tok::l_brace)) return bail("期望 '{'");
    scopes_.emplace_back();
    obj_scopes_.emplace_back();
    terminates = false;
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("块未闭合（缺少 '}'）");
        bool stmt_terminates = false;
        if (!emit_stmt(stmt_terminates)) return false;
        if (!emit_exn_check()) return false;
        terminates = terminates || stmt_terminates;
    }
    if (!match(Tok::r_brace)) return bail("块未闭合（缺少 '}'）");
    // 块退出：本层局部对象逆序析构（return 路径已在 emit_return 里提前析构，
    // 这里的指令位于 return 之后、不可达，但语法上合法）。
    {
        auto& entries = obj_scopes_.back();
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
        obj_scopes_.pop_back();
    }
    scopes_.pop_back();
    return true;
}

auto Emitter::emit_stmt(bool& terminates) -> bool {
    terminates = false;
    // 临时对象生命周期到语句结束：语句返回时自动逆序析构（被绑定接管的已被移除）。
    struct TempGuard {
        Emitter* self;
        std::size_t mark;
        ~TempGuard() { self->flush_stmt_temps(mark); }
    } temp_guard{this, stmt_temps_.size()};
    if (kind() == Tok::l_brace) return emit_block(terminates);
    if (match(Tok::semicolon)) return true;  // 空语句
    if (kind() == Tok::kw_while) return emit_while();
    if (kind() == Tok::kw_for) return emit_for();
    if (kind() == Tok::kw_if) return emit_if(terminates);
    if (kind() == Tok::kw_inspect) return emit_inspect(terminates);
    if (kind() == Tok::kw_return) return emit_return(terminates);
    if (kind() == Tok::kw_break) return emit_break_continue(true);
    if (kind() == Tok::kw_continue) return emit_break_continue(false);
    // 异常语句：发射器已具备 throw/try/catch 的骨架，但展开路径尚未与 AST 逐字节对齐
    // （见 docs/deviations.md），暂时整体回退到 AST 路径。
    if (kind() == Tok::identifier &&
        ((text() == "throw" && kind(1) == Tok::l_paren) ||
         (text() == "try" && kind(1) == Tok::l_brace) ||
         (text() == "rethrow" && kind(1) == Tok::l_paren))) {
        // 异常语句默认走直发（展开路径已与 AST 对拍）；`CUPEL_DIRECT_EXC=0` 可强制回退。
        static const bool exc_enabled = [] {
            const char* v = std::getenv("CUPEL_DIRECT_EXC");
            return v == nullptr || std::string_view{v} != "0";
        }();
        if (!exc_enabled) return bail("异常语句待后续阶段（交给 AST 路径）");
        if (text() == "throw") return emit_throw();
        if (text() == "try") return emit_try();
        return emit_rethrow();
    }
    // map 下标赋值：`m[key] = v` / `m[key] += d`。
    if (looks_like_map_assign()) return emit_map_assign();
    // 多值绑定：`(q, r) := f(...)`。
    if (looks_like_multi_bind()) return emit_multi_bind();
    // `static n: i64 = 0;`：模块级全局。
    if (kind() == Tok::identifier && text() == "static" && kind(1) == Tok::identifier &&
        kind(2) == Tok::colon) {
        return emit_static_decl();
    }
    if (kind() == Tok::identifier &&
        (kind(1) == Tok::colon_eq || kind(1) == Tok::colon || kind(1) == Tok::eq)) {
        return emit_binding();
    }
    // 成员链赋值：`a.x = v` / `a.x += v`（接收者必须是用户类型局部）。
    if (kind() == Tok::identifier &&
        (kind(1) == Tok::dot || kind(1) == Tok::dot_dot || kind(1) == Tok::arrow) &&
        kind(2) == Tok::identifier) {
        switch (kind(3)) {
            case Tok::eq:
            case Tok::plus_eq:
            case Tok::minus_eq:
            case Tok::star_eq:
            case Tok::slash_eq:
            case Tok::percent_eq:
                return emit_member_assign();
            default: break;
        }
    }
    // 复合赋值（`a += b` 等）：用户类型走 `operator@=` 成员函数。
    if (kind() == Tok::identifier) {
        switch (kind(1)) {
            case Tok::plus_eq:
            case Tok::minus_eq:
            case Tok::star_eq:
            case Tok::slash_eq:
            case Tok::percent_eq:
                return emit_compound_assign();
            default: break;
        }
    }
    // 表达式语句：值一律丢弃（AST 路径在语句位置也是丢弃）。
    ValueTy value{};
    if (!emit_expr(value, wasm::ValType::empty)) return false;
    if (!match(Tok::semicolon)) {
        // 块尾裸表达式是 cpp2 的"块值"语义（AST 路径把它当返回值），子集不实现。
        if (kind() == Tok::r_brace) return bail("块尾裸表达式（块值）不在子集内");
        return bail("语句缺少 ';'（或该语法不在子集内）");
    }
    if (value.type != wasm::ValType::empty) cb_.drop();
    return true;
}

auto Emitter::emit_exn_check() -> bool {
    if (!saw_exceptions_) return true;
    if (in_dtor_) return true;  // 析构是 noexcept：不传播、不提前 return
    if (!try_exit_stack_.empty()) {
        cb_.global_get(exn_flag_);
        open_if(wasm::ValType::empty);
        br_to(try_exit_stack_.back());
        close_block();
    } else {
        // 无 try 保护：未处理异常沿调用链返回；main 里未捕获 = 运行时错误（trap）。
        cb_.global_get(exn_flag_);
        open_if(wasm::ValType::empty);
        if (cur_fn_name_ == "main") {
            cb_.op(wasm::Op::unreachable);
        } else {
            const auto emit_zero = [&](wasm::ValType t) {
                if (t == wasm::ValType::i64) {
                    cb_.i64_const(0);
                } else if (t == wasm::ValType::f64) {
                    cb_.f64_const(0.0);
                } else if (t == wasm::ValType::i32) {
                    cb_.i32_const(0);
                }
            };
            for (const auto ot : fn_out_types_) emit_zero(ot);
            for (const auto mt : fn_multi_rets_) emit_zero(mt);
            emit_zero(fn_result_);
            restore_frame();
            cb_.return_();
        }
        close_block();
    }
    return true;
}

auto Emitter::emit_throw() -> bool {
    (void)take();  // throw
    if (!match(Tok::l_paren)) return bail("throw 必须写成 `throw(...)`");
    ValueTy v{};
    if (!emit_expr(v, wasm::ValType::empty)) return false;
    if (!match(Tok::r_paren)) return bail("throw 缺少 ')'");
    if (v.user_type != kNoSlot) {
        // 用户类型载荷：装箱到第三本账（`alloc_runtime`，§22.1）再拷贝对象，
        // 这样 throw 载荷箱与 AST 路径一样计入 `runtime_bytes`。
        const auto fn = host_index(HostFn::alloc_runtime);
        if (fn == kNoSlot) return bail("宿主导入 alloc_runtime 未登记");
        std::uint32_t src = v.temp_addr;
        if (src == kNoSlot) {
            src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
        } else {
            cb_.drop();
        }
        cb_.i32_const(static_cast<std::int32_t>(types_[v.user_type].size));
        cb_.call(fn);
        const auto box = alloc_local(wasm::ValType::i32);
        cb_.local_set(box);
        emit_copy_object(v.user_type, box, src);
        cb_.local_get(box);
        cb_.global_set(exn_payload_);
        cb_.i32_const(static_cast<std::int32_t>(v.user_type));
        cb_.global_set(exn_type_);
        take_stmt_temp(src);  // 原临时对象的内容已进箱，不再按语句临时析构
    } else if (v.is_str) {
        const auto h = alloc_local(wasm::ValType::i32);
        cb_.local_set(h);
        cb_.local_get(h);
        cb_.global_set(exn_payload_);
        cb_.i32_const(-2);
        cb_.global_set(exn_type_);
    } else if (v.type == wasm::ValType::i32 || v.type == wasm::ValType::i64) {
        if (v.type == wasm::ValType::i64) cb_.op(wasm::Op::i32_wrap_i64);
        const auto slot = alloc_local(wasm::ValType::i32);
        cb_.local_set(slot);
        cb_.local_get(slot);
        cb_.global_set(exn_payload_);
        cb_.i32_const(-1);
        cb_.global_set(exn_type_);
    } else {
        return bail("throw 载荷类型不在子集内（用户类型 / 字符串 / 整数）");
    }
    cb_.i32_const(1);
    cb_.global_set(exn_flag_);
    if (!match(Tok::semicolon)) return bail("throw 缺少 ';'");
    if (!try_obj_depth_.empty()) {
        // try 内：展开 try 块内的局部，然后跳到 catch 链（不离开函数）。
        flush_stmt_temps(0);
        destroy_scopes_to(try_obj_depth_.back());
        if (try_exit_stack_.empty()) return bail("内部错误：try 退出标签缺失");
        br_to(try_exit_stack_.back());
        return true;
    }
    // 无 try 保护：展开当前全部作用域；main 里未捕获 = 运行时错误（trap）。
    flush_stmt_temps(0);
    destroy_all_scopes();
    if (cur_fn_name_ == "main") {
        cb_.op(wasm::Op::unreachable);
        return true;
    }
    restore_frame();
    if (fn_result_ == wasm::ValType::i64) {
        cb_.i64_const(0);
    } else if (fn_result_ == wasm::ValType::f64) {
        cb_.f64_const(0.0);
    } else if (fn_result_ == wasm::ValType::i32) {
        cb_.i32_const(0);
    }
    cb_.return_();
    return true;
}

void Emitter::destroy_scopes_to(std::size_t depth) {
    // 只发析构指令并清空条目，保留作用域结构（catch 块/后续语句仍按原深度发射）。
    for (std::size_t i = obj_scopes_.size(); i > depth; --i) {
        auto& entries = obj_scopes_[i - 1];
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
        entries.clear();
    }
}

auto Emitter::emit_try() -> bool {
    (void)take();  // try
    if (kind() != Tok::l_brace) return bail("try 后面必须是 `{`");
    const auto phase = alloc_local(wasm::ValType::i32);
    open_block(wasm::ValType::empty);  // $after
    const auto after_label = open_labels_ - 1;
    open_block(wasm::ValType::empty);  // $try_end
    const auto try_end_label = open_labels_ - 1;
    try_exit_stack_.push_back(try_end_label);
    try_obj_depth_.push_back(obj_scopes_.size());
    cb_.i32_const(0);
    cb_.global_set(exn_flag_);
    cb_.i32_const(0);
    cb_.local_set(phase);
    bool tterm = false;
    if (!emit_block(tterm)) return false;
    cb_.i32_const(1);
    cb_.local_set(phase);
    try_exit_stack_.pop_back();
    try_obj_depth_.pop_back();
    close_block();  // $try_end
    cb_.local_get(phase);
    open_if(wasm::ValType::empty);
    br_to(after_label);
    close_block();
    // catch 链：按书写顺序匹配异常类型；`catch(_)` 兜底。
    while (kind() == Tok::identifier && text() == "catch" && kind(1) == Tok::l_paren) {
        (void)take();  // catch
        (void)take();  // '('
        bool has_var = false;
        std::string var_name{};
        std::uint32_t catch_user = kNoSlot;
        bool catch_i64 = false;
        bool catch_str = false;
        if (kind() == Tok::identifier && text() == "_") {
            (void)take();  // catch(_)：兜底，不绑定变量
        } else if (kind() == Tok::identifier) {
            has_var = true;
            var_name = std::string{text()};
            (void)take();
            if (!match(Tok::colon)) return bail("catch 缺少 ':'");
            if (at_std_string_type()) {
                if (!match_std_string_type()) return bail("catch 的字符串类型解析失败");
                catch_str = true;
            } else if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
                       kind(2) == Tok::identifier && text(2) == "error") {
                (void)take();
                (void)take();
                (void)take();
                catch_user = ensure_error_type();
            } else if (kind() == Tok::identifier) {
                catch_user = type_index_of_name(text());
                if (catch_user == kNoSlot) {
                    return bail("catch 类型名不是已声明的用户值类型（顺序敏感）");
                }
                (void)take();
            } else if (kind() == Tok::kw_i64) {
                catch_i64 = true;
                (void)take();
            } else {
                return bail("catch 类型不在子集内");
            }
        } else {
            return bail("catch 形态必须是 `catch(e: T)` 或 `catch(_)`");
        }
        if (!match(Tok::r_paren)) return bail("catch 缺少 ')'");
        if (kind() != Tok::l_brace) return bail("catch 后面必须是 `{`");
        if (has_var) {
            cb_.global_get(exn_type_);
            if (catch_user != kNoSlot) {
                cb_.i32_const(static_cast<std::int32_t>(catch_user));
            } else if (catch_i64) {
                cb_.i32_const(-1);
            } else {
                cb_.i32_const(-2);  // 字符串载荷
            }
            cb_.op(wasm::Op::i32_eq);
            open_if(wasm::ValType::empty);
        }
        cb_.i32_const(0);
        cb_.global_set(exn_flag_);
        if (kind() != Tok::l_brace) return bail("catch 后面必须是 `{`");
        (void)take();
        scopes_.emplace_back();
        obj_scopes_.emplace_back();
        if (has_var) {
            const auto payload = alloc_local(wasm::ValType::i32);
            cb_.global_get(exn_payload_);
            cb_.local_set(payload);
            Binding b{payload, wasm::ValType::i32};
            b.user_type = catch_user;
            b.is_str = (catch_user == kNoSlot && !catch_i64);
            b.readonly_object = (catch_user != kNoSlot);
            if (catch_user != kNoSlot) {
                // catch 变量自己也有清理责任：handler 结束析构（§23.4）。
                const auto live = alloc_local(wasm::ValType::i32);
                cb_.i32_const(1);
                cb_.local_set(live);
                b.live_local = live;
                obj_scopes_.back().push_back(ObjEntry{payload, live, catch_user});
            }
            declare_name(var_name, b);
        }
        bool cterm = false;
        while (!failed() && kind() != Tok::r_brace) {
            if (at_end()) return bail("catch 块未闭合（缺少 '}'）");
            bool st = false;
            if (!emit_stmt(st)) return false;
            if (!emit_exn_check()) return false;
            cterm = cterm || st;
        }
        if (!match(Tok::r_brace)) return bail("catch 块未闭合（缺少 '}'）");
        {
            auto& entries = obj_scopes_.back();
            for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
            obj_scopes_.pop_back();
        }
        scopes_.pop_back();
        br_to(after_label);
        if (has_var) close_block();  // 类型匹配的 if
    }
    close_block();  // $after
    return true;
}

auto Emitter::emit_rethrow() -> bool {
    (void)take();  // rethrow
    if (!match(Tok::l_paren)) return bail("rethrow 必须写成 `rethrow()`");
    if (!match(Tok::r_paren)) return bail("rethrow() 不接受实参");
    if (!match(Tok::semicolon)) return bail("rethrow 缺少 ';'");
    cb_.i32_const(1);
    cb_.global_set(exn_flag_);
    flush_stmt_temps(0);
    destroy_all_scopes();
    restore_frame();
    if (fn_result_ == wasm::ValType::i64) {
        cb_.i64_const(0);
    } else if (fn_result_ == wasm::ValType::f64) {
        cb_.f64_const(0.0);
    } else if (fn_result_ == wasm::ValType::i32) {
        cb_.i32_const(0);
    }
    cb_.return_();
    return true;
}

auto Emitter::scan_fat_arrow() -> bool {
    if (!match(Tok::fat_arrow)) return bail("inspect 分支缺少 `=>`");
    return true;
}

auto Emitter::skip_balanced_brace() -> bool {
    if (kind() != Tok::l_brace) return bail("inspect 分支体缺少 '{'");
    std::size_t i = cur_;
    if (!skip_balanced(i, Tok::l_brace, Tok::r_brace)) {
        return bail("inspect 分支体未闭合（缺少 '}'）");
    }
    cur_ = i;
    return true;
}

auto Emitter::signature_types_known() -> bool {
    // cur_ 停在名字上；从名字之后扫 `( ... )` 与 `-> T`。
    std::size_t i = cur_ + 1;
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    if (i > last || toks()[i].kind != Tok::colon) return true;
    ++i;
    if (i > last || toks()[i].kind != Tok::l_paren) return true;
    int depth = 0;
    bool check_name = true;
    while (i <= last) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_paren) {
            ++depth;
            ++i;
            check_name = false;
            continue;
        }
        if (k == Tok::r_paren) {
            --depth;
            ++i;
            if (depth == 0) break;
            check_name = false;
            continue;
        }
        if (k == Tok::comma) {
            check_name = false;
            ++i;
            continue;
        }
        if (k == Tok::colon && depth == 1) {
            // 形参类型：`名字: 类型名`
            check_name = false;
            ++i;
            if (i > last) return true;
            if (toks()[i].kind == Tok::identifier) {
                const auto tn = ts_.text_of(toks()[i]);
                if (!alias_types_.contains(std::string{tn}) && type_index_of_name(tn) == kNoSlot &&
                    tn != "std") {
                    return false;
                }
            }
            continue;
        }
        ++i;
        check_name = false;
    }
    return true;
}

auto Emitter::skip_function_decl() -> bool {
    // 从名字之后扫描到 body 体结束（`{ ... }` 或 `;`）。
    std::size_t i = cur_ + 1;
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    if (i <= last && toks()[i].kind == Tok::colon) ++i;  // 跳过 `:`
    if (i > last || toks()[i].kind != Tok::l_paren) return bail("函数声明缺少 '('");
    if (!skip_balanced(i, Tok::l_paren, Tok::r_paren)) return bail("函数签名未闭合");
    // 返回类型 + requires + `=`
    while (i <= last) {
        if (toks()[i].kind == Tok::l_brace) {
            if (!skip_balanced(i, Tok::l_brace, Tok::r_brace)) return false;
            cur_ = i;
            return true;
        }
        if (toks()[i].kind == Tok::semicolon) {
            cur_ = i + 1;
            return true;
        }
        if (toks()[i].kind == Tok::eof) break;
        ++i;
    }
    return bail("函数体未闭合");
}

auto Emitter::emit_inspect(bool& terminates) -> bool {
    (void)take();  // inspect
    if (!match(Tok::l_paren)) return bail("inspect 缺少 '('");
    ValueTy subject{};
    if (!emit_expr(subject, wasm::ValType::empty)) return false;
    if (!match(Tok::r_paren)) return bail("inspect 缺少 ')'");
    const auto subj = alloc_local(subject.type == wasm::ValType::empty ? wasm::ValType::i32
                                                                       : subject.type);
    cb_.local_set(subj);
    if (!match(Tok::l_brace)) return bail("inspect 缺少 '{'");
    bool opened = false;
    bool has_wild = false;
    bool terminated = false;
    while (!failed() && kind() != Tok::r_brace) {
        if (!match(Tok::kw_is)) return bail("inspect 分支必须以 `is` 开头");
        // 模式 1：`is _`（兜底）。
        if (kind() == Tok::identifier && text() == "_") {
            (void)take();
            if (!scan_fat_arrow()) return false;
            has_wild = true;
            if (opened) cb_.else_();
            if (!emit_block(terminated)) return false;
            continue;
        }
        // 模式 2：类型名（静态判定）。
        if (kind() == Tok::identifier) {
            const auto tname = text();
            (void)take();
            const auto ti = type_index_of_name(tname);
            if (!scan_fat_arrow()) return false;
            if (subject.is_ptr ||
                (subject.user_type != kNoSlot && types_[subject.user_type].is_interface)) {
                // 运行时类型判定：读接口子对象头的 type_id（offset 0），与实现类型下标比较。
                if (ti == kNoSlot) {
                    return bail("接口的运行时 inspect 目标类型未声明（顺序敏感）");
                }
                cb_.local_get(subj);
                cb_.load(wasm::Op::i32_load, 2, 0);
                {
                    const auto vt = vtable_addr_.find(ti);
                    cb_.i32_const(static_cast<std::int32_t>(
                        vt != vtable_addr_.end() ? vt->second : 0));
                }
                cb_.op(wasm::Op::i32_eq);
                open_if(wasm::ValType::empty);
                opened = true;
                if (!emit_block(terminated)) return false;
                continue;
            }
            if (ti != kNoSlot && subject.user_type == ti) {
                if (!emit_block(terminated)) return false;
                // 静态命中：后续分支不可达，逐个跳过 `is 模式 => { ... }`。
                while (kind() != Tok::r_brace) {
                    if (!match(Tok::kw_is)) return bail("inspect 分支必须以 `is` 开头");
                    if (kind() == Tok::identifier || kind() == Tok::int_lit ||
                        kind() == Tok::float_lit || kind() == Tok::string_lit) {
                        (void)take();
                    } else {
                        return bail("inspect 模式形态不在子集内");
                    }
                    if (!scan_fat_arrow()) return false;
                    if (!skip_balanced_brace()) return false;
                }
                break;
            }
            // 静态不匹配：跳过块体。
            if (!skip_balanced_brace()) return false;
            continue;
        }
        // 模式 3：字面量。
        ValueTy pat{};
        if (!emit_expr(pat, subject.type)) return false;
        if (!coerce(pat, subject.type)) return false;
        const auto pl = alloc_local(pat.type);
        cb_.local_set(pl);
        const auto eq = (subject.type == wasm::ValType::i64)   ? wasm::Op::i64_eq
                        : (subject.type == wasm::ValType::f64) ? wasm::Op::f64_eq
                                                               : wasm::Op::i32_eq;
        if (!opened) {
            cb_.local_get(subj);
            cb_.local_get(pl);
            cb_.op(eq);
            open_if(wasm::ValType::empty);
            opened = true;
        } else {
            cb_.else_();
            cb_.local_get(subj);
            cb_.local_get(pl);
            cb_.op(eq);
            open_if(wasm::ValType::empty);
        }
        if (!scan_fat_arrow()) return false;
        if (!emit_block(terminated)) return false;
    }
    if (has_wild) {
        if (opened) close_block();  // 兜底 else（有 if 链时）
    } else if (opened) {
        cb_.else_();
        close_block();
    }
    if (!match(Tok::r_brace)) return bail("inspect 体未闭合（缺少 '}'）");
    terminates = false;
    return true;
}

auto Emitter::emit_elif(bool& terminates) -> bool {
    (void)take();  // elif
    ValueTy cond{};
    if (!emit_expr(cond, wasm::ValType::i32)) return false;
    if (cond.is_str || !is_bool_like(cond.type)) return bail("elif 条件必须是 bool/i32");
    open_if(wasm::ValType::empty);
    bool then_terminates = false;
    if (!emit_block(then_terminates)) return false;
    bool else_terminates = false;
    bool has_else = false;
    if (kind() == Tok::kw_elif) {
        has_else = true;
        cb_.else_();
        if (!emit_elif(else_terminates)) return false;
    } else if (match(Tok::kw_else)) {
        has_else = true;
        cb_.else_();
        if (kind() == Tok::kw_if) {
            if (!emit_if(else_terminates)) return false;
        } else if (!emit_block(else_terminates)) {
            return false;
        }
    }
    close_block();
    terminates = has_else && then_terminates && else_terminates;
    return true;
}

auto Emitter::emit_if(bool& terminates) -> bool {
    (void)take();  // if
    ValueTy cond{};
    if (!emit_expr(cond, wasm::ValType::i32)) return false;
    if (cond.is_str || !is_bool_like(cond.type)) return bail("if 条件必须是 bool/i32");
    open_if(wasm::ValType::empty);
    bool then_terminates = false;
    if (!emit_block(then_terminates)) return false;
    bool else_terminates = false;
    bool has_else = false;
    if (kind() == Tok::kw_elif) {
        has_else = true;
        cb_.else_();
        if (!emit_elif(else_terminates)) return false;
    }
    if (has_else) {
        // elif 已吃掉 else 分支。
    } else if (match(Tok::kw_else)) {
        has_else = true;
        cb_.else_();
        if (kind() == Tok::kw_if) {
            if (!emit_if(else_terminates)) return false;
        } else if (!emit_block(else_terminates)) {
            return false;
        }
    }
    close_block();
    terminates = has_else && then_terminates && else_terminates;
    return true;
}

auto Emitter::emit_while() -> bool {
    (void)take();  // while
    open_block(wasm::ValType::empty);
    const auto exit_label = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto loop_label = open_labels_ - 1;
    loops_.push_back(LoopCtx{exit_label, loop_label, obj_scopes_.size()});
    ValueTy cond{};
    if (!emit_expr(cond, wasm::ValType::i32)) return false;
    if (cond.is_str || !is_bool_like(cond.type)) return bail("while 条件必须是 bool/i32");
    cb_.op(wasm::Op::i32_eqz);
    cb_.br_if(1);  // 条件为假 → 跳出退出块（深度 1 = 退出块）
    bool body_terminates = false;
    if (!emit_block(body_terminates)) return false;
    loops_.pop_back();
    cb_.br(0);  // 回到循环头重新求条件
    close_block();  // loop
    close_block();  // block
    return true;
}

void Emitter::emit_contract_message(std::string_view prefix) {
    const auto begin = host_index(HostFn::out_begin);
    const auto nl_fn = host_index(HostFn::print_nl);
    const auto end_fn = host_index(HostFn::out_end);
    if (begin == kNoSlot || nl_fn == kNoSlot || end_fn == kNoSlot) return;
    cb_.call(begin);
    emit_print_str(std::string{prefix} + std::string{cur_fn_name_});
    cb_.call(nl_fn);
    cb_.call(end_fn);
}

auto Emitter::emit_pre_checks() -> bool {
    for (const auto& [start, end] : pre_clauses_) {
        const auto saved = cur_;
        cur_ = start;
        ValueTy cond{};
        if (!emit_expr(cond, wasm::ValType::empty)) return false;
        if (cond.is_str || !is_bool_like(cond.type) || cond.type != wasm::ValType::i32) {
            return bail("契约条件必须是 bool（交给 AST 报 E_SEMA_02xx）");
        }
        if (!coerce(cond, wasm::ValType::i32)) return false;
        cur_ = saved;
        cb_.op(wasm::Op::i32_eqz);
        open_if(wasm::ValType::empty);
        emit_contract_message("contract pre violated: ");
        cb_.op(wasm::Op::unreachable);
        close_block();
        (void)end;
    }
    return true;
}

auto Emitter::emit_post_checks(const Binding& ret) -> bool {
    for (const auto& pc : post_clauses_) {
        scopes_.emplace_back();
        declare_name(pc.name, ret);
        const auto saved = cur_;
        cur_ = pc.start;
        ValueTy cond{};
        if (!emit_expr(cond, wasm::ValType::empty)) return false;
        if (cond.is_str || !is_bool_like(cond.type) || cond.type != wasm::ValType::i32) {
            return bail("契约条件必须是 bool（交给 AST 报 E_SEMA_02xx）");
        }
        if (!coerce(cond, wasm::ValType::i32)) return false;
        cur_ = saved;
        scopes_.pop_back();
        cb_.op(wasm::Op::i32_eqz);
        open_if(wasm::ValType::empty);
        emit_contract_message("contract post violated: ");
        cb_.op(wasm::Op::unreachable);
        close_block();
    }
    return true;
}

auto Emitter::emit_range_for() -> bool {
    ValueTy range{};
    if (!emit_expr(range, wasm::ValType::empty)) return false;
    if (!(kind() == Tok::identifier && text() == "do")) return bail("for 缺少 `do (v)`");
    (void)take();
    if (!match(Tok::l_paren)) return bail("for 缺少 `do (v)` 的 '('");
    if (kind() != Tok::identifier) return bail("for 的循环变量必须是标识符");
    const auto var_name = text();
    (void)take();
    if (!match(Tok::r_paren)) return bail("for 缺少 `do (v)` 的 ')'");
    if (!match(Tok::l_brace)) return bail("for 的循环体必须是 `{ ... }`");
    const auto container = alloc_local(wasm::ValType::i32);
    cb_.local_set(container);
    const auto idx = alloc_local(wasm::ValType::i32);
    const auto len = alloc_local(wasm::ValType::i32);
    if (range.vec.has_value()) {
        cb_.local_get(container);
        cb_.load(wasm::Op::i32_load, 2, 4);
        cb_.local_set(len);
    } else if (range.map.has_value()) {
        cb_.local_get(container);
        const auto fn = host_index(range.map->is_set ? HostFn::set_size : HostFn::map_size);
        if (fn == kNoSlot) return bail("宿主导入 map_size/set_size 未登记");
        cb_.call(fn);
        cb_.local_set(len);
    } else {
        return bail("range-for 只支持 vector / map / set");
    }
    cb_.i32_const(0);
    cb_.local_set(idx);
    open_block(wasm::ValType::empty);
    const auto exit_label = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto loop_label = open_labels_ - 1;
    cb_.local_get(idx);
    cb_.local_get(len);
    cb_.op(wasm::Op::i32_ge_s);
    cb_.br_if(open_labels_ - 1 - exit_label);
    scopes_.emplace_back();
    obj_scopes_.emplace_back();
    if (range.vec.has_value()) {
        const auto& vi = *range.vec;
        const auto esize = static_cast<std::int32_t>(vi.elem_size);
        const auto addr = alloc_local(wasm::ValType::i32);
        cb_.local_get(container);
        cb_.load(wasm::Op::i32_load, 2, 0);
        cb_.local_get(idx);
        cb_.i32_const(esize);
        cb_.op(wasm::Op::i32_mul);
        cb_.op(wasm::Op::i32_add);
        cb_.local_set(addr);
        if (vi.elem_user != kNoSlot) {
            Binding b{addr, wasm::ValType::i32};
            b.user_type = vi.elem_user;
            b.readonly_object = true;  // 迭代变量借用元素
            declare_name(var_name, b);
        } else if (vi.elem_is_str) {
            const auto h = alloc_local(wasm::ValType::i32);
            cb_.local_get(addr);
            cb_.load(wasm::Op::i32_load, 2, 0);
            cb_.local_set(h);
            Binding b{h, wasm::ValType::i32};
            b.is_str = true;
            declare_name(var_name, b);
        } else {
            const auto v = alloc_local(vi.elem_type);
            cb_.local_get(addr);
            cb_.load(scalar_load_op(vi.elem_is_bool, vi.elem_type, vi.elem_size),
                     log2_of_width(vi.elem_size), 0);
            cb_.local_set(v);
            Binding b{v, vi.elem_type};
            b.is_bool = vi.elem_is_bool;
            declare_name(var_name, b);
        }
    } else {
        const auto& mi = *range.map;
        if (mi.is_set) {
            const auto v = alloc_local(wasm::ValType::i64);
            cb_.local_get(container);
            cb_.local_get(idx);
            const auto fn = host_index(HostFn::set_value_at);
            if (fn == kNoSlot) return bail("宿主导入 set_value_at 未登记");
            cb_.call(fn);
            cb_.local_set(v);
            Binding b{v, wasm::ValType::i64};
            declare_name(var_name, b);
        } else {
            const auto key = alloc_local(wasm::ValType::i32);
            const auto val = alloc_local(wasm::ValType::i64);
            const auto kf = host_index(HostFn::map_key_at);
            const auto vf = host_index(HostFn::map_val_at);
            if (kf == kNoSlot || vf == kNoSlot) return bail("宿主导入 map_key_at/map_val_at 未登记");
            cb_.local_get(container);
            cb_.local_get(idx);
            cb_.call(kf);
            cb_.local_set(key);
            cb_.local_get(container);
            cb_.local_get(idx);
            cb_.call(vf);
            cb_.local_set(val);
            const auto pt = ensure_pair_type();
            const auto addr = alloc_raw_slot(16, 8);
            emit_zero_init(pt, addr);
            cb_.local_get(addr);
            cb_.local_get(key);
            cb_.load(wasm::Op::i32_store, 2, 0);
            cb_.local_get(addr);
            cb_.local_get(val);
            cb_.load(wasm::Op::i64_store, 3, 8);
            Binding b{addr, wasm::ValType::i32};
            b.user_type = pt;
            b.readonly_object = true;
            declare_name(var_name, b);
        }
    }
    loops_.push_back(LoopCtx{exit_label, loop_label, obj_scopes_.size() - 1});
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("块未闭合（缺少 '}'）");
        bool stmt_terminates = false;
        if (!emit_stmt(stmt_terminates)) return false;
    }
    if (!match(Tok::r_brace)) return bail("块未闭合（缺少 '}'）");
    {
        auto& entries = obj_scopes_.back();
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
        obj_scopes_.pop_back();
    }
    scopes_.pop_back();
    loops_.pop_back();
    cb_.local_get(idx);
    cb_.i32_const(1);
    cb_.op(wasm::Op::i32_add);
    cb_.local_set(idx);
    br_to(loop_label);
    close_block();  // loop
    close_block();  // 退出块
    return true;
}

auto Emitter::emit_for() -> bool {
    (void)take();  // for
    // range-for：`for <expr> do (v)`；数字 for：`for <起点> ..< <终点> do (i)`。
    const bool numeric = (kind() == Tok::int_lit) ||
                         (kind() == Tok::identifier && kind(1) == Tok::dot_dot);
    if (!numeric) return emit_range_for();
    // `for <起点> ..< <终点> do (i) { ... }`（起点只允许单个记号，与解析器同一约束）。
    const Token start_tok = at();
    wasm::ValType counter_type = wasm::ValType::empty;
    if (start_tok.kind == Tok::int_lit) {
        std::int64_t value = 0;
        if (syntax::parse_int_literal(ts_.text_of(start_tok), value) != ErrCode::none) {
            return bail("for 起点字面量无法解析");
        }
        (void)take();
        if (value >= std::numeric_limits<std::int32_t>::min() &&
            value <= std::numeric_limits<std::int32_t>::max()) {
            cb_.i32_const(static_cast<std::int32_t>(value));
            counter_type = wasm::ValType::i32;
        } else {
            cb_.i64_const(value);
            counter_type = wasm::ValType::i64;
        }
    } else if (start_tok.kind == Tok::identifier) {
        const Binding* binding = lookup_local(ts_.text_of(start_tok));
        if (binding == nullptr) return bail("for 起点必须是已声明的整型局部变量或字面量");
        if (binding->type != wasm::ValType::i32 && binding->type != wasm::ValType::i64) {
            return bail("for 起点必须是整数类型");
        }
        (void)take();
        cb_.local_get(binding->index);
        counter_type = binding->type;
    } else {
        return bail("for 起点必须是单个记号（子集约束）");
    }
    if (!match(Tok::dot_dot)) return bail("for 只支持 `0 ..< n` / `0 ..= n` 整数范围");
    bool inclusive = false;
    if (match(Tok::lt)) {
        inclusive = false;
    } else if (match(Tok::eq)) {
        inclusive = true;
    } else {
        return bail("for 只支持 `0 ..< n` / `0 ..= n` 整数范围");
    }
    // 循环变量：起点先存进一个隐藏局部（`continue` 之后仍要自增）。
    const auto counter = alloc_local(counter_type);
    cb_.local_set(counter);

    // 终点只求值一次（§容器门禁：`for 0 ..< side()` 的 side() 必须只跑一次）。
    ValueTy end_value{};
    if (!emit_expr(end_value, counter_type)) return false;
    if (!coerce(end_value, counter_type)) return false;
    const auto end_local = alloc_local(counter_type);
    cb_.local_set(end_local);
    open_block(wasm::ValType::empty);  // 退出块
    const auto exit_label = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto loop_label = open_labels_ - 1;
    // 条件：counter < end（或 <=）。
    cb_.local_get(counter);
    cb_.local_get(end_local);
    cb_.op(counter_type == wasm::ValType::i32
               ? (inclusive ? wasm::Op::i32_le_s : wasm::Op::i32_lt_s)
               : (inclusive ? wasm::Op::i64_le_s : wasm::Op::i64_lt_s));
    cb_.op(wasm::Op::i32_eqz);
    cb_.br_if(1);  // 越界 → 退出

    if (!(kind() == Tok::identifier && text() == "do")) return bail("for 缺少 `do (i)`");
    (void)take();  // do
    if (!match(Tok::l_paren)) return bail("for 缺少 `do (i)` 的 '('");
    if (kind() != Tok::identifier) return bail("for 的循环变量必须是标识符");
    const auto var_name = text();
    (void)take();
    if (!match(Tok::r_paren)) return bail("for 缺少 `do (i)` 的 ')'");

    // 循环体块：`continue` 跳到它的 end（= 先做自增再回循环头）。
    if (!match(Tok::l_brace)) return bail("for 的循环体必须是 `{ ... }`");
    open_block(wasm::ValType::empty);
    const auto continue_label = open_labels_ - 1;
    loops_.push_back(LoopCtx{exit_label, continue_label, obj_scopes_.size()});
    scopes_.emplace_back();
    obj_scopes_.emplace_back();
    declare_name(var_name, Binding{counter, counter_type});
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("块未闭合（缺少 '}'）");
        bool stmt_terminates = false;
        if (!emit_stmt(stmt_terminates)) return false;
    }
    if (!match(Tok::r_brace)) return bail("块未闭合（缺少 '}'）");
    {
        auto& entries = obj_scopes_.back();
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
        obj_scopes_.pop_back();
    }
    scopes_.pop_back();
    loops_.pop_back();
    close_block();  // 循环体块
    cb_.local_get(counter);
    if (counter_type == wasm::ValType::i32) {
        cb_.i32_const(1);
        cb_.op(wasm::Op::i32_add);
    } else {
        cb_.i64_const(1);
        cb_.op(wasm::Op::i64_add);
    }
    cb_.local_set(counter);
    cb_.br(0);
    close_block();  // loop
    close_block();  // 退出块
    (void)loop_label;
    return true;
}

auto Emitter::emit_return(bool& terminates) -> bool {
    (void)take();  // return
    if (!fn_multi_rets_.empty()) {
        // `return (e1, e2);`：按声明顺序压栈（wasm 多值返回）。
        if (kind() == Tok::semicolon) return bail("多值返回不能是 `return;`");
        if (!match(Tok::l_paren)) return bail("多值返回必须是 `return (e1, e2);`");
        std::size_t idx = 0;
        for (;;) {
            if (idx >= fn_multi_rets_.size()) return bail("多值返回的个数多于声明");
            ValueTy v{};
            if (!emit_expr(v, fn_multi_rets_[idx])) return false;
            if (v.user_type != kNoSlot) return bail("多值返回只支持标量");
            if (!coerce(v, fn_multi_rets_[idx])) return false;
            if (v.type != fn_multi_rets_[idx]) return bail("多值返回的类型与声明不一致");
            ++idx;
            if (match(Tok::comma)) continue;
            break;
        }
        if (idx != fn_multi_rets_.size()) return bail("多值返回的个数少于声明");
        if (!match(Tok::r_paren)) return bail("多值返回缺少 ')'");
        if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.return_();
        terminates = true;
        return true;
    }
    // 统一的离开序列：返回表达式求值 → 接管被返回的临时对象 → 逆序析构其余临时对象
    // → 逆序析构全部作用域的局部对象 → 恢复帧指针 → return。
    if (fn_ret_expected_ != kNoSlot) {
        if (kind() == Tok::semicolon) return bail("expected 返回值不能是 `return;`");
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::empty)) return false;
        std::uint32_t obj = kNoSlot;
        if (!emit_expected_return(value, obj)) return false;
        emit_sret_store(fn_ret_expected_, obj);
        take_stmt_temp(obj);
        if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.return_();
        terminates = true;
        return true;
    }
    if (fn_ret_user_ != kNoSlot) {
        if (kind() == Tok::semicolon) return bail("用户类型返回值不能是 `return;`");
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::i32)) return false;
        if (value.user_type != fn_ret_user_) {
            return bail("return 表达式的用户类型与函数返回类型不一致");
        }
        const auto src = alloc_local(wasm::ValType::i32);
        cb_.local_set(src);
        emit_sret_store(fn_ret_user_, src);
        {
            Binding rb{src, wasm::ValType::i32};
            rb.user_type = fn_ret_user_;
            if (!emit_post_checks(rb)) return false;
        }
        take_stmt_temp(src);  // 被返回的临时对象交给 sret 副本，不再析构
        if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.return_();
        terminates = true;
        return true;
    }
    if (fn_ret_vec_.has_value()) {
        // 容器返回：12 字节头写回 sret 目的地址（与 AST 路径的按值返回同构）。
        if (kind() == Tok::semicolon) return bail("容器返回值不能是 `return;`");
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::empty)) return false;
        if (!value.vec.has_value()) return bail("return 表达式的容器类型与函数返回类型不一致");
        const auto src = alloc_local(wasm::ValType::i32);
        cb_.local_set(src);
        const auto copy_fn = host_index(HostFn::mem_copy);
        if (copy_fn == kNoSlot) return bail("宿主导入 mem_copy 未登记");
        if (sret_slot_ == kNoSlot) return bail("内部错误：容器 sret 目的地址缺失");
        cb_.local_get(sret_slot_);
        cb_.local_get(src);
        cb_.i32_const(12);
        cb_.call(copy_fn);
        {
            Binding rb{src, wasm::ValType::i32};
            rb.vec = fn_ret_vec_;
            if (!emit_post_checks(rb)) return false;
        }
        take_stmt_temp(src);
        if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.return_();
        terminates = true;
        return true;
    }
    if (fn_ret_map_.has_value()) {
        if (kind() == Tok::semicolon) return bail("map/set 返回值不能是 `return;`");
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::i32)) return false;
        if (!value.map.has_value()) return bail("return 表达式的容器类型与函数返回类型不一致");
        const auto h = alloc_local(wasm::ValType::i32);
        cb_.local_set(h);
        {
            Binding rb{h, wasm::ValType::i32};
            rb.map = fn_ret_map_;
            if (!emit_post_checks(rb)) return false;
        }
        if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.local_get(h);
        cb_.return_();
        terminates = true;
        return true;
    }
    if (match(Tok::semicolon)) {
        if (fn_result_ != wasm::ValType::empty) return bail("值函数里的 `return;` 不在子集内");
        flush_stmt_temps(0);
        destroy_all_scopes();
        restore_frame();
        cb_.return_();
        terminates = true;
        return true;
    }
    if (paren_has_top_level_comma()) return bail("多值返回不在子集内");
    ValueTy value{};
    if (!emit_expr(value, fn_result_)) return false;
    if (fn_result_ == wasm::ValType::empty) {
        return bail("void 函数里 `return expr;` 不在子集内");
    }
    if (value.user_type != kNoSlot) return bail("用户类型值不能作为标量返回值");
    if (!coerce(value, fn_result_)) return false;
    if (value.type != fn_result_) return bail("返回表达式类型与声明不一致");
    if (!post_clauses_.empty()) {
        const auto rslot = alloc_local(fn_result_);
        cb_.local_set(rslot);
        Binding rb{rslot, fn_result_};
        rb.is_bool = value.is_bool;
        rb.is_str = value.is_str;
        if (!emit_post_checks(rb)) return false;
        cb_.local_get(rslot);
    }
    if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
    flush_stmt_temps(0);
    destroy_all_scopes();
    restore_frame();
    cb_.return_();
    terminates = true;
    return true;
}

auto Emitter::emit_binding() -> bool {
    const Token name_tok = take();
    const auto name = ts_.text_of(name_tok);
    if (match(Tok::colon_eq)) {
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::empty)) return false;
        if (value.type == wasm::ValType::empty) return bail("绑定到 void 表达式");
        if (value.multi.size() > 1) {
            return bail("多值返回只能用于 `(a, b) := f(...)` 解包（交给 AST 报 E_LOW_0300）");
        }
        if (value.is_file) {
            const auto h = alloc_local(wasm::ValType::i32);
            cb_.local_set(h);
            Binding binding{h, wasm::ValType::i32};
            binding.is_file = true;
            declare_name(name, binding);
            return expect_semicolon();
        }
        if (value.is_mutex || value.is_lock) {
            const auto h = alloc_local(wasm::ValType::i32);
            cb_.local_set(h);
            Binding binding{h, wasm::ValType::i32};
            binding.is_mutex = value.is_mutex;
            binding.is_lock = value.is_lock;
            if (value.is_lock && !obj_scopes_.empty()) {
                ObjEntry entry{h, kNoSlot, kNoSlot, std::nullopt};
                entry.is_lock = true;
                obj_scopes_.back().push_back(entry);
            }
            declare_name(name, binding);
            return expect_semicolon();
        }
        if (value.map.has_value()) {
            if (!value.fresh) return bail("map/set 的拷贝不在直发子集内（交给 AST 路径）");
            const auto h = alloc_local(wasm::ValType::i32);
            cb_.local_set(h);
            Binding binding{h, wasm::ValType::i32};
            binding.map = value.map;
            declare_name(name, binding);
            return expect_semicolon();
        }
        if (value.vec.has_value()) {
            if (!value.fresh) return bail("vector 的拷贝不在直发子集内（交给 AST 路径）");
            const auto src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
            Binding binding{src, wasm::ValType::i32};
            binding.vec = value.vec;
            const auto live = alloc_local(wasm::ValType::i32);
            cb_.i32_const(1);
            cb_.local_set(live);
            binding.live_local = live;
            if (!obj_scopes_.empty()) {
                obj_scopes_.back().push_back(ObjEntry{src, live, kNoSlot, value.vec});
            }
            declare_name(name, binding);
            return expect_semicolon();
        }
        if (value.user_type != kNoSlot) {
            std::uint32_t obj = kNoSlot;
            if (value.fresh && value.temp_addr != kNoSlot) {
                obj = value.temp_addr;
                cb_.drop();  // 栈上的地址值不再需要
                take_stmt_temp(obj);
            } else {
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                if (value.fresh) {
                    obj = src;
                } else {
                    obj = alloc_object_slot(value.user_type);
                    emit_copy_value(value.user_type, obj, src);
                }
            }
            Binding binding{obj, wasm::ValType::i32};
            binding.user_type = value.user_type;
            if (type_needs_dtor(value.user_type)) {
                const auto live = alloc_local(wasm::ValType::i32);
                cb_.i32_const(1);
                cb_.local_set(live);
                binding.live_local = live;
                if (!obj_scopes_.empty()) {
                    obj_scopes_.back().push_back(ObjEntry{obj, live, value.user_type});
                }
            }
            declare_name(name, binding);
            return expect_semicolon();
        }
        const auto index = alloc_local(value.type);
        cb_.local_set(index);
        Binding binding{index, value.type};
        binding.is_str = value.is_str;
        binding.is_bool = value.is_bool;
        binding.is_enum = value.is_enum;
        binding.enum_type = value.enum_type;
        binding.host_class = value.host_class;
        declare_name(name, binding);
        return expect_semicolon();
    }
    if (match(Tok::colon)) {
        // `sh: std::unique_ptr<Shape> = std::make_unique<Circle>();`
        if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
            kind(2) == Tok::identifier && text(2) == "unique_ptr") {
            (void)take();
            (void)take();
            (void)take();
            if (!match(Tok::lt)) return bail("unique_ptr 缺少 '<'");
            if (kind() != Tok::identifier) return bail("unique_ptr 的元素类型必须是用户类型");
            const auto ut = type_index_of_name(text());
            if (ut == kNoSlot) return bail("unique_ptr 的元素类型未声明（顺序敏感）");
            (void)take();
            if (!consume_type_gt()) return bail("unique_ptr 缺少 '>'");
            if (!match(Tok::eq)) return bail("unique_ptr 声明缺少 '='");
            ValueTy v{};
            if (!emit_expr(v, wasm::ValType::i32)) return false;
            if (v.user_type == kNoSlot) return bail("unique_ptr 的初值必须是 make_unique/new");
            const auto l = alloc_local(wasm::ValType::i32);
            cb_.local_set(l);
            Binding b{l, wasm::ValType::i32};
            b.user_type = ut;  // 声明类型（接口）
            b.is_ptr = true;
            declare_name(name, b);
            return expect_semicolon();
        }
        // `o: std::optional<i32> = 42;`：合成类型 + 装箱（`= ()` 为空箱）。
        // 注：实现已就绪，但 17 全链路（optional→算法→error）尚差最后一段校验问题，
        // 暂按"子集外"回退，避免直发产物在校验阶段失败。
        if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon &&
            kind(2) == Tok::identifier && text(2) == "optional") {
            (void)take();
            (void)take();
            (void)take();
            if (!match(Tok::lt)) return bail("optional 缺少 '<'");
            wasm::ValType elem = wasm::ValType::empty;
            if (!parse_type(elem)) return false;
            if (!consume_type_gt()) return bail("optional 缺少 '>'");
            if (!match(Tok::eq)) return bail("optional 声明缺少 '='");
            const auto ot = ensure_optional_type(elem);
            const auto addr = alloc_object_slot(ot);
            emit_zero_init(ot, addr);
            if (kind() == Tok::l_paren && kind(1) == Tok::r_paren) {
                (void)take();
                (void)take();  // `()`：空箱
            } else {
                ValueTy v{};
                if (!emit_expr(v, elem)) return false;
                if (v.user_type != kNoSlot) return bail("optional 载荷只支持标量");
                if (!coerce(v, elem)) return false;
                const auto vs = alloc_local(elem);
                cb_.local_set(vs);
                const std::uint32_t esize = (elem == wasm::ValType::i64 || elem == wasm::ValType::f64)
                                                ? 8
                                                : 4;
                const std::uint32_t voff = (4 + esize - 1) / esize * esize;
                cb_.local_get(addr);
                cb_.i32_const(1);
                cb_.load(wasm::Op::i32_store, 2, 0);
                cb_.local_get(addr);
                cb_.local_get(vs);
                cb_.load(scalar_store_op(false, elem, esize), log2_of_width(esize), voff);
            }
            Binding b{addr, wasm::ValType::i32};
            b.user_type = ot;
            declare_name(name, b);
            return expect_semicolon();
        }
        // `s: std::string = "..."`：字符串的表示与 AST 路径一致（i32 头偏移），
        // 只是签名层无法区分 i32/string，所以字符串**参数/返回值**仍不在子集内。
        if (match_std_string_type()) {
            if (!match(Tok::eq)) return bail("局部声明必须是 `x: std::string = expr;`");
            ValueTy value{};
            if (!emit_expr(value, wasm::ValType::i32)) return false;
            if (!value.is_str) return bail("std::string 局部的初始值必须是字符串");
            const auto index = alloc_local(wasm::ValType::i32);
            cb_.local_set(index);
            Binding binding{index, wasm::ValType::i32};
            binding.is_str = true;
            declare_name(name, binding);
            return expect_semicolon();
        }
        // `x: T = expr`，T 也可以是用户值类型名。
        if (kind() == Tok::identifier) {
            const auto user = type_index_of_name(text());
            if (user != kNoSlot) {
                (void)take();
                if (!match(Tok::eq)) return bail("局部声明必须是 `x: T = expr;`");
                ValueTy value{};
                if (!emit_expr(value, wasm::ValType::i32)) return false;
                if (value.is_enum && value.enum_type == user) {
                    // 枚举值：按标量 i32 绑定，保留成员名打印标记。
                    const auto eidx = alloc_local(wasm::ValType::i32);
                    cb_.local_set(eidx);
                    Binding eb{eidx, wasm::ValType::i32};
                    eb.is_enum = true;
                    eb.enum_type = user;
                    declare_name(name, eb);
                    return expect_semicolon();
                }
                if (value.user_type != user) return bail("初始值的用户类型与声明不一致");
                std::uint32_t obj = kNoSlot;
                if (value.fresh && value.temp_addr != kNoSlot) {
                    obj = value.temp_addr;
                    cb_.drop();
                    take_stmt_temp(obj);
                } else {
                    const auto src = alloc_local(wasm::ValType::i32);
                    cb_.local_set(src);
                    if (value.fresh) {
                        obj = src;
                    } else {
                        obj = alloc_object_slot(user);
                        emit_copy_value(user, obj, src);
                    }
                }
                Binding binding{obj, wasm::ValType::i32};
                binding.user_type = user;
                if (type_needs_dtor(user)) {
                    const auto live = alloc_local(wasm::ValType::i32);
                    cb_.i32_const(1);
                    cb_.local_set(live);
                    binding.live_local = live;
                    if (!obj_scopes_.empty()) {
                        obj_scopes_.back().push_back(ObjEntry{obj, live, user});
                    }
                }
                declare_name(name, binding);
                return expect_semicolon();
            }
        }
        const bool is_bool = (kind() == Tok::kw_bool);
        wasm::ValType type = wasm::ValType::empty;
        if (!parse_type(type)) return false;
        if (!match(Tok::eq)) return bail("局部声明必须是 `x: T = expr;`");
        ValueTy value{};
        if (!emit_expr(value, type)) return false;
        if (value.type == wasm::ValType::empty) return bail("绑定到 void 表达式");
        if (value.is_str) return bail("字符串不能绑到数值类型（子集外）");
        if (!coerce(value, type)) return false;
        if (value.type != type) return bail("初始值类型与声明的局部类型不一致");
        const auto index = alloc_local(type);
        cb_.local_set(index);
        Binding binding{index, type};
        binding.is_bool = is_bool;
        declare_name(name, binding);
        return expect_semicolon();
    }
    if (!match(Tok::eq)) return bail("该声明/赋值形态不在子集内");
    const Binding* found = lookup_local(name);
    if (found != nullptr) {
        const Binding target = *found;
        ValueTy value{};
        if (!emit_expr(value, target.user_type != kNoSlot ? wasm::ValType::i32 : target.type)) {
            return false;
        }
        if (value.type == wasm::ValType::empty) return bail("赋值右侧是 void 表达式");
        if (target.user_type != kNoSlot) {
            if (target.readonly_object) return bail("不能给只读（in/copy）用户类型形参赋值");
            if (value.user_type != target.user_type) return bail("赋值右侧的用户类型不一致");
            const auto src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
            const auto& td = types_[target.user_type];
            if (td.has_assign_op) {
                cb_.local_get(target.index);
                cb_.local_get(src);
                cb_.call(slots_[td.assign_slot].funcidx);
            } else {
                emit_copy_object(target.user_type, target.index, src);
            }
            return expect_semicolon();
        }
        if (value.is_str != target.is_str) return bail("字符串与非字符串之间的赋值不在子集内");
        if (value.user_type != kNoSlot) return bail("用户类型值不能赋给标量局部");
        if (!coerce(value, target.type)) return false;
        if (value.type != target.type) return bail("赋值右侧类型与局部变量不一致");
        cb_.local_set(target.index);
        return expect_semicolon();
    }
    // 方法体内的裸成员赋值：`x = ...` → `this->x = ...`（含成员默认值回放）。
    if (cur_this_type_ != kNoSlot) {
        const FieldDef* field = nullptr;
        for (const auto& f : types_[cur_this_type_].fields) {
            if (f.name == name) {
                field = &f;
                break;
            }
        }
        if (field != nullptr) {
            if (in_member_default_) {
                return bail("成员默认值里给成员赋值不在直发子集内（交给 AST 报诊断）");
            }
            const auto base = alloc_local(wasm::ValType::i32);
            cb_.local_get(0);  // this
            cb_.local_set(base);
            if (field->kind == FieldKind::user) {
                ValueTy value{};
                if (!emit_expr(value, wasm::ValType::i32)) return false;
                if (value.user_type != field->user_type) {
                    return bail("成员赋值的用户类型不一致");
                }
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                const auto dst = alloc_local(wasm::ValType::i32);
                cb_.local_get(base);
                cb_.i32_const(static_cast<std::int32_t>(field->offset));
                cb_.op(wasm::Op::i32_add);
                cb_.local_set(dst);
                const auto& ft = types_[field->user_type];
                if (ft.has_assign_op) {
                    cb_.local_get(dst);
                    cb_.local_get(src);
                    cb_.call(slots_[ft.assign_slot].funcidx);
                } else {
                    emit_copy_object(field->user_type, dst, src);
                }
                return expect_semicolon();
            }
            ValueTy value{};
            if (!emit_expr(value, field->type)) return false;
            if (value.user_type != kNoSlot) return bail("用户类型值不能赋给标量成员");
            if ((field->kind == FieldKind::str) != value.is_str) {
                return bail("字符串成员与数值成员之间的赋值不在子集内");
            }
            if (!coerce(value, field->type)) return false;
            const auto slot = alloc_local(field->type);
            cb_.local_set(slot);
            cb_.local_get(base);
            cb_.local_get(slot);
            cb_.load(scalar_store_op(field->is_bool, field->type, field->size),
                     log2_of_width(field->size), field->offset);
            return expect_semicolon();
        }
    }
    // 模块级标量赋值：`ctor_count = 3;` / `ctor_count += 1;` 的 `=` 形态。
    if (const auto* g = find_global(name); g != nullptr) {
        if (g->is_const) return bail("对象别名是常量，不可赋值（交给 AST 报错）");
        ValueTy value{};
        if (!emit_expr(value, g->type)) return false;
        if (value.user_type != kNoSlot) return bail("用户类型值不能赋给模块级标量");
        if (value.is_str) return bail("字符串不能赋给模块级标量");
        if (!coerce(value, g->type)) return false;
        cb_.global_set(g->index);
        return expect_semicolon();
    }
    // 未知名字可能是后定义的模块级标量：占位 global.set，模块收尾回填（§12.1）。
    {
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::empty)) return false;
        if (value.user_type != kNoSlot || value.is_str) {
            return bail("赋值目标既不是已声明的局部/成员，也不是可回填的模块级标量");
        }
        note_pending_global(name, value.type, pos_of(name_tok), true);
        return expect_semicolon();
    }
    return bail("赋值目标不是本函数已声明的局部或当前类型的成员（全局赋值待后续阶段）");
}

auto Emitter::emit_compound_assign() -> bool {
    const Token name_tok = at();
    const auto name = ts_.text_of(name_tok);
    const Binding* binding = lookup_local(name);
    const FieldDef* member = nullptr;
    const GlobalVar* global = nullptr;
    GlobalVar static_global{};
    if (binding != nullptr && binding->is_global) {
        // `static` 绑定：走模块级全局通道（与模块级标量同一实现）。
        static_global.index = binding->index;
        static_global.type = binding->type;
        static_global.is_bool = binding->is_bool;
        global = &static_global;
        binding = nullptr;
    }
    if (binding == nullptr && cur_this_type_ != kNoSlot) {
        for (const auto& f : types_[cur_this_type_].fields) {
            if (f.name == name) {
                member = &f;
                break;
            }
        }
    }
    if (binding == nullptr && member == nullptr && global == nullptr) {
        global = find_global(name);
        if (global == nullptr) {
            return bail("复合赋值目标不是本函数已声明的局部、当前类型的成员或模块级标量");
        }
    }
    if (global != nullptr && global->is_const) {
        return bail("对象别名是常量，不可赋值（交给 AST 报错）");
    }
    (void)take();  // 名字
    const Token op_tok = take();
    const wasm::ValType target_type = (binding != nullptr) ? binding->type
                                        : (member != nullptr) ? member->type
                                                             : global->type;
    std::string_view op_name{};
    wasm::Op scalar_op = wasm::Op::i32_add;
    switch (op_tok.kind) {
        case Tok::plus_eq:
            op_name = "operator+=";
            scalar_op = (target_type == wasm::ValType::f64) ? wasm::Op::f64_add
                        : (target_type == wasm::ValType::i64) ? wasm::Op::i64_add
                                                              : wasm::Op::i32_add;
            break;
        case Tok::minus_eq:
            op_name = "operator-=";
            scalar_op = (target_type == wasm::ValType::f64) ? wasm::Op::f64_sub
                        : (target_type == wasm::ValType::i64) ? wasm::Op::i64_sub
                                                              : wasm::Op::i32_sub;
            break;
        case Tok::star_eq:
            op_name = "operator*=";
            scalar_op = (target_type == wasm::ValType::f64) ? wasm::Op::f64_mul
                        : (target_type == wasm::ValType::i64) ? wasm::Op::i64_mul
                                                              : wasm::Op::i32_mul;
            break;
        case Tok::slash_eq:
            op_name = "operator/=";
            scalar_op = (target_type == wasm::ValType::f64) ? wasm::Op::f64_div
                        : (target_type == wasm::ValType::i64) ? wasm::Op::i64_div_s
                                                              : wasm::Op::i32_div_s;
            break;
        case Tok::percent_eq:
            op_name = "operator%=";
            scalar_op = (target_type == wasm::ValType::i64) ? wasm::Op::i64_rem_s
                                                            : wasm::Op::i32_rem_s;
            break;
        default: return bail("该复合赋值运算符不在子集内");
    }
    if (binding != nullptr && binding->user_type != kNoSlot) {
        if (binding->readonly_object) return bail("不能给只读（in/copy）用户类型形参做复合赋值");
        const auto* m = find_method(binding->user_type, op_name);
        if (m == nullptr || m->no_body) {
            return bail(std::format("类型 '{}' 没有可用的 {} 成员函数",
                                    types_[binding->user_type].name, op_name));
        }
        if (m->params.size() != 2) return bail("复合赋值运算符必须恰好一个实参");
        ValueTy arg{};
        if (!emit_expr(arg, m->params[1].type)) return false;
        if (m->params[1].user_param) {
            if (arg.user_type != m->params[1].user_type) {
                return bail("复合赋值右侧的用户类型不匹配");
            }
            const auto src = alloc_local(wasm::ValType::i32);
            cb_.local_set(src);
            const auto tmp = alloc_object_slot(arg.user_type);
            emit_copy_value(arg.user_type, tmp, src);
            cb_.local_get(binding->index);
            cb_.local_get(tmp);
        } else {
            if (arg.user_type != kNoSlot) return bail("复合赋值右侧不能是用户类型");
            if (!coerce(arg, m->params[1].type)) return false;
            const auto slot = alloc_local(m->params[1].type);
            cb_.local_set(slot);
            cb_.local_get(binding->index);
            cb_.local_get(slot);
        }
        cb_.call(slots_[m->slot].funcidx);
        return expect_semicolon();
    }
    // 成员字段的复合赋值：`x += v`（方法体内裸名）。
    if (member != nullptr) {
        if (in_member_default_) {
            return bail("成员默认值里给成员赋值不在直发子集内（交给 AST 报诊断）");
        }
        if (member->kind == FieldKind::user) {
            const auto& td = types_[member->user_type];
            const auto* m = find_method(member->user_type, op_name);
            if (m == nullptr || m->no_body) {
                return bail(std::format("类型 '{}' 没有可用的 {} 成员函数", td.name, op_name));
            }
            const auto dst = alloc_local(wasm::ValType::i32);
            cb_.local_get(0);  // this
            cb_.i32_const(static_cast<std::int32_t>(member->offset));
            cb_.op(wasm::Op::i32_add);
            cb_.local_set(dst);
            ValueTy arg{};
            if (!emit_expr(arg, m->params[1].type)) return false;
            if (m->params[1].user_param) {
                if (arg.user_type != m->params[1].user_type) {
                    return bail("复合赋值右侧的用户类型不匹配");
                }
                const auto src = alloc_local(wasm::ValType::i32);
                cb_.local_set(src);
                const auto tmp = alloc_object_slot(arg.user_type);
                emit_copy_value(arg.user_type, tmp, src);
                cb_.local_get(dst);
                cb_.local_get(tmp);
            } else {
                if (!coerce(arg, m->params[1].type)) return false;
                const auto slot = alloc_local(m->params[1].type);
                cb_.local_set(slot);
                cb_.local_get(dst);
                cb_.local_get(slot);
            }
            cb_.call(slots_[m->slot].funcidx);
            return expect_semicolon();
        }
        if (member->is_bool) return bail("bool 字段的复合赋值不在子集内");
        if (member->kind != FieldKind::scalar) return bail("字符串/用户类型成员的复合赋值不在子集内");
        ValueTy rhs{};
        if (!emit_expr(rhs, member->type)) return false;
        if (rhs.user_type != kNoSlot) return bail("用户类型值不能参与标量复合赋值");
        if (!coerce(rhs, member->type)) return false;
        const auto slot = alloc_local(member->type);
        cb_.local_set(slot);
        const auto base = alloc_local(wasm::ValType::i32);
        cb_.local_get(0);  // this（offset 走 memarg，不先加）
        cb_.local_set(base);
        cb_.local_get(base);
        cb_.local_get(base);
        cb_.load(scalar_load_op(member->is_bool, member->type, member->size),
                 log2_of_width(member->size), member->offset);
        cb_.local_get(slot);
        cb_.op(scalar_op);
        cb_.load(scalar_store_op(member->is_bool, member->type, member->size),
                 log2_of_width(member->size), member->offset);
        return expect_semicolon();
    }
    if (global != nullptr) {
        if (global->is_bool) return bail("bool 全局的复合赋值不在子集内");
        ValueTy rhs{};
        if (!emit_expr(rhs, target_type)) return false;
        if (rhs.user_type != kNoSlot) return bail("用户类型值不能参与标量复合赋值");
        if (!coerce(rhs, target_type)) return false;
        const auto slot = alloc_local(target_type);
        cb_.local_set(slot);
        cb_.global_get(global->index);
        cb_.local_get(slot);
        cb_.op(scalar_op);
        cb_.global_set(global->index);
        return expect_semicolon();
    }
    if (binding->is_str) return bail("字符串复合赋值不在子集内");
    ValueTy rhs{};
    if (!emit_expr(rhs, target_type)) return false;
    if (rhs.user_type != kNoSlot) return bail("用户类型值不能参与标量复合赋值");
    if (!coerce(rhs, target_type)) return false;
    const auto slot = alloc_local(target_type);
    cb_.local_set(slot);
    cb_.local_get(binding->index);
    cb_.local_get(slot);
    cb_.op(scalar_op);
    cb_.local_set(binding->index);
    return expect_semicolon();
}

auto Emitter::emit_break_continue(bool is_break) -> bool {
    (void)take();
    if (loops_.empty()) return bail("break/continue 不在循环内（交给语法层报错）");
    if (kind() == Tok::identifier) return bail("带标签的 break/continue 不在子集内");
    if (!match(Tok::semicolon)) return bail("break/continue 缺少 ';'");
    const auto ctx = loops_.back();
    // 离开作用域 = 析构：从当前最内层一直析构到循环体基线（最内层先）。
    for (std::size_t i = obj_scopes_.size(); i > ctx.obj_base; --i) {
        auto& entries = obj_scopes_[i - 1];
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) emit_destroy_object(*it);
    }
    br_to(is_break ? ctx.break_label : ctx.continue_label);
    return true;
}

// ————————————————————————————————————————————————————————————————
// 顶层：函数槽 / 签名收集
// ————————————————————————————————————————————————————————————————

auto Emitter::slot_of(std::string_view name) const -> std::uint32_t {
    const auto it = by_name_.find(name);
    return it == by_name_.end() ? kNoSlot : it->second;
}

/// 预留一格函数槽，返回的是 **`slots_` 的下标**；funcidx 记在 `FnSlot::funcidx` 里
/// （两者只有在"没有任何宿主导入"时才相等，不能混用）。
auto Emitter::count_call_args() const -> std::size_t {
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    std::size_t i = cur_;
    // cur_ 可能停在名字上（emit_primary 的调用分派）或 `(` 上。
    if (i <= last && toks()[i].kind != Tok::l_paren) ++i;
    if (i > last || toks()[i].kind != Tok::l_paren) return 0;
    int depth = 0;
    std::size_t commas = 0;
    bool any = false;
    while (i <= last) {
        const auto k = toks()[i].kind;
        if (k == Tok::l_paren) {
            ++depth;
            ++i;
            continue;
        }
        if (k == Tok::r_paren) {
            --depth;
            if (depth == 0) break;
            ++i;
            continue;
        }
        if (k == Tok::eof) break;
        if (depth == 1) {
            if (k == Tok::comma) {
                ++commas;
            } else {
                any = true;
            }
        }
        ++i;
    }
    return any ? (commas + 1) : 0;
}

auto Emitter::reserve_slot(std::string_view name, wasm::FuncType type, SourcePos pos, bool deduced)
    -> std::uint32_t {
    FnSlot slot{};
    slot.name = name;
    slot.type = std::move(type);
    slot.pos = pos;
    slot.deduced = deduced;
    // 占位：立刻在函数索引空间里占一格。wasm 导入永远排在本地函数之前，所以这里拿到的
    // funcidx 与槽下标必须分开记（宿主导入会让两者相差一个固定偏移）。
    slot.funcidx = builder_.declare_func(slot.type);
    slots_.push_back(std::move(slot));
    const auto index = static_cast<std::uint32_t>(slots_.size() - 1);
    by_name_.emplace(name, index);
    // 从这一刻起 funcidx 空间里"导入之后的部分"开张：再登记导入就会让已发出的
    // `call` 立即数整体错位（wasm 的导入永远排在本地函数之前），所以宿主导入必须提前。
    funcs_declared_ = true;
    return index;
}

auto Emitter::skip_balanced(std::size_t& i, Tok open, Tok close) const -> bool {
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    if (i > last || toks()[i].kind != open) return false;
    int depth = 0;
    while (i <= last) {
        const auto k = toks()[i].kind;
        if (k == open) {
            ++depth;
        } else if (k == close) {
            --depth;
            if (depth == 0) {
                ++i;
                return true;
            }
        } else if (k == Tok::eof) {
            return false;
        }
        ++i;
    }
    return false;
}

auto Emitter::scan_one_signature(std::size_t i, std::string_view& name, wasm::FuncType& type,
                                 bool& deduced, bool& bool_result, SourcePos& pos,
                                 std::size_t& next) const -> bool {
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    if (i > last || toks()[i].kind != Tok::identifier) return false;
    name = ts_.text_of(toks()[i]);
    pos = ts_.pos_of(toks()[i]);
    ++i;
    if (i > last || toks()[i].kind != Tok::colon) return false;
    ++i;
    if (i > last || toks()[i].kind != Tok::l_paren) return false;
    ++i;
    type = wasm::FuncType{};
    if (i <= last && toks()[i].kind != Tok::r_paren) {
        for (;;) {
            if (i > last || toks()[i].kind != Tok::identifier) return false;
            ++i;  // 形参名
            if (i > last || toks()[i].kind != Tok::colon) return false;
            ++i;
            wasm::ValType param = wasm::ValType::empty;
            if (!scan_type_at(i, param)) return false;
            type.params.push_back(param);
            if (i <= last && toks()[i].kind == Tok::comma) {
                ++i;
                continue;
            }
            break;
        }
    }
    if (i > last || toks()[i].kind != Tok::r_paren) return false;
    ++i;
    if (i <= last && toks()[i].kind == Tok::arrow) {
        ++i;
        if (i > last) return false;
        if (toks()[i].kind == Tok::identifier && ts_.text_of(toks()[i]) == "_") {
            deduced = true;
            ++i;
        } else {
            wasm::ValType result = wasm::ValType::empty;
            const bool result_is_bool = (toks()[i].kind == Tok::kw_bool);
            if (!scan_type_at(i, result)) return false;
            type.results.push_back(result);
            bool_result = result_is_bool;
        }
    }
    // 跳过函数体/原型尾部：`= { ... }` / `= expr ;` / `;`
    if (i <= last && toks()[i].kind == Tok::eq) {
        ++i;
        if (i <= last && toks()[i].kind == Tok::l_brace) {
            if (!skip_balanced(i, Tok::l_brace, Tok::r_brace)) return false;
        } else {
            int depth = 0;
            while (i <= last) {
                const auto k = toks()[i].kind;
                if (k == Tok::l_brace || k == Tok::l_paren || k == Tok::l_square) {
                    ++depth;
                } else if (k == Tok::r_brace || k == Tok::r_paren || k == Tok::r_square) {
                    if (depth == 0) break;
                    --depth;
                } else if (k == Tok::semicolon && depth == 0) {
                    ++i;
                    break;
                } else if (k == Tok::eof) {
                    break;
                }
                ++i;
            }
        }
    } else if (i <= last && toks()[i].kind == Tok::semicolon) {
        ++i;
    } else {
        return false;
    }
    next = i;
    return true;
}

auto Emitter::collect_signatures() -> bool {
    if (scan_done_) return true;
    scan_done_ = true;
    const std::size_t last = toks().empty() ? 0 : toks().size() - 1;
    std::size_t i = 0;
    while (i <= last) {
        const auto k = toks()[i].kind;
        if (k == Tok::eof) break;
        if (k == Tok::kw_import) {
            while (i <= last && toks()[i].kind != Tok::semicolon && toks()[i].kind != Tok::eof) ++i;
            if (i <= last && toks()[i].kind == Tok::semicolon) ++i;
            continue;
        }
        if (k == Tok::kw_module) {
            // `module foo;` / `module;`：模块身份由 driver 扫描声明决定（用户 2026-11-28 裁定
            // "必须要有 module foo; 声明语法"），直发器只跳过它，不参与发射。
            while (i <= last && toks()[i].kind != Tok::semicolon && toks()[i].kind != Tok::eof) ++i;
            if (i <= last && toks()[i].kind == Tok::semicolon) ++i;
            continue;
        }
        if (k == Tok::identifier && i + 2 <= last && toks()[i + 1].kind == Tok::colon &&
            toks()[i + 2].kind == Tok::l_paren) {
            std::string_view name{};
            wasm::FuncType type{};
            bool deduced = false;
            bool bool_result = false;
            SourcePos pos{};
            std::size_t next = i;
            if (!scan_one_signature(i, name, type, deduced, bool_result, pos, next)) {
                return bail("顶层签名收集失败（该文件不在直发子集内）");
            }
            if (slot_of(name) == kNoSlot) {
                const auto index = reserve_slot(name, std::move(type), pos, deduced);
                slots_[index].bool_result = bool_result;
            }
            i = next;
            continue;
        }
        if (k == Tok::l_brace) {
            if (!skip_balanced(i, Tok::l_brace, Tok::r_brace)) {
                return bail("顶层签名收集时遇到未闭合的块");
            }
            continue;
        }
        ++i;
    }
    return true;
}

auto Emitter::type_key(const ValueTy& v) const -> std::string {
    if (v.user_type != kNoSlot) return "u" + std::to_string(v.user_type);
    if (v.is_str) return "s";
    switch (v.type) {
        case wasm::ValType::i32: return "i32";
        case wasm::ValType::i64: return "i64";
        case wasm::ValType::f64: return "f64";
        default: return "void";
    }
}

auto Emitter::parse_concept_decl() -> bool {
    const auto name = text();
    (void)take();
    if (!match(Tok::colon)) return bail("concept 声明缺少 ':'");
    if (kind() != Tok::identifier || text() != "concept") {
        return bail("concept 声明缺少 `concept`");
    }
    (void)take();
    if (!match(Tok::eq)) return bail("concept 声明缺少 '='");
    ConceptDef cd{};
    cd.name = name;
    if (!match(Tok::l_paren)) return bail("concept 参数表缺少 '('");
    if (kind() != Tok::identifier) return bail("concept 参数名必须是标识符");
    cd.param = text();
    (void)take();
    if (!match(Tok::r_paren)) return bail("concept 参数表缺少 ')'");
    if (!match(Tok::arrow)) return bail("concept 缺少 `-> bool`");
    wasm::ValType bt = wasm::ValType::empty;
    if (!parse_type(bt)) return false;
    if (bt != wasm::ValType::i32) return bail("concept 只支持 `-> bool`");
    if (!match(Tok::eq)) return bail("concept 缺少 '='");
    if (kind() != Tok::l_brace) return bail("concept 体必须是 `{ ... }`");
    cd.body_start = cur_;
    int depth = 0;
    for (; cur_ < toks().size(); ++cur_) {
        const auto k = kind();
        if (k == Tok::l_brace) {
            ++depth;
        } else if (k == Tok::r_brace) {
            if (--depth == 0) {
                (void)take();
                break;
            }
        }
    }
    (void)match(Tok::semicolon);
    concepts_[std::string{name}] = cd;
    return true;
}

auto Emitter::eval_concept_atom(std::string_view param, wasm::ValType w, std::uint32_t u,
                                bool& out) -> bool {
    if (kind() == Tok::l_paren) {
        (void)take();
        bool inner = false;
        if (!eval_concept_pred(param, w, u, inner)) return false;
        if (!match(Tok::r_paren)) return bail("concept 谓词括号未闭合");
        out = inner;
        return true;
    }
    if (kind() == Tok::bang) {
        (void)take();
        bool inner = false;
        if (!eval_concept_atom(param, w, u, inner)) return false;
        out = !inner;
        return true;
    }
    if (kind() == Tok::identifier && text() == param) {
        (void)take();
        if (!match(Tok::kw_is)) return bail("concept 谓词只支持 `T is X`");
        if (kind() != Tok::identifier) return bail("concept 谓词类型名必须是标识符");
        const auto pred = text();
        (void)take();
        if (pred == "integer") {
            out = (u == kNoSlot && (w == wasm::ValType::i32 || w == wasm::ValType::i64));
        } else if (pred == "i32") {
            out = (u == kNoSlot && w == wasm::ValType::i32);
        } else if (pred == "i64") {
            out = (u == kNoSlot && w == wasm::ValType::i64);
        } else if (pred == "f64" || pred == "floating" || pred == "float64") {
            out = (u == kNoSlot && w == wasm::ValType::f64);
        } else if (pred == "bool") {
            out = (u == kNoSlot && w == wasm::ValType::i32);
        } else {
            const auto ti = type_index_of_name(pred);
            if (ti == kNoSlot) return bail(std::format("concept 谓词 '{}' 不在子集内", pred));
            out = (u == ti);
        }
        return true;
    }
    return bail("concept 原子谓词不在子集内");
}

auto Emitter::eval_concept_pred(std::string_view param, wasm::ValType w, std::uint32_t u,
                                bool& out) -> bool {
    bool lhs = false;
    if (!eval_concept_atom(param, w, u, lhs)) return false;
    while (kind() == Tok::amp_amp || kind() == Tok::pipe_pipe) {
        const auto op = take();
        bool rhs = false;
        if (!eval_concept_atom(param, w, u, rhs)) return false;
        lhs = (op.kind == Tok::amp_amp) ? (lhs && rhs) : (lhs || rhs);
    }
    out = lhs;
    return true;
}

auto Emitter::eval_concept(std::string_view name, wasm::ValType w, std::uint32_t u) -> bool {
    const auto it = concepts_.find(std::string{name});
    if (it == concepts_.end()) return bail(std::format("未定义的 concept '{}'", name));
    const auto& cd = it->second;
    const auto saved = cur_;
    cur_ = cd.body_start + 1;  // '{' 之后
    if (!match(Tok::kw_return)) {
        cur_ = saved;
        return bail("concept 体必须是 `return <谓词>;`");
    }
    bool result = false;
    if (!eval_concept_pred(cd.param, w, u, result)) {
        cur_ = saved;
        return false;
    }
    if (!match(Tok::semicolon) || !match(Tok::r_brace)) {
        cur_ = saved;
        return bail("concept 体形态不在子集内");
    }
    cur_ = saved;
    if (!result) return bail(std::format("concept '{}' 约束不满足（实例类型不匹配）", name));
    return true;
}

auto Emitter::emit_generic_function() -> bool {
    const Token name_tok = at();
    const auto name = text();
    (void)take();
    if (!match(Tok::colon)) return bail("泛型声明缺少 ':'");
    GenericFn gen{};
    gen.name = name;
    gen.pos = pos_of(name_tok);
    if (match(Tok::lt)) {
        for (;;) {
            if (kind() != Tok::identifier) return bail("类型参数必须是标识符");
            gen.type_params.push_back(std::string{text()});
            (void)take();
            if (!match(Tok::colon)) return bail("类型参数缺少约束");
            if (kind() == Tok::kw_type) {
                (void)take();  // `<T: type>`：无约束
                gen.param_constraints.push_back(std::string{});
            } else if (kind() == Tok::identifier) {
                gen.param_constraints.push_back(std::string{text()});
                (void)take();  // concept 名（实例化时求值）
            } else {
                return bail("类型参数约束不在子集内");
            }
            if (match(Tok::comma)) continue;
            break;
        }
        if (!match(Tok::gt)) return bail("类型参数表缺少 '>'");
    }
    if (kind() == Tok::kw_type) {
        // 泛型类型：记录定义，使用点 `Name<...>` 实例化。
        (void)take();
        if (!match(Tok::eq)) return bail("泛型类型声明缺少 '='");
        if (kind() != Tok::l_brace) return bail("泛型类型体必须是 `{ ... }`");
        GenericType gt{};
        gt.name = name;
        gt.type_params = gen.type_params;
        gt.pos = gen.pos;
        gt.body_start = cur_;
        int depth = 0;
        for (; cur_ < toks().size(); ++cur_) {
            const auto k = kind();
            if (k == Tok::l_brace) {
                ++depth;
            } else if (k == Tok::r_brace) {
                if (--depth == 0) {
                    (void)take();
                    break;
                }
            }
        }
        (void)match(Tok::semicolon);
        generic_types_[std::string{name}] = std::move(gt);
        return true;
    }
    if (!match(Tok::l_paren)) return bail("泛型声明缺少形参表");
    if (kind() != Tok::r_paren) {
        for (;;) {
            (void)match(Tok::kw_in);
            (void)match(Tok::kw_inout);
            (void)match(Tok::kw_move);
            if (match(Tok::kw_out)) {
                return bail("泛型 out 参数待后续阶段（交给 AST 路径）");
            }
            (void)match(Tok::kw_copy);
            (void)match(Tok::kw_forward);
            if (kind() != Tok::identifier) return bail("形参名必须是标识符");
            gen.param_names.push_back(std::string{text()});
            (void)take();
            if (match(Tok::colon)) {
                if (kind() == Tok::identifier) {
                    gen.param_types.push_back(std::string{text()});
                    (void)take();
                } else if (kind() == Tok::kw_i32 || kind() == Tok::kw_i64 ||
                           kind() == Tok::kw_f64 || kind() == Tok::kw_bool) {
                    gen.param_types.push_back(std::string{text()});
                    (void)take();
                } else {
                    return bail("泛型形参类型不在子集内");
                }
            } else {
                gen.param_types.push_back(std::string{});
            }
            if (match(Tok::comma)) continue;
            break;
        }
    }
    if (!match(Tok::r_paren)) return bail("泛型形参表缺少 ')'");
    if (match(Tok::arrow)) {
        if (kind() == Tok::identifier) {
            gen.ret_type = std::string{text()};
            (void)take();
        } else if (kind() == Tok::kw_i32 || kind() == Tok::kw_i64 || kind() == Tok::kw_f64 ||
                   kind() == Tok::kw_bool) {
            gen.ret_type = std::string{text()};
            (void)take();
        } else {
            return bail("泛型返回类型不在子集内");
        }
    }
    if (!match(Tok::eq)) return bail("泛型声明缺少 '='");
    if (kind() != Tok::l_brace) return bail("泛型函数体必须是 `{ ... }`");
    gen.body_start = cur_;
    {
        int depth = 0;
        for (std::size_t i = cur_; i < toks().size(); ++i) {
            const auto k = toks()[i].kind;
            if (k == Tok::l_brace) {
                ++depth;
            } else if (k == Tok::r_brace) {
                if (--depth == 0) {
                    gen.body_end = i;
                    break;
                }
            }
        }
    }
    {
        int depth = 0;
        for (; cur_ < toks().size(); ++cur_) {
            const auto k = kind();
            if (k == Tok::l_brace) {
                ++depth;
            } else if (k == Tok::r_brace) {
                if (--depth == 0) {
                    (void)take();
                    break;
                }
            }
        }
    }
    (void)match(Tok::semicolon);
    generic_fns_[std::string{name}] = std::move(gen);
    return true;
}

auto Emitter::emit_generic_body(std::uint32_t slot, const GenericFn& gen,
                                const std::vector<wasm::ValType>& inst,
                                const std::vector<std::uint32_t>& inst_user, wasm::ValType ret,
                                std::uint32_t ret_user) -> bool {
    auto saved_cb = std::move(cb_);
    auto saved_locals = std::move(locals_);
    auto saved_scopes = std::move(scopes_);
    auto saved_obj_scopes = std::move(obj_scopes_);
    auto saved_temps = std::move(stmt_temps_);
    auto saved_loops = std::move(loops_);
    const auto saved_open = open_labels_;
    const auto saved_params = param_count_;
    const auto saved_depth = expr_depth_;
    const auto saved_result = fn_result_;
    const auto saved_fp = fp_local_;
    const auto saved_sret = sret_slot_;
    const auto saved_this = cur_this_type_;
    const auto saved_ret_user = fn_ret_user_;
    const auto saved_out_types = fn_out_types_;
    const auto saved_multi = fn_multi_rets_;
    const auto saved_ret_vec = fn_ret_vec_;
    const auto saved_ret_map = fn_ret_map_;
    const auto saved_ret_expected = fn_ret_expected_;
    const auto saved_in_default = in_member_default_;
    const auto saved_default_addr = default_addr_local_;
    const auto saved_cur = cur_;
    const auto saved_fn_name = cur_fn_name_;
    const auto saved_in_dtor = in_dtor_;
    auto saved_try_exit = std::move(try_exit_stack_);
    auto saved_try_depth = std::move(try_obj_depth_);

    cb_ = wasm::CodeBuilder{};
    locals_.clear();
    scopes_.clear();
    scopes_.emplace_back();
    obj_scopes_.clear();
    obj_scopes_.emplace_back();
    stmt_temps_.clear();
    loops_.clear();
    open_labels_ = 0;
    param_count_ = static_cast<std::uint32_t>(inst.size());
    expr_depth_ = 0;
    fn_result_ = ret;
    fp_local_ = kNoSlot;
    sret_slot_ = kNoSlot;
    cur_this_type_ = kNoSlot;
    fn_ret_user_ = ret_user;
    fn_ret_vec_.reset();
    fn_ret_map_.reset();
    fn_ret_expected_ = kNoSlot;
    in_member_default_ = false;
    default_addr_local_ = kNoSlot;
    cur_fn_name_ = gen.name;
    in_dtor_ = false;
    pre_clauses_.clear();
    post_clauses_.clear();
    try_exit_stack_.clear();
    try_obj_depth_.clear();
    for (std::size_t i = 0; i < inst.size(); ++i) {
        Binding b{static_cast<std::uint32_t>(i), inst[i]};
        b.user_type = i < inst_user.size() ? inst_user[i] : kNoSlot;
        b.readonly_object = (b.user_type != kNoSlot);
        declare_name(gen.param_names[i], b);
    }
    // 片段内调用：换回主流 token 空间（body_start 是主流下标）。
    const auto frag_cur = cur_;
    syntax::TokenStream* frag_stream = nullptr;
    if (main_ts_ != nullptr) {
        std::swap(ts_, *main_ts_);
        frag_stream = main_ts_;
    }
    cur_ = gen.body_start;
    bool terminates = false;
    if (!emit_block(terminates)) return false;
    if (!terminates && ret != wasm::ValType::empty) cb_.op(wasm::Op::unreachable);
    cb_.end();
    {
        DeferredBody body{};
        body.funcidx = slots_[slot].funcidx;
        body.locals = locals_;
        body.code = std::move(cb_).take();
        deferred_bodies_.push_back(std::move(body));
        slots_[slot].defined = true;
    }

    if (frag_stream != nullptr) {
        std::swap(ts_, *frag_stream);
        cur_ = frag_cur;
    } else {
        cur_ = saved_cur;
    }
    cb_ = std::move(saved_cb);
    locals_ = std::move(saved_locals);
    scopes_ = std::move(saved_scopes);
    obj_scopes_ = std::move(saved_obj_scopes);
    stmt_temps_ = std::move(saved_temps);
    loops_ = std::move(saved_loops);
    open_labels_ = saved_open;
    param_count_ = saved_params;
    expr_depth_ = saved_depth;
    fn_result_ = saved_result;
    fp_local_ = saved_fp;
    sret_slot_ = saved_sret;
    cur_this_type_ = saved_this;
    fn_ret_user_ = saved_ret_user;
    fn_out_types_ = saved_out_types;
    fn_multi_rets_ = saved_multi;
    fn_ret_vec_ = saved_ret_vec;
    fn_ret_map_ = saved_ret_map;
    fn_ret_expected_ = saved_ret_expected;
    in_member_default_ = saved_in_default;
    default_addr_local_ = saved_default_addr;
    cur_fn_name_ = saved_fn_name;
    in_dtor_ = saved_in_dtor;
    try_exit_stack_ = std::move(saved_try_exit);
    try_obj_depth_ = std::move(saved_try_depth);
    return true;
}

auto Emitter::emit_generic_type_construct(std::string_view name, ValueTy& out) -> bool {
    auto git = generic_types_.find(std::string{name});
    if (git == generic_types_.end()) return bail(std::format("'{}' 不是泛型类型", name));
    const auto gt = git->second;
    (void)take();  // 类型名
    if (!match(Tok::lt)) return bail("泛型类型缺少 '<'");
    wasm::ValType iw = wasm::ValType::empty;
    std::uint32_t iu = kNoSlot;
    if (kind() == Tok::kw_i64) {
        iw = wasm::ValType::i64;
        (void)take();
    } else if (kind() == Tok::kw_i32) {
        iw = wasm::ValType::i32;
        (void)take();
    } else if (kind() == Tok::kw_f64) {
        iw = wasm::ValType::f64;
        (void)take();
    } else if (kind() == Tok::identifier) {
        iu = type_index_of_name(text());
        if (iu == kNoSlot) return bail("泛型类型实参不是已声明的用户值类型");
        (void)take();
    } else {
        return bail("泛型类型实参不在子集内");
    }
    if (!consume_type_gt()) return bail("泛型类型缺少 '>'");
    if (!match(Tok::l_paren)) return bail("泛型类型构造缺少 '('");
    if (!match(Tok::r_paren)) return bail("泛型类型构造只支持空构造");
    std::string inst_name = std::format("{}${}", name,
                                        iu != kNoSlot ? std::format("u{}", iu)
                                                      : (iw == wasm::ValType::i64   ? "i64"
                                                         : iw == wasm::ValType::i32 ? "i32"
                                                                                    : "f64"));
    std::uint32_t type = kNoSlot;
    const auto found = generic_type_instances_.find(inst_name);
    if (found != generic_type_instances_.end()) {
        type = found->second;
    } else {
        const auto saved_cur = cur_;
        const auto saved_name = type_param_name_;
        const auto saved_wasm = type_param_wasm_;
        const auto saved_user = type_param_user_;
        synth_names_.push_back(inst_name);
        type_param_name_ = gt.type_params.empty() ? std::string_view{} : std::string_view{gt.type_params[0]};
        type_param_wasm_ = iw;
        type_param_user_ = iu;
        cur_ = gt.body_start + 1;  // `{` 之后
        if (!parse_type_body(synth_names_.back(), true, false, false)) {
            type_param_name_ = saved_name;
            type_param_wasm_ = saved_wasm;
            type_param_user_ = saved_user;
            cur_ = saved_cur;
            return false;
        }
        type = type_by_name_[synth_names_.back()];
        type_param_name_ = saved_name;
        type_param_wasm_ = saved_wasm;
        type_param_user_ = saved_user;
        cur_ = saved_cur;
        generic_type_instances_[inst_name] = type;
    }
    const auto addr = alloc_object_slot(type);
    emit_zero_init(type, addr);
    emit_member_defaults(type, addr);
    cb_.local_get(addr);
    out = ValueTy{wasm::ValType::i32};
    out.user_type = type;
    out.fresh = true;
    return true;
}

auto Emitter::emit_generic_call(std::string_view name, const Token& name_tok, ValueTy& out)
    -> bool {
    auto git = generic_fns_.find(std::string{name});
    if (git == generic_fns_.end()) return bail(std::format("'{}' 不是泛型函数", name));
    const auto gen = git->second;
    if (!match(Tok::l_paren)) return bail("调用缺少 '('");
    std::vector<ValueTy> args{};
    if (kind() != Tok::r_paren) {
        for (;;) {
            ValueTy a{};
            if (!emit_expr(a, wasm::ValType::empty)) return false;
            args.push_back(a);
            if (match(Tok::comma)) continue;
            break;
        }
    }
    if (!match(Tok::r_paren)) return bail("调用缺少 ')'");
    if (args.size() != gen.param_types.size()) {
        return bail(std::format("泛型 '{}' 的实参个数与形参不符", name));
    }
    // 实参值先落局部（栈顶先存：逆序，避免类型错位）。
    std::vector<std::uint32_t> arg_locs(args.size(), kNoSlot);
    for (std::size_t i = args.size(); i-- > 0;) {
        if (args[i].type == wasm::ValType::empty) return bail("泛型实参是 void 表达式");
        const auto l = alloc_local(args[i].type);
        cb_.local_set(l);
        arg_locs[i] = l;
    }
    std::vector<wasm::ValType> inst(args.size());
    std::vector<std::uint32_t> inst_user(args.size(), kNoSlot);
    for (std::size_t i = 0; i < args.size(); ++i) {
        inst[i] = args[i].type;
        inst_user[i] = args[i].user_type;
    }
    // 数值统一：deduced / 同一类型参数的多份实参按 AST 语义隐式加宽到最宽。
    {
        const auto rank = [](wasm::ValType v) {
            if (v == wasm::ValType::f64) return 3;
            if (v == wasm::ValType::i64) return 2;
            if (v == wasm::ValType::i32) return 1;
            return 0;
        };
        wasm::ValType unify = inst[0];
        for (const auto v : inst) {
            if (rank(v) > rank(unify)) unify = v;
        }
        if (rank(unify) > 0) {
            for (std::size_t i = 0; i < inst.size(); ++i) {
                const bool widenable = gen.param_types[i].empty() ||
                    (std::find(gen.type_params.begin(), gen.type_params.end(),
                               gen.param_types[i]) != gen.type_params.end());
                if (widenable && rank(inst[i]) > 0 && inst[i] != unify) {
                    inst[i] = unify;
                }
            }
        }
    }
    // 类型参数一致性：同名 `T` 的实参类型必须一致（否则交给 AST 报错）。
    {
        std::map<std::string, std::string> tp_types{};
        for (std::size_t i = 0; i < args.size(); ++i) {
            const auto& pt = gen.param_types[i];
            if (pt.empty()) continue;
            if (std::find(gen.type_params.begin(), gen.type_params.end(), pt) ==
                gen.type_params.end()) {
                continue;
            }
            const auto k = type_key(args[i]);
            const auto found2 = tp_types.find(pt);
            if (found2 != tp_types.end() && found2->second != k) {
                return bail(std::format("泛型 '{}' 的类型参数 '{}' 实参类型不一致", name, pt));
            }
            tp_types[pt] = k;
        }
    }
    // 返回类型
    wasm::ValType ret = wasm::ValType::empty;
    std::uint32_t ret_user = kNoSlot;
    bool ret_is_str = false;
    bool ret_is_bool = false;
    if (!gen.ret_type.empty()) {
        std::size_t src = 0;  // 返回类型来源的实参下标
        bool from_param = (gen.ret_type == "_");
        if (!from_param &&
            std::find(gen.type_params.begin(), gen.type_params.end(), gen.ret_type) !=
                gen.type_params.end()) {
            for (std::size_t i = 0; i < gen.param_types.size(); ++i) {
                if (gen.param_types[i] == gen.ret_type) {
                    src = i;
                    from_param = true;
                    break;
                }
            }
        }
        ret = inst[src];
        ret_user = inst_user[src];
        ret_is_str = args[src].is_str;
        ret_is_bool = args[src].is_bool;
    }
    // concept 约束求值（编译期）：不满足直接回退 AST 报错。
    for (std::size_t i = 0; i < gen.type_params.size(); ++i) {
        const std::string cstr = i < gen.param_constraints.size() ? gen.param_constraints[i]
                                                                  : std::string{};
        if (cstr.empty()) continue;
        std::size_t src = kNoSlot;
        for (std::size_t j = 0; j < gen.param_types.size(); ++j) {
            if (gen.param_types[j] == gen.type_params[i] || gen.param_types[j].empty()) {
                src = j;
                break;
            }
        }
        if (src == kNoSlot) continue;
        if (!eval_concept(cstr, inst[src], inst_user[src])) return false;
    }
    std::string key{name};
    for (const auto& a : args) key += "|" + type_key(a);
    std::uint32_t slot = kNoSlot;
    const auto found = generic_instances_.find(key);
    if (found != generic_instances_.end()) {
        slot = found->second;
    } else {
        wasm::FuncType ft{};
        for (const auto v : inst) ft.params.push_back(v);
        if (ret != wasm::ValType::empty) ft.results.push_back(ret);
        synth_names_.push_back(std::format("{}${}", name, generic_instances_.size()));
        slot = reserve_slot(synth_names_.back(), std::move(ft), pos_of(name_tok), false);
        slots_[slot].ret_user = ret_user;
        generic_instances_[key] = slot;
        if (!emit_generic_body(slot, gen, inst, inst_user, ret, ret_user)) return false;
    }
    const auto& s = slots_[slot];
    for (std::size_t i = 0; i < arg_locs.size(); ++i) {
        cb_.local_get(arg_locs[i]);
        if (args[i].type != inst[i]) {
            ValueTy widened = args[i];
            if (!coerce(widened, inst[i])) return false;
        }
    }
    cb_.call(s.funcidx);
    out = ValueTy{ret};
    out.user_type = ret_user;
    out.is_str = ret_is_str;
    out.is_bool = ret_is_bool;
    return true;
}

auto Emitter::emit_toplevel_function() -> bool {
    // 泛型声明预扫描：`<T: type>` 或形参列表里出现无 `:` 的形参 → 交给单态化路径。
    {
        std::size_t i = cur_ + 1;
        if (i < toks().size() && toks()[i].kind == Tok::colon) {
            ++i;
            if (i < toks().size() && toks()[i].kind == Tok::lt) {
                return emit_generic_function();
            }
            if (i < toks().size() && toks()[i].kind == Tok::l_paren) {
                // 形参状态机：每个形参 = [modifier] 名字 [':' 类型]。
                int depth = 0;
                bool expect_name = true;
                for (; i < toks().size(); ++i) {
                    const auto k = toks()[i].kind;
                    if (k == Tok::l_paren) {
                        ++depth;
                        continue;
                    }
                    if (k == Tok::r_paren) {
                        if (--depth == 0) break;
                        continue;
                    }
                    if (depth != 1) continue;
                    if (k == Tok::comma) {
                        expect_name = true;
                        continue;
                    }
                    if (!expect_name) continue;  // 类型 token（跳过）
                    if (k == Tok::kw_in || k == Tok::kw_inout || k == Tok::kw_move ||
                        k == Tok::kw_out || k == Tok::kw_copy || k == Tok::kw_forward) {
                        continue;  // 修饰符
                    }
                    if (k == Tok::kw_this) {
                        expect_name = false;  // `this` 之后是逗号或 `)`（无显式类型）
                        continue;
                    }
                    if (k == Tok::identifier) {
                        if (i + 1 < toks().size() && (toks()[i + 1].kind == Tok::colon ||
                                                      toks()[i + 1].kind == Tok::ellipsis)) {
                            expect_name = false;  // 名字有类型（含变长 `xs...: T`）：跳过类型
                        } else {
                            return emit_generic_function();  // 无类型形参 → 泛型
                        }
                    }
                }
            }
        }
    }
    const Token name_tok = at();
    const auto raw_name = text();
    // 前向用户类型：签名里出现未声明类型名 → 延迟到类型声明之后回放。
    {
        const auto sig_start = cur_;
        if (!signature_types_known()) {
            if (!skip_function_decl()) return false;
            const auto sig_end = cur_;
            deferred_funcs_.push_back({std::string{raw_name}, {sig_start, sig_end}});
            return true;
        }
    }
    // namespace 前缀下的名字需要稳定存储（string_view 会存进槽表）。
    std::string_view name = raw_name;
    if (!ns_prefix_.empty()) {
        synth_names_.push_back(ns_prefix_ + std::string{raw_name});
        name = synth_names_.back();
    }
    cur_fn_name_ = name;
    (void)take();  // 名字
    if (!match(Tok::colon)) return bail("顶层声明形态不在子集内（只支持函数定义）");
    if (kind() != Tok::l_paren) return bail("顶层声明不是函数（子集只支持函数定义）");

    // 形参表：`(a: i32, b: i32)`；用户类型形参在线性内存里按地址传递。
    wasm::FuncType type{};
    std::vector<std::string_view> param_names{};
    std::vector<bool> param_is_bool{};
    std::vector<std::uint32_t> param_users{};
    std::vector<ThisMode> param_modes{};
    std::vector<bool> param_is_str{};
    std::vector<std::optional<VecInfo>> param_vecs{};
    std::vector<std::optional<MapInfo>> param_maps{};
    std::vector<wasm::ValType> param_out{};
    std::vector<std::optional<std::pair<wasm::ValType, std::uint64_t>>> param_defaults{};
    bool param_out_seen = false;
    VecInfo vararg_vec{};
    bool has_vararg = false;
    std::optional<VecInfo> ret_vec{};
    std::optional<MapInfo> ret_map{};
    (void)take();  // '('
    if (kind() != Tok::r_paren) {
        for (;;) {
            ThisMode mode = ThisMode::none;
            if (match(Tok::kw_in)) {
                mode = ThisMode::in;
            } else if (match(Tok::kw_inout)) {
                mode = ThisMode::inout;
            } else if (match(Tok::kw_move)) {
                mode = ThisMode::move_;
            } else if (match(Tok::kw_out)) {
                mode = ThisMode::out;
            } else {
                (void)match(Tok::kw_copy);
                (void)match(Tok::kw_forward);
            }
            param_defaults.push_back(std::nullopt);
            if (kind() == Tok::identifier && kind(1) == Tok::ellipsis) {
                // 变长参数：`xs...: T` → 函数内是 std::vector<T>。
                const auto vname = text();
                (void)take();  // 名字
                (void)take();  // ...
                if (!match(Tok::colon)) return bail("变长参数缺少 ':'");
                wasm::ValType et = wasm::ValType::empty;
                if (!parse_type(et)) return false;
                VecInfo vi{};
                vi.elem_type = et;
                vi.elem_size = (et == wasm::ValType::i64 || et == wasm::ValType::f64) ? 8 : 4;
                param_users.push_back(kNoSlot);
                param_is_bool.push_back(false);
                param_is_str.push_back(false);
                param_vecs.push_back(vi);
                param_maps.push_back(std::nullopt);
                param_names.push_back(vname);
                param_modes.push_back(mode);
                type.params.push_back(wasm::ValType::i32);  // 12 字节头地址
                vararg_vec = vi;
                has_vararg = true;
                if (match(Tok::comma)) continue;
                break;
            }
            if (kind() != Tok::identifier) return bail("形参名必须是标识符");
            if (param_out_seen && mode != ThisMode::out) {
                return bail("`out` 形参必须全部在形参表末尾（交错形态交给 AST 路径）");
            }
            if (mode == ThisMode::out) param_out_seen = true;
            const auto param_name = text();
            (void)take();
            if (!match(Tok::colon)) {
                return bail("形参必须写成 `名字: 类型`（修饰符 in/out/inout/move 只在用户类型上支持）");
            }
            if (at_std_string_type()) {
                if (mode == ThisMode::inout || mode == ThisMode::out) {
                    return bail("字符串 `inout`/`out` 形参不在直发子集内（交给 AST 报 E_LOW_0300）");
                }
                if (!match_std_string_type()) return bail("`std::string` 形参解析失败");
                param_users.push_back(kNoSlot);
                param_is_bool.push_back(false);
                param_is_str.push_back(true);
                param_vecs.push_back(std::nullopt);
                param_maps.push_back(std::nullopt);
                param_names.push_back(param_name);
                param_modes.push_back(mode);
                type.params.push_back(wasm::ValType::i32);
                if (match(Tok::comma)) continue;
                break;
            }
            if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon) {
                // 容器形参：vector（12 字节头地址）/ map、set（宿主句柄）/ pair（用户类型地址）。
                const auto ct = text(2);
                VecInfo vi{};
                MapInfo mi{};
                std::uint32_t pair_t = kNoSlot;
                bool is_vec = false;
                bool is_map = false;
                if (ct == "vector") {
                    if (!parse_vec_type(vi)) return false;
                    is_vec = true;
                } else if (ct == "map" || ct == "set") {
                    (void)take();
                    (void)take();
                    (void)take();
                    if (ct == "map") {
                        if (!parse_map_type(mi)) return false;
                    } else {
                        if (!parse_set_type(mi)) return false;
                    }
                    is_map = true;
                } else if (ct == "pair") {
                    if (mode == ThisMode::inout || mode == ThisMode::out) {
                        return bail("pair 的 `inout`/`out` 形参不在直发子集内");
                    }
                    if (!parse_pair_type(pair_t)) return false;
                } else {
                    return bail(std::format("形参类型 `std::{}` 不在直发子集内", ct));
                }
                if ((is_vec || is_map) &&
                    (mode == ThisMode::inout || mode == ThisMode::out)) {
                    return bail("容器的 `inout`/`out` 形参不在直发子集内");
                }
                param_users.push_back(pair_t);
                param_is_bool.push_back(false);
                param_is_str.push_back(false);
                param_vecs.push_back(is_vec ? std::optional<VecInfo>(vi) : std::nullopt);
                param_maps.push_back(is_map ? std::optional<MapInfo>(mi) : std::nullopt);
                param_names.push_back(param_name);
                param_modes.push_back(mode);
                type.params.push_back(wasm::ValType::i32);
                if (match(Tok::comma)) continue;
                break;
            }
            if (kind() == Tok::identifier) {
                const auto user = type_index_of_name(text());
                if (user == kNoSlot) {
                    return bail("形参类型名不是已声明的用户值类型（顺序敏感）");
                }
                (void)take();
                // 后缀糖：`T'` = in（只读）、`T&` = inout（写穿）、`T&&` = move。
                if (kind() == Tok::apostrophe) {
                    (void)take();
                    mode = ThisMode::in;
                } else if (kind() == Tok::amp) {
                    (void)take();
                    (void)match(Tok::amp);
                    mode = ThisMode::inout;
                }
                param_users.push_back(user);
                param_vecs.push_back(std::nullopt);
                param_maps.push_back(std::nullopt);
                param_is_bool.push_back(false);
                param_is_str.push_back(false);
                param_names.push_back(param_name);
                param_modes.push_back(mode);
                type.params.push_back(wasm::ValType::i32);
                if (match(Tok::comma)) continue;
                break;
            }
            const bool param_bool = (kind() == Tok::kw_bool);
            if (mode == ThisMode::inout) {
                // 标量 inout 的写回走"额外 result + 调用点写回"，直发器尚未实现；
                // 绝不能按普通值参数编译（那会静默丢掉写回）。
                return bail("标量 `inout` 形参不在直发子集内（写回协议待后续阶段）");
            }
            wasm::ValType param_type = wasm::ValType::empty;
            if (!parse_type(param_type)) return false;
            // 形参默认值：`lo: i64 = 0`（只支持字面量）。
            if (match(Tok::eq)) {
                if (kind() == Tok::int_lit) {
                    std::int64_t v = 0;
                    if (syntax::parse_int_literal(ts_.text_of(at()), v) != ErrCode::none) {
                        return bail("形参默认值无法解析");
                    }
                    (void)take();
                    param_defaults.back() = std::make_pair(param_type, static_cast<std::uint64_t>(v));
                } else if (kind() == Tok::float_lit) {
                    double d = 0.0;
                    if (syntax::parse_float_literal(ts_.text_of(at()), d) != ErrCode::none) {
                        return bail("形参默认值无法解析");
                    }
                    (void)take();
                    param_defaults.back() = std::make_pair(param_type, std::bit_cast<std::uint64_t>(d));
                } else if (kind() == Tok::kw_true || kind() == Tok::kw_false) {
                    param_defaults.back() =
                        std::make_pair(param_type, (kind() == Tok::kw_true) ? 1ull : 0ull);
                    (void)take();
                } else {
                    return bail("形参默认值只支持字面量");
                }
            }
            param_users.push_back(kNoSlot);
            param_is_bool.push_back(param_bool);
            param_vecs.push_back(std::nullopt);
            param_maps.push_back(std::nullopt);
            param_is_str.push_back(false);
            param_names.push_back(param_name);
            param_modes.push_back(mode);
            if (mode == ThisMode::out) {
                // `out` 形参：不占 wasm 形参，作为额外 result（调用点写回）。
                param_out.push_back(param_type);
            } else {
                type.params.push_back(param_type);
            }
            if (match(Tok::comma)) continue;
            break;
        }
    }
    if (!match(Tok::r_paren)) return bail("形参表缺少 ')'");
    if (name == "main" && !param_names.empty()) {
        return bail("main 带形参（argv）不在直发子集内（交给 AST 路径）");
    }

    // 契约：`pre(cond)` / `post(r: cond)`（可多条；条件 token 区间稍后回放）。
    pre_clauses_.clear();
    post_clauses_.clear();
    while (kind() == Tok::identifier && (text() == "pre" || text() == "post")) {
        const bool is_pre = text() == "pre";
        (void)take();
        if (!match(Tok::l_paren)) return bail("契约缺少 '('");
        std::string post_name{};
        if (!is_pre) {
            if (kind() != Tok::identifier) return bail("post 缺少结果名");
            post_name = text();
            (void)take();
            if (!match(Tok::colon)) return bail("post 缺少 ':'");
        }
        const auto start = cur_;
        int depth = 0;
        bool found = false;
        while (!at_end()) {
            const auto k = kind();
            if (k == Tok::l_paren) {
                ++depth;
            } else if (k == Tok::r_paren) {
                if (depth == 0) {
                    found = true;
                    break;
                }
                --depth;
            }
            (void)take();
        }
        if (!found) return bail("契约缺少 ')'");
        const auto end = cur_;
        (void)take();
        if (is_pre) {
            pre_clauses_.push_back({start, end});
        } else {
            post_clauses_.push_back(PostClause{post_name, start, end});
        }
    }

    bool result_is_bool = false;
    bool ret_is_str = false;
    std::uint32_t ret_user = kNoSlot;
    std::uint32_t ret_expected = kNoSlot;
    bool has_sret = false;
    std::vector<wasm::ValType> multi_rets{};
    if (match(Tok::arrow)) {
        if (kind() == Tok::identifier && text() == "_") {
            return bail("返回类型推导 `-> _` 不在本子集内（只有被前向引用时才有 E_SEM_0008）");
        }
        if (kind() == Tok::l_paren) {
            // 多值返回：`-> (q: i64, r: i64)`
            (void)take();
            while (kind() != Tok::r_paren) {
                if (kind() != Tok::identifier) return bail("多值返回的字段名必须是标识符");
                (void)take();
                if (!match(Tok::colon)) return bail("多值返回缺少 ':'");
                wasm::ValType rt = wasm::ValType::empty;
                if (!parse_type(rt)) return false;
                type.results.push_back(rt);
                multi_rets.push_back(rt);
                if (match(Tok::comma)) continue;
                break;
            }
            if (!match(Tok::r_paren)) return bail("多值返回缺少 ')'");
            if (multi_rets.size() > 16) {
                return bail("多值返回超过 16 个分量（交给 AST 报 E_LOW_0300）");
            }
        } else if (at_std_string_type()) {
            if (!match_std_string_type()) return bail("`std::string` 返回类型解析失败");
            ret_is_str = true;
            result_is_bool = false;
            type.results.push_back(wasm::ValType::i32);
        } else if (kind() == Tok::identifier && text() == "std" && kind(1) == Tok::colon_colon) {
            // 容器返回：vector 走 sret（12 字节头写回目的地址）、map/set 返回句柄。
            const auto ct = text(2);
            if (ct == "vector") {
                VecInfo vi{};
                if (!parse_vec_type(vi)) return false;
                ret_vec = vi;
                has_sret = true;
            } else if (ct == "map" || ct == "set") {
                (void)take();
                (void)take();
                (void)take();
                MapInfo mi{};
                if (ct == "map") {
                    if (!parse_map_type(mi)) return false;
                } else {
                    if (!parse_set_type(mi)) return false;
                }
                ret_map = mi;
                type.results.push_back(wasm::ValType::i32);
            } else if (ct == "pair") {
                std::uint32_t pt = kNoSlot;
                if (!parse_pair_type(pt)) return false;
                ret_user = pt;
                has_sret = true;
            } else if (ct == "expected") {
                (void)take();
                (void)take();
                (void)take();
                std::uint32_t et = kNoSlot;
                if (!parse_expected_type(et)) return false;
                ret_user = et;
                ret_expected = et;
                has_sret = true;
            } else {
                return bail(std::format("返回类型 `std::{}` 不在直发子集内", ct));
            }
        } else if (kind() == Tok::identifier) {
            const auto user = type_index_of_name(text());
            if (user == kNoSlot) return bail("返回类型名不是已声明的用户值类型（顺序敏感）");
            (void)take();
            ret_user = user;
            has_sret = true;
        } else {
            result_is_bool = (kind() == Tok::kw_bool);
            wasm::ValType result = wasm::ValType::empty;
            if (!parse_type(result)) return false;
            type.results.push_back(result);
        }
    }
    if (!param_out.empty() && !multi_rets.empty()) {
        return bail("`out` 形参与多值返回组合不在子集内（交给 AST 报 E_LOW_0300）");
    }
    for (const auto ot : param_out) type.results.push_back(ot);  // out 形参的写回结果
    if (has_sret) type.params.push_back(wasm::ValType::i32);  // 隐藏的返回地址（最后一个形参）

    // 函数槽：已被签名收集预留过就复用（索引不变），否则现在占一格。
    const bool was_reserved = slot_of(name) != kNoSlot;
    std::uint32_t index = slot_of(name);
    if (index == kNoSlot) {
        index = reserve_slot(name, type, pos_of(name_tok), false);
    } else if (!(slots_[index].type == type)) {
        if (slots_[index].type.params.size() == type.params.size()) {
            // 同参数个数的重载（类型级决议）不在直发子集内 → 交给 AST。
            return bail("同参数个数的重载不在直发子集内（交给 AST 的 FEAT-OVERLOAD-001）");
        }
        // 重载：同名但参数个数不同 → 唯一化 `name$<参数个数>`。
        synth_names_.push_back(std::string{name} + "$" + std::to_string(type.params.size()));
        name = synth_names_.back();
        index = slot_of(name);
        if (index == kNoSlot) {
            index = reserve_slot(name, type, pos_of(name_tok), false);
        } else if (!(slots_[index].type == type)) {
            return bail("函数签名与前向签名收集不一致");
        }
    }
    slots_[index].bool_result = result_is_bool;
    slots_[index].ret_user = ret_user;
    slots_[index].ret_is_str = ret_is_str;
    slots_[index].ret_expected = ret_expected;
    slots_[index].has_sret = has_sret;
    slots_[index].param_users = param_users;
    slots_[index].param_bools = param_is_bool;
    slots_[index].param_modes = param_modes;
    slots_[index].param_is_str = param_is_str;
    slots_[index].out_types = param_out;
    slots_[index].param_defaults = param_defaults;
    slots_[index].has_vararg = has_vararg;
    slots_[index].vararg_vec = vararg_vec;
    slots_[index].param_vecs = param_vecs;
    slots_[index].param_maps = param_maps;
    slots_[index].ret_vec = ret_vec;
    slots_[index].ret_map = ret_map;
    FnSlot& slot = slots_[index];

    // 重复定义：同一个名字的第二个函数体。wasm 的导出按名字去重，静默覆盖会让"导出表"
    // 与源码里看到的定义对不上（链接期也会拿到后一个定义）——必须当场报 E_SEMA_0204。
    // 原型（无函数体）不在此列：它只是给前向引用占位。
    if (slot.defined && kind() != Tok::semicolon) {
        return fail_with(ErrCode::sema_duplicate_symbol, name_tok,
                         std::format("函数 '{}' 重复定义（第一处定义在 {}:{}）",
                                     name, slot.pos.line, slot.pos.col));
    }

    // 原型（`f: (a: i32) -> i32;`）：
    //   * 被前向引用预留过 ⇒ 允许留空，模块收尾报 E_SEM_0002（初稿 §12.1 的槽位断言）；
    //   * 没人引用过 ⇒ 子集外（AST 路径会报它自己的 E_LOW_0300），整体回退。
    if (match(Tok::semicolon)) {
        if (slot.defined) return bail("重复的函数定义");
        if (!was_reserved) return bail("函数原型（无函数体）不在子集内");
        return true;
    }
    if (kind() == Tok::identifier && text() == "requires") {
        (void)take();
        bool ok = false;
        if (!eval_const_bool(ok)) return false;
        if (!ok) return bail("requires 约束不满足（声明不可用，交给 AST 路径）");
    }
    if (!match(Tok::eq)) return bail("函数声明缺少 '='（子集只支持 `= { ... }` / `= expr;`）");
    // —— 函数体：新作用域、新 local 区段、新指令缓冲 ——
    cb_ = wasm::CodeBuilder{};
    locals_.clear();
    scopes_.clear();
    scopes_.emplace_back();
    obj_scopes_.clear();
    stmt_temps_.clear();
    loops_.clear();
    open_labels_ = 0;
    param_count_ = static_cast<std::uint32_t>(type.params.size());
    expr_depth_ = 0;
    fn_result_ = (!multi_rets.empty() || !param_out.empty() || ret_vec.has_value() ||
                  ret_map.has_value())
                     ? wasm::ValType::empty
                     : (type.results.empty() ? wasm::ValType::empty : type.results[0]);
    fn_ret_user_ = ret_user;
    fn_ret_vec_ = ret_vec;
    fn_ret_map_ = ret_map;
    fn_ret_expected_ = ret_expected;
    fn_multi_rets_ = multi_rets;
    fn_out_types_ = param_out;
    fp_local_ = kNoSlot;
    sret_slot_ = has_sret ? static_cast<std::uint32_t>(type.params.size() - 1) : kNoSlot;
    cur_this_type_ = kNoSlot;
    in_member_default_ = false;
    default_addr_local_ = kNoSlot;
    // 参数层：move 形参的对象在这里析构；函数体 emit_block 会再压一层。
    obj_scopes_.emplace_back();
    std::vector<std::uint32_t> out_locs{};
    std::size_t out_index = 0;
    for (std::size_t p = 0; p < param_names.size(); ++p) {
        if (param_modes[p] == ThisMode::out) {
            if (out_index >= param_out.size()) return bail("内部错误：out 形参类型表不匹配");
            const auto l = alloc_local(param_out[out_index++]);
            Binding b{l, param_out[out_index - 1]};
            declare_name(param_names[p], b);
            out_locs.push_back(l);
            continue;
        }
        Binding param_binding{static_cast<std::uint32_t>(p), type.params[p]};
        param_binding.is_bool = param_is_bool[p];
        param_binding.is_str = param_is_str[p];
        param_binding.user_type = param_users[p];
        param_binding.vec = param_vecs[p];
        param_binding.map = param_maps[p];
        // `in`/copy 的用户类型形参只读借用；`inout`/`move` 直接指向调用者对象。
        param_binding.readonly_object =
            (param_users[p] != kNoSlot) &&
            (param_modes[p] == ThisMode::in || param_modes[p] == ThisMode::none);
        // `move` 用户类型形参：所有权转到本帧，返回/出口要析构它。
        if (param_users[p] != kNoSlot && param_modes[p] == ThisMode::move_) {
            const auto live = alloc_local(wasm::ValType::i32);
            cb_.i32_const(1);
            cb_.local_set(live);
            param_binding.live_local = live;
            obj_scopes_.back().push_back(
                ObjEntry{static_cast<std::uint32_t>(p), live, param_users[p]});
        }
        declare_name(param_names[p], param_binding);
    }

    if (!emit_pre_checks()) return false;
    bool terminates = false;
    if (kind() == Tok::l_brace) {
        if (!emit_block(terminates)) return false;
    } else if (has_sret) {
        ValueTy value{};
        if (!emit_expr(value, wasm::ValType::i32)) return false;
        if (value.user_type != ret_user) return bail("函数体表达式类型与用户类型返回不一致");
        const auto src = alloc_local(wasm::ValType::i32);
        cb_.local_set(src);
        emit_sret_store(ret_user, src);
        restore_frame();
        cb_.return_();
        terminates = true;
        (void)match(Tok::semicolon);
    } else {
        // 简写体 `= expr;`：值函数的尾值即返回值；void 函数丢弃值。
        ValueTy value{};
        if (!emit_expr(value, fn_result_)) return false;
        if (fn_result_ == wasm::ValType::empty) {
            if (value.type != wasm::ValType::empty) cb_.drop();
        } else {
            if (!coerce(value, fn_result_)) return false;
            if (value.type != fn_result_) return bail("函数体表达式类型与返回类型不一致");
            restore_frame();
            cb_.return_();
        }
        terminates = true;
        (void)match(Tok::semicolon);
    }
    (void)match(Tok::semicolon);  // `};` 允许
    if (!param_out.empty()) {
        // 块体结束：按声明顺序压 out 值并返回（额外的 result 段）。
        for (const auto l : out_locs) cb_.local_get(l);
        cb_.return_();
        terminates = true;
    }
    if ((fn_result_ != wasm::ValType::empty || has_sret) && !terminates) {
        return bail("值函数的函数体没有显式 return（子集要求显式 return）");
    }
    if (open_labels_ != 0) return bail("内部错误：控制块未配平");
    // 值函数的所有路径都以 `return` 收尾时，函数体末尾的"落点"在**语法上**仍可达
    // （最后一条语句是 if 的 `end`，块类型为空）。发一条 `unreachable` 把校验器的
    // 栈状态切到多态：合法、且代价 1 字节；一旦真有条路径漏了 return，它会立刻 trap，
    // 而不是把栈上的垃圾当返回值。
    if (terminates) {
        cb_.unreachable();
    } else {
        // 函数体块已经析构并弹出自己那层；剩下的是参数层（move 形参）。
        for (auto s = obj_scopes_.rbegin(); s != obj_scopes_.rend(); ++s) {
            for (auto it = s->rbegin(); it != s->rend(); ++it) emit_destroy_object(*it);
        }
        restore_frame();
    }
    cb_.end();  // 函数体结束
    // 函数体先不 define：里面可能有待回填的全局引用（全局允许定义在函数之后）。
    // 收尾统一回填后再交给模块（§12.1 占位符 + 回填）。
    {
        DeferredBody body{};
        body.funcidx = slots_[index].funcidx;
        body.locals = locals_;
        body.code = std::move(cb_).take();
        body.globals = std::move(cur_pending_globals_);
        cur_pending_globals_.clear();
        deferred_bodies_.push_back(std::move(body));
    }
    // 注意：不能用一个跨函数体存活的 `FnSlot&`——函数体里的前向引用会让 `slots_` 增长
    // （vector 重新分配），引用会悬垂。这里按索引重新取。
    slots_[index].defined = true;
    return true;
}

auto Emitter::finish_module() -> Result {
    Result result{};
    if (failed()) {
        result.outcome = outcome_;
        result.fallback_reason = std::move(reason_);
        result.fallback_pos = fallback_pos_;
        result.diagnostics = std::move(diags_);
        return result;
    }
    // 模块收尾断言：所有预留槽都已填（§12.1：未填 = E_SEM_0002）。
    for (const auto& slot : slots_) {
        if (slot.defined) continue;
        Diagnostic diag{};
        diag.code = ErrCode::sema_unknown_identifier;
        diag.pos = slot.pos;
        diag.span = Span{slot.pos.offset, slot.pos.offset};
        if (slot.deduced) {
            diag.message = std::format(
                "E_SEM_0008: deduced-return function must be defined before use（'{}' 被前向引用，"
                "但它的返回类型由函数体推导——先定义它，或写显式返回类型）",
                slot.name);
        } else {
            diag.message = std::format(
                "E_SEM_0002: 未定义符号 '{}'（函数槽已预留但模块收尾仍未填充）", slot.name);
        }
        result.outcome = Outcome::error;
        result.diagnostics.push_back(std::move(diag));
        return result;
    }
    // 回填延迟函数体里的全局引用，然后交给模块（§12.1 占位符 + 回填）。
    // vtable：实现类型的方法表（数据段；4 字节对齐；每槽 = 方法 funcidx，末尾虚析构）。
    {
        for (std::uint32_t ti = 0; ti < types_.size(); ++ti) {
            const auto& td = types_[ti];
            if (!td.defined || td.is_interface) continue;
            std::uint32_t iface = kNoSlot;
            for (const auto& f : td.fields) {
                if (f.kind == FieldKind::user && f.user_type != kNoSlot &&
                    types_[f.user_type].is_interface) {
                    iface = f.user_type;
                    break;
                }
            }
            if (iface == kNoSlot) continue;
            while (string_blob_.size() % 4 != 0) string_blob_.push_back(0);
            vtable_addr_[ti] = static_cast<std::uint32_t>(kDataBase + string_blob_.size());
            const auto put_slot = [&](std::int32_t v) {
                for (int k = 0; k < 4; ++k) {
                    string_blob_.push_back(static_cast<char>((v >> (k * 8)) & 0xFF));
                }
            };
            for (const auto& vm : types_[iface].methods) {
                std::int32_t slot = 0;
                for (const auto& m : td.methods) {
                    if (m.name == vm.name && m.slot != kNoSlot) {
                        slot = static_cast<std::int32_t>(slots_[m.slot].funcidx);
                        break;
                    }
                }
                put_slot(slot);
            }
            std::int32_t dslot = 0;
            if (td.has_dtor && td.dtor_slot != kNoSlot) {
                dslot = static_cast<std::int32_t>(slots_[td.dtor_slot].funcidx);
            }
            put_slot(dslot);
        }
    }
    for (auto& body : deferred_bodies_) {
        for (const auto& patch : body.globals) {
            const auto* gv = find_global(patch.name);
            if (gv == nullptr) {
                Diagnostic diag{};
                diag.code = ErrCode::sema_unknown_identifier;
                diag.pos = patch.at;
                diag.span = Span{patch.at.offset, patch.at.offset};
                diag.message = std::format(
                    "E_SEM_0002: 未定义符号 '{}'（直发器按模块级标量占位，但模块收尾仍未定义）",
                    patch.name);
                result.outcome = Outcome::error;
                result.diagnostics.push_back(std::move(diag));
                return result;
            }
            if (gv->type != patch.value_type) {
                Diagnostic diag{};
                diag.code = ErrCode::sema_type_mismatch;
                diag.pos = patch.at;
                diag.span = Span{patch.at.offset, patch.at.offset};
                diag.message = std::format(
                    "E_SEMA_0201: 模块级标量 '{}' 的类型是 {}，使用处按 {} 占位（占位回填时类型不符）",
                    patch.name, wasm::valtype_name(gv->type),
                    wasm::valtype_name(patch.value_type));
                result.outcome = Outcome::error;
                result.diagnostics.push_back(std::move(diag));
                return result;
            }
            auto v = gv->index;
            for (std::size_t i = 0; i < 5; ++i) {
                auto b = static_cast<std::uint8_t>(v & 0x7Fu);
                v >>= 7;
                if (i < 4) b |= 0x80u;
                body.code[patch.pos + i] = static_cast<std::byte>(b);
            }
        }
        // vptr 占位回填（i32.const 立即数 5 字节）→ vtable_addr_。
        for (const auto& vp : body.vptrs) {
            const auto it = vtable_addr_.find(vp.type);
            std::uint32_t v = (it != vtable_addr_.end()) ? it->second : 0;
            for (std::size_t k = 0; k < 5; ++k) {
                auto b = static_cast<std::uint8_t>(v & 0x7Fu);
                v >>= 7;
                if (k < 4) b |= 0x80u;
                body.code[vp.pos + k] = static_cast<std::byte>(b);
            }
        }
        builder_.define_func(body.funcidx, std::move(body.locals), std::move(body.code));
    }
    deferred_bodies_.clear();
    // 字符串常量池 → 主动数据段（与 AST 路径同一个起始地址与同一种条目布局）。
    if (!string_blob_.empty()) {
        std::vector<std::uint8_t> bytes{};
        bytes.reserve(string_blob_.size());
        for (char c : string_blob_) bytes.push_back(static_cast<std::uint8_t>(c));
        (void)builder_.add_data(kDataBase, std::move(bytes));
    }
    // 页数按"数据段装得下"向上取整（AST 路径同一条算式），至少 1 页。
    // 用到对象帧区时，帧起点紧跟字符串池（16 对齐），并预留 64 KiB 帧空间；
    // 帧指针全局的初值就是帧起点。
    {
        std::uint64_t need = static_cast<std::uint64_t>(kDataBase) + string_blob_.size();
        if (frame_used_) {
            const auto frame_base = static_cast<std::uint32_t>((need + 15ull) & ~15ull);
            if (fp_global_ != kNoSlot) builder_.set_global_init(fp_global_, frame_base);
            need = static_cast<std::uint64_t>(frame_base) + 64ull * 1024ull;
        }
        auto pages = static_cast<std::uint32_t>((need + 0xFFFFull) / 0x10000ull);
        if (pages == 0) pages = 1;
        builder_.set_memory(pages, 65536);
    }
    const auto main_slot = slot_of("main");
    if (main_slot != kNoSlot) {
        const auto main_func = slots_[main_slot].funcidx;
        builder_.add_export("_start", wasm::ExternKind::func, main_func);
        builder_.add_export("main", wasm::ExternKind::func, main_func);
        result.has_main = true;
    }
    // 依赖模块身份（§8：模块系统映射 wasm export section）：把全部顶层自由函数按名字导出。
    // 入口模块**不**走这条分支——单文件编译（golden/示例/CLI 契约）的产物因此逐字节不变。
    // 导出集合由 driver 按"谁 import 了我"决定，不是无条件全开。
    if (opt_.export_all) {
        for (const auto& slot : slots_) {
            if (!slot.defined) continue;  // 只有原型的槽没有函数体
            if (slot.name.empty()) continue;  // 方法槽没有源码可见名字，不导出
            if (slot.name == "main") continue;
            if (slot.name.starts_with("_lambda_")) continue;  // 提升出来的 lambda 不是导出符号
            builder_.add_export(std::string{slot.name}, wasm::ExternKind::func, slot.funcidx);
        }
    }
    result.outcome = Outcome::compiled;
    result.wasm = builder_.finish();
    // 临时调试：`CUPEL_DIRECT_DUMP=<path>` 把直发产物落盘（验证 E_WASM_0304 时用）。
    if (const char* dump = std::getenv("CUPEL_DIRECT_DUMP"); dump != nullptr && *dump != '\0') {
        std::ofstream out{dump, std::ios::binary | std::ios::trunc};
        if (out) {
            out.write(reinterpret_cast<const char*>(result.wasm.data()),
                      static_cast<std::streamsize>(result.wasm.size()));
        }
    }
    result.functions = static_cast<std::uint32_t>(slots_.size());
    result.local_slots = local_slots_total_;
    return result;
}

auto Emitter::run() -> Result {
    // 词法诊断先出：与 AST 路径共用同一份词法器诊断（通常是 E_LEX_*）。
    if (!ts_.diagnostics.empty()) {
        outcome_ = Outcome::error;
        diags_ = ts_.diagnostics;
        return finish_module();
    }
    if (toks().empty()) {
        // tokenize 至少产出 eof；空说明调用方传了假流（`at()` 无从取值），直接回退。
        outcome_ = Outcome::out_of_subset;
        reason_ = "token 流为空";
        return finish_module();
    }
    // 本模块的线性内存：与 AST 路径一致给 1 页起（宿主 set_argv 会写 argv 头）。
    builder_.set_memory(1, 65536);
    // 全局 0 号 = 对象帧指针（i32，可变）。只在真的用到用户类型对象时才会被写入；
    // 初值在 `finish_module` 里按数据段末尾算（这里先占位）。
    fp_global_ = builder_.add_global(wasm::Global{wasm::ValType::i32, true, 0});
    // 宿主导入必须在任何本地函数声明之前登记（funcidx 空间：导入在前）。
    if (!prescan_host()) return finish_module();
    if (saw_exceptions_) {
        exn_flag_ = builder_.add_global(wasm::Global{wasm::ValType::i32, true, 0});
        exn_payload_ = builder_.add_global(wasm::Global{wasm::ValType::i32, true, 0});
        exn_type_ = builder_.add_global(wasm::Global{wasm::ValType::i32, true, 0});
    }
    // 脚本模块导入同理：也要在任何 declare_func 之前一次登记齐（顺序：宿主 → 脚本模块）。
    if (!prescan_modules()) return finish_module();
    while (!failed() && !at_end()) {
        if (kind() == Tok::kw_import) {
            // `import std;` 等导入声明：直发子集不解析任何宿主符号，直接跳过。
            while (!at_end() && kind() != Tok::semicolon) (void)take();
            if (!match(Tok::semicolon)) {
                (void)bail("import 声明缺少 ';'");
                return finish_module();
            }
            continue;
        }
        if (kind() == Tok::kw_module) {
            // `module foo;`：模块身份由 driver 按声明决定，这里只想跳过去。
            while (!at_end() && kind() != Tok::semicolon) (void)take();
            if (!match(Tok::semicolon)) {
                (void)bail("module 声明缺少 ';'");
                return finish_module();
            }
            continue;
        }
        if (kind() == Tok::identifier) {
            // 顶层函数定义/原型：`名字 : (`。
            if (kind(1) == Tok::colon && kind(2) == Tok::l_paren) {
                if (!emit_toplevel_function()) return finish_module();
                continue;
            }
            // namespace：`name: namespace = { ... }`。
            if (kind(1) == Tok::colon && kind(2) == Tok::identifier &&
                ts_.text_of(at(2)) == "namespace") {
                if (!parse_namespace()) return finish_module();
                continue;
            }
            // 类型别名：`name : type == Target;`。
            if (kind(1) == Tok::colon && kind(2) == Tok::kw_type && kind(3) == Tok::eq_eq) {
                if (!parse_type_alias()) return finish_module();
                continue;
            }
            // 模块级标量：`name: i64 = 3;` / `name: i64' = 3;`（类型后缀 `'` 忽略）。
            if (kind(1) == Tok::colon && builtin_type(kind(2)).has_value() &&
                (kind(3) == Tok::eq || kind(3) == Tok::apostrophe)) {
                if (!parse_global_scalar()) return finish_module();
                continue;
            }
            // 对象别名：`name : <内置标量> == <字面量>;`。
            if (kind(1) == Tok::colon && builtin_type(kind(2)).has_value() &&
                kind(3) == Tok::eq_eq) {
                if (!parse_object_alias()) return finish_module();
                continue;
            }
            // concept 定义：`名字 : concept = ...`。
            if (kind(1) == Tok::colon && kind(2) == Tok::identifier &&
                ts_.text_of(at(2)) == "concept") {
                if (!parse_concept_decl()) return finish_module();
                continue;
            }
            // 泛型函数/类型声明：`名字 : <T: ...> ...`。
            if (kind(1) == Tok::colon && kind(2) == Tok::lt) {
                if (!emit_generic_function()) return finish_module();
                continue;
            }
            // 用户类型声明：`名字 : [@value] type = { ... }`。
            if (kind(1) == Tok::colon && (kind(2) == Tok::kw_type || kind(2) == Tok::at)) {
                if (!parse_user_type_decl()) return finish_module();
                // 类型表刚变完整：立刻回放等待该类型的延迟函数（否则后续用例解析不到槽）。
                const auto resume_at = cur_;
                bool replayed = false;
                for (std::size_t k = 0; !failed() && k < deferred_funcs_.size(); ++k) {
                    cur_ = deferred_funcs_[k].second.first;
                    if (!emit_toplevel_function()) return finish_module();
                    replayed = true;
                }
                if (replayed) {
                    deferred_funcs_.clear();
                    cur_ = resume_at;
                }
                continue;
            }
            // 模块级标量：`名字 : <内置标量> = <字面量>;`
            if (kind(1) == Tok::colon && builtin_type(kind(2)).has_value() &&
                kind(3) == Tok::eq) {
                if (!parse_global_scalar()) return finish_module();
                continue;
            }
            (void)bail("顶层声明不在子集内（只支持函数定义与用户类型声明）");
            return finish_module();
        }
        (void)bail("顶层形态不在子集内（只支持 import、函数定义与用户类型声明）");
        return finish_module();
    }
    // 前向用户类型的函数：类型表完整之后回放（§12.1 占位/回填精神）。
    for (std::size_t k = 0; !failed() && k < deferred_funcs_.size(); ++k) {
        cur_ = deferred_funcs_[k].second.first;
        if (!emit_toplevel_function()) return finish_module();
    }
    // 类型表完整之后，回放每个方法体的 token 区间（不建 AST）。
    if (!failed() && !emit_method_bodies()) return finish_module();
    if (!failed() && !emit_lambda_bodies()) return finish_module();
    return finish_module();
}

}  // namespace

auto compile(std::shared_ptr<const SourceFile> src, Options opt) -> Result {
    if (!src) {
        Result r{};
        r.outcome = Outcome::out_of_subset;
        r.fallback_reason = "空源文件";
        return r;
    }
    Emitter emitter{std::move(src), opt};
    return emitter.run();
}

}  // namespace cupel::direct
