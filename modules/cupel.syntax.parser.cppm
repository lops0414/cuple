// cupel.syntax:parser —— 手写递归下降 + Pratt（对称协程形态，§2.4.3 / §2.4.6）。
// 每个文法产生式 = 一个 Task<NodeId> 协程，递归用 co_await 走对称转移，因此极深嵌套不爆原生栈。
// 表达式优先级只有 Pratt 一条路径：禁止 parse_term/parse_factor 式分层写法（§2.4.6-D）。
export module cupel.syntax:parser;

import std;
import cupel.core;
import :ast;
import :lex;
import :coro;

export namespace cupel::syntax {

/// 解析预算（§2.4.6-E）：超限给诊断而不是崩栈/OOM。
struct ParseOptions {
    std::uint32_t max_depth = 65536;          // 语法嵌套层数上限
    std::size_t max_bytes = 256u * 1024u * 1024u;  // arena 字节预算
};

/// 解析产物：AST + 诊断。允许 ok=false 时 ast 部分可用（错误恢复）。
struct ParseResult {
    std::shared_ptr<Ast> ast{};
    std::vector<Diagnostic> diagnostics{};
    std::uint32_t max_depth_seen{};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 从源码直接解析（内部先做批量词法）。
[[nodiscard]] auto parse(std::shared_ptr<const SourceFile> src, ParseOptions opt = {}) -> ParseResult;

/// 从已有 token 流解析（单测与 golden 用）。
[[nodiscard]] auto parse_tokens(TokenStream ts, ParseOptions opt = {}) -> ParseResult;

namespace detail {

/// 绑定力（binding power）：一处定义，全语言生效。
/// 数值顺序对齐 ref/cppfront/source/parse.h 的 expression(precedence) 层级。
struct BindingPower {
    int left{};
    int right{};
};

inline constexpr BindingPower kNoBinding{0, 0};
inline constexpr int kAssignBp = 5;      // 右结合：left == right
inline constexpr int kPrefixBp = 120;    // 一元前缀只吃 postfix（130）
inline constexpr int kPostfixBp = 130;   // 调用/索引/成员

[[nodiscard]] constexpr auto binding_power(Tok k) noexcept -> BindingPower {
    switch (k) {
        // 右结合：递归入口取 kAssignBp - 1，下一层仍能吃下同优先级运算符
        case Tok::eq:
        case Tok::plus_eq:
        case Tok::minus_eq:
        case Tok::star_eq:
        case Tok::slash_eq:
        case Tok::percent_eq: return {kAssignBp, kAssignBp - 1};
        case Tok::pipe_pipe: return {10, 11};
        case Tok::amp_amp: return {20, 21};
        case Tok::pipe: return {30, 31};
        case Tok::caret: return {40, 41};
        case Tok::amp: return {50, 51};
        case Tok::eq_eq:
        case Tok::bang_eq: return {60, 61};
        case Tok::lt:
        case Tok::lt_eq:
        case Tok::gt:
        case Tok::gt_eq:
        case Tok::spaceship: return {70, 71};
        case Tok::shl:
        case Tok::shr: return {80, 81};
        case Tok::plus:
        case Tok::minus: return {90, 91};
        case Tok::star:
        case Tok::slash:
        case Tok::percent: return {100, 101};
        case Tok::l_paren:
        case Tok::l_square:
        case Tok::dot:
        case Tok::arrow: return {kPostfixBp, kPostfixBp};
        // `<-`：唯一新增的中缀运算符（§2.4.6-D）。落在"赋值之上、`||`（10）之下"，
        // 左结合。草案写的是"低于赋值、高于比较"，但那样 `x := <-ch` 的前缀形态
        // 与 `ch <- v` 会共用同一个绑定力区间，反而更难解释；落地口径记在 docs/deviations.md。
        case Tok::l_arrow: return {kAssignBp + 1, kAssignBp + 2};
        default: return kNoBinding;
    }
}

/// 中缀记号 → 运算符。
[[nodiscard]] constexpr auto to_op(Tok k) noexcept -> Op {
    switch (k) {
        case Tok::plus: return Op::add;
        case Tok::minus: return Op::sub;
        case Tok::star: return Op::mul;
        case Tok::slash: return Op::div;
        case Tok::percent: return Op::mod;
        case Tok::shl: return Op::shl;
        case Tok::shr: return Op::shr;
        case Tok::amp: return Op::bit_and;
        case Tok::pipe: return Op::bit_or;
        case Tok::caret: return Op::bit_xor;
        case Tok::amp_amp: return Op::logical_and;
        case Tok::pipe_pipe: return Op::logical_or;
        case Tok::eq_eq: return Op::eq;
        case Tok::bang_eq: return Op::ne;
        case Tok::lt: return Op::lt;
        case Tok::lt_eq: return Op::le;
        case Tok::gt: return Op::gt;
        case Tok::gt_eq: return Op::ge;
        case Tok::eq: return Op::assign;
        case Tok::plus_eq: return Op::add_assign;
        case Tok::minus_eq: return Op::sub_assign;
        case Tok::star_eq: return Op::mul_assign;
        case Tok::slash_eq: return Op::div_assign;
        case Tok::percent_eq: return Op::mod_assign;
        default: return Op::none;
    }
}

/// 内建类型关键字 → Prim。
[[nodiscard]] constexpr auto prim_of(Tok k) noexcept -> Prim {
    switch (k) {
        case Tok::kw_void: return Prim::void_;
        case Tok::kw_bool: return Prim::bool_;
        case Tok::kw_int8: return Prim::int8;
        case Tok::kw_int16: return Prim::int16;
        case Tok::kw_int32: return Prim::int32;
        case Tok::kw_int64: return Prim::int64;
        case Tok::kw_uint8: return Prim::uint8;
        case Tok::kw_uint16: return Prim::uint16;
        case Tok::kw_uint32: return Prim::uint32;
        case Tok::kw_uint64: return Prim::uint64;
        case Tok::kw_float32: return Prim::float32;
        case Tok::kw_float64: return Prim::float64;
        case Tok::kw_char8: return Prim::char8;
        case Tok::kw_char16: return Prim::char16;
        case Tok::kw_string: return Prim::string_;
        case Tok::kw_type: return Prim::type_;
        case Tok::kw_int: return Prim::int32;
        case Tok::kw_uint: return Prim::uint32;
        case Tok::kw_f32: return Prim::float32;
        case Tok::kw_f64: return Prim::float64;
        case Tok::kw_i8: return Prim::int8;
        case Tok::kw_i16: return Prim::int16;
        case Tok::kw_i32: return Prim::int32;
        case Tok::kw_i64: return Prim::int64;
        case Tok::kw_u8: return Prim::uint8;
        case Tok::kw_u16: return Prim::uint16;
        case Tok::kw_u32: return Prim::uint32;
        case Tok::kw_u64: return Prim::uint64;
        // Cpp1 基本类型名（common.md「Fundamental data types」，v0.17 ㉞）。
        // 宽度按 wasm32 目标 ABI：long = 32 位，longlong = 64 位；多字名用单字别名。
        case Tok::kw_short: return Prim::int16;
        case Tok::kw_ushort: return Prim::uint16;
        case Tok::kw_long: return Prim::int32;
        case Tok::kw_ulong: return Prim::uint32;
        case Tok::kw_longlong: return Prim::int64;
        case Tok::kw_ulonglong: return Prim::uint64;
        case Tok::kw_float: return Prim::float32;
        case Tok::kw_double: return Prim::float64;
        case Tok::kw_char: return Prim::char8;
        case Tok::kw_schar: return Prim::char8;
        case Tok::kw_uchar: return Prim::char8;
        case Tok::kw_char8_t: return Prim::char8;
        case Tok::kw_char16_t: return Prim::char16;
        default: return Prim::invalid;
    }
}

/// 可出现在限定名/类型名位置上的记号（标识符 + 内建类型关键字）。
[[nodiscard]] constexpr auto is_name_tok(Tok k) noexcept -> bool {
    if (k == Tok::identifier) return true;
    return prim_of(k) != Prim::invalid;
}

/// 标准库类型名（含 `std::` 限定）→ Prim。这些是编译器内建的宿主句柄类型（§8）。
[[nodiscard]] constexpr auto std_type_of(std::string_view name) noexcept -> Prim {
    if (name == "std::string") return Prim::string_;
    // `std::error`：v0.22 是 message 字符串别名；v0.23 起是独立的 {code,category,message}
    // 句柄类型（4 字节句柄 → 宿主堆 16 字节块），不再与 string 混用（§10）。
    if (name == "std::error") return Prim::error_;
    if (name == "std::fs::File") return Prim::file_;
    if (name == "std::mutex") return Prim::mutex_;
    if (name == "std::unique_lock") return Prim::lock_;
    if (name == "std::vector") return Prim::vector_;
    // `std::span<T>`（§9.5）：非拥有视图，(ptr,len) 跨边界映射的语言侧类型。
    if (name == "std::span") return Prim::span_;
    if (name == "std::optional") return Prim::optional_;
    if (name == "std::pair") return Prim::pair_;
    if (name == "std::map") return Prim::map_;
    if (name == "std::set") return Prim::set_;
    if (name == "std::unique_ptr") return Prim::unique_ptr_;
    if (name == "std::expected") return Prim::expected_;
    if (name == "std::atomic") return Prim::atomic_;
    if (name == "std::condition_variable") return Prim::condvar_;
    if (name == "std::scoped_lock") return Prim::lock_;   // 与 unique_lock 同形（RAII 加锁）
    // `chan<T>`：类型构造子走 type 语法位，不新增关键字（§2.4.6 表 1 第 2 条）
    if (name == "chan") return Prim::chan_;
    return Prim::invalid;
}

/// 泛型实例需要的类型实参个数（0 = 不是泛型构造子）。
[[nodiscard]] constexpr auto generic_arity(Prim p) noexcept -> std::size_t {
    switch (p) {
        case Prim::vector_:
        case Prim::span_:
        case Prim::optional_:
        case Prim::unique_ptr_:
        case Prim::atomic_:
        case Prim::chan_: return 1;
        case Prim::pair_: return 2;
        case Prim::map_: return 2;
        case Prim::set_: return 1;
        case Prim::expected_: return 2;
        default: return 0;
    }
}

/// 语法分析器：持有 token 游标与 AST。单个实例只服务一次解析（无全局状态）。
class Parser {
public:
    Parser(TokenStream ts, ParseOptions opt)
        : ts_(std::move(ts)), ast_(std::make_shared<Ast>()), opt_(opt) {}

    [[nodiscard]] auto run() -> ParseResult {
        coro::ArenaScope scope{arena_};
        auto root = parse_file();
        auto id = root.run();
        ast_->set_root(id);
        ParseResult r{};
        r.ast = ast_;
        r.diagnostics = std::move(diags_);
        r.max_depth_seen = max_depth_seen_;
        for (auto& d : ts_.diagnostics) r.diagnostics.push_back(d);
        return r;
    }

    [[nodiscard]] auto arena_bytes() const noexcept -> std::size_t { return arena_.bytes_used(); }

private:
    // —— 游标 ——
    [[nodiscard]] auto peek(std::uint32_t ahead = 0) const noexcept -> const Token& {
        const auto i = cursor_ + ahead;
        return i < ts_.tokens.size() ? ts_.tokens[i] : ts_.tokens.back();
    }
    [[nodiscard]] auto kind(std::uint32_t ahead = 0) const noexcept -> Tok { return peek(ahead).kind; }
    auto take() noexcept -> Token {
        if (cursor_ >= ts_.tokens.size()) return ts_.tokens.back();
        const auto t = ts_.tokens[cursor_++];
        last_end_ = t.off + t.len;
        return t;
    }

    /// 当前记号是否与上一个记号**紧邻**（中间没有空白）。
    /// 用途：区分 `T{}`（值初始化）与 `if x { }`（空格后的块）。
    [[nodiscard]] auto tight() const noexcept -> bool {
        return cursor_ > 0 && peek().off == last_end_;
    }
    [[nodiscard]] auto check(Tok k) const noexcept -> bool { return kind() == k; }
    [[nodiscard]] auto at_end() const noexcept -> bool { return kind() == Tok::eof; }

    auto match(Tok k) noexcept -> bool {
        if (check(k)) {
            take();
            return true;
        }
        return false;
    }

    [[nodiscard]] auto span_of(const Token& t) const noexcept -> Span {
        return Span{t.off, static_cast<std::uint32_t>(t.off + t.len)};
    }

    void report(ErrCode code, const Token& t, std::string msg) {
        if (diags_.size() < kMaxDiagnostics) {
            auto pos = ts_.src ? ts_.src->pos_of(t.off) : SourcePos{};
            diags_.push_back(Diagnostic{code, pos, span_of(t), std::move(msg)});
        }
    }

    void error_expected(Tok expected) {
        std::string msg = "期望 '";
        msg += tok_name(expected);
        msg += "'，实际是 '";
        msg += tok_name(kind());
        msg += "'";
        report(ErrCode::syn_expected_token, peek(), std::move(msg));
    }

    auto expect(Tok expected) noexcept -> bool {
        if (match(expected)) return true;
        error_expected(expected);
        return false;
    }

    /// 泛型实参收尾：`std::vector<std::unique_ptr<Shape>>` 的 `>>` 在词法上是**一个**
    /// `shr`（词法层不感知模板上下文，这与 cppfront 的 scanner 一致）。语法层在
    /// "期望 `>`" 的位置把它就地拆成两个 `>` 记号：当前记号缩成 1 字节的 `gt`，
    /// 紧跟插入另一半。只在泛型收尾处调用，所以 `a >> b` 的右移语义不受影响。
    auto split_shr_into_gt() noexcept -> bool {
        if (ts_.tokens.empty() || cursor_ >= ts_.tokens.size()) return false;
        auto head = ts_.tokens[cursor_];
        if (head.kind != Tok::shr) return false;
        Token tail = head;
        tail.off += 1;
        tail.len = 1;
        tail.kind = Tok::gt;
        head.len = 1;
        head.kind = Tok::gt;
        ts_.tokens[cursor_] = head;
        ts_.tokens.insert(ts_.tokens.begin() + static_cast<std::ptrdiff_t>(cursor_) + 1, tail);
        return true;
    }

    /// `expect(Tok::gt)` 的泛型实参版本：额外接受 `>>` 的拆分。
    auto expect_generic_close() noexcept -> bool {
        if (match(Tok::gt)) return true;
        if (split_shr_into_gt()) {
            take();
            return true;
        }
        error_expected(Tok::gt);
        return false;
    }

    /// 深度预算（§2.4.6-E）；超限后不再深入，直接返回空节点。
    struct DepthGuard {
        Parser* p;
        bool ok;
        explicit DepthGuard(Parser* self) : p(self) {
            ++p->depth_;
            if (p->depth_ > p->max_depth_seen_) p->max_depth_seen_ = p->depth_;
            ok = p->depth_ <= p->opt_.max_depth;
            if (!ok && !p->depth_reported_) {
                p->depth_reported_ = true;
                p->report(ErrCode::syn_nesting_too_deep, p->peek(),
                          std::format("嵌套过深：上限 {} 层", p->opt_.max_depth));
            }
        }
        ~DepthGuard() { --p->depth_; }
        DepthGuard(const DepthGuard&) = delete;
        DepthGuard& operator=(const DepthGuard&) = delete;
    };

    [[nodiscard]] auto budget_ok() -> bool {
        if (arena_.bytes_used() > opt_.max_bytes) {
            if (!budget_reported_) {
                budget_reported_ = true;
                report(ErrCode::syn_parse_budget, peek(), "解析内存预算耗尽");
            }
            return false;
        }
        return true;
    }

    // —— 词法辅助：字面量求值 ——
    [[nodiscard]] auto int_value(const Token& t) -> std::int64_t {
        std::int64_t v = 0;
        if (parse_int_literal(ts_.text_of(t), v) != ErrCode::none) return 0;
        return v;
    }
    [[nodiscard]] auto float_value(const Token& t) -> double {
        double v = 0;
        if (parse_float_literal(ts_.text_of(t), v) != ErrCode::none) return 0;
        return v;
    }
    [[nodiscard]] auto string_value(const Token& t) -> std::uint32_t {
        auto text = ts_.text_of(t);
        // R"delim(...)delim"：直接取括号之间的内容，不做转义
        if ((t.flags & kTokIsRawCpp) != 0 && text.size() >= 3 && text[0] == 'R' &&
            text[1] == '"') {
            const auto open = text.find('(', 2);
            if (open != std::string_view::npos) {
                const auto delim = text.substr(2, open - 2);
                const std::string close = ")" + std::string{delim} + "\"";
                if (text.size() >= open + 1 + close.size() &&
                    text.compare(text.size() - close.size(), close.size(), close) == 0) {
                    const auto body =
                        text.substr(open + 1, text.size() - open - 1 - close.size());
                    return ast_->add_string(std::string{body});
                }
            }
        }
        if (text.size() >= 2 && (text.front() == '"') && text.back() == '"') {
            text = text.substr(1, text.size() - 2);
        }
        std::string tmp;
        const bool raw = (t.flags & kTokIsRawString) != 0;
        if (unescape_string(text, tmp, raw) != ErrCode::none) tmp = std::string{text};
        return ast_->add_string(tmp);
    }

    // —— 产生式（全部为协程）——
    auto parse_file() -> coro::Task<NodeId>;
    auto parse_item() -> coro::Task<NodeId>;
    auto parse_declaration() -> coro::Task<NodeId>;
    /// `T: [@value] type = { 成员 / 成员函数 }`（§2.1 类型定义）
    auto parse_type_decl(std::uint32_t name, const Token& name_tok) -> coro::Task<NodeId>;
    auto parse_throw() -> coro::Task<NodeId>;
    auto parse_try() -> coro::Task<NodeId>;
    auto parse_stmt() -> coro::Task<NodeId>;
    auto parse_block() -> coro::Task<NodeId>;
    /// 多值解包声明：`(q, r) := f(...);`（F22 多值返回）
    auto parse_multi_decl() -> coro::Task<NodeId>;
    auto parse_unsafe_block() -> coro::Task<NodeId>;
    auto parse_while() -> coro::Task<NodeId>;
    auto parse_for() -> coro::Task<NodeId>;
    /// `fiber f(args);`（§6.3）
    auto parse_fiber() -> coro::Task<NodeId>;
    /// cpp2 无捕获 lambda：`:(...) -> T = { ... }`（intro 是 `:` 或兼容形态的 `[]`）
    auto parse_lambda(const Token& intro) -> coro::Task<NodeId>;
    /// `select { case ... }`（§6.3）
    auto parse_select() -> coro::Task<NodeId>;
    /// `inspect (e) { is 模式 => 块 ... }`（§2.4 expressions.md）
    auto parse_inspect() -> coro::Task<NodeId>;
    auto parse_if() -> coro::Task<NodeId>;
    auto parse_if_tail(NodeId node) -> coro::Task<bool>;
    auto parse_expression(int min_bp) -> coro::Task<NodeId>;
    auto parse_prefix() -> coro::Task<NodeId>;
    auto parse_if_expression() -> coro::Task<NodeId>;

    // —— 字符串插值（§2.1 `(expr)$`）——
    /// 字面量 token → `string_lit`，或（含 `(expr)$` 时）`interp_string`
    /// 其子节点按"字面块 / 表达式"交替排列。
    auto make_string_node(const Token& t) -> NodeId;
    /// 在**共享 AST** 上就地解析一段表达式文本（插值内容）。
    /// 用独立 Parser 实例 + 独立 arena，因此不污染父解析器的游标与深度状态。
    auto parse_interp_fragment(std::string_view text, const Token& at) -> NodeId;

    // —— 非递归辅助（类型与参数表：深度由 parse_type 自身预算保护）——
    [[nodiscard]] auto parse_type() -> TypeId;
    /// 游标 index 处是否像"类型起点"（用于 '->' 后的类型/表达式消歧）。
    [[nodiscard]] auto type_starts_at(std::size_t index) const noexcept -> bool;
    /// 游标 index 处的括号里是否有**顶层逗号**（用于区分 `return (expr)` 与
    /// 多值返回 `return (a, b)`；括号/方括号/花括号内的逗号不算）。
    [[nodiscard]] auto paren_has_top_level_comma(std::size_t index) const noexcept -> bool;
    /// 游标处是否是 `(name, name, ...) :=` 形态（多值解包声明）。
    [[nodiscard]] auto tuple_decl_shape() const noexcept -> bool;
    [[nodiscard]] auto parse_param_list(NodeId func) -> coro::Task<bool>;
    void parse_sync();  // panic-mode 同步

    static constexpr std::size_t kMaxDiagnostics = 64;

    TokenStream ts_{};
    std::shared_ptr<Ast> ast_{};
    ParseOptions opt_{};
    coro::Arena arena_{};
    std::vector<Diagnostic> diags_{};
    std::uint32_t cursor_{};
    std::uint32_t last_end_{};
    std::uint32_t depth_{};
    bool in_type_body_{false};
    NodeId current_fn_ = kNoNode;      // 当前正在解析的函数（lambda 提升的挂靠点）
    std::uint32_t lambda_count_ = 0;   // 合成函数名编号
    std::uint32_t max_depth_seen_{};
    bool depth_reported_{};
    bool budget_reported_{};
    /// 类型别名表：`name : type == Target;` 把名字直接映射到目标类型 id。
    /// 别名在 parse_type 里就地展开，因此语义分析/降级看到的仍是具体类型。
    std::unordered_map<std::uint32_t, TypeId> type_aliases_{};
    /// `using n::f;` 的名字别名：表达式里的 `f` 解析成 `n::f`。
    std::unordered_map<std::uint32_t, std::uint32_t> using_aliases_{};
};

}  // namespace detail

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace detail {

auto Parser::type_starts_at(std::size_t index) const noexcept -> bool {
    if (index >= ts_.tokens.size()) return false;
    const auto k = ts_.tokens[index].kind;
    if (prim_of(k) != Prim::invalid) return true;
    if (k == Tok::star || k == Tok::kw_const) return true;
    // 多值返回类型 `-> (q: i64, r: i64)`（F22）：括号里是「名字: 类型」表。
    // 必须在下面的「分组函数类型」判断之前：它同样以 `(` 开头，但第二个记号是名字。
    if (k == Tok::l_paren && index + 2 < ts_.tokens.size() &&
        is_name_tok(ts_.tokens[index + 1].kind) &&
        ts_.tokens[index + 2].kind == Tok::colon) {
        return true;
    }
    // 分组函数类型 `((T) -> R)`：只有 `(` 后紧跟 `(` 才当类型，
    // 避免和“表达式体以括号开头”（`-> (x + 1)`）混淆。
    if (k == Tok::l_paren && index + 1 < ts_.tokens.size() &&
        ts_.tokens[index + 1].kind == Tok::l_paren) {
        return true;
    }
    if (k != Tok::identifier) return false;
    // 用户类型名（含 `std::` 限定名）：只有整串名字后面紧跟 '=' 或 ';' 才是类型，
    // 否则是表达式（`f: (x:int) -> x * x` 的简写体，§2.1）。
    std::size_t i = index + 1;
    while (i + 1 < ts_.tokens.size() && ts_.tokens[i].kind == Tok::colon_colon &&
           is_name_tok(ts_.tokens[i + 1].kind)) {
        i += 2;
    }
    if (i >= ts_.tokens.size()) return false;
    // 泛型实例 `std::expected<i64, std::string>`：跳过配平的尖括号再看结尾
    if (ts_.tokens[i].kind == Tok::lt) {
        int depth = 0;
        for (; i < ts_.tokens.size(); ++i) {
            const auto k2 = ts_.tokens[i].kind;
            if (k2 == Tok::lt) {
                ++depth;
            } else if (k2 == Tok::gt) {
                if (--depth == 0) {
                    ++i;
                    break;
                }
            } else if (k2 == Tok::shr) {
                // `vector<vector<T>>`：`>>` 一次关掉两层（拆分留给 parse_type 做）
                depth -= 2;
                if (depth <= 0) {
                    ++i;
                    break;
                }
            } else if (k2 == Tok::eof) {
                return false;
            }
        }
        if (i >= ts_.tokens.size()) return false;
    }
    return ts_.tokens[i].kind == Tok::eq || ts_.tokens[i].kind == Tok::semicolon;
}

auto Parser::paren_has_top_level_comma(std::size_t index) const noexcept -> bool {
    if (index >= ts_.tokens.size() || ts_.tokens[index].kind != Tok::l_paren) return false;
    int depth = 0;
    for (std::size_t i = index; i < ts_.tokens.size(); ++i) {
        switch (ts_.tokens[i].kind) {
            case Tok::l_paren:
            case Tok::l_square:
            case Tok::l_brace:
                ++depth;
                break;
            case Tok::r_paren:
            case Tok::r_square:
            case Tok::r_brace:
                --depth;
                if (depth == 0) return false;  // 括号已闭合：没有顶层逗号
                break;
            case Tok::comma:
                if (depth == 1) return true;
                break;
            case Tok::eof:
                return false;
            default: break;
        }
    }
    return false;
}

auto Parser::tuple_decl_shape() const noexcept -> bool {
    if (cursor_ >= ts_.tokens.size() || ts_.tokens[cursor_].kind != Tok::l_paren) return false;
    std::size_t i = cursor_ + 1;
    if (i >= ts_.tokens.size() || !is_name_tok(ts_.tokens[i].kind)) return false;
    for (;;) {
        if (i >= ts_.tokens.size() || !is_name_tok(ts_.tokens[i].kind)) return false;
        ++i;
        if (i < ts_.tokens.size() && ts_.tokens[i].kind == Tok::comma) {
            ++i;
            continue;
        }
        break;
    }
    if (i >= ts_.tokens.size() || ts_.tokens[i].kind != Tok::r_paren) return false;
    ++i;
    return i < ts_.tokens.size() && ts_.tokens[i].kind == Tok::colon_eq;
}

auto Parser::parse_type() -> TypeId {
    if (!budget_ok()) return kInvalidType;
    switch (kind()) {
        case Tok::star: {
            take();
            auto inner = parse_type();
            TypeRef t{};
            t.prim = Prim::pointer;
            t.pointee = inner;
            return ast_->add_type(t);
        }
        case Tok::l_paren: {
            // 多值返回类型 `-> (q: i64, r: i64)`（F22）：名字 + ':' + 类型列表。
            // 名字只作文档；调用点用 `(q, r) := f(...)` 自己起名。
            if (is_name_tok(kind(1)) && kind(2) == Tok::colon) {
                take();  // '('
                std::vector<TypeId> parts;
                for (;;) {
                    if (!is_name_tok(kind())) {
                        error_expected(Tok::identifier);
                        return kInvalidType;
                    }
                    take();  // 分量名（未使用）
                    if (!expect(Tok::colon)) return kInvalidType;
                    auto pt = parse_type();
                    if (pt == kInvalidType) return kInvalidType;
                    parts.push_back(pt);
                    if (!match(Tok::comma)) break;
                    if (check(Tok::r_paren)) break;  // 容错：允许末尾逗号
                }
                if (!expect(Tok::r_paren)) return kInvalidType;
                if (parts.size() < 2) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           "多值返回至少需要两个分量（单值请直接写类型）");
                    return kInvalidType;
                }
                TypeRef r{};
                r.prim = Prim::multi_;
                r.args = ast_->add_type_args(std::move(parts));
                return ast_->add_type(r);
            }
            // `((T) -> R)`：外层括号是**分组**，里面是完整的函数类型。
            // 典型写法：函数返回一个函数值 `mk: () -> ((i64) -> i64)`。
            // 不加这条规则时，外层 `(` 会被当成参数表，内层 `(i64)` 又被当成
            // “参数为函数类型”的完整函数类型，最后在 `->` 处报错（2026-11-26）。
            if (kind(1) == Tok::l_paren) {
                take();  // 外层左括号
                auto inner = parse_type();
                if (inner == kInvalidType) return kInvalidType;
                if (!expect(Tok::r_paren)) return kInvalidType;
                return inner;
            }
            // 函数类型 `(T1, T2) -> R`（§2.8）：参数类型列表 + 返回类型。
            take();  // 左括号
            std::vector<TypeId> params;
            if (!check(Tok::r_paren)) {
                for (;;) {
                    auto p = parse_type();
                    if (p == kInvalidType) return kInvalidType;
                    params.push_back(p);
                    if (!match(Tok::comma)) break;
                }
            }
            if (!expect(Tok::r_paren)) return kInvalidType;
            if (!expect(Tok::arrow)) {
                report(ErrCode::syn_unexpected_token, peek(), "函数类型需要 `-> 返回类型`");
                return kInvalidType;
            }
            auto ret = parse_type();
            if (ret == kInvalidType) return kInvalidType;
            params.push_back(ret);
            TypeRef t{};
            t.prim = Prim::function_;
            t.args = ast_->add_type_args(std::move(params));
            return ast_->add_type(t);
        }
        case Tok::kw_const: {
            take();
            return parse_type();  // v0.1：const 只作标记，不改变类型标识
        }
        default: break;
    }
    if (auto p = prim_of(kind()); p != Prim::invalid) {
        take();
        TypeRef t{};
        t.prim = p;
        return ast_->add_type(t);
    }
    if (check(Tok::identifier)) {
        auto t = take();
        std::string text{ts_.text_of(t)};
        // 限定名：std::string / std::fs::File / 用户命名空间
        while (check(Tok::colon_colon)) {
            take();
            if (!is_name_tok(kind())) {
                error_expected(Tok::identifier);
                return kInvalidType;
            }
            text += "::";
            text += ts_.text_of(take());
        }
        if (auto p = std_type_of(text); p != Prim::invalid) {
            TypeRef r{};
            r.prim = p;
            if (const auto want_n = generic_arity(p); want_n != 0) {
                // `std::expected<T, E>`（§23.5）两个实参；`std::vector<T>`（§8）与
                // `std::unique_ptr<T>`（§22）各一个实参。
                std::vector<TypeId> args;
                if (check(Tok::lt)) {
                    take();
                    for (;;) {
                        auto a = parse_type();
                        if (a == kInvalidType) return kInvalidType;
                        args.push_back(a);
                        if (!match(Tok::comma)) break;
                    }
                    if (!expect_generic_close()) return kInvalidType;
                }
                if (args.size() != want_n) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           std::format("{} 需要 {} 个类型实参，实际 {}", text, want_n, args.size()));
                    return kInvalidType;
                }
                r.args = ast_->add_type_args(std::move(args));
            }
            return ast_->add_type(r);
        }
        // 类型别名：`name : type == Target;` 在解析期就地展开
        const auto name_id = ast_->intern(text);
        if (auto it = type_aliases_.find(name_id); it != type_aliases_.end()) {
            return it->second;
        }
        // 未识别的名字交给 sema：它才持有类型声明表（单遍解析无法前向判定）
        TypeRef r{};
        r.prim = Prim::user;
        r.pointee = name_id;
        return ast_->add_type(r);
    }
    report(ErrCode::syn_unexpected_token, peek(),
           std::format("期望类型，实际是 '{}'", tok_name(kind())));
    take();
    return kInvalidType;
}

auto Parser::parse_param_list(NodeId func) -> coro::Task<bool> {
    if (!expect(Tok::l_paren)) co_return false;
    if (match(Tok::r_paren)) co_return true;
    for (;;) {
        if (check(Tok::r_paren)) break;
        const auto start_tok = peek();
        Pass pass = Pass::copy;
        bool override_this = false;
        bool final_this = false;
        bool virtual_this = false;
        // `final` / `virtual` 是上下文关键字（只在 this 修饰位置生效，不进关键字表）
        if (check(Tok::identifier) && ts_.text_of(peek()) == "final") {
            take();
            final_this = true;
        } else if (check(Tok::identifier) && ts_.text_of(peek()) == "virtual") {
            take();
            virtual_this = true;
        } else if (check(Tok::identifier) && ts_.text_of(peek()) == "implicit") {
            // `implicit`（types.md）：在 Cpp1 里控制构造函数是否 explicit。
            // cupel 没有隐式转换（转换一律写 `as`），所以这里**只接受语法**，无语义影响。
            take();
        }
        switch (kind()) {
            case Tok::kw_in: pass = Pass::in; take(); break;
            case Tok::kw_inout: pass = Pass::inout; take(); break;
            case Tok::kw_move: pass = Pass::move_; take(); break;
            case Tok::kw_out: pass = Pass::out; take(); break;
            case Tok::kw_forward: pass = Pass::forward; take(); break;
            case Tok::kw_copy: pass = Pass::copy; take(); break;
            case Tok::kw_override:
                // `override this`：声明"这是对基类虚函数的实现"（§2.1）。
                // 它是**静态**标注：sema 用它校验签名与基类一致，运行时零成本。
                // 注意这里用 break 而不是 continue：override_this 是**本轮循环**的局部变量，
                // continue 会直接进下一轮、把刚设的标记丢掉。
                take();
                override_this = true;
                break;
            default: break;
        }
        if (check(Tok::kw_this)) {
            // `this` 是隐式接收者：类型由所属类型决定，sema 填
            const auto t = take();
            auto p = ast_->make(NodeKind::param, span_of(t));
            ast_->node(p).a = ast_->intern("this");
            ast_->node(p).b = kInvalidType;
            ast_->node(p).pass = pass;
            ast_->node(p).flags |= kFlagThisParam;
            if (override_this) ast_->node(func).flags |= kFlagOverride;
            if (final_this) {
                // `final this` 是「final override」：既实现基类虚函数又禁止再覆盖
                ast_->node(func).flags |= kFlagFinal;
                ast_->node(func).flags |= kFlagOverride;
            }
            if (virtual_this) ast_->node(func).flags |= kFlagVirtual;
            ast_->add_child(func, p);
            if (!match(Tok::comma)) break;
            continue;
        }
        if (!check(Tok::identifier)) {
            report(ErrCode::syn_bad_parameter, peek(), "参数缺少名字");
            parse_sync();
            co_return false;
        }
        auto name_tok = take();
        // 变长参数 `xs...: T`：函数内 xs 是 std::vector<T>（调用点把实参收进容器）
        const bool variadic = match(Tok::ellipsis);
        TypeId type = kInvalidType;
        bool type_pack = false;
        if (match(Tok::colon)) {
            // `x: _`（§2.9 deduced 形参）：与省略 `: 类型` 等价——形参类型留空，
            // 由调用点实参（泛型函数）或期望函数类型（泛型 lambda）定型。
            if (check(Tok::identifier) && ts_.text_of(peek()) == "_") {
                take();
            } else {
                type = parse_type();
                // 类型参数包展开 `xs: Ts...`：`...` 在**类型之后**（值变长 `xs...: T` 的 `...` 在名字之后）。
                if (match(Tok::ellipsis)) type_pack = true;
            }
            // v0.20 参数后缀糖：T' = in，T& = inout，T&& = move。
            if (match(Tok::apostrophe)) {
                pass = Pass::in;
            } else if (match(Tok::amp_amp)) {
                pass = Pass::move_;
            } else if (match(Tok::amp)) {
                pass = Pass::inout;
            }
        }
        auto p = ast_->make(NodeKind::param, span_of(start_tok));
        if (variadic) ast_->node(p).flags |= kFlagVariadic;
        // 类型包展开 `xs: Ts...`：复用 kFlagVariadic（flags 的 16 位已满）；
        // sema 靠「形参类型是包名」与值变长 `xs...: T`（具体类型）区分。
        if (type_pack) ast_->node(p).flags |= kFlagVariadic;
        ast_->node(p).a = ast_->intern(ts_.text_of(name_tok));
        ast_->node(p).b = type;
        ast_->node(p).pass = pass;
        ast_->add_child(func, p);
        // 参数默认值（v0.20）：`f:(x: int = 0)`，默认表达式作为 param 的子节点。
        if (match(Tok::eq)) {
            auto def = co_await parse_expression(0);
            if (def != kNoNode) ast_->add_child(p, def);
        }
        if (!match(Tok::comma)) break;
    }
    co_return expect(Tok::r_paren);
}

auto Parser::parse_file() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto start = peek();
    auto file = ast_->make(NodeKind::file, span_of(start));
    while (!at_end() && budget_ok()) {
        const auto before = diags_.size();
        const auto pos_before = cursor_;
        auto item = co_await parse_item();
        if (item != kNoNode) {
            ast_->add_child(file, item);
        } else if (diags_.size() != before) {
            parse_sync();
        }
        // 进度不变式：每一轮至少消耗一个 token（否则任何解析缺陷都会变成死循环）
        if (cursor_ == pos_before && !at_end()) (void)take();
    }
    co_return file;
}

auto Parser::parse_item() -> coro::Task<NodeId> {
    DepthGuard g{this};
    // `C: concept = <expr>;` 或 `C: concept = (T) -> bool = { return <谓词>; };`（§2.9）。
    // concept 是上下文关键字（按名字识别）；谓词支持常量布尔、`T is X`、`sizeof(T)`、
    // `has_member(T, v)` 及其 `&&`/`||`/`!` 组合。
    if (check(Tok::identifier) && kind(1) == Tok::colon && kind(2) == Tok::identifier &&
        ts_.text_of(peek(2)) == "concept" && kind(3) == Tok::eq) {
        const auto cname = take();   // C
        take();                      // :
        take();                      // concept
        take();                      // =
        // cpp2 形态：`C: concept = (T[: type]) -> bool = { return <谓词>; };`
        // 参数名记在 concept_decl.b；老形态 `C: concept = <谓词>;` 仍保留（b = 0）。
        const bool concept_signature =
            check(Tok::l_paren) && kind(1) == Tok::identifier &&
            ((kind(2) == Tok::r_paren && kind(3) == Tok::arrow) ||
             (kind(2) == Tok::colon && kind(3) == Tok::kw_type &&
              kind(4) == Tok::r_paren && kind(5) == Tok::arrow));
        std::uint32_t cparam = 0;
        NodeId body = kNoNode;
        const bool starts_with_sizeof = check(Tok::identifier) &&
                                        ts_.text_of(peek()) == "sizeof" &&
                                        kind(1) == Tok::l_paren;
        if (concept_signature) {
            take();  // '('
            cparam = ast_->intern(ts_.text_of(take()));  // T
            if (match(Tok::colon)) {
                if (!expect(Tok::kw_type)) co_return kNoNode;
            }
            if (!expect(Tok::r_paren) || !expect(Tok::arrow)) co_return kNoNode;
            if (check(Tok::kw_bool)) {
                take();
            } else {
                report(ErrCode::syn_unexpected_token, peek(),
                       "concept 的返回类型必须是 bool："
                       "`C: concept = (T) -> bool = { ... };`");
                co_return kNoNode;
            }
            if (!expect(Tok::eq)) co_return kNoNode;
            if (!check(Tok::l_brace)) {
                error_expected(Tok::l_brace);
                co_return kNoNode;
            }
            const auto blk = co_await parse_block();
            if (blk == kNoNode) co_return kNoNode;
            // 目前只接受「单条 return」的谓词体：不引入概念体内的局部变量/控制流，
            // 保证 concept 求值只看类型、没有运行期副作用（超出范围时明确报错）。
            const auto stmts = ast_->children(blk);
            if (stmts.size() == 1 && ast_->node(stmts[0]).kind == NodeKind::return_stmt) {
                const auto rets = ast_->children(stmts[0]);
                if (rets.size() == 1) body = rets[0];
            }
            if (body == kNoNode) {
                report(ErrCode::syn_invalid_decl, cname,
                       "concept 体目前只支持单条 `return <类型谓词>;`（例如 "
                       "`return T is integer;`、`return has_member(T, v);`、"
                       "`return sizeof(T) == 4;`）");
                co_return kNoNode;
            }
        } else if ((check(Tok::identifier) && kind(1) == Tok::kw_is) || starts_with_sizeof) {
            // `T is X`（可与 `&&`/`||` 组合）：类型谓词是 concept 的核心形态
            auto atom = [&]() -> NodeId {
                // `sizeof(T) <比较> <整数字面量>`（§2.9，2026-11-26）：concept 的尺寸谓词。
                if (check(Tok::identifier) && ts_.text_of(peek()) == "sizeof" &&
                    kind(1) == Tok::l_paren) {
                    const auto st = take();  // sizeof
                    take();                  // (
                    // 括号里既可以是类型参数名（`sizeof(T)`，用被检查类型求尺寸），
                    // 也可以是具体标量类型（`sizeof(i32)`，直接取标量宽度）。
                    std::uint32_t pname = 0;
                    std::uint32_t pprim = 0;
                    if (const auto pp = prim_of(kind()); pp != Prim::invalid) {
                        pprim = static_cast<std::uint32_t>(pp);
                        take();
                    } else if (check(Tok::identifier)) {
                        pname = ast_->intern(ts_.text_of(take()));
                    } else {
                        report(ErrCode::syn_unexpected_token, peek(),
                               "sizeof 谓词需要类型参数名或标量类型，例如 sizeof(T) == 4");
                        return kNoNode;
                    }
                    if (!expect(Tok::r_paren)) return kNoNode;
                    const auto sz = ast_->make(NodeKind::sizeof_type, span_of(st));
                    ast_->node(sz).a = pname;
                    ast_->node(sz).b = pprim;
                    Op cmp = Op::none;
                    switch (kind()) {
                        case Tok::eq_eq: cmp = Op::eq; break;
                        case Tok::bang_eq: cmp = Op::ne; break;
                        case Tok::lt: cmp = Op::lt; break;
                        case Tok::lt_eq: cmp = Op::le; break;
                        case Tok::gt: cmp = Op::gt; break;
                        case Tok::gt_eq: cmp = Op::ge; break;
                        default:
                            report(ErrCode::syn_unexpected_token, peek(),
                                   "sizeof 谓词后面需要比较运算符（== != < <= > >=）");
                            return kNoNode;
                    }
                    const auto opk = take();
                    if (!check(Tok::int_lit)) {
                        report(ErrCode::syn_unexpected_token, peek(),
                               "sizeof 谓词的右侧必须是整数字面量");
                        return kNoNode;
                    }
                    const auto num = take();
                    const auto lit = ast_->make(NodeKind::int_lit, span_of(num));
                    ast_->node(lit).a = ast_->add_int(int_value(num));
                    const auto bin = ast_->make(NodeKind::binary, span_of(opk));
                    ast_->node(bin).op = cmp;
                    ast_->add_child(bin, sz);
                    ast_->add_child(bin, lit);
                    return bin;
                }
                const auto tp = take();
                take();  // is
                const auto ty = parse_type();
                if (ty == kInvalidType) return kNoNode;
                auto n = ast_->make(NodeKind::is_type_test, span_of(tp));
                ast_->node(n).a = ast_->intern(ts_.text_of(tp));
                ast_->node(n).b = ty;
                return n;
            };
            body = atom();
            while (body != kNoNode && (check(Tok::amp_amp) || check(Tok::pipe_pipe))) {
                const auto opk = take();
                const auto rhs = atom();
                if (rhs == kNoNode) co_return kNoNode;
                auto bin = ast_->make(NodeKind::binary, span_of(opk));
                ast_->node(bin).op = (opk.kind == Tok::amp_amp) ? Op::logical_and : Op::logical_or;
                ast_->add_child(bin, body);
                ast_->add_child(bin, rhs);
                body = bin;
            }
        } else {
            body = co_await parse_expression(0);
        }
        if (body == kNoNode) co_return kNoNode;
        if (!expect(Tok::semicolon)) co_return kNoNode;
        auto node = ast_->make(NodeKind::concept_decl, span_of(cname));
        ast_->node(node).a = ast_->intern(ts_.text_of(cname));
        ast_->node(node).b = cparam;  // 0 = 老形态（条件里自带类型参数名）
        ast_->add_child(node, body);
        co_return node;
    }
    // `using n::f;`（顶层）：导入短名，后续表达式里的 `f` 解析成 `n::f`
    if (check(Tok::identifier) && ts_.text_of(peek()) == "using" &&
        kind(1) == Tok::identifier) {
        take();  // using
        std::string full{ts_.text_of(take())};
        while (match(Tok::colon_colon)) {
            if (!check(Tok::identifier)) {
                report(ErrCode::syn_invalid_decl, peek(), "期望 '::' 后的名字");
                co_return kNoNode;
            }
            full += "::";
            full += ts_.text_of(take());
        }
        if (!expect(Tok::semicolon)) co_return kNoNode;
        if (const auto pos = full.rfind("::"); pos != std::string::npos) {
            using_aliases_.emplace(ast_->intern(full.substr(pos + 2)), ast_->intern(full));
        }
        co_return kNoNode;
    }
    if (check(Tok::kw_module)) {
        take();
        // `module;`（无名）允许：单文件编译里它没有副作用。
        // `module foo;` / `module a.b;` / `module a::b;` 记下**模块身份**——
        // 多模块链接时这就是导出表的 key，**不按源文件名推断**（用户 2026-11-28 裁定）。
        if (check(Tok::semicolon)) {
            take();
            ast_->set_module_name({});
            co_return kNoNode;
        }
        std::string name;
        while (check(Tok::identifier) || check(Tok::kw_type)) {
            name += std::string{ts_.text_of(take())};
            if (check(Tok::colon_colon)) { take(); name += "::"; continue; }
            if (check(Tok::dot)) { take(); name += "."; continue; }
            break;
        }
        if (name.empty()) {
            report(ErrCode::syn_invalid_decl, peek(),
                   "`module` 后面要么是 `;`（无名模块），要么是模块名");
            co_return kNoNode;
        }
        if (!expect(Tok::semicolon)) co_return kNoNode;
        ast_->set_module_name(std::move(name));
        co_return kNoNode;
    }
    if (check(Tok::kw_import)) {
        const auto t = take();
        auto node = ast_->make(NodeKind::import_decl, span_of(t));
        std::string name;
        while (check(Tok::identifier) || check(Tok::kw_type)) {
            name += std::string{ts_.text_of(take())};
            if (match(Tok::colon_colon)) name += "::";
            else if (match(Tok::dot)) name += '.';
            else break;
        }
        if (name.empty()) {
            report(ErrCode::syn_unexpected_token, peek(), "import 后缺少模块名");
            parse_sync();
            co_return kNoNode;
        }
        ast_->node(node).a = ast_->intern(name);
        if (!expect(Tok::semicolon)) co_return kNoNode;
        co_return node;
    }
    co_return co_await parse_declaration();
}

auto Parser::parse_declaration() -> coro::Task<NodeId> {
    DepthGuard g{this};
    // `shared name: T = ...`（§6.3）：跨线程共享的模块级变量。
    // `static name: T = ...`（§22.3.1 第 6 条）：进程内一份存储、首次执行时初始化一次。
    // 两者都是**上下文关键字**：只有「修饰符 + 标识符 + ':'/':='」这种形状才当修饰符，
    // 因此 `shared: i64 = 0;` / `static: i64 = 0;`（名字就叫 shared/static 的变量）仍然可用。
    // 允许叠加（`shared static x: T`，顺序任意），但同一个修饰符不能写两遍。
    // 叠加时修饰符后面还跟着另一个修饰符，所以要同时看「1 个 token」与「2 个 token」
    // 两种位置上的 name + ':'/':=' 形状。
    const auto modifier_shape = [this]() -> bool {
        const auto is_name = [this](Tok k) {
            return k == Tok::identifier || (in_type_body_ && k == Tok::kw_this);
        };
        const auto is_sep = [](Tok k) { return k == Tok::colon || k == Tok::colon_eq; };
        if (is_name(kind(1)) && is_sep(kind(2))) return true;
        return kind(1) == Tok::identifier && is_name(kind(2)) && is_sep(kind(3));
    };
    bool is_shared = false;
    bool is_static = false;
    while (check(Tok::identifier) && modifier_shape()) {
        const auto text = ts_.text_of(peek());
        if (text == "shared" && !is_shared) {
            take();
            is_shared = true;
            continue;
        }
        if (text == "static" && !is_static) {
            take();
            is_static = true;
            continue;
        }
        break;
    }
    if (!check(Tok::identifier) && !(in_type_body_ && check(Tok::kw_this))) {
        report(ErrCode::syn_invalid_decl, peek(), "期望声明（identifier: type = ...）");
        co_return kNoNode;
    }
    const auto name_tok = take();
    auto name = ast_->intern(ts_.text_of(name_tok));

    // 运算符重载：`operator+` / `operator[]` … 与 cppfront 一致，词法层要求
    // `operator` 与符号**无空白相邻**，合并成一个标识符（lex.h:768-824）。
    // 这里在语法层做同样的事：看相邻 token，拼出 "operator@"。
    if (ts_.text_of(name_tok) == "operator" && name_tok.off + name_tok.len == peek().off) {
        std::string_view sym{};
        switch (peek().kind) {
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
            case Tok::amp: sym = "&"; break;
            case Tok::pipe: sym = "|"; break;
            case Tok::caret: sym = "^"; break;
            case Tok::tilde: sym = "~"; break;
            case Tok::bang: sym = "!"; break;
            case Tok::amp_amp: sym = "&&"; break;
            case Tok::pipe_pipe: sym = "||"; break;
            case Tok::l_square:
                // `operator[]`：必须是紧邻的空方括号
                take();
                if (!check(Tok::r_square)) {
                    error_expected(Tok::r_square);
                    co_return kNoNode;
                }
                take();
                name = ast_->intern("operator[]");
                break;
            default: break;
        }
        if (!sym.empty()) {
            take();
            name = ast_->intern(std::string{"operator"} + std::string{sym});
        }
    }

    // 限定名声明 `n::f: () -> int = ...`（§2.4 namespaces.md 的最小形态）：
    // 符号表按整名（"n::f"）登记，查找与调用不需要额外的作用域嵌套。
    if (!check(Tok::colon_eq) && check(Tok::colon_colon)) {
        std::string full{ts_.text_of(name_tok)};
        while (match(Tok::colon_colon)) {
            if (!check(Tok::identifier)) {
                report(ErrCode::syn_invalid_decl, peek(), "期望 '::' 后的名字");
                co_return kNoNode;
            }
            full += "::";
            full += ts_.text_of(take());
        }
        name = ast_->intern(full);
    }

    // y := 42   （类型推导）
    if (check(Tok::colon_eq)) {
        take();
        auto init = co_await parse_expression(0);
        auto node = ast_->make(NodeKind::decl, span_of(name_tok));
        ast_->node(node).a = name;
        ast_->node(node).flags |= 1u;  // 推导
        // 推导形态同样保留修饰符语义（`shared x := 0` / `static x := 0`）：
        // 早先这里只处理带类型的分支，修饰符会被静默丢掉。
        if (is_shared) ast_->node(node).flags |= kFlagShared;
        if (is_static) ast_->node(node).flags |= kFlagStatic;
        if (init != kNoNode) ast_->add_child(node, init);
        if (!expect(Tok::semicolon)) co_return kNoNode;
        co_return node;
    }

    if (!expect(Tok::colon)) co_return kNoNode;

    // `n: namespace = { ... }`（namespaces.md 的最小形态）：块内声明按 `n::` 前缀登记，
    // 不做作用域嵌套——符号表按整名查找，调用 `n::f()` 直接命中。
    if (check(Tok::identifier) && ts_.text_of(peek()) == "namespace" &&
        kind(1) == Tok::eq && kind(2) == Tok::l_brace) {
        take();  // namespace
        take();  // =
        take();  // {
        auto ns = ast_->make(NodeKind::namespace_decl, span_of(name_tok));
        ast_->node(ns).a = name;
        // `static n: namespace = {...}` 由 sema 的位置校验拒绝（不静默忽略）。
        if (is_static) ast_->node(ns).flags |= kFlagStatic;
        while (!check(Tok::r_brace) && !at_end() && budget_ok()) {
            auto m = co_await parse_declaration();
            if (m == kNoNode) co_return kNoNode;
            const auto member_name = ast_->name_text(ast_->node(m).a);
            ast_->node(m).a =
                ast_->intern(std::string{ast_->name_text(name)} + "::" + std::string{member_name});
            ast_->add_child(ns, m);
        }
        if (!expect(Tok::r_brace)) co_return kNoNode;
        match(Tok::semicolon);
        co_return ns;
    }

    // `<T: type>` 类型参数表（§2.9）：函数与泛型类型共用同一形态。
    std::vector<std::uint32_t> type_params{};
    /// 与 `type_params` 平行：该类型参数是否是**类型包**（`Ts...: type`）。
    std::vector<bool> type_params_pack{};
    /// 与 `type_params` 平行：约束名（`<T: C>` 的 `C`）；0 表示无约束（`<T: type>`）。
    std::vector<std::uint32_t> type_params_concept{};
    if (check(Tok::lt)) {
        take();  // '<'
        for (;;) {
            if (!check(Tok::identifier)) {
                error_expected(Tok::identifier);
                co_return kNoNode;
            }
            const auto tp_name = ast_->intern(ts_.text_of(take()));
            type_params.push_back(tp_name);
            type_params_pack.push_back(match(Tok::ellipsis));  // `Ts...: type`
            if (!expect(Tok::colon)) co_return kNoNode;
            if (check(Tok::kw_type)) {
                take();  // type
                type_params_concept.push_back(0);
            } else if (check(Tok::identifier)) {
                // `<T: C>`：C 是 concept 名或内置类型类（integer/floating/numeric/bool/string），
                // 约束在实例化点用实参类型求值（见 cupel.sema 的 eval_named_constraint）。
                type_params_concept.push_back(ast_->intern(ts_.text_of(take())));
            } else {
                report(ErrCode::syn_unexpected_token, peek(),
                       "类型参数只支持 `<T: type>` 或 `<T: 约束名>`");
                co_return kNoNode;
            }
            if (!match(Tok::comma)) break;
        }
        if (!expect(Tok::gt)) co_return kNoNode;
    }

    // T: [@value] type = { ... } —— 只在文件作用域（类型不能嵌套定义）
    if (!in_type_body_ && (check(Tok::at) || check(Tok::kw_type))) {
        auto td = co_await parse_type_decl(name, name_tok);
        if (td != kNoNode) {
            // `static T: type = {...}` 不是合法声明：标记打在 type_decl 上，
            // 由 sema 的 static 位置校验给出明确诊断（不静默接受）。
            if (is_static) ast_->node(td).flags |= kFlagStatic;
            for (std::size_t i = 0; i < type_params.size(); ++i) {
                auto p = ast_->make(NodeKind::type_param, span_of(name_tok));
                ast_->node(p).a = type_params[i];
                if (i < type_params_concept.size() && type_params_concept[i] != 0) {
                    ast_->node(p).b = type_params_concept[i];  // 约束名（0 = 无约束）
                }
                if (i < type_params_pack.size() && type_params_pack[i]) {
                    ast_->node(p).flags |= kFlagVariadic;  // 类型包
                }
                ast_->add_child(td, p);
            }
        }
        co_return td;
    }

    // f: (params) -> ret = body
    if (check(Tok::l_paren)) {
        auto fn = ast_->make(NodeKind::func_decl, span_of(name_tok));
        ast_->node(fn).a = name;
        // `static f: (...) = ...` 不是合法声明：标记由 sema 的 static 位置校验拒绝。
        if (is_static) ast_->node(fn).flags |= kFlagStatic;
        for (std::size_t i = 0; i < type_params.size(); ++i) {
            auto p = ast_->make(NodeKind::type_param, span_of(name_tok));
            ast_->node(p).a = type_params[i];
            if (i < type_params_concept.size() && type_params_concept[i] != 0) {
                ast_->node(p).b = type_params_concept[i];  // 约束名（0 = 无约束）
            }
            if (i < type_params_pack.size() && type_params_pack[i]) {
                ast_->node(p).flags |= kFlagVariadic;  // 类型包
            }
            ast_->add_child(fn, p);
        }
        if (!co_await parse_param_list(fn)) co_return kNoNode;
        const auto outer_fn = current_fn_;
        current_fn_ = fn;  // 函数体内的 lambda 提升为它的子声明（λ-lifting）

        // 契约子句（§2.1）：`pre(条件)` / `post(条件)`，紧跟在参数表之后。
        // `pre`/`post` 是**上下文关键字**（按名字识别，不进关键字表，§2.5 门禁不动）：
        // 这个位置本来只允许 `->` / `=`，标识符跟 `(` 组合没有歧义。
        while (check(Tok::identifier) && kind(1) == Tok::l_paren &&
               (ts_.text_of(peek()) == "pre" || ts_.text_of(peek()) == "post")) {
            const bool is_pre = (ts_.text_of(peek()) == "pre");
            const auto ct = take();  // pre / post
            take();                  // '('
            // 返回值绑定 `post(r: 条件)`：r 在条件里代表返回值（§2.1）。
            // pre 没有返回值可绑，只认条件形态。
            bool has_binding = false;
            std::uint32_t rname = 0;
            if (check(Tok::identifier) && kind(1) == Tok::colon) {
                if (is_pre) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           "pre 没有返回值可绑定（只有 post(r: 条件)）");
                    co_return kNoNode;
                }
                has_binding = true;
                rname = ast_->intern(ts_.text_of(peek()));
                take();  // r
                take();  // ':'
            }
            auto cond = co_await parse_expression(0);
            if (cond == kNoNode) co_return kNoNode;
            if (!expect(Tok::r_paren)) co_return kNoNode;
            auto cn = ast_->make(NodeKind::contract, span_of(ct));
            ast_->node(cn).flags = (is_pre ? 1u : 2u) | (has_binding ? 4u : 0u);
            ast_->node(cn).a = rname;  // 绑定名（has_binding 时有效）
            ast_->add_child(cn, cond);
            ast_->add_child(fn, cn);
        }

        // '->' 之后二选一：返回类型（后跟 '='）或表达式体简写（cpp2 的 g: (x:int) -> x*x 形态）
        if (kind() == Tok::arrow && !type_starts_at(cursor_ + 1)) {
            take();  // '->'
            auto e = co_await parse_expression(0);
            if (e == kNoNode) co_return kNoNode;
            auto block = ast_->make(NodeKind::block, ast_->node(e).span);
            auto stmt = ast_->make(NodeKind::expr_stmt, ast_->node(e).span);
            ast_->node(stmt).flags |= 2u;
            ast_->add_child(stmt, e);
            ast_->add_child(block, stmt);
            ast_->add_child(fn, block);
            ast_->node(fn).flags |= 2u;  // 返回类型由表达式推导
            TypeRef v{};
            v.prim = Prim::void_;
            ast_->node(fn).b = ast_->add_type(v);
            match(Tok::semicolon);
            co_return fn;
        }

        TypeId ret = kInvalidType;
        bool deduced_return = false;
        if (match(Tok::arrow)) {
            if (check(Tok::identifier) && ts_.text_of(peek()) == "_") {
                take();
                deduced_return = true;
            } else {
                ret = parse_type();
            }
        }
        if (ret == kInvalidType && !deduced_return) {
            TypeRef v{};
            v.prim = Prim::void_;
            ret = ast_->add_type(v);
        }
        ast_->node(fn).b = ret;

        // `requires <条件>`（declarations.md）：编译期约束，false 时该声明不可用。
        // `requires` 是上下文关键字（按名字识别），条件用普通表达式语法。
        if (check(Tok::identifier) && ts_.text_of(peek()) == "requires") {
            const auto rt = take();
            // 条件里禁止赋值：`=` 是函数体分隔符，不能被当成赋值表达式吃掉
            auto cond = co_await parse_expression(kAssignBp);
            if (cond == kNoNode) co_return kNoNode;
            auto rc = ast_->make(NodeKind::requires_clause, span_of(rt));
            ast_->add_child(rc, cond);
            ast_->add_child(fn, rc);
        }

        if (match(Tok::eq)) {
            // 函数体：块或表达式
            if (check(Tok::l_brace)) {
                auto body = co_await parse_block();
                if (body != kNoNode) ast_->add_child(fn, body);
                match(Tok::semicolon);  // 函数定义后允许一个可选 ';'（容错写法）
            } else if (check(Tok::kw_unsafe)) {
                // f: () = unsafe { ... }：整个函数体都是 unsafe 的（§2.1）
                auto body = co_await parse_unsafe_block();
                if (body != kNoNode) ast_->add_child(fn, body);
                match(Tok::semicolon);
            } else {
                auto e = co_await parse_expression(0);
                auto block = ast_->make(NodeKind::block, span_of(name_tok));
                if (e != kNoNode) {
                    auto stmt = ast_->make(NodeKind::expr_stmt, ast_->node(e).span);
                    ast_->add_child(stmt, e);
                    ast_->add_child(block, stmt);
                }
                ast_->add_child(fn, block);
                if (!expect(Tok::semicolon)) co_return kNoNode;
            }
        } else if (match(Tok::semicolon)) {
            // 类型体里的"只声明不定义" = 纯虚成员（@interface 要求全部如此，§2.1）。
            // 文件作用域的裸声明在 v0.1 没有外部定义可链接，仍然拒绝。
            if (in_type_body_) {
                ast_->node(fn).flags |= kFlagNoBody;
                co_return fn;
            }
            report(ErrCode::low_unsupported, peek(), "v0.1 不支持只声明不定义的函数");
            co_return kNoNode;
        } else {
            error_expected(Tok::eq);
            current_fn_ = outer_fn;
            co_return kNoNode;
        }
        current_fn_ = outer_fn;
        co_return fn;
    }

    // x: int = 42（`x: int' = 42` 为 v0.20 常量声明）
    auto type = parse_type();
    const bool is_const = match(Tok::apostrophe);
    auto node = ast_->make(NodeKind::decl, span_of(name_tok));
    ast_->node(node).a = name;
    ast_->node(node).b = type;
    if (is_const) ast_->node(node).pass = Pass::const_;
    if (is_shared) ast_->node(node).flags |= kFlagShared;
    if (is_static) ast_->node(node).flags |= kFlagStatic;
    // 对象别名（`pi: f64 == 3.14`）：`==` 表示"同义词"，值不可变（等价于 `'` 常量）。
    // 与 `=` 的区别只在语义强调；实现上复用常量声明路径（FEAT-CONST-001）。
    const bool is_synonym = match(Tok::eq_eq);
    if (is_synonym) ast_->node(node).pass = Pass::const_;
    if (is_synonym || match(Tok::eq)) {
        if (check(Tok::l_brace)) {
            // `x: T = {}`：空值初始化（cpp2 的 value-init 形态，如 `std::optional<T> = {}`）。
            const auto lb = take();
            if (!expect(Tok::r_brace)) co_return kNoNode;
            auto init = ast_->make(NodeKind::default_init, span_of(lb));
            ast_->add_child(node, init);
        } else if (in_type_body_ && ts_.text_of(name_tok) == "this" &&
                   check(Tok::l_paren)) {
            // `this: Base = (a, b)`：**基类构造实参表**（§22 "派生构造先构造基类子对象"）。
            // 这里不能走普通表达式解析：`(a, b)` 不是合法表达式（逗号不是运算符），
            // 旧实现会直接报 `E_SYN_0101 期望 ) 实际是 ,`。
            // 解析成 call 节点（callee = 基类名字），lower 用它来调基类构造函数：
            // 单参数 `this: Base = (5)` 在旧路径里会被当成标量初始化值静默忽略构造函数。
            const auto lb = take();  // '('
            auto callee = ast_->make(NodeKind::name, span_of(name_tok));
            const auto bt = ast_->type(type);
            ast_->node(callee).a = bt.prim == Prim::user ? bt.pointee : name;
            auto call = ast_->make(NodeKind::call, span_of(lb));
            ast_->add_child(call, callee);
            if (!check(Tok::r_paren)) {
                for (;;) {
                    auto arg = co_await parse_expression(0);
                    if (arg == kNoNode) co_return kNoNode;
                    ast_->add_child(call, arg);
                    if (!match(Tok::comma)) break;
                }
            }
            if (!expect(Tok::r_paren)) co_return kNoNode;
            ast_->add_child(node, call);
        } else {
            auto init = co_await parse_expression(0);
            if (init != kNoNode) ast_->add_child(node, init);
        }
    }
    if (!expect(Tok::semicolon)) co_return kNoNode;
    co_return node;
}

auto Parser::parse_type_decl(std::uint32_t name, const Token& name_tok) -> coro::Task<NodeId> {
    DepthGuard g{this};
    auto node = ast_->make(NodeKind::type_decl, span_of(name_tok));
    ast_->node(node).a = name;
    while (check(Tok::at)) {
        take();
        if (!check(Tok::identifier)) {
            error_expected(Tok::identifier);
            co_return kNoNode;
        }
        const auto ann = take();
        const auto text = ts_.text_of(ann);
        if (text == "value") ast_->node(node).flags |= kFlagValueType;
        else if (text == "interface") ast_->node(node).flags |= kFlagInterface;
        // v0.21 §22.2：旧的引用语义标注已经删除（图类型由类型引用图自动判定）。
        // 这里只保留"拒绝旧写法"的诊断：不置任何 flag、不把它当可用注解。
        else if (text == "managed") {
            report(ErrCode::sema_type_mismatch, ann,
                   "`@managed` 已在 v0.21 删除：图类型由类型引用图自动判定（§22.2），"
                   "请删除该标注");
        }
        // §2.2 枚举：`Color: @enum type = { red; green; blue; }`（cppfront 形态）。
        else if (text == "enum") ast_->node(node).flags |= kFlagEnum;
        else {
            report(ErrCode::low_unsupported, ann,
                   std::format("未知注解 '@{}'（支持 @value / @interface / @enum）", text));
        }
    }
    if ((ast_->node(node).flags & kFlagEnum) != 0 &&
        (ast_->node(node).flags & (kFlagValueType | kFlagInterface)) != 0) {
        report(ErrCode::syn_invalid_decl, name_tok,
               "@enum 不能与 @value / @interface 组合：枚举是独立的标量类型");
        co_return kNoNode;
    }
    if (!expect(Tok::kw_type)) co_return kNoNode;
    // `requires <条件>`（类型特化）：与函数声明同一条解析路径。
    // 同名的多个泛型类型声明按条件分组，实例化时优先选满足条件的那个。
    if (check(Tok::identifier) && ts_.text_of(peek()) == "requires") {
        const auto rt = take();
        NodeId cond = kNoNode;
        // 类型特化的条件通常是类型谓词 `T is X`（与 concept 体同形）。
        if (check(Tok::identifier) && kind(1) == Tok::kw_is) {
            const auto tp = take();
            take();  // is
            const auto ty = parse_type();
            if (ty == kInvalidType) co_return kNoNode;
            cond = ast_->make(NodeKind::is_type_test, span_of(tp));
            ast_->node(cond).a = ast_->intern(ts_.text_of(tp));
            ast_->node(cond).b = ty;
        } else {
            cond = co_await parse_expression(kAssignBp);
        }
        if (cond == kNoNode) co_return kNoNode;
        auto rc = ast_->make(NodeKind::requires_clause, span_of(rt));
        ast_->add_child(rc, cond);
        ast_->add_child(node, rc);
    }
    if (match(Tok::semicolon)) {  // 前置声明
        if ((ast_->node(node).flags & kFlagEnum) != 0) {
            report(ErrCode::syn_invalid_decl, name_tok,
                   "@enum 需要完整定义：`T: @enum type = { 成员; ... };`");
            co_return kNoNode;
        }
        ast_->node(node).flags |= kFlagForward;
        co_return node;
    }
    if (match(Tok::eq_eq)) {  // 类型别名：name : type == Target;
        if ((ast_->node(node).flags & kFlagEnum) != 0) {
            report(ErrCode::syn_invalid_decl, name_tok,
                   "@enum 是独立类型，不能写成类型别名（`==`）");
            co_return kNoNode;
        }
        const auto target = parse_type();
        if (target == kInvalidType) co_return kNoNode;
        ast_->node(node).b = target;
        type_aliases_.emplace(name, target);
        match(Tok::semicolon);
        co_return node;
    }
    if (!expect(Tok::eq)) co_return kNoNode;
    if (!check(Tok::l_brace)) {
        error_expected(Tok::l_brace);
        co_return kNoNode;
    }
    take();
    // 枚举体：只有 `名字;`，值按声明顺序从 0 递增（不加 `= 值`——那会引出
    // "显式值能否重复/跳号/超出底层宽度"一串语义，先明确拒绝而不是静默）。
    if ((ast_->node(node).flags & kFlagEnum) != 0) {
        while (!check(Tok::r_brace) && !at_end() && budget_ok()) {
            if (!check(Tok::identifier)) {
                report(ErrCode::syn_invalid_decl, peek(),
                       "枚举成员必须是标识符：`red; green; blue;`");
                co_return kNoNode;
            }
            const auto mt = take();
            auto member = ast_->make(NodeKind::enum_member, span_of(mt));
            ast_->node(member).a = ast_->intern(ts_.text_of(mt));
            ast_->add_child(node, member);
            if (check(Tok::eq)) {
                report(ErrCode::low_unsupported, peek(),
                       "枚举成员暂不支持显式值；值按声明顺序从 0 递增");
                co_return kNoNode;
            }
            if (!expect(Tok::semicolon)) co_return kNoNode;
        }
        if (!expect(Tok::r_brace)) co_return kNoNode;
        match(Tok::semicolon);
        co_return node;
    }
    const bool prev = in_type_body_;
    in_type_body_ = true;
    while (!check(Tok::r_brace) && !at_end() && budget_ok()) {
        const auto before = cursor_;
        const auto before_diags = diags_.size();
        auto m = co_await parse_declaration();
        if (m != kNoNode) ast_->add_child(node, m);
        else if (diags_.size() != before_diags) parse_sync();
        if (cursor_ == before && !at_end()) (void)take();
    }
    in_type_body_ = prev;
    if (!expect(Tok::r_brace)) co_return kNoNode;
    match(Tok::semicolon);
    co_return node;
}

auto Parser::parse_inspect() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // inspect
    auto node = ast_->make(NodeKind::inspect_stmt, span_of(t));
    if (!expect(Tok::l_paren)) co_return kNoNode;
    auto e = co_await parse_expression(0);
    if (e != kNoNode) ast_->add_child(node, e);
    if (!expect(Tok::r_paren)) co_return kNoNode;
    if (!expect(Tok::l_brace)) co_return kNoNode;
    while (!check(Tok::r_brace) && !at_end() && budget_ok()) {
        if (!check(Tok::kw_is)) {
            error_expected(Tok::kw_is);
            co_return kNoNode;
        }
        const auto is_tok = take();
        auto arm = ast_->make(NodeKind::inspect_arm, span_of(is_tok));
        if (check(Tok::identifier) && ts_.text_of(peek()) == "_") {
            take();
            ast_->node(arm).a = static_cast<std::uint32_t>(InspectPatternKind::catchall);
        } else if (check(Tok::int_lit) || check(Tok::float_lit) || check(Tok::string_lit) ||
                   check(Tok::kw_true) || check(Tok::kw_false)) {
            const auto lit_tok = take();
            NodeId lit = kNoNode;
            switch (lit_tok.kind) {
                case Tok::int_lit: {
                    lit = ast_->make(NodeKind::int_lit, span_of(lit_tok));
                    ast_->node(lit).a = ast_->add_int(int_value(lit_tok));
                    break;
                }
                case Tok::float_lit: {
                    lit = ast_->make(NodeKind::float_lit, span_of(lit_tok));
                    ast_->node(lit).a = ast_->add_float(float_value(lit_tok));
                    break;
                }
                case Tok::string_lit: {
                    lit = make_string_node(lit_tok);
                    break;
                }
                case Tok::kw_true:
                case Tok::kw_false: {
                    lit = ast_->make(NodeKind::bool_lit, span_of(lit_tok));
                    ast_->node(lit).a = (lit_tok.kind == Tok::kw_true) ? 1u : 0u;
                    break;
                }
                default: break;
            }
            if (lit == kNoNode) co_return kNoNode;
            ast_->add_child(arm, lit);
            ast_->node(arm).a = static_cast<std::uint32_t>(InspectPatternKind::literal);
        } else {
            // 类型模式 `is T`：语法与普通类型一样（`is std::string` / `is Box`）
            const auto ty = parse_type();
            if (ty == kInvalidType) co_return kNoNode;
            ast_->node(arm).b = ty;
            ast_->node(arm).a = static_cast<std::uint32_t>(InspectPatternKind::type);
        }
        if (!expect(Tok::fat_arrow)) co_return kNoNode;
        auto body = co_await parse_block();
        if (body == kNoNode) co_return kNoNode;
        ast_->add_child(arm, body);
        ast_->add_child(node, arm);
    }
    if (!expect(Tok::r_brace)) co_return kNoNode;
    match(Tok::semicolon);
    co_return node;
}

auto Parser::parse_throw() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // throw
    auto node = ast_->make(NodeKind::throw_stmt, span_of(t));
    if (!expect(Tok::l_paren)) co_return kNoNode;
    auto e = co_await parse_expression(0);
    if (e != kNoNode) ast_->add_child(node, e);
    if (!expect(Tok::r_paren)) co_return kNoNode;
    match(Tok::semicolon);
    co_return node;
}

auto Parser::parse_try() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // try
    auto node = ast_->make(NodeKind::try_stmt, span_of(t));
    if (!check(Tok::l_brace)) {
        error_expected(Tok::l_brace);
        co_return kNoNode;
    }
    auto body = co_await parse_block();
    if (body != kNoNode) ast_->add_child(node, body);
    while (check(Tok::identifier) && ts_.text_of(peek()) == "catch") {
        const auto ct = take();
        auto clause = ast_->make(NodeKind::catch_clause, span_of(ct));
        if (!expect(Tok::l_paren)) co_return kNoNode;
        if (!check(Tok::identifier)) {
            error_expected(Tok::identifier);
            co_return kNoNode;
        }
        auto var = take();
        if (ts_.text_of(var) == "_") {
            // catch(_)：cpp2 的通配捕获（§23.2）。不绑定名字、不声明类型。
            ast_->node(clause).flags |= kFlagCatchAll;
            if (!expect(Tok::r_paren)) co_return kNoNode;
        } else {
            ast_->node(clause).a = ast_->intern(ts_.text_of(var));
            if (!expect(Tok::colon)) co_return kNoNode;
            ast_->node(clause).b = parse_type();
            if (!expect(Tok::r_paren)) co_return kNoNode;
        }
        if (!check(Tok::l_brace)) {
            error_expected(Tok::l_brace);
            co_return kNoNode;
        }
        auto blk = co_await parse_block();
        if (blk != kNoNode) ast_->add_child(clause, blk);
        ast_->add_child(node, clause);
    }
    co_return node;
}

auto Parser::parse_stmt() -> coro::Task<NodeId> {
    DepthGuard g{this};
    if (!budget_ok()) co_return kNoNode;

    if (check(Tok::l_brace)) co_return co_await parse_block();

    // `outer: while ...` / `outer: for ...`（Cpp1 标签循环，§2.1）。
    // 只认"标签后面紧跟循环"的形态：`x: int = 1` 仍按声明解析，不与标签混淆。
    if (check(Tok::identifier) && kind(1) == Tok::colon &&
        (kind(2) == Tok::kw_while || kind(2) == Tok::kw_for)) {
        const auto lt = take();  // 标签名
        take();                  // ':'
        auto inner = check(Tok::kw_while) ? co_await parse_while() : co_await parse_for();
        if (inner == kNoNode) co_return kNoNode;
        ast_->node(inner).a = ast_->intern(ts_.text_of(lt));
        ast_->node(inner).flags |= kFlagHasLabel;
        co_return inner;
    }

    if (check(Tok::kw_while)) co_return co_await parse_while();

    if (check(Tok::kw_for)) co_return co_await parse_for();

    if (check(Tok::kw_if)) {
        auto e = co_await parse_if_expression();
        match(Tok::semicolon);
        co_return e;
    }

    if (check(Tok::kw_return)) {
        const auto t = take();
        auto node = ast_->make(NodeKind::return_stmt, span_of(t));
        if (!check(Tok::semicolon)) {
            // 多值返回 `return (a, b);`（F22）：顶层逗号列表 → 每个分量一个 child。
            // `return (expr);` 没有顶层逗号，仍按普通括号表达式解析（不改变老语义）；
            // `return ();`（默认构造作返回值）也走普通路径。
            if (check(Tok::l_paren) && paren_has_top_level_comma(cursor_)) {
                take();  // '('
                for (;;) {
                    auto e = co_await parse_expression(0);
                    if (e == kNoNode) co_return kNoNode;
                    ast_->add_child(node, e);
                    if (!match(Tok::comma)) break;
                }
                if (!expect(Tok::r_paren)) co_return kNoNode;
            } else {
                auto e = co_await parse_expression(0);
                if (e != kNoNode) ast_->add_child(node, e);
            }
        }
        if (!expect(Tok::semicolon)) co_return kNoNode;
        co_return node;
    }

    if (check(Tok::kw_break) || check(Tok::kw_continue)) {
        const bool is_break = check(Tok::kw_break);
        const auto t = take();
        auto node = ast_->make(is_break ? NodeKind::break_stmt : NodeKind::continue_stmt, span_of(t));
        // `break outer;` / `continue outer;`（可选标签）
        if (check(Tok::identifier)) {
            const auto lb = take();
            ast_->node(node).a = ast_->intern(ts_.text_of(lb));
            ast_->node(node).flags |= kFlagHasLabel;
        }
        if (!expect(Tok::semicolon)) co_return kNoNode;
        co_return node;
    }

    if (check(Tok::kw_unsafe)) co_return co_await parse_unsafe_block();

    // 释放语句：提前析构 unique_ptr 指向的对象并置空（§22，与新建对象配套）
    if (check(Tok::kw_delete)) {
        const auto dt = take();
        auto expr = co_await parse_expression(0);
        if (expr == kNoNode) co_return kNoNode;
        auto node = ast_->make(NodeKind::delete_stmt, span_of(dt));
        ast_->add_child(node, expr);
        if (!expect(Tok::semicolon)) co_return kNoNode;
        co_return node;
    }

    // `fiber f(args);`（§6.3）：只有语句形态，没有"fiber 表达式"——一个执行体的启动
    // 不产生可用的值。`fiber` 已在关键字表里（§2.4.6 表 1 第 1 条）。
    if (check(Tok::kw_fiber)) co_return co_await parse_fiber();

    // `select { case ... }`：上下文关键字（`select` 后必须紧跟 `{`），不占关键字名额。
    if (check(Tok::identifier) && kind(1) == Tok::l_brace && ts_.text_of(peek()) == "select") {
        co_return co_await parse_select();
    }

    // `inspect (e) { is 模式 => 块 ... }`（§2.4）
    if (check(Tok::kw_inspect)) co_return co_await parse_inspect();

    // throw(e) / try { } catch(e: T) { }：v0.1 用标识符识别（cpp2 里它们是库函数形态）
    if (check(Tok::identifier) && kind(1) == Tok::l_paren && ts_.text_of(peek()) == "throw") {
        co_return co_await parse_throw();
    }
    if (check(Tok::identifier) && kind(1) == Tok::l_brace && ts_.text_of(peek()) == "try") {
        co_return co_await parse_try();
    }

    if (check(Tok::kw_defer)) {
        report(ErrCode::low_unsupported, peek(), "defer 在 v0.1 子集中尚未实现（见 docs/features）");
        parse_sync();
        co_return kNoNode;
    }

    // 声明还是表达式：identifier 后跟 ':' / ':=' 即为声明。
    // `shared` / `static` 前缀同样是声明（上下文关键字）。修饰符可以叠加，所以
    // 要同时看「修饰符 + name + ':'」与「修饰符 + 修饰符 + name + ':'」两种形状。
    const auto is_modifier_tok = [this](int n) {
        return kind(n) == Tok::identifier &&
               (ts_.text_of(peek(n)) == "shared" || ts_.text_of(peek(n)) == "static");
    };
    const auto name_then_sep = [this](int n) {
        return kind(n) == Tok::identifier &&
               (kind(n + 1) == Tok::colon || kind(n + 1) == Tok::colon_eq);
    };
    const bool modifier_prefix =
        is_modifier_tok(0) && (name_then_sep(1) || (is_modifier_tok(1) && name_then_sep(2)));
    if (check(Tok::identifier) &&
        (kind(1) == Tok::colon || kind(1) == Tok::colon_eq || modifier_prefix)) {
        co_return co_await parse_declaration();
    }

    // 多值解包声明 `(q, r) := f(...);`（F22）：必须在表达式分派之前识别，
    // 否则 `(` 会被当成普通括号表达式、在逗号处报错。
    if (tuple_decl_shape()) co_return co_await parse_multi_decl();

    auto e = co_await parse_expression(0);
    if (e == kNoNode) co_return kNoNode;
    auto node = ast_->make(NodeKind::expr_stmt, ast_->node(e).span);
    ast_->add_child(node, e);
    if (match(Tok::semicolon)) co_return node;
    // cpp2 表达式导向：块/函数体的最后一个表达式可以不带 ';'，它就是该块的值
    if (check(Tok::r_brace)) {
        ast_->node(node).flags |= 2u;  // tail value
        co_return node;
    }
    error_expected(Tok::semicolon);
    co_return kNoNode;
}

/// 多值解包声明 `(q, r) := f(...);`（F22）。
/// 语法层只负责把名字和唯一的调用表达式装进 `multi_decl` 节点；名字的类型来自
/// 被调函数声明的返回分量（sema 填），lowering 一次调用、逆序写回各局部。
auto Parser::parse_multi_decl() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto start = peek();
    take();  // '('
    auto node = ast_->make(NodeKind::multi_decl, span_of(start));
    for (;;) {
        if (!check(Tok::identifier)) {
            report(ErrCode::syn_invalid_decl, peek(), "多值解包的名字必须是标识符");
            co_return kNoNode;
        }
        const auto t = take();
        auto nm = ast_->make(NodeKind::name, span_of(t));
        ast_->node(nm).a = ast_->intern(ts_.text_of(t));
        ast_->add_child(node, nm);
        if (!match(Tok::comma)) break;
    }
    if (!expect(Tok::r_paren)) co_return kNoNode;
    if (!expect(Tok::colon_eq)) co_return kNoNode;  // tuple_decl_shape 已确认是 ':='
    auto init = co_await parse_expression(0);
    if (init == kNoNode) co_return kNoNode;
    ast_->add_child(node, init);
    if (!expect(Tok::semicolon)) co_return kNoNode;
    co_return node;
}

/// `unsafe { ... }`：语句位置与函数体位置共用（§2.1 unsafe 隔离）。
auto Parser::parse_unsafe_block() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // 'unsafe'
    auto node = ast_->make(NodeKind::unsafe_block, span_of(t));
    if (!check(Tok::l_brace)) {
        error_expected(Tok::l_brace);
        co_return kNoNode;
    }
    auto body = co_await parse_block();
    if (body != kNoNode) ast_->add_child(node, body);
    co_return node;
}

auto Parser::parse_block() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto start = peek();
    if (!expect(Tok::l_brace)) co_return kNoNode;
    auto block = ast_->make(NodeKind::block, span_of(start));
    while (!check(Tok::r_brace) && !at_end()) {
        const auto before = diags_.size();
        const auto pos_before = cursor_;
        auto stmt = co_await parse_stmt();
        if (stmt != kNoNode) {
            ast_->add_child(block, stmt);
        } else if (diags_.size() != before) {
            parse_sync();
            if (check(Tok::eof)) break;
        }
        // 进度不变式（同上）：保证坏输入不会把解析器卡住
        if (cursor_ == pos_before && !check(Tok::r_brace) && !at_end()) (void)take();
    }
    expect(Tok::r_brace);
    co_return block;
}

auto Parser::parse_while() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // while
    auto node = ast_->make(NodeKind::while_stmt, span_of(t));
    auto cond = co_await parse_expression(0);
    if (cond == kNoNode) co_return kNoNode;
    ast_->add_child(node, cond);
    if (!check(Tok::l_brace)) {
        error_expected(Tok::l_brace);
        co_return kNoNode;
    }
    auto body = co_await parse_block();
    if (body == kNoNode) co_return kNoNode;
    ast_->add_child(node, body);
    co_return node;
}

/// `for range do (i) { ... }` —— cppfront 的循环形态：范围在前、参数在 `do` 之后。
/// `do` 是**上下文关键字**（只在 `for ...` 之后按名字识别），不进词法关键字表，
/// 因此不触碰 §2.5「新增关键字必须登记」的门禁。
auto Parser::parse_for() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // for

    // 整数范围形态 `for <起点> ..< <终点> do (i)`。只认「起点是单个记号」的最小形态：
    // 起点再写成复合表达式会与后缀 `.` 成员访问产生歧义（`0..<n` 里 `.` 会被
    // Pratt 当成员访问吃掉），那部分随 §26.3 的 ranges 里程碑再放开。
    // 词法层照常切出 dot/dot/lt 三个记号，这里按位置识别，不动词法。
    NodeId range = kNoNode;
    // 词法把 `..` 切成单个 dot_dot 记号，所以 `0 ..< n` 是 [起点, dot_dot, lt]，
    // `0 ..= n` 是 [起点, dot_dot, eq]（闭区间）。
    if (kind(1) == Tok::dot_dot && (kind(2) == Tok::lt || kind(2) == Tok::eq) &&
        (check(Tok::int_lit) || check(Tok::identifier))) {
        const auto st = take();  // 起点（单记号）
        NodeId start = kNoNode;
        if (st.kind == Tok::int_lit) {
            start = ast_->make(NodeKind::int_lit, span_of(st));
            ast_->node(start).a = ast_->add_int(int_value(st));
        } else {
            start = ast_->make(NodeKind::name, span_of(st));
            ast_->node(start).a = ast_->intern(ts_.text_of(st));
        }
        take();  // '..'
        const bool inclusive = check(Tok::eq);
        take();  // '<' 或 '='
        auto end = co_await parse_expression(0);
        if (end == kNoNode) co_return kNoNode;
        range = ast_->make(NodeKind::range_expr, span_of(st));
        if (inclusive) ast_->node(range).flags |= kFlagRangeInclusive;
        ast_->add_child(range, start);
        ast_->add_child(range, end);
    } else {
        range = co_await parse_expression(0);
        if (range == kNoNode) co_return kNoNode;
    }
    auto node = ast_->make(NodeKind::for_range, span_of(t));
    ast_->add_child(node, range);

    if (!(check(Tok::identifier) && ts_.text_of(peek()) == "do")) {
        report(ErrCode::syn_expected_token, peek(), "for 的范围表达式之后必须是 'do (i)'");
        co_return kNoNode;
    }
    take();  // do
    if (!expect(Tok::l_paren)) co_return kNoNode;
    if (!check(Tok::identifier)) {
        error_expected(Tok::identifier);
        co_return kNoNode;
    }
    const auto v = take();
    auto vnode = ast_->make(NodeKind::name, span_of(v));
    ast_->node(vnode).a = ast_->intern(ts_.text_of(v));
    ast_->add_child(node, vnode);
    if (!expect(Tok::r_paren)) co_return kNoNode;

    auto body = co_await parse_block();
    if (body == kNoNode) co_return kNoNode;
    ast_->add_child(node, body);
    co_return node;
}

auto Parser::parse_fiber() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // fiber
    // `fiber` 后面必须是**调用表达式**（`f(args)` 或 `o.m(args)`）：一个执行体要跑什么
    // 必须是可判定的，写成任意表达式会让"求值时机"变得不可解释。
    auto call = co_await parse_expression(kPrefixBp);
    if (call == kNoNode) co_return kNoNode;
    if (ast_->node(call).kind != NodeKind::call) {
        report(ErrCode::syn_unexpected_token, t,
               "fiber 后面必须是调用表达式：fiber f(args);");
        co_return kNoNode;
    }
    auto node = ast_->make(NodeKind::fiber_stmt, span_of(t));
    ast_->add_child(node, call);
    if (!expect(Tok::semicolon)) co_return kNoNode;
    co_return node;
}

auto Parser::parse_select() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // select
    if (!expect(Tok::l_brace)) co_return kNoNode;
    auto node = ast_->make(NodeKind::select_stmt, span_of(t));
    while (!check(Tok::r_brace) && !check(Tok::eof)) {
        const auto ct = peek();
        if (!(ct.kind == Tok::identifier && ts_.text_of(ct) == "case")) {
            report(ErrCode::syn_unexpected_token, ct, "select 里只能是 `case ...:`");
            co_return kNoNode;
        }
        take();  // case
        auto cs = ast_->make(NodeKind::select_case, span_of(ct));
        if (check(Tok::identifier) && ts_.text_of(peek()) == "default") {
            take();
            ast_->node(cs).a = static_cast<std::uint32_t>(SelectCaseKind::default_);
        } else if (check(Tok::l_arrow)) {
            // `case <- ch:`：接收后丢弃（唯一能"只看不问"的形态）
            take();
            auto chan = co_await parse_expression(0);
            if (chan == kNoNode) co_return kNoNode;
            ast_->add_child(cs, chan);
            ast_->node(cs).a = static_cast<std::uint32_t>(SelectCaseKind::recv_discard);
        } else {
            // `case X <- Y:`：方向由类型定（同中缀 `<-`），先挂 pending。
            // 左操作数用 kAssignBp+2 作下界解析：`<-` 的绑定力正好是 kAssignBp+1，
            // 这样它不会被提前吃掉（否则 `case ch <- v:` 会整条变成中缀 send 表达式）。
            auto lhs = co_await parse_expression(kAssignBp + 2);
            if (lhs == kNoNode) co_return kNoNode;
            ast_->add_child(cs, lhs);
            if (!expect(Tok::l_arrow)) co_return kNoNode;
            auto rhs = co_await parse_expression(0);
            if (rhs == kNoNode) co_return kNoNode;
            ast_->add_child(cs, rhs);
            ast_->node(cs).a = static_cast<std::uint32_t>(SelectCaseKind::pending);
        }
        if (!expect(Tok::colon)) co_return kNoNode;
        // case 体：`{ ... }` 块，或到下一个 `case` / `}` 为止的语句列表（Go 风格）。
        NodeId body = kNoNode;
        if (check(Tok::l_brace)) {
            body = co_await parse_block();
        } else {
            body = ast_->make(NodeKind::block, span_of(ct));
            while (!check(Tok::r_brace) && !check(Tok::eof) &&
                   !(check(Tok::identifier) && ts_.text_of(peek()) == "case")) {
                const auto pos_before = cursor_;
                auto stmt = co_await parse_stmt();
                if (stmt == kNoNode) break;
                ast_->add_child(body, stmt);
                if (cursor_ == pos_before) break;  // 进度不变式：坏输入不许卡死
            }
        }
        if (body == kNoNode) co_return kNoNode;
        ast_->add_child(cs, body);
        ast_->add_child(node, cs);
    }
    if (!expect(Tok::r_brace)) co_return kNoNode;
    match(Tok::semicolon);
    co_return node;
}

auto Parser::parse_if() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = take();  // if
    auto node = ast_->make(NodeKind::if_expr, span_of(t));
    auto cond = co_await parse_expression(0);
    if (cond == kNoNode) co_return kNoNode;
    ast_->add_child(node, cond);
    if (!check(Tok::l_brace)) {
        error_expected(Tok::l_brace);
        co_return kNoNode;
    }
    auto then_block = co_await parse_block();
    if (then_block == kNoNode) co_return kNoNode;
    ast_->add_child(node, then_block);
    if (!co_await parse_if_tail(node)) co_return kNoNode;
    co_return node;
}

auto Parser::parse_if_tail(NodeId node) -> coro::Task<bool> {
    if (check(Tok::kw_elif)) {
        const auto t = take();
        auto nested = ast_->make(NodeKind::if_expr, span_of(t));
        auto cond = co_await parse_expression(0);
        if (cond == kNoNode) co_return false;
        ast_->add_child(nested, cond);
        if (!check(Tok::l_brace)) {
            error_expected(Tok::l_brace);
            co_return false;
        }
        auto then_block = co_await parse_block();
        if (then_block == kNoNode) co_return false;
        ast_->add_child(nested, then_block);
        if (!co_await parse_if_tail(nested)) co_return false;
        ast_->add_child(node, nested);
        co_return true;
    }
    if (match(Tok::kw_else)) {
        if (check(Tok::kw_if)) {
            auto nested = co_await parse_if();
            if (nested != kNoNode) ast_->add_child(node, nested);
        } else if (check(Tok::l_brace)) {
            auto else_block = co_await parse_block();
            if (else_block != kNoNode) ast_->add_child(node, else_block);
        } else {
            error_expected(Tok::l_brace);
            co_return false;
        }
    }
    co_return true;
}

auto Parser::parse_if_expression() -> coro::Task<NodeId> { co_return co_await parse_if(); }

auto Parser::parse_prefix() -> coro::Task<NodeId> {
    DepthGuard g{this};
    const auto t = peek();
    switch (t.kind) {
        case Tok::minus:
        case Tok::plus:
        case Tok::bang:
        case Tok::tilde:
        case Tok::star:
        case Tok::amp: {
            take();
            auto operand = co_await parse_expression(kPrefixBp);
            if (operand == kNoNode) co_return kNoNode;
            NodeKind nk = NodeKind::unary;
            Op op = Op::none;
            switch (t.kind) {
                case Tok::minus: op = Op::neg; break;
                case Tok::plus: co_return operand;  // 一元 + 是恒等
                case Tok::bang: op = Op::logical_not; break;
                case Tok::tilde: op = Op::bit_not; break;
                case Tok::star: nk = NodeKind::deref; break;
                case Tok::amp: nk = NodeKind::address_of; break;
                default: break;
            }
            auto node = ast_->make(nk, span_of(t));
            ast_->node(node).op = op;
            ast_->add_child(node, operand);
            co_return node;
        }
        case Tok::kw_new: {
            // `new T(args...)`：cupel 里映射成 `std::make_unique<T>(args...)`——
            // 语言没有裸指针类型，独占所有权一律走 unique_ptr（§22，差异见 deviations）。
            const auto nt = take();
            const auto ty = parse_type();
            if (ty == kInvalidType) co_return kNoNode;
            auto node = ast_->make(NodeKind::make_unique, span_of(nt));
            ast_->node(node).b = ty;
            if (check(Tok::l_paren)) {
                take();
                while (!check(Tok::r_paren) && !at_end()) {
                    auto a = co_await parse_expression(0);
                    if (a == kNoNode) co_return kNoNode;
                    ast_->add_child(node, a);
                    if (!match(Tok::comma)) break;
                }
                if (!expect(Tok::r_paren)) co_return kNoNode;
            }
            co_return node;
        }
        case Tok::l_arrow: {
            // `<-ch` 前缀形态 = **接收**（§2.4.6-D）。中缀形态是发送，方向由
            // "哪一侧是 chan<T>" 在 sema 里定；前缀没有二义，这里直接建 recv 节点。
            take();
            auto chan = co_await parse_expression(kPrefixBp);
            if (chan == kNoNode) co_return kNoNode;
            auto node = ast_->make(NodeKind::chan_recv, span_of(t));
            ast_->add_child(node, chan);
            co_return node;
        }
        case Tok::int_lit: {
            take();
            auto node = ast_->make(NodeKind::int_lit, span_of(t));
            ast_->node(node).a = ast_->add_int(int_value(t));
            co_return node;
        }
        case Tok::float_lit: {
            take();
            auto node = ast_->make(NodeKind::float_lit, span_of(t));
            ast_->node(node).a = ast_->add_float(float_value(t));
            co_return node;
        }
        case Tok::string_lit: {
            take();
            co_return make_string_node(t);
        }
        case Tok::kw_true:
        case Tok::kw_false: {
            take();
            auto node = ast_->make(NodeKind::bool_lit, span_of(t));
            ast_->node(node).a = (t.kind == Tok::kw_true) ? 1u : 0u;
            co_return node;
        }
        case Tok::kw_if: co_return co_await parse_if_expression();
        case Tok::l_paren: {
            take();
            // `()` = 默认构造（cpp2 写法：`m: std::mutex = ();`）。
            // 必须与"零实参调用 f()"区分：后者前面有 callee 名字，走 call 分支。
            if (check(Tok::r_paren)) {
                take();
                co_return ast_->make(NodeKind::default_init, span_of(t));
            }
            auto inner = co_await parse_expression(0);
            if (!expect(Tok::r_paren)) co_return kNoNode;
            co_return inner;
        }
        case Tok::identifier: {
            take();
            std::string name{ts_.text_of(t)};
            // 限定名：std::println / a::b::c
            while (match(Tok::colon_colon)) {
                if (!check(Tok::identifier)) {
                    error_expected(Tok::identifier);
                    co_return kNoNode;
                }
                name += "::";
                name += std::string{ts_.text_of(take())};
            }
            // 泛型构造子出现在表达式里只有两种合法形态（v0.1 子集）：
            //   ① `T<...>(...)` 默认构造 —— 只有 `std::vector<T>()` / `std::expected<..>()`
            //   ② `std::make_unique<T>(args...)` —— 独占所有权的工厂（§22，FEAT-VAL-005）
            // 其它位置（值、比较）没有意义，直接报错比静默解析成 `<` 比较要好。
            if (name == "std::make_unique" && check(Tok::lt)) {
                take();  // '<'
                auto elem = parse_type();
                if (elem == kInvalidType) co_return kNoNode;
                if (!expect_generic_close()) co_return kNoNode;
                if (!check(Tok::l_paren)) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           "std::make_unique<T> 后面必须跟构造实参 `(...)`");
                    co_return kNoNode;
                }
                take();  // '('
                auto node = ast_->make(NodeKind::make_unique, span_of(t));
                ast_->node(node).b = elem;
                if (!check(Tok::r_paren)) {
                    for (;;) {
                        auto arg = co_await parse_expression(0);
                        if (arg == kNoNode) co_return kNoNode;
                        ast_->add_child(node, arg);
                        if (!match(Tok::comma)) break;
                    }
                }
                if (!expect(Tok::r_paren)) co_return kNoNode;
                co_return node;
            }
            if (std_type_of(name) == Prim::chan_ && check(Tok::lt)) {
                // `chan<T>(cap)`：通道构造（§6.3）。容量是必填表达式——v0.3 只支持
                // 带缓冲通道（无缓冲收发需要真调度器，边界见 §15.4）。
                take();  // '<'
                auto elem = parse_type();
                if (elem == kInvalidType) co_return kNoNode;
                if (!expect_generic_close()) co_return kNoNode;
                TypeRef r{};
                r.prim = Prim::chan_;
                r.args = ast_->add_type_args(std::vector<TypeId>{elem});
                const auto tid = ast_->add_type(r);
                if (!check(Tok::l_paren)) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           "chan<T> 后面必须跟容量实参：chan<T>(cap)"
                           "（v0.3 只支持带缓冲通道，见 §15.4）");
                    co_return kNoNode;
                }
                take();  // '('
                auto node = ast_->make(NodeKind::chan_new, span_of(t));
                ast_->node(node).b = elem;
                ast_->node(node).type = tid;
                auto cap = co_await parse_expression(0);
                if (cap == kNoNode) co_return kNoNode;
                ast_->add_child(node, cap);
                if (!expect(Tok::r_paren)) co_return kNoNode;
                co_return node;
            }
            if (generic_arity(std_type_of(name)) != 0 && check(Tok::lt)) {
                const std::size_t want_n = generic_arity(std_type_of(name));
                take();  // '<'
                std::vector<TypeId> args;
                for (;;) {
                    auto a = parse_type();
                    if (a == kInvalidType) co_return kNoNode;
                    args.push_back(a);
                    if (!match(Tok::comma)) break;
                }
                if (!expect_generic_close()) co_return kNoNode;
                if (args.size() != want_n) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           std::format("{} 需要 {} 个类型实参，实际 {}", name, want_n, args.size()));
                    co_return kNoNode;
                }
                TypeRef r{};
                r.prim = std_type_of(name);
                r.args = ast_->add_type_args(std::move(args));
                const auto tid = ast_->add_type(r);
                if (check(Tok::l_brace)) {
                    // `std::vector<T>{ e1, e2, ... }`：初始化列表（§2.1）。
                    // 只有 vector 有这种形态；别的泛型类型仍然只收 `()`。
                    if (r.prim != Prim::vector_) {
                        report(ErrCode::syn_unexpected_token, peek(),
                               "只有 std::vector<T> 支持初始化列表");
                        co_return kNoNode;
                    }
                    take();  // '{'
                    auto node = ast_->make(NodeKind::vector_init, span_of(t));
                    ast_->node(node).b = r.args != 0 ? ast_->type_args_at(r.args)[0]
                                                     : kInvalidType;
                    ast_->node(node).type = tid;
                    while (!check(Tok::r_brace)) {
                        auto el = co_await parse_expression(0);
                        if (el == kNoNode) co_return kNoNode;
                        ast_->add_child(node, el);
                        if (!match(Tok::comma)) break;
                    }
                    if (!expect(Tok::r_brace)) co_return kNoNode;
                    co_return node;
                }
                if (!check(Tok::l_paren)) {
                    report(ErrCode::syn_unexpected_token, peek(),
                           "泛型类型在表达式里只允许默认构造 `T<...>()` 或列表 `T<...>{...}`");
                    co_return kNoNode;
                }
                take();  // '('
                if (!expect(Tok::r_paren)) co_return kNoNode;
                auto node = ast_->make(NodeKind::default_init, span_of(t));
                ast_->node(node).type = tid;
                co_return node;
            }
            // `Stack<i64>()`（§2.9 泛型类型）：扫描到配对 `>` 且紧跟 `(` 才当泛型构造，
            // 否则 `<` 仍按比较运算符解析（`a < b`）。
            if (check(Tok::lt) && name.find("::") == std::string::npos) {
                std::uint32_t j = 1;
                std::uint32_t depth = 0;
                bool ctor = false;
                for (; j < 128; ++j) {
                    const auto k = kind(j);
                    if (k == Tok::lt) {
                        ++depth;
                        continue;
                    }
                    if (k == Tok::gt) {
                        if (depth == 0) {
                            ctor = (kind(j + 1) == Tok::l_paren);
                            break;
                        }
                        --depth;
                        continue;
                    }
                    if (k == Tok::identifier || prim_of(k) != Prim::invalid ||
                        k == Tok::comma || k == Tok::colon_colon) {
                        continue;
                    }
                    break;
                }
                if (ctor) {
                    take();  // '<'
                    std::vector<TypeId> args;
                    for (;;) {
                        auto a = parse_type();
                        if (a == kInvalidType) co_return kNoNode;
                        args.push_back(a);
                        if (!match(Tok::comma)) break;
                    }
                    if (!expect_generic_close()) co_return kNoNode;
                    if (!check(Tok::l_paren)) {
                        report(ErrCode::syn_unexpected_token, peek(),
                               "泛型类型构造需要 `()`：Stack<T>()");
                        co_return kNoNode;
                    }
                    take();  // '('
                    // `unchecked_narrow<T>(x)` / `unchecked_cast<T>(x)`：显式泛型调用（不是构造）
                    if (name == "unchecked_narrow" || name == "unchecked_cast") {
                        auto call = ast_->make(NodeKind::call, span_of(t));
                        ast_->node(call).b = args.empty() ? kInvalidType : args[0];
                        auto callee = ast_->make(NodeKind::name, span_of(t));
                        ast_->node(callee).a = ast_->intern(name);
                        ast_->add_child(call, callee);
                        while (!check(Tok::r_paren) && !at_end()) {
                            auto a = co_await parse_expression(0);
                            if (a == kNoNode) co_return kNoNode;
                            ast_->add_child(call, a);
                            if (!match(Tok::comma)) break;
                        }
                        if (!expect(Tok::r_paren)) co_return kNoNode;
                        co_return call;
                    }
                    if (!expect(Tok::r_paren)) co_return kNoNode;
                    TypeRef r{};
                    r.prim = Prim::user;
                    r.pointee = ast_->intern(name);
                    r.args = ast_->add_type_args(std::move(args));
                    auto node = ast_->make(NodeKind::default_init, span_of(t));
                    ast_->node(node).type = ast_->add_type(r);
                    co_return node;
                }
            }
            // `using n::f;` 导入的短名：表达式里解析回限定名
            auto name_id = ast_->intern(name);
            if (const auto it = using_aliases_.find(name_id); it != using_aliases_.end()) {
                name_id = it->second;
            }
            auto node = ast_->make(NodeKind::name, span_of(t));
            ast_->node(node).a = name_id;
            co_return node;
        }
        case Tok::kw_this: {
            // `this` 作为表达式：成员函数体里表示接收者（§2.1）。
            // 与参数表里的 `this` 同名，sema 的普通名字查找即可命中。
            const auto tok = take();
            auto node = ast_->make(NodeKind::name, span_of(tok));
            ast_->node(node).a = ast_->intern("this");
            co_return node;
        }
        case Tok::colon: {
            // cpp2 的唯一 lambda 形态：`:(...) -> T = { ... }`（v0.17 ㉞）。
            // 没有捕获列表——无捕获即函数指针语义。`[]` 形态保留给旧脚本。
            if (kind(1) != Tok::l_paren) {
                report(ErrCode::syn_unexpected_token, t,
                       "意外的记号 ':'（lambda 形如 `:(x: int) -> int = { ... }`）");
                take();
                co_return kNoNode;
            }
            const auto intro = take();  // ':'
            co_return co_await parse_lambda(intro);
        }
        case Tok::l_square: {
            // 兼容 Cpp1 写法的无捕获 lambda：`[](...) -> T = { ... }`（§2.1 FEAT-LAMBDA-001）。
            const auto intro = take();  // '['
            if (!expect(Tok::r_square)) co_return kNoNode;
            co_return co_await parse_lambda(intro);
        }
        case Tok::kw_unsafe: {
            // unsafe { } 作为表达式：v0.1 只支持语句位置。
            // 注意必须 take()：否则游标不前进，外层循环会无限重试（§2.4.4 健壮性）。
            take();
            report(ErrCode::low_unsupported, t, "unsafe 块只能出现在语句位置");
            co_return kNoNode;
        }
        case Tok::error:
            take();
            co_return kNoNode;
        case Tok::eof:
            report(ErrCode::syn_unexpected_eof, t, "输入意外结束");
            co_return kNoNode;
        default:
            report(ErrCode::syn_unexpected_token, t,
                   std::format("意外的记号 '{}'", tok_name(t.kind)));
            take();
            co_return kNoNode;
    }
}

auto Parser::parse_lambda(const Token& intro) -> coro::Task<NodeId> {
    // λ-lifting（FEAT-LAMBDA-001）：语法层直接把它造成一个合成函数声明，
    // 挂在**外层函数**的子声明里（collect_functions_in 的 DFS 会把它登记进
    // 全局函数表），表达式位置留下一个指向它的名字。
    // 无捕获 = 函数指针语义，没有闭包环境要搬运；捕获列表随 §17.2 交付。
    if (current_fn_ == kNoNode) {
        report(ErrCode::syn_unexpected_token, intro, "lambda 只能出现在函数体内");
        co_return kNoNode;
    }
    // '(' 不在这里吃：parse_param_list 自己消费它（双吃会报"期望 '('"）
    auto lfn = ast_->make(NodeKind::func_decl, span_of(intro));
    ast_->node(lfn).a = ast_->intern(std::format("_lambda_{}", lambda_count_++));
    if (!co_await parse_param_list(lfn)) co_return kNoNode;
    TypeId ret = kInvalidType;
    bool deduced_ret = false;
    if (match(Tok::arrow)) {
        // `-> _`（§2.9）：返回类型由 lambda 体的 return 表达式推导，与泛型函数的
        // `-> _` 同一约定（留空 ⇒ sema 在单态化时收集 return 类型）。
        if (check(Tok::identifier) && ts_.text_of(peek()) == "_") {
            take();
            deduced_ret = true;
        } else {
            ret = parse_type();
        }
    }
    if (ret == kInvalidType && !deduced_ret) {
        TypeRef v{};
        v.prim = Prim::void_;
        ret = ast_->add_type(v);
    }
    ast_->node(lfn).b = ret;
    match(Tok::eq);  // `= { ... }` 与 `{ ... }` 两种体形态都收
    if (!check(Tok::l_brace)) {
        report(ErrCode::syn_expected_token, peek(),
               "lambda 体必须是块 `= { ... }` 或 `{ ... }`");
        co_return kNoNode;
    }
    const auto outer_fn = current_fn_;
    current_fn_ = lfn;
    auto body = co_await parse_block();
    current_fn_ = outer_fn;
    if (body == kNoNode) co_return kNoNode;
    ast_->add_child(lfn, body);
    ast_->add_child(current_fn_, lfn);  // 挂靠外层函数（在 body 之前加，无妨）
    auto ref = ast_->make(NodeKind::name, span_of(intro));
    ast_->node(ref).a = ast_->node(lfn).a;  // 指向合成函数名
    co_return ref;
}

auto Parser::make_string_node(const Token& t) -> NodeId {
    const auto value_index = string_value(t);
    // 先拷出来：后面 add_string 可能让 Ast 的字符串池重分配，view 会悬垂
    const std::string text{ast_->string_at(value_index)};

    // 原始字符串（r"..." / R"(...)"）不做插值：内容就是字面量
    if ((t.flags & kTokIsRawString) != 0) {
        auto node = ast_->make(NodeKind::string_lit, span_of(t));
        ast_->node(node).a = value_index;
        return node;
    }
    // 快速路径：没有 '(' 就绝不可能有插值，直接产普通字面量（占绝大多数）
    if (text.find('(') == std::string::npos) {
        auto node = ast_->make(NodeKind::string_lit, span_of(t));
        ast_->node(node).a = value_index;
        return node;
    }

    auto node = ast_->make(NodeKind::interp_string, span_of(t));
    std::size_t chunk_start = 0;
    std::size_t i = 0;
    bool any = false;
    while (i < text.size()) {
        if (text[i] != '(') {
            ++i;
            continue;
        }
        // 配对右括号：插值里的表达式可以自带括号，必须按层数匹配
        std::size_t depth = 0;
        std::size_t j = i;
        for (; j < text.size(); ++j) {
            if (text[j] == '(') {
                ++depth;
            } else if (text[j] == ')') {
                --depth;
                if (depth == 0) break;
            }
        }
        // 只有 `(...)$` 才是插值；`(a)` 这类普通括号按字面量处理
        if (j >= text.size() || j + 1 >= text.size() || text[j + 1] != '$') {
            ++i;
            continue;
        }
        any = true;
        if (i > chunk_start) {
            auto chunk = ast_->make(NodeKind::string_lit, span_of(t));
            ast_->node(chunk).a = ast_->add_string(text.substr(chunk_start, i - chunk_start));
            ast_->add_child(node, chunk);
        }
        auto expr = parse_interp_fragment(std::string_view{text}.substr(i + 1, j - i - 1), t);
        if (expr != kNoNode) ast_->add_child(node, expr);
        i = j + 2;
        chunk_start = i;
    }

    if (!any) {
        // 只有普通括号，没有 `$`：退回普通字面量，删除已建节点（不回收，仅不使用）
        auto lit = ast_->make(NodeKind::string_lit, span_of(t));
        ast_->node(lit).a = value_index;
        return lit;
    }
    if (chunk_start < text.size()) {
        auto chunk = ast_->make(NodeKind::string_lit, span_of(t));
        ast_->node(chunk).a = ast_->add_string(text.substr(chunk_start));
        ast_->add_child(node, chunk);
    }
    return node;
}

/// 插值片段里的格式说明符：在**顶层**（不在括号/方括号/尖括号里、且不是 `::`）
/// 的第一个 `:` 处切开。`(x:.2f)$` 切成表达式 `x` 与说明符 `:.2f`；
/// `(std::string::size())$` 里的 `::` 不切。
[[nodiscard]] auto split_format_spec(std::string_view text)
    -> std::pair<std::string_view, std::string_view> {
    int depth = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '-' && i + 1 < text.size() && text[i + 1] == '>') {
            ++i;  // `->` 的 `>` 不是尖括号收尾，别拿它减深度
            continue;
        }
        if (c == '(' || c == '[' || c == '<') {
            ++depth;
        } else if (c == ')' || c == ']' || c == '>') {
            --depth;
        } else if (c == ':' && depth == 0) {
            const bool prev_colon = i > 0 && text[i - 1] == ':';
            const bool next_colon = i + 1 < text.size() && text[i + 1] == ':';
            if (!prev_colon && !next_colon) return {text.substr(0, i), text.substr(i)};
        }
    }
    return {text, {}};
}

auto Parser::parse_interp_fragment(std::string_view text, const Token& at) -> NodeId {
    // 格式说明符（`:.2f` 这类）不属于表达式，先摘掉再交给子解析器。
    auto [expr_text, spec] = split_format_spec(text);
    if (!spec.empty()) {
        auto inner = parse_interp_fragment(expr_text, at);
        if (inner == kNoNode) return kNoNode;
        auto node = ast_->make(NodeKind::format_spec, span_of(at));
        ast_->node(node).a = ast_->add_string(std::string{spec});
        ast_->add_child(node, inner);
        return node;
    }
    auto src = std::make_shared<SourceFile>(std::string{text}, "<interp>");
    Parser sub{tokenize(src), opt_};
    sub.ast_ = ast_;         // 共享 AST：子表达式直接挂在父节点旁边
    sub.using_aliases_ = using_aliases_;  // 插值里的 `f` 也要能命中 `using n::f;`
    sub.depth_ = depth_;     // 继承深度预算，禁止用插值套插值绕过 §2.4.6-E
    coro::ArenaScope scope{sub.arena_};
    auto id = sub.parse_expression(0).run();
    for (auto& d : sub.ts_.diagnostics) diags_.push_back(std::move(d));
    for (auto& d : sub.diags_) diags_.push_back(std::move(d));
    if (id == kNoNode) return kNoNode;
    if (!sub.at_end()) {
        report(ErrCode::syn_unexpected_token, at, "字符串插值里必须是单个表达式");
        return id;
    }
    return id;
}

auto Parser::parse_expression(int min_bp) -> coro::Task<NodeId> {
    DepthGuard g{this};
    auto lhs = co_await parse_prefix();
    if (lhs == kNoNode) co_return kNoNode;
    for (;;) {
        const auto op_tok = peek();

        // 指定初始化 `T{ .f = v, .g = w }`（§2.1）。
        // 只在「名字 + `{` + `.`」这个组合下认，避免把 `if x { ... }` 的块当初始化。
        const bool value_init = op_tok.kind == Tok::l_brace && kind(1) == Tok::r_brace &&
                                ast_->node(lhs).kind == NodeKind::name && tight();
        if (value_init) {
            // `T{}`：值初始化（= 零初始化 + 成员默认值 + 零参构造），写成无字段的 brace_init
            take();  // '{'
            take();  // '}'
            auto node = ast_->make(NodeKind::brace_init, ast_->node(lhs).span);
            ast_->add_child(node, lhs);
            lhs = node;
            continue;
        }
        if (op_tok.kind == Tok::l_brace && kind(1) == Tok::dot &&
            ast_->node(lhs).kind == NodeKind::name) {
            take();  // '{'
            auto node = ast_->make(NodeKind::brace_init, ast_->node(lhs).span);
            ast_->add_child(node, lhs);  // 类型名
            while (!check(Tok::r_brace)) {
                if (!expect(Tok::dot)) co_return kNoNode;
                if (!check(Tok::identifier)) {
                    error_expected(Tok::identifier);
                    co_return kNoNode;
                }
                const auto f = take();
                auto fnode = ast_->make(NodeKind::name, span_of(f));
                ast_->node(fnode).a = ast_->intern(ts_.text_of(f));
                ast_->add_child(node, fnode);
                if (!expect(Tok::eq)) co_return kNoNode;
                auto v = co_await parse_expression(0);
                if (v == kNoNode) co_return kNoNode;
                ast_->add_child(node, v);
                if (!match(Tok::comma)) break;
            }
            if (!expect(Tok::r_brace)) co_return kNoNode;
            lhs = node;
            continue;
        }

        // `name<T>(args...)` 显式泛型调用（v1 只认 `unchecked_narrow<T>` / `unchecked_cast<T>`）。
        // `<` 与比较运算符有歧义：只在「name + < + 类型 + > + (」形态下认，否则回滚。
        if (op_tok.kind == Tok::lt && ast_->node(lhs).kind == NodeKind::name) {
            const auto fname = ast_->name_text(ast_->node(lhs).a);
            if (fname == "unchecked_narrow" || fname == "unchecked_cast") {
                const auto save = cursor_;
                take();  // '<'
                const auto ty = parse_type();
                if (ty != kInvalidType && check(Tok::gt)) {
                    take();  // '>'
                    if (check(Tok::l_paren)) {
                        take();  // '('
                        auto call = ast_->make(NodeKind::call, ast_->node(lhs).span);
                        ast_->node(call).b = ty;  // 显式类型实参
                        ast_->add_child(call, lhs);
                        while (!check(Tok::r_paren) && !at_end()) {
                            auto a = co_await parse_expression(0);
                            if (a == kNoNode) co_return kNoNode;
                            ast_->add_child(call, a);
                            if (!match(Tok::comma)) break;
                        }
                        if (!expect(Tok::r_paren)) co_return kNoNode;
                        lhs = call;
                        continue;
                    }
                }
                cursor_ = save;  // 不是泛型调用：按比较运算符继续
            }
        }

        if (op_tok.kind == Tok::question && min_bp == 0) {
            take();
            auto then_e = co_await parse_expression(0);
            if (then_e == kNoNode) co_return kNoNode;
            if (!match(Tok::colon)) {
                error_expected(Tok::colon);
                co_return kNoNode;
            }
            auto else_e = co_await parse_expression(0);
            if (else_e == kNoNode) co_return kNoNode;
            auto node = ast_->make(NodeKind::ternary_expr, ast_->node(lhs).span);
            ast_->add_child(node, lhs);
            ast_->add_child(node, then_e);
            ast_->add_child(node, else_e);
            lhs = node;
            continue;
        }

        if (op_tok.kind == Tok::kw_is) {
            take();
            const auto t = parse_type();
            auto node = ast_->make(NodeKind::is_expr, ast_->node(lhs).span);
            ast_->node(node).b = t;
            ast_->add_child(node, lhs);
            lhs = node;
            continue;
        }

        // `x as T`（§2.4 显式转换）：尾缀档，绑定力最强，转换后还能继续接 `.成员` / `(...)`。
        // 必须放在 binding_power 的提前 break 之前：`as` 不在二元运算符表里。
        if (op_tok.kind == Tok::kw_as) {
            take();
            const auto t = parse_type();
            auto node = ast_->make(NodeKind::as_expr, ast_->node(lhs).span);
            ast_->node(node).b = t;
            ast_->add_child(node, lhs);
            lhs = node;
            continue;
        }

        // `x..f()`：cpp2 的"仅成员调用"。当前成员查找本就没有自由函数回退，
        // 因此与 `x.f()` 同义（UFCS 回退落地后这里才需要区分）。必须在 binding_power
        // 检查之前处理：`..` 不在二元表里（bp=0 会直接 break）。
        if (op_tok.kind == Tok::dot_dot && kind(1) == Tok::identifier) {
            take();
            auto member_tok = take();
            auto node = ast_->make(NodeKind::member, ast_->node(lhs).span);
            ast_->node(node).a = ast_->intern(ts_.text_of(member_tok));
            ast_->add_child(node, lhs);
            lhs = node;
            continue;
        }

        const auto bp = binding_power(op_tok.kind);
        if (bp.left == 0 || bp.left <= min_bp) break;

        // `ch <- v`：发送（§6.3）。语法层不判方向——"哪一侧是通道"是类型信息，
        // 归 sema；这里只把形状建成 send，sema 会拒绝"左侧不是 chan<T>"。
        if (op_tok.kind == Tok::l_arrow) {
            take();
            auto rhs = co_await parse_expression(bp.right);
            if (rhs == kNoNode) co_return kNoNode;
            auto node = ast_->make(NodeKind::chan_send, ast_->node(lhs).span);
            ast_->add_child(node, lhs);
            ast_->add_child(node, rhs);
            lhs = node;
            continue;
        }

        // 尾缀：调用 / 索引 / 成员（不走递归，同一个循环里吃掉）
        if (op_tok.kind == Tok::l_paren) {
            take();
            auto call = ast_->make(NodeKind::call, ast_->node(lhs).span);
            ast_->add_child(call, lhs);
            if (!check(Tok::r_paren)) {
                for (;;) {
                    auto arg = co_await parse_expression(0);
                    if (arg == kNoNode) co_return kNoNode;
                    ast_->add_child(call, arg);
                    if (!match(Tok::comma)) break;
                }
            }
            if (!expect(Tok::r_paren)) co_return kNoNode;
            lhs = call;
            continue;
        }
        if (op_tok.kind == Tok::l_square) {
            take();
            auto idx = co_await parse_expression(0);
            if (idx == kNoNode) co_return kNoNode;
            if (!expect(Tok::r_square)) co_return kNoNode;
            auto node = ast_->make(NodeKind::index, ast_->node(lhs).span);
            ast_->add_child(node, lhs);
            ast_->add_child(node, idx);
            lhs = node;
            continue;
        }
        if (op_tok.kind == Tok::dot || op_tok.kind == Tok::arrow) {
            // `x.f` 与 `p->f` 是同一个成员节点的两种形态（§2.1）：
            // `->` 只多一个「先把指针里的地址取出来」的限定，语义在 sema/lower 里展开。
            const bool via_arrow = (op_tok.kind == Tok::arrow);
            take();
            if (!check(Tok::identifier)) {
                error_expected(Tok::identifier);
                co_return kNoNode;
            }
            auto member_tok = take();
            auto node = ast_->make(NodeKind::member, ast_->node(lhs).span);
            ast_->node(node).a = ast_->intern(ts_.text_of(member_tok));
            if (via_arrow) ast_->node(node).flags |= kFlagArrowAccess;
            ast_->add_child(node, lhs);
            lhs = node;
            continue;
        }

        // 中缀
        take();
        const auto op = to_op(op_tok.kind);
        auto rhs = co_await parse_expression(bp.right);
        if (rhs == kNoNode) co_return kNoNode;
        const bool is_assign = bp.left == kAssignBp;
        auto node = ast_->make(is_assign ? NodeKind::assign : NodeKind::binary,
                               ast_->node(lhs).span);
        ast_->node(node).op = op;
        ast_->add_child(node, lhs);
        ast_->add_child(node, rhs);
        lhs = node;
    }
    co_return lhs;
}

void Parser::parse_sync() {
    // panic-mode：跳到同步集（';' '}' 或顶层声明起点），跳过一个记号避免死循环
    int brace_depth = 0;
    while (!at_end()) {
        switch (kind()) {
            case Tok::semicolon:
                take();
                return;
            case Tok::l_brace:
                ++brace_depth;
                take();
                continue;
            case Tok::r_brace:
                if (brace_depth == 0) return;
                --brace_depth;
                take();
                continue;
            default:
                take();
                continue;
        }
    }
}

}  // namespace detail

auto parse_tokens(TokenStream ts, ParseOptions opt) -> ParseResult {
    detail::Parser p{std::move(ts), opt};
    return p.run();
}

auto parse(std::shared_ptr<const SourceFile> src, ParseOptions opt) -> ParseResult {
    auto ts = tokenize(std::move(src));
    return parse_tokens(std::move(ts), opt);
}

}  // namespace cupel::syntax
