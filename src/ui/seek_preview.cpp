#include "ui/seek_preview.h"
#include "core/config/mnp_env.h"

#include "common/mnp_open_policy.h"   // 协议白名单唯一出处（顶层 + 嵌套）

#include "util/log.h"
#include "util/thread_factory.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace jishi {
namespace ui {

namespace {

bool previewEnabled() {
    static const bool en = [] {
        const char* v = mnp_env("MNP_PREVIEW");
        if (!v) return true;
        return !(v[0] == '0' && v[1] == 0);
    }();
    return en;
}

bool isLocalPath(const std::string& p) {
    return !p.empty() && p.find("://") == std::string::npos;
}

// 预览线程的时间预算：open/find_stream_info 单次 IO 5s、总截止 8s（与主链路的
// rw_timeout/看门狗同量级）；定位解码沿用既有的 1.5s 预算。
constexpr int kPreviewIOTimeoutMs = 5000;
constexpr int kPreviewOpenBudgetMs = 8000;
constexpr int kPreviewDecodeBudgetMs = 1500;
// 缩略图结果任一边上限（防止按宽高比放大时算出异常尺寸）。
constexpr int kPreviewMaxSide = 4096;
// 单帧解码像素上限（8192×8192）：解码库自身也会用这个值拒绝解压炸弹。
constexpr int64_t kPreviewMaxPixels = 8192LL * 8192LL;

}  // namespace

struct SeekPreview::Impl {
    std::thread th;
    std::mutex mu;
    std::condition_variable cv;
    bool stop = false;
    bool started = false;

    std::string source;
    bool has_req = false;
    double req_time = 0.0;
    unsigned long long req_gen = 0;
    // 本次代次由 clear()/setSource() 收口（无新请求）：在途解码返回走 stale 分支时
    // 不得再把 has_req 重新拉起，避免为已收口的目标多解一次；下一次 request() 复位。
    bool cleared = false;

    bool have_result = false;
    unsigned long long delivered_gen = 0;
    PreviewImage result;
    std::function<void()> abort_race_hook;
    std::atomic<bool> skip_chosen_ref{false};   // 仅测试注入：强制走 first_frame 回退

    // 以下只在工作线程里用
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    SwsContext* sws = nullptr;
    int vstream = -1;
    std::string opened;

    // 在途 IO 的中断控制：换源/关窗口置 abort_req，截止时间到了也中断。
    // 回调可能由解码库在任意 IO 边界调用，两个值都用原子量。
    std::atomic<bool> abort_req{false};
    std::atomic<long long> deadline_ms{0};
    std::atomic<int> inflight{0};   // 正在处理的请求数（诊断/测试用）

    ~Impl() { closeDecoder(); }

    static long long nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    void armDeadline(int ms) {
        deadline_ms.store(ms > 0 ? nowMs() + ms : 0, std::memory_order_relaxed);
    }

    // AVIO 中断回调：abort 优先，其次看本次操作的截止时间。
    static int interruptCb(void* opaque) {
        auto* self = static_cast<Impl*>(opaque);
        if (self->abort_req.load(std::memory_order_relaxed)) return 1;
        const long long dl = self->deadline_ms.load(std::memory_order_relaxed);
        if (dl > 0 && nowMs() > dl) return 1;
        return 0;
    }

    // 进入作用域即上截止时间，离开即撤销（避免空闲期误触发）。
    struct DeadlineScope {
        Impl* self;
        DeadlineScope(Impl* s, int ms) : self(s) { self->armDeadline(ms); }
        ~DeadlineScope() { self->armDeadline(0); }
    };

    void closeDecoder() {
        armDeadline(0);
        if (sws) { sws_freeContext(sws); sws = nullptr; }
        if (pkt) { av_packet_free(&pkt); pkt = nullptr; }
        if (frame) { av_frame_free(&frame); frame = nullptr; }
        if (dec) { avcodec_free_context(&dec); dec = nullptr; }
        if (fmt) { avformat_close_input(&fmt); fmt = nullptr; }
        vstream = -1;
        opened.clear();
    }

    bool openSource(const std::string& src) {
        if (fmt && opened == src) return true;
        closeDecoder();
        // 预览是独立线程：本地 MPD 可以指向远端分段，所以 open 与
        // find_stream_info 必须有 rw_timeout + 总截止，不能"只连不回"就无限等。
        // 换源/关窗口时 abort_req 会让回调立刻打断在途 IO。
        DeadlineScope budget(this, kPreviewOpenBudgetMs);
        fmt = avformat_alloc_context();
        if (!fmt) return false;
        fmt->interrupt_callback.callback = &Impl::interruptCb;
        fmt->interrupt_callback.opaque = this;

        // 协议白名单与主链路共用同一份（见 common/mnp_open_policy.h），
        // 本地解析出的嵌套引用不会越界到拼接类协议。
        AVDictionary* opts = nullptr;
        av_dict_set(&opts, "protocol_whitelist",
                    jishi::media::inputProtocolWhitelist(src).c_str(), 0);
        av_dict_set(&opts, "rw_timeout",
                    std::to_string(kPreviewIOTimeoutMs * 1000).c_str(), 0);  // µs
        const int rc = avformat_open_input(&fmt, src.c_str(), nullptr, &opts);
        av_dict_free(&opts);
        if (rc < 0) {
            // 失败时 avformat_open_input 已释放上下文并把 fmt 置空
            MNP_LOGD_STREAM_OUT("Seek", "open failed rc=" << rc << " src=" << src);
            return false;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
            MNP_LOGD_STREAM_OUT("Seek", "stream info failed src=" << src);
            closeDecoder();
            return false;
        }
        const AVCodec* codec = nullptr;
        vstream = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
        if (vstream < 0 || !codec || !fmt->streams[vstream]) {
            closeDecoder();
            return false;
        }
        dec = avcodec_alloc_context3(codec);
        if (!dec) { closeDecoder(); return false; }
        if (avcodec_parameters_to_context(dec, fmt->streams[vstream]->codecpar) < 0) {
            closeDecoder();
            return false;
        }
        dec->thread_count = 0;   // 交给 libavcodec 自选线程数
        dec->max_pixels = kPreviewMaxPixels;   // 解压炸弹上限（8192×8192）
        if (avcodec_open2(dec, codec, nullptr) < 0) {
            closeDecoder();
            return false;
        }
        frame = av_frame_alloc();
        pkt = av_packet_alloc();
        if (!frame || !pkt) {
            closeDecoder();
            return false;
        }
        opened = src;
        MNP_LOGD_STREAM_OUT("Seek", "opened " << src << " vstream=" << vstream);
        return true;
    }

    bool convert(AVFrame* f, double target, PreviewImage* out) {
        const int sw = f->width;
        const int sh = f->height;
        if (sw <= 0 || sh <= 0) return false;
        int dw = std::min(256, sw) & ~1;
        if (dw < 2) dw = 2;
        // 等比高度用 long long 算，结果尺寸再夹到 [2, 上限]，避免异常宽高比溢出。
        const long long dh_ll = (long long)dw * (long long)sh / (long long)sw;
        const int dh = (int)std::min<long long>(std::max<long long>(dh_ll & ~1LL, 2LL),
                                                kPreviewMaxSide);
        sws = sws_getCachedContext(sws, sw, sh, (AVPixelFormat)f->format, dw, dh,
                                   AV_PIX_FMT_RGBA, SWS_BILINEAR, nullptr, nullptr,
                                   nullptr);
        if (!sws) return false;
        out->rgba.resize((size_t)dw * (size_t)dh * 4);
        uint8_t* dst[4] = {out->rgba.data(), nullptr, nullptr, nullptr};
        int dst_stride[4] = {dw * 4, 0, 0, 0};
        sws_scale(sws, f->data, f->linesize, 0, sh, dst, dst_stride);
        out->width = dw;
        out->height = dh;
        out->time = target;
        return true;
    }

    bool decodeAt(const std::string& src, double target, PreviewImage* out) {
        if (!previewEnabled() || !isLocalPath(src)) return false;
        if (!openSource(src)) return false;

        // 定位/读包阶段同样受截止时间约束（本地 MPD 的分段读取也在其中）。
        DeadlineScope budget(this, kPreviewDecodeBudgetMs);
        const AVStream* st = fmt->streams[vstream];
        const double tb = av_q2d(st->time_base);
        if (tb <= 0.0) return false;
        if (!std::isfinite(target) || target < 0.0) target = 0.0;
        const int64_t ts = (int64_t)(target / tb);
        if (av_seek_frame(fmt, vstream, ts, AVSEEK_FLAG_BACKWARD) < 0) {
            MNP_LOGD_STREAM_OUT("Seek", "seek failed at " << target);
            return false;
        }
        avcodec_flush_buffers(dec);

        // 回退 seek 只保证落在目标之前的关键帧：必须继续解码推进，选出真实媒体
        // 时间最接近 target 的帧（而不是直接把关键帧画面标成 target 返回）。
        AVFrame* chosen = av_frame_alloc();
        AVFrame* first_frame = av_frame_alloc();
        if (!chosen || !first_frame) {
            if (chosen) av_frame_free(&chosen);
            if (first_frame) av_frame_free(&first_frame);
            return false;
        }
        bool have_chosen = false, have_first = false;
        double best_err = 1e30, chosen_sec = target, first_sec = target;

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(kPreviewDecodeBudgetMs);
        auto consider = [&](AVFrame* f) {
            const int64_t raw_ts =
                (f->best_effort_timestamp != AV_NOPTS_VALUE) ? f->best_effort_timestamp : f->pts;
            if (raw_ts == AV_NOPTS_VALUE) return false;   // 无 PTS 帧：继续向后找带时间的帧
            const double fsec = (double)raw_ts * tb;
            if (!std::isfinite(fsec)) return false;
            if (!have_first) {
                if (av_frame_ref(first_frame, f) == 0) {
                    have_first = true;
                    first_sec = fsec;
                }
            }
            const double err = std::fabs(fsec - target);
            if (!skip_chosen_ref.load(std::memory_order_relaxed) &&
                (!have_chosen || err < best_err)) {
                if (av_frame_ref(chosen, f) == 0) {
                    have_chosen = true;
                    best_err = err;
                    chosen_sec = fsec;
                }
            }
            return fsec >= target - 1e-3;   // 帧按呈现序出队：到达或刚越过目标即可停
        };

        int packets = 0;
        bool eof = false;
        bool done = false;
        while (!done && packets < 600 &&
               std::chrono::steady_clock::now() < deadline) {
            const int r = av_read_frame(fmt, pkt);
            if (r < 0) { eof = true; break; }
            if (pkt->stream_index != vstream) {
                av_packet_unref(pkt);
                continue;
            }
            ++packets;
            int sr = avcodec_send_packet(dec, pkt);
            if (sr == AVERROR(EAGAIN)) {
                for (;;) {
                    const int rr = avcodec_receive_frame(dec, frame);
                    if (rr == AVERROR(EAGAIN) || rr < 0) break;
                    done = consider(frame);
                    av_frame_unref(frame);
                    if (done) break;
                }
                if (!done) {
                    sr = avcodec_send_packet(dec, pkt);
                }
            }
            av_packet_unref(pkt);
            if (sr < 0 && sr != AVERROR(EAGAIN)) continue;
            while (!done) {
                const int rr = avcodec_receive_frame(dec, frame);
                if (rr == AVERROR(EAGAIN)) break;
                if (rr < 0) { eof = true; break; }
                done = consider(frame);
                av_frame_unref(frame);
            }
        }
        AVFrame* out_frame = nullptr;
        double out_time = target;
        if (have_chosen) {
            out_frame = chosen;
            out_time = chosen_sec;
        } else if (have_first) {
            out_frame = first_frame;
            out_time = first_sec;   // 回退帧也报告其真实 PTS，不冒充 target
        }
        const bool ok = out_frame ? convert(out_frame, out_time, out) : false;
        av_frame_free(&chosen);
        av_frame_free(&first_frame);
        (void)eof;
        return ok;
    }

    void run() {
        for (;;) {
            double target = 0.0;
            unsigned long long gen = 0;
            std::string src;
            std::function<void()> wake_hook;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stop || has_req; });
                if (stop) return;
                target = req_time;
                gen = req_gen;
                src = source;
                has_req = false;
                // 新请求开始：清掉上一次的中断标记，必须在持锁下进行，避免覆盖
                // 并发 setSource()/析构刚置上的 true（否则在途 IO 无法被及时打断）。
                abort_req.store(false, std::memory_order_relaxed);
                wake_hook = abort_race_hook;
            }
            if (wake_hook) wake_hook();
            if (src.empty()) continue;

            inflight.fetch_add(1, std::memory_order_relaxed);
            PreviewImage img;
            const bool ok = decodeAt(src, target, &img);
            inflight.fetch_sub(1, std::memory_order_relaxed);

            std::unique_lock<std::mutex> lk(mu);
            if (stop) return;
            if (ok) {
                // 拖动仍在继续且目标已大幅移开 ⇒ 这张图太旧，丢了重解最新的；
                // 【复审修复】源/代次已变（切台、换片）也必须丢——旧片缩略图
                // 会被当成新片结果发布（旧实现只比目标时间，gen 是 (void)）。
                const bool stale = std::fabs(req_time - target) > 1.5 ||
                                   gen != req_gen || src != source;
                if (!stale) {
                    // result.time 保留 convert 写入的真实帧媒体时间（与缩略图内容一致），
                    // 不强行改写成 target。
                    result = std::move(img);
                    have_result = true;
                    (void)gen;
                } else if (!cleared) {
                    has_req = true;   // 立即为最新目标再解一次
                }
            }
            lk.unlock();
            cv.notify_all();
        }
    }

    void ensureThread() {
        if (started) return;
        started = true;
        th = util::ThreadFactory::create([this] { run(); });
    }
};

SeekPreview::SeekPreview() : impl_(new Impl()) {}

SeekPreview::~SeekPreview() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
    }
    // 关窗口路径：打断在途 open/read，join 不被"只连不回"的输入拖住。
    impl_->abort_req.store(true, std::memory_order_relaxed);
    impl_->cv.notify_all();
    if (impl_->th.joinable()) impl_->th.join();
}

bool SeekPreview::idleForTest() const {
    return impl_->inflight.load(std::memory_order_relaxed) == 0;
}

bool SeekPreview::hasReqForTest() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->has_req;
}

bool SeekPreview::clearedForTest() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return impl_->cleared;
}

void SeekPreview::setAbortRaceHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->abort_race_hook = std::move(hook);
}

void SeekPreview::setChosenRefFailForTest(bool fail) {
    impl_->skip_chosen_ref.store(fail, std::memory_order_relaxed);
}

bool SeekPreview::enabled() const {
    std::lock_guard<std::mutex> lk(impl_->mu);
    return previewEnabled() && isLocalPath(impl_->source) && !impl_->source.empty();
}

void SeekPreview::setSource(const std::string& path) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (impl_->source == path) return;
    impl_->source = path;
    impl_->has_req = false;
    impl_->have_result = false;
    ++impl_->req_gen;
    impl_->cleared = true;
    // 换源：打断旧源上可能正在阻塞的 open/read（新请求开始时会清掉标记）。
    impl_->abort_req.store(true, std::memory_order_relaxed);
    impl_->ensureThread();
    impl_->cv.notify_all();
}

void SeekPreview::request(double seconds) {
    if (!previewEnabled()) return;
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!isLocalPath(impl_->source)) return;
    if (impl_->has_req && std::fabs(seconds - impl_->req_time) < 0.05) return;
    impl_->req_time = seconds;
    impl_->has_req = true;
    impl_->cleared = false;
    ++impl_->req_gen;
    impl_->ensureThread();
    impl_->cv.notify_all();
}

void SeekPreview::clear() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->has_req = false;
    impl_->have_result = false;
    ++impl_->req_gen;
    impl_->cleared = true;
}

bool SeekPreview::fetch(PreviewImage* out) {
    std::lock_guard<std::mutex> lk(impl_->mu);
    if (!impl_->have_result || !out) return false;
    *out = impl_->result;
    impl_->have_result = false;
    return true;
}

}  // namespace ui
}  // namespace jishi
