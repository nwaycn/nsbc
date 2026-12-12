#!/usr/bin/env bash
# 从 Git 历史中彻底清除误提交的大体积构建产物（基于 git-filter-repo）。
#
# 注意：该操作会重写仓库提交哈希（SHA），执行前请确保：
#   1. 已备份仓库并告知协作者；
#   2. 已合并或移除多余的 git worktree；
#   3. 清楚重写后需要 force-push 到 origin，且不再直接 merge 未重写的 upstream 历史。
#
# 用法：
#   bash scripts/ops/purge-git-history-artifacts.sh              # 默认仅演练并统计可回收体积
#   bash scripts/ops/purge-git-history-artifacts.sh --execute    # 在独立镜像克隆中执行历史重写

set -euo pipefail

MODE="dry-run"
if [[ "${1:-}" == "--execute" ]]; then
    MODE="execute"
fi

if ! command -v git-filter-repo >/dev/null 2>&1; then
    echo "错误：未检测到 git-filter-repo，请先安装（macOS: brew install git-filter-repo）。" >&2
    exit 1
fi

REPO_ROOT="$(git rev-parse --show-toplevel)"
cd "$REPO_ROOT"

PURGE_PATHS=(
    "examples/event_client/rust/target"
    "dist/nsbc-linux-x86_64-73e49d6-dirty-73e49d6-20261106.tar.gz"
    "testing/20261031"
    "test_logs"
    "web/static/js_broken_translation"
    "src/media/bridge/_mediabridge_reference.bak"
)

echo "=== 当前 Git 对象库占用 ==="
git count-objects -vH

echo ""
echo "=== 拟从历史中清除的路径 ==="
for p in "${PURGE_PATHS[@]}"; do
    echo "  - $p"
done

echo ""
echo "=== 当前历史中 > 5MB 的大对象（Top 15） ==="
git rev-list --objects --all \
    | git cat-file --batch-check='%(objecttype) %(objectname) %(objectsize) %(rest)' \
    | awk '$1=="blob" && $3>=5242880 {printf "  %7.2f MB  %s\n", $3/1048576, $4}' \
    | sort -rn | head -n 15

if [[ "$MODE" != "execute" ]]; then
    echo ""
    echo "[dry-run] 未修改仓库。若需生成已完成历史瘦身的裸镜像以供核验和强推，请运行："
    echo "  bash scripts/ops/purge-git-history-artifacts.sh --execute"
    exit 0
fi

# 为避免破坏当前工作区及 .worktrees，在同级临时镜像目录中执行重写
STAMP="$(date +%Y%m%d-%H%M%S)"
MIRROR_DIR="$(dirname "$REPO_ROOT")/nsbc-purged-${STAMP}.git"
ORIGIN_URL="$(git remote get-url origin 2>/dev/null || true)"

echo ""
echo "正在创建独立裸镜像：$MIRROR_DIR"
git clone --mirror "$REPO_ROOT" "$MIRROR_DIR"

ARGS=()
for p in "${PURGE_PATHS[@]}"; do
    ARGS+=(--path "$p")
done

echo "正在镜像中执行 git-filter-repo 历史清洗..."
(
    cd "$MIRROR_DIR"
    git-filter-repo --invert-paths "${ARGS[@]}" --force
    git reflog expire --expire=now --all
    git gc --prune=now --aggressive
    echo ""
    echo "=== 清洗后对象库占用 ==="
    git count-objects -vH
)

echo ""
echo "清洗完成！独立镜像位于：$MIRROR_DIR"
if [[ -n "$ORIGIN_URL" ]]; then
    echo "核验无误后，可在该镜像目录执行以下命令推送覆盖 origin："
    echo "  cd \"$MIRROR_DIR\""
    echo "  git remote add origin \"$ORIGIN_URL\""
    echo "  git push --force --all origin && git push --force --tags origin"
fi
