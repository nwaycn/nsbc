# ============================================================
# NSBC 本地一体化镜像（C 核心 nsbcd + Rust 边车 nsbc-web 同镜像）
#
# 为什么核心与边车必须在同一个容器里：
#   nsbcd 通过 /var/run/nsbc/data.sock 推送事件（客户端），
#   nsbc-web 绑定该 socket（服务端）；
#   nsbc-web 通过 /var/run/nsbc/control.sock 下发命令（客户端），
#   nsbcd 绑定该 socket（服务端）。
#   两者都是 Unix Domain Socket —— 必须共享同一个 OS 命名空间，
#   所以不能在宿主机和容器之间拆开跑。
#
# 构建（仓库根目录执行）：
#   docker build -f deploy/docker/Dockerfile -t nsbc:local .
# 运行：
#   docker compose -f deploy/docker/compose.yml up -d
# ============================================================

# ---------- Stage 1: 构建 C 核心 + Rust 边车 ----------
FROM rust:bookworm AS builder

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential pkg-config \
        libssl-dev libsrtp2-dev libpcre2-dev libedit-dev libsqlite3-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build
COPY . .

# C 核心：configure 扫描 src/ 下的 NSBC_MOD()，生成 config.mk + mod.load，然后编译
#   注意：configure 脚本在仓库里没有可执行位，用 `bash configure` 调用。
RUN bash configure && make -j"$(nproc)"

# Rust 边车（BuildKit 缓存挂载：crates.io 索引与源码缓存在 ~/.cargo，重复构建不用重下）
WORKDIR /build/web
RUN --mount=type=cache,target=/usr/local/cargo/registry,sharing=locked \
    cargo build --release --locked

# ---------- Stage 2: 构建 Vue3 前端（web/ui2 -> web/static/ui2） ----------
# 为什么需要这一段：web/static/ui2/ 是 vite 的构建产物，已加入 .gitignore 不入库，
# 而 nsbc-web 边车是运行期从磁盘读 static/（不是 compile-time embed），
# 所以镜像里必须有实体文件，只能在镜像构建期生成。
FROM node:20-bookworm-slim AS webui

WORKDIR /build/web/ui2
# 依赖层单独缓存：package-lock.json 变化才重装依赖
COPY web/ui2/package.json web/ui2/package-lock.json ./
RUN --mount=type=cache,target=/root/.npm,sharing=locked \
    npm ci --no-audit --no-fund

COPY web/ui2/ ./
# vite outDir=../static/ui2 => 产物落在 /build/web/static/ui2
RUN --mount=type=cache,target=/root/.npm,sharing=locked \
    npm run build

# ---------- Stage 3: 运行时 ----------
FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive
# ⚠️ libatomic1 是必需项：上游给 registrar 的 128-bit 单 CAS 加了 -latomic
#    （Makefile: LDLIBS += -latomic），nsbcd 运行期要加载 libatomic.so.1，
#    漏装会直接 crash loop："./nsbcd: error while loading shared libraries: libatomic.so.1"
RUN apt-get update && apt-get install -y --no-install-recommends \
        libssl3 libsrtp2-1 libpcre2-8-0 libedit2 libatomic1 ca-certificates \
    && rm -rf /var/lib/apt/lists/*

# 部署根目录布局（与 conf/nsbc.yaml 里的相对路径约定一致）：
#   /opt/nsbc/nsbcd            <- 可执行文件
#   /opt/nsbc/mod/*.so         <- 动态模块（nsbcd 按 <exe>/mod/mod.load 找）
#   /opt/nsbc/web/nsbc-web     <- 边车（静态资源在 web/static/，按 CWD 读）
#   /opt/nsbc/conf/nsbc.yaml   <- 唯一配置文件（核心与边车共用）
#   /opt/nsbc/{tls,db,logs}/   <- 运行时状态（compose 挂载到仓库，状态留在本机）
WORKDIR /opt/nsbc

COPY --from=builder /build/nsbcd        /opt/nsbc/nsbcd
COPY --from=builder /build/nsbc_cli     /opt/nsbc/nsbc_cli
COPY --from=builder /build/mod          /opt/nsbc/mod
COPY --from=builder /build/conf         /opt/nsbc/conf
COPY --from=builder /build/web/target/release/nsbc-web /opt/nsbc/web/nsbc-web
COPY --from=builder /build/web/static                   /opt/nsbc/web/static
# Vue3 前端产物（不入库，在镜像构建期由 webui 阶段生成）
COPY --from=webui    /build/web/static/ui2               /opt/nsbc/web/static/ui2
COPY deploy/docker/entrypoint.sh        /opt/nsbc/entrypoint.sh

RUN chmod +x /opt/nsbc/entrypoint.sh /opt/nsbc/nsbcd /opt/nsbc/nsbc_cli \
    && mkdir -p /var/run/nsbc /var/lib/nsbc/recordings /opt/nsbc/logs /opt/nsbc/db /opt/nsbc/tls

# Web 控制台 HTTPS / SIP UDP+TCP / SIP TLS / Prometheus
EXPOSE 8443 5060/udp 5060/tcp 5061/tcp 5080/udp 5080/tcp 5081/tcp 9100

ENTRYPOINT ["/opt/nsbc/entrypoint.sh"]
