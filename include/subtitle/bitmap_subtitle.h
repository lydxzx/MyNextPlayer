#ifndef JISHI_SUBTITLE_BITMAP_SUBTITLE_H
#define JISHI_SUBTITLE_BITMAP_SUBTITLE_H

// 位图字幕（PGS / VobSub / dvdsub 等）的时间轴与 RGBA 合成（纯逻辑，可单测）。
//
// 数据口径：
//   · 每个事件为解码器一次输出的快照（AVSubtitle 语义）：rects 为空 = 清屏；
//   · rects 的像素为 RGBA8（与 FFmpeg AVSubtitleRect 的 palette 内存序一致）；
//   · 显示规则（PGS 清屏模型）：取「最后一个 start <= t 的事件」；若该事件 rects
//     为空，或它带有明确 end（end > start）且 t >= end，则不显示；
//     否则显示该事件（end <= start 表示持续到下一个事件）。

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

namespace jishi {
namespace subtitle {

struct BitmapSubRect {
    int x = 0, y = 0, w = 0, h = 0;     // 视频坐标系（与解码输出一致）
    std::vector<uint8_t> rgba;          // w*h*4，RGBA8
};

struct BitmapSubEvent {
    double start = 0.0;                 // 秒
    double end = 0.0;                   // 秒；<= start 表示持续到下一事件
    std::vector<BitmapSubRect> rects;   // 空 = 清屏/无显示
    uint64_t generation = 0;            // 事件代际（Track::push 赋单调递增序号）
};

inline void bitmapsubBlendOver(uint8_t* dst, const uint8_t* src) {
    const unsigned sa = src[3];
    if (sa == 0) return;
    if (sa == 255) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 255;
        return;
    }
    const unsigned da = dst[3];
    // 标准 source-over（非预乘）：out_a = sa + da*(1-sa)
    const unsigned inv = 255u - sa;
    const unsigned out_a = sa + (da * inv + 127u) / 255u;
    if (out_a == 0) return;
    auto mix = [&](int s, int d) -> uint8_t {
        const unsigned num = (unsigned)s * sa * 255u + (unsigned)d * da * inv;
        return static_cast<uint8_t>((num / out_a + 127u) / 255u);
    };
    dst[0] = mix(src[0], dst[0]);
    dst[1] = mix(src[1], dst[1]);
    dst[2] = mix(src[2], dst[2]);
    dst[3] = static_cast<uint8_t>(out_a);
}

// 把事件里全部 rect 按比例映射到 dst_w×dst_h 全屏 RGBA（先清零）。
// 源坐标系按 src_w×src_h（视频编码尺寸）归一；最近邻采样。
inline void composeBitmapSubtitle(const BitmapSubEvent& ev, int src_w, int src_h,
                                  int dst_w, int dst_h, std::vector<uint8_t>* dst_rgba) {
    if (!dst_rgba) return;
    dst_rgba->assign(static_cast<size_t>(std::max(0, dst_w)) *
                         static_cast<size_t>(std::max(0, dst_h)) * 4u,
                     0);
    if (src_w <= 0 || src_h <= 0 || dst_w <= 0 || dst_h <= 0) return;
    const double sx_scale = (double)dst_w / (double)src_w;
    const double sy_scale = (double)dst_h / (double)src_h;
    for (const auto& r : ev.rects) {
        if (r.w <= 0 || r.h <= 0 ||
            r.rgba.size() < static_cast<size_t>(r.w) * static_cast<size_t>(r.h) * 4u) {
            continue;
        }
        int ox = (int)(r.x * sx_scale + 0.5);
        int oy = (int)(r.y * sy_scale + 0.5);
        int rw = (int)(r.w * sx_scale + 0.5);
        int rh = (int)(r.h * sy_scale + 0.5);
        if (rw <= 0 || rh <= 0) continue;
        for (int dy = 0; dy < rh; ++dy) {
            const int py = oy + dy;
            if (py < 0 || py >= dst_h) continue;
            const int sy = std::min(r.h - 1, (int)((long long)dy * r.h / rh));
            for (int dx = 0; dx < rw; ++dx) {
                const int px = ox + dx;
                if (px < 0 || px >= dst_w) continue;
                const int sx = std::min(r.w - 1, (int)((long long)dx * r.w / rw));
                const uint8_t* src = &r.rgba[((size_t)sy * r.w + sx) * 4];
                uint8_t* d = &(*dst_rgba)[((size_t)py * dst_w + px) * 4];
                bitmapsubBlendOver(d, src);
            }
        }
    }
}

class BitmapSubtitleTrack {
public:
    // 按 start 稳定插入（同 start 保留到达顺序）；超过上限时丢弃前一半旧事件。
    // 每次 push 赋唯一递增 generation，使同时间戳内容更新也能触发画布重合成。
    void push(BitmapSubEvent ev) {
        std::lock_guard<std::mutex> lk(mu_);
        ev.generation = next_gen_++;
        if (events_.size() >= 1024) {
            events_.erase(events_.begin(),
                          events_.begin() + static_cast<std::ptrdiff_t>(events_.size() / 2));
        }
        auto it = std::upper_bound(events_.begin(), events_.end(), ev.start,
                                   [](double s, const BitmapSubEvent& e) {
                                       return s < e.start;
                                   });
        events_.insert(it, std::move(ev));
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu_);
        events_.clear();
    }

    // 取 t 时刻应显示的事件（拷贝）。返回 false = 无位图字幕显示。
    bool activeAt(double t, BitmapSubEvent* out) const {
        std::lock_guard<std::mutex> lk(mu_);
        if (events_.empty() || !out) return false;
        auto it = std::upper_bound(events_.begin(), events_.end(), t,
                                   [](double s, const BitmapSubEvent& e) {
                                       return s < e.start;
                                   });
        if (it == events_.begin()) return false;
        --it;
        if (it->rects.empty()) return false;             // 清屏事件
        if (it->end > it->start && t >= it->end) return false;  // 明确结束时间
        *out = *it;
        return true;
    }

    size_t size() const {
        std::lock_guard<std::mutex> lk(mu_);
        return events_.size();
    }

private:
    mutable std::mutex mu_;
    std::vector<BitmapSubEvent> events_;
    uint64_t next_gen_ = 1;
};

}}  // namespace jishi::subtitle

#endif  // JISHI_SUBTITLE_BITMAP_SUBTITLE_H
