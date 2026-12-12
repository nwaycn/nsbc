# NSBC 打包与部署形态

本文说明 NSBC 的三种交付形态，以及它们共同的运行账号模型。

## 1. 三种形态对照

| 形态 | 构建入口 | 产物 | 运行账号 |
|------|---------|------|---------|
| Debian 包 | `make deb` | `dist/nsbc_1.0.0-1_amd64.deb` | `nsbc`（系统账号） |
| Docker 镜像 | `docker build -f deploy/docker/Dockerfile .` | `nsbc:local` | `nsbc`（uid 1000） |
| 源码 + systemd | `make && ./deploy/systemd/install.sh` | `/opt/nsbc` | `nsbc`（系统账号） |

三者跑的是同一套二进制，**运行账号模型完全一致**：核心 `nsbcd` 与边车
`nsbc-web` 都以非特权的 `nsbc` 账号运行。

## 2. 运行账号约束

核心与边车之间靠 Unix Domain Socket 通信（`/run/nsbc`）：

```
边车(nsbc-web)                        核心(nsbcd)
  bind data_push.sock / data_cmd.sock ──connect──▶
  bind control.sock  ◀──accept──┐
                                │
                    nsbc_cli ───┘ connect
```

两条约束：

1. **核心与边车必须同一个账号**。边车要连核心的数据通道，对端身份与核心
   不一致时核心会丢帧 —— 表现为边车拉不到配置（`cfg.pull_all` 拿不到数据）、
   核心收不到边车下发的指令。两者都跑在 `nsbc` 账号下即可，全程不需要 root。
   （原先核心只认 root 对端，等于逼着整套服务以 root 运行，独立账号模型就没法成立。）
2. **`nsbc_cli` 要以 root 或 `nsbc` 账号执行**。核心控制口
   `/run/nsbc/control.sock` 权限 0600、属主为服务账号，身份不对直接连不上。

## 3. 端口与能力

| 端口 | 用途 | 是否特权 | 处理 |
|------|------|---------|------|
| 443 | Web 控制台 HTTPS | 是（<1024） | `CAP_NET_BIND_SERVICE` |
| 5060/5061/5062 | SIP UDP/TCP/TLS | 否 | 无需能力 |
| 5080/5081 | 外部 profile | 否 | 无需能力 |
| 9100 | Prometheus 指标 | 否 | 无需能力 |

SIP 与指标端口都 >1024，不需要任何额外能力。

### 3.1 边车需要的两项能力（都不是 root）

| 能力 | 作用 | 缺失后果 |
|------|------|---------|
| `CAP_NET_BIND_SERVICE` | Web 控制台 bind 0.0.0.0:443（特权端口） | 边车起不来，443 绑不上 |
| `CAP_NET_ADMIN` | 边车的 nftables 自动封禁同步器通过 `nft` 改内核 netlink | nft 一律报 `Operation not permitted (you must be root)`，**内核层 DROP 封禁这一层加固失效** |

`CAP_NET_ADMIN` 的作用范围：只用于 `inet nsbc_ban` 这张自有的 nftables 表
（`input` 链 + `banned_ips` / `banned_ips6` 两个集合 + 两条 `drop` 规则）。
`nft` 是边车的子进程，ambient capability 会随 `execve` 传给它，
所以 **nft 二进制本身不需要 file capability，账号也不需要是 root**。

> 缺 `CAP_NET_ADMIN` 时是 fail-open：nsbc 内部动态封禁、CDR、审计照常工作，
> 只是「内核层丢包」这层加固失效（Security Center 的 nftables 封禁页会报错）。
> 核心 `nsbcd` 不需要这项能力 —— 它不碰 nftables，单元里也不给。

**不需要以 root 手工执行 nft**：表、链、集合、drop 规则全部由边车自己创建与维护
（`web/src/fw.rs`，`ensure_table()` 幂等），每 60s 与核心封禁表同步一次。
运维只负责把 `CAP_NET_ADMIN` 授给边车，不要手工 `nft add`/`flush` 这张表 ——
手工加的规则会被下一轮同步冲掉（同步语义是全量替换）。

两种交付形态各用一种方式授予：

- **systemd**（Debian 包 / 源码部署）：
  ```ini
  AmbientCapabilities=CAP_NET_BIND_SERVICE CAP_NET_ADMIN
  CapabilityBoundingSet=CAP_NET_BIND_SERVICE CAP_NET_ADMIN
  ```
  目标机 systemd ≥ 227 支持一行多值（systemd 257 已实测通过）；
  只给这两项，不给完整 root 能力集，其余沙箱项（NoNewPrivileges、ProtectSystem、
  ProtectKernelTunables 等）保持不变。

- **Docker**：在镜像里给二进制打 file capability
  ```dockerfile
  setcap cap_net_bind_service=+ep /opt/nsbc/nsbc-web
  ```
  （需要 `libcap2-bin`，已在 Dockerfile 里装。）
  注意：**当前镜像没有装 `nftables`** —— 容器里没有 `nft` 二进制，
  边车的 firewall 同步层直接 fail-open（`fw.rs` 检测到 nft 缺失就禁用该层，
  nsbc 内部动态封禁不受影响）。本地开发栈用默认 bridge 网络，
  容器有自己的 netns，即使装上 nftables 也只作用于容器网络栈，
  不影响宿主机。要在容器里启用这一层，需要同时满足：
  镜像内装 `nftables` + 二进制打上 `cap_net_admin` + `network_mode: host`。
  **宿主机部署请走 systemd 形态** —— 见上面 3.1 的 `CAP_NET_ADMIN` 授予方式。

## 4. 目录与属主

### Debian 包

```
/usr/lib/nsbc/nsbcd           核心（root:nsbc 0750）
/usr/lib/nsbc/nsbc_cli        运维 CLI
/usr/lib/nsbc/mod/*.so        动态模块（与 nsbcd 同级 —— 核心按 exe_dir/mod 找）
/usr/lib/nsbc/nsbc-web         边车
/usr/lib/nsbc/web/static/     SPA 静态资源
/etc/nsbc/nsbc.yaml           配置（conffile，升级保留）
/etc/nsbc/jwt.secret          JWT 密钥（postinst 生成，root:nsbc 0640）
/var/lib/nsbc/{db,tls,recordings,data}   运行期状态（nsbc:nsbc 0750）
/var/log/nsbc/                日志（nsbc:nsbc 0750）
/run/nsbc/                    UDS socket 目录（systemd RuntimeDirectory）
```

`nsbcd` 与 `mod/` 必须同级 —— 核心运行期按 `<exe_dir>/mod/mod.load` 找动态模块
（`src/core/main.c`）。

### Docker

```
/opt/nsbc/{nsbcd,nsbc_cli,mod,conf,web,logs,db,tls}   （nsbc:nsbc）
/var/run/nsbc/                UDS socket 目录
/var/lib/nsbc/recordings/     录音目录
```

容器以 `USER nsbc`（uid 1000）启动。

## 5. 构建 Debian 包

```bash
make deb              # amd64
make deb ARCH=arm64   # arm64
```

产物在 `dist/`（`.changes` / `.buildinfo` 一并收集）。

**为什么构建要跑在容器里**：

1. C 核心是 Linux 专用（`epoll`/`eventfd`/`accept4`），macOS 上编不了；
2. `dpkg-buildpackage` 只在 Debian 系存在。

`scripts/build-deb.sh` 用 `debian:bookworm` 系基础镜像完成
configure → make → cargo → npm 三段构建，然后跑 `dpkg-buildpackage`。

### 打包期的两个坑

- **`cargo`/`rustc` 必须是 dpkg 包**：`dpkg-checkbuilddeps` 只认 dpkg 数据库，
  而 rust 镜像里的 cargo 是 rustup 装的 → 会被判为"缺构建依赖"。
- **`hardening=+all` 与项目 `-Werror` 冲突**：hardening 加 `-D_FORTIFY_SOURCE=2`，
  glibc 随即把 `write()` 标成 `warn_unused_result`；项目 Makefile 写死 `-Werror`，
  于是既有的一批"忽略 write() 返回值"调用点全部变成错误。
  `debian/rules` 里只放掉这一类（`export CFLAGS := -Wno-error=unused-result`），
  保留其余 `-Werror` 与全部 hardening 加固。

## 6. 安装与运维

```bash
sudo apt install ./dist/nsbc_1.0.0-1_amd64.deb

systemctl status nsbcd nsbc-web
journalctl -u nsbcd -u nsbc-web -f
```

包安装时自动完成：创建 `nsbc` 系统账号 → 建目录并分配属主 → 生成 JWT 密钥 →
安装并 enable systemd 单元 → 首次安装直接拉起服务。

Web 控制台默认 `https://<host-ip>/`，默认账号 `admin / Admin123`
（生产必须改）。
