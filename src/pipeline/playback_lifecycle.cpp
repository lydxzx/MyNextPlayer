// stop()/resumePlayback() 的资源收尾与恢复段（自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "core/config/mnp_env.h"
#include "core/config/config.h"
#include "util/log.h"

#include <cmath>
#include <ctime>
#include <iostream>

namespace jishi { namespace pipeline {

void AsyncPipeline::stopSessionRuntime() {
    // 停止可抛弃 IO worker（join：退出路径需回收资源）
    if (io_worker_active_) {
        io_worker_->stop();
        io_worker_active_ = false;
    }

    // 退出时持久化用户设置（音量/视图模式/倍速）
    // 测试/门禁进程禁止写用户配置：e2e 会切 2x/0.5x 验证功能，若落盘会把
    // 下一条真实播放带进 2x（MNP_NO_CONFIG_SAVE=1 由 ctest/回归脚本设置）。
    if (!mnp_env("MNP_NO_CONFIG_SAVE")) {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        cfg.setInt("volume", volume_);
        cfg.setInt("view_mode", renderer_.getViewMode());
        // 直播会话的有效速度被强制 1x；不能把它写回配置，否则用户给 VOD
        // 设的 2x 偏好会被一次直播退出抹掉。
        if (!is_live_stream_) {
            cfg.setDouble("speed", speed_);
        }
        if (cfg.save()) {
            MNP_LOGD_STREAM_OUT("Config", "config.saved path=" << cfg.getConfigPath());
        }
    }

    audio_output_.stop();
    if (audio_queue_) {
        audio_queue_->clear();
    }
    video_decoder_.flush();
    if (stall_watchdog_thread_.joinable()) stall_watchdog_thread_.join();
}

void AsyncPipeline::resetForLiveSmartSeek() {
        MNP_LOGI_STREAM_OUT("Seek", "=== SMART SEEK TRIGGERED ===");
        if (video_queue_) {
            video_queue_->clear();
        }
        video_decoder_.flush();
        // 【直播长暂停恢复音画对齐】视频侧清了队列与解码器还不够：音频侧的
        // 暂停前陈旧内容全链路残留——设备 cork 的旧采样、PCM 环里的旧块、
        // 音频包队列与解码器缓冲。恢复后设备先播陈旧内容（可闻位置落后画面
        // 数秒，内嵌字幕可证），渲染侧一次性 dropBefore 补不干净：包队列里的
        // 旧包恢复后仍在持续解码入队。对齐 seek flush 的音频清场（flushAll
        // 同款）：PCM 环世代化清空（任意线程安全）、包队列持锁清空并唤醒
        // pushBlocking、解码器 flush 请求化由音频线程消费；flushDevice 停设备
        // 并丢弃 cork 残留，下方 start() 全新起播。新音频包即直播沿新内容，
        // 与重同步后的关键帧画面同处新时间轴，配对偏移归零重新对齐。
        if (audio_queue_) {
            audio_queue_->clear();
        }
        if (audio_packet_queue_) {
            audio_packet_queue_->clear();
        }
        audio_flush_req_.store(true);
        audio_output_.flushDevice();
        demux_wall_origin_ms_.store(0, std::memory_order_relaxed);
        sync_pair_offset_.store(0.0, std::memory_order_relaxed);
        sync_pair_ms_.store(0, std::memory_order_relaxed);
        last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);
        first_video_pts_ = AV_NOPTS_VALUE;
        first_audio_pts_ = AV_NOPTS_VALUE;
        audio_output_.invalidateAudioClock();
        // 【音频时钟】新锚点从零起算：设备已播计数随音频锚点一并重置
        last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】换纪元不沿用旧读数
        // 【音画同步修复】直播流快进后 PTS 已跳变，重置音频锚点，
        // 让下一段音频帧重新建立锚点，视频按媒体时间重新对齐
        synchronizer_.resetAudioStartPts();
}

void AsyncPipeline::restoreAudioAfterResume() {
    // 暂停态 seek 后恢复：音频门控还挂着（首个视频帧尚未呈现），
    // 不能提前开设备——否则落点前的音频先播一段，门控释放时锚点/丢弃语义
    // 全部错位（实测连击 seek 后音频会跳到几十秒外）。
    if (audio_queue_ && !pause_.audio_start_gate_) {
        audio_output_.start();
        // 【暂停/恢复统一语义】只在本纪元未变时恢复冻结秒：seek/变速/换轨/
        // 重开都会递增 clock_epoch_ 并重锚时钟，旧冻结值不再有效（307 的
        // "暂停中 seek" 就靠这条守卫避免被拽回 seek 前位置）。
        // 【变速重锚】本纪元已变时也要在 start() 之后按 0 重锚：
        // setSpeed 是在"设备已停"的状态下取的锚点，而 IAudioClient::Start 后
        // 设备位置会先跳一段（实测 1.mkv 暂停+变速恢复首帧 +0.92s），停着取锚
        // 会把这段跳变算进"已播秒"⇒位置前跳、视频判落后再丢帧。start 后再锚，
        // 位置从 clock_offset_ 平滑起算。
        if (audio_output_.audioClockValid()) {
            const bool same_epoch = pause_.paused_audio_elapsed_valid_ &&
                                    clock_epoch_.load(std::memory_order_acquire) ==
                                        pause_.paused_clock_epoch_;
            // 【起播补偿】纪元已变（暂停中 seek/变速）时不能把设备钟 elapsed
            // 落成 0：媒体钟读 clock_offset_+elapsed，而 clock_offset_ 已锚到
            // 落点，锚点与落点之差必须补进 elapsed 基，否则 pos 回退一个 GOP。
            // 差值超出一个 GOP 视为旧纪元残留锚点，保持 0 由门控重新起播。
            double frozen = same_epoch ? pause_.paused_audio_elapsed_ : 0.0;
            if (!same_epoch && audio_output_.audioClockValid()) {
                const double elapsed = audio_output_.anchorPts() -
                    clock_offset_.load(std::memory_order_relaxed);
                if (elapsed > 0.0 && elapsed <= 5.0) frozen = elapsed;
            }
            audio_output_.resumeAudioClockAfterPause(frozen);
        }
    }
    // 音频钟无效（门控挂起/设备未起）时，视频同步回退墙钟。
    // 若继续沿用暂停期间的墙钟原点，整段暂停时长会被算成"播放已经过"，
    // 恢复首帧就判 video behind audio（现场 1.844s → 连丢 11 帧）。
    // 归零后由恢复后的第一次呈现重新锚定，暂停时间不再计入媒体钟。
    // 注意：这不是放宽门控——设备/门控时序完全不变，只是把"暂停这段墙钟"
    // 从视频同步的参考时间里剔除；音频钟有效时行为与原来一致。
    if (!audio_output_.audioClockValid()) {
        demux_wall_origin_ms_.store(0, std::memory_order_relaxed);
    }
}

AsyncPipeline::AudioReopenOutcome AsyncPipeline::reopenAudioDeviceInPlace() {
    AudioReopenOutcome r;
    const bool paused = pause_.paused_.load(std::memory_order_relaxed);
    const bool had_clock = audio_output_.audioClockValid();
    // 设备还开着且时钟有效时记录相对已播秒数（audioClockSeconds 口径，未乘倍速），
    // 重开成功后据此桥接锚点；resetDevice 后该值归 0，必须先取。
    const double rel_before = had_clock ? audio_output_.audioClockSeconds() : 0.0;
    const double pos_before = getCurrentTime();
    r.pos_s = pos_before;

    // 销毁旧后端并作废旧锚（resetDevice 内部 invalidateAudioClock + 清 pending）。
    audio_output_.resetDevice();

    if (paused) {
        // 暂停态设备本就不开：登记 pending 锚点使恢复时 start()->openDevice()
        // 后 audioClockValid() 为真，再由 restoreAudioAfterResume 用冻结秒数还原。
        // 不改 clock_offset_/paused_media_time_，也不递增 clock_epoch_。
        audio_output_.anchorAudioClock(pos_before);
        r.ok = true;
        r.deferred = true;
        return r;
    }

    if (pause_.audio_start_gate_.load(std::memory_order_relaxed)) {
        // 音频启动门控尚未放行（首帧未呈现/在途 seek）：只重建后端不越权开声，
        // 保持时钟无效，由正常门控放行路径重锚并启动设备。
        audio_output_.invalidateAudioClock();
        r.ok = true;
        r.deferred = true;
        return r;
    }

    audio_output_.start();
    if (!audio_output_.isOpen() || audio_output_.deviceLost()) {
        // 重开失败：不留半残时钟，交由上层退避续试。
        audio_output_.invalidateAudioClock();
        r.ok = false;
        return r;
    }

    if (had_clock) {
        // 关键不变量：clock_offset_ 与 first_video_pts_ 均未变，把设备钟相对秒数
        // 恢复到重开前的 rel_before ⇒ mediaClock() = audioClockSeconds()*speed*tempo
        // 连续 ⇒ sync_policy 的 video_time - mediaClock() 不突跳，进度条也不回退。
        audio_output_.resumeAudioClockAfterPause(rel_before);
        r.clock_bridged = true;
    } else {
        // 重开前时钟本就无效（如设备丢失期间墙钟回退）：不凭空造音频锚，
        // 保持时钟无效交给后续起播对齐/门控重锚，避免把旧相对秒数硬套到错位的 PCM 上。
        audio_output_.invalidateAudioClock();
    }

    // 停走守卫/上一帧采样读数复位：设备刚 start 处于起播瞬态，清掉守卫外推残留；
    // last_sync_audio_clock_ 置 -1 让下一帧跳过单拍 clock_step 判据。
    aclk_.guard_off.store(false, std::memory_order_relaxed);
    aclk_.last_rel.store(-1.0, std::memory_order_relaxed);
    aclk_.last_ms.store(0, std::memory_order_relaxed);
    aclk_.stalled.store(false, std::memory_order_relaxed);
    last_sync_audio_clock_ = -1.0;

    r.ok = true;
    return r;
}

void AsyncPipeline::resetResumeSampling() {
    // 【拖动静音】继续播放：恢复 PCM 增益（若连击窗仍在，交给 scrubAudioTick）
    endScrubMute("resume");
    pause_.paused_audio_elapsed_valid_ = false;
    // 恢复瞬间重新开始采样：暂停期间设备位置是冻的，若不在这里
    // 重置，`now - last_ms` 会含整段暂停时长 ⇒ 抢跑外推、画面/进度条前跳。
    aclk_.guard_off.store(false, std::memory_order_relaxed);
    aclk_.last_rel.store(-1.0, std::memory_order_relaxed);
    aclk_.last_ms.store(0, std::memory_order_relaxed);
    aclk_.stalled.store(false, std::memory_order_relaxed);
    // 音频锚点恢复之后再放开渲染线程，避免恢复瞬间用跳变后的时钟取帧。
    pause_.paused_ = false;
    // 门控武装计时从"恢复播放"这一拍重新起算：暂停期间不消费音频，
    // 若沿用暂停前的时间戳，恢复后看门狗会立刻抢跑、绕过等首帧呈现的语义。
    audio_gate_.arm_ms.store(0, std::memory_order_relaxed);
}

// 直播流拒绝非 1x 变速。true = 调用方直接返回。
bool AsyncPipeline::rejectLiveSpeedChange(double speed) {
    // 【直播边界】直播流的时间轴只到 live edge，没有可 2x 消耗的余量：
    // 强行变速会让音频先耗尽 PCM、时钟冻结，画面随后失步。速度命令在直播
    // 一律忽略（只允许 1x）；配置里的倍速保留给下一条 VOD。
    if (is_live_stream_ && std::fabs(speed - 1.0) > 1e-6) {
        static long long last_log_ms = 0;
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const long long now_ms =
            (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        if (now_ms - last_log_ms >= 30000) {
            MNP_LOGI_OUT("Pipeline",
                         "speed.ignored reason=live_stream requested=%.2f",
                         speed);
            last_log_ms = now_ms;
        }
        showOsd("直播流不支持倍速", 1500, 1);
        return true;
    }

    return false;
}

// 变速后的时钟/基线/队列重锚（保持绝对媒体位置连续）。
void AsyncPipeline::reanchorAfterSpeedChange(double abs_before) {
    // 重锚：变速后"媒体时间 = 墙钟 × speed"的关系改变，必须重置时钟与
    // 基线（不清空解码器，只丢未来帧，避免旧速率内容错位）
    if (video_queue_) {
        video_queue_->clear();
    }
    // 【断环 2026-11】这里**不再清 PCM 队列**：清空 + 立即重锚 ⇒ 回调线程下一拍
    // 必然拿不满 len（2x 还要 2× 源样本）⇒ underrun 位一置，音频钟就冻结在
    // 重锚点，画面按冻结钟走、PCM 永远补不上（自锁；实测 2x clock 恒 0.5s）。
    // 保留队列里的 PCM 让 WSOLA 从 1.0x 直接过渡到新速率：内容本来就是"当前
    // 媒体位置之后"的连续音频，没有旧位置残留问题（seek 的旧 PCM 由 seek
    // 路径的 clear/dropBefore 负责，不在这里）。视频队列仍需清（速率变了，
    // 未来帧的显示节奏由新的音频钟决定）。
    // if (audio_queue_) { audio_queue_->clear(); }
    // 【缺陷修复·跨线程 flush】avcodec_flush_buffers（Decoder::flush 内部还要
    // 动 pending_pkts_/codec_mutex_）只许在 audioDecodeLoop 里与 send/receive
    // 串行执行；本函数由 UI/控制线程调用，直接调就是数据竞争。请求化后由
    // 音频解码线程循环顶部消费（与 flush() 同一消费点）。
    // 备注：这里的 setSpeed 改动只换执行线程，不清 decoder 语义不变。
    audio_flush_req_.store(true, std::memory_order_relaxed);
    // 变速时把 first_audio_pts_ 钉在 abs_before，而不是置 NOPTS：时钟已在上面
    // 显式重锚；若置空，音频解码循环的"首个音频帧"分支会把解码器已读到的
    // 下一帧（2x 下领先可听位置约 2.8s 的内容）当成新锚点重新 start，导致
    // aclock 秒数归零、进度条回退约 1s（门禁 clock_back 实测）。
    first_audio_pts_ = abs_before;
    first_video_pts_ = AV_NOPTS_VALUE;
    last_sync_frame_pts_.store(AV_NOPTS_VALUE, std::memory_order_relaxed);  // 新会话首帧不判跳变
    sync_pair_offset_.store(0.0, std::memory_order_relaxed);   // 配对偏移随会话失效
    sync_pair_ms_.store(0, std::memory_order_relaxed);
    video_baseline_has_audio_ = false;
    video_wait_audio_frames_ = 0;
    {
        std::lock_guard<std::mutex> lk(last_frame_mu_);
        // last_video_frame_ 是 handlePausedState
        // 重绘用的"定格底图"（与暂停呈现一致）。原实现在这里无条件
        // 释放它：暂停中变速后没有任何底图，D3D11 FLIP_DISCARD 下后备缓冲内容
        // 未定义 ⇒ 黑屏。暂停态保留这一帧；播放态照旧释放（下一帧立即接管，
        // 不白背一张 4K 表面）。
        if (last_video_frame_ && !pause_.paused_.load(std::memory_order_relaxed)) {
            video_queue_->releaseFrame(last_video_frame_);
            last_video_frame_ = nullptr;
        }
    }
    // 【音频时钟 · 变速连续】此处**不能**用 invalidateAudioClock()：
    // 作废时钟会让 mediaClock() 回退到"墙钟 × speed"，而墙钟原点 demux_wall_origin_ms_
    // 是首帧/上次 seek 建立的，不是改速这一刻 ⇒ 位置被瞬间抬高（1.mkv 实测
    // 暂停中变速 4.63→17.13s，+8.8s），视频被判"落后音频十几秒"连丢帧，
    // 音频门控又因拿不到新的"已呈现帧"迟迟不放行，恢复后画面推进明显偏慢。
    // 变速点设备仍在、当前位置已知，直接按当前位置重锚即可：已播秒归零、
    // 锚点记为绝对媒体位置 ⇒ getCurrentTime() 仍等于 clock_offset_（= abs_before）。
    // 先 invalidate 再 anchor：设备没开（anchor 内部会直接返回）时保持"无时钟"
    // 语义，回到墙钟回退；否则会拿着旧锚点把已播秒算进来，反而跳得更远。
    audio_output_.invalidateAudioClock();
    audio_output_.anchorAudioClock(abs_before);
    synchronizer_.resetAudioClock();
    last_sync_audio_clock_ = -1.0;   // 【解冻结·时钟停滞】重锚后上一拍读数作废
    // 变速不重开音频启动门控：变速不是起播，PCM 队列与设备时钟都连续。
    // 重开门控会等"变速后第一帧视频"，而该帧的呈现又要等音频钟；门控挡住
    // PCM ⇒ 设备欠载 ⇒ 时钟冻结 ⇒ 自锁（实测 0.5x 切档后 src_starved 持续、
    // 再无 anchor ok、clock 回退约 1s）。只清门控锚点，保持音频在跑。
    audio_gate_.first_pts = AV_NOPTS_VALUE;
    audio_gate_.first_audio_ms = 0;
    gate_arm_seq_.store(display_seq_.load(std::memory_order_relaxed),
                        std::memory_order_relaxed);
    headless_gate_timeout_.store(false, std::memory_order_relaxed);
    // 【修复】绝对媒体位置连续（时钟已重锚，加回变速前位置）
    clock_offset_.store(abs_before, std::memory_order_relaxed);
    clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // 暂停期间变速 ⇒ 旧冻结秒作废
}

// 停摆看门狗配置读取（原 stallWatchdogLoop 段原样迁出）。false=显式关闭。
bool AsyncPipeline::readStallWatchdogConfig(int* stall_sec, int* exit_sec) {
    *stall_sec = 15;
    if (const char* s = mnp_env("MNP_STALL_SEC")) {
        const int v = atoi(s);
        if (v == 0) return false;          // 显式关闭（默认 15s）
        if (v >= 3) *stall_sec = v;
    }
    // 停摆到点二次处置：默认 60s（0=只记录不终止）。此前永久挂起只能由
    // 用户手动杀；现在写到点后安全终止（不用 exit()，避免与卡死的渲染线程抢析构）。
    *exit_sec = 60;
    if (const char* s = mnp_env("MNP_STALL_EXIT_SEC")) {
        const int v = atoi(s);
        if (v == 0) *exit_sec = 0;
        else if (v > 0) *exit_sec = (v < *stall_sec + 5) ? *stall_sec + 5 : v;
    }
    return true;
}

// 停摆持续超过退出阈值：现场已（尝试）写入，安全终止进程（原样迁出）。
void AsyncPipeline::abortOnLongStall(bool reported, double idle, int exit_sec) {
    // 停摆持续超过退出阈值：现场已（尝试）写入，安全终止进程。
    // 用 _Exit 而不是 exit：渲染线程可能正卡在锁/驱动里，析构会在错误线程上抢锁。
    if (reported && exit_sec > 0 && idle >= (double)exit_sec) {
        MNP_LOGE_ERR("Pipeline", "stall.exit_idle idle_s=%.1f threshold_s=%d "
                                 "action=exit rc=2", idle, exit_sec);
        std::_Exit(2);
    }
}

}} // namespace jishi::pipeline
