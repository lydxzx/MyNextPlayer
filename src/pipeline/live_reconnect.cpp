// 直播断线重连：TCP 预探测门与 HLS 入口重解析
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "util/log.h"

#include <chrono>
#include <iostream>

namespace jishi { namespace pipeline {

// 真实 open 前的 TCP 预探测（间隔未到/探测失败返回 false，调用方直接返回）。
bool AsyncPipeline::reconnectProbeGate(bool can_reparse_hls, bool reparse_hls,
                                       long long now_ms) {
    {
        const std::string& probe_url =
            (hls_is_dash_ || reparse_hls)
                ? source_url_
                : (!hls_open_url_.empty() ? hls_open_url_ : source_url_);
        std::string host;
        int port = 0;
        if (jishi::core::Demuxer::parseHttpHost(probe_url, &host, &port)) {
            // 探测最小间隔：读失败分支每 5ms 触发一次重连，若每次都做 TCP
            // 探测，拒绝型故障（ECONNREFUSED 立即返回）会空转成 ~90 次/秒。
            // 默认 500ms 才真正探测一次；0 = 关闭（回退旧行为）。开关只改
            // 探测频率，不改重试次数、节流间隔与预算语义。
            // 参数在构造期读一次（probe_min_interval_ms_），热路径不再 getenv。
            const int probe_interval_ms = probe_min_interval_ms_;
            if (probe_interval_ms > 0 && rlog_.last_probe_ms > 0 &&
                now_ms - rlog_.last_probe_ms < probe_interval_ms) {
                return false;   // 间隔未到：本轮不探测、也不做真实 open（不耗预算）
            }
            rlog_.last_probe_ms = now_ms;
            const jishi::core::Demuxer::TcpProbe pr =
                jishi::core::Demuxer::probeTcp(host, port, 1000);
            if (!pr.ok) {
                if (can_reparse_hls) {
                    reconnect_reparse_hls_ = !reparse_hls;
                }
                ++rlog_.probe_fail;
                const bool changed = (rlog_.last_reason != pr.reason ||
                                      rlog_.last_host != host || rlog_.last_port != port);
                if (changed || now_ms - rlog_.last_summary_ms >= 30000) {
                    const int suppressed = rlog_.suppressed;
                    rlog_.last_reason = pr.reason;
                    rlog_.last_host = host;
                    rlog_.last_port = port;
                    rlog_.last_summary_ms = now_ms;
                    rlog_.suppressed = 0;
                    MNP_LOGI_STREAM_OUT("Net", "net.reconnect state=waiting host=" << host
                              << " port=" << port << " reason=" << pr.reason
                              << " elapsed_ms=" << pr.elapsed_ms
                              << " probe_fail=" << rlog_.probe_fail
                              << " suppressed=" << suppressed
                              << " next_probe_ms=" << probe_interval_ms);
                } else {
                    ++rlog_.suppressed;
                }
                return false;
            }
        }
    }

    return true;
}

// 断流后重新抓取 master 并保持当前档位（失败返回 false）。
bool AsyncPipeline::reparseHlsBeforeReconnect(bool reparse_hls) {
    if (reparse_hls) {
        const auto reparse_begin = std::chrono::steady_clock::now();
        std::string body;
        if (!fetchHlsUrl(source_url_, body, 5000)) {
            const long long elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - reparse_begin).count();
            MNP_LOGW_STREAM_ERR("Net", "net.reconnect state=failed n=" << net_.attempts()
                      << " max=" << net_.config().max_attempts
                      << " reason=entry_fetch elapsed_ms=" << elapsed_ms);
            reconnect_reparse_hls_ = false;
            return false;
        }
        std::vector<jishi::pipeline::HlsVariant> refreshed;
        if (!jishi::pipeline::HlsAbr::parseMaster(body, source_url_, refreshed) ||
            refreshed.empty()) {
            const long long elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - reparse_begin).count();
            MNP_LOGW_STREAM_ERR("Net", "net.reconnect state=failed n=" << net_.attempts()
                      << " max=" << net_.config().max_attempts
                      << " reason=master_parse elapsed_ms=" << elapsed_ms);
            reconnect_reparse_hls_ = false;
            return false;
        }

        // 档位顺序通常稳定，保留断流前档位；列表缩容时钳回有效档位。
        int selected = hls_cur_;
        if (selected < 0 || selected >= (int)refreshed.size()) {
            selected = (int)refreshed.size() - 1;
        }
        hls_variants_ = std::move(refreshed);
        hls_cur_ = selected;
        hls_open_url_ = hls_variants_[hls_cur_].uri;
        abr_.reset((int)hls_variants_.size(), hls_cur_);
    }

    return true;
}

// reopen 前停车 IO worker（原样迁出）。返回原 worker 是否在岗。
bool AsyncPipeline::parkIoWorkerForReopen() {
    // 【修复】worker 持有同一 AVFormatContext 做读——close 前
    // 必须停车（seek 路径 1510 行早有握手；ABR 切档/重连经本函数 reopen
    // 却漏了：worker 的 av_read_frame 读已释放上下文 = UAF/挂死。实测
    // verify_p4.2 ③降档后日志戛然而止、④重连失败——坏 ABR 信号曾掩盖
    // 此路径，信号修复后切换路径首次真实执行即暴露）。停车超时 → 抛弃
    // （abort 打断在途读，旧线程读返回后自行退出，不触达旧上下文）。
    bool worker_was_active = io_worker_active_;
    if (worker_was_active) {
        if (io_worker_->pauseForSeek(2000)) {
            // park 成功 → 必须 stop 旧线程：停泊的线程 running_ 仍为 true，
            // 直接 start() 会早退（不建新线程，"restarted" 是假象）→ 无人
            // 读包 → pop 超时落入错误分支 → 陈旧 EOF 触发虚假重连链直至
            // 播放结束（verify_p4.2 ③切换后仅 3 个同步样本即此）
            io_worker_->stop();
            MNP_LOGI_STREAM_OUT("IoWorker", "stopped for reopen (park ok)");
        } else {
            io_worker_->abandon();
            io_worker_ = std::make_shared<jishi::pipeline::IoWorker>();
            MNP_LOGW_STREAM_ERR("IoWorker", "park timeout in reopen -> abandon worker");
            // 旧读线程仍持有本会话的连接（Demuxer::Input 共享所有权），
            // 随后的 close()+open() 只换掉 Demuxer 上的引用（#236 复核）。
        }
        io_worker_active_ = false;
    }
    return worker_was_active;
}

// reopen 后音频解码器重建握手：投递到音频解码线程，超时/停止可取消。
bool AsyncPipeline::reinitAudioDecoderOnAudioThread(int stream_index, int timeout_ms) {
    if (!running_.load(std::memory_order_relaxed) || !audio_decode_thread_.joinable()) {
        return false;
    }
    uint64_t my_seq = 0;
    {
        std::lock_guard<std::mutex> lk(audio_reinit_mu_);
        if (audio_reinit_pending_) {
            MNP_LOGW_STREAM_ERR("Audio", "reopen decoder busy stream=" << stream_index);
            return false;
        }
        my_seq = ++audio_reinit_req_seq_;
        audio_reinit_stream_ = stream_index;
        audio_reinit_pending_ = true;
    }
    audio_reinit_cv_.notify_all();

    const auto deadline = std::chrono::steady_clock::now() +
                          std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> lk(audio_reinit_mu_);
    while (audio_reinit_done_seq_ < my_seq) {
        if (!running_.load(std::memory_order_relaxed)) {
            if (audio_reinit_pending_ && audio_reinit_req_seq_ == my_seq) {
                audio_reinit_pending_ = false;
            }
            MNP_LOGW_STREAM_ERR("Audio", "reopen decoder init aborted stream="
                                << stream_index);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            if (audio_reinit_pending_ && audio_reinit_req_seq_ == my_seq) {
                audio_reinit_pending_ = false;
            }
            MNP_LOGW_STREAM_ERR("Audio", "reopen decoder init timed out stream="
                                << stream_index);
            return false;
        }
        audio_reinit_cv_.wait_for(lk, std::chrono::milliseconds(20));
    }
    return audio_reinit_ok_;
}

// reopen 后重建音视频解码器（原样迁出）。
bool AsyncPipeline::reopenAndInitDecoders(const std::string& url) {
    if (!demuxer_.open(url)) return false;

    // 新会话已发布：旧音轨切换请求与旧流索引立即作废，音频线程只认新索引。
    audio_switch_req_.store(-1, std::memory_order_release);
    audio_stream_index_.store(-1, std::memory_order_release);

    jishi::core::Demuxer::SessionView sess = demuxer_.lockSession();
    AVFormatContext* fmt = sess.fmt;
    if (!fmt) return false;
    const int new_video = sess.video_index;
    if (new_video < 0 || new_video >= static_cast<int>(fmt->nb_streams) ||
        !fmt->streams[new_video] || !fmt->streams[new_video]->codecpar ||
        fmt->streams[new_video]->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) {
        MNP_LOGE_STREAM_ERR("Net", "reopen invalid video stream index=" << new_video);
        return false;
    }
    video_stream_index_ = new_video;
    if (!video_decoder_.init(video_stream_index_, fmt)) {
        return false;
    }

    // 新会话音轨索引必须按新容器重新校验：不能沿用上一场的 audio_stream_index_。
    int audio_idx = demuxer_.getAudioStreamIndex();
    if (audio_idx < 0 || audio_idx >= static_cast<int>(fmt->nb_streams) ||
        !fmt->streams[audio_idx] || !fmt->streams[audio_idx]->codecpar ||
        fmt->streams[audio_idx]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
        audio_idx = -1;
    }

    if (audio_decode_thread_.joinable()) {
        const int req_stream =
            (audio_idx >= 0) ? audio_idx : kAudioReinitNoTrack;
        const bool handshake_ok = reinitAudioDecoderOnAudioThread(req_stream, 2000);
        if (audio_idx >= 0 && handshake_ok) {
            audio_stream_index_.store(audio_idx, std::memory_order_release);
            display_tempo_.store(audio_decoder_.appliedTempo(),
                                 std::memory_order_relaxed);
            return true;
        }
        // 音频重建失败/超时，或新会话确实无音轨：都降级为无音轨（静音保视频），
        // 不得因音频失败让 reopen 返回 false。
        if (!handshake_ok) {
            MNP_LOGE_STREAM_ERR("Audio", "reopen audio decoder failed stream=" << audio_idx);
        }
        audio_stream_index_.store(-1, std::memory_order_release);
        if (audio_idx >= 0) {
            // 有音频线程但新轨重建失败：尽力投递无轨清理，不因此判 reopen 失败。
            (void)reinitAudioDecoderOnAudioThread(kAudioReinitNoTrack, 500);
        }
        return true;
    }

    if (audio_idx < 0) {
        // 起播就没有音频线程：本线程独占 audio_decoder_，直接安全释放旧状态。
        audio_stream_index_.store(-1, std::memory_order_release);
        teardownAudioDecoderForNoTrack();
        return true;
    }
    // 没有音频线程但新会话有音轨：不能在 demux 线程直接 init（线程契约），
    // 也无从消费新音轨；静音保视频，绝不因音频线程不存在让 reopen 返回 false。
    MNP_LOGE_STREAM_ERR("Audio", "reopen audio worker missing stream=" << audio_idx);
    audio_stream_index_.store(-1, std::memory_order_release);
    teardownAudioDecoderForNoTrack();
    return true;
}

// reopen 成功后的会话复位（原样迁出）。
void AsyncPipeline::resetAfterReopen(bool worker_was_active) {
        eof_reached_ = false;
        clock_offset_.store(0.0, std::memory_order_relaxed);
        clock_epoch_.fetch_add(1, std::memory_order_acq_rel);   // 重开/重连 ⇒ 旧冻结秒作废
        // 重连重建了音频解码器：实际 tempo 随之重取整
        display_tempo_ = audio_decoder_.appliedTempo();
        first_video_pts_ = AV_NOPTS_VALUE;
        first_audio_pts_ = AV_NOPTS_VALUE;
        video_baseline_has_audio_ = false;
        video_wait_audio_frames_ = 0;
        audio_output_.invalidateAudioClock();  // 【音频时钟】新流/重连后计数从零起算
        demux_buffered_pts_.store(AV_NOPTS_VALUE);
        // 新上下文配新 worker（被抛弃的旧线程自行退出；停车握手
        // 已清空缓冲队列——seek 52 修复语义在此复用）
        if (io_worker_wanted_ && worker_was_active) {
            io_worker_->start(&demuxer_);
            io_worker_active_ = true;
            MNP_LOGI_STREAM_OUT("IoWorker", "restarted after reopen");
        }
}

// 重连聚合状态起点（原样迁出）。
void AsyncPipeline::beginReconnectRound(long long now_ms) {
    if (!rlog_.active) {           // 新一轮断流：复位聚合状态
        rlog_ = ReconnectLog{};
        rlog_.active = true;
        // 断流起点取"本轮第一次真实读失败"，而非本次重连触发时刻：
        // 失败累积到阈值要 2s+，从触发算会把总时长少报一截。
        rlog_.start_ms = first_read_fail_ms_ > 0 ? first_read_fail_ms_ : now_ms;
        rlog_.last_summary_ms = now_ms;
    }

}

// 重连预算耗尽（原样迁出）。true=播放在此收口。
bool AsyncPipeline::abortReconnectIfExhausted(long long now_ms) {
    if (net_.budgetExhausted()) {
        if (!rlog_.gave_up) {
            rlog_.gave_up = true;
            MNP_LOGE_STREAM_ERR("Net", "net.reconnect state=giveup attempts="
                      << net_.attempts() << " probe_fail=" << rlog_.probe_fail
                      << " outage_ms=" << (now_ms - rlog_.start_ms)
                      << " -> end playback");
        }
        rlog_.active = false;
        showOsd("重连失败，播放结束", 3000, 1);
        eof_reached_ = true;
        return true;
    }

    return false;
}

// 重连尝试行（原样迁出）。
void AsyncPipeline::logReconnectAttempt(bool reparse_hls) {
    net_.noteAttemptStarted();   // 真实 open 尝试才计数（TCP 预探测失败路径已提前 return）
    // 日志里不带完整地址：IPTV 常把账号/令牌放在查询串里，info 级不该原样落盘。
    std::string log_url = source_url_;
    const size_t url_cut = log_url.find_first_of("?#");
    if (url_cut != std::string::npos) log_url = log_url.substr(0, url_cut) + "?<redacted>";
    MNP_LOGI_STREAM_OUT("Net", "net.reconnect state=attempt n=" << net_.attempts()
              << " max=" << net_.config().max_attempts
              << " reparse=" << (reparse_hls ? 1 : 0)
              << " url=" << log_url);
    showOsd("网络中断，重连中...", 2000, 1);

}

// 重连成功的恢复收尾（原样迁出）。
void AsyncPipeline::onReconnectSucceeded(long long now_ms, double abs_before) {
        const int attempts = net_.attempts();
        net_.noteAttemptSucceeded();   // 【架构债抽取】预算归零
        reconnect_reparse_hls_ = false;
        reconnect_resume_pos_ = 0.0;  // 一轮断线结束，清除续播目标
        // VOD 续播：非直播 → 首帧后 seek 回断线位置。
        // 不强制关键帧索引前置：HTTP 源可能无索引，seek 自身失败会记日志，
        // 播放器继续从头播（不中断）
        std::string resume_note = "live";
        if (!is_live_stream_ &&
            abs_before > 1.0 && getDuration() > abs_before + 1.0) {
            resume_position_ = abs_before;
            resume_note = std::to_string(abs_before);
        }
        showOsd("重连成功", 1500, 1);
        // 恢复收尾行：尝试次数 + 断流总时长（本轮首次读失败起算）+ 恢复目标。
        // 用户此前只能靠"日志不刷了"推断恢复成功，本行是唯一可判据的闭环证据。
        MNP_LOGI_STREAM_OUT("Net", "net.reconnect state=ok attempts=" << attempts
                  << " probe_fail=" << rlog_.probe_fail
                  << " outage_ms=" << (now_ms - rlog_.start_ms)
                  << " resume=" << resume_note);
        // 重连出的是新 AVFormatContext → 重启 IO worker
        // （旧 worker 若已被抛弃，此处重新上岗；否则会永久回退直读）
        if (io_worker_wanted_ && !io_worker_active_) {
            io_worker_->start(&demuxer_);
            io_worker_active_ = true;
            MNP_LOGI_STREAM_OUT("IoWorker", "restarted after reconnect");
        }
        rlog_ = ReconnectLog{};   // 本轮闭环：聚合状态归零

}

// ABR 切档的打开目标构造（原样迁出）。false=构造失败已回滚。
bool AsyncPipeline::buildAbrOpenTarget(int target, const jishi::pipeline::HlsVariant& v,
                                       const char* abr_src, std::string* open_target) {
    // DASH：缓存 body 改写为仅含目标 Representation 的临时 mpd 重开；
    // HLS：直接 open 目标 variant 媒体清单
    if (hls_is_dash_) {
        std::string rewritten;
        if (!jishi::pipeline::DashAbr::rewriteMpd(dash_mpd_body_, dash_reps_, target,
                                                  source_url_, rewritten) ||
            dash_mpd_path_.empty()) {
            MNP_LOGW_STREAM_ERR("ABR", "abr.switch_fail source=" << abr_src
                      << " reason=mpd_rewrite from=" << hls_cur_);
            abr_.setIdx(hls_cur_);
            return false;
        }
        if (!writeDashMpd(rewritten)) {
            MNP_LOGW_STREAM_ERR("ABR", "abr.switch_fail source=" << abr_src
                      << " reason=mpd_write from=" << hls_cur_);
            abr_.setIdx(hls_cur_);
            return false;
        }
        *open_target = dash_mpd_path_;
    } else {
        *open_target = v.uri;
    }
    return true;
}

// ABR 切档成功后的状态/OSD（原样迁出）。
void AsyncPipeline::onAbrSwitchSucceeded(int target, const std::string& open_target,
                                         bool up, double abs_before,
                                         const jishi::pipeline::HlsVariant& v) {
        hls_cur_ = target;
        hls_open_url_ = open_target;
        abr_.setIdx(target);
        if (!is_live_stream_ && abs_before > 1.0 &&
            getDuration() > abs_before + 1.0) {
            resume_position_ = abs_before;
        }
        char osd[128];
        if (up) {
            snprintf(osd, sizeof(osd), "网络良好，已切换至 %dp", v.height);
        } else {
            snprintf(osd, sizeof(osd), "网络较慢，已切换至 %dp", v.height);
        }
        showOsd(osd, 2000, 1);

}

}} // namespace jishi::pipeline
