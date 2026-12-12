#!/bin/bash
# ============================================================
# NSBC Debian 包构建（在容器里跑 dpkg-buildpackage）
#
#   ./scripts/build-deb.sh              → 构建 .deb（默认 amd64）
#   ./scripts/build-deb.sh arm64        → 构建 arm64
#   ./scripts/build-deb.sh --no-docker  → 直接在本机跑（需要 Debian/Ubuntu
#                                         且已装 dpkg-dev / build-essential）
#
# 为什么必须走容器：C 核心 nsbcd 是 Linux 专用（epoll/eventfd/accept4），
# 且 dpkg-buildpackage 只在 Debian 系存在。macOS 开发机上没有这两样东西。
# 容器里做完整的三段构建：configure+make / cargo / npm。
#
# 产物：dist/nsbc_<version>_<arch>.deb
#
# 产物为什么放 dist/：
#   dpkg-buildpackage 原生把 .deb / .changes / .buildinfo 扔在源码树的上一级
#   （容器里就是 /nsbc_*.deb），那是 dpkg 的硬性行为，不便取回也不好看；
#   仓库里的约定是发布产物统一进 dist/（已有 nsbc-linux-*.tar.gz），
#   所以这里把 dpkg 的原生产物收集到 dist/，并把 .changes/.buildinfo 一并带上。
#   .local/ 留给临时/中间产物（构建日志、scratch 数据），不放交付物。
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT_DIR="$ROOT/dist"
ARCH="${1:-amd64}"
USE_DOCKER=1

case "$ARCH" in
    --no-docker) USE_DOCKER=0; ARCH=amd64 ;;
    amd64|arm64) ;;
    *) echo "unknown arch: $ARCH (expected amd64 / arm64 / --no-docker)" >&2; exit 2 ;;
esac

# Debian 侧架构名 → dpkg --print-architecture 名
case "$ARCH" in
    amd64) DEB_ARCH=amd64 ;;
    arm64) DEB_ARCH=arm64 ;;
esac

if [ "$USE_DOCKER" = "1" ]; then
    command -v docker >/dev/null || { echo "docker not found" >&2; exit 1; }

    # 架构 → 基础镜像与交叉工具链
    case "$DEB_ARCH" in
        amd64) BASE=rust:bookworm ;;
        arm64) BASE=rust:bookworm ;;
    esac

    echo "==> building nsbc .deb inside container ($DEB_ARCH)"
    mkdir -p "$OUT_DIR"

    docker run --rm \
        --platform "linux/$DEB_ARCH" \
        -v "$ROOT:/src" \
        -v "$OUT_DIR:/out" \
        -w /src \
        "$BASE" \
        bash -c '
            set -e
            export DEBIAN_FRONTEND=noninteractive

            apt-get update
            # cargo/rustc 必须装成 dpkg 包 —— dpkg-checkbuilddeps 只认 dpkg 数据库，
            # 而镜像里的 cargo 是 rustup 装的（不在 dpkg 里）会被判为缺依赖。
            # 装完之后 PATH 里 /usr/local/cargo/bin 仍优先，实际用的还是 rustup 的新版工具链
            # （bookworm 自带的 rustc 太旧，编不动 edition2021 + sqlx 0.8 这套依赖）。
            apt-get install -y --no-install-recommends \
                build-essential pkg-config \
                libssl-dev libsrtp2-dev libpcre2-dev libedit-dev libsqlite3-dev \
                debhelper devscripts cargo rustc \
                nodejs npm ca-certificates python3 openssl \
                libcap2-bin

            # 前端包管理器跟仓库走：web/ui2/package.json 的 packageManager = pnpm@10.33.0。
            # Debian 仓库没有 pnpm 包，只能用 npm -g 装固定版本（版本号与 packageManager 一致）。
            npm install -g --no-fund --no-audit pnpm@10.33.0

            # 容器里没有可执行位的 configure 必须用 bash 调用
            bash configure --prefix=/usr

            # dpkg-buildpackage 会自己跑 debian/rules（内含 make + cargo + npm）
            dpkg-buildpackage -b -us -uc --no-sign

            # dpkg 的原生产物落在源码树上一级（容器里是 /），收集到 /out
            cp -f ../nsbc_*_'"$DEB_ARCH"'.deb /out/ 2>/dev/null || true
            cp -f ../nsbc_*.changes /out/ 2>/dev/null || true
            cp -f ../nsbc_*.buildinfo /out/ 2>/dev/null || true
        '

    echo
    echo "==> built artifacts:"
    ls -lh "$OUT_DIR" || true
else
    echo "==> building nsbc .deb natively (requires Debian/Ubuntu + dpkg-dev)"
    mkdir -p "$OUT_DIR"
    dpkg-buildpackage -b -us -uc --no-sign
fi
