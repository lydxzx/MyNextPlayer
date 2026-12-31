#include "image_encode.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

namespace jishi {
namespace render {

namespace {

void writeBe32(unsigned char* p, uint32_t v) {
    p[0] = static_cast<unsigned char>((v >> 24) & 0xFF);
    p[1] = static_cast<unsigned char>((v >> 16) & 0xFF);
    p[2] = static_cast<unsigned char>((v >> 8) & 0xFF);
    p[3] = static_cast<unsigned char>(v & 0xFF);
}

void appendBe32(std::vector<unsigned char>& out, uint32_t v) {
    unsigned char b[4];
    writeBe32(b, v);
    out.insert(out.end(), b, b + 4);
}

uint32_t crc32Update(uint32_t crc, const unsigned char* data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) {
            crc = (crc & 1) ? (crc >> 1) ^ 0xEDB88320u : (crc >> 1);
        }
    }
    return crc;
}

void appendChunk(std::vector<unsigned char>& out, const char type[4],
                 const unsigned char* data, size_t len) {
    appendBe32(out, static_cast<uint32_t>(len));
    const size_t type_off = out.size();
    out.insert(out.end(), type, type + 4);
    if (len) out.insert(out.end(), data, data + len);
    uint32_t crc = crc32Update(0xFFFFFFFFu, out.data() + type_off, 4 + len);
    crc ^= 0xFFFFFFFFu;
    appendBe32(out, crc);
}

// PNG（8-bit RGB，filter=0）：zlib 头 + 一系列 stored deflate 块（BTYPE=00）。
// 不压缩，但完全符合 PNG 规范且零外部依赖——部分 vcpkg 静态 FFmpeg 未编入
// libavcodec 的 PNG 编码器，不能假设 avcodec_find_encoder(AV_CODEC_ID_PNG) 可用。
bool encodePng(const PpmView& ppm, const std::string& out_path) {
    // 原始扫描线：每行 1 字节 filter type 0 + w*3 字节 RGB
    const size_t row = static_cast<size_t>(ppm.width) * 3u;
    const size_t raw_len = static_cast<size_t>(ppm.height) * (row + 1u);
    std::vector<unsigned char> raw(raw_len);
    for (int y = 0; y < ppm.height; ++y) {
        unsigned char* dst = raw.data() + static_cast<size_t>(y) * (row + 1u);
        dst[0] = 0;
        std::memcpy(dst + 1, ppm.rgb + static_cast<size_t>(y) * row, row);
    }

    // Adler32
    uint32_t a = 1, b = 0;
    for (unsigned char x : raw) {
        a = (a + x) % 65521u;
        b = (b + a) % 65521u;
    }
    const uint32_t adler = (b << 16) | a;

    std::vector<unsigned char> idat;
    idat.reserve(raw_len + 64);
    idat.push_back(0x78);  // zlib CMF: CM=8, CINFO=7
    idat.push_back(0x01);  // FLG: 校验 (0x7801 % 31 == 0)，无字典
    size_t pos = 0;
    while (pos < raw_len) {
        const size_t chunk = (raw_len - pos > 65535u) ? 65535u : (raw_len - pos);
        const bool last = (pos + chunk == raw_len);
        idat.push_back(last ? 0x01 : 0x00);  // BFINAL + BTYPE=00
        const uint16_t len = static_cast<uint16_t>(chunk);
        const uint16_t nlen = static_cast<uint16_t>(~len);
        idat.push_back(static_cast<unsigned char>(len & 0xFF));
        idat.push_back(static_cast<unsigned char>((len >> 8) & 0xFF));
        idat.push_back(static_cast<unsigned char>(nlen & 0xFF));
        idat.push_back(static_cast<unsigned char>((nlen >> 8) & 0xFF));
        idat.insert(idat.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                    raw.begin() + static_cast<std::ptrdiff_t>(pos + chunk));
        pos += chunk;
    }
    appendBe32(idat, adler);

    std::vector<unsigned char> png;
    static const unsigned char kSig[] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    png.insert(png.end(), kSig, kSig + sizeof(kSig));
    unsigned char ihdr[13] = {};
    writeBe32(ihdr, static_cast<uint32_t>(ppm.width));
    writeBe32(ihdr + 4, static_cast<uint32_t>(ppm.height));
    ihdr[8] = 8;   // bit depth
    ihdr[9] = 2;   // color type: truecolor RGB
    ihdr[10] = 0;  // compression
    ihdr[11] = 0;  // filter
    ihdr[12] = 0;  // interlace
    appendChunk(png, "IHDR", ihdr, sizeof(ihdr));
    appendChunk(png, "IDAT", idat.data(), idat.size());
    appendChunk(png, "IEND", nullptr, 0);

    FILE* out = std::fopen(out_path.c_str(), "wb");
    if (!out) return false;
    const bool ok = std::fwrite(png.data(), 1, png.size(), out) == png.size();
    return std::fclose(out) == 0 && ok;
}

}  // namespace

bool mnpEncodePpmToImage(const std::string& ppm_path,
                         const std::string& out_path,
                         const std::string& ext) {
    const std::string fmt = mnpScreenshotExt(ext);
    if (fmt == "ppm") return true;
    if (ppm_path.empty() || out_path.empty() || (fmt != "png" && fmt != "jpg")) {
        return false;
    }

    FILE* fp = std::fopen(ppm_path.c_str(), "rb");
    if (!fp) return false;
    std::vector<unsigned char> raw;
    unsigned char buf[65536];
    for (;;) {
        const size_t n = std::fread(buf, 1, sizeof(buf), fp);
        if (n > 0) raw.insert(raw.end(), buf, buf + n);
        if (n < sizeof(buf)) break;
    }
    std::fclose(fp);

    PpmView ppm;
    if (!mnpParsePpmHeader(raw.data(), raw.size(), &ppm)) return false;
    if (fmt == "png") return encodePng(ppm, out_path);

    // JPEG：FFmpeg MJPEG 编码器（RGB24 → YUVJ420P）
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!codec) return false;
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) return false;
    ctx->width = ppm.width;
    ctx->height = ppm.height;
    ctx->time_base = {1, 25};
    ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;

    SwsContext* sws = sws_getContext(ppm.width, ppm.height, AV_PIX_FMT_RGB24,
                                     ppm.width, ppm.height, AV_PIX_FMT_YUVJ420P,
                                     SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sws) {
        avcodec_free_context(&ctx);
        return false;
    }

    bool ok = false;
    if (avcodec_open2(ctx, codec, nullptr) >= 0) {
        AVFrame* frame = av_frame_alloc();
        if (frame) {
            frame->format = ctx->pix_fmt;
            frame->width = ctx->width;
            frame->height = ctx->height;
            if (av_frame_get_buffer(frame, 32) >= 0) {
                const uint8_t* src_rows[4] = {ppm.rgb, nullptr, nullptr, nullptr};
                int src_strides[4] = {ppm.width * 3, 0, 0, 0};
                sws_scale(sws, src_rows, src_strides, 0, ppm.height,
                          frame->data, frame->linesize);
                AVPacket* pkt = av_packet_alloc();
                if (pkt) {
                    FILE* out = std::fopen(out_path.c_str(), "wb");
                    if (out) {
                        ok = (avcodec_send_frame(ctx, frame) >= 0);
                        auto drain = [&]() {
                            for (;;) {
                                const int rc = avcodec_receive_packet(ctx, pkt);
                                if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) break;
                                if (rc < 0) { ok = false; break; }
                                if (std::fwrite(pkt->data, 1, pkt->size, out) != pkt->size) {
                                    ok = false;
                                }
                                av_packet_unref(pkt);
                                if (!ok) break;
                            }
                        };
                        if (ok) drain();
                        if (ok && avcodec_send_frame(ctx, nullptr) >= 0) drain();
                        if (std::fclose(out) != 0) ok = false;
                    }
                    av_packet_free(&pkt);
                }
            }
            av_frame_free(&frame);
        }
    }
    if (sws) sws_freeContext(sws);
    avcodec_free_context(&ctx);
    return ok;
}

}}  // namespace jishi::render
