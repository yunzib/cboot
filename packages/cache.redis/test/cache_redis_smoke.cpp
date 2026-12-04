/**
 * @file cache_redis_smoke.cpp
 * @brief cboot.cache.redis 驱动组件冒烟测试（预留形态）
 *
 * 覆盖：
 *   - RedisCache : Cache 接口绑定（派生类解析贯通）
 *   - 业务消费方注入 Cache&（与内存版同款消费代码，组件二选一互换点）
 *   - 预留形态 fail-loud：所有操作抛"实际接入未完成"（不静默空值）
 *   - configure 保存连接配置（接入层读取点）
 *   - 组件闭包：cache_redis_component 经 application 装配
 */
import cboot.app;
import cboot.cache;
import cboot.cache.redis;
import std;

namespace {

bool check(bool ok, int code) {
    if (ok) return true;
    std::println("CACHE REDIS SMOKE: FAIL at {}", code);
    return false;
}

/** @brief 业务消费方（与内存版测试同款代码——组件二选一的互换点） */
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

} // namespace

struct RedisCacheApp : application<RedisCacheApp> {
    using components = type_list<cache_redis_component>;
};

int main(int argc, char**) {
    cache::RedisCache rc;
    cache::Cache& cache = rc;

    // ── 1. 接口绑定：派生 bean 赋给 Cache*（DI 同款解析）────────────────
    cache::Cache* iface = &rc;
    if (!check(iface != nullptr, 1)) return 1;

    // ── 2. 预留形态 fail-loud：全部操作抛出（不静默空值）────────────────
    bool threw = false;
    try { (void)cache.get("k"); } catch (const std::exception& e) {
        threw = std::string_view(e.what()).contains("not wired yet");
    }
    if (!check(threw, 2)) return 2;

    threw = false;
    try { cache.put("k", "v"); } catch (const std::exception&) { threw = true; }
    if (!check(threw, 3)) return 3;

    threw = false;
    try { (void)cache.erase("k"); } catch (const std::exception&) { threw = true; }
    if (!check(threw, 4)) return 4;

    threw = false;
    try { (void)cache.stats(); } catch (const std::exception&) { threw = true; }
    if (!check(threw, 5)) return 5;

    // ── 3. configure：连接配置保存（接入层读取点）───────────────────────
    rc.configure(cache::RedisProps{.host = "redis.internal", .port = 6380});
    if (!check(rc.props().host == "redis.internal" && rc.props().port == 6380, 6))
        return 6;

    // ── 4. 业务消费方注入接口：调用穿透到 fail-loud（换组件不改业务的
    //    验证点——同款 ProfileService 代码在内存版下正常工作）─────────────
    ProfileService svc(cache);
    threw = false;
    try { svc.save("u1", "p"); } catch (const std::exception&) { threw = true; }
    if (!check(threw, 7)) return 7;

    // ── 5. 组件闭包：cache_redis_component 经 application 装配 ──────────
    if (argc > 200) return RedisCacheApp{}.run();

    std::println("CACHE REDIS SMOKE: PASS");
    return 0;
}
