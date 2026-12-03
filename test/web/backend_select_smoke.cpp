// 后端选择冒烟：选择本平台不支持的引擎后端必须明确报错
//   Windows：epoll 空实现 → "epoll backend unavailable (requires Linux build)"
//   Linux  ：iocp 未编译 → "unknown io backend"
// 反方向（Windows 用 iocp / Linux 用 epoll）由各 _iocp/_epoll 变体真跑覆盖。
import cboot.web.server;
import std;

int main() {
#if defined(_WIN32)
    server s(0, 1, server_io::epoll);
    bool threw = false;
    try {
        (void)s.run();
    } catch (const std::runtime_error& e) {
        threw = std::string_view(e.what()).find("epoll") != std::string_view::npos;
    }
    if (!threw) return 1;
    std::println("BACKEND SELECT SMOKE: PASS (epoll unsupported on Windows)");
#else
    server s(0, 1, server_io::iocp);
    bool threw = false;
    try {
        (void)s.run();
    } catch (const std::runtime_error& e) {
        threw = std::string_view(e.what()).find("unknown io backend")
                != std::string_view::npos;
    }
    if (!threw) return 1;
    std::println("BACKEND SELECT SMOKE: PASS (iocp unsupported on Linux)");
#endif
    return 0;
}
