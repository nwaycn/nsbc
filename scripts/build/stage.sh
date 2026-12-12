#!/usr/bin/env bash
# ============================================================
# NSBC 统一编译阶段：在对应发行版原生容器内一次性编译 core + sidecar + console，
# 产出标准化中间树 build/stage/<distro>-<arch>/ + manifest.json，
# 供 pkg-tar.sh / pkg-rpm.sh 复用，避免重复编译。
#
# 用法：
#   ./scripts/build/stage.sh                                  # debian12 + amd64 + acme
#   ./scripts/build/stage.sh --distro el9 --arch amd64        # EL9 (glibc 2.34)
#   ./scripts/build/stage.sh --distro debian12 --arch arm64
#   ./scripts/build/stage.sh --features ""                    # 纯内网精简版（无 acme）
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DISTRO="debian12"
ARCH="amd64"
FEATURES="${NSBC_SIDECAR_FEATURES-acme}"
WITH_CURL="${NSBC_WITH_CURL:-0}"
REBUILD_BUILDER=0
RUST_IMAGE="${RUST_IMAGE:-rust:bookworm}"

while [ $# -gt 0 ]; do
    case "$1" in
        --distro)          DISTRO="$2"; shift 2 ;;
        --arch)            ARCH="$2"; shift 2 ;;
        --features)        FEATURES="$2"; shift 2 ;;
        --with-curl)       WITH_CURL="1"; shift ;;
        --rebuild-builder) REBUILD_BUILDER=1; shift ;;
        -h|--help)
            sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

case "$DISTRO" in
    debian12)
        BUILDER_DOCKERFILE="$ROOT/packaging/docker/builder-deb.Dockerfile"
        BUILDER_IMG="nsbc-builder-deb:${ARCH}"
        ;;
    el9)
        BUILDER_DOCKERFILE="$ROOT/packaging/docker/builder-rpm.Dockerfile"
        BUILDER_IMG="nsbc-builder-rpm:${ARCH}"
        ;;
    *)
        echo "unsupported distro: $DISTRO (expected debian12 or el9)" >&2
        exit 2 ;;
esac

case "$ARCH" in
    amd64|arm64) ;;
    *) echo "unsupported arch: $ARCH (expected amd64 or arm64)" >&2; exit 2 ;;
esac

command -v docker >/dev/null || { echo "docker not found" >&2; exit 1; }

VERSION="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
GIT_SHA="$(git -C "$ROOT" rev-parse --short=12 HEAD 2>/dev/null || echo unknown)"
STAGE_DIR="$ROOT/build/stage/${DISTRO}-${ARCH}"

if [ "$REBUILD_BUILDER" -eq 1 ] || ! docker image inspect "$BUILDER_IMG" >/dev/null 2>&1; then
    echo "==> building builder image: $BUILDER_IMG (linux/$ARCH)"
    BUILD_ARGS=()
    if [ "$DISTRO" = "debian12" ]; then
        BUILD_ARGS+=(--build-arg "RUST_IMAGE=$RUST_IMAGE")
    fi
    docker build \
        --platform "linux/$ARCH" \
        "${BUILD_ARGS[@]}" \
        -f "$BUILDER_DOCKERFILE" \
        -t "$BUILDER_IMG" \
        "$ROOT/packaging/docker"
fi

rm -rf "$STAGE_DIR"
mkdir -p "$STAGE_DIR"

echo "==> staging nsbc $VERSION ($DISTRO/$ARCH, features=${FEATURES:-minimal}) -> $STAGE_DIR"

docker run --rm \
    --platform "linux/$ARCH" \
    -v "$ROOT:/src-ro:ro" \
    -v "$STAGE_DIR:/stage" \
    -v "nsbc-cache-cargo:/usr/local/cargo/registry" \
    -v "nsbc-cache-cargo-git:/usr/local/cargo/git" \
    -v "nsbc-cache-pnpm:/cache/pnpm-store" \
    -e "NSBC_SIDECAR_FEATURES=$FEATURES" \
    -e "NSBC_WITH_CURL=$WITH_CURL" \
    -e "NSBC_VERSION=$VERSION" \
    -e "NSBC_GIT_SHA=$GIT_SHA" \
    -e "NSBC_DISTRO=$DISTRO" \
    -e "NSBC_ARCH=$ARCH" \
    "$BUILDER_IMG" \
    bash -ceu '
        mkdir -p /work/src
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
            --exclude=./debian \
            --exclude=./client \
            --exclude=./testing \
            --exclude=./examples \
            --exclude=./审计报告 \
            -cf - . | tar -C /work/src -xf -

        cd /work/src

        echo "--- [1/3] building core (C) ---"
        bash configure --prefix=/usr
        make -j"$(nproc)" NSBC_WITH_CURL="${NSBC_WITH_CURL}"

        echo "--- [2/3] building sidecar (Rust, features=${NSBC_SIDECAR_FEATURES:-minimal}) ---"
        (
            cd web
            if [ -n "${NSBC_SIDECAR_FEATURES}" ]; then
                cargo build --release --locked --bin nsbc-web --features "${NSBC_SIDECAR_FEATURES}"
            else
                cargo build --release --locked --bin nsbc-web
            fi
        )

        echo "--- [3/3] building console (Vue3 + Vite) ---"
        (
            cd web/ui2
            if [ -n "${PNPM_STORE_DIR:-}" ]; then
                pnpm config set store-dir "$PNPM_STORE_DIR"
            fi
            pnpm install --frozen-lockfile
            pnpm run build
        )

        echo "--- collecting standardized stage tree ---"
        install -d /stage/bin /stage/mod /stage/web /stage/conf /stage/share
        install -m 0755 nsbcd                      /stage/bin/nsbcd
        install -m 0755 nsbc_cli                   /stage/bin/nsbc_cli
        install -m 0755 web/target/release/nsbc-web /stage/bin/nsbc-web
        install -m 0644 build/mod/mod.load         /stage/mod/mod.load
        install -m 0644 build/mod/*.so             /stage/mod/
        cp -a web/static                           /stage/web/static
        install -m 0644 conf/nsbc.yaml             /stage/conf/nsbc.yaml
        install -m 0755 packaging/common/scripts/patch_config.py /stage/share/patch_config.py
        install -m 0755 packaging/common/scripts/geoip-update.sh /stage/share/geoip-update.sh

        # 生成构建清单 manifest.json（含产物校验与元信息）
        python3 - <<PY
import hashlib, json, os, datetime

stage = "/stage"
files = {}
for root, _, names in os.walk(stage):
    for n in sorted(names):
        p = os.path.join(root, n)
        if not os.path.isfile(p) or os.path.islink(p):
            continue
        rel = os.path.relpath(p, stage)
        if rel == "manifest.json":
            continue
        h = hashlib.sha256()
        with open(p, "rb") as f:
            for chunk in iter(lambda: f.read(65536), b""):
                h.update(chunk)
        files[rel] = h.hexdigest()

manifest = {
    "version": os.environ["NSBC_VERSION"],
    "git_sha": os.environ["NSBC_GIT_SHA"],
    "distro": os.environ["NSBC_DISTRO"],
    "arch": os.environ["NSBC_ARCH"],
    "sidecar_features": os.environ["NSBC_SIDECAR_FEATURES"],
    "with_curl": os.environ["NSBC_WITH_CURL"] == "1",
    "built_at_utc": datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
    "sha256": {k: files[k] for k in sorted(files)},
}
with open(os.path.join(stage, "manifest.json"), "w", encoding="utf-8") as f:
    json.dump(manifest, f, indent=2, ensure_ascii=False)
    f.write("\n")
PY
    '

echo "==> staged successfully: $STAGE_DIR"
ls -lh "$STAGE_DIR/bin" "$STAGE_DIR/manifest.json"
