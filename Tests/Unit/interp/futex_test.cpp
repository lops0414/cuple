// threads 提案的线性内存 futex（§6.4 / TODO F4-b2c）：
// memory.atomic.wait32/wait64/notify 的解码、校验与执行语义（0=ok / 1=not-equal / 2=超时）。
import std;
import cupel.core;
import cupel.wasm;
import cupel.interp;
import cupel.test;
#include "../wasm/helper.hpp"
#include "framework.hpp"

using namespace cupel;

namespace {

namespace w = cupel::wasm;

[[nodiscard]] auto run_module(std::vector<std::byte> bytes)
    -> std::optional<std::uint64_t> {
    auto vm = interp::Vm::load(std::move(bytes));
    if (!vm) {
        std::cerr << "futex: load error: " << vm.error().message << '\n';
        return std::nullopt;
    }
    auto rc = vm->run("_start");
    if (!rc) {
        std::cerr << "futex: run error: " << rc.error().message << '\n';
        return std::nullopt;
    }
    return *rc;
}

/// 发射一条 memory.atomic.*（memarg: align, offset=0）。
/// 原子指令的 align 必须**恰好**是自然对齐：notify / wait32 为 4 字节（align=2），
/// wait64 为 8 字节（align=3）。
void emit_futex(w::CodeBuilder& cb, w::Op op) {
    cb.op(op);
    cb.u32(op == w::Op::memory_atomic_wait64 ? 3u : 2u);
    cb.u32(0);
}

}  // namespace

// FEAT-FUTEX-001：notify 在没有等待者时返回 0（不应阻塞、不应唤醒他人）。
CUPEL_TEST(futex, notify_without_waiters) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            cb.i32_const(0);
            cb.i32_const(1);
            emit_futex(cb, w::Op::memory_atomic_notify);
        });
    auto rc = run_module(std::move(bytes));
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(*rc, std::uint64_t{0});
}

// FEAT-FUTEX-002：wait32 在"值相等 + 超时 0"时返回 2（timed-out），不挂起。
CUPEL_TEST(futex, wait32_timeout_zero) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            // 内存 [0] = 5
            cb.i32_const(0);
            cb.i32_const(5);
            cb.op(w::Op::i32_store);
            cb.u32(2);
            cb.u32(0);
            cb.i32_const(0);
            cb.i32_const(5);
            cb.i64_const(0);
            emit_futex(cb, w::Op::memory_atomic_wait32);
        });
    auto rc = run_module(std::move(bytes));
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(*rc, std::uint64_t{2});
}

// FEAT-FUTEX-002：期望值不匹配时立即返回 1（not-equal），即使超时是无限。
CUPEL_TEST(futex, wait32_not_equal) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            cb.i32_const(0);
            cb.i32_const(5);
            cb.op(w::Op::i32_store);
            cb.u32(2);
            cb.u32(0);
            cb.i32_const(0);
            cb.i32_const(4);
            cb.i64_const(-1);
            emit_futex(cb, w::Op::memory_atomic_wait32);
        });
    auto rc = run_module(std::move(bytes));
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(*rc, std::uint64_t{1});
}

// FEAT-FUTEX-003：wait64 读 8 字节字：值相等 + 超时 0 → 2；不匹配 → 1。
CUPEL_TEST(futex, wait64_timeout_and_mismatch) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            // 内存 [0] = 0x1_0000_0002（高位与低位都不为 0，确认按 8 字节比较）
            cb.i32_const(0);
            cb.i64_const(0x1'0000'0002LL);
            cb.op(w::Op::i64_store);
            cb.u32(3);
            cb.u32(0);
            cb.i32_const(0);
            cb.i64_const(0x1'0000'0002LL);
            cb.i64_const(0);
            emit_futex(cb, w::Op::memory_atomic_wait64);
            // 栈上返回第一次 wait 的结果；再用不匹配的期望值覆盖为第二次结果
            cb.op(w::Op::drop);
            cb.i32_const(0);
            cb.i64_const(0x1'0000'0003LL);
            cb.i64_const(-1);
            emit_futex(cb, w::Op::memory_atomic_wait64);
        });
    auto rc = run_module(std::move(bytes));
    CUPEL_CHECK(rc.has_value());
    CUPEL_CHECK_EQ(*rc, std::uint64_t{1});
}

// FEAT-FUTEX-004：地址未按宽度对齐 → trap（不可捕获的 wasm 陷阱）。
CUPEL_TEST(futex, misaligned_address_traps) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            cb.i32_const(1);  // 4 字节 wait 的地址必须 4 字节对齐
            cb.i32_const(0);
            cb.i64_const(0);
            emit_futex(cb, w::Op::memory_atomic_wait32);
        });
    auto vm = interp::Vm::load(std::move(bytes));
    CUPEL_CHECK(static_cast<bool>(vm));
    if (!vm) return;
    auto rc = vm->run("_start");
    CUPEL_CHECK(!rc.has_value());
    if (!rc) CUPEL_CHECK(rc.error().code == ErrCode::rt_trap);
}

// FEAT-FUTEX-005：0xFE 前缀在解码后是独立的平坦指令，反汇编名稳定。
CUPEL_TEST(futex, decode_and_name) {
    auto bytes = cupel_test::single_func_module_with_memory(
        {}, {w::ValType::i32}, {}, 1, [](w::CodeBuilder& cb) {
            cb.i32_const(0);
            cb.i32_const(1);
            emit_futex(cb, w::Op::memory_atomic_notify);
        });
    auto m = cupel_test::expect_decode(bytes);
    CUPEL_CHECK(m.has_value());
    if (!m) return;
    const auto* f = cupel_test::first_func(*m);
    CUPEL_CHECK(f != nullptr);
    if (f == nullptr) return;
    bool saw_notify = false;
    for (const auto& ins : f->code) {
        if (ins.op == w::Op::memory_atomic_notify) {
            saw_notify = true;
            CUPEL_CHECK_EQ(ins.a, std::uint32_t{0});  // offset
            CUPEL_CHECK_EQ(ins.b, std::uint32_t{2});  // align
        }
    }
    CUPEL_CHECK(saw_notify);
    CUPEL_CHECK_EQ(w::op_name(w::Op::memory_atomic_notify),
                   std::string_view{"memory.atomic.notify"});
    CUPEL_CHECK_EQ(w::op_name(w::Op::memory_atomic_wait32),
                   std::string_view{"memory.atomic.wait32"});
    CUPEL_CHECK_EQ(w::op_name(w::Op::memory_atomic_wait64),
                   std::string_view{"memory.atomic.wait64"});
}
