#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""mnp_sdk.py — libmnp 的 ctypes 绑定（libmpv 风格，最小集）

用法（宿主自己提供 GL 3.3 Core 上下文）：

    from mnp_sdk import MnpSDK
    api = MnpSDK(r"...\\libmnp-1")        # 目录或 DLL 路径
    api.start("http://example/stream.m3u8")
    # 每帧（必须在持有 GL 上下文的线程）：
    rc = api.render(0, width, height)      # 1=画了 2=同帧 -3=无上下文
    swap_buffers(); api.report_swap()
    api.pause(); api.seek(30.0); print(api.state("pos"))
    api.stop()

与 mpv 的对应关系：
    mnp_client_api_version()   ~ mpv_client_api_version()
    mnp_render_gl_start_url()  ~ mpv_command("loadfile")
    mnp_render_gl_stop()       ~ mpv_command("stop")
    mnp_render_gl_render_frame ~ mpv_render_context_render
    mnp_player_*               ~ mpv_set_property / get_property
    mnp_player_poll_event()    ~ mpv_wait_event

注意：换台 = stop() + start()（内核单 URL 边界）；渲染必须在 GL 线程。
"""
import ctypes
import os
import sys

MNP_CLIENT_API_MAJOR = 1
MNP_CLIENT_API_MINOR = 0


class MnpPlayerState(ctypes.Structure):
    _fields_ = [
        ("abi_version", ctypes.c_int),
        ("position", ctypes.c_double),
        ("duration", ctypes.c_double),
        ("paused", ctypes.c_int),
        ("eof", ctypes.c_int),
        ("volume", ctypes.c_int),
        ("speed", ctypes.c_double),
        ("width", ctypes.c_int),
        ("height", ctypes.c_int),
        ("audio_device", ctypes.c_char * 128),
        ("error", ctypes.c_char * 256),
    ]


class MnpRenderSinkCaps(ctypes.Structure):
    _fields_ = [
        ("abi_version", ctypes.c_int),
        ("kind", ctypes.c_int),
        ("flags", ctypes.c_int),
        ("active_flags", ctypes.c_int),
        ("renderer", ctypes.c_char * 128),
        ("vendor", ctypes.c_char * 128),
    ]


def _sdk_lib_candidates(root, platform=sys.platform):
    """按平台列出 libmnp 共享库候选（相对仓库根 root）。

    兼容 build-win/sdk（Visual Studio 多配置生成器）、build/sdk（Linux 单配置）
    以及 dist/sdk 交付目录；也可用环境变量 MNP_SDK_LIB 指定目录或文件路径。
    """
    if platform.startswith("win"):
        rels = (
            os.path.join("build-win", "sdk", "libmnp-1", "libmnp-1.dll"),
            os.path.join("build-win", "sdk", "Release", "libmnp-1.dll"),
            os.path.join("build-win", "sdk", "libmnp-1.dll"),
            os.path.join("build-win", "dist", "sdk", "libmnp-1.dll"),
            os.path.join("build-win", "sdk", "libmnp-1", "Release", "libmnp-1.dll"),
            os.path.join("build", "sdk", "libmnp-1", "libmnp-1.dll"),
            os.path.join("build", "sdk", "Release", "libmnp-1.dll"),
            os.path.join("build", "sdk", "libmnp-1.dll"),
            os.path.join("build", "dist", "sdk", "libmnp-1.dll"),
        )
    else:
        rels = (
            os.path.join("build", "sdk", "libmnp-1", "libmnp.so"),
            os.path.join("build", "sdk", "libmnp.so"),
            os.path.join("build", "dist", "sdk", "libmnp.so"),
            os.path.join("build", "libmnp.so"),
            os.path.join("build", "sdk", "libmnp-1", "libmnp-1.so"),
            os.path.join("build-win", "sdk", "libmnp-1", "libmnp.so"),
            os.path.join("build-win", "sdk", "libmnp.so"),
        )
    return [os.path.join(root, rel) for rel in rels]


def _default_lib_path():
    env = os.environ.get("MNP_SDK_LIB")
    if env:
        return env
    here = os.path.dirname(os.path.abspath(__file__))
    root = os.path.dirname(here)
    for cand in _sdk_lib_candidates(root):
        if os.path.exists(cand):
            return cand
    return None


class MnpSDK:
    def __init__(self, lib_path=None):
        if lib_path is None:
            lib_path = _default_lib_path()
            if not lib_path:
                raise FileNotFoundError(
                    "libmnp not found; build libmnp/sdk or set MNP_SDK_LIB")
        else:
            lib_path = os.path.expanduser(lib_path)
        self._dll_dir_handles = []
        if os.path.isdir(lib_path):
            d = os.path.abspath(lib_path)
            if os.name == "nt":
                self._dll_dir_handles.append(os.add_dll_directory(d))
                lib_path = os.path.join(d, "libmnp-1.dll" if os.name == "nt" else "libmnp.so")
            else:
                lib_path = os.path.join(d, "libmnp.so")
        elif os.name == "nt":
            self._dll_dir_handles.append(
                os.add_dll_directory(os.path.dirname(os.path.abspath(lib_path))))
        self.lib = ctypes.CDLL(lib_path)
        self._bind()
        runtime = self.lib.mnp_client_api_version()
        if (runtime >> 16) != MNP_CLIENT_API_MAJOR or (runtime & 0xFFFF) < MNP_CLIENT_API_MINOR:
            raise RuntimeError("libmnp ABI mismatch: runtime 0x%08x, built %d.%d"
                               % (runtime, MNP_CLIENT_API_MAJOR, MNP_CLIENT_API_MINOR))
        self.player = self.lib.mnp_player_default()

    def _bind(self):
        L = self.lib
        L.mnp_client_api_version.restype = ctypes.c_int
        L.mnp_player_version.restype = ctypes.c_int
        L.mnp_render_version.restype = ctypes.c_int
        L.mnp_media_version.restype = ctypes.c_int
        L.mnp_player_default.restype = ctypes.c_void_p
        for fn in ("mnp_render_gl_start_url", "mnp_render_gl_stop",
                   "mnp_render_gl_render_frame", "mnp_render_gl_running",
                   "mnp_render_gl_forget_context", "mnp_render_gl_query_sink_caps",
                   "mnp_render_query_state",
                   "mnp_render_query_diag", "mnp_render_export_diag",
                   "mnp_player_play", "mnp_player_pause", "mnp_player_toggle",
                   "mnp_player_seek", "mnp_player_seek_by",
                   "mnp_player_set_volume", "mnp_player_set_speed",
                   "mnp_player_toggle_subtitle", "mnp_player_next_audio_track",
                   "mnp_player_next_subtitle_track", "mnp_player_ab_loop",
                   "mnp_player_frame_step", "mnp_player_set_audio_device",
                   "mnp_player_next_audio_device", "mnp_player_command",
                   "mnp_player_quit", "mnp_player_screenshot"):
            getattr(L, fn).restype = ctypes.c_int
        L.mnp_render_gl_report_swap.restype = None
        L.mnp_render_gl_report_swap.argtypes = []
        L.mnp_render_gl_query_sink_caps.argtypes = [ctypes.POINTER(MnpRenderSinkCaps)]
        L.mnp_player_command.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        L.mnp_player_set_audio_device.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
        L.mnp_render_gl_start_url.argtypes = [ctypes.c_char_p]
        L.mnp_render_gl_stop.argtypes = []
        L.mnp_render_gl_render_frame.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int]
        L.mnp_render_gl_running.argtypes = []
        L.mnp_render_gl_forget_context.argtypes = []
        L.mnp_render_query_state.argtypes = [ctypes.c_char_p, ctypes.c_char_p, ctypes.c_int]
        L.mnp_render_query_state.restype = ctypes.c_int
        L.mnp_render_query_diag.argtypes = [ctypes.c_char_p, ctypes.c_int]
        L.mnp_render_query_diag.restype = ctypes.c_int
        L.mnp_render_export_diag.argtypes = [ctypes.c_char_p]
        L.mnp_render_export_diag.restype = ctypes.c_int
        for fn in ("mnp_player_seek", "mnp_player_seek_by", "mnp_player_set_speed"):
            getattr(L, fn).argtypes = [ctypes.c_void_p, ctypes.c_double]
        L.mnp_player_set_volume.argtypes = [ctypes.c_void_p, ctypes.c_int]
        for fn in ("mnp_player_play", "mnp_player_pause", "mnp_player_toggle",
                   "mnp_player_quit", "mnp_player_screenshot",
                   "mnp_player_toggle_subtitle", "mnp_player_next_audio_track",
                   "mnp_player_next_subtitle_track", "mnp_player_ab_loop",
                   "mnp_player_frame_step", "mnp_player_next_audio_device"):
            getattr(L, fn).argtypes = [ctypes.c_void_p]
        L.mnp_player_get_state.argtypes = [ctypes.c_void_p, ctypes.POINTER(MnpPlayerState)]
        L.mnp_player_poll_event.argtypes = [
            ctypes.c_void_p, ctypes.POINTER(ctypes.c_int),
            ctypes.POINTER(ctypes.c_double), ctypes.c_char_p, ctypes.c_size_t]

    # ---- 渲染（宿主 GL 线程调用） ----
    def start(self, url):
        return self.lib.mnp_render_gl_start_url(url.encode("utf-8"))

    def stop(self):
        return self.lib.mnp_render_gl_stop()

    def render(self, fbo, width, height):
        return self.lib.mnp_render_gl_render_frame(fbo, width, height)

    def report_swap(self):
        self.lib.mnp_render_gl_report_swap()
        return 0

    def query_sink_caps(self):
        caps = MnpRenderSinkCaps()
        caps.abi_version = 3
        rc = self.lib.mnp_render_gl_query_sink_caps(ctypes.byref(caps))
        return caps if rc == 0 else None

    def running(self):
        return self.lib.mnp_render_gl_running() == 1

    def forget_context(self):
        return self.lib.mnp_render_gl_forget_context()

    # ---- 状态 / 控制 ----
    def state(self, key):
        # 1024 字节：除基础状态外需容纳 metrics_json 单行 JSON（留足余量）
        buf = ctypes.create_string_buffer(1024)
        # 返回写入长度（>0 成功；0=未知键/无引擎/缓冲不足）
        n = self.lib.mnp_render_query_state(key.encode(), buf, len(buf))
        if n <= 0:
            return None
        return buf.value.decode("utf-8", "replace")

    def diag_report(self):
        # 脱敏单行诊断 JSON（schema=1，含指标/后端/stall_cause）；无引擎返回 None。
        buf = ctypes.create_string_buffer(2048)
        n = self.lib.mnp_render_query_diag(buf, len(buf))
        if n <= 0:
            return None
        return buf.value.decode("utf-8", "replace")

    def export_diag(self, path=None):
        # 原子写脱敏诊断报告；path=None 写当前目录 diag_report_<时间戳>.json。
        target = path.encode("utf-8") if path else b""
        return self.lib.mnp_render_export_diag(target) == 0

    def get_state(self):
        st = MnpPlayerState()
        st.abi_version = 1
        rc = self.lib.mnp_player_get_state(self.player, ctypes.byref(st))
        return st if rc == 0 else None

    def pause(self):
        return self.lib.mnp_player_pause(self.player)

    def play(self):
        return self.lib.mnp_player_play(self.player)

    def toggle(self):
        return self.lib.mnp_player_toggle(self.player)

    def seek(self, seconds):
        return self.lib.mnp_player_seek(self.player, float(seconds))

    def seek_by(self, delta):
        return self.lib.mnp_player_seek_by(self.player, float(delta))

    def set_volume(self, v):
        return self.lib.mnp_player_set_volume(self.player, int(v))

    def set_speed(self, v):
        return self.lib.mnp_player_set_speed(self.player, float(v))

    def toggle_subtitle(self):
        return self.lib.mnp_player_toggle_subtitle(self.player)

    def next_audio_track(self):
        return self.lib.mnp_player_next_audio_track(self.player)

    def next_subtitle_track(self):
        return self.lib.mnp_player_next_subtitle_track(self.player)

    def ab_loop(self):
        return self.lib.mnp_player_ab_loop(self.player)

    def frame_step(self):
        return self.lib.mnp_player_frame_step(self.player)

    def set_audio_device(self, name):
        return self.lib.mnp_player_set_audio_device(
            self.player, name.encode("utf-8") if name else b"")

    def next_audio_device(self):
        return self.lib.mnp_player_next_audio_device(self.player)

    def command(self, cmd):
        return self.lib.mnp_player_command(self.player, cmd.encode("utf-8"))

    def screenshot(self):
        return self.lib.mnp_player_screenshot(self.player)

    def quit(self):
        return self.lib.mnp_player_quit(self.player)

    def poll_event(self):
        ev, arg = ctypes.c_int(0), ctypes.c_double(0.0)
        buf = ctypes.create_string_buffer(256)
        rc = self.lib.mnp_player_poll_event(self.player, ctypes.byref(ev),
                                            ctypes.byref(arg), buf, len(buf))
        if rc != 1:
            return None
        return ev.value, arg.value, buf.value.decode("utf-8", "replace")


if __name__ == "__main__":
    api = MnpSDK(sys.argv[1] if len(sys.argv) > 1 else None)
    print("client_api = %d.%d, player=%d render=%d media=%d"
          % (MNP_CLIENT_API_MAJOR, MNP_CLIENT_API_MINOR,
             api.lib.mnp_player_version(), api.lib.mnp_render_version(),
             api.lib.mnp_media_version()))
    print("state:", api.get_state())
