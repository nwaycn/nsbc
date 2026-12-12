#!/usr/bin/env bash
# ============================================================
# 为 dist/ 中的发行产物生成 dist/SHA256SUMS
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
DIST_DIR="${1:-$ROOT/dist}"

[ -d "$DIST_DIR" ] || { echo "dist dir not found: $DIST_DIR" >&2; exit 1; }

if command -v sha256sum >/dev/null 2>&1; then
    HASH_CMD=(sha256sum)
elif command -v shasum >/dev/null 2>&1; then
    HASH_CMD=(shasum -a 256)
else
    echo "neither sha256sum nor shasum found" >&2
    exit 1
fi

(
    cd "$DIST_DIR"
    shopt -s nullglob
    files=(*.deb *.rpm *.tar.gz)
    if [ "${#files[@]}" -eq 0 ]; then
        echo "no release artifacts (*.deb / *.rpm / *.tar.gz) in $DIST_DIR" >&2
        exit 1
    fi
    "${HASH_CMD[@]}" "${files[@]}" > SHA256SUMS
    cat SHA256SUMS
)
