// §18.7.8 设施自测：父进程起子进程故意死，父进程验尸。
//
// 为什么非要子进程：致命路径的正确表现是"进程立刻没了"，在同一个进程里根本观察不到；
// 而模态框的表现是"进程不退出"——只有超时才能测出来（§18.7.4 第 6 条）。
import std;
import cupel.test;
import cupel.core.fatal;
import cupel.test.child;
#include "framework.hpp"

using namespace cupel;
using namespace cupel::test;

namespace {

/// `--die=<kind>` 起一次子进程，5 秒内必须自己退出。
auto death(std::string_view kind) -> child::Result {
    return child::run({"--die=" + std::string{kind}}, {}, 5000);
}

/// 现场三段（kind / where / call stack）齐不齐（§18.7.5 门禁 2）。
void check_evidence(const child::Result& d) {
    CUPEL_CHECK(d.trap.contains("kind: "));
    CUPEL_CHECK(d.trap.contains("call stack"));
    CUPEL_CHECK(d.output.contains("FATAL:"));
}

}  // namespace

CUPEL_TEST(harness_fatal, facility_is_installed_at_static_init) {
    // `import cupel.test;` 即接管，不提供手动 Install 的第二条路（§18.7.10）。
    CUPEL_CHECK(cupel::fatal::installed());
    CUPEL_CHECK(!child::trap_path().empty());
}

CUPEL_TEST(harness_fatal, check_failure_is_fatal_with_location) {
    auto d = death("check");
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 3);
    CUPEL_CHECK(d.output.contains("kind: check"));
    CUPEL_CHECK(d.trap.contains("what: CUPEL_CHECK(false)"));
    check_evidence(d);
}

CUPEL_TEST(harness_fatal, crt_assert_is_taken_over) {
    auto d = death("assert");
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 3);
    CUPEL_CHECK(d.trap.contains("kind: assert"));
    check_evidence(d);
}

CUPEL_TEST(harness_fatal, uncaught_exception_terminates_with_3) {
    auto d = death("terminate");
    CUPEL_CHECK(d.exited);
    CUPEL_CHECK_EQ(d.code, 3);
    CUPEL_CHECK(d.trap.contains("kind: terminate"));
    check_evidence(d);
}

CUPEL_TEST(harness_fatal, access_violation_read_is_signal_exit) {
    auto d = death("av_read");
    CUPEL_CHECK(d.exited);
#ifdef __SANITIZE_ADDRESS__
    CUPEL_CHECK(d.code == 3 || d.code == 4);
    // ASan 自行接管并打印报告，不会再走我们的 SEH 现场文件。
    (void)d.trap;
#else
    CUPEL_CHECK_EQ(d.code, 4);  // 4 = 内存/硬件类（§18.7.2）
    CUPEL_CHECK(d.trap.contains("access: read"));
    check_evidence(d);
#endif
}

CUPEL_TEST(harness_fatal, access_violation_write_is_signal_exit) {
    auto d = death("av_write");
    CUPEL_CHECK(d.exited);
#ifdef __SANITIZE_ADDRESS__
    CUPEL_CHECK(d.code == 3 || d.code == 4);
    (void)d.trap;
#else
    CUPEL_CHECK_EQ(d.code, 4);
    CUPEL_CHECK(d.trap.contains("access: write"));
    check_evidence(d);
#endif
}

CUPEL_TEST(harness_fatal, no_fatal_path_hangs_past_timeout) {
    // 唯一能测出"模态框"的用例：弹窗的表现是"不退出"，不是"报错"。
    for (std::string_view kind : {"check", "assert", "terminate", "av_read", "av_write"}) {
        auto d = death(kind);
        CUPEL_CHECK(d.exited);          // 5s 内自行退出
        CUPEL_CHECK_NE(d.code, 0);      // 且码非 0
        CUPEL_CHECK(d.ms < 5000);
    }
}
