// cupel.wasm:inlining —— 受控函数内联（TODO §26「优化器其余 pass：内联」）。
// 分区名用 `inlining` 而不是 `inline`：`inline` 是 C++ 关键字，不能作模块/分区名。
//
// 位置：**lower 之后、driver 自校验之前**的 wasm 指令级重写。它不碰 AST/sema，
// 只在解码后的函数体上做一次替换：把 `call f` 换成
//
//     ;; 实参已在栈上（arg0..arg(P-1)，arg(P-1) 在栈顶）
//     local.set tmp[P-1]  ...  local.set tmp[0]     ;; 实参落到新临时局部
//     (i32|i64|f32|f64).const 0 ; local.set tmp[P+j] ;; f 的局部清零（帧语义）
//     block <f 的结果类型或空>
//       <f 的 body（去掉收尾 end）>                 ;; 局部下标重编号
//     end
//
// 为什么必须套一层 block（本文件最容易出错的点，推演如下）：
//   * 被内联体的 `br k` 深度是**相对标签栈**的。callee 的标签栈是
//     [函数标签, 内部 block/if ...]；函数标签恰好在最内层结构之外。
//   * 把 body 原样搬进 caller 时，callee 的“函数标签”这个槽位必须由**一个**
//     同名槽位顶上——我们在 body 外面包一个 block，它就在原来函数标签的位置上。
//     于是内部 block/if 的层数不变、函数标签的位置不变 ⇒ **所有 `br k` 的深度
//     一个都不用改**（k 指向内部结构仍指内部结构；k 指向函数标签就指向新 block）。
//   * 如果**不**包这一层，指向函数标签的 `br k` 会穿透到 caller 的外层标签上，
//     跳到 caller 的 block/if 出口 —— 静默改变控制流（最危险的错误）。
//   * 新 block 的结果元数与 callee 的返回元数相同（≤1），所以带值的 `br`
//     （跳到函数标签 = 从 callee 返回）在类型上仍然成立。
//   * callee 顶层的 `return` 等价于“跳到函数标签”，因此改写为 `br <当时深度>`
//     即可（深度 = 该点内部结构层数；block 就在这些结构之外，正好是 k）。
//     不这么改的话，`return` 会真的从 caller 返回 —— 语义错误。
//
// 保守边界（拿不准就放弃，宁可不内联）：
//   * 只内联**本地**函数（导入没有 body）；导出函数保留原符号，不内联；
//   * 只内联叶子（无 call/call_indirect）、无 loop（避免把循环复制成多份）、
//     无 br_table / try_table（跳转目标重编码风险高）、body 指令数 ≤ 阈值；
//   * 结果个数 ≤ 1；参数/局部只允许 i32/i64/f32/f64；
//   * 不碰帧指针全局（global 0）：带帧内对象槽的函数由 lowering 的序言/尾声
//     维护 shadow stack，原样搬进 caller 虽然多半也能跑，但收益低、风险高；
//   * callee 的局部若是 GC 根（cupel.gcmap 的 func-locals 表登记过），不内联：
//     新局部会继承句柄值，而 caller 的根位图里没有这些槽位，GC 会漏根。
//     反过来，被内联体的局部都不是句柄 ⇒ caller 追加的局部不需要改 gcmap。
//
// 安全网（本 pass 绝不允许把编译搞坏）：
//   1. 替换后的整个模块重新 decode + validate；任何一步失败就**原样退回**
//      未优化的字节，只记一条放弃原因（skip_validate）；
//   2. caller 里只要有一条指令不能可靠重编码，就整函数放弃（不做半截修改）；
//   3. 只重写 code 段（按 body_size 切分），其它 section 逐字节原样保留，
//      未修改的函数 body 也逐字节保留 —— 产物差异可以逐字节解释。
export module cupel.wasm:inlining;

import std;
import cupel.core;
import :types;
import :binary;
import :validate;

export namespace cupel::wasm {

struct InlineOptions {
    /// 总开关（CLI：`--opt` 打开、`--no-inline` 关闭）。
    bool enabled{false};
    /// 被内联体允许的最大指令数（不含收尾 `end`；CLI `--inline-max=N`）。
    std::uint32_t max_instrs{12};
};

/// 放弃原因：每条 `call` 只记第一个命中的原因。
enum class InlineSkip : std::uint8_t {
    none = 0,
    import_callee,     ///< 调用目标是导入函数：没有函数体可内联
    export_callee,     ///< 被调用函数是导出函数：必须保留原符号（且外部可能直接调用）
    recursive,         ///< 调用点就在它自己体内：不允许自内联
    not_leaf,          ///< body 里有 call / call_indirect
    loop,              ///< body 里有 loop（复制循环得不偿失）
    multi_result,      ///< 结果个数 > 1（多返回值内联不在本 pass 范围）
    too_large,         ///< body 指令数超过阈值
    br_table,          ///< body 里有 br_table（跳转目标重编码风险高）
    try_table,         ///< body 里有 try_table（异常落点 + 标签重编码风险高）
    frame_pointer,     ///< body 读写 global 0（帧指针）：shadow stack 序言/尾声不搬
    gc_root,           ///< body 的局部登记为 GC 根：内联后 caller 根位图不覆盖
    bad_local_type,    ///< 参数/局部里有非标量类型（exnref 等）
    encode,            ///< 该函数体里有本 pass 不能可靠重编码的指令/结构
    caller,            ///< caller 里有一条指令不能重编码 ⇒ 整个 caller 放弃
};

/// 统计口径：`skipped` 是逐个**调用点**的放弃数（含 skip_import_callee 等），
/// `funcs_changed` 是真正被改写的函数个数，`skip_validate` 是整体回退次数（0/1）。
struct InlineStats {
    std::uint32_t inlined{};
    std::uint32_t skipped{};
    std::uint32_t skip_import_callee{};
    std::uint32_t skip_export_callee{};
    std::uint32_t skip_recursive{};
    std::uint32_t skip_not_leaf{};
    std::uint32_t skip_loop{};
    std::uint32_t skip_multi_result{};
    std::uint32_t skip_too_large{};
    std::uint32_t skip_br_table{};
    std::uint32_t skip_try_table{};
    std::uint32_t skip_frame_pointer{};
    std::uint32_t skip_gc_root{};
    std::uint32_t skip_bad_local_type{};
    std::uint32_t skip_encode{};
    std::uint32_t skip_caller{};
    std::uint32_t skip_validate{};
    std::uint32_t funcs_changed{};
};

struct InlineResult {
    /// 产物：没有内联（或被安全网退回）时与输入逐字节相同。
    std::vector<std::byte> wasm{};
    InlineStats stats{};
    /// 是否真的换成了内联后的字节。
    bool applied{false};
};

/// 受控内联：解码 → 逐调用点替换 → 只重写 code 段 → decode+validate 自检。
/// `wasm` 必须是合法模块（调用方是 lower）；非法输入返回原样字节。
[[nodiscard]] auto inline_functions(std::span<const std::byte> wasm, InlineOptions opt)
    -> InlineResult;

/// `--opt-stats` 的一行文本：内联/放弃次数 + 非零的放弃原因（全零原因不占篇幅）。
[[nodiscard]] auto inline_stats_text(const InlineStats& stats) -> std::string;

}  // namespace cupel::wasm

namespace cupel::wasm {

namespace {

using Bytes = std::vector<std::byte>;

// ——— LEB128 / 指令字节发射（与 CodeBuilder 同口径，但这里只重编码函数体）———

void put_byte(Bytes& out, std::uint8_t b) { out.push_back(static_cast<std::byte>(b)); }

void put_u32(Bytes& out, std::uint32_t v) {
    do {
        auto b = static_cast<std::uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) b |= 0x80u;
        put_byte(out, b);
    } while (v != 0);
}

void put_s64(Bytes& out, std::int64_t value) {
    bool more = true;
    while (more) {
        auto b = static_cast<std::uint8_t>(value & 0x7F);
        value >>= 7;
        const bool sign = (b & 0x40) != 0;
        if ((value == 0 && !sign) || (value == -1 && sign)) {
            more = false;
        } else {
            b |= 0x80u;
        }
        put_byte(out, b);
    }
}

void put_s32(Bytes& out, std::int32_t v) { put_s64(out, static_cast<std::int64_t>(v)); }

/// 原始 32 位值按 4 字节小端写（f32 常量按**位型**搬，不经 float 中转）。
void put_u32_le(Bytes& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) put_byte(out, static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}

void put_u64_le(Bytes& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) put_byte(out, static_cast<std::uint8_t>((v >> (8 * i)) & 0xFFu));
}

/// opcode 字节：内部枚举值即 opcode；0xFC/0xFE 前缀按高字节展开。
void put_op(Bytes& out, Op op) {
    const auto raw = static_cast<std::uint16_t>(op);
    if (raw >= 0xFC00 && raw <= 0xFCFF) {
        put_byte(out, 0xFC);
        put_byte(out, static_cast<std::uint8_t>(raw & 0xFFu));
    } else if (raw > 0xFF) {
        put_byte(out, 0xFE);
        put_byte(out, static_cast<std::uint8_t>(raw & 0xFFu));
    } else {
        put_byte(out, static_cast<std::uint8_t>(raw));
    }
}

[[nodiscard]] auto is_scalar(ValType t) noexcept -> bool {
    return t == ValType::i32 || t == ValType::i64 || t == ValType::f32 || t == ValType::f64;
}

[[nodiscard]] auto blocktype_byte(ValType t) noexcept -> std::uint8_t {
    return static_cast<std::uint8_t>(t);
}

/// 读一个 u32 LEB128；越界/超长返回 false。
[[nodiscard]] auto read_u32(std::span<const std::byte> s, std::size_t& pos, std::uint32_t& out)
    -> bool {
    std::uint32_t result = 0;
    std::uint32_t shift = 0;
    for (int i = 0; i < 5; ++i) {
        if (pos >= s.size()) return false;
        const auto b = static_cast<std::uint8_t>(s[pos++]);
        result |= static_cast<std::uint32_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = result;
            return true;
        }
        shift += 7;
    }
    return false;
}

// ——— 单条指令重编码 ———

struct EncodeState {
    const Func* f{};
    /// callee 用：局部下标整体加偏移（新局部基址）。
    bool remap_locals{};
    std::uint32_t local_bias{};
    /// callee 用：把 `return` 改写成跳到外层 block 的 `br`。
    bool rewrite_returns{};
    /// callee 用：每条指令处的内部结构层数（= 改写 return 时的 br 深度）。
    const std::vector<std::uint32_t>* depth_at{};
};

/// 把 `st.f->code[pc]` 追加到 out。返回 false 表示本 pass 不认识这条指令/结构
/// （调用方据此整函数放弃，绝不发半截字节）。
[[nodiscard]] auto emit_one(const EncodeState& st, std::uint32_t pc, Bytes& out) -> bool {
    const auto& f = *st.f;
    const auto& ins = f.code[pc];
    const auto local_of = [&st](std::uint32_t i) {
        return st.remap_locals ? st.local_bias + i : i;
    };
    switch (ins.op) {
        case Op::unreachable: put_byte(out, 0x00); return true;
        case Op::nop: put_byte(out, 0x01); return true;
        case Op::block:
        case Op::loop:
        case Op::if_: {
            if (ins.a >= f.ctrl.size()) return false;
            put_byte(out, static_cast<std::uint8_t>(
                              ins.op == Op::block ? 0x02 : (ins.op == Op::loop ? 0x03 : 0x04)));
            put_byte(out, blocktype_byte(f.ctrl[ins.a].result));
            return true;
        }
        case Op::else_: put_byte(out, 0x05); return true;
        case Op::throw_: put_byte(out, 0x08); put_u32(out, ins.a); return true;
        case Op::throw_ref: put_byte(out, 0x0A); return true;
        case Op::end: put_byte(out, 0x0B); return true;
        // br / br_if 的深度在 `Instr.b`（解码期原样保留）：内联只加一层“顶替函数
        // 标签”的 block，深度不需要改写。详见文件头推演。
        case Op::br: put_byte(out, 0x0C); put_u32(out, ins.b); return true;
        case Op::br_if: put_byte(out, 0x0D); put_u32(out, ins.b); return true;
        case Op::br_table: {
            if (ins.a >= f.br_tables.size()) return false;
            const auto& table = f.br_tables[ins.a];
            if (table.empty()) return false;
            put_byte(out, 0x0E);
            put_u32(out, static_cast<std::uint32_t>(table.size() - 1));
            for (std::size_t i = 0; i + 1 < table.size(); ++i) put_u32(out, table[i]);
            put_u32(out, table.back());
            return true;
        }
        case Op::return_:
            if (st.rewrite_returns) {
                if (st.depth_at == nullptr || pc >= st.depth_at->size()) return false;
                put_byte(out, 0x0C);
                put_u32(out, (*st.depth_at)[pc]);
            } else {
                put_byte(out, 0x0F);
            }
            return true;
        case Op::call: put_byte(out, 0x10); put_u32(out, ins.a); return true;
        case Op::call_indirect:
            put_byte(out, 0x11);
            put_u32(out, ins.a);  // typeidx
            put_u32(out, ins.b);  // tableidx
            return true;
        case Op::drop: put_byte(out, 0x1A); return true;
        case Op::select: put_byte(out, 0x1B); return true;
        case Op::try_table: {
            if (ins.a >= f.catches.size()) return false;
            // 解码器只记了 arity（Instr.b）；本实现的 try_table 结果只可能是空
            // 或 exnref（lower 只发空；校验器对非空也按 exnref 处理）。重编码时要
            // 能还原 blocktype：非空就按 exnref 写（与校验器口径一致），更复杂的
            // 结果类型不在本实现里出现。
            if (ins.b > 1) return false;
            const auto& table = f.catches[ins.a];
            put_byte(out, 0x1F);
            put_byte(out, blocktype_byte(ins.b == 0 ? ValType::empty : ValType::exnref));
            put_u32(out, static_cast<std::uint32_t>(table.clauses.size()));
            for (const auto& c : table.clauses) {
                put_byte(out, static_cast<std::uint8_t>(c.kind));
                if (c.kind == CatchClause::Kind::catch_ || c.kind == CatchClause::Kind::catch_ref) {
                    put_u32(out, c.tag);
                }
                put_u32(out, c.label_depth);
            }
            return true;
        }
        case Op::local_get: put_byte(out, 0x20); put_u32(out, local_of(ins.a)); return true;
        case Op::local_set: put_byte(out, 0x21); put_u32(out, local_of(ins.a)); return true;
        case Op::local_tee: put_byte(out, 0x22); put_u32(out, local_of(ins.a)); return true;
        case Op::global_get: put_byte(out, 0x23); put_u32(out, ins.a); return true;
        case Op::global_set: put_byte(out, 0x24); put_u32(out, ins.a); return true;
        case Op::memory_size:
            put_byte(out, 0x3F);
            put_byte(out, 0x00);  // 保留的 memidx：规范强制 0
            return true;
        case Op::memory_grow:
            put_byte(out, 0x40);
            put_byte(out, 0x00);
            return true;
        case Op::memory_init:
            put_byte(out, 0xFC);
            put_byte(out, 0x08);
            put_u32(out, ins.a);  // dataidx
            put_u32(out, ins.b);  // memidx
            return true;
        case Op::data_drop:
            put_byte(out, 0xFC);
            put_byte(out, 0x09);
            put_u32(out, ins.a);
            return true;
        case Op::i32_const: {
            if (ins.a >= f.consts.bits.size()) return false;
            put_byte(out, 0x41);
            put_s32(out, f.consts.get_i32(ins.a));
            return true;
        }
        case Op::i64_const: {
            if (ins.a >= f.consts.bits.size()) return false;
            put_byte(out, 0x42);
            put_s64(out, f.consts.get_i64(ins.a));
            return true;
        }
        case Op::f32_const: {
            if (ins.a >= f.consts.bits.size()) return false;
            put_byte(out, 0x43);
            put_u32_le(out, f.consts.get_f32_bits(ins.a));
            return true;
        }
        case Op::f64_const: {
            if (ins.a >= f.consts.bits.size()) return false;
            put_byte(out, 0x44);
            put_u64_le(out, f.consts.get_f64_bits(ins.a));
            return true;
        }
        default: break;
    }
    // —— 访存（memarg：对齐指数 + 静态偏移；解码期 a=offset、b=align）——
    const auto raw = static_cast<std::uint16_t>(ins.op);
    const bool is_memarg =
        (raw >= 0x28 && raw <= 0x3E) ||                 // 普通 load/store
        atomic_mem_width(ins.op) != 0 ||                // 原子访存
        ins.op == Op::memory_atomic_notify ||
        ins.op == Op::memory_atomic_wait32 ||
        ins.op == Op::memory_atomic_wait64;
    if (is_memarg) {
        put_op(out, ins.op);
        put_u32(out, ins.b);  // align
        put_u32(out, ins.a);  // offset
        return true;
    }
    if (ins.op == Op::memory_atomic_fence) {
        put_byte(out, 0xFE);
        put_byte(out, 0x03);
        put_byte(out, 0x00);  // 保留字节
        return true;
    }
    // 无立即数的数值指令：0x45..0xC4（含整数/浮点运算、比较、转换）。
    if (raw >= 0x45 && raw <= 0xC4) {
        put_byte(out, static_cast<std::uint8_t>(raw));
        return true;
    }
    // 非陷阱饱和转换：0xFC 0x00..0x07。
    if (raw >= 0xFC00 && raw <= 0xFC07) {
        put_byte(out, 0xFC);
        put_byte(out, static_cast<std::uint8_t>(raw & 0xFFu));
        return true;
    }
    return false;
}

/// callee body 重编码：局部下标 +bias、`return`→`br <深度>`、丢掉收尾 `end`。
[[nodiscard]] auto encode_callee_body(const Func& callee, std::uint32_t bias, Bytes& out) -> bool {
    if (callee.code.empty() || callee.code.back().op != Op::end) return false;
    const auto last = static_cast<std::uint32_t>(callee.code.size() - 1);
    // 每条指令处的内部结构层数。try_table/loop 在候选筛选时就被拒了，所以这里的
    // 结构全是会生成标签的 block/if ⇒ 层数就是 return 改写后的 br 深度。
    std::vector<std::uint32_t> depth(callee.code.size(), 0);
    std::uint32_t open = 0;
    for (std::uint32_t pc = 0; pc < last; ++pc) {
        const auto op = callee.code[pc].op;
        if (op == Op::block || op == Op::loop || op == Op::if_) {
            depth[pc] = open;
            ++open;
        } else if (op == Op::end) {
            if (open == 0) return false;
            --open;
            depth[pc] = open;
        } else {
            depth[pc] = open;
        }
    }
    if (open != 0) return false;
    EncodeState st{};
    st.f = &callee;
    st.remap_locals = true;
    st.local_bias = bias;
    st.rewrite_returns = true;
    st.depth_at = &depth;
    for (std::uint32_t pc = 0; pc < last; ++pc) {
        if (!emit_one(st, pc, out)) return false;
    }
    return true;
}

/// caller body 重编码：`subst[pc]` 非空就发替换字节，否则原样重编码该指令。
[[nodiscard]] auto encode_caller_body(const Func& caller, const std::vector<Bytes>& subst,
                                      Bytes& out) -> bool {
    if (caller.code.empty() || caller.code.back().op != Op::end) return false;
    // offset 超过 u32 的 memarg 是"decode 成功、validate 拒绝"的模块：重编码会截断它，
    // 直接整体放弃（这种模块本来也不可能来自 lower）。
    if (caller.memarg_offset_overflow) return false;
    const auto last = static_cast<std::uint32_t>(caller.code.size() - 1);
    EncodeState st{};
    st.f = &caller;
    for (std::uint32_t pc = 0; pc < last; ++pc) {
        if (pc < subst.size() && !subst[pc].empty()) {
            out.insert(out.end(), subst[pc].begin(), subst[pc].end());
            continue;
        }
        if (!emit_one(st, pc, out)) return false;
    }
    put_byte(out, 0x0B);  // 函数收尾 end
    return true;
}

/// 局部声明（按连续同类型分组；wasm 的 locals 是 vec(run: count + valtype)）。
[[nodiscard]] auto encode_locals(const std::vector<ValType>& locals, Bytes& out) -> bool {
    struct Run {
        std::uint32_t count{};
        ValType type{ValType::i32};
    };
    std::vector<Run> runs;
    for (const auto t : locals) {
        if (!is_scalar(t)) return false;
        if (!runs.empty() && runs.back().type == t) {
            ++runs.back().count;
        } else {
            runs.push_back(Run{1, t});
        }
    }
    put_u32(out, static_cast<std::uint32_t>(runs.size()));
    for (const auto& run : runs) {
        put_u32(out, run.count);
        put_byte(out, blocktype_byte(run.type));
    }
    return true;
}

/// 局部初值：函数帧里每个局部从 0 开始。被内联体的局部变成了 caller 的局部，
/// 而 caller 的局部只在**函数入口**清零 —— 第二次执行同一处内联会看到上次的残值。
/// 因此每次内联都在调用点把局部清零（这也是 why 不能省这一步的原因）。
[[nodiscard]] auto put_zero_local(Bytes& out, ValType t) -> bool {
    switch (t) {
        case ValType::i32: put_byte(out, 0x41); put_s32(out, 0); return true;
        case ValType::i64: put_byte(out, 0x42); put_s64(out, 0); return true;
        case ValType::f32: put_byte(out, 0x43); put_u32_le(out, 0); return true;
        case ValType::f64: put_byte(out, 0x44); put_u64_le(out, 0); return true;
        default: return false;
    }
}

/// 一个调用点的完整替换字节（实参落位 + 局部清零 + block 包住 body + end）。
[[nodiscard]] auto build_inline_blob(const Func& callee, std::uint32_t base, Bytes& blob) -> bool {
    const auto params = static_cast<std::uint32_t>(callee.type.params.size());
    const auto locals = static_cast<std::uint32_t>(callee.locals.size());
    // 实参在栈上 arg0..arg(P-1)（栈顶是最后一个）：逆序 local.set 逐个落位。
    for (std::uint32_t i = params; i-- > 0;) {
        put_byte(blob, 0x21);  // local.set
        put_u32(blob, base + i);
    }
    for (std::uint32_t j = 0; j < locals; ++j) {
        if (!put_zero_local(blob, callee.locals[j])) return false;
        put_byte(blob, 0x21);
        put_u32(blob, base + params + j);
    }
    // 顶替 callee 的“函数标签”：结果元数一致，所以带值 br 仍然类型正确。
    put_byte(blob, 0x02);  // block
    put_byte(blob, blocktype_byte(callee.type.results.empty() ? ValType::empty
                                                              : callee.type.results[0]));
    if (!encode_callee_body(callee, base, blob)) return false;
    put_byte(blob, 0x0B);  // end
    return true;
}

// ——— 候选判定 ———

void bump(InlineStats& s, InlineSkip reason) {
    switch (reason) {
        case InlineSkip::import_callee: ++s.skip_import_callee; break;
        case InlineSkip::export_callee: ++s.skip_export_callee; break;
        case InlineSkip::recursive: ++s.skip_recursive; break;
        case InlineSkip::not_leaf: ++s.skip_not_leaf; break;
        case InlineSkip::loop: ++s.skip_loop; break;
        case InlineSkip::multi_result: ++s.skip_multi_result; break;
        case InlineSkip::too_large: ++s.skip_too_large; break;
        case InlineSkip::br_table: ++s.skip_br_table; break;
        case InlineSkip::try_table: ++s.skip_try_table; break;
        case InlineSkip::frame_pointer: ++s.skip_frame_pointer; break;
        case InlineSkip::gc_root: ++s.skip_gc_root; break;
        case InlineSkip::bad_local_type: ++s.skip_bad_local_type; break;
        case InlineSkip::encode: ++s.skip_encode; break;
        case InlineSkip::caller: ++s.skip_caller; break;
        case InlineSkip::none: break;
    }
}

struct CalleeInfo {
    bool ok{false};
    InlineSkip reason{InlineSkip::none};
};

/// 把一个 caller 的逐调用点统计并进总数。
void merge_stats(InlineStats& total, const InlineStats& site) {
    total.inlined += site.inlined;
    total.skipped += site.skipped;
    total.skip_import_callee += site.skip_import_callee;
    total.skip_export_callee += site.skip_export_callee;
    total.skip_recursive += site.skip_recursive;
    total.skip_not_leaf += site.skip_not_leaf;
    total.skip_loop += site.skip_loop;
    total.skip_multi_result += site.skip_multi_result;
    total.skip_too_large += site.skip_too_large;
    total.skip_br_table += site.skip_br_table;
    total.skip_try_table += site.skip_try_table;
    total.skip_frame_pointer += site.skip_frame_pointer;
    total.skip_gc_root += site.skip_gc_root;
    total.skip_bad_local_type += site.skip_bad_local_type;
    total.skip_encode += site.skip_encode;
    total.skip_caller += site.skip_caller;
}

[[nodiscard]] auto evaluate_callee(const WasmModule& mod, std::uint32_t index0,
                                   const InlineOptions& opt) -> CalleeInfo {
    const auto& f = mod.funcs[index0];
    const auto funcidx = static_cast<std::uint32_t>(mod.imports.size()) + index0;
    for (const auto& e : mod.exports) {
        if (e.kind == ExternKind::func && e.index == funcidx) {
            return CalleeInfo{false, InlineSkip::export_callee};
        }
    }
    if (f.type.results.size() > 1) return CalleeInfo{false, InlineSkip::multi_result};
    if (f.code.empty() || f.code.back().op != Op::end) {
        return CalleeInfo{false, InlineSkip::encode};
    }
    if (f.memarg_offset_overflow) return CalleeInfo{false, InlineSkip::encode};
    const auto instrs = static_cast<std::uint32_t>(f.code.size() - 1);
    if (instrs > opt.max_instrs) return CalleeInfo{false, InlineSkip::too_large};
    // GC 根：局部槽里可能有句柄。新局部会被 caller 的 gcmap 漏掉 ⇒ 不内联。
    for (const auto& fl : mod.gc_func_locals) {
        if (fl.func_index == funcidx && !fl.slots.empty()) {
            return CalleeInfo{false, InlineSkip::gc_root};
        }
    }
    for (const auto t : f.type.params) {
        if (!is_scalar(t)) return CalleeInfo{false, InlineSkip::bad_local_type};
    }
    for (const auto t : f.locals) {
        if (!is_scalar(t)) return CalleeInfo{false, InlineSkip::bad_local_type};
    }
    for (std::uint32_t pc = 0; pc < instrs; ++pc) {
        const auto& ins = f.code[pc];
        switch (ins.op) {
            case Op::call:
            case Op::call_indirect: return CalleeInfo{false, InlineSkip::not_leaf};
            case Op::loop: return CalleeInfo{false, InlineSkip::loop};
            case Op::br_table: return CalleeInfo{false, InlineSkip::br_table};
            case Op::try_table: return CalleeInfo{false, InlineSkip::try_table};
            case Op::global_get:
            case Op::global_set:
                // 0 号全局恒为帧指针（lower 的约定）：带 shadow stack 序言/尾声的
                // 函数不搬。用户全局（>=1）读写可以内联。
                if (ins.a == 0) return CalleeInfo{false, InlineSkip::frame_pointer};
                break;
            default: break;
        }
    }
    // 预编码一遍：保证所有指令都能原样重编码（不含 const 池/ctrl 越界等异常）。
    Bytes probe;
    if (!encode_callee_body(f, 0, probe)) return CalleeInfo{false, InlineSkip::encode};
    return CalleeInfo{true, InlineSkip::none};
}

// ——— 只重写 code 段 ———

/// 用 `bodies[i]`（空 = 未修改，沿用原字节）重建 code 段并拼接回整模块。
/// 其它 section 逐字节原样保留，退出码/section 顺序都不变。
[[nodiscard]] auto splice_code_section(std::span<const std::byte> orig,
                                       const std::vector<Bytes>& bodies)
    -> std::optional<Bytes> {
    if (orig.size() < 8) return std::nullopt;
    Bytes out(orig.begin(), orig.begin() + 8);
    std::size_t pos = 8;
    bool saw_code = false;
    while (pos < orig.size()) {
        const auto sec_begin = pos;
        const auto id = static_cast<std::uint8_t>(orig[pos++]);
        std::uint32_t size = 0;
        if (!read_u32(orig, pos, size)) return std::nullopt;
        const auto payload_begin = pos;
        if (payload_begin + size > orig.size()) return std::nullopt;
        const auto payload_end = payload_begin + size;
        if (id == 10) {  // code section（规范 id = 10；12 是 data count，不能混淆）
            if (saw_code) return std::nullopt;
            saw_code = true;
            std::size_t p = payload_begin;
            std::uint32_t count = 0;
            if (!read_u32(orig, p, count)) return std::nullopt;
            if (count != bodies.size()) return std::nullopt;
            Bytes payload;
            put_u32(payload, count);
            for (std::uint32_t i = 0; i < count; ++i) {
                std::uint32_t body_size = 0;
                if (!read_u32(orig, p, body_size)) return std::nullopt;
                if (p + body_size > payload_end) return std::nullopt;
                const auto body_begin = p;
                p += body_size;
                if (bodies[i].empty()) {
                    put_u32(payload, body_size);
                    payload.insert(payload.end(), orig.begin() + static_cast<std::ptrdiff_t>(body_begin),
                                   orig.begin() + static_cast<std::ptrdiff_t>(body_begin + body_size));
                } else {
                    put_u32(payload, static_cast<std::uint32_t>(bodies[i].size()));
                    payload.insert(payload.end(), bodies[i].begin(), bodies[i].end());
                }
            }
            if (p != payload_end) return std::nullopt;  // 段尾有多余字节
            put_byte(out, 10);
            put_u32(out, static_cast<std::uint32_t>(payload.size()));
            out.insert(out.end(), payload.begin(), payload.end());
        } else {
            out.insert(out.end(), orig.begin() + static_cast<std::ptrdiff_t>(sec_begin),
                       orig.begin() + static_cast<std::ptrdiff_t>(payload_end));
        }
        pos = payload_end;
    }
    if (!saw_code) return std::nullopt;
    return out;
}

}  // namespace

auto inline_functions(std::span<const std::byte> wasm, InlineOptions opt) -> InlineResult {
    InlineResult result{};
    result.wasm.assign(wasm.begin(), wasm.end());
    if (!opt.enabled) return result;

    auto decoded = decode(wasm);
    if (!decoded) return result;  // 输入不合法：保持原样，交给上层自校验报错
    const auto& mod = *decoded;
    if (mod.funcs.empty()) return result;

    // 1) 先判定哪些本地函数**有资格**当被内联体（与调用点无关）。
    std::vector<CalleeInfo> callee_info(mod.funcs.size());
    for (std::uint32_t i = 0; i < mod.funcs.size(); ++i) {
        callee_info[i] = evaluate_callee(mod, i, opt);
    }

    // 2) 逐函数扫描调用点，构造替换字节（不修改原模块）。
    std::vector<Bytes> bodies(mod.funcs.size());
    InlineStats total{};
    const auto import_count = static_cast<std::uint32_t>(mod.imports.size());
    for (std::uint32_t ci = 0; ci < mod.funcs.size(); ++ci) {
        const auto& caller = mod.funcs[ci];
        if (caller.code.empty()) continue;
        const auto base_locals =
            static_cast<std::uint32_t>(caller.type.params.size() + caller.locals.size());
        std::uint32_t next_base = base_locals;
        std::vector<ValType> new_locals = caller.locals;
        std::vector<Bytes> subst(caller.code.size());
        InlineStats site{};
        bool any = false;
        for (std::uint32_t pc = 0; pc < caller.code.size(); ++pc) {
            const auto& ins = caller.code[pc];
            if (ins.op != Op::call) continue;
            if (ins.a < import_count) {
                ++site.skipped;
                bump(site, InlineSkip::import_callee);
                continue;
            }
            const auto target = ins.a - import_count;
            if (target >= mod.funcs.size()) {
                ++site.skipped;
                bump(site, InlineSkip::encode);
                continue;
            }
            if (target == ci) {
                ++site.skipped;
                bump(site, InlineSkip::recursive);
                continue;
            }
            if (!callee_info[target].ok) {
                ++site.skipped;
                bump(site, callee_info[target].reason);
                continue;
            }
            const auto& callee = mod.funcs[target];
            Bytes blob;
            if (!build_inline_blob(callee, next_base, blob)) {
                ++site.skipped;
                bump(site, InlineSkip::encode);
                continue;
            }
            subst[pc] = std::move(blob);
            next_base +=
                static_cast<std::uint32_t>(callee.type.params.size() + callee.locals.size());
            for (const auto t : callee.type.params) new_locals.push_back(t);
            for (const auto t : callee.locals) new_locals.push_back(t);
            ++site.inlined;
            any = true;
        }
        if (!any) {
            // 没有内联点：该函数 body 原样保留（统计里仍要体现被拒的调用点）。
            merge_stats(total, site);
            continue;
        }
        // 3) 重编码 caller（任一指令不能重编码 ⇒ 整个 caller 放弃）。
        Bytes body;
        if (!encode_caller_body(caller, subst, body)) {
            ++total.skipped;
            bump(total, InlineSkip::caller);
            continue;
        }
        Bytes full;
        if (!encode_locals(new_locals, full)) {
            ++total.skipped;
            bump(total, InlineSkip::caller);
            continue;
        }
        full.insert(full.end(), body.begin(), body.end());
        bodies[ci] = std::move(full);
        ++total.funcs_changed;
        merge_stats(total, site);
    }

    result.stats = total;
    if (total.funcs_changed == 0) return result;  // 没有改动：字节完全不变

    // 4) 只重写 code 段，再走一遍 decode+validate。自检失败就原样退回。
    auto spliced = splice_code_section(wasm, bodies);
    if (!spliced) {
        ++result.stats.skipped;
        ++result.stats.skip_validate;
        return result;
    }
    auto check = decode(*spliced);
    if (!check || validate(*check).has_value()) {
        ++result.stats.skipped;
        ++result.stats.skip_validate;
        return result;
    }
    result.wasm = std::move(*spliced);
    result.applied = true;
    return result;
}

auto inline_stats_text(const InlineStats& stats) -> std::string {
    std::string out = std::format("内联 {} 处（改写 {} 个函数），放弃 {} 处", stats.inlined,
                                  stats.funcs_changed, stats.skipped);
    const std::pair<const char*, std::uint32_t> reasons[] = {
        {"导入函数", stats.skip_import_callee},
        {"导出函数", stats.skip_export_callee},
        {"递归调用", stats.skip_recursive},
        {"非叶子", stats.skip_not_leaf},
        {"含循环", stats.skip_loop},
        {"多返回值", stats.skip_multi_result},
        {"超阈值", stats.skip_too_large},
        {"br_table", stats.skip_br_table},
        {"try_table", stats.skip_try_table},
        {"帧指针", stats.skip_frame_pointer},
        {"GC 根", stats.skip_gc_root},
        {"非标量局部", stats.skip_bad_local_type},
        {"无法重编码", stats.skip_encode},
        {"caller 无法重编码", stats.skip_caller},
    };
    std::string detail{};
    for (const auto& [name, count] : reasons) {
        if (count == 0) continue;
        if (!detail.empty()) detail += "，";
        detail += std::format("{} {}", name, count);
    }
    if (!detail.empty()) out += std::format("（原因：{}）", detail);
    if (stats.skip_validate != 0) out += "；自校验失败，已退回未优化字节";
    return out;
}

}  // namespace cupel::wasm
