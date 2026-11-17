// 降级（lowering）测试公用小工具（工具头文件，不含任何标准库 include）。
// 使用前提：调用方已 import std; import cupel.core/syntax/sema/lower/wasm;
#pragma once

namespace cupel_test {

/// 源码 → AST → 语义 → wasm 字节 → 解码后的模块。
struct Lowered {
    std::shared_ptr<cupel::syntax::Ast> ast{};
    cupel::sema::SemaResult sema{};
    std::vector<std::byte> wasm{};
    std::optional<cupel::wasm::WasmModule> module{};
    std::vector<cupel::Diagnostic> diagnostics{};

    explicit Lowered(std::string_view code) {
        auto parsed = cupel::syntax::parse(
            std::make_shared<cupel::SourceFile>(std::string{code}, "<test>"));
        ast = std::move(parsed.ast);
        diagnostics = std::move(parsed.diagnostics);
        if (!diagnostics.empty() || !ast) return;

        sema = cupel::sema::analyze(*ast, nullptr);
        for (const auto& d : sema.diagnostics) diagnostics.push_back(d);
        if (!diagnostics.empty()) return;

        auto lowered = cupel::lower::lower(*ast, sema);
        for (const auto& d : lowered.diagnostics) diagnostics.push_back(d);
        if (!diagnostics.empty()) return;
        wasm = std::move(lowered.wasm);

        auto m = cupel::wasm::decode(wasm);
        if (!m) {
            diagnostics.push_back(m.error());
            return;
        }
        module = std::optional<cupel::wasm::WasmModule>{std::move(*m)};
    }

    [[nodiscard]] auto ok() const -> bool { return diagnostics.empty(); }

    /// 模块里是否出现某条指令（任一函数）。
    [[nodiscard]] auto has_op(cupel::wasm::Op op) const -> bool {
        if (!module) return false;
        for (const auto& f : module->funcs) {
            for (const auto& ins : f.code) {
                if (ins.op == op) return true;
            }
        }
        return false;
    }

    /// 模块里某条指令出现的总次数。
    [[nodiscard]] auto count_op(cupel::wasm::Op op) const -> std::size_t {
        if (!module) return 0;
        std::size_t n = 0;
        for (const auto& f : module->funcs) {
            for (const auto& ins : f.code) {
                if (ins.op == op) ++n;
            }
        }
        return n;
    }

    [[nodiscard]] auto import_names() const -> std::vector<std::string> {
        std::vector<std::string> out{};
        if (!module) return out;
        for (const auto& imp : module->imports) out.push_back(imp.name);
        return out;
    }

    /// 数据段拼起来的内容（字符串池）。
    [[nodiscard]] auto data_bytes() const -> std::string {
        std::string out{};
        if (!module) return out;
        for (const auto& seg : module->data) {
            for (auto b : seg.bytes) out.push_back(static_cast<char>(b));
        }
        return out;
    }
};

}  // namespace cupel_test
