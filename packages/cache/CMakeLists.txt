# ============================================================================
# cboot.cache — 进程内 KV 缓存契约组件
#
# 贡献：cache::KVCache bean（TTL 惰性淘汰 + LRU 容量逐出，线程安全）。
# 独立包 cboot.cache；应用通过 components 选择后生效。
# 外部缓存（Redis 等）后续以同接口驱动组件扩展（对齐 orm 分层）。
# ============================================================================
cboot_component(cache
    TIER contract
    VERSION 0.1.0
    MODULES cache.cppm
    DEPENDS meta core
    TEST_SOURCES test/cache_smoke.cpp
)

# 测试要校验组件描述符/闭包；缓存库本身不依赖 app。
if(TARGET cboot_cache_test)
    target_link_libraries(cboot_cache_test PRIVATE cboot_app)
endif()
