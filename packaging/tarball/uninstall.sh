#!/usr/bin/env bash
# ============================================================
# NSBC 离线 Tarball 卸载脚本（默认保留配置、数据库与证书）
#
# 用法：
#   sudo ./uninstall.sh          # 停止服务并移除程序与 systemd 单元（保留数据）
#   sudo ./uninstall.sh --purge  # 彻底清理配置、数据库、日志、密钥与 nsbc 账号
# ============================================================
set -euo pipefail

PURGE=0
while [ $# -gt 0 ]; do
    case "$1" in
        --purge) PURGE=1; shift ;;
        -h|--help)
            sed -n '2,8p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ "$(id -u)" -eq 0 ] || { echo "must run as root" >&2; exit 1; }

if command -v systemctl >/dev/null 2>&1; then
    systemctl stop nsbcd.service nsbc-web.service 2>/dev/null || true
    systemctl disable nsbcd.service nsbc-web.service 2>/dev/null || true
fi

rm -f /etc/systemd/system/nsbcd.service \
      /etc/systemd/system/nsbc-web.service \
      /etc/tmpfiles.d/nsbc.conf
if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload 2>/dev/null || true
fi

rm -rf /opt/nsbc/nsbcd /opt/nsbc/nsbc_cli /opt/nsbc/nsbc-web \
       /opt/nsbc/mod /opt/nsbc/web /opt/nsbc/geoip-update.sh /opt/nsbc/manifest.json

if [ "$PURGE" -eq 1 ]; then
    echo "==> purging config, data, logs, secrets, and nsbc account"
    rm -rf /opt/nsbc /etc/nsbc /var/lib/nsbc /var/log/nsbc /var/cache/nsbc-geoip /run/nsbc
    if getent passwd nsbc >/dev/null 2>&1; then
        userdel nsbc 2>/dev/null || true
    fi
    if getent group nsbc >/dev/null 2>&1; then
        groupdel nsbc 2>/dev/null || true
    fi
else
    echo "==> uninstalled binaries and units (kept /opt/nsbc/{conf,db,tls,logs} and /etc/nsbc/jwt.secret)"
fi
