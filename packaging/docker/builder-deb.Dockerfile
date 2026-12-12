# syntax=docker/dockerfile:1.7
# ============================================================
# NSBC Debian 12 (Bookworm) 统一构建底座镜像
# 预装 C 核心编译依赖 + Rust(rustup + dpkg 占位包) + Node 20/pnpm + debhelper
# 供 scripts/build/pkg-deb.sh 与 scripts/build/stage.sh (debian12) 复用。
#
# 国内加速（默认启用 CN_MIRROR=1；海外 CI 传 --build-arg CN_MIRROR=0 走官方源）：
#   - Debian Bookworm APT -> mirrors.aliyun.com
#   - npm / pnpm          -> registry.npmmirror.com
# ============================================================

ARG RUST_IMAGE=rust:bookworm
ARG PNPM_VERSION=10.33.0
ARG CN_MIRROR=1
FROM ${RUST_IMAGE}

ARG PNPM_VERSION
ARG CN_MIRROR
ENV DEBIAN_FRONTEND=noninteractive

RUN set -eux \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         sed -i 's|deb.debian.org|mirrors.aliyun.com|g; s|security.debian.org|mirrors.aliyun.com|g' \
             /etc/apt/sources.list.d/debian.sources 2>/dev/null || true; \
         sed -i 's|deb.debian.org|mirrors.aliyun.com|g; s|security.debian.org|mirrors.aliyun.com|g' \
             /etc/apt/sources.list 2>/dev/null || true; \
       fi \
    && apt-get update && apt-get install -y --no-install-recommends \
        build-essential pkg-config \
        libssl-dev libsrtp2-dev libpcre2-dev libedit-dev libsqlite3-dev \
        debhelper devscripts dpkg-dev cargo rustc \
        nodejs npm ca-certificates python3 openssl \
        libcap2-bin curl git \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         npm config set registry https://registry.npmmirror.com; \
       fi \
    && npm install -g --no-fund --no-audit "pnpm@${PNPM_VERSION}" \
    && rm -rf /var/lib/apt/lists/*

# /usr/local/cargo/bin 在 PATH 中优先于 /usr/bin，既满足 dpkg-checkbuilddeps，
# 又使用镜像自带的新版 rustup 工具链。
ENV PNPM_STORE_DIR=/cache/pnpm-store \
    CARGO_HOME=/usr/local/cargo \
    CI=true

WORKDIR /src
