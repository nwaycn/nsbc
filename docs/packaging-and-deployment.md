# NSBC 构建、打包与部署体系

本文说明 NSBC 的整体构建架构、四种交付形态以及统一的运行账号与权限模型。

---

## 1. 构建层三组件与目录分工

为避免 `web` 的语义歧义，构建体系统一使用 **`core` / `sidecar` / `webui`** 命名（不改变既有源码目录 `src/`、`web/`、`web/ui2/`）：

| 构建逻辑名 | 源码路径 | 产物 | Make 目标 |
|---|---|---|---|
| **`core`** | `src/` + `3rd/` | `nsbcd`、`nsbc_cli`、`mod/*.so` | `make build-core` |
| **`sidecar`** | `web/` (Rust) | `nsbc-web` | `make build-sidecar` |
| **`webui`** | `web/ui2/` (Vue3 + Vite) | `web/static/ui2/` | `make build-webui` |

构建与运维目录按生命周期正交切分：

- **`VERSION`**：单一版本真相源（通过 `scripts/release/bump-version.sh --check` 与 `debian/changelog` 强校验）。
- **`packaging/`**：所有打包与镜像构建定义：
  - `packaging/common/`：唯一 systemd 单元模板（`*.service.in`、`nsbc-tmpfiles.conf`）及共享脚本（`patch_config.py`、`geoip-update.sh`、`postinstall.sh`、`preremove.sh`）。
  - `packaging/docker/`：4 阶段并行生产 `Dockerfile`（`runtime` / `runtime-hostfw`）与两个发行版构建底座（`builder-deb.Dockerfile`、`builder-rpm.Dockerfile`）。
  - `packaging/rpm/`：`nfpm.yaml.in`（基于原生 EL9 Staging 树出 `.rpm`）。
  - `packaging/tarball/`：自包含离线 `install.sh` / `uninstall.sh`。
- **`debian/`**：Debian 官方打包目录（`dpkg-buildpackage` 根目录约定），引用 `packaging/common/`，systemd 单元由 `scripts/build/render-systemd.sh --sync-debian` 渲染同步。
- **`ops/compose/`**：面向运维的纯运行编排（`compose.yml`、`compose.dev.yml`、`compose.prod.yml`）。
- **`scripts/{build,dev,release}/`**：构建驱动、开发辅助与发版工具。

---

## 2. 四种交付形态对照

| 形态 | 适用场景 | 构建入口 | 产物 | 运行账号 |
|---|---|---|---|---|
| **Docker / OCI 镜像** | 开发、评估、容器化生产（支持 `runtime` 与 `runtime-hostfw`） | `make pkg-docker` / `make pkg-docker-hostfw` | `nsbc:local` / `ghcr.io/<org>/nsbc:<ver>` | `nsbc` (uid 1000) |
| **Debian `.deb`** | Debian 12+ / Ubuntu 22.04+ 生产宿主机 | `make pkg-deb ARCH=amd64\|arm64` | `dist/nsbc_<ver>-1_<arch>.deb` | `nsbc`（系统账号） |
| **RPM `.rpm`** | Rocky / AlmaLinux / RHEL 9 / openEuler | `make pkg-rpm ARCH=amd64\|arm64` | `dist/nsbc-<ver>-1.<rpm_arch>.rpm` | `nsbc`（系统账号） |
| **通用离线 Tarball** | 任意现代 Linux（glibc ≥ 2.34：Debian 12 / Ubuntu 22.04+ / Rocky 9 / openEuler） | `make pkg-tar ARCH=amd64\|arm64` | `dist/nsbc-<ver>-linux-<arch>.tar.gz` | `nsbc`（系统账号） |

所有交付形态统一为标准版本（边车默认内置 ACME 自动证书能力；是否启用由运行期 `nsbc.yaml` 中的 `web.tls.public` 控制，内网场景零开销）。国内本地构建默认启用镜像加速（阿里云 Rocky 9/EPEL + `rsproxy.cn` + `npmmirror`），海外 CI 可传 `CN_MIRROR=0` 走官方源。

---

## 3. 运行账号与最小权限模型

核心与边车通过 `/run/nsbc/` 的 Unix Domain Socket 通信：

```text
边车 (nsbc-web)                       核心 (nsbcd)
  bind data_push.sock / data_cmd.sock ──connect──▶
  bind control.sock  ◀──accept──┐
                                │
                    nsbc_cli ───┘ connect
```

- **同账号非 root**：`nsbcd` 与 `nsbc-web` 均以非特权系统账号 `nsbc` 运行（`nsbcd` 对 UDS 对端放行同 uid 或 root）。
- **`nsbc_cli`**：以 `root` 或 `nsbc` 账号执行。

### 边车的两项 Linux Capability（均非 root）

| 能力 | 作用 | 缺失后果 |
|---|---|---|
| `CAP_NET_BIND_SERVICE` | Web 控制台监听 `0.0.0.0:443` | 边车绑定 443 失败 |
| `CAP_NET_ADMIN` | nftables 自动封禁同步器（`web/src/fw.rs`）维护 `inet nsbc_ban` 表 | 内核层 DROP 加固失效（fail-open，应用层动态封禁仍正常） |

授予方式：
- **systemd（`.deb` / `.rpm` / 离线 Tarball）**：由唯一模板 [nsbc-web.service.in](../packaging/common/systemd/nsbc-web.service.in) 统一声明：
  ```ini
  AmbientCapabilities=CAP_NET_BIND_SERVICE CAP_NET_ADMIN
  CapabilityBoundingSet=CAP_NET_BIND_SERVICE CAP_NET_ADMIN
  ```
  宿主机需安装 `nftables` 包（提供 `nft` 二进制；缺失时该层自动 fail-open，
  应用层动态封禁不受影响）。
- **Docker**：
  - `runtime`（默认 bridge 形态）：仅授予 `cap_net_bind_service=+ep`，不含 `nftables`。
  - `runtime-hostfw`（生产宿主机网络形态）：安装 `nftables` 并授予 `cap_net_bind_service,cap_net_admin=+ep`，搭配 [ops/compose/compose.prod.yml](../ops/compose/compose.prod.yml) 的 `network_mode: host` 与 `cap_add: [NET_BIND_SERVICE, NET_ADMIN]` 使用。

**不需要以 root 手工执行 nft**：`inet nsbc_ban` 的表、链、集合与两条 drop 规则
全部由边车自己创建与维护（`web/src/fw.rs` 的 `ensure_table()` 幂等），
并每 60s 与核心封禁表同步一次。运维只负责把 `CAP_NET_ADMIN` 授给边车；
手工 `nft add` / `flush` 这张表会被下一轮同步冲掉（同步语义是全量替换）。

---

## 4. 目录布局对照

### FHS 布局（`.deb` / `.rpm`）

```text
/usr/lib/nsbc/nsbcd            核心（root:nsbc 0750）
/usr/lib/nsbc/nsbc_cli         运维 CLI
/usr/lib/nsbc/mod/*.so         动态模块（与 nsbcd 同级）
/usr/lib/nsbc/nsbc-web         边车
/usr/lib/nsbc/web/static/      控制台静态资源（含 ui2）
/etc/nsbc/nsbc.yaml            配置（conffile / config|noreplace，升级保留）
/etc/nsbc/jwt.secret           JWT 密钥（首次安装自动生成，root:nsbc 0640）
/var/lib/nsbc/{db,tls,recordings,data,acme-cache}  运行期状态（nsbc:nsbc 0750）
/var/log/nsbc/                 日志（nsbc:nsbc 0750）
/run/nsbc/                     UDS socket（systemd RuntimeDirectory）
```

### 独立前缀布局（离线 Tarball / Docker）

```text
/opt/nsbc/{nsbcd,nsbc_cli,nsbc-web,mod,conf,web,logs,db,tls,data}
/etc/nsbc/jwt.secret
/var/lib/nsbc/recordings/
/run/nsbc/
```

---

## 5. 常用构建与发布命令

```bash
# 1. 本地开发容器栈
make dev-docker                  # 一键编译并启动（https://127.0.0.1:8443）
make dev-docker-logs             # 看日志
make dev-docker-down             # 停止

# 2. 打包模板与版本一致性检查
make verify-packaging            # 检查 VERSION == debian/changelog & systemd 模板无漂移
make sync-systemd                # 修改 packaging/common/systemd/*.service.in 后同步到 debian/

# 3. 各形态构建（均采用隔离容器 + 持久化 Cargo/pnpm 缓存卷，不污染源码工作区）
make pkg-deb                     # dist/nsbc_<ver>-1_amd64.deb
make pkg-deb ARCH=arm64          # dist/nsbc_<ver>-1_arm64.deb
make pkg-rpm                     # dist/nsbc-<ver>-1.x86_64.rpm（EL9 原生 glibc 2.34）
make pkg-rpm ARCH=arm64          # dist/nsbc-<ver>-1.aarch64.rpm
make pkg-tar                     # dist/nsbc-<ver>-linux-amd64.tar.gz（通用 Linux，EL9 glibc 2.34 基线）
make pkg-tar ARCH=arm64          # dist/nsbc-<ver>-linux-arm64.tar.gz
make pkg-docker                  # nsbc:local (runtime)
make pkg-docker-hostfw DOCKER_TAG=nsbc:hostfw
make checksums                   # 生成 dist/SHA256SUMS

# 4. CI / 日构建 / 正式发版（GitHub Actions）
#   - ci.yml      : 每次 PR / push main 自动跑门禁（core+ASan / sidecar / webui / docker-smoke）
#   - nightly.yml : 每日 UTC 18:00 自动发布滚动日构建（Prerelease tag: daily + GHCR :daily / :daily-YYYYMMDD）
#   - release.yml : 推送 v*.*.* Tag 自动发布正式 Release（6 个包 + SHA256SUMS + GHCR :ver / :latest）
./scripts/release/bump-version.sh 1.1.0
git commit -am "chore(release): bump version to 1.1.0"
git tag v1.1.0 && git push origin main v1.1.0
```

---

## 6. 各形态安装命令

```bash
# Debian / Ubuntu
sudo apt install ./dist/nsbc_1.0.0-1_amd64.deb

# Rocky / AlmaLinux / RHEL 9（需先启用 EPEL 以提供 libsrtp）
sudo dnf install -y epel-release
sudo dnf install ./dist/nsbc-1.0.0-1.x86_64.rpm

# 通用 Linux 离线 Tarball（升级自动保留现有 /opt/nsbc/conf/nsbc.yaml）
tar -xzf nsbc-1.0.0-linux-amd64.tar.gz
cd nsbc-1.0.0-linux-amd64
sudo ./install.sh

# 查看服务
systemctl status nsbc-web nsbcd
journalctl -u nsbc-web -u nsbcd -f
```

---

## 7. 常见问题（裸机开发 & UI2 构建式前端）

- **裸机源码编译启动后，访问 `/ui2/` 提示「UI2 尚未构建」？**
  新版 WebUI `web/ui2/` 是构建式前端，编译产物 `web/static/ui2/` 不入库。只需在仓库根目录执行 `make build-webui`（本机没装 Node 也会自动调用 Docker 容器完成编译，无需手动安装 Node/pnpm）。详见 [web/ui2/README.md](../web/ui2/README.md)。
- **我只改 C / Rust 代码，不想被前端环境卡住？**
  `make web` / `make build-acme` 默认以 `--optional` 模式联动编译 UI2——机器既没 Node 也没 Docker 时仅打印提示并继续完成后端编译；也可显式传 `WITH_WEBUI=0` 跳过。

