// cupel.wast.driver —— .wast 文本的**最小**解析层（驱动 `tools/cupel-wast` 与单测共用）。
//
// 边界（诚实声明，见 tools/cupel-wast.cpp 顶部）：
//   · 只解析 s-expression 外壳与断言结构；不负责把 module 变成 wasm 字节（在 .cpp 里）。
//   · 支持 assert_return / assert_trap / assert_invalid / assert_malformed /
//     assert_exhaustion / assert_unlinkable 这几种顶层形态的**结构**；
//     语义支持程度由执行器逐条判定并计数（不支持的语法一律计 skip，不算 pass）。
//   · 字符串按 WAT 文本格式解码（\xx、\u{...}、常见转义），供 data 段与名字使用。
//
// 为什么是**模块**而不是头文件：本仓 `tools/` 属业务目录，`check_include.py` 禁止任何
// `#include`；共用逻辑只能做成模块。单测同样 `import cupel.wast.driver;`。
module;

export module cupel.wast.driver;

export import std;   // 解析层用到 std::format / std::string / std::vector 等

export namespace cupel::wast {
/// s-expression 节点。字符串/原子都放 text；list 用 items。
struct Node {
    enum class Kind { atom, str, list };
    Kind kind{Kind::atom};
    std::string text{};
    std::vector<Node> items{};
    int line{0};
    std::size_t begin{0};
    std::size_t end{0};

    [[nodiscard]] auto is_atom(std::string_view s) const noexcept -> bool {
        return kind == Kind::atom && text == s;
    }
    [[nodiscard]] auto is_list(std::string_view head) const noexcept -> bool {
        return kind == Kind::list && !items.empty() && items.front().is_atom(head);
    }
    [[nodiscard]] auto head() const noexcept -> std::string_view {
        if (kind != Kind::list || items.empty()) return {};
        return items.front().text;
    }
};

/// 断言里的类型值。`nan_canonical` / `nan_arithmetic` 只允许出现在期望值里。
enum class ValueKind : std::uint8_t {
    i32,
    i64,
    f32,
    f64,
    nan_canonical,
    nan_arithmetic,
    unsupported,
};

struct Value {
    ValueKind kind{ValueKind::unsupported};
    std::uint64_t bits{};   ///< i32/i64 为位模式；f32 只用低 32 位；f64 全 64 位
    std::string text{};     ///< 原字面量（诊断用）
    bool valid{false};
};

enum class CaseKind : std::uint8_t {
    module,
    assert_return,
    assert_trap,
    assert_invalid,
    assert_malformed,
    assert_exhaustion,
    assert_unlinkable,
    other,
};

[[nodiscard]] inline auto case_kind_name(CaseKind k) noexcept -> std::string_view {
    switch (k) {
        case CaseKind::module: return "module";
        case CaseKind::assert_return: return "assert_return";
        case CaseKind::assert_trap: return "assert_trap";
        case CaseKind::assert_invalid: return "assert_invalid";
        case CaseKind::assert_malformed: return "assert_malformed";
        case CaseKind::assert_exhaustion: return "assert_exhaustion";
        case CaseKind::assert_unlinkable: return "assert_unlinkable";
        case CaseKind::other: return "other";
    }
    return "?";
}

/// 一个 action：目前只认 `(invoke ...)`；`(get ...)` 等标记为未支持。
struct Action {
    bool is_invoke{false};
    std::string module{};   ///< 空 = 当前模块；否则是 `$name` 的裸名（不含 '$'）
    std::string name{};
    std::vector<Value> args{};
    bool valid{false};
};

struct Case {
    CaseKind kind{CaseKind::other};
    int line{0};
    std::string path{};
    std::string raw{};
    /// `(module ...)`、`(assert_invalid (module ...) ...)` 等的模块节点。
    Node module{};
    Action action{};
    std::vector<Value> expected{};
    std::string expect_msg{};
    bool well_formed{true};
    std::string note{};
};

struct ParsedFile {
    std::string path{};
    std::vector<Case> cases{};
    std::size_t error_count{0};
    std::string error{};

    [[nodiscard]] auto assertion_count() const noexcept -> std::size_t {
        std::size_t n = 0;
        for (const auto& c : cases) {
            if (c.kind != CaseKind::module) ++n;
        }
        return n;
    }
    [[nodiscard]] auto count(CaseKind k) const noexcept -> std::size_t {
        std::size_t n = 0;
        for (const auto& c : cases) {
            if (c.kind == k) ++n;
        }
        return n;
    }
};

// ————————————————————————————————————————————————————————————————
// 数字字面量
// ————————————————————————————————————————————————————————————————

namespace detail {

[[nodiscard]] inline auto strip_underscores(std::string_view s) -> std::string {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        if (c != '_') out.push_back(c);
    }
    return out;
}

/// 解析无符号整数（十进制/0x 十六进制，允许前导 +）。失败返回 nullopt。
[[nodiscard]] inline auto parse_u64(std::string_view text, std::uint64_t& out) -> bool {
    const auto s0 = strip_underscores(text);
    std::string_view s{s0};
    bool neg = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    if (s.empty()) return false;
    std::uint64_t base = 10;
    if (s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        base = 16;
        s.remove_prefix(2);
    }
    if (s.empty()) return false;
    std::uint64_t v = 0;
    for (char c : s) {
        unsigned d = 0;
        if (c >= '0' && c <= '9') d = static_cast<unsigned>(c - '0');
        else if (base == 16 && c >= 'a' && c <= 'f') d = static_cast<unsigned>(c - 'a' + 10);
        else if (base == 16 && c >= 'A' && c <= 'F') d = static_cast<unsigned>(c - 'A' + 10);
        else return false;
        if (d >= base) return false;
        if (v > (std::numeric_limits<std::uint64_t>::max() - d) / base) return false;
        v = v * base + d;
    }
    out = neg ? (0ull - v) : v;
    return true;
}

[[nodiscard]] inline auto parse_i32_bits(std::string_view text, std::uint64_t& out) -> bool {
    std::uint64_t v = 0;
    if (!parse_u64(text, v)) return false;
    // 规范允许 [-2^31, 2^32-1]；超出即字面量非法。
    if (!text.empty() && text.front() == '-') {
        if (v < (0ull - static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max())) - 1ull) {
            return false;
        }
    } else if (v > 0xFFFF'FFFFull) {
        return false;
    }
    out = static_cast<std::uint32_t>(v);
    return true;
}

[[nodiscard]] inline auto parse_i64_bits(std::string_view text, std::uint64_t& out) -> bool {
    std::uint64_t v = 0;
    if (!parse_u64(text, v)) return false;
    const bool neg = !text.empty() && text.front() == '-';
    if (neg) {
        if (v < (0ull - static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) - 1ull) {
            return false;
        }
    }
    out = v;
    return true;
}

[[nodiscard]] inline auto is_hex_float(std::string_view s) -> bool {
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) s.remove_prefix(1);
    return s.size() >= 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
}

/// 解析浮点字面量（十进制/十六进制/inf/nan/nan:0x...）。
/// `allow_nan_special` 为真时接受 nan:canonical / nan:arithmetic（仅期望值）。
[[nodiscard]] inline auto parse_float_value(std::string_view text, ValueKind fk,
                                            bool allow_nan_special) -> Value {
    Value v{};
    v.text = std::string{text};
    const auto s0 = strip_underscores(text);
    std::string_view s{s0};
    bool neg = false;
    if (!s.empty() && (s.front() == '+' || s.front() == '-')) {
        neg = s.front() == '-';
        s.remove_prefix(1);
    }
    const bool is32 = fk == ValueKind::f32;
    if (allow_nan_special && s == "nan:canonical") {
        v.kind = ValueKind::nan_canonical;
        v.valid = true;
        return v;
    }
    if (allow_nan_special && s == "nan:arithmetic") {
        v.kind = ValueKind::nan_arithmetic;
        v.valid = true;
        return v;
    }
    if (s == "inf") {
        v.kind = fk;
        v.bits = is32 ? (neg ? 0xFF80'0000ull : 0x7F80'0000ull)
                      : (neg ? 0xFFF0'0000'0000'0000ull : 0x7FF0'0000'0000'0000ull);
        v.valid = true;
        return v;
    }
    if (s == "nan") {
        v.kind = fk;
        const std::uint64_t payload = is32 ? 0x0040'0000ull : 0x0008'0000'0000'0000ull;
        const std::uint64_t exp = is32 ? 0x7F80'0000ull : 0x7FF0'0000'0000'0000ull;
        v.bits = exp | payload | (neg ? (is32 ? 0x8000'0000ull : 0x8000'0000'0000'0000ull) : 0);
        v.valid = true;
        return v;
    }
    if (s.starts_with("nan:0x") || s.starts_with("nan:0X")) {
        std::uint64_t payload = 0;
        if (!parse_u64(s.substr(4), payload)) return v;
        const std::uint64_t max_payload = is32 ? 0x007F'FFFFull : 0x000F'FFFF'FFFF'FFFFull;
        if (payload == 0 || payload > max_payload) return v;
        const std::uint64_t exp = is32 ? 0x7F80'0000ull : 0x7FF0'0000'0000'0000ull;
        v.kind = fk;
        v.bits = exp | payload | (neg ? (is32 ? 0x8000'0000ull : 0x8000'0000'0000'0000ull) : 0);
        v.valid = true;
        return v;
    }

    // 交给 C 库做正确舍入：MSVC UCRT 支持十六进制浮点（0x1.921fb6p+2）。
    std::string clean{text};
    clean.erase(std::remove(clean.begin(), clean.end(), '_'), clean.end());
    const char* begin = clean.c_str();
    char* endp = nullptr;
    std::uint64_t bits = 0;
    if (is32) {
        const float f = std::strtof(begin, &endp);
        if (endp == begin || *endp != '\0') return v;
        std::uint32_t u = 0;
        std::memcpy(&u, &f, sizeof u);
        bits = u;
    } else {
        const double d = std::strtod(begin, &endp);
        if (endp == begin || *endp != '\0') return v;
        std::memcpy(&bits, &d, sizeof bits);
    }
    v.kind = fk;
    v.bits = bits;
    v.valid = true;
    return v;
}

}  // namespace detail

/// 严格数字字面量词法（规范 §6.3.1，`assert_malformed` 判定用）。
///
/// 为什么单独写一份：`parse_u64` / `parse_float_value` 是**宽松**解析器（先删掉所有
/// 下划线再交给 strtoul/strtod），它服务于"能跑起来的模块"；而畸形判定必须按文本
/// 格式的**词法**判：下划线只能夹在两个数字之间（`1_000` 合法，`_100` / `99_` /
/// `1__000` / `0x1_.0` 都非法）。
namespace detail {

[[nodiscard]] inline auto is_digit(std::string_view s, std::size_t i, bool hex) -> bool {
    if (i >= s.size()) return false;
    const char c = s[i];
    if (c >= '0' && c <= '9') return true;
    return hex && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
}

/// 读一段 `digit ('_'? digit)*`，返回是否至少有一个 digit 且下划线位置合法。
/// 成功时 `i` 停在第一个非 digit/下划线处。
[[nodiscard]] inline auto digit_run(std::string_view s, std::size_t& i, bool hex) -> bool {
    if (!is_digit(s, i, hex)) return false;
    ++i;
    for (;;) {
        if (i < s.size() && is_digit(s, i, hex)) {
            ++i;
            continue;
        }
        // 下划线后面必须紧跟 digit（否则是本段末尾的非法下划线）
        if (i < s.size() && s[i] == '_' && is_digit(s, i + 1, hex)) {
            i += 2;
            continue;
        }
        return true;
    }
}

[[nodiscard]] inline auto int_literal_ok(std::string_view text) -> bool {
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) text.remove_prefix(1);
    if (text.empty()) return false;
    std::size_t i = 0;
    bool hex = false;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        hex = true;
        i = 2;
    }
    if (!digit_run(text, i, hex)) return false;
    return i == text.size();
}

/// 浮点字面量：`[+-]? (inf | nan | nan:0x hexnum | num)`。
/// num 的十进制形式 `digit+ ('.' digit*)? ([eE][+-]? digit+)?`，
/// 十六进制形式 `0x hex+ ('.' hex*)? ([pP][+-]? digit+)?`。
[[nodiscard]] inline auto float_literal_ok(std::string_view text) -> bool {
    if (!text.empty() && (text.front() == '+' || text.front() == '-')) text.remove_prefix(1);
    if (text.empty()) return false;
    if (text == "inf" || text == "nan") return true;
    if (text.starts_with("nan:0x") || text.starts_with("nan:0X")) {
        std::size_t i = 6;
        return digit_run(text, i, true) && i == text.size();
    }
    bool hex = false;
    std::size_t i = 0;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        hex = true;
        i = 2;
    }
    if (!digit_run(text, i, hex)) return false;
    if (i < text.size() && text[i] == '.') {
        ++i;
        // '.' 后面允许空（`1.` 合法），但下划线仍不能贴在 '.' 上。
        if (is_digit(text, i, hex)) {
            if (!digit_run(text, i, hex)) return false;
        } else if (i < text.size() && text[i] == '_') {
            return false;
        }
    }
    if (i < text.size() && (text[i] == 'e' || text[i] == 'E' || text[i] == 'p' || text[i] == 'P')) {
        const bool is_exp = text[i] == 'e' || text[i] == 'E';
        // 十进制只能 e/E，十六进制只能 p/P。
        if (is_exp == hex) return false;
        ++i;
        if (i < text.size() && (text[i] == '+' || text[i] == '-')) ++i;
        std::size_t j = i;
        if (!digit_run(text, j, false)) return false;
        i = j;
    }
    return i == text.size();
}

/// 十进制/十六进制浮点数量值的范围检查：字面量必须落在类型能表示的范围内
/// （溢出到 ±inf 是 malformed）。下溢到 0 不在此列（规范允许舍入）。
[[nodiscard]] inline auto float_literal_in_range(std::string_view text, bool is32) -> bool {
    std::string clean{text};
    clean.erase(std::remove(clean.begin(), clean.end(), '_'), clean.end());
    const char* begin = clean.c_str();
    char* endp = nullptr;
    if (is32) {
        const float f = std::strtof(begin, &endp);
        if (endp == begin || *endp != '\0') return false;
        return !std::isinf(f);
    }
    const double d = std::strtod(begin, &endp);
    if (endp == begin || *endp != '\0') return false;
    return !std::isinf(d);
}

}  // namespace detail

/// 解析 `i32.const` / `i64.const` / `f32.const` / `f64.const` 的参数节点。
[[nodiscard]] inline auto parse_value(const Node& n, bool allow_nan_special) -> Value {
    Value v{};
    if (n.kind != Node::Kind::list || n.items.size() < 2) return v;
    const auto& head = n.items[0].text;
    const auto& arg = n.items[1];
    if (arg.kind != Node::Kind::atom) return v;
    std::uint64_t bits = 0;
    if (head == "i32.const" && detail::parse_i32_bits(arg.text, bits)) {
        v.kind = ValueKind::i32;
        v.bits = bits;
        v.text = arg.text;
        v.valid = true;
    } else if (head == "i64.const" && detail::parse_i64_bits(arg.text, bits)) {
        v.kind = ValueKind::i64;
        v.bits = bits;
        v.text = arg.text;
        v.valid = true;
    } else if (head == "f32.const") {
        v = detail::parse_float_value(arg.text, ValueKind::f32, allow_nan_special);
    } else if (head == "f64.const") {
        v = detail::parse_float_value(arg.text, ValueKind::f64, allow_nan_special);
    } else {
        v.text = arg.text;
    }
    return v;
}

// ————————————————————————————————————————————————————————————————
// 词法 + s-expression
// ————————————————————————————————————————————————————————————————

namespace detail {

struct Token {
    enum class Kind { lparen, rparen, atom, str, end };
    Kind kind{Kind::end};
    std::string text{};
    int line{0};
    std::size_t begin{0};
    std::size_t end{0};
};

class Lexer {
public:
    Lexer(std::string_view src, int& line, bool strict_tokens = false)
        : src_(src), line_(line), strict_tokens_(strict_tokens) {}

    auto next() -> Token {
        const bool skipped = skip_space_and_comments();
        Token t{};
        t.begin = pos_;
        t.line = line_;
        if (pos_ >= src_.size()) {
            t.kind = Token::Kind::end;
            t.end = pos_;
            return t;
        }
        const char c = src_[pos_];
        if (c == '(') {
            ++pos_;
            t.kind = Token::Kind::lparen;
            t.text = "(";
        } else if (c == ')') {
            ++pos_;
            t.kind = Token::Kind::rparen;
            t.text = ")";
        } else if (c == '"') {
            t.kind = Token::Kind::str;
            t.text = read_string();
        } else {
            t.kind = Token::Kind::atom;
            const auto start = pos_;
            while (pos_ < src_.size()) {
                const char d = src_[pos_];
                if (std::isspace(static_cast<unsigned char>(d)) || d == '(' || d == ')' ||
                    d == '"') {
                    break;
                }
                if (d == ';' && pos_ + 1 < src_.size() && src_[pos_ + 1] == ';') break;
                ++pos_;
            }
            t.text = std::string{src_.substr(start, pos_ - start)};
        }
        t.end = pos_;
        // 严格模式：规范要求 token 之间必须有空白/注释分隔（括号自带定界）。
        // `(data"a")` / `(func "a"x)` / `(data $l"a")` 这类"粘在一起"的写法是
        // 畸形文本，而不是两个相邻 token。
        if (strict_tokens_ && !skipped && have_prev_ &&
            (prev_kind_ == Token::Kind::atom || prev_kind_ == Token::Kind::str ||
             prev_kind_ == Token::Kind::rparen) &&
            (t.kind == Token::Kind::atom || t.kind == Token::Kind::str)) {
            token_error_ = true;
            error_line_ = t.line;
        }
        prev_kind_ = t.kind;
        have_prev_ = true;
        return t;
    }

    [[nodiscard]] auto pos() const noexcept -> std::size_t { return pos_; }
    [[nodiscard]] auto token_error() const noexcept -> bool { return token_error_; }
    [[nodiscard]] auto error_line() const noexcept -> int { return error_line_; }

private:
    auto skip_space_and_comments() -> bool {
        bool skipped = false;
        for (;;) {
            while (pos_ < src_.size() &&
                   std::isspace(static_cast<unsigned char>(src_[pos_]))) {
                if (src_[pos_] == '\n') ++line_;
                ++pos_;
                skipped = true;
            }
            if (pos_ + 1 < src_.size() && src_[pos_] == ';' && src_[pos_ + 1] == ';') {
                while (pos_ < src_.size() && src_[pos_] != '\n') ++pos_;
                skipped = true;
                continue;
            }
            if (pos_ + 1 < src_.size() && src_[pos_] == '(' && src_[pos_ + 1] == ';') {
                int depth = 1;
                pos_ += 2;
                skipped = true;
                while (pos_ < src_.size() && depth > 0) {
                    if (pos_ + 1 < src_.size() && src_[pos_] == '(' && src_[pos_ + 1] == ';') {
                        ++depth;
                        pos_ += 2;
                    } else if (pos_ + 1 < src_.size() && src_[pos_] == ';' &&
                               src_[pos_ + 1] == ')') {
                        --depth;
                        pos_ += 2;
                    } else {
                        if (src_[pos_] == '\n') ++line_;
                        ++pos_;
                    }
                }
                continue;
            }
            break;
        }
        return skipped;
    }

    auto read_string() -> std::string {
        ++pos_;  // 跳过开引号
        std::string out;
        while (pos_ < src_.size()) {
            const char c = src_[pos_];
            if (c == '"') {
                ++pos_;
                return out;
            }
            if (c == '\n') ++line_;
            if (c != '\\') {
                out.push_back(c);
                ++pos_;
                continue;
            }
            ++pos_;
            if (pos_ >= src_.size()) break;
            const char e = src_[pos_];
            if (e == 'n') { out.push_back('\n'); ++pos_; }
            else if (e == 't') { out.push_back('\t'); ++pos_; }
            else if (e == 'r') { out.push_back('\r'); ++pos_; }
            else if (e == '"') { out.push_back('"'); ++pos_; }
            else if (e == '\'') { out.push_back('\''); ++pos_; }
            else if (e == '\\') { out.push_back('\\'); ++pos_; }
            else if (e == '\n') { ++line_; ++pos_; }  // 行继续
            else if (e == 'u' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '{') {
                pos_ += 2;
                std::uint32_t cp = 0;
                bool any = false;
                while (pos_ < src_.size() && src_[pos_] != '}') {
                    const char h = src_[pos_];
                    unsigned d = 0;
                    if (h >= '0' && h <= '9') d = static_cast<unsigned>(h - '0');
                    else if (h >= 'a' && h <= 'f') d = static_cast<unsigned>(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') d = static_cast<unsigned>(h - 'A' + 10);
                    else break;
                    cp = cp * 16 + d;
                    any = true;
                    ++pos_;
                }
                if (pos_ < src_.size() && src_[pos_] == '}') ++pos_;
                if (any) {
                    if (cp < 0x80) {
                        out.push_back(static_cast<char>(cp));
                    } else if (cp < 0x800) {
                        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else if (cp < 0x10000) {
                        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    } else {
                        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                    }
                }
            } else {
                // \xx：两个十六进制字节
                auto hex = [](char h) -> int {
                    if (h >= '0' && h <= '9') return h - '0';
                    if (h >= 'a' && h <= 'f') return h - 'a' + 10;
                    if (h >= 'A' && h <= 'F') return h - 'A' + 10;
                    return -1;
                };
                const int hi = hex(e);
                const int lo = (pos_ + 1 < src_.size()) ? hex(src_[pos_ + 1]) : -1;
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>((hi << 4) | lo));
                    pos_ += 2;
                } else {
                    out.push_back(e);
                    ++pos_;
                }
            }
        }
        return out;
    }

    std::string_view src_;
    std::size_t pos_{0};
    int& line_;
    bool strict_tokens_{false};
    Token::Kind prev_kind_{Token::Kind::end};
    bool have_prev_{false};
    bool token_error_{false};
    int error_line_{0};
};

}  // namespace detail

// ————————————————————————————————————————————————————————————————
// 顶层：把文本切成 s-expression 列表
// ————————————————————————————————————————————————————————————————

/// `strict_tokens`：按 WAT 文本格式要求 token 之间必须有分隔（见 Lexer::next）。
/// 只给畸形判定用；普通 `.wast` 解析保持宽松，避免语料里合法的紧凑写法被误伤。
[[nodiscard]] inline auto parse_sexprs(std::string_view text, std::vector<Node>& out,
                                       std::string& err, bool strict_tokens = false) -> bool {
    // 这里用一个显式栈的非递归 parser，避免上面递归实现在嵌套 list 上丢状态。
    int line = 1;
    detail::Lexer lex{text, line, strict_tokens};
    std::vector<Node> stack{};
    for (;;) {
        auto t = lex.next();
        if (lex.token_error()) {
            err = std::format("第 {} 行的 token 之间缺少分隔", lex.error_line());
            return false;
        }
        if (t.kind == detail::Token::Kind::end) break;
        if (t.kind == detail::Token::Kind::lparen) {
            Node n{};
            n.kind = Node::Kind::list;
            n.line = t.line;
            n.begin = t.begin;
            stack.push_back(std::move(n));
            if (stack.size() > 4096) {
                err = "s-expression 嵌套超过 4096 层";
                return false;
            }
            continue;
        }
        if (t.kind == detail::Token::Kind::rparen) {
            if (stack.empty()) {
                err = std::format("第 {} 行出现多余的 ')'", t.line);
                return false;
            }
            Node done = std::move(stack.back());
            stack.pop_back();
            done.end = t.end;
            if (stack.empty()) out.push_back(std::move(done));
            else stack.back().items.push_back(std::move(done));
            continue;
        }
        Node n{};
        n.line = t.line;
        n.begin = t.begin;
        n.end = t.end;
        if (t.kind == detail::Token::Kind::atom) n.kind = Node::Kind::atom;
        else if (t.kind == detail::Token::Kind::str) n.kind = Node::Kind::str;
        else {
            err = std::format("第 {} 行出现意外 token", t.line);
            return false;
        }
        n.text = std::move(t.text);
        if (stack.empty()) out.push_back(std::move(n));
        else stack.back().items.push_back(std::move(n));
    }
    if (!stack.empty()) {
        err = std::format("第 {} 行的 '(' 没有闭合", stack.back().line);
        return false;
    }
    return true;
}

// ————————————————————————————————————————————————————————————————
// 断言结构
// ————————————————————————————————————————————————————————————————

namespace detail {

[[nodiscard]] inline auto unquote_module_name(const std::string& s) -> std::string {
    if (!s.empty() && s.front() == '$') return s.substr(1);
    return s;
}

[[nodiscard]] inline auto parse_action(const Node& n) -> Action {
    Action a{};
    if (n.kind != Node::Kind::list || n.items.empty()) return a;
    if (n.items[0].text != "invoke") return a;
    std::size_t i = 1;
    if (i < n.items.size() && n.items[i].kind == Node::Kind::atom) {
        a.module = unquote_module_name(n.items[i].text);
        ++i;
    }
    if (i >= n.items.size() || n.items[i].kind != Node::Kind::str) return a;
    a.name = n.items[i].text;
    ++i;
    for (; i < n.items.size(); ++i) {
        Value v = parse_value(n.items[i], /*allow_nan_special=*/false);
        if (!v.valid) {
            a.valid = false;
            return a;
        }
        a.args.push_back(std::move(v));
    }
    a.is_invoke = true;
    a.valid = true;
    return a;
}

[[nodiscard]] inline auto module_node(const Node& n) -> Node {
    if (n.kind == Node::Kind::list && n.is_list("module")) return n;
    return {};
}

}  // namespace detail

[[nodiscard]] inline auto parse_file(std::string_view path, std::string_view text)
    -> ParsedFile {
    ParsedFile f{};
    f.path = std::string{path};
    std::vector<Node> forms{};
    std::string err{};
    if (!parse_sexprs(text, forms, err)) {
        ++f.error_count;
        f.error = err;
        return f;
    }
    for (auto& form : forms) {
        if (form.kind != Node::Kind::list || form.items.empty()) continue;
        Case c{};
        c.line = form.line;
        c.path = f.path;
        const auto head = form.items[0].text;
        if (head == "module") {
            c.kind = CaseKind::module;
            c.module = form;
        } else if (head == "assert_return") {
            c.kind = CaseKind::assert_return;
            if (form.items.size() < 2) {
                c.well_formed = false;
                c.note = "assert_return 缺少 action";
            } else {
                c.action = detail::parse_action(form.items[1]);
                if (!c.action.valid) {
                    c.well_formed = false;
                    c.note = "action 不是可解析的 invoke";
                }
                for (std::size_t i = 2; i < form.items.size(); ++i) {
                    Value v = parse_value(form.items[i], /*allow_nan_special=*/true);
                    if (!v.valid) {
                        c.well_formed = false;
                        c.note = "期望值不是 i32/i64/f32/f64.const";
                    }
                    c.expected.push_back(std::move(v));
                }
            }
        } else if (head == "assert_trap" || head == "assert_exhaustion") {
            c.kind = head == "assert_trap" ? CaseKind::assert_trap : CaseKind::assert_exhaustion;
            if (form.items.size() < 2) {
                c.well_formed = false;
                c.note = "缺少 action";
            } else if (form.items[1].is_list("module")) {
                // `(assert_trap (module ...) "msg")`：模块**实例化**时 trap（elem/data 段越界）。
                // 以前把这种形态当"action 不可解析"整条 skip；现在结构上认下来，
                // 由执行器真去实例化并比对 trap 原因。
                c.module = detail::module_node(form.items[1]);
                if (form.items.size() >= 3 && form.items[2].kind == Node::Kind::str) {
                    c.expect_msg = form.items[2].text;
                } else {
                    c.well_formed = false;
                    c.note = "缺少期望 trap 消息字符串";
                }
            } else {
                c.action = detail::parse_action(form.items[1]);
                if (!c.action.valid) {
                    c.well_formed = false;
                    c.note = "action 不是可解析的 invoke";
                }
                if (form.items.size() >= 3 && form.items[2].kind == Node::Kind::str) {
                    c.expect_msg = form.items[2].text;
                } else {
                    c.well_formed = false;
                    c.note = "缺少期望 trap 消息字符串";
                }
            }
        } else if (head == "assert_invalid" || head == "assert_malformed" ||
                   head == "assert_unlinkable") {
            c.kind = head == "assert_invalid"   ? CaseKind::assert_invalid
                     : head == "assert_malformed" ? CaseKind::assert_malformed
                                                  : CaseKind::assert_unlinkable;
            if (form.items.size() >= 2) {
                c.module = detail::module_node(form.items[1]);
                if (c.module.kind != Node::Kind::list) {
                    c.well_formed = false;
                    c.note = "断言里没有 (module ...)";
                }
                if (form.items.size() >= 3 && form.items[2].kind == Node::Kind::str) {
                    c.expect_msg = form.items[2].text;
                }
            } else {
                c.well_formed = false;
                c.note = "断言缺少 module";
            }
        } else {
            c.kind = CaseKind::other;
            // 顶层 `(invoke ...)` 也是脚本动作：它会改变模块状态（data.wast:542 用
            // memory.init 写内存后再断言 load）。结构上先认下来，由执行器决定
            // "真去执行"还是"因为含未实现指令而把该模块标成不可验证"。
            if (form.is_list("invoke")) c.action = detail::parse_action(form);
        }
        if (form.begin < form.end && form.end <= text.size()) {
            c.raw = std::string{text.substr(form.begin, form.end - form.begin)};
        }
        f.cases.push_back(std::move(c));
    }
    return f;
}

}  // namespace cupel::wast