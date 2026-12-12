#!/usr/bin/env bash
# ============================================================
# NSBC 卸载前脚本（RPM：$1=0 为卸载，$1>=1 为升级）
# ============================================================
set -euo pipefail

if [ "${1:-0}" -eq 0 ] && command -v systemctl >/dev/null 2>&1; then
    systemctl stop nsbcd.service nsbc-web.service >/dev/null 2>&1 || true
    systemctl disable nsbcd.service nsbc-web.service >/dev/null 2>&1 || true
fi

exit 0
