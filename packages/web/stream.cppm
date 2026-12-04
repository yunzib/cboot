export module cboot.web.stream;

import std;

/**
 * @file stream.cppm
 * @brief 流式响应 — chunked 增量发送（P2-10）
 *
 * 分层（传输无关 → 后端绑定）：
 *   - chunk_sink：连接写路径的抽象缝（后端实现：threads 阻塞写 /
 *     IOCP pending + 异步写 / epoll pending + EPOLLOUT）
 *   - response_stream：handler 侧 API——首次 write 发头块
 *     （Transfer-Encoding: chunked），之后逐块组帧经 sink 下发；
 *     终止块 `0\r\n\r\n` 由 session 在 dispatch 返回后经 finish() 下发
 *
 * 背压（v1 口径）：threads 后端 enqueue 阻塞发送，天然背压；
 * IOCP / epoll 后端异步写——生产快于消费且缓冲超过 kHighWater 时
 * write() 抛异常（fail-loud，session 断开连接），不做挂起等待：
 * handler 经 sync_wait 驱动，挂起式背压需 dispatch 协程化后才有意义。
 *
 * 线程纪律（与全仓"恢复者持 conn.mu"一致）：sink 的回调只在**持有连接锁**
 * 的上下文中调用——handler 继承恢复者的锁；后端实现因此无需自行加锁。
 *
 * 语义边界：
 *   - 头块一经发出不可更改：此后 middleware 无法再改响应头，504 预算判定
 *     跳过流式请求（超时只能断开）
 *   - handler 中途抛异常：若流已开始则无法回错误响应，session 直接断开
 *   - handler 返回的 Response 在流式模式下不序列化（keep-alive 已在
 *     头块发出时决定）
 */

// ==================== 状态码文本（session 同款映射，供头块使用） ====================

export std::string_view http_status_text(int code) {
    switch (code) {
    case 100: return "Continue";
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    case 500: return "Internal Server Error";
    case 503: return "Service Unavailable";
    case 504: return "Gateway Timeout";
    default:  return "Status";
    }
}

// ==================== 后端缝 ====================

/**
 * @brief 连接写路径抽象 — 三后端各实现一份（不导出实现类）
 *
 * 实现要求（见模块注释线程纪律）：回调在持连接锁上下文中执行；
 * enqueue 后应尽快触发实际写出（异步投递或阻塞发送）。
 */
export namespace web {

class chunk_sink {
public:
    /** @brief 把待发送字节交给连接写路径（追加 + 触发写） */
    virtual void enqueue(std::string_view bytes) = 0;

    /** @brief 连接侧未发送字节数（含发送中缓冲；背压判定依据） */
    virtual std::size_t buffered() const = 0;

    virtual ~chunk_sink() = default;

protected:
    chunk_sink() = default;
    chunk_sink(const chunk_sink&) = delete;
    chunk_sink& operator=(const chunk_sink&) = delete;
};

} // namespace web

// ==================== handler 侧 API ====================

export namespace web {

/**
 * @brief 流式响应写入器 — handler 经参数注入（`web::response_stream&`）
 *
 *   [[=Get{"/events"}]]
 *   Response events(web::response_stream& out) {
 *       out.set_content_type("text/event-stream");
 *       for (...) out.write_event("tick");
 *       return Response::text("");        // 返回值不序列化（头已发出）
 *   }
 *
 * 首次 write 触发头块（status/content_type 此后不可改）；每个 write 按
 * RFC 9112 §7.1 组帧。handler 未写任何数据时头块不发出，session 按
 * 返回的 Response 正常回非流式响应。write 同步返回（见模块注释背压口径）。
 */
class response_stream {
public:
    /** @brief 高水位：sink 缓冲超过此值时 write 抛异常断开（v1 fail-loud） */
    static constexpr std::size_t kHighWater = 256 * 1024;

    response_stream(chunk_sink* sink, bool keep_alive)
        : sink_(sink), keep_alive_(keep_alive) {}

    response_stream(const response_stream&) = delete;
    response_stream& operator=(const response_stream&) = delete;

    /** @brief 设置状态码（默认 200；仅首次 write 前有效） */
    void set_status(int status) { status_ = status; }

    /** @brief 设置 Content-Type（默认 application/json；仅首次 write 前有效） */
    void set_content_type(std::string_view ct) { content_type_ = std::string(ct); }

    /** @brief 头块是否已发出（发出后 session 不再序列化返回的 Response） */
    bool started() const noexcept { return started_; }

    /** @brief 写一块数据（组帧 + 交 sink）；首次调用发出头块 */
    void write(std::string_view data) {
        if (!start()) return;
        if (data.empty()) return;          // 空块无意义（0 是终止符）
        frame_.clear();
        append_size(frame_, data.size());
        frame_.append(data);
        frame_.append("\r\n");
        sink_->enqueue(frame_);
        if (sink_->buffered() > kHighWater)
            throw std::runtime_error(
                "cboot.web: response_stream backpressure overflow (slow client)");
    }

    /** @brief SSE 单事件：按 \n 拆行，产出 "data: ...\n\n"（无 event/id 字段） */
    void write_event(std::string_view data) {
        if (!start()) return;
        evt_.clear();
        std::size_t begin = 0;
        while (begin < data.size()) {
            std::size_t end = data.find('\n', begin);
            if (end == std::string_view::npos) end = data.size();
            evt_.append("data: ");
            evt_.append(data.substr(begin, end - begin));
            evt_.push_back('\n');
            begin = end + 1;
        }
        evt_.push_back('\n');
        frame_.clear();
        append_size(frame_, evt_.size());      // 先 size 行，再事件体
        frame_.append(evt_);
        frame_.append("\r\n");                 // 块尾 CRLF（RFC 9112 §7.1）
        sink_->enqueue(frame_);
        if (sink_->buffered() > kHighWater)
            throw std::runtime_error(
                "cboot.web: response_stream backpressure overflow (slow client)");
    }

    /**
     * @brief 终止块（session 在 dispatch 返回后调用；幂等）
     *
     * 终止块走 sink 保证与数据有序；之后连接按 keep-alive 决策复用/关闭。
     */
    void finish() {
        if (!started_ || finished_) return;
        finished_ = true;
        sink_->enqueue("0\r\n\r\n");
    }

private:
    /** @brief 发出头块（Transfer-Encoding: chunked）；返回 false = 无 sink */
    bool start() {
        if (started_) return true;
        if (sink_ == nullptr) return false;
        started_ = true;
        head_.clear();
        head_.append("HTTP/1.1 ");
        head_.append(std::to_string(status_));
        head_.push_back(' ');
        head_.append(http_status_text(status_));
        head_.append("\r\nContent-Type: ");
        head_.append(content_type_);
        head_.append("\r\nTransfer-Encoding: chunked\r\n");
        if (keep_alive_)
            head_.append("Connection: keep-alive\r\nKeep-Alive: timeout=15\r\n");
        else
            head_.append("Connection: close\r\n");
        head_.append("\r\n");
        sink_->enqueue(head_);
        return true;
    }

    /** @brief chunk size 行（hex + CRLF） */
    static void append_size(std::string& out, std::size_t n) {
        char buf[16];
        const auto [ptr, ec] = std::to_chars(buf, buf + sizeof buf, n, 16);
        (void)ec;
        out.append(buf, ptr);
        out.append("\r\n");
    }

    chunk_sink* sink_;
    bool keep_alive_;
    bool started_ = false;
    bool finished_ = false;
    int status_ = 200;
    std::string content_type_ = "application/json";
    std::string head_;     // 头块（一次性）
    std::string frame_;    // 当前块组帧 scratch（复用，避免每块分配）
    std::string evt_;      // SSE 事件体 scratch（先组体、再前置 size 行）
};

} // namespace web
