/**
 * @file parser_fuzz.cpp
 * @brief HTTP 解析器 fuzz harness（语料回归 + 变异循环）
 *
 * cboot.web 的手写解析器是对外攻击面（任何客户端可喂任意字节）；本
 * harness 两层保障：
 *   1. 语料回归——argv[1] 指定语料目录，逐文件以三种方式喂入（全包 /
 *      随机切半包 / 逐字节滴灌），历史崩溃与畸形样本永不复发
 *   2. 变异循环——固定 seed 伪随机从内置种子变异（位翻转 / 字节替换 /
 *      截断 / 块插入 / CRLF 抖动），可复现；轮数固定保证 CI 时长稳定
 *
 * 断言口径：解析器对任意输入的 result（complete / need_more / error /
 * too_large）都是合法输出——harness 验证**内存安全 + 终止性**（不崩、
 * 不挂死），语义正确性由 proto_edge_smoke 等既有用例锁定。
 *
 * 用法：parser_fuzz [语料目录]（无参数 = 仅内置种子变异循环）
 */
import cboot.web.http;
import cboot.web.parser;
import cboot.web.routing;
import cboot.web.session;
import std;

namespace {

std::mt19937_64 rng(0xC0FFEE);             // 固定 seed：崩溃可复现

/** @brief 单包喂入：整段 feed 后 drain（need_more = 请求不完整，合法） */
void feed_whole(const std::string& data) {
    request_parser p;
    p.feed(data);
    parsed_request rq;
    p.next(rq);
}

/** @brief 半包喂入：随机切段逐段 feed，每段后 drain 一次（模拟分片） */
void feed_fragments(const std::string& data) {
    request_parser p;
    parsed_request rq;
    std::size_t pos = 0;
    while (pos < data.size()) {
        const std::size_t n =
            1 + static_cast<std::size_t>(rng() % 64);
        const std::size_t end = std::min(data.size(), pos + n);
        p.feed(std::string_view(data).substr(pos, end - pos));
        pos = end;
        p.next(rq);                            // need_more = 等待后续分片
    }
}

/** @brief 逐字节滴灌（最坏切分）后整段收尾 */
void feed_drip(const std::string& data) {
    request_parser p;
    parsed_request rq;
    const std::size_t drip =
        std::min<std::size_t>(data.size(), rng() % 32);
    for (std::size_t i = 0; i < drip; ++i) {
        p.feed(std::string_view(data).substr(i, 1));
        p.next(rq);
    }
    p.feed(std::string_view(data).substr(drip));
    p.next(rq);
}

/** @brief 会话层联动（空 router：路由 miss 路径同样不允许崩） */
void feed_session(const std::string& data) {
    router r;
    http_session s(r, 0);
    std::string out;
    std::size_t pos = 0;
    while (pos < data.size()) {
        const std::size_t n =
            1 + static_cast<std::size_t>(rng() % 128);
        const std::size_t end = std::min(data.size(), pos + n);
        s.on_bytes(std::string_view(data).substr(pos, end - pos), out,
                   false);
        pos = end;
    }
}

/** @brief 三种喂法 × 会话层，全部走一遍 */
void hammer(const std::string& data) {
    feed_whole(data);
    feed_fragments(data);
    feed_drip(data);
    feed_session(data);
}

/** @brief 内置种子（正常 + 畸形：协议边缘历史踩坑全覆盖） */
std::vector<std::string> builtin_seeds() {
    return {
        "GET /index.html HTTP/1.1\r\nHost: a\r\n\r\n",
        "POST /echo HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n\r\nhello",
        "POST /echo HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n"
        "\r\n5\r\nhello\r\n0\r\n\r\n",
        "POST /a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n"
        "\r\nffffffffffffffff\r\nab",
        "POST /a HTTP/1.1\r\nHost: a\r\nContent-Length: "
        "18446744073709551615\r\n\r\nab",
        "POST /a HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n"
        "Content-Length: 9\r\n\r\nhello",
        "POST /a HTTP/1.1\r\nHost: a\r\nContent-Length: 5\r\n"
        "Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
        "POST /a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: gzip\r\n\r\nxx",
        "POST /a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n"
        "\r\nzzz\r\nabc",
        "POST /a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n"
        "\r\n5\r\nhello\r\n0\r\nX-T: v\r\n\r\n",
        "POST /a HTTP/1.1\r\nHost: a\r\nExpect: 100-continue\r\n"
        "Content-Length: 4\r\n\r\nbody",
        "HEAD / HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET\r\n\r\n",
        "\r\n\r\n\r\n",
        "GET /%41=%%2F HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET /a?b=%ZZ&c=%2 HTTP/1.1\r\nHost: a\r\n\r\n",
        "GET /a HTTP/1.1\r\nHost: a\r\nContent-Length: -1\r\n\r\n",
        std::string("GET /") + std::string(9000, 'a') + " HTTP/1.1\r\n\r\n",
        "GET /a HTTP/1.1\r\nHost: a\r\n\r\nGET /b HTTP/1.1\r\nHost: a\r\n\r\n",
        "POST /a HTTP/1.1\r\nHost: a\r\nTransfer-Encoding: chunked\r\n"
        "\r\n0\r\n\r\nPOST /a HTTP/1.1\r\nHost: a\r\nContent-Length: 2"
        "\r\n\r\nhi",
    };
}

/** @brief 伪随机变异：位翻转 / 字节替换 / 截断 / 块插入 / CRLF 抖动 */
std::string mutate(const std::string& in) {
    std::string s = in;
    if (s.empty()) return s;
    const int rounds = 1 + static_cast<int>(rng() % 4);
    for (int r = 0; r < rounds && !s.empty(); ++r) {
        switch (rng() % 5) {
        case 0: {                              // 单 bit 翻转
            const std::size_t i = rng() % s.size();
            s[i] ^= static_cast<char>(1 << (rng() % 8));
            break;
        }
        case 1: {                              // 随机字节替换
            const std::size_t i = rng() % s.size();
            s[i] = static_cast<char>(rng() % 256);
            break;
        }
        case 2: {                              // 截断
            s.resize(rng() % s.size());
            break;
        }
        case 3: {                              // 块复制插入
            const std::size_t src = rng() % s.size();
            const std::size_t len =
                std::min<std::size_t>(s.size() - src, 1 + rng() % 32);
            s.insert(rng() % s.size(), s, src, len);
            break;
        }
        case 4: {                              // CRLF / 边界字节插入
            static constexpr std::string_view tokens[] = {
                "\r\n", "\r\n\r\n", "0\r\n\r\n", "ffffffff\r\n", ": ",
                "Transfer-Encoding: chunked\r\n", "Content-Length: 9\r\n",
                "%", "\x00", "\xff"};
            const std::size_t i = rng() % s.size();
            s.insert(i, tokens[rng() % std::size(tokens)]);
            break;
        }
        }
    }
    return s;
}

} // namespace

int main(int argc, char** argv) {
    const auto seeds = builtin_seeds();
    std::vector<std::string> corpus;

    // ── 1. 语料目录回归（argv[1] = 目录，逐文件读入）───────────────────
    if (argc > 1) {
        for (const auto& entry :
             std::filesystem::directory_iterator(argv[1])) {
            std::ifstream in(entry.path(), std::ios::binary);
            corpus.emplace_back(
                std::istreambuf_iterator<char>(in),
                std::istreambuf_iterator<char>());
        }
    }

    // ── 2. 语料原样 hammer（回归）+ 内置种子 hammer ────────────────────
    for (const auto& data : corpus) hammer(data);
    for (const auto& data : seeds) hammer(data);

    // ── 3. 变异循环（固定 seed，可复现；轮数固定保证 CI 时长稳定）─────
    for (int round = 0; round < 2000; ++round) {
        const std::string& base =
            seeds[rng() % seeds.size()];
        hammer(mutate(base));
    }

    std::println("PARSER FUZZ: PASS (corpus={} seeds={} rounds=2000)",
                 corpus.size(), seeds.size());
    return 0;
}
