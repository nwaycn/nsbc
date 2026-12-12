#!/usr/bin/env bash
# ============================================================
# NSBC Docker / OCI 镜像统一构建入口（单架构本地加载 / Buildx 多架构推送）
#
# 用法：
#   ./scripts/build/pkg-docker.sh                                      # 本地构建 runtime (nsbc:local)
#   ./scripts/build/pkg-docker.sh --target runtime-hostfw --tag nsbc:hostfw
#   ./scripts/build/pkg-docker.sh --features "" --tag nsbc:minimal     # 无 acme 精简镜像
#   ./scripts/build/pkg-docker.sh --platforms linux/amd64,linux/arm64 --tag ghcr.io/org/nsbc:1.0.0 --push
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TARGET="runtime"
TAG="nsbc:local"
PLATFORMS=""
PUSH=0
FEATURES="${NSBC_SIDECAR_FEATURES-acme}"
WITH_CURL="${NSBC_WITH_CURL:-0}"
RUST_IMAGE="${RUST_IMAGE:-rust:bookworm}"

while [ $# -gt 0 ]; do
    case "$1" in
        --target)    TARGET="$2"; shift 2 ;;
        --tag)       TAG="$2"; shift 2 ;;
        --platforms) PLATFORMS="$2"; shift 2 ;;
        --features)  FEATURES="$2"; shift 2 ;;
        --with-curl) WITH_CURL="1"; shift ;;
        --push)      PUSH=1; shift ;;
        -h|--help)
            sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

VERSION="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
GIT_SHA="$(git -C "$ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"

COMMON_ARGS=(
    -f "$ROOT/packaging/docker/Dockerfile"
    --target "$TARGET"
    --build-arg "RUST_IMAGE=$RUST_IMAGE"
    --build-arg "NSBC_VERSION=$VERSION"
    --build-arg "NSBC_GIT_SHA=$GIT_SHA"
    --build-arg "NSBC_SIDECAR_FEATURES=$FEATURES"
    --build-arg "NSBC_WITH_CURL=$WITH_CURL"
    -t "$TAG"
)

if [ -n "$PLATFORMS" ]; then
    EXTRA_ARGS=(--platform "$PLATFORMS")
    if [ "$PUSH" -eq 1 ]; then
        EXTRA_ARGS+=(--push)
    else
        EXTRA_ARGS+=(--load)
    fi
    echo "==> docker buildx build ($TARGET -> $TAG, platforms=$PLATFORMS, features=${FEATURES:-minimal})"
    docker buildx build "${COMMON_ARGS[@]}" "${EXTRA_ARGS[@]}" "$ROOT"
else
    echo "==> docker build ($TARGET -> $TAG, features=${FEATURES:-minimal})"
    DOCKER_BUILDKIT=1 docker build "${COMMON_ARGS[@]}" "$ROOT"
fi
