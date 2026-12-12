#!/usr/bin/env bash
# ============================================================
# NSBC 安装后初始化脚本（全 Linux 通用：RPM / 通用包）
# 使用标准 POSIX/shadow-utils 的 groupadd -r / useradd -r，
# 兼容 RHEL/Rocky/AlmaLinux/openEuler/Debian/Ubuntu。
# ============================================================
set -euo pipefail

NSBC_USER=nsbc
NSBC_GROUP=nsbc
ETC=/etc/nsbc
VAR=/var/lib/nsbc
LOG=/var/log/nsbc
RUN=/run/nsbc

# 1) 创建非特权系统账号（幂等）
if ! getent group "$NSBC_GROUP" >/dev/null 2>&1; then
    groupadd -r "$NSBC_GROUP"
fi
if ! getent passwd "$NSBC_USER" >/dev/null 2>&1; then
    useradd -r -g "$NSBC_GROUP" \
            -d "$VAR" -M \
            -s /sbin/nologin \
            -c "NSBC service account" \
            "$NSBC_USER"
fi

# 2) 运行态目录与属主
install -d -o "$NSBC_USER" -g "$NSBC_GROUP" -m 0750 \
    "$VAR" "$VAR/tls" "$VAR/db" "$VAR/recordings" \
    "$VAR/data" "$VAR/data/snapshots" "$VAR/geo" "$VAR/acme-cache" \
    /usr/lib/nsbc/geo "$LOG" /var/cache/nsbc-geoip
install -d -o "$NSBC_USER" -g "$NSBC_GROUP" -m 0750 "$RUN"

# 3) 配置属主与首次 TLS SAN 自动填充
if [ -f "$ETC/nsbc.yaml" ]; then
    chown root:"$NSBC_GROUP" "$ETC/nsbc.yaml"
    chmod 0640 "$ETC/nsbc.yaml"
    if grep -Eq '^[[:space:]]*san:[[:space:]]*""' "$ETC/nsbc.yaml"; then
        HOST_IP="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{print $7; exit}' || true)"
        [ -n "$HOST_IP" ] || HOST_IP="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
        case "$HOST_IP" in
            ''|*[!0-9a-fA-F.:]*) HOST_IP=127.0.0.1 ;;
        esac
        sed -i "s|^\([[:space:]]*san:[[:space:]]*\)\"[^\"]*\"|\1\"$HOST_IP\"|" "$ETC/nsbc.yaml"
    fi
fi

# 4) JWT 签名密钥（umask 077 先以 0640 创建，避免生成瞬间全局可读竞态）
if [ ! -s "$ETC/jwt.secret" ]; then
    (
        umask 077
        install -o root -g "$NSBC_GROUP" -m 0640 /dev/null "$ETC/jwt.secret"
        if command -v openssl >/dev/null 2>&1; then
            openssl rand -hex 32 | tr -d '\n' > "$ETC/jwt.secret"
        else
            head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$ETC/jwt.secret"
        fi
    )
    echo "nsbc: generated a new JWT secret at $ETC/jwt.secret"
fi
chown root:"$NSBC_GROUP" "$ETC/jwt.secret"
chmod 0640 "$ETC/jwt.secret"

# 5) 二进制属主收紧（root:nsbc 0750）
chown root:"$NSBC_GROUP" /usr/lib/nsbc/nsbcd /usr/lib/nsbc/nsbc_cli /usr/lib/nsbc/nsbc-web
chmod 0750 /usr/lib/nsbc/nsbcd /usr/lib/nsbc/nsbc_cli /usr/lib/nsbc/nsbc-web

# 6) GeoIP 更新脚本落位
if [ -f /usr/share/nsbc/geoip-update.sh ]; then
    install -m 0755 /usr/share/nsbc/geoip-update.sh /usr/lib/nsbc/geoip-update.sh
fi

# 7) systemd 重载（RPM 首次安装 $1=1 时启用；升级 $1>=2 不自动重启服务）
if command -v systemd-tmpfiles >/dev/null 2>&1 && [ -f /usr/lib/tmpfiles.d/nsbc.conf ]; then
    systemd-tmpfiles --create /usr/lib/tmpfiles.d/nsbc.conf >/dev/null 2>&1 || true
fi
if command -v systemctl >/dev/null 2>&1; then
    systemctl daemon-reload >/dev/null 2>&1 || true
    if [ "${1:-1}" -eq 1 ]; then
        systemctl enable nsbc-web.service nsbcd.service >/dev/null 2>&1 || true
    fi
fi

exit 0
