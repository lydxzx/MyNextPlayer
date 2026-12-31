#ifndef MNP_AUDIO_IEC61937_H
#define MNP_AUDIO_IEC61937_H

// IEC 61937（S/PDIF 压缩音频直通）封装：AC-3 数据突发（burst）。
//
// 规范口径（与 FFmpeg libavformat/spdifenc.c 逐字对齐）：
//   · 4 个 16-bit 前导字（写入 S16LE PCM 承载流，按小端）：
//       Pa = 0xF872, Pb = 0x4E1F,
//       Pc = data_type（0x01 | (bitstream_mode << 8)）,
//       Pd = FFALIGN(payload_bytes, 2) << 3（有效载荷的 bit 数）；
//   · AC-3 一个 burst = 1536 采样 × 2ch × 16bit = 6144 字节，数据不足补零；
//   · bitstream_mode 取自 AC-3 帧头 data[5] & 0x07。
//
// 纯函数 + 纯头，便于 logic 单测直接覆盖（无 FFmpeg/设备依赖）。

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace jishi {
namespace audio {

constexpr int kAc3BurstSamples = 1536;   // 一个 AC-3 burst 承载的采样数
constexpr int kAc3BurstBytes = 6144;     // 1536 * 2ch * 2 bytes
constexpr int kIec61937PreambleBytes = 8;

// 把一帧 AC-3 数据封装为一个 6144 字节的 IEC61937 burst。
// data 必须为完整 AC-3 帧（前两字节 0x0B77 同步字）；size 超过 burst 容量返回 false。
inline bool iec61937EncapsulateAc3(const uint8_t* data, size_t size,
                                   std::vector<uint8_t>* out) {
    if (!data || size < 6 || !out) return false;
    if (data[0] != 0x0B || data[1] != 0x77) return false;
    if (size + kIec61937PreambleBytes > static_cast<size_t>(kAc3BurstBytes)) {
        return false;
    }
    const unsigned data_type = 0x01u | ((unsigned)(data[5] & 0x07) << 8);
    const unsigned length_bits =
        (unsigned)((size + 1u) & ~static_cast<size_t>(1u)) << 3;

    out->assign(static_cast<size_t>(kAc3BurstBytes), 0);
    uint8_t* p = out->data();
    const uint16_t hdr[4] = {
        0xF872, 0x4E1F,
        static_cast<uint16_t>(data_type),
        static_cast<uint16_t>(length_bits),
    };
    for (int i = 0; i < 4; ++i) {
        // S16LE 承载：低字节在前
        p[i * 2] = static_cast<uint8_t>(hdr[i] & 0xFF);
        p[i * 2 + 1] = static_cast<uint8_t>((hdr[i] >> 8) & 0xFF);
    }
    std::memcpy(p + kIec61937PreambleBytes, data, size);
    if (size & 1u) {
        // 奇数长度：最后一字节移到 16-bit 字的高字节（低字节 0），与 FFmpeg
        // spdif_write_packet 的 "lone byte MSB aligned" 口径一致。
        const uint8_t last = data[size - 1];
        p[kIec61937PreambleBytes + size - 1] = 0;
        p[kIec61937PreambleBytes + size] = last;
    }
    return true;
}

}}  // namespace jishi::audio

#endif  // MNP_AUDIO_IEC61937_H
