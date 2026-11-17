// 语义分析测试公用小工具（工具头文件，不含任何标准库 include）。
// 使用前提：调用方已 import std; import cupel.core; import cupel.syntax; import cupel.sema;
#pragma once

namespace cupel_test {

/// 解析 + 语义分析，AST 必须与结果一起持有（TypeId 指向 Ast 的类型表）。
struct Analyzed {
    std::shared_ptr<cupel::syntax::Ast> ast{};
    cupel::sema::SemaResult sema{};

    std::shared_ptr<cupel::SourceFile> src{};

    explicit Analyzed(std::string_view code) {
        src = std::make_shared<cupel::SourceFile>(std::string{code}, "<test>");
        auto parsed = cupel::syntax::parse(src);
        ast = std::move(parsed.ast);
        if (ast) sema = cupel::sema::analyze(*ast, src.get());
        // v0.1 有一部分"语义"检查发生在解析期（例如未知类型名无法构成 TypeRef），
        // 因此前端诊断必须把解析期与语义期合并，否则 ok() 会漏报真实的编译错误。
        if (!parsed.diagnostics.empty()) {
            std::vector<cupel::Diagnostic> all = std::move(parsed.diagnostics);
            for (auto& d : sema.diagnostics) all.push_back(std::move(d));
            sema.diagnostics = std::move(all);
        }
    }

    [[nodiscard]] auto diags() const -> const std::vector<cupel::Diagnostic>& {
        return sema.diagnostics;
    }
    [[nodiscard]] auto ok() const -> bool { return sema.diagnostics.empty(); }

    /// 诊断里是否出现某个错误码（不关心顺序）。
    [[nodiscard]] auto has(cupel::ErrCode code) const -> bool {
        for (const auto& d : sema.diagnostics) {
            if (d.code == code) return true;
        }
        return false;
    }

    /// 第一条诊断的错误码（空则返回 none）。
    [[nodiscard]] auto first_code() const -> cupel::ErrCode {
        return sema.diagnostics.empty() ? cupel::ErrCode::none : sema.diagnostics.front().code;
    }
};

}  // namespace cupel_test
