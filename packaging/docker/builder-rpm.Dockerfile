# syntax=docker/dockerfile:1.7
# ============================================================
# NSBC RPM (Rocky Linux 9 / EL9) 统一构建底座镜像
# 在原生 EL9 (glibc 2.34) 环境下编译 core / sidecar / webui，
# 并内置 nfpm 直接产出 .rpm，避免跨发行版 glibc 版本不兼容问题。
#
# 国内加速（默认启用 CN_MIRROR=1；海外 CI 传 --build-arg CN_MIRROR=0 走官方源）：
#   - Rocky 9 / EPEL -> mirrors.aliyun.com + 10 线程并发 dnf
#   - rustup         -> rsproxy.cn
#   - npm / pnpm     -> registry.npmmirror.com
# ============================================================

ARG EL_IMAGE=rockylinux:9
ARG PNPM_VERSION=10.33.0
ARG NFPM_VERSION=2.41.2
ARG RUST_VERSION=stable
ARG CN_MIRROR=1
FROM ${EL_IMAGE}

ARG PNPM_VERSION
ARG NFPM_VERSION
ARG RUST_VERSION
ARG CN_MIRROR
ARG TARGETARCH

# 加速 dnf 并发下载；国内环境切阿里云 Rocky 9 与 EPEL 镜像
RUN set -eux \
    && printf 'max_parallel_downloads=10\nfastestmirror=True\n' >> /etc/dnf/dnf.conf \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         sed -e 's|^mirrorlist=|#mirrorlist=|g' \
             -e 's|^#baseurl=http://dl.rockylinux.org/\$contentdir|baseurl=https://mirrors.aliyun.com/rockylinux|g' \
             -i /etc/yum.repos.d/rocky*.repo; \
       fi \
    && dnf -y install dnf-plugins-core epel-release \
    && dnf config-manager --set-enabled crb \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         sed -e 's|^metalink=|#metalink=|g' \
             -e 's|^#baseurl=https://download.example/pub|baseurl=https://mirrors.aliyun.com|g' \
             -i /etc/yum.repos.d/epel*.repo; \
       fi \
    && dnf -y install \
        gcc gcc-c++ make pkgconf-pkg-config git tar gzip findutils which \
        libatomic openssl-devel libsrtp-devel pcre2-devel readline-devel sqlite-devel \
        python3 ca-certificates curl-minimal \
    && dnf -y module enable nodejs:20 \
    && dnf -y install nodejs npm \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         npm config set registry https://registry.npmmirror.com; \
       fi \
    && npm install -g --no-fund --no-audit "pnpm@${PNPM_VERSION}" \
    && dnf clean all

# 安装 Rust 工具链（EL9 系统自带 rustc 过旧，走 rustup；国内自动走 rsproxy.cn）
ENV CARGO_HOME=/usr/local/cargo \
    RUSTUP_HOME=/usr/local/rustup \
    PATH=/usr/local/cargo/bin:${PATH}

RUN set -eux \
    && if [ "${CN_MIRROR}" = "1" ]; then \
         export RUSTUP_DIST_SERVER=https://rsproxy.cn; \
         export RUSTUP_UPDATE_ROOT=https://rsproxy.cn/rustup; \
         curl --proto '=https' --tlsv1.2 -sSf https://rsproxy.cn/rustup-init.sh \
           | sh -s -- -y --profile minimal --default-toolchain "${RUST_VERSION}"; \
       else \
         curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs \
           | sh -s -- -y --profile minimal --default-toolchain "${RUST_VERSION}"; \
       fi

# 安装 nfpm（把 EL9 Staging 树直接打成 .rpm）
RUN set -eux \
    && case "${TARGETARCH:-$(uname -m)}" in \
         amd64|x86_64)  NFPM_ARCH=x86_64 ;; \
         arm64|aarch64) NFPM_ARCH=arm64 ;; \
         *) echo "unsupported arch: ${TARGETARCH:-$(uname -m)}" >&2; exit 1 ;; \
       esac \
    && URL="https://github.com/goreleaser/nfpm/releases/download/v${NFPM_VERSION}/nfpm_${NFPM_VERSION}_Linux_${NFPM_ARCH}.tar.gz" \
    && curl -fsSL --retry 3 --connect-timeout 15 "$URL" | tar -xz -C /usr/local/bin nfpm \
    && nfpm --version

ENV PNPM_STORE_DIR=/cache/pnpm-store \
    CI=true

WORKDIR /src
