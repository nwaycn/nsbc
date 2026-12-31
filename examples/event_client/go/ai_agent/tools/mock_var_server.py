#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
最简单的「业务接口」桩服务 —— 只为联调话术取数，不做任何真实业务。

用途
----
ai_agent 在节点播报前会向配置的 URL 取数，同步拿回变量：
  默认 GET —— 信封字段走 query string（vars 为 JSON 字符串参数）；
  也可配 POST —— 信封走 JSON body。
本服务对任何取数请求都返回一组固定值，方便验证：
  台词里的 {{customer_name}} {{student_grade}} 等是否被正确填充。

运行
----
    python3 mock_var_server.py            # 默认 0.0.0.0:18090
    PORT=18091 python3 mock_var_server.py

接口
----
    GET  /fetch    返回固定 variables（信封走 query string，原样打日志）
    POST /fetch    返回固定 variables（信封走 JSON body，原样打日志）
    GET  /health   健康检查

对端约定
--------
响应体：{"code":0,"vars":{...},"ttl_sec":300}
    code      = 0 表示成功（非 0 视为失败，走节点兜底）
    vars      = 变量键值对，直接填充话术 {{键名}}
    ttl_sec   = 同一通电话内缓存多久（秒）
"""
import json
import os
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import parse_qs, urlparse

# 固定返回值：覆盖教育邀约用到的变量。名字一律 snake_case。
FIXED_VARS = {
    "customer_name": "李浩",
    "customer_gender": "先生",
    "org_name": "新梦想课程中心",
    "student_grade": "小学二年级",
    "course_subject": "数学思维",
    "trial_time": "本周六下午三点",
}

PORT = int(os.environ.get("PORT", "18090"))


class Handler(BaseHTTPRequestHandler):
    def _send(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def _parse_query(self):
        """把 query string 解析成 dict；vars 是 JSON 字符串，尝试二次解析成对象。"""
        q = urlparse(self.path).query
        flat = {k: (v[0] if len(v) == 1 else v)
                for k, v in parse_qs(q, keep_blank_values=True).items()}
        if isinstance(flat.get("vars"), str):
            try:
                flat["vars"] = json.loads(flat["vars"])
            except Exception:
                pass
        return flat

    def do_GET(self):
        if self.path.startswith("/health"):
            self._send(200, {"ok": True, "vars": FIXED_VARS})
            return
        if self.path.startswith("/fetch"):
            req = self._parse_query()
            # 打印收到的信封（query 形式），便于核对 call_id / caller / callee 等
            print("[mock] GET", self.path, json.dumps(req, ensure_ascii=False), flush=True)
            self._send(200, {"code": 0, "vars": FIXED_VARS, "ttl_sec": 300})
            return
        self._send(404, {"code": 404, "message": "not found"})

    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        raw = self.rfile.read(n) if n else b""
        try:
            req = json.loads(raw or b"{}")
        except Exception:
            req = {"_raw": raw.decode("utf-8", "replace")}
        # 打印收到的信封，便于核对 call_id / caller / callee / node_key / fetch_key
        print("[mock] POST", self.path, json.dumps(req, ensure_ascii=False), flush=True)
        self._send(200, {"code": 0, "vars": FIXED_VARS, "ttl_sec": 300})

    def log_message(self, fmt, *args):
        pass  # 只保留上面的结构化日志


if __name__ == "__main__":
    print(f"[mock] listening on 0.0.0.0:{PORT}", flush=True)
    HTTPServer(("0.0.0.0", PORT), Handler).serve_forever()
