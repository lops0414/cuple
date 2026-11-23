// FEAT-SCHED-001：worker 池（atomic 队列 + semaphore 唤醒/完成）。
import std;
import cupel.core;
import cupel.interp;
import cupel.driver;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

// FEAT-SCHED-004：池大小解析（§6.6：默认 hardware_concurrency，环境变量可覆盖）。
CUPEL_TEST(sched, resolve_worker_count) {
    using cupel::interp::resolve_worker_count;
    CUPEL_CHECK_EQ(resolve_worker_count("", 8), 8u);       // 未设置 = hardware
    CUPEL_CHECK_EQ(resolve_worker_count("0", 8), 8u);      // 0 = 自动
    CUPEL_CHECK_EQ(resolve_worker_count("abc", 8), 8u);    // 非法 = 自动
    CUPEL_CHECK_EQ(resolve_worker_count("4", 8), 4u);      // 显式覆盖
    CUPEL_CHECK_EQ(resolve_worker_count("8", 0), 8u);      // hardware 未知时用显式值
    CUPEL_CHECK_EQ(resolve_worker_count("1000", 8), 64u);  // 硬上限
    CUPEL_CHECK_EQ(resolve_worker_count("", 0), 1u);       // 未知核数回退 1
}

CUPEL_TEST(sched, worker_pool_runs_tasks) {
    cupel::interp::WorkerPool pool{4};
    std::atomic<int> done{0};
    std::atomic<int> running{0};
    std::atomic<int> peak{0};
    for (int i = 0; i < 64; ++i) {
        pool.submit([&done, &running, &peak] {
            const auto now = running.fetch_add(1, std::memory_order_acq_rel) + 1;
            auto old = peak.load(std::memory_order_relaxed);
            while (now > old &&
                   !peak.compare_exchange_weak(old, now, std::memory_order_relaxed)) {
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            running.fetch_sub(1, std::memory_order_acq_rel);
            done.fetch_add(1, std::memory_order_acq_rel);
        });
    }
    pool.wait_idle();
    CUPEL_CHECK_EQ(done.load(), 64);
    CUPEL_CHECK(peak.load() >= 2);  // 至少两个 worker 真正并行
}

CUPEL_TEST(sched, worker_pool_single_worker_is_serial) {
    cupel::interp::WorkerPool pool{1};
    std::atomic<int> done{0};
    for (int i = 0; i < 8; ++i) {
        pool.submit([&done] { done.fetch_add(1, std::memory_order_acq_rel); });
    }
    pool.wait_idle();
    CUPEL_CHECK_EQ(done.load(), 8);
}

// FEAT-SCHED-002：fork_for_thread 共享 SharedState 的 shared 全局。
CUPEL_TEST(sched, fork_for_thread_shares_shared_globals) {
    auto cr = cupel::driver::compile_text(R"(
import std;
shared total: std::atomic<i64> = 0;
main: () -> int = {
    total.fetch_add(1);
    std::println("t=(total.load())$");
    return 0;
}
)",
                                          "fork_test.cc2");
    CUPEL_CHECK(cr.ok());
    CUPEL_CHECK(!cr.wasm.empty());
    if (!cr.ok() || cr.wasm.empty()) return;
    auto vm = cupel::interp::Vm::load(cr.wasm);
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"t=1\n"});
    auto fork = vm->fork_for_thread();
    CUPEL_CHECK(fork.run().has_value());
    CUPEL_CHECK_EQ(std::string{fork.output()}, std::string{"t=2\n"});
    CUPEL_CHECK(vm->run().has_value());
    CUPEL_CHECK_EQ(std::string{vm->output()}, std::string{"t=3\n"});
}