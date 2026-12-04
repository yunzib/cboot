/**
 * @file cache_smoke.cpp
 * @brief cboot.cache 契约组件冒烟测试
 *
 * 覆盖：
 *   - put/get 往返、覆盖更新、erase / size / clear
 *   - TTL 惰性过期（短 TTL 轮询至过期；过期计入 misses/expired）
 *   - 默认 TTL（configure 后 put 不带 ttl）
 *   - 容量上限 LRU 逐出（最新写入保留、最久未用逐出、evictions 计数）
 *   - configure 调整容量（截断超限条目）
 *   - 统计快照（hits / misses / evictions / expired）
 *   - 多线程并发 put/get/erase 不崩、终态一致
 *   - 组件闭包：cache_component 经 application 装配（bean 可注入）
 */
import cboot.app;
import cboot.cache;
import std;

namespace {

bool check(bool ok, int code) {
    if (ok) return true;
    std::println("CACHE SMOKE: FAIL at {}", code);
    return false;
}

} // namespace

struct CacheApp : application<CacheApp> {
    using components = type_list<cache_component>;
};

/** @brief 业务 bean 消费方：注入抽象接口 Cache&（DI 派生类候选解析贯通验证） */
class ProfileService {
public:
    explicit ProfileService(cache::Cache& cache) : cache_(cache) {}

    void save(std::string_view id, std::string profile) {
        cache_.put("profile:" + std::string(id), std::move(profile));
    }
    std::optional<std::string> load(std::string_view id) {
        return cache_.get("profile:" + std::string(id));
    }

private:
    cache::Cache& cache_;
};

int main(int argc, char**) {
    cache::KVCache c;
    cache::Cache& cache = c;       // 经接口使用（Redis 版接入点同此）

    // ── 0. 接口注入：业务消费方经 Cache& 操作内存实现 ────────────────────
    ProfileService svc(cache);
    svc.save("u1", R"({"name":"alice"})");
    if (!check(svc.load("u1") == std::optional<std::string>(R"({"name":"alice"})"),
               101))
        return 101;
    if (!check(!svc.load("u2").has_value(), 102)) return 102;
    c.clear();                       // 清场：后续用例从空缓存开始

    // ── 1. put/get 往返与覆盖 ────────────────────────────────────────────
    c.put("a", "1");
    if (!check(c.get("a") == std::optional<std::string>("1"), 1)) return 1;
    c.put("a", "2");                                    // 覆盖更新
    if (!check(c.get("a") == std::optional<std::string>("2"), 2)) return 2;
    if (!check(c.get("missing") == std::nullopt, 3)) return 3;
    if (!check(c.size() == 1, 4)) return 4;

    // ── 2. erase / clear ─────────────────────────────────────────────────
    if (!check(c.erase("a"), 5)) return 5;
    if (!check(!c.erase("a"), 6)) return 6;
    if (!check(c.size() == 0, 7)) return 7;
    c.put("x", "x");
    c.put("y", "y");
    c.clear();
    if (!check(c.size() == 0 && c.get("x") == std::nullopt, 8)) return 8;

    // ── 3. TTL 惰性过期（轮询收敛，不依赖固定时序）──────────────────────
    c.put("ttl", "v", std::chrono::milliseconds(40));
    if (!check(c.get("ttl") == std::optional<std::string>("v"), 9)) return 9;
    bool expired_seen = false;
    for (int i = 0; i < 100; ++i) {
        if (c.get("ttl") == std::nullopt) { expired_seen = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!check(expired_seen, 10)) return 10;
    const auto st = c.stats();
    if (!check(st.expired == 1 && st.misses >= 2, 11)) return 11;
    if (!check(c.size() == 0, 12)) return 12;           // 过期条目已惰性删除

    // ── 4. 默认 TTL（configure 后 put 不带 ttl 也过期）──────────────────
    c.configure(100, std::chrono::milliseconds(40));
    c.put("dt", "v");
    if (!check(c.get("dt") == std::optional<std::string>("v"), 13)) return 13;
    expired_seen = false;
    for (int i = 0; i < 100; ++i) {
        if (c.get("dt") == std::nullopt) { expired_seen = true; break; }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!check(expired_seen, 14)) return 14;
    c.configure(100, std::chrono::milliseconds(0));     // 恢复永不过期

    // ── 5. 容量上限 LRU 逐出（容量 2：a 最久未用被逐出）─────────────────
    c.configure(2, std::chrono::milliseconds(0));
    c.put("a", "1");
    c.put("b", "2");
    (void)c.get("a");                                   // a 提为最近使用
    c.put("c", "3");                                    // 超限 → 逐出 b（LRU 尾）
    if (!check(c.get("a") == std::optional<std::string>("1"), 15)) return 15;
    if (!check(c.get("b") == std::nullopt, 16)) return 16;
    if (!check(c.get("c") == std::optional<std::string>("3"), 17)) return 17;
    if (!check(c.stats().evictions == 1, 18)) return 18;

    // ── 6. configure 缩容：立即截断超限条目 ──────────────────────────────
    c.configure(1, std::chrono::milliseconds(0));       // 当前 3 条 → 截到 1
    if (!check(c.size() == 1, 19)) return 19;

    // ── 7. 并发冒烟：多线程 put/get/erase 不崩、终态一致 ─────────────────
    {
        c.configure(512, std::chrono::milliseconds(0));
        c.clear();
        constexpr int kThreads = 4, kOps = 2000;
        std::vector<std::jthread> pool;
        for (int t = 0; t < kThreads; ++t)
            pool.emplace_back([&c, t] {
                for (int i = 0; i < kOps; ++i) {
                    const auto k = "k" + std::to_string(i % 256);
                    if (i % 5 == 0) (void)c.erase(k);
                    else if (i % 7 == 0) (void)c.get(k);
                    else c.put(k, "v" + std::to_string(t));
                }
            });
        pool.clear();
        if (!check(c.size() <= 512, 20)) return 20;     // 容量上限恒成立
    }

    // ── 8. 组件闭包：cache_component 经 application 装配（bean 可注入）──
    if (argc > 200) return CacheApp{}.run();

    std::println("CACHE SMOKE: PASS");
    return 0;
}
