/**
 * @file proto_edge_smoke.cpp
 * @brief 协议边缘冒烟测试（纯逻辑，无 socket）
 *
 * 覆盖（清单 3.1 协议边缘缺陷）：
 *   - Expect: 100-continue——头先到先回 interim 响应；body 随到不回；
 *     interim 只发一次
 *   - 请求体 Transfer-Encoding: chunked——多块解码 / 半包 / chunk 扩展 /
 *     trailer 丢弃 / 超限 413 / 与后续 pipelining 请求共存
 *   - HEAD——映射 GET 路由、剥 body 但保留 Content-Length；
 *     POST-only 路由 → 405；keep-alive 继续工作
 *   - CL / TE 冲突 → 400 并关闭连接（request smuggling 防护）；
 *     重复 Content-Length 值不同 → 400；TE 非 chunked → 400
 */
import cboot.web.http;
import cboot.web.routing;
import cboot.web.session;
import std;

/** @brief 测试控制器：GET 固定文本；POST 回显 body */
struct Api {
    [[=Get{"/json"}]]
    Response json() { return Response::text("hello world"); }

    [[=Post{"/echo"}]]
    Response echo(const Request& req) {
        return Response::text(std::string(req.body));
    }
};

/** @brief 统计 out 中 s 的出现次数（断言 interim 响应只发一次用） */
int count_of(const std::string& out, std::string_view s) {
    int n = 0;
    for (std::size_t i = 0; i + s.size() <= out.size(); ++i)
        if (out.compare(i, s.size(), s) == 0) ++n;
    return n;
}

int main() {
    router r;
    Api api;
    r.mount(api);
    http_session s(r, 0);
    std::string out;

    // ── 1. Expect: 100-continue：头先到 → 先回 100 Continue ─────────────
    out.clear();
    if (s.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\nContent-Length: 5\r\n"
                   "Expect: 100-continue\r\n\r\n", out, false))
        return 1;
    if (!out.starts_with("HTTP/1.1 100 Continue\r\n\r\n")) return 2;
    if (count_of(out, "HTTP/1.1 100 Continue") != 1) return 3;
    if (s.on_bytes("hello", out, false)) return 4;
    if (count_of(out, "HTTP/1.1 100 Continue") != 1) return 5;   // 仍只有一次
    if (!out.contains("HTTP/1.1 200")) return 6;
    if (!out.ends_with("hello")) return 7;                       // echo 回显 body

    // ── 2. Expect + body 一次到齐：不回 100（客户端无需等待场景）────────
    out.clear();
    if (s.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\nContent-Length: 5\r\n"
                   "Expect: 100-continue\r\n\r\nhello", out, false))
        return 10;
    if (!out.starts_with("HTTP/1.1 200")) return 11;
    if (count_of(out, "HTTP/1.1 100 Continue") != 0) return 12;

    // ── 3. chunked 请求体：多块解码拼接（5+1+5 = "hello world"）─────────
    out.clear();
    if (s.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n"
                   "5\r\nhello\r\n1\r\n \r\n5\r\nworld\r\n0\r\n\r\n",
                   out, false))
        return 20;
    if (!out.contains("HTTP/1.1 200")) return 21;
    if (!out.contains("hello world")) return 22;

    // ── 4. chunked 半包：分两次喂，第二次才出响应 ────────────────────────
    out.clear();
    if (s.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n",
                   out, false))
        return 30;
    if (out.contains("HTTP/1.1 200")) return 31;                 // 未完不出响应
    if (s.on_bytes("2\r\nok\r\n0\r\n\r\n", out, false)) return 32;
    if (!out.contains("HTTP/1.1 200")) return 33;
    if (!out.contains("hellook")) return 34;

    // ── 5. chunk 扩展与 trailer：扩展忽略、trailer 丢弃 ─────────────────
    out.clear();
    if (s.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                   "Transfer-Encoding: chunked\r\n\r\n"
                   "2;a=b\r\nhi\r\n0\r\nX-T: v\r\n\r\n", out, false))
        return 40;
    if (!out.contains("HTTP/1.1 200")) return 41;
    if (!out.contains("hi")) return 42;

    // ── 6. chunked 超限（0x100001 > 1 MB）→ 413 并关闭连接 ───────────────
    out.clear();
    const bool big_closed = s.on_bytes(
        "POST /echo HTTP/1.1\r\nHost: b\r\n"
        "Transfer-Encoding: chunked\r\n\r\n100001\r\naaaaaaaaaaaaaaaa",
        out, false);
    if (!out.contains("HTTP/1.1 413")) return 51;
    if (!big_closed) return 52;

    // ── 7. HEAD：映射 GET 路由；body 剥离但 Content-Length 保留 ─────────
    // （6 已 413 + close：真实场景下客户端重连，此处换新 session）
    http_session s2(r, 0);
    out.clear();
    if (s2.on_bytes("HEAD /json HTTP/1.1\r\nHost: b\r\n\r\n", out, false))
        return 60;
    if (!out.starts_with("HTTP/1.1 200")) return 61;
    if (!out.contains("Content-Length: 11")) return 62;          // "hello world"=11
    if (!out.ends_with("\r\n\r\n")) return 63;                   // 无 body
    if (s2.on_bytes("GET /json HTTP/1.1\r\nHost: b\r\n\r\n", out, false))
        return 64;                                               // keep-alive 仍工作
    if (count_of(out, "hello world") != 1) return 65;            // 仅 GET 的 body

    // ── 8. HEAD 到 POST-only 路由 → 405 + Allow ─────────────────────────
    out.clear();
    if (s2.on_bytes("HEAD /echo HTTP/1.1\r\nHost: b\r\n\r\n", out, false))
        return 70;
    if (!out.starts_with("HTTP/1.1 405")) return 71;
    if (!out.contains("Allow: POST")) return 72;

    // ── 9. CL/TE 同现 → 400 且关闭连接（smuggling 防护）─────────────────
    http_session s3(r, 0);
    out.clear();
    const bool closed = s3.on_bytes(
        "POST /echo HTTP/1.1\r\nHost: b\r\nContent-Length: 5\r\n"
        "Transfer-Encoding: chunked\r\n\r\n0\r\n\r\n", out, false);
    if (!out.contains("HTTP/1.1 400")) return 80;
    if (!closed) return 81;

    // ── 10. 重复 Content-Length 值不同 → 400 ────────────────────────────
    http_session s4(r, 0);
    out.clear();
    s4.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\nContent-Length: 5\r\n"
                "Content-Length: 9\r\n\r\nhello", out, false);
    if (!out.contains("HTTP/1.1 400")) return 90;

    // ── 11. TE 非 chunked（gzip）→ 400 ──────────────────────────────────
    http_session s5(r, 0);
    out.clear();
    s5.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\nTransfer-Encoding: gzip\r\n\r\nxxxx",
                out, false);
    if (!out.contains("HTTP/1.1 400")) return 95;

    // ── 12. chunked 与 pipelining 共存：consumed 精确，下一请求正常解析 ──
    http_session s6(r, 0);
    out.clear();
    if (s6.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                    "Transfer-Encoding: chunked\r\n\r\n2\r\nhi\r\n0\r\n\r\n"
                    "GET /json HTTP/1.1\r\nHost: b\r\n\r\n", out, false))
        return 100;
    if (count_of(out, "HTTP/1.1 200") != 2) return 101;
    if (!out.contains("hi")) return 102;
    if (count_of(out, "hello world") != 1) return 103;

    // ── 13. body 上限可配：小上限 → 413；未超 → 正常；0 = 不限 ──────────
    {
        http_session sl(r, 0, 64);         // 上限 64 字节
        out.clear();
        if (!sl.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                         "Content-Length: 100\r\n\r\n", out, false))
            return 110;                    // CL 100 > 64 → 413 且关闭
        if (!out.contains("HTTP/1.1 413")) return 111;

        http_session sl2(r, 0, 64);
        out.clear();
        if (sl2.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                         "Content-Length: 5\r\n\r\nhello", out, false))
            return 112;
        if (!out.contains("HTTP/1.1 200")) return 113;

        http_session su(r, 0, 0);          // 0 = 不限
        out.clear();
        if (su.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                        "Content-Length: 100\r\n\r\n" + std::string(100, 'a'),
                        out, false))
            return 114;
        if (!out.contains("HTTP/1.1 200")) return 115;

        http_session sc(r, 0, 16);         // chunked 累计同样受上限约束
        out.clear();
        if (sc.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                        "Transfer-Encoding: chunked\r\n\r\n"
                        "2\r\nhi\r\n2\r\nhi\r\n2\r\nhi\r\n0\r\n\r\n", out,
                        false))
            return 116;                    // 累计 6 < 16：放行不关闭
        if (!out.contains("HTTP/1.1 200")) return 117;

        http_session sc2(r, 0, 3);         // 上限 3：第二块累计 4 > 3
        out.clear();
        if (!sc2.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                          "Transfer-Encoding: chunked\r\n\r\n"
                          "2\r\nhi\r\n2\r\nhi\r\n0\r\n\r\n", out, false))
            return 118;
        if (!out.contains("HTTP/1.1 413")) return 119;
    }

    // ── 14. 回绕防护：body_limit 不限 + 接近 SIZE_MAX 的声明值不越界 ────
    {
        http_session su2(r, 0, 0);         // 0 = 不限（上限即 SIZE_MAX）
        out.clear();
        // CL 巨大值：avail 分步比较前 he + 4 + cl 回绕曾误判"数据已够"
        if (su2.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                         "Content-Length: 18446744073709551615\r\n\r\n",
                         out, false))
            return 120;                    // need_more：不产出响应不关闭
        if (!out.empty()) return 121;

        http_session sc3(r, 0, 0);
        out.clear();
        // chunk size = SIZE_MAX：size + 2 回绕曾绕过数据量检查
        if (sc3.on_bytes("POST /echo HTTP/1.1\r\nHost: b\r\n"
                         "Transfer-Encoding: chunked\r\n\r\n"
                         "ffffffffffffffff\r\nab", out, false))
            return 122;
        if (!out.empty()) return 123;
    }

    std::println("PROTO EDGE SMOKE: PASS");
    return 0;
}
