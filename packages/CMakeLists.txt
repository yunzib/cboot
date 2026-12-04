# ============================================================================
# packages/CMakeLists.txt — 同级包注册表
#
# 只负责 add_subdirectory 和开关；包的模块、依赖、安装、测试都在各自
# packages/<name>/CMakeLists.txt 中声明。
# 目录平级；依赖由 target_link_libraries 表达，不用目录嵌套。
# ============================================================================

# ── 基础包 ──────────────────────────────────────────────────────────────
# 随 cboot 一起安装导出；不参与应用 components 选择。
add_subdirectory(meta)
add_subdirectory(json)
add_subdirectory(config)
add_subdirectory(aop)       # 叶子包；core.context 的生命周期切面依赖它
add_subdirectory(core)
add_subdirectory(log)
add_subdirectory(async)
add_subdirectory(validation)
add_subdirectory(web)
add_subdirectory(app)

# ── 契约组件 ────────────────────────────────────────────────────────────
# 独立包 + 独立导出 + components 选择；新增组件时先建目录，再在这里注册。
# 组件 target 始终构建；是否装配由应用 components 决定。
add_subdirectory(schedule)
add_subdirectory(orm)
add_subdirectory(orm.postgres)
add_subdirectory(orm.mysql)
add_subdirectory(jwt)
add_subdirectory(auth)
add_subdirectory(auth.postgres)
add_subdirectory(cache)     # 进程内 KV 缓存（TTL + LRU，线程安全）
add_subdirectory(cache.redis)   # Redis 缓存驱动（预留形态，连接层待接入）
add_subdirectory(openapi)   # OpenAPI 3.0 文档（dev 端点 /openapi.json）
