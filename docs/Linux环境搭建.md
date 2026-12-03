# cboot Linux 环境搭建：Ubuntu 26.04 + GCC 16.2 源码安装

> 记录日期：2026-12-04（cboot Linux 迁移验证落地时整理）
> 目标：在 VMware 上的 Ubuntu 26.04（无 GPU 需求，纯后端框架）搭建 cboot
> 的 Linux 构建环境。本文是实际执行记录：命令、版本、踩坑与门禁结果均来自
> 本机（与 kwik-ui 同一台虚拟机，共用 GCC/CMake，两仓库工具链口径一致）。

---

## 0. 结论摘要

| 项 | 结果 |
|---|---|
| 系统 | Ubuntu 26.04.1 LTS（VMware 虚拟机，x86_64） |
| 内核 | 7.0.0-44-generic |
| 编译器 | **GCC 16.2.0**（源码安装到 `~/.local/gcc-16.2`）；系统 GCC 15.2.0 仅作引导 |
| 构建系统 | CMake 4.3.2（pip --user，`~/.local/bin/cmake`）+ Ninja 1.13.2（apt） |
| 语言标准 | C++26 + C++20 命名模块 + `import std` + `-freflection`（P2996） |
| 构建 | Debug / Release 双树全量通过（preset `gcc-linux` / `gcc-linux-release`） |
| 门禁 | ctest 40/40 ×2 树；负面用例 16/16；find_package 外部消费 + SIGTERM 停机实测 |

与 kwik-ui 迁移环境（`VMware-Ubuntu26-Wayland-lavapipe迁移.md`）的差异：
cboot 是纯后端框架，**不需要** Vulkan/lavapipe、Wayland/libdecor、Slang
着色器工具链；只需编译器 + CMake + Ninja，可选 DB/OpenSSL 开发包。

---

## 0.5 快速上手（最小命令序列）

```bash
# ① 系统依赖（必需部分；需 sudo）
sudo apt update
sudo apt install -y build-essential ninja-build pkg-config

#    可选：启用对应契约组件的集成测试（jwt/postgres/mysql）
# sudo apt install -y libssl-dev libpq-dev libmysqlclient-dev

# ② CMake 4.3.2（apt 只有 4.2.3，仓库要求 ≥ 4.3.2）
python3 -m pip install --user --break-system-packages "cmake==4.3.2"

# ③ GCC 16.2 源码安装（关键前置，§3；约 1.9 GiB，--disable-bootstrap 已省自举）
mkdir -p ~/package && cd ~/package
# 下载（国内镜像优先，断点续传用 wget -c）：
wget -c https://mirrors.tuna.tsinghua.edu.cn/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz
# 校验与解包：
wget -q https://mirrors.tuna.tsinghua.edu.cn/gnu/gcc/gcc-16.2.0/sha512.sum
sha512sum -c sha512.sum 2>/dev/null | grep tar.xz
tar xf gcc-16.2.0.tar.xz && mv gcc-16.2.0 gcc-16.2.0-source
mkdir gcc-16.2.0-build && cd gcc-16.2.0-build
../gcc-16.2.0-source/configure \
  --prefix="$HOME/.local/gcc-16.2" \
  --enable-languages=c,c++,lto \
  --disable-multilib \
  --disable-bootstrap \
  --with-system-zlib \
  --enable-checking=release
make -j"$(nproc)" && make install

# ④ 环境变量（写进 ~/.bashrc；缺 LD_LIBRARY_PATH 运行时报 GLIBCXX_3.4.36）
export PATH="$HOME/.local/gcc-16.2/bin:$HOME/.local/bin:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/gcc-16.2/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# ⑤ 配置 + 构建 + 测试（preset 已固化编译器路径）
cd /path/to/cboot
cmake --preset gcc-linux
cmake --build --preset gcc-linux
ctest --preset gcc-linux          # 40/40（未启用 DB/OpenSSL 时）
```

---

## 1. 环境基线

```text
$ head -3 /etc/os-release
PRETTY_NAME="Ubuntu 26.04.1 LTS"

$ uname -r
7.0.0-44-generic
```

系统编译器与"可用编译器"不是同一个：

```text
/usr/bin/g++        → GCC 15.2.0（Ubuntu 15.2.0-16ubuntu1）
/usr/bin/g++-16     → GCC 16.0.1 20260322 (experimental) [trunk r16-8246]
~/.local/gcc-16.2/bin/g++ → GCC 16.2.0（cboot 实际使用）
```

---

## 2. 依赖安装

### 2.1 apt 包（需要 sudo，由用户执行）

必需（编译/生成器基础）：

```bash
sudo apt install -y build-essential ninja-build pkg-config
```

| 包 | 本机版本 | 用途 |
|---|---|---|
| build-essential | 12.12ubuntu2.26.04.x | 系统 GCC 15.2 作 GCC 16.2 的引导编译器 |
| ninja-build | 1.13.2 | 单配置生成器（preset 固定） |
| pkg-config | 通用最新 | libpq/libmysql 探测（启用 DB 组件时） |

可选（对应契约组件的集成测试，不装则相关包跳过、测试裁剪）：

```bash
sudo apt install -y libssl-dev libpq-dev libmysqlclient-dev
```

| 包 | 启用的组件/测试 |
|---|---|
| libssl-dev | `cboot.jwt`（HS256/RS256 → `jwt_smoke`） |
| libpq-dev | `cboot.orm.postgres`、`cboot.auth.postgres`（`postgres_smoke` / `auth_postgres_smoke`，后者还需 `CBOOT_TEST_PG_URL` 指向真实实例） |
| libmysqlclient-dev | `cboot.orm.mysql`（`mysql_smoke`，需 `CBOOT_TEST_MYSQL_DATABASE` 等） |

不装也不影响其余 40 项单测；环境变量口径见 [CI.md](CI.md)。

### 2.2 CMake 4.3.2

仓库 `CMakeLists.txt` 要求 `cmake_minimum_required(VERSION 4.3.2)`（`import std`
需要 CMake 4.3 的 `CMAKE_EXPERIMENTAL_CXX_IMPORT_STD` 支持），而 Ubuntu 26.04
apt 候选是 4.2.3。用 pip 用户级安装（不动系统）：

```bash
python3 -m pip install --user --break-system-packages "cmake==4.3.2"
~/.local/bin/cmake --version    # cmake version 4.3.2
```

> `--break-system-packages` 仅用于 Ubuntu 26.04 的 PEP 668 外部管理 Python；
> 更干净的做法是 pipx。安装位置：`~/.local/lib/python3.14/site-packages`。

### 2.3 不需要的包（与 kwik-ui 环境的差异）

cboot 无 UI/渲染/着色器依赖：`libvulkan-dev`、`mesa-vulkan-drivers`、
`libwayland-dev`、`libdecor-0-dev`、`slang-compiler`/`spirv-tools`
均**不需要**；同一台机器给 kwik-ui 装过可以共存，互不影响。

---

## 3. GCC 16.2 源码安装（关键前置）

### 3.1 为什么系统自带的编译器都不行

cboot 是 C++26 模块工程（`import std` + P2996 静态反射 `-freflection`），
要求 GCC 16.x 稳定版。本机两个系统编译器各有一处硬伤：

- `g++` 15.2.0：没有 P2996 反射实现，`-freflection` 不存在，工程无法配置；
- `g++-16` **16.0.1 20260322 trunk 实验快照**：其 `std` 模块与模块全局片段的
  文本 C 头（glibc/libstdc++ 头）对同一实体给出不一致声明，报
  `conflicting imported declaration '__mbstate_t' / 'pthread_mutex_t' ...`，
  无法靠业务代码规避——16.0.x 的 `std` 模块是半成品（kwik-ui 迁移实测同一结论，
  见其迁移文档 §3.1）。

因此必须用官方 **GCC 16.2.0** 稳定版源码安装。"GCC 大版本相同"不代表可用，
发行版快照版本同样要一致对待。

### 3.2 安装步骤（本机实际执行）

**下载**（源码包放 `~/package`，官方源与国内镜像内容一致，任选其一）：

```bash
mkdir -p ~/package && cd ~/package

# 国内镜像（TUNA / USTC，快；-c 支持断点续传）
wget -c https://mirrors.tuna.tsinghua.edu.cn/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz
# wget -c https://mirrors.ustc.edu.cn/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz

# 或官方 GNU（慢）
# wget -c https://ftp.gnu.org/gnu/gcc/gcc-16.2.0/gcc-16.2.0.tar.xz

# 校验：同目录的 sha512.sum 覆盖全部发布物，-c 逐个核对
wget -q https://mirrors.tuna.tsinghua.edu.cn/gnu/gcc/gcc-16.2.0/sha512.sum
sha512sum -c sha512.sum 2>/dev/null | grep "gcc-16.2.0.tar.xz: OK"
```

本机实际用于构建的压缩包指纹（可作离线拷贝场景的核对值）：

```text
大小   ：103M（gcc-16.2.0.tar.xz）
sha512 ：c51c30ca7422d0cbecf504b2e0f33c3aca31e0f90a76b65217f465163fa6fa17b3f5de39e145c47e5bab90ac0ce7fff3b03c8d553ae36e01faaea5a50f8648d1
```

**解包与编译**（source/build 目录分开；承接上一步的 `~/package` 工作目录）：

```bash
tar xf gcc-16.2.0.tar.xz
mv gcc-16.2.0 gcc-16.2.0-source
mkdir -p gcc-16.2.0-build && cd gcc-16.2.0-build

../gcc-16.2.0-source/configure \
  --prefix="$HOME/.local/gcc-16.2" \
  --enable-languages=c,c++,lto \
  --disable-multilib \
  --disable-bootstrap \
  --with-system-zlib \
  --enable-checking=release

make -j"$(nproc)"
make install
```

本机 `config.status` 记录的实际配置：

```text
ac_cs_config=" '--prefix=/home/yanglp/.local/gcc-16.2' '--disable-multilib'
'--disable-bootstrap' '--with-system-zlib' '--enable-checking=release'
'--enable-languages=c,c++,lto'"
```

说明：

- `--disable-bootstrap`：用系统 GCC 15.2 直接构建，省掉三阶段自举（时间大头）；
- `--disable-multilib`：只建 64 位；
- `--enable-languages=c,c++,lto`：不要 ada/fortran 等，缩短构建；
- 安装目录约 1.9 GiB；`libstdc++.so.6.0.36` 位于 `~/.local/gcc-16.2/lib64/`。

### 3.3 运行时库路径（必须）

GCC 16.2 构建的二进制需要 `GLIBCXX_3.4.36`，系统 GCC 15.2 的
`libstdc++.so.6` 没有该符号版本（本机 `strings` 实测 0 命中），直接运行报：

```text
version `GLIBCXX_3.4.36' not found
```

解决（写进 shell 配置或每次构建/运行前 export）：

```bash
export PATH="$HOME/.local/gcc-16.2/bin:$HOME/.local/bin:$PATH"
export LD_LIBRARY_PATH="$HOME/.local/gcc-16.2/lib64${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
```

cboot 的 Linux 构建对 GCC 运行库做的是 `-static-libstdc++ -static-libgcc`
（见 CHANGELOG 0.2.1）：cboot 自己的测试/示例二进制运行时**不需要**
`LD_LIBRARY_PATH`；该变量仍是 cmake/ctest 与其他 GCC 16.2 构建物的兜底，
建议照常写入 `~/.bashrc`。

---

## 4. cboot 构建与验证

构建/测试命令与门禁结果见 [CI.md](CI.md) §6（Linux 本地等价命令）。
要点复述：

- preset 已固化编译器路径，`cmake --preset gcc-linux` 即可，构建树
  `build-linux-gcc162/`（Release → `build-release-linux/`）；
- 引擎后端变体在 Linux 为 `*_epoll_smoke`（Windows 对应 `*_iocp_smoke`），
  同一份用例源码 `CBOOT_TEST_IO=1` 切换；
- 2026-12-04 实测门禁：Debug/Release 双树 ctest 40/40、负面 16/16、
  `find_package(cboot)` 安装 SDK + `examples/standalone` 外部消费 +
  SIGTERM 优雅停机（`stopped (code=0)` + PreDestroy 逆序）全过。

---

## 5. 故障排查

| 现象 | 原因 | 处理 |
|---|---|---|
| `version 'GLIBCXX_3.4.36' not found` | 用了系统 GCC 15.2 的 libstdc++ | `export LD_LIBRARY_PATH=$HOME/.local/gcc-16.2/lib64:$LD_LIBRARY_PATH` |
| `conflicting imported declaration ...` | Ubuntu `g++-16` 16.0.1 trunk 快照的 `std` 模块缺陷 | 换官方 GCC 16.2（本文 §3） |
| CMake 配置报最低版本不足 | apt 只有 4.2.3 | pip 安装 4.3.2（§2.2） |
| configure 阶段 `cannot compute suffix of object files` | 引导编译器不可用/路径被污染 | 确认系统 `g++` 可用；clean `gcc-16.2.0-build` 后重来 |
| `-freflection` 不存在 | 用了系统 g++（15.2） | preset 固定了 `~/.local/gcc-16.2/bin/g++`，勿手工覆盖 `CMAKE_CXX_COMPILER` |
| jwt/postgres/mysql 测试缺失 | 对应 -dev 包未安装（configure 日志有 `skipping component`） | `sudo apt install libssl-dev libpq-dev libmysqlclient-dev` 后重新 configure |

---

## 6. 清理与回滚

- 只回滚构建：`rm -rf build-linux-gcc162 build-release-linux build-neg-linux build-example-linux`。
- GCC 16.2、CMake 均为用户目录安装，不影响系统：
  - `~/.local/gcc-16.2`（约 1.9 GiB）
  - `~/.local/lib/python3.14/site-packages/cmake`
  - 源码与构建树 `~/package/gcc-16.2.0-{source,build}`（构建树可删，源码留作重装）
- apt 安装的开发包为系统级，若需回滚用 `apt remove`（需 sudo）。
