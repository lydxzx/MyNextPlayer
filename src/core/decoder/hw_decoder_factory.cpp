#include "hw_decoder_factory.h"

#include "core/config/mnp_env.h"
#include "util/log.h"

#include <cstring>
#include <cctype>

#include "core/decoder/cuda_gfx.h"

namespace jishi { namespace core {

// 【#143/#46 跨适配器门控共用】厂商词提取。
// 原为 async_pipeline.cpp 的 static gpuVendorOf()：外部 GL interop 入口与
// 传输模式协商两处共用 → 收口到解码侧唯一归属，逻辑一字不变（小写化 + 关键词）。
std::string gpuVendorTag(const std::string& s) {
    std::string s2;
    for (char c : s) {
        s2 += static_cast<char>(tolower(static_cast<unsigned char>(c)));
    }
    if (s2.find("nvidia") != std::string::npos ||
        s2.find("geforce") != std::string::npos) {
        return "nvidia";
    }
    if (s2.find("intel") != std::string::npos) return "intel";
    if (s2.find("amd") != std::string::npos ||
        s2.find("radeon") != std::string::npos) {
        return "amd";
    }
    return "";
}

// ── 传输模式协商（自 AsyncPipeline::load() 逐字搬入；只改位置不改逻辑）──
HwTransferDecision HwDecoderFactory::negotiateTransferMode(
        HwBackend hw_backend, bool hw_decoding, const std::string& hw_adapter_name,
        int hw_sw_format, AVBufferRef* hw_device_ctx,
        const RenderInteropCaps& caps, bool headless) {
    HwTransferDecision d;
    // 【渲染 API】头less 模式：无 GL 上下文——interop（tmode=2，需 GL probe）
    // 不可用，但 pinned 异步（tmode=1，纯 CUDA D2H）照常允许——SYNC-CPU
    // 每帧同步拷贝会让 4K headless 恒定滞后 ~0.55s（实测）
    // 【第9章 R 项/P2b】判据来自 Renderer::gpuPathActive()：它认 gl 也认 d3d11
    //（含 direct3d11 拼法）。管线里不要再留第二份后端名清单——上次就是这么漏的。
    const bool use_gpu = caps.gpu_path;
    int tmode = 0;
    // 【解码路径可观测】D3D11 的 sw_format 要首帧才读得到，此时若 interop 能力
    // 在，mode 0 只是**暂定**——标记出来，日志就别写 SYNC-CPU 冒充终态
    bool d3d11_negotiation_pending = false;
    bool vaapi_negotiation_pending = false;
    bool cuda_negotiation_pending = false;
    if (hw_decoding && hw_backend == HwBackend::CUDA) {
        if (!headless && use_gpu) {
            // 提取 FFmpeg 的 CUDA 上下文/流，GL 当前线程上探测 interop
            jishi::gfx::cuda_gfx_set_context(hw_device_ctx);
            const char* fi = mnp_env("MNP_FORCE_INTEROP");
            const bool force_interop = (fi && strcmp(fi, "1") == 0);
            // MNP_NO_INTEROP=1 是 A/B 开关：协商期直接关掉零拷贝（落 pinned）。
            const char* ni = mnp_env("MNP_NO_INTEROP");
            const bool no_interop = (ni && strcmp(ni, "1") == 0);
            // load 阶段 hw_frames_ctx 尚未挂载（FFmpeg 首帧才协商格式），
            // sf 在这里通常是 NONE。探测只注册一张 4x4 纹理，代价可忽略。
            const int sf = hw_sw_format;
            const bool swfmt_ok = (sf == AV_PIX_FMT_NV12 ||
                                   sf == AV_PIX_FMT_P010LE || sf == AV_PIX_FMT_P010BE);
            const bool probe_ok = no_interop ? false : (caps.probe_cuda && caps.probe_cuda());
            const bool pinned_ok = jishi::gfx::cuda_gfx_pinned_available();
            if (force_interop) {
                // 诊断开关：即使探测失败也强制 interop（首帧注册失败会降级）
                tmode = 2;
            } else if (probe_ok) {
                // 同卡即乐观开启零拷贝：探测成功说明 GL 纹理能被 CUDA 注册。
                // 真实 sw_format 与首帧注册结果由 postProcessHwFrame 确认一次：
                // 支持 NV12/P010 且注册成功保持 2，否则降 1（pinned）。
                d.interop_available = true;
                d.passthrough_target = 2;
                if (swfmt_ok) {
                    tmode = 2;
                } else {
                    tmode = 0;   // 待首帧确认，别谎报 SYNC-CPU
                    cuda_negotiation_pending = true;
                }
            } else if (pinned_ok) {
                tmode = 1;
            }
            if (!probe_ok) {
                // 协商失败诊断：CUDA 驱动返回码 + GL 侧与 CUDA 侧设备名/厂商，
                // cross_adapter=1 表示解码卡与渲染卡不同厂商（跨卡必然注册失败）。
                const std::string cuda_dev = hw_adapter_name;
                const std::string gl_dev = caps.renderer_name;
                const std::string v_cuda = gpuVendorTag(cuda_dev),
                                  v_gl = gpuVendorTag(gl_dev);
                const bool cross_adapter =
                    (!v_cuda.empty() && !v_gl.empty() && v_cuda != v_gl);
                MNP_LOGW_STREAM_ERR("GL", "cuda.interop state="
                    << (no_interop ? "disabled" : "unavailable")
                    << " reason=" << (no_interop ? "no_interop_env" : "probe_failed")
                    << " ret=" << jishi::gfx::cuda_gfx_last_gl_interop_error()
                    << " ctx_ready=" << (jishi::gfx::cuda_gfx_context_ready() ? 1 : 0)
                    << " swfmt=" << sf
                    << " cuda_dev=\"" << cuda_dev << "\""
                    << " cuda_vendor=" << (v_cuda.empty() ? "unknown" : v_cuda.c_str())
                    << " gl_dev=\"" << gl_dev << "\""
                    << " gl_vendor=" << (v_gl.empty() ? "unknown" : v_gl.c_str())
                    << " cross_adapter=" << (cross_adapter ? 1 : 0)
                    << " -> 零拷贝不可用，落 "
                    << (tmode == 1 ? "pinned 异步 DtoH" : "同步 DtoH"));
            } else if (cuda_negotiation_pending) {
                MNP_LOGD_STREAM_OUT("GL", "cuda.interop state=pending ret=0"
                                << " cross_adapter=0 -> 首帧确认 sw_format 与注册结果");
            }
        } else if (headless) {
            // 【修改324】headless 也必须先绑定 CUDA 上下文：pinned_available()
            // 只说明驱动层可用，而 cuda_gfx_pinned_transfer() 还要求 g_ctx_ready。
            // 旧代码没这一步 ⇒ 嵌入式 Qt 每场第一条日志都是"pinned unavailable
            // -> sync"，把本来可用的异步路径白白降级。
            jishi::gfx::cuda_gfx_set_context(hw_device_ctx);
            if (jishi::gfx::cuda_gfx_pinned_available()) {
                tmode = 1;  // pinned 异步 D2H（无 GL 依赖）
            }
        }
    }
    // ── 【蓝图 P 项】D3D11VA transfer mode 协商：interop 零拷贝 ──
    // （WGL_NV_DX_interop2 探测由窗口系统建上下文时完成并存成员，
    //   经 renderer_.d3d11InteropAvailable() 导出；MNP_NO_INTEROP=1
    //   强制关——验证三件套的回退路径开关；D3D11VA 无 pinned 等价物，
    //   协商失败直接落 SYNC-CPU）
    else if (hw_decoding && hw_backend == HwBackend::D3D11VA) {
#ifdef _WIN32
        if (!headless && use_gpu) {
            const char* ni = mnp_env("MNP_NO_INTEROP");
            // 【R-P2b】MNP_NO_INTEROP 关的是"跨 API 共享"；D3D11 后端根本不跨
            // API，所以这个开关对它没有意义（别让它把同 API 直采也一起关掉）
            const bool d3d_backend = caps.using_d3d11;
            bool no_interop = !d3d_backend && (ni && strcmp(ni, "1") == 0);
            int sf = hw_sw_format;
            bool swfmt_ok = (sf == AV_PIX_FMT_NV12 ||
                             sf == AV_PIX_FMT_P010LE || sf == AV_PIX_FMT_P010BE);
            // 跨 API 要 WGL_NV_DX_interop2；同 API 直采没有这个前提（能力恒真），
            // 但它要求解码确实是 D3D11VA —— 外层 if 已经保证了
            bool avail = d3d_backend ? true : (caps.d3d11_interop && caps.d3d11_interop());
            // 【#46 能力门控】跨适配器不许零拷贝：WGL_NV_DX_interop2 能把
            // NVIDIA 的 D3D11 纹理开进 Intel 的 GL 上下文而不报错，但映射出来的
            // 内容是错的——实测同一媒体帧（pts=1.966667）与正确路径差 63% 字节
            //（bench/verify_t7_adapter.sh 判据②），而日志照样报"零拷贝"。
            // 判据用厂商词：解码侧 DXGI 卡名 vs 渲染侧 GL_RENDERER；两边都认得
            // 且不同 ⇒ 关掉 interop 落 SYNC-CPU（实测该路径逐位正确）。
            const std::string dec_name = hw_adapter_name;
            // 【R-P1】原来这里摸 gr_probe->api->priv 调 gl_get_renderer_name()
            const std::string gl_name = caps.renderer_name;
            const std::string vdec = gpuVendorTag(dec_name),
                              vgl = gpuVendorTag(gl_name);
            const bool cross_adapter = (!vdec.empty() && !vgl.empty() && vdec != vgl);
            if (cross_adapter) {
                MNP_LOGD_STREAM_OUT("GL", "跨适配器（解码=" << vdec << " " << dec_name
                                << " / 渲染=" << vgl << " " << gl_name
                                << "）-> 禁用零拷贝 interop，落 SYNC-CPU");
            }
            // 【interop 定界诊断】协商四条件逐项落日志（定位后移除）
            MNP_LOGD_STREAM_OUT("GL", "no_interop=" << no_interop
                              << " swfmt_ok=" << swfmt_ok << " (sf=" << sf << ")"
                              << " available=" << avail
                              << " cross_adapter=" << (cross_adapter ? 1 : 0)
                              << " hwdec=" << hw_decoding);
            // 【interop 协商下沉】load 阶段 getHwSwFormat 读不到 sw_format
            // （hw_frames_ctx 首帧协商才挂载）——把"能力可用"传给 decoder，
            // postProcessHwFrame 首帧时补完成 0→2 升级
            if (!no_interop && avail && !cross_adapter) {
                d.interop_available = true;
                // 【R-P2b】首帧升档的去向：GL 后端升 2（interop），D3D11 后端升 3（直采）
                d.passthrough_target = d3d_backend ? 3 : 2;
                d3d11_negotiation_pending = true;   // 首帧才会定档，现在别谎报
            }
            if (!no_interop && swfmt_ok && avail && !cross_adapter) {
                tmode = d3d_backend ? 3 : 2;
            }
        }
#endif
        d.is_d3d11_backend = true;
    }
    // ── 【VAAPI 零拷贝】Linux：DRM_PRIME → EGLImage → GL 纹理 ──
    // 与 D3D11 同形：load 阶段 sw_format 可能还读不到（hw_frames_ctx 首帧
    // 才挂载），这里先只宣告"能力可用"，由 postProcessHwFrame 首帧补 0→2。
    // 探测失败（缺 EGL dma-buf / GL_OES_EGL_image / VA 导出入口）⇒ 保持 SYNC-CPU。
    else if (hw_decoding && hw_backend == HwBackend::VAAPI) {
#ifndef _WIN32
        if (!headless && use_gpu && !caps.using_d3d11) {
            const char* ni = mnp_env("MNP_NO_INTEROP");
            const bool no_interop = (ni && strcmp(ni, "1") == 0);
            const int sf = hw_sw_format;
            const bool swfmt_ok = (sf == AV_PIX_FMT_NV12 ||
                                   sf == AV_PIX_FMT_P010LE || sf == AV_PIX_FMT_P010BE);
            const bool avail = !no_interop && caps.vaapi_egl && caps.vaapi_egl();
            MNP_LOGD_STREAM_OUT("GL", "vaapi.interop no_interop=" << no_interop
                              << " avail=" << avail << " swfmt=" << sf
                              << " swfmt_ok=" << swfmt_ok);
            if (avail) {
                d.interop_available = true;
                d.passthrough_target = 2;
                vaapi_negotiation_pending = true;
            }
            if (avail && swfmt_ok) tmode = 2;
        }
#endif
        d.is_vaapi_backend = true;
    }
    d.mode = tmode;
    d.pending = d3d11_negotiation_pending || vaapi_negotiation_pending ||
                cuda_negotiation_pending;
    (void)d3d11_negotiation_pending;
    (void)vaapi_negotiation_pending;
    (void)cuda_negotiation_pending;
    return d;
}

}} // namespace jishi::core
