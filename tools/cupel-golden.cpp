// cupel-golden —— 快照工具（§18.5）：把 Tests/Golden 下的 .cc2 编译成
// token / AST / wat 三类文本快照并与 .txt 期望值逐字节比对。
// 用法：cupel-golden [--update] [--filter=<子串>] [--dir=<目录>]
//   --update    重写期望文件（review diff 后再提交）
//   --filter=  只跑路径含该子串的用例
// 退出码：0 = 全部一致；1 = 有差异/编译失败；2 = 参数错误。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.syntax;
import cupel.wasm;
import cupel.driver;

namespace {

struct Counters {
    std::size_t passed{};
    std::size_t failed{};
    std::size_t updated{};
};

[[nodiscard]] auto read_text(const std::filesystem::path& p) -> std::optional<std::string> {
    return cupel::driver::read_file(p.string());
}

/// 逐行比较并打印前几处差异。
void report_diff(const std::filesystem::path& path, std::string_view got,
                 std::string_view want) {
    std::println("  ✗ {}", path.filename().string());
    auto split = [](std::string_view s) {
        std::vector<std::string_view> out{};
        std::size_t begin = 0;
        for (std::size_t i = 0; i <= s.size(); ++i) {
            if (i == s.size() || s[i] == '\n') {
                out.push_back(s.substr(begin, i - begin));
                begin = i + 1;
            }
        }
        return out;
    };
    const auto g = split(got);
    const auto w = split(want);
    const auto n = std::max(g.size(), w.size());
    std::size_t shown = 0;
    for (std::size_t i = 0; i < n && shown < 5; ++i) {
        const std::string_view gl = i < g.size() ? g[i] : std::string_view{"<缺失>"};
        const std::string_view wl = i < w.size() ? w[i] : std::string_view{"<缺失>"};
        if (gl == wl) continue;
        std::println("    第 {} 行", i + 1);
        std::println("      期望: {}", wl);
        std::println("      实际: {}", gl);
        ++shown;
    }
    if (shown == 5) std::println("    ……（差异过多，已截断）");
}

/// 比较（或更新）一个快照文件。
void check_snapshot(const std::filesystem::path& path, const std::string& got, bool update,
                    Counters& c) {
    if (update) {
        std::ofstream out{path, std::ios::binary | std::ios::trunc};
        out << got;
        std::println("  ↑ {}", path.filename().string());
        ++c.updated;
        return;
    }
    auto want = read_text(path);
    if (!want) {
        std::println("  ✗ {}（期望文件缺失，用 --update 生成）", path.filename().string());
        ++c.failed;
        return;
    }
    if (*want == got) {
        ++c.passed;
        return;
    }
    report_diff(path, got, *want);
    ++c.failed;
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    bool update{false};
    std::string filter{};
    std::filesystem::path dir{"Tests/Golden"};

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-golden [--update] [--filter=<子串>] [--dir=<目录>]");
            return 0;
        }
        if (a == "--update") {
            update = true;
            continue;
        }
        if (a.starts_with("--filter=")) {
            filter = std::string{a.substr(9)};
            continue;
        }
        if (a.starts_with("--dir=")) {
            dir = std::string{a.substr(6)};
            continue;
        }
        std::println("cupel-golden: 未知选项 '{}'", a);
        return 2;
    }

    if (!std::filesystem::exists(dir)) {
        std::println("cupel-golden: 目录 '{}' 不存在", dir.string());
        return 2;
    }

    std::vector<std::filesystem::path> cases{};
    for (const auto& e : std::filesystem::recursive_directory_iterator{dir}) {
        if (!e.is_regular_file()) continue;
        if (e.path().extension() != ".cc2") continue;
        if (!filter.empty() && e.path().string().find(filter) == std::string::npos) continue;
        cases.push_back(e.path());
    }
    std::ranges::sort(cases);
    if (cases.empty()) {
        std::println("cupel-golden: 在 '{}' 下没有找到 .cc2 用例", dir.string());
        return 0;
    }

    Counters c{};
    for (const auto& src_path : cases) {
        std::println("[用例] {}", src_path.string());
        auto text = read_text(src_path);
        if (!text) {
            std::println("  ✗ 读取失败");
            ++c.failed;
            continue;
        }
        const auto base = src_path.parent_path() / src_path.stem();

        // 1) token 快照（不依赖后端，语法错误也照出）
        auto src = std::make_shared<cupel::SourceFile>(*text, src_path.string());
        auto ts = cupel::syntax::tokenize(src);
        check_snapshot(base.string() + ".tokens.txt", ts.dump(), update, c);

        // 2) AST 快照
        cupel::syntax::ParseOptions popt{};
        auto parsed = cupel::syntax::parse(src, popt);
        if (parsed.ast) {
            check_snapshot(base.string() + ".ast.txt", parsed.ast->dump() + "\n", update, c);
        }
        if (!parsed.diagnostics.empty()) {
            std::println("  ✗ 语法诊断 {} 条", parsed.diagnostics.size());
            cupel::driver::print_diagnostics(parsed.diagnostics, *src);
            ++c.failed;
            continue;
        }

        // 3) wasm/wat 快照（走完整流水线）
        //
        // **显式固定到 AST 参考路径**：快照是"参考降级"的字节级基线，而 §12.1 明确允许
        // 单遍直发的产物与它不同（直发不做折叠/DCE，也不发 vtable），只要求行为等价。
        // 不固定的后果：一旦某条语料进了直发子集（v0.24：字符串/插值/println），快照就会
        // 从"参考降级"悄悄变成"快速路径字节锁"——直发器任何字节调整都会误报成 golden 差异。
        cupel::driver::CompileOptions gopt{};
        gopt.pipeline = cupel::driver::Pipeline::force_ast;
        auto compiled = cupel::driver::compile_file(src_path.string(), gopt);
        if (!compiled.ok()) {
            std::println("  ✗ 编译诊断 {} 条", compiled.diagnostics.size());
            cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
            ++c.failed;
            continue;
        }
        auto decoded = cupel::wasm::decode(compiled.wasm);
        if (!decoded) {
            std::println("  ✗ 产物解码失败");
            ++c.failed;
            continue;
        }
        check_snapshot(base.string() + ".wat.txt", cupel::wasm::disassemble(*decoded), update, c);
    }

    std::println("");
    std::println("快照比对：通过 {}，失败 {}，更新 {}", c.passed, c.failed, c.updated);
    return c.failed == 0 ? 0 : 1;
}
