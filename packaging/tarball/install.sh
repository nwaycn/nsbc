#!/usr/bin/env bash
# ============================================================
# NSBC 通用离线 Tarball / 原生 systemd 安装器（无 Docker）
#
# 用法：
#   sudo ./install.sh [--ip <本机IP>] [--src <产物目录>] [--no-start] [--force-config]
#
# 特性：
#   - 自包含：解压 nsbc-<ver>-linux-<distro>-<arch>.tar.gz 后直接运行 ./install.sh
#   - 跨发行版：使用标准 groupadd -r / useradd -r（兼容 Debian/Ubuntu/Rocky/RHEL/openEuler）
#   - 升级安全：若 /opt/nsbc/conf/nsbc.yaml 已存在，默认保留原配置，新版写为 nsbc.yaml.new
#   - 共享库预检：安装前用 ldd 校验运行时动态库，缺失直接报错提示
# ============================================================
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SRC="$SCRIPT_DIR"
IP=""
START=1
FORCE_CONFIG=0
PREFIX=/opt/nsbc
RUN_DIR=/run/nsbc
STATE_DIR=/var/lib/nsbc
ETC_DIR=/etc/nsbc
UNIT_DIR=/etc/systemd/system

usage() {
    cat <<'EOF'
用法: sudo ./install.sh [--ip <本机IP>] [--src <产物目录>] [--no-start] [--force-config]

  --src          产物目录（默认取脚本所在目录；兼容 tarball 解压目录与源码构建目录）
  --ip           本机 IP，写进 TLS SAN（缺省取默认路由上的源地址）
  --no-start     只安装不启动（默认安装后启动并 enable）
  --force-config 升级时强制覆盖已有 /opt/nsbc/conf/nsbc.yaml（默认保留旧配置）

部署布局:
  /opt/nsbc/nsbcd, nsbc_cli   C 核心与运维 CLI（nsbcd 必须与 mod/ 同级）
  /opt/nsbc/mod/*.so          动态模块（+ mod.load）
  /opt/nsbc/nsbc-web          Rust 边车（与 nsbcd/nsbc_cli 同级）
  /opt/nsbc/web/static/       控制台静态资源（含 ui2）
  /opt/nsbc/conf/nsbc.yaml    配置（升级默认保留）
  /opt/nsbc/{tls,db,logs}/    证书 / SQLite / 日志
  /etc/nsbc/jwt.secret        JWT 签名密钥（root:nsbc 0640，升级保留）
  /run/nsbc/                  三条 UDS socket
EOF
}

while [ $# -gt 0 ]; do
    case "$1" in
        --src)          SRC="$2"; shift 2 ;;
        --ip)           IP="$2"; shift 2 ;;
        --no-start)     START=0; shift ;;
        --force-config) FORCE_CONFIG=1; shift ;;
        -h|--help)      usage; exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ "$(id -u)" -eq 0 ] || { echo "must run as root" >&2; exit 1; }
command -v systemctl >/dev/null || { echo "systemd not available" >&2; exit 1; }

# ---- 0. 解析产物路径（兼容 tarball 标准树 bin/ 与源码构建树）----
find_bin() {
    local name="$1"; shift
    for cand in "$@"; do
        [ -x "$cand" ] && { echo "$cand"; return 0; }
    done
    return 1
}

CORE_BIN="$(find_bin nsbcd "$SRC/bin/nsbcd" "$SRC/nsbcd")" || { echo "missing nsbcd in $SRC" >&2; exit 1; }
CLI_BIN="$(find_bin nsbc_cli "$SRC/bin/nsbc_cli" "$SRC/nsbc_cli")" || { echo "missing nsbc_cli in $SRC" >&2; exit 1; }
SIDECAR_BIN="$(find_bin nsbc-web "$SRC/bin/nsbc-web" "$SRC/web/nsbc-web" "$SRC/web/target/release/nsbc-web")" || {
    echo "missing nsbc-web in $SRC" >&2; exit 1;
}

for req in "$SRC/mod/mod.load" "$SRC/conf/nsbc.yaml" "$SRC/web/static"; do
    [ -e "$req" ] || { echo "missing artifact: $req" >&2; exit 1; }
done

# ---- 0.1 共享库依赖预检（防止缺库启动崩溃循环）----
if command -v ldd >/dev/null 2>&1; then
    missing_libs="$(
        { ldd "$CORE_BIN" 2>/dev/null || true; ldd "$SIDECAR_BIN" 2>/dev/null || true; } \
        | grep "not found" | sort -u || true
    )"
    if [ -n "$missing_libs" ]; then
        echo "ERROR: 宿主机缺少以下运行时共享库，无法启动 NSBC：" >&2
        echo "$missing_libs" >&2
        echo "  Debian/Ubuntu: sudo apt install -y libssl3 libsrtp2-1 libpcre2-8-0 libreadline8 libatomic1" >&2
        echo "  Rocky/RHEL 9 : sudo dnf install -y epel-release && sudo dnf install -y openssl-libs libsrtp pcre2 readline libatomic" >&2
        exit 1
    fi
fi

# 本机 IP
if [ -z "$IP" ]; then
    IP="$(ip -4 route get 1.1.1.1 2>/dev/null | awk '{print $7; exit}' || true)"
    [ -n "$IP" ] || IP="$(hostname -I 2>/dev/null | awk '{print $1}' || true)"
fi
[ -n "$IP" ] || IP="127.0.0.1"
echo "==> host IP = $IP"

# ---- 1. 系统账号与目录（全发行版通用 groupadd -r / useradd -r）----
echo "==> ensuring system account nsbc"
if ! getent group nsbc >/dev/null 2>&1; then
    groupadd -r nsbc
fi
if ! getent passwd nsbc >/dev/null 2>&1; then
    useradd -r -g nsbc -d "$STATE_DIR" -M -s /sbin/nologin -c "NSBC service account" nsbc
fi

echo "==> ensuring directories"
install -d -o root -g root -m 0755 \
    "$PREFIX" "$PREFIX/conf" "$PREFIX/web" "$PREFIX/mod" "$PREFIX/web/static"
install -d -o nsbc -g nsbc -m 0750 \
    "$PREFIX/tls" "$PREFIX/logs" "$PREFIX/db" "$PREFIX/data" "$PREFIX/data/snapshots" \
    "$PREFIX/geo" "$STATE_DIR" "$STATE_DIR/recordings" "$STATE_DIR/acme-cache" \
    /var/log/nsbc /var/cache/nsbc-geoip
install -d -o nsbc -g nsbc -m 0750 "$RUN_DIR"
install -d -o root -g nsbc -m 0750 "$ETC_DIR"

# ---- 2. 二进制、动态模块与控制台静态资源 ----
echo "==> installing core, sidecar, modules, and webui"
install -o root -g nsbc -m 0750 "$CORE_BIN"    "$PREFIX/nsbcd"
install -o root -g nsbc -m 0750 "$CLI_BIN"     "$PREFIX/nsbc_cli"
install -o root -g nsbc -m 0750 "$SIDECAR_BIN" "$PREFIX/nsbc-web"

install -d -o root -g nsbc -m 0750 "$PREFIX/mod"
rm -f "$PREFIX/mod"/*.so
install -o root -g nsbc -m 0750 "$SRC"/mod/*.so "$PREFIX/mod/"
install -o root -g nsbc -m 0640 "$SRC/mod/mod.load" "$PREFIX/mod/mod.load"

rm -rf "$PREFIX/web/static"
cp -a "$SRC/web/static" "$PREFIX/web/static"
chown -R root:nsbc "$PREFIX/web/static"
find "$PREFIX/web/static" -type d -exec chmod 0750 {} +
find "$PREFIX/web/static" -type f -exec chmod 0640 {} +

if [ -f "$SRC/share/geoip-update.sh" ]; then
    install -o root -g nsbc -m 0750 "$SRC/share/geoip-update.sh" "$PREFIX/geoip-update.sh"
fi
if [ -f "$SRC/manifest.json" ]; then
    install -o root -g nsbc -m 0640 "$SRC/manifest.json" "$PREFIX/manifest.json"
fi

# ---- 3. 配置（升级默认保护已有配置，不覆盖生产参数）----
PATCH_PY=""
for cand in "$SRC/share/patch_config.py" "$SRC/packaging/common/scripts/patch_config.py"; do
    [ -f "$cand" ] && { PATCH_PY="$cand"; break; }
done

render_config() {
    local dst="$1"
    if [ -n "$PATCH_PY" ] && command -v python3 >/dev/null 2>&1; then
        python3 "$PATCH_PY" \
            "$SRC/conf/nsbc.yaml" "$dst" \
            --ip "$IP" \
            --web-bind "0.0.0.0:443" \
            --db-dsn "sqlite://$PREFIX/db/web.db" \
            --recording-dir "$STATE_DIR/recordings" \
            --set "web.tls.acme_cache_dir=$STATE_DIR/acme-cache"
    else
        # 无 python3 时的纯 sed 兜底（先校验 IP 与目录仅含安全字符，防 sed 分隔符注入）
        case "$IP" in
            ''|*[!0-9a-fA-F.:_-]*) echo "invalid --ip: $IP" >&2; exit 2 ;;
        esac
        case "$STATE_DIR" in
            ''|*[!0-9a-zA-Z./_-]*) echo "invalid STATE_DIR: $STATE_DIR" >&2; exit 2 ;;
        esac
        cp -f "$SRC/conf/nsbc.yaml" "$dst"
        sed -i "s|^\([[:space:]]*san:[[:space:]]*\)\"[^\"]*\"|\1\"$IP\"|" "$dst"
        sed -i "s|^\([[:space:]]*jwt_secret:[[:space:]]*\)\"[^\"]*\"|\1\"\"|" "$dst"
        sed -i "s|^\([[:space:]]*force_register_ok:[[:space:]]*\)[0-9]*|\10|" "$dst"
        sed -i "s|^\([[:space:]]*acme_cache_dir:[[:space:]]*\)\"[^\"]*\"|\1\"$STATE_DIR/acme-cache\"|" "$dst"
    fi
    chown root:nsbc "$dst"
    chmod 0640 "$dst"
}

if [ -f "$PREFIX/conf/nsbc.yaml" ] && [ "$FORCE_CONFIG" -eq 0 ]; then
    echo "==> preserving existing $PREFIX/conf/nsbc.yaml (writing new template to nsbc.yaml.new)"
    render_config "$PREFIX/conf/nsbc.yaml.new"
else
    echo "==> installing config -> $PREFIX/conf/nsbc.yaml"
    render_config "$PREFIX/conf/nsbc.yaml"
fi

# ---- 4. JWT 签名密钥（仅不存在时生成，umask 077 防权限竞态）----
echo "==> ensuring JWT secret"
if [ ! -s "$ETC_DIR/jwt.secret" ]; then
    (
        umask 077
        install -o root -g nsbc -m 0640 /dev/null "$ETC_DIR/jwt.secret"
        if command -v openssl >/dev/null 2>&1; then
            openssl rand -hex 32 | tr -d '\n' > "$ETC_DIR/jwt.secret"
        else
            head -c 32 /dev/urandom | od -An -tx1 | tr -d ' \n' > "$ETC_DIR/jwt.secret"
        fi
    )
    echo "    generated a new secret at $ETC_DIR/jwt.secret"
else
    echo "    keeping existing secret at $ETC_DIR/jwt.secret"
fi
chown root:nsbc "$ETC_DIR/jwt.secret"
chmod 0640 "$ETC_DIR/jwt.secret"

# ---- 5. systemd 单元与 tmpfiles ----
echo "==> installing systemd units"
UNIT_SRC="$SRC/systemd"
[ -f "$UNIT_SRC/nsbcd.service" ] || { echo "missing systemd units in $UNIT_SRC" >&2; exit 1; }

install -o root -g root -m 0644 "$UNIT_SRC/nsbc-tmpfiles.conf" /etc/tmpfiles.d/nsbc.conf
install -o root -g root -m 0644 "$UNIT_SRC/nsbc-web.service"   "$UNIT_DIR/nsbc-web.service"
install -o root -g root -m 0644 "$UNIT_SRC/nsbcd.service"      "$UNIT_DIR/nsbcd.service"

systemd-tmpfiles --create /etc/tmpfiles.d/nsbc.conf
systemctl daemon-reload

if [ "$START" -eq 1 ]; then
    echo "==> starting services"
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
echo "==> default account: admin / Admin123"
echo "==> logs:    journalctl -u nsbc-web -u nsbcd -f"
