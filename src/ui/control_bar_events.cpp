#include "ui/control_bar.h"
#include "core/config/mnp_env.h"

#include "util/log.h"

#include <algorithm>
#include <cmath>

namespace jishi {
namespace ui {

namespace {

bool controlBarEnabled() {
    static const bool en = [] {
        const char* v = mnp_env("MNP_CONTROLBAR");
        if (!v) return true;
        return !(v[0] == '0' && v[1] == 0);
    }();
    return en;
}

}  // namespace

bool ControlBar::update(int win_w, int win_h, bool paused, double pos, double dur,
                        int volume, long long now_ms, bool periodic) {
    if (!controlBarEnabled()) return false;
    if (win_w <= 0 || win_h <= 0) return false;
    last_pos_ = pos;
    last_dur_ = dur;
    // 播放/暂停变化必须立刻重绘图标：暂停路径 periodic=false，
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
    // seek 已落地（或超时）⇒ 停止用目标值顶住显示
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

void ControlBar::refreshMouseGeom(MouseGeom& geom) const {
    geom.cy = geom.my - (win_h_ - canvas_h_);   // 画布坐标（底对齐）
    geom.by = geom.cy - bar_top_;               // 底栏坐标
    geom.in_canvas = geom.cy >= 0 && geom.cy < canvas_h_;
    geom.in_bar = geom.cy >= bar_top_ && geom.cy < canvas_h_;
    geom.in_popup = geom.in_canvas && geom.cy < bar_top_;
}

int ControlBar::hitBar(const MouseGeom& geom) const {
    if (!geom.in_bar) return 0;
    if (play_.contains(geom.mx, geom.by)) return 1;
    if (Rect{track_.x, track_.y - 6, track_.w, track_.h + 12}.contains(geom.mx, geom.by))
        return 2;
    if (Rect{vol_.x - 32, vol_.y - 8, vol_.w + 36, vol_.h + 16}.contains(geom.mx, geom.by))
        return 3;
    if (fs_.contains(geom.mx, geom.by)) return 4;
    if (sub_.contains(geom.mx, geom.by)) return 5;
    if (aud_.contains(geom.mx, geom.by)) return 6;
    if (spd_.contains(geom.mx, geom.by)) return 7;
    if (shot_.contains(geom.mx, geom.by)) return 8;
    if (prev_.contains(geom.mx, geom.by)) return 9;
    if (next_.contains(geom.mx, geom.by)) return 10;
    if (pl_.contains(geom.mx, geom.by)) return 11;
    return 0;
}

int ControlBar::hitRow(const MouseGeom& geom) const {
    if (menu_ < 0 || !geom.in_popup) return -1;
    for (size_t i = 0; i < menu_rows_.size(); ++i) {
        if (menu_rows_[i].rc.contains(geom.mx, geom.cy)) return (int)i;
    }
    return -1;
}

bool ControlBar::handleKeyDown(const jishi::platform::MnpEvent& ev,
                               ControlBarAction* out) {
    if (ev.key == jishi::platform::MnpKey::Escape && menu_ >= 0) {
        menu_ = kMenuNone;
        layoutCanvas();
        dirty_ = true;
        return true;
    }
    // 列表面板键盘导航：↑/↓ 逐项、PgUp/PgDn 翻页、Home/End 首末、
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
                // 与方向键共用滚动窗口钳位：Enter 后高亮仍保持在可见范围内。
                break;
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

bool ControlBar::handleMouseMove(double dur, long long now_ms,
                                 ControlBarAction* out, const MouseGeom& geom) {
    const bool moved = !has_mouse_ || std::fabs(geom.mx - last_mx_) > 2.0f ||
                       std::fabs(geom.my - last_my_) > 2.0f;
    last_mx_ = geom.mx;
    last_my_ = geom.my;
    has_mouse_ = true;
    if (moved) show(now_ms);

    // 拖滚动条：按拇指顶位置换算滚动起点
    if (sb_drag_ && menu_ == kMenuPlaylist && !sb_track_.empty()) {
        const int n = (int)playlist_.titles.size();
        const int max_rows = playlistMaxRows();
        const int max_scroll = std::max(0, n - max_rows);
        const int range = sb_track_.h - sb_thumb_.h;
        if (range > 0 && max_scroll > 0) {
            int top = (int)std::lround(geom.cy) - sb_track_.y - sb_drag_dy_;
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
        const bool hc = close_rect_.contains(geom.mx, geom.cy);
        if (hc != hover_close_) {
            hover_close_ = hc;
            dirty_ = true;
        }
    } else if (hover_close_) {
        hover_close_ = false;
    }
    const int row = hitRow(geom);
    if (row != hover_row_) {
        hover_row_ = row;
        dirty_ = true;
    }
    const int h = hitBar(geom);
    if (h != hover_) {
        hover_ = h;
        dirty_ = true;
    }
    if (dragging_) {
        const double t = (dur > 0.0)
                             ? (double)(geom.mx - track_.x) / std::max(1, track_.w) * dur
                             : 0.0;
        drag_time_ = std::max(0.0, std::min(dur > 0.0 ? dur : 0.0, t));
        // 拖动 seek 节流：每 90ms 最多发一次（显示仍每帧跟手），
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

bool ControlBar::handleMouseButtonDown(double dur, long long now_ms,
                                       ControlBarAction* out, MouseGeom& geom) {
    show(now_ms);
    const int prev_menu = menu_;

    if (menu_ >= 0) {
        // 列表面板右上角关闭叉
        if (menu_ == kMenuPlaylist && close_rect_.contains(geom.mx, geom.cy)) {
            menu_ = kMenuNone;
            layoutCanvas();
            refreshMouseGeom(geom);
            dirty_ = true;
            return true;
        }
        // 滚动条：拖拇指 / 点轨道翻页
        if (menu_ == kMenuPlaylist && !sb_track_.empty()) {
            const int n = (int)playlist_.titles.size();
            const int max_rows = playlistMaxRows();
            const int max_scroll = std::max(0, n - max_rows);
            if (sb_thumb_.contains(geom.mx, geom.cy)) {
                sb_drag_ = true;
                sb_drag_dy_ = (int)std::lround(geom.cy) - sb_thumb_.y;
                dirty_ = true;
                return true;
            }
            if (sb_track_.contains(geom.mx, geom.cy)) {
                const bool down = geom.cy > sb_thumb_.y + sb_thumb_.h / 2;
                const int sc = playlist_scroll_ + (down ? max_rows : -max_rows);
                playlist_scroll_ = std::max(0, std::min(max_scroll, sc));
                layoutCanvas();
                refreshMouseGeom(geom);
                dirty_ = true;
                return true;
            }
        }
        const int row = hitRow(geom);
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
                playlist_sel_ = r.index;   // 鼠标点选同步高亮
                if (out) {
                    out->type = ControlBarAction::SelectPlaylist;
                    out->index = r.index;
                }
                // 切台不再关闭列表：同一窗口换源，面板保持不动，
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
            } else if (menu_ == kMenuContext) {
                // 右键上下文菜单：r.index 为动作码（0..7 默认项；>=100 自定义项）
                if (out) {
                    if (r.index >= 100) {
                        out->type = ControlBarAction::CustomMenu;
                        out->index = r.index - 100;
                    } else {
                        switch (r.index) {
                            case 0: out->type = ControlBarAction::TogglePlay; break;
                            case 1: out->type = ControlBarAction::ToggleSubtitle; break;
                            case 2: out->type = ControlBarAction::NextSubtitle; break;
                            case 3: out->type = ControlBarAction::NextAudio; break;
                            case 4: out->type = ControlBarAction::AbLoop; break;
                            case 5: out->type = ControlBarAction::Screenshot; break;
                            case 6: out->type = ControlBarAction::ToggleFullscreen; break;
                            case 7: out->type = ControlBarAction::DiagExport; break;
                            default: break;
                        }
                    }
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
            refreshMouseGeom(geom);
            dirty_ = true;
            return true;
        }
        if (menu_rect_.contains(geom.mx, geom.cy)) {
            return true;   // 面板空白：吞掉
        }
        if (!geom.in_bar) {
            menu_ = kMenuNone;
            layoutCanvas();
            refreshMouseGeom(geom);
            dirty_ = true;
            return true;   // 点条外关闭菜单，并吞掉这一击（不穿透成 seek）
        }
        menu_ = kMenuNone;   // 点底栏：关菜单后继续按底栏处理
        layoutCanvas();
        refreshMouseGeom(geom);
    }

    const int h = hitBar(geom);
    if (h == 1 && out) {
        out->type = ControlBarAction::TogglePlay;
        return true;
    }
    if (h == 2) {
        dragging_ = true;
        preview_valid_ = false;   // 旧缩略图不带到新一次拖动
        const double t = (dur > 0.0)
                             ? (double)(geom.mx - track_.x) / std::max(1, track_.w) * dur
                             : 0.0;
        drag_time_ = std::max(0.0, std::min(dur > 0.0 ? dur : 0.0, t));
        last_seek_emit_ms_ = now_ms;
        noteSeekTarget(drag_time_, now_ms);
        layoutCanvas();
        refreshMouseGeom(geom);
        if (out) {
            out->type = ControlBarAction::Seek;
            out->value = drag_time_;
        }
        dirty_ = true;
        return true;
    }
    if (h == 3 && out) {
        double f = (double)(geom.mx - vol_.x) / std::max(1, vol_.w);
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
        // 点同一个按钮要关闭：鼠标按下时菜单已被上面的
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
        refreshMouseGeom(geom);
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
    return geom.in_bar;   // 点在条内空白处：吞掉，避免穿透
}

bool ControlBar::handleMouseButtonUp(long long now_ms, ControlBarAction* out,
                                     MouseGeom& geom) {
    show(now_ms);
    if (sb_drag_) {   // 结束滚动条拖拽（不触发 seek）
        sb_drag_ = false;
        dirty_ = true;
        return true;
    }
    if (dragging_) {
        dragging_ = false;
        noteSeekTarget(drag_time_, now_ms);
        layoutCanvas();
        refreshMouseGeom(geom);
        if (out) {
            out->type = ControlBarAction::Seek;
            out->value = drag_time_;
        }
        dirty_ = true;
        return true;
    }
    return false;
}

void ControlBar::resetInteraction() {
    const bool was_active = dragging_ || sb_drag_;
    dragging_ = false;
    sb_drag_ = false;
    sb_drag_dy_ = 0;
    if (was_active) dirty_ = true;
}

bool ControlBar::handleMouseWheel(const jishi::platform::MnpEvent& ev,
                                  double pos, double dur, int volume,
                                  long long now_ms, ControlBarAction* out) {
    show(now_ms);
    if (!visible_ || fade_alpha_ <= 0) return false;
    // 水平滚轮（wheel_x）：歌单面板无横向滚动，忽略不吞；普通态 = 相对 seek ∓5s。
    // 注：一次事件只产出一个 ControlBarAction，斜向滚动同到两轴时优先处理水平 seek，
    // 本事件不再处理竖直分量（不吞的单击/横向行为保持不变）。
    if (ev.wheel_x != 0) {
        if (menu_ == kMenuPlaylist) return false;
        if (dur > 0) {
            double target = pos + ev.wheel_x * 5.0;
            target = std::max(0.0, std::min(dur, target));
            if (out) {
                out->type = ControlBarAction::Seek;
                out->value = target;
            }
            dirty_ = true;
            return true;
        }
        return false;
    }
    if (ev.wheel_y == 0) return false;
    if (menu_ == kMenuPlaylist) {
        // 列表面板滚轮：滚动可见窗口（不调音量）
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
    if (out) {
        out->type = ControlBarAction::SetVolume;
        out->value = v;
    }
    dirty_ = true;
    return true;
}

bool ControlBar::handleEvent(const jishi::platform::MnpEvent& ev, int win_w,
                             int win_h, bool paused, double pos, double dur,
                             int volume, long long now_ms,
                             ControlBarAction* out) {
    using jishi::platform::MnpEventType;
    (void)paused;
    if (!controlBarEnabled()) return false;
    if (out) *out = ControlBarAction{};

    if (ev.type == MnpEventType::KeyDown) return handleKeyDown(ev, out);

    // 失焦后松手事件可能不再到达（SDL 不做鼠标捕获；Win32 捕获被系统
    // 收回时也可能丢 WM_LBUTTONUP）：拖拽态在此兜底清掉，否则控制条常驻、
    // 预览被持续请求、进度条冻结在拖动目标。菜单保持打开，不在此关闭。
    if (ev.type == MnpEventType::FocusLost) {
        resetInteraction();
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

    MouseGeom geom;
    geom.mx = ev.mouse_x;
    geom.my = ev.mouse_y;
    refreshMouseGeom(geom);

    if (ev.type == MnpEventType::MouseMove) {
        return handleMouseMove(dur, now_ms, out, geom);
    }
    // 右键上下文菜单：任意位置（含视频区）切换；再次右键关闭
    if (ev.type == MnpEventType::MouseButtonDown && ev.mouse_button == 3) {
        if (menu_ == kMenuContext) {
            menu_ = kMenuNone;
        } else {
            menu_ = kMenuContext;
            ctx_mx_ = geom.mx;
            ctx_my_ = geom.my;
        }
        layoutCanvas();
        refreshMouseGeom(geom);
        dirty_ = true;
        show(now_ms);
        return true;
    }
    if (ev.type == MnpEventType::MouseButtonDown && ev.mouse_button == 1) {
        return handleMouseButtonDown(dur, now_ms, out, geom);
    }
    if (ev.type == MnpEventType::MouseButtonUp && ev.mouse_button == 1) {
        return handleMouseButtonUp(now_ms, out, geom);
    }
    if (ev.type == MnpEventType::MouseWheel) {
        return handleMouseWheel(ev, pos, dur, volume, now_ms, out);
    }
    return false;
}

}  // namespace ui
}  // namespace jishi
