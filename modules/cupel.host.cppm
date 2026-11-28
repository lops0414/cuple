// cupel.host —— 宿主侧门面（§9.2）：把 driver / interop / interp 黏成一个可用的 VM。
//
// 定位：宿主程序只需要 `import cupel;` 然后拿 `cupel::VM`，不必自己串
// "编译 → 装载 → 绑定注册表 → 执行" 这四步（串错一步就会得到一个
// 缺注册项的 VM，症状是 E_LINK_0500 而不是"我忘了绑定"）。
//
// 依赖方向：host 在 driver/interop 之上，只被伞模块与宿主程序使用（见 check_deps.py）。
export module cupel.host;

import std;
import cupel.core;
import cupel.abi;
import cupel.driver;
import cupel.interop;
import cupel.interp;

export namespace cupel {

/// 一次运行的产出：退出码 + 脚本写到 stdout 的全部内容。
struct RunResult {
    std::int64_t code{0};
    std::string output{};
};

class VM {
public:
    /// 注册一个带 `static void register_into(interop::HostRegistry&)` 的类型：
    /// 脚本侧 `import cpp.<名字>;` 即可用（形态见 examples/host/host_demo.cpp）。
    template <class Module>
    void register_module() {
        Module::register_into(registry_);
    }

    /// 编译并运行一段源码（诊断走 `last_diagnostics()`）。
    [[nodiscard]] auto run_source(std::string text, std::string name = "<memory>")
        -> std::expected<RunResult, Diagnostic> {
        driver::CompileOptions opt{};
        opt.host = &registry_.schema();
        auto compiled = driver::compile_text(std::move(text), std::move(name), opt);
        last_diagnostics_ = compiled.diagnostics;
        if (!compiled.ok()) {
            return std::unexpected(first_error());
        }
        return execute(std::move(compiled.wasm));
    }

    /// 编译并运行一个 `.cc2` 文件。
    [[nodiscard]] auto run_file(const std::string& path)
        -> std::expected<RunResult, Diagnostic> {
        auto text = driver::read_file(path);
        if (!text) {
            // 单开一个码（E_RT_0406）："文件没读到"和"脚本要求宿主导入但没人接"
            // 是两件事，宿主侧的修法也不一样（查路径 vs 补注册项）。
            return std::unexpected(Diagnostic{ErrCode::rt_script_io, SourcePos{}, Span{0, 0},
                                              std::format("打不开脚本文件 '{}'", path)});
        }
        return run_source(std::move(*text), path);
    }

    /// 只编译（宿主想自己看产物/自己跑的时候用）。
    [[nodiscard]] auto compile(std::string text, std::string name = "<memory>")
        -> std::expected<std::vector<std::byte>, Diagnostic> {
        driver::CompileOptions opt{};
        opt.host = &registry_.schema();
        auto compiled = driver::compile_text(std::move(text), std::move(name), opt);
        last_diagnostics_ = compiled.diagnostics;
        if (!compiled.ok()) return std::unexpected(first_error());
        return compiled.wasm;
    }

    [[nodiscard]] auto last_diagnostics() const noexcept
        -> const std::vector<Diagnostic>& { return last_diagnostics_; }

    [[nodiscard]] auto registry() noexcept -> interop::HostRegistry& { return registry_; }

private:
    [[nodiscard]] auto first_error() const -> Diagnostic {
        if (last_diagnostics_.empty()) {
            return Diagnostic{ErrCode::none, SourcePos{}, Span{0, 0}, "编译失败但没有诊断"};
        }
        return last_diagnostics_.front();
    }

    auto execute(std::vector<std::byte> bytes)
        -> std::expected<RunResult, Diagnostic> {
        auto vm = interp::Vm::load(std::move(bytes));
        if (!vm) return std::unexpected(vm.error());
        vm->bind_host(&registry_.schema(), registry_.invoker(), registry_.resolver());
        auto rc = vm->run("_start");
        if (!rc) return std::unexpected(rc.error());
        return RunResult{*rc, std::string{vm->output()}};
    }

    interop::HostRegistry registry_{};
    std::vector<Diagnostic> last_diagnostics_{};
};

}  // namespace cupel
