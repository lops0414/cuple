// cupelc —— 编译器 CLI（§1.3 AOT 编译通路）。
// 用法：cupelc <src.cc2...> [-o out.wasm] [--emit=wasm|wat|ast|tokens] [--check] [--stats]
//       cupelc --link <a.wasm> <b.wasm>   只做导入表/导出表链接检查
//       cupelc a.cc2 foo.cc2 --run        编译 + 运行时链接 + 执行入口 main
// 产物是**标准 wasm 模块**：任何符合规范的校验器/反汇编器都应接受。
//
// 多模块（§8：模块系统映射 wasm import/export section）：
//   模块名 = 源文件主干（foo.cc2 → foo）；`import foo;` 之后 `foo::bar(...)` 发一条
//   wasm import `(module "foo", field "bar")`。被 import 的模块按"依赖模块"编译，导出全部
//   顶层自由函数；链接检查在编译期完成（模块缺失/符号缺失/签名不匹配都有码 + 位置）。
//   产物不焊成一个大模块：每个模块是独立实例（各有线性内存），运行期由
//   `cupel::run_linked` 绑定（初稿 §8 的"运行时链接器"）。`--run` 就是这条通路的观测口。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.syntax;
import cupel.wasm;
import cupel.driver;
import cupel.host;

namespace {

struct Options {
    std::vector<std::string> inputs{};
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
    bool run{false};         // 编译 + 运行时链接 + 执行（多模块的"能跑到正确输出"验收口）
    bool link_only{false};   // 只做链接检查（输入可以是 .wasm 产物）
    bool export_all{false};  // 以模块身份编译：导出全部顶层自由函数
    cupel::driver::Pipeline pipeline{cupel::driver::Pipeline::auto_fast};
};

void usage() {
    std::println("cupelc —— Cupel 编译器 v0.1.0（语法复刻 cppfront，字节码 1:1 对齐 wasm Core）");
    std::println("");
    std::println("用法：cupelc <src.cc2...> [选项]");
    std::println("");
    std::println("选项：");
    std::println("  -o <path>        输出文件（默认由入口输入名推导；--emit=ast/tokens 走 stdout）");
    std::println("  --emit=<kind>    wasm | wat | ast | tokens（默认 wasm）");
    std::println("  --check          只做语法/语义/链接检查，不产出文件");
    std::println("  --stats          输出 AST 节点数、代码大小、模块导入/导出等统计");
    std::println("  --no-self-check  跳过产物 decode+validate（仅基准/离线；CI 默认开启）");
    std::println("  --fast           F5 第一步：跳过产物自校验（decode+validate），产物字节不变");
    std::println("  --opt / -O1      开启常量折叠/代数恒等式/死代码消除 + 函数内联（-O0 关闭）");
    std::println("  --no-inline      只关函数内联（保留其它 -O1 优化）");
    std::println("  --inline-max=N   允许内联的函数体指令数上限（默认 12）");
    std::println("  --cache=<dir>    按源码内容缓存 .wasm 产物（同输入直接复用；仅单文件）");
    std::println("  --dump-pipeline  打印本次实际走的编译器路径（pipeline=direct|ast）与回退原因");
    std::println("  --pipeline=direct 强制单遍直发（子集外报错，不回退）；ast 强制 AST 慢速路径");
    std::println("  --max-nesting=N  语法嵌套上限（默认 65536）");
    std::println("  --export-all     以模块身份编译：导出全部顶层自由函数（供别的模块 import）");
    std::println("  --link           只做链接检查：输入的 .wasm 的导入表必须能被导出表解析");
    std::println("  --run            编译 + 运行时链接 + 执行入口 main（输出走 stdout）");
    std::println("  -h, --help       显示本帮助");
    std::println("");
    std::println("多模块：cupelc app.cc2 math.cc2 -o app.wasm   （模块名 = 源文件主干 math）");
    std::println("        cupelc app.cc2 math.cc2 --run         （运行时链接并执行）");
    std::println("        cupelc --link app.wasm math.wasm      （只验导入/导出表）");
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
        if (a == "--run") {
            opt.run = true;
            continue;
        }
        if (a == "--link") {
            opt.link_only = true;
            continue;
        }
        if (a == "--export-all") {
            opt.export_all = true;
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
            opt.inputs.emplace_back(a);
            continue;
        }
        std::println("cupelc: 未知选项 '{}'（-h 查看帮助）", a);
        return 2;
    }

    if (opt.inputs.empty()) {
        usage();
        return 2;
    }
    if (opt.emit != "wasm" && opt.emit != "wat" && opt.emit != "ast" && opt.emit != "tokens") {
        std::println("cupelc: --emit={} 不支持（可选 wasm|wat|ast|tokens）", opt.emit);
        return 2;
    }
    if (opt.inputs.size() > 1 && (opt.emit == "ast" || opt.emit == "tokens")) {
        std::println("cupelc: --emit={} 只支持单文件输入（多模块请用 --emit=wasm|wat）", opt.emit);
        return 2;
    }
    if (opt.link_only && opt.emit != "wasm") {
        std::println("cupelc: --link 不接受 --emit（它只做检查，不产出）");
        return 2;
    }

    // tokens / ast 两种发射不依赖后端：即使语义有错也应打印出来（调试用）。
    if (opt.emit == "tokens" || opt.emit == "ast") {
        const auto& input = opt.inputs.front();
        auto text = cupel::driver::read_file(input);
        if (!text) {
            std::println("cupelc: 无法读取输入文件 '{}'", input);
            return 2;
        }
        auto src = std::make_shared<cupel::SourceFile>(std::move(*text), input);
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

    // —— 多模块 / 显式模块身份 / 运行时链接：走 compile_program ——
    // 单文件 + 既没有 --run/--link/--export-all 时仍走原来的 compile_file 路径：
    // 那条路的产物字节、缓存键与统计输出都有既有契约（CLI 用例、golden），不能动。
    const bool multi = opt.inputs.size() > 1 || opt.run || opt.link_only || opt.export_all;
    if (multi && !opt.cache_dir.empty()) {
        std::println("cupelc: --cache 只支持单文件编译（多模块的缓存键还包含依赖导出表）");
        return 2;
    }
    if (multi) {
        cupel::driver::CompileOptions mc{};
        mc.link_only = opt.link_only;
        mc.export_all = opt.export_all;
        // 单文件 + --export-all = "编一个模块"：没有 main 是合法形态，产物就是导出表。
        mc.module_only = opt.export_all && opt.inputs.size() == 1;
        mc.self_check = !opt.no_self_check;
        mc.fast = opt.fast;
        mc.max_depth = opt.max_depth;
        mc.lower.fold_constants = opt.optimize;
        mc.inline_calls = opt.optimize && !opt.no_inline;
        mc.inline_max_instrs = opt.inline_max;
        mc.pipeline = opt.pipeline;
        auto program = cupel::driver::compile_program(opt.inputs, mc);

        std::size_t ndiag = program.diagnostics.size();
        for (const auto& d : program.diagnostics) {
            std::println(std::cerr, "cupelc: {} {}", cupel::to_code_string(d.code), d.message);
        }
        for (const auto& m : program.modules) {
            ndiag += m.diagnostics.size();
            if (m.source) {
                cupel::driver::print_diagnostics(m.diagnostics, *m.source);
            } else {
                // `.wasm` 输入没有源码行；只打文件 + 位置（链接检查模式）。
                for (const auto& d : m.diagnostics) {
                    std::println(std::cerr, "{}:{}:{}: {} {}", m.path, d.pos.line, d.pos.col,
                                 cupel::to_code_string(d.code), d.message);
                }
            }
        }
        if (!program.ok()) {
            std::println(std::cerr, "cupelc: 编译/链接失败（{} 条诊断）", ndiag);
            return 1;
        }
        if (opt.check_only || opt.link_only) {
            std::size_t nscript = 0;
            std::size_t nmodule = 0;
            for (const auto& m : program.modules) {
                std::vector<std::string> seen{};
                if (auto decoded = cupel::wasm::decode(m.wasm)) {
                    for (const auto& imp : decoded->imports) {
                        if (imp.module == "cupel" || imp.module.starts_with("cpp.")) continue;
                        ++nscript;
                        bool dup = false;
                        for (const auto& s : seen) {
                            if (s == imp.module) dup = true;
                        }
                        if (!dup) {
                            seen.push_back(imp.module);
                            ++nmodule;
                        }
                    }
                }
            }
            std::println("cupelc: {} 个模块通过{}检查（{} 个脚本模块 / {} 条导入符号已解析）",
                         program.modules.size(), opt.link_only ? "链接" : "编译+链接", nmodule,
                         nscript);
            for (const auto& m : program.modules) {
                std::size_t n = 0;
                if (auto decoded = cupel::wasm::decode(m.wasm)) {
                    for (const auto& imp : decoded->imports) {
                        if (imp.module == "cupel" || imp.module.starts_with("cpp.")) continue;
                        ++n;
                    }
                }
                std::println("  {}（{}）：导出 {} 个，脚本模块导入符号 {} 条", m.name, m.path,
                             m.exports.size(), n);
            }
            return 0;
        }
        if (opt.run) {
            auto r = cupel::run_linked(program);
            if (!r) {
                std::println(std::cerr, "cupelc: 运行时链接/执行失败：{} {}",
                             cupel::to_code_string(r.error().code), r.error().message);
                return 1;
            }
            std::print("{}", r->output);
            return static_cast<int>(r->code);
        }
        // 模块构建（--export-all 单文件）没有入口：产物就是那个模块本身。
        const std::size_t entry_index =
            program.entry != cupel::driver::kNoModule
                ? program.entry
                : (mc.module_only && program.modules.size() == 1 ? 0 : cupel::driver::kNoModule);
        if (entry_index == cupel::driver::kNoModule) {
            std::println(std::cerr, "cupelc: 没有入口模块（没有定义 main 的输入）");
            return 1;
        }
        const auto& entry = program.modules[entry_index];
        const auto out_path =
            opt.output.empty() ? derive_output(entry.path, ".wasm") : opt.output;
        if (opt.emit == "wat") {
            if (opt.output.empty() && program.modules.size() > 1) {
                // 多模块 + stdout：按模块打 wat（每段带模块名注释），import/export 段可见。
                for (const auto& m : program.modules) {
                    auto decoded = cupel::wasm::decode(m.wasm);
                    if (!decoded) continue;
                    std::println(";; ===== module {} ({}) =====", m.name, m.path);
                    std::print("{}", cupel::wasm::disassemble(*decoded));
                }
                return 0;
            }
            auto decoded = cupel::wasm::decode(entry.wasm);
            if (!decoded) {
                std::println("cupelc: 解码失败：{}", decoded.error().message);
                return 1;
            }
            auto text = cupel::wasm::disassemble(*decoded);
            std::ofstream out{out_path, std::ios::binary | std::ios::trunc};
            out << text;
            if (!out) {
                std::println("cupelc: 无法写入 '{}'", out_path);
                return 1;
            }
            std::println("cupelc: 已写入 {}（{} 字节）", out_path, text.size());
            return 0;
        }
        if (!write_binary(out_path, entry.wasm)) {
            std::println("cupelc: 无法写入 '{}'", out_path);
            return 1;
        }
        // 模块表是可观测的：谁导出了什么、入口导入了谁，一行一个模块。
        for (const auto& m : program.modules) {
            std::println("cupelc: 模块 {}（{}）：导出 {} 个，脚本模块导入 {} 个{}", m.name, m.path,
                         m.exports.size(), m.imports.size(), m.is_entry ? "  [入口]" : "");
        }
        if (opt.stats) {
            for (const auto& m : program.modules) {
                if (auto decoded = cupel::wasm::decode(m.wasm)) {
                    std::println("cupelc:   {}: 函数 {}，导入 {}，导出 {}", m.name,
                                 decoded->funcs.size(), decoded->imports.size(),
                                 decoded->exports.size());
                }
            }
        }
        std::println("cupelc: 已写入 {}（{} 字节；{}）", out_path, entry.wasm.size(),
                     mc.module_only
                         ? std::string{"模块产物（导出表可被其他模块 import）"}
                         : std::format("入口模块，运行时链接需要同时装载其余 {} 个模块",
                                       program.modules.size() - 1));
        return 0;
    }

    const auto& input = opt.inputs.front();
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
        opt.output.empty() ? derive_output(input, ".wasm") : opt.output;

    // --cache：单文件内容寻址缓存（不改变语义；只在 hit 时跳过 compile_file）。
    std::string cache_path{};
    if (!opt.cache_dir.empty() && opt.emit == "wasm") {
        const auto text = cupel::driver::read_file(input);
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

    auto result = cupel::driver::compile_file(input, copt);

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
        std::println("cupelc: '{}' 通过检查（{} 字节 wasm）", input, result.wasm.size());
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
