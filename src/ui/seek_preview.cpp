#include "ui/seek_preview.h"
#include "core/config/mnp_env.h"

#include "util/log.h"

#include <algorithm>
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

    bool have_result = false;
    unsigned long long delivered_gen = 0;
    PreviewImage result;

    // 以下只在工作线程里用
    AVFormatContext* fmt = nullptr;
    AVCodecContext* dec = nullptr;
    AVFrame* frame = nullptr;
    AVPacket* pkt = nullptr;
    SwsContext* sws = nullptr;
    int vstream = -1;
    std::string opened;

    ~Impl() { closeDecoder(); }

    void closeDecoder() {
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
        if (avformat_open_input(&fmt, src.c_str(), nullptr, nullptr) < 0) {
            fmt = nullptr;
            return false;
        }
        if (avformat_find_stream_info(fmt, nullptr) < 0) {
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
        int dh = (int)((long long)dw * sh / sw) & ~1;
        if (dh < 2) dh = 2;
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

        const AVStream* st = fmt->streams[vstream];
        const double tb = av_q2d(st->time_base);
        if (tb <= 0.0) return false;
        const int64_t ts = (int64_t)(target / tb);
        if (av_seek_frame(fmt, vstream, ts, AVSEEK_FLAG_BACKWARD) < 0) {
            MNP_LOGD_STREAM_OUT("Seek", "seek failed at " << target);
            return false;
        }
        avcodec_flush_buffers(dec);

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        int packets = 0;
        while (packets < 120 && std::chrono::steady_clock::now() < deadline) {
            int r = av_read_frame(fmt, pkt);
            if (r < 0) return false;
            if (pkt->stream_index != vstream) {
                av_packet_unref(pkt);
                continue;
            }
            ++packets;
            const int sr = avcodec_send_packet(dec, pkt);
            av_packet_unref(pkt);
            if (sr < 0 && sr != AVERROR(EAGAIN)) continue;
            for (;;) {
                const int rr = avcodec_receive_frame(dec, frame);
                if (rr == AVERROR(EAGAIN)) break;
                if (rr < 0) return false;
                const bool ok = convert(frame, target, out);
                av_frame_unref(frame);
                return ok;
            }
        }
        return false;
    }

    void run() {
        for (;;) {
            double target = 0.0;
            unsigned long long gen = 0;
            std::string src;
            {
                std::unique_lock<std::mutex> lk(mu);
                cv.wait(lk, [&] { return stop || has_req; });
                if (stop) return;
                target = req_time;
                gen = req_gen;
                src = source;
                has_req = false;
            }
            if (src.empty()) continue;

            PreviewImage img;
            const bool ok = decodeAt(src, target, &img);

            std::unique_lock<std::mutex> lk(mu);
            if (stop) return;
            if (ok) {
                // 拖动仍在继续且目标已大幅移开 ⇒ 这张图太旧，丢了重解最新的；
                // 【复审修复】源/代次已变（切台、换片）也必须丢——旧片缩略图
                // 会被当成新片结果发布（旧实现只比目标时间，gen 是 (void)）。
                const bool stale = std::fabs(req_time - target) > 1.5 ||
                                   gen != req_gen || src != source;
                if (!stale) {
                    result = std::move(img);
                    result.time = target;
                    have_result = true;
                    (void)gen;
                } else {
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
        th = std::thread([this] { run(); });
    }
};

SeekPreview::SeekPreview() : impl_(new Impl()) {}

SeekPreview::~SeekPreview() {
    {
        std::lock_guard<std::mutex> lk(impl_->mu);
        impl_->stop = true;
    }
    impl_->cv.notify_all();
    if (impl_->th.joinable()) impl_->th.join();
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
    ++impl_->req_gen;
    impl_->ensureThread();
    impl_->cv.notify_all();
}

void SeekPreview::clear() {
    std::lock_guard<std::mutex> lk(impl_->mu);
    impl_->has_req = false;
    impl_->have_result = false;
    ++impl_->req_gen;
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
