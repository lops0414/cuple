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
import cupel.direct;

export namespace cupel::driver {

/// 编译器路径选择（§12.1 快速路径 / §12.2 慢速路径）。
/// 初稿的终局形态是编译期模板参数（`compile<fast>` / `compile<full>`）；本轮先落在运行期
/// 选项上（CLI 与差分测试都需要"同一次构建里跑两条路"），选择语义与初稿一致：
///   * `auto_fast`（默认）：先试单遍直发；子集外**整体回退**到 AST 路径（可观测）。
///   * `force_direct`：只走直发；子集外报诊断（差分测试/基准用来强制对照）。
///   * `force_ast`：只走 AST 路径（差分基线；`-O1` 优化档也走这里）。
enum class Pipeline : std::uint8_t {
    auto_fast,
    force_direct,
    force_ast,
};

/// 编译选项：一处控制整条流水线的可调参数。
struct CompileOptions {
    std::uint32_t max_depth{65536};        // 语法嵌套上限（§2.4 协程帧预算）
    lower::LowerOptions lower{};           // 内存页数、是否写 gcmap 自定义节
    /// 受控函数内联（§26）：默认关；CLI `--opt` 打开、`--no-inline` 关闭。
    /// 实现在 `cupel.wasm:inlining`（lower 之后的指令级重写），不是 AST 变换。
    bool inline_calls{false};
    /// 允许内联的函数体指令数上限（不含收尾 end；CLI `--inline-max=N`）。
    std::uint32_t inline_max_instrs{12};
    bool self_check{true};                 // 产物自校验：decode + validate（CI 不变式）
    /// F5 的第一步：跳过产物自校验（decode+validate），产物字节不变。
    bool fast{false};
    /// 路径选择（§12.1 默认快速路径）。
    Pipeline pipeline{Pipeline::auto_fast};
    /// 宿主注册表（§9）：`import cpp.mod;` 之后的符号靠它解析与发 import。
    const cupel::abi::HostSchema* host{nullptr};
    /// 本模块 `import` 的**脚本模块**导入表（§8：跨模块调用 = wasm import + 运行时链接）。
    /// 由 `compile_program` 按源码里的 `import foo;` 声明填好；单文件编译保持 nullptr。
    /// 只有表里的模块才允许 `foo::bar(...)`——没有 import 就调用是语义错误。
    const std::vector<direct::ModuleInterface>* modules{nullptr};
    /// 以**依赖模块**身份编译：导出全部顶层自由函数（入口模块保持只导出 `_start`/`main`）。
    /// 单文件编译保持 false ⇒ 既有产物逐字节不变（golden/示例不受影响）。
    bool export_all{false};
    /// 只做链接检查（不要求入口、不产出可运行程序）：输入可以是 `.wasm` 产物。
    /// `cupelc --link` 用它验证"外部导入表 ↔ 导出表"（模块缺失/符号缺失/签名不匹配）。
    bool link_only{false};
    /// 以**模块**身份编译单个文件（`--export-all`）：没有 main 也合法，产物就是导出表。
    bool module_only{false};
    /// 可选：各阶段耗时（纳秒），供 --stats / 编译时间预算（§26）观测。
    struct StageNanos {
        std::uint64_t lex{};        // 单独的词法（parse 里已含；便于定位）
        std::uint64_t parse{};      // 词法+语法
        std::uint64_t sema{};
        std::uint64_t lower{};
        std::uint64_t self_check{};
        std::uint64_t direct{};     // §12.1 单遍直发（含词法；与 parse+sema+lower 对照）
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
    /// §12.1 双路可观测性：本次实际走的是哪条路，以及为什么。
    bool used_direct{false};
    /// 非空 ⇒ 试过直发但子集外，已整体回退到 AST 路径（原因给 `--dump-pipeline`）。
    std::string direct_fallback{};
    /// 回退发生在哪个源码位置（多模块导入要求整文件在直发子集内，报错要用它指位）。
    SourcePos direct_fallback_pos{};
    /// 非空 ⇒ 直发压根没尝试（`optimizer-requested` / `forced-ast`）。
    std::string direct_skipped{};
    /// 直发路径的函数槽数（含前向引用预留的槽）。
    std::uint32_t direct_functions{0};
    /// `--opt` 内联统计（--opt-stats 用）：内联/放弃次数与原因。
    wasm::InlineStats inline_stats{};
    /// §22.4：每个用户类型的分类结果（`--dump-object-kinds` 的验收语料）。
    std::vector<ObjectKindRow> object_kinds{};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 读入整个文件（二进制安全；返回 nullopt 表示打开失败）。
[[nodiscard]] auto read_file(const std::string& path) -> std::optional<std::string>;

/// 从内存文本走完整流水线：词法/语法 → 语义 → 降级 → 自校验。
[[nodiscard]] auto compile_text(std::string text, std::string name, CompileOptions opt = {})
    -> CompileResult;

// ————————————————————————————————————————————————————————————————
// 多模块编译与链接（§8：模块系统映射 wasm import/export section）
//
// 一个 `.cc2` = 一个 wasm 模块；模块名 = 文件里 `module foo;` 的**声明**（不按文件名推断，
// 用户 2026-11-28 裁定："必须要有 module foo; 声明语法，不然直接拒绝"）。
// `import foo;` 解析到同名模块的
// **export 段**：依赖方按符号发 wasm import，链接器负责把 import 与 export 对上。
//
// 产物形态（初稿 §8 "跨模块调用 = wasm import 函数 + 运行时链接器"）：
//   * 每个模块各自是一个**独立实例**（各有自己的线性内存与全局），所以"链接"不是把两个
//     模块的字节焊成一个（data 段偏移与帧全局都会撞），而是**运行时链接**：装载入口模块时
//     按符号把导入绑定到依赖模块的导出函数。`cupel::host::run_program` 做的就是这件事。
// ————————————————————————————————————————————————————————————————

/// 链接期符号表的一行：依赖模块导出的一个函数及其 wasm 签名。
struct ScriptModuleExport {
    std::string name{};
    wasm::FuncType type{};
    /// 该导出在依赖模块里的函数索引（运行时链接器 `Vm::invoke` 用它）。
    std::uint32_t func_index{0};
};

/// 多模块编译结果里的一个模块。
struct ProgramModule {
    /// 模块名 = 源文件里 `module <名字>;` 的**声明**；`import foo;` 按它匹配。
    /// **不按文件名推断**（用户 2026-11-28 裁定："必须要有 module foo; 声明语法，不然直接拒绝"）。
    /// `.wasm` 输入取文件主干（那是已编译产物，没有源码声明可读）。
    std::string name{};
    /// 源码里是否出现了**具名** `module <名字>;` 声明。
    bool declares_module{false};
    std::string path{};
    std::shared_ptr<SourceFile> source{};
    /// 本模块的诊断（编译 + 链接检查），位置相对 `source`。
    std::vector<Diagnostic> diagnostics{};
    std::vector<std::byte> wasm{};
    /// 本模块 export 段里的脚本函数（不含 `_start`）。只有依赖模块会导出符号。
    std::vector<ScriptModuleExport> exports{};
    /// 源码里 `import` 的脚本模块（去重、按出现顺序）。
    std::vector<std::string> imports{};
    /// 与 `imports` 一一对应的声明位置（链接错误要指到 `import foo;` 那一行）。
    std::vector<SourcePos> import_positions{};
    bool is_entry{false};
    bool has_main{false};
    bool used_direct{false};
    std::string direct_fallback{};

    [[nodiscard]] auto ok() const noexcept -> bool {
        return diagnostics.empty() && !wasm.empty();
    }
};

inline constexpr std::size_t kNoModule = static_cast<std::size_t>(-1);

/// 一次多模块编译+链接的结果。
struct ProgramResult {
    /// 拓扑序：被依赖的模块在前，入口模块在最后（与输入顺序无关地稳定）。
    std::vector<ProgramModule> modules{};
    /// 入口模块下标（`kNoModule` = 没找到 `main`）。
    std::size_t entry{kNoModule};
    /// 与具体源文件无关的错误（没有输入文件、读文件失败等）。
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto ok() const noexcept -> bool {
        if (!diagnostics.empty()) return false;
        for (const auto& m : modules) {
            if (!m.ok()) return false;
        }
        return true;  // `entry` 不是 ok 的判据：链接检查模式没有入口也合法
    }
};

/// 编译 + 链接一组 `.cc2`（`paths[0]` 不必是入口；入口 = 唯一定义 `main` 的模块）。
/// 每个模块按依赖顺序编译：被 `import` 的模块先编译、导出全部顶层函数，再由依赖方带着
/// 导出表编译（符号/签名在编译期就检查，错误码 + 位置齐全）。
/// 链接期检查写进**出错模块**的 `diagnostics`：每个诊断都有对应的 `SourceFile`。
[[nodiscard]] auto compile_program(const std::vector<std::string>& paths,
                                   CompileOptions opt = {}) -> ProgramResult;

/// 跨模块 ABI 的标量映射（§8）：i32/i64/f64 → `abi::Scalar`；`f32` 等没有对应项时返回
/// nullopt（运行时链接器据此明确拒绝，而不是把 f32 位型硬塞成 i32）。
/// 放在 driver 是为了让 `cupel.host` 不必 import `cupel.wasm`（依赖白名单）。
[[nodiscard]] auto module_scalar_of(wasm::ValType t) -> std::optional<abi::Scalar>;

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

// —— REPL 行编辑 / Tab 补全 / Ctrl-C（§24.4 的剩余部分）——
// 与上面的 REPL 逻辑一样保持**纯函数**：字节序列 → 按键 → 编辑动作 → 重绘字节串。
// 真实的终端读写与模式切换（Windows `SetConsoleMode` / `ReadConsoleA`）属于 IO，留在 tools；
// 这样"按某个键会发生什么"可以在单测里直接喂字节断言，不依赖真控制台（CI 里也没有控制台）。

/// 一次按键事件。解码规则见 `repl_decode_key`。
enum class ReplKeyKind : std::uint8_t {
    none,            ///< 未识别的序列（忽略）
    character,       ///< 可打印字符，值在 `ReplKey::text`
    enter,           ///< CR / LF → 提交当前行
    backspace,       ///< 0x08 / 0x7F
    delete_forward,  ///< Delete 键
    left,            ///< ←
    right,           ///< →
    home,            ///< Home
    end,             ///< End
    kill_to_end,     ///< Ctrl-K：删到行尾
    clear_screen,    ///< Ctrl-L
    complete,        ///< Tab
    interrupt,       ///< Ctrl-C（0x03）
    eof,             ///< Ctrl-D（0x04）
    up,              ///< ↑（本版不解码历史导航，保留）
    down,            ///< ↓
};

struct ReplKey {
    ReplKeyKind kind{ReplKeyKind::none};
    char text{};  ///< kind == character 时的字节（非 ASCII 输入原样保存单字节）
};

/// 以该字节开头的按键序列要读几个字节（方向键/Home/End 是 `0x00`/`0xE0` 前缀的 2 字节）。
[[nodiscard]] auto repl_key_bytes_needed(std::uint8_t first) -> std::size_t;

/// 把 1–2 个字节解码成按键；长度不足或未知序列返回 `ReplKeyKind::none`。
[[nodiscard]] auto repl_decode_key(std::span<const std::uint8_t> bytes) -> ReplKey;

/// 行编辑状态：光标是**字节下标**，左右移动/退格按 UTF-8 字符边界走。
struct ReplEditorState {
    std::string line{};
    std::size_t cursor{0};
    bool interrupt_armed{false};  ///< 空行按过一次 Ctrl-C，再按一次退出
};

/// 按键后的动作：IO 层据此决定重绘、提交、打印候选还是退出。
enum class ReplEditAction : std::uint8_t {
    none,               ///< 状态没变（未知键/no-op）
    redraw,             ///< 单行重绘
    submit,             ///< 提交当前行（读 `state.line`）
    complete_single,    ///< 唯一候选：已写回 `state.line`
    complete_multi,     ///< 多候选：`result.candidates`，当前行保持不变
    complete_none,      ///< Tab 但没有候选（IO 可以响一声）
    clear_screen,       ///< 清屏后重绘
    interrupt_cleared,  ///< Ctrl-C：当前行非空 → 已清空，放弃这段输入
    interrupt_cancelled,///< Ctrl-C：当前行为空但在续行中 → 放弃整段续行输入
    interrupt_armed,    ///< Ctrl-C：空行第一次 → 提示"再按一次退出"
    interrupt_exit,     ///< Ctrl-C：空行第二次 → 退出会话
    eof,                ///< Ctrl-D：空行 → 退出会话
};

/// 编辑上下文：补全的候选来源 + 是否处于多行续行（决定 Ctrl-C 该取消到哪一层）。
struct ReplEditorContext {
    const std::vector<std::string>* transcript{nullptr};
    std::span<const std::string_view> keywords{};
    bool has_pending_input{false};
};

struct ReplEditResult {
    ReplEditAction action{ReplEditAction::none};
    std::vector<std::string> candidates{};  ///< complete_multi 时有效
};

/// 按键状态机：唯一修改 `state` 的入口（纯函数，单测可以直接驱动按键序列）。
[[nodiscard]] auto repl_apply_key(ReplEditorState& state, ReplKey key,
                                  const ReplEditorContext& ctx = {}) -> ReplEditResult;

/// 补全候选的前缀过滤：按字典序 + 去重；空前缀返回空（Tab 不在空词上刷屏）。
[[nodiscard]] auto repl_complete_prefix(std::span<const std::string> candidates,
                                        std::string_view prefix) -> std::vector<std::string>;

/// 语言关键字候选：直接取语法域的唯一关键字表，避免在 REPL 里维护第二份列表。
[[nodiscard]] auto repl_completion_keywords() -> std::span<const std::string_view>;

/// `:` 命令名候选（与 `repl_parse_command` 同一份名字；单测会校验它们都能被解析）。
[[nodiscard]] auto repl_command_names() -> std::span<const std::string_view>;

/// 一次补全请求的结果：当前词的范围、已输入前缀、以及过滤后的候选。
struct ReplCompletion {
    std::size_t begin{0};     ///< 当前词的字节起点（命令名包含行首的 `:`）
    std::size_t end{0};       ///< 当前词的字节终点（向右延伸到光标之后的词字符）
    std::string prefix{};     ///< `line[begin, cursor)`，即用户已输入的部分
    std::vector<std::string> candidates{};
};

/// 收集补全候选：当前 transcript 里可见的标识符 + 关键字 + `:` 命令名。
/// 候选按字典序去重；前缀为空时不做补全（返回空候选）。
[[nodiscard]] auto repl_collect_completions(const std::vector<std::string>& transcript,
                                            std::string_view line, std::size_t cursor,
                                            std::span<const std::string_view> keywords)
    -> ReplCompletion;

/// UTF-8 文本在等宽终端上的显示列数（CJK 全角按 2 列，控制字符 0 列；非法字节按 1 列）。
[[nodiscard]] auto repl_display_width(std::string_view text) -> std::size_t;

/// 单行重绘串：回车 → 提示符 → 行文本 → 清到行尾 → 光标左移回正确列。
/// `vt == false`（终端不支持 ANSI）时退化为 `"\r" + prompt + line`：内容正确，
/// 但光标停在行尾——这是可接受的降级，不是完整 readline。
[[nodiscard]] auto repl_render_line(const ReplEditorState& state, std::string_view prompt, bool vt)
    -> std::string;

/// 清屏序列：`vt` 可用时 ANSI 清屏 + 光标归位；否则只换一行。
[[nodiscard]] auto repl_clear_screen_sequence(bool vt) -> std::string;

/// 多候选的排版：按显示列宽折行，候选之间两个空格，末尾一个换行（空候选返回空串）。
[[nodiscard]] auto repl_format_candidates(std::span<const std::string> candidates,
                                          std::size_t width = 80) -> std::string;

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

// —— 补全扫描的小工具 ——

[[nodiscard]] auto repl_is_ident_start(char c) -> bool {
    return c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
[[nodiscard]] auto repl_is_ident_char(char c) -> bool {
    return repl_is_ident_start(c) || (c >= '0' && c <= '9');
}

/// 从一段会话语句里扫出"可见标识符"。
/// 跳过字符串/字符字面量与注释（否则 `std::println("hello")` 里的 hello 会变成候选），
/// 但保留 `a::b::c` 形式的限定名——`std::pri` 的补全依赖它。
void repl_scan_identifiers(std::string_view text, std::vector<std::string>& out) {
    std::size_t i = 0;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') ++i;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            const auto close = text.find("*/", i + 2);
            i = close == std::string_view::npos ? text.size() : close + 2;
            continue;
        }
        if (c == '"' || c == '\'') {
            const char quote = c;
            ++i;
            while (i < text.size()) {
                if (text[i] == '\\' && i + 1 < text.size()) {
                    i += 2;
                    continue;
                }
                if (text[i] == quote) {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }
        if (!repl_is_ident_start(c)) {
            ++i;
            continue;
        }
        const auto begin = i;
        while (i < text.size() && repl_is_ident_char(text[i])) ++i;
        while (i + 2 < text.size() && text[i] == ':' && text[i + 1] == ':' &&
               repl_is_ident_start(text[i + 2])) {
            i += 2;
            while (i < text.size() && repl_is_ident_char(text[i])) ++i;
        }
        out.emplace_back(text.substr(begin, i - begin));
    }
}

/// 解一个 UTF-8 码点；非法序列按单字节返回（宽度 1），保证不会卡在半个字符上。
[[nodiscard]] auto repl_utf8_next(std::string_view s, std::size_t i)
    -> std::pair<std::uint32_t, std::size_t> {
    const auto byte = static_cast<unsigned char>(s[i]);
    const auto cont = [&](std::size_t k) {
        return k < s.size() && (static_cast<unsigned char>(s[k]) & 0xC0) == 0x80;
    };
    if (byte < 0x80) return {byte, 1};
    if ((byte & 0xE0) == 0xC0 && cont(i + 1)) {
        return {(static_cast<std::uint32_t>(byte & 0x1F) << 6) |
                    (static_cast<unsigned char>(s[i + 1]) & 0x3F),
                2};
    }
    if ((byte & 0xF0) == 0xE0 && cont(i + 1) && cont(i + 2)) {
        return {(static_cast<std::uint32_t>(byte & 0x0F) << 12) |
                    ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
                    (static_cast<unsigned char>(s[i + 2]) & 0x3F),
                3};
    }
    if ((byte & 0xF8) == 0xF0 && cont(i + 1) && cont(i + 2) && cont(i + 3)) {
        return {(static_cast<std::uint32_t>(byte & 0x07) << 18) |
                    ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
                    ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
                    (static_cast<unsigned char>(s[i + 3]) & 0x3F),
                4};
    }
    return {byte, 1};
}

/// 等宽双列字符（CJK/全角）的近似判定：覆盖面足够用于"把光标放回正确列"。
[[nodiscard]] auto repl_is_wide_codepoint(std::uint32_t cp) -> bool {
    return (cp >= 0x1100 && cp <= 0x115F) || (cp >= 0x2E80 && cp <= 0x303E) ||
           (cp >= 0x3041 && cp <= 0x33FF) || (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) || (cp >= 0xA000 && cp <= 0xA4CF) ||
           (cp >= 0xAC00 && cp <= 0xD7A3) || (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFE30 && cp <= 0xFE4F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
           (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x20000 && cp <= 0x3FFFD);
}

[[nodiscard]] auto repl_prev_boundary(std::string_view s, std::size_t i) -> std::size_t {
    if (i == 0) return 0;
    --i;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) --i;
    return i;
}

[[nodiscard]] auto repl_next_boundary(std::string_view s, std::size_t i) -> std::size_t {
    if (i >= s.size()) return s.size();
    ++i;
    while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
    return i;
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

// —— REPL 行编辑 / Tab 补全 / Ctrl-C ——

auto repl_key_bytes_needed(std::uint8_t first) -> std::size_t {
    // Windows 控制台把方向键/Home/End 编成 0x00 或 0xE0 前缀的两字节序列。
    return (first == 0x00 || first == 0xE0) ? 2 : 1;
}

auto repl_decode_key(std::span<const std::uint8_t> bytes) -> ReplKey {
    ReplKey key{};
    if (bytes.empty()) return key;
    const auto first = bytes[0];
    if (first == 0x00 || first == 0xE0) {
        if (bytes.size() < 2) return key;
        switch (bytes[1]) {
            case 0x48: key.kind = ReplKeyKind::up; break;
            case 0x50: key.kind = ReplKeyKind::down; break;
            case 0x4B: key.kind = ReplKeyKind::left; break;
            case 0x4D: key.kind = ReplKeyKind::right; break;
            case 0x47: key.kind = ReplKeyKind::home; break;
            case 0x4F: key.kind = ReplKeyKind::end; break;
            case 0x53: key.kind = ReplKeyKind::delete_forward; break;
            default: break;
        }
        return key;
    }
    if (first == 0x0D || first == 0x0A) {
        key.kind = ReplKeyKind::enter;
    } else if (first == 0x09) {
        key.kind = ReplKeyKind::complete;
    } else if (first == 0x03) {
        key.kind = ReplKeyKind::interrupt;
    } else if (first == 0x04) {
        key.kind = ReplKeyKind::eof;
    } else if (first == 0x0B) {
        key.kind = ReplKeyKind::kill_to_end;
    } else if (first == 0x0C) {
        key.kind = ReplKeyKind::clear_screen;
    } else if (first == 0x08 || first == 0x7F) {
        key.kind = ReplKeyKind::backspace;
    } else if (first >= 0x20) {
        // 0x80+ 的字节也按"字符"收下：非 ASCII 输入原样进入行缓冲（本版不做 UTF-8 组包校验）。
        key.kind = ReplKeyKind::character;
        key.text = static_cast<char>(first);
    }
    return key;
}

auto repl_completion_keywords() -> std::span<const std::string_view> {
    // 关键字补全表。**唯一事实来源是语法域的词法器**：下面这些词逐个由
    // `repl_keywords_match_lexer` 单测拿 `syntax::keyword_of` 交叉校验——
    // 词法器新增关键字而这里漏加时，补全表会缺项（不会给出错误候选），测试守住的是
    // "这里写的每个词都真的是关键字"，避免把拼错的词当关键字推荐。
    static constexpr std::string_view kKeywords[] = {
        "module",   "import",   "export",    "if",        "else",     "elif",
        "while",    "for",      "return",    "break",     "continue", "true",
        "false",    "class",    "public",    "protected", "private",  "this",
        "unsafe",   "override", "is",        "as",        "new",      "delete",
        "fiber",    "defer",    "inspect",   "in",        "inout",    "move",
        "out",      "forward",  "copy",      "const",     "void",     "bool",
        "int8",     "int16",    "int32",     "int64",     "uint8",    "uint16",
        "uint32",   "uint64",   "float32",   "float64",   "char8",    "char16",
        "string",   "type",     "int",       "uint",      "f32",      "f64",
        "i8",       "i16",      "i32",       "i64",       "u8",       "u16",
        "u32",      "u64",      "short",     "ushort",    "long",     "ulong",
        "longlong", "ulonglong","float",     "double",    "char",     "_schar",
        "_uchar",   "char8_t",  "char16_t",
    };
    return kKeywords;
}

auto repl_command_names() -> std::span<const std::string_view> {
    static constexpr std::string_view kNames[] = {":help",   ":quit",   ":q",     ":list",
                                                  ":save",   ":reset",  ":history", ":type",
                                                  ":wat"};
    return kNames;
}

auto repl_complete_prefix(std::span<const std::string> candidates, std::string_view prefix)
    -> std::vector<std::string> {
    std::vector<std::string> out{};
    if (prefix.empty()) return out;  // 空词上按 Tab 不刷屏
    for (const auto& candidate : candidates) {
        if (candidate.size() >= prefix.size() &&
            std::string_view{candidate}.starts_with(prefix)) {
            out.push_back(candidate);
        }
    }
    std::ranges::sort(out);
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

auto repl_collect_completions(const std::vector<std::string>& transcript, std::string_view line,
                              std::size_t cursor, std::span<const std::string_view> keywords)
    -> ReplCompletion {
    ReplCompletion result{};
    cursor = std::min(cursor, line.size());

    // 1) 光标处的"词"：标识符 / 限定名；`:` 命令名把行首冒号一起算进词里。
    std::size_t begin = cursor;
    while (begin > 0 && repl_is_ident_char(line[begin - 1])) --begin;
    while (begin >= 3 && line[begin - 1] == ':' && line[begin - 2] == ':' &&
           repl_is_ident_char(line[begin - 3])) {
        begin -= 2;
        while (begin > 0 && repl_is_ident_char(line[begin - 1])) --begin;
    }
    const auto first_nonspace = line.find_first_not_of(" \t");
    if (first_nonspace != std::string_view::npos && line[first_nonspace] == ':' &&
        begin == first_nonspace + 1) {
        begin = first_nonspace;
    }
    std::size_t end = cursor;
    while (end < line.size() && repl_is_ident_char(line[end])) ++end;
    while (end + 2 < line.size() && line[end] == ':' && line[end + 1] == ':' &&
           repl_is_ident_char(line[end + 2])) {
        end += 2;
        while (end < line.size() && repl_is_ident_char(line[end])) ++end;
    }
    result.begin = begin;
    result.end = end;
    result.prefix = std::string{line.substr(begin, cursor - begin)};
    if (result.prefix.empty()) return result;

    // 2) 候选池：命令名 + 语言关键字 + transcript 里可见的标识符。
    std::vector<std::string> pool{};
    for (const auto name : repl_command_names()) pool.emplace_back(name);
    for (const auto keyword : keywords) pool.emplace_back(keyword);
    for (const auto& statement : transcript) repl_scan_identifiers(statement, pool);
    result.candidates = repl_complete_prefix(pool, result.prefix);
    return result;
}

auto repl_apply_key(ReplEditorState& state, ReplKey key, const ReplEditorContext& ctx)
    -> ReplEditResult {
    ReplEditResult result{};
    state.cursor = std::min(state.cursor, state.line.size());
    // 除了 Ctrl-C 本身，任何按键都解除"再按一次退出"的待确认状态。
    if (key.kind != ReplKeyKind::interrupt) state.interrupt_armed = false;

    switch (key.kind) {
        case ReplKeyKind::none:
            break;
        case ReplKeyKind::character:
            if (key.text == '\0') break;
            state.line.insert(state.cursor, 1, key.text);
            ++state.cursor;
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::enter:
            result.action = ReplEditAction::submit;
            break;
        case ReplKeyKind::backspace: {
            if (state.cursor == 0) break;
            const auto from = repl_prev_boundary(state.line, state.cursor);
            state.line.erase(from, state.cursor - from);
            state.cursor = from;
            result.action = ReplEditAction::redraw;
            break;
        }
        case ReplKeyKind::delete_forward: {
            if (state.cursor >= state.line.size()) break;
            const auto to = repl_next_boundary(state.line, state.cursor);
            state.line.erase(state.cursor, to - state.cursor);
            result.action = ReplEditAction::redraw;
            break;
        }
        case ReplKeyKind::left:
            if (state.cursor == 0) break;
            state.cursor = repl_prev_boundary(state.line, state.cursor);
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::right:
            if (state.cursor >= state.line.size()) break;
            state.cursor = repl_next_boundary(state.line, state.cursor);
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::home:
            if (state.cursor == 0) break;
            state.cursor = 0;
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::end:
            if (state.cursor == state.line.size()) break;
            state.cursor = state.line.size();
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::kill_to_end:
            if (state.cursor >= state.line.size()) break;
            state.line.resize(state.cursor);
            result.action = ReplEditAction::redraw;
            break;
        case ReplKeyKind::clear_screen:
            result.action = ReplEditAction::clear_screen;  // 行内容保留
            break;
        case ReplKeyKind::complete: {
            static const std::vector<std::string> kNoTranscript{};
            const auto& transcript = ctx.transcript != nullptr ? *ctx.transcript : kNoTranscript;
            const auto completion =
                repl_collect_completions(transcript, state.line, state.cursor, ctx.keywords);
            if (completion.candidates.empty()) {
                result.action = ReplEditAction::complete_none;
                break;
            }
            if (completion.candidates.size() == 1) {
                const auto& only = completion.candidates.front();
                if (only == completion.prefix) {
                    result.action = ReplEditAction::complete_none;  // 已经补全过了
                    break;
                }
                state.line.replace(completion.begin, completion.end - completion.begin, only);
                state.cursor = completion.begin + only.size();
                result.action = ReplEditAction::complete_single;
                break;
            }
            // 多候选：打印列表，**保留当前行**（不插入公共前缀，行为可预期）。
            result.action = ReplEditAction::complete_multi;
            result.candidates = std::move(completion.candidates);
            break;
        }
        case ReplKeyKind::interrupt:
            if (!state.line.empty()) {
                state.line.clear();
                state.cursor = 0;
                state.interrupt_armed = false;
                result.action = ReplEditAction::interrupt_cleared;
            } else if (ctx.has_pending_input) {
                state.interrupt_armed = false;
                result.action = ReplEditAction::interrupt_cancelled;
            } else if (!state.interrupt_armed) {
                state.interrupt_armed = true;
                result.action = ReplEditAction::interrupt_armed;
            } else {
                state.interrupt_armed = false;
                result.action = ReplEditAction::interrupt_exit;
            }
            break;
        case ReplKeyKind::eof:
            if (state.line.empty()) {
                result.action = ReplEditAction::eof;
            } else if (state.cursor < state.line.size()) {
                // readline 的习惯：行非空时 Ctrl-D 删除光标处字符，不退出。
                const auto to = repl_next_boundary(state.line, state.cursor);
                state.line.erase(state.cursor, to - state.cursor);
                result.action = ReplEditAction::redraw;
            }
            break;
        case ReplKeyKind::up:
        case ReplKeyKind::down:
            break;  // 历史导航尚未实现，明确忽略（见指南 13 的边界表）
    }
    return result;
}

auto repl_display_width(std::string_view text) -> std::size_t {
    std::size_t width = 0;
    std::size_t i = 0;
    while (i < text.size()) {
        const auto [cp, length] = repl_utf8_next(text, i);
        i += length;
        if (cp == '\t') {
            width += 4;  // Tab 正常情况下被当补全键吃掉，这里只做保守处理
            continue;
        }
        if (cp < 0x20 || (cp >= 0x7F && cp < 0xA0)) continue;
        width += repl_is_wide_codepoint(cp) ? 2 : 1;
    }
    return width;
}

auto repl_render_line(const ReplEditorState& state, std::string_view prompt, bool vt)
    -> std::string {
    const auto cursor = std::min(state.cursor, state.line.size());
    std::string out{"\r"};
    out += prompt;
    out += state.line;
    if (!vt) return out;  // 无 ANSI：内容正确，但光标停在行尾（降级，不是完整 readline）
    out += "\x1b[K";
    const auto back = repl_display_width(std::string_view{state.line}.substr(cursor));
    if (back > 0) out += std::format("\x1b[{}D", back);
    return out;
}

auto repl_clear_screen_sequence(bool vt) -> std::string {
    return vt ? std::string{"\x1b[2J\x1b[H"} : std::string{"\n"};
}

auto repl_format_candidates(std::span<const std::string> candidates, std::size_t width)
    -> std::string {
    if (candidates.empty()) return std::string{};
    if (width == 0) width = 80;
    std::string out{};
    std::size_t column = 0;
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto cell = repl_display_width(candidates[i]);
        if (i > 0) {
            if (column + 2 + cell > width) {
                out += '\n';
                column = 0;
            } else {
                out += "  ";
                column += 2;
            }
        }
        out += candidates[i];
        column += cell;
    }
    out += '\n';
    return out;
}

/// §12.1 直发器的宿主打印通道：名字/签名只有 `cupel.abi` 一份事实来源，
/// 而 direct 的依赖白名单是 {core, syntax, wasm}（不许 import abi）——所以由 driver
/// 按 `HostFn` 的固定顺序把三元组搬进 `direct::Options::host`。两边靠这个数组的顺序对齐。
[[nodiscard]] auto direct_host_table()
    -> std::array<direct::HostImport, static_cast<std::size_t>(direct::HostFn::count)> {
    constexpr std::array<abi::Rt, static_cast<std::size_t>(direct::HostFn::count)> kRt{
        abi::Rt::print_str,      abi::Rt::print_i32,      abi::Rt::print_i64,
        abi::Rt::print_f64,      abi::Rt::print_bool,     abi::Rt::print_nl,
        abi::Rt::out_begin,      abi::Rt::out_end,        abi::Rt::alloc,
        abi::Rt::mem_copy,       abi::Rt::str_size,       abi::Rt::str_concat,
        abi::Rt::str_eq,         abi::Rt::str_from_i64,   abi::Rt::str_upper,
        abi::Rt::str_lower,      abi::Rt::str_trim,       abi::Rt::str_contains,
        abi::Rt::str_starts_with, abi::Rt::str_ends_with, abi::Rt::str_replace,
        abi::Rt::str_repeat,     abi::Rt::str_substr,     abi::Rt::str_find,
        abi::Rt::str_split_ws,   abi::Rt::str_cmp, abi::Rt::str_to_i64,        abi::Rt::str_from_f64,
        abi::Rt::str_from_i64_hex, abi::Rt::str_from_f64_prec, abi::Rt::str_pad,
        abi::Rt::str_pad_fill,   abi::Rt::map_new,        abi::Rt::map_size,
        abi::Rt::map_contains,   abi::Rt::map_get,        abi::Rt::map_set,
        abi::Rt::map_add,        abi::Rt::map_key_at,     abi::Rt::map_val_at,
        abi::Rt::set_new,        abi::Rt::set_insert,
        abi::Rt::set_contains,   abi::Rt::set_size,       abi::Rt::set_value_at,
        abi::Rt::file_open,      abi::Rt::file_write,     abi::Rt::file_close,
        abi::Rt::file_is_open,   abi::Rt::file_read_all,  abi::Rt::map_clone,
        abi::Rt::set_clone, abi::Rt::vector_clone, abi::Rt::vector_grow, abi::Rt::alloc_runtime, abi::Rt::mutex_new,
        abi::Rt::mutex_lock, abi::Rt::mutex_unlock,
    };
    std::array<direct::HostImport, kRt.size()> table{};
    for (std::size_t i = 0; i < kRt.size(); ++i) {
        table[i].module = std::string{abi::kRuntimeModule};
        table[i].name = std::string{abi::rt_name(kRt[i])};
        table[i].type = abi::rt_type(kRt[i]);
    }
    return table;
}

auto compile_text(std::string text, std::string name, CompileOptions opt) -> CompileResult {
    // `fast` 只跳过产物自校验（decode + validate），不改变产物字节；§12.1 的"默认直发"
    // 由 `Pipeline` 决定（与 `fast` 正交：`fast` 管自校验，`pipeline` 管前端形态）。
    if (opt.fast) opt.self_check = false;
    CompileResult r{};
    r.source = std::make_shared<SourceFile>(std::move(text), std::move(name));
    const auto clock = [] { return std::chrono::steady_clock::now(); };
    const auto elapsed_ns = [](auto a, auto b) {
        return static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(b - a).count());
    };

    // 产物自校验（§18.5 CI 不变式）：两条路径共用同一套判据，避免"直发产物没人验"。
    const auto self_check = [&]() -> bool {
        auto decoded = wasm::decode(r.wasm);
        if (!decoded) {
            r.diagnostics.push_back(Diagnostic{ErrCode::wasm_bad_section, SourcePos{}, Span{0, 0},
                                               std::format("内部错误：产物无法解码：{}",
                                                           decoded.error().message)});
            return false;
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
            if (dump_on_error) std::println(std::cerr, "{}", wasm::disassemble(*decoded));
            r.diagnostics.push_back(Diagnostic{
                ErrCode::wasm_validate_failed, SourcePos{}, Span{0, 0},
                std::format("内部错误：产物未通过类型栈校验：{}", st->message)});
            // 自检失败时可选地把产物打到 stderr：没有反汇编就只能靠猜（2000 行级别）。
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)  // getenv 只读 /WX 下需要显式豁免（同本函数上方）
#endif
            const bool dump_on_fail = std::getenv("CUPEL_DUMP_ON_FAIL") != nullptr;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
            if (dump_on_fail) std::println(std::cerr, "{}", wasm::disassemble(*decoded));
            return false;
        }
        return true;
    };

    // —— §12.1 快速路径：Parser 单遍直发（不物化 AST）——
    //
    // 默认先试。三条不尝试/回退规则都是**可观测**的，不允许静默换路：
    //   1) `-O1` 档（常量折叠 / 内联）是慢速路径的能力：直接走 AST，并记录原因；
    //   2) 子集外语法：丢弃直发产物、**整体**回退到 AST 路径，并记录原因；
    //   3) 强制直发（`--pipeline=direct`）时子集外不再回退，改为报诊断（差分测试用）。
    const bool optimizer_requested =
        opt.lower.fold_constants || opt.inline_calls || opt.lower.checked_bounds;
    if (opt.pipeline != Pipeline::force_ast) {
        if (opt.pipeline == Pipeline::auto_fast && optimizer_requested) {
            r.direct_skipped = "optimizer-requested";
        } else {
            const auto t_direct = clock();
            direct::Options dopt{};
            dopt.max_depth = opt.max_depth;
            // 打印通道的导入表：direct 不能 import abi，这里按枚举顺序搬运。
            dopt.host = direct_host_table();
            // 宿主模块符号（§9）：从 schema 搬到 direct（不 import abi 的结构）。
            if (opt.host != nullptr) {
                const auto to_val = [](abi::Scalar sc) {
                    switch (sc) {
                        case abi::Scalar::i64: return wasm::ValType::i64;
                        case abi::Scalar::f64: return wasm::ValType::f64;
                        default: return wasm::ValType::i32;
                    }
                };
                for (const auto& hm : opt.host->modules) {
                    for (const auto& s : hm.symbols) {
                        direct::Options::HostSym hs{};
                        hs.module = hm.name;
                        hs.name = s.name;
                        hs.link_name = s.link_name;
                        hs.is_constant = s.is_constant;
                        hs.is_constructor = s.is_constructor;
                        for (const auto p2 : s.params) hs.params.push_back(to_val(p2));
                        for (const auto r2 : s.results) hs.results.push_back(to_val(r2));
                        hs.const_bits = s.const_bits;
                        hs.const_type = s.results.empty() ? wasm::ValType::i32 : to_val(s.results[0]);
                        dopt.host_syms.push_back(std::move(hs));
                    }
                }
            }
            // 多模块（§8）：脚本模块导入表 + 依赖模块身份由 driver 决定。
            dopt.modules = opt.modules;
            dopt.export_all = opt.export_all;
            auto d = direct::compile(r.source, dopt);
            if (opt.stages != nullptr) opt.stages->direct = elapsed_ns(t_direct, clock());
            switch (d.outcome) {
                case direct::Outcome::compiled: {
                    r.used_direct = true;
                    r.has_main = d.has_main;
                    r.direct_functions = d.functions;
                    r.wasm = std::move(d.wasm);
                    // 直发产物同样要过 §18.5 自校验：快速路径不是"免检通道"。
                    const auto t_check = clock();
                    const bool ok = opt.self_check ? self_check() : true;
                    if (opt.stages != nullptr) opt.stages->self_check = elapsed_ns(t_check, clock());
                    (void)ok;
                    return r;
                }
                case direct::Outcome::error:
                    // 子集**内**的错误（前向引用未定义 / `-> _` 前向引用）不回退：
                    // 这两条是初稿 §12.1 明确裁决过的诊断，回退会把它们静默吞掉。
                    // `used_direct` 也标真：诊断是直发路径给出的，`--dump-pipeline` 必须显示 direct。
                    r.used_direct = true;
                    r.diagnostics = std::move(d.diagnostics);
                    return r;
                case direct::Outcome::out_of_subset: {
                    r.direct_fallback = std::move(d.fallback_reason);
                    r.direct_fallback_pos = d.fallback_pos;
                    if (opt.pipeline == Pipeline::force_direct) {
                        // 强制直发 ⇒ 不给自己留回退后路：把"卡在哪"作为诊断报出去。
                        r.used_direct = true;
                        r.diagnostics.push_back(Diagnostic{
                            ErrCode::low_unsupported, d.fallback_pos, Span{}, r.direct_fallback});
                        return r;
                    }
                    if (opt.modules != nullptr && !opt.modules->empty()) {
                        // 多模块导入要求整文件在直发子集内：AST 路径没有跨模块名字解析，
                        // 回退过去只会得到"未声明的函数 'foo::bar'"这种误导性诊断。
                        // 这里把真实原因（回退到了哪一步）与位置直接报出来。
                        r.used_direct = true;
                        r.diagnostics.push_back(Diagnostic{
                            ErrCode::low_unsupported, d.fallback_pos, Span{},
                            std::format("多模块导入要求整个文件在直发子集内；"
                                        "该文件已回退到 AST 路径（{}）。跨模块调用目前只支持"
                                        "直发子集（标量函数 + std::println/print）",
                                        r.direct_fallback)});
                        return r;
                    }
                    break;
                }
            }
        }
    } else {
        r.direct_skipped = "forced-ast";
    }
    // 多模块导入只在直发路径实现（AST 路径没有跨模块名字解析）。走到这里说明直发被
    // 跳过（-O1 / --pipeline=ast），继续下去只会得到"未声明的函数 'foo::bar'"这种
    // 误导性诊断——把真实原因说清楚。
    if (opt.modules != nullptr && !opt.modules->empty()) {
        r.diagnostics.push_back(Diagnostic{
            ErrCode::low_unsupported, SourcePos{}, Span{0, 0},
            std::format("多模块导入要求走直发路径（本次：{}）；"
                        "跨模块调用暂不支持 -O1 / --pipeline=ast",
                        r.direct_skipped.empty() ? std::string{"未尝试直发"} : r.direct_skipped)});
        return r;
    }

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

    // 受控函数内联（§26）：lower 之后、自校验之前的指令级重写。pass 自带
    // decode+validate 安全网，自检失败会原样退回未优化字节（绝不产出坏模块）。
    if (opt.inline_calls) {
        const auto t_inline = clock();
        auto inlined = wasm::inline_functions(r.wasm, wasm::InlineOptions{true, opt.inline_max_instrs});
        r.inline_stats = inlined.stats;
        if (inlined.applied) r.wasm = std::move(inlined.wasm);
        if (opt.stages != nullptr) opt.stages->lower += elapsed_ns(t_inline, clock());
    }

    // 自校验：流水线自身产出的模块必须是合法 wasm（§18.5 CI 不变式）。
    const auto t_check = clock();
    if (opt.self_check && !self_check()) return r;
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

// ————————————————————————————————————————————————————————————————
// 多模块编译与链接（§8）
// ————————————————————————————————————————————————————————————————

namespace {

/// 扫描源文件里的 `module <名字>;` 声明，取出**模块身份**。
///
/// **模块身份只能来自声明，绝不按文件名推断**（用户 2026-11-28 裁定：
/// "必须要有 module foo; 声明语法，不然直接拒绝"）。所以这里做一次 token 级扫描：
/// 不建 AST、不看第 2 条以后的 `module` 出现的其它语境（`module` 是关键字，
/// 只有语句开头这一种合法位置，误判风险极低）。
/// 返回 `{}` 表示"没有具名声明"——调用方据此决定是拒绝还是当作单文件脚本。
[[nodiscard]] auto scan_module_decl(const std::shared_ptr<const SourceFile>& src) -> std::string {
    auto ts = syntax::tokenize(src);
    const auto& toks = ts.tokens;
    for (std::size_t i = 0; i + 1 < toks.size(); ++i) {
        if (toks[i].kind != syntax::Tok::kw_module) continue;
        if (toks[i + 1].kind == syntax::Tok::semicolon) return {};  // 无名 module;
        std::string name;
        for (auto j = i + 1; j < toks.size(); ++j) {
            const auto k = toks[j].kind;
            if (k == syntax::Tok::identifier || k == syntax::Tok::kw_type) {
                name += std::string{ts.text_of(toks[j])};
            } else if (k == syntax::Tok::colon_colon) {
                name += "::";
            } else if (k == syntax::Tok::dot) {
                name += ".";
            } else {
                break;
            }
        }
        return name;
    }
    return {};
}

struct ScriptImportDecl {
    std::string name{};
    SourcePos pos{};
};

/// 扫描源码里的 `import <模块名>;`。与 parser 的 import 声明同形（标识符 + `::`/`.`）。
/// 只收**脚本模块**：`std`（含 `std.xxx`）是标准库，`cpp.<mod>` 是宿主导入（§9），
/// 其余名字按脚本模块处理（名字中的分隔符没有意义——模块名 = 文件主干）。
[[nodiscard]] auto scan_script_imports(const std::shared_ptr<const SourceFile>& src)
    -> std::vector<ScriptImportDecl> {
    std::vector<ScriptImportDecl> out{};
    auto ts = syntax::tokenize(src);
    const auto& toks = ts.tokens;
    for (std::size_t i = 0; i < toks.size(); ++i) {
        if (toks[i].kind != syntax::Tok::kw_import) continue;
        const auto pos = ts.pos_of(toks[i]);
        ++i;
        std::string name{};
        while (i < toks.size() && (toks[i].kind == syntax::Tok::identifier ||
                                   toks[i].kind == syntax::Tok::kw_type)) {
            name += std::string{ts.text_of(toks[i])};
            ++i;
            if (i < toks.size() && (toks[i].kind == syntax::Tok::colon_colon ||
                                    toks[i].kind == syntax::Tok::dot)) {
                name += (toks[i].kind == syntax::Tok::colon_colon) ? "::" : ".";
                ++i;
                continue;
            }
            break;
        }
        while (i < toks.size() && toks[i].kind != syntax::Tok::semicolon) ++i;
        if (name.empty()) continue;
        if (name == "std" || name.starts_with("std.")) continue;  // 标准库
        if (name.starts_with("cpp.")) continue;                   // 宿主导入（§9）
        bool dup = false;
        for (const auto& o : out) {
            if (o.name == name) {
                dup = true;
                break;
            }
        }
        if (!dup) out.push_back(ScriptImportDecl{std::move(name), pos});
    }
    return out;
}

/// 从 wasm 的 export 段取脚本符号表（跳过 `_start`，它是 CLI 入口别名）。
/// 依赖模块的符号表就是链接期唯一事实来源：编译期用它给 `import` 侧定签名，
/// 链接期用它和 import 段逐条比对。
[[nodiscard]] auto exports_of(const wasm::WasmModule& mod) -> std::vector<ScriptModuleExport> {
    std::vector<ScriptModuleExport> out{};
    for (const auto& e : mod.exports) {
        if (e.kind != wasm::ExternKind::func) continue;
        if (e.name == "_start") continue;
        out.push_back(ScriptModuleExport{e.name, mod.func_type(e.index), e.index});
    }
    return out;
}

[[nodiscard]] auto import_pos_of(const ProgramModule& m, std::string_view name) -> SourcePos {
    for (std::size_t i = 0; i < m.imports.size(); ++i) {
        if (m.imports[i] == name) return i < m.import_positions.size() ? m.import_positions[i]
                                                                     : SourcePos{};
    }
    return SourcePos{};
}

}  // namespace

auto compile_program(const std::vector<std::string>& paths, CompileOptions opt) -> ProgramResult {
    ProgramResult result{};
    if (paths.empty()) {
        result.diagnostics.push_back(Diagnostic{ErrCode::sema_missing_return, SourcePos{}, Span{0, 0},
                                                "没有输入文件（至少需要一个 .cc2）"});
        return result;
    }

    // 1) 读入全部输入，确定模块名（= 文件主干）。模块名重复是**链接期**错误：
    //    两张导出表同名会让 `import foo;` 无法决议，必须当场拒绝。
    //    `.wasm` 输入按"已编译模块"处理：只取 export 段（`cupelc --link` 与
    //    "编译 a.cc2 时链接预编译的 foo.wasm" 都走这条）。
    std::vector<ProgramModule> mods{};
    mods.reserve(paths.size());
    for (const auto& p : paths) {
        ProgramModule m{};
        m.path = p;
        const bool is_wasm = std::filesystem::path{p}.extension() == ".wasm";
        auto text = read_file(p);
        if (!text) {
            m.diagnostics.push_back(Diagnostic{ErrCode::rt_script_io, SourcePos{}, Span{0, 0},
                                               std::format("无法读取输入文件 '{}'", p)});
            mods.push_back(std::move(m));
            continue;
        }
        if (!is_wasm) {
            m.source = std::make_shared<SourceFile>(std::move(*text), p);
            // **模块身份只认声明**：文件名不参与（用户 2026-11-28 裁定）。
            m.name = scan_module_decl(m.source);
            m.declares_module = !m.name.empty();
            mods.push_back(std::move(m));
            continue;
        }
        // `.wasm` 输入：已编译产物，没有源码里的 `module <名字>;` 可读，
        // 所以**只能**取文件主干当模块身份（这是唯一一处允许用文件名的地方，
        // 因为它不是"推断源码身份"，而是"给没有身份的二进制起个引用名"）。
        m.name = std::filesystem::path{p}.stem().string();
        std::vector<std::byte> bytes(text->size());
        if (!bytes.empty()) std::memcpy(bytes.data(), text->data(), text->size());
        auto decoded = wasm::decode(bytes);
        if (!decoded) {
            m.diagnostics.push_back(Diagnostic{
                ErrCode::wasm_bad_section, SourcePos{}, Span{0, 0},
                std::format("不是合法的 wasm 模块：{}", p,
                            decoded.error().message)});
            mods.push_back(std::move(m));
            continue;
        }
        m.exports = exports_of(*decoded);
        m.has_main = decoded->find_export("main") != nullptr;
        // 已编译模块的脚本模块导入也要登记：`--link` 的汇总与诊断位置都靠它。
        for (const auto& imp : decoded->imports) {
            if (imp.module == abi::kRuntimeModule || imp.module.starts_with("cpp.")) continue;
            bool dup = false;
            for (const auto& seen : m.imports) {
                if (seen == imp.module) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                m.imports.push_back(imp.module);
                m.import_positions.push_back(SourcePos{});
            }
        }
        m.used_direct = true;  // 已编译模块：不参与"依赖必须走直发"的检查
        m.wasm = std::move(bytes);
        mods.push_back(std::move(m));
    }
    for (std::size_t i = 0; i < mods.size(); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (mods[j].name != mods[i].name) continue;
            mods[i].diagnostics.push_back(Diagnostic{
                ErrCode::sema_duplicate_symbol, SourcePos{}, Span{0, 0},
                std::format("模块名 '{}' 重复（{} 与 {}）——两处 `module` 声明同名，"
                            "两张导出表无法决议",
                            mods[i].name, mods[j].path, mods[i].path)});
        }
    }

    // 1.5) **模块身份必须显式声明**（用户 2026-11-28 裁定："必须要有 module foo; 声明语法，
    //      不然直接拒绝"）。判据：只要一个源码模块需要"被当作模块对待"，就必须有具名声明——
    //      ① 它被别的模块 `import`；② 本次编译要求导出（`--export-all`）；
    //      ③ 本次是多文件链接（链在一起的东西必须有身份，否则诊断里的模块名无从谈起）。
    //      单文件脚本（无 import、不导出、单独编译运行）不受影响：那是"脚本"，不是"模块"。
    {
        std::set<std::string> imported_names{};
        for (const auto& m : mods) {
            if (!m.source) continue;
            for (const auto& d : scan_script_imports(m.source)) imported_names.insert(d.name);
        }
        const bool linking = mods.size() > 1;
        for (auto& m : mods) {
            if (!m.source || m.declares_module) continue;
            if (!linking && !opt.export_all) continue;   // 单文件脚本：允许无名
            m.diagnostics.push_back(Diagnostic{
                ErrCode::link_module_undeclared, SourcePos{1, 1}, Span{0, 0},
                std::format("'{}' 缺少 `module <名字>;` 声明——模块身份必须显式声明，"
                            "**不按文件名推断**。请在文件首行（`import` 之前）加一行，"
                            "例如 `module {};`",
                            m.path, std::filesystem::path{m.path}.stem().string())});
        }
    }

    // 2) 扫描 import 图。模块不存在时错误位置就是那条 `import foo;` 声明。
    std::unordered_map<std::string, std::size_t> by_name{};
    for (std::size_t i = 0; i < mods.size(); ++i) by_name.emplace(mods[i].name, i);
    for (auto& m : mods) {
        if (!m.source) continue;
        for (const auto& d : scan_script_imports(m.source)) {
            m.imports.push_back(d.name);
            m.import_positions.push_back(d.pos);
            if (!by_name.contains(d.name)) {
                m.diagnostics.push_back(Diagnostic{
                    // **链接域**错误而不是语义错误：脚本语法没问题，是"没把依赖交给编译器"。
                    // 用 0501 让人一眼看出该改命令行输入，而不是去翻脚本。
                    ErrCode::link_missing_module, d.pos, Span{0, 0},
                    std::format("`import {};` 解析不到模块 '{}'——本次编译的输入里"
                                "没有声明 `module {};` 的文件（模块身份只认声明，不按文件名推断）",
                                d.name, d.name, d.name)});
            }
        }
    }
    // 3) 拓扑排序：被 import 的模块先编译（依赖方的 import 表要用它的导出签名）。
    //    循环 import 不是"还能凑合编"的情况：两边都拿不到对方的完整导出表，必须明确拒绝。
    std::vector<std::uint8_t> color(mods.size(), 0);  // 0 未访问 / 1 在栈上 / 2 完成
    std::vector<std::size_t> order{};
    order.reserve(mods.size());
    std::function<void(std::size_t)> visit = [&](std::size_t i) {
        color[i] = 1;
        for (std::size_t k = 0; k < mods[i].imports.size(); ++k) {
            const auto it = by_name.find(mods[i].imports[k]);
            if (it == by_name.end()) continue;
            const auto j = it->second;
            if (j == i) {
                mods[i].diagnostics.push_back(Diagnostic{
                    ErrCode::low_unsupported, import_pos_of(mods[i], mods[i].imports[k]), Span{0, 0},
                    std::format("模块 '{}' 不能 import 自己", mods[i].name)});
                continue;
            }
            if (color[j] == 1) {
                mods[i].diagnostics.push_back(Diagnostic{
                    ErrCode::low_unsupported, import_pos_of(mods[i], mods[i].imports[k]), Span{0, 0},
                    std::format("循环模块导入（'{}' → '{}'）——模块导入必须有向无环",
                                mods[i].name, mods[j].name)});
                continue;
            }
            if (color[j] == 0) visit(j);
        }
        color[i] = 2;
        order.push_back(i);
    };
    for (std::size_t i = 0; i < mods.size(); ++i) {
        if (color[i] == 0) visit(i);
    }

    // 谁被别人 import 过：这些模块按"依赖模块"编译（导出全部顶层函数）。
    std::unordered_set<std::string> is_dependency{};
    for (const auto& m : mods) {
        for (const auto& imp : m.imports) {
            if (by_name.contains(imp)) is_dependency.insert(imp);
        }
    }

    // 4) 按拓扑序编译。每个模块的 import 表来自**已编译依赖**的 export 段。
    for (const auto idx : order) {
        auto& m = mods[idx];
        if (!m.source || !m.diagnostics.empty()) continue;
        std::vector<direct::ModuleInterface> tables{};
        tables.reserve(m.imports.size());
        bool tables_ready = true;
        for (const auto& imp : m.imports) {
            const auto it = by_name.find(imp);
            if (it == by_name.end()) {
                tables_ready = false;
                continue;
            }
            if (mods[it->second].wasm.empty()) {
                // 依赖自己就没编出来：根因诊断在它那里，依赖方不再叠加"没有导出"的噪声。
                tables_ready = false;
                continue;
            }
            direct::ModuleInterface mi{};
            mi.name = imp;
            for (const auto& e : mods[it->second].exports) {
                mi.exports.push_back(direct::ModuleExportSymbol{e.name, e.type});
            }
            tables.push_back(std::move(mi));
        }
        if (!tables_ready) continue;  // 诊断已在 import 扫描阶段给出

        CompileOptions co = opt;
        co.modules = &tables;
        co.export_all = opt.export_all || is_dependency.contains(m.name);
        co.stages = nullptr;  // 多模块不做逐阶段计时（--stats 仍走单文件路径）
        auto r = compile_text(std::string{m.source->text()}, m.path, co);
        m.used_direct = r.used_direct;
        m.direct_fallback = r.direct_fallback;
        m.has_main = r.has_main;
        if (r.source) m.source = r.source;
        for (auto& d : r.diagnostics) m.diagnostics.push_back(std::move(d));
        if (!r.ok()) continue;
        m.wasm = std::move(r.wasm);
        auto decoded = wasm::decode(m.wasm);
        if (!decoded) {
            m.diagnostics.push_back(Diagnostic{ErrCode::wasm_bad_section, SourcePos{}, Span{0, 0},
                                               std::format("内部错误：模块 '{}' 的产物无法解码：{}",
                                                           m.name, decoded.error().message)});
            continue;
        }
        m.exports = exports_of(*decoded);
        if (co.export_all && !m.used_direct) {
            // 依赖模块必须由直发路径编译：AST 路径（lower）本轮不产出跨模块导出表。
            // 不早说清楚的话，依赖方只会看到"模块 foo 没有导出 add"这种次生错误。
            m.diagnostics.push_back(Diagnostic{
                ErrCode::low_unsupported, SourcePos{}, Span{0, 0},
                std::format("依赖模块 '{}' 由 AST 路径编译（未走直发）；"
                            "跨模块导出目前只在直发子集内实现（标量函数）",
                            m.name)});
        }
    }

    // 5) 入口决议：**唯一**定义 main 的模块。多于一个 / 一个都没有都明确报错。
    //    `link_only` 模式没有入口概念（只验导入/导出是否对得上）。
    std::vector<std::size_t> mains{};
    for (std::size_t i = 0; i < mods.size(); ++i) {
        if (mods[i].has_main) mains.push_back(i);
    }
    std::size_t entry = kNoModule;
    if (!opt.link_only && !opt.module_only) {
        bool any_module_failed = false;
        for (const auto& m : mods) {
            if (!m.ok()) any_module_failed = true;
        }
        if (mains.empty()) {
            // 有模块没编出来时，"没有 main"只是次生现象，不叠加噪声。
            if (!mods.empty() && !any_module_failed) {
                mods.front().diagnostics.push_back(Diagnostic{
                    ErrCode::sema_bad_main, SourcePos{}, Span{0, 0},
                    "本次编译的模块里没有 main——多模块程序必须有一个入口"});
            }
        } else if (mains.size() > 1) {
            for (std::size_t k = 1; k < mains.size(); ++k) {
                mods[mains[k]].diagnostics.push_back(Diagnostic{
                    ErrCode::sema_bad_main, SourcePos{}, Span{0, 0},
                    std::format("模块 '{}' 也定义了 main——入口必须唯一（另一处在 '{}'）",
                                mods[mains[k]].name, mods[mains[0]].name)});
            }
        } else {
            entry = mains.front();
            mods[entry].is_entry = true;
            if (is_dependency.contains(mods[entry].name)) {
                mods[entry].diagnostics.push_back(Diagnostic{
                    ErrCode::sema_bad_main, SourcePos{}, Span{0, 0},
                    std::format("模块 '{}' 既被 import 又定义 main——依赖模块不能是入口",
                                mods[entry].name)});
            }
        }
    }

    // 6) 链接检查：每个模块的**脚本模块 import** 必须能在本次输入里找到同签名导出。
    //    主机导入（`cupel` / `cpp.*`）不在这里解析（那是 §9 宿主注册表的事）。
    for (auto& m : mods) {
        if (m.wasm.empty()) continue;
        auto decoded = wasm::decode(m.wasm);
        if (!decoded) continue;  // 上面的诊断已覆盖
        for (const auto& imp : decoded->imports) {
            if (imp.module == abi::kRuntimeModule || imp.module.starts_with("cpp.")) continue;
            const auto it = by_name.find(imp.module);
            const auto pos = import_pos_of(m, imp.module);
            if (it == by_name.end()) {
                m.diagnostics.push_back(Diagnostic{
                    ErrCode::link_missing_module, pos, Span{0, 0},
                    std::format("链接失败——模块 '{}' 的导入模块 '{}' 不在本次链接"
                                "的输入里（把 {}.cc2 或 {}.wasm 一起传给 cupelc）",
                                m.name, imp.module, imp.module, imp.module)});
                continue;
            }
            const auto& dep = mods[it->second];
            const ScriptModuleExport* found = nullptr;
            for (const auto& e : dep.exports) {
                if (e.name == imp.name) {
                    found = &e;
                    break;
                }
            }
            if (found == nullptr) {
                m.diagnostics.push_back(Diagnostic{
                    ErrCode::link_missing_export, pos, Span{0, 0},
                    std::format("链接失败——模块 '{}' 没有导出 '{}::{}'",
                                dep.name, imp.module, imp.name)});
                continue;
            }
            if (!(found->type == imp.type)) {
                m.diagnostics.push_back(Diagnostic{
                    ErrCode::link_signature_mismatch, pos, Span{0, 0},
                    std::format("链接失败——'{}::{}' 的签名不匹配（导入 {}，导出 {}）",
                                imp.module, imp.name, imp.type.to_string(),
                                found->type.to_string())});
            }
        }
    }

    // 7) 按拓扑序输出（依赖在前、入口在后），入口下标换算到新位置。
    std::vector<std::size_t> new_index(mods.size(), kNoModule);
    result.modules.reserve(order.size());
    for (std::size_t k = 0; k < order.size(); ++k) {
        new_index[order[k]] = k;
        result.modules.push_back(std::move(mods[order[k]]));
    }
    result.entry = entry == kNoModule ? kNoModule : new_index[entry];
    return result;
}

auto module_scalar_of(wasm::ValType t) -> std::optional<abi::Scalar> {
    switch (t) {
        case wasm::ValType::i32: return abi::Scalar::i32;
        case wasm::ValType::i64: return abi::Scalar::i64;
        case wasm::ValType::f64: return abi::Scalar::f64;
        default: return std::nullopt;
    }
}

void print_diagnostics(const std::vector<Diagnostic>& diags, const SourceFile& src) {    for (const auto& d : diags) {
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
