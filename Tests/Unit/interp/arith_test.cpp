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
