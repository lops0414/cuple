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

/// 粗判 `name := ...` / `name: T = ...`（这类行按语句执行，不做表达式回显）。
[[nodiscard]] auto repl_looks_like_binding(std::string_view line) -> bool;

/// 去掉行尾空白与一个 `;`（回显要把表达式塞进 `std::println("{}", <expr>)`）。
[[nodiscard]] auto repl_strip_statement_end(std::string_view s) -> std::string_view;

/// 交互输入允许省略 `;`：补上再进回放（块语句以 `}` 结尾则不补）。
[[nodiscard]] auto repl_terminate_statement(std::string_view s) -> std::string;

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

auto repl_source_header(const std::vector<std::string>& transcript) -> std::string {
    std::string src{"import std;" + std::string(1, static_cast<char>(10)) +
                    "main: () -> int = {" + static_cast<char>(10)};
    for (const auto& stmt : transcript) {
        src.append(kReplIndent, ' ');
        for (const char ch : stmt) {
            src += ch;
            if (ch == static_cast<char>(10)) src.append(kReplIndent, ' ');  // 多行续行缩进
        }
        src += static_cast<char>(10);
    }
    return src;
}

auto repl_source(const std::vector<std::string>& transcript) -> std::string {
    return repl_source_header(transcript) + "    return 0;" +
           std::string(1, static_cast<char>(10)) + "}" + static_cast<char>(10);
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
