// interop-bench —— §9.8 互操作性能预算：inline <10ns / handle <25ns（Release 构建）。
// 用法：interop-bench [--iterations=N] [--json]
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
    vm->bind_host(&reg.schema(), reg.invoker());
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

    const auto base_ns = best(loop, reg);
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
    std::println("interop-bench: iterations={} base={:.1f}ms", n, base_ns / 1e6);
    std::println("  inline 调用: {:.2f} ns/op（预算 <10ns）{}", inline_op,
                 inline_op < 10.0 ? "  [达标]" : "  [未达标]");
    std::println("  handle 方法: {:.2f} ns/op（预算 <25ns）{}", handle_op,
                 handle_op < 25.0 ? "  [达标]" : "  [未达标]");
    return 0;
}
