// 渲染节拍：vsync 栅格判定/排期计算/落地精度统计
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "core/config/mnp_env.h"
#include "pipeline/sync_diag.h"
#include "pipeline/vsync_pacer.h"
#include "util/log.h"
#include "video/out/present_sync.h"

#include <algorithm>
#include <chrono>
#include <cstdio>

namespace jishi { namespace pipeline {

// vsync 栅格可用性判定（MNP_VSYNC_PACE=0 关闭）。
// true = 可用（*vs_out 填栅格周期）；false = 退回按音频时钟睡。
bool AsyncPipeline::paceVsyncGrid(long long* vs_out) {
    // 【默认开，`MNP_VSYNC_PACE=0` 退回旧行为】判据（5 对同轮交替，两臂只差这几个 env）：
    //   30fps@60Hz 对照（理想＝每帧恰好 2 格）错位 27.1~38.4% ⇒ **0.00~0.86%**
    //   4K 23.976@60 同值游程≥2 43.6~53.4% ⇒ **3.4~6.5%**（理想 ≈1%，最长游程 2）
    //   A-V 呈现后残余 3/3 对全部变好（absmed −3.3/−6.7/−10.0ms，absP90 −10.7~−14.0）
    //   CPU/RSS/交付帧数 3 对配对量不出差别（bench/pace_cpu_ab.ps1）
    // 拿不到栅格的后端（GL 回退、Vulkan、Linux）自动退回原逻辑 ⇒ 默认开只在 D3D11 生效。
    static const bool pace_off = [] {
        const char* s = mnp_env("MNP_VSYNC_PACE");
        return s && s[0] == '0';
    }();
    if (pace_off) {
        static bool logged = false;
        if (!logged) {
            logged = true;
            MNP_LOGD_ERR("Sync", "pace.disabled fallback=audio_clock_sleep legacy=1 "
                                 "env=MNP_VSYNC_PACE=0");
        }
        return false;
    }
    const long long vs = (long long)renderer_.gpuVsyncNs();
    if (vs <= 0) {
        ++pace_n_grid_;
        if (!pace_no_grid_logged_) {
            pace_no_grid_logged_ = true;
            MNP_LOGD_ERR("Sync", "开关已开但栅格未知（vsync_ns=%lld：负=后端不提供这条能力，"
                                "0=这次没问到）⇒ 本会话退回按音频时钟睡", vs);
        }
        return false;
    }

    *vs_out = vs;
    return true;
}

// 按媒体/音频时间计算本帧的目标栅格到期时刻（含锚点重对齐与相位锁）。
// 返回 due（steady ns），*now_out 填计算时刻。
long long AsyncPipeline::paceComputeDue(double video_time, double audio_time,
                                        long long vs, long long* now_out) {
    const long long now = (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // 锚点映射的斜率：媒体按 display_tempo 倍速走时，1 秒墙上时间
    // 对应 tempo 秒媒体。tempo=1 时下面所有式子逐字节不变。
    const double tempo = (display_tempo_.load() > 0.0) ? display_tempo_.load() : 1.0;
    const uint64_t gen = seek_coord_.seek_gen_.load(std::memory_order_relaxed);
    if (pace_anchor_wall_ns_ == 0 || gen != pace_seek_gen_) {
        pace_seek_gen_ = gen;
        pace_anchor_wall_ns_ = now;
        pace_anchor_media_ = audio_time;
        pace_anchor_locked_ = false;
        MNP_LOGD_ERR("Sync", "锚点重对齐 vsync=%.3fms（%.4fHz）seek_gen=%llu",
                     vs / 1e6, 1e9 / (double)vs, (unsigned long long)gen);
    }
    // 锚点决定 target = anchor + n·vs 的相位；旧代码拿任意 now 作锚，
    // 每场的 submit→vblank 相位随机，AVDISP 静态水平随之差 ~12ms。这里改用最近的
    // 真实 vblank + 半格（mid-window）作锚；观察线程只在 MNP_PACE_PHASE_LOCK=1 时启动。
    static const bool pace_phase_lock = [] {
        const char* s = mnp_env("MNP_PACE_PHASE_LOCK");
        return !(s && s[0] == '0');   // 默认开；=0 回退任意 now 锚
    }();
    if (pace_phase_lock && !pace_anchor_locked_) {
        static int lock_tries = 0;
        ++lock_tries;
        const long long vb = mnp_present_sync_last_vblank_steady_ns();
        if (vb > 0 && now >= vb && now - vb < 2 * vs) {
            long long wall = vb + vs / 2;
            if (wall > now) wall -= vs;
            const long long back = now - wall;
            pace_anchor_wall_ns_ = wall;
            pace_anchor_media_ = audio_time - (double)back / 1e9 * tempo;
            pace_anchor_locked_ = true;
            MNP_LOGD_ERR("Sync", "anchor phase-locked to vblank (back=%.1fms)",
                         back / 1e6);
        } else if (lock_tries == 120) {
            MNP_LOGD_ERR("Sync", "phase lock unavailable (vb=%lld age=%.1fms)",
                         vb, (vb > 0) ? (double)(now - vb) / 1e6 : -1.0);
        }
    }
    // lead：醒来之后还要画 + swap，不给提前量的话目标格醒来后呈现必然落到**下一个**
    // vsync，整条序列恒晚一格（不抖，但白丢一格）。
    static const double lead_override_ms = [] {
        const char* s = mnp_env("MNP_VSYNC_PACE_LEAD_MS");
        return s ? atof(s) : -1.0;
    }();
    // 位置时钟是"耳朵正在听"的口径，比 delivered 晚一段缓冲；lead 必须相应缩短。
    // 实测（相位锁开、位置时钟开）：lead 20/16/12/8ms → AVDISP +15.2/+4.3/+0.8/−2.1ms；
    // 12ms 三场 +0.84/−0.84/+0.86，present_trace 14/0。回退 delivered 时仍用 1.2 格。
    const bool pos_clock = audio_output_.audioClockPositionMode();
    // 只有"位置时钟 + 相位锁已真正生效"才用 0.60 格；锁不上/seek 重锚瞬间回退 1.2 格。
    const bool sync_v2 = pos_clock && pace_phase_lock && pace_anchor_locked_;
    const long long lead_ns = lead_override_ms >= 0.0
        ? (long long)(lead_override_ms * 1e6)
        : (sync_v2 ? (vs * 3) / 5 : (vs * 6) / 5);
    // 按 0.01ms 桶 + 时钟/覆盖模式去重：旧版比较原始 ns，vsync 估计
    // 每帧微抖就会反复打印同一行（实测 10s 45 条，显示全是 10.00ms）。
    static long long last_lead_bucket = -1;
    static bool last_lead_pos = false;
    static bool last_lead_env = false;
    const long long lead_bucket = lead_ns / 10000;
    const bool lead_env = lead_override_ms >= 0.0;
    if (lead_bucket != last_lead_bucket || pos_clock != last_lead_pos ||
        lead_env != last_lead_env) {
        last_lead_bucket = lead_bucket;
        last_lead_pos = pos_clock;
        last_lead_env = lead_env;
        MNP_LOGD_ERR("Sync", "lead=%.2fms (%.2f vsync) clock=%s%s", lead_ns / 1e6,
                     (double)lead_ns / (double)vs, pos_clock ? "pos" : "delivered",
                     lead_env ? " env-override" : "");
    }
    long long due = pace_anchor_wall_ns_
                  + (long long)((video_time - pace_anchor_media_) * 1e9 / tempo) - lead_ns;
    // 按音频时钟，这一帧真正的墙上到期 = 现在 + diff（diff 是媒体秒 ⇒ 除以 tempo）
    const long long audio_due = now + (long long)((video_time - audio_time) * 1e9 / tempo);
    // 【锚点是一条"媒体↔墙上"的线性映射，它只在媒体以 1× 匀速走时成立】
    // 暂停（媒体停、墙上不停）、变速（媒体按倍速走）、seek（两侧一起跳）都会让它失真。
    // 失真的方向不确定：往未来偏会被下面那个 sleep>100ms 的守卫接住，往过去偏**不会**
    // （算出来 n 很小 ⇒ 睡 0 ⇒ 自由跑）。所以两侧一起查，超容差就地重锚。
    // 旧门限直接拿 map_err 与 100ms 比，可 map_err 里含着 lead（25ms）
    // ⇒ 实际允许锚点漂 ~75ms 而不失效。漂移 60~90ms 时 due 落到"过去"，paceFor
    // 算出的目标 ≤ now ⇒ 睡 0，画面最多早声 ~0.1s（2026-10-24：pre=+122ms 的帧
    // after 仍 +90ms）。改为判**扣掉 lead 的锚点误差**，容差 2 格（≈33ms）；
    // 超了就就地重锚并**按新锚点继续走栅格**——不能退回"按音频时钟睡"：
    // 那条路不减 lead，fallback 帧会晚一个 lead（实测交付率 100%→97.3%）。
    const long long anchor_err = (audio_due - due) - lead_ns;
    if (anchor_err > 2 * vs || anchor_err < -2 * vs) {
        if (!pace_remap_logged_) {
            pace_remap_logged_ = true;
            MNP_LOGD_ERR("Sync", "锚点映射偏离 %.0fms（容差 %.0fms）⇒ 就地重锚，按新锚点继续",
                    anchor_err / 1e6, 2 * vs / 1e6);
        }
        pace_anchor_wall_ns_ = now;
        pace_anchor_media_ = audio_time;
        ++pace_n_map_;
        due = now + (long long)((video_time - audio_time) * 1e9 / tempo) - lead_ns;
    }

    *now_out = now;
    return due;
}

// 落地精度统计（每 60 帧一行分位数，需 SYNCDBG）。
void AsyncPipeline::paceRecordMiss(long long target_ns, long long vs) {
    // 【归因用，别省】醒来晚了多久：目标格是算出来的，实际醒来受系统定时器粒度影响。
    // 剩下那两三成"滑一格"的帧可能是
    //   ① 醒来就晚了（定时器粒度 ⇒ 要换等待方式），也可能是
    //   ② 醒来准时、但画+swap 跨过了一格（⇒ 要加提前量 lead）。
    // 两种修法完全不同，所以先把 miss 打出来再决定，不凭猜调 lead。
    const long long woke = (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    // 【每帧都记，不能只打 %10】第一版只在 %10 那帧打 miss，拿到 n=11 个样本、
    // med=+1.2ms，看起来"落地很准"；而同一段的 hold 直方是 17% 停 1 格 + 17% 停 3 格
    // ⇒ 相位每 ~6 帧就翻一次边。两者不可能同时对 ⇒ 那 11 个样本根本不足以证明任何事。
    // 所以这里改成逐帧累计，每 60 帧出一行分位数：min/p50/p90/max 与"超过半格的次数"。
    if (pace_miss_n_ < kPaceHistCap) pace_miss_hist_[pace_miss_n_++] = woke - target_ns;
    if (g_sync_log_count % 60 == 0 && renderDiag().syncdbg && pace_miss_n_ > 10) {
        // 排序取分位数用**副本**：原数组要接着收下一批，不能被排乱
        long long tmp[kPaceHistCap];
        const int n = pace_miss_n_;
        for (int i = 0; i < n; ++i) tmp[i] = pace_miss_hist_[i];
        std::sort(tmp, tmp + n);
        int over = 0;
        const long long half = vs / 2;
        for (int i = 0; i < n; ++i) if (tmp[i] > half || tmp[i] < -half) ++over;
        MNP_LOGD_ERR("Sync", "落地精度 n=%d miss p50=%+.2fms p90=%+.2fms min=%+.2f max=%+.2f"
                        " 超半格=%d（%.1f%%）",
                n, tmp[n / 2] / 1e6, tmp[(9 * n) / 10] / 1e6, tmp[0] / 1e6,
                tmp[n - 1] / 1e6, over, 100.0 * over / n);
        pace_miss_n_ = 0;   // 每 60 帧一个窗口，看的是"当前"而不是累计历史
    }
}

}} // namespace jishi::pipeline
