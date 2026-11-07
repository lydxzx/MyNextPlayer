#include "ui/control_bar.h"
#include "core/config/mnp_env.h"

#include "util/log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>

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

// 【修改339】A-Z（菜单行要显示轨道名/语言码，只有数字画不出来）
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

bool controlBarEnabled() {
    static const bool en = [] {
        const char* v = mnp_env("MNP_CONTROLBAR");
        if (!v) return true;
        return !(v[0] == '0' && v[1] == 0);
    }();
    return en;
}

const double kSpeedSteps[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0};

}  // namespace

std::string ControlBar::menuLabel(const std::string& raw, size_t max_chars) {
    std::string out;
    out.reserve(std::min<size_t>(raw.size(), max_chars * 4));
    size_t chars = 0;
    // 【修改342】文字走 libass 时保留 UTF-8 原名（中文频道名不再变 ?）；
    // 回退点阵字体时才逐码点替换成 '?'，保证点阵字体下不画豆腐块。
    const bool unicode_ok = (bool)text_render_;
    for (size_t i = 0; i < raw.size() && chars < max_chars;) {
        unsigned char c = (unsigned char)raw[i];
        if (c < 0x80) {
            if (c >= 32 && c < 127) {
                out.push_back((char)c);
                ++chars;
            } else if (c == '	') {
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

// 【修改341】播放列表快照：面板打开时即时刷新（含当前项绿点）
void ControlBar::setPlaylist(const ControlBarPlaylist& playlist) {
    if (playlist.titles == playlist_.titles &&
        playlist.current == playlist_.current) {
        return;
    }
    playlist_ = playlist;
    if (menu_ == kMenuPlaylist) {
        layoutCanvas();
    }
    dirty_ = true;
}

int ControlBar::playlistMaxRows() const {
    const double s = ui_scale_;
    const int row_h = std::max((int)std::lround(20 * s),
                               textPx() + (int)std::lround(8 * s));
    const int avail = std::max(row_h * 3,
                               win_h_ - (int)std::lround(150 * s));
    return std::max(3, std::min(12, avail / row_h));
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

void ControlBar::layout(int win_w, int win_h) {
    win_w_ = win_w;
    win_h_ = win_h;
    // 【修改339】UI 尺寸以物理像素为准：视频坐标 / drawable = ui_scale
    const int phys_h = (drawable_h_ > 0) ? drawable_h_ : win_h;
    ui_scale_ = (phys_h > 0) ? (double)win_h / (double)phys_h : 1.0;
    if (ui_scale_ < 1.0) ui_scale_ = 1.0;   // 上采样窗口按 1:1 处理即可
    auto px = [&](double v) { return (int)std::lround(v * ui_scale_); };

    // 【修改341】更矮的条 + 更大的字：物理高度 clamp(H/18, 44..66)，
    // 字号按 16px 物理；边距缩到条高的 1/6，整体更紧凑协调。
    const int bar_phys = std::max(44, std::min(66, phys_h / 18));
    bar_h_ = std::max(px(38), px(bar_phys));
    const int m = std::max(px(8), (int)std::lround(bar_h_ / 6.0));
    margin_ = m;
    int btn = bar_h_ - 2 * m;
    if (btn < px(26)) btn = px(26);
    play_ = {m, (bar_h_ - btn) / 2, btn, btn};

    const int fs = std::max(px(22), (int)std::lround(btn * 4 / 5.0));
    fs_ = {win_w_ - m - fs, (bar_h_ - fs) / 2, fs, fs};

    const int volh = std::max(4, px(6));
    int volw = std::max(px(56), win_w_ / 12);
    if (volw > px(180)) volw = px(180);
    vol_ = {fs_.x - m - px(24) - volw, (bar_h_ - volh) / 2, volw, volh};

    text_scale_ = std::max(1, textPx() / 7);   // 仅回退点阵字体使用
    const int time_w = stringWidth("00:00 | 00:00:00", textPx());
    time_x_ = play_.x + play_.w + m;

    // 【修改342】按物理窗口宽度收纳，而不是按视频宽度：IPTV 720×576 频道
    // 曾把 compact_ 判真，字幕/音轨/倍速/截图/导航图标全部被收掉。
    // 先收次要按钮，导航三键保留到很窄为止。
    const int phys_w = (int)std::lround(win_w_ / ui_scale_);
    const bool narrow = (phys_w < 600);
    const bool tiny = (phys_w < 460);
    compact_ = tiny;
    const int ibtn = std::max(px(20), (int)std::lround(btn * 0.8));
    const int gap = std::max(px(4), m / 2);
    auto place = [&](Rect& r, int& right) {
        r = {right - ibtn, (bar_h_ - ibtn) / 2, ibtn, ibtn};
        right = r.x - gap;
    };
    int right = vol_.x - px(24) - m;
    if (!narrow) {
        place(shot_, right);
        const int spd_w = std::max(ibtn, stringWidth("1.0x", textPx()) + px(8));
        spd_ = {right - spd_w, (bar_h_ - ibtn) / 2, spd_w, ibtn};
        right = spd_.x - gap;
        place(aud_, right);
        place(sub_, right);
    } else {
        shot_ = {};
        spd_ = {};
        aud_ = {};
        sub_ = {};
    }
    if (!tiny) {
        place(pl_, right);      // 播放列表
        place(next_, right);    // 下一频道
        place(prev_, right);    // 上一频道
    } else {
        pl_ = {};
        next_ = {};
        prev_ = {};
    }

    const int track_x = time_x_ + time_w + m;
    const int track_right =
        prev_.empty() ? (vol_.x - px(24) - m) : (prev_.x - m);
    int track_w = track_right - track_x;
    const int track_h = std::max(4, px(5));
    if (track_w < px(40)) track_w = px(40);
    track_ = {track_x, (bar_h_ - track_h) / 2, track_w, track_h};

    // 【修改341】几何自证（debug）：E2E/门禁直接读真实布局，不再复制公式
    MNP_LOGD_STREAM_OUT("OSD", "layout bar_h=" << bar_h_ << " text_px="
                 << textPx() << " track=" << track_.x << "," << track_.y << ","
                 << track_.w << "," << track_.h << " prev=" << prev_.x << ","
                 << prev_.y << "," << prev_.w << "," << prev_.h << " next="
                 << next_.x << "," << next_.y << "," << next_.w << "," << next_.h
                 << " pl=" << pl_.x << "," << pl_.y << "," << pl_.w << ","
                 << pl_.h << " sub=" << sub_.x << "," << sub_.y << ","
                 << sub_.w << "," << sub_.h << " aud=" << aud_.x << ","
                 << aud_.y << "," << aud_.w << "," << aud_.h << " spd="
                 << spd_.x << "," << spd_.y << "," << spd_.w << "," << spd_.h
                 << " shot=" << shot_.x << "," << shot_.y << "," << shot_.w
                 << "," << shot_.h << " vol=" << vol_.x << "," << vol_.y << ","
                 << vol_.w << "," << vol_.h << " fs=" << fs_.x << "," << fs_.y
                 << "," << fs_.w << "," << fs_.h << " play=" << play_.x << ","
                 << play_.y << "," << play_.w << "," << play_.h
                 << " win=" << win_w_ << "x" << win_h_);
}

void ControlBar::buildMenu() {
    menu_rows_.clear();
    if (menu_ == kMenuNone) return;

    const double s = ui_scale_;
    auto px = [&](double v) { return (int)std::lround(v * s); };
    menu_scale_ = std::max(1, textPx() / 7);   // 回退点阵字体用
    menu_row_h_ = std::max(px(20), textPx() + px(8));
    menu_pad_ = px(8);

    const size_t max_chars = text_render_
        ? 32
        : (size_t)std::max(8, (win_w_ - px(48)) / std::max(6, textPx()));

    if (menu_ == kMenuSubtitle) {
        MenuRow off;
        off.text = "OFF";
        off.index = -1;
        off.active = tracks_.active_subtitle < 0;
        menu_rows_.push_back(off);
        for (size_t i = 0; i < tracks_.subtitles.size(); ++i) {
            MenuRow r;
            r.text = menuLabel(tracks_.subtitles[i], max_chars);
            r.index = (int)i;
            r.active = (int)i == tracks_.active_subtitle;
            menu_rows_.push_back(r);
        }
    } else if (menu_ == kMenuAudio) {
        if (tracks_.audios.empty()) {
            MenuRow r;
            r.text = "NO AUDIO TRACK";
            r.index = -1;
            menu_rows_.push_back(r);
        } else {
            for (size_t i = 0; i < tracks_.audios.size(); ++i) {
                MenuRow r;
                r.text = menuLabel(tracks_.audios[i], max_chars);
                r.index = (int)i;
                r.active = (int)i == tracks_.active_audio;
                menu_rows_.push_back(r);
            }
        }
    } else if (menu_ == kMenuSpeed) {
        for (double sp : kSpeedSteps) {
            MenuRow r;
            r.text = speedLabel(sp);
            r.value = sp;
            r.active = std::fabs(tracks_.speed - sp) < 0.01;
            menu_rows_.push_back(r);
        }
    } else if (menu_ == kMenuPlaylist) {
        const int n = (int)playlist_.titles.size();
        // 【修改344】键盘高亮夹到有效范围；数据变化（换清单）后不越界
        if (n <= 0) {
            playlist_sel_ = -1;
        } else if (playlist_sel_ < 0 || playlist_sel_ >= n) {
            playlist_sel_ = std::max(0, std::min(n - 1, playlist_.current));
        }
        if (n == 0) {
            MenuRow r;
            r.text = "EMPTY PLAYLIST";
            r.index = -1;
            menu_rows_.push_back(r);
        } else {
            const int max_rows = playlistMaxRows();
            const int max_scroll = std::max(0, n - max_rows);
            if (playlist_scroll_ > max_scroll) playlist_scroll_ = max_scroll;
            if (playlist_scroll_ < 0) playlist_scroll_ = 0;
            const int rows = std::min(n, max_rows);
            for (int i = 0; i < rows; ++i) {
                const int idx = playlist_scroll_ + i;
                MenuRow r;
                r.text = menuLabel(playlist_.titles[(size_t)idx], max_chars);
                r.index = idx;
                r.active = (idx == playlist_.current);
                menu_rows_.push_back(r);
            }
        }
    }
}

void ControlBar::layoutCanvas() {
    preview_rect_ = {};
    preview_label_ = {};
    menu_rect_ = {};
    close_rect_ = {};
    sb_track_ = {};
    sb_thumb_ = {};
    header_h_ = 0;
    if (menu_ != kMenuPlaylist) sb_drag_ = false;

    const double s = ui_scale_;
    auto px = [&](double v) { return (int)std::lround(v * s); };

    int popup = 0;
    if (menu_ == kMenuPlaylist) {
        // 【修改342】播放列表：屏幕正中，带标题栏 + 右上角关闭叉
        buildMenu();
        header_h_ = px(26);
        int mw = std::max(px(320), win_w_ * 45 / 100);
        mw = std::min(mw, win_w_ - px(32));
        int mh = header_h_ + (int)menu_rows_.size() * menu_row_h_ + 2 * menu_pad_;
        if (mh > win_h_ - px(24)) mh = win_h_ - px(24);
        canvas_h_ = win_h_;
        bar_top_ = win_h_ - bar_h_;
        const int mx = (win_w_ - mw) / 2;
        const int my = std::max(px(8), (win_h_ - mh) / 2);
        menu_rect_ = {mx, my, mw, mh};
        const int cb = px(18);
        close_rect_ = {mx + mw - menu_pad_ - cb,
                       my + (header_h_ - cb) / 2, cb, cb};
        // 【修改344】滚动条：行数多于可见行时出现（可拖拽/点轨道翻页），
        // 100+ 频道时也能一眼看出"下面还有"。
        const int n = (int)playlist_.titles.size();
        const int max_rows = playlistMaxRows();
        int sb_w = 0;
        if (n > max_rows && !menu_rows_.empty()) {
            sb_w = std::max(px(5), px(8));
            const int sbx = mx + mw - menu_pad_ - sb_w;
            const int sby = my + header_h_ + menu_pad_;
            const int sbh = (int)menu_rows_.size() * menu_row_h_;
            sb_track_ = {sbx, sby, sb_w, sbh};
            int thumb_h = (int)((long long)sbh * max_rows / n);
            thumb_h = std::max(px(20), std::min(sbh, thumb_h));
            const int max_scroll = std::max(1, n - max_rows);
            const int ty = sby + (int)((long long)(sbh - thumb_h) *
                                       playlist_scroll_ / max_scroll);
            sb_thumb_ = {sbx, ty, sb_w, thumb_h};
        }
        int y = my + header_h_ + menu_pad_;
        const int row_w = mw - px(12) - (sb_w > 0 ? sb_w + px(4) : 0);
        for (auto& r : menu_rows_) {
            r.rc = {mx + px(6), y, row_w, menu_row_h_};
            y += menu_row_h_;
        }
    } else if (menu_ >= 0) {
        buildMenu();
        int widest = 0;
        for (const auto& r : menu_rows_) {
            widest = std::max(widest, stringWidth(r.text, textPx()));
        }
        const int min_w = px(140);
        int mw = std::max(min_w, widest + 2 * menu_pad_ + px(18));
        mw = std::min(mw, std::max(px(80), win_w_ - px(16)));
        const int mh = (int)menu_rows_.size() * menu_row_h_ + 2 * menu_pad_;
        popup = mh + px(8);

        const Rect anchor = (menu_ == kMenuSubtitle) ? sub_
                          : (menu_ == kMenuAudio) ? aud_ : spd_;
        int mx = anchor.empty() ? (win_w_ - mw) / 2 : (anchor.x + anchor.w - mw);
        mx = std::max(px(8), std::min(win_w_ - px(8) - mw, mx));
        menu_rect_ = {mx, px(8), mw, mh};
    } else if (dragging_ && preview_valid_ && preview_w_ > 0 && preview_h_ > 0) {
        int pw = std::min(px(320), std::max(px(140), win_w_ / 5));
        int ph = (int)((long long)pw * preview_h_ / preview_w_);
        const int max_ph = std::max(px(80), win_h_ / 4);
        if (ph > max_ph) {
            ph = max_ph;
            pw = (int)((long long)ph * preview_w_ / preview_h_);
        }
        const int lh = textPx() + px(8);
        popup = ph + px(4) + lh + px(8);
        preview_rect_ = {0, px(4), pw, ph};
    }

    if (menu_ != kMenuPlaylist) {
        canvas_h_ = bar_h_ + popup;
        bar_top_ = popup;
        if (menu_ >= 0 && !menu_rows_.empty()) {
            menu_rect_.y = bar_top_ - px(8) - menu_rect_.h;
            if (menu_rect_.y < px(4)) menu_rect_.y = px(4);
            int y = menu_rect_.y + menu_pad_;
            for (auto& r : menu_rows_) {
                r.rc = {menu_rect_.x + px(4), y, menu_rect_.w - px(8), menu_row_h_};
                y += menu_row_h_;
            }
        }
    }

    if (!preview_rect_.empty()) {
        const double frac = (last_dur_ > 0.0)
                                ? std::max(0.0, std::min(1.0, drag_time_ / last_dur_))
                                : 0.0;
        const int knob = track_.x + (int)(track_.w * frac);
        int px_x = knob - preview_rect_.w / 2;
        px_x = std::max(px(8), std::min(win_w_ - px(8) - preview_rect_.w, px_x));
        preview_rect_.x = px_x;
        const int lh = textPx() + px(8);
        const int label_w = stringWidth("00:00 | 00:00:00", textPx()) + px(16);
        preview_label_ = {px_x + (preview_rect_.w - label_w) / 2,
                          preview_rect_.y + preview_rect_.h + px(4), label_w, lh};
    }

    // 【修改341】菜单几何自证（debug）：仅在类型/行数/滚动变化时打一行
    if (menu_ != logged_menu_ || (int)menu_rows_.size() != logged_rows_ ||
        playlist_scroll_ != logged_scroll_ ||
        (menu_ == kMenuPlaylist && playlist_sel_ != logged_sel_)) {
        logged_menu_ = menu_;
        logged_rows_ = (int)menu_rows_.size();
        logged_scroll_ = playlist_scroll_;
        logged_sel_ = (menu_ == kMenuPlaylist) ? playlist_sel_ : -2;
        if (menu_ >= 0) {
            MNP_LOGD_STREAM_OUT("OSD", "menu kind=" << menu_ << " x="
                         << menu_rect_.x << " y=" << menu_rect_.y << " w="
                         << menu_rect_.w << " h=" << menu_rect_.h << " rows="
                         << menu_rows_.size() << " row_h=" << menu_row_h_
                         << " pad=" << menu_pad_ << " canvas=" << canvas_h_
                         << " scroll=" << playlist_scroll_ << " header="
                         << header_h_ << " close=" << close_rect_.x << ","
                         << close_rect_.y << "," << close_rect_.w << ","
                         << close_rect_.h << " sel=" << logged_sel_
                         << " sb=" << sb_track_.x << "," << sb_track_.y << ","
                         << sb_track_.w << "," << sb_track_.h << " thumb="
                         << sb_thumb_.x << "," << sb_thumb_.y << ","
                         << sb_thumb_.w << "," << sb_thumb_.h);
        } else {
            MNP_LOGD_OUT("OSD", "menu closed");
        }
    }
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
                          unsigned char r, unsigned char g, unsigned char b) {
    int cx = x;
    for (const char* p = s; *p; ++p, cx += 6 * scale) {
        const uint8_t* gl = glyphFor(*p);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (gl[row] & (1 << (4 - col))) {
                    fillRect(cx + col * scale, y + row * scale, scale, scale,
                             r, g, b, 255);
                }
            }
        }
    }
}

// 【修改340】文字位图（OSD 同源字体）：回调由管线注入，按 (文本,像素高) 缓存。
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

void ControlBar::drawString(const std::string& s, int x, int y_center, int px) {
    if (const TextBitmap* img = textBitmap(s, px)) {
        blitAlpha(img->rgba.data(), img->w, img->h, x,
                  y_center - img->h / 2, -1);
        return;
    }
    const int scale = std::max(1, px / 7);
    drawText(s.c_str(), x, y_center - 7 * scale / 2, scale, 235, 235, 235);
}

void ControlBar::noteSeekTarget(double t, long long now_ms) {
    pending_time_ = t;
    pending_until_ms_ = now_ms + 1200;
    pending_valid_ = true;
}

void ControlBar::drawPlayIcon(const Rect& rc, bool paused) {
    const int cx = rc.x + rc.w / 2;
    const int cy = rc.y + rc.h / 2;
    if (paused) {  // ▶
        const int half = rc.h * 3 / 10;
        const int len = rc.w * 3 / 5;
        for (int dy = -half; dy <= half; ++dy) {
            const int w = (int)((float)len * (1.0f - std::fabs((float)dy) / (half + 1)));
            fillRect(cx - len / 3, cy + dy, w, 1, 235, 235, 235, 255);
        }
    } else {  // ▮▮
        const int bw = std::max(4, rc.w / 7);
        const int bh = rc.h * 5 / 8;
        fillRect(cx - bw * 3 / 2, cy - bh / 2, bw, bh, 235, 235, 235, 255);
        fillRect(cx + bw / 2, cy - bh / 2, bw, bh, 235, 235, 235, 255);
    }
}

void ControlBar::drawFullscreenIcon(const Rect& rc) {
    const int t = std::max(2, rc.w / 8);
    const int arm = std::max(6, rc.w / 3);
    const int x = rc.x, y = rc.y, w = rc.w, h = rc.h;
    fillRect(x, y, arm, t, 230, 230, 230, 255);
    fillRect(x, y, t, arm, 230, 230, 230, 255);
    fillRect(x + w - arm, y, arm, t, 230, 230, 230, 255);
    fillRect(x + w - t, y, t, arm, 230, 230, 230, 255);
    fillRect(x, y + h - t, arm, t, 230, 230, 230, 255);
    fillRect(x, y + h - arm, t, arm, 230, 230, 230, 255);
    fillRect(x + w - arm, y + h - t, arm, t, 230, 230, 230, 255);
    fillRect(x + w - t, y + h - arm, t, arm, 230, 230, 230, 255);
}

void ControlBar::drawVolumeIcon(int x, int y, int size) {
    const int body_w = std::max(4, size / 4);
    const int body_h = std::max(6, size / 3);
    const int bx = x;
    const int by = y + (size - body_h) / 2;
    fillRect(bx, by, body_w, body_h, 225, 225, 225, 255);
    const int tx = bx + body_w;
    const int th = size * 2 / 3;
    const int ty = y + (size - th) / 2;
    const int tw = std::max(6, size / 3);
    for (int i = 0; i < tw; ++i) {
        const int hh = body_h + (th - body_h) * i / std::max(1, tw - 1);
        fillRect(tx + i, ty + (th - hh) / 2, 1, hh, 225, 225, 225, 255);
    }
    const int wx = tx + tw + 3;
    const int wh = size / 2;
    fillRect(wx, y + (size - wh) / 2, 2, wh, 225, 225, 225, 200);
    fillRect(wx + 5, y + (size - wh) / 2 + 2, 2, wh - 4, 225, 225, 225, 160);
}

// 【修改339】字幕图标：圆角框 + 两段字幕线
void ControlBar::drawSubtitleIcon(const Rect& rc) {
    const int bw = rc.w * 2 / 3;
    const int bh = std::max(10, rc.h / 2);
    const int x = rc.x + (rc.w - bw) / 2;
    const int y = rc.y + (rc.h - bh) / 2;
    const int t = std::max(1, rc.w / 16);
    fillRect(x, y, bw, t, 225, 225, 225, 255);
    fillRect(x, y + bh - t, bw, t, 225, 225, 225, 255);
    fillRect(x, y, t, bh, 225, 225, 225, 255);
    fillRect(x + bw - t, y, t, bh, 225, 225, 225, 255);
    fillRect(x + bw / 8, y + bh / 2, bw / 3, std::max(1, t), 225, 225, 225, 255);
    fillRect(x + bw / 2 + bw / 8, y + bh / 2, bw / 3, std::max(1, t),
             225, 225, 225, 255);
}

// 【修改339】音轨图标：音符（实心符头 + 符干 + 符尾）
void ControlBar::drawAudioIcon(const Rect& rc) {
    const int r = std::max(3, rc.w / 9);
    const int cx = rc.x + rc.w * 2 / 5;
    const int cy = rc.y + rc.h * 2 / 3;
    for (int dy = -r; dy <= r; ++dy) {
        const int half = (int)std::sqrt((double)(r * r - dy * dy));
        fillRect(cx - half, cy + dy, half * 2 + 1, 1, 225, 225, 225, 255);
    }
    const int stem_x = cx + r - 1;
    const int stem_top = rc.y + rc.h / 4;
    fillRect(stem_x, stem_top, std::max(2, rc.w / 14), cy - stem_top,
             225, 225, 225, 255);
    fillRect(stem_x, stem_top, rc.w / 4, std::max(2, rc.h / 16),
             225, 225, 225, 255);
    fillRect(stem_x, stem_top + std::max(3, rc.h / 10), rc.w / 5,
             std::max(2, rc.h / 16), 225, 225, 225, 255);
}

// 【修改339】截图图标：相机（机身 + 取景凸起 + 镜头）
void ControlBar::drawShotIcon(const Rect& rc) {
    const int bw = rc.w * 3 / 4;
    const int bh = std::max(10, rc.h * 2 / 5);
    const int x = rc.x + (rc.w - bw) / 2;
    const int y = rc.y + rc.h / 3;
    fillRect(x, y, bw, bh, 225, 225, 225, 255);
    fillRect(x + bw / 3, y - std::max(2, rc.h / 10), bw / 3,
             std::max(2, rc.h / 10), 225, 225, 225, 255);
    const int r = std::max(3, bh / 3);
    const int cx = x + bw / 2;
    const int cy = y + bh / 2;
    for (int dy = -r; dy <= r; ++dy) {
        const int half = (int)std::sqrt((double)(r * r - dy * dy));
        fillRect(cx - half, cy + dy, half * 2 + 1, 1, 40, 40, 40, 255);
    }
    if (r > 2) {
        const int inner = r - 2;
        for (int dy = -inner; dy <= inner; ++dy) {
            const int half = (int)std::sqrt((double)(inner * inner - dy * dy));
            fillRect(cx - half, cy + dy, half * 2 + 1, 1, 225, 225, 225, 255);
        }
    }
}

// 【修改341】上一/下一频道：单个三角 + 竖线（竖线表示“跳到边界”）
void ControlBar::drawPrevNextIcon(const Rect& rc, bool next) {
    const int gap = std::max(2, rc.w / 14);
    const int bar_w = std::max(2, rc.w / 10);
    const int tri_h = rc.h * 3 / 5;
    const int tri_w = std::max(6, rc.w - bar_w - 2 * gap);
    const int top = rc.y + (rc.h - tri_h) / 2;
    const int bar_x = next ? (rc.x + rc.w - bar_w - rc.w / 7) : (rc.x + rc.w / 7);
    const int tri_x = next ? (bar_x - gap - tri_w) : (bar_x + bar_w + gap);
    const int half = tri_h / 2;
    for (int i = 0; i < tri_h; ++i) {
        const int len = (int)((float)tri_w *
                              (1.0f - std::fabs((float)(i - half)) / (half + 1)));
        if (len <= 0) continue;
        if (next) {
            fillRect(tri_x, top + i, len, 1, 225, 225, 225, 255);
        } else {
            fillRect(tri_x + tri_w - len, top + i, len, 1, 225, 225, 225, 255);
        }
    }
    fillRect(bar_x, top, bar_w, tri_h, 225, 225, 225, 255);
}

// 【修改341】播放列表图标：三条横线 + 行首圆点
void ControlBar::drawPlaylistIcon(const Rect& rc) {
    const int line_h = std::max(2, rc.h / 12);
    const int dot = std::max(2, rc.w / 14);
    const int x0 = rc.x + rc.w / 3;
    const int x1 = rc.x + rc.w * 5 / 6;
    for (int i = 0; i < 3; ++i) {
        const int y = rc.y + rc.h * (i + 1) / 4 - line_h / 2;
        fillRect(rc.x + rc.w / 7, y + line_h / 2 - dot / 2, dot, dot,
                 225, 225, 225, 255);
        fillRect(x0, y, x1 - x0, line_h, 225, 225, 225, 255);
    }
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

    // 【修改339】淡入淡出：统一缩 alpha（颜色不预乘）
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
    // 【修改344】键盘高亮：比悬停更明显的一层底色；当前项仍由左侧绿点标识
    const bool selected = (menu_ == kMenuPlaylist && row.index >= 0 &&
                           row.index == playlist_sel_);
    if (selected) {
        blendRect(row.rc.x, row.rc.y, row.rc.w, row.rc.h, 255, 255, 255, 52);
    } else if (hover) {
        blendRect(row.rc.x, row.rc.y, row.rc.w, row.rc.h, 255, 255, 255, 28);
    }
    if (row.active) {
        fillRect(row.rc.x + 4, row.rc.y + (row.rc.h - 8) / 2, 4, 8,
                 80, 200, 80, 255);
    }
    drawString(row.text, row.rc.x + 14, row.rc.y + row.rc.h / 2, textPx());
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
        // 【修改342】标题栏 + 右上角关闭叉
        fillRect(menu_rect_.x, menu_rect_.y, menu_rect_.w, header_h_,
                 22, 22, 22, 245);
        fillRect(menu_rect_.x, menu_rect_.y + header_h_ - 1, menu_rect_.w, 1,
                 90, 90, 90, 235);
        const int total = (int)playlist_.titles.size();
        const int cur = playlist_.current;
        char title[64];
        std::snprintf(title, sizeof(title), "PLAYLIST  %d/%d",
                      cur >= 0 ? cur + 1 : 0, total);
        drawString(title, menu_rect_.x + menu_pad_,
                   menu_rect_.y + header_h_ / 2, textPx());
        if (hover_close_) {
            blendRect(close_rect_.x, close_rect_.y, close_rect_.w,
                      close_rect_.h, 255, 255, 255, 40);
        }
        // 【修改344】可见范围提示：100+ 频道时告诉用户现在看到的是哪一段
        if (!sb_track_.empty()) {
            const int rows = (int)menu_rows_.size();
            char rng[48];
            std::snprintf(rng, sizeof(rng), "%d-%d", playlist_scroll_ + 1,
                          playlist_scroll_ + rows);
            const int rw = stringWidth(rng, textPx());
            drawString(rng, close_rect_.x - menu_pad_ - rw,
                       menu_rect_.y + header_h_ / 2, textPx());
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
    // 【修改344】滚动条（画在行之上，避免被行背景盖住）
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

bool ControlBar::update(int win_w, int win_h, bool paused, double pos, double dur,
                        int volume, long long now_ms, bool periodic) {
    if (!controlBarEnabled()) return false;
    if (win_w <= 0 || win_h <= 0) return false;
    last_pos_ = pos;
    last_dur_ = dur;
    // 【修改341】播放/暂停变化必须立刻重绘图标：暂停路径 periodic=false，
    // 旧实现只靠 100ms 兜底，空格切换后图标可能长时间不刷新。
    if (paused != last_paused_) {
        last_paused_ = paused;
        dirty_ = true;
    }

    if (win_w != win_w_ || win_h != win_h_ || bar_h_ == 0 || pixels_.empty()) {
        layout(win_w, win_h);
        dirty_ = true;
    }
    if (!started_) {  // 起播先展示几秒，告诉用户这里有控制条
        started_ = true;
        show(now_ms, 5000);
    }

    long long dt = now_ms - last_fade_ms_;
    if (dt < 0) dt = 0;
    if (dt > 250) dt = 250;
    last_fade_ms_ = now_ms;

    const bool flashing = now_ms < flash_until_ms_;
    const bool active = paused || dragging_ || menu_ >= 0 || flashing ||
                        now_ms < show_until_ms_;
    const int target = active ? 255 : 0;
    if (fade_alpha_ != target) {
        const int step = std::max(4, (int)(dt * 255 / 160));
        if (fade_alpha_ < target) {
            fade_alpha_ = std::min(target, fade_alpha_ + step);
        } else {
            fade_alpha_ = std::max(target, fade_alpha_ - step);
        }
        dirty_ = true;
    }
    const bool vis = fade_alpha_ > 0;
    if (vis != visible_) {
        visible_ = vis;
        MNP_LOGD_STREAM_OUT("OSD", "visible=" << (vis ? 1 : 0)
                     << " t=" << now_ms << " until=" << show_until_ms_);
        dirty_ = true;
    }
    // 【修改340】seek 已落地（或超时）⇒ 停止用目标值顶住显示
    if (pending_valid_ &&
        (std::fabs(pos - pending_time_) < 0.6 || now_ms > pending_until_ms_ + 1500)) {
        pending_valid_ = false;
        dirty_ = true;
    }
    if (!vis) return false;

    if (dirty_ || (periodic && now_ms - last_paint_ms_ >= 100)) {
        paint(win_w, win_h, paused, pos, dur, volume, now_ms);
        last_paint_ms_ = now_ms;
    }
    return true;
}

const unsigned char* ControlBar::bitmap(int* w, int* h) const {
    if (fade_alpha_ <= 0 || pixels_.empty()) return nullptr;
    if (w) *w = win_w_;
    if (h) *h = canvas_h_;
    return pixels_.data();
}

bool ControlBar::handleEvent(const jishi::platform::MnpEvent& ev, int win_w,
                             int win_h, bool paused, double pos, double dur,
                             int volume, long long now_ms,
                             ControlBarAction* out) {
    using jishi::platform::MnpEventType;
    (void)paused;
    (void)pos;
    (void)dur;
    (void)volume;
    if (!controlBarEnabled()) return false;
    if (out) *out = ControlBarAction{};

    if (ev.type == MnpEventType::KeyDown) {
        if (ev.key == jishi::platform::MnpKey::Escape && menu_ >= 0) {
            menu_ = kMenuNone;
            layoutCanvas();
            dirty_ = true;
            return true;
        }
        // 【修改344】列表面板键盘导航：↑/↓ 逐项、PgUp/PgDn 翻页、Home/End 首末、
        // Enter 选台。面板打开时这些键不再落到播放器（原先 ↑/↓ 是 seek）。
        if (menu_ == kMenuPlaylist && !playlist_.titles.empty()) {
            using jishi::platform::MnpKey;
            const int n = (int)playlist_.titles.size();
            const int max_rows = playlistMaxRows();
            const int max_scroll = std::max(0, n - max_rows);
            int sel = (playlist_sel_ >= 0) ? playlist_sel_ : playlist_.current;
            if (sel < 0) sel = 0;
            if (sel >= n) sel = n - 1;
            bool handled = true;
            switch (ev.key) {
                case MnpKey::Up:       sel = std::max(0, sel - 1); break;
                case MnpKey::Down:     sel = std::min(n - 1, sel + 1); break;
                case MnpKey::PageUp:   sel = std::max(0, sel - max_rows); break;
                case MnpKey::PageDown: sel = std::min(n - 1, sel + max_rows); break;
                case MnpKey::Home:     sel = 0; break;
                case MnpKey::End:      sel = n - 1; break;
                case MnpKey::Enter:
                    playlist_sel_ = sel;
                    if (out) {
                        out->type = ControlBarAction::SelectPlaylist;
                        out->index = sel;
                    }
                    layoutCanvas();
                    dirty_ = true;
                    return true;
                default: handled = false; break;
            }
            if (handled) {
                playlist_sel_ = sel;
                if (sel < playlist_scroll_) playlist_scroll_ = sel;
                if (sel >= playlist_scroll_ + max_rows) {
                    playlist_scroll_ = sel - max_rows + 1;
                }
                playlist_scroll_ = std::max(0, std::min(max_scroll, playlist_scroll_));
                layoutCanvas();
                dirty_ = true;
                return true;
            }
        }
        return false;
    }

    const bool is_mouse = ev.type == MnpEventType::MouseMove ||
                          ev.type == MnpEventType::MouseButtonDown ||
                          ev.type == MnpEventType::MouseButtonUp ||
                          ev.type == MnpEventType::MouseWheel;
    if (!is_mouse) return false;
    if (win_w <= 0 || win_h <= 0) return false;
    if (win_w != win_w_ || win_h != win_h_ || bar_h_ == 0 || pixels_.empty()) {
        layout(win_w, win_h);
        dirty_ = true;
    }
    layoutCanvas();

    const float mx = ev.mouse_x;
    const float my = ev.mouse_y;
    float cy = 0, by = 0;
    bool in_canvas = false, in_bar = false, in_popup = false;
    auto refreshGeom = [&]() {
        cy = my - (win_h_ - canvas_h_);   // 画布坐标（底对齐）
        by = cy - bar_top_;               // 底栏坐标
        in_canvas = cy >= 0 && cy < canvas_h_;
        in_bar = cy >= bar_top_ && cy < canvas_h_;
        in_popup = in_canvas && cy < bar_top_;
    };
    refreshGeom();

    auto hitBar = [&]() -> int {
        if (!in_bar) return 0;
        if (play_.contains(mx, by)) return 1;
        if (Rect{track_.x, track_.y - 6, track_.w, track_.h + 12}.contains(mx, by))
            return 2;
        if (Rect{vol_.x - 32, vol_.y - 8, vol_.w + 36, vol_.h + 16}.contains(mx, by))
            return 3;
        if (fs_.contains(mx, by)) return 4;
        if (sub_.contains(mx, by)) return 5;
        if (aud_.contains(mx, by)) return 6;
        if (spd_.contains(mx, by)) return 7;
        if (shot_.contains(mx, by)) return 8;
        if (prev_.contains(mx, by)) return 9;
        if (next_.contains(mx, by)) return 10;
        if (pl_.contains(mx, by)) return 11;
        return 0;
    };

    auto hitRow = [&]() -> int {
        if (menu_ < 0 || !in_popup) return -1;
        for (size_t i = 0; i < menu_rows_.size(); ++i) {
            if (menu_rows_[i].rc.contains(mx, cy)) return (int)i;
        }
        return -1;
    };

    if (ev.type == MnpEventType::MouseMove) {
        const bool moved = !has_mouse_ || std::fabs(mx - last_mx_) > 2.0f ||
                           std::fabs(my - last_my_) > 2.0f;
        last_mx_ = mx; last_my_ = my; has_mouse_ = true;
        if (moved) show(now_ms);

        // 【修改344】拖滚动条：按拇指顶位置换算滚动起点
        if (sb_drag_ && menu_ == kMenuPlaylist && !sb_track_.empty()) {
            const int n = (int)playlist_.titles.size();
            const int max_rows = playlistMaxRows();
            const int max_scroll = std::max(0, n - max_rows);
            const int range = sb_track_.h - sb_thumb_.h;
            if (range > 0 && max_scroll > 0) {
                int top = (int)std::lround(cy) - sb_track_.y - sb_drag_dy_;
                top = std::max(0, std::min(range, top));
                int sc = (int)std::lround((double)top * max_scroll / range);
                if (sc != playlist_scroll_) {
                    playlist_scroll_ = sc;
                    layoutCanvas();
                    dirty_ = true;
                }
            }
            return true;
        }

        if (menu_ == kMenuPlaylist) {
            const bool hc = close_rect_.contains(mx, cy);
            if (hc != hover_close_) {
                hover_close_ = hc;
                dirty_ = true;
            }
        } else if (hover_close_) {
            hover_close_ = false;
        }
        const int row = hitRow();
        if (row != hover_row_) {
            hover_row_ = row;
            dirty_ = true;
        }
        const int h = hitBar();
        if (h != hover_) { hover_ = h; dirty_ = true; }
        if (dragging_) {
            const double t = (dur > 0.0)
                                 ? (double)(mx - track_.x) / std::max(1, track_.w) * dur
                                 : 0.0;
            drag_time_ = std::max(0.0, std::min(dur > 0.0 ? dur : 0.0, t));
            // 【修改340】拖动 seek 节流：每 90ms 最多发一次（显示仍每帧跟手），
            // 否则每次鼠标移动都清队列+重锚，进度条在旧/新位置之间来回抖。
            if (now_ms - last_seek_emit_ms_ >= 90) {
                last_seek_emit_ms_ = now_ms;
                noteSeekTarget(drag_time_, now_ms);
                if (out) {
                    out->type = ControlBarAction::Seek;
                    out->value = drag_time_;
                }
            }
            dirty_ = true;
            return true;
        }
        return h != 0 || row >= 0;
    }

    if (ev.type == MnpEventType::MouseButtonDown && ev.mouse_button == 1) {
        show(now_ms);
        const int prev_menu = menu_;

        if (menu_ >= 0) {
            // 【修改342】列表面板右上角关闭叉
            if (menu_ == kMenuPlaylist && close_rect_.contains(mx, cy)) {
                menu_ = kMenuNone;
                layoutCanvas();
                refreshGeom();
                dirty_ = true;
                return true;
            }
            // 【修改344】滚动条：拖拇指 / 点轨道翻页
            if (menu_ == kMenuPlaylist && !sb_track_.empty()) {
                const int n = (int)playlist_.titles.size();
                const int max_rows = playlistMaxRows();
                const int max_scroll = std::max(0, n - max_rows);
                if (sb_thumb_.contains(mx, cy)) {
                    sb_drag_ = true;
                    sb_drag_dy_ = (int)std::lround(cy) - sb_thumb_.y;
                    dirty_ = true;
                    return true;
                }
                if (sb_track_.contains(mx, cy)) {
                    const bool down = cy > sb_thumb_.y + sb_thumb_.h / 2;
                    const int sc = playlist_scroll_ + (down ? max_rows : -max_rows);
                    playlist_scroll_ = std::max(0, std::min(max_scroll, sc));
                    layoutCanvas();
                    refreshGeom();
                    dirty_ = true;
                    return true;
                }
            }
            const int row = hitRow();
            if (row >= 0) {
                const MenuRow& r = menu_rows_[(size_t)row];
                if (menu_ == kMenuSubtitle) {
                    if (out) {
                        out->type = ControlBarAction::SetSubtitleTrack;
                        out->index = r.index;
                    }
                    menu_ = kMenuNone;
                } else if (menu_ == kMenuPlaylist) {
                    if (r.index < 0) {
                        return true;   // EMPTY PLAYLIST
                    }
                    playlist_sel_ = r.index;   // 【修改344】鼠标点选同步高亮
                    if (out) {
                        out->type = ControlBarAction::SelectPlaylist;
                        out->index = r.index;
                    }
                    // 【修改343】切台不再关闭列表：同一窗口换源，面板保持不动，
                    // 用户可以连续点不同频道看画面直接切换。
                } else if (menu_ == kMenuAudio) {
                    if (r.index < 0) {
                        return true;   // "NO AUDIO TRACK"：没有可切的东西
                    }
                    if (out) {
                        out->type = ControlBarAction::SetAudioTrack;
                        out->index = r.index;
                    }
                    menu_ = kMenuNone;
                } else {
                    if (out) {
                        out->type = ControlBarAction::SetSpeed;
                        out->value = r.value;
                    }
                    menu_ = kMenuNone;
                }
                layoutCanvas();
                refreshGeom();
                dirty_ = true;
                return true;
            }
            if (menu_rect_.contains(mx, cy)) {
                return true;   // 面板空白：吞掉
            }
            if (!in_bar) {
                menu_ = kMenuNone;
                layoutCanvas();
                refreshGeom();
                dirty_ = true;
                return true;   // 点条外关闭菜单，并吞掉这一击（不穿透成 seek）
            }
            menu_ = kMenuNone;   // 点底栏：关菜单后继续按底栏处理
            layoutCanvas();
            refreshGeom();
        }

        const int h = hitBar();
        if (h == 1 && out) {
            out->type = ControlBarAction::TogglePlay;
            return true;
        }
        if (h == 2) {
            dragging_ = true;
            preview_valid_ = false;   // 旧缩略图不带到新一次拖动
            const double t = (dur > 0.0)
                                 ? (double)(mx - track_.x) / std::max(1, track_.w) * dur
                                 : 0.0;
            drag_time_ = std::max(0.0, std::min(dur > 0.0 ? dur : 0.0, t));
            last_seek_emit_ms_ = now_ms;
            noteSeekTarget(drag_time_, now_ms);
            layoutCanvas();
            refreshGeom();
            if (out) { out->type = ControlBarAction::Seek; out->value = drag_time_; }
            dirty_ = true;
            return true;
        }
        if (h == 3 && out) {
            double f = (double)(mx - vol_.x) / std::max(1, vol_.w);
            f = std::max(0.0, std::min(1.0, f));
            out->type = ControlBarAction::SetVolume;
            out->value = f * 150.0;
            return true;
        }
        if (h == 4 && out) {
            out->type = ControlBarAction::ToggleFullscreen;
            return true;
        }
        if (h == 5 || h == 6 || h == 7 || h == 11) {
            const int want = (h == 5) ? kMenuSubtitle
                           : (h == 6) ? kMenuAudio
                           : (h == 7) ? kMenuSpeed : kMenuPlaylist;
            // 【修改342】点同一个按钮要关闭：鼠标按下时菜单已被上面的
            // “点底栏先关菜单”逻辑置 None，这里必须用按下前的状态判断，
            // 否则会关掉又立刻重开（列表永远退不出、控制栏永不隐藏）。
            menu_ = (prev_menu == want) ? kMenuNone : want;
            hover_row_ = -1;
            if (menu_ == kMenuPlaylist && prev_menu != kMenuPlaylist) {
                // 打开时把当前项滚到视野中间，键盘高亮也落在当前项
                const int n = (int)playlist_.titles.size();
                playlist_sel_ = (n > 0)
                                    ? std::max(0, std::min(n - 1, playlist_.current))
                                    : -1;
                const int max_rows = playlistMaxRows();
                int sc = playlist_.current - max_rows / 2;
                if (sc < 0) sc = 0;
                const int max_scroll = std::max(0, n - max_rows);
                if (sc > max_scroll) sc = max_scroll;
                playlist_scroll_ = sc;
            }
            layoutCanvas();
            refreshGeom();
            dirty_ = true;
            return true;
        }
        if (h == 9 && out) {
            out->type = ControlBarAction::PrevMedia;
            return true;
        }
        if (h == 10 && out) {
            out->type = ControlBarAction::NextMedia;
            return true;
        }
        if (h == 8 && out) {
            out->type = ControlBarAction::Screenshot;
            flash_until_ms_ = now_ms + 260;
            dirty_ = true;
            return true;
        }
        return in_bar;   // 点在条内空白处：吞掉，避免穿透
    }

    if (ev.type == MnpEventType::MouseButtonUp && ev.mouse_button == 1) {
        show(now_ms);
        if (sb_drag_) {   // 【修改344】结束滚动条拖拽（不触发 seek）
            sb_drag_ = false;
            dirty_ = true;
            return true;
        }
        if (dragging_) {
            dragging_ = false;
            noteSeekTarget(drag_time_, now_ms);
            layoutCanvas();
            refreshGeom();
            if (out) { out->type = ControlBarAction::Seek; out->value = drag_time_; }
            dirty_ = true;
            return true;
        }
        return false;
    }

    if (ev.type == MnpEventType::MouseWheel) {
        show(now_ms);
        if (!visible_ || fade_alpha_ <= 0) return false;
        // 【复检】水平滚轮（wheel_x）：歌单面板无横向滚动，忽略不吞；
        // 普通态 = 相对 seek ∓5s（复用进度条拖拽的 Seek action）。
        // 竖直分量交给下面的音量/列表逻辑，两轴可独立生效（斜向滚动）。
        if (ev.wheel_x != 0) {
            if (menu_ == kMenuPlaylist) return false;
            if (dur > 0) {
                double target = pos + ev.wheel_x * 5.0;
                target = std::max(0.0, std::min(dur, target));
                if (out) { out->type = ControlBarAction::Seek; out->value = target; }
                dirty_ = true;
                return true;
            }
            return false;
        }
        if (ev.wheel_y == 0) return false;
        if (menu_ == kMenuPlaylist) {
            // 【修改341】列表面板滚轮：滚动可见窗口（不调音量）
            const int max_rows = playlistMaxRows();
            const int max_scroll =
                std::max(0, (int)playlist_.titles.size() - max_rows);
            playlist_scroll_ = std::max(0, std::min(max_scroll,
                                        playlist_scroll_ - ev.wheel_y * 3));
            layoutCanvas();
            dirty_ = true;
            return true;
        }
        int v = volume + ev.wheel_y * 5;
        v = std::max(0, std::min(150, v));
        if (out) { out->type = ControlBarAction::SetVolume; out->value = v; }
        dirty_ = true;
        return true;
    }
    return false;
}

}  // namespace ui
}  // namespace jishi
