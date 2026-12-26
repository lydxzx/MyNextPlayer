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
#include "mnp/version.h"

#include <cstdarg>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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

bool get_key(MnpPlayer* p, const char* key, char* buf, size_t cap) {
    if (!p || !key || !buf || cap == 0) {
        return false;
    }
    buf[0] = '\0';
    return mnp_ctl_get_state(ctl_of(p), key, buf, cap) > 0;
}

double get_double(MnpPlayer* p, const char* key, double def) {
    char b[128];
    if (!get_key(p, key, b, sizeof(b))) {
        return def;
    }
    return std::atof(b);
}

int get_int(MnpPlayer* p, const char* key, int def) {
    char b[128];
    if (!get_key(p, key, b, sizeof(b))) {
        return def;
    }
    return std::atoi(b);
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
int mnp_player_ab_loop(MnpPlayer* p) { return submit(p, "ab_loop"); }
int mnp_player_frame_step(MnpPlayer* p) { return submit(p, "frame_step"); }
int mnp_player_screenshot(MnpPlayer* p) { return submit(p, "screenshot"); }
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
    std::memset(out, 0, sizeof(*out));
    out->abi_version = MNP_PLAYER_ABI_VERSION;
    out->volume = get_int(p, "volume", -1);
    out->speed = get_double(p, "speed", -1.0);
    out->position = get_double(p, "pos", 0.0);
    out->duration = get_double(p, "dur", 0.0);
    out->paused = get_int(p, "paused", 0) != 0;
    out->eof = get_int(p, "eof", 0) != 0;
    out->width = get_int(p, "width", 0);
    out->height = get_int(p, "height", 0);
    // 对外口径与状态查询一致：位置不越过片长，且任何时长下都不为负。
    if (out->position < 0) out->position = 0;
    if (out->duration > 0 && out->position > out->duration) {
        out->position = out->duration;
    }
    char dev[sizeof(out->audio_device)];
    if (get_key(p, "audio_device", dev, sizeof(dev))) {
        std::snprintf(out->audio_device, sizeof(out->audio_device), "%s", dev);
    }
    char err[sizeof(out->error)];
    if (get_key(p, "error", err, sizeof(err))) {
        std::snprintf(out->error, sizeof(out->error), "%s", err);
    }
    return MNP_PLAYER_OK;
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
