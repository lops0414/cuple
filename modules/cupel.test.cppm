// cupel.test —— 自研零依赖测试框架（约 300 行，§18.4）。不引入任何第三方测试库。
export module cupel.test;

import std;

export namespace cupel::test {

using TestFn = void (*)();

struct TestCase {
    std::string_view suite{};
    std::string_view name{};
    TestFn fn{};
};

/// 全局注册表（每个测试可执行文件一份，模块级存储）。
class Registry {
public:
    static auto all() -> std::vector<TestCase>& {
        static std::vector<TestCase> v;
        return v;
    }
    static auto failures() -> std::uint64_t& {
        static std::uint64_t n = 0;
        return n;
    }
    static auto checks() -> std::uint64_t& {
        static std::uint64_t n = 0;
        return n;
    }
    static auto current() -> std::string& {
        static std::string s;
        return s;
    }
};

/// 静态注册器：CUPEL_TEST 展开时构造一个文件级静态对象。
struct Registrar {
    Registrar(std::string_view suite, std::string_view name, TestFn fn) {
        Registry::all().push_back(TestCase{suite, name, fn});
    }
};

namespace detail {

inline void fail_line(const char* file, int line, std::string_view what, std::string_view extra) {
    ++Registry::failures();
    std::println("  FAIL {}({}): {}{}", file, line, what, extra);
}

/// 是否可被 std::format 格式化。用 formatter 成员探测而不是真的调用 std::format：
/// 后者在 requires 里会触发 consteval 失败（MSVC 报 C7595），属于硬错误而非替换失败。
template <class T>
concept Formattable = requires(const T& v, std::format_context& ctx) {
    std::declval<std::formatter<T, char>&>().format(v, ctx);
};

}  // namespace detail

/// CUPEL_CHECK 的落地函数。
inline void check(bool cond, std::string_view expr, const char* file, int line) {
    ++Registry::checks();
    if (!cond) detail::fail_line(file, line, expr, "  <- 期望为真");
}

/// CUPEL_CHECK_EQ 的落地函数（两侧可格式化时打印具体值，否则只报告不相等）。
template <class A, class B>
void check_eq(const A& a, const B& b, std::string_view what, const char* file, int line) {
    ++Registry::checks();
    if (a == b) return;
    if constexpr (detail::Formattable<A> && detail::Formattable<B>) {
        detail::fail_line(file, line, what, std::format("  (left={}, right={})", a, b));
    } else {
        detail::fail_line(file, line, what, "  (两值不相等)");
    }
}

template <class A, class B>
void check_ne(const A& a, const B& b, std::string_view what, const char* file, int line) {
    ++Registry::checks();
    if (!(a == b)) return;
    if constexpr (detail::Formattable<A>) {
        detail::fail_line(file, line, what, std::format("  (both={})", a));
    } else {
        detail::fail_line(file, line, what, "  (两值相等)");
    }
}

/// 断言"诊断码 + 行号"：§18.2 要求负向用例校验错误码而非仅"失败"。
/// 泛型实现，避免测试框架反向依赖 cupel.core。
template <class Diag, class Code>
void check_diag(const std::optional<Diag>& d, Code expected_code, unsigned expected_line,
                const char* file, int line_no) {
    ++Registry::checks();
    if (!d.has_value()) {
        detail::fail_line(file, line_no, "期望产生诊断，但没有", "");
        return;
    }
    if (d->code != expected_code) {
        detail::fail_line(file, line_no, "错误码不符",
                          std::format("  (expected E#{}, actual E#{})",
                                      std::to_underlying(expected_code),
                                      std::to_underlying(d->code)));
    }
    if (expected_line != 0 && d->pos.line != expected_line) {
        detail::fail_line(file, line_no, "错误行号不符",
                          std::format("  (expected {}, actual {})", expected_line, d->pos.line));
    }
}

/// 运行入口：支持 --filter=<substr> 与 --list。
inline auto run_all(int argc, char** argv) -> int {
    std::string_view filter{};
    bool list_only = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        if (a.starts_with("--filter=")) filter = a.substr(9);
        else if (a == "--list") list_only = true;
    }

    auto& cases = Registry::all();
    std::size_t ran = 0;
    std::uint64_t failed_tests = 0;
    for (auto& c : cases) {
        std::string full{};
        full.reserve(c.suite.size() + c.name.size() + 1);
        full += c.suite;
        full += '.';
        full += c.name;
        if (!filter.empty() && !full.contains(filter)) continue;
        if (list_only) {
            std::println("{}", full);
            continue;
        }
        const auto before = Registry::failures();
        Registry::current() = full;
        c.fn();
        ++ran;
        if (Registry::failures() != before) ++failed_tests;
    }

    if (list_only) return 0;
    std::println("---- {} 个用例执行，{} 个断言，{} 个失败用例，{} 条失败断言", ran,
                 Registry::checks(), failed_tests, Registry::failures());
    return Registry::failures() == 0 ? 0 : 1;
}

}  // namespace cupel::test
