#!/usr/bin/env bash
# ============================================================
# NSBC Debian 包构建（隔离容器 + 统一 builder 底座 + 持久化缓存卷）
#
# 用法：
#   ./scripts/build/pkg-deb.sh                       # amd64，默认启用 acme
#   ./scripts/build/pkg-deb.sh --arch arm64          # arm64
#   ./scripts/build/pkg-deb.sh --features ""         # 纯内网精简包（无 acme）
#   ./scripts/build/pkg-deb.sh --no-docker           # Debian 宿主机原生构建
#   ./scripts/build/pkg-deb.sh --rebuild-builder     # 强制重建 builder 镜像
#
# 产物：dist/nsbc_<version>-1_<arch>.deb（附 .changes / .buildinfo）
# 隔离性：宿主机仓库只读挂载到 /src-ro，构建全程在容器 /work 中完成，不污染宿主机工作区。
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="$ROOT/dist"
ARCH="amd64"
USE_DOCKER=1
REBUILD_BUILDER=0
FEATURES="${NSBC_SIDECAR_FEATURES-acme}"
WITH_CURL="${NSBC_WITH_CURL:-0}"
RUST_IMAGE="${RUST_IMAGE:-rust:bookworm}"

# 兼容位置参数：./scripts/build/pkg-deb.sh amd64|arm64|--no-docker
while [ $# -gt 0 ]; do
    case "$1" in
        amd64|arm64)        ARCH="$1"; shift ;;
        --arch)             ARCH="$2"; shift 2 ;;
        --features)         FEATURES="$2"; shift 2 ;;
        --with-curl)        WITH_CURL="1"; shift ;;
        --no-docker)        USE_DOCKER=0; shift ;;
        --rebuild-builder)  REBUILD_BUILDER=1; shift ;;
        -h|--help)
            sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

case "$ARCH" in
    amd64|arm64) ;;
    *) echo "unsupported arch: $ARCH (expected amd64 or arm64)" >&2; exit 2 ;;
esac

# ---- 0. 版本与模板一致性预检 ----
VERSION="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
CHANGELOG_VER="$(sed -n '1s/^nsbc (\([^)-]*\).*/\1/p' "$ROOT/debian/changelog")"
if [ "$VERSION" != "$CHANGELOG_VER" ]; then
    echo "ERROR: VERSION ($VERSION) 与 debian/changelog ($CHANGELOG_VER) 不一致，请先运行 scripts/release/bump-version.sh" >&2
    exit 1
fi
"$ROOT/scripts/build/render-systemd.sh" --check

mkdir -p "$OUT_DIR"

if [ "$USE_DOCKER" -eq 0 ]; then
    echo "==> building nsbc .deb natively (version=$VERSION, features=${FEATURES:-minimal})"
    NSBC_SIDECAR_FEATURES="$FEATURES" NSBC_WITH_CURL="$WITH_CURL" \
        dpkg-buildpackage -b -us -uc --no-sign
    cp -f "$ROOT"/../nsbc_*"$VERSION"*_"$ARCH".deb "$OUT_DIR/" 2>/dev/null || true
    cp -f "$ROOT"/../nsbc_*"$VERSION"*.changes "$OUT_DIR/" 2>/dev/null || true
    cp -f "$ROOT"/../nsbc_*"$VERSION"*.buildinfo "$OUT_DIR/" 2>/dev/null || true
    ls -lh "$OUT_DIR"/nsbc_*_"$ARCH".deb || true
    exit 0
fi

command -v docker >/dev/null || { echo "docker not found" >&2; exit 1; }

BUILDER_IMG="nsbc-builder-deb:${ARCH}"
if [ "$REBUILD_BUILDER" -eq 1 ] || ! docker image inspect "$BUILDER_IMG" >/dev/null 2>&1; then
    echo "==> building Debian builder image: $BUILDER_IMG (linux/$ARCH)"
    docker build \
        --platform "linux/$ARCH" \
        --build-arg "RUST_IMAGE=$RUST_IMAGE" \
        -f "$ROOT/packaging/docker/builder-deb.Dockerfile" \
        -t "$BUILDER_IMG" \
        "$ROOT/packaging/docker"
fi

echo "==> building nsbc $VERSION .deb inside isolated container ($ARCH, features=${FEATURES:-minimal})"

docker run --rm \
    --platform "linux/$ARCH" \
    -v "$ROOT:/src-ro:ro" \
    -v "$OUT_DIR:/out" \
    -v "nsbc-cache-cargo:/usr/local/cargo/registry" \
    -v "nsbc-cache-cargo-git:/usr/local/cargo/git" \
    -v "nsbc-cache-pnpm:/cache/pnpm-store" \
    -e "NSBC_SIDECAR_FEATURES=$FEATURES" \
    -e "NSBC_WITH_CURL=$WITH_CURL" \
    "$BUILDER_IMG" \
    bash -ceu '
        mkdir -p /work/src
        # 干净拷贝源码到容器独立目录，完全不污染宿主机仓库
        tar -C /src-ro \
            --exclude=./.git \
            --exclude=./.local \
            --exclude=./.worktrees \
            --exclude=./.pnpm-store \
            --exclude=./build \
            --exclude=./dist \
            --exclude=./db \
            --exclude=./logs \
            --exclude=./tls \
            --exclude=./web/target \
            --exclude=./web/ui2/node_modules \
            --exclude=./web/static/ui2 \
            --exclude=./debian/nsbc \
            --exclude=./debian/tmp \
            --exclude=./debian/.debhelper \
            --exclude=./debian/files \
            --exclude=./debian/debhelper-build-stamp \
            --exclude=./debian/*.debhelper* \
            --exclude=./debian/*.substvars \
            --exclude=./client \
            --exclude=./testing \
            --exclude=./examples \
            --exclude=./审计报告 \
            -cf - . | tar -C /work/src -xf -

        cd /work/src
        if [ "${NSBC_WITH_CURL:-0}" = "1" ]; then
            apt-get update && apt-get install -y --no-install-recommends libcurl4-openssl-dev
        fi

        dpkg-buildpackage -b -us -uc --no-sign

        cp -f /work/nsbc_*_'"$ARCH"'.deb /out/
        cp -f /work/nsbc_*.changes /out/ 2>/dev/null || true
        cp -f /work/nsbc_*.buildinfo /out/ 2>/dev/null || true
    '

echo
echo "==> built Debian artifacts in dist/:"
ls -lh "$OUT_DIR"/nsbc_*_"$ARCH".deb "$OUT_DIR"/nsbc_*.changes "$OUT_DIR"/nsbc_*.buildinfo 2>/dev/null || true
