// ===========================================================================
// driver_diff_test.cpp —— F5 快速路径的差分骨架
//
// 单遍直发（fast path）落地后，它对同一输入产出的 wasm 必须与 AST 慢速路径
// **逐字节相同**（语义与产物都不允许漂移）。在 fast 路径真正实现之前，
// `--fast` 走的就是慢速路径，所以这里先建立"两条路径必须一致"的门禁：
// 一旦未来有人接上 fast 路径，这个测试会立刻变成真的差分保护。
//
// 特性：FEAT-F5-DIFF-001
// ===========================================================================

import std;
import cupel.driver;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

constexpr std::string_view kSample = R"(
import std;

add: (a: i64, b: i64) -> i64 = { return a + b; }

main: () -> int = {
    sum := 0;
    for 0 ..< 10 do (i) { sum += add(i, 1); }
    std::println("sum=(sum)$");
    return 0;
}
)";

}  // namespace

// FEAT-F5-DIFF-001：fast 与 full 两条路径的产物逐字节一致（当前 fast = full，门禁先立起来）。
CUPEL_TEST(lang, fast_full_diff_same_output) {
    cupel::driver::CompileOptions full{};
    cupel::driver::CompileOptions fast{};
    fast.fast = true;
    const auto r_full = cupel::driver::compile_text(std::string{kSample}, "diff.cc2", full);
    const auto r_fast = cupel::driver::compile_text(std::string{kSample}, "diff.cc2", fast);
    CUPEL_CHECK(r_full.ok());
    CUPEL_CHECK(r_fast.ok());
    CUPEL_CHECK_EQ(r_full.wasm.size(), r_fast.wasm.size());
    CUPEL_CHECK(r_full.wasm == r_fast.wasm);
    CUPEL_CHECK_EQ(r_full.opt_folds, r_fast.opt_folds);
}
