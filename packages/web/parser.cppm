export module cboot.web.parser;

import std;

/**
 * @brief 增量 HTTP/1.1 请求解析器（协议核心，传输层无关）
 *
 * 零拷贝语义（性能关键）：
 *   - parsed_request 的 method/target/body 均为指向内部缓冲的 **string_view**
 *   - next() 只定位、不消费；调用方处理完（路由派发/响应）后调用 consume(n)
 *     才从缓冲头部移除——试图在这些视图仍被使用时保持数据有效
 *   - 单遍大小写不敏感头部扫描（content-length / transfer-encoding /
 *     connection / expect），零分配
 *
 * 语义：
 *   - 支持 pipelining：next() 循环取尽缓冲中的完整请求；残留数据保留
 *   - 定界：头部以 CRLFCRLF 结束；body 以 Content-Length 界定，
 *     或 Transfer-Encoding: chunked 逐块解码（拼进内部 scratch，
 *     视图仍指向解析器——有效期契约与 CL 路径一致）
 *   - Expect: 100-continue：头块已完整而 body 未到齐时置 continue_pending_
 *     标记，调用方经 take_continue_pending() 取走后先发 interim 响应
 *   - 限额：头部 64 KB / body 上限可配（server.body_limit，缺省 1 MB、
 *     0 = 不限；超出返回 too_large，由调用方回 413）
 *   - 连接复用：HTTP/1.1 默认 keep-alive；`Connection: close` 关闭
 *   - smuggling 防护：Content-Length 与 Transfer-Encoding 同现 → error
 *     （调用方回 400）；重复 Content-Length 值不同同样拒绝；
 *     Transfer-Encoding 不含 chunked（如 gzip）→ error（不支持的编码）
 */

/** @brief 解析产出的请求视图（视图有效期：到 consume() 之前） */
export struct parsed_request {
    std::string_view method;      // 视图 → 解析器缓冲
    std::string_view target;      // 原始 target（路径 + query）
    std::string_view headers;     // 原始 header 块（请求行之后、空行之前）
    std::string_view body;        // 原始 body（chunked 时为解码后的连续视图）
    std::size_t consumed = 0;     // 本请求占用字节数（处理完传给 consume）
    bool keep_alive = true;       // 连接复用意愿（版本 + Connection 头）
};

export class request_parser {
public:
    static constexpr std::size_t max_header_bytes = 64 * 1024;
    static constexpr std::size_t default_body_limit = 1024 * 1024;

    enum class result { complete, need_more, error, too_large };

    /** @brief body 上限（字节）；0 = 不限。缺省 1 MB（安全默认） */
    explicit request_parser(std::size_t body_limit = default_body_limit)
        : body_limit_(body_limit == 0 ? std::size_t(-1) : body_limit) {}

    /** @brief 追加到达的字节（可任意切分） */
    void feed(std::string_view data) { buf_.append(data); }

    /**
     * @brief 取走"应回 100 Continue"标记（一次性）
     *
     * Expect: 100-continue 且头块已完整而 body 未到齐时，next() 置位本标记
     * 并返回 need_more；调用方取走后向客户端发送 interim 响应，让客户端
     * 立即继续发 body。取走即清除——同一次等待不会重复发送。
     */
    bool take_continue_pending() noexcept {
        const bool v = continue_pending_;
        continue_pending_ = false;
        return v;
    }

    /** @brief 尝试定位下一个完整请求（不消费缓冲） */
    result next(parsed_request& out) {
        const std::size_t he = buf_.find("\r\n\r\n", pos_);
        if (he == std::string::npos) {
            if (buf_.size() - pos_ > max_header_bytes) return result::too_large;
            return result::need_more;   // 头块未完整：不置 100 标记
        }
        const std::string_view head(buf_.data() + pos_, he - pos_);
        const std::size_t sp1 = head.find(' ');
        const std::size_t sp2 = sp1 == std::string_view::npos
                              ? std::string_view::npos : head.find(' ', sp1 + 1);
        if (sp2 == std::string_view::npos) return result::error;

        // 单遍头扫描（content-length / transfer-encoding / connection / expect）
        const header_info hi = scan_headers(head);

        // smuggling 防护：CL 与 TE 同现 → 拒绝；重复 CL 值不同 → 拒绝
        if (hi.cl_conflict || (hi.has_content_length && hi.has_te))
            return result::error;
        // TE 存在但不含 chunked（如 gzip）：不支持的传输编码 → 拒绝
        if (hi.has_te && !hi.te_chunked) return result::error;

        // body 提取：chunked 逐块解码，CL 直接视图
        if (hi.has_te) {
            std::size_t end = 0;
            const result cr = parse_chunked(he + 4, end, out);
            if (cr != result::complete) {
                if (cr == result::need_more && hi.expect_continue)
                    continue_pending_ = true;
                return cr;
            }
            out.method = head.substr(0, sp1);
            out.target = head.substr(sp1 + 1, sp2 - sp1 - 1);
            const std::size_t first_crlf = head.find("\r\n");
            out.headers = first_crlf == std::string_view::npos
                ? std::string_view{}
                : head.substr(first_crlf + 2);
            out.consumed = end - pos_;
        } else {
            const std::size_t cl = hi.content_length;
            if (cl > body_limit_) return result::too_large;
            // 头块后的实际可用字节分步比较（不做加法——cl 接近 SIZE_MAX
            // 时 he + 4 + cl 回绕会误判"数据已够"→ 越界视图）
            const std::size_t avail = buf_.size() - (he + 4 - pos_);
            if (avail < cl) {
                if (hi.expect_continue) continue_pending_ = true;
                return result::need_more;
            }
            out.method = head.substr(0, sp1);
            out.target = head.substr(sp1 + 1, sp2 - sp1 - 1);
            const std::size_t first_crlf = head.find("\r\n");
            out.headers = first_crlf == std::string_view::npos
                ? std::string_view{}
                : head.substr(first_crlf + 2);
            out.body = std::string_view(buf_.data() + he + 4, cl);
            out.consumed = he + 4 + cl - pos_;
        }
        // HTTP/1.1 默认 keep-alive；Connection 头显式给出时以其为准
        const bool http11 = head.substr(sp2 + 1, 8) == "HTTP/1.1";
        out.keep_alive = hi.has_connection ? !hi.connection_close : http11;
        return result::complete;
    }

    /**
     * @brief 处理完成后消费已解析的字节
     *
     * 性能关键（pipelining）：**不做每请求 erase**（否则剩余缓冲反复搬移，
     * 一次 8KB 读含数十个请求时是 O(n²)）。改为消费偏移；仅当缓冲排空或
     * 已消费过半且超过阈值时才压缩一次（均摊 O(1)）。
     * 压缩发生在 dispatch 返回之后——此时请求视图已不再被使用。
     */
    void consume(std::size_t n) {
        pos_ += n;
        if (pos_ == buf_.size()) {
            buf_.clear();
            pos_ = 0;
        } else if (pos_ > 4096 && pos_ > buf_.size() / 2) {
            buf_.erase(0, pos_);
            pos_ = 0;
        }
    }

    /** @brief 尚未消费的字节数（用于超时/背压判断） */
    std::size_t pending_bytes() const { return buf_.size() - pos_; }

private:
    std::size_t body_limit_ = default_body_limit;  // 字节（SIZE_MAX = 不限）
    std::string buf_;
    std::size_t pos_ = 0;      // 已消费前缀偏移（不搬移，accepted）
    std::string chunked_body_; // chunked 请求体的解码 scratch（复用，避免每请求分配）
    bool continue_pending_ = false;   // Expect: 100-continue 待 interim 响应

    // ── 头部扫描：单遍、大小写不敏感、零分配 ──
    // 性能关键：算术小写化（无 libc 调用）+ 一次遍历收集全部需要的头，
    // 而不是每个头单独 ifind（否则每请求数十次 std::tolower 调用）。

    static char lower_ascii(char c) {
        return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
    }

    /** @brief line 是否以 name + ':' 开头（大小写不敏感） */
    static bool header_name_is(std::string_view line, std::string_view name) {
        if (line.size() <= name.size()) return false;
        if (line[name.size()] != ':') return false;
        for (std::size_t i = 0; i < name.size(); ++i)
            if (lower_ascii(line[i]) != name[i]) return false;
        return true;
    }

    /** @brief 值中是否含 token（大小写不敏感子串）——close / chunked / 100-continue 用 */
    static bool value_contains(std::string_view val, std::string_view token) {
        for (std::size_t i = 0; i + token.size() <= val.size(); ++i) {
            bool m = true;
            for (std::size_t k = 0; k < token.size(); ++k)
                if (lower_ascii(val[i + k]) != token[k]) { m = false; break; }
            if (m) return true;
        }
        return false;
    }

    struct header_info {
        std::size_t content_length = 0;
        bool has_content_length = false;
        bool cl_conflict = false;      // 重复 Content-Length 且值不同（或非法值）
        bool has_te = false;           // Transfer-Encoding 出现
        bool te_chunked = false;       // 值含 "chunked"（大小写不敏感）
        bool has_connection = false;
        bool connection_close = false;
        bool expect_continue = false;  // Expect: 100-continue
    };

    /**
     * @brief 单遍扫描头部各行，收集所需头
     * （跳过请求行；无分配；行数通常 1–4）
     */
    static header_info scan_headers(std::string_view head) {
        header_info hi;
        std::size_t line = head.find("\r\n");
        while (line != std::string_view::npos && line + 2 < head.size()) {
            const std::size_t next = head.find("\r\n", line + 2);
            const std::size_t end = next == std::string_view::npos ? head.size() : next;
            const std::string_view hline = head.substr(line + 2, end - line - 2);

            if (header_name_is(hline, "content-length")) {
                std::size_t v = 15;    // 跳过 "content-length:"
                while (v < hline.size() && (hline[v] == ' ' || hline[v] == '\t')) ++v;
                std::size_t parsed = 0;
                const auto [ptr, ec] = std::from_chars(
                    hline.data() + v, hline.data() + hline.size(), parsed);
                if (ec != std::errc{}) {
                    hi.cl_conflict = true;     // 非法值：按冲突拒绝
                } else {
                    if (hi.has_content_length && parsed != hi.content_length)
                        hi.cl_conflict = true; // 重复且值不同：拒绝
                    hi.content_length = parsed;
                    hi.has_content_length = true;
                }
            } else if (header_name_is(hline, "transfer-encoding")) {
                hi.has_te = true;
                std::size_t v = 18;    // 跳过 "transfer-encoding:"
                while (v < hline.size() && (hline[v] == ' ' || hline[v] == '\t')) ++v;
                if (value_contains(hline.substr(v), "chunked"))
                    hi.te_chunked = true;
            } else if (header_name_is(hline, "connection")) {
                hi.has_connection = true;
                std::size_t v = 11;    // 跳过 "connection:"
                while (v < hline.size() && (hline[v] == ' ' || hline[v] == '\t')) ++v;
                if (value_contains(hline.substr(v), "close"))
                    hi.connection_close = true;
            } else if (header_name_is(hline, "expect")) {
                std::size_t v = 7;     // 跳过 "expect:"
                while (v < hline.size() && (hline[v] == ' ' || hline[v] == '\t')) ++v;
                // 仅处理 100-continue；其他 Expectation 忽略（不回 417）
                if (value_contains(hline.substr(v), "100-continue"))
                    hi.expect_continue = true;
            }
            line = next;
        }
        return hi;
    }

    /**
     * @brief chunked 请求体解码（RFC 9112 §7.1）
     *
     * 从 start（头部结束处）逐块解析：size 行（hex，";ext" 忽略）→ 数据 →
     * CRLF，直到 0 块；trailer 块整体丢弃。数据拼进 chunked_body_（复用
     * scratch），out.body 指向它——有效期契约与 CL 路径一致（consume 前）。
     * 半包时返回 need_more（下次 feed 后从 size 行重放——chunked 请求
     * 低频且单块通常一次到齐，可接受）。
     *
     * @param[out] end_out complete 时为请求总结束偏移（含终止 CRLF）
     */
    result parse_chunked(std::size_t start, std::size_t& end_out,
                         parsed_request& out) {
        chunked_body_.clear();
        std::size_t p = start;
        for (;;) {
            const std::size_t eol = buf_.find("\r\n", p);
            if (eol == std::string::npos) return result::need_more;
            std::size_t k = p;
            while (k < eol && buf_[k] == ' ') ++k;      // 容忍前导空白
            std::size_t size = 0;
            const auto [ptr, ec] = std::from_chars(
                buf_.data() + k, buf_.data() + eol, size, 16);
            // hex 后接 ";chunk-ext" 合法（扩展忽略）
            const bool size_ok = ec == std::errc{}
                && (ptr == buf_.data() + eol || ptr == buf_.data() + k
                    || (ptr < buf_.data() + eol && *ptr == ';'));
            if (!size_ok || ptr == buf_.data() + k)
                return result::error;                    // 非法 size 行
            p = eol + 2;
            if (size == 0) {
                // 终止：紧随空行（无 trailer）或 trailer 块后的空行
                if (buf_.size() - p >= 2 && buf_[p] == '\r' && buf_[p + 1] == '\n') {
                    end_out = p + 2;
                } else {
                    const std::size_t term = buf_.find("\r\n\r\n", p);
                    if (term == std::string::npos) return result::need_more;
                    end_out = term + 4;
                }
                break;
            }
            // size 单独判限（size + 2 / size + 累计在 size 接近 SIZE_MAX
            // 时回绕会绕过上限检查 → 越界 append）
            if (size > body_limit_
                || chunked_body_.size() + size > body_limit_)
                return result::too_large;
            // 数据与 CRLF 分步比较（避免 size + 2 回绕）
            if (buf_.size() - p < size) return result::need_more;
            if (buf_.size() - p - size < 2) return result::need_more;
            chunked_body_.append(buf_.data() + p, size);
            p += size;
            if (buf_[p] != '\r' || buf_[p + 1] != '\n')
                return result::error;                    // 数据后必须 CRLF
            p += 2;
        }
        out.body = chunked_body_;
        return result::complete;
    }
};
