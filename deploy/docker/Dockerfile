# NSBC 一体化镜像：C 核心 nsbcd + Rust 边车 nsbc-web 同容器。
# 两者靠 /var/run/nsbc/*.sock（Unix Domain Socket）互连，必须共享同一 OS 命名空间，不能拆到容器外。
#   docker build -f deploy/docker/Dockerfile -t nsbc:local .
#   docker compose -f deploy/docker/compose.yml up -d

# ---------- Stage 1: 构建 C 核心 + Rust 边车 ----------
FROM rust:bookworm AS builder

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update && apt-get install -y --no-install-recommends \
        build-essential pkg-config \
        libssl-dev libsrtp2-dev libpcre2-dev libedit-dev libsqlite3-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build
COPY . .

# configure 在仓库里没有可执行位，必须用 `bash configure` 调用
RUN bash configure && make -j"$(nproc)"

# BuildKit 缓存挂载：crates.io 索引与源码留在 ~/.cargo，重复构建不用重下
WORKDIR /build/web
RUN --mount=type=cache,target=/usr/local/cargo/registry,sharing=locked \
    cargo build --release --locked

# ---------- Stage 2: 构建 Vue3 前端（web/ui2 -> web/static/ui2） ----------
# 为什么需要这一段：web/static/ui2/ 是 vite 的构建产物，已加入 .gitignore 不入库，
# 而 nsbc-web 边车是运行期从磁盘读 static/（不是 compile-time embed），
# 所以镜像里必须有实体文件，只能在镜像构建期生成。
FROM node:20-bookworm-slim AS webui

# 前端包管理器跟仓库走：web/ui2/package.json 的 packageManager 字段声明 pnpm@10.33.0，
# 用 corepack（Node 自带）启用即可，不手动 npm -g 装版本。
ENV PNPM_STORE_DIR=/pnpm/store
WORKDIR /build/web/ui2
# 依赖层单独缓存：pnpm-lock.yaml 变化才重装依赖
COPY web/ui2/package.json web/ui2/pnpm-lock.yaml ./
RUN --mount=type=cache,target=/root/.cache/node/corepack,sharing=locked \
    --mount=type=cache,target=/pnpm/store,sharing=locked \
    corepack enable \
    && pnpm config set store-dir "$PNPM_STORE_DIR" \
    && pnpm install --frozen-lockfile

COPY web/ui2/ ./
# vite outDir=../static/ui2 => 产物落在 /build/web/static/ui2
RUN --mount=type=cache,target=/root/.cache/node/corepack,sharing=locked \
    --mount=type=cache,target=/pnpm/store,sharing=locked \
    pnpm run build

# ---------- Stage 3: 运行时 ----------
FROM debian:bookworm-slim

ENV DEBIAN_FRONTEND=noninteractive
# libatomic1 必需：上游给 registrar 的 128-bit 单 CAS 链了 -latomic，漏装直接 crash loop
# （"./nsbcd: error while loading shared libraries: libatomic.so.1"）
# libcap2-bin 提供 setcap：Web 控制台要绑 0.0.0.0:443（特权端口），
# 而边车以非 root 运行 ⇒ 用 file capability 只给这一个能力。
RUN apt-get update && apt-get install -y --no-install-recommends \
        libssl3 libsrtp2-1 libpcre2-8-0 libedit2 libatomic1 ca-certificates \
        libcap2-bin \
    && rm -rf /var/lib/apt/lists/*

# 布局与 conf/nsbc.yaml 的相对路径约定一致：
#   nsbcd（与 mod/ 同级，nsbcd 按 <exe>/mod/mod.load 找模块）、nsbc_cli、nsbc-web、mod/、conf/
#   web/static/（SPA 静态资源；边车按 CWD 读 static/，运行时 CWD 是 web/）
#   tls/ db/ logs/ 为运行时状态（compose 挂回仓库本机）
WORKDIR /opt/nsbc

COPY --from=builder /build/nsbcd        /opt/nsbc/nsbcd
COPY --from=builder /build/nsbc_cli     /opt/nsbc/nsbc_cli
COPY --from=builder /build/mod          /opt/nsbc/mod
COPY --from=builder /build/conf         /opt/nsbc/conf
COPY --from=builder /build/web/target/release/nsbc-web /opt/nsbc/nsbc-web
COPY --from=builder /build/web/static                   /opt/nsbc/web/static
# Vue3 前端产物（不入库，在镜像构建期由 webui 阶段生成）
COPY --from=webui    /build/web/static/ui2               /opt/nsbc/web/static/ui2
COPY deploy/docker/entrypoint.sh        /opt/nsbc/entrypoint.sh

# ---- 独立普通账号 ----
# 容器里也用非 root 的专用系统账号 nsbc 跑核心与边车（与 Debian 包一致）：
#   - 系统账号（无登录 shell、无家目录），uid/gid 固定便于 bind mount 属主对齐
#   - 核心与边车同账号 ⇒ UDS 对端校验（同 uid 或 root）放行
#   - Web 控制台绑 0.0.0.0:443 是特权端口，非 root 需要 CAP_NET_BIND_SERVICE，
#     这里用 file capability 只给这一个能力（不给完整 root 能力集）
RUN groupadd --system --gid 1000 nsbc \
    && useradd --system --uid 1000 --gid 1000 --home-dir /opt/nsbc \
               --no-create-home --shell /usr/sbin/nologin nsbc \
    && chmod +x /opt/nsbc/entrypoint.sh /opt/nsbc/nsbcd /opt/nsbc/nsbc_cli \
                   /opt/nsbc/nsbc-web \

    && mkdir -p /var/run/nsbc /var/lib/nsbc/recordings \
                /opt/nsbc/logs /opt/nsbc/db /opt/nsbc/tls /opt/nsbc/data/snapshots \
    && chown -R nsbc:nsbc /opt/nsbc /var/run/nsbc /var/lib/nsbc \
    && setcap cap_net_bind_service=+ep /opt/nsbc/nsbc-web

# Web 控制台 HTTPS / SIP UDP+TCP / SIP TLS / Prometheus
EXPOSE 8443 5060/udp 5060/tcp 5061/tcp 5080/udp 5080/tcp 5081/tcp 9100

# 以普通账号运行（非 root）
USER nsbc

ENTRYPOINT ["/opt/nsbc/entrypoint.sh"]

