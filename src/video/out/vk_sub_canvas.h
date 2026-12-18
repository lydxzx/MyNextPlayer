#ifndef MNP_VIDEO_OUT_VK_SUB_CANVAS_H
#define MNP_VIDEO_OUT_VK_SUB_CANVAS_H

#include <math.h>

// Vulkan 字幕 CPU 合成画布包围盒（纯函数，可单元测试）。
//
// vk_renderer.c::vk_render_subtitles 旧写法：
//   int cx0 = (minx > 0.0f) ? (int)minx : 0;
//   int cx1 = (maxx < (float)dw) ? (int)maxx : dw;   // ← 向零截断
// 子像素包围盒的右/下边界被向零截断（如 maxx=100.7 → 100），覆盖 [100,101)
// 的那一列像素被排除在画布外，非整数缩放下字幕最右列/最下行字的边缘被裁掉。
// 正确：起点 floor（正整数即 (int)），终点 ceil。

static inline void mnpSubCanvasRect(float minx, float miny, float maxx, float maxy,
                                    int dw, int dh,
                                    int* out_x0, int* out_y0, int* out_x1, int* out_y1) {
    int cx0 = (minx > 0.0f) ? (int)minx : 0;
    int cy0 = (miny > 0.0f) ? (int)miny : 0;
    int cx1 = (maxx < (float)dw) ? (int)ceilf(maxx) : dw;
    int cy1 = (maxy < (float)dh) ? (int)ceilf(maxy) : dh;
    if (out_x0) *out_x0 = cx0;
    if (out_y0) *out_y0 = cy0;
    if (out_x1) *out_x1 = cx1;
    if (out_y1) *out_y1 = cy1;
}

#endif  // MNP_VIDEO_OUT_VK_SUB_CANVAS_H