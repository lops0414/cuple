// cupel-wat —— 反汇编器：读 .wasm，输出 wat 文本（§17.3 :disasm 分区的 CLI 外壳）。
// 用法：cupel-wat <file.wasm> [-o out.wat] [--check]
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.wasm;
import cupel.driver;

namespace {

void usage() {
    std::println("cupel-wat —— Cupel wasm 反汇编器 v0.1.0");
    std::println("");
    std::println("用法：cupel-wat <file.wasm> [-o out.wat] [--check]");
    std::println("");
    std::println("  --check   只解码 + 校验，不输出文本（合法则退出码 0）");
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::string input{};
    std::string output{};
    bool check_only{false};

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        }
        if (a == "--check") {
            check_only = true;
            continue;
        }
        if (a == "-o") {
            if (i + 1 < argc) output = argv[++i];
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            input = std::string{a};
            continue;
        }
        std::println("cupel-wat: 未知选项 '{}'", a);
        return 2;
    }
    if (input.empty()) {
        usage();
        return 2;
    }

    auto text = cupel::driver::read_file(input);
    if (!text) {
        std::println("cupel-wat: 无法读取 '{}'", input);
        return 2;
    }

    std::vector<std::byte> bytes(text->size());
    std::memcpy(bytes.data(), text->data(), text->size());

    auto decoded = cupel::wasm::decode(bytes);
    if (!decoded) {
        std::println("cupel-wat: 解码失败 {}：{}", cupel::to_code_string(decoded.error().code),
                     decoded.error().message);
        return 1;
    }
    if (auto st = cupel::wasm::validate(*decoded)) {
        std::println("cupel-wat: 校验失败 {}：{}", cupel::to_code_string(st->code), st->message);
        return 1;
    }
    if (check_only) {
        std::println("cupel-wat: '{}' 解码+校验通过（{} 字节，{} 函数）", input, bytes.size(),
                     decoded->funcs.size());
        return 0;
    }

    auto wat = cupel::wasm::disassemble(*decoded);
    if (output.empty()) {
        std::print("{}", wat);
    } else {
        std::ofstream out{output, std::ios::binary | std::ios::trunc};
        out << wat;
        if (!out) {
            std::println("cupel-wat: 无法写入 '{}'", output);
            return 1;
        }
        std::println("cupel-wat: 已写入 {}", output);
    }
    return 0;
}
