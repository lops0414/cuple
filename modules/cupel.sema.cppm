// cupel.sema —— 语义分析：名字解析、类型推导/检查、unsafe 隔离、参数修饰符检查。
// 输出「节点 → 符号」映射供 lowering 直接使用（lowering 不再重做作用域逻辑）。
export module cupel.sema;

import std;
import cupel.core;
import cupel.syntax;
import cupel.wasm;

export namespace cupel::sema {

/// 名字解析结果类别。
enum class SymKind : std::uint8_t {
    none = 0,
    local,    // 参数/局部变量 → index 是帧内槽号
    func,     // 用户函数 → index 是函数声明的 NodeId（wasm 索引在 lowering 分配）
    builtin,  // 内建（std::println 等）→ index 是 Builtin 枚举值
    global,   // 模块级变量（v0.1 用 wasm global 承载）
};

struct Symbol {
    SymKind kind{SymKind::none};
    std::uint32_t index{0};
};

/// 内建函数表（v0.1 只有输出与少量数学函数；其余在 stdlib 里程碑接入）。
enum class Builtin : std::uint8_t {
    none = 0,
    println,
    print,
    sqrt_f64,
};

/// 一个被编译函数的元信息（lowering 据此建帧）。
struct FuncInfo {
    cupel::syntax::NodeId decl{};
    std::uint32_t function_index{0};      // wasm 函数索引
    std::uint32_t param_count{0};
    std::uint32_t local_count{0};          // 含参数的总槽数
    cupel::syntax::TypeId return_type{};
    std::vector<cupel::wasm::ValType> slot_types{};  // 槽号 → wasm 类型
    std::vector<cupel::syntax::TypeId> slot_ast_types{};
};

/// 语义分析产物。
struct SemaResult {
    std::vector<Symbol> symbols{};        // 按 NodeId 索引
    std::vector<FuncInfo> funcs{};
    std::vector<Diagnostic> diagnostics{};
    bool has_main{false};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 分析整棵 AST（就地写入 node.type，并返回符号表）。
[[nodiscard]] auto analyze(cupel::syntax::Ast& ast, const cupel::SourceFile* src = nullptr)
    -> SemaResult;

/// 类型工具：是否数值、是否整数、wasm 映射、名字。
[[nodiscard]] auto is_numeric(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto is_integer(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto is_float(const cupel::syntax::TypeRef& t) noexcept -> bool;
[[nodiscard]] auto to_valtype(const cupel::syntax::TypeRef& t) noexcept -> cupel::wasm::ValType;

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

auto to_valtype(const TypeRef& t) noexcept -> cupel::wasm::ValType {
    using V = cupel::wasm::ValType;
    switch (t.prim) {
        case Prim::float32: return V::f32;
        case Prim::float64: return V::f64;
        case Prim::int64:
        case Prim::uint64: return V::i64;
        default: return V::i32;  // 其余整数/bool/char/指针/string/void 都用 i32 承载
    }
}

namespace {

constexpr TypeId kInvalidTypeId = 0;

struct SlotBinding {
    std::uint32_t slot{};
    TypeId type{};
    bool is_param{};
};

class Analyzer {
public:
    explicit Analyzer(Ast& ast) : ast_(ast) {
        result_.symbols.assign(ast.node_count(), Symbol{});
    }

    [[nodiscard]] auto run() -> SemaResult {
        collect_functions();
        check_main();
        for (auto fn : func_order_) analyze_function(fn);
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

    [[nodiscard]] auto tname(TypeId id) -> std::string {
        auto t = ast_.type(id);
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
            case Prim::pointer: return "*" + tname(t.pointee);
            case Prim::type_: return "type";
            case Prim::invalid: break;
        }
        return "<invalid>";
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

    auto declare(std::uint32_t name, TypeId type, bool is_param, NodeId decl) -> std::uint32_t {
        auto& scope = scopes_.back();
        if (scope.names.contains(name)) {
            error_at(ErrCode::sema_duplicate_symbol, decl,
                     std::format("同一作用域内重复声明 '{}'", ast_.name_text(name)));
        }
        const auto slot = static_cast<std::uint32_t>(current_func_->slot_types.size());
        current_func_->slot_types.push_back(to_valtype(ast_.type(type)));
        current_func_->slot_ast_types.push_back(type);
        current_func_->local_count = static_cast<std::uint32_t>(current_func_->slot_types.size());
        scope.names.emplace(name, SlotBinding{slot, type, is_param});
        result_.symbols[decl] = Symbol{SymKind::local, slot};
        return slot;
    }

    // —— 预扫描：所有函数声明（支持前向引用与递归）——
    void collect_functions() {
        collect_functions_in(ast_.root());
    }

    /// 深度优先遍历整棵树：局部函数也必须在全局符号表里（cpp2 里函数声明是静态的）。
    void collect_functions_in(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::func_decl) {
                const auto name = ast_.node(c).a;
                if (functions_.contains(name)) {
                    error_at(ErrCode::sema_duplicate_symbol, c,
                             std::format("函数 '{}' 重复定义", ast_.name_text(name)));
                } else {
                    functions_.emplace(name, c);
                    func_order_.push_back(c);
                }
            }
            collect_functions_in(c);
        }
    }

    void check_main() {
        for (auto& [name, decl] : functions_) {
            if (ast_.name_text(name) != "main") continue;
            result_.has_main = true;
            const auto ret = ast_.node(decl).b;
            auto ret_ref = ast_.type(ret);
            if (ret_ref.prim != Prim::int32 && ret_ref.prim != Prim::void_) {
                error_at(ErrCode::sema_bad_main, decl,
                         "main 的返回类型必须是 int（或 void）");
            }
            for (auto c : ast_.children(decl)) {
                if (ast_.node(c).kind == NodeKind::param) {
                    error_at(ErrCode::sema_bad_main, c, "main 不应带参数");
                }
            }
        }
    }

    void analyze_function(NodeId fn) {
        FuncInfo info{};
        info.decl = fn;
        info.return_type = ast_.node(fn).b;
        result_.funcs.push_back(std::move(info));
        current_func_ = &result_.funcs.back();
        current_return_ = ast_.node(fn).b;

        scopes_.clear();
        scopes_.emplace_back();  // 参数作用域
        for (auto c : ast_.children(fn)) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            const auto ptype = ast_.node(c).b;
            if (ptype == kInvalidTypeId) {
                error_at(ErrCode::sema_type_mismatch, c, "参数缺少类型");
                continue;
            }
            ++current_func_->param_count;
            // v0.1 只实现 in / move 两种传参语义（§2.1 传参表；§15.4 差异登记）。
            // inout / out 的"写回"在标准 wasm 1.0 里没有低成本实现（需要多值返回或
            // 局部变量内存化），静默接受只会让调用点拿到"调用成功、值没写回"的坏程序。
            switch (ast_.node(c).pass) {
                case Pass::in:
                case Pass::move_:
                    break;
                case Pass::inout:
                    error_at(ErrCode::low_unsupported, c,
                             "inout 写回语义在 v0.1 子集中尚未实现（v0.2 随多值返回交付）；"
                             "暂用返回值替代");
                    break;
                case Pass::out:
                    error_at(ErrCode::low_unsupported, c,
                             "out 参数在 v0.1 子集中尚未实现（用返回值替代）");
                    break;
                case Pass::forward:
                    error_at(ErrCode::low_unsupported, c,
                             "forward 参数在 v0.1 子集中尚未实现（用 in 替代）");
                    break;
                case Pass::copy:
                    error_at(ErrCode::low_unsupported, c,
                             "copy 参数在 v0.1 子集中尚未实现（用 in 替代）");
                    break;
            }
            declare(ast_.node(c).a, ptype, true, c);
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
            if (ret.prim != Prim::void_) {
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
        current_func_ = nullptr;
        scopes_.clear();
    }

    /// 是否允许隐式转换。规则（§2.2）：同类型恒可；数值之间允许宽度变化；
    /// **浮点 → 整数禁止**（会静默丢小数，必须显式转换）。
    [[nodiscard]] auto assignable(TypeId to, TypeId from) -> bool {
        if (to == from) return true;
        const auto t = ast_.type(to);
        const auto f = ast_.type(from);
        if (!is_numeric(t) || !is_numeric(f)) return false;
        if (is_float(f) && is_integer(t)) return false;
        return true;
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
                const auto name = n.a;
                TypeId declared = n.b;
                NodeId init = ast_.node(s).first_child;
                TypeId init_type = kInvalidTypeId;
                if (init != kNoNode) init_type = analyze_expr(init, kInvalidTypeId);
                if ((n.flags & 1u) != 0 || declared == kInvalidTypeId) {
                    if (init_type == kInvalidTypeId) {
                        error_at(ErrCode::sema_type_mismatch, s,
                                 std::format("'{}' 缺少类型且无法从初始化器推导", ast_.name_text(name)));
                        declared = t_i32();
                    } else {
                        declared = init_type;
                        n.b = declared;
                    }
                } else if (init_type != kInvalidTypeId && !assignable(declared, init_type)) {
                    error_at(ErrCode::sema_type_mismatch, s,
                             std::format("'{}' 声明为 {}，初始化器是 {}", ast_.name_text(name),
                                         tname(declared), tname(init_type)));
                }
                n.type = declared;
                declare(name, declared, false, s);
                return kInvalidTypeId;
            }
            case NodeKind::return_stmt: {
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
            case NodeKind::block:
            case NodeKind::unsafe_block: {
                const bool prev_unsafe = in_unsafe_;
                if (n.kind == NodeKind::unsafe_block) in_unsafe_ = true;
                auto cs = ast_.children(s);
                TypeId t = kInvalidTypeId;
                if (!cs.empty()) t = analyze_block(cs[0], value_position);
                in_unsafe_ = prev_unsafe;
                n.type = t;
                return t;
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

    /// 期望类型 expected 用于双向推导（字面量在不同上下文里取不同类型）。
    auto analyze_expr(NodeId e, TypeId expected) -> TypeId {
        if (e == kNoNode) return kInvalidTypeId;
        auto& n = ast_.node(e);
        switch (n.kind) {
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
                for (auto c : ast_.children(e)) {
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
                if (auto b = lookup(name)) {
                    result_.symbols[e] = Symbol{SymKind::local, b->slot};
                    n.type = b->type;
                    return n.type;
                }
                if (auto f = functions_.find(name); f != functions_.end()) {
                    // 函数名作为值：v0.1 只允许直接调用（call 里特判）
                    result_.symbols[e] = Symbol{SymKind::func, 0};
                    n.type = kInvalidTypeId;
                    return kInvalidTypeId;
                }
                if (auto bi = builtin_of(ast_.name_text(name))) {
                    result_.symbols[e] = Symbol{SymKind::builtin,
                                                static_cast<std::uint32_t>(*bi)};
                    n.type = kInvalidTypeId;
                    return kInvalidTypeId;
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
                switch (n.op) {
                    case Op::add:
                    case Op::sub:
                    case Op::mul:
                    case Op::div:
                    case Op::mod: {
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
                if (ln.kind != NodeKind::name && ln.kind != NodeKind::deref) {
                    error_at(ErrCode::syn_bad_assignment_target, l, "赋值左侧必须是变量");
                    return kInvalidTypeId;
                }
                const auto lt = analyze_expr(l, kInvalidTypeId);
                const auto rt = analyze_expr(r, lt);
                if (ln.kind == NodeKind::name && lt == kInvalidTypeId) {
                    return kInvalidTypeId;
                }
                if (!assignable(lt, rt)) {
                    error_at(ErrCode::sema_type_mismatch, e,
                             std::format("赋值类型不符：左 {} 右 {}", tname(lt), tname(rt)));
                }
                if (n.op != Op::assign) {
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
                const auto callee = cs[0];
                auto& cn = ast_.node(callee);
                if (cn.kind != NodeKind::name) {
                    error_at(ErrCode::sema_call_non_function, callee,
                             "v0.1 只支持按名字直接调用函数");
                    return kInvalidTypeId;
                }
                const auto name = cn.a;
                const auto f = functions_.find(name);
                if (f == functions_.end()) {
                    if (auto bi = builtin_of(ast_.name_text(name))) {
                        return analyze_builtin_call(e, *bi, cs);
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
                const auto decl = f->second;
                result_.symbols[callee] = Symbol{SymKind::func, decl};
                // 形参表
                std::vector<NodeId> params;
                for (auto c : ast_.children(decl)) {
                    if (ast_.node(c).kind == NodeKind::param) params.push_back(c);
                }
                const auto argc = cs.size() - 1;
                if (argc != params.size()) {
                    error_at(ErrCode::sema_arity_mismatch, e,
                             std::format("'{}' 需要 {} 个实参，实际 {}", ast_.name_text(name),
                                         params.size(), argc));
                }
                for (std::size_t i = 0; i < argc; ++i) {
                    const auto ptype = (i < params.size()) ? ast_.node(params[i]).b : kInvalidTypeId;
                    const auto at = analyze_expr(cs[i + 1], ptype);
                    if (i < params.size() && ptype != kInvalidTypeId && at != kInvalidTypeId &&
                        !assignable(ptype, at)) {
                        error_at(ErrCode::sema_type_mismatch, cs[i + 1],
                                 std::format("第 {} 个实参应为 {}，实际 {}", i + 1, tname(ptype),
                                             tname(at)));
                    }
                    // inout 实参必须是变量（E_SEMA_0205）
                    if (i < params.size() && ast_.node(params[i]).pass == Pass::inout) {
                        if (ast_.node(cs[i + 1]).kind != NodeKind::name) {
                            error_at(ErrCode::sema_inout_const, cs[i + 1],
                                     "inout 实参必须是变量，不能是字面量或临时值");
                        }
                    }
                }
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
            case NodeKind::member:
            case NodeKind::index:
                // v0.1 不支持聚合与索引；给出明确诊断而不是崩
                error_at(ErrCode::low_unsupported, e, "聚合成员/下标访问在 v0.1 子集中尚未实现");
                return kInvalidTypeId;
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

    auto analyze_builtin_call(NodeId call, Builtin bi, const std::vector<NodeId>& cs) -> TypeId {
        auto& n = ast_.node(call);
        result_.symbols[n.first_child] = Symbol{SymKind::builtin, static_cast<std::uint32_t>(bi)};
        switch (bi) {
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
                        ast_.type(t).prim != Prim::bool_ && ast_.type(t).prim != Prim::string_) {
                        error_at(ErrCode::sema_type_mismatch, cs[i],
                                 "println 的参数必须是标量或字符串");
                    }
                }
                return kInvalidTypeId;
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
            case Builtin::none: break;
        }
        return kInvalidTypeId;
    }

    [[nodiscard]] static auto builtin_of(std::string_view name) -> std::optional<Builtin> {
        if (name == "std::println") return Builtin::println;
        if (name == "std::print") return Builtin::print;
        if (name == "std::sqrt") return Builtin::sqrt_f64;
        return std::nullopt;
    }

    [[nodiscard]] static auto op_text(Op op) -> std::string_view {
        switch (op) {
            case Op::add: return "+";
            case Op::sub: return "-";
            case Op::mul: return "*";
            case Op::div: return "/";
            case Op::mod: return "%";
            default: return "?";
        }
    }

public:
    /// 源文件用于把 offset 换成行列（可为空，此时位置字段为默认值）。
    void attach_source(const SourceFile* src) { src_ = src; }

private:
    Ast& ast_;
    SemaResult result_{};
    const SourceFile* src_{};
    std::unordered_map<std::uint32_t, NodeId> functions_{};
    std::vector<NodeId> func_order_{};
    std::vector<Scope> scopes_{};
    FuncInfo* current_func_{};
    TypeId current_return_{};
    bool in_unsafe_{false};
};

}  // namespace

auto analyze(Ast& ast, const SourceFile* src) -> SemaResult {
    Analyzer a{ast};
    a.attach_source(src);
    return a.run();
}

}  // namespace cupel::sema
