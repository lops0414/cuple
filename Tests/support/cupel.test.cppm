// cupel.test —— 自研零依赖测试框架（§18.4）。不引入任何第三方测试库。
//
// 断言失败 = 致命（§18.7）：默认立即写现场并 `exit(3)`，不进入下一个用例。
// 换来的是"返回值即判据"——`exit != 0` 有失败，`exit ∈ {3,4}` 失败在宿主层。
// 本地要一次收敛大量失败时才加 `--collect`（记录后继续，最终仍以码 3 收尾），CI 不开。
export module cupel.test;

import std;
import cupel.core.fatal;

/// 历史命名：测试侧一直写 `fatal::die`，别名让两处名字都成立。
namespace cupel::test {
namespace fatal = ::cupel::fatal;
}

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

/// `--collect`：记录失败后继续跑（本地收敛用），默认 fail-fast。
inline bool g_collect = false;

/// 可被 std::format 格式化。用 formatter 成员探测而不是真的调用 std::format：
/// 后者在 requires 里会触发 consteval 失败（MSVC 报 C7595），属于硬错误而非替换失败。
template <class T>
concept Formattable = requires(const T& v, std::format_context& ctx) {
    std::declval<std::formatter<T, char>&>().format(v, ctx);
};

/// 断言失败的唯一出口。fail-fast 时走致命设施（写现场 → exit 3）；
/// `--collect` 时只记账并继续，让一次运行暴露尽可能多的失败。
inline void fail(std::string_view what, const char* file, unsigned line,
                 std::string_view expected = {}, std::string_view actual = {}) {
    ++Registry::failures();
    if (g_collect) {
        std::println("  FAIL {}({}): {}{}{}", file, line, what,
                     expected.empty() ? "" : "  expected=", expected);
        if (!actual.empty()) std::println("       actual={}", actual);
        return;
    }
    fatal::die(fatal::Kind::check,
               fatal::Site{.where_file = file,
                           .where_line = line,
                           .what = what,
                           .expected = expected,
                           .actual = actual});
}

/// 两侧可格式化时给出具体值，否则只报告不相等。
template <class A, class B>
auto describe(const A& a, const B& b) -> std::pair<std::string, std::string> {
    if constexpr (Formattable<A> && Formattable<B>) {
        return {std::format("{}", a), std::format("{}", b)};
    } else {
        return {"<unprintable>", "<unprintable>"};
    }
}

}  // namespace detail

/// CUPEL_CHECK 的落地函数。
inline void check(bool cond, std::string_view expr, const char* file, unsigned line) {
    ++Registry::checks();
    if (cond) return;
    detail::fail(expr, file, line);
}

/// CUPEL_CHECK_EQ 的落地函数。
template <class A, class B>
void check_eq(const A& a, const B& b, std::string_view what, const char* file, unsigned line) {
    ++Registry::checks();
    if (a == b) return;
    auto [l, r] = detail::describe(a, b);
    detail::fail(what, file, line, l, r);
}

template <class A, class B>
void check_ne(const A& a, const B& b, std::string_view what, const char* file, unsigned line) {
    ++Registry::checks();
    if (!(a == b)) return;
    auto [l, r] = detail::describe(a, b);
    detail::fail(what, file, line, "!= " + l, r);
}

/// 断言"诊断码 + 行号"：§18.2 要求负向用例校验错误码而非仅"失败"。
/// 泛型实现，避免测试框架反向依赖 cupel.core。
template <class Diag, class Code>
void check_diag(const std::optional<Diag>& d, Code expected_code, unsigned expected_line,
                const char* file, unsigned line_no) {
    ++Registry::checks();
    if (!d.has_value()) {
        detail::fail("期望产生诊断，但没有", file, line_no);
        return;
    }
    if (d->code != expected_code) {
        detail::fail("错误码不符", file, line_no,
                     std::format("E#{}", std::to_underlying(expected_code)),
                     std::format("E#{}", std::to_underlying(d->code)));
    }
    if (expected_line != 0 && d->pos.line != expected_line) {
        detail::fail("错误行号不符", file, line_no, std::format("{}", expected_line),
                     std::format("{}", d->pos.line));
    }
}

/// 运行入口：`--filter=<substr>`、`--list`、`--collect`、`--die=<kind>`。
/// 返回 0（全通过）或 3（有失败）；从不返回 1——"失败的语义"只有一个码（§18.7.2）。
inline auto run_all(int argc, char** argv) -> int {
    fatal::install();  // 幂等；静态初始化已装过也不会重复

    std::string_view filter{};
    std::string_view die_kind{};
    bool list_only = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view a = argv[i];
        if (a.starts_with("--filter=")) filter = a.substr(9);
        else if (a.starts_with("--die=")) die_kind = a.substr(6);
        else if (a == "--list") list_only = true;
        else if (a == "--collect") detail::g_collect = true;
    }

    // 自测入口：故意死一次，父进程验尸（§18.7.8）。放在最前，不受 filter 影响。
    if (!die_kind.empty()) fatal::die_by_name(die_kind);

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
        fatal::set_current_test(full);
        // `CUPEL_TEST_TRACE=1`：**逐用例**把名字刷到 stderr 再跑。
        // 为什么需要它：整份套件挂住时，输出是全空的（stdout 有块缓冲，且框架只在最后
        // 打汇总），根本不知道挂在哪个用例上。定位挂起必须有一行"我跑到这儿了"。
        // 用 stderr + 显式 flush：即使进程随后被超时杀掉，已经跑到的名字也在文件里。
        static const bool trace = [] {
            // 单点豁免（§18.7.9 的口径：同一个不安全 CRT 调用只在一处压制，
            // 而不是全文件 `_CRT_SECURE_NO_WARNINGS`）——`/WX` 下 C4996 是编译错误。
#if defined(_MSC_VER)
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
            const char* v = std::getenv("CUPEL_TEST_TRACE");
#if defined(_MSC_VER)
#pragma warning(pop)
#endif
            return v != nullptr && *v != 0 && *v != '0';
        }();
        if (trace) {
            std::println(std::cerr, "[trace] {}", full);
            std::cerr.flush();
        }
        c.fn();
        ++ran;
        if (Registry::failures() != before) ++failed_tests;
    }

    if (list_only) return 0;
    std::println("---- {} 个用例执行，{} 个断言，{} 个失败用例，{} 条失败断言", ran,
                 Registry::checks(), failed_tests, Registry::failures());
    if (Registry::failures() == 0) return 0;
    // `--collect` 收敛后仍以码 3 收尾：判据只有"非 0"和"是否 3/4"两条（§18.7.2）。
    std::println("---- 存在失败断言，按契约以码 {} 退出", fatal::kExitContract);
    return fatal::kExitContract;
}

}  // namespace cupel::test

namespace {
/// 静态初始化阶段就装上（§18.7.10）：`import cupel.test;` 即自动接管，不提供手动 Install 的第二条路。
struct FatalInstaller {
    FatalInstaller() { cupel::test::fatal::install(); }
};
const FatalInstaller g_fatal_installer{};
}  // namespace
