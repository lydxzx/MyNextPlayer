#!/usr/bin/env python3
"""媒体层 REST 包装：把 mnp_media_service 的行协议映射成 HTTP/JSON。

这是独立进程前端（不加载 C 库），只连本机 127.0.0.1 的媒体层服务。
  GET    /list               列表 + current/repeat/position
  GET    /current            当前项
  GET    /title/<i>          第 i 项标题
  POST   /add                {"url": "...", "title": "..."?}
  POST   /m3u                {"path": "..."}
  POST   /next | /prev
  POST   /repeat/<0|1|2>
  POST   /position/<秒>
  PUT    /current/<i>
  DELETE /items/<i>

用法：python python/mnp_media_rest.py --listen-port 9191 --service-port 9190
"""
from __future__ import annotations

import argparse
import json
import os
import sys
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from urllib.parse import urlparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from mnp_media_client import MediaClient, MediaError, MediaProtocolError  # noqa: E402


# 使用标准库 HTTPServer 托管 MediaRestHandler 时的共享回退锁（MediaRestServer
# 自带 media_lock，不走这里）。
_fallback_lock = threading.Lock()


class MediaRestServer(HTTPServer):
    """HTTP 服务器持有到媒体服务的共享长连接（按服务器实例隔离）。"""

    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.media_lock = threading.Lock()
        self.media_client = None

    def get_media(self, port: int) -> MediaClient:
        with self.media_lock:
            if self.media_client is None:
                self.media_client = MediaClient(port=port)
            return self.media_client

    def drop_media(self) -> None:
        with self.media_lock:
            client = self.media_client
            self.media_client = None
        if client is not None:
            try:
                client.close()
            except Exception:
                pass

    def close_media(self) -> None:
        self.drop_media()


class MediaRestHandler(BaseHTTPRequestHandler):
    service_port = 9190
    client = None

    def log_message(self, fmt, *args):  # noqa: A003
        print("[MNP_MEDIA_REST] " + (fmt % args), file=sys.stderr, flush=True)

    # ── helpers ──
    def _media(self) -> MediaClient:
        # 外部显式注入（测试 mock 或嵌入方预置连接）优先保留。
        if MediaRestHandler.client is not None:
            return MediaRestHandler.client
        get_media = getattr(self.server, "get_media", None)
        if callable(get_media):
            return get_media(self.service_port)
        # 兼容标准库 HTTPServer 直接托管：懒创建并缓存在类属性上（与原契约一致）。
        with _fallback_lock:
            if MediaRestHandler.client is None:
                MediaRestHandler.client = MediaClient(port=self.service_port)
            return MediaRestHandler.client

    def _drop_media(self) -> None:
        drop = getattr(self.server, "drop_media", None)
        if callable(drop) and MediaRestHandler.client is None:
            drop()
            return
        with _fallback_lock:
            c = MediaRestHandler.client
            MediaRestHandler.client = None
        if c is not None:
            try:
                c.close()
            except Exception:
                pass

    def _json(self, code: int, obj) -> None:
        data = json.dumps(obj, ensure_ascii=False).encode("utf-8")
        self.send_response(code)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _error(self, code: int, message: str) -> None:
        self._json(code, {"ok": False, "error": message})

    def _request_allowed(self) -> bool:
        host = self.headers.get("Host", "")
        try:
            parsed_host = urlparse("//" + host)
            allowed_host = parsed_host.hostname in ("127.0.0.1", "localhost", "::1")
        except ValueError:
            allowed_host = False
        origin = self.headers.get("Origin")
        if origin:
            try:
                parsed_origin = urlparse(origin)
                origin_port = parsed_origin.port
                if origin_port is None:
                    origin_port = 443 if parsed_origin.scheme == "https" else 80
                allowed_origin = (
                    parsed_origin.scheme in ("http", "https") and
                    parsed_origin.hostname in ("127.0.0.1", "localhost", "::1") and
                    origin_port == self.server.server_address[1]
                )
            except ValueError:
                allowed_origin = False
        else:
            allowed_origin = True
        if not allowed_host or not allowed_origin:
            self._error(403, "loopback origin/host required")
            return False
        return True

    def _body(self):
        try:
            n = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            n = 0
        if n <= 0:
            return {}
        if n > 1024 * 1024:
            raise ValueError("request body too large")
        if self.headers.get("Transfer-Encoding"):
            raise ValueError("transfer encoding is not supported")
        content_type = self.headers.get("Content-Type", "").split(";", 1)[0].strip().lower()
        if content_type != "application/json":
            raise ValueError("Content-Type must be application/json")
        raw = self.rfile.read(n)
        if not raw:
            return {}
        try:
            obj = json.loads(raw.decode("utf-8"))
        except (ValueError, UnicodeDecodeError) as e:
            raise ValueError("invalid JSON: %s" % e)
        if not isinstance(obj, dict):
            raise ValueError("JSON body must be an object")
        return obj

    def _run(self, fn):
        try:
            return fn()
        except ValueError as e:
            # 请求体 JSON/URL 参数错误：尚未或仅正常完成媒体请求，连接帧对齐无需丢弃。
            self._error(400, str(e))
        except MediaProtocolError as e:
            # 协议帧错位：残留字节不可信，必须丢弃连接后重连。
            self._drop_media()
            self._error(502, "media service protocol error: %s" % e)
        except MediaError as e:
            # 服务端明确返回的单行业务 ERR：帧边界已消费干净，保留长连接。
            code = 400 if e.code in (-1, -2) else 502
            self._error(code, str(e))
        except (ConnectionError, OSError) as e:
            self._drop_media()
            self._error(502, "media service unavailable: %s" % e)
        return None

    def _snapshot(self):
        snap = self._media().snapshot()
        return {
            "ok": True,
            "count": snap["count"],
            "current": snap["current"],
            "repeat": snap["repeat"],
            "position": snap["position"],
            "items": snap["items"],
        }

    # ── HTTP verbs ──
    def do_GET(self):  # noqa: N802
        if not self._request_allowed():
            return
        path = urlparse(self.path).path
        if path in ("/", "/list"):
            self._run(lambda: self._json(200, self._snapshot()))
        elif path == "/health":
            self._run(lambda: self._json(200, {"ok": True}))
        elif path == "/current":
            def current():
                m = self._media()
                cur = m.current()
                self._json(200, {
                    "ok": True,
                    "index": cur,
                    # 空列表（cur=-1）时媒体服务对 GET/TITLE 负下标回 ERR -1：
                    # 两条都要守卫，否则 GET /current 会被 _run 转成 400。
                    "url": m.request("GET %d" % cur) if cur >= 0 else "",
                    "title": m.title(cur) if cur >= 0 else "",
                    "position": m.position(),
                })
            self._run(current)
        elif path.startswith("/title/"):
            def title():
                i = int(path.rsplit("/", 1)[1])
                self._json(200, {"ok": True, "index": i,
                                 "title": self._media().title(i)})
            self._run(title)
        else:
            self._error(404, "not found")

    def do_POST(self):  # noqa: N802
        if not self._request_allowed():
            return
        path = urlparse(self.path).path
        if path == "/add":
            def add():
                body = self._body()
                url = body.get("url", "")
                if not url:
                    raise ValueError("missing url")
                title = body.get("title", "")
                m = self._media()
                idx = m.add_titled(url, title) if title else m.add(url)
                self._json(200, {"ok": True, "index": idx})
            self._run(add)
        elif path == "/m3u":
            def m3u():
                body = self._body()
                p = body.get("path", "")
                if not p:
                    raise ValueError("missing path")
                self._json(200, {"ok": True,
                                 "added": self._media().load_m3u(p)})
            self._run(m3u)
        elif path in ("/next", "/prev"):
            self._run(lambda: self._json(200, {
                "ok": True,
                "index": self._media().next() if path == "/next"
                else self._media().prev(),
            }))
        elif path.startswith("/repeat/"):
            def repeat():
                mode = int(path.rsplit("/", 1)[1])
                self._media().repeat(mode)
                self._json(200, {"ok": True, "repeat": mode})
            self._run(repeat)
        elif path.startswith("/position/"):
            def position():
                sec = float(path.rsplit("/", 1)[1])
                self._media().position(sec)
                self._json(200, {"ok": True, "position": sec})
            self._run(position)
        else:
            self._error(404, "not found")

    def do_PUT(self):  # noqa: N802
        if not self._request_allowed():
            return
        path = urlparse(self.path).path
        if path.startswith("/current/"):
            def current():
                i = int(path.rsplit("/", 1)[1])
                self._media().set_current(i)
                self._json(200, {"ok": True, "current": i})
            self._run(current)
        else:
            self._error(404, "not found")

    def do_DELETE(self):  # noqa: N802
        if not self._request_allowed():
            return
        path = urlparse(self.path).path
        if path.startswith("/items/"):
            def remove():
                i = int(path.rsplit("/", 1)[1])
                self._media().remove(i)
                self._json(200, {"ok": True, "removed": i})
            self._run(remove)
        else:
            self._error(404, "not found")


def main() -> int:
    ap = argparse.ArgumentParser(description="mnp_media REST wrapper")
    ap.add_argument("--listen-port", type=int, default=9191)
    ap.add_argument("--service-port", type=int,
                    default=int(os.environ.get("MNP_MEDIA_PORT", "9190")))
    args = ap.parse_args()
    MediaRestHandler.service_port = args.service_port
    srv = MediaRestServer(("127.0.0.1", args.listen_port), MediaRestHandler)
    print("[MNP_MEDIA_REST] listening on 127.0.0.1:%d service=%d"
          % (srv.server_address[1], args.service_port), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        srv.close_media()
        srv.server_close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
