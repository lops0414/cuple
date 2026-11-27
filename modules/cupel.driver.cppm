// cupel.driver —— 编译驱动：把前端/中端/后端各域串成一条流水线，供 CLI 与测试复用。
// 依赖方向：位于 cupel.lower / cupel.interp 之上，不被任何领域模块 import（只有 tools/ 用它）。
// 设计依据：draft §1.3 三条执行通路、§10 错误模型（诊断收集而非抛异常）、§12 流水线。
export module cupel.driver;

import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.lower;
import cupel.wasm;
import cupel.abi;
import cupel.interp;

export namespace cupel::driver {

/// 编译选项：一处控制整条流水线的可调参数。
struct CompileOptions {
    std::uint32_t max_depth{65536};        // 语法嵌套上限（§2.4 协程帧预算）
    lower::LowerOptions lower{};           // 内存页数、是否写 gcmap 自定义节
    bool self_check{true};                 // 产物自校验：decode + validate（CI 不变式）
    /// F5「默认快速路径」的差分骨架：目前与默认路径**行为相同**（同一 AST 慢速路径），
    /// 保留这个开关是为了让 fast/full 差分测试（check_fast_full_diff）先建立起来，
    /// 等单遍直发落地后自动变成真正的双路径比对。
    bool fast{false};
    /// 宿主注册表（§9）：`import cpp.mod;` 之后的符号靠它解析与发 import。
    const cupel::abi::HostSchema* host{nullptr};
    /// 可选：各阶段耗时（纳秒），供 --stats / 编译时间预算（§26）观测。
    struct StageNanos {
        std::uint64_t lex{};        // 单独的词法（parse 里已含；便于定位）
        std::uint64_t parse{};      // 词法+语法
        std::uint64_t sema{};
        std::uint64_t lower{};
        std::uint64_t self_check{};
    };
    StageNanos* stages{nullptr};
};

/// 编译结果。诊断非空即失败；wasm 为空。
/// §22.4 `--dump-object-kinds` 的一行：类型名 + 类别 + 载荷字节数。
struct ObjectKindRow {
    std::string name{};
    std::string kind{};   ///< value / resource / graph
    std::uint32_t size{};
};

struct CompileResult {
    std::shared_ptr<cupel::SourceFile> source{};
    std::shared_ptr<syntax::Ast> ast{};
    std::vector<Diagnostic> diagnostics{};
    std::vector<std::byte> wasm{};
    bool has_main{false};
    std::size_t opt_folds{0};
    /// §22.4：每个用户类型的分类结果（`--dump-object-kinds` 的验收语料）。
    std::vector<ObjectKindRow> object_kinds{};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 读入整个文件（二进制安全；返回 nullopt 表示打开失败）。
[[nodiscard]] auto read_file(const std::string& path) -> std::optional<std::string>;

/// 从内存文本走完整流水线：词法/语法 → 语义 → 降级 → 自校验。
[[nodiscard]] auto compile_text(std::string text, std::string name, CompileOptions opt = {})
    -> CompileResult;

// —— REPL 会话源码合成（§24.3）——
// 这些是**纯文本**逻辑：给定"已提交的语句列表"，拼出可直接编译/运行的会话源码。
// 放在 driver 而不是 tools 里，是为了让它们能被单元测试覆盖（IO 循环留在 tools）。

/// 语句在 main 块里的缩进（诊断列号要按它折回）。
inline constexpr std::uint32_t kReplIndent = 4;

/// 会话源码前缀：imports + main 开头 + 已提交语句（不含收尾的 return/}）。
[[nodiscard]] auto repl_source_header(const std::vector<std::string>& transcript) -> std::string;

/// 完整会话源码：`:list` 打印它、`:save` 写入它、回放也用它；可直接 `cupel <file.cc2>` 跑。
[[nodiscard]] auto repl_source(const std::vector<std::string>& transcript) -> std::string;

/// 在会话头部之后追加一条（可能多行的）语句并收尾，供每次回放使用。
[[nodiscard]] auto repl_program(const std::vector<std::string>& transcript, std::string_view stmt)
    -> std::string;

/// 新语句在 `repl_program()` 产物里的 1-based 行号（诊断折行用）。
[[nodiscard]] auto repl_statement_line(const std::vector<std::string>& transcript)
    -> std::uint32_t;

/// 粗判 `name := ...` / `name: T = ...`（这类行按语句执行，不做表达式回显）。
[[nodiscard]] auto repl_looks_like_binding(std::string_view line) -> bool;

/// 去掉行尾空白与一个 `;`（回显要把表达式塞进 `std::println("{}", <expr>)`）。
[[nodiscard]] auto repl_strip_statement_end(std::string_view s) -> std::string_view;

/// 交互输入允许省略 `;`：补上再进回放（块语句以 `}` 结尾则不补）。
[[nodiscard]] auto repl_terminate_statement(std::string_view s) -> std::string;

// —— REPL 多行续行（§24.4）——
// 判定只看**文本**：括号/花括号未闭合，或行尾是 `{` / `(` / `,` / `->`。
// 空行由调用方当作"结束续行"（再走 `repl_terminate_statement`），不在这里表达。
[[nodiscard]] auto repl_needs_continuation(std::string_view pending) -> bool;

// —— REPL `:` 命令（§24.6）——
// 命令解析是纯文本逻辑；执行（打印/编译/清状态）留在 tools。
enum class ReplCommandKind : std::uint8_t {
    none,     ///< 不是 `:` 命令（普通代码输入）
    quit,     ///< `:quit` / `:q`
    help,     ///< `:help`
    list,     ///< `:list`
    save,     ///< `:save <path>`
    reset,    ///< `:reset`
    history,  ///< `:history`
    type,     ///< `:type <expr>`
    wat,      ///< `:wat`
    unknown,  ///< 未知命令（arg 保留原样，供报错）
};

struct ReplCommand {
    ReplCommandKind kind{ReplCommandKind::none};
    std::string arg{};  ///< save: 路径；type: 表达式；unknown: 原样命令文本
};

/// 解析一行 REPL 输入。没有 `:` 前缀返回 kind = none。
[[nodiscard]] auto repl_parse_command(std::string_view line) -> ReplCommand;

/// `:history` 的文本：每条输入一个序号，多行输入后续行缩进对齐；空历史给一行提示。
[[nodiscard]] auto repl_format_history(const std::vector<std::string>& history) -> std::string;

// —— REPL `:type`（§24.5）——
/// 只走前端（词法/语法/语义）求表达式的静态类型：**不执行**、也不降级。
/// 类型取自编译器给探针声明填的 TypeId，名字由 `sema::type_name` 统一格式化。
struct ReplTypeQuery {
    bool determined{false};
    std::string type{};
    std::vector<Diagnostic> diagnostics{};
};

[[nodiscard]] auto repl_type_of_expression(std::string_view expression,
                                           const std::vector<std::string>& transcript,
                                           std::uint32_t max_depth = 65536) -> ReplTypeQuery;

/// `:wat` 的文本：最近一次成功编译的产物（字节数 + wat 反汇编）。
[[nodiscard]] auto repl_wat_digest(const std::vector<std::byte>& wasm) -> std::string;

/// 把回放程序里的诊断位置折回用户输入的文本：行号折到 1..input_lines，
/// 列号减掉 `kReplIndent`（`repl_program` 给每条语句加的缩进）。
[[nodiscard]] auto repl_remap_diagnostics(std::vector<Diagnostic> diags, std::uint32_t stmt_line,
                                          std::uint32_t input_lines) -> std::vector<Diagnostic>;

/// 从文件走完整流水线（读失败时在 diagnostics 里给出一条 rt 级诊断）。
[[nodiscard]] auto compile_file(const std::string& path, CompileOptions opt = {})
    -> CompileResult;

/// 把诊断按 "path:line:col: E_XXX_0000 message" + 源码行 + 脱字符打印到 stderr
/// （§24.2：stdout 留给脚本输出，诊断不能混进管道）。
void print_diagnostics(const std::vector<Diagnostic>& diags, const SourceFile& src);

/// 诊断行文本截断宽度（超长行不刷屏）。
inline constexpr std::size_t kMaxDiagLineWidth = 160;

}  // namespace cupel::driver

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace cupel::driver {

auto read_file(const std::string& path) -> std::optional<std::string> {
    std::ifstream in{path, std::ios::binary};
    if (!in) return std::nullopt;
    std::string text{};
    in.seekg(0, std::ios::end);
    const auto n = in.tellg();
    if (n > 0) text.resize(static_cast<std::size_t>(n));
    in.seekg(0, std::ios::beg);
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!in && !in.eof()) return std::nullopt;
    return text;
}

namespace {

/// 按 `kReplIndent` 缩进追加一段（可能多行的）文本；内部换行后同样缩进。
void repl_append_indented(std::string& out, std::string_view text) {
    out.append(kReplIndent, ' ');
    for (const char ch : text) {
        out += ch;
        if (ch == '\n') out.append(kReplIndent, ' ');
    }
}

/// 深度优先找第一条指定名字的局部声明（`:type` 探针用）。
[[nodiscard]] auto repl_find_decl(const syntax::Ast& ast, std::string_view name)
    -> syntax::NodeId {
    std::vector<syntax::NodeId> stack{};
    stack.push_back(ast.root());
    while (!stack.empty()) {
        const auto id = stack.back();
        stack.pop_back();
        const auto& n = ast.node(id);
        if (n.kind == syntax::NodeKind::decl && ast.name_text(n.a) == name) return id;
        for (auto c = n.first_child; c != syntax::kNoNode; c = ast.node(c).next_sibling) {
            stack.push_back(c);
        }
    }
    return syntax::kNoNode;
}

}  // namespace

auto repl_source_header(const std::vector<std::string>& transcript) -> std::string {
    std::string src{"import std;" + std::string(1, static_cast<char>(10)) +
                    "main: () -> int = {" + static_cast<char>(10)};
    for (const auto& stmt : transcript) {
        repl_append_indented(src, stmt);
        src += static_cast<char>(10);
    }
    return src;
}

auto repl_source(const std::vector<std::string>& transcript) -> std::string {
    return repl_program(transcript, {});
}

auto repl_program(const std::vector<std::string>& transcript, std::string_view stmt)
    -> std::string {
    std::string src = repl_source_header(transcript);
    if (!stmt.empty()) {
        repl_append_indented(src, stmt);
        src += static_cast<char>(10);
    }
    src += "    return 0;";
    src += static_cast<char>(10);
    src += "}";
    src += static_cast<char>(10);
    return src;
}

auto repl_statement_line(const std::vector<std::string>& transcript) -> std::uint32_t {
    const auto header = repl_source_header(transcript);
    return static_cast<std::uint32_t>(1 + std::count(header.begin(), header.end(), '\n'));
}

auto repl_looks_like_binding(std::string_view line) -> bool {
    const auto is_ident_start = [](char c) {
        return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
    };
    const auto is_ident_char = [&](char c) {
        return is_ident_start(c) || (c >= '0' && c <= '9');
    };
    std::size_t i = 0;
    while (i < line.size() && (line[i] == ' ' || line[i] == '	')) ++i;
    if (i >= line.size() || !is_ident_start(line[i])) return false;
    while (i < line.size() && is_ident_char(line[i])) ++i;
    while (i < line.size() && (line[i] == ' ' || line[i] == '	')) ++i;
    if (i >= line.size() || line[i] != ':') return false;
    return !(i + 1 < line.size() && line[i + 1] == ':');
}

auto repl_strip_statement_end(std::string_view s) -> std::string_view {
    const auto trim_end = [](std::string_view v) {
        while (!v.empty() && (v.back() == ' ' || v.back() == '	')) v.remove_suffix(1);
        return v;
    };
    s = trim_end(s);
    if (!s.empty() && s.back() == ';') s.remove_suffix(1);
    return trim_end(s);
}

auto repl_terminate_statement(std::string_view s) -> std::string {
    while (!s.empty() && (s.back() == ' ' || s.back() == '	')) s.remove_suffix(1);
    if (s.empty() || s.back() == ';' || s.back() == '}') return std::string{s};
    return std::string{s} + ';';
}

auto repl_needs_continuation(std::string_view pending) -> bool {
    constexpr auto npos = std::string_view::npos;
    const auto is_space = [](char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    };

    std::vector<char> brackets{};
    std::size_t last_sig = npos;
    std::size_t i = 0;
    while (i < pending.size()) {
        const char c = pending[i];

        // 行注释：不参与括号配对，也不算"行尾有效字符"。
        if (c == '/' && i + 1 < pending.size() && pending[i + 1] == '/') {
            i += 2;
            while (i < pending.size() && pending[i] != '\n') ++i;
            continue;
        }
        // 块注释：未闭合就当输入还没写完（否则一定编译不过）。
        if (c == '/' && i + 1 < pending.size() && pending[i + 1] == '*') {
            const auto close = pending.find("*/", i + 2);
            if (close == npos) return true;
            i = close + 2;
            continue;
        }
        // C++ 风格 raw string：R"delim( ... )delim"。
        if (c == 'R' && i + 1 < pending.size() && pending[i + 1] == '"') {
            const auto paren = pending.find('(', i + 2);
            if (paren == npos) return true;
            const std::string closing =
                ")" + std::string{pending.substr(i + 2, paren - (i + 2))} + "\"";
            const auto close = pending.find(closing, paren + 1);
            if (close == npos) return true;
            last_sig = close + closing.size() - 1;
            i = close + closing.size();
            continue;
        }
        // 普通字符串：内部括号不配对；转义引号跳过。字符串不能裸换行。
        if (c == '"') {
            ++i;
            bool closed = false;
            while (i < pending.size()) {
                if (pending[i] == '\\' && i + 1 < pending.size()) {
                    i += 2;
                    continue;
                }
                if (pending[i] == '"') {
                    closed = true;
                    ++i;
                    break;
                }
                if (pending[i] == '\n') break;
                ++i;
            }
            if (closed) last_sig = i - 1;
            continue;
        }
        if (c == '(' || c == '{' || c == '[') {
            brackets.push_back(c);
            last_sig = i++;
            continue;
        }
        if (c == ')' || c == '}' || c == ']') {
            const char want = c == ')' ? '(' : (c == '}' ? '{' : '[');
            if (!brackets.empty() && brackets.back() == want) brackets.pop_back();
            last_sig = i++;
            continue;
        }
        if (!is_space(c)) last_sig = i;
        ++i;
    }

    if (!brackets.empty()) return true;
    if (last_sig == npos) return false;
    const char last = pending[last_sig];
    if (last == ',' || last == '{' || last == '(') return true;
    return last == '>' && last_sig >= 1 && pending[last_sig - 1] == '-';
}

auto repl_parse_command(std::string_view line) -> ReplCommand {
    ReplCommand cmd{};
    std::size_t begin = 0;
    while (begin < line.size() && (line[begin] == ' ' || line[begin] == '\t')) ++begin;
    if (begin >= line.size() || line[begin] != ':') return cmd;  // kind = none

    const auto rest = line.substr(begin);
    const auto name_end = rest.find_first_of(" \t");
    const auto name = rest.substr(0, name_end);
    std::string_view arg{};
    if (name_end != std::string_view::npos) {
        const auto arg_begin = rest.find_first_not_of(" \t", name_end);
        if (arg_begin != std::string_view::npos) {
            const auto arg_end = rest.find_last_not_of(" \t");
            arg = rest.substr(arg_begin, arg_end - arg_begin + 1);
        }
    }

    if (name == ":quit" || name == ":q") cmd.kind = ReplCommandKind::quit;
    else if (name == ":help") cmd.kind = ReplCommandKind::help;
    else if (name == ":list") cmd.kind = ReplCommandKind::list;
    else if (name == ":save") cmd.kind = ReplCommandKind::save;
    else if (name == ":reset") cmd.kind = ReplCommandKind::reset;
    else if (name == ":history") cmd.kind = ReplCommandKind::history;
    else if (name == ":type") cmd.kind = ReplCommandKind::type;
    else if (name == ":wat") cmd.kind = ReplCommandKind::wat;
    else {
        cmd.kind = ReplCommandKind::unknown;
        const auto end = rest.find_last_not_of(" \t");
        cmd.arg = std::string{rest.substr(0, end + 1)};
        return cmd;
    }
    cmd.arg = std::string{arg};
    return cmd;
}

auto repl_format_history(const std::vector<std::string>& history) -> std::string {
    if (history.empty()) return "(本会话还没有输入)\n";
    constexpr std::size_t kNumberWidth = 4;
    constexpr std::size_t kGap = 2;
    const std::string continuation_indent(kNumberWidth + kGap, ' ');
    std::string out{};
    for (std::size_t i = 0; i < history.size(); ++i) {
        const auto number = std::to_string(i + 1);
        if (number.size() < kNumberWidth) out.append(kNumberWidth - number.size(), ' ');
        out += number;
        out.append(kGap, ' ');
        for (const char ch : history[i]) {
            out += ch;
            if (ch == '\n') out += continuation_indent;  // 多行输入与文本列对齐
        }
        out += '\n';
    }
    return out;
}

auto repl_type_of_expression(std::string_view expression,
                             const std::vector<std::string>& transcript,
                             std::uint32_t max_depth) -> ReplTypeQuery {
    ReplTypeQuery query{};
    constexpr std::string_view kProbe = "__cupel_repl_type_probe";

    // 探针写成"给一个内部变量推导类型"：sema 会把推导结果写回 decl 节点的 type。
    // 表达式独立成行，行尾的 `// 注释` 不会吃掉收尾括号。
    std::string src = repl_source_header(transcript);
    src += "    ";
    src += kProbe;
    src += " := (\n";
    src += expression;
    src += "\n    );\n    return 0;\n}\n";

    auto source = std::make_shared<SourceFile>(std::move(src), "<repl:type>");
    syntax::ParseOptions popt{};
    popt.max_depth = max_depth;
    auto tokens = syntax::tokenize(source);
    auto parsed = syntax::parse_tokens(std::move(tokens), popt);
    if (!parsed.ast) {
        query.diagnostics = std::move(parsed.diagnostics);
        if (query.diagnostics.empty()) {
            query.diagnostics.push_back(Diagnostic{ErrCode::syn_unexpected_eof, SourcePos{},
                                                   Span{0, 0}, "解析器未产出 AST"});
        }
        return query;
    }
    query.diagnostics = std::move(parsed.diagnostics);
    if (!query.diagnostics.empty()) return query;

    auto analyzed = sema::analyze(*parsed.ast, source.get(), nullptr);
    query.diagnostics = std::move(analyzed.diagnostics);
    if (!query.diagnostics.empty()) {
        // 探针声明自己的"缺少类型"诊断是包装产物，不是用户表达式的错；其余诊断照报。
        // 但**只要 sema 报过错就不再读探针类型**：decl 分析失败后会回填 int32 兜底，
        // 读它等于编造类型。
        const auto probe_line = repl_statement_line(transcript);
        std::erase_if(query.diagnostics, [&](const Diagnostic& d) {
            return d.pos.line == probe_line && d.message.find(kProbe) != std::string::npos;
        });
        return query;
    }

    const auto decl = repl_find_decl(*parsed.ast, kProbe);
    if (decl == syntax::kNoNode) return query;
    const auto type_id = parsed.ast->node(decl).type;
    if (type_id == syntax::kInvalidType) return query;
    query.type = sema::type_name(*parsed.ast, type_id);
    query.determined = !query.type.empty() && query.type != "<invalid>";
    return query;
}

auto repl_wat_digest(const std::vector<std::byte>& wasm) -> std::string {
    std::string out = std::format("; 最近一次成功编译：{} 字节 wasm\n", wasm.size());
    auto decoded = wasm::decode(wasm);
    if (!decoded) {
        out += std::format("; 反汇编失败：{}\n", decoded.error().message);
        return out;
    }
    out += wasm::disassemble(*decoded);
    if (out.empty() || out.back() != '\n') out += '\n';
    return out;
}

auto repl_remap_diagnostics(std::vector<Diagnostic> diags, std::uint32_t stmt_line,
                            std::uint32_t input_lines) -> std::vector<Diagnostic> {
    if (input_lines == 0) input_lines = 1;
    for (auto& d : diags) {
        if (d.pos.line < stmt_line) continue;
        const auto offset = d.pos.line - stmt_line;
        if (offset >= input_lines) continue;
        d.pos.line = offset + 1;
        d.pos.col = d.pos.col > kReplIndent ? d.pos.col - kReplIndent : 1;
    }
    return diags;
}

auto compile_text(std::string text, std::string name, CompileOptions opt) -> CompileResult {
    // F5 的第一步（诚实的边界）：`fast` 目前**只跳过产物自校验**（decode + validate），
    // 不改变产物字节；真正的「单遍直发、不物化 AST」是独立里程碑。
    // 跳过校验换来的是约 12% 的编译时间，代价是「产物编码错误不再被当场发现」。
    if (opt.fast) opt.self_check = false;
    CompileResult r{};
    r.source = std::make_shared<SourceFile>(std::move(text), std::move(name));
    const auto clock = [] { return std::chrono::steady_clock::now(); };
    const auto elapsed_ns = [](auto a, auto b) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
    };

    const auto t_parse = clock();
    syntax::ParseOptions popt{};
    popt.max_depth = opt.max_depth;
    auto ts = syntax::tokenize(r.source);
    if (opt.stages != nullptr) opt.stages->lex = elapsed_ns(t_parse, clock());
    auto parsed = syntax::parse_tokens(std::move(ts), popt);
    if (opt.stages != nullptr) opt.stages->parse = elapsed_ns(t_parse, clock());
    r.ast = std::move(parsed.ast);
    r.diagnostics = std::move(parsed.diagnostics);
    if (!r.diagnostics.empty() || !r.ast) {
        if (r.diagnostics.empty()) {
            r.diagnostics.push_back(Diagnostic{ErrCode::syn_unexpected_eof, SourcePos{}, Span{0, 0},
                                               "解析器未产出 AST"});
        }
        return r;
    }

    const auto t_sema = clock();
    auto sema = sema::analyze(*r.ast, r.source.get(), opt.host);
    if (opt.stages != nullptr) opt.stages->sema = elapsed_ns(t_sema, clock());
    // 宿主导入要在降级期发 import，同样得让 lower 看见注册表
    opt.lower.host = opt.host;
    r.has_main = sema.has_main;
    for (const auto& t : sema.types) {
        r.object_kinds.push_back(ObjectKindRow{
            std::string{r.ast->name_text(t.name)},
            t.is_graph ? "graph" : (t.is_resource ? "resource" : "value"),
            t.size});
    }
    for (const auto& d : sema.diagnostics) r.diagnostics.push_back(d);
    if (!r.diagnostics.empty()) return r;

    const auto t_lower = clock();
    auto lowered = lower::lower(*r.ast, sema, opt.lower, r.source.get());
    if (opt.stages != nullptr) opt.stages->lower = elapsed_ns(t_lower, clock());
    for (const auto& d : lowered.diagnostics) r.diagnostics.push_back(d);
    if (!r.diagnostics.empty()) return r;
    r.wasm = std::move(lowered.wasm);
    r.opt_folds = lowered.opt_folds;

    // 自校验：流水线自身产出的模块必须是合法 wasm（§18.5 CI 不变式）。
    const auto t_check = clock();
    if (opt.self_check) {
        auto decoded = wasm::decode(r.wasm);
        if (!decoded) {
            r.diagnostics.push_back(Diagnostic{ErrCode::wasm_bad_section, SourcePos{}, Span{0, 0},
                                               std::format("内部错误：lowering 产物无法解码：{}",
                                                           decoded.error().message)});
            return r;
        }
        if (auto st = wasm::validate(*decoded)) {
            // 调试用：CUPEL_DUMP_ON_ERROR=1 时把（非法）产物打出来，否则校验错误
            // 只剩一句"pc=N 栈不符"，定位得靠猜。
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 仅是调试开关；/WX 下必须显式豁免
#endif
            const bool dump_on_error = std::getenv("CUPEL_DUMP_ON_ERROR") != nullptr;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
            if (dump_on_error) {
                std::println(std::cerr, "{}", wasm::disassemble(*decoded));
            }
            r.diagnostics.push_back(Diagnostic{
                ErrCode::wasm_validate_failed, SourcePos{}, Span{0, 0},
                std::format("内部错误：lowering 产物未通过类型栈校验：{}", st->message)});
            // 自检失败时可选地把产物打到 stderr：没有反汇编就只能靠猜（2016 行级别）。
            if (std::getenv("CUPEL_DUMP_ON_FAIL") != nullptr) {
                std::println(std::cerr, "{}", wasm::disassemble(*decoded));
            }
            return r;
        }
    }
    if (opt.stages != nullptr) opt.stages->self_check = elapsed_ns(t_check, clock());
    return r;
}

auto compile_file(const std::string& path, CompileOptions opt) -> CompileResult {
    auto text = read_file(path);
    if (!text) {
        CompileResult r{};
        r.source = std::make_shared<SourceFile>(std::string{}, path);
        r.diagnostics.push_back(Diagnostic{ErrCode::rt_trap, SourcePos{}, Span{0, 0},
                                           std::format("无法读取输入文件 '{}'", path)});
        return r;
    }
    return compile_text(std::move(*text), path, opt);
}

void print_diagnostics(const std::vector<Diagnostic>& diags, const SourceFile& src) {
    for (const auto& d : diags) {
        std::println(std::cerr, "{}:{}:{}: {} {}", src.path(), d.pos.line, d.pos.col,
                     to_code_string(d.code), d.message);
        auto line = std::string{src.line_text(d.pos.line)};
        if (line.empty()) continue;
        const bool trunc = line.size() > kMaxDiagLineWidth;
        if (trunc) line.resize(kMaxDiagLineWidth);
        std::println(std::cerr, "  {}{}", line, trunc ? " ..." : "");
        const auto col = d.pos.col > 0 ? d.pos.col - 1 : 0;
        if (col <= line.size()) {
            std::string caret(col, ' ');
            caret += '^';
            std::println(std::cerr, "  {}", caret);
        }
    }
}

}  // namespace cupel::driver
