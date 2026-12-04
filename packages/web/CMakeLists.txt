# ============================================================================
# cboot.web — 路由 + 嵌入式 HTTP 服务器
#
# 依赖：core（run 糖的 DI）/ json（body DTO）/ meta（反射基建）
#       validation（body 字段校验）
# 平台：Windows（winsock2）；server.cppm 全局模块片段包含系统头
# ============================================================================
cboot_package(web
    VERSION ${CBOOT_VERSION}
    TIER runtime
    # access.cppm：request_id + 访问日志（依赖 log 的 MDC/logger、json 转义）
    # ratelimit.cppm：固定窗口限流中间件（依赖 metrics 计数）
    # stream.cppm：流式响应 chunk_sink / response_stream（P2-10；依赖 async 协程）
    MODULES http.cppm parser.cppm stream.cppm session.cppm middleware.cppm access.cppm error.cppm cors.cppm ratelimit.cppm routing.cppm server.cppm
    SOURCES src/routing.cpp src/server.cpp src/iocp.cpp src/epoll.cpp
    DEPENDS aop async core json log meta validation
)

if(WIN32)
    # winsock2（PUBLIC：测试/消费方的回环客户端也需链接）
    target_link_libraries(cboot_web PUBLIC ws2_32)
endif()
