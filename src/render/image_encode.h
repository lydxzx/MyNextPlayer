#ifndef JISHI_RENDER_IMAGE_ENCODE_H
#define JISHI_RENDER_IMAGE_ENCODE_H

// 截图编码：后端统一写 PPM（P6），本模块按需转成 PNG/JPEG。
// PNG 用零依赖的 stored-deflate 实现（部分 vcpkg 静态 FFmpeg 未编入 PNG 编码器）；
// JPEG 复用项目已依赖的 FFmpeg libavcodec/libswscale（MJPEG）。
// PPM 头解析为纯内联函数，便于 logic 单测直接覆盖。

#include <cstddef>
#include <cstdint>
#include <string>

namespace jishi {
namespace render {

struct PpmView {
    int width = 0;
    int height = 0;
    const unsigned char* rgb = nullptr;  // 指向 pixels + header_len，不含结尾
    size_t header_len = 0;
    size_t data_len = 0;
};

// 解析 P6 PPM（"P6\n<w> <h>\n255\n" + 3*w*h 字节）；返回 false 表示非法或不完整。
inline bool mnpParsePpmHeader(const unsigned char* data, size_t size, PpmView* out) {
    if (!data || !out || size < 16) return false;
    if (data[0] != 'P' || data[1] != '6') return false;
    size_t pos = 2;
    auto skipWs = [&]() {
        while (pos < size && (data[pos] == ' ' || data[pos] == '\t' ||
                              data[pos] == '\r' || data[pos] == '\n')) ++pos;
    };
    auto readInt = [&](int* v) {
        skipWs();
        if (pos >= size || data[pos] < '0' || data[pos] > '9') return false;
        int x = 0;
        while (pos < size && data[pos] >= '0' && data[pos] <= '9') {
            x = x * 10 + (data[pos] - '0');
            ++pos;
            if (x > 65536) return false;
        }
        *v = x;
        return true;
    };
    int w = 0, h = 0, maxval = 0;
    if (!readInt(&w) || !readInt(&h) || !readInt(&maxval)) return false;
    if (w <= 0 || h <= 0 || maxval != 255) return false;
    // 头与像素之间恰好一个空白字符
    if (pos >= size || (data[pos] != '\n' && data[pos] != '\r' &&
                        data[pos] != ' ' && data[pos] != '\t')) return false;
    ++pos;
    if (pos < size && data[pos - 1] == '\r' && data[pos] == '\n') ++pos;
    const size_t need = static_cast<size_t>(w) * static_cast<size_t>(h) * 3u;
    if (pos > size || size - pos < need) return false;
    out->width = w;
    out->height = h;
    out->header_len = pos;
    out->rgb = data + pos;
    out->data_len = need;
    return true;
}

// 规范化截图扩展名：png / jpg / ppm；空串或非法值回退默认 ppm。
inline std::string mnpScreenshotExt(const std::string& raw) {
    std::string s = raw;
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (s == "jpeg") return "jpg";
    if (s == "png" || s == "jpg" || s == "ppm") return s;
    return "ppm";
}

// 把 PPM 文件转码为 png / jpg；ppm 直接返回 true（无需转码）。
// 成功时 out_path 已写完；失败不写 out_path。
bool mnpEncodePpmToImage(const std::string& ppm_path,
                         const std::string& out_path,
                         const std::string& ext);

}}  // namespace jishi::render

#endif  // JISHI_RENDER_IMAGE_ENCODE_H
