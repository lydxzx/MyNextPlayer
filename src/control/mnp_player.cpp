// =====================================================================
// 【内核 API v1】mnp_player：类型化门面 → CommandBus/mnp_ctl_*。
//
// 为什么先做门面而不是重写控制器：播放语义已经在 PlayerController/
// AsyncPipeline 里（含片尾 keep-open、seek 门控、播放列表请求等），
// 前端缺的是一份**语言无关、参数有类型、错误码明确**的入口。本文件
// 不持状态、不建线程，只负责参数校验/格式化/转发，保证任何绑定
// （ctypes/C#/Rust/...）看到的行为与内核完全一致。
// =====================================================================
#include "control/mnp_player.h"

#include "control/mnp_control.h"
#include "control/mnp_control_internal.h"
#include "mnp/version.h"

#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

MnpControl* ctl_of(MnpPlayer* p) {
    return reinterpret_cast<MnpControl*>(p);
}

int submit(MnpPlayer* p, const char* fmt, ...) {
    if (!p || !fmt) {
        return MNP_PLAYER_ERR_INVALID;
    }
    char cmd[4096];
    va_list ap;
    va_start(ap, fmt);
    const int n = std::vsnprintf(cmd, sizeof(cmd), fmt, ap);
    va_end(ap);
    if (n < 0 || static_cast<size_t>(n) >= sizeof(cmd)) {
        return MNP_PLAYER_ERR_INVALID;
    }
    return mnp_ctl_command(ctl_of(p), cmd);
}

}  // namespace

extern "C" {

MnpPlayer* mnp_player_default(void) {
    return reinterpret_cast<MnpPlayer*>(mnp_ctl_default());
}

int mnp_player_version(void) {
    return MNP_PLAYER_ABI_VERSION;
}

int mnp_player_command(MnpPlayer* p, const char* command) {
    if (!p || !command || command[0] == '\0') {
        return MNP_PLAYER_ERR_INVALID;
    }
    return mnp_ctl_command(ctl_of(p), command);
}

int mnp_player_play(MnpPlayer* p) { return submit(p, "play"); }
int mnp_player_pause(MnpPlayer* p) { return submit(p, "pause"); }
int mnp_player_toggle(MnpPlayer* p) { return submit(p, "toggle"); }

int mnp_player_seek(MnpPlayer* p, double seconds) {
    if (!p || !std::isfinite(seconds) || seconds < 0.0) {
        return MNP_PLAYER_ERR_INVALID;
    }
    return submit(p, "seek %.3f", seconds);
}

int mnp_player_seek_by(MnpPlayer* p, double delta) {
    if (!p || !std::isfinite(delta)) {
        return MNP_PLAYER_ERR_INVALID;
    }
    return submit(p, "seek_by %.3f", delta);
}

int mnp_player_set_volume(MnpPlayer* p, int volume) {
    if (!p || volume < 0 || volume > 150) {
        return MNP_PLAYER_ERR_REJECTED;
    }
    return submit(p, "volume %d", volume);
}

int mnp_player_set_speed(MnpPlayer* p, double speed) {
    if (!p || !std::isfinite(speed) || speed < 0.25 || speed > 4.0) {
        return MNP_PLAYER_ERR_REJECTED;
    }
    return submit(p, "speed %.3f", speed);
}

int mnp_player_toggle_subtitle(MnpPlayer* p) { return submit(p, "sub_toggle"); }
int mnp_player_next_subtitle_track(MnpPlayer* p) { return submit(p, "sub_track"); }
int mnp_player_next_audio_track(MnpPlayer* p) { return submit(p, "audio_track"); }
int mnp_player_set_subtitle_track(MnpPlayer* p, int index) {
    if (!p || index < -1 || index > 10000) return MNP_PLAYER_ERR_REJECTED;
    return submit(p, "sub_track_set %d", index);
}
int mnp_player_set_audio_track(MnpPlayer* p, int index) {
    if (!p || index < 0 || index > 10000) return MNP_PLAYER_ERR_REJECTED;
    return submit(p, "audio_track_set %d", index);
}
int mnp_player_set_audio_delay(MnpPlayer* p, double seconds) {
    if (!p || !std::isfinite(seconds) || seconds < -10.0 || seconds > 10.0) {
        return MNP_PLAYER_ERR_REJECTED;
    }
    return submit(p, "audio_delay %.3f", seconds);
}
int mnp_player_adjust_audio_delay(MnpPlayer* p, double delta) {
    if (!p || !std::isfinite(delta) || delta < -10.0 || delta > 10.0) {
        return MNP_PLAYER_ERR_REJECTED;
    }
    return submit(p, "audio_delay_by %.3f", delta);
}
int mnp_player_ab_loop(MnpPlayer* p) { return submit(p, "ab_loop"); }
int mnp_player_frame_step(MnpPlayer* p) { return submit(p, "frame_step"); }
int mnp_player_screenshot(MnpPlayer* p) { return submit(p, "screenshot"); }
int mnp_player_screenshot_ex(MnpPlayer* p, const char* format, int include_overlays) {
    if (!p || !format || !*format) return MNP_PLAYER_ERR_INVALID;
    const std::string f(format);
    if (f != "ppm" && f != "png" && f != "jpg" && f != "jpeg") {
        return MNP_PLAYER_ERR_REJECTED;
    }
    return submit(p, "screenshot %s %s", f.c_str(),
                  include_overlays ? "window" : "video");
}
int mnp_player_next_audio_device(MnpPlayer* p) {
    return submit(p, "audio_device_next");
}

int mnp_player_set_audio_device(MnpPlayer* p, const char* name) {
    if (!p || !name) {
        return MNP_PLAYER_ERR_INVALID;
    }
    if (name[0] == '\0') {
        return submit(p, "audio_device_default");
    }
    return submit(p, "audio_device %s", name);
}

int mnp_player_quit(MnpPlayer* p) { return submit(p, "quit"); }

int mnp_player_get_state(MnpPlayer* p, MnpPlayerState* out) {
    if (!p || !out) {
        return MNP_PLAYER_ERR_INVALID;
    }
    try {
        std::memset(out, 0, sizeof(*out));
        out->abi_version = MNP_PLAYER_ABI_VERSION;
        // 批量一次读取：保持原键序（重入 provider 在 pos 处清除时行为不变），
        // 快照 map 部分在同一把锁内取齐，避免 10 次独立 get_state 间被穿插改写。
        char b0[32], b1[64], b2[64], b3[64], b4[16], b5[16], b6[32], b7[32];
        char b8[sizeof(out->audio_device)], b9[sizeof(out->error)];
        const char* keys[] = {"volume", "speed", "pos", "dur", "paused", "eof",
                              "width", "height", "audio_device", "error"};
        char* bufs[] = {b0, b1, b2, b3, b4, b5, b6, b7, b8, b9};
        const size_t caps[] = {sizeof(b0), sizeof(b1), sizeof(b2), sizeof(b3),
                               sizeof(b4), sizeof(b5), sizeof(b6), sizeof(b7),
                               sizeof(b8), sizeof(b9)};
        jishi::control::readStateBatch(ctl_of(p), keys, bufs, caps, 10);

        auto num_or = [](const char* s, double def) -> double {
            return (s && s[0]) ? std::atof(s) : def;
        };
        out->volume = (int)num_or(b0, -1.0);
        out->speed = num_or(b1, -1.0);
        out->position = num_or(b2, 0.0);
        out->duration = num_or(b3, 0.0);
        out->paused = num_or(b4, 0.0) != 0.0 ? 1 : 0;
        out->eof = num_or(b5, 0.0) != 0.0 ? 1 : 0;
        out->width = (int)num_or(b6, 0.0);
        out->height = (int)num_or(b7, 0.0);
        // 对外口径与状态查询一致：位置不越过片长，且任何时长下都不为负。
        if (out->position < 0) out->position = 0;
        if (out->duration > 0 && out->position > out->duration) {
            out->position = out->duration;
        }
        std::snprintf(out->audio_device, sizeof(out->audio_device), "%s", b8);
        std::snprintf(out->error, sizeof(out->error), "%s", b9);
        return MNP_PLAYER_OK;
    } catch (...) {
        return MNP_PLAYER_ERR_INVALID;
    }
}

int mnp_player_poll_event(MnpPlayer* p, int* event, double* arg,
                          char* str_buf, size_t str_cap) {
    if (!p) {
        return MNP_PLAYER_ERR_INVALID;
    }
    return mnp_ctl_poll(ctl_of(p), event, arg, str_buf, str_cap);
}

// 客户端 API 版本：仿 mpv 的 mpv_client_api_version()。
// 调用方在启动时比对（MNP_CLIENT_API_COMPATIBLE），不要假设本地升级后旧
// 头文件仍然可用——major 相同才保证 ABI 兼容，minor 只增不改。
int mnp_client_api_version(void) {
    return MNP_CLIENT_API_VERSION;
}

}  // extern "C"
