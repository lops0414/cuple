// cupel.wast.malformed —— `assert_malformed` 的判定策略（`tools/cupel-wast` 与单测共用）。
//
// 为什么单独一个模块：`.wast` 驱动里"判畸形"和"驱动没实现"是两种结论，混在一起就
// 没法给单测落点（`tools/` 禁止任何 `#include`，共用逻辑只能做成模块）。
//
// 本模块只放**与 WAT 子集编译器无关**的判定：
//   · binary 载体：字节直接交给 `wasm::decode`，拒绝 = pass、接受 = fail；
//   · quote 载体的文本层前置：注解提案（skip）、词法/s-expression 外壳（pass）。
// quote 的"编译 + 再 decode"阶段依赖驱动里的 WAT 子集编译器，留在 `tools/cupel-wast.cpp`。
module;

export module cupel.wast.malformed;

export import std;
export import cupel.wasm;
export import cupel.wast.driver;

export namespace cupel::wast {

/// `assert_malformed` 的判定结论。
enum class MalformedVerdict : std::uint8_t {
    pass,           ///< 期望失败，且确实失败 → 这条断言**通过**
    fail,           ///< 期望失败，但模块被接受了 → **实现缺陷**，必须暴露，不许塞回 skip
    skip,           ///< 无法判定（驱动没实现这种语法）→ 不计 pass/fail
    needs_compile,  ///< 文本层没判死：调用方还要"编译 + decode"才能定论
};

[[nodiscard]] inline auto verdict_name(MalformedVerdict v) noexcept -> std::string_view {
    switch (v) {
        case MalformedVerdict::pass: return "pass";
        case MalformedVerdict::fail: return "fail";
        case MalformedVerdict::skip: return "skip";
        case MalformedVerdict::needs_compile: return "needs_compile";
    }
    return "?";
}

struct MalformedJudgement {
    MalformedVerdict verdict{MalformedVerdict::skip};
    std::string reason{};
    /// 文本层解析出来的模块字段（含空 form 表示纯空白）。
    std::vector<Node> forms{};
};

/// 递归找注解（`(@id ...)`）：WAT 注解提案里的 token 以 `@` 开头。
[[nodiscard]] inline auto mentions_annotation(const Node& n) -> bool {
    if (n.kind == Node::Kind::atom && n.text.starts_with("@")) return true;
    for (const auto& it : n.items) {
        if (mentions_annotation(it)) return true;
    }
    return false;
}

/// binary 载体：`(module binary "\00asm" ...)` 已经解出来的字节。
///
/// 规范里这类模块必须在**解码期**失败。所以：
///   · `decode` 拒绝 → pass（期望失败，确实失败）；
///   · `decode` 接受 → fail（我们的解码器放过了畸形字节，这是实现缺陷）。
[[nodiscard]] inline auto judge_malformed_binary(std::span<const std::byte> bytes)
    -> MalformedJudgement {
    MalformedJudgement out{};
    auto decoded = wasm::decode(bytes);
    if (!decoded) {
        out.verdict = MalformedVerdict::pass;
        out.reason = "decode 拒绝了畸形字节序列";
        return out;
    }
    out.verdict = MalformedVerdict::fail;
    out.reason = std::format("decode 接受了畸形字节序列（{} 字节）", bytes.size());
    return out;
}

/// quote 载体的文本层前置判定（严格 token 分隔）。
///
///   1. 词法 / s-expression 外壳失败（括号未闭合、`(data"a")` 这种粘连 token）→ pass；
///   2. 用到注解提案（本驱动完全没实现）→ skip：无法区分"畸形注解"与"未实现的注解"；
///   3. 其余 → needs_compile，交给调用方按文本格式子集编译再 decode。
///
/// 注意顺序：先判外壳再判注解，`(@x))` 这类"多余的 )"属于我们**真的实现了**的规则，
/// 应当计 pass 而不是 skip。
///
/// 注意顺序：先判外壳再判注解，`(@x))` 这类"多余的 )"属于我们**真的实现了**的规则，
/// 应当计 pass 而不是 skip。
[[nodiscard]] inline auto precheck_malformed_quote(std::string_view text)
    -> MalformedJudgement {
    MalformedJudgement out{};
    std::string err;
    if (!parse_sexprs(text, out.forms, err, /*strict_tokens=*/true)) {
        out.verdict = MalformedVerdict::pass;
        out.reason = "文本层畸形：" + err;
        return out;
    }
    for (const auto& form : out.forms) {
        if (mentions_annotation(form)) {
            out.verdict = MalformedVerdict::skip;
            out.reason = "driver-unsupported: annotations 提案（@id 注解）";
            return out;
        }
    }
    out.verdict = MalformedVerdict::needs_compile;
    return out;
}

}  // namespace cupel::wast