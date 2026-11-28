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
__declspec(dllimport) int __stdcall GetSystemCpuSetInformation(void*, unsigned long, unsigned long*,
                                                             void*, unsigned long);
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


/// 物理核拓扑：**三个簇**（6P / 8E / 2LP-E）。
///
/// 判据用 `GetSystemCpuSetInformation` 而不是 `RelationProcessorCore`+SMT 位：
/// 后者只能分出"带不带超线程"，会把 **LP-E 混进 E**——本机正好是这种形态
/// （6P + 8E + 2LP-E = 22 线程），于是"8 个 E 核"看起来像"10 个 E 核"，
/// 而 §6.10 要的恰恰是 **8 个同构 E 核**这一组。这个错误我犯过一次，写在这儿防复发。
///
/// 三簇的实测特征（Meteor Lake 形态）：
///   · **P**  —— `EfficiencyClass` 最高，且**带 SMT**（一个物理核两个逻辑处理器）；
///   · **E**  —— `EfficiencyClass` 最低，不带 SMT，**与 P 共享同一 `LastLevelCacheIndex`**（同计算片）；
///   · **LP-E**—— `EfficiencyClass` 也最低，不带 SMH，但 `LastLevelCacheIndex` **不同**（SoC 片）。
/// 所以"E 还是 LP-E"靠**末级缓存是否与 P 相同**区分，不能只看效率等级。
struct CoreGroup {
    std::string name{};
    unsigned long long mask{0};
    unsigned cores{0};
    unsigned logicals{0};
    unsigned long long llc{0};
};

struct Topology {
    std::vector<CoreGroup> groups{};  // [0]=P, [1]=E, [2]=LP-E（存在才有）
    std::vector<std::pair<unsigned long long, std::string>> cores{};  // (mask, 簇名)
};

[[nodiscard]] auto topology() -> Topology {
    Topology out{};
#if defined(_WIN32)
    struct CpuSet {           // SYSTEM_CPU_SET_INFORMATION::CpuSet 的紧凑镜像
        unsigned int id;                  // @8
        unsigned short group;             // @12
        unsigned char lpi;                // @14
        unsigned char core_index;         // @15
        unsigned char llc_index;          // @16
        unsigned char numa_node;          // @17
        unsigned char efficiency;         // @18
        unsigned char flags;              // @19
        unsigned char pad[3];
        unsigned int size;                // 反向存 e->Size 用不到，留位对齐
    };
    (void)sizeof(CpuSet);
    unsigned long len = 0;
    (void)GetSystemCpuSetInformation(nullptr, 0, &len, GetCurrentProcess(), 0);
    if (len == 0) return out;
    std::vector<char> buf(len);
    if (GetSystemCpuSetInformation(buf.data(), len, &len, GetCurrentProcess(), 0) == 0) {
        return out;
    }
    struct Raw {           // 只取需要的偏移，其余忽略（布局见 winnt.h）
        unsigned int size;      // @0
        unsigned int type;      // @4
        unsigned int id;        // @8
        unsigned short group;   // @12
        unsigned char lpi;      // @14
        unsigned char core_index;
        unsigned char llc_index;
        unsigned char numa_node;
        unsigned char efficiency;
    };
    unsigned max_eff = 0;
    std::size_t off = 0;
    std::vector<const Raw*> raws{};
    while (off + sizeof(Raw) <= len) {
        const auto* e = reinterpret_cast<const Raw*>(buf.data() + off);
        if (e->size == 0) break;
        if (e->type == 0) {  // CpuSetInformation
            raws.push_back(e);
            max_eff = std::max<unsigned>(max_eff, e->efficiency);
        }
        off += e->size;
    }
    if (raws.empty()) return out;
    // P 簇的末级缓存索引（"E 还是 LP-E"按是否与它相同来分）。
    unsigned long long p_llc = 0;
    for (const auto* e : raws) {
        if (e->efficiency == max_eff) { p_llc = e->llc_index; break; }
    }
    // 先按 (是否 P, 是否与 P 同 LLC) 归类，再聚合成 mask。
    auto cluster_of = [&](const Raw* e) -> int {
        if (e->efficiency == max_eff) return 0;              // P
        return e->llc_index == p_llc ? 1 : 2;                // E / LP-E
    };
    CoreGroup g[3]{};
    g[0].name = "P(带超线程)";
    g[1].name = "E";
    g[2].name = "LP-E(SoC 片)";
    std::array<std::set<unsigned char>, 3> core_seen{};
    std::array<std::set<unsigned char>, 3> llc_seen{};
    for (const auto* e : raws) {
        const int c = cluster_of(e);
        const auto bit = static_cast<unsigned long long>(1) << e->lpi;
        g[c].mask |= bit;
        g[c].logicals += 1;
        core_seen[c].insert(e->core_index);
        llc_seen[c].insert(e->llc_index);
    }
    for (int c = 0; c < 3; ++c) {
        if (g[c].logicals == 0) continue;
        g[c].cores = static_cast<unsigned>(core_seen[c].size());
        g[c].llc = llc_seen[c].empty() ? 0 : *llc_seen[c].begin();
        out.groups.push_back(g[c]);
    }
    // 每个物理核一行（同 core_index 的多个逻辑处理器合成一个 mask）。
    for (int c = 0; c < 3; ++c) {
        if (g[c].logicals == 0) continue;
        for (auto ci : core_seen[c]) {
            unsigned long long m = 0;
            for (const auto* e : raws) {
                if (cluster_of(e) == c && e->core_index == ci) {
                    m |= static_cast<unsigned long long>(1) << e->lpi;
                }
            }
            out.cores.emplace_back(m, g[c].name);
        }
    }
    std::ranges::sort(out.cores, [](const auto& a, const auto& b) { return a.first < b.first; });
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
    bool optimize{false};
    bool no_inline{false};
    std::uint32_t inline_max{12};
    unsigned long long affinity{0};

    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            std::println("cupel-bench <src.cpp2> [--iterations=N] [--opt] [--no-inline]"
                         " [--inline-max=N] [--json] [--cpus] [--affinity=<mask>]");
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
        if (a == "--opt") {
            optimize = true;
            continue;
        }
        if (a == "--no-inline") {
            no_inline = true;
            continue;
        }
        if (a.starts_with("--inline-max=")) {
            inline_max = static_cast<std::uint32_t>(std::stoul(std::string{a.substr(13)}));
            continue;
        }
        if (a == "--cpus") {
            const auto t = topology();
            unsigned logicals = 0;
            for (const auto& g : t.groups) logicals += g.logicals;
            std::println("逻辑处理器 {}", logicals);
            for (const auto& [mask, name] : t.cores) {
                std::println("  物理核 mask=0x{:x} {}", mask, name);
            }
            for (const auto& g : t.groups) {
                std::println("{} 组：{} 个物理核 / {} 个逻辑，末级缓存 {}，mask=0x{:x}", g.name,
                             g.cores, g.logicals, g.llc, g.mask);
            }
            std::println("（§6.10 的「N 核 ≥X×」必须绑到**单一簇**上验收：--affinity=<该簇 mask>）");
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

    // 优化开关对编译与执行两条计时路径都生效（否则两边跑的不是同一份产物）。
    cupel::driver::CompileOptions copt{};
    copt.lower.fold_constants = optimize;
    copt.inline_calls = optimize && !no_inline;
    copt.inline_max_instrs = inline_max;

    // 编译时间：中位数（含解码/校验，等价于脚本冷启动成本）
    std::vector<std::uint64_t> compile_ns{};
    std::size_t bytes = 0;
    for (std::size_t k = 0; k < iterations; ++k) {
        const auto t0 = now_ns();
        auto compiled = cupel::driver::compile_file(input, copt);
        const auto t1 = now_ns();
        if (!compiled.ok()) {
            cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
            std::println("cupel-bench: 编译失败");
            return 1;
        }
        bytes = compiled.wasm.size();
        compile_ns.push_back(t1 - t0);
    }

    auto compiled = cupel::driver::compile_file(input, copt);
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
        // JSON 字符串里的 Windows 路径必须转义反斜杠，否则 `"input": "bench\x.cc2"`
        // 是非法 JSON（\x 不是合法转义），下游解析器会直接拒绝整份输出。
        std::string json_input{};
        for (const char ch : input) {
            if (ch == '\\' || ch == '"') json_input += '\\';
            json_input += ch;
        }
        std::println(R"({{)");
        std::println(R"(  "input": "{}",)", json_input);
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
    std::println("优化           {}", optimize ? (no_inline ? "-O1（内联关）" : "-O1（内联开）")
                                                   : "-O0");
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
