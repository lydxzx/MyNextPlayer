#ifndef JISHI_SUBTITLE_BITMAP_DECODER_H
#define JISHI_SUBTITLE_BITMAP_DECODER_H

// 内嵌位图字幕流解码（PGS / VobSub-dvdsub / DVB 等）：
// 用 FFmpeg 字幕解码器把压缩包解成 AVSubtitle，转成 BitmapSubEvent（RGBA rect）。
// 解码器内部状态（AVCodecContext）由互斥锁保护：demux 线程 decode，
// 渲染/seek 线程可并发 flush/close；渲染线程只读 BitmapSubtitleTrack。

#include "subtitle/bitmap_subtitle.h"

#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
}

namespace jishi {
namespace subtitle {

// 是否位图字幕编码（决定 demux 是否把该流交给位图字幕路径）
inline bool isBitmapSubtitleCodec(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        case AV_CODEC_ID_DVD_SUBTITLE:
        case AV_CODEC_ID_DVB_SUBTITLE:
        case AV_CODEC_ID_XSUB:
            return true;
        default:
            return false;
    }
}

class BitmapSubtitleDecoder {
public:
    BitmapSubtitleDecoder() = default;
    ~BitmapSubtitleDecoder() { close(); }
    BitmapSubtitleDecoder(const BitmapSubtitleDecoder&) = delete;
    BitmapSubtitleDecoder& operator=(const BitmapSubtitleDecoder&) = delete;

    bool open(AVFormatContext* fmt, int stream_index);
    void close();
    bool isOpen() const {
        std::lock_guard<std::mutex> lk(mu_);
        return ctx_ != nullptr;
    }

    // 解码一个包：成功返回 true（*got_any 表示是否产出事件）；事件追加进 out。
    bool decode(const AVPacket* pkt, std::vector<BitmapSubEvent>* out, bool* got_any);

    // seek/重连续：丢弃解码器内部状态（PGS 是状态机，需重新同步）
    void flush();

private:
    void closeLocked();  // 调用方已持 mu_

    mutable std::mutex mu_;
    AVCodecContext* ctx_ = nullptr;
    AVRational time_base_{0, 1};
};

// 纯转换：AVSubtitle → BitmapSubEvent（decode 与单测共用）。
// 时间口径（FFmpeg AVSubtitle 文档）：start/end_display_time 均相对包 pts（毫秒）；
//   start = base_sec + start_display_time/1000；
//   end_display_time > 0 时 end = base_sec + end_display_time/1000，否则 end = start
//   （持续到下一事件；PGS 清屏模型）。
// 位图布局（现代 FFmpeg pgssubdec/dvdsubdec）：
//   data[0] = 8-bit 调色板索引位图（linesize[0] 行距）
//   data[1] = 调色板，nb_colors 项 uint32（内存序 RGBA8）
// rects 为空 = 清屏事件（仍生成事件，start 生效）。
inline bool bitmapSubEventFromAVSubtitle(const AVSubtitle& sub, double base_sec,
                                         BitmapSubEvent* out) {
    if (!out) return false;
    BitmapSubEvent ev;
    ev.start = base_sec + static_cast<double>(sub.start_display_time) / 1000.0;
    if (sub.end_display_time > 0) {
        ev.end = base_sec + static_cast<double>(sub.end_display_time) / 1000.0;
        if (ev.end < ev.start) ev.end = ev.start;
    } else {
        ev.end = ev.start;
    }
    for (unsigned i = 0; i < sub.num_rects; ++i) {
        const AVSubtitleRect* r = sub.rects ? sub.rects[i] : nullptr;
        if (!r || r->type != SUBTITLE_BITMAP) continue;
        if (!r->data[0] || !r->data[1] || r->w <= 0 || r->h <= 0) continue;
        BitmapSubRect rect;
        rect.x = r->x;
        rect.y = r->y;
        rect.w = r->w;
        rect.h = r->h;
        rect.rgba.assign(static_cast<size_t>(r->w) * static_cast<size_t>(r->h) * 4u, 0);
        const uint32_t* pal = reinterpret_cast<const uint32_t*>(r->data[1]);
        const int max_colors = r->nb_colors > 0 ? r->nb_colors : 256;
        const int stride = r->linesize[0] > 0 ? r->linesize[0] : r->w;
        for (int y = 0; y < r->h; ++y) {
            const uint8_t* src = r->data[0] + static_cast<size_t>(y) * stride;
            uint8_t* dst = &rect.rgba[static_cast<size_t>(y) * rect.w * 4u];
            for (int x = 0; x < r->w; ++x) {
                const int idx = src[x];
                const uint32_t c = pal[idx < max_colors ? idx : 0];
                dst[x * 4 + 0] = static_cast<uint8_t>(c & 0xFF);
                dst[x * 4 + 1] = static_cast<uint8_t>((c >> 8) & 0xFF);
                dst[x * 4 + 2] = static_cast<uint8_t>((c >> 16) & 0xFF);
                dst[x * 4 + 3] = static_cast<uint8_t>((c >> 24) & 0xFF);
            }
        }
        ev.rects.push_back(std::move(rect));
    }
    *out = std::move(ev);
    return true;
}

// 外挂 VobSub（.idx + 同名 .sub）：用 FFmpeg vobsub demuxer 打开 .idx，
// 把全部 dvdsub 包一次性解码成位图事件（按 start 升序），供外挂位图字幕轨使用。
// 成功返回 true（事件可为空，例如空字幕文件）；打开/无字幕流/解码失败返回 false。
bool decodeVobSubFile(const std::string& idx_path, std::vector<BitmapSubEvent>* out);

}}  // namespace jishi::subtitle

#endif  // JISHI_SUBTITLE_BITMAP_DECODER_H
