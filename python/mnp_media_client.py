#!/usr/bin/env python3
# =====================================================================
# mnp_media_client.py — 媒体层独立进程（mnp_media_service）的 Python 客户端
#
# 媒体层不依赖内核；本客户端只走 127.0.0.1 行协议，不加载任何共享库。
# 协议见 src/media/media_service.cpp（PING/ADD/GET/NEXT/.../QUIT）。
#
# 用法：
#   from mnp_media_client import MediaClient
#   m = MediaClient(port=9190)
#   m.add('/media/a.mkv'); m.next(); m.position(12.5)
#   m.quit()
# =====================================================================
from __future__ import annotations

import os
import socket
import threading
from typing import Optional


class MediaError(RuntimeError):
    def __init__(self, code: int, message: str):
        super().__init__("media error %d: %s" % (code, message))
        self.code = code
        self.message = message


class MediaProtocolError(MediaError):
    """服务端回复违反行协议帧格式（连接内已无法对齐后续请求，必须断开重建）。

    与服务端业务错误 `ERR -1` 区分：业务错误只读了一行 ERR，帧仍对齐可复用；
    协议错误（非 OK/ERR 行、SNAPSHOT 中途错位）之后流里可能残留未读 ITEM 行。
    """


class MediaClient:
    """mnp_media_service 的行协议客户端（内部 RLock 串行化，可多线程共享）。"""

    def __init__(self, host: str = "127.0.0.1",
                 port: Optional[int] = None, timeout: float = 5.0):
        if port is None:
            port = int(os.environ.get("MNP_MEDIA_PORT", "9190"))
        self._lock = threading.RLock()
        self._sock = socket.create_connection((host, port), timeout=timeout)
        self._sock.settimeout(timeout)
        self._buf = b""

    def _readline(self) -> str:
        while b"\n" not in self._buf:
            chunk = self._sock.recv(4096)
            if not chunk:
                raise ConnectionError("media service closed the connection")
            self._buf += chunk
        line, self._buf = self._buf.split(b"\n", 1)
        return line.decode("utf-8", errors="replace").rstrip("\r")

    def _close_unlocked(self) -> None:
        try:
            self._sock.close()
        except OSError:
            pass

    def request(self, line: str) -> str:
        with self._lock:
            try:
                self._sock.sendall((line + "\n").encode("utf-8"))
                resp = self._readline()
            except (OSError, ConnectionError):
                self._close_unlocked()
                raise
            if resp.startswith("ERR "):
                parts = resp.split(" ", 2)
                try:
                    code = int(parts[1]) if len(parts) > 1 else -1
                except ValueError:
                    self._close_unlocked()
                    raise MediaProtocolError(-1, "malformed ERR line: " + resp)
                msg = parts[2] if len(parts) > 2 else ""
                raise MediaError(code, msg)
            if not resp.startswith("OK"):
                # 帧类型不符：后续字节边界不可信，立即断开本连接防止污染下一次请求。
                self._close_unlocked()
                raise MediaProtocolError(-1, "unexpected response: " + resp)
            return resp[3:] if len(resp) > 3 else ""

    # ── 列表 ──
    def ping(self) -> str:
        return self.request("PING")

    def version(self) -> int:
        return int(self.request("VERSION"))

    def add(self, url: str) -> int:
        return int(self.request("ADD " + url))

    def add_titled(self, url: str, title: str) -> int:
        return int(self.request("ADD_TITLED %s\t%s" % (title, url)))

    def insert(self, index: int, url: str) -> int:
        return int(self.request("INSERT %d %s" % (index, url)))

    def remove(self, index: int) -> None:
        self.request("REMOVE %d" % index)

    def clear(self) -> None:
        self.request("CLEAR")

    def count(self) -> int:
        return int(self.request("COUNT"))

    @staticmethod
    def _unescape_field(value: str) -> str:
        out = []
        i = 0
        while i < len(value):
            if value[i] == "\\" and i + 1 < len(value):
                nxt = value[i + 1]
                out.append({"t": "\t", "r": "\r", "n": "\n", "\\": "\\"}.get(nxt, nxt))
                i += 2
            else:
                out.append(value[i])
                i += 1
        return "".join(out)

    def snapshot(self) -> dict:
        """拉取完整列表快照。

        条目 dict：index/url/title；服务端缓冲写满截断时（media_service.cpp
        SNAPSHOT 在行尾追加 "\\ttruncated=1"，该标记不属于标题）额外带
        "truncated": True。
        """
        with self._lock:
            try:
                self._sock.sendall(b"SNAPSHOT\n")
                header = self._readline()
                if not header.startswith("OK SNAP "):
                    raise MediaProtocolError(-1, "unexpected snapshot response: " + header)
                _, _, count, current, repeat, position = header.split(" ", 5)
                items = []
                for _ in range(int(count)):
                    line = self._readline()
                    if not line.startswith("ITEM "):
                        raise MediaProtocolError(-1, "unexpected snapshot item: " + line)
                    fields = line[5:].split("\t", 2)
                    if len(fields) != 3:
                        raise MediaProtocolError(-1, "malformed snapshot item: " + line)
                    index, url, title = fields
                    if int(index) != len(items):
                        raise MediaProtocolError(-1, "snapshot index mismatch")
                    truncated = title.endswith("\ttruncated=1")
                    if truncated:
                        title = title[:-len("\ttruncated=1")]
                    item = {"index": int(index), "url": self._unescape_field(url),
                            "title": self._unescape_field(title)}
                    if truncated:
                        item["truncated"] = True
                    items.append(item)
                if self._readline() != "END":
                    raise MediaProtocolError(-1, "snapshot missing END")
                return {"count": int(count), "current": int(current), "repeat": int(repeat),
                        "position": float(position), "items": items}
            except MediaProtocolError:
                self._close_unlocked()
                raise
            except (ValueError, IndexError) as e:
                self._close_unlocked()
                raise MediaProtocolError(-1, "malformed snapshot fields: %s" % e)
            except (OSError, ConnectionError):
                self._close_unlocked()
                raise

    def get(self, index: int) -> str:
        return self.request("GET %d" % index)

    def title(self, index: int) -> str:
        return self.request("TITLE %d" % index)

    def current(self) -> int:
        return int(self.request("CURRENT"))

    def set_current(self, index: int) -> None:
        self.request("SET_CURRENT %d" % index)

    def next(self) -> int:
        return int(self.request("NEXT"))

    def prev(self) -> int:
        return int(self.request("PREV"))

    def move(self, src: int, dst: int) -> None:
        self.request("MOVE %d %d" % (src, dst))

    def sort(self) -> None:
        self.request("SORT")

    def shuffle(self, seed: int = 0) -> None:
        self.request("SHUFFLE %d" % seed)

    def repeat(self, mode: Optional[int] = None) -> Optional[int]:
        if mode is None:
            return int(self.request("REPEAT"))
        self.request("REPEAT %d" % mode)
        return None

    def position(self, seconds: Optional[float] = None) -> Optional[float]:
        if seconds is None:
            return float(self.request("POSITION"))
        self.request("POSITION %.6f" % seconds)
        return None

    def save(self, path: str) -> None:
        self.request("SAVE " + path)

    def load(self, path: str) -> int:
        return int(self.request("LOAD " + path))

    def load_m3u(self, path: str) -> int:
        return int(self.request("LOAD_M3U " + path))

    def quit(self) -> None:
        try:
            self.request("QUIT")
        finally:
            self.close()

    def close(self) -> None:
        with self._lock:
            self._close_unlocked()

    def __enter__(self) -> "MediaClient":
        return self

    def __exit__(self, *exc) -> None:
        self.close()
