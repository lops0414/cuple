// 网络映射（§8 / FEAT-NET-001..003）：TCP 回环 + DNS 解析 + 错误路径。
// 回环用 127.0.0.1 + 随机端口（listen 传 0 再由 net_tcp_port 查回实际端口），
// 因此测试不依赖外部网络、也不会和固定端口冲突。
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
};

[[nodiscard]] auto run_source(std::string_view src) -> Ran {
    Ran out{};
    auto c = driver::compile_text(std::string{src}, "<net>");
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

// FEAT-NET-001：TCP 回环（listen/port/connect/accept/send/recv/close）。
CUPEL_TEST(net, tcp_loopback_echo) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    srv := std::net_tcp_listen("127.0.0.1", 0);
    if srv < 0 { return 1; }
    port := std::net_tcp_port(srv);
    cli := std::net_tcp_connect("127.0.0.1", port);
    if cli < 0 { return 2; }
    peer := std::net_tcp_accept(srv);
    if peer < 0 { return 3; }
    n := std::net_tcp_send(cli, "ping");
    msg := std::net_tcp_recv(peer, 16);
    m := std::net_tcp_send(peer, "pong");
    reply := std::net_tcp_recv(cli, 16);
    std::println("n=(n)$ msg=(msg)$ m=(m)$ reply=(reply)$");
    std::net_tcp_close(cli);
    std::net_tcp_close(peer);
    std::net_tcp_close(srv);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=4 msg=ping m=4 reply=pong\n"});
}

// FEAT-NET-002：DNS 解析 localhost：至少一个地址，且包含回环。
CUPEL_TEST(net, resolve_localhost) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    ips := std::net_resolve("localhost");
    if ips.size() == 0 { return 1; }
    loopback := 0;
    for 0 ..< ips.size() do (i) {
        if ips[i] == "127.0.0.1" { loopback += 1; }
        if ips[i] == "::1" { loopback += 1; }
    }
    std::println("n=(ips.size())$ loopback=(loopback > 0)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output, std::string{"n=2 loopback=true\n"});
}

// FEAT-NET-004：std::net_poll 就绪语义（监听 fd 在连接到来时可读，accept 后回到 0）。
CUPEL_TEST(net, poll_ready_semantics) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    srv := std::net_tcp_listen("127.0.0.1", 0);
    port := std::net_tcp_port(srv);
    fds := std::vector<i64>();
    fds.push_back(srv);
    idle := std::net_poll(fds, 0);
    cli := std::net_tcp_connect("127.0.0.1", port);
    ready := std::net_poll(fds, 1000);
    first := -1;
    if ready.size() > 0 { first = ready[0]; }
    peer := std::net_tcp_accept(srv);
    drained := std::net_poll(fds, 0);
    e := std::vector<i64>();
    empty := std::net_poll(e, 0);
    std::println("idle=(idle.size())$ ready=(ready.size())$ first_is_srv=(first == srv)$ drained=(drained.size())$ empty=(empty.size())$");
    std::net_tcp_close(cli);
    std::net_tcp_close(peer);
    std::net_tcp_close(srv);
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(
        r.output,
        std::string{"idle=0 ready=1 first_is_srv=true drained=0 empty=0\n"});
}
// FEAT-NET-003：错误路径不静默——无效句柄的 send/recv/close 有确定返回。
CUPEL_TEST(net, invalid_handle_paths) {
    auto r = run_source(R"(
import std;
main: () -> int = {
    n := std::net_tcp_send(999, "x");
    v := std::net_tcp_recv(999, 4);
    ok := std::net_tcp_close(999);
    addr := std::net_tcp_accept(999);
    std::println("send=(n)$ recv_empty=(v.size())$ close=(ok)$ accept=(addr)$");
    return 0;
}
)");
    CUPEL_CHECK(r.compiled);
    CUPEL_CHECK(r.ran);
    CUPEL_CHECK_EQ(r.output,
                   std::string{"send=-1 recv_empty=0 close=false accept=-1\n"});
}
