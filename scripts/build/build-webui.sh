#!/usr/bin/env bash
# ============================================================
# NSBC 新版网页界面 WebUI（web/ui2 -> web/static/ui2）一键智能构建脚本
# 面向 C/Rust 后端开发者：自动探测环境，没装 Node/pnpm 也能自动用 Docker 编。
#
# 优先级：
#   1. 本机 pnpm（最快，几秒完成）
#   2. 本机 node + corepack / npx pnpm@10.33.0
#   3. 本机 docker（自动起 node:20-bookworm-slim 容器 + 持久化 pnpm 缓存卷）
#   4. 都没有：--optional 模式下仅警告不中断后端构建；普通模式下给出安装指引并退出 1
#
# lockfile：构建前先按 pnpm-lock.yaml 严格安装；若 package.json 与 lockfile 的
#   specifiers 不一致（新增依赖但 lockfile 未更新），自动重建 pnpm-lock.yaml 再装。
#   不再依赖文件 mtime 判断（git checkout / 解压缩后两者时间可能相同，会漏判）。
#
# 用法：
#   ./scripts/build/build-webui.sh              # 构建 web/static/ui2
#   ./scripts/build/build-webui.sh --optional   # 联动模式（缺环境只警告不报错）
#   ./scripts/build/build-webui.sh --docker     # 强制用 Docker 构建（免装 Node）
#   ./scripts/build/build-webui.sh --dev        # 启动热更新开发服（保存即刷新）
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
UI2_DIR="$ROOT/web/ui2"
PNPM_VERSION="10.33.0"
NODE_IMAGE="${NODE_IMAGE:-node:20-bookworm-slim}"

MODE="build"
OPTIONAL=0
FORCE_DOCKER=0

while [ $# -gt 0 ]; do
    case "$1" in
        --optional) OPTIONAL=1; shift ;;
        --docker)   FORCE_DOCKER=1; shift ;;
        --dev)      MODE="dev"; shift ;;
        -h|--help)
            sed -n '2,20p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

[ -f "$UI2_DIR/package.json" ] || { echo "missing $UI2_DIR/package.json" >&2; exit 1; }

# 校验 Node 主版本号（Vite 6 要求 Node >= 18，推荐 20+）
node_ok() {
    command -v node >/dev/null 2>&1 || return 1
    local major
    major="$(node -p 'process.versions.node.split(".")[0]' 2>/dev/null || echo 0)"
    [ "$major" -ge 18 ]
}

run_local_pnpm() {
    local cmd=("$@")
    (
        cd "$UI2_DIR"
        export CI=true

        # 0) 已有 node_modules 就先直接构建：服务器通常无外网，只要依赖装过就不该再碰 registry。
        #    （package.json 新增依赖但 lockfile 没更新时，frozen install 会直接失败，
        #      离线环境无法重建 lockfile —— 先给“纯离线可编译”留一条路）
        if [ -d node_modules ] && [ "$MODE" != "dev" ]; then
            if "${cmd[@]}" run build; then
                exit 0
            fi
            echo "==> [webui] 直接构建失败（依赖缺失或过期），转为安装依赖后重试"
        fi

        # 1) 先按 lockfile 严格安装。package.json 与 lockfile 的 specifiers 不一致时
        #    （新增/删除依赖但 lockfile 未同步），pnpm 会以 ERR_PNPM_OUTDATED_LOCKFILE 中断；
        #    此时重建 lockfile 再装（需要能访问 registry）。
        if [ ! -f pnpm-lock.yaml ] || ! "${cmd[@]}" install --frozen-lockfile; then
            echo "==> [webui] lockfile 与 package.json 不一致，重建 pnpm-lock.yaml 并安装依赖"
            # prefer-offline + 短超时：有缓存时秒装；无外网时快速失败而不是一直卡在 resolved 1
            if ! "${cmd[@]}" install --no-frozen-lockfile --prefer-offline \
                    --fetch-timeout=20000 --fetch-retries=1; then
                echo ""
                echo "!! [webui] 依赖安装失败：当前机器访问不到 npm registry，且本地没有可用缓存。" >&2
                echo "!! 三种解决方式（任选其一）：" >&2
                echo "!!   1) 让本机可访问 registry（或配置镜像）：pnpm config set registry https://registry.npmmirror.com" >&2
                echo "!!   2) 在能上网的机器执行 cd web/ui2 && pnpm install --no-frozen-lockfile，把生成的" >&2
                echo "!!      pnpm-lock.yaml（以及 node_modules 或 pnpm store）同步到本机后再构建" >&2
                echo "!!   3) 在能上网的机器直接构建，把 web/static/ui2 整个目录同步到本机；本机只跑 make build（不带 WITH_WEBUI=1）" >&2
                exit 1
            fi
        fi

        if [ "$MODE" = "dev" ]; then
            echo "==> 启动 UI2 热更新开发服（API 代理目标：${NSBC_API_TARGET:-https://127.0.0.1:443}）"
            echo "    改完 web/ui2/src/ 下任意文件保存即自动刷新，无需手动重编"
            exec "${cmd[@]}" run dev
        else
            "${cmd[@]}" run build
        fi
    )
}

run_docker_build() {
    if [ "$MODE" = "dev" ]; then
        echo "==> 使用 Docker ($NODE_IMAGE) 启动 UI2 热更新开发服（端口 5173）"
        exec docker run --rm -it \
            -p 5173:5173 \
            -v "$ROOT/web:/build/web" \
            -v "nsbc-cache-pnpm:/cache/pnpm-store" \
            -v "nsbc-cache-corepack:/root/.cache/node/corepack" \
            -e "PNPM_STORE_DIR=/cache/pnpm-store" \
            -e "COREPACK_ENABLE_DOWNLOAD_PROMPT=0" \
            -e "NSBC_API_TARGET=${NSBC_API_TARGET:-https://host.docker.internal:8443}" \
            -w /build/web/ui2 \
            "$NODE_IMAGE" \
            bash -ceu '
                corepack enable
                pnpm config set store-dir "$PNPM_STORE_DIR"
                # package.json 与 lockfile 不一致时重建（mtime 判断不可靠）
                if [ ! -f /build/web/ui2/pnpm-lock.yaml ] \
                   || ! (cd /build/web/ui2 && pnpm install --lockfile-only --frozen-lockfile >/dev/null 2>&1); then
                    owner="$(stat -c "%u:%g" /build/web/ui2)"
                    (cd /build/web/ui2 && pnpm install --lockfile-only --no-frozen-lockfile)
                    chown "$owner" /build/web/ui2/pnpm-lock.yaml 2>/dev/null || true
                fi
                pnpm install --frozen-lockfile
                exec pnpm run dev -- --host 0.0.0.0
            '
    fi

    echo "==> 本机未装 Node/pnpm（或显式指定 --docker），使用容器 ($NODE_IMAGE) 构建 web/static/ui2"
    # 传入宿主 UID/GID，避免 Linux 宿主机上容器产出的文件变成 root 属主
    local host_uid host_gid
    host_uid="$(id -u)"
    host_gid="$(id -g)"

    docker run --rm \
        -v "$ROOT/web:/build/web" \
        -v "nsbc-cache-pnpm:/cache/pnpm-store" \
        -v "nsbc-cache-corepack:/root/.cache/node/corepack" \
        -e "PNPM_STORE_DIR=/cache/pnpm-store" \
        -e "COREPACK_ENABLE_DOWNLOAD_PROMPT=0" \
        -e "CI=true" \
        -e "HOST_UID=$host_uid" \
        -e "HOST_GID=$host_gid" \
        -w /build/web/ui2 \
        "$NODE_IMAGE" \
        bash -ceu '
            corepack enable
            pnpm config set store-dir "$PNPM_STORE_DIR"
            # package.json 与 lockfile 不一致时重建 lockfile（mtime 判断不可靠：
            # git checkout / 解压缩后两者时间可能相同）
            if [ ! -f /build/web/ui2/pnpm-lock.yaml ] \
               || ! (cd /build/web/ui2 && pnpm install --lockfile-only --frozen-lockfile >/dev/null 2>&1); then
                echo "==> [webui] lockfile 与 package.json 不一致，重新生成 pnpm-lock.yaml"
                (cd /build/web/ui2 && pnpm install --lockfile-only --no-frozen-lockfile)
                chown "$HOST_UID:$HOST_GID" /build/web/ui2/pnpm-lock.yaml 2>/dev/null || true
            fi
            # 容器内使用独立 node_modules 缓存目录，避免覆盖宿主机跨架构原生二进制（如 macOS vs Linux esbuild）
            mkdir -p /tmp/ui2-build/web
            cp -a /build/web/ui2 /tmp/ui2-build/web/ui2
            rm -rf /tmp/ui2-build/web/ui2/node_modules
            cd /tmp/ui2-build/web/ui2
            pnpm install --frozen-lockfile
            pnpm run build
            rm -rf /build/web/static/ui2
            cp -a /tmp/ui2-build/web/static/ui2 /build/web/static/ui2
            chown -R "$HOST_UID:$HOST_GID" /build/web/static/ui2 2>/dev/null || true
        '
}

# ---- 主流程：按优先级自动选择构建方式 ----
if [ "$FORCE_DOCKER" -eq 1 ]; then
    command -v docker >/dev/null 2>&1 || { echo "ERROR: --docker 指定但本机未安装 docker" >&2; exit 1; }
    run_docker_build
elif node_ok && command -v pnpm >/dev/null 2>&1; then
    echo "==> [webui] 使用本机 pnpm ($(pnpm --version)) 构建 web/static/ui2"
    run_local_pnpm pnpm
elif node_ok && command -v corepack >/dev/null 2>&1; then
    echo "==> [webui] 本机有 Node ($(node -v))，通过 corepack pnpm 构建 web/static/ui2"
    run_local_pnpm corepack pnpm
elif node_ok && command -v npx >/dev/null 2>&1; then
    echo "==> [webui] 本机有 Node ($(node -v))，通过 npx pnpm@${PNPM_VERSION} 构建 web/static/ui2"
    run_local_pnpm npx -y "pnpm@${PNPM_VERSION}"
elif command -v docker >/dev/null 2>&1; then
    run_docker_build
else
    msg=$(cat <<'EOF'
⚠️  跳过构建控制台 UI2（web/static/ui2）：本机既未安装 Node >= 18，也未安装 Docker。
   不影响核心 nsbcd 与边车 nsbc-web 的 API，但控制台页面（/ 及 /ui2/）将无法打开。
   如需启用控制台，任选其一即可：
     1) 安装 Docker 后执行：make build-webui
     2) 安装 Node 20+（如 apt/dnf/nvm）后执行：make build-webui
     3) 或直接使用 Docker / .deb / .rpm / 离线 Tarball（已内置编译好的 UI2）
EOF
)
    echo "$msg" >&2
    if [ "$OPTIONAL" -eq 1 ]; then
        exit 0
    fi
    exit 1
fi

if [ "$MODE" = "build" ]; then
    test -f "$ROOT/web/static/ui2/index.html"
    echo "✅ [webui] 构建完成 -> web/static/ui2/index.html"
fi
