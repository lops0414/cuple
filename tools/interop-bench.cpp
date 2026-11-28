// interop-bench —— §9.8 互操作性能预算：inline <10ns / handle <25ns（Release 构建）。
// 用法：interop-bench [--iterations=N] [--json] [--slow-host]
//   --slow-host：不启用 §9.8 快路径（逐调用按名字查表），用于同二进制 A/B。
// 测量方法：同一循环体的「基线」（不调宿主）与「调用宿主」两版相减，得到单次调用开销。
import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.interop;
import cupel.abi;

namespace {

struct Point {
    double x = 0.0;
    double y = 0.0;
    [[nodiscard]] double norm() const noexcept { return std::sqrt(x * x + y * y); }
};

double host_add(double a, double b) { return a + b; }

inline constexpr auto kRegister = [](cupel::interop::ModuleBuilder& m) {
    m.function<&host_add>("add");
    m.class_<Point>("Point")
        .field<&Point::x>("x")
        .field<&Point::y>("y")
        .constructor<double, double>()
        .method<&Point::norm>("norm");
    m.constant("K", 7);
};

using bench_mod = cupel::host_module<cupel::FixedString{"bench"}, kRegister>;

[[nodiscard]] auto now_ns() -> std::uint64_t {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch())
                                          .count());
}

[[nodiscard]] auto median(std::vector<std::uint64_t> v) -> std::uint64_t {
    if (v.empty()) return 0;
    std::ranges::sort(v);
    return v[v.size() / 2];
}

/// 编译并执行一次脚本，返回墙钟纳秒（失败返回 0）。
/// A/B 开关：`slow_host=true` 时**不给 resolver**，退回"逐调用按名字查表"的慢路径。
/// 这样同一份二进制能在同一时刻交替测两条路径——跨时间比较会被机器状态淹没
///（实测同一条命令的 `base` 会在 27ms~67ms 之间漂，差出来的 ns/op 完全不可比）。
bool g_slow_host = false;

[[nodiscard]] auto run_once(std::string_view text, cupel::interop::HostRegistry& reg)
    -> std::uint64_t {
    cupel::driver::CompileOptions co{};
    co.host = &reg.schema();
    auto c = cupel::driver::compile_text(std::string{text}, "<interop-bench>", co);
    if (!c.ok()) {
        for (const auto& d : c.diagnostics) std::println(std::cerr, "{}", d.format());
        return 0;
    }
    auto vm = cupel::interp::Vm::load(std::move(c.wasm));
    if (!vm) return 0;
    if (g_slow_host) vm->bind_host(&reg.schema(), reg.invoker());
    else vm->bind_host(&reg.schema(), reg.invoker(), reg.resolver());
    const auto t0 = now_ns();
    auto rc = vm->run("_start");
    const auto t1 = now_ns();
    if (!rc) return 0;
    return t1 - t0;
}

[[nodiscard]] auto best(std::string_view text, cupel::interop::HostRegistry& reg) -> double {
    std::vector<std::uint64_t> samples{};
    for (int i = 0; i < 5; ++i) {
        const auto ns = run_once(text, reg);
        if (ns != 0) samples.push_back(ns);
    }
    return static_cast<double>(median(std::move(samples)));
}

}  // namespace

auto main(int argc, char** argv) -> int {
    std::uint64_t n = 200000;
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a.starts_with("--iterations=")) {
            const auto digits = a.substr(13);
            std::uint64_t v = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), v);
            if (ec == std::errc{} && ptr == digits.data() + digits.size() && v > 0) n = v;
        } else if (a == "--ab") {
            // 由下面的 A/B 分支处理（这里只吞掉参数，避免被当成未知参数）。
        } else if (a == "--slow-host") {
            // A/B：同一份二进制里退回慢路径（逐调用按名字查表），用来证明快路径的收益。
            g_slow_host = true;
        }
    }

    cupel::interop::HostRegistry reg;
    bench_mod::register_into(reg);

    const auto loop = std::format(
        "import std;\nmain: () -> int = {{\n    s: f64 = 0.0;\n    for 0 ..< {} do (i) {{ s = s + 1.0; }}\n"
        "    std::println(\"(s)$\");\n    return 0;\n}}\n",
        n);
    const auto inline_case = std::format(
        "import std;\nimport cpp.bench;\nmain: () -> int = {{\n    s: f64 = 0.0;\n"
        "    for 0 ..< {} do (i) {{ s = s + bench::add(1.0, 2.0); }}\n"
        "    std::println(\"(s)$\");\n    return 0;\n}}\n",
        n);
    const auto handle_case = std::format(
        "import std;\nimport cpp.bench;\nmain: () -> int = {{\n    p := bench::Point(3.0, 4.0);\n"
        "    s: f64 = 0.0;\n    for 0 ..< {} do (i) {{ s = s + p.norm(); }}\n"
        "    std::println(\"(s)$\");\n    return 0;\n}}\n",
        n);

    // `--ab`：交替跑"快路径 / 慢路径"，各取**最小**。
    // 为什么必须这样：本机同一条命令的 base 会在 27ms~67ms 之间漂（后台负载），
    // 而 200k 次调用差 20ns 只有 4ms —— 分别在两个时间点测就跟噪声同量级，分不出来。
    // 取最小 + 交替，是把"机器状态"这个变量压到两个分支都一样。
    if (std::ranges::any_of(std::span{argv, static_cast<std::size_t>(argc)},
                            [](const char* a) { return std::string_view{a} == "--ab"; })) {
        double fast_best = 1e18;
        double slow_best = 1e18;
        for (int round = 0; round < 9; ++round) {
            g_slow_host = false;
            fast_best = std::min(fast_best, best(inline_case, reg));
            g_slow_host = true;
            slow_best = std::min(slow_best, best(inline_case, reg));
            g_slow_host = false;
        }
        std::println("interop-bench A/B（inline，交替 9 轮取最小，iterations={}）", n);
        std::println("  快路径（bind 时解析 thunk，逐调用直连）: {:.1f} ms", fast_best / 1e6);
        std::println("  慢路径（逐调用按名字查表）:            {:.1f} ms", slow_best / 1e6);
        std::println("  差值: {:+.1f} ms（快路径{}）", (fast_best - slow_best) / 1e6,
                     fast_best < slow_best ? "更快" : "更慢");
        return 0;
    }
    // **形状匹配的基线**：脚本函数调用。
    //
    // 为什么需要它：原来只减"`s = s + 1.0`"这一版，但那个循环体能被超指令融合，
    // 而带 `call` 的循环体不能 —— 于是差值里混进了"失去融合"的代价，把宿主调用开销
    // 算大了好几倍（实测旧口径 ~100ns/op，而同一份实现按脚本函数基线只有 ~10-20ns）。
    // §9.8 的"近零调用开销"本来就该定义成"宿主调用 ≈ 脚本函数调用"，所以这才是可比的口径。
    const auto script_call_case = std::format(
        "import std;\n_script_add: (a: f64, b: f64) -> f64 = {{ return a + b; }}\n"
        "main: () -> int = {{\n    s: f64 = 0.0;\n"
        "    for 0 ..< {} do (i) {{ s = s + _script_add(1.0, 2.0); }}\n"
        "    std::println(\"(s)$\");\n    return 0;\n}}\n",
        n);

    const auto base_ns = best(loop, reg);
    const auto script_ns = best(script_call_case, reg);
    const auto inline_ns = best(inline_case, reg);
    const auto handle_ns = best(handle_case, reg);
    if (base_ns <= 0.0 || inline_ns <= 0.0 || handle_ns <= 0.0) {
        std::println(std::cerr, "interop-bench: 基准失败（编译或执行出错）");
        return 1;
    }
    const auto per = [n](double total, double base) {
        return (total - base) / static_cast<double>(n);
    };
    const auto inline_op = per(inline_ns, base_ns);
    const auto handle_op = per(handle_ns, base_ns);
    bool as_json = false;
    for (int i = 1; i < argc; ++i) {
        if (std::string_view{argv[i]} == "--json") as_json = true;
    }
    if (as_json) {
        std::println(
            "{{\"iterations\":{},\"base_ms\":{:.3f},\"inline_ns\":{:.2f},\"handle_ns\":{:.2f},"
            "\"inline_budget_ok\":{},\"handle_budget_ok\":{}}}",
            n, base_ns / 1e6, inline_op, handle_op, inline_op < 10.0, handle_op < 25.0);
        return 0;
    }
    // 形状匹配口径：宿主调用相对**脚本函数调用**的额外开销（§9.8 真正要比的东西）。
    const auto host_vs_script = per(inline_ns, script_ns);
    std::println("interop-bench: iterations={} base={:.1f}ms script_call={:.1f}ms", n,
                 base_ns / 1e6, script_ns / 1e6);
    std::println("  形状匹配口径（相对脚本函数调用）: {:.2f} ns/op{}", host_vs_script,
                 host_vs_script < 10.0 ? "  [达标]" : "  [未达标]");
    std::println("  inline 调用: {:.2f} ns/op（预算 <10ns）{}", inline_op,
                 inline_op < 10.0 ? "  [达标]" : "  [未达标]");
    std::println("  handle 方法: {:.2f} ns/op（预算 <25ns）{}", handle_op,
                 handle_op < 25.0 ? "  [达标]" : "  [未达标]");
    return 0;
}
