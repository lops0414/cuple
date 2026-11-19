// cupel-docexec —— examples/ 可执行规范门禁（设计稿 §25.3 门禁 1 + 2）。
//
// 与 cupel-doccheck（§20.3 文档示例）同源，但抽取规则不同：
//   · 文档示例读 ```cpp2 run 代码块 + 紧邻的 <!-- output: -->；
//   · 示例语料读 .cp2 文件**头注释里的「期望输出」**，并额外比对"退出码"这一行。
//
// 头注释约定：
//   // 期望输出：                ← 标记行（也接受"输出："）
//   //   hello, world            ← 三个空格是分隔；再多的空格是内容的相对缩进（保留）
//   //   exit code = 0
//   // ====...                   ← 非缩进行结束期望输出块
//   // 输出：不确定顺序，以断言为准  ← 并发生序不确定的示例：只校验"跑通 + 退出码 0"
//
// 用法：cupel-docexec [--dir=examples] [--only=01,02] [-v]
// 退出码：0 = 全部通过；1 = 有失败；2 = 参数错误。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.interp;

namespace {

struct Expectation {
    std::vector<std::string> lines{};  ///< 期望输出（不含退出码行时自动补）
    bool compare_output{true};         ///< false = 只校验可运行 + 退出码
    bool found{false};
};

struct Case {
    std::filesystem::path file{};
    Expectation expect{};
};

[[nodiscard]] auto split_lines(std::string_view text) -> std::vector<std::string_view> {
    std::vector<std::string_view> out{};
    std::size_t begin = 0;
    for (std::size_t i = 0; i <= text.size(); ++i) {
        if (i == text.size() || text[i] == '\n') {
            out.push_back(text.substr(begin, i - begin));
            begin = i + 1;
        }
    }
    return out;
}

[[nodiscard]] auto trim(std::string_view s) -> std::string_view {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

/// 从文件头注释里解析「期望输出」块。
[[nodiscard]] auto parse_header(std::string_view text) -> Expectation {
    Expectation ex{};
    const auto lines = split_lines(text);
    bool in_block = false;
    for (const auto& raw : lines) {
        auto line = raw;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        const auto t = trim(line);
        // 头注释之外的内容（代码）出现即结束扫描：期望输出只在文件头
        if (!t.starts_with("//")) break;

        auto body = t.substr(2);
        const auto bt = trim(body);

        if (!in_block) {
            if (bt.starts_with("期望输出")) {
                in_block = true;
                ex.found = true;
                continue;
            }
            if (bt.starts_with("输出：") || bt.starts_with("输出:")) {
                ex.found = true;
                if (bt.find("不确定顺序") != std::string_view::npos) ex.compare_output = false;
                continue;
            }
            continue;
        }
        // 期望输出块内：每行以 "//   "（三个空格）开头。三个空格是**分隔**，
        // 再多出来的空格属于内容的相对缩进，必须原样保留——本门禁是逐字节比对，
        // 示例里"缩进表示嵌套层级"这件事也得被校验。
        if (body.starts_with("   ")) {
            auto content = body.substr(3);
            while (!content.empty() && (content.back() == ' ' || content.back() == '\t')) {
                content.remove_suffix(1);
            }
            ex.lines.emplace_back(content);
            continue;
        }
        break;  // 空注释行或分隔线：块结束
    }
    return ex;
}

/// 规范化输出：去 CR、去尾部空行。
[[nodiscard]] auto normalize(std::string_view s) -> std::string {
    std::istringstream in{std::string{s}};
    std::string line{};
    std::string out{};
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        out += line;
        out += '\n';
    }
    while (!out.empty() && out.back() == '\n') out.pop_back();
    return out;
}

[[nodiscard]] auto join(const std::vector<std::string>& lines) -> std::string {
    std::string out{};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i != 0) out += '\n';
        out += lines[i];
    }
    return out;
}

}  // namespace

auto main(int argc, char** argv) -> int {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::filesystem::path dir{"examples"};
    std::vector<std::string> only{};
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-docexec [--dir=<目录>] [--only=01,02] [-v]");
            return 0;
        }
        if (a == "-v" || a == "--verbose") {
            verbose = true;
            continue;
        }
        if (a.starts_with("--dir=")) {
            dir = std::string{a.substr(6)};
            continue;
        }
        if (a.starts_with("--only=")) {
            std::string_view list{a.substr(7)};
            while (!list.empty()) {
                const auto comma = list.find(',');
                const auto item = trim(list.substr(0, comma));
                if (!item.empty()) only.emplace_back(item);
                if (comma == std::string_view::npos) break;
                list.remove_prefix(comma + 1);
            }
            continue;
        }
        std::println("cupel-docexec: 未知选项 '{}'", a);
        return 2;
    }

    if (!std::filesystem::exists(dir)) {
        std::println("cupel-docexec: 目录 '{}' 不存在", dir.string());
        return 2;
    }

    std::vector<std::filesystem::path> files{};
    for (const auto& e : std::filesystem::directory_iterator{dir}) {
        if (!e.is_regular_file() || e.path().extension() != ".cp2") continue;
        const auto name = e.path().filename().string();
        if (!only.empty()) {
            bool matched = false;
            for (const auto& p : only) matched = matched || name.starts_with(p);
            if (!matched) continue;
        }
        files.push_back(e.path());
    }
    std::ranges::sort(files);

    std::size_t passed = 0;
    std::size_t failed = 0;

    for (const auto& path : files) {
        const auto text = cupel::driver::read_file(path.string());
        if (!text) {
            std::println("  ✗ {}：读取失败", path.string());
            ++failed;
            continue;
        }
        const auto ex = parse_header(*text);
        if (!ex.found) {
            std::println("  ✗ {}：头注释里找不到「期望输出」", path.string());
            ++failed;
            continue;
        }

        cupel::driver::CompileOptions opt{};
        auto result = cupel::driver::compile_text(*text, path.string(), opt);
        if (!result.ok()) {
            std::println("  ✗ {} 编译失败", path.string());
            if (result.source) cupel::driver::print_diagnostics(result.diagnostics, *result.source);
            ++failed;
            continue;
        }
        auto vm = cupel::interp::Vm::load(std::move(result.wasm));
        if (!vm) {
            std::println("  ✗ {} 加载失败：{}", path.string(), vm.error().message);
            ++failed;
            continue;
        }
        auto rc = vm->run("_start");
        if (!rc) {
            std::println("  ✗ {} 运行失败：{} {}", path.string(),
                         cupel::to_code_string(rc.error().code), rc.error().message);
            ++failed;
            continue;
        }

        const auto exit_code = static_cast<long long>(*rc & 0x7F);
        std::vector<std::string> want = ex.lines;
        if (!want.empty() && !want.back().starts_with("exit code =")) {
            want.push_back(std::format("exit code = {}", exit_code));
        }

        if (!ex.compare_output) {
            // 并发生序不确定：只要求"跑通且退出码 0"
            if (exit_code != 0) {
                std::println("  ✗ {} 退出码 {}（期望 0）", path.string(), exit_code);
                ++failed;
                continue;
            }
            ++passed;
            if (verbose) std::println("  ✓ {}（不确定顺序，仅校验退出码）", path.string());
            continue;
        }

        // 实际输出 + 退出码，与期望逐行比对
        std::string observed = normalize(vm->output());
        observed += std::format("\nexit code = {}", exit_code);
        const auto want_text = join(want);
        if (normalize(observed) == normalize(want_text)) {
            ++passed;
            if (verbose) std::println("  ✓ {}", path.string());
            continue;
        }
        std::println("  ✗ {} 输出不符", path.string());
        std::println("      期望: {:?}", normalize(want_text));
        std::println("      实际: {:?}", normalize(observed));
        ++failed;
    }

    std::println("示例门禁：通过 {}，失败 {}（共 {} 个 .cp2）", passed, failed, files.size());
    return failed == 0 ? 0 : 1;
}
