/**
 * @file stream_smoke.cpp
 * @brief 流式响应 session 级冒烟（P2-10，纯逻辑无 socket）
 *
 * 覆盖：
 *   - chunked 组帧：头块（TE: chunked + Connection）+ 数据块 + 终止块
 *   - SSE write_event：data 行组帧、Content-Type 覆盖
 *   - 流式响应不进 out（resp 不序列化）；keep-alive 复用继续服务下一请求
 *   - 未写任何数据 → 头块不发，按返回的 Response 正常响应（回退路径）
 *   - 声明 response_stream& 但无 sink（直连 dispatch）→ 500 fail-loud
 *   - 流中途异常 → 无法回错误响应，断开连接（无终止块）
 *   - Connection: close 请求 → 流式头块带 close，处理完断开
 */
import cboot.web.http;
import cboot.web.routing;
import cboot.web.session;
import cboot.web.stream;
import std;

/** @brief 记录全部 enqueued 字节的假 sink（buffered 恒 0 = 无背压） */
class mem_sink final : public web::chunk_sink {
public:
    void enqueue(std::string_view b) override { data_.append(b); }
    std::size_t buffered() const override { return 0; }
    std::string_view data() const { return data_; }
    void clear() { data_.clear(); }

private:
    std::string data_;
};

/** @brief 测试控制器：流式 chunked / SSE / 非流式 / 中途异常各一路 */
struct Api {
    [[=Get{"/chunked"}]]
    Response chunked(web::response_stream& out) {
        out.write("hello ");
        out.write("world");
        return Response::text("");        // 流式模式下返回值不序列化
    }

    [[=Get{"/sse"}]]
    Response sse(web::response_stream& out) {
        out.set_content_type("text/event-stream");
        for (int i = 0; i < 3; ++i)
            out.write_event(std::to_string(i));
        return Response::text("");
    }

    [[=Get{"/plain"}]]
    Response plain() { return Response::text("plain"); }

    [[=Get{"/boom"}]]
    Response boom(web::response_stream& out) {
        out.write("partial");
        throw std::runtime_error("mid-stream failure");
    }
};

int main() {
    router r;
    Api api;
    r.mount(api);
    mem_sink sink;
    http_session s(r, 0);
    std::string out;

    // ── 1. chunked 组帧：头块 + 两块 + 终止块，全走 sink ─────────────────
    out.clear();
    sink.clear();
    if (s.on_bytes("GET /chunked HTTP/1.1\r\nHost: b\r\n\r\n", out, false, &sink))
        return 1;
    if (!out.empty()) return 2;                     // 流式不序列化 resp → out 空
    const std::string_view got = sink.data();
    const std::string_view head =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Transfer-Encoding: chunked\r\nConnection: keep-alive\r\n"
        "Keep-Alive: timeout=15\r\n\r\n";
    if (!got.starts_with(head)) return 3;
    if (!got.contains("6\r\nhello \r\n")) return 4;
    if (!got.contains("5\r\nworld\r\n")) return 5;
    if (!got.ends_with("0\r\n\r\n")) return 6;      // 终止块

    // ── 2. keep-alive：同一连接继续服务非流式请求（resp 走 out）─────────
    if (s.on_bytes("GET /plain HTTP/1.1\r\nHost: b\r\n\r\n", out, false, &sink))
        return 10;
    if (!out.contains("Content-Length: 5")) return 11;
    if (!out.contains("plain")) return 12;
    if (sink.data() != got) return 13;              // 非流式不碰 sink

    // ── 3. SSE：Content-Type 覆盖 + data 行组帧 ─────────────────────────
    out.clear();
    sink.clear();
    if (s.on_bytes("GET /sse HTTP/1.1\r\nHost: b\r\n\r\n", out, false, &sink))
        return 20;
    if (!sink.data().contains("Content-Type: text/event-stream")) return 21;
    if (!sink.data().contains("9\r\ndata: 0\n\n\r\n")) return 22;
    if (!sink.data().contains("9\r\ndata: 2\n\n\r\n")) return 23;
    if (!sink.data().ends_with("0\r\n\r\n")) return 24;

    // ── 4. 未写数据 → 头块不发，按返回 Response 正常回（回退路径）───────
    // （handler 未声明流参数，普通路由；sink 传了但不使用）
    out.clear();
    sink.clear();
    if (s.on_bytes("GET /plain HTTP/1.1\r\nHost: b\r\n\r\n", out, false, &sink))
        return 30;
    if (!out.starts_with("HTTP/1.1 200")) return 31;
    if (!sink.data().empty()) return 32;            // sink 未被触碰

    // ── 5. 声明流参数但无 sink（直连 dispatch）→ 500 fail-loud ──────────
    out.clear();
    if (s.on_bytes("GET /chunked HTTP/1.1\r\nHost: b\r\n\r\n", out, false))
        return 40;
    if (!out.starts_with("HTTP/1.1 500")) return 41;

    // ── 6. 流中途异常：dispatch 全局错误层转 500（不逃出）→ session 依据
    //    "流已开始 + 状态码 ≥ 400" 判定流断裂 → 断开连接，无终止块 ────────
    {
        Response direct = r.dispatch("GET", "/boom", "", {});
        if (direct.status != 500) return 55;
    }
    out.clear();
    sink.clear();
    if (!s.on_bytes("GET /boom HTTP/1.1\r\nHost: b\r\n\r\n", out, false, &sink))
        return 50;
    if (!out.empty()) return 51;                    // 无法回错误响应
    if (!sink.data().contains("7\r\npartial\r\n")) return 52;
    if (sink.data().ends_with("0\r\n\r\n")) return 53;   // 无终止块

    // ── 7. Connection: close 请求 → 流式头块带 close，处理完断开 ────────
    out.clear();
    sink.clear();
    if (!s.on_bytes("GET /chunked HTTP/1.1\r\nHost: b\r\nConnection: close\r\n\r\n",
                    out, false, &sink))
        return 60;
    if (!sink.data().contains("Connection: close\r\n")) return 61;
    if (sink.data().contains("Keep-Alive")) return 62;

    std::println("STREAM SMOKE: PASS");
    return 0;
}
