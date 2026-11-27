// cupel.wasm:validate —— 类型栈校验（1:1 复刻规范 §3.3 valid/instructions.rst）。
// 校验通过的模块在执行期无需再逐条检查类型（这是解释器安全边界的前提）。
export module cupel.wasm:validate;

import std;
import cupel.core;
import :types;

export namespace cupel::wasm {

/// 校验整模块。失败返回诊断（E_WASM_0304），成功返回空。
/// 校验内容：函数索引/类型索引/局部索引/全局索引合法、指令类型栈一致、控制结构配对、内存存在性。
[[nodiscard]] auto validate(const WasmModule& module) -> Status;

}  // namespace cupel::wasm

namespace cupel::wasm {

namespace {

struct TypeSig {
    std::uint8_t in_count{};
    ValType in0{ValType::i32};
    ValType in1{ValType::i32};
    ValType in2{ValType::i32};
    std::uint8_t out_count{};
    ValType out0{ValType::i32};

    [[nodiscard]] constexpr auto in_at(std::uint8_t k) const noexcept -> ValType {
        return k == 0 ? in0 : (k == 1 ? in1 : in2);
    }
};

[[nodiscard]] constexpr auto unary(ValType in, ValType out) noexcept -> TypeSig {
    TypeSig s{};
    s.in_count = 1;
    s.in0 = in;
    s.out_count = 1;
    s.out0 = out;
    return s;
}
[[nodiscard]] constexpr auto binary(ValType in, ValType out) noexcept -> TypeSig {
    TypeSig s{};
    s.in_count = 2;
    s.in0 = in;
    s.in1 = in;
    s.out_count = 1;
    s.out0 = out;
    return s;
}
[[nodiscard]] constexpr auto ternary(ValType a, ValType b, ValType c, ValType out) noexcept
    -> TypeSig {
    TypeSig s{};
    s.in_count = 3;
    s.in0 = a;
    s.in1 = b;
    s.in2 = c;
    s.out_count = 1;
    s.out0 = out;
    return s;
}

/// 指令类型签名。用 opcode 的连续性归类（规范里这些区间本来就是成组的）。
[[nodiscard]] constexpr auto signature(Op op) noexcept -> TypeSig {
    using V = ValType;
    const auto b = static_cast<std::uint16_t>(op);
    if (op == Op::i32_eqz) return unary(V::i32, V::i32);
    if (b >= 0x46 && b <= 0x4F) return binary(V::i32, V::i32);
    if (op == Op::i64_eqz) return unary(V::i64, V::i32);
    if (b >= 0x51 && b <= 0x5A) return binary(V::i64, V::i32);
    if (b >= 0x5B && b <= 0x60) return binary(V::f32, V::i32);
    if (b >= 0x61 && b <= 0x66) return binary(V::f64, V::i32);
    if (b >= 0x67 && b <= 0x69) return unary(V::i32, V::i32);
    if (b >= 0x6A && b <= 0x78) return binary(V::i32, V::i32);
    if (b >= 0x79 && b <= 0x7B) return unary(V::i64, V::i64);
    if (b >= 0x7C && b <= 0x8A) return binary(V::i64, V::i64);
    if (b >= 0x8B && b <= 0x91) return unary(V::f32, V::f32);
    if (b >= 0x92 && b <= 0x98) return binary(V::f32, V::f32);
    if (b >= 0x99 && b <= 0x9F) return unary(V::f64, V::f64);
    if (b >= 0xA0 && b <= 0xA6) return binary(V::f64, V::f64);
    switch (op) {
        // threads 提案（§6.4）：返回 0=ok / 1=not-equal / 2=timed-out；notify 返回唤醒数。
        // 注意 in0/in1/in2 是**按弹出顺序**（栈顶优先）：wait 的栈形是
        // [addr, expected, timeout]，所以先 i64 timeout，再 expected，最后 addr。
        case Op::memory_atomic_notify: return binary(V::i32, V::i32);
        case Op::i32_atomic_load: return unary(V::i32, V::i32);
        case Op::memory_atomic_fence: {
            TypeSig s{};  // 0 入 0 出
            return s;
        }
        case Op::i32_atomic_rmw_xchg:
        case Op::i32_atomic_rmw_add: {
            TypeSig s{};
            s.in_count = 2;
            s.in0 = V::i32;
            s.in1 = V::i32;
            s.out_count = 1;
            s.out0 = V::i32;
            return s;
        }
        case Op::i32_atomic_rmw_cmpxchg: {
            // 栈序 [addr i32, expected i32, replacement i32]：in0 = 栈顶。
            TypeSig s{};
            s.in_count = 3;
            s.in0 = V::i32;
            s.in1 = V::i32;
            s.in2 = V::i32;
            s.out_count = 1;
            s.out0 = V::i32;
            return s;
        }
        case Op::i64_atomic_rmw_cmpxchg: {
            TypeSig s{};
            s.in_count = 3;
            s.in0 = V::i64;
            s.in1 = V::i64;
            s.in2 = V::i32;
            s.out_count = 1;
            s.out0 = V::i64;
            return s;
        }
        case Op::i64_atomic_rmw_xchg:
        case Op::i64_atomic_rmw_add: {
            // in0 = 栈顶（值 i64），in1 = 次顶（地址 i32）——与 wait32 的约定一致。
            TypeSig s{};
            s.in_count = 2;
            s.in0 = V::i64;
            s.in1 = V::i32;
            s.out_count = 1;
            s.out0 = V::i64;
            return s;
        }
        case Op::i64_atomic_load: return unary(V::i32, V::i64);
        case Op::memory_atomic_wait32: return ternary(V::i64, V::i32, V::i32, V::i32);
        case Op::memory_atomic_wait64: return ternary(V::i64, V::i64, V::i32, V::i32);
        case Op::i32_wrap_i64: return unary(V::i64, V::i32);
        case Op::i32_trunc_f32_s:
        case Op::i32_trunc_f32_u: return unary(V::f32, V::i32);
        case Op::i32_trunc_f64_s:
        case Op::i32_trunc_f64_u: return unary(V::f64, V::i32);
        case Op::i64_extend_i32_s:
        case Op::i64_extend_i32_u: return unary(V::i32, V::i64);
        case Op::i64_trunc_f32_s:
        case Op::i64_trunc_f32_u: return unary(V::f32, V::i64);
        case Op::i64_trunc_f64_s:
        case Op::i64_trunc_f64_u: return unary(V::f64, V::i64);
        case Op::f32_convert_i32_s:
        case Op::f32_convert_i32_u: return unary(V::i32, V::f32);
        case Op::f32_convert_i64_s:
        case Op::f32_convert_i64_u: return unary(V::i64, V::f32);
        case Op::f32_demote_f64: return unary(V::f64, V::f32);
        case Op::f64_convert_i32_s:
        case Op::f64_convert_i32_u: return unary(V::i32, V::f64);
        case Op::f64_convert_i64_s:
        case Op::f64_convert_i64_u: return unary(V::i64, V::f64);
        case Op::f64_promote_f32: return unary(V::f32, V::f64);
        case Op::i32_reinterpret_f32: return unary(V::f32, V::i32);
        case Op::i64_reinterpret_f64: return unary(V::f64, V::i64);
        case Op::f32_reinterpret_i32: return unary(V::i32, V::f32);
        case Op::f64_reinterpret_i64: return unary(V::i64, V::f64);
        case Op::i32_extend8_s:
        case Op::i32_extend16_s: return unary(V::i32, V::i32);
        case Op::i64_extend8_s:
        case Op::i64_extend16_s:
        case Op::i64_extend32_s: return unary(V::i64, V::i64);
        default: break;
    }
    return TypeSig{};
}

[[nodiscard]] constexpr auto load_result(Op op) noexcept -> std::optional<ValType> {
    switch (op) {
        case Op::i32_load:
        case Op::i32_load8_s:
        case Op::i32_load8_u:
        case Op::i32_load16_s:
        case Op::i32_load16_u: return ValType::i32;
        case Op::i64_load:
        case Op::i64_load8_s:
        case Op::i64_load8_u:
        case Op::i64_load16_s:
        case Op::i64_load16_u:
        case Op::i64_load32_s:
        case Op::i64_load32_u: return ValType::i64;
        case Op::f32_load: return ValType::f32;
        case Op::f64_load: return ValType::f64;
        default: return std::nullopt;
    }
}

[[nodiscard]] constexpr auto store_value(Op op) noexcept -> std::optional<ValType> {
    switch (op) {
        case Op::i32_store:
        case Op::i32_store8:
        case Op::i32_store16:
        case Op::i32_atomic_store: return ValType::i32;
        case Op::i64_store:
        case Op::i64_store8:
        case Op::i64_store16:
        case Op::i64_store32:
        case Op::i64_atomic_store: return ValType::i64;
        case Op::f32_store: return ValType::f32;
        case Op::f64_store: return ValType::f64;
        default: return std::nullopt;
    }
}

struct ControlFrame {
    CtrlInfo::Kind kind{};
    std::size_t height{};
    std::uint32_t arity{};
    ValType result{ValType::empty};
    // 进入该结构时外层的"不可达"状态，end 时恢复（不可达不跨结构边界泄漏）
    bool poly_at_entry{};
    std::size_t poly_height_at_entry{};
    // try_table 不是标签（不能作 br 目标），跳转深度必须跳过它（§23.4）。
    bool is_try{false};
};

[[nodiscard]] auto describe_op(Op op) -> std::string { return std::string{op_name(op)}; }

}  // namespace

auto validate(const WasmModule& module) -> Status {
    auto bad = [](std::string msg) -> Status {
        return failure(ErrCode::wasm_validate_failed, SourcePos{}, std::move(msg));
    };

    // —— 模块级 ——
    for (std::uint32_t i = 0; i < module.funcs.size(); ++i) {
        const auto& f = module.funcs[i];
        if (f.type_index >= module.types.size()) return bad("函数类型索引越界");
        if (f.type.results.size() > 4) return bad("函数结果个数超过上限 4（多值返回）");
        if (f.local_types_flat.size() != f.type.params.size() + f.locals.size()) {
            return bad("局部索引空间与声明不一致");
        }
    }
    for (const auto& e : module.exports) {
        if (e.kind == ExternKind::func &&
            e.index >= module.imports.size() + module.funcs.size()) {
            return bad(std::format("导出 '{}' 的函数索引越界", e.name));
        }
    }

    // —— 函数级：类型栈 ——
    for (std::uint32_t fi = 0; fi < module.funcs.size(); ++fi) {
        const auto& f = module.funcs[fi];
        std::vector<ValType> stack;
        std::vector<ControlFrame> ctrl;
        ctrl.push_back(ControlFrame{CtrlInfo::Kind::block, 0, 0, ValType::empty, false, 0});

        // 规范 §3.3 的"多态栈"：进入不可达区后，该帧内低于 poly_height 的弹出
        // 一律成功（视为 Unknown 值），这样 unreachable 之后的死代码也能通过校验。
        bool poly = false;
        std::size_t poly_height = 0;

        auto pop_expect = [&](ValType want) -> bool {
            if (stack.size() > poly_height) {
                if (stack.back() != want) return false;
                stack.pop_back();
                return true;
            }
            return poly;
        };
        auto fail_at = [&](std::uint32_t pc, std::string msg) -> Status {
            return bad(std::format("函数 #{} pc={} 指令 {}: {}", fi, pc,
                                   describe_op(f.code[pc].op), msg));
        };
        auto enter_unreachable = [&] {
            poly = true;
            poly_height = stack.size();
        };
        auto frame_height_ok = [&](const ControlFrame& fr) -> bool {
            if (poly) return true;
            if (fr.arity == 1) {
                // 结果类型必须与 blocktype 一致
                return pop_expect(fr.result);
            }
            return stack.size() == fr.height;
        };

        for (std::uint32_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& ins = f.code[pc];
            const auto op = ins.op;
            switch (op) {
                case Op::unreachable:
                    enter_unreachable();
                    break;
                case Op::nop: break;
                case Op::block:
                case Op::loop:
                case Op::if_: {
                    if (ins.a >= f.ctrl.size()) return fail_at(pc, "ctrl 索引越界");
                    const auto& ci = f.ctrl[ins.a];
                    if (op == Op::if_) {
                        if (!pop_expect(ValType::i32)) return fail_at(pc, "条件不是 i32");
                    }
                    ctrl.push_back(ControlFrame{ci.kind, stack.size(), ci.arity, ci.result, poly,
                                                poly_height});
                    break;
                }
                case Op::else_: {
                    if (ctrl.size() <= 1 || ctrl.back().kind != CtrlInfo::Kind::if_) {
                        return fail_at(pc, "else 没有匹配的 if");
                    }
                    const auto frame = ctrl.back();
                    if (!frame_height_ok(frame)) {
                        return fail_at(pc, "then 分支的结果与 blocktype 不符");
                    }
                    stack.resize(frame.height,
                                 frame.result == ValType::empty ? ValType::i32 : frame.result);
                    poly = frame.poly_at_entry;
                    poly_height = frame.poly_height_at_entry;
                    break;
                }
                case Op::end: {
                    if (ctrl.size() == 1) {
                        // 函数体结束：栈上必须正好是声明的结果
                        if (!poly) {
                            if (stack.size() != f.type.results.size()) {
                                return fail_at(pc,
                                               std::format("函数末尾栈高度 {} != 返回个数 {}",
                                                           stack.size(), f.type.results.size()));
                            }
                            for (std::size_t k = 0; k < f.type.results.size(); ++k) {
                                const auto want = f.type.results[f.type.results.size() - 1 - k];
                                if (!pop_expect(want)) return fail_at(pc, "返回值类型不符");
                            }
                        }
                        break;
                    }
                    const auto frame = ctrl.back();
                    ctrl.pop_back();
                    if (frame.is_try) {
                        // try_table 的 body 正常路径以 br/throw 结束（不可达）；之后的代码
                        // 只可能从 catch 分支进入，进入时目标 label 的 bt 值已在栈上。
                        // 校验器据此把 end 之后视为"不可达区"，由目标 block 的 end 补形。
                        if (poly) {
                            stack.resize(frame.height);
                            poly = true;
                            poly_height = frame.height;
                        } else {
                            if (stack.size() != frame.height + frame.arity) {
                                return fail_at(pc, std::format(
                                    "try_table 的 body 栈高 {} 与 blocktype {}+{} 不符",
                                    stack.size(), frame.height, frame.arity));
                            }
                            poly = frame.poly_at_entry;
                            poly_height = frame.poly_height_at_entry;
                        }
                        break;
                    }
                    if (!frame_height_ok(frame)) {
                        return fail_at(pc, std::format("end 处的结果与 blocktype 不符（栈高 {}，期望 {}+{}）",
                                                       stack.size(), frame.height, frame.arity));
                    }
                    stack.resize(frame.height + frame.arity,
                                 frame.result == ValType::empty ? ValType::i32 : frame.result);
                    poly = frame.poly_at_entry;
                    poly_height = frame.poly_height_at_entry;
                    break;
                }
                case Op::br:
                case Op::br_if: {
                    if (op == Op::br_if) {
                        if (!pop_expect(ValType::i32)) return fail_at(pc, "br_if 条件不是 i32");
                    }
                    // 标签索引空间不含 try_table：按"跳过的 try 帧"逐层向里数。
                    const ControlFrame* target = nullptr;
                    std::uint32_t depth = ins.b;
                    for (auto it = ctrl.rbegin(); it != ctrl.rend(); ++it) {
                        if (it->is_try) continue;
                        if (depth == 0) {
                            target = &*it;
                            break;
                        }
                        --depth;
                    }
                    if (target == nullptr) return fail_at(pc, "跳转深度越界");
                    if (!poly) {
                        if (stack.size() < target->height + target->arity) {
                            return fail_at(pc, "跳转目标缺少结果值");
                        }
                        if (target->arity == 1 && stack.back() != target->result) {
                            return fail_at(pc, "跳转目标的结果类型不符");
                        }
                    }
                    if (op == Op::br) enter_unreachable();
                    break;
                }
                case Op::br_table: {
                    // 索引是 i32；每个标签（含末尾 default）都要能解析到目标，
                    // 且所有标签的目标签名必须一致（wasm 的 br_table 规则）。
                    if (!pop_expect(ValType::i32)) return fail_at(pc, "br_table 索引不是 i32");
                    if (ins.a >= f.br_tables.size()) {
                        return fail_at(pc, "br_table 标签表下标越界");
                    }
                    const auto& labels = f.br_tables[ins.a];
                    if (labels.empty()) return fail_at(pc, "br_table 标签表为空");
                    ValType want = ValType::empty;
                    std::uint32_t want_arity = 0;
                    bool first = true;
                    for (const auto lab : labels) {
                        const ControlFrame* target = nullptr;
                        std::uint32_t depth = lab;
                        for (auto it = ctrl.rbegin(); it != ctrl.rend(); ++it) {
                            if (it->is_try) continue;
                            if (depth == 0) {
                                target = &*it;
                                break;
                            }
                            --depth;
                        }
                        if (target == nullptr) return fail_at(pc, "br_table 标签深度越界");
                        if (first) {
                            want = target->result;
                            want_arity = target->arity;
                            first = false;
                        } else if (target->arity != want_arity || target->result != want) {
                            return fail_at(pc, "br_table 各标签的结果类型不一致");
                        }
                        if (!poly && stack.size() < target->height + target->arity) {
                            return fail_at(pc, "br_table 目标缺少结果值");
                        }
                    }
                    enter_unreachable();
                    break;
                }
                case Op::return_: {
                    if (!poly) {
                        if (stack.size() < f.type.results.size()) return fail_at(pc, "return 缺少返回值");
                        for (std::size_t k = 0; k < f.type.results.size(); ++k) {
                            const auto want = f.type.results[f.type.results.size() - 1 - k];
                            if (!pop_expect(want)) return fail_at(pc, "返回值类型不符");
                        }
                    }
                    enter_unreachable();
                    break;
                }
                case Op::call: {
                    if (ins.a >= module.imports.size() + module.funcs.size()) {
                        return fail_at(pc, "函数索引越界");
                    }
                    const auto& ft = module.func_type(ins.a);
                    for (auto it = ft.params.rbegin(); it != ft.params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "实参类型不符");
                    }
                    for (auto r : ft.results) stack.push_back(r);
                    break;
                }
                case Op::call_indirect: {
                    // 栈顶是表槽下标（i32），其下是实参（规范 §3.3.2.7：先弹下标再弹参数）
                    if (ins.a >= module.types.size()) return fail_at(pc, "call_indirect 的类型索引越界");
                    if (ins.b >= module.tables.size()) return fail_at(pc, "call_indirect 的表索引越界");
                    if (!pop_expect(wasm::ValType::i32)) return fail_at(pc, "call_indirect 缺少表下标");
                    const auto& ft = module.types[ins.a];
                    for (auto it = ft.params.rbegin(); it != ft.params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "call_indirect 的实参类型不符");
                    }
                    for (auto r : ft.results) stack.push_back(r);
                    break;
                }
                case Op::try_table: {
                    if (ins.a >= f.catches.size()) return fail_at(pc, "catch 表索引越界");
                    const auto& table = f.catches[ins.a];
                    for (const auto& c : table.clauses) {
                        if (c.kind == wasm::CatchClause::Kind::catch_ ||
                            c.kind == wasm::CatchClause::Kind::catch_ref) {
                            if (c.tag >= module.tags.size()) return fail_at(pc, "catch 的 tag 越界");
                        }
                        // catch 分支把 tag 参数（+ exnref）压到目标标签上，
                        // 因此目标 blocktype 的 arity 必须与之相等。
                        if (c.target_ctrl >= f.ctrl.size()) return fail_at(pc, "catch 目标越界");
                        std::uint32_t payload = 0;
                        if (c.kind == wasm::CatchClause::Kind::catch_) {
                            payload = static_cast<std::uint32_t>(
                                module.tags[c.tag].type.params.size());
                        } else if (c.kind == wasm::CatchClause::Kind::catch_ref) {
                            payload = static_cast<std::uint32_t>(
                                          module.tags[c.tag].type.params.size()) +
                                      1u;
                        } else if (c.kind == wasm::CatchClause::Kind::catch_all_ref) {
                            payload = 1;
                        }
                        if (f.ctrl[c.target_ctrl].arity != payload) {
                            return fail_at(pc, std::format(
                                "catch 目标标签的 arity {} 与压入值个数 {} 不符",
                                f.ctrl[c.target_ctrl].arity, payload));
                        }
                    }
                    ctrl.push_back(ControlFrame{CtrlInfo::Kind::block, stack.size(), ins.b,
                                                ins.b != 0 ? ValType::exnref : ValType::empty,
                                                poly, poly_height, true});
                    break;
                }
                case Op::throw_: {
                    if (ins.a >= module.tags.size()) return fail_at(pc, "throw 的 tag 越界");
                    const auto& params = module.tags[ins.a].type.params;
                    for (auto it = params.rbegin(); it != params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "throw 的实参类型不符");
                    }
                    enter_unreachable();
                    break;
                }
                case Op::throw_ref:
                    if (!pop_expect(ValType::exnref)) return fail_at(pc, "throw_ref 需要 exnref");
                    enter_unreachable();
                    break;
                case Op::drop:
                    if (!poly && stack.empty()) return fail_at(pc, "drop 时栈为空");
                    if (stack.size() > poly_height) stack.pop_back();
                    break;
                case Op::select: {
                    if (!pop_expect(ValType::i32)) return fail_at(pc, "select 条件不是 i32");
                    if (!poly && stack.size() < 2) return fail_at(pc, "select 缺操作数");
                    ValType t1 = ValType::i32;
                    ValType t2 = ValType::i32;
                    if (stack.size() > poly_height) {
                        t2 = stack.back();
                        stack.pop_back();
                    }
                    if (stack.size() > poly_height) {
                        t1 = stack.back();
                        stack.pop_back();
                    }
                    if (t1 != t2) return fail_at(pc, "select 两侧类型不同");
                    stack.push_back(t1);
                    break;
                }
                case Op::local_get: {
                    if (ins.a >= f.local_types_flat.size()) return fail_at(pc, "局部索引越界");
                    stack.push_back(f.local_types_flat[ins.a]);
                    break;
                }
                case Op::local_set:
                case Op::local_tee: {
                    if (ins.a >= f.local_types_flat.size()) return fail_at(pc, "局部索引越界");
                    if (!pop_expect(f.local_types_flat[ins.a])) {
                        return fail_at(pc, std::format("局部赋值类型不符（局部 #{} 需要 {}，栈上不是）",
                                                       ins.a,
                                                       valtype_name(f.local_types_flat[ins.a])));
                    }
                    if (op == Op::local_tee) stack.push_back(f.local_types_flat[ins.a]);
                    break;
                }
                case Op::global_get: {
                    if (ins.a >= module.globals.size()) return fail_at(pc, "全局索引越界");
                    stack.push_back(module.globals[ins.a].type);
                    break;
                }
                case Op::global_set: {
                    if (ins.a >= module.globals.size()) return fail_at(pc, "全局索引越界");
                    if (!module.globals[ins.a].mut) return fail_at(pc, "向不可变全局赋值");
                    if (!pop_expect(module.globals[ins.a].type)) return fail_at(pc, "全局赋值类型不符");
                    break;
                }
                case Op::memory_size:
                    if (!module.has_memory) return fail_at(pc, "memory.size 但没有 memory 段");
                    stack.push_back(ValType::i32);
                    break;
                case Op::memory_grow:
                    if (!module.has_memory) return fail_at(pc, "memory.grow 但没有 memory 段");
                    if (!pop_expect(ValType::i32)) return fail_at(pc, "memory.grow 参数不是 i32");
                    stack.push_back(ValType::i32);
                    break;
                case Op::i32_const: stack.push_back(ValType::i32); break;
                case Op::i64_const: stack.push_back(ValType::i64); break;
                case Op::f32_const: stack.push_back(ValType::f32); break;
                case Op::f64_const: stack.push_back(ValType::f64); break;
                default: {
                    if (auto lt = load_result(op); lt) {
                        if (!module.has_memory) return fail_at(pc, "内存指令但没有 memory 段");
                        if (!pop_expect(ValType::i32)) return fail_at(pc, "地址不是 i32");
                        stack.push_back(*lt);
                        break;
                    }
                    if (auto sv = store_value(op); sv) {
                        if (!module.has_memory) return fail_at(pc, "内存指令但没有 memory 段");
                        if (!pop_expect(*sv)) return fail_at(pc, "store 值类型不符");
                        if (!pop_expect(ValType::i32)) return fail_at(pc, "store 地址不是 i32");
                        break;
                    }
                    if ((op == Op::memory_atomic_notify || op == Op::memory_atomic_wait32 ||
                         op == Op::memory_atomic_wait64) &&
                        !module.has_memory) {
                        return fail_at(pc, "原子内存指令但没有 memory 段");
                    }
                    if (op == Op::memory_atomic_fence) {
                        // 0 入 0 出，且不能被"in_count==0 && out_count==0 ⇒ 不支持"误判。
                        break;
                    }
                    const auto sig = signature(op);
                    if (sig.in_count == 0 && sig.out_count == 0) {
                        return fail_at(pc, "不支持的指令（或缺少签名）");
                    }
                    for (std::uint8_t k = 0; k < sig.in_count; ++k) {
                        if (!pop_expect(sig.in_at(k))) return fail_at(pc, "操作数类型不符");
                    }
                    for (std::uint8_t k = 0; k < sig.out_count; ++k) stack.push_back(sig.out0);
                    break;
                }
            }
        }
        if (!ctrl.empty() && ctrl.size() != 1) return bad("函数体缺少 end");
    }
    return std::nullopt;
}

}  // namespace cupel::wasm
