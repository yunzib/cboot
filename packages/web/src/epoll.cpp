// cboot.web.server — epoll 后端（Linux；非 Linux 平台为空实现）
//
// 架构（单线程 reactor + 每连接协程，与 IOCP 后端共享 cboot.web.session）：
//   epoll_wait → 就绪事件 → 唤醒连接协程（恢复者持 conn.mu，与 IOCP worker
//   的恢复纪律同款——全仓库只有一种协程恢复规则）
//   - 读侧：连接协程自驱（recv → 协议处理 → 响应冲刷），LT 模式下数据
//     未读尽由 epoll 再次上报
//   - offload：handler 经执行器投递，协程挂起并迁移到池线程（闭包经
//     keepalive 持连接强引用——请求视图与协程帧寿命由引用计数保证）；
//     执行完毕持 conn.mu 恢复协程，序列化 / 冲刷在池线程上进行
//     （非阻塞 send / epoll_ctl 从任意线程发起均安全）
//   - 写侧：非阻塞 send + EAGAIN → 挂 EPOLLOUT；写就绪由 reactor
//     持锁同步冲刷（写侧不进协程）
//   - 监听 fd 与 eventfd（停机唤醒）均注册在 epoll
//   - 500ms sweep：空闲 15s / 半包 30s / 写超时（持 conn.mu 逐连接检查）
//
// 连接寿命：engine 持 shared_ptr；offload 闭包在 handler 执行期额外持
// 强引用——挂起于执行器的连接即使被 sweep 关闭（socket 层面）也保证
// 协程帧与连接状态存活至恢复完成。挂起于读事件的协程帧随连接销毁
// 一并释放（无人会再恢复它，安全）。
//
// 说明：本文件在 Windows 上编译为空实现（epoll_create 返回空句柄，
// server::run() 会明确报错"requires Linux build"）。Linux 侧需 CI 验证。
module;

#if defined(__linux__)
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <cerrno>
#include <cstring>
#endif

module cboot.web.server;

import std;
import cboot.async;            // task / async_event / executor（连接级协程）
import cboot.web.http;
import cboot.web.routing;
import cboot.web.session;
import cboot.web.stream;        // chunk_sink（流式响应写缝）

namespace detail {

#if defined(__linux__)

namespace {

constexpr std::size_t kReadBufSize = 8192;
constexpr int kMaxEvents = 256;
constexpr auto kSweepInterval = std::chrono::milliseconds(500);
constexpr auto kIdleTimeout = std::chrono::milliseconds(15'000);
constexpr auto kRequestDeadline = std::chrono::milliseconds(30'000);

int set_nonblocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

struct conn : std::enable_shared_from_this<conn> {
    conn(int f, const router& r, std::size_t handler_timeout_ms,
         std::size_t body_limit, backend_stats st)
        : fd(f), session(r, handler_timeout_ms, body_limit), stats(st) {
        pending.reserve(512);        // 热路径零分配起步
        if (stats.active_conns) stats.active_conns->fetch_add(1);   // 建连计入（对称点见析构/close_conn）
    }
    ~conn() {
        // 未经 close_conn 的连接（终局销毁路径）在此对称递减
        if (!closing && stats.active_conns) stats.active_conns->fetch_sub(1);
    }
    int fd;
    http_session session;

    char rbuf[kReadBufSize];
    std::string pending;      // 待发送
    std::size_t sent = 0;     // pending 已发送偏移

    std::mutex mu;            // 连接级串行化（恢复者持锁，与 IOCP worker 同款）
    bool want_write = false;
    bool close_after = false;    // 响应已排入 pending，冲刷完再关
    bool closing = false;
    std::chrono::steady_clock::time_point write_started{};
    async_event read_ev;      // 读就绪 → 恢复连接协程（reactor 持锁 set）
    std::chrono::steady_clock::time_point request_start = std::chrono::steady_clock::now();
    std::chrono::steady_clock::time_point last_active = request_start;
    backend_stats stats;      // 连接计数回填（观测）

    // 连接协程：声明在最后 → 析构最先（协程帧先于连接状态释放）
    task<void> serve;
};

struct engine {
    int listen_fd = -1;
    int epfd = -1;
    int wake_fd = -1;             // eventfd：停机唤醒
    const router* routes = nullptr;
    std::atomic<bool>* stopping = nullptr;
    backend_stats stats;                    // 连接计数回填（观测）
    std::size_t shutdown_grace_ms = 30'000; // 停机排空宽限（0 = 立即关闭）
    std::chrono::steady_clock::time_point stop_time{};   // stop 时刻（排空计时锚点）
    executor* ex = nullptr;       // handler 执行器（空 = IO 线程内联）
    std::size_t max_conns = 0;      // 0 = 不限
    std::size_t handler_timeout_ms = 0;
    std::size_t send_timeout_ms = 30'000;
    std::size_t body_limit = 1024 * 1024;   // 请求体上限（0 = 不限）
    std::unordered_map<int, std::shared_ptr<conn>> conns;   // key = fd
                                                            // 共享所有权：offload 闭包在
                                                            // handler 执行期持连接强引用
};

/** @brief 关闭连接（调用方须持有 conn.mu）；active 计数在此对称递减 */
void close_conn(engine& e, conn& c) {
    if (c.closing) return;
    c.closing = true;
    if (c.fd >= 0 && e.stats.active_conns) e.stats.active_conns->fetch_sub(1);
    ::epoll_ctl(e.epfd, EPOLL_CTL_DEL, c.fd, nullptr);
    ::close(c.fd);
    c.fd = -1;
}

/** @brief 停机排空判定：stopping 后在途连接清零或宽限期到 */
bool drain_finished(const engine& e) {
    if (!e.stopping->load()) return false;
    if (e.shutdown_grace_ms == 0) return true;              // 0 = 立即关闭
    if (e.stop_time == std::chrono::steady_clock::time_point{}) return false;
    if (e.stats.active_conns && e.stats.active_conns->load() == 0) return true;
    return std::chrono::steady_clock::now() - e.stop_time
           >= std::chrono::milliseconds(e.shutdown_grace_ms);
}

void want_write(engine& e, conn& c, bool on) {
    if (c.want_write == on || c.fd < 0) return;
    c.want_write = on;
    if (on) c.write_started = std::chrono::steady_clock::now();
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLRDHUP | (on ? EPOLLOUT : 0u);
    ev.data.fd = c.fd;
    ::epoll_ctl(e.epfd, EPOLL_CTL_MOD, c.fd, &ev);
}

/** @brief 尽力刷新 pending；返回 false = 连接错误（调用方负责关闭） */
bool flush(engine& e, conn& c) {
    while (c.sent < c.pending.size()) {
        const ssize_t n = ::send(c.fd, c.pending.data() + c.sent,
                                 c.pending.size() - c.sent, MSG_NOSIGNAL);
        if (n > 0) { c.sent += std::size_t(n); continue; }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            want_write(e, c, true);
            return true;
        }
        return false;
    }
    c.pending.clear();
    c.sent = 0;
    want_write(e, c, false);
    return true;
}

/**
 * @brief 连接协程：读侧驱动
 *
 * reactor 就绪事件（持 conn.mu）恢复本协程 → 读一次 → 协议处理 →
 * 冲刷响应 → 回到读等待。LT 模式：数据未读尽时 epoll 再次上报，
 * 无需手动循环（EAGAIN 即读尽，回到事件等待）。
 *
 * offload（e.ex 非空）：handler 经 schedule 投递到执行器线程，协程
 * 挂起（reactor 释放 conn.mu 继续处理其他事件）；池线程执行完毕后持
 * conn.mu 恢复本协程——恢复纪律与 reactor 相同，冲刷 / epoll_ctl
 * 内联运行（跨线程发起均安全）。闭包经 shared_from_this 持连接强
 * 引用：handler 执行期连接寿命由引用计数保证（请求视图指向 rbuf；
 * 挂起期间无人写入 rbuf——读只发生在协程内）。恢复后协程不再访问
 * e（引擎此时可能已销毁——停机宽限超期路径）。
 */
/**
 * @brief epoll 流式写缝（P2-10）：handler 的响应块追加 pending + 尽力刷新
 *
 * 线程纪律：handler 继承恢复者的 conn.mu（reactor 恢复协程时持锁、offload
 * 路径 job 的 resume_mu 持锁），sink 不加锁。刷新失败置 closing（调用方
 * 收尾关闭）；背压 fail-loud：response_stream 在 buffered() 超水位时抛
 * 异常断开（v1 不挂起）。
 */
class conn_sink final : public web::chunk_sink {
public:
    explicit conn_sink(engine& e, conn& c) : e_(e), c_(c) {}

    void enqueue(std::string_view bytes) override {
        c_.pending.append(bytes.data(), bytes.size());
        if (!flush(e_, c_)) c_.closing = true;   // 写错误：session 收尾关闭
    }

    std::size_t buffered() const override {
        return c_.pending.size() - c_.sent;
    }

private:
    engine& e_;
    conn& c_;
};

task<void> serve_conn(engine& e, conn& c) {
    conn_sink sink(e, c);                        // 寿命随协程帧（帧随 conn 释放）
    for (;;) {
        co_await c.read_ev;
        if (c.closing) co_return;

        const ssize_t n = ::recv(c.fd, c.rbuf, sizeof c.rbuf, 0);
        if (n == 0) { close_conn(e, c); co_return; }          // 对端关闭
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;   // 虚唤醒
            close_conn(e, c);
            co_return;
        }
        c.last_active = std::chrono::steady_clock::now();

        bool close = false;
        if (e.ex) {
            http_session::offload_ctx oc{e.ex, c.shared_from_this(), &c.mu};
            close = co_await c.session.on_bytes_ex(
                oc, {c.rbuf, std::size_t(n)}, c.pending, e.stopping->load(),
                &sink);
        } else {
            close = c.session.on_bytes(
                {c.rbuf, std::size_t(n)}, c.pending, e.stopping->load(), &sink);
        }
        if (c.closing) co_return;      // offload 期间被 sweep 关闭

        if (!flush(e, c)) { close_conn(e, c); co_return; }
        if (close) {
            c.close_after = true;              // 冲刷完 pending 再关（写就绪收尾）
            if (c.pending.empty()) { close_conn(e, c); co_return; }
            co_return;
        }
    }
}

void sweep(engine& e) {
    const auto now = std::chrono::steady_clock::now();
    const bool stopping = e.stopping->load();
    for (auto it = e.conns.begin(); it != e.conns.end();) {
        conn& c = *it->second;
        bool dead = false;
        {
            std::lock_guard cl(c.mu);          // 协程可能在池线程运行
            if (c.closing) {
                dead = true;
            } else if (stopping) {
                // 停机排空：无在途请求的连接（空闲 keep-alive）立即关闭；
                // 有在途请求（含 handler 在执行器上）的保留，处理完由
                // 会话路径关闭
                if (c.pending.empty() && !c.want_write && !c.session.pending()) {
                    close_conn(e, c);
                    dead = true;
                }
            } else if (now - c.last_active > kIdleTimeout
                       || (c.session.pending()
                           && now - c.request_start > kRequestDeadline)
                       || (c.want_write && now - c.write_started
                               > std::chrono::milliseconds(e.send_timeout_ms))) {
                close_conn(e, c);
                dead = true;
            } else if (!c.session.pending()) {
                c.request_start = now;
            }
        }
        it = dead ? e.conns.erase(it) : std::next(it);
    }
}

void on_accept(engine& e) {
    while (true) {
        const int fd = ::accept4(e.listen_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) return;
            return;
        }
        // 背压：连接数超限 → 503 后断开
        if (e.max_conns != 0 && e.conns.size() >= e.max_conns) {
            static constexpr std::string_view busy =
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Type: text/plain; charset=utf-8\r\n"
                "Content-Length: 24\r\n"
                "Connection: close\r\n\r\n"
                "503 service unavailable\n";
            ::send(fd, busy.data(), busy.size(), MSG_NOSIGNAL);
            ::close(fd);
            continue;
        }
        auto c = std::make_shared<conn>(fd, *e.routes, e.handler_timeout_ms,
                                        e.body_limit, e.stats);
        epoll_event ev{};
        ev.events = EPOLLIN | EPOLLRDHUP;
        ev.data.fd = fd;
        if (::epoll_ctl(e.epfd, EPOLL_CTL_ADD, fd, &ev) != 0) {
            ::close(fd);
            continue;
        }
        if (e.stats.accepted_conns) e.stats.accepted_conns->fetch_add(1);
        conn& rc = *c;
        e.conns.emplace(fd, std::move(c));
        rc.serve = serve_conn(e, rc);      // 惰性 task：start 后挂起于读等待
        rc.serve.start();
    }
}


int create_listen(unsigned short port, unsigned short& bound) {
    const int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    if (::listen(fd, SOMAXCONN) != 0) { ::close(fd); return -1; }
    sockaddr_in actual{};
    socklen_t len = sizeof actual;
    if (::getsockname(fd, reinterpret_cast<sockaddr*>(&actual), &len) == 0)
        bound = ntohs(actual.sin_port);
    return fd;
}

} // namespace

backend_handle epoll_create(router& r, const backend_start& start) {
    auto e = std::make_unique<engine>();
    e->routes = &r;
    e->max_conns = start.max_conns;
    e->handler_timeout_ms = start.handler_timeout_ms;
    e->shutdown_grace_ms = start.shutdown_grace_ms;
    e->body_limit = start.body_limit;
    e->stats = start.stats;
    e->ex = start.offload;        // handler 执行器（空 = IO 线程内联）

    unsigned short bound = 0;
    e->listen_fd = create_listen(start.port, bound);
    if (e->listen_fd < 0) return {};

    e->epfd = ::epoll_create1(EPOLL_CLOEXEC);
    if (e->epfd < 0) { ::close(e->listen_fd); return {}; }

    epoll_event ev{};
    ev.events = EPOLLIN;
    ev.data.fd = e->listen_fd;
    if (::epoll_ctl(e->epfd, EPOLL_CTL_ADD, e->listen_fd, &ev) != 0) {
        ::close(e->epfd);
        ::close(e->listen_fd);
        return {};
    }

    e->wake_fd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (e->wake_fd >= 0) {
        epoll_event wev{};
        wev.events = EPOLLIN;
        wev.data.fd = e->wake_fd;
        ::epoll_ctl(e->epfd, EPOLL_CTL_ADD, e->wake_fd, &wev);
    }

    return {e.release(), bound};
}

int epoll_run(backend_handle h, std::atomic<bool>& stopping) {
    engine& e = *static_cast<engine*>(h.engine);
    e.stopping = &stopping;
    auto last_sweep = std::chrono::steady_clock::now();
    epoll_event events[kMaxEvents];

    // 停机排空：stopping 后不立即退出——继续驱动事件循环直到
    // 在途连接清零或宽限期到（空闲连接由 sweep 关闭）
    while (!drain_finished(e)) {
        const int n = ::epoll_wait(e.epfd, events, kMaxEvents, 200);
        for (int i = 0; i < n && !drain_finished(e); ++i) {
            const int fd = events[i].data.fd;
            const std::uint32_t evs = events[i].events;
            if (fd == e.listen_fd) { on_accept(e); continue; }
            if (fd == e.wake_fd) {
                std::uint64_t v = 0;
                (void)::read(e.wake_fd, &v, sizeof v);
                continue;
            }
            auto it = e.conns.find(fd);
            if (it == e.conns.end()) continue;
            conn& c = *it->second;
            {
                // 恢复者持锁纪律：set() 同步恢复协程，协程内联运行
                // 时不重复加 conn 锁（调用方已持有）
                std::lock_guard cl(c.mu);
                if (evs & (EPOLLERR | EPOLLHUP)) {
                    close_conn(e, c);
                } else {
                    if (evs & EPOLLOUT) {
                        if (!flush(e, c)) close_conn(e, c);
                        else if (c.close_after && c.pending.empty())
                            close_conn(e, c);
                    }
                    if (!c.closing && (evs & (EPOLLIN | EPOLLRDHUP)))
                        c.read_ev.set();
                }
            }
            if (c.closing) e.conns.erase(it);
        }
        const auto now = std::chrono::steady_clock::now();
        if (now - last_sweep >= kSweepInterval) {
            sweep(e);
            last_sweep = now;
        }
    }

    for (auto& [fd, c] : e.conns) {
        if (c->fd >= 0) ::close(c->fd);
        c->fd = -1;
        c->closing = true;        // 终局：通知可能挂起于执行器的协程（若在飞）
    }
    e.conns.clear();
    if (e.wake_fd >= 0) ::close(e.wake_fd);
    if (e.listen_fd >= 0) ::close(e.listen_fd);
    if (e.epfd >= 0) ::close(e.epfd);
    return 0;
}

void epoll_stop(void* p) {
    engine& e = *static_cast<engine*>(p);
    if (e.stop_time == std::chrono::steady_clock::time_point{})
        e.stop_time = std::chrono::steady_clock::now();   // 排空宽限计时锚点（幂等）
    if (e.wake_fd >= 0) {
        std::uint64_t one = 1;
        (void)::write(e.wake_fd, &one, sizeof one);
    }
    if (e.listen_fd >= 0) {
        ::epoll_ctl(e.epfd, EPOLL_CTL_DEL, e.listen_fd, nullptr);
        ::close(e.listen_fd);
        e.listen_fd = -1;
    }
}

void epoll_destroy(void* p) {
    engine& e = *static_cast<engine*>(p);
    delete &e;
}

#else  // 非 Linux：空实现（server::run() 明确报错）

backend_handle epoll_create(router&, const backend_start&) { return {}; }
int epoll_run(backend_handle, std::atomic<bool>&) { return 1; }
void epoll_stop(void*) {}
void epoll_destroy(void*) {}

#endif

} // namespace detail
