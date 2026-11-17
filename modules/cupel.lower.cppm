// cupel.lower —— AST → wasm 模块（结构化控制流、常量折叠、字符串池、内建调用展开）。
// 设计依据：draft §12 lowering 流水线；§3.2 指令选择表。
// 产物是标准 .wasm（可用任何符合规范的校验器/反汇编器处理）。
export module cupel.lower;

import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.wasm;
import cupel.abi;

export namespace cupel::lower {

struct LowerOptions {
    /// 线性内存初始页数（1 页 = 64 KiB）。字符串池放入其中。
    std::uint32_t memory_pages = 1;
    /// 是否写入合法的自定义节 cupel.gcmap（v0.1 为空节，证明机制通）。
    bool emit_gcmap{true};
};

struct LowerResult {
    std::vector<std::byte> wasm{};
    std::vector<Diagnostic> diagnostics{};
    bool has_start{false};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 把已通过语义分析的 AST 降级为标准 wasm 模块。
[[nodiscard]] auto lower(cupel::syntax::Ast& ast, const cupel::sema::SemaResult& sema,
                         LowerOptions options = {}) -> LowerResult;

}  // namespace cupel::lower

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace cupel::lower {

namespace {

using namespace cupel::syntax;
using cupel::wasm::CodeBuilder;
using cupel::wasm::ModuleBuilder;
using WOp = cupel::wasm::Op;
using cupel::wasm::ValType;

[[nodiscard]] auto is_void(const Ast& ast, TypeId t) -> bool {
    return t == 0 || ast.type(t).prim == Prim::void_;
}

class Lowerer {
public:
    Lowerer(Ast& ast, const sema::SemaResult& sema, LowerOptions opt)
        : ast_(ast), sema_(sema), opt_(opt) {}

    auto run() -> LowerResult {
        prescan_imports();

        // 1) 声明全部用户函数（先给索引，后填函数体，才能互相调用）
        for (const auto& info : sema_.funcs) {
            cupel::wasm::FuncType ft{};
            for (std::uint32_t i = 0; i < info.param_count; ++i) {
                ft.params.push_back(info.slot_types[i]);
            }
            if (!is_void(ast_, info.return_type)) {
                ft.results.push_back(sema::to_valtype(ast_.type(info.return_type)));
            }
            func_types_[info.decl] = ft;
            func_index_[info.decl] = mb_.declare_func(ft);
        }

        // 2) 逐个函数降级函数体
        for (const auto& info : sema_.funcs) lower_function(info);

        // 3) 字符串池 → 数据段；内存页数按需扩大
        if (!string_blob_.empty()) {
            std::vector<std::uint8_t> bytes(string_blob_.begin(), string_blob_.end());
            mb_.add_data(kDataBase, std::move(bytes));
        }
        const std::uint64_t need = static_cast<std::uint64_t>(kDataBase) + string_blob_.size();
        auto pages = static_cast<std::uint32_t>((need + 0xFFFFu) / 0x10000u);
        if (pages == 0) pages = 1;
        pages = std::max(pages, opt_.memory_pages);
        mb_.set_memory(pages, pages + 16);

        // 4) 导出 main（_start 是脚本入口；同时保留 main 便于宿主按名调用）
        if (auto it = main_index(); it) {
            mb_.add_export("_start", cupel::wasm::ExternKind::func, *it);
            mb_.add_export("main", cupel::wasm::ExternKind::func, *it);
            result_.has_start = true;
        }

        // 5) 自定义节：gcmap（合法 custom section，不破坏 wasm 兼容性）
        if (opt_.emit_gcmap) mb_.add_custom_section("cupel.gcmap", {});

        result_.wasm = mb_.finish();
        result_.diagnostics = std::move(diags_);
        return result_;
    }

private:
    static constexpr std::uint32_t kDataBase = 1024;  // 低 1 KiB 保留给 null 与将来元数据

    // —— 诊断 ——
    void error(ErrCode code, NodeId id, std::string msg) {
        if (diags_.size() >= 64) return;
        auto span = id == kNoNode ? Span{} : ast_.node(id).span;
        diags_.push_back(Diagnostic{code, SourcePos{}, span, std::move(msg)});
    }

    // —— 导入预扫描：先确定需要哪些运行时导入，再声明用户函数（索引空间稳定）——
    void prescan_imports() {
        needed_.fill(false);
        walk_calls(ast_.root());
        for (auto r : {abi::Rt::print_str, abi::Rt::print_i32, abi::Rt::print_i64,
                       abi::Rt::print_f64, abi::Rt::print_bool, abi::Rt::print_nl}) {
            if (!needed_[static_cast<std::size_t>(r)]) continue;
            rt_index_[static_cast<std::size_t>(r)] =
                mb_.import_func(std::string{abi::kRuntimeModule}, std::string{abi::rt_name(r)},
                                abi::rt_type(r));
        }
    }

    /// 按 "格式串 + 实参类型" 精确登记 print 系列导入，
    /// 避免"保守全开"式地把 6 个导入全塞进模块（体积与索引空间都会膨胀）。
    void prescan_print_args(NodeId call) {
        auto cs = ast_.children(call);
        if (cs.size() < 2) return;
        const auto& fmt_node = ast_.node(cs[1]);
        if (fmt_node.kind == NodeKind::interp_string) {
            // 插值串自带实参：字面块要 print_str，表达式按各自类型取 print_*
            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
            for (auto c : ast_.children(cs[1])) {
                if (ast_.node(c).kind != NodeKind::string_lit) mark_print_value(c);
            }
            return;
        }
        if (fmt_node.kind != NodeKind::string_lit) return;
        const auto fmt = ast_.string_at(fmt_node.a);
        std::size_t arg = 2;
        bool need_str = false;
        for (std::size_t i = 0; i < fmt.size();) {
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
                if (arg < cs.size()) mark_print_value(cs[arg]);
                if (arg < cs.size()) ++arg;
                i += 2;
                continue;
            }
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '{') {
                need_str = true;
                i += 2;
                continue;
            }
            need_str = true;
            ++i;
        }
        while (arg < cs.size()) {
            mark_print_value(cs[arg]);
            ++arg;
        }
        if (need_str) needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
    }

    void mark_print_value(NodeId arg) {
        const auto ref = ast_.type(ast_.node(arg).type);
        switch (ref.prim) {
            case Prim::bool_: needed_[static_cast<std::size_t>(abi::Rt::print_bool)] = true; break;
            case Prim::float32:
            case Prim::float64: needed_[static_cast<std::size_t>(abi::Rt::print_f64)] = true; break;
            case Prim::int64:
            case Prim::uint64: needed_[static_cast<std::size_t>(abi::Rt::print_i64)] = true; break;
            case Prim::string_: needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true; break;
            default: needed_[static_cast<std::size_t>(abi::Rt::print_i32)] = true; break;
        }
    }

    void walk_calls(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::call) {
                auto callee = ast_.node(c).first_child;
                if (callee != kNoNode &&
                    sema_.symbols[callee].kind == sema::SymKind::builtin) {
                    const auto bi = static_cast<sema::Builtin>(sema_.symbols[callee].index);
                    switch (bi) {
                        case sema::Builtin::println:
                            needed_[static_cast<std::size_t>(abi::Rt::print_nl)] = true;
                            [[fallthrough]];
                        case sema::Builtin::print:
                            prescan_print_args(c);
                            break;
                        default: break;
                    }
                }
            }
            walk_calls(c);
        }
    }

    [[nodiscard]] auto rt_index(abi::Rt r) -> std::uint32_t {
        auto i = rt_index_[static_cast<std::size_t>(r)];
        if (i == kNoImport) {
            i = mb_.import_func(std::string{abi::kRuntimeModule}, std::string{abi::rt_name(r)},
                                abi::rt_type(r));
            rt_index_[static_cast<std::size_t>(r)] = i;
        }
        return i;
    }

    [[nodiscard]] auto main_index() const -> std::optional<std::uint32_t> {
        for (const auto& info : sema_.funcs) {
            if (ast_.name_text(ast_.node(info.decl).a) != "main") continue;
            if (auto it = func_index_.find(info.decl); it != func_index_.end()) return it->second;
        }
        return std::nullopt;
    }

    // —— 字符串池 ——
    [[nodiscard]] auto intern_string(std::string_view s) -> std::uint32_t {
        if (auto it = string_offsets_.find(std::string{s}); it != string_offsets_.end()) {
            return it->second;
        }
        const auto offset = static_cast<std::uint32_t>(kDataBase + string_blob_.size());
        const auto len = static_cast<std::uint32_t>(s.size());
        string_blob_.push_back(static_cast<char>(len & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 8) & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 16) & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 24) & 0xFF));
        for (char c : s) string_blob_.push_back(c);
        string_blob_.push_back('\0');
        string_offsets_.emplace(std::string{s}, offset);
        return offset;
    }

    // —— 类型转换 ——
    void coerce(CodeBuilder& cb, ValType from, ValType to) {
        if (from == to) return;
        if (from == ValType::i32 && to == ValType::i64) cb.op(WOp::i64_extend_i32_s);
        else if (from == ValType::i64 && to == ValType::i32) cb.op(WOp::i32_wrap_i64);
        else if (from == ValType::i32 && to == ValType::f64) cb.op(WOp::f64_convert_i32_s);
        else if (from == ValType::i64 && to == ValType::f64) cb.op(WOp::f64_convert_i64_s);
        else if (from == ValType::f64 && to == ValType::i32) cb.op(WOp::i32_trunc_f64_s);
        else if (from == ValType::f64 && to == ValType::i64) cb.op(WOp::i64_trunc_f64_s);
        else if (from == ValType::i32 && to == ValType::f32) cb.op(WOp::f32_convert_i32_s);
        else if (from == ValType::i64 && to == ValType::f32) cb.op(WOp::f32_convert_i64_s);
        else if (from == ValType::f32 && to == ValType::f64) cb.op(WOp::f64_promote_f32);
        else if (from == ValType::f64 && to == ValType::f32) cb.op(WOp::f32_demote_f64);
        else if (from == ValType::f32 && to == ValType::i32) cb.op(WOp::i32_trunc_f32_s);
        else if (from == ValType::f32 && to == ValType::i64) cb.op(WOp::i64_trunc_f32_s);
    }

    // —— 控制层数（break/continue 用相对深度）——
    void push_ctrl() { ctrl_.push_back(0); }
    void pop_ctrl() { ctrl_.pop_back(); }
    [[nodiscard]] auto level() const noexcept -> int {
        return static_cast<int>(ctrl_.size());
    }

    // —— 函数 ——
    void lower_function(const sema::FuncInfo& info) {
        const auto index = func_index_[info.decl];
        CodeBuilder cb{};
        cb_ = &cb;
        ctrl_.clear();
        loop_stack_.clear();
        current_return_ = info.return_type;
        current_func_ = &info;

        std::vector<ValType> locals;
        for (std::uint32_t i = info.param_count; i < info.slot_types.size(); ++i) {
            locals.push_back(info.slot_types[i]);
        }

        // 函数体：最后一个 block 子节点（`= unsafe { ... }` 直接取内层块：
        // unsafe 是纯静态概念，对指令选择零影响）
        NodeId body = kNoNode;
        for (auto c : ast_.children(info.decl)) {
            const auto k = ast_.node(c).kind;
            if (k == NodeKind::block) {
                body = c;
            } else if (k == NodeKind::unsafe_block) {
                auto inner = ast_.children(c);
                body = inner.empty() ? kNoNode : inner.front();
            }
        }
        const bool want_value = !is_void(ast_, info.return_type);
        if (body != kNoNode) {
            if (want_value) {
                lower_block_value(body, sema::to_valtype(ast_.type(info.return_type)));
            } else {
                lower_block_stmts(body);
            }
        } else if (want_value) {
            cb.i32_const(0);  // 空体 + 非 void：给一个确定值（sema 已报警）
        }
        cb.end();

        cb_ = nullptr;
        current_func_ = nullptr;
        mb_.define_func(index, std::move(locals), std::move(cb).take());
    }

    /// 以语句方式降级一个块（不产生值）。
    void lower_block_stmts(NodeId block) {
        for (auto c : ast_.children(block)) {
            if (lower_stmt(c)) break;  // 遇到 return/break/continue 后的代码是死代码
        }
    }

    /// 以值方式降级一个块：最后一条表达式语句的值即为块值。
    void lower_block_value(NodeId block, ValType want) {
        auto stmts = ast_.children(block);
        if (stmts.empty()) {
            emit_default(want);
            return;
        }
        bool emitted = false;
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const bool is_last = (i + 1 == stmts.size());
            const auto s = stmts[i];
            if (is_last) {
                if (ast_.node(s).kind == NodeKind::expr_stmt) {
                    auto e = ast_.node(s).first_child;
                    const auto got = lower_expr(e, want);
                    coerce(*cb_, got, want);
                    emitted = true;
                    break;
                }
                if (ast_.node(s).kind == NodeKind::if_expr) {
                    if (is_void(ast_, ast_.node(s).type)) {
                        (void)lower_stmt(s);
                        emit_default(want);
                    } else {
                        (void)lower_expr(s, want);
                        emitted = true;
                    }
                    break;
                }
                if (lower_stmt(s)) {
                    emit_default(want);  // 以 return 结尾：本路径不可达，补一个值保证栈形状
                    emitted = true;
                    break;
                }
                continue;
            }
            if (lower_stmt(s)) break;
        }
        if (!emitted) emit_default(want);
    }

    /// 不可达路径上的占位值（wasm 校验要求块尾栈形状固定）。
    void emit_default(ValType t) {
        switch (t) {
            case ValType::i64: cb_->i64_const(0); break;
            case ValType::f32: cb_->f32_const(0.0f); break;
            case ValType::f64: cb_->f64_const(0.0); break;
            default: cb_->i32_const(0); break;
        }
    }

    /// 返回 true 表示该语句是终结语句（return/break/continue）。
    auto lower_stmt(NodeId s) -> bool {
        const auto& n = ast_.node(s);
        switch (n.kind) {
            case NodeKind::decl: {
                const auto sym = sema_.symbols[s];
                auto init = n.first_child;
                if (init != kNoNode) {
                    const auto want = sema::to_valtype(ast_.type(n.b));
                    const auto got = lower_expr(init, want);
                    coerce(*cb_, got, want);
                } else {
                    emit_default(sema::to_valtype(ast_.type(n.b)));
                }
                cb_->local_set(sym.index);
                return false;
            }
            case NodeKind::return_stmt: {
                auto e = n.first_child;
                if (e != kNoNode) {
                    const auto want = sema::to_valtype(ast_.type(current_return_));
                    const auto got = lower_expr(e, want);
                    coerce(*cb_, got, want);
                }
                cb_->op(WOp::return_);
                return true;
            }
            case NodeKind::expr_stmt: {
                auto e = n.first_child;
                if (e == kNoNode) return false;
                const auto t = ast_.node(e).type;
                if (is_void(ast_, t)) {
                    (void)lower_expr(e, ValType::empty);
                } else {
                    const auto got = lower_expr(e, sema::to_valtype(ast_.type(t)));
                    if (got != ValType::empty) cb_->op(WOp::drop);
                }
                return false;
            }
            case NodeKind::while_stmt: return lower_while(s);
            case NodeKind::break_stmt: {
                if (loop_stack_.empty()) {
                    error(ErrCode::low_unsupported, s, "break 不在循环内");
                    return false;
                }
                cb_->br(static_cast<std::uint32_t>(level() - 1 - loop_stack_.back().exit_level));
                return true;
            }
            case NodeKind::continue_stmt: {
                if (loop_stack_.empty()) {
                    error(ErrCode::low_unsupported, s, "continue 不在循环内");
                    return false;
                }
                cb_->br(static_cast<std::uint32_t>(level() - 1 - loop_stack_.back().cont_level));
                return true;
            }
            case NodeKind::block: {
                lower_block_stmts(s);
                return false;
            }
            case NodeKind::unsafe_block: {
                for (auto c : ast_.children(s)) lower_block_stmts(c);
                return false;
            }
            case NodeKind::if_expr: {
                (void)lower_expr(s, ValType::empty);
                return false;
            }
            case NodeKind::func_decl: return false;  // 已在第一遍处理
            default: {
                const auto t = ast_.node(s).type;
                if (is_void(ast_, t)) {
                    (void)lower_expr(s, ValType::empty);
                } else {
                    (void)lower_expr(s, sema::to_valtype(ast_.type(t)));
                    cb_->op(WOp::drop);
                }
                return false;
            }
        }
    }

    auto lower_while(NodeId s) -> bool {
        auto cs = ast_.children(s);
        if (cs.size() < 2) return false;
        const auto exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const auto loop_level = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        loop_stack_.push_back(LoopCtx{exit_level, loop_level});

        const auto got = lower_expr(cs[0], ValType::i32);
        coerce(*cb_, got, ValType::i32);
        cb_->op(WOp::i32_eqz);
        cb_->br_if(1);  // 条件为假 → 跳出 block

        lower_block_stmts(cs[1]);
        cb_->br(0);  // 回边

        cb_->end();
        pop_ctrl();
        cb_->end();
        pop_ctrl();
        loop_stack_.pop_back();
        return false;
    }

    // —— 表达式：返回值是"实际压栈的类型" ——
    auto lower_expr(NodeId e, ValType want) -> ValType {
        if (e == kNoNode) return ValType::empty;
        const auto& n = ast_.node(e);
        switch (n.kind) {
            case NodeKind::int_lit: {
                const auto v = ast_.int_at(n.a);
                if (want == ValType::f64) {
                    cb_->f64_const(static_cast<double>(v));
                    return ValType::f64;
                }
                if (want == ValType::f32) {
                    cb_->f32_const(static_cast<float>(v));
                    return ValType::f32;
                }
                if (sema::to_valtype(ast_.type(n.type)) == ValType::i64 ||
                    want == ValType::i64) {
                    cb_->i64_const(v);
                    return ValType::i64;
                }
                cb_->i32_const(static_cast<std::int32_t>(v));
                return ValType::i32;
            }
            case NodeKind::float_lit: {
                const auto v = ast_.float_at(n.a);
                if (want == ValType::f32) {
                    cb_->f32_const(static_cast<float>(v));
                    return ValType::f32;
                }
                cb_->f64_const(v);
                return ValType::f64;
            }
            case NodeKind::bool_lit:
                cb_->i32_const(n.a ? 1 : 0);
                return ValType::i32;
            case NodeKind::string_lit: {
                cb_->i32_const(static_cast<std::int32_t>(intern_string(ast_.string_at(n.a))));
                return ValType::i32;
            }
            case NodeKind::interp_string: {
                // v0.1 不做运行期字符串拼接（需要动态内存与 GC）：插值只作为
                // print/println 的格式串存在，别处出现就给可移植的错误。
                error(ErrCode::low_unsupported, e,
                      "字符串插值在 v0.1 只能作为 std::print/println 的格式串实参");
                emit_default(want);
                return want;
            }
            case NodeKind::name: {
                const auto sym = sema_.symbols[e];
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, e, "该标识符不能作为值使用");
                    cb_->i32_const(0);
                    return ValType::i32;
                }
                cb_->local_get(sym.index);
                return sema::to_valtype(ast_.type(n.type));
            }
            case NodeKind::unary: return lower_unary(e, want);
            case NodeKind::binary: return lower_binary(e, want);
            case NodeKind::assign: return lower_assign(e, want);
            case NodeKind::call: return lower_call(e, want);
            case NodeKind::if_expr: return lower_if(e, want);
            case NodeKind::block: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                lower_block_value(e, t);
                return t;
            }
            case NodeKind::unsafe_block: {
                auto cs = ast_.children(e);
                if (cs.empty()) {
                    emit_default(want);
                    return want;
                }
                const auto t = sema::to_valtype(ast_.type(n.type));
                lower_block_value(cs[0], t);
                return t;
            }
            default:
                error(ErrCode::low_unsupported, e, "该表达式在 v0.1 子集中尚未实现");
                emit_default(want);
                return want;
        }
    }

    auto lower_unary(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto operand = n.first_child;
        switch (n.op) {
            case Op::neg: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                if (t == ValType::f64 || t == ValType::f32) {
                    (void)lower_expr(operand, t);
                    cb_->op(t == ValType::f64 ? WOp::f64_neg : WOp::f32_neg);
                    return t;
                }
                if (t == ValType::i64) {
                    cb_->i64_const(0);
                    (void)lower_expr(operand, ValType::i64);
                    cb_->op(WOp::i64_sub);
                    return ValType::i64;
                }
                cb_->i32_const(0);
                (void)lower_expr(operand, ValType::i32);
                cb_->op(WOp::i32_sub);
                return ValType::i32;
            }
            case Op::logical_not: {
                (void)lower_expr(operand, ValType::i32);
                cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            case Op::bit_not: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                (void)lower_expr(operand, t);
                if (t == ValType::i64) {
                    cb_->i64_const(-1);
                    cb_->op(WOp::i64_xor);
                } else {
                    cb_->i32_const(-1);
                    cb_->op(WOp::i32_xor);
                }
                return t;
            }
            default:
                (void)lower_expr(operand, want);
                return want;
        }
    }

    auto lower_binary(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto lhs = n.first_child;
        const auto rhs = ast_.node(lhs).next_sibling;
        const auto result_type = sema::to_valtype(ast_.type(n.type));

        switch (n.op) {
            case Op::logical_and: {
                (void)lower_expr(lhs, ValType::i32);
                cb_->if_(ValType::i32);
                push_ctrl();
                (void)lower_expr(rhs, ValType::i32);
                cb_->else_();
                cb_->i32_const(0);
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            case Op::logical_or: {
                (void)lower_expr(lhs, ValType::i32);
                cb_->if_(ValType::i32);
                push_ctrl();
                cb_->i32_const(1);
                cb_->else_();
                (void)lower_expr(rhs, ValType::i32);
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            default: break;
        }

        // 比较运算：两侧先统一到操作数类型，结果一定是 i32
        if (n.op == Op::eq || n.op == Op::ne || n.op == Op::lt || n.op == Op::le ||
            n.op == Op::gt || n.op == Op::ge) {
            const auto lt = sema::to_valtype(ast_.type(ast_.node(lhs).type));
            const auto rt = sema::to_valtype(ast_.type(ast_.node(rhs).type));
            ValType op_type = lt;
            if (lt != rt) op_type = (lt == ValType::f64 || rt == ValType::f64) ? ValType::f64
                                                     : (lt == ValType::i64 || rt == ValType::i64)
                                                         ? ValType::i64
                                                         : ValType::i32;
            const auto g1 = lower_expr(lhs, op_type);
            coerce(*cb_, g1, op_type);
            const auto g2 = lower_expr(rhs, op_type);
            coerce(*cb_, g2, op_type);
            cb_->op(compare_op(n.op, op_type));
            return ValType::i32;
        }

        // 算术/位运算
        ValType op_type = result_type;
        if (op_type == ValType::empty) op_type = ValType::i32;
        const auto g1 = lower_expr(lhs, op_type);
        coerce(*cb_, g1, op_type);
        const auto g2 = lower_expr(rhs, op_type);
        coerce(*cb_, g2, op_type);
        cb_->op(arith_op(n.op, op_type));
        return op_type;
    }

    static auto compare_op(cupel::syntax::Op op, ValType t) -> WOp {
        if (t == ValType::i64) {
            switch (op) {
                case Op::eq: return WOp::i64_eq;
                case Op::ne: return WOp::i64_ne;
                case Op::lt: return WOp::i64_lt_s;
                case Op::le: return WOp::i64_le_s;
                case Op::gt: return WOp::i64_gt_s;
                default: return WOp::i64_ge_s;
            }
        }
        if (t == ValType::f64) {
            switch (op) {
                case Op::eq: return WOp::f64_eq;
                case Op::ne: return WOp::f64_ne;
                case Op::lt: return WOp::f64_lt;
                case Op::le: return WOp::f64_le;
                case Op::gt: return WOp::f64_gt;
                default: return WOp::f64_ge;
            }
        }
        if (t == ValType::f32) {
            switch (op) {
                case Op::eq: return WOp::f32_eq;
                case Op::ne: return WOp::f32_ne;
                case Op::lt: return WOp::f32_lt;
                case Op::le: return WOp::f32_le;
                case Op::gt: return WOp::f32_gt;
                default: return WOp::f32_ge;
            }
        }
        switch (op) {
            case Op::eq: return WOp::i32_eq;
            case Op::ne: return WOp::i32_ne;
            case Op::lt: return WOp::i32_lt_s;
            case Op::le: return WOp::i32_le_s;
            case Op::gt: return WOp::i32_gt_s;
            default: return WOp::i32_ge_s;
        }
    }

    static auto arith_op(cupel::syntax::Op op, ValType t) -> WOp {
        if (t == ValType::i64) {
            switch (op) {
                case Op::add: return WOp::i64_add;
                case Op::sub: return WOp::i64_sub;
                case Op::mul: return WOp::i64_mul;
                case Op::div: return WOp::i64_div_s;
                case Op::mod: return WOp::i64_rem_s;
                case Op::bit_and: return WOp::i64_and;
                case Op::bit_or: return WOp::i64_or;
                case Op::bit_xor: return WOp::i64_xor;
                case Op::shl: return WOp::i64_shl;
                case Op::shr: return WOp::i64_shr_s;
                default: return WOp::nop;
            }
        }
        if (t == ValType::f64) {
            switch (op) {
                case Op::add: return WOp::f64_add;
                case Op::sub: return WOp::f64_sub;
                case Op::mul: return WOp::f64_mul;
                case Op::div: return WOp::f64_div;
                default: return WOp::nop;
            }
        }
        if (t == ValType::f32) {
            switch (op) {
                case Op::add: return WOp::f32_add;
                case Op::sub: return WOp::f32_sub;
                case Op::mul: return WOp::f32_mul;
                case Op::div: return WOp::f32_div;
                default: return WOp::nop;
            }
        }
        switch (op) {
            case Op::add: return WOp::i32_add;
            case Op::sub: return WOp::i32_sub;
            case Op::mul: return WOp::i32_mul;
            case Op::div: return WOp::i32_div_s;
            case Op::mod: return WOp::i32_rem_s;
            case Op::bit_and: return WOp::i32_and;
            case Op::bit_or: return WOp::i32_or;
            case Op::bit_xor: return WOp::i32_xor;
            case Op::shl: return WOp::i32_shl;
            case Op::shr: return WOp::i32_shr_s;
            default: return WOp::nop;
        }
    }

    auto lower_assign(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto lhs = n.first_child;
        const auto rhs = ast_.node(lhs).next_sibling;
        if (ast_.node(lhs).kind != NodeKind::name) {
            error(ErrCode::low_unsupported, e, "v0.1 只支持对局部变量赋值");
            emit_default(want);
            return want;
        }
        const auto sym = sema_.symbols[lhs];
        const auto t = sema::to_valtype(ast_.type(ast_.node(lhs).type));
        if (n.op == Op::assign) {
            const auto got = lower_expr(rhs, t);
            coerce(*cb_, got, t);
        } else {
            cb_->local_get(sym.index);
            const auto got = lower_expr(rhs, t);
            coerce(*cb_, got, t);
            cb_->op(arith_op(compound_to_binary(n.op), t));
        }
        cb_->local_tee(sym.index);
        return t;
    }

    static auto compound_to_binary(cupel::syntax::Op op) -> cupel::syntax::Op {
        switch (op) {
            case Op::add_assign: return Op::add;
            case Op::sub_assign: return Op::sub;
            case Op::mul_assign: return Op::mul;
            case Op::div_assign: return Op::div;
            case Op::mod_assign: return Op::mod;
            default: return Op::add;
        }
    }

    auto lower_if(NodeId e, ValType want) -> ValType {
        auto cs = ast_.children(e);
        if (cs.size() < 2) {
            emit_default(want);
            return want;
        }
        const auto t = ast_.node(e).type;
        const bool produces_value = want != ValType::empty && !is_void(ast_, t);
        const auto result_type = produces_value ? sema::to_valtype(ast_.type(t)) : ValType::empty;

        const auto cond_got = lower_expr(cs[0], ValType::i32);
        coerce(*cb_, cond_got, ValType::i32);
        cb_->if_(result_type);
        push_ctrl();

        // then 分支
        if (produces_value) {
            if (ast_.node(cs[1]).kind == NodeKind::block) {
                lower_block_value(cs[1], result_type);
            } else {
                const auto got = lower_expr(cs[1], result_type);
                coerce(*cb_, got, result_type);
            }
        } else {
            if (lower_single_stmt(cs[1])) { /* 终结语句 */ }
        }

        // else 分支：无 else 且不产值的 if 不发射 else 标记（省 1 字节，结构更干净）
        const bool has_else = cs.size() > 2;
        if (has_else || produces_value) {
            cb_->else_();
            if (has_else) {
                if (produces_value) {
                    if (ast_.node(cs[2]).kind == NodeKind::block) {
                        lower_block_value(cs[2], result_type);
                    } else {
                        const auto got = lower_expr(cs[2], result_type);
                        coerce(*cb_, got, result_type);
                    }
                } else {
                    (void)lower_single_stmt(cs[2]);
                }
            } else {
                emit_default(result_type);
            }
        }

        cb_->end();
        pop_ctrl();
        return result_type;
    }

    /// 分支里的"单个语句/嵌套 if/块"统一入口；返回是否终结。
    auto lower_single_stmt(NodeId s) -> bool {
        const auto& n = ast_.node(s);
        if (n.kind == NodeKind::block) {
            lower_block_stmts(s);
            return false;
        }
        if (n.kind == NodeKind::if_expr) {
            (void)lower_expr(s, ValType::empty);
            return false;
        }
        return lower_stmt(s);
    }

    auto lower_call(NodeId e, ValType want) -> ValType {
        auto cs = ast_.children(e);
        const auto callee = cs[0];
        const auto sym = sema_.symbols[callee];
        if (sym.kind == sema::SymKind::builtin) {
            const auto bi = static_cast<sema::Builtin>(sym.index);
            return lower_builtin_call(e, bi, cs);
        }
        if (sym.kind != sema::SymKind::func) {
            error(ErrCode::sema_call_non_function, callee, "调用目标不是函数");
            emit_default(want);
            return want;
        }
        const auto decl = sym.index;
        auto it = func_index_.find(decl);
        if (it == func_index_.end()) {
            error(ErrCode::low_unsupported, callee, "内部错误：函数索引缺失");
            emit_default(want);
            return want;
        }
        const auto& ft = func_types_[decl];
        for (std::size_t i = 0; i < ft.params.size(); ++i) {
            const auto arg = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
            auto got = lower_expr(arg, ft.params[i]);
            coerce(*cb_, got, ft.params[i]);
        }
        cb_->call(it->second);
        return ft.results.empty() ? ValType::empty : ft.results[0];
    }

    auto lower_builtin_call(NodeId e, sema::Builtin bi, const std::vector<NodeId>& cs)
        -> ValType {
        switch (bi) {
            case sema::Builtin::println:
            case sema::Builtin::print: {
                if (cs.size() < 2) return ValType::empty;
                const auto fmt_node = cs[1];
                if (ast_.node(fmt_node).kind == NodeKind::interp_string) {
                    // `"前(a)$后"`：字面块直接 print_str，表达式按类型分派 print_*
                    for (auto c : ast_.children(fmt_node)) {
                        if (ast_.node(c).kind == NodeKind::string_lit) {
                            emit_print_str(ast_.string_at(ast_.node(c).a));
                        } else {
                            emit_print_value(c);
                        }
                    }
                    if (bi == sema::Builtin::println) cb_->call(rt_index(abi::Rt::print_nl));
                    return ValType::empty;
                }
                const auto fmt = ast_.string_at(ast_.node(fmt_node).a);
                std::size_t arg_index = 2;
                std::size_t chunk_start = 0;
                // 格式串只有两种元语法（§2.3 最小的"能打印就行"）：`{}` 占位、
                // `{{` / `}}` 转义。转义必须在这里就地展开成字面量，否则 `"{{}}"`
                // 会被当成"一个残缺占位符 + 多余的 }"。
                for (std::size_t i = 0; i + 1 < fmt.size();) {
                    const bool placeholder = fmt[i] == '{' && fmt[i + 1] == '}';
                    const bool escape_open = fmt[i] == '{' && fmt[i + 1] == '{';
                    const bool escape_close = fmt[i] == '}' && fmt[i + 1] == '}';
                    if (!placeholder && !escape_open && !escape_close) {
                        ++i;
                        continue;
                    }
                    if (i > chunk_start) emit_print_str(fmt.substr(chunk_start, i - chunk_start));
                    if (placeholder) {
                        if (arg_index < cs.size()) emit_print_value(cs[arg_index++]);
                    } else {
                        emit_print_str(escape_open ? "{" : "}");
                    }
                    i += 2;
                    chunk_start = i;
                }
                if (chunk_start < fmt.size()) emit_print_str(fmt.substr(chunk_start));
                // 多余的实参（格式串占位符不足）也照常输出，便于排错
                while (arg_index < cs.size()) {
                    emit_print_value(cs[arg_index]);
                    ++arg_index;
                }
                if (bi == sema::Builtin::println) cb_->call(rt_index(abi::Rt::print_nl));
                return ValType::empty;
            }
            case sema::Builtin::sqrt_f64: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, got, ValType::f64);
                }
                cb_->op(WOp::f64_sqrt);
                return ValType::f64;
            }
            case sema::Builtin::none: break;
        }
        return ValType::empty;
    }

    void emit_print_str(std::string_view s) {
        cb_->i32_const(static_cast<std::int32_t>(intern_string(s)));
        cb_->call(rt_index(abi::Rt::print_str));
    }

    void emit_print_value(NodeId arg) {
        const auto t = ast_.node(arg).type;
        const auto ref = ast_.type(t);
        switch (ref.prim) {
            case Prim::string_: {
                (void)lower_expr(arg, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_str));
                break;
            }
            case Prim::bool_: {
                (void)lower_expr(arg, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_bool));
                break;
            }
            case Prim::float32: {
                const auto got = lower_expr(arg, ValType::f32);
                coerce(*cb_, got, ValType::f64);
                cb_->call(rt_index(abi::Rt::print_f64));
                break;
            }
            case Prim::float64: {
                const auto got = lower_expr(arg, ValType::f64);
                coerce(*cb_, got, ValType::f64);
                cb_->call(rt_index(abi::Rt::print_f64));
                break;
            }
            case Prim::int64:
            case Prim::uint64: {
                const auto got = lower_expr(arg, ValType::i64);
                coerce(*cb_, got, ValType::i64);
                cb_->call(rt_index(abi::Rt::print_i64));
                break;
            }
            default: {
                const auto got = lower_expr(arg, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_i32));
                break;
            }
        }
    }

    struct LoopCtx {
        int exit_level{};
        int cont_level{};
    };

    Ast& ast_;
    const sema::SemaResult& sema_;
    LowerOptions opt_{};
    LowerResult result_{};
    std::vector<Diagnostic> diags_{};
    ModuleBuilder mb_{};

    std::array<bool, 7> needed_{};
    std::array<std::uint32_t, 7> rt_index_{};
    static constexpr std::uint32_t kNoImport = 0xFFFF'FFFFu;

    std::unordered_map<NodeId, std::uint32_t> func_index_{};
    std::unordered_map<NodeId, cupel::wasm::FuncType> func_types_{};

    std::string string_blob_{};
    std::unordered_map<std::string, std::uint32_t> string_offsets_{};

    CodeBuilder* cb_{};
    std::vector<int> ctrl_{};
    std::vector<LoopCtx> loop_stack_{};
    const sema::FuncInfo* current_func_{};
    TypeId current_return_{};

};

}  // namespace

auto lower(Ast& ast, const sema::SemaResult& sema, LowerOptions options) -> LowerResult {
    Lowerer l{ast, sema, options};
    return l.run();
}

}  // namespace cupel::lower
