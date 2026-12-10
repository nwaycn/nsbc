#!/bin/bash
# ============================================================
# NSBC 容器入口：先起边车（nsbc-web），再起核心（nsbcd）
#
# 启动顺序不能反：
#   1) nsbc-web 绑定 /var/run/nsbc/data_push.sock + data_cmd.sock（服务端），
#      同时 auto_generate 生成 tls/cert.pem + key.pem
#   2) nsbcd 连上 data socket（客户端）推事件，
#      并自己绑定 /var/run/nsbc/control.sock（服务端）给边车下发命令
#
# ⚠️ 2026-11 上游把 data.sock 拆成两条 AF_UNIX SOCK_DGRAM 通道：
#    base = /var/run/nsbc/data.sock → 派生 data_push.sock / data_cmd.sock
#    （两侧同名派生：C 侧 uds_derive_paths / Rust 侧 derive_paths）
# ============================================================
set -u

ROOT=/opt/nsbc
RUN_DIR=/var/run/nsbc

mkdir -p "$RUN_DIR" "$ROOT/logs" "$ROOT/db" "$ROOT/tls" /var/lib/nsbc/recordings

# ---- 1) 边车 ----
cd "$ROOT/web" || exit 1
./nsbc-web -c "$ROOT/conf/nsbc.yaml" &
WEB_PID=$!

# 等 data 通道就绪（最多 10 秒）：push + cmd 两条都要 bind 出来
for _ in $(seq 1 50); do
    [ -S "$RUN_DIR/data_push.sock" ] && [ -S "$RUN_DIR/data_cmd.sock" ] && break
    sleep 0.2
done

# ---- 2) 核心 ----
cd "$ROOT" || exit 1
./nsbcd -c "$ROOT/conf/nsbc.yaml" &
CORE_PID=$!

shutdown() {
    echo "[entrypoint] shutting down..."
    kill -TERM "$CORE_PID" "$WEB_PID" 2>/dev/null
    wait "$CORE_PID" "$WEB_PID" 2>/dev/null
    exit 0
}
trap shutdown TERM INT

wait -n "$CORE_PID" "$WEB_PID"
echo "[entrypoint] one of the services exited"
shutdown
