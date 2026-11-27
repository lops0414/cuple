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

void put_u32(Bytes& out, std::uint32_t v) {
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
};

struct DataDef {
    std::uint32_t offset{0};
    Bytes bytes{};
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

class ModuleCompiler {
public:
    ModuleCompiler(const Node& mod, std::string file, bool strict)
        : mod_(mod), file_(std::move(file)), strict_(strict) {}

    [[nodiscard]] auto compile() -> bool;
    [[nodiscard]] auto bytes() const -> const Bytes& { return out_; }
    [[nodiscard]] auto error() const -> const std::string& { return err_; }
    [[nodiscard]] auto unsupported() const noexcept -> bool { return unsupported_; }
    [[nodiscard]] auto funcs() const -> const std::vector<FuncDef>& { return funcs_; }
    [[nodiscard]] auto export_funcs() const
        -> const std::unordered_map<std::string, std::uint32_t>& {
        return export_funcs_;
    }
    [[nodiscard]] auto memory_min_pages() const noexcept -> std::uint32_t { return mem_min_; }

    friend class BodyCompiler;

private:
    auto fields() -> std::vector<const Node*>;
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
    auto fail(std::string why) -> void;

    auto add_explicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t;
    auto add_implicit_type(wasm::FuncType t, bool unsupported) -> std::uint32_t;
    auto resolve_type(const Node& n, std::uint32_t& index) -> bool;
    auto parse_signature(const Node& desc, SignatureDecl& out) -> void;
    auto parse_params(const Node& list, SignatureDecl& out) -> void;
    auto parse_results(const Node& list, SignatureDecl& out) -> void;
    auto parse_locals(const Node& list, SignatureDecl& out) -> void;
    auto normalize_signature(SignatureDecl& sig) -> void;
    auto resolve_func(const Node& n, std::uint32_t& index) -> bool;
    auto resolve_global(const Node& n, std::uint32_t& index) -> bool;
    auto parse_global_type(const Node& n, wasm::ValType& t, bool& mut) -> bool;
    auto eval_init(const Node& n, const std::vector<std::uint64_t>& values,
                   std::uint64_t& out) -> bool;
    auto emit_init(const Node& n, Bytes& out) -> bool;
    auto emit_const_init(Bytes& out, wasm::ValType t, std::uint64_t bits) -> void;
    auto encode_local_runs(Bytes& out, const std::vector<wasm::ValType>& locals) -> void;

    const Node& mod_;
    std::string file_{};
    bool strict_{false};
    bool unsupported_{false};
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
    Bytes out_{};
};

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
    unsupported_ = true;
    if (err_.empty()) err_ = std::move(why);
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
            out.unsupported = true;
            continue;
        }
        const auto vt = parse_valtype(it.text);
        if (!vt) {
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
    if (n.kind == Node::Kind::atom) {
        const auto vt = parse_valtype(n.text);
        if (!vt) return false;
        t = *vt;
        mut = false;
        return true;
    }
    if (n.is_list("mut") && n.items.size() >= 2 && n.items[1].kind == Node::Kind::atom) {
        const auto vt = parse_valtype(n.items[1].text);
        if (!vt) return false;
        t = *vt;
        mut = true;
        return true;
    }
    return false;
}

// ——— 解析各 section ———

auto ModuleCompiler::parse_types() -> void {
    for (const Node* f : fields()) {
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
                fn.type_index = add_implicit_type(sig.type, false);
                fn.type = sig.type;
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
                fn.type_index = add_implicit_type(sig.type, false);
                fn.type = sig.type;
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
            if (it.is_list("param")) { parse_params(it, h.sig); continue; }
            if (it.is_list("result")) { parse_results(it, h.sig); continue; }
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
                fn.supported = !strict_;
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

// strict 模式：把初值表达式按原字节编码（供校验器拒绝）。
auto ModuleCompiler::emit_init(const Node& n, Bytes& out) -> bool {
    if (n.kind != Node::Kind::list || n.items.empty()) return false;
    const auto head = n.items[0].text;
    const auto head_op = wat_op(head);
    if (head_op && is_const_op(*head_op) && n.items.size() >= 2) {
        const auto op = *head_op;
        put_u8(out, static_cast<std::uint8_t>(op));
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
        } else {
            if (decl.init.size() != 1) {
                fail("global 初值不是单个常量表达式");
                return;
            }
            std::uint64_t v = 0;
            if (!eval_init(*decl.init[0], values, v)) {
                fail("global 初值无法静态折叠");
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
    for (const Node* f : fields()) {
        if (f->is_list("memory")) {
            bool inline_import = false;
            for (const auto& it : f->items) inline_import = inline_import || it.is_list("import");
            if (inline_import) continue;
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
            bool inline_import = false;
            for (const auto& it : f->items) inline_import = inline_import || it.is_list("import");
            if (inline_import) continue;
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
            tables_.push_back(std::move(t));
        }
    }
}

auto ModuleCompiler::parse_elems_data() -> void {
    for (const Node* f : fields()) {
        if (f->is_list("elem")) {
            ElemDef e{};
            std::size_t i = 1;
            if (i < f->items.size() && f->items[i].is_list("table")) {
                const auto& tn = f->items[i];
                if (tn.items.size() >= 2) {
                    std::uint32_t idx = 0;
                    std::string nm;
                    parse_ref(tn.items[1], nm, idx);
                    e.table = idx;
                }
                ++i;
            }
            if (i < f->items.size() && f->items[i].is_atom("declare")) {
                // declarative element segment 只服务于 ref.func 的声明性检查；
                // 本驱动不支持 ref.func，因此忽略它对运行时/校验没有影响
                //（select.wast 的主模块就带这一行）。
                continue;
            }
            if (i < f->items.size() && f->items[i].is_atom("func")) ++i;
            if (i < f->items.size() &&
                (f->items[i].is_list("i32.const") || f->items[i].is_list("offset"))) {
                const auto& off = f->items[i];
                if (off.items.size() >= 2) {
                    std::uint64_t v = 0;
                    (void)wast::detail::parse_u64(off.items[1].text, v);
                    e.offset = static_cast<std::uint32_t>(v);
                }
                ++i;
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
            if (i < f->items.size() && f->items[i].is_list("memory")) ++i;
            if (i < f->items.size() && f->items[i].is_atom("passive")) {
                fail("passive data 不支持");
                continue;
            }
            if (i < f->items.size() &&
                (f->items[i].is_list("i32.const") || f->items[i].is_list("offset"))) {
                const auto& off = f->items[i];
                if (off.items.size() >= 2) {
                    std::uint64_t v = 0;
                    (void)wast::detail::parse_u64(off.items[1].text, v);
                    d.offset = static_cast<std::uint32_t>(v);
                }
                ++i;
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
        } else if (desc.is_list("memory")) {
            exports_.push_back(ExportDef{name, wasm::ExternKind::memory, 0});
        } else if (desc.is_list("table")) {
            exports_.push_back(ExportDef{name, wasm::ExternKind::table, 0});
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

private:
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
            why_ = "带参数的 block（多值，驱动不支持）";
            return false;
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
            depth = idx;
            return true;
        }
        for (std::size_t i = labels_.size(); i > 0; --i) {
            if (labels_[i - 1] == name) {
                depth = static_cast<std::uint32_t>(labels_.size() - i);
                return true;
            }
        }
        why_ = std::format("标签 ${} 不存在", name);
        return false;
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
                ++idx;
            }
            labels_.pop_back();
            put_u8(out_, static_cast<std::uint8_t>(wasm::Op::end));
            return true;
        }

        const auto opv = wat_op(opname);
        if (!opv || *opv == wasm::Op::block || *opv == wasm::Op::loop || *opv == wasm::Op::if_ ||
            *opv == wasm::Op::else_ || *opv == wasm::Op::end) {
            why_ = std::format("未知/不支持的指令 {}", opname);
            return false;
        }
        const auto op = *opv;

        // 立即数
        std::uint32_t imm1 = 0;
        std::uint32_t imm2 = 0;
        std::vector<std::uint32_t> labels;
        std::uint32_t align = 0;
        std::uint32_t offset = 0;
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
                    why_ = "br_table 缺少标签";
                    return false;
                }
                break;
            }
            case wasm::Op::call: {
                if (idx >= parent.items.size()) {
                    why_ = "call 缺少函数";
                    return false;
                }
                if (!resolve_func(parent.items[idx], imm1)) return false;
                calls_.push_back(imm1);
                ++idx;
                break;
            }
            case wasm::Op::call_indirect: {
                uses_call_indirect_ = true;
                if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::list &&
                    (parent.items[idx].is_list("type") || parent.items[idx].is_list("param") ||
                     parent.items[idx].is_list("result"))) {
                    const auto& tu = parent.items[idx];
                    if (tu.is_list("type")) {
                        if (tu.items.size() < 2 || !mc_.resolve_type(tu.items[1], imm1)) {
                            why_ = "call_indirect 的 type 索引不支持";
                            return false;
                        }
                        if (mc_.types_[imm1].rewritten) {
                            why_ = "call_indirect 使用了被 i32 占位改写的类型";
                            return false;
                        }
                    } else {
                        SignatureDecl sig{};
                        if (tu.is_list("param")) mc_.parse_params(tu, sig);
                        if (tu.is_list("result")) mc_.parse_results(tu, sig);
                        if (sig.unsupported) {
                            why_ = "call_indirect 的签名不支持";
                            return false;
                        }
                        imm1 = mc_.add_implicit_type(sig.type, false);
                    }
                    ++idx;
                } else {
                    why_ = "call_indirect 缺少 type use";
                    return false;
                }
                if (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom) {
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
                    why_ = std::format("{} 缺常量", opname);
                    return false;
                }
                std::uint64_t bits = 0;
                const bool ok = op == wasm::Op::i32_const
                                    ? wast::detail::parse_i32_bits(parent.items[idx].text, bits)
                                    : wast::detail::parse_i64_bits(parent.items[idx].text, bits);
                if (!ok) {
                    why_ = std::format("{} 常量非法: {}", opname, parent.items[idx].text);
                    return false;
                }
                imm1 = static_cast<std::uint32_t>(bits);
                imm2 = static_cast<std::uint32_t>(bits >> 32);
                ++idx;
                break;
            }
            case wasm::Op::f32_const:
            case wasm::Op::f64_const: {
                if (idx >= parent.items.size() || parent.items[idx].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺常量", opname);
                    return false;
                }
                const auto v = wast::detail::parse_float_value(
                    parent.items[idx].text,
                    op == wasm::Op::f32_const ? ValueKind::f32 : ValueKind::f64, false);
                if (!v.valid) {
                    why_ = std::format("{} 常量非法: {}", opname, parent.items[idx].text);
                    return false;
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
            default: {
                if (is_memarg_op(op)) {
                    while (idx < parent.items.size() && parent.items[idx].kind == Node::Kind::atom &&
                           parent.items[idx].text.contains('=')) {
                        const auto& a = parent.items[idx].text;
                        if (a.starts_with("offset=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(7), v)) {
                                why_ = "memarg offset 非法";
                                return false;
                            }
                            offset = static_cast<std::uint32_t>(v);
                            got_offset = true;
                        } else if (a.starts_with("align=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(6), v)) {
                                why_ = "memarg align 非法";
                                return false;
                            }
                            if (v == 0 || (v & (v - 1)) != 0) {
                                why_ = "memarg align 不是 2 的幂";
                                return false;
                            }
                            while ((1ull << align) < v) ++align;
                            got_align = true;
                        } else {
                            why_ = std::format("未知 memarg {}", a);
                            return false;
                        }
                        ++idx;
                    }
                    if (!got_align) align = natural_align(op);
                    if (!got_offset) offset = 0;
                }
                break;
            }
        }

        put_u8(out_, static_cast<std::uint8_t>(op));
        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if:
            case wasm::Op::call:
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
            default:
                if (is_memarg_op(op)) {
                    put_u32(out_, align);
                    put_u32(out_, offset);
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
                    why_ = "if 条件不是折叠表达式";
                    return false;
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
            why_ = std::format("未知/不支持的指令 {}", opname);
            return false;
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
        std::uint32_t offset = 0;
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
            case wasm::Op::call: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = "call 缺函数";
                    return false;
                }
                if (!resolve_func(n.items[i], imm1)) return false;
                calls_.push_back(imm1);
                ++i;
                break;
            }
            case wasm::Op::call_indirect: {
                uses_call_indirect_ = true;
                if (i < n.items.size() && n.items[i].kind == Node::Kind::list &&
                    (n.items[i].is_list("type") || n.items[i].is_list("param") ||
                     n.items[i].is_list("result"))) {
                    const auto& tu = n.items[i];
                    if (tu.is_list("type")) {
                        if (tu.items.size() < 2 || !mc_.resolve_type(tu.items[1], imm1)) {
                            why_ = "call_indirect 的 type 索引不支持";
                            return false;
                        }
                        if (mc_.types_[imm1].rewritten) {
                            why_ = "call_indirect 使用了被 i32 占位改写的类型";
                            return false;
                        }
                    } else {
                        SignatureDecl sig{};
                        if (tu.is_list("param")) mc_.parse_params(tu, sig);
                        if (tu.is_list("result")) mc_.parse_results(tu, sig);
                        if (sig.unsupported) {
                            why_ = "call_indirect 的签名不支持";
                            return false;
                        }
                        imm1 = mc_.add_implicit_type(sig.type, false);
                    }
                    ++i;
                } else {
                    why_ = "call_indirect 缺 type use";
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
                    why_ = std::format("{} 缺常量", opname);
                    return false;
                }
                std::uint64_t bits = 0;
                const bool ok = op == wasm::Op::i32_const
                                    ? wast::detail::parse_i32_bits(n.items[i].text, bits)
                                    : wast::detail::parse_i64_bits(n.items[i].text, bits);
                if (!ok) {
                    why_ = std::format("{} 常量非法: {}", opname, n.items[i].text);
                    return false;
                }
                imm1 = static_cast<std::uint32_t>(bits);
                imm2 = static_cast<std::uint32_t>(bits >> 32);
                ++i;
                break;
            }
            case wasm::Op::f32_const:
            case wasm::Op::f64_const: {
                if (i >= n.items.size() || n.items[i].kind != Node::Kind::atom) {
                    why_ = std::format("{} 缺常量", opname);
                    return false;
                }
                const auto v = wast::detail::parse_float_value(
                    n.items[i].text,
                    op == wasm::Op::f32_const ? ValueKind::f32 : ValueKind::f64, false);
                if (!v.valid) {
                    why_ = std::format("{} 常量非法: {}", opname, n.items[i].text);
                    return false;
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
            default:
                if (is_memarg_op(op)) {
                    while (i < n.items.size() && n.items[i].kind == Node::Kind::atom &&
                           n.items[i].text.contains('=')) {
                        const auto& a = n.items[i].text;
                        if (a.starts_with("offset=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(7), v)) {
                                why_ = "memarg offset 非法";
                                return false;
                            }
                            offset = static_cast<std::uint32_t>(v);
                            got_offset = true;
                        } else if (a.starts_with("align=")) {
                            std::uint64_t v = 0;
                            if (!wast::detail::parse_u64(a.substr(6), v)) {
                                why_ = "memarg align 非法";
                                return false;
                            }
                            if (v == 0 || (v & (v - 1)) != 0) {
                                why_ = "memarg align 不是 2 的幂";
                                return false;
                            }
                            while ((1ull << align) < v) ++align;
                            got_align = true;
                        } else {
                            why_ = std::format("未知 memarg {}", a);
                            return false;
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

        put_u8(out_, static_cast<std::uint8_t>(op));
        switch (op) {
            case wasm::Op::br:
            case wasm::Op::br_if:
            case wasm::Op::call:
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
            default:
                if (is_memarg_op(op)) {
                    put_u32(out_, align);
                    put_u32(out_, offset);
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
    if (strict_) {
        for (const auto& fn : funcs_) {
            if (!fn.supported) {
                fail(std::format("函数 {} 使用驱动不支持的语法: {}", fn.name, fn.why));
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
            if (e.table == 0) {
                put_u32(body, 0);
            } else {
                put_u32(body, 2);
                put_u32(body, e.table);
            }
            put_u8(body, static_cast<std::uint8_t>(wasm::Op::i32_const));
            put_s32(body, static_cast<std::int32_t>(e.offset));
            put_u8(body, 0x0B);
            if (e.table != 0) put_u8(body, 0x00);  // elemkind = funcref
            put_u32(body, static_cast<std::uint32_t>(e.funcs.size()));
            for (auto f : e.funcs) put_u32(body, f);
        }
        put_section(out, 9, body);
    }
    if (!funcs_.empty()) {
        Bytes body;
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
            put_u32(body, 0);
            put_u8(body, static_cast<std::uint8_t>(wasm::Op::i32_const));
            put_s32(body, static_cast<std::int32_t>(d.offset));
            put_u8(body, 0x0B);
            put_u32(body, static_cast<std::uint32_t>(d.bytes.size()));
            body.insert(body.end(), d.bytes.begin(), d.bytes.end());
        }
        put_section(out, 11, body);
    }
    out_ = std::move(out);
}

auto ModuleCompiler::compile() -> bool {
    if (mod_.kind != Node::Kind::list || !mod_.is_list("module")) {
        fail("不是 (module ...)");
        return false;
    }
    parse_types();
    if (unsupported_) return false;
    parse_imports();
    if (unsupported_) return false;
    parse_func_headers();
    if (unsupported_) return false;
    parse_globals();
    if (unsupported_) return false;
    parse_memories_tables();
    if (unsupported_) return false;
    parse_elems_data();
    if (unsupported_) return false;
    parse_exports();
    if (unsupported_) return false;
    compile_bodies();
    propagate();
    if (unsupported_) return false;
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

private:
    auto load_module_text(const std::string& path, ModuleState& st, const Node& mod,
                          bool strict) -> void;
    auto ensure_vm(ModuleState& st) -> bool;
    auto check_return(ModuleState& st, const wast::Case& c, Counts& counts) -> void;
    auto check_trap(ModuleState& st, const wast::Case& c, Counts& counts, bool exhaustion)
        -> void;
    auto check_invalid(const wast::Case& c, Counts& counts) -> void;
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
    ModuleCompiler mc{mod, path, strict};
    if (!mc.compile()) {
        st.compiled = false;
        st.usable = false;
        st.why = mc.error();
        return;
    }
    st.compiled = true;
    st.usable = !strict;
    st.bytes = mc.bytes();
    st.exports = mc.export_funcs();
    st.memory_pages = mc.memory_min_pages();
    st.func_supported.clear();
    for (const auto& f : mc.funcs()) st.func_supported.push_back(f.supported);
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
    const std::string& msg = d.message;
    const std::string& want = c.expect_msg;
    bool ok = false;
    if (want == "integer divide by zero") ok = d.code == ErrCode::rt_div_by_zero;
    else if (want == "integer overflow") ok = d.code == ErrCode::rt_trap && msg.contains("溢出");
    else if (want == "out of bounds memory access") ok = d.code == ErrCode::rt_oob;
    else if (want == "unreachable") ok = d.code == ErrCode::rt_trap && msg.contains("unreachable");
    else if (want == "undefined element")
        ok = d.code == ErrCode::rt_trap && msg.contains("表槽") && msg.contains("越界");
    else if (want == "uninitialized element")
        ok = d.code == ErrCode::rt_trap && msg.contains("未初始化");
    else if (want == "indirect call type mismatch")
        ok = d.code == ErrCode::rt_trap && msg.contains("类型不匹配");
    else if (want == "call stack exhausted") ok = d.code == ErrCode::rt_stack_overflow;
    else {
        skip_line(path, c, "unmapped-trap-message", counts);
        return;
    }
    (void)exhaustion;
    if (ok) counts.add_pass();
    else {
        std::string detail = "trap 不匹配：期望 \"" + want + "\"，实际 " +
                             std::string{to_code_string(d.code)} + ": " + msg;
        fail_line(path, c, detail, counts);
    }
}

auto Runner::check_invalid(const wast::Case& c, Counts& counts) -> void {
    ModuleCompiler mc{c.module, c.path, true};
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
        if (c.kind == CaseKind::other &&
            (c.raw.starts_with("(register") || c.raw.starts_with("(invoke"))) {
            continue;  // 不是断言：register / 顶层 invoke 不计数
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
                check_return(*st, c, counts);
                break;
            }
            case CaseKind::assert_trap:
            case CaseKind::assert_exhaustion: {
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
                skip_line(path, c, "malformed-quote/binary", counts);
                break;
            case CaseKind::assert_unlinkable:
                skip_line(path, c, "needs-imports-or-multi-module", counts);
                break;
            case CaseKind::other:
                skip_line(path, c, "unsupported-assert", counts);
                break;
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
    for (const auto& [name, c] : per_file_) {
        (void)name;
        for (const auto& [k, v] : c.fail_reasons) fr[k] += v;
        for (const auto& [k, v] : c.skip_reasons) sr[k] += v;
    }
    std::println("");
    std::println("失败分类：");
    if (fr.empty()) std::println("  （无）");
    for (const auto& [k, v] : fr) std::println("  {:<40} {}", k, v);
    std::println("跳过分类：");
    if (sr.empty()) std::println("  （无）");
    for (const auto& [k, v] : sr) std::println("  {:<40} {}", k, v);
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
    return 0;
}