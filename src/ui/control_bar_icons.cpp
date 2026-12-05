// 控制栏图标绘制（自 control_bar.cpp 原样迁出，行为不变）。
#include "ui/control_bar.h"

#include <algorithm>

namespace jishi { namespace ui {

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

// 字幕图标：圆角框 + 两段字幕线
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

// 音轨图标：音符（实心符头 + 符干 + 符尾）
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

// 截图图标：相机（机身 + 取景凸起 + 镜头）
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

// 上一/下一频道：单个三角 + 竖线（竖线表示“跳到边界”）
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

// 播放列表图标：三条横线 + 行首圆点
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


}} // namespace jishi::ui
