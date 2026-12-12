#!/usr/bin/env bash
# ============================================================
# NSBC 版本号统一管理与一致性校验
#
# 用法：
#   ./scripts/release/bump-version.sh --check          # 校验 VERSION 与 debian/changelog 一致
#   ./scripts/release/bump-version.sh 1.0.1            # 更新 VERSION 并追加 debian/changelog 条目
#   ./scripts/release/bump-version.sh 1.0.1 --sync-all # 同时同步 web/Cargo.toml 与 web/ui2/package.json
# ============================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
MODE="bump"
NEW_VER=""
SYNC_ALL=0

while [ $# -gt 0 ]; do
    case "$1" in
        --check)    MODE="check"; shift ;;
        --sync-all) SYNC_ALL=1; shift ;;
        -h|--help)
            sed -n '2,9p' "$0" | sed 's/^# \{0,1\}//'
            exit 0 ;;
        *)
            if [ -z "$NEW_VER" ]; then
                NEW_VER="$1"; shift
            else
                echo "unknown arg: $1" >&2; exit 2
            fi ;;
    esac
done

CURRENT_VER="$(tr -d ' \t\r\n' < "$ROOT/VERSION")"
CHANGELOG_VER="$(sed -n '1s/^nsbc (\([^)-]*\).*/\1/p' "$ROOT/debian/changelog")"

if [ "$MODE" = "check" ]; then
    if [ "$CURRENT_VER" != "$CHANGELOG_VER" ]; then
        echo "ERROR: VERSION ($CURRENT_VER) != debian/changelog ($CHANGELOG_VER)" >&2
        exit 1
    fi
    echo "OK: VERSION ($CURRENT_VER) 与 debian/changelog 一致"
    exit 0
fi

[ -n "$NEW_VER" ] || { echo "usage: $0 <new-version> [--sync-all] | --check" >&2; exit 2; }
if ! echo "$NEW_VER" | grep -Eq '^[0-9]+\.[0-9]+\.[0-9]+([~.-][0-9A-Za-z.-]+)?$'; then
    echo "invalid semver: $NEW_VER" >&2
    exit 2
fi

printf '%s\n' "$NEW_VER" > "$ROOT/VERSION"

# 追加新的 debian/changelog 条目（保持 RFC 2822 时间格式）
NOW_RFC2822="$(LC_ALL=C date -R)"
TMP_CL="$(mktemp)"
{
    printf 'nsbc (%s-1) unstable; urgency=medium\n\n' "$NEW_VER"
    printf '  * Release %s.\n\n' "$NEW_VER"
    printf ' -- Li Hao <1354608370@qq.com>  %s\n\n' "$NOW_RFC2822"
    cat "$ROOT/debian/changelog"
} > "$TMP_CL"
mv "$TMP_CL" "$ROOT/debian/changelog"

if [ "$SYNC_ALL" -eq 1 ]; then
    python3 - "$ROOT" "$NEW_VER" <<'PY'
import pathlib, re, sys

root = pathlib.Path(sys.argv[1])
ver = sys.argv[2]

cargo = root / "web" / "Cargo.toml"
text = cargo.read_text(encoding="utf-8")
cargo.write_text(re.sub(r'(?m)^version = "[^"]+"', f'version = "{ver}"', text, count=1), encoding="utf-8")

pkg = root / "web" / "ui2" / "package.json"
text = pkg.read_text(encoding="utf-8")
pkg.write_text(re.sub(r'"version":\s*"[^"]+"', f'"version": "{ver}"', text, count=1), encoding="utf-8")
PY
    echo "updated VERSION, debian/changelog, web/Cargo.toml, web/ui2/package.json -> $NEW_VER"
else
    echo "updated VERSION and debian/changelog -> $NEW_VER"
fi
