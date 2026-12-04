// cboot.web.server 实现单元 — 后端分派 / 线程后端（accept 循环 + 连接池）
// GMF 不跨单元共享：winsock 头与守卫宏在本单元重复声明（kwik src 同款纪律）
module;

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
#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else    // POSIX：线程后端为阻塞 recv + 每连接线程，头集只需 socket/inet
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

// 与接口单元全局片段同口径（GMF 不跨单元共享）：句柄 = fd，无效 = -1
using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SD_SEND = SHUT_WR;
constexpr int SD_BOTH = SHUT_RDWR;
#endif

module cboot.web.server;

import std;
import cboot.async;
import cboot.web.http;
import cboot.web.routing;
import cboot.web.session;      // 传输无关会话（IOCP 后端共用）
import cboot.web.stream;        // chunk_sink（流式响应写缝）

namespace {

constexpr std::size_t max_workers = 16;
constexpr int idle_timeout_ms = 15'000;               // keep-alive 空闲上限
constexpr std::size_t request_deadline_ms = 30'000;    // 单请求读入时限（slowloris）
// POSIX 对已关闭对端写入默认触发 SIGPIPE（进程终止）；MSG_NOSIGNAL 让它
// 退化为 EPIPE 返回值，与 winsock 的 send 语义一致
#if defined(_WIN32)
constexpr int kSendFlags = 0;
#else
constexpr int kSendFlags = MSG_NOSIGNAL;
#endif

/**
 * @brief 设置 socket 超时（毫秒）
 *
 * Windows 的 SO_RCVTIMEO/SO_SNDTIMEO 取 DWORD 毫秒；POSIX 取 timeval。
 * 不封装就直接传整数会被内核按 timeval 解读（超时值错乱）。
 */
void set_socket_timeout(SOCKET s, int optname, std::size_t ms) {
#if defined(_WIN32)
    DWORD v = static_cast<DWORD>(ms);
    ::setsockopt(s, SOL_SOCKET, optname,
                 reinterpret_cast<const char*>(&v), sizeof v);
#else
    timeval tv{static_cast<time_t>(ms / 1000),
               static_cast<suseconds_t>((ms % 1000) * 1000)};
    ::setsockopt(s, SOL_SOCKET, optname, &tv, sizeof tv);
#endif
}

void send_all(SOCKET s, std::string_view data) {
    std::size_t sent = 0;
    while (sent < data.size()) {
        const auto n = ::send(s, data.data() + sent,
                              int(data.size() - sent), kSendFlags);
        if (n <= 0) return;
        sent += std::size_t(n);
    }
}

/**
 * @brief threads 后端流式写缝（P2-10）：每连接独占线程，enqueue 直接阻塞发送
 *
 * 阻塞写即天然背压（SO_SNDTIMEO 超时返回，buffered 恒 0 → 水位判定恒
 * 通过）；worker 独占连接，无需加锁。
 */
class socket_sink final : public web::chunk_sink {
public:
    explicit socket_sink(SOCKET s) : s_(s) {}

    void enqueue(std::string_view bytes) override {
        send_all(s_, bytes);               // 阻塞写（慢客户端由写超时兜底）
    }

    std::size_t buffered() const override { return 0; }

private:
    SOCKET s_;
};

} // namespace

int server::run() {
    // ── 引擎后端（iocp/epoll）：查表分发 ──
    if (io_ != server_io::threads) {
        const detail::backend_ops* ops = detail::backend_for(io_);
        if (!ops)
            throw std::runtime_error("cboot.web: unknown io backend");
        // handler 执行器（IO 线程与业务执行分离；0 = 内联旧行为，线程后
        // 端每连接独立线程天然隔离不经此路径）
        if (offload_workers_ != 0)
            offload_ = std::make_unique<executor>(offload_workers_);
        detail::backend_start start;
        start.port = port_;
        start.workers = worker_count_;
        start.max_conns = max_conns_;
        start.handler_timeout_ms = handler_timeout_ms_;
        start.shutdown_grace_ms = shutdown_grace_ms_;
        start.body_limit = body_limit_;
        start.stats = {&active_conns_, &accepted_conns_};
        start.offload = offload_.get();       // 空 = 引擎内联 dispatch
        detail::backend_handle h = ops->create(router_, start);
        if (!h.engine) {
            if (io_ == server_io::epoll)
                throw std::runtime_error(
                    "cboot.web: epoll backend unavailable (requires Linux build)");
            throw std::runtime_error("cboot.web: iocp init failed");
        }
        bound_port_ = h.port;
        backend_engine_ = h.engine;   // 生命周期至析构（stop 需能触达）
        return ops->run(h, stopping_);
    }

    // ── 线程后端：阻塞 recv + 连接线程池 ──
    listen_sock_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listen_sock_ == INVALID_SOCKET)
        throw std::runtime_error("cboot.web: socket() failed");

    int reuse = 1;    // winsock 的 BOOL 也是 int，两平台同写
    ::setsockopt(listen_sock_, SOL_SOCKET, SO_REUSEADDR,
                 reinterpret_cast<const char*>(&reuse), sizeof reuse);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port_);
    if (::bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
        throw std::runtime_error("cboot.web: bind() failed (port in use?)");
    if (::listen(listen_sock_, 64) != 0)
        throw std::runtime_error("cboot.web: listen() failed");

    // 实际端口（port_=0 时由系统分配）
    {
        sockaddr_in actual{};
#if defined(_WIN32)
        int len = sizeof actual;
#else
        socklen_t len = sizeof actual;
#endif
        if (::getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&actual), &len) == 0)
            bound_port_ = ntohs(actual.sin_port);
    }

    // 启动连接线程池（0 = hardware_concurrency，1..max_workers）
    std::size_t n = worker_count_;
    if (n == 0) n = std::max<std::size_t>(1, std::thread::hardware_concurrency());
    n = std::min(n, max_workers);
    pool_.reserve(n);
    for (std::size_t i = 0; i < n; ++i)
        pool_.emplace_back([this] { worker_loop(); });

    // select 超时轮询：WinSock 跨线程 closesocket 不能可靠唤醒阻塞 accept，
    // 以 100ms 超时让 stopping_ 标志成为唯一且确定的退出通道
    while (!stopping_.load()) {
        SOCKET ls = listen_sock_.load();
        if (ls == INVALID_SOCKET) break;

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(ls, &rfds);
        timeval tv{0, 100'000};    // 100ms
        // nfds 在 winsock 中忽略、POSIX 中必须是最大 fd + 1；统一传 ls+1 两平台都对
        int sel = ::select(int(ls) + 1, &rfds, nullptr, nullptr, &tv);
        if (stopping_.load()) break;
        if (sel <= 0) continue;    // 超时 / 错误 → 回到标志检查

        SOCKET c = ::accept(ls, nullptr, nullptr);
        if (c == INVALID_SOCKET) continue;

        // 背压：超过连接上限 → 503 后断开（快速失败，不排入队列）
        if (max_conns_ != 0 && active_conns_.load() >= max_conns_) {
            static constexpr std::string_view busy =
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain; charset=utf-8\r\n"
                "Content-Length: 24\r\n"
                "Connection: close\r\n\r\n"
                "503 service unavailable\n";
            ::send(c, busy.data(), int(busy.size()), kSendFlags);
            detail::net_shutdown_send(c);
            detail::net_close_socket(c);
            continue;
        }

        active_conns_.fetch_add(1);
        accepted_conns_.fetch_add(1);
        {
            std::lock_guard lk(pool_mu_);
            pool_conns_.push_back(c);
        }
        pool_cv_.notify_one();
    }

    shutdown_workers();    // 排空队列并 join（未 stop 的正常返回同样收敛）
    return 0;
}

void server::worker_loop() {
    while (true) {
        SOCKET c = INVALID_SOCKET;
        {
            std::unique_lock lk(pool_mu_);
            pool_cv_.wait(lk, [this] { return pool_stop_ || !pool_conns_.empty(); });
            if (pool_conns_.empty()) {
                if (pool_stop_) return;
                continue;
            }
            c = pool_conns_.front();
            pool_conns_.pop_front();
        }
        handle_client(c);
    }
}

void server::shutdown_workers() {
    {
        std::lock_guard lk(pool_mu_);
        pool_stop_ = true;
    }
    pool_cv_.notify_all();
    for (auto& t : pool_) {
        if (t.joinable()) t.join();    // 工作线程会排空剩余连接后退出
    }
    pool_.clear();
}

/**
 * @brief 停机提速（线程后端）：把空闲 keep-alive 连接的 recv 等待
 *        从 15s 缩到 200ms——不 shutdown 在途连接（响应照常发送），
 *        仅让阻塞中的 recv 尽快返回、由循环顶的 stopping 检查收尾。
 */
void server::accelerate_idle_workers() {
    std::lock_guard lk(socks_mu_);
    for (SOCKET s : live_socks_)
        set_socket_timeout(s, SO_RCVTIMEO, 200);
}

void server::handle_client(SOCKET c) {
    // 背压计数：连接从 accept 计入，处理结束（任意返回路径）递减
    struct active_guard {
        std::atomic<std::size_t>& n;
        ~active_guard() { n.fetch_sub(1); }
    } guard{active_conns_};

    // 活跃连接登记：stop() 借此缩短空闲 recv 等待（不 shutdown 在途连接）
    {
        std::lock_guard lk(socks_mu_);
        live_socks_.insert(c);
    }
    struct socks_guard {
        server& s;
        SOCKET sock;
        ~socks_guard() {
            std::lock_guard lk(s.socks_mu_);
            s.live_socks_.erase(sock);
        }
    } sguard{*this, c};

    // 空闲连接上限 15s（keep-alive）——防止连接永久占住 worker
    set_socket_timeout(c, SO_RCVTIMEO, idle_timeout_ms);
    // 写超时（慢客户端不读 → send 失败 → 断开）
    set_socket_timeout(c, SO_SNDTIMEO, send_timeout_ms_);

    http_session session(router_, handler_timeout_ms_, body_limit_);
    std::string out;
    std::string buf(8192, '\0');
    socket_sink sink(c);                   // 流式写缝（阻塞发送 = 背压）
    auto request_start = std::chrono::steady_clock::now();

    while (true) {
        if (stopping_.load()) {    // 停机：空闲/已收尾连接立即关闭（响应已在上一轮发出）
            detail::net_shutdown_send(c);
            detail::net_close_socket(c);
            return;
        }
        const int n = ::recv(c, buf.data(), int(buf.size()), 0);
        if (n <= 0) { detail::net_close_socket(c); return; }    // 超时/对端关闭/错误

        const bool close = session.on_bytes({buf.data(), std::size_t(n)}, out,
                                            stopping_.load(), &sink);
        if (!out.empty()) {
            send_all(c, out);
            out.clear();
        }
        if (close) {
            detail::net_shutdown_send(c);    // 半关闭：让对端读完响应
            detail::net_close_socket(c);
            return;
        }

        // 半包超时（slowloris）：有残留字节且超过读入时限 → 400 断连
        const auto now = std::chrono::steady_clock::now();
        if (session.pending()) {
            if (now - request_start > std::chrono::milliseconds(request_deadline_ms)) {
                std::string err;
                http_append_response(err, http_make_error(400, "400 request timeout"),
                                     false);
                send_all(c, err);
                detail::net_close_socket(c);
                return;
            }
        } else {
            request_start = now;    // 请求边界重置时限
        }
    }
}

// ═══ 后端函数表与平台启动缝（实现） ═══
// 统一口径见 server.cppm detail 注释：只统一入口级调用，
// 后端内部模型（IOCP 完成 / epoll 就绪）保持自洽。
namespace detail {

const backend_ops* backend_for(server_io io) {
#if defined(_WIN32)
    static const backend_ops iocp_ops{
        &iocp_create, &iocp_run, &iocp_stop, &iocp_destroy,
    };
    if (io == server_io::iocp) return &iocp_ops;
#endif
    // epoll：Linux 真实现 / 非 Linux 空实现（create 返回空句柄 → run() 明确报错）
    static const backend_ops epoll_ops{
        &epoll_create, &epoll_run, &epoll_stop, &epoll_destroy,
    };
    if (io == server_io::epoll) return &epoll_ops;
    return nullptr;
}

// 平台启动缝：winsock 生命周期收口在实现单元；POSIX 为显式空操作
void net_startup() {
#if defined(_WIN32)
    WSADATA d;
    if (WSAStartup(MAKEWORD(2, 2), &d) != 0)
        throw std::runtime_error("cboot.web: WSAStartup failed");
#endif
}

void net_teardown() {
#if defined(_WIN32)
    WSACleanup();
#endif
}

void net_close_socket(SOCKET s) {
#if defined(_WIN32)
    ::closesocket(s);
#else
    ::close(s);
#endif
}

void net_shutdown_both(SOCKET s) {
#if defined(_WIN32)
    ::shutdown(s, SD_BOTH);
#else
    ::shutdown(s, SHUT_RDWR);
#endif
}

void net_shutdown_send(SOCKET s) {
#if defined(_WIN32)
    ::shutdown(s, SD_SEND);
#else
    ::shutdown(s, SHUT_WR);    // 半关闭写方向：对端仍能读到已入队响应
#endif
}

} // namespace detail
