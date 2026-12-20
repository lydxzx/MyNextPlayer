#pragma once
// Batch 70：libass 位图颜色 → SDL 纹理上传字节的纯函数与配对纹理格式。
// 由 tests/test_ass_sdl_format.cpp 钉住（logic）。
//
// 实测口径（libass 0.17.5，探针：样式 PrimaryColour &H00123456）：
//   ASS_Image::color == 0x56341200 == 0xRRGGBBAA（R=>>24, G=>>16, B=>>8；低字节 alpha 恒 0，
//   真实透明度由 bitmap coverage 驱动）。红 &H000000FF → 0xFF000000、白 → 0xFFFFFF00。
// SDL 打包格式内存序（SDL_MapRGBA 实测，小端）：
//   SDL_PIXELFORMAT_ABGR8888 → 内存 R,G,B,A
//   SDL_PIXELFORMAT_ARGB8888 → 内存 B,G,R,A
// 旧实现把 B,G,R,A 写序的缓冲上传到 ABGR8888 纹理 ⇒ 软件 SDL 路径彩色字幕 R/B 互换
// （红字幕显示成蓝，白/灰字幕无感，所以一直没暴露）。

#include <cstdint>

#include <SDL2/SDL.h>

namespace jishi {
namespace render {

// 把 ASS_Image::color + bitmap coverage 写成 SDL 纹理上传的一像素（内存序 B,G,R,A）。
inline void assImageToSdlBytes(std::uint32_t color, unsigned char coverage,
                               unsigned char out[4]) {
    const unsigned char r = static_cast<unsigned char>((color >> 24) & 0xFF);
    const unsigned char g = static_cast<unsigned char>((color >> 16) & 0xFF);
    const unsigned char b = static_cast<unsigned char>((color >> 8) & 0xFF);
    out[0] = b;
    out[1] = g;
    out[2] = r;
    out[3] = coverage;
}

// 与 assImageToSdlBytes 的 B,G,R,A 写序配对：SDL ARGB8888 小端内存序 B,G,R,A。
constexpr std::uint32_t kAssSdlTextureFormat = SDL_PIXELFORMAT_ARGB8888;

}  // namespace render
}  // namespace jishi