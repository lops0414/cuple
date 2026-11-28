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
import cupel.wasm;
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

// —— 多模块（§8）测试的临时文件夹具 ——
// 模块名 = 源文件主干，所以测试用例之间用**不同前缀**避免撞车；ctest 的单元测试
// 是单进程串行，固定目录不会互相踩。
[[nodiscard]] auto link_test_dir() -> std::filesystem::path {
    const auto dir = std::filesystem::temp_directory_path() / "cupel_link_tests";
    std::error_code ec{};
    std::filesystem::create_directories(dir, ec);
    return dir;
}

[[nodiscard]] auto write_text_file(const std::string& name, std::string_view text) -> std::string {
    const auto path = link_test_dir() / name;
    std::error_code ec{};
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return path.string();
}

void write_wasm_file(const std::string& name, const std::vector<std::byte>& bytes) {
    const auto path = link_test_dir() / name;
    std::error_code ec{};
    std::filesystem::create_directories(path.parent_path(), ec);
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
}

[[nodiscard]] auto has_diag(const std::vector<Diagnostic>& diags, ErrCode code,
                            std::string_view needle) -> bool {
    return std::ranges::any_of(diags, [&](const Diagnostic& d) {
        return d.code == code && d.message.find(needle) != std::string::npos;
    });
}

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
)", "embedded.cc2");
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(r->code, std::int64_t{7});  // 退出码原样透传，不截断
    CUPEL_CHECK_EQ(r->output, std::string{"hello from embedded\n"});
    CUPEL_CHECK(vm.last_diagnostics().empty());
}

CUPEL_TEST(host_vm, run_source_failure_keeps_diagnostics) {
    VM vm{};
    auto r = vm.run_source("main: () -> int = {\n    y := 1\n    return 0\n}\n", "bad.cc2");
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
)", "never-run.cc2");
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
    auto r = vm.run_file("no_such_dir/no_such_script.cc2");
    CUPEL_CHECK(!r.has_value());
    CUPEL_CHECK_EQ(r.error().code, ErrCode::rt_script_io);
    CUPEL_CHECK(r.error().message.find("no_such_script.cc2") != std::string::npos);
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
    auto first = vm.run_source(std::string{kSrc}, "state.cc2");
    auto second = vm.run_source(std::string{kSrc}, "state.cc2");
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
)", "bind.cc2");
    CUPEL_CHECK(r.has_value());  // 没绑上会是 E_LINK_0500
    CUPEL_CHECK(r->output.find("sqrt=3") != std::string::npos);
    CUPEL_CHECK(r->output.find("answer=42") != std::string::npos);
}

// ===========================================================================
// 多模块：编译 → 链接 → 运行时绑定（§8 / TODO §24 "cupelc 模块编译/链接"）
//
// 逆向验证方式（每条都写明）：
//   * 去掉 direct 的模块导出/导入分支，用例①会在编译期报"模块没有导出"或输出为空；
//   * 去掉符号/模块检查，用例②③会拿不到 E_SEMA_0200；
//   * 去掉重复定义检查，用例④会静默产出后一个定义（run_program 反而成功）；
//   * 去掉链接期签名比对，用例⑤会"链接通过"（--link 检查退化成空转）。
// ===========================================================================

CUPEL_TEST(host_vm, run_program_links_modules_and_prints) {
    // ① 两文件真的跑出正确输出：math.cc2 的 add/scale/hello 被 app.cc2 import 并调用。
    const auto math = write_text_file("link_math.cc2", R"(module link_math;
import std;

add: (a: int, b: int) -> int = {
    return a + b;
}

scale: (x: int) -> int = {
    return x * 3;
}

hello: () -> int = {
    std::println("from math");
    return 1;
}
)");
    const auto app = write_text_file("link_app.cc2", R"(module link_app;
import std;
import link_math;

main: () -> int = {
    total := link_math::add(2, 3);
    std::println("sum = {}", total);
    link_math::hello();
    std::println("scaled = {}", link_math::scale(total));
    return 0;
}
)");
    VM vm{};
    auto r = vm.run_program({app, math});
    CUPEL_CHECK(r.has_value());
    CUPEL_CHECK_EQ(r->code, std::int64_t{0});
    // 依赖模块自己的 println 按**调用位置**并入输出（link_output 通路）。
    CUPEL_CHECK_EQ(r->output, std::string{"sum = 5\nfrom math\nscaled = 15\n"});

    // 逆向证据：入口产物里**必须**是 wasm import（不是把依赖函数偷编进入口）。
    auto program = driver::compile_program({app, math});
    CUPEL_CHECK(program.ok());
    bool entry_imports_add = false;
    bool dep_exports_scale = false;
    for (const auto& m : program.modules) {
        auto decoded = wasm::decode(m.wasm);
        CUPEL_CHECK(decoded.has_value());
        if (!decoded) continue;
        if (m.name == "link_app") {
            for (const auto& imp : decoded->imports) {
                if (imp.module == "link_math" && imp.name == "add") entry_imports_add = true;
            }
        }
        if (m.name == "link_math") {
            for (const auto& e : decoded->exports) {
                if (e.name == "scale" && e.kind == wasm::ExternKind::func) dep_exports_scale = true;
            }
        }
    }
    CUPEL_CHECK(entry_imports_add);   // 去掉 import 发射 → 依赖调用变成未声明函数/本地 call
    CUPEL_CHECK(dep_exports_scale);   // 去掉 export_all → 依赖模块只有 _start/main
}

CUPEL_TEST(host_vm, run_program_reports_missing_module) {
    // ②a `import` 了一个不存在的模块：错误码 + 位置（import 那一行）。
    const auto app = write_text_file("link_missing_module_app.cc2", R"(module link_missing_module_app;
import std;
import link_no_such_module;

main: () -> int = {
    std::println("never");
    return 0;
}
)");
    VM vm{};
    auto r = vm.run_program({app});
    CUPEL_CHECK(!r.has_value());
    const auto& diags = vm.last_diagnostics();
    // 缺模块是**链接域**错误（E_LINK_0501），不是语义错误——修法在命令行输入而不是脚本。
    CUPEL_CHECK(has_diag(diags, ErrCode::link_missing_module, "link_no_such_module"));
    // 第 3 行（`module ...;` 占第 1 行之后，import 落在这里）——位置必须指到那条 import。
    CUPEL_CHECK(std::ranges::any_of(diags, [](const Diagnostic& d) { return d.pos.line == 3; }));
}

CUPEL_TEST(host_vm, run_program_reports_missing_symbol) {
    // ②b 模块存在但没有这个导出：指到调用点，不是一句"未声明的函数"。
    const auto math = write_text_file("link_missing_symbol_math.cc2", R"(module link_missing_symbol_math;
import std;

add: (a: int, b: int) -> int = {
    return a + b;
}
)");
    const auto app = write_text_file("link_missing_symbol_app.cc2", R"(module link_missing_symbol_app;
import std;
import link_missing_symbol_math;

main: () -> int = {
    x := link_missing_symbol_math::nope(1, 2);
    std::println("{}", x);
    return 0;
}
)");
    VM vm{};
    auto r = vm.run_program({app, math});
    CUPEL_CHECK(!r.has_value());
    const auto& diags = vm.last_diagnostics();
    CUPEL_CHECK(has_diag(diags, ErrCode::link_missing_export, "没有导出"));
    CUPEL_CHECK(has_diag(diags, ErrCode::link_missing_export, "nope"));
    // 调用点在 `module`/`import` 之后：第 6 行（模块声明占掉第 1 行）。
    CUPEL_CHECK(std::ranges::any_of(diags, [](const Diagnostic& d) { return d.pos.line == 6; }));
}

CUPEL_TEST(host_vm, run_program_reports_duplicate_definition) {
    // ③a 同一模块里两个同名函数 = 重复导出：直发路径必须报 E_SEMA_0204（旧实现静默覆盖）。
    const auto app = write_text_file("link_dup_def.cc2", R"(module link_dup_def;
import std;

f: () -> int = {
    return 1;
}

f: () -> int = {
    return 2;
}

main: () -> int = {
    std::println("{}", f());
    return 0;
}
)");
    VM vm{};
    auto r = vm.run_program({app});
    CUPEL_CHECK(!r.has_value());
    CUPEL_CHECK(has_diag(vm.last_diagnostics(), ErrCode::sema_duplicate_symbol, "重复定义"));
}

CUPEL_TEST(host_vm, run_program_reports_duplicate_module_name) {
    // ③b 两个输入主干同名（不同目录）= 两张同名导出表，`import` 无法决议。
    const auto a = write_text_file("dup/dupmod.cc2", "import std;\n\nmain: () -> int = { return 0; }\n");
    const auto b = write_text_file("dup2/dupmod.cc2", "import std;\n\nmain: () -> int = { return 1; }\n");
    VM vm{};
    auto r = vm.run_program({a, b});
    CUPEL_CHECK(!r.has_value());
    CUPEL_CHECK(has_diag(vm.last_diagnostics(), ErrCode::sema_duplicate_symbol, "模块名"));
}

CUPEL_TEST(host_vm, link_check_reports_signature_mismatch) {
    // ④ 链接期签名不匹配（`--link` 的核心判据）：
    //    app.wasm 按 v1 的 sig_math::add(i32,i32)->i32 编译；链接时给的是 v2
    //    sig_math::add(i64,i64)->i64 —— 导入/导出表对不上，必须报出来。
    //    依赖模块用 `export_all` 编成 .wasm（等价 CLI 的 `cupelc foo.cc2 --export-all`）。
    const auto v1_src = std::string{R"(module sig_math;
import std;

add: (a: int, b: int) -> int = {
    return a + b;
}
)"};
    driver::CompileOptions dep_opt{};
    dep_opt.export_all = true;
    auto v1 = driver::compile_text(v1_src, "sig_math.cc2", dep_opt);
    CUPEL_CHECK(v1.ok());
    write_wasm_file("sigv1/sig_math.wasm", v1.wasm);

    const auto app_src = write_text_file("sig_app.cc2", R"(module sig_app;
import std;
import sig_math;

main: () -> int = {
    std::println("sum = {}", sig_math::add(2, 3));
    return 0;
}
)");
    // 编译 app：依赖是**预编译**的 v1 .wasm（模块名 = 文件主干 sig_math）。
    auto prog = driver::compile_program(
        {app_src, (link_test_dir() / "sigv1" / "sig_math.wasm").string()});
    CUPEL_CHECK(prog.ok());
    CUPEL_CHECK(prog.entry != driver::kNoModule);
    write_wasm_file("sigv1/sig_app.wasm", prog.modules[prog.entry].wasm);

    // v2：同样叫 sig_math，但签名换成 i64。
    const auto v2_src = std::string{R"(import std;

add: (a: i64, b: i64) -> i64 = {
    return a + b;
}
)"};
    auto v2 = driver::compile_text(v2_src, "sig_math.cc2", dep_opt);
    CUPEL_CHECK(v2.ok());
    write_wasm_file("sigv2/sig_math.wasm", v2.wasm);

    // 只做链接检查：app 的导入表 ↔ v2 的导出表。
    driver::CompileOptions link_opt{};
    link_opt.link_only = true;
    auto checked = driver::compile_program(
        {(link_test_dir() / "sigv1" / "sig_app.wasm").string(),
         (link_test_dir() / "sigv2" / "sig_math.wasm").string()},
        link_opt);
    CUPEL_CHECK(!checked.ok());
    bool mismatch = false;
    for (const auto& m : checked.modules) {
        if (has_diag(m.diagnostics, ErrCode::link_signature_mismatch, "签名不匹配")) mismatch = true;
    }
    CUPEL_CHECK(mismatch);
}