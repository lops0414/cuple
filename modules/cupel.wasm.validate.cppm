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

/// 原子访存（0xFE 0x10..0x4E）的栈签名。threads 提案的类型规则：
///   load   : [i32] -> [t]
///   store  : [i32, t] -> []
///   rmw    : [i32, t] -> [t]      （返回**旧值**，窄形态零扩展到 t）
///   cmpxchg: [i32, t, t] -> [t]   （地址、期望值、替换值；返回旧值）
/// 窄形态的操作数/结果仍是 t（i32 或 i64），只在执行期按位宽截断/零扩展。
/// in0 表示**栈顶**：store 的栈序是 [addr, value]，所以 in0 = value。
[[nodiscard]] constexpr auto atomic_signature(Op op) noexcept -> std::optional<TypeSig> {
    if (atomic_mem_width(op) == 0) return std::nullopt;
    const auto t = atomic_value_type(op);
    TypeSig s{};
    if (atomic_is_cmpxchg(op)) {
        s.in_count = 3;
        s.in0 = t;           // replacement（栈顶）
        s.in1 = t;           // expected
        s.in2 = ValType::i32;  // addr
        s.out_count = 1;
        s.out0 = t;
    } else if (atomic_is_store(op)) {
        s.in_count = 2;
        s.in0 = t;             // value（栈顶）
        s.in1 = ValType::i32;  // addr
    } else if (atomic_is_load(op)) {
        s.in_count = 1;
        s.in0 = ValType::i32;  // addr
        s.out_count = 1;
        s.out0 = t;
    } else {  // rmw.add/sub/and/or/xor/xchg
        s.in_count = 2;
        s.in0 = t;             // value（栈顶）
        s.in1 = ValType::i32;  // addr
        s.out_count = 1;
        s.out0 = t;
    }
    return s;
}

/// 指令类型签名。用 opcode 的连续性归类（规范里这些区间本来就是成组的）。
[[nodiscard]] constexpr auto signature(Op op) noexcept -> TypeSig {
    using V = ValType;
    if (const auto atomic = atomic_signature(op); atomic.has_value()) return *atomic;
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
        case Op::memory_atomic_fence: {
            TypeSig s{};  // 0 入 0 出
            return s;
        }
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
        case Op::i32_trunc_sat_f32_s:
        case Op::i32_trunc_sat_f32_u: return unary(V::f32, V::i32);
        case Op::i32_trunc_sat_f64_s:
        case Op::i32_trunc_sat_f64_u: return unary(V::f64, V::i32);
        case Op::i64_trunc_sat_f32_s:
        case Op::i64_trunc_sat_f32_u: return unary(V::f32, V::i64);
        case Op::i64_trunc_sat_f64_s:
        case Op::i64_trunc_sat_f64_u: return unary(V::f64, V::i64);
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

/// 访存指令的**自然对齐**指数：`align` 立即数只是个提示，但规范要求
/// `2^align ≤ 访问宽度`（validation: "alignment must not be larger than natural"）。
/// 注意这与"地址必须对齐"无关——非对齐地址照样合法执行，只有这里提示的上界要校验。
/// 原子访存不走这张表：threads 提案要求 align **恰好**等于自然对齐，
/// 见 `atomic_natural_align`（types 分区）与 default 分支里的原子校验。
[[nodiscard]] constexpr auto natural_align(Op op) noexcept -> std::optional<std::uint32_t> {
    switch (op) {
        case Op::i32_load8_s:
        case Op::i32_load8_u:
        case Op::i64_load8_s:
        case Op::i64_load8_u:
        case Op::i32_store8:
        case Op::i64_store8: return 0;
        case Op::i32_load16_s:
        case Op::i32_load16_u:
        case Op::i64_load16_s:
        case Op::i64_load16_u:
        case Op::i32_store16:
        case Op::i64_store16: return 1;
        case Op::i32_load:
        case Op::i32_store:
        case Op::f32_load:
        case Op::f32_store:
        case Op::i64_load32_s:
        case Op::i64_load32_u:
        case Op::i64_store32: return 2;
        case Op::i64_load:
        case Op::i64_store:
        case Op::f64_load:
        case Op::f64_store: return 3;
        default: return std::nullopt;
    }
}

/// 多态栈上的"未知类型"（规范 §3.3 附录里的 Bot）。ValType 的底层类型是 uint8_t，
/// 0xFF 不对应任何合法 valtype 编码，所以拿来当哨兵；它只在 validator 内部流通，
/// 不会被写回模块（执行期看到它之前，end 已经把声明结果类型补回栈上）。
constexpr ValType kBot = static_cast<ValType>(0xFF);

/// 实际类型与期望类型是否兼容：未知类型与任何类型兼容（Bot 是"主选择"）。
[[nodiscard]] constexpr auto matches(ValType actual, ValType expect) noexcept -> bool {
    return actual == expect || actual == kBot || expect == kBot;
}

/// 校验期控制帧（规范附录 §3.3 "control frame"）。
/// 与解码产物 CtrlInfo 的区别：CtrlInfo 只描述结构本身；这里额外记录
/// 进入结构时的操作数栈高，以及"本帧是否已进入不可达区"，用于多态栈与精确栈高检查。
struct ControlFrame {
    CtrlInfo::Kind kind{};
    std::size_t height{};   ///< 进入结构时的栈高：弹栈不可越过这个下界
    std::uint32_t arity{};  ///< end 处的结果个数（blocktype 只编码 0/1；函数最多 kMaxFuncResults）
    std::array<ValType, kMaxFuncResults> results{};
    /// loop 的标签类型是"参数"（br 跳回循环开头），不是结果；
    /// 当前 blocktype 编码不含参数 ⇒ 恒为 0。将来支持 typeidx blocktype 时在这里填。
    std::uint32_t param_arity{};
    bool unreachable{};  ///< 本帧已进入不可达区：取操作数时缺的按未知类型处理
    bool is_try{};       ///< try_table 不产生标签（§23.4，跳转深度必须跳过它）
    bool has_else{};     ///< if 帧是否见过 else（end 时判"无 else 却声明结果"）
};

/// 标签元数：br d 需要多少个操作数。loop 是参数元数，其余是结果元数。
[[nodiscard]] constexpr auto label_arity(const ControlFrame& f) noexcept -> std::uint32_t {
    return f.kind == CtrlInfo::Kind::loop ? f.param_arity : f.arity;
}

[[nodiscard]] auto describe_op(Op op) -> std::string { return std::string{op_name(op)}; }

/// 常量表达式校验（§3.3.7）：必须**恰好**产生 1 个 `want` 类型的值，允许的指令只有
/// t.const、global.get（不可变、下标 < global_limit）、extended-const 的
/// i32/i64 add/sub/mul。返回空串 = 合法，否则是原因（调用方加前缀）。
///
/// 为什么单独抽出来：全局初值、元素段偏移、数据段偏移三处的规则**完全一样**，
/// 而 wasm 规范测试对这三处各有一组 assert_invalid（global.wast:298-380、
/// elem.wast:748-807、data.wast:412-500：空表达式 / 两条 const / nop / f32.neg…）。
[[nodiscard]] auto check_const_expr(const WasmModule& module, const std::vector<Instr>& expr,
                                    ValType want, std::uint32_t global_limit) -> std::string {
    std::vector<ValType> st{};
    const auto pop2 = [&](ValType t) -> bool {
        if (st.size() < 2 || st.back() != t || st[st.size() - 2] != t) return false;
        st.pop_back();
        return true;
    };
    for (const auto& ins : expr) {
        switch (ins.op) {
            case Op::i32_const: st.push_back(ValType::i32); break;
            case Op::i64_const: st.push_back(ValType::i64); break;
            case Op::f32_const: st.push_back(ValType::f32); break;
            case Op::f64_const: st.push_back(ValType::f64); break;
            case Op::global_get:
                if (ins.a >= global_limit) {
                    return std::format("引用了未知全局 #{}（unknown global）", ins.a);
                }
                if (module.globals[ins.a].mut) {
                    return std::format("引用了可变全局 #{}（constant expression required）",
                                       ins.a);
                }
                st.push_back(module.globals[ins.a].type);
                break;
            case Op::i32_add:
            case Op::i32_sub:
            case Op::i32_mul:
                if (!pop2(ValType::i32)) {
                    return std::format("{} 的操作数类型不符（type mismatch）",
                                       describe_op(ins.op));
                }
                break;
            case Op::i64_add:
            case Op::i64_sub:
            case Op::i64_mul:
                if (!pop2(ValType::i64)) {
                    return std::format("{} 的操作数类型不符（type mismatch）",
                                       describe_op(ins.op));
                }
                break;
            default:
                return std::format("出现指令 {}（constant expression required）",
                                   describe_op(ins.op));
        }
    }
    if (st.size() != 1) {
        return std::format("产生 {} 个值，需要恰好 1 个（type mismatch）", st.size());
    }
    if (st[0] != want) {
        return std::format("值类型 {} 与要求的 {} 不符（type mismatch）",
                           valtype_name(st[0]), valtype_name(want));
    }
    return {};
}

}  // namespace

auto validate(const WasmModule& module) -> Status {
    auto bad = [](std::string msg) -> Status {
        return failure(ErrCode::wasm_validate_failed, SourcePos{}, std::move(msg));
    };

    // —— 模块级 ——
    // 类型段里 typed-refs 的堆类型引用（`(ref null ht)` / `(ref ht)`）：具体索引必须
    // 落在类型索引空间内，否则就是 "unknown type"（binary.wast:1237：
    // `(func (param (ref null 0x8000_0000)))`）。抽象堆类型（s33 ≤ -1）本身合法，
    // 只是本实现不表示引用类型（解码期已按 i32 占位）。
    for (auto ht : module.typed_ref_heap_types) {
        if (ht == WasmModule::kAbstractHeapType) continue;
        if (ht >= module.types.size()) {
            return bad(std::format("类型段引用了未知类型 #{}（unknown type）", ht));
        }
    }
    for (std::uint32_t i = 0; i < module.funcs.size(); ++i) {
        const auto& f = module.funcs[i];
        if (f.type_index >= module.types.size()) return bad("函数类型索引越界");
        if (f.type.results.size() > kMaxFuncResults) {
            return bad(std::format("函数结果个数 {} 超过上限 {}（多值返回）",
                                   f.type.results.size(), kMaxFuncResults));
        }
        if (f.local_types_flat.size() != f.type.params.size() + f.locals.size()) {
            return bad("局部索引空间与声明不一致");
        }
        // 32 位线性内存的 memarg offset 必须 < 2^32（alignment/offset 都是提示以外的
        // **硬约束**；offset 超界是 invalid，不是 malformed：test/core/align.wast:1004）。
        if (f.memarg_offset_overflow) {
            return bad("memarg offset 超出 32 位线性内存范围（offset out of range）");
        }
    }
    // —— 导出（§3.4.5）：名字必须互不相同，索引必须落在各自的索引空间内 ——
    // exports.wast 的 29 条 assert_invalid 全部靠这里拒绝：
    //   · "duplicate export name"：同一名字导出两次（哪怕指向同一索引 / 不同种类）；
    //   · "unknown function/table/memory/global"：导出索引越界（含空模块里的 0 号）。
    {
        std::unordered_set<std::string_view> names;
        names.reserve(module.exports.size());
        const auto func_count =
            static_cast<std::uint32_t>(module.imports.size() + module.funcs.size());
        for (const auto& e : module.exports) {
            if (!names.insert(e.name).second) {
                return bad(std::format("导出名 '{}' 重复（duplicate export name）", e.name));
            }
            switch (e.kind) {
                case ExternKind::func:
                    if (e.index >= func_count) {
                        return bad(std::format("导出 '{}' 的函数索引 #{} 越界（unknown function）",
                                               e.name, e.index));
                    }
                    break;
                case ExternKind::table:
                    if (e.index >= module.tables.size()) {
                        return bad(std::format("导出 '{}' 的表索引 #{} 越界（unknown table）",
                                               e.name, e.index));
                    }
                    break;
                case ExternKind::memory:
                    // v0.2 最多 1 个内存；没有内存时任何索引都越界。
                    if (!module.has_memory || e.index != 0) {
                        return bad(std::format("导出 '{}' 的内存索引 #{} 越界（unknown memory）",
                                               e.name, e.index));
                    }
                    break;
                case ExternKind::global:
                    if (e.index >= module.globals.size()) {
                        return bad(
                            std::format("导出 '{}' 的全局索引 #{} 越界（unknown global）", e.name,
                                        e.index));
                    }
                    break;
            }
        }
    }

    // —— 内存（§3.2.1 limits / §3.3.5）：页数上限 65536（= 4 GiB），且 min ≤ max ——
    // 解码期只读数字，合法性在这里判：`(memory 1 0)`、`(memory 65537)` 这类
    // assert_invalid（test/core/memory.wast:48-72）必须 decode 成功、validate 拒绝。
    if (module.has_memory) {
        constexpr std::uint32_t kMaxPages = 65536;
        if (module.memory_min_pages > kMaxPages) {
            return bad(std::format("memory 的初始页数 {} 超过上限 {} 页（4 GiB）",
                                   module.memory_min_pages, kMaxPages));
        }
        if (module.memory_has_max) {
            if (module.memory_max_pages > kMaxPages) {
                return bad(std::format("memory 的最大页数 {} 超过上限 {} 页（4 GiB）",
                                       module.memory_max_pages, kMaxPages));
            }
            if (module.memory_min_pages > module.memory_max_pages) {
                return bad(std::format("memory 的 min {} 大于 max {}",
                                       module.memory_min_pages, module.memory_max_pages));
            }
        }
    }
    // —— 表（§3.2.1 limits）：min ≤ max（table.wast:26-33）——
    for (std::uint32_t ti = 0; ti < module.tables.size(); ++ti) {
        const auto& t = module.tables[ti];
        if (t.min > t.max) {
            return bad(std::format(
                "表 #{} 的下限 {} 大于上限 {}（size minimum must not be greater than maximum）", ti,
                t.min, t.max));
        }
    }

    // —— 元素段 / 数据段（§3.4.9 / §3.4.10）——
    // 目标索引空间必须存在（`(elem (i32.const 0))` 没有表 ⇒ "unknown table"），
    // 偏移必须是 i32 型常量表达式（§3.3.7）。passive/declarative 段不写表也就要表。
    for (std::uint32_t ei = 0; ei < module.elems.size(); ++ei) {
        const auto& e = module.elems[ei];
        // 元素段里的函数索引必须存在（call_indirect.wast:1037 的
        // `(module (table funcref (elem 0 0)))` "unknown function"）。
        // passive/declarative 段也要查：它们只是"不写表"，元素本身仍要合法。
        const auto func_count =
            static_cast<std::uint32_t>(module.imports.size() + module.funcs.size());
        for (const auto fi : e.funcs) {
            if (fi >= func_count) {
                return bad(std::format("元素段 #{} 引用了不存在的函数 #{}（unknown function）", ei,
                                       fi));
            }
        }
        if (e.passive || e.declarative) continue;
        if (e.table_index >= module.tables.size()) {
            return bad(std::format("元素段 #{} 指向不存在的表 #{}（unknown table）", ei,
                                   e.table_index));
        }
        if (auto why = check_const_expr(module, e.offset_expr, ValType::i32,
                                        static_cast<std::uint32_t>(module.globals.size()));
            !why.empty()) {
            return bad(std::format("元素段 #{} 的偏移：{}", ei, why));
        }
    }
    for (std::uint32_t di = 0; di < module.data.size(); ++di) {
        const auto& d = module.data[di];
        if (d.passive) continue;
        // 解码期不拦（data.wast:327-409 的 "unknown memory" 要求 decode 成功）。
        if (!module.has_memory || d.memory_index != 0) {
            return bad(std::format("数据段 #{} 指向不存在的内存 #{}（unknown memory）", di,
                                   d.memory_index));
        }
        if (auto why = check_const_expr(module, d.offset_expr, ValType::i32,
                                        static_cast<std::uint32_t>(module.globals.size()));
            !why.empty()) {
            return bad(std::format("数据段 #{} 的偏移：{}", di, why));
        }
    }

    // —— 全局初值（§3.3.7 常量表达式）——
    // 允许的指令：t.const、global.get（指向**不可变的、定义在前**的全局，或导入全局）、
    // ref.null/ref.func（本仓库还不支持这两个 opcode），以及 extended-const 的
    // i32/i64 的 add/sub/mul。表达式必须恰好产生 1 个值与声明类型一致。
    for (std::uint32_t gi = 0; gi < module.globals.size(); ++gi) {
        const auto& g = module.globals[gi];
        // global.get 只能引用**定义在本条之前**的不可变全局（§3.3.7：gi 是上界）。
        if (auto why = check_const_expr(module, g.init_expr, g.type, gi); !why.empty()) {
            return bad(std::format("全局 #{} 的初值：{}", gi, why));
        }
    }

    // —— 函数级：类型栈 ——
    for (std::uint32_t fi = 0; fi < module.funcs.size(); ++fi) {
        const auto& f = module.funcs[fi];
        std::vector<ValType> stack;  // 操作数栈；kBot 表示未知类型
        std::vector<ControlFrame> ctrl;
        // 函数体本身是一层隐式 block：它的标签类型 = 返回类型（br 到函数末尾）。
        {
            ControlFrame fn_frame{};
            fn_frame.kind = CtrlInfo::Kind::block;
            fn_frame.height = 0;
            fn_frame.arity = static_cast<std::uint32_t>(f.type.results.size());
            for (std::size_t k = 0; k < f.type.results.size(); ++k) {
                fn_frame.results[k] = f.type.results[k];
            }
            ctrl.push_back(fn_frame);
        }

        // 规范 §3.3 附录的校验算法：栈上缺的操作数只有在本帧"不可达"且栈已回到
        // 帧底时才按未知类型（kBot）补齐；否则就是下溢（读到了外层已消耗的值）。
        auto pop_any = [&]() -> std::optional<ValType> {
            if (ctrl.empty()) return std::nullopt;
            const auto& fr = ctrl.back();
            if (stack.size() == fr.height) {
                if (fr.unreachable) return kBot;
                return std::nullopt;
            }
            const auto t = stack.back();
            stack.pop_back();
            return t;
        };
        auto pop_expect = [&](ValType want) -> bool {
            const auto actual = pop_any();
            return actual.has_value() && matches(*actual, want);
        };
        /// 按"栈顶优先"弹出 types[0..n)（types 自底向上声明）。
        auto pop_types = [&](const ValType* types, std::uint32_t n) -> bool {
            for (std::uint32_t k = n; k > 0; --k) {
                if (!pop_expect(types[k - 1])) return false;
            }
            return true;
        };
        auto push_types = [&](const ValType* types, std::uint32_t n) {
            for (std::uint32_t k = 0; k < n; ++k) stack.push_back(types[k]);
        };
        /// 标签类型：loop 是参数（当前恒 0 个），其余是结果。
        auto label_types = [&](const ControlFrame& fr)
            -> std::pair<const ValType*, std::uint32_t> {
            if (fr.kind == CtrlInfo::Kind::loop) return {nullptr, 0};
            return {fr.results.data(), fr.arity};
        };
        /// 进入不可达区：抛弃本帧内已知的操作数类型，之后缺的按未知类型处理。
        /// 只截断到**当前帧**的帧底（不是跳转目标的高度）——本帧 end 仍要求精确栈高。
        auto mark_unreachable = [&] {
            if (ctrl.empty()) return;
            stack.resize(ctrl.back().height);
            ctrl.back().unreachable = true;
        };
        auto fail_at = [&](std::uint32_t pc, std::string msg) -> Status {
            return bad(std::format("函数 #{} pc={} 指令 {}: {}", fi, pc,
                                   describe_op(f.code[pc].op), msg));
        };
        /// 弹出一层控件帧：栈上必须正好是本帧的结果，且高度回到进入时的下界。
        auto pop_ctrl = [&](ControlFrame& out) -> bool {
            if (ctrl.empty()) return false;
            auto fr = ctrl.back();
            if (!pop_types(fr.results.data(), fr.arity)) return false;
            if (stack.size() != fr.height) return false;
            ctrl.pop_back();
            out = fr;
            return true;
        };
        /// 按标签深度取目标帧（跳过 try_table；深度 0 = 最内层）。
        /// 深度落在函数帧上时返回函数帧（解码器目前不接受该深度，保留给未来）。
        auto resolve_label = [&](std::uint32_t depth) -> const ControlFrame* {
            for (auto it = ctrl.rbegin(); it != ctrl.rend(); ++it) {
                if (it->is_try) continue;
                if (depth == 0) return &*it;
                --depth;
            }
            return nullptr;
        };

        /// 尾调用（return_call / return_call_indirect）的结果类型必须与**当前函数**的
        /// 返回类型逐位一致（§3.3.2.7：`[t1*] -> [t2*]` 里 t2* 就是当前函数的返回类型，
        /// 因为被调帧直接取代当前帧，结果会原样落回调用者）。不做子类型放宽。
        auto same_results = [&](const std::vector<ValType>& rs) {
            if (rs.size() != f.type.results.size()) return false;
            for (std::size_t k = 0; k < rs.size(); ++k) {
                if (rs[k] != f.type.results[k]) return false;
            }
            return true;
        };

        for (std::uint32_t pc = 0; pc < f.code.size(); ++pc) {
            const auto& ins = f.code[pc];
            const auto op = ins.op;
            switch (op) {
                case Op::unreachable:
                    mark_unreachable();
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
                    ControlFrame fr{};
                    fr.kind = ci.kind;
                    fr.height = stack.size();
                    fr.arity = ci.arity;
                    if (ci.arity != 0) fr.results[0] = ci.result;
                    ctrl.push_back(fr);
                    break;
                }
                case Op::else_: {
                    if (ctrl.size() <= 1 || ctrl.back().kind != CtrlInfo::Kind::if_) {
                        return fail_at(pc, "else 没有匹配的 if");
                    }
                    ControlFrame then_frame{};
                    if (!pop_ctrl(then_frame)) {
                        return fail_at(pc, "then 分支的结果与 blocktype 不符");
                    }
                    // else 分支从同一个帧底重新开始（then 的不可达状态不泄漏过来）。
                    ControlFrame fr{};
                    fr.kind = CtrlInfo::Kind::else_;
                    fr.height = stack.size();
                    fr.arity = then_frame.arity;
                    fr.results = then_frame.results;
                    fr.param_arity = then_frame.param_arity;
                    fr.has_else = true;
                    ctrl.push_back(fr);
                    break;
                }
                case Op::end: {
                    if (ctrl.empty()) return fail_at(pc, "多余的 end");
                    const bool at_function_end = ctrl.size() == 1;
                    const auto want_frame = ctrl.back();
                    ControlFrame frame{};
                    if (!pop_ctrl(frame)) {
                        return fail_at(pc, at_function_end
                            ? std::format("函数末尾栈高度/类型与返回类型不符（栈高 {}，期望 {}）",
                                          stack.size(), want_frame.arity)
                            : std::format("end 处栈高 {} 与 blocktype {}+{} 不符",
                                          stack.size(), want_frame.height, want_frame.arity));
                    }
                    if (frame.kind == CtrlInfo::Kind::if_ && !frame.has_else &&
                        frame.arity != 0) {
                        return fail_at(pc, "if 没有 else，但 blocktype 声明了结果");
                    }
                    if (frame.is_try && frame.unreachable) {
                        // 兼容（见 docs：lower 的 static/异常落地块依赖这一点）：
                        // try_table 的 body 以 br/throw 结束（不可达）时，end 之后只能从
                        // catch 落点进入，视为仍不可达；本帧结果不落栈。
                        if (!ctrl.empty()) {
                            stack.resize(ctrl.back().height);
                            ctrl.back().unreachable = true;
                        }
                        break;
                    }
                    // 正常结束：把自己声明的结果推到外层栈上（多态栈上的 kBot 到此清掉）。
                    push_types(frame.results.data(), frame.arity);
                    break;
                }
                case Op::br:
                case Op::br_if: {
                    if (op == Op::br_if) {
                        if (!pop_expect(ValType::i32)) return fail_at(pc, "br_if 条件不是 i32");
                    }
                    const ControlFrame* target = resolve_label(ins.b);
                    if (target == nullptr) return fail_at(pc, "跳转深度越界");
                    const auto [types, n] = label_types(*target);
                    if (op == Op::br) {
                        // 跳转：栈顶必须有目标 label 的那 n 个值（类型匹配），
                        // 然后当前帧进入不可达区（多余的值随帧一起丢弃，不泄漏到外层）。
                        if (!pop_types(types, n)) {
                            return fail_at(pc, std::format("跳转目标需要 {} 个值，栈上缺失或类型不符",
                                                           n));
                        }
                        mark_unreachable();
                    } else {
                        // br_if 是条件跳转：值原样留在栈上，但**按目标标签声明的类型**
                        // 重新压入（§3.3.2.9 的 [t* i32] → [t*]：弹出的 t* 立刻以 t* 回栈）。
                        // 不能把弹出来的 kBot 原样压回：不可达区里 kBot 会在这条指令之后
                        // "变成"未知类型，掩盖真实的类型错误。spec 的
                        // unreached-invalid.wast:686（unreachable; br_if 0; i64.extend_i32_u）
                        // 正是靠"br_if 之后栈上是声明的 i64"才判成 type mismatch。
                        // 目标可能是函数帧（arity 最多 kMaxFuncResults），缓冲必须同宽。
                        for (std::uint32_t k = n; k > 0; --k) {
                            const auto actual = pop_any();
                            if (!actual.has_value() || !matches(*actual, types[k - 1])) {
                                return fail_at(pc, std::format(
                                    "br_if 目标需要 {} 个值，栈上缺失或类型不符", n));
                            }
                        }
                        for (std::uint32_t k = 0; k < n; ++k) stack.push_back(types[k]);
                    }
                    break;
                }
                case Op::br_table: {
                    // 规范 §3.3.2.9：索引是 i32；default 标签决定元数，其余标签的元数必须
                    // 与之一致；类型只要求"与当前栈兼容"（多态栈下可以不同）。
                    if (!pop_expect(ValType::i32)) return fail_at(pc, "br_table 索引不是 i32");
                    if (ins.a >= f.br_tables.size()) {
                        return fail_at(pc, "br_table 标签表下标越界");
                    }
                    const auto& labels = f.br_tables[ins.a];
                    if (labels.empty()) return fail_at(pc, "br_table 标签表为空");
                    const auto* def = resolve_label(labels.back());
                    if (def == nullptr) return fail_at(pc, "br_table 标签深度越界");
                    const auto def_arity = label_arity(*def);
                    for (const auto lab : labels) {
                        const auto* target = resolve_label(lab);
                        if (target == nullptr) return fail_at(pc, "br_table 标签深度越界");
                        if (label_arity(*target) != def_arity) {
                            return fail_at(pc, "br_table 各标签的元数不一致");
                        }
                        const auto [types, n] = label_types(*target);
                        // 同 br_if：br_table 也可以跳到函数帧，缓冲按结果上限定宽。
                        ValType popped[kMaxFuncResults]{};
                        for (std::uint32_t k = n; k > 0; --k) {
                            const auto actual = pop_any();
                            if (!actual.has_value() || !matches(*actual, types[k - 1])) {
                                return fail_at(pc, "br_table 目标的值类型不符");
                            }
                            popped[k - 1] = *actual;
                        }
                        for (std::uint32_t k = 0; k < n; ++k) stack.push_back(popped[k]);
                    }
                    const auto [def_types, def_n] = label_types(*def);
                    if (!pop_types(def_types, def_n)) {
                        return fail_at(pc, "br_table 的目标缺少结果值或类型不符");
                    }
                    mark_unreachable();
                    break;
                }
                case Op::return_: {
                    // return 的标签是函数帧：需要 n 个返回值，且不能读到当前帧帧底以下。
                    if (!pop_types(f.type.results.data(),
                                   static_cast<std::uint32_t>(f.type.results.size()))) {
                        return fail_at(pc, "返回值缺失或类型不符");
                    }
                    mark_unreachable();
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
                case Op::return_call: {
                    // 尾调用：实参与 `call` 同规则（目标必须存在），但**结果类型必须与
                    // 当前函数的返回类型完全一致**；之后本帧进入不可达区（同 br/return）。
                    if (ins.a >= module.imports.size() + module.funcs.size()) {
                        return fail_at(pc, "return_call 的函数索引越界（unknown function）");
                    }
                    const auto& ft = module.func_type(ins.a);
                    for (auto it = ft.params.rbegin(); it != ft.params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "return_call 的实参类型不符");
                    }
                    if (!same_results(ft.results)) {
                        return fail_at(pc,
                                       "return_call 的结果类型与当前函数的返回类型不一致（type mismatch）");
                    }
                    mark_unreachable();
                    break;
                }
                case Op::return_call_indirect: {
                    // 栈序与 call_indirect 一致：先弹表槽下标（i32），再弹实参；
                    // 类型索引必须存在，表必须存在且元素类型是 funcref。
                    if (ins.a >= module.types.size()) {
                        return fail_at(pc, "return_call_indirect 的类型索引越界（unknown type）");
                    }
                    if (ins.b >= module.tables.size()) {
                        return fail_at(pc, "return_call_indirect 的表索引越界（unknown table）");
                    }
                    if (module.tables[ins.b].elem_type != ValType::funcref) {
                        return fail_at(pc, "return_call_indirect 的表元素类型不是 funcref（type mismatch）");
                    }
                    if (!pop_expect(wasm::ValType::i32)) {
                        return fail_at(pc, "return_call_indirect 缺少表下标");
                    }
                    const auto& ft = module.types[ins.a];
                    for (auto it = ft.params.rbegin(); it != ft.params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "return_call_indirect 的实参类型不符");
                    }
                    if (!same_results(ft.results)) {
                        return fail_at(pc,
                                       "return_call_indirect 的结果类型与当前函数的返回类型不一致"
                                       "（type mismatch）");
                    }
                    mark_unreachable();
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
                    ControlFrame fr{};
                    fr.kind = CtrlInfo::Kind::block;
                    fr.height = stack.size();
                    fr.arity = ins.b;
                    if (ins.b != 0) fr.results[0] = ValType::exnref;
                    fr.is_try = true;
                    ctrl.push_back(fr);
                    break;
                }
                case Op::throw_: {
                    if (ins.a >= module.tags.size()) return fail_at(pc, "throw 的 tag 越界");
                    const auto& params = module.tags[ins.a].type.params;
                    for (auto it = params.rbegin(); it != params.rend(); ++it) {
                        if (!pop_expect(*it)) return fail_at(pc, "throw 的实参类型不符");
                    }
                    mark_unreachable();
                    break;
                }
                case Op::throw_ref:
                    if (!pop_expect(ValType::exnref)) return fail_at(pc, "throw_ref 需要 exnref");
                    mark_unreachable();
                    break;
                case Op::drop:
                    if (!pop_any().has_value()) return fail_at(pc, "drop 时栈为空");
                    break;
                case Op::select: {
                    // 规范 §3.3.2.6：两侧类型必须一致；但多态栈上的未知类型（kBot）
                    // 与任何类型兼容，两边都未知时结果仍是未知——不能默认成 i32。
                    if (!pop_expect(ValType::i32)) return fail_at(pc, "select 条件不是 i32");
                    const auto t2 = pop_any();
                    if (!t2.has_value()) return fail_at(pc, "select 缺操作数");
                    const auto t1 = pop_any();
                    if (!t1.has_value()) return fail_at(pc, "select 缺操作数");
                    if (*t1 != *t2 && *t1 != kBot && *t2 != kBot) {
                        return fail_at(pc, "select 两侧类型不同");
                    }
                    stack.push_back(*t1 == kBot ? *t2 : *t1);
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
                case Op::memory_init: {
                    // bulk memory §3.3.1.9：`memory.init x y`，栈上是 [d, s, n]（n 在栈顶）。
                    // v0.2 只有 0 号内存；数据段索引必须存在（含 active 段——规范只要求
                    // "C.datas[x] 存在"，不要求它是 passive 段）。
                    if (!module.has_memory) return fail_at(pc, "memory.init 但没有 memory 段");
                    if (ins.b != 0) {
                        return fail_at(pc, std::format("memory.init 的 memidx 必须为 0，实际 {}",
                                                       ins.b));
                    }
                    if (ins.a >= module.data.size()) {
                        return fail_at(pc, std::format(
                            "memory.init 引用了未知数据段 #{}（unknown data segment）", ins.a));
                    }
                    for (int k = 0; k < 3; ++k) {
                        if (!pop_expect(ValType::i32)) {
                            return fail_at(pc, "memory.init 的操作数不是 i32");
                        }
                    }
                    break;
                }
                case Op::data_drop:
                    if (ins.a >= module.data.size()) {
                        return fail_at(pc, std::format(
                            "data.drop 引用了未知数据段 #{}（unknown data segment）", ins.a));
                    }
                    break;
                case Op::i64_const: stack.push_back(ValType::i64); break;
                case Op::f32_const: stack.push_back(ValType::f32); break;
                case Op::f64_const: stack.push_back(ValType::f64); break;
                default: {
                    // threads 提案 §6.4：原子访存（0xFE 0x10..0x4E）有两条额外规则：
                    //   ① 内存 C.mems[0] 必须存在（否则 "unknown memory"）；
                    //   ② align 必须**恰好等于**自然对齐——普通 load/store 的 align 只是
                    //      上界受约束的提示，原子访问则不允许非对齐提示。
                    const auto atomic_sig = atomic_signature(op);
                    if (atomic_sig.has_value()) {
                        if (!module.has_memory) {
                            return fail_at(pc,
                                           std::format("{} 但没有 memory 段（unknown memory）",
                                                       op_name(op)));
                        }
                        const auto want = atomic_natural_align(op);
                        if (ins.b != want) {
                            return fail_at(
                                pc,
                                std::format("{} 的 align=2^{} 不等于自然对齐 2^{}"
                                            "（atomic 访问不允许非对齐提示，"
                                            "alignment must be equal to natural）",
                                            op_name(op), ins.b, want));
                        }
                    } else if (const auto nat = natural_align(op); nat.has_value()) {
                        // align 只是提示，未对齐的**地址**合法；但提示本身不能大于自然对齐。
                        if (ins.b > *nat) {
                            return fail_at(
                                pc, std::format("{} 的 align=2^{} 超过自然对齐 2^{}"
                                                "（alignment must not be larger than natural）",
                                                op_name(op), ins.b, *nat));
                        }
                    }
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
                    if (op == Op::memory_atomic_notify || op == Op::memory_atomic_wait32 ||
                        op == Op::memory_atomic_wait64) {
                        // 等待/唤醒也是"原子内存指令"：内存必须存在，align 同样必须精确。
                        // notify / wait32 的自然对齐是 4 字节（align=2），wait64 是 8（align=3）。
                        if (!module.has_memory) {
                            return fail_at(pc, std::format("{} 但没有 memory 段（unknown memory）",
                                                           op_name(op)));
                        }
                        const auto want = (op == Op::memory_atomic_wait64) ? 3u : 2u;
                        if (ins.b != want) {
                            return fail_at(
                                pc,
                                std::format("{} 的 align=2^{} 不等于自然对齐 2^{}"
                                            "（atomic 访问不允许非对齐提示）",
                                            op_name(op), ins.b, want));
                        }
                    }
                    if (op == Op::memory_atomic_fence) {
                        // 0 入 0 出，且不能被"in_count==0 && out_count==0 ⇒ 不支持"误判。
                        // 规范特别注明：atomic.fence 可以在**没有 memory**的模块里合法出现。
                        break;
                    }
                    const auto sig = atomic_sig.has_value() ? *atomic_sig : signature(op);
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
        if (!ctrl.empty()) return bad(std::format("函数 #{} 的函数体缺少 end", fi));
    }
    return std::nullopt;
}

}  // namespace cupel::wasm
