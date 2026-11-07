#ifndef HW_FALLBACK_POLICY_H
#define HW_FALLBACK_POLICY_H

// =====================================================================
// 【修改71】HW 回退决策（纯逻辑，可单测：tests/test_hw_fallback.cpp）
//
// 背景：FFmpeg 的 avcodec_get_hw_config 是静态注册表（如 AV1 的 NVDEC
// hwaccel），avcodec_open2 时 NVDEC 能力检查是惰性的——"open 成功"不等于
// "GPU 真能解"（GTX 1050 Pascal 无 AV1 解码单元：open 成功、运行期必败）。
// 旧逻辑：无论何时都等连续 5 次错误才回退 → 白付 5 次失败解码 + 片头停顿。
//
// 决策：
//   - 启动窗口（该 HW 上下文尚未成功解出任何帧）：连续 2 次真实解码错误
//     才判死——单次瞬时错误（驱动/设备忙）不降级；真不支持的组合每个包都失败，
//     第二个包即回退
//   - 稳态（已成功出帧）：保持连续阈值，容忍瞬态位流/DPB 错误不脱硬解
// =====================================================================

#include <cstdint>

namespace jishi { namespace core {

inline bool hwFallbackNow(int consecutive_errors,
                          unsigned long long frames_decoded_ok,
                          int steady_threshold) {
    if (frames_decoded_ok == 0) {
        // 【修改349】启动窗口也要求连续 2 次错误：首启时驱动/GPU 偶发一次
        // 瞬时错误（设备忙、别的程序占用、首次上电）不应把整场降成软解。
        // 真不支持的组合（NVDEC+AV1 等）每一个包都会失败，第二个包即回退。
        return consecutive_errors >= 2;
    }
    return consecutive_errors >= steady_threshold;  // 稳态：连续阈值
}

// 【#90 修改208】这里**没有**新函数——记下来，免得下一轮又造一个恒等式当判据。
//
// 撞见的缺陷是：`active_hw_backend_` 在 tryInitHwDecoder 里只凭"`av_hwdevice_ctx_create`
// 建出设备 + `avcodec_open2` 返回 0"就置成 D3D11VA，而 **profile 硬件不支持不是这两步
// 会失败的事**——那是首帧 `get_format` 之后才判的：FFmpeg 的 ff_get_format 在 hwaccel
// 初始化失败时自己退回软件格式，然后正常出帧、不带任何错误码。于是 h264 High 4:4:4
// （`bars601_lossless.mp4`、`checker3_fhd.mp4`）全程 CPU 在解，日志却写
// "解码=硬件 D3D11VA · 传输=同步 DtoH"，与同一行的"首帧在内存"、下一行的
// "[POOL] 无 hw_frames_ctx（软解）"自相矛盾。
//
// 修法是把真值收在解码器自己身上：`Decoder::hw_path_engaged_` 只在**帧挂着
// `hw_frames_ctx`** 时置真（收帧处），`hw_decoded_frames_`（修改71 的启动窗口判死锚）
// 也只在置真之后才计数——原来那些软件帧被计成"硬解成功"，等于让这条判死线永远停在稳态。
//
// 这条判据没写成纯函数，因为"这一帧有没有 hw_frames_ctx"本来就是一次字段读取，
// 包一层只会得到一条永远不会红的断言。真正会红的是端到端那三条：
// `bench/verify_decode_attestation.sh`（4:4:4 必须报软解／真硬解必须仍报直采／
// 同一条 [DECODE] 行内部不许自相矛盾）。

}} // namespace jishi::core

#endif // HW_FALLBACK_POLICY_H
