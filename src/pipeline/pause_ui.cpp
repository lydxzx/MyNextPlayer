// 暂停态 / 暂停态 seek 的底图与 UI 呈现。
// 自 async_pipeline.cpp 原样迁出（只换编译单元，不改任何逻辑与调用时序）。
#include "pipeline/async_pipeline.h"

#include "util/log.h"

#include "pipeline/seek_coordinator.h"
#include "pipeline/render_loop_driver.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace jishi { namespace pipeline {

void AsyncPipeline::handlePausedState() {
    // 暂停态收到过恢复请求（seek 在途时被推迟）：在暂停分支入口补执行，
    // 不能只依赖循环顶部 tick——暂停态渲染循环可能长时间停在本分支。
    if (resume_pending_.load(std::memory_order_relaxed) && !is_seeking_) {
        resume_pending_.store(false, std::memory_order_relaxed);
        resumePlayback();
        return;
    }
    // 暂停态 seek 落点：把 seek 后的第一帧弹入显示（等价自动
    // 帧步进一次）——此前 headless 直接休眠、原生只重画旧帧，暂停后 seek
    // 只有状态更新、画面不动（双平台同一缺陷）。
    bool seek_landed = false;
    if (pause_.paused_seek_frame_pending_.load()) {
        if (video_queue_ && video_queue_->size() > 0) {
            uint64_t landed_gen = 0;
            AVFrame* landed = video_queue_->pop(nullptr, &landed_gen);
            if (landed) {
                const double landed_sec =
                    landed->pts == AV_NOPTS_VALUE ? -1.0 : landed->pts * av_q2d(time_base_);
                const bool k_stage = pause_k_stage_.load(std::memory_order_relaxed);
                const bool k_first = k_stage && !pause_k_shown_.load(std::memory_order_relaxed);
                const uint64_t k_gen = pause_k_gen_.load(std::memory_order_relaxed);
                const double k_pts = pause_k_pts_.load(std::memory_order_relaxed);
                // 两段显示的三种弹出：
                //   · K（关键帧首帧，普通帧 landed_gen==0）：只换底图，不动时钟/进度；
                //   · T（替换）：世代一致才允许，替换后走原有落点收口；
                //   · 旧世代的 T：丢弃并保留 K（旧 seek 的 T 不得替换新 seek 的 K）。
                constexpr double kPauseKGopLimitSec = 10.0;   // 1 GOP 合理上限（本片 3.07s）
                bool take_as_k = false;
                bool keep_frame = true;
                const char* drop_reason = nullptr;
                if (k_first && landed_gen == 0) {
                    take_as_k = true;
                } else if (k_stage) {
                    const uint64_t cur_gen =
                        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                    if (landed_gen == 0 || landed_gen != k_gen || k_gen != cur_gen) {
                        keep_frame = false;
                        drop_reason = "gen_mismatch";
                    } else if (k_pts >= 0.0 && landed_sec - k_pts > kPauseKGopLimitSec) {
                        keep_frame = false;
                        drop_reason = "gop_exceeded";
                    }
                }
                if (!keep_frame) {
                    video_queue_->releaseFrame(landed);
                    // 丢弃的若是上一拍的落点帧，队列里可能还有本拍的 K：
                    // 保持待弹状态，下一拍立刻弹 K（否则 K 要等 T 入队才上屏）。
                    pause_.paused_seek_frame_pending_.store(
                        video_queue_->size() > 0, std::memory_order_relaxed);
                    if (seektrace::enabled()) {
                        char extra[192];
                        snprintf(extra, sizeof(extra),
                                 "reason=%s gen=%llu land_gen=%llu pts=%.3f k_pts=%.3f",
                                 drop_reason, (unsigned long long)k_gen,
                                 (unsigned long long)landed_gen, landed_sec, k_pts);
                        seektrace::log("pause.t_replace_drop",
                                       seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                } else {
                {
                    std::lock_guard<std::mutex> lk(last_frame_mu_);
                    if (last_video_frame_) {
                        video_queue_->releaseFrame(last_video_frame_);
                    }
                    last_video_frame_ = landed;   // 所有权移交
                }
                pause_.paused_seek_frame_pending_.store(false);
                if (take_as_k) {
                    // K 先上屏：只换底图。时钟/进度/just_seeked 一律不动
                    //（UI 跟 T；K 只负责"按下去马上有画面"）。
                    pause_k_shown_.store(true, std::memory_order_relaxed);
                    paused_seek_shown_.fetch_add(1, std::memory_order_relaxed);
                    seek_landed = true;
                    if (seektrace::enabled()) {
                        struct timespec ts_k;
                        clock_gettime(CLOCK_MONOTONIC, &ts_k);
                        const long long now_ms =
                            ts_k.tv_sec * 1000LL + ts_k.tv_nsec / 1000000LL;
                        const long long req_ms =
                            pause_k_req_ms_.load(std::memory_order_relaxed);
                        const long long wait_ms =
                            req_ms > 0 ? (now_ms - req_ms) : -1;
                        char extra[192];
                        snprintf(extra, sizeof(extra),
                                 "kind=pause_k pts=%.3f gen=%llu req_seq=%llu wait_ms=%lld target=%.3f",
                                 landed_sec, (unsigned long long)k_gen,
                                 (unsigned long long)seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                 wait_ms,
                                 seek_landing_target_.load(std::memory_order_relaxed));
                        seektrace::log("pause.k_present", k_gen,
                                       seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                       extra);
                    }
                } else {
                    if (k_stage) {
                        // T 替换 K：记录差异度量与替换方式。
                        // 淡入受渲染后端无帧级 alpha 限制未实现 ⇒ frames=0。
                        if (seektrace::enabled()) {
                            char extra[192];
                            snprintf(extra, sizeof(extra),
                                     "mode=hard k_pts=%.3f t_pts=%.3f delta_ms=%.1f hist=na",
                                     k_pts, landed_sec,
                                     (k_pts >= 0.0 ? (landed_sec - k_pts) * 1000.0 : -1.0));
                            seektrace::log("pause.t_replace", k_gen,
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           extra);
                            seektrace::log("pause.t_replace_fade", k_gen,
                                           seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                           "frames=0 duration_ms=0 reason=no_alpha_backend");
                        }
                        pause_k_stage_.store(false, std::memory_order_relaxed);
                        pause_k_shown_.store(false, std::memory_order_relaxed);
                        pause_k_pts_.store(-1.0, std::memory_order_relaxed);
                    }
                // 【seek 时序台账】暂停态落点帧已弹入显示底图（=新画面已换）
                if (seektrace::enabled()) {
                    char extra[160];
                    snprintf(extra, sizeof(extra), "kind=paused_show pts=%.3f landing_gen=%llu",
                             landed->pts == AV_NOPTS_VALUE ? -1.0
                                                           : landed->pts * av_q2d(time_base_),
                             (unsigned long long)landed_gen);
                    seektrace::log("pause.show",
                                   seek_coord_.seek_gen_.load(std::memory_order_relaxed),
                                   seek_coord_.diag_consumed_seq_.load(std::memory_order_relaxed),
                                   extra);
                }
                // 本拍落点已弹出（所有权已移交 last_video_frame_，
                // 后续 clear 不会再丢）⇒ 放行 demux 消费下一拍。计数放在
                // 移交之后：入队≠上屏，暂停态唯一的推进证据就是这次弹出。
                paused_seek_shown_.fetch_add(1, std::memory_order_relaxed);
                seek_landed = true;
                // 暂停态不走 applySyncPolicy（无音画同步判定）：落点标记在这里
                // 消费掉，避免同一 PTS 之后重新进入播放路径时再命中一次。
                if (landed->pts != AV_NOPTS_VALUE) {
                    seek_landing_pts_.store(-1.0, std::memory_order_relaxed);
                }
                if (seek_prof_enabled_ && seek_prof_.push_ms.load() != 0) {
                    seek_prof_.pop_ms.store(seekProfNowUs());   // 暂停态落点帧被弹出
                }
                // 暂停态落点帧：绝对时间轴校正到它的 PTS
                // （关键帧模式下画面在 T-K 处，字幕/进度不能再按 T 走）
                if (landed->pts != AV_NOPTS_VALUE) {
                    const double landed_sec = landed->pts * av_q2d(time_base_);
                    // 暂停态没有渲染循环，兜底锚定与落点锚定都在这里收口；
                    // 两者都只认本世代帧（跨世代落点=上一拍位置，不得改时钟）。
                    const uint64_t paused_cur_gen =
                        seek_coord_.seek_gen_.load(std::memory_order_relaxed);
                    if (landed_gen == 0 || landed_gen == paused_cur_gen) {
                        forceSeekAnchorOnFirstPresented(landed->pts);
                    }
                    adoptSeekLandingClock(landed_sec, landed_gen);
                    // 单发 seek 的落点已真正上屏：清掉"刚 seek"的显示意图，
                    // 让 pos/进度条回到落点 K（门禁判据）。连击拖动中（已有
                    // 下一拍请求）必须保留意图，否则进度条会随每个关键帧
                    // 回退、与手指脱节。
                    if (!seek_coord_.seek_req_pending_.load(std::memory_order_relaxed)) {
                        seek_coord_.just_seeked_.store(false, std::memory_order_relaxed);
                        noteSeekFirstFrame();
                    }
                    // 暂停位置直接取落点帧 PTS：getCurrentTime() 在暂停态读的是
                    // 这里刚写下的冻结值，不能反查（会拿到上一拍）。
                    pause_.paused_media_time_.store(landed_sec,
                                                    std::memory_order_relaxed);
                    last_presented_sec_.store(landed_sec,
                                              std::memory_order_relaxed);
                }
                }
                }
            }
        }
        if (headless_ && seek_landed) {
            AVFrame* shown = nullptr;
            {
                std::lock_guard<std::mutex> lk(last_frame_mu_);
                if (last_video_frame_) {
                    shown = av_frame_alloc();
                    if (shown) av_frame_ref(shown, last_video_frame_);
                }
            }
            if (shown) {
                storeDisplayFrame(shown);   // 显示邮箱 → Qt render_frame
                MNP_LOGI_STREAM_OUT("Seek", "landing frame stored (pts="
                          << shown->pts << ")");
                av_frame_free(&shown);
            }
        }
    }
    // 【渲染 API】头less 模式：无窗口渲染——暂停时显示帧保持最后一帧即可
    if (headless_) {
        // 有待显示的落点帧（或刚弹出一帧）时快速轮询：暂停态
        // 每拍上屏靠本函数推进，50ms/100ms 的兜底节拍会让连发拍次被合并。
        const bool waiting = pause_.paused_seek_frame_pending_.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(
            (waiting || seek_landed) ? 5 : 50));
        return;
    }
    // 暂停路径不做渲染直通：暂停时无端到端延迟需求，且 OSD 是
    // 唯一的用户反馈通道（音量/seek/音轨提示），跳过会让低延迟模式无反馈。
    // 帧步进：弹出下一帧替换 last_video_frame_，随后走正常暂停渲染
    // （demux 线程暂停时不预解码，步进范围=已缓冲帧）
    bool stepped_now = false;
    if (frame_step_pending_) {
        stepped_now = true;
        frame_step_pending_ = false;
        // 帧步进消费了待显示的落点帧：收口一次放行，避免再自动弹帧
        pause_.paused_seek_frame_pending_.store(false);
        AVFrame* stepped = video_queue_->pop();
        if (stepped) {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                video_queue_->releaseFrame(last_video_frame_);
            }
            last_video_frame_ = video_queue_->acquireFrame();
            if (last_video_frame_) {
                av_frame_ref(last_video_frame_, stepped);
            }
            video_queue_->releaseFrame(stepped);
        }
    }

    if (!pause_.paused_) return;

    // 暂停时不再每 100ms 做一次"全量合成 + swap"。
    // 证据：暂停 11s 期间最热线程仍烧 6.4 core-%，而播放时是 9.0 ——
    // 也就是说暂停路径的 CPU 几乎全是空转：画面、字幕、OSD 都没变，视频层却每圈
    // 重新上传+绘制（10Hz × ~6ms）。改成"有变化才画"，并留一个 500ms 兜底节拍。
    // 判据刻意取保守的并集（宁可多画一帧，也不能让该更新的东西不更新）：
    //   · 刚进暂停必须画（前缓冲区可能没有我们要显示的内容）；
    //   · 帧步进 / 截图请求 / 外部 requestRepaint ⇒ 必须画（截图消费点就在下面的
    // swap 之前，跳过会让接好的"暂停截图"再次静默失效）；
    //   · OSD 还挂着（hasOsdToShow()）或位图脏 ⇒ 必须画，否则提示不会到期消失；
    //   · 窗口尺寸变了 ⇒ 必须画（resize 没有统一的失效通知通道，只能自己比对）；
    //   · 其余情况每 500ms 兜底画一次：遮挡/最小化恢复这类"系统擦了我们却收不到
    //     事件"的情形因此有 500ms 上界，而不是永远停在旧帧。
    // 以下局部变量原以 paused_ 前缀命名（paused_now/paused_size_changed
    // 等），与迁入 PlaybackPauseState 的成员前缀替换规则冲突，改为无前缀命名——
    // 纯重命名，语义与取值一字不变。
    const auto cur_now = std::chrono::steady_clock::now();
    const bool size_changed = (renderer_.getWidth() != pause_.paused_last_w_ ||
                               renderer_.getHeight() != pause_.paused_last_h_);
    // 用"类型变化 + 位图脏"代替 hasOsdToShow()：暂停图标是**常驻** OSD，
    // 用 hasOsdToShow() 会让门控永远为真（第一版实测暂停仍 7.2 core-%，根本没降）。
    // 提示到期由下面的 500ms 兜底节拍负责（到期路径不置脏是现有实现的事实）。
    const auto osd_type_now = subtitle_renderer_.getOsdType();
    const bool osd_changed = (osd_type_now != pause_.paused_last_osd_type_);
    pause_.paused_last_osd_type_ = osd_type_now;
    const bool overdue =
        std::chrono::duration_cast<std::chrono::milliseconds>(cur_now - pause_.paused_last_render_)
            .count() >= 500;
    // 暂停态也要画控制条：此前暂停路径整段没有 UI 层，菜单/按钮
    // "看得到（上一帧残留）却点不中"，截图里也完全没有条。periodic=false：
    // 只在 dirty 时重画，保持"暂停不空转渲染"。
    const bool bar_visible =
        loop_driver_->pumpPaused();   // periodic=false 经驱动转发
    const bool bar_changed =
        (bar_visible != pause_.paused_bar_drawn_) ||
        (bar_visible && control_host_.bar().dirty());
    const bool must_render =
        !pause_.paused_rendered_once_ || stepped_now || seek_landed ||
        screenshot_pending_.load() ||
        needs_repaint_.load() || osd_changed ||
        subtitle_renderer_.isOsdBitmapDirty() ||
        size_changed || bar_changed || overdue;
    if (!must_render) {
        // 同上：落点帧在等队列（或刚弹出），用 5ms 轮询，
        // 不用 100ms 兜底节拍（33ms 连发会把多拍合并成一拍）。
        const bool waiting = pause_.paused_seek_frame_pending_.load();
        std::this_thread::sleep_for(std::chrono::milliseconds(
            (waiting || seek_landed) ? 5 : 100));
        return;
    }
    pause_.paused_rendered_once_ = true;
    pause_.paused_last_render_ = cur_now;
    pause_.paused_last_w_ = renderer_.getWidth();
    pause_.paused_last_h_ = renderer_.getHeight();

    // 整段改走 IRenderer：env 门控 + GPU 私件的两层判断都在实现里
    if (renderer_.gpuPathActive()) {
        AVFrame* frame_ref = nullptr;
        {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                frame_ref = av_frame_alloc();
                if (frame_ref) av_frame_ref(frame_ref, last_video_frame_);
            }
        }
        if (frame_ref) {
            renderer_.setOverlayPausedFlag(false);
            renderer_.render(frame_ref);
            renderer_.setOverlayPausedFlag(true);
            av_frame_free(&frame_ref);
        } else {
            // 没有定格底图：这拍只剩覆盖层，D3D11 FLIP_DISCARD 的
            // 后备缓冲内容未定义（用户看到黑屏）。计数供门禁断言"暂停切档不黑屏"。
            paused_base_missing_.fetch_add(1, std::memory_order_relaxed);
        }

        // "仅视频"截图：暂停路径同样跳过字幕/OSD/控制栏绘制。
        const bool no_overlay = screenshot_no_overlay_.load(std::memory_order_relaxed);
        double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
        if (!no_overlay) {
            subtitle_renderer_.render(current_time);
            renderer_.drawSubtitles(subtitle_renderer_.getAssImageList());
            composeBitmapSubtitleLayer();   // 位图字幕层（PGS/VobSub，文本字幕优先）

            subtitle_renderer_.renderOsdToTexture(nullptr,
                                                  renderer_.getWidth(),
                                                  renderer_.getHeight());
            if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                                  subtitle_renderer_.getOsdBitmapWidth(),
                                  subtitle_renderer_.getOsdBitmapHeight(),
                                  subtitle_renderer_.isOsdBitmapDirty())) {
                subtitle_renderer_.clearOsdUploadPending();
            }
            // 暂停态控制条（含菜单/拖动预览）：画在截图之前，截图包含 UI
            if (bar_visible) {
                int bw = 0, bh = 0;
                const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
                if (bmp && renderer_.drawProgress(
                               const_cast<unsigned char*>(bmp), bw, bh,
                               control_host_.bar().dirty())) {
                    control_host_.bar().clearDirty();
                }
            }
        }
        pause_.paused_bar_drawn_ = bar_visible;
        consumePendingScreenshot();   // 暂停时也要能截图（swap 前，内容有效）
        renderer_.swapWindow();  // swap 走窗口系统（GL 路径）
    } else {
        double current_time = getCurrentTime();  // 字幕时间轴=绝对媒体时间
        subtitle_renderer_.render(current_time);
        subtitle_renderer_.renderTo(renderer_.getSdlRenderer(),
                                   renderer_.getWidth(),
                                   renderer_.getHeight());
        pause_.paused_bar_drawn_ = bar_visible;
        consumePendingScreenshot();   // 软件路径同样给反馈（截不成会明说"截图失败"）
        SDL_RenderPresent(renderer_.getSdlRenderer());
    }
    if (seek_prof_enabled_) {
        finishSeekProfile("paused");   // 暂停态 seek 的落点帧已上屏
    }

    // 刚显示落点帧（或还有一拍在等）时快速回到顶部轮询；
    // 静止暂停仍保持 100ms 兜底节拍（#47 的"不空转"语义不变）。
    std::this_thread::sleep_for(std::chrono::milliseconds(
        (seek_landed || pause_.paused_seek_frame_pending_.load()) ? 5 : 100));
}

}} // namespace jishi::pipeline
