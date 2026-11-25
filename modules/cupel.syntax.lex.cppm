// cupel.syntax:lex —— 全手写 tokenizer（零外部解析依赖，§2.4.1/§2.4.2）。
// 单遍、零回溯、switch 直译 DFA；Token 固定 16 字节（kind/flags/len/off/line）。
// 规范依据：ref/cppfront/source/lex.h（token 类别、最长 munch、字面量扫描逐项对齐）。
export module cupel.syntax:lex;

import std;
import cupel.core;
import :coro;

export namespace cupel::syntax {

/// 记号种类。关键字与标点均为一等枚举，parser 侧 switch 即可，无字符串比较。
enum class Tok : std::uint8_t {
    eof = 0,
    error,
    identifier,

    // —— 关键字 ——
    kw_module, kw_import, kw_export,
    kw_if, kw_else, kw_elif, kw_while, kw_for, kw_return, kw_break, kw_continue,
    kw_true, kw_false,
    kw_class, kw_public, kw_protected, kw_private, kw_this,
    kw_unsafe, kw_is, kw_as, kw_new, kw_delete, kw_fiber, kw_defer, kw_inspect,
    kw_in, kw_inout, kw_move, kw_out, kw_forward, kw_copy, kw_const, kw_override,
    kw_void, kw_bool,
    kw_int8, kw_int16, kw_int32, kw_int64,
    kw_uint8, kw_uint16, kw_uint32, kw_uint64,
    kw_float32, kw_float64, kw_char8, kw_char16, kw_string, kw_type,
    // cpp2 惯用短名（int = int32，f64 = float64，i32/u8 等为等宽别名）
    kw_int, kw_uint, kw_f32, kw_f64,
    kw_i8, kw_i16, kw_i32, kw_i64, kw_u8, kw_u16, kw_u32, kw_u64,
    // Cpp1 基本类型名（common.md「Fundamental data types」；v0.17 ㉞）
    // 多字名在 cpp2 里不允许，单字别名见 ushort/uint/ulong/longlong/ulonglong；
    // 与 char 同宽的 signed/unsigned char 用故意难看的 _schar/_uchar。
    kw_short, kw_ushort, kw_long, kw_ulong, kw_longlong, kw_ulonglong,
    kw_float, kw_double, kw_char, kw_schar, kw_uchar, kw_char8_t, kw_char16_t,

    // —— 字面量 ——
    int_lit, float_lit, string_lit,

    // —— 标点（最长 munch）——
    l_paren, r_paren, l_brace, r_brace, l_square, r_square,
    colon, colon_colon, colon_eq, semicolon, comma,
    dot, dot_dot, arrow, fat_arrow, question, at, ellipsis,
    apostrophe,
    /// `<-`：语言的唯一新增运算符（§2.4.6-D）。中缀 = 发送（`ch <- v`），
    /// 前缀 = 接收（`v := <-ch`）。方向由"哪一侧是 chan<T>"在 sema 里判定。
    l_arrow,
    plus, minus, star, slash, percent, amp, pipe, caret, tilde, bang,
    eq, eq_eq, bang_eq, lt, gt, lt_eq, gt_eq, spaceship,
    amp_amp, pipe_pipe, shl, shr,
    plus_eq, minus_eq, star_eq, slash_eq, percent_eq,
};

/// token：12 字节（1+1+2+4+4，无填充），落在 §2.4.6-C 的 16 字节预算内。
/// 无堆分配、无字符串拥有——内容留在源码里，由 parser 切片。
struct Token {
    Tok kind{Tok::eof};
    std::uint8_t flags{};
    std::uint16_t len{};
    std::uint32_t off{};
    std::uint32_t line{1};
};

static_assert(sizeof(Token) <= 16, "Token 必须压在 16 字节以内（§2.4.6-C）");

/// token 标志位。
inline constexpr std::uint8_t kTokHasSeparator = 1u << 0;  // 数字字面量含 '_' 分隔符
inline constexpr std::uint8_t kTokIsRawString = 1u << 1;   // r"..." 原始字符串
inline constexpr std::uint8_t kTokIsFloatSuffix = 1u << 2; // 浮点字面量带 f32/f64 后缀
inline constexpr std::uint8_t kTokIsRawCpp = 1u << 3;      // R"delim(...)delim" 原始字符串

/// 稳定名字（诊断、wat、golden dump 共用）。
[[nodiscard]] auto tok_name(Tok k) noexcept -> std::string_view;

/// 关键字识别（编译期完美哈希表；失败返回 nullopt）。
[[nodiscard]] auto keyword_of(std::string_view s) noexcept -> std::optional<Tok>;

/// 数值字面量求值：整数字面量（十进制/0x/0b/0o，允许 '_' 分隔）。
/// 返回值 ErrCode::none 表示成功；lex_number_overflow 表示超出 int64。
[[nodiscard]] auto parse_int_literal(std::string_view text, std::int64_t& out) noexcept -> ErrCode;

/// 浮点字面量求值：支持 1.5 / 1e10 / 1.5e-3 / 后缀 f32|f64。
[[nodiscard]] auto parse_float_literal(std::string_view text, double& out) noexcept -> ErrCode;

/// 字符串内容反转义（输入不含首尾引号；r"" 需 raw=true）。
[[nodiscard]] auto unescape_string(std::string_view content, std::string& out, bool raw = false)
    -> ErrCode;

/// 词法产物：token 数组（以 eof 结尾）+ 诊断（不中断，一次报告多个）。
struct TokenStream {
    std::shared_ptr<const SourceFile> src{};
    std::vector<Token> tokens{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto text_of(const Token& t) const -> std::string_view {
        if (!src) return {};
        auto s = src->text();
        if (t.off >= s.size()) return {};
        const std::size_t len = std::min<std::size_t>(t.len, s.size() - t.off);
        return s.substr(t.off, len);
    }

    [[nodiscard]] auto pos_of(const Token& t) const -> SourcePos {
        return src ? src->pos_of(t.off) : SourcePos{};
    }

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }

    [[nodiscard]] auto dump() const -> std::string {
        std::string out;
        for (const auto& t : tokens) {
            out += tok_name(t.kind);
            if (t.kind == Tok::identifier || t.kind == Tok::int_lit || t.kind == Tok::float_lit ||
                t.kind == Tok::string_lit) {
                out += ':';
                out += text_of(t);
            }
            out += '\n';
        }
        return out;
    }
};

/// 批量词法（默认模式）：一次扫描填满数组，吞吐最高。
[[nodiscard]] auto tokenize(std::shared_ptr<const SourceFile> src) -> TokenStream;

/// 流式词法（REPL / 超大文件）：懒产出，与批量模式共用同一个 scan 内核。
[[nodiscard]] auto stream_tokens(std::shared_ptr<const SourceFile> src, coro::Arena& arena)
    -> coro::Generator<Token>;

namespace detail {

/// 扫描器状态。所有扫描函数都只推进它，无隐式全局状态。
struct Scanner {
    const SourceFile* src{};
    std::uint32_t pos{};
    std::uint32_t line{1};
    std::vector<Diagnostic> diags{};

    [[nodiscard]] auto peek(std::uint32_t ahead = 0) const noexcept -> char {
        return src->byte_at(pos + ahead);
    }
    [[nodiscard]] auto at_end() const noexcept -> bool { return pos >= src->size(); }

    auto advance() noexcept -> char {
        char c = src->byte_at(pos);
        ++pos;
        if (c == '\n') ++line;
        return c;
    }

    void report(ErrCode code, std::uint32_t offset, std::string msg) {
        diags.push_back(Diagnostic{code, src->pos_of(offset), Span{offset, offset}, std::move(msg)});
    }

    void skip_trivia();
    [[nodiscard]] auto scan_one() -> Token;
    [[nodiscard]] auto scan_identifier() -> Token;
    [[nodiscard]] auto scan_number() -> Token;
    [[nodiscard]] auto scan_string(bool raw) -> Token;
    /// C++ 风格 raw string：R"delim(...)delim"（cppfront common.md:163）。
    [[nodiscard]] auto scan_raw_cpp_string() -> Token;
    [[nodiscard]] auto scan_punctuator() -> Token;
};

}  // namespace detail

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

auto tok_name(Tok k) noexcept -> std::string_view {
    switch (k) {
        case Tok::eof: return "<eof>";
        case Tok::error: return "<error>";
        case Tok::identifier: return "identifier";
        case Tok::kw_module: return "module";
        case Tok::kw_import: return "import";
        case Tok::kw_export: return "export";
        case Tok::kw_if: return "if";
        case Tok::kw_else: return "else";
        case Tok::kw_while: return "while";
        case Tok::kw_for: return "for";
        case Tok::kw_return: return "return";
        case Tok::kw_break: return "break";
        case Tok::kw_continue: return "continue";
        case Tok::kw_true: return "true";
        case Tok::kw_false: return "false";
        case Tok::kw_class: return "class";
        case Tok::kw_public: return "public";
        case Tok::kw_protected: return "protected";
        case Tok::kw_private: return "private";
        case Tok::kw_this: return "this";
        case Tok::kw_override: return "override";
        case Tok::kw_unsafe: return "unsafe";
        case Tok::kw_is: return "is";
        case Tok::kw_as: return "as";
        case Tok::kw_new: return "new";
        case Tok::kw_delete: return "delete";
        case Tok::kw_fiber: return "fiber";
        case Tok::kw_defer: return "defer";
    case Tok::kw_inspect: return "inspect";
        case Tok::kw_in: return "in";
        case Tok::kw_inout: return "inout";
        case Tok::kw_move: return "move";
        case Tok::kw_out: return "out";
        case Tok::kw_forward: return "forward";
        case Tok::kw_copy: return "copy";
        case Tok::kw_const: return "const";
        case Tok::kw_void: return "void";
        case Tok::kw_bool: return "bool";
        case Tok::kw_int8: return "int8";
        case Tok::kw_int16: return "int16";
        case Tok::kw_int32: return "int32";
        case Tok::kw_int64: return "int64";
        case Tok::kw_uint8: return "uint8";
        case Tok::kw_uint16: return "uint16";
        case Tok::kw_uint32: return "uint32";
        case Tok::kw_uint64: return "uint64";
        case Tok::kw_float32: return "float32";
        case Tok::kw_float64: return "float64";
        case Tok::kw_char8: return "char8";
        case Tok::kw_char16: return "char16";
        case Tok::kw_string: return "string";
        case Tok::kw_type: return "type";
        case Tok::kw_int: return "int";
        case Tok::kw_uint: return "uint";
        case Tok::kw_f32: return "f32";
        case Tok::kw_f64: return "f64";
        case Tok::kw_i8: return "i8";
        case Tok::kw_i16: return "i16";
        case Tok::kw_i32: return "i32";
        case Tok::kw_i64: return "i64";
        case Tok::kw_u8: return "u8";
        case Tok::kw_u16: return "u16";
        case Tok::kw_u32: return "u32";
        case Tok::kw_u64: return "u64";
        case Tok::kw_short: return "short";
        case Tok::kw_ushort: return "ushort";
        case Tok::kw_long: return "long";
        case Tok::kw_ulong: return "ulong";
        case Tok::kw_longlong: return "longlong";
        case Tok::kw_ulonglong: return "ulonglong";
        case Tok::kw_float: return "float";
        case Tok::kw_double: return "double";
        case Tok::kw_char: return "char";
        case Tok::kw_schar: return "_schar";
        case Tok::kw_uchar: return "_uchar";
        case Tok::kw_char8_t: return "char8_t";
        case Tok::kw_char16_t: return "char16_t";
        case Tok::int_lit: return "int-literal";
        case Tok::float_lit: return "float-literal";
        case Tok::string_lit: return "string-literal";
        case Tok::l_paren: return "(";
        case Tok::r_paren: return ")";
        case Tok::l_brace: return "{";
        case Tok::r_brace: return "}";
        case Tok::l_square: return "[";
        case Tok::r_square: return "]";
        case Tok::colon: return ":";
        case Tok::colon_colon: return "::";
        case Tok::colon_eq: return ":=";
        case Tok::semicolon: return ";";
        case Tok::comma: return ",";
        case Tok::dot: return ".";
        case Tok::dot_dot: return "..";
        case Tok::arrow: return "->";
        case Tok::l_arrow: return "<-";
        case Tok::fat_arrow: return "=>";
        case Tok::question: return "?";
        case Tok::at: return "@";
        case Tok::ellipsis: return "...";
        case Tok::plus: return "+";
        case Tok::minus: return "-";
        case Tok::star: return "*";
        case Tok::slash: return "/";
        case Tok::percent: return "%";
        case Tok::amp: return "&";
        case Tok::pipe: return "|";
        case Tok::caret: return "^";
        case Tok::tilde: return "~";
        case Tok::bang: return "!";
        case Tok::eq: return "=";
        case Tok::eq_eq: return "==";
        case Tok::bang_eq: return "!=";
        case Tok::lt: return "<";
        case Tok::gt: return ">";
        case Tok::lt_eq: return "<=";
        case Tok::gt_eq: return ">=";
        case Tok::spaceship: return "<=>";
        case Tok::amp_amp: return "&&";
        case Tok::pipe_pipe: return "||";
        case Tok::shl: return "<<";
        case Tok::shr: return ">>";
        case Tok::plus_eq: return "+=";
        case Tok::minus_eq: return "-=";
        case Tok::star_eq: return "*=";
        case Tok::slash_eq: return "/=";
        case Tok::percent_eq: return "%=";
    }
    return "?";
}

namespace detail {

/// 关键字表：手写 FNV-1a + 开放寻址（§2.4.2 要求「编译期 constexpr 完美哈希」）。
struct KeywordEntry {
    std::string_view text{};
    Tok kind{Tok::eof};
};

inline constexpr KeywordEntry kKeywordList[] = {
    {"module", Tok::kw_module},     {"import", Tok::kw_import},     {"export", Tok::kw_export},
    {"if", Tok::kw_if},             {"else", Tok::kw_else},         {"elif", Tok::kw_elif},
    {"while", Tok::kw_while},
    {"for", Tok::kw_for},           {"return", Tok::kw_return},     {"break", Tok::kw_break},
    {"continue", Tok::kw_continue}, {"true", Tok::kw_true},         {"false", Tok::kw_false},
    {"class", Tok::kw_class},       {"public", Tok::kw_public},     {"protected", Tok::kw_protected},
    {"private", Tok::kw_private},   {"this", Tok::kw_this},         {"unsafe", Tok::kw_unsafe},
    {"override", Tok::kw_override},
    {"is", Tok::kw_is},             {"as", Tok::kw_as},             {"new", Tok::kw_new},
    {"delete", Tok::kw_delete},     {"fiber", Tok::kw_fiber},       {"defer", Tok::kw_defer},
    {"inspect", Tok::kw_inspect},
    {"in", Tok::kw_in},             {"inout", Tok::kw_inout},       {"move", Tok::kw_move},
    {"out", Tok::kw_out},           {"forward", Tok::kw_forward},   {"copy", Tok::kw_copy},
    {"const", Tok::kw_const},       {"void", Tok::kw_void},         {"bool", Tok::kw_bool},
    {"int8", Tok::kw_int8},         {"int16", Tok::kw_int16},       {"int32", Tok::kw_int32},
    {"int64", Tok::kw_int64},       {"uint8", Tok::kw_uint8},       {"uint16", Tok::kw_uint16},
    {"uint32", Tok::kw_uint32},     {"uint64", Tok::kw_uint64},     {"float32", Tok::kw_float32},
    {"float64", Tok::kw_float64},   {"char8", Tok::kw_char8},       {"char16", Tok::kw_char16},
    {"string", Tok::kw_string},     {"type", Tok::kw_type},
    {"int", Tok::kw_int},           {"uint", Tok::kw_uint},         {"f32", Tok::kw_f32},
    {"f64", Tok::kw_f64},           {"i8", Tok::kw_i8},             {"i16", Tok::kw_i16},
    {"i32", Tok::kw_i32},           {"i64", Tok::kw_i64},           {"u8", Tok::kw_u8},
    {"u16", Tok::kw_u16},           {"u32", Tok::kw_u32},           {"u64", Tok::kw_u64},
    {"short", Tok::kw_short},       {"ushort", Tok::kw_ushort},     {"long", Tok::kw_long},
    {"ulong", Tok::kw_ulong},       {"longlong", Tok::kw_longlong}, {"ulonglong", Tok::kw_ulonglong},
    {"float", Tok::kw_float},       {"double", Tok::kw_double},     {"char", Tok::kw_char},
    {"_schar", Tok::kw_schar},      {"_uchar", Tok::kw_uchar},      {"char8_t", Tok::kw_char8_t},
    {"char16_t", Tok::kw_char16_t},
};

inline constexpr std::size_t kKeywordSlots = 128;
inline constexpr std::size_t kKeywordCount = std::size(kKeywordList);

struct KeywordTable {
    std::array<KeywordEntry, kKeywordSlots> slots{};
};

[[nodiscard]] constexpr auto fnv1a(std::string_view s) noexcept -> std::uint32_t {
    std::uint32_t h = 2166136261u;
    for (char c : s) {
        h ^= static_cast<std::uint8_t>(c);
        h *= 16777619u;
    }
    return h;
}

consteval auto build_keyword_table() -> KeywordTable {
    KeywordTable t{};
    for (const auto& e : kKeywordList) {
        std::size_t h = fnv1a(e.text) % kKeywordSlots;
        while (t.slots[h].kind != Tok::eof) h = (h + 1) % kKeywordSlots;
        t.slots[h] = e;
    }
    return t;
}

inline constexpr KeywordTable kKeywordTable = build_keyword_table();

[[nodiscard]] inline auto is_ident_start(char c) noexcept -> bool {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}
[[nodiscard]] inline auto is_ident_continue(char c) noexcept -> bool {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}
[[nodiscard]] inline auto is_digit(char c) noexcept -> bool { return c >= '0' && c <= '9'; }
[[nodiscard]] inline auto is_hex(char c) noexcept -> bool {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
[[nodiscard]] inline auto is_space(char c) noexcept -> bool {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

void Scanner::skip_trivia() {
    while (!at_end()) {
        char c = peek();
        if (is_space(c)) {
            advance();
            continue;
        }
        if (c == '/' && peek(1) == '/') {
            while (!at_end() && peek() != '\n') advance();
            continue;
        }
        if (c == '/' && peek(1) == '*') {
            const auto start = pos;
            pos += 2;
            bool closed = false;
            while (!at_end()) {
                if (peek() == '*' && peek(1) == '/') {
                    pos += 2;
                    closed = true;
                    break;
                }
                advance();
            }
            if (!closed) report(ErrCode::lex_unterminated_comment, start, "块注释未闭合");
            continue;
        }
        break;
    }
}

auto Scanner::scan_identifier() -> Token {
    const auto start = pos;
    const auto begin_line = line;
    while (!at_end() && is_ident_continue(peek())) advance();
    auto text = src->text().substr(start, pos - start);
    Token t{};
    t.off = start;
    t.line = begin_line;
    t.len = static_cast<std::uint16_t>(std::min<std::size_t>(text.size(), 0xFFFF));
    if (auto kw = keyword_of(text)) {
        t.kind = *kw;
    } else {
        t.kind = Tok::identifier;
    }
    return t;
}

auto Scanner::scan_number() -> Token {
    const auto start = pos;
    const auto begin_line = line;
    bool is_float = false;
    bool has_sep = false;

    if (peek() == '0' && (peek(1) == 'x' || peek(1) == 'X' || peek(1) == 'b' || peek(1) == 'B' ||
                          peek(1) == 'o' || peek(1) == 'O')) {
        advance();  // 0
        advance();  // x/b/o
        const bool hex = true;
        while (!at_end()) {
            char c = peek();
            if (c == '_' || c == '\'') {
                has_sep = true;
                advance();
                continue;
            }
            if (hex && is_hex(c)) {
                advance();
                continue;
            }
            if (!hex && (is_digit(c) || c == 'b' || c == 'B' || c == 'o' || c == 'O' || c == 'x' ||
                         c == 'X' || is_hex(c))) {
                advance();
                continue;
            }
            break;
        }
    } else {
        while (!at_end()) {
            char c = peek();
            if (is_digit(c)) {
                advance();
                continue;
            }
            if (c == '_' || c == '\'') {
                has_sep = true;
                advance();
                continue;
            }
            break;
        }
        // 小数部分：'..' 是区间运算符，必须先判断（最长 munch 的例外）
        if (peek() == '.' && peek(1) != '.' && !is_ident_start(peek(1))) {
            is_float = true;
            advance();
            while (!at_end() && (is_digit(peek()) || peek() == '_' || peek() == '\'')) {
                if (peek() == '_' || peek() == '\'') has_sep = true;
                advance();
            }
        }
        if (peek() == 'e' || peek() == 'E') {
            const auto save = pos;
            const auto save_line = line;
            advance();
            if (peek() == '+' || peek() == '-') advance();
            if (is_digit(peek())) {
                is_float = true;
                while (!at_end() && (is_digit(peek()) || peek() == '_' || peek() == '\'')) {
                    if (peek() == '_' || peek() == '\'') has_sep = true;
                    advance();
                }
            } else {
                pos = save;
                line = save_line;
            }
        }
    }

    // 浮点后缀 f32 / f64（cpp2 写法：1.5f32 / 2f64）
    std::uint8_t flags = has_sep ? kTokHasSeparator : 0;
    if (peek() == 'f' && peek(1) == '3' && peek(2) == '2') {
        advance();
        advance();
        advance();
        is_float = true;
        flags |= kTokIsFloatSuffix;
    } else if (peek() == 'f' && peek(1) == '6' && peek(2) == '4') {
        advance();
        advance();
        advance();
        is_float = true;
        flags |= kTokIsFloatSuffix;
    }

    Token t{};
    t.off = start;
    t.line = begin_line;
    t.kind = is_float ? Tok::float_lit : Tok::int_lit;
    t.flags = flags;
    auto text = src->text().substr(start, pos - start);
    t.len = static_cast<std::uint16_t>(std::min<std::size_t>(text.size(), 0xFFFF));

    // 就地求值校验：溢出/格式错误在这里报，parser 不会再重复判断
    if (is_float) {
        double v = 0;
        if (auto code = parse_float_literal(text, v); code != ErrCode::none) {
            report(code, start, std::string{"非法的浮点字面量: "} + std::string{text});
            t.kind = Tok::error;
        }
    } else {
        std::int64_t v = 0;
        if (auto code = parse_int_literal(text, v); code != ErrCode::none) {
            report(code, start, std::string{"非法的整数字面量: "} + std::string{text});
            t.kind = Tok::error;
        }
    }
    return t;
}

auto Scanner::scan_string(bool raw) -> Token {
    const auto start = pos;
    const auto begin_line = line;
    const char quote = advance();  // 开引号
    bool closed = false;
    while (!at_end()) {
        char c = peek();
        if (!raw && c == '\\') {
            advance();
            if (!at_end()) advance();
            continue;
        }
        // 插值 `(expr)$` 的表达式里可以出现字符串字面量（`"[(m["a"]$)]"`）：
        // 遇到 `(` 先预判匹配的 `)` 后面是不是 `$`，是则把整段按插值扫描，
        // 期间允许嵌套字符串（带自己的转义）。否则仍按普通字符处理。
        if (!raw && c == '(') {
            const auto& src_text = src->text();
            std::size_t k = pos + 1;
            int probe_depth = 1;
            while (k < src_text.size() && probe_depth > 0) {
                const char d = src_text[k];
                if (d == '"') {
                    ++k;
                    while (k < src_text.size() && src_text[k] != '"') {
                        if (src_text[k] == static_cast<char>(92)) ++k;
                        ++k;
                    }
                    if (k < src_text.size()) ++k;
                    continue;
                }
                if (d == '(') ++probe_depth;
                else if (d == ')') --probe_depth;
                ++k;
            }
            if (probe_depth == 0 && k < src_text.size() && src_text[k] == '$') {
                advance();  // '('
                int depth = 1;
                while (!at_end() && depth > 0) {
                    const char e = peek();
                    if (e == '"') {
                        advance();
                        while (!at_end() && peek() != '"') {
                            if (peek() == static_cast<char>(92)) advance();
                            if (!at_end()) advance();
                        }
                        if (!at_end()) advance();
                        continue;
                    }
                    if (e == '(') ++depth;
                    else if (e == ')') --depth;
                    advance();
                }
                continue;
            }
        }
        if (c == quote) {
            advance();
            closed = true;
            break;
        }
        if (!raw && c == '\n') break;  // 普通字符串不允许裸换行
        advance();
    }

    Token t{};
    t.off = start;
    t.line = begin_line;
    t.len = static_cast<std::uint16_t>(std::min<std::size_t>(pos - start, 0xFFFF));
    t.kind = Tok::string_lit;
    t.flags = raw ? kTokIsRawString : 0;

    if (!closed) {
        report(ErrCode::lex_unterminated_string, start, "字符串字面量未闭合");
        t.kind = Tok::error;
        return t;
    }

    // 反转义校验（内容不含首尾引号）
    auto content = src->text().substr(start + 1, (pos - 1) - (start + 1));
    std::string tmp;
    if (auto code = unescape_string(content, tmp, raw); code != ErrCode::none) {
        report(code, start, "字符串包含非法转义序列");
        t.kind = Tok::error;
    }
    return t;
}

auto Scanner::scan_raw_cpp_string() -> Token {
    const auto start = pos;
    const auto begin_line = line;
    advance();  // R
    advance();  // "
    std::string delim;
    while (!at_end() && peek() != '(') {
        if (delim.size() >= 16) break;
        delim.push_back(advance());
    }
    if (at_end() || peek() != '(') {
        report(ErrCode::lex_unterminated_string, start, "raw 字符串缺少 '('");
        Token t{};
        t.off = start;
        t.line = begin_line;
        t.len = static_cast<std::uint16_t>(std::min<std::size_t>(pos - start, 0xFFFF));
        t.kind = Tok::error;
        return t;
    }
    advance();  // '('
    std::string close{")"};
    close += delim;
    close.push_back('"');
    const auto text = src->text();
    bool closed = false;
    while (!at_end()) {
        if (text.size() >= pos + close.size() && text.substr(pos, close.size()) == close) {
            pos += static_cast<std::uint32_t>(close.size());
            closed = true;
            break;
        }
        (void)advance();
    }
    Token t{};
    t.off = start;
    t.line = begin_line;
    t.len = static_cast<std::uint16_t>(std::min<std::size_t>(pos - start, 0xFFFF));
    t.kind = Tok::string_lit;
    t.flags = kTokIsRawString | kTokIsRawCpp;
    if (!closed) {
        report(ErrCode::lex_unterminated_string, start, "raw 字符串未闭合");
        t.kind = Tok::error;
    }
    return t;
}

auto Scanner::scan_punctuator() -> Token {
    const auto start = pos;
    const auto begin_line = line;
    auto make = [&](Tok kind, std::uint32_t n) {
        Token t{};
        t.kind = kind;
        t.off = start;
        t.line = begin_line;
        t.len = static_cast<std::uint16_t>(n);
        pos = start + n;
        return t;
    };
    char c = peek();
    char c1 = peek(1);
    char c2 = peek(2);

    // 三字符
    if (c == '<' && c1 == '=' && c2 == '>') return make(Tok::spaceship, 3);
    if (c == '.' && c1 == '.' && c2 == '.') return make(Tok::ellipsis, 3);

    // 双字符（最长 munch：':=' 先于 ':'，'->' 先于 '-'）
    switch (c) {
        case ':':
            if (c1 == ':') return make(Tok::colon_colon, 2);
            if (c1 == '=') return make(Tok::colon_eq, 2);
            return make(Tok::colon, 1);
        case '-':
            if (c1 == '>') return make(Tok::arrow, 2);
            if (c1 == '=') return make(Tok::minus_eq, 2);
            return make(Tok::minus, 1);
        case '=':
            if (c1 == '=') return make(Tok::eq_eq, 2);
            if (c1 == '>') return make(Tok::fat_arrow, 2);
            return make(Tok::eq, 1);
        case '!':
            if (c1 == '=') return make(Tok::bang_eq, 2);
            return make(Tok::bang, 1);
        case '<':
            if (c1 == '=') return make(Tok::lt_eq, 2);
            if (c1 == '-') return make(Tok::l_arrow, 2);  // 必须先于 '<' 单字符
            if (c1 == '<') return make(Tok::shl, 2);
            return make(Tok::lt, 1);
        case '>':
            if (c1 == '=') return make(Tok::gt_eq, 2);
            if (c1 == '>') return make(Tok::shr, 2);
            return make(Tok::gt, 1);
        case '&':
            if (c1 == '&') return make(Tok::amp_amp, 2);
            return make(Tok::amp, 1);
        case '|':
            if (c1 == '|') return make(Tok::pipe_pipe, 2);
            return make(Tok::pipe, 1);
        case '+':
            if (c1 == '=') return make(Tok::plus_eq, 2);
            return make(Tok::plus, 1);
        case '*':
            if (c1 == '=') return make(Tok::star_eq, 2);
            return make(Tok::star, 1);
        case '/':
            if (c1 == '=') return make(Tok::slash_eq, 2);
            return make(Tok::slash, 1);
        case '%':
            if (c1 == '=') return make(Tok::percent_eq, 2);
            return make(Tok::percent, 1);
        case '.':
            if (c1 == '.') return make(Tok::dot_dot, 2);
            return make(Tok::dot, 1);
        case '(': return make(Tok::l_paren, 1);
        case ')': return make(Tok::r_paren, 1);
        case '{': return make(Tok::l_brace, 1);
        case '}': return make(Tok::r_brace, 1);
        case '[': return make(Tok::l_square, 1);
        case ']': return make(Tok::r_square, 1);
        case ';': return make(Tok::semicolon, 1);
        case ',': return make(Tok::comma, 1);
        case '?': return make(Tok::question, 1);
        case '@': return make(Tok::at, 1);
        case '\'': return make(Tok::apostrophe, 1);
        case '^': return make(Tok::caret, 1);
        case '~': return make(Tok::tilde, 1);
        default: break;
    }

    // 非法字符：产出 error token 并跳过，由 parser 统一报告（§2.4.2 要点 5）
    report(ErrCode::lex_illegal_char, start, std::string{"非法字符 '"} + c + "'");
    return make(Tok::error, 1);
}

auto Scanner::scan_one() -> Token {
    skip_trivia();
    if (at_end()) {
        Token t{};
        t.kind = Tok::eof;
        t.off = pos;
        t.line = line;
        t.len = 0;
        return t;
    }
    char c = peek();
    if (is_ident_start(c)) {
        // r"..." 原始字符串
        if (c == 'r' && peek(1) == '"') {
            advance();
            return scan_string(true);
        }
        // R"delim(...)delim" 原始字符串
        if (c == 'R' && peek(1) == '"') {
            return scan_raw_cpp_string();
        }
        // u8"..."
        if (c == 'u' && peek(1) == '8' && peek(2) == '"') {
            advance();
            advance();
            return scan_string(false);
        }
        return scan_identifier();
    }
    if (is_digit(c)) return scan_number();
    if (c == '"') return scan_string(false);
    return scan_punctuator();
}

}  // namespace detail

auto keyword_of(std::string_view s) noexcept -> std::optional<Tok> {
    if (s.empty() || s.size() > 16) return std::nullopt;
    std::size_t h = detail::fnv1a(s) % detail::kKeywordSlots;
    for (std::size_t probe = 0; probe < detail::kKeywordSlots; ++probe) {
        const auto& e = detail::kKeywordTable.slots[h];
        if (e.kind == Tok::eof) return std::nullopt;
        if (e.text == s) return e.kind;
        h = (h + 1) % detail::kKeywordSlots;
    }
    return std::nullopt;
}

auto parse_int_literal(std::string_view text, std::int64_t& out) noexcept -> ErrCode {
    if (text.empty()) return ErrCode::lex_bad_number;
    std::size_t i = 0;
    int base = 10;
    if (text.size() > 2 && text[0] == '0') {
        char b = text[1];
        if (b == 'x' || b == 'X') {
            base = 16;
            i = 2;
        } else if (b == 'b' || b == 'B') {
            base = 2;
            i = 2;
        } else if (b == 'o' || b == 'O') {
            base = 8;
            i = 2;
        }
    }
    if (i >= text.size()) return ErrCode::lex_bad_number;

    constexpr std::uint64_t kLimit = 0x7FFF'FFFF'FFFF'FFFFull;  // INT64_MAX
    std::uint64_t acc = 0;
    bool any = false;
    for (; i < text.size(); ++i) {
        char c = text[i];
        if (c == '_' || c == '\'') continue;
        int d = -1;
        if (c >= '0' && c <= '9') {
            d = c - '0';
        } else if (c >= 'a' && c <= 'z') {
            d = c - 'a' + 10;
        } else if (c >= 'A' && c <= 'Z') {
            d = c - 'A' + 10;
        } else {
            return ErrCode::lex_bad_number;
        }
        if (d < 0 || d >= base) return ErrCode::lex_bad_number;
        any = true;
        if (acc > (kLimit - static_cast<std::uint64_t>(d)) / static_cast<std::uint64_t>(base)) {
            return ErrCode::lex_number_overflow;
        }
        acc = acc * static_cast<std::uint64_t>(base) + static_cast<std::uint64_t>(d);
    }
    if (!any) return ErrCode::lex_bad_number;
    out = static_cast<std::int64_t>(acc);
    return ErrCode::none;
}

auto parse_float_literal(std::string_view text, double& out) noexcept -> ErrCode {
    std::string clean;
    clean.reserve(text.size());
    for (char c : text) {
        if (c == '_' || c == '\'') continue;
        if (c == 'f' || c == 'F') break;  // f32/f64 后缀
        clean.push_back(c);
    }
    if (clean.empty()) return ErrCode::lex_bad_number;
    try {
        std::size_t used = 0;
        double v = std::stod(clean, &used);
        if (used != clean.size()) return ErrCode::lex_bad_number;
        out = v;
    } catch (...) {
        return ErrCode::lex_bad_number;
    }
    return ErrCode::none;
}

auto unescape_string(std::string_view content, std::string& out, bool raw) -> ErrCode {
    out.clear();
    out.reserve(content.size());
    if (raw) {
        out.assign(content);
        return ErrCode::none;
    }
    for (std::size_t i = 0; i < content.size(); ++i) {
        char c = content[i];
        if (c != '\\') {
            out.push_back(c);
            continue;
        }
        if (i + 1 >= content.size()) return ErrCode::lex_bad_escape;
        char e = content[++i];
        switch (e) {
            case 'n': out.push_back('\n'); break;
            case 't': out.push_back('\t'); break;
            case 'r': out.push_back('\r'); break;
            case '0': out.push_back('\0'); break;
            case '\\': out.push_back('\\'); break;
            case '\'': out.push_back('\''); break;
            case '"': out.push_back('"'); break;
            case 'x': {
                if (i + 2 >= content.size()) return ErrCode::lex_bad_escape;
                auto hexv = [](char h) -> int {
                    if (h >= '0' && h <= '9') return h - '0';
                    if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                    if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                    return -1;
                };
                int hi = hexv(content[i + 1]);
                int lo = hexv(content[i + 2]);
                if (hi < 0 || lo < 0) return ErrCode::lex_bad_escape;
                out.push_back(static_cast<char>(hi * 16 + lo));
                i += 2;
                break;
            }
            default:
                return ErrCode::lex_bad_escape;
        }
    }
    return ErrCode::none;
}

auto tokenize(std::shared_ptr<const SourceFile> src) -> TokenStream {
    TokenStream ts{};
    ts.src = std::move(src);
    if (!ts.src) return ts;
    detail::Scanner sc{ts.src.get()};
    const auto limit = ts.src->size() + 1;
    ts.tokens.reserve(limit / 3 + 8);
    for (;;) {
        Token t = sc.scan_one();
        ts.tokens.push_back(t);
        if (t.kind == Tok::eof) break;
    }
    ts.diagnostics = std::move(sc.diags);
    return ts;
}

namespace detail {

// 真正的协程体：不进导出接口，只在 stream_tokens 内启动（确保帧落在调用者指定的 arena 上）。
auto stream_impl(std::shared_ptr<const SourceFile> src) -> coro::Generator<Token> {
    detail::Scanner sc{src.get()};
    for (;;) {
        Token t = sc.scan_one();
        co_yield t;
        if (t.kind == Tok::eof) co_return;
    }
}

}  // namespace detail

auto stream_tokens(std::shared_ptr<const SourceFile> src, coro::Arena& arena)
    -> coro::Generator<Token> {
    coro::ArenaScope scope{arena};   // 帧分配发生在本语句内，因此落在 arena 上
    return detail::stream_impl(std::move(src));
}

}  // namespace cupel::syntax
