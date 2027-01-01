#include "ui/control_bar.h"

#include "util/log.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace jishi {
namespace ui {

namespace {

const double kSpeedSteps[] = {0.5, 0.75, 1.0, 1.25, 1.5, 2.0};

}  // namespace

// 窄窗几何钳位（纯函数；声明见 control_bar.h）
int ControlBar::clampTrackWidth(int avail, int min_track) {
    if (avail <= 0) return 0;
    if (avail < min_track) return avail;   // 空间不足：不抬地板，避免右越界
    return avail;
}

int ControlBar::clampPreviewWidth(int desired, int win_w, int side_margin) {
    const int max_w = std::max(side_margin, win_w - 2 * side_margin);
    return std::max(0, std::min(desired, max_w));
}

int ControlBar::playlistMaxRows() const {
    const double s = ui_scale_;
    const int row_h = std::max((int)std::lround(20 * s),
                               textPx() + (int)std::lround(8 * s));
    const int avail = std::max(row_h * 3,
                               win_h_ - (int)std::lround(150 * s));
    return std::max(3, std::min(12, avail / row_h));
}

void ControlBar::layout(int win_w, int win_h) {
    win_w_ = win_w;
    win_h_ = win_h;
    // renderer 传入的 win_h 已是物理画布高度；drawable 在 resize 期间可能
    // 先于渲染尺寸更新，不能拿两者混算，否则会出现一帧错误密度。
    const int phys_h = win_h;
    // 三个平台的控件都使用物理像素；以 720p 为参考统一缩放，
    // 避免窗口放大后仍保持 16px 字号，或 DPI 差异造成两套视觉密度。
    ui_scale_ = (phys_h > 0)
                    ? std::max(0.85, std::min(1.5, phys_h / 720.0))
                    : 1.0;
    playlist_text_w_ = -1;
    auto px = [&](double v) { return (int)std::lround(v * ui_scale_); };

    // 更矮的条 + 更大的字：物理高度 clamp(H/18, 44..66)，
    // 字号最小 20px；边距缩到条高的 1/6，整体更紧凑协调。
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

    // 按物理窗口宽度收纳，而不是按视频宽度：IPTV 720×576 频道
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
    const int track_w = clampTrackWidth(track_right - track_x, px(40));
    const int track_h = std::max(4, px(5));
    track_ = {track_x, (bar_h_ - track_h) / 2, track_w, track_h};

    // 几何自证（debug）：E2E/门禁直接读真实布局，不再复制公式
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
    menu_row_h_ = std::max(px(24), textPx() + px(4));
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
        // 键盘高亮夹到有效范围；数据变化（换清单）后不越界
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
    } else if (menu_ == kMenuContext) {
        // 右键上下文菜单：固定动作行（index = 动作码，见 handleMouseButtonDown）
        static const struct {
            const char* text;
            int code;
        } kItems[] = {
            {"Play / Pause", 0},
            {"Toggle Subtitles", 1},
            {"Next Subtitle", 2},
            {"Next Audio Track", 3},
            {"A-B Loop", 4},
            {"Screenshot", 5},
            {"Fullscreen", 6},
            {"Export Diagnostics", 7},
        };
        for (const auto& it : kItems) {
            MenuRow r;
            r.text = it.text;
            r.index = it.code;
            menu_rows_.push_back(r);
        }
        // 自定义项（input.conf MENU）：index = 100 + 下标，与默认动作码区分
        for (size_t i = 0; i < custom_menu_labels_.size(); ++i) {
            MenuRow r;
            r.text = menuLabel(custom_menu_labels_[i], 40);
            r.index = 100 + static_cast<int>(i);
            menu_rows_.push_back(r);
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
    header_text_.clear();
    header_range_.clear();
    if (menu_ != kMenuPlaylist) sb_drag_ = false;

    const double s = ui_scale_;
    auto px = [&](double v) { return (int)std::lround(v * s); };

    int popup = 0;
    if (menu_ == kMenuPlaylist) {
        // 播放列表：屏幕正中，带标题栏 + 右上角关闭叉
        buildMenu();
        header_h_ = px(26);
        const int n = (int)playlist_.titles.size();
        const int max_rows = playlistMaxRows();
        if (playlist_text_w_ < 0) {
            const size_t max_chars = text_render_
                ? 32
                : (size_t)std::max(8, (win_w_ - px(48)) / std::max(6, textPx()));
            for (const auto& title : playlist_.titles) {
                playlist_text_w_ = std::max(
                    playlist_text_w_, stringWidth(menuLabel(title, max_chars), textPx()));
            }
        }
        const int scrollbar_space = n > max_rows ? px(16) : 0;
        int mw = std::max(px(280), playlist_text_w_ + 2 * menu_pad_ + px(20) +
                                      scrollbar_space);
        mw = std::min(mw, std::max(px(240), win_w_ * 3 / 5));

        // 标题栏宽度预算：左边距 + 标题 + 间距 + 可见范围 + 间距 + 关闭叉 + 右边距。
        // mw 原先只按行标题定宽，短标题会停在 280 的地板上；而范围提示是右对齐
        // 画到叉左边的，窄窗口下两串数字就会叠在一起。窗口放大时地板与字号的比例
        // 变了（地板按 ui_scale 线性放大，字号只从 20 涨到 24），所以全屏反而正常。
        // 先让面板宽度容下标题栏；窗口实在放不下时丢掉范围提示，标题优先。
        char title[64];
        std::snprintf(title, sizeof(title), "PLAYLIST  %d/%d",
                      playlist_.current >= 0 ? playlist_.current + 1 : 0, n);
        header_text_ = title;
        if (n > max_rows) {
            char rng[48];
            std::snprintf(rng, sizeof(rng), "%d-%d", playlist_scroll_ + 1,
                          playlist_scroll_ + (int)menu_rows_.size());
            header_range_ = rng;
        }
        const int close_w = px(18);
        const int title_w = stringWidth(header_text_, textPx());
        const int range_w = header_range_.empty()
                                ? 0
                                : stringWidth(header_range_, textPx());
        int need = 2 * menu_pad_ + title_w + menu_pad_ + close_w;
        if (range_w > 0) need += range_w + menu_pad_;
        const int mw_cap = std::max(px(120), win_w_ - 2 * px(12));
        mw = std::min(std::max(mw, std::min(need, mw_cap)), mw_cap);
        if (need > mw) header_range_.clear();   // 窄窗口：范围提示让位给标题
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
        // 滚动条：行数多于可见行时出现（可拖拽/点轨道翻页），
        // 100+ 频道时也能一眼看出"下面还有"。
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
    } else if (menu_ == kMenuContext) {
        // 右键上下文菜单：锚定在鼠标点附近，贴边时向另一侧翻转/收拢
        buildMenu();
        // 默认项 + 自定义项过多时按窗口高度裁剪，避免菜单画到窗口外
        const int max_rows = std::max(
            1, (win_h_ - px(16) - 2 * menu_pad_) / std::max(1, menu_row_h_));
        if (static_cast<int>(menu_rows_.size()) > max_rows) {
            menu_rows_.resize(static_cast<size_t>(max_rows));
        }
        int widest = 0;
        for (const auto& r : menu_rows_) {
            widest = std::max(widest, stringWidth(r.text, textPx()));
        }
        int mw = std::max(px(170), widest + 2 * menu_pad_ + px(18));
        mw = std::min(mw, std::max(px(80), win_w_ - px(16)));
        const int mh = (int)menu_rows_.size() * menu_row_h_ + 2 * menu_pad_;
        int mx = (int)std::lround(ctx_mx_) + px(2);
        int my = (int)std::lround(ctx_my_) + px(2);
        if (mx + mw > win_w_ - px(8)) mx = (int)std::lround(ctx_mx_) - mw - px(2);
        if (my + mh > win_h_ - px(8)) my = (int)std::lround(ctx_my_) - mh - px(2);
        mx = std::max(px(8), std::min(win_w_ - px(8) - mw, mx));
        my = std::max(px(8), std::min(win_h_ - px(8) - mh, my));
        menu_rect_ = {mx, my, mw, mh};
        canvas_h_ = win_h_;
        bar_top_ = win_h_ - bar_h_;
        int y = my + menu_pad_;
        for (auto& r : menu_rows_) {
            r.rc = {mx + px(4), y, mw - px(8), menu_row_h_};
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
        pw = clampPreviewWidth(pw, win_w_, px(8));
        int ph = (int)((long long)pw * preview_h_ / preview_w_);
        const int max_ph = std::max(px(80), win_h_ / 4);
        if (ph > max_ph) {
            ph = max_ph;
            pw = (int)((long long)ph * preview_w_ / preview_h_);
            pw = clampPreviewWidth(pw, win_w_, px(8));
        }
        const int lh = textPx() + px(8);
        popup = ph + px(4) + lh + px(8);
        preview_rect_ = {0, px(4), pw, ph};
    }

    if (menu_ != kMenuPlaylist && menu_ != kMenuContext) {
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

    // 菜单几何自证（debug）：仅在类型/行数/滚动变化时打一行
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

}  // namespace ui
}  // namespace jishi
