# packages/ — 同级包

所有包在目录和构建图上平级。目录分组不代表包含关系，依赖只由
`target_link_libraries` 和组件描述符的 `dependencies` 表达。

## 两类包

| 类型 | 定义方式 | 是否参与 `components` 选择 |
|---|---|---|
| 基础包 | `cboot_package(...)` | 否；随 `cboot` 一起安装导出 |
| 契约组件 | `cboot_component(...)` | 是；独立包 `cboot.<name>` |

基础包：`meta`、`json`、`config`、`core`、`log`、`aop`、`async`、`validation`、
`web`、`app`。
契约组件：`schedule`（固定延迟 / cron，贡献 hook，不贡献 bean）、
`orm`（通用 EntityManager / DSL）、`orm.postgres`（PostgreSQL 驱动）、
`orm.mysql`（MySQL 驱动）、`jwt`（HS256/RS256 校验）、
`auth`（登录态核心 / AuthService / AuthGuard / RBAC）、
`auth.memory`（进程内 TokenStore）、`auth.postgres`（PostgreSQL TokenStore）、
`cache`（缓存接口 `cache::Cache` + 进程内内存实现：TTL 惰性淘汰 + LRU
逐出，线程安全）、`cache.redis`（Redis 驱动，预留形态：`RedisCache :
Cache` 结构/配置/闭包就位，连接层待实际接入，操作 fail-loud）。
`auth_memory_component` 与 `auth_postgres_component` 二选一，提供 TokenStore。
`core` 特殊在职责（注解/DI 容器）和依赖位置，不是其他包的父目录。
`core` 依赖 `aop`（生命周期切面经 `aspect_chain`），`aop` 是叶子包、不反向
依赖，故 `packages/CMakeLists.txt` 中 `aop` 注册在 `core` 之前。

middleware 不新增描述符字段：中间件是 `[[=Bean{}]]` +
`[[=web::Middleware{...}]]` 的角色；应用启动时从 `app_beans_t` 收集。
`web` 包另导出可选 `cors_component`（来源白名单 / 预检 / 凭证），
不选则无 CORS 行为；`web` 的 `cboot.web.error` 提供全局 `ErrorHandler` +
`ErrorMapper`，由 `app` 在启动时自动安装。`log` 包的 `log_component`
负责读取 `log.*` 并装配 console/file/rolling sink；不选时默认 console
仍可用。

驱动组件用 `cboot_component` 的 `PACKAGE_NAME` 把 target 名与包名解耦：

```cmake
cboot_component(orm_postgres
    PACKAGE_NAME cboot.orm.postgres
    MODULES orm.postgres.cppm
    SOURCES src/postgres.cpp
    DEPENDS meta core config orm
    PACKAGE_DEPENDS cboot.orm PostgreSQL
)
```

target 是 `cboot::orm_postgres`，消费方 `find_package(cboot.orm.postgres)`。

## 包内布局

```text
packages/<name>/
├── CMakeLists.txt
├── <module>.cppm          # 模块接口单元
├── src/                   # 实现单元（可选）
├── test/                  # 包内测试（可选）
└── README.md
```

模块名保持 `cboot.<name>`；target 为 `cboot_<name>`，别名 `cboot::<name>`。

跨包回归测试在根 `test/`；包内冒烟测试放在 `packages/<name>/test/`，
通过 `TEST_SOURCES` 注册。

## 新增基础包

```cmake
# packages/<name>/CMakeLists.txt
cboot_package(<name>
    VERSION ${CBOOT_VERSION}   # 基础包共享 SDK 版本；可省略，默认同上
    MODULES <module>.cppm
    SOURCES src/<module>.cpp
    DEPENDS <direct-package>...
)
```

然后在 `packages/CMakeLists.txt` 按依赖顺序加一行。

## 新增契约组件

```cmake
# 独立构建时先找 cboot，并复用安装的 helper
find_package(cboot REQUIRED)
include("${cboot_CMAKE_DIR}/cbootComponent.cmake")

# packages/<name>/CMakeLists.txt
cboot_component(<name>
    VERSION 0.1.0
    MODULES <module>.cppm
    SOURCES src/<module>.cpp
    DEPENDS core config
    PACKAGE_DEPENDS cboot.<dependency-component>
    TEST_SOURCES test/<name>_smoke.cpp)
```

契约组件的 bean 必须放在组件自己的 namespace，描述符 `beans` /
`dependencies` 见 [docs/契约组件.md](../docs/契约组件.md)。
