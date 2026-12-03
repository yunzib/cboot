/**
 * @file test_socket.h
 * @brief 回环测试客户端的跨平台 socket 兼容层
 *
 * 测试代码在 Windows 上依赖 winsock2：其文本链（winsock2→stdlib.h→intrin）
 * 与 import std 的同名声明冲突，需要 kwik-ui 同款模块边界守卫；Linux 上
 * 改用 POSIX socket。本头把差异收敛为四点：
 *   - SOCKET / INVALID_SOCKET / closesocket 在 POSIX 映射为 int / -1 / close；
 *   - 读超时统一走 set_recv_timeout()：Windows 传 DWORD 毫秒，POSIX 需要
 *     timeval（直接传整数会被内核拒绝）；
 *   - POSIX 启动时忽略 SIGPIPE：服务端提前关闭时 send 返回 EPIPE，
 *     否则测试进程会被默认信号处置直接杀掉（Windows 无此概念）；
 *   - Windows 主动 WSAStartup，保证只起客户端的用例（bench 客户端模式）
 *     不依赖 server 构造器的隐式平台启动。
 *
 * 只覆盖测试用到的阻塞 connect/send/recv 与读超时/错误码查询，
 * 不做通用网络抽象；生产代码的平台缝在 cboot.web.server 实现单元内。
 */
#pragma once

#if defined(_WIN32)
// GCC16 模块边界守卫（kwik-ui 同款）：C 头直取纯 C 版本 + 预置 intrin guard
#define _GLIBCXX_INCLUDE_NEXT_C_HEADERS 1
#define _MM_MALLOC_H_INCLUDED
#define _X86INTRIN_H_INCLUDED
#define _IMMINTRIN_H_INCLUDED
#define _XMMINTRIN_H_INCLUDED
#define _EMMINTRIN_H_INCLUDED
#define _MMINTRIN_H_INCLUDED
#define _PMMINTRIN_H_INCLUDED
#define _CPUID_H_INCLUDED

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <csignal>
#include <cerrno>

// POSIX 没有 winsock 的类型别名：与 Windows 口径对齐（句柄 = fd，无效 = -1），
// 让测试主体代码两种平台字面一致
using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
inline int closesocket(SOCKET s) { return ::close(s); }
#endif

namespace test_socket {

/**
 * @brief 设置 socket 读超时（毫秒）
 *
 * Windows 的 SO_RCVTIMEO 取 DWORD 毫秒；POSIX 取 timeval，
 * 直接传 DWORD 会让内核按 timeval 解读（值错乱），必须分别封装。
 */
inline void set_recv_timeout(SOCKET s, int ms) {
#if defined(_WIN32)
    DWORD tmo = static_cast<DWORD>(ms);
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&tmo), sizeof tmo);
#else
    timeval tv{ms / 1000, (ms % 1000) * 1000};
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
#endif
}

/** @brief 最近一次 socket 错误码（连接失败诊断用） */
inline int last_error() {
#if defined(_WIN32)
    return ::WSAGetLastError();
#else
    return errno;
#endif
}

/**
 * @brief 进程级初始化（头文件内联单例，main 之前执行）
 *
 * POSIX：忽略 SIGPIPE——用例会主动制造"服务端已关闭"的写入，
 * 默认处置会终止进程，必须忽略后由 send 返回错误码。
 * Windows：主动 WSAStartup，客户端模式不依赖 server 构造副作用。
 */
struct init_t {
    init_t() {
#if defined(_WIN32)
        WSADATA d;
        (void)::WSAStartup(MAKEWORD(2, 2), &d);
#else
        ::signal(SIGPIPE, SIG_IGN);
#endif
    }
#if defined(_WIN32)
    ~init_t() { ::WSACleanup(); }
#endif
};

inline init_t init;    // 每个测试 TU 一个实例；静态初始化先于 main

} // namespace test_socket
