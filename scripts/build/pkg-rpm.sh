#!/usr/bin/env bash
# ============================================================
# NSBC RPM 打包（EL9 原生构建 + nfpm）
#
# 用法：
#   ./scripts/build/pkg-rpm.sh                       # x86_64 (amd64)
#   ./scripts/build/pkg-rpm.sh --arch arm64          # aarch64 (arm64)
#   ./scripts/build/pkg-rpm.sh --skip-stage          # 复用已有 build/stage/el9-<arch>
#   ./scripts/build/pkg-rpm.sh --features ""         # 纯内网精简包（无 acme）
#
# 产物：dist/nsbc-<version>-1.<rpm_arch>.rpm
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
OUT_DIR="$ROOT/dist"
ARCH="amd64"
FEATURES="${NSBC_SIDECAR_FEATURES-acme}"
WITH_CURL="${NSBC_WITH_CURL:-0}"
SKIP_STAGE=0
REBUILD_BUILDER=0

while [ $# -gt 0 ]; do
    case "$1" in
        amd64|arm64)       ARCH="$1"; shift ;;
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

case "$ARCH" in
    amd64) RPM_ARCH=x86_64 ;;
    arm64) RPM_ARCH=aarch64 ;;
    *) echo "unsupported arch: $ARCH (expected amd64 or arm64)" >&2; exit 2 ;;
esac

VERSION="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
STAGE_DIR="$ROOT/build/stage/el9-${ARCH}"
RENDER_DIR="$ROOT/build/pkg-rpm/el9-${ARCH}"
BUILDER_IMG="nsbc-builder-rpm:${ARCH}"

if [ "$SKIP_STAGE" -eq 0 ] || [ ! -d "$STAGE_DIR/bin" ]; then
    STAGE_ARGS=(--distro el9 --arch "$ARCH" --features "$FEATURES")
    [ "$WITH_CURL" = "1" ] && STAGE_ARGS+=(--with-curl)
    [ "$REBUILD_BUILDER" -eq 1 ] && STAGE_ARGS+=(--rebuild-builder)
    "$ROOT/scripts/build/stage.sh" "${STAGE_ARGS[@]}"
fi

rm -rf "$RENDER_DIR"
mkdir -p "$RENDER_DIR" "$OUT_DIR"

# 1) 渲染 FHS 布局的 systemd 单元与正式配置文件
"$ROOT/scripts/build/render-systemd.sh" --layout fhs --out "$RENDER_DIR"
python3 "$ROOT/packaging/common/scripts/patch_config.py" \
    "$STAGE_DIR/conf/nsbc.yaml" "$RENDER_DIR/nsbc.yaml" \
    --ip "" \
    --web-bind "0.0.0.0:443" \
    --db-dsn "sqlite:///var/lib/nsbc/db/web.db" \
    --recording-dir "/var/lib/nsbc/recordings" \
    --set "log.path=/var/log/nsbc/nsbcd.log" \
    --set "log.audit_path=/var/log/nsbc/audit.jsonl" \
    --set "audit.file=/var/log/nsbc/audit.jsonl" \
    --set "net.tls_cert=/var/lib/nsbc/tls/cert.pem" \
    --set "net.tls_key=/var/lib/nsbc/tls/key.pem" \
    --set "web.tls.cert_path=/var/lib/nsbc/tls/cert.pem" \
    --set "web.tls.key_path=/var/lib/nsbc/tls/key.pem" \
    --set "web.tls.acme_cache_dir=/var/lib/nsbc/acme-cache" \
    --set "system.config_snapshot_dir=/var/lib/nsbc/data/snapshots"

# 2) 渲染 nfpm.yaml（容器内挂载路径）
sed \
    -e "s|@RPM_ARCH@|${RPM_ARCH}|g" \
    -e "s|@VERSION@|${VERSION}|g" \
    -e "s|@STAGE_DIR@|/stage|g" \
    -e "s|@RENDER_DIR@|/render|g" \
    -e "s|@REPO_DIR@|/repo|g" \
    "$ROOT/packaging/rpm/nfpm.yaml.in" > "$RENDER_DIR/nfpm.yaml"

OUT_RPM="nsbc-${VERSION}-1.${RPM_ARCH}.rpm"
echo "==> packaging RPM via nfpm: dist/${OUT_RPM}"

docker run --rm \
    --platform "linux/$ARCH" \
    -v "$ROOT:/repo:ro" \
    -v "$STAGE_DIR:/stage:ro" \
    -v "$RENDER_DIR:/render:ro" \
    -v "$OUT_DIR:/out" \
    "$BUILDER_IMG" \
    nfpm package --config /render/nfpm.yaml --packager rpm --target "/out/${OUT_RPM}"

echo
echo "==> built RPM artifact:"
ls -lh "$OUT_DIR/$OUT_RPM"
