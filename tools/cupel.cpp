// cupel —— 运行器（§1.3 解释通路）：编译 + 立即加载进内置 VM 执行。
// 用法：cupel <src.cpp2> [--check] [--stats] [--max-steps=N] [--dump-wasm]
//
// 输出流约定（§24.2）：stdout 只放**脚本自己的输出**；工具的一切输出
// （诊断、反汇编、统计、错误提示）走 stderr。这样 `cupel x.cc2 > out.txt`
// 拿到的永远是干净的程序输出，管道用法不需要任何过滤。
// REPL 的例外：提示符与 `:list` 是给用户看的交互界面，走 stdout；诊断仍走 stderr。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.wasm;
import cupel.interp;

// —— 交互终端的按键模式：最小 Win32 声明（照 tools/cupel-bench.cpp 的先例）——
// 行编辑的前提是关掉终端行缓冲：默认的 `std::getline` 要等到回车才返回，退格/方向键也拿不到。
// 仓库硬约束禁止 C 头（含 <windows.h>），所以只声明用到的四个入口；管道 stdin 下
// `GetConsoleMode` 失败 → 保持原来的 `std::getline` 路径，CI 用例完全不受影响。
// 也不能用 `std::cin.get()`：`check_hygiene.py` 把它当"挂死 CI 的收尾读"禁掉了，
// 所以交互路径统一走 `ReadConsoleA`（一次一个字节，语义明确）。
#if defined(_WIN32)
extern "C" {
__declspec(dllimport) void* __stdcall GetStdHandle(unsigned long n_std_handle);
__declspec(dllimport) int __stdcall GetConsoleMode(void* console_handle, unsigned long* mode);
__declspec(dllimport) int __stdcall SetConsoleMode(void* console_handle, unsigned long mode);
__declspec(dllimport) int __stdcall ReadConsoleA(void* console_input, void* buffer,
                                                 unsigned long number_of_chars,
                                                 unsigned long* chars_read, void* input_control);
}
#endif

namespace {

#if defined(_WIN32)
// console 模式位（wincon.h 的常量；不 include 头，按 ABI 常量写死）：
//   0xFFFFFFF6 = STD_INPUT_HANDLE (-10)，0xFFFFFFF5 = STD_OUTPUT_HANDLE (-11)。
inline constexpr unsigned long kStdInputHandle = 0xFFFFFFF6UL;
inline constexpr unsigned long kStdOutputHandle = 0xFFFFFFF5UL;
inline constexpr unsigned long kEnableProcessedInput = 0x0001UL;
inline constexpr unsigned long kEnableLineInput = 0x0002UL;
inline constexpr unsigned long kEnableEchoInput = 0x0004UL;
inline constexpr unsigned long kEnableQuickEditMode = 0x0040UL;
inline constexpr unsigned long kEnableExtendedFlags = 0x0080UL;
inline constexpr unsigned long kEnableVirtualTerminalProcessing = 0x0004UL;
#endif

/// 交互终端的按键模式守卫。
/// - `detect()`：探测 stdin 与 stdout 是否都是控制台并记下原模式（任一是管道 → false，
///   REPL 走 getline）；
/// - `resume()`：进入按键模式——关行缓冲/回显/Ctrl-C 系统处理，并打开 stdout 的 ANSI 处理；
/// - `suspend()`：恢复原模式。**每条输入读完就 suspend**，于是编译/执行期间 Ctrl-C
///   仍是系统的中止语义（能打断跑飞的脚本），终端也不会在异常退出后停留在 raw 模式。
/// 关 ENABLE_PROCESSED_INPUT 后 Ctrl-C 是一个 0x03 字节，"清行 / 二次退出"完全由
/// `repl_apply_key` 的纯逻辑决定，不需要任何信号处理设施。
class ReplConsoleMode {
public:
    ReplConsoleMode() = default;
    ReplConsoleMode(const ReplConsoleMode&) = delete;
    auto operator=(const ReplConsoleMode&) -> ReplConsoleMode& = delete;
    ~ReplConsoleMode() { suspend(); }

    [[nodiscard]] auto detect() -> bool {
#if defined(_WIN32)
        input_ = GetStdHandle(kStdInputHandle);
        if (input_ == nullptr || GetConsoleMode(input_, &input_mode_) == 0) return false;
        // stdout 不是控制台（重定向到文件/管道）时不进入按键模式：关掉回显后
        // 用户将看不到自己敲的字，逐行读取（由系统回显）才是可用的降级。
        output_ = GetStdHandle(kStdOutputHandle);
        if (output_ == nullptr || GetConsoleMode(output_, &output_mode_) == 0) return false;
        console_ = true;
        raw_mode_ = (input_mode_ & ~(kEnableLineInput | kEnableEchoInput |
                                     kEnableProcessedInput | kEnableQuickEditMode)) |
                    kEnableExtendedFlags;
        return true;
#else
        // POSIX 的行编辑要 termios（C 头，被门禁禁止）→ 明确不做，退回逐行读取。
        return false;
#endif
    }

    /// 进入按键模式（可重复调用）；false = 切换失败，调用方应退回逐行读取。
    [[nodiscard]] auto resume() -> bool {
#if defined(_WIN32)
        if (!console_) return false;
        if (!input_raw_) {
            if (SetConsoleMode(input_, raw_mode_) == 0) return false;
            input_raw_ = true;
        }
        if (!output_vt_) {
            if (SetConsoleMode(output_, output_mode_ | kEnableVirtualTerminalProcessing) != 0) {
                output_vt_ = true;
            }
        }
        return true;
#else
        return false;
#endif
    }

    /// 恢复原模式（幂等）。
    void suspend() noexcept {
#if defined(_WIN32)
        if (input_raw_) {
            SetConsoleMode(input_, input_mode_);
            input_raw_ = false;
        }
        if (output_vt_) {
            SetConsoleMode(output_, output_mode_);
            output_vt_ = false;
        }
#endif
    }

    [[nodiscard]] auto console() const noexcept -> bool { return console_; }
    [[nodiscard]] auto vt() const noexcept -> bool { return output_vt_; }

    /// 从控制台读一个字节；EOF/读失败返回 false。
    [[nodiscard]] auto read_byte(std::uint8_t& out) -> bool {
#if defined(_WIN32)
        char ch = 0;
        unsigned long read = 0;
        if (ReadConsoleA(input_, &ch, 1, &read, nullptr) == 0 || read == 0) return false;
        out = static_cast<std::uint8_t>(static_cast<unsigned char>(ch));
        return true;
#else
        (void)out;
        return false;
#endif
    }

private:
    void* input_{nullptr};
    void* output_{nullptr};
    unsigned long input_mode_{0};
    unsigned long output_mode_{0};
    unsigned long raw_mode_{0};
    bool console_{false};
    bool input_raw_{false};
    bool output_vt_{false};
};

enum class PromptMode : std::uint8_t { automatic, force_on, force_off };

/// 提示符策略：默认按"stdin 是不是控制台"自动判断；`CUPEL_REPL_PROMPT=1/0` 强制开/关。
/// 管道 stdin 判定为非交互 → 不打印提示符，`cli_exit_codes.cmake` 的输出比对不受影响。
[[nodiscard]] auto repl_prompt_mode() -> PromptMode {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读；/WX 预设下需要显式豁免（同仓其它工具的写法）
#endif
    const char* env = std::getenv("CUPEL_REPL_PROMPT");
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    if (env == nullptr) return PromptMode::automatic;
    if (env[0] == '0') return PromptMode::force_off;
    if (env[0] != '\0') return PromptMode::force_on;
    return PromptMode::automatic;
}

enum class ReplReadStatus : std::uint8_t {
    line,       ///< 拿到一行（已去掉回车）
    eof,        ///< Ctrl-D / 二次 Ctrl-C / 控制台 EOF → 结束会话
    cancelled,  ///< Ctrl-C 放弃了这段输入（可能含续行）→ 清 pending 后重新提示
};

/// 交互式读一行：按键驱动（行编辑 + Tab 补全 + Ctrl-C），只在按键模式可用时调用。
[[nodiscard]] auto repl_read_line_interactive(ReplConsoleMode& console, std::string_view prompt,
                                              const std::vector<std::string>& transcript,
                                              bool has_pending, std::string& out)
    -> ReplReadStatus {
    cupel::driver::ReplEditorState editor{};
    const bool vt = console.vt();
    const auto render = [&] {
        std::cout << cupel::driver::repl_render_line(editor, prompt, vt);
        std::cout.flush();
    };
    render();
    while (true) {
        std::uint8_t first = 0;
        if (!console.read_byte(first)) return ReplReadStatus::eof;
        std::array<std::uint8_t, 2> bytes{first, 0};
        std::size_t count = 1;
        if (cupel::driver::repl_key_bytes_needed(first) == 2) {
            std::uint8_t second = 0;
            if (!console.read_byte(second)) return ReplReadStatus::eof;
            bytes[1] = second;
            count = 2;
        }
        const auto key = cupel::driver::repl_decode_key(
            std::span<const std::uint8_t>{bytes.data(), count});
        cupel::driver::ReplEditorContext ctx{};
        ctx.transcript = &transcript;
        ctx.keywords = cupel::driver::repl_completion_keywords();
        ctx.has_pending_input = has_pending;
        const auto result = cupel::driver::repl_apply_key(editor, key, ctx);
        using Action = cupel::driver::ReplEditAction;
        switch (result.action) {
            case Action::none:
                break;
            case Action::redraw:
                render();
                break;
            case Action::clear_screen:
                std::cout << cupel::driver::repl_clear_screen_sequence(vt);
                render();
                break;
            case Action::complete_single:
                render();
                break;
            case Action::complete_multi:
                std::cout << '\n' << cupel::driver::repl_format_candidates(result.candidates);
                render();
                break;
            case Action::complete_none:
                std::cout << '\a';  // 没有候选：响一声，行不变
                std::cout.flush();
                break;
            case Action::submit:
                out = editor.line;
                std::cout << '\n';
                std::cout.flush();
                return ReplReadStatus::line;
            case Action::interrupt_cleared:
            case Action::interrupt_cancelled:
                std::cout << '\n';
                std::cout.flush();
                return ReplReadStatus::cancelled;
            case Action::interrupt_armed:
                std::cout << "\n再按一次 Ctrl-C 退出（:quit 亦可）\n";
                render();
                break;
            case Action::interrupt_exit:
            case Action::eof:
                std::cout << '\n';
                std::cout.flush();
                return ReplReadStatus::eof;
        }
    }
}

struct Options {
    std::string input{};
    bool stats{false};
    bool gc_stats{false};   ///< §22.1：打印 GC 三本账（graph / storage / runtime + live）
    bool dump_wasm{false};
    bool dump_object_kinds{false};
    bool check_only{false};
    bool opt{false};
    bool opt_stats{false};
    bool no_inline{false};        ///< `--opt` 默认开内联；这个开关关掉它（做 A/B 基准）
    std::uint32_t inline_max{12};  ///< 被内联体指令数上限（`--inline-max=N`）
    bool checked_bounds{false};
    bool repl{false};
    /// §12.1 路径可观测性：`--dump-pipeline` 把实际走的路径与回退原因打到 stderr。
    bool dump_pipeline{false};
    cupel::driver::Pipeline pipeline{cupel::driver::Pipeline::auto_fast};
    cupel::interp::RunOptions run{};
    std::vector<std::string> script_args{};
};

void usage(std::ostream& os) {
    std::println(os, "cupel —— Cupel 运行器 v0.1.0（编译 + 内置 VM 执行）");
    std::println(os, "");
    std::println(os, "用法：cupel <脚本.cc2> [脚本参数...] [选项]   有参数 → 直跑脚本（§24.1）");
    std::println(os, "      cupel                      无参数 → REPL（等价于 --repl）");
    std::println(os, "");
    std::println(os, "选项：");
    std::println(os, "  --check           只做词法/语法/语义/校验，不执行");
    std::println(os, "  --opt             常量折叠 + 函数内联（快速优化路径）");
    std::println(os, "  --no-inline       关闭函数内联（--opt 时默认打开，用来做 A/B 对比）");
    std::println(os, "  --inline-max=N    允许内联的函数体指令数上限（默认 12）");
    std::println(os, "  --checked-bounds  越界插桩：越界抛 std::error，可被 catch(e: std::error) 捕获");
    std::println(os, "  --opt-stats       同 --opt，并把折叠/内联统计打到 stderr");
    std::println(os, "  --stats           打印指令数、调用栈峰值、操作数栈峰值");
    std::println(os, "  --gc-stats        打印 GC 三本账（graph/storage/runtime 与 live）");
    std::println(os, "  --max-steps=N     指令预算（默认 200000000，防死循环）");
    std::println(os, "  --dump-wasm       把编出的模块以 wat 形式打印到 stderr");
    std::println(os, "  --dump-object-kinds 打印每个用户类型的分类（value/resource/graph，§22.4）");
    std::println(os, "  --dump-pipeline   打印本次实际走的编译器路径（pipeline=direct|ast）与回退原因");
    std::println(os, "  --pipeline=direct 强制单遍直发（子集外报错，不回退）");
    std::println(os, "  --pipeline=ast    强制 AST 慢速路径（差分基线）");
    std::println(os, "  --repl            从 stdin 逐行执行（会话式 REPL：顶层绑定跨行存活）");
    std::println(os, "  -h, --help        显示本帮助");
    std::println(os, "  -V, --version     打印版本号");
    std::println(os, "");
    std::println(os, "输出流：stdout 只有脚本输出；诊断/反汇编/统计/提示全走 stderr。");
    std::println(os, "退出码：0 成功 / 1 运行时错误 / 2 用法错误 / 65 编译期诊断");
}

// ——— §24.3 REPL：持久会话的最小实现 ———
//
// 交互式的矛盾：wasm 实例化后不可变，而用户想不断追加定义。初稿 §24.3 的完整形态是
// 「会话模块 + 保留线性内存 + REPL frame」（要求 lowering 把顶层绑定落到内存槽）；这里先
// 交付回放式最小版：
//   * transcript 记住已提交语句，每次输入都把它和新语句一起重新编译成一个 main 跑一遍，
//     于是 `x := 3` 与下一行 `x + 1` 落在同一个块作用域里——"上次定义的变量这次还在"；
//   * 变量值不必从 VM 读出来（那需要 REPL frame），回放会重新算出来；
//   * 只打印相对上次成功回放**新增**的那段 stdout（做前缀截断），同一行不会被重复打印。
// 代价：每行重跑一遍历史。v0.1 的会话规模下这是廉价且正确的取舍（§24.3 第 3 条坑）。

/// 一次回放的完整结果：编译 / 装载 / 运行的失败形态分开记，调用方据此决定是否提交。
struct ReplRun {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::vector<cupel::Diagnostic> diagnostics{};
    std::string runtime_error{};
    /// 编译成功时的产物：`:wat` 打印最近一次成功编译的 WAT。
    std::vector<std::byte> wasm{};
};

[[nodiscard]] auto repl_run_program(const std::string& program,
                                    const cupel::interp::RunOptions& run) -> ReplRun {
    ReplRun r{};
    auto c = cupel::driver::compile_text(program, "<repl>");
    const bool compiled = c.ok();
    r.diagnostics = std::move(c.diagnostics);
    if (!compiled) return r;
    r.compiled = true;
    r.wasm = c.wasm;  // 留一份给 :wat（下面 std::move 之后就拿不到了）
    auto vm = cupel::interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        r.runtime_error = vm.error().message;
        return r;
    }
    auto rc = vm->run("_start", run);
    r.output = std::string{vm->output()};
    if (!rc) {
        r.runtime_error = rc.error().message;
        return r;
    }
    r.ran = true;
    return r;
}

/// 只打印相对上次成功回放新增的输出（回放会重复产生历史输出）。
void repl_emit_delta(const std::string& previous, const std::string& current) {
    const std::string_view cur{current};
    if (cur.size() >= previous.size() && cur.starts_with(previous)) {
        std::cout << cur.substr(previous.size());
    } else {
        // 输出不再是旧输出的前缀（脚本里有非确定性内容时才会发生）：整段打印，宁可多不丢。
        std::cout << cur;
    }
    std::cout.flush();
}

/// 诊断的行列是"回放后整段程序"的；把落在新输入里的位置折回用户刚敲的那几行（§24.8）。
void repl_print_compile_errors(const std::vector<cupel::Diagnostic>& diags, std::string_view input,
                               std::uint32_t stmt_line) {
    const auto input_lines =
        static_cast<std::uint32_t>(1 + std::count(input.begin(), input.end(), '\n'));
    auto shown = cupel::driver::repl_remap_diagnostics(diags, stmt_line, input_lines);
    const cupel::SourceFile src{std::string{input} + "\n", "<repl>"};
    cupel::driver::print_diagnostics(shown, src);
}

/// 求值一段输入（单行或多行）并（成功时）把它提交进会话。失败只报诊断，绝不终止会话。
void repl_eval_line(std::vector<std::string>& transcript, std::string& last_output,
                    std::vector<std::byte>& last_wasm, const std::string& input,
                    const cupel::interp::RunOptions& run) {
    const auto stmt_line = cupel::driver::repl_statement_line(transcript);
    const auto program_of = [&transcript](const std::string& stmt) {
        return cupel::driver::repl_program(transcript, stmt);
    };

    // 1) 先按"表达式回显"试：`x + 1` 在 REPL 里应当打印 4。
    //    把它写成跨行调用，行尾的 `// 注释` 才不会把 `)` 一起吃掉。
    if (!cupel::driver::repl_looks_like_binding(input)) {
        const auto expr = cupel::driver::repl_strip_statement_end(input);
        if (!expr.empty()) {
            const std::string echo = "std::println(\"{}\", " + std::string{expr} + "\n);";
            auto a = repl_run_program(program_of(echo), run);
            if (a.compiled) {
                last_wasm = a.wasm;
                if (a.ran) {
                    repl_emit_delta(last_output, a.output);
                    transcript.push_back(echo);
                    last_output = a.output;
                } else {
                    repl_emit_delta(last_output, a.output);
                    std::println(std::cerr, "cupel: REPL 运行失败：{}", a.runtime_error);
                }
                return;
            }
            // 编译失败：这不是一个有值的表达式（或根本不是表达式），落到下面的语句路径。
        }
    }

    // 2) 按语句执行：声明、赋值、控制流、打印调用等（交互输入可省略结尾的 `;`）。
    const std::string stmt = cupel::driver::repl_terminate_statement(input);
    auto a = repl_run_program(program_of(stmt), run);
    if (!a.compiled) {
        repl_print_compile_errors(a.diagnostics, input, stmt_line);
        return;
    }
    last_wasm = a.wasm;
    if (!a.ran) {
        repl_emit_delta(last_output, a.output);
        std::println(std::cerr, "cupel: REPL 运行失败：{}", a.runtime_error);
        return;
    }
    repl_emit_delta(last_output, a.output);
    transcript.push_back(stmt);
    last_output = a.output;
}

void repl_print_help() {
    std::println(":quit, :q     退出会话（同 Ctrl-D；空行连按两次 Ctrl-C 也退出）");
    std::println(":list         打印当前会话源码（可直接当 .cc2 保存）");
    std::println(":save <path>  把会话源码写成可运行的 .cc2 文件");
    std::println(":type <expr>  打印表达式的静态类型（只编译、不执行）");
    std::println(":wat          打印最近一次成功编译的 WAT 摘要");
    std::println(":history      打印本会话输入历史（带序号）");
    std::println(":reset        清空 transcript、输入历史与最近一次产物");
    std::println(":help         打印本帮助");
    std::println("（交互终端：Tab 补全标识符/关键字/命令；Ctrl-C 取消当前输入；"
                 "左右/Home/End/Ctrl-K/Ctrl-L 见指南 13）");
    std::cout.flush();
}

auto run_repl(const cupel::interp::RunOptions& run) -> int {
    std::vector<std::string> transcript{};
    std::vector<std::string> history{};
    std::string pending{};  ///< 续行累积（非空 = 正在续行）
    std::string last_output{};
    std::vector<std::byte> last_wasm{};
    // 先探测 stdin 是不是控制台；管道/重定向时保持原有的逐行读取（CI 用例依赖这一点）。
    ReplConsoleMode console{};
    bool key_mode = console.detect();
    const auto prompt_mode = repl_prompt_mode();
    const bool interactive = prompt_mode == PromptMode::force_on ||
                             (prompt_mode == PromptMode::automatic && console.console());
    std::string line{};
    while (true) {
        // 续行时提示符变化（§24.4）：一眼看出上一行还没结束。
        const std::string prompt = pending.empty() ? "cupel> " : "... ";
        bool have_line = false;
        if (key_mode && interactive) {
            key_mode = console.resume();  // 上一条读完时 suspend 过，这里重新进入按键模式
            if (key_mode) {
                const auto status = repl_read_line_interactive(console, prompt, transcript,
                                                               !pending.empty(), line);
                // 读完立刻恢复终端：编译/执行期间 Ctrl-C 回到系统的中止语义。
                console.suspend();
                if (status == ReplReadStatus::eof) break;
                if (status == ReplReadStatus::cancelled) {
                    pending.clear();  // Ctrl-C 取消整段输入（含已累积的续行）
                    continue;
                }
                have_line = true;
            }
        }
        if (!have_line) {
            if (interactive) {
                std::print("{}", prompt);
                std::cout.flush();
            }
            if (!std::getline(std::cin, line)) break;
            if (!line.empty() && line.back() == '\r') line.pop_back();  // 防御 CRLF 输入
        }

        if (!pending.empty()) {
            // —— 续行状态 ——
            const auto first = line.find_first_not_of(" \t");
            if (first == std::string::npos) {
                // 空行结束续行：按当前 repl_terminate_statement 规则收尾。
                history.push_back(pending);
                repl_eval_line(transcript, last_output, last_wasm, pending, run);
                pending.clear();
                continue;
            }
            pending += '\n';
            pending += line;
            if (!cupel::driver::repl_needs_continuation(pending)) {
                history.push_back(pending);
                repl_eval_line(transcript, last_output, last_wasm, pending, run);
                pending.clear();
            }
            continue;
        }

        const std::string_view whole{line};
        const auto first = whole.find_first_not_of(" \t");
        if (first == std::string_view::npos) continue;  // 空行/纯空白
        const auto body = whole.substr(first);

        if (body.front() == ':') {  // REPL 命令不占用语言语法（§24.6）
            const auto cmd = cupel::driver::repl_parse_command(body);
            // `:history` 先打印再登记自己：输出是"此前的输入"，:reset 后能看见空历史提示。
            if (cmd.kind != cupel::driver::ReplCommandKind::history) {
                history.push_back(std::string{body});
            }
            switch (cmd.kind) {
                case cupel::driver::ReplCommandKind::none: break;  // 不会发生（上面已判 `:`）
                case cupel::driver::ReplCommandKind::quit: return 0;
                case cupel::driver::ReplCommandKind::help: repl_print_help(); break;
                case cupel::driver::ReplCommandKind::list:
                    std::print("{}", cupel::driver::repl_source(transcript));
                    std::cout.flush();
                    break;
                case cupel::driver::ReplCommandKind::save: {
                    if (cmd.arg.empty()) {
                        std::println(std::cerr, "cupel: 用法：:save <path>");
                        break;
                    }
                    std::ofstream out{cmd.arg, std::ios::binary};
                    out << cupel::driver::repl_source(transcript);
                    out.close();
                    if (!out) {
                        std::println(std::cerr, "cupel: 无法写入 '{}'", cmd.arg);
                        break;
                    }
                    std::println(std::cerr, "cupel: 会话源码已写入 {}（{} 条语句）", cmd.arg,
                                 transcript.size());
                    break;
                }
                case cupel::driver::ReplCommandKind::reset:
                    transcript.clear();
                    history.clear();
                    pending.clear();
                    last_output.clear();
                    last_wasm.clear();
                    std::println(std::cerr, "cupel: 会话已重置（transcript / 历史 / 最近产物）");
                    break;
                case cupel::driver::ReplCommandKind::history:
                    std::print("{}", cupel::driver::repl_format_history(history));
                    std::cout.flush();
                    history.push_back(std::string{body});
                    break;
                case cupel::driver::ReplCommandKind::type: {
                    if (cmd.arg.empty()) {
                        std::println(std::cerr, "cupel: 用法：:type <expr>");
                        break;
                    }
                    const auto query = cupel::driver::repl_type_of_expression(cmd.arg, transcript);
                    if (query.determined) {
                        std::println("{}: {}", cmd.arg, query.type);
                        std::cout.flush();
                    } else if (!query.diagnostics.empty()) {
                        for (const auto& d : query.diagnostics) {
                            std::println(std::cerr,
                                         "cupel: :type 无法在不执行的情况下确定 '{}' 的类型：{} {}",
                                         cmd.arg, cupel::to_code_string(d.code), d.message);
                        }
                    } else {
                        std::println(std::cerr, "cupel: 无法在不执行的情况下确定 '{}' 的类型",
                                     cmd.arg);
                    }
                    break;
                }
                case cupel::driver::ReplCommandKind::wat:
                    if (last_wasm.empty()) {
                        std::println(std::cerr, "cupel: 还没有成功编译过输入（:wat 无内容）");
                        break;
                    }
                    std::print("{}", cupel::driver::repl_wat_digest(last_wasm));
                    std::cout.flush();
                    break;
                case cupel::driver::ReplCommandKind::unknown:
                    std::println(std::cerr, "cupel: 未知 REPL 命令 '{}'（:help 查看命令）", cmd.arg);
                    break;
            }
            continue;
        }

        // 单行且需要续行：先攒着，直到括号闭合或空行收尾。
        if (cupel::driver::repl_needs_continuation(body)) {
            pending = std::string{body};
            continue;
        }
        history.push_back(std::string{body});
        repl_eval_line(transcript, last_output, last_wasm, std::string{body}, run);
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage(std::cout);  // 用户主动要帮助：走 stdout，方便 `cupel -h | less`
            return 0;
        }
        if (a == "--version" || a == "-V") {
            std::println("cupel 0.1.0");
            return 0;
        }
        if (a == "--stats") {
            opt.stats = true;
            continue;
        }
        if (a == "--gc-stats") {
            opt.gc_stats = true;
            continue;
        }
        if (a == "--dump-wasm") {
            opt.dump_wasm = true;
            continue;
        }
        if (a == "--dump-object-kinds") {
            opt.dump_object_kinds = true;
            continue;
        }
        if (a == "--dump-pipeline") {
            opt.dump_pipeline = true;
            continue;
        }
        if (a == "--pipeline=direct") {
            opt.pipeline = cupel::driver::Pipeline::force_direct;
            continue;
        }
        if (a == "--pipeline=ast") {
            opt.pipeline = cupel::driver::Pipeline::force_ast;
            continue;
        }
        if (a.starts_with("--pipeline=")) {
            std::println(std::cerr, "cupel: --pipeline 只接受 direct|ast，收到 '{}'", a);
            return 2;
        }
        if (a == "--repl") {
            opt.repl = true;
            continue;
        }
        if (a == "--check") {
            opt.check_only = true;
            continue;
        }
        if (a == "--opt") {
            opt.opt = true;
            continue;
        }
        if (a == "--no-inline") {
            opt.no_inline = true;
            continue;
        }
        if (a.starts_with("--inline-max=")) {
            const auto digits = a.substr(13);
            std::uint32_t n = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), n);
            if (ec != std::errc{} || ptr != digits.data() + digits.size()) {
                std::println(std::cerr, "cupel: --inline-max 需要一个非负整数，收到 '{}'", digits);
                return 2;
            }
            opt.inline_max = n;
            continue;
        }
        if (a == "--checked-bounds") {
            opt.checked_bounds = true;
            continue;
        }
        if (a == "--opt-stats") {
            opt.opt = true;
            opt.opt_stats = true;
            continue;
        }
        if (a.starts_with("--max-steps=")) {
            // 不用 stoull：它在垃圾输入上抛异常，会把"用法错误"变成 terminate。
            // 这里要求纯十进制、非零，否则走统一的使用错误通道（退出码 2）。
            const auto digits = a.substr(12);
            std::uint64_t n = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), n);
            if (ec != std::errc{} || ptr != digits.data() + digits.size() || n == 0) {
                std::println(std::cerr, "cupel: --max-steps 需要一个正整数，收到 '{}'", digits);
                return 2;
            }
            opt.run.max_steps = n;
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            if (opt.input.empty()) {
                opt.input = std::string{a};
            } else {
                // 脚本路径之后的非选项参数 = 脚本 argv（main(args) 读取）。
                opt.script_args.emplace_back(a);
            }
            continue;
        }
        std::println(std::cerr, "cupel: 未知选项 '{}'（-h 查看帮助）", a);
        return 2;
    }
    if (opt.repl) {
        // §24.3 会话式 REPL：顶层绑定跨行存活；失败只报诊断，会话继续。
        return run_repl(opt.run);
    }
    if (opt.input.empty()) {
        // §24.1：**无参数直接进 REPL**（与 `--repl` 等价）。这正是初稿的交互形态：
        // `cupel` 回车就是会话，不必记一个开关。
        return run_repl(opt.run);
    }

    cupel::driver::CompileOptions::StageNanos stages{};
    auto compiled = cupel::driver::compile_file(opt.input, [&] {
        cupel::driver::CompileOptions co{};
        co.lower.fold_constants = opt.opt;
        co.inline_calls = opt.opt && !opt.no_inline;
        co.inline_max_instrs = opt.inline_max;
        co.lower.checked_bounds = opt.checked_bounds;
        co.pipeline = opt.pipeline;
        co.stages = &stages;  // --stats 时打印编译各阶段耗时（§26 预算观测）
        return co;
    }());
    // §12.1 路径可观测性：先报路径，再报诊断——"为什么走了慢路径"必须能看见。
    if (opt.dump_pipeline) {
        std::println(std::cerr, "pipeline={}", compiled.used_direct ? "direct" : "ast");
        if (compiled.used_direct) {
            if (compiled.ok()) std::println(std::cerr, "direct: functions={}", compiled.direct_functions);
        } else if (!compiled.direct_fallback.empty()) {
            std::println(std::cerr, "direct: fallback ({})", compiled.direct_fallback);
        } else if (!compiled.direct_skipped.empty()) {
            std::println(std::cerr, "direct: skipped ({})", compiled.direct_skipped);
        }
    }
    if (!compiled.ok()) {
        cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
        std::println(std::cerr, "cupel: 编译失败（{} 条诊断）", compiled.diagnostics.size());
        return 65;  // §24.1：编译期诊断用 EX_DATAERR
    }
    if (opt.check_only) {
        // `--check --stats` 也要给统计：只验不跑时，运行时那行没有意义，但编译阶段耗时正是想看的东西。
        if (opt.stats) {
            std::println(std::cerr,
                         "[cupel] 编译耗时：直发 {:.1f}ms，词法+语法 {:.1f}ms，语义 {:.1f}ms，降级 {:.1f}ms，"
                         "自校验 {:.1f}ms",
                         static_cast<double>(stages.direct) / 1e6,
                         static_cast<double>(stages.parse) / 1e6,
                         static_cast<double>(stages.sema) / 1e6,
                         static_cast<double>(stages.lower) / 1e6,
                         static_cast<double>(stages.self_check) / 1e6);
        }
        std::println(std::cerr, "cupel: {} 通过检查（{} 字节 wasm）", opt.input,
                     compiled.wasm.size());
        return 0;
    }
    if (opt.opt_stats) {
        std::println(std::cerr, "[cupel] opt folds = {}", compiled.opt_folds);
        std::println(std::cerr, "[cupel] inline: {}",
                     cupel::wasm::inline_stats_text(compiled.inline_stats));
    }

    if (opt.dump_object_kinds) {
        // §22.4：分类结果就是验收语料——`--dump-object-kinds` 与 §22.2 的八行表格逐条比对。
        // 同样落 stderr，stdout 只留脚本输出。
        std::vector<cupel::driver::ObjectKindRow> rows{compiled.object_kinds};
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.name < b.name;
        });
        for (const auto& row : rows) {
            std::println(std::cerr, "object-kind	{}	{}	{}", row.name, row.kind, row.size);
        }
    }
    if (opt.dump_wasm) {
        // 落 stderr：stdout 留给脚本自己的输出，这样
        // `cupel x.cc2 --dump-wasm > out.txt` 拿到的仍然只有程序输出。
        if (auto decoded = cupel::wasm::decode(compiled.wasm)) {
            std::println(std::cerr, "{}", cupel::wasm::disassemble(*decoded));
        }
    }

    auto vm = cupel::interp::Vm::load(std::move(compiled.wasm));
    if (!vm) {
        std::println(std::cerr, "cupel: 模块加载失败：{} {}", cupel::to_code_string(vm.error().code),
                     vm.error().message);
        return 1;
    }

    vm->set_argv(opt.script_args);
    auto rc = vm->run("_start", opt.run);
    // 脚本输出在 VM 里被捕获，这里一次性转发（保证 stdout 顺序确定）。
    std::print("{}", vm->output());
    if (!rc) {
        std::println(std::cerr, "cupel: 运行时错误 {}：{}", cupel::to_code_string(rc.error().code),
                     rc.error().message);
        return 1;
    }

    if (opt.gc_stats) {
        // §22.1 三本账：这里**只读**运行时统计，不改任何语义。
        // 与 `--stats` 分开：`--stats` 是解释器执行统计，`--gc-stats` 是内存账目。
        const auto g = vm->gc_stats();
        std::println(std::cerr,
                     "[cupel] GC 三本账：graph {} 字节（alloc_graph：用户图类型对象），"
                     "storage {} 字节（alloc：容器/字符串存储），"
                     "runtime {} 字节（alloc_runtime：运行时内部对象，当前占用 {}）",
                     g.graph_bytes, g.storage_bytes, g.runtime_bytes, g.runtime_live_bytes);
        // 对账：GC 分区累计只含 `gc_alloc` 的载荷。lower 产物全部走 alloc_graph，
        // 所以正常情况下 total == graph；差额只可能来自手工模块直调 gc_alloc。
        // storage/runtime 分别在 bump arena 与宿主堆上，**不是** GC 分区的分解项。
        const auto direct_gc = g.total_bytes >= g.graph_bytes ? g.total_bytes - g.graph_bytes : 0;
        std::println(std::cerr,
                     "[cupel] GC 分区累计 {} 字节 = graph {} + 直调 gc_alloc {}；"
                     "storage/runtime 不在 GC 分区账内（不计入该总数）",
                     g.total_bytes, g.graph_bytes, direct_gc);
        std::println(std::cerr,
                     "[cupel] GC 回收：{} 轮（并发 {} 轮），存活 {} 字节，目标 {} 字节，"
                     "STW 等待 {} µs（最大 {} µs / {} 轮）",
                     g.runs, g.concurrent_cycles, g.live_bytes, g.goal_bytes,
                     g.stw_wait_us, g.stw_max_us, g.stw_runs);
    }
    if (opt.stats) {
        const auto& st = vm->run_stats();
        std::println(std::cerr, "[cupel] 指令 {}，调用栈峰值 {}，操作数栈峰值 {}，内存 {} 字节，"
                              "阻塞宿主线程 {} 次，执行体切换 {} 次",
                     st.steps, st.max_frames, st.peak_stack, vm->memory_size(),
                     vm->blocked_host_waits(), vm->context_switches());
        std::println(std::cerr,
                     "[cupel] 编译耗时：直发 {:.1f}ms，词法+语法 {:.1f}ms，语义 {:.1f}ms，降级 {:.1f}ms，"
                     "自校验 {:.1f}ms",
                     static_cast<double>(stages.direct) / 1e6,
                     static_cast<double>(stages.parse) / 1e6,
                     static_cast<double>(stages.sema) / 1e6,
                     static_cast<double>(stages.lower) / 1e6,
                     static_cast<double>(stages.self_check) / 1e6);
    }
    return static_cast<int>(*rc & 0x7F);
}
