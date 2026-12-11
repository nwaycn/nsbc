#!/usr/bin/env bash
# NSBC 原生 systemd 部署（无 Docker）。完整说明见 -h。
set -euo pipefail

SRC=/build
IP=""
START=1
PREFIX=/opt/nsbc
RUN_DIR=/run/nsbc
STATE_DIR=/var/lib/nsbc
ETC_DIR=/etc/nsbc
UNIT_DIR=/etc/systemd/system

usage() {
    cat <<'EOF'
用法: ./install.sh [--ip <本机IP>] [--src /build] [--no-start]

  --src      构建产物目录（含 nsbcd / nsbc_cli / mod/ / web/nsbc-web / conf/nsbc.yaml）
  --ip       本机 IP，写进 TLS SAN（缺省取默认路由上的源地址）
  --no-start 只安装不启动（默认安装后启动并 enable）

部署布局:
  /opt/nsbc/nsbcd, nsbc_cli   C 核心与运维 CLI（nsbcd 必须与 mod/ 同级）
  /opt/nsbc/mod/*.so          动态模块（+ mod.load）
  /opt/nsbc/nsbc-web           Rust 边车（与 nsbcd/nsbc_cli 同级）
  /opt/nsbc/web/static/        SPA 静态资源（边车按 CWD 读 static/）
  /opt/nsbc/conf/nsbc.yaml    配置（两侧共用）
  /opt/nsbc/{tls,db,logs}/    证书 / SQLite / 日志
  /etc/nsbc/jwt.secret        JWT 签名密钥（root:root 0640）
  /run/nsbc/                  三条 UDS socket
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --src)      SRC="$2"; shift 2 ;;
        --ip)       IP="$2"; shift 2 ;;
        --no-start) START=0; shift ;;
        -h|--help)  usage; exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ "$(id -u)" -eq 0 ] || { echo "must run as root" >&2; exit 1; }

# 本机 IP：没给就取默认路由上的源地址
if [ -z "$IP" ]; then
    IP="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{print $7; exit}' || true)"
    [ -n "$IP" ] || IP="$(hostname -I 2>/dev/null | awk '{print $1}')"
fi
[ -n "$IP" ] || { echo "cannot determine host IP, pass --ip" >&2; exit 1; }
echo "==> host IP = $IP"

# ---- 0. 前置检查 ----
# 边车二进制可能在 cargo 输出目录，也可能被手工放到 web/ 下
WEB_BIN=""
for cand in "$SRC/web/nsbc-web" "$SRC/web/target/release/nsbc-web"; do
    [ -x "$cand" ] && { WEB_BIN="$cand"; break; }
done
[ -n "$WEB_BIN" ] || {
    echo "missing sidecar binary: looked in $SRC/web/nsbc-web and $SRC/web/target/release/nsbc-web" >&2
    exit 1
}
for f in "$SRC/nsbcd" "$SRC/mod/mod.load" "$SRC/conf/nsbc.yaml" "$SRC/web/static"; do
    [ -e "$f" ] || { echo "missing build artifact: $f" >&2; exit 1; }
done
command -v systemctl >/dev/null || { echo "systemd not available" >&2; exit 1; }
echo "==> sidecar binary = $WEB_BIN"

# ---- 1. 用户与目录 ----
echo "==> creating system account"
# 核心与边车以同一个非特权系统账号 nsbc 运行：
# 核心对 UDS 对端的校验要求"同 uid 或 root"（src/oam/uds_client.c
# uds_peer_uid_trusted），同账号的核心↔边车才能互相驱动，且都不需要 root。
if ! getent group nsbc >/dev/null; then
    addgroup --system nsbc
fi
if ! getent passwd nsbc >/dev/null; then
    adduser --system --ingroup nsbc --home "$STATE_DIR" --no-create-home \
            --shell /usr/sbin/nologin --gecos "NSBC service account" nsbc
fi

echo "==> creating directories"
# 服务进程要写的目录必须对 nsbc 可写，划错的后果（踩过）：
#   tls/ 不可写 -> 边车 auto_generate 失败 -> 拒降级明文 HTTP -> 退出 1 -> 崩溃循环
#   logs/ 不可写 -> 核心写不了 nsbcd.log、边车写不了 nsbc-web.log
install -d -o root -g root -m 0755 \
    "$PREFIX" "$PREFIX/conf" "$PREFIX/web" "$PREFIX/mod" "$PREFIX/web/static"
install -d -o nsbc -g nsbc -m 0750 \
    "$PREFIX/tls" "$PREFIX/logs" "$PREFIX/db" "$PREFIX/data" "$PREFIX/data/snapshots"
install -d -o nsbc -g nsbc -m 0750 \
    "$STATE_DIR" "$STATE_DIR/recordings" "$RUN_DIR" /var/cache/nsbc-geoip
install -d -o root -g nsbc -m 0750 "$ETC_DIR"

# systemd 单元的 ReadWritePaths 里列了 /var/log/nsbc —— 该目录不存在时
# systemd 在 NAMESPACE 阶段就失败（status=226/NAMESPACE），两个服务都起不来。
# 必须先建出来，否则首次安装必然崩溃循环。
install -d -o nsbc -g nsbc -m 0750 /var/log/nsbc

# 归一化属主：二进制与配置 root 可读，运行时目录归 nsbc
chown -R root:root "$PREFIX/conf" "$PREFIX/web/static" "$PREFIX/mod" 2>/dev/null || true
chown -R nsbc:nsbc "$PREFIX/tls" "$PREFIX/logs" "$PREFIX/db" "$PREFIX/data" 2>/dev/null || true
chown -R nsbc:nsbc "$STATE_DIR" /var/cache/nsbc-geoip 2>/dev/null || true


# ---- 2. 二进制与模块 ----
echo "==> installing binaries"
# 二进制 root 属主、nsbc 组可执行（服务以 nsbc 运行 ⇒ 需要执行权限）
install -o root -g nsbc -m 0750 "$SRC/nsbcd"  "$PREFIX/nsbcd"
install -o root -g nsbc -m 0750 "$SRC/nsbc_cli" "$PREFIX/nsbc_cli"

echo "==> installing dynamic modules"
install -d -o root -g nsbc -m 0750 "$PREFIX/mod"
rm -f "$PREFIX/mod"/*.so
install -o root -g nsbc -m 0750 "$SRC"/mod/*.so "$PREFIX/mod/"
install -o root -g nsbc -m 0640 "$SRC/mod/mod.load" "$PREFIX/mod/mod.load"

echo "==> installing sidecar + static assets"
install -o root -g nsbc -m 0750 "$WEB_BIN" "$PREFIX/nsbc-web"
rm -rf "$PREFIX/web/static"
cp -a "$SRC/web/static" "$PREFIX/web/static"
chown -R root:nsbc "$PREFIX/web/static"
find "$PREFIX/web/static" -type d -exec chmod 0750 {} +
find "$PREFIX/web/static" -type f -exec chmod 0640 {} +

# ---- 3. 配置 ----
echo "==> installing config"
python3 "$(dirname "$0")/patch_config.py" \
    "$SRC/conf/nsbc.yaml" "$PREFIX/conf/nsbc.yaml" \
    --ip "$IP" \
    --web-bind "0.0.0.0:443" \
    --db-dsn "sqlite://$PREFIX/db/web.db" \
    --recording-dir "$STATE_DIR/recordings"
# 服务账号要能读配置（0640 root:nsbc）
chown root:nsbc "$PREFIX/conf/nsbc.yaml"
chmod 0640 "$PREFIX/conf/nsbc.yaml"

# ---- 4. JWT 密钥 ----
echo "==> ensuring JWT secret"
if [ ! -s "$ETC_DIR/jwt.secret" ]; then
    # Rust 侧按 ASCII 字符串取密钥（cfg.jwt_secret.as_bytes()），不是 hex 解码
    openssl rand -hex 32 | tr -d '\n' > "$ETC_DIR/jwt.secret"
    echo "    generated a new secret"
else
    echo "    keeping the existing secret"
fi
# 边车以 nsbc 运行 ⇒ 密钥必须对 nsbc 可读（root:nsbc 0640）
chown root:nsbc "$ETC_DIR/jwt.secret"
chmod 0640 "$ETC_DIR/jwt.secret"

# ---- 5. tmpfiles + systemd 单元 ----
echo "==> installing systemd units"
install -o root -g root -m 0644 "$(dirname "$0")/nsbc-tmpfiles.conf" \
    /etc/tmpfiles.d/nsbc.conf
install -o root -g root -m 0644 "$(dirname "$0")/nsbc-web.service" \
    "$UNIT_DIR/nsbc-web.service"
install -o root -g root -m 0644 "$(dirname "$0")/nsbcd.service" \
    "$UNIT_DIR/nsbcd.service"

systemd-tmpfiles --create /etc/tmpfiles.d/nsbc.conf
systemctl daemon-reload

if [ "$START" -eq 1 ]; then
    echo "==> starting services"
    # 先停干净：崩溃循环中的单元会打断 restart 作业
    systemctl stop nsbcd.service nsbc-web.service 2>/dev/null || true
    systemctl enable nsbc-web.service nsbcd.service
    systemctl restart nsbc-web.service
    systemctl restart nsbcd.service
    sleep 2
    systemctl --no-pager --lines=0 status nsbc-web.service nsbcd.service || true
else
    systemctl enable nsbc-web.service nsbcd.service
    echo "==> installed (not started)"
fi

echo
echo "==> console: https://$IP/"
echo "==> default account: admin / Admin123   (改密码: Web UI 或 NSBC_DEFAULT_ADMIN_PW)"
echo "==> logs:    journalctl -u nsbc-web -u nsbcd -f"
