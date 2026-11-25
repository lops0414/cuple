// cupel-bench —— 基准冒烟工具（§19.6 可复现性要求的最小实现）。
// 用法：cupel-bench <src.cpp2> [--iterations=N] [--json]
// 注意：基准构建必须**不带 sanitizer**（§19 / §21.9 硬约束），否则数字无意义。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.interp;

// 不引入 C 头：RSS 只用 std 与最小 Win32 声明（§18.7.9 禁止清单）。
#if defined(_WIN32)
extern "C" {
__declspec(dllimport) void* __stdcall GetCurrentProcess();
__declspec(dllimport) int __stdcall K32GetProcessMemoryInfo(void*, void*, unsigned long);
}
#endif

namespace {

[[nodiscard]] auto rss_kb() -> std::uint64_t {
#if defined(_WIN32)
    struct Pmc {
        unsigned long cb;
        unsigned long page_faults;
        unsigned long long peak_working_set;
        unsigned long long working_set;
        unsigned long long quota_peak_paged;
        unsigned long long quota_paged;
        unsigned long long quota_peak_nonpaged;
        unsigned long long quota_nonpaged;
        unsigned long long pagefile;
        unsigned long long peak_pagefile;
    };
    Pmc pmc{};
    pmc.cb = sizeof(Pmc);
    if (K32GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)) == 0) return 0;
    return static_cast<std::uint64_t>(pmc.working_set / 1024);
#else
    std::ifstream f{"/proc/self/statm"};
    std::uint64_t size = 0;
    std::uint64_t resident = 0;
    if (!(f >> size >> resident)) return 0;
    (void)size;
    return resident * 4;
#endif
}

[[nodiscard]] auto now_ns() -> std::uint64_t {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

[[nodiscard]] auto median(std::vector<std::uint64_t> v) -> std::uint64_t {
    if (v.empty()) return 0;
    std::ranges::sort(v);
    return v[v.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::string input{};
    std::size_t iterations{7};
    bool json{false};

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-bench <src.cpp2> [--iterations=N] [--json]");
            return 0;
        }
        if (a.starts_with("--iterations=")) {
            iterations = std::stoull(std::string{a.substr(13)});
            continue;
        }
        if (a == "--json") {
            json = true;
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            input = std::string{a};
            continue;
        }
        std::println("cupel-bench: 未知选项 '{}'", a);
        return 2;
    }
    if (input.empty()) {
        std::println("cupel-bench: 缺少输入文件");
        return 2;
    }
    if (iterations == 0) iterations = 1;

    // 编译时间：中位数（含解码/校验，等价于脚本冷启动成本）
    std::vector<std::uint64_t> compile_ns{};
    std::size_t bytes = 0;
    for (std::size_t k = 0; k < iterations; ++k) {
        const auto t0 = now_ns();
        auto compiled = cupel::driver::compile_file(input);
        const auto t1 = now_ns();
        if (!compiled.ok()) {
            cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
            std::println("cupel-bench: 编译失败");
            return 1;
        }
        bytes = compiled.wasm.size();
        compile_ns.push_back(t1 - t0);
    }

    auto compiled = cupel::driver::compile_file(input);
    if (!compiled.ok()) return 1;

    // 执行时间：每次都用全新 VM（避免状态泄漏影响测量）
    std::vector<std::uint64_t> run_ns{};
    std::uint64_t steps = 0;
    std::int64_t last_rc = 0;
    cupel::interp::Vm::GcStats gc{};
    for (std::size_t k = 0; k < iterations; ++k) {
        auto vm = cupel::interp::Vm::load(compiled.wasm);
        if (!vm) {
            std::println("cupel-bench: 加载失败：{}", vm.error().message);
            return 1;
        }
        const auto t0 = now_ns();
        auto rc = vm->run("_start");
        const auto t1 = now_ns();
        if (!rc) {
            std::println("cupel-bench: 运行失败：{}", rc.error().message);
            return 1;
        }
        last_rc = *rc;
        steps = vm->run_stats().steps;
        gc = vm->gc_stats();
        run_ns.push_back(t1 - t0);
    }

    const auto compile_med = median(compile_ns);
    const auto run_med = median(run_ns);

    if (json) {
        std::println(R"({{)");
        std::println(R"(  "input": "{}",)", input);
        std::println(R"(  "compile_ns": {},)", compile_med);
        std::println(R"(  "run_ns": {},)", run_med);
        std::println(R"(  "steps": {},)", steps);
        std::println(R"(  "wasm_bytes": {},)", bytes);
        std::println(R"(  "gc_total_bytes": {},)", gc.total_bytes);
        std::println(R"(  "gc_live_bytes": {},)", gc.live_bytes);
        std::println(R"(  "gc_runs": {},)", gc.runs);
        std::println(R"(  "gc_stw_runs": {},)", gc.stw_runs);
        std::println(R"(  "gc_stw_wait_us": {},)", gc.stw_wait_us);
        std::println(R"(  "gc_stw_max_us": {},)", gc.stw_max_us);
        std::println(R"(  "rss_kb": {},)", rss_kb());
        std::println(R"(  "iterations": {},)", iterations);
        std::println(R"(  "exit_code": {})", last_rc);
        std::println("}}");
        return 0;
    }

    std::println("输入           {}", input);
    std::println("编译中位数     {:.3f} ms", static_cast<double>(compile_med) / 1e6);
    std::println("执行中位数     {:.3f} ms", static_cast<double>(run_med) / 1e6);
    std::println("指令数         {}", steps);
    std::println("模块大小       {} 字节", bytes);
    std::println("GC 总量/存活   {} / {} 字节（{} 轮）", gc.total_bytes, gc.live_bytes,
                 gc.runs);
    std::println("STW 停车等待   {} µs（{} 轮，最大 {} µs）", gc.stw_wait_us, gc.stw_runs,
                 gc.stw_max_us);
    std::println("RSS            {} KB", rss_kb());
    if (run_med > 0) {
        const auto mips = static_cast<double>(steps) * 1e9 / static_cast<double>(run_med) / 1e6;
        std::println("吞吐           {:.1f} M 指令/秒", mips);
    }
    std::println("迭代次数       {}", iterations);
    return 0;
}
