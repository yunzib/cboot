// handler offload 冒烟（执行器隔离验证）：
//   1. 慢 handler（1s）执行期间，另一连接的快请求毫秒级返回
//      ——IO 线程不被业务执行占用（旧行为下会排队等满 1s）
//   2. 慢请求最终收到完整 200
//   3. 慢 handler 在飞时 offload_inflight() >= 1（观测缝）
//   4. offload_workers = 0（内联模式）回归：请求正常
// 构建时注入 CBOOT_TEST_IO=1 切换 IOCP 后端（offload 仅引擎后端生效）
// GCC16 模块边界守卫
#define _GLIBCXX_INCLUDE_NEXT_C_HEADERS 1
#define _MM_MALLOC_H_INCLUDED
#define _X86INTRIN_H_INCLUDED
#define _IMMINTRIN_H_INCLUDED
#define _XMMINTRIN_H_INCLUDED
#define _EMMINTRIN_H_INCLUDED
#define _PMMINTRIN_H_INCLUDED
#define _PMMINTRIN_H_INCLUDED
#define _CPUID_H_INCLUDED

#include <winsock2.h>
#include <ws2tcpip.h>

import cboot.web.http;
import cboot.web.server;
import std;

#ifndef CBOOT_TEST_IO
#define CBOOT_TEST_IO 0
#endif

struct SlowApi {
    [[=Get{"/slow"}]]
    Response slow() {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        return Response::text("slow");
    }
    [[=Get{"/fast"}]]
    Response fast() { return Response::text("fast"); }
};

SOCKET connect_to(unsigned short port) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD tmo = 8000;
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&tmo), sizeof tmo);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::closesocket(s);
        return INVALID_SOCKET;
    }
    return s;
}

bool send_req(SOCKET s, std::string_view path) {
    std::string req = "GET ";
    req += path;
    req += " HTTP/1.1\r\nHost: t\r\n\r\n";
    return ::send(s, req.data(), int(req.size()), 0) == int(req.size());
}

// 收完整响应（Content-Length 短读拼接）
bool recv_response(SOCKET s, std::string& out) {
    char buf[2048];
    std::size_t body_at = std::string::npos, body_len = 0;
    out.clear();
    for (;;) {
        const int n = ::recv(s, buf, sizeof buf, 0);
        if (n <= 0) return false;
        out.append(buf, std::size_t(n));
        if (body_at == std::string::npos) {
            const auto he = out.find("\r\n\r\n");
            if (he == std::string::npos) continue;
            body_at = he + 4;
            const auto cl = out.find("Content-Length:");
            if (cl != std::string::npos)
                body_len = std::stoul(out.substr(cl + 15,
                                                 out.find("\r\n", cl) - cl - 15));
        }
        if (body_at != std::string::npos && out.size() - body_at >= body_len)
            return true;
    }
}

int main() {
    // 隔离验收（段 1–3）仅对引擎后端有意义：threads 后端为线程池模型，
    // 慢 handler 占用池线程属既有行为（部署答案 = 扩 workers），不做 offload
    constexpr bool kEngine = CBOOT_TEST_IO != 0;

    server_config cfg{.port = 0, .workers = 1};   // 单 IO worker：隔离效果最严苛
    cfg.io = CBOOT_TEST_IO ? server_io::iocp : server_io::threads;
    cfg.offload_workers = CBOOT_TEST_IO ? 2 : 0;  // threads 后端恒内联
    cfg.shutdown_grace_ms = 5'000;

    server srv(cfg);
    SlowApi api;
    srv.mount(api);
    std::jthread t([&] { (void)srv.run(); });

    for (int i = 0; i < 200 && srv.port() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const unsigned short port = srv.port();
    if (port == 0) { srv.stop(); return 100; }

    // ── 1/2/3：慢 handler 在飞时的隔离（仅引擎后端）──
    if constexpr (kEngine) {
        SOCKET slow_sock = connect_to(port);
        if (!send_req(slow_sock, "/slow")) { srv.stop(); return 1; }
        std::this_thread::sleep_for(std::chrono::milliseconds(80));  // handler 进入执行

        if (srv.offload_inflight() < 1) {
            ::closesocket(slow_sock); srv.stop(); return 2;          // 观测缝失效
        }

        // 并发快请求：旧模型下单 worker 被慢 handler 占死 → 等满 ~1s
        SOCKET fast_sock = connect_to(port);
        send_req(fast_sock, "/fast");
        const auto t0 = std::chrono::steady_clock::now();
        std::string resp;
        const bool ok = recv_response(fast_sock, resp);
        const auto fast_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - t0).count();
        ::closesocket(fast_sock);
        if (!ok) { ::closesocket(slow_sock); srv.stop(); return 3; }
        if (!resp.starts_with("HTTP/1.1 200")) { ::closesocket(slow_sock); srv.stop(); return 4; }
        if (fast_ms > 300) {    // 阈值 300ms：真实值应为毫秒级（留调度裕量）
            std::println("OFFLOAD SMOKE: fast blocked {} ms", fast_ms);
            ::closesocket(slow_sock); srv.stop(); return 5;
        }

        std::string slow_resp;
        const bool sok = recv_response(slow_sock, slow_resp);
        ::closesocket(slow_sock);
        if (!sok || !slow_resp.starts_with("HTTP/1.1 200")) { srv.stop(); return 6; }
    } else {
        // threads 后端：基础请求回归（新 session/server 代码下行为不变）
        SOCKET s = connect_to(port);
        send_req(s, "/fast");
        std::string resp;
        const bool ok = recv_response(s, resp);
        ::closesocket(s);
        if (!ok || !resp.starts_with("HTTP/1.1 200")) { srv.stop(); return 9; }
        if (srv.offload_enabled()) { srv.stop(); return 10; }   // threads 恒内联
    }

    // ── 4：内联模式（offload_workers=0）回归 ──
    {
        server_config cfg2{.port = 0, .workers = 1};
        cfg2.io = CBOOT_TEST_IO ? server_io::iocp : server_io::threads;
        cfg2.offload_workers = 0;                 // 0 = 内联（旧行为）
        server srv2(cfg2);
        srv2.mount(api);
        std::jthread t2([&] { (void)srv2.run(); });
        for (int i = 0; i < 200 && srv2.port() == 0; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (srv2.port() == 0) { srv2.stop(); return 101; }
        SOCKET s = connect_to(srv2.port());
        send_req(s, "/fast");
        std::string resp;
        const bool ok = recv_response(s, resp);
        ::closesocket(s);
        srv2.stop();
        t2.join();
        if (!ok || !resp.starts_with("HTTP/1.1 200")) return 7;
        if (CBOOT_TEST_IO && srv2.offload_enabled()) return 8;      // 0 应关闭执行器
    }

    srv.stop();
    t.join();
    std::println("OFFLOAD SMOKE: PASS");
    return 0;
}
