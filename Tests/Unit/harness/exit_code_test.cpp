// §18.7.2 退出码契约：0 通过 / 3 契约类 / 4 内存类；以及 --collect 与 fail-fast 的交互。
//
// 判据只有两条，不需要人读日志：`exit != 0 ⇒ 有失败`；`exit ∈ {3,4} ⇒ 失败在宿主层`。
import std;
import cupel.test;
import cupel.test.child;
#include "framework.hpp"

using namespace cupel;
using namespace cupel::test;

namespace {

/// 子进程里的"受害者"用例只在拿到这个变量时才失败（否则它自己也是通过的）。
constexpr std::string_view kForceFail = "CUPEL_TEST_FORCE_FAIL";

auto run_flow(std::vector<std::string> args, bool force_fail, int timeout_ms = 5000)
    -> child::Result {
    if (force_fail) return child::run(args, {{std::string{kForceFail}, "1"}}, timeout_ms);
    return child::run(args, {}, timeout_ms);
}

}  // namespace

CUPEL_TEST(harness_exit, passing_run_exits_zero) {
    // 过滤到不存在的用例 = 零用例执行 = 全通过，码 0（不能因为"没跑"就报错）。
    auto d = run_flow({"--filter=no_such_case_zzz"}, false);
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 0);
}

CUPEL_TEST(harness_exit, list_mode_exits_zero) {
    auto d = run_flow({"--list", "--filter=harness_flow"}, false);
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 0);
    CUPEL_CHECK(d.output.contains("harness_flow.victim"));  // 列出的名字带 suite 前缀
}

CUPEL_TEST(harness_exit, collect_records_and_still_exits_3) {
    // --collect：记录后继续，最终仍以码 3 收尾（CI 不开，本地收敛才用）。
    auto d = run_flow({"--filter=harness_flow.", "--collect"}, true);
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 3);
    CUPEL_CHECK(d.output.contains("FAIL"));
    CUPEL_CHECK(d.output.contains("AFTER"));            // 后面的用例确实继续跑了
    CUPEL_CHECK(d.output.contains("2 个用例执行"));
}

CUPEL_TEST(harness_exit, fail_fast_stops_after_first_failure) {
    // 默认 fail-fast：失败即写现场退出，不进入下一个用例。
    auto d = run_flow({"--filter=harness_flow."}, true);
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 3);
    CUPEL_CHECK(d.output.contains("FATAL: check"));
    CUPEL_CHECK(!d.output.contains("AFTER"));           // 第二个用例没跑
}

// ———— 下面两个是"受害者"，被上面两个用例当子进程拉起来；平时自己跑是通过 ————

CUPEL_TEST(harness_flow, victim) {
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4996)  // getenv 的"不安全"警告与本节无关
#endif
    const char* forced = std::getenv(kForceFail.data());
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif
    if (forced == nullptr) return;
    CUPEL_CHECK_EQ(1, 2);  // 只在 CUPEL_TEST_FORCE_FAIL=1 时执行
}

CUPEL_TEST(harness_flow, after_victim) {
#if defined(_MSC_VER)
#  pragma warning(push)
#  pragma warning(disable : 4996)
#endif
    const bool forced = std::getenv(kForceFail.data()) != nullptr;
#if defined(_MSC_VER)
#  pragma warning(pop)
#endif
    if (forced) std::println("AFTER");  // collect 模式能看到它，fail-fast 模式看不到
}
