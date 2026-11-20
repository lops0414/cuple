// 宿主门面 `cupel::VM`（§9.5 / FEAT-HOST-001..004）。
//
// 这里测的不是语言特性，而是"宿主把 VM 当库用"这条路上的四条承诺：
//   1) 三种调用（run_source / run_file / compile）各司其职，失败时诊断不丢；
//   2) `run_file` 读不到文件是可分辨的（E_RT_0406），不是一句"调用失败"；
//   3) 每次执行都是全新线性内存——模块级状态不跨次保留（这是"热重载"的真实语义）；
//   4) 经 `register_module<T>()` 注册的模块，在执行期自动绑定，宿主不必手动 bind。
import std;
import cupel.core;
import cupel.driver;
import cupel.interop;
import cupel.host;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

double host_sqrt(double x) { return std::sqrt(x); }
long long host_answer() { return 42; }

/// 与 examples/host/host_demo.cpp 同形：门面测试用的最小注册表。
struct vm_host {
    static void register_into(interop::HostRegistry& reg) {
        interop::ModuleBuilder m{reg, "host_demo"};
        m.function<&host_sqrt>("sqrt");
        m.function<&host_answer>("answer");
    }
};

}  // namespace

// ---------------------------------------------------------------------------
// FEAT-HOST-001：run_source 正常路径——输出、退出码、诊断三件都到位
// ---------------------------------------------------------------------------
CUPEL_TEST(host_vm, run_source_returns_output_and_code) {
    VM vm{};
    auto r = vm.run_source(R"(
import std;

main: () -> int = {
    std::println("hello from embedded");
    return 7;
}
)", "embedded.cp2");
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(r->code, std::int64_t{7});  // 退出码原样透传，不截断
    CUPEL_CHECK_EQ(r->output, std::string{"hello from embedded\n"});
    CUPEL_CHECK(vm.last_diagnostics().empty());
}

CUPEL_TEST(host_vm, run_source_failure_keeps_diagnostics) {
    VM vm{};
    auto r = vm.run_source("main: () -> int = {\n    y := 1\n    return 0\n}\n", "bad.cp2");
    CUPEL_CHECK(!r.has_value());
    CUPEL_CHECK(!vm.last_diagnostics().empty());  // 失败也要留下全量诊断，不只第一条
    CUPEL_CHECK_EQ(vm.last_diagnostics().front().code, ErrCode::syn_expected_token);
    // 返回值里那条是"第一条"，宿主拿来直接打日志就够
    CUPEL_CHECK_EQ(r.error().code, ErrCode::syn_expected_token);
}

CUPEL_TEST(host_vm, compile_does_not_execute) {
    VM vm{};
    auto bytes = vm.compile(R"(
import std;

main: () -> int = {
    std::println("不该看见这行");
    return 0;
}
)", "never-run.cp2");
    // compile 只给产物：没有 output 可言，也不该有任何打印
    CUPEL_CHECK(bytes.has_value());
    CUPEL_CHECK(!bytes->empty());
    CUPEL_CHECK(vm.last_diagnostics().empty());
}

// ---------------------------------------------------------------------------
// FEAT-HOST-002：run_file 读不到文件 → E_RT_0406（可分辨，不混进 E_RT_0404）
// ---------------------------------------------------------------------------
CUPEL_TEST(host_vm, run_file_missing_is_io_error) {
    VM vm{};
    auto r = vm.run_file("no_such_dir/no_such_script.cp2");
    CUPEL_CHECK(!r.has_value());
    CUPEL_CHECK_EQ(r.error().code, ErrCode::rt_script_io);
    CUPEL_CHECK(r.error().message.find("no_such_script.cp2") != std::string::npos);
}

// ---------------------------------------------------------------------------
// FEAT-HOST-003：每次执行全新线性内存——模块级状态不跨次保留
// ---------------------------------------------------------------------------
CUPEL_TEST(host_vm, module_state_does_not_survive_runs) {
    // 模块级全局：第一次跑到 1，若线性内存在两次执行间复用，第二次就会看到 2。
    constexpr std::string_view kSrc = R"(
import std;

hits: i64 = 0;

main: () -> int = {
    hits += 1;
    std::println("hits=(hits)$");
    return 0;
}
)";
    VM vm{};
    auto first = vm.run_source(std::string{kSrc}, "state.cp2");
    auto second = vm.run_source(std::string{kSrc}, "state.cp2");
    CUPEL_CHECK(first.has_value());
    CUPEL_CHECK(second.has_value());
    CUPEL_CHECK_EQ(first->output, std::string{"hits=1\n"});
    CUPEL_CHECK_EQ(second->output, std::string{"hits=1\n"});  // 不是 hits=2
}

// ---------------------------------------------------------------------------
// FEAT-HOST-004：register_module<T>() 之后执行期自动绑定（宿主不必手动 bind）
// ---------------------------------------------------------------------------
CUPEL_TEST(host_vm, registered_module_is_bound_at_run) {
    VM vm{};
    vm.register_module<vm_host>();
    CUPEL_CHECK_EQ(vm.registry().symbol_count(), std::size_t{2});

    auto r = vm.run_source(R"(
import std;
import cpp.host_demo;

main: () -> int = {
    std::println("sqrt=(host_demo::sqrt(9.0))$ answer=(host_demo::answer())$");
    return 0;
}
)", "bind.cp2");
    CUPEL_CHECK(r.has_value());  // 没绑上会是 E_LINK_0500
    CUPEL_CHECK(r->output.find("sqrt=3") != std::string::npos);
    CUPEL_CHECK(r->output.find("answer=42") != std::string::npos);
}
