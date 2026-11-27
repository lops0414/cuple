// cupel-doccheck —— 文档示例可执行门禁（§20.3：文档不许腐烂）。
//
// 规则：docs/**/*.md 中标记为 ```cpp2 run 的代码块会被抽取出来
//       ① 编译（parse → sema → lower → 自检）② 用内置 VM 执行 ③ 与紧邻的
//       `<!-- output: ... -->` 期望输出逐行比对。
// 任何一步失败都算文档不合格——写伪代码、写过期输出、写未实现特性都会被拦下。
//
// 用法：cupel-doccheck [--dir=<目录>] [--filter=<子串>] [-v]
// 退出码：0 = 全部通过；1 = 有失败；2 = 参数错误。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.interp;

namespace {

constexpr std::string_view kFenceOpen = "```cpp2 run";
constexpr std::string_view kFenceClose = "```";

struct Example {
    std::filesystem::path file{};
    std::size_t line{};  ///< 代码块起始行（1 基，指 ```cpp2 run 那一行）
    std::string code{};
    std::string expected{};  ///< 允许为空：表示"只要跑通，不校验输出"
    bool has_expected{};
};

[[nodiscard]] auto trim_right(std::string_view s) -> std::string_view {
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) {
        s.remove_suffix(1);
    }
    return s;
}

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

/// 从 Markdown 文本里抠出所有 ```cpp2 run 块及其紧随其后的期望输出。
[[nodiscard]] auto extract(const std::filesystem::path& path, std::string_view text)
    -> std::vector<Example> {
    const auto lines = split_lines(text);
    std::vector<Example> out{};
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (trim_right(lines[i]) != kFenceOpen) continue;

        Example ex{};
        ex.file = path;
        ex.line = i + 1;
        std::size_t j = i + 1;
        for (; j < lines.size(); ++j) {
            if (trim_right(lines[j]) == kFenceClose) break;
            ex.code += std::string{lines[j]};
            ex.code += '\n';
        }
        i = j;  // 跳过代码块

        // 期望输出，两种写法都认：
        //   ① 旧：`<!-- output: ... -->`（单行或多行，直到 `-->`）
        //   ② v0.21 起的新写法：`**预期输出**：` 之后一个 ```text 围栏块
        //      （v0.21 文档把输出改成可见代码块；只认旧写法会让整章输出比对静默失效）
        {
            std::size_t k = j + 1;
            while (k < lines.size() && trim_right(lines[k]).empty()) ++k;
            if (k < lines.size()) {
                std::string head{trim_right(lines[k])};
                while (!head.empty() && (head.back() == ' ' || head.back() == '	')) {
                    head.pop_back();
                }
                const bool marker = head == "**预期输出**：" || head == "**预期输出**:" ||
                                    head == "**预期输出**" || head == "预期输出：";
                if (marker) {
                    std::size_t m = k + 1;
                    while (m < lines.size() && trim_right(lines[m]).empty()) ++m;
                    if (m < lines.size() && trim_right(lines[m]).starts_with("```")) {
                        std::string joined{};
                        bool closed = false;
                        for (std::size_t q = m + 1; q < lines.size(); ++q) {
                            const auto ml = trim_right(lines[q]);
                            if (ml == "```") {
                                closed = true;
                                break;
                            }
                            joined += std::string{ml};
                            joined += static_cast<char>(10);
                        }
                        if (closed) {
                            ex.expected = joined;
                            ex.has_expected = true;
                        }
                    }
                }
            }
        }
        // 旧写法：块之后第一个 <!-- output: ... -->（允许中间有空行）
        for (std::size_t k = j + 1; k < lines.size(); ++k) {
            if (ex.has_expected) break;
            const auto l = trim_right(lines[k]);
            if (l.empty()) continue;
            if (!l.starts_with("<!-- output:")) break;
            std::string body{l.substr(std::string_view{"<!-- output:"}.size())};
            // 单行形式：<!-- output: hello -->
            if (auto pos = body.find("-->"); pos != std::string::npos) {
                auto inner = std::string_view{body}.substr(0, pos);
                while (!inner.empty() && (inner.front() == ' ' || inner.front() == '\t')) {
                    inner.remove_prefix(1);
                }
                ex.expected = std::string{trim_right(inner)};
                ex.has_expected = true;
                break;
            }
            // 多行形式：后续若干行，直到 -->
            std::string joined{};
            bool closed = false;
            for (std::size_t m = k + 1; m < lines.size(); ++m) {
                auto ml = trim_right(lines[m]);
                if (ml == "-->") {
                    closed = true;
                    break;
                }
                joined += std::string{ml};
                joined += '\n';
            }
            if (closed) {
                ex.expected = joined;
                ex.has_expected = true;
            }
            break;
        }
        out.push_back(std::move(ex));
    }
    return out;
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

}  // namespace

auto main(int argc, char** argv) -> int {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::filesystem::path dir{"docs"};
    std::string filter{};
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-doccheck [--dir=<目录>] [--filter=<子串>] [-v]");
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
        if (a.starts_with("--filter=")) {
            filter = std::string{a.substr(9)};
            continue;
        }
        std::println("cupel-doccheck: 未知选项 '{}'", a);
        return 2;
    }

    if (!std::filesystem::exists(dir)) {
        std::println("cupel-doccheck: 目录 '{}' 不存在", dir.string());
        return 2;
    }

    std::size_t total = 0;
    std::size_t passed = 0;
    std::size_t failed = 0;

    std::vector<std::filesystem::path> docs{};
    for (const auto& e : std::filesystem::recursive_directory_iterator{dir}) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() != ".md") continue;
        docs.push_back(e.path());
    }
    std::ranges::sort(docs);

    for (const auto& path : docs) {
        const auto text = cupel::driver::read_file(path.string());
        if (!text) {
            std::println("  ✗ {}：读取失败", path.string());
            ++failed;
            continue;
        }
        for (const auto& ex : extract(path, *text)) {
            if (!filter.empty() && path.string().find(filter) == std::string::npos) continue;
            ++total;
            const auto where = std::format("{}:{}", path.string(), ex.line);

            cupel::driver::CompileOptions opt{};
            auto result = cupel::driver::compile_text(ex.code, where, opt);
            if (!result.ok()) {
                std::println("  ✗ {} 编译失败", where);
                if (result.source) {
                    cupel::driver::print_diagnostics(result.diagnostics, *result.source);
                }
                ++failed;
                continue;
            }

            auto vm = cupel::interp::Vm::load(std::move(result.wasm));
            if (!vm) {
                std::println("  ✗ {} 加载失败：{}", where, vm.error().message);
                ++failed;
                continue;
            }
            auto rc = vm->run("_start");
            if (!rc) {
                std::println("  ✗ {} 运行失败：{}", where, rc.error().message);
                ++failed;
                continue;
            }

            if (!ex.has_expected) {
                ++passed;
                if (verbose) std::println("  ✓ {}（无期望输出，仅校验可运行）", where);
                continue;
            }

            const auto got = normalize(vm->output());
            const auto want = normalize(ex.expected);
            if (got == want) {
                ++passed;
                if (verbose) std::println("  ✓ {}", where);
                continue;
            }
            std::println("  ✗ {} 输出不符", where);
            std::println("      期望: {:?}", want);
            std::println("      实际: {:?}", got);
            ++failed;
        }
    }

    std::println("文档示例检查：通过 {}，失败 {}（共 {} 个 cpp2 run 块）", passed, failed, total);
    return failed == 0 ? 0 : 1;
}
