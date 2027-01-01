#include "core/subtitle/bitmap_subtitle_decoder.h"

#include "util/log.h"

extern "C" {
#include <libavutil/mathematics.h>
}

namespace jishi {
namespace subtitle {

bool BitmapSubtitleDecoder::open(AVFormatContext* fmt, int stream_index) {
    std::lock_guard<std::mutex> lk(mu_);
    closeLocked();
    if (!fmt || !fmt->streams || stream_index < 0 ||
        stream_index >= static_cast<int>(fmt->nb_streams) ||
        !fmt->streams[stream_index]) {
        return false;
    }
    AVStream* st = fmt->streams[stream_index];
    if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE ||
        !isBitmapSubtitleCodec(st->codecpar->codec_id)) {
        return false;
    }
    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
        avcodec_free_context(&ctx);
        return false;
    }
    ctx->pkt_timebase = st->time_base;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        return false;
    }
    ctx_ = ctx;
    time_base_ = st->time_base;
    return true;
}

void BitmapSubtitleDecoder::close() {
    std::lock_guard<std::mutex> lk(mu_);
    closeLocked();
}

void BitmapSubtitleDecoder::closeLocked() {
    if (ctx_) {
        avcodec_free_context(&ctx_);
        ctx_ = nullptr;
    }
    time_base_ = {0, 1};
}

void BitmapSubtitleDecoder::flush() {
    std::lock_guard<std::mutex> lk(mu_);
    if (ctx_) avcodec_flush_buffers(ctx_);
}

bool BitmapSubtitleDecoder::decode(const AVPacket* pkt, std::vector<BitmapSubEvent>* out,
                                   bool* got_any) {
    std::lock_guard<std::mutex> lk(mu_);
    if (got_any) *got_any = false;
    if (!ctx_ || !pkt || !out) return false;
    AVSubtitle sub;
    std::memset(&sub, 0, sizeof(sub));
    int got = 0;
    const int ret = avcodec_decode_subtitle2(ctx_, &sub, &got, pkt);
    if (ret < 0) {
        return false;  // 坏包：跳过，不影响后续
    }
    if (!got) {
        return true;
    }

    // 时间基准：sub.pts 单位 AV_TIME_BASE；缺失时回退包时间戳按流时基换算
    double base = 0.0;
    bool has_base = false;
    if (sub.pts != AV_NOPTS_VALUE) {
        base = static_cast<double>(sub.pts) / static_cast<double>(AV_TIME_BASE);
        has_base = true;
    } else if (pkt->pts != AV_NOPTS_VALUE && time_base_.num > 0) {
        base = static_cast<double>(pkt->pts) * av_q2d(time_base_);
        has_base = true;
    }
    if (!has_base) {
        avsubtitle_free(&sub);
        return true;
    }

    BitmapSubEvent ev;
    if (bitmapSubEventFromAVSubtitle(sub, base, &ev)) {
        out->push_back(std::move(ev));
        if (got_any) *got_any = true;
    }
    avsubtitle_free(&sub);
    return true;
}

bool decodeVobSubFile(const std::string& idx_path,
                      std::vector<BitmapSubEvent>* out) {
    if (!out || idx_path.empty()) return false;
    out->clear();
    AVFormatContext* fmt = nullptr;
    const AVInputFormat* vf = av_find_input_format("vobsub");
    if (avformat_open_input(&fmt, idx_path.c_str(), vf, nullptr) < 0 || !fmt) {
        if (fmt) avformat_close_input(&fmt);
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    int stream_idx = -1;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        if (st && st->codecpar &&
            st->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE &&
            st->codecpar->codec_id == AV_CODEC_ID_DVD_SUBTITLE) {
            stream_idx = static_cast<int>(i);
            break;
        }
    }
    if (stream_idx < 0) {
        avformat_close_input(&fmt);
        return false;
    }
    BitmapSubtitleDecoder dec;
    if (!dec.open(fmt, stream_idx)) {
        avformat_close_input(&fmt);
        return false;
    }
    AVPacket* pkt = av_packet_alloc();
    if (!pkt) {
        dec.close();
        avformat_close_input(&fmt);
        return false;
    }
    std::vector<BitmapSubEvent> evs;
    while (av_read_frame(fmt, pkt) >= 0) {
        if (pkt->stream_index == stream_idx) {
            evs.clear();
            bool got = false;
            if (dec.decode(pkt, &evs, &got)) {
                for (auto& ev : evs) out->push_back(std::move(ev));
            }
        }
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    dec.close();
    avformat_close_input(&fmt);
    return true;
}

}}  // namespace jishi::subtitle
