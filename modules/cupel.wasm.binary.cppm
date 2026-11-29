// cupel.wasm:binary —— 二进制编码器与解码器（1:1 复刻 registry 顺序与 LEB128 规则）。
// spec: wasm-spec/document/core/binary/modules.rst（section 顺序与 id）
// spec: wasm-spec/document/core/binary/instructions.rst（指令与立即数编码）
// spec: wasm-spec/document/core/binary/values.rst（LEB128）
export module cupel.wasm:binary;

import std;
import cupel.core;
import :types;

export namespace cupel::wasm {

/// 字节常量（避免魔法数字散落）。
inline constexpr std::uint8_t kSectionType = 1;
inline constexpr std::uint8_t kSectionImport = 2;
inline constexpr std::uint8_t kSectionFunction = 3;
inline constexpr std::uint8_t kSectionTable = 4;
inline constexpr std::uint8_t kSectionElem = 9;
inline constexpr std::uint8_t kSectionMemory = 5;
inline constexpr std::uint8_t kSectionGlobal = 6;
inline constexpr std::uint8_t kSectionExport = 7;
inline constexpr std::uint8_t kSectionStart = 8;
inline constexpr std::uint8_t kSectionCode = 10;
inline constexpr std::uint8_t kSectionData = 11;
// 异常处理提案：tag section 的 id 是 13，但位置在 memory(5) 之后、global(6) 之前。
// 因此"section 顺序"不能按 id 数值比较，必须走 section_rank()。
inline constexpr std::uint8_t kSectionTag = 13;
inline constexpr std::uint8_t kSectionCustom = 0;

/// 规范规定的节顺序秩（数字越小越靠前）。未列出的 id 返回 0 = 不参与顺序检查。
[[nodiscard]] constexpr auto section_rank(std::uint8_t id) noexcept -> int {
    switch (id) {
        case kSectionType: return 1;
        case kSectionImport: return 2;
        case kSectionFunction: return 3;
        case kSectionTable: return 4;
        case kSectionMemory: return 5;
        case kSectionTag: return 6;
        case kSectionGlobal: return 7;
        case kSectionExport: return 8;
        case kSectionStart: return 9;
        case kSectionElem: return 10;
        case 12: return 11;  // data count（未实现，占位以保持顺序判定正确）
        case kSectionCode: return 12;
        case kSectionData: return 13;
        default: return 0;
    }
}

inline constexpr std::uint8_t kFuncTypePrefix = 0x60;

/// 编码器：逐步累积一个模块，最后 finish() 产出标准 .wasm 字节。
/// 设计上只做"记账 + 序列化"，不含任何语义决策（语义在 lower 阶段）。
class ModuleBuilder {
public:
    /// 构建期函数：code 是尚未解码的字节序列（与解码后的 Func 区分）。
    struct BuildFunc {
        std::uint32_t type_index{};
        FuncType type{};
        std::vector<ValType> locals{};
        std::vector<std::byte> code{};
    };

    /// 注册（或复用）函数类型，返回类型索引。
    [[nodiscard]] auto add_type(FuncType t) -> std::uint32_t {
        for (std::uint32_t i = 0; i < types_.size(); ++i) {
            if (types_[i] == t) return i;
        }
        types_.push_back(std::move(t));
        return static_cast<std::uint32_t>(types_.size() - 1);
    }

    /// 注册导入函数，返回函数索引（导入函数索引从 0 开始）。
    [[nodiscard]] auto import_func(std::string module, std::string name, FuncType t)
        -> std::uint32_t {
        const auto type_idx = add_type(std::move(t));
        imports_.push_back(Import{std::move(module), std::move(name), types_[type_idx]});
        return static_cast<std::uint32_t>(imports_.size() - 1);
    }

    /// 声明本地函数（body 稍后由 CodeBuilder 填），返回函数索引。
    [[nodiscard]] auto declare_func(FuncType t) -> std::uint32_t {
        const auto type_idx = add_type(std::move(t));
        BuildFunc f{};
        f.type_index = type_idx;
        // 不再逐函数拷贝一份 FuncType（16001 个函数 = 32k 次小 vector 分配）：
        // 编码阶段用 type_index 查 types_ 即可；解码路径（line ~1555）仍会自己填 f.type。
        funcs_.push_back(std::move(f));
        return static_cast<std::uint32_t>(imports_.size() + funcs_.size() - 1);
    }

    /// 填函数体：locals 是局部变量（不含参数）的类型列表，code 是已编码的指令字节。
    void define_func(std::uint32_t func_index, std::vector<ValType> locals,
                     std::vector<std::byte> code) {
        auto& f = funcs_[func_index - imports_.size()];
        f.locals = std::move(locals);
        f.code = std::move(code);
    }

    void add_export(std::string name, ExternKind kind, std::uint32_t index) {
        exports_.push_back(Export{std::move(name), kind, index});
    }

    void set_start(std::uint32_t func_index) { start_ = func_index; }

    void set_memory(std::uint32_t min_pages, std::uint32_t max_pages, bool shared = false) {
        memory_min_ = min_pages;
        memory_max_ = max_pages;
        has_memory_ = true;
        shared_ = shared;
    }

    /// 返回该全局在模块中的索引（global.get/set 的立即数）。
    [[nodiscard]] auto add_global(Global g) -> std::uint32_t {
        globals_.push_back(std::move(g));
        return static_cast<std::uint32_t>(globals_.size() - 1);
    }

    /// 声明函数表（v0.1 只用一张、funcref、定长）。返回表索引。
    [[nodiscard]] auto add_table(Table t) -> std::uint32_t {
        tables_.push_back(t);
        return static_cast<std::uint32_t>(tables_.size() - 1);
    }

    /// 把函数索引写进表的 [offset, offset+funcs.size())（MVP 形态）。
    void add_elem(ElemSegment e) { elems_.push_back(std::move(e)); }

    /// 表槽总数（lower 分配槽位用）。
    [[nodiscard]] auto table_size(std::uint32_t index = 0) const -> std::uint32_t {
        return index < tables_.size() ? tables_[index].min : 0;
    }

    /// 回填某个全局的初值。用于「先占位、后算值」的场景（帧指针的基址要等
    /// 字符串池与帧大小都定下来才知道，但它的索引必须固定为 0）。
    void set_global_init(std::uint32_t index, std::uint64_t init) {
        if (index < globals_.size()) globals_[index].init = init;
    }

    /// 注册异常标签（§23.4）：异常类型即 tag，类型必须无结果。
    [[nodiscard]] auto add_tag(FuncType payload) -> std::uint32_t {
        TagType t{};
        t.type = std::move(payload);
        t.type_index = add_type(t.type);
        tags_.push_back(std::move(t));
        return static_cast<std::uint32_t>(tags_.size() - 1);
    }

    void add_data(std::uint32_t offset, std::vector<std::uint8_t> bytes) {
        data_.push_back(DataSegment{offset, std::move(bytes)});
    }

    /// 声明一个**被动**数据段（flags=1）：实例化时不写内存，字节只供 `memory.init` 取源。
    void add_passive_data(std::vector<std::uint8_t> bytes) {
        DataSegment d{};
        d.bytes = std::move(bytes);
        d.passive = true;
        data_.push_back(std::move(d));
    }

    /// 自定义节：cupel.gcmap（§5.4-3），合法 custom section，不破坏 wasm 兼容性。
    void add_custom_section(std::string name, std::vector<std::uint8_t> payload) {
        custom_.emplace_back(std::move(name), std::move(payload));
    }

    [[nodiscard]] auto func_count() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(imports_.size() + funcs_.size());
    }

    [[nodiscard]] auto import_count() const noexcept -> std::uint32_t {
        return static_cast<std::uint32_t>(imports_.size());
    }

    /// 产出标准 wasm 二进制（section 顺序严格按规范）。
    [[nodiscard]] auto finish() const -> std::vector<std::byte>;

private:
    [[nodiscard]] auto encode_types() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_imports() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_functions() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_memory() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_globals() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_tags() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_tables() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_elems() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_exports() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_code() const -> std::vector<std::byte>;
    [[nodiscard]] auto encode_data() const -> std::vector<std::byte>;

    std::vector<FuncType> types_{};
    std::vector<Import> imports_{};
    std::vector<BuildFunc> funcs_{};
    std::vector<Export> exports_{};
    std::vector<Global> globals_{};
    std::vector<TagType> tags_{};
    std::vector<Table> tables_{};
    std::vector<ElemSegment> elems_{};
    std::vector<DataSegment> data_{};
    std::vector<std::pair<std::string, std::vector<std::uint8_t>>> custom_{};
    std::uint32_t memory_min_{0};
    std::uint32_t memory_max_{0};
    bool has_memory_{false};
    bool shared_{false};
    std::uint32_t start_{0};
};

/// 访存指令的自然对齐指数（align hint 的合法上界，见 spec validation
/// "alignment must not be larger than natural"）。编码器用它钳制提示：
/// lowering 里有按"逻辑槽尺寸"传提示的地方（8 字节用户值槽上发 i32.store），
/// 提示会比 opcode 的访问宽度大——语义无害（提示只是提示），但那是非法模块。
[[nodiscard]] constexpr auto memarg_natural_align(Op o) noexcept -> std::uint32_t {
    // 原子访存（0xFE 0x10..0x4E）的宽度由 opcode 决定：同一张表同时喂给
    // 编码器（钳制提示）与校验器（要求精确相等），避免两处各抄一份。
    if (atomic_mem_width(o) != 0) return atomic_natural_align(o);
    switch (o) {
        case Op::i32_load8_s:
        case Op::i32_load8_u:
        case Op::i64_load8_s:
        case Op::i64_load8_u:
        case Op::i32_store8:
        case Op::i64_store8: return 0;
        case Op::i32_load16_s:
        case Op::i32_load16_u:
        case Op::i64_load16_s:
        case Op::i64_load16_u:
        case Op::i32_store16:
        case Op::i64_store16: return 1;
        case Op::i32_load:
        case Op::i32_store:
        case Op::f32_load:
        case Op::f32_store:
        case Op::i64_load32_s:
        case Op::i64_load32_u:
        case Op::i64_store32: return 2;
        case Op::i64_load:
        case Op::i64_store:
        case Op::f64_load:
        case Op::f64_store: return 3;
        // 等待/唤醒的 memarg 不属于"原子访存宽度表"，单独给：
        // notify / wait32 是 4 字节（align=2），wait64 是 8 字节（align=3）。
        case Op::memory_atomic_notify:
        case Op::memory_atomic_wait32: return 2;
        case Op::memory_atomic_wait64: return 3;
        default: return 2;
    }
}

/// 指令发射器：只负责把 opcode + 立即数写成字节。
class CodeBuilder {
public:
    CodeBuilder() { raw_.reserve(192); }  // 小函数的典型体积；避免逐函数多次扩容

    void op(Op o) {
        const auto raw = static_cast<std::uint16_t>(o);
        if (raw >= 0xFC00 && raw <= 0xFCFF) {
            // 饱和转换：0xFC 前缀 + 子操作码（§3.3.1.8）。
            raw_.push_back(std::byte{0xFC});
            raw_.push_back(static_cast<std::byte>(raw & 0xFFu));
        } else if (raw > 0xFF) {
            // threads 提案：0xFE 前缀 + 子操作码（§6.4）。内部枚举值 = 0xFE00 | sub。
            raw_.push_back(std::byte{0xFE});
            raw_.push_back(static_cast<std::byte>(raw & 0xFFu));
        } else {
            raw_.push_back(static_cast<std::byte>(raw));
        }
    }

    void u32(std::uint32_t v) {
        do {
            auto b = static_cast<std::byte>(v & 0x7F);
            v >>= 7;
            if (v != 0) b |= std::byte{0x80};
            raw_.push_back(b);
        } while (v != 0);
    }

    void s64(std::int64_t value) {
        bool more = true;
        while (more) {
            auto byte = static_cast<std::uint8_t>(value & 0x7F);
            value >>= 7;
            const bool sign = (byte & 0x40) != 0;
            if ((value == 0 && !sign) || (value == -1 && sign)) more = false;
            else byte |= 0x80;
            raw_.push_back(static_cast<std::byte>(byte));
        }
    }

    void s32(std::int32_t v) { s64(static_cast<std::int64_t>(v)); }

    void f32(float v) {
        std::uint32_t u{};
        std::memcpy(&u, &v, sizeof u);
        for (int i = 0; i < 4; ++i) raw_.push_back(static_cast<std::byte>((u >> (8 * i)) & 0xFF));
    }

    void f64(double v) {
        std::uint64_t u{};
        std::memcpy(&u, &v, sizeof u);
        for (int i = 0; i < 8; ++i) raw_.push_back(static_cast<std::byte>((u >> (8 * i)) & 0xFF));
    }

    // —— 便捷发射 ——
    void block(ValType result) {
        op(Op::block);
        raw_.push_back(static_cast<std::byte>(result));
    }
    void loop(ValType result) {
        op(Op::loop);
        raw_.push_back(static_cast<std::byte>(result));
    }
    void if_(ValType result) {
        op(Op::if_);
        raw_.push_back(static_cast<std::byte>(result));
    }
    void else_() { op(Op::else_); }
    void end() { op(Op::end); }
    void nop() { op(Op::nop); }
    void drop() { op(Op::drop); }
    void select() { op(Op::select); }
    void unreachable() { op(Op::unreachable); }
    void return_() { op(Op::return_); }

    // —— 异常（§23.4）——
    /// `throw tag`：弹出 tag 的参数（v0.1 恰好一个值）并开始展开。
    void throw_(std::uint32_t tag_index) {
        op(Op::throw_);
        u32(tag_index);
    }
    /// `throw_ref`：栈顶是 exnref，重新抛出该异常对象本身（不拷贝）。
    void throw_ref() { op(Op::throw_ref); }
    /// `try_table bt vec(catch) ... end`：catch 子句的 label 由调用方给**相对深度**。
    void try_table(ValType result, const std::vector<CatchClause>& clauses) {
        op(Op::try_table);
        raw_.push_back(static_cast<std::byte>(result));
        u32(static_cast<std::uint32_t>(clauses.size()));
        for (const auto& c : clauses) {
            raw_.push_back(static_cast<std::byte>(c.kind));
            if (c.kind == CatchClause::Kind::catch_ || c.kind == CatchClause::Kind::catch_ref) {
                u32(c.tag);
            }
            u32(c.label_depth);
        }
    }

    /// memory.size / memory.grow 带一个"保留的 memidx 立即数"（规范强制为 0x00）。
    /// 用 op(Op::memory_grow) 单独发射会漏掉这个字节，解码器会把下一条指令吃掉，
    /// 所以这两个指令必须走专用入口（§3.3 立即数表的唯一例外）。
    void memory_size() {
        op(Op::memory_size);
        raw_.push_back(std::byte{0x00});
    }
    void memory_grow() {
        op(Op::memory_grow);
        raw_.push_back(std::byte{0x00});
    }
    /// `memory.init dataidx memidx`（bulk memory，0xFC 0x08）：把被动数据段的一段
    /// 拷进线性内存。栈上是 [d, s, n]（§3.3.1.9）。
    void memory_init(std::uint32_t data_index, std::uint32_t memory_index = 0) {
        op(Op::memory_init);
        u32(data_index);
        u32(memory_index);
    }
    /// `data.drop dataidx`（bulk memory，0xFC 0x09）：之后的 memory.init 视该段为空。
    void data_drop(std::uint32_t data_index) {
        op(Op::data_drop);
        u32(data_index);
    }
    void br(std::uint32_t depth) {
        op(Op::br);
        u32(depth);
    }
    void br_if(std::uint32_t depth) {
        op(Op::br_if);
        u32(depth);
    }
    void call(std::uint32_t func_index) {
        op(Op::call);
        u32(func_index);
    }
    /// `call_indirect typeidx tableidx`：栈顶是表槽下标（i32），其下是实参（§8 动态派发）。
    void call_indirect(std::uint32_t type_index, std::uint32_t table_index = 0) {
        op(Op::call_indirect);
        u32(type_index);
        u32(table_index);
    }
    /// 尾调用提案：`return_call funcidx`。语义 = 调用后立即以被调函数的结果结束当前帧，
    /// 但**不压新帧**（见 interp 的 tail_enter）。
    void return_call(std::uint32_t func_index) {
        op(Op::return_call);
        u32(func_index);
    }
    /// `return_call_indirect typeidx tableidx`：栈顶是表槽下标（i32），其下是实参。
    void return_call_indirect(std::uint32_t type_index, std::uint32_t table_index = 0) {
        op(Op::return_call_indirect);
        u32(type_index);
        u32(table_index);
    }
    void local_get(std::uint32_t idx) {
        op(Op::local_get);
        u32(idx);
    }
    void local_set(std::uint32_t idx) {
        op(Op::local_set);
        u32(idx);
    }
    void local_tee(std::uint32_t idx) {
        op(Op::local_tee);
        u32(idx);
    }
    void global_get(std::uint32_t idx) {
        op(Op::global_get);
        u32(idx);
    }
    void global_set(std::uint32_t idx) {
        op(Op::global_set);
        u32(idx);
    }
    void i32_const(std::int32_t v) {
        op(Op::i32_const);
        s32(v);
    }
    void i64_const(std::int64_t v) {
        op(Op::i64_const);
        s64(v);
    }
    void f32_const(float v) {
        op(Op::f32_const);
        f32(v);
    }
    void f64_const(double v) {
        op(Op::f64_const);
        f64(v);
    }
    void load(Op o, std::uint32_t align, std::uint32_t offset) {
        op(o);
        // 提示不能大于自然对齐（§3.3 校验规则）；超过时钳制，保证产物合法。
        u32(std::min(align, memarg_natural_align(o)));
        u32(offset);
    }
    /// 不做自然对齐钳制：**只供测试**构造"align 提示非法"的模块，验证校验器拒绝。
    void load_unchecked(Op o, std::uint32_t align, std::uint32_t offset) {
        op(o);
        u32(align);
        u32(offset);
    }

    [[nodiscard]] auto bytes() const noexcept -> const std::vector<std::byte>& { return raw_; }
    [[nodiscard]] auto take() && -> std::vector<std::byte> { return std::move(raw_); }
    [[nodiscard]] auto size() const noexcept -> std::size_t { return raw_.size(); }

    // ———— 占位符 + 回填（§12.1 直发：需要更多 token 才能确定的立即数）————
    /// 发一个**固定 5 字节**的 u32 LEB 占位，返回它在本函数体里的偏移。
    /// 为什么固定 5 字节：u32 LEB 最长 5 字节；用最长编码占位后，回填值一定放得下，
    /// 不需要在字节流里插入/删除指令（插入会让后续所有回填偏移失效）。
    [[nodiscard]] auto placeholder_u32() -> std::size_t {
        const auto pos = raw_.size();
        raw_.push_back(std::byte{0x80});
        raw_.push_back(std::byte{0x80});
        raw_.push_back(std::byte{0x80});
        raw_.push_back(std::byte{0x80});
        raw_.push_back(std::byte{0x00});
        return pos;
    }
    /// 回填一个占位：`patch_pos` 来自 `placeholder_u32()`。
    void patch_u32(std::size_t patch_pos, std::uint32_t value) {
        if (patch_pos + 5 > raw_.size()) return;
        auto v = value;
        for (std::size_t i = 0; i < 5; ++i) {
            auto b = static_cast<std::uint8_t>(v & 0x7Fu);
            v >>= 7;
            if (i < 4) b |= 0x80u;
            raw_[patch_pos + i] = static_cast<std::byte>(b);
        }
    }

private:
    std::vector<std::byte> raw_{};
};

/// 解码：字节 → 平坦化模块。失败返回诊断（不抛异常）。
[[nodiscard]] auto decode(std::span<const std::byte> bytes) -> Result<WasmModule>;

/// 生成 wat 文本反汇编（cupel-wat 用；只覆盖已解码信息，语义等价）。
[[nodiscard]] auto disassemble(const WasmModule& module) -> std::string;

}  // namespace cupel::wasm

// ————————————————————————————————————————————————————————————————
// 编码实现
// ————————————————————————————————————————————————————————————————

namespace cupel::wasm {

namespace {

void push_u32(std::vector<std::byte>& out, std::uint32_t v) {
    do {
        auto b = static_cast<std::byte>(v & 0x7F);
        v >>= 7;
        if (v != 0) b |= std::byte{0x80};
        out.push_back(b);
    } while (v != 0);
}

void push_s32(std::vector<std::byte>& out, std::int32_t v) {
    bool more = true;
    while (more) {
        auto b = static_cast<std::byte>(v & 0x7F);
        v >>= 7;
        const bool sign = (b & std::byte{0x40}) != std::byte{0};
        more = !((v == 0 && !sign) || (v == -1 && sign));
        if (more) b |= std::byte{0x80};
        out.push_back(b);
    }
}

void push_name(std::vector<std::byte>& out, std::string_view s) {
    push_u32(out, static_cast<std::uint32_t>(s.size()));
    for (char c : s) out.push_back(static_cast<std::byte>(static_cast<std::uint8_t>(c)));
}

/// 写入一个 section：id + 长度 + 载荷。载荷为空时不写（规范允许省略）。
void push_section(std::vector<std::byte>& out, std::uint8_t id, const std::vector<std::byte>& body) {
    if (body.empty()) return;
    out.push_back(static_cast<std::byte>(id));
    push_u32(out, static_cast<std::uint32_t>(body.size()));
    out.insert(out.end(), body.begin(), body.end());
}

}  // namespace

auto ModuleBuilder::encode_tables() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(tables_.size()));
    for (const auto& t : tables_) {
        body.push_back(static_cast<std::byte>(t.elem_type));
        body.push_back(std::byte{0x01});  // limits: min + max
        push_u32(body, t.min);
        push_u32(body, t.max);
    }
    return body;
}

auto ModuleBuilder::encode_elems() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(elems_.size()));
    for (const auto& e : elems_) {
        if (e.table_index == 0) {
            // flags=0：active，目标固定是 0 号表（MVP 形态，vtable 走这条）
            push_u32(body, 0);
            body.push_back(static_cast<std::byte>(Op::i32_const));
            push_s32(body, static_cast<std::int32_t>(e.offset));
            body.push_back(static_cast<std::byte>(Op::end));
        } else {
            // flags=2：active + tableidx + elemkind（函数值表等 0 号以外的表）
            push_u32(body, 2);
            push_u32(body, e.table_index);
            body.push_back(static_cast<std::byte>(Op::i32_const));
            push_s32(body, static_cast<std::int32_t>(e.offset));
            body.push_back(static_cast<std::byte>(Op::end));
            body.push_back(std::byte{0x00});  // elemkind = funcref
        }
        push_u32(body, static_cast<std::uint32_t>(e.funcs.size()));
        for (auto f : e.funcs) push_u32(body, f);
    }
    return body;
}

auto ModuleBuilder::encode_types() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(types_.size()));
    for (const auto& t : types_) {
        body.push_back(static_cast<std::byte>(kFuncTypePrefix));
        push_u32(body, static_cast<std::uint32_t>(t.params.size()));
        for (auto p : t.params) body.push_back(static_cast<std::byte>(p));
        push_u32(body, static_cast<std::uint32_t>(t.results.size()));
        for (auto r : t.results) body.push_back(static_cast<std::byte>(r));
    }
    return body;
}

auto ModuleBuilder::encode_imports() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(imports_.size()));
    for (const auto& imp : imports_) {
        push_name(body, imp.module);
        push_name(body, imp.name);
        body.push_back(std::byte{0x00});  // kind = func
        // 类型索引：导入记录里存的是类型副本，这里回查索引
        std::uint32_t type_idx = 0;
        for (std::uint32_t i = 0; i < types_.size(); ++i) {
            if (types_[i] == imp.type) {
                type_idx = i;
                break;
            }
        }
        push_u32(body, type_idx);
    }
    return body;
}

auto ModuleBuilder::encode_functions() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(funcs_.size()));
    for (const auto& f : funcs_) push_u32(body, f.type_index);
    return body;
}

auto ModuleBuilder::encode_memory() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    if (!has_memory_) return body;
    push_u32(body, 1);
    if (shared_) {
        // threads 提案：shared 标志 0x03，且必须声明 max（规范强制）
        body.push_back(std::byte{0x03});
        push_u32(body, memory_min_);
        push_u32(body, memory_max_);
    } else if (memory_max_ != 0) {
        body.push_back(std::byte{0x01});
        push_u32(body, memory_min_);
        push_u32(body, memory_max_);
    } else {
        body.push_back(std::byte{0x00});
        push_u32(body, memory_min_);
    }
    return body;
}

auto ModuleBuilder::encode_globals() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(globals_.size()));
    for (const auto& g : globals_) {
        body.push_back(static_cast<std::byte>(g.type));
        body.push_back(g.mut ? std::byte{0x01} : std::byte{0x00});
        if (g.type == ValType::i64) {
            body.push_back(static_cast<std::byte>(Op::i64_const));
            std::vector<std::byte> tmp;
            std::int64_t v = static_cast<std::int64_t>(g.init);
            bool more = true;
            while (more) {
                auto byte = static_cast<std::uint8_t>(v & 0x7F);
                v >>= 7;
                const bool sign = (byte & 0x40) != 0;
                if ((v == 0 && !sign) || (v == -1 && sign)) more = false;
                else byte |= 0x80;
                tmp.push_back(static_cast<std::byte>(byte));
            }
            body.insert(body.end(), tmp.begin(), tmp.end());
        } else if (g.type == ValType::f64) {
            body.push_back(static_cast<std::byte>(Op::f64_const));
            const auto bits = g.init;
            for (int i = 0; i < 8; ++i) {
                body.push_back(static_cast<std::byte>((bits >> (8 * i)) & 0xFF));
            }
        } else if (g.type == ValType::f32) {
            body.push_back(static_cast<std::byte>(Op::f32_const));
            const auto bits = static_cast<std::uint32_t>(g.init);
            for (int i = 0; i < 4; ++i) {
                body.push_back(static_cast<std::byte>((bits >> (8 * i)) & 0xFF));
            }
        } else {
            body.push_back(static_cast<std::byte>(Op::i32_const));
            push_u32(body, static_cast<std::uint32_t>(g.init));
        }
        body.push_back(static_cast<std::byte>(Op::end));
    }
    return body;
}

auto ModuleBuilder::encode_tags() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(tags_.size()));
    for (const auto& t : tags_) {
        body.push_back(std::byte{0x00});  // attribute：0 = 异常（唯一合法取值）
        push_u32(body, t.type_index);
    }
    return body;
}

auto ModuleBuilder::encode_exports() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(exports_.size()));
    for (const auto& e : exports_) {
        push_name(body, e.name);
        body.push_back(static_cast<std::byte>(e.kind));
        push_u32(body, e.index);
    }
    return body;
}

auto ModuleBuilder::encode_code() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(funcs_.size()));
    for (const auto& f : funcs_) {
        std::vector<std::byte> entry;
        // locals 按"连续同类压缩"
        std::vector<std::pair<std::uint32_t, ValType>> runs;
        for (auto l : f.locals) {
            if (!runs.empty() && runs.back().second == l) ++runs.back().first;
            else runs.emplace_back(1, l);
        }
        push_u32(entry, static_cast<std::uint32_t>(runs.size()));
        for (auto& [count, type] : runs) {
            push_u32(entry, count);
            entry.push_back(static_cast<std::byte>(type));
        }
        entry.insert(entry.end(), f.code.begin(), f.code.end());
        push_u32(body, static_cast<std::uint32_t>(entry.size()));
        body.insert(body.end(), entry.begin(), entry.end());
    }
    return body;
}

auto ModuleBuilder::encode_data() const -> std::vector<std::byte> {
    std::vector<std::byte> body;
    push_u32(body, static_cast<std::uint32_t>(data_.size()));
    for (const auto& d : data_) {
        push_u32(body, 0);  // flags = 0：active，内存 0
        body.push_back(static_cast<std::byte>(Op::i32_const));
        push_u32(body, d.offset);
        body.push_back(static_cast<std::byte>(Op::end));
        push_u32(body, static_cast<std::uint32_t>(d.bytes.size()));
        for (auto b : d.bytes) body.push_back(static_cast<std::byte>(b));
    }
    return body;
}

auto ModuleBuilder::finish() const -> std::vector<std::byte> {
    std::vector<std::byte> out;
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x61});
    out.push_back(std::byte{0x73});
    out.push_back(std::byte{0x6D});
    out.push_back(std::byte{0x01});
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x00});
    out.push_back(std::byte{0x00});

    // 空 section 一律省略：既合法又能让"空模块"恰好是 8 字节（§19 体积基线）。
    if (!types_.empty()) push_section(out, kSectionType, encode_types());
    if (!imports_.empty()) push_section(out, kSectionImport, encode_imports());
    if (!funcs_.empty()) push_section(out, kSectionFunction, encode_functions());
    if (!tables_.empty()) push_section(out, kSectionTable, encode_tables());
    if (has_memory_) push_section(out, kSectionMemory, encode_memory());
    if (!tags_.empty()) push_section(out, kSectionTag, encode_tags());
    if (!globals_.empty()) push_section(out, kSectionGlobal, encode_globals());
    if (!exports_.empty()) push_section(out, kSectionExport, encode_exports());
    if (start_ != 0) {
        std::vector<std::byte> body;
        push_u32(body, start_);
        push_section(out, kSectionStart, body);
    }
    if (!elems_.empty()) push_section(out, kSectionElem, encode_elems());
    // data count 段：有数据段时补上（规范允许；`memory.init`/`data.drop` 时**必需**）。
    // 以前编码器从不发这一段，凡是用 bulk memory 的模块都会被自己的解码器判畸形。
    if (!data_.empty()) {
        std::vector<std::byte> body;
        push_u32(body, static_cast<std::uint32_t>(data_.size()));
        push_section(out, 12, body);
    }
    if (!funcs_.empty()) push_section(out, kSectionCode, encode_code());
    if (!data_.empty()) push_section(out, kSectionData, encode_data());
    for (const auto& [name, payload] : custom_) {
        std::vector<std::byte> body;
        push_name(body, name);
        for (auto b : payload) body.push_back(static_cast<std::byte>(b));
        push_section(out, kSectionCustom, body);
    }
    return out;
}

}  // namespace cupel::wasm

// ————————————————————————————————————————————————————————————————
// 解码实现
// ————————————————————————————————————————————————————————————————

namespace cupel::wasm {

namespace {

/// 规范 §5.2.4：`name` 是 UTF-8 编码的字节序列，**必须**是合法 UTF-8。
/// 拒绝：截断的多字节序列、非续字节、overlong 编码、UTF-16 代理区 (U+D800..U+DFFF)、
/// 以及超出 U+10FFFF 的码点。这些属于"畸形模块"（malformed），必须解码期失败；
/// 以前 `name()` 只做长度拷贝，utf8-*.wast 的 708 条畸形字节串全被当成合法名字。
[[nodiscard]] auto utf8_well_formed(std::span<const std::byte> s) noexcept -> bool {
    std::size_t i = 0;
    while (i < s.size()) {
        const auto b = static_cast<std::uint8_t>(s[i]);
        if (b < 0x80) {
            ++i;
            continue;
        }
        std::size_t cont = 0;
        std::uint32_t cp = 0;
        std::uint32_t min = 0;
        if ((b & 0xE0) == 0xC0) {
            cont = 1;
            cp = b & 0x1Fu;
            min = 0x80;
        } else if ((b & 0xF0) == 0xE0) {
            cont = 2;
            cp = b & 0x0Fu;
            min = 0x800;
        } else if ((b & 0xF8) == 0xF0) {
            cont = 3;
            cp = b & 0x07u;
            min = 0x10000;
        } else {
            return false;  // 0x80..0xBF 起头，或 0xF8..0xFF
        }
        if (i + cont >= s.size()) return false;
        for (std::size_t k = 1; k <= cont; ++k) {
            const auto c = static_cast<std::uint8_t>(s[i + k]);
            if ((c & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (c & 0x3Fu);
        }
        if (cp < min) return false;                        // overlong
        if (cp >= 0xD800u && cp <= 0xDFFFu) return false;  // 代理区
        if (cp > 0x10FFFFu) return false;
        i += cont + 1;
    }
    return true;
}

/// 有符号 LEB128（`bits` = 目标有效位宽 32/33/64）。
///
/// 规范（binary/values.rst）要求：编码**不得超过**最大字节数，且最后一个字节里
/// 超出位宽的"未使用位"必须全是符号位的延伸。以前只检查了"字节数上限 + 提前结束"，
/// 于是 `\80\80\80\80\10`（i32 值 2^32，第 5 字节未使用位非零）这类畸形编码被当成 0
/// 收下——binary-leb128.wast 的 "integer representation too long" / "unused bits"
/// 整组用例都靠这条判定。
[[nodiscard]] auto sleb_ok(std::uint8_t byte, int bits, int index) noexcept -> bool {
    const int used = bits - 7 * index;  // 本字节的有效位数（1..7）
    if (used < 1 || used > 7) return false;
    const auto value_mask = static_cast<std::uint8_t>((1u << used) - 1);
    const auto sign_bit = static_cast<std::uint8_t>(1u << (used - 1));
    const auto unused = static_cast<std::uint8_t>(byte & 0x7F & ~value_mask);
    const auto want = (byte & sign_bit) != 0 ? static_cast<std::uint8_t>(0x7F & ~value_mask)
                                             : std::uint8_t{0};
    return (byte & 0x80) == 0 && unused == want;
}

struct Reader {
    std::span<const std::byte> in;
    std::uint32_t pos{};
    ErrCode err{ErrCode::none};

    [[nodiscard]] auto ok() const noexcept -> bool { return err == ErrCode::none; }
    [[nodiscard]] auto at_end() const noexcept -> bool { return pos >= in.size(); }
    [[nodiscard]] auto remaining() const noexcept -> std::size_t { return in.size() - pos; }

    auto fail(ErrCode c) -> void {
        if (err == ErrCode::none) err = c;
    }

    auto u8() -> std::uint8_t {
        if (pos >= in.size()) {
            fail(ErrCode::wasm_truncated);
            return 0;
        }
        return static_cast<std::uint8_t>(in[pos++]);
    }

    auto u32() -> std::uint32_t {
        std::uint32_t result = 0;
        std::uint32_t shift = 0;
        for (int i = 0; i < 5; ++i) {
            const auto b = u8();
            if (!ok()) return 0;
            // 第 5 个字节只有低 4 位有效（28+4=32），高位（含续位）非零即畸形。
            if (i == 4 && (b & 0xF0) != 0) {
                fail(ErrCode::wasm_bad_section);
                return 0;
            }
            result |= static_cast<std::uint32_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) return result;
            shift += 7;
            if (i == 4) {
                fail(ErrCode::wasm_bad_section);
                return 0;
            }
        }
        return result;
    }

    /// 无符号 LEB128（最多 10 字节）。访存 offset 在 wasm 3.0 二进制里是 u64：
    /// 32 位内存的上限检查交给 validator（"offset out of range" 是 invalid 而非 malformed）。
    auto u64() -> std::uint64_t {
        std::uint64_t result = 0;
        std::uint32_t shift = 0;
        for (int i = 0; i < 10; ++i) {
            const auto b = u8();
            if (!ok()) return 0;
            // 第 10 个字节只有低 1 位有效（63+1=64）。
            if (i == 9 && (b & 0xFE) != 0) {
                fail(ErrCode::wasm_bad_section);
                return 0;
            }
            result |= static_cast<std::uint64_t>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) return result;
            shift += 7;
            if (i == 9) {
                fail(ErrCode::wasm_bad_section);
                return 0;
            }
        }
        return result;
    }

    /// 有符号 LEB128，按位宽校验未使用位（见 sleb_ok）。
    auto sleb(int bits) -> std::int64_t {
        const int max_bytes = (bits + 6) / 7;
        std::uint64_t result = 0;
        std::uint32_t shift = 0;
        std::uint8_t b = 0;
        for (int i = 0; i < max_bytes; ++i) {
            b = u8();
            if (!ok()) return 0;
            if (i == max_bytes - 1 && !sleb_ok(b, bits, i)) {
                fail(ErrCode::wasm_bad_section);
                return 0;
            }
            result |= static_cast<std::uint64_t>(b & 0x7F) << shift;
            shift += 7;
            if ((b & 0x80) == 0) break;
        }
        if (shift < 64 && (b & 0x40) != 0) result |= (~0ull) << shift;
        return static_cast<std::int64_t>(result);
    }

    auto s32() -> std::int32_t { return static_cast<std::int32_t>(sleb(32)); }

    auto s64() -> std::int64_t { return sleb(64); }

    /// 有符号 LEB128，最多 5 字节（33 位有效位）：typed-refs 的堆类型（heap type）在
    /// 二进制里是 s33（binary/types.rst）。
    auto s33() -> std::int64_t { return sleb(33); }

    /// 4/8 字节小端原样读入（浮点常量**必须**走这里）。
    /// 经 `float`/`double` 中转会把 signaling NaN quiet 掉（`0x7f80f1e2` → `0x7fc0f1e2`），
    /// 而 wasm 的 `f32.const`/`f64.const` 语义是按位搬运（spec binary/values.rst：F32/F64 = 4/8 字节）。
    auto f32_bits() -> std::uint32_t {
        std::uint32_t u = 0;
        for (int i = 0; i < 4; ++i) u |= static_cast<std::uint32_t>(u8()) << (8 * i);
        return u;
    }

    auto f64_bits() -> std::uint64_t {
        std::uint64_t u = 0;
        for (int i = 0; i < 8; ++i) u |= static_cast<std::uint64_t>(u8()) << (8 * i);
        return u;
    }

    auto name() -> std::string {
        const auto len = u32();
        if (!ok() || pos + len > in.size()) {
            fail(ErrCode::wasm_truncated);
            return {};
        }
        const auto bytes = in.subspan(pos, len);
        pos += len;
        // 畸形 UTF-8 是**解码期**失败（规范 §5.2.4），不能拖到 validator。
        if (!utf8_well_formed(bytes)) {
            fail(ErrCode::wasm_bad_section);
            return {};
        }
        std::string s;
        s.reserve(len);
        for (std::byte b : bytes) s.push_back(static_cast<char>(static_cast<std::uint8_t>(b)));
        return s;
    }

    auto raw(std::uint32_t n) -> std::vector<std::uint8_t> {
        std::vector<std::uint8_t> out;
        if (pos + n > in.size()) {
            fail(ErrCode::wasm_truncated);
            return out;
        }
        out.reserve(n);
        for (std::uint32_t i = 0; i < n; ++i) {
            out.push_back(static_cast<std::uint8_t>(in[pos++]));
        }
        return out;
    }
};

/// 每条指令的立即数分类（决定解码时读几个字段）。
enum class Imm : std::uint8_t {
    none,
    blocktype,
    label,
    funcidx,
    typeidx_table,
    localidx,
    globalidx,
    memarg,
    memidx,
    const_i32,
    const_i64,
    const_f32,
    const_f64,
    br_table,
    tagidx,  // throw 的 tag 索引
    dataidx,          // data.drop 的数据段索引
    dataidx_memidx,   // memory.init 的（数据段索引, 内存索引）
};

[[nodiscard]] constexpr auto imm_of(Op op) noexcept -> Imm {
    // 原子访存段（0xFE 0x10..0x4E）一律带 memarg；用区间判定，避免漏登记某条窄形态
    // 导致解码器把 align 当成下一条指令吃掉。
    if (atomic_mem_width(op) != 0) return Imm::memarg;
    switch (op) {
        case Op::block:
        case Op::loop:
        case Op::if_: return Imm::blocktype;
        case Op::br:
        case Op::br_if: return Imm::label;
        case Op::br_table: return Imm::br_table;
        case Op::call:
        case Op::return_call: return Imm::funcidx;
        // try_table 的立即数（blocktype + catch 列表）在指令分派处单独解码
        case Op::throw_: return Imm::tagidx;
        case Op::call_indirect:
        case Op::return_call_indirect: return Imm::typeidx_table;
        case Op::local_get:
        case Op::local_set:
        case Op::local_tee: return Imm::localidx;
        case Op::global_get:
        case Op::global_set: return Imm::globalidx;
        case Op::i32_load:
        case Op::i64_load:
        case Op::f32_load:
        case Op::f64_load:
        case Op::i32_load8_s:
        case Op::i32_load8_u:
        case Op::i32_load16_s:
        case Op::i32_load16_u:
        case Op::i64_load8_s:
        case Op::i64_load8_u:
        case Op::i64_load16_s:
        case Op::i64_load16_u:
        case Op::i64_load32_s:
        case Op::i64_load32_u:
        case Op::i32_store:
        case Op::i64_store:
        case Op::f32_store:
        case Op::f64_store:
        case Op::i32_store8:
        case Op::i32_store16:
        case Op::i64_store8:
        case Op::i64_store16:
        case Op::i64_store32:
        case Op::memory_atomic_notify:
        case Op::memory_atomic_wait32:
        case Op::memory_atomic_wait64: return Imm::memarg;
        case Op::memory_size:
        case Op::memory_grow: return Imm::memidx;
        case Op::memory_init: return Imm::dataidx_memidx;
        case Op::data_drop: return Imm::dataidx;
        case Op::i32_const: return Imm::const_i32;
        case Op::i64_const: return Imm::const_i64;
        case Op::f32_const: return Imm::const_f32;
        case Op::f64_const: return Imm::const_f64;
        default: return Imm::none;
    }
}

struct RawInstr {
    Op op{Op::nop};
    std::uint32_t u1{};
    std::uint32_t u2{};
    std::int64_t imm{};
    /// `f32.const` / `f64.const` 的**位型**（低 32 位或全 64 位）。
    /// 不存 float/double：中转会 quiet sNaN，破坏常量语义。
    std::uint64_t fbits{};
    ValType blocktype{ValType::empty};
    /// `br_table` 的标签表（含末尾 default）；其它指令为空。
    std::vector<std::uint32_t> label_table{};
    /// memarg 的 offset 超过了 u32（32 位内存的合法上限）；由 validator 拒绝。
    bool offset_overflow{false};
};

/// 待回填的分支目标：br/br_if 的落点，或 try_table 里 catch 子句的落点。
/// 两者都用"目标结构的 jump_pc"填，所以共用一张表。
struct PendingBr {
    std::uint32_t instr{};        // br 指令下标（is_catch 时无意义）
    std::uint32_t ctrl{};         // 目标 CtrlInfo 下标
    bool is_catch{false};
    std::uint32_t catch_table{};
    std::uint32_t catch_clause{};
};

/// "落点未解析/不合法"哨兵。用于**标签深度越界**的 br/br_if：规范要求这种模块
/// decode 成功、validate 拒绝（`test/core/br.wast:646` "unknown label"），所以解码期
/// 不能直接失败。哨兵值不是任何合法 pc（函数体不可能有 4G 条指令）：
/// 执行期的 `do_br_to` 先按**深度**判越界并 trap，绝不会拿它当 pc 去取指。
/// validate 侧则按 `Instr.b`（原始深度）解析标签，解析不到即拒。
inline constexpr std::uint32_t kUnresolvedJump = 0xFFFF'FFFFu;

struct OpenStruct {
    std::uint32_t ctrl{};
    std::uint32_t start_pc{};
    std::uint32_t else_instr{0xFFFF'FFFFu};
    // try_table 不是标签（不能作 br 目标），但仍需配对 end 并回填 catch 落点。
    bool is_try{false};
    std::uint32_t catch_idx{0};
    // 函数体本身的隐式 label（spec §3.3：进入函数体即压入函数的 label）。
    // 它不是 block/loop/if 指令，闭合它的 `end` 就是函数的收尾 `end`。
    bool is_func{false};
};

/// 在"未闭合结构栈"里按标签深度取目标：try_table 不产生标签，必须跳过。
/// 返回 nullptr 表示深度越界。
[[nodiscard]] auto nth_label(std::vector<OpenStruct>& open, std::uint32_t depth) -> OpenStruct* {
    for (auto it = open.rbegin(); it != open.rend(); ++it) {
        if (it->is_try) continue;
        if (depth == 0) return &*it;
        --depth;
    }
    return nullptr;
}

[[nodiscard]] auto label_count(const std::vector<OpenStruct>& open) noexcept -> std::uint32_t {
    std::uint32_t n = 0;
    for (const auto& o : open) {
        if (!o.is_try) ++n;
    }
    return n;
}

/// 解码一个函数体：局部变量声明 + 指令序列 → 平坦化 code + ctrl 表。
/// `why` 用于回传失败原因（例如非法 memidx），空表示无附加信息。
/// `with_locals=false` 用于复用同一台解码器读**常量表达式**（global 初值）：语法上
/// 它就是一个 `instr* end`，比函数体少一段局部声明。复用而不是另写一台，是为了
/// 不重复 40 多条 opcode 的立即数读法（重复的那份迟早会漏一条，读飞整个 section）。
[[nodiscard]] auto decode_body(Reader& r, Func& f, std::string& why,
                               bool with_locals = true) -> bool {
    if (with_locals) {
        const auto local_run_count = r.u32();
        if (!r.ok()) return false;
        // 先读后物化：规范要求"局部变量总数 ≤ 2^32-1"（§5.5.6），超出即畸形；
        // 而旧实现一边读一边 push_back，`\ff\ff\ff\ff\0f` 这种声明会直接把进程撑爆。
        struct LocalRun {
            std::uint32_t count;
            ValType type;
        };
        std::vector<LocalRun> runs;
        runs.reserve(local_run_count < 1024 ? local_run_count : 1024);
        std::uint64_t total = 0;
        for (std::uint32_t i = 0; i < local_run_count; ++i) {
            const auto count = r.u32();
            const auto t = static_cast<ValType>(r.u8());
            if (!r.ok()) return false;
            total += count;
            if (total > 0xFFFF'FFFFull) {
                why = "too many locals";
                return false;
            }
            runs.push_back({count, t});
        }
        // 资源上限（不是规范约束）：本实现不物化超大局部变量表。合法但过大的模块
        // 由调用方按"驱动资源上限"处理，不在这里假装畸形。
        constexpr std::uint64_t kMaxDecodedLocals = 1ull << 20;
        if (total > kMaxDecodedLocals) {
            why = std::format("局部变量数量 {} 超出本实现资源上限", total);
            return false;
        }
        for (const auto& run : runs) {
            for (std::uint32_t k = 0; k < run.count; ++k) f.locals.push_back(run.type);
        }
    }

    // 参数在前，局部在后（规范：索引空间 = params ++ locals）
    f.local_types_flat = f.type.params;
    for (auto l : f.locals) f.local_types_flat.push_back(l);

    // —— 函数体的隐式 label（spec §3.3 valid/instructions.rst）——
    // 函数体自身就是一个 label：`br 0` 在函数最外层合法（跳到函数末尾 = return），
    // `br_table`/`try_table` 的 catch 深度也把它算作一层。解码期必须压进标签空间，
    // 否则这类分支会被误判成深度越界（E_WASM_0303）。
    // 它恒为 `f.ctrl[0]`（其后结构顺延）；校验器/解释器/反汇编都只按 `Instr.a` 索引
    // `f.ctrl`，所以三处口径天然一致。`lower` 发射的 br 深度只指向它自己发射的
    // block/loop/if——这些都是**内层**标签，相对深度不因最外层多一层而改变，
    // 因此 lower 侧无需改动（详见交付报告）。
    CtrlInfo func_ci{};
    func_ci.kind = CtrlInfo::Kind::block;
    func_ci.arity = static_cast<std::uint32_t>(f.type.results.size());
    func_ci.result = f.type.results.empty() ? ValType::empty : f.type.results[0];
    f.ctrl.push_back(func_ci);

    std::vector<OpenStruct> open;
    OpenStruct func_label{};
    func_label.ctrl = 0;
    func_label.is_func = true;
    open.push_back(func_label);
    std::vector<PendingBr> pending;

    auto emit = [&](Instr ins) -> std::uint32_t {
        f.code.push_back(ins);
        return static_cast<std::uint32_t>(f.code.size() - 1);
    };

    for (;;) {
        const auto byte = r.u8();
        if (!r.ok()) {
            why = std::format("指令流在 pc {} 处截断（{} 个控制结构未闭合）",
                              f.code.size(), open.size());
            return false;
        }
        if (!op_is_known(byte)) {
            why = std::format("未知操作码 0x{:02X}（位于 pc {}）", byte, f.code.size());
            r.fail(ErrCode::wasm_bad_opcode);
            return false;
        }
        auto op = static_cast<Op>(byte);
        if (byte == 0xFC) {
            // 饱和转换前缀：紧跟一个子操作码（§3.3.1.8）。
            const auto sub = r.u8();
            if (!r.ok()) return false;
            switch (sub) {
                case 0x00: op = Op::i32_trunc_sat_f32_s; break;
                case 0x01: op = Op::i32_trunc_sat_f32_u; break;
                case 0x02: op = Op::i32_trunc_sat_f64_s; break;
                case 0x03: op = Op::i32_trunc_sat_f64_u; break;
                case 0x04: op = Op::i64_trunc_sat_f32_s; break;
                case 0x05: op = Op::i64_trunc_sat_f32_u; break;
                case 0x06: op = Op::i64_trunc_sat_f64_s; break;
                case 0x07: op = Op::i64_trunc_sat_f64_u; break;
                case 0x08: op = Op::memory_init; break;
                case 0x09: op = Op::data_drop; break;
                default:
                    why = std::format("未知的 0xFC 子操作码 0x{:02X}（位于 pc {}）", sub,
                                      f.code.size());
                    r.fail(ErrCode::wasm_bad_opcode);
                    return false;
            }
        } else if (byte == 0xFE) {
            // threads 提案的 0xFE 前缀：紧跟一个 u32 LEB 子操作码（§6.4）。
            // 0x10..0x4E **全部**是原子访存，且枚举值就是 0xFE00 | 子操作码——按区间
            // 直接构造，不会出现"加了 opcode 忘记登记解码分支"的漏项（窄形态共 53 条）。
            // 0x00..0x03 是 notify / wait32 / wait64 / fence，单独处理。
            const auto sub = r.u8();
            if (!r.ok()) return false;
            if (sub >= 0x10 && sub <= 0x4E) {
                op = static_cast<Op>(0xFE00u | sub);
            } else {
                switch (sub) {
                    case 0x00: op = Op::memory_atomic_notify; break;
                    case 0x01: op = Op::memory_atomic_wait32; break;
                    case 0x02: op = Op::memory_atomic_wait64; break;
                    case 0x03:
                        // atomic.fence：紧跟一个保留字节（0x00），没有 memarg。
                        op = Op::memory_atomic_fence;
                        (void)r.u8();
                        break;
                    default:
                        why = std::format("未知的 0xFE 子操作码 0x{:02X}（位于 pc {}）", sub,
                                          f.code.size());
                        r.fail(ErrCode::wasm_bad_opcode);
                        return false;
                }
            }
        }
        RawInstr raw{};
        raw.op = op;

        switch (imm_of(op)) {
            case Imm::none: break;
            case Imm::blocktype: {
                const auto bt = r.u8();
                raw.blocktype = (bt == 0x40) ? ValType::empty : static_cast<ValType>(bt);
                break;
            }
            case Imm::label: raw.u1 = r.u32(); break;
            case Imm::funcidx: raw.u1 = r.u32(); break;
            case Imm::typeidx_table:
                raw.u1 = r.u32();
                raw.u2 = r.u32();
                break;
            case Imm::localidx: raw.u1 = r.u32(); break;
            case Imm::globalidx: raw.u1 = r.u32(); break;
            case Imm::memarg: {
                const auto flags = r.u32();
                // wasm 3.0 的 memarg：低 6 位是对齐指数，第 6 位（0x40）表示后面跟 memidx，
                // 更高的位未使用 ⇒ `align=128`（`\80\01`）这类编码是畸形（align.wast:967）。
                if (flags >= 0x80) {
                    r.fail(ErrCode::wasm_bad_section);
                    break;
                }
                raw.u1 = flags & 0x3F;  // align（2 的幂的指数）
                if ((flags & 0x40) != 0) {
                    // 多内存形态：flags 第 6 位置位后跟一个 memidx（binary/instructions.rst）。
                    // 本实现只支持 0 号内存：memidx=0 时等价于单内存形态直接收下；
                    // 非 0 说明这个模块依赖多内存，解码失败退回（不假装支持）。
                    const auto memidx = r.u32();
                    if (!r.ok()) break;
                    if (memidx != 0) {
                        r.fail(ErrCode::wasm_bad_section);
                        break;
                    }
                }
                {
                    // offset 在 wasm 3.0 是 u64；32 位内存要求 < 2^32（校验期判）。
                    const auto off = r.u64();
                    raw.u2 = static_cast<std::uint32_t>(off);
                    raw.offset_overflow = off > 0xFFFF'FFFFull;
                }
                break;
            }
            case Imm::memidx: raw.u1 = r.u32(); break;
            case Imm::dataidx: raw.u1 = r.u32(); break;
            case Imm::dataidx_memidx:
                raw.u1 = r.u32();  // dataidx
                raw.u2 = r.u32();  // memidx
                break;
            case Imm::tagidx: raw.u1 = r.u32(); break;
            case Imm::const_i32: raw.imm = r.s32(); break;
            case Imm::const_i64: raw.imm = r.s64(); break;
            case Imm::const_f32: raw.fbits = r.f32_bits(); break;
            case Imm::const_f64: raw.fbits = r.f64_bits(); break;
            case Imm::br_table: {
                // 标签表进旁路池：Instr.a = 池下标，Instr.b = default 标签。
                const auto n = r.u32();
                if (!r.ok()) return false;
                if (n > 100'000u) {
                    why = std::format("br_table 的标签数 {} 过大（位于 pc {}）", n, f.code.size());
                    r.fail(ErrCode::wasm_bad_opcode);
                    return false;
                }
                raw.label_table.clear();
                raw.label_table.reserve(n + 1u);
                for (std::uint32_t i = 0; i < n; ++i) {
                    raw.label_table.push_back(r.u32());
                    if (!r.ok()) return false;
                }
                raw.label_table.push_back(r.u32());  // default 标签（末尾）
                if (!r.ok()) return false;
                break;
            }
        }
        if (!r.ok()) return false;

        switch (op) {
            case Op::block:
            case Op::loop:
            case Op::if_: {
                CtrlInfo ci{};
                ci.kind = (op == Op::block)    ? CtrlInfo::Kind::block
                          : (op == Op::loop)   ? CtrlInfo::Kind::loop
                                               : CtrlInfo::Kind::if_;
                ci.arity = (raw.blocktype == ValType::empty) ? 0 : 1;
                ci.result = raw.blocktype;
                f.ctrl.push_back(ci);
                const auto ci_index = static_cast<std::uint32_t>(f.ctrl.size() - 1);
                Instr ins{};
                ins.op = op;
                ins.a = ci_index;
                const auto pc = emit(ins);
                if (op == Op::loop) f.ctrl[ci_index].jump_pc = pc + 1;
                open.push_back(OpenStruct{ci_index, pc, 0xFFFF'FFFFu});
                break;
            }
            case Op::throw_ref: {
                Instr ins{};
                ins.op = Op::throw_ref;
                emit(ins);
                break;
            }
            case Op::br_table: {
                // 标签表进旁路池：a = 池下标（供解释器/校验取标签），b = default 标签。
                if (raw.label_table.empty()) {
                    why = std::format("br_table 缺少标签表（位于 pc {}）", f.code.size());
                    r.fail(ErrCode::wasm_bad_opcode);
                    return false;
                }
                const auto pool = static_cast<std::uint32_t>(f.br_tables.size());
                const auto default_label = raw.label_table.back();
                f.br_tables.push_back(raw.label_table);
                Instr ins{};
                ins.op = Op::br_table;
                ins.a = pool;
                ins.b = default_label;
                emit(ins);
                break;
            }
            case Op::throw_: {
                Instr ins{};
                ins.op = Op::throw_;
                ins.a = raw.u1;
                emit(ins);
                break;
            }
            case Op::try_table: {
                const auto bt = r.u8();
                const auto bt_val = (bt == 0x40) ? ValType::empty : static_cast<ValType>(bt);
                if (!r.ok()) return false;
                const auto nclauses = r.u32();
                if (!r.ok()) return false;
                const auto idx = static_cast<std::uint32_t>(f.catches.size());
                CatchTable table{};
                table.clauses.reserve(nclauses);
                for (std::uint32_t i = 0; i < nclauses; ++i) {
                    CatchClause c{};
                    c.kind = static_cast<CatchClause::Kind>(r.u8());
                    switch (c.kind) {
                        case CatchClause::Kind::catch_:
                        case CatchClause::Kind::catch_ref: c.tag = r.u32(); break;
                        case CatchClause::Kind::catch_all:
                        case CatchClause::Kind::catch_all_ref: break;
                        default:
                            why = std::format("未知 catch 子句形态 {}",
                                              static_cast<int>(c.kind));
                            r.fail(ErrCode::wasm_bad_opcode);
                            return false;
                    }
                    c.label_depth = r.u32();
                    if (!r.ok()) return false;
                    if (c.label_depth >= label_count(open)) {
                        why = std::format("try_table 的 catch 标签深度 {} 超出外围标签数 {}",
                                          c.label_depth, label_count(open));
                        r.fail(ErrCode::wasm_bad_section);
                        return false;
                    }
                    c.target_ctrl = nth_label(open, c.label_depth)->ctrl;
                    // catch 的落点与 br 同源：目标结构闭合时才回填。
                    pending.push_back(PendingBr{0, c.target_ctrl, true, idx,
                                                static_cast<std::uint32_t>(i)});
                    table.clauses.push_back(c);
                }
                f.catches.push_back(std::move(table));
                Instr ins{};
                ins.op = Op::try_table;
                ins.a = idx;
                ins.b = (bt_val == ValType::empty) ? 0u : 1u;  // arity，供反汇编与执行
                const auto pc = emit(ins);
                OpenStruct os{};
                os.ctrl = 0xFFFF'FFFFu;
                os.start_pc = pc;
                os.is_try = true;
                os.catch_idx = idx;
                open.push_back(os);
                break;
            }
            case Op::else_: {
                if (open.empty() || open.back().is_try || open.back().is_func) {
                    r.fail(ErrCode::wasm_bad_section);
                    return false;
                }
                auto& top = open.back();
                Instr ins{};
                ins.op = Op::else_;
                const auto pc = emit(ins);
                f.ctrl[top.ctrl].else_pc = pc;
                top.else_instr = pc;
                break;
            }
            case Op::end: {
                const auto pc = static_cast<std::uint32_t>(f.code.size());
                Instr ins{};
                ins.op = Op::end;
                emit(ins);
                if (open.empty()) {
                    // 函数体终结 end（正常流程下函数 label 一定还在 open 里，这里只是兜底）
                    return true;
                }
                auto top = open.back();
                open.pop_back();
                if (top.is_func) {
                    // 函数 label 的落点**就是这条收尾 end 本身**：分支到这里后由解释器的
                    // `end` 收帧（语义等价 return）。不能用 end+1——那已经在函数体之外。
                    auto& fci = f.ctrl[top.ctrl];
                    fci.end_pc = pc;
                    fci.jump_pc = pc;
                    for (auto& p : pending) {
                        if (p.ctrl != top.ctrl) continue;
                        if (p.is_catch) {
                            f.catches[p.catch_table].clauses[p.catch_clause].target_pc = pc;
                        } else {
                            f.code[p.instr].a = pc;
                        }
                    }
                    return true;
                }
                if (top.is_try) {
                    // try_table 的 end：只记录 end_pc。catch 的落点由 pending 在
                    // 目标结构闭合时回填（目标一定在 try_table 之外，此刻尚未闭合）。
                    f.catches[top.catch_idx].end_pc = pc;
                    break;
                }
                auto& ci = f.ctrl[top.ctrl];
                ci.end_pc = pc;
                if (ci.kind != CtrlInfo::Kind::loop) ci.jump_pc = pc + 1;
                if (top.else_instr != 0xFFFF'FFFFu) {
                    f.code[top.else_instr].a = ci.end_pc;  // else → 跳到 end
                }
                for (auto& p : pending) {
                    if (p.ctrl != top.ctrl) continue;
                    if (p.is_catch) {
                        f.catches[p.catch_table].clauses[p.catch_clause].target_pc = ci.jump_pc;
                    } else {
                        f.code[p.instr].a = ci.jump_pc;
                    }
                }
                break;
            }
            case Op::br:
            case Op::br_if: {
                Instr ins{};
                ins.op = op;
                // `Instr.b` 恒为**原始深度**：校验器就是按它解析标签的，写别的会让
                // "未知标签"变得不可判。
                ins.b = raw.u1;
                const auto* target = nth_label(open, raw.u1);
                if (target == nullptr) {
                    // 标签深度越界 ⇒ 非法模块，但**不在解码期失败**：规范要求
                    // "decode 成功、validate 拒绝"（br.wast / br_if.wast 的
                    // "unknown label"）。落点打哨兵，交给 validate 按深度拒绝。
                    ins.a = kUnresolvedJump;
                    emit(ins);
                    break;
                }
                ins.a = 0;  // 待回填
                const auto pc = emit(ins);
                pending.push_back(PendingBr{pc, target->ctrl, false, 0, 0});
                break;
            }
            case Op::call:
            case Op::return_call:
            case Op::local_get:
            case Op::local_set:
            case Op::local_tee:
            case Op::global_get:
            case Op::global_set: {
                Instr ins{};
                ins.op = op;
                ins.a = raw.u1;
                emit(ins);
                break;
            }
            case Op::i32_const: {
                Instr ins{};
                ins.op = op;
                ins.a = f.consts.add_i32(static_cast<std::int32_t>(raw.imm));
                emit(ins);
                break;
            }
            case Op::i64_const: {
                Instr ins{};
                ins.op = op;
                ins.a = f.consts.add_i64(raw.imm);
                emit(ins);
                break;
            }
            case Op::f32_const: {
                Instr ins{};
                ins.op = op;
                // 位型直通：不能经 float 中转（会 quiet sNaN）
                ins.a = f.consts.add_f32_bits(static_cast<std::uint32_t>(raw.fbits));
                emit(ins);
                break;
            }
            case Op::f64_const: {
                Instr ins{};
                ins.op = op;
                ins.a = f.consts.add_f64_bits(raw.fbits);
                emit(ins);
                break;
            }
            case Op::memory_size:
            case Op::memory_grow: {
                // 保留立即数必须为 0：多内存提案未启用，任何非零 memidx 都是非法模块。
                if (raw.u1 != 0) {
                    why = std::format("{} 的 memidx 必须为 0，实际 {}", op_name(op), raw.u1);
                    r.fail(ErrCode::wasm_bad_section);
                    return false;
                }
                Instr ins{};
                ins.op = op;
                emit(ins);
                break;
            }
            case Op::memory_init: {
                // dataidx = 数据段索引，memidx = 目标内存（v0.2 只有 0 号，非 0 由 validate 拒）。
                Instr ins{};
                ins.op = Op::memory_init;
                ins.a = raw.u1;
                ins.b = raw.u2;
                emit(ins);
                break;
            }
            case Op::data_drop: {
                Instr ins{};
                ins.op = Op::data_drop;
                ins.a = raw.u1;
                emit(ins);
                break;
            }
            default: {
                Instr ins{};
                ins.op = op;
                // 双立即数指令必须显式搬进 ins：漏一条就会静默变成 0/0
                //（call_indirect 的 typeidx 曾经因此恒为 0 → 虚派发全部走错签名）。
                switch (imm_of(op)) {
                    case Imm::memarg:
                        ins.a = raw.u2;  // offset
                        ins.b = raw.u1;  // align
                        if (raw.offset_overflow) f.memarg_offset_overflow = true;
                        break;
                    case Imm::typeidx_table:
                        ins.a = raw.u1;  // typeidx
                        ins.b = raw.u2;  // tableidx
                        break;
                    default: break;
                }
                emit(ins);
                break;
            }
        }
    }
}

/// 常量表达式（全局初值 / elem·data 段偏移）：读到配对的收尾 `end` 为止。
///
/// 只把指令**形状**记成 Instr 交给 validate 判（规范要求"decode 成功、validate 拒绝"：
/// global.wast、elem.wast:748-807、data.wast:412-500 的 assert_invalid 都是这个形态，
/// 例如空表达式、两条 i32.const、`nop`、`f32.neg`）。因此这里**不做**类型/元数判断，
/// 但必须认识每条指令的立即数长度——否则会错位读出垃圾字节。
/// 完全不认识的指令（引用类型、控制流等）在解码期就失败：常量表达式里它们本来也非法，
/// 而让未校验的字节流入执行期更危险。
[[nodiscard]] auto decode_const_expr(Reader& r, std::vector<Instr>& out, std::string& why)
    -> bool {
    while (r.ok()) {
        const auto b = r.u8();
        if (!r.ok()) break;
        if (b == static_cast<std::uint8_t>(Op::end)) return true;
        Instr ins{};
        switch (b) {
            case 0x41:  // i32.const
                ins.op = Op::i32_const;
                ins.a = static_cast<std::uint32_t>(r.s64());
                break;
            case 0x42: {  // i64.const
                const auto v = static_cast<std::uint64_t>(r.s64());
                ins.op = Op::i64_const;
                ins.a = static_cast<std::uint32_t>(v & 0xFFFF'FFFFull);
                ins.b = static_cast<std::uint32_t>(v >> 32);
                break;
            }
            case 0x43:  // f32.const
                ins.op = Op::f32_const;
                ins.a = r.f32_bits();
                break;
            case 0x44: {  // f64.const
                const auto v = r.f64_bits();
                ins.op = Op::f64_const;
                ins.a = static_cast<std::uint32_t>(v & 0xFFFF'FFFFull);
                ins.b = static_cast<std::uint32_t>(v >> 32);
                break;
            }
            case 0x23:  // global.get
                ins.op = Op::global_get;
                ins.a = r.u32();
                break;
            case 0x00:  // unreachable
            case 0x01:  // nop
                // 这些指令在常量表达式里**非法**，但按规范 decode 仍要成功、由 validate 拒绝
                //（data.wast:472-494 / elem.wast:791-808 的 "constant expression required"）。
                ins.op = static_cast<Op>(b);
                break;
            default:
                // 0x45..0xC4 是无数值立即数的数值指令（i32.ctz / f32.neg / sign-ext…）：
                // 解码器只需保留 opcode，类型/常量性留给 validate 判。
                if (b >= 0x45 && b <= 0xC4) {
                    ins.op = static_cast<Op>(b);
                } else {
                    why = std::format("常量表达式里出现不支持的指令 0x{:02x}", b);
                    r.fail(ErrCode::wasm_bad_section);
                    return false;
                }
                break;
        }
        out.push_back(ins);
    }
    why = "常量表达式缺少收尾 end";
    return false;
}

/// 段偏移表达式的便捷值：只有"恰好一条 i32.const"时才有静态偏移。
inline void capture_offset(const std::vector<Instr>& expr, std::uint32_t& offset) {
    if (expr.size() == 1 && expr[0].op == Op::i32_const) offset = expr[0].a;
}

/// 全局初值的常量折叠（§3.3.7 的 extended-const 子集）。
///
/// 为什么必须在这里算：`Global::init` 是解释器实例化时**唯一**的取值来源
/// （`globals_[i] = module->globals[i].init`），而以前只有"单条 `t.const` / 单条
/// `global.get`"才填值。于是 `extended-const` 形态（`i32.add/sub/mul` 等多条指令）
/// 虽然**校验合法**、`init` 却恒为 0——第三方二进制直接喂解释器就会读到 0。
///
/// 认的指令集合**严格对齐** `validate` 的 `check_const_expr`：`t.const`、
/// `global.get`（指向**前序**且**不可变**的全局）、`i32`/`i64` 的 `add`/`sub`/`mul`。
/// 出现别的东西、栈形状不对、或最终类型与声明不符时返回 `nullopt`：调用方保留
/// `init` 的 0，模块是否合法仍由 `validate` 判（解码期不判合法性这条口径不变）。
///
/// 整数语义：先按无符号算再截断到目标位宽（wasm 的整数运算是模 2^N 回绕，无 UB；
/// 不能写成 `uint32_t * uint32_t`——那会先提升到 `int`，溢出即 UB）。
[[nodiscard]] auto fold_const_init(const std::vector<Instr>& expr, const ConstPool& consts,
                                  const std::vector<Global>& prior, ValType want)
    -> std::optional<std::uint64_t> {
    struct Slot {
        ValType type{};
        std::uint64_t bits{};
    };
    std::vector<Slot> st{};
    st.reserve(expr.size());
    /// 弹出同类型的两个操作数（a = 左，b = 右）；类型不符/下溢都算折叠失败。
    const auto pop2 = [&st](ValType t, std::uint64_t& a, std::uint64_t& b) -> bool {
        if (st.size() < 2) return false;
        if (st[st.size() - 1].type != t || st[st.size() - 2].type != t) return false;
        b = st.back().bits;
        a = st[st.size() - 2].bits;
        st.pop_back();
        return true;
    };
    for (const auto& ins : expr) {
        switch (ins.op) {
            case Op::i32_const:
                st.push_back({ValType::i32, static_cast<std::uint32_t>(consts.get_i32(ins.a))});
                break;
            case Op::i64_const:
                st.push_back({ValType::i64, static_cast<std::uint64_t>(consts.get_i64(ins.a))});
                break;
            case Op::f32_const: st.push_back({ValType::f32, consts.get_f32_bits(ins.a)}); break;
            case Op::f64_const: st.push_back({ValType::f64, consts.get_f64_bits(ins.a)}); break;
            case Op::global_get:
                // 只读**前序且不可变**的全局（不可变 ⇒ 值已定型）。越界/可变的模块非法，
                // 这里不读、直接放弃折叠——不越界访问是对第三方字节的硬要求。
                if (ins.a >= prior.size() || prior[ins.a].mut) return std::nullopt;
                st.push_back({prior[ins.a].type, prior[ins.a].init});
                break;
            case Op::i32_add:
            case Op::i32_sub:
            case Op::i32_mul: {
                std::uint64_t a = 0;
                std::uint64_t b = 0;
                if (!pop2(ValType::i32, a, b)) return std::nullopt;
                const auto x = static_cast<std::uint64_t>(static_cast<std::uint32_t>(a));
                const auto y = static_cast<std::uint64_t>(static_cast<std::uint32_t>(b));
                const auto r = ins.op == Op::i32_add   ? x + y
                               : ins.op == Op::i32_sub ? x - y
                                                       : x * y;
                // 结果**覆盖**左操作数所在的槽（pop2 只弹掉了右操作数）。
                st.back() = {ValType::i32, static_cast<std::uint32_t>(r)};
                break;
            }
            case Op::i64_add:
            case Op::i64_sub:
            case Op::i64_mul: {
                std::uint64_t a = 0;
                std::uint64_t b = 0;
                if (!pop2(ValType::i64, a, b)) return std::nullopt;
                const auto r = ins.op == Op::i64_add   ? a + b
                               : ins.op == Op::i64_sub ? a - b
                                                       : a * b;
                st.back() = {ValType::i64, r};
                break;
            }
            default: return std::nullopt;  // 非法常量指令（nop / i32.ctz / …）：交给 validate
        }
    }
    if (st.size() != 1 || st.front().type != want) return std::nullopt;
    return st.front().bits;
}

}  // namespace

auto decode(std::span<const std::byte> bytes) -> Result<WasmModule> {
    Reader r{bytes};
    WasmModule mod{};

    if (bytes.size() < 8) {
        return fail<WasmModule>(ErrCode::wasm_truncated, SourcePos{},
                                std::format("模块长度 {} 不足 8 字节", bytes.size()));
    }
    const std::uint8_t magic[4] = {0x00, 0x61, 0x73, 0x6D};
    for (int i = 0; i < 4; ++i) {
        if (static_cast<std::uint8_t>(bytes[i]) != magic[i]) {
            return fail<WasmModule>(ErrCode::wasm_magic_mismatch, SourcePos{}, "魔数不是 \\0asm");
        }
    }
    const std::uint8_t version[4] = {0x01, 0x00, 0x00, 0x00};
    for (int i = 0; i < 4; ++i) {
        if (static_cast<std::uint8_t>(bytes[4 + i]) != version[i]) {
            return fail<WasmModule>(ErrCode::wasm_magic_mismatch, SourcePos{}, "版本不是 1");
        }
    }
    r.pos = 8;

    std::vector<std::uint32_t> pending_func_types;
    std::uint8_t last_section = 0;
    int last_rank = 0;
    bool saw_code = false;
    bool has_data_count = false;
    std::uint32_t data_count = 0;

    while (!r.at_end()) {
        const auto id = r.u8();
        const auto size = r.u32();
        if (!r.ok()) break;
        if (id != kSectionCustom) {
            // 顺序按规范秩判定，而不是 id 数值：tag section（13）排在 global（6）之前。
            const auto rank = section_rank(id);
            // 未知 section id 是畸形（binary.wast 的 "malformed section id"）。
            if (rank == 0) {
                return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                        std::format("malformed section id {}", id));
            }
            if (rank <= last_rank) {
                return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                        std::format("section 顺序非法（id={}）", id));
            }
            last_rank = rank;
            last_section = id;
        }
        if (r.pos + size > r.in.size()) {
            return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                    std::format("section {} 长度越界", id));
        }
        Reader sub{r.in.subspan(r.pos, size)};
        r.pos += size;

        switch (id) {
            case kSectionCustom: {
                // 名字本身必须合法（规范 §5.2.4：name 是 UTF-8）。名字畸形 → 模块畸形。
                const auto cname = sub.name();
                if (!sub.ok()) {
                    return fail<WasmModule>(sub.err, SourcePos{},
                                            "自定义段的名字不是合法 UTF-8");
                }
                // 载荷是**自定义数据**：规范要求解码器忽略它。我们只顺带读自己约定的
                // `cupel.*` 段；读不懂就整段丢掉，绝不能因此把模块判成畸形
                //（否则 `(custom "cupel.gcmap" <任意字节>)` 这种合法模块会被拒）。
                const auto mark_layouts = mod.gc_layouts.size();
                const auto mark_handles = mod.gc_global_handles.size();
                const auto mark_locals = mod.gc_func_locals.size();
                const auto mark_shared = mod.shared_globals.size();
                const auto mark_err_tag = mod.error_tag;
                const auto mark_gc_map = mod.gc_global_map;
                const auto rollback = [&]() {
                    mod.gc_layouts.resize(mark_layouts);
                    mod.gc_global_handles.resize(mark_handles);
                    mod.gc_func_locals.resize(mark_locals);
                    mod.shared_globals.resize(mark_shared);
                    mod.error_tag = mark_err_tag;
                    mod.gc_global_map = mark_gc_map;
                    sub.err = ErrCode::none;
                };
                if (cname == "cupel.threads" && sub.ok()) {
                    const auto n = sub.u32();
                    for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                        mod.shared_globals.push_back(sub.u32());
                    }
                } else if (cname == "cupel.gcmap" && sub.ok()) {
                    const auto n = sub.u32();
                    for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                        const auto nf = sub.u32();
                        std::vector<GcFieldDesc> fields{};
                        for (std::uint32_t j = 0; j < nf && sub.ok(); ++j) {
                            GcFieldDesc f{};
                            f.offset = sub.u32();
                            f.kind = sub.u8();
                            f.depth = sub.u8();
                            fields.push_back(f);
                        }
                        mod.gc_layouts.push_back(std::move(fields));
                    }
                    mod.gc_global_map = sub.u8() != 0;
                    const auto ng = sub.u32();
                    for (std::uint32_t i = 0; i < ng && sub.ok(); ++i) {
                        mod.gc_global_handles.push_back(sub.u32());
                    }
                    const auto nfn = sub.u32();
                    for (std::uint32_t i = 0; i < nfn && sub.ok(); ++i) {
                        GcFuncLocals fl{};
                        fl.func_index = sub.u32();
                        const auto ns = sub.u32();
                        for (std::uint32_t k = 0; k < ns && sub.ok(); ++k) {
                            fl.slots.push_back(sub.u32());
                        }
                        mod.gc_func_locals.push_back(std::move(fl));
                    }
                } else if (cname == "cupel.err" && sub.ok()) {
                    // §9.4：`std::error` 的 tag 下标（`throw`/`catch` 的匹配键）。
                    mod.error_tag = sub.u32();
                } else if (cname == "cupel.names" && sub.ok()) {
                    const auto n = sub.u32();
                    for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                        const auto idx = sub.u32();
                        const auto nm = sub.name();
                        if (!sub.ok()) break;
                        if (mod.func_names.size() <= idx) mod.func_names.resize(idx + 1);
                        mod.func_names[idx] = std::string{nm};
                    }
                }
                if (!sub.ok()) rollback();
                break;
            }
            case kSectionType: {
                const auto n = sub.u32();
                // 一个 valtype。typed-refs（GC 提案）的 `(ref null ht)` / `(ref ht)` 是
                // 0x63/0x64 + s33 堆类型；本实现的类型系统只表示 i32/i64/f32/f64/exnref，
                // 无法如实表示引用类型，因此先按 i32 占位，并把堆类型索引记到模块上，
                // 由 validator 按"类型索引必须存在"判（binary.wast:1237 的 "unknown type"）。
                // 这里必须**消耗掉 s33**，否则后续 `结果个数` 会从堆类型的 LEB 中间读起，
                // 把 2^31 当成结果个数（旧实现因此在 typ 段里空转到 2GB）。
                const auto read_valtype = [&sub, &mod](ValType& out) -> bool {
                    const auto b = sub.u8();
                    if (!sub.ok()) return false;
                    if (b == 0x63 || b == 0x64) {  // (ref null ht) / (ref ht)
                        // 堆类型要么是单字节的抽象类型（负值），要么是"正整数"形式的类型
                        // 索引（binary/types.rst）。多字节编码出来的负值两者都不是 → 畸形
                        //（binary.wast:1246 的 "integer representation"）。
                        const bool multi_byte = sub.pos < sub.in.size() &&
                                                (static_cast<std::uint8_t>(sub.in[sub.pos]) & 0x80) != 0;
                        const auto ht = sub.s33();
                        if (!sub.ok()) return false;
                        if (multi_byte && ht < 0) {
                            sub.fail(ErrCode::wasm_bad_section);
                            return false;
                        }
                        mod.typed_ref_heap_types.push_back(
                            ht >= 0 ? static_cast<std::uint32_t>(ht) : WasmModule::kAbstractHeapType);
                        out = ValType::i32;
                        return true;
                    }
                    out = static_cast<ValType>(b);
                    return true;
                };
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    const auto prefix = sub.u8();
                    if (prefix != kFuncTypePrefix) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "只支持 0x60 functype");
                    }
                    FuncType ft{};
                    const auto pc = sub.u32();
                    for (std::uint32_t k = 0; k < pc && sub.ok(); ++k) {
                        ValType v{};
                        if (!read_valtype(v)) {
                            return fail<WasmModule>(ErrCode::wasm_truncated, SourcePos{},
                                                    "type 段的参数类型读取失败");
                        }
                        ft.params.push_back(v);
                    }
                    const auto rc = sub.u32();
                    for (std::uint32_t k = 0; k < rc && sub.ok(); ++k) {
                        ValType v{};
                        if (!read_valtype(v)) {
                            return fail<WasmModule>(ErrCode::wasm_truncated, SourcePos{},
                                                    "type 段的结果类型读取失败");
                        }
                        ft.results.push_back(v);
                    }
                    if (!sub.ok()) break;
                    mod.types.push_back(std::move(ft));
                }
                break;
            }
            case kSectionImport: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    Import imp{};
                    imp.module = sub.name();
                    imp.name = sub.name();
                    const auto kind = sub.u8();
                    if (kind != 0x00) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "v0.1 只支持函数导入");
                    }
                    const auto type_idx = sub.u32();
                    if (type_idx >= mod.types.size()) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "导入的类型索引越界");
                    }
                    imp.type = mod.types[type_idx];
                    mod.imports.push_back(std::move(imp));
                }
                break;
            }
            case kSectionFunction: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) pending_func_types.push_back(sub.u32());
                break;
            }
            case kSectionTable: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    Table t{};
                    t.elem_type = static_cast<ValType>(sub.u8());
                    if (t.elem_type != ValType::funcref) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "v0.1 的表只支持 funcref");
                    }
                    const auto flags = sub.u8();
                    // 表 limits 的 flag 只有 0x00/0x01 两种（单字节，不是 LEB128）。
                    if (flags > 0x01) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "malformed limits flags（table）");
                    }
                    t.min = sub.u32();
                    t.max = (flags == 0x01) ? sub.u32() : t.min;
                    mod.tables.push_back(t);
                }
                break;
            }
            case kSectionElem: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    // flags 低 3 位：bit0 = passive/declarative 形态，bit1 = 显式 tableidx。
                    //   0 = active, table 0       1 = passive
                    //   2 = active + tableidx     3 = declarative
                    //   4..7 = 表达式形态（元素是常量表达式而不是 funcidx）——v0.2 不支持。
                    ElemSegment e{};
                    const auto elem_flags = sub.u32();
                    if (elem_flags > 3) {
                        return fail<WasmModule>(
                            ErrCode::wasm_bad_section, SourcePos{},
                            std::format("不支持的 elem 段形态 flags={}（表达式形态未实现）",
                                        elem_flags));
                    }
                    e.passive = elem_flags == 1;
                    e.declarative = elem_flags == 3;
                    if (elem_flags == 2) {
                        e.table_index = sub.u32();
                    }  // 其余形态的目标表固定是 0（passive/declarative 根本不写表）
                    std::string why{};
                    if (!e.passive && !e.declarative) {
                        if (!decode_const_expr(sub, e.offset_expr, why)) {
                            return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{}, why);
                        }
                        capture_offset(e.offset_expr, e.offset);
                    }
                    // elemkind 紧跟在偏移表达式之后（flags 1/2/3 才有）。
                    if (elem_flags == 1 || elem_flags == 2 || elem_flags == 3) {
                        if (sub.u8() != 0x00) {
                            return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                    "elemkind 只支持 funcref(0)");
                        }
                    }
                    const auto cnt = sub.u32();
                    for (std::uint32_t k = 0; k < cnt && sub.ok(); ++k) {
                        e.funcs.push_back(sub.u32());
                    }
                    mod.elems.push_back(std::move(e));
                }
                break;
            }
            case kSectionMemory: {
                const auto n = sub.u32();
                if (n > 1) {
                    return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                            "v0.1 只支持 1 个内存");
                }
                if (n == 1) {
                    const auto flags = sub.u8();
                    // memory limits 的单字节 flag 只有 0x00/0x01（有/无上限）与 0x03
                    // （shared + 上限）；0x02（shared 无上限）与其余值是畸形。
                    if (flags != 0x00 && flags != 0x01 && flags != 0x03) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "malformed limits flags（memory）");
                    }
                    mod.memory_min_pages = sub.u32();
                    // bit0 = 声明了上限。必须单独记：`(memory 1 0)` 是"上限为 0"的
                    // 非法内存，与"没有上限"（memory_max_pages 保持 0）不是一回事。
                    mod.memory_has_max = (flags == 0x01 || flags == 0x03);
                    if (mod.memory_has_max) mod.memory_max_pages = sub.u32();
                    mod.shared_memory = (flags == 0x03);
                    mod.has_memory = true;
                }
                break;
            }
            case kSectionTag: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    const auto attr = sub.u8();
                    if (attr != 0x00) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "tag 的 attribute 必须为 0");
                    }
                    const auto type_idx = sub.u32();
                    if (type_idx >= mod.types.size()) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "tag 的类型索引越界");
                    }
                    TagType t{};
                    t.type_index = type_idx;
                    t.type = mod.types[type_idx];
                    if (!t.type.results.empty()) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "tag 的类型必须无结果");
                    }
                    mod.tags.push_back(std::move(t));
                }
                break;
            }
            case kSectionGlobal: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    Global g{};
                    g.type = static_cast<ValType>(sub.u8());
                    // 可变性是单字节 0x00/0x01，别的值都是畸形（global.wast:414/426）。
                    const auto mut_byte = sub.u8();
                    if (mut_byte != 0x00 && mut_byte != 0x01) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "malformed mutability");
                    }
                    g.mut = mut_byte != 0;
                    if (!sub.ok()) return fail<WasmModule>(ErrCode::wasm_truncated, SourcePos{},
                                                           "global 段被截断");
                    // —— 初值表达式（`instr* end`，spec §3.3.7 常量表达式）——
                    // 形态与函数体相同，直接复用函数体解码器（少读一段局部声明）。
                    // **解码期不判合法性**：只把平坦化后的指令序列存进 Global，
                    // 由 validate 判"是不是常量表达式/类型对不对/global.get 指向谁"。
                    // 规范明确要求这类模块 decode 成功、validate 拒绝
                    //（test/core/global.wast:298-341 的 assert_invalid）。
                    Func iexpr{};
                    iexpr.type = FuncType{{}, {g.type}};
                    std::string why{};
                    if (!decode_body(sub, iexpr, why, /*with_locals=*/false)) {
                        return fail<WasmModule>(
                            ErrCode::wasm_bad_opcode, SourcePos{},
                            why.empty() ? std::string{"global 初值表达式解码失败"} : why);
                    }
                    // 去掉收尾 `end`：它不是表达式的一部分。
                    if (!iexpr.code.empty() && iexpr.code.back().op == Op::end) {
                        iexpr.code.pop_back();
                    }
                    g.init_expr = std::move(iexpr.code);
                    // 常量折叠：把初值**求值**成一个值写进 `init`（解释器只读 `init`）。
                    // 覆盖 `t.const`、`global.get`（前序不可变）与 extended-const 的
                    // i32/i64 add·sub·mul；折不出来就保留 0，模块合法性交给 validate。
                    // `init_expr` 原样保留给诊断/反汇编。
                    if (auto v =
                            fold_const_init(g.init_expr, iexpr.consts, mod.globals, g.type)) {
                        g.init = *v;
                    }
                    mod.globals.push_back(std::move(g));
                }
                break;
            }
            case kSectionExport: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    Export e{};
                    e.name = sub.name();
                    e.kind = static_cast<ExternKind>(sub.u8());
                    e.index = sub.u32();
                    mod.exports.push_back(std::move(e));
                }
                break;
            }
            case kSectionStart: (void)sub.u32(); break;
            case 12: {  // data count 段
                data_count = sub.u32();
                has_data_count = true;
                break;
            }
            case kSectionCode: {
                saw_code = true;
                const auto n = sub.u32();
                if (n != pending_func_types.size()) {
                    return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                            "code 段条数与 function 段不一致");
                }
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    const auto body_size = sub.u32();
                    if (sub.pos + body_size > sub.in.size()) {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                "函数体长度越界");
                    }
                    Reader body{sub.in.subspan(sub.pos, body_size)};
                    sub.pos += body_size;
                    Func f{};
                    f.type_index = pending_func_types[i];
                    // type 索引越界是**校验期**约束（§3.3.2 "unknown type"），不是格式错误：
                    // 与 memarg offset、data 段 memory 下标同口径——解码器只保留原始索引，
                    // 由 validate 拒绝（func_ptrs.wast:48/49 的 assert_invalid 依赖这一点）。
                    // 这里用空签名继续解函数体：越界模块进不了解释器，body 内容无关紧要。
                    if (f.type_index < mod.types.size()) f.type = mod.types[f.type_index];
                    std::string why{};
                    if (!decode_body(body, f, why)) {
                        return fail<WasmModule>(ErrCode::wasm_bad_opcode, SourcePos{},
                                                why.empty() ? std::string{"函数体解码失败"}
                                                            : why);
                    }
                    mod.funcs.push_back(std::move(f));
                }
                break;
            }
            case kSectionData: {
                const auto n = sub.u32();
                for (std::uint32_t i = 0; i < n && sub.ok(); ++i) {
                    // flags：0 = active + 0 号内存，1 = passive，2 = active + memoryidx。
                    // 语义（是否越界 / 目标内存是否存在）交给 validate 判：
                    // data.wast:336-409 要求 decode 成功、validate 拒绝。
                    const auto flags = sub.u32();
                    DataSegment d{};
                    std::string why{};
                    if (flags == 0 || flags == 2) {
                        if (flags == 2) d.memory_index = sub.u32();
                        if (!decode_const_expr(sub, d.offset_expr, why)) {
                            return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{}, why);
                        }
                        capture_offset(d.offset_expr, d.offset);
                    } else if (flags == 1) {
                        d.passive = true;
                    } else {
                        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                                std::format("不支持的 data 段形态 flags={}",
                                                            flags));
                    }
                    const auto len = sub.u32();
                    d.bytes = sub.raw(len);
                    mod.data.push_back(std::move(d));
                }
                break;
            }
            default: break;  // 自定义节等
        }
        // 段内解析出错必须让整个 decode 失败：以前这里只 `break` 出循环，
        // 段里的截断/非法编码被静默丢掉，畸形模块照样"解码成功"（binary.wast 的
        // truncated/invalid 用例、utf8-custom-section-id 的非法自定义段名全靠这条）。
        if (!sub.ok()) {
            return fail<WasmModule>(sub.err, SourcePos{}, "段内字节流解析失败");
        }
        // 非自定义段的载荷必须被完整消费：这样"条数与内容不一致"的畸形段（type/global/
        // data 段声明 N 条却塞了 N+1 条）才会在解码期被拒。
        if (id != kSectionCustom && sub.remaining() != 0) {
            return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                    std::format("section {} 的载荷没有被完整消费（剩余 {} 字节）",
                                                id, sub.remaining()));
        }
    }

    // 函数段声明了函数却没有 code 段（或者 code 段条数不符）都是畸形。
    if (!pending_func_types.empty() && !saw_code) {
        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                "function 段声明了函数但缺少 code 段");
    }
    // data count 段必须与 data 段的实际条数一致（含"有 count 段但没有 data 段"）。
    if (has_data_count && data_count != mod.data.size()) {
        return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                std::format("data count 段声明 {} 条，data 段实际 {} 条",
                                            data_count, mod.data.size()));
    }
    // `memory.init` / `data.drop` 一旦出现就必须有 data count 段（binary.wast:302/325
    // 的 "data count section required"）。
    if (!has_data_count) {
        for (const auto& f : mod.funcs) {
            for (const auto& ins : f.code) {
                if (ins.op == Op::memory_init || ins.op == Op::data_drop) {
                    return fail<WasmModule>(ErrCode::wasm_bad_section, SourcePos{},
                                            "data count section required");
                }
            }
        }
    }

    if (!r.ok()) {
        return fail<WasmModule>(r.err, SourcePos{}, "字节流解析失败");
    }
    return mod;
}

auto disassemble(const WasmModule& module) -> std::string {
    std::string out;
    out += "(module\n";
    for (std::uint32_t i = 0; i < module.types.size(); ++i) {
        out += std::format("  (type $t{} {})\n", i, module.types[i].to_string());
    }
    for (std::uint32_t i = 0; i < module.imports.size(); ++i) {
        const auto& imp = module.imports[i];
        out += std::format("  (import \"{}\" \"{}\" (func ${} {}))\n", imp.module, imp.name, i,
                           imp.type.to_string());
    }
    if (module.has_memory) {
        out += std::format("  (memory {} {})\n", module.memory_min_pages, module.memory_max_pages);
    }
    for (std::uint32_t i = 0; i < module.tags.size(); ++i) {
        out += std::format("  (tag $e{} {})\n", i, module.tags[i].type.to_string());
    }
    for (const auto& g : module.globals) {
        out += std::format("  (global {} (mut {}) (i32.const {}))\n", g.mut ? "true" : "false",
                           valtype_name(g.type),
                           static_cast<std::int32_t>(static_cast<std::uint32_t>(g.init)));
    }
    // 表/元素段：方法表的"槽 → 函数"映射，虚派发出问题时第一个要看的东西。
    for (std::uint32_t i = 0; i < module.tables.size(); ++i) {
        const auto& t = module.tables[i];
        out += std::format("  (table ${} {} {} funcref)\n", i, t.min, t.max);
    }
    for (const auto& e : module.elems) {
        out += std::format("  (elem (i32.const {})", e.offset);
        for (auto f : e.funcs) out += std::format(" ${}", f);
        out += ")\n";
    }
    for (std::uint32_t i = 0; i < module.funcs.size(); ++i) {
        const auto& f = module.funcs[i];
        out += std::format("  (func ${} (type $t{})", i + module.imports.size(), f.type_index);
        for (const auto& l : f.locals) out += std::format(" (local {})", valtype_name(l));
        out += '\n';
        int indent = 2;
        for (std::uint32_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& ins = f.code[pc];
            if (ins.op == Op::end || ins.op == Op::else_) indent = indent > 0 ? indent - 1 : 0;
            out += std::string(static_cast<std::size_t>(indent * 2), ' ');
            out += std::format("{}", op_name(ins.op));
            switch (ins.op) {
                case Op::i32_const:
                    out += std::format(" {}", f.consts.get_i32(ins.a));
                    break;
                case Op::i64_const:
                    out += std::format(" {}", f.consts.get_i64(ins.a));
                    break;
                case Op::f32_const:
                    out += std::format(" {}", f.consts.get_f32(ins.a));
                    break;
                case Op::f64_const:
                    out += std::format(" {}", f.consts.get_f64(ins.a));
                    break;
                case Op::call:
                case Op::return_call:
                case Op::local_get:
                case Op::local_set:
                case Op::local_tee:
                case Op::global_get:
                case Op::global_set:
                    out += std::format(" ${}", ins.a);
                    break;
                case Op::br:
                case Op::br_if:
                    out += std::format(" @{}(pop {})", ins.a, ins.b);
                    break;
                case Op::block:
                case Op::loop:
                case Op::if_:
                    out += std::format(" (result {})", f.ctrl[ins.a].arity ? "value" : "()");
                    break;
                case Op::throw_:
                    out += std::format(" $e{}", ins.a);
                    break;
                case Op::call_indirect:
                case Op::return_call_indirect:
                    out += std::format(" (type $t{}) (table {})", ins.a, ins.b);
                    break;
                // 访存指令必须打印静态偏移：降级期的"字段错位"类 bug 全靠它定位
                //（对象头 vptr 与首个成员抢 offset 0 就是典型）。
                case Op::i32_load:
                case Op::i64_load:
                case Op::f32_load:
                case Op::f64_load:
                case Op::i32_load8_s:
                case Op::i32_load8_u:
                case Op::i32_load16_s:
                case Op::i32_load16_u:
                case Op::i64_load8_s:
                case Op::i64_load8_u:
                case Op::i64_load16_s:
                case Op::i64_load16_u:
                case Op::i64_load32_s:
                case Op::i64_load32_u:
                case Op::i32_store:
                case Op::i64_store:
                case Op::f32_store:
                case Op::f64_store:
                case Op::i32_store8:
                case Op::i32_store16:
                case Op::i64_store8:
                case Op::i64_store16:
                case Op::i64_store32:
                    if (ins.a != 0) out += std::format(" offset={}", ins.a);
                    break;
                case Op::try_table: {
                    out += ins.b != 0 ? " (result value)" : "";
                    const auto& table = f.catches[ins.a];
                    for (const auto& c : table.clauses) {
                        switch (c.kind) {
                            case wasm::CatchClause::Kind::catch_:
                                out += std::format(" (catch $e{} @{})", c.tag, c.label_depth);
                                break;
                            case wasm::CatchClause::Kind::catch_ref:
                                out += std::format(" (catch_ref $e{} @{})", c.tag, c.label_depth);
                                break;
                            case wasm::CatchClause::Kind::catch_all:
                                out += std::format(" (catch_all @{})", c.label_depth);
                                break;
                            case wasm::CatchClause::Kind::catch_all_ref:
                                out += std::format(" (catch_all_ref @{})", c.label_depth);
                                break;
                        }
                    }
                    break;
                }
                default:
                    // 原子访存同样打印静态偏移（调试时与普通 load/store 一致）。
                    if (atomic_mem_width(ins.op) != 0 && ins.a != 0) {
                        out += std::format(" offset={}", ins.a);
                    }
                    break;
            }
            out += '\n';
            if (ins.op == Op::block || ins.op == Op::loop || ins.op == Op::if_ ||
                ins.op == Op::else_ || ins.op == Op::try_table) {
                ++indent;
            }
        }
        out += "  )\n";
    }
    for (const auto& e : module.exports) {
        out += std::format("  (export \"{}\" ({} {}))\n", e.name,
                           e.kind == ExternKind::func ? "func" : "?", e.index);
    }
    for (const auto& d : module.data) {
        // 前 32 字节按小端 u32 打印：方法表就在数据段头部，虚派发错位时靠它对数。
        out += std::format("  (data (i32.const {}) \"{} bytes\"", d.offset, d.bytes.size());
        // 只有存在方法表（= 动态派发）时才把数据段头部按 u32 打出来：
        // 普通模块的头部就是字符串池，打了只是噪声，还会把 golden 快照全部搅动。
        const auto words = module.tables.empty() ? std::size_t{0}
                                                 : std::min<std::size_t>(8, d.bytes.size() / 4);
        for (std::size_t w = 0; w < words; ++w) {
            std::uint32_t v = 0;
            for (std::size_t b = 0; b < 4; ++b) {
                v |= static_cast<std::uint32_t>(
                         static_cast<std::uint8_t>(d.bytes[w * 4 + b]))
                     << (8 * b);
            }
            out += std::format(" {}", v);
        }
        out += ")\n";
    }
    out += ")\n";
    return out;
}

}  // namespace cupel::wasm
