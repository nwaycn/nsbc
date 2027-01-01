#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
NSBC ESL (Event Socket Library) 客户端示例
==========================================

连接 nsbcd 的 Event Socket（默认 127.0.0.1:8021），支持：
  - 认证握手（auth / 免认证 UDS）
  - 事件订阅（event plain / event json）
  - 同步命令（api）与异步命令（bgapi）
  - 事件帧解析（text/event-plain 键值对 / text/event-json）

协议：标准 FreeSWITCH ESL（Content-Type 帧格式，\\r\\n 分隔，Content-Length 定长 body）。

用法
----
    python3 esl_client.py                                   # 交互式 REPL
    python3 esl_client.py --host 10.0.0.80 --port 8021 --password NsbcEsl_2026_K8xQ9mP7
    python3 esl_client.py --subscribe "CALL_ANSWERED CALL_END CDR" --loop

    # 监听通道事件（REPL 里也可以手敲 event plain ... 或 sub ...）
    python3 esl_client.py --host 10.0.0.80 --port 8021 --password NsbcEsl_2026_K8xQ9mP7 \
        --subscribe "CHANNEL_CREATE CHANNEL_ANSWER CHANNEL_BRIDGE CHANNEL_HANGUP PLAYBACK_START PLAYBACK_STOP" \
        --loop

注意：event / nixevent / filter / auth 是**协议级命令**，不能加 api 前缀
（`api event plain ALL` 会被服务端拒绝为 unknown command）。REPL 已把它们
自动按原生命令发送；脚本里用 client.raw_command("event plain ALL")。

依赖
----
    纯标准库，无第三方依赖。
"""
import argparse
import json
import socket
import sys
import threading
import time
from typing import Callable, Optional


# ── 帧解析 ──────────────────────────────────────────────────────────

class ESLFrame:
    """一帧 ESL 消息：headers 字典 + 可选 body 字符串。"""

    def __init__(self, headers: dict, body: str = ""):
        self.headers = headers
        self.body = body

    @property
    def content_type(self) -> str:
        return self.headers.get("Content-Type", "")

    @property
    def reply_text(self) -> str:
        return self.headers.get("Reply-Text", "")

    def __repr__(self):
        ct = self.content_type
        extra = f" body={len(self.body)}B" if self.body else ""
        return f"ESLFrame({ct}{extra})"


def parse_frame(data: bytes) -> tuple[Optional[ESLFrame], bytes]:
    """
    从字节流解析一帧。返回 (frame, remaining)。
    帧格式：Headers 以 \\n 分隔，空行后是 body（若有 Content-Length）。
    """
    # 找 header/body 分隔的空行（\n\n）
    sep = data.find(b"\n\n")
    if sep == -1:
        return None, data  # 帧不完整，等更多数据

    header_bytes = data[:sep]
    rest = data[sep + 2:]

    # 解析 headers（每行 "Key: Value"）
    headers = {}
    for line in header_bytes.split(b"\n"):
        line_str = line.decode("utf-8", "replace").rstrip("\r")
        if ":" in line_str:
            key, _, val = line_str.partition(":")
            headers[key.strip()] = val.strip()

    # 检查 Content-Length，决定 body 是否需要等待
    body_len = 0
    if "Content-Length" in headers:
        try:
            body_len = int(headers["Content-Length"])
        except ValueError:
            body_len = 0

    if body_len > 0:
        if len(rest) < body_len:
            return None, data  # body 不完整，继续等
        body = rest[:body_len].decode("utf-8", "replace")
        remaining = rest[body_len:]
    else:
        body = ""
        remaining = rest

    return ESLFrame(headers, body), remaining


# ── 客户端核心 ───────────────────────────────────────────────────────

class ESLClient:
    """NSBC ESL 客户端。线程安全：命令在调用线程发，事件在后台线程收。"""

    def __init__(self, host: str = "127.0.0.1", port: int = 8021,
                 password: str = "", timeout: float = 10.0):
        self.host = host
        self.port = port
        self.password = password
        self.timeout = timeout
        self.sock: Optional[socket.socket] = None
        self._buf = b""
        self._authed = False
        self._event_callback: Optional[Callable[[ESLFrame], None]] = None
        self._reader_thread: Optional[threading.Thread] = None
        self._running = False
        self._cmd_lock = threading.Lock()
        self._pending_frames: list[ESLFrame] = []  # 同步命令的响应帧
        self._pending_event = threading.Event()

    # ── 连接与认证 ──

    def connect(self) -> bool:
        """连接并完成认证握手。"""
        self.sock = socket.create_connection((self.host, self.port), timeout=self.timeout)
        self.sock.settimeout(self.timeout)

        # 等服务端发 auth/request
        frame = self._read_frame()
        if frame is None:
            print("[ESL] connection closed before auth/request", file=sys.stderr)
            return False
        if frame.content_type != "auth/request":
            print(f"[ESL] unexpected greeting: {frame.content_type}", file=sys.stderr)
            return False

        # 发认证
        if self.password:
            self._send_raw(f"auth {self.password}\n\n")
        else:
            # 无密码（UDS 本机 root 免认证场景）
            self._send_raw("auth\n\n")

        # 等 command/reply
        frame = self._read_frame()
        if frame is None or frame.content_type != "command/reply":
            print(f"[ESL] auth failed: {frame}", file=sys.stderr)
            return False

        if not frame.reply_text.startswith("+OK"):
            print(f"[ESL] auth rejected: {frame.reply_text}", file=sys.stderr)
            return False

        self._authed = True
        print(f"[ESL] authenticated via {self.host}:{self.port}")

        # 认证后立即启动后台读取线程，统一处理所有帧分发
        self._running = True
        self._reader_thread = threading.Thread(target=self._read_loop, daemon=True)
        self._reader_thread.start()
        return True

    def close(self):
        """关闭连接。"""
        self._running = False
        if self.sock:
            try:
                self.sock.close()
            except OSError:
                pass
            self.sock = None

    # ── 事件订阅与接收 ──

    def subscribe(self, event_names: str = "ALL", fmt: str = "plain"):
        """
        订阅事件。
        event_names: 空格分隔的事件名列表，或 "ALL"。
        fmt: "plain"（键值对）或 "json"（JSON body）。
        """
        if not self._authed:
            raise RuntimeError("not authenticated")
        reply = self.raw_command(f"event {fmt} {event_names}")
        if reply.startswith("+OK"):
            print(f"[ESL] subscribed: {event_names} ({fmt})")
        else:
            print(f"[ESL] subscribe failed: {reply}", file=sys.stderr)

    def raw_command(self, line: str, timeout: float = 10.0) -> str:
        """
        发送一条「原生」ESL 命令（不加 api 前缀），返回 Reply-Text。

        适用于 event / nixevent / filter / auth 等协议级命令 —— 这类命令
        走 api 前缀会被服务端当成未知 api 命令（ERR unknown command: event）。
        """
        if not self._authed:
            raise RuntimeError("not authenticated")
        self._pending_frames.clear()
        self._pending_event.clear()
        self._send_raw(line.rstrip("\r\n") + "\n\n")
        if not self._pending_event.wait(timeout=timeout):
            return "-ERR timeout"
        frame = self._pending_frames.pop(0) if self._pending_frames else None
        return frame.reply_text if frame else "-ERR no response"

    def on_event(self, callback: Callable[[ESLFrame], None]):
        """注册事件回调函数。"""
        self._event_callback = callback

    def _read_loop(self):
        """后台线程：持续读 socket，分发事件帧。"""
        while self._running and self.sock:
            try:
                data = self.sock.recv(65536)
                if not data:
                    print("[ESL] server closed connection", file=sys.stderr)
                    self._running = False
                    break
                self._buf += data
                # 循环解析所有完整帧
                while True:
                    frame, self._buf = parse_frame(self._buf)
                    if frame is None:
                        break
                    self._dispatch(frame)
            except socket.timeout:
                continue
            except OSError:
                self._running = False
                break

    def _dispatch(self, frame: ESLFrame):
        """分发一帧：事件 → 回调；command/reply 或 api/response → 同步命令队列。"""
        ct = frame.content_type
        if ct in ("text/event-plain", "text/event-json"):
            if self._event_callback:
                try:
                    self._event_callback(frame)
                except Exception as e:
                    print(f"[ESL] event callback error: {e}", file=sys.stderr)
        elif ct in ("command/reply", "api/response"):
            # 同步命令的响应
            with self._cmd_lock:
                self._pending_frames.append(frame)
            self._pending_event.set()
        else:
            print(f"[ESL] unknown frame type: {ct}", file=sys.stderr)

    # ── 命令 ──

    def api(self, command: str, timeout: float = 10.0) -> str:
        """
        同步执行 api 命令，返回响应 body。
        例: api("status")  /  api("show channels")
        """
        if not self._authed:
            raise RuntimeError("not authenticated")
        self._pending_frames.clear()
        self._pending_event.clear()
        self._send_raw(f"api {command}\n\n")
        # 等 api/response 帧（由后台线程 _dispatch 分发）
        if not self._pending_event.wait(timeout=timeout):
            return "-ERR timeout"
        frame = self._pending_frames.pop(0) if self._pending_frames else None
        return frame.body if frame else "-ERR no response"

    def bgapi(self, command: str) -> str:
        """
        异步执行 bgapi 命令，立即返回 Job-UUID。
        结果以 BACKGROUND_JOB 事件推送。
        """
        if not self._authed:
            raise RuntimeError("not authenticated")
        self._pending_frames.clear()
        self._pending_event.clear()
        self._send_raw(f"bgapi {command}\n\n")
        if not self._pending_event.wait(timeout=self.timeout):
            return "-ERR timeout"
        frame = self._pending_frames.pop(0) if self._pending_frames else None
        return frame.reply_text if frame else "-ERR no response"

    # ── 底层 I/O ──

    def _send_raw(self, data: str):
        if not self.sock:
            raise RuntimeError("not connected")
        self.sock.sendall(data.encode("utf-8"))

    def _read_frame(self, timeout: float = 10.0) -> Optional[ESLFrame]:
        """阻塞读取一帧（用于认证/订阅等同步握手）。"""
        self.sock.settimeout(timeout)
        while True:
            frame, self._buf = parse_frame(self._buf)
            if frame is not None:
                return frame
            try:
                data = self.sock.recv(65536)
                if not data:
                    return None
                self._buf += data
            except socket.timeout:
                return None


# ── 示例事件回调 ────────────────────────────────────────────────────

def _parse_plain_body(body: str) -> dict:
    """解析 text/event-plain 的 body：每行 "Key: Value"。"""
    d = {}
    for line in body.replace("\r\n", "\n").split("\n"):
        if not line.strip():
            continue
        k, sep, v = line.partition(":")
        if sep:
            d[k.strip()] = v.strip()
    return d


def _print_event_fields(ts: str, fields: dict):
    name = fields.get("Event-Name", "?")
    print(f"\n[{ts}] 📡 {name}")
    for k, v in fields.items():
        if k in ("Content-Type", "Content-Length", "Event-Name"):
            continue
        print(f"    {k}: {v}")


def print_event(frame: ESLFrame):
    """打印事件帧。

    ⚠ 协议细节：`text/event-plain` 帧的**事件字段全部在 body 里**（body 是一串
    "Key: Value" 行，Event-Name 也在 body 第一行），帧头只有 Content-Type /
    Content-Length。早期实现去 frame.headers 里找 Event-Name，才会打成 "?"。
    `text/event-json` 的 body 则是一个 JSON 对象。
    """
    ts = time.strftime("%H:%M:%S")
    if frame.content_type == "text/event-json" and frame.body:
        try:
            obj = json.loads(frame.body)
        except json.JSONDecodeError:
            obj = None
        if isinstance(obj, dict):
            _print_event_fields(ts, obj)
            return

    # plain：body 里是键值对
    fields = _parse_plain_body(frame.body) if frame.body else {}
    if not fields:
        fields = dict(frame.headers)      # 兜底：个别实现把字段放帧头
    _print_event_fields(ts, fields)


# ── 交互式 REPL ────────────────────────────────────────────────────

def repl(client: ESLClient):
    """交互式命令行：api / bgapi / 原生协议命令（event 等）/ sub 快捷订阅。"""
    # 事件在后台读取线程里到达 → 默认就打印出来（订阅后无需再写代码）
    client.on_event(print_event)

    print("\n── ESL REPL ──")
    print("  status / show channels / hangup <call_id>   → 走 api")
    print("  bgapi <cmd>                                 → 异步 api")
    print("  event plain ALL                             → 订阅全部事件（原生 ESL 命令）")
    print("  event plain CHANNEL_CREATE CHANNEL_ANSWER CHANNEL_BRIDGE CHANNEL_HANGUP")
    print("  sub [事件名|ALL] [json]                     → 订阅快捷方式，默认 plain")
    print("  nixevent ALL                                → 取消订阅")
    print("  quit 退出\n")
    while True:
        try:
            cmd = input("esl> ").strip()
        except (EOFError, KeyboardInterrupt):
            break
        if not cmd:
            continue
        low = cmd.lower()
        if low in ("quit", "exit", "q"):
            break
        if low == "help":
            print("  api 之外的原生命令：event / nixevent / filter / auth；sub 为订阅快捷方式")
            continue
        if low.startswith("bgapi "):
            print(client.bgapi(cmd[6:].strip()))
            continue
        # 协议级命令：必须原样发，不能加 api 前缀
        if low.startswith(("event ", "nixevent ", "filter ", "auth ")):
            print(client.raw_command(cmd))
            continue
        # sub [names|ALL] [json|plain]
        if low == "sub" or low.startswith("sub "):
            arg = cmd[4:].strip() or "ALL"
            fmt = "plain"
            if arg.lower().endswith(" json"):
                fmt, arg = "json", arg[:-5].strip() or "ALL"
            elif arg.lower().endswith(" plain"):
                fmt, arg = "plain", arg[:-6].strip() or "ALL"
            client.subscribe(arg, fmt=fmt)
            continue
        print(client.api(cmd))


# ── 主入口 ──────────────────────────────────────────────────────────

def main():
    parser = argparse.ArgumentParser(description="NSBC ESL Client")
    parser.add_argument("--host", default="127.0.0.1", help="ESL server host (default: 127.0.0.1)")
    parser.add_argument("--port", type=int, default=8021, help="ESL server port (default: 8021)")
    parser.add_argument("--password", default="", help="ESL password (empty for UDS/no-auth)")
    parser.add_argument("--subscribe", default="", help='Event names to subscribe, e.g. "CALL_ANSWERED CALL_END" or "ALL"')
    parser.add_argument("--json", action="store_true", help="Use event json format instead of plain")
    parser.add_argument("--loop", action="store_true", help="Keep running and print events (blocking)")
    parser.add_argument("--api", default="", help="Run a single api command and exit (e.g. 'status')")
    args = parser.parse_args()

    client = ESLClient(host=args.host, port=args.port, password=args.password)

    if not client.connect():
        sys.exit(1)

    if args.api:
        # 单次命令模式
        result = client.api(args.api)
        print(result)
        client.close()
        return

    if args.subscribe:
        fmt = "json" if args.json else "plain"
        client.on_event(print_event)
        client.subscribe(args.subscribe, fmt=fmt)

    if args.loop:
        # 事件循环模式：阻塞等待
        print(f"\n[ESL] listening for events (Ctrl+C to quit)...")
        try:
            while client._running:
                time.sleep(1)
        except KeyboardInterrupt:
            pass
        client.close()
    else:
        # 交互式 REPL
        repl(client)
        client.close()


if __name__ == "__main__":
    main()
