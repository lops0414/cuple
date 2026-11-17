// 语法测试公用小工具（工具头文件，不含任何标准库 include）。
// 使用前提：调用方已 import std; import cupel.core; import cupel.syntax;
#pragma once

namespace cupel_test {

/// 把一段源码解析成 AST，并保留诊断。
struct Parsed {
    cupel::syntax::ParseResult result;

    explicit Parsed(std::string_view code)
        : result(cupel::syntax::parse(
              std::make_shared<cupel::SourceFile>(std::string{code}, "<test>"))) {}

    [[nodiscard]] auto ast() const -> const cupel::syntax::Ast& { return *result.ast; }
    [[nodiscard]] auto ok() const -> bool { return result.ok(); }
    [[nodiscard]] auto diags() const -> const std::vector<cupel::Diagnostic>& {
        return result.diagnostics;
    }

    [[nodiscard]] auto nodes() const -> std::vector<cupel::syntax::NodeId> {
        return ast().children(ast().root());
    }

    /// 第 index 个顶层项（0 基）。
    [[nodiscard]] auto item(std::size_t index) const -> cupel::syntax::NodeId {
        auto top = nodes();
        return index < top.size() ? top[index] : cupel::syntax::kNoNode;
    }

    /// 第 index 个子节点。
    [[nodiscard]] auto child(cupel::syntax::NodeId id, std::size_t index) const
        -> cupel::syntax::NodeId {
        auto cs = ast().children(id);
        return index < cs.size() ? cs[index] : cupel::syntax::kNoNode;
    }

    [[nodiscard]] auto kind(cupel::syntax::NodeId id) const -> cupel::syntax::NodeKind {
        return ast().node(id).kind;
    }

    [[nodiscard]] auto op(cupel::syntax::NodeId id) const -> cupel::syntax::Op {
        return ast().node(id).op;
    }

    [[nodiscard]] auto int_value(cupel::syntax::NodeId id) const -> std::int64_t {
        return ast().int_at(ast().node(id).a);
    }

    [[nodiscard]] auto name(cupel::syntax::NodeId id) const -> std::string_view {
        return ast().name_text(ast().node(id).a);
    }

    /// 便捷：取第一个顶层函数的函数体块（最后一个子节点，前面都是参数）。
    [[nodiscard]] auto body_of_first_func() const -> cupel::syntax::NodeId {
        auto cs = ast().children(item(0));
        return cs.empty() ? cupel::syntax::kNoNode : cs.back();
    }
};

/// 只做词法。
inline auto lex_only(std::string_view code) -> cupel::syntax::TokenStream {
    return cupel::syntax::tokenize(std::make_shared<cupel::SourceFile>(std::string{code}, "<test>"));
}

}  // namespace cupel_test
