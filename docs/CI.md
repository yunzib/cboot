# CI

## 1. 平台要求

cboot-framework 依赖 GCC 16.2 的 P-2996 反射实现，GitHub 托管 runner
不具备该工具链。CI 使用 **self-hosted Windows runner**：

- Windows x64
- GCC 16.2（`g++` 在 PATH）
- CMake 4.3+
- Ninja
- PostgreSQL 客户端（启用 PostgreSQL 集成测试时）
- MySQL 8 客户端（启用 MySQL 集成测试时）

## 2. 脚本

`scripts/ci.ps1` 执行：

1. `cmake --preset gcc` / `gcc-release`
2. `cmake --build`
3. `ctest --output-on-failure`

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/ci.ps1 `
  -Config Release `
  -MysqlRoot C:\SQL_DB\mysql-8.2.0 `
  -PostgresRoot C:\SQL_DB\PostgreSQL\18
```

`-RequireDb` 会检查 `CBOOT_TEST_PG_URL` 和 `CBOOT_TEST_MYSQL_DATABASE`
是否设置；未设置时直接失败，避免 CI 静默跳过数据库集成。

## 3. GitHub workflow

`.github/workflows/ci.yml` 使用：

```yaml
runs-on: [self-hosted, windows, x64]
```

Repository variables：

| 变量 | 示例 |
|---|---|
| `CBOOT_MYSQL_ROOT` | `C:\SQL_DB\mysql-8.2.0` |
| `CBOOT_POSTGRES_ROOT` | `C:\SQL_DB\PostgreSQL\18` |
| `CBOOT_REQUIRE_DB` | `true` 时要求数据库集成测试不能跳过 |

Repository secrets（设置后 PostgreSQL/MySQL 集成测试会真实执行）：

| Secret | 说明 |
|---|---|
| `CBOOT_TEST_PG_URL` | PostgreSQL URL |
| `CBOOT_TEST_MYSQL_DATABASE` | 测试库 |
| `CBOOT_TEST_MYSQL_USER` | 用户 |
| `CBOOT_TEST_MYSQL_PASSWORD` | 密码 |
| `CBOOT_TEST_MYSQL_HOST` | 可选，默认 127.0.0.1 |
| `CBOOT_TEST_MYSQL_PORT` | 可选，默认 3306 |

## 4. 测试范围

设置数据库变量后，CI 会额外执行：

- ORM PostgreSQL/MySQL CRUD、事务、`query<T>`
- `cboot.jwt` HS256/RS256 单元测试
- `auth_postgres_smoke`：PgTokenStore 持久化/撤销/踢人

未设置时这些集成测试会跳过，单元测试仍会执行。

## 5. 本地等价命令

```bash
cmake --preset gcc
cmake --build build
ctest --test-dir build --output-on-failure
```

Release：

```bash
cmake --preset gcc-release
cmake --build build-release
ctest --test-dir build-release --output-on-failure
```

## 6. Linux 本地等价命令（Ubuntu 26.04 实测）

环境搭建（系统依赖、CMake 4.3.2、**GCC 16.2 源码安装**——apt 的 `g++-16`
是 16.0.1 trunk 快照不可用、运行时 `LD_LIBRARY_PATH` 口径）见
[Linux环境搭建.md](Linux环境搭建.md)，此处只记构建/测试命令。

构建与测试（preset 已固化编译器路径）：

```bash
cmake --preset gcc-linux
cmake --build --preset gcc-linux
ctest --preset gcc-linux                    # 引擎后端变体跑 epoll
cmake --preset gcc-linux-release
cmake --build --preset gcc-linux-release
ctest --test-dir build-release-linux --output-on-failure
```

负面用例（预期编译失败）逐 target 验证：

```bash
cmake -S . -B build-neg-linux -DCMAKE_BUILD_TYPE=Debug \
    -DCMAKE_CXX_COMPILER="$HOME/.local/gcc-16.2/bin/g++" \
    -DCBOOT_BUILD_NEGATIVE_TESTS=ON
for t in neg_cycle neg_missing_dep ...; do   # 全部 16 个 target
    cmake --build build-neg-linux --target cboot_$t && echo "UNEXPECTED PASS"
done
```

2026-12-04 实测门禁：Debug/Release 双树 ctest 40/40（未启用 DB/OpenSSL），
epoll 后端 5 项运行级用例（协议/背压/超时/排空/offload）全过；
负面 16/16 全部按预期编译失败；`find_package(cboot)` 安装 SDK +
examples/standalone 外部消费构建运行正常，SIGTERM 优雅停机
（watcher → stop → PreDestroy）实测 code=0。

引擎后端变体命名随平台：Windows `web_server_iocp_smoke` 等 `_iocp` 后缀，
Linux 对应为 `_epoll` 后缀（同一份用例源码，`CBOOT_TEST_IO=1` 切换）。

