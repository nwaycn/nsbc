#!/usr/bin/env bash
# ============================================================
# SQL 安全边界静态门禁脚本（nsbc-web）
#
# 目标：
#   1. 禁止 web/src/db/ 之外直接调用 sqlx::query* / sqlx::raw_sql
#   2. 禁止 web/src/db/ 之外访问 .pool() 原始连接池
#   3. 禁止 web/src/db/ 之外调用 fix_ph()
#   4. 禁止 web/src/db/ 业务查询文件中直接内联 sqlx::query*(&format!(...))（含跨行写法）
# ============================================================
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SRC_DIR="$ROOT_DIR/web/src"

if [[ ! -d "$SRC_DIR" ]]; then
    echo "ERROR: $SRC_DIR not found" >&2
    exit 1
fi

python3 - "$SRC_DIR" <<'PY'
import pathlib
import re
import sys

src_dir = pathlib.Path(sys.argv[1])
db_dir = src_dir / "db"


def strip_rust_comments(text: str) -> str:
    """剥离 Rust 行注释（//）与块注释（/* ... */，支持嵌套），保留换行符以维持行号；
    同时正确跳过普通字符串、原始字符串 r#"..."# 与字符字面量（如 '"'），避免误判注释。"""
    out = []
    n = len(text)
    i = 0
    block_depth = 0
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""

        if block_depth > 0:
            if ch == "/" and nxt == "*":
                block_depth += 1
                i += 2
            elif ch == "*" and nxt == "/":
                block_depth -= 1
                i += 2
            else:
                if ch == "\n":
                    out.append("\n")
                i += 1
            continue

        # 行注释
        if ch == "/" and nxt == "/":
            while i < n and text[i] != "\n":
                i += 1
            continue

        # 块注释
        if ch == "/" and nxt == "*":
            block_depth = 1
            i += 2
            continue

        # 原始字符串 r"..." / r#"..."# / br#"..."#
        if ch == "r" and (nxt == '"' or nxt == "#"):
            j = i + 1
            hashes = 0
            while j < n and text[j] == "#":
                hashes += 1
                j += 1
            if j < n and text[j] == '"':
                end_marker = '"' + ("#" * hashes)
                end_pos = text.find(end_marker, j + 1)
                if end_pos == -1:
                    out.append(text[i:])
                    break
                end_pos += len(end_marker)
                out.append(text[i:end_pos])
                i = end_pos
                continue

        # 普通字符串 "..."
        if ch == '"':
            j = i + 1
            while j < n:
                if text[j] == "\\" and j + 1 < n:
                    j += 2
                elif text[j] == '"':
                    j += 1
                    break
                else:
                    j += 1
            out.append(text[i:j])
            i = j
            continue

        # 字符字面量 'a' / '"' / '\'' / '\x7f' / '\u{...}'（跳过生命周期如 'a / 'static）
        if ch == "'":
            if nxt == "\\":
                j = i + 2
                while j < n and text[j] != "'" and text[j] != "\n":
                    j += 1
                if j < n and text[j] == "'":
                    j += 1
                    out.append(text[i:j])
                    i = j
                    continue
            elif i + 2 < n and text[i + 2] == "'" and nxt != "\n":
                out.append(text[i : i + 3])
                i += 3
                continue

        out.append(ch)
        i += 1
    return "".join(out)


rules_outside_db = [
    ("web/src/db/ 之外不得直接执行 sqlx::query* / sqlx::raw_sql", re.compile(r"sqlx::(?:query|query_as|query_scalar|raw_sql)\b")),
    ("web/src/db/ 之外不得直接访问 .pool() 连接池", re.compile(r"\.pool\(\)")),
    ("web/src/db/ 之外不得调用 fix_ph()", re.compile(r"\bfix_ph\(")),
]

fail = False
outside_files = [
    p for p in sorted(src_dir.rglob("*.rs"))
    if db_dir not in p.parents and p != db_dir
]

for desc, pat in rules_outside_db:
    hits = []
    for p in outside_files:
        raw_lines = p.read_text(encoding="utf-8").splitlines()
        cleaned_lines = strip_rust_comments("\n".join(raw_lines)).splitlines()
        for lineno, code in enumerate(cleaned_lines, 1):
            if pat.search(code):
                src_line = raw_lines[lineno - 1].strip() if lineno - 1 < len(raw_lines) else code.strip()
                hits.append(f"{p.relative_to(src_dir.parent.parent)}:{lineno}: {src_line}")
    if hits:
        print(f"❌ [SQL门禁失败] {desc}", file=sys.stderr)
        for h in hits:
            print(f"  {h}", file=sys.stderr)
        fail = True
    else:
        print(f"✅ {desc}")

# 检查 web/src/db/ 业务查询模块（排除启动期 DDL schema.rs / dialect.rs）中跨行或单行内联 sqlx::query*(&format!(...))
inline_fmt_re = re.compile(
    r"sqlx::(?:query|query_as|query_scalar|raw_sql)(?:::<[^>]*>)?\s*\(\s*&?\s*format!",
    re.MULTILINE,
)
inline_hits = []
for p in sorted(db_dir.rglob("*.rs")):
    if p.name in ("schema.rs", "dialect.rs"):
        continue
    cleaned_text = strip_rust_comments(p.read_text(encoding="utf-8"))
    for m in inline_fmt_re.finditer(cleaned_text):
        lineno = cleaned_text.count("\n", 0, m.start()) + 1
        snippet = m.group(0).replace("\n", " ")
        inline_hits.append(f"{p.relative_to(src_dir.parent.parent)}:{lineno}: {snippet}")

if inline_hits:
    print("❌ [SQL门禁失败] web/src/db/ 业务查询禁止内联 sqlx::query*(&format!(...))，请改用 Filters / static_sql", file=sys.stderr)
    for h in inline_hits:
        print(f"  {h}", file=sys.stderr)
    fail = True
else:
    print("✅ web/src/db/ 业务查询无内联 sqlx::query*(&format!(...))（含跨行检测）")

if fail:
    print("\nSQL 安全门禁未通过：请将 SQL 逻辑统一收口至 web/src/db/ 并使用参数化或 Filters / static_sql。", file=sys.stderr)
    sys.exit(1)

print("🎉 SQL 安全边界静态门禁全部通过")
PY
