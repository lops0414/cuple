// cupel-wast —— wasm 规范测试（.wast）最小驱动。
//
// 设计边界（**诚实优先**，与 TODO 里"全量一致性"区分开）：
//   · 本工具把 .wast 文本里的 `(module ...)` 子集重新编码成标准 wasm 二进制，
//     再交给仓库已有的 `wasm::decode` + `wasm::validate` + `interp::Vm`。
//     因此它检验的是**仓库实现**，不是另写一套执行语义。
//   · 支持的文件/语法见 run 输出里的 reason 分类；不支持的语法一律计 skip，
//     绝不把"驱动没实现"算成 pass，也不把"驱动解析错"甩锅给解释器。
//   · 不修改 ref/ 下的语料；语料路径由 --dir 传入。
//
// 用法：
//   cupel-wast --dir=<core 目录> [--files=i32,i64,...] [--max-failures=N]
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.wasm;
import cupel.interp;

import cupel.wast.driver;
import cupel.wast.malformed;

namespace {

using namespace cupel;
using cupel::wast::CaseKind;
using cupel::wast::Node;
using cupel::wast::ParsedFile;
using cupel::wast::Value;
using cupel::wast::ValueKind;

using Bytes = std::vector<std::byte>;

constexpr std::uint32_t kPageSize = 65536;

// ————————————————————————————————————————————————————————————————
// 字节写入
// ————————————————————————————————————————————————————————————————

void put_u8(Bytes& out, std::uint8_t v) { out.push_back(static_cast<std::byte>(v)); }

/// 编码一条指令：≤0xFF 单字节；0xFC/0xFE 前缀段按"前缀 + 低字节"发。
void put_op(Bytes& out, wasm::Op op) {
    const auto raw = static_cast<std::uint16_t>(op);
    if (raw >= 0xFC00 && raw <= 0xFCFF) {
        put_u8(out, 0xFC);
        put_u8(out, static_cast<std::uint8_t>(raw & 0xFFu));
    } else if (raw > 0xFF) {
        put_u8(out, 0xFE);
        put_u8(out, static_cast<std::uint8_t>(raw & 0xFFu));
    } else {
        put_u8(out, static_cast<std::uint8_t>(raw));
    }
}

void put_u32(Bytes& out, std::uint32_t v) {
    do {
        auto b = static_cast<std::uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) b |= 0x80u;
        put_u8(out, b);
    } while (v != 0);
}

/// 无符号 LEB128（u64）：memarg 的 offset 在 wasm 3.0 二进制里是 u64。
void put_u64(Bytes& out, std::uint64_t v) {
    do {
        auto b = static_cast<std::uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) b |= 0x80u;
        put_u8(out, b);
    } while (v != 0);
}

void put_s32(Bytes& out, std::int32_t value) {
    std::int64_t v = value;
    for (;;) {
        auto b = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        const bool sign = (b & 0x40) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) {
            put_u8(out, b);
            break;
        }
        put_u8(out, static_cast<std::uint8_t>(b | 0x80));
    }
}

void put_s64(Bytes& out, std::int64_t v) {
    for (;;) {
        auto b = static_cast<std::uint8_t>(v & 0x7F);
        v >>= 7;
        const bool sign = (b & 0x40) != 0;
        if ((v == 0 && !sign) || (v == -1 && sign)) {
            put_u8(out, b);
            break;
        }
        put_u8(out, static_cast<std::uint8_t>(b | 0x80));
    }
}

void put_f32(Bytes& out, std::uint32_t bits) {
    for (int i = 0; i < 4; ++i) put_u8(out, static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFF));
}

void put_f64(Bytes& out, std::uint64_t bits) {
    for (int i = 0; i < 8; ++i) put_u8(out, static_cast<std::uint8_t>((bits >> (8 * i)) & 0xFF));
}

void put_name(Bytes& out, std::string_view s) {
    put_u32(out, static_cast<std::uint32_t>(s.size()));
    for (char c : s) put_u8(out, static_cast<std::uint8_t>(c));
}

void put_section(Bytes& out, std::uint8_t id, const Bytes& body) {
    put_u8(out, id);
    put_u32(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

// ————————————————————————————————————————————————————————————————
// opcode 名字表：直接用仓库自己的 op_name / op_is_known，避免另抄一份表
// ————————————————————————————————————————————————————————————————

auto wat_ops() -> const std::unordered_map<std::string, wasm::Op>& {
    static const auto map = [] {
        std::unordered_map<std::string, wasm::Op> m;
        for (int b = 0; b < 256; ++b) {
            if (b == 0xFE) continue;  // 原子前缀，子 opcode 另算；本工具不覆盖
            if (!wasm::op_is_known(static_cast<std::uint8_t>(b))) continue;
            std::string s{wasm::op_name(static_cast<wasm::Op>(b))};
            if (s == "local_get") s = "local.get";
            else if (s == "local_set") s = "local.set";
            else if (s == "local_tee") s = "local.tee";
            else if (s == "global_get") s = "global.get";
            else if (s == "global_set") s = "global.set";
            else if (s == "memory_size") s = "memory.size";
            else if (s == "memory_grow") s = "memory.grow";
            // op_name 把截断/扩展/转换的符号位写成 ".s"/".u"，wat 是 "_s"/"_u"。
            if (s.size() >= 2 && (s.ends_with(".s") || s.ends_with(".u"))) {
                s[s.size() - 2] = '_';
            }
            m.emplace(std::move(s), static_cast<wasm::Op>(b));
        }
        // 0xFC 前缀段（饱和转换）不在 0..255 的扫描范围里，单独登记。
        m.emplace("i32.trunc_sat_f32_s", wasm::Op::i32_trunc_sat_f32_s);
        m.emplace("i32.trunc_sat_f32_u", wasm::Op::i32_trunc_sat_f32_u);
        m.emplace("i32.trunc_sat_f64_s", wasm::Op::i32_trunc_sat_f64_s);
        m.emplace("i32.trunc_sat_f64_u", wasm::Op::i32_trunc_sat_f64_u);
        m.emplace("i64.trunc_sat_f32_s", wasm::Op::i64_trunc_sat_f32_s);
        m.emplace("i64.trunc_sat_f32_u", wasm::Op::i64_trunc_sat_f32_u);
        m.emplace("i64.trunc_sat_f64_s", wasm::Op::i64_trunc_sat_f64_s);
        m.emplace("i64.trunc_sat_f64_u", wasm::Op::i64_trunc_sat_f64_u);
        // bulk memory（0xFC 0x08/0x09）：被动数据段的唯一消费者。
        m.emplace("memory.init", wasm::Op::memory_init);
        m.emplace("data.drop", wasm::Op::data_drop);
        return m;
    }();
    return map;
}

auto wat_op(std::string_view name) -> std::optional<wasm::Op> {
    const auto& m = wat_ops();
    const auto it = m.find(std::string{name});
    if (it == m.end()) return std::nullopt;
    return it->second;
}

/// 驱动**没有实现**的提案里的指令名。
///
/// 为什么需要它：`assert_malformed` 里绝大多数 "unknown operator" 是**废弃/拼错**的
/// 指令名（`get_local`、`i32.wrap/i64`、`i32.load32`），规范判它们畸形；但同一个
/// "我不认识这个名字"也发生在**真指令但本驱动没实现**的提案上（SIMD/GC/EH/tail-call/
/// threads/引用类型的表操作）。后者是能力缺口，**绝不能**算成"畸形"。
/// `wat_ops()` 的键就是本仓库解码器认识的全部 opcode，所以"不在表里 + 不在这个
/// denylist 里"可以安全地判成畸形。含 `/` 或 `:` 的名字是历史写法（现行提案都用
/// `.`/`_`），一律按废弃名判畸形。
auto is_unimplemented_instruction(std::string_view name) -> bool {
    if (name.contains('/') || name.contains(':')) return false;
    static constexpr std::string_view kPrefixes[] = {
        "v128.",   "i8x16.",   "i16x8.",     "i32x4.",  "i64x2.",  "f32x4.",
        "f64x2.",  "atomic.",  "memory.atomic", "i32.atomic", "i64.atomic",
        // GC / typed refs
        "struct.", "array.",   "ref.",       "i31.",    "any.",    "extern.",
        // 引用类型的表操作（reference-types 提案）
        "table.get", "table.set", "table.grow", "table.size", "table.fill",
    };
    static constexpr std::string_view kExact[] = {
        "try",          "try_table", "catch",     "catch_all",   "delegate",
        "throw",        "throw_ref", "rethrow",
        "return_call_ref", "call_ref", "br_on_null", "br_on_non_null", "br_on_cast",
        "br_on_cast_fail", "atomic.fence",
    };
    for (const auto p : kPrefixes) {
        if (name.starts_with(p)) return true;
    }
    for (const auto e : kExact) {
        if (name == e) return true;
    }
    return false;
}

auto is_numeric_op(wasm::Op op) -> bool {
    const auto v = static_cast<std::uint16_t>(op);
    return v >= 0x45 && v <= 0xC4;
}

// ————————————————————————————————————————————————————————————————
// 模块中间表示
// ————————————————————————————————————————————————————————————————

struct TypeEntry {
    wasm::FuncType type{};
    bool rewritten{false};  ///< 原签名含 ref/v128，已把不支持的类型换成 i32
};

struct FuncDef {
    std::uint32_t type_index{};
    wasm::FuncType type{};
    std::vector<wasm::ValType> locals{};
    std::vector<wasm::ValType> local_types{};  ///< params + locals
    std::unordered_map<std::string, std::uint32_t> local_names{};
    Bytes body{};
    bool supported{true};
    /// 失败原因是"按实现的规则判定畸形"而不是"驱动不支持"（malformed 模式用）。
    bool why_malformed{false};
    std::string why{};
    std::string name{};
    std::vector<std::string> exports{};
    std::vector<std::uint32_t> calls{};
    std::vector<std::uint32_t> global_refs{};
    bool uses_call_indirect{false};
    bool is_import{false};
    const Node* body_parent{nullptr};
    std::size_t body_start{0};
    bool compiled{false};
};

struct GlobalDef {
    std::string name{};
    wasm::ValType type{wasm::ValType::i32};
    bool mut{false};
    std::uint64_t init{0};
    bool rewritten{false};  ///< 原类型不支持，已换成 i32 0
    bool imported{false};
    Bytes raw_init{};  ///< strict 模式：按原表达式编码的字节（不含 end）
    bool has_raw_init{false};
};

/// 驱动侧初值求值栈的一格：位型 + 类型。
/// 带类型是为了在驱动侧也拒绝"值类型与声明的全局类型不符"的初值——否则
/// 重编码时会把非法模块悄悄修成合法的（旧实现只认单条初值项，没这个口子）。
struct InitSlot {
    wasm::ValType type{wasm::ValType::i32};
    std::uint64_t bits{0};
};

struct TableDef {
    std::uint32_t min{0};
    std::uint32_t max{0};
    bool has_max{false};
    std::string name{};
    std::vector<std::string> exports{};
};

struct ElemDef {
    std::uint32_t table{0};
    std::uint32_t offset{0};
    std::vector<std::uint32_t> funcs{};
    bool passive{false};      ///< 没有偏移表达式 ? 被动段，只供 table.init
    bool declarative{false};  ///< `(elem declare ...)`
    /// strict 模式（assert_invalid）：按**原表达式字节**编码偏移，不做常量折叠。
    /// 这样"空表达式 / 两条 i32.const / nop"这类非法偏移才能到达 validator
    /// （§3.3.7 要求 decode 成功、validate 拒绝）。非 strict 模式仍折叠成 i32.const。
    Bytes raw_offset{};
    bool has_raw_offset{false};
};

struct DataDef {
    std::uint32_t offset{0};
    Bytes bytes{};
    std::uint32_t memory{0};  ///< active 段的目标内存下标（`(data (memory 1) ...)`）
    bool passive{false};      ///< 没有偏移表达式 ? 被动段，只供 memory.init
    Bytes raw_offset{};       ///< 语义同 ElemDef::raw_offset
    bool has_raw_offset{false};
};

struct ExportDef {
    std::string name{};
    wasm::ExternKind kind{wasm::ExternKind::func};
    std::uint32_t index{0};
};

struct SignatureDecl {
    wasm::FuncType type{};
    bool unsupported{false};
    std::vector<std::string> param_names{};
    std::vector<wasm::ValType> locals{};
    std::vector<std::string> local_names{};
};

struct GlobalDecl {
    std::string name{};
    std::vector<std::string> exports{};
    wasm::ValType type{wasm::ValType::i32};
    bool mut{false};
    bool unsupported{false};
    std::vector<const Node*> init{};
};

struct FuncHeader {
    std::string name{};
    std::vector<std::string> exports{};
    bool has_type_use{false};
    bool type_resolved{false};
    std::uint32_t type_index{0};
    bool type_unsupported{false};
    bool inline_params{false};   ///< 头部出现过显式 (param ...)
    bool inline_results{false};  ///< 头部出现过显式 (result ...)
    SignatureDecl sig{};
    const Node* parent{nullptr};
    std::size_t body_start{0};
};

auto parse_valtype(std::string_view s) -> std::optional<wasm::ValType> {
    if (s == "i32") return wasm::ValType::i32;
    if (s == "i64") return wasm::ValType::i64;
    if (s == "f32") return wasm::ValType::f32;
    if (s == "f64") return wasm::ValType::f64;
    return std::nullopt;
}

auto valtype_supported(wasm::ValType t) -> bool {
    return t == wasm::ValType::i32 || t == wasm::ValType::i64 ||
           t == wasm::ValType::f32 || t == wasm::ValType::f64;
}

/// 规范里**合法**但我们只做了 i32 占位的值类型（v128 / 各种引用类型）。
/// `parse_valtype` 对它返回 nullopt，判"未知类型 = 畸形"时必须先排除它们，
/// 否则会把"本驱动没实现 v128"算成"文本畸形"。
auto is_unsupported_valtype(std::string_view s) -> bool {
    static constexpr std::string_view kNames[] = {
        "v128",       "funcref",   "externref",  "anyref",    "eqref",
        "i31ref",     "structref", "arrayref",   "nullref",   "nullfuncref",
        "nullexternref", "exnref", "exnref",     "contref",   "ref",
    };
    for (const auto n : kNames) {
        if (s == n) return true;
    }
    return false;
}

/// 解析 `$name` 或十进制/十六进制索引；返回是否是名字。
auto parse_ref(const Node& n, std::string& name, std::uint32_t& index) -> bool {
    if (n.kind != Node::Kind::atom) return false;
    if (!n.text.empty() && n.text.front() == '$') {
        name = n.text.substr(1);
        return true;
    }
    std::uint64_t v = 0;
    if (!wast::detail::parse_u64(n.text, v) || v > 0xFFFF'FFFFull) return false;
    index = static_cast<std::uint32_t>(v);
    return false;
}

auto natural_align(wasm::Op op) -> std::uint32_t {
    switch (op) {
        case wasm::Op::i32_load: return 2;
        case wasm::Op::i64_load: return 3;
        case wasm::Op::f32_load: return 2;
        case wasm::Op::f64_load: return 3;
        case wasm::Op::i32_load8_s:
        case wasm::Op::i32_load8_u: return 0;
        case wasm::Op::i32_load16_s:
        case wasm::Op::i32_load16_u: return 1;
        case wasm::Op::i64_load8_s:
        case wasm::Op::i64_load8_u: return 0;
        case wasm::Op::i64_load16_s:
        case wasm::Op::i64_load16_u: return 1;
        case wasm::Op::i64_load32_s:
        case wasm::Op::i64_load32_u: return 2;
        case wasm::Op::i32_store: return 2;
        case wasm::Op::i64_store: return 3;
        case wasm::Op::f32_store: return 2;
        case wasm::Op::f64_store: return 3;
        case wasm::Op::i32_store8:
        case wasm::Op::i32_store16: return 0;
        case wasm::Op::i64_store8: return 0;
        case wasm::Op::i64_store16: return 1;
        case wasm::Op::i64_store32: return 2;
        default: return 0;
    }
}

auto is_memarg_op(wasm::Op op) -> bool {
    const auto v = static_cast<std::uint16_t>(op);
    return v >= 0x28 && v <= 0x3E;
}

auto is_const_op(wasm::Op op) -> bool {
    return op == wasm::Op::i32_const || op == wasm::Op::i64_const ||
           op == wasm::Op::f32_const || op == wasm::Op::f64_const;
}

// ————————————————————————————————————————————————————————————————
// 模块编译器
// ————————————————————————————————————————————————————————————————

class BodyCompiler;

/// 函数导入上的 `(type N)` 处理结果。
///   none       —— 没有 type use，签名取内联 param/result；
///   resolved   —— type use 指向本模块已声明的类型，签名取该类型；
///   unresolved —— strict 模式（assert_invalid）下数值索引越界：**保留原始索引**编进
///                 二进制，让 decode/validate 按规范把它判成 "unknown type"。
/// 语义说明：规范文本格式里 `(func (type N) (param ...) (result ...))` 的 (type N)
/// 与内联签名必须一致；本驱动以 (type N) 为准（内联部分只做 param 名绑定）。
/// 之前驱动完全忽略 (type N)，把 `(func $print (import ...) (type 6))` 编成 `(func)`，
/// 于是 func_ptrs.wast 里 `call $print` 的实参不被弹出（栈高 1），整个模块校验失败。
enum class ImportTypeUse : std::uint8_t { none, resolved, unresolved };

class ModuleCompiler {
public:
    /// `strict`：assert_invalid 用（保留原始索引，交给 validator 拒绝，不改写）。
    /// `malformed_mode`：`assert_malformed` 的 quote 载体用。只在这个模式下启用
    ///   文本格式的额外语法检查（字面量词法、typeuse 顺序/一致性、重复名、import 顺序、
    ///   标签匹配…），并且把"编译失败"分成两类：
    ///     · fail()    —— 驱动没实现这种语法（skip，绝不冒充"畸形"）
    ///     · reject()  —— 我们实现的规则判定它畸形（pass）
    ModuleCompiler(const Node& mod, std::string file, bool strict, bool malformed_mode = false)
        : mod_(mod), file_(std::move(file)), strict_(strict), malformed_(malformed_mode) {}

    [[nodiscard]] auto compile() -> bool;
    /// binary 形态（`(module binary "...")`）：字节直接给定，跳过文本编译。
    auto use_prebuilt(Bytes b) -> void {
        prebuilt_ = std::move(b);
        has_prebuilt_ = true;
    }
    [[nodiscard]] auto bytes() const -> const Bytes& { return out_; }
    [[nodiscard]] auto error() const -> const std::string& { return err_; }
    [[nodiscard]] auto unsupported() const noexcept -> bool { return unsupported_; }
    /// 本次失败里至少有一步是"按实现的规则判定畸形"（而非能力缺口）。
    [[nodiscard]] auto rejected() const noexcept -> bool { return rejected_; }
    [[nodiscard]] auto malformed_mode() const noexcept -> bool { return malformed_; }
    [[nodiscard]] auto funcs() const -> const std::vector<FuncDef>& { return funcs_; }
    [[nodiscard]] auto export_funcs() const
        -> const std::unordered_map<std::string, std::uint32_t>& {
        return export_funcs_;
    }
    [[nodiscard]] auto memory_min_pages() const noexcept -> std::uint32_t { return mem_min_; }
    /// 跨模块导入的"可被写入"依赖（table/memory/global 的 module 名）。
    /// 本驱动不实现链接：这类导入一律让编译失败（skip），同时调用方要把**导出方**模块
    /// 标记成"状态可能被别的模块改写"，之后对它的断言只能 skip——多模块链接不在 v0.2。
    [[nodiscard]] auto mutating_import_deps() const -> const std::vector<std::string>& {
        return mutating_deps_;
    }

    friend class BodyCompiler;

private:
    auto fields() -> std::vector<const Node*>;
    auto scan_linking_deps() -> void;
    auto parse_types() -> void;
    auto parse_imports() -> void;
    auto parse_func_headers() -> void;
    auto parse_globals() -> void;
    auto parse_memories_tables() -> void;
    auto parse_elems_data() -> void;
    auto parse_exports() -> void;
    auto compile_bodies() -> void;
    auto propagate() -> void;
    auto encode() -> void;
    /// 驱动尚未实现的语法：**不是**畸形，调用方必须计 skip。
    auto fail(std::string why) -> void;
    /// 按已实现的文本格式规则判定畸形（命名、字面量、顺序、重复…）：计 pass。
    auto reject(std::string why) -> void;
    /// 任一阶段的"已经失败"（驱动不支持 或 判定畸形）。
    [[nodiscard]] auto failed() const noexcept -> bool { return unsupported_ || rejected_; }

    /// malformed 模式下的文本格式检查（非 malformed 模式全部返回 true，行为不变）。
    auto check_decl_order(const Node& desc, bool allow_local) -> bool;
    /// 纯文本预检：空标识符、import 顺序、各索引空间的重复标识符（含 param/local）。
    /// 与"我们能不能把模块编码出来"解耦——重复名是畸形，不是能力缺口。
    auto precheck_module() -> bool;
    auto check_literal(const Node& lit, wasm::Op op) -> bool;

    auto add_explicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t;
    auto add_implicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t;
    auto resolve_type(const Node& n, std::uint32_t& index) -> bool;
    /// 函数导入的 `(type N)`：解析成功就把被引用类型的签名写进 `out`。
    /// 返回 nullopt = 驱动无法如实编码该模块（已调用 fail()，调用方按 skip 处理）。
    auto apply_import_type_use(const Node& desc, SignatureDecl& out, std::uint32_t& type_index)
        -> std::optional<ImportTypeUse>;
    auto parse_signature(const Node& desc, SignatureDecl& out) -> void;
    auto parse_params(const Node& list, SignatureDecl& out) -> void;
    auto parse_results(const Node& list, SignatureDecl& out) -> void;
    auto parse_locals(const Node& list, SignatureDecl& out) -> void;
    auto normalize_signature(SignatureDecl& sig) -> void;
    auto resolve_func(const Node& n, std::uint32_t& index) -> bool;
    /// 数据段索引（`memory.init $d` / `data.drop 1`）。
    auto resolve_data(const Node& n, std::uint32_t& index) -> bool;
    auto resolve_global(const Node& n, std::uint32_t& index) -> bool;
    /// 表索引（`return_call_indirect $tab3 (type ...) ...` 里的那个操作数）。
    auto resolve_table(const Node& n, std::uint32_t& index) -> bool;
    auto parse_global_type(const Node& n, wasm::ValType& t, bool& mut) -> bool;
    auto eval_init(const Node& n, const std::vector<std::uint64_t>& values,
                   std::uint64_t& out) -> bool;
    /// 多指令全局初值（`extended-const`）的静态求值：见实现处的注释。
    auto eval_init_extconst(const std::vector<const Node*>& items,
                            const std::vector<std::uint64_t>& values, wasm::ValType want,
                            std::uint64_t& out) -> bool;
    auto eval_init_item(const Node& n, const std::vector<std::uint64_t>& values,
                        std::vector<InitSlot>& stack) -> bool;
    auto emit_init(const Node& n, Bytes& out) -> bool;
    auto emit_const_init(Bytes& out, wasm::ValType t, std::uint64_t bits) -> void;
    auto encode_local_runs(Bytes& out, const std::vector<wasm::ValType>& locals) -> void;

    const Node& mod_;
    std::string file_{};
    bool strict_{false};
    bool malformed_{false};
    bool unsupported_{false};
    bool rejected_{false};
    std::string err_{};

    std::vector<TypeEntry> types_{};
    std::unordered_map<std::string, std::uint32_t> type_names_{};
    std::vector<FuncDef> funcs_{};
    std::unordered_map<std::string, std::uint32_t> func_names_{};
    std::vector<GlobalDef> globals_{};
    std::unordered_map<std::string, std::uint32_t> global_names_{};
    std::vector<TableDef> tables_{};
    std::vector<ElemDef> elems_{};
    std::vector<DataDef> data_{};
    std::unordered_map<std::string, std::uint32_t> data_names_{};
    std::vector<std::string> elem_names_{};
    /// 表/内存的标识符（只为 malformed 模式的重复名检查保留；不参与编码）。
    std::vector<std::string> table_names_{};
    /// 表标识符 → 表索引：`return_call_indirect` 的 tableidx 允许写 `$tab`。
    std::unordered_map<std::string, std::uint32_t> table_index_names_{};
    std::vector<std::string> memory_names_{};
    std::vector<ExportDef> exports_{};
    std::unordered_map<std::string, std::uint32_t> export_funcs_{};
    bool has_memory_{false};
    std::uint32_t mem_min_{0};
    std::uint32_t mem_max_{0};
    bool mem_has_max_{false};
    std::uint32_t func_imports_{0};
    std::uint32_t global_imports_{0};
    std::size_t module_name_pos_{0};
    bool has_start_{false};
    /// 函数体里用过 `memory.init` / `data.drop`：编码时要补一个 data count 段。
    bool uses_data_indices_{false};
    bool has_prebuilt_{false};
    Bytes prebuilt_{};
    std::vector<std::string> mutating_deps_{};
    Bytes out_{};
};

// ————————————————————————————————————————————————————————————————
// `(module binary ...)` / `(module quote ...)` 展开
// ————————————————————————————————————————————————————————————————

/// 规范测试用 `(module binary "...")` / `(module quote "...")` 表达"原始字节"与
/// "引号里的 WAT"。驱动器以前把这两种形态当成**空 module** 编译，于是
/// assert_invalid 全部误报 accepted-invalid（data.wast:336-409、table.wast:35-46、
/// elem.wast:524-...）。这里如实展开：
///   · binary：把字符串拼成字节，直接送 decode/validate；
///   · quote ：把引号里的 WAT 重新解析成字段列表，当普通 module 编译。
struct PreparedModule {
    const Node* node{nullptr};  ///< 交给 ModuleCompiler 的模块节点
    Bytes raw{};                ///< binary 形态的字节
    bool prebuilt{false};
    std::string error{};  ///< 非空 = 形态不合法（调用方按 driver-unsupported 处理）
};

auto prepare_module(const Node& mod, Node& storage) -> PreparedModule {
    PreparedModule out{};
    out.node = &mod;
    if (mod.kind != Node::Kind::list || mod.items.size() < 2) return out;
    const auto& tag = mod.items[1];
    if (tag.kind != Node::Kind::atom) return out;
    if (tag.text == "binary") {
        for (std::size_t i = 2; i < mod.items.size(); ++i) {
            if (mod.items[i].kind != Node::Kind::str) continue;
            for (char c : mod.items[i].text) {
                out.raw.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
            }
        }
        out.prebuilt = true;
        if (out.raw.size() < 8) out.error = "binary 模块不足 8 字节（缺魔数/版本）";
        return out;
    }
    if (tag.text == "quote") {
        std::string text;
        for (std::size_t i = 2; i < mod.items.size(); ++i) {
            if (mod.items[i].kind != Node::Kind::str) continue;
            if (!text.empty()) text.push_back('\n');
            text += mod.items[i].text;
        }
        std::vector<Node> forms;
        std::string err;
        if (!wast::parse_sexprs(text, forms, err)) {
            out.error = "quote 里的 WAT 解析失败: " + err;
            return out;
        }
        storage.kind = Node::Kind::list;
        storage.text = "module";
        Node head{};
        head.kind = Node::Kind::atom;
        head.text = "module";
        storage.items.push_back(std::move(head));
        for (auto& fm : forms) storage.items.push_back(std::move(fm));
        out.node = &storage;
        return out;
    }
    return out;
}
auto ModuleCompiler::fields() -> std::vector<const Node*> {
    std::vector<const Node*> out;
    if (mod_.kind != Node::Kind::list || mod_.items.empty()) return out;
    for (std::size_t i = 1; i < mod_.items.size(); ++i) {
        const auto& it = mod_.items[i];
        if (i == 1 && it.kind == Node::Kind::atom && !it.text.empty() &&
            it.text.front() == '$') {
            module_name_pos_ = i;
            continue;
        }
        out.push_back(&it);
    }
    return out;
}

auto ModuleCompiler::fail(std::string why) -> void {
    // 第一次失败定性：已经按规则判定畸形时，后面遇到的能力缺口不再改判
    // （宁可少判 pass，也不让"能力缺口"覆盖"真畸形"）。
    if (rejected_) {
        if (err_.empty()) err_ = std::move(why);
        return;
    }
    unsupported_ = true;
    if (err_.empty()) err_ = std::move(why);
}

auto ModuleCompiler::reject(std::string why) -> void {
    if (unsupported_) {
        if (err_.empty()) err_ = std::move(why);
        return;
    }
    rejected_ = true;
    if (err_.empty()) err_ = std::move(why);
}

/// malformed 模式：typeuse 的**顺序**规则（规范 §6.4.4）。
///   `(type x)? (param ...)* (result ...)*`（func 还允许 `(local ...)*` 收尾）
/// 顺序颠倒（`(result i32) (param i32)`、`(param i32) (type $t)`）属畸形文本；
/// `(result $x i32)` 这种给结果起名的写法也不合法。扫描到第一个非声明项（函数体）为止。
auto ModuleCompiler::check_decl_order(const Node& desc, bool allow_local) -> bool {
    if (!malformed_) return true;
    int last = 0;  // 0=起始 1=type 2=param 3=result 4=local
    for (std::size_t i = 1; i < desc.items.size(); ++i) {
        const auto& it = desc.items[i];
        int rank = 0;
        if (it.is_list("type")) rank = 1;
        else if (it.is_list("param")) rank = 2;
        else if (it.is_list("result")) rank = 3;
        else if (it.is_list("local") && allow_local) rank = 4;
        else break;  // 声明部分结束（后面是函数体/其他字段）
        if (rank < last) {
            reject(std::format("typeuse 顺序非法：{} 不能出现在更靠后的声明之后",
                               it.head()));
            return false;
        }
        last = rank;
        if (it.is_list("result")) {
            for (std::size_t k = 1; k < it.items.size(); ++k) {
                const auto& r = it.items[k];
                if (r.kind == Node::Kind::atom && r.text.starts_with("$")) {
                    reject("(result ...) 里不能给结果起名字");
                    return false;
                }
            }
        }
    }
    return true;
}

/// malformed 模式：`$` 单独出现 = 空标识符（规范 §6.3.3），出现即畸形。
/// 注意 `$"a"` 在词法上是 `$` + 字符串，也归到这里。
namespace {
auto has_empty_id(const Node& n) -> bool {
    if (n.kind == Node::Kind::atom && n.text == "$") return true;
    for (const auto& it : n.items) {
        if (has_empty_id(it)) return true;
    }
    return false;
}

/// `(func $x ...)` / `(import "m" "n" (func $x ...))` 的标识符（不含 '$'）。
auto field_id(const Node& field, std::size_t i) -> std::string {
    if (i >= field.items.size()) return {};
    const auto& it = field.items[i];
    if (it.kind != Node::Kind::atom || it.text.size() < 2 || it.text.front() != '$') return {};
    return it.text.substr(1);
}
}  // namespace

/// malformed 模式：纯文本层面的检查（与能否编码无关）。
///   · `$` 空标识符；
///   · `import` 必须出现在所有函数/表/内存/全局定义之前（§6.6.1）；
///   · 同一索引空间内标识符不得重复（func/global/table/memory/type/elem/data，
///     以及函数内 param/local 名）。
/// 这些规则规范里都属"畸形文本"，和驱动器能否编码模块无关，所以放在最前面单独判。
auto ModuleCompiler::precheck_module() -> bool {
    if (!malformed_) return true;
    if (has_empty_id(mod_)) {
        reject("空标识符 '$'");
        return false;
    }
    std::unordered_set<std::string> funcs, globals, tables, mems, types, elems, datas;
    const auto claim = [&](std::unordered_set<std::string>& set, const std::string& name,
                           std::string_view what) -> bool {
        if (name.empty()) return true;
        if (!set.insert(name).second) {
            reject(std::format("重复的 {} 标识符 ${}", what, name));
            return false;
        }
        return true;
    };
    // 函数内的 param/local 名：同一个函数里重名即畸形。
    const auto claim_locals = [&](const Node& field) -> bool {
        std::unordered_set<std::string> locals;
        for (const auto& it : field.items) {
            if (!(it.is_list("param") || it.is_list("local"))) continue;
            const auto& list = it;
            for (std::size_t k = 1; k + 1 < list.items.size(); ++k) {
                const auto& nm = list.items[k];
                if (nm.kind != Node::Kind::atom || !nm.text.starts_with("$")) continue;
                if (list.items[k + 1].kind != Node::Kind::atom) continue;
                if (!claim(locals, nm.text.substr(1), "local")) return false;
                ++k;
            }
        }
        return true;
    };
    bool seen_definition = false;
    for (std::size_t i = 1; i < mod_.items.size(); ++i) {
        const auto& f = mod_.items[i];
        if (f.kind != Node::Kind::list || f.items.empty()) continue;
        const auto head = f.head();
        bool inline_import = false;
        for (const auto& it : f.items) {
            if (it.is_list("import")) inline_import = true;
        }
        if (head == "import") {
            if (seen_definition) {
                reject("import 出现在函数/表/内存/全局定义之后");
                return false;
            }
            if (f.items.size() < 4 || f.items[3].kind != Node::Kind::list) continue;
            const auto& desc = f.items[3];
            const auto nm = field_id(desc, 1);
            const auto kind = desc.head();
            if (kind == "func") {
                if (!claim(funcs, nm, "func")) return false;
            } else if (kind == "global") {
                if (!claim(globals, nm, "global")) return false;
            } else if (kind == "table") {
                if (!claim(tables, nm, "table")) return false;
            } else if (kind == "memory") {
                if (!claim(mems, nm, "memory")) return false;
            }
            continue;
        }
        if (head == "func" || head == "table" || head == "memory" || head == "global") {
            if (!inline_import) seen_definition = true;
            const auto nm = field_id(f, 1);
            if (head == "func") {
                if (!claim(funcs, nm, "func")) return false;
                if (!claim_locals(f)) return false;
            } else if (head == "global") {
                if (!claim(globals, nm, "global")) return false;
            } else if (head == "table") {
                if (!claim(tables, nm, "table")) return false;
            } else {
                if (!claim(mems, nm, "memory")) return false;
            }
        } else if (head == "type") {
            if (!claim(types, field_id(f, 1), "type")) return false;
        } else if (head == "elem") {
            if (!claim(elems, field_id(f, 1), "elem")) return false;
        } else if (head == "data") {
            if (!claim(datas, field_id(f, 1), "data")) return false;
        }
    }
    return true;
}

/// malformed 模式：`t.const` 的字面量必须符合文本格式（词法 + 范围）。
/// 宽松解析器（删掉下划线再 strtod）会把 `_100` / `0x` / `1e39` 都"救活"，
/// 那是畸形判定不能接受的。
auto ModuleCompiler::check_literal(const Node& lit, wasm::Op op) -> bool {
    if (!malformed_) return true;
    if (lit.kind != Node::Kind::atom) {
        reject("常量字面量不是 token");
        return false;
    }
    const bool is32 = op == wasm::Op::i32_const || op == wasm::Op::f32_const;
    const bool is_int = op == wasm::Op::i32_const || op == wasm::Op::i64_const;
    if (is_int) {
        if (!wast::detail::int_literal_ok(lit.text)) {
            reject(std::format("整数字面量词法非法: {}", lit.text));
            return false;
        }
        std::uint64_t bits = 0;
        const bool ok = is32 ? wast::detail::parse_i32_bits(lit.text, bits)
                             : wast::detail::parse_i64_bits(lit.text, bits);
        if (!ok) {
            reject(std::format("整数字面量超出范围: {}", lit.text));
            return false;
        }
        return true;
    }
    // 浮点：先词法，再范围（溢出到 ±inf 是 malformed，下溢允许）。
    if (lit.text == "inf" || lit.text == "-inf" || lit.text == "+inf") return true;
    if (lit.text.starts_with("nan")) {
        const auto v = wast::detail::parse_float_value(lit.text,
                                                       is32 ? ValueKind::f32 : ValueKind::f64,
                                                       false);
        if (!v.valid) {
            reject(std::format("NaN 字面量非法: {}", lit.text));
            return false;
        }
        return true;
    }
    if (!wast::detail::float_literal_ok(lit.text)) {
        reject(std::format("浮点字面量词法非法: {}", lit.text));
        return false;
    }
    if (!wast::detail::float_literal_in_range(lit.text, is32)) {
        reject(std::format("浮点字面量超出范围: {}", lit.text));
        return false;
    }
    return true;
}

auto ModuleCompiler::add_explicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t {
    TypeEntry e{};
    e.type = std::move(t);
    e.rewritten = unsupported;
    if (unsupported) {
        for (auto& v : e.type.params) {
            if (!valtype_supported(v)) v = wasm::ValType::i32;
        }
        for (auto& v : e.type.results) {
            if (!valtype_supported(v)) v = wasm::ValType::i32;
        }
    }
    types_.push_back(std::move(e));
    return static_cast<std::uint32_t>(types_.size() - 1);
}

auto ModuleCompiler::add_implicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t {
    for (std::uint32_t i = 0; i < types_.size(); ++i) {
        if (types_[i].type == t && types_[i].rewritten == unsupported) return i;
    }
    return add_explicit_type(std::move(t), unsupported);
}

auto ModuleCompiler::resolve_type(const Node& n, std::uint32_t& index) -> bool {
    std::string name;
    std::uint32_t idx = 0;
    const bool named = parse_ref(n, name, idx);
    if (named) {
        const auto it = type_names_.find(name);
        if (it == type_names_.end()) return false;
        index = it->second;
        return true;
    }
    index = idx;
    return idx < types_.size();
}

auto ModuleCompiler::apply_import_type_use(const Node& desc, SignatureDecl& out,
                                           std::uint32_t& type_index)
    -> std::optional<ImportTypeUse> {
    for (std::size_t i = 1; i < desc.items.size(); ++i) {
        const auto& it = desc.items[i];
        if (!it.is_list("type")) continue;
        if (it.items.size() < 2 || it.items[1].kind != Node::Kind::atom) {
            fail("import 的 type use 形态不支持");
            return std::nullopt;
        }
        const bool named = it.items[1].text.starts_with("$");
        std::uint32_t idx = 0;
        if (resolve_type(it.items[1], idx)) {
            type_index = idx;
            out.type = types_[idx].type;
            if (types_[idx].rewritten) {
                fail("import 的 type 含驱动不支持的 valtype");
                return std::nullopt;
            }
            return ImportTypeUse::resolved;
        }
        // 名字解析不到时无法编码出"忠实"的模块（名字本身不是索引），只能 skip；
        // 数值越界是**校验期**错误，strict 模式保留原始索引让 validator 拒绝。
        if (named || !strict_) {
            fail("import 的 type 索引无法解析");
            return std::nullopt;
        }
        type_index = idx;
        return ImportTypeUse::unresolved;
    }
    return ImportTypeUse::none;
}

auto ModuleCompiler::parse_params(const Node& list, SignatureDecl& out) -> void {
    std::size_t i = 1;
    while (i < list.items.size()) {
        const auto& it = list.items[i];
        if (it.kind == Node::Kind::atom && !it.text.empty() && it.text.front() == '$') {
            const std::string nm = it.text.substr(1);
            ++i;
            if (i >= list.items.size() || list.items[i].kind != Node::Kind::atom) {
                out.unsupported = true;
                return;
            }
            const auto vt = parse_valtype(list.items[i].text);
            if (!vt) {
                if (malformed_ && !is_unsupported_valtype(list.items[i].text)) {
                    reject(std::format("未知值类型 {}", list.items[i].text));
                }
                out.type.params.push_back(wasm::ValType::i32);
                out.param_names.emplace_back();
                out.unsupported = true;
            } else {
                out.type.params.push_back(*vt);
                out.param_names.push_back(nm);
            }
            ++i;
        } else if (it.kind == Node::Kind::atom) {
            const auto vt = parse_valtype(it.text);
            if (!vt) {
                if (malformed_ && !is_unsupported_valtype(it.text)) {
                    reject(std::format("未知值类型 {}", it.text));
                }
                out.type.params.push_back(wasm::ValType::i32);
                out.unsupported = true;
            } else {
                out.type.params.push_back(*vt);
            }
            out.param_names.emplace_back();
            ++i;
        } else {
            out.unsupported = true;
            return;
        }
    }
}

auto ModuleCompiler::parse_results(const Node& list, SignatureDecl& out) -> void {
    for (std::size_t i = 1; i < list.items.size(); ++i) {
        const auto& it = list.items[i];
        if (it.kind != Node::Kind::atom) {
            if (malformed_) reject("(result ...) 里出现非类型 token");
            out.unsupported = true;
            continue;
        }
        const auto vt = parse_valtype(it.text);
        if (!vt) {
            if (malformed_ && !is_unsupported_valtype(it.text)) {
                reject(std::format("未知值类型 {}", it.text));
            }
            out.type.results.push_back(wasm::ValType::i32);
            out.unsupported = true;
        } else {
            out.type.results.push_back(*vt);
        }
    }
}

auto ModuleCompiler::parse_locals(const Node& list, SignatureDecl& out) -> void {
    std::size_t i = 1;
    while (i < list.items.size()) {
        const auto& it = list.items[i];
        if (it.kind == Node::Kind::atom && !it.text.empty() && it.text.front() == '$') {
            const std::string nm = it.text.substr(1);
            ++i;
            if (i >= list.items.size() || list.items[i].kind != Node::Kind::atom) {
                out.unsupported = true;
                return;
            }
            const auto vt = parse_valtype(list.items[i].text);
            if (!vt) {
                out.locals.push_back(wasm::ValType::i32);
                out.local_names.push_back(nm);
                out.unsupported = true;
            } else {
                out.locals.push_back(*vt);
                out.local_names.push_back(nm);
            }
            ++i;
        } else if (it.kind == Node::Kind::atom) {
            const auto vt = parse_valtype(it.text);
            if (!vt) {
                out.locals.push_back(wasm::ValType::i32);
                out.unsupported = true;
            } else {
                out.locals.push_back(*vt);
            }
            out.local_names.emplace_back();
            ++i;
        } else {
            out.unsupported = true;
            return;
        }
    }
}

auto ModuleCompiler::parse_signature(const Node& desc, SignatureDecl& out) -> void {
    for (std::size_t i = 1; i < desc.items.size(); ++i) {
        const auto& it = desc.items[i];
        if (it.is_list("param")) parse_params(it, out);
        else if (it.is_list("result")) parse_results(it, out);
        else if (it.is_list("local")) parse_locals(it, out);
    }
}

auto ModuleCompiler::normalize_signature(SignatureDecl& sig) -> void {
    if (!sig.unsupported) return;
    for (auto& v : sig.type.params) {
        if (!valtype_supported(v)) v = wasm::ValType::i32;
    }
    for (auto& v : sig.type.results) {
        if (!valtype_supported(v)) v = wasm::ValType::i32;
    }
    for (auto& v : sig.locals) {
        if (!valtype_supported(v)) v = wasm::ValType::i32;
    }
    // 名字数量与类型数量对齐；不支持的 param 已经插了占位名。
    if (sig.param_names.size() < sig.type.params.size()) {
        sig.param_names.resize(sig.type.params.size());
    }
}

auto ModuleCompiler::resolve_func(const Node& n, std::uint32_t& index) -> bool {
    std::string name;
    std::uint32_t idx = 0;
    const bool named = parse_ref(n, name, idx);
    if (named) {
        const auto it = func_names_.find(name);
        if (it == func_names_.end()) return false;
        index = it->second;
        return true;
    }
    index = idx;
    return idx < funcs_.size();
}

auto ModuleCompiler::resolve_data(const Node& n, std::uint32_t& index) -> bool {
    std::string name;
    std::uint32_t idx = 0;
    const bool named = parse_ref(n, name, idx);
    if (named) {
        const auto it = data_names_.find(name);
        if (it == data_names_.end()) return false;
        index = it->second;
        return true;
    }
    index = idx;
    return idx < data_.size();
}

auto ModuleCompiler::resolve_table(const Node& n, std::uint32_t& index) -> bool {
    std::string name;
    std::uint32_t idx = 0;
    const bool named = parse_ref(n, name, idx);
    if (named) {
        const auto it = table_index_names_.find(name);
        if (it == table_index_names_.end()) return false;
        index = it->second;
        return true;
    }
    index = idx;
    return idx < tables_.size();
}

auto ModuleCompiler::resolve_global(const Node& n, std::uint32_t& index) -> bool {
    std::string name;
    std::uint32_t idx = 0;
    const bool named = parse_ref(n, name, idx);
    if (named) {
        const auto it = global_names_.find(name);
        if (it == global_names_.end()) return false;
        index = it->second;
        return true;
    }
    index = idx;
    return idx < globals_.size();
}

auto ModuleCompiler::parse_global_type(const Node& n, wasm::ValType& t, bool& mut) -> bool {
    const auto check = [&](std::string_view text) -> bool {
        // malformed 模式：既不认识也不是"合法但未实现"的类型名（如 anyfunc）→ 畸形。
        if (malformed_ && !is_unsupported_valtype(text)) {
            reject(std::format("未知值类型 {}", text));
        }
        return false;
    };
    if (n.kind == Node::Kind::atom) {
        const auto vt = parse_valtype(n.text);
        if (!vt) return check(n.text);
        t = *vt;
        mut = false;
        return true;
    }
    if (n.is_list("mut") && n.items.size() >= 2 && n.items[1].kind == Node::Kind::atom) {
        const auto vt = parse_valtype(n.items[1].text);
        if (!vt) return check(n.items[1].text);
        t = *vt;
        mut = true;
        return true;
    }
    return false;
}

// ——— 解析各 section ———

/// 预扫描"可被写入的跨模块导入"（table / memory / 可变 global）。
/// 必须在所有 parse_* 之前跑：编译在第一个不支持项就 early-return，
/// 否则 `(module $Ot (func $h (import "Mt" "h") ...) (table (import "Mt" "tab") ...))`
/// 会因为函数导入先失败而漏记 table 依赖，导出方 $Mt 就不会被标成 tainted。
auto ModuleCompiler::scan_linking_deps() -> void {
    const auto note = [&](const std::string& mod) {
        if (!mod.empty() && mod != "spectest") mutating_deps_.push_back(mod);
    };
    const auto note_field = [&](const Node& field) {
        for (const auto& it : field.items) {
            if (!it.is_list("import") || it.items.size() < 3) continue;
            note(it.items[1].text);
        }
    };
    for (const Node* f : fields()) {
        const auto head = f->head();
        if (head == "import") {
            if (f->items.size() < 4 || f->items[3].kind != Node::Kind::list) continue;
            const Node& desc = f->items[3];
            if (desc.is_list("func")) continue;  // 函数导入不改写导出方状态
            if (desc.is_list("global")) {
                // 只有**可变**全局的导入才可能反向写回导出方。
                bool mut = false;
                for (const auto& it : desc.items) {
                    if (it.is_list("mut")) mut = true;
                }
                if (!mut) continue;
            }
            note(f->items[1].text);
        } else if (head == "table" || head == "memory") {
            note_field(*f);
        } else if (head == "global") {
            bool mut = false;
            for (const auto& it : f->items) {
                if (it.is_list("mut")) mut = true;
            }
            if (mut) note_field(*f);
        }
    }
}

auto ModuleCompiler::parse_types() -> void {
    for (const Node* f : fields()) {
        if (f->is_list("rec")) {
            // GC 提案的递归类型组（wasm 3.0 typed-rec，二进制 0x4E 前缀 + 组内类型）。
            // 本实现的 type 段只认 0x60 functype，驱动无法如实编码。
            // strict 模式（assert_invalid）**必须**显式判为不支持：以前这里静默丢掉
            // `rec` 字段，type-rec.wast:28 的空模块就被 validator 接受，误报
            // accepted-invalid。run 模式保持旧行为（忽略字段），避免把原本能编译的
            // 模块整块降级成 skip——3.0 的 rec/typed-refs 属于 v0.2 范围外，
            // 这一处只在"判非法"的路径上必须诚实，不能拿错模块当证据。
            if (strict_) {
                fail("rec 组不支持（GC/typed-refs）");
            }
            continue;
        }
        if (f->is_list("tag")) {
            // 异常 tag：解码器/校验器支持 tag 段，但本仓库的 ExternKind 没有 tag 导出种类，
            // 导出 tag 无从表达；统一按"驱动不支持"skip（exports.wast:70 的重复 tag 导出名）。
            fail("tag 段不支持（ExternKind 没有 tag 导出种类）");
            continue;
        }
        if (!f->is_list("type")) continue;
        std::size_t i = 1;
        std::string name;
        if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
            !f->items[i].text.empty() && f->items[i].text.front() == '$') {
            name = f->items[i].text.substr(1);
            ++i;
        }
        if (i >= f->items.size() || !f->items[i].is_list("func")) {
            fail("type 字段不是 (func ...)");
            continue;
        }
        // malformed 模式：`(type (func ...))` 里的 param/result 顺序同样受约束。
        if (!check_decl_order(f->items[i], /*allow_local=*/false)) return;
        SignatureDecl sig{};
        parse_signature(f->items[i], sig);
        // 显式 type 不允许 local。
        if (!sig.locals.empty()) {
            fail("type 定义里出现 local");
            continue;
        }
        if (sig.unsupported && strict_) {
            fail("type 定义含不支持的 valtype");
            continue;
        }
        const auto idx = add_explicit_type(sig.type, sig.unsupported);
        if (!name.empty()) type_names_[name] = idx;
    }
}

auto ModuleCompiler::parse_imports() -> void {
    const auto scan_inline = [&](const Node& field, std::string_view kind) -> const Node* {
        for (const auto& it : field.items) {
            if (it.is_list("import") && it.items.size() >= 3) {
                if (it.items[1].kind != Node::Kind::str || it.items[2].kind != Node::Kind::str) {
                    fail("import 的 module/name 不是字符串");
                    return nullptr;
                }
                (void)kind;
                return &it;
            }
        }
        return nullptr;
    };

    for (const Node* f : fields()) {
        const auto head = f->head();
        if (head == "import") {
            if (f->items.size() < 4 || f->items[1].kind != Node::Kind::str ||
                f->items[2].kind != Node::Kind::str || f->items[3].kind != Node::Kind::list) {
                fail("import 形态不支持");
                continue;
            }
            const std::string mod = f->items[1].text;
            const std::string nm = f->items[2].text;
            const Node& desc = f->items[3];
            if (desc.is_list("func")) {
                ++func_imports_;
                SignatureDecl sig{};
                parse_signature(desc, sig);
                std::uint32_t tindex = 0;
                const auto use = apply_import_type_use(desc, sig, tindex);
                if (!use) continue;
                std::string fname;
                if (desc.items.size() >= 2 && desc.items[1].kind == Node::Kind::atom &&
                    !desc.items[1].text.empty() && desc.items[1].text.front() == '$') {
                    fname = desc.items[1].text.substr(1);
                }
                if (mod != "spectest" || !nm.starts_with("print") || !sig.type.results.empty() ||
                    sig.unsupported) {
                    fail(std::format("需要非 spectest 函数导入 {}.{}", mod, nm));
                    continue;
                }
                FuncDef fn{};
                switch (*use) {
                    case ImportTypeUse::none:
                        fn.type_index = add_implicit_type(sig.type, false);
                        fn.type = sig.type;
                        break;
                    case ImportTypeUse::resolved:
                        fn.type_index = tindex;
                        fn.type = types_[tindex].type;
                        break;
                    case ImportTypeUse::unresolved:
                        // 签名未知：按空签名编码、`end` 收尾；校验器先按 type 索引拒绝。
                        fn.type_index = tindex;
                        break;
                }
                fn.name = fname;
                fn.is_import = true;
                fn.supported = true;
                fn.body = {std::byte{0x0B}};
                fn.compiled = true;
                funcs_.push_back(std::move(fn));
                if (!fname.empty()) func_names_[fname] = static_cast<std::uint32_t>(funcs_.size() - 1);
            } else if (desc.is_list("global")) {
                ++global_imports_;
                GlobalDef g{};
                g.imported = true;
                if (desc.items.size() >= 2 && desc.items[1].kind == Node::Kind::atom &&
                    !desc.items[1].text.empty() && desc.items[1].text.front() == '$') {
                    g.name = desc.items[1].text.substr(1);
                }
                wasm::ValType t{};
                bool mut = false;
                std::size_t ti = desc.items.size() >= 2 && desc.items[1].kind == Node::Kind::atom &&
                                         desc.items[1].text.starts_with("$")
                                     ? 2
                                     : 1;
                if (ti >= desc.items.size() || !parse_global_type(desc.items[ti], t, mut)) {
                    fail("global import 的类型不支持");
                    continue;
                }
                if (mod != "spectest" || mut) {
                    fail(std::format("需要非 spectest 不可变全局导入 {}.{}", mod, nm));
                    continue;
                }
                if (nm == "global_i32") {
                    g.type = wasm::ValType::i32;
                    g.init = 666u;
                } else if (nm == "global_i64") {
                    g.type = wasm::ValType::i64;
                    g.init = 666u;
                } else if (nm == "global_f32") {
                    g.type = wasm::ValType::f32;
                    const float v = 666.6f;
                    std::uint32_t b = 0;
                    std::memcpy(&b, &v, 4);
                    g.init = b;
                } else if (nm == "global_f64") {
                    g.type = wasm::ValType::f64;
                    const double v = 666.6;
                    std::uint64_t b = 0;
                    std::memcpy(&b, &v, 8);
                    g.init = b;
                } else {
                    fail(std::format("未知 spectest 全局 {}.{}", mod, nm));
                    continue;
                }
                if (!g.name.empty()) global_names_[g.name] = static_cast<std::uint32_t>(globals_.size());
                globals_.push_back(std::move(g));
            } else if (desc.is_list("memory")) {
                if (has_memory_) {
                    fail("多个内存导入");
                    continue;
                }
                if (mod != "spectest" || nm != "memory") {
                    fail(std::format("需要非 spectest 内存导入 {}.{}", mod, nm));
                    continue;
                }
                has_memory_ = true;
                mem_min_ = 1;
                mem_max_ = 2;
                mem_has_max_ = true;
            } else if (desc.is_list("table")) {
                if (tables_.size() >= 2) {
                    fail("多于 2 张表");
                    continue;
                }
                if (mod != "spectest" || nm != "table") {
                    fail(std::format("需要非 spectest 表导入 {}.{}", mod, nm));
                    continue;
                }
                TableDef t{};
                t.min = 10;
                t.max = 20;
                t.has_max = true;
                for (const auto& it : desc.items) {
                    if (it.kind == Node::Kind::atom && it.text.starts_with("$")) {
                        t.name = it.text.substr(1);
                        break;
                    }
                }
                if (!t.name.empty()) {
                    table_index_names_[t.name] = static_cast<std::uint32_t>(tables_.size());
                }
                tables_.push_back(t);
            } else {
                fail("不支持的 import 描述");
            }
            continue;
        }

        if (head == "func") {
            if (scan_inline(*f, "func") != nullptr) {
                // inline import：按 import 处理
                const Node* imp = scan_inline(*f, "func");
                const std::string mod = imp->items[1].text;
                const std::string nm = imp->items[2].text;
                ++func_imports_;
                SignatureDecl sig{};
                parse_signature(*f, sig);
                std::uint32_t tindex = 0;
                const auto use = apply_import_type_use(*f, sig, tindex);
                if (!use) continue;
                std::string fname;
                if (f->items.size() >= 2 && f->items[1].kind == Node::Kind::atom &&
                    f->items[1].text.starts_with("$")) {
                    fname = f->items[1].text.substr(1);
                }
                if (mod != "spectest" || !nm.starts_with("print") || !sig.type.results.empty() ||
                    sig.unsupported) {
                    fail(std::format("需要非 spectest 函数导入 {}.{}", mod, nm));
                    continue;
                }
                FuncDef fn{};
                switch (*use) {
                    case ImportTypeUse::none:
                        fn.type_index = add_implicit_type(sig.type, false);
                        fn.type = sig.type;
                        break;
                    case ImportTypeUse::resolved:
                        fn.type_index = tindex;
                        fn.type = types_[tindex].type;
                        break;
                    case ImportTypeUse::unresolved:
                        fn.type_index = tindex;
                        break;
                }
                fn.name = fname;
                fn.is_import = true;
                fn.body = {std::byte{0x0B}};
                fn.compiled = true;
                funcs_.push_back(std::move(fn));
                if (!fname.empty()) func_names_[fname] = static_cast<std::uint32_t>(funcs_.size() - 1);
            }
        } else if (head == "global" && scan_inline(*f, "global") != nullptr) {
            const Node* imp = scan_inline(*f, "global");
            const std::string mod = imp->items[1].text;
            const std::string nm = imp->items[2].text;
            ++global_imports_;
            if (mod != "spectest") {
                fail(std::format("需要非 spectest 全局导入 {}.{}", mod, nm));
                continue;
            }
            GlobalDef g{};
            g.imported = true;
            if (f->items.size() >= 2 && f->items[1].kind == Node::Kind::atom &&
                f->items[1].text.starts_with("$")) {
                g.name = f->items[1].text.substr(1);
            }
            // 类型在 inline global 的其余字段里
            for (std::size_t i = 1; i < f->items.size(); ++i) {
                if (f->items[i].is_list("import") || f->items[i].is_list("export")) continue;
                if (f->items[i].kind == Node::Kind::atom && f->items[i].text.starts_with("$")) continue;
                wasm::ValType t{};
                bool mut = false;
                if (!parse_global_type(f->items[i], t, mut)) continue;
                if (nm == "global_i32") { g.type = wasm::ValType::i32; g.init = 666u; }
                else if (nm == "global_i64") { g.type = wasm::ValType::i64; g.init = 666u; }
                else if (nm == "global_f32") {
                    g.type = wasm::ValType::f32;
                    const float v = 666.6f;
                    std::uint32_t b = 0;
                    std::memcpy(&b, &v, 4);
                    g.init = b;
                } else if (nm == "global_f64") {
                    g.type = wasm::ValType::f64;
                    const double v = 666.6;
                    std::uint64_t b = 0;
                    std::memcpy(&b, &v, 8);
                    g.init = b;
                } else {
                    fail(std::format("未知 spectest 全局 {}.{}", mod, nm));
                }
                break;
            }
            if (!g.name.empty()) global_names_[g.name] = static_cast<std::uint32_t>(globals_.size());
            globals_.push_back(std::move(g));
        } else if (head == "memory" && scan_inline(*f, "memory") != nullptr) {
            const Node* imp = scan_inline(*f, "memory");
            const std::string mod = imp->items[1].text;
            const std::string nm = imp->items[2].text;
            if (mod != "spectest" || nm != "memory") {
                fail(std::format("需要非 spectest 内存导入 {}.{}", mod, nm));
                continue;
            }
            if (has_memory_) {
                fail("多个内存导入");
                continue;
            }
            has_memory_ = true;
            mem_min_ = 1;
            mem_max_ = 2;
            mem_has_max_ = true;
        } else if (head == "table" && scan_inline(*f, "table") != nullptr) {
            const Node* imp = scan_inline(*f, "table");
            const std::string mod = imp->items[1].text;
            const std::string nm = imp->items[2].text;
            if (mod != "spectest" || nm != "table") {
                fail(std::format("需要非 spectest 表导入 {}.{}", mod, nm));
                continue;
            }
            TableDef t{};
            t.min = 10;
            t.max = 20;
            t.has_max = true;
            for (const auto& it : f->items) {
                if (it.kind == Node::Kind::atom && it.text.starts_with("$")) {
                    t.name = it.text.substr(1);
                    break;
                }
            }
            if (!t.name.empty()) {
                table_index_names_[t.name] = static_cast<std::uint32_t>(tables_.size());
            }
            tables_.push_back(t);
        }
    }
}

auto ModuleCompiler::parse_func_headers() -> void {
    const auto is_inline_import = [](const Node& f) {
        for (const auto& it : f.items) {
            if (it.is_list("import")) return true;
        }
        return false;
    };
    for (const Node* f : fields()) {
        if (!f->is_list("func")) continue;
        if (is_inline_import(*f)) continue;
        // malformed 模式：typeuse 顺序（`(type)? (param)* (result)* (local)*`）。
        if (!check_decl_order(*f, /*allow_local=*/true)) return;
        FuncHeader h{};
        h.parent = f;
        std::size_t i = 1;
        if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
            f->items[i].text.starts_with("$")) {
            h.name = f->items[i].text.substr(1);
            ++i;
        }
        for (; i < f->items.size(); ++i) {
            const auto& it = f->items[i];
            if (it.is_list("export")) {
                if (it.items.size() >= 2 && it.items[1].kind == Node::Kind::str)
                    h.exports.push_back(it.items[1].text);
                continue;
            }
            if (it.is_list("import")) continue;
            if (it.is_list("type")) {
                h.has_type_use = true;
                if (it.items.size() >= 2) {
                    h.type_resolved = resolve_type(it.items[1], h.type_index);
                }
                continue;
            }
            if (it.is_list("param")) { h.inline_params = true; parse_params(it, h.sig); continue; }
            if (it.is_list("result")) { h.inline_results = true; parse_results(it, h.sig); continue; }
            if (it.is_list("local")) { parse_locals(it, h.sig); continue; }
            break;
        }
        h.body_start = i;
        if (h.sig.unsupported) {
            if (strict_) {
                fail(std::format("函数 {} 的签名含不支持的 valtype", h.name));
                return;
            }
        }
        // malformed 模式：`(type N)` / `(type $t)` 指向不存在的类型也是畸形文本
        // （规范 §6.4.4：typeuse 的索引必须能解析到已声明的类型）。
        if (malformed_ && h.has_type_use && !h.type_resolved) {
            reject("typeuse 引用了不存在的类型");
            return;
        }
        // malformed 模式：同时给了 `(type $t)` 与内联 param/result 时，两者必须一致
        // （规范 §6.4.4 的 typeuse 展开规则）；不一致是"inline function type"畸形。
        if (malformed_ && h.has_type_use && h.type_resolved &&
            (h.inline_params || h.inline_results)) {
            if (!(h.sig.type == types_[h.type_index].type)) {
                reject("inline function type：内联签名与 (type) 指向的类型不一致");
                return;
            }
        }
        normalize_signature(h.sig);

        FuncDef fn{};
        fn.name = h.name;
        fn.exports = h.exports;
        fn.body_parent = f;
        fn.body_start = h.body_start;
        if (h.has_type_use) {
            fn.type_index = h.type_index;
            if (h.type_resolved) {
                fn.type = types_[h.type_index].type;
                if (types_[h.type_index].rewritten) {
                    fn.supported = false;
                    fn.why = "函数签名含不支持的 valtype（已用 i32 占位）";
                }
            } else {
                fn.type = h.sig.type;
                // strict 模式（assert_invalid）保留原始 type 索引，让校验器/解码器去拒绝；
                // run 模式下这是无效模块，标记不支持，避免逐条断言误报。
                // strict 模式（assert_invalid）必须**判**这个模块：保留原始 type 索引，让
                // validate 按 §3.3.2 拒绝（它现在只在解码期放宽索引范围检查）。run 模式下
                // 这是无效模块，标记不支持，避免逐条断言误报。
                // 注意这里是 `strict_` 而不是 `!strict_`：旧表达式把两个模式写反了，
                // 导致 assert_invalid 的 `(func (type 42))` 永远走 skip，从未真正判过。
                fn.supported = strict_;
                fn.why = "type 索引越界";
            }
        } else {
            const auto idx = add_implicit_type(h.sig.type, h.sig.unsupported);
            fn.type_index = idx;
            fn.type = types_[idx].type;
            if (h.sig.unsupported) {
                fn.supported = false;
                fn.why = "函数签名含不支持的 valtype（已用 i32 占位）";
            }
        }
        fn.locals = h.sig.locals;
        if (h.sig.unsupported) fn.locals.clear();
        fn.local_types = fn.type.params;
        for (auto v : fn.locals) fn.local_types.push_back(v);
        // param 名 + local 名（同名后者覆盖，文本格式本身不允许重名）
        for (std::size_t k = 0; k < fn.type.params.size(); ++k) {
            if (k < h.sig.param_names.size() && !h.sig.param_names[k].empty())
                fn.local_names[h.sig.param_names[k]] = static_cast<std::uint32_t>(k);
        }
        for (std::size_t k = 0; k < fn.locals.size(); ++k) {
            if (k < h.sig.local_names.size() && !h.sig.local_names[k].empty())
                fn.local_names[h.sig.local_names[k]] =
                    static_cast<std::uint32_t>(fn.type.params.size() + k);
        }
        const auto index = static_cast<std::uint32_t>(funcs_.size());
        fn.is_import = false;
        funcs_.push_back(std::move(fn));
        if (!h.name.empty()) func_names_[h.name] = index;
        for (const auto& ex : h.exports) {
            export_funcs_[ex] = index;
            exports_.push_back(ExportDef{ex, wasm::ExternKind::func, index});
        }
    }
}

// 全局初值：run 模式只接受可静态折叠的常量表达式；strict 模式按原样编码。
auto ModuleCompiler::eval_init(const Node& n, const std::vector<std::uint64_t>& values,
                               std::uint64_t& out) -> bool {
    if (n.kind != Node::Kind::list || n.items.empty()) return false;
    const auto head = n.items[0].text;
    std::uint64_t bits = 0;
    if (const auto hop = wat_op(head); hop && is_const_op(*hop) && n.items.size() >= 2) {
        // malformed 模式：初值里的字面量同样按文本格式判（宽松解析器会救活 `_100`）。
        if (!check_literal(n.items[1], *hop)) return false;
    }
    if (head == "i32.const" && n.items.size() >= 2) {
        if (!wast::detail::parse_i32_bits(n.items[1].text, bits)) return false;
        out = bits;
        return true;
    }
    if (head == "i64.const" && n.items.size() >= 2) {
        if (!wast::detail::parse_i64_bits(n.items[1].text, bits)) return false;
        out = bits;
        return true;
    }
    if (head == "f32.const" && n.items.size() >= 2) {
        const auto v = wast::detail::parse_float_value(n.items[1].text, ValueKind::f32, false);
        if (!v.valid) return false;
        out = v.bits;
        return true;
    }
    if (head == "f64.const" && n.items.size() >= 2) {
        const auto v = wast::detail::parse_float_value(n.items[1].text, ValueKind::f64, false);
        if (!v.valid) return false;
        out = v.bits;
        return true;
    }
    if (head == "global.get" && n.items.size() >= 2) {
        std::uint32_t idx = 0;
        std::string name;
        const bool named = parse_ref(n.items[1], name, idx);
        if (named) {
            const auto it = global_names_.find(name);
            if (it == global_names_.end()) return false;
            idx = it->second;
        }
        if (idx >= values.size()) return false;
        out = values[idx];
        return true;
    }
    const auto op = wat_op(head);
    if (!op || !is_numeric_op(*op)) return false;
    if (n.items.size() < 2) return false;
    std::vector<std::uint64_t> vals;
    for (std::size_t i = 1; i < n.items.size(); ++i) {
        std::uint64_t v = 0;
        if (!eval_init(n.items[i], values, v)) return false;
        vals.push_back(v);
    }
    // 仅支持常见的二元整数/浮点折叠（global.wast 用到 add/sub/mul）。
    const auto a = vals.size() >= 1 ? vals[0] : 0;
    const auto b = vals.size() >= 2 ? vals[1] : 0;
    switch (*op) {
        case wasm::Op::i32_add: out = static_cast<std::uint32_t>(a + b); return true;
        case wasm::Op::i32_sub: out = static_cast<std::uint32_t>(a - b); return true;
        case wasm::Op::i32_mul: out = static_cast<std::uint32_t>(a * b); return true;
        case wasm::Op::i32_and: out = static_cast<std::uint32_t>(a & b); return true;
        case wasm::Op::i32_or: out = static_cast<std::uint32_t>(a | b); return true;
        case wasm::Op::i32_xor: out = static_cast<std::uint32_t>(a ^ b); return true;
        case wasm::Op::i64_add: out = a + b; return true;
        case wasm::Op::i64_sub: out = a - b; return true;
        case wasm::Op::i64_mul: out = a * b; return true;
        case wasm::Op::i64_and: out = a & b; return true;
        case wasm::Op::i64_or: out = a | b; return true;
        case wasm::Op::i64_xor: out = a ^ b; return true;
        case wasm::Op::f32_add:
        case wasm::Op::f32_sub:
        case wasm::Op::f32_mul: {
            float x = 0, y = 0;
            const auto xb = static_cast<std::uint32_t>(a);
            const auto yb = static_cast<std::uint32_t>(b);
            std::memcpy(&x, &xb, 4);
            std::memcpy(&y, &yb, 4);
            const float r = *op == wasm::Op::f32_add ? x + y
                            : *op == wasm::Op::f32_sub ? x - y
                                                       : x * y;
            std::uint32_t rb = 0;
            std::memcpy(&rb, &r, 4);
            out = rb;
            return true;
        }
        case wasm::Op::f64_add:
        case wasm::Op::f64_sub:
        case wasm::Op::f64_mul: {
            double x = 0, y = 0;
            std::memcpy(&x, &a, 8);
            std::memcpy(&y, &b, 8);
            const double r = *op == wasm::Op::f64_add ? x + y
                             : *op == wasm::Op::f64_sub ? x - y
                                                        : x * y;
            std::memcpy(&out, &r, 8);
            return true;
        }
        default: return false;
    }
}

// ——— 多指令全局初值（`extended-const`）的静态求值 ———
//
// 规范 §3.3.7 的常量表达式在 extended-const 提案下允许 `i32`/`i64` 的
// add/sub/mul 串起来（`(global i32 (i32.const 1) (i32.const 2) (i32.add))`
// 是**平坦**写法，不是折叠嵌套）。旧的 run 模式只认"单条初值项"，所以这类
// 模块整体被计 skip；这里补一个栈机求值器。
//
// **只认 validate 的 `check_const_expr` 放的集合**：t.const、global.get
// （前序全局）、i32/i64 的 add/sub/mul。别的运算（f32.add、i32.and…）在常量
// 表达式里本来就非法，驱动**不**假装支持——求值失败就照旧 skip。
//
// 值口径与 `emit_const_init` 一致：i32 只保留低 32 位，i64 全 64 位。
auto ModuleCompiler::eval_init_item(const Node& n, const std::vector<std::uint64_t>& values,
                                    std::vector<InitSlot>& stack) -> bool {
    if (n.kind != Node::Kind::list || n.items.empty()) return false;
    const auto head = n.items[0].text;
    std::uint64_t bits = 0;
    if (head == "i32.const" && n.items.size() >= 2) {
        if (!wast::detail::parse_i32_bits(n.items[1].text, bits)) return false;
        stack.push_back({wasm::ValType::i32, static_cast<std::uint32_t>(bits)});
        return true;
    }
    if (head == "i64.const" && n.items.size() >= 2) {
        if (!wast::detail::parse_i64_bits(n.items[1].text, bits)) return false;
        stack.push_back({wasm::ValType::i64, bits});
        return true;
    }
    if (head == "global.get" && n.items.size() >= 2) {
        std::uint32_t idx = 0;
        std::string name;
        const bool named = parse_ref(n.items[1], name, idx);
        if (named) {
            const auto it = global_names_.find(name);
            if (it == global_names_.end()) return false;
            idx = it->second;
        }
        if (idx >= values.size() || idx >= globals_.size()) return false;
        stack.push_back({globals_[idx].type, values[idx]});
        return true;
    }
    const auto op = wat_op(head);
    if (!op) return false;
    const bool is32 = *op == wasm::Op::i32_add || *op == wasm::Op::i32_sub ||
                      *op == wasm::Op::i32_mul;
    const bool is64 = *op == wasm::Op::i64_add || *op == wasm::Op::i64_sub ||
                      *op == wasm::Op::i64_mul;
    if (!is32 && !is64) return false;
    // 嵌套折叠写法：先把子项求值进同一个栈（平坦写法里项下没有子项，这里就是空循环）。
    for (std::size_t i = 1; i < n.items.size(); ++i) {
        if (!eval_init_item(n.items[i], values, stack)) return false;
    }
    if (stack.size() < 2) return false;
    const auto want = is32 ? wasm::ValType::i32 : wasm::ValType::i64;
    if (stack.back().type != want || stack[stack.size() - 2].type != want) return false;
    const auto b = stack.back().bits;
    const auto a = stack[stack.size() - 2].bits;
    stack.pop_back();
    const bool add = *op == (is32 ? wasm::Op::i32_add : wasm::Op::i64_add);
    const bool sub = *op == (is32 ? wasm::Op::i32_sub : wasm::Op::i64_sub);
    if (is32) {
        // 先提升到 64 位再算，最后截断——避免 `uint32_t` 乘法/加法提升到 `int` 溢出。
        const auto x = static_cast<std::uint64_t>(static_cast<std::uint32_t>(a));
        const auto y = static_cast<std::uint64_t>(static_cast<std::uint32_t>(b));
        const auto r = add ? x + y : sub ? x - y : x * y;
        stack.back() = {want, static_cast<std::uint32_t>(r)};
    } else {
        stack.back() = {want, add ? a + b : sub ? a - b : a * b};
    }
    return true;
}

/// 一条全局的全部初值项（平坦写法有多个）→ 一个值。恰好留下 1 个**类型正确**的值才算成功。
auto ModuleCompiler::eval_init_extconst(const std::vector<const Node*>& items,
                                        const std::vector<std::uint64_t>& values,
                                        wasm::ValType want, std::uint64_t& out) -> bool {
    std::vector<InitSlot> stack{};
    stack.reserve(items.size());
    for (const Node* in : items) {
        if (in == nullptr || !eval_init_item(*in, values, stack)) return false;
    }
    if (stack.size() != 1 || stack.front().type != want) return false;
    out = stack.front().bits;
    return true;
}

// strict 模式：把初值表达式按原字节编码（供校验器拒绝）。
auto ModuleCompiler::emit_init(const Node& n, Bytes& out) -> bool {
    if (n.kind != Node::Kind::list || n.items.empty()) return false;
    const auto head = n.items[0].text;
    const auto head_op = wat_op(head);
    if (head_op && is_const_op(*head_op) && n.items.size() >= 2) {
        const auto op = *head_op;
        // malformed 模式：初值里的字面量同样按文本格式判（宽松解析器会救活 `_100`）。
        if (!check_literal(n.items[1], op)) return false;
        put_op(out, op);
        if (op == wasm::Op::i32_const) {
            std::uint64_t bits = 0;
            if (!wast::detail::parse_i32_bits(n.items[1].text, bits)) return false;
            put_s32(out, static_cast<std::int32_t>(static_cast<std::uint32_t>(bits)));
        } else if (op == wasm::Op::i64_const) {
            std::uint64_t bits = 0;
            if (!wast::detail::parse_i64_bits(n.items[1].text, bits)) return false;
            put_s64(out, static_cast<std::int64_t>(bits));
        } else if (op == wasm::Op::f32_const) {
            const auto v = wast::detail::parse_float_value(n.items[1].text, ValueKind::f32, false);
            if (!v.valid) return false;
            put_f32(out, static_cast<std::uint32_t>(v.bits));
        } else {
            const auto v = wast::detail::parse_float_value(n.items[1].text, ValueKind::f64, false);
            if (!v.valid) return false;
            put_f64(out, v.bits);
        }
        return true;
    }
    if (head == "global.get" && n.items.size() >= 2) {
        std::uint32_t idx = 0;
        std::string name;
        const bool named = parse_ref(n.items[1], name, idx);
        if (named) {
            const auto it = global_names_.find(name);
            if (it == global_names_.end()) return false;
            idx = it->second;
        }
        put_u8(out, static_cast<std::uint8_t>(wasm::Op::global_get));
        put_u32(out, idx);
        return true;
    }
    if (head == "nop" || head == "unreachable") {
        put_u8(out, static_cast<std::uint8_t>(*wat_op(head)));
        return true;
    }
    const auto op = wat_op(head);
    if (!op || !is_numeric_op(*op)) return false;
    for (std::size_t i = 1; i < n.items.size(); ++i) {
        if (!emit_init(n.items[i], out)) return false;
    }
    put_u8(out, static_cast<std::uint8_t>(*op));
    return true;
}

auto ModuleCompiler::emit_const_init(Bytes& out, wasm::ValType t, std::uint64_t bits) -> void {
    switch (t) {
        case wasm::ValType::i32:
            put_u8(out, static_cast<std::uint8_t>(wasm::Op::i32_const));
            put_s32(out, static_cast<std::int32_t>(static_cast<std::uint32_t>(bits)));
            break;
        case wasm::ValType::i64:
            put_u8(out, static_cast<std::uint8_t>(wasm::Op::i64_const));
            put_s64(out, static_cast<std::int64_t>(bits));
            break;
        case wasm::ValType::f32:
            put_u8(out, static_cast<std::uint8_t>(wasm::Op::f32_const));
            put_f32(out, static_cast<std::uint32_t>(bits));
            break;
        case wasm::ValType::f64:
            put_u8(out, static_cast<std::uint8_t>(wasm::Op::f64_const));
            put_f64(out, bits);
            break;
        default:
            put_u8(out, static_cast<std::uint8_t>(wasm::Op::i32_const));
            put_s32(out, 0);
            break;
    }
    put_u8(out, 0x0B);
}

auto ModuleCompiler::parse_globals() -> void {
    const auto is_inline_import = [](const Node& f) {
        for (const auto& it : f.items) {
            if (it.is_list("import")) return true;
        }
        return false;
    };
    std::vector<std::uint64_t> values;
    values.reserve(globals_.size());
    for (const auto& g : globals_) values.push_back(g.init);

    for (const Node* f : fields()) {
        if (!f->is_list("global")) continue;
        if (is_inline_import(*f)) continue;
        GlobalDecl decl{};
        std::size_t i = 1;
        if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
            f->items[i].text.starts_with("$")) {
            decl.name = f->items[i].text.substr(1);
            ++i;
        }
        for (; i < f->items.size(); ++i) {
            const auto& it = f->items[i];
            if (it.is_list("export")) {
                if (it.items.size() >= 2 && it.items[1].kind == Node::Kind::str)
                    decl.exports.push_back(it.items[1].text);
                continue;
            }
            if (!parse_global_type(it, decl.type, decl.mut)) {
                // externref/funcref/v128：run 模式用 i32 占位（引用它的函数会被传播成
                // 不支持并换成 trap 体）；strict 模式不能改写，整条断言计 skip。
                if (it.kind == Node::Kind::atom || it.is_list("mut")) {
                    decl.type = wasm::ValType::i32;
                    decl.unsupported = true;
                    if (it.is_list("mut")) decl.mut = true;
                    ++i;
                    break;
                }
                continue;
            }
            ++i;
            break;
        }
        for (; i < f->items.size(); ++i) decl.init.push_back(&f->items[i]);

        GlobalDef g{};
        g.name = decl.name;
        g.mut = decl.mut;
        g.type = decl.type;
        if (decl.unsupported || !valtype_supported(g.type)) {
            if (strict_) {
                fail("global 类型不是 i32/i64/f32/f64");
                return;
            }
            g.type = wasm::ValType::i32;
            g.init = 0;
            g.rewritten = true;
        } else if (strict_) {
            Bytes raw;
            for (const Node* in : decl.init) {
                if (!emit_init(*in, raw)) {
                    fail("global 初值表达式不支持");
                    return;
                }
            }
            g.raw_init = std::move(raw);
            g.has_raw_init = true;
        } else if (decl.init.size() == 1) {
            // 单条初值项：折叠嵌套写法（`(i32.add (i32.const 1) (i32.const 2))`）
            // 走老的求值器，行为一字不改。
            std::uint64_t v = 0;
            if (!eval_init(*decl.init[0], values, v)) {
                fail("global 初值无法静态折叠");
                return;
            }
            g.init = v;
        } else {
            // 多条初值项 = 平坦的 extended-const 写法。只认 i32/i64 的 add/sub/mul
            // 与 t.const / global.get，且值类型必须等于声明的全局类型；其余形态
            // （含 0 条：类型都没解析出来）仍然 skip。
            std::uint64_t v = 0;
            if (!eval_init_extconst(decl.init, values, g.type, v)) {
                fail("global 初值不是单个常量表达式");
                return;
            }
            g.init = v;
        }
        const auto idx = static_cast<std::uint32_t>(globals_.size());
        if (!g.name.empty()) global_names_[g.name] = idx;
        globals_.push_back(std::move(g));
        values.push_back(globals_.back().init);
        for (const auto& ex : decl.exports) {
            exports_.push_back(ExportDef{ex, wasm::ExternKind::global, idx});
        }
    }
}

auto ModuleCompiler::parse_memories_tables() -> void {
    // inline 导入（`(memory (import "m" "n") 1)` / `(table (import "m" "n") 1 funcref)`）：
    // 以前这里静默 continue，模块就"凭空少了这张表/这块内存"，再被 validate / 执行期
    // 按错误形状解读（linking.wast:364-385 就靠这一点）。现在如实处理：
    // spectest 的导入合成为本地定义，其余一律算"需要链接"→skip。
    const auto inline_import_of = [&](const Node& field) -> const Node* {
        for (const auto& it : field.items) {
            if (it.is_list("import")) return &it;
        }
        return nullptr;
    };
    for (const Node* f : fields()) {
        if (f->is_list("memory")) {
            if (const Node* imp = inline_import_of(*f); imp != nullptr) {
                const std::string mod = imp->items.size() >= 3 ? imp->items[1].text : std::string{};
                const std::string nm = imp->items.size() >= 3 ? imp->items[2].text : std::string{};
                if (mod != "spectest" || nm != "memory") {
                    fail(std::format("需要非 spectest 内存导入 {}.{}", mod, nm));
                    return;
                }
                if (has_memory_) {
                    fail("多于 1 个内存");
                    return;
                }
                has_memory_ = true;
                mem_min_ = 1;
                mem_max_ = 2;
                mem_has_max_ = true;
                continue;
            }
            if (has_memory_) {
                fail("多于 1 个内存");
                return;
            }
            has_memory_ = true;
            mem_min_ = 0;
            mem_max_ = 0;
            mem_has_max_ = false;
            int numeric_count = 0;
            std::size_t i = 1;
            while (i < f->items.size()) {
                const auto& it = f->items[i];
                if (it.kind == Node::Kind::atom && it.text.starts_with("$")) { ++i; continue; }
                if (it.is_list("export")) {
                    if (it.items.size() >= 2 && it.items[1].kind == Node::Kind::str)
                        exports_.push_back(
                            ExportDef{it.items[1].text, wasm::ExternKind::memory, 0});
                    ++i;
                    continue;
                }
                if (it.is_list("data")) {
                    Bytes bytes;
                    for (std::size_t k = 1; k < it.items.size(); ++k) {
                        if (it.items[k].kind == Node::Kind::str) {
                            for (char c : it.items[k].text)
                                bytes.push_back(static_cast<std::byte>(
                                    static_cast<unsigned char>(c)));
                        }
                    }
                    const auto pages = static_cast<std::uint32_t>(
                        (bytes.size() + kPageSize - 1) / kPageSize);
                    if (pages > mem_min_) mem_min_ = pages;
                    data_.push_back(DataDef{0, std::move(bytes)});
                    ++i;
                    continue;
                }
                if (it.kind == Node::Kind::atom && it.text == "shared") {
                    fail("shared memory 不支持（需要 threads 提案的完整链接）");
                    return;
                }
                if (it.kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(it.text, v) && v <= 0xFFFF'FFFFull) {
                        if (numeric_count == 0) {
                            mem_min_ = static_cast<std::uint32_t>(v);
                            ++numeric_count;
                        } else if (numeric_count == 1) {
                            mem_max_ = static_cast<std::uint32_t>(v);
                            mem_has_max_ = true;
                            ++numeric_count;
                        } else {
                            fail("memory 字段过多");
                            return;
                        }
                        ++i;
                        continue;
                    }
                }
                fail("memory 字段不支持");
                return;
            }
        } else if (f->is_list("table")) {
            if (const Node* imp = inline_import_of(*f); imp != nullptr) {
                const std::string mod = imp->items.size() >= 3 ? imp->items[1].text : std::string{};
                const std::string nm = imp->items.size() >= 3 ? imp->items[2].text : std::string{};
                if (mod != "spectest" || nm != "table") {
                    fail(std::format("需要非 spectest 表导入 {}.{}", mod, nm));
                    return;
                }
                if (tables_.size() >= 2) {
                    fail("多于 2 张表");
                    return;
                }
                TableDef t{};
                t.min = 10;
                t.max = 20;
                t.has_max = true;
                for (const auto& it : f->items) {
                    if (it.kind == Node::Kind::atom && it.text.starts_with("$")) {
                        t.name = it.text.substr(1);
                        break;
                    }
                }
                if (!t.name.empty()) {
                    table_index_names_[t.name] = static_cast<std::uint32_t>(tables_.size());
                }
                tables_.push_back(t);
                continue;
            }
            if (tables_.size() >= 2) {
                fail("多于 2 张表");
                return;
            }
            TableDef t{};
            std::size_t i = 1;
            bool got_elem_type = false;
            int numeric_count = 0;
            while (i < f->items.size()) {
                const auto& it = f->items[i];
                if (it.kind == Node::Kind::atom && it.text.starts_with("$")) {
                    t.name = it.text.substr(1);
                    ++i;
                    continue;
                }
                if (it.is_list("export")) {
                    if (it.items.size() >= 2 && it.items[1].kind == Node::Kind::str)
                        t.exports.push_back(it.items[1].text);
                    ++i;
                    continue;
                }
                if (it.is_list("elem")) {
                    ElemDef e{};
                    e.table = static_cast<std::uint32_t>(tables_.size());
                    e.offset = 0;
                    for (std::size_t k = 1; k < it.items.size(); ++k) {
                        std::uint32_t idx = 0;
                        std::string nm;
                        if (parse_ref(it.items[k], nm, idx)) {
                            const auto fnd = func_names_.find(nm);
                            if (fnd == func_names_.end()) {
                                fail(std::format("elem 里的函数 ${} 不存在", nm));
                                return;
                            }
                            e.funcs.push_back(fnd->second);
                        } else {
                            e.funcs.push_back(idx);
                        }
                    }
                    if (e.funcs.size() > t.min) t.min = static_cast<std::uint32_t>(e.funcs.size());
                    elems_.push_back(std::move(e));
                    ++i;
                    continue;
                }
                if (it.kind == Node::Kind::atom &&
                    (it.text == "funcref" || it.text == "externref")) {
                    if (it.text != "funcref") {
                        fail("表元素类型不是 funcref");
                        return;
                    }
                    got_elem_type = true;
                    ++i;
                    continue;
                }
                if (it.kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(it.text, v) && v <= 0xFFFF'FFFFull) {
                        if (numeric_count == 0) {
                            t.min = static_cast<std::uint32_t>(v);
                            ++numeric_count;
                        } else if (numeric_count == 1) {
                            t.max = static_cast<std::uint32_t>(v);
                            t.has_max = true;
                            ++numeric_count;
                        } else {
                            fail("table 字段过多");
                            return;
                        }
                        ++i;
                        continue;
                    }
                }
                fail("table 字段不支持");
                return;
            }
            if (!got_elem_type) {
                fail("table 缺少 funcref");
                return;
            }
            const auto idx = static_cast<std::uint32_t>(tables_.size());
            for (const auto& ex : t.exports) {
                exports_.push_back(ExportDef{ex, wasm::ExternKind::table, idx});
            }
            if (!t.name.empty()) table_index_names_[t.name] = idx;
            tables_.push_back(std::move(t));
        }
    }
}

auto ModuleCompiler::parse_elems_data() -> void {
    // 偏移表达式按**原字节**编码，不做常量折叠：§3.3.7 要求"decode 成功、validate 拒绝"，
    // 空表达式 / 两条 i32.const / nop / f32.neg 这类非法偏移只有原样编码到字节里，
    // validator 才有机会拒绝（elem.wast:748-807 / data.wast:412-500）。
    // 合法偏移（单条 i32.const、global.get、extended-const）照样能解出静态偏移。
    auto encode_offset = [&](const Node& it, Bytes& raw, std::uint32_t& folded) -> bool {
        const Node* single = nullptr;
        if (it.is_list("offset")) {
            for (std::size_t k = 1; k < it.items.size(); ++k) {
                if (!emit_init(it.items[k], raw)) return false;
            }
            if (it.items.size() == 2) single = &it.items[1];
        } else {
            if (!emit_init(it, raw)) return false;
            single = &it;
        }
        if (single != nullptr && single->is_list("i32.const") && single->items.size() >= 2) {
            std::uint64_t v = 0;
            if (wast::detail::parse_u64(single->items[1].text, v)) {
                folded = static_cast<std::uint32_t>(v);
            }
        }
        return true;
    };

    for (const Node* f : fields()) {
        if (f->is_list("elem")) {
            ElemDef e{};
            std::size_t i = 1;
            // 段名（`(elem $e (i32.const 0) func $f)`）：table.init 用，本驱动不支持
            // table.init，但名字本身不能当成元素。
            if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
                f->items[i].text.starts_with("$")) {
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_list("table")) {
                const auto& tn = f->items[i];
                if (tn.items.size() >= 2) {
                    std::uint32_t idx = 0;
                    std::string nm;
                    if (parse_ref(tn.items[1], nm, idx) && idx == 0) {
                        // 表名 → 下标：v0.2 的表没有名字，只认 0 号表。
                        e.table = 0;
                    } else {
                        e.table = idx;
                    }
                }
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_atom("declare")) {
                // declarative 段只服务于 ref.func 的声明性检查（select.wast 的主模块带这一行）。
                e.declarative = true;
                ++i;
            } else if (i < f->items.size() && f->items[i].is_atom("passive")) {
                e.passive = true;
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_atom("func")) ++i;
            if (!e.passive && !e.declarative) {
                if (i < f->items.size() && f->items[i].kind == Node::Kind::list) {
                    if (!encode_offset(f->items[i], e.raw_offset, e.offset)) {
                        fail("elem 的偏移表达式不支持");
                        return;
                    }
                    e.has_raw_offset = true;
                    ++i;
                } else {
                    // 没有偏移表达式 ? 文本格式里的被动段（`(elem func $f)`）。
                    e.passive = true;
                }
            }
            // 主动段的 `func` 关键字在偏移表达式**之后**（`(elem (i32.const 0) func $f)`）。
            if (i < f->items.size() && f->items[i].is_atom("func")) ++i;
            if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
                (f->items[i].text == "funcref" || f->items[i].text == "externref" ||
                 f->items[i].text == "anyref")) {
                // 元素是常量表达式（`funcref (ref.func $f)`）的形态：v0.2 不支持引用类型。
                fail("elem 的元素表达式形态不支持");
                return;
            }
            for (; i < f->items.size(); ++i) {
                std::uint32_t idx = 0;
                std::string nm;
                if (parse_ref(f->items[i], nm, idx)) {
                    const auto fnd = func_names_.find(nm);
                    if (fnd == func_names_.end()) {
                        fail(std::format("elem 里的函数 ${} 不存在", nm));
                        return;
                    }
                    e.funcs.push_back(fnd->second);
                } else if (f->items[i].kind == Node::Kind::atom) {
                    e.funcs.push_back(idx);
                } else {
                    fail("elem 字段不支持");
                    return;
                }
            }
            elems_.push_back(std::move(e));
        } else if (f->is_list("data")) {
            DataDef d{};
            std::size_t i = 1;
            std::string seg_name;
            if (i < f->items.size() && f->items[i].kind == Node::Kind::atom &&
                f->items[i].text.starts_with("$")) {
                seg_name = f->items[i].text.substr(1);  // 段名（`(data $d ...)`）
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_list("memory")) {
                const auto& mn = f->items[i];
                if (mn.items.size() >= 2) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(mn.items[1].text, v)) {
                        d.memory = static_cast<std::uint32_t>(v);
                    }
                }
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_atom("passive")) {
                d.passive = true;
                ++i;
            }
            if (!d.passive) {
                if (i < f->items.size() && f->items[i].kind == Node::Kind::list) {
                    if (!encode_offset(f->items[i], d.raw_offset, d.offset)) {
                        fail("data 的偏移表达式不支持");
                        return;
                    }
                    d.has_raw_offset = true;
                    ++i;
                } else {
                    // 没有偏移表达式 ? 被动段（`(data "abc")` 是 memory.init 的数据源）。
                    d.passive = true;
                }
            }
            for (; i < f->items.size(); ++i) {
                if (f->items[i].kind != Node::Kind::str) {
                    fail("data 字段不是字符串");
                    return;
                }
                for (char c : f->items[i].text) {
                    d.bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(c)));
                }
            }
            data_.push_back(std::move(d));
            if (!seg_name.empty()) {
                data_names_[seg_name] = static_cast<std::uint32_t>(data_.size() - 1);
            }
        }
    }
}

auto ModuleCompiler::parse_exports() -> void {
    for (const Node* f : fields()) {
        if (f->is_list("start")) {
            has_start_ = true;
            fail("start 段不支持（Vm 不执行 start）");
            continue;
        }
        if (!f->is_list("export")) continue;
        if (f->items.size() < 3 || f->items[1].kind != Node::Kind::str ||
            f->items[2].kind != Node::Kind::list) {
            fail("export 形态不支持");
            continue;
        }
        const std::string name = f->items[1].text;
        const Node& desc = f->items[2];
        if (desc.is_list("func") && desc.items.size() >= 2) {
            std::uint32_t idx = 0;
            std::string nm;
            const bool named = parse_ref(desc.items[1], nm, idx);
            if (named) {
                const auto it = func_names_.find(nm);
                if (it == func_names_.end()) {
                    fail(std::format("export 引用了不存在的函数 ${}", nm));
                    continue;
                }
                idx = it->second;
            }
            exports_.push_back(ExportDef{name, wasm::ExternKind::func, idx});
            export_funcs_[name] = idx;
        } else if (desc.is_list("global") && desc.items.size() >= 2) {
            std::uint32_t idx = 0;
            std::string nm;
            const bool named = parse_ref(desc.items[1], nm, idx);
            if (named) {
                const auto it = global_names_.find(nm);
                if (it == global_names_.end()) {
                    fail(std::format("export 引用了不存在的全局 ${}", nm));
                    continue;
                }
                idx = it->second;
            }
            exports_.push_back(ExportDef{name, wasm::ExternKind::global, idx});
        } else if (desc.is_list("memory") || desc.is_list("table")) {
            // 导出项的下标必须原样带上：`(export "a" (memory 1))` 是**越界**导出
            //（exports.wast:206-240 "unknown memory"），当成 0 号会把它错误地合法化。
            const bool is_memory = desc.is_list("memory");
            std::uint32_t idx = 0;
            if (desc.items.size() >= 2 && desc.items[1].kind == Node::Kind::atom) {
                std::uint64_t v = 0;
                if (wast::detail::parse_u64(desc.items[1].text, v)) {
                    idx = static_cast<std::uint32_t>(v);
                }
            }
            exports_.push_back(ExportDef{
                name, is_memory ? wasm::ExternKind::memory : wasm::ExternKind::table, idx});
        } else {
            fail("export 描述不支持");
        }
    }
}

// ——— 函数体 ———

class BodyCompiler {
public:
    BodyCompiler(ModuleCompiler& mc, FuncDef& fn, bool allow_control)
        : mc_(mc), fn_(fn), allow_control_(allow_control) {}

    [[nodiscard]] auto run() -> bool {
        if (fn_.body_parent == nullptr) return false;
        std::size_t idx = fn_.body_start;
        if (!parse_seq(*fn_.body_parent, idx, {})) return false;
        if (idx != fn_.body_parent->items.size()) {
            why_ = "函数体没有解析完";
            return false;
        }
        put_u8(out_, 0x0B);
        fn_.body = std::move(out_);
        fn_.calls = calls_;
        fn_.global_refs = global_refs_;
        fn_.uses_call_indirect = uses_call_indirect_;
        return true;
    }

    [[nodiscard]] auto why() const -> const std::string& { return why_; }
    /// 失败原因是"按实现的文本规则判定畸形"（malformed 模式），而不是能力缺口。
    [[nodiscard]] auto why_malformed() const noexcept -> bool { return why_malformed_; }

private:
    /// 驱动不支持这种语法：调用方必须计 skip。
    auto bad(std::string why) -> bool {
        why_ = std::move(why);
        return false;
    }
    /// 按实现的规则判定畸形：调用方计 pass。
    auto reject(std::string why) -> bool {
        why_ = std::move(why);
        why_malformed_ = true;
        return false;
    }
    bool why_malformed_{false};
    auto parse_seq(const Node& parent, std::size_t& idx, std::string_view stop) -> bool {
        while (idx < parent.items.size()) {
            const auto& ch = parent.items[idx];
            if (ch.kind == Node::Kind::atom) {
                if (ch.text == "end" || ch.text == "else") return true;
                if (!stop.empty() && ch.text == stop) return true;
                if (!parse_flat(parent, idx)) return false;
            } else if (ch.kind == Node::Kind::list) {
                if (!parse_folded(ch)) return false;
                ++idx;
            } else {
                why_ = "函数体里出现字符串";
                return false;
            }
        }
        return true;
    }

    auto parse_typeuse(const Node& n, wasm::ValType& result) -> bool {
        result = wasm::ValType::empty;
        if (n.is_list("result")) {
            if (n.items.size() == 1) return true;
            if (n.items.size() == 2 && n.items[1].kind == Node::Kind::atom) {
                const auto vt = parse_valtype(n.items[1].text);
                if (!vt) {
                    why_ = "block 结果类型不支持";
                    return false;
                }
                result = *vt;
                return true;
            }
            why_ = "多值 block（驱动不支持）";
            return false;
        }
        if (n.is_list("param")) {
            // malformed 模式：blocktype 的 param 不能起名字（规范 §6.4.4）。
            if (mc_.malformed_mode() && n.items.size() >= 2 &&
                n.items[1].kind == Node::Kind::atom && n.items[1].text.starts_with("$")) {
                return reject("blocktype 的 param 不能起名字");
            }
            return bad("带参数的 block（多值，驱动不支持）");
        }
        if (n.is_list("type")) {
            std::uint32_t idx = 0;
            if (n.items.size() < 2 || !mc_.resolve_type(n.items[1], idx)) {
                why_ = "block 的 type 索引不支持";
                return false;
            }
            const auto& t = mc_.types_[idx];
            if (t.rewritten || !t.type.params.empty() || t.type.results.size() > 1) {
                why_ = "多值/不支持的 blocktype";
                return false;
            }
            if (t.type.results.size() == 1) result = t.type.results[0];
            return true;
        }
        why_ = "未知的 blocktype";
        return false;
    }

    auto resolve_label(const Node& n, std::uint32_t& depth) -> bool {
        std::string name;
        std::uint32_t idx = 0;
        const bool named = parse_ref(n, name, idx);
        if (!named) {
            // malformed 模式：既不是 `$name` 也不是索引（`0drop`、`0$l`）→ 畸形。
            if (mc_.malformed_mode()) {
                std::uint64_t v = 0;
                if (n.kind != Node::Kind::atom || !wast::detail::parse_u64(n.text, v)) {
                    return reject(std::format("标签不是索引: {}", n.text));
                }
            }
            depth = idx;
            return true;
        }
        for (std::size_t i = labels_.size(); i > 0; --i) {
            if (labels_[i - 1] == name) {
                depth = static_cast<std::uint32_t>(labels_.size() - i);
                return true;
            }
        }
        // malformed 模式：引用了不存在的标签，规范判"unknown label"畸形。
        if (mc_.malformed_mode()) return reject(std::format("标签 ${} 不存在", name));
        return bad(std::format("标签 ${} 不存在", name));
    }

    auto resolve_local(const Node& n, std::uint32_t& idx) -> bool {
        std::string name;
        std::uint32_t v = 0;
        const bool named = parse_ref(n, name, v);
        if (!named) {
            idx = v;
            return true;
        }
        const auto it = fn_.local_names.find(name);
        if (it == fn_.local_names.end()) {
            why_ = std::format("局部变量 ${} 不存在", name);
            return false;
        }
        idx = it->second;
        return true;
    }

    auto resolve_func(const Node& n, std::uint32_t& idx) -> bool {
        std::string name;
        std::uint32_t v = 0;
        const bool named = parse_ref(n, name, v);
        if (!named) {
            idx = v;
            return true;
        }
        const auto it = mc_.func_names_.find(name);
        if (it == mc_.func_names_.end()) {
            why_ = std::format("函数 ${} 不存在", name);
            return false;
        }
        idx = it->second;
        return true;
    }

    auto resolve_global(const Node& n, std::uint32_t& idx) -> bool {
        std::string name;
        std::uint32_t v = 0;
        const bool named = parse_ref(n, name, v);
        if (!named) {
            idx = v;
            return true;
        }
        const auto it = mc_.global_names_.find(name);
        if (it == mc_.global_names_.end()) {
            why_ = std::format("全局 ${} 不存在", name);
            return false;
        }
        idx = it->second;
        return true;
    }

    auto emit_blocktype(wasm::ValType result) -> void {
        put_u8(out_, static_cast<std::uint8_t>(result));
    }

    auto parse_flat(const Node& parent, std::size_t& idx) -> bool {
        const std::string opname = parent.items[idx].text;
        ++idx;
        if (opname == "block" || opname == "loop") {
            std::string label;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                parent.items[idx].text.starts_with("$")) {
                label = parent.items[idx].text.substr(1);
                ++idx;
            }
            wasm::ValType result = wasm::ValType::empty;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::list &&
                (parent.items[idx].is_list("result") || parent.items[idx].is_list("type") ||
                 parent.items[idx].is_list("param"))) {
                if (!parse_typeuse(parent.items[idx], result)) return false;
                ++idx;
            }
            put_u8(out_, static_cast<std::uint8_t>(opname == "block" ? wasm::Op::block
                                                                     : wasm::Op::loop));
            emit_blocktype(result);
            labels_.push_back(label);
            if (!parse_seq(parent, idx, "end")) return false;
            if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom ||
                parent.items[idx].text != "end") {
                why_ = "block/loop 缺少 end";
                return false;
            }
            ++idx;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                parent.items[idx].text.starts_with("$")) {
                // malformed 模式：`end $l` 的标签必须与 `block/loop $l` 一致。
                const std::string end_label = parent.items[idx].text.substr(1);
                if (mc_.malformed_mode() && end_label != label) {
                    return reject(std::format("end 的标签 ${} 与 block 的标签不匹配", end_label));
                }
                ++idx;
            }
            labels_.pop_back();
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::end));
            return true;
        }
        if (opname == "if") {
            std::string label;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                parent.items[idx].text.starts_with("$")) {
                label = parent.items[idx].text.substr(1);
                ++idx;
            }
            wasm::ValType result = wasm::ValType::empty;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::list &&
                (parent.items[idx].is_list("result") || parent.items[idx].is_list("type") ||
                 parent.items[idx].is_list("param"))) {
                if (!parse_typeuse(parent.items[idx], result)) return false;
                ++idx;
            }
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::if_));
            emit_blocktype(result);
            labels_.push_back(label);
            if (!parse_seq(parent, idx, "end")) return false;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                parent.items[idx].text == "else") {
                ++idx;
                put_u8(out_, static_cast<std::uint8_t>(wasm::Op::else_));
                if (!parse_seq(parent, idx, "end")) return false;
            }
            if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom ||
                parent.items[idx].text != "end") {
                why_ = "if 缺少 end";
                return false;
            }
            ++idx;
            if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                parent.items[idx].text.starts_with("$")) {
                // malformed 模式：`end $l` 的标签必须与 `if $l` 一致。
                const std::string end_label = parent.items[idx].text.substr(1);
                if (mc_.malformed_mode() && end_label != label) {
                    return reject(std::format("end 的标签 ${} 与 if 的标签不匹配", end_label));
                }
                ++idx;
            }
            labels_.pop_back();
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::end));
            return true;
        }

        const auto opv = wat_op(opname);
        if (!opv || *opv == wasm::Op::block || *opv == wasm::Op::loop || *opv == wasm::Op::if_ ||
            *opv == wasm::Op::else_ || *opv == wasm::Op::end) {
            // malformed 模式：不认识的指令名分两种——真提案但本驱动没实现（skip），
            // 或者废弃/拼错的指令名（规范判畸形 → pass）。见 is_unimplemented_instruction。
            if (mc_.malformed_mode() && !is_unimplemented_instruction(opname)) {
                return reject(std::format("未知指令 {}", opname));
            }
            return bad(std::format("未知/不支持的指令 {}", opname));
        }
        const auto op = *opv;

        // 立即数
        std::uint32_t imm1 = 0;
        std::uint32_t imm2 = 0;
        std::vector<std::uint32_t> labels;
        std::uint32_t align = 0;
        std::uint64_t offset = 0;
        bool got_align = false;
        bool got_offset = false;
        bool typed_select = false;

        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if: {
                if (idx >= parent.items.size()) {
                    why_ = std::format("{} 缺少标签", opname);
                    return false;
                }
                if (!resolve_label(parent.items[idx], imm1)) return false;
                ++idx;
                break;
            }
            case wasm::Op::br_table: {
                while (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom) {
                    const auto& a = parent.items[idx];
                    std::string nm;
                    std::uint32_t v = 0;
                    if (a.text.starts_with("$")) {
                        if (!resolve_label(a, v)) {
                            // 可能已经是下一条指令（指令名不会被当成标签解析）；这里保守失败
                            return false;
                        }
                        labels.push_back(v);
                        ++idx;
                    } else {
                        std::uint64_t uv = 0;
                        if (!wast::detail::parse_u64(a.text, uv) || uv > 0xFFFF'FFFFull) break;
                        labels.push_back(static_cast<std::uint32_t>(uv));
                        ++idx;
                    }
                }
                if (labels.empty()) {
                    if (mc_.malformed_mode()) return reject("br_table 缺少标签");
                    return bad("br_table 缺少标签");
                }
                break;
            }
            case wasm::Op::call:
            case wasm::Op::return_call: {
                if (idx >= parent.items.size()) {
                    why_ = std::format("{} 缺少函数", opname);
                    return false;
                }
                if (!resolve_func(parent.items[idx], imm1)) return false;
                calls_.push_back(imm1);
                ++idx;
                break;
            }
            case wasm::Op::call_indirect:
            case wasm::Op::return_call_indirect: {
                uses_call_indirect_ = true;
                // 尾调用提案的文本格式把 tableidx 放在 typeuse **之前**：
                //   `return_call_indirect tableidx? typeuse`
                // （call_indirect 的历史写法把 tableidx 放在末尾，下面保留原路径不动。）
                if (op == wasm::Op::return_call_indirect && idx < parent.items.size() &&
                    parent.items[idx].kind == Node::Kind::atom) {
                    if (!mc_.resolve_table(parent.items[idx], imm2)) {
                        why_ = "return_call_indirect 的表索引不支持";
                        return false;
                    }
                    ++idx;
                }
                if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::list &&
                    (parent.items[idx].is_list("type") || parent.items[idx].is_list("param") ||
                     parent.items[idx].is_list("result"))) {
                    const auto& tu = parent.items[idx];
                    if (tu.is_list("type")) {
                        if (tu.items.size() < 2 || !mc_.resolve_type(tu.items[1], imm1)) {
                            why_ = std::format("{} 的 type 索引不支持", opname);
                            return false;
                        }
                        if (mc_.types_[imm1].rewritten) {
                            why_ = std::format("{} 使用了被 i32 占位改写的类型", opname);
                            return false;
                        }
                    } else {
                        // malformed 模式：typeuse 缩写里的 param 不能带标识符
                        //（规范：缩写形式只允许 `(param valtype)*`，带名字即畸形）。
                        if (mc_.malformed_mode() && tu.is_list("param") && tu.items.size() >= 2 &&
                            tu.items[1].kind == Node::Kind::atom &&
                            tu.items[1].text.starts_with("$")) {
                            return reject(std::format(
                                "{} 的 typeuse 缩写里不能给参数起名字", opname));
                        }
                        SignatureDecl sig{};
                        if (tu.is_list("param")) mc_.parse_params(tu, sig);
                        if (tu.is_list("result")) mc_.parse_results(tu, sig);
                        if (sig.unsupported) {
                            why_ = std::format("{} 的签名不支持", opname);
                            return false;
                        }
                        imm1 = mc_.add_implicit_type(sig.type, false);
                    }
                    ++idx;
                } else {
                    why_ = std::format("{} 缺少 type use", opname);
                    return false;
                }
                if (op == wasm::Op::call_indirect && idx < parent.items.size() &&
                    parent.items[idx].kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(parent.items[idx].text, v)) {
                        imm2 = static_cast<std::uint32_t>(v);
                        ++idx;
                    }
                }
                break;
            }
            case wasm::Op::local_get:
            case wasm::Op::local_set:
            case wasm::Op::local_tee: {
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺局部索引", opname);
                    return false;
                }
                if (!resolve_local(parent.items[idx], imm1)) return false;
                ++idx;
                break;
            }
            case wasm::Op::global_get:
            case wasm::Op::global_set: {
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺全局索引", opname);
                    return false;
                }
                if (!resolve_global(parent.items[idx], imm1)) return false;
                global_refs_.push_back(imm1);
                ++idx;
                break;
            }
            case wasm::Op::i32_const:
            case wasm::Op::i64_const: {
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 缺常量", opname));
                    }
                    return bad(std::format("{} 缺常量", opname));
                }
                if (!mc_.check_literal(parent.items[idx], op)) return false;
                std::uint64_t bits = 0;
                const bool ok = op == wasm::Op::i32_const
                                    ? wast::detail::parse_i32_bits(parent.items[idx].text, bits)
                                    : wast::detail::parse_i64_bits(parent.items[idx].text, bits);
                if (!ok) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 常量非法: {}", opname,
                                                  parent.items[idx].text));
                    }
                    return bad(std::format("{} 常量非法: {}", opname,
                                           parent.items[idx].text));
                }
                imm1 = static_cast<std::uint32_t>(bits);
                imm2 = static_cast<std::uint32_t>(bits >> 32);
                ++idx;
                break;
            }
            case wasm::Op::f32_const:
            case wasm::Op::f64_const: {
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 缺常量", opname));
                    }
                    return bad(std::format("{} 缺常量", opname));
                }
                if (!mc_.check_literal(parent.items[idx], op)) return false;
                const auto v = wast::detail::parse_float_value(
                    parent.items[idx].text,
                    op == wasm::Op::f32_const ? ValueKind::f32 : ValueKind::f64, false);
                if (!v.valid) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 常量非法: {}", opname,
                                                  parent.items[idx].text));
                    }
                    return bad(std::format("{} 常量非法: {}", opname,
                                           parent.items[idx].text));
                }
                imm1 = static_cast<std::uint32_t>(v.bits);
                imm2 = static_cast<std::uint32_t>(v.bits >> 32);
                ++idx;
                break;
            }
            case wasm::Op::select: {
                if (idx < parent.items.size() && parent.items[idx].is_list("result")) {
                    typed_select = true;
                    ++idx;
                }
                break;
            }
            case wasm::Op::memory_size:
            case wasm::Op::memory_grow: {
                if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(parent.items[idx].text, v)) {
                        imm1 = static_cast<std::uint32_t>(v);
                        ++idx;
                    }
                }
                break;
            }
            case wasm::Op::memory_init: {
                mc_.uses_data_indices_ = true;
                // `memory.init dataidx [memidx]`：WAT 里 memidx 通常省略（默认 0）。
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    why_ = "memory.init 缺数据段索引";
                    return false;
                }
                if (!mc_.resolve_data(parent.items[idx], imm1)) {
                    why_ = "memory.init 的数据段索引不支持";
                    return false;
                }
                ++idx;
                if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(parent.items[idx].text, v)) {
                        imm2 = static_cast<std::uint32_t>(v);
                        ++idx;
                    }
                }
                break;
            }
            case wasm::Op::data_drop: {
                mc_.uses_data_indices_ = true;
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    why_ = "data.drop 缺数据段索引";
                    return false;
                }
                if (!mc_.resolve_data(parent.items[idx], imm1)) {
                    why_ = "data.drop 的数据段索引不支持";
                    return false;
                }
                ++idx;
                break;
            }
            default: {
                if (is_memarg_op(op)) {
                    while (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                           parent.items[idx].text.contains('=')) {
                        const auto& a = parent.items[idx].text;
                        if (a.starts_with("offset=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(7), v)) {
                                if (mc_.malformed_mode()) return reject("memarg offset 非法");
                                return bad("memarg offset 非法");
                            }
                            offset = v;
                            got_offset = true;
                        } else if (a.starts_with("align=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(6), v)) {
                                if (mc_.malformed_mode()) return reject("memarg align 非法");
                                return bad("memarg align 非法");
                            }
                            if (v == 0 || (v & (v - 1)) != 0) {
                                // 规范 §6.5.7：对齐必须是 2 的幂，否则是畸形文本。
                                if (mc_.malformed_mode()) {
                                    return reject("memarg align 不是 2 的幂");
                                }
                                return bad("memarg align 不是 2 的幂");
                            }
                            while (align < 64 && (1ull << align) < v) ++align;  // ≥2^63 时 align=63..64，校验期必拒
                            got_align = true;
                        } else {
                            if (mc_.malformed_mode()) {
                                return reject(std::format("未知 memarg {}", a));
                            }
                            return bad(std::format("未知 memarg {}", a));
                        }
                        ++idx;
                    }
                    if (!got_align) align = natural_align(op);
                    if (!got_offset) offset = 0;
                }
                break;
            }
        }

        put_op(out_, op);
        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if:
            case wasm::Op::call:
            case wasm::Op::return_call:
            case wasm::Op::local_get:
            case wasm::Op::local_set:
            case wasm::Op::local_tee:
            case wasm::Op::global_get:
            case wasm::Op::global_set:
                put_u32(out_, imm1);
                break;
            case wasm::Op::br_table: {
                put_u32(out_, static_cast<std::uint32_t>(labels.size() - 1));
                for (std::size_t i = 0; i + 1 < labels.size(); ++i) put_u32(out_, labels[i]);
                put_u32(out_, labels.back());
                break;
            }
            case wasm::Op::call_indirect:
            case wasm::Op::return_call_indirect:
                put_u32(out_, imm1);
                put_u32(out_, imm2);
                break;
            case wasm::Op::i32_const:
                put_s32(out_, static_cast<std::int32_t>(imm1));
                break;
            case wasm::Op::i64_const:
                put_s64(out_, (static_cast<std::uint64_t>(imm2) << 32) | imm1);
                break;
            case wasm::Op::f32_const:
                put_f32(out_, imm1);
                break;
            case wasm::Op::f64_const:
                put_f64(out_, (static_cast<std::uint64_t>(imm2) << 32) | imm1);
                break;
            case wasm::Op::memory_size:
            case wasm::Op::memory_grow:
                put_u32(out_, imm1);
                break;
            case wasm::Op::memory_init:
                put_u32(out_, imm1);  // dataidx
                put_u32(out_, imm2);  // memidx
                break;
            case wasm::Op::data_drop:
                put_u32(out_, imm1);  // dataidx
                break;
            default:
                if (is_memarg_op(op)) {
                    put_u32(out_, align);
                    put_u64(out_, offset);
                }
                break;
        }
        if (typed_select) {
            why_ = "typed select（0x1C）驱动不支持";
            return false;
        }
        return true;
    }

    auto parse_folded(const Node& n) -> bool {
        if (n.kind != Node::Kind::list || n.items.empty() || n.items[0].kind != Node::Kind::atom) {
            why_ = "折叠表达式缺少指令名";
            return false;
        }
        const std::string opname = n.items[0].text;
        if (opname == "block" || opname == "loop") {
            if (!allow_control_) {
                why_ = "初值表达式里不能有 block";
                return false;
            }
            std::size_t i = 1;
            std::string label;
            if (i < n.items.size() && n.items[i].kind == Node::Kind::atom &&
                n.items[i].text.starts_with("$")) {
                label = n.items[i].text.substr(1);
                ++i;
            }
            wasm::ValType result = wasm::ValType::empty;
            if (i < n.items.size() && n.items[i].kind == Node::Kind::list &&
                (n.items[i].is_list("result") || n.items[i].is_list("type") ||
                 n.items[i].is_list("param"))) {
                if (!parse_typeuse(n.items[i], result)) return false;
                ++i;
            }
            put_u8(out_, static_cast<std::uint8_t>(opname == "block" ? wasm::Op::block
                                                                     : wasm::Op::loop));
            emit_blocktype(result);
            labels_.push_back(label);
            std::size_t idx = i;
            if (!parse_seq(n, idx, {})) return false;
            labels_.pop_back();
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::end));
            return true;
        }
        if (opname == "if") {
            if (!allow_control_) {
                why_ = "初值表达式里不能有 if";
                return false;
            }
            std::size_t i = 1;
            std::string label;
            if (i < n.items.size() && n.items[i].kind == Node::Kind::atom &&
                n.items[i].text.starts_with("$")) {
                label = n.items[i].text.substr(1);
                ++i;
            }
            wasm::ValType result = wasm::ValType::empty;
            if (i < n.items.size() && n.items[i].kind == Node::Kind::list &&
                (n.items[i].is_list("result") || n.items[i].is_list("type") ||
                 n.items[i].is_list("param"))) {
                if (!parse_typeuse(n.items[i], result)) return false;
                ++i;
            }
            // 条件操作数：直到 (then ...)
            while (i < n.items.size() &&
                   !(n.items[i].kind == Node::Kind::list && n.items[i].is_list("then"))) {
                if (n.items[i].kind == Node::Kind::list) {
                    if (!parse_folded(n.items[i])) return false;
                } else {
                    if (mc_.malformed_mode()) return reject("if 条件不是折叠表达式");
                    return bad("if 条件不是折叠表达式");
                }
                ++i;
            }
            if (i >= n.items.size()) {
                why_ = "if 缺少 (then ...)";
                return false;
            }
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::if_));
            emit_blocktype(result);
            labels_.push_back(label);
            {
                std::size_t ti = 1;
                if (!parse_seq(n.items[i], ti, {})) return false;
            }
            ++i;
            if (i < n.items.size() && n.items[i].is_list("else")) {
                put_u8(out_, static_cast<std::uint8_t>(wasm::Op::else_));
                std::size_t ei = 1;
                if (!parse_seq(n.items[i], ei, {})) return false;
                ++i;
            }
            labels_.pop_back();
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::end));
            return true;
        }

        const auto opv = wat_op(opname);
        if (!opv) {
            // 同 parse_flat：不认识的指令名分"真提案未实现"（skip）与"废弃/拼错"（畸形）。
            if (mc_.malformed_mode() && !is_unimplemented_instruction(opname)) {
                return reject(std::format("未知指令 {}", opname));
            }
            return bad(std::format("未知/不支持的指令 {}", opname));
        }
        const auto op = *opv;
        if (op == wasm::Op::block || op == wasm::Op::loop || op == wasm::Op::if_ ||
            op == wasm::Op::else_ || op == wasm::Op::end) {
            why_ = std::format("结构指令 {} 形态不支持", opname);
            return false;
        }

        // 立即数与操作数：WAT 折叠形式 = 先发射操作数，再发射指令本身。
        std::size_t i = 1;
        std::uint32_t imm1 = 0;
        std::uint32_t imm2 = 0;
        std::vector<std::uint32_t> labels;
        std::uint32_t align = 0;
        std::uint64_t offset = 0;
        bool got_align = false;
        bool got_offset = false;
        bool typed_select = false;

        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺标签", opname);
                    return false;
                }
                if (!resolve_label(n.items[i], imm1)) return false;
                ++i;
                break;
            }
            case wasm::Op::br_table: {
                while (i < n.items.size() && n.items[i].kind == Node::Kind::atom) {
                    std::uint32_t v = 0;
                    if (!resolve_label(n.items[i], v)) return false;
                    labels.push_back(v);
                    ++i;
                }
                if (labels.empty()) {
                    why_ = "br_table 缺标签";
                    return false;
                }
                break;
            }
            case wasm::Op::call:
            case wasm::Op::return_call: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺函数", opname);
                    return false;
                }
                if (!resolve_func(n.items[i], imm1)) return false;
                calls_.push_back(imm1);
                ++i;
                break;
            }
            case wasm::Op::call_indirect:
            case wasm::Op::return_call_indirect: {
                uses_call_indirect_ = true;
                // 同 parse_flat：return_call_indirect 的 tableidx 在 typeuse 之前。
                if (op == wasm::Op::return_call_indirect && i < n.items.size() &&
                    n.items[i].kind == Node::Kind::atom) {
                    if (!mc_.resolve_table(n.items[i], imm2)) {
                        why_ = "return_call_indirect 的表索引不支持";
                        return false;
                    }
                    ++i;
                }
                if (i < n.items.size() && n.items[i].kind == Node::Kind::list &&
                    (n.items[i].is_list("type") || n.items[i].is_list("param") ||
                     n.items[i].is_list("result"))) {
                    const auto& tu = n.items[i];
                    if (tu.is_list("type")) {
                        if (tu.items.size() < 2 || !mc_.resolve_type(tu.items[1], imm1)) {
                            why_ = std::format("{} 的 type 索引不支持", opname);
                            return false;
                        }
                        if (mc_.types_[imm1].rewritten) {
                            why_ = std::format("{} 使用了被 i32 占位改写的类型", opname);
                            return false;
                        }
                    } else {
                        if (mc_.malformed_mode() && tu.is_list("param") && tu.items.size() >= 2 &&
                            tu.items[1].kind == Node::Kind::atom &&
                            tu.items[1].text.starts_with("$")) {
                            return reject(std::format(
                                "{} 的 typeuse 缩写里不能给参数起名字", opname));
                        }
                        SignatureDecl sig{};
                        if (tu.is_list("param")) mc_.parse_params(tu, sig);
                        if (tu.is_list("result")) mc_.parse_results(tu, sig);
                        if (sig.unsupported) {
                            why_ = std::format("{} 的签名不支持", opname);
                            return false;
                        }
                        imm1 = mc_.add_implicit_type(sig.type, false);
                    }
                    ++i;
                } else {
                    why_ = std::format("{} 缺 type use", opname);
                    return false;
                }
                break;
            }
            case wasm::Op::local_get:
            case wasm::Op::local_set:
            case wasm::Op::local_tee: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺局部索引", opname);
                    return false;
                }
                if (!resolve_local(n.items[i], imm1)) return false;
                ++i;
                break;
            }
            case wasm::Op::global_get:
            case wasm::Op::global_set: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺全局索引", opname);
                    return false;
                }
                if (!resolve_global(n.items[i], imm1)) return false;
                global_refs_.push_back(imm1);
                ++i;
                break;
            }
            case wasm::Op::i32_const:
            case wasm::Op::i64_const: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 缺常量", opname));
                    }
                    return bad(std::format("{} 缺常量", opname));
                }
                if (!mc_.check_literal(n.items[i], op)) return false;
                std::uint64_t bits = 0;
                const bool ok = op == wasm::Op::i32_const
                                    ? wast::detail::parse_i32_bits(n.items[i].text, bits)
                                    : wast::detail::parse_i64_bits(n.items[i].text, bits);
                if (!ok) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 常量非法: {}", opname, n.items[i].text));
                    }
                    return bad(std::format("{} 常量非法: {}", opname, n.items[i].text));
                }
                imm1 = static_cast<std::uint32_t>(bits);
                imm2 = static_cast<std::uint32_t>(bits >> 32);
                ++i;
                break;
            }
            case wasm::Op::f32_const:
            case wasm::Op::f64_const: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 缺常量", opname));
                    }
                    return bad(std::format("{} 缺常量", opname));
                }
                if (!mc_.check_literal(n.items[i], op)) return false;
                const auto v = wast::detail::parse_float_value(
                    n.items[i].text,
                    op == wasm::Op::f32_const ? ValueKind::f32 : ValueKind::f64, false);
                if (!v.valid) {
                    if (mc_.malformed_mode()) {
                        return reject(std::format("{} 常量非法: {}", opname, n.items[i].text));
                    }
                    return bad(std::format("{} 常量非法: {}", opname, n.items[i].text));
                }
                imm1 = static_cast<std::uint32_t>(v.bits);
                imm2 = static_cast<std::uint32_t>(v.bits >> 32);
                ++i;
                break;
            }
            case wasm::Op::select: {
                if (i < n.items.size() && n.items[i].is_list("result")) {
                    typed_select = true;
                    ++i;
                }
                break;
            }
            case wasm::Op::memory_size:
            case wasm::Op::memory_grow:
                break;
            case wasm::Op::memory_init: {
                mc_.uses_data_indices_ = true;
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = "memory.init 缺数据段索引";
                    return false;
                }
                if (!mc_.resolve_data(n.items[i], imm1)) {
                    why_ = "memory.init 的数据段索引不支持";
                    return false;
                }
                ++i;
                if (i < n.items.size() && n.items[i].kind == Node::Kind::atom) {
                    std::uint64_t v = 0;
                    if (wast::detail::parse_u64(n.items[i].text, v)) {
                        imm2 = static_cast<std::uint32_t>(v);
                        ++i;
                    }
                }
                break;
            }
            case wasm::Op::data_drop: {
                mc_.uses_data_indices_ = true;
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = "data.drop 缺数据段索引";
                    return false;
                }
                if (!mc_.resolve_data(n.items[i], imm1)) {
                    why_ = "data.drop 的数据段索引不支持";
                    return false;
                }
                ++i;
                break;
            }
            default:
                if (is_memarg_op(op)) {
                    while (i < n.items.size() && n.items[i].kind == Node::Kind::atom &&
                           n.items[i].text.contains('=')) {
                        const auto& a = n.items[i].text;
                        if (a.starts_with("offset=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(7), v)) {
                                if (mc_.malformed_mode()) return reject("memarg offset 非法");
                                return bad("memarg offset 非法");
                            }
                            offset = v;
                            got_offset = true;
                        } else if (a.starts_with("align=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(6), v)) {
                                if (mc_.malformed_mode()) return reject("memarg align 非法");
                                return bad("memarg align 非法");
                            }
                            if (v == 0 || (v & (v - 1)) != 0) {
                                // 规范 §6.5.7：对齐必须是 2 的幂，否则是畸形文本。
                                if (mc_.malformed_mode()) {
                                    return reject("memarg align 不是 2 的幂");
                                }
                                return bad("memarg align 不是 2 的幂");
                            }
                            while (align < 64 && (1ull << align) < v) ++align;  // ≥2^63 时 align=63..64，校验期必拒
                            got_align = true;
                        } else {
                            if (mc_.malformed_mode()) {
                                return reject(std::format("未知 memarg {}", a));
                            }
                            return bad(std::format("未知 memarg {}", a));
                        }
                        ++i;
                    }
                    if (!got_align) align = natural_align(op);
                    if (!got_offset) offset = 0;
                }
                break;
        }

        // 其余子节点是操作数（WAT 折叠语义）。
        for (; i < n.items.size(); ++i) {
            if (n.items[i].kind == Node::Kind::list) {
                if (!parse_folded(n.items[i])) return false;
            } else if (n.items[i].kind == Node::Kind::atom) {
                std::size_t j = i;
                if (!parse_flat(n, j)) return false;
                i = j - 1;
            } else {
                why_ = "操作数不是指令";
                return false;
            }
        }

        put_op(out_, op);
        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if:
            case wasm::Op::call:
            case wasm::Op::return_call:
            case wasm::Op::local_get:
            case wasm::Op::local_set:
            case wasm::Op::local_tee:
            case wasm::Op::global_get:
            case wasm::Op::global_set:
                put_u32(out_, imm1);
                break;
            case wasm::Op::br_table: {
                put_u32(out_, static_cast<std::uint32_t>(labels.size() - 1));
                for (std::size_t k = 0; k + 1 < labels.size(); ++k) put_u32(out_, labels[k]);
                put_u32(out_, labels.back());
                break;
            }
            case wasm::Op::call_indirect:
            case wasm::Op::return_call_indirect:
                put_u32(out_, imm1);
                put_u32(out_, imm2);
                break;
            case wasm::Op::i32_const:
                put_s32(out_, static_cast<std::int32_t>(imm1));
                break;
            case wasm::Op::i64_const:
                put_s64(out_, (static_cast<std::uint64_t>(imm2) << 32) | imm1);
                break;
            case wasm::Op::f32_const:
                put_f32(out_, imm1);
                break;
            case wasm::Op::f64_const:
                put_f64(out_, (static_cast<std::uint64_t>(imm2) << 32) | imm1);
                break;
            case wasm::Op::memory_size:
            case wasm::Op::memory_grow:
                put_u32(out_, imm1);
                break;
            case wasm::Op::memory_init:
                put_u32(out_, imm1);  // dataidx
                put_u32(out_, imm2);  // memidx
                break;
            case wasm::Op::data_drop:
                put_u32(out_, imm1);  // dataidx
                break;
            default:
                if (is_memarg_op(op)) {
                    put_u32(out_, align);
                    put_u64(out_, offset);
                }
                break;
        }
        if (typed_select) {
            why_ = "typed select（0x1C）驱动不支持";
            return false;
        }
        return true;
    }

    ModuleCompiler& mc_;
    FuncDef& fn_;
    bool allow_control_{true};
    Bytes out_{};
    std::vector<std::string> labels_{};
    std::vector<std::uint32_t> calls_{};
    std::vector<std::uint32_t> global_refs_{};
    bool uses_call_indirect_{false};
    std::string why_{};
};

auto ModuleCompiler::compile_bodies() -> void {
    for (auto& fn : funcs_) {
        if (fn.is_import) continue;
        if (!fn.supported) {
            fn.compiled = true;
            continue;
        }
        BodyCompiler bc{*this, fn, true};
        if (!bc.run()) {
            fn.supported = false;
            fn.why = bc.why();
            fn.why_malformed = bc.why_malformed();
        }
        fn.compiled = true;
    }
}

auto ModuleCompiler::propagate() -> void {
    bool changed = true;
    while (changed) {
        changed = false;
        for (auto& fn : funcs_) {
            if (!fn.supported || fn.is_import) continue;
            for (auto target : fn.calls) {
                if (target >= funcs_.size() || !funcs_[target].supported) {
                    fn.supported = false;
                    fn.why = "调用了驱动不支持的函数";
                    changed = true;
                    break;
                }
            }
            if (!fn.supported) continue;
            for (auto g : fn.global_refs) {
                if (g >= globals_.size() || globals_[g].rewritten) {
                    fn.supported = false;
                    fn.why = "引用了驱动不支持的全局";
                    changed = true;
                    break;
                }
            }
            if (!fn.supported) continue;
            if (fn.uses_call_indirect) {
                for (const auto& e : elems_) {
                    for (auto f : e.funcs) {
                        if (f >= funcs_.size() || !funcs_[f].supported) {
                            fn.supported = false;
                            fn.why = "call_indirect 的 elem 含不支持函数";
                            changed = true;
                            break;
                        }
                    }
                    if (!fn.supported) break;
                }
            }
        }
    }
    if (strict_ || malformed_) {
        for (const auto& fn : funcs_) {
            if (!fn.supported) {
                // malformed 模式：函数体的失败原因本身也分"畸形"和"能力缺口"。
                if (malformed_ && fn.why_malformed) {
                    reject(std::format("函数 {} 使用畸形语法: {}", fn.name, fn.why));
                } else {
                    fail(std::format("函数 {} 使用驱动不支持的语法: {}", fn.name, fn.why));
                }
                return;
            }
        }
        return;
    }
    for (auto& fn : funcs_) {
        if (fn.is_import) continue;
        if (!fn.supported) {
            fn.locals.clear();
            fn.body = {std::byte{0x0B}};  // placeholder；下面替换成 unreachable+end
            fn.body = {std::byte{0x00}, std::byte{0x0B}};
            fn.compiled = true;
        } else if (!fn.compiled) {
            fn.body = {std::byte{0x0B}};
        }
    }
}

auto ModuleCompiler::encode_local_runs(Bytes& out,
                                       const std::vector<wasm::ValType>& locals) -> void {
    std::vector<std::pair<std::uint32_t, wasm::ValType>> runs;
    for (auto t : locals) {
        if (!runs.empty() && runs.back().second == t) ++runs.back().first;
        else runs.emplace_back(1, t);
    }
    put_u32(out, static_cast<std::uint32_t>(runs.size()));
    for (const auto& [n, t] : runs) {
        put_u32(out, n);
        put_u8(out, static_cast<std::uint8_t>(t));
    }
}

auto ModuleCompiler::encode() -> void {
    Bytes out;
    const std::uint8_t magic[8] = {0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00};
    for (auto b : magic) put_u8(out, b);

    if (!types_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(types_.size()));
        for (const auto& t : types_) {
            put_u8(body, 0x60);
            put_u32(body, static_cast<std::uint32_t>(t.type.params.size()));
            for (auto v : t.type.params) put_u8(body, static_cast<std::uint8_t>(v));
            put_u32(body, static_cast<std::uint32_t>(t.type.results.size()));
            for (auto v : t.type.results) put_u8(body, static_cast<std::uint8_t>(v));
        }
        put_section(out, 1, body);
    }
    // import 段：本工具把 spectest 导入合成为本地定义，因此不产生 import 段。
    if (!funcs_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(funcs_.size()));
        for (const auto& f : funcs_) put_u32(body, f.type_index);
        put_section(out, 3, body);
    }
    if (!tables_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(tables_.size()));
        for (const auto& t : tables_) {
            put_u8(body, static_cast<std::uint8_t>(wasm::ValType::funcref));
            put_u8(body, t.has_max ? 0x01 : 0x00);
            put_u32(body, t.min);
            if (t.has_max) put_u32(body, t.max);
        }
        put_section(out, 4, body);
    }
    if (has_memory_) {
        Bytes body;
        put_u32(body, 1);
        put_u8(body, mem_has_max_ ? 0x01 : 0x00);
        put_u32(body, mem_min_);
        if (mem_has_max_) put_u32(body, mem_max_);
        put_section(out, 5, body);
    }
    if (!globals_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(globals_.size()));
        for (const auto& g : globals_) {
            put_u8(body, static_cast<std::uint8_t>(g.type));
            put_u8(body, g.mut ? 0x01 : 0x00);
            if (g.has_raw_init) {
                body.insert(body.end(), g.raw_init.begin(), g.raw_init.end());
                put_u8(body, 0x0B);
            } else {
                emit_const_init(body, g.type, g.init);
            }
        }
        put_section(out, 6, body);
    }
    if (!exports_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(exports_.size()));
        for (const auto& e : exports_) {
            put_name(body, e.name);
            put_u8(body, static_cast<std::uint8_t>(e.kind));
            put_u32(body, e.index);
        }
        put_section(out, 7, body);
    }
    if (!elems_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(elems_.size()));
        for (const auto& e : elems_) {
            if (e.passive || e.declarative) {
                // flags=1（passive）/ flags=3（declarative）：elemkind + vec(funcidx)
                put_u32(body, e.declarative ? 3 : 1);
                put_u8(body, 0x00);  // elemkind = funcref
            } else {
                if (e.table == 0) {
                    put_u32(body, 0);
                } else {
                    put_u32(body, 2);
                    put_u32(body, e.table);
                }
                if (e.has_raw_offset) {
                    body.insert(body.end(), e.raw_offset.begin(), e.raw_offset.end());
                } else {
                    put_u8(body, static_cast<std::uint8_t>(wasm::Op::i32_const));
                    put_s32(body, static_cast<std::int32_t>(e.offset));
                }
                put_u8(body, 0x0B);
                if (e.table != 0) put_u8(body, 0x00);  // elemkind = funcref
            }
            put_u32(body, static_cast<std::uint32_t>(e.funcs.size()));
            for (auto f : e.funcs) put_u32(body, f);
        }
        put_section(out, 9, body);
    }
    if (!funcs_.empty()) {
        Bytes body;
        // 规范：只要函数体里出现 `memory.init` / `data.drop`，模块就**必须**有 data count
        // 段（id 12，插在 code 段之前），否则是畸形模块（binary.wast:302/325）。
        // 以前驱动从不发这一段，自编码出来的模块会被自己的解码器按"缺少 data count"拒绝。
        if (uses_data_indices_) {
            Bytes dc;
            put_u32(dc, static_cast<std::uint32_t>(data_.size()));
            put_section(out, 12, dc);
        }
        put_u32(body, static_cast<std::uint32_t>(funcs_.size()));
        for (const auto& f : funcs_) {
            Bytes fb;
            encode_local_runs(fb, f.locals);
            fb.insert(fb.end(), f.body.begin(), f.body.end());
            put_u32(body, static_cast<std::uint32_t>(fb.size()));
            body.insert(body.end(), fb.begin(), fb.end());
        }
        put_section(out, 10, body);
    }
    if (!data_.empty()) {
        Bytes body;
        put_u32(body, static_cast<std::uint32_t>(data_.size()));
        for (const auto& d : data_) {
            if (d.passive) {
                put_u32(body, 1);  // flags=1：passive，实例化时不写内存
            } else {
                put_u32(body, d.memory == 0 ? 0 : 2);
                if (d.memory != 0) put_u32(body, d.memory);
                if (d.has_raw_offset) {
                    body.insert(body.end(), d.raw_offset.begin(), d.raw_offset.end());
                } else {
                    put_u8(body, static_cast<std::uint8_t>(wasm::Op::i32_const));
                    put_s32(body, static_cast<std::int32_t>(d.offset));
                }
                put_u8(body, 0x0B);
            }
            put_u32(body, static_cast<std::uint32_t>(d.bytes.size()));
            body.insert(body.end(), d.bytes.begin(), d.bytes.end());
        }
        put_section(out, 11, body);
    }
    out_ = std::move(out);
}

auto ModuleCompiler::compile() -> bool {
    if (has_prebuilt_) {
        out_ = std::move(prebuilt_);
        return true;
    }
    // malformed 模式：先做与编码无关的纯文本检查（空标识符/import 顺序/重复名）。
    if (malformed_ && !precheck_module()) return false;
    scan_linking_deps();
    if (mod_.kind != Node::Kind::list || !mod_.is_list("module")) {
        fail("不是 (module ...)");
        return false;
    }
    // `(module binary "...")`：字节串原样就是模块，不能再走文本→二进制的重编码
    // （assert_invalid 里的二进制边界用例只在字节层表达得出来，例如 align=2^31）。
    if (mod_.items.size() >= 2 && mod_.items[1].kind == Node::Kind::atom &&
        mod_.items[1].text == "binary") {
        Bytes raw;
        for (std::size_t i = 2; i < mod_.items.size(); ++i) {
            const auto& it = mod_.items[i];
            if (it.kind != Node::Kind::str) {
                fail("(module binary ...) 里出现非字符串");
                return false;
            }
            for (char ch : it.text) {
                raw.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(ch)));
            }
        }
        out_ = std::move(raw);
        return true;
    }
    parse_types();
    if (failed()) return false;
    parse_imports();
    if (failed()) return false;
    parse_func_headers();
    if (failed()) return false;
    parse_globals();
    if (failed()) return false;
    parse_memories_tables();
    if (failed()) return false;
    parse_elems_data();
    if (failed()) return false;
    parse_exports();
    if (failed()) return false;
    compile_bodies();
    propagate();
    if (failed()) return false;
    encode();
    return true;
}

// ————————————————————————————————————————————————————————————————
// 运行与计数
// ————————————————————————————————————————————————————————————————

struct Counts {
    std::size_t pass{0};
    std::size_t fail{0};
    std::size_t skip{0};
    /// `assert_malformed` 的判定分类（通过 / 失败 / 仍跳过），与上面的总账分开记。
    std::size_t malformed_pass{0};
    std::size_t malformed_fail{0};
    std::size_t malformed_skip{0};
    std::map<std::string, std::size_t> malformed_reasons{};
    std::map<std::string, std::size_t> fail_reasons{};
    std::map<std::string, std::size_t> skip_reasons{};

    auto add_pass() -> void { ++pass; }
    auto add_fail(std::string_view why) -> void {
        ++fail;
        ++fail_reasons[std::string{why}];
    }
    auto add_skip(std::string_view why) -> void {
        ++skip;
        ++skip_reasons[std::string{why}];
    }
};

struct ModuleState {
    std::string name{};
    std::string file{};
    bool compiled{false};
    bool usable{false};
    bool load_failed{false};
    std::string why{};
    Bytes bytes{};
    std::unordered_map<std::string, std::uint32_t> exports{};
    std::vector<bool> func_supported{};
    std::uint32_t memory_pages{0};
    // 注意：这里存 Result<Vm> 而不是直接存 Vm，并用 make_unique 从 prvalue 直接构造，
    // 避免在非模块 TU 里 odr-use Vm 的移动构造（MSVC 会在导入方重复发射默认化的
    // Vm::Vm(Vm&&)，与 cupel_interp 里的定义撞车）。
    std::unique_ptr<Result<interp::Vm>> vm{};
    /// 这个模块 import 了哪些模块的 table/memory/global（编译失败时也要保留）。
    std::vector<std::string> import_deps{};
    /// 状态可能被"后来那些 import 了这个模块的 table/memory/global 的模块"改写。
    /// 本驱动不实现链接，那个模块根本编译不过；此后对该模块的断言就不再可信，
    /// 只能按 multi-module-linking skip（linking.wast 的 table/memory/global 共享用例）。
    bool tainted{false};
};

auto is_canonical_nan(std::uint64_t bits, bool is32) -> bool {
    if (is32) {
        const auto u = static_cast<std::uint32_t>(bits);
        return (u & 0x7F80'0000u) == 0x7F80'0000u && (u & 0x007F'FFFFu) == 0x0040'0000u;
    }
    return (bits & 0x7FF0'0000'0000'0000ull) == 0x7FF0'0000'0000'0000ull &&
           (bits & 0x000F'FFFF'FFFF'FFFFull) == 0x0008'0000'0000'0000ull;
}

auto is_arithmetic_nan(std::uint64_t bits, bool is32) -> bool {
    if (is32) {
        const auto u = static_cast<std::uint32_t>(bits);
        return (u & 0x7F80'0000u) == 0x7F80'0000u && (u & 0x0040'0000u) != 0;
    }
    return (bits & 0x7FF0'0000'0000'0000ull) == 0x7FF0'0000'0000'0000ull &&
           (bits & 0x0008'0000'0000'0000ull) != 0;
}

class Runner {
public:
    explicit Runner(std::string dir, std::size_t max_failures)
        : dir_(std::move(dir)), max_failures_(max_failures) {}

    auto run_file(const std::string& name) -> Counts;
    auto print_summary() const -> void;
    /// 汇总三元组（与 `print_summary` 同一来源：按文件累加）。
    [[nodiscard]] auto totals() const -> Counts {
        Counts t{};
        for (const auto& [name, c] : per_file_) {
            t.pass += c.pass;
            t.fail += c.fail;
            t.skip += c.skip;
        }
        return t;
    }

private:
    auto load_module_text(const std::string& path, ModuleState& st, const Node& mod,
                          bool strict) -> void;
    auto ensure_vm(ModuleState& st) -> bool;
    auto check_return(ModuleState& st, const wast::Case& c, Counts& counts) -> void;
    auto check_trap(ModuleState& st, const wast::Case& c, Counts& counts, bool exhaustion)
        -> void;
    auto check_invalid(const wast::Case& c, Counts& counts) -> void;
    /// `assert_malformed`：binary 载体送 decode，quote 载体按文本格式子集编译再 decode。
    auto check_malformed(const wast::Case& c, Counts& counts) -> void;
    auto check_module_trap(const wast::Case& c, Counts& counts) -> void;
    auto consider_import_taint(const std::vector<std::string>& deps) -> void;
    auto run_script_action(const wast::Case& c) -> void;
    auto fail_line(const std::string& path, const wast::Case& c, std::string_view detail,
                   Counts& counts) -> void;
    auto skip_line(const std::string& path, const wast::Case& c, std::string_view reason,
                   Counts& counts) -> void;
    auto module_for(const std::string& module_name, ModuleState*& out) -> bool;

    std::string dir_{};
    std::size_t max_failures_{50};
    std::size_t printed_failures_{0};
    std::map<std::string, Counts> per_file_{};
    ModuleState* current_{nullptr};
    std::map<std::string, ModuleState*> named_{};
    std::vector<std::unique_ptr<ModuleState>> all_{};
};

auto Runner::fail_line(const std::string& path, const wast::Case& c, std::string_view detail,
                       Counts& counts) -> void {
    counts.add_fail(detail);
    if (printed_failures_ < max_failures_) {
        std::string raw = c.raw;
        for (char& ch : raw) {
            if (ch == '\n' || ch == '\r' || ch == '\t') ch = ' ';
        }
        if (raw.size() > 300) raw = raw.substr(0, 300) + "...";
        std::println("  FAIL {}:{}  {}", path, c.line, raw);
        if (!detail.empty()) std::println("       原因: {}", detail);
        ++printed_failures_;
    } else if (printed_failures_ == max_failures_) {
        std::println("  ... 后续失败不再逐条打印（--max-failures）");
        ++printed_failures_;
    }
}

auto Runner::skip_line(const std::string& path, const wast::Case& c, std::string_view reason,
                       Counts& counts) -> void {
    (void)path;
    (void)c;
    counts.add_skip(reason);
}

auto Runner::module_for(const std::string& module_name, ModuleState*& out) -> bool {
    if (module_name.empty()) {
        out = current_;
        return out != nullptr;
    }
    const auto it = named_.find(module_name);
    if (it == named_.end()) return false;
    out = it->second;
    return true;
}

auto Runner::load_module_text(const std::string& path, ModuleState& st, const Node& mod,
                              bool strict) -> void {
    Node storage{};
    const auto prepared = prepare_module(mod, storage);
    if (!prepared.error.empty()) {
        st.compiled = false;
        st.usable = false;
        st.why = prepared.error;
        return;
    }
    ModuleCompiler mc{*prepared.node, path, strict};
    if (prepared.prebuilt) mc.use_prebuilt(prepared.raw);
    if (!mc.compile()) {
        st.compiled = false;
        st.usable = false;
        st.why = mc.error();
        st.import_deps = mc.mutating_import_deps();
        return;
    }
    st.compiled = true;
    st.usable = !strict;
    st.bytes = mc.bytes();
    st.exports = mc.export_funcs();
    st.memory_pages = mc.memory_min_pages();
    st.func_supported.clear();
    for (const auto& f : mc.funcs()) st.func_supported.push_back(f.supported);
    if (prepared.prebuilt) {
        // 二进制模块没有文本来源：导出表 / 函数索引只能从解码结果里取。
        // 解不出来就如实标成不可用（后续断言计 skip），不要让空导出表冒充"函数不存在"。
        auto decoded = wasm::decode(st.bytes);
        if (!decoded) {
            st.compiled = false;
            st.usable = false;
            st.why = std::format("decode 失败 {}: {}", to_code_string(decoded.error().code),
                                 decoded.error().message);
            return;
        }
        if (auto v = wasm::validate(*decoded)) {
            st.compiled = false;
            st.usable = false;
            st.why = std::format("validate 失败 {}: {}", to_code_string(v->code), v->message);
            return;
        }
        st.exports.clear();
        for (const auto& e : decoded->exports) {
            if (e.kind == wasm::ExternKind::func) st.exports[e.name] = e.index;
        }
        st.memory_pages = decoded->memory_min_pages;
        st.func_supported.assign(decoded->imports.size() + decoded->funcs.size(), true);
    }
}

auto Runner::ensure_vm(ModuleState& st) -> bool {
    if (st.vm) return true;
    if (!st.compiled || !st.usable) return false;
    if (st.memory_pages > 4096) {
        st.load_failed = true;
        st.why = std::format("驱动资源上限：初始内存 {} 页过大", st.memory_pages);
        return false;
    }
    auto decoded = wasm::decode(st.bytes);
    if (!decoded) {
        st.load_failed = true;
        st.why = std::format("decode 失败 {}: {}", to_code_string(decoded.error().code),
                             decoded.error().message);
        return false;
    }
    if (auto v = wasm::validate(*decoded)) {
        st.load_failed = true;
        st.why = std::format("validate 失败 {}: {}", to_code_string(v->code), v->message);
        return false;
    }
    // make_unique<Result<Vm>>(prvalue) 走 guaranteed copy elision，不在此 TU 发射 Vm 的移动构造。
    st.vm = std::make_unique<Result<interp::Vm>>(interp::Vm::load_module(std::move(*decoded)));
    if (!*st.vm) {
        st.load_failed = true;
        st.why = std::format("instantiate 失败 {}: {}",
                             to_code_string((*st.vm).error().code), (*st.vm).error().message);
        return false;
    }
    return true;
}

auto Runner::check_return(ModuleState& st, const wast::Case& c, Counts& counts) -> void {
    const auto& path = st.file;
    if (c.expected.size() > 1) {
        skip_line(path, c, "multi-value-result", counts);
        return;
    }
    const auto eit = st.exports.find(c.action.name);
    if (eit == st.exports.end()) {
        fail_line(path, c, "导出函数不存在", counts);
        return;
    }
    if (eit->second >= st.func_supported.size() || !st.func_supported[eit->second]) {
        skip_line(path, c, "driver-unsupported-func", counts);
        return;
    }
    if (st.memory_pages > 4096) {
        skip_line(path, c, "resource-limit: memory > 4096 pages", counts);
        return;
    }
    if (!ensure_vm(st)) {
        fail_line(path, c, "module-load: " + st.why, counts);
        return;
    }
    std::vector<std::uint64_t> args;
    args.reserve(c.action.args.size());
    for (const auto& a : c.action.args) args.push_back(a.bits);
    auto r = (*st.vm)->invoke(eit->second, args);
    if (!r) {
        fail_line(path, c,
                  std::format("unexpected-trap {}: {}", to_code_string(r.error().code),
                              r.error().message),
                  counts);
        return;
    }
    const auto& ft = (*st.vm)->module().func_type(eit->second);
    if (c.expected.empty()) {
        if (ft.results.empty()) { counts.add_pass(); return; }
        fail_line(path, c, "函数有返回值但断言没有期望值", counts);
        return;
    }
    const auto& exp = c.expected[0];
    if (ft.results.size() != 1) {
        if (ft.results.size() > 1) {
            skip_line(path, c, "multi-value-result", counts);
            return;
        }
        fail_line(path, c, "函数无返回值但断言期望有值", counts);
        return;
    }
    const auto rt = ft.results[0];
    const auto actual = *r;
    bool ok = false;
    switch (rt) {
        case wasm::ValType::i32:
            ok = exp.kind == ValueKind::i32 &&
                 static_cast<std::uint32_t>(actual) == static_cast<std::uint32_t>(exp.bits);
            break;
        case wasm::ValType::i64:
            ok = exp.kind == ValueKind::i64 && actual == exp.bits;
            break;
        case wasm::ValType::f32: {
            const auto a = static_cast<std::uint32_t>(actual);
            const auto e = static_cast<std::uint32_t>(exp.bits);
            if (exp.kind == ValueKind::nan_canonical) ok = is_canonical_nan(a, true);
            else if (exp.kind == ValueKind::nan_arithmetic) ok = is_arithmetic_nan(a, true);
            else ok = exp.kind == ValueKind::f32 && a == e;
            break;
        }
        case wasm::ValType::f64: {
            const auto a = actual;
            if (exp.kind == ValueKind::nan_canonical) ok = is_canonical_nan(a, false);
            else if (exp.kind == ValueKind::nan_arithmetic) ok = is_arithmetic_nan(a, false);
            else ok = exp.kind == ValueKind::f64 && a == exp.bits;
            break;
        }
        default:
            fail_line(path, c, "结果类型不是 i32/i64/f32/f64", counts);
            return;
    }
    if (ok) counts.add_pass();
    else {
        std::string detail = std::format("期望 {} 位模式 {:#x}，实际 {:#x}",
                                         wast::case_kind_name(c.kind), exp.bits, actual);
        if (exp.kind == ValueKind::f32) detail = std::format("期望 f32 {:#x}，实际 {:#x}",
                                                             static_cast<std::uint32_t>(exp.bits),
                                                             static_cast<std::uint32_t>(actual));
        fail_line(path, c, detail, counts);
    }
}

/// 规范测试的英文 trap 措辞 ? 驱动器错误码/中文消息。
/// 返回 nullopt = 本驱动没建立对应关系，调用方只能计 skip（不能硬判 pass/fail）。
[[nodiscard]] auto match_trap(std::string_view want, const Diagnostic& d) -> std::optional<bool> {
    const std::string& msg = d.message;
    if (want == "integer divide by zero") return d.code == ErrCode::rt_div_by_zero;
    if (want == "integer overflow") return d.code == ErrCode::rt_trap && msg.contains("溢出");
    if (want == "out of bounds memory access") {
        // 数据段越界是"内存"；元素段越界是"表"（两者都用 rt_oob 表达）。
        return d.code == ErrCode::rt_oob && !msg.contains("表");
    }
    if (want == "out of bounds table access") {
        return d.code == ErrCode::rt_oob && msg.contains("表");
    }
    if (want == "unreachable") return d.code == ErrCode::rt_trap && msg.contains("unreachable");
    if (want == "undefined element") {
        return d.code == ErrCode::rt_trap && msg.contains("表槽") && msg.contains("越界");
    }
    if (want == "uninitialized element") {
        return d.code == ErrCode::rt_trap && msg.contains("未初始化");
    }
    if (want == "indirect call type mismatch") {
        return d.code == ErrCode::rt_trap && msg.contains("类型不匹配");
    }
    if (want == "call stack exhausted") return d.code == ErrCode::rt_stack_overflow;
    // 数值转换的两类 trap 文案（规范原文）：NaN 是"invalid conversion to integer"，
    // 超范围是"integer overflow"——我们内部消息是中文，所以按内部措辞匹配。
    if (want == "invalid conversion to integer") {
        return d.code == ErrCode::rt_trap &&
               (msg.contains("invalid conversion to integer") || msg.contains("NaN"));
    }
    return std::nullopt;
}

auto Runner::check_trap(ModuleState& st, const wast::Case& c, Counts& counts, bool exhaustion)
    -> void {
    const auto& path = st.file;
    const auto eit = st.exports.find(c.action.name);
    if (eit == st.exports.end()) {
        fail_line(path, c, "导出函数不存在", counts);
        return;
    }
    if (eit->second >= st.func_supported.size() || !st.func_supported[eit->second]) {
        skip_line(path, c, "driver-unsupported-func", counts);
        return;
    }
    if (st.memory_pages > 4096) {
        skip_line(path, c, "resource-limit: memory > 4096 pages", counts);
        return;
    }
    if (!ensure_vm(st)) {
        fail_line(path, c, "module-load: " + st.why, counts);
        return;
    }
    std::vector<std::uint64_t> args;
    for (const auto& a : c.action.args) args.push_back(a.bits);
    auto r = (*st.vm)->invoke(eit->second, args);
    if (r) {
        fail_line(path, c, "期望 trap，但调用成功返回", counts);
        return;
    }
    const auto& d = r.error();
    const std::string& want = c.expect_msg;
    const auto mapped = match_trap(want, d);
    if (!mapped.has_value()) {
        skip_line(path, c, "unmapped-trap-message", counts);
        return;
    }
    const bool ok = *mapped;
    const std::string& msg = d.message;
    (void)exhaustion;
    if (ok) counts.add_pass();
    else {
        std::string detail = "trap 不匹配：期望 \"" + want + "\"，实际 " +
                             std::string{to_code_string(d.code)} + ": " + msg;
        fail_line(path, c, detail, counts);
    }
}

auto Runner::check_invalid(const wast::Case& c, Counts& counts) -> void {
    Node storage{};
    const auto prepared = prepare_module(c.module, storage);
    if (!prepared.error.empty()) {
        skip_line(c.path, c, "driver-unsupported: " + prepared.error, counts);
        return;
    }
    ModuleCompiler mc{*prepared.node, c.path, true};
    if (prepared.prebuilt) mc.use_prebuilt(prepared.raw);
    if (!mc.compile()) {
        skip_line(c.path, c, "driver-unsupported: " + mc.error(), counts);
        return;
    }
    auto decoded = wasm::decode(mc.bytes());
    if (!decoded) {
        fail_line(c.path, c,
                  std::format("decode-rejected-invalid: {}: {}",
                              to_code_string(decoded.error().code), decoded.error().message),
                  counts);
        return;
    }
    if (auto v = wasm::validate(*decoded)) {
        counts.add_pass();
        return;
    }
    fail_line(c.path, c, "accepted-invalid: validator 接受了应被拒绝的模块", counts);
}

/// `(assert_malformed (module binary "...") "msg")` / `(module quote "...")`：
/// 期望**解析/解码**阶段失败（§4.4.1 的 malformed，区别于 assert_invalid 的校验失败）。
///
/// 判定口径（诚实边界）：
///   · binary：字节串直接送 `wasm::decode`。
///       解不出来 = pass（我们的解码器确实拒绝了畸形字节）；
///       解出来   = **fail**——那是解码器缺陷（接受了规范判畸形的字节），不许塞回 skip。
///   · quote ：文本先过词法/s-expression 外壳 → 用"文本格式子集"编译器重编码 → 再 decode。
///       任一步拒绝 = pass；用到驱动**没实现**的语法 = skip（能力缺口，不算畸形）；
///       一路都被接受 = fail（我们的 WAT 解析太宽松，同样要暴露出来）。
///     区分"没实现"和"真畸形"靠 ModuleCompiler 的 reject()/fail() 两套通道：
///     reject() 只由**已实现的文本规则**调用（字面量词法/范围、typeuse 顺序与一致性、
///     重复/空标识符、import 顺序、align、标签匹配、未知指令名…），fail() 表示能力缺口。
auto Runner::check_malformed(const wast::Case& c, Counts& counts) -> void {
    using wast::MalformedVerdict;
    // 判定结论统一在这里落地：既进总账（pass/fail/skip），也进 `assert_malformed`
    // 的专属分类——报告要能回答"1370 条里判了多少、还剩多少、为什么"。
    const auto finish = [&](MalformedVerdict v, std::string reason) {
        switch (v) {
            case MalformedVerdict::pass:
                ++counts.malformed_pass;
                counts.add_pass();
                break;
            case MalformedVerdict::fail:
                ++counts.malformed_fail;
                ++counts.malformed_reasons["fail: " + reason];
                fail_line(c.path, c, reason, counts);
                break;
            case MalformedVerdict::skip:
                ++counts.malformed_skip;
                ++counts.malformed_reasons["skip: " + reason];
                skip_line(c.path, c, reason, counts);
                break;
            case MalformedVerdict::needs_compile:
                break;  // 只由文本层前置返回，不会作为最终结论
        }
    };
    const auto& mod = c.module;
    const auto tag = [&](std::string_view s) {
        return mod.items.size() >= 2 && mod.items[1].kind == Node::Kind::atom &&
               mod.items[1].text == s;
    };
    const bool is_binary = tag("binary");
    const bool is_quote = tag("quote");
    if (!is_binary && !is_quote) {
        finish(MalformedVerdict::skip, "malformed: 载体既不是 binary 也不是 quote");
        return;
    }
    if (is_binary) {
        Bytes raw;
        for (std::size_t i = 2; i < mod.items.size(); ++i) {
            const auto& it = mod.items[i];
            if (it.kind != Node::Kind::str) {
                finish(MalformedVerdict::skip, "malformed-binary: 载荷不是字符串");
                return;
            }
            // Lexer::read_string 已经把 `\xx` 解成原始字节，这里只做 char→byte。
            for (char ch : it.text) {
                raw.push_back(static_cast<std::byte>(static_cast<unsigned char>(ch)));
            }
        }
        // 判定策略在模块 `cupel.wast.malformed`（单测直接吃同一份实现）。
        const auto j = wast::judge_malformed_binary(raw);
        finish(j.verdict, j.verdict == MalformedVerdict::fail
                               ? "accepted-malformed-binary: " + j.reason
                               : j.reason);
        return;
    }

    std::string text;
    for (std::size_t i = 2; i < mod.items.size(); ++i) {
        if (mod.items[i].kind != Node::Kind::str) continue;
        if (!text.empty()) text.push_back('\n');
        text += mod.items[i].text;
    }
    // 1) 文本层前置：词法/s-expression 外壳（pass）与注解提案（skip），见模块注释。
    auto pre = wast::precheck_malformed_quote(text);
    if (pre.verdict == MalformedVerdict::pass || pre.verdict == MalformedVerdict::skip) {
        finish(pre.verdict, pre.reason);
        return;
    }
    auto& forms = pre.forms;
    // 3) 按文本格式子集编译（malformed 模式：启用额外语法检查 + reject/fail 分流）。
    //    引号里的文本既可能是"模块字段列表"（`(func ...)`），也可能整段就是
    //    `(module ...)`（align.wast 的用法）；整段是 module 时直接用它，不能再包一层，
    //    否则内层 module 被当成未知字段静默丢弃，整条用例会误判成"被接受"。
    Node storage{};
    if (forms.size() == 1 && forms[0].is_list("module")) {
        storage = std::move(forms[0]);
    } else {
        storage.kind = Node::Kind::list;
        Node head{};
        head.kind = Node::Kind::atom;
        head.text = "module";
        storage.items.push_back(std::move(head));
        for (auto& fm : forms) storage.items.push_back(std::move(fm));
    }
    ModuleCompiler mc{storage, c.path, /*strict=*/true, /*malformed_mode=*/true};
    if (!mc.compile()) {
        if (mc.rejected()) {
            finish(MalformedVerdict::pass, "驱动按已实现的文本规则判畸形：" + mc.error());
        } else {
            finish(MalformedVerdict::skip, "driver-unsupported: " + mc.error());
        }
        return;
    }
    // 4) 文本被接受了：还有最后一道关——重编码出来的字节是否仍然畸形（例如名字不是
    //    合法 UTF-8：`(func (export "\80"))` 就必须在 decode 期被拒）。
    if (auto decoded = wasm::decode(mc.bytes()); !decoded) {
        finish(MalformedVerdict::pass, "重编码后的字节被 decode 拒绝");
        return;
    }
    finish(MalformedVerdict::fail, "accepted-malformed-quote: 驱动接受了规范判畸形的文本");
}

/// `(assert_trap (module ...) "msg")`：模块**实例化**时 trap（elem/data 段越界、
/// 起始段越界等）。以前这类形态整体计 skip；现在真去 decode+validate+实例化，
/// 用 match_trap 比对原因，覆盖 data.wast / elem.wast 的 bounds 用例。
auto Runner::check_module_trap(const wast::Case& c, Counts& counts) -> void {
    Node storage{};
    const auto prepared = prepare_module(c.module, storage);
    if (!prepared.error.empty()) {
        skip_line(c.path, c, "driver-unsupported: " + prepared.error, counts);
        return;
    }
    ModuleCompiler mc{*prepared.node, c.path, false};
    if (prepared.prebuilt) mc.use_prebuilt(prepared.raw);
    const auto compiled = mc.compile();
    // 这类模块按规范会在"trap 之前"先把自己的 elem/data 段写进导入的表/内存
    //（linking.wast:592-610 就靠这一点）。我们没有链接，写不进去 ? 导出方状态不可信。
    consider_import_taint(mc.mutating_import_deps());
    if (!compiled) {
        skip_line(c.path, c, "driver-unsupported: " + mc.error(), counts);
        return;
    }
    if (mc.memory_min_pages() > 4096) {
        skip_line(c.path, c, "resource-limit: memory > 4096 pages", counts);
        return;
    }
    auto decoded = wasm::decode(mc.bytes());
    if (!decoded) {
        // 期望的是"实例化 trap"，模块本身得先能解码；解不出来说明驱动编码超出实现范围。
        skip_line(c.path, c,
                  std::format("driver-unsupported: decode 失败 {}: {}",
                              to_code_string(decoded.error().code), decoded.error().message),
                  counts);
        return;
    }
    if (auto v = wasm::validate(*decoded)) {
        fail_line(c.path, c, "module-invalid: 期望实例化 trap，但模块未通过校验：" + v->message,
                  counts);
        return;
    }
    auto vm = interp::Vm::load_module(std::move(*decoded));
    if (vm) {
        fail_line(c.path, c, "期望实例化 trap，但实例化成功了", counts);
        return;
    }
    const auto& d = vm.error();
    const auto mapped = match_trap(c.expect_msg, d);
    if (!mapped.has_value()) {
        skip_line(c.path, c, "unmapped-trap-message", counts);
        return;
    }
    if (*mapped) {
        counts.add_pass();
    } else {
        fail_line(c.path, c,
                  std::format("实例化 trap 不匹配：期望 \"{}\"，实际 {}: {}", c.expect_msg,
                              to_code_string(d.code), d.message),
                  counts);
    }
}

/// 一个模块 import 了别的模块的 table/memory/global，说明"导出方的状态本来会被它改写"；
/// 本驱动不实现链接（那个模块根本装不进去），因此把导出方标记成 tainted，
/// 之后对导出方的断言只能 skip——宁可少判，也不能拿没被改写的状态硬判 pass/fail。
auto Runner::consider_import_taint(const std::vector<std::string>& deps) -> void {
    for (const auto& dep : deps) {
        const auto it = named_.find(dep);
        if (it != named_.end()) it->second->tainted = true;
    }
}
/// 顶层 `(invoke ...)`（脚本动作，不计入 pass/fail）：它改变模块状态，后续断言依赖它。
///   · 目标函数支持的：**真的执行**（和规范脚本一致）；
///   · 目标函数含未实现指令 / 模块装不进去 / 执行 trap：状态无法复现 ? 把模块标成
///     tainted，后续对该模块的断言计 skip（宁可少判，不能拿错误状态硬判）。
auto Runner::run_script_action(const wast::Case& c) -> void {
    ModuleState* st = nullptr;
    if (!module_for(c.action.module, st) || st == nullptr) return;
    if (!st->compiled) {
        st->tainted = true;
        return;
    }
    const auto eit = st->exports.find(c.action.name);
    if (eit == st->exports.end() || eit->second >= st->func_supported.size() ||
        !st->func_supported[eit->second]) {
        st->tainted = true;
        return;
    }
    if (!ensure_vm(*st)) {
        st->tainted = true;
        return;
    }
    std::vector<std::uint64_t> args;
    args.reserve(c.action.args.size());
    for (const auto& a : c.action.args) args.push_back(a.bits);
    if (!(*st->vm)->invoke(eit->second, args)) st->tainted = true;
}
auto Runner::run_file(const std::string& name) -> Counts {
    Counts counts{};
    std::string path = dir_;
    if (!path.empty() && path.back() != '/' && path.back() != '\\') path += '/';
    path += name;
    path += ".wast";
    std::ifstream in{path, std::ios::binary};
    if (!in) {
        std::println("cupel-wast: 无法读取 {}", path);
        return counts;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    auto parsed = wast::parse_file(path, text);
    if (parsed.error_count != 0) {
        std::println("cupel-wast: {} 解析失败：{}", path, parsed.error);
        return counts;
    }

    current_ = nullptr;
    named_.clear();
    all_.clear();
    std::size_t module_count = 0;
    for (auto& c : parsed.cases) {
        c.path = path;
        if (c.kind == CaseKind::other && c.raw.starts_with("(register")) {
            continue;  // register 不是断言，也不改模块状态
        }
        switch (c.kind) {
            case CaseKind::module: {
                ++module_count;
                auto st = std::make_unique<ModuleState>();
                st->file = path;
                // 模块名：$name
                if (c.module.items.size() >= 2 && c.module.items[1].kind == Node::Kind::atom &&
                    c.module.items[1].text.starts_with("$")) {
                    st->name = c.module.items[1].text.substr(1);
                }
                load_module_text(path, *st, c.module, false);
                auto* raw = st.get();
                all_.push_back(std::move(st));
                current_ = raw;
                if (!raw->name.empty()) named_[raw->name] = raw;
                if (!raw->compiled) consider_import_taint(raw->import_deps);
                break;
            }
            case CaseKind::assert_return: {
                if (!c.well_formed || !c.action.valid) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                ModuleState* st = nullptr;
                if (!module_for(c.action.module, st)) {
                    skip_line(path, c, "no-module-or-multi-module", counts);
                    break;
                }
                if (!st->compiled) {
                    skip_line(path, c, "driver-unsupported: " + st->why, counts);
                    break;
                }
                if (st->tainted) {
                    skip_line(path, c, "multi-module-linking: 该模块的 table/memory/global 被后续模块 import（本驱动不实例化链接）", counts);
                    break;
                }
                check_return(*st, c, counts);
                break;
            }
            case CaseKind::assert_trap:
            case CaseKind::assert_exhaustion: {
                // `(assert_trap (module ...) "msg")`：实例化期的 trap（段越界），action 为空。
                if (c.well_formed && !c.action.valid && c.module.kind == Node::Kind::list) {
                    check_module_trap(c, counts);
                    break;
                }
                if (!c.well_formed || !c.action.valid) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                ModuleState* st = nullptr;
                if (!module_for(c.action.module, st)) {
                    skip_line(path, c, "no-module-or-multi-module", counts);
                    break;
                }
                if (!st->compiled) {
                    skip_line(path, c, "driver-unsupported: " + st->why, counts);
                    break;
                }
                if (st->tainted) {
                    skip_line(path, c, "multi-module-linking: 该模块的 table/memory/global 被后续模块 import（本驱动不实例化链接）", counts);
                    break;
                }
                check_trap(*st, c, counts, c.kind == CaseKind::assert_exhaustion);
                break;
            }
            case CaseKind::assert_invalid:
                if (!c.well_formed) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                check_invalid(c, counts);
                break;
            case CaseKind::assert_malformed:
                if (!c.well_formed) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                check_malformed(c, counts);
                break;
            case CaseKind::assert_unlinkable:
                skip_line(path, c, "needs-imports-or-multi-module", counts);
                break;
            case CaseKind::other: {
                // 顶层 `(invoke ...)`：不是断言、不计 pass，但**必须执行**——测试文件用它
                // 改模块状态（float_memory.wast 的 `(invoke "reset")`）。它 trap 才算失败。
                if (!c.action.is_invoke) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                if (!c.action.valid) {
                    skip_line(path, c, "unsupported-assert", counts);
                    break;
                }
                ModuleState* st = current_;
                if (st == nullptr) {
                    skip_line(path, c, "no-module-or-multi-module", counts);
                    break;
                }
                const auto eit = st->exports.find(c.action.name);
                if (eit == st->exports.end()) {
                    // 导出函数被驱动丢弃（含不支持的指令时不会进导出表）：这是驱动边界，
                    // 不能算实现失败。
                    skip_line(path, c, "driver-unsupported-func", counts);
                    break;
                }
                if (eit->second >= st->func_supported.size() ||
                    !st->func_supported[eit->second]) {
                    skip_line(path, c, "driver-unsupported-func", counts);
                    break;
                }
                if (!ensure_vm(*st)) {
                    skip_line(path, c, "driver-unsupported: " + st->why, counts);
                    break;
                }
                {
                    std::vector<std::uint64_t> args;
                    args.reserve(c.action.args.size());
                    for (const auto& a : c.action.args) args.push_back(a.bits);
                    auto r = (*st->vm)->invoke(eit->second, args);
                    if (!r) {
                        fail_line(path, c,
                                  std::format("顶层 invoke trap {}: {}",
                                              to_code_string(r.error().code), r.error().message),
                                  counts);
                    }
                }
                break;
            }
        }
    }
    std::println("== {}（module {}）", name + ".wast", module_count);
    per_file_[name] = counts;
    return counts;
}

auto Runner::print_summary() const -> void {
    std::println("");
    std::println("文件                 通过   失败   跳过");
    std::size_t tp = 0, tf = 0, ts = 0;
    for (const auto& [name, c] : per_file_) {
        std::println("{:<18} {:>6} {:>6} {:>6}", name, c.pass, c.fail, c.skip);
        tp += c.pass;
        tf += c.fail;
        ts += c.skip;
    }
    std::println("{:<18} {:>6} {:>6} {:>6}", "合计", tp, tf, ts);
    std::map<std::string, std::size_t> fr;
    std::map<std::string, std::size_t> sr;
    std::size_t mp = 0, mf = 0, ms = 0;
    std::map<std::string, std::size_t> mr;
    for (const auto& [name, c] : per_file_) {
        (void)name;
        for (const auto& [k, v] : c.fail_reasons) fr[k] += v;
        for (const auto& [k, v] : c.skip_reasons) sr[k] += v;
        mp += c.malformed_pass;
        mf += c.malformed_fail;
        ms += c.malformed_skip;
        for (const auto& [k, v] : c.malformed_reasons) mr[k] += v;
    }
    std::println("");
    std::println("失败分类：");
    if (fr.empty()) std::println("  （无）");
    for (const auto& [k, v] : fr) std::println("  {:<40} {}", k, v);
    std::println("跳过分类：");
    if (sr.empty()) std::println("  （无）");
    for (const auto& [k, v] : sr) std::println("  {:<40} {}", k, v);
    std::println("");
    std::println("assert_malformed 判定：通过 {}  失败 {}  仍跳过 {}（共 {}）", mp, mf, ms,
                 mp + mf + ms);
    if (mr.empty()) {
        std::println("  （无失败/跳过）");
    } else {
        std::println("  失败/跳过原因：");
        for (const auto& [k, v] : mr) std::println("  {:<40} {}", k, v);
    }
}

void usage() {
    std::println("cupel-wast —— wasm 规范测试最小驱动");
    std::println("");
    std::println("用法：cupel-wast --dir=<core 目录> [--files=i32,i64,...] [--max-failures=N]");
    std::println("");
    std::println("  --dir            .wast 所在目录（必填）");
    std::println("  --files          逗号分隔的文件名（不含 .wast）；默认 20 个核心文件");
    std::println("  --all            目录里所有 *.wast（含默认 20 个之外的），用于全语料统计");
    std::println("  --max-failures   最多逐条打印多少个失败（默认 50）");
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();
    std::string dir;
    std::string files;
    bool run_all = false;
    std::size_t max_failures = 50;
    for (int i = 1; i < argc; ++i) {
        const std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        }
        if (a.starts_with("--dir=")) dir = std::string{a.substr(6)};
        else if (a.starts_with("--files=")) files = std::string{a.substr(8)};
        else if (a == "--all") run_all = true;
        else if (a.starts_with("--max-failures=")) {
            const auto s = a.substr(15);
            max_failures = static_cast<std::size_t>(std::strtoull(std::string{s}.c_str(), nullptr, 10));
        } else {
            std::println("cupel-wast: 未知参数 '{}'", a);
            usage();
            return 2;
        }
    }
    if (dir.empty()) {
        usage();
        return 2;
    }
    std::vector<std::string> names;
    if (run_all) {
        // 枚举目录里的 *.wast —— 全语料统计就不再依赖"记得传 97 个名字"。
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator{dir, ec}) {
            if (ec) break;
            if (!e.is_regular_file()) continue;
            if (e.path().extension() != ".wast") continue;
            names.push_back(e.path().stem().string());
        }
        std::ranges::sort(names);
        if (names.empty()) {
            std::println(std::cerr, "cupel-wast: 目录里没有 *.wast：{}", dir);
            return 2;
        }
    } else if (files.empty()) {
        names = {"i32",     "i64",     "f32",      "f64",     "block",
                 "br",      "br_if",   "loop",     "if",      "call",
                 "local_get", "local_set", "local_tee", "global", "memory",
                 "select",  "nop",     "unreachable", "return", "func"};
        // 默认只跑这 20 个。**必须显式说一句**——否则很容易把
        // "20 个文件 0 失败" 当成 "全语料 0 失败"（这个坑真踩过）。
        std::println(std::cerr,
                     "cupel-wast: 未给 --files/--all，只跑默认 20 个核心文件；"
                     "要看全语料请加 --all");
    } else {
        std::size_t start = 0;
        while (start <= files.size()) {
            const auto comma = files.find(',', start);
            const auto end = comma == std::string::npos ? files.size() : comma;
            if (end > start) names.push_back(files.substr(start, end - start));
            if (comma == std::string::npos) break;
            start = comma + 1;
        }
    }
    Runner runner{dir, max_failures};
    for (const auto& n : names) runner.run_file(n);
    runner.print_summary();
    // 机读汇总：**纯 ASCII**，供 `Tests/wast/wast_gate.cmake` 解析。
    // 为什么不用中文"合计"行：CMake 捕获子进程输出时会按控制台码页转码（Windows GBK 下会把
    // UTF-8 的中文打散），门禁于是报"找不到合计行"——那不是失败，是解析不可靠。ASCII 行不受码页影响。
    {
        const auto& t = runner.totals();
        std::println("TOTAL pass={} fail={} skip={}", t.pass, t.fail, t.skip);
    }
    return 0;
}
