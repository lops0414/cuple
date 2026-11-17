// cupel —— 运行器（§1.3 解释通路）：编译 + 立即加载进内置 VM 执行。
// 用法：cupel <src.cpp2> [--stats] [--max-steps=N] [--dump-wasm]
import std;
import cupel.core;
import cupel.driver;
import cupel.wasm;
import cupel.interp;

namespace {

struct Options {
    std::string input{};
    bool stats{false};
    bool dump_wasm{false};
    cupel::interp::RunOptions run{};
};

void usage() {
    std::println("cupel —— Cupel 运行器 v0.1.0（编译 + 内置 VM 执行）");
    std::println("");
    std::println("用法：cupel <src.cpp2> [选项]");
    std::println("");
    std::println("选项：");
    std::println("  --stats           打印指令数、调用栈峰值、操作数栈峰值");
    std::println("  --max-steps=N     指令预算（默认 200000000，防死循环）");
    std::println("  --dump-wasm       把编出的模块以 wat 形式打印到 stderr");
    std::println("  -h, --help        显示本帮助");
}

}  // namespace

int main(int argc, char** argv) {
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage();
            return 0;
        }
        if (a == "--stats") {
            opt.stats = true;
            continue;
        }
        if (a == "--dump-wasm") {
            opt.dump_wasm = true;
            continue;
        }
        if (a.starts_with("--max-steps=")) {
            opt.run.max_steps = std::stoull(std::string{a.substr(12)});
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            opt.input = std::string{a};
            continue;
        }
        std::println("cupel: 未知选项 '{}'（-h 查看帮助）", a);
        return 2;
    }
    if (opt.input.empty()) {
        usage();
        return 2;
    }

    auto compiled = cupel::driver::compile_file(opt.input);
    if (!compiled.ok()) {
        cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
        std::println("cupel: 编译失败（{} 条诊断）", compiled.diagnostics.size());
        return 1;
    }

    if (opt.dump_wasm) {
        if (auto decoded = cupel::wasm::decode(compiled.wasm)) {
            std::println("{}", cupel::wasm::disassemble(*decoded));
        }
    }

    auto vm = cupel::interp::Vm::load(std::move(compiled.wasm));
    if (!vm) {
        std::println("cupel: 模块加载失败：{} {}", cupel::to_code_string(vm.error().code),
                     vm.error().message);
        return 1;
    }

    auto rc = vm->run("_start", opt.run);
    // 脚本输出在 VM 里被捕获，这里一次性转发（保证 stdout 顺序确定）。
    std::print("{}", vm->output());
    if (!rc) {
        std::println("cupel: 运行时错误 {}：{}", cupel::to_code_string(rc.error().code),
                     rc.error().message);
        return 1;
    }

    if (opt.stats) {
        const auto& st = vm->run_stats();
        std::println("[cupel] 指令 {}，调用栈峰值 {}，操作数栈峰值 {}，内存 {} 字节",
                     st.steps, st.max_frames, st.peak_stack, vm->memory_size());
    }
    return static_cast<int>(*rc & 0x7F);
}
