#!/bin/bash
# NSBC 容器入口：先起边车（nsbc-web），再起核心（nsbcd）。顺序不能反：
#   1) 边车绑定 data_push.sock / data_cmd.sock（服务端），并 auto_generate 生成 tls/cert.pem + key.pem
#   2) 核心作为客户端连这两条通道，自己绑定 control.sock（服务端）给边车下发命令
# data.sock 自 2026-11 起拆成两条 AF_UNIX SOCK_DGRAM（两侧同名派生：C 侧 uds_derive_paths / Rust 侧 derive_paths）
set -u

ROOT=/opt/nsbc
RUN_DIR=/var/run/nsbc

# 容器以普通账号 nsbc 运行（见 Dockerfile 的 USER nsbc）。
# 这些目录在镜像构建期已由 root 建好并 chown 给 nsbc，
# 这里只做兜底 —— 非 root 无法在 /var/run 等 root 属主目录下新建，
# 所以建目录失败不该导致启动失败，能用就行。
for d in "$RUN_DIR" "$ROOT/logs" "$ROOT/db" "$ROOT/tls" "$ROOT/data/snapshots" \
         /var/lib/nsbc/recordings; do
    [ -d "$d" ] || mkdir -p "$d" 2>/dev/null || true
done

# ---- 1) 边车 ----
cd "$ROOT/web" || exit 1
"$ROOT/nsbc-web" -c "$ROOT/conf/nsbc.yaml" &
WEB_PID=$!

# 等两条 data 通道都 bind 出来（最多 10 秒）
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
