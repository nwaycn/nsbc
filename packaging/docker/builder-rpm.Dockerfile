# syntax=docker/dockerfile:1.7
# ============================================================
# NSBC RPM (Rocky Linux 9 / EL9) 统一构建底座镜像
# 在原生 EL9 (glibc 2.34) 环境下编译 core / sidecar / console，
# 并内置 nfpm 直接产出 .rpm，避免跨发行版 glibc 版本不兼容问题。
# ============================================================

ARG EL_IMAGE=rockylinux:9
ARG PNPM_VERSION=10.33.0
ARG NFPM_VERSION=2.41.2
ARG RUST_VERSION=stable
FROM ${EL_IMAGE}

ARG PNPM_VERSION
ARG NFPM_VERSION
ARG RUST_VERSION
ARG TARGETARCH

RUN dnf -y install dnf-plugins-core epel-release \
    && dnf config-manager --set-enabled crb \
    && dnf -y install \
        gcc gcc-c++ make pkgconf-pkg-config git tar gzip findutils which \
        openssl-devel libsrtp-devel pcre2-devel libedit-devel sqlite-devel \
        python3 ca-certificates curl-minimal \
    && dnf -y module enable nodejs:20 \
    && dnf -y install nodejs npm \
    && npm install -g --no-fund --no-audit "pnpm@${PNPM_VERSION}" \
    && dnf clean all

# 安装 Rust 工具链（EL9 系统自带 rustc 过旧，走官方 rustup）
ENV CARGO_HOME=/usr/local/cargo \
    RUSTUP_HOME=/usr/local/rustup \
    PATH=/usr/local/cargo/bin:${PATH}

RUN curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs \
    | sh -s -- -y --profile minimal --default-toolchain "${RUST_VERSION}"

# 安装 nfpm（用于把 EL9 Staging 树直接打成 .rpm）
RUN set -euo pipefail \
    && case "${TARGETARCH:-$(uname -m)}" in \
         amd64|x86_64)  NFPM_ARCH=x86_64 ;; \
         arm64|aarch64) NFPM_ARCH=arm64 ;; \
         *) echo "unsupported arch: ${TARGETARCH:-$(uname -m)}" >&2; exit 1 ;; \
       esac \
    && curl -fsSL "https://github.com/goreleaser/nfpm/releases/download/v${NFPM_VERSION}/nfpm_${NFPM_VERSION}_Linux_${NFPM_ARCH}.tar.gz" \
       | tar -xz -C /usr/local/bin nfpm \
    && nfpm --version

ENV PNPM_STORE_DIR=/cache/pnpm-store \
    CI=true

WORKDIR /src
