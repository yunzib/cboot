# ============================================================================
# cboot.cache.redis — Redis 缓存驱动契约组件（预留形态）
#
# 贡献：RedisProps（配置）、RedisCache（cache::Cache 的 Redis 后端壳）。
# 依赖：抽象接口包 cboot.cache。连接层（hiredis / 自实现 RESP）待实际
# 接入时补齐（接入清单见 cache.redis.cppm 模块注释）；当前操作 fail-loud。
# 包名 cboot.cache.redis；target 名 cboot::cache_redis。
# ============================================================================

# 实际接入时启用（ hiredis 查找；自实现 RESP 则无需外部依赖）：
# find_package(hiredis QUIET)
# if(NOT hiredis_FOUND)
#     message(STATUS "cboot.cache.redis: hiredis not found; skipping component")
#     return()
# endif()

cboot_component(cache_redis
    PACKAGE_NAME cboot.cache.redis
    TIER contract
    VERSION 0.1.0
    MODULES cache.redis.cppm
    DEPENDS meta core cache
    PACKAGE_DEPENDS cboot.cache
    TEST_SOURCES test/cache_redis_smoke.cpp
)

# 组件测试校验闭包与注入贯通；需链接接口包与 app。
if(TARGET cboot_cache_redis_test)
    target_link_libraries(cboot_cache_redis_test PRIVATE cboot_cache cboot_app)
endif()
