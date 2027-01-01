#include "ui/control_bar.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace jishi {
namespace ui {

namespace {

// 5x7 点阵（每行低 5 位，MSB 在左）：数字 + 常用标点
const uint8_t kGlyphBase[][7] = {
    {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E},  // 0
    {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E},  // 1
    {0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F},  // 2
    {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E},  // 3
    {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02},  // 4
    {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E},  // 5
    {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E},  // 6
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08},  // 7
    {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E},  // 8
    {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C},  // 9
    {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00},  // :
    {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10},  // /
    {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00},  // space
    {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00},  // -
};

// A-Z（菜单行要显示轨道名/语言码，只有数字画不出来）
const uint8_t kGlyphAlpha[][7] = {
    {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // A
    {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E},  // B
    {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E},  // C
    {0x1E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x1E},  // D
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F},  // E
    {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10},  // F
    {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0E},  // G
    {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11},  // H
    {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E},  // I
    {0x07, 0x02, 0x02, 0x02, 0x02, 0x12, 0x0C},  // J
    {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11},  // K
    {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F},  // L
    {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11},  // M
    {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11},  // N
    {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // O
    {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10},  // P
    {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D},  // Q
    {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11},  // R
    {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E},  // S
    {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04},  // T
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E},  // U
    {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04},  // V
    {0x11, 0x11, 0x11, 0x15, 0x15, 0x15, 0x0A},  // W
    {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11},  // X
    {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04},  // Y
    {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F},  // Z
};

const uint8_t kGlyphDot[7]    = {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C};
const uint8_t kGlyphLParen[7] = {0x02, 0x04, 0x08, 0x08, 0x08, 0x04, 0x02};
const uint8_t kGlyphRParen[7] = {0x08, 0x04, 0x02, 0x02, 0x02, 0x04, 0x08};
const uint8_t kGlyphPlus[7]   = {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00};
const uint8_t kGlyphUnder[7]  = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F};

const uint8_t* glyphFor(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    if (c >= '0' && c <= '9') return kGlyphBase[c - '0'];
    if (c >= 'A' && c <= 'Z') return kGlyphAlpha[c - 'A'];
    switch (c) {
        case ':': return kGlyphBase[10];
        case '/': return kGlyphBase[11];
        case '-': return kGlyphBase[13];
        case '.': return kGlyphDot;
        case '(': return kGlyphLParen;
        case ')': return kGlyphRParen;
        case '+': return kGlyphPlus;
        case '_': return kGlyphUnder;
        default:  return kGlyphBase[12];
    }
}

void formatClock(double sec, char* out, size_t cap) {
    if (sec < 0 || !std::isfinite(sec)) {
        std::snprintf(out, cap, "--:--");
        return;
    }
    long long t = (long long)(sec + 0.5);
    const long long h = t / 3600;
    const long long m = (t % 3600) / 60;
    const long long s = t % 60;
    if (h > 0) {
        std::snprintf(out, cap, "%lld:%02lld:%02lld", h, m, s);
    } else {
        std::snprintf(out, cap, "%02lld:%02lld", m, s);
    }
}

}  // namespace

std::string ControlBar::menuLabel(const std::string& raw, size_t max_chars) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), max_chars * 4));
    size_t chars = 0;
    // 文字走 libass 时保留 UTF-8 原名（中文频道名不再变 ?）；
    // 回退点阵字体时才逐码点替换成 '?'，保证点阵字体下不画豆腐块。
    const bool unicode_ok = (bool)text_render_;
    for (size_t i = 0; i < raw.size() && chars < max_chars;) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x80) {
            if (c >= 32 && c < 127) {
                out.push_back((char)c);
                ++chars;
            } else if (c == '\t') {
                out.push_back(' ');
                ++chars;
            }
            ++i;
            continue;
        }
        size_t len = 1;
        if ((c & 0xE0) == 0xC0) len = 2;
        else if ((c & 0xF0) == 0xE0) len = 3;
        else if ((c & 0xF8) == 0xF0) len = 4;
        if (i + len > raw.size()) break;
        if (unicode_ok) {
            out.append(raw, i, len);
        } else {
            out.push_back('?');
        }
        i += len;
        ++chars;
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.empty()) out = "?";
    return out;
}

std::string ControlBar::speedLabel(double speed) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.2fx", speed);
    std::string s(buf);
    size_t x = s.find('x');
    while (x != std::string::npos && x > 3 && s[x - 1] == '0' && s[x - 2] != '.') {
        s.erase(x - 1, 1);
        --x;
    }
    return s;
}

void ControlBar::show(long long now_ms, long long hold_ms) {
    show_until_ms_ = now_ms + hold_ms;
    dirty_ = true;
}

void ControlBar::setTextRenderer(TextRenderFn fn) {
    text_render_ = std::move(fn);
    text_cache_.clear();
    playlist_text_w_ = -1;
    if (menu_ == kMenuPlaylist && win_w_ > 0 && win_h_ > 0) layoutCanvas();
    dirty_ = true;
}

void ControlBar::setTracks(const ControlBarTracks& tracks) {
    const bool changed = tracks.active_subtitle != tracks_.active_subtitle ||
                         tracks.active_audio != tracks_.active_audio ||
                         std::fabs(tracks.speed - tracks_.speed) > 0.001 ||
                         tracks.subtitles != tracks_.subtitles ||
                         tracks.audios != tracks_.audios;
    if (!changed) return;
    tracks_ = tracks;
    if (menu_ >= 0) {
        layoutCanvas();
    }
    dirty_ = true;
}

// 右键上下文菜单自定义项标签（input.conf MENU）：追加在默认动作行之后；
// 变化时保存，菜单正开着则重排重绘。
void ControlBar::setCustomMenuLabels(std::vector<std::string> labels) {
    if (labels == custom_menu_labels_) return;
    custom_menu_labels_ = std::move(labels);
    if (menu_ == kMenuContext) {
        layoutCanvas();
    }
    dirty_ = true;
}

// 播放列表快照：面板打开时即时刷新（含当前项绿点）
void ControlBar::setPlaylist(const ControlBarPlaylist& playlist) {
    const bool titles_changed = playlist.titles != playlist_.titles;
    if (!titles_changed && playlist.current == playlist_.current) {
        return;
    }
    playlist_ = playlist;
    if (titles_changed) {
        playlist_text_w_ = -1;
        // 只有真的换了清单才重建面板局部导航态；同一清单内换台由
        // playlist_sel_ 保持用户的键盘高亮，避免被 current 刷新拖回顶部。
        playlist_sel_ = -1;
        playlist_scroll_ = 0;
    }
    if (menu_ == kMenuPlaylist) {
        layoutCanvas();
    }
    dirty_ = true;
}

void ControlBar::setPreview(const unsigned char* rgba, int w, int h, double time_sec) {
    if (!rgba || w <= 0 || h <= 0) return;
    preview_pixels_.resize((size_t)w * h * 4);
    std::memcpy(preview_pixels_.data(), rgba, (size_t)w * h * 4);
    preview_w_ = w;
    preview_h_ = h;
    preview_time_ = time_sec;
    preview_valid_ = true;
    dirty_ = true;
}

void ControlBar::clearPreview() {
    if (!preview_valid_ && preview_pixels_.empty()) return;
    preview_valid_ = false;
    preview_pixels_.clear();
    preview_w_ = preview_h_ = 0;
    dirty_ = true;
}

void ControlBar::setPixelViewport(int drawable_w, int drawable_h) {
    if (drawable_w == drawable_w_ && drawable_h == drawable_h_) return;
    drawable_w_ = drawable_w;
    drawable_h_ = drawable_h;
    if (win_w_ > 0 && win_h_ > 0) layout(win_w_, win_h_);
    dirty_ = true;
}

void ControlBar::fillRect(int x, int y, int w, int h, unsigned char r,
                          unsigned char g, unsigned char b, unsigned char a) {
    if (w <= 0 || h <= 0 || canvas_h_ <= 0 || win_w_ <= 0) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(win_w_, x + w);
    const int y1 = std::min(canvas_h_, y + h);
    for (int yy = y0; yy < y1; ++yy) {
        unsigned char* row = pixels_.data() + ((size_t)yy * win_w_ + x0) * 4;
        for (int xx = x0; xx < x1; ++xx) {
            row[0] = r;
            row[1] = g;
            row[2] = b;
            row[3] = a;
            row += 4;
        }
    }
}

void ControlBar::blendRect(int x, int y, int w, int h, unsigned char r,
                           unsigned char g, unsigned char b, unsigned char a) {
    if (a == 0 || w <= 0 || h <= 0 || canvas_h_ <= 0 || win_w_ <= 0) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    const int x1 = std::min(win_w_, x + w);
    const int y1 = std::min(canvas_h_, y + h);
    const int ia = 255 - a;
    for (int yy = y0; yy < y1; ++yy) {
        unsigned char* p = pixels_.data() + ((size_t)yy * win_w_ + x0) * 4;
        for (int xx = x0; xx < x1; ++xx) {
            p[0] = (unsigned char)((p[0] * ia + r * a) / 255);
            p[1] = (unsigned char)((p[1] * ia + g * a) / 255);
            p[2] = (unsigned char)((p[2] * ia + b * a) / 255);
            p[3] = std::max(p[3], a);
            p += 4;
        }
    }
}

void ControlBar::blitRGBA(const unsigned char* src, int sw, int sh, const Rect& dst) {
    if (!src || sw <= 0 || sh <= 0 || dst.w <= 0 || dst.h <= 0) return;
    const int x0 = std::max(0, dst.x);
    const int y0 = std::max(0, dst.y);
    const int x1 = std::min(win_w_, dst.x + dst.w);
    const int y1 = std::min(canvas_h_, dst.y + dst.h);
    for (int yy = y0; yy < y1; ++yy) {
        const int sy = (yy - dst.y) * sh / dst.h;
        const unsigned char* srow = src + (size_t)sy * sw * 4;
        unsigned char* drow = pixels_.data() + ((size_t)yy * win_w_ + x0) * 4;
        for (int xx = x0; xx < x1; ++xx) {
            const int sx = (xx - dst.x) * sw / dst.w;
            const unsigned char* p = srow + (size_t)sx * 4;
            drow[0] = p[0];
            drow[1] = p[1];
            drow[2] = p[2];
            drow[3] = 255;
            drow += 4;
        }
    }
}

void ControlBar::drawText(const char* s, int x, int y, int scale,
                          unsigned char r, unsigned char g, unsigned char b,
                          int clip_right) {
    int cx = x;
    for (const char* p = s; *p; ++p, cx += 6 * scale) {
        if (clip_right >= 0 && cx >= clip_right) break;
        const uint8_t* gl = glyphFor(*p);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (gl[row] & (1 << (4 - col))) {
                    const int gx = cx + col * scale;
                    const int gw = (clip_right >= 0) ? std::min(scale, clip_right - gx)
                                                     : scale;
                    if (gw > 0) fillRect(gx, y + row * scale, gw, scale,
                                         r, g, b, 255);
                }
            }
        }
    }
}

// 文字位图（OSD 同源字体）：回调由管线注入，按 (文本,像素高) 缓存。
// 回调缺失/失败时回退到内置 5x7 点阵，保证 headless/单测仍可用。
const ControlBar::TextBitmap* ControlBar::textBitmap(const std::string& s, int px) {
    if (!text_render_ || s.empty() || px <= 0) return nullptr;
    const auto key = std::make_pair(s, px);
    auto it = text_cache_.find(key);
    if (it != text_cache_.end()) return &it->second;
    if (text_cache_.size() >= 128) text_cache_.clear();
    TextBitmap img;
    if (!text_render_(s, px, &img.rgba, &img.w, &img.h) ||
        img.w <= 0 || img.h <= 0) {
        return nullptr;
    }
    // 位图可能带透明上下留白：扫描真实墨迹行，绘制时按墨迹垂直居中。
    img.ink_top = 0;
    img.ink_bottom = img.h;
    int top = -1;
    int bottom = -1;
    for (int yy = 0; yy < img.h; ++yy) {
        const unsigned char* row =
            img.rgba.data() + (size_t)yy * (size_t)img.w * 4;
        bool any = false;
        for (int xx = 0; xx < img.w; ++xx) {
            if (row[(size_t)xx * 4 + 3] != 0) {
                any = true;
                break;
            }
        }
        if (any) {
            if (top < 0) top = yy;
            bottom = yy + 1;
        }
    }
    if (top >= 0 && bottom > top) {
        img.ink_top = top;
        img.ink_bottom = bottom;
    }
    auto ins = text_cache_.emplace(key, std::move(img));
    return &ins.first->second;
}

int ControlBar::stringWidth(const std::string& s, int px) {
    if (const TextBitmap* img = textBitmap(s, px)) return img->w;
    return textWidth(s, std::max(1, px / 7));
}

void ControlBar::blitAlpha(const unsigned char* src, int sw, int sh, int x, int y,
                           int clip_right) {
    if (!src || sw <= 0 || sh <= 0 || pixels_.empty()) return;
    const int x0 = std::max(0, x);
    const int y0 = std::max(0, y);
    int x1 = std::min(win_w_, x + sw);
    const int y1 = std::min(canvas_h_, y + sh);
    if (clip_right >= 0) x1 = std::min(x1, clip_right);
    if (x1 <= x0 || y1 <= y0) return;
    for (int yy = y0; yy < y1; ++yy) {
        const unsigned char* srow = src + (size_t)(yy - y) * sw * 4;
        unsigned char* drow = pixels_.data() + ((size_t)yy * win_w_ + x0) * 4;
        for (int xx = x0; xx < x1; ++xx) {
            const unsigned char* p = srow + (size_t)(xx - x) * 4;
            const int a = p[3];
            if (a != 0) {
                if (a == 255) {
                    drow[0] = p[0];
                    drow[1] = p[1];
                    drow[2] = p[2];
                    drow[3] = 255;
                } else {
                    const int ia = 255 - a;
                    drow[0] = (unsigned char)((p[0] * a + drow[0] * ia) / 255);
                    drow[1] = (unsigned char)((p[1] * a + drow[1] * ia) / 255);
                    drow[2] = (unsigned char)((p[2] * a + drow[2] * ia) / 255);
                    drow[3] = (unsigned char)(a + drow[3] * ia / 255);
                }
            }
            drow += 4;
        }
    }
}

void ControlBar::drawString(const std::string& s, int x, int y_center, int px,
                            int clip_right) {
    if (const TextBitmap* img = textBitmap(s, px)) {
        // 按墨迹中心对齐，而不是整张位图（含透明留白）的中心。
        const int ink_center = (img->ink_top + img->ink_bottom) / 2;
        blitAlpha(img->rgba.data(), img->w, img->h, x,
                  y_center - ink_center, clip_right);
        return;
    }
    const int scale = std::max(1, px / 7);
    drawText(s.c_str(), x, y_center - 7 * scale / 2, scale, 235, 235, 235,
             clip_right);
}

void ControlBar::noteSeekTarget(double t, long long now_ms) {
    pending_time_ = t;
    pending_until_ms_ = now_ms + 1200;
    pending_valid_ = true;
}

void ControlBar::resetSessionUi() {
    // 上一片残留的 seek 目标不能顶住新片首帧时间。
    // 注意：不能在这里清 playlist_sel_ —— 同一 M3U 内换台复用管线，面板仍开着，
    // 若把键盘高亮清成 -1，buildMenu() 会用尚未刷新的旧 playlist_.current 填回，
    // 用户按 Enter 选台后高亮/滚动窗口会被拖回旧当前项（常见于第一行）。
    // 真正的清单变更由 setPlaylist() 在 titles_changed 时重置导航态。
    pending_valid_ = false;
    pending_time_ = 0.0;
    pending_until_ms_ = 0;
    hover_row_ = -1;
    dirty_ = true;
}

void ControlBar::paint(int win_w, int win_h, bool paused, double pos, double dur,
                       int volume, long long now_ms) {
    (void)win_w;
    layoutCanvas();

    const size_t need = (size_t)win_w_ * (size_t)canvas_h_ * 4;
    if (pixels_.size() != need) pixels_.assign(need, 0);
    std::memset(pixels_.data(), 0, need);

    if (menu_ >= 0) {
        if (menu_ == kMenuPlaylist) {
            fillRect(0, 0, win_w_, bar_top_, 0, 0, 0, 70);   // 居中面板的压暗底
        }
        drawMenu();
    }
    if (menu_ < 0 && dragging_ && preview_valid_ && !preview_rect_.empty()) {
        drawPreview(pos, dur);
    }

    drawBar(paused, pos, dur, volume, now_ms);

    // 淡入淡出：统一缩 alpha（颜色不预乘）
    if (fade_alpha_ < 255) {
        for (size_t i = 3; i < need; i += 4) {
            pixels_[i] = (unsigned char)((pixels_[i] * fade_alpha_) / 255);
        }
    }
    dirty_ = true;
}

void ControlBar::drawBar(bool paused, double pos, double dur, int volume,
                         long long now_ms) {
    const double s = ui_scale_;
    auto px = [&](double v) { return (int)std::lround(v * s); };
    const int line = std::max(1, px(1));
    fillRect(0, bar_top_, win_w_, bar_h_, 0, 0, 0, 185);
    fillRect(0, bar_top_, win_w_, line, 90, 90, 90, 235);

    const double shown = dragging_
                             ? drag_time_
                             : (pending_valid_ ? pending_time_ : pos);
    display_time_ = shown;
    double frac = (dur > 0.0) ? shown / dur : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    char cur_s[24], dur_s[24], text[64];
    formatClock(shown, cur_s, sizeof(cur_s));
    formatClock(dur, dur_s, sizeof(dur_s));
    std::snprintf(text, sizeof(text), "%s | %s", cur_s, dur_s);
    drawString(text, time_x_, bar_top_ + bar_h_ / 2, textPx());

    const Rect play = atBar(play_);
    if (hover_ == 1) blendRect(play.x, play.y, play.w, play.h, 255, 255, 255, 36);
    drawPlayIcon(play, paused);

    const Rect track = atBar(track_);
    fillRect(track.x, track.y, track.w, track.h, 55, 55, 55, 210);
    const int played = (int)(track.w * frac);
    if (played > 0) {
        fillRect(track.x, track.y, played, track.h, 80, 200, 80, 235);
    }
    if (hover_ == 2 || dragging_) {
        blendRect(track.x, track.y - px(4), track.w, track.h + px(8),
                  255, 255, 255, 28);
        fillRect(track.x, track.y - px(4), track.w, line, 255, 255, 255, 90);
        fillRect(track.x, track.y + track.h + px(3), track.w, line,
                 255, 255, 255, 90);
    }
    const int knob_x = track.x + played;
    fillRect(knob_x - px(3), track.y - px(5), px(6), track.h + px(10),
             250, 250, 250, 255);

    const Rect vol = atBar(vol_);
    const int vol_icon = std::max(px(16), bar_h_ / 3);
    drawVolumeIcon(vol.x - px(24), bar_top_ + (bar_h_ - vol_icon) / 2, vol_icon);
    fillRect(vol.x, vol.y, vol.w, vol.h, 60, 60, 60, 210);
    const int v = std::max(0, std::min(150, volume));
    const int vw = (int)((float)vol.w * (float)v / 150.0f);
    if (vw > 0) fillRect(vol.x, vol.y, vw, vol.h, 200, 200, 200, 220);
    if (hover_ == 3) {
        blendRect(vol.x - px(4), vol.y - px(5), vol.w + px(8),
                  vol.h + px(10), 255, 255, 255, 28);
    }

    const Rect fs = atBar(fs_);
    if (hover_ == 4) blendRect(fs.x, fs.y, fs.w, fs.h, 255, 255, 255, 36);
    drawFullscreenIcon(fs);

    if (compact_) return;

    const Rect sub = atBar(sub_);
    const Rect aud = atBar(aud_);
    const Rect spd = atBar(spd_);
    const Rect shot = atBar(shot_);
    const Rect prev = atBar(prev_);
    const Rect next = atBar(next_);
    const Rect pl = atBar(pl_);

    if (hover_ == 9) blendRect(prev.x, prev.y, prev.w, prev.h, 255, 255, 255, 36);
    if (hover_ == 10) blendRect(next.x, next.y, next.w, next.h, 255, 255, 255, 36);
    if (hover_ == 11 || menu_ == kMenuPlaylist)
        blendRect(pl.x, pl.y, pl.w, pl.h, 255, 255, 255, 36);
    if (hover_ == 5 || menu_ == kMenuSubtitle)
        blendRect(sub.x, sub.y, sub.w, sub.h, 255, 255, 255, 36);
    if (hover_ == 6 || menu_ == kMenuAudio)
        blendRect(aud.x, aud.y, aud.w, aud.h, 255, 255, 255, 36);
    if (hover_ == 7 || menu_ == kMenuSpeed)
        blendRect(spd.x, spd.y, spd.w, spd.h, 255, 255, 255, 36);
    if (hover_ == 8 || now_ms < flash_until_ms_)
        blendRect(shot.x, shot.y, shot.w, shot.h, 255, 255, 255,
                  now_ms < flash_until_ms_ ? 90 : 36);

    drawPrevNextIcon(prev, false);
    drawPrevNextIcon(next, true);
    drawPlaylistIcon(pl);
    drawSubtitleIcon(sub);
    drawAudioIcon(aud);
    drawShotIcon(shot);
    {
        const std::string label = speedLabel(tracks_.speed);
        const int lw = stringWidth(label, textPx());
        drawString(label, spd.x + (spd.w - lw) / 2, spd.y + spd.h / 2, textPx());
    }
}

void ControlBar::paintRow(const MenuRow& row, bool hover) {
    const double s = ui_scale_;
    auto px = [&](double v) { return (int)std::lround(v * s); };
    // 键盘高亮：比悬停更明显的一层底色；当前项仍由左侧绿点标识
    const bool selected = (menu_ == kMenuPlaylist && row.index >= 0 &&
                           row.index == playlist_sel_);
    if (selected) {
        blendRect(row.rc.x, row.rc.y, row.rc.w, row.rc.h, 255, 255, 255, 52);
    } else if (hover) {
        blendRect(row.rc.x, row.rc.y, row.rc.w, row.rc.h, 255, 255, 255, 28);
    }
    if (row.active) {
        fillRect(row.rc.x + px(4), row.rc.y + (row.rc.h - px(8)) / 2,
                 px(4), px(8), 80, 200, 80, 255);
    }
    drawString(row.text, row.rc.x + px(14), row.rc.y + row.rc.h / 2, textPx(),
               row.rc.x + row.rc.w);
}

void ControlBar::drawMenu() {
    fillRect(menu_rect_.x, menu_rect_.y, menu_rect_.w, menu_rect_.h,
             0, 0, 0, 232);
    fillRect(menu_rect_.x, menu_rect_.y, menu_rect_.w, 1, 90, 90, 90, 235);
    fillRect(menu_rect_.x, menu_rect_.y + menu_rect_.h - 1, menu_rect_.w, 1,
             90, 90, 90, 235);
    fillRect(menu_rect_.x, menu_rect_.y, 1, menu_rect_.h, 90, 90, 90, 235);
    fillRect(menu_rect_.x + menu_rect_.w - 1, menu_rect_.y, 1, menu_rect_.h,
             90, 90, 90, 235);
    if (menu_ == kMenuPlaylist) {
        // 标题栏 + 右上角关闭叉
        fillRect(menu_rect_.x, menu_rect_.y, menu_rect_.w, header_h_,
                 22, 22, 22, 245);
        fillRect(menu_rect_.x, menu_rect_.y + header_h_ - 1, menu_rect_.w, 1,
                 90, 90, 90, 235);
        // 标题与可见范围文本在 layoutCanvas 里算好；标题裁到范围/叉左侧，
        // 保证两串数字在窄窗口下也不会互相覆盖。
        const int range_w = header_range_.empty()
                                ? 0
                                : stringWidth(header_range_, textPx());
        const int range_x = close_rect_.x - menu_pad_ - range_w;
        const int title_clip = header_range_.empty() ? close_rect_.x - menu_pad_
                                                     : range_x - menu_pad_;
        drawString(header_text_, menu_rect_.x + menu_pad_,
                   menu_rect_.y + header_h_ / 2, textPx(), title_clip);
        if (hover_close_) {
            blendRect(close_rect_.x, close_rect_.y, close_rect_.w,
                      close_rect_.h, 255, 255, 255, 40);
        }
        // 可见范围提示：100+ 频道时告诉用户现在看到的是哪一段
        if (!header_range_.empty()) {
            drawString(header_range_, range_x, menu_rect_.y + header_h_ / 2,
                       textPx());
        }
        const int t = std::max(2, close_rect_.w / 10);
        for (int i = 0; i < close_rect_.w; ++i) {
            fillRect(close_rect_.x + i, close_rect_.y + i, t, 1, 225, 225, 225, 255);
            fillRect(close_rect_.x + close_rect_.w - 1 - i, close_rect_.y + i,
                     t, 1, 225, 225, 225, 255);
        }
    }
    for (size_t i = 0; i < menu_rows_.size(); ++i) {
        paintRow(menu_rows_[i], (int)i == hover_row_);
    }
    // 滚动条（画在行之上，避免被行背景盖住）
    if (menu_ == kMenuPlaylist && !sb_track_.empty()) {
        fillRect(sb_track_.x, sb_track_.y, sb_track_.w, sb_track_.h,
                 255, 255, 255, 22);
        const unsigned char c = sb_drag_ ? 235 : 185;
        fillRect(sb_thumb_.x, sb_thumb_.y, sb_thumb_.w, sb_thumb_.h,
                 c, c, c, 210);
    }
}

void ControlBar::drawPreview(double pos, double dur) {
    (void)pos;
    (void)dur;
    const int b = std::max(1, (int)std::lround(ui_scale_));
    const Rect box = expand(preview_rect_, b);
    fillRect(box.x, box.y, box.w, box.h, 0, 0, 0, 220);
    blitRGBA(preview_pixels_.data(), preview_w_, preview_h_, preview_rect_);
    fillRect(box.x, box.y, box.w, b, 110, 110, 110, 235);
    fillRect(box.x, box.y + box.h - b, box.w, b, 110, 110, 110, 235);
    fillRect(box.x, box.y, b, box.h, 110, 110, 110, 235);
    fillRect(box.x + box.w - b, box.y, b, box.h, 110, 110, 110, 235);

    char t[24];
    formatClock(drag_time_, t, sizeof(t));
    fillRect(preview_label_.x, preview_label_.y, preview_label_.w,
             preview_label_.h, 0, 0, 0, 225);
    const int tw = stringWidth(t, textPx());
    drawString(t, preview_label_.x + (preview_label_.w - tw) / 2,
               preview_label_.y + preview_label_.h / 2, textPx());
}

const unsigned char* ControlBar::bitmap(int* w, int* h) const {
    if (fade_alpha_ <= 0 || pixels_.empty()) return nullptr;
    if (w) *w = win_w_;
    if (h) *h = canvas_h_;
    return pixels_.data();
}

}  // namespace ui
}  // namespace jishi
