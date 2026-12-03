// 停机排空 + 连接观测冒烟：
//   1. 请求完成后 accepted_connections() 计数正确、空闲时 active_connections() == 0
//   2. 在途请求处理中 active_connections() >= 1
//   3. stop() 后在途请求仍收到完整 200 响应（排空，不被掐断）
// 构建时注入 CBOOT_TEST_IO=1 切换 IOCP 后端
// GCC16 模块边界守卫
#define _GLIBCXX_INCLUDE_NEXT_C_HEADERS 1
#define _MM_MALLOC_H_INCLUDED
#define _X86INTRIN_H_INCLUDED
#define _IMMINTRIN_H_INCLUDED
#define _XMMINTRIN_H_INCLUDED
#define _EMMINTRIN_H_INCLUDED
#define _PMMINTRIN_H_INCLUDED
#define _MMINTRIN_H_INCLUDED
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
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        return Response::text("slow");
    }
    [[=Get{"/fast"}]]
    Response fast() { return Response::text("fast"); }
};

SOCKET connect_to(unsigned short port) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    DWORD tmo = 5000;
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

int main() {
    server_config cfg{.port = 0, .workers = 2};
    cfg.io = CBOOT_TEST_IO ? server_io::iocp : server_io::threads;
    cfg.shutdown_grace_ms = 5'000;    // 排空宽限 5s（覆盖慢请求 300ms 绰绰有余）

    server srv(cfg);
    SlowApi api;
    srv.mount(api);
    std::jthread t([&] { (void)srv.run(); });

    for (int i = 0; i < 200 && srv.port() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const unsigned short port = srv.port();
    if (port == 0) { srv.stop(); return 100; }

    // ── 1：请求完成 → accepted 计数、空闲时 active 归零 ──
    {
        SOCKET s = connect_to(port);
        std::string req = "GET /fast HTTP/1.1\r\nHost: t\r\n\r\n";
        ::send(s, req.data(), int(req.size()), 0);
        char buf[1024];
        const int n = ::recv(s, buf, sizeof buf, 0);
        ::closesocket(s);
        if (n <= 0) { srv.stop(); return 1; }
    }
    // 等连接完全关闭（异步 sweeper/计数回填）
    for (int i = 0; i < 50 && srv.active_connections() != 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (srv.active_connections() != 0) { srv.stop(); return 2; }
    if (srv.accepted_connections() < 1) { srv.stop(); return 3; }

    // ── 2/3：在途请求 → active >= 1；stop() 排空后响应仍完整送达 ──
    {
        SOCKET s = connect_to(port);
        std::string req = "GET /slow HTTP/1.1\r\nHost: t\r\n\r\n";
        ::send(s, req.data(), int(req.size()), 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(80));   // handler 进入执行

        if (srv.active_connections() < 1) { ::closesocket(s); srv.stop(); return 4; }

        srv.stop();                       // 排空开始（handler 尚在执行）
        t.join();                         // run 返回 = 排空完成

        char buf[1024];
        const int n = ::recv(s, buf, sizeof buf, 0);
        ::closesocket(s);
        if (n <= 0) return 5;             // 被掐断 → 排空失败
        const std::string_view resp(buf, std::size_t(n));
        if (!resp.starts_with("HTTP/1.1 200")) return 6;
    }

    std::println("DRAIN SMOKE: PASS");
    return 0;
}
