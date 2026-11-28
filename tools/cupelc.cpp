// cupelc —— 编译器 CLI（§1.3 AOT 编译通路）。
// 用法：cupelc <src.cpp2> [-o out.wasm] [--emit=wasm|wat|ast|tokens] [--check] [--stats]
// 产物是**标准 wasm 模块**：任何符合规范的校验器/反汇编器都应接受。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.syntax;
import cupel.wasm;
import cupel.driver;
import cupel.wasm;

namespace {

struct Options {
    std::string input{};
    std::string output{};
    std::string emit{"wasm"};
    bool check_only{false};
    bool stats{false};
    bool no_self_check{false};  // 基准/离线场景：跳过 decode+validate（CI 不变式仍默认开启）
    bool fast{false};           // 跳过产物自校验（F5 第一步）
    bool optimize{false};
    bool no_inline{false};      // `-O1` 默认开内联；这个开关关掉它（A/B 对比）
    std::uint32_t inline_max{12};
    std::string cache_dir{};
    std::uint32_t max_depth{65536};
    bool dump_pipeline{false};
    cupel::driver::Pipeline pipeline{cupel::driver::Pipeline::auto_fast};
};

void usage() {
    std::println("cupelc —— Cupel 编译器 v0.1.0（语法复刻 cppfront，字节码 1:1 对齐 wasm Core）");
    std::println("");
    std::println("用法：cupelc <src.cpp2> [选项]");
    std::println("");
    std::println("选项：");
    std::println("  -o <path>        输出文件（默认由输入名推导；--emit=ast/tokens 走 stdout）");
    std::println("  --emit=<kind>    wasm | wat | ast | tokens（默认 wasm）");
    std::println("  --check          只做语法/语义检查，不产出文件");
    std::println("  --stats          输出 AST 节点数、代码大小等统计");
    std::println("  --no-self-check  跳过产物 decode+validate（仅基准/离线；CI 默认开启）");
    std::println("  --fast           F5 第一步：跳过产物自校验（decode+validate），产物字节不变");
    std::println("  --opt / -O1      开启常量折叠/代数恒等式/死代码消除 + 函数内联（-O0 关闭）");
    std::println("  --no-inline      只关函数内联（保留其它 -O1 优化）");
    std::println("  --inline-max=N   允许内联的函数体指令数上限（默认 12）");
    std::println("  --cache=<dir>    按源码内容缓存 .wasm 产物（同输入直接复用）");
    std::println("  --dump-pipeline  打印本次实际走的编译器路径（pipeline=direct|ast）与回退原因");
    std::println("  --pipeline=direct 强制单遍直发（子集外报错，不回退）；ast 强制 AST 慢速路径");
    std::println("  --max-nesting=N  语法嵌套上限（默认 65536）");
    std::println("  -h, --help       显示本帮助");
}

/// 由输入路径推导输出名：foo.cpp2 → foo.wasm / foo.wat。
[[nodiscard]] auto derive_output(const std::string& input, std::string_view ext) -> std::string {
    auto slash = input.find_last_of("/\\");
    const auto dot = input.find_last_of('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
        return input.substr(0, dot) + std::string{ext};
    }
    return input + std::string{ext};
}

[[nodiscard]] auto write_binary(const std::string& path, std::span<const std::byte> bytes) -> bool {
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    if (!out) return false;
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    return static_cast<bool>(out);
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        }
        if (a == "--check") {
            opt.check_only = true;
            continue;
        }
        if (a == "--no-self-check") {
            opt.no_self_check = true;
            continue;
        }
        if (a == "--fast") {
            opt.fast = true;
            continue;
        }
        if (a == "--stats") {
            opt.stats = true;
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
            std::println("cupelc: --pipeline 只接受 direct|ast，收到 '{}'", a);
            return 2;
        }
        if (a == "--opt" || a == "-O1") {
            opt.optimize = true;
            continue;
        }
        if (a == "-O0") {
            opt.optimize = false;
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
                std::println("cupelc: --inline-max 需要一个非负整数，收到 '{}'", digits);
                return 2;
            }
            opt.inline_max = n;
            continue;
        }
        if (a.starts_with("--emit=")) {
            opt.emit = std::string{a.substr(7)};
            continue;
        }
        if (a.starts_with("--cache=")) {
            opt.cache_dir = std::string{a.substr(8)};
            continue;
        }
        if (a.starts_with("--max-nesting=")) {
            opt.max_depth = static_cast<std::uint32_t>(std::stoul(std::string{a.substr(14)}));
            continue;
        }
        if (a == "-o") {
            if (i + 1 < argc) opt.output = argv[++i];
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            opt.input = std::string{a};
            continue;
        }
        std::println("cupelc: 未知选项 '{}'（-h 查看帮助）", a);
        return 2;
    }

    if (opt.input.empty()) {
        usage();
        return 2;
    }
    if (opt.emit != "wasm" && opt.emit != "wat" && opt.emit != "ast" && opt.emit != "tokens") {
        std::println("cupelc: --emit={} 不支持（可选 wasm|wat|ast|tokens）", opt.emit);
        return 2;
    }

    // tokens / ast 两种发射不依赖后端：即使语义有错也应打印出来（调试用）。
    if (opt.emit == "tokens" || opt.emit == "ast") {
        auto text = cupel::driver::read_file(opt.input);
        if (!text) {
            std::println("cupelc: 无法读取输入文件 '{}'", opt.input);
            return 2;
        }
        auto src = std::make_shared<cupel::SourceFile>(std::move(*text), opt.input);
        if (opt.emit == "tokens") {
            auto ts = cupel::syntax::tokenize(src);
            std::print("{}", ts.dump());
        } else {
            cupel::syntax::ParseOptions popt{};
            popt.max_depth = opt.max_depth;
            auto parsed = cupel::syntax::parse(src, popt);
            if (parsed.ast) std::println("{}", parsed.ast->dump());
            if (!parsed.diagnostics.empty()) {
                cupel::driver::print_diagnostics(parsed.diagnostics, *src);
                return 1;
            }
        }
        return 0;
    }

    cupel::driver::CompileOptions copt{};
    cupel::driver::CompileOptions::StageNanos stages{};
    copt.stages = &stages;
    copt.self_check = !opt.no_self_check;
    copt.fast = opt.fast;
    copt.max_depth = opt.max_depth;
    copt.lower.fold_constants = opt.optimize;
    copt.inline_calls = opt.optimize && !opt.no_inline;
    copt.inline_max_instrs = opt.inline_max;
    copt.pipeline = opt.pipeline;
    const auto out_path =
        opt.output.empty() ? derive_output(opt.input, ".wasm") : opt.output;

    // --cache：单文件内容寻址缓存（不改变语义；只在 hit 时跳过 compile_file）。
    std::string cache_path{};
    if (!opt.cache_dir.empty() && opt.emit == "wasm") {
        const auto text = cupel::driver::read_file(opt.input);
        if (text) {
            std::uint64_t h = 1469598103934665603ull;
            const auto mix = [&h](std::string_view s) {
                for (unsigned char c : s) {
                    h ^= c;
                    h *= 1099511628211ull;
                }
            };
            mix(*text);
            mix(opt.optimize ? "O1" : "O0");
            // 缓存键必须包含内联开关与阈值：否则 `-O1` 与 `-O1 --no-inline` 会撞键，
            // 拿到对方的产物（缓存命中会跳过编译，产物静默不一致）。
            mix(opt.optimize && !opt.no_inline ? "I1" : "I0");
            mix(std::to_string(opt.inline_max));
            std::error_code ec{};
            std::filesystem::create_directories(opt.cache_dir, ec);
            cache_path = (std::filesystem::path{opt.cache_dir} /
                          std::format("{:016x}.wasm", h))
                             .string();
            if (std::filesystem::exists(cache_path, ec)) {
                std::ifstream in{cache_path, std::ios::binary};
                std::string bytes{std::istreambuf_iterator<char>{in},
                                  std::istreambuf_iterator<char>{}};
                std::vector<std::byte> raw(bytes.size());
                std::memcpy(raw.data(), bytes.data(), bytes.size());
                if (write_binary(out_path, raw)) {
                    std::println("cupelc: [cache] hit {}", cache_path);
                    std::println("cupelc: 已写入 {}（{} 字节，缓存命中）", out_path, raw.size());
                    return 0;
                }
            }
        }
    }

    auto result = cupel::driver::compile_file(opt.input, copt);

    if (opt.dump_pipeline) {
        std::println("pipeline={}", result.used_direct ? "direct" : "ast");
        if (result.used_direct) {
            if (result.ok()) std::println("direct: functions={}", result.direct_functions);
        } else if (!result.direct_fallback.empty()) {
            std::println("direct: fallback ({})", result.direct_fallback);
        } else if (!result.direct_skipped.empty()) {
            std::println("direct: skipped ({})", result.direct_skipped);
        }
    }

    if (!result.ok()) {
        cupel::driver::print_diagnostics(result.diagnostics, *result.source);
        std::println("cupelc: 编译失败（{} 条诊断）", result.diagnostics.size());
        return 1;
    }

    if (opt.check_only) {
        std::println("cupelc: '{}' 通过检查（{} 字节 wasm）", opt.input, result.wasm.size());
        return 0;
    }

    if (opt.emit == "wat") {
        auto decoded = cupel::wasm::decode(result.wasm);
        if (!decoded) {
            std::println("cupelc: 解码失败：{}", decoded.error().message);
            return 1;
        }
        auto text = cupel::wasm::disassemble(*decoded);
        if (opt.output.empty()) {
            std::print("{}", text);
        } else {
            std::ofstream out{opt.output, std::ios::binary | std::ios::trunc};
            out << text;
            if (!out) {
                std::println("cupelc: 无法写入 '{}'", opt.output);
                return 1;
            }
            std::println("cupelc: 已写入 {}（{} 字节）", opt.output, text.size());
        }
        return 0;
    }

    if (!write_binary(out_path, result.wasm)) {
        std::println("cupelc: 无法写入 '{}'", out_path);
        return 1;
    }
    if (!cache_path.empty()) (void)write_binary(cache_path, result.wasm);

    if (opt.stats) {
        auto decoded = cupel::wasm::decode(result.wasm);
        const auto nodes = result.ast ? result.ast->node_count() : 0;
        std::println("cupelc: AST 节点 {}，函数 {}，导入 {}，导出 {}", nodes,
                     decoded ? decoded->funcs.size() : 0,
                     decoded ? decoded->imports.size() : 0,
                     decoded ? decoded->exports.size() : 0);
        std::println("cupelc: {}", cupel::wasm::inline_stats_text(result.inline_stats));
        std::println(
            "cupelc: 阶段 direct={:.1f}ms lex={:.1f}ms parse={:.1f}ms sema={:.1f}ms lower={:.1f}ms "
            "check={:.1f}ms",
            static_cast<double>(stages.direct) / 1e6, static_cast<double>(stages.lex) / 1e6,
            static_cast<double>(stages.parse) / 1e6, static_cast<double>(stages.sema) / 1e6,
            static_cast<double>(stages.lower) / 1e6,
            static_cast<double>(stages.self_check) / 1e6);
    }
    std::println("cupelc: 已写入 {}（{} 字节）", out_path, result.wasm.size());
    return 0;
}
