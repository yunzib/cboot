# ============================================================================
# cboot.openapi — OpenAPI 3.0 文档契约组件
#
# 贡献：Endpoint bean（GET /openapi.json）+ 生成 hook（启动期从容器类型
# 提取路由 / DTO 反射生成文档）；仅 dev profile 提供，非 dev 恒 404。
# 独立包 cboot.openapi；应用通过 components 选择，不选零成本。
# ============================================================================
cboot_component(openapi
    TIER contract
    VERSION 0.1.0
    MODULES openapi.cppm
    DEPENDS meta core json validation web
    TEST_SOURCES test/openapi_smoke.cpp
)

# 组件测试校验闭包 / 文档生成；需链接 app（application 装配验证）。
if(TARGET cboot_openapi_test)
    target_link_libraries(cboot_openapi_test PRIVATE cboot_app)
endif()
