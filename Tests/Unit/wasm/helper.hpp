// wasm 层测试公用小工具（工具头文件，不含任何标准库 include）。
// 使用前提：调用方已 import std; import cupel.core; import cupel.wasm;
#pragma once

namespace cupel_test {

namespace w = cupel::wasm;

/// 8 字节模块头：\0asm + 版本 1。
[[nodiscard]] inline auto wasm_header() -> std::vector<std::byte> {
    return {std::byte{0x00}, std::byte{0x61}, std::byte{0x73},
            std::byte{0x6D}, std::byte{0x01}, std::byte{0x00},
            std::byte{0x00}, std::byte{0x00}};
}

/// 构造"零导入、单函数"的模块，导出为 _start（无导入时函数索引必为 0）。
/// emit 接收 CodeBuilder&，只需发射指令体，end 由本函数补。
template <class F>
[[nodiscard]] auto single_func_module(std::vector<w::ValType> params,
                                      std::vector<w::ValType> results,
                                      std::vector<w::ValType> locals, F&& emit)
    -> std::vector<std::byte> {
    w::ModuleBuilder mb{};
    const auto f = mb.declare_func(w::FuncType{std::move(params), std::move(results)});
    w::CodeBuilder cb{};
    emit(cb);
    cb.end();
    mb.define_func(f, std::move(locals), std::move(cb).take());
    mb.add_export("_start", w::ExternKind::func, f);
    return mb.finish();
}

/// 同上，但多声明一个内存（测试载入/存储需要）。
template <class F>
[[nodiscard]] auto single_func_module_with_memory(std::vector<w::ValType> params,
                                                  std::vector<w::ValType> results,
                                                  std::vector<w::ValType> locals,
                                                  std::uint32_t pages, F&& emit)
    -> std::vector<std::byte> {
    w::ModuleBuilder mb{};
    mb.set_memory(pages, 0);
    const auto f = mb.declare_func(w::FuncType{std::move(params), std::move(results)});
    w::CodeBuilder cb{};
    emit(cb);
    cb.end();
    mb.define_func(f, std::move(locals), std::move(cb).take());
    mb.add_export("_start", w::ExternKind::func, f);
    return mb.finish();
}

/// 解码 + 断言成功（失败时把诊断塞进 check 里，便于定位）。
[[nodiscard]] inline auto expect_decode(const std::vector<std::byte>& bytes)
    -> std::optional<w::WasmModule> {
    auto m = w::decode(bytes);
    if (!m) {
        ::cupel::test::check(false, "decode 失败", __FILE__, __LINE__);
        return std::nullopt;
    }
    return std::optional<w::WasmModule>{std::move(*m)};
}

/// 取模块第一个本地函数的解码结果。
[[nodiscard]] inline auto first_func(const w::WasmModule& m) -> const w::Func* {
    return m.funcs.empty() ? nullptr : &m.funcs.front();
}

}  // namespace cupel_test
