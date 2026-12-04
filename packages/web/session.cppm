export module cboot.web.session;

import std;
import cboot.async;
import cboot.web.http;
import cboot.web.parser;
import cboot.web.routing;
import cboot.web.error;
import cboot.web.stream;

/**
 * @brief HTTP 会话层 — 传输无关的"字节进 → 字节出"协议核心
 *
 * 线程后端（阻塞 recv）与 IOCP 后端（完成通知）共用：
 *   后端把收到的字节喂给 on_bytes()，取走待发送字节与"是否关闭"。
 * 负责：增量解析（pipelining）/ 路由派发 / 响应序列化 / keep-alive 决策 /
 *       单连接请求数上限。
 */

namespace {

/**
 * @brief connector 层错误（解析 400/413、handler 超时 504）
 *
 * 这些错误发生在进入 middleware 之前或 SLA 判定处，和 Servlet 容器
 * 的解析错误一样不经过 ErrorHandler；使用默认错误响应。
 */
Response connector_error(int status, std::string code, std::string message) {
    web::error_info info{
        .status = status,
        .code = std::move(code),
        .message = std::move(message),
    };
    return web::default_error_response(info);
}

} // namespace

export Response http_make_error(int status, std::string_view text) {
    Response r = Response::text(std::string(text));
    r.status = status;
    return r;
}

/**
 * @brief 序列化响应（追加到 out；keep_alive 决定连接头）
 *
 * content_length：显式覆盖 Content-Length（HEAD 请求用——body 已剥离，
 * 但按 RFC 9110 应保留 GET 会返回的长度，便于客户端预估大小）。
 */
export void http_append_response(
    std::string& out, const Response& resp, bool keep_alive,
    std::optional<std::size_t> content_length = std::nullopt) {
    out.append("HTTP/1.1 ");
    out.append(std::to_string(resp.status));
    out.push_back(' ');
    out.append(http_status_text(resp.status));
    out.append("\r\nContent-Type: ");
    out.append(resp.content_type);
    out.append("\r\nContent-Length: ");
    out.append(std::to_string(content_length.value_or(resp.body.size())));
    out.append("\r\n");
    for (const auto& [name, value] : resp.headers) {
        out.append(name);
        out.append(": ");
        out.append(value);
        out.append("\r\n");
    }
    if (keep_alive) out.append("Connection: keep-alive\r\nKeep-Alive: timeout=15\r\n");
    else out.append("Connection: close\r\n");
    out.append("\r\n");
    out.append(resp.body.data(), resp.body.size());
}

export class http_session {
public:
    static constexpr std::size_t max_requests_per_connection = 1024;

    /**
     * @param handler_timeout_ms 单请求 handler 预算（0 = 不限）。超时返回 504：
     *   同步 handler 无法安全抢占，本项为 **SLA 语义**（超时即判定失败），
     *   而非中断执行；真正的执行级超时需异步 handler + 取消（后续项）。
     * @param body_limit 请求体上限（字节；0 = 不限）。超出 → 413。
     */
    explicit http_session(const router& r, std::size_t handler_timeout_ms = 0,
                          std::size_t body_limit =
                              request_parser::default_body_limit)
        : router_(r), handler_timeout_ms_(handler_timeout_ms),
          parser_(body_limit) {}

    /**
     * @brief 喂入字节；out 追加响应；返回 true = 应关闭连接
     *
     * sink 非空时启用流式：handler 经 `web::response_stream&` 参数逐块
     * 下发（chunked），sink 由后端绑定到连接写路径（见 cboot.web.stream）。
     */
    bool on_bytes(std::string_view data, std::string& out, bool stopping,
                  web::chunk_sink* sink = nullptr) {
        parser_.feed(data);
        parsed_request rq;
        while (true) {
            switch (parser_.next(rq)) {
            case request_parser::result::need_more:
                // Expect: 100-continue（头块完整、body 未到齐）→ interim 响应
                if (parser_.take_continue_pending())
                    out.append("HTTP/1.1 100 Continue\r\n\r\n");
                return false;
            case request_parser::result::error:
                http_append_response(out,
                    connector_error(400, "bad_request", "bad request"), false);
                return true;
            case request_parser::result::too_large:
                http_append_response(out,
                    connector_error(413, "payload_too_large",
                                    "payload too large"), false);
                return true;
            case request_parser::result::complete:
                break;
            }
            // keep 决策先于 dispatch：流式头块发出时即需 Connection 头
            const bool keep = rq.keep_alive && !stopping
                           && served_ + 1 < max_requests_per_connection;
            web::response_stream stream(sink, keep);
            const auto t0 = std::chrono::steady_clock::now();
            Response resp;
            try {
                resp = router_.dispatch(rq.method, rq.target, rq.body,
                                        rq.headers, sink ? &stream : nullptr);
            } catch (const std::exception& e) {
                resp = connector_error(500, "internal", e.what());
            } catch (...) {
                resp = connector_error(500, "internal", "internal error");
            }
            ++served_;
            // 流断裂判定：流已开始后无法回错误响应——handler 异常被 dispatch
            // 转成 4xx/5xx（全局错误层契约），以此判定断开连接
            const bool stream_broke = stream.started() && resp.status >= 400;
            // HEAD：剥离 body 但保留 GET 会返回的 Content-Length（RFC 9110）
            const bool is_head = rq.method == "HEAD";   // 方法大小写敏感
            const std::size_t declared = resp.body.size();
            if (is_head) resp.body.clear();
            parser_.consume(rq.consumed);    // 视图有效期至此结束
            if (handler_timeout_ms_ != 0 && !stream.started()) {
                const auto us = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                if (static_cast<std::size_t>(us) > handler_timeout_ms_)
                    resp = connector_error(504, "gateway_timeout",
                                           "gateway timeout (handler budget)");
            }
            if (stream.started()) {
                // 断裂时不发终止块：截断的 chunked 流即客户端感知失败的信号
                if (stream_broke) return true;
                stream.finish();             // 终止块（经 sink，与数据有序）
                if (!keep) return true;
                continue;                    // 头块已发出，不再序列化 resp
            }
            http_append_response(out, resp, keep,
                                 is_head ? std::optional<std::size_t>(declared)
                                         : std::nullopt);
            if (!keep) return true;
        }
    }

    /** @brief 是否有未消费的残留字节（半包） */
    bool pending() const { return parser_.pending_bytes() > 0; }

    /** @brief 已处理请求数 */
    std::size_t served() const { return served_; }

    /**
     * @brief offload 上下文（连接后端构造；ex 为空时行为退化为同步）
     *
     * - ex：handler 执行器（IO 线程与业务执行分离）
     * - keepalive：闭包持有至协程恢复完成——保证请求视图（指向连接读
     *   缓冲）与 resume_mu 存活；连接后端传 shared_ptr（引用计数即寿命）
     * - resume_mu：恢复协程前持有的连接锁（与 IO 完成回调同款串行化）
     */
    struct offload_ctx {
        executor* ex = nullptr;
        std::shared_ptr<void> keepalive;
        std::mutex* resume_mu = nullptr;
    };

    /**
     * @brief 协程入口 — ex 非空时 handler 在执行器线程运行
     *
     * 与同步 on_bytes 共享解析 / 超时 / keep-alive 语义：
     *   - ex 为空：dispatch 内联执行，本协程永不挂起（调用方可 sync_wait
     *     或直接 co_await——挂起语义与 on_bytes 完全一致）
     *   - ex 非空：dispatch 经 schedule 投递，协程挂起直至池线程持
     *     resume_mu 恢复（协程随线程迁移——超时判定与响应序列化在池
     *     线程上进行，写发起随之，无需跳回 IO 线程）
     *
     * 504 预算口径：请求开始（含执行器排队）至 handler 返回。
     * 请求视图有效期：job 在池线程读取（keepalive 保活），consume 在
     * 恢复后执行——与同步路径同构。
     */
    task<bool> on_bytes_ex(const offload_ctx& oc, std::string_view data,
                           std::string& out, bool stopping,
                           web::chunk_sink* sink = nullptr) {
        parser_.feed(data);
        parsed_request rq;
        while (true) {
            switch (parser_.next(rq)) {
            case request_parser::result::need_more:
                // Expect: 100-continue（头块完整、body 未到齐）→ interim 响应
                if (parser_.take_continue_pending())
                    out.append("HTTP/1.1 100 Continue\r\n\r\n");
                co_return false;
            case request_parser::result::error:
                http_append_response(out,
                    connector_error(400, "bad_request", "bad request"), false);
                co_return true;
            case request_parser::result::too_large:
                http_append_response(out,
                    connector_error(413, "payload_too_large",
                                    "payload too large"), false);
                co_return true;
            case request_parser::result::complete:
                break;
            }
            // keep 决策先于 dispatch：流式头块发出时即需 Connection 头
            const bool keep = rq.keep_alive && !stopping
                           && served_ + 1 < max_requests_per_connection;
            web::response_stream stream(sink, keep);
            const auto t0 = std::chrono::steady_clock::now();
            Response resp;
            if (oc.ex) {
                try {
                    co_await oc.ex->schedule(
                        [this, &rq, &resp, &stream] {
                            resp = router_.dispatch(rq.method, rq.target,
                                                    rq.body, rq.headers,
                                                    &stream);
                        },
                        oc.keepalive, oc.resume_mu);
                } catch (const std::exception& e) {
                    resp = connector_error(500, "internal", e.what());
                } catch (...) {
                    resp = connector_error(500, "internal", "internal error");
                }
            } else {
                try {
                    resp = router_.dispatch(rq.method, rq.target, rq.body,
                                            rq.headers,
                                            sink ? &stream : nullptr);
                } catch (const std::exception& e) {
                    resp = connector_error(500, "internal", e.what());
                } catch (...) {
                    resp = connector_error(500, "internal", "internal error");
                }
            }
            ++served_;
            // 流断裂判定：流已开始后无法回错误响应——handler 异常被 dispatch
            // 转成 4xx/5xx（全局错误层契约），以此判定断开连接
            const bool stream_broke = stream.started() && resp.status >= 400;
            parser_.consume(rq.consumed);    // 视图有效期至此结束
            if (stream.started()) {
                // 断裂时不发终止块：截断的 chunked 流即客户端感知失败的信号
                if (stream_broke) co_return true;
                stream.finish();             // 终止块（经 sink，与数据有序）
                if (!keep) co_return true;
                continue;                    // 头块已发出，不再序列化 resp
            }
            // HEAD：剥离 body 但保留 GET 会返回的 Content-Length（RFC 9110）
            const bool is_head = rq.method == "HEAD";   // 方法大小写敏感
            const std::size_t declared = resp.body.size();
            if (is_head) resp.body.clear();
            if (handler_timeout_ms_ != 0) {
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count();
                if (static_cast<std::size_t>(ms) > handler_timeout_ms_)
                    resp = connector_error(504, "gateway_timeout",
                                           "gateway timeout (handler budget)");
            }
            http_append_response(out, resp, keep,
                                 is_head ? std::optional<std::size_t>(declared)
                                         : std::nullopt);
            if (!keep) co_return true;
        }
    }

private:
    request_parser parser_;
    const router& router_;
    std::size_t handler_timeout_ms_ = 0;
    std::size_t served_ = 0;
};
