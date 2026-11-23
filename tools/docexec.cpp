// cupel-docexec —— examples/ 可执行规范门禁（设计稿 §25.3 门禁 1 + 2）。
//
// 与 cupel-doccheck（§20.3 文档示例）同源，但抽取规则不同：
//   · 文档示例读 ```cpp2 run 代码块 + 紧邻的 <!-- output: -->；
//   · 示例语料读 .cc2 文件**头注释里的「期望输出」**，并额外比对"退出码"这一行。
//
// 头注释约定：
//   // 期望输出：                ← 标记行（也接受"输出："）
//   //   hello, world            ← 三个空格是分隔；再多的空格是内容的相对缩进（保留）
//   //   exit code = 0
//   // ====...                   ← 非缩进行结束期望输出块
//   // 输出：不确定顺序，以断言为准  ← 并发生序不确定的示例：只校验"跑通 + 退出码 0"
//
// 用法：cupel-docexec [--dir=examples] [--only=01,02] [--host=host_demo] [-v]
//   --host=<名字>  在本进程内绑一个示例宿主注册表（脚本侧 `import cpp.<mod>;`
//                 要求编译期与执行期都有注册表，进程内解释器默认没有）。
//                 目前认识的名字见 demo_hosts()；10_interop 用它。
// 退出码：0 = 全部通过；1 = 有失败；2 = 参数错误。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.interp;
import cupel.interop;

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

// ————————————————————————————————————————————————————————————————————————
// 示例宿主注册表（--host=<名字>）
//
// 脚本侧 `import cpp.host_demo;` 要求**编译期**（sema/lower 要知道符号形状）与
// **执行期**（那一棒得有人接）都有注册表。进程内解释器默认两者都没有。
//
// 这里内置的是 examples/host/host_demo.cpp 的同一组符号形状。为什么不直接起
// 那个 exe？因为要抓它的 stdout + 退出码就得走 popen/spawn，而 CRT 的这几个
// 入口只能在全局模块片段里的系统头里拿——tools/*.cpp 不是模块单元，开不了
// 全局片段（§17.5 的 include 禁令）。真正的宿主程序另有一条门禁：
// Tests/CMakeLists.txt 的 cupel_host_demo 直接跑 host_demo.exe，校验它能跑完。
//
// ★ 两处形状必须一致。改了 host_demo.cpp 的注册项，就要同步这里；
//   漏改的表现是 cupel_host_demo 那条门禁仍然绿、cupel_example_10_interop 红
//   （或者反过来），不会静默。
// ————————————————————————————————————————————————————————————————————————
namespace demo {

double host_sqrt(double x) { return std::sqrt(x); }
long long host_add(long long a, long long b) { return a + b; }
bool host_is_even(long long n) { return n % 2 == 0; }
long long host_answer() { return 42; }
int host_negate(int v) { return -v; }

struct Point {
    double x = 0.0;
    double y = 0.0;
    [[nodiscard]] double norm() const { return std::sqrt(x * x + y * y); }
};

std::function<void(std::string)> g_logger = [](std::string) {};
void host_set_logger(std::function<void(std::string)> cb) { g_logger = std::move(cb); }
void host_run_logging(std::string msg) { g_logger(std::move(msg)); }

struct host_demo {
    static void register_into(cupel::interop::HostRegistry& reg) {
        cupel::interop::ModuleBuilder m{reg, "host_demo"};
        m.function<&host_sqrt>("sqrt");
        m.function<&host_add>("add");
        m.function<&host_is_even>("is_even");
        m.function<&host_answer>("answer");
        m.function<&host_negate>("negate");
        m.class_<Point>("Point")
            .field<&Point::x>("x")
            .field<&Point::y>("y")
            .constructor<double, double>()
            .method<&Point::norm>("norm");
        m.function<&host_set_logger>("set_logger");
        m.function<&host_run_logging>("run_with_logging");
        m.constant("MAX_BUFFER", 4096);
        m.constant("Color::Red", 1);
        m.constant("Color::Green", 2);
        m.constant("EPSILON", 1e-9);
    }
};

/// 认识的示例宿主：名字 → 注册动作。
[[nodiscard]] auto known_host(std::string_view name) -> bool { return name == "host_demo"; }

}  // namespace demo

}  // namespace

auto main(int argc, char** argv) -> int {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::filesystem::path dir{"examples"};
    std::vector<std::string> only{};
    std::string host_name{};
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-docexec [--dir=<目录>] [--only=01,02] [--host=host_demo] [-v]");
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
        if (a.starts_with("--host=")) {
            host_name = std::string{a.substr(7)};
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

    if (!host_name.empty() && !demo::known_host(host_name)) {
        std::println("cupel-docexec: 不认识的宿主 '{}'（目前只有 host_demo）", host_name);
        return 2;
    }

    if (!std::filesystem::exists(dir)) {
        std::println("cupel-docexec: 目录 '{}' 不存在", dir.string());
        return 2;
    }

    std::vector<std::filesystem::path> files{};
    for (const auto& e : std::filesystem::directory_iterator{dir}) {
        if (!e.is_regular_file() || e.path().extension() != ".cc2") continue;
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

        // —— 执行：编译 → 装载 →（可选）绑示例宿主 → 跑 ——
        // 绑了注册表时，sema/lower 才能把 `cpp.host_demo::sqrt` 认成一条 import；
        // 执行期再把同一份 schema + invoker 交给 VM，那一棒才有人接。
        cupel::interop::HostRegistry reg{};
        if (host_name == "host_demo") demo::host_demo::register_into(reg);

        cupel::driver::CompileOptions opt{};
        if (!host_name.empty()) opt.host = &reg.schema();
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
        if (!host_name.empty()) vm->bind_host(&reg.schema(), reg.invoker());
        auto rc = vm->run("_start");
        if (!rc) {
            std::println("  ✗ {} 运行失败：{} {}", path.string(),
                         cupel::to_code_string(rc.error().code), rc.error().message);
            ++failed;
            continue;
        }
        const std::string raw_output{vm->output()};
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
        std::string observed = normalize(raw_output);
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

    std::println("示例门禁：通过 {}，失败 {}（共 {} 个 .cc2）", passed, failed, files.size());
    return failed == 0 ? 0 : 1;
}
