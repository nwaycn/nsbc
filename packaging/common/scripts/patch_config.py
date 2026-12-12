#!/usr/bin/env python3
"""Rewrite the container-oriented conf/nsbc.yaml for a native systemd install.

Copies <src> to <dst> and rewrites only the keys that genuinely differ outside a
container. Every rewrite is explicit and idempotent, so re-running is safe.

Usage: patch_config.py <src/nsbc.yaml> <dst/nsbc.yaml> [--ip <host-ip>]
                       [--set dotted.key=value ...]

--set 可以覆盖任意 dotted key，用于不同安装布局（native /opt/nsbc 与
Debian /etc/nsbc 的相对路径基准不同，必须全部落到绝对路径）。
"""

import argparse
import re
import sys


def build_overrides(ip, web_bind, db_dsn, recording_dir):
    return {
        # 安全基线：生产安装强制开启 SIP REGISTER 鉴权，禁止免鉴权开放注册
        "registrar.force_register_ok": 0,
        # 自签证书 SAN 必须覆盖实际访问 IP，否则浏览器直接报证书错误
        "web.tls.san": ip,
        "web.bind": web_bind,
        # 仓库里写死的是开源仓库公开的默认值，生产必须换掉；
        # 实际密钥走 NSBC_JWT_SECRET_FILE，这里清空避免留一份公开密钥
        "auth.jwt_secret": "",
        # 留空会进首次运行初始化向导（向导会重写本文件）；必须绝对路径：
        # sqlite:///../db/web.db 会被解析成 /db/web.db
        "db.dsn": db_dsn,
        # 相对路径在 C 侧与 Rust 侧基准不同（各自 exe_dir），统一绝对路径
        "recording.path": recording_dir,
    }


def set_scalar(text, dotted_key, value):
    """Replace the scalar value of `dotted_key`, preserving indentation."""
    parts = dotted_key.split(".")
    pattern = re.compile(
        r"^(?P<indent>[ \t]*)" + re.escape(parts[-1]) + r":[ \t]*(?P<val>.*)$",
        re.M,
    )
    # Walk the file to find the right occurrence (innermost matching block).
    lines = text.split("\n")
    section_stack = []  # (indent, name)
    for i, line in enumerate(lines):
        m = re.match(r"^([ \t]*)([A-Za-z0-9_.-]+):", line)
        if not m:
            continue
        indent = len(m.group(1).expandtabs(2))
        name = m.group(2)
        while section_stack and section_stack[-1][0] >= indent:
            section_stack.pop()
        section_stack.append((indent, name))

        km = pattern.match(line)
        if not km:
            continue
        path = [n for _, n in section_stack]
        if path[-len(parts):] == parts and len(path) >= len(parts):
            comment = ""
            cm = re.search(r"\s+(#.*)$", km.group("val"))  # 保留行尾注释
            if cm:
                comment = "  " + cm.group(1)
            if isinstance(value, int) and not isinstance(value, bool):
                rendered = str(value)
            else:
                safe_val = str(value).replace("\\", "\\\\").replace('"', '\\"').replace("\n", "").replace("\r", "")
                rendered = f'"{safe_val}"'
            lines[i] = f"{km.group('indent')}{parts[-1]}: {rendered}{comment}"
            return "\n".join(lines), True
    return text, False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("src")
    ap.add_argument("dst")
    ap.add_argument("--ip", default="127.0.0.1", help="host IP for the TLS SAN")
    ap.add_argument("--web-bind", default="0.0.0.0:443")
    ap.add_argument("--db-dsn", default="sqlite:///opt/nsbc/db/web.db")
    ap.add_argument("--recording-dir", default="/var/lib/nsbc/recordings")
    ap.add_argument(
        "--set",
        action="append",
        default=[],
        metavar="dotted.key=value",
        help="额外覆盖任意 dotted key（可重复），用于适配不同安装布局",
    )
    args = ap.parse_args()

    with open(args.src, "r", encoding="utf-8") as f:
        text = f.read()

    overrides = build_overrides(
        args.ip, args.web_bind, args.db_dsn, args.recording_dir
    )
    # --set 放在最后：同一 key 时以 --set 为准
    for item in args.set:
        if "=" not in item:
            sys.exit(f"--set expects dotted.key=value, got: {item}")
        key, value = item.split("=", 1)
        overrides[key.strip()] = value
    missing = []
    for key, value in overrides.items():
        text, ok = set_scalar(text, key, value)
        if not ok:
            missing.append(key)

    with open(args.dst, "w", encoding="utf-8") as f:
        f.write(text)

    print(f"patched {len(overrides) - len(missing)}/{len(overrides)} keys -> {args.dst}")
    for k in overrides:
        print(f"  {'ok  ' if k not in missing else 'MISS'} {k} = {overrides[k]}")
    if missing:
        sys.exit(f"failed to locate keys in {args.src}: {missing}")


if __name__ == "__main__":
    main()
