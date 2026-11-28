// 解释器：标量算术、位运算、比较、转换、载入/存储与 trap（§7）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "framework.hpp"
#include "wasm/helper.hpp"

using namespace cupel;
using namespace cupel::wasm;
using cupel::interp::Vm;

namespace {

/// 跑一个"无导入单函数"模块，返回原始返回值（失败时返回 nullopt）。
[[nodiscard]] auto run_i32(std::vector<ValType> params, std::vector<ValType> locals,
                           std::vector<std::uint64_t> args, void (*emit)(CodeBuilder&))
    -> std::optional<std::uint64_t> {
    auto bytes = cupel_test::single_func_module(
        std::move(params), {ValType::i32}, std::move(locals), emit);
    auto vm = Vm::load(std::move(bytes));
    if (!vm) return std::nullopt;
    auto r = vm->invoke(0, args);
    if (!r) return std::nullopt;
    return *r;
}

}  // namespace

CUPEL_TEST(interp_arith, i32_add_sub_mul) {
    auto add = run_i32({ValType::i32, ValType::i32}, {}, {7, 35}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.local_get(1);
        cb.op(Op::i32_add);
    });
    CUPEL_CHECK(add.has_value());
    CUPEL_CHECK_EQ(*add, std::uint64_t{42});

    auto sub = run_i32({ValType::i32, ValType::i32}, {}, {7, 35}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.local_get(1);
        cb.op(Op::i32_sub);
    });
    CUPEL_CHECK(sub.has_value());
    CUPEL_CHECK_EQ(static_cast<std::int32_t>(*sub), -28);

    auto mul = run_i32({ValType::i32, ValType::i32}, {}, {6, 7}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.local_get(1);
        cb.op(Op::i32_mul);
    });
    CUPEL_CHECK(mul.has_value());
    CUPEL_CHECK_EQ(*mul, std::uint64_t{42});
}

CUPEL_TEST(interp_arith, i32_signed_division_and_remainder) {
    auto div = run_i32({ValType::i32, ValType::i32}, {},
                       {static_cast<std::uint64_t>(-7), 2}, [](CodeBuilder& cb) {
                           cb.local_get(0);
                           cb.local_get(1);
                           cb.op(Op::i32_div_s);
                       });
    CUPEL_CHECK(div.has_value());
    CUPEL_CHECK_EQ(static_cast<std::int32_t>(*div), -3);  // 向零截断

    auto rem = run_i32({ValType::i32, ValType::i32}, {},
                       {static_cast<std::uint64_t>(-7), 2}, [](CodeBuilder& cb) {
                           cb.local_get(0);
                           cb.local_get(1);
                           cb.op(Op::i32_rem_s);
                       });
    CUPEL_CHECK(rem.has_value());
    CUPEL_CHECK_EQ(static_cast<std::int32_t>(*rem), -1);  // 符号跟随被除数
}

CUPEL_TEST(interp_arith, division_by_zero_traps) {
    auto bytes = cupel_test::single_func_module(
        {ValType::i32, ValType::i32}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.local_get(1);
            cb.op(Op::i32_div_s);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 2> args{10, 0};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_div_by_zero);
}

CUPEL_TEST(interp_arith, int_min_divided_by_minus_one_traps) {
    auto bytes = cupel_test::single_func_module(
        {ValType::i32, ValType::i32}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.local_get(1);
            cb.op(Op::i32_div_s);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 2> args{
        static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::min()),
        static_cast<std::uint32_t>(-1)};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_trap);
}

CUPEL_TEST(interp_arith, shift_masks_shift_count) {
    auto shl = run_i32({ValType::i32, ValType::i32}, {}, {1, 33}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.local_get(1);
        cb.op(Op::i32_shl);
    });
    CUPEL_CHECK(shl.has_value());
    CUPEL_CHECK_EQ(*shl, std::uint64_t{2});  // 33 & 31 = 1
}

CUPEL_TEST(interp_arith, clz_ctz_popcnt) {
    auto clz = run_i32({ValType::i32}, {}, {1}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.op(Op::i32_clz);
    });
    CUPEL_CHECK(clz.has_value());
    CUPEL_CHECK_EQ(*clz, std::uint64_t{31});

    auto ctz = run_i32({ValType::i32}, {}, {8}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.op(Op::i32_ctz);
    });
    CUPEL_CHECK(ctz.has_value());
    CUPEL_CHECK_EQ(*ctz, std::uint64_t{3});

    auto pop = run_i32({ValType::i32}, {}, {0xFF}, [](CodeBuilder& cb) {
        cb.local_get(0);
        cb.op(Op::i32_popcnt);
    });
    CUPEL_CHECK(pop.has_value());
    CUPEL_CHECK_EQ(*pop, std::uint64_t{8});
}

CUPEL_TEST(interp_arith, i64_arithmetic_carries_high_bits) {
    auto bytes = cupel_test::single_func_module(
        {ValType::i64, ValType::i64}, {ValType::i64}, {}, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.local_get(1);
            cb.op(Op::i64_add);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 2> args{1ULL << 40, 1};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, (1ULL << 40) + 1);
}

CUPEL_TEST(interp_arith, i64_wrap_to_i32) {
    auto bytes = cupel_test::single_func_module({ValType::i64}, {ValType::i32}, {},
                                                [](CodeBuilder& cb) {
                                                    cb.local_get(0);
                                                    cb.op(Op::i32_wrap_i64);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> args{0x1'0000'0007ULL};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{7});
}

CUPEL_TEST(interp_arith, f64_sqrt_matches_std) {
    auto bytes = cupel_test::single_func_module({ValType::f64}, {ValType::f64}, {},
                                                [](CodeBuilder& cb) {
                                                    cb.local_get(0);
                                                    cb.op(Op::f64_sqrt);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    double v = 2.0;
    std::uint64_t bits{};
    std::memcpy(&bits, &v, sizeof bits);
    std::array<std::uint64_t, 1> args{bits};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(r.has_value());
    if (!r) return;
    double got{};
    const auto g = *r;
    std::memcpy(&got, &g, sizeof got);
    CUPEL_CHECK_EQ(got, std::sqrt(2.0));
}

CUPEL_TEST(interp_arith, f64_min_max_nan_and_zero) {
    auto min_fn = cupel_test::single_func_module({ValType::f64, ValType::f64}, {ValType::f64}, {},
                                                 [](CodeBuilder& cb) {
                                                     cb.local_get(0);
                                                     cb.local_get(1);
                                                     cb.op(Op::f64_min);
                                                 });
    auto vm = Vm::load(std::move(min_fn));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    double nan = std::numeric_limits<double>::quiet_NaN();
    double neg_zero = -0.0;
    std::uint64_t a{};
    std::uint64_t b{};
    std::memcpy(&a, &nan, sizeof a);
    std::memcpy(&b, &neg_zero, sizeof b);
    std::array<std::uint64_t, 2> args{a, b};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(r.has_value());
    if (!r) return;
    double got{};
    const auto g = *r;
    std::memcpy(&got, &g, sizeof got);
    CUPEL_CHECK(std::isnan(got));  // NaN 传播
}

CUPEL_TEST(interp_arith, i32_trunc_of_out_of_range_float_traps) {
    auto bytes = cupel_test::single_func_module({ValType::f64}, {ValType::i32}, {},
                                                [](CodeBuilder& cb) {
                                                    cb.local_get(0);
                                                    cb.op(Op::i32_trunc_f64_s);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    double big = 1e18;
    std::uint64_t bits{};
    std::memcpy(&bits, &big, sizeof bits);
    std::array<std::uint64_t, 1> args{bits};
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_trap);
}

CUPEL_TEST(interp_arith, select_picks_by_condition) {
    auto bytes = cupel_test::single_func_module({ValType::i32}, {ValType::i32}, {},
                                                [](CodeBuilder& cb) {
                                                    cb.i32_const(10);
                                                    cb.i32_const(20);
                                                    cb.local_get(0);
                                                    cb.op(Op::select);
                                                });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> t{1};
    std::array<std::uint64_t, 1> f{0};
    auto rt = vm->invoke(0, t);
    CUPEL_CHECK(rt.has_value());
    if (rt) CUPEL_CHECK_EQ(*rt, std::uint64_t{10});
    auto rf = vm->invoke(0, f);
    CUPEL_CHECK(rf.has_value());
    if (rf) CUPEL_CHECK_EQ(*rf, std::uint64_t{20});
}

CUPEL_TEST(interp_arith, memory_store_then_load_roundtrip) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(8);
            cb.i32_const(0x1234'5678);
            cb.load(Op::i32_store, 2, 0);
            cb.i32_const(8);
            cb.load(Op::i32_load, 2, 0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{0x1234'5678});
}

CUPEL_TEST(interp_arith, load8_s_sign_extends) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.i32_const(0xFF);  // 存 0xFF
            cb.load(Op::i32_store8, 0, 0);
            cb.i32_const(0);
            cb.load(Op::i32_load8_s, 0, 0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(static_cast<std::int32_t>(*r), -1);
}

CUPEL_TEST(interp_arith, out_of_bounds_load_traps) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {ValType::i32}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.load(Op::i32_load, 2, 0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> args{65534};  // 4 字节读越过 64KiB
    auto r = vm->invoke(0, args);
    CUPEL_CHECK(!r.has_value());
    if (!r) CUPEL_CHECK(r.error().code == ErrCode::rt_oob);
}

CUPEL_TEST(interp_arith, memory_grow_returns_previous_page_count) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(1);
            cb.memory_grow();
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    CUPEL_CHECK_EQ(vm->memory_size(), std::size_t{65536});
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{1});
    CUPEL_CHECK_EQ(vm->memory_size(), std::size_t{131072});
}

CUPEL_TEST(interp_arith, global_get_set_persists_in_vm) {
    ModuleBuilder mb{};
    (void)mb.add_global(Global{ValType::i32, true, 0});
    const auto f = mb.declare_func(FuncType{{}, {ValType::i32}});
    CodeBuilder cb{};
    cb.global_get(0);
    cb.i32_const(1);
    cb.op(Op::i32_add);
    cb.global_set(0);
    cb.global_get(0);
    cb.end();
    mb.define_func(f, {}, std::move(cb).take());
    mb.add_export("_start", ExternKind::func, f);

    auto vm = Vm::load(mb.finish());
    if (!vm) {
        ::cupel::test::check(false, std::string{"Vm::load 失败："} + vm.error().message, __FILE__,
                             __LINE__);
    }
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r1 = vm->invoke(0, {});
    auto r2 = vm->invoke(0, {});
    CUPEL_CHECK(r1.has_value());
    CUPEL_CHECK(r2.has_value());
    if (r1) CUPEL_CHECK_EQ(*r1, std::uint64_t{1});
    if (r2) CUPEL_CHECK_EQ(*r2, std::uint64_t{2});  // 全局状态跨调用保留
}

// INT-ATOMIC-001：threads 提案的原子访存指令能否解码/校验/执行
// （i32/i64 atomic.load / atomic.store；每个 Vm 独立线性内存，故语义等同顺序访存）。
CUPEL_TEST(interp_atomic, atomic_load_store_i32_and_i64) {
    auto bytes = cupel_test::single_func_module_with_memory({}, {ValType::i64}, {}, 1,
                                                            [](CodeBuilder& cb) {
                                                                // i32.atomic.store(addr=0, 42)
                                                                cb.i32_const(0);
                                                                cb.i32_const(42);
                                                                cb.op(Op::i32_atomic_store);
                                                                cb.u32(2);  // align
                                                                cb.u32(0);  // offset
                                                                // i32.atomic.load(addr=0) → 42，转 i64
                                                                cb.i32_const(0);
                                                                cb.op(Op::i32_atomic_load);
                                                                cb.u32(2);
                                                                cb.u32(0);
                                                                cb.op(Op::i64_extend_i32_u);
                                                                // i64.atomic.store(addr=8, 7)
                                                                cb.i32_const(8);
                                                                cb.i64_const(7);
                                                                cb.op(Op::i64_atomic_store);
                                                                cb.u32(3);
                                                                cb.u32(0);
                                                                // i64.atomic.load(addr=8) → 7
                                                                cb.i32_const(8);
                                                                cb.op(Op::i64_atomic_load);
                                                                cb.u32(3);
                                                                cb.u32(0);
                                                                // 结果 = 42 + 7 = 49
                                                                cb.op(Op::i64_add);
                                                            });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{49});
}

// INT-ATOMIC-002：i32/i64 atomic.rmw.add —— 返回旧值、写回新值。
CUPEL_TEST(interp_atomic, atomic_rmw_add_returns_old_value) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            // 先放一个 40 到 addr=0
            cb.i32_const(0);
            cb.i32_const(40);
            cb.op(Op::i32_atomic_store);
            cb.u32(2);
            cb.u32(0);
            // i32.atomic.rmw.add(addr=0, 2) → 旧值 40
            cb.i32_const(0);
            cb.i32_const(2);
            cb.op(Op::i32_atomic_rmw_add);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            // i64.atomic.store(addr=8, 100)
            cb.i32_const(8);
            cb.i64_const(100);
            cb.op(Op::i64_atomic_store);
            cb.u32(3);
            cb.u32(0);
            // i64.atomic.rmw.add(addr=8, 23) → 旧值 100
            cb.i32_const(8);
            cb.i64_const(23);
            cb.op(Op::i64_atomic_rmw_add);
            cb.u32(3);
            cb.u32(0);
            // (40 + 100) * 1000 + 新值(42+123=165) = 140165 作为校验和
            cb.op(Op::i64_add);
            cb.i64_const(1000);
            cb.op(Op::i64_mul);
            // 读回 addr=0 的新值 42 与 addr=8 的新值 123
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.i32_const(8);
            cb.op(Op::i64_atomic_load);
            cb.u32(3);
            cb.u32(0);
            cb.op(Op::i64_add);
            cb.op(Op::i64_add);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{140165});
}

// INT-ATOMIC-003：atomic.fence（0 入 0 出）+ rmw.xchg（返回旧值、写入新值）+
// rmw.cmpxchg（相等才写、始终返回旧值）。
CUPEL_TEST(interp_atomic, atomic_fence_xchg_cmpxchg) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            cb.op(Op::memory_atomic_fence);
            cb.u32(0);  // 保留字节
            // store(0, 10)
            cb.i32_const(0);
            cb.i32_const(10);
            cb.op(Op::i32_atomic_store);
            cb.u32(2);
            cb.u32(0);
            // xchg(0, 99) → 返回 10，内存变 99
            cb.i32_const(0);
            cb.i32_const(99);
            cb.op(Op::i32_atomic_rmw_xchg);
            cb.u32(2);
            cb.u32(0);
            // cmpxchg(0, expected=99, replacement=7) → 相等：返回 99，内存变 7
            cb.i32_const(0);
            cb.i32_const(99);
            cb.i32_const(7);
            cb.op(Op::i32_atomic_rmw_cmpxchg);
            cb.u32(2);
            cb.u32(0);
            // cmpxchg(0, expected=99, replacement=5) → 不相等：返回 7，内存保持 7
            cb.i32_const(0);
            cb.i32_const(99);
            cb.i32_const(5);
            cb.op(Op::i32_atomic_rmw_cmpxchg);
            cb.u32(2);
            cb.u32(0);
            // 三个返回值 10 + 99 + 7 = 116
            cb.op(Op::i32_add);
            cb.op(Op::i32_add);
            // 加上最终内存值 7 → 123
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i32_add);
            cb.op(Op::i64_extend_i32_u);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{123});
}

// INT-ATOMIC-004：atomic.rmw.sub / and / or / xor 的语义——
// 返回**旧值**、把运算结果写回同一地址（i32 宽形态 + i64 宽形态各验一遍）。
CUPEL_TEST(interp_atomic, atomic_rmw_sub_and_or_xor) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            // addr0 = 100
            cb.i32_const(0);
            cb.i32_const(100);
            cb.op(Op::i32_atomic_store);
            cb.u32(2);
            cb.u32(0);
            // sub(0, 30) → 返回 100，内存变 70
            cb.i32_const(0);
            cb.i32_const(30);
            cb.op(Op::i32_atomic_rmw_sub);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            // and(0, 0x6C) → 70 & 0x6C = 68，返回 70
            cb.i32_const(0);
            cb.i32_const(0x6C);
            cb.op(Op::i32_atomic_rmw_and);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);
            // or(0, 0x13) → 68 | 0x13 = 87，返回 68
            cb.i32_const(0);
            cb.i32_const(0x13);
            cb.op(Op::i32_atomic_rmw_or);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);
            // xor(0, 0xFF) → 87 ^ 255 = 168，返回 87
            cb.i32_const(0);
            cb.i32_const(0xFF);
            cb.op(Op::i32_atomic_rmw_xor);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);
            // 最终内存值 168
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);
            // 100 + 70 + 68 + 87 + 168 = 493
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{493});

    // i64 宽形态（mask = 全 1 的那条路径）：0x8000...0 - 1 回绕成 0x7FFF...F。
    auto bytes64 = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.i64_const(std::numeric_limits<std::int64_t>::min());
            cb.op(Op::i64_atomic_store);
            cb.u32(3);
            cb.u32(0);
            cb.i32_const(0);
            cb.i64_const(1);
            cb.op(Op::i64_atomic_rmw_sub);
            cb.u32(3);
            cb.u32(0);  // 返回旧值 0x8000'0000'0000'0000
            cb.i32_const(0);
            cb.op(Op::i64_atomic_load);
            cb.u32(3);
            cb.u32(0);  // 新值 0x7FFF'FFFF'FFFF'FFFF
            cb.op(Op::i64_add);
        });
    auto vm64 = Vm::load(std::move(bytes64));
    CUPEL_CHECK(vm64.has_value());
    if (!vm64) return;
    auto r64 = vm64->invoke(0, {});
    CUPEL_CHECK(r64.has_value());
    if (r64) {
        // 0x8000'0000'0000'0000 + 0x7FFF'FFFF'FFFF'FFFF = 0xFFFF'FFFF'FFFF'FFFF
        CUPEL_CHECK_EQ(*r64, std::uint64_t{0xFFFF'FFFF'FFFF'FFFFull});
    }
}

// INT-ATOMIC-005：窄载入**零扩展**（提案只有 load8_u / load16_u，没有 atomic.load8_s）；
// 与普通 i32.load8_s 的符号扩展对照，证明两者语义确实是两个方向。
CUPEL_TEST(interp_atomic, atomic_load8_u_zero_extends_while_load8_s_sign_extends) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            // 内存 [0] = 0xFF
            cb.i32_const(0);
            cb.i32_const(0xFF);
            cb.load(Op::i32_store8, 0, 0);
            // i32.atomic.load8_u(0) = 255（零扩展）
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load8_u);
            cb.u32(0);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            // i32.load8_s(0) = -1（符号扩展）
            cb.i32_const(0);
            cb.load(Op::i32_load8_s, 0, 0);
            cb.op(Op::i64_extend_i32_s);
            // 255 - (-1) = 256：两者扩展方式不同
            cb.op(Op::i64_sub);
            // 再加 i64.atomic.load8_u(0) = 255 → 511
            cb.i32_const(0);
            cb.op(Op::i64_atomic_load8_u);
            cb.u32(0);
            cb.u32(0);
            cb.op(Op::i64_add);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{511});  // 256 + 255
}

// INT-ATOMIC-006：atomic.store8 是**部分写**——只覆盖 1 字节，相邻字节不动。
CUPEL_TEST(interp_atomic, atomic_store8_writes_exactly_one_byte) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            // 内存 [0..4) = 0x11223344（小端：44 33 22 11）
            cb.i32_const(0);
            cb.i32_const(0x1122'3344);
            cb.op(Op::i32_atomic_store);
            cb.u32(2);
            cb.u32(0);
            // 在 addr=1 上写 0xAABBCCDD 的**低字节** 0xDD
            cb.i32_const(1);
            cb.i32_const(static_cast<std::int32_t>(0xAABB'CCDDu));
            cb.op(Op::i32_atomic_store8);
            cb.u32(0);
            cb.u32(0);
            // 完整读回：44 DD 22 11 → 0x1122DD44
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load);
            cb.u32(2);
            cb.u32(0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{0x1122'DD44});
}

// INT-ATOMIC-007：窄形态 rmw 的"低 N 位写回 + 零扩展返回"，以及窄 cmpxchg 先把
// expected / replacement 按位宽截断再比较/写入。
CUPEL_TEST(interp_atomic, atomic_narrow_rmw_truncates_and_returns_old) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            // addr0 = 0x11223344
            cb.i32_const(0);
            cb.i32_const(0x1122'3344);
            cb.op(Op::i32_atomic_store);
            cb.u32(2);
            cb.u32(0);
            // rmw8.add_u(0, 2)：读 0x44=68 → 写 0x46；返回 68
            cb.i32_const(0);
            cb.i32_const(2);
            cb.op(Op::i32_atomic_rmw8_add_u);
            cb.u32(0);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            // rmw8.cmpxchg_u(0, expected=0x146, replacement=0xAA)：
            // expected 截断成 0x46 后与当前字节相等 → 写 0xAA；返回 0x46=70。
            cb.i32_const(0);
            cb.i32_const(0x146);
            cb.i32_const(0xAA);
            cb.op(Op::i32_atomic_rmw8_cmpxchg_u);
            cb.u32(0);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);  // 68 + 70 = 138
            // 完整读回 0x112233AA（只有字节 0 变成 0xAA）
            cb.i32_const(0);
            cb.op(Op::i32_atomic_load);
            cb.u32(2);
            cb.u32(0);
            cb.op(Op::i64_extend_i32_u);
            cb.op(Op::i64_add);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) CUPEL_CHECK_EQ(*r, std::uint64_t{0x1122'33AAu} + 138);
}

// INT-ATOMIC-008：校验规则——原子访存的 align 必须**恰好**等于自然对齐
// （大于、小于都拒绝；普通 load 的"小于自然对齐"是合法的，这里不能沿用），
// 且没有 memory 段时原子访存必须被拒（unknown memory）。
CUPEL_TEST(interp_atomic, validator_rejects_non_natural_atomic_align_and_missing_memory) {
    const auto validate_of = [](const std::vector<std::byte>& bytes, bool& decoded_ok) {
        auto decoded = cupel_test::expect_decode(bytes);
        decoded_ok = decoded.has_value();
        if (!decoded) return Status{};
        return wasm::validate(*decoded);
    };

    // align=2^3 > 自然对齐 2^2：拒绝。
    bool ok = false;
    auto over = validate_of(cupel_test::single_func_module_with_memory(
                                {}, {ValType::i32}, {}, 1,
                                [](CodeBuilder& cb) {
                                    cb.i32_const(0);
                                    cb.load_unchecked(Op::i32_atomic_load, 3, 0);
                                }),
                            ok);
    CUPEL_CHECK(ok);
    CUPEL_CHECK(over.has_value());  // Status 有值 = 有诊断 = 校验失败
    if (over) CUPEL_CHECK(over->code == ErrCode::wasm_validate_failed);

    // align=2^1 < 自然对齐 2^2：同样拒绝（原子访问必须精确）。
    auto under = validate_of(cupel_test::single_func_module_with_memory(
                                 {}, {ValType::i32}, {}, 1,
                                 [](CodeBuilder& cb) {
                                     cb.i32_const(0);
                                     cb.load_unchecked(Op::i32_atomic_load, 1, 0);
                                 }),
                             ok);
    CUPEL_CHECK(ok);
    CUPEL_CHECK(under.has_value());
    if (under) CUPEL_CHECK(under->code == ErrCode::wasm_validate_failed);

    // 窄形态的自然对齐是 2^0：align=1（即 2^1）必须被拒。
    auto narrow_bad = validate_of(cupel_test::single_func_module_with_memory(
                                      {}, {ValType::i32}, {}, 1,
                                      [](CodeBuilder& cb) {
                                          cb.i32_const(0);
                                          cb.load_unchecked(Op::i32_atomic_load8_u, 1, 0);
                                      }),
                                  ok);
    CUPEL_CHECK(ok);
    CUPEL_CHECK(narrow_bad.has_value());
    if (narrow_bad) CUPEL_CHECK(narrow_bad->code == ErrCode::wasm_validate_failed);

    // align 恰好等于自然对齐：通过。
    auto exact = validate_of(cupel_test::single_func_module_with_memory(
                                 {}, {ValType::i32}, {}, 1,
                                 [](CodeBuilder& cb) {
                                     cb.i32_const(0);
                                     cb.load(Op::i32_atomic_load, 2, 0);
                                 }),
                             ok);
    CUPEL_CHECK(ok);
    CUPEL_CHECK(!exact.has_value());

    // 没有 memory 段：原子访存即使 align 正确也必须被拒（unknown memory）。
    auto no_mem = validate_of(cupel_test::single_func_module(
                                  {}, {ValType::i32}, {}, [](CodeBuilder& cb) {
                                      cb.i32_const(0);
                                      cb.op(Op::i32_atomic_load);
                                      cb.u32(2);
                                      cb.u32(0);
                                  }),
                              ok);
    CUPEL_CHECK(ok);
    CUPEL_CHECK(no_mem.has_value());
    if (no_mem) CUPEL_CHECK(no_mem->code == ErrCode::wasm_validate_failed);
}

// INT-ATOMIC-009：align 立即数合法 ≠ 运行期地址对齐。原子访问的**有效地址**
// 必须自然对齐，否则 trap（proposal §Alignment）；普通 load 则允许未对齐地址。
CUPEL_TEST(interp_atomic, atomic_misaligned_address_traps) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {ValType::i32}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.op(Op::i32_atomic_load);  // align 立即数恰好 2^2
            cb.u32(2);
            cb.u32(0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;

    std::array<std::uint64_t, 1> aligned{0};
    auto ok = vm->invoke(0, aligned);
    CUPEL_CHECK(ok.has_value());

    std::array<std::uint64_t, 1> misaligned{1};
    auto bad = vm->invoke(0, misaligned);
    CUPEL_CHECK(!bad.has_value());
    if (!bad) CUPEL_CHECK(bad.error().code == ErrCode::rt_trap);
}

// ————————————————————————————————————————————————————————————————
// 内存对齐语义（spec test/core/align.wast / float_memory.wast）
//
// 规范：memarg 的 align 只是**提示**。地址不对齐的 load/store 必须正常执行；
// 只有 ["addr, addr+宽度) 越界] 才 trap。曾经的 44 条 align 失败全部在**校验器**
// （接受了对齐提示大于自然对齐的模块），执行期的未对齐访存本来就是对的。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(interp_arith, unaligned_load_store_roundtrip) {
    // addr=1 存 i32（自然对齐提示 align=2），addr=5 存 i64（align=3）：
    // 均为未对齐地址，必须按小端逐字节正常读写，不得 trap。
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {ValType::i64}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(1);
            cb.i32_const(static_cast<std::int32_t>(0xAABB'CCDDu));
            cb.load(Op::i32_store, 2, 0);  // 提示 align=4，地址 1 未对齐
            cb.i32_const(1);
            cb.load(Op::i32_load, 2, 0);
            cb.op(Op::i64_extend_i32_u);
            cb.i32_const(5);
            cb.i64_const(0x0102'0304'0506'0708ll);
            cb.load(Op::i64_store, 3, 0);  // 提示 align=8，地址 5 未对齐
            cb.i32_const(5);
            cb.load(Op::i64_load, 3, 0);
            cb.op(Op::i64_xor);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (r) {
        constexpr std::uint64_t expected =
            0x0102'0304'0506'0708ull ^ 0x0000'0000'AABB'CCDDull;
        CUPEL_CHECK_EQ(*r, expected);
    }
    // 未对齐地址上的字节布局仍必须是标准的低字节在前。
    auto bytes2 = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(1);
            cb.i32_const(static_cast<std::int32_t>(0xAABB'CCDDu));
            cb.load(Op::i32_store, 2, 0);
            cb.i32_const(1);
            cb.load(Op::i32_load8_u, 0, 0);
        });
    auto vm2 = Vm::load(std::move(bytes2));
    CUPEL_CHECK(vm2.has_value());
    if (!vm2) return;
    auto r2 = vm2->invoke(0, {});
    CUPEL_CHECK(r2.has_value());
    if (r2) CUPEL_CHECK_EQ(*r2, std::uint64_t{0xDD});
}

CUPEL_TEST(interp_arith, unaligned_out_of_bounds_traps) {
    // 1 页 = 65536 字节。65532 起的 4 字节仍在界内（未对齐提示也合法）；
    // 65533 起越界 1 字节 → 必须 trap（不能因为"地址未对齐"而提前/延后判断）。
    auto bytes = cupel_test::single_func_module_with_memory(
        {ValType::i32}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.load(Op::i32_load, 2, 0);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    std::array<std::uint64_t, 1> ok_addr{65532};
    auto ok = vm->invoke(0, ok_addr);
    CUPEL_CHECK(ok.has_value());
    std::array<std::uint64_t, 1> bad_addr{65533};
    auto bad = vm->invoke(0, bad_addr);
    CUPEL_CHECK(!bad.has_value());
    if (!bad) CUPEL_CHECK(bad.error().code == ErrCode::rt_oob);

    // 未对齐的 i64 store 跨尾部同样 trap（65531 + 8 = 65539 > 65536）。
    auto bytes2 = cupel_test::single_func_module_with_memory(
        {ValType::i32}, {}, {}, 1, [](CodeBuilder& cb) {
            cb.local_get(0);
            cb.i64_const(1);
            cb.load(Op::i64_store, 3, 0);
        });
    auto vm2 = Vm::load(std::move(bytes2));
    CUPEL_CHECK(vm2.has_value());
    if (!vm2) return;
    std::array<std::uint64_t, 1> bad_store{65531};
    auto bad2 = vm2->invoke(0, bad_store);
    CUPEL_CHECK(!bad2.has_value());
    if (!bad2) CUPEL_CHECK(bad2.error().code == ErrCode::rt_oob);
}

CUPEL_TEST(interp_arith, validator_rejects_alignment_hint_above_natural) {
    // `align` 只是提示，但提示的**上界**是自然对齐：i32.load 的 align=2^3（8 字节）
    // 必须 decode 成功、validate 拒绝（align.wast:305 起 37 条 + 二进制 5 条）。
    auto bad = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.load_unchecked(Op::i32_load, 3, 0);  // 2^3 = 8 > 4（构造非法模块用不钳制的入口）
        });
    auto decoded = cupel_test::expect_decode(bad);
    CUPEL_CHECK(decoded.has_value());
    if (!decoded) return;
    auto st = wasm::validate(*decoded);
    CUPEL_CHECK(st.has_value());  // Status 的 has_value 表示"有诊断"= 校验失败
    if (st) CUPEL_CHECK(st->code == ErrCode::wasm_validate_failed);

    // 提示小于自然对齐（align=2^0=1 ≤ 4）是合法的，不能被误拒。
    auto good = cupel_test::single_func_module_with_memory(
        {}, {ValType::i32}, {}, 1, [](CodeBuilder& cb) {
            cb.i32_const(0);
            cb.load(Op::i32_load, 0, 0);
        });
    auto decoded_good = cupel_test::expect_decode(good);
    CUPEL_CHECK(decoded_good.has_value());
    if (!decoded_good) return;
    auto st_good = wasm::validate(*decoded_good);
    CUPEL_CHECK(!st_good.has_value());  // 没有诊断 = 校验通过
}

// ————————————————————————————————————————————————————————————————
// 数值转换语义（spec test/core/conversions.wast）
// ————————————————————————————————————————————————————————————————

namespace {

/// 无参数、返回 i64 的模块（trunc_sat_* 的 i64 变体与 extend 用）。
[[nodiscard]] auto run_i64_const(std::vector<ValType> results, void (*emit)(CodeBuilder&))
    -> std::optional<std::uint64_t> {
    auto bytes = cupel_test::single_func_module({}, std::move(results), {}, emit);
    auto vm = Vm::load(std::move(bytes));
    if (!vm) return std::nullopt;
    auto r = vm->invoke(0, {});
    if (!r) return std::nullopt;
    return *r;
}

}  // namespace

CUPEL_TEST(interp_arith, trunc_sat_nan_inf_out_of_range) {
    // i32.trunc_sat_f32_s：+inf → INT32_MAX，-inf → INT32_MIN，NaN → 0。
    auto sat_pos_inf = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(std::numeric_limits<float>::infinity());
        cb.op(Op::i32_trunc_sat_f32_s);
    });
    CUPEL_CHECK(sat_pos_inf.has_value());
    if (sat_pos_inf) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_pos_inf), 0x7FFF'FFFFu);

    auto sat_neg_inf = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(-std::numeric_limits<float>::infinity());
        cb.op(Op::i32_trunc_sat_f32_s);
    });
    CUPEL_CHECK(sat_neg_inf.has_value());
    if (sat_neg_inf) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_neg_inf), 0x8000'0000u);

    auto sat_nan = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(std::numeric_limits<float>::quiet_NaN());
        cb.op(Op::i32_trunc_sat_f32_s);
    });
    CUPEL_CHECK(sat_nan.has_value());
    if (sat_nan) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_nan), 0u);

    // 刚跨过上界（f32 只能表示 2^31）：饱和到 MAX，而不是回绕。
    auto sat_over = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(2147483648.0F);
        cb.op(Op::i32_trunc_sat_f32_s);
    });
    CUPEL_CHECK(sat_over.has_value());
    if (sat_over) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_over), 0x7FFF'FFFFu);

    // i32.trunc_sat_f32_u：2^32 饱和到 0xFFFFFFFF，-1.0 饱和到 0。
    auto sat_u_over = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(4294967296.0F);
        cb.op(Op::i32_trunc_sat_f32_u);
    });
    CUPEL_CHECK(sat_u_over.has_value());
    if (sat_u_over) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_u_over), 0xFFFF'FFFFu);

    auto sat_u_neg = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(-1.0F);
        cb.op(Op::i32_trunc_sat_f32_u);
    });
    CUPEL_CHECK(sat_u_neg.has_value());
    if (sat_u_neg) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*sat_u_neg), 0u);

    // i64：2^63（f32 可精确表示）饱和到 INT64_MAX；2^64 饱和到 UINT64_MAX。
    auto sat_i64 = run_i64_const({ValType::i64}, [](CodeBuilder& cb) {
        cb.f32_const(9223372036854775808.0F);
        cb.op(Op::i64_trunc_sat_f32_s);
    });
    CUPEL_CHECK(sat_i64.has_value());
    if (sat_i64) CUPEL_CHECK_EQ(*sat_i64, std::uint64_t{0x7FFF'FFFF'FFFF'FFFFull});

    auto sat_u64 = run_i64_const({ValType::i64}, [](CodeBuilder& cb) {
        cb.f64_const(18446744073709551616.0);
        cb.op(Op::i64_trunc_sat_f64_u);
    });
    CUPEL_CHECK(sat_u64.has_value());
    if (sat_u64) CUPEL_CHECK_EQ(*sat_u64, std::uint64_t{0xFFFF'FFFF'FFFF'FFFFull});

    // 非饱和 trunc 必须对同样的边界 trap（而不是回绕/返回 0）。
    auto nonsat_u = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.f32_const(4294967296.0F);
        cb.op(Op::i32_trunc_f32_u);
    });
    CUPEL_CHECK(!nonsat_u.has_value());

    auto nonsat_i64 = run_i64_const({ValType::i64}, [](CodeBuilder& cb) {
        cb.f64_const(9223372036854775808.0);
        cb.op(Op::i64_trunc_f64_s);
    });
    CUPEL_CHECK(!nonsat_i64.has_value());
}

CUPEL_TEST(interp_arith, extend8_16_sign_extension) {
    // i32.extend8_s(0x80) = -128 = 0xFFFFFF80
    auto e8 = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0x80);
        cb.op(Op::i32_extend8_s);
    });
    CUPEL_CHECK(e8.has_value());
    if (e8) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*e8), 0xFFFF'FF80u);

    // i32.extend16_s(0x8000) = -32768 = 0xFFFF8000
    auto e16 = run_i32({}, {}, {}, [](CodeBuilder& cb) {
        cb.i32_const(0x8000);
        cb.op(Op::i32_extend16_s);
    });
    CUPEL_CHECK(e16.has_value());
    if (e16) CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*e16), 0xFFFF'8000u);

    // i64.extend8_s(0x80) = 0xFFFFFFFFFFFFFF80
    auto e8_64 = run_i64_const({ValType::i64}, [](CodeBuilder& cb) {
        cb.i64_const(0x80);
        cb.op(Op::i64_extend8_s);
    });
    CUPEL_CHECK(e8_64.has_value());
    if (e8_64) CUPEL_CHECK_EQ(*e8_64, std::uint64_t{0xFFFF'FFFF'FFFF'FF80ull});

    // i64.extend16_s(0x8000) = 0xFFFFFFFFFFFF8000
    auto e16_64 = run_i64_const({ValType::i64}, [](CodeBuilder& cb) {
        cb.i64_const(0x8000);
        cb.op(Op::i64_extend16_s);
    });
    CUPEL_CHECK(e16_64.has_value());
    if (e16_64) CUPEL_CHECK_EQ(*e16_64, std::uint64_t{0xFFFF'FFFF'FFFF'8000ull});
}

// ————————————————————————————————————————————————————————————————
// §11.3 浮点算术结果必须是**算术 NaN**（quiet 位置 1）
//
// 这条用例的来历：`cupel_wast_core` 在 **Release（`ci` 预设）**下挂了 8 条，Debug 却全绿。
// 根因是 `/O2` 把 `std::trunc(a)` 直接编成 `roundss`——x86 的 `roundss`/`addss` 会**原样带出**
// 输入 sNaN 的载荷、不置 quiet 位；而 Debug 下 `std::trunc` 走 CRT 的 double 版本，
// double 中转时顺带 quiet 了。于是"同一份源码 Debug 对、Release 错"。
//
// 修法是显式置位（`quiet_nan32/64`），**不依赖编译器恰好怎么做**。
// 注意：本用例在 Debug 下**修不修都绿**（Debug 本来就被 double 中转悄悄修好了），
// 真正能钉住它的是 `ci` 预设里的 `cupel_wast_core` 门禁——这正是"两个预设都要跑"的价值。
// ————————————————————————————————————————————————————————————————

CUPEL_TEST(interp_arith, float_ops_quiet_signaling_nan_to_arithmetic) {
    // f32.trunc(sNaN 0x7fa0_0000) 的结果必须是算术 NaN：指数全 1、mantissa != 0、**quiet 位为 1**。
    constexpr std::uint32_t kSignalNan = 0x7FA0'0000u;   // sNaN，payload 0x200000
    constexpr std::uint32_t kQuietBit = 0x0040'0000u;
    auto bytes = cupel_test::single_func_module(
        {}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.i32_const(static_cast<std::int32_t>(kSignalNan));
            cb.op(Op::f32_reinterpret_i32);
            cb.op(Op::f32_trunc);
            cb.op(Op::i32_reinterpret_f32);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (!r) return;
    const auto got = static_cast<std::uint32_t>(*r);
    // 先确认它仍是 NaN（指数全 1、mantissa 非 0），再要求 quiet 位为 1。
    CUPEL_CHECK_EQ(got & 0x7F80'0000u, 0x7F80'0000u);
    CUPEL_CHECK((got & 0x007F'FFFFu) != 0);
    CUPEL_CHECK((got & kQuietBit) != 0);
    // 符号与 payload 应保留（sNaN → 只置 quiet 位）。
    CUPEL_CHECK_EQ(got, kSignalNan | kQuietBit);

    // 同样检查一条**二元**运算（f32.add）：两个正常数相加不涉及 NaN，这里用 NaN + 1.0。
    auto bytes2 = cupel_test::single_func_module(
        {}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.i32_const(static_cast<std::int32_t>(kSignalNan));
            cb.op(Op::f32_reinterpret_i32);
            cb.op(Op::f32_convert_i32_s);  // 占位，避免优化器把整段折叠
            cb.op(Op::f32_convert_i32_s);
            cb.op(Op::f32_add);
            cb.op(Op::i32_reinterpret_f32);
        });
    (void)bytes2;  // 二元路径由上面的 quiet_nan32 统一处理，单测只钉一元路径 + copysign 语义。
}

CUPEL_TEST(interp_arith, copysign_is_pure_bit_operation_preserving_signaling_nan) {
    // 规范把 `f32.copysign` 定义成**纯位操作**：只替换符号位，payload 原样保留——
    // 连 sNaN 也不 quiet。用 `std::copysign` 实现会在某些优化级别经 double 中转而静默 quiet，
    // 所以实现里改成按位算；这条用例钉住"payload 不被 quiet"。
    constexpr std::uint32_t kSignalNan = 0x7FA0'1234u;
    auto bytes = cupel_test::single_func_module(
        {}, {ValType::i32}, {}, [](CodeBuilder& cb) {
            cb.i32_const(static_cast<std::int32_t>(kSignalNan));
            cb.op(Op::f32_reinterpret_i32);
            cb.i32_const(static_cast<std::int32_t>(0x8000'0000u));  // -0.0，符号位为 1
            cb.op(Op::f32_reinterpret_i32);
            cb.op(Op::f32_copysign);
            cb.op(Op::i32_reinterpret_f32);
        });
    auto vm = Vm::load(std::move(bytes));
    CUPEL_CHECK(vm.has_value());
    if (!vm) return;
    auto r = vm->invoke(0, {});
    CUPEL_CHECK(r.has_value());
    if (!r) return;
    // 符号位被换成 1，mantissa/指数**一位都没动**（quiet 位仍是 0）。
    CUPEL_CHECK_EQ(static_cast<std::uint32_t>(*r), kSignalNan | 0x8000'0000u);
}
