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

/// 直发选项。
struct Options {
    /// 递归深度上限。超限按"子集外"回退（AST 路径会给出规范的 E_SYN_0102）。
    std::uint32_t max_depth{4096};
    /// 是否把 `int` 当作 `i32` 的别名（语言本体如此，默认开）。
    bool allow_type_alias{true};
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

/// 表达式/初值的静态类型。`empty` = void（没有值）。
struct ValueTy {
    wasm::ValType type{wasm::ValType::empty};
};

/// 一个名字绑定：局部变量 = (local 索引, 类型)。
struct Binding {
    std::uint32_t index{};
    wasm::ValType type{wasm::ValType::empty};
};

/// 词法作用域：名字 → 绑定。局部槽**不复用**（单遍直发下复用需要活跃性分析）。
struct Scope {
    std::vector<std::pair<std::string_view, Binding>> names{};
};

/// 一个函数槽（wasm 函数索引空间里的一格）。
struct FnSlot {
    std::string_view name{};
    wasm::FuncType type{};
    bool defined{false};  ///< 函数体已发射
    bool deduced{false};  ///< 签名收集看到 `-> _`（返回类型未知）
    SourcePos pos{};
};

/// 直发器自己的递归上限。解析器的预算（默认 65536）靠**协程**分段扛深嵌套；
/// 直发器是普通递归，每层括号约 4 个 C++ 栈帧，压到 512 层把栈用量顶在 ~300KB，
/// 超限按"子集外"回退——AST 路径能编的深嵌套脚本仍然照常编，只是一次不多花时间。
inline constexpr std::uint32_t kMaxDirectDepth = 512;

/// 循环上下文：记录"退出标签"与"continue 标签"在控制栈里的**绝对**下标。
struct LoopCtx {
    std::uint32_t break_label{};
    std::uint32_t continue_label{};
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
        : src_(std::move(src)), ts_(syntax::tokenize(src_)), opt_(opt) {}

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
    auto bail(std::string reason) -> bool {
        if (!failed()) {
            outcome_ = Outcome::out_of_subset;
            fallback_pos_ = pos_of(at());
            const auto here = fallback_pos_;
            reason_ = std::format("{}:{} @ '{}': {}", here.line, here.col, text(), reason);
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
    auto emit_while() -> bool;
    auto emit_for() -> bool;
    auto emit_return(bool& terminates) -> bool;
    auto emit_binding() -> bool;
    auto emit_break_continue(bool is_break) -> bool;
    auto expect_semicolon() -> bool;

    // ———— 顶层 ————
    auto emit_toplevel_function() -> bool;
    auto finish_module() -> Result;
    [[nodiscard]] auto slot_of(std::string_view name) const -> std::uint32_t;
    auto reserve_slot(std::string_view name, wasm::FuncType type, SourcePos pos, bool deduced)
        -> std::uint32_t;
    auto collect_signatures() -> bool;
    auto scan_one_signature(std::size_t i, std::string_view& name, wasm::FuncType& type,
                            bool& deduced, SourcePos& pos, std::size_t& next) const -> bool;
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
        case Tok::kw_float64: return wasm::ValType::f64;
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
    if (value.type == want) return true;
    // 只做隐式加宽：cpp2 的隐式转换方向是 i32 → i64 → f64；收窄必须写 `as`（子集外）。
    if (value.type == wasm::ValType::i32 && want == wasm::ValType::i64) {
        cb_.op(wasm::Op::i64_extend_i32_s);
    } else if (value.type == wasm::ValType::i32 && want == wasm::ValType::f64) {
        cb_.op(wasm::Op::f64_convert_i32_s);
    } else if (value.type == wasm::ValType::i64 && want == wasm::ValType::f64) {
        cb_.op(wasm::Op::f64_convert_i64_s);
    } else {
        return bail("数值类型不匹配（子集只接受 i32→i64→f64 的隐式加宽）");
    }
    value.type = want;
    return true;
}

auto Emitter::emit_binary(int min_bp, ValueTy& out, wasm::ValType expected) -> bool {
    if (!emit_unary(out, expected)) return false;
    for (;;) {
        const int bp = infix_bp(kind());
        if (bp == 0 || bp < min_bp) break;
        const Token op = take();
        if (op.kind == Tok::amp_amp || op.kind == Tok::pipe_pipe) {
            // 短路求值：`&&` = if(lhs) rhs else 0；`||` = if(lhs) 1 else rhs。
            if (!is_bool_like(out.type)) return bail("逻辑运算只支持 bool/i32 操作数");
            open_if(wasm::ValType::i32);
            ValueTy rhs{};
            if (op.kind == Tok::amp_amp) {
                if (!emit_binary(bp + 1, rhs, wasm::ValType::i32)) return false;
                if (!is_bool_like(rhs.type)) return bail("`&&` 右侧必须是 bool/i32");
                cb_.else_();
                cb_.i32_const(0);
            } else {
                cb_.i32_const(1);
                cb_.else_();
                if (!emit_binary(bp + 1, rhs, wasm::ValType::i32)) return false;
                if (!is_bool_like(rhs.type)) return bail("`||` 右侧必须是 bool/i32");
            }
            close_block();
            out.type = wasm::ValType::i32;
            continue;
        }
        ValueTy rhs{};
        if (!emit_binary(bp + 1, rhs, out.type)) return false;
        if (!emit_binop(op.kind, out, rhs)) return false;
    }
    return true;
}

auto Emitter::emit_binop(Tok op, ValueTy& out, const ValueTy& rhs) -> bool {
    if (out.type == wasm::ValType::empty || rhs.type == wasm::ValType::empty) {
        return bail("void 表达式参与运算");
    }
    // 右侧已压在栈顶：类型不同就把它就地加宽到左侧类型（左侧在栈里，无法事后改）。
    if (rhs.type != out.type) {
        ValueTy adjusted = rhs;
        if (!coerce(adjusted, out.type)) return false;
    }
    const auto t = out.type;
    const bool i32 = t == wasm::ValType::i32;
    const bool i64 = t == wasm::ValType::i64;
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
            break;
        case Tok::bang_eq:
            cb_.op(i32 ? wasm::Op::i32_ne : i64 ? wasm::Op::i64_ne : wasm::Op::f64_ne);
            out.type = wasm::ValType::i32;
            break;
        case Tok::lt:
            cb_.op(i32 ? wasm::Op::i32_lt_s : i64 ? wasm::Op::i64_lt_s : wasm::Op::f64_lt);
            out.type = wasm::ValType::i32;
            break;
        case Tok::lt_eq:
            cb_.op(i32 ? wasm::Op::i32_le_s : i64 ? wasm::Op::i64_le_s : wasm::Op::f64_le);
            out.type = wasm::ValType::i32;
            break;
        case Tok::gt:
            cb_.op(i32 ? wasm::Op::i32_gt_s : i64 ? wasm::Op::i64_gt_s : wasm::Op::f64_gt);
            out.type = wasm::ValType::i32;
            break;
        case Tok::gt_eq:
            cb_.op(i32 ? wasm::Op::i32_ge_s : i64 ? wasm::Op::i64_ge_s : wasm::Op::f64_ge);
            out.type = wasm::ValType::i32;
            break;
        default: return bail("运算符不在子集内");
    }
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
        if (!is_bool_like(out.type)) return bail("一元 `!` 只支持 bool/i32");
        cb_.op(wasm::Op::i32_eqz);
        out.type = wasm::ValType::i32;
        return true;
    }
    return emit_primary(out, expected);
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
            out.type = wasm::ValType::i32;
            return true;
        }
        case Tok::identifier: {
            const auto name = ts_.text_of(tok);
            if (kind(1) != Tok::l_paren) {
                if (kind(1) == Tok::colon_colon) return bail("限定名（`a::b`）不在子集内");
                const Binding* binding = lookup_local(name);
                if (binding == nullptr) {
                    return bail("未知名字（子集只支持已声明的局部变量与顶层函数）");
                }
                (void)take();
                cb_.local_get(binding->index);
                out.type = binding->type;
                return true;
            }
            (void)take();  // 名字
            return emit_call(name, tok, out);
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
    // 实参：按形参类型逐个发射（字面量据此适配）。
    for (std::size_t i = 0; i < fn_type.params.size(); ++i) {
        if (i > 0 && !match(Tok::comma)) {
            return bail(std::format("调用 '{}' 的实参个数与形参不符", name));
        }
        ValueTy arg{};
        if (!emit_expr(arg, fn_type.params[i])) return false;
        if (!coerce(arg, fn_type.params[i])) return false;
    }
    if (match(Tok::comma)) return bail(std::format("调用 '{}' 的实参多于形参", name));
    if (!match(Tok::r_paren)) return bail("调用缺少 ')'");
    cb_.call(index);
    out.type = fn_type.results.empty() ? wasm::ValType::empty : fn_type.results[0];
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
    terminates = false;
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("块未闭合（缺少 '}'）");
        bool stmt_terminates = false;
        if (!emit_stmt(stmt_terminates)) return false;
        terminates = terminates || stmt_terminates;
    }
    if (!match(Tok::r_brace)) return bail("块未闭合（缺少 '}'）");
    scopes_.pop_back();
    return true;
}

auto Emitter::emit_stmt(bool& terminates) -> bool {
    terminates = false;
    if (kind() == Tok::l_brace) return emit_block(terminates);
    if (match(Tok::semicolon)) return true;  // 空语句
    if (kind() == Tok::kw_while) return emit_while();
    if (kind() == Tok::kw_for) return emit_for();
    if (kind() == Tok::kw_if) return emit_if(terminates);
    if (kind() == Tok::kw_return) return emit_return(terminates);
    if (kind() == Tok::kw_break) return emit_break_continue(true);
    if (kind() == Tok::kw_continue) return emit_break_continue(false);
    if (kind() == Tok::identifier &&
        (kind(1) == Tok::colon_eq || kind(1) == Tok::colon || kind(1) == Tok::eq)) {
        return emit_binding();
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

auto Emitter::emit_if(bool& terminates) -> bool {
    (void)take();  // if
    ValueTy cond{};
    if (!emit_expr(cond, wasm::ValType::i32)) return false;
    if (!is_bool_like(cond.type)) return bail("if 条件必须是 bool/i32");
    open_if(wasm::ValType::empty);
    bool then_terminates = false;
    if (!emit_block(then_terminates)) return false;
    bool else_terminates = false;
    bool has_else = false;
    if (match(Tok::kw_else)) {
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
    loops_.push_back(LoopCtx{exit_label, loop_label});
    ValueTy cond{};
    if (!emit_expr(cond, wasm::ValType::i32)) return false;
    if (!is_bool_like(cond.type)) return bail("while 条件必须是 bool/i32");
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

auto Emitter::emit_for() -> bool {
    (void)take();  // for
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

    open_block(wasm::ValType::empty);  // 退出块
    const auto exit_label = open_labels_ - 1;
    open_loop(wasm::ValType::empty);
    const auto loop_label = open_labels_ - 1;
    // 条件：counter < end（或 <=）。终点表达式在**循环体内**求值（每轮重算，与 AST 路径一致）。
    cb_.local_get(counter);
    {
        ValueTy end_value{};
        if (!emit_expr(end_value, counter_type)) return false;
        if (!coerce(end_value, counter_type)) return false;
        cb_.op(counter_type == wasm::ValType::i32
                   ? (inclusive ? wasm::Op::i32_le_s : wasm::Op::i32_lt_s)
                   : (inclusive ? wasm::Op::i64_le_s : wasm::Op::i64_lt_s));
    }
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
    loops_.push_back(LoopCtx{exit_label, continue_label});
    scopes_.emplace_back();
    declare_name(var_name, Binding{counter, counter_type});
    while (!failed() && kind() != Tok::r_brace) {
        if (at_end()) return bail("块未闭合（缺少 '}'）");
        bool stmt_terminates = false;
        if (!emit_stmt(stmt_terminates)) return false;
    }
    if (!match(Tok::r_brace)) return bail("块未闭合（缺少 '}'）");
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
    if (match(Tok::semicolon)) {
        if (fn_result_ != wasm::ValType::empty) return bail("值函数里的 `return;` 不在子集内");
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
    if (!coerce(value, fn_result_)) return false;
    if (value.type != fn_result_) return bail("返回表达式类型与声明不一致");
    if (!match(Tok::semicolon)) return bail("return 语句缺少 ';'");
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
        const auto index = alloc_local(value.type);
        cb_.local_set(index);
        declare_name(name, Binding{index, value.type});
        return expect_semicolon();
    }
    if (match(Tok::colon)) {
        wasm::ValType type = wasm::ValType::empty;
        if (!parse_type(type)) return false;
        if (!match(Tok::eq)) return bail("局部声明必须是 `x: T = expr;`");
        ValueTy value{};
        if (!emit_expr(value, type)) return false;
        if (value.type == wasm::ValType::empty) return bail("绑定到 void 表达式");
        if (!coerce(value, type)) return false;
        if (value.type != type) return bail("初始值类型与声明的局部类型不一致");
        const auto index = alloc_local(type);
        cb_.local_set(index);
        declare_name(name, Binding{index, type});
        return expect_semicolon();
    }
    if (!match(Tok::eq)) return bail("该声明/赋值形态不在子集内");
    const Binding* found = lookup_local(name);
    if (found == nullptr) return bail("赋值目标不是本函数已声明的局部（全局/字段赋值不在子集内）");
    const Binding target = *found;
    ValueTy value{};
    if (!emit_expr(value, target.type)) return false;
    if (value.type == wasm::ValType::empty) return bail("赋值右侧是 void 表达式");
    if (!coerce(value, target.type)) return false;
    if (value.type != target.type) return bail("赋值右侧类型与局部变量不一致");
    cb_.local_set(target.index);
    return expect_semicolon();
}

auto Emitter::emit_break_continue(bool is_break) -> bool {
    (void)take();
    if (loops_.empty()) return bail("break/continue 不在循环内（交给语法层报错）");
    if (kind() == Tok::identifier) return bail("带标签的 break/continue 不在子集内");
    if (!match(Tok::semicolon)) return bail("break/continue 缺少 ';'");
    const auto ctx = loops_.back();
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

auto Emitter::reserve_slot(std::string_view name, wasm::FuncType type, SourcePos pos, bool deduced)
    -> std::uint32_t {
    FnSlot slot{};
    slot.name = name;
    slot.type = std::move(type);
    slot.pos = pos;
    slot.deduced = deduced;
    // 占位：立刻在函数索引空间里占一格（declare_func 追加 ⇒ 返回的索引就是槽下标）。
    const auto index = builder_.declare_func(slot.type);
    slots_.push_back(std::move(slot));
    by_name_.emplace(name, index);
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
                                 bool& deduced, SourcePos& pos, std::size_t& next) const -> bool {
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
            if (!scan_type_at(i, result)) return false;
            type.results.push_back(result);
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
        if (k == Tok::identifier && i + 2 <= last && toks()[i + 1].kind == Tok::colon &&
            toks()[i + 2].kind == Tok::l_paren) {
            std::string_view name{};
            wasm::FuncType type{};
            bool deduced = false;
            SourcePos pos{};
            std::size_t next = i;
            if (!scan_one_signature(i, name, type, deduced, pos, next)) {
                return bail("顶层签名收集失败（该文件不在直发子集内）");
            }
            if (slot_of(name) == kNoSlot) (void)reserve_slot(name, std::move(type), pos, deduced);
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

auto Emitter::emit_toplevel_function() -> bool {
    const Token name_tok = at();
    const auto name = text();
    (void)take();  // 名字
    if (!match(Tok::colon)) return bail("顶层声明形态不在子集内（只支持函数定义）");
    if (kind() != Tok::l_paren) return bail("顶层声明不是函数（子集只支持函数定义）");

    // 形参表：`(a: i32, b: i32)`
    wasm::FuncType type{};
    std::vector<std::string_view> param_names{};
    (void)take();  // '('
    if (kind() != Tok::r_paren) {
        for (;;) {
            if (kind() != Tok::identifier) return bail("形参名必须是标识符");
            const auto param_name = text();
            (void)take();
            if (!match(Tok::colon)) {
                return bail("形参必须写成 `名字: 类型`（修饰符 in/out/inout 不在子集内）");
            }
            wasm::ValType param_type = wasm::ValType::empty;
            if (!parse_type(param_type)) return false;
            param_names.push_back(param_name);
            type.params.push_back(param_type);
            if (match(Tok::comma)) continue;
            break;
        }
    }
    if (!match(Tok::r_paren)) return bail("形参表缺少 ')'");

    if (match(Tok::arrow)) {
        if (kind() == Tok::identifier && text() == "_") {
            return bail("返回类型推导 `-> _` 不在本子集内（只有被前向引用时才有 E_SEM_0008）");
        }
        wasm::ValType result = wasm::ValType::empty;
        if (!parse_type(result)) return false;
        type.results.push_back(result);
    }

    // 函数槽：已被签名收集预留过就复用（索引不变），否则现在占一格。
    const bool was_reserved = slot_of(name) != kNoSlot;
    std::uint32_t index = slot_of(name);
    if (index == kNoSlot) {
        index = reserve_slot(name, type, pos_of(name_tok), false);
    } else if (!(slots_[index].type == type)) {
        return bail("函数签名与前向签名收集不一致");
    }
    FnSlot& slot = slots_[index];

    // 原型（`f: (a: i32) -> i32;`）：
    //   * 被前向引用预留过 ⇒ 允许留空，模块收尾报 E_SEM_0002（初稿 §12.1 的槽位断言）；
    //   * 没人引用过 ⇒ 子集外（AST 路径会报它自己的 E_LOW_0300），整体回退。
    if (match(Tok::semicolon)) {
        if (slot.defined) return bail("重复的函数定义");
        if (!was_reserved) return bail("函数原型（无函数体）不在子集内");
        return true;
    }
    if (!match(Tok::eq)) return bail("函数声明缺少 '='（子集只支持 `= { ... }` / `= expr;`）");
    // —— 函数体：新作用域、新 local 区段、新指令缓冲 ——
    cb_ = wasm::CodeBuilder{};
    locals_.clear();
    scopes_.clear();
    scopes_.emplace_back();
    loops_.clear();
    open_labels_ = 0;
    param_count_ = static_cast<std::uint32_t>(type.params.size());
    expr_depth_ = 0;
    fn_result_ = type.results.empty() ? wasm::ValType::empty : type.results[0];
    for (std::size_t p = 0; p < param_names.size(); ++p) {
        declare_name(param_names[p], Binding{static_cast<std::uint32_t>(p), type.params[p]});
    }

    bool terminates = false;
    if (kind() == Tok::l_brace) {
        if (!emit_block(terminates)) return false;
    } else {
        // 简写体 `= expr;`：值函数的尾值即返回值；void 函数丢弃值。
        ValueTy value{};
        if (!emit_expr(value, fn_result_)) return false;
        if (fn_result_ == wasm::ValType::empty) {
            if (value.type != wasm::ValType::empty) cb_.drop();
        } else {
            if (!coerce(value, fn_result_)) return false;
            if (value.type != fn_result_) return bail("函数体表达式类型与返回类型不一致");
            cb_.return_();
        }
        terminates = true;
    }
    (void)match(Tok::semicolon);  // `};` 允许
    if (fn_result_ != wasm::ValType::empty && !terminates) {
        return bail("值函数的函数体没有显式 return（子集要求显式 return）");
    }
    if (open_labels_ != 0) return bail("内部错误：控制块未配平");
    // 值函数的所有路径都以 `return` 收尾时，函数体末尾的"落点"在**语法上**仍可达
    // （最后一条语句是 if 的 `end`，块类型为空）。发一条 `unreachable` 把校验器的
    // 栈状态切到多态：合法、且代价 1 字节；一旦真有条路径漏了 return，它会立刻 trap，
    // 而不是把栈上的垃圾当返回值。
    if (fn_result_ != wasm::ValType::empty && terminates) cb_.unreachable();
    cb_.end();  // 函数体结束
    builder_.define_func(index, locals_, std::move(cb_).take());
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
    const auto main_slot = slot_of("main");
    if (main_slot != kNoSlot) {
        builder_.add_export("_start", wasm::ExternKind::func, main_slot);
        builder_.add_export("main", wasm::ExternKind::func, main_slot);
        result.has_main = true;
    }
    result.outcome = Outcome::compiled;
    result.wasm = builder_.finish();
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
        if (kind() == Tok::identifier) {
            // 只接受 `名字 : (` 的函数定义/原型；其余顶层声明整体回退。
            if (kind(1) == Tok::colon && kind(2) == Tok::l_paren) {
                if (!emit_toplevel_function()) return finish_module();
                continue;
            }
            (void)bail("顶层声明不在子集内（只支持 `名字: (参数) -> 类型 = { ... }`）");
            return finish_module();
        }
        (void)bail("顶层形态不在子集内（只支持 import 与函数定义）");
        return finish_module();
    }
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
