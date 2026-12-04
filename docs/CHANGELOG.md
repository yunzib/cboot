# 更新日志

# 0.2.1 — 2026-12-04

### 变更（bean 自动扫描容量自适应）
- 自动发现的 bean 数量上限从固定 128 改为**按实际数量物化**：两遍
  扫描（第一遍候选计数 O(k)、第二遍去重填充按数定容）——无人为上限，
  下游模板展开按实际 bean 数走（不再按定容量空转，小应用编译更快）。
  编译时长随 bean 数线性增长，数量本身不设限。
- 组件 bean 清单校验的去重集合改 consteval 内 transient 容器，同删
  128 容量检查；`scan_capacity` 常量移除。
- 新增 130-bean 正面用例锁定自适应行为（编译期精确计数断言）。

### 新增（解析器 fuzz）
- 解析器 fuzz harness：语料回归（25 件语料——正常样本 + 畸形样本，含
  协议边缘历史踩坑：chunked 长度不符 / CL-TE 冲突 / 重复 CL / TE 非
  chunked / 越界声明值等）+ 固定 seed 变异循环（位翻转 / 字节替换 /
  截断 / 块插入 / CRLF 抖动，2000 轮可复现）；四种喂入方式（整包 /
  随机分片 / 逐字节滴灌 / 会话层联动）；断言口径为内存安全 + 终止性
  （解析器对任意输入的 result 均合法），语义正确性由既有用例锁定。
- 修复解析器两处整型回绕漏洞（fuzz 审查发现）：body_limit = 不限
  （0）配置下，`Content-Length` 接近 SIZE_MAX 时 `he + 4 + cl` 回绕
  会误判"数据已够"产生越界视图；chunk size 接近 SIZE_MAX 时
  `size + 2` 与累计值回绕会绕过上限检查产生越界 append——均改为
  分步比较（先判单值上限、再分步比数据量与 CRLF），并加回绕回归用例
  （不布局限 + 巨大声明值 → need_more，不产出响应不关闭）。

### 新增（日志异步 sink）
- `logging::async_sink`：有界队列 + 后台写线程——`write` 仅入队
  （契约：line 是视图，入队即复制），队列满丢弃并计数（`dropped()`），
  调用方永不阻塞，IO 线程不被慢输出（file / 网络 sink）拖住；`flush`
  等待已入队条目全部写出（2s 有界超时，backend 卡死不无限挂起调用方）。
- 停机序列（线程池停机同款纪律）：置位 → notify → 排空队列 →
  backend flush → join——已入队未写出的条目在退出前全部落给 backend；
  单写线程消费，顺序保持。
- 配置键 `log.async`（默认 false）/ `log.async_capacity`（默认 8192）：
  `log_component` 装配时每个 backend（console / file）各自包一层
  async_sink，慢输出互不拖累。

### 新增（请求体上限可配置）
- `server.body_limit`：单请求 body 上限（字节）从固定 1 MB 改为配置项，
  超出 → 413 并关闭连接；`0 = 不限`。Content-Length 声明检查与
  chunked 累计检查同用该上限，`server_config` → `backend_start` →
  三后端连接 → 解析器全链贯通。

### 新增（CSRF 防护）

### 新增（缓存组件）
- 契约组件 `cboot.cache`：抽象接口 `cache::Cache` + 内存实现
  `cache::KVCache`（final）——put/get/erase/size/clear/stats；TTL 惰性
  淘汰（get 命中时检查），容量上限按 LRU 逐出（默认 10000，`configure`
  运行期调整，属内存实现属性不在接口）；value 为 std::string（结构化
  对象经 JSON 序列化后存放）；全操作线程安全；默认不过期、零配置依赖。
- 业务 bean 构造器注入 `cache::Cache&`（DI 派生类候选解析绑定实现
  bean），缓存实现组件按部署形态二选一、业务代码零改动；接口只收窄
  共性操作，介质特性走具体类型逃生口；同步阻塞口径（Redis 实现
  handler 内调用配合 offload 隔离）。
- 契约组件 `cboot.cache.redis`（Redis 驱动，预留形态）：`RedisCache`
  完整实现 `cache::Cache` 接口 + `RedisProps` 连接配置（host/port/
  password/db/超时/键前缀）；连接层（hiredis 或自实现 RESP）待实际
  接入，当前操作 fail-loud（不静默空值），模块注释含接入工作清单
  （命令映射 / INFO stats 统计映射 / 键前缀隔离 / 真连接集成测试口径）；
  `cache_redis_component` 与 `cache_component` 二选一，同时选择在
  基类参数解析处编译期报错。
- 应用经 `components = type_list<cache_component>` 或
  `<cache_redis_component>` 选择；独立包 `find_package(cboot.cache)` /
  `find_package(cboot.cache.redis)` 可消费。

### 新增（流式响应 P2-10）
- 流式响应：handler 声明 `web::response_stream&` 参数逐块下发，首次
  `write` 发头块（`Transfer-Encoding: chunked`），handler 返回后补终止块；
  `write_event` 产出 SSE 事件（`data: ...\n\n`）；未写数据则回退为普通
  响应。三后端接入：threads 阻塞写（天然背压）、IOCP pending + 异步写、
  epoll pending + 尽力刷新；缓冲超 256 KB 断开（fail-loud，挂起式背压
  待 dispatch 协程化）。流中途异常（转 4xx/5xx）→ 截断连接。
- 新模块 `cboot.web.stream`：`response_stream`（handler 侧 API）+
  `chunk_sink`（连接写路径抽象缝，三后端各一实现）。

### 新增（协议边缘）
- `Expect: 100-continue`：头块已完整而 body 未到齐时先回
  `HTTP/1.1 100 Continue` interim 响应（curl 等 HTTP/1.1 客户端发
  >1KB body 不再固定等待约 1s）；body 随请求一次到齐或 interim
  已发不重复发送。
- 请求体 `Transfer-Encoding: chunked` 解码：增量逐块解析（size 行 hex、
  `;chunk-ext` 忽略、trailer 丢弃），数据拼入复用 scratch、视图契约与
  Content-Length 路径一致；半包支持、超限 413、与 pipelining 共存。
- `HEAD` 方法：按 RFC 9110 映射到 GET 路由执行，响应剥离 body 但保留
  GET 的 `Content-Length`；POST-only 路由 → 405 + Allow。
- request smuggling 防护：`Content-Length` 与 `Transfer-Encoding` 同现
  → 400 并关闭连接；重复 `Content-Length` 值不同 → 400；
  `Transfer-Encoding` 不含 chunked（如 gzip）→ 400。

### 新增（CSRF 防护）
- Cookie 传输认证的 CSRF double-submit 防护，随 `token_cookie` 配置
  自动生效：登录时随 token cookie 下发 `csrf_cookie`（默认
  `cboot_csrf`，随机值、非 HttpOnly——前端读取后放 `X-CSRF-Token` 头），
  logout 成对清除（`Max-Age=0`）。
- `AuthGuard` 对经 Cookie 传输认证的写方法（POST/PUT/DELETE/PATCH）
  要求 `X-CSRF-Token` 头与 cookie 值一致（常量时间比较），不一致 →
  `403 auth.csrf`，检查在 RBAC 之前（不泄露角色信息）；`Authorization`
  头传输（浏览器不自动携带自定义头，天然免疫）、幂等方法 GET/HEAD/
  OPTIONS、public 路由不检查；`csrf_cookie` 置空关闭。

### 新增（OpenAPI 文档组件）
- 契约组件 `cboot.openapi`：启动期（全部 bean 构造后）编译期扫描
  控制器路由注解与 DTO 反射，生成 OpenAPI 3.0 文档，经内置端点
  `GET /openapi.json` 提供；仅 dev profile 暴露，非 dev 恒 404
  （对齐 /beans 门禁语义）。
- 路由提取为组件自扫（编译期读 `[[=Get]]` 等注解），cboot.web 源码
  零改动。paths：method + path、summary（控制器.方法）、路径参数
  （段名 + integer/number/string）、JSON body 聚合体（$ref）；
  同 path 多 method 合并同一键。
- schemas：聚合体 DTO 递归展开（optional 去壳 / vector→array /
  嵌套聚合 $ref / 枚举按 string）；`NotBlank` → required、
  `Range` → minimum/maximum；query 参数与响应结构不可知，不生成。
- handler 参数绑定口径与路由一致：Request / request_context /
  response_stream 框架注入参数不进文档。
- 应用经 `components = type_list<openapi_component>` 选择（不选零
  成本）；独立包 `find_package(cboot.openapi)` 可消费。

### 新增（Linux 平台运行级验证）
- Linux（Ubuntu 26.04 + GCC 16.2 源码安装 + CMake 4.3.2）全量构建/测试通过：
  Debug/Release 双树 ctest 40/40——**epoll 后端 5 项运行级用例首次真跑**
  （`web_server`/`backpressure`/`handler_timeout`/`drain`/`offload` 的
  `_epoll` 变体；此前仅桩头语法级编译验证）。线程后端、协程、DI、JSON、
  配置、AOP、认证、日志等其余 35 项与 Windows 结果一致。
- 测试跨平台 socket 兼容层 `test/web/test_socket.h`：winsock 守卫宏 +
  `SOCKET/INVALID_SOCKET/closesocket` 在 POSIX 映射为 `int/-1/close`；
  读超时按平台封装（Windows DWORD 毫秒 / POSIX timeval）；POSIX 忽略
  SIGPIPE、Windows 静态 WSAStartup。web 5 个回环用例与 bench 改用该头，
  引擎后端按平台映射（`kEngineIo`：Win=iocp / Linux=epoll），变体
  target/test 名随平台后缀区分（`CBOOT_ENGINE_SUFFIX`）。
- `backend_select_smoke` 双平台化：Linux 侧补 iocp 反向用例（选择未编译
  后端须明确报错 `unknown io backend`，与 Windows 侧 epoll 报错对称）。
- `config_smoke` 环境变量写入按平台分支（`_putenv_s` / `setenv`）。

### 变更（内部，外部行为与配置不变）
- web threads 后端 POSIX 实现（`src/server.cpp`）：socket 超时按平台封装
  （`set_socket_timeout`：SO_RCVTIMEO/SO_SNDTIMEO 的 DWORD/timeval 分支）；
  `select` nfds 取 `ls+1`（POSIX 语义，winsock 忽略，两平台同写）；
  发送统一 `MSG_NOSIGNAL`（POSIX；对已关闭对端写退化为 EPIPE 而非杀进程）；
  新增平台缝 `net_shutdown_send`（SD_SEND / SHUT_WR 半关闭）。
  `server.cppm` 全局片段在 POSIX 侧补 `SOCKET/SD_*` 口径（GMF 不跨单元共享，
  impl 单元同款重复声明）。
- IOCP 后端（`src/iocp.cpp`)在非 Windows 编译为空实现单元（`#if _WIN32`
  包住全部实体；`backend_for` 仅 Windows 分支引用 iocp 符号，无未定义引用）。
- ORM 方言访问器返回类型显式限定为 `orm::dialect`（`DataSource::dialect` /
  `session::dialect` / `EntityManager::dialect`）：类内先用类型后声明同名
  成员触发 GCC16 `-Wchanges-meaning`（permerror，两平台同为错误），
  限定名绕开成员查找歧义，签名语义不变。
- 构建口径：`-static`（完整静态运行时）限定 Windows——Linux 侧静态 glibc
  与 libpq/OpenSSL/MySQL 动态库冲突；POSIX 改 `-static-libstdc++
  -static-libgcc`（单目录分发、免 LD_LIBRARY_PATH），`--allow-multiple-definition`
  与 `stdc++exp` 两平台保持。CMakePresets 新增 `gcc-linux` /
  `gcc-linux-release`（编译器路径 `$env{HOME}/.local/gcc-16.2`）。
- 验证（Linux Debug/Release）：负面用例 16/16 全部按预期编译失败；
  Release 安装 SDK + `examples/standalone` 外部消费（`find_package(cboot)`）
  构建、`/health` 200、访问日志、SIGTERM 优雅停机（watcher → stop →
  PreDestroy 逆序）实测 code=0 退出、端口释放。

# 0.2.0 — 2026-12-03

### 新增（执行模型：handler offload）
- 业务执行器 `cboot.async::executor`：固定线程池（Vyukov MPMC 有界环 +
  spin-then-block + 溢出队列），`schedule(job, keepalive, resume_mu)` 返回
  可 co_await 的 task——job 在池线程执行、完毕后**持连接锁**恢复等待协程
  （协程随线程迁移，响应序列化与写发起在池线程上进行）；`drain` /
  `shutdown` / `inflight` 观测。
- IO 线程与业务执行分离：新配置 `server.offload_workers`（缺省 0 =
  内联 dispatch 旧行为；N = 固定池；仅 iocp/epoll 后端生效，threads
  后端每连接独立线程恒内联）。**缺省内联是实测取舍**：offload 使
  流水线吞吐下降约 40%（同机对拍 2.3–2.6M → 1.3–1.5M req/s，见
  `docs/性能测试.md` §5.3）——存在慢 handler 的服务显式开启换隔离性，
  池建议 = `server.workers`（池小于它时池即吞吐上限）。
  停机排空与执行器联动：stop 序列先 `executor::drain(grace)` 等在飞
  handler 完毕。验收：`offload_smoke` / `offload_iocp_smoke`（慢 handler
  执行中，并发快请求 <300ms 返回；旧模型下排队等满 1s）。
- epoll 后端重写为 reactor + 每连接协程（与 IOCP 后端同构）：就绪事件
  持 conn.mu 唤醒连接协程（"恢复者持锁"纪律全仓库统一），offload /
  停机排空 / 会话层全部复用；连接寿命由 shared_ptr + offload 闭包强
  引用保证。Linux 分支经桩头语法级编译验证，运行级验证随 P2-1b。

### 变更（内部重构，外部行为与配置不变）
- web 传输后端接口统一收口：`detail` 层 `iocp_handle` / `epoll_handle`
  两套平行句柄归一为 `backend_handle` + `backend_ops` 函数表
  （`create` / `run` / `stop` / `destroy`，入口级调用，不在热路径）；
  `server::run()` / `stop()` / 析构由 if 分发改查表单点分发。
  后端内部实现（IOCP 完成模型 / epoll 就绪模型）零改动。
- 平台启动代码下沉：`WSAStartup` / `WSACleanup` / `closesocket` /
  `shutdown` 等平台调用从 `server` 类收进 `detail::net_startup` /
  `net_teardown` / `net_close_socket` / `net_shutdown_both`
  （Windows 实现于 `src/server.cpp`，POSIX 分支已预备）。
- 停机序列固化为三后端统一口径：置位 → 停 accept → 排空 → 销毁。
- 函数表预留观测缝 `backend_stats`（`active_conns` / `accepted_conns`
  指针槽位，默认空），供后续连接数/在途请求指标接入。
- 验证：Debug/Release 双树 ctest 全绿（含 Windows 下选 epoll
  的明确报错路径）；IOCP 基线不回退（流水线 plain ~2.1M /
  json ~2.1–2.4M req/s，顺序 65–93k，均在基线波动区间）。

### 新增
- 停机排空（三后端）：SIGTERM 后停止 accept，等**在途请求处理完毕**
  才退出——IOCP worker/sweeper 排空期继续驱动完成包、空闲连接立即
  关闭（宽限由 sweeper 兜底）；epoll 主循环排空期继续驱动事件；
  threads 后端 stop 时把空闲 keep-alive 连接的 recv 等待缩至 200ms
  （不 shutdown 在途连接，响应照常发送）。宽限期新配置
  `server.shutdown_grace_ms`（默认 30000，0 = 立即关闭）；排空期
  响应带 `Connection: close`（session 层已有语义）。验收：
  `drain_smoke` / `drain_iocp_smoke`（慢请求停机后响应仍完整送达）。
- 连接观测：三后端连接计数统一回填 server 原子（建连 +1 / 关闭 -1，
  `backend_start.stats` 缝注入）；`/metrics` 新增
  `cboot_web_connections_active`（gauge）与
  `cboot_web_connections_accepted_total`（counter）——HPA 扩缩容依据。
  app 级 `metrics_endpoint` 直读 server 访问器渲染，零新模块依赖。
- k8s 部署示例：`examples/k8s/deployment.yaml`——Deployment（三探针、
  资源、`CB_` 环境变量、`terminationGracePeriodSeconds` 与
  `shutdown_grace_ms` 对齐说明）+ HPA（连接数指标 + 缩容稳定窗口）；
  使用手册停机一节同步排空语义与对齐要求。

# 0.2.0 — 2026-11-28

### 新增
- 请求关联层 `cboot.web.access`：内建 `AccessLog` 全局中间件
  （顺序 -950，ErrorHandler 外层）——request_id 解析/生成（复用合法
  `X-Request-Id`，否则 32 位十六进制随机值）、响应头回写、
  `request_context` 属性与日志 MDC 注入、单行 JSON 访问日志
  （method/path/status/duration_ms/request_id/route，404/405 记录
  最终状态码）；`application` 启动时自动安装；关闭走
  `log.logger_levels` 的 `cboot.web.access` 前缀覆盖。
- 指标注册表 `cboot.core.metrics`：`counter` / `histogram`（固定桶、
  累积口径、原子无锁观测）/ `gauge`（原子 double），进程级单例
  `metrics::global()`、Prometheus 文本格式渲染（名称排序、系列终身有效）。
- schema 迁移 `cboot.orm.migration`：`MigrationRunner`（Flyway 前进式子集）
  ——版本表 `cboot_schema_version`（version UNIQUE/description/applied_ms）、
  按版本升序执行未应用脚本、脚本与版本行同事务、失败回滚并抛带版本号的
  `orm::error`、重复启动幂等、多实例并发靠版本行唯一约束防重复执行；
  `orm_component` 贡献 `MigrationRunner` bean。
- k8s 三探针端点：`GET /livez`（恒 200，不看依赖）、
  `GET /readyz`（依赖健康 200 READY / 503 NOT_READY + reason）、
  `GET /startupz`（恒 200，容器构造完成），随 `/health` 自动挂载。
- POSIX 优雅停机：`SIGTERM` / `SIGINT` → 自管道 → 看门线程调用
  `server::stop()`（信号处理器仅 `write`，async-signal-safe）；
  Windows 控制台事件路径不变。
- 请求限流 `cboot.web.ratelimit`：`RateLimiter` 固定窗口中间件
  （route/client_ip/route_ip/global 维度、`remote_addr` 属性或
  X-Forwarded-For/X-Real-IP 推断客户端、429 + Retry-After、
  `web_rate_limited_total` 指标、可注入时钟）。
- 双 token 认证：`auth::token_pair`、`session.kind`（access/refresh）、
  `AuthService::login_pair/refresh/logout_pair`、`refresh_timeout_s` /
  `rotate_refresh` 配置；refresh 轮换、种类隔离（refresh 不能当请求
  凭证）；`PgTokenStore` 增补 `kind` 列并自动给旧表 ALTER。
- ORM 驱动连接池借出前活性校验：空闲超过 `idle_probe_s`（新配置，
  默认 30，0 关闭）时一次真实探测（PG 空查询往返 / MySQL
  `mysql_ping`）+ 本地状态检查；死连接销毁重建（池容量不变）。
- ORM 观测：慢 SQL 日志（`slow_query_ms` 新配置，默认 200，
  0 关闭；`cboot.orm.pg` / `cboot.orm.mysql` logger，SQL 截 256 字符）
  与指标系列 `orm_pool_connections`{dialect,state} /
  `orm_pool_reconnects_total` / `orm_queries_total` /
  `orm_query_duration_ms`{dialect}（`cboot.core.metrics` 注册表）。
- 内建指标端点 `GET /metrics`：请求系列 `http_requests_total`
  {method,route,status 大类} 与 `http_request_duration_ms`
  {method,route}（404 记 route="-" 防标签爆炸，系列指针按方法+路由
  缓存）+ 应用 gauge（cboot_beans/startup_ms/uptime_ms）。
- 生命周期切面：`join_point` / `call_info.point`、
  `context(with_lifecycle_aspects, cfg, 切面...)` 把每个 bean 的
  `PostConstruct` / `PreDestroy` 包进 `aspect_chain`；
  `App::lifecycle_aspects` / `app_lifecycle_t` 接入应用引导。
- 方法级切面选择：切面 Bean `[[=web::Aspect{"name"}]]`、路由/控制器级
  `[[=web::UseAspect{"name"}]]`、注册表协议 `web::AspectRegistry`、
  `mount_routes()`；类级对全部路由生效、方法级追加、重名去重，
  层次为全局 → 类级 → 方法级；未注册名 / 无注册表 mount 均编译错。

### 变更
- `PreDestroy` 抛异常改为隔离并记录（原先析构路径抛出即 terminate）。
- `cboot.core` 依赖 `cboot.aop`（`packages/CMakeLists.txt` 中 aop 先于 core）。

### 修复
- 空 bean 清单 `context<>` 无法编译（零长度数组取下标）。
- `aspect_chain` 持引用元素时构造失败（`std::move` → `std::forward`）。

### 测试
- 40 项 ctest，Debug/Release 全绿；新增 `lifecycle_aspect_smoke` /
  `method_aspect_smoke`，负面用例增至 16 个。

# 0.1.0 — 2026-11-23

### 新增
- 通用 ORM 方言抽象 `dialect` 与 MySQL 驱动 `cboot.orm.mysql`
  （`MysqlProps` / `MysqlDataSource` / `mysql_component`）。
- DTO 校验基础包 `cboot.validation`：`NotBlank` / `Range` 注解、
  `validate` / `validate_or_throw`；HTTP body 绑定失败返回 400 +
  字段错误列表。
- 请求中间件：`web::Middleware` Bean 角色、全局/路由级链、
  `Request` headers、`request_context`、`OPTIONS`。
- 认证组件：`cboot.auth` 登录态（opaque token、AuthService、
  Memory/PostgreSQL TokenStore、路由策略、认证事件）；`cboot.jwt`
  独立提供 HS256/RS256 校验。
- ORM 事务 `EntityManager::transaction` + 固定连接 `session`；
  原生 SQL `query<T>` 按结果列名映射，驱动 statement 暴露列元数据。
- 认证 RBAC：`RequireRole` / `RequireScope` 方法级/控制器级注解、
  `auth_policy_hook` 策略合并、403 与 `authorization_failed` 事件。
- 认证传输与续期：`token_cookie` Cookie 回退、`attach_cookie` /
  `clear_cookie`；`active_timeout_s` 滑动续期与 `TokenStore::touch`。
- CORS：可选 `cors_component`（来源白名单/通配、预检 204、方法/
  请求头校验、凭证与暴露头）。
- 全局错误层 `cboot.web.error`：`error_info` / `ErrorHandler` /
  `ErrorMapper`，统一 404/405、校验 400、认证 401/403、handler 500；
  `request_context::get<T>()`；AuthGuard 改为抛结构化 `web::error`。
- 日志 `cboot.log`：`logging::logger` / sink / text/JSON / MDC；
  可选 `log_component` 支持 console/file/rolling、级别覆盖；
  app 启动日志与 ErrorHandler 5xx 日志接入。
- 配置源：CLI `--key=value` / `--config`、`CB_` 环境变量，优先级
  CLI > env > JSON；配置绑定错误聚合全部非法键。
- `cboot.auth.postgres`：`PgTokenStore`（表 `cboot_auth_sessions`）；
  auth 拆分核心 / memory / postgres TokenStore 组件。

### 重构
- ORM 拆分为通用层 `cboot.orm` 与驱动 `cboot.orm.postgres` /
  `cboot.orm.mysql`，通用层不再链接数据库客户端。
- 组件构建支持 `PACKAGE_NAME`，驱动 target 与包名解耦。
- 基础包 `cboot_package` 支持 `VERSION`（默认 `CBOOT_VERSION`），
  安装配置显式导出 `cboot_VERSION` / `CBOOT_VERSION`。

# 0.1.0 — 2026-11-22

### 新增
- 契约组件装配：`Component` / `components` / `dependencies`、编译期闭包、
  组件 `hooks`、`app_beans_t` / `app_hooks_t`。
- 定时任务拆为契约组件 `cboot.schedule`，支持固定延迟和 5/6 段 cron 表达式。
- 契约组件 `cboot.orm`（PostgreSQL/libpq）：`Table` / `Column` / `Id` 实体元数据、
  CRUD、类型安全 select/update/delete DSL（含 IN/LIKE/ILIKE）、连接池与 health；
  `db` 配置的 password 支持留空 / `${PGPASSWORD}` / 环境变量。
- 编译期 DI：`[[=Bean{}]]`、构造器注入、拓扑排序、生命周期与编译期诊断。
- `[[=Named{"name"}]]` 同基类多实例；`[[=Value{"key"}]]` 标量配置注入。
- `[[=Profile{"name"}]]` 条件装配：`cboot.profiles.active` 控制 bean 是否构造/挂载。
- JSON：反射绑定/流式序列化；`std::map` / `std::unordered_map<std::string,V>`
  ↔ object；`json::value` 直接读写；`json::codec<T>` 自定义类型编解码；
  解析错误带行/列，嵌套深度默认 128（`parse_options` 可调）。
- JSON 配置、REST 路由、编译期 AOP、协程 handler。
- `[[=EventListener{}]]` + `ctx.publish` / 注入 `event_publisher`：同步事件派发、
  顺序稳定、异常隔离、可接切面。
- 内建 `/health`（200/503 + JSON）与 `/beans`（仅 dev）；`health_registry` 可标记 DOWN。
- threads / IOCP / epoll 三后端：keep-alive、pipelining、背压、超时、优雅停机。
- `application<App>` 自动发现、`find_package(cboot)`。

### 重构
- 目录平铺：`modules/` + `src/` → `packages/<pkg>/`；每个包自带
  `CMakeLists.txt`、模块接口单元与 `src/`。
- 新增 `cboot_package()` / `cboot_component()` 与包配置模板；
  基础包统一导出 `CbootTargets`，契约组件可独立 `find_package(cboot.<name>)`。
- 公共 target 统一为 `cboot::<name>`；移除旧 `cboot::cboot_*` 兼容名。
- 模块安装到 `share/cboot/modules/<pkg>/`；模块 provider 必须直接链接。

### 性能
- 流水线 1.25M plaintext / 0.94M JSON（1 worker），2.11M / 2.07M（8 worker）。
- 小 JSON 响应零堆分配；同级 Java 对照每核 +13% / +17%。

### 修复
- IOCP 失败完成包状态校验与 accept 链自愈。
- 压测客户端 RST 关闭，避免 TIME_WAIT 耗尽临时端口。

### 测试
- 25 项 ctest，Debug/Release 全绿；14 个负面用例锁定诊断。
