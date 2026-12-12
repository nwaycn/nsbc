#!/usr/bin/env bash
# ============================================================
# 从唯一模板 packaging/common/systemd/*.service.in 渲染 systemd 单元
#
# 用法：
#   ./scripts/build/render-systemd.sh --layout fhs --out <dir>
#   ./scripts/build/render-systemd.sh --layout prefix --out <dir>
#   ./scripts/build/render-systemd.sh --sync-debian
#   ./scripts/build/render-systemd.sh --check
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TPL_DIR="$ROOT/packaging/common/systemd"

LAYOUT=""
OUT_DIR=""
MODE="render"

while [ $# -gt 0 ]; do
    case "$1" in
        --layout)      LAYOUT="$2"; shift 2 ;;
        --out)         OUT_DIR="$2"; shift 2 ;;
        --sync-debian) MODE="sync-debian"; shift ;;
        --check)       MODE="check"; shift ;;
        -h|--help)
            sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

render_one() {
    local layout="$1"
    local src="$2"
    local dst="$3"
    local bin_dir web_workdir conf_file db_dsn audit_file log_dir rw_paths

    case "$layout" in
        fhs)
            bin_dir="/usr/lib/nsbc"
            web_workdir="/usr/lib/nsbc/web"
            conf_file="/etc/nsbc/nsbc.yaml"
            db_dsn="sqlite:///var/lib/nsbc/db/web.db"
            audit_file="/var/log/nsbc/audit.jsonl"
            log_dir="/var/log/nsbc"
            rw_paths="/var/lib/nsbc /var/log/nsbc /run/nsbc"
            ;;
        prefix)
            bin_dir="/opt/nsbc"
            web_workdir="/opt/nsbc/web"
            conf_file="/opt/nsbc/conf/nsbc.yaml"
            db_dsn="sqlite:///opt/nsbc/db/web.db"
            audit_file="/opt/nsbc/logs/audit.jsonl"
            log_dir="/opt/nsbc/logs"
            rw_paths="/opt/nsbc/logs /opt/nsbc/db /opt/nsbc/tls /opt/nsbc/data /var/lib/nsbc /var/log/nsbc /run/nsbc"
            ;;
        *)
            echo "invalid layout: $layout (expected fhs or prefix)" >&2
            exit 2
            ;;
    esac

    sed \
        -e "s|@BIN_DIR@|${bin_dir}|g" \
        -e "s|@WEB_WORKDIR@|${web_workdir}|g" \
        -e "s|@CONF_FILE@|${conf_file}|g" \
        -e "s|@DB_DSN@|${db_dsn}|g" \
        -e "s|@AUDIT_FILE@|${audit_file}|g" \
        -e "s|@LOG_DIR@|${log_dir}|g" \
        -e "s|@READ_WRITE_PATHS@|${rw_paths}|g" \
        "$src" > "$dst"
}

case "$MODE" in
    render)
        [ -n "$LAYOUT" ] && [ -n "$OUT_DIR" ] || {
            echo "usage: $0 --layout {fhs|prefix} --out <dir>" >&2
            exit 2
        }
        mkdir -p "$OUT_DIR"
        render_one "$LAYOUT" "$TPL_DIR/nsbcd.service.in"             "$OUT_DIR/nsbcd.service"
        render_one "$LAYOUT" "$TPL_DIR/nsbc-web.service.in"          "$OUT_DIR/nsbc-web.service"
        render_one "$LAYOUT" "$TPL_DIR/nsbc-geoip-update.service.in" "$OUT_DIR/nsbc-geoip-update.service"
        ;;
    sync-debian)
        render_one fhs "$TPL_DIR/nsbcd.service.in"    "$ROOT/debian/nsbc.nsbcd.service"
        render_one fhs "$TPL_DIR/nsbc-web.service.in" "$ROOT/debian/nsbc.nsbc-web.service"
        cp -f "$TPL_DIR/nsbc-tmpfiles.conf" "$ROOT/debian/nsbc.tmpfiles"
        echo "synced debian/nsbc.{nsbcd,nsbc-web}.service and debian/nsbc.tmpfiles"
        ;;
    check)
        tmp="$(mktemp -d)"
        trap 'rm -rf "$tmp"' EXIT
        render_one fhs "$TPL_DIR/nsbcd.service.in"    "$tmp/nsbcd.service"
        render_one fhs "$TPL_DIR/nsbc-web.service.in" "$tmp/nsbc-web.service"
        fail=0
        if ! diff -u "$tmp/nsbcd.service" "$ROOT/debian/nsbc.nsbcd.service"; then
            echo "ERROR: debian/nsbc.nsbcd.service 与模板漂移，请运行 scripts/build/render-systemd.sh --sync-debian" >&2
            fail=1
        fi
        if ! diff -u "$tmp/nsbc-web.service" "$ROOT/debian/nsbc.nsbc-web.service"; then
            echo "ERROR: debian/nsbc.nsbc-web.service 与模板漂移，请运行 scripts/build/render-systemd.sh --sync-debian" >&2
            fail=1
        fi
        if ! diff -u "$TPL_DIR/nsbc-tmpfiles.conf" "$ROOT/debian/nsbc.tmpfiles"; then
            echo "ERROR: debian/nsbc.tmpfiles 与 packaging/common/systemd/nsbc-tmpfiles.conf 漂移" >&2
            fail=1
        fi
        [ "$fail" -eq 0 ] || exit 1
        echo "OK: systemd 单元与模板完全一致"
        ;;
esac
