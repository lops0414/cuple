// cupel —— 运行器（§1.3 解释通路）：编译 + 立即加载进内置 VM 执行。
// 用法：cupel <src.cpp2> [--check] [--stats] [--max-steps=N] [--dump-wasm]
//
// 输出流约定（§24.2）：stdout 只放**脚本自己的输出**；工具的一切输出
// （诊断、反汇编、统计、错误提示）走 stderr。这样 `cupel x.cc2 > out.txt`
// 拿到的永远是干净的程序输出，管道用法不需要任何过滤。
import std;
import cupel.core;
import cupel.core.fatal;
import cupel.driver;
import cupel.wasm;
import cupel.interp;

namespace {

struct Options {
    std::string input{};
    bool stats{false};
    bool dump_wasm{false};
    bool dump_object_kinds{false};
    bool check_only{false};
    bool opt{false};
    bool opt_stats{false};
    bool checked_bounds{false};
    bool repl{false};
    cupel::interp::RunOptions run{};
    std::vector<std::string> script_args{};
};

void usage(std::ostream& os) {
    std::println(os, "cupel —— Cupel 运行器 v0.1.0（编译 + 内置 VM 执行）");
    std::println(os, "");
    std::println(os, "用法：cupel <脚本.cc2> [脚本参数...] [选项]   有参数 → 直跑脚本（§24.1）");
    std::println(os, "      cupel                      无参数 → REPL（v0.2 交付）");
    std::println(os, "");
    std::println(os, "选项：");
    std::println(os, "  --check           只做词法/语法/语义/校验，不执行");
    std::println(os, "  --opt             常量折叠（快速优化路径的最小实现）");
    std::println(os, "  --checked-bounds  越界插桩：越界抛 std::error，可被 catch(e: std::error) 捕获");
    std::println(os, "  --opt-stats       同 --opt，并把折叠次数打到 stderr");
    std::println(os, "  --stats           打印指令数、调用栈峰值、操作数栈峰值");
    std::println(os, "  --max-steps=N     指令预算（默认 200000000，防死循环）");
    std::println(os, "  --dump-wasm       把编出的模块以 wat 形式打印到 stderr");
    std::println(os, "  --dump-object-kinds 打印每个用户类型的分类（value/resource/graph，§22.4）");
    std::println(os, "  --repl            从 stdin 逐行执行（基础 REPL，无跨行状态）");
    std::println(os, "  -h, --help        显示本帮助");
    std::println(os, "  -V, --version     打印版本号");
    std::println(os, "");
    std::println(os, "输出流：stdout 只有脚本输出；诊断/反汇编/统计/提示全走 stderr。");
    std::println(os, "退出码：0 成功 / 1 运行时错误 / 2 用法错误 / 65 编译期诊断");
}

}  // namespace

int main(int argc, char** argv) {
    cupel::fatal::install();  // §18.7：工具崩了也只写现场退出，绝不弹框
    Options opt{};
    for (int i = 1; i < argc; ++i) {
        std::string_view a{argv[i]};
        if (a == "-h" || a == "--help") {
            usage(std::cout);  // 用户主动要帮助：走 stdout，方便 `cupel -h | less`
            return 0;
        }
        if (a == "--version" || a == "-V") {
            std::println("cupel 0.1.0");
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
        if (a == "--dump-object-kinds") {
            opt.dump_object_kinds = true;
            continue;
        }
        if (a == "--repl") {
            opt.repl = true;
            continue;
        }
        if (a == "--check") {
            opt.check_only = true;
            continue;
        }
        if (a == "--opt") {
            opt.opt = true;
            continue;
        }
        if (a == "--checked-bounds") {
            opt.checked_bounds = true;
            continue;
        }
        if (a == "--opt-stats") {
            opt.opt = true;
            opt.opt_stats = true;
            continue;
        }
        if (a.starts_with("--max-steps=")) {
            // 不用 stoull：它在垃圾输入上抛异常，会把"用法错误"变成 terminate。
            // 这里要求纯十进制、非零，否则走统一的使用错误通道（退出码 2）。
            const auto digits = a.substr(12);
            std::uint64_t n = 0;
            const auto [ptr, ec] =
                std::from_chars(digits.data(), digits.data() + digits.size(), n);
            if (ec != std::errc{} || ptr != digits.data() + digits.size() || n == 0) {
                std::println(std::cerr, "cupel: --max-steps 需要一个正整数，收到 '{}'", digits);
                return 2;
            }
            opt.run.max_steps = n;
            continue;
        }
        if (!a.empty() && a.front() != '-') {
            if (opt.input.empty()) {
                opt.input = std::string{a};
            } else {
                // 脚本路径之后的非选项参数 = 脚本 argv（main(args) 读取）。
                opt.script_args.emplace_back(a);
            }
            continue;
        }
        std::println(std::cerr, "cupel: 未知选项 '{}'（-h 查看帮助）", a);
        return 2;
    }
    if (opt.repl) {
        std::string line{};
        while (std::getline(std::cin, line)) {
            if (line == ":quit" || line == ":q") break;
            if (line.empty()) continue;
            const auto src =
                "import std;\nmain: () -> int = {\n" + line + "\nreturn 0;\n}\n";
            auto c = cupel::driver::compile_text(src, "<repl>");
            if (!c.ok()) {
                cupel::driver::print_diagnostics(c.diagnostics, *c.source);
                continue;
            }
            auto vm = cupel::interp::Vm::load(std::move(c.wasm));
            if (!vm) {
                std::println(std::cerr, "cupel: REPL 装载失败：{}", vm.error().message);
                continue;
            }
            auto rc = vm->run("_start");
            if (!rc) {
                std::println(std::cerr, "cupel: REPL 运行失败：{}", rc.error().message);
                continue;
            }
            std::cout << vm->output();
            std::cout.flush();
        }
        return 0;
    }
    if (opt.input.empty()) {
        // §24.1 的 REPL 形态在 v0.2 交付（§24.3 需要会话模块 + 保留线性内存）；
        // v0.1 明确告知而不是"静默等 stdin"，否则管道用法会挂住。
        std::println(std::cerr, "cupel: 未给出脚本路径。REPL 将在 v0.2 交付，当前请用：cupel <脚本.cc2>");
        usage(std::cerr);
        return 2;
    }

    cupel::driver::CompileOptions::StageNanos stages{};
    auto compiled = cupel::driver::compile_file(opt.input, [&] {
        cupel::driver::CompileOptions co{};
        co.lower.fold_constants = opt.opt;
        co.lower.checked_bounds = opt.checked_bounds;
        co.stages = &stages;  // --stats 时打印编译各阶段耗时（§26 预算观测）
        return co;
    }());
    if (!compiled.ok()) {
        cupel::driver::print_diagnostics(compiled.diagnostics, *compiled.source);
        std::println(std::cerr, "cupel: 编译失败（{} 条诊断）", compiled.diagnostics.size());
        return 65;  // §24.1：编译期诊断用 EX_DATAERR
    }
    if (opt.check_only) {
        // `--check --stats` 也要给统计：只验不跑时，运行时那行没有意义，但编译阶段耗时正是想看的东西。
        if (opt.stats) {
            std::println(std::cerr,
                         "[cupel] 编译耗时：词法+语法 {:.1f}ms，语义 {:.1f}ms，降级 {:.1f}ms，"
                         "自校验 {:.1f}ms",
                         static_cast<double>(stages.parse) / 1e6,
                         static_cast<double>(stages.sema) / 1e6,
                         static_cast<double>(stages.lower) / 1e6,
                         static_cast<double>(stages.self_check) / 1e6);
        }
        std::println(std::cerr, "cupel: {} 通过检查（{} 字节 wasm）", opt.input,
                     compiled.wasm.size());
        return 0;
    }
    if (opt.opt_stats) {
        std::println(std::cerr, "[cupel] opt folds = {}", compiled.opt_folds);
    }

    if (opt.dump_object_kinds) {
        // §22.4：分类结果就是验收语料——`--dump-object-kinds` 与 §22.2 的八行表格逐条比对。
        // 同样落 stderr，stdout 只留脚本输出。
        std::vector<cupel::driver::ObjectKindRow> rows{compiled.object_kinds};
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.name < b.name;
        });
        for (const auto& row : rows) {
            std::println(std::cerr, "object-kind	{}	{}	{}", row.name, row.kind, row.size);
        }
    }
    if (opt.dump_wasm) {
        // 落 stderr：stdout 留给脚本自己的输出，这样
        // `cupel x.cc2 --dump-wasm > out.txt` 拿到的仍然只有程序输出。
        if (auto decoded = cupel::wasm::decode(compiled.wasm)) {
            std::println(std::cerr, "{}", cupel::wasm::disassemble(*decoded));
        }
    }

    auto vm = cupel::interp::Vm::load(std::move(compiled.wasm));
    if (!vm) {
        std::println(std::cerr, "cupel: 模块加载失败：{} {}", cupel::to_code_string(vm.error().code),
                     vm.error().message);
        return 1;
    }

    vm->set_argv(opt.script_args);
    auto rc = vm->run("_start", opt.run);
    // 脚本输出在 VM 里被捕获，这里一次性转发（保证 stdout 顺序确定）。
    std::print("{}", vm->output());
    if (!rc) {
        std::println(std::cerr, "cupel: 运行时错误 {}：{}", cupel::to_code_string(rc.error().code),
                     rc.error().message);
        return 1;
    }

    if (opt.stats) {
        const auto& st = vm->run_stats();
        std::println(std::cerr, "[cupel] 指令 {}，调用栈峰值 {}，操作数栈峰值 {}，内存 {} 字节，"
                              "阻塞宿主线程 {} 次，执行体切换 {} 次",
                     st.steps, st.max_frames, st.peak_stack, vm->memory_size(),
                     vm->blocked_host_waits(), vm->context_switches());
        std::println(std::cerr,
                     "[cupel] 编译耗时：词法+语法 {:.1f}ms，语义 {:.1f}ms，降级 {:.1f}ms，"
                     "自校验 {:.1f}ms",
                     static_cast<double>(stages.parse) / 1e6,
                     static_cast<double>(stages.sema) / 1e6,
                     static_cast<double>(stages.lower) / 1e6,
                     static_cast<double>(stages.self_check) / 1e6);
    }
    return static_cast<int>(*rc & 0x7F);
}
