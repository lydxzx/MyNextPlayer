#!/usr/bin/env python3
# =====================================================================
# mnp_control.py — MyNextPlayer C ABI 控制接口的 Python（ctypes）绑定
#
# 依赖：build/src/core/libmnp_control.so（Linux）或
#       build-win/src/core/<Config>/mnp_control.dll（Windows），
#       由 cmake --build build / build-win 产出
# 命令协议（22 命令，见 include/plugin/mnp_plugin.h）：
#   play | pause | toggle | quit
#   seek <秒> | seek_by <秒> | volume <0..150> | speed <0.25..4>
#   screenshot | fullscreen | view_mode | sub_toggle | sub_track
#   audio_track | frame_step | ab_loop | next | prev | osd <文本>
#   audio_device <名称> | audio_device_next | loadfile <路径>
#
# 用法：
#   from mnp_control import MnpControl
#   ctl = MnpControl()
#   ctl.command('seek 30')          # 投递（宿主主循环异步执行）
#   ctl.command('bogus')            # -> False（解析失败）
#   ctl.pump()                      # 宿主侧取命令（测试/嵌入式宿主用）
#   ctl.poll()                      # 取事件 (event, arg, str) 或 None
#   ctl.set_state('position', '12.3'); ctl.get_state('position')
# =====================================================================
from __future__ import annotations

import ctypes
import os
import sys
from typing import Optional, Tuple

# 事件枚举（与 include/plugin/mnp_plugin.h 一致）
EVENT_LOAD, EVENT_PLAY, EVENT_PAUSE, EVENT_SEEK, EVENT_EOF, EVENT_QUIT, EVENT_TICK = range(7)
EVENT_NAMES = {
    EVENT_LOAD: "LOAD", EVENT_PLAY: "PLAY", EVENT_PAUSE: "PAUSE",
    EVENT_SEEK: "SEEK", EVENT_EOF: "EOF", EVENT_QUIT: "QUIT", EVENT_TICK: "TICK",
}

# 命令返回码
CTL_OK = 0
CTL_ERR_ARG = -1     # 参数无效（空指针/空串）
CTL_ERR_PARSE = -2   # 解析失败（未知命令/缺参数/参数越界）
CTL_ERR_FULL = -3    # 命令队列满

_ABI_VERSION = 1


def _lib_candidates(root: str, platform: str = sys.platform) -> list:
    """按平台列出 mnp_control 共享库候选绝对路径（相对仓库根 root）。"""
    if platform.startswith("win"):
        rels = (
            os.path.join("build-win", "src", "core", "Release", "mnp_control.dll"),
            os.path.join("build-win", "src", "core", "Debug", "mnp_control.dll"),
            os.path.join("build-win", "src", "core", "mnp_control.dll"),
            os.path.join("build", "src", "core", "Release", "mnp_control.dll"),
            os.path.join("build", "src", "core", "mnp_control.dll"),
            os.path.join("build-win", "mnp_control.dll"),
            os.path.join("build", "mnp_control.dll"),
        )
    else:
        rels = (
            os.path.join("build", "src", "core", "libmnp_control.so"),
            os.path.join("build", "libmnp_control.so"),
            "libmnp_control.so",
        )
    return [os.path.join(root, rel) for rel in rels]


def _find_lib(root: str, platform: str = sys.platform) -> Optional[str]:
    """在仓库根 root 下按平台候选顺序找共享库，找不到返回 None。"""
    for cand in _lib_candidates(root, platform):
        if os.path.exists(cand):
            return cand
    return None


def _default_lib_path(platform: str = sys.platform) -> str:
    """定位 mnp_control 共享库（相对本文件向上找 build/ 或 build-win/）。"""
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    found = _find_lib(root, platform)
    if found:
        return found
    if platform.startswith("win"):
        hint = os.path.join(root, "build-win")
    else:
        hint = os.path.join(root, "build")
    raise FileNotFoundError(
        "mnp_control 共享库未找到，请先构建：cmake --build build / build-win（搜索路径：%s）"
        % hint
    )


class MnpControl:
    """C ABI 控制接口客户端（ctypes）。"""

    def __init__(self, lib_path: Optional[str] = None, use_default_instance: bool = True):
        self._lib = ctypes.CDLL(lib_path or _default_lib_path())
        self._bind()
        ver = self.version()
        if ver != _ABI_VERSION:
            raise RuntimeError("ABI 版本不匹配：库=%d 期望=%d" % (ver, _ABI_VERSION))
        self._owned = not use_default_instance
        self._ctl = self._lib.mnp_ctl_default() if use_default_instance else self._lib.mnp_ctl_create()
        if not self._ctl:
            raise RuntimeError("mnp_ctl 实例创建失败")

    # ── 绑定 ──
    def _bind(self) -> None:
        L = self._lib
        L.mnp_ctl_version.restype = ctypes.c_int
        L.mnp_ctl_version.argtypes = []
        L.mnp_ctl_create.restype = ctypes.c_void_p
        L.mnp_ctl_create.argtypes = []
        L.mnp_ctl_default.restype = ctypes.c_void_p
        L.mnp_ctl_default.argtypes = []
        L.mnp_ctl_destroy.argtypes = [ctypes.c_void_p]
        L.mnp_ctl_command.restype = ctypes.c_int
        L.mnp_ctl_command.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        L.mnp_ctl_pump.restype = ctypes.c_int
        L.mnp_ctl_pump.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t]
        L.mnp_ctl_emit.argtypes = [ctypes.c_void_p, ctypes.c_int, ctypes.c_double, ctypes.c_char_p]
        L.mnp_ctl_poll.restype = ctypes.c_int
        L.mnp_ctl_poll.argtypes = [ctypes.c_void_p, ctypes.POINTER(ctypes.c_int),
                                   ctypes.POINTER(ctypes.c_double), ctypes.c_char_p, ctypes.c_size_t]
        L.mnp_ctl_set_state.restype = ctypes.c_int
        L.mnp_ctl_set_state.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p]
        L.mnp_ctl_get_state.restype = ctypes.c_int
        L.mnp_ctl_get_state.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_size_t]
        L.mnp_ctl_reset.argtypes = [ctypes.c_void_p]

    # ── API ──
    def version(self) -> int:
        return self._lib.mnp_ctl_version()

    def command(self, cmd: str) -> bool:
        """投递命令文本。返回 True=已入队；False=解析失败/参数无效。"""
        rc = self._lib.mnp_ctl_command(self._ctl, cmd.encode("utf-8"))
        return rc == CTL_OK

    def command_rc(self, cmd: str) -> int:
        """投递并返回原始返回码（区分 -1/-2/-3）。"""
        return self._lib.mnp_ctl_command(self._ctl, cmd.encode("utf-8"))

    def pump(self) -> Optional[str]:
        """宿主侧取出一条待执行命令（FIFO）；队列空返回 None。"""
        buf = ctypes.create_string_buffer(256)
        n = self._lib.mnp_ctl_pump(self._ctl, buf, len(buf))
        return buf.value.decode("utf-8") if n > 0 else None

    def emit(self, event: int, arg: float = 0.0, text: Optional[str] = None) -> None:
        self._lib.mnp_ctl_emit(self._ctl, int(event), float(arg),
                               text.encode("utf-8") if text else None)

    def poll(self) -> Optional[Tuple[int, float, str]]:
        """取出一条事件 (event, arg, str)；队列空返回 None。"""
        ev = ctypes.c_int(0)
        arg = ctypes.c_double(0.0)
        buf = ctypes.create_string_buffer(256)
        rc = self._lib.mnp_ctl_poll(self._ctl, ctypes.byref(ev), ctypes.byref(arg), buf, len(buf))
        if rc != 1:
            return None
        return (ev.value, arg.value, buf.value.decode("utf-8"))

    def set_state(self, key: str, value: str) -> bool:
        return self._lib.mnp_ctl_set_state(
            self._ctl, key.encode("utf-8"), str(value).encode("utf-8")) == 0

    def get_state(self, key: str) -> Optional[str]:
        buf = ctypes.create_string_buffer(256)
        n = self._lib.mnp_ctl_get_state(self._ctl, key.encode("utf-8"), buf, len(buf))
        return buf.value.decode("utf-8") if n > 0 else None

    def reset(self) -> None:
        self._lib.mnp_ctl_reset(self._ctl)

    # ── 生命周期 ──
    def close(self) -> None:
        if self._owned and self._ctl:
            self._lib.mnp_ctl_destroy(self._ctl)
            self._ctl = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
        return False


class MnpRemote:
    """跨进程客户端（socket 行协议）。

    需播放器以 MNP_IPC_PORT=<port> 或 MNP_IPC_SOCK=<path> 启动。
    协议与本地 API 一致：command / get_state / set_state / poll。
    """

    def __init__(self, port: Optional[int] = None, sock_path: Optional[str] = None,
                 timeout: float = 2.0):
        import socket as _socket
        self._sock = _socket
        if sock_path:
            self._s = _socket.socket(_socket.AF_UNIX, _socket.SOCK_STREAM)
            self._s.connect(sock_path)
        else:
            if port is None:
                raise ValueError("需要 port 或 sock_path")
            self._s = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
            self._s.connect(("127.0.0.1", port))
        self._s.settimeout(timeout)
        self._buf = b""

    def _line(self) -> str:
        while b"\n" not in self._buf:
            chunk = self._s.recv(4096)
            if not chunk:
                raise ConnectionError("IPC 连接已关闭")
            self._buf += chunk
        line, _, rest = self._buf.partition(b"\n")
        self._buf = rest
        return line.decode("utf-8")

    def request(self, text: str) -> str:
        """发送一行，返回应答文本（"OK" / "ERR ..." / 值 / "EVENT ..."）。"""
        self._s.sendall((text + "\n").encode("utf-8"))
        return self._line()

    def command(self, cmd: str) -> bool:
        return self.request(cmd) == "OK"

    def get_state(self, key: str) -> Optional[str]:
        r = self.request("state " + key)
        return None if r.startswith("ERR") else r

    def set_state(self, key: str, value: str) -> bool:
        return self.request("set %s %s" % (key, value)) == "OK"

    def poll(self):
        r = self.request("poll")
        if r == "NONE":
            return None
        if r.startswith("EVENT "):
            parts = r[6:].split(" ", 2)
            return (int(parts[0]), float(parts[1]), parts[2] if len(parts) > 2 else "")
        return None

    def close(self) -> None:
        try:
            self._s.close()
        except Exception:
            pass

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()
        return False


def _cli() -> int:
    """命令行：python3 mnp_control.py seek 30 | volume 80 | poll"""
    if len(sys.argv) < 2:
        print(__doc__)
        return 1
    ctl = MnpControl()
    cmd = " ".join(sys.argv[1:])
    if cmd == "poll":
        while True:
            ev = ctl.poll()
            if not ev:
                break
            print("event=%s arg=%.3f str=%s" % (EVENT_NAMES.get(ev[0], ev[0]), ev[1], ev[2]))
        return 0
    ok = ctl.command(cmd)
    print("command %r -> %s" % (cmd, "OK" if ok else "REJECTED"))
    return 0 if ok else 2


if __name__ == "__main__":
    sys.exit(_cli())
