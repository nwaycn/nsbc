#!/bin/bash
# ============================================================
# NSBC Docker 开发模式一键启动（macOS / Linux 通用）
#
#   ./scripts/docker.sh up      构建镜像并启动（首次会编译，耗时几分钟）
#   ./scripts/docker.sh down    停止
#   ./scripts/docker.sh logs    看日志
#   ./scripts/docker.sh status  看状态
#
# 为什么走 Docker：C 核心 nsbcd 是 Linux 专用（epoll/eventfd/accept4），
# 且核心与边车之间靠 Unix Domain Socket 通信，必须同处一个 OS 命名空间。
# 所以容器不是单纯的打包形式，而是我们开发时的运行环境 —— 整套进容器，
# 两个进程自然同处一个命名空间。
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPOSE="$ROOT/deploy/docker/compose.yml"
COMPOSE_DEV="$ROOT/deploy/docker/compose.dev.yml"
ACTION="${1:-up}"

# 开发态 JWT 密钥：放宿主机 ~/.nsbc（不在仓库内、不进 git、无需 sudo）。
# compose.yml 的部署形态挂 /etc/nsbc/jwt.secret（与 systemd 一致），开发时由 compose.dev.yml 覆盖成这个路径。
export NSBC_DEV_SECRET_FILE="${NSBC_DEV_SECRET_FILE:-$HOME/.nsbc/jwt.secret}"

ensure_secret() {
  local dir
  dir="$(dirname "$NSBC_DEV_SECRET_FILE")"
  mkdir -p "$dir"
  chmod 700 "$dir"
  if [ ! -s "$NSBC_DEV_SECRET_FILE" ]; then
    echo "==> 生成开发用 JWT 密钥 $NSBC_DEV_SECRET_FILE"
    openssl rand -hex 32 | tr -d '\n' > "$NSBC_DEV_SECRET_FILE"
    chmod 600 "$NSBC_DEV_SECRET_FILE"
  fi
}

compose() { docker compose -f "$COMPOSE" -f "$COMPOSE_DEV" "$@"; }

case "$ACTION" in
  up)
    ensure_secret
    echo "==> 构建镜像 nsbc:local（首次构建需编译 C 核心 + Rust 边车）"
    compose build
    echo "==> 启动"
    compose up -d
    echo
    echo "==> 等待服务就绪……"
    for _ in $(seq 1 60); do
      if curl -sk --max-time 2 -o /dev/null https://127.0.0.1:8443/; then break; fi
      sleep 1
    done
    echo
    echo "  Web 控制台 : https://127.0.0.1:8443   (admin / Admin123)"
    echo "  本机 LAN   : https://$(ipconfig getifaddr en0 2>/dev/null || hostname):8443"
    echo "  SIP 内部   : udp/tcp 5060   TLS 5061"
    echo "  SIP 外部   : udp/tcp 5080   TLS 5081"
    echo "  指标       : docker exec nsbc-local curl -s 127.0.0.1:9100/metrics"
    echo
    compose ps
    ;;
  down)
    compose down
    ;;
  logs)
    compose logs -f
    ;;
  status)
    compose ps
    ;;
  *)
    echo "usage: $0 {up|down|logs|status}" >&2
    exit 1
    ;;
esac
