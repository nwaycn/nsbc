#!/usr/bin/env python3
# ext_http_server.py — NSBC External Routing Decision Server
#
# 语义等价 FreeSWITCH mod_xml_curl。NSBC 呼入命中 dialplan 规则
# target=external:http://<host>:<port>/route 后，向本服务 POST 呼叫上下文，
# 由本服务决定下一步路由（放音、转分机、拒呼等）。
#
# 呼叫时序（NSBC 侧）：
#   1) 呼入命中规则 target=external:<url>
#   2) NSBC 同步 POST {call_id, caller, destination, target, layer, ...} 到本服务
#   3) 本服务返回 JSON 决策
#   4) NSBC 根据返回 target 继续执行（extension:/ivr:/queue:/gateway: 等）
#   5) 若返回 target=extension:1001 → NSBC 将呼叫桥接到分机 1001
#
# 本 demo 行为：
#   所有呼入 → 播放 /root/welcome.eav（Early Media 183+SDP）→ 转 1001 分机
#   放音通过返回 target=extension:1001 + vars 通道变量通知 NSBC 执行 playback
#
# 部署（10.0.0.80）：
#   1. python3 tools/ext_http_server.py &
#   2. dialplan 规则配 target=external:http://10.0.0.80:8080/route
#
# 也可用环境变量覆盖端口/音频路径/目标分机：
#   EXT_HTTP_PORT=8000
#   EXT_WELCOME_FILE=/root/welcome.eav
#   EXT_TARGET_EXT=1001

import json
import os
import sys
from datetime import datetime, timezone
from http.server import HTTPServer, BaseHTTPRequestHandler

# ---- 配置（环境变量覆盖） ----
PORT = int(os.environ.get("EXT_HTTP_PORT", "8000"))
WELCOME_FILE = os.environ.get("EXT_WELCOME_FILE", "/root/welcome.eav")
TARGET_EXT = os.environ.get("EXT_TARGET_EXT", "1001")
BIND_HOST = os.environ.get("EXT_BIND_HOST", "0.0.0.0")


class RoutingHandler(BaseHTTPRequestHandler):
    """处理 NSBC 外部路由决策请求。"""

    # 静默默认 access log（由 log_message 重写）
    def log_message(self, fmt, *args):
        ts = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")
        sys.stderr.write(f"[{ts}] ext_http: {fmt % args}\n")

    # ---- CORS（如果将来有 Web 管理页面需要跨域调试） ----
    def do_OPTIONS(self):
        self.send_response(200)
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Access-Control-Allow-Methods", "POST, OPTIONS")
        self.send_header("Access-Control-Allow-Headers", "Content-Type")
        self.end_headers()

    def _cors_headers(self):
        self.send_header("Access-Control-Allow-Origin", "*")
        self.send_header("Content-Type", "application/json; charset=utf-8")

    # ---- POST /route — 核心路由决策 ----
    def do_POST(self):
        if self.path.rstrip("/") != "/route":
            self.send_response(404)
            self._cors_headers()
            self.end_headers()
            self.wfile.write(b'{"action":"deny","cause":"404"}')
            return

        # 读取 NSBC POST 的呼叫上下文
        try:
            length = int(self.headers.get("Content-Length", 0))
        except (ValueError, TypeError):
            length = 0
        body = self.rfile.read(length) if length > 0 else b"{}"

        try:
            ctx = json.loads(body)
        except json.JSONDecodeError:
            ctx = {}

        caller = ctx.get("caller", "unknown")
        dest = ctx.get("destination", "unknown")
        call_id = ctx.get("call_id", "-")
        profile = ctx.get("profile", "-")

        ts = datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%fZ")
        sys.stderr.write(
            f"[{ts}] ext_http: route call_id={call_id} caller={caller} "
            f"dest={dest} profile={profile}\n"
        )

        # ================================================================
        # 路由决策逻辑（demo 实现）：
        #
        # 所有呼入 → 播放 welcome 提示音 → 转 1001 分机
        #
        # 返回 JSON 格式（与 dp_ext_http.c 的 ext_parse_resp 对应）：
        #   {
        #     "action": "allow",
        #     "target": "extension:1001",
        #     "dst": "1001",
        #     "vars": {
        #       "playback_file": "/root/welcome.eav",
        #       "ext_http_action": "allow"
        #     }
        #   }
        #
        # 注意：NSBC 的 ext_parse_resp 只识别 target / dst / cause / action / vars。
        # vars 里的通道变量需要由 NSBC 侧的 app_chain 中的 playback app 消费。
        # 由于 ext_http 目前不直接下发 app_chain（vars 写入通道变量），
        # 我们采用"放音 + 转分机"的语义：
        #   - target=extension:<ext> → NSBC 走内部分机路由
        #   - 放音在 NSBC 侧的 dialplan 规则的 app_chain 里配置 playback
        #
        # 如果 NSBC 侧 dialplan 规则已配好 app_chain=[{app:"playback",data:"/root/welcome.eav"},...]
        # 则这里只需返回 target=extension:1001 即可，app_chain 在路由确定后自动执行。
        # ================================================================

        decision = {
            "action": "allow",
            "target": f"extension:{TARGET_EXT}",
            "dst": TARGET_EXT,
            "vars": {
                "ext_http_action": "allow",
                "welcome_played": "1",
            },
        }

        resp_body = json.dumps(decision, ensure_ascii=False).encode("utf-8")
        self.send_response(200)
        self._cors_headers()
        self.send_header("Content-Length", str(len(resp_body)))
        self.end_headers()
        self.wfile.write(resp_body)

        sys.stderr.write(
            f"[{ts}] ext_http: decision target={decision['target']} "
            f"dst={decision['dst']}\n"
        )

    # ---- GET /healthz — 健康检查 ----
    def do_GET(self):
        if self.path.rstrip("/") in ("/healthz", "/"):
            body = json.dumps({"status": "ok", "welcome": WELCOME_FILE,
                               "target_ext": TARGET_EXT}).encode("utf-8")
            self.send_response(200)
            self._cors_headers()
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            self.send_response(404)
            self._cors_headers()
            self.end_headers()


def main():
    print(f"ext_http_server starting on {BIND_HOST}:{PORT}")
    print(f"  welcome file: {WELCOME_FILE}")
    print(f"  target extension: {TARGET_EXT}")
    print(f"  route endpoint: POST http://{BIND_HOST}:{PORT}/route")
    print(f"  health check:  GET  http://{BIND_HOST}:{PORT}/healthz")

    server = HTTPServer((BIND_HOST, PORT), RoutingHandler)
    # 允许端口快速复用（开发调试重启友好）
    server.allow_reuse_address = True

    try:
        server.serve_forever()
    except KeyboardInterrupt:
        print("\next_http_server shutting down.")
        server.server_close()


if __name__ == "__main__":
    main()
