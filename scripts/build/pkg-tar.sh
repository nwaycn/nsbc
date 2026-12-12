#!/usr/bin/env bash
# ============================================================
# NSBC 通用离线 Tarball 打包（内嵌自包含 install.sh / uninstall.sh 与 systemd 单元）
#
# 用法：
#   ./scripts/build/pkg-tar.sh                                # debian12 + amd64
#   ./scripts/build/pkg-tar.sh --distro el9 --arch amd64      # EL9 (Rocky/RHEL 9)
#   ./scripts/build/pkg-tar.sh --arch arm64 --skip-stage      # 复用已有 stage 产物
#   ./scripts/build/pkg-tar.sh --features ""                  # 纯内网精简包（无 acme）
#
# 产物：dist/nsbc-<version>-linux-<distro>-<arch>.tar.gz
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="$ROOT/dist"
DISTRO="debian12"
ARCH="amd64"
FEATURES="${NSBC_SIDECAR_FEATURES-acme}"
WITH_CURL="${NSBC_WITH_CURL:-0}"
SKIP_STAGE=0
REBUILD_BUILDER=0

while [ $# -gt 0 ]; do
    case "$1" in
        amd64|arm64)       ARCH="$1"; shift ;;
        --distro)          DISTRO="$2"; shift 2 ;;
        --arch)            ARCH="$2"; shift 2 ;;
        --features)        FEATURES="$2"; shift 2 ;;
        --with-curl)       WITH_CURL="1"; shift ;;
        --skip-stage)      SKIP_STAGE=1; shift ;;
        --rebuild-builder) REBUILD_BUILDER=1; shift ;;
        -h|--help)
            sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

VERSION="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
STAGE_DIR="$ROOT/build/stage/${DISTRO}-${ARCH}"

if [ "$SKIP_STAGE" -eq 0 ] || [ ! -d "$STAGE_DIR/bin" ]; then
    STAGE_ARGS=(--distro "$DISTRO" --arch "$ARCH" --features "$FEATURES")
    [ "$WITH_CURL" = "1" ] && STAGE_ARGS+=(--with-curl)
    [ "$REBUILD_BUILDER" -eq 1 ] && STAGE_ARGS+=(--rebuild-builder)
    "$ROOT/scripts/build/stage.sh" "${STAGE_ARGS[@]}"
fi

SUFFIX=""
[ -z "$FEATURES" ] && SUFFIX="-minimal"

PKG_NAME="nsbc-${VERSION}-linux-${DISTRO}-${ARCH}${SUFFIX}"
BUNDLE_ROOT="$ROOT/build/pkg-tar"
BUNDLE_DIR="$BUNDLE_ROOT/$PKG_NAME"

rm -rf "$BUNDLE_DIR"
mkdir -p "$BUNDLE_DIR" "$OUT_DIR"

# 1) 拷贝标准化产物树
cp -a "$STAGE_DIR"/. "$BUNDLE_DIR/"

# 2) 渲染 /opt/nsbc 布局的 systemd 单元并打包进 tarball
"$ROOT/scripts/build/render-systemd.sh" --layout prefix --out "$BUNDLE_DIR/systemd"
cp -f "$ROOT/packaging/common/systemd/nsbc-tmpfiles.conf"        "$BUNDLE_DIR/systemd/"
cp -f "$ROOT/packaging/common/systemd/nsbc-geoip-update.service" "$BUNDLE_DIR/systemd/"
cp -f "$ROOT/packaging/common/systemd/nsbc-geoip-update.timer"   "$BUNDLE_DIR/systemd/"

# 3) 放入自包含安装/卸载脚本与文档
install -m 0755 "$ROOT/packaging/tarball/install.sh"   "$BUNDLE_DIR/install.sh"
install -m 0755 "$ROOT/packaging/tarball/uninstall.sh" "$BUNDLE_DIR/uninstall.sh"
install -m 0644 "$ROOT/LICENSE"                        "$BUNDLE_DIR/LICENSE"

OUT_TAR="$OUT_DIR/${PKG_NAME}.tar.gz"
tar -C "$BUNDLE_ROOT" -czf "$OUT_TAR" "$PKG_NAME"

echo "==> built offline tarball:"
ls -lh "$OUT_TAR"
