module;

// GCC16 模块边界守卫（kwik-ui 同款，仅 Windows）：windows.h→stdlib.h→mm_malloc
// →xmmintrin 文本链与 import std 的同名声明产生语言链接冲突——C 标准头直取
// mingw 纯 C 版本 + 预置 intrin guard（声明仍由 import std 提供，用户代码无感）
// Linux 走 POSIX 头，无该冲突；两平台在全局片段内统一 SOCKET/SD_* 口径。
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
#else
// POSIX：把句柄口径对齐 winsock（int / -1 / SD_*），实现单元复用同一套
// 调用写法；SOCKET 不是标准 POSIX 名称，这里在模块全局片段内定义，
// 仅接口单元自身语义使用（导出类只把它用于私有成员，import 方无需可见）。
#include <sys/socket.h>
#include <netinet/in.h>
#include <unistd.h>

using SOCKET = int;
inline constexpr SOCKET INVALID_SOCKET = -1;
constexpr int SD_SEND = SHUT_WR;    // shutdown 半关闭（与 winsock 同名，语义一致）
constexpr int SD_BOTH = SHUT_RDWR;
#endif

export module cboot.web.server;

import std;
import cboot.async;
import cboot.web.http;
import cboot.web.middleware;
import cboot.web.routing;

/** @brief 网络后端选择（平台/场景） */
export enum class server_io {
    threads,   // 阻塞 recv + 连接线程池（跨平台，连接数百级）
    iocp,      // 完成端口（Windows，连接万级）
    epoll,     // 就绪事件（Linux；Windows 上选择会明确报错）
};

/**
 * @brief 传输后端统一缝：句柄 + 四操作函数表
 *
 * 统一范围仅入口级调用（引擎创建/运行/停机/销毁）——后端内部实现
 * （IOCP 完成模型 / epoll 就绪模型）保持自洽，不做模型归一。
 * 分发只发生在 run/stop/析构，不在热路径——函数表零性能影响。
 */
namespace detail {
    struct backend_handle {
        void* engine = nullptr;
        unsigned short port = 0;
    };

    /** @brief 观测缝：server 持有的原子计数，引擎经 backend_start 注入回填 */
    struct backend_stats {
        std::atomic<std::size_t>* active_conns = nullptr;    // 未关闭连接数
        std::atomic<std::size_t>* accepted_conns = nullptr;  // 累计接受连接数
    };

    /** @brief 引擎启动参数（聚合：避免位置参数膨胀） */
    struct backend_start {
        unsigned short port = 0;
        std::size_t workers = 0;              // 0 = hardware_concurrency
        std::size_t max_conns = 0;            // 0 = 不限
        std::size_t handler_timeout_ms = 0;   // 0 = 不限
        std::size_t shutdown_grace_ms = 30'000; // 停机排空宽限（0 = 立即关闭）
        std::size_t body_limit = 1024 * 1024;   // 请求体上限（0 = 不限）
        backend_stats stats{};                // 连接计数回填（观测缝）
        executor* offload = nullptr;   // handler 执行器（空 = IO 线程内联）
    };

    struct backend_ops {
        backend_handle (*create)(router& r, const backend_start& start);
        int  (*run)(backend_handle h, std::atomic<bool>& stopping);
        void (*stop)(void* engine);
        void (*destroy)(void* engine);
    };

    // 引擎实现（src/web/iocp.cpp / src/web/epoll.cpp）
    // epoll 非 Linux 平台为空实现（create 返回空句柄 → run() 明确报错）
    backend_handle iocp_create(router& r, const backend_start& start);
    int  iocp_run(backend_handle h, std::atomic<bool>& stopping);
    void iocp_stop(void* engine);
    void iocp_destroy(void* engine);
    backend_handle epoll_create(router& r, const backend_start& start);
    int  epoll_run(backend_handle h, std::atomic<bool>& stopping);
    void epoll_stop(void* engine);
    void epoll_destroy(void* engine);

    /** @brief 查表分发：threads 后端不经此表（server.cpp 内嵌实现） */
    const backend_ops* backend_for(server_io io);

    // 平台启动缝：winsock/POSIX 生命周期收进 helper——server 类不裸露平台细节
    // 实现于 src/server.cpp（Windows: WSAStartup/closesocket；POSIX: 空操作/close）
    void net_startup();               // Windows: WSAStartup；POSIX: 空操作
    void net_teardown();              // Windows: WSACleanup；POSIX: 空操作
    void net_close_socket(SOCKET s);  // Windows: closesocket；POSIX: close
    void net_shutdown_both(SOCKET s); // Windows: SD_BOTH；POSIX: SHUT_RDWR
    void net_shutdown_send(SOCKET s); // Windows: SD_SEND；POSIX: SHUT_WR
} // namespace detail

/** @brief 服务器配置（可扩展；避免位置参数膨胀） */
export struct server_config {
    unsigned short port = 8080;
    std::size_t workers = 0;            // 0 = hardware_concurrency
    server_io io = server_io::threads;
    std::size_t max_connections = 0;    // 0 = 不限；超出 → 503 后断开
    std::size_t handler_timeout_ms = 0; // 0 = 不限；handler 超预算 → 504（SLA，不可抢占）
    std::size_t send_timeout_ms = 30'000; // 写超时（慢客户端）→ 断开
    std::size_t shutdown_grace_ms = 30'000; // 停机排空宽限：等在途请求完成（0 = 立即关闭）
    std::size_t body_limit = 1024 * 1024;   // 请求体上限（字节；0 = 不限）→ 413
    // handler 执行器线程数：0 = 关闭 offload（IO 线程内联 dispatch，缺省）；
    // N = 固定池。仅 iocp/epoll 后端生效——threads 后端每连接独立线程，
    // 天然隔离，恒为内联。
    // 缺省内联是吞吐取舍的实测结论：offload 每请求增加一次跨线程投递
    // 与协程迁移，高频流水线吞吐实测下降约 40%（见 docs/性能测试.md）；
    // 存在慢 handler（阻塞 DB / RPC）的服务应显式开启，建议 = server.workers
    // （缺省即硬件并发）：恢复点在池线程，handler 之后的解析/序列化/写也在
    // 池上执行，池小于 workers 时池即吞吐上限。
    std::size_t offload_workers = 0;
};

/**
 * @brief 嵌入式 HTTP 服务器
 *
 * 口径（M1.5）：
 *   - 协议层：增量解析（pipelining）/ keep-alive / 405+Allow / 413 / 超时
 *   - 后端：threads / iocp（Windows）/ epoll（Linux）
 *   - 背压：max_connections 超限 → 503（线程/IOCP/epoll 后端一致）
 *   - 连接先入队/完成通知驱动；workers=0 → hardware_concurrency
 *   - port=0 → 系统分配（实际端口经 port() 读取）
 */
export class server {
public:
    explicit server(server_config cfg)
        : port_(cfg.port), worker_count_(cfg.workers), io_(cfg.io),
          max_conns_(cfg.max_connections),
          handler_timeout_ms_(cfg.handler_timeout_ms),
          send_timeout_ms_(cfg.send_timeout_ms),
          shutdown_grace_ms_(cfg.shutdown_grace_ms),
          body_limit_(cfg.body_limit),
          offload_workers_(cfg.offload_workers) {
        detail::net_startup();    // 平台启动缝（Windows: WSAStartup）
        net_started_ = true;
    }
    /** @brief 兼容旧形式（port, workers, io） */
    explicit server(unsigned short port = 8080, std::size_t workers = 0,
                    server_io io = server_io::threads)
        : server(server_config{.port = port, .workers = workers, .io = io}) {}
    ~server() {
        // 停机序列（三后端统一口径）：
        // 1) offload 排空（宽限内等在飞 handler 完毕；超期残留任务的
        //    恢复闭包持连接强引用，写发起在已关 socket 上为安全 no-op）
        // 2) 引擎销毁 → 3) 工作线程排空 join → 4) 关监听 → 5) 平台清理
        //    （执行器 join 由成员析构完成——先于 router 等后声明成员释放）
        if (offload_)
            (void)offload_->drain(std::chrono::milliseconds(shutdown_grace_ms_));
        if (backend_engine_) {
            if (const detail::backend_ops* ops = detail::backend_for(io_))
                ops->destroy(backend_engine_);
        }
        shutdown_workers();
        SOCKET s = listen_sock_.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) detail::net_close_socket(s);
        if (net_started_) detail::net_teardown();
    }
    server(const server&) = delete;
    server& operator=(const server&) = delete;

    /** @brief 挂载 bean 的路由（转 router::mount） */
    template <class T>
    void mount(T& obj) {
        router_.mount(obj);
    }

    /**
     * @brief 挂载 bean + 切面链（转 router::mount 切面版）
     *
     * 约束排除 AspectRegistry：mount(obj, registry, aspects...) 走下面的重载。
     */
    template <class T, class... As>
        requires (sizeof...(As) > 0 && (!web::AspectRegistry<As> && ...))
    void mount(T& obj, As... aspects) {
        router_.mount(obj, std::move(aspects)...);
    }

    /**
     * @brief 挂载 bean + 方法级切面选择（转 router::mount 注册表版）
     *
     * [[=web::UseAspect{"name"}]] 按名从 registry 选择切面 Bean；
     * aspects 为全局切面（最外层，可为空）。
     */
    template <class T, web::AspectRegistry Registry, class... As>
    void mount(T& obj, Registry registry, As... aspects) {
        router_.mount(obj, std::move(registry), std::move(aspects)...);
    }

    /** @brief 注册请求中间件（转 router::use） */
    void use(std::string name, int order, web::middleware_fn fn) {
        router_.use(std::move(name), order, std::move(fn));
    }

    /** @brief accept 循环（select 超时轮询 + 连接入队；实现于 src/web/server.cpp） */
    int run();

    /** @brief 实际绑定端口（构造函数传 0 时为系统分配端口） */
    unsigned short port() const { return bound_port_.load(); }

    /// 连接观测（metrics 端点读取；引擎后端经 backend_stats 回填同一原子）
    std::size_t active_connections() const { return active_conns_.load(); }
    std::size_t accepted_connections() const { return accepted_conns_.load(); }

    /// handler 执行器观测（metrics 端点读取；池积压 = 业务变慢的告警依据）
    bool offload_enabled() const { return offload_ != nullptr; }
    std::size_t offload_inflight() const {
        return offload_ ? offload_->inflight() : 0;
    }

    /**
     * @brief 停止服务（幂等）——停机序列三后端统一口径
     *
     * 统一顺序：1) 置位 stopping_（引擎循环与线程池的唯一退出通道）
     *          2) 引擎级停机（查表分发：IOCP 唤醒包 / epoll eventfd + 关监听）
     *          3) 关闭监听套接字 + 唤醒工作线程（排空队列后退出）
     *
     * WinSock 纪律：跨线程 closesocket 不能可靠唤醒阻塞中的 accept——
     * 循环侧用 select(100ms 超时) 轮询 stopping_ 标志
     */
    void stop() {
        stopping_.store(true);
        if (backend_engine_) {
            if (const detail::backend_ops* ops = detail::backend_for(io_))
                ops->stop(backend_engine_);
        }
        SOCKET s = listen_sock_.exchange(INVALID_SOCKET);
        if (s != INVALID_SOCKET) {
            detail::net_shutdown_both(s);    // 尽力唤醒阻塞方（非唯一唤醒手段）
            detail::net_close_socket(s);
        }
        accelerate_idle_workers();           // 空闲 keep-alive 连接收尾提速
        {
            std::lock_guard lk(pool_mu_);
            pool_stop_ = true;
        }
        pool_cv_.notify_all();
    }

private:
    void handle_client(SOCKET c);    // 单连接：读请求 → dispatch → 写响应
    void worker_loop();              // 线程池工作循环（实现于 src）
    void shutdown_workers();         // 停池 + join（析构/stop 共用）
    void accelerate_idle_workers();  // 停机提速：空闲 recv 等待缩短（实现于 src）

    router router_;
    unsigned short port_;
    std::atomic<unsigned short> bound_port_{0};
    std::size_t worker_count_;
    server_io io_;
    std::size_t max_conns_ = 0;              // 0 = 不限
    std::size_t handler_timeout_ms_ = 0;
    std::size_t send_timeout_ms_ = 30'000;
    std::size_t shutdown_grace_ms_ = 30'000; // 停机排空宽限（引擎后端使用）
    std::size_t body_limit_ = 1024 * 1024;   // 请求体上限（引擎后端使用）
    std::size_t offload_workers_ = 0;        // 执行器线程数（0 = 内联）

    std::atomic<std::size_t> active_conns_{0};   // 未关闭连接数（三后端统一回填）
    std::atomic<std::size_t> accepted_conns_{0}; // 累计接受连接数

    // handler 执行器（run 时按需创建；声明在连接观测之后 → 析构先于
    // router_ 等更早声明成员——闭包引用的 router 在 join 完成前始终有效）
    std::unique_ptr<executor> offload_;

    std::atomic<bool> stopping_{false};
    std::atomic<SOCKET> listen_sock_{INVALID_SOCKET};
    bool net_started_ = false;       // 平台启动缝（net_startup 成功标志）
    void* backend_engine_ = nullptr; // 引擎后端句柄（iocp/epoll；run 时创建，查表分发）

    // 连接队列 + 工作线程
    std::mutex pool_mu_;
    std::condition_variable pool_cv_;
    std::deque<SOCKET> pool_conns_;
    std::vector<std::jthread> pool_;
    bool pool_stop_ = false;

    // 线程后端活跃连接登记（stop 时缩短空闲 recv 等待；实现见 handle_client）
    std::mutex socks_mu_;
    std::set<SOCKET> live_socks_;
};
