// 通道与 fiber（§6.3 / FEAT-CHAN-001..006）。
// v0.3 的执行体是确定性顺序调度（§15.4）：`fiber f(args)` 在调用点跑完，通道只有
// 带缓冲形态，"需要挂起"的形态一律是运行时错误（消息里写明原因）。
// 因此这里的断言覆盖：容量/长度、收发顺序、close 语义、for-ch 排空、select 分支
// 选择顺序与 default、以及五类边界的**失败方式**（不静默）。抢占式交错随 §6.6。
import std;
import cupel.core;
import cupel.driver;
import cupel.interp;
import cupel.test;
#include "framework.hpp"

using namespace cupel;

namespace {

struct Ran {
    bool compiled{false};
    bool ran{false};
    std::string output{};
    std::int64_t rc{};
    std::vector<Diagnostic> diagnostics{};

    [[nodiscard]] auto has_code(ErrCode c) const -> bool {
        for (const auto& d : diagnostics) {
            if (d.code == c) return true;
        }
        return false;
    }

    [[nodiscard]] auto message_contains(std::string_view needle) const -> bool {
        for (const auto& d : diagnostics) {
            if (d.message.find(needle) != std::string::npos) return true;
        }
        return false;
    }
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<chan>");
    out.diagnostics = c.diagnostics;
    if (!c.ok()) return out;
    out.compiled = true;

    auto vm = interp::Vm::load(std::move(c.wasm));
    if (!vm) {
        out.diagnostics.push_back(vm.error());
        return out;
    }
    auto rc = vm->run("_start");
    out.output = std::string{vm->output()};
    if (!rc) {
        out.diagnostics.push_back(rc.error());
        return out;
    }
    out.ran = true;
    out.rc = *rc;
    return out;
}

}  // namespace

// FEAT-CHAN-001：chan<T>(cap) 报出容量与当前长度。
CUPEL_TEST(chan, new_reports_cap_and_len) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(4);
    std::println("cap=(ch.cap())$ len=(ch.len())$");
    ch <- 1;
    ch <- 2;
    std::println("len=(ch.len())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"cap=4 len=0\nlen=2\n"});
}

// FEAT-CHAN-002：收发严格 FIFO；`<-ch` 是前缀接收，`ch <- v` 是中缀发送。
CUPEL_TEST(chan, send_recv_is_fifo) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(3);
    ch <- 10;
    ch <- 20;
    ch <- 30;
    a := <-ch;
    b := <-ch;
    c := <-ch;
    std::println("(a)$ (b)$ (c)$");
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"10 20 30\n"});
}

// FEAT-CHAN-001：容量是硬上限——满了还不收，就是"需要挂起"，v0.3 立刻报错。
CUPEL_TEST(chan, send_beyond_capacity_traps) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(2);
    ch <- 1;
    ch <- 2;
    ch <- 3;
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    CUPEL_CHECK(r.message_contains("通道已满"));
}

// 空且未关闭：接收方"需要挂起"，v0.3 报错并提示是不是忘了 close。
CUPEL_TEST(chan, recv_empty_open_traps) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(2);
    v := <-ch;
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    CUPEL_CHECK(r.message_contains("通道为空且未关闭"));
}

// FEAT-CHAN-003：close 只是"没有更多了"，残值仍要读完；读空后给零值。
CUPEL_TEST(chan, close_keeps_pending_values) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(4);
    ch <- 7;
    ch <- 8;
    ch.close();
    a := <-ch;
    b := <-ch;
    z := <-ch;
    std::println("(a)$ (b)$ (z)$ done");
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"7 8 0 done\n"});
}

// 关闭是单向的：再发就是错误（Go 语义），不能静默丢弃。
CUPEL_TEST(chan, send_after_close_traps) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(2);
    ch.close();
    ch <- 1;
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    CUPEL_CHECK(r.message_contains("已关闭"));
}

// FEAT-CHAN-004：`for ch do (v)` 排空到"已关闭且缓冲已空"。
CUPEL_TEST(chan, for_loop_drains_until_closed) {
    auto r = run_source(R"(
import std;
fill: (dst: chan<i64>) = {
    for 0 ..< 4 do (i) { dst <- i; }
    dst.close();
}
main: () -> int = {
    ch := chan<i64>(4);
    fill(ch);
    total: i64 = 0;
    for ch do (v) { total += v; }
    std::println("total=(total)$ len=(ch.len())$");
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"total=6 len=0\n"});
}

// for-ch 的收尾条件是 close：没关就想排空 = 会挂起，必须报错而不是猜"没有了"。
CUPEL_TEST(chan, for_loop_without_close_traps) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(4);
    ch <- 1;
    for ch do (v) { std::println("(v)$"); }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    CUPEL_CHECK_EQ(r.output, std::string{"1\n"});
    CUPEL_CHECK(r.message_contains("未关闭"));
}

// FEAT-CHAN-005：select 按书写顺序取第一个就绪分支（确定性，可复现）。
CUPEL_TEST(chan, select_picks_first_ready_in_order) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := chan<i64>(2);
    b := chan<i64>(2);
    a <- 1;
    b <- 2;
    select {
        case x <- a: { std::println("a=(x)$"); }
        case y <- b: { std::println("b=(y)$"); }
    }
    select {
        case x <- a: { std::println("a again=(x)$"); }
        case y <- b: { std::println("b=(y)$"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"a=1\nb=2\n"});
}

// 都不就绪且有 default：走 default，不挂起（v0.3 里"能挂起"本身就不存在）。
CUPEL_TEST(chan, select_default_when_nothing_ready) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := chan<i64>(2);
    select {
        case x <- a: { std::println("recv (x)$"); }
        case default: { std::println("default"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"default\n"});
}

// 都不就绪又没有 default：报错（真实语义是死锁；v0.3 直接说清楚原因）。
CUPEL_TEST(chan, select_none_ready_without_default_traps) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    a := chan<i64>(2);
    select {
        case x <- a: { std::println("recv (x)$"); }
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(!r.ran);
    CUPEL_CHECK(r.has_code(ErrCode::rt_trap));
    // 消息走 stdout（与 check() 一致：先把原因写出来，再 trap 结束）
    CUPEL_CHECK(r.output.find("没有可运行执行体") != std::string::npos);
}

// 发送分支：非满即就绪；发出去的值必须真的落进通道。
CUPEL_TEST(chan, select_send_branch) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(1);
    select {
        case ch <- 42: { std::println("sent"); }
        case default: { std::println("blocked"); }
    }
    v := <-ch;
    std::println("got=(v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sent\ngot=42\n"});
}

// FEAT-CHAN-006：fiber 启动协作式执行体——main 先跑完，调度器再执行 fiber。
CUPEL_TEST(chan, fiber_runs_after_main) {
    auto r = run_source(R"(
import std;
worker: (n: i64) = { std::println("worker (n)$"); }
main: () -> int = {
    std::println("before");
    fiber worker(3);
    std::println("after");
    return 0;
}
)");
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"before\nafter\nworker 3\n"});
}

// 无缓冲通道（cap = 0）在 v0.22 起由会合槽支持；容量/长度报告为 0。
CUPEL_TEST(chan, zero_capacity_supported) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(0);
    std::println("cap=(ch.cap())$ len=(ch.len())$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"cap=0 len=0\n"});
}

// 元素类型必须是整数/布尔/字符串句柄：聚合元素还没有逐元素搬运方式，编译期就说清楚。
CUPEL_TEST(chan, aggregate_element_type_is_rejected) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<std::vector<i64>>(2);
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::low_unsupported));
}

// `<-` 只有两个方向：左通道（发）/ 前缀（收）。`v <- ch` 不是接收，必须报错。
CUPEL_TEST(chan, recv_is_prefix_only) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(2);
    ch <- 1;
    v: i64 = 0;
    v <- ch;
    return 0;
}
)");
    CUPEL_CHECK(!r.compiled);
    CUPEL_CHECK(r.has_code(ErrCode::sema_type_mismatch));
}

// select 的 case 体可以不带花括号：`case v <- c: stmt; stmt;`（Go 风格），
// 到下一个 `case` 或 `}` 为止。示例 09 的 select 就靠这个形态。
CUPEL_TEST(chan, select_case_inline_statement_list) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<i64>(2);
    ch <- 7;
    select {
        case v <- ch:   std::println("got (v)$");
        case default:   std::println("empty");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"got 7\n"});
}

// §6.3：字符串是 4 字节句柄，通道元素允许句柄类型（槽仍按 8 字节承载，
// 收发时做零扩展/截断）。示例 09 的 `chan<std::string>` 就靠这条。
CUPEL_TEST(chan, string_handle_elements_roundtrip) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ch := chan<std::string>(2);
    ch <- "left";
    ch <- "right";
    a := <-ch;
    b := <-ch;
    std::println("(a)$ +(b)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"left +right\n"});
}

// 字符串插值作为**值**（不是 print 格式串）：运行期拼接 + 整数转串。
CUPEL_TEST(chan, interp_string_as_value) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    i: i64 = 3;
    s := "item-(i)$!";
    n := "n=(i * 2)$";
    std::println("(s)$ (n)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"item-3! n=6\n"});
}

// `std::after(ms)`：定时通道；select 的就绪检查会睡到截止点（顺序执行体下的等待）。
CUPEL_TEST(chan, timer_channel_fires_once) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    t := std::after(1);
    select {
        case <- t:  std::println("timeout");
        case default: std::println("immediate");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"timeout\n"});
}

// FEAT-FIBER-002：协作式 fiber 调度——通道空/满时让出，生产者与消费者真正交错。
CUPEL_TEST(chan, fiber_producer_consumer_interleaves) {
    auto r = run_source(R"(
import std;
produce: (in ch: chan<i64>) = {
    for 1 ..= 3 do (i) { ch <- i; }
    ch.close();
}
main: () -> int = {
    c := chan<i64>(1);          // 容量 1：生产者必然在满时让出
    fiber produce(c);
    sum := 0;
    for c do (v) { sum += v; }
    std::println("sum=(sum)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"sum=6\n"});
}

// select 无就绪分支时让出，等 fiber 发来消息后再命中 receive 分支。
CUPEL_TEST(chan, fiber_select_waits_for_sender) {
    auto r = run_source(R"(
import std;
send_one: (in ch: chan<i64>) = { ch <- 42; }
main: () -> int = {
    c := chan<i64>(1);
    fiber send_one(c);
    select {
        case v <- c: std::println("got=(v)$");
    }
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"got=42\n"});
}
// FEAT-CHAN-012：无缓冲通道（cap=0）的发送/接收会合。
CUPEL_TEST(chan, unbuffered_rendezvous) {
    auto r = run_source(R"(
import std;
send_one: (in ch: chan<i64>) = {
    ch <- 42;
}
main: () -> int = {
    ch := chan<i64>(0);
    t := thread::spawn(send_one, ch);
    v := <-ch;
    t.join();
    std::println("v=(v)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"v=42\n"});
}