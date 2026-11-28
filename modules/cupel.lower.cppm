// cupel.lower —— AST → wasm 模块（结构化控制流、常量折叠、字符串池、内建调用展开）。
// 设计依据：draft §12 lowering 流水线；§3.2 指令选择表。
// 产物是标准 .wasm（可用任何符合规范的校验器/反汇编器处理）。
export module cupel.lower;

import std;
import cupel.core;
import cupel.syntax;
import cupel.sema;
import cupel.wasm;
import cupel.abi;

export namespace cupel::lower {

struct LowerOptions {
    /// 线性内存初始页数（1 页 = 64 KiB）。字符串池放入其中。
    std::uint32_t memory_pages = 1;
    /// 是否写入合法的自定义节 cupel.gcmap（v0.1 为空节，证明机制通）。
    bool emit_gcmap{true};
    /// 常量折叠（快速优化路径；默认关，CLI `--opt` 打开）。
    bool fold_constants{false};
    /// 越界插桩（§23.5，CLI `--checked-bounds`）：越界时抛 `std::error`（message 字符串），
    /// 脚本可用 `catch(e: std::error) { e.message() }` 捕获。默认关：越界是 wasm trap（不可捕获）。
    bool checked_bounds{false};
    /// 宿主注册表（§9）：有它才能为 `mod::f(...)` 发 import。
    /// 为空而脚本里用了宿主符号 → sema 已经报过错，这里只会遇到内部不一致。
    const cupel::abi::HostSchema* host{nullptr};
};

struct LowerResult {
    std::vector<std::byte> wasm{};
    std::vector<Diagnostic> diagnostics{};
    bool has_start{false};
    /// `--opt` 折叠次数（--opt-stats 用）。
    std::size_t opt_folds{0};

    [[nodiscard]] auto ok() const noexcept -> bool { return diagnostics.empty(); }
};

/// 把已通过语义分析的 AST 降级为标准 wasm 模块。
[[nodiscard]] auto lower(cupel::syntax::Ast& ast, const cupel::sema::SemaResult& sema,
                         LowerOptions options = {},
                         const cupel::SourceFile* source = nullptr) -> LowerResult;

}  // namespace cupel::lower

// ————————————————————————————————————————————————————————————————
// 实现
// ————————————————————————————————————————————————————————————————

namespace cupel::lower {

namespace {

/// `/WX`（ci 预设）下 MSVC 会对 `getenv` 报 C4996"不安全"。它在这里只读环境变量、不写缓冲，
/// 所以就地豁免；抽成助手是为了**一处豁免、三处使用**，不再散落 pragma。
[[nodiscard]] inline auto env_flag(const char* name) noexcept -> bool {
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4996)
#endif
    const bool on = std::getenv(name) != nullptr;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
    return on;
}

using namespace cupel::syntax;
// 编译时间预算（§26）的细粒度观测：CUPEL_PROFILE_LOWER=1 时累计每函数的
// 预扫描（帧槽/scratch/克隆需求）与发射（指令生成）耗时，在 lower() 返回前打到 stderr。
std::uint64_t g_lower_prescan_ns = 0;
std::uint64_t g_lower_emit_ns = 0;
std::uint64_t g_lower_func_count = 0;
using cupel::wasm::CodeBuilder;
using cupel::wasm::ModuleBuilder;
using WOp = cupel::wasm::Op;
using cupel::wasm::ValType;

[[nodiscard]] auto is_void(const Ast& ast, TypeId t) -> bool {
    return t == 0 || ast.type(t).prim == Prim::void_;
}

class Lowerer {
public:
    Lowerer(Ast& ast, const sema::SemaResult& sema, LowerOptions opt, const SourceFile* src)
        : ast_(ast), sema_(sema), opt_(opt), src_(src) {}

    /// 常量折叠（`--opt`）：只折叠字面量算术，保持节点类型不变。
    void fold_constants(NodeId id) {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) fold_constants(c);
        auto& n = ast_.node(id);
        if (n.kind == NodeKind::unary && n.op == Op::neg) {
            const auto c = n.first_child;
            if (c != kNoNode && ast_.node(c).kind == NodeKind::int_lit) {
                const auto v = ast_.int_at(ast_.node(c).a);
                n.kind = NodeKind::int_lit;
                n.a = ast_.add_int(-v);
                ++fold_count_;
            }
            return;
        }
        if (n.kind == NodeKind::binary && n.first_child != kNoNode) {
            const auto lb = n.first_child;
            const auto rb = ast_.node(lb).next_sibling;
            if (rb != kNoNode && ast_.node(lb).kind == NodeKind::bool_lit &&
                ast_.node(rb).kind == NodeKind::bool_lit &&
                (n.op == Op::logical_and || n.op == Op::logical_or)) {
                const bool a = ast_.node(lb).a != 0;
                const bool b = ast_.node(rb).a != 0;
                n.kind = NodeKind::bool_lit;
                n.a = (n.op == Op::logical_and ? (a && b) : (a || b)) ? 1u : 0u;
                ++fold_count_;
                return;
            }
        }
        if (n.kind == NodeKind::unary && n.op == Op::logical_not &&
            n.first_child != kNoNode && ast_.node(n.first_child).kind == NodeKind::bool_lit) {
            n.kind = NodeKind::bool_lit;
            n.a = ast_.node(n.first_child).a == 0 ? 1u : 0u;
            ++fold_count_;
            return;
        }
        if (n.kind != NodeKind::binary) return;
        const auto l = n.first_child;
        if (l == kNoNode) return;
        const auto r = ast_.node(l).next_sibling;
        if (r == kNoNode) return;
        const auto& ln = ast_.node(l);
        const auto& rn = ast_.node(r);
        // 字符串字面量拼接折叠：`"a" + "b"` → `"ab"`。
        if (n.op == Op::add && ln.kind == NodeKind::string_lit &&
            rn.kind == NodeKind::string_lit) {
            std::string s{ast_.string_at(ln.a)};
            s += ast_.string_at(rn.a);
            n.kind = NodeKind::string_lit;
            n.a = ast_.add_string(s);
            ++fold_count_;
            return;
        }
        if (ln.kind != NodeKind::int_lit || rn.kind != NodeKind::int_lit) return;
        const auto a = ast_.int_at(ln.a);
        const auto b = ast_.int_at(rn.a);
        std::int64_t v = 0;
        switch (n.op) {
            case Op::add: v = static_cast<std::int64_t>(static_cast<std::uint64_t>(a) +
                                                       static_cast<std::uint64_t>(b)); break;
            case Op::sub: v = static_cast<std::int64_t>(static_cast<std::uint64_t>(a) -
                                                       static_cast<std::uint64_t>(b)); break;
            case Op::mul: v = static_cast<std::int64_t>(static_cast<std::uint64_t>(a) *
                                                       static_cast<std::uint64_t>(b)); break;
            case Op::div: if (b == 0) return; v = a / b; break;
            case Op::mod: if (b == 0) return; v = a % b; break;
            case Op::eq: n.kind = NodeKind::bool_lit; n.a = a == b ? 1u : 0u; ++fold_count_; return;
            case Op::ne: n.kind = NodeKind::bool_lit; n.a = a != b ? 1u : 0u; ++fold_count_; return;
            case Op::lt: n.kind = NodeKind::bool_lit; n.a = a < b ? 1u : 0u; ++fold_count_; return;
            case Op::le: n.kind = NodeKind::bool_lit; n.a = a <= b ? 1u : 0u; ++fold_count_; return;
            case Op::gt: n.kind = NodeKind::bool_lit; n.a = a > b ? 1u : 0u; ++fold_count_; return;
            case Op::ge: n.kind = NodeKind::bool_lit; n.a = a >= b ? 1u : 0u; ++fold_count_; return;
            default: return;
        }
        n.kind = NodeKind::int_lit;
        n.a = ast_.add_int(v);
        ++fold_count_;
    }

    auto run() -> LowerResult {
        const auto t_run0 = std::chrono::steady_clock::now();
        if (opt_.fold_constants) fold_constants(ast_.root());
        // §2.9：闭包信息要在 prescan 之前定下来（导入/全局都按它决定）。
        for (const auto& info : sema_.funcs) {
            func_info_[info.decl] = &info;
            if (!info.captures.empty()) has_closures_ = true;
        }
        prescan_imports();
        const auto t_run1 = std::chrono::steady_clock::now();

        for (const auto& info : sema_.funcs) {
            if (info.has_sret) sret_funcs_.emplace(info.decl, info.sret_type);
            for (auto c = ast_.node(info.decl).first_child; c != kNoNode;
                 c = ast_.node(c).next_sibling) {
                if (ast_.node(c).kind == NodeKind::param &&
                    (ast_.node(c).flags & kFlagVariadic) != 0) {
                    // 类型包展开形参（`xs: Ts...`）在实例化时已被 expand_pack_params
                    // 展开成 N 个普通参数（flags 清掉），所以这里的「变长」只指
                    // 值变长（`xs...: T`）——它的类型是**具体类型**而不是类型包名。
                    const auto pt = ast_.node(c).b;
                    const bool concrete = pt != kInvalidType;
                    if (concrete) {
                        variadic_funcs_.insert(info.decl);
                        break;
                    }
                }
            }
        }

        // 0) 抛出性分析：决定哪些函数需要展开保护帧（§23.4）
        compute_can_throw();

        // 1) 声明全部用户函数（先给索引，后填函数体，才能互相调用）
        func_types_.reserve(sema_.funcs.size() * 2);
        func_index_.reserve(sema_.funcs.size() * 2);
        for (const auto& info : sema_.funcs) {
            cupel::wasm::FuncType ft{};
            for (std::uint32_t i = 0; i < info.param_count; ++i) {
                ft.params.push_back(info.slot_types[i]);
            }
            if (!info.return_types.empty()) {
                // F22 多值返回：wasm 函数签名直接带多个 result（与宿主导入的多结果同机制）。
                for (const auto rt : info.return_types) {
                    ft.results.push_back(sema::to_valtype(ast_.type(rt)));
                }
            } else if (!is_void(ast_, info.return_type) && !info.has_sret) {
                ft.results.push_back(sema::to_valtype(ast_.type(info.return_type)));
            }
            // §22.3.1 第 5 条：标量 out = 额外的返回值，按声明顺序追加在**显式返回值之后**。
            // 形参本身不占 wasm 参数位（调用方不传值），函数体里是普通局部。
            for (const auto p : info.out_params) {
                ft.results.push_back(sema::to_valtype(ast_.type(ast_.node(p).b)));
            }
            // F22 标量 inout = "进 + 出"：形参**占 wasm 参数位**（调用方把当前值传进来），
            // 结束时的局部值再追加到 results 末尾（out 组之后），调用点写回。
            for (const auto p : info.inout_params) {
                ft.results.push_back(sema::to_valtype(ast_.type(ast_.node(p).b)));
            }
            func_types_[info.decl] = ft;
            func_index_[info.decl] = mb_.declare_func(ft);
        }
        funcs_declared_ = true;
        build_vtables();
        build_funcref_table();

        // 1.5) 模块级变量（§6.3）：0 号索引留给帧指针，用户全局从 1 开始。
        // 帧指针的基址要等数据段与帧大小定下来才知道，所以这里只占位、稍后回填。
        const bool has_user_globals = !sema_.globals.empty();
        static_obj_addr_.assign(sema_.globals.size(), kNoSlot);
        static_dtor_fn_.assign(sema_.globals.size(), kNoSlot);
        if (has_user_globals) {
            (void)mb_.add_global(cupel::wasm::Global{cupel::wasm::ValType::i32, true, 0});
            for (std::uint32_t gi = 0; gi < sema_.globals.size(); ++gi) {
                const auto& g = sema_.globals[gi];
                const auto vt = sema::to_valtype(ast_.type(g.type));
                auto bits = g.init_bits;
                const bool user_object =
                    ast_.type(g.type).prim == Prim::user && !is_managed(g.type);
                if (user_object) {
                    // §22.3.1 第 6 条：非托管用户类型（模块级变量与 `static` 局部）
                    // = 数据区里的静态槽，wasm global 存槽地址。槽在 `kDataBase`
                    // 之后、方法表/字符串池之前，零初始化 ⇒ "默认初值"即全零。
                    const auto* gti = type_info(g.type);
                    const auto sz = gti != nullptr ? gti->size : 8u;
                    const auto al = gti != nullptr ? gti->align : 8u;
                    const auto a = static_cast<std::uint32_t>((obj_area_ + al - 1) / al * al);
                    const auto addr = static_cast<std::uint32_t>(kDataBase) + a;
                    obj_area_ = a + sz;
                    bits = addr;
                    if (g.is_static_local) {
                        // 条件初始化：仅在 guard 的成功分支里就地构造，退出期按
                        // 初始化顺序逆序销毁（`static_register` 登记，见 interp）。
                        static_obj_addr_[gi] = addr;
                    } else {
                        global_obj_addr_.emplace_back(gi, addr);
                    }
                }
                if (vt == cupel::wasm::ValType::i32) bits &= 0xFFFF'FFFFull;
                user_globals_.push_back(mb_.add_global(cupel::wasm::Global{vt, true, bits}));
                // `static` 局部多一个 guard 全局（i32，0 = 未初始化）。guard 紧跟在
                // 存储全局之后，下标单独记下来；真正的初值在首次执行到声明时写入。
                static_guard_of_.push_back(kNoSlot);
                if (g.is_static_local) {
                    static_guard_of_.back() = mb_.add_global(
                        cupel::wasm::Global{cupel::wasm::ValType::i32, true, 0});
                }
            }
            obj_area_ = (obj_area_ + 15u) / 16u * 16u;
            data_base_ = static_cast<std::uint32_t>(kDataBase) + obj_area_;
        }
        // 1.6) §22.3.1 第 6 条：`static` 局部用户对象的退出期析构 thunk。
        // 先只**声明**（函数索引空间在函数体降级前固定下来），函数体等全部用户函数
        // 降级完再定义（见下面 2.5）：thunk 里要调用按需生成的完整析构函数，
        // 那套生成器只在函数体降级期间可用（依赖 func_index_ 已就绪）。
        for (std::uint32_t gi = 0; gi < sema_.globals.size(); ++gi) {
            if (static_obj_addr_[gi] == kNoSlot) continue;
            if (!needs_destroy(sema_.globals[gi].type)) continue;
            static_dtor_fn_[gi] =
                mb_.declare_func(cupel::wasm::FuncType{{cupel::wasm::ValType::i32}, {}});
        }
        if (has_closures_) {
            // §2.9 闭包环境指针：每次间接调用前由调用点写入，函数体序言读进局部。
            // 不变式与用户全局一致：0 号全局是帧指针占位；没有用户全局时这里补一个，
            // 保证闭包环境全局的下标在所有分支上都是「用户全局数 + 1」。
            if (!has_user_globals) {
                (void)mb_.add_global(cupel::wasm::Global{cupel::wasm::ValType::i32, true, 0});
            }
            closure_env_global_ =
                mb_.add_global(cupel::wasm::Global{cupel::wasm::ValType::i32, true, 0});
        }

        const auto t_run2 = std::chrono::steady_clock::now();
        static const bool kLowerProfile = env_flag("CUPEL_LOWER_PROFILE");
        if (kLowerProfile) {
            const auto us = [&](auto a, auto b) {
                return static_cast<double>(
                           std::chrono::duration_cast<std::chrono::microseconds>(b - a).count()) /
                       1000.0;
            };
            std::println(std::cerr, "[lower] prescan={}ms decl={}ms", us(t_run0, t_run1),
                         us(t_run1, t_run2));
        }
        // 2) 逐个函数降级函数体
        for (const auto& info : sema_.funcs) lower_function(info);
        // 2.5) `static` 退出期析构 thunk 的函数体：`dtor(addr)` → 完整析构该对象。
        // 必须在所有用户函数体之后：`destroy_fn_of` 按需声明/定义内部函数，
        // 依赖 `func_index_`（用户析构）已全部就绪。
        for (std::uint32_t gi = 0; gi < sema_.globals.size(); ++gi) {
            if (static_dtor_fn_[gi] == kNoSlot) continue;
            const auto type_index = type_idx(sema_.globals[gi].type);
            if (type_index == sema::kNoType) continue;
            CodeBuilder tcb{};
            auto* saved_cb = cb_;
            auto saved_ctrl = std::move(ctrl_);
            ctrl_.clear();
            cb_ = &tcb;
            cb_->local_get(0);
            const auto fn = destroy_fn_of(type_index);
            if (fn != kNoImport) cb_->call(fn);
            tcb.end();
            cb_ = saved_cb;
            ctrl_ = std::move(saved_ctrl);
            mb_.define_func(static_dtor_fn_[gi], {}, std::move(tcb).take());
        }
        const auto t_run3 = std::chrono::steady_clock::now();
        if (kLowerProfile) {
            const auto us = [&](auto a, auto b) {
                return static_cast<double>(
                           std::chrono::duration_cast<std::chrono::microseconds>(b - a).count()) /
                       1000.0;
            };
            std::println(std::cerr, "[lower] bodies={}ms", us(t_run2, t_run3));
        }

        // 3) 数据段 = 方法表（头部，地址已用于 vptr）+ 字符串池；内存页数按需扩大
        if (!vt_blob_.empty() || !string_blob_.empty()) {
            std::vector<std::uint8_t> bytes{vt_blob_};
            bytes.insert(bytes.end(), string_blob_.begin(), string_blob_.end());
            (void)mb_.add_data(data_base_, std::move(bytes));
        }
        const std::uint64_t need = static_cast<std::uint64_t>(data_base_) + vt_blob_.size() +
                                   string_blob_.size();
        auto pages = static_cast<std::uint32_t>((need + 0xFFFFu) / 0x10000u);
        if (pages == 0) pages = 1;
        pages = std::max(pages, opt_.memory_pages);
        // 帧区（阴影栈）放在数据段之后：对象实例、成员字段都在这里（§4 对象模型）
        frame_base_ = static_cast<std::uint32_t>((need + 15u) & ~15ull);
        // 只有确实用到帧内对象槽时才预留帧区并导出帧指针全局：
        // 纯标量程序不该因为"将来可能有对象"而多吃 64KiB 与一个全局。
        if (max_frame_bytes_ > 0) {
            const std::uint64_t frame_bytes = std::max<std::uint64_t>(max_frame_bytes_, 64 * 1024);
            pages = std::max(pages, static_cast<std::uint32_t>(
                                        (frame_base_ + frame_bytes + 0xFFFFull) / 0x10000ull));
            // 全局 0 号：帧指针（i32，可变）。函数序言/尾声维护它。
            if (has_user_globals || has_closures_) {
                mb_.set_global_init(0, frame_base_);
            } else {
                (void)mb_.add_global(cupel::wasm::Global{cupel::wasm::ValType::i32, true, frame_base_});
            }
        }
        // §3.4/§6：线性内存上限是 wasm 规范上限（65536 页 = 4 GiB），**不是** min+16。
        // 旧实现硬编码 `pages + 16`（≈1.06 MiB），任何超过约 3 万个 GC 对象的程序都会在
        // 运行时直接 `E_RT_0402 堆耗尽`。真实上限由运行期按需 grow（`LinearMemory::reserve`
        // 是 realloc 语义，不会一上来就占满 4 GiB）。
        mb_.set_memory(pages, 65536);  // 65536 页 = 4 GiB（wasm 规范上限）

        // 4) 导出 main。`_start` 包装器负责两件事：
        //    ① main(args) 时把 argv_vector 的 12 字节头作为实参；
        //    ② §22.3.1 第 6 条：程序退出时按**逆序**销毁模块级用户类型变量
        //       （对象全局的静态槽在 kDataBase..data_base_ 区，析构走用户 operator=(move this)）。
        if (auto it = main_index(); it) {
            auto start_index = *it;
            bool main_takes_args = false;
            for (const auto& info : sema_.funcs) {
                if (ast_.name_text(ast_.node(info.decl).a) != "main") continue;
                main_takes_args = info.param_count != 0;
                break;
            }
            std::uint32_t exit_index = kNoImport;
            if (!global_obj_addr_.empty()) {
                const auto idx = mb_.declare_func(cupel::wasm::FuncType{{}, {}});
                CodeBuilder ecb{};
                auto* saved_cb = cb_;
                auto saved_ctrl = std::move(ctrl_);
                ctrl_.clear();
                cb_ = &ecb;
                // 按声明序**逆序**（后构造的先析构）。`global_obj_addr_` 与 sema 下标
                // 成对存放：旧实现用紧凑数组下标直接索引 sema_.globals，只要前面
                // 有标量全局就会错位（把标量当对象析构、真正的对象反而漏掉）。
                for (std::size_t i = global_obj_addr_.size(); i-- > 0;) {
                    const auto [gi, addr] = global_obj_addr_[i];
                    const auto tidx = type_idx(sema_.globals[gi].type);
                    if (tidx == sema::kNoType) continue;
                    const auto fn = destroy_fn_of(tidx);
                    if (fn == kNoImport) continue;
                    cb_->i32_const(static_cast<std::int32_t>(addr));
                    cb_->call(fn);
                }
                cb_ = saved_cb;
                ctrl_ = std::move(saved_ctrl);
                ecb.end();
                mb_.define_func(idx, {}, std::move(ecb).take());
                exit_index = idx;
            }
            if (main_takes_args || exit_index != kNoImport) {
                const auto idx = mb_.declare_func(cupel::wasm::FuncType{{}, {}});
                CodeBuilder wcb{};
                if (main_takes_args) wcb.call(rt_index(abi::Rt::argv_vector));
                wcb.call(*it);
                // main 的返回值丢弃：`_start` 无返回值（与 C 的 main 对齐）。
                for (const auto& info : sema_.funcs) {
                    if (ast_.name_text(ast_.node(info.decl).a) != "main") continue;
                    if (const auto mit = func_types_.find(info.decl);
                        mit != func_types_.end() && !mit->second.results.empty()) {
                        wcb.op(cupel::wasm::Op::drop);
                    }
                    break;
                }
                if (exit_index != kNoImport) wcb.call(exit_index);
                wcb.end();
                mb_.define_func(idx, {}, std::move(wcb).take());
                start_index = idx;
            }
            mb_.add_export("_start", cupel::wasm::ExternKind::func, start_index);
            mb_.add_export("main", cupel::wasm::ExternKind::func, *it);
            result_.has_start = true;
        }

        // 4.5) §9.4 宿主 thunk 异常通道：确保 `std::error` 的 tag 存在并随产物带出下标。
        //
        // 只要模块里有宿主**函数**导入，宿主就可能抛 C++ 异常。解释器要把异常变成
        // 脚本可捕获的 `std::error`，就必须用一个真实的 tag 去 `throw`；而 tag 是按
        // 源类型在 lowering 里分配的。脚本没写 `catch(e: std::error)` 时（例如只写
        // `catch(_)`、或根本没写 try）这个 tag 原本不存在，因此这里无条件补一个：
        //   - 有 `catch(_)` 时，catch_all 能接住任何 tag（宿主异常照常可兜底）；
        //   - 完全没人捕获时，do_throw 给出"未捕获的异常"诊断（与脚本 throw 一致）。
        // 代价是一条 tag 段（+ 一个 i32 形参的空结果函数类型），只出现在有宿主导入的
        // 模块里；纯脚本产物逐字节不变。
        if (has_host_imports_) (void)tag_for(error_type_id());
        if (error_tag_index_ != cupel::wasm::WasmModule::kNoErrorTag) {
            std::vector<std::uint8_t> payload;
            auto v = error_tag_index_;
            do {
                auto b = static_cast<std::uint8_t>(v & 0x7F);
                v >>= 7;
                if (v != 0) b |= 0x80;
                payload.push_back(b);
            } while (v != 0);
            mb_.add_custom_section("cupel.err", std::move(payload));
        }

        // 5) 自定义节：gcmap（合法 custom section，不破坏 wasm 兼容性）
        if (opt_.emit_gcmap) mb_.add_custom_section("cupel.gcmap", build_gc_layout_payload());

        // 5.5) `cupel.threads`：哪些全局是 shared。VM 在 thread_begin 时只重置
        // 其余全局；这是线程隔离语义（§6.3）唯一的元数据来源。
        {
            std::vector<std::uint8_t> payload;
            std::vector<std::uint32_t> shared;
            for (std::size_t i = 0; i < sema_.globals.size() && i < user_globals_.size(); ++i) {
                if (sema_.globals[i].is_shared) shared.push_back(user_globals_[i]);
                // static 局部的 guard 也必须跨执行体共享：否则 worker 的 fork 会把它
                // 重置成 0，"已初始化"状态在另一个线程里丢失。guard 不是 sema 全局，
                // 只能从 static_guard_of_ 拿。
                if (i < static_guard_of_.size() && static_guard_of_[i] != kNoSlot) {
                    shared.push_back(static_guard_of_[i]);
                }
            }
            // 自定义节的载荷和 wasm 其余部分一样用 **LEB128**（解码器按 u32 LEB 读，
            // 写成定长 4 字节会被读成完全不同的值——踩过一次）。
            const auto put32 = [&payload](std::uint32_t v) {
                do {
                    auto b = static_cast<std::uint8_t>(v & 0x7F);
                    v >>= 7;
                    if (v != 0) b |= 0x80;
                    payload.push_back(b);
                } while (v != 0);
            };
            put32(static_cast<std::uint32_t>(shared.size()));
            for (auto g : shared) put32(g);
            mb_.add_custom_section("cupel.threads", std::move(payload));
        }

        // 5.6) `cupel.names`：函数索引 → 名字，供运行期 panic 回溯符号化。
        {
            std::vector<std::uint8_t> payload;
            const auto put32 = [&payload](std::uint32_t v) {
                do {
                    auto b = static_cast<std::uint8_t>(v & 0x7F);
                    v >>= 7;
                    if (v != 0) b |= 0x80;
                    payload.push_back(b);
                } while (v != 0);
            };
            std::vector<std::pair<std::uint32_t, std::string>> named{};
            for (const auto& fi : sema_.funcs) {
                const auto& fd = ast_.node(fi.decl);
                if (fd.kind != NodeKind::func_decl) continue;
                auto nm = std::string{ast_.name_text(fd.a)};
                if (nm.empty()) continue;
                const auto fit = func_index_.find(fi.decl);
                if (fit == func_index_.end()) continue;
                named.emplace_back(fit->second, std::move(nm));
            }
            std::ranges::sort(named, {}, &std::pair<std::uint32_t, std::string>::first);
            put32(static_cast<std::uint32_t>(named.size()));
            for (const auto& [idx, nm] : named) {
                put32(idx);
                put32(static_cast<std::uint32_t>(nm.size()));
                for (char ch : nm) payload.push_back(static_cast<std::uint8_t>(ch));
            }
            mb_.add_custom_section("cupel.names", std::move(payload));
        }

        const auto t_run4 = std::chrono::steady_clock::now();
        result_.wasm = mb_.finish();
        result_.diagnostics = std::move(diags_);
        result_.opt_folds = fold_count_;
        if (env_flag("CUPEL_PROFILE_LOWER")) {
            const auto ms = [](auto a, auto b) {
                return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                               b - a)
                                               .count()) /
                       1e6;
            };
            std::println(std::cerr,
                         "[lower] prescan_imports={:.1f}ms declare={:.1f}ms bodies={:.1f}ms "
                         "(prescan={:.1f}ms emit={:.1f}ms) encode={:.1f}ms",
                         ms(t_run0, t_run1), ms(t_run1, t_run2), ms(t_run2, t_run3),
                         static_cast<double>(g_lower_prescan_ns) / 1e6,
                         static_cast<double>(g_lower_emit_ns) / 1e6, ms(t_run3, t_run4));
        }
        return result_;
    }

private:
    static constexpr std::uint32_t kDataBase = 1024;

    /// 数据段起点。§22.3.1 第 6 条：模块级**用户类型**变量（对象）需要一个静态槽，
    /// 它排在 kDataBase 之后、方法表/字符串池之前；因此数据段整体后移 obj_area_ 字节。
    /// wasm 内存是零初始化的，对象槽的"默认初值"就是全零，不需要 data 段内容。
    std::uint32_t data_base_{kDataBase};
    std::uint32_t obj_area_{0};                    ///< 对象全局区字节数
    /// 模块级（非 `static`）用户类型全局：`(sema 全局下标, 数据区静态槽地址)`。
    /// 必须成对存：退出期要按**真正的类型**析构，用紧凑下标去索引 sema_.globals 会在
    /// "前面还有标量全局"时错位（旧实现的实际缺陷）。
    std::vector<std::pair<std::uint32_t, std::uint32_t>> global_obj_addr_{};
    /// 源码里出现过的节点种类（一次遍历填充，供 prescan 查询；替代多次全树 uses_kind）。
    std::array<bool, 128> kind_seen_{};
    /// std::vector<T> 的帧内布局：{ptr:i32@0, len:i32@4, cap:i32@8}
    static constexpr std::uint32_t kVectorBytes = 12;
    static constexpr std::uint32_t kVecPtrOff = 0;
    static constexpr std::uint32_t kVecLenOff = 4;
    static constexpr std::uint32_t kVecCapOff = 8;  // 低 1 KiB 保留给 null 与将来元数据

    // —— 诊断 ——
    void error(ErrCode code, NodeId id, std::string msg) {
        if (diags_.size() >= 64) return;
        auto span = id == kNoNode ? Span{} : ast_.node(id).span;
        // 行列从源文件换算：没有它，所有降级期诊断都会退化成 1:1（等于没定位）。
        const auto pos = src_ != nullptr ? src_->pos_of(span.begin) : SourcePos{};
        diags_.push_back(Diagnostic{code, pos, span, std::move(msg)});
    }

    // —— 导入预扫描：先确定需要哪些运行时导入，再声明用户函数（索引空间稳定）——
    /// 通道用例清单（§6.3）：一次遍历把"要用到哪些 chan_* 导入"定下来。
    /// 逐个导入精确登记而不是"用了通道就全开"——漏登记的代价是 funcidx 退化成 0
    /// （表现为莫名其妙的字符串打印），所以这个结构必须是穷尽的。
    struct ChanUses {
        bool make{false};      // chan<T>(cap)
        bool send{false};      // ch <- v
        bool recv{false};      // <-ch
        bool select{false};    // select { ... }
        bool range{false};     // for ch do (v)
        bool close{false};
        bool len{false};
        bool cap{false};
        bool timer{false};     // std::after(ms)
    };

    void scan_chan_uses(NodeId id, ChanUses& u) const {
        if (id == kNoNode) return;
        const auto& n = ast_.node(id);
        switch (n.kind) {
            case NodeKind::chan_new: u.make = true; break;
            case NodeKind::chan_send: u.send = true; break;
            case NodeKind::chan_recv: u.recv = true; break;
            case NodeKind::select_stmt: u.select = true; break;
            case NodeKind::for_range:
                if ((n.flags & kFlagChanRange) != 0) u.range = true;
                break;
            case NodeKind::call: {
                const auto callee = n.first_child;
                if (callee != kNoNode && sema_.symbols[callee].kind == sema::SymKind::builtin) {
                    switch (static_cast<sema::Builtin>(sema_.symbols[callee].index)) {
                        case sema::Builtin::chan_close: u.close = true; break;
                        case sema::Builtin::chan_len: u.len = true; break;
                        case sema::Builtin::chan_cap: u.cap = true; break;
                        case sema::Builtin::timer_after: u.timer = true; break;
                        default: break;
                    }
                }
                break;
            }
            default: break;
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) scan_chan_uses(c, u);
    }

    void prescan_chan_imports() {
        ChanUses u{};
        scan_chan_uses(ast_.root(), u);
        auto need = [this](abi::Rt r) { needed_[static_cast<std::size_t>(r)] = true; };
        if (u.make) need(abi::Rt::chan_new);
        if (u.send) need(abi::Rt::chan_send);
        if (u.recv) need(abi::Rt::chan_recv);
        if (u.close) need(abi::Rt::chan_close);
        if (u.len) need(abi::Rt::chan_len);
        if (u.cap) need(abi::Rt::chan_cap);
        if (u.timer) need(abi::Rt::timer_after);
        if (u.range) {
            // `for ch do (v)`：先看"关没关空"，非空就收
            need(abi::Rt::chan_done);
            need(abi::Rt::chan_recv);
        }
        if (u.select) {
            // 分支就绪判定 + 命中后真正收发；都不就绪且没有 default 时要报错退出
            need(abi::Rt::chan_ready);
            need(abi::Rt::chan_writable);
            need(abi::Rt::chan_send);
            need(abi::Rt::chan_recv);
            need(abi::Rt::print_str);
            need(abi::Rt::trap);
            // select 的等待缓冲（每分支 8 字节的 {chan, kind} 表）是运行时内部对象：
            // 只交给 select_wait 读，脚本侧不持有 ⇒ 第三本账（alloc_runtime）。
            need(abi::Rt::alloc_runtime);
            need(abi::Rt::select_wait);
        }
    }

    /// map / 字符串切分 / 文件读取用到的运行时导入（按需，避免污染 golden 的 import 表）。
    struct AuxUses {
        bool map{false};
        bool set{false};
        bool split{false};
        bool read_all{false};
        bool fs_exists{false};
        bool fs_is_directory{false};
        bool fs_current_path{false};
        bool fs_file_size{false};
        bool fs_create_directory{false};
        bool fs_remove{false};
        bool fs_read_text{false};
        bool fs_write_text{false};
        bool fs_read_dir{false};
        bool fs_read_lines{false};
        bool fs_append_text{false};
        bool fs_write_lines{false};
        bool fs_join{false};
        bool fs_parent{false};
        bool fs_filename{false};
        bool fs_extension{false};
        bool fs_stem{false};
        bool fs_absolute{false};
        bool fs_is_file{false};
        bool fs_relative{false};
        bool fs_canonical{false};
        bool fs_temp_directory{false};
        bool fs_remove_all{false};
        bool fs_copy_directory{false};
        bool fs_create_directories{false};
        bool fs_hard_link{false};
        bool fs_resize_file{false};
        bool fs_last_write_ms{false};
        bool fs_is_symlink{false};
        bool fs_read_symlink{false};
        bool fs_is_empty{false};
        bool fs_set_current_path{false};
        bool net_hostname{false};
        bool net_resolve{false};
        bool net_tcp_connect{false};
        bool net_tcp_listen{false};
        bool net_tcp_accept{false};
        bool net_tcp_send{false};
        bool net_tcp_recv{false};
        bool net_tcp_close{false};
        bool net_tcp_port{false};
        bool net_poll{false};
        bool fs_rename{false};
        bool fs_copy_file{false};
        bool env_get{false};
        bool env_names{false};
        bool env_remove{false};
        bool env_has{false};
        bool env_set{false};
        bool process_id{false};
        bool process_sleep_ms{false};
        bool time_now_ms{false};
        bool time_unix_ms{false};
        bool str_cmp{false};
    };
    void scan_aux_uses(NodeId id, AuxUses& u) const {
        if (id == kNoNode) return;
        const auto& n = ast_.node(id);
        if (n.type != kInvalidType && ast_.type(n.type).prim == Prim::map_) u.map = true;
        if (n.type != kInvalidType && ast_.type(n.type).prim == Prim::set_) u.set = true;
        if (n.kind == NodeKind::decl && n.b != kInvalidType &&
            ast_.type(n.b).prim == Prim::map_) {
            u.map = true;
        }
        if (n.kind == NodeKind::decl && n.b != kInvalidType &&
            ast_.type(n.b).prim == Prim::set_) {
            u.set = true;
        }
        if (n.kind == NodeKind::for_range && n.b == 1) u.map = true;
        if (n.kind == NodeKind::binary) {
            const auto lhs = n.first_child;
            const auto rhs = lhs != kNoNode ? ast_.node(lhs).next_sibling : kNoNode;
            if (lhs != kNoNode && rhs != kNoNode &&
                ast_.type(ast_.node(lhs).type).prim == Prim::string_ &&
                ast_.type(ast_.node(rhs).type).prim == Prim::string_ &&
                (n.op == Op::lt || n.op == Op::le || n.op == Op::gt || n.op == Op::ge)) {
                u.str_cmp = true;
            }
        }
        if (n.kind == NodeKind::index) {
            const auto base = n.first_child;
            if (base != kNoNode && ast_.node(base).type != kInvalidType &&
                ast_.type(ast_.node(base).type).prim == Prim::map_) {
                u.map = true;
            }
        }
        if (n.kind == NodeKind::call) {
            const auto callee = n.first_child;
            if (callee != kNoNode && sema_.symbols[callee].kind == sema::SymKind::builtin) {
                switch (static_cast<sema::Builtin>(sema_.symbols[callee].index)) {
                    case sema::Builtin::str_split_ws:
                    case sema::Builtin::string_split:
                        u.split = true;
                        break;
                    case sema::Builtin::file_read_all: u.read_all = true; break;
                    case sema::Builtin::fs_exists: u.fs_exists = true; break;
                    case sema::Builtin::fs_is_directory: u.fs_is_directory = true; break;
                    case sema::Builtin::fs_current_path: u.fs_current_path = true; break;
                    case sema::Builtin::fs_file_size: u.fs_file_size = true; break;
                    case sema::Builtin::fs_create_directory: u.fs_create_directory = true; break;
                    case sema::Builtin::fs_remove: u.fs_remove = true; break;
                    case sema::Builtin::fs_read_text: u.fs_read_text = true; break;
                    case sema::Builtin::fs_write_text: u.fs_write_text = true; break;
                    case sema::Builtin::fs_read_dir: u.fs_read_dir = true; break;
                    case sema::Builtin::fs_read_lines: u.fs_read_lines = true; break;
                    case sema::Builtin::fs_append_text: u.fs_append_text = true; break;
                    case sema::Builtin::fs_write_lines: u.fs_write_lines = true; break;
                    case sema::Builtin::fs_join: u.fs_join = true; break;
                    case sema::Builtin::fs_parent: u.fs_parent = true; break;
                    case sema::Builtin::fs_filename: u.fs_filename = true; break;
                    case sema::Builtin::fs_extension: u.fs_extension = true; break;
                    case sema::Builtin::fs_stem: u.fs_stem = true; break;
                    case sema::Builtin::fs_absolute: u.fs_absolute = true; break;
                    case sema::Builtin::fs_is_file: u.fs_is_file = true; break;
                    case sema::Builtin::fs_relative: u.fs_relative = true; break;
                    case sema::Builtin::fs_canonical: u.fs_canonical = true; break;
                    case sema::Builtin::fs_temp_directory: u.fs_temp_directory = true; break;
                    case sema::Builtin::fs_remove_all: u.fs_remove_all = true; break;
                    case sema::Builtin::fs_copy_directory: u.fs_copy_directory = true; break;
                    case sema::Builtin::fs_create_directories: u.fs_create_directories = true; break;
                    case sema::Builtin::fs_hard_link: u.fs_hard_link = true; break;
                    case sema::Builtin::fs_resize_file: u.fs_resize_file = true; break;
                    case sema::Builtin::fs_last_write_ms: u.fs_last_write_ms = true; break;
                    case sema::Builtin::fs_is_symlink: u.fs_is_symlink = true; break;
                    case sema::Builtin::fs_read_symlink: u.fs_read_symlink = true; break;
                    case sema::Builtin::fs_is_empty: u.fs_is_empty = true; break;
                    case sema::Builtin::fs_set_current_path: u.fs_set_current_path = true; break;
                    case sema::Builtin::net_hostname: u.net_hostname = true; break;
                    case sema::Builtin::net_resolve: u.net_resolve = true; break;
                    case sema::Builtin::net_tcp_connect: u.net_tcp_connect = true; break;
                    case sema::Builtin::net_tcp_listen: u.net_tcp_listen = true; break;
                    case sema::Builtin::net_tcp_accept: u.net_tcp_accept = true; break;
                    case sema::Builtin::net_tcp_send: u.net_tcp_send = true; break;
                    case sema::Builtin::net_tcp_recv: u.net_tcp_recv = true; break;
                    case sema::Builtin::net_tcp_close: u.net_tcp_close = true; break;
                    case sema::Builtin::net_tcp_port: u.net_tcp_port = true; break;
                    case sema::Builtin::net_poll: u.net_poll = true; break;
                    case sema::Builtin::fs_rename: u.fs_rename = true; break;
                    case sema::Builtin::fs_copy_file: u.fs_copy_file = true; break;
                    case sema::Builtin::env_get: u.env_get = true; break;
                    case sema::Builtin::env_names: u.env_names = true; break;
                    case sema::Builtin::env_remove: u.env_remove = true; break;
                    case sema::Builtin::env_has: u.env_has = true; break;
                    case sema::Builtin::env_set: u.env_set = true; break;
                    case sema::Builtin::process_id: u.process_id = true; break;
                    case sema::Builtin::process_sleep_ms: u.process_sleep_ms = true; break;
                    case sema::Builtin::time_now_ms: u.time_now_ms = true; break;
                    case sema::Builtin::time_unix_ms: u.time_unix_ms = true; break;
                    default: break;
                }
            }
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) scan_aux_uses(c, u);
    }
    void prescan_aux_imports() {
        AuxUses u{};
        scan_aux_uses(ast_.root(), u);
        auto need = [this](abi::Rt r) { needed_[static_cast<std::size_t>(r)] = true; };
        if (u.map) {
            need(abi::Rt::map_new);
            need(abi::Rt::map_size);
            need(abi::Rt::map_add);
            need(abi::Rt::map_get);
            need(abi::Rt::map_key_at);
            need(abi::Rt::map_val_at);
            need(abi::Rt::map_contains);
            need(abi::Rt::map_erase);
            need(abi::Rt::map_set);
            need(abi::Rt::map_clear);
            need(abi::Rt::map_clone);
            need(abi::Rt::map_get_or);
            need(abi::Rt::map_keys);
            need(abi::Rt::map_values);
            need(abi::Rt::str_from_i64);
            need(abi::Rt::str_to_i64);
            // f64 键用格式化文本做键（见 lower_map_key / map 迭代）。
            need(abi::Rt::str_from_f64);
            need(abi::Rt::str_to_f64);
        }
        if (u.set) {
            need(abi::Rt::set_new);
            need(abi::Rt::set_insert);
            need(abi::Rt::set_contains);
            need(abi::Rt::set_size);
            need(abi::Rt::set_value_at);
            need(abi::Rt::set_erase);
            need(abi::Rt::set_clear);
            need(abi::Rt::set_values);
            need(abi::Rt::set_clone);
        }
        // 值语义拷贝（§22.11）：map/set 成员或 copy 参数要克隆出新表。
        for (const auto& ti : sema_.types) {
            for (const auto& m : ti.members) {
                const auto p = ast_.type(m.type).prim;
                if (p == Prim::map_) need(abi::Rt::map_clone);
                if (p == Prim::set_) need(abi::Rt::set_clone);
            }
        }
        for (const auto& info : sema_.funcs) {
            for (auto c : ast_.children(info.decl)) {
                if (ast_.node(c).kind != NodeKind::param) continue;
                if (ast_.node(c).pass != Pass::copy) continue;
                const auto p = ast_.type(ast_.node(c).b).prim;
                if (p == Prim::map_) need(abi::Rt::map_clone);
                if (p == Prim::set_) need(abi::Rt::set_clone);
            }
        }
        if (u.split) {
            need(abi::Rt::str_split_ws);
            need(abi::Rt::str_split_sep);
            need(abi::Rt::str_split_limit);
        }
        if (u.read_all) need(abi::Rt::file_read_all);
        if (u.fs_exists) need(abi::Rt::fs_exists);
        if (u.fs_is_directory) need(abi::Rt::fs_is_directory);
        if (u.fs_current_path) need(abi::Rt::fs_current_path);
        if (u.fs_file_size) need(abi::Rt::fs_file_size);
        if (u.fs_create_directory) need(abi::Rt::fs_create_directory);
        if (u.fs_remove) need(abi::Rt::fs_remove);
        if (u.fs_read_text) need(abi::Rt::fs_read_text);
        if (u.fs_write_text) need(abi::Rt::fs_write_text);
        if (u.fs_read_dir) need(abi::Rt::fs_read_dir);
        if (u.fs_read_lines) need(abi::Rt::fs_read_lines);
        if (u.fs_append_text) need(abi::Rt::fs_append_text);
        if (u.fs_write_lines) need(abi::Rt::fs_write_lines);
        if (u.fs_join) need(abi::Rt::fs_join);
        if (u.fs_parent) need(abi::Rt::fs_parent);
        if (u.fs_filename) need(abi::Rt::fs_filename);
        if (u.fs_extension) need(abi::Rt::fs_extension);
        if (u.fs_stem) need(abi::Rt::fs_stem);
        if (u.fs_absolute) need(abi::Rt::fs_absolute);
        if (u.fs_is_file) need(abi::Rt::fs_is_file);
        if (u.fs_relative) need(abi::Rt::fs_relative);
        if (u.fs_canonical) need(abi::Rt::fs_canonical);
        if (u.fs_temp_directory) need(abi::Rt::fs_temp_directory);
        if (u.fs_remove_all) need(abi::Rt::fs_remove_all);
        if (u.fs_copy_directory) need(abi::Rt::fs_copy_directory);
        if (u.fs_create_directories) need(abi::Rt::fs_create_directories);
        if (u.fs_hard_link) need(abi::Rt::fs_hard_link);
        if (u.fs_resize_file) need(abi::Rt::fs_resize_file);
        if (u.fs_last_write_ms) need(abi::Rt::fs_last_write_ms);
        if (u.fs_is_symlink) need(abi::Rt::fs_is_symlink);
        if (u.fs_read_symlink) need(abi::Rt::fs_read_symlink);
        if (u.fs_is_empty) need(abi::Rt::fs_is_empty);
        if (u.fs_set_current_path) need(abi::Rt::fs_set_current_path);
        if (u.net_hostname) need(abi::Rt::net_hostname);
        if (u.net_resolve) need(abi::Rt::net_resolve);
        if (u.net_tcp_connect) need(abi::Rt::net_tcp_connect);
        if (u.net_tcp_listen) need(abi::Rt::net_tcp_listen);
        if (u.net_tcp_accept) need(abi::Rt::net_tcp_accept);
        if (u.net_tcp_send) need(abi::Rt::net_tcp_send);
        if (u.net_tcp_recv) need(abi::Rt::net_tcp_recv);
        if (u.net_tcp_close) need(abi::Rt::net_tcp_close);
        if (u.net_tcp_port) need(abi::Rt::net_tcp_port);
        if (u.net_poll) need(abi::Rt::net_poll);
        if (u.fs_rename) need(abi::Rt::fs_rename);
        if (u.fs_copy_file) need(abi::Rt::fs_copy_file);
        if (u.env_get) need(abi::Rt::env_get);
        if (u.env_names) need(abi::Rt::env_names);
        if (u.env_remove) need(abi::Rt::env_remove);
        if (u.env_has) need(abi::Rt::env_has);
        if (u.env_set) need(abi::Rt::env_set);
        if (u.process_id) need(abi::Rt::process_id);
        if (u.process_sleep_ms) need(abi::Rt::process_sleep_ms);
        if (u.time_now_ms) need(abi::Rt::time_now_ms);
        if (u.time_unix_ms) need(abi::Rt::time_unix_ms);
        if (u.str_cmp) need(abi::Rt::str_cmp);
    }

    /// 整棵子树里是否出现过 `std::vector<...>`（见 prescan_imports 的用处）。
    [[nodiscard]] auto uses_vector(NodeId id) const -> bool {
        const auto& n = ast_.node(id);
        if ((n.type != kInvalidType && (ast_.type(n.type).prim == Prim::vector_ ||
                                        ast_.type(n.type).prim == Prim::span_)) ||
            (n.b != kInvalidType && (ast_.type(n.b).prim == Prim::vector_ ||
                                     ast_.type(n.b).prim == Prim::span_))) {
            return true;
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (uses_vector(c)) return true;
        }
        return false;
    }

    /// 整棵子树里是否出现过某种节点（用于预扫描导入）。
    /// **一次**遍历收集"源码里出现过哪些节点种类"。
    /// 旧实现每问一次就全树走一遍（prescan 里有四处），1MB 源码下等于多走 4 棵树。
    void collect_kinds(NodeId id) {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            kind_seen_[static_cast<std::size_t>(ast_.node(c).kind)] = true;
            collect_kinds(c);
        }
    }

    [[nodiscard]] auto seen(NodeKind kind) const -> bool {
        return kind_seen_[static_cast<std::size_t>(kind)];
    }

    [[nodiscard]] auto uses_kind(NodeId id, NodeKind kind) const -> bool {
        if (id == kNoNode) return false;
        if (ast_.node(id).kind == kind) return true;
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (uses_kind(c, kind)) return true;
        }
        return false;
    }

    /// 是否存在"抛用户类型载荷"的 throw（§23.4：载荷按值装进宿主堆上的箱子）。
    [[nodiscard]] auto uses_throw_object(NodeId id) const -> bool {
        if (id == kNoNode) return false;
        const auto& n = ast_.node(id);
        if (n.kind == NodeKind::throw_stmt) {
            const auto e = n.first_child;
            if (e != kNoNode && ast_.type(ast_.node(e).type).prim == Prim::user) return true;
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (uses_throw_object(c)) return true;
        }
        return false;
    }

    /// 程序里是否可能出现 `std::error` 对象（决定要不要登记 `alloc_runtime` 导入）。
    /// 判据刻意保守：任何节点的类型是 error_（`std::error` 的声明/catch/expected 实参/
    /// 构造都会带这个 TypeId），或 `std::unexpected` 的载荷类型是 error_（旧 message 形态）。
    /// 多登记一个用不到的导入不改变语义；漏登记会在 `rt_index` 处报"导入在函数声明之后
    /// 才登记"的内部错误（funcidx 空间不可变）。
    [[nodiscard]] auto uses_std_error_value(NodeId id) const -> bool {
        if (id == kNoNode) return false;
        const auto& n = ast_.node(id);
        if (n.type != kInvalidType && ast_.type(n.type).prim == Prim::error_) return true;
        if (n.kind == NodeKind::call) {
            const auto cal = n.first_child;
            if (cal != kNoNode && sema_.symbols[cal].kind == sema::SymKind::builtin) {
                const auto bi = static_cast<sema::Builtin>(sema_.symbols[cal].index);
                if (bi == sema::Builtin::make_unexpected) {
                    const auto ut = ast_.type(n.type);
                    if (ut.prim == Prim::unexpected_ &&
                        ast_.type(ut.pointee).prim == Prim::error_) {
                        return true;
                    }
                }
            }
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (uses_std_error_value(c)) return true;
        }
        return false;
    }

    /// 该类型（含成员/泛型实参递归）是否含 vector：值语义拷贝需要 vector_clone。
    [[nodiscard]] auto type_has_vector(TypeId t, int depth = 0) const -> bool {
        if (depth > 8 || t == kInvalidType) return false;
        const auto p = ast_.type(t).prim;
        if (p == Prim::vector_) return true;
        if (p == Prim::pair_) {
            for (auto a : ast_.type_args_at(ast_.type(t).args)) {
                if (type_has_vector(a, depth + 1)) return true;
            }
            return false;
        }
        if (const auto* ti = type_info(t); ti != nullptr && !ti->is_managed) {
            for (const auto& m : ti->members) {
                if (type_has_vector(m.type, depth + 1)) return true;
            }
        }
        return false;
    }

    /// 元素是"有用户拷贝构造的非托管用户类型"的 vector：整体拷贝要逐元素调 copy ctor。
    [[nodiscard]] auto user_vector_clone_needed(TypeId t) const -> bool {
        if (t == kInvalidType || ast_.type(t).prim != Prim::vector_) return false;
        const auto elem = vector_elem(t);
        if (elem == kInvalidType) return false;
        const auto* eti = type_info(elem);
        return eti != nullptr && !eti->is_managed && copy_ctor_of(*eti, elem) != kNoNode;
    }

    /// 函数体内是否出现需要内联循环的容器整体拷贝（决定是否预留 clone 临时槽）。
    [[nodiscard]] auto needs_user_vector_clone(NodeId id) const -> bool {
        const auto& n = ast_.node(id);
        if (n.kind == NodeKind::param && n.pass == Pass::copy &&
            user_vector_clone_needed(n.b)) {
            return true;
        }
        if (n.kind == NodeKind::decl && user_vector_clone_needed(n.b)) {
            for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                const auto& src = ast_.node(c);
                if (src.kind == NodeKind::vector_init) continue;
                if ((src.kind == NodeKind::name || src.kind == NodeKind::index ||
                     src.kind == NodeKind::member) &&
                    user_vector_clone_needed(src.type)) {
                    return true;
                }
            }
        }
        if (n.kind == NodeKind::assign) {
            const auto lhs = n.first_child;
            const auto rhs = ast_.node(lhs).next_sibling;
            if (user_vector_clone_needed(ast_.node(lhs).type) &&
                (ast_.node(rhs).kind == NodeKind::name || ast_.node(rhs).kind == NodeKind::index ||
                 ast_.node(rhs).kind == NodeKind::member)) {
                return true;
            }
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (needs_user_vector_clone(c)) return true;
        }
        return false;
    }

    /// 是否有"容器整体拷贝"（需要在声明函数前登记 vector_clone 导入）。
    [[nodiscard]] auto needs_vector_clone(NodeId id) const -> bool {
        const auto& n = ast_.node(id);
        // copy 参数：容器 / 含容器成员的值类型在序言里深拷贝。
        if (n.kind == NodeKind::param && n.pass == Pass::copy && type_has_vector(n.b)) return true;
        if (n.kind == NodeKind::decl && type_has_vector(n.b)) {
            for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                const auto& src = ast_.node(c);
                if (src.kind == NodeKind::vector_init) continue;
                if ((src.kind == NodeKind::name || src.kind == NodeKind::index ||
                     src.kind == NodeKind::member) &&
                    type_has_vector(src.type)) {
                    return true;
                }
            }
        }
        if (n.kind == NodeKind::assign) {
            const auto lhs = n.first_child;
            const auto rhs = ast_.node(lhs).next_sibling;
            const bool lhs_vec =
                (ast_.node(lhs).kind == NodeKind::name ||
                 ast_.node(lhs).kind == NodeKind::member) &&
                type_has_vector(ast_.node(lhs).type);
            if (lhs_vec && (ast_.node(rhs).kind == NodeKind::name ||
                            ast_.node(rhs).kind == NodeKind::index ||
                            ast_.node(rhs).kind == NodeKind::member) &&
                type_has_vector(ast_.node(rhs).type)) {
                return true;
            }
        }
        // push_back 的元素若是容器/含容器成员的值类型，写入处要 vector_clone（§22.11）。
        if (n.kind == NodeKind::call) {
            const auto callee = n.first_child;
            if (callee != kNoNode && sema_.symbols[callee].kind == sema::SymKind::builtin &&
                static_cast<sema::Builtin>(sema_.symbols[callee].index) ==
                    sema::Builtin::vector_push) {
                const auto& cal = ast_.node(callee);
                const auto vec_expr = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto vec_type = vec_expr != kNoNode ? ast_.node(vec_expr).type
                                                          : ast_.node(callee).type;
                if (ast_.type(vec_type).prim == Prim::vector_) {
                    const auto elem = vector_elem(vec_type);
                    if (elem != kInvalidType && type_has_vector(elem)) return true;
                }
            }
        }
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (needs_vector_clone(c)) return true;
        }
        return false;
    }

    /// `cupel.gcmap` 载荷：每个 sema 类型一条字段位图（layout id = 下标 + 1）。
    /// 只登记"会被 GC 扫描的字段"：@managed 句柄、optional<@managed>、
    /// vector<…@managed>（嵌套层数），其余字段留空。
    [[nodiscard]] auto build_gc_layout_payload() const -> std::vector<std::uint8_t> {
        std::vector<std::uint8_t> out{};
        const auto put32 = [&out](std::uint32_t v) {
            do {
                auto b = static_cast<std::uint8_t>(v & 0x7Fu);
                v >>= 7;
                if (v != 0) b |= 0x80u;
                out.push_back(b);
            } while (v != 0);
        };
        put32(static_cast<std::uint32_t>(sema_.types.size()));
        for (const auto& ti : sema_.types) {
            std::vector<wasm::GcFieldDesc> fields{};
            if (ti.is_managed) {
                for (const auto& m : ti.members) {
                    const auto mp = ast_.type(m.type).prim;
                    bool handle = false;
                    std::uint32_t depth = 0;
                    if (mp == Prim::user && is_managed(m.type)) {
                        handle = true;
                    } else if (mp == Prim::optional_) {
                        const auto args = ast_.type_args_at(ast_.type(m.type).args);
                        handle = args.size() == 1 && is_managed(args[0]);
                    } else if (mp == Prim::vector_) {
                        auto cur = vector_elem(m.type);
                        depth = 1;
                        while (cur != kInvalidType && ast_.type(cur).prim == Prim::vector_) {
                            depth += 1;
                            cur = vector_elem(cur);
                        }
                        if (cur != kInvalidType) {
                            if (is_managed(cur)) {
                                handle = true;
                            } else if (ast_.type(cur).prim == Prim::optional_) {
                                const auto args = ast_.type_args_at(ast_.type(cur).args);
                                handle = args.size() == 1 && is_managed(args[0]);
                            }
                        }
                    }
                    if (!handle) continue;
                    wasm::GcFieldDesc f{};
                    f.offset = m.offset;
                    f.kind = depth == 0 ? 0 : (depth == 1 ? 1 : 2);
                    f.depth = static_cast<std::uint8_t>(depth);
                    fields.push_back(f);
                }
            }
            put32(static_cast<std::uint32_t>(fields.size()));
            for (const auto& f : fields) {
                put32(f.offset);
                out.push_back(f.kind);
                out.push_back(f.depth);
            }
        }
        // 全局根位图：present=1 时 VM 只扫描列出的 wasm global 索引。
        out.push_back(1);
        std::vector<std::uint32_t> gh{};
        for (std::size_t i = 0; i < sema_.globals.size() && i < user_globals_.size(); ++i) {
            const auto gt = sema_.globals[i].type;
            bool handle = is_managed(gt);
            if (!handle && ast_.type(gt).prim == Prim::optional_) {
                const auto args = ast_.type_args_at(ast_.type(gt).args);
                handle = args.size() == 1 && is_managed(args[0]);
            }
            if (handle) gh.push_back(user_globals_[i]);
        }
        put32(static_cast<std::uint32_t>(gh.size()));
        for (auto idx : gh) put32(idx);
        // 函数局部句柄槽表：按 func_index 排序，保证产物字节稳定（golden）。
        std::vector<std::uint32_t> fn_indices{};
        fn_indices.reserve(handle_locals_by_func_.size());
        for (const auto& [fi, slots] : handle_locals_by_func_) fn_indices.push_back(fi);
        std::sort(fn_indices.begin(), fn_indices.end());
        put32(static_cast<std::uint32_t>(fn_indices.size()));
        for (auto fi : fn_indices) {
            const auto& slots = handle_locals_by_func_.at(fi);
            put32(fi);
            put32(static_cast<std::uint32_t>(slots.size()));
            for (auto s : slots) put32(s);
        }
        return out;
    }

    /// 成员/元素位置是否存放**图类型句柄**（GC 必须扫描的 4 字节槽）。
    /// 与 `build_gc_layout_payload` 的字段登记口径一致：直接图类型、`optional<图类型>`、
    /// 以及（任意层）`vector<图类型>` / `vector<optional<图类型>>` 的最内层。
    [[nodiscard]] auto holds_graph_handle(TypeId t) const -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::user) return is_managed(t);
        if (p == Prim::optional_) {
            const auto args = ast_.type_args_at(ast_.type(t).args);
            return args.size() == 1 && is_managed(args[0]);
        }
        if (p == Prim::vector_) {
            auto cur = vector_elem(t);
            int depth = 0;
            while (cur != kInvalidType && ast_.type(cur).prim == Prim::vector_ && ++depth < 8) {
                cur = vector_elem(cur);
            }
            return cur != kInvalidType && holds_graph_handle(cur);
        }
        return false;
    }

    /// `std::make_unique<T>` 的用户对象是否走第一本账 `alloc_graph`（§22.1 用户语义账）。
    ///
    /// 判据直接引用 `sema::TypeInfo` 的字段：
    ///   ① `TypeInfo::is_managed`（图类型：引用语义、GC 回收点析构，对象头必须有）；
    ///   ② `TypeInfo::dtor != kNoNode`（用户写了 `operator=(move this)`：对象头里的
    ///      析构索引就是它的 funcidx；退出期析构要能找到同一段代码）；
    ///   ③ 成员递归满足 ①/②，或成员是**图类型句柄**（`holds_graph_handle`：直接图类型 /
    ///      `optional<图类型>` / `vector<图类型>`）：对象头 + 字段图登记后才能被 GC 扫到。
    /// 其余（纯标量字段、无用户析构）就是"原始存储" → `cupel.alloc`（stdlib 存储账）。
    [[nodiscard]] auto make_unique_uses_graph(TypeId t, std::vector<std::uint32_t>& seen) const
        -> bool {
        if (ast_.type(t).prim != Prim::user) return false;
        const auto idx = type_idx(t);
        if (idx == sema::kNoType) return false;
        const auto& ti = sema_.types[idx];
        if (ti.is_managed) return true;
        if (ti.dtor != kNoNode) return true;
        if (std::ranges::find(seen, idx) != seen.end()) return false;
        seen.push_back(idx);
        for (const auto& m : ti.members) {
            if (holds_graph_handle(m.type)) return true;
            if (make_unique_uses_graph(m.type, seen)) return true;
        }
        return false;
    }
    [[nodiscard]] auto make_unique_uses_graph(TypeId t) const -> bool {
        std::vector<std::uint32_t> seen{};
        return make_unique_uses_graph(t, seen);
    }

    /// 预扫描：哪些 `make_unique<T>` 节点要发 `alloc_graph` 导入（必须在声明用户函数之前）。
    void scan_make_unique_imports(NodeId id) {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto& n = ast_.node(c);
            if (n.kind == NodeKind::make_unique && n.b != kInvalidType &&
                make_unique_uses_graph(n.b)) {
                needed_[static_cast<std::size_t>(abi::Rt::alloc_graph)] = true;
            }
            scan_make_unique_imports(c);
        }
    }

    void prescan_imports() {
        collect_kinds(ast_.root());
        needed_.fill(false);
        // §2.9 闭包：环境记录来自运行时堆（计入 runtime_bytes 的第三本账）。
        // 必须在"声明内部函数"之前登记——import 会挤动 funcidx 空间。
        if (has_closures_) {
            needed_[static_cast<std::size_t>(abi::Rt::closure_env_new)] = true;
        }
        // main(args) 需要在函数声明前登记 argv 导入。
        for (const auto& info : sema_.funcs) {
            if (ast_.name_text(ast_.node(info.decl).a) != "main") continue;
            if (info.param_count > 0) {
                needed_[static_cast<std::size_t>(abi::Rt::argv_vector)] = true;
            }
        }
        // optional<标量> 的装箱需要 optional_new；扫描 AST 里的可选类型。
        // 载荷集合与 emit_optional_box / is_optional_payload 同源（i8..u64 / bool /
        // char / f32 / f64 / string / 指针）——旧实现只认 i64/f64/string，
        // 于是 optional<i32> 的赋值/emplace 报“导入 optional_new 在函数声明之后才登记”。
        bool need_optional = false;
        // 程序里只要出现 optional<T>，成员槽/元素槽的覆盖写就可能发 gc_barrier
        // （`lower_member_assign` 与下标赋值对 prim == optional_ 的槽一律先屏障，
        // 箱子句柄按保守根处理）。旧实现只在"定义了 @managed 类型"时才登记这个
        // 导入，于是纯值类型里的 `h.o = 5` 会在 rt_index 处炸成
        // "导入 'gc_barrier' 在函数声明之后才登记"。必须在声明内部函数之前
        // 静态判定完（funcidx 空间不可变），不能等降级到赋值点才发现。
        bool need_optional_slot = false;
        const auto has_opt_scalar = [&](TypeId t) {
            if (t == 0 || ast_.type(t).prim != Prim::optional_) return false;
            const auto oa = ast_.type_args_at(ast_.type(t).args);
            if (oa.size() != 1) return false;
            return is_optional_payload(ast_.type(oa[0]).prim);
        };
        const auto is_optional_type = [&](TypeId t) {
            return t != kInvalidType && ast_.type(t).prim == Prim::optional_;
        };
        // 容器元素里的 optional 也要登记导入：`v: std::vector<std::optional<i64>>`
        // 的元素类型只出现在类型实参里，没有节点带 optional 类型
        // （`v.push_back(7)` 的实参是 i32），漏判会让 emit_optional_store 在
        // rt_index 处炸成"导入 'optional_new' 在函数声明之后才登记"。
        // 只穿过 vector 嵌套（容器元素是唯一"句柄元素也走装箱"的场合）。
        const std::function<bool(TypeId, int)> boxed_optional_in =
            [&](TypeId t, int depth) -> bool {
            if (t == kInvalidType || depth > 8) return false;
            if (has_opt_scalar(t)) return true;
            if (ast_.type(t).prim != Prim::vector_) return false;
            const auto a = ast_.type_args_at(ast_.type(t).args);
            return a.size() == 1 && boxed_optional_in(a[0], depth + 1);
        };
        std::function<void(NodeId)> scan_opt = [&](NodeId id) {
            if (id == kNoNode) return;
            const auto& nd = ast_.node(id);
            if (boxed_optional_in(nd.type, 0) ||
                ((nd.kind == NodeKind::decl || nd.kind == NodeKind::param) &&
                 boxed_optional_in(nd.b, 0))) {
                need_optional = true;
            }
            if (is_optional_type(nd.type) ||
                ((nd.kind == NodeKind::decl || nd.kind == NodeKind::param) &&
                 is_optional_type(nd.b))) {
                need_optional_slot = true;
            }
            for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) scan_opt(c);
        };
        scan_opt(ast_.root());
        if (need_optional) {
            needed_[static_cast<std::size_t>(abi::Rt::optional_new)] = true;
        }
        if (need_optional_slot) {
            needed_[static_cast<std::size_t>(abi::Rt::gc_barrier)] = true;
        }
        // copy 参数在序言里按字节复制实参对象。
        for (const auto& info : sema_.funcs) {
            for (auto c : ast_.children(info.decl)) {
                if (ast_.node(c).kind != NodeKind::param) continue;
                if (ast_.node(c).pass == Pass::copy) {
                    needed_[static_cast<std::size_t>(abi::Rt::mem_copy)] = true;
                }
            }
        }
        // vector.index_of / contains 需要运行时扫描导入。
        std::function<void(NodeId)> scan_vec = [&](NodeId id) {
            if (id == kNoNode) return;
            const auto& nd = ast_.node(id);
            if (nd.kind == NodeKind::call) {
                const auto callee = nd.first_child;
                if (callee != kNoNode &&
                    sema_.symbols[callee].kind == sema::SymKind::builtin) {
                    const auto bi = static_cast<sema::Builtin>(sema_.symbols[callee].index);
                    if (bi == sema::Builtin::vector_index_of) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_index_of)] = true;
                        needed_[static_cast<std::size_t>(abi::Rt::vector_index_of_str)] = true;
                    } else if (bi == sema::Builtin::vector_contains) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_contains)] = true;
                        needed_[static_cast<std::size_t>(abi::Rt::vector_contains_str)] = true;
                    } else if (bi == sema::Builtin::vector_reserve) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_reserve)] = true;
                    } else if (bi == sema::Builtin::vector_insert) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_insert)] = true;
                    } else if (bi == sema::Builtin::vector_erase) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_erase)] = true;
                    } else if (bi == sema::Builtin::vector_reverse) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_reverse)] = true;
                    } else if (bi == sema::Builtin::vector_swap) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_swap)] = true;
                    } else if (bi == sema::Builtin::vector_assign) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_assign)] = true;
                    } else if (bi == sema::Builtin::vector_fill) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_fill)] = true;
                    } else if (bi == sema::Builtin::vector_resize) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_grow)] = true;
                    } else if (bi == sema::Builtin::vector_sort) {
                        needed_[static_cast<std::size_t>(abi::Rt::str_compare)] = true;
                    } else if (bi == sema::Builtin::vector_stable_sort) {
                        // 稳定排序的比较/换位判定在 wasm 侧做（字符串走 str_compare）
                        needed_[static_cast<std::size_t>(abi::Rt::str_compare)] = true;
                    } else if (bi == sema::Builtin::vector_find) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_find)] = true;
                    } else if (bi == sema::Builtin::vector_count) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_count)] = true;
                    } else if (bi == sema::Builtin::vector_sum) {
                        // 元素类型在编译期已知，但两个变体只用一个；多登记一个导入
                        // 不影响语义（与既有 fs_* 预扫描同一取舍）。
                        needed_[static_cast<std::size_t>(abi::Rt::vector_sum_i64)] = true;
                        needed_[static_cast<std::size_t>(abi::Rt::vector_sum_f64)] = true;
                    } else if (bi == sema::Builtin::vector_min_element ||
                               bi == sema::Builtin::vector_max_element) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_min_max)] = true;
                    } else if (bi == sema::Builtin::vector_unique) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_unique)] = true;
                    } else if (bi == sema::Builtin::vector_take) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_take)] = true;
                    } else if (bi == sema::Builtin::vector_skip) {
                        needed_[static_cast<std::size_t>(abi::Rt::vector_skip)] = true;
                    }
                }
            }
            for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) scan_vec(c);
        };
        scan_vec(ast_.root());
        walk_calls(ast_.root());
        // expected 箱子（§23.5）是**运行时内部对象**，分配走 `alloc_runtime`（§22.1 第三本账）。
        // 箱子出现的位置不止"函数返回 expected"：局部声明的初值、赋值、emplace 都会在
        // 各自的作用域里装箱（emit_expected_box）。与 optional_new 同理，类型可能只出现在
        // 局部声明/参数上，所以按 AST 全扫一遍；漏登记会在 `rt_index` 处炸成
        // "导入 'alloc_runtime' 在函数声明之后才登记"。
        const auto is_expected_type = [&](TypeId t) {
            return t != kInvalidType && ast_.type(t).prim == Prim::expected_;
        };
        bool need_expected_box = false;
        for (const auto& info : sema_.funcs) {
            if (is_expected_type(info.return_type)) {
                need_expected_box = true;
                break;
            }
        }
        if (!need_expected_box) {
            std::function<void(NodeId)> scan_expected = [&](NodeId id) {
                if (id == kNoNode || need_expected_box) return;
                const auto& nd = ast_.node(id);
                if (is_expected_type(nd.type) ||
                    ((nd.kind == NodeKind::decl || nd.kind == NodeKind::param) &&
                     is_expected_type(nd.b))) {
                    need_expected_box = true;
                    return;
                }
                for (auto c = nd.first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
                    scan_expected(c);
                }
            };
            scan_expected(ast_.root());
        }
        if (need_expected_box) {
            needed_[static_cast<std::size_t>(abi::Rt::alloc_runtime)] = true;
        }
        // std::vector<T>：扩容走 alloc + mem_copy，元素构造/析构是生成的代码。
        // 同样必须在声明内部函数之前定下来（funcidx 空间不可变）。
        if (uses_vector(ast_.root())) {
            needed_[static_cast<std::size_t>(abi::Rt::alloc)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::mem_copy)] = true;
        }
        if (needs_vector_clone(ast_.root())) {
            needed_[static_cast<std::size_t>(abi::Rt::vector_clone)] = true;
        }
        // 成员默认值的值拷贝（emit_member_defaults → emit_copy_value）同样会递归克隆容器：
        // `p: Point = Point()` 里 Point 含 vector 成员时要用 vector_clone。
        // 导入必须在"声明内部函数"之前定下来（funcidx 空间不可变），所以静态先过一遍。
        if (!needed_[static_cast<std::size_t>(abi::Rt::vector_clone)]) {
            for (const auto& ti : sema_.types) {
                bool hit = false;
                for (const auto& m : ti.members) {
                    if (m.init == kNoNode) continue;
                    if (!member_default_needs_value_copy(m.type)) continue;
                    if (!type_has_vector(m.type)) continue;
                    hit = true;
                    break;
                }
                if (hit) {
                    needed_[static_cast<std::size_t>(abi::Rt::vector_clone)] = true;
                    needed_[static_cast<std::size_t>(abi::Rt::alloc)] = true;
                    break;
                }
            }
        }
        // std::make_unique<T> 只要 alloc（对象在堆上就地构造，没有搬移）
        if (seen(NodeKind::make_unique)) {
            needed_[static_cast<std::size_t>(abi::Rt::alloc)] = true;
        }
        // throw 用户类型载荷：箱子在宿主堆上（§23.4），要 `alloc_runtime`。
        // §22.1 口径：载荷箱是**运行时内部表示对象**（异常机制的一部分，脚本拿不到它的
        // 地址、也不是容器存储），所以进第三本账 runtime_bytes。
        // 标量载荷直接进 tag 参数，不需要堆。
        if (uses_throw_object(ast_.root())) {
            needed_[static_cast<std::size_t>(abi::Rt::alloc_runtime)] = true;
        }
        // std::error（§10）：对象是宿主堆上的 16 字节块，构造点一律走 `alloc_runtime`。
        // 覆盖三条构造路径：用户 `std::error{...}`、旧 message-only（unexpected(string)）、
        // 以及 `--checked-bounds` 插桩在越界点插入的 bounds error。
        // 插桩模式不看具体节点：`s.at(i)` 也会走同一条边界检查，漏登记就会在 rt_index
        // 处炸成"导入在函数声明之后才登记"的内部错误。
        // §22.1 口径：错误对象是运行时内部对象（16 字节三格 = 异常/错误通道的载荷），
        // 不是容器/字符串存储 ⇒ 第三本账 runtime_bytes。
        if (uses_std_error_value(ast_.root()) || opt_.checked_bounds) {
            needed_[static_cast<std::size_t>(abi::Rt::alloc_runtime)] = true;
        }
        // §22.1 第一本账（用户语义账）：图类型的构造点走 `alloc_graph`（带对象头 +
        // 析构索引 + 字段图登记），不再直调原始 `gc_alloc`。静态就能判定：只要程序里
        // 定义了图类型，就可能有构造点（真正的 per-call 记账在 alloc_graph 里）。
        for (const auto& ti : sema_.types) {
            if (!ti.is_managed) continue;
            needed_[static_cast<std::size_t>(abi::Rt::alloc_graph)] = true;
            // 句柄字段的写要过 SATB 屏障（并发标记期间记录旧值），同样静态可判定。
            needed_[static_cast<std::size_t>(abi::Rt::gc_barrier)] = true;
            // 句柄字段/元素 load 后要打标（动态栈位图）。
            needed_[static_cast<std::size_t>(abi::Rt::gc_tag_handle)] = true;
            break;
        }
        // `std::make_unique<T>` 的用户对象：判据见 `make_unique_uses_graph`（T 是图类型 /
        // 有用户析构 / 含图类型字段）。命中就进第一本账，否则仍是 `cupel.alloc` 存储账。
        scan_make_unique_imports(ast_.root());
        // §22.3.1 第 6 条：只要有一个 `static` 用户对象需要析构，就要登记退出期 LIFO。
        for (const auto& g : sema_.globals) {
            if (!g.is_static_local) continue;
            if (ast_.type(g.type).prim != Prim::user || is_managed(g.type)) continue;
            if (!needs_destroy(g.type)) continue;
            needed_[static_cast<std::size_t>(abi::Rt::static_register)] = true;
            break;
        }
        // 契约违反走 print_str + unreachable（§2.1：默认"可恢复"的完整形态随
        // §17.2 运行时域交付；v0.1 的可观测行为 = 消息 + 陷阱）
        if (seen(NodeKind::contract)) {
            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
        }
        // 下标越界的陷阱也带一句消息（§4.4.8），同样要 print_str
        if (seen(NodeKind::index)) {
            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
        }
        // 字符串插值作为**值**使用（非 print 的格式串）：逐段拼接 + 整数转串。
        // 多登记两个导入无害（未用到的 import 不影响语义），换来"不漏导入"。
        if (seen(NodeKind::interp_string)) {
            needed_[static_cast<std::size_t>(abi::Rt::str_concat)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_prec)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::alloc)] = true;
        }
        // 通道（§6.3）：再晚也必须在这里定下来，理由同上（funcidx 空间不可变）
        prescan_chan_imports();
        // map / 切分 / 读文件：同样必须在函数声明之前定下来
        prescan_aux_imports();
        // sret 的出口要整块搬对象（§15.4）：一样必须在"声明内部函数"之前定下来，
        // 否则 import_func 会让已分配的 funcidx 整体错位。
        for (const auto& info : sema_.funcs) {
            if (info.has_sret) {
                needed_[static_cast<std::size_t>(abi::Rt::mem_copy)] = true;
                break;
            }
        }
        // 聚合成员（vector / pair / 非托管用户类型）的赋值按 sizeof 整块搬，同样要 mem_copy
        for (const auto& ti : sema_.types) {
            bool agg = false;
            for (const auto& m : ti.members) {
                const auto p = ast_.type(m.type).prim;
                if (p == Prim::vector_ || p == Prim::span_ || p == Prim::pair_ ||
                    (p == Prim::user && !is_managed(m.type))) {
                    agg = true;
                    break;
                }
            }
            if (agg) {
                needed_[static_cast<std::size_t>(abi::Rt::mem_copy)] = true;
                break;
            }
        }
        // `static` 局部的一次性初始化（§22.3.1 第 6 条）：guard 的比较交换/等待与
        // 完成通知是运行时导入（`once_begin` / `once_end`），初值失败后的回滚是
        // `once_abort`。只要 sema 收集到任何一个 static 局部就登记——必须在"声明内部
        // 函数"之前定下来（funcidx 空间不可变）。
        for (const auto& g : sema_.globals) {
            if (!g.is_static_local) continue;
            needed_[static_cast<std::size_t>(abi::Rt::once_begin)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::once_end)] = true;
            needed_[static_cast<std::size_t>(abi::Rt::once_abort)] = true;
            break;
        }
        // 按 Rt 的**枚举全序**遍历，不写死清单：新增导入时漏改一处 = 静默少一个 import，
        // 那种 bug 会以"funcidx 错位 / 实参类型不符"的面目出现在几十行之外。
        for (std::size_t k = 0; k < abi::kRtCount; ++k) {
            if (!needed_[k]) continue;
            const auto r = static_cast<abi::Rt>(k);
            rt_index_[k] = mb_.import_func(std::string{abi::kRuntimeModule},
                                           std::string{abi::rt_name(r)}, abi::rt_type(r));
        }
        // 宿主导入排在运行时导入之后：顺序固定即可，但**必须**在函数声明之前
        prescan_host_imports();
    }

    /// 宿主符号的 import（§9）：模块名 `cpp.<mod>`，签名取自注册表。
    /// 必须在内部函数声明之前调用（funcidx 空间不可变，与 rt_index 同理）。
    void prescan_host_imports() {
        if (opt_.host == nullptr) return;
        host_func_of_ref_.assign(sema_.host_refs.size(), kNoImport);
        for (std::size_t i = 0; i < sema_.host_refs.size(); ++i) {
            const auto& ref = sema_.host_refs[i];
            if (ref.is_constant) continue;
            const auto* sym = find_host_symbol(ref);
            if (sym == nullptr) {
                error(ErrCode::low_unsupported, kNoNode,
                      std::format("内部错误：宿主符号 '{}::{}' 在注册表里找不到", ref.module,
                                  ref.name));
                continue;
            }
            host_func_of_ref_[i] = mb_.import_func(abi::HostSchema::import_module(ref.module),
                                                   std::string{abi::link_name_of(*sym)},
                                                   host_func_type(*sym));
            has_host_imports_ = true;
        }
    }

    /// 按**链接名**取回 schema 符号（重载时脚本名不唯一，不能再按名字找第一条）。
    [[nodiscard]] auto find_host_symbol(const sema::HostRef& ref) const -> const abi::HostSymbol* {
        if (opt_.host == nullptr) return nullptr;
        const auto link = ref.link_name.empty() ? std::string_view{ref.name}
                                                : std::string_view{ref.link_name};
        return opt_.host->find_link(ref.module, link);
    }

    /// 该调用是否是"宿主多返回值"（schema 里 2 个结果 ⇒ 脚本侧 `std::pair<A,B>` 载体）。
    /// 多返回值的表达式值就是载体的**地址**（i32），与 pair 成员的地址语义一致。
    [[nodiscard]] auto host_pair_symbol(NodeId call) const -> const abi::HostSymbol* {
        auto cs = ast_.children(call);
        if (cs.empty()) return nullptr;
        const auto sym = sema_.symbols[cs[0]];
        if (sym.kind != sema::SymKind::host || sym.index >= sema_.host_refs.size()) {
            return nullptr;
        }
        const auto* hs = find_host_symbol(sema_.host_refs[sym.index]);
        return (hs != nullptr && hs->results.size() == 2) ? hs : nullptr;
    }

    [[nodiscard]] static auto scalar_valtype(abi::Scalar sc) noexcept -> cupel::wasm::ValType {
        using V = cupel::wasm::ValType;
        switch (sc) {
            case abi::Scalar::i32:
            case abi::Scalar::boolean:
            case abi::Scalar::string:
            case abi::Scalar::callback:
            case abi::Scalar::handle: return V::i32;
            case abi::Scalar::i64: return V::i64;
            case abi::Scalar::f64: return V::f64;
        }
        return V::i32;
    }

    [[nodiscard]] static auto host_func_type(const abi::HostSymbol& sym) -> cupel::wasm::FuncType {
        cupel::wasm::FuncType ft{};
        for (const auto sc : sym.params) ft.params.push_back(scalar_valtype(sc));
        // §9.4：0/1/2 个结果都照 schema 发；2 个就是 wasm multi-value。
        for (const auto sc : sym.results) ft.results.push_back(scalar_valtype(sc));
        return ft;
    }

    /// 按 "格式串 + 实参类型" 精确登记 print 系列导入，
    /// 避免"保守全开"式地把 6 个导入全塞进模块（体积与索引空间都会膨胀）。
    void prescan_print_args(NodeId call) {
        auto cs = ast_.children(call);
        if (cs.size() < 2) return;
        const auto& fmt_node = ast_.node(cs[1]);
        if (fmt_node.kind == NodeKind::interp_string) {
            // 插值串自带实参：字面块要 print_str，表达式按各自类型取 print_*
            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
            for (auto c : ast_.children(cs[1])) {
                if (ast_.node(c).kind != NodeKind::string_lit) mark_print_value(c);
            }
            return;
        }
        if (fmt_node.kind != NodeKind::string_lit) return;
        const auto fmt = ast_.string_at(fmt_node.a);
        std::size_t arg = 2;
        bool need_str = false;
        for (std::size_t i = 0; i < fmt.size();) {
            // `{:spec}`：说明符决定走 print_* 还是 str_from_* + print_str
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == ':') {
                const auto close = fmt.find('}', i + 2);
                if (close == std::string_view::npos) {
                    ++i;
                    continue;
                }
                const auto spec = fmt.substr(i + 2, close - i - 2);
                if (arg < cs.size()) {
                    const auto at = ast_.type(ast_.node(cs[arg]).type);
                    // 与 emit_print_value_spec 相同的解析：[<|>|^]?[width]?[suffix]
                    std::size_t k = 0;
                    if (k < spec.size() && (spec[k] == '<' || spec[k] == '>' || spec[k] == '^')) {
                        ++k;
                    }
                    int width = 0;
                    while (k < spec.size() && spec[k] >= '0' && spec[k] <= '9') {
                        width = width * 10 + (spec[k] - '0');
                        ++k;
                    }
                    const auto suffix = spec.substr(k);
                    const bool is_float = at.prim == Prim::float64 || at.prim == Prim::float32;
                    if (is_float && !suffix.empty() && suffix[0] == '.') {
                        needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_prec)] = true;
                        needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                    } else if (!is_float &&
                               (suffix.empty() || suffix == "d" || suffix == "x" ||
                                suffix == "b" || suffix == "o")) {
                        if (suffix == "x") {
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_hex)] = true;
                        } else if (suffix == "b") {
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_bin)] = true;
                        } else if (suffix == "o") {
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_oct)] = true;
                        } else {
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64)] = true;
                        }
                        needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                    } else {
                        mark_print_value(cs[arg]);
                    }
                    if (width > 0) {
                        needed_[static_cast<std::size_t>(abi::Rt::str_pad)] = true;
                        // 前导 0 的零填充走 str_pad_fill（`{:08}`）
                        needed_[static_cast<std::size_t>(abi::Rt::str_pad_fill)] = true;
                        needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                    }
                    ++arg;
                }
                i = close + 1;
                continue;
            }
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '}') {
                if (arg < cs.size()) mark_print_value(cs[arg]);
                if (arg < cs.size()) ++arg;
                i += 2;
                continue;
            }
            if (fmt[i] == '{' && i + 1 < fmt.size() && fmt[i + 1] == '{') {
                need_str = true;
                i += 2;
                continue;
            }
            need_str = true;
            ++i;
        }
        while (arg < cs.size()) {
            mark_print_value(cs[arg]);
            ++arg;
        }
        if (need_str) needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
    }

    /// 格式说明符里的定点位数；`:.2f` → 2（默认 2）。
    [[nodiscard]] static auto fixed_digits(std::string_view spec) noexcept -> int {
        int n = 0;
        bool seen = false;
        for (std::size_t i = 0; i < spec.size(); ++i) {
            if (spec[i] >= '0' && spec[i] <= '9') {
                seen = true;
                n = n * 10 + (spec[i] - '0');
                if (n > 17) return 17;  // double 的有效十进制位数上限
            } else if (seen) {
                break;
            }
        }
        return seen ? n : 2;
    }

    void mark_print_value(NodeId arg) {
        // `(x:.2f)$`：格式说明符是包了一层的节点，真正的值在它下面
        if (ast_.node(arg).kind == NodeKind::format_spec) {
            const auto child = ast_.node(arg).first_child;
            if (child != kNoNode) mark_print_value(child);
            const auto ref = ast_.type(ast_.node(child).type);
            if (ref.prim == Prim::float32 || ref.prim == Prim::float64) {
                needed_[static_cast<std::size_t>(abi::Rt::print_f64_fixed)] = true;
            }
            return;
        }
        const auto ref = ast_.type(ast_.node(arg).type);
        switch (ref.prim) {
            case Prim::bool_: needed_[static_cast<std::size_t>(abi::Rt::print_bool)] = true; break;
            case Prim::float32:
            case Prim::float64: needed_[static_cast<std::size_t>(abi::Rt::print_f64)] = true; break;
            case Prim::int64:
            case Prim::uint64: needed_[static_cast<std::size_t>(abi::Rt::print_i64)] = true; break;
            case Prim::string_: needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true; break;
            // `std::error` 直接打印的是消息字符串（见 emit_print_value）
            case Prim::error_: needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true; break;
            default: needed_[static_cast<std::size_t>(abi::Rt::print_i32)] = true; break;
        }
    }

    void walk_calls(NodeId parent) {
        for (auto c = ast_.node(parent).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto kind = ast_.node(c).kind;
            if (kind == NodeKind::as_expr) {
                // `s as i64`：只有 string 源需要运行时导入
                const auto src = ast_.node(c).first_child;
                if (src != kNoNode &&
                    ast_.type(ast_.node(src).type).prim == Prim::string_) {
                    needed_[static_cast<std::size_t>(abi::Rt::str_to_i64)] = true;
                }
            } else if (kind == NodeKind::binary) {
                const auto l = ast_.node(c).first_child;
                const auto r = l == kNoNode ? kNoNode : ast_.node(l).next_sibling;
                if (l != kNoNode && r != kNoNode &&
                    ast_.type(ast_.node(l).type).prim == Prim::string_ &&
                    ast_.type(ast_.node(r).type).prim == Prim::string_) {
                    const auto rt = ast_.node(c).op == Op::add ? abi::Rt::str_concat
                                                               : abi::Rt::str_eq;
                    needed_[static_cast<std::size_t>(rt)] = true;
                }
            } else if (kind == NodeKind::inspect_stmt) {
                // inspect 的字符串模式比较走 str_eq
                const auto subj = ast_.node(c).first_child;
                if (subj != kNoNode &&
                    ast_.type(ast_.node(subj).type).prim == Prim::string_) {
                    needed_[static_cast<std::size_t>(abi::Rt::str_eq)] = true;
                }
            }
            if (ast_.node(c).kind == NodeKind::fiber_stmt) {
                // `fiber f(args...)` 的**实参缓冲**（nargs×8）是运行时内部对象：
                // 它由 fiber_new 接手、脚本侧看不到地址 ⇒ 第三本账（alloc_runtime）。
                needed_[static_cast<std::size_t>(abi::Rt::alloc_runtime)] = true;
                needed_[static_cast<std::size_t>(abi::Rt::fiber_new)] = true;
            }
            if (ast_.node(c).kind == NodeKind::call) {
                auto callee = ast_.node(c).first_child;
                if (callee != kNoNode &&
                    sema_.symbols[callee].kind == sema::SymKind::builtin) {
                    const auto bi = static_cast<sema::Builtin>(sema_.symbols[callee].index);
                    switch (bi) {
                        case sema::Builtin::println:
                            needed_[static_cast<std::size_t>(abi::Rt::print_nl)] = true;
                            [[fallthrough]];
                        case sema::Builtin::print:
                            // 一次打印 = 一次原子输出（begin/end 事务）
                            needed_[static_cast<std::size_t>(abi::Rt::out_begin)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::out_end)] = true;
                            prescan_print_args(c);
                            break;
                        case sema::Builtin::format_call:
                            needed_[static_cast<std::size_t>(abi::Rt::str_concat)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_hex)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_bin)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_sign)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_hex_prefix)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_bin_prefix)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_oct_prefix)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_char)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_sci)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_general)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_fixed)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64_oct)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64_prec)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_pad)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_pad_fill)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::alloc)] = true;
                            break;
                        case sema::Builtin::expected_value:
                        case sema::Builtin::expected_error:
                            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::trap)] = true;
                            break;
                        case sema::Builtin::optional_value:
                            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::trap)] = true;
                            break;
                        case sema::Builtin::to_string:
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_i64)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_from_f64)] = true;
                            break;
                        case sema::Builtin::to_i64:
                            needed_[static_cast<std::size_t>(abi::Rt::str_to_i64)] = true;
                            break;
                        case sema::Builtin::to_f64:
                            needed_[static_cast<std::size_t>(abi::Rt::str_to_f64)] = true;
                            break;
                        case sema::Builtin::file_open:
                            needed_[static_cast<std::size_t>(abi::Rt::file_open)] = true;
                            break;
                        case sema::Builtin::file_write:
                            needed_[static_cast<std::size_t>(abi::Rt::file_write)] = true;
                            break;
                        case sema::Builtin::file_close:
                            needed_[static_cast<std::size_t>(abi::Rt::file_close)] = true;
                            break;
                        case sema::Builtin::file_is_open:
                            needed_[static_cast<std::size_t>(abi::Rt::file_is_open)] = true;
                            break;
                        case sema::Builtin::string_size:
                            needed_[static_cast<std::size_t>(abi::Rt::str_size)] = true;
                            break;
                        case sema::Builtin::string_repeat:
                            needed_[static_cast<std::size_t>(abi::Rt::str_repeat)] = true;
                            break;
                        case sema::Builtin::string_find:
                            needed_[static_cast<std::size_t>(abi::Rt::str_find)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::str_find_from)] = true;
                            break;
                        case sema::Builtin::string_rfind:
                            needed_[static_cast<std::size_t>(abi::Rt::str_rfind)] = true;
                            break;
                        case sema::Builtin::string_substr:
                            needed_[static_cast<std::size_t>(abi::Rt::str_substr)] = true;
                            break;
                        case sema::Builtin::string_starts_with:
                            needed_[static_cast<std::size_t>(abi::Rt::str_starts_with)] = true;
                            break;
                        case sema::Builtin::string_ends_with:
                            needed_[static_cast<std::size_t>(abi::Rt::str_ends_with)] = true;
                            break;
                        case sema::Builtin::string_contains:
                            needed_[static_cast<std::size_t>(abi::Rt::str_contains)] = true;
                            break;
                        case sema::Builtin::string_replace:
                            needed_[static_cast<std::size_t>(abi::Rt::str_replace)] = true;
                            break;
                        case sema::Builtin::string_append:
                            needed_[static_cast<std::size_t>(abi::Rt::str_concat)] = true;
                            break;
                        case sema::Builtin::string_trim:
                            needed_[static_cast<std::size_t>(abi::Rt::str_trim)] = true;
                            break;
                        case sema::Builtin::string_trim_left:
                            needed_[static_cast<std::size_t>(abi::Rt::str_trim_left)] = true;
                            break;
                        case sema::Builtin::string_trim_right:
                            needed_[static_cast<std::size_t>(abi::Rt::str_trim_right)] = true;
                            break;
                        case sema::Builtin::string_count:
                            needed_[static_cast<std::size_t>(abi::Rt::str_count)] = true;
                            break;
                        case sema::Builtin::string_replace_first:
                            needed_[static_cast<std::size_t>(abi::Rt::str_replace_first)] = true;
                            break;
                        case sema::Builtin::string_replace_last:
                            needed_[static_cast<std::size_t>(abi::Rt::str_replace_last)] = true;
                            break;
                        case sema::Builtin::string_find_last_of:
                            needed_[static_cast<std::size_t>(abi::Rt::str_find_last_of)] = true;
                            break;
                        case sema::Builtin::string_find_first_of:
                            needed_[static_cast<std::size_t>(abi::Rt::str_find_first_of)] = true;
                            break;
                        case sema::Builtin::string_find_first_not_of:
                            needed_[static_cast<std::size_t>(abi::Rt::str_find_first_not_of)] = true;
                            break;
                        case sema::Builtin::string_find_last_not_of:
                            needed_[static_cast<std::size_t>(abi::Rt::str_find_last_not_of)] = true;
                            break;
                        case sema::Builtin::string_compare:
                            needed_[static_cast<std::size_t>(abi::Rt::str_compare)] = true;
                            break;
                        case sema::Builtin::string_upper:
                            needed_[static_cast<std::size_t>(abi::Rt::str_upper)] = true;
                            break;
                        case sema::Builtin::string_lower:
                            needed_[static_cast<std::size_t>(abi::Rt::str_lower)] = true;
                            break;
                        case sema::Builtin::string_insert:
                            needed_[static_cast<std::size_t>(abi::Rt::str_insert)] = true;
                            break;
                        case sema::Builtin::string_erase:
                            needed_[static_cast<std::size_t>(abi::Rt::str_erase)] = true;
                            break;
                        case sema::Builtin::mutex_new:
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_new)] = true;
                            break;
                        case sema::Builtin::mutex_lock:
                        case sema::Builtin::lock_new:
                            // 守卫的析构要解锁：两个导入必须同批登记，否则 unlock 会退化成
                            // funcidx 0（曾经表现为"解锁读到了字符串头"）。
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_lock)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_unlock)] = true;
                            break;
                        case sema::Builtin::mutex_unlock:
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_unlock)] = true;
                            break;
                        case sema::Builtin::runtime_debug_gc:
                            needed_[static_cast<std::size_t>(abi::Rt::gc_collect)] = true;
                            break;
                        case sema::Builtin::thread_spawn:
                            // `thread::spawn(f, args...)` 的实参缓冲（nargs×8）同样是
                            // fiber_new 接手的运行时内部对象 ⇒ 第三本账（alloc_runtime）。
                            needed_[static_cast<std::size_t>(abi::Rt::alloc_runtime)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::fiber_new)] = true;
                            break;
                        case sema::Builtin::thread_join:
                            needed_[static_cast<std::size_t>(abi::Rt::fiber_join)] = true;
                            break;
                        case sema::Builtin::thread_detach:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_detach)] = true;
                            break;
                        case sema::Builtin::thread_joinable:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_joinable)] = true;
                            break;
                        case sema::Builtin::thread_id:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_id)] = true;
                            break;
                        case sema::Builtin::thread_current_id:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_current_id)] = true;
                            break;
                        case sema::Builtin::thread_list:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_list)] = true;
                            break;
                        case sema::Builtin::thread_name:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_name)] = true;
                            break;
                        case sema::Builtin::thread_set_name:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_set_name)] = true;
                            break;
                        case sema::Builtin::thread_park:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_park)] = true;
                            break;
                        case sema::Builtin::thread_unpark:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_unpark)] = true;
                            break;
                        case sema::Builtin::thread_cancel:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_cancel)] = true;
                            break;
                        case sema::Builtin::thread_blocking:
                            needed_[static_cast<std::size_t>(abi::Rt::thread_blocking)] = true;
                            break;
                        case sema::Builtin::atomic_fetch_add:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_rmw)] = true;
                            break;
                        case sema::Builtin::atomic_fetch_sub:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_rmw)] = true;
                            break;
                        case sema::Builtin::atomic_fetch_and:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_and)] = true;
                            break;
                        case sema::Builtin::atomic_fetch_or:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_or)] = true;
                            break;
                        case sema::Builtin::atomic_fetch_xor:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_xor)] = true;
                            break;
                        case sema::Builtin::atomic_wait:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_wait)] = true;
                            break;
                        case sema::Builtin::atomic_notify_one:
                        case sema::Builtin::atomic_notify_all:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_notify)] = true;
                            break;
                        case sema::Builtin::atomic_exchange:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_exchange)] = true;
                            break;
                        case sema::Builtin::atomic_cas:
                            needed_[static_cast<std::size_t>(abi::Rt::atomic_cas)] = true;
                            break;
                        case sema::Builtin::cv_wait:
                            needed_[static_cast<std::size_t>(abi::Rt::cv_wait)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_unlock)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::mutex_lock)] = true;
                            break;
                        case sema::Builtin::cv_notify_one:
                            needed_[static_cast<std::size_t>(abi::Rt::cv_notify)] = true;
                            break;
                        case sema::Builtin::check_assert:
                        case sema::Builtin::panic_fatal:
                            needed_[static_cast<std::size_t>(abi::Rt::print_str)] = true;
                            needed_[static_cast<std::size_t>(abi::Rt::trap)] = true;
                            break;
                        default: break;
                    }
                }
            }
            walk_calls(c);
        }
    }

    [[nodiscard]] auto rt_index(abi::Rt r) -> std::uint32_t {
        auto i = rt_index_[static_cast<std::size_t>(r)];
        if (i == kNoImport) {
            if (funcs_declared_) {
                // 导入必须全部在内部函数声明之前登记：wasm 的 funcidx 空间里导入在前，
                // 晚加的导入会把已发出的 funcidx 整体挤后一位（静默错位，极难查）。
                error(ErrCode::low_unsupported, kNoNode,
                      std::format("内部错误：导入 '{}' 在函数声明之后才登记", abi::rt_name(r)));
                return 0;
            }
            i = mb_.import_func(std::string{abi::kRuntimeModule}, std::string{abi::rt_name(r)},
                                abi::rt_type(r));
            rt_index_[static_cast<std::size_t>(r)] = i;
        }
        return i;
    }

    [[nodiscard]] auto main_index() const -> std::optional<std::uint32_t> {
        for (const auto& info : sema_.funcs) {
            if (ast_.name_text(ast_.node(info.decl).a) != "main") continue;
            if (auto it = func_index_.find(info.decl); it != func_index_.end()) return it->second;
        }
        return std::nullopt;
    }

    // —— 字符串池 ——
    [[nodiscard]] auto intern_string(std::string_view s) -> std::uint32_t {
        if (auto it = string_offsets_.find(std::string{s}); it != string_offsets_.end()) {
            return it->second;
        }
        const auto offset = static_cast<std::uint32_t>(data_base_ + vt_blob_.size() +
                                                      string_blob_.size());
        const auto len = static_cast<std::uint32_t>(s.size());
        string_blob_.push_back(static_cast<char>(len & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 8) & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 16) & 0xFF));
        string_blob_.push_back(static_cast<char>((len >> 24) & 0xFF));
        for (char c : s) string_blob_.push_back(c);
        string_blob_.push_back('\0');
        string_offsets_.emplace(std::string{s}, offset);
        return offset;
    }

    // —— 类型转换 ——
    void coerce(CodeBuilder& cb, ValType from, ValType to) {
        if (from == to) return;
        if (from == ValType::i32 && to == ValType::i64) cb.op(WOp::i64_extend_i32_s);
        else if (from == ValType::i64 && to == ValType::i32) cb.op(WOp::i32_wrap_i64);
        else if (from == ValType::i32 && to == ValType::f64) cb.op(WOp::f64_convert_i32_s);
        else if (from == ValType::i64 && to == ValType::f64) cb.op(WOp::f64_convert_i64_s);
        else if (from == ValType::f64 && to == ValType::i32) cb.op(WOp::i32_trunc_f64_s);
        else if (from == ValType::f64 && to == ValType::i64) cb.op(WOp::i64_trunc_f64_s);
        else if (from == ValType::i32 && to == ValType::f32) cb.op(WOp::f32_convert_i32_s);
        else if (from == ValType::i64 && to == ValType::f32) cb.op(WOp::f32_convert_i64_s);
        else if (from == ValType::f32 && to == ValType::f64) cb.op(WOp::f64_promote_f32);
        else if (from == ValType::f64 && to == ValType::f32) cb.op(WOp::f32_demote_f64);
        else if (from == ValType::f32 && to == ValType::i32) cb.op(WOp::i32_trunc_f32_s);
        else if (from == ValType::f32 && to == ValType::i64) cb.op(WOp::i64_trunc_f32_s);
    }

    // —— 控制层数（break/continue 用相对深度）——
    void push_ctrl() { ctrl_.push_back(0); }
    void pop_ctrl() { ctrl_.pop_back(); }
    [[nodiscard]] auto level() const noexcept -> int {
        return static_cast<int>(ctrl_.size());
    }

    // —— 对象帧（§4 对象模型 / §22.7 RAII）——
    static constexpr std::uint32_t kNoSlot = 0xFFFFFFFFu;

    struct ObjSlot {
        NodeId decl{kNoNode};
        TypeId type{};
        std::uint32_t ptr_slot{kNoSlot};   // 局部槽：用户类型存地址，宿主句柄存句柄
        std::uint32_t live_local{kNoSlot};  // 生命周期标志（1 = 需要析构）
        std::uint32_t offset{};
        std::uint32_t iter_slot{kNoSlot};   // vector 的遍历下标（析构/扩容用）
        bool live_init{false};              // 进入函数时已构造（move 参数）
        bool is_host{false};
        bool is_vector{false};              // std::vector<T>：帧内 {ptr,len,cap} 三格
        bool is_ptr_object{false};          // std::unique_ptr<T>：帧内一格 i32（指针，0 = 空）
        /// @managed 的引用：帧内一格 i32（GC 句柄）。出口**不清零就会变成 GC 的假根**：
        /// 保守扫描看到槽里残留的旧句柄，会把已经不可达的对象当成活的（§5.3）。
        bool is_managed{false};
        bool from_param{false};             // 地址由实参传入（move 参数），不由序言计算
        bool copy_param{false};             // copy 参数：序言把实参对象复制到本帧
        std::uint32_t copy_src_slot{kNoSlot};  // copy 参数进入时的源地址（参数局部槽）
        /// §22.3.1 第 6 条：`static` 局部对象。存储不在本帧，而在数据区的静态槽
        /// （`static_obj_addr_`）；`ptr_slot` 是运行期填"静态槽地址"的局部，
        /// 序言不设它（见 lower_function 的 obj_slots 循环），出口也**不**析构
        /// （销毁由 `_start` 返回后的 LIFO 登记表负责，见 `Vm::finalize_statics`）。
        bool is_static{false};
    };

    std::vector<ObjSlot> obj_slots_{};
    std::unordered_map<NodeId, std::uint32_t> obj_of_decl_{};
    std::vector<std::vector<std::uint32_t>> scopes_{};
    /// 宿主对象句柄的作用域表：离开作用域时调用 `Class.__release`。
    struct HostHandle {
        std::uint32_t slot{kNoSlot};
        std::uint32_t ref{0};
    };
    std::vector<std::vector<HostHandle>> host_scopes_{};
    std::uint32_t frame_size_{0};
    std::uint32_t fp_local_{kNoSlot};
    std::uint32_t extra_locals_{0};
    std::vector<ValType> extra_local_types_{};  // 与 next_local 的分配一一对应
    /// 本函数里存 GC 句柄的局部槽（gcmap 的局部根位图）。
    std::vector<std::uint32_t> cur_handle_locals_{};
    std::unordered_map<std::uint32_t, std::vector<std::uint32_t>> handle_locals_by_func_{};
    void note_handle_local(std::uint32_t slot) {
        if (slot == kNoSlot) return;
        for (auto s : cur_handle_locals_) {
            if (s == slot) return;
        }
        cur_handle_locals_.push_back(slot);
    }
    std::uint32_t cur_this_slot_{kNoSlot};
    /// 本函数若是 sret（按值返回用户类型），这里是隐藏形参（目的地址）的槽号。
    std::uint32_t sret_slot_{kNoSlot};
    std::vector<std::uint32_t> scratch_locals_{};
    /// 用户元素容器深拷贝的内联循环临时槽（见 emit_vector_clone_user）。
    std::vector<std::uint32_t> clone_slots_{};

    // —— 成员默认值的帧预扫描（§4 对象模型 / §22）——
    // 成员默认值由 emit_member_defaults 发射，**地址属于当前正在降级的那个函数**；
    // 默认值里再构造用户类型（`p: Point = Point()`）、调宿主多返回值函数时，需要的
    // 临时对象槽与 scratch 局部同样只能来自本帧。wasm 的局部必须函数头一次声明，
    // 所以 lower_function 在定稿 locals 之前按"本帧会构造哪些类型"做一次传递闭包
    // 扫描（见 scan_member_defaults）：只对真的会被构造的类型付代价。
    struct DefaultEdge {
        TypeId to{kInvalidType};
        std::uint32_t count{0};
    };
    std::vector<TypeId> default_types_{};                   // 闭包里的类型（发现顺序）
    std::vector<std::uint32_t> default_sites_{};            // 本帧里的直接构造点数
    std::vector<std::vector<DefaultEdge>> default_edges_{};  // 该类型"发射一次"里又构造谁
    std::vector<std::vector<ValType>> default_scratch_per_{};  // "发射一次"的 scratch 需求
    std::vector<ValType> default_scratch_{};                // 按发射次数加权后的总需求
    std::vector<std::uint32_t> default_weight_{};           // 发射次数（每个函数重算）
    /// 默认值的聚合拷贝里是否有"元素带用户拷贝构造的容器"（决定预留 clone_slots_）。
    bool default_needs_clone_slots_{false};
    /// 扫描期的写入目标（默认值里再构造 → 记成上层的边）。用下标而不是指针：
    /// default_types_/default_edges_ 会在扫描中继续 push_back 而重新分配。
    std::uint32_t default_edges_sink_{kNoSlot};
    std::uint32_t default_scratch_sink_{kNoSlot};
    /// 发射次数的上界：默认值构造成环时（`T` 的默认值构造 `T`）传播会发散，
    /// 而上限之内已经远超真实需要；超限说明源码本身就无限递归，与这里的上界无关。
    static constexpr std::uint32_t kMaxDefaultEmissions = 64;
    TypeId checked_bounds_type_{kInvalidType};
    std::vector<ValType> scratch_types_{};
    std::vector<bool> scratch_used_{};
    /// 表达式位置的容器字面量 → 存放 12 字节头的地址槽（同一个节点重复求值时复用，
    /// 避免 scratch 池被重复占用耗尽）
    std::unordered_map<NodeId, std::uint32_t> vec_init_addr_{};
    /// rethrow() 需要知道"当前 catch 的载荷槽与 tag"（§23.1 身份不变）
    struct RethrowInfo {
        std::uint32_t payload_slot{kNoSlot};
        std::uint32_t tag{0};
    };
    std::vector<RethrowInfo> rethrow_stack_{};
    std::uint32_t max_frame_bytes_{0};
    std::uint32_t frame_base_{0};

    /// 收集本函数体需要的"表达式级临时局部"类型（装箱地址、异常载荷槽）。
    /// wasm 的局部声明必须在函数头一次给全，所以先算后建。
    void collect_scratch(NodeId id, std::vector<ValType>& out) const {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::func_decl) continue;  // 嵌套函数自有一套
            collect_scratch_node(c, out);
            collect_scratch(c, out);
        }
    }

    /// 单个结点的 scratch 需求（子树交给 collect_scratch 递归）。
    /// 拆出来是为了让成员默认值表达式可以按表达式根结点扫一遍。
    void collect_scratch_node(NodeId c, std::vector<ValType>& out) const {
        {
            const auto& cn = ast_.node(c);
            if (cn.kind == NodeKind::assign) {
                // 整体赋值要 dst/src 两个地址暂存：用户类型（逐成员/用户赋值运算符）、
                // 容器（深拷贝）、pair。少算会让 lowering 报"预扫描没算够"。
                const auto lt = ast_.type(ast_.node(cn.first_child).type);
                if (lt.prim == Prim::user || lt.prim == Prim::vector_ || lt.prim == Prim::pair_ ||
                    lt.prim == Prim::expected_) {
                    out.push_back(ValType::i32);
                    out.push_back(ValType::i32);
                }
            } else if (cn.kind == NodeKind::return_stmt) {
                if (ast_.type(current_return_).prim == Prim::expected_) out.push_back(ValType::i32);
            } else if (cn.kind == NodeKind::decl) {
                // §23.5：`e: expected<T,E> = ...` 的声明初值也走 `emit_expected_box`，同样要暂存箱句柄。
                // 旧实现只在 `return_stmt` 预留，于是"函数不返回 expected、但局部声明了它"会在
                // lowering 报 `E_WASM_0304 局部索引越界`——循环体里声明一次就撞上。
                if (cn.b != kInvalidType && ast_.type(cn.b).prim == Prim::expected_) {
                    out.push_back(ValType::i32);
                }
                // §22.3.1 第 6 条：`static` 用户对象的构造走局部对象的同一条路径
                // （聚合拷贝 / 调用点装箱需要一个源地址暂存 + 一个临时）。
                if ((cn.flags & kFlagStatic) != 0 && cn.b != kInvalidType &&
                    ast_.type(cn.b).prim == Prim::user && !is_managed(cn.b)) {
                    out.push_back(ValType::i32);
                    out.push_back(ValType::i32);
                }
            } else if (cn.kind == NodeKind::throw_stmt) {
                const auto e = cn.first_child;
                if (e != kNoNode && ast_.type(ast_.node(e).type).prim == Prim::user) {
                    out.push_back(ValType::i32);  // 对象地址
                    out.push_back(ValType::i32);  // 箱地址
                }
            } else if (cn.kind == NodeKind::name) {
                // §2.9 创建闭包：环境记录地址要先落一格 i32 暂存（要写多次）。
                const auto s = sema_.symbols[c];
                if (s.kind == sema::SymKind::func) {
                    const auto* caps = captures_of(s.index);
                    if (caps != nullptr && !caps->empty()) out.push_back(ValType::i32);
                }
            } else if (cn.kind == NodeKind::call) {
                auto ccs = ast_.children(c);
                // `e.emplace(...)` 也会 `emit_expected_box`，需要一个 i32 暂存箱句柄
                if (sema_.symbols[c].kind == sema::SymKind::builtin &&
                    static_cast<sema::Builtin>(sema_.symbols[c].index) ==
                        sema::Builtin::expected_emplace) {
                    out.push_back(ValType::i32);
                }
                // §2.9 间接调用：搬运闭包环境需要一个 i32 暂存（函数值要读两次）。
                if (has_closures_ && !ccs.empty() &&
                    (sema_.symbols[ccs[0]].kind == sema::SymKind::local ||
                     sema_.symbols[ccs[0]].kind == sema::SymKind::capture) &&
                    ast_.type(ast_.node(ccs[0]).type).prim == Prim::function_) {
                    out.push_back(ValType::i32);
                }
                // 成员方法调用可能退化成虚派发，需要 1 个 i32 暂存接收者
                if (!ccs.empty() && sema_.symbols[ccs[0]].kind == sema::SymKind::method) {
                    out.push_back(ValType::i32);
                }
                // @managed 构造：句柄先落一个 i32 暂存槽，再在 GC 堆上构造
                if (!ccs.empty() && sema_.symbols[ccs[0]].kind == sema::SymKind::ctor &&
                    is_managed(ast_.node(c).type)) {
                    out.push_back(ValType::i32);
                }
                // §9.4 多返回值：两个 wasm 结果各自先落一个同类型临时局部，
                // 再按 pair 布局写入载体（栈顶顺序不能直接当"地址底下两个值"用）。
                if (!ccs.empty() && sema_.symbols[ccs[0]].kind == sema::SymKind::host) {
                    if (const auto* hps = host_pair_symbol(c); hps != nullptr) {
                        for (const auto sc : hps->results) out.push_back(scalar_valtype(sc));
                    }
                }
                if (!ccs.empty() && sema_.symbols[ccs[0]].kind == sema::SymKind::builtin) {
                    const auto cb2 = static_cast<sema::Builtin>(sema_.symbols[ccs[0]].index);
                    if (sema_.symbols[ccs[0]].kind == sema::SymKind::func &&
                        variadic_funcs_.contains(sema_.symbols[ccs[0]].index)) {
                        out.push_back(ValType::i32);  // 变长调用的临时容器头地址
                    }
                    if (cb2 == sema::Builtin::min_value || cb2 == sema::Builtin::max_value) {
                        out.push_back(ValType::i64);
                        out.push_back(ValType::i64);
                    }
                    if (cb2 == sema::Builtin::abs_value) {
                        out.push_back(ValType::i64);
                    }
                    if (cb2 == sema::Builtin::format_call) {
                        out.push_back(ValType::i32);
                        out.push_back(ValType::i32);
                    }
                    if (cb2 == sema::Builtin::expected_value ||
                        cb2 == sema::Builtin::expected_error) {
                        out.push_back(ValType::i32);
                    }
                    if (cb2 == sema::Builtin::optional_value ||
                        cb2 == sema::Builtin::optional_value_or) {
                        // 接收者只求值一次（可能是带副作用的调用）：箱句柄先落一格。
                        out.push_back(ValType::i32);
                    }
                    if (cb2 == sema::Builtin::thread_spawn) {
                        out.push_back(ValType::i32);  // 执行体令牌（thread_begin 的返回值）
                    }
                    if (cb2 == sema::Builtin::string_substr && ccs.size() == 2) {
                        out.push_back(ValType::i32);
                        out.push_back(ValType::i32);
                    }
                    if (cb2 == sema::Builtin::vector_resize) {
                        out.push_back(ValType::i32);
                        out.push_back(ValType::i32);
                    }
                    // 旧 message-only 形态：`std::unexpected("bad")` 且 E = std::error，
                    // lowering 要先把消息装进一个 std::error 对象（句柄暂存 1 格）。
                    if (cb2 == sema::Builtin::make_unexpected) {
                        const auto ut = ast_.type(ast_.node(c).type);
                        const bool err_payload = ut.prim == Prim::unexpected_ &&
                                                 ast_.type(ut.pointee).prim == Prim::error_;
                        if (err_payload && ccs.size() > 1 &&
                            ast_.type(ast_.node(ccs[1]).type).prim == Prim::string_) {
                            out.push_back(ValType::i32);
                        }
                    }
                    if (cb2 == sema::Builtin::vector_span) {
                        out.push_back(ValType::i32);  // 源 vector 头地址
                    }
                    if (cb2 == sema::Builtin::println || cb2 == sema::Builtin::print) {
                        // 枚举实参按名字打印：每个枚举实参 1 个 i32 暂存值。
                        // （插值串里出现的枚举段由 interp_string 分支自己算，不会重复。）
                        for (std::size_t ai = 2; ai < ccs.size(); ++ai) {
                            if (ast_.type(ast_.node(ccs[ai]).type).prim == Prim::enum_) {
                                out.push_back(ValType::i32);
                            }
                        }
                    }
                    if (cb2 == sema::Builtin::span_at) {
                        out.push_back(ValType::i32);  // span 头地址
                        out.push_back(ValType::i32);  // 下标
                        // --checked-bounds 在越界点要造一个 std::error（句柄暂存）
                        if (opt_.checked_bounds) out.push_back(ValType::i32);
                    }
                    if (cb2 == sema::Builtin::str_split_ws ||
                        cb2 == sema::Builtin::string_split) {
                        // 12 字节 vector 头在函数头预留：这里只是声明，不实际分配
                    }
                    if (cb2 == sema::Builtin::vector_push) {
                        for (int k = 0; k < 4; ++k) out.push_back(ValType::i32);
                    } else if (cb2 == sema::Builtin::vector_shrink) {
                        out.push_back(ValType::i32);
                    } else if (cb2 == sema::Builtin::vector_sort ||
                               cb2 == sema::Builtin::vector_stable_sort) {
                        // 冒泡/稳定冒泡：va / i / j / 换位地址 4 个 i32 + 换位暂存
                        // （i64 + f64 + f32 + i32 各一份，按元素宽度取用）
                        for (int k = 0; k < 4; ++k) out.push_back(ValType::i32);
                        out.push_back(ValType::i64);
                        out.push_back(ValType::f64);
                        out.push_back(ValType::f32);
                        out.push_back(ValType::i32);
                    } else if (cb2 == sema::Builtin::vector_for_each) {
                        // 逐元素直接调用：va（头地址）+ i（下标）
                        out.push_back(ValType::i32);
                        out.push_back(ValType::i32);
                    }
                }
            } else if (cn.kind == NodeKind::assign) {
                // 聚合成员赋值（obj.m = v）的深拷贝：目的地址 + 源地址两个暂存槽。
                const auto lhs = cn.first_child;
                const bool lhs_is_member =
                    lhs != kNoNode &&
                    (ast_.node(lhs).kind == NodeKind::member ||
                     (ast_.node(lhs).kind == NodeKind::name &&
                      sema_.symbols[lhs].kind == sema::SymKind::member));
                if (lhs_is_member) {
                    const auto mt = ast_.node(lhs).type;
                    const auto mp = ast_.type(mt).prim;
                    const auto* mti = type_info(mt);
                    if (mp == Prim::pair_ || mp == Prim::span_ ||
                        (mp == Prim::user && (mti == nullptr || !mti->is_managed))) {
                        out.push_back(ValType::i32);
                        out.push_back(ValType::i32);
                    }
                }
            } else if (cn.kind == NodeKind::make_unique) {
                out.push_back(ValType::i32);  // 分配出来的对象地址
            } else if (cn.kind == NodeKind::for_range) {
                out.push_back(ValType::i32);  // 容器地址 / 范围终点
                out.push_back(ValType::i32);  // 元素下标
            } else if (cn.kind == NodeKind::fiber_stmt) {
                out.push_back(ValType::i32);  // 执行体令牌（thread_begin 的返回值）
            } else if (cn.kind == NodeKind::select_stmt) {
                // 每个非 default 分支 1 个 i32：该分支的通道句柄（只求值一次）。
                // 无 default 时 `lower_select` 还要多要 1 个 i32 存等待表地址
                // （`{chan,kind}×n`，走 `alloc_runtime`）——缓冲本身换了账本，
                // 但**槽位**仍必须在这里算够，否则报"select 需要 1 个缓冲临时局部"。
                // （旧实现漏了这一格：只要分支体里恰好有插值串/赋值等其它 scratch 需求
                //   就会被"白送"的槽掩盖，纯 select 脚本才暴露。）
                bool has_default = false;
                for (auto cc : ast_.children(c)) {
                    if (static_cast<SelectCaseKind>(ast_.node(cc).a) ==
                        SelectCaseKind::default_) {
                        has_default = true;
                        continue;
                    }
                    out.push_back(ValType::i32);
                }
                if (!has_default) out.push_back(ValType::i32);
            } else if (cn.kind == NodeKind::inspect_stmt) {
                // inspect：被检值暂存（按类型宽度）+ matched 标志
                const auto subj = ast_.node(cn.first_child).type;
                out.push_back(sema::to_valtype(ast_.type(subj)));
                out.push_back(ValType::i32);
            } else if (cn.kind == NodeKind::index) {
                out.push_back(ValType::i32);  // 容器头地址
                out.push_back(ValType::i32);  // 下标
                out.push_back(ValType::i32);  // 元素地址（赋值用）
                // --checked-bounds 在越界点要造一个 std::error（句柄暂存）
                if (opt_.checked_bounds) out.push_back(ValType::i32);
            } else if (cn.kind == NodeKind::interp_string) {
                // 插值作为值：acc（已拼接的串）+ tmp（下一段）
                out.push_back(ValType::i32);
                out.push_back(ValType::i32);
                // 枚举段的名字映射要 1 个 i32 暂存（每段各一个：链式 if 内不能复用）
                for (auto sc = cn.first_child; sc != kNoNode; sc = ast_.node(sc).next_sibling) {
                    if (ast_.node(sc).kind == NodeKind::string_lit) continue;
                    if (ast_.type(ast_.node(sc).type).prim == Prim::enum_) {
                        out.push_back(ValType::i32);
                    }
                }
            } else if (cn.kind == NodeKind::vector_init) {
                // 表达式位置的容器字面量（`g.push_back(std::vector<i64>{1, 2})`）：
                // 12 字节头得先落在帧内，再交给调用方——需要一个地址槽。
                // 作为声明初始化的那一个会白占一格，12 字节的帧空间换实现简单。
                out.push_back(ValType::i32);
            } else if (cn.kind == NodeKind::try_stmt) {
                const auto cls = ast_.children(c);
                for (std::size_t i = 1; i < cls.size(); ++i) {
                    const auto& cl = ast_.node(cls[i]);
                    if ((cl.flags & kFlagCatchAll) != 0) continue;
                    // 只有用户类型需要"载荷暂存槽"（箱地址）；标量直接落变量局部
                    if (ast_.type(cl.b).prim == Prim::user) out.push_back(payload_vt(cl.b));
                }
            }
        }
    }

    /// 取一个指定类型的临时局部；同类型可复用则复用，否则按预扫描顺序取新的。
    [[nodiscard]] auto scratch_local(ValType vt) -> std::uint32_t {
        for (std::size_t i = 0; i < scratch_locals_.size(); ++i) {
            if (!scratch_used_[i] && scratch_types_[i] == vt) {
                scratch_used_[i] = true;
                return scratch_locals_[i];
            }
        }
        return kNoSlot;
    }

    [[nodiscard]] auto next_local(std::uint32_t base, ValType vt = ValType::i32) -> std::uint32_t {
        extra_local_types_.push_back(vt);  // 函数头按真实类型声明（§15.4：曾有 i64
                                           // scratch 被声明成 i32，校验器当场抓住）
        return base + extra_locals_++;
    }

    [[nodiscard]] static auto log2_align(std::uint32_t size) noexcept -> std::uint32_t {
        switch (size) {
            case 1: return 0;
            case 2: return 1;
            case 8: return 3;
            default: return 2;
        }
    }

    [[nodiscard]] static auto load_op(std::uint32_t size, Prim p) noexcept -> WOp {
        if (p == Prim::float32) return WOp::f32_load;
        if (p == Prim::float64) return WOp::f64_load;
        if (p == Prim::int64 || p == Prim::uint64) return WOp::i64_load;
        if (size == 1) return WOp::i32_load8_u;
        if (size == 2) return WOp::i32_load16_u;
        return WOp::i32_load;
    }

    [[nodiscard]] static auto store_op(std::uint32_t size, Prim p) noexcept -> WOp {
        if (p == Prim::float32) return WOp::f32_store;
        if (p == Prim::float64) return WOp::f64_store;
        if (p == Prim::int64 || p == Prim::uint64) return WOp::i64_store;
        if (size == 1) return WOp::i32_store8;
        if (size == 2) return WOp::i32_store16;
        return WOp::i32_store;
    }

    /// 对象地址 = 指针槽 + 字段偏移（地址已在栈上）。
    void emit_field_arg(std::uint32_t offset) {
        if (offset == 0) return;
        cb_->i32_const(static_cast<std::int32_t>(offset));
        cb_->op(WOp::i32_add);
    }

    void emit_load_field(Prim prim, std::uint32_t size, std::uint32_t offset) {
        cb_->load(load_op(size, prim), log2_align(size), offset);
    }

    // —— std::expected<T, E>（§23.5）：语义是「一个 bool + 一个联合体」，
    // 落地成宿主堆上的 24 字节箱子，脚本侧只传 i32 句柄。箱子不回收（GC 域交付前一直存活），
    // 已记入 docs/deviations.md。
    // §22.1 口径：箱子是**运行时内部表示对象**（不是用户图类型、也不是容器/字符串存储），
    // 所以分配走 `alloc_runtime` 进第三本账 `runtime_bytes`，不再落进 `storage_bytes`。

    /// 把 expr 按类型 t 写进「栈顶地址 + offset」处。
    void emit_store_as(TypeId t, std::uint32_t offset, NodeId expr) {
        const auto ref = ast_.type(t);
        const auto vt = sema::to_valtype(ref);
        const auto got = lower_expr(expr, vt);
        coerce(*cb_, got, vt);
        const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
        cb_->load(store_op(size, ref.prim), log2_align(size), offset);
    }

    /// 造一个 expected 箱子：flag = ok，载荷写到 value/error 格；结果句柄留在栈上。
    /// 分配走 `alloc_runtime`（§22.1 第三本账：运行时内部对象）。
    void emit_expected_box(bool ok, TypeId payload_type, NodeId payload) {
        const auto slot = scratch_local(ValType::i32);
        cb_->i32_const(static_cast<std::int32_t>(abi::kExpectedSize));
        cb_->call(rt_index(abi::Rt::alloc_runtime));
        cb_->local_set(slot);
        cb_->local_get(slot);
        cb_->i32_const(ok ? 1 : 0);
        cb_->load(WOp::i32_store, 2, abi::kExpectedFlagOffset);
        if (payload != kNoNode) {
            cb_->local_get(slot);
            emit_store_as(payload_type, ok ? abi::kExpectedValueOffset : abi::kExpectedErrorOffset,
                          payload);
        }
        cb_->local_get(slot);
    }

    // —— std::error（§10 错误模型）：宿主堆上 16 字节块，脚本侧的值是 4 字节句柄 ——
    //
    // 布局（与 abi 的 expected 箱同域，但**独立分配**，所以不进 kExpectedSize）：
    //   code     i64 @ 0   稳定整数码（ScriptErrCode 或用户给的任意 i64）
    //   category i32 @ 8   分类字符串句柄（"user"/"bounds"/"runtime"/...）
    //   message  i32 @ 12  消息字符串句柄（与 v0.22 的 message 语义一致）
    //
    // 为什么是句柄而不是帧内聚合：`throw` 的 tag 载荷只能是单个 wasm 值，而 error 要
    // 活着穿过栈帧（catch 到作用域外、塞进 expected 的 error 格）。16 字节按值传需要
    // 多重返回值或隐式 sret，代价与风险都远大于一次 16 字节分配；
    // 分配来自 `abi::Rt::alloc_runtime`（宿主堆 bump arena，同一对齐），计入
    // `stats_runtime_bytes` / `runtime_live_bytes`（§22.1 第三本账：运行时内部对象），
    // **不**计入 GC 的 live bytes，也不回收。
    // 记账口径与 expected 箱一致：两者都是异常/错误通道的运行时表示对象。
    static constexpr std::uint32_t kErrorBytes = 16;
    static constexpr std::uint32_t kErrorCodeOff = 0;
    static constexpr std::uint32_t kErrorCategoryOff = 8;
    static constexpr std::uint32_t kErrorMessageOff = 12;

    /// 把 `std::error` 的规范化 TypeId 拿到（`ast_.add_type` 去重，所以与脚本里
    /// `catch(e: std::error)` / `std::expected<T, std::error>` 用的是同一个 id ⇒ tag 一致）。
    auto error_type_id() -> TypeId {
        if (checked_bounds_type_ != kInvalidType) return checked_bounds_type_;
        cupel::syntax::TypeRef r{};
        r.prim = Prim::error_;
        checked_bounds_type_ = ast_.add_type(r);
        return checked_bounds_type_;
    }

    /// 构造一个 std::error，句柄留在栈上。三格各允许「表达式」或「字面量」二选一：
    /// - code：code_expr 为 kNoNode 时用 literal_code（默认 0）
    /// - category：category_expr 为 kNoNode 时把 literal_category intern 成字符串
    /// - message：message_expr 为 kNoNode 时用 literal_message（已是字符串句柄，
    ///   0 表示空串）
    /// 需要 1 个 i32 scratch 槽存句柄（alloc 的结果要写三次字段）；调用方负责预留。
    void emit_error_object(std::uint32_t slot, NodeId code_expr, NodeId category_expr,
                           NodeId message_expr, std::int64_t literal_code,
                           std::string_view literal_category, std::uint32_t literal_message) {
        if (slot == kNoSlot) {
            error(ErrCode::low_unsupported, kNoNode,
                  "内部错误：std::error 构造需要 1 个临时局部，预扫描没算够");
            cb_->i32_const(0);
            return;
        }
        cb_->i32_const(static_cast<std::int32_t>(kErrorBytes));
        cb_->call(rt_index(abi::Rt::alloc_runtime));
        cb_->local_set(slot);
        // code：i64 @ 0（8 字节对齐，alloc 保证 8 字节对齐）
        cb_->local_get(slot);
        if (code_expr != kNoNode) {
            const auto got = lower_expr(code_expr, ValType::i64);
            coerce(*cb_, got, ValType::i64);
        } else {
            cb_->i64_const(literal_code);
        }
        cb_->load(WOp::i64_store, 3, kErrorCodeOff);
        // category：i32 字符串句柄 @ 8
        cb_->local_get(slot);
        if (category_expr != kNoNode) {
            const auto got = lower_expr(category_expr, ValType::i32);
            coerce(*cb_, got, ValType::i32);
        } else {
            cb_->i32_const(static_cast<std::int32_t>(intern_string(literal_category)));
        }
        cb_->load(WOp::i32_store, 2, kErrorCategoryOff);
        // message：i32 字符串句柄 @ 12（缺省是空串，**不是** 0：0 号句柄没有字符串头）
        cb_->local_get(slot);
        if (message_expr != kNoNode) {
            const auto got = lower_expr(message_expr, ValType::i32);
            coerce(*cb_, got, ValType::i32);
        } else {
            cb_->i32_const(static_cast<std::int32_t>(
                literal_message != 0 ? literal_message : intern_string("")));
        }
        cb_->load(WOp::i32_store, 2, kErrorMessageOff);
        cb_->local_get(slot);
    }

    /// 递归析构：先成员（逆序），再自身 dtor。push_addr 负责把对象地址压栈。
    void emit_destroy_value(TypeId t, const std::function<void()>& push_addr) {
        const auto tidx = type_idx(t);
        if (tidx == sema::kNoType) return;
        const auto& ti = sema_.types[tidx];
        for (auto it = ti.members.rbegin(); it != ti.members.rend(); ++it) {
            const auto m = type_idx(it->type);
            if (m == sema::kNoType) continue;
            const auto off = it->offset;
            emit_destroy_value(it->type, [&, off] {
                push_addr();
                emit_field_arg(off);
            });
        }
        if (ti.dtor != kNoNode) {
            if (auto f = func_index_.find(ti.dtor); f != func_index_.end()) {
                push_addr();
                cb_->call(f->second);
            }
        }
    }

    // —— 退出期析构（§22.3.1 第 6 条）：静态槽 / 模块级对象的**完整**析构函数 ——
    //
    // 与 `emit_destroy_value` 的关系：后者是作用域出口的内联快捷路径（只递归用户类型
    // 成员）；退出期析构要把**资源**也放掉——`std::vector` 成员逐元素析构、
    // `unique_ptr` 成员 delete 一格——而且必须在独立函数里做（需要自己的局部槽做
    // 元素循环，不能借用调用者的 scratch）。因此这里为每个可析构类型生成一个
    // `(i32 this) -> ()`，可被静态槽登记表按函数索引直接调用。
    //
    // 生成时机：在函数体降级期间**按需**声明（`declare_func`），与 `synth_member_dtor`
    // 同一机制——内部函数索引只追加、不改写已发出的 call 立即数。函数体先在映射表里
    // 占位再发射，保证 `Node { xs: vector<Node> }` 这类自引用能自然收敛。

    /// 该类型在退出期是否需要跑析构代码（成员递归；图类型交给 GC，不算）。
    [[nodiscard]] auto needs_destroy(TypeId t, std::vector<std::uint32_t>& seen) const -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::user) {
            const auto idx = type_idx(t);
            if (idx == sema::kNoType) return false;
            const auto& ti = sema_.types[idx];
            if (ti.is_managed) return false;  // 销毁终点是 GC 回收点（§22.6）
            if (std::ranges::find(seen, idx) != seen.end()) return false;
            seen.push_back(idx);
            if (ti.dtor != kNoNode) return true;
            for (const auto& m : ti.members) {
                if (needs_destroy(m.type, seen)) return true;
            }
            return false;
        }
        if (p == Prim::vector_) {
            const auto e = vector_elem(t);
            return e != kInvalidType && needs_destroy(e, seen);
        }
        if (p == Prim::unique_ptr_) return unique_ptr_elem(t) != kInvalidType;
        if (p == Prim::pair_) {
            for (const auto a : ast_.type_args_at(ast_.type(t).args)) {
                if (needs_destroy(a, seen)) return true;
            }
            return false;
        }
        return false;
    }
    [[nodiscard]] auto needs_destroy(TypeId t) const -> bool {
        std::vector<std::uint32_t> seen{};
        return needs_destroy(t, seen);
    }

    /// 生成/复用一个 `(i32 this) -> ()` 的完整析构函数（成员逆序 + 自身 dtor）。
    auto destroy_fn_of(std::uint32_t type_index) -> std::uint32_t {
        if (const auto it = destroy_fn_.find(type_index); it != destroy_fn_.end()) {
            return it->second;
        }
        if (type_index >= sema_.types.size()) return kNoImport;
        const auto& ti = sema_.types[type_index];
        if (ti.is_managed) return kNoImport;
        const auto fn = mb_.declare_func(cupel::wasm::FuncType{{ValType::i32}, {}});
        destroy_fn_[type_index] = fn;
        CodeBuilder cb{};
        auto* saved_cb = cb_;
        auto saved_ctrl = std::move(ctrl_);
        ctrl_.clear();
        cb_ = &cb;
        for (auto it = ti.members.rbegin(); it != ti.members.rend(); ++it) {
            const auto off = it->offset;
            const auto push_addr = [&] {
                cb.local_get(0);
                if (off != 0) {
                    cb.i32_const(static_cast<std::int32_t>(off));
                    cb.op(WOp::i32_add);
                }
            };
            // unique_ptr 成员：地址是"指针格"，delete 语义由 emit_delete_cell 给出。
            if (ast_.type(it->type).prim == Prim::unique_ptr_) {
                emit_delete_cell(it->type, push_addr);
                continue;
            }
            const auto sub = destroy_at_fn(it->type);
            if (sub == kNoImport) continue;
            push_addr();
            cb.call(sub);
        }
        // 基类子对象不单独递归：`ti.members` 已含继承成员（sema 复制进派生表），
        // 与 `emit_destroy_value` 的口径一致。
        if (ti.dtor != kNoNode) {
            if (auto f = func_index_.find(ti.dtor); f != func_index_.end()) {
                cb.local_get(0);
                cb.call(f->second);
            }
        }
        cb.end();
        cb_ = saved_cb;
        ctrl_ = std::move(saved_ctrl);
        mb_.define_func(fn, {}, std::move(cb).take());
        return fn;
    }

    /// vector 的元素循环析构函数 `(i32 hdr_addr) -> ()`：逐元素调用元素的析构，
    /// 最后把 len 清零（幂等）。元素没有析构时返回 kNoImport（不生成代码）。
    auto destroy_vec_fn_of(TypeId vec_type) -> std::uint32_t {
        if (const auto it = destroy_vec_fn_.find(vec_type); it != destroy_vec_fn_.end()) {
            return it->second;
        }
        const auto elem = vector_elem(vec_type);
        if (elem == kInvalidType) return kNoImport;
        const auto elem_fn = destroy_at_fn(elem);
        if (elem_fn == kNoImport) return kNoImport;
        const auto esize = static_cast<std::int32_t>(vector_elem_size(elem));
        const auto fn = mb_.declare_func(cupel::wasm::FuncType{{ValType::i32}, {}});
        destroy_vec_fn_[vec_type] = fn;
        CodeBuilder cb{};
        auto* saved_cb = cb_;
        auto saved_ctrl = std::move(ctrl_);
        ctrl_.clear();
        cb_ = &cb;
        cb.local_get(0);
        cb.load(WOp::i32_load, 2, kVecLenOff);
        cb.if_(ValType::empty);
        push_ctrl();
        cb.i32_const(0);
        cb.local_set(1);
        const int exit_level = level();
        cb.block(ValType::empty);
        push_ctrl();
        const int loop_level = level();
        cb.loop(ValType::empty);
        push_ctrl();
        cb.local_get(1);
        cb.local_get(0);
        cb.load(WOp::i32_load, 2, kVecLenOff);
        cb.op(WOp::i32_ge_s);
        cb.br_if(static_cast<std::uint32_t>(level() - 1 - exit_level));
        cb.local_get(0);
        cb.load(WOp::i32_load, 2, kVecPtrOff);
        cb.local_get(1);
        cb.i32_const(esize);
        cb.op(WOp::i32_mul);
        cb.op(WOp::i32_add);
        cb.call(elem_fn);
        cb.local_get(1);
        cb.i32_const(1);
        cb.op(WOp::i32_add);
        cb.local_set(1);
        cb.br(static_cast<std::uint32_t>(level() - 1 - loop_level));
        cb.end();  // loop
        pop_ctrl();
        cb.end();  // block
        pop_ctrl();
        cb.local_get(0);
        cb.i32_const(0);
        cb.load(WOp::i32_store, 2, kVecLenOff);
        cb.end();  // if
        pop_ctrl();
        cb.end();  // 函数体 end
        cb_ = saved_cb;
        ctrl_ = std::move(saved_ctrl);
        mb_.define_func(fn, {ValType::i32}, std::move(cb).take());
        return fn;
    }

    /// unique_ptr 的一格删除函数 `(i32 cell_addr) -> ()`（供容器元素使用）。
    auto destroy_uptr_fn_of(TypeId t) -> std::uint32_t {
        if (const auto it = destroy_uptr_fn_.find(t); it != destroy_uptr_fn_.end()) {
            return it->second;
        }
        if (unique_ptr_elem(t) == kInvalidType) return kNoImport;
        const auto fn = mb_.declare_func(cupel::wasm::FuncType{{ValType::i32}, {}});
        destroy_uptr_fn_[t] = fn;
        CodeBuilder cb{};
        auto* saved_cb = cb_;
        auto saved_ctrl = std::move(ctrl_);
        ctrl_.clear();
        cb_ = &cb;
        emit_delete_cell(t, [&] { cb.local_get(0); });
        cb.end();
        cb_ = saved_cb;
        ctrl_ = std::move(saved_ctrl);
        mb_.define_func(fn, {}, std::move(cb).take());
        return fn;
    }

    /// 任一类型 → 它的 `(i32 addr) -> ()` 析构函数索引；没有析构返回 kNoImport。
    auto destroy_at_fn(TypeId t) -> std::uint32_t {
        const auto p = ast_.type(t).prim;
        if (p == Prim::user) {
            const auto idx = type_idx(t);
            if (idx == sema::kNoType || !needs_destroy(t)) return kNoImport;
            return destroy_fn_of(idx);
        }
        if (p == Prim::vector_) return destroy_vec_fn_of(t);
        if (p == Prim::unique_ptr_) return destroy_uptr_fn_of(t);
        return kNoImport;
    }

    /// 销毁一个作用域槽（带生命周期标志，天然幂等）。
    // —— std::vector<T>（§8 标准库映射、§15.4 施工差异）——
    // 帧内只有 {ptr,len,cap} 三格；元素本体在宿主堆上连续存放（alloc 得来），
    // 逐元素的拷贝构造与析构由这里**生成的代码**完成——宿主不认识用户类型。

    /// 元素类型的"拷贝构造"：`operator=(out this, that)`（唯一形参是同类对象）。
    /// 用户自定义**拷贝构造**：`operator=(out this, that)`——唯一实参必须就是本类型。
    ///
    /// 反例（2026-11-27 实测踩到）：`operator=(out this, x: i64)` 是**转换构造**，
    /// 它的唯一实参是 i64。把它当拷贝构造会在 `emit_copy_value` 里生成
    /// `call(目的地址 i32, 源地址 i32)` 去调一个收 i64 的函数，产物过不了类型栈校验
    /// （E_WASM_0304 “call 实参类型不符”）。
    [[nodiscard]] auto copy_ctor_of(const sema::TypeInfo& ti, TypeId self_type) const -> NodeId {
        for (auto c : ti.ctors) {
            const auto ps = ctor_params(c);
            if (ps.size() != 1) continue;
            const auto pt = ast_.type(ast_.node(ps[0]).b);
            const auto st = ast_.type(self_type);
            if (pt.prim != Prim::user || st.prim != Prim::user || pt.pointee != st.pointee) {
                continue;
            }
            return c;
        }
        return kNoNode;
    }

    /// 用户赋值运算符：`operator=(inout this, that)`（§22.2）。没有就逐成员拷贝。
    /// 找用户写的**赋值**运算符 `operator=(inout this, that)`。
    ///
    /// 关键：必须校验唯一实参的类型就是 `self_type` 本身——`operator=(out this, x: i64)`
    /// 是**转换构造**，不是赋值；把它当赋值会生成 `call(目的地址 i32, 源地址 i32)` 去调
    /// 一个收 i64 的函数，产物直接过不了类型栈校验
    /// （2026-11-27 实测：`h.a = G(3)` 报 E_WASM_0304 “call 实参类型不符”）。
    [[nodiscard]] auto assign_op_of(const sema::TypeInfo& ti, TypeId self_type) const -> NodeId {
        for (auto m : ti.methods) {
            if (ast_.name_text(ast_.node(m).a) != "operator=") continue;
            const auto ps = ctor_params(m);
            if (ps.size() != 1) continue;
            // 比较"被指类型声明"而不是 TypeId：同一类型在不同书写位置会有不同的
            // TypeId 节点，但它们 resolved 后的 pointee（type_decl 的 NodeId）相同。
            const auto pt = ast_.type(ast_.node(ps[0]).b);
            const auto st = ast_.type(self_type);
            if (pt.prim != Prim::user || st.prim != Prim::user || pt.pointee != st.pointee) {
                continue;
            }
            return m;
        }
        return kNoNode;
    }

    [[nodiscard]] auto vector_elem(TypeId vec_type) const -> TypeId {
        const auto args = ast_.type_args_at(ast_.type(vec_type).args);
        return args.empty() ? kInvalidType : args[0];
    }

    /// 装箱后的 optional 载荷格偏移（与 abi 的 `optional_new` 一致）：
    /// 箱子 16 字节 = [flag:u32 @0][pad 4][payload:i64 @8]；句柄 0 = 空。
    static constexpr std::uint32_t kOptionalPayloadOffset = 8;

    /// optional<T> 的载荷集合：能按「元素真实宽度 + 位型」放进 8 字节载荷格的标量/句柄。
    /// 整数 i8..u64、bool、char8/16、f32/f64、std::string 句柄、指针（4 字节承载）。
    /// @managed 的 T 不在集合里——它不装箱（句柄本身即值，0 = 空）。
    [[nodiscard]] static auto is_optional_payload(Prim p) noexcept -> bool {
        switch (p) {
            case Prim::int8:
            case Prim::int16:
            case Prim::int32:
            case Prim::int64:
            case Prim::uint8:
            case Prim::uint16:
            case Prim::uint32:
            case Prim::uint64:
            case Prim::float32:
            case Prim::float64:
            case Prim::bool_:
            case Prim::char8:
            case Prim::char16:
            case Prim::string_:
            case Prim::pointer: return true;
            default: return false;
        }
    }

    /// 把值按元素的**真实宽度/位型**编码成 `optional_new` 的 i64 槽（结果留在栈上）。
    /// 单一实现，按 `sema::to_valtype(elem)` 分宽度：
    ///   8 字节整数 → i64 自身；f64 → IEEE 位型；f32 → 32 位位型零扩展；
    ///   其余 4 字节承载（i8..u32 / bool / char / string 句柄 / 指针）→ 零扩展。
    /// 旧实现只有 string/i64/f64 三条硬编码通路，其余一律 `lower_expr(v, i64)`：
    /// f32/f64 被**数值截断**（1.5 → 1），i8..i32/bool 在声明处根本不装箱
    /// （裸值被当箱句柄解引用：value() 读到内存垃圾，u32 大值直接线性内存越界）。
    void emit_optional_box(NodeId v, TypeId elem) {
        const auto vt = sema::to_valtype(ast_.type(elem));
        if (vt == ValType::f64) {
            const auto got = lower_expr(v, ValType::f64);
            coerce(*cb_, got, ValType::f64);
            cb_->op(WOp::i64_reinterpret_f64);
            return;
        }
        if (vt == ValType::f32) {
            // f32 载荷按位存放：数值 coerce 到 i64 会把 1.5 截成 1（旧缺陷）。
            const auto got = lower_expr(v, ValType::f32);
            coerce(*cb_, got, ValType::f32);
            cb_->op(WOp::i32_reinterpret_f32);
            cb_->op(WOp::i64_extend_i32_u);
            return;
        }
        if (vt == ValType::i64) {
            const auto got = lower_expr(v, ValType::i64);
            coerce(*cb_, got, ValType::i64);
            return;
        }
        const auto got = lower_expr(v, ValType::i32);
        coerce(*cb_, got, ValType::i32);
        cb_->op(WOp::i64_extend_i32_u);
    }

    /// 装箱：`optional_new` 收 i64 载荷、返回箱句柄（结果留在栈上）。
    void emit_optional_store(NodeId v, TypeId elem) {
        emit_optional_box(v, elem);
        cb_->call(rt_index(abi::Rt::optional_new));
    }

    /// 「值 → 目标类型」的唯一转换通道：调用点实参与 optional 槽写入都走这里。
    ///
    /// `f(7)` 传给 `o: std::optional<i64>`、`h.o = 5` 写 optional 成员时，
    /// 右侧都是裸 `T`，必须在这里装箱：旧实现只做 `lower_expr(v, i32)`，
    /// 把 7 当箱句柄传/存进去，被调用方 `has_value()` 读到 0（空箱）。
    /// 这与局部声明 / `return` 两条既有装箱通路同源，走同一个
    /// `emit_optional_store`（按 T 的真实宽度/位型写 +8 载荷格），
    /// 不是给某个标量类型打的补丁。
    ///
    /// 三类值**不装箱**：
    ///   * 值本身已是 `optional<T>`（空箱/现成箱）：句柄直接传，0 = 空；
    ///   * T 不在 ABI 载荷集合里（`is_optional_payload`）：sema 已拒绝；
    ///   * `inout` / `out` 形参：借用的是存储地址，不是值。
    void lower_value_as(NodeId arg, TypeId target_type, ValType want,
                        Pass pass = Pass::in) {
        if (arg != kNoNode && pass != Pass::inout && pass != Pass::out &&
            target_type != kInvalidType && ast_.node(arg).type != kInvalidType) {
            const auto tt = ast_.type(target_type);
            if (tt.prim == Prim::optional_) {
                const auto oa = ast_.type_args_at(tt.args);
                const auto ap = ast_.type(ast_.node(arg).type).prim;
                if (oa.size() == 1 && is_optional_payload(ast_.type(oa[0]).prim) &&
                    is_optional_payload(ap)) {
                    emit_optional_store(arg, oa[0]);
                    return;
                }
            }
        }
        const auto got = lower_expr(arg, want);
        coerce(*cb_, got, want);
    }

    /// 从装箱的 optional 读载荷：句柄在局部 h，按元素真实宽度/位型读 +8 格。
    /// 返回的 ValType 就是元素类型（f32 → f32、f64 → f64、64 位整数 → i64、
    /// 其余 4 字节承载 → i32）。与 `vector_elem_size` 的「非 64 位一律 4 字节承载」
    /// 规则一致，所以 optional<T>.value() 与 v[i] 对同一元素给出同一个值。
    auto emit_optional_load(std::uint32_t h, TypeId elem) -> ValType {
        cb_->local_get(h);
        const auto vt = sema::to_valtype(ast_.type(elem));
        if (vt == ValType::i64) {
            cb_->load(WOp::i64_load, 3, kOptionalPayloadOffset);
            return vt;
        }
        if (vt == ValType::f64) {
            cb_->load(WOp::f64_load, 3, kOptionalPayloadOffset);
            return vt;
        }
        if (vt == ValType::f32) {
            cb_->load(WOp::f32_load, 2, kOptionalPayloadOffset);
            return vt;
        }
        cb_->load(WOp::i32_load, 2, kOptionalPayloadOffset);
        return ValType::i32;
    }

    /// fill / insert / assign 的值通道：运行时签名是 `(…, i64 value, i32 esize)`，
    /// 按位把 value 的低 esize 字节写进每个元素槽。
    ///
    /// optional<T> 元素的元素槽是 4 字节**箱句柄**（0 = 空箱），所以这里必须先
    /// 把值实参变成句柄再零扩展到 i64：
    ///   * 裸 T / `()` / 现成 optional<T> 全部走 `lower_value_as` 这条既有通路
    ///     （裸 T 在 emit_optional_store 里 optional_new 装箱，`()` 给 0，
    ///     现成 optional 的句柄原样传）——与 push_back / `v[i] = 值` 同源；
    ///   * 不装箱就会把 7 当句柄写进元素槽（旧实现因此被 sema 整体拒绝）。
    /// 标量元素保持原样：f64 用位型，其余按 i64 数值。
    void lower_vector_bulk_value(NodeId val_expr, TypeId elem) {
        if (ast_.type(elem).prim == Prim::optional_) {
            lower_value_as(val_expr, elem, ValType::i32);
            cb_->op(WOp::i64_extend_i32_u);
            return;
        }
        if (ast_.type(elem).prim == Prim::float64) {
            const auto v = lower_expr(val_expr, ValType::f64);
            coerce(*cb_, v, ValType::f64);
            cb_->op(WOp::i64_reinterpret_f64);
            return;
        }
        const auto v = lower_expr(val_expr, ValType::i64);
        coerce(*cb_, v, ValType::i64);
    }

    /// set 的元素值：i64 直接；f64 用**位型**（i64.reinterpret_f64）。
    /// 旧实现走数值 coerce，`1.5`/`1.6` 都被截成 `1`——两个元素静默塌成一个
    /// （2026-11-26 实测 `set<f64>` 插 1.5/1.6/2.5 后 size=2，是静默错误）。
    void lower_set_elem(NodeId e) {
        const auto t = ast_.node(e).type;
        if (t != kInvalidType && ast_.type(t).prim == Prim::float64) {
            const auto got = lower_expr(e, ValType::f64);
            coerce(*cb_, got, ValType::f64);
            cb_->op(WOp::i64_reinterpret_f64);
            return;
        }
        const auto got = lower_expr(e, ValType::i64);
        coerce(*cb_, got, ValType::i64);
    }

    void lower_map_key(TypeId map_type, NodeId key) {
        const auto ma = ast_.type_args_at(ast_.type(map_type).args);
        const auto kp = ma.empty() ? Prim::string_ : ast_.type(ma[0]).prim;
        if (kp == Prim::int64 || kp == Prim::int32 || kp == Prim::int16 ||
            kp == Prim::int8 || kp == Prim::uint64 || kp == Prim::uint32 ||
            kp == Prim::uint16 || kp == Prim::uint8) {
            const auto got = lower_expr(key, ValType::i64);
            coerce(*cb_, got, ValType::i64);
            cb_->call(rt_index(abi::Rt::str_from_i64));
        } else if (kp == Prim::bool_) {
            // bool 键：先转 i64（0/1）再用整数键的文本形式。旧实现按 i32 句柄走，
            // true/false 会被当成同一个"句柄 1/0"，两个键静默塌成一个。
            const auto got = lower_expr(key, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->op(WOp::i64_extend_i32_u);
            cb_->call(rt_index(abi::Rt::str_from_i64));
        } else if (kp == Prim::float64) {
            // f64 键：按**格式化文本**做键（2026-11-26）。旧实现把 f64 当 i32 句柄走，
            // 实际是"把 f64 位型强转成 i32 句柄"，1.5 与 2.5 的低 32 位都是 0 →
            // 两个键静默塌成一个（实测 m[1.5] 读到 2.5 的值）。
            const auto got = lower_expr(key, ValType::f64);
            coerce(*cb_, got, ValType::f64);
            cb_->call(rt_index(abi::Rt::str_from_f64));
        } else {
            const auto got = lower_expr(key, ValType::i32);
            coerce(*cb_, got, ValType::i32);
        }
    }

    /// 类型尺寸/对齐（lower 侧只需 pair/vector/托管句柄/标量这几类；用户类型查 TypeInfo）。
    [[nodiscard]] auto type_size(TypeId t) const -> std::uint32_t {
        const auto p = ast_.type(t).prim;
        if (p == Prim::pair_) {
            const auto args = ast_.type_args_at(ast_.type(t).args);
            if (args.size() != 2) return 4;
            const auto a1 = type_align(args[1]);
            const auto off1 = (type_size(args[0]) + a1 - 1) / a1 * a1;
            const auto al = std::max(type_align(args[0]), a1);
            return (off1 + type_size(args[1]) + al - 1) / al * al;
        }
        if (p == Prim::vector_) return kVectorBytes;
        if (p == Prim::span_) return kVectorBytes;
        if (const auto* ti = type_info(t); ti != nullptr) return ti->is_managed ? 4u : ti->size;
        switch (p) {
            case Prim::int64: case Prim::uint64: case Prim::float64: case Prim::atomic_:
                return 8;
            default: return 4;
        }
    }
    [[nodiscard]] auto type_align(TypeId t) const -> std::uint32_t {
        const auto p = ast_.type(t).prim;
        if (p == Prim::pair_) {
            const auto args = ast_.type_args_at(ast_.type(t).args);
            if (args.size() != 2) return 4;
            return std::max(type_align(args[0]), type_align(args[1]));
        }
        if (p == Prim::vector_) return 4;
        if (p == Prim::span_) return 4;
        if (const auto* ti = type_info(t); ti != nullptr) return ti->is_managed ? 4u : ti->align;
        switch (p) {
            case Prim::int64: case Prim::uint64: case Prim::float64: case Prim::atomic_:
                return 8;
            default: return 4;
        }
    }
    /// pair 第二个字段的偏移（first 恒在 0）。
    [[nodiscard]] auto pair_second_offset(TypeId t) const -> std::uint32_t {
        const auto args = ast_.type_args_at(ast_.type(t).args);
        if (args.size() != 2) return 4;
        const auto a1 = type_align(args[1]);
        return (type_size(args[0]) + a1 - 1) / a1 * a1;
    }

    /// vector 元素的字节尺寸：用户类型取 sizeof，其余（unique_ptr / 标量）按
    /// wasm 承载宽度 —— 64 位标量 8 字节，其余 4 字节（bool 也按 4 存，元素块内部
    /// 自对齐，与成员布局的 1 字节 bool 互不相干）。
    [[nodiscard]] auto vector_elem_size(TypeId elem) const -> std::uint32_t {
        if (const auto* eti = type_info(elem); eti != nullptr) {
            // @managed 元素存的是 4 字节句柄，不是对象本体（与字段/局部同宽）。
            return eti->is_managed ? 4u : eti->size;
        }
        if (ast_.type(elem).prim == Prim::pair_) return type_size(elem);
        switch (ast_.type(elem).prim) {
            case Prim::int64: case Prim::uint64: case Prim::float64: return 8;
            // 嵌套容器的元素是**内层容器的 12 字节头**（ptr/len/cap），
            // 不是 4 字节句柄——按 4 存会把 len/cap 写进下一个元素的 ptr 里。
            case Prim::vector_: return kVectorBytes;
            default: return 4;
        }
    }

    [[nodiscard]] auto layout_id(TypeId t) const -> std::uint32_t {
        const auto* ti = type_info(t);
        if (ti == nullptr || sema_.types.empty()) return 0;
        return static_cast<std::uint32_t>(ti - sema_.types.data()) + 1u;
    }

    /// 容器深拷贝的参数形状（§22.11）：外层元素大小 / 嵌套层数 / 最内层标量大小。
    struct VecCloneShape {
        std::uint32_t elem_size{};
        std::uint32_t nesting{};
        std::uint32_t scalar_size{};
        bool ok{};
    };
    [[nodiscard]] auto vec_clone_shape(TypeId vec_type) const -> VecCloneShape {
        VecCloneShape s{};
        if (ast_.type(vec_type).prim != Prim::vector_) return s;
        auto cur = vector_elem(vec_type);
        if (cur == kInvalidType) return s;
        s.elem_size = vector_elem_size(cur);
        s.nesting = 1;
        while (ast_.type(cur).prim == Prim::vector_) {
            s.nesting += 1;
            if (s.nesting > 8) return s;
            cur = vector_elem(cur);
            if (cur == kInvalidType) return s;
        }
        s.scalar_size = vector_elem_size(cur);
        // 最内层若是带 vector 成员的用户值类型，按位拷贝会共享内层缓冲——暂不支持。
        if (const auto* ti = type_info(cur); ti != nullptr && !ti->is_managed) {
            for (const auto& m : ti->members) {
                if (ast_.type(m.type).prim == Prim::vector_) return s;
            }
        }
        s.ok = true;
        return s;
    }
    /// 用户类型元素的 vector 深拷贝：逐元素调用拷贝构造（§22.11）。
    /// 调用方已压 [dst_hdr, src_hdr]；返回 false 表示该类型不需要/不能用此路径。
    auto emit_vector_clone_user(TypeId vec_type, NodeId at) -> bool {
        const auto elem = vector_elem(vec_type);
        const auto* eti = type_info(elem);
        if (eti == nullptr || eti->is_managed) return false;
        const auto cc = copy_ctor_of(*eti, elem);
        if (cc == kNoNode) return false;
        const auto f = func_index_.find(cc);
        if (f == func_index_.end()) return false;
        if (clone_slots_.size() < 6) {
            error(ErrCode::low_unsupported, at,
                  "内部错误：容器深拷贝需要 6 个临时局部，预扫描没算够");
            return false;
        }
        const auto esize = static_cast<std::int32_t>(vector_elem_size(elem));
        const auto dst = clone_slots_[0];
        const auto src = clone_slots_[1];
        const auto idx = clone_slots_[2];
        const auto len = clone_slots_[3];
        const auto dptr = clone_slots_[4];
        const auto sptr = clone_slots_[5];
        cb_->local_set(src);  // 栈顶是 src，其下是 dst
        cb_->local_set(dst);
        cb_->local_get(src);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->local_set(len);
        cb_->local_get(src);
        cb_->load(WOp::i32_load, 2, kVecPtrOff);
        cb_->local_set(sptr);
        cb_->local_get(len);
        cb_->op(WOp::i32_eqz);
        cb_->if_(ValType::empty);
        push_ctrl();
        for (const auto off : {kVecPtrOff, kVecLenOff, kVecCapOff}) {
            cb_->local_get(dst);
            cb_->i32_const(0);
            cb_->load(WOp::i32_store, 2, off);
        }
        cb_->else_();
        cb_->local_get(dst);
        cb_->local_get(len);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->call(rt_index(abi::Rt::alloc));
        cb_->load(WOp::i32_store, 2, kVecPtrOff);
        cb_->local_get(dst);
        cb_->local_get(len);
        cb_->load(WOp::i32_store, 2, kVecLenOff);
        cb_->local_get(dst);
        cb_->local_get(len);
        cb_->load(WOp::i32_store, 2, kVecCapOff);
        cb_->local_get(dst);
        cb_->load(WOp::i32_load, 2, kVecPtrOff);
        cb_->local_set(dptr);
        cb_->i32_const(0);
        cb_->local_set(idx);
        const int exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const int loop_level = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        cb_->local_get(idx);
        cb_->local_get(len);
        cb_->op(WOp::i32_ge_u);
        cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit_level));
        // copy_ctor(dptr + i*esize, sptr + i*esize)
        cb_->local_get(dptr);
        cb_->local_get(idx);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->op(WOp::i32_add);
        cb_->local_get(sptr);
        cb_->local_get(idx);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->op(WOp::i32_add);
        cb_->call(f->second);
        cb_->local_get(idx);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->local_set(idx);
        cb_->br(static_cast<std::uint32_t>(level() - 1 - loop_level));
        cb_->end();
        pop_ctrl();
        cb_->end();
        pop_ctrl();
        cb_->end();
        pop_ctrl();
        return true;
    }

    /// 调用 vector_clone：调用方已压入 dst/src 两个地址。
    auto emit_vector_clone_call(TypeId vec_type, NodeId at) -> bool {
        if (emit_vector_clone_user(vec_type, at)) return true;
        const auto s = vec_clone_shape(vec_type);
        if (!s.ok) {
            error(ErrCode::low_unsupported, at,
                  "容器深拷贝暂不支持该元素类型（元素内含 vector 的值类型）");
            return false;
        }
        cb_->i32_const(static_cast<std::int32_t>(s.elem_size));
        cb_->i32_const(static_cast<std::int32_t>(s.nesting));
        cb_->i32_const(static_cast<std::int32_t>(s.scalar_size));
        cb_->call(rt_index(abi::Rt::vector_clone));
        return true;
    }

    /// 深拷贝一个值（§2.1 copy 参数 / §22.11 值语义）：
    /// - 容器成员递归克隆（vector 新缓冲、map/set 新表）；
    /// - @managed / 字符串 / 宿主句柄按引用语义浅拷贝（只拷句柄）；
    /// - 含 unique_ptr / 锁守卫的值类型不可拷贝（move-only，§22.2）。
    /// dst/src 用回调压地址，递归时由调用方在回调里加成员偏移。
    using PushAddr = std::function<void()>;
    [[nodiscard]] auto push_addr_off(const PushAddr& base, std::uint32_t off) -> PushAddr {
        if (off == 0) return base;
        return [this, base, off] {
            base();
            cb_->i32_const(static_cast<std::int32_t>(off));
            cb_->op(WOp::i32_add);
        };
    }
    void emit_copy_leaf(const PushAddr& dst, const PushAddr& src, std::uint32_t size, Prim p) {
        dst();
        src();
        cb_->load(load_op(size, p), log2_align(size), 0);
        cb_->load(store_op(size, p), log2_align(size), 0);
    }
    auto emit_copy_value(const PushAddr& dst, const PushAddr& src, TypeId t, NodeId at) -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::vector_) {
            dst();
            src();
            return emit_vector_clone_call(t, at);
        }
        if (p == Prim::map_ || p == Prim::set_) {
            dst();
            src();
            cb_->load(WOp::i32_load, 2, 0);
            cb_->call(rt_index(p == Prim::map_ ? abi::Rt::map_clone : abi::Rt::set_clone));
            cb_->load(WOp::i32_store, 2, 0);
            return true;
        }
        if (p == Prim::unique_ptr_ || p == Prim::lock_) {
            error(ErrCode::low_unsupported, at,
                  "含 unique_ptr / 锁守卫的值类型不可拷贝（move-only，§22.2）");
            return false;
        }
        // 非拥有视图：整块复制 12 字节头即可（不复制元素、不接管所有权）。
        if (p == Prim::span_) {
            dst();
            src();
            cb_->i32_const(static_cast<std::int32_t>(kVectorBytes));
            cb_->call(rt_index(abi::Rt::mem_copy));
            return true;
        }
        if (p == Prim::pair_) {
            const auto args = ast_.type_args_at(ast_.type(t).args);
            if (args.size() != 2) return false;
            const auto off1 = pair_second_offset(t);
            bool ok = emit_copy_value(push_addr_off(dst, 0), push_addr_off(src, 0), args[0], at);
            ok = emit_copy_value(push_addr_off(dst, off1), push_addr_off(src, off1), args[1], at) &&
                 ok;
            return ok;
        }
        if (const auto* ti = type_info(t); ti != nullptr && !ti->is_managed) {
            // 用户自定义拷贝构造优先（§22.2）：有 operator=(out this, that) 就调它，
            // 没有才走编译期生成的逐成员深拷贝。
            if (const auto cc = copy_ctor_of(*ti, t); cc != kNoNode) {
                if (auto f = func_index_.find(cc); f != func_index_.end()) {
                    dst();
                    src();
                    cb_->call(f->second);
                    return true;
                }
            }
            bool ok = true;
            for (const auto& m : ti->members) {
                const auto mp = ast_.type(m.type).prim;
                const bool aggregate =
                    mp == Prim::vector_ || mp == Prim::map_ || mp == Prim::set_ ||
                    mp == Prim::pair_ || mp == Prim::span_ ||
                    mp == Prim::unique_ptr_ || mp == Prim::lock_ ||
                    (mp == Prim::user && !is_managed(m.type));
                if (aggregate) {
                    if (!emit_copy_value(push_addr_off(dst, m.offset),
                                         push_addr_off(src, m.offset), m.type, at)) {
                        ok = false;
                    }
                } else {
                    emit_copy_leaf(push_addr_off(dst, m.offset), push_addr_off(src, m.offset),
                                   m.size, mp);
                }
            }
            return ok;
        }
        emit_copy_leaf(dst, src, type_size(t), p);
        return true;
    }
    [[nodiscard]] auto is_addr_elem(TypeId elem) const -> bool {
        const auto p = ast_.type(elem).prim;
        if (p == Prim::vector_) return true;
        if (p == Prim::pair_) return true;
        if (p != Prim::user) return false;
        // @managed 元素是 4 字节句柄（值语义），不是对象地址。
        const auto* ti = type_info(elem);
        return ti == nullptr || !ti->is_managed;
    }

    // —— std::unique_ptr<T>（§22 FEAT-VAL-005「无 GC 的多态」）——
    // 帧内只有一格 i32：对象地址，0 = 空。析构 = 非空则**虚析构**再置空，
    // 所以"通过基类指针销毁派生对象"是正确的 —— RAII 在动态多态里成立的前提。

    [[nodiscard]] auto unique_ptr_elem(TypeId t) const -> TypeId {
        const auto args = ast_.type_args_at(ast_.type(t).args);
        return args.empty() ? kInvalidType : args[0];
    }

    /// 虚析构槽：有方法表的类型统一把"析构"放在最后一位（接口本身是 virtuals.size()，
    /// 具体类型是 vtable.size()-1 —— 建表时末尾补的就是析构）。
    /// 返回 nullopt = 该类型没有方法表，直接调用它的析构函数即可。
    [[nodiscard]] auto virtual_dtor_slot(TypeId t) const -> std::optional<std::uint32_t> {
        const auto ti_idx = type_idx(t);
        if (ti_idx == sema::kNoType) return std::nullopt;
        const auto& ti = sema_.types[ti_idx];
        if (ti.is_interface) return static_cast<std::uint32_t>(ti.virtuals.size());
        if (!ti.vtable.empty() && vtable_addr_.contains(ti_idx)) {
            return static_cast<std::uint32_t>(ti.vtable.size() - 1);
        }
        return std::nullopt;
    }

    /// `(i32) -> ()` 的类型索引（析构签名），同一个模块只登记一次。
    auto dtor_signature_index() -> std::uint32_t {
        if (dtor_sig_ == 0) {
            dtor_sig_ = mb_.add_type(cupel::wasm::FuncType{{ValType::i32}, {}});
        }
        return dtor_sig_;
    }

    /// 销毁一格 `std::unique_ptr<T>`：`if (cell != 0) { dtor(cell); cell = 0; }`
    /// push_cell 每次调用都要把「指针格的地址」压栈（它可以被多次求值，无副作用）。
    void emit_delete_cell(TypeId t, const std::function<void()>& push_cell) {
        const auto inner = unique_ptr_elem(t);
        if (inner == kInvalidType) return;
        const auto slot = virtual_dtor_slot(inner);
        std::uint32_t direct_fn = 0;
        if (!slot.has_value()) {
            const auto* iti = type_info(inner);
            if (iti == nullptr || iti->dtor == kNoNode) return;  // 无事可做
            auto f = func_index_.find(iti->dtor);
            if (f == func_index_.end()) return;
            direct_fn = f->second;
        }
        push_cell();
        cb_->load(WOp::i32_load, 2, 0);
        cb_->if_(ValType::empty);
        push_ctrl();
        if (slot.has_value()) {
            push_cell();
            cb_->load(WOp::i32_load, 2, 0);  // this = 对象地址
            push_cell();
            cb_->load(WOp::i32_load, 2, 0);  // 对象地址
            cb_->load(WOp::i32_load, 2, 0);  // vptr
            cb_->load(WOp::i32_load, 2, *slot * 4);
            cb_->call_indirect(dtor_signature_index());
        } else {
            push_cell();
            cb_->load(WOp::i32_load, 2, 0);
            cb_->call(direct_fn);
        }
        cb_->end();
        pop_ctrl();
        push_cell();
        cb_->i32_const(0);
        cb_->load(WOp::i32_store, 2, 0);
    }

    /// 析构容器：len 个元素逆序调用用户析构，然后把 len 清零（幂等）。
    void emit_vector_destroy(TypeId vec_type, std::uint32_t vec_slot,
                             std::uint32_t iter_slot) {
        const auto elem = vector_elem(vec_type);
        const bool elem_is_ptr = ast_.type(elem).prim == Prim::unique_ptr_;
        const auto* eti = type_info(elem);
        if (eti != nullptr && eti->is_managed) return;  // 托管元素由 GC 回收，容器不持有析构
        const auto esize = static_cast<std::int32_t>(vector_elem_size(elem));
        std::uint32_t elem_dtor = 0;
        if (!elem_is_ptr) {
            if (eti == nullptr || eti->dtor == kNoNode) return;
            auto fit = func_index_.find(eti->dtor);
            if (fit == func_index_.end()) return;
            elem_dtor = fit->second;
        } else if (unique_ptr_elem(elem) == kInvalidType) {
            return;
        }
        if (iter_slot == kNoSlot) return;

        // 第 i 个元素的地址（栈上）。可以被多次求值：纯地址算术。
        const auto push_elem_addr = [&] {
            cb_->local_get(vec_slot);
            cb_->load(WOp::i32_load, 2, kVecPtrOff);
            cb_->local_get(iter_slot);
            cb_->i32_const(esize);
            cb_->op(WOp::i32_mul);
            cb_->op(WOp::i32_add);
        };

        cb_->local_get(vec_slot);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->if_(ValType::empty);
        push_ctrl();
        cb_->i32_const(0);
        cb_->local_set(iter_slot);
        const int exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const int loop_level = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        cb_->local_get(iter_slot);
        cb_->local_get(vec_slot);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->op(WOp::i32_ge_s);
        cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit_level));
        // dtor(ptr + i * esize)：用户类型直接调，unique_ptr 走虚析构
        if (elem_is_ptr) {
            emit_delete_cell(elem, push_elem_addr);
        } else {
            push_elem_addr();
            cb_->call(elem_dtor);
        }
        cb_->local_get(iter_slot);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->local_set(iter_slot);
        cb_->br(static_cast<std::uint32_t>(level() - 1 - loop_level));
        cb_->end();  // loop
        pop_ctrl();
        cb_->end();  // block
        pop_ctrl();
        // len = 0：再析构一次也不会重复跑（live 标志之外的第二道保险）
        cb_->local_get(vec_slot);
        cb_->i32_const(0);
        cb_->load(WOp::i32_store, 2, kVecLenOff);
        cb_->end();  // if
        pop_ctrl();
    }

    /// `std::vector<T>{ e1, e2, … }`：一次 alloc 定容（不扩容），元素按序写入。
    /// addr_slot 是"存放 12 字节头地址"的局部——声明初始化时是对象槽，表达式位置是
    /// 一个 scratch 地址槽。元素可以是标量、string 句柄、@managed 句柄或
    /// optional<T> 的 4 字节箱句柄（裸 T 会在这里装箱；见 lower_value_as）。
    /// 聚合元素（用户类型 / 嵌套容器）需要逐个处置所有权（拷贝构造 / 头移交），
    /// 那套逻辑还没做，宁可报错也不写出一半。
    void emit_vector_init_at(std::uint32_t addr_slot, NodeId init) {
        auto elems = ast_.children(init);
        const auto elem = vector_elem(ast_.node(init).type);
        const auto esize = vector_elem_size(elem);
        const auto eprim = ast_.type(elem).prim;
        const auto n = static_cast<std::uint32_t>(elems.size());
        if (is_addr_elem(elem)) {
            error(ErrCode::low_unsupported, init,
                  "容器字面量暂不支持聚合元素（用户类型 / 嵌套容器）："
                  "请先声明空容器，再逐个 push_back");
            return;
        }
        // header.ptr = alloc(n * esize)
        cb_->local_get(addr_slot);
        cb_->i32_const(static_cast<std::int32_t>(n * esize));
        cb_->call(rt_index(abi::Rt::alloc));
        cb_->load(WOp::i32_store, 2, kVecPtrOff);
        // header.len = header.cap = n
        cb_->local_get(addr_slot);
        cb_->i32_const(static_cast<std::int32_t>(n));
        cb_->load(WOp::i32_store, 2, kVecLenOff);
        cb_->local_get(addr_slot);
        cb_->i32_const(static_cast<std::int32_t>(n));
        cb_->load(WOp::i32_store, 2, kVecCapOff);
        for (std::uint32_t i = 0; i < n; ++i) {
            // 元素地址 = ptr + i * esize（先压地址再求元素值：store 吃 [addr, value]）
            cb_->local_get(addr_slot);
            cb_->load(WOp::i32_load, 2, kVecPtrOff);
            cb_->i32_const(static_cast<std::int32_t>(i * esize));
            cb_->op(WOp::i32_add);
            const auto want = sema::to_valtype(ast_.type(elem));
            // 走与调用点/赋值同一条 `lower_value_as`：optional 元素在这里把
            // 裸 T 装箱成 4 字节箱句柄（`{7, (), 9}` 的 7 不能当句柄存），
            // 已经是 optional 的元素（含 `()` 空箱）原样传句柄。
            lower_value_as(elems[i], elem, want);
            cb_->load(store_op(esize, eprim), log2_align(esize), 0);
        }
    }

    /// push_back：容量不足时翻倍扩容（alloc + mem_copy 旧元素），再把新元素拷贝构造进去。
    void emit_vector_push(NodeId call, NodeId callee, NodeId elem_expr, TypeId vec_type,
                          std::uint32_t iter_slot) {
        const auto elem = vector_elem(vec_type);
        const auto* eti = type_info(elem);
        const auto esize = static_cast<std::int32_t>(vector_elem_size(elem));
        const auto elem_prim = ast_.type(elem).prim;
        // 嵌套容器元素：12 字节头（ptr/len/cap）。它既不是"可直接 store 的标量"，
        // 也不是"有拷贝构造的用户类型"——按整块搬 + 源置空（move）来处理。
        const bool elem_is_vector = (elem_prim == Prim::vector_);
        const bool elem_is_pair = (elem_prim == Prim::pair_);
        // @managed 元素是 4 字节句柄：与标量同样"就地求值 + 直接用 store"，
        // 不走用户类型的拷贝构造/析构路径。
        const bool elem_is_managed = (eti != nullptr && eti->is_managed);
        const bool elem_is_scalar = !elem_is_vector && !elem_is_pair &&
                                    elem_prim != Prim::unique_ptr_ &&
                                    (eti == nullptr || elem_is_managed) &&
                                    (elem_prim != Prim::user || elem_is_managed);
        // `optional<T>` 元素也落在这里：元素槽是 4 字节**箱句柄**（eti == nullptr），
        // 裸 T 由下面的 lower_value_as 在写入前装箱，现成句柄/`()` 原样存。
        const auto elem_vt = sema::to_valtype(ast_.type(elem));
        // 实参是否是临时值（字面量/构造调用/make_unique）：只有临时值可以安全移动。
        const bool is_temporary = elem_expr != kNoNode && [&] {
            switch (ast_.node(elem_expr).kind) {
                case NodeKind::vector_init:
                case NodeKind::brace_init:
                case NodeKind::make_unique:
                case NodeKind::call:
                case NodeKind::default_init: return true;
                default: return false;
            }
        }();

        const auto va = scratch_local(ValType::i32);
        const auto ea = scratch_local(ValType::i32);
        const auto ns = scratch_local(ValType::i32);
        const auto np = scratch_local(ValType::i32);
        if (va == kNoSlot || ea == kNoSlot || ns == kNoSlot || np == kNoSlot) {
            error(ErrCode::low_unsupported, call,
                  "内部错误：push_back 需要 4 个临时局部，预扫描没算够");
            return;
        }

        // 接收者地址（`xs.push_back(...)` 的 xs）
        const auto& cal = ast_.node(callee);
        if (cal.kind == NodeKind::member) {
            const auto got = lower_expr(cal.first_child, ValType::i32);
            coerce(*cb_, got, ValType::i32);
        } else {
            cb_->i32_const(0);
        }
        cb_->local_set(va);
        // 实参：用户类型元素 = 对象地址；unique_ptr 元素 = 指针本身。
        // 标量元素**推迟到写入处求值**（64 位标量的值进不了 i32 暂存槽，
        // 而且求值顺序相对扩容无副作用差异）。
        if (!elem_is_scalar) {
            const auto got = lower_expr(elem_expr, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(ea);
        }

        // if (len == cap) { new_cap = cap ? cap*2 : 4; np = alloc(new_cap*esize);
        //                   if (len) mem_copy(np, ptr, len*esize); ptr = np; cap = new_cap; }
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecCapOff);
        cb_->op(WOp::i32_eq);
        cb_->if_(ValType::empty);
        push_ctrl();
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecCapOff);
        cb_->op(WOp::i32_eqz);
        cb_->if_(ValType::i32);
        cb_->i32_const(4);
        cb_->else_();
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecCapOff);
        cb_->i32_const(2);
        cb_->op(WOp::i32_mul);
        cb_->end();
        cb_->local_set(ns);
        cb_->local_get(ns);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->call(rt_index(abi::Rt::alloc));
        cb_->local_set(np);
        // 旧元素整体搬到新块（元素是 POD 位模式；用户类型的"移动"在这里就是 memmove，
        // 因为旧存储随后被丢弃、不会再有任何析构责任）
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->if_(ValType::empty);
        push_ctrl();
        cb_->local_get(np);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecPtrOff);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->call(rt_index(abi::Rt::mem_copy));
        cb_->end();
        pop_ctrl();
        cb_->local_get(va);
        cb_->local_get(np);
        cb_->load(WOp::i32_store, 2, kVecPtrOff);
        cb_->local_get(va);
        cb_->local_get(ns);
        cb_->load(WOp::i32_store, 2, kVecCapOff);
        cb_->end();
        pop_ctrl();

        // 在 ptr + len*esize 处写入新元素
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecPtrOff);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->i32_const(esize);
        cb_->op(WOp::i32_mul);
        cb_->op(WOp::i32_add);
        if (!elem_is_scalar) cb_->local_set(ns);  // ns 在扩容结束后闲置：存元素目的地址
        if (elem_is_scalar) {
            // 标量 / 句柄元素：就地求值（want = 元素类型），按宽度存进元素块。
            // `optional<T>` 元素是 4 字节箱句柄：裸 T 必须在这里装箱（旧实现直接
            // `lower_expr(arg, i32)`，把 7 当句柄写进元素槽，读回全是垃圾箱），
            // 现成 optional 句柄/`()` 原样传——与调用点走同一个 lower_value_as。
            lower_value_as(elem_expr, elem, elem_vt);
            cb_->load(store_op(vector_elem_size(elem), elem_prim),
                      log2_align(vector_elem_size(elem)), 0);
        } else if (elem_prim == Prim::unique_ptr_) {
            // 资源类型只有移动语义（§22.2/§22.11）：push_back 只接受临时对象
            // （make_unique(...)）；具名变量隐式转移会留下悬垂源，编译期拒绝。
            if (!is_temporary) {
                error(ErrCode::low_unsupported, call,
                      "push_back 的资源类型元素只能传临时对象（make_unique(...)）；"
                      "具名 unique_ptr 不能隐式转移所有权");
                return;
            }
            cb_->local_get(ns);
            cb_->local_get(ea);  // ea 存的是指针值，不是对象地址
            cb_->load(WOp::i32_store, 2, 0);
        } else {
            const auto cc = eti != nullptr ? copy_ctor_of(*eti, elem) : kNoNode;
            if (cc != kNoNode) {
                cb_->local_get(ns);
                cb_->local_get(ea);
                if (auto f = func_index_.find(cc); f != func_index_.end()) {
                    cb_->call(f->second);
                } else {
                    cb_->i32_const(esize);
                    cb_->call(rt_index(abi::Rt::mem_copy));
                }
            } else {
                // 没有用户拷贝构造：按元素自身拷贝语义深拷贝（§22.11）——
                // vector 递归克隆、pair 递归、值类型成员递归；不再整块搬头/清源，
                // 源对象保持完整（两个所有者不能共享同一缓冲）。
                if (!emit_copy_value([&] { cb_->local_get(ns); },
                                     [&] { cb_->local_get(ea); }, elem, call)) {
                    return;
                }
            }
        }
        // len += 1
        cb_->local_get(va);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->load(WOp::i32_store, 2, kVecLenOff);
        (void)iter_slot;
    }

    /// vector 元素的 ABI 编码：字节宽度 + 比较语义（与 interp 的 `Vm::ElemKind` 一一对应）。
    /// kind: 0 有符号整数 / 1 无符号整数或布尔 / 2 f64 / 3 f32 / 4 string 句柄。
    struct ElemCode {
        std::uint32_t esize{4};
        std::uint32_t kind{0};
        bool ok{false};
    };

    [[nodiscard]] auto elem_code(TypeId elem) const -> ElemCode {
        ElemCode c{};
        if (elem == kInvalidType) return c;
        c.esize = vector_elem_size(elem);
        switch (ast_.type(elem).prim) {
            case Prim::int8:
            case Prim::int16:
            case Prim::int32:
            case Prim::int64:
                c.kind = 0;
                c.ok = true;
                break;
            case Prim::uint8:
            case Prim::uint16:
            case Prim::uint32:
            case Prim::uint64:
            case Prim::char8:
            case Prim::char16:
            case Prim::bool_:
                c.kind = 1;
                c.ok = true;
                break;
            case Prim::float64:
                c.kind = 2;
                c.ok = true;
                break;
            case Prim::float32:
                c.kind = 3;
                c.ok = true;
                break;
            case Prim::string_:
                c.kind = 4;
                c.ok = true;
                break;
            default: break;
        }
        return c;
    }

    /// 把一个"待查找的值"按元素的比较语义编码成一个 i64（find/count 的 needle）。
    /// 整数按符号/零扩展、f64/f32 传 IEEE 位型、string 传句柄——与运行时一致。
    void emit_algo_value(NodeId expr, TypeId elem, const ElemCode& code) {
        switch (code.kind) {
            case 2: {
                const auto v = lower_expr(expr, ValType::f64);
                coerce(*cb_, v, ValType::f64);
                cb_->op(WOp::i64_reinterpret_f64);
                return;
            }
            case 3: {
                const auto v = lower_expr(expr, ValType::f32);
                coerce(*cb_, v, ValType::f32);
                cb_->op(WOp::i32_reinterpret_f32);
                cb_->op(WOp::i64_extend_i32_u);
                return;
            }
            case 4: {
                const auto v = lower_expr(expr, ValType::i32);
                coerce(*cb_, v, ValType::i32);
                cb_->op(WOp::i64_extend_i32_u);
                return;
            }
            default: {
                // 无符号且窄于 64 位：零扩展（否则 0xFFFF_FFFF 会被符号扩展成 -1）
                if (code.kind == 1 && ast_.type(elem).prim != Prim::uint64) {
                    const auto v = lower_expr(expr, ValType::i32);
                    coerce(*cb_, v, ValType::i32);
                    cb_->op(WOp::i64_extend_i32_u);
                } else {
                    const auto v = lower_expr(expr, ValType::i64);
                    coerce(*cb_, v, ValType::i64);
                }
                return;
            }
        }
    }

    /// sort(cmp) / stable_sort(cmp)：标量元素的冒泡排序（§15.4：O(n²) 是 v0.1 的诚实边界）。
    /// 比较器 `cmp(x, y) -> bool` 返回「x 应排在 y 之前」；交换条件取反
    /// （cmp(elem[j], elem[j+1]) 为假 = 逆序 = 交换），升序降序由比较器自行决定。
    /// `stable = true` 时把交换条件换成严格逆序（cmp(elem[j+1], elem[j])），
    /// 于是相等元素不换位——稳定性由比较方向决定，复杂度不变。
    void emit_vector_sort(NodeId call, NodeId vec_expr, NodeId cmp_expr, TypeId vec_type,
                          bool stable) {
        const auto elem = vector_elem(vec_type);
        const auto esize = static_cast<std::int32_t>(vector_elem_size(elem));
        const auto eprim = ast_.type(elem).prim;
        if (cmp_expr == kNoNode) {
            // 无比较器：标量元素按升序直接比较；聚合元素必须提供比较器。
            if (eprim == Prim::pair_ || eprim == Prim::user) {
                error(ErrCode::low_unsupported, call,
                      "sort 无比较器时只支持数值/布尔/字符串标量元素");
                return;
            }
        } else if (sema_.symbols[cmp_expr].kind != sema::SymKind::func) {
            error(ErrCode::low_unsupported, call, "内部错误：sort 缺少比较器");
            return;
        }
        std::uint32_t cmp_fn = 0xFFFF'FFFFu;
        if (cmp_expr != kNoNode) {
            auto fit = func_index_.find(sema_.symbols[cmp_expr].index);
            if (fit == func_index_.end()) {
                error(ErrCode::low_unsupported, call, "内部错误：比较器函数索引缺失");
                return;
            }
            cmp_fn = fit->second;
        }
        const auto va = scratch_local(ValType::i32);
        const auto iv = scratch_local(ValType::i32);
        const auto jv = scratch_local(ValType::i32);
        const auto av = scratch_local(ValType::i32);  // elem[j] 地址
        const auto tv = scratch_local(
            eprim == Prim::float64 ? ValType::f64
                                   : (eprim == Prim::float32
                                          ? ValType::f32
                                          : (eprim == Prim::pair_ || esize == 8 ? ValType::i64
                                                                                : ValType::i32)));
        if (va == kNoSlot || iv == kNoSlot || jv == kNoSlot || av == kNoSlot ||
            tv == kNoSlot) {
            error(ErrCode::low_unsupported, call,
                  "内部错误：sort 需要 5 个临时局部，预扫描没算够");
            return;
        }
        // 容器头地址：成员形式取接收者，自由函数形式取第一个实参
        if (vec_expr != kNoNode) {
            const auto got = lower_expr(vec_expr, ValType::i32);
            coerce(*cb_, got, ValType::i32);
        } else {
            cb_->i32_const(0);
        }
        cb_->local_set(va);

        const auto push_elem_addr = [&](std::int32_t idx_slot, std::int32_t extra) {
            // addr = ptr + idx * esize (+ extra)。**加法必须无条件发**：
            // 漏了会把 [ptr, 乘积] 两个栈值当地址用，错误在几条指令之后才爆出来。
            cb_->local_get(va);
            cb_->load(WOp::i32_load, 2, kVecPtrOff);
            cb_->local_get(idx_slot);
            cb_->i32_const(esize);
            cb_->op(WOp::i32_mul);
            cb_->op(WOp::i32_add);
            if (extra != 0) {
                cb_->i32_const(extra);
                cb_->op(WOp::i32_add);
            }
        };

        // 外层：for i in 0..len-1
        cb_->i32_const(0);
        cb_->local_set(iv);
        const int exit1 = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const int loop1 = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        cb_->local_get(iv);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        // 条件写成 `i + 1 >= len` 而不是 `i >= len - 1`：空容器时 len-1 会回绕成
        // 0xFFFF_FFFF，外层循环进得去、内层就会读空 vector 的缓冲（越界 trap）。
        cb_->op(WOp::i32_ge_u);
        cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit1));

        // 内层：for j in 0..len-1-i
        cb_->i32_const(0);
        cb_->local_set(jv);
        const int exit2 = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const int loop2 = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        cb_->local_get(jv);
        cb_->local_get(va);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->i32_const(1);
        cb_->op(WOp::i32_sub);
        cb_->local_get(iv);
        cb_->op(WOp::i32_sub);
        cb_->op(WOp::i32_ge_u);
        cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit2));

        // 交换条件：
        //   sort（不稳定，保持已交付语义）：`!cmp(elem[j], elem[j+1])` —— 相等也换位；
        //   stable_sort（稳定）：`cmp(elem[j+1], elem[j])` —— 只有**严格逆序**才换位。
        // 相等元素永不换位，所以相等元素的相对次序保持原样（冒泡排序本身是稳定的，
        // 代价与 sort 相同：O(n²)、O(1) 额外空间，比较器每次相邻对只调一次）。
        push_elem_addr(jv, 0);
        cb_->local_set(av);
        const bool agg_elem = (eprim == Prim::pair_);
        const auto push_elem_operand = [&](std::int32_t idx_slot, std::int32_t extra) {
            if (agg_elem) {
                // pair 是聚合：比较器收的是两个元素的**地址**（与 pair 参数同一约定）
                push_elem_addr(idx_slot, extra);
                return;
            }
            push_elem_addr(idx_slot, extra);
            cb_->load(load_op(static_cast<std::uint32_t>(esize), eprim), log2_align(esize), 0);
        };
        if (stable) {
            push_elem_operand(jv, esize);  // elem[j+1]
            push_elem_operand(jv, 0);      // elem[j]
        } else {
            push_elem_operand(jv, 0);      // elem[j]
            push_elem_operand(jv, esize);  // elem[j+1]
        }
        if (cmp_expr != kNoNode) {
            cb_->call(cmp_fn);
        } else if (eprim == Prim::string_) {
            cb_->call(rt_index(abi::Rt::str_compare));
            cb_->i64_const(0);
            cb_->op(WOp::i64_lt_s);
        } else {
            switch (eprim) {
                case Prim::int64: cb_->op(WOp::i64_lt_s); break;
                case Prim::uint64: cb_->op(WOp::i64_lt_u); break;
                case Prim::float64: cb_->op(WOp::f64_lt); break;
                case Prim::float32: cb_->op(WOp::f32_lt); break;
                case Prim::uint32: cb_->op(WOp::i32_lt_u); break;
                default: cb_->op(WOp::i32_lt_s); break;
            }
        }
        if (!stable) cb_->op(WOp::i32_eqz);
        cb_->if_(ValType::empty);
        push_ctrl();
        if (agg_elem) {
            // 原地整块交换：按 8/4 字节块搬，tv 只是一格 i64 暂存
            const auto es = static_cast<std::uint32_t>(esize);
            for (std::uint32_t off = 0; off < es; off += 8) {
                const auto chunk = (off + 8 <= es) ? 8u : 4u;
                const auto lp = chunk == 8 ? Prim::int64 : Prim::int32;
                const auto la = chunk == 8 ? 3u : 2u;
                push_elem_addr(jv, static_cast<std::int32_t>(es + off));
                cb_->load(load_op(chunk, lp), la, 0);
                cb_->local_set(tv);
                push_elem_addr(jv, static_cast<std::int32_t>(es + off));
                push_elem_addr(jv, static_cast<std::int32_t>(off));
                cb_->load(load_op(chunk, lp), la, 0);
                cb_->load(store_op(chunk, lp), la, 0);
                push_elem_addr(jv, static_cast<std::int32_t>(off));
                cb_->local_get(tv);
                cb_->load(store_op(chunk, lp), la, 0);
            }
        } else {
            // tv = elem[j+1]；elem[j+1] = elem[j]；elem[j] = tv
            push_elem_addr(jv, esize);
            cb_->load(load_op(static_cast<std::uint32_t>(esize), eprim), log2_align(esize), 0);
            cb_->local_set(tv);
            push_elem_addr(jv, esize);
            cb_->local_get(av);
            cb_->load(load_op(static_cast<std::uint32_t>(esize), eprim), log2_align(esize), 0);
            cb_->load(store_op(static_cast<std::uint32_t>(esize), eprim), log2_align(esize), 0);
            cb_->local_get(av);
            cb_->local_get(tv);
            cb_->load(store_op(static_cast<std::uint32_t>(esize), eprim), log2_align(esize), 0);
        }
        cb_->end();
        pop_ctrl();

        cb_->local_get(jv);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->local_set(jv);
        cb_->br(static_cast<std::uint32_t>(level() - 1 - loop2));
        cb_->end();  // loop2
        pop_ctrl();
        cb_->end();  // block（内层出口）
        pop_ctrl();

        cb_->local_get(iv);
        cb_->i32_const(1);
        cb_->op(WOp::i32_add);
        cb_->local_set(iv);
        cb_->br(static_cast<std::uint32_t>(level() - 1 - loop1));
        cb_->end();  // loop1
        pop_ctrl();
        cb_->end();  // block（外层出口）
        pop_ctrl();
    }

    void emit_destroy_slot(const ObjSlot& o) {
        if (o.is_managed) {
            // 托管对象不析构：作用域出口只是把句柄格清零（否则它会被 GC 当成根）。
            cb_->i32_const(0);
            cb_->local_set(o.ptr_slot);
            return;
        }
        if (o.live_local == kNoSlot) return;
        cb_->local_get(o.live_local);
        cb_->if_(ValType::empty);
        push_ctrl();
        cb_->i32_const(0);
        cb_->local_set(o.live_local);  // 先清标志：dtor 内再抛也不会重复析构
        if (o.is_vector) {
            emit_vector_destroy(o.type, o.ptr_slot, o.iter_slot);
        } else if (o.is_ptr_object) {
            emit_delete_cell(o.type, [&] { cb_->local_get(o.ptr_slot); });
        } else if (o.is_host) {
            cb_->local_get(o.ptr_slot);
            cb_->call(rt_index(abi::Rt::mutex_unlock));
        } else {
            emit_destroy_value(o.type, [&] { cb_->local_get(o.ptr_slot); });
        }
        cb_->end();
        pop_ctrl();
    }

    /// 销毁 scopes_[from..] （由内向外、每层逆序）。
    void emit_host_release(const HostHandle& h) {
        if (h.ref >= host_func_of_ref_.size()) return;
        const auto imp = host_func_of_ref_[h.ref];
        if (imp == kNoImport) return;
        cb_->local_get(h.slot);
        cb_->call(imp);
    }

    void emit_destroy_scopes_from(std::size_t from) {
        for (auto i = scopes_.size(); i > from; --i) {
            const auto& level = scopes_[i - 1];
            for (auto it = level.rbegin(); it != level.rend(); ++it) emit_destroy_slot(obj_slots_[*it]);
        }
        // 宿主对象：逆序调用 __release（generation++ 后旧句柄失效）。
        for (auto i = host_scopes_.size(); i > from; --i) {
            const auto& hs = host_scopes_[i - 1];
            for (auto it = hs.rbegin(); it != hs.rend(); ++it) emit_host_release(*it);
        }
    }

    void emit_frame_restore() {
        if (fp_local_ == kNoSlot) return;
        cb_->local_get(fp_local_);
        cb_->global_set(0);
    }

    // —— 函数 ——
    [[nodiscard]] auto type_idx(TypeId t) const -> std::uint32_t {
        const auto r = ast_.type(t);
        if (r.prim != Prim::user) return sema::kNoType;
        return sema_.type_of_name(r.pointee);
    }

    [[nodiscard]] auto type_info(TypeId t) const -> const sema::TypeInfo* {
        const auto idx = type_idx(t);
        return idx == sema::kNoType ? nullptr : &sema_.types[idx];
    }

    /// 宿主资源全局句柄的标记位（§6.2）：0x40000000 | 全局下标。
    /// 低位段是局部资源的句柄（1 起），两者不冲突。
    static constexpr std::uint32_t kGlobalHandleBit = 0x4000'0000u;

    /// 名字结点若指向模块级变量，返回它的绝对 wasm 全局索引；否则 kNoSlot。
    [[nodiscard]] auto global_index_of(NodeId name_node) const -> std::uint32_t {
        if (name_node == kNoNode) return kNoSlot;
        if (ast_.node(name_node).kind != NodeKind::name) return kNoSlot;
        const auto sym = sema_.symbols[name_node];
        if (sym.kind != sema::SymKind::global) return kNoSlot;
        if (sym.index >= user_globals_.size()) return kNoSlot;
        return user_globals_[sym.index];
    }

    /// sema 全局下标 → `static` 局部的 guard 全局索引（非 static 局部返回 kNoSlot）。
    [[nodiscard]] auto static_guard_index(std::uint32_t sema_gi) const -> std::uint32_t {
        return sema_gi < static_guard_of_.size() ? static_guard_of_[sema_gi] : kNoSlot;
    }

    /// `@managed` 类型的引用：4 字节 GC 句柄，分配走 gc_alloc（§5）。
    [[nodiscard]] auto is_managed(TypeId t) const -> bool {
        const auto* ti = type_info(t);
        return ti != nullptr && ti->is_managed;
    }
    /// 4 字节槽是否是 GC 句柄：@managed 或 optional<@managed>。
    [[nodiscard]] auto is_gc_handle_type(TypeId t) const -> bool {
        if (is_managed(t)) return true;
        if (ast_.type(t).prim != Prim::optional_) return false;
        const auto args = ast_.type_args_at(ast_.type(t).args);
        return args.size() == 1 && is_managed(args[0]);
    }
    /// 给栈顶 i32 打"句柄"标记（F3 动态栈位图）。
    void emit_handle_tag() { cb_->call(rt_index(abi::Rt::gc_tag_handle)); }

    /// 预扫描：为对象变量（用户类型）与锁守卫分配帧偏移与生命周期标志。
    /// 声明是否需要一个"对象槽"（帧内存储 + 生命周期标志 + 出口析构）。
    /// 集中一处判定：collect_frame_slots 与 lower_stmt 的分派都问它，
    /// 否则"某处只判了 user"这类漏项会让新类型静默走标量通路（曾经踩过两次）。
    [[nodiscard]] auto needs_object_slot(TypeId t) const -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::user) {
            // @managed 的引用是 4 字节句柄（在 GC 堆上），不进帧、不析构（§22.5/§22.6）。
            const auto* ti = type_info(t);
            return ti == nullptr || !ti->is_managed;
        }
        return p == Prim::vector_ || p == Prim::span_ || p == Prim::unique_ptr_ ||
               p == Prim::lock_ || p == Prim::pair_;
    }

    /// copy 参数需要"帧内存储 + 深拷贝 + 出口析构"的类型：
    /// 非托管用户值类型、vector、pair（容器成员要递归克隆，§22.11）。
    [[nodiscard]] auto copy_param_needs_frame(TypeId t) const -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::user) return !is_managed(t);
        return p == Prim::vector_ || p == Prim::span_ || p == Prim::pair_;
    }

    void collect_frame_slots(NodeId id) {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::func_decl) continue;  // 嵌套函数的帧不属于本函数
            collect_frame_slot(c);
            collect_frame_slots(c);
        }
    }

    /// 单个结点：它在本帧要不要对象槽 / 临时槽（子树交给 collect_frame_slots 递归）。
    /// 拆出来是为了让"成员默认值"这类不在任何块里的表达式也能按表达式根结点扫一遍。
    /// 每结点都过一次调用，所以显式要求内联：1MB 基准里 17 万个结点，调用开销可观。
#if defined(_MSC_VER)
    [[msvc::forceinline]]
#elif defined(__GNUC__) || defined(__clang__)
    [[gnu::always_inline]]
#endif
    void collect_frame_slot(NodeId c) {
        {
            const auto& n = ast_.node(c);
            if (n.kind == NodeKind::param) {
                // `move f: T` 把所有权接过来：返回时必须销毁。
                // `this` 不是所有权转移（对象属于调用者），绝不能在这里销毁。
                if ((n.flags & kFlagThisParam) == 0 && n.pass == Pass::copy &&
                    copy_param_needs_frame(n.b)) {
                    add_frame_slot(c, n.b, sema_.symbols[c].index, /*live_init=*/false,
                                   /*from_param=*/false);
                    if (auto it = obj_of_decl_.find(c); it != obj_of_decl_.end()) {
                        auto& o = obj_slots_[it->second];
                        o.copy_param = true;
                        o.copy_src_slot = sema_.symbols[c].index;
                    }
                } else if ((n.flags & kFlagThisParam) == 0 && n.pass == Pass::move_ &&
                    ast_.type(n.b).prim == Prim::user && !is_managed(n.b)) {
                    add_frame_slot(c, n.b, sema_.symbols[c].index, /*live_init=*/true,
                                   /*from_param=*/true);
                }
            } else if (n.kind == NodeKind::brace_init) {
                add_temp_slot(c, n.type);
                // `T{...}` 的发射路径（lower_brace_init）会把 T 的成员默认值内联到本帧。
                note_default_type(n.type);
            } else if (n.kind == NodeKind::call) {
                // `f(Tracked())`：实参位置的构造需要一个帧内临时对象。
                // `@managed` 例外：它分配在 GC 堆上，句柄本来就是一个值（§5）。
                auto ccs = ast_.children(c);
                if (!ccs.empty()) {
                    const auto sym = sema_.symbols[ccs[0]];
                    if (sym.kind == sema::SymKind::ctor && !is_managed(n.type)) {
                        add_temp_slot(c, n.type);
                    } else if (sym.kind == sema::SymKind::func &&
                               sret_funcs_.contains(sym.index)) {
                        // 按值返回用户类型的调用出现在**表达式位置**（实参、throw 载荷、
                        // 嵌套表达式）时，调用者得给一块帧内存储接住返回值。
                        // 局部声明必须在函数头一次给全，所以这里预扫描时就得算。
                        // `x := f()` 走 NRVO 用不到它（hint 直接给 x 的槽），
                        // 为它多算一个局部不值得——判位置比浪费一个 i32 更贵。
                        add_temp_slot(c, sret_type_of(sym.index));
                    } else if (sym.kind == sema::SymKind::builtin &&
                               (static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::str_split_ws ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::string_split ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::fs_read_dir ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::fs_read_lines ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::env_names ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::net_resolve ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::net_poll ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::vector_span ||
                                // std::take / std::skip 的结果也是"帧内 12 字节头"形态
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::vector_take ||
                                static_cast<sema::Builtin>(sym.index) ==
                                    sema::Builtin::vector_skip)) {
                        add_temp_slot(c, n.type);  // 12 字节 vector/span 头
                    } else if (sym.kind == sema::SymKind::host &&
                               host_pair_symbol(c) != nullptr) {
                        // §9.4 多返回值：表达式位置（嵌套、成员访问、实参）需要一块
                        // 帧内 pair 载体接住两个结果；`x := mod::f()` 走 sret_hint，
                        // 这条预扫描会白占一块帧存储（和 sret 同策略，简单优先）。
                        add_temp_slot(c, n.type);
                    }
                }
                // 构造调用（含 @managed）：lower_call 会把该类型的成员默认值内联进本帧。
                if (!ccs.empty() && sema_.symbols[ccs[0]].kind == sema::SymKind::ctor) {
                    note_default_type(n.type);
                }
            } else if (n.kind == NodeKind::binary || n.kind == NodeKind::index) {
                // 运算符重载返回用户类型时，表达式位置需要一块帧内存储接住 sret 结果
                // （与 call 的 sret 预扫描同一条规则）。
                if ((n.flags & kFlagOperatorCall) != 0 && ast_.type(n.type).prim == Prim::user) {
                    add_temp_slot(c, n.type);
                }
            } else if (n.kind == NodeKind::for_range && n.b == 1) {
                // map 迭代：循环变量是 pair 值快照，需要一块帧内存储
                auto fcs = ast_.children(c);
                if (fcs.size() >= 2) {
                    add_frame_slot(fcs[1], ast_.node(fcs[1]).type,
                                   sema_.symbols[fcs[1]].index, false);
                }
            } else if (n.kind == NodeKind::decl) {
                const bool is_static_decl = (n.flags & kFlagStatic) != 0;
                if (needs_object_slot(n.b) || is_managed(n.b)) {
                    if (is_static_decl) {
                        // `static` 用户对象：存储是数据区的静态槽，不在本帧。地址在
                        // guard 的成功分支里写入 ptr_slot（运行期才知道要填哪一格）。
                        add_frame_slot(c, n.b, kNoSlot, /*live_init=*/false,
                                       /*from_param=*/false, /*is_static=*/true);
                    } else {
                        add_frame_slot(c, n.b, sema_.symbols[c].index, false);
                    }
                } else if (ast_.type(n.b).prim == Prim::optional_) {
                    const auto args = ast_.type_args_at(ast_.type(n.b).args);
                    if (args.size() == 1 && is_managed(args[0])) {
                        note_handle_local(sema_.symbols[c].index);
                    }
                }
                // 对象声明会把该类型的成员默认值**内联**发射到本帧（lower_object_decl），
                // 默认值里的临时载体也只能是本帧的 locals：登记进默认值预扫描。
                if (ast_.type(n.b).prim == Prim::user) note_default_type(n.b);
            } else if (n.kind == NodeKind::make_unique) {
                // `std::make_unique<T>` 同样把 T 的成员默认值内联发射（lower_make_unique）。
                note_default_type(n.b);
            } else if (n.kind == NodeKind::catch_clause) {
                // `catch(e: T)`：用户类型载荷要拷回本帧，需要一个对象槽
                if ((n.flags & kFlagCatchAll) == 0 && ast_.type(n.b).prim == Prim::user) {
                    add_frame_slot(c, n.b, sema_.symbols[c].index, false);
                }
            }
        }
    }

    void add_frame_slot(NodeId decl, TypeId type, std::uint32_t ptr_slot, bool live_init,
                        bool from_param = false, bool is_static = false) {
        if (obj_of_decl_.contains(decl)) return;
        const auto base = static_cast<std::uint32_t>(current_func_->slot_types.size());
        ObjSlot o{};
        o.decl = decl;
        o.type = type;
        // `static` 对象没有 sema 分配的局部槽（它绑成 global），这里单独要一格 i32
        // 存静态槽地址：地址在 guard 的成功分支里才知道，所以必须运行期写。
        if (is_static && ptr_slot == kNoSlot) ptr_slot = next_local(base, ValType::i32);
        o.ptr_slot = ptr_slot;
        o.live_init = live_init;
        o.from_param = from_param;
        o.is_static = is_static;
        const auto prim = ast_.type(type).prim;
        o.is_vector = prim == Prim::vector_;
        if (is_managed(type)) note_handle_local(ptr_slot);
        o.is_ptr_object = prim == Prim::unique_ptr_;
        if (o.is_ptr_object) {
            // §22.1：`make_unique<T>` 的 T 若走 `alloc_graph`，指针格里的值就是 GC 载荷
            // 地址（句柄）——必须按句柄局部登记进 gcmap，否则根位图精确的函数会漏扫它，
            // 对象在 unique_ptr 还活着时就被回收（UAF）。
            const auto inner = unique_ptr_elem(type);
            if (inner != kInvalidType && make_unique_uses_graph(inner)) {
                note_handle_local(ptr_slot);
            }
        }
        o.is_managed = prim == Prim::user && is_managed(type);
        // span 是聚合头（12 字节，{ptr,len,cap=0}），既不是宿主句柄也不是 vector：
        // 出口**不**走 vector 的逐元素析构/释放。
        o.is_host = prim != Prim::user && prim != Prim::pair_ && prim != Prim::span_ &&
                    !o.is_vector && !o.is_ptr_object;
        std::uint32_t size = 4;
        std::uint32_t align = 4;
        if (o.is_vector) {
            size = kVectorBytes;  // {ptr:i32, len:i32, cap:i32}
        } else if (prim == Prim::span_) {
            size = kVectorBytes;  // {ptr:i32, len:i32, cap:i32=0}
        } else if (prim == Prim::pair_) {
            size = type_size(type);
            align = type_align(type);
        } else if (!o.is_host && !o.is_managed) {
            if (const auto* ti = type_info(type)) {
                size = ti->size;
                align = ti->align;
            }
        }
        if (o.is_managed) {
            o.offset = 0;  // 句柄就存在 sema 分配的局部槽里，不额外占帧
        } else if (from_param) {
            o.offset = 0;  // 不占本帧存储：对象本体属于调用者
        } else if (is_static) {
            o.offset = 0;  // 存储是数据区的静态槽，本帧只留 ptr_slot 一格
        } else {
            frame_size_ = (frame_size_ + align - 1) / align * align;
            o.offset = frame_size_;
            frame_size_ += size;
        }
        // `static` 不经作用域出口析构（销毁由退出期 LIFO 登记表负责）⇒ 不要 live 标志。
        o.live_local = (o.is_managed || is_static) ? kNoSlot : next_local(base);
        if (o.is_vector) o.iter_slot = next_local(base);
        obj_of_decl_.emplace(decl, static_cast<std::uint32_t>(obj_slots_.size()));
        obj_slots_.push_back(o);
    }

    /// 闭包里某类型的下标（kNoSlot = 不在闭包里）。
    /// 用线性查找而不是哈希表：一个函数通常只构造 1–3 种类型，而 unordered_map
    /// 每个函数都会分配/释放结点，热路径上比线性扫几次更贵。
    [[nodiscard]] auto default_index_of(TypeId t) const -> std::uint32_t {
        for (std::size_t i = 0; i < default_types_.size(); ++i) {
            if (default_types_[i] == t) return static_cast<std::uint32_t>(i);
        }
        return kNoSlot;
    }

    /// 登记"本帧会内联发射其成员默认值"的类型（一个构造点算一次）。
    /// 默认值扫描期间（default_edges_sink_ != kNoSlot）改为给上层类型记一条边：
    /// 上层被构造 N 次，它的默认值里再构造的这个类型也就被发射 N 次。
    void note_default_type(TypeId t) {
        if (t == kInvalidType) return;
        if (ast_.type(t).prim != Prim::user) return;   // 只有用户类型有成员默认值
        if (type_info(t) == nullptr) return;
        const bool nested = default_edges_sink_ != kNoSlot;
        if (nested) {
            auto& edges = default_edges_[default_edges_sink_];
            for (auto& e : edges) {
                if (e.to == t) {
                    ++e.count;
                    return;
                }
            }
            edges.push_back(DefaultEdge{t, 1});
        }
        if (const auto idx = default_index_of(t); idx != kNoSlot) {
            if (!nested) ++default_sites_[idx];
            return;
        }
        default_types_.push_back(t);
        default_sites_.push_back(nested ? 0u : 1u);  // 嵌套发现的类型权重全来自父类型
        default_edges_.emplace_back();
        default_scratch_per_.emplace_back();
    }

    /// 一个成员默认值表达式：本帧里它要的临时对象槽 / scratch 一次算齐。
    void scan_default_expr(NodeId e) {
        if (e == kNoNode) return;
        collect_frame_slot(e);   // 表达式根结点自身（`Point()` / `Point{...}` / make_unique<T>）
        collect_frame_slots(e);  // 子树
        if (default_scratch_sink_ != kNoSlot) {
            auto& out = default_scratch_per_[default_scratch_sink_];
            collect_scratch_node(e, out);
            collect_scratch(e, out);
        }
    }

    /// 一个类型"发射一次"要降级的所有表达式，遍历范围与 emit_member_defaults 对齐：
    /// 基类（递归）→ `this: Base = (a, b)` 的实参 → 本类型各成员的默认值。
    void scan_one_type_defaults(TypeId t) {
        const auto* ti = type_info(t);
        if (ti == nullptr) return;
        // 基类子对象：emit_member_defaults 递归发射基类的成员默认值（并可能调基类 ctor）
        if (ti->base != sema::kNoType) note_default_type(ti->base);
        for (const auto& m : ti->members) {
            if (m.inherited) continue;                       // 继承字段由基类递归处理
            if (m.init == kNoNode) continue;
            if (ast_.name_text(m.name) == "this") continue;  // 基类子对象已递归处理
            // `= ()`（默认构造标记）不走值拷贝，不需要源地址槽
            if (ast_.node(m.init).kind != NodeKind::default_init &&
                member_default_needs_value_copy(m.type)) {
                // 聚合值拷贝要 1 个 i32（源对象地址）；元素含用户拷贝构造的容器还要
                // emit_vector_clone_user 的 6 个内联循环槽。
                if (default_scratch_sink_ != kNoSlot) {
                    default_scratch_per_[default_scratch_sink_].push_back(ValType::i32);
                }
                if (copy_needs_user_vector_clone(m.type)) default_needs_clone_slots_ = true;
            }
            scan_default_expr(m.init);
        }
        // 基类构造的实参在本帧求值（emit_member_defaults 里对它们调 lower_expr / lower_value_as）
        for (auto d = ast_.node(ti->decl).first_child; d != kNoNode; d = ast_.node(d).next_sibling) {
            const auto& dn = ast_.node(d);
            if (dn.kind != NodeKind::decl) continue;
            if (ast_.name_text(dn.a) != "this") continue;
            const auto init = dn.first_child;
            if (init == kNoNode || ast_.node(init).kind != NodeKind::call) break;
            const auto args = ast_.children(init);
            for (std::size_t i = 1; i < args.size(); ++i) scan_default_expr(args[i]);
            break;
        }
    }

    /// 成员默认值的帧预扫描（见 default_types_ 处的说明）。
    /// 两个相位：① 闭包，把每个"会被发射"的类型的默认值表达式扫一遍（临时对象槽按
    /// 表达式结点去重，扫一遍就够）；② 把构造点数沿边传播，按发射次数补 scratch
    /// （scratch 池不回收，每发射一次各要一份）。
    /// 每个函数开头复位"成员默认值预扫描"的状态。
    /// 绝大多数函数不构造用户类型（1MB 基准里 16000 个纯算术函数就是如此），
    /// 上一次也没写过 → 直接跳过这批清空，帧预扫描对它们是**零开销**。
    void reset_default_scan_state() {
        if (default_types_.empty() && default_scratch_.empty() && !default_needs_clone_slots_) {
            return;
        }
        // 只能整体清空（内层容器随之释放）：如果只清元素而保留外层长度，
        // default_types_ 的下标就会和这些容器错位（曾把边记到上一个函数的槽里）。
        default_edges_.clear();
        default_scratch_per_.clear();
        default_types_.clear();
        default_sites_.clear();
        default_scratch_.clear();
        default_edges_sink_ = kNoSlot;
        default_scratch_sink_ = kNoSlot;
        default_needs_clone_slots_ = false;
    }

    void scan_member_defaults() {
        if (default_types_.empty()) return;  // 本帧不构造任何用户类型：一行都不用扫
        default_scratch_.clear();
        // 相位 1：闭包（default_types_ 在本相位内还会增长，用下标循环）
        for (std::size_t i = 0; i < default_types_.size(); ++i) {
            default_edges_sink_ = static_cast<std::uint32_t>(i);
            default_scratch_sink_ = static_cast<std::uint32_t>(i);
            scan_one_type_defaults(default_types_[i]);
            default_edges_sink_ = kNoSlot;
            default_scratch_sink_ = kNoSlot;
        }
        // 相位 2：发射次数（weight[j] += weight[i] * 边上的出现次数）
        default_weight_.assign(default_types_.size(), 0);
        for (std::size_t i = 0; i < default_types_.size(); ++i) default_weight_[i] = default_sites_[i];
        for (std::size_t pass = 0; pass < default_types_.size(); ++pass) {
            bool changed = false;
            for (std::size_t i = 0; i < default_types_.size(); ++i) {
                if (default_weight_[i] == 0) continue;
                for (const auto& e : default_edges_[i]) {
                    const auto j = default_index_of(e.to);
                    if (j == kNoSlot) continue;
                    const auto add = std::min<std::uint64_t>(
                        static_cast<std::uint64_t>(default_weight_[i]) * e.count,
                        kMaxDefaultEmissions);
                    const auto now = std::min<std::uint64_t>(
                        static_cast<std::uint64_t>(default_weight_[j]) + add,
                        kMaxDefaultEmissions);
                    if (now != default_weight_[j]) {
                        default_weight_[j] = static_cast<std::uint32_t>(now);
                        changed = true;
                    }
                }
            }
            if (!changed) break;
        }
        for (std::size_t i = 0; i < default_types_.size(); ++i) {
            for (std::uint32_t k = 0; k < default_weight_[i]; ++k) {
                for (const auto vt : default_scratch_per_[i]) default_scratch_.push_back(vt);
            }
        }
    }

    /// §22.3.1 第 5 条 + F22：把写回型形参的局部值按结果序压栈。
    /// 顺序固定为 `[out1..outM, inout1..inoutN]`（显式返回值由调用者先压在栈底），
    /// 各组内按声明顺序；调用点按相反顺序把它们写回实参变量。
    void emit_extra_results(const sema::FuncInfo& info) {
        for (const auto p : info.out_params) {
            cb_->local_get(sema_.symbols[p].index);
        }
        for (const auto p : info.inout_params) {
            cb_->local_get(sema_.symbols[p].index);
        }
    }

    void lower_function(const sema::FuncInfo& info) {
        const auto index = func_index_[info.decl];
        CodeBuilder cb{};
        cb_ = &cb;
        ctrl_.clear();
        loop_stack_.clear();
        scopes_.clear();
        host_scopes_.clear();
        obj_slots_.clear();
        obj_of_decl_.clear();
        temp_of_expr_.clear();
        vec_init_addr_.clear();
        current_return_ = info.return_type;
        current_func_ = &info;
        frame_size_ = 0;
        extra_locals_ = 0;
        extra_local_types_.clear();
        cur_handle_locals_.clear();
        cur_this_slot_ = kNoSlot;
        env_local_ = kNoSlot;

        // this 槽（隐式接收者，永远是第一个参数）
        for (auto c : ast_.children(info.decl)) {
            if (ast_.node(c).kind == NodeKind::param &&
                (ast_.node(c).flags & kFlagThisParam) != 0) {
                cur_this_slot_ = sema_.symbols[c].index;
                break;
            }
        }
        if (cur_this_slot_ != kNoSlot && info.owner_type != sema::kNoType &&
            is_managed(info.owner_type)) {
            note_handle_local(cur_this_slot_);
        }
        // 角色型参数：@managed / optional<@managed> 的实参槽里是 GC 句柄。
        for (auto c : ast_.children(info.decl)) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            const auto pt = ast_.node(c).b;
            bool handle = is_managed(pt);
            if (!handle && ast_.type(pt).prim == Prim::optional_) {
                const auto args = ast_.type_args_at(ast_.type(pt).args);
                handle = args.size() == 1 && is_managed(args[0]);
            }
            if (handle) note_handle_local(sema_.symbols[c].index);
        }

        // 函数体：最后一个 block 子节点（`= unsafe { ... }` 直接取内层块：
        // unsafe 是纯静态概念，对指令选择零影响）
        NodeId body = kNoNode;
        for (auto c : ast_.children(info.decl)) {
            const auto k = ast_.node(c).kind;
            if (k == NodeKind::block) {
                body = c;
            } else if (k == NodeKind::unsafe_block) {
                auto inner = ast_.children(c);
                body = inner.empty() ? kNoNode : inner.front();
            }
        }

        const auto t_profile0 = std::chrono::steady_clock::now();
        const auto base = static_cast<std::uint32_t>(info.slot_types.size());
        reset_default_scan_state();
        if (body != kNoNode) collect_frame_slots(body);
        // 契约表达式也在本帧求值（pre 在序言之后、post 在 return 之前），
        // 其中的表达式级临时载体（§9.4 宿主多返回值 / sret）同样要在函数头算进来。
        for (auto c : ast_.children(info.decl)) {
            if (ast_.node(c).kind == NodeKind::contract) collect_frame_slots(c);
        }
        // 成员默认值：`x: T` / `T{...}` / `Point()` / `make_unique<T>` 都会把 T 的成员
        // 默认值**内联发射到本帧**（emit_member_defaults 是所有构造点的公共路径），
        // 默认值里的构造表达式需要的临时对象槽与 scratch 也只能来自本帧。
        // 必须在函数头定稿 locals 之前算完，否则 lowering 到那里才发现没有局部可用
        // （E_WASM_0304 `local_set 局部索引越界`）。
        scan_member_defaults();
        // 形参不在函数体里，必须单独收集（move 参数的对象所有权落在这里）
        for (auto c : ast_.children(info.decl)) {
            const auto& n = ast_.node(c);
            if (n.kind != NodeKind::param) continue;
            if ((n.flags & kFlagThisParam) != 0) continue;
            if (n.pass == Pass::move_ && ast_.type(n.b).prim == Prim::user && !is_managed(n.b)) {
                add_frame_slot(c, n.b, sema_.symbols[c].index, /*live_init=*/true,
                               /*from_param=*/true);
            } else if (n.pass == Pass::copy && copy_param_needs_frame(n.b)) {
                add_frame_slot(c, n.b, sema_.symbols[c].index, /*live_init=*/false,
                               /*from_param=*/false);
                if (auto it = obj_of_decl_.find(c); it != obj_of_decl_.end()) {
                    auto& o = obj_slots_[it->second];
                    o.copy_param = true;
                    o.copy_src_slot = sema_.symbols[c].index;
                }
            } else if ((n.pass == Pass::inout || n.pass == Pass::out) &&
                       ast_.type(n.b).prim == Prim::user && !is_managed(n.b)) {
                // inout / out 都只借用地址：不拥有对象，天然不析构（live_init=false）。
                // out 的差别在**语义**：存储由调用方提供、由被调用方构造（§22.3.1 第 3 条）；
                // 调用方在其作用域出口照常销毁它。
                add_frame_slot(c, n.b, sema_.symbols[c].index, /*live_init=*/false,
                               /*from_param=*/true);
            }
        }
        // 只有真的需要帧内对象槽时才占一个局部存旧帧指针：否则每个函数都多一条
        // 无效的 global_get/global_set，把 -O0 的 wat 变得不可读。
        fp_local_ = frame_size_ > 0 ? next_local(base) : kNoSlot;

        // 表达式级临时局部（expected 装箱 / 异常载荷装箱用的 i32 槽）：
        // wasm 的局部声明必须在函数头一次给全，所以先按需预留，降级时再顺序取用。
        scratch_locals_.clear();
        scratch_types_.clear();
        scratch_used_.clear();
        rethrow_stack_.clear();
        {
            std::vector<ValType> need;
            for (auto c : ast_.children(info.decl)) {
                if (ast_.node(c).kind != NodeKind::contract) continue;
                collect_scratch(ast_.children(c)[0], need);
            }
            collect_scratch(body, need);
            // 成员默认值里的 scratch 需求（按发射次数加权，见 scan_member_defaults）
            for (const auto vt : default_scratch_) need.push_back(vt);
            for (const auto vt : need) {
                scratch_locals_.push_back(next_local(base, vt));
                scratch_types_.push_back(vt);
                scratch_used_.push_back(false);
            }
        }
        // 用户元素容器深拷贝的内联循环：6 个 i32 临时槽（dst/src/i/len/dptr/sptr）。
        clone_slots_.clear();
        bool need_clone_slots = body != kNoNode && needs_user_vector_clone(body);
        if (!need_clone_slots) {
            for (auto c : ast_.children(info.decl)) {
                if (ast_.node(c).kind != NodeKind::param) continue;
                if (ast_.node(c).pass != Pass::copy) continue;
                if (user_vector_clone_needed(ast_.node(c).b)) {
                    need_clone_slots = true;
                    break;
                }
            }
        }
        // 成员默认值的聚合拷贝也可能走内联的元素克隆循环（见 copy_needs_user_vector_clone）
        need_clone_slots = need_clone_slots || default_needs_clone_slots_;
        if (need_clone_slots) {
            for (int k = 0; k < 6; ++k) {
                clone_slots_.push_back(next_local(base, ValType::i32));
            }
        }

        // §2.9 带捕获的闭包：环境指针进本帧的一个局部（序言里从模块全局读入）。
        // 局部声明必须在函数头一次给全，所以要在下面的 locals 数组生成之前分配。
        if (!info.captures.empty() && closure_env_global_ != kNoSlot) {
            env_local_ = next_local(base, ValType::i32);
        }

        const auto t_profile1 = std::chrono::steady_clock::now();
        g_lower_prescan_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(t_profile1 - t_profile0)
                .count());
        std::vector<ValType> locals;
        for (std::uint32_t i = info.param_count; i < info.slot_types.size(); ++i) {
            locals.push_back(info.slot_types[i]);
        }
        for (const auto vt : extra_local_types_) locals.push_back(vt);

        // 序言：先取闭包环境指针（调用点刚写进模块全局），再保存帧指针、抬升到本帧。
        if (env_local_ != kNoSlot) {
            cb.global_get(closure_env_global_);
            cb.local_set(env_local_);
        }
        if (frame_size_ > 0) {
            cb.global_get(0);
            cb.local_set(fp_local_);
            cb.local_get(fp_local_);
            cb.i32_const(static_cast<std::int32_t>(frame_size_));
            cb.op(WOp::i32_add);
            cb.global_set(0);
            for (const auto& o : obj_slots_) {
                if (o.ptr_slot == kNoSlot || o.is_host || o.from_param || o.is_managed) continue;
                // `static` 对象：ptr_slot 由 guard 成功分支写入静态槽地址，序言不碰。
                if (o.is_static) continue;
                if (o.copy_param && o.copy_src_slot != kNoSlot) {
                    // copy 参数是**独立副本**（§2.1 v0.20 默认 copy）：容器成员递归
                    // 深拷贝，而不是整块按位搬（后者会让两个所有者共享同一缓冲）。
                    const PushAddr dst = [&] {
                        cb.local_get(fp_local_);
                        cb.i32_const(static_cast<std::int32_t>(o.offset));
                        cb.op(WOp::i32_add);
                    };
                    const PushAddr src = [&] { cb.local_get(o.copy_src_slot); };
                    if (!emit_copy_value(dst, src, o.type, o.decl)) return;
                }
                cb.local_get(fp_local_);
                cb.i32_const(static_cast<std::int32_t>(o.offset));
                cb.op(WOp::i32_add);
                cb.local_set(o.ptr_slot);
            }
            max_frame_bytes_ = std::max(max_frame_bytes_, frame_size_);
        }
        // map/set 的 copy 参数是 4 字节表句柄：克隆出新表，避免被调方写穿调用者。
        for (auto c : ast_.children(info.decl)) {
            const auto& n = ast_.node(c);
            if (n.kind != NodeKind::param || n.pass != Pass::copy) continue;
            if ((n.flags & kFlagThisParam) != 0) continue;
            const auto pp = ast_.type(n.b).prim;
            if (pp != Prim::map_ && pp != Prim::set_) continue;
            const auto slot = sema_.symbols[c].index;
            cb.local_get(slot);
            cb.call(rt_index(pp == Prim::map_ ? abi::Rt::map_clone : abi::Rt::set_clone));
            cb.local_set(slot);
        }
        for (const auto& o : obj_slots_) {
            if (o.live_local == kNoSlot) continue;
            cb.i32_const(o.live_init ? 1 : 0);
            cb.local_set(o.live_local);
        }

        scopes_.clear();
        host_scopes_.clear();
        scopes_.emplace_back();
        host_scopes_.emplace_back();
        // move 形参属于最外层作用域：函数返回（或提前 return / 展开）时都要析构。
        for (std::uint32_t i = 0; i < obj_slots_.size(); ++i) {
            if (obj_slots_[i].from_param || obj_slots_[i].copy_param) scopes_[0].push_back(i);
        }
        // sret 函数的 wasm 返回值是 void：对象是通过隐藏形参（目的地址）交回去的。
        // F22 多值返回不在这里取"一个值"：函数体只允许显式 `return (...)`，
        // 每条 return 直接把 N 个结果压栈后 `return`；块本身没有结果类型。
        const bool is_multi = !info.return_types.empty();
        const bool want_value = !is_multi && !is_void(ast_, info.return_type) && !info.has_sret;
        const bool has_extra_results =
            !info.out_params.empty() || !info.inout_params.empty();
        const auto ret_vt = want_value ? sema::to_valtype(ast_.type(info.return_type))
                                       : ValType::empty;
        // 注意：展开保护块只携带**显式返回值**（ret_vt）；标量 out 的值是局部，
        // 在块结束后（以及非保护路径的帧恢复之后）再压栈，不穿过 $done。
        const auto block_vt = is_multi ? ValType::empty : ret_vt;
        sret_slot_ = info.has_sret ? info.sret_slot : kNoSlot;

        // 函数级展开保护（§23.4）：本帧有对象槽、且异常可能穿过本函数时，
        // 整体套一层 try_table(catch_all_ref)。不抛时零指令开销（只有块结构）。
        const bool protect = !obj_slots_.empty() && can_throw_.contains(info.decl);
        int done_level = -1;
        if (protect) {
            done_level = level();
            cb.block(block_vt);
            push_ctrl();
            cb.block(ValType::exnref);
            push_ctrl();
            std::vector<cupel::wasm::CatchClause> cls;
            cupel::wasm::CatchClause c{};
            c.kind = cupel::wasm::CatchClause::Kind::catch_all_ref;
            c.label_depth = 0;
            cls.push_back(c);
            cb.try_table(ValType::empty, cls);
        }

        // pre 契约：参数可见、对象未构造（§2.1 pre 在函数体之前求值）
        for (auto c : contracts_of(info.decl, /*pre=*/true)) emit_contract_check(c);

        if (body != kNoNode) {
            if (want_value) {
                lower_block_value(body, ret_vt);
            } else if (sret_slot_ != kNoSlot) {
                lower_block_sret(body);
            } else {
                lower_block_stmts(body);
                // F22 多值返回：sema 保证所有路径都显式 return，但"if/else 两臂都
                // return"在 wasm 校验里合流后仍是**可达**的（校验器不跨控制流传播
                // 不可达性），函数 end 会要求栈上有 N 个结果。补一条 unreachable
                // 只是校验形状：正常路径早已 return，后面的 post/析构本来也不可达。
                if (is_multi) cb.unreachable();
            }
        } else if (want_value) {
            cb.i32_const(0);  // 空体 + 非 void：给一个确定值（sema 已报警）
        }
        // 隐式落到函数末尾的返回路径：post 在析构之前检查
        for (auto c : contracts_of(info.decl, /*pre=*/false)) {
            emit_contract_check(c);
        }
        // 尾部清理：隐式返回路径也要析构（栈上的返回值不受影响，析构是栈平衡的）
        emit_destroy_scopes_from(0);
        emit_frame_restore();

        if (protect) {
            // 正常路径：带返回值跳出 $done（跳过 handler）
            cb.br(static_cast<std::uint32_t>(level() - 1 - done_level));
            cb.end();  // try_table end
            cb.end();  // exnref block end → 栈上 exnref
            pop_ctrl();
            // 异常路径：本帧所有活跃对象逆序销毁，再把异常原样抛给调用者
            emit_destroy_all_slots();
            cb.throw_ref();
            cb.end();  // $done end
            pop_ctrl();
        }
        // §22.3.1 第 5 条 + F22：out / inout 的值是局部，等显式返回值已经落定
        // （保护块把它带出 $done / 非保护路径仍在栈上）之后再按结果序压栈。
        // 放在这里也保证 post(r) 的 local_tee 看到的是显式返回值。
        if (has_extra_results) emit_extra_results(info);
        cb.end();

        cb_ = nullptr;
        current_func_ = nullptr;
        cur_this_slot_ = kNoSlot;
        sret_slot_ = kNoSlot;
        g_lower_emit_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - t_profile1)
                .count());
        mb_.define_func(index, std::move(locals), std::move(cb).take());
        handle_locals_by_func_[index] = cur_handle_locals_;
        ++g_lower_func_count;
    }

    /// 对象存储落在阴影栈上：先把整块清零（成员默认值与"未写字段"的前提）。
    void emit_zero_init(const ObjSlot& o, std::uint32_t size) {
        std::uint32_t off = 0;
        while (size - off >= 8) {
            cb_->local_get(o.ptr_slot);
            cb_->i64_const(0);
            cb_->load(WOp::i64_store, 3, off);
            off += 8;
        }
        while (size - off >= 4) {
            cb_->local_get(o.ptr_slot);
            cb_->i32_const(0);
            cb_->load(WOp::i32_store, 2, off);
            off += 4;
        }
        while (off < size) {
            cb_->local_get(o.ptr_slot);
            cb_->i32_const(0);
            cb_->load(WOp::i32_store8, 0, off);
            ++off;
        }
    }

    /// 成员默认值（`tag: std::string = ""`）：零初始化之后逐个写入。
    void emit_member_defaults(const ObjSlot& o, const sema::TypeInfo* ti) {
        if (ti == nullptr) return;
        // §22：基类子对象在 offset 0，它的字段默认值也要写（旧实现只写派生自己的成员，
        // 基类字段永远是零——基类一旦带数据，继承出来的对象就是错的）。
        if (ti->base != sema::kNoType) {
            const auto* bti = type_info(ti->base);
            emit_member_defaults(o, bti);
            // §22：派生构造要先构造**基类子对象**——基类的构造函数（带参优先）在这里调用
            // （否则只写了字段默认值，构造函数里的逻辑全被跳过）。
            // 放在 emit_member_defaults 里是因为它是所有构造点（声明/临时/{} 初始化）的公共路径。
            if (bti != nullptr) {
                // `this: Base = (a, b)` 的实参：基类成员声明上挂着的 call 节点。
                NodeId base_call = kNoNode;
                for (auto d = ast_.node(ti->decl).first_child; d != kNoNode;
                     d = ast_.node(d).next_sibling) {
                    if (ast_.node(d).kind != NodeKind::decl) continue;
                    if (ast_.name_text(ast_.node(d).a) != "this") continue;
                    const auto init = ast_.node(d).first_child;
                    if (init != kNoNode && ast_.node(init).kind == NodeKind::call) {
                        base_call = init;
                    }
                    break;
                }
                if (base_call != kNoNode) {
                    const auto args = ast_.children(base_call);
                    const std::size_t argc = args.empty() ? 0 : args.size() - 1;
                    for (auto c : bti->ctors) {
                        if (ctor_params(c).size() != argc) continue;
                        auto f = func_index_.find(c);
                        if (f == func_index_.end()) continue;
                        cb_->local_get(o.ptr_slot);
                        const auto cps = ctor_params(c);
                        for (std::size_t i = 0; i < argc; ++i) {
                            const auto want =
                                sema::to_valtype(ast_.type(ast_.node(cps[i]).b));
                            const auto got = lower_expr(args[i + 1], want);
                            coerce(*cb_, got, want);
                        }
                        cb_->call(f->second);
                        break;
                    }
                } else {
                    for (auto c : bti->ctors) {
                        if (!ctor_params(c).empty()) continue;
                        if (auto f = func_index_.find(c); f != func_index_.end()) {
                            cb_->local_get(o.ptr_slot);
                            cb_->call(f->second);
                        }
                        break;
                    }
                }
            }
        }
        for (const auto& m : ti->members) {
            if (m.inherited) continue;  // 继承来的字段由上面的基类递归处理
            if (m.init == kNoNode) continue;
            if (ast_.name_text(m.name) == "this") continue;  // 基类子对象已递归处理
            const auto prim = ast_.type(m.type).prim;
            const auto want = sema::to_valtype(ast_.type(m.type));
            // `p: Point = ()` 是**默认构造**标记，不是表达式值（表达式位置的 `()` 只给出
            // 一个 0，把它当对象地址去读就是在读地址 0）。这种形态保持原样：成员由对象
            // 整体的零初始化清零，不套用 Point 自己的默认值（既有边界，见报告）。
            const bool default_ctor_init = ast_.node(m.init).kind == NodeKind::default_init;
            if (!default_ctor_init && member_default_needs_value_copy(m.type)) {
                // 值语义聚合（用户类型 / pair）：和局部声明 `g := expr` 走**同一条**
                // 值拷贝通道（emit_copy_value：用户拷贝构造优先、成员递归深拷贝）。
                // 按位 store 只在 1/2/4/8 字节上成立：16 字节的 `Point` 会被 i32.store 只写
                // 前 4 字节（`p: Point = Point()` 读到的是临时对象的地址残值）。
                const auto src = scratch_local(ValType::i32);
                if (src == kNoSlot) {
                    error(ErrCode::low_unsupported, m.init,
                          "内部错误：成员默认值的聚合拷贝需要 1 个临时局部，预扫描没算够");
                    return;
                }
                const PushAddr dst = [&] {
                    cb_->local_get(o.ptr_slot);
                    if (m.offset != 0) {
                        cb_->i32_const(static_cast<std::int32_t>(m.offset));
                        cb_->op(WOp::i32_add);
                    }
                };
                lower_value_as(m.init, m.type, ValType::i32);
                cb_->local_set(src);
                if (!emit_copy_value(dst, [&] { cb_->local_get(src); }, m.type, m.init)) {
                    return;
                }
                continue;
            }
            cb_->local_get(o.ptr_slot);
            // 「值 → 成员类型」走与调用点/赋值同一个转换通道：`o: std::optional<i64> = 5`
            // 之类的裸载荷必须在这里装箱（否则 5 会被当成箱句柄存进成员，
            // `has_value()` 读到 0 = 空箱）。非 optional 目标与原来的
            // `lower_expr + coerce` 完全等价。
            lower_value_as(m.init, m.type, want);
            cb_->load(store_op(m.size, prim), log2_align(m.size), m.offset);
        }
    }

    /// 成员默认值里要按"值"整拷贝的成员类型：用户值类型、pair。
    /// span / map / set / unique_ptr / lock 不在内——它们在成员的槽里本来就是句柄或
    /// 非拥有视图，原来的单格 store 就是它们的语义（改成深拷贝反而会改所有权）。
    /// vector 也不在内：表达式位置的容器字面量是"地址槽里的临时头、不登记析构"，
    /// 对它做深拷贝会把临时缓冲留在原地（既有缺陷，见本次报告的边界一节）。
    [[nodiscard]] auto member_default_needs_value_copy(TypeId t) const -> bool {
        const auto p = ast_.type(t).prim;
        if (p == Prim::pair_) return true;
        if (p != Prim::user) return false;
        const auto* ti = type_info(t);
        return ti != nullptr && !ti->is_managed;
    }

    /// 该类型值拷贝时是否会走到 emit_vector_clone_user（要用到 clone_slots_ 的 6 个槽）。
    [[nodiscard]] auto copy_needs_user_vector_clone(TypeId t, int depth = 0) const -> bool {
        if (depth > 8 || t == kInvalidType) return false;
        if (user_vector_clone_needed(t)) return true;
        if (ast_.type(t).prim == Prim::pair_) {
            for (auto a : ast_.type_args_at(ast_.type(t).args)) {
                if (copy_needs_user_vector_clone(a, depth + 1)) return true;
            }
            return false;
        }
        if (const auto* ti = type_info(t); ti != nullptr && !ti->is_managed) {
            for (const auto& m : ti->members) {
                if (copy_needs_user_vector_clone(m.type, depth + 1)) return true;
            }
        }
        return false;
    }

    /// 表达式位置的临时对象（`f(Box{...})`、`throw(ParseError{...})`）：
    /// 在帧内分配一块 scratch，生命周期按所在作用域（保守近似 C++ 的"全表达式结束"）。
    auto add_temp_slot(NodeId expr, TypeId type) -> std::uint32_t {
        if (auto it = temp_of_expr_.find(expr); it != temp_of_expr_.end()) return it->second;
        const auto base = static_cast<std::uint32_t>(current_func_->slot_types.size());
        ObjSlot o{};
        o.decl = expr;
        o.type = type;
        o.ptr_slot = next_local(base);
        o.live_local = next_local(base);
        const auto* ti = type_info(type);
        const auto prim = ast_.type(type).prim;
        // pair / vector / span 没有 TypeInfo：尺寸必须按类型自身布局算。
        // （pair 曾经落到 4 字节，宿主多返回值会写穿帧尾巴。）
        const auto size = ti != nullptr
                              ? ti->size
                              : (prim == Prim::pair_
                                     ? type_size(type)
                                     : ((prim == Prim::vector_ || prim == Prim::span_)
                                            ? kVectorBytes
                                            : 4u));
        const auto align = ti != nullptr
                               ? ti->align
                               : (prim == Prim::pair_ ? type_align(type) : 4u);
        frame_size_ = (frame_size_ + align - 1) / align * align;
        o.offset = frame_size_;
        frame_size_ += size;
        const auto idx = static_cast<std::uint32_t>(obj_slots_.size());
        obj_slots_.push_back(o);
        temp_of_expr_.emplace(expr, idx);
        return idx;
    }

    /// 把临时对象的地址算到它的 ptr 槽（序言在临时槽之前就发射完了，必须就地算）。
    void emit_temp_address(const ObjSlot& o) {
        cb_->local_get(fp_local_);
        cb_->i32_const(static_cast<std::int32_t>(o.offset));
        cb_->op(WOp::i32_add);
        cb_->local_set(o.ptr_slot);
    }

    /// 把成员访问的**接收者地址**压栈。`x.m` 就是对象地址；`p->m` 的槽里存的是
    /// unique_ptr 的指针格，先取出指针 —— 指针本身就是对象地址（§22 FEAT-VAL-005）。
    /// 发射一条契约检查：`if (!cond) { print msg; unreachable }`（§2.1）。
    /// 消息带 pre/post 与函数名，让陷阱输出可以定位到是哪条契约。
    void emit_contract_check(NodeId contract_node) {
        const auto& cn = ast_.node(contract_node);
        const bool is_pre = (cn.flags & 1u) != 0;
        auto cs = ast_.children(contract_node);
        const auto got = lower_expr(cs[0], ValType::i32);
        coerce(*cb_, got, ValType::i32);
        cb_->op(WOp::i32_eqz);
        cb_->if_(ValType::empty);
        push_ctrl();
        const auto fname = ast_.name_text(ast_.node(current_func_->decl).a);
        const auto msg = intern_string(is_pre ? std::string{"contract pre violated: "} +
                                                    std::string{fname}
                                              : std::string{"contract post violated: "} +
                                                    std::string{fname});
        cb_->i32_const(static_cast<std::int32_t>(msg));
        cb_->call(rt_index(abi::Rt::print_str));
        cb_->unreachable();
        cb_->end();
        pop_ctrl();
    }

    /// 当前函数的全部契约节点（pre/post 在 func_decl 的 children 里，顺序无关）。
    [[nodiscard]] auto contracts_of(NodeId fn, bool pre) const -> std::vector<NodeId> {
        std::vector<NodeId> out;
        for (auto c : ast_.children(fn)) {
            const auto& cn = ast_.node(c);
            if (cn.kind != NodeKind::contract) continue;
            if (((cn.flags & 1u) != 0) == pre) out.push_back(c);
        }
        return out;
    }

    /// 把 `xs[i]` 的元素地址压栈（含边界检查）：头地址与下标先落到 scratch，
    /// 越界按 §4.4.8 走 unreachable 陷阱。返回元素类型。
    /// addr_out != kNoSlot 时改为把元素地址存进该槽（栈上不留东西）——
    /// 赋值场景要复用同一个地址，又不想把 emit_index_addr 调用三次浪费 scratch。
    ///
    /// `recv`/`idx` 分开传：`s[i]` 与 `s.at(i)` 走同一条边界检查（span 与 vector
    /// 头布局一致：ptr@0 / len@4 / cap@8），只是诊断消息里的类型名不同。
    TypeId emit_index_addr_of(NodeId recv, NodeId idx, NodeId at,
                              std::uint32_t addr_out = kNoSlot) {
        const auto hd = scratch_local(ValType::i32);
        const auto ix = scratch_local(ValType::i32);
        if (hd == kNoSlot || ix == kNoSlot) {
            error(ErrCode::low_unsupported, at,
                  "内部错误：下标访问需要 2 个临时局部，预扫描没算够");
            return kInvalidType;
        }
        const bool is_span = ast_.type(ast_.node(recv).type).prim == Prim::span_;
        const auto got0 = lower_expr(recv, ValType::i32);
        coerce(*cb_, got0, ValType::i32);
        cb_->local_set(hd);
        const auto got1 = lower_expr(idx, ValType::i32);
        coerce(*cb_, got1, ValType::i32);
        cb_->local_set(ix);
        // if (ix >= len) —— 越界是陷阱，不是异常（§4.4.8）。
        // 先打印一句人话再 unreachable：光秃秃的 "执行到 unreachable" 在 CI 日志里
        // 和"指令预算耗尽"长得一模一样，定位要多花十分钟。
        cb_->local_get(ix);
        cb_->local_get(hd);
        cb_->load(WOp::i32_load, 2, kVecLenOff);
        cb_->op(WOp::i32_ge_u);
        cb_->if_(ValType::empty);
        push_ctrl();
        if (opt_.checked_bounds) {
            // §23.5：插桩模式显式抛 std::error（分类 "bounds"），脚本可 catch。
            // 码用 ScriptErrCode::bounds（稳定契约，见 cupel.core:types）；消息保持
            // v0.22 的原文，`catch(e: std::error) { e.message() }` 的输出不变。
            const auto msg = intern_string(
                is_span ? "span 下标越界（--checked-bounds 插桩，可被 catch(e: std::error) 捕获）"
                        : "vector 下标越界（--checked-bounds 插桩，可被 catch(e: std::error) 捕获）");
            const auto err_slot = scratch_local(ValType::i32);
            emit_error_object(err_slot, kNoNode, kNoNode, kNoNode,
                              static_cast<std::int64_t>(ScriptErrCode::bounds),
                              error_category_of(ScriptErrCode::bounds), msg);
            cb_->throw_(tag_for(error_type_id()));
        } else {
            emit_print_str(is_span ? "span 下标越界：越界即陷阱（§4.4.8），请先判断 size()\n"
                                   : "vector 下标越界：越界即陷阱（§4.4.8），请先判断 size()\n");
            cb_->unreachable();
        }
        cb_->end();
        pop_ctrl();
        // 元素地址 = ptr + ix * esize
        const auto elem = vector_elem(ast_.node(recv).type);
        const auto esize = vector_elem_size(elem);
        cb_->local_get(hd);
        cb_->load(WOp::i32_load, 2, kVecPtrOff);
        cb_->local_get(ix);
        cb_->i32_const(static_cast<std::int32_t>(esize));
        cb_->op(WOp::i32_mul);
        cb_->op(WOp::i32_add);
        if (addr_out != kNoSlot) {
            cb_->local_set(addr_out);
        }
        return elem;
    }

    TypeId emit_index_addr(NodeId index_node, std::uint32_t addr_out = kNoSlot) {
        auto cs = ast_.children(index_node);
        if (cs.size() < 2) {
            error(ErrCode::low_unsupported, index_node, "下标访问缺少操作数");
            return kInvalidType;
        }
        return emit_index_addr_of(cs[0], cs[1], index_node, addr_out);
    }

    void emit_receiver_addr(NodeId member_node) {
        // `x.m` 与 `p->m` 求值出的都是**对象地址**：unique_ptr 的 name 表达式
        // 已经把指针（= 对象地址）load 出来了，这里不需要再解引用第二次。
        const auto got = lower_expr(ast_.node(member_node).first_child, ValType::i32);
        coerce(*cb_, got, ValType::i32);
    }

    [[nodiscard]] auto member_of(TypeId t, std::uint32_t fname) const -> const sema::MemberLayout* {
        const auto* ti = type_info(t);
        if (ti == nullptr) return nullptr;
        for (const auto& m : ti->members) {
            if (m.name == fname) return &m;
        }
        return nullptr;
    }

    /// `std::make_unique<T>(args...)`：在宿主堆上就地构造 T，返回对象地址。
    /// 与"帧内临时对象"的唯一差别是地址来源（分配而不是帧偏移）。
    ///
    /// §22.1 账目分流（F22 剩余项）：`T` 是图类型 / 有用户析构 / 含图类型字段时，
    /// 对象属于**用户语义账** → `alloc_graph`（带对象头，计入 `graph_bytes`）；
    /// 否则是纯数据存储 → `alloc`（stdlib 存储账）。
    /// `alloc_graph` 的析构索引传 0：这个对象的清理终点是 `unique_ptr`（静态终点），
    /// GC 回收点不能再析构一次（§22.1 I1：一个对象只有一种清理机制）。
    void lower_make_unique(NodeId e, const Node& n, ValType& out_type) {
        const auto t = n.b;
        const auto* ti = type_info(t);
        const auto size = ti ? ti->size : 4u;
        auto args = ast_.children(e);
        const auto slot = scratch_local(ValType::i32);
        if (slot == kNoSlot) {
            error(ErrCode::low_unsupported, e,
                  "内部错误：make_unique 需要 1 个临时局部，预扫描没算够");
            cb_->i32_const(0);
            out_type = ValType::i32;
            return;
        }
        const bool user_account = make_unique_uses_graph(t);
        cb_->i32_const(static_cast<std::int32_t>(size));
        if (user_account) {
            cb_->i32_const(0);  // fin：unique_ptr 是唯一清理机制，GC 不再析构
            cb_->i32_const(static_cast<std::int32_t>(
                ast_.type(t).prim == Prim::user && is_managed(t) ? layout_id(t) : 0u));
            cb_->call(rt_index(abi::Rt::alloc_graph));
        } else {
            cb_->call(rt_index(abi::Rt::alloc));
        }
        cb_->local_set(slot);
        ObjSlot cell{};
        cell.ptr_slot = slot;
        emit_zero_init(cell, size);
        emit_set_vptr(t, slot);
        emit_member_defaults(cell, ti);
        if (ti != nullptr) {
            for (auto c : ti->ctors) {
                const auto params = ctor_params(c);
                if (params.size() != args.size()) continue;
                auto f = func_index_.find(c);
                if (f == func_index_.end()) break;
                cb_->local_get(slot);
                for (std::size_t i = 0; i < params.size(); ++i) {
                    const auto want = sema::to_valtype(ast_.type(ast_.node(params[i]).b));
                    lower_value_as(args[i], ast_.node(params[i]).b, want,
                                   ast_.node(params[i]).pass);
                }
                cb_->call(f->second);
                break;
            }
        }
        cb_->local_get(slot);
        out_type = ValType::i32;
    }

    void lower_brace_init(NodeId e, const Node& n, ValType& out_type) {
        const auto t = n.type;
        const auto oi = add_temp_slot(e, t);
        const ObjSlot o = obj_slots_[oi];  // 同上：后续 lower_expr 可能让 vector 扩容
        const auto* ti = type_info(t);
        // `std::error{ .code = ..., .category = ..., .message = ... }`（§10）：
        // 对象在宿主堆上，表达式值就是句柄（i32）——不在帧里造对象，所以
        // 越过作用域仍然有效。三个字段都可省（缺省 code=0 / category="user" / message=""），
        // 因此 `std::error{ .message = "m" }` 就是 v0.22 的 message-only 形态。
        if (ast_.type(t).prim == Prim::error_) {
            NodeId code = kNoNode;
            NodeId category = kNoNode;
            NodeId message = kNoNode;
            auto fields = ast_.children(e);
            for (std::size_t i = 1; i + 1 < fields.size(); i += 2) {
                const auto fname = ast_.name_text(ast_.node(fields[i]).a);
                if (fname == "code") {
                    code = fields[i + 1];
                } else if (fname == "category") {
                    category = fields[i + 1];
                } else if (fname == "message") {
                    message = fields[i + 1];
                }
            }
            emit_error_object(o.ptr_slot, code, category, message,
                              static_cast<std::int64_t>(ScriptErrCode::user),
                              error_category_of(ScriptErrCode::user), 0);
            out_type = ValType::i32;
            return;
        }
        emit_temp_address(o);
        cb_->i32_const(0);
        cb_->local_set(o.live_local);
        emit_zero_init(o, ti ? ti->size : 4u);
        emit_set_vptr(t, o.ptr_slot);
        emit_member_defaults(o, ti);
        // `T{}` / `T{...}`：零参构造存在就要调（@value 的 ctor 可能有可观测副作用，
        // 例如 §04 的构造计数）；没有零参构造时"零初始化 + 成员默认值"就是默认构造的结果。
        if (ti != nullptr) {
            for (auto c : ti->ctors) {
                if (!ctor_params(c).empty()) continue;
                if (auto f = func_index_.find(c); f != func_index_.end()) {
                    cb_->local_get(o.ptr_slot);
                    cb_->call(f->second);
                }
                break;
            }
        }
        auto cs = ast_.children(e);
        for (std::size_t i = 1; i + 1 < cs.size(); i += 2) {
            const auto* m = member_of(t, ast_.node(cs[i]).a);
            if (m == nullptr) continue;  // sema 已报错
            const auto prim = ast_.type(m->type).prim;
            const auto want = sema::to_valtype(ast_.type(m->type));
            // span 成员是 12 字节聚合头：按 store 只会写掉 ptr 一格（len 恒 0）。
            // 用 mem_copy 整块复制头，且不复制元素/不接管所有权。
            if (prim == Prim::span_) {
                cb_->local_get(o.ptr_slot);
                if (m->offset != 0) {
                    cb_->i32_const(static_cast<std::int32_t>(m->offset));
                    cb_->op(WOp::i32_add);
                }
                const auto got = lower_expr(cs[i + 1], ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->i32_const(static_cast<std::int32_t>(kVectorBytes));
                cb_->call(rt_index(abi::Rt::mem_copy));
                continue;
            }
            cb_->local_get(o.ptr_slot);
            lower_value_as(cs[i + 1], m->type, want);
            cb_->load(store_op(m->size, prim), log2_align(m->size), m->offset);
        }
        cb_->i32_const(1);
        cb_->local_set(o.live_local);
        scopes_.back().push_back(oi);
        cb_->local_get(o.ptr_slot);
        out_type = ValType::i32;
    }

    /// 对象声明 `g := Guard("x")`：分配（帧内偏移）→ 零初始化 + 默认成员值 → 构造 → 置活。
    void lower_object_decl(NodeId s, const Node& n) {
        auto it = obj_of_decl_.find(s);
        if (it == obj_of_decl_.end()) return;
        const auto oi = it->second;
        // 按值持有：lower_expr 可能为临时对象继续 push obj_slots_，引用会悬垂
        const ObjSlot o = obj_slots_[oi];
        NodeId init = n.first_child;

        if (o.is_managed) {
            // `@managed` 声明：初始化器求值出句柄（构造已经在 lower_call 里完成分配），
            // 槽里存句柄。出口只清零，不析构——对象交给 GC（§22.5）。
            const auto want = ValType::i32;
            if (init != kNoNode) {
                const auto got = lower_expr(init, want);
                coerce(*cb_, got, want);
            } else {
                cb_->i32_const(0);
            }
            cb_->local_set(o.ptr_slot);
            scopes_.back().push_back(oi);
            return;
        }

        if (o.is_host) {
            // std::unique_lock(m)：构造即加锁，作用域出口解锁（RAII 由宿主原语承担）
            if (init != kNoNode) {
                auto cs = ast_.children(init);
                const auto got = lower_expr(cs.size() > 1 ? cs[1] : kNoNode, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->local_set(o.ptr_slot);
                cb_->local_get(o.ptr_slot);
                cb_->call(rt_index(abi::Rt::mutex_lock));
            }
            cb_->i32_const(1);
            cb_->local_set(o.live_local);
            scopes_.back().push_back(oi);
            return;
        }

        if (o.is_ptr_object) {
            // `p: std::unique_ptr<T> = std::make_unique<T>(...)`：
            // 帧内一格存对象地址（0 = 空），作用域出口走虚析构把它删掉。
            emit_zero_init(o, 4);
            if (init != kNoNode) {
                cb_->local_get(o.ptr_slot);
                const auto got = lower_expr(init, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->load(WOp::i32_store, 2, 0);
            }
            cb_->i32_const(1);
            cb_->local_set(o.live_local);
            scopes_.back().push_back(oi);
            return;
        }

        // 公共构造路径：零初始化 → vptr/成员默认值 → 构造函数/初始化器。
        lower_object_construct(s, n, o);
        if (o.live_local != kNoSlot) {
            cb_->i32_const(1);
            cb_->local_set(o.live_local);
        }
        scopes_.back().push_back(oi);
    }

    /// 把对象 `n` 就地构造进 `o.ptr_slot` 指向的存储（零初始化 + 成员默认值 + 构造函数）。
    /// 调用方负责准备好 `o.ptr_slot`（帧偏移由序言算好；`static` 局部在 guard 的成功
    /// 分支里写入静态槽地址），以及生命周期标志/作用域登记。
    void lower_object_construct(NodeId s, const Node& n, const ObjSlot& o) {
        (void)s;  // 诊断定位走 n / init 的结点
        NodeId init = n.first_child;
        const auto* ti = type_info(o.type);
        const auto size = (o.is_vector || ast_.type(o.type).prim == Prim::span_)
                              ? kVectorBytes
                              : (ti ? ti->size : 4u);

        emit_zero_init(o, size);
        emit_set_vptr(o.type, o.ptr_slot);
        emit_member_defaults(o, ti);

        // 3) 构造函数
        if (init != kNoNode && ast_.node(init).kind == NodeKind::default_init) {
            // `x: T = ()`：有零参构造就调它，否则"零初始化 + 成员默认值"已经是默认构造的结果。
            if (ti != nullptr) {
                for (auto c : ti->ctors) {
                    if (!ctor_params(c).empty()) continue;
                    if (auto f = func_index_.find(c); f != func_index_.end()) {
                        cb_->local_get(o.ptr_slot);
                        cb_->call(f->second);
                    }
                    break;
                }
            }
        } else if (init != kNoNode && ast_.type(o.type).prim == Prim::span_ &&
                   ast_.type(ast_.node(init).type).prim == Prim::span_) {
            // span 的初始化只是复制 12 字节头（ptr,len,cap=0）：不复制元素、
            // 不接管所有权，所以源 vector 必须比视图活得久（由脚本负责）。
            cb_->local_get(o.ptr_slot);
            const auto got = lower_expr(init, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->i32_const(static_cast<std::int32_t>(kVectorBytes));
            cb_->call(rt_index(abi::Rt::mem_copy));
        } else if (init != kNoNode && ast_.node(init).kind == NodeKind::call) {
            auto cs = ast_.children(init);
            const auto sym = sema_.symbols[cs[0]];
            if (sym.kind == sema::SymKind::ctor) {
                if (sym.index != kNoNode) {
                    if (auto f = func_index_.find(sym.index); f != func_index_.end()) {
                        cb_->local_get(o.ptr_slot);
                        auto params = ctor_params(sym.index);
                        for (std::size_t i = 0; i + 1 < cs.size(); ++i) {
                            const auto want =
                                i < params.size() ? sema::to_valtype(ast_.type(ast_.node(params[i]).b))
                                                  : ValType::i32;
                            lower_value_as(cs[i + 1],
                                           i < params.size() ? ast_.node(params[i]).b
                                                             : kInvalidType,
                                           want,
                                           i < params.size() ? ast_.node(params[i]).pass
                                                             : Pass::in);
                        }
                        cb_->call(f->second);
                    }
                }
            } else if (sym.kind == sema::SymKind::host && host_pair_symbol(init) != nullptr) {
                // §9.4 多返回值：直接把 x 的存储当 `std::pair` 载体交给调用点，
                // 两个结果就地写进去 —— 没有临时 pair、没有第二次拷贝。
                (void)lower_call(init, ValType::i32, o.ptr_slot);
                cb_->op(WOp::drop);
            } else if (sym.kind == sema::SymKind::func && sret_funcs_.contains(sym.index)) {
                // 按值返回用户类型/vector 的普通函数：把 x 的存储直接当返回地址交给它，
                // 结果就地构造 —— 没有临时对象、没有搬移（NRVO，§22.4）。
                (void)lower_call(init, ValType::i32, o.ptr_slot);
                cb_->op(WOp::drop);
            } else if (sym.kind == sema::SymKind::builtin &&
                       (static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::str_split_ws ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::string_split ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::fs_read_dir ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::fs_read_lines ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::env_names ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::map_keys ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::map_values ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::set_values ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::net_resolve ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::net_poll ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::vector_take ||
                        static_cast<sema::Builtin>(sym.index) ==
                            sema::Builtin::vector_skip)) {
                // split 的结果是临时槽里的 12 字节头：整块拷进 words 的槽
                cb_->local_get(o.ptr_slot);
                (void)lower_expr(init, ValType::i32);
                cb_->i32_const(static_cast<std::int32_t>(kVectorBytes));
                cb_->call(rt_index(abi::Rt::mem_copy));
            } else {
                error(ErrCode::low_unsupported, init, "该初始化表达式在 v0.1 子集中尚未实现");
            }
        } else if (init != kNoNode && ast_.node(init).kind == NodeKind::vector_init) {
            emit_vector_init_at(o.ptr_slot, init);
        } else if (init != kNoNode && ast_.node(init).kind == NodeKind::brace_init) {
            // `x := T{ .f = v }`：先构造临时对象，再逐成员复制到 x 的存储
            const auto tmp_oi = add_temp_slot(init, ast_.node(init).type);
            const auto got = lower_expr(init, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->op(WOp::drop);  // 临时对象的地址（成员复制改用 src 槽）
            const auto src = obj_slots_[tmp_oi].ptr_slot;
            if (!emit_copy_value([&] { cb_->local_get(o.ptr_slot); },
                                 [&] { cb_->local_get(src); }, o.type, init)) {
                return;
            }
        } else if (init != kNoNode && ast_.node(init).kind == NodeKind::name &&
                   sema_.symbols[init].kind == sema::SymKind::local) {
            // `g := other`：值语义整体拷贝（§22.11）：容器成员递归深拷贝，
            // 不能按位搬——按位搬会让两个所有者共享同一元素缓冲（双析构）。
            const auto src = sema_.symbols[init].index;
            if (!emit_copy_value([&] { cb_->local_get(o.ptr_slot); },
                                 [&] { cb_->local_get(src); }, o.type, init)) {
                return;
            }
        } else if (init != kNoNode &&
                   (ti != nullptr || ast_.type(o.type).prim == Prim::pair_ ||
                    ast_.type(o.type).prim == Prim::vector_) &&
                   (ast_.node(init).kind == NodeKind::index ||
                    ast_.node(init).kind == NodeKind::member ||
                    ast_.type(ast_.node(init).type).prim == Prim::user ||
                    ast_.type(ast_.node(init).type).prim == Prim::pair_ ||
                    ast_.type(ast_.node(init).type).prim == Prim::vector_)) {
            // `c := vs[0]` / `c := p.inner` / `w := kv`：源表达式给的是**对象地址**
            // （聚合在表达式里就是地址），深拷贝到新对象的帧内存储。
            const auto got = lower_expr(init, ValType::i32);  // src
            coerce(*cb_, got, ValType::i32);
            const auto src = scratch_local(ValType::i32);
            if (src == kNoSlot) {
                error(ErrCode::low_unsupported, init,
                      "内部错误：聚合初始化拷贝需要 1 个临时局部，预扫描没算够");
                return;
            }
            cb_->local_set(src);
            if (!emit_copy_value([&] { cb_->local_get(o.ptr_slot); },
                                 [&] { cb_->local_get(src); }, o.type, init)) {
                return;
            }
        } else if (init != kNoNode) {
            error(ErrCode::low_unsupported, init, "该初始化表达式在 v0.1 子集中尚未实现");
        }
    }

    /// 按槽号找回对象槽（move 传参时要把源对象标记为"已移出"）。
    [[nodiscard]] auto find_obj_by_slot(std::uint32_t slot) -> ObjSlot* {
        for (auto& o : obj_slots_) {
            if (o.ptr_slot == slot) return &o;
        }
        return nullptr;
    }

    [[nodiscard]] auto ctor_params(NodeId fn) const -> std::vector<NodeId> {
        std::vector<NodeId> out;
        for (auto c : ast_.children(fn)) {
            if (ast_.node(c).kind != NodeKind::param) continue;
            if ((ast_.node(c).flags & kFlagThisParam) != 0) continue;
            out.push_back(c);
        }
        return out;
    }

    /// 以语句方式降级一个块（不产生值）。
    void lower_block_stmts(NodeId block) {
        scopes_.emplace_back();
        host_scopes_.emplace_back();
        for (auto c : ast_.children(block)) {
            if (lower_stmt(c)) break;  // 遇到 return/break/continue 后的代码是死代码
        }
        emit_destroy_scopes_from(scopes_.size() - 1);
        if (!host_scopes_.empty()) host_scopes_.pop_back();
            scopes_.pop_back();
    }

    /// 以值方式降级一个块：最后一条表达式语句的值即为块值。
    // —— 动态派发（§2.1 @interface / §8）——

    static void push_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
        out.push_back(static_cast<std::uint8_t>(v & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
        out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
    }

    [[nodiscard]] auto type_idx_of(TypeId t) const -> std::uint32_t {
        const auto r = ast_.type(t);
        if (r.prim != Prim::user) return sema::kNoType;
        return type_idx(t);
    }

    /// 静态类型是否多态（对象首格是 vptr）。只有多态静态类型（含指针/unique_ptr 的
    /// 目标类型）上的 `is` 才需要运行期比较；值语义类型之间的 `is` 是编译期可判定的，
    /// 不能去读首格——那其实是它的第一个字段。
    [[nodiscard]] auto is_polymorphic_type(TypeId t) const -> bool {
        if (t == TypeId{}) return false;
        const auto r = ast_.type(t);
        if (r.prim == Prim::pointer) return is_polymorphic_type(r.pointee);
        if (r.prim == Prim::unique_ptr_) {
            const auto args = ast_.type_args_at(r.args);
            return !args.empty() && is_polymorphic_type(args[0]);
        }
        if (r.prim != Prim::user) return false;
        const auto idx = type_idx_of(t);
        if (idx == sema::kNoType) return false;
        const auto& ti = sema_.types[idx];
        return ti.is_interface || ti.is_polymorphic || !ti.vtable.empty();
    }

    /// 方法声明若是某个 @interface 的虚函数，返回 (接口类型, 槽号)。
    [[nodiscard]] auto virtual_slot_of(NodeId decl)
        -> std::optional<std::pair<TypeId, std::uint32_t>> {
        for (std::uint32_t i = 0; i < sema_.types.size(); ++i) {
            const auto& ti = sema_.types[i];
            // §22：虚函数不只出现在 @interface 上——普通类也能声明 `virtual this`。
            if (!ti.is_interface && ti.virtuals.empty()) continue;
            for (std::size_t k = 0; k < ti.virtuals.size(); ++k) {
                if (ti.virtuals[k] != decl) continue;
                TypeRef u{};
                u.prim = Prim::user;
                u.pointee = ast_.node(ti.decl).a;
                return std::pair{ast_.add_type(u), static_cast<std::uint32_t>(k)};
            }
        }
        return std::nullopt;
    }

    /// 为没有手写析构的具体类型合成一个 `dtor(this)`：成员逆序析构 + 基类析构。
    /// 虚析构槽必须有真实函数可指（§22.7 通过基类指针销毁派生对象）。
    auto synth_member_dtor(std::uint32_t type_index) -> std::uint32_t {
        if (auto it = synth_dtor_.find(type_index); it != synth_dtor_.end()) return it->second;
        const auto idx = mb_.declare_func(cupel::wasm::FuncType{{ValType::i32}, {}});
        synth_dtor_[type_index] = idx;
        const auto& ti = sema_.types[type_index];
        CodeBuilder cb{};
        cb_ = &cb;
        for (auto it = ti.members.rbegin(); it != ti.members.rend(); ++it) {
            const auto off = it->offset;
            const auto mt = it->type;
            emit_destroy_value(mt, [&, off] {
                cb.local_get(0);
                cb.i32_const(static_cast<std::int32_t>(off));
                cb.op(WOp::i32_add);
            });
        }
        if (ti.base != sema::kNoType) {
            const auto bi = type_idx_of(ti.base);
            if (bi != sema::kNoType) {
                const auto& bt = sema_.types[bi];
                if (bt.dtor != kNoNode) {
                    if (auto f = func_index_.find(bt.dtor); f != func_index_.end()) {
                        cb.local_get(0);
                        cb.call(f->second);
                    }
                } else if (!bt.vtable.empty()) {
                    cb.local_get(0);
                    cb.call(synth_member_dtor(bi));
                }
            }
        }
        cb.end();
        cb_ = nullptr;
        mb_.define_func(idx, {}, std::move(cb).take());
        return idx;
    }

    /// 建表：所有"有基类"的具体类型各有一张方法表，槽位在编译期固定。
    /// 表内容写进数据段头部 ⇒ 构造函数可以直接 `i32.store(this, 常量地址)`。
    void build_vtables() {
        struct Entry {
            std::uint32_t type_index;
            std::uint32_t slot_base;
        };
        std::vector<Entry> entries;
        std::vector<std::uint32_t> slots;
        for (std::uint32_t i = 0; i < sema_.types.size(); ++i) {
            const auto& ti = sema_.types[i];
            if (ti.vtable.empty()) continue;
            entries.push_back(Entry{i, static_cast<std::uint32_t>(slots.size())});
            for (auto impl : ti.vtable) {
                if (impl == kNoNode) {
                    slots.push_back(synth_member_dtor(i));
                } else if (auto f = func_index_.find(impl); f != func_index_.end()) {
                    slots.push_back(f->second);
                } else {
                    slots.push_back(0);
                }
            }
        }
        // 表 0 恒为 vtable：即使没有虚函数也建一张空表，保证「表 1 = funcref」的编号稳定
        // （否则没有 @interface 的模块里 funcref 会变成表 0，装载时被当成 vtable）。
        (void)mb_.add_table(cupel::wasm::Table{cupel::wasm::ValType::funcref,
                                               static_cast<std::uint32_t>(slots.size()),
                                               static_cast<std::uint32_t>(slots.size())});
        if (!slots.empty()) {
            (void)mb_.add_elem(cupel::wasm::ElemSegment{0, 0, slots});
        }
        if (entries.empty()) return;  // table 0（vtable）
        for (const auto& e : entries) {
            vtable_addr_[e.type_index] = data_base_ + static_cast<std::uint32_t>(vt_blob_.size());
            for (std::size_t k = 0; k < sema_.types[e.type_index].vtable.size(); ++k) {
                push_le32(vt_blob_, e.slot_base + static_cast<std::uint32_t>(k));
            }
        }
        // 方法表要 4 字节对齐（字符串池紧跟其后）
        while (vt_blob_.size() % 4 != 0) vt_blob_.push_back(0);
    }

    /// 函数值（`(T) -> R`）的载体：**第二张** table，每个用户函数一槽。
    /// 槽 0 保留为空（`call_indirect` 到它会 trap）。elem 段用 `table_index = funcref_table_`。
    void build_funcref_table() {
        // 槽 0 保持**未初始化**（elem 段从偏移 1 开始）：call_indirect 到它会 trap，
        // 正好表示「空函数值」。若从 0 开始填，槽 0 会被当成「函数索引 0」，语义错误。
        std::vector<std::uint32_t> slots{};
        std::uint32_t slot = 1;
        (void)slot;
        for (const auto& info : sema_.funcs) {
            if (info.decl == kNoNode) continue;
            const auto f = func_index_.find(info.decl);
            if (f == func_index_.end()) continue;
            func_slot_[info.decl] = static_cast<std::uint32_t>(slots.size()) + 1u;  // 槽 0 留空
            slots.push_back(f->second);
        }
        if (slots.empty()) return;
        const auto total = static_cast<std::uint32_t>(slots.size()) + 1u;  // + 槽 0
        funcref_table_ = mb_.add_table(cupel::wasm::Table{cupel::wasm::ValType::funcref, total, total});
        (void)mb_.add_elem(cupel::wasm::ElemSegment{funcref_table_, 1, slots});
    }

    /// 对象构造完成后写 vptr（只有带基类、且方法表已建好的类型才有）。
    void emit_set_vptr(TypeId t, std::uint32_t addr_slot) {
        const auto ti_idx = type_idx_of(t);
        if (ti_idx == sema::kNoType) return;
        auto it = vtable_addr_.find(ti_idx);
        if (it == vtable_addr_.end()) return;
        cb_->local_get(addr_slot);
        cb_->i32_const(static_cast<std::int32_t>(it->second));
        cb_->load(WOp::i32_store, 2, 0);
    }

    /// 一个方法"在 wasm 里长什么样"（用于 call_indirect 的类型索引）：
    /// 第一个参数是 this（i32 地址），其余按形参，结果按返回类型。
    auto signature_type_index(NodeId decl) -> std::uint32_t {
        cupel::wasm::FuncType ft{};
        ft.params.push_back(ValType::i32);
        for (auto p : ctor_params(decl)) {
            ft.params.push_back(sema::to_valtype(ast_.type(ast_.node(p).b)));
        }
        const auto ret = ast_.node(decl).b;
        if (!is_void(ast_, ret)) ft.results.push_back(sema::to_valtype(ast_.type(ret)));
        return mb_.add_type(std::move(ft));
    }

    /// 函数类型的 wasm 签名索引：`args` 前 N-1 项是参数、末项是返回。
    auto funcref_sig_index(TypeId fn_type) -> std::uint32_t {
        cupel::wasm::FuncType ft{};
        const auto args = ast_.type_args_at(ast_.type(fn_type).args);
        if (!args.empty()) {
            for (std::size_t i = 0; i + 1 < args.size(); ++i) {
                ft.params.push_back(sema::to_valtype(ast_.type(args[i])));
            }
            if (!is_void(ast_, args.back())) {
                ft.results.push_back(sema::to_valtype(ast_.type(args.back())));
            }
        }
        return mb_.add_type(std::move(ft));
    }

    [[nodiscard]] auto sret_type_of(NodeId decl) const -> TypeId {
        auto it = sret_funcs_.find(decl);
        return it == sret_funcs_.end() ? kInvalidType : it->second;
    }

    /// 某个函数登记到的捕获表（§2.9；空/未知返回 nullptr）。
    [[nodiscard]] auto captures_of(NodeId decl) const -> const std::vector<sema::Capture>* {
        const auto it = func_info_.find(decl);
        return it == func_info_.end() ? nullptr : &it->second->captures;
    }

    /// 把 `e` 求值出的对象整体搬到调用者给的返回地址（sret，§15.4）。
    /// 用 mem_copy 而不是逐成员 load/store：成员可能含宿主句柄，按位搬与逐成员一样，
    /// 但一条调用比 N 条访存更短，且天然覆盖对齐填充。
    void emit_sret_store(NodeId e) {
        const auto* ti = type_info(current_return_);
        const auto prim = ast_.type(current_return_).prim;
        const auto size = ti ? ti->size
                             : (prim == Prim::pair_
                                    ? type_size(current_return_)
                                    : ((prim == Prim::vector_ || prim == Prim::span_)
                                           ? kVectorBytes
                                           : 4u));
        cb_->local_get(sret_slot_);
        const auto got = lower_expr(e, ValType::i32);
        coerce(*cb_, got, ValType::i32);
        cb_->i32_const(static_cast<std::int32_t>(size));
        cb_->call(rt_index(abi::Rt::mem_copy));
    }

    /// sret 函数的表达式体：最后一条表达式语句不是"留下一个值"，而是"写到目的地址"。
    void lower_block_sret(NodeId block) {
        auto stmts = ast_.children(block);
        if (stmts.empty()) return;
        scopes_.emplace_back();
        host_scopes_.emplace_back();
        const auto scope = scopes_.size() - 1;
        struct ScopeExit {
            Lowerer* self;
            std::size_t scope;
            ~ScopeExit() {
                self->emit_destroy_scopes_from(scope);
                if (!self->host_scopes_.empty()) self->host_scopes_.pop_back();
                self->scopes_.pop_back();
            }
        } exit_guard{this, scope};
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const bool is_last = (i + 1 == stmts.size());
            const auto s = stmts[i];
            if (is_last && ast_.node(s).kind == NodeKind::expr_stmt) {
                auto e = ast_.node(s).first_child;
                if (e != kNoNode) emit_sret_store(e);
                break;
            }
            if (lower_stmt(s)) break;
        }
    }

    void lower_block_value(NodeId block, ValType want) {
        auto stmts = ast_.children(block);
        if (stmts.empty()) {
            emit_default(want);
            return;
        }
        scopes_.emplace_back();
        host_scopes_.emplace_back();
        const auto scope = scopes_.size() - 1;
        struct ScopeExit {
            Lowerer* self;
            std::size_t scope;
            ~ScopeExit() {
                self->emit_destroy_scopes_from(scope);
                if (!self->host_scopes_.empty()) self->host_scopes_.pop_back();
                self->scopes_.pop_back();
            }
        } exit_guard{this, scope};
        bool emitted = false;
        for (std::size_t i = 0; i < stmts.size(); ++i) {
            const bool is_last = (i + 1 == stmts.size());
            const auto s = stmts[i];
            if (is_last) {
                if (ast_.node(s).kind == NodeKind::expr_stmt) {
                    auto e = ast_.node(s).first_child;
                    const auto got = lower_expr(e, want);
                    coerce(*cb_, got, want);
                    emitted = true;
                    break;
                }
                if (ast_.node(s).kind == NodeKind::if_expr) {
                    if (is_void(ast_, ast_.node(s).type)) {
                        (void)lower_stmt(s);
                        emit_default(want);
                        // 已经补过占位值：否则末尾的 !emitted 会再补一次（栈高 2）。
                        emitted = true;
                    } else {
                        (void)lower_expr(s, want);
                        emitted = true;
                    }
                    break;
                }
                if (lower_stmt(s)) {
                    emit_default(want);  // 以 return 结尾：本路径不可达，补一个值保证栈形状
                    emitted = true;
                    break;
                }
                continue;
            }
            if (lower_stmt(s)) break;
        }
        if (!emitted) emit_default(want);
    }

    /// 不可达路径上的占位值（wasm 校验要求块尾栈形状固定）。
    void emit_default(ValType t) {
        switch (t) {
            case ValType::i64: cb_->i64_const(0); break;
            case ValType::f32: cb_->f32_const(0.0f); break;
            case ValType::f64: cb_->f64_const(0.0); break;
            default: cb_->i32_const(0); break;
        }
    }

    /// `static x: T = <expr>` 的降级（C++11 magic statics，§22.3.1 第 6 条）。
    /// 形态：
    /// ```
    /// if (once_begin(guard)) {
    ///   block $done (empty)
    ///     block (result exnref)                  ;; catch_all_ref 的落点
    ///       try_table (catch_all_ref @0)
    ///         <求值初值>; global.set; once_end(guard); br $done
    ///       end
    ///     end                                    ;; 落点块：exnref 在栈上
    ///     once_abort(guard); throw_ref           ;; 初值失败：回滚到 0 再原样重抛
    ///   end
    /// }
    /// ```
    /// guard 的 0→1 比较交换、跨线程 do-await、完成通知都在运行时导入里完成；
    /// 已初始化时只剩一次 acquire load + 分支。
    /// **回滚块**（对齐 `__cxa_guard_abort`）：初值抛异常时 guard 不能停在 1，
    /// 否则后续进入者会一直等到 30s 兜底。运行时只做 1→0 的 CAS + 唤醒等待方，
    /// 下一次进入因此能重新抢到初始化权（CAS 0→1 只有一个赢家，不会并行重试）。
    ///
    /// **退出时的逆序析构**（§22.3.1 第 6 条后半句）：
    ///   - 标量/枚举/`std::string`：没有可观测的析构（字符串句柄指向 arena，运行时不回收），
    ///     不登记、不发码；
    ///   - **非托管用户类型**：静态对象槽 + guard 成功后 `static_register(槽地址, thunk)`，
    ///     `_start` 返回后由运行期按初始化顺序**逆序**调用（见 `Vm::finalize_statics`）。
    void lower_static_decl(NodeId s, const Node& n) {
        const auto sym = sema_.symbols[s];
        if (sym.index < static_obj_addr_.size() && static_obj_addr_[sym.index] != kNoSlot) {
            lower_static_object_decl(s, n, sym.index);
            return;
        }
        const auto gi = sym.index < user_globals_.size() ? user_globals_[sym.index] : kNoSlot;
        const auto guard = static_guard_index(sym.index);
        if (gi == kNoSlot || guard == kNoSlot) {
            error(ErrCode::low_unsupported, s,
                  "内部错误：static 局部缺少存储/guard 全局（sema 与 lower 不一致）");
            return;
        }
        const auto want = sema::to_valtype(ast_.type(n.b));
        cb_->i32_const(static_cast<std::int32_t>(guard));
        cb_->call(rt_index(abi::Rt::once_begin));
        cb_->if_(cupel::wasm::ValType::empty);
        // `if` 在 wasm 里也是标签：下面的 br 深度由 level() 推出来，必须把它算进
        // ctrl_，否则跳转深度会少一层（旧实现没跳转，所以没暴露）。
        push_ctrl();
        {
            const auto done_level = level();
            cb_->block(cupel::wasm::ValType::empty);
            push_ctrl();
            cb_->block(cupel::wasm::ValType::exnref);
            push_ctrl();
            std::vector<cupel::wasm::CatchClause> clauses(1);
            clauses[0].kind = cupel::wasm::CatchClause::Kind::catch_all_ref;
            clauses[0].label_depth = 0;  // 落到紧邻的 `block (result exnref)`
            cb_->try_table(cupel::wasm::ValType::empty, clauses);
            const auto init = n.first_child;
            if (init != kNoNode) {
                lower_value_as(init, n.b, want);
            } else {
                emit_default(want);
            }
            // 初值写进共享存储之后才置 guard = 2（release），等待方 acquire 后即可见。
            cb_->global_set(gi);
            cb_->i32_const(static_cast<std::int32_t>(guard));
            cb_->call(rt_index(abi::Rt::once_end));
            cb_->br(static_cast<std::uint32_t>(level() - 1 - done_level));
            cb_->end();  // try_table end（try_table 不占标签，ctrl_ 不变）
            cb_->end();  // 落点块 end → exnref 在栈上
            pop_ctrl();
            // 只有异常路径能到这里：回滚 guard（1→0 + 唤醒等待方），再原样重抛。
            // throw_ref 保持异常对象身份，外层 `catch(e: T)` 照常按 tag 匹配。
            cb_->i32_const(static_cast<std::int32_t>(guard));
            cb_->call(rt_index(abi::Rt::once_abort));
            cb_->throw_ref();
            cb_->end();  // $done end
            pop_ctrl();
        }
        cb_->end();  // if end
        pop_ctrl();
    }

    /// `static x: T = <init>`，`T` 是**非托管用户类型**（§22.3.1 第 6 条）。
    ///
    /// 与标量路径共用同一套 magic-static guard 控制流；差别全在"初值怎么写"和
    /// "成功后做什么"：
    /// ```
    /// if (once_begin(guard)) {
    ///   try {
    ///     ptr_slot = <静态槽常量地址>;
    ///     <零初始化 + vptr/成员默认值 + 构造函数>       ;; 就地构造，语义同局部对象
    ///     once_end(guard);                             ;; 初值成功
    ///     static_register(槽地址, 析构 thunk);          ;; 退出期 LIFO 登记
    ///     br $done
    ///   } catch { once_abort(guard); throw_ref }
    /// }
    /// ```
    /// 登记**只**发生在成功路径：trap/throw 掉进 catch 时 `once_abort` 把 guard 回滚，
    /// 对象未完成构造，退出期不应该也不允许析构它（"只销毁已成功初始化的那些"）。
    /// 槽地址是编译期常量（数据区 `kDataBase..data_base_`），跨线程共享同一份线性内存，
    /// 所以每个 static 只会登记一次（guard 的 CAS 0→1 只有一个赢家）。
    void lower_static_object_decl(NodeId s, const Node& n, std::uint32_t sema_gi) {
        const auto guard = static_guard_index(sema_gi);
        const auto addr = static_obj_addr_[sema_gi];
        const auto oi_it = obj_of_decl_.find(s);
        if (guard == kNoSlot || addr == kNoSlot || oi_it == obj_of_decl_.end()) {
            error(ErrCode::low_unsupported, s,
                  "内部错误：static 用户对象缺少 guard/静态槽/对象槽（sema 与 lower 不一致）");
            return;
        }
        const ObjSlot o = obj_slots_[oi_it->second];
        if (o.ptr_slot == kNoSlot) {
            error(ErrCode::low_unsupported, s,
                  "内部错误：static 用户对象缺少地址暂存局部（预扫描没算够）");
            return;
        }
        const auto dtor_fn = sema_gi < static_dtor_fn_.size() ? static_dtor_fn_[sema_gi] : kNoSlot;
        cb_->i32_const(static_cast<std::int32_t>(guard));
        cb_->call(rt_index(abi::Rt::once_begin));
        cb_->if_(cupel::wasm::ValType::empty);
        push_ctrl();
        {
            const auto done_level = level();
            cb_->block(cupel::wasm::ValType::empty);
            push_ctrl();
            cb_->block(cupel::wasm::ValType::exnref);
            push_ctrl();
            std::vector<cupel::wasm::CatchClause> clauses(1);
            clauses[0].kind = cupel::wasm::CatchClause::Kind::catch_all_ref;
            clauses[0].label_depth = 0;
            cb_->try_table(cupel::wasm::ValType::empty, clauses);
            // 对象本体在数据区静态槽里：把地址写进 ptr_slot，后续构造/成员默认值
            // /构造函数都按"对象地址"使用它（与局部对象同一条代码路径）。
            cb_->i32_const(static_cast<std::int32_t>(addr));
            cb_->local_set(o.ptr_slot);
            lower_object_construct(s, n, o);
            // 构造成功才置 guard = 2（release）：等待方 acquire 后能看到完整对象。
            cb_->i32_const(static_cast<std::int32_t>(guard));
            cb_->call(rt_index(abi::Rt::once_end));
            // 初始化成功之后才登记退出期析构（LIFO 顺序 = 初始化完成顺序）。
            if (dtor_fn != kNoSlot) {
                cb_->i32_const(static_cast<std::int32_t>(addr));
                cb_->i32_const(static_cast<std::int32_t>(dtor_fn));
                cb_->call(rt_index(abi::Rt::static_register));
            }
            cb_->br(static_cast<std::uint32_t>(level() - 1 - done_level));
            cb_->end();  // try_table end（try_table 不占标签，ctrl_ 不变）
            cb_->end();  // 落点块 end → exnref 在栈上
            pop_ctrl();
            cb_->i32_const(static_cast<std::int32_t>(guard));
            cb_->call(rt_index(abi::Rt::once_abort));
            cb_->throw_ref();
            cb_->end();  // $done end
            pop_ctrl();
        }
        cb_->end();  // if end
        pop_ctrl();
    }

    /// 返回 true 表示该语句是终结语句（return/break/continue）。
    auto lower_stmt(NodeId s) -> bool {
        const auto& n = ast_.node(s);
        // `static x: T = <expr>`：首次执行到该声明时求值一次初值并写进模块级全局。
        // guard 的 0→1 比较交换、跨线程 do-await、完成通知与失败回滚都在运行时导入里；
        // 这里发「if (once_begin(guard)) { [try_table: 求值; store; once_end(guard)]
        //         [catch: once_abort(guard); throw_ref] }」（见 lower_static_decl）。
        if (n.kind == NodeKind::decl && (n.flags & kFlagStatic) != 0) {
            lower_static_decl(s, n);
            return false;
        }
        switch (n.kind) {
            case NodeKind::throw_stmt: {
                auto e = n.first_child;
                if (e == kNoNode) {
                    error(ErrCode::low_unsupported, s, "throw 缺少异常对象");
                    return false;
                }
                const auto t = ast_.node(e).type;
                const auto vt = sema::to_valtype(ast_.type(t));
                if (ast_.type(t).prim == Prim::user) {
                    // 用户类型载荷按值装箱（§23.4 施工差异）：箱子留在堆上，
                    // 捕获方从箱里拷回自己的对象槽，tag 参数就是箱地址。
                    // §22.1 口径：这是**运行时内部表示对象**（异常载荷箱，脚本拿不到
                    // 它的地址），走 `alloc_runtime` 进第三本账 `runtime_bytes`。
                    const auto* ti = type_info(t);
                    const auto addr = scratch_local(ValType::i32);
                    const auto box = scratch_local(ValType::i32);
                    const auto got = lower_expr(e, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    if (addr != kNoSlot) cb_->local_set(addr);
                    cb_->i32_const(static_cast<std::int32_t>(ti ? ti->size : 4u));
                    cb_->call(rt_index(abi::Rt::alloc_runtime));
                    if (box != kNoSlot) cb_->local_set(box);
                    if (ti != nullptr && addr != kNoSlot) {
                        for (const auto& m : ti->members) {
                            const auto prim = ast_.type(m.type).prim;
                            cb_->local_get(box);
                            cb_->local_get(addr);
                            cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
                            cb_->load(store_op(m.size, prim), log2_align(m.size), m.offset);
                        }
                    }
                    cb_->local_get(box);
                } else {
                    const auto got = lower_expr(e, vt);
                    coerce(*cb_, got, vt);
                }
                cb_->throw_(tag_for(t));
                return true;  // throw 是终结语句：后面的代码不可达
            }
            case NodeKind::try_stmt:
                lower_try(s);
                return false;
            case NodeKind::decl: {
                if (needs_object_slot(n.b) || is_managed(n.b)) {
                    lower_object_decl(s, n);
                    return false;
                }
                const auto sym = sema_.symbols[s];
                auto init = n.first_child;
                const auto dty = ast_.type(n.b);
                if (init != kNoNode && dty.prim == Prim::optional_) {
                    const auto oa = ast_.type_args_at(dty.args);
                    const auto sp = ast_.type(ast_.node(init).type).prim;
                    // 载荷按元素真实宽度/位型装箱（不只是 i64/f64/string）。
                    // 同型 optional / 默认初始化 `()`/`{}` / optional<@managed> 不装箱：
                    // 前两者走下面的通用标量初值（0 或现成句柄），后者句柄本身即值。
                    if (oa.size() == 1 && is_optional_payload(ast_.type(oa[0]).prim) &&
                        is_optional_payload(sp)) {
                        emit_optional_store(init, oa[0]);
                        cb_->local_set(sym.index);
                        return false;
                    }
                }
                if (init != kNoNode && dty.prim == Prim::expected_) {
                    const auto et = ast_.type(ast_.node(init).type);
                    if (et.prim == Prim::expected_) {
                        (void)lower_expr(init, ValType::i32);
                    } else if (et.prim == Prim::unexpected_) {
                        emit_expected_box(false, et.pointee, init);
                    } else {
                        emit_expected_box(true, ast_.node(init).type, init);
                    }
                    cb_->local_set(sym.index);
                    return false;
                }
                if (init != kNoNode &&
                    (dty.prim == Prim::map_ || dty.prim == Prim::set_) &&
                    ast_.type(ast_.node(init).type).prim == dty.prim) {
                    const auto got = lower_expr(init, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(dty.prim == Prim::map_ ? abi::Rt::map_clone
                                                              : abi::Rt::set_clone));
                    cb_->local_set(sym.index);
                    return false;
                }
                if (init != kNoNode) {
                    const auto want = sema::to_valtype(ast_.type(n.b));
                    const auto got = lower_expr(init, want);
                    coerce(*cb_, got, want);
                } else {
                    emit_default(sema::to_valtype(ast_.type(n.b)));
                }
                cb_->local_set(sym.index);
                if (ast_.type(n.b).prim == Prim::host_object_ && !host_scopes_.empty()) {
                    const auto cls =
                        std::string{ast_.name_text(ast_.type(n.b).pointee)};
                    if (const auto it = sema_.host_release_refs.find(cls);
                        it != sema_.host_release_refs.end()) {
                        host_scopes_.back().push_back(HostHandle{sym.index, it->second});
                    }
                }
                return false;
            }
            case NodeKind::multi_decl: {
                // F22：`(q, r) := f(...);` —— 只调用一次，再按逆序把结果写进各局部。
                auto cs = ast_.children(s);
                if (cs.size() < 2) return false;
                const auto init = cs.back();
                const auto mt = ast_.type(ast_.node(init).type);
                if (mt.prim != Prim::multi_) return false;  // sema 已报错，不会走到这里
                const auto parts = ast_.type_args_at(mt.args);
                (void)lower_expr(init, ValType::empty);  // 结果按序留在栈上
                const auto n_names = cs.size() - 1;
                for (std::size_t i = parts.size(); i-- > 0;) {
                    if (i >= n_names) continue;  // sema 已报"名字个数不符"
                    cb_->local_set(sema_.symbols[cs[i]].index);
                }
                return false;
            }
            case NodeKind::return_stmt: {
                const auto rt = ast_.type(current_return_);
                if (rt.prim == Prim::multi_) {
                    // F22：把 N 个结果按声明顺序压栈，最后一个在栈顶（wasm 约定）。
                    // 单 child 是"转发另一个同形多值调用"，它自己会把 N 个结果压栈。
                    const auto parts = ast_.type_args_at(rt.args);
                    auto cs = ast_.children(s);
                    if (cs.size() == 1) {
                        (void)lower_expr(cs[0], ValType::empty);
                    } else {
                        for (std::size_t i = 0; i < cs.size() && i < parts.size(); ++i) {
                            const auto want = sema::to_valtype(ast_.type(parts[i]));
                            const auto got = lower_expr(cs[i], want);
                            coerce(*cb_, got, want);
                        }
                    }
                    for (auto c : contracts_of(current_func_->decl, /*pre=*/false)) {
                        emit_contract_check(c);
                    }
                    // 提前返回：作用域内的对象先析构，再恢复帧指针（§22.7 逆序销毁）。
                    // 结果值留在操作数栈上、位于这些调用的参数之下，return 时原样带走。
                    emit_destroy_scopes_from(0);
                    emit_frame_restore();
                    cb_->op(WOp::return_);
                    return true;
                }
                auto e = n.first_child;
                if (e != kNoNode) {
                    if (rt.prim == Prim::expected_) {
                        // 三条来源：T（成功值）/ std::unexpected(E)（失败值）/ 现成句柄（转发）
                        const auto et = ast_.type(ast_.node(e).type);
                        if (et.prim == Prim::expected_) {
                            (void)lower_expr(e, ValType::i32);
                        } else if (et.prim == Prim::unexpected_) {
                            emit_expected_box(false, et.pointee, e);
                        } else {
                            emit_expected_box(true, ast_.node(e).type, e);
                        }
                    } else if (rt.prim == Prim::optional_) {
                        // optional<T> 的返回值与声明/赋值走同一条装箱通路（按元素真实
                        // 宽度/位型）；同型 optional 句柄与 optional<@managed> 直接转发。
                        const auto oa = ast_.type_args_at(rt.args);
                        const auto et = ast_.type(ast_.node(e).type);
                        if (oa.size() == 1 && is_optional_payload(ast_.type(oa[0]).prim) &&
                            is_optional_payload(et.prim)) {
                            emit_optional_store(e, oa[0]);
                        } else {
                            const auto got = lower_expr(e, ValType::i32);
                            coerce(*cb_, got, ValType::i32);
                        }
                    } else if (sret_slot_ != kNoSlot) {
                        // 按值返回用户类型：把对象整体拷到调用者给的地址（§15.4）
                        emit_sret_store(e);
                    } else {
                        const auto want = sema::to_valtype(rt);
                        const auto got = lower_expr(e, want);
                        coerce(*cb_, got, want);
                    }
                }
                // post 契约在 return 路径上检查（§2.1：异常退出不查 post ——
                // 异常走 throw_ref 直接穿越，根本到不了这里）。
                // r 绑定：标量返回值 tee 进 r 的槽（值同时留在栈上给 return）；
                // sret 的 r 就是目的地址槽，对象已在 dst 构造完毕，无需写。
                for (auto c : contracts_of(current_func_->decl, /*pre=*/false)) {
                    if ((ast_.node(c).flags & 4u) != 0 && sret_slot_ == kNoSlot) {
                        cb_->local_tee(sema_.symbols[c].index);
                    }
                    emit_contract_check(c);
                }
                // 提前返回：作用域内的对象先析构，再恢复帧指针（§22.7 逆序销毁）
                // §22.3.1 第 5 条 + F22：out / inout 值在显式返回值之后压栈
                // （post 的 r tee 已做完）。
                if (!current_func_->out_params.empty() ||
                    !current_func_->inout_params.empty()) {
                    emit_extra_results(*current_func_);
                }
                emit_destroy_scopes_from(0);
                emit_frame_restore();
                cb_->op(WOp::return_);
                return true;
            }
            case NodeKind::expr_stmt: {
                auto e = n.first_child;
                if (e == kNoNode) return false;
                bool terminator = false;
                if (opt_.fold_constants && ast_.node(e).kind == NodeKind::call) {
                    const auto ccs = ast_.children(e);
                    if (!ccs.empty() &&
                        sema_.symbols[ccs[0]].kind == sema::SymKind::builtin &&
                        static_cast<sema::Builtin>(sema_.symbols[ccs[0]].index) ==
                            sema::Builtin::panic_fatal) {
                        terminator = true;
                    }
                }
                const auto t = ast_.node(e).type;
                if (is_void(ast_, t)) {
                    (void)lower_expr(e, ValType::empty);
                } else {
                    const auto got = lower_expr(e, sema::to_valtype(ast_.type(t)));
                    if (got != ValType::empty) cb_->op(WOp::drop);
                }
                return terminator;
            }
            case NodeKind::while_stmt: return lower_while(s);
            case NodeKind::for_range: return lower_for_range(s);
            case NodeKind::fiber_stmt: {
                auto cs = ast_.children(s);
                if (cs.empty()) return false;
                const auto call = cs[0];
                auto ccs = ast_.children(call);
                if (ast_.node(call).kind != NodeKind::call || ccs.empty()) {
                    error(ErrCode::low_unsupported, s, "fiber 的目标必须是具名函数调用");
                    return false;
                }
                const auto fsym = sema_.symbols[ccs[0]];
                auto fit = fsym.kind == sema::SymKind::func ? func_index_.find(fsym.index)
                                                            : func_index_.end();
                if (fit == func_index_.end()) {
                    error(ErrCode::low_unsupported, s, "fiber 的目标函数没有函数体");
                    return false;
                }
                const auto& ft = func_types_[fsym.index];
                if (const auto ci = func_info_.find(fsym.index);
                    ci != func_info_.end() &&
                    (!ci->second->out_params.empty() ||
                     !ci->second->inout_params.empty())) {
                    error(ErrCode::low_unsupported, s,
                          "fiber 的目标函数不能有标量 out/inout 参数"
                          "（新执行体没有调用方局部可写回）");
                    return false;
                }
                const auto nargs = static_cast<std::uint32_t>(ft.params.size());
                const auto fparams = ctor_params(fsym.index);
                const auto buf = scratch_local(ValType::i32);
                if (buf == kNoSlot) {
                    error(ErrCode::low_unsupported, s,
                          "内部错误：fiber 需要 1 个临时局部，预扫描没算够");
                    return false;
                }
                cb_->i32_const(static_cast<std::int32_t>(nargs * 8u));
                // §22.1 第三本账：实参缓冲交给 fiber_new 接手（脚本侧不持有地址），
                // 属运行时内部对象 ⇒ `alloc_runtime`，不落进容器存储账。
                cb_->call(rt_index(abi::Rt::alloc_runtime));
                cb_->local_set(buf);
                for (std::uint32_t i = 0; i < nargs; ++i) {
                    const auto arg = (i + 1 < ccs.size()) ? ccs[i + 1] : kNoNode;
                    cb_->local_get(buf);
                    lower_value_as(arg,
                                   i < fparams.size() ? ast_.node(fparams[i]).b
                                                      : kInvalidType,
                                   ft.params[i],
                                   i < fparams.size() ? ast_.node(fparams[i]).pass : Pass::in);
                    if (ft.params[i] == ValType::i32) {
                        cb_->op(WOp::i64_extend_i32_u);
                    }
                    cb_->load(WOp::i64_store, 3, i * 8u);
                }
                cb_->local_get(buf);
                cb_->i32_const(static_cast<std::int32_t>(fit->second));
                cb_->i32_const(static_cast<std::int32_t>(nargs));
                cb_->i32_const(0);  // fiber（非 thread）
                cb_->call(rt_index(abi::Rt::fiber_new));
                cb_->op(WOp::drop);
                return false;
            }
            case NodeKind::select_stmt: return lower_select(s);
            case NodeKind::inspect_stmt: return lower_inspect(s);
            case NodeKind::delete_stmt: {
                auto cs = ast_.children(s);
                if (cs.empty()) return false;
                const auto operand = cs[0];
                if (ast_.node(operand).kind != NodeKind::name) {
                    error(ErrCode::low_unsupported, operand, "delete 的操作数必须是变量");
                    return false;
                }
                const auto sym = sema_.symbols[operand];
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, operand, "delete 只支持局部 unique_ptr");
                    return false;
                }
                const auto t = ast_.node(operand).type;
                if (ast_.type(t).prim != Prim::unique_ptr_) return false;
                emit_delete_cell(t, [&] { cb_->local_get(sym.index); });
                return false;
            }
            case NodeKind::break_stmt: {
                const auto* target = resolve_loop_target(s, "break");
                if (target == nullptr) return false;
                emit_destroy_scopes_from(target->scope_depth);
                cb_->br(static_cast<std::uint32_t>(level() - 1 - target->exit_level));
                return true;
            }
            case NodeKind::continue_stmt: {
                const auto* target = resolve_loop_target(s, "continue");
                if (target == nullptr) return false;
                emit_destroy_scopes_from(target->scope_depth);
                cb_->br(static_cast<std::uint32_t>(level() - 1 - target->cont_level));
                return true;
            }
            case NodeKind::block: {
                lower_block_stmts(s);
                return false;
            }
            case NodeKind::unsafe_block: {
                for (auto c : ast_.children(s)) lower_block_stmts(c);
                return false;
            }
            case NodeKind::if_expr: {
                (void)lower_expr(s, ValType::empty);
                return false;
            }
            case NodeKind::func_decl: return false;  // 已在第一遍处理
            default: {
                const auto t = ast_.node(s).type;
                if (is_void(ast_, t)) {
                    (void)lower_expr(s, ValType::empty);
                } else {
                    (void)lower_expr(s, sema::to_valtype(ast_.type(t)));
                    cb_->op(WOp::drop);
                }
                return false;
            }
        }
    }

    // —— 异常（§23.4）——

    // checked-bounds 的异常载荷类型就是 `std::error` 的规范化 TypeId（见 error_type_id）。
    // 之所以不再"优先复用脚本里 catch 子句的类型 id"：`Ast::add_type` 对 TypeRef 去重，
    // 所以 `catch(e: std::error)`、`std::expected<T, std::error>` 与这里拿到的是**同一个**
    // TypeId，`tag_for` 自然一致；而"找第一个 catch"在多个 catch 块下会错配 tag。

    /// tag 按**源类型**分配（即使两种类型都映射到 i32，也必须是不同 tag，
    /// 否则 catch 无法区分异常种类）。
    auto tag_for(TypeId t) -> std::uint32_t {
        if (auto it = tag_index_.find(t); it != tag_index_.end()) return it->second;
        cupel::wasm::FuncType ft{};
        ft.params.push_back(sema::to_valtype(ast_.type(t)));
        const auto idx = mb_.add_tag(ft);
        tag_index_.emplace(t, idx);
        // §9.4：记下 `std::error` 的 tag 下标，随模块写进 `cupel.err` 自定义节。
        // 解释器拿到后就能把宿主 C++ 异常抛成脚本可 `catch(e: std::error)` 的对象。
        if (t == error_type_id()) error_tag_index_ = idx;
        return idx;
    }

    /// 异常携带的值类型（tag 的单个参数）。
    [[nodiscard]] auto payload_vt(TypeId t) const -> ValType {
        return sema::to_valtype(ast_.type(t));
    }

    /// 销毁**全部**对象槽（逆声明顺序）。用于函数级展开处理器：
    /// 编译期的 scopes_ 此时已经回退，只有运行期的 live 标志知道谁真的活着。
    void emit_destroy_all_slots() {
        for (auto it = obj_slots_.rbegin(); it != obj_slots_.rend(); ++it) emit_destroy_slot(*it);
    }

    /// 收集 AST 子树里"拥有对象槽"的声明（按遍历顺序 push，即构造顺序）。
    /// 嵌套函数体跳过：它们的槽属于各自那次 lower_function，不在本帧的 obj_slots_ 里。
    void collect_obj_slots_in(NodeId id, std::vector<std::uint32_t>& out) const {
        const auto it = obj_of_decl_.find(id);
        if (it != obj_of_decl_.end()) out.push_back(it->second);
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            if (ast_.node(c).kind == NodeKind::func_decl) continue;
            collect_obj_slots_in(c, out);
        }
    }

    /// `try { } catch(e: T) { } [catch(_) { }]` 的降级。
    /// 结构（每个 catch 一个 block 作为分支落点，最内层是 catch_all）：
    ///   block $done
    ///     block (result T_last) ... block (result T_0) [block]
    ///       try_table (catch $e0 @d0) ... [catch_all @0]
    ///         <try 体> ; br $done
    ///       end
    ///       <handler_0> ; br $done
    ///     end
    ///   end
    /// 把 catch 的载荷绑定到 `catch(e: T)` 的变量上。
    /// 标量直接落局部；用户类型从箱子逐成员拷回本地对象槽（§23.4 施工差异）。
    void bind_catch_var(NodeId clause, TypeId type, std::uint32_t payload_slot) {
        auto it = obj_of_decl_.find(clause);
        if (it == obj_of_decl_.end()) return;
        const ObjSlot o = obj_slots_[it->second];
        const auto* ti = type_info(type);
        if (ti == nullptr || payload_slot == kNoSlot) return;
        for (const auto& m : ti->members) {
            const auto prim = ast_.type(m.type).prim;
            cb_->local_get(o.ptr_slot);
            cb_->local_get(payload_slot);
            cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
            cb_->load(store_op(m.size, prim), log2_align(m.size), m.offset);
        }
        if (o.live_local != kNoSlot) {
            cb_->i32_const(1);
            cb_->local_set(o.live_local);
        }
        // 带清理责任的载荷类型：登记到当前作用域，退出时（恰好一次）析构
        if (ti->dtor != kNoNode) scopes_.back().push_back(it->second);
    }

    void lower_try(NodeId s) {
        auto cs = ast_.children(s);
        if (cs.empty()) return;
        const auto body = cs[0];
        // try 体里构造的对象在异常路径上没有作用域出口可走：分支直接落到 handler，
        // 所以要在**每个** handler 入口补一次逆序销毁。对象槽是 collect_frame_slots
        // 事先一次性分好的，降级过程中 obj_slots_ 不再增长，因此不能靠"区间"，
        // 必须按 AST 子树把归属本 try 体的槽挑出来。
        std::vector<std::uint32_t> owned;
        collect_obj_slots_in(body, owned);
        std::sort(owned.begin(), owned.end());

        struct Typed {
            NodeId clause;
            TypeId type;
        };
        std::vector<Typed> typed;
        NodeId catch_all = kNoNode;
        for (std::size_t i = 1; i < cs.size(); ++i) {
            const auto cl = cs[i];
            const auto& cn = ast_.node(cl);
            if ((cn.flags & kFlagCatchAll) != 0) {
                if (catch_all == kNoNode) catch_all = cl;
            } else {
                typed.push_back(Typed{cl, cn.b});
            }
        }
        const bool has_all = catch_all != kNoNode;
        const auto done_level = level();

        cb_->block(ValType::empty);
        push_ctrl();
        // 从外到内：typed 逆序，最内层是 catch_all
        for (auto i = typed.size(); i > 0; --i) {
            cb_->block(payload_vt(typed[i - 1].type));
            push_ctrl();
        }
        if (has_all) {
            cb_->block(ValType::empty);
            push_ctrl();
        }

        std::vector<cupel::wasm::CatchClause> clauses;
        clauses.reserve(typed.size() + (has_all ? 1 : 0));
        for (std::size_t i = 0; i < typed.size(); ++i) {
            cupel::wasm::CatchClause c{};
            c.kind = cupel::wasm::CatchClause::Kind::catch_;
            c.tag = tag_for(typed[i].type);
            c.label_depth = static_cast<std::uint32_t>(i + (has_all ? 1u : 0u));
            clauses.push_back(c);
        }
        if (has_all) {
            cupel::wasm::CatchClause c{};
            c.kind = cupel::wasm::CatchClause::Kind::catch_all;
            c.label_depth = 0;
            clauses.push_back(c);
        }
        cb_->try_table(ValType::empty, clauses);

        lower_block_stmts(body);
        const auto emit_try_body_cleanup = [this, &owned] {
            // 正常路径已经把 live 标志清了，这里对它们是空操作（emit_destroy_slot 有守卫）
            for (auto it = owned.rbegin(); it != owned.rend(); ++it) emit_destroy_slot(obj_slots_[*it]);
        };
        cb_->br(static_cast<std::uint32_t>(level() - 1 - done_level));
        cb_->end();  // try_table 的 end（try_table 不占标签，ctrl_ 不变）

        // 从内到外处理各 handler
        if (has_all) {
            cb_->end();
            pop_ctrl();
            emit_try_body_cleanup();
            auto inner = ast_.children(catch_all);
            if (!inner.empty()) lower_block_stmts(inner[0]);
            cb_->br(static_cast<std::uint32_t>(level() - 1 - done_level));
        }
        for (std::size_t i = 0; i < typed.size(); ++i) {
            cb_->end();
            pop_ctrl();
            emit_try_body_cleanup();
            // handler 自己也是一层作用域：catch 变量的清理责任在这里结束，
            // 不能挂到函数最外层——try 在循环里时每轮都会重新绑定同一个槽。
            scopes_.emplace_back();
        host_scopes_.emplace_back();
            // 载荷落栈：用户类型是箱地址（i32），先存进临时槽——既用于拷回对象槽，
            // 也让 rethrow() 能原样重抛同一个箱子（身份不变）。
            const auto vt = payload_vt(typed[i].type);
            std::uint32_t pay = kNoSlot;
            if (ast_.type(typed[i].type).prim == Prim::user) {
                pay = scratch_local(vt);
                if (pay != kNoSlot) cb_->local_set(pay);
                bind_catch_var(typed[i].clause, typed[i].type, pay);
            } else {
                pay = sema_.symbols[typed[i].clause].index;
                if (pay != kNoSlot) cb_->local_set(pay);
                else cb_->op(WOp::drop);
            }
            rethrow_stack_.push_back(RethrowInfo{pay, tag_for(typed[i].type)});
            auto inner = ast_.children(typed[i].clause);
            if (!inner.empty()) lower_block_stmts(inner[0]);
            rethrow_stack_.pop_back();
            emit_destroy_scopes_from(scopes_.size() - 1);
            if (!host_scopes_.empty()) host_scopes_.pop_back();
            scopes_.pop_back();
            cb_->br(static_cast<std::uint32_t>(level() - 1 - done_level));
        }

        cb_->end();
        pop_ctrl();
    }

    // —— 抛出性分析（§23.4：只给"有清理责任且可能抛"的函数加展开帧）——

    [[nodiscard]] auto has_throw(NodeId id) const -> bool {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto& n = ast_.node(c);
            if (n.kind == NodeKind::func_decl) continue;  // 嵌套函数内部不影响本函数
            if (n.kind == NodeKind::throw_stmt) return true;
            if (has_throw(c)) return true;
        }
        return false;
    }

    [[nodiscard]] auto calls_throwing(NodeId id) const -> bool {
        for (auto c = ast_.node(id).first_child; c != kNoNode; c = ast_.node(c).next_sibling) {
            const auto& n = ast_.node(c);
            if (n.kind == NodeKind::func_decl) continue;
            if (n.kind == NodeKind::call) {
                auto args = ast_.children(c);
                if (!args.empty()) {
                    const auto& callee = ast_.node(args[0]);
                    if (callee.kind == NodeKind::name || callee.kind == NodeKind::member) {
                        const auto sym = sema_.symbols[args[0]];
                        const bool is_fn = sym.kind == sema::SymKind::func ||
                                           sym.kind == sema::SymKind::ctor ||
                                           sym.kind == sema::SymKind::method;
                        if (is_fn && can_throw_.contains(sym.index)) return true;
                    }
                }
            }
            if (calls_throwing(c)) return true;
        }
        return false;
    }

    /// 固定点：自己 throw 或调用了会抛的函数 ⇒ 本函数可能让异常穿过。
    void compute_can_throw() {
        for (const auto& info : sema_.funcs) {
            if (has_throw(info.decl)) can_throw_.insert(info.decl);
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (const auto& info : sema_.funcs) {
                if (can_throw_.contains(info.decl)) continue;
                if (calls_throwing(info.decl)) {
                    can_throw_.insert(info.decl);
                    changed = true;
                }
            }
        }
    }

    /// `inspect (e) { is 模式 => 块 ... }`（§2.4）：按书写顺序取第一个匹配分支。
    /// v0.21 支持字面量模式与 `is _`；类型模式在 parser 就拒绝（登记 TODO）。
    auto lower_inspect(NodeId s) -> bool {
        auto cs = ast_.children(s);
        if (cs.size() < 2) return false;
        const auto subj_t = ast_.node(cs[0]).type;
        const auto vt = sema::to_valtype(ast_.type(subj_t));
        const auto tmp = scratch_local(vt);
        const auto matched = scratch_local(ValType::i32);
        if (tmp == kNoSlot || matched == kNoSlot) {
            error(ErrCode::low_unsupported, s,
                  "内部错误：inspect 需要 2 个临时局部，预扫描没算够");
            return false;
        }
        const auto got = lower_expr(cs[0], vt);
        coerce(*cb_, got, vt);
        cb_->local_set(tmp);
        cb_->i32_const(0);
        cb_->local_set(matched);

        NodeId catchall = kNoNode;
        std::vector<std::pair<NodeId, NodeId>> arms{};  // (模式字面量, 块)
        std::vector<std::pair<NodeId, TypeId>> runtime_types{};  // (块, 目标类型)
        for (std::size_t i = 1; i < cs.size(); ++i) {
            auto acs = ast_.children(cs[i]);
            if (acs.empty()) continue;
            const auto kind = static_cast<InspectPatternKind>(ast_.node(cs[i]).a);
            if (kind == InspectPatternKind::catchall) {
                catchall = acs.back();
                continue;
            }
            if (kind == InspectPatternKind::type) {
                const auto flags = ast_.node(cs[i]).flags;
                if ((flags & 1u) != 0) {  // 静态判定为真：等价总匹配
                    catchall = acs.back();
                    break;
                }
                if ((flags & 2u) != 0) {  // unique_ptr<@interface>：运行时 vptr 比较
                    runtime_types.emplace_back(acs.back(), ast_.node(cs[i]).b);
                }
                continue;  // 静态为假：整支跳过
            }
            if (kind == InspectPatternKind::literal && acs.size() >= 2) {
                arms.emplace_back(acs[0], acs.back());
            }
        }

        const auto push_match = [&](NodeId pat) {
            // !matched && (tmp == pat)
            cb_->local_get(matched);
            cb_->op(WOp::i32_eqz);
            cb_->local_get(tmp);
            const auto pt = lower_expr(pat, vt);
            coerce(*cb_, pt, vt);
            if (ast_.type(ast_.node(pat).type).prim == Prim::string_) {
                cb_->call(rt_index(abi::Rt::str_eq));
            } else if (vt == ValType::i64) {
                cb_->op(WOp::i64_eq);
            } else if (vt == ValType::f64) {
                cb_->op(WOp::f64_eq);
            } else {
                cb_->op(WOp::i32_eq);
            }
            cb_->op(WOp::i32_and);
        };

        for (const auto& [pat, body] : arms) {
            push_match(pat);
            cb_->if_(ValType::empty);
            push_ctrl();
            cb_->i32_const(1);
            cb_->local_set(matched);
            (void)lower_stmt(body);
            cb_->end();
            pop_ctrl();
        }
        for (const auto& [body, ty] : runtime_types) {
            // 对象地址 = load(tmp)（unique_ptr 的指针格），vptr = 对象首格
            const auto tt = ast_.type(ty);
            std::uint32_t tidx = 0xFFFF'FFFFu;
            if (tt.prim == Prim::user) {
                for (std::uint32_t k = 0; k < sema_.types.size(); ++k) {
                    if (sema_.types[k].name == tt.pointee) {
                        tidx = k;
                        break;
                    }
                }
            }
            const auto vit = vtable_addr_.find(tidx);
            if (vit == vtable_addr_.end()) continue;  // 没有方法表：静态不可能匹配
            cb_->local_get(matched);
            cb_->op(WOp::i32_eqz);
            cb_->local_get(tmp);
            // lower_expr 对 unique_ptr 已给出对象地址（与 is_expr 的运行时判断一致），
            // 这里只需再解一次拿到对象首格的 vptr。
            cb_->load(WOp::i32_load, 2, 0);
            cb_->i32_const(static_cast<std::int32_t>(vit->second));
            cb_->op(WOp::i32_eq);
            cb_->op(WOp::i32_and);
            cb_->if_(ValType::empty);
            push_ctrl();
            cb_->i32_const(1);
            cb_->local_set(matched);
            (void)lower_stmt(body);
            cb_->end();
            pop_ctrl();
        }
        if (catchall != kNoNode) {
            cb_->local_get(matched);
            cb_->op(WOp::i32_eqz);
            cb_->if_(ValType::empty);
            push_ctrl();
            (void)lower_stmt(catchall);
            cb_->end();
            pop_ctrl();
        }
        return false;
    }

    /// `select { case ... }`（§6.3）：**按书写顺序取第一个就绪分支**。
    /// v0.3 的执行体是确定性顺序调度，随机就绪选择只会让输出不可复现；
    /// 真调度器下的随机化随 §6.6 交付。default 一律放到最后发射——
    /// 写在第几行都不改变"仅当所有分支都不就绪时才走"的语义。
    auto lower_select(NodeId s) -> bool {
        auto cases = ast_.children(s);
        if (cases.empty()) return false;
        const auto exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        bool has_default = false;
        NodeId default_block = kNoNode;
        std::vector<std::pair<NodeId, std::uint32_t>> branches{};
        // 第一遍：通道表达式只求值一次，存到每分支的 scratch 槽。
        for (auto c : cases) {
            auto ccs = ast_.children(c);
            const auto kind = static_cast<SelectCaseKind>(ast_.node(c).a);
            if (kind == SelectCaseKind::default_) {
                has_default = true;
                default_block = ccs.empty() ? kNoNode : ccs.back();
                continue;
            }
            const auto ch = scratch_local(ValType::i32);
            if (ch == kNoSlot) {
                error(ErrCode::low_unsupported, c,
                      "内部错误：select 每个分支需要 1 个临时局部，预扫描没算够");
                break;
            }
            const auto chan_index =
                (kind == SelectCaseKind::recv && ccs.size() >= 3) ? 1u : 0u;
            const auto got = lower_expr(ccs[chan_index], ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(ch);
            branches.push_back({c, ch});
        }
        // 无 default：先把所有 case 打包给 select_wait；无就绪且无其它可运行执行体 → trap。
        if (!has_default && !branches.empty()) {
            const auto sel = scratch_local(ValType::i32);
            if (sel == kNoSlot) {
                error(ErrCode::low_unsupported, s,
                      "内部错误：select 需要 1 个缓冲临时局部，预扫描没算够");
            } else {
                cb_->i32_const(static_cast<std::int32_t>(branches.size() * 8u));
                // §22.1 第三本账：select 的等待表只交给 select_wait 读，脚本侧不持有
                // 地址 ⇒ 运行时内部对象，走 `alloc_runtime`。
                cb_->call(rt_index(abi::Rt::alloc_runtime));
                cb_->local_set(sel);
                for (std::size_t j = 0; j < branches.size(); ++j) {
                    const auto c = branches[j].first;
                    const auto kind = static_cast<SelectCaseKind>(ast_.node(c).a);
                    cb_->local_get(sel);
                    cb_->local_get(branches[j].second);
                    cb_->load(WOp::i32_store, 2, static_cast<std::uint32_t>(j * 8u));
                    cb_->local_get(sel);
                    cb_->i32_const(kind == SelectCaseKind::send ? 1 : 0);
                    cb_->load(WOp::i32_store, 2, static_cast<std::uint32_t>(j * 8u + 4u));
                }
                cb_->local_get(sel);
                cb_->i32_const(static_cast<std::int32_t>(branches.size()));
                cb_->call(rt_index(abi::Rt::select_wait));
                cb_->op(WOp::i32_eqz);   // 0 = 就绪
                cb_->if_(ValType::empty);  // 就绪分支：什么都不做
                push_ctrl();
                cb_->else_();
                emit_print_str(
                    "select: 所有分支都不可就绪，且没有可运行执行体（§6.3）\n");
                cb_->i32_const(1);
                cb_->call(rt_index(abi::Rt::trap));
                cb_->end();
                pop_ctrl();
            }
        }
        // 第二遍：按书写顺序取第一个就绪分支。
        for (const auto& [c, ch] : branches) {
            auto ccs = ast_.children(c);
            const auto kind = static_cast<SelectCaseKind>(ast_.node(c).a);
            cb_->local_get(ch);
            cb_->call(rt_index(kind == SelectCaseKind::send ? abi::Rt::chan_writable
                                                            : abi::Rt::chan_ready));
            cb_->if_(ValType::empty);
            push_ctrl();
            cb_->local_get(ch);
            if (kind == SelectCaseKind::send) {
                const auto v = lower_expr(ccs[1], ValType::i64);
                coerce(*cb_, v, ValType::i64);
                cb_->call(rt_index(abi::Rt::chan_send));
            } else if (kind == SelectCaseKind::recv) {
                cb_->call(rt_index(abi::Rt::chan_recv));
                coerce(*cb_, ValType::i64,
                       sema::to_valtype(ast_.type(ast_.node(ccs[0]).type)));
                cb_->local_set(sema_.symbols[ccs[0]].index);
            } else {
                cb_->call(rt_index(abi::Rt::chan_recv));
                cb_->op(WOp::drop);
            }
            lower_block_stmts(ccs.back());
            cb_->br(static_cast<std::uint32_t>(level() - 1 - exit_level));
            cb_->end();
            pop_ctrl();
        }
        if (has_default) {
            lower_block_stmts(default_block);
        } else if (branches.empty()) {
            emit_print_str("select: 没有任何分支\n");
            cb_->i32_const(1);
            cb_->call(rt_index(abi::Rt::trap));
        }
        cb_->end();
        pop_ctrl();
        return false;
    }

    /// 循环上下文：break/continue 的跳转目标与清理边界。
    struct LoopCtx {
        int exit_level{};
        int cont_level{};
        std::size_t scope_depth{};  // 进入循环时的作用域深度（break/continue 的清理边界）
        std::uint32_t label{kNoNode};  // `outer: while ...` 的标签名（interned），无标签 = kNoNode
    };

    /// 循环节点的标签（无标签返回 kNoNode）。
    [[nodiscard]] auto loop_label(NodeId s) const -> std::uint32_t {
        return (ast_.node(s).flags & kFlagHasLabel) != 0 ? ast_.node(s).a : kNoNode;
    }

    /// break/continue 的目标循环：带标签找最近同名标签，否则取最内层。
    /// 返回 nullptr 表示已报错（不在循环内 / 标签不存在），调用方直接返回 false。
    auto resolve_loop_target(NodeId s, std::string_view what) -> const LoopCtx* {
        if ((ast_.node(s).flags & kFlagHasLabel) != 0) {
            const auto name = ast_.node(s).a;
            for (auto it = loop_stack_.rbegin(); it != loop_stack_.rend(); ++it) {
                if (it->label == name) return &*it;
            }
            error(ErrCode::low_unsupported, s,
                  std::format("{} 的目标标签 '{}' 不在任何外层循环上", what,
                              ast_.name_text(name)));
            return nullptr;
        }
        if (loop_stack_.empty()) {
            error(ErrCode::low_unsupported, s, std::format("{} 不在循环内", what));
            return nullptr;
        }
        return &loop_stack_.back();
    }

    auto lower_while(NodeId s) -> bool {
        auto cs = ast_.children(s);
        if (cs.size() < 2) return false;
        // `--opt`：`while false` 整段不生成。
        if (opt_.fold_constants && ast_.node(cs[0]).kind == NodeKind::bool_lit &&
            ast_.node(cs[0]).a == 0) {
            return false;
        }
        const auto exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const auto loop_level = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        loop_stack_.push_back(LoopCtx{exit_level, loop_level, scopes_.size(), loop_label(s)});

        const auto got = lower_expr(cs[0], ValType::i32);
        coerce(*cb_, got, ValType::i32);
        cb_->op(WOp::i32_eqz);
        cb_->br_if(1);  // 条件为假 → 跳出 block

        lower_block_stmts(cs[1]);
        cb_->br(0);  // 回边

        cb_->end();
        pop_ctrl();
        cb_->end();
        pop_ctrl();
        loop_stack_.pop_back();
        return false;
    }

    /// `for xs do (i) { ... }` —— 对 `std::vector<T>` 的计数循环：
    /// 循环变量是**元素的引用**（每轮把元素地址写进它的槽），不参与析构；
    /// 容器在整个循环期间不会被改动，所以下标法安全且不依赖迭代器失效规则。
    auto lower_for_range(NodeId s) -> bool {
        auto cs = ast_.children(s);
        if (cs.size() < 3) return false;
        const bool int_range = ast_.node(cs[0]).kind == NodeKind::range_expr;
        const bool chan_range = (ast_.node(s).flags & kFlagChanRange) != 0;
        const bool map_range = ast_.node(s).b == 1;
        const bool set_range = ast_.node(s).b == 2;
        std::int32_t esize = 4;
        TypeId elem = kInvalidType;
        TypeId vec_type = kInvalidType;
        auto rs = ast_.children(cs[0]);
        const NodeId end_expr = int_range ? rs[1] : kNoNode;
        if (!int_range && !chan_range && !map_range && !set_range) {
            vec_type = ast_.node(cs[0]).type;
            elem = vector_elem(vec_type);
            esize = static_cast<std::int32_t>(vector_elem_size(elem));
        } else if (chan_range) {
            const auto ct = ast_.type(ast_.node(cs[0]).type);
            const auto cargs = ast_.type_args_at(ct.args);
            if (!cargs.empty()) elem = cargs[0];
        }
        const auto va = scratch_local(ValType::i32);  // 容器地址 / 整数范围的终点
        const auto iv = scratch_local(ValType::i32);
        if (va == kNoSlot || iv == kNoSlot) {
            error(ErrCode::low_unsupported, s,
                  "内部错误：for 循环需要 2 个临时局部，预扫描没算够");
            return false;
        }
        const auto sym = sema_.symbols[cs[1]];
        if (sym.kind != sema::SymKind::local) {
            error(ErrCode::low_unsupported, cs[1], "for 的循环变量不是局部变量");
            return false;
        }
        if (int_range) {
            // 终点只求值一次（可能带副作用，如 `0 ..< f()`）
            const auto got = lower_expr(end_expr, sema::to_valtype(ast_.type(ast_.node(cs[1]).type)));
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(va);
            // 闭区间 `a ..= b` 把排他上界加一，循环其余部分与 `..<` 完全共用。
            if ((ast_.node(cs[0]).flags & kFlagRangeInclusive) != 0) {
                cb_->local_get(va);
                cb_->i32_const(1);
                cb_->op(WOp::i32_add);
                cb_->local_set(va);
            }
            // 起点也要求值：`for 1 ..< 6` 从 1 开始，不能把下标写死成 0
            const auto sgot = lower_expr(rs[0], ValType::i32);
            coerce(*cb_, sgot, ValType::i32);
            cb_->local_set(iv);
        } else if (chan_range) {
            // 通道句柄只求值一次（`for f() do` 不该每轮取一条新通道）
            const auto got = lower_expr(cs[0], ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(va);
            cb_->i32_const(0);
            cb_->local_set(iv);  // 通道循环没有下标，这格空着（保持两格布局统一）
        } else if (map_range) {
            // map 句柄只求值一次；下标从 0 走到 size-1
            const auto got = lower_expr(cs[0], ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(va);
            cb_->i32_const(0);
            cb_->local_set(iv);
        } else if (set_range) {
            // set 句柄只求值一次；下标从 0 走到 size-1
            const auto got = lower_expr(cs[0], ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(va);
            cb_->i32_const(0);
            cb_->local_set(iv);
        } else {
            // 容器 {ptr,len,cap} 的地址
            const auto got = lower_expr(cs[0], ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(va);
            cb_->i32_const(0);
            cb_->local_set(iv);
        }

        const auto exit_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        const auto loop_level = level();
        cb_->loop(ValType::empty);
        push_ctrl();
        // `continue` 不能直接跳到 loop 头：自增在体之后，跳过头等于跳过自增
        // （`for 0 ..< 6` 里一句 continue 就会原地死循环）。所以在体外再套一层
        // block，continue 落到它的出口——出口之后紧挨着的就是自增。
        const auto cont_level = level();
        cb_->block(ValType::empty);
        push_ctrl();
        loop_stack_.push_back(LoopCtx{exit_level, cont_level, scopes_.size(), loop_label(s)});

        // 出口条件：整数范围是 va 里存的终点值本身，
        // 容器是 va 指向的头里的 len，通道是"已关闭且缓冲已空"
        if (chan_range) {
            cb_->local_get(va);
            cb_->call(rt_index(abi::Rt::chan_done));
            cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit_level));
        } else {
            cb_->local_get(iv);
            if (int_range) {
                cb_->local_get(va);
            } else if (map_range) {
                cb_->local_get(va);
                cb_->call(rt_index(abi::Rt::map_size));
            } else if (set_range) {
                cb_->local_get(va);
                cb_->call(rt_index(abi::Rt::set_size));
            } else {
                cb_->local_get(va);
                cb_->load(WOp::i32_load, 2, kVecLenOff);
            }
            cb_->op(WOp::i32_ge_s);
            cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit_level));
        }

        if (chan_range) {
            // 循环变量 = 收到的值（元素宽度统一按 8 字节槽收，再收窄到变量槽）
            cb_->local_get(va);
            cb_->call(rt_index(abi::Rt::chan_recv));
            const auto vvt = sema::to_valtype(ast_.type(ast_.node(cs[1]).type));
            coerce(*cb_, ValType::i64, vvt);
            cb_->local_set(sym.index);
        } else if (int_range) {
            // 循环变量是**下标的拷贝**（标量值语义，不是引用）。
            // 下标本身永远是 i32；变量槽可能是 i64（`for 0 ..< n` 里 n 是 i64），
            // 此时要显式扩展，否则槽类型校验当场抓住。
            cb_->local_get(iv);
            if (sema::to_valtype(ast_.type(ast_.node(cs[1]).type)) == ValType::i64) {
                cb_->op(WOp::i64_extend_i32_s);
            }
            cb_->local_set(sym.index);
        } else if (set_range) {
            cb_->local_get(va);
            cb_->local_get(iv);
            cb_->call(rt_index(abi::Rt::set_value_at));
            // f64 元素以位型存放（见 lower_set_elem）：迭代时按位型还原回 f64。
            const auto selem = sema::to_valtype(ast_.type(ast_.node(cs[1]).type));
            if (selem == ValType::f64) {
                cb_->op(WOp::f64_reinterpret_i64);
            } else if (selem == ValType::i32) {
                // bool 元素：集合按 8 字节存 0/1，循环变量是 i32 槽。
                cb_->op(WOp::i32_wrap_i64);
            }
            cb_->local_set(sym.index);
        } else if (map_range) {
            // 循环变量是一份 pair 快照：key 写偏移 0，value 写第二字段偏移；
            // 变量槽里放的是这块快照的地址（pair 是聚合，表达式里就是地址）。
            const auto* o = find_obj_by_slot(sym.index);
            if (o == nullptr) {
                error(ErrCode::low_unsupported, cs[1],
                      "内部错误：map 迭代缺少 pair 快照槽");
                return false;
            }
            const auto pair_t = ast_.node(cs[1]).type;
            const auto off1 = pair_second_offset(pair_t);
            const auto args = ast_.type_args_at(ast_.type(pair_t).args);
            const auto vprim = args.size() == 2 ? ast_.type(args[1]).prim : Prim::int64;
            const auto vsize = static_cast<std::uint32_t>(type_size(args.size() == 2 ? args[1]
                                                                                   : kInvalidType));
            const auto kprim = args.size() == 2 ? ast_.type(args[0]).prim : Prim::string_;
            cb_->local_get(o->ptr_slot);
            cb_->local_get(va);
            cb_->local_get(iv);
            cb_->call(rt_index(abi::Rt::map_key_at));
            if (kprim == Prim::int64) {
                cb_->call(rt_index(abi::Rt::str_to_i64));
                cb_->load(WOp::i64_store, 3, 0);
            } else if (kprim == Prim::float64) {
                // f64 键以格式化文本存表：迭代时解析回 f64 再按 8 字节写入 pair 字段。
                cb_->call(rt_index(abi::Rt::str_to_f64));
                cb_->load(WOp::f64_store, 3, 0);
            } else if (kprim == Prim::bool_) {
                // bool 键以 "0"/"1" 文本存表：解析成 i64 后再收窄回 1 字节布尔字段。
                cb_->call(rt_index(abi::Rt::str_to_i64));
                cb_->op(WOp::i32_wrap_i64);
                cb_->load(WOp::i32_store8, 0, 0);
            } else {
                cb_->load(WOp::i32_store, 2, 0);
            }
            cb_->local_get(o->ptr_slot);
            cb_->local_get(va);
            cb_->local_get(iv);
            cb_->call(rt_index(abi::Rt::map_val_at));
            if (vprim == Prim::string_) {
                cb_->op(WOp::i32_wrap_i64);  // 句柄以 i64 存表，写回 pair 的 i32 字段
            } else if (vprim == Prim::float64) {
                cb_->op(WOp::f64_reinterpret_i64);
            }
            cb_->load(store_op(vsize, vprim), log2_align(vsize), off1);
            cb_->local_get(o->ptr_slot);
            cb_->local_set(sym.index);
        } else if (is_addr_elem(elem) || ast_.type(elem).prim == Prim::unique_ptr_) {
            // 用户类型 / 嵌套容器 / unique_ptr 元素：循环变量持有**元素的地址**
            // （unique_ptr 的名字表达式约定"槽 = 格地址，load 一次得指针"，两者必须一致；
            //  标量元素没有这个约定，直接拷值）
            cb_->local_get(va);
            cb_->load(WOp::i32_load, 2, kVecPtrOff);
            cb_->local_get(iv);
            cb_->i32_const(esize);
            cb_->op(WOp::i32_mul);
            cb_->op(WOp::i32_add);
            cb_->local_set(sym.index);
        } else {
            // 标量 / unique_ptr 元素：循环变量是**元素的值拷贝**
            // （槽类型就是元素类型，塞地址会直接违反栈类型校验）
            const auto es = static_cast<std::uint32_t>(esize);
            cb_->local_get(va);
            cb_->load(WOp::i32_load, 2, kVecPtrOff);
            cb_->local_get(iv);
            cb_->i32_const(esize);
            cb_->op(WOp::i32_mul);
            cb_->op(WOp::i32_add);
            cb_->load(load_op(es, ast_.type(elem).prim), log2_align(es), 0);
            cb_->local_set(sym.index);
        }

        lower_block_stmts(cs[2]);
        loop_stack_.pop_back();
        cb_->end();  // continue 的落点（cont block 出口）
        pop_ctrl();

        if (!chan_range) {
            cb_->local_get(iv);
            cb_->i32_const(1);
            cb_->op(WOp::i32_add);
            cb_->local_set(iv);
        }
        cb_->br(static_cast<std::uint32_t>(level() - 1 - loop_level));

        cb_->end();  // loop
        pop_ctrl();
        cb_->end();  // block
        pop_ctrl();
        return false;
    }

    // —— 表达式：返回值是"实际压栈的类型" ——
    auto lower_expr(NodeId e, ValType want) -> ValType {
        if (e == kNoNode) return ValType::empty;
        const auto& n = ast_.node(e);
        switch (n.kind) {
            case NodeKind::chan_new: {
                // `chan<T>(cap)`：句柄由宿主分配，容量在 v0.3 必须 > 0
                auto cs = ast_.children(e);
                if (!cs.empty()) {
                    const auto got = lower_expr(cs[0], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(1);
                }
                cb_->call(rt_index(abi::Rt::chan_new));
                return ValType::i32;
            }
            case NodeKind::chan_send: {
                // `ch <- v`：先压句柄、再压值（元素槽固定 8 字节，见 abi::kChanElemBytes）
                auto cs = ast_.children(e);
                if (cs.size() != 2) return ValType::empty;
                const auto ch = lower_expr(cs[0], ValType::i32);
                coerce(*cb_, ch, ValType::i32);
                const auto v = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, v, ValType::i64);
                cb_->call(rt_index(abi::Rt::chan_send));
                return ValType::empty;
            }
            case NodeKind::chan_recv: {
                // `<-ch`：收到的值从 8 字节槽里收回，再按目标槽宽度收窄
                auto cs = ast_.children(e);
                if (cs.empty()) {
                    emit_default(want);
                    return want;
                }
                const auto ch = lower_expr(cs[0], ValType::i32);
                coerce(*cb_, ch, ValType::i32);
                cb_->call(rt_index(abi::Rt::chan_recv));
                const auto out = sema::to_valtype(ast_.type(n.type));
                coerce(*cb_, ValType::i64, out == ValType::empty ? ValType::i32 : out);
                return out == ValType::empty ? ValType::i32 : out;
            }
            case NodeKind::brace_init: {
                ValType out = ValType::i32;
                lower_brace_init(e, n, out);
                return out;
            }
            case NodeKind::make_unique: {
                ValType out = ValType::i32;
                lower_make_unique(e, n, out);
                return out;
            }
            case NodeKind::default_init: {
                // `std::map<K,V>()`：句柄来自运行时新建的有序表（0 只表示"没有表"）。
                if (ast_.type(n.type).prim == Prim::map_) {
                    cb_->call(rt_index(abi::Rt::map_new));
                    return ValType::i32;
                }
                if (ast_.type(n.type).prim == Prim::set_) {
                    cb_->call(rt_index(abi::Rt::set_new));
                    return ValType::i32;
                }
                // 值语义下的默认构造 = 目标类型的零值（对象声明另有"零初始化 + 成员默认值"路径）
                switch (want) {
                    case ValType::i64: cb_->i64_const(0); return ValType::i64;
                    case ValType::f32: cb_->f32_const(0.0f); return ValType::f32;
                    case ValType::f64: cb_->f64_const(0.0); return ValType::f64;
                    default: cb_->i32_const(0); return ValType::i32;
                }
            }
            case NodeKind::is_expr: {
                auto cs = ast_.children(e);
                if (n.a != 0) {
                    if (!cs.empty()) {
                        const auto got = lower_expr(cs[0], ValType::empty);
                        if (got != ValType::empty) cb_->op(WOp::drop);
                    }
                    cb_->i32_const(1);
                    return ValType::i32;
                }
                // 动态向下判断：对象首格是 vptr，目标类型有方法表时比较 vptr。
                // 前提是**静态类型多态**；值语义类型的 `is` 已在 sema 里判定为 false，
                // 这里直接给 0，绝不能把第一个字段当 vptr 读（那是静默的语义错误）。
                const auto tt = ast_.type(n.b);
                std::uint32_t tidx = 0xFFFF'FFFFu;
                if (tt.prim == Prim::user) {
                    for (std::uint32_t i = 0; i < sema_.types.size(); ++i) {
                        if (sema_.types[i].name == tt.pointee) {
                            tidx = i;
                            break;
                        }
                    }
                }
                const auto static_type =
                    cs.empty() ? TypeId{} : ast_.node(cs[0]).type;
                if (!cs.empty() && tidx != 0xFFFF'FFFFu &&
                    is_polymorphic_type(static_type)) {
                    const auto vit = vtable_addr_.find(tidx);
                    if (vit != vtable_addr_.end()) {
                        (void)lower_expr(cs[0], ValType::i32);
                        cb_->load(WOp::i32_load, 2, 0);
                        cb_->i32_const(static_cast<std::int32_t>(vit->second));
                        cb_->op(WOp::i32_eq);
                        return ValType::i32;
                    }
                }
                if (!cs.empty()) {
                    const auto got = lower_expr(cs[0], ValType::empty);
                    if (got != ValType::empty) cb_->op(WOp::drop);
                }
                cb_->i32_const(0);
                return ValType::i32;
            }
            case NodeKind::as_expr: {
                // `x as T`（§2.4）：string → 整数走运行时的 str_to_i64，其余是标量重解释
                auto cs = ast_.children(e);
                const auto out = sema::to_valtype(ast_.type(n.type));
                if (cs.empty()) {
                    emit_default(want);
                    return want;
                }
                if (ast_.type(ast_.node(cs[0]).type).prim == Prim::string_) {
                    (void)lower_expr(cs[0], ValType::i32);
                    cb_->call(rt_index(abi::Rt::str_to_i64));
                    if (out == ValType::i32) cb_->op(WOp::i32_wrap_i64);
                    return out;
                }
                const auto got = lower_expr(cs[0], out);
                coerce(*cb_, got, out);
                return out;
            }
            case NodeKind::int_lit: {
                const auto v = ast_.int_at(n.a);
                if (want == ValType::f64) {
                    cb_->f64_const(static_cast<double>(v));
                    return ValType::f64;
                }
                if (want == ValType::f32) {
                    cb_->f32_const(static_cast<float>(v));
                    return ValType::f32;
                }
                if (sema::to_valtype(ast_.type(n.type)) == ValType::i64 ||
                    want == ValType::i64) {
                    cb_->i64_const(v);
                    return ValType::i64;
                }
                cb_->i32_const(static_cast<std::int32_t>(v));
                return ValType::i32;
            }
            case NodeKind::float_lit: {
                const auto v = ast_.float_at(n.a);
                if (want == ValType::f32) {
                    cb_->f32_const(static_cast<float>(v));
                    return ValType::f32;
                }
                cb_->f64_const(v);
                return ValType::f64;
            }
            case NodeKind::bool_lit:
                cb_->i32_const(n.a ? 1 : 0);
                return ValType::i32;
            case NodeKind::string_lit: {
                cb_->i32_const(static_cast<std::int32_t>(intern_string(ast_.string_at(n.a))));
                return ValType::i32;
            }
            case NodeKind::interp_string: {
                // 插值作为**值**（不是 print 的格式串）：逐段转成字符串句柄再拼接。
                // 当前支持字符串段与整数段；浮点/布尔要等 fmt 运行时（§8）。
                auto cs = ast_.children(e);
                const auto acc = scratch_local(ValType::i32);
                const auto tmp = scratch_local(ValType::i32);
                if (acc == kNoSlot || tmp == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：字符串插值需要 2 个临时局部，预扫描没算够");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                bool have = false;
                for (auto c : cs) {
                    const auto& cn = ast_.node(c);
                    if (cn.kind == NodeKind::string_lit) {
                        (void)lower_expr(c, ValType::i32);
                    } else if (cn.kind == NodeKind::format_spec) {
                        // 值上下文的 `(x:.2f)$`：按精度生成文本句柄（str_from_f64_prec）。
                        const auto child = cn.first_child;
                        const auto sref = ast_.type(ast_.node(child).type);
                        if (sref.prim == Prim::float32 || sref.prim == Prim::float64) {
                            // 变量名别用 `want`：那会遮蔽同函数的形参（/WX 下 C4457 直接是错误）
                            const auto fmt_val = sref.prim == Prim::float32 ? ValType::f32
                                                                           : ValType::f64;
                            const auto got = lower_expr(child, fmt_val);
                            coerce(*cb_, got, ValType::f64);
                            cb_->i32_const(fixed_digits(ast_.string_at(cn.a)));
                            cb_->call(rt_index(abi::Rt::str_from_f64_prec));
                        } else {
                            error(ErrCode::low_unsupported, c,
                                  "值上下文的插值说明符目前只支持浮点 .Nf");
                            emit_default(ValType::i32);
                        }
                    } else {
                        const auto t = ast_.type(cn.type);
                        if (t.prim == Prim::string_) {
                            (void)lower_expr(c, ValType::i32);
                        } else if (t.prim == Prim::error_) {
                            // `std::error` 段取消息字符串（与直接打印一致；码/分类要显式取）
                            (void)lower_expr(c, ValType::i32);
                            cb_->load(WOp::i32_load, 2, kErrorMessageOff);
                        } else if (t.prim == Prim::int64 || t.prim == Prim::uint64 ||
                                   t.prim == Prim::int32 || t.prim == Prim::uint32 ||
                                   t.prim == Prim::int16 || t.prim == Prim::uint16 ||
                                   t.prim == Prim::int8 || t.prim == Prim::uint8) {
                            const auto got = lower_expr(c, ValType::i64);
                            coerce(*cb_, got, ValType::i64);
                            cb_->call(rt_index(abi::Rt::str_from_i64));
                        } else if (t.prim == Prim::float64) {
                            // f64 段：格式化文本（与 print 的 str_from_f64 同一路径），
                            // 2026-11-26 起插值作为**值**也支持浮点。
                            const auto got = lower_expr(c, ValType::f64);
                            coerce(*cb_, got, ValType::f64);
                            cb_->call(rt_index(abi::Rt::str_from_f64));
                        } else if (t.prim == Prim::enum_) {
                            // 枚举段：与 print 同一套 值→名字 映射，结果是一个字符串句柄。
                            const auto got = lower_expr(c, ValType::i32);
                            coerce(*cb_, got, ValType::i32);
                            emit_enum_name(cn.type, c);
                        } else {
                            error(ErrCode::low_unsupported, c,
                                  "字符串插值的值目前只支持字符串/整数/浮点（布尔待交付）");
                            emit_default(ValType::i32);
                        }
                    }
                    if (!have) {
                        cb_->local_set(acc);
                        have = true;
                    } else {
                        cb_->local_set(tmp);
                        cb_->local_get(acc);
                        cb_->local_get(tmp);
                        cb_->call(rt_index(abi::Rt::str_concat));
                        cb_->local_set(acc);
                    }
                }
                if (!have) {
                    // 空插值串：没有任何段（理论上不会出现），给个空串句柄
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                cb_->local_get(acc);
                return ValType::i32;
            }
            case NodeKind::name: {
                if (ast_.name_text(n.a).starts_with("std::memory_order::")) {
                    cb_->i32_const(0);  // 顺序执行体：所有内存序等价于 relaxed（§15.4）
                    return ValType::i32;
                }
                const auto sym = sema_.symbols[e];
                // 枚举成员（`Color::red`）：编译期常量 → 直接 i32 立即数（常量折叠）。
                if (sym.kind == sema::SymKind::enum_const) {
                    cb_->i32_const(static_cast<std::int32_t>(sym.index));
                    return ValType::i32;
                }
                // sema 没有分析过这个结点（类型成员的默认值会在这里被重新降级）：
                // 枚举成员仍可从名字与类型池还原成常量。
                if (sym.kind == sema::SymKind::none) {
                    if (const auto* ev = enum_member_value(e)) {
                        cb_->i32_const(ev->value);
                        return ValType::i32;
                    }
                }
                if (sym.kind == sema::SymKind::global) {
                    const auto vt = sema::to_valtype(ast_.type(n.type));
                    // 宿主资源全局（mutex / condition_variable）：值为 0 的句柄没有意义，
                    // 一律用"带全局标记的句柄"（0x40000000 | 全局下标），VM 据此懒创建对象。
                    const auto gp = ast_.type(n.type).prim;
                    if (gp == Prim::mutex_ || gp == Prim::condvar_) {
                        const auto gidx = sym.index < user_globals_.size()
                                              ? user_globals_[sym.index]
                                              : sym.index;
                        cb_->i32_const(static_cast<std::int32_t>(kGlobalHandleBit | gidx));
                        return ValType::i32;
                    }
                    if (sym.index < user_globals_.size()) cb_->global_get(user_globals_[sym.index]);
                    else emit_default(vt);
                    return vt;
                }
                if (sym.kind == sema::SymKind::member) {
                    // 成员函数里的裸成员名：通过 this 读取
                    const auto owner = current_func_->owner_type;
                    if (owner == sema::kNoType || cur_this_slot_ == kNoSlot) {
                        error(ErrCode::low_unsupported, e, "成员访问缺少 this");
                        emit_default(want);
                        return want;
                    }
                    const auto& mem = sema_.types[owner].members[sym.index];
                    const auto prim = ast_.type(mem.type).prim;
                    cb_->local_get(cur_this_slot_);
                    // 聚合成员（vector / span / pair / 非托管用户类型）在表达式里是**地址**：
                    // 读出成员块的首 4 字节会把容器的 ptr 当成头地址（两个实例互相踩）。
                    if (prim == Prim::vector_ || prim == Prim::span_ ||
                        prim == Prim::pair_ ||
                        (prim == Prim::user && !is_managed(mem.type))) {
                        cb_->i32_const(static_cast<std::int32_t>(mem.offset));
                        cb_->op(WOp::i32_add);
                        return ValType::i32;
                    }
                    emit_load_field(prim, mem.size, mem.offset);
                    if (is_gc_handle_type(mem.type)) emit_handle_tag();
                    return sema::to_valtype(ast_.type(mem.type));
                }
                if (sym.kind == sema::SymKind::host) {
                    // 宿主常量（§9）：注册期已经知道值，直接发一条常量指令。
                    const auto& ref = sema_.host_refs[sym.index];
                    const auto* hs = find_host_symbol(ref);
                    if (hs == nullptr || hs->results.empty()) {
                        emit_default(want);
                        return want;
                    }
                    switch (hs->results[0]) {
                        case abi::Scalar::i32:
                        case abi::Scalar::boolean:
                            cb_->i32_const(static_cast<std::int32_t>(hs->const_bits));
                            return ValType::i32;
                        case abi::Scalar::i64:
                            cb_->i64_const(static_cast<std::int64_t>(hs->const_bits));
                            return ValType::i64;
                        case abi::Scalar::f64:
                            cb_->f64_const(std::bit_cast<double>(hs->const_bits));
                            return ValType::f64;
                    }
                }
                // 函数名作为值：普通函数是 funcref 表的槽号（i32），带捕获的 lambda 是
                // tagged 闭包记录（记录里放代码入口 + 环境）。调用都走 call_indirect。
                if (sym.kind == sema::SymKind::func) {
                    const auto it = func_slot_.find(sym.index);
                    if (it == func_slot_.end()) {
                        error(ErrCode::low_unsupported, e,
                              "函数值缺少 funcref 表槽位（内部错误）");
                        cb_->i32_const(0);
                        return ValType::i32;
                    }
                    const auto* caps = captures_of(sym.index);
                    if (caps != nullptr && !caps->empty()) {
                        return emit_closure_create(e, it->second,
                                                   *func_info_.at(sym.index));
                    }
                    cb_->i32_const(static_cast<std::int32_t>(it->second));
                    return ValType::i32;
                }
                // §2.9 捕获读取：环境记录指针 + 固定偏移。环境是创建时的值拷贝，
                // 外层变量之后怎么变都读不到（v0.1 有意取舍）。
                if (sym.kind == sema::SymKind::capture) {
                    if (env_local_ == kNoSlot) {
                        error(ErrCode::low_unsupported, e,
                              "内部错误：捕获读取缺少闭包环境局部");
                        emit_default(want);
                        return want;
                    }
                    const auto r = ast_.type(n.type);
                    const auto vt = sema::to_valtype(r);
                    const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
                    cb_->local_get(env_local_);
                    cb_->load(load_op(size, r.prim), log2_align(size), sym.index);
                    return vt;
                }
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, e, "该标识符不能作为值使用");
                    cb_->i32_const(0);
                    return ValType::i32;
                }
                if (ast_.type(n.type).prim == Prim::unique_ptr_) {
                    // 独占句柄在表达式里是**值**（指针本身），不是"对象地址"：
                    // 槽里存的是指针，读出来才算"这个 unique_ptr 的值"。
                    cb_->local_get(sym.index);
                    cb_->load(WOp::i32_load, 2, 0);
                    return ValType::i32;
                }
                cb_->local_get(sym.index);
                return sema::to_valtype(ast_.type(n.type));
            }
            case NodeKind::index: {
                // `a[i]` 且 a 是用户类型：走成员 `operator[]`（§2.6）。
                if ((n.flags & kFlagOperatorCall) != 0) {
                    return lower_operator_call(e, n.first_child,
                                               ast_.node(n.first_child).next_sibling, n.b, want);
                }
                // `m[k]` 且 m 是 std::map：键是字符串句柄，值由宿主侧有序表给出。
                if (ast_.type(ast_.node(n.first_child).type).prim == Prim::map_) {
                    const auto args = ast_.type_args_at(ast_.type(ast_.node(n.first_child).type).args);
                    const auto vt = args.size() == 2 ? sema::to_valtype(ast_.type(args[1]))
                                                     : ValType::i64;
                    const auto mt = ast_.node(n.first_child).type;
                    (void)lower_expr(n.first_child, ValType::i32);
                    lower_map_key(mt, ast_.node(n.first_child).next_sibling);
                    cb_->call(rt_index(abi::Rt::map_get));
                    if (vt == ValType::f64) {
                        cb_->op(WOp::f64_reinterpret_i64);
                    } else if (vt == ValType::i32) {
                        cb_->op(WOp::i32_wrap_i64);
                    } else {
                        coerce(*cb_, ValType::i64, vt);
                    }
                    return vt;
                }
                // `xs[i]`：边界检查后按元素宽度读出。聚合元素的"值"就是它的地址——
                // 元素块里存的是对象本体（用户类型）或 12 字节头（嵌套容器），
                // 再 load 一次会读到首字段的低 4 字节（`vs[0].x` 曾经恒为 0）。
                const auto elem = emit_index_addr(e);
                if (elem == kInvalidType) {
                    emit_default(want);
                    return want;
                }
                if (is_addr_elem(elem)) return ValType::i32;
                const auto esize = vector_elem_size(elem);
                cb_->load(load_op(esize, ast_.type(elem).prim), log2_align(esize), 0);
                if (is_gc_handle_type(elem)) emit_handle_tag();
                return sema::to_valtype(ast_.type(elem));
            }
            case NodeKind::member: {
                const auto lhs = n.first_child;
                auto recv_type = ast_.node(lhs).type;
                if ((n.flags & kFlagArrowAccess) != 0) {
                    const auto a = ast_.type_args_at(ast_.type(recv_type).args);
                    if (!a.empty()) recv_type = a[0];
                }
                // 宿主对象字段读（§9.3）：接收者是 4 字节句柄，字段读取由宿主 getter 完成
                if (sema_.symbols[e].kind == sema::SymKind::host) {
                    const auto hi = sema_.symbols[e].index;
                    const auto& ref = sema_.host_refs[hi];
                    const auto* hs = find_host_symbol(ref);
                    if (hs == nullptr || hi >= host_func_of_ref_.size()) {
                        error(ErrCode::low_unsupported, e, "内部错误：宿主字段缺少导入");
                        emit_default(want);
                        return want;
                    }
                    const auto got = lower_expr(n.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(host_func_of_ref_[hi]);
                    if (hs->results.empty()) return ValType::empty;
                    return scalar_valtype(hs->results[0]);
                }
                // `std::pair.first / .second`
                if (ast_.type(recv_type).prim == Prim::pair_) {
                    const auto args = ast_.type_args_at(ast_.type(recv_type).args);
                    if (args.size() != 2) {
                        emit_default(want);
                        return want;
                    }
                    const auto idx = sema_.symbols[e].index == 0 ? 0u : 1u;
                    const auto field = args[idx];
                    const auto off = idx == 0 ? 0u : pair_second_offset(recv_type);
                    emit_receiver_addr(e);
                    emit_load_field(ast_.type(field).prim,
                                    static_cast<std::uint32_t>(type_size(field)), off);
                    return sema::to_valtype(ast_.type(field));
                }
                const auto* ti = type_info(recv_type);
                if (ti == nullptr) {
                    error(ErrCode::low_unsupported, e, "成员访问的目标不是对象");
                    emit_default(want);
                    return want;
                }
                const auto& mem = ti->members[sema_.symbols[e].index];
                const auto mprim = ast_.type(mem.type).prim;
                emit_receiver_addr(e);  // 对象地址
                // 聚合成员表达式就是它的地址（vector/span 头 / pair / 非托管对象本体）
                if (mprim == Prim::vector_ || mprim == Prim::span_ ||
                    mprim == Prim::pair_ ||
                    (mprim == Prim::user && !is_managed(mem.type))) {
                    cb_->i32_const(static_cast<std::int32_t>(mem.offset));
                    cb_->op(WOp::i32_add);
                    return ValType::i32;
                }
                emit_load_field(mprim, mem.size, mem.offset);
                if (is_gc_handle_type(mem.type)) emit_handle_tag();
                return sema::to_valtype(ast_.type(mem.type));
            }
            case NodeKind::unary: return lower_unary(e, want);
            case NodeKind::binary: return lower_binary(e, want);
            case NodeKind::assign: return lower_assign(e, want);
            case NodeKind::call: return lower_call(e, want);
            case NodeKind::ternary_expr: {
                auto cs = ast_.children(e);
                if (cs.size() < 3) {
                    emit_default(want);
                    return want;
                }
                const auto vt = sema::to_valtype(ast_.type(n.type));
                if (opt_.fold_constants && ast_.node(cs[0]).kind == NodeKind::bool_lit) {
                    const auto chosen = ast_.node(cs[0]).a != 0 ? cs[1] : cs[2];
                    const auto got = lower_expr(chosen, vt);
                    coerce(*cb_, got, vt);
                    return vt;
                }
                const auto cond_got = lower_expr(cs[0], ValType::i32);
                coerce(*cb_, cond_got, ValType::i32);
                cb_->if_(vt);
                push_ctrl();
                const auto a = lower_expr(cs[1], vt);
                coerce(*cb_, a, vt);
                cb_->else_();
                const auto b = lower_expr(cs[2], vt);
                coerce(*cb_, b, vt);
                cb_->end();
                pop_ctrl();
                return vt;
            }
            case NodeKind::if_expr: return lower_if(e, want);
            case NodeKind::vector_init: {
                // 表达式位置的容器字面量，例如 `g.push_back(std::vector<i64>{1, 2})`：
                // 12 字节头先建在帧内地址槽里，再把这个**地址**交给调用方
                // （push_back 会整块搬走头部并把源置空，容器因此拿到所有权）。
                // 元素只支持标量，所以这个临时容器没有析构责任，不需要登记到作用域。
                auto it = vec_init_addr_.find(e);
                std::uint32_t addr = kNoSlot;
                if (it != vec_init_addr_.end()) {
                    addr = it->second;
                } else {
                    addr = scratch_local(ValType::i32);
                    if (addr != kNoSlot) vec_init_addr_.emplace(e, addr);
                }
                if (addr == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：容器字面量需要 1 个地址槽，预扫描没算够");
                    emit_default(want);
                    return want;
                }
                emit_vector_init_at(addr, e);
                cb_->local_get(addr);
                return ValType::i32;
            }
            case NodeKind::block: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                lower_block_value(e, t);
                return t;
            }
            case NodeKind::unsafe_block: {
                auto cs = ast_.children(e);
                if (cs.empty()) {
                    emit_default(want);
                    return want;
                }
                const auto t = sema::to_valtype(ast_.type(n.type));
                lower_block_value(cs[0], t);
                return t;
            }
            default:
                error(ErrCode::low_unsupported, e, "该表达式在 v0.1 子集中尚未实现");
                emit_default(want);
                return want;
        }
    }

    /// 用户类型的字典序三态比较：把 -1 / 0 / 1 留在栈上（§2.1 @value 的 <=>）。
    /// 逐个成员比较，第一个不等的成员决定结果；全部相等给 0。
    /// 左/右操作数会被**重复求值**（每个成员一次）——与复合赋值同一前提：
    /// v0.1 允许出现在比较里的左值表达式没有副作用（名字、成员链）。
    void emit_member_cmp3(const sema::TypeInfo* ti, NodeId a, NodeId b, std::size_t idx) {
        if (idx >= ti->members.size()) {
            cb_->i32_const(0);
            return;
        }
        const auto& m = ti->members[idx];
        const auto prim = ast_.type(m.type).prim;
        const auto vt = sema::to_valtype(ast_.type(m.type));
        (void)lower_expr(a, ValType::i32);
        cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
        (void)lower_expr(b, ValType::i32);
        cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
        cb_->op(compare_op(Op::lt, vt));
        cb_->if_(ValType::i32);
        push_ctrl();
        cb_->i32_const(-1);
        cb_->else_();
        (void)lower_expr(a, ValType::i32);
        cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
        (void)lower_expr(b, ValType::i32);
        cb_->load(load_op(m.size, prim), log2_align(m.size), m.offset);
        cb_->op(compare_op(Op::gt, vt));
        cb_->if_(ValType::i32);
        push_ctrl();
        cb_->i32_const(1);
        cb_->else_();
        emit_member_cmp3(ti, a, b, idx + 1);
        cb_->end();
        pop_ctrl();
        cb_->end();
        pop_ctrl();
    }

    auto lower_unary(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto operand = n.first_child;
        switch (n.op) {
            case Op::neg: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                if (t == ValType::f64 || t == ValType::f32) {
                    (void)lower_expr(operand, t);
                    cb_->op(t == ValType::f64 ? WOp::f64_neg : WOp::f32_neg);
                    return t;
                }
                if (t == ValType::i64) {
                    cb_->i64_const(0);
                    (void)lower_expr(operand, ValType::i64);
                    cb_->op(WOp::i64_sub);
                    return ValType::i64;
                }
                cb_->i32_const(0);
                (void)lower_expr(operand, ValType::i32);
                cb_->op(WOp::i32_sub);
                return ValType::i32;
            }
            case Op::logical_not: {
                (void)lower_expr(operand, ValType::i32);
                cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            case Op::bit_not: {
                const auto t = sema::to_valtype(ast_.type(n.type));
                (void)lower_expr(operand, t);
                if (t == ValType::i64) {
                    cb_->i64_const(-1);
                    cb_->op(WOp::i64_xor);
                } else {
                    cb_->i32_const(-1);
                    cb_->op(WOp::i32_xor);
                }
                return t;
            }
            default:
                (void)lower_expr(operand, want);
                return want;
        }
    }

    // —— 闭包（§2.9）——
    /// 函数值 i32 的 bit31 标签：置位表示"这不是 funcref 表槽，而是线性内存里的
    /// 闭包记录地址"。表槽号总是很小，bit31 永远为 0，两者不会混淆。
    static constexpr std::uint32_t kClosureTag = 0x8000'0000u;
    /// 记录头 8 字节：+0 代码入口（funcref 表槽），+4 保留（让捕获值 8 字节对齐）。
    static constexpr std::uint32_t kClosureHeaderBytes = 8;

    /// 栈顶：函数值 → 布尔（bit31 是否为 1）。**只压一个 i32**，不吞原值。
    void emit_is_closure_tag() {
        cb_->i32_const(std::bit_cast<std::int32_t>(kClosureTag));
        cb_->op(WOp::i32_and);
        cb_->i32_const(0);
        cb_->op(WOp::i32_ne);
    }

    /// 从暂存局部把「闭包环境指针」写进模块全局（非闭包值写 0）。
    /// 布局：env = tagged ? (记录 + 8) : 0。用 select 而不是 if：两条分支都没有副作用，
    /// 且非闭包分支多读的 `mem[槽号]` 落在低地址上（表槽号很小，必然在界内）。
    void emit_closure_env_set(std::uint32_t value_slot) {
        cb_->local_get(value_slot);
        cb_->i32_const(std::bit_cast<std::int32_t>(~kClosureTag));  // 0x7FFF'FFFF
        cb_->op(WOp::i32_and);
        cb_->i32_const(static_cast<std::int32_t>(kClosureHeaderBytes));
        cb_->op(WOp::i32_add);
        cb_->i32_const(0);
        cb_->local_get(value_slot);
        emit_is_closure_tag();
        cb_->select();
        cb_->global_set(closure_env_global_);
    }

    /// 创建点的闭包构造：分配记录 `[code][pad][captures...]`，把捕获值按值拷进去，
    /// 返回 tagged 记录地址。环境是**创建那一刻的快照**（v0.1 有意取舍）。
    auto emit_closure_create(NodeId e, std::uint32_t code_slot, const sema::FuncInfo& info)
        -> ValType {
        const auto tmp = scratch_local(ValType::i32);
        if (tmp == kNoSlot) {
            error(ErrCode::low_unsupported, e,
                  "内部错误：创建闭包需要 1 个临时局部，预扫描没算够");
            emit_default(ValType::i32);
            return ValType::i32;
        }
        cb_->i32_const(static_cast<std::int32_t>(kClosureHeaderBytes + info.env_bytes));
        cb_->call(rt_index(abi::Rt::closure_env_new));
        cb_->local_set(tmp);
        // +0：代码入口（funcref 表槽）
        cb_->local_get(tmp);
        cb_->i32_const(static_cast<std::int32_t>(code_slot));
        cb_->load(WOp::i32_store, 2, 0);
        // +8..：捕获值（按值拷贝）
        for (const auto& c : info.captures) {
            cb_->local_get(tmp);
            const auto r = ast_.type(c.type);
            const auto vt = sema::to_valtype(r);
            const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
            if (c.src_kind == sema::SymKind::capture) {
                // 捕获的捕获：从**本函数**的环境里读（同样按值拷进新环境）。
                if (env_local_ == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：嵌套闭包捕获缺少环境局部");
                    cb_->i32_const(0);
                } else {
                    cb_->local_get(env_local_);
                    cb_->load(load_op(size, r.prim), log2_align(size), c.src_slot);
                }
            } else {
                cb_->local_get(c.src_slot);
            }
            cb_->load(store_op(size, r.prim), log2_align(size),
                      kClosureHeaderBytes + c.offset);
        }
        cb_->local_get(tmp);
        cb_->i32_const(std::bit_cast<std::int32_t>(kClosureTag));
        cb_->op(WOp::i32_or);
        return ValType::i32;
    }

    auto lower_binary(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto lhs = n.first_child;
        const auto rhs = ast_.node(lhs).next_sibling;
        // 用户类型的运算符重载（§2.6）：sema 已经选定 `operator@` 声明。
        if ((n.flags & kFlagOperatorCall) != 0) {
            return lower_operator_call(e, lhs, rhs, n.b, want);
        }
        const auto result_type = sema::to_valtype(ast_.type(n.type));
        // `--opt` 代数恒等式：x+0 / x-0 / x*1 / x/1 直接降级左值。
        if (opt_.fold_constants && rhs != kNoNode &&
            ast_.node(rhs).kind == NodeKind::int_lit) {
            const auto v = ast_.int_at(ast_.node(rhs).a);
            if ((n.op == Op::add && v == 0) || (n.op == Op::sub && v == 0) ||
                (n.op == Op::mul && v == 1) || (n.op == Op::div && v == 1)) {
                ++fold_count_;
                return lower_expr(lhs, want);
            }
        }

        switch (n.op) {
            case Op::logical_and: {
                (void)lower_expr(lhs, ValType::i32);
                cb_->if_(ValType::i32);
                push_ctrl();
                (void)lower_expr(rhs, ValType::i32);
                cb_->else_();
                cb_->i32_const(0);
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            case Op::logical_or: {
                (void)lower_expr(lhs, ValType::i32);
                cb_->if_(ValType::i32);
                push_ctrl();
                cb_->i32_const(1);
                cb_->else_();
                (void)lower_expr(rhs, ValType::i32);
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            default: break;
        }

        // 字符串运算（§8 标准库映射）：拼接走 str_concat，相等走 str_eq，都由宿主分配/比较
        const auto lp = ast_.type(ast_.node(lhs).type).prim;
        const auto rp = ast_.type(ast_.node(rhs).type).prim;
        if (lp == Prim::string_ && rp == Prim::string_) {
            (void)lower_expr(lhs, ValType::i32);
            (void)lower_expr(rhs, ValType::i32);
            if (n.op == Op::add) {
                cb_->call(rt_index(abi::Rt::str_concat));
                return ValType::i32;
            }
            if (n.op == Op::eq || n.op == Op::ne) {
                cb_->call(rt_index(abi::Rt::str_eq));
                if (n.op == Op::ne) cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            // 顺序比较：str_cmp 给 -1/0/1，再与 0 比
            cb_->call(rt_index(abi::Rt::str_cmp));
            cb_->i32_const(0);
            cb_->op(compare_op(n.op, ValType::i32));
            return ValType::i32;
        }

        // 用户类型的比较（§2.1 @value 生成的 <=>）：成员逐个字典序比较，-1/0/1
        if (lp == Prim::user && rp == Prim::user && ast_.node(lhs).type == ast_.node(rhs).type) {
            const auto* ti = type_info(ast_.node(lhs).type);
            if (ti != nullptr) {
                emit_member_cmp3(ti, lhs, rhs, 0);
                switch (n.op) {
                    case Op::lt: cb_->i32_const(0); cb_->op(WOp::i32_lt_s); break;
                    case Op::le: cb_->i32_const(0); cb_->op(WOp::i32_le_s); break;
                    case Op::gt: cb_->i32_const(0); cb_->op(WOp::i32_gt_s); break;
                    case Op::ge: cb_->i32_const(0); cb_->op(WOp::i32_ge_s); break;
                    case Op::eq: cb_->i32_const(0); cb_->op(WOp::i32_eq); break;
                    default: cb_->i32_const(0); cb_->op(WOp::i32_ne); break;
                }
                return ValType::i32;
            }
        }

        // 比较运算：两侧先统一到操作数类型，结果一定是 i32
        if (n.op == Op::eq || n.op == Op::ne || n.op == Op::lt || n.op == Op::le ||
            n.op == Op::gt || n.op == Op::ge) {
            const auto lt = sema::to_valtype(ast_.type(ast_.node(lhs).type));
            const auto rt = sema::to_valtype(ast_.type(ast_.node(rhs).type));
            ValType op_type = lt;
            if (lt != rt) op_type = (lt == ValType::f64 || rt == ValType::f64) ? ValType::f64
                                                     : (lt == ValType::i64 || rt == ValType::i64)
                                                         ? ValType::i64
                                                         : ValType::i32;
            const auto g1 = lower_expr(lhs, op_type);
            coerce(*cb_, g1, op_type);
            const auto g2 = lower_expr(rhs, op_type);
            coerce(*cb_, g2, op_type);
            cb_->op(compare_op(n.op, op_type));
            return ValType::i32;
        }

        // 算术/位运算
        ValType op_type = result_type;
        if (op_type == ValType::empty) op_type = ValType::i32;
        const auto g1 = lower_expr(lhs, op_type);
        coerce(*cb_, g1, op_type);
        const auto g2 = lower_expr(rhs, op_type);
        coerce(*cb_, g2, op_type);
        cb_->op(arith_op(n.op, op_type));
        return op_type;
    }

    static auto compare_op(cupel::syntax::Op op, ValType t) -> WOp {
        if (t == ValType::i64) {
            switch (op) {
                case Op::eq: return WOp::i64_eq;
                case Op::ne: return WOp::i64_ne;
                case Op::lt: return WOp::i64_lt_s;
                case Op::le: return WOp::i64_le_s;
                case Op::gt: return WOp::i64_gt_s;
                default: return WOp::i64_ge_s;
            }
        }
        if (t == ValType::f64) {
            switch (op) {
                case Op::eq: return WOp::f64_eq;
                case Op::ne: return WOp::f64_ne;
                case Op::lt: return WOp::f64_lt;
                case Op::le: return WOp::f64_le;
                case Op::gt: return WOp::f64_gt;
                default: return WOp::f64_ge;
            }
        }
        if (t == ValType::f32) {
            switch (op) {
                case Op::eq: return WOp::f32_eq;
                case Op::ne: return WOp::f32_ne;
                case Op::lt: return WOp::f32_lt;
                case Op::le: return WOp::f32_le;
                case Op::gt: return WOp::f32_gt;
                default: return WOp::f32_ge;
            }
        }
        switch (op) {
            case Op::eq: return WOp::i32_eq;
            case Op::ne: return WOp::i32_ne;
            case Op::lt: return WOp::i32_lt_s;
            case Op::le: return WOp::i32_le_s;
            case Op::gt: return WOp::i32_gt_s;
            default: return WOp::i32_ge_s;
        }
    }

    static auto arith_op(cupel::syntax::Op op, ValType t) -> WOp {
        if (t == ValType::i64) {
            switch (op) {
                case Op::add: return WOp::i64_add;
                case Op::sub: return WOp::i64_sub;
                case Op::mul: return WOp::i64_mul;
                case Op::div: return WOp::i64_div_s;
                case Op::mod: return WOp::i64_rem_s;
                case Op::bit_and: return WOp::i64_and;
                case Op::bit_or: return WOp::i64_or;
                case Op::bit_xor: return WOp::i64_xor;
                case Op::shl: return WOp::i64_shl;
                case Op::shr: return WOp::i64_shr_s;
                default: return WOp::nop;
            }
        }
        if (t == ValType::f64) {
            switch (op) {
                case Op::add: return WOp::f64_add;
                case Op::sub: return WOp::f64_sub;
                case Op::mul: return WOp::f64_mul;
                case Op::div: return WOp::f64_div;
                default: return WOp::nop;
            }
        }
        if (t == ValType::f32) {
            switch (op) {
                case Op::add: return WOp::f32_add;
                case Op::sub: return WOp::f32_sub;
                case Op::mul: return WOp::f32_mul;
                case Op::div: return WOp::f32_div;
                default: return WOp::nop;
            }
        }
        switch (op) {
            case Op::add: return WOp::i32_add;
            case Op::sub: return WOp::i32_sub;
            case Op::mul: return WOp::i32_mul;
            case Op::div: return WOp::i32_div_s;
            case Op::mod: return WOp::i32_rem_s;
            case Op::bit_and: return WOp::i32_and;
            case Op::bit_or: return WOp::i32_or;
            case Op::bit_xor: return WOp::i32_xor;
            case Op::shl: return WOp::i32_shl;
            case Op::shr: return WOp::i32_shr_s;
            default: return WOp::nop;
        }
    }

    /// 用户类型的运算符重载调用（§2.6）：接收者按地址传，实参按声明类型求值；
/// 返回用户类型时走 sret（与自由函数同一套隐藏返回地址约定）。
    auto lower_operator_call(NodeId e, NodeId lhs, NodeId rhs, std::uint32_t decl, ValType want)
        -> ValType {
        auto fit = func_index_.find(decl);
        if (fit == func_index_.end()) {
            error(ErrCode::low_unsupported, e, "运算符函数只有声明没有函数体");
            emit_default(want);
            return want;
        }
        const auto got = lower_expr(lhs, ValType::i32);  // 接收者地址
        coerce(*cb_, got, ValType::i32);
        const auto params = ctor_params(decl);  // 已去掉 this
        if (rhs != kNoNode) {
            const auto arg_vt = params.empty()
                                    ? ValType::i32
                                    : sema::to_valtype(ast_.type(ast_.node(params[0]).b));
            const auto a = lower_expr(rhs, arg_vt);
            coerce(*cb_, a, arg_vt);
        }
        std::uint32_t dst = kNoSlot;
        if (sret_funcs_.contains(decl)) {
            const auto oi = add_temp_slot(e, sret_type_of(decl));
            dst = obj_slots_[oi].ptr_slot;
            cb_->local_get(dst);
        }
        cb_->call(fit->second);
        if (dst != kNoSlot) {
            cb_->local_get(dst);
            return ValType::i32;
        }
        const auto ret = ast_.node(decl).b;
        return is_void(ast_, ret) ? ValType::empty : sema::to_valtype(ast_.type(ret));
    }

    auto lower_assign(NodeId e, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto lhs = n.first_child;
        const auto rhs = ast_.node(lhs).next_sibling;
        // `a += b` 且 a 是用户类型：走成员 `operator+=`（§2.6）。
        if ((n.flags & kFlagOperatorCall) != 0) {
            return lower_operator_call(e, lhs, rhs, n.b, want);
        }
        // 值类型 optional<标量>：`o = 5` 装箱成 16 字节 {flag,value}。
        const auto lty = ast_.type(ast_.node(lhs).type);
        if (n.op == Op::assign && lty.prim == Prim::optional_ &&
            ast_.node(lhs).kind == NodeKind::name &&
            sema_.symbols[lhs].kind == sema::SymKind::local) {
            const auto oargs = ast_.type_args_at(lty.args);
            // 与声明处同一条规则：载荷集合来自 is_optional_payload（单一来源），
            // 不再是「数值白名单 + string 特例」。
            if (oargs.size() == 1 && is_optional_payload(ast_.type(oargs[0]).prim) &&
                is_optional_payload(ast_.type(ast_.node(rhs).type).prim)) {
                emit_optional_store(rhs, oargs[0]);
                cb_->local_set(sema_.symbols[lhs].index);
                cb_->local_get(sema_.symbols[lhs].index);
                return ValType::i32;
            }
        }

        // map/set 赋值 = 整体深拷贝（§22.11）：克隆宿主表后存新句柄。
        if (n.op == Op::assign && ast_.node(lhs).kind == NodeKind::name &&
            sema_.symbols[lhs].kind == sema::SymKind::local &&
            (lty.prim == Prim::map_ || lty.prim == Prim::set_) &&
            ast_.type(ast_.node(rhs).type).prim == lty.prim) {
            const auto got = lower_expr(rhs, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->call(rt_index(lty.prim == Prim::map_ ? abi::Rt::map_clone
                                                      : abi::Rt::set_clone));
            cb_->local_set(sema_.symbols[lhs].index);
            cb_->local_get(sema_.symbols[lhs].index);
            return ValType::i32;
        }

        // `m[k] += delta`（std::map）：宿主侧"缺失键先插 0 再加"。
        if (ast_.node(lhs).kind == NodeKind::index &&
            ast_.type(ast_.node(ast_.node(lhs).first_child).type).prim == Prim::map_) {
            const auto ics = ast_.children(lhs);
            const auto mt = ast_.node(ast_.node(lhs).first_child).type;
            const auto args = ast_.type_args_at(ast_.type(mt).args);
            const auto vt = args.size() == 2 ? sema::to_valtype(ast_.type(args[1]))
                                             : ValType::i64;
            if (n.op == Op::assign) {
                (void)lower_expr(ics[0], ValType::i32);  // 表句柄
                lower_map_key(mt, ics[1]);
                if (vt == ValType::f64) {
                    const auto got = lower_expr(rhs, ValType::f64);
                    coerce(*cb_, got, ValType::f64);
                    cb_->op(WOp::i64_reinterpret_f64);
                } else if (vt == ValType::i32) {
                    const auto got = lower_expr(rhs, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->op(WOp::i64_extend_i32_u);
                } else {
                    const auto val = lower_expr(rhs, ValType::i64);
                    coerce(*cb_, val, ValType::i64);
                }
                cb_->call(rt_index(abi::Rt::map_set));
                if (vt == ValType::f64) {
                    cb_->op(WOp::f64_reinterpret_i64);
                } else if (vt == ValType::i32) {
                    cb_->op(WOp::i32_wrap_i64);
                } else {
                    coerce(*cb_, ValType::i64, vt);
                }
                return vt;
            }
            if (n.op != Op::add_assign) {
                error(ErrCode::low_unsupported, e, "std::map 下标目前只支持 `=` / `+=`");
                emit_default(vt);
                return vt;
            }
            if (vt == ValType::f64) {
                error(ErrCode::low_unsupported, e, "std::map<float> 的 `+=` 尚未实现");
                emit_default(vt);
                return vt;
            }
            (void)lower_expr(ics[0], ValType::i32);  // 表句柄
            lower_map_key(mt, ics[1]);
            const auto delta = lower_expr(rhs, ValType::i64);
            coerce(*cb_, delta, ValType::i64);
            cb_->call(rt_index(abi::Rt::map_add));
            coerce(*cb_, ValType::i64, vt);
            return vt;
        }

        // 成员左值：`this.f = v` 与 `obj.f = v`（§2.1 成员赋值）
        const bool lhs_is_member = (ast_.node(lhs).kind == NodeKind::member) ||
                                   (ast_.node(lhs).kind == NodeKind::name &&
                                    sema_.symbols[lhs].kind == sema::SymKind::member);
        if (lhs_is_member) {
            return lower_member_assign(e, lhs, rhs, want);
        }

        // 下标左值：`xs[i] = v` / `xs[i] += v`（§8 容器）。
        // 元素地址（含边界检查）只算一次，落到 ad 槽里复用。
        if (ast_.node(lhs).kind == NodeKind::index) {
            auto ics = ast_.children(lhs);
            const auto elem = vector_elem(ast_.node(ics[0]).type);
            if (elem == kInvalidType) {
                emit_default(want);
                return want;
            }
            const auto esize = vector_elem_size(elem);
            const auto eprim = ast_.type(elem).prim;
            const auto t = sema::to_valtype(ast_.type(elem));
            const auto ad = scratch_local(ValType::i32);
            if (ad == kNoSlot) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：下标赋值需要 1 个临时局部，预扫描没算够");
                emit_default(want);
                return want;
            }
            (void)emit_index_addr(lhs, ad);
            if (is_addr_elem(elem)) {
                // 聚合元素只能整体覆盖：按位搬 esize 字节。用 store 只会写掉
                // 首字段的低 4 字节（`vs[1] = Vec2(...)` 曾把 f64 的后半截留在原地）。
                if (n.op != Op::assign) {
                    error(ErrCode::low_unsupported, e,
                          "聚合元素不支持复合赋值（只能整体赋值）");
                    emit_default(want);
                    return want;
                }
                cb_->local_get(ad);
                const auto got = lower_expr(rhs, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::mem_copy));
                if (want != ValType::empty) {
                    cb_->local_get(ad);  // 赋值表达式的值 = 元素地址
                    return ValType::i32;
                }
                return ValType::empty;
            }
            if (n.op == Op::assign) {
                // §5.1 SATB：容器元素里存的也可能是 GC 句柄（`v[i] = node`）。
                // 覆盖前先让屏障记录旧句柄，否则"旧值被覆盖 + 新值写进已扫描对象"
                // 这条组合会让标记漏掉仍被引用的对象。
                if ((eprim == Prim::user && is_managed(elem)) || eprim == Prim::optional_) {
                    cb_->local_get(ad);
                    cb_->i32_const(static_cast<std::int32_t>(esize));
                    cb_->call(rt_index(abi::Rt::gc_barrier));
                }
                // [addr, value] → store。`v[i] = 5` 且元素是 optional<T> 时同样要装箱
                // （与调用点同一条 `lower_value_as` 通路，不另写一份）。
                cb_->local_get(ad);
                lower_value_as(rhs, elem, t);
                cb_->load(store_op(esize, eprim), log2_align(esize), 0);
            } else {
                // [addr, addr] → load 吃掉一个 addr 留旧值 → rhs → 运算
                // → [addr, 新值] → store。地址必须压两次：load 会消耗栈顶的那个。
                cb_->local_get(ad);
                cb_->local_get(ad);
                cb_->load(load_op(esize, eprim), log2_align(esize), 0);
                const auto got = lower_expr(rhs, t);
                coerce(*cb_, got, t);
                cb_->op(arith_op(compound_to_binary(n.op), t));
                cb_->load(store_op(esize, eprim), log2_align(esize), 0);
            }
            if (want != ValType::empty) {
                // 赋值表达式的值：回读（比 tee 少一条局部，地址反正已经算好）
                cb_->local_get(ad);
                cb_->load(load_op(esize, eprim), log2_align(esize), 0);
                return t;
            }
            return ValType::empty;
        }

        if (ast_.node(lhs).kind != NodeKind::name) {
            error(ErrCode::low_unsupported, e, "v0.1 只支持对局部变量与成员赋值");
            emit_default(want);
            return want;
        }
        const auto sym = sema_.symbols[lhs];
        const auto t = sema::to_valtype(ast_.type(ast_.node(lhs).type));
        // 模块级变量：读写走 wasm global（§6.3），没有帧槽
        if (sym.kind == sema::SymKind::global) {
            if (sym.index >= user_globals_.size()) {
                emit_default(t);
                return t;
            }
            const auto gi = user_globals_[sym.index];
            if (n.op == Op::assign) {
                lower_value_as(rhs, ast_.node(lhs).type, t);
            } else {
                cb_->global_get(gi);
                const auto got = lower_expr(rhs, t);
                coerce(*cb_, got, t);
                cb_->op(arith_op(compound_to_binary(n.op), t));
            }
            cb_->global_set(gi);
            cb_->global_get(gi);
            return t;
        }
        // 用户值类型赋值：拷贝对象本体，不能把 rhs 的地址存进 lhs（那会变成别名）。
        // 有 `operator=(inout this, that)` 就调它，否则逐成员深拷贝（§22.2）。
        if (n.op == Op::assign && ast_.node(lhs).kind == NodeKind::name &&
            sema_.symbols[lhs].kind == sema::SymKind::local &&
            ast_.type(ast_.node(lhs).type).prim == Prim::user) {
            const auto* lti = type_info(ast_.node(lhs).type);
            if (lti != nullptr && !lti->is_managed &&
                ast_.node(rhs).type == ast_.node(lhs).type) {
                const auto slot = sema_.symbols[lhs].index;
                const auto op = assign_op_of(*lti, ast_.node(lhs).type);
                if (op != kNoNode) {
                    if (auto f = func_index_.find(op); f != func_index_.end()) {
                        cb_->local_get(slot);
                        const auto got = lower_expr(rhs, ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                        cb_->call(f->second);
                    }
                } else {
                    const auto got = lower_expr(rhs, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    const auto src = scratch_local(ValType::i32);
                    if (src == kNoSlot) {
                        error(ErrCode::low_unsupported, e,
                              "内部错误：用户类型赋值需要 1 个临时局部，预扫描没算够");
                        emit_default(want);
                        return want;
                    }
                    cb_->local_set(src);
                    if (!emit_copy_value([&] { cb_->local_get(slot); },
                                         [&] { cb_->local_get(src); },
                                         ast_.node(lhs).type, e)) {
                        return ValType::empty;
                    }
                }
                if (want != ValType::empty) {
                    cb_->local_get(slot);
                    return ValType::i32;
                }
                return ValType::empty;
            }
        }
        if (n.op == Op::assign && ast_.type(ast_.node(lhs).type).prim == Prim::span_) {
            // `s = w`：视图按值复制 12 字节头（不复制元素、不释放旧缓冲）。
            cb_->local_get(sym.index);
            const auto got = lower_expr(rhs, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->i32_const(static_cast<std::int32_t>(kVectorBytes));
            cb_->call(rt_index(abi::Rt::mem_copy));
            if (want != ValType::empty) {
                cb_->local_get(sym.index);
                return ValType::i32;
            }
            return ValType::empty;
        }
        if (n.op == Op::assign && ast_.type(ast_.node(lhs).type).prim == Prim::vector_) {
            // `v = w`：深拷贝到 v 自己的缓冲（§22.11），不共享 ptr。
            cb_->local_get(sym.index);
            const auto got = lower_expr(rhs, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            if (!emit_vector_clone_call(ast_.node(lhs).type, e)) return ValType::empty;
            if (want != ValType::empty) {
                cb_->local_get(sym.index);
                return ValType::i32;
            }
            return ValType::empty;
        }
        if (n.op == Op::assign) {
            const auto got = lower_expr(rhs, t);
            coerce(*cb_, got, t);
        } else {
            cb_->local_get(sym.index);
            const auto got = lower_expr(rhs, t);
            coerce(*cb_, got, t);
            cb_->op(arith_op(compound_to_binary(n.op), t));
        }
        cb_->local_tee(sym.index);
        return t;
    }

    /// 成员赋值：地址 + 值 + store（复合赋值通过重复求地址保持栈形状）。
    auto lower_member_assign(NodeId e, NodeId lhs, NodeId rhs, ValType want) -> ValType {
        const auto& n = ast_.node(e);
        const auto& ln = ast_.node(lhs);
        // 宿主对象字段写（§9.3）：receiver 句柄 + 值 → 宿主 setter
        if (sema_.symbols[lhs].kind == sema::SymKind::host) {
            const auto hi = sema_.symbols[lhs].index;
            const auto& ref = sema_.host_refs[hi];
            const auto* hs = find_host_symbol(ref);
            if (hs == nullptr || hi >= host_func_of_ref_.size()) {
                error(ErrCode::low_unsupported, e, "内部错误：宿主字段 setter 缺少导入");
                emit_default(want);
                return want;
            }
            const auto recv = lower_expr(ln.first_child, ValType::i32);
            coerce(*cb_, recv, ValType::i32);
            const auto val_vt = hs->params.size() >= 2 ? scalar_valtype(hs->params[1])
                                                      : ValType::i32;
            const auto got = lower_expr(rhs, val_vt);
            coerce(*cb_, got, val_vt);
            cb_->call(host_func_of_ref_[hi]);
            return ValType::empty;
        }
        std::uint32_t offset = 0;
        std::uint32_t size = 4;
        Prim prim = Prim::int32;

        const bool via_this = (ln.kind == NodeKind::name);
        if (via_this) {
            const auto owner = current_func_->owner_type;
            if (owner == sema::kNoType || cur_this_slot_ == kNoSlot) {
                error(ErrCode::low_unsupported, e, "成员赋值缺少 this");
                emit_default(want);
                return want;
            }
            const auto& mem = sema_.types[owner].members[sema_.symbols[lhs].index];
            offset = mem.offset;
            size = mem.size;
            prim = ast_.type(mem.type).prim;
        } else {
            // `p->v = x`：接收者是 unique_ptr<T> 时，成员布局属于 T 而不是句柄本身
            auto owner_t = ast_.node(ln.first_child).type;
            if (ast_.type(owner_t).prim == Prim::unique_ptr_) {
                const auto pargs = ast_.type_args_at(ast_.type(owner_t).args);
                if (!pargs.empty()) owner_t = pargs[0];
            }
            const auto* ti = type_info(owner_t);
            if (ti == nullptr) {
                error(ErrCode::low_unsupported, e, "成员赋值的目标不是对象");
                emit_default(want);
                return want;
            }
            const auto& mem = ti->members[sema_.symbols[lhs].index];
            offset = mem.offset;
            size = mem.size;
            prim = ast_.type(mem.type).prim;
        }

        const auto push_addr = [&] {
            if (via_this) {
                cb_->local_get(cur_this_slot_);
            } else {
                (void)lower_expr(ln.first_child, ValType::i32);
            }
        };
        const auto t = sema::to_valtype(ast_.type(ln.type));
        const bool agg_member = prim == Prim::vector_ || prim == Prim::span_ ||
                                prim == Prim::pair_ ||
                                (prim == Prim::user && !is_managed(ln.type));

        if (n.op == Op::assign && prim == Prim::vector_) {
            // 成员容器的整体赋值同样是深拷贝（§22.11）。
            push_addr();
            cb_->i32_const(static_cast<std::int32_t>(offset));
            cb_->op(WOp::i32_add);
            const auto got = lower_expr(rhs, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            if (!emit_vector_clone_call(ln.type, e)) return ValType::empty;
            if (want != ValType::empty) {
                push_addr();
                cb_->i32_const(static_cast<std::int32_t>(offset));
                cb_->op(WOp::i32_add);
                return ValType::i32;
            }
            return ValType::empty;
        }
        if (n.op == Op::assign && agg_member && prim != Prim::vector_) {
            // 聚合成员赋值 = 值语义深拷贝（§22.11）：容器成员不能共享缓冲。
            // 用户赋值运算符优先，否则走 emit_copy_value 的递归深拷贝。
            const auto dst = scratch_local(ValType::i32);
            const auto src = scratch_local(ValType::i32);
            if (dst == kNoSlot || src == kNoSlot) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：聚合成员赋值需要 2 个临时局部，预扫描没算够");
                emit_default(want);
                return want;
            }
            push_addr();
            cb_->i32_const(static_cast<std::int32_t>(offset));
            cb_->op(WOp::i32_add);
            cb_->local_set(dst);
            const auto got = lower_expr(rhs, ValType::i32);
            coerce(*cb_, got, ValType::i32);
            cb_->local_set(src);
            const auto* mti = type_info(ln.type);
            const auto aop = mti != nullptr ? assign_op_of(*mti, ln.type) : kNoNode;
            if (aop != kNoNode) {
                if (auto f = func_index_.find(aop); f != func_index_.end()) {
                    cb_->local_get(dst);
                    cb_->local_get(src);
                    cb_->call(f->second);
                }
            } else if (!emit_copy_value([&] { cb_->local_get(dst); },
                                        [&] { cb_->local_get(src); }, ln.type, e)) {
                return ValType::empty;
            }
            if (want != ValType::empty) {
                cb_->local_get(dst);
                return ValType::i32;
            }
            return ValType::empty;
        }
        if (n.op == Op::assign) {
            // §5.1 SATB：写一个"可能是 GC 句柄"的成员槽之前，先让屏障记录旧值。
            // 旧实现根本没有这条通路（lower 里零发射点），并发标记期间 mutator 的写
            // 完全不记账——"不丢对象"靠的是标记跑得够快，不是屏障。
            const bool handle_slot =
                (prim == Prim::user && is_managed(ln.type)) || prim == Prim::optional_;
            if (handle_slot) {
                push_addr();
                cb_->i32_const(static_cast<std::int32_t>(offset));
                cb_->op(WOp::i32_add);
                cb_->i32_const(static_cast<std::int32_t>(size));
                cb_->call(rt_index(abi::Rt::gc_barrier));
            }
            push_addr();
            // `h.o = 5`：成员槽是 optional<T> 时按同一条实参通路装箱（先屏障旧值）。
            lower_value_as(rhs, ln.type, t);
            cb_->load(store_op(size, prim), log2_align(size), offset);
        } else {
            // 复合赋值：地址算两次（左值表达式在 v0.1 里无副作用，见 docs/deviations.md）
            push_addr();
            push_addr();
            cb_->load(load_op(size, prim), log2_align(size), offset);
            const auto got = lower_expr(rhs, t);
            coerce(*cb_, got, t);
            cb_->op(arith_op(compound_to_binary(n.op), t));
            cb_->load(store_op(size, prim), log2_align(size), offset);
        }
        if (want != ValType::empty) {
            push_addr();
            cb_->load(load_op(size, prim), log2_align(size), offset);
            return t;
        }
        return ValType::empty;
    }

    static auto compound_to_binary(cupel::syntax::Op op) -> cupel::syntax::Op {
        switch (op) {
            case Op::add_assign: return Op::add;
            case Op::sub_assign: return Op::sub;
            case Op::mul_assign: return Op::mul;
            case Op::div_assign: return Op::div;
            case Op::mod_assign: return Op::mod;
            default: return Op::add;
        }
    }

    auto lower_if(NodeId e, ValType want) -> ValType {
        auto cs = ast_.children(e);
        if (cs.size() < 2) {
            emit_default(want);
            return want;
        }
        const auto t = ast_.node(e).type;
        const bool produces_value = want != ValType::empty && !is_void(ast_, t);
        const auto result_type = produces_value ? sema::to_valtype(ast_.type(t)) : ValType::empty;

        // `--opt`：常量条件只生成被选中的分支。
        if (opt_.fold_constants && ast_.node(cs[0]).kind == NodeKind::bool_lit) {
            const bool take_then = ast_.node(cs[0]).a != 0;
            const auto chosen = take_then ? cs[1] : (cs.size() > 2 ? cs[2] : kNoNode);
            if (chosen == kNoNode) {
                if (produces_value) emit_default(result_type);
                return result_type;
            }
            if (produces_value) {
                if (ast_.node(chosen).kind == NodeKind::block) {
                    lower_block_value(chosen, result_type);
                } else {
                    const auto got = lower_expr(chosen, result_type);
                    coerce(*cb_, got, result_type);
                }
            } else {
                (void)lower_single_stmt(chosen);
            }
            return result_type;
        }

        const auto cond_got = lower_expr(cs[0], ValType::i32);
        coerce(*cb_, cond_got, ValType::i32);
        cb_->if_(result_type);
        push_ctrl();

        // then 分支
        if (produces_value) {
            if (ast_.node(cs[1]).kind == NodeKind::block) {
                lower_block_value(cs[1], result_type);
            } else {
                const auto got = lower_expr(cs[1], result_type);
                coerce(*cb_, got, result_type);
            }
        } else {
            if (lower_single_stmt(cs[1])) { /* 终结语句 */ }
        }

        // else 分支：无 else 且不产值的 if 不发射 else 标记（省 1 字节，结构更干净）
        const bool has_else = cs.size() > 2;
        if (has_else || produces_value) {
            cb_->else_();
            if (has_else) {
                if (produces_value) {
                    if (ast_.node(cs[2]).kind == NodeKind::block) {
                        lower_block_value(cs[2], result_type);
                    } else {
                        const auto got = lower_expr(cs[2], result_type);
                        coerce(*cb_, got, result_type);
                    }
                } else {
                    (void)lower_single_stmt(cs[2]);
                }
            } else {
                emit_default(result_type);
            }
        }

        cb_->end();
        pop_ctrl();
        return result_type;
    }

    /// 分支里的"单个语句/嵌套 if/块"统一入口；返回是否终结。
    auto lower_single_stmt(NodeId s) -> bool {
        const auto& n = ast_.node(s);
        if (n.kind == NodeKind::block) {
            lower_block_stmts(s);
            return false;
        }
        if (n.kind == NodeKind::if_expr) {
            (void)lower_expr(s, ValType::empty);
            return false;
        }
        return lower_stmt(s);
    }

    auto lower_call(NodeId e, ValType want, std::uint32_t sret_hint = kNoSlot) -> ValType {
        auto cs = ast_.children(e);
        const auto callee = cs[0];
        const auto sym = sema_.symbols[callee];
        if (sym.kind == sema::SymKind::builtin) {
            const auto bi = static_cast<sema::Builtin>(sym.index);
            return lower_builtin_call(e, bi, cs);
        }
        if (sym.kind == sema::SymKind::host) {
            // 宿主注册的自由函数（§9）：实参位模式直接上栈，零封送。
            if (sym.index >= host_func_of_ref_.size() ||
                host_func_of_ref_[sym.index] == kNoImport) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：宿主函数没有对应的 import（预扫描漏了）");
                emit_default(want);
                return want;
            }
            const auto& ref = sema_.host_refs[sym.index];
            const auto* hs = find_host_symbol(ref);
            if (hs == nullptr) {
                emit_default(want);
                return want;
            }
            // 宿主方法调用：接收者（对象句柄）作为隐藏的第一个实参
            std::size_t first_arg = 0;
            bool member_call = false;
            if (ast_.node(callee).kind == NodeKind::member) {
                const auto recv = lower_expr(ast_.node(callee).first_child, ValType::i32);
                coerce(*cb_, recv, ValType::i32);
                first_arg = 1;
                member_call = true;
            }
            for (std::size_t i = first_arg; i < hs->params.size(); ++i) {
                const auto arg_index = member_call ? i : i + 1;
                const auto arg = (arg_index < cs.size()) ? cs[arg_index] : kNoNode;
                if (hs->params[i] == abi::Scalar::handle) {
                    const auto got = lower_expr(arg, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    continue;
                }
                if (hs->params[i] == abi::Scalar::callback) {
                    // 宿主回调：把脚本函数索引作为 i32 传过去（VM 侧投递队列）。
                    std::uint32_t fi = 0;
                    if (arg != kNoNode && ast_.node(arg).kind == NodeKind::name) {
                        const auto sym2 = sema_.symbols[arg];
                        if (sym2.kind == sema::SymKind::func) {
                            // SymKind::func 的 index 是函数声明的 NodeId。
                            const auto decl = sym2.index;
                            if (auto f = func_index_.find(decl); f != func_index_.end()) {
                                fi = f->second;
                            }
                        }
                    }
                    cb_->i32_const(static_cast<std::int32_t>(fi));
                    continue;
                }
                const auto want_vt = scalar_valtype(hs->params[i]);
                const auto got = lower_expr(arg, want_vt);
                coerce(*cb_, got, want_vt);
            }
            cb_->call(host_func_of_ref_[sym.index]);
            if (hs->results.empty()) return ValType::empty;
            if (hs->results.size() == 1) return scalar_valtype(hs->results[0]);
            // §9.4 多返回值：导入签名交回两个 wasm 结果，这里按 schema 顺序写进
            // `std::pair` 载体（表达式值 = 载体地址）。每个结果按自己的宽度存，
            // 不做位拼接 —— 类型来自 schema，sema 已据此把调用点定成 pair<A,B>。
            const auto pair_t = ast_.node(e).type;
            const auto parts = ast_.type_args_at(ast_.type(pair_t).args);
            if (hs->results.size() != 2 || ast_.type(pair_t).prim != Prim::pair_ ||
                parts.size() != 2) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：宿主多返回值缺少 std::pair 载体（sema 未按 pair 定型）");
                for (std::size_t k = 0; k < hs->results.size(); ++k) cb_->op(WOp::drop);
                emit_default(want);
                return want;
            }
            // 目的地址：`x := mod::f()` 直接把 x 的存储当载体（NRVO 同款零拷贝）；
            // 其它表达式位置退回一个帧内临时槽。
            std::uint32_t dst = sret_hint;
            if (dst == kNoSlot) {
                const auto oi = add_temp_slot(e, pair_t);
                dst = obj_slots_[oi].ptr_slot;
            }
            const auto s1 = scratch_local(scalar_valtype(hs->results[1]));
            const auto s0 = scratch_local(scalar_valtype(hs->results[0]));
            if (s0 == kNoSlot || s1 == kNoSlot) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：宿主多返回值需要 2 个临时局部，预扫描没算够");
                cb_->op(WOp::drop);
                cb_->op(WOp::drop);
                emit_default(want);
                return want;
            }
            // 栈顶是第二个结果：先落临时局部，再按 pair 布局写回载体。
            cb_->local_set(s1);
            cb_->local_set(s0);
            const auto off1 = pair_second_offset(pair_t);
            for (std::uint32_t k = 0; k < 2; ++k) {
                const auto field = parts[k];
                cb_->local_get(dst);
                cb_->local_get(k == 0 ? s0 : s1);
                const auto size = type_size(field);
                cb_->load(store_op(size, ast_.type(field).prim), log2_align(size),
                          k == 0 ? 0u : off1);
            }
            cb_->local_get(dst);
            return ValType::i32;
        }
        // 成员函数：先压接收者，再落实参
        if (sym.kind == sema::SymKind::method) {
            return lower_method_call(e, callee, cs, sym.index);
        }
        if (sym.kind == sema::SymKind::ctor) {
            // `@managed`：对象分配在 GC 堆上，表达式的结果是 4 字节句柄（§5）。
            // 与 unique_ptr 的差别只有两点：分配走 gc_alloc、没有 delete；
            // 析构函数不在这里调用，它被登记成 finalizer（§22.6）。
            const auto ctor_type = ast_.node(e).type;
            if (is_managed(ctor_type)) {
                const auto* ti = type_info(ctor_type);
                const auto size = ti != nullptr ? ti->size : 4u;
                const auto slot = scratch_local(ValType::i32);
                if (slot == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：@managed 构造需要 1 个临时局部，预扫描没算够");
                    emit_default(want);
                    return want;
                }
                std::int32_t fin = 0;
                if (ti != nullptr && ti->dtor != kNoNode) {
                    if (auto f = func_index_.find(ti->dtor); f != func_index_.end()) {
                        fin = static_cast<std::int32_t>(f->second);
                    }
                }
                cb_->i32_const(static_cast<std::int32_t>(size));
                cb_->i32_const(fin);
                cb_->i32_const(static_cast<std::int32_t>(layout_id(ctor_type)));
                cb_->call(rt_index(abi::Rt::alloc_graph));
                cb_->local_set(slot);
                ObjSlot cell{};
                cell.ptr_slot = slot;
                emit_member_defaults(cell, ti);
                if (auto f = func_index_.find(sym.index); f != func_index_.end()) {
                    cb_->local_get(slot);
                    auto params = ctor_params(sym.index);
                    for (std::size_t i = 0; i + 1 < cs.size(); ++i) {
                        const auto arg_vt =
                            i < params.size()
                                ? sema::to_valtype(ast_.type(ast_.node(params[i]).b))
                                : ValType::i32;
                        lower_value_as(cs[i + 1],
                                       i < params.size() ? ast_.node(params[i]).b
                                                         : kInvalidType,
                                       arg_vt,
                                       i < params.size() ? ast_.node(params[i]).pass : Pass::in);
                    }
                    cb_->call(f->second);
                }
                cb_->local_get(slot);
                // 句柄已经压到栈上，暂存槽必须立刻清零：留在局部里的旧句柄会被
                // 保守根扫描当成活引用，让这个对象永远不可回收（§5.3 的代价）。
                cb_->i32_const(0);
                cb_->local_set(slot);
                return ValType::i32;
            }
            // 表达式位置的构造（实参、容器元素……）：分配一个帧内临时对象，
            // 生命周期跟随所在作用域（§15.4 施工差异：v0.1 不做语句级临时析构）。
            const auto oi = add_temp_slot(e, ast_.node(e).type);
            const ObjSlot o = obj_slots_[oi];
            const auto* ti = type_info(o.type);
            emit_temp_address(o);
            cb_->i32_const(0);
            cb_->local_set(o.live_local);
            emit_zero_init(o, ti ? ti->size : 4u);
            emit_member_defaults(o, ti);
            // @value 且没有显式零参构造时，sema 仍把它认作"构造调用"，
            // 但并没有对应的函数可调 —— 零初始化 + 成员默认值就是默认构造的结果。
            auto f = func_index_.find(sym.index);
            if (f == func_index_.end()) {
                cb_->i32_const(1);
                cb_->local_set(o.live_local);
                scopes_.back().push_back(oi);
                cb_->local_get(o.ptr_slot);
                return ValType::i32;
            }
            cb_->local_get(o.ptr_slot);
            auto params = ctor_params(sym.index);
            for (std::size_t i = 0; i + 1 < cs.size(); ++i) {
                const auto want_vt = i < params.size()
                                         ? sema::to_valtype(ast_.type(ast_.node(params[i]).b))
                                         : ValType::i32;
                lower_value_as(cs[i + 1],
                               i < params.size() ? ast_.node(params[i]).b : kInvalidType,
                               want_vt,
                               i < params.size() ? ast_.node(params[i]).pass : Pass::in);
            }
            cb_->call(f->second);
            cb_->i32_const(1);
            cb_->local_set(o.live_local);
            scopes_.back().push_back(oi);
            cb_->local_get(o.ptr_slot);
            return ValType::i32;
        }
        // 函数类型的局部变量 / 闭包捕获的函数值：间接调用
        // （`call_indirect` 从栈顶弹 funcref，再弹实参）。
        if ((sym.kind == sema::SymKind::local || sym.kind == sema::SymKind::capture) &&
            ast_.type(ast_.node(callee).type).prim == Prim::function_) {
            const auto fn_type = ast_.node(callee).type;
            const auto sig = ast_.type_args_at(ast_.type(fn_type).args);
            if (sig.empty()) {
                error(ErrCode::low_unsupported, callee, "函数类型缺少签名");
                emit_default(want);
                return want;
            }
            for (std::size_t i = 0; i + 1 < cs.size(); ++i) {
                const auto want_vt = sema::to_valtype(ast_.type(sig[i]));
                lower_value_as(cs[i + 1], sig[i], want_vt);
            }
            if (sym.kind == sema::SymKind::capture) {
                // 捕获的函数值：从闭包环境里读出（4 字节句柄/表槽）。
                if (env_local_ == kNoSlot) {
                    error(ErrCode::low_unsupported, callee,
                          "内部错误：捕获函数值的调用缺少闭包环境局部");
                    cb_->i32_const(0);
                } else {
                    cb_->local_get(env_local_);
                    cb_->load(WOp::i32_load, 2, sym.index);
                }
            } else {
                cb_->local_get(sym.index);
            }
            if (has_closures_ && closure_env_global_ != kNoSlot) {
                // §2.9：调用前把闭包环境写进模块全局——必须在**实参求值之后**、紧贴
                // call_indirect，中间不能再有调用（实参里的调用可能改这个全局）。
                const auto tmp = scratch_local(ValType::i32);
                if (tmp == kNoSlot) {
                    error(ErrCode::low_unsupported, callee,
                          "内部错误：间接调用需要 1 个临时局部，预扫描没算够");
                } else {
                    cb_->local_set(tmp);
                    emit_closure_env_set(tmp);
                    // 表槽号 = tagged ? 记录[0] : 原值。
                    // select 返回**先压入**的那个操作数（cond 为真时），所以先压记录里的
                    // 代码入口、再压原值；非闭包分支多读的 mem[槽号] 落在低地址上，无害。
                    cb_->local_get(tmp);
                    cb_->i32_const(std::bit_cast<std::int32_t>(~kClosureTag));
                    cb_->op(WOp::i32_and);
                    cb_->load(WOp::i32_load, 2, 0);
                    cb_->local_get(tmp);
                    cb_->local_get(tmp);
                    emit_is_closure_tag();
                    cb_->select();
                }
            }
            cb_->call_indirect(funcref_sig_index(fn_type), funcref_table_);
            const auto ret = sig.back();
            return ast_.type(ret).prim == Prim::void_ ? ValType::empty
                                                      : sema::to_valtype(ast_.type(ret));
        }
        if (sym.kind != sema::SymKind::func) {
            error(ErrCode::sema_call_non_function, callee, "调用目标不是函数");
            emit_default(want);
            return want;
        }
        const auto decl = sym.index;
        auto it = func_index_.find(decl);
        if (it == func_index_.end()) {
            error(ErrCode::low_unsupported, callee, "内部错误：函数索引缺失");
            emit_default(want);
            return want;
        }
        const auto& ft = func_types_[decl];
        const auto formal = ctor_params(decl);
        // sret 目标的最后一个形参是隐藏的返回地址，不对应源语言的实参
        const bool callee_sret = sret_funcs_.contains(decl);
        // §22.3.1 第 5 条 + F22：标量 out 形参不是 wasm 参数；标量 inout 形参是
        // wasm 参数（读入）**并且**是结果（写回）。两者的值都在 call 之后处理。
        const sema::FuncInfo* callee_info = nullptr;
        if (const auto ci = func_info_.find(decl); ci != func_info_.end()) {
            callee_info = ci->second;
        }
        const auto out_count = callee_info != nullptr ? callee_info->out_params.size() : 0u;
        const auto inout_count =
            callee_info != nullptr ? callee_info->inout_params.size() : 0u;
        const auto is_scalar_out = [&](NodeId p) {
            if (callee_info == nullptr) return false;
            return std::find(callee_info->out_params.begin(), callee_info->out_params.end(),
                             p) != callee_info->out_params.end();
        };
        const auto is_scalar_inout = [&](NodeId p) {
            if (callee_info == nullptr) return false;
            return std::find(callee_info->inout_params.begin(),
                             callee_info->inout_params.end(), p) !=
                   callee_info->inout_params.end();
        };
        std::vector<std::uint32_t> moved_live;
        // 变长参数：调用点把全部实参收进临时 vector<T>，只压一个头地址。
        if (variadic_funcs_.contains(decl)) {
            const auto params = ctor_params(decl);
            const auto vt = params.empty() ? kInvalidType : ast_.node(params.back()).b;
            const auto addr = scratch_local(ValType::i32);
            if (addr == kNoSlot || vt == kInvalidType) {
                error(ErrCode::low_unsupported, e,
                      "内部错误：变长调用需要 1 个临时局部，预扫描没算够");
                emit_default(want);
                return want;
            }
            const auto vi = ast_.make(NodeKind::vector_init, ast_.node(e).span);
            ast_.node(vi).type = vt;
            for (std::size_t k = 1; k < cs.size(); ++k) ast_.add_child(vi, cs[k]);
            emit_vector_init_at(addr, vi);
            cb_->local_get(addr);
            if (callee_sret) {
                if (sret_hint != kNoSlot) {
                    cb_->local_get(sret_hint);
                } else {
                    const auto oi = add_temp_slot(e, sret_type_of(decl));
                    cb_->local_get(obj_slots_[oi].ptr_slot);
                }
                cb_->call(it->second);
                return ValType::i32;
            }
            cb_->call(it->second);
            // F22：多值返回的 N 个结果已按序留在栈上；调用点（解包 / return 转发）
            // 自己知道 arity，这里返回 empty 只表示"没有单值结果"。
            if (ft.results.size() > 1) return ValType::empty;
            return ft.results.empty() ? ValType::empty : ft.results[0];
        }
        // UFCS 降级：`x.f(a)` 已被 sema 解析成自由函数 `f`，第一个实参是 receiver。
        const bool ufcs_call = ast_.node(callee).kind == NodeKind::member;
        // 按**源语言形参顺序**求值实参；标量 out 形参跳过（不是 wasm 参数），
        // 标量 inout 形参照常压值（它是 wasm 参数，调用前读入），两者都记住实参
        // 结点，call 之后按相反顺序把结果写回。
        std::vector<NodeId> out_args{};
        std::vector<NodeId> inout_args{};
        const auto arg_of = [&](std::size_t i) -> NodeId {
            if (ufcs_call) {
                if (i == 0) return ast_.node(callee).first_child;  // receiver
                return (i < cs.size()) ? cs[i] : kNoNode;
            }
            auto a = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
            if (a == kNoNode && i < formal.size()) a = ast_.node(formal[i]).first_child;
            return a;
        };
        std::size_t wasm_arg = 0;
        // 尾随的 out 形参在 wasm 形参用完**之后**也要继续登记（它们本来就没有参数位）；
        // 只有"非 out 形参"多出来时（类型包展开失败会残留源结点）才停止降级实参。
        const auto wasm_param_count =
            callee_sret ? ft.params.size() - 1 : ft.params.size();
        for (std::size_t i = 0; i < formal.size(); ++i) {
            const auto arg = arg_of(i);
            const auto pass = ast_.node(formal[i]).pass;
            if (is_scalar_out(formal[i])) {
                out_args.push_back(arg);
                continue;
            }
            if (wasm_arg >= wasm_param_count) break;
            if (is_scalar_inout(formal[i])) inout_args.push_back(arg);
            lower_value_as(arg, ast_.node(formal[i]).b, ft.params[wasm_arg], pass);
            ++wasm_arg;
            // `move` 形参：所有权转交，调用返回后源对象不再有析构责任
            //（cpp2 的 definite last use：此后使用源对象本身即错误）。
            if (pass == Pass::move_ && arg != kNoNode &&
                ast_.node(arg).kind == NodeKind::name) {
                if (auto* o = find_obj_by_slot(sema_.symbols[arg].index);
                    o != nullptr && o->live_local != kNoSlot) {
                    moved_live.push_back(o->live_local);
                }
            }
        }
        std::uint32_t dst = kNoSlot;
        if (callee_sret) {
            // 目的地址：优先由调用者指定（`x := f()` 直接把 x 的存储给 f，
            // 这就是 NRVO —— 没有临时对象、没有搬移，§22.4 零开销）；
            // 其它位置（实参、嵌套表达式）退回一个帧内临时槽。
            if (sret_hint != kNoSlot) {
                dst = sret_hint;
            } else {
                const auto oi = add_temp_slot(e, sret_type_of(decl));
                dst = obj_slots_[oi].ptr_slot;
            }
            cb_->local_get(dst);
        }
        cb_->call(it->second);
        for (auto l : moved_live) {
            cb_->i32_const(0);
            cb_->local_set(l);
        }
        // 结果栈序 = [显式返回值?, out1..outM, inout1..inoutN]；栈顶是最后一个
        // inout，逆序写回：先 inout 组（逆序），再 out 组（逆序）。
        const auto explicit_results = ft.results.size() - out_count - inout_count;
        const auto write_back = [&](NodeId a, ValType src_vt, const char* what) {
            if (a == kNoNode || ast_.node(a).kind != NodeKind::name) {
                error(ErrCode::low_unsupported, a == kNoNode ? e : a,
                      std::format("内部错误：标量 {} 实参不是变量（sema 未拦截）", what));
                cb_->op(WOp::drop);
                return;
            }
            const auto osym = sema_.symbols[a];
            const auto dst_vt = sema::to_valtype(ast_.type(ast_.node(a).type));
            if (osym.kind == sema::SymKind::local) {
                coerce(*cb_, src_vt, dst_vt);
                cb_->local_set(osym.index);
            } else if (osym.kind == sema::SymKind::global &&
                       osym.index < user_globals_.size()) {
                coerce(*cb_, src_vt, dst_vt);
                cb_->global_set(user_globals_[osym.index]);
            } else {
                error(ErrCode::low_unsupported, a,
                      std::format("内部错误：标量 {} 实参不是局部/模块级变量"
                                  "（sema 未拦截）",
                                  what));
                cb_->op(WOp::drop);
            }
        };
        for (std::size_t i = inout_args.size(); i-- > 0;) {
            write_back(inout_args[i], ft.results[explicit_results + out_count + i], "inout");
        }
        for (std::size_t i = out_args.size(); i-- > 0;) {
            write_back(out_args[i], ft.results[explicit_results + i], "out");
        }
        if (callee_sret) {
            // 目标函数本身返回 void（对象是通过隐藏形参搬出去的），
            // 但对源语言来说这个表达式"是一个对象地址"：把地址留到栈上，
            // 后续 coerce/drop/成员访问都能照常处理。
            cb_->local_get(dst);
            return ValType::i32;
        }
        if (explicit_results == 0) return ValType::empty;
        if (explicit_results == 1) return ft.results[0];  // 显式返回值仍在栈上
        return ValType::empty;  // F22 多值：结果已在栈上
    }

    auto lower_method_call(NodeId e, NodeId callee, const std::vector<NodeId>& cs,
                           std::uint32_t decl) -> ValType {
        (void)e;  // 调用点节点目前只用于诊断；保留参数以匹配其它 lower_* 形态
        const auto& fn = ast_.node(callee);
        // 虚派发（§8）：方法声明属于 @interface ⇒ 按对象头里的方法表走 call_indirect。
        // **必须排在 func_index_ 查询之前**：纯虚成员没有函数体，根本不在函数索引里。
        // 接收者先求出来存进临时局部：实参求值会压栈，接收者必须留到算槽号时。
        if (fn.kind == NodeKind::member) {
            if (auto vs = virtual_slot_of(decl); vs) {
                const auto obj = scratch_local(ValType::i32);
                if (obj == kNoSlot) {
                    error(ErrCode::low_unsupported, callee,
                          "内部错误：虚调用需要 1 个临时局部，预扫描没算够");
                    return ValType::empty;
                }
                emit_receiver_addr(callee);
                cb_->local_set(obj);
                cb_->local_get(obj);  // this
                const auto vparams = ctor_params(decl);
                for (std::size_t i = 0; i < vparams.size(); ++i) {
                    auto arg = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
                    if (arg == kNoNode) arg = ast_.node(vparams[i]).first_child;
                    const auto want = sema::to_valtype(ast_.type(ast_.node(vparams[i]).b));
                    lower_value_as(arg, ast_.node(vparams[i]).b, want,
                                   ast_.node(vparams[i]).pass);
                }
                cb_->local_get(obj);
                cb_->load(WOp::i32_load, 2, 0);  // vptr
                cb_->load(WOp::i32_load, 2, vs->second * 4);  // 槽号
                cb_->call_indirect(signature_type_index(decl));
                const auto vret = ast_.node(decl).b;
                return is_void(ast_, vret) ? ValType::empty
                                           : sema::to_valtype(ast_.type(vret));
            }
        }
        auto fit = func_index_.find(decl);
        if (fit == func_index_.end()) {
            error(ErrCode::low_unsupported, callee, "内部错误：成员函数索引缺失");
            return ValType::empty;
        }
        if (fn.kind == NodeKind::member) {
            emit_receiver_addr(callee);  // 接收者地址
        } else {
            if (cur_this_slot_ == kNoSlot) {
                error(ErrCode::low_unsupported, callee, "隐式 this 调用只能出现在成员函数里");
                return ValType::empty;
            }
            cb_->local_get(cur_this_slot_);
        }
        const auto params = ctor_params(decl);  // 与"去掉 this 的形参表"同形
        for (std::size_t i = 0; i < params.size(); ++i) {
            auto arg = (i + 1 < cs.size()) ? cs[i + 1] : kNoNode;
            if (arg == kNoNode) arg = ast_.node(params[i]).first_child;
            const auto want = sema::to_valtype(ast_.type(ast_.node(params[i]).b));
            lower_value_as(arg, ast_.node(params[i]).b, want, ast_.node(params[i]).pass);
        }
        cb_->call(fit->second);
        const auto ret = ast_.node(decl).b;
        return is_void(ast_, ret) ? ValType::empty : sema::to_valtype(ast_.type(ret));
    }

    auto lower_builtin_call(NodeId e, sema::Builtin bi, const std::vector<NodeId>& cs)
        -> ValType {
        switch (bi) {
            case sema::Builtin::thread_spawn: {
                // `thread::spawn(f, args...)`：创建 thread 型执行体（独立全局视图）。
                if (cs.size() < 2) {
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto fsym = sema_.symbols[cs[1]];
                auto fit = fsym.kind == sema::SymKind::func ? func_index_.find(fsym.index)
                                                            : func_index_.end();
                if (fit == func_index_.end()) {
                    error(ErrCode::low_unsupported, cs[1],
                          "thread::spawn 的目标函数没有函数体（索引缺失）");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto& ft = func_types_[fsym.index];
                // 标量 out 靠调用方局部接收回写值；新执行体没有"调用方局部"这层关系。
                if (const auto ci = func_info_.find(fsym.index);
                    ci != func_info_.end() &&
                    (!ci->second->out_params.empty() ||
                     !ci->second->inout_params.empty())) {
                    error(ErrCode::low_unsupported, cs[1],
                          "thread::spawn 的入口不能有标量 out/inout 参数"
                          "（跨执行体没有调用方局部可写回）");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto nargs = static_cast<std::uint32_t>(ft.params.size());
                const auto fparams = ctor_params(fsym.index);
                const auto buf = scratch_local(ValType::i32);
                if (buf == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：thread::spawn 需要 1 个临时局部，预扫描没算够");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                cb_->i32_const(static_cast<std::int32_t>(nargs * 8u));
                // §22.1 第三本账：thread::spawn 的实参缓冲由 fiber_new 接手，
                // 脚本侧不持有地址 ⇒ 运行时内部对象，走 `alloc_runtime`。
                cb_->call(rt_index(abi::Rt::alloc_runtime));
                cb_->local_set(buf);
                for (std::uint32_t i = 0; i < nargs; ++i) {
                    const auto arg = (i + 2 < cs.size()) ? cs[i + 2] : kNoNode;
                    cb_->local_get(buf);
                    lower_value_as(arg,
                                   i < fparams.size() ? ast_.node(fparams[i]).b
                                                      : kInvalidType,
                                   ft.params[i],
                                   i < fparams.size() ? ast_.node(fparams[i]).pass : Pass::in);
                    if (ft.params[i] == ValType::i32) {
                        cb_->op(WOp::i64_extend_i32_u);
                    }
                    cb_->load(WOp::i64_store, 3, i * 8u);
                }
                cb_->local_get(buf);
                cb_->i32_const(static_cast<std::int32_t>(fit->second));
                cb_->i32_const(static_cast<std::int32_t>(nargs));
                cb_->i32_const(1);  // thread：独立全局视图
                cb_->call(rt_index(abi::Rt::fiber_new));
                return ValType::i32;
            }
            case sema::Builtin::thread_detach: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::thread_detach));
                }
                return ValType::empty;
            }
            case sema::Builtin::thread_list: {
                cb_->call(rt_index(abi::Rt::thread_list));
                return ValType::i32;
            }
            case sema::Builtin::thread_name: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::thread_name));
                    return ValType::i32;
                }
                cb_->call(rt_index(abi::Rt::thread_list));
                return ValType::i32;
            }
            case sema::Builtin::thread_set_name: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member && cs.size() >= 2) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    const auto arg = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, arg, ValType::i32);
                    cb_->call(rt_index(abi::Rt::thread_set_name));
                }
                return ValType::empty;
            }
            case sema::Builtin::thread_park:
            case sema::Builtin::thread_unpark: {
                // §6.1：`t.park()` / `t.unpark()` —— 接收者只是"许可槽"，park 阻塞的是
                // **当前**线程（与 Go 的 park/unpark 一致）。实参 0 个，返回 void。
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(bi == sema::Builtin::thread_park
                                           ? abi::Rt::thread_park
                                           : abi::Rt::thread_unpark));
                }
                return ValType::empty;
            }
            case sema::Builtin::thread_cancel:
            case sema::Builtin::thread_blocking: {
                // §6.9：`t.cancel()` 置目标 token 的取消标志；`t.blocking()` 是**当前**
                // 线程的 entersyscall 申报（接收者只提供 API 形状，与 `t.park()` 同）。
                // 两者都返回 void，导入签名 (i32) -> ()。
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(bi == sema::Builtin::thread_cancel
                                           ? abi::Rt::thread_cancel
                                           : abi::Rt::thread_blocking));
                }
                return ValType::empty;
            }
            case sema::Builtin::thread_id: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::thread_id));
                    return ValType::i64;
                }
                cb_->i64_const(0);
                return ValType::i64;
            }
            case sema::Builtin::thread_current_id: {
                cb_->call(rt_index(abi::Rt::thread_current_id));
                return ValType::i64;
            }
            case sema::Builtin::thread_joinable: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::thread_joinable));
                    return ValType::i32;
                }
                cb_->i32_const(0);
                return ValType::i32;
            }
            case sema::Builtin::thread_join: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::fiber_join));
                    cb_->op(WOp::drop);
                }
                return ValType::empty;
            }
            case sema::Builtin::timer_after: {
                // `std::after(ms)`：毫秒数求值后交给运行时建一个定时通道
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::timer_after));
                return ValType::i32;
            }
            case sema::Builtin::chan_close:
            case sema::Builtin::chan_len:
            case sema::Builtin::chan_cap: {
                // 接收者是通道句柄（i32）：只以成员调用形式出现（sema 已保证）
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (bi == sema::Builtin::chan_close) {
                    cb_->call(rt_index(abi::Rt::chan_close));
                    return ValType::empty;
                }
                cb_->call(rt_index(bi == sema::Builtin::chan_len ? abi::Rt::chan_len
                                                                 : abi::Rt::chan_cap));
                return ValType::i32;
            }
            case sema::Builtin::atomic_wait:
            case sema::Builtin::atomic_notify_one:
            case sema::Builtin::atomic_notify_all: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto gi = global_index_of(recv);
                if (gi == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "std::atomic 的 wait/notify 只支持模块级变量");
                    return ValType::empty;
                }
                cb_->i32_const(static_cast<std::int32_t>(gi));
                if (bi == sema::Builtin::atomic_wait) {
                    if (cs.size() > 1) {
                        const auto got = lower_expr(cs[1], ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                    } else {
                        cb_->i64_const(0);
                    }
                    if (cs.size() > 2) {
                        const auto got = lower_expr(cs[2], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(-1);
                    }
                    cb_->call(rt_index(abi::Rt::atomic_wait));
                } else {
                    cb_->i32_const(bi == sema::Builtin::atomic_notify_one ? 1 : 1'000'000);
                    cb_->call(rt_index(abi::Rt::atomic_notify));
                }
                return ValType::empty;
            }
            case sema::Builtin::atomic_fetch_and:
            case sema::Builtin::atomic_fetch_or:
            case sema::Builtin::atomic_fetch_xor: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto gi = global_index_of(recv);
                if (gi == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "std::atomic 的 fetch_and/or/xor 只支持模块级变量");
                    return ValType::i64;
                }
                cb_->i32_const(static_cast<std::int32_t>(gi));
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::atomic_fetch_and
                                       ? abi::Rt::atomic_and
                                       : (bi == sema::Builtin::atomic_fetch_or
                                              ? abi::Rt::atomic_or
                                              : abi::Rt::atomic_xor)));
                return ValType::i64;
            }
            case sema::Builtin::atomic_exchange:
            case sema::Builtin::atomic_cas: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto gi = global_index_of(recv);
                if (gi == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "std::atomic 的 exchange/compare_exchange 只支持模块级变量");
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                cb_->i32_const(static_cast<std::int32_t>(gi));
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                } else {
                    cb_->i64_const(0);
                }
                if (bi == sema::Builtin::atomic_cas) {
                    if (cs.size() > 2) {
                        const auto got = lower_expr(cs[2], ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                    } else {
                        cb_->i64_const(0);
                    }
                    cb_->call(rt_index(abi::Rt::atomic_cas));
                    return ValType::i32;
                }
                cb_->call(rt_index(abi::Rt::atomic_exchange));
                return ValType::i64;
            }
            case sema::Builtin::atomic_fetch_add:
            case sema::Builtin::atomic_fetch_sub:
            case sema::Builtin::atomic_load:
            case sema::Builtin::atomic_store: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto gi = global_index_of(recv);
                if (gi == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "std::atomic 的成员调用只支持模块级变量（v0.3 边界）");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                if (bi == sema::Builtin::atomic_load) {
                    cb_->global_get(gi);
                    return ValType::i64;
                }
                const auto arg = cs.size() > 1 ? cs[1] : kNoNode;
                if (bi == sema::Builtin::atomic_store) {
                    const auto got = lower_expr(arg, ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                    cb_->global_set(gi);
                    return ValType::empty;
                }
                // fetch_add：单条运行时指令完成读改写（协作调度下不能在 get/set 之间被切换）。
                cb_->i32_const(static_cast<std::int32_t>(gi));
                const auto got = lower_expr(arg, ValType::i64);
                coerce(*cb_, got, ValType::i64);
                if (bi == sema::Builtin::atomic_fetch_sub) {
                    cb_->i64_const(-1);
                    cb_->op(WOp::i64_mul);
                }
                cb_->call(rt_index(abi::Rt::atomic_rmw));
                return ValType::i64;
            }
            case sema::Builtin::cv_wait: {
                // `cv.wait(guard, pred)`：谓词循环；未就绪时 cv_wait 阻塞/让出，
                // 返回后重新求值谓词（跨 worker 用信号量唤醒）。
                const auto exit_level = level();
                cb_->block(ValType::empty);
                push_ctrl();
                cb_->loop(ValType::empty);
                push_ctrl();
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                std::uint32_t pf = 0;
                bool has_pred = false;
                if (cs.size() > 2) {
                    const auto psym = sema_.symbols[cs[2]];
                    if (psym.kind == sema::SymKind::func) {
                        if (auto it = func_index_.find(psym.index); it != func_index_.end()) {
                            pf = it->second;
                            has_pred = true;
                        }
                    }
                }
                if (!has_pred) {
                    error(ErrCode::low_unsupported, cs.size() > 2 ? cs[2] : e,
                          "cv.wait 的谓词必须是函数名或无捕获 lambda（v0.3 边界）");
                    cb_->i32_const(1);
                } else {
                    cb_->call(pf);
                }
                cb_->if_(ValType::empty);  // 谓词为真 → 退出等待
                push_ctrl();
                cb_->br(static_cast<std::uint32_t>(level() - 1 - exit_level));
                cb_->end();
                pop_ctrl();
                // cv 语义：等待时释放 guard（句柄即互斥量本身，见 lock_new），
                // 唤醒后重新加锁再回去求值谓词。不加这两步就会「持锁等待」，
                // 让出时会与唤醒方争同一把锁而死锁（scheduler.md §8）。
                if (cs.size() > 1) {
                    (void)lower_expr(cs[1], ValType::i32);
                    cb_->call(rt_index(abi::Rt::mutex_unlock));
                }
                (void)lower_expr(recv, ValType::i32);
                cb_->i32_const(0);  // ready=false：真正阻塞/让出
                cb_->call(rt_index(abi::Rt::cv_wait));
                if (cs.size() > 1) {
                    (void)lower_expr(cs[1], ValType::i32);
                    cb_->call(rt_index(abi::Rt::mutex_lock));
                }
                cb_->br(0);  // 重新求值谓词
                cb_->end();
                pop_ctrl();
                cb_->end();
                pop_ctrl();
                return ValType::empty;
            }
            case sema::Builtin::cv_notify_one: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::cv_notify));
                return ValType::empty;
            }
            case sema::Builtin::check_assert: {
                // `check(cond, msg)`：不参与逐字节比对，失败 = 打印消息 + 陷阱（退出码 1）。
                const auto cond = cs.size() > 1 ? cs[1] : kNoNode;
                const auto got = lower_expr(cond, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->op(WOp::i32_eqz);
                cb_->if_(ValType::empty);
                push_ctrl();
                if (cs.size() > 2) {
                    const auto& mn = ast_.node(cs[2]);
                    if (mn.kind == NodeKind::string_lit) {
                        emit_print_str(ast_.string_at(mn.a));
                    } else {
                        const auto m = lower_expr(cs[2], ValType::i32);
                        coerce(*cb_, m, ValType::i32);
                        cb_->call(rt_index(abi::Rt::print_str));
                    }
                }
                cb_->i32_const(1);
                cb_->call(rt_index(abi::Rt::trap));
                cb_->end();
                pop_ctrl();
                return ValType::empty;
            }
            case sema::Builtin::panic_fatal: {
                // panic([msg])：打印可选消息后终止（退出码 1）。
                if (cs.size() > 1) {
                    const auto& mn = ast_.node(cs[1]);
                    if (mn.kind == NodeKind::string_lit) {
                        emit_print_str(ast_.string_at(mn.a));
                    } else {
                        const auto m = lower_expr(cs[1], ValType::i32);
                        coerce(*cb_, m, ValType::i32);
                        cb_->call(rt_index(abi::Rt::print_str));
                    }
                } else {
                    emit_print_str("panic");
                }
                cb_->i32_const(1);
                cb_->call(rt_index(abi::Rt::trap));
                return ValType::empty;
            }
            case sema::Builtin::format_call: {
                if (cs.size() < 2 || ast_.node(cs[1]).kind != NodeKind::string_lit) {
                    emit_default(ValType::i32);
                    return ValType::empty;
                }
                const auto fmt = ast_.string_at(ast_.node(cs[1]).a);
                std::vector<std::string> segs{};
                std::vector<std::string> specs{};
                std::string cur{};
                std::size_t pos = 0;
                while (pos < fmt.size()) {
                    const char ch = fmt[pos];
                    if (ch == '{') {
                        if (pos + 1 < fmt.size() && fmt[pos + 1] == '{') {
                            cur.push_back('{');
                            pos += 2;
                            continue;
                        }
                        const auto close = fmt.find('}', pos + 1);
                        if (close == std::string_view::npos) {
                            error(ErrCode::sema_type_mismatch, cs[1],
                                  "std::format：未闭合的 '{'");
                            emit_default(ValType::i32);
                            return ValType::empty;
                        }
                        auto spec = fmt.substr(pos + 1, close - pos - 1);
                        if (!spec.empty() && spec.front() == ':') spec.remove_prefix(1);
                        const bool spec_x = spec == "x";
                        const bool spec_fixed = spec == "f";
                        const bool spec_general = spec == "g";
                        const bool spec_sci = spec == "e";
                        const bool spec_hex_prefix = spec == "#x";
                        const bool spec_char = spec == "c";
                        const bool spec_bin_prefix = spec == "#b";
                        const bool spec_oct_prefix = spec == "#o";
                        const bool spec_b = spec == "b";
                        const bool spec_sign = spec == "+" || spec == "+d";
                        const bool spec_o = spec == "o";
                        const bool spec_d = spec == "d";
                        const bool spec_f = spec.size() >= 3 && spec.front() == '.' &&
                                            spec.back() == 'f';
                        bool spec_pad = false;
                        {
                            std::size_t k = 0;
                            if (spec.size() >= 2 &&
                                (spec[1] == '<' || spec[1] == '>' || spec[1] == '^')) {
                                k = 2;
                            } else if (!spec.empty() &&
                                       (spec.front() == '<' || spec.front() == '>' ||
                                        spec.front() == '^')) {
                                k = 1;
                            }
                            if (k < spec.size()) {
                                bool digits = true;
                                for (std::size_t q = k; q < spec.size(); ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') digits = false;
                                }
                                spec_pad = digits;
                            }
                        }
                        bool spec_combined = false;
                        {
                            const auto dot = spec.find('.');
                            if (dot != std::string_view::npos && !spec.empty() &&
                                spec.back() == 'f' && dot > 0) {
                                std::size_t k = 0;
                                if (spec.size() >= 2 &&
                                    (spec[1] == '<' || spec[1] == '>' || spec[1] == '^')) {
                                    k = 2;
                                } else if (spec.front() == '<' || spec.front() == '>' ||
                                           spec.front() == '^') {
                                    k = 1;
                                }
                                bool ok = k < dot;
                                for (std::size_t q = k; q < dot && ok; ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') ok = false;
                                }
                                for (std::size_t q = dot + 1; q + 1 < spec.size() && ok; ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') ok = false;
                                }
                                spec_combined = ok;
                            }
                        }
                        bool spec_int_comb = false;
                        {
                            const bool has_type = !spec.empty() &&
                                                  (spec.back() == 'd' || spec.back() == 'x' ||
                                                   spec.back() == 'b' || spec.back() == 'o');
                            if (has_type && spec.size() >= 2) {
                                std::size_t k = 0;
                                if (spec.size() >= 2 &&
                                    (spec[1] == '<' || spec[1] == '>' || spec[1] == '^')) {
                                    k = 2;
                                } else if (spec.front() == '<' || spec.front() == '>' ||
                                           spec.front() == '^') {
                                    k = 1;
                                }
                                bool ok = k < spec.size() - 1;
                                for (std::size_t q = k; q + 1 < spec.size() && ok; ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') ok = false;
                                }
                                spec_int_comb = ok;
                            }
                        }
                        bool spec_str_comb = false;
                        {
                            if (!spec.empty() && spec.back() == 's' && spec.size() >= 2) {
                                std::size_t k = 0;
                                if (spec.size() >= 2 &&
                                    (spec[1] == '<' || spec[1] == '>' || spec[1] == '^')) {
                                    k = 2;
                                } else if (spec.front() == '<' || spec.front() == '>' ||
                                           spec.front() == '^') {
                                    k = 1;
                                }
                                bool ok = k < spec.size() - 1;
                                for (std::size_t q = k; q + 1 < spec.size() && ok; ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') ok = false;
                                }
                                spec_str_comb = ok;
                            }
                        }
                        bool spec_char_comb = false;
                        {
                            if (!spec.empty() && spec.back() == 'c' && spec.size() >= 2) {
                                std::size_t k = 0;
                                if (spec.size() >= 2 &&
                                    (spec[1] == '<' || spec[1] == '>' || spec[1] == '^')) {
                                    k = 2;
                                } else if (spec.front() == '<' || spec.front() == '>' ||
                                           spec.front() == '^') {
                                    k = 1;
                                }
                                bool ok = k < spec.size() - 1;
                                for (std::size_t q = k; q + 1 < spec.size() && ok; ++q) {
                                    if (spec[q] < '0' || spec[q] > '9') ok = false;
                                }
                                spec_char_comb = ok;
                            }
                        }
                        if (!spec.empty() && !spec_x && !spec_b && !spec_sci && !spec_general &&
                            !spec_fixed && !spec_combined && !spec_int_comb && !spec_str_comb &&
                            !spec_char_comb && !spec_char && !spec_hex_prefix &&
                            !spec_bin_prefix && !spec_oct_prefix && !spec_o && !spec_d &&
                            !spec_sign && !spec_f && !spec_pad) {
                            error(ErrCode::low_unsupported, cs[1],
                                  "std::format：目前只支持 {}、{:d}、{:x}、{:b}、{:o}、{:.Nf}、{:N}/{:!N}");
                            emit_default(ValType::i32);
                            return ValType::empty;
                        }
                        specs.emplace_back(spec);
                        segs.push_back(std::move(cur));
                        cur.clear();
                        pos = close + 1;
                        continue;
                    }
                    if (ch == '}') {
                        if (pos + 1 < fmt.size() && fmt[pos + 1] == '}') {
                            cur.push_back('}');
                            pos += 2;
                            continue;
                        }
                        error(ErrCode::sema_type_mismatch, cs[1],
                              "std::format：未匹配的 '}'");
                        emit_default(ValType::i32);
                        return ValType::empty;
                    }
                    cur.push_back(ch);
                    ++pos;
                }
                segs.push_back(std::move(cur));
                const auto nargs = cs.size() - 2;
                if (segs.size() != nargs + 1) {
                    error(ErrCode::sema_arity_mismatch, cs[1],
                          std::format("std::format：格式串有 {} 个占位符，实际 {} 个实参",
                                      segs.size() - 1, nargs));
                    emit_default(ValType::i32);
                    return ValType::empty;
                }
                const auto acc = scratch_local(ValType::i32);
                const auto tmp = scratch_local(ValType::i32);
                if (acc == kNoSlot || tmp == kNoSlot) {
                    error(ErrCode::low_unsupported, cs[0],
                          "内部错误：std::format 需要 2 个临时局部，预扫描没算够");
                    emit_default(ValType::i32);
                    return ValType::empty;
                }
                cb_->i32_const(static_cast<std::int32_t>(intern_string(segs[0])));
                cb_->local_set(acc);
                for (std::size_t i = 0; i < nargs; ++i) {
                    const auto arg = cs[i + 2];
                    const auto t = ast_.type(ast_.node(arg).type);
                    const auto& sp = specs[i];
                    bool combined = false;
                    int cw = 0;
                    int ca = 1;
                    int cp = 0;
                    {
                        const auto dot = sp.find('.');
                        if (dot != std::string_view::npos && !sp.empty() && sp.back() == 'f' &&
                            dot > 0) {
                            std::size_t k = 0;
                            if (sp.size() >= 2 &&
                                (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                                k = 2;
                            } else if (sp.front() == '<' || sp.front() == '>' ||
                                       sp.front() == '^') {
                                k = 1;
                            }
                            bool ok = k < dot;
                            for (std::size_t q = k; q < dot && ok; ++q) {
                                if (sp[q] >= '0' && sp[q] <= '9') {
                                    cw = cw * 10 + (sp[q] - '0');
                                } else {
                                    ok = false;
                                }
                            }
                            for (std::size_t q = dot + 1; q + 1 < sp.size() && ok; ++q) {
                                if (sp[q] >= '0' && sp[q] <= '9') {
                                    cp = cp * 10 + (sp[q] - '0');
                                } else {
                                    ok = false;
                                }
                            }
                            if (k > 0) {
                                const char a = sp[k - 1];
                                ca = a == '<' ? 0 : (a == '^' ? 2 : 1);
                            }
                            combined = ok && cw > 0;
                        }
                    }
                    bool int_comb = false;
                    int iw = 0;
                    int ia = 1;
                    char itype = 'd';
                    {
                        const bool has_type = !sp.empty() &&
                                              (sp.back() == 'd' || sp.back() == 'x' ||
                                               sp.back() == 'b' || sp.back() == 'o');
                        if (has_type && sp.size() >= 2) {
                            std::size_t k = 0;
                            if (sp.size() >= 2 &&
                                (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                                k = 2;
                            } else if (sp.front() == '<' || sp.front() == '>' ||
                                       sp.front() == '^') {
                                k = 1;
                            }
                            bool ok = k < sp.size() - 1;
                            for (std::size_t q = k; q + 1 < sp.size() && ok; ++q) {
                                if (sp[q] >= '0' && sp[q] <= '9') {
                                    iw = iw * 10 + (sp[q] - '0');
                                } else {
                                    ok = false;
                                }
                            }
                            if (k > 0) {
                                const char a = sp[k - 1];
                                ia = a == '<' ? 0 : (a == '^' ? 2 : 1);
                            }
                            itype = sp.back();
                            int_comb = ok && iw > 0;
                        }
                    }
                    bool str_comb = false;
                    int sw = 0;
                    int sa = 1;
                    {
                        if (!sp.empty() && sp.back() == 's' && sp.size() >= 2) {
                            std::size_t k = 0;
                            if (sp.size() >= 2 &&
                                (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                                k = 2;
                            } else if (sp.front() == '<' || sp.front() == '>' ||
                                       sp.front() == '^') {
                                k = 1;
                            }
                            bool ok = k < sp.size() - 1;
                            for (std::size_t q = k; q + 1 < sp.size() && ok; ++q) {
                                if (sp[q] >= '0' && sp[q] <= '9') {
                                    sw = sw * 10 + (sp[q] - '0');
                                } else {
                                    ok = false;
                                }
                            }
                            if (k > 0) {
                                const char a = sp[k - 1];
                                sa = a == '<' ? 0 : (a == '^' ? 2 : 1);
                            }
                            str_comb = ok && sw > 0;
                        }
                    }
                    bool char_comb = false;
                    int chw = 0;
                    int cha = 1;
                    {
                        if (!sp.empty() && sp.back() == 'c' && sp.size() >= 2) {
                            std::size_t k = 0;
                            if (sp.size() >= 2 &&
                                (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                                k = 2;
                            } else if (sp.front() == '<' || sp.front() == '>' ||
                                       sp.front() == '^') {
                                k = 1;
                            }
                            bool ok = k < sp.size() - 1;
                            for (std::size_t q = k; q + 1 < sp.size() && ok; ++q) {
                                if (sp[q] >= '0' && sp[q] <= '9') {
                                    chw = chw * 10 + (sp[q] - '0');
                                } else {
                                    ok = false;
                                }
                            }
                            if (k > 0) {
                                const char a = sp[k - 1];
                                cha = a == '<' ? 0 : (a == '^' ? 2 : 1);
                            }
                            char_comb = ok && chw > 0;
                        }
                    }
                    // 组合说明符里的零填充（`{:08x}` / `{:>06d}`）：与 pad_spec 同规则。
                    const auto combo_zero = [&] {
                        std::size_t k = 0;
                        if (sp.size() >= 2 && (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                            k = 2;
                        } else if (!sp.empty() &&
                                   (sp.front() == '<' || sp.front() == '>' || sp.front() == '^')) {
                            k = 1;
                        }
                        return k < sp.size() && sp[k] == '0';
                    }();
                    if (char_comb) {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_char));
                        cb_->i32_const(chw);
                        cb_->i32_const(cha);
                        cb_->call(rt_index(abi::Rt::str_pad));
                    } else if (str_comb) {
                        const auto got = lower_expr(arg, ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                        cb_->i32_const(sw);
                        cb_->i32_const(sa);
                        cb_->call(rt_index(abi::Rt::str_pad));
                    } else if (int_comb) {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        abi::Rt rt_conv = abi::Rt::str_from_i64;
                        if (itype == 'x') rt_conv = abi::Rt::str_from_i64_hex;
                        else if (itype == 'b') rt_conv = abi::Rt::str_from_i64_bin;
                        else if (itype == 'o') rt_conv = abi::Rt::str_from_i64_oct;
                        cb_->call(rt_index(rt_conv));
                        cb_->i32_const(iw);
                        cb_->i32_const(ia);
                        if (combo_zero) {
                            cb_->i32_const(static_cast<std::int32_t>('0'));
                            cb_->call(rt_index(abi::Rt::str_pad_fill));
                        } else {
                            cb_->call(rt_index(abi::Rt::str_pad));
                        }
                    } else if (combined) {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->i32_const(cp);
                        cb_->call(rt_index(abi::Rt::str_from_f64_prec));
                        cb_->i32_const(cw);
                        cb_->i32_const(ca);
                        cb_->call(rt_index(abi::Rt::str_pad));
                    } else if (sp == "x") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_hex));
                    } else if (sp == "+" || sp == "+d") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_sign));
                    } else if (sp == "f") {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->call(rt_index(abi::Rt::str_from_f64_fixed));
                    } else if (sp == "g") {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->call(rt_index(abi::Rt::str_from_f64_general));
                    } else if (sp == "e") {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->call(rt_index(abi::Rt::str_from_f64_sci));
                    } else if (sp == "c") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_char));
                    } else if (sp == "#x") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_hex_prefix));
                    } else if (sp == "#b") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_bin_prefix));
                    } else if (sp == "#o") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_oct_prefix));
                    } else if (sp == "b") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_bin));
                    } else if (sp == "o") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64_oct));
                    } else if (sp == "d") {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64));
                    } else if (!sp.empty() && sp.front() == '.') {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        int prec = 0;
                        for (std::size_t k = 1; k + 1 < sp.size(); ++k) {
                            if (sp[k] >= '0' && sp[k] <= '9') prec = prec * 10 + (sp[k] - '0');
                        }
                        cb_->i32_const(prec);
                        cb_->call(rt_index(abi::Rt::str_from_f64_prec));
                    } else if (t.prim == Prim::string_) {
                        (void)lower_expr(arg, ValType::i32);
                    } else if (t.prim == Prim::int8 || t.prim == Prim::int16 ||
                               t.prim == Prim::int32 || t.prim == Prim::int64 ||
                               t.prim == Prim::uint8 || t.prim == Prim::uint16 ||
                               t.prim == Prim::uint32 || t.prim == Prim::uint64) {
                        const auto got = lower_expr(arg, ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                        cb_->call(rt_index(abi::Rt::str_from_i64));
                    } else if (t.prim == Prim::float32 || t.prim == Prim::float64) {
                        const auto got = lower_expr(arg, ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->call(rt_index(abi::Rt::str_from_f64));
                    } else if (t.prim == Prim::bool_) {
                        const auto got = lower_expr(arg, ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                        cb_->if_(ValType::i32);
                        push_ctrl();
                        cb_->i32_const(static_cast<std::int32_t>(intern_string("true")));
                        cb_->else_();
                        cb_->i32_const(static_cast<std::int32_t>(intern_string("false")));
                        cb_->end();
                        pop_ctrl();
                    } else {
                        error(ErrCode::low_unsupported, arg,
                              "std::format 目前只支持字符串/整数/浮点/布尔实参");
                        cb_->i32_const(static_cast<std::int32_t>(intern_string("")));
                    }
                    bool pad_spec = false;
                    int pad_width = 0;
                    int pad_align = 1;
                    char pad_fill = ' ';
                    if (!combined && !int_comb && !str_comb && !char_comb && !sp.empty() && sp != "x" &&
                        sp != "d" && sp != "b" && sp != "o" && sp.front() != '.') {
                        std::size_t k = 0;
                        if (sp.size() >= 2 &&
                            (sp[1] == '<' || sp[1] == '>' || sp[1] == '^')) {
                            pad_fill = sp[0];
                            k = 2;
                        } else if (!sp.empty() &&
                                   (sp.front() == '<' || sp.front() == '>' ||
                                    sp.front() == '^')) {
                            k = 1;
                        }
                        if (k > 0) {
                            const char a = sp[k - 1];
                            pad_align = a == '<' ? 0 : (a == '^' ? 2 : 1);
                        }
                        // 宽度前导 0 = 零填充（`{:08}` / `{:>06}`），与 println 路径一致。
                        if (k < sp.size() && sp[k] == '0' && pad_fill == ' ') {
                            pad_fill = '0';
                            ++k;
                        }
                        for (; k < sp.size(); ++k) {
                            if (sp[k] >= '0' && sp[k] <= '9') {
                                pad_width = pad_width * 10 + (sp[k] - '0');
                            }
                        }
                        pad_spec = pad_width > 0;
                    }
                    if (pad_spec) {
                        cb_->i32_const(pad_width);
                        cb_->i32_const(pad_align);
                        if (pad_fill != ' ') {
                            cb_->i32_const(static_cast<std::int32_t>(pad_fill));
                            cb_->call(rt_index(abi::Rt::str_pad_fill));
                        } else {
                            cb_->call(rt_index(abi::Rt::str_pad));
                        }
                    }
                    cb_->local_set(tmp);
                    cb_->local_get(acc);
                    cb_->local_get(tmp);
                    cb_->call(rt_index(abi::Rt::str_concat));
                    cb_->local_set(acc);

                    cb_->i32_const(static_cast<std::int32_t>(intern_string(segs[i + 1])));
                    cb_->local_set(tmp);
                    cb_->local_get(acc);
                    cb_->local_get(tmp);
                    cb_->call(rt_index(abi::Rt::str_concat));
                    cb_->local_set(acc);
                }
                cb_->local_get(acc);
                return ValType::i32;
            }
            case sema::Builtin::println:
            case sema::Builtin::print: {
                if (cs.size() < 2) return ValType::empty;
                // 一次 print/println = 一次原子输出（out_begin/out_end 事务），
                // 避免多 worker 并发打印交错到单词内部（2026-11-26）。
                cb_->call(rt_index(abi::Rt::out_begin));
                const auto fmt_node = cs[1];
                if (ast_.node(fmt_node).kind == NodeKind::interp_string) {
                    // `"前(a)$后"`：字面块直接 print_str，表达式按类型分派 print_*
                    for (auto c : ast_.children(fmt_node)) {
                        if (ast_.node(c).kind == NodeKind::string_lit) {
                            emit_print_str(ast_.string_at(ast_.node(c).a));
                        } else {
                            emit_print_value(c);
                        }
                    }
                    if (bi == sema::Builtin::println) cb_->call(rt_index(abi::Rt::print_nl));
                    cb_->call(rt_index(abi::Rt::out_end));
                    return ValType::empty;
                }
                const auto fmt = ast_.string_at(ast_.node(fmt_node).a);
                std::size_t arg_index = 2;
                std::size_t chunk_start = 0;
                // 格式串只有两种元语法（§2.3 最小的"能打印就行"）：`{}` 占位、
                // `{{` / `}}` 转义。转义必须在这里就地展开成字面量，否则 `"{{}}"`
                // 会被当成"一个残缺占位符 + 多余的 }"。
                for (std::size_t i = 0; i + 1 < fmt.size();) {
                    // `{:spec}`：带说明符的占位（`:x`/`:b`/`:o`/`:.Nf`）
                    if (fmt[i] == '{' && fmt[i + 1] == ':') {
                        const auto close = fmt.find('}', i + 2);
                        if (close == std::string_view::npos) {
                            ++i;
                            continue;
                        }
                        if (i > chunk_start) {
                            emit_print_str(fmt.substr(chunk_start, i - chunk_start));
                        }
                        if (arg_index < cs.size()) {
                            emit_print_value_spec(cs[arg_index++],
                                                  fmt.substr(i + 2, close - i - 2));
                        }
                        i = close + 1;
                        chunk_start = i;
                        continue;
                    }
                    const bool placeholder = fmt[i] == '{' && fmt[i + 1] == '}';
                    const bool escape_open = fmt[i] == '{' && fmt[i + 1] == '{';
                    const bool escape_close = fmt[i] == '}' && fmt[i + 1] == '}';
                    if (!placeholder && !escape_open && !escape_close) {
                        ++i;
                        continue;
                    }
                    if (i > chunk_start) emit_print_str(fmt.substr(chunk_start, i - chunk_start));
                    if (placeholder) {
                        if (arg_index < cs.size()) emit_print_value(cs[arg_index++]);
                    } else {
                        emit_print_str(escape_open ? "{" : "}");
                    }
                    i += 2;
                    chunk_start = i;
                }
                if (chunk_start < fmt.size()) emit_print_str(fmt.substr(chunk_start));
                // 多余的实参（格式串占位符不足）也照常输出，便于排错
                while (arg_index < cs.size()) {
                    emit_print_value(cs[arg_index]);
                    ++arg_index;
                }
                if (bi == sema::Builtin::println) cb_->call(rt_index(abi::Rt::print_nl));
                cb_->call(rt_index(abi::Rt::out_end));
                return ValType::empty;
            }
            case sema::Builtin::sqrt_f64: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, got, ValType::f64);
                }
                cb_->op(WOp::f64_sqrt);
                return ValType::f64;
            }
            case sema::Builtin::min_value:
            case sema::Builtin::max_value: {
                if (cs.size() != 3) {
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const bool want_min = static_cast<sema::Builtin>(sema_.symbols[cs[0]].index) ==
                                      sema::Builtin::min_value;
                const auto t = ast_.type(ast_.node(cs[1]).type);
                if (t.prim == Prim::float64 || t.prim == Prim::float32) {
                    const auto a = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, a, ValType::f64);
                    const auto b = lower_expr(cs[2], ValType::f64);
                    coerce(*cb_, b, ValType::f64);
                    cb_->op(want_min ? WOp::f64_min : WOp::f64_max);
                    return ValType::f64;
                }
                // 整数：两个操作数只求值一次（可能有副作用），再 select
                const auto sa = scratch_local(ValType::i64);
                const auto sb = scratch_local(ValType::i64);
                if (sa == kNoSlot || sb == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::min/std::max 需要 2 个临时局部，预扫描没算够");
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const auto a = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, a, ValType::i64);
                cb_->local_set(sa);
                const auto b = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, b, ValType::i64);
                cb_->local_set(sb);
                cb_->local_get(sa);
                cb_->local_get(sb);
                cb_->local_get(sa);
                cb_->local_get(sb);
                cb_->op(want_min ? WOp::i64_lt_s : WOp::i64_gt_s);
                cb_->op(WOp::select);
                return ValType::i64;
            }
            case sema::Builtin::abs_value: {
                if (cs.size() < 2) {
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const auto t = ast_.type(ast_.node(cs[1]).type);
                if (t.prim == Prim::float64 || t.prim == Prim::float32) {
                    const auto a = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, a, ValType::f64);
                    cb_->op(WOp::f64_abs);
                    return ValType::f64;
                }
                const auto s = scratch_local(ValType::i64);
                if (s == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::abs 需要 1 个临时局部，预扫描没算够");
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const auto a = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, a, ValType::i64);
                cb_->local_set(s);
                // select: cond ? 第一个值 : 第二个值；这里 [ -x, x, x<0 ]
                cb_->i64_const(0);
                cb_->local_get(s);
                cb_->op(WOp::i64_sub);
                cb_->local_get(s);
                cb_->local_get(s);
                cb_->i64_const(0);
                cb_->op(WOp::i64_lt_s);
                cb_->op(WOp::select);
                return ValType::i64;
            }
            case sema::Builtin::unchecked_cmp_less:
            case sema::Builtin::unchecked_cmp_greater: {
                if (cs.size() != 3) {
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto t = ast_.type(ast_.node(cs[1]).type);
                if (t.prim == Prim::float64 || t.prim == Prim::float32) {
                    const auto a = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, a, ValType::f64);
                    const auto b = lower_expr(cs[2], ValType::f64);
                    coerce(*cb_, b, ValType::f64);
                    cb_->op(bi == sema::Builtin::unchecked_cmp_less ? WOp::f64_lt : WOp::f64_gt);
                    return ValType::i32;
                }
                const auto a = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, a, ValType::i64);
                const auto b = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, b, ValType::i64);
                cb_->op(bi == sema::Builtin::unchecked_cmp_less ? WOp::i64_lt_s : WOp::i64_gt_s);
                return ValType::i32;
            }
            case sema::Builtin::unchecked_div: {
                if (cs.size() != 3) {
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const auto t = ast_.type(ast_.node(cs[1]).type);
                if (t.prim == Prim::float64 || t.prim == Prim::float32) {
                    const auto a = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, a, ValType::f64);
                    const auto b = lower_expr(cs[2], ValType::f64);
                    coerce(*cb_, b, ValType::f64);
                    cb_->op(WOp::f64_div);
                    return ValType::f64;
                }
                const auto a = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, a, ValType::i64);
                const auto b = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, b, ValType::i64);
                cb_->op(WOp::i64_div_s);
                return ValType::i64;
            }
            case sema::Builtin::to_f64: {
                if (cs.size() < 2) {
                    emit_default(ValType::f64);
                    return ValType::f64;
                }
                const auto got = lower_expr(cs[1], ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->call(rt_index(abi::Rt::str_to_f64));
                return ValType::f64;
            }
            case sema::Builtin::to_i64: {
                if (cs.size() < 2) {
                    emit_default(ValType::i64);
                    return ValType::i64;
                }
                const auto got = lower_expr(cs[1], ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->call(rt_index(abi::Rt::str_to_i64));
                return ValType::i64;
            }
            case sema::Builtin::to_string: {
                if (cs.size() < 2) {
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto at = ast_.type(ast_.node(cs[1]).type);
                if (at.prim == Prim::string_) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    return ValType::i32;
                }
                if (at.prim == Prim::bool_) {
                    // true / false 用两个字符串常量做条件选择
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->if_(ValType::i32);
                    push_ctrl();
                    cb_->i32_const(static_cast<std::int32_t>(intern_string("true")));
                    cb_->else_();
                    cb_->i32_const(static_cast<std::int32_t>(intern_string("false")));
                    cb_->end();
                    pop_ctrl();
                    return ValType::i32;
                }
                if (at.prim == Prim::float64 || at.prim == Prim::float32) {
                    const auto got = lower_expr(cs[1], ValType::f64);
                    coerce(*cb_, got, ValType::f64);
                    cb_->call(rt_index(abi::Rt::str_from_f64));
                    return ValType::i32;
                }
                const auto got = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, got, ValType::i64);
                cb_->call(rt_index(abi::Rt::str_from_i64));
                return ValType::i32;
            }
            case sema::Builtin::file_open: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::file_open));
                return ValType::i32;
            }
            case sema::Builtin::string_find:
            case sema::Builtin::string_rfind: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (bi == sema::Builtin::string_find && cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->call(rt_index(abi::Rt::str_find_from));
                } else {
                    cb_->call(rt_index(bi == sema::Builtin::string_find
                                           ? abi::Rt::str_find
                                           : abi::Rt::str_rfind));
                }
                return ValType::i64;
            }
            case sema::Builtin::string_substr: {
                const auto& cal = ast_.node(cs[0]);
                if (cs.size() > 2) {
                    if (cal.kind == NodeKind::member) {
                        const auto got = lower_expr(cal.first_child, ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                    for (std::size_t i = 1; i <= 2; ++i) {
                        if (i < cs.size()) {
                            const auto got = lower_expr(cs[i], ValType::i32);
                            coerce(*cb_, got, ValType::i32);
                        } else {
                            cb_->i32_const(0);
                        }
                    }
                } else {
                    // substr(pos)：len = size - pos
                    const auto h = scratch_local(ValType::i32);
                    const auto st = scratch_local(ValType::i32);
                    if (h == kNoSlot || st == kNoSlot) {
                        error(ErrCode::low_unsupported, e,
                              "内部错误：substr(pos) 需要 2 个临时局部");
                        emit_default(ValType::i32);
                        return ValType::i32;
                    }
                    if (cal.kind == NodeKind::member) {
                        const auto got = lower_expr(cal.first_child, ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                    cb_->local_set(h);
                    if (cs.size() > 1) {
                        const auto got = lower_expr(cs[1], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                    cb_->local_set(st);
                    cb_->local_get(h);
                    cb_->local_get(st);
                    cb_->local_get(h);
                    cb_->load(WOp::i32_load, 2, 0);
                    cb_->local_get(st);
                    cb_->op(WOp::i32_sub);
                }
                cb_->call(rt_index(abi::Rt::str_substr));
                return ValType::i32;
            }
            case sema::Builtin::string_starts_with:
            case sema::Builtin::string_ends_with:
            case sema::Builtin::string_contains: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                const auto r = bi == sema::Builtin::string_starts_with ? abi::Rt::str_starts_with
                               : bi == sema::Builtin::string_ends_with ? abi::Rt::str_ends_with
                                                                       : abi::Rt::str_contains;
                cb_->call(rt_index(r));
                return ValType::i32;
            }
            case sema::Builtin::string_replace: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::str_replace));
                return ValType::i32;
            }
            case sema::Builtin::string_append: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::str_concat));
                return ValType::i32;
            }
            case sema::Builtin::string_trim: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::str_trim));
                return ValType::i32;
            }
            case sema::Builtin::string_message: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                return ValType::i32;
            }
            // —— std::error 的三个只读访问器（§10）：对象是宿主堆上的 16 字节块 ——
            // 接收者求值出的是**句柄**（i32），不是对象地址；字段偏移见 kError*Off。
            case sema::Builtin::error_code:
            case sema::Builtin::error_category:
            case sema::Builtin::error_message: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (bi == sema::Builtin::error_code) {
                    cb_->load(WOp::i64_load, 3, kErrorCodeOff);
                    return ValType::i64;
                }
                cb_->load(WOp::i32_load, 2,
                          bi == sema::Builtin::error_category ? kErrorCategoryOff
                                                              : kErrorMessageOff);
                return ValType::i32;
            }
            case sema::Builtin::string_compare: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::str_compare));
                return ValType::i64;
            }
            case sema::Builtin::string_find_first_of:
            case sema::Builtin::string_find_first_not_of: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::string_find_first_of
                                       ? abi::Rt::str_find_first_of
                                       : abi::Rt::str_find_first_not_of));
                return ValType::i64;
            }
            case sema::Builtin::string_find_last_of:
            case sema::Builtin::string_find_last_not_of: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::string_find_last_of
                                       ? abi::Rt::str_find_last_of
                                       : abi::Rt::str_find_last_not_of));
                return ValType::i64;
            }
            case sema::Builtin::string_replace_last: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::str_replace_last));
                return ValType::i32;
            }
            case sema::Builtin::string_replace_first: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::str_replace_first));
                return ValType::i32;
            }
            case sema::Builtin::string_count: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::str_count));
                return ValType::i64;
            }
            case sema::Builtin::string_trim_left:
            case sema::Builtin::string_trim_right: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::string_trim_left
                                       ? abi::Rt::str_trim_left
                                       : abi::Rt::str_trim_right));
                return ValType::i32;
            }
            case sema::Builtin::string_insert:
            case sema::Builtin::string_erase: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::string_insert ? abi::Rt::str_insert
                                                                     : abi::Rt::str_erase));
                return ValType::i32;
            }
            case sema::Builtin::string_upper:
            case sema::Builtin::string_lower: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::string_upper ? abi::Rt::str_upper
                                                                     : abi::Rt::str_lower));
                return ValType::i32;
            }
            case sema::Builtin::string_repeat: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::str_repeat));
                return ValType::i32;
            }
            case sema::Builtin::string_empty: {
                // 空字面量可能是 0 句柄：先判空，再读长度。
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->op(WOp::i32_eqz);
                cb_->if_(ValType::i32);
                push_ctrl();
                cb_->i32_const(1);
                cb_->else_();
                if (cal.kind == NodeKind::member) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, 0);  // 字符串头偏移 0 = 长度
                cb_->op(WOp::i32_eqz);
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            case sema::Builtin::file_write:
            case sema::Builtin::file_close:
            case sema::Builtin::file_is_open:
            case sema::Builtin::string_size:
            case sema::Builtin::mutex_lock:
            case sema::Builtin::mutex_unlock: {
                // 接收者：成员调用取 lhs，否则用 0 号实参
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (bi == sema::Builtin::file_write) {
                    if (cs.size() > 1) lower_expr(cs[1], ValType::i32);
                    else cb_->i32_const(0);
                    cb_->call(rt_index(abi::Rt::file_write));
                    return ValType::empty;
                }
                abi::Rt r = abi::Rt::file_close;
                switch (bi) {
                    case sema::Builtin::file_close: r = abi::Rt::file_close; break;
                    case sema::Builtin::file_is_open: r = abi::Rt::file_is_open; break;
                    case sema::Builtin::string_size: r = abi::Rt::str_size; break;
                    case sema::Builtin::mutex_lock: r = abi::Rt::mutex_lock; break;
                    default: r = abi::Rt::mutex_unlock; break;
                }
                cb_->call(rt_index(r));
                return (bi == sema::Builtin::file_is_open || bi == sema::Builtin::string_size)
                           ? ValType::i32
                           : ValType::empty;
            }
            case sema::Builtin::mutex_new: {
                cb_->call(rt_index(abi::Rt::mutex_new));
                return ValType::i32;
            }
            case sema::Builtin::runtime_debug_gc: {
                cb_->call(rt_index(abi::Rt::gc_collect));
                return ValType::empty;
            }
            case sema::Builtin::lock_new: {
                // std::unique_lock(m)：句柄即互斥量本身，构造时加锁
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::mutex_lock));
                return ValType::i32;
            }
            case sema::Builtin::rethrow_ref: {
                // 重抛当前 catch 的异常：载荷槽里的值原样再 throw 一次，
                // 箱子地址不变 ⇒ 异常对象身份保持（§23.8 rethrow_identity_test）。
                if (rethrow_stack_.empty()) {
                    error(ErrCode::low_unsupported, e,
                          "rethrow() 只能出现在 catch 处理块里");
                    return ValType::empty;
                }
                const auto info = rethrow_stack_.back();
                if (info.payload_slot != kNoSlot) cb_->local_get(info.payload_slot);
                cb_->throw_(info.tag);
                return ValType::empty;
            }
            case sema::Builtin::make_unexpected: {
                // 只把载荷算出来；装箱由消费方（return / 初始化 / 赋值）负责
                const auto ue = ast_.type(ast_.node(e).type);
                // 兼容 v0.22 的 message-only 形态：E = std::error 而实参是 string 时，
                // 在装箱前补一个 {code:0, category:"user", message:<实参>} 的对象
                //（sema 在 make_unexpected 里对这一个位置开了白名单，别处不允许隐式转换）。
                const bool legacy_error_message =
                    ast_.type(ue.pointee).prim == Prim::error_ && cs.size() > 1 &&
                    ast_.type(ast_.node(cs[1]).type).prim == Prim::string_;
                if (legacy_error_message) {
                    const auto slot = scratch_local(ValType::i32);
                    emit_error_object(slot, kNoNode, kNoNode, cs[1],
                                      static_cast<std::int64_t>(ScriptErrCode::user),
                                      error_category_of(ScriptErrCode::user), 0);
                    return ValType::i32;
                }
                const auto payload_vt = sema::to_valtype(ast_.type(ue.pointee));
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], payload_vt);
                    coerce(*cb_, got, payload_vt);
                } else {
                    emit_default(payload_vt);
                }
                return payload_vt;
            }
            case sema::Builtin::optional_has_value: {
                // 所有 optional 的值表示都是句柄：装箱标量/string 的**箱句柄**、
                // 或 optional<@managed> 的 GC 句柄；0 = 空。接收者只求值一次
                //（旧实现按 i64/string/其余分两套，且 scalar 分支会把接收者求值两次）。
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                if (recv != kNoNode) {
                    const auto got = lower_expr(recv, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(0);
                cb_->op(WOp::i32_ne);
                return ValType::i32;
            }
            case sema::Builtin::optional_value: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                TypeId ot = 0;
                if (recv != kNoNode) ot = ast_.node(recv).type;
                const auto h = scratch_local(ValType::i32);
                if (h == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：optional.value() 需要 1 个临时局部");
                    return ValType::i32;
                }
                if (recv != kNoNode) {
                    (void)lower_expr(recv, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_set(h);
                cb_->local_get(h);
                cb_->i32_const(0);
                cb_->op(WOp::i32_eq);
                cb_->if_(ValType::empty);
                push_ctrl();
                cb_->i32_const(
                    static_cast<std::int32_t>(intern_string("bad_optional_access: value() on empty")));
                cb_->call(rt_index(abi::Rt::print_str));
                cb_->i32_const(1);
                cb_->call(rt_index(abi::Rt::trap));
                cb_->end();
                pop_ctrl();
                const auto oa = ot != 0 ? ast_.type_args_at(ast_.type(ot).args)
                                        : std::vector<TypeId>{};
                if (oa.size() != 1) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：optional.value() 缺少元素类型实参");
                    cb_->local_get(h);
                    return ValType::i32;
                }
                const auto elem = oa[0];
                if (is_managed(elem)) {
                    // optional<@managed>：不装箱，句柄本身就是值（0 = 空，上面已 trap）。
                    cb_->local_get(h);
                    return ValType::i32;
                }
                if (!is_optional_payload(ast_.type(elem).prim)) {
                    error(ErrCode::low_unsupported, e,
                          "optional<T>.value() 目前只支持标量 / std::string 载荷");
                    cb_->local_get(h);
                    return ValType::i32;
                }
                // 按元素真实宽度/位型读 +8 载荷格（i8..u64 / bool / f32 / f64 / string）。
                return emit_optional_load(h, elem);
            }
            case sema::Builtin::optional_value_or: {
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                TypeId ot = 0;
                if (recv != kNoNode) ot = ast_.node(recv).type;
                const auto h = scratch_local(ValType::i32);
                if (h == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：optional.value_or() 需要 1 个临时局部");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                // 接收者只求值一次：箱句柄先落一格（旧实现三条专门通路都把
                // `recv` 求值两次——带副作用的接收者会执行两遍）。
                if (recv != kNoNode) {
                    const auto got = lower_expr(recv, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_set(h);
                const auto oa = (ot != 0 && ast_.type(ot).prim == Prim::optional_)
                                    ? ast_.type_args_at(ast_.type(ot).args)
                                    : std::vector<TypeId>{};
                const auto elem = oa.size() == 1 ? oa[0] : kInvalidType;
                // 装箱载荷（标量 / string）：空箱（句柄 0）→ 默认值；非空按元素
                // 真实宽度/位型读 +8。i64/f64/string 不再各写一条通路。
                if (elem != kInvalidType && !is_managed(elem) &&
                    is_optional_payload(ast_.type(elem).prim)) {
                    const auto vt = sema::to_valtype(ast_.type(elem));
                    cb_->local_get(h);
                    cb_->i32_const(0);
                    cb_->op(WOp::i32_eq);  // 空 → 默认
                    cb_->if_(vt);
                    push_ctrl();
                    if (cs.size() > 1) {
                        const auto got = lower_expr(cs[1], vt);
                        coerce(*cb_, got, vt);
                    } else {
                        emit_default(vt);
                    }
                    cb_->else_();
                    (void)emit_optional_load(h, elem);
                    cb_->end();
                    pop_ctrl();
                    return vt;
                }
                // 未装箱的 optional<@managed>（句柄本身即值）与防御性回退：
                // handle != 0 ? handle : 默认。
                cb_->local_get(h);
                cb_->i32_const(0);
                cb_->op(WOp::i32_ne);
                cb_->if_(ValType::i32);
                push_ctrl();
                cb_->local_get(h);
                cb_->else_();
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->end();
                pop_ctrl();
                return ValType::i32;
            }
            case sema::Builtin::optional_emplace: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member || cal.first_child == kNoNode) {
                    error(ErrCode::low_unsupported, e, "optional.emplace 需要对象接收者");
                    return ValType::empty;
                }
                const auto recv = cal.first_child;
                const auto sym = sema_.symbols[recv];
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, e, "optional.emplace 目前只支持局部变量");
                    return ValType::empty;
                }
                TypeId elem = kInvalidType;
                const auto ot = ast_.node(recv).type;
                if (ot != kInvalidType && ast_.type(ot).prim == Prim::optional_) {
                    const auto oa = ast_.type_args_at(ast_.type(ot).args);
                    if (oa.size() == 1) elem = oa[0];  // 以 optional 的元素类型为准
                }
                if (cs.size() > 1 && elem != kInvalidType && is_managed(elem)) {
                    // optional<@managed>：不装箱，句柄直接存（与赋值同语义）。
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->local_set(sym.index);
                    return ValType::empty;
                }
                if (cs.size() > 1) {
                    // 元素类型决定载荷宽度/位型（数值提升时 rhs 可能更窄）。
                    emit_optional_store(cs[1],
                                        elem != kInvalidType ? elem : ast_.node(cs[1]).type);
                } else {
                    cb_->i64_const(0);
                    cb_->call(rt_index(abi::Rt::optional_new));
                }
                cb_->local_set(sym.index);
                return ValType::empty;
            }
            case sema::Builtin::optional_reset: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member || cal.first_child == kNoNode) {
                    error(ErrCode::low_unsupported, e, "optional.reset 需要对象接收者");
                    return ValType::empty;
                }
                const auto recv = cal.first_child;
                const auto sym = sema_.symbols[recv];
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, e, "optional.reset 目前只支持局部变量");
                    return ValType::empty;
                }
                cb_->i32_const(0);
                cb_->local_set(sym.index);
                return ValType::empty;
            }
            case sema::Builtin::expected_emplace: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member || cal.first_child == kNoNode) {
                    error(ErrCode::low_unsupported, e, "expected.emplace 需要对象接收者");
                    return ValType::empty;
                }
                const auto recv = cal.first_child;
                const auto sym = sema_.symbols[recv];
                if (sym.kind != sema::SymKind::local) {
                    error(ErrCode::low_unsupported, e, "expected.emplace 目前只支持局部变量");
                    return ValType::empty;
                }
                if (cs.size() > 1) {
                    emit_expected_box(true, ast_.node(cs[1]).type, cs[1]);
                } else {
                    emit_expected_box(true, ast_.node(e).type, kNoNode);
                }
                cb_->local_set(sym.index);
                return ValType::empty;
            }
            case sema::Builtin::expected_error_or: {
                const auto& cal = ast_.node(cs[0]);
                const auto h = scratch_local(ValType::i32);
                if (h == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：expected.error_or 需要 1 个临时局部");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_set(h);
                const auto et = ast_.type(ast_.node(e).type);
                const auto vt = sema::to_valtype(et);
                const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
                cb_->local_get(h);
                cb_->load(WOp::i32_load, 2, abi::kExpectedFlagOffset);
                cb_->if_(vt);
                push_ctrl();
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], vt);
                    coerce(*cb_, got, vt);
                } else {
                    emit_default(vt);
                }
                cb_->else_();
                cb_->local_get(h);
                cb_->load(load_op(size, et.prim), log2_align(size), abi::kExpectedErrorOffset);
                cb_->end();
                pop_ctrl();
                return vt;
            }
            case sema::Builtin::expected_value_or: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, abi::kExpectedFlagOffset);
                const auto res = ast_.type(ast_.node(e).type);
                const auto vt = sema::to_valtype(res);
                const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
                cb_->if_(vt);
                push_ctrl();
                // 有值分支：重新求值接收者并 load 值
                if (cal.kind == NodeKind::member) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(load_op(size, res.prim), log2_align(size), abi::kExpectedValueOffset);
                cb_->else_();
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], vt);
                    coerce(*cb_, got, vt);
                } else {
                    emit_default(vt);
                }
                cb_->end();
                pop_ctrl();
                return vt;
            }
            case sema::Builtin::expected_has_value: {
                // has_value：只读 flag
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, abi::kExpectedFlagOffset);
                return ValType::i32;
            }
            case sema::Builtin::expected_value:
            case sema::Builtin::expected_error: {
                const auto& cal = ast_.node(cs[0]);
                const auto h = scratch_local(ValType::i32);
                if (h == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：expected.value/error 需要 1 个临时局部");
                    emit_default(ValType::empty);
                    return ValType::empty;
                }
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_set(h);
                cb_->local_get(h);
                cb_->load(WOp::i32_load, 2, abi::kExpectedFlagOffset);
                cb_->i32_const(0);
                cb_->op(bi == sema::Builtin::expected_value ? WOp::i32_eq : WOp::i32_ne);
                cb_->if_(ValType::empty);
                push_ctrl();
                cb_->i32_const(static_cast<std::int32_t>(intern_string(
                    bi == sema::Builtin::expected_value
                        ? "bad_expected_access: value() on error"
                        : "bad_expected_access: error() on value")));
                cb_->call(rt_index(abi::Rt::print_str));
                cb_->i32_const(1);
                cb_->call(rt_index(abi::Rt::trap));
                cb_->end();
                pop_ctrl();
                const auto res = ast_.type(ast_.node(e).type);
                const auto vt = sema::to_valtype(res);
                const auto size = (vt == ValType::i64 || vt == ValType::f64) ? 8u : 4u;
                const auto off = (bi == sema::Builtin::expected_value)
                                     ? abi::kExpectedValueOffset
                                     : abi::kExpectedErrorOffset;
                cb_->local_get(h);
                cb_->load(load_op(size, res.prim), log2_align(size), off);
                return vt;
            }
            case sema::Builtin::vector_first:
            case sema::Builtin::vector_last: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) {
                    cb_->i32_const(0);
                    return ValType::i32;
                }
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                const auto& eref = ast_.type(elem);
                const auto vt = sema::to_valtype(eref);
                (void)lower_expr(cal.first_child, ValType::i32);
                cb_->load(WOp::i32_load, 2, 0);  // data ptr
                if (bi == sema::Builtin::vector_last) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                    cb_->load(WOp::i32_load, 2, kVecLenOff);
                    cb_->i32_const(1);
                    cb_->op(WOp::i32_sub);
                    cb_->i32_const(static_cast<std::int32_t>(esize));
                    cb_->op(WOp::i32_mul);
                    cb_->op(WOp::i32_add);
                }
                cb_->load(load_op(static_cast<std::uint32_t>(esize),
                                  static_cast<Prim>(eref.prim)),
                          log2_align(esize), 0);
                return vt;
            }
            case sema::Builtin::vector_insert: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) return ValType::empty;
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    lower_vector_bulk_value(cs[2], elem);
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_insert));
                return ValType::empty;
            }
            case sema::Builtin::vector_erase: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) return ValType::empty;
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_erase));
                return ValType::empty;
            }
            case sema::Builtin::vector_fill: {
                // 成员形式 `v.fill(x)` / 自由函数形式 `std::fill(v, x)`
                const auto& cal = ast_.node(cs[0]);
                const bool member = cal.kind == NodeKind::member;
                const auto vec_expr = member ? cal.first_child : (cs.size() > 1 ? cs[1] : kNoNode);
                const auto val_expr = member ? (cs.size() > 1 ? cs[1] : kNoNode)
                                             : (cs.size() > 2 ? cs[2] : kNoNode);
                if (vec_expr == kNoNode) return ValType::empty;
                const auto lt = ast_.type(ast_.node(vec_expr).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(vec_expr, ValType::i32);
                if (val_expr != kNoNode) {
                    lower_vector_bulk_value(val_expr, elem);
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_fill));
                return ValType::empty;
            }
            case sema::Builtin::vector_assign: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) return ValType::empty;
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    lower_vector_bulk_value(cs[2], elem);
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_assign));
                return ValType::empty;
            }
            case sema::Builtin::vector_swap: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) return ValType::empty;
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::vector_swap));
                return ValType::empty;
            }
            case sema::Builtin::vector_reverse: {
                // 成员形式 `v.reverse()` / 自由函数形式 `std::reverse(v)`
                const auto& cal = ast_.node(cs[0]);
                const auto vec_expr = cal.kind == NodeKind::member
                                          ? cal.first_child
                                          : (cs.size() > 1 ? cs[1] : kNoNode);
                if (vec_expr == kNoNode) return ValType::empty;
                const auto lt = ast_.type(ast_.node(vec_expr).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(vec_expr, ValType::i32);
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_reverse));
                return ValType::empty;
            }
            case sema::Builtin::vector_shrink: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) return ValType::empty;
                const auto s = scratch_local(ValType::i32);
                if (s == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：vector.shrink_to_fit 需要 1 个临时局部");
                    return ValType::empty;
                }
                (void)lower_expr(cal.first_child, ValType::i32);
                cb_->local_set(s);
                cb_->local_get(s);
                cb_->local_get(s);
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                cb_->load(WOp::i32_store, 2, kVecCapOff);
                return ValType::empty;
            }
            case sema::Builtin::vector_capacity: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, 8);
                return ValType::i32;
            }
            case sema::Builtin::vector_reserve: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) {
                    return ValType::empty;
                }
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_reserve));
                return ValType::empty;
            }
            case sema::Builtin::vector_index_of:
            case sema::Builtin::vector_contains: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member) {
                    emit_default(bi == sema::Builtin::vector_index_of ? ValType::i64
                                                                      : ValType::i32);
                    return bi == sema::Builtin::vector_index_of ? ValType::i64 : ValType::i32;
                }
                const auto lt = ast_.type(ast_.node(cal.first_child).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                if (ast_.type(elem).prim == Prim::string_) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                    if (cs.size() > 1) {
                        const auto got = lower_expr(cs[1], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                    const bool want_index = bi == sema::Builtin::vector_index_of;
                    cb_->call(rt_index(want_index ? abi::Rt::vector_index_of_str
                                                  : abi::Rt::vector_contains_str));
                    return want_index ? ValType::i64 : ValType::i32;
                }
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(cal.first_child, ValType::i32);
                if (cs.size() > 1) {
                    if (ast_.type(elem).prim == Prim::float64) {
                        // f64 元素按位型比较：数值 coerce 到 i64 会把 2.5 变成 2，
                        // 与元素位型永不相等（实测 index_of 恒 -1、contains 恒 false）。
                        const auto got = lower_expr(cs[1], ValType::f64);
                        coerce(*cb_, got, ValType::f64);
                        cb_->op(WOp::i64_reinterpret_f64);
                    } else {
                        const auto got = lower_expr(cs[1], ValType::i64);
                        coerce(*cb_, got, ValType::i64);
                    }
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(bi == sema::Builtin::vector_index_of
                                       ? abi::Rt::vector_index_of
                                       : abi::Rt::vector_contains));
                return bi == sema::Builtin::vector_index_of ? ValType::i64 : ValType::i32;
            }
            case sema::Builtin::vector_clear: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(0);
                cb_->load(WOp::i32_store, 2, kVecLenOff);
                return ValType::empty;
            }
            case sema::Builtin::vector_empty: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            case sema::Builtin::vector_size: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                return ValType::i32;
            }
            case sema::Builtin::vector_span: {
                // `v.span()`：在帧内临时槽里搭 12 字节头 {ptr,len,cap=0}。
                // 不复制元素、不接管所有权；返回值是头地址（与 vector 表达式同形）。
                const auto& cal = ast_.node(cs[0]);
                NodeId recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                if (recv == kNoNode) {
                    error(ErrCode::low_unsupported, e, "vector.span() 缺少接收者");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto vs = scratch_local(ValType::i32);
                if (vs == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：vector.span() 需要 1 个临时局部，预扫描没算够");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto got = lower_expr(recv, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->local_set(vs);
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const ObjSlot o = obj_slots_[oi];
                emit_temp_address(o);
                // ptr
                cb_->local_get(o.ptr_slot);
                cb_->local_get(vs);
                cb_->load(WOp::i32_load, 2, kVecPtrOff);
                cb_->load(WOp::i32_store, 2, kVecPtrOff);
                // len
                cb_->local_get(o.ptr_slot);
                cb_->local_get(vs);
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                cb_->load(WOp::i32_store, 2, kVecLenOff);
                // cap：视图不拥有缓冲，恒 0（保留格位只为复用 12 字节头布局）
                cb_->local_get(o.ptr_slot);
                cb_->i32_const(0);
                cb_->load(WOp::i32_store, 2, kVecCapOff);
                cb_->local_get(o.ptr_slot);
                return ValType::i32;
            }
            case sema::Builtin::span_data: {
                // `s.data()` / `s.ptr()`：线性内存地址，zero-extend 到 i64。
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                    cb_->load(WOp::i32_load, 2, kVecPtrOff);
                } else {
                    cb_->i32_const(0);
                }
                cb_->op(WOp::i64_extend_i32_u);
                return ValType::i64;
            }
            case sema::Builtin::span_at: {
                // `s.at(i)`：与 `s[i]` 共用边界检查（越界 trap）。
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind != NodeKind::member || cs.size() < 2) {
                    error(ErrCode::low_unsupported, e, "span.at() 需要接收者与下标");
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                const auto elem = emit_index_addr_of(cal.first_child, cs[1], e);
                if (elem == kInvalidType) {
                    emit_default(ValType::i32);
                    return ValType::i32;
                }
                if (is_addr_elem(elem)) return ValType::i32;
                const auto esize = vector_elem_size(elem);
                cb_->load(load_op(esize, ast_.type(elem).prim), log2_align(esize), 0);
                return sema::to_valtype(ast_.type(elem));
            }
            case sema::Builtin::vector_resize: {
                // 截断或零填充放大。
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                if (recv == kNoNode || cs.size() < 2) {
                    error(ErrCode::low_unsupported, e, "vector.resize 需要接收者与长度");
                    return ValType::empty;
                }
                const auto lt = ast_.type(ast_.node(recv).type);
                const auto args = ast_.type_args_at(lt.args);
                const auto elem = args.empty() ? TypeId{0} : args[0];
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                (void)lower_expr(recv, ValType::i32);
                const auto got = lower_expr(cs[1], ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->call(rt_index(abi::Rt::vector_grow));
                return ValType::empty;
            }
            case sema::Builtin::vector_pop: {
                // v0.3 只做 len -= 1（标量元素没有析构；元素内存随容器 buffer 一起留待 GC/作用域）
                const auto& cal = ast_.node(cs[0]);
                const auto recv = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto va = scratch_local(ValType::i32);
                if (recv == kNoNode || va == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "vector.pop_back 需要接收者与 1 个临时局部");
                    return ValType::empty;
                }
                (void)lower_expr(recv, ValType::i32);
                cb_->local_set(va);
                cb_->local_get(va);
                cb_->local_get(va);
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                cb_->i32_const(1);
                cb_->op(WOp::i32_sub);
                cb_->load(WOp::i32_store, 2, kVecLenOff);
                return ValType::empty;
            }
            case sema::Builtin::map_size: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::map_size));
                return ValType::i32;
            }
            case sema::Builtin::map_contains:
            case sema::Builtin::map_erase: {
                const auto& cal = ast_.node(cs[0]);
                TypeId mt = 0;
                if (cal.kind == NodeKind::member) {
                    mt = ast_.node(cal.first_child).type;
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1 && mt != 0) {
                    lower_map_key(mt, cs[1]);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(bi == sema::Builtin::map_contains ? abi::Rt::map_contains
                                                                     : abi::Rt::map_erase));
                return bi == sema::Builtin::map_contains ? ValType::i32 : ValType::empty;
            }
            case sema::Builtin::map_values: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                const auto mt = cal.kind == NodeKind::member
                                    ? ast_.node(cal.first_child).type
                                    : 0;
                const auto ma = mt != 0 ? ast_.type_args_at(ast_.type(mt).args)
                                        : std::vector<TypeId>{};
                int kind = 0;
                if (ma.size() == 2) {
                    const auto vp = ast_.type(ma[1]).prim;
                    if (vp == Prim::float64) kind = 1;
                    else if (vp == Prim::string_) kind = 2;
                }
                cb_->i32_const(kind);
                cb_->call(rt_index(abi::Rt::map_values));
                return ValType::i32;
            }
            case sema::Builtin::map_keys: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                const auto mt = cal.kind == NodeKind::member
                                    ? ast_.node(cal.first_child).type
                                    : 0;
                const auto ma = mt != 0 ? ast_.type_args_at(ast_.type(mt).args)
                                        : std::vector<TypeId>{};
                std::int32_t key_mode = 0;
                if (ma.size() == 2) {
                    const auto kp = ast_.type(ma[0]).prim;
                    if (kp == Prim::int64) key_mode = 1;
                    else if (kp == Prim::float64) key_mode = 2;
                    else if (kp == Prim::bool_) key_mode = 3;
                }
                cb_->i32_const(key_mode);
                cb_->call(rt_index(abi::Rt::map_keys));
                return ValType::i32;
            }
            case sema::Builtin::map_get_or: {
                const auto& cal = ast_.node(cs[0]);
                auto vt = ValType::i64;
                TypeId mt = 0;
                if (cal.kind == NodeKind::member) {
                    mt = ast_.node(cal.first_child).type;
                    const auto ma = ast_.type_args_at(ast_.type(mt).args);
                    if (ma.size() == 2) vt = sema::to_valtype(ast_.type(ma[1]));
                }
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1 && mt != 0) {
                    lower_map_key(mt, cs[1]);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    if (vt == ValType::f64) {
                        const auto d = lower_expr(cs[2], ValType::f64);
                        coerce(*cb_, d, ValType::f64);
                        cb_->op(WOp::i64_reinterpret_f64);
                    } else if (vt == ValType::i32) {
                        const auto d = lower_expr(cs[2], ValType::i32);
                        coerce(*cb_, d, ValType::i32);
                        cb_->op(WOp::i64_extend_i32_u);
                    } else {
                        const auto d = lower_expr(cs[2], ValType::i64);
                        coerce(*cb_, d, ValType::i64);
                    }
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::map_get_or));
                if (vt == ValType::f64) {
                    cb_->op(WOp::f64_reinterpret_i64);
                    return ValType::f64;
                }
                if (vt == ValType::i32) {
                    cb_->op(WOp::i32_wrap_i64);
                    return ValType::i32;
                }
                return ValType::i64;
            }
            case sema::Builtin::map_clear: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::map_clear));
                return ValType::empty;
            }
            case sema::Builtin::map_empty: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::map_size));
                cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            case sema::Builtin::set_empty: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_size));
                cb_->op(WOp::i32_eqz);
                return ValType::i32;
            }
            case sema::Builtin::set_size: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_size));
                return ValType::i32;
            }
            case sema::Builtin::set_insert: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    lower_set_elem(cs[1]);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_insert));
                return ValType::empty;
            }
            case sema::Builtin::set_contains: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    lower_set_elem(cs[1]);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_contains));
                return ValType::i32;
            }
            case sema::Builtin::set_erase: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 1) {
                    lower_set_elem(cs[1]);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_erase));
                return ValType::empty;
            }
            case sema::Builtin::set_values: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_values));
                return ValType::i32;
            }
            case sema::Builtin::set_clear: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::set_clear));
                return ValType::empty;
            }
            case sema::Builtin::str_split_ws: {
                // 结果 12 字节头写进帧内临时槽，表达式值是**头地址**（for 可直接消费）。
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                } else if (cs.size() > 1) {
                    (void)lower_expr(cs[1], ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_get(addr);
                cb_->call(rt_index(abi::Rt::str_split_ws));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::string_split: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                const auto& cal = ast_.node(cs[0]);
                bool has_limit = false;
                if (cal.kind == NodeKind::member) {
                    (void)lower_expr(cal.first_child, ValType::i32);
                    if (cs.size() > 1) {
                        (void)lower_expr(cs[1], ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                    has_limit = cs.size() > 2;
                    if (has_limit) (void)lower_expr(cs[2], ValType::i32);
                } else {
                    if (cs.size() > 1) (void)lower_expr(cs[1], ValType::i32);
                    else cb_->i32_const(0);
                    if (cs.size() > 2) (void)lower_expr(cs[2], ValType::i32);
                    else cb_->i32_const(0);
                    has_limit = cs.size() > 3;
                    if (has_limit) (void)lower_expr(cs[3], ValType::i32);
                }
                cb_->local_get(addr);
                cb_->call(rt_index(has_limit ? abi::Rt::str_split_limit
                                             : abi::Rt::str_split_sep));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::time_unix_ms: {
                cb_->call(rt_index(abi::Rt::time_unix_ms));
                return ValType::i64;
            }
            case sema::Builtin::time_now_ms: {
                cb_->call(rt_index(abi::Rt::time_now_ms));
                return ValType::i64;
            }
            case sema::Builtin::process_sleep_ms: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::process_sleep_ms));
                return ValType::empty;
            }
            case sema::Builtin::process_id: {
                cb_->call(rt_index(abi::Rt::process_id));
                return ValType::i64;
            }
            case sema::Builtin::env_set: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::env_set));
                return ValType::i32;
            }
            case sema::Builtin::env_get: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::env_get));
                return ValType::i32;
            }
            case sema::Builtin::fs_copy_file: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_copy_file));
                return ValType::i32;
            }
            case sema::Builtin::env_has: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::env_has));
                return ValType::i32;
            }
            case sema::Builtin::env_remove: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::env_remove));
                return ValType::i32;
            }
            case sema::Builtin::env_names: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                cb_->local_get(addr);
                cb_->call(rt_index(abi::Rt::env_names));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::fs_write_lines: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_write_lines));
                return ValType::i32;
            }
            case sema::Builtin::fs_append_text: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_append_text));
                return ValType::i32;
            }
            case sema::Builtin::fs_read_lines: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                if (cs.size() > 1) {
                    (void)lower_expr(cs[1], ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_get(addr);
                cb_->call(rt_index(abi::Rt::fs_read_lines));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::fs_read_dir: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                if (cs.size() > 1) {
                    (void)lower_expr(cs[1], ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_get(addr);
                cb_->call(rt_index(abi::Rt::fs_read_dir));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::net_hostname: {
                cb_->call(rt_index(abi::Rt::net_hostname));
                return ValType::i32;
            }
            case sema::Builtin::net_resolve: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                if (cs.size() > 1) {
                    const auto h = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, h, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->local_get(addr);
                cb_->call(rt_index(abi::Rt::net_resolve));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::net_tcp_connect:
            case sema::Builtin::net_tcp_listen: {
                const auto h = lower_expr(cs[1], ValType::i32);
                coerce(*cb_, h, ValType::i32);
                const auto p = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, p, ValType::i64);
                cb_->call(rt_index(bi == sema::Builtin::net_tcp_connect
                                       ? abi::Rt::net_tcp_connect
                                       : abi::Rt::net_tcp_listen));
                return ValType::i64;
            }
            case sema::Builtin::net_tcp_accept:
            case sema::Builtin::net_tcp_close:
            case sema::Builtin::net_tcp_port: {
                const auto fd = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, fd, ValType::i64);
                if (bi == sema::Builtin::net_tcp_accept) {
                    cb_->call(rt_index(abi::Rt::net_tcp_accept));
                    return ValType::i64;
                }
                if (bi == sema::Builtin::net_tcp_port) {
                    cb_->call(rt_index(abi::Rt::net_tcp_port));
                    return ValType::i64;
                }
                cb_->call(rt_index(abi::Rt::net_tcp_close));
                return ValType::i32;
            }
            case sema::Builtin::net_tcp_send: {
                const auto fd = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, fd, ValType::i64);
                const auto t = lower_expr(cs[2], ValType::i32);
                coerce(*cb_, t, ValType::i32);
                cb_->call(rt_index(abi::Rt::net_tcp_send));
                return ValType::i64;
            }
            case sema::Builtin::net_tcp_recv: {
                const auto fd = lower_expr(cs[1], ValType::i64);
                coerce(*cb_, fd, ValType::i64);
                const auto n = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, n, ValType::i64);
                cb_->call(rt_index(abi::Rt::net_tcp_recv));
                return ValType::i32;
            }
            case sema::Builtin::net_poll: {
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const auto addr = obj_slots_[oi].ptr_slot;
                // 栈顺序必须与 `(i32 fds, i64 timeout) -> i32` 的 ABI 一致：
                // 结果地址由调用方补在最后？不——运行时按 [addr, fds, timeout] 取，
                // 因此 addr 先压，再压 fds、timeout。
                cb_->local_get(addr);
                const auto fds = lower_expr(cs[1], ValType::i32);
                coerce(*cb_, fds, ValType::i32);
                const auto t = lower_expr(cs[2], ValType::i64);
                coerce(*cb_, t, ValType::i64);
                cb_->call(rt_index(abi::Rt::net_poll));
                cb_->local_get(addr);
                return ValType::i32;
            }
            case sema::Builtin::fs_set_current_path: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_set_current_path));
                return ValType::i32;
            }
            case sema::Builtin::fs_is_empty: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_is_empty));
                return ValType::i32;
            }
            case sema::Builtin::fs_read_symlink: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_read_symlink));
                return ValType::i32;
            }
            case sema::Builtin::fs_is_symlink: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_is_symlink));
                return ValType::i32;
            }
            case sema::Builtin::fs_last_write_ms: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_last_write_ms));
                return ValType::i64;
            }
            case sema::Builtin::fs_resize_file: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                } else {
                    cb_->i64_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_resize_file));
                return ValType::i32;
            }
            case sema::Builtin::fs_hard_link: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_hard_link));
                return ValType::i32;
            }
            case sema::Builtin::fs_create_directories: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_create_directories));
                return ValType::i32;
            }
            case sema::Builtin::fs_copy_directory: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_copy_directory));
                return ValType::i32;
            }
            case sema::Builtin::fs_remove_all: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_remove_all));
                return ValType::i64;
            }
            case sema::Builtin::fs_temp_directory: {
                cb_->call(rt_index(abi::Rt::fs_temp_directory));
                return ValType::i32;
            }
            case sema::Builtin::fs_canonical: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_canonical));
                return ValType::i32;
            }
            case sema::Builtin::fs_relative: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_relative));
                return ValType::i32;
            }
            case sema::Builtin::fs_is_file: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_is_file));
                return ValType::i32;
            }
            case sema::Builtin::fs_absolute: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_absolute));
                return ValType::i32;
            }
            case sema::Builtin::fs_stem: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_stem));
                return ValType::i32;
            }
            case sema::Builtin::fs_extension: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_extension));
                return ValType::i32;
            }
            case sema::Builtin::fs_filename: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_filename));
                return ValType::i32;
            }
            case sema::Builtin::fs_parent: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_parent));
                return ValType::i32;
            }
            case sema::Builtin::fs_join: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_join));
                return ValType::i32;
            }
            case sema::Builtin::fs_rename: {
                for (std::size_t i = 1; i <= 2; ++i) {
                    if (i < cs.size()) {
                        const auto got = lower_expr(cs[i], ValType::i32);
                        coerce(*cb_, got, ValType::i32);
                    } else {
                        cb_->i32_const(0);
                    }
                }
                cb_->call(rt_index(abi::Rt::fs_rename));
                return ValType::i32;
            }
            case sema::Builtin::fs_write_text: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_write_text));
                return ValType::i32;
            }
            case sema::Builtin::fs_read_text: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_read_text));
                return ValType::i32;
            }
            case sema::Builtin::fs_remove: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_remove));
                return ValType::i32;
            }
            case sema::Builtin::fs_create_directory: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_create_directory));
                return ValType::i32;
            }
            case sema::Builtin::fs_file_size: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_file_size));
                return ValType::i64;
            }
            case sema::Builtin::fs_current_path: {
                cb_->call(rt_index(abi::Rt::fs_current_path));
                return ValType::i32;
            }
            case sema::Builtin::fs_is_directory: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_is_directory));
                return ValType::i32;
            }
            case sema::Builtin::fs_exists: {
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::fs_exists));
                return ValType::i32;
            }
            case sema::Builtin::file_read_all: {
                const auto& cal = ast_.node(cs[0]);
                if (cal.kind == NodeKind::member) {
                    const auto got = lower_expr(cal.first_child, ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->call(rt_index(abi::Rt::file_read_all));
                return ValType::i32;
            }
            case sema::Builtin::vector_push: {
                const auto& cal = ast_.node(cs[0]);
                const auto vec_expr = cal.kind == NodeKind::member ? cal.first_child : kNoNode;
                const auto vec_type = vec_expr != kNoNode ? ast_.node(vec_expr).type
                                                         : ast_.node(cs[0]).type;
                // 找到接收者对应的对象槽，拿到它的遍历局部（析构/扩容复用同一个）
                std::uint32_t iter = kNoSlot;
                if (vec_expr != kNoNode && ast_.node(vec_expr).kind == NodeKind::name) {
                    const auto slot = sema_.symbols[vec_expr].index;
                    for (const auto& os : obj_slots_) {
                        if (os.ptr_slot == slot && os.is_vector) iter = os.iter_slot;
                    }
                }
                emit_vector_push(e, cs[0], cs.size() > 1 ? cs[1] : kNoNode, vec_type, iter);
                return ValType::empty;
            }
            case sema::Builtin::vector_sort:
            case sema::Builtin::vector_stable_sort: {
                // 成员形式 `v.sort(cmp)` 与自由函数形式 `std::sort(v[, cmp])` 共用一条降级路径
                const bool stable = bi == sema::Builtin::vector_stable_sort;
                const auto& cal = ast_.node(cs[0]);
                NodeId vec_expr = kNoNode;
                NodeId cmp_expr = kNoNode;
                TypeId vec_type = kInvalidType;
                if (cal.kind == NodeKind::member) {
                    vec_expr = cal.first_child;
                    cmp_expr = cs.size() > 1 ? cs[1] : kNoNode;
                } else if (cs.size() > 1) {
                    vec_expr = cs[1];
                    cmp_expr = cs.size() > 2 ? cs[2] : kNoNode;
                }
                if (vec_expr != kNoNode) vec_type = ast_.node(vec_expr).type;
                emit_vector_sort(e, vec_expr, cmp_expr, vec_type, stable);
                return ValType::empty;
            }
            case sema::Builtin::vector_unique: {
                const auto elem = vector_elem(ast_.node(cs[1]).type);
                const auto code = elem_code(elem);
                if (!code.ok) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::unique 的元素类型没有 ABI 编码");
                    cb_->i64_const(0);
                    return ValType::i64;
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(code.esize));
                cb_->i32_const(static_cast<std::int32_t>(code.kind));
                cb_->call(rt_index(abi::Rt::vector_unique));
                return ValType::i64;
            }
            case sema::Builtin::vector_find:
            case sema::Builtin::vector_count: {
                const bool find = bi == sema::Builtin::vector_find;
                const auto elem = vector_elem(ast_.node(cs[1]).type);
                const auto code = elem_code(elem);
                if (!code.ok) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::find/std::count 的元素类型没有 ABI 编码");
                    if (find) {
                        cb_->i32_const(0);
                        return ValType::i32;
                    }
                    cb_->i64_const(0);
                    return ValType::i64;
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    emit_algo_value(cs[2], elem, code);
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(code.esize));
                cb_->i32_const(static_cast<std::int32_t>(code.kind));
                cb_->call(rt_index(find ? abi::Rt::vector_find : abi::Rt::vector_count));
                // find → optional<i64> 箱句柄（i32）；count → i64
                return find ? ValType::i32 : ValType::i64;
            }
            case sema::Builtin::vector_sum: {
                const auto elem = vector_elem(ast_.node(cs[1]).type);
                const auto code = elem_code(elem);
                const auto want = sema::to_valtype(ast_.type(elem));
                if (!code.ok) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::sum 的元素类型没有 ABI 编码");
                    emit_default(want);
                    return want;
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(code.esize));
                cb_->i32_const(static_cast<std::int32_t>(code.kind));
                if (code.kind == 2 || code.kind == 3) {
                    cb_->call(rt_index(abi::Rt::vector_sum_f64));
                    coerce(*cb_, ValType::f64, want);  // f32 元素：累加后降回 f32
                    return want;
                }
                cb_->call(rt_index(abi::Rt::vector_sum_i64));
                coerce(*cb_, ValType::i64, want);  // i32/u32/… 元素：回写时截断到元素宽度
                return want;
            }
            case sema::Builtin::vector_min_element:
            case sema::Builtin::vector_max_element: {
                const bool want_max = bi == sema::Builtin::vector_max_element;
                const auto elem = vector_elem(ast_.node(cs[1]).type);
                const auto code = elem_code(elem);
                if (!code.ok) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::min_element/std::max_element 的元素类型没有 ABI 编码");
                    cb_->i32_const(0);
                    return ValType::i32;
                }
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(code.esize));
                cb_->i32_const(static_cast<std::int32_t>(code.kind));
                cb_->i32_const(want_max ? 1 : 0);
                cb_->call(rt_index(abi::Rt::vector_min_max));
                return ValType::i32;  // optional<T> 箱句柄（0 = 空）
            }
            case sema::Builtin::vector_take:
            case sema::Builtin::vector_skip: {
                // 结果是**新 vector**（新缓冲 + 帧内 12 字节头），不是零拷贝视图：
                // 视图需要"生命周期短于源"的静态约束，v0.1 还没有。
                const auto oi = add_temp_slot(e, ast_.node(e).type);
                const ObjSlot o = obj_slots_[oi];
                emit_temp_address(o);
                const auto elem = vector_elem(ast_.node(e).type);
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                if (cs.size() > 1) {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                } else {
                    cb_->i32_const(0);
                }
                if (cs.size() > 2) {
                    const auto got = lower_expr(cs[2], ValType::i64);
                    coerce(*cb_, got, ValType::i64);
                } else {
                    cb_->i64_const(0);
                }
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->local_get(o.ptr_slot);
                cb_->call(rt_index(bi == sema::Builtin::vector_take ? abi::Rt::vector_take
                                                                    : abi::Rt::vector_skip));
                cb_->local_get(o.ptr_slot);
                return ValType::i32;
            }
            case sema::Builtin::vector_for_each: {
                // `std::for_each(v, f)`：`for i in 0..len { f(elem[i]) }`。
                // f 是**无捕获** lambda / 函数名，走直接 call（没有闭包环境）。
                if (cs.size() < 3) return ValType::empty;
                const auto elem = vector_elem(ast_.node(cs[1]).type);
                const auto esize = static_cast<std::uint32_t>(vector_elem_size(elem));
                const auto eprim = ast_.type(elem).prim;
                const auto fsym = sema_.symbols[cs[2]];
                auto fit = fsym.kind == sema::SymKind::func ? func_index_.find(fsym.index)
                                                            : func_index_.end();
                if (fit == func_index_.end()) {
                    error(ErrCode::low_unsupported, cs[2],
                          "std::for_each 的函数没有函数体（索引缺失）");
                    return ValType::empty;
                }
                const auto va = scratch_local(ValType::i32);
                const auto iv = scratch_local(ValType::i32);
                if (va == kNoSlot || iv == kNoSlot) {
                    error(ErrCode::low_unsupported, e,
                          "内部错误：std::for_each 需要 2 个临时局部，预扫描没算够");
                    return ValType::empty;
                }
                {
                    const auto got = lower_expr(cs[1], ValType::i32);
                    coerce(*cb_, got, ValType::i32);
                }
                cb_->local_set(va);
                cb_->i32_const(0);
                cb_->local_set(iv);
                const int exit = level();
                cb_->block(ValType::empty);
                push_ctrl();
                const int loop = level();
                cb_->loop(ValType::empty);
                push_ctrl();
                cb_->local_get(iv);
                cb_->local_get(va);
                cb_->load(WOp::i32_load, 2, kVecLenOff);
                cb_->op(WOp::i32_ge_u);
                cb_->br_if(static_cast<std::uint32_t>(level() - 1 - exit));
                // f(elem[i])：地址 = data + i * esize（每轮重读 data，扩容后仍有效）
                cb_->local_get(va);
                cb_->load(WOp::i32_load, 2, kVecPtrOff);
                cb_->local_get(iv);
                cb_->i32_const(static_cast<std::int32_t>(esize));
                cb_->op(WOp::i32_mul);
                cb_->op(WOp::i32_add);
                cb_->load(load_op(esize, eprim), log2_align(esize), 0);
                cb_->call(fit->second);
                cb_->local_get(iv);
                cb_->i32_const(1);
                cb_->op(WOp::i32_add);
                cb_->local_set(iv);
                cb_->br(static_cast<std::uint32_t>(level() - 1 - loop));
                cb_->end();  // loop
                pop_ctrl();
                cb_->end();  // block
                pop_ctrl();
                return ValType::empty;
            }
            case sema::Builtin::none: break;
        }
        return ValType::empty;
    }

    /// 枚举值（栈顶 i32）→ 成员名字符串句柄；值不在成员表里时给十进制整数文本
/// （`n as Color` 可能带进任意整数，打印不能因此崩掉或空着）。
/// 需要一个 i32 scratch 暂存值（`collect_scratch` 按枚举打印点逐个预留），
/// 然后一条 `值 == 成员值 ? 名字 : ...` 的链把名字选出来。
void emit_enum_name(TypeId et, NodeId at) {
        const auto tmp = scratch_local(ValType::i32);
        if (tmp == kNoSlot) {
            error(ErrCode::low_unsupported, at,
                  "内部错误：枚举打印需要 1 个临时局部，预扫描没算够");
            cb_->op(WOp::drop);
            cb_->i32_const(static_cast<std::int32_t>(intern_string("")));
            return;
        }
        const auto idx = sema_.type_of_name(ast_.type(et).pointee);
        if (idx == sema::kNoType || sema_.types[idx].enum_values.empty()) {
            coerce(*cb_, ValType::i32, ValType::i64);
            cb_->call(rt_index(abi::Rt::str_from_i64));
            return;
        }
        const auto& values = sema_.types[idx].enum_values;
        cb_->local_set(tmp);
        for (const auto& ev : values) {
            cb_->local_get(tmp);
            cb_->i32_const(ev.value);
            cb_->op(WOp::i32_eq);
            cb_->if_(ValType::i32);
            push_ctrl();
            cb_->i32_const(static_cast<std::int32_t>(intern_string(ast_.name_text(ev.name))));
            cb_->else_();
        }
        // 最内层 else：不认识的整数，按十进制打印。
        cb_->local_get(tmp);
        coerce(*cb_, ValType::i32, ValType::i64);
        cb_->call(rt_index(abi::Rt::str_from_i64));
        for (std::size_t i = 0; i < values.size(); ++i) {
            cb_->end();
            pop_ctrl();
        }
    }

    void emit_print_str(std::string_view s) {
        cb_->i32_const(static_cast<std::int32_t>(intern_string(s)));
        cb_->call(rt_index(abi::Rt::print_str));
    }

    /// 枚举成员名（`Color::red`）→ 成员值，**不依赖** sema 的逐节点符号。
    ///
    /// 为什么需要它：类型成员的**默认值**不在任何函数体里，sema 不会对那个表达式
    /// 结点做 `analyze_expr`（因此 symbols[node].kind == none），但合成构造/对象
    /// 初始化会把它重新降级一次。枚举成员是纯编译期常量，按名字查类型池即可。
    [[nodiscard]] auto enum_member_value(NodeId name_node) const -> const sema::EnumValue* {
        if (name_node == kNoNode || ast_.node(name_node).kind != NodeKind::name) return nullptr;
        const auto text = ast_.name_text(ast_.node(name_node).a);
        const auto sep = text.rfind("::");
        if (sep == std::string_view::npos) return nullptr;
        const auto prefix = text.substr(0, sep);
        const auto member = text.substr(sep + 2);
        for (const auto& ti : sema_.types) {
            if (!ti.is_enum) continue;
            if (ast_.name_text(ti.name) != prefix) continue;
            for (const auto& ev : ti.enum_values) {
                if (ast_.name_text(ev.name) == member) return &ev;
            }
            return nullptr;
        }
        return nullptr;
    }

    /// 按说明符打印一个值：`[<|>|^]?[width]?[type]`，type 为 `x`/`b`/`o`/`d` 或浮点 `.Nf`。
    /// 宽度通过运行时的 `str_pad` 实现（与 `std::format` 的宽度/对齐一致）。
    /// 其它说明符按普通值打印（不静默丢弃实参）。
    void emit_print_value_spec(NodeId arg, std::string_view spec) {
        if (spec.empty()) {
            emit_print_value(arg);
            return;
        }
        const auto ref = ast_.type(ast_.node(arg).type);
        // 解析：可选对齐、可选宽度、后缀
        std::size_t k = 0;
        int align = 1;  // 0=左 1=右 2=居中（str_pad 的约定）
        if (spec[k] == '<' || spec[k] == '>' || spec[k] == '^') {
            align = spec[k] == '<' ? 0 : (spec[k] == '^' ? 2 : 1);
            ++k;
        }
        // 零填充：`{:08}` / `{:>06}` —— 宽度前导 0 表示用 '0' 填充（C++/cpp2 语义）。
        bool zero_fill = false;
        if (k < spec.size() && spec[k] == '0') {
            zero_fill = true;
            ++k;
        }
        int width = 0;
        while (k < spec.size() && spec[k] >= '0' && spec[k] <= '9') {
            width = width * 10 + (spec[k] - '0');
            ++k;
        }
        const auto suffix = spec.substr(k);
        const auto pad_and_print = [&]() {
            if (width > 0) {
                cb_->i32_const(width);
                cb_->i32_const(align);
                if (zero_fill) {
                    cb_->i32_const(static_cast<std::int32_t>('0'));
                    cb_->call(rt_index(abi::Rt::str_pad_fill));
                } else {
                    cb_->call(rt_index(abi::Rt::str_pad));
                }
            }
            cb_->call(rt_index(abi::Rt::print_str));
        };
        if (ref.prim == Prim::error_) {
            // `std::error` 带格式说明符时按**消息字符串**排版（与 v0.22 打印 error 的观感一致）。
            (void)lower_expr(arg, ValType::i32);
            cb_->load(WOp::i32_load, 2, kErrorMessageOff);
            pad_and_print();
            return;
        }
        if (ref.prim == Prim::float32 || ref.prim == Prim::float64) {
            int prec = -1;
            if (!suffix.empty() && suffix[0] == '.') {
                prec = 0;
                bool ok = true;
                for (std::size_t q = 1; q < suffix.size(); ++q) {
                    if (suffix[q] == 'f' && q + 1 == suffix.size()) break;  // `.2` 与 `.2f` 等价
                    if (suffix[q] < '0' || suffix[q] > '9') {
                        ok = false;
                        break;
                    }
                    prec = prec * 10 + (suffix[q] - '0');
                }
                if (!ok) prec = -1;
            }
            const auto want = ref.prim == Prim::float32 ? ValType::f32 : ValType::f64;
            const auto got = lower_expr(arg, want);
            coerce(*cb_, got, ValType::f64);
            if (prec >= 0) {
                cb_->i32_const(prec);
                cb_->call(rt_index(abi::Rt::str_from_f64_prec));
            } else {
                cb_->call(rt_index(abi::Rt::str_from_f64));
            }
            pad_and_print();
            return;
        }
        const bool integer = ref.prim == Prim::int8 || ref.prim == Prim::uint8 ||
                             ref.prim == Prim::int16 || ref.prim == Prim::uint16 ||
                             ref.prim == Prim::int32 || ref.prim == Prim::uint32 ||
                             ref.prim == Prim::int64 || ref.prim == Prim::uint64 ||
                             // 枚举带显式整数说明符（`{:x}` / `{:08}`）时按底层整数排版：
                             // 无说明符才打成员名（spec.empty() 已在函数开头分派）。
                             ref.prim == Prim::enum_;
        if (integer && (suffix.empty() || suffix == "d" || suffix == "x" || suffix == "b" ||
                        suffix == "o")) {
            const auto got = lower_expr(arg, ValType::i64);
            coerce(*cb_, got, ValType::i64);
            if (suffix == "x") {
                cb_->call(rt_index(abi::Rt::str_from_i64_hex));
            } else if (suffix == "b") {
                cb_->call(rt_index(abi::Rt::str_from_i64_bin));
            } else if (suffix == "o") {
                cb_->call(rt_index(abi::Rt::str_from_i64_oct));
            } else {
                cb_->call(rt_index(abi::Rt::str_from_i64));
            }
            pad_and_print();
            return;
        }
        emit_print_value(arg);
    }


    void emit_print_value(NodeId arg) {
        if (ast_.node(arg).kind == NodeKind::format_spec) {
            const auto& fn = ast_.node(arg);
            const auto child = fn.first_child;
            const auto ref = ast_.type(ast_.node(child).type);
            if (ref.prim == Prim::float32 || ref.prim == Prim::float64) {
                const auto want = ref.prim == Prim::float32 ? ValType::f32 : ValType::f64;
                const auto got = lower_expr(child, want);
                coerce(*cb_, got, ValType::f64);
                cb_->i32_const(fixed_digits(ast_.string_at(fn.a)));
                cb_->call(rt_index(abi::Rt::print_f64_fixed));
                return;
            }
            emit_print_value(child);  // 非浮点：说明符无意义，按普通值打印
            return;
        }
        const auto t = ast_.node(arg).type;
        const auto ref = ast_.type(t);
        switch (ref.prim) {
            case Prim::string_: {
                (void)lower_expr(arg, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_str));
                break;
            }
            case Prim::error_: {
                // 直接打印 std::error 打印的是**消息**（与 v0.22 的 message 字符串一致），
                // 而不是对象句柄的数字。要码/分类请显式写 `e.code()` / `e.category()`。
                (void)lower_expr(arg, ValType::i32);
                cb_->load(WOp::i32_load, 2, kErrorMessageOff);
                cb_->call(rt_index(abi::Rt::print_str));
                break;
            }
            case Prim::bool_: {
                (void)lower_expr(arg, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_bool));
                break;
            }
            case Prim::enum_: {
                // 枚举打印**名字**（`(c)$` → `blue`）；未知值退化成十进制整数。
                const auto got = lower_expr(arg, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                emit_enum_name(t, arg);
                cb_->call(rt_index(abi::Rt::print_str));
                break;
            }
            case Prim::float32: {
                const auto got = lower_expr(arg, ValType::f32);
                coerce(*cb_, got, ValType::f64);
                cb_->call(rt_index(abi::Rt::print_f64));
                break;
            }
            case Prim::float64: {
                const auto got = lower_expr(arg, ValType::f64);
                coerce(*cb_, got, ValType::f64);
                cb_->call(rt_index(abi::Rt::print_f64));
                break;
            }
            case Prim::int64:
            case Prim::uint64: {
                const auto got = lower_expr(arg, ValType::i64);
                coerce(*cb_, got, ValType::i64);
                cb_->call(rt_index(abi::Rt::print_i64));
                break;
            }
            default: {
                const auto got = lower_expr(arg, ValType::i32);
                coerce(*cb_, got, ValType::i32);
                cb_->call(rt_index(abi::Rt::print_i32));
                break;
            }
        }
    }

    Ast& ast_;
    const sema::SemaResult& sema_;
    LowerOptions opt_{};
    std::size_t fold_count_{};
    LowerResult result_{};
    std::vector<Diagnostic> diags_{};
    ModuleBuilder mb_{};

    const SourceFile* src_{nullptr};
    // —— 动态派发（§2.1 @interface / §8）——
    std::vector<std::uint8_t> vt_blob_{};                          // 数据段里的方法表
    std::unordered_map<std::uint32_t, std::uint32_t> vtable_addr_{};  // 类型下标 → 方法表地址
    std::uint32_t dtor_sig_{0};  // `(i32) -> ()` 的类型索引（虚析构签名）
    std::unordered_map<std::uint32_t, std::uint32_t> synth_dtor_{};   // 类型下标 → 合成析构函数
    std::vector<std::uint32_t> user_globals_{};  // 用户全局的 wasm 全局索引（按声明序）
    /// `static` 局部（sema_.globals 下标）→ 它的 guard 全局索引；非 static 局部为 kNoSlot。
    /// guard 与存储全局同寿：0 = 未初始化 / 1 = 正在初始化 / 2 = 已完成。
    std::vector<std::uint32_t> static_guard_of_{};
    /// `static` 局部用户对象（sema_.globals 下标）→ 数据区静态槽地址；非此类为 kNoSlot。
    std::vector<std::uint32_t> static_obj_addr_{};
    /// 同上 → 退出期析构函数（`(i32) -> ()`）的 funcidx；无需析构时为 kNoSlot。
    std::vector<std::uint32_t> static_dtor_fn_{};
    /// 退出期完整析构函数的缓存（按需生成，见 `destroy_fn_of`）。
    std::unordered_map<std::uint32_t, std::uint32_t> destroy_fn_{};       // 类型下标 → 析构
    std::unordered_map<TypeId, std::uint32_t> destroy_vec_fn_{};          // vector 类型 → 元素循环
    std::unordered_map<TypeId, std::uint32_t> destroy_uptr_fn_{};         // unique_ptr 类型 → delete
    std::array<bool, abi::kRtCount> needed_{};
    /// 初值**必须**是 kNoImport。默认的零初始化会让"没预扫描到的导入"读到 0，
    /// 而 0 是合法 funcidx（`print_str`）——于是漏登记会退化成"调到别人的函数"，
    /// 产物校验在几十行之外报一句"栈类型不符"。填满 kNoImport 后，同一种漏登记
    /// 会当场变成一条可读的内部错误。
    std::array<std::uint32_t, abi::kRtCount> rt_index_{[] {
        std::array<std::uint32_t, abi::kRtCount> a{};
        a.fill(0xFFFF'FFFFu);
        return a;
    }()};
    /// 宿主符号 → funcidx（下标与 `sema_.host_refs` 对齐；常量项为 kNoImport）。
    std::vector<std::uint32_t> host_func_of_ref_{};
    static constexpr std::uint32_t kNoImport = 0xFFFF'FFFFu;

    /// 按 NodeId 直接下标的表（只用于 `func_index_`：值只有 4 字节，稠密下标才划算）。
    /// `func_types_` 保持 unordered_map —— FuncType 有 56 字节，按 NodeId 稠密存放
    /// 会把 ~176k 个槽撑到 10MB 级（实测反而更慢）。
    class IndexTable {
    public:
        struct Iter {
            const IndexTable* table{};
            NodeId key{};
            bool found{false};
            mutable std::pair<NodeId, std::uint32_t> proxy_{};
            [[nodiscard]] auto operator!=(const Iter& o) const noexcept -> bool {
                return found != o.found;
            }
            [[nodiscard]] auto operator==(const Iter& o) const noexcept -> bool {
                return found == o.found;
            }
            [[nodiscard]] auto operator->() const -> const std::pair<NodeId, std::uint32_t>* {
                proxy_ = std::pair<NodeId, std::uint32_t>{key, table->values_[key]};
                return &proxy_;
            }
        };
        void reserve(std::size_t) {}
        auto operator[](NodeId k) -> std::uint32_t& {
            if (k >= values_.size()) {
                values_.resize(static_cast<std::size_t>(k) + 1, kNoSlot);
                present_.resize(static_cast<std::size_t>(k) + 1, false);
            }
            present_[k] = true;
            return values_[k];
        }
        [[nodiscard]] auto find(NodeId k) const -> Iter {
            return Iter{this, k, k < values_.size() && present_[k]};
        }
        [[nodiscard]] auto end() const -> Iter { return Iter{this, 0, false}; }

    private:
        std::vector<std::uint32_t> values_{};
        std::vector<bool> present_{};
    };

    IndexTable func_index_{};
    /// 函数声明 → funcref table 槽号（函数值 `(T) -> R` 的值表示）
    std::unordered_map<NodeId, std::uint32_t> func_slot_{};
    /// 函数值用的 table 下标（vtable 用 0，这里是 1）
    std::uint32_t funcref_table_{0};
    /// 形参表里有变长参数（`xs...: T`）的函数：调用点要先构造 vector<T>。
    std::unordered_set<NodeId> variadic_funcs_{};
    std::unordered_map<NodeId, cupel::wasm::FuncType> func_types_{};
    /// 走 sret 的函数：decl → 返回的对象类型（调用点据此分配目的槽）
    std::unordered_map<NodeId, TypeId> sret_funcs_{};
    bool funcs_declared_{false};
    std::unordered_map<TypeId, std::uint32_t> tag_index_{};
    /// §9.4：模块里是否真的产生了 `cpp.*` 宿主函数导入（宿主异常通道的前提）。
    bool has_host_imports_{false};
    /// `std::error` 的 tag 下标（`tag_for` 分配时记录；kNoErrorTag = 模块里没有）。
    std::uint32_t error_tag_index_{cupel::wasm::WasmModule::kNoErrorTag};
    std::unordered_map<NodeId, std::uint32_t> temp_of_expr_{};
    std::unordered_set<NodeId> can_throw_{};

    // —— 闭包（§2.9）——
    /// 模块里有带捕获的 lambda ⇒ 才生成"闭包环境全局"与调用点的 env 搬运指令。
    /// 没有闭包的程序产物保持逐字节不变（golden / opt 快照不受影响）。
    bool has_closures_{false};
    /// 函数声明 → 语义信息（捕获表从这里读）。
    std::unordered_map<NodeId, const sema::FuncInfo*> func_info_{};
    /// 当前闭包环境指针的 wasm 全局（kNoSlot = 本模块没有闭包）。
    std::uint32_t closure_env_global_{kNoSlot};
    /// 本函数的环境指针局部（函子体的捕获读取走它），kNoSlot = 不是带捕获的闭包。
    std::uint32_t env_local_{kNoSlot};

    std::string string_blob_{};
    std::unordered_map<std::string, std::uint32_t> string_offsets_{};

    CodeBuilder* cb_{};
    std::vector<int> ctrl_{};
    std::vector<LoopCtx> loop_stack_{};
    const sema::FuncInfo* current_func_{};
    TypeId current_return_{};

};

}  // namespace

auto lower(Ast& ast, const sema::SemaResult& sema, LowerOptions options,
           const SourceFile* source) -> LowerResult {
    g_lower_prescan_ns = 0;
    g_lower_emit_ns = 0;
    g_lower_func_count = 0;
    Lowerer l{ast, sema, options, source};
    auto r = l.run();
    if (env_flag("CUPEL_PROFILE_LOWER")) {
        std::println(std::cerr,
                     "[lower] prescan={:.1f}ms emit={:.1f}ms（共 {} 次函数降级）",
                     static_cast<double>(g_lower_prescan_ns) / 1e6,
                     static_cast<double>(g_lower_emit_ns) / 1e6, g_lower_func_count);
    }
    return r;
}

}  // namespace cupel::lower
