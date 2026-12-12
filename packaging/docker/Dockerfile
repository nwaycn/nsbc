# syntax=docker/dockerfile:1.7
# ============================================================
# NSBC 一体化生产镜像：core (nsbcd) + sidecar (nsbc-web) + console (Vue3)
# 三个编译阶段完全并行，互不污染层缓存：
#   1) core-builder     -> nsbcd, nsbc_cli, mod/*.so
#   2) sidecar-builder  -> nsbc-web（默认启用 --features acme）
#   3) console-builder  -> web/static/ui2
#   4) runtime          -> 默认运行镜像（非 root nsbc，CAP_NET_BIND_SERVICE）
#   5) runtime-hostfw   -> 生产宿主机网络镜像（含 nftables + CAP_NET_ADMIN）
#
# 构建示例（仓库根目录执行）：
#   docker build -f packaging/docker/Dockerfile -t nsbc:local .
#   docker build -f packaging/docker/Dockerfile --target runtime-hostfw -t nsbc:hostfw .
#   docker build -f packaging/docker/Dockerfile --build-arg NSBC_SIDECAR_FEATURES="" -t nsbc:minimal .
# ============================================================

ARG RUST_IMAGE=rust:bookworm
ARG NODE_IMAGE=node:20-bookworm-slim
ARG DEBIAN_IMAGE=debian:bookworm-slim

# ---------- Stage 1 (并行): 编译 C 核心 (core) ----------
FROM ${DEBIAN_IMAGE} AS core-builder

ARG NSBC_WITH_CURL=0
ARG SOURCE_DATE_EPOCH=0

ENV DEBIAN_FRONTEND=noninteractive
RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,target=/var/lib/apt,sharing=locked \
    apt-get update && apt-get install -y --no-install-recommends \
        build-essential pkg-config \
        libssl-dev libsrtp2-dev libpcre2-dev libedit-dev \
        ca-certificates \
    && if [ "$NSBC_WITH_CURL" = "1" ]; then \
         apt-get install -y --no-install-recommends libcurl4-openssl-dev; \
       fi

WORKDIR /build
COPY configure Makefile ./
COPY conf ./conf
COPY 3rd ./3rd
COPY src ./src

# configure 在仓库里没有可执行位，必须用 `bash configure` 调用
RUN bash configure && make -j"$(nproc)" NSBC_WITH_CURL="${NSBC_WITH_CURL}"

# ---------- Stage 2 (并行): 编译 Rust 边车 (sidecar) ----------
FROM ${RUST_IMAGE} AS sidecar-builder

# 默认开启 acme（公网自动证书）；内网精简镜像可传 --build-arg NSBC_SIDECAR_FEATURES=""
ARG NSBC_SIDECAR_FEATURES=acme

ENV DEBIAN_FRONTEND=noninteractive
RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,target=/var/lib/apt,sharing=locked \
    apt-get update && apt-get install -y --no-install-recommends \
        pkg-config libssl-dev libsqlite3-dev

WORKDIR /build/web

# 先只拷贝清单与锁文件预热依赖层，改业务代码不重编依赖
COPY web/Cargo.toml web/Cargo.lock ./
RUN --mount=type=cache,target=/usr/local/cargo/registry,sharing=locked \
    --mount=type=cache,target=/usr/local/cargo/git,sharing=locked \
    mkdir -p src && printf 'fn main() {}\n' > src/main.rs \
    && if [ -n "$NSBC_SIDECAR_FEATURES" ]; then \
         cargo build --release --locked --bin nsbc-web --features "$NSBC_SIDECAR_FEATURES"; \
       else \
         cargo build --release --locked --bin nsbc-web; \
       fi \
    && rm -rf src

COPY web/src ./src
RUN --mount=type=cache,target=/usr/local/cargo/registry,sharing=locked \
    --mount=type=cache,target=/usr/local/cargo/git,sharing=locked \
    touch src/main.rs \
    && if [ -n "$NSBC_SIDECAR_FEATURES" ]; then \
         cargo build --release --locked --bin nsbc-web --features "$NSBC_SIDECAR_FEATURES"; \
       else \
         cargo build --release --locked --bin nsbc-web; \
       fi

# ---------- Stage 3 (并行): 编译 Vue3 管理台 (console) ----------
FROM ${NODE_IMAGE} AS console-builder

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

# ---------- Stage 4: 默认运行时 (standard / bridge 网络) ----------
FROM ${DEBIAN_IMAGE} AS runtime

ARG NSBC_VERSION=1.0.0
ARG NSBC_GIT_SHA=unknown

LABEL org.opencontainers.image.title="NSBC" \
      org.opencontainers.image.description="NSBC unified SIP/Media SBC (core + sidecar + console)" \
      org.opencontainers.image.version="${NSBC_VERSION}" \
      org.opencontainers.image.revision="${NSBC_GIT_SHA}" \
      org.opencontainers.image.licenses="Apache-2.0"

ENV DEBIAN_FRONTEND=noninteractive
# libatomic1：registrar 128-bit 单 CAS 依赖；libcap2-bin：setcap 授予 443 绑定能力
RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,target=/var/lib/apt,sharing=locked \
    apt-get update && apt-get install -y --no-install-recommends \
        libssl3 libsrtp2-1 libpcre2-8-0 libedit2 libatomic1 ca-certificates \
        libcap2-bin

# 布局与 conf/nsbc.yaml 的相对路径约定一致
WORKDIR /opt/nsbc

COPY --from=core-builder    /build/nsbcd                     /opt/nsbc/nsbcd
COPY --from=core-builder    /build/nsbc_cli                  /opt/nsbc/nsbc_cli
COPY --from=core-builder    /build/mod                       /opt/nsbc/mod
COPY --from=core-builder    /build/conf                      /opt/nsbc/conf
COPY --from=sidecar-builder /build/web/target/release/nsbc-web /opt/nsbc/nsbc-web
COPY web/static                                              /opt/nsbc/web/static
COPY --from=console-builder /build/web/static/ui2            /opt/nsbc/web/static/ui2
COPY packaging/docker/entrypoint.sh                          /opt/nsbc/entrypoint.sh

# 独立非特权系统账号 nsbc（uid/gid 固定 1000，便于 bind mount 属主对齐）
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
EXPOSE 443 8443 5060/udp 5060/tcp 5061/tcp 5080/udp 5080/tcp 5081/tcp 9100

USER nsbc
ENTRYPOINT ["/opt/nsbc/entrypoint.sh"]

# ---------- Stage 5: 宿主机网络加固运行时 (host-fw: 含 nftables + CAP_NET_ADMIN) ----------
# 配合 ops/compose/compose.prod.yml（network_mode: host + cap_add: [NET_BIND_SERVICE, NET_ADMIN]）
FROM runtime AS runtime-hostfw

USER root
RUN --mount=type=cache,target=/var/cache/apt,sharing=locked \
    --mount=type=cache,target=/var/lib/apt,sharing=locked \
    apt-get update && apt-get install -y --no-install-recommends nftables \
    && setcap cap_net_bind_service,cap_net_admin=+ep /opt/nsbc/nsbc-web

USER nsbc
ENTRYPOINT ["/opt/nsbc/entrypoint.sh"]
