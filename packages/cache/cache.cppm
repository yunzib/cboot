export module cboot.cache;

import std;
import cboot.core.annotations;   // Bean（组件 bean 契约）
import cboot.meta.reflect;       // type_list（组件描述符）

/**
 * @file cache.cppm
 * @brief 进程内 KV 缓存契约组件（cboot.cache）
 *
 * 定位：仓库内最小缓存 bean 组件；Redis 等外部缓存
 * 后续以同接口的驱动组件扩展（对齐 orm / orm.postgres 的分层方式）。
 *
 * 能力与边界：
 *   - value 为 std::string：结构化对象请经 JSON 序列化后存放（v1 不做
 *     模板化 value——跨模块模板 bean 的实例化点难以约束）
 *   - TTL 惰性淘汰（get 命中时检查）；容量上限按 LRU 逐出（front 最近使用）
 *   - 全操作持单 mutex（临界区均为短内存操作；不区分读写锁——命中率
 *     场景 get 也需移动 LRU，写锁更简单且足够）
 *   - 零配置依赖：默认容量 10000、默认不过期；configure() 由应用在
 *     启动期显式调整（可从 cache.* 配置读取后调用）
 *
 * 应用选择：
 *   using components = type_list<cache_component>;
 *   之后业务 bean 构造器注入 cache::KVCache& 即用。
 */

export namespace cache {

/** @brief 缓存运行统计（快照值，非原子引用） */
struct cache_stats {
    std::uint64_t hits = 0;       // get 命中（含过期前的有效命中）
    std::uint64_t misses = 0;     // get 未命中（键不存在或已过期）
    std::uint64_t evictions = 0;  // 容量上限逐出（LRU 尾部）
    std::uint64_t expired = 0;    // 惰性过期删除
};

/** @brief string_view 异构查找（免构造 string 键查询；C++20 透明哈希约定） */
struct sv_hash {
    using is_transparent = void;
    std::size_t operator()(std::string_view s) const noexcept {
        return std::hash<std::string_view>{}(s);
    }
};

struct sv_eq {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept {
        return a == b;
    }
};

/**
 * @brief 进程内 KV 缓存（组件唯一 bean）
 *
 * 线程安全：全部公开操作可多 worker 并发调用。
 */
class [[=Bean{}]] KVCache {
public:
    KVCache() = default;

    /**
     * @brief 运行期调整容量与默认 TTL（仅启动期调用）
     *
     * max_entries 为 0 时按 1 处理（容量至少 1）；调整后立即按新上限
     * 截断超限条目。
     */
    void configure(std::size_t max_entries,
                   std::chrono::milliseconds default_ttl) {
        std::lock_guard lk(mu_);
        max_entries_ = max_entries == 0 ? 1 : max_entries;
        default_ttl_ = default_ttl;
        trim_locked();
    }

    /**
     * @brief 写入（存在则更新值与 TTL 并提为最近使用）
     *
     * ttl 非正数时取默认 TTL；默认 TTL 也非正数 → 永不过期。
     */
    void put(std::string_view key, std::string value,
             std::chrono::milliseconds ttl = {}) {
        std::lock_guard lk(mu_);
        const auto eff = ttl > std::chrono::milliseconds::zero()
                             ? ttl : default_ttl_;
        const auto expires = eff > std::chrono::milliseconds::zero()
                                 ? std::chrono::steady_clock::now() + eff
                                 : time_point::max();
        if (auto it = map_.find(key); it != map_.end()) {
            it->second->value = std::move(value);
            it->second->expires_at = expires;
            lru_.splice(lru_.begin(), lru_, it->second);   // 提为最近使用
            return;
        }
        lru_.push_front(entry{std::string(key), std::move(value), expires});
        map_.emplace(lru_.front().key, lru_.begin());
        trim_locked();
    }

    /**
     * @brief 读取（值拷贝返回）；命中提为最近使用，过期条目惰性删除
     */
    std::optional<std::string> get(std::string_view key) {
        std::lock_guard lk(mu_);
        auto it = map_.find(key);
        if (it == map_.end()) {
            ++misses_;
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() > it->second->expires_at) {
            lru_.erase(it->second);
            map_.erase(it);
            ++misses_;
            ++expired_;
            return std::nullopt;
        }
        ++hits_;
        lru_.splice(lru_.begin(), lru_, it->second);       // 提为最近使用
        return it->second->value;
    }

    /** @brief 删除；返回是否存在 */
    bool erase(std::string_view key) {
        std::lock_guard lk(mu_);
        auto it = map_.find(key);
        if (it == map_.end()) return false;
        lru_.erase(it->second);
        map_.erase(it);
        return true;
    }

    /** @brief 条目数（含未访问的已过期条目——惰性淘汰，size 不扫描） */
    std::size_t size() const {
        std::lock_guard lk(mu_);
        return map_.size();
    }

    /** @brief 清空（统计保留——观测口径为组件终身累计） */
    void clear() {
        std::lock_guard lk(mu_);
        map_.clear();
        lru_.clear();
    }

    /** @brief 统计快照 */
    cache_stats stats() const {
        std::lock_guard lk(mu_);
        return cache_stats{hits_, misses_, evictions_, expired_};
    }

private:
    struct entry {
        std::string key;      // 冗余存键：LRU 节点删除时反查 map 需要
        std::string value;
        std::chrono::steady_clock::time_point expires_at;   // max = 永不过期
    };
    using time_point = std::chrono::steady_clock::time_point;
    using lru_list = std::list<entry>;

    /** @brief 容量截断：从 LRU 尾部（最久未用）逐出至 size <= max */
    void trim_locked() {
        while (map_.size() > max_entries_) {
            map_.erase(lru_.back().key);
            lru_.pop_back();
            ++evictions_;
        }
    }

    lru_list lru_;    // front = 最近使用
    std::unordered_map<std::string, lru_list::iterator, sv_hash, sv_eq> map_;
    std::size_t max_entries_ = 10'000;
    std::chrono::milliseconds default_ttl_{};   // 0 = 永不过期
    mutable std::mutex mu_;
    std::uint64_t hits_ = 0;
    std::uint64_t misses_ = 0;
    std::uint64_t evictions_ = 0;
    std::uint64_t expired_ = 0;
};

} // namespace cache

/**
 * @brief 契约组件描述符：贡献进程内 KV 缓存 bean
 *
 * 应用选择：
 *   using components = type_list<cache_component>;
 */
export struct cache_component {
    static constexpr bean_name name{"cache"};
    using beans = type_list<cache::KVCache>;
    using dependencies = type_list<>;
};
