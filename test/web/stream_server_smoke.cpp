// 流式响应服务器级冒烟（P2-10，真实 socket）：
//   1. SSE 路由：响应头 Transfer-Encoding: chunked + text/event-stream，
//      5 个事件分块到达，终止块 0\r\n\r\n 收尾
//   2. 客户端边收边读（增量语义）：首事件到达时响应头已可见
//   3. Connection: close → 服务端发完终止块后半关闭
// 构建时注入 CBOOT_TEST_IO=1 切换平台引擎后端（默认 threads）
#include "test_socket.h"

import cboot.web.http;
import cboot.web.server;
import cboot.web.stream;     // web::response_stream（流式写入器）
import std;

#ifndef CBOOT_TEST_IO
#define CBOOT_TEST_IO 0        // 0 = threads 后端；1 = 平台引擎后端（构建时注入）
#endif

constexpr server_io kEngineIo =
#if defined(_WIN32)
    server_io::iocp;
#else
    server_io::epoll;
#endif

struct StreamApi {
    /** @brief SSE：5 个事件（每事件间让出一次，模拟事件驱动节奏） */
    [[=Get{"/events"}]]
    Response events(web::response_stream& out) {
        out.set_content_type("text/event-stream");
        for (int i = 0; i < 5; ++i) {
            out.write_event("tick-" + std::to_string(i));
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return Response::text("");
    }
};

SOCKET connect_to(unsigned short port) {
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    test_socket::set_recv_timeout(s, 8000);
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
    server_config cfg{.port = 0, .workers = 1};
    cfg.io = CBOOT_TEST_IO ? kEngineIo : server_io::threads;
    server srv(cfg);
    StreamApi api;
    srv.mount(api);
    std::jthread t([&] { (void)srv.run(); });
    for (int i = 0; i < 200 && srv.port() == 0; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const unsigned short port = srv.port();
    if (port == 0) { srv.stop(); return 100; }

    SOCKET s = connect_to(port);
    if (s == INVALID_SOCKET) { srv.stop(); return 1; }
    const std::string req =
        "GET /events HTTP/1.1\r\nHost: t\r\nConnection: close\r\n\r\n";
    if (::send(s, req.data(), int(req.size()), 0) != int(req.size())) {
        ::closesocket(s); srv.stop(); return 2;
    }

    // 收到终止块或对端关闭为止（close 请求 → 服务端半关闭，EOF 亦为正常收尾）
    std::string resp;
    char buf[2048];
    long first_ms = -1;                             // 首包数据到达时刻
    const auto t0 = std::chrono::steady_clock::now();
    for (;;) {
        const int n = ::recv(s, buf, sizeof buf, 0);
        if (n <= 0) break;
        if (first_ms < 0) {
            first_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
        }
        resp.append(buf, std::size_t(n));
        if (resp.ends_with("0\r\n\r\n")) break;
    }
    ::closesocket(s);
    const long total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - t0).count();

    // ── 断言 ──
    if (!resp.contains("HTTP/1.1 200")) { srv.stop(); return 4; }
    if (!resp.contains("Transfer-Encoding: chunked")) { srv.stop(); return 5; }
    if (!resp.contains("Content-Type: text/event-stream")) { srv.stop(); return 6; }
    if (!resp.contains("Connection: close")) { srv.stop(); return 7; }
    for (int i = 0; i < 5; ++i)
        if (!resp.contains("data: tick-" + std::to_string(i))) { srv.stop(); return 8; }
    if (!resp.ends_with("0\r\n\r\n")) { srv.stop(); return 9; }
    // 增量语义：首包到达 < 总耗时一半（5 事件 × 20ms ≈ 100ms+；若整包
    // 缓冲则首包 = 末包，二者相等）。比例式断言对启动延迟/定时器粒度鲁棒。
    std::println("first={}ms total={}ms", first_ms, total_ms);
    if (first_ms < 0 || first_ms * 2 >= total_ms) { srv.stop(); return 10; }

    srv.stop();
    t.join();
    std::println("STREAM SERVER SMOKE: PASS");
    return 0;
}
