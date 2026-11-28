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
__declspec(dllimport) int __stdcall GetLogicalProcessorInformation(void*, unsigned long*);
__declspec(dllimport) int __stdcall SetProcessAffinityMask(void*, unsigned long long);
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


/// 物理核拓扑：按 `RelationProcessorCore` 枚举物理核，`Flags` bit0（`LTP_PC_SMT`）为 1
/// 即"带超线程"的核（Intel 的 P 核）。E 核不带 SMT —— 这是不依赖 `EfficiencyClass`
/// 也能把 P/E 分开的最稳判据（用户 2026-11-28 指出）。
///
/// 为什么需要它：§6.10 的「8 核 ≥6.5×」必须在**同构核**上验收。本机是 6P(带 HT) + 10E，
/// 8 个线程必然落进异构集合（6P+2E 或 8E），不把核组分开测就永远得不出结论。
struct CoreGroup {
    unsigned long long mask{0};
    unsigned count{0};
};

struct Topology {
    CoreGroup p{};
    CoreGroup e{};
    std::vector<std::pair<unsigned long long, unsigned>> cores{};  // (mask, bit0 是否 SMT)
};

[[nodiscard]] auto topology() -> Topology {
    Topology out{};
#if defined(_WIN32)
    // `SYSTEM_LOGICAL_PROCESSOR_INFORMATION` 在 x64 上是 32 字节（8 mask + 4 rel + 4 pad + 16 union）。
    struct Slpi {
        unsigned long long mask;
        unsigned int relationship;
        unsigned int pad;
        unsigned char flags;
        unsigned char tail[15];
    };
    static_assert(sizeof(Slpi) == 32);
    unsigned long len = 0;
    (void)GetLogicalProcessorInformation(nullptr, &len);
    if (len == 0) return out;
    std::vector<char> buf(len);
    if (GetLogicalProcessorInformation(buf.data(), &len) == 0) return out;
    const auto n = len / sizeof(Slpi);
    const auto* info = reinterpret_cast<const Slpi*>(buf.data());
    for (std::size_t i = 0; i < n; ++i) {
        if (info[i].relationship != 0) continue;  // 0 = RelationProcessorCore
        const bool smt = (info[i].flags & 1u) != 0;
        out.cores.emplace_back(info[i].mask, smt ? 1u : 0u);
        auto& g = smt ? out.p : out.e;
        g.mask |= info[i].mask;
        g.count += 1;   // 物理核个数（不是逻辑处理器个数；带 HT 的核 mask 有两位）
    }
#endif
    return out;
}

[[nodiscard]] auto set_affinity(unsigned long long mask) -> bool {
#if defined(_WIN32)
    if (mask == 0) return true;
    return SetProcessAffinityMask(GetCurrentProcess(), mask) != 0;
#else
    (void)mask;
    return true;
#endif
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    std::string input{};
    std::size_t iterations{7};
    bool json{false};
    unsigned long long affinity{0};

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-bench <src.cpp2> [--iterations=N] [--json]");
            std::println("             [--cpus] [--affinity=<mask>]");
            std::println("  --cpus              打印物理核拓扑（P = 带超线程 / E = 不带）");
            std::println("  --affinity=0x..    绑核后再测（§6.10 要求同构核验收）");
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
        if (a == "--cpus") {
            const auto t = topology();
            std::println("逻辑处理器 {}", t.cores.empty() ? 0 : std::accumulate(
                t.cores.begin(), t.cores.end(), 0u,
                [](unsigned acc, const auto& c) { return acc + static_cast<unsigned>(std::popcount(c.first)); }));
            for (const auto& [mask, smt] : t.cores) {
                std::println("  物理核 mask=0x{:x} {}{}", mask, smt ? "P(带超线程)" : "E",
                             static_cast<unsigned>(std::popcount(mask)) > 1 ? "（2 逻辑）" : "");
            }
            std::println("P 组 {} 个物理核（{} 个逻辑）mask=0x{:x}", t.p.count,
                         static_cast<unsigned>(std::popcount(t.p.mask)), t.p.mask);
            std::println("E 组 {} 个物理核（{} 个逻辑）mask=0x{:x}", t.e.count,
                         static_cast<unsigned>(std::popcount(t.e.mask)), t.e.mask);
            std::println("（§6.10 的「8 核 ≥6.5×」请在**同一组**内验收：用 --affinity= 绑到 P 组或 E 组）");
            return 0;
        }
        if (a.starts_with("--affinity=")) {
            affinity = std::stoull(std::string{a.substr(11)}, nullptr, 0);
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
    if (!set_affinity(affinity)) {
        std::println(std::cerr, "cupel-bench: 设置亲和性 0x{:x} 失败", affinity);
        return 2;
    }
    if (affinity != 0) std::println("亲和性         0x{:x}", affinity);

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
