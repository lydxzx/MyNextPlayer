// Linux 端窗口图标的解码实现（X11 与 SDL 两个后端共用）。
//
// 用 libpng 而不是自己解 PNG：libpng 已经是本项目的链接依赖（freetype 的
// 内嵌位图支持，Linux 侧 png16 / Windows 侧 libpng16 都在链接表里），
// 不必再引入第三方源码；也没有 stb 之类的额外 vendored 头文件要维护。
// 本文件只在非 Windows 编译，Windows 构建看不到 png.h。
#include "platform/window_icon.h"

#if !defined(_WIN32)

#include <png.h>

#include <cstdio>
#include <cstring>

// 构建期由 cmake/embed_font.py 生成（${CMAKE_BINARY_DIR}/generated/window_icon_data.cpp）
extern const unsigned char kWindowIconPngData[];
extern const size_t kWindowIconPngSize;

namespace jishi { namespace platform {

namespace {

struct PngMemReader {
    const unsigned char* data;
    size_t size;
    size_t pos;
};

void readFromMemory(png_structp png, png_bytep out, png_size_t n) {
    PngMemReader* r = static_cast<PngMemReader*>(png_get_io_ptr(png));
    if (!r || r->pos + n > r->size) {
        png_error(png, "icon png: truncated");
        return;
    }
    std::memcpy(out, r->data + r->pos, n);
    r->pos += n;
}

}  // namespace

bool embeddedWindowIcon(int* w, int* h, std::vector<unsigned char>* rgba) {
    if (w) *w = 0;
    if (h) *h = 0;
    if (!rgba) return false;
    rgba->clear();
    if (!kWindowIconPngData || kWindowIconPngSize < 8) return false;
    if (png_sig_cmp(kWindowIconPngData, 0, 8) != 0) return false;

    png_structp png =
        png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_read_struct(&png, nullptr, nullptr);
        return false;
    }
    std::vector<png_bytep> rows;
    // libpng 的错误路径就是 longjmp：只在这里统一收尾，避免半解码状态泄漏。
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }

    PngMemReader reader{kWindowIconPngData, kWindowIconPngSize, 0};
    png_set_read_fn(png, &reader, readFromMemory);
    png_read_info(png, info);

    const png_uint_32 pw = png_get_image_width(png, info);
    const png_uint_32 ph = png_get_image_height(png, info);
    const int color = png_get_color_type(png, info);
    const int depth = png_get_bit_depth(png, info);
    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA) {
        png_set_gray_to_rgb(png);
    }
    if (!(color & PNG_COLOR_MASK_ALPHA) && !png_get_valid(png, info, PNG_INFO_tRNS)) {
        png_set_add_alpha(png, 0xFF, PNG_FILLER_AFTER);
    }
    png_read_update_info(png, info);

    const size_t rowbytes = png_get_rowbytes(png, info);
    if (pw == 0 || ph == 0 || rowbytes != static_cast<size_t>(pw) * 4) {
        png_destroy_read_struct(&png, &info, nullptr);
        return false;
    }
    rgba->resize(rowbytes * ph);
    rows.resize(ph);
    for (png_uint_32 y = 0; y < ph; ++y) {
        rows[y] = rgba->data() + static_cast<size_t>(y) * rowbytes;
    }
    png_read_image(png, rows.data());
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);

    if (w) *w = static_cast<int>(pw);
    if (h) *h = static_cast<int>(ph);
    return true;
}

}}  // namespace jishi::platform

#endif  // !_WIN32
