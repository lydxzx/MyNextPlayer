#include "pipeline/diag_ring.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

#include "core/config/mnp_env.h"
#include "util/detached_thread.h"
#include "util/log.h"
#include "util/mnp_home.h"

// mnp_time.h 在 MSVC 下由 /FI 强制包含；Linux 直接可用 clock_gettime。
#include <time.h>

namespace jishi {
namespace pipeline {
namespace diag {

namespace {

constexpr int kCap = 8192;
constexpr int kDumpCooldownMs = 15000;

struct Entry {
    int64_t t_ms;
    int code;
    int i1;
    int i2;
    double d1;
    double d2;
    double d3;
};

std::mutex g_mu;
Entry g_ring[kCap];
int g_head = 0;
int g_count = 0;
char g_build_head[24] = "unknown";

std::atomic<bool> g_started{false};
std::atomic<bool> g_active{false};     // 当前是否有播放会话在跑（load 间隙=false）
std::atomic<bool> g_paused{false};
std::atomic<bool> g_gate_armed{false};
std::atomic<int64_t> g_last_present_ms{0};
std::atomic<int64_t> g_last_audio_ms{0};
std::atomic<int> g_valid{0};
std::atomic<int> g_running{0};
std::atomic<int> g_devlost{0};
std::atomic<int> g_underrun{0};
std::atomic<double> g_aclock{0.0};
std::atomic<double> g_anchor{0.0};
std::atomic<double> g_pcm_bytes{0.0};
std::atomic<int64_t> g_last_dump_ms{0};

int64_t now_ms() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

std::string diag_dir() {
    if (const char* p = mnp_env("MNP_DIAG_DIR")) {
        if (*p) return p;
    }
    // 与 docs/BUILD.md §5 的日志位置同一口径：发布机不一定有开发盘，
    // 不能写死盘符（旧实现 D:\MyNextPlayer\log 在用户机上不存在 ⇒ 取证静默失效）。
#ifdef _WIN32
    const char* base = mnp_env("LOCALAPPDATA");
    if (!base || !*base) base = mnp_env("APPDATA");
    if (base && *base) return std::string(base) + "\\MyNextPlayer\\logs";
#else
    const char* base = mnp_env("XDG_STATE_HOME");
    if (base && *base) return std::string(base) + "/MyNextPlayer/logs";
    const std::string home = jishi::util::homeDir();
    if (!home.empty()) return home + "/.local/state/MyNextPlayer/logs";
#endif
    return "logs";   // 最后兜底：当前目录（仍然不写死盘符）
}

const char* code_name(int code) {
    switch (code) {
        case kSeekReq: return "seek_req";
        case kSeekLanding: return "seek_landing";
        case kPresent: return "present";
        case kAudioSample: return "audio_sample";
        case kGateArm: return "gate_arm";
        case kGateRelease: return "gate_release";
        case kGateDiscard: return "gate_discard";
        case kAudioStart: return "audio_start";
        case kAudioStop: return "audio_stop";
        case kAudioFlush: return "audio_flush";
        case kDeviceLost: return "device_lost";
        case kDeviceRebuild: return "device_rebuild";
        case kVideoDropped: return "video_dropped";
        default: return "other";
    }
}

const char* verdict_of(const char* reason) {
    if (strcmp(reason, "video_stall") == 0) {
        // 视频停摆时按"另一侧断在哪一环"给判词，而不是笼统 both_stalled
        if (g_devlost.load()) {
            return "video_no_data+audio_output_dead（视频没数据；音频设备失效）";
        }
        // 【切台音频取证】PCM 回调持续 0 字节：这是音频"供数断"，不是
        // "音频在走"。旧判词把它归到 video_no_data，掩盖了真正起点。
        if (g_underrun.load() && g_pcm_bytes.load() <= 0.0) {
            return "video_no_data+audio_underrun_zero（视频没数据；音频回调 0 字节=PCM 供数断）";
        }
        if (g_pcm_bytes.load() <= 0.0 && !g_valid.load()) {
            return "both_no_data（音视频都没数据）";
        }
        if (g_gate_armed.load()) {
            return "video_no_data+audio_gate_stuck（视频没数据；PCM 有数据但门控未放行）";
        }
        if (!g_running.load()) {
            return "video_no_data+audio_output_dead（视频没数据；音频输出未运行）";
        }
        if (!g_valid.load()) {
            return "video_no_data+audio_clock_invalid（视频没数据；音频钟无效=没出声）";
        }
        return "video_no_data（音频在走，视频没数据/没上屏）";
    }
    if (g_devlost.load()) return "audio_output_dead（音频设备失效）";
    if (g_pcm_bytes.load() <= 0.0) return "audio_no_data（PCM 环空）";
    if (g_gate_armed.load()) return "audio_gate_stuck（门控一直未放行）";
    if (!g_running.load()) return "audio_output_dead（音频输出未运行）";
    return "audio_output_starved（有数据但输出未推进）";
}

void watchdog_loop() {
    for (;;) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        if (g_paused.load()) continue;
        // 切台 load 间隙没有会话：不是停摆，也不该拿上一场的 last_present
        // 继续计数（网络打开 2~5s 会被误报 video_stall 并落盘）。
        if (!g_active.load()) continue;
        const int64_t t = now_ms();
        const int64_t lp = g_last_present_ms.load();
        const int64_t la = g_last_audio_ms.load();
        if (lp > 0 && t - lp > 2000) dump_now("video_stall");
        if (la > 0 && t - la > 2000) dump_now("audio_stall");
    }
}

void ensure_started() {
    bool expected = false;
    if (g_started.compare_exchange_strong(expected, true)) {
        jishi::util::DetachedThread::spawn(watchdog_loop);
    }
}

}  // namespace

void set_build_head(const char* head) {
    if (!head || !*head) return;
    std::lock_guard<std::mutex> lk(g_mu);
    snprintf(g_build_head, sizeof(g_build_head), "%s", head);
}

const char* build_head() {
    std::lock_guard<std::mutex> lk(g_mu);
    return g_build_head;
}

void record(int code, int i1, int i2, double d1, double d2, double d3) {
    ensure_started();
    Entry e{now_ms(), code, i1, i2, d1, d2, d3};
    std::lock_guard<std::mutex> lk(g_mu);
    g_ring[g_head] = e;
    g_head = (g_head + 1) % kCap;
    if (g_count < kCap) ++g_count;
}

void set_paused(bool paused) {
    g_paused.store(paused);
}

void set_session_active(bool active) {
    if (active) {
        // 新会话起点：上一场的 present/audio 时间戳不得作为本次停摆基准。
        const int64_t now = now_ms();
        g_last_present_ms.store(now);
        g_last_audio_ms.store(now);
    }
    g_active.store(active);
}

void set_gate_armed(bool armed) {
    g_gate_armed.store(armed);
}

void note_present(double pts, double clock, int renders, int backlog, int qdepth) {
    g_last_present_ms.store(now_ms());
    record(kPresent, renders, backlog, pts, clock, (double)qdepth);
}

void note_audio(bool valid, bool running, bool dev_lost,
                double clock, double anchor, double pcm_bytes,
                bool underrun) {
    g_last_audio_ms.store(now_ms());
    g_valid.store(valid ? 1 : 0);
    g_running.store(running ? 1 : 0);
    g_devlost.store(dev_lost ? 1 : 0);
    g_underrun.store(underrun ? 1 : 0);
    g_aclock.store(clock);
    g_anchor.store(anchor);
    g_pcm_bytes.store(pcm_bytes);
    record(kAudioSample, (valid ? 1 : 0) | (running ? 2 : 0) | (dev_lost ? 4 : 0),
           0, clock, anchor, pcm_bytes);
}

void note_audio_fill(bool valid, bool running, bool dev_lost,
                     double clock, double anchor, double pcm_bytes,
                     bool underrun, bool pcm_progress) {
    // 只有真实 PCM 才推进"音频还在走"的心跳；补零静音不是内容进展。
    if (pcm_progress) g_last_audio_ms.store(now_ms());
    g_valid.store(valid ? 1 : 0);
    g_running.store(running ? 1 : 0);
    g_devlost.store(dev_lost ? 1 : 0);
    g_underrun.store(underrun ? 1 : 0);
    g_aclock.store(clock);
    g_anchor.store(anchor);
    g_pcm_bytes.store(pcm_bytes);
    // 回调 47 次/秒，环形缓冲只为停摆取证：250ms 记一条足够。
    static std::atomic<int64_t> last_rec_ms{0};
    const int64_t t = now_ms();
    const int64_t prev = last_rec_ms.load(std::memory_order_relaxed);
    if (t - prev >= 250) {
        last_rec_ms.store(t, std::memory_order_relaxed);
        record(kAudioSample,
               (valid ? 1 : 0) | (running ? 2 : 0) | (dev_lost ? 4 : 0) |
                   (underrun ? 8 : 0),
               0, clock, anchor, pcm_bytes);
    }
}

void dump_now(const char* reason) {
    ensure_started();
    const int64_t t = now_ms();
    const int64_t last = g_last_dump_ms.load();
    if (last > 0 && t - last < kDumpCooldownMs) return;
    g_last_dump_ms.store(t);

    std::string dir = diag_dir();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec) {
        // 取证目录建不出来必须说出来：静默失败会让"没有 dump"被误读成"没停摆"。
        MNP_LOGW_ERR("Diag", "dump.dir.unavailable path=%s reason=%s",
                     dir.c_str(), ec.message().c_str());
        return;
    }

    char stamp[32];
    std::time_t tt = std::time(nullptr);
    std::tm tmv;
#ifdef _WIN32
    localtime_s(&tmv, &tt);
#else
    localtime_r(&tt, &tmv);
#endif
    std::strftime(stamp, sizeof(stamp), "%Y%m%d_%H%M%S", &tmv);

    char path[512];
    snprintf(path, sizeof(path), "%s/diag_%s_%s.log", dir.c_str(), stamp,
             g_build_head);
    FILE* f = fopen(path, "w");
    if (!f) {
        MNP_LOGE_ERR("Diag", "dump.failed path=%s", path);
        return;
    }
    Entry copy[kCap];
    int count = 0;
    int head = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        count = g_count;
        head = g_head;
        if (count > 0) {
            const int start = (head - count + kCap) % kCap;
            for (int i = 0; i < count; ++i) copy[i] = g_ring[(start + i) % kCap];
        }
    }
    fprintf(f, "head=%s\n", g_build_head);
    fprintf(f, "reason=%s\n", reason);
    fprintf(f, "verdict=%s\n", verdict_of(reason));
    fprintf(f, "state paused=%d gate_armed=%d valid=%d running=%d dev_lost=%d "
               "underrun=%d aclock=%.3f anchor=%.3f pcm_bytes=%.0f\n",
            g_paused.load(), g_gate_armed.load(), g_valid.load(), g_running.load(),
            g_devlost.load(), g_underrun.load(), g_aclock.load(), g_anchor.load(),
            g_pcm_bytes.load());
    fprintf(f, "\n# t_ms  event  i1 i2 d1 d2 d3 (最近 60s)\n");
    const int64_t t0 = (count > 0) ? copy[0].t_ms : t;
    for (int i = 0; i < count; ++i) {
        if (copy[i].t_ms + 60000 < t) continue;
        fprintf(f, "%8lld %-14s %d %d %.3f %.3f %.3f\n",
                (long long)(copy[i].t_ms - t0), code_name(copy[i].code),
                copy[i].i1, copy[i].i2, copy[i].d1, copy[i].d2, copy[i].d3);
    }
    fclose(f);
    MNP_LOGW_ERR("Diag", "dump.written reason=%s path=%s verdict=%s", reason, path,
                 verdict_of(reason));
}

}  // namespace diag
}  // namespace pipeline
}  // namespace jishi
