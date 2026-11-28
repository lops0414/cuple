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

/// 运行时链接（§8）：`program` 由 `driver::compile_program` 产出，这里把每个模块装载成
/// 独立实例（各有自己的线性内存/全局），再把入口模块的**脚本模块导入**绑定到依赖模块的
/// 导出函数上，最后跑入口的 `_start`。
///
/// 这就是初稿说的"跨模块调用 = wasm `import` 函数 + 运行时链接器"：产物里的 import 段
/// 一条不动，绑定发生在实例化之后（`Vm::bind_modules`）。
/// 限制：跨模块只传标量（i32/i64/f64）——依赖模块的线性内存不同，字符串句柄没有意义。
/// `host` / `host_invoker` / `host_resolver` 可选：给了就让所有实例都能调用 `cpp.*`
/// 宿主导入（依赖模块里的 `std::println` 之类走同一套宿主注册表）。
[[nodiscard]] auto run_linked(const driver::ProgramResult& program,
                              const abi::HostSchema* host = nullptr,
                              abi::HostInvoker host_invoker = {},
                              abi::HostThunkResolver host_resolver = {})
    -> std::expected<RunResult, Diagnostic>;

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

    /// 编译 + 运行时链接 + 执行一组 `.cc2`（§8 多模块）。
    /// 入口 = 唯一定义 `main` 的模块；被 `import` 的模块各自是一个 wasm 实例，
    /// 入口的导入在装载后绑定到它们的导出上。
    [[nodiscard]] auto run_program(const std::vector<std::string>& paths)
        -> std::expected<RunResult, Diagnostic> {
        driver::CompileOptions opt{};
        opt.host = &registry_.schema();
        auto program = driver::compile_program(paths, opt);
        last_diagnostics_.clear();
        for (auto& m : program.modules) {
            for (auto& d : m.diagnostics) last_diagnostics_.push_back(std::move(d));
        }
        for (auto& d : program.diagnostics) last_diagnostics_.push_back(std::move(d));
        if (!program.ok()) return std::unexpected(first_error());
        return run_linked(program, &registry_.schema(), registry_.invoker(),
                          registry_.resolver());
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

auto run_linked(const driver::ProgramResult& program, const abi::HostSchema* host,
                abi::HostInvoker host_invoker, abi::HostThunkResolver host_resolver)
    -> std::expected<RunResult, Diagnostic> {
    if (!program.ok() || program.entry >= program.modules.size()) {
        return std::unexpected(Diagnostic{ErrCode::low_unsupported, SourcePos{}, Span{0, 0},
                                          "运行时链接：程序没有通过编译/链接检查（调用方应先打印"
                                          "全量诊断，不应把半成品交给链接器）"});
    }
    const auto& entry_mod = program.modules[program.entry];

    // 依赖模块按拓扑序在前（`compile_program` 的产物顺序），入口单独放最后。
    std::vector<const driver::ProgramModule*> deps{};
    deps.reserve(program.modules.size());
    for (std::size_t i = 0; i < program.modules.size(); ++i) {
        if (i != program.entry) deps.push_back(&program.modules[i]);
    }

    // 装载：每个模块一个独立实例（各自的线性内存/全局）。先 reserve 再 push ——
    // `bind_modules` 的闭包会捕获各 `Vm` 的地址，之后不能再搬家。
    std::vector<interp::Vm> vms{};
    vms.reserve(deps.size() + 1);
    for (const auto* d : deps) {
        auto vm = interp::Vm::load(d->wasm);
        if (!vm) return std::unexpected(vm.error());
        vms.push_back(std::move(*vm));
    }
    auto entry_vm = interp::Vm::load(entry_mod.wasm);
    if (!entry_vm) return std::unexpected(entry_vm.error());
    vms.push_back(std::move(*entry_vm));
    const auto entry_index = deps.size();

    // 链接表：依赖模块的 export → 宿主 schema（模块名 = 脚本模块名，不带 `cpp.`）。
    abi::HostSchema schema{};
    for (const auto* d : deps) {
        abi::HostModuleDesc md{};
        md.name = d->name;
        for (const auto& e : d->exports) {
            abi::HostSymbol sym{};
            sym.name = e.name;
            sym.link_name = e.name;
            bool ok = true;
            for (const auto v : e.type.params) {
                const auto s = driver::module_scalar_of(v);
                if (!s) {
                    ok = false;
                    break;
                }
                sym.params.push_back(*s);
            }
            if (ok) {
                for (const auto v : e.type.results) {
                    const auto s = driver::module_scalar_of(v);
                    if (!s) {
                        ok = false;
                        break;
                    }
                    sym.results.push_back(*s);
                }
            }
            if (!ok) {
                return std::unexpected(Diagnostic{
                    ErrCode::link_missing_host, SourcePos{}, Span{0, 0},
                    std::format("运行时链接：模块 '{}' 的导出 '{}' 签名含 f32——跨模块 ABI "
                                "暂不支持 f32（abi::Scalar 没有该类型）",
                                d->name, e.name)});
            }
            md.symbols.push_back(std::move(sym));
        }
        schema.modules.push_back(std::move(md));
    }

    struct Slot {
        std::string_view name{};
        interp::Vm* vm{};
        const driver::ProgramModule* mod{};
    };
    std::vector<Slot> slots{};
    slots.reserve(deps.size());
    for (std::size_t k = 0; k < deps.size(); ++k) {
        slots.push_back(Slot{deps[k]->name, &vms[k], deps[k]});
    }

    // 每个实例绑定一个"以自己为调用者"的分发器：跨模块调用链（A→B→C）里，B 的
    // 输出会先并入 B 的调用者 A，再由 A 的返回并入入口，顺序天然正确。
    const auto make_invoker = [&slots](interp::Vm* self) -> abi::HostInvoker {
        return [&slots, self](std::string_view mod, std::string_view sym,
                              std::span<const std::uint64_t> args) -> abi::HostResult {
            const Slot* slot = nullptr;
            for (const auto& s : slots) {
                if (s.name == mod) {
                    slot = &s;
                    break;
                }
            }
            if (slot == nullptr) {
                throw std::runtime_error(std::format("运行时链接：找不到脚本模块 '{}'", mod));
            }
            const driver::ScriptModuleExport* ex = nullptr;
            for (const auto& e : slot->mod->exports) {
                if (e.name == sym) {
                    ex = &e;
                    break;
                }
            }
            if (ex == nullptr) {
                throw std::runtime_error(
                    std::format("运行时链接：模块 '{}' 没有导出 '{}'", mod, sym));
            }
            auto rc = slot->vm->invoke(ex->func_index, args);
            if (!rc) {
                throw std::runtime_error(std::format("运行时链接：调用 '{}::{}' 失败：{}", mod, sym,
                                                     rc.error().message));
            }
            if (!slot->vm->output().empty()) {
                const std::string produced{slot->vm->output()};
                self->link_output(produced);
                slot->vm->clear_output();
            }
            abi::HostResult out{};
            if (!ex->type.results.empty()) {
                out.values[0] = *rc;
                out.count = 1;
            }
            return out;
        };
    };

    for (std::size_t k = 0; k < vms.size(); ++k) {
        // 宿主注册表（可选）：给了就让依赖模块也能调用 `cpp.*`；没有就只绑空表。
        // 脚本模块导入走 `bind_modules`（另一条通道，模块名不带 `cpp.` 前缀）。
        vms[k].bind_host(host != nullptr ? host : &schema, host_invoker, host_resolver);
        vms[k].bind_modules(make_invoker(&vms[k]));
    }

    auto rc = vms[entry_index].run("_start");
    if (!rc) return std::unexpected(rc.error());
    return RunResult{*rc, std::string{vms[entry_index].output()}};
}

}  // namespace cupel
