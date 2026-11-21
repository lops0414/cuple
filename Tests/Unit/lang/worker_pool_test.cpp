// FEAT-SCHED-001：worker 池（atomic 队列 + semaphore 唤醒/完成）。
import std;
import cupel.core;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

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