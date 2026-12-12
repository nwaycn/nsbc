#!/bin/bash
# NSBC 容器入口：先起边车（nsbc-web），再起核心（nsbcd）。顺序不能反：
#   1) 边车绑定 data_push.sock / data_cmd.sock（服务端），并 auto_generate 生成 tls/cert.pem + key.pem
#   2) 核心作为客户端连这两条通道，自己绑定 control.sock（服务端）给边车下发命令
# data.sock 自 2026-11 起拆成两条 AF_UNIX SOCK_DGRAM（两侧同名派生：C 侧 uds_derive_paths / Rust 侧 derive_paths）
set -euo pipefail

ROOT=/opt/nsbc
RUN_DIR=/var/run/nsbc

# 容器以普通账号 nsbc 运行（见 Dockerfile 的 USER nsbc）。
# 数据/运行目录在镜像构建期已由 root 建好并 chown 给 nsbc，这里做兜底。
for d in "$RUN_DIR" "$ROOT/logs" "$ROOT/db" "$ROOT/tls" "$ROOT/data/snapshots" \
         "$ROOT/acme-cache" /var/lib/nsbc/recordings; do
    [ -d "$d" ] || mkdir -p "$d" 2>/dev/null || true
done
chmod 0750 "$RUN_DIR" 2>/dev/null || true

CORE_PID=""
WEB_PID=""

shutdown() {
    local code="${1:-0}"
    echo "[entrypoint] shutting down (exit=${code})..."
    [ -n "$CORE_PID" ] && kill -TERM "$CORE_PID" 2>/dev/null || true
    [ -n "$WEB_PID" ]  && kill -TERM "$WEB_PID"  2>/dev/null || true
    [ -n "$CORE_PID" ] && wait "$CORE_PID" 2>/dev/null || true
    [ -n "$WEB_PID" ]  && wait "$WEB_PID"  2>/dev/null || true
    exit "$code"
}
trap 'shutdown 0' TERM INT

# ---- 1) 边车 ----
cd "$ROOT/web"
"$ROOT/nsbc-web" -c "$ROOT/conf/nsbc.yaml" &
WEB_PID=$!

# 等两条 data 通道都 bind 出来（最多 10 秒）
SOCK_READY=0
for _ in $(seq 1 50); do
    if [ -S "$RUN_DIR/data_push.sock" ] && [ -S "$RUN_DIR/data_cmd.sock" ]; then
        SOCK_READY=1
        break
    fi
    if ! kill -0 "$WEB_PID" 2>/dev/null; then
        echo "[entrypoint] nsbc-web exited before creating UDS sockets" >&2
        shutdown 1
    fi
    sleep 0.2
done
if [ "$SOCK_READY" -ne 1 ]; then
    echo "[entrypoint] timed out waiting for $RUN_DIR/data_{push,cmd}.sock" >&2
    shutdown 1
fi

# ---- 2) 核心 ----
cd "$ROOT"
./nsbcd -c "$ROOT/conf/nsbc.yaml" &
CORE_PID=$!

# 任一子进程异常退出时透传非零退出码，供容器编排正确触发重启/告警
rc=0
wait -n "$CORE_PID" "$WEB_PID" || rc=$?
echo "[entrypoint] one of the services exited with status ${rc}" >&2
shutdown "${rc:-1}"
