// cupel.core —— 域伞模块：只做分区转发，不承载实现（§17.2-4）。
// 分区结构：:types（基础类型与诊断）/ :leb128（变长整数）/ :sanitize（ASan 协议）。
export module cupel.core:types;

import std;

/// cupel 核心设施：基础整型别名、源码位置、诊断码、Result。
/// 规范依据：draft §17.2（一个功能域 = 一个模块）、§17.5（标准库一律 import std;）。
export namespace cupel {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
using i8 = std::int8_t;
using i16 = std::int16_t;
using i32 = std::int32_t;
using i64 = std::int64_t;
using f32 = float;
using f64 = double;

/// 源码中的绝对偏移区间 [begin, end)。
struct Span {
    u32 begin{};
    u32 end{};

    [[nodiscard]] constexpr auto length() const noexcept -> u32 { return end - begin; }
    [[nodiscard]] constexpr auto empty() const noexcept -> bool { return begin == end; }
    [[nodiscard]] constexpr auto merge(Span o) const noexcept -> Span {
        return Span{begin < o.begin ? begin : o.begin, end > o.end ? end : o.end};
    }
};

/// 人类可读位置（1 基）。offset 保留以便 IDE 跳转与二次换算。
struct SourcePos {
    u32 line{1};
    u32 col{1};
    u32 offset{};
};

/// 诊断码。编号规则：E_<域>_<四位>，域 ∈ LEX/SYN/SEMA/LOW/WASM/RT。
/// 一旦发布即视为契约：测试用例断言错误码，改号等于破坏兼容（§18.2）。
enum class ErrCode : u32 {
    none = 0,

    // —— 词法（LEX）——
    lex_illegal_char = 1,        // E_LEX_0001 源码中出现非法字符
    lex_number_overflow = 2,     // E_LEX_0002 数值字面量超出类型范围
    lex_unterminated_string = 3, // E_LEX_0003 字符串未闭合
    lex_bad_escape = 4,          // E_LEX_0004 未知转义序列
    lex_bad_number = 5,          // E_LEX_0005 数字格式非法（如 0x 后无数字）
    lex_unterminated_comment = 6, // E_LEX_0006 块注释未闭合

    // —— 语法（SYN）——
    syn_unexpected_token = 100,  // E_SYN_0100 意外的 token
    syn_expected_token = 101,    // E_SYN_0101 缺少期望的 token
    syn_nesting_too_deep = 102,  // E_SYN_0102 嵌套深度超限
    syn_parse_budget = 103,      // E_SYN_0103 解析内存预算耗尽
    syn_invalid_decl = 104,      // E_SYN_0104 声明形态非法
    syn_unexpected_eof = 105,    // E_SYN_0105 输入意外结束
    syn_bad_assignment_target = 106, // E_SYN_0106 赋值左值非法
    syn_bad_parameter = 107,     // E_SYN_0107 参数修饰符/参数形态非法

    // —— 语义（SEMA）——
    sema_unknown_identifier = 200,   // E_SEMA_0200 未声明的标识符
    sema_type_mismatch = 201,        // E_SEMA_0201 类型不匹配
    sema_arity_mismatch = 202,       // E_SEMA_0202 实参个数不符
    sema_call_non_function = 203,    // E_SEMA_0203 调用目标不可调用
    sema_duplicate_symbol = 204,     // E_SEMA_0204 同作用域重复声明
    sema_inout_const = 205,          // E_SEMA_0205 inout 参数不能绑定到常量/字面量
    sema_unsafe_required = 206,      // E_SEMA_0206 该操作只能在 unsafe 块内进行
    sema_void_misuse = 207,          // E_SEMA_0207 void 表达式被当作值使用
    sema_missing_return = 208,       // E_SEMA_0208 非 void 函数缺少返回值
    sema_bad_main = 209,             // E_SEMA_0209 main 签名不符合约定
    // —— 闭包捕获（§2.9；v0.1 取舍见 docs/deviations.md）——
    sema_closure_capture_type = 210,  // E_SEMA_0210 捕获值的类型暂不支持（仅标量/字符串句柄）
    sema_closure_capture_write = 211, // E_SEMA_0211 捕获变量是创建时的只读快照，不能赋值
    sema_closure_context = 212,       // E_SEMA_0212 捕获闭包不能用于该上下文（直接调用/sort/线程/回调）
    sema_concept_unsatisfied = 213,   // E_SEMA_0213 实参类型不满足 concept 约束（实例化点拒绝）

    // —— 下层/编码（LOW / WASM）——
    low_unsupported = 300,           // E_LOW_0300 该构造在 v0.1 子集中尚未实现
    wasm_magic_mismatch = 301,       // E_WASM_0301 魔数/版本不符
    wasm_bad_section = 302,          // E_WASM_0302 section 顺序/长度非法
    wasm_bad_opcode = 303,           // E_WASM_0303 未知 opcode
    wasm_validate_failed = 304,      // E_WASM_0304 类型栈校验失败
    wasm_truncated = 305,            // E_WASM_0305 字节流截断

    // —— 运行时（RT）——
    rt_trap = 400,                   // E_RT_0400 通用 trap
    rt_div_by_zero = 401,            // E_RT_0401 整数除零
    rt_oob = 402,                    // E_RT_0402 线性内存越界
    rt_stack_overflow = 403,         // E_RT_0403 调用栈溢出
    rt_missing_import = 404,         // E_RT_0404 导入函数未提供实现
    rt_bad_handle = 405,             // E_RT_0405 句柄 generation 过期
    rt_script_io = 406,              // E_RT_0406 脚本文件打不开（宿主调 run_file）
    rt_thread_already_joined = 407,  // E_RT_0407 重复 join（§6.9）
    rt_thread_cancelled = 408,       // E_RT_0408 线程在取消检查点上被协作式取消（§6.9）
    rt_static_recursion = 409,       // E_RT_0409 同一执行体重入自己的 static 初值求值（§22.3.1 第 6 条）

    // —— 链接（LINK）：模块装不进去，不是脚本运行得不对 ——
    // 与 RT 分开的原因：LINK 发生在"还没有开始执行"的时刻，调用方该做的是
    // 补齐注册项（宿主代码问题），而不是改脚本（§9.4）。
    link_missing_host = 500,         // E_LINK_0500 脚本 import 的宿主模块/符号未注册
    link_missing_module = 501,       // E_LINK_0501 脚本模块（另一个 .cc2/.wasm）不在输入集合里
    link_missing_export = 502,       // E_LINK_0502 模块在，但没有该导出符号
    link_signature_mismatch = 503,   // E_LINK_0503 导入与导出的 FuncType 不一致
    link_module_undeclared = 504,    // E_LINK_0504 源码缺 `module <名字>;` 声明
};

/// 脚本侧 `std::error` 的稳定错误码（§10 错误模型 / §23.5）。
///
/// 与上面的 `ErrCode` **刻意分两套编号**：
/// - `ErrCode` 是**编译器/VM 诊断**的码，`docs/reference/errors.md` 与
///   `tools/ci/check_error_codes.py` 对其做双向一致性门禁；
/// - `ScriptErrCode` 是**脚本可读**的契约（`e.code()` 的返回值），只由语言运行时
///   在构造 `std::error` 时写入，用户自己给的码不受这套编号约束（任意 i64）。
///
/// 一旦发布即视为契约：改号等于破坏脚本兼容（与 §18.2 同一条规则）。
enum class ScriptErrCode : std::int64_t {
    user = 0,     ///< 用户 `throw std::error{...}` / 只给 message 的旧形态
    bounds = 1,   ///< `--checked-bounds` 插桩的越界（分类 "bounds"）
    runtime = 2,  ///< 运行时/宿主产生的错误（分类 "runtime"）
    io = 3,       ///< 宿主 IO 失败（分类 "io"）
    parse = 4,    ///< 解析/转换失败（分类 "parse"）
};

/// `ScriptErrCode` 的分类字符串（`std::error.category()` 的默认取值）。
/// 分类是**稳定小写标识符**，不是人类可读消息；消息在 `message()` 里。
[[nodiscard]] constexpr auto error_category_of(ScriptErrCode c) noexcept -> std::string_view {
    switch (c) {
        case ScriptErrCode::user: return "user";
        case ScriptErrCode::bounds: return "bounds";
        case ScriptErrCode::runtime: return "runtime";
        case ScriptErrCode::io: return "io";
        case ScriptErrCode::parse: return "parse";
    }
    return "runtime";
}

/// 稳定的错误码文本（"E_LEX_0001"），供 CLI、日志与测试断言使用。
[[nodiscard]] auto to_code_string(ErrCode c) noexcept -> std::string_view;

/// 人类可读的一句话说明（中文）。
[[nodiscard]] auto describe(ErrCode c) noexcept -> std::string_view;

/// 一条诊断。位置精确到行列，是"负向测试断言位置"的基础（§18.2）。
struct Diagnostic {
    ErrCode code{ErrCode::none};
    SourcePos pos{};
    Span span{};
    std::string message{};

    [[nodiscard]] auto format() const -> std::string {
        std::string out;
        out.reserve(message.size() + 48);
        out += to_code_string(code);
        out += ": ";
        out += message;
        out += " (";
        out += std::to_string(pos.line);
        out += ':';
        out += std::to_string(pos.col);
        out += ')';
        return out;
    }
};

/// 全链路返回类型：成功给值，失败给诊断。禁止异常穿越模块边界（§17.6）。
template <class T>
using Result = std::expected<T, Diagnostic>;

using Status = std::optional<Diagnostic>;

template <class T>
[[nodiscard]] auto fail(ErrCode code, SourcePos pos, std::string msg) -> Result<T> {
    return std::unexpected(Diagnostic{code, pos, Span{pos.offset, pos.offset}, std::move(msg)});
}

[[nodiscard]] inline auto failure(ErrCode code, SourcePos pos, std::string msg) -> Status {
    return Diagnostic{code, pos, Span{pos.offset, pos.offset}, std::move(msg)};
}

/// 源码文件：拥有文本，并提供 offset → (line, col) 的 O(log n) 换算。
class SourceFile {
public:
    SourceFile() = default;
    explicit SourceFile(std::string text, std::string path = "<input>")
        : text_(std::move(text)), path_(std::move(path)) {
        rebuild_line_index();
    }

    [[nodiscard]] auto text() const noexcept -> std::string_view { return text_; }
    [[nodiscard]] auto path() const noexcept -> std::string_view { return path_; }
    [[nodiscard]] auto size() const noexcept -> u32 { return static_cast<u32>(text_.size()); }
    [[nodiscard]] auto line_count() const noexcept -> u32 {
        return static_cast<u32>(line_starts_.size());
    }

    /// 位置换算。offset 越界时夹到文本末尾（诊断不允许因为坏位置而崩）。
    [[nodiscard]] auto pos_of(u32 offset) const noexcept -> SourcePos {
        if (text_.empty()) return SourcePos{1, 1, 0};
        if (offset > text_.size()) offset = static_cast<u32>(text_.size());
        auto it = std::upper_bound(line_starts_.begin(), line_starts_.end(), offset);
        auto idx = static_cast<u32>(std::distance(line_starts_.begin(), it));
        if (idx == 0) idx = 1;
        const u32 line_start = line_starts_[idx - 1];
        return SourcePos{idx, offset - line_start + 1, offset};
    }

    /// 取某一行（不含换行符），用于诊断回显。
    [[nodiscard]] auto line_text(u32 line) const -> std::string_view {
        if (line == 0 || line > line_starts_.size()) return {};
        const u32 b = line_starts_[line - 1];
        u32 e = (line < line_starts_.size()) ? line_starts_[line] : size();
        while (e > b && (text_[e - 1] == '\n' || text_[e - 1] == '\r')) --e;
        return std::string_view{text_}.substr(b, e - b);
    }

    [[nodiscard]] auto byte_at(u32 offset) const noexcept -> char {
        return offset < text_.size() ? text_[offset] : '\0';
    }

private:
    void rebuild_line_index() {
        line_starts_.clear();
        line_starts_.push_back(0);
        for (u32 i = 0; i < text_.size(); ++i) {
            if (text_[i] == '\n') line_starts_.push_back(i + 1);
        }
    }

    std::string text_{};
    std::string path_{};
    std::vector<u32> line_starts_{0};
};

/// 把 UTF-8 文本切成行（供 CLI 与文档抽取使用）。
[[nodiscard]] inline auto split_lines(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> out;
    std::size_t pos = 0;
    while (pos <= text.size()) {
        auto nl = text.find('\n', pos);
        if (nl == std::string_view::npos) {
            if (pos < text.size()) out.push_back(text.substr(pos));
            break;
        }
        auto line = text.substr(pos, nl - pos);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        out.push_back(line);
        pos = nl + 1;
    }
    return out;
}

/// 4 空格缩进到指定深度（生成 wat / 诊断时用）。
[[nodiscard]] inline auto indent(int depth) -> std::string {
    return std::string(static_cast<std::size_t>(depth > 0 ? depth * 4 : 0), ' ');
}

}  // namespace cupel

export namespace cupel {

auto to_code_string(ErrCode c) noexcept -> std::string_view {
    switch (c) {
        case ErrCode::none: return "E_NONE";
        case ErrCode::lex_illegal_char: return "E_LEX_0001";
        case ErrCode::lex_number_overflow: return "E_LEX_0002";
        case ErrCode::lex_unterminated_string: return "E_LEX_0003";
        case ErrCode::lex_bad_escape: return "E_LEX_0004";
        case ErrCode::lex_bad_number: return "E_LEX_0005";
        case ErrCode::lex_unterminated_comment: return "E_LEX_0006";
        case ErrCode::syn_unexpected_token: return "E_SYN_0100";
        case ErrCode::syn_expected_token: return "E_SYN_0101";
        case ErrCode::syn_nesting_too_deep: return "E_SYN_0102";
        case ErrCode::syn_parse_budget: return "E_SYN_0103";
        case ErrCode::syn_invalid_decl: return "E_SYN_0104";
        case ErrCode::syn_unexpected_eof: return "E_SYN_0105";
        case ErrCode::syn_bad_assignment_target: return "E_SYN_0106";
        case ErrCode::syn_bad_parameter: return "E_SYN_0107";
        case ErrCode::sema_unknown_identifier: return "E_SEMA_0200";
        case ErrCode::sema_type_mismatch: return "E_SEMA_0201";
        case ErrCode::sema_arity_mismatch: return "E_SEMA_0202";
        case ErrCode::sema_call_non_function: return "E_SEMA_0203";
        case ErrCode::sema_duplicate_symbol: return "E_SEMA_0204";
        case ErrCode::sema_inout_const: return "E_SEMA_0205";
        case ErrCode::sema_unsafe_required: return "E_SEMA_0206";
        case ErrCode::sema_void_misuse: return "E_SEMA_0207";
        case ErrCode::sema_missing_return: return "E_SEMA_0208";
        case ErrCode::sema_bad_main: return "E_SEMA_0209";
        case ErrCode::sema_closure_capture_type: return "E_SEMA_0210";
        case ErrCode::sema_closure_capture_write: return "E_SEMA_0211";
        case ErrCode::sema_closure_context: return "E_SEMA_0212";
        case ErrCode::sema_concept_unsatisfied: return "E_SEMA_0213";
        case ErrCode::low_unsupported: return "E_LOW_0300";
        case ErrCode::wasm_magic_mismatch: return "E_WASM_0301";
        case ErrCode::wasm_bad_section: return "E_WASM_0302";
        case ErrCode::wasm_bad_opcode: return "E_WASM_0303";
        case ErrCode::wasm_validate_failed: return "E_WASM_0304";
        case ErrCode::wasm_truncated: return "E_WASM_0305";
        case ErrCode::rt_trap: return "E_RT_0400";
        case ErrCode::rt_div_by_zero: return "E_RT_0401";
        case ErrCode::rt_oob: return "E_RT_0402";
        case ErrCode::rt_stack_overflow: return "E_RT_0403";
        case ErrCode::rt_missing_import: return "E_RT_0404";
        case ErrCode::rt_bad_handle: return "E_RT_0405";
        case ErrCode::rt_thread_already_joined: return "E_RT_0407";
        case ErrCode::rt_thread_cancelled: return "E_RT_0408";
        case ErrCode::rt_static_recursion: return "E_RT_0409";
        case ErrCode::rt_script_io: return "E_RT_0406";
        case ErrCode::link_missing_host: return "E_LINK_0500";
        case ErrCode::link_missing_module: return "E_LINK_0501";
        case ErrCode::link_missing_export: return "E_LINK_0502";
        case ErrCode::link_signature_mismatch: return "E_LINK_0503";
        case ErrCode::link_module_undeclared: return "E_LINK_0504";
    }
    return "E_UNKNOWN";
}

auto describe(ErrCode c) noexcept -> std::string_view {
    switch (c) {
        case ErrCode::none: return "无错误";
        case ErrCode::lex_illegal_char: return "源码中出现非法字符";
        case ErrCode::lex_number_overflow: return "数值字面量溢出";
        case ErrCode::lex_unterminated_string: return "字符串字面量未闭合";
        case ErrCode::lex_bad_escape: return "未知的转义序列";
        case ErrCode::lex_bad_number: return "数字字面量格式非法";
        case ErrCode::lex_unterminated_comment: return "块注释未闭合";
        case ErrCode::syn_unexpected_token: return "意外的记号";
        case ErrCode::syn_expected_token: return "缺少期望的记号";
        case ErrCode::syn_nesting_too_deep: return "语法嵌套层数超过预算";
        case ErrCode::syn_parse_budget: return "解析内存预算耗尽";
        case ErrCode::syn_invalid_decl: return "声明形态非法";
        case ErrCode::syn_unexpected_eof: return "输入意外结束";
        case ErrCode::syn_bad_assignment_target: return "赋值左侧不是可赋值目标";
        case ErrCode::syn_bad_parameter: return "参数修饰符或参数形态非法";
        case ErrCode::sema_unknown_identifier: return "引用了未声明的标识符";
        case ErrCode::sema_type_mismatch: return "类型不匹配";
        case ErrCode::sema_arity_mismatch: return "实参个数与形参不符";
        case ErrCode::sema_call_non_function: return "调用目标不是函数";
        case ErrCode::sema_duplicate_symbol: return "同作用域内重复声明";
        case ErrCode::sema_inout_const: return "inout 参数不能绑定到常量或字面量";
        case ErrCode::sema_unsafe_required: return "该操作必须写在 unsafe 块内";
        case ErrCode::sema_void_misuse: return "void 表达式不能当作值使用";
        case ErrCode::sema_missing_return: return "非 void 函数缺少返回值";
        case ErrCode::sema_bad_main: return "main 的签名不符合约定";
        case ErrCode::sema_closure_capture_type:
            return "闭包只能捕获标量/字符串句柄（用户类型与容器在 v0.1 未支持）";
        case ErrCode::sema_closure_capture_write: return "闭包捕获的是创建时的值快照，不能赋值";
        case ErrCode::sema_closure_context: return "带捕获的闭包不能用于该上下文";
        case ErrCode::sema_concept_unsatisfied: return "类型实参不满足 concept 约束";
        case ErrCode::low_unsupported: return "该语言构造在 v0.1 子集中尚未实现";
        case ErrCode::wasm_magic_mismatch: return "wasm 魔数或版本不符";
        case ErrCode::wasm_bad_section: return "wasm section 顺序或长度非法";
        case ErrCode::wasm_bad_opcode: return "未知的 wasm opcode";
        case ErrCode::wasm_validate_failed: return "wasm 类型栈校验失败";
        case ErrCode::wasm_truncated: return "字节流意外截断";
        case ErrCode::rt_trap: return "运行时 trap";
        case ErrCode::rt_div_by_zero: return "整数除以零";
        case ErrCode::rt_oob: return "线性内存访问越界";
        case ErrCode::rt_stack_overflow: return "调用栈溢出";
        case ErrCode::rt_missing_import: return "导入函数没有对应实现";
        case ErrCode::rt_bad_handle: return "句柄 generation 已过期";
        case ErrCode::rt_thread_already_joined: return "线程已经 join 过";
        case ErrCode::rt_thread_cancelled: return "线程已被协作式取消";
        case ErrCode::rt_static_recursion: return "static 局部递归初始化";
        case ErrCode::rt_script_io: return "脚本文件打不开";
        case ErrCode::link_missing_host: return "脚本要求宿主提供该导入，但注册表里没有";
        case ErrCode::link_missing_module: return "脚本模块不在本次链接的输入集合里";
        case ErrCode::link_missing_export: return "脚本模块存在，但没有导出该符号";
        case ErrCode::link_signature_mismatch: return "导入符号与导出符号的类型签名不一致";
        case ErrCode::link_module_undeclared: return "源码缺少 `module <名字>;` 声明";
    }
    return "未知错误";
}

}  // namespace cupel
