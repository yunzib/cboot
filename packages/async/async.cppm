export module cboot.async;

import std;

/**
 * @brief 协程基建 — 自写 task<T> + 事件桥（工具链无 <task>/std::execution）
 *
 * 定位：
 *   - C++26 标准有 std::task（P3552）与 std::execution（P2300），但 GCC 16.2
 *     均未提供（已实测）——本模块是最小可用替代
 *   - 惰性启动（initial_suspend=always）：co_await / start() 时才运行
 *   - 对称转移：内层 task 完成后直接恢复外层（无额外调度开销）
 *   - void/非 void 由 promise 特化区分（CRTP 基类 + final_awaiter 模板）
 *
 * 语义：
 *   - `co_await inner_task`：要求 inner 为右值（临时）或 std::move
 *   - 异常经 promise 捕获，由 await_resume / sync_wait 重新抛出
 *   - 外部事件等待用 awaitable_event（由 I/O 后端完成通知时 set()）
 *
 * 当前边界：sync_wait 只适用于"不会挂起在外部事件上"的任务；
 * 事件驱动场景由宿主循环（IOCP/epoll）在完成时 set() 并恢复协程。
 * 业务线程池（handler offload）由 executor 提供——投递 + 持锁恢复，
 * 供连接后端把慢 handler 从 IO 线程剥离。
 *
 * 生命周期陷阱（Release 才暴露的 UB，实测踩过）：
 *   协程 lambda（`[&]{ ... co_await ... }()`）的捕获位于闭包对象中，而闭包
 *   临时量在 full-expression 末尾即销毁——协程帧此后引用其捕获即悬空。
 *   规范：协程一律用具名函数/成员函数（捕获经参数传递），或保证闭包对象
 *   的寿命覆盖任务全程。
 */

export template <class T = void>
class task;

namespace async_detail {

/** @brief promise 公共部分（CRTP：final_awaiter 需知道具体 promise 类型） */
template <class Derived>
struct promise_base {
    std::exception_ptr error;
    std::coroutine_handle<> continuation{};

    struct final_awaiter {
        bool await_ready() const noexcept { return false; }
        std::coroutine_handle<> await_suspend(
            std::coroutine_handle<Derived> h) noexcept {
            auto cont = h.promise().continuation;
            return cont ? cont : std::noop_coroutine();
        }
        void await_resume() const noexcept {}
    };

    std::suspend_always initial_suspend() noexcept { return {}; }
    final_awaiter final_suspend() noexcept { return {}; }
    void unhandled_exception() noexcept { error = std::current_exception(); }
};

template <class T>
struct promise_for : promise_base<promise_for<T>> {
    std::optional<T> result;

    task<T> get_return_object() {
        return task<T>{std::coroutine_handle<promise_for>::from_promise(*this)};
    }
    void return_value(T v) { result.emplace(std::move(v)); }
};

template <>
struct promise_for<void> : promise_base<promise_for<void>> {
    task<void> get_return_object();      // 类外定义（需完整 task<void>）
    void return_void() noexcept {}
};

} // namespace async_detail

/** @brief 协程任务（惰性启动；对称转移；void 由 promise 特化支持） */
export template <class T>
class task {
public:
    using promise_type = async_detail::promise_for<T>;
    using handle = std::coroutine_handle<promise_type>;

    task() = default;
    explicit task(handle h) : h_(h) {}
    task(task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
    task& operator=(task&& o) noexcept {
        if (this != &o) {
            if (h_) h_.destroy();
            h_ = std::exchange(o.h_, {});
        }
        return *this;
    }
    task(const task&) = delete;
    task& operator=(const task&) = delete;
    ~task() { if (h_) h_.destroy(); }

    void start() { if (h_ && !h_.done()) h_.resume(); }
    bool done() const { return !h_ || h_.done(); }
    handle release() { return std::exchange(h_, {}); }

    struct awaiter {
        handle h;
        bool await_ready() const noexcept { return false; }
        handle await_suspend(std::coroutine_handle<> cont) {
            h.promise().continuation = cont;
            return h;                     // 对称转移：开始内层
        }
        T await_resume() {
            auto& p = h.promise();
            if (p.error) std::rethrow_exception(p.error);
            if constexpr (!std::is_void_v<T>) return std::move(*p.result);
        }
        ~awaiter() { if (h) h.destroy(); }
    };
    awaiter operator co_await() && { return awaiter{release()}; }

private:
    handle h_{};
};

// promise_for<void>::get_return_object 类外定义（task<void> 此时完整）
inline task<void> async_detail::promise_for<void>::get_return_object() {
    return task<void>{std::coroutine_handle<promise_for<void>>::from_promise(*this)};
}

// ==================== 同步等待 ====================

/** @brief 同步等待（仅适用于不挂起在外部事件上的任务；挂起 → 明确异常） */
export template <class T = void>
T sync_wait(task<T> t) {
    auto h = t.release();
    if (!h) {
        if constexpr (std::is_void_v<T>) return;
        else throw std::runtime_error("cboot.async: empty task");
    }
    h.resume();
    auto& p = h.promise();
    if (!h.done()) {
        h.destroy();
        throw std::runtime_error(
            "cboot.async: task suspended on external event (need an I/O driver)");
    }
    if (p.error) {
        auto e = p.error;
        h.destroy();
        std::rethrow_exception(e);
    }
    if constexpr (std::is_void_v<T>) {
        h.destroy();
    } else {
        T v = std::move(*p.result);
        h.destroy();
        return v;
    }
}

// ==================== 事件桥 ====================

/**
 * @brief 一次性事件（co_await 挂起；set() 恢复全部等待者）
 *
 * I/O 后端集成点：完成通知到达时调用 set()，等待中的连接协程在宿主线程
 * 上被恢复（单线程事件循环语义；多线程后端需保证 set 在所属线程调用）。
 */
export class awaitable_event {
public:
    bool await_ready() const noexcept { return set_; }
    void await_suspend(std::coroutine_handle<> h) { waiters_.push_back(h); }
    void await_resume() const noexcept {}

    /** @brief 触发（幂等）：恢复全部等待者 */
    void set() {
        set_ = true;
        auto ws = std::move(waiters_);
        waiters_.clear();
        for (auto h : ws)
            if (h && !h.done()) h.resume();
    }

    bool is_set() const noexcept { return set_; }

private:
    bool set_ = false;
    std::vector<std::coroutine_handle<>> waiters_;
};

/**
 * @brief 自动重置事件（single-waiter）— I/O 完成 → 连接协程的可重复桥
 *
 * 语义：set() 若有人在等 → 立即恢复并清信号；若无人等 → 保留信号，
 * 下一次 await 立即通过（await_ready 消费后清除）。适用于"每连接一个协程、
 * 每次 I/O 完成后恢复一次"的循环。
 *
 * 线程纪律：set() 在持有连接状态的线程调用；等待者在该线程内同步恢复。
 */
export class async_event {
public:
    bool await_ready() noexcept {
        if (set_) {
            set_ = false;
            return true;
        }
        return false;
    }

    void await_suspend(std::coroutine_handle<> h) noexcept { waiter_ = h; }

    void await_resume() const noexcept {}

    void set() {
        set_ = true;
        if (auto h = std::exchange(waiter_, {}); h && !h.done()) {
            set_ = false;              // 信号直接交给等待者
            h.resume();                // 同步恢复（调用方线程）
        }
    }

    bool is_set() const noexcept { return set_; }

private:
    bool set_ = false;
    std::coroutine_handle<> waiter_{};
};

// ==================== 执行器（业务线程池） ====================

/**
 * @brief 固定线程池 — handler / 业务代码的执行器（IO 线程与业务执行分离）
 *
 * 定位：补齐本模块"无自带调度器"的边界。IO 线程（IOCP worker / epoll
 * reactor）只做协议解析与 I/O；handler 经 schedule() 投递到本池执行，
 * 完成后**持调用方指定的锁**同步恢复等待协程——协程随线程迁移，后续
 * 序列化 / 写发起直接在池线程上进行，无需跳回 IO 线程（overlapped /
 * epoll_ctl 从任意线程发起均安全）。
 *
 * 队列：Vyukov MPMC 有界环（1024 槽，槽级 sequence 无锁收发）+ 环满溢出
 * deque + spin-then-block（短自旋抗高频抖动，长空转入条件变量休眠，
 * 休眠带 100ms 有界等待兜底唤醒丢失）。
 *
 * 生命周期：
 *   - shutdown 后 submit：就地执行（调用方线程；不丢弃、不排队）
 *   - drain(limit)：等待在飞任务（含执行中）清零，超时返回 false
 *   - shutdown()：拒绝新任务 + 唤醒全部 worker；worker 排干队列后退出
 *   - 析构 = shutdown + join（在飞任务完成为界，同步 handler 不可抢占）
 *
 * 线程纪律（恢复语义，与 IOCP worker 恢复连接协程同款）：
 *   schedule 的闭包在持 *resume_mu 下调用 h.resume()——恢复期间协程
 *   访问的连接状态受同一把锁保护；keepalive 持有到恢复完成，保证
 *   resume_mu 与协程帧引用的数据（连接缓冲视图）存活。
 */
export class executor {
public:
    explicit executor(std::size_t workers = 0) {
        std::size_t n = workers;
        if (n == 0) n = std::thread::hardware_concurrency();
        if (n == 0) n = 1;
        n = std::min<std::size_t>(n, 64);
        ring_ = std::make_unique<cell[]>(kRingSize);
        for (std::size_t i = 0; i < kRingSize; ++i)
            ring_[i].seq.store(i, std::memory_order_relaxed);
        workers_.reserve(n);
        for (std::size_t i = 0; i < n; ++i)
            workers_.emplace_back([this] { loop(); });
    }

    ~executor() { shutdown(); }

    executor(const executor&) = delete;
    executor& operator=(const executor&) = delete;

    /**
     * @brief 投递任务并等待完成（协程挂起点）
     *
     * job 在池线程执行；完毕后持 *resume_mu（若非空）恢复等待协程（协程
     * 在池线程上继续）。keepalive 强引用持有至恢复完成（连接后端传
     * shared_ptr，保证请求视图与锁存活）。job 抛出的异常在 co_await 处
     * 重新抛出（经帧内 exception_ptr 桥接）。
     *
     * 挂起期间协程帧稳定：job 闭包引用的帧局部变量在恢复前不被触碰。
     */
    task<void> schedule(std::function<void()> job,
                        std::shared_ptr<void> keepalive = nullptr,
                        std::mutex* resume_mu = nullptr) {
        co_await sched_awaiter{this, std::move(job), std::move(keepalive), resume_mu};
    }

    /// @brief 在飞任务数（已入队 + 执行中；观测 / 排空依据）
    std::size_t inflight() const noexcept {
        return inflight_.load(std::memory_order_relaxed);
    }

    /// @brief worker 线程数
    std::size_t worker_count() const noexcept { return workers_.size(); }

    /// @brief 排空：等在飞任务清零（含正在执行的），超时返回 false
    bool drain(std::chrono::milliseconds limit) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (inflight_.load(std::memory_order_acquire) != 0) {
            if (std::chrono::steady_clock::now() >= deadline) return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    /// @brief 关停（幂等）：拒绝新任务（就地执行）、唤醒 worker 排干退出
    void shutdown() noexcept {
        {
            std::lock_guard lk(ovf_mu_);
            stopped_ = true;
        }
        idle_cv_.notify_all();
        for (auto& t : workers_)
            if (t.joinable()) t.join();
    }

private:
    struct cell {
        std::atomic<std::size_t> seq{0};
        std::function<void()> fn;
    };
    static constexpr std::size_t kRingBits = 10;
    static constexpr std::size_t kRingSize = std::size_t{1} << kRingBits;
    static constexpr int kSpinIters = 400;

    struct sched_awaiter {
        executor* ex;
        std::function<void()> job;
        std::shared_ptr<void> keepalive;
        std::mutex* resume_mu;
        std::exception_ptr err;

        bool await_ready() const noexcept { return false; }

        void await_suspend(std::coroutine_handle<> h) {
            ex->submit([this, h, j = std::move(job), k = std::move(keepalive),
                        m = resume_mu] {
                try {
                    j();
                } catch (...) {
                    this->err = std::current_exception();
                }
                if (m) {
                    std::lock_guard lk(*m);
                    h.resume();          // 持连接锁恢复（同 worker 恢复纪律）
                } else {
                    h.resume();
                }
            });
        }

        void await_resume() {
            if (err) std::rethrow_exception(err);
        }
    };

    // ── 提交：环 CAS 占位 → 写槽 → 放行；满/关停走慢路径 ──
    void submit(std::function<void()> f) {
        inflight_.fetch_add(1, std::memory_order_relaxed);
        if (stopped_.load(std::memory_order_relaxed)) {
            run(std::move(f));           // 关停后：就地执行（不丢弃）
            return;
        }
        std::size_t pos = enq_pos_.load(std::memory_order_relaxed);
        for (;;) {
            cell& c = ring_[pos & (kRingSize - 1)];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const auto dif = static_cast<std::intptr_t>(seq)
                             - static_cast<std::intptr_t>(pos);
            if (dif == 0
                && enq_pos_.compare_exchange_weak(pos, pos + 1,
                                                  std::memory_order_relaxed)) {
                c.fn = std::move(f);
                c.seq.store(pos + 1, std::memory_order_release);
                wake();
                return;
            }
            if (dif < 0) {               // 环满（消费者未回收一整圈）→ 溢出
                {
                    std::lock_guard lk(ovf_mu_);
                    ovf_.push_back(std::move(f));
                }
                wake();
                return;
            }
            pos = enq_pos_.load(std::memory_order_relaxed);
        }
    }

    // ── 消费：环 CAS 占位 → 取槽 → 回收（seq 前移一整圈）──
    bool pop_ring(std::function<void()>& out) {
        std::size_t pos = deq_pos_.load(std::memory_order_relaxed);
        for (;;) {
            cell& c = ring_[pos & (kRingSize - 1)];
            const std::size_t seq = c.seq.load(std::memory_order_acquire);
            const auto dif = static_cast<std::intptr_t>(seq)
                             - static_cast<std::intptr_t>(pos + 1);
            if (dif == 0
                && deq_pos_.compare_exchange_weak(pos, pos + 1,
                                                  std::memory_order_relaxed)) {
                out = std::move(c.fn);
                c.fn = nullptr;
                c.seq.store(pos + kRingSize, std::memory_order_release);
                return true;
            }
            if (dif < 0) return false;   // 空
            pos = deq_pos_.load(std::memory_order_relaxed);
        }
    }

    std::function<void()> try_pop() {
        // 溢出优先（环满期间新任务不插队到环内）
        {
            std::lock_guard lk(ovf_mu_);
            if (!ovf_.empty()) {
                auto f = std::move(ovf_.front());
                ovf_.pop_front();
                return f;
            }
        }
        std::function<void()> f;
        pop_ring(f);
        return f;
    }

    void loop() {
        for (;;) {
            std::function<void()> f = try_pop();
            if (!f) {
                for (int i = 0; i < kSpinIters; ++i) {
                    spin_pause();
                    f = try_pop();
                    if (f) break;
                }
            }
            if (!f) {
                // 长空转入休眠（100ms 有界等待兜底唤醒丢失）
                std::unique_lock lk(ovf_mu_);
                if (stopped_.load(std::memory_order_relaxed) && ovf_.empty()
                    && inflight_.load(std::memory_order_acquire) == 0)
                    return;
                ++sleeping_;
                idle_cv_.wait_for(lk, std::chrono::milliseconds(100));
                --sleeping_;
                continue;
            }
            run(std::move(f));
            if (stopped_.load(std::memory_order_relaxed)
                && inflight_.load(std::memory_order_acquire) == 0)
                return;
        }
    }

    void run(std::function<void()> f) {
        try {
            f();
        } catch (...) {
            // 任务级异常经 schedule 闭包内的 exception_ptr 桥接；
            // 此处兜底吞掉（submit 就地执行路径无等待方）
        }
        inflight_.fetch_sub(1, std::memory_order_release);
    }

    void wake() {
        if (sleeping_.load(std::memory_order_relaxed) != 0) {
            std::lock_guard lk(ovf_mu_);
            idle_cv_.notify_one();
        }
    }

    static void spin_pause() noexcept {
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#else
        std::this_thread::yield();
#endif
    }

    std::unique_ptr<cell[]> ring_;
    std::atomic<std::size_t> enq_pos_{0};
    std::atomic<std::size_t> deq_pos_{0};

    std::mutex ovf_mu_;                        // 溢出队列 + 休眠登记
    std::deque<std::function<void()>> ovf_;
    std::condition_variable idle_cv_;
    std::atomic<std::size_t> sleeping_{0};

    std::atomic<bool> stopped_{false};
    std::atomic<std::size_t> inflight_{0};
    std::vector<std::jthread> workers_;
};
