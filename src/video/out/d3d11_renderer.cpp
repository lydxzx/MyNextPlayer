// =====================================================================
// 【第9章 R 项 / P2b】Direct3D11 渲染后端 —— 解码与渲染同一个 API
//
// 为什么要它（边界见修改146，别读成"CPU 打赢 mpv"）：本机 mpv 默认走 gpu+d3d11
// （解码渲染同 API、纹理直接绑）总 CPU 4.7%，而我们 D3D11VA 解码 + GL 渲染要
// 9.8~11.3%；把 mpv 也按到同一条跨 API 路径（`--gpu-api=opengl`）它要 26~27%。
// ⇒ 那 ~5 个点是**跨 API 共享的结构性成本**，唯一能拿回它的路是别再跨 API。
// 本文件做的事：用**帧自带的那个设备**（`AVFrame->hw_frames_ctx`）给解码纹理建
// 平面 SRV 直接采样，画到 DXGI 交换链上——没有 WGL、没有 keyed mutex、
// 没有每帧一次全屏拷贝，也就不需要 `d3d11_interop.cpp` 那套厂商相关的脆弱面。
//
// 三处"猜了就等于埋雷"的地方，都按证据写：
//  ① **直采路径不自建设备**。FFmpeg 的 D3D11VA 设备已在解码侧建好
//    （`AVD3D11VADeviceContext.device`）。换成自己的设备就又引入跨设备共享，
//    而且"解码卡即渲染卡"（修改129 那类静默画错的根因）就由构造保证了。
//    例外：软解帧/降级帧没有共享对象，这时自建设备是**正确**的（见 ensure_own_device）
//    ——不然 `--backend d3d11` 遇到软解就是一窗黑。
//  ② **平面/切片索引按实测定**（原 MNP_D3D11_PLANE_MODE 开关已删，开关的使命完成了）：
//    D3D11VA 的纹理是 Texture2DArray（实测 1920x1088、array=24、DXGI 格式 103=NV12、
//    BindFlags=0x208）。两种候选里
//      · 候选①（现采用）`FirstArraySlice=帧切片号, PlaneSlice=平面号` ⇒ 出图，
//        且与 GL 路径**同 pts 比色**在 9 根色条内部逐字节一致
//        （bench/tools/ppm_bars.py，见修改149）；
//      · 候选② `PlaneSlice=平面*array_size+切片` ⇒ CreateShaderResourceView1
//        直接失败（"平面 SRV 创建失败 plane_mode=1"），连"颜色不对"都不是。
//    留开关就是留一个"另一个值也许能用"的假悬念 ⇒ 删。
//  ③ **像素格式白名单**：只认 sw_format ∈ {NV12, P010LE, P010BE}；其余一律
//    init 失败 ⇒ 上层回退，不猜。
//
// 覆盖层（字幕/OSD/进度条/频谱）本阶段**不画**，并且明确打一行说明——
// 画不出来的东西必须让人看得见它不存在（修改69/129 的共同教训：静默最贵）。
// =====================================================================

#include "gpu_api.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "platform/mnp_gl_host.h"

#ifdef _WIN32

#include <windows.h>
#include <d3d11_1.h>   // 11.1 接口基线
#include <d3d11_3.h>   // ID3D11Device3::CreateShaderResourceView1 + D3D11_SHADER_RESOURCE_VIEW_DESC1（带 PlaneSlice 的那一版）
#include <d3d11_4.h>   // ID3D11Multithread
#include <dxgi1_3.h>
#include <dxgi1_6.h>   // 【P1-4】IDXGIOutput6::GetDesc1（显示 HDR 能力探测）
#include <d3dcompiler.h>
#include <dwmapi.h>    // 【#104】DwmGetCompositionTimingInfo：拿**精确**合成栅格周期
#include "video/out/present_sync.h"   // 【第10章 A/修改239】提交↔vblank 配对
#include "video/out/peak_estimator.h" // 【P1-2b】HDR 峰值估计（probe + 直方图）
#include "video/out/win_vsync_trace.h"   // 【B-4】DWM 栅格实现与 GL/Vulkan 共用

#include <string>
#include <vector>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <atomic>
#include <memory>
#include <thread>
#include <direct.h>   // 【#95】_mkdir（DXBC 缓存目录）
#include "pipeline/startup_probe.h"  // 【#87】首帧分解打点（只在 MNP_STARTUP_PROFILE 下打印）
#include <cstring>
#include <iostream>

// FFmpeg 公共头没有 extern "C" 保护，仓库惯例是自行包住（见 hwdecoder.cpp），
// 否则 av_get_pix_fmt_name 会按 C++ 名字去找 ⇒ 链接期 LNK2019。
// 顺序有讲究：上面的 d3d11_*.h 必须**先**包含——hwcontext_d3d11va.h 自己会拉
// d3d11.h，而里面有 C++ 运算符重载，落在 extern "C" 块里直接 C2733；先包含一次
// 让它的 include guard 生效，块内那次 include 就成了空操作。
extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>   // av_get_pix_fmt_name（把 sw_format 打成可读名字，别让人猜）
#include <ass/ass.h>             // 【R-P3b】ASS_Image 定义（字幕链表的形状）
}

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")

namespace {

// ── HLSL：无顶点输入的全屏三角形 + 双平面采样 ──────────────────────
// SRV 里 ArraySize=1 ⇒ 着色器那边数组维只剩一个元素，切片号恒 0。
//
// 【为什么用 cbuffer + 三行 float4，不用 ConstantBuffer<T> / float3x3】
//  ① FXC 在本机（Win11 自带 d3dcompiler_47）对 `ConstantBuffer<CbData>` 直接
//    X3000 语法错误——首帧实测；`cbuffer` 块所有版本都吃。
//  ② HLSL 里一个 float3x3 **按行补齐到 16 字节**（占 48 字节），而 C++ 侧
//    9 个连续 float 只有 36 字节 ⇒ 布局错位，矩阵会静默读到 padding。
//    显式三行 float4 把布局写死，两边一字节不差。
static const char* kHlsl = R"HLSL(
struct PSIn { float4 pos : SV_Position; float2 uv : TEX0; };
cbuffer CB : register(b0) {
    float y_bias; float y_scale; float c_bias; float c_scale;
    float4 m0; float4 m1; float4 m2;   // YUV→RGB 矩阵的三行（xyz 有效）
    float uv_swap; float u_scale; float v_scale; float pad0;
    // 【P4】画面模式的取景框：xy = 起点(u,v)，zw = 跨度(du,dv)，单位是**有效画面**
    //（0..1，再乘 u_scale/v_scale 收到纹理的有效区）。letterbox 用满 (0,0,1,1)，
    // 填充/拉伸把视口铺满整个目标、改由这块窗口决定采样到哪一段——GL 那边是靠
    // 顶点超出裁剪面被裁掉，D3D11 的视口不许越出目标，所以等价改写成了 uv 窗口。
    float4 uv_win;
    // 【P4】HDR：mode 0=关 1=PQ 2=HLG（与 GL 的 tonemap_mode 同编号），peak = MaxCLL/203
    //（0 ⇒ 着色器里按 TRC 用默认 49.26 / 4.926，与 GL 同规则）
    float tonemap_mode; float tonemap_peak; float pad2; float pad3;
    // 【P2.5】MNP_SHARP：y_texel=纹理 UV 上的一个视频像素步长；sharpen=0 关
    float2 y_texel; float sharpen; float pad4;
    // 【P2.5】MNP_SCALE：video_size=源像素尺寸；scale_ratio=显示/源；0=bilinear
    float2 video_size; float2 scale_ratio;
    int scale_lanczos; float pad5; float pad6; float pad7;
    // 【P0-1】8-bit 输出 dither（MNP_DITHER，默认开；=0 关）
    // 【P0-3】chroma_cr：色度上采样 1=Catmull-Rom（默认）0=bilinear（复用原 pad8 槽位）
    int dither; int chroma_cr; int deband; int linear_light;
    // 【P1-1】scale_lanczos3 单独占一行（保持 cbuffer 与 PsParams 逐 16 字节对齐）
    int scale_lanczos3; float pad9; float pad10; float pad11;
    // 【P1-3】src_2020（源是 BT.2020）+ gamut_mode（0=关 1=矩阵+裁剪 2=矩阵+保亮度压缩）
    int src_2020; int gamut_mode; float pad12; float pad13;
    // 【P1-2】MNP_TONEMAP_CURVE：0=bt2390 1=reinhard 2=hable 3=mobius
    int tm_curve; float pad14; float pad15; float pad16;
    // 【P1-2b】probe=1：只输出源 PQ 信号（64x36 峰值估计用，不画屏）
    // 【软解直传】bit_scale=采样值对齐系数（YUV420P10LE 低位 10-bit → 64，P010 高位 → 1）；
    // three_plane=1 时色度从 t5/t6 两张 R 纹理各取一路（不再 CPU 交错成 RG）
    int probe; float bit_scale; int three_plane; float pad19;
    // 【P1-1】两遍 scaler：1=亮度从 hscale 中间层取（只做垂直 6 taps）
    int scale_2pass; float pad20; float pad21; float pad22;
    int hdr_passthrough; float out_lsb; float pad23; float pad24;
};
Texture2DArray<float>  ty : register(t0);
Texture2DArray<float2> tc : register(t1);
// 【软解直传】三平面 CPU 帧（YUV420P / YUV420P10LE）：U/V 各自一张 R 纹理，按 three_plane 取样。
// t5/t6 是该 pass 里空着的槽（t2=覆盖层、t3=字幕、t4=两遍 scaler 中间层）。
Texture2DArray<float>  tu : register(t5);
Texture2DArray<float>  tv : register(t6);
SamplerState smp : register(s0);
// 色度取样的唯一入口：两平面（NV12/P010）读 tc.rg，三平面读 tu/tv 的两路 R
float2 chromaFetch(float2 tuv) {
    if (three_plane != 0)
        return float2(tu.Sample(smp, float3(tuv, 0.0)).r,
                      tv.Sample(smp, float3(tuv, 0.0)).r);
    return tc.Sample(smp, float3(tuv, 0.0)).rg;
}
// 【P1-1】两遍 scaler 的水平遍中间层（单切片Texture2D SRV 绑到 t4）
Texture2D<float4> thy : register(t4);   // R10G10B10A2：r=Y g=Cb b=Cr

// ── 【P2.5】lanczos2 缩放：逐式照抄 gl_renderer.c 的 lanczos2/sampleYLuma/sampleChroma ──
// 放大 4 taps/轴、缩小按 scale_ratio 扩到最多 8 taps/轴；色度只在放大时用 lanczos
//（缩小时保持 bilinear，与 GL 相同）。纹理 UV 用 video_size 换算并按 u/v_scale 收。
float lanczos2(float x) {
    x = abs(x);
    if (x < 0.001) return 1.0;
    if (x >= 2.0) return 0.0;
    float pix = 3.14159265 * x;
    return 2.0 * sin(pix) * sin(pix / 2.0) / (pix * pix);
}
float sampleYLumaLinear(float2 vuv) {
    // 4 tap 手动 bilinear（亮度域）：每个 tap 先解到线性亮度，加权后重新编码
    float2 src = vuv * video_size - 0.5;
    float2 f = frac(src);
    float2 b = floor(src);
    float acc = 0.0;
    for (int j = 0; j < 2; j++) {
        for (int i = 0; i < 2; i++) {
            float2 tuv = (b + float2((float)i, (float)j) + 0.5) / video_size
                      * float2(u_scale, v_scale);
            float yn = ty.Sample(smp, float3(tuv, 0.0)).r * bit_scale * y_scale + y_bias;
            float lin = pow(saturate(yn), 2.2);
            float w = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);
            acc += lin * w;
        }
    }
    return pow(max(acc, 0.0), 1.0 / 2.2);
}
float lanczos3(float x) {
    x = abs(x);
    if (x < 0.0001) return 1.0;
    if (x >= 3.0) return 0.0;
    float pix = 3.14159265 * x;
    return 3.0 * sin(pix) * sin(pix / 3.0) / (pix * pix);
}
float sampleYLumaL3(float2 vuv) {
    // lanczos3（半径 3）6x6 taps，仅放大路径用
    float2 src = vuv * video_size - 0.5;
    int i0x = (int)floor(src.x) - 2;
    int i0y = (int)floor(src.y) - 2;
    float wx[6]; float wy[6];
    float sx = 0.0; float sy = 0.0;
    for (int k = 0; k < 6; k++) {
        wx[k] = lanczos3((float)(i0x + k) - src.x);
        wy[k] = lanczos3((float)(i0y + k) - src.y);
        sx += wx[k]; sy += wy[k];
    }
    float acc = 0.0;
    for (int j = 0; j < 6; j++) {
        for (int i = 0; i < 6; i++) {
            float2 tuv = (float2((float)(i0x + i), (float)(i0y + j)) + 0.5) / video_size
                      * float2(u_scale, v_scale);
            acc += ty.Sample(smp, float3(tuv, 0.0)).r * wx[i] * wy[j];
        }
    }
    return acc / max(sx * sy, 1e-6);
}
// 【P1-1/修改370】两遍可分离：水平遍已写进 thy（目标宽 × 源高），这里只做垂直 6 taps。
float sampleYLuma2P(float2 vuv) {
    float sy = vuv.y * video_size.y - 0.5;
    int i0y = (int)floor(sy) - 2;
    float wy[6]; float s = 0.0;
    for (int k = 0; k < 6; k++) {
        wy[k] = lanczos3((float)(i0y + k) - sy);
        s += wy[k];
    }
    float acc = 0.0;
    for (int j = 0; j < 6; j++) {
        float v = (float)(i0y + j + 0.5) / video_size.y;
        acc += thy.Sample(smp, float2(vuv.x, v)).r * wy[j];
    }
    return acc / max(s, 1e-6);
}
float sampleYLuma(float2 vuv) {
    if (scale_lanczos == 0)
        return ty.Sample(smp, float3(vuv * float2(u_scale, v_scale), 0.0)).r;
    float2 src = vuv * video_size - 0.5;
    float2 S = max(float2(1.0, 1.0), 1.0 / max(scale_ratio, float2(0.25, 0.25)));
    float2 taps = min(ceil(S * 4.0), float2(8.0, 8.0));
    int i0x = (int)floor(src.x) - (int)taps.x / 2 + 1;
    int i0y = (int)floor(src.y) - (int)taps.y / 2 + 1;
    float wx[8]; float wy[8];
    float sx = 0.0; float sy = 0.0;
    for (int k = 0; k < 8; k++) {
        wx[k] = ((float)k < taps.x) ? lanczos2(((float)(i0x + k) - src.x) / S.x) : 0.0;
        wy[k] = ((float)k < taps.y) ? lanczos2(((float)(i0y + k) - src.y) / S.y) : 0.0;
        sx += wx[k]; sy += wy[k];
    }
    float acc = 0.0;
    for (int j = 0; j < 8; j++) {
        if ((float)j >= taps.y) continue;
        for (int i = 0; i < 8; i++) {
            if ((float)i >= taps.x) continue;
            float2 tuv = (float2((float)(i0x + i), (float)(i0y + j)) + 0.5)
                       / video_size * float2(u_scale, v_scale);
            acc += ty.Sample(smp, float3(tuv, 0.0)).r * wx[i] * wy[j];
        }
    }
    return acc / max(sx * sy, 0.000001);
}
// 【P0-3】Catmull-Rom 核（a=-0.5）+ 色度 4x4 上采样（与 GL 逐式相同）
float catmullRom(float d) {
    d = abs(d);
    if (d < 1.0) return 0.5 * (1.5 * d * d * d - 2.5 * d * d + 1.0);
    if (d < 2.0) return 0.5 * (-0.5 * d * d * d + 2.5 * d * d - 4.0 * d + 2.0);
    return 0.0;
}
float2 sampleChromaCR(float2 vuv) {
    float2 csz = video_size * 0.5;
    float2 pos = vuv * csz - 0.5;
    float2 f = frac(pos);
    float2 b = floor(pos);
    float wx[4]; float wy[4];
    for (int i = 0; i < 4; i++) {
        wx[i] = catmullRom((float)i - 1.0 - f.x);
        wy[i] = catmullRom((float)i - 1.0 - f.y);
    }
    float2 acc = float2(0.0, 0.0);
    float ws = 0.0;
    for (int j = 0; j < 4; j++) {
        for (int i = 0; i < 4; i++) {
            // 权重 CR(i-1-f) 对应纹素 b-1..b+2，取样必须同址（旧实现从 b 起 ⇒
            // 色度整体右下偏 1 个色度纹素 = 2 个亮度像素；与 GL 同错）
            float2 tuv = (b + float2((float)i - 1.0, (float)j - 1.0) + 0.5)
                       / csz * float2(u_scale, v_scale);
            float w = wx[i] * wy[j];
            acc += chromaFetch(tuv) * w;
            ws += w;
        }
    }
    return acc / max(ws, 1e-6);
}
float2 sampleChroma(float2 vuv) {
    if (chroma_cr != 0) return sampleChromaCR(vuv);
    if (scale_lanczos == 0 || scale_ratio.x < 1.0 || scale_ratio.y < 1.0)
        return chromaFetch(vuv * float2(u_scale, v_scale));
    float2 csz = video_size * 0.5;
    float2 src = vuv * csz - 0.5;
    float2 S = max(float2(1.0, 1.0), 1.0 / max(scale_ratio, float2(0.25, 0.25)));
    float2 taps = min(ceil(S * 4.0), float2(8.0, 8.0));
    int i0x = (int)floor(src.x) - (int)taps.x / 2 + 1;
    int i0y = (int)floor(src.y) - (int)taps.y / 2 + 1;
    float wx[8]; float wy[8];
    float sx = 0.0; float sy = 0.0;
    for (int k = 0; k < 8; k++) {
        wx[k] = ((float)k < taps.x) ? lanczos2(((float)(i0x + k) - src.x) / S.x) : 0.0;
        wy[k] = ((float)k < taps.y) ? lanczos2(((float)(i0y + k) - src.y) / S.y) : 0.0;
        sx += wx[k]; sy += wy[k];
    }
    float2 acc = float2(0.0, 0.0);
    for (int j = 0; j < 8; j++) {
        if ((float)j >= taps.y) continue;
        for (int i = 0; i < 8; i++) {
            if ((float)i >= taps.x) continue;
            float2 tuv = (float2((float)(i0x + i), (float)(i0y + j)) + 0.5)
                       / csz * float2(u_scale, v_scale);
            acc += chromaFetch(tuv) * wx[i] * wy[j];
        }
    }
    return acc / max(sx * sy, 0.000001);
}

// 【P0-1】有序 dither：Bayer 4x4，±0.5 LSB。只用于 8-bit 输出。
float bayer4(float2 p) {
    int2 i = int2(p) & 3;
    int idx = i.y * 4 + i.x;
    static const float m[16] = {0.0,8.0,2.0,10.0,12.0,4.0,14.0,6.0,
                                3.0,11.0,1.0,9.0,15.0,7.0,13.0,5.0};
    return (m[idx] + 0.5) / 16.0 - 0.5;
}

// ── 【P4】HDR tone mapping：以下四个函数逐字照抄 gl_renderer.c 的 PQ/HLG/BT.2390 实现 ──
// 目的是"两后端同 pts 逐像素可比"，所以**不要顺手优化常数、不要换近似**：任何一处
// 偏离都会在 HDR 源上以整片偏色出现，而那正是这条分支存在的理由。
static const float PQ_M1 = 0.1593017578125;
static const float PQ_M2 = 78.84375;
static const float PQ_C1 = 0.8359375;
static const float PQ_C2 = 18.8515625;
static const float PQ_C3 = 18.6875;

float3 pqEotf(float3 c) {
    float3 p = pow(max(c, float3(0.0, 0.0, 0.0)), 1.0 / PQ_M2);
    float3 n = max(p - PQ_C1, float3(0.0, 0.0, 0.0));
    float3 d = PQ_C2 - PQ_C3 * p;
    return pow(n / d, 1.0 / PQ_M1);
}
float3 pqOetf(float3 c) {
    float3 p = pow(max(c, float3(0.0, 0.0, 0.0)), PQ_M1);
    float3 n = PQ_C1 + PQ_C2 * p;
    float3 d = 1.0 + PQ_C3 * p;
    return pow(n / d, PQ_M2);
}
// [P1-4/377] SDR UI (OSD/subtitle/control bar) inside an HDR10 surface: sRGB→linear
// (gamma 2.2, same as the video path), SDR white scaled to 203 nits, then PQ-encoded.
// Without this the overlay keeps its sRGB code values on a PQ surface and looks near-black.
float3 srgbToPq(float3 c) {
    float3 lin = pow(max(c, float3(0.0, 0.0, 0.0)), 2.2);
    return pqOetf(lin * (203.0 / 10000.0));
}
// HLG 逆 OETF（BT.2100）：信号 → 相对线性（满标 ≈1000nits）
float3 hlgInverseOetf(float3 c) {
    float3 lc = max(c, float3(0.0, 0.0, 0.0));
    float3 log_seg = (exp((lc - 0.55991073) / 0.17883277) + 0.28466892) / 12.0;
    float3 lin_seg = lc * lc / 3.0;
    return lerp(lin_seg, log_seg, step(0.5, lc));   // GLSL mix(x,y,a) == HLSL lerp(x,y,a)
}
// BT.2390 EETF（ITU-R BT.2390 §5.3.4）：膝下直通，膝上三次 Hermite 样条
float bt2390Eetf(float x, float srcMax, float maxLum) {
    x /= srcMax;
    float ks = 1.5 * maxLum - 0.5;
    if (ks < 1.0) {
        float tb = (x - ks) / (1.0 - ks);
        float tb2 = tb * tb;
        float tb3 = tb2 * tb;
        float pb = (2.0 * tb3 - 3.0 * tb2 + 1.0) * ks
                 + (tb3 - 2.0 * tb2 + tb) * (1.0 - ks)
                 + (-2.0 * tb3 + 3.0 * tb2) * maxLum;
        x = (x < ks) ? x : pb;
    }
    return x;
}
// 【P1-2】tone mapping 曲线（MNP_TONEMAP_CURVE），与 GL 侧逐式一致：
// 输入/输出都是归一化 PQ 信号 x∈[0,1]，三者均 f(0)=0、f(1)=1（源峰值→SDR 白）。
float hableU(float t) {
    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;
    return ((t * (A * t + C * B) + D * E) / (t * (A * t + B) + D * F)) - E / F;
}
float tonemapCurve1(float x) {
    if (tm_curve == 2) return hableU(2.0 * x) / hableU(2.0);   // Uncharted2 filmic，曝光 2
    if (tm_curve == 3) {   // Mobius：膝点 t=0.5，肩部 f(1)=0.75 ⇒ 再除 0.75
        float g = (x < 0.5) ? x : 0.5 + (x - 0.5) / (2.0 * x);
        return g / 0.75;
    }
    return 2.0 * x / (1.0 + x);   // Reinhard：f(1)=0.5 ⇒ 2x/(1+x)
}
float3 tonemapCurve(float3 x) {
    return float3(tonemapCurve1(x.r), tonemapCurve1(x.g), tonemapCurve1(x.b));
}

PSIn vs_main(uint vid : SV_VertexID) {
    PSIn o;
    // (-1,-1) (3,-1) (-1,3)：一个三角形盖住整个裁剪面，uv 同步 0..2
    float2 p = float2((vid << 1) & 2, vid & 2);
    o.pos = float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
    o.uv = p;
    return o;
}

float3 gamut2020To709(float3 c) {
    // BT.2020 -> BT.709 矩阵（与 HDR 分支同一组常数）
    float3 o = float3(dot(float3(1.6605, -0.5876, -0.0728), c),
                      dot(float3(-0.1246, 1.1329, -0.0083), c),
                      dot(float3(-0.0182, -0.1006, 1.1187), c));
    if (gamut_mode == 2) {
)HLSL"
    R"HLSL(        // 保亮度色域压缩：亮度不动，色度按需缩到不越界（不硬 clip）
        float lum = dot(o, float3(0.2126, 0.7152, 0.0722));
        float mx = max(o.r, max(o.g, o.b));
        if (mx > 1.0 && lum < 1.0) {
            float sc = (1.0 - lum) / max(mx - lum, 1e-4);
            o = float3(lum, lum, lum) + (o - float3(lum, lum, lum)) * sc;
        }
    }
    return saturate(o);
}
// 【P1-3b】保亮度色域压缩（HDR 路径）：矩阵后 <0 的通道按亮度不变拉回（与 GL 同式）
float3 compressGamutLinear(float3 c) {
    float lum = dot(c, float3(0.2126, 0.7152, 0.0722));
    float mn = min(c.r, min(c.g, c.b));
    if (mn >= 0.0 || lum <= 1e-5) return c;
    float s = min(lum / max(lum - mn, 1e-5), 1.0);
    return float3(lum, lum, lum) + (c - float3(lum, lum, lum)) * s;
}
// 【P1-1/修改373】色度两遍：水平 CR 在 H 遍（写中间层 G/B），这里只做垂直 4 taps
float2 sampleChroma2P(float2 vuv) {
    float2 csz = float2(video_size.x * 0.5, max(ceil(video_size.y * 0.5), 1.0));
    float2 pos = vuv * csz - 0.5;
    float fy = frac(pos.y);
    float by = floor(pos.y);
    float wy[4]; float ws = 0.0;
    for (int k = 0; k < 4; k++) {
        wy[k] = catmullRom(float(k) - 1.0 - fy);
        ws += wy[k];
    }
    float2 acc = float2(0.0, 0.0);
    for (int k = 0; k < 4; k++) {
        float ty = (2.0 * (by + float(k) - 1.0) + 0.5) / video_size.y;
        acc += thy.Sample(smp, float2(vuv.x, ty)).gb * wy[k];
    }
    return (acc / max(ws, 1e-6) - float2(0.25, 0.25)) * 2.0;   // 还原色度余量
}
float4 ps_main(PSIn i) : SV_TARGET {
    // u/v_scale：解码纹理是**对齐后**的尺寸（1080 的视频在 1088 行的纹理里）。
    // 不按有效高度收窄，整幅画面会被纵向压扁 0.7%（实测：与 CPU 帧路径差 3.2 万字节，
    // 全集中在边缘与棋盘格上——同 pts 比色门禁抓出来的）。
    float2 vuv = float2(uv_win.x + i.uv.x * uv_win.z,
                        uv_win.y + i.uv.y * uv_win.w);
    float2 tuv = float2(vuv.x * u_scale, vuv.y * v_scale);
    float y = sampleYLuma(vuv);
    // 【P1-1】两遍可分离（MNP_SCALER=2pass）：水平已在 hscale 遍做完
    if (scale_2pass != 0) {
        y = sampleYLuma2P(vuv);
    } else if (scale_lanczos3 != 0 && scale_ratio.x >= 1.0 && scale_ratio.y >= 1.0) {
        y = sampleYLumaL3(vuv);
    }
    // 【软解直传】低位 10-bit（YUV420P10LE）按 bit_scale=64 对齐到 P010 的归一化域；
    // 两平面 P010/8-bit 为 1。放在缩放之后：线性滤波与缩放对系数不敏感。
    y *= bit_scale;
    // 【P2.5】亮度 unsharp（与 gl_renderer.c 同一算法/同一权重）：3x3 高斯
    // 1-2-1/16 模糊只在 Y 上做，强度由 MNP_SHARP 控制。DC 增益为 0（权重和为 1）。
    y = y * y_scale + y_bias;
    // 【P0-4】线性光缩放：非 1:1 且 SDR 时，亮度域做 gamma 解码→加权→再编码。
    // 放在值域展开**之后**：sampleYLumaLinear 返回的已经是展开后的值，再展开就重了。
    if (linear_light != 0 && tonemap_mode < 0.5
        && (scale_ratio.x != 1.0 || scale_ratio.y != 1.0)) {
        y = sampleYLumaLinear(vuv);
    }
    if (sharpen > 0.0 && linear_light == 0) {
        float2 t = y_texel;
        float b = ty.Sample(smp, float3(tuv + float2(-t.x, -t.y), 0.0)).r
                + ty.Sample(smp, float3(tuv + float2( 0.0, -t.y), 0.0)).r * 2.0
                + ty.Sample(smp, float3(tuv + float2( t.x, -t.y), 0.0)).r
                + ty.Sample(smp, float3(tuv + float2(-t.x,  0.0), 0.0)).r * 2.0
                + ty.Sample(smp, float3(tuv, 0.0)).r * 4.0
                + ty.Sample(smp, float3(tuv + float2( t.x,  0.0), 0.0)).r * 2.0
                + ty.Sample(smp, float3(tuv + float2(-t.x,  t.y), 0.0)).r
                + ty.Sample(smp, float3(tuv + float2( 0.0,  t.y), 0.0)).r * 2.0
                + ty.Sample(smp, float3(tuv + float2( t.x,  t.y), 0.0)).r;
        b /= 16.0;
        float blur = b * bit_scale * y_scale + y_bias;
        y += sharpen * (y - blur);
    }
    float2 c = (scale_2pass != 0) ? sampleChroma2P(vuv) : sampleChroma(vuv);
    float u = lerp(c.r, c.g, uv_swap) * bit_scale;
    float v = lerp(c.g, c.r, uv_swap) * bit_scale;
    u = u * c_scale + c_bias;
    v = v * c_scale + c_bias;
    float3 yuv = float3(y, u, v);
    float3 rgb = float3(dot(m0, yuv), dot(m1, yuv), dot(m2, yuv));
    // 【P1-2b】峰值估计 probe：直接输出源 PQ 信号（不做 2020→709 / tone map）
    if (probe != 0) return float4(saturate(rgb), 1.0);
    // 【P1-3】SDR 的 BT.2020 源此前没有 2020->709 转换（只 HDR 路径有）
    if (src_2020 != 0 && tonemap_mode < 0.5 && gamut_mode > 0) {
        rgb = gamut2020To709(rgb);
    }
    // 【P4】HDR tone mapping（PQ/HLG → SDR；BT.2390 EETF + 2020→709 色域），逐式照抄 GL。
    // 唯一必须小心的是那次矩阵写法：GLSL 的 mat3(...) 按**列**主序填，GL 里那串
    // 1.6605,-0.1246,-0.0182, -0.5876,1.1329,-0.1006, -0.0728,-0.0083,1.1187 是三**列**；
    // HLSL 的 dot 组合要按**行**写 ⇒ 这里必须转置着写，写错的症状是"颜色有点不对"而不是崩。
    if (tonemap_mode > 0.5 && hdr_passthrough != 0) {
        // [P1-4] passthrough: source PQ signal (BT.2020) straight to the 10-bit HDR10 swapchain
        rgb = saturate(rgb);
    } else if (tonemap_mode > 0.5) {
        float3 lin;
        float peak;
        if (tonemap_mode < 1.5) {
            lin = pqEotf(saturate(rgb)) * 49.26;      // 10000nits / 203 SDR 白
            peak = 49.26;
        } else {
            lin = hlgInverseOetf(saturate(rgb)) * 4.926;   // 1000/203
            peak = 4.926;
        }
        lin = float3(dot(float3(1.6605, -0.5876, -0.0728), max(lin, float3(0.0,0,0))),
                     dot(float3(-0.1246, 1.1329, -0.0083), max(lin, float3(0.0,0,0))),
                     dot(float3(-0.0182, -0.1006, 1.1187), max(lin, float3(0.0,0,0))));
        // 【P1-3b】MNP_GAMUT=2：保亮度压缩越界色度（不把负通道硬裁成 0）
        if (gamut_mode == 2) lin = compressGamutLinear(lin);
        // 【P1-2b】守卫用 >0（<1 的合法峰值不能被当"未设置"吞掉）
        float srcPeak = (tonemap_peak > 0.0 && tonemap_peak < peak) ? tonemap_peak : peak;
        float pq203 = pqOetf(203.0 / 10000.0).r;      // PQ(SDR 白)≈0.5796
        float srcMaxPQ = pqOetf(srcPeak / 49.26).r;
        float3 xq = pqOetf(clamp(lin, float3(0.0,0,0), float3(srcPeak,srcPeak,srcPeak)) / 49.26) / srcMaxPQ;
        if (tm_curve == 0) {
            // EETF 内部再除以 srcMax，这里传未归一化信号（xq*srcMaxPQ）
            float maxLum = pq203 / srcMaxPQ;
            float3 sig = float3(bt2390Eetf(xq.r * srcMaxPQ, srcMaxPQ, maxLum),
                                bt2390Eetf(xq.g * srcMaxPQ, srcMaxPQ, maxLum),
                                bt2390Eetf(xq.b * srcMaxPQ, srcMaxPQ, maxLum)) * srcMaxPQ;
            rgb = pow(saturate(pqEotf(sig) * 49.26), 1.0 / 2.2);
        } else {
            // 【P1-2】Reinhard/Hable/Mobius：曲线作用在归一化 PQ 域，再按 pq203 缩放
            float3 sig = tonemapCurve(xq) * pq203;
            rgb = pow(saturate(pqEotf(sig) * 49.26), 1.0 / 2.2);
        }
    }
    // 【P0-1】8-bit 输出 dither（正值域，gamma 编码之后加）
    // 【P0-2】梯度门控：平坦区保抖动破条带，细节区把幅度压到 0（不额外加噪）
    float ditherAmp = 1.0;
    if (deband != 0) {
        float2 tuv0 = vuv * float2(u_scale, v_scale);
        float gx = ty.Sample(smp, float3(tuv0 + float2(y_texel.x, 0.0), 0.0)).r
               - ty.Sample(smp, float3(tuv0 - float2(y_texel.x, 0.0), 0.0)).r;
        float gy = ty.Sample(smp, float3(tuv0 + float2(0.0, y_texel.y), 0.0)).r
               - ty.Sample(smp, float3(tuv0 - float2(0.0, y_texel.y), 0.0)).r;
        ditherAmp = 1.0 - smoothstep(0.002, 0.03, sqrt(gx * gx + gy * gy));
    }
    if (dither != 0) rgb += bayer4(i.pos.xy) * out_lsb * ditherAmp;
    return float4(saturate(rgb), 1.0);
}

// 【R-P3】覆盖层：一张 RGBA8 位图按 alpha 混合叠上去。顶点着色器与视频共用
//（同一个"全屏三角形"，视口=层矩形时 uv 正好铺满 0..1），所以只需要第二个
// pixel shader + 一张 Texture2D。直出纹理颜色 + D3D11 默认混合态
//（SRC_ALPHA / INV_SRC_ALPHA）= GL 那边 osd shader 的语义。
// 寄存器用 t2（不与视频那一对 t0/t1 撞号）：层绘制时 t0/t1 根本不绑定。
Texture2D tl : register(t2);
float4 ps_layer(PSIn i) : SV_TARGET {
    float4 c = tl.Sample(smp, i.uv);
    if (hdr_passthrough != 0) c.rgb = srgbToPq(c.rgb);
    return c;
}

// 【R-P3b】ASS 字幕：libass 给的是**单通道覆盖度位图** + 一个颜色，语义必须与
// gl_renderer.c 的 subtitle_fragment_shader_src **逐式相同**（含那条 `alpha<0.01
// discard`——它影响边缘像素是否参与混合，不是可省的美化）。
// 颜色解析也在 CPU 侧照抄 GL：r=bits24..31、g=16..23、b=8..15，**alpha 字节被丢弃**
// （GL 路径一直这么做；要改就两条路一起改，别在这里"顺手修正"造成两臂色差）。
cbuffer SubCB : register(b1) {
    float4 sub_color;
};
Texture2D<float> ts : register(t3);
float4 ps_sub(PSIn i) : SV_TARGET {
    float a = ts.Sample(smp, i.uv).r;
    if (a < 0.01) discard;
    float3 c = sub_color.rgb;
    if (hdr_passthrough != 0) c = srgbToPq(c);
    return float4(c, a);
}
// 【P1-1/修改370】两遍可分离 scaler 的**水平遍**（独立入口点 + 自己的 cbuffer）：
// 6 taps lanczos3，输出 (目标宽 × 源高)，只重采样亮度（原始归一化值，不做值域展开）。
cbuffer HCB : register(b0) {
    float2 h_video_size; float2 h_uv_scale;   // xy=源宽高；zw=u_scale/v_scale（纹理对齐）
};
Texture2DArray<float> h_ty : register(t0);
float lanczos3h(float x) {
    x = abs(x);
    if (x < 0.0001) return 1.0;
    if (x >= 3.0) return 0.0;
    float pix = 3.14159265 * x;
    return 3.0 * sin(pix) * sin(pix / 3.0) / (pix * pix);
}
float catmullRomh(float d) {
    d = abs(d);
    if (d < 1.0) return 0.5 * (1.5 * d * d * d - 2.5 * d * d + 1.0);
    if (d < 2.0) return 0.5 * (-0.5 * d * d * d + 2.5 * d * d - 4.0 * d + 2.0);
    return 0.0;
}
Texture2DArray<float2> h_tc : register(t1);
float4 ps_hscale(PSIn i) : SV_TARGET {
    // 偶数行 = 源色度行 2c：同时写色度（G/B），供主 pass 做垂直 CR
    float sry = i.uv.y * h_video_size.y - 0.5;
    int yr = (int)floor(sry + 0.5);
    float2 g = float2(0.0, 0.0);
    if ((yr & 1) == 0) {
        float2 csz = float2(h_video_size.x * 0.5, max(ceil(h_video_size.y * 0.5), 1.0));
        float cpx = i.uv.x * csz.x - 0.5;
        float fx = frac(cpx);
        float bx = floor(cpx);
        float wx4[4]; float ws = 0.0;
        for (int k = 0; k < 4; k++) {
            wx4[k] = catmullRomh(float(k) - 1.0 - fx);
            ws += wx4[k];
        }
        float crow = ((float)(yr / 2) + 0.5) / csz.y;
        float2 acc2 = float2(0.0, 0.0);
        for (int k = 0; k < 4; k++) {
            float cx = (bx + float(k) - 1.0 + 0.5) / csz.x * h_uv_scale.x;
            acc2 += h_tc.Sample(smp, float3(cx, crow * h_uv_scale.y, 0.0)).rg * wx4[k];
        }
        g = acc2 / max(ws, 1e-6);
    }
    float sx = i.uv.x * h_video_size.x - 0.5;
    int i0x = (int)floor(sx) - 2;
    float wx[6]; float sum = 0.0;
    for (int k = 0; k < 6; k++) {
        wx[k] = lanczos3h(float(i0x + k) - sx);
        sum += wx[k];
    }
    float acc = 0.0;
    for (int j = 0; j < 6; j++) {
        float u = (float(i0x + j) + 0.5) / h_video_size.x * h_uv_scale.x;
        acc += h_ty.Sample(smp, float3(u, i.uv.y * h_uv_scale.y, 0.0)).r * wx[j];
    }
    // 色度压到 [0.25,0.75]：UNORM 会裁掉 CR 过冲（过冲是锐度的一部分），
    // 留 ±0.25 余量，主 pass 再还原（与 GL 同式）。
    g = g * 0.5 + float2(0.25, 0.25);
    return float4(acc / max(sum, 1e-6), g.r, g.g, 1.0);
}
)HLSL";

struct PsParams {
    float y_bias, y_scale, c_bias, c_scale;
    float m0[4], m1[4], m2[4];         // 每行补齐到 16 字节，与 HLSL 一致
    float uv_swap, u_scale, v_scale, pad0;
    float uv_win[4];                   // 【P4】xy=起点 zw=跨度（有效画面单位）
    float tonemap_mode, tonemap_peak, pad2, pad3;   // 【P4】HDR：见 HLSL 里的同名量
    float y_texel[2], sharpen, pad4;   // 【P2.5】MNP_SHARP：UV 步长与强度
    float video_size[2], scale_ratio[2];   // 【P2.5】MNP_SCALE：源尺寸/显示缩放比
    int scale_lanczos; float pad5, pad6, pad7;
    int dither; int chroma_cr; int deband; int linear_light;   // 【P0-1/2/3/4】
    int scale_lanczos3; float pad9, pad10, pad11;   // 【P1-1】lanczos3 开关
    int src_2020; int gamut_mode; float pad12, pad13;   // 【P1-3】色域
    int tm_curve; float pad14, pad15, pad16;   // 【P1-2】tone mapping 曲线
    int probe; float bit_scale; int three_plane; float pad19;   // 【P1-2b/软解直传】
    int scale_2pass; float pad20, pad21, pad22;  // 【P1-1】两遍 scaler
    int hdr_passthrough; float out_lsb; float pad23, pad24;
};
static_assert(sizeof(PsParams) == 272, "PsParams 必须与 HLSL cbuffer 逐字节对齐（16×16）");

constexpr int kMaxLayers = 3;   // 0=OSD 顶栏 1=进度条 2=频谱（ASS 字幕另有入口，P3b）

// 【#61】一次 GPU 计时 = 一对时间戳 + 包住它们的 disjoint（变频时这一对作废）。
// 放在 D3D11Backend **之外**：嵌套类型的名字在成员函数外要写 D3D11Backend::DqSlot，
// 而打点函数是命名空间作用域的 free function（与 GL 侧同形），提出来最省事。
// 环长与 GL 的 8 槽一致——两个后端报的必须是同一个统计量，否则"谁快"比的不是一件事。
constexpr int kDqSlots = 8;
struct DqSlot {
    ID3D11Query* dis = nullptr;
    ID3D11Query* t0 = nullptr;
    ID3D11Query* t1 = nullptr;
};

struct LayerSlot {
    ID3D11Texture2D* tex = nullptr;
    ID3D11ShaderResourceView* srv = nullptr;
    int w = 0, h = 0;
    int logged_w = -1, logged_h = -1;   // 每个 slot 打一行"位图→矩形"
};

struct D3D11Backend {
    MnpGlHost* host = nullptr;
    HWND hwnd = nullptr;
    int video_w = 0, video_h = 0;
    int view_mode = 0;    // 【P4】0=适应 1=填充 2=拉伸，与 GL 的 priv->view_mode 同一编号
    // 【#59 更正】这里原先另存一份 ref_w/ref_h，注释写成"字幕/覆盖层的除数是它"，
    // 但实际除数一直是 video_w/video_h（与 GL 的 priv->width/height 同源），那对字段
    // 只出现在一行日志里 ⇒ 删掉。字幕真正的坐标系参考在 SubtitleRenderer 一侧，
    // 见 setSubtitleFrameSize（libass 的 frame size 必须与这里的除数是同一个值）。

    ID3D11Device* dev = nullptr;
    // 【#95 修改214】DXBC 磁盘缓存：省掉每次启动把同一份 kHlsl 编四遍（实测 ≈53ms）
    bool dxbc_inited = false;
    bool dxbc_ok = false;
    char dxbc_dir[512] = { 0 };
    int dxbc_hit = 0, dxbc_miss = 0, dxbc_reject = 0;
    ID3D11Device3* dev3 = nullptr;  // 带 PlaneSlice 的 SRV 只有 CreateShaderResourceView1 能建（在 ID3D11Device3 上）
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain1* swap = nullptr;
    // 【#97-b】MNP_VSYNC_WAIT=1 时向 DXGI 要一个"上一帧已上屏"的事件句柄（画下一帧之前等它）。
    // 默认关：#97-a 实测 `Present(1,0)` 只花 0.4ms 就返回，"决定画"到"真上屏"那 0~16.2ms
    // 在 CPU 侧完全不可见——这个句柄是那条时间的第一手锚点，也是把节拍钉到 vblank 栅格的做法。
    void* vsync_wait = nullptr;   // HANDLE，随交换链生死；空=未启用
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* ps_layer = nullptr;   // 【R-P3a】覆盖层（RGBA 位图 + alpha 混合）
    ID3D11PixelShader* ps_sub = nullptr;     // 【R-P3b】ASS 字幕（覆盖度位图 + 单色）
    ID3D11Buffer* sub_cb = nullptr;          // 每片碎片一个颜色：16 字节常量缓冲
    ID3D11Texture2D* sub_tex = nullptr;      // 复用一张 R8（尺寸变了才重建）
    ID3D11ShaderResourceView* sub_srv = nullptr;
    int sub_w = 0, sub_h = 0;
    bool sub_logged = false;
    ID3D11SamplerState* samp = nullptr;
    ID3D11Buffer* cb = nullptr;

    // 覆盖层：每层一份纹理/SRV（尺寸不同、脏标志不同）。共用一份会每帧重建纹理
    ID3D11BlendState* blend_layer = nullptr;    // alpha 混合（层用）
    ID3D11BlendState* blend_opaque = nullptr;   // 不混合（视频 pass 用；D3D11 默认态就是不混合）
    LayerSlot lay[kMaxLayers];

    ID3D11ShaderResourceView* srv_y = nullptr;   // 亮度面（R8 / R16）
    ID3D11ShaderResourceView* srv_c = nullptr;   // 色度面（R8G8 / R16G16）

    // 【CPU 帧路径】软解、或直采不可用时，帧在系统内存里：自建**单切片** array
    // 纹理接住，走同一套平面 SRV 与同一条 shader。
    // 【软解直传】三平面 YUV420P / YUV420P10LE 各建一张 R 纹理原样上传（U/V 不再在
    // CPU 侧逐像素交错，10-bit 也不再逐像素左移 6 位 —— 对齐改由 shader 的 bit_scale 做），
    // 否则 4K 10-bit 每帧 630 万 + 313 万次标量循环就是渲染线程的主要 CPU 花销。
    // 两平面 NV12/P010 仍走 cpu_tc（解码纹理同样是交错色度，零成本）。
    // 为什么必须有这条路：后端只认解码纹理的话，`--backend d3d11` 遇到软解就是
    // 一窗黑（本项目最贵的一类缺陷），而"降级"也必须还有画面可看。
    ID3D11Texture2D* cpu_ty = nullptr;
    ID3D11Texture2D* cpu_tc = nullptr;
    ID3D11Texture2D* cpu_tu = nullptr;   // 三平面：U
    ID3D11Texture2D* cpu_tv = nullptr;   // 三平面：V
    ID3D11ShaderResourceView* cpu_srv_y = nullptr;
    ID3D11ShaderResourceView* cpu_srv_c = nullptr;
    ID3D11ShaderResourceView* cpu_srv_u = nullptr;
    ID3D11ShaderResourceView* cpu_srv_v = nullptr;
    std::vector<unsigned char> stage;   // upload_box 的补齐暂存（只有绘制线程碰）
    int cpu_w = 0, cpu_h = 0, cpu_ten = -1, cpu_three = -1;
    float bit_scale = 1.0f;   // 采样值对齐系数（YUV420P10LE=64）
    int three_plane = 0;      // 当前帧色度来源：1=tu/tv，0=tc
    bool direct_view = false;        // 当前生效的是解码 SRV（true）还是自建 SRV

    void* tex_key = nullptr;                     // 当前 SRV 对应的那一帧
    int slice_key = -1;
    int swap_w = 0, swap_h = 0;
    int csp = MNP_CSP_BT709, range = MNP_RANGE_LIMITED, trc = MNP_TRC_SDR;
    int csp_logged = -1;        // 上面那行日志的去重键
    int tonemap_enabled = 0;    // 【P4】MNP_TONEMAP（默认开）：与 GL 同一规则、同一默认值
    float tonemap_peak = 0.0f;  // MaxCLL/203（0=按 TRC 用默认峰值），来自 set_tonemap_peak
    float sharpen_amount = 0.0f; // 【P2.5】MNP_SHARP（0=关）：亮度 unsharp 强度
    int scale_lanczos_enabled = 0; // 【P2.5】MNP_SCALE（1=lanczos2 放大/缩小）
    int dither_enabled = 1;        // 【P0-1】MNP_DITHER（1=8-bit 输出 dither）
    int chroma_cr_enabled = 1;      // 【P0-3】MNP_CHROMA（1=Catmull-Rom 色度上采样）
    int chroma_max_h = 1080;         // 【P0-3】输出高度上限：超过就退回双线性（修改359）
    int deband_enabled = 0;          // 【P0-2】MNP_DEBAND（1=梯度门控抖动）
    int linear_light_enabled = 0;     // 【P0-4】MNP_LINEAR_LIGHT（1=亮度域线性缩放）
    int scale_lanczos3_enabled = 0;   // 【P1-1】MNP_SCALE=lanczos3
    int scale_max_h = 1080;            // 【P1-1】输出高度上限（超过退回 lanczos2）
    int gamut_mode_enabled = 1;        // 【P1-3】MNP_GAMUT（1=2020->709 矩阵+裁剪）
    int tm_curve = 0;                  // 【P1-2】MNP_TONEMAP_CURVE（0=bt2390）
    // 【P1-2b】峰值估计（MNP_PEAK_EST）：64x36 probe + 直方图；资源懒建
    int peak_est_enabled = 1;
    MnpPeakEstimator peak_est;
    ID3D11Texture2D* probe_tex = nullptr;
    ID3D11RenderTargetView* probe_rtv = nullptr;
    ID3D11Texture2D* probe_stage = nullptr;
    int probe_failed = 0;
    // 【P1-4】显示 HDR 能力（IDXGIOutput6::GetDesc1）：0=未知/不支持，1=HDR10 输出
    int display_hdr_capable = 0;
    int hdr_caps_logged = 0;
    int icc_logged = 0;   // 【P1-5】显示 ICC 探测只做一次
    // 【P1-4/修改374】HDR 直通：请求 / 注入 / 生效 + 交换链位深与色彩空间
    int hdr_passthrough_req = 0;     // MNP_HDR_PASSTHROUGH=1
    int hdr_force_capable = 0;       // MNP_HDR_FORCE_CAPABLE=1（门禁注入，模拟有 HDR 屏）
    int hdr_passthrough_active = 0;  // 协商成功：交换链 10-bit 且 HDR10 色彩空间被接受
    int swap_10bit = 0;
    int swap_hdr10 = 0;
    // 【P1-1/修改370】两遍可分离 scaler（MNP_SCALER=2pass，仅亮度，opt-in）
    int scale_2pass_enabled = 0;
    int h_failed = 0;
    int h_w = 0, h_h = 0;
    ID3D11Texture2D* h_tex = nullptr;
    ID3D11RenderTargetView* h_rtv = nullptr;
    ID3D11ShaderResourceView* h_srv = nullptr;
    ID3D11Buffer* h_cb = nullptr;
    ID3D11PixelShader* ps_hscale = nullptr;
    bool ten_bit = false;
    bool uv_swap = false;
    // 采样收窄：解码纹理按宏块对齐（1080→1088），CPU 帧纹理按有效尺寸建 ⇒ 恒 1
    float u_scale = 1.0f, v_scale = 1.0f;
    std::string adapter_name;   // attach 时查一次：管线两端要可比
    bool overlay_noted = false;
    // 【#61】视频 pass 的 GPU 实测耗时。字段与 GL 的 dq_* 一一对应，环也是同一个
    // 规格（8 槽 + 0.7/0.3 滑动均值）——两个后端报的必须是同一个统计量，否则
    // "谁快"比的不是同一件事。dq_state_：0=未探测 1=可用 -1=不可用。
    int  dq_state_ = 0;
    int  dq_write_ = 0, dq_read_ = 0, dq_pending_ = 0;
    double dq_freq_ = 0.0;        // 时间戳频率（每个 disjoint 数据都会带，变频时随之更新）
    double dq_smooth_ms_ = 0.0;
    int  dq_samples_ = 0;
    bool dq_stall_warned_ = false;   // 环满只说一次（计时静默停表的自证行）
    DqSlot dq_[kDqSlots];
    bool failed = false;                          // 建不起来就永久失败 ⇒ 上层降级，不每帧重试
    // 【修改410】资源是否已经**尝试构建完成**：backend 对象在窗口 attach 时就存在，
    // 而 shader/纹理要等设备到位（直采复用解码器设备，往往首帧解码后才有）才建。
    // 这段空窗里 ps_layer 必然为空，但它不是"shader 不可用" —— 老代码把它当失败报
    // 一行降级说明（实测 0.798s 报"只有视频层"，而资源 0.931s 就绪、之后一直在画
    // slot0）。判据必须区分"还没建"与"建了但没有"。
    bool resources_ready = false;
    bool bind_fail_logged = false;                // 【复审修复】帧级 bind 失败只记一次、允许恢复
    // 【F2-C】交换链重建失败可重试（模态拖拽期间窗口尺寸每帧都在变，DWM/驱动忙时
    // CreateSwapChainForHwnd 偶发失败）。旧实现一次失败就把 b->failed 钉死 ⇒ 画面与
    // 控制栏从此不刷新（用户现场"多次拖动后空格没反应、按钮不变"）。
    // 同尺寸 250ms 退避，避免每帧重建 + 刷日志；尺寸再变/时间到就再试。
    int swap_fail_w = 0, swap_fail_h = 0;
    unsigned long long swap_fail_tick_ms = 0;
    unsigned long long swap_fail_log_ms = 0;
    // 【修改269】Present 失败（设备移除/TDR/重置）：置位后停止再提交，故障原因由
    // take_fault 槽取走一次。此前 Present 的 HRESULT 被丢弃 ⇒ 画面静默冻结、音频照走。
    bool device_lost = false;
    // 【复审修复】#105 观察线程的停旗按后端持有（进程级 static 会让同进程第二次
    // start/stop 的取证永远起不来）；shared_ptr 保证线程退出前旗子仍有效。
    std::shared_ptr<std::atomic<bool>> vb_stop;
    bool vb_trace_started = false;
    char fault[256] = {0};
    // 【修改387b】MNP_FAKE_GPU_FAULT 测试钩子计数（原为函数级 static：后端重建后
    // 计数不重置、多实例共享；改后端实例成员，仅渲染线程读写）
    int fake_fault_count_ = 0;
};

// ── 小工具 ─────────────────────────────────────────────────────────
void release_views(D3D11Backend* b) {
    if (b->srv_y) { b->srv_y->Release(); b->srv_y = nullptr; }
    if (b->srv_c) { b->srv_c->Release(); b->srv_c = nullptr; }
    b->tex_key = nullptr;
    b->slice_key = -1;
}

// D3D11 的 UpdateSubresource 对**源行距**有 16 字节对齐要求（libass 的 stride、
// 奇数宽位图的 w*4 都不保证满足），所以行距不合规矩时先搬进一个补齐过的暂存行。
// 这不是"防御性编程"：不搬就是上传失败/画面错位，而 ID3D11DeviceContext::
// UpdateSubresource 返回 **void**（编译期就挡住了我第一版的"检查返回值"），
// 出错只能靠 D3D 调试层 ⇒ 唯一可靠的做法是根本不产生非法行距。
// 行距本来就对齐时零拷贝（直传），所以热路径（CPU 帧 3MB/帧）不多付一次 memcpy。
void upload_box(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, const unsigned char* src,
                size_t src_pitch, size_t row_bytes, size_t rows,
                std::vector<unsigned char>& stage) {
    if ((src_pitch % 16) == 0) {
        ctx->UpdateSubresource(tex, 0, nullptr, src, (UINT)src_pitch, 0);
        return;
    }
    const size_t pad = (row_bytes + 15) & ~(size_t)15;
    stage.resize(pad * rows);
    for (size_t y = 0; y < rows; ++y) {
        memcpy(stage.data() + y * pad, src + y * src_pitch, row_bytes);
        if (pad > row_bytes) memset(stage.data() + y * pad + row_bytes, 0, pad - row_bytes);
    }
    ctx->UpdateSubresource(tex, 0, nullptr, stage.data(), (UINT)pad, 0);
}

void log_once_no_overlay(D3D11Backend* b) {
    if (b->overlay_noted) return;
    b->overlay_noted = true;
    printf("[D3D11] 覆盖层 shader 不可用 ⇒ 本次播放只有视频层"
           "（OSD/进度条/频谱/字幕都不会出现）。这是**降级说明**，不是「画丢了」。\n");
}

// =====================================================================
// 【#95 修改214】D3D11 侧的 DXBC 磁盘缓存 —— #48-B 在 GL 那边做过同一件事，这里补上后端
//
// 为什么值得做（不是"再试一次挪位置"）：实测 `build_resources` 里
// `compile_shaders` = **52.0 / 53.1 / 56.8 ms**（三跑，散布 5ms），其余两半是 0.3ms 与 0.0ms。
// 也就是说每次启动都在把**同一份** `kHlsl` 用 D3DCompile 编四遍。
// D3DCompile 的输出是 DXBC 字节码，可以直接落盘、下次喂 CreateVertexShader/CreatePixelShader
// ⇒ 这 53ms 是**省掉的**，不是 #88 那种"挪个位置、总量不变"（那条已被 12 对配对否证）。
//
// 开关与目录沿用 GL 那一套，不新造概念：`MNP_SHADER_CACHE=0` 关、
// `MNP_SHADER_CACHE_DIR` 覆盖目录（**门禁必须指到自己的目录**，不许写用户的 %LOCALAPPDATA%）。
//
// 键里必须带 d3dcompiler 的版本：DXBC 是**编译器产物**，换 DLL 版本不保证还能吃。
// 命中但驱动拒绝这块字节码 ⇒ 删文件、退回编译再来一次——"缓存坏了"永远不许变成"没画面"。
// =====================================================================
unsigned long long dxbc_fnv(const char* s, unsigned long long h) {
    for (; *s; ++s) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

void dxbc_key(D3D11Backend* b, const char* entry, const char* profile, char* out, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    h = dxbc_fnv(kHlsl, h);                       // 源码变 ⇒ 键变（不需要手工 bump）
    h = dxbc_fnv(entry, h);
    h = dxbc_fnv(profile, h);
    // 键里**不放** d3dcompiler 版本：`D3DCompilerGetVersion` 在本工程的头/库组合里不可见
    //（试过，C3861），而版本漂移本来就有更硬的兜底——换编译器产出的 DXBC 若被驱动拒绝，
    // build_shader 会删掉这个文件重新编译一次（那条路径由门禁的"毁缓存"反证覆盖）。
    snprintf(out, n, "%s/d3d11_%s_%s_%016llx.dxbc", b->dxbc_dir, entry, profile, h);
}

// 读一个缓存文件到 buf。返回 1=成功、0=没有这个文件（首次运行，不算拒绝）、
// -1=**读到了但结构不对**（截断/不是 DXBC 容器/尾部填充）——这三种情况必须分开计数，
// 否则"第一次跑全是 miss"会被读成"缓存一直在被拒绝"。
//
// DXBC 容器头（实测本机 d3dcompiler 产物，别凭记忆改偏移）：
//   0x00 'DXBC'  magic · 0x04 16 字节校验和 · 0x14 版本(1) · **0x18 FileLength** ·
//   0x1C 元素个数 · 0x20 起是元素表
// 所以"整文件长度必须等于 0x18 处那个数"就能挡住截断与尾部填充。
int dxbc_read(const char* path, std::vector<unsigned char>& buf) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 32 || sz > (8L << 20)) { fclose(f); return -1; }
    buf.resize((size_t)sz);
    size_t got = fread(buf.data(), 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) return -1;
    if (memcmp(buf.data(), "DXBC", 4) != 0) return -1;
    unsigned int total = 0;
    memcpy(&total, buf.data() + 0x18, 4);
    if (total != (unsigned int)sz) return -1;   // 截断/尾部填充都在这一步被拒
    return 1;
}

void dxbc_write(const char* path, const void* data, size_t n) {
    // 【复审修复】先写临时文件再原子替换：多进程同时冷启动时旧实现可能让
    // 读者看到等长的半写文件（GL 侧一直是 tmp+rename）。
    char tmp[600];
    const int k = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (k < 0 || (size_t)k >= sizeof(tmp)) {
        FILE* f = fopen(path, "wb");
        if (!f) return;
        fwrite(data, 1, n, f);
        fclose(f);
        return;
    }
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    const size_t wrote = fwrite(data, 1, n, f);
    fclose(f);
    if (wrote != n) { remove(tmp); return; }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) remove(tmp);
#else
    if (rename(tmp, path) != 0) remove(tmp);
#endif
}

void dxbc_drop(const char* path) { remove(path); }

// 编译（或取缓存）一个入口点并直接建出 shader 对象。pv/pp 恰好给一个。
// 决定缓存目录与开关。目录**单独一个子目录** shaders_d3d11：GL 那边的 program binary
// 与这里的 DXBC 是两种格式，混在一个目录里迟早互相吃到对方的文件。
// 拼接缓存路径并检查截断（与 gl_renderer.c 的 progbin_join 同一纪律）：snprintf 不会越界，
// 但截断后的目录不是用户指定的那个——静默用错目录比没有缓存更难查。超长 ⇒ 关缓存并说明。
static int dxbc_join(char* dst, size_t cap, const char* a, const char* b) {
    const int n = snprintf(dst, cap, "%s%s", a, b);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

// 逐级建目录（等价 mkdir -p）：只建最后一级在父目录不存在时会静默失败。
static void dxbc_mkdirs(char* path) {
    for (char* p = path + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = '\0';
            _mkdir(path);
            *p = save;
        }
    }
    _mkdir(path);
}

void dxbc_init(D3D11Backend* b) {
    if (b->dxbc_inited) return;      // 一个进程里只说一次（attach/自建两条路都会调）
    b->dxbc_inited = true;
    b->dxbc_ok = false;
    b->dxbc_dir[0] = '\0';
    const char* off = mnp_env("MNP_SHADER_CACHE");
    if (off && off[0] == '0') {
        printf("[D3D11] 着色器 DXBC 缓存: 关闭（MNP_SHADER_CACHE=0）\n");
        return;
    }
    const char* base = mnp_env("MNP_SHADER_CACHE_DIR");
    if (base && *base) {
        // 显式指定也要**再套一层 d3d11**：`MNP_SHADER_CACHE_DIR` 是 GL 那边先用的开关，
        // 它把给定目录当最终目录用；DXBC 与 GL program binary 是两种格式，
        // 共用一个目录迟早互相吃到对方的文件。门禁删掉外层目录仍然能毁掉这一套。
        if (dxbc_join(b->dxbc_dir, sizeof(b->dxbc_dir), base, "/d3d11") < 0) {
            printf("[D3D11] 着色器 DXBC 缓存: 关闭（MNP_SHADER_CACHE_DIR 过长，目录名会被截断）\n");
            b->dxbc_dir[0] = '\0';
            return;
        }
    } else {
        const char* c = getenv("LOCALAPPDATA");
        if (!c || !*c) c = getenv("APPDATA");
        if (!c || !*c) {
            printf("[D3D11] 着色器 DXBC 缓存: 无（找不到可写的缓存根目录）\n");
            return;
        }
        char root[400];
        if (dxbc_join(root, sizeof(root), c, "/jishi_player") < 0) {
            printf("[D3D11] 着色器 DXBC 缓存: 关闭（缓存根目录过长）\n");
            return;
        }
        dxbc_mkdirs(root);
        if (dxbc_join(b->dxbc_dir, sizeof(b->dxbc_dir), root, "/shaders_d3d11") < 0) {
            printf("[D3D11] 着色器 DXBC 缓存: 关闭（缓存目录过长）\n");
            b->dxbc_dir[0] = '\0';
            return;
        }
    }
    dxbc_mkdirs(b->dxbc_dir);        // 已存在/EEXIST 都无所谓
    b->dxbc_ok = true;
    MNP_LOGD_OUT("D3D11", "着色器 DXBC 缓存: 开（目录=%s）", b->dxbc_dir);
}

bool build_shader(D3D11Backend* b, const char* entry, const char* profile,
                  ID3D11VertexShader** pv, ID3D11PixelShader** pp) {
    char path[700];
    path[0] = '\0';
    if (b->dxbc_ok) dxbc_key(b, entry, profile, path, sizeof(path));

    for (int attempt = 0; attempt < 2; attempt++) {
        // 第一次尝试走缓存（如果有）；第二次 attempt=1 强制编译
        ID3DBlob* blob = nullptr;
        bool cached = false;
        if (attempt == 0 && path[0]) {
            std::vector<unsigned char> buf;
            const int rd = dxbc_read(path, buf);
            if (rd == 1) {
                if (SUCCEEDED(D3DCreateBlob((SIZE_T)buf.size(), &blob)) && blob) {
                    memcpy(blob->GetBufferPointer(), buf.data(), buf.size());
                    cached = true;
                    b->dxbc_hit++;
                } else {
                    if (blob) { blob->Release(); blob = nullptr; }
                    b->dxbc_reject++;
                }
            } else if (rd < 0) {
                b->dxbc_reject++;      // 文件在但结构不对 ⇒ 记拒绝，然后照常编译并覆写
            }
        }
        if (!blob) {
            ID3DBlob* err = nullptr;
            const HRESULT hr = D3DCompile(kHlsl, strlen(kHlsl), "d3d11_video.hlsl",
                                          nullptr, nullptr, entry, profile, 0, 0, &blob, &err);
            if (FAILED(hr)) {
                fprintf(stderr, "[D3D11] 着色器 %s(%s) 编译失败：%s\n", entry, profile,
                        (err && err->GetBufferSize()) ? (const char*)err->GetBufferPointer() : "?");
                if (err) err->Release();
                if (blob) { blob->Release(); blob = nullptr; }
                b->dxbc_miss++;
                return false;
            }
            if (err) err->Release();
            b->dxbc_miss++;
            if (path[0] && blob) {
                dxbc_write(path, blob->GetBufferPointer(), blob->GetBufferSize());
            }
        }
        const void* code = blob->GetBufferPointer();
        const SIZE_T bytes = blob->GetBufferSize();
        HRESULT hr = pv ? b->dev->CreateVertexShader(code, bytes, nullptr, pv)
                        : b->dev->CreatePixelShader(code, bytes, nullptr, pp);
        blob->Release();
        if (SUCCEEDED(hr)) return true;
        if (cached && attempt == 0) {
            // 缓存里的 DXBC 被驱动拒绝 ⇒ 删掉它，下一轮循环重新编译并覆写
            fprintf(stderr, "[D3D11] DXBC 缓存 %s 被驱动拒绝 ⇒ 删掉重编译\n", entry);
            dxbc_drop(path);
            path[0] = '\0';
            continue;
        }
        fprintf(stderr, "[D3D11] %s(%s) 建 shader 失败 hr=0x%08lx\n", entry, profile,
                (unsigned long)hr);
        return false;
    }
    return false;
}

bool compile_shaders(D3D11Backend* b) {
    bool ok = build_shader(b, "vs_main", "vs_5_0", &b->vs, nullptr) &&
              build_shader(b, "ps_main", "ps_5_0", nullptr, &b->ps);
    if (!ok) return false;

    // 【R-P3a】覆盖层/字幕 shader 编译不过 ⇒ 视频层照画、那一层没有，但**必须说出来一次**
    //（静默缺一层与"这层不存在"是两回事；见 log_once_no_overlay 的教训）
    if (!build_shader(b, "ps_layer", "ps_5_0", nullptr, &b->ps_layer) || !b->ps_layer) {
        b->ps_layer = nullptr;
        fprintf(stderr, "[D3D11] 覆盖层 shader 不可用 ⇒ 本次播放只有视频层"
                "（OSD/进度条/频谱都不会出现）\n");
    }
    if (!build_shader(b, "ps_sub", "ps_5_0", nullptr, &b->ps_sub) || !b->ps_sub) {
        b->ps_sub = nullptr;
        fprintf(stderr, "[D3D11] 字幕 shader 不可用 ⇒ 字幕层不会出现\n");
    }
    // 【P1-1/修改370】两遍 scaler 的水平遍（独立入口点）。失败只关 2pass，不影响单遍。
    if (!build_shader(b, "ps_hscale", "ps_5_0", nullptr, &b->ps_hscale) || !b->ps_hscale) {
        b->ps_hscale = nullptr;
        fprintf(stderr, "[D3D11] 2pass hscale shader 不可用 ⇒ MNP_SCALER=2pass 回退单遍\n");
    }
    // 三个计数就是这条缓存的自证：`miss=4` = 一次都没命中（缓存没生效或被毁），
    // `hit=4` = 四个入口点全部跳过 D3DCompile，`reject>0` = 读到了不该读的东西。
    // 门禁读这一行，不读"看起来快了"。
    MNP_LOGD_OUT("D3D11", "DXBC 缓存 hit=%d miss=%d reject=%d ok=%d",
                 b->dxbc_hit, b->dxbc_miss, b->dxbc_reject, (int)b->dxbc_ok);
    return true;
}


int tonemap_mode_of(D3D11Backend* b);   // 定义在下面与 set_colorspace 相邻，两处共用一份判定

void fill_params(D3D11Backend* b, PsParams& p) {
    memset(&p, 0, sizeof(p));
    const bool limited = (b->range == MNP_RANGE_LIMITED);
    // 【修改366】值域常数按位深分开，与 GL 的 kRange8*/kRange10* 逐字同表。
    // 之前这里恒用 8-bit 常数（16/255、128/255），而 10-bit 纹理的归一化分母是 1024：
    // 中性色度 512/1024=0.5 被当成 128/255=0.50196 ⇒ Cb/Cr 恒负偏 ~0.002，
    // HDR 灰阶实测 R/B 低 2~5 LSB、G 高 0.5~2 LSB（2020 矩阵 + 陡峭的 tone 曲线放大）。
    if (b->ten_bit) {
        p.y_bias  = limited ? -(64.0f / 1023.0f) * (1023.0f / 876.0f) : 0.0f;
        p.y_scale = limited ? (1023.0f / 876.0f) : 1.0f;
        p.c_bias  = limited ? -(512.0f / 1023.0f) * (1023.0f / 896.0f) : 0.0f;
        p.c_scale = limited ? (1023.0f / 896.0f) : 1.0f;
    } else {
        p.y_bias  = limited ? -(16.0f / 255.0f) * (255.0f / 219.0f) : 0.0f;
        p.y_scale = limited ? (255.0f / 219.0f) : 1.0f;
        p.c_bias  = limited ? -(128.0f / 255.0f) * (255.0f / 224.0f) : 0.0f;
        p.c_scale = limited ? (255.0f / 224.0f) : 1.0f;
    }
    p.uv_swap = b->uv_swap ? 1.0f : 0.0f;
    p.u_scale = b->u_scale;
    p.v_scale = b->v_scale;
    // 【P4】tone mapping 模式判定与 GL 的 gl_apply_tonemap **逐式相同**：SDR 源恒 0，
    // HDR 源默认启用，MNP_TONEMAP=0 关。peak 原样传（0 让着色器按 TRC 取默认）。
    p.tonemap_mode = (float)tonemap_mode_of(b);
    p.tonemap_peak = b->tonemap_peak;
    // 【P2.5】一个**视频像素**在纹理 UV 上的步长（解码纹理按宏块对齐时 u/v_scale≠1）
    p.y_texel[0] = b->u_scale / (float)(b->video_w > 0 ? b->video_w : 1);
    p.y_texel[1] = b->v_scale / (float)(b->video_h > 0 ? b->video_h : 1);
    p.sharpen = b->sharpen_amount;
    // 【P2.5】MNP_SCALE：源尺寸 + 开关（scale_ratio 由 render 按实际几何填）
    p.video_size[0] = (float)(b->video_w > 0 ? b->video_w : 1);
    p.video_size[1] = (float)(b->video_h > 0 ? b->video_h : 1);
    p.scale_lanczos = b->scale_lanczos_enabled;
    p.dither = b->dither_enabled;   // 【P0-1】MNP_DITHER
    p.chroma_cr = b->chroma_cr_enabled;   // 【P0-3】MNP_CHROMA（输出高度门控在 draw_current 里覆盖）
    p.deband = b->deband_enabled;   // 【P0-2】MNP_DEBAND
    p.linear_light = b->linear_light_enabled;   // 【P0-4】MNP_LINEAR_LIGHT
    p.scale_lanczos3 = b->scale_lanczos3_enabled;   // 【P1-1】MNP_SCALE=lanczos3
    p.src_2020 = (b->csp == MNP_CSP_BT2020) ? 1 : 0;   // 【P1-3】
    p.gamut_mode = b->gamut_mode_enabled;   // 【P1-3】MNP_GAMUT
    p.tm_curve = b->tm_curve;               // 【P1-2】MNP_TONEMAP_CURVE
    p.probe = 0;                            // 【P1-2b】正常绘制不是 probe
    // 【软解直传】CPU 三平面帧的取样系数与取色度方式（由上传路径设置；硬件/两平面帧为 1/0）
    p.bit_scale = b->bit_scale;
    p.three_plane = b->three_plane;
    p.scale_2pass = 0;                      // 【P1-1】由 draw_current 按条件置 1
    p.hdr_passthrough = (b->hdr_passthrough_active && b->swap_hdr10) ? 1 : 0;
    p.out_lsb = b->swap_10bit ? (1.0f / 1023.0f) : (1.0f / 255.0f);
    // 【P1-2b】没有 MaxCLL 时用直方图估计的源峰值（只对 PQ 源）
    if (p.tonemap_peak <= 0.0f && b->trc == MNP_TRC_PQ && b->peak_est.peak_203 > 0.0f) {
        p.tonemap_peak = b->peak_est.peak_203;
    }

    float m[3][3];
    switch (b->csp) {
        case MNP_CSP_BT601:
            m[0][0] = 1; m[0][1] = 0;        m[0][2] = 1.402f;
            m[1][0] = 1; m[1][1] = -0.344136f; m[1][2] = -0.714136f;
            m[2][0] = 1; m[2][1] = 1.772f;   m[2][2] = 0;
            break;
        case MNP_CSP_BT2020:
            m[0][0] = 1; m[0][1] = 0;        m[0][2] = 1.4746f;
            m[1][0] = 1; m[1][1] = -0.164553f; m[1][2] = -0.571353f;
            m[2][0] = 1; m[2][1] = 1.8814f;  m[2][2] = 0;
            break;
        default:  // BT.709
            // 系数与 gl_renderer.c 的 kYuv2rgb709 **逐字相同**（两后端本来就该用同一张表）。
            // 记一句实测：把这里从 -0.1873/-0.4681 改成 GL 的 -0.187324/-0.468124 之后，
            // 同 pts 比色的残差仍是 max|Δ|=2 ⇒ 那点残差**不是矩阵**，是采样相位（P4 的活）。
            m[0][0] = 1; m[0][1] = 0;           m[0][2] = 1.5748f;
            m[1][0] = 1; m[1][1] = -0.187324f;  m[1][2] = -0.468124f;
            m[2][0] = 1; m[2][1] = 1.8556f;     m[2][2] = 0;
            break;
    }
    for (int i = 0; i < 3; ++i) {
        float* row = (i == 0) ? p.m0 : (i == 1) ? p.m1 : p.m2;
        for (int j = 0; j < 3; ++j) row[j] = m[i][j];
        row[3] = 0.0f;   // 补齐位，HLSL 侧不读
    }
}

// ── 设备/交换链/资源 ───────────────────────────────────────────────
// 设备到位（解码器的或自建的）之后共用的一次性资源。两条路共用同一条 shader，
// 差别只在"纹理是谁的"。
int build_layer_state(D3D11Backend* b);   // 定义在下面（覆盖层那一节）
void apply_opaque_blend(D3D11Backend* b); // 同上：视频 pass 显式回到"不混合"

int build_resources(D3D11Backend* b) {
    D3D11_SAMPLER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    sd.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = (UINT)(((sizeof(PsParams) + 15) / 16) * 16);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_BUFFER_DESC sbd;
    memset(&sbd, 0, sizeof(sbd));
    sbd.ByteWidth = 16;                      // 一个 float4（字幕颜色 rgb，a 不用）
    sbd.Usage = D3D11_USAGE_DEFAULT;
    sbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    const bool ok = SUCCEEDED(b->dev->CreateSamplerState(&sd, &b->samp)) &&
                    SUCCEEDED(b->dev->CreateBuffer(&cbd, nullptr, &b->cb)) &&
                    SUCCEEDED(b->dev->CreateBuffer(&sbd, nullptr, &b->sub_cb));
    dxbc_init(b);                       // 【#95】目录/开关在这里定，不进 compile_shaders 的计时
    const bool ok2 = ok && compile_shaders(b);
    const bool ok_final = ok2 && (build_layer_state(b) == 0);
    if (!ok_final) {
        fprintf(stderr, "[D3D11] 后端资源创建失败（含 D3DCompile 不可用）⇒ 回退 GL 路径\n");
        b->failed = true;
    } else {
        b->resources_ready = true;   // 【修改410】只有这条路才允许报"覆盖层不可用"
    }
    return ok_final ? 0 : -1;
}

void query_adapter(D3D11Backend* b) {
    IDXGIDevice* xd = nullptr;
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || !xd) return;
    IDXGIAdapter* ba = nullptr;
    if (SUCCEEDED(xd->GetAdapter(&ba)) && ba) {
        IDXGIAdapter1* a1 = nullptr;
        if (SUCCEEDED(ba->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&a1)) && a1) {
            DXGI_ADAPTER_DESC1 ad;
            memset(&ad, 0, sizeof(ad));
            if (SUCCEEDED(a1->GetDesc1(&ad))) {
                char nm[128] = { 0 };
                WideCharToMultiByte(CP_UTF8, 0, ad.Description, -1, nm,
                                    (int)sizeof(nm), nullptr, nullptr);
                b->adapter_name = nm;
            }
            a1->Release();
        }
        ba->Release();
    }
    xd->Release();
}

// 第一帧才拿得到 hw_frames_ctx ⇒ 设备、着色器、采样器都在这里建。
int attach_decoder_device(D3D11Backend* b, AVFrame* f) {
    if (b->failed) return -1;
    if (b->dev) return 0;
    if (!f->hw_frames_ctx) {
        fprintf(stderr, "[D3D11] 帧没有 hw_frames_ctx ⇒ 无法复用解码器设备\n");
        b->failed = true;
        return -1;
    }
    AVHWFramesContext* fw = (AVHWFramesContext*)f->hw_frames_ctx->data;
    AVHWDeviceContext* dc = fw->device_ctx;
    if (!dc || dc->type != AV_HWDEVICE_TYPE_D3D11VA || !dc->hwctx) {
        fprintf(stderr, "[D3D11] hw 设备类型不是 D3D11VA ⇒ 回退\n");
        b->failed = true;
        return -1;
    }
    const AVPixelFormat swf = fw->sw_format;
    if (swf != AV_PIX_FMT_NV12 && swf != AV_PIX_FMT_P010LE && swf != AV_PIX_FMT_P010BE) {
        fprintf(stderr, "[D3D11] sw_format=%s 不在白名单（只认 NV12/P010）⇒ 回退\n",
                av_get_pix_fmt_name(swf));
        b->failed = true;
        return -1;
    }
    AVD3D11VADeviceContext* dh = (AVD3D11VADeviceContext*)dc->hwctx;
    if (!dh->device) { b->failed = true; return -1; }

    if (dh->lock) dh->lock(dh->lock_ctx);
    b->dev = dh->device;
    b->dev->AddRef();
    // NV12/P010 的 plane 要经 **CreateShaderResourceView1**（带 PlaneSlice 的 _DESC1）
    // 才能选到；老 D3D11_TEX2D_ARRAY_SRV 根本没有这个字段。这个方法挂在
    // **ID3D11Device3**（不是 Device1 —— 编译期撞过）上。拿不到就是这条路走不通
    // ⇒ 明确失败并交回上层降级，不做"试试看不带 plane 行不行"。
    if (FAILED(b->dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&b->dev3)) || !b->dev3) {
        b->dev3 = nullptr;
        if (dh->unlock) dh->unlock(dh->lock_ctx);
        std::cout << "[D3D11] 解码设备拿不到 ID3D11Device3"
                     "（PlaneSlice SRV 无从创建）⇒ 回退 GL 路径" << "\n";
        b->failed = true;
        return -1;
    }
    b->dev->GetImmediateContext(&b->ctx);
    // 解码线程与本线程共用同一个 immediate context ⇒ 必须开保护
    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(b->ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    b->ten_bit = (swf == AV_PIX_FMT_P010LE || swf == AV_PIX_FMT_P010BE);
    b->uv_swap = (swf == AV_PIX_FMT_NV21);
    if (dh->unlock) dh->unlock(dh->lock_ctx);
    if (build_resources(b) != 0) { b->failed = true; return -1; }
    query_adapter(b);
    MNP_LOGD_OUT("D3D11", "后端就绪：复用解码器设备，sw_format=%s ten_bit=%d pool=%d",
                 av_get_pix_fmt_name(swf), (int)b->ten_bit, fw->initial_pool_size);
    return 0;
}

// 【软解 / 降级帧路径】没有解码器设备可复用时要自建一个。
// "不自建设备"那条规矩管的是**直采**（跨设备共享就是修改129 那类"解码卡即渲染卡"
// 静默画错的根因）；CPU 帧没有共享对象，不建设备就连这一帧都画不出来。
int ensure_own_device(D3D11Backend* b) {
    if (b->failed) return -1;
    if (b->dev) return 0;
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;   // 交换链是 B8G8R8A8，必须带
    ID3D11Device* dev = nullptr;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &b->ctx);
    if (FAILED(hr) || !dev) {
        fprintf(stderr, "[D3D11] 自建设备失败 hr=0x%08lx ⇒ 本后端不可用（CPU 帧也画不了）\n",
                (unsigned long)hr);
        b->failed = true;
        return -1;
    }
    b->dev = dev;
    if (FAILED(b->dev->QueryInterface(__uuidof(ID3D11Device3), (void**)&b->dev3)) || !b->dev3) {
        b->dev3 = nullptr;   // 自建纹理非平面，PlaneSlice 用不上；直采另有报错
    }
    ID3D11Multithread* mt = nullptr;
    if (SUCCEEDED(b->ctx->QueryInterface(__uuidof(ID3D11Multithread), (void**)&mt)) && mt) {
        mt->SetMultithreadProtected(TRUE);
        mt->Release();
    }
    if (build_resources(b) != 0) return -1;
    query_adapter(b);
    printf("[D3D11] 自建设备就绪（CPU 帧路径，无跨设备共享）适配器=%s\n",
           b->adapter_name.empty() ? "(未知)" : b->adapter_name.c_str());
    return 0;
}

// 【#104】合成栅格周期（纳秒），拿不到返回 0。
// 为什么非得问 DWM：#103 之后想把"每帧停 2 还是 3 个 vsync"变成确定排布，第一件事
// 是要有一个**权威**的栅格周期。三条不行的路：
//   · EnumDisplaySettings 的 dmDisplayFrequency 是**整数**（59/60），差 0.003Hz 就是
//     每 40s 差 0.12 帧——比我们要测的不规则性还大；
//   · 从观测到的帧间隔里"拟合"栅格：本轮实测拟合出 16.075ms（62.2Hz），一个不存在的
//     刷新率——两簇数据任何周期都能拟合上，这是假栅格，据此算出的"错位 48%"不可用；
//   · 标称值写死：换屏幕/换刷新率就错。
// DWM 的 rateRefresh 是有理数（UNSIGNED_RATIO{uiNumerator,uiDenominator}，
// 值就是 Hz），正是合成节拍本身。
long long d3d_vsync_ns(void* /*vctx*/) {
    // 实现搬到 win_vsync_trace.cpp：GL/Vulkan 也用同一个 DWM 合成周期（B-4），
    // 两后端问到的必须是同一个数，否则"换后端节拍就变"会变成新的测量陷阱。
    return mnp_win_vsync_ns(nullptr);
}

// 【P1-4】显示 HDR 能力探测：HDR 直通的前提是**显示器输出**支持 HDR10
// （DXGI ColorSpace = RGB_FULL/STUDIO_G2084_NONE_P2020）。探测本身是只读的，
// 结果必须说出来——"HDR 没生效"与"显示器不支持"在日志里不能长得一样。
void log_display_hdr_caps(D3D11Backend* b, IDXGIAdapter* ad) {
    if (!b || !ad || b->hdr_caps_logged) return;
    b->hdr_caps_logged = 1;
    // 选包含窗口中心的输出（多显示器时输出 0 未必是当前这块屏）；找不到才退回 0
    IDXGIOutput* out = nullptr;
    {
        POINT pt = {0, 0};
        RECT wr;
        if (b->hwnd && GetClientRect(b->hwnd, &wr)) {
            pt.x = (wr.left + wr.right) / 2;
            pt.y = (wr.top + wr.bottom) / 2;
            ClientToScreen(b->hwnd, &pt);
        }
        for (UINT oi = 0;; ++oi) {
            IDXGIOutput* o = nullptr;
            if (ad->EnumOutputs(oi, &o) != S_OK || !o) break;
            DXGI_OUTPUT_DESC d;
            memset(&d, 0, sizeof(d));
            if (SUCCEEDED(o->GetDesc(&d)) && PtInRect(&d.DesktopCoordinates, pt)) {
                out = o;
                break;
            }
            o->Release();
        }
        if (!out && FAILED(ad->EnumOutputs(0, &out))) out = nullptr;
    }
    if (!out) {
        printf("[D3D11] 显示 HDR 能力：找不到窗口所在输出 ⇒ 按 SDR 输出\n");
        return;
    }
    DXGI_OUTPUT_DESC od;
    memset(&od, 0, sizeof(od));
    char name[64] = {0};
    if (SUCCEEDED(out->GetDesc(&od))) {
        WideCharToMultiByte(CP_UTF8, 0, od.DeviceName, -1, name, sizeof(name) - 1, nullptr, nullptr);
    }
    int cs = -1, hdr = 0;
    float maxL = 0.0f, minL = 0.0f;
    UINT bpc = 0;
    IDXGIOutput6* o6 = nullptr;
    if (SUCCEEDED(out->QueryInterface(__uuidof(IDXGIOutput6), (void**)&o6)) && o6) {
        DXGI_OUTPUT_DESC1 d;
        memset(&d, 0, sizeof(d));
        if (SUCCEEDED(o6->GetDesc1(&d))) {
            cs = (int)d.ColorSpace;
            maxL = d.MaxLuminance;
            minL = d.MinLuminance;
            bpc = d.BitsPerColor;
            hdr = (d.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 ||
                   d.ColorSpace == DXGI_COLOR_SPACE_RGB_STUDIO_G2084_NONE_P2020) ? 1 : 0;
        }
        o6->Release();
    }
    b->display_hdr_capable = hdr;
    printf("[D3D11] display \"%s\" ColorSpace=%d MaxLum=%.0f MinLum=%.4f BitsPerColor=%u "
           "HDR10=%s => %s\n",
           name[0] ? name : "?", cs, maxL, minL, (unsigned)bpc,
           hdr ? "yes" : "no", hdr ? "直通可用（本版仍按 tone map→SDR 输出）" : "tone map→SDR");
    out->Release();
}

// 【P1-5/修改371】显示 ICC 探测（只读）：Windows 的 SDR 桌面默认按 sRGB 假设合成，
// 窗口应用不做色彩管理。这里只回答两件事：有没有绑定 ICC、它是不是非 sRGB 的矩阵/TRC 档
// （后者才值得做"ICC → 目标色域"一步；没有 profile 或就是 sRGB 时任何变换都是空转）。
void log_display_icc(D3D11Backend* b) {
    if (!b || !b->hwnd || b->icc_logged) return;
    b->icc_logged = 1;
    HDC dc = GetDC(b->hwnd);
    if (!dc) {
        printf("[D3D11] ICC: GetDC 失败 ⇒ 不做 ICC 变换\n");
        return;
    }
    char path[MAX_PATH] = {0};
    DWORD n = (DWORD)sizeof(path);
    int have = 0;
    if (GetICMProfileA(dc, &n, path)) {
        char desc[128] = {0};
        FILE* f = fopen(path, "rb");
        int mntr = 0, xyz = 0, trc = 0;
        if (f) {
            unsigned char hdr[128];
            if (fread(hdr, 1, sizeof(hdr), f) == sizeof(hdr) && hdr[36] == 'a' && hdr[37] == 'c') {
                // 只做**类型判定**：矩阵/TRC 档才有一致的 rXYZ/gXYZ/bXYZ + rTRC/gTRC/bTRC。
                // 偏移纪律：128 字节头之后是 4 字节 tag 数，条目从 132 开始（不是 128）。
                unsigned char cnt[4];
                unsigned long ntags = 0;
                if (fread(cnt, 1, 4, f) == 4) {
                    ntags = (unsigned long)cnt[0]<<24 | cnt[1]<<16 | cnt[2]<<8 | cnt[3];
                }
                if (ntags > 200) ntags = 200;
                unsigned char tag[12];
                for (unsigned long ti = 0; ti < ntags && fread(tag, 1, sizeof(tag), f) == sizeof(tag); ++ti) {
                    if (tag[0]=='r'&&tag[1]=='X'&&tag[2]=='Y'&&tag[3]=='Z') xyz++;
                    else if (tag[0]=='r'&&tag[1]=='T'&&tag[2]=='R'&&tag[3]=='C') trc++;
                    else if (tag[0]=='m'&&tag[1]=='n'&&tag[2]=='t'&&tag[3]=='r') mntr++;
                    else if (tag[0]=='d'&&tag[1]=='e'&&tag[2]=='s'&&tag[3]=='c') {
                        unsigned long off = (unsigned long)tag[4]<<24 | tag[5]<<16 | tag[6]<<8 | tag[7];
                        unsigned long sz  = (unsigned long)tag[8]<<24 | tag[9]<<16 | tag[10]<<8 | tag[11];
                        long back = ftell(f);
                        if (sz > 12 && sz < 200) {
                            unsigned char d[200];
                            fseek(f, (long)off, SEEK_SET);
                            if (fread(d, 1, sz, f) == sz) {
                                if (d[8]=='d' && d[9]=='e' && d[10]=='s' && d[11]=='c') {
                                    unsigned long alen = (unsigned long)d[12]<<24 | d[13]<<16 | d[14]<<8 | d[15];
                                    if (alen > 0 && alen < 120) {
                                        memcpy(desc, d + 16, alen);
                                        desc[alen] = 0;
                                    }
                                } else if (sz > 16) {
                                    unsigned long alen = (unsigned long)d[8]<<24 | d[9]<<16 | d[10]<<8 | d[11];
                                    if (alen > 0 && alen < 120) {
                                        memcpy(desc, d + 12, alen);
                                        desc[alen] = 0;
                                    }
                                }
                            }
                        }
                        fseek(f, back, SEEK_SET);
                    }
                }
            }
            fclose(f);
            have = 1;
        }
        printf("[D3D11] ICC: %s desc=\"%s\" matrix/TRC=%s (mntr=%d xyz=%d trc=%d) => %s\n",
               path, desc[0] ? desc : "?",
               (xyz >= 3 && trc >= 3) ? "yes" : "no",
               mntr, xyz, trc,
               (xyz >= 3 && trc >= 3) ? "可做 ICC 一步（本版未启用）" : "非矩阵档/缺失 ⇒ 不做 ICC 变换");
    } else {
        printf("[D3D11] ICC: GetICMProfile 失败（无边绑定 profile）⇒ 按 sRGB 处理\n");
    }
    if (!have && path[0]) printf("[D3D11] ICC: 文件读不出 ⇒ 不做 ICC 变换\n");
    ReleaseDC(b->hwnd, dc);
}

int ensure_swapchain(D3D11Backend* b, int w, int h) {
    if (b->swap && b->swap_w == w && b->swap_h == h) return 0;
    // 【F2-C】同尺寸刚失败过 ⇒ 退避 250ms 再试（拖拽中尺寸每帧变化时，
    // 这里只会拦"同一个尺寸反复失败"的情况）。失败不再永久禁用后端。
    {
        const unsigned long long now = GetTickCount64();
        if (b->swap_fail_w == w && b->swap_fail_h == h &&
            now - b->swap_fail_tick_ms < 250) {
            return -1;
        }
        b->swap_fail_w = w;
        b->swap_fail_h = h;
        b->swap_fail_tick_ms = now;
    }
    if (b->rtv) { b->rtv->Release(); b->rtv = nullptr; }
    if (b->swap) { b->swap->Release(); b->swap = nullptr; }

    IDXGIDevice* dxgi_dev = nullptr;
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev))) return -1;
    IDXGIAdapter* ad = nullptr;
    HRESULT hr = dxgi_dev->GetAdapter(&ad);
    dxgi_dev->Release();
    if (FAILED(hr) || !ad) return -1;
    // 【P1-4】先探显示能力（只读），再建交换链：直通/降级的分支必须有依据
    log_display_hdr_caps(b, ad);
    IDXGIFactory2* f2 = nullptr;
    hr = ad->GetParent(__uuidof(IDXGIFactory2), (void**)&f2);
    ad->Release();
    if (FAILED(hr) || !f2) return -1;

    DXGI_SWAP_CHAIN_DESC1 sc;
    memset(&sc, 0, sizeof(sc));
    sc.Width = (UINT)w;
    sc.Height = (UINT)h;
    const bool want10 = b->hdr_passthrough_req &&
                        (b->display_hdr_capable || b->hdr_force_capable);
    if (b->hdr_passthrough_req && !b->display_hdr_capable && !b->hdr_force_capable) {
        printf("[D3D11] HDR 直通被拒：显示不支持 HDR10（探测 HDR10=no）⇒ 保持 tone map→SDR\n");
    }
    sc.Format = want10 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_B8G8R8A8_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 2;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    // 【#97-b】可选：向 DXGI 要一个"上一帧已经上屏"的事件句柄。默认关（现状是
    // `Present(1,0)` 实测 0.4ms 就返回，上屏那 0~16.2ms 在 CPU 侧不可见，见 #97-a）。
    // **带该标志建不起来必须退回不带的那条路**：实验开关不许把播放弄没（黑屏比少一个
    // 锚点严重得多），而且退回要说出来——静默退回会让人以为量的是开启态。
    // 等到的那一刻＝"上一帧已送到显示"，是 #97-a 缺的那个锚点；同时把队列深度限成 1 帧，
    // 让 Present(1,0) 真的等到 vblank（不限的话 DXGI 可以在队列里提前收下，Present 立刻返回）。
    // 【#104 第二步：默认开，`MNP_VSYNC_WAIT=0` 关】#97-b 当时判它"对 A-V 残差无收益"
    // 是对的，但那场测量里没有确定性节拍。有了节拍之后它的角色变了：节拍器只能保证
    // **相邻两帧之间隔整数格**，保证不了"格子的第几相位"（锚点取自任意一个 now）。
    // 相位不对齐时 present 恰好贴着边界 ⇒ 醒来抖动 ±1.5ms 就翻面。实测同一个二进制、
    // 同一配置跑 8 场：节拍器+1ms 定时器 = 6 场 0~3.4%、**2 场 23.9%/39.7%**（双峰＝
    // 相位抽签）；加上本开关 = 8 场最差 5.97%、没有崩塌。所以它不是"另一种等待"，
    // 是把栅格相位钉住的那一颗螺丝。
    // 代价与退路：驱动若不再翻帧（最小化/睡眠），每次等待会走满 200ms 超时 ⇒ 画面变慢
    // 但不停；首帧看门狗与 `MNP_VSYNC_WAIT=0` 是两条出口。
    static const bool vsync_wait_req = [] {
        const char* s = mnp_env("MNP_VSYNC_WAIT");
        return !(s && s[0] == '0');
    }();
    sc.Flags = vsync_wait_req ? DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT : 0;
    // [P1-4/374] two attempts: build the requested format (10-bit HDR10) first; if the
    // color space is not accepted, destroy it and rebuild BGRA8 (never keep 10-bit while
    // pretending SDR: SDR content would look dark on an HDR desktop).
    b->swap_10bit = 0;
    b->swap_hdr10 = 0;
    b->hdr_passthrough_active = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        sc.Format = (attempt == 0) ? (want10 ? DXGI_FORMAT_R10G10B10A2_UNORM
                                             : DXGI_FORMAT_B8G8R8A8_UNORM)
                                   : DXGI_FORMAT_B8G8R8A8_UNORM;
        hr = f2->CreateSwapChainForHwnd(b->dev, b->hwnd, &sc, nullptr, nullptr, &b->swap);
        if (FAILED(hr) && sc.Flags) {
            fprintf(stderr, "[D3D11] waitable swapchain failed hr=0x%08lx -> retry without waitable\n",
                    (unsigned long)hr);
            sc.Flags = 0;
            hr = f2->CreateSwapChainForHwnd(b->dev, b->hwnd, &sc, nullptr, nullptr, &b->swap);
        }
        if (FAILED(hr) || !b->swap) {
            if (b->swap) { b->swap->Release(); b->swap = nullptr; }
            if (attempt == 0 && want10) {
                fprintf(stderr, "[D3D11] 10-bit swapchain create failed -> fallback BGRA8\n");
                continue;
            }
            break;
        }
        if (sc.Format != DXGI_FORMAT_R10G10B10A2_UNORM) break;
        IDXGISwapChain3* sc3 = nullptr;
        bool ok = false;
        UINT support = 0;
        if (SUCCEEDED(b->swap->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
            sc3->CheckColorSpaceSupport(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020, &support);
            const bool can = (support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT) != 0;
            HRESULT cs_hr = can ? sc3->SetColorSpace1(DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020)
                                : E_FAIL;
            if (SUCCEEDED(cs_hr)) {
                ok = true;
                b->swap_10bit = 1;
                b->swap_hdr10 = 1;
                b->hdr_passthrough_active = 1;
                printf("[D3D11] HDR passthrough ACTIVE: R10G10B10A2 + HDR10 color space"
                       " (display_capable=%d forced=%d)\n",
                       b->display_hdr_capable, b->hdr_force_capable);
            } else {
                fprintf(stderr, "[D3D11] HDR10 color space rejected (support=0x%x) -> fallback SDR\n",
                        support);
            }
            sc3->Release();
        } else {
            fprintf(stderr, "[D3D11] IDXGISwapChain3 unavailable -> fallback SDR\n");
        }
        if (ok) break;
        b->swap->Release();
        b->swap = nullptr;
    }
    f2->Release();
    if (FAILED(hr) || !b->swap) {
        // 【F2-C】可重试失败：只丢这一帧。日志 1s 节流，避免拖拽期间刷屏。
        const unsigned long long now = GetTickCount64();
        if (now - b->swap_fail_log_ms >= 1000) {
            b->swap_fail_log_ms = now;
            fprintf(stderr, "[D3D11] CreateSwapChainForHwnd 失败 hr=0x%08lx（%dx%d）"
                            " ⇒ 丢弃本帧、稍后重试（不再永久冻结画面）\n",
                    (unsigned long)hr, w, h);
        }
        return -1;
    }
    ID3D11Texture2D* back = nullptr;
    if (FAILED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back)
        return -1;
    hr = b->dev->CreateRenderTargetView(back, nullptr, &b->rtv);
    back->Release();
    if (FAILED(hr)) return -1;
    b->swap_w = w;
    b->swap_h = h;
    b->swap_fail_w = 0;   // 重建成功：清掉退避记录
    b->swap_fail_h = 0;
    // 等到的那一刻＝"上一帧已送到显示"，是 #97-a 缺的那个锚点；同时把队列深度限成 1 帧，
    // 让 Present(1,0) 真的等到 vblank（不限的话 DXGI 可以在队列里提前收下，Present 立刻返回）。
    b->vsync_wait = nullptr;
    if (sc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) {
        IDXGISwapChain2* sc2 = nullptr;
        if (SUCCEEDED(b->swap->QueryInterface(__uuidof(IDXGISwapChain2), (void**)&sc2)) && sc2) {
            sc2->SetMaximumFrameLatency(1);
            b->vsync_wait = sc2->GetFrameLatencyWaitableObject();
            sc2->Release();
        }
    }
    const long long gns = d3d_vsync_ns(nullptr);
    MNP_LOGD_OUT("D3D11", "交换链就绪 %dx%d FLIP_DISCARD vsync等待=%s 栅格=%.4fms%s", w, h,
                 b->vsync_wait ? "开(waitable,maxlatency=1)"
                               : "关(MNP_VSYNC_WAIT=0，或建链失败已退回)",
                 gns / 1e6, gns ? "" : "(DWM 拿不到，未知)");
    return 0;
}

// 平面/切片索引（候选与实测结论见文件头 ②）
HRESULT make_plane_srv(D3D11Backend* b, ID3D11Texture2D* tex, int slice, int plane,
                       DXGI_FORMAT fmt, ID3D11ShaderResourceView** out) {
    if (!b->dev3) return E_NOINTERFACE;
    D3D11_SHADER_RESOURCE_VIEW_DESC1 d;
    memset(&d, 0, sizeof(d));
    d.Format = fmt;
    d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    d.Texture2DArray.MostDetailedMip = 0;
    d.Texture2DArray.MipLevels = 1;
    d.Texture2DArray.ArraySize = 1;
    // 一个 surface = 一个 array slice；NV12/P010 的两个平面走 PlaneSlice 选。
    // 这是实测定的（文件头 ②），不是猜的——另一种编法连 SRV 都建不出来。
    d.Texture2DArray.FirstArraySlice = (UINT)slice;
    d.Texture2DArray.PlaneSlice = (UINT)plane;
    // 输出接口只要 base（ID3D11ShaderResourceView）：管线绑定用的就是它，
    // 而 *View1 是它的派生 ⇒ 这里就地降一层，不留第二个句柄。
    ID3D11ShaderResourceView1* v1 = nullptr;
    HRESULT hr = b->dev3->CreateShaderResourceView1(tex, &d, &v1);
    if (SUCCEEDED(hr) && v1) {
        *out = static_cast<ID3D11ShaderResourceView*>(v1);
        return S_OK;
    }
    if (v1) v1->Release();
    *out = nullptr;
    return FAILED(hr) ? hr : E_FAIL;
}

// ── CPU 帧路径：自建纹理 ──────────────────────────────────────────
void release_cpu_textures(D3D11Backend* b) {
    if (b->cpu_srv_y) { b->cpu_srv_y->Release(); b->cpu_srv_y = nullptr; }
    if (b->cpu_srv_c) { b->cpu_srv_c->Release(); b->cpu_srv_c = nullptr; }
    if (b->cpu_srv_u) { b->cpu_srv_u->Release(); b->cpu_srv_u = nullptr; }
    if (b->cpu_srv_v) { b->cpu_srv_v->Release(); b->cpu_srv_v = nullptr; }
    if (b->cpu_ty) { b->cpu_ty->Release(); b->cpu_ty = nullptr; }
    if (b->cpu_tc) { b->cpu_tc->Release(); b->cpu_tc = nullptr; }
    if (b->cpu_tu) { b->cpu_tu->Release(); b->cpu_tu = nullptr; }
    if (b->cpu_tv) { b->cpu_tv->Release(); b->cpu_tv = nullptr; }
    b->cpu_w = 0; b->cpu_h = 0; b->cpu_ten = -1; b->cpu_three = -1;
}

// 单切片 array 纹理：与解码纹理同维（Texture2DArray + ArraySize=1），
// 这样 shader 只用一条，平面 SRV 的建法也共用（PlaneSlice 恒 0）。
// three_plane=1：Y/U/V 各一张 R 纹理；=0：Y 一张 R + 交错色度一张 RG（NV12/P010）。
int ensure_cpu_textures(D3D11Backend* b, int w, int h, int ten_bit, int three_plane) {
    if (b->cpu_ty && b->cpu_w == w && b->cpu_h == h &&
        b->cpu_ten == ten_bit && b->cpu_three == three_plane &&
        (three_plane ? (b->cpu_tu && b->cpu_tv) : b->cpu_tc)) {
        return 0;
    }
    release_cpu_textures(b);
    const DXGI_FORMAT fy = ten_bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT fc = ten_bit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    const int cw = (w + 1) / 2, ch = (h + 1) / 2;
    struct { DXGI_FORMAT fmt; int w, h; ID3D11Texture2D** out; const char* name; } want[3] = {
        { fy, w, h, &b->cpu_ty, "亮度" },
        { three_plane ? fy : fc, cw, ch, three_plane ? &b->cpu_tu : &b->cpu_tc,
          three_plane ? "色度U" : "色度" },
        { fy, cw, ch, &b->cpu_tv, "色度V" },
    };
    const int n = three_plane ? 3 : 2;
    for (int i = 0; i < n; ++i) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width = (UINT)want[i].w;
        td.Height = (UINT)want[i].h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = want[i].fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(b->dev->CreateTexture2D(&td, nullptr, want[i].out)) || !*want[i].out) {
            release_cpu_textures(b);
            fprintf(stderr, "[D3D11] 自建 CPU 帧纹理失败（%s %dx%d）⇒ 这一帧没有画面\n",
                    want[i].name, want[i].w, want[i].h);
            return -1;
        }
    }
    // 三平面模式：tc 槽仍需一张有效 SRV（shader 静态引用 tc，空 SRV 取样在 NVIDIA
    // 驱动上会 TDR；见 draw_current 的绑定点），用 1x1 占位即可。
    if (three_plane && !b->cpu_tc) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width = 1; td.Height = 1; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = fc; td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(b->dev->CreateTexture2D(&td, nullptr, &b->cpu_tc))) {
            release_cpu_textures(b);
            return -1;
        }
        if (FAILED(make_plane_srv(b, b->cpu_tc, 0, 0, fc, &b->cpu_srv_c))) {
            release_cpu_textures(b);
            return -1;
        }
    }
    int srv_ok = FAILED(make_plane_srv(b, b->cpu_ty, 0, 0, fy, &b->cpu_srv_y));
    if (!srv_ok) {
        srv_ok = FAILED(make_plane_srv(b, three_plane ? b->cpu_tu : b->cpu_tc, 0, 0,
                                       three_plane ? fy : fc,
                                       three_plane ? &b->cpu_srv_u : &b->cpu_srv_c));
    }
    if (!srv_ok && three_plane) {
        srv_ok = FAILED(make_plane_srv(b, b->cpu_tv, 0, 0, fy, &b->cpu_srv_v));
    }
    if (srv_ok) {
        release_cpu_textures(b);
        fprintf(stderr, "[D3D11] 自建纹理的 SRV 失败 ⇒ 这一帧没有画面\n");
        return -1;
    }
    b->cpu_w = w;
    b->cpu_h = h;
    b->cpu_ten = ten_bit;
    b->cpu_three = three_plane;
    printf("[D3D11] CPU 帧纹理就绪 %dx%d ten_bit=%d three_plane=%d\n",
           w, h, ten_bit, three_plane);
    return 0;
}

int bind_frame(D3D11Backend* b, AVFrame* f) {
    ID3D11Texture2D* tex = (ID3D11Texture2D*)f->data[0];
    const int slice = (int)(intptr_t)f->data[1];
    if (!tex) return -1;
    // 【修改343】同管线换台：帧必须来自渲染端绑定的那个设备。换源时设备复用
    // 失败（或日后有人改了设备生命周期）时，这里明确失败交回上层降级，
    // 而不是拿旧 device 去采样别的 device 的纹理——那会以 DEVICE_REMOVED 收场。
    if (f->hw_frames_ctx) {
        AVHWDeviceContext* dc = ((AVHWFramesContext*)f->hw_frames_ctx->data)->device_ctx;
        if (dc && dc->type == AV_HWDEVICE_TYPE_D3D11VA && dc->hwctx) {
            ID3D11Device* fdev = ((AVD3D11VADeviceContext*)dc->hwctx)->device;
            if (fdev && fdev != b->dev) {
                // 【复审修复】帧级问题不永久判死后端：换台/重开后可自行恢复
                if (!b->bind_fail_logged) {
                    b->bind_fail_logged = true;
                    fprintf(stderr, "[D3D11] 帧来自另一个 D3D11 设备（渲染端已绑定不同设备）"
                                    "⇒ 跳过本帧（后端保留，下一帧重试）\n");
                }
                return -1;
            }
        }
        // 换台可能换像素格式（NV12 ↔ P010）：首帧记下的 ten_bit/uv_swap 不能一直沿用
        AVHWFramesContext* fw = (AVHWFramesContext*)f->hw_frames_ctx->data;
        const bool ten = (fw->sw_format == AV_PIX_FMT_P010LE ||
                          fw->sw_format == AV_PIX_FMT_P010BE);
        const bool swap = (fw->sw_format == AV_PIX_FMT_NV21);
        if (ten != b->ten_bit || swap != b->uv_swap) {
            b->ten_bit = ten;
            b->uv_swap = swap;
            b->tex_key = nullptr;   // 格式变了 ⇒ 强制重建 SRV
        }
    }
    // 视口按**帧**的宽高算（init 时给的是容器/首帧尺寸；流中途换分辨率很常见，
    // GL 侧对应 ensure_config 的重建）
    // 【软解直传】解码纹理是两平面（P010/NV12）：色度回 tc、采样值已是高位对齐。
    b->three_plane = 0;
    b->bit_scale = 1.0f;
    if ((int)f->width != b->video_w || (int)f->height != b->video_h) {
        b->video_w = f->width;
        b->video_h = f->height;
    }
    if ((void*)tex == b->tex_key && slice == b->slice_key && b->srv_y && b->srv_c) return 0;

    release_views(b);
    const DXGI_FORMAT fy = b->ten_bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT fc = b->ten_bit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    // 解码纹理的绑定标志决定能不能直接建 SRV；不能就得退回 interop/CPU
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (!b->bind_fail_logged) {
            b->bind_fail_logged = true;
            fprintf(stderr, "[D3D11] 解码纹理 BindFlags=0x%x 不含 SHADER_RESOURCE ⇒ 不能直采"
                    "（要解码侧给设备设 BindFlags，见 Decoder::setHwTexSrvBind）⇒ 跳过本帧\n",
                    td.BindFlags);
        }
        return -1;
    }
    if ((int)td.ArraySize < slice + 1) {
        if (!b->bind_fail_logged) {
            b->bind_fail_logged = true;
            fprintf(stderr, "[D3D11] 帧切片号 %d 越出纹理数组 %u ⇒ 跳过本帧\n",
                    slice, td.ArraySize);
        }
        return -1;
    }
    // 采样收窄到**有效**画面：解码纹理按宏块对齐（1080 的行数存进 1088 的纹理），
    // 纹理坐标 0..1 会把 padding 行也算进去 ⇒ 整幅纵向压扁 0.7%。色度面同比
    //（544 行里 540 行有效），所以一个系数两面通用。CPU 帧路径恒 1（按有效尺寸建）。
    b->u_scale = td.Width > (UINT)b->video_w ? (float)b->video_w / (float)td.Width : 1.0f;
    b->v_scale = td.Height > (UINT)b->video_h ? (float)b->video_h / (float)td.Height : 1.0f;
    if (FAILED(make_plane_srv(b, tex, slice, 0, fy, &b->srv_y)) ||
        FAILED(make_plane_srv(b, tex, slice, 1, fc, &b->srv_c))) {
        fprintf(stderr, "[D3D11] 平面 SRV 创建失败（tex %ux%u array=%u fmt=%u slice=%d "
                "bind=0x%x）⇒ 这一帧跳过\n",
                td.Width, td.Height, td.ArraySize, td.Format, slice, td.BindFlags);
        release_views(b);
        return -1;
    }
    b->tex_key = (void*)tex;
    b->slice_key = slice;
    b->direct_view = true;
    return 0;
}

// 三档画面模式的取景几何 —— **与 GL 的 view_mode 0/1/2 逐式同口径**（gl_renderer.c
// 用 clip-space 连续坐标，不做整数取整；等价到这里就是浮点视口）。
// 为什么不能取整：整数化会把整幅画面平移最多半个像素，实测同 pts 两臂在细密棋盘格上
// 整片错采样（3.5 万字节差异的大头）。
//
// mode 0 适应(letterbox)：视口=保持宽高比的矩形，uv 取满 0..1。
// mode 2 拉伸：视口=整个目标，uv 取满 ⇒ 忽略宽高比。
// mode 1 填充：GL 是"把四边形放大到溢出、靠裁剪"；D3D11 的**视口不许越出目标**，
//   所以等价改写成"视口铺满 + 只采样画面的中间一条"。推导：GL 在溢出轴上把
//   ndc ∈ [-s, s] 映射到 uv ∈ [0,1]，可见部分 ndc ∈ [-1,1] ⇒ uv 起点 (s−1)/2s、
//   跨度 1/s（s = 长边比 ÷ 短边比 ≥ 1）⇒ 每像素的纹理步长与 GL 完全相同，
//   这才谈得上逐字节比色（不是"看起来差不多"）。
void video_geometry(int dw, int dh, int vw, int vh, int mode,
                    float* x, float* y, float* w, float* h, float uvwin[4]) {
    uvwin[0] = 0.0f; uvwin[1] = 0.0f; uvwin[2] = 1.0f; uvwin[3] = 1.0f;
    if (vw <= 0 || vh <= 0 || dw <= 0 || dh <= 0) {
        *x = 0; *y = 0; *w = (float)dw; *h = (float)dh;
        return;
    }
    const float va = (float)vw / (float)vh;
    const float wa = (float)dw / (float)dh;
    if (mode == 2) {                       // 拉伸：铺满，不保宽高比
        *x = 0; *y = 0; *w = (float)dw; *h = (float)dh;
        return;
    }
    if (mode == 1) {                       // 填充：铺满 + 裁掉溢出那一段
        *x = 0; *y = 0; *w = (float)dw; *h = (float)dh;
        if (wa > va) {                     // 窗口更宽 ⇒ 纵向溢出 ⇒ 裁 v
            const float s = wa / va;
            uvwin[1] = (s - 1.0f) / (2.0f * s);
            uvwin[3] = 1.0f / s;
        } else {                           // 窗口更高 ⇒ 横向溢出 ⇒ 裁 u
            const float s = va / wa;
            uvwin[0] = (s - 1.0f) / (2.0f * s);
            uvwin[2] = 1.0f / s;
        }
        return;
    }
    const float s = (wa > va) ? (va / wa) : (wa / va);   // 适应：留黑边
    if (wa > va) { *w = (float)dw * s; *h = (float)dh; }
    else         { *w = (float)dw;      *h = (float)dh * s; }
    *x = ((float)dw - *w) / 2.0f;
    *y = ((float)dh - *h) / 2.0f;
}

// ── #61：视频 pass 的 GPU 实测耗时 ─────────────────────────────────
// 【为什么这一轮不是"给 d3d11 补一个数字"】Renderer::gpuVideoPassMs() 原先把
// api->priv 直接交给 gl_get_video_pass_ms()，而 d3d11 的 priv 是 D3D11Backend ⇒
// 那是拿 GL 的结构体去读另一个结构体。它当时读的 0.0 **不是量出来的 0**，只是那个
// 偏移上恰好是零——换一份字段顺序就可能读出一个像模像样的假数字。所以做的是：
// 接口加一条槽（gpu_api.h 的 video_pass_ms），两边各自实现，口径三态分清。
//
// 【非阻塞】查询结果通常滞后几帧才可用。绝不在这里 Flush/Wait：为了"测得准"
// 把异步管线改成同步等待是本末倒置（GL 那侧同一套规矩）。
// 【disjoint】GPU 变频时起止时间戳不可比 ⇒ 该样本作废（计入"取到了"，不计入均值）。
// 环长 kDqSlots 与 DqSlot 一起定义在结构那一节（GL 侧同样是 8 槽）。

int dq_begin(D3D11Backend* b) {
    if (b->dq_state_ == 0) {
        // 【反证用诊断开关，与 GL 同名同语义】MNP_GPU_TIMING=0 ⇒ 当作"没这条能力"。
        // 没有它，"量不到"与"量到 0"的区分就只能等一台恰好没有硬件计时的机器，
        // 而那台机器上本来也跑不了其余判据。
        const char* gt = mnp_env("MNP_GPU_TIMING");
        const bool knob_off = (gt && strcmp(gt, "0") == 0);
        bool ok = !knob_off && b->dev && b->ctx &&
                  (b->dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_10_0);
        for (int i = 0; ok && i < kDqSlots; ++i) {
            D3D11_QUERY_DESC qd;
            memset(&qd, 0, sizeof(qd));
            qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
            if (FAILED(b->dev->CreateQuery(&qd, &b->dq_[i].dis)) || !b->dq_[i].dis) ok = false;
            qd.Query = D3D11_QUERY_TIMESTAMP;
            if (FAILED(b->dev->CreateQuery(&qd, &b->dq_[i].t0)) || !b->dq_[i].t0) ok = false;
            if (FAILED(b->dev->CreateQuery(&qd, &b->dq_[i].t1)) || !b->dq_[i].t1) ok = false;
        }
        if (!ok) {   // 半套查询没有意义，也容易被下一次探测重复泄漏 ⇒ 全部回收
            for (int i = 0; i < kDqSlots; ++i) {
                if (b->dq_[i].dis) { b->dq_[i].dis->Release(); b->dq_[i].dis = nullptr; }
                if (b->dq_[i].t0) { b->dq_[i].t0->Release(); b->dq_[i].t0 = nullptr; }
                if (b->dq_[i].t1) { b->dq_[i].t1->Release(); b->dq_[i].t1 = nullptr; }
            }
        }
        b->dq_state_ = ok ? 1 : -1;
        // 【新后端必须有自证行】修改155 的教训：GL 有 "GL_ARB_timer_query 可用/不可用"，
        // D3D11 一声不响时，"没接"与"接了但这台机器不支持"在日志里长得一模一样。
        MNP_LOGD_ERR("D3D11", "[D3D11] GPU 时间戳查询 %s（视频 pass 计时，%d 槽环）",
                     b->dq_state_ == 1 ? "可用"
                                       : (knob_off ? "不可用（MNP_GPU_TIMING=0）"
                                                   : "不可用（触发口径回退整圈耗时）"),
                     kDqSlots);
    }
    if (b->dq_state_ != 1) return 0;
    if (b->dq_pending_ >= kDqSlots) {
        // 环满 = 查询一直没回收动 ⇒ 读数停在最后一次均值上不再更新。这是"计时静默失效"，
        // 说一次比不说强（修改155 那条"新后端必须有自证行"的同族）。
        if (!b->dq_stall_warned_) {
            b->dq_stall_warned_ = true;
            fprintf(stderr, "[D3D11] 计时环满（%d 个查询未回收）⇒ gpums 读数停止更新\n", kDqSlots);
        }
        return 0;
    }
    DqSlot& s = b->dq_[b->dq_write_];
    // 【D3D11 的时间戳查询不是"包一段"，而是"在这条命令处取一次表"】
    // 每个 TIMESTAMP 都必须自己 Begin+End；我第一版写成 Begin(t0)…End(t1)（照 GL 的
    // glBegin/glEnd 直觉），于是 t0 永远处于"已开始未结束"，GetData 恒返回
    // DXGI_ERROR_INVALID_CALL(0x887A0001) —— 探针第一轮实测到的就是这个码。
    // disjoint 仍然必须**包住**这一对取样点，它作废的是变频期间的取样。
    b->ctx->Begin(s.dis);
    b->ctx->Begin(s.t0);
    b->ctx->End(s.t0);
    b->dq_write_ = (b->dq_write_ + 1) % kDqSlots;
    b->dq_pending_++;
    return 1;
}

void dq_end(D3D11Backend* b) {
    const int cur = (b->dq_write_ + kDqSlots - 1) % kDqSlots;
    DqSlot& s = b->dq_[cur];
    b->ctx->Begin(s.t1);
    b->ctx->End(s.t1);
    b->ctx->End(s.dis);   // disjoint 最后关：它要包住 t0/t1 这两个取样点
}

// 单独一支，**不**挂在"本帧开始了新查询"的条件里：环满时 dq_begin 返回 0，
// 若回收与 Begin 同生共死，环就再也倒不动了——计时静默停止，读数是 0.0。
// 这不是假想：本机第一轮实测 222 帧全是 0.0ms，就是被这个耦合卡住的（GL 侧同形，一起修）。
void dq_collect(D3D11Backend* b) {
    if (b->dq_state_ != 1 || b->dq_pending_ <= 0) return;

    DqSlot& old = b->dq_[b->dq_read_];
    // ⚠ 回收用的是 **GetData**（Begin/End/GetData 这一组）。两次名字都猜错过：
    // 先按 D3D12 写成 GetQueryData，再按文档记忆写成 FinishQuery——本机 SDK
    // (10.0.26100) 的 um 头里这两个串都不存在，D3d11.h:7934 才是 ID3D11DeviceContext
    // 的实际成员。**编译器是先于任何测试的证伪器**，这条与"UpdateSubresource 返回 void"
    // （修改151）同一类：想检查一个不存在的成员，念头本身在编译期就被否证。
    // ⚠ 也不能用 FAILED() 判："还没回来"返回的是 **S_FALSE**，而 S_FALSE 是成功码，
    // FAILED(S_FALSE)==false ⇒ 会把没回来的样本当成 0 时间戳计进均值（看着像"极快的 GPU"）。
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
    if (b->ctx->GetData(old.dis, &dj, sizeof(dj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    UINT64 t0 = 0, t1 = 0;
    // ⚠ 判据是 `!= S_OK` 而不是 FAILED()：**"还没回来"返回的是 S_FALSE，而 S_FALSE
    // 是成功码**，FAILED(S_FALSE)==false ⇒ 用 FAILED 会把没回来的样本当成 0 时间戳
    // 计进均值（看着像"极快的 GPU"，比 0 危险）。
    if (b->ctx->GetData(old.t0, &t0, sizeof(t0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    if (b->ctx->GetData(old.t1, &t1, sizeof(t1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) return;
    b->dq_read_ = (b->dq_read_ + 1) % kDqSlots;   // 三个都取到了才推进环
    b->dq_pending_--;
    if (dj.Frequency > 0) b->dq_freq_ = (double)dj.Frequency;
    if (dj.Disjoint || b->dq_freq_ <= 0) return;  // 变频 ⇒ 作废这个样本（是口径，不是缺陷）
    const double ms = (double)(t1 - t0) / b->dq_freq_ * 1000.0;
    b->dq_smooth_ms_ = b->dq_samples_ == 0 ? ms : b->dq_smooth_ms_ * 0.7 + ms * 0.3;
    if (b->dq_samples_ < 1000) b->dq_samples_++;
}

double d3d_video_pass_ms(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->dq_state_ == -1) return -1.0;   // 没有这条能力（不是"0ms"）
    if (b->dq_state_ != 1 || b->dq_samples_ == 0) return 0.0;   // 有，但还没有回收样本
    return b->dq_smooth_ms_;
}

// 【P1-2b】峰值估计的 probe 目标：64x36 RGBA8 可渲染纹理 + 读回 staging。
// 懒建；失败一次就放弃（probe_failed），不影响正常绘制。
int ensure_probe(D3D11Backend* b) {
    if (b->probe_rtv) return 0;
    if (b->probe_failed) return -1;
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = MNP_PEAK_EST_W;
    td.Height = MNP_PEAK_EST_H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    HRESULT hr = b->dev->CreateTexture2D(&td, nullptr, &b->probe_tex);
    if (SUCCEEDED(hr)) hr = b->dev->CreateRenderTargetView(b->probe_tex, nullptr, &b->probe_rtv);
    D3D11_TEXTURE2D_DESC sd = td;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (SUCCEEDED(hr)) hr = b->dev->CreateTexture2D(&sd, nullptr, &b->probe_stage);
    if (FAILED(hr)) {
        fprintf(stderr, "[D3D11] peak probe 资源创建失败 hr=0x%08lx -> disabled\n",
                (unsigned long)hr);
        if (b->probe_stage) { b->probe_stage->Release(); b->probe_stage = nullptr; }
        if (b->probe_rtv) { b->probe_rtv->Release(); b->probe_rtv = nullptr; }
        if (b->probe_tex) { b->probe_tex->Release(); b->probe_tex = nullptr; }
        b->probe_failed = 1;
        return -1;
    }
    return 0;
}

// 【P1-1/修改370】两遍 scaler 中间层：R10G10B10A2（10-bit，别落 8-bit）+ 16 字节 CB。
int ensure_hscale(D3D11Backend* b, int w, int h) {
    if (b->h_failed) return -1;
    if (b->h_srv && b->h_w == w && b->h_h == h) return 0;
    if (b->h_srv) { b->h_srv->Release(); b->h_srv = nullptr; }
    if (b->h_rtv) { b->h_rtv->Release(); b->h_rtv = nullptr; }
    if (b->h_tex) { b->h_tex->Release(); b->h_tex = nullptr; }
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = b->dev->CreateTexture2D(&td, nullptr, &b->h_tex);
    if (SUCCEEDED(hr)) hr = b->dev->CreateRenderTargetView(b->h_tex, nullptr, &b->h_rtv);
    if (SUCCEEDED(hr)) hr = b->dev->CreateShaderResourceView(b->h_tex, nullptr, &b->h_srv);
    if (!b->h_cb) {
        D3D11_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        bd.ByteWidth = 16;
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        if (SUCCEEDED(hr)) hr = b->dev->CreateBuffer(&bd, nullptr, &b->h_cb);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[D3D11] 2pass 中间层创建失败 hr=0x%08lx -> 退回单遍\n",
                (unsigned long)hr);
        if (b->h_srv) { b->h_srv->Release(); b->h_srv = nullptr; }
        if (b->h_rtv) { b->h_rtv->Release(); b->h_rtv = nullptr; }
        if (b->h_tex) { b->h_tex->Release(); b->h_tex = nullptr; }
        b->h_failed = 1;
        return -1;
    }
    b->h_w = w;
    b->h_h = h;
    MNP_LOGD_OUT("D3D11", "[D3D11] 2pass 中间层 ready: %dx%d", w, h);
    return 0;
}

void draw_current(D3D11Backend* b) {    if (!b || b->failed || !b->dev || !b->ctx) return;   // 设备还没建（一帧都没来过）
    int dw = 0, dh = 0;
    if (b->host->get_drawable_size) b->host->get_drawable_size(b->host->impl, &dw, &dh);
    if (dw < 2 || dh < 2) return;
    // 【#87】三个一次性点把首帧的"第一次画"切成三段：进入 draw（前面是 SRV/几何准备）、
    // 交换链建好、本帧画完。只有第一段能归到"上层"，第二段才能归到 DXGI/DWM。
    static bool t_enter_tick = false;
    if (!t_enter_tick) { t_enter_tick = true; mnpStartupProbeTick("first_draw_enter"); }
    if (ensure_swapchain(b, dw, dh) != 0) {
        // 【F2-C】交换链重建失败（模态拖拽中 DWM/驱动忙、尺寸瞬变）只丢这一帧。
        // 旧实现置 b->failed=true 是永久的：之后 draw/present 全部早退 ⇒ 画面
        // 冻结、空格键的图标也再也没有一次重绘（用户现场"控制栏失效"即此）。
        return;
    }
    // [P1-4] passthrough active: PQ frames use HDR10 color space, SDR/HLG switch back to
    // sRGB (an SDR frame left in HDR10 color space would look dark on an HDR desktop).
    if (b->hdr_passthrough_active && b->swap_10bit) {
        const int want_hdr_cs = (tonemap_mode_of(b) == 1) ? 1 : 0;
        if (want_hdr_cs != b->swap_hdr10) {
            IDXGISwapChain3* sc3 = nullptr;
            if (SUCCEEDED(b->swap->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&sc3)) && sc3) {
                const DXGI_COLOR_SPACE_TYPE cs = want_hdr_cs
                    ? DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020
                    : DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
                if (SUCCEEDED(sc3->SetColorSpace1(cs))) {
                    b->swap_hdr10 = want_hdr_cs;
                    printf("[D3D11] swapchain color space -> %s\n",
                           want_hdr_cs ? "HDR10 (PQ)" : "SDR (sRGB)");
                }
                sc3->Release();
            }
        }
    }
    // 【#87】首帧那 ~120ms 到底是不是"建交换链"：`交换链就绪` 这行是**懒建**的（init 时
    // 只说"设备/交换链待首帧"），所以它天然落在第一帧的 render 里。两个一次性打点把
    // 首帧拆成 交换链 / 其余准备+绘制 两段，不必再靠猜。
    static bool t_swapchain_tick = false;
    if (!t_swapchain_tick) { t_swapchain_tick = true; mnpStartupProbeTick("first_swapchain_ready"); }
    // 【#97-b】画下一帧之前先等"上一帧已送到显示"。没启用（默认）时句柄为空，
    // 这条与改动前逐字节相同。超时给 200ms（≈12 个 vblank）：正常节拍用不到它，
    // 但窗口被最小化/驱动不再翻帧时不能把渲染线程永久挂住。
    if (b->vsync_wait) WaitForSingleObject((HANDLE)b->vsync_wait, 200);

    float clear_rgba[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    if (mnp_env("MNP_D3D11_DIAG_CLEAR")) {
        // 【诊断用，非特性位】把清屏色改成可辨颜色：dump/截图里看到它 ⇒
        // "回读的后备帧确实是这一帧绘制的那张"，全屏黑才归因得到采样/矩阵那头。
        // 清屏色不参与色彩管理 ⇒ 矩阵/采样出问题时会以"该有画面的地方是清屏色"暴露。
        clear_rgba[0] = 0.25f; clear_rgba[2] = 0.25f;
    }
    b->ctx->ClearRenderTargetView(b->rtv, clear_rgba);
    // 当前生效的一对 SRV：解码纹理（直采）或自建纹理（CPU 帧上传）
    ID3D11ShaderResourceView* sy = b->direct_view ? b->srv_y : b->cpu_srv_y;
    ID3D11ShaderResourceView* sc = b->direct_view ? b->srv_c : b->cpu_srv_c;
    if (!sy || !sc) return;   // 没有视频层：只留黑底，present 由 swap 触发

    float vx, vy, vw, vh, uvwin[4];
    video_geometry(dw, dh, b->video_w, b->video_h, b->view_mode,
                   &vx, &vy, &vw, &vh, uvwin);

    PsParams p;
    fill_params(b, p);
    // 【P0-3】按输出高度门控：4K 原生输出自动退回双线性（§16.4 的 4ms 预算）
    p.chroma_cr = (b->chroma_cr_enabled &&
                   (b->chroma_max_h <= 0 || dh <= b->chroma_max_h)) ? 1 : 0;
    p.uv_win[0] = uvwin[0]; p.uv_win[1] = uvwin[1];
    p.uv_win[2] = uvwin[2]; p.uv_win[3] = uvwin[3];
    // 【P2.5】lanczos 的核宽按"显示像素 / 源像素"；fill 模式源窗口被裁，
    // 按裁剪后的源尺寸算（与 GL 的 fill 分支同义）。
    const float src_w = (float)(b->video_w > 0 ? b->video_w : 1)
                      * (uvwin[2] > 0.0f ? uvwin[2] : 1.0f);
    const float src_h = (float)(b->video_h > 0 ? b->video_h : 1)
                      * (uvwin[3] > 0.0f ? uvwin[3] : 1.0f);
    p.scale_ratio[0] = src_w > 0.0f ? (float)vw / src_w : 1.0f;
    p.scale_ratio[1] = src_h > 0.0f ? (float)vh / src_h : 1.0f;
    // 【P1-1】两遍可分离 scaler 的启用条件：放大 + 输出高度门控 + shader/资源就绪
    // 【软解直传】三平面帧不走两遍（H 遍只认交错色度 R16G16 与高位对齐的 Y），
    // 退回单遍同一条主 shader（MNP_SCALER=2pass 的观感差异仅此一处，属于 opt-in 路径）。
    int two_pass = 0;
    if (b->scale_2pass_enabled && b->three_plane == 0 &&
        p.scale_ratio[0] >= 1.0f && p.scale_ratio[1] >= 1.0f &&
        (b->scale_max_h <= 0 || dh <= b->scale_max_h) && b->ps_hscale &&
        ensure_hscale(b, (int)(vw + 0.5f), b->video_h) == 0) {
        two_pass = 1;
        p.scale_2pass = 1;
    }
    b->ctx->UpdateSubresource(b->cb, 0, nullptr, &p, 0, 0);

    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.TopLeftX = vx;
    vp.TopLeftY = vy;
    vp.Width = vw;
    vp.Height = vh;
    vp.MaxDepth = 1.0f;
    b->ctx->RSSetViewports(1, &vp);

    b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);
    apply_opaque_blend(b);   // 别继承上一帧覆盖层的混合态
    ID3D11Buffer* vbs[1] = { b->cb };
    b->ctx->PSSetConstantBuffers(0, 1, vbs);
    ID3D11ShaderResourceView* srvs[2] = { sy, sc };
    b->ctx->PSSetShaderResources(0, 2, srvs);
    // 【软解直传】三平面 CPU 帧的 U/V 各占一张 R 纹理（t5/t6）；两平面/硬件帧解绑。
    // 注意 t1（tc）在两种模式下都必须是**有效** SRV：shader 静态引用了 tc，实测
    // 三平面模式下把 tc 绑成 nullptr 会让 NVIDIA 驱动直接 TDR（DEVICE_HUNG），
    // 所以三平面模式仍建一张 1x1 占位（见 ensure_cpu_textures）。
    ID3D11ShaderResourceView* uvs[2] = {
        b->three_plane ? b->cpu_srv_u : nullptr,
        b->three_plane ? b->cpu_srv_v : nullptr
    };
    b->ctx->PSSetShaderResources(5, 2, uvs);
    b->ctx->PSSetSamplers(0, 1, &b->samp);
    b->ctx->IASetInputLayout(nullptr);
    // 拓扑必须显式设：D3D11 Immediate context 的初始 PrimitiveTopology 是 UNDEFINED，
    // 而这条上下文是解码器（FFmpeg 的 ID3D11VideoContext 包的就是它）共用的一条，
    // 更不可能有人替我们设过。不设的后果是 Draw 静默丢弃——实测表现为
    // "清屏色在、视频层不在"的全黑帧，没有任何错误码。
    b->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    b->ctx->VSSetShader(b->vs, nullptr, 0);
    b->ctx->PSSetShader(b->ps, nullptr, 0);
    const int dq = dq_begin(b);   // 【#61】计时起点：包 H pass + 视频 pass（与 GL 同段）
    // 【P1-1】两遍 scaler 的水平遍：先写中间层（目标宽 × 源高），主 pass 再垂直 6 taps。
    if (two_pass) {
        struct HScaleCB { float video_size[2]; float uv_scale[2]; } hc;
        hc.video_size[0] = (float)(b->video_w > 0 ? b->video_w : 1);
        hc.video_size[1] = (float)(b->video_h > 0 ? b->video_h : 1);
        hc.uv_scale[0] = b->u_scale;
        hc.uv_scale[1] = b->v_scale;
        b->ctx->UpdateSubresource(b->h_cb, 0, nullptr, &hc, 0, 0);
        D3D11_VIEWPORT hv;
        memset(&hv, 0, sizeof(hv));
        hv.Width = (float)b->h_w;
        hv.Height = (float)b->h_h;
        hv.MaxDepth = 1.0f;
        b->ctx->OMSetRenderTargets(1, &b->h_rtv, nullptr);
        b->ctx->RSSetViewports(1, &hv);
        ID3D11Buffer* hcbs[1] = { b->h_cb };
        b->ctx->PSSetConstantBuffers(0, 1, hcbs);
        b->ctx->PSSetShader(b->ps_hscale, nullptr, 0);
        b->ctx->Draw(3, 0);
        ID3D11Buffer* main_cbs[1] = { b->cb };
        b->ctx->PSSetConstantBuffers(0, 1, main_cbs);
        b->ctx->PSSetShader(b->ps, nullptr, 0);
        b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);
        b->ctx->RSSetViewports(1, &vp);
        b->ctx->PSSetShaderResources(4, 1, &b->h_srv);
    }
    // 【P1-2b】HDR 峰值估计：PQ 源、45 帧一次，把视频 pass 画到 64x36 再读回。
    // 读回 9KB 同步 Map（约 1.5s 一次）——省掉多缓冲，代价在 gpums 上可直接看到。
    if (b->peak_est_enabled && b->swap_hdr10 == 0 && b->trc == MNP_TRC_PQ &&
        tonemap_mode_of(b) == 1 &&
        ensure_probe(b) == 0 && mnp_peak_est_due(&b->peak_est)) {
        D3D11_VIEWPORT pv;
        memset(&pv, 0, sizeof(pv));
        pv.Width = (float)MNP_PEAK_EST_W;
        pv.Height = (float)MNP_PEAK_EST_H;
        pv.MaxDepth = 1.0f;
        p.probe = 1;
        b->ctx->UpdateSubresource(b->cb, 0, nullptr, &p, 0, 0);
        b->ctx->OMSetRenderTargets(1, &b->probe_rtv, nullptr);
        b->ctx->RSSetViewports(1, &pv);
        // 非 16:9 内容在 GL 侧盖不满；D3D11 这里是全屏三角形（盖满），
        // 仍显式清一次，避免 probe 目标初建/复用时的残留进直方图。
        const float probe_black[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
        b->ctx->ClearRenderTargetView(b->probe_rtv, probe_black);
        b->ctx->Draw(3, 0);
        b->ctx->CopyResource(b->probe_stage, b->probe_tex);
        D3D11_MAPPED_SUBRESOURCE ms;
        if (SUCCEEDED(b->ctx->Map(b->probe_stage, 0, D3D11_MAP_READ, 0, &ms))) {
            unsigned char px[MNP_PEAK_EST_W * MNP_PEAK_EST_H * 4];
            for (int y = 0; y < MNP_PEAK_EST_H; ++y) {
                memcpy(px + (size_t)y * MNP_PEAK_EST_W * 4,
                       (const unsigned char*)ms.pData + (size_t)y * ms.RowPitch,
                       (size_t)MNP_PEAK_EST_W * 4);
            }
            b->ctx->Unmap(b->probe_stage, 0);
            const int first = b->peak_est.updates == 0;
            if (mnp_peak_est_feed(&b->peak_est, px, MNP_PEAK_EST_W * MNP_PEAK_EST_H)) {
                if (first) {
                    printf("[D3D11] peak estimate %.0f nits (%.3f SDR-white units)\n",
                           b->peak_est.peak_203 * 203.0f, b->peak_est.peak_203);
                } else {
                    MNP_LOGD_OUT("D3D11", "[D3D11] peak estimate -> %.0f nits (%.3f)",
                                 b->peak_est.peak_203 * 203.0f, b->peak_est.peak_203);
                }
            }
        }
        p.probe = 0;
        b->ctx->UpdateSubresource(b->cb, 0, nullptr, &p, 0, 0);
        b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);
        b->ctx->RSSetViewports(1, &vp);
    }
    b->ctx->Draw(3, 0);
    if (dq) dq_end(b);            // 只有关了才 End（否则 End 会落进别人的作用域）
    dq_collect(b);                // 回收每帧都试，与"本帧有没有开新查询"无关
    ID3D11ShaderResourceView* nul[2] = { nullptr, nullptr };
    b->ctx->PSSetShaderResources(0, 2, nul);   // 别把解码纹理挂在管线上带走
    static bool t_done_tick = false;
    if (!t_done_tick) { t_done_tick = true; mnpStartupProbeTick("first_draw_done"); }
    // Present 不在这里：管线约定"截图/dump 在 swap 之前取像素"，而 FLIP_DISCARD
    // 的后备帧在 Present 之后内容未定义 ⇒ 绘制到此为止，呈现由 swap 槽触发。
}

// ── #105 观察线程：把每一次真实 vsync 的时刻记下来 ───────────────────
// 为什么不 join：WaitForVBlank 没有超时，熄屏/驱动不再翻帧时它会一直卡住，
// join 就死在收尾（本仓库栽过"停在 join"那一类）。所以线程只持有自己 AddRef
// 的那个 IDXGIOutput 引用，收尾路径置停旗后不管它：它最多再阻塞一次
// vblank（≈16ms）就自行 Release 退出；进程已经结束时它连同一句告警都不欠。
void vblankLoop(IDXGIOutput* out, bool print,
                std::shared_ptr<std::atomic<bool>> stop) {
    LARGE_INTEGER freq{}, t{};
    QueryPerformanceFrequency(&freq);
    unsigned long long k = 0;
    if (print) fprintf(stderr, "[Decoder] qpc_freq=%lld\n", (long long)freq.QuadPart);
    while (!stop->load(std::memory_order_relaxed)) {
        HRESULT hr = out->WaitForVBlank();
        QueryPerformanceCounter(&t);
        if (FAILED(hr)) {
            if (print) {
                fprintf(stderr, "[Decoder] wait_failed hr=0x%08lx ⇒ 栅格取证中止\n",
                        (unsigned long)hr);
            }
            break;
        }
        mnp_present_sync_vblank(t.QuadPart);
        if (print) fprintf(stderr, "[Decoder] k=%llu q=%lld\n", k, (long long)t.QuadPart);
        ++k;
    }
    out->Release();
}

void start_vblank_trace(D3D11Backend* b, bool print) {
    IDXGIDevice* xd = nullptr;
    IDXGIAdapter* ad = nullptr;
    IDXGIOutput* out = nullptr;
    const char* why = "";
    if (FAILED(b->dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&xd)) || !xd) {
        why = "拿不到 IDXGIDevice";
    } else if (FAILED(xd->GetParent(__uuidof(IDXGIAdapter), (void**)&ad)) || !ad) {
        why = "拿不到 IDXGIAdapter";
    } else if (FAILED(ad->EnumOutputs(0, &out)) || !out) {
        // 屏接在另一张卡上时本设备就是 0 个输出（钉独显踩过这条），必须说明，
        // 不能让"没有 [MNPVBLK] 行"被读成"取证开关没进去"。
        why = "本设备没有输出（屏不在这张卡上）";
    }
    if (why[0]) {   // 判指针恒真："" 也是有效指针，第一版就是这样把取证吃掉的
        if (print) fprintf(stderr, "[D3D11] MNP_PRESENT_TRACE：vsync 栅格取证起不来 ⇒ %s\n", why);
        else fprintf(stderr, "[Sync] vblank 观察起不来：%s\n", why);
        if (ad) ad->Release();
        if (xd) xd->Release();
        return;
    }
    ad->Release();
    xd->Release();
    auto stop = std::make_shared<std::atomic<bool>>(false);
    b->vb_stop = stop;
    std::thread(vblankLoop, out, print, std::move(stop)).detach();   // out 的引用由线程自己还
    if (print) {
        fprintf(stderr, "[D3D11] MNP_PRESENT_TRACE：vsync 栅格取证已启动（适配器=%s）\n",
                b->adapter_name.empty() ? "(未知)" : b->adapter_name.c_str());
    }
}


// 【修改269】把后端故障取走一次（管线在每帧开头调用；取走后清零，只报一次）。
static int d3d_take_fault(void* vctx, char* buf, int buflen) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || !b->device_lost) return 0;
    if (buf && buflen > 0) snprintf(buf, (size_t)buflen, "%s", b->fault);
    b->device_lost = false;
    return 1;
}

void d3d_swap(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !b->swap || b->device_lost) return;
    // 【修改269】测试钩子：第 10 次提交伪造 DEVICE_REMOVED（不真拔卡也能走完故障路径）。
    static const bool fake_fault = [] {
        const char* s = mnp_env("MNP_FAKE_GPU_FAULT");
        return s && s[0] && s[0] != '0';
    }();
    // 【修改387b】计数改后端成员 fake_fault_count_：函数级 static 在后端重建后
    // 不重置（第二会话要么直接触发要么永不触发），语义漂移
    HRESULT present_hr;
    if (fake_fault && ++b->fake_fault_count_ == 10) {
        fprintf(stderr, "[ERROR] fake Present failure (test only)\n");
        present_hr = DXGI_ERROR_DEVICE_REMOVED;
    } else {
        present_hr = b->swap->Present(1, 0);   // vsync：与 GL 路径 SwapInterval(1) 同语义
    }
    if (FAILED(present_hr)) {
        // 设备移除/TDR：记原因、置失败位、停止再提交；不静默冻结（此前这里直接丢 HRESULT）。
        const HRESULT reason = b->dev ? b->dev->GetDeviceRemovedReason() : (HRESULT)0;
        snprintf(b->fault, sizeof(b->fault),
                 "Present hr=0x%08lx removed_reason=0x%08lx",
                 (unsigned long)present_hr, (unsigned long)reason);
        b->device_lost = true;
        b->failed = true;
        fprintf(stderr, "[ERROR] %s\n", b->fault);
        fflush(stderr);
        return;
    }
    // 【#105】真呈现取证。为什么要另起一条而不继续用自己量的 lap：#103/#104 证明
    // lap 是"CPU 决定画"的间隔，连 30fps@60Hz 这种绝无歧义的场面都有 24% 的噪声地板
    // ⇒ 它不足以判"排布该不该改"。
    //
    // DWM 那条路在本机被**否证**了，两条口径都试过、都留了现场：
    //   DwmGetCompositionTimingInfo(hwnd) ⇒ E_INVALIDARG(0x80070057)，且与可见性无关
    //     （未显示时是这个码；显示之后 IsWindow=1 可见=1 客户区 1262x673 仍是这个码）。
    //     FLIP_DISCARD/MPO 下这个窗口没有重定向位图、DWM 不合成它 ⇒ "逐窗口呈现时刻"
    //     在这台机上压根不存在。第一版还把它误判成"仪器时序问题"，因为 warn-once 把
    //     结论锁在了第一次失败上——可见性 gate + 两条一次性状态行才把两者分开。
    //   DwmGetCompositionTimingInfo(NULL) ⇒ 调用成功但字段是坏的：24fps 内容、周期
    //     16.6694ms 的实测里 cFrame/cRefreshFrame/cRefresh 齐步 +1（本该 +2~3），
    //     qpcVBlank 落后 now 185~443ms 且越漂越远 ⇒ 它不按刷新走，当不了栅格。
    //     （另有单位坑：QPC_TIME 是 ULONGLONG，拿 LONGLONG 去减会绕成 1.8e15。）
    //
    // 于是换成显示器自己报的锚点：**IDXGIOutput::WaitForVBlank**（见 vblankLoop）。
    // 观察线程每次醒来就是一个真实 vsync 时刻 ⇒ 栅格不必拟合、相位不必猜。
    // 渲染线程这边只多打一条 QPC 时间戳；"这一帧落在哪个槽"由分析侧算，产品逻辑不动。
    // 【复审修复】按 0/1 约定解析：旧写法 getenv!=NULL ⇒ "=0" 反而打开取证
    const char* pt_env = mnp_env("MNP_PRESENT_TRACE");
    static const bool pres_trace = pt_env && pt_env[0] && pt_env[0] != '0';
    static const bool avdisp = mnp_present_sync_enabled() != 0;
    static const bool phase_lock = [] {
        const char* s = mnp_env("MNP_PACE_PHASE_LOCK");
        return !(s && s[0] == '0');
    }();
    if (!pres_trace && !avdisp && !phase_lock) return;
    if (!b->vb_trace_started) {
        b->vb_trace_started = true;
        start_vblank_trace(b, pres_trace);
    }
    if (!pres_trace) return;
    LARGE_INTEGER now{}, freq{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    static unsigned long long pres_seq = 0;
    if (pres_seq == 0) {
        // QPC 频率必须落在日志里：换算成毫秒要用它，而"读日志的人的机器"和
        // "跑播放的机器"不是同一台时这个数没法事后补。
        fprintf(stderr, "[Renderer] qpc_freq=%lld\n", (long long)freq.QuadPart);
    }
    fprintf(stderr, "[Renderer] seq=%llu q=%lld\n", pres_seq++, (long long)now.QuadPart);
}

// ── R-P3：覆盖层（OSD 顶栏 / 进度条 / 频谱）────────────────────────
// LayerSlot / build_layer_state 的声明在 D3D11Backend 之前；这里只留实现。

// D3D11 的**默认混合态是 BlendEnable=FALSE（不混合）**，不是 GL 工程师直觉里的
// "默认 SRC_ALPHA/INV_SRC_ALPHA"。首版就是踩在这里：OSD 顶栏的半透明蒙层被当成
// 不透明黑画出来（实测顶栏整带 0,0,0，而 GL 是 0.294×视频色）。所以两层各用一个
// 显式状态：层=alpha 混合，视频=不混合（视频 PS 输出 alpha=1，本来也不需要混合）。
int build_layer_state(D3D11Backend* b) {
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(b->dev->CreateBlendState(&bd, &b->blend_layer))) return -1;
    memset(&bd, 0, sizeof(bd));
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (FAILED(b->dev->CreateBlendState(&bd, &b->blend_opaque))) return -1;
    return 0;
}

// 视频 pass 不叠层：显式回到"不混合"，别继承上一层留下的状态
void apply_opaque_blend(D3D11Backend* b) {
    if (!b->blend_opaque) return;
    const float f[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    b->ctx->OMSetBlendState(b->blend_opaque, f, 0xFFFFFFFFu);
}
// 矩形由调用方算好（见 renderer.cpp 的 layerRect）：那一份数学与 GL 侧
// gl_render_osd/progress/spectrum 的 NDC 公式**逐式对应**，两后端才谈得上逐层比色。
void d3d_draw_rgba_layer(void* vctx, const unsigned char* rgba, int w, int h,
                         float x, float y, float rw, float rh, int dirty, int slot) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !rgba || w <= 0 || h <= 0 || rw < 1.0f || rh < 1.0f) return;
    if (slot < 0 || slot >= kMaxLayers) slot = 0;
    if (!b->ps_layer) {
        // 【修改410】资源还没建（设备没到位）不是"不可用"：静默等，别把空窗写成降级说明
        if (b->resources_ready) log_once_no_overlay(b);
        return;
    }
    if (!b->rtv) return;      // 视频 pass 还没跑过（没有可叠的后备帧）⇒ 不画，也不报错
    LayerSlot& L = b->lay[slot];

    if (!L.tex || L.w != w || L.h != h) {
        if (L.srv) { L.srv->Release(); L.srv = nullptr; }
        if (L.tex) { L.tex->Release(); L.tex = nullptr; }
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof(td));
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;   // 与 GL 的 GL_RGBA8 同字节序
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(b->dev->CreateTexture2D(&td, nullptr, &L.tex)) || !L.tex) {
            fprintf(stderr, "[D3D11] 覆盖层纹理创建失败（slot %d，%dx%d）⇒ 这一层没有\n",
                    slot, w, h);
            b->ps_layer = nullptr;   // 别再每帧重试：与 failed 区分开，视频层还要画
            return;
        }
        D3D11_SHADER_RESOURCE_VIEW_DESC vd;
        memset(&vd, 0, sizeof(vd));
        vd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        vd.Texture2D.MipLevels = 1;
        if (FAILED(b->dev->CreateShaderResourceView(L.tex, &vd, &L.srv))) {
            fprintf(stderr, "[D3D11] 覆盖层 SRV 创建失败 ⇒ 这一层没有\n");
            b->ps_layer = nullptr;
            return;
        }
        L.w = w;
        L.h = h;
        dirty = 1;              // 新建纹理里是垃圾，首帧必须传
    }
    if (dirty) {
        upload_box(b->ctx, L.tex, rgba, (size_t)w * 4, (size_t)w * 4, (size_t)h, b->stage);
    }

    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.TopLeftX = x;
    vp.TopLeftY = y;
    vp.Width = rw;
    vp.Height = rh;
    vp.MaxDepth = 1.0f;
    if (L.logged_w != w || L.logged_h != h) {
        // 每个 slot 打一行"位图→矩形"：这层唯一的空间契约，出问题时这行就是证据
        L.logged_w = w;
        L.logged_h = h;
        MNP_LOGD_OUT("D3D11", "覆盖层 slot%d：位图 %dx%d → 视口 (%.1f,%.1f) %.1fx%.1f",
                     slot, w, h, x, y, rw, rh);
    }
    b->ctx->RSSetViewports(1, &vp);
    // 【复审修复】单独重绘覆盖层时 RT 可能没被本帧视频 pass 绑定
    if (b->rtv) b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);
    const float factor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    b->ctx->OMSetBlendState(b->blend_layer, factor, 0xFFFFFFFFu);
    b->ctx->PSSetShader(b->ps_layer, nullptr, 0);
    // [P1-4/377] overlay shaders read hdr_passthrough from b0: bind it explicitly (the video
    // pass normally leaves it bound, but a frame with no video layer must not read stale state).
    b->ctx->PSSetConstantBuffers(0, 1, &b->cb);
    b->ctx->PSSetShaderResources(2, 1, &L.srv);
    b->ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nul = nullptr;
    b->ctx->PSSetShaderResources(2, 1, &nul);
    b->ctx->OMSetBlendState(b->blend_opaque, factor, 0xFFFFFFFFu);
}

// ── vtable 实现 ────────────────────────────────────────────────────
int d3d_init(void* vctx, void* vhost, int width, int height) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    MnpGlHost* host = (MnpGlHost*)vhost;
    if (!b || !host) return -1;
    // 【#66 反证钩子，与 MNP_FF_DIAG_HANG 同一类】强制"后端建不起来"，用来证到 main 的
    // 初始化失败回退真的会换后端重开——没有它，那条回退只能等一台真的建不起 D3D11 的机器。
    if (mnp_env("MNP_D3D11_FAIL_INIT")) {
        fprintf(stderr, "[D3D11] 初始化被 MNP_D3D11_FAIL_INIT 强制失败（诊断用）"
                        " => 上层应当回退到 gl\n");
        return -1;
    }
    b->host = host;
    b->video_w = width;
    b->video_h = height;
    // 【P4】MNP_TONEMAP 的判定与 gl_renderer.c 里那段**逐字相同**（默认开；=0 关；
    // SDR 源不受影响，因为 mode 还要过 TRC）。两个后端在这件事上必须同一个默认值，
    // 否则"换了后端等于换了画质策略"。
    {
        const char* tm = mnp_env("MNP_TONEMAP");
        if (!tm || tm[0] == 0 || strcmp(tm, "0") != 0) b->tonemap_enabled = 1;
    }
    // 【P2.5】MNP_SHARP：与 gl_renderer.c 的解析**逐字相同**（=1/on/true → 0.5；
    // 数值 0~2）。默认关；GL 与 D3D11 必须同一个默认与同一上限。
    {
        const char* sh = mnp_env("MNP_SHARP");
        if (sh && sh[0]) {
            if (strcmp(sh, "1") == 0 || strcmp(sh, "on") == 0 || strcmp(sh, "true") == 0) {
                b->sharpen_amount = 0.5f;
            } else {
                float v = (float)atof(sh);
                if (v < 0.0f) v = 0.0f;
                if (v > 2.0f) v = 2.0f;
                b->sharpen_amount = v;
            }
            if (b->sharpen_amount > 0.0f) {
                printf("[D3D11] luma unsharp enabled: amount=%.2f (MNP_SHARP)\n",
                       b->sharpen_amount);
            }
        }
    }
    // 【P2.5】MNP_SCALE：与 GL 同解析（lanczos/1 开；bilinear/0/未设置关）
    {
        const char* sc = mnp_env("MNP_SCALE");
        if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
            b->scale_lanczos_enabled = 1;
            printf("[D3D11] lanczos2 scale enabled (MNP_SCALE)\n");
        }
    }
    // 【P1-3】MNP_GAMUT：0=关（现状）1=2020->709 矩阵+裁剪（默认）2=矩阵+保亮度色域压缩
    {
        const char* gm = mnp_env("MNP_GAMUT");
        b->gamut_mode_enabled = (gm && gm[0]) ? atoi(gm) : 1;
        if (b->gamut_mode_enabled < 0 || b->gamut_mode_enabled > 2) {
            b->gamut_mode_enabled = 1;
        }
        printf("[D3D11] gamut mode %d (MNP_GAMUT)\n", b->gamut_mode_enabled);
    }
    // 【P1-2】MNP_TONEMAP_CURVE：与 GL 同解析/同默认（bt2390）。只影响 HDR 源。
    {
        const char* tc = mnp_env("MNP_TONEMAP_CURVE");
        b->tm_curve = 0;
        if (tc && tc[0]) {
            if (strcmp(tc, "reinhard") == 0 || strcmp(tc, "1") == 0) b->tm_curve = 1;
            else if (strcmp(tc, "hable") == 0 || strcmp(tc, "2") == 0) b->tm_curve = 2;
            else if (strcmp(tc, "mobius") == 0 || strcmp(tc, "3") == 0) b->tm_curve = 3;
        }
        printf("[D3D11] tonemap curve %d (MNP_TONEMAP_CURVE)\n", b->tm_curve);
    }
    // 【P1-2b】MNP_PEAK_EST：无 MaxCLL 的 PQ 源用 64x36 probe + 直方图估峰值（默认开）
    {
        const char* pe = mnp_env("MNP_PEAK_EST");
        b->peak_est_enabled = !(pe && pe[0] == '0');
        mnp_peak_est_reset(&b->peak_est);
        printf("[D3D11] peak estimate %s (MNP_PEAK_EST)\n",
               b->peak_est_enabled ? "on" : "off");
    }
    // 【P1-1】MNP_SCALER=2pass：两遍可分离（亮度）替代单遍 lanczos2/lanczos3；默认单遍。
    {
        const char* sc = mnp_env("MNP_SCALER");
        b->scale_2pass_enabled = (sc && strcmp(sc, "2pass") == 0) ? 1 : 0;
        printf("[D3D11] scaler %s (MNP_SCALER)\n",
               b->scale_2pass_enabled ? "2pass (luma only, opt-in)" : "single pass");
    }

    // 【P1-1】MNP_SCALE=lanczos3：亮度 lanczos3（6x6 taps，仅放大）；MNP_SCALE_MAXH 管输出高度
    {
        const char* sc = mnp_env("MNP_SCALE");
        if (sc && strcmp(sc, "lanczos3") == 0) {
            b->scale_lanczos3_enabled = 1;
            b->scale_lanczos_enabled = 1;
        }
        const char* smh = mnp_env("MNP_SCALE_MAXH");
        b->scale_max_h = (smh && smh[0]) ? atoi(smh) : 1080;
    }
    // 【P0-4】MNP_LINEAR_LIGHT：亮度域线性缩放，与 GL 同解析（默认关）
    {
        const char* ll = mnp_env("MNP_LINEAR_LIGHT");
        b->linear_light_enabled = (ll && ll[0] && ll[0] != '0');
        printf("[D3D11] linear-light scaling %s (MNP_LINEAR_LIGHT)\n",
               b->linear_light_enabled ? "on" : "off");
    }
    // 【P0-2】MNP_DEBAND：梯度门控抖动，与 GL 同解析（默认开；=0 关）
    {
        const char* db = mnp_env("MNP_DEBAND");
        b->deband_enabled = !(db && db[0] == '0');
        printf("[D3D11] deband %s (MNP_DEBAND)\n",
               b->deband_enabled ? "on (gradient-gated dither)" : "off");
    }
    // 【P0-3】MNP_CHROMA：色度上采样，与 GL 同解析（默认 Catmull-Rom；0/bilinear 关）
    {
        const char* cr = mnp_env("MNP_CHROMA");
        // 默认 Catmull-Rom；MNP_CHROMA=0/bilinear 强制关
        b->chroma_cr_enabled = !(cr && cr[0] &&
                                (strcmp(cr, "0") == 0 || strcmp(cr, "bilinear") == 0));
        const char* cm = mnp_env("MNP_CHROMA_MAXH");
        b->chroma_max_h = (cm && cm[0]) ? atoi(cm) : 1080;
        printf("[D3D11] chroma upsample %s (MNP_CHROMA)\n",
               b->chroma_cr_enabled ? "catmull-rom" : "bilinear");
    }
    // 【P0-1】MNP_DITHER：与 GL 同解析——默认开，=0 关（同轮 A/B / 回退）
    {
        const char* dt = mnp_env("MNP_DITHER");
        b->dither_enabled = !(dt && dt[0] == '0');
        printf("[D3D11] dither %s (MNP_DITHER)\n",
               b->dither_enabled ? "on (8-bit output)" : "off");
    }
    b->hwnd = (HWND)host->native_handle;
    if (!b->hwnd) {
        fprintf(stderr, "[D3D11] 窗口系统交不出原生句柄（native_handle=0）⇒ 不能建交换链，"
                "这个后端在本平台/本窗口系统上不可用\n");
        return -1;
    }
    // [P1-4/374] HDR passthrough opt-in + capability injection (gate uses the latter)
    {
        const char* hp = mnp_env("MNP_HDR_PASSTHROUGH");
        const char* hf = mnp_env("MNP_HDR_FORCE_CAPABLE");
        b->hdr_passthrough_req = (hp && hp[0] == '1') ? 1 : 0;
        b->hdr_force_capable = (hf && hf[0] == '1') ? 1 : 0;
        printf("[D3D11] HDR passthrough %s (MNP_HDR_PASSTHROUGH)%s\n",
               b->hdr_passthrough_req ? "requested" : "off (default)",
               b->hdr_force_capable ? " + force-capable" : "");
    }
    // 【P1-5】有窗口句柄就能问显示 ICC（只读，结论落一行日志）
    log_display_icc(b);
    MNP_LOGD_OUT("D3D11", "init 完成（设备/交换链待首帧）。覆盖层：OSD/进度条/频谱 + ASS 字幕"
                   "均已接（R-P3）。");
    return 0;
}

void d3d_destroy(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b) return;
    if (b->vb_stop) b->vb_stop->store(true, std::memory_order_relaxed);  // 只发停旗，不 join
    release_views(b);
    release_cpu_textures(b);
    for (int i = 0; i < kMaxLayers; ++i) {
        if (b->lay[i].srv) { b->lay[i].srv->Release(); b->lay[i].srv = nullptr; }
        if (b->lay[i].tex) { b->lay[i].tex->Release(); b->lay[i].tex = nullptr; }
    }
#define REL(p) do { if (b->p) { b->p->Release(); b->p = nullptr; } } while (0)
    for (int i = 0; i < kDqSlots; ++i) {
        REL(dq_[i].dis); REL(dq_[i].t0); REL(dq_[i].t1);
    }
    REL(blend_layer); REL(blend_opaque); REL(cb); REL(samp); REL(ps_layer); REL(ps_sub);
    REL(ps); REL(sub_cb);
    if (b->sub_srv) { b->sub_srv->Release(); b->sub_srv = nullptr; }
    if (b->sub_tex) { b->sub_tex->Release(); b->sub_tex = nullptr; }
    // 【P1-2b】峰值估计 probe 资源
    if (b->probe_stage) { b->probe_stage->Release(); b->probe_stage = nullptr; }
    if (b->probe_rtv) { b->probe_rtv->Release(); b->probe_rtv = nullptr; }
    if (b->probe_tex) { b->probe_tex->Release(); b->probe_tex = nullptr; }
    // 【P1-1】两遍 scaler 资源
    if (b->h_srv) { b->h_srv->Release(); b->h_srv = nullptr; }
    if (b->h_rtv) { b->h_rtv->Release(); b->h_rtv = nullptr; }
    if (b->h_tex) { b->h_tex->Release(); b->h_tex = nullptr; }
    if (b->h_cb) { b->h_cb->Release(); b->h_cb = nullptr; }
    if (b->ps_hscale) { b->ps_hscale->Release(); b->ps_hscale = nullptr; }
    REL(vs); REL(rtv); REL(swap); REL(ctx); REL(dev3); REL(dev);
#undef REL
    delete b;
}

int d3d_present_hw_frame(void* vctx, void* vframe) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    AVFrame* f = (AVFrame*)vframe;
    if (!b || !f) return -1;
    if (attach_decoder_device(b, f) != 0) return -1;
    if (bind_frame(b, f) != 0) return -1;
    draw_current(b);
    return b->failed ? -1 : 0;
}

void d3d_render(void* vctx, int, int, int, int) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    // 不按"有没有帧"门控：draw_current 自己处理"还没有可采样的 SRV"（只清黑底）。
    // 这里原来靠一个"画过一次才置真"的标志位——CPU 帧路径下它永远是假 ⇒ 一帧都不画。
    if (!b || b->failed) return;
    draw_current(b);
}

// 【CPU 帧路径】软解帧 / 直采不可用时的降级帧：上传到自建纹理，绘制仍走同一条 shader。
// 只上传不绘制（与 GL 后端同契约，管线随后调 render()）。
void d3d_upload_frame(void* vctx, const GpuVideoFrame* fr) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !fr || !fr->planes[0]) return;
    if (ensure_own_device(b) != 0) return;
    const bool ten = (fr->format == MNP_PIX_FMT_P010 || fr->format == MNP_PIX_FMT_YUV420P10);
    const bool two = (fr->format == MNP_PIX_FMT_NV12 || fr->format == MNP_PIX_FMT_NV21 ||
                      fr->format == MNP_PIX_FMT_P010);
    // 三平面（YUV420P / YUV420P10LE）：Y/U/V 原样直传，色度不再 CPU 交错。
    const bool three = (fr->format == MNP_PIX_FMT_YUV420P ||
                        fr->format == MNP_PIX_FMT_YUV420P10);
    if (!two && !three) return;   // 未知布局：宁可不画，也不按猜的步长上传
    if (three && (!fr->planes[1] || !fr->planes[2])) return;
    b->csp = fr->color_space;
    b->range = fr->color_range;
    b->trc = fr->color_trc;
    b->ten_bit = ten;
    b->uv_swap = (fr->format == MNP_PIX_FMT_NV21);
    b->u_scale = 1.0f;
    b->v_scale = 1.0f;
    b->video_w = fr->width;
    b->video_h = fr->height;
    // 【软解直传】低位 10-bit（YUV420P10LE）的 0..1023 在 shader 里乘 bit_scale=64
    // 对齐到 P010 的归一化域；与旧的"CPU 左移 6 位"逐位等价（R16_UNORM 分母都是 65535）。
    // 两平面 P010 已是高位对齐 ⇒ 1。
    b->bit_scale = (fr->format == MNP_PIX_FMT_YUV420P10) ? 64.0f : 1.0f;
    b->three_plane = three ? 1 : 0;
    if (ensure_cpu_textures(b, fr->width, fr->height, ten ? 1 : 0, three ? 1 : 0) != 0) return;
    const int ybpp = ten ? 2 : 1;
    // 亮度面：三平面与两平面的 Y 都是单平面，直接按帧的行距上传（行距 16 对齐时零拷贝）。
    upload_box(b->ctx, b->cpu_ty, (const unsigned char*)fr->planes[0],
               (size_t)fr->stride[0], (size_t)fr->width * ybpp,
               (size_t)fr->height, b->stage);
    if (three) {
        const int cw = (fr->width + 1) / 2, ch = (fr->height + 1) / 2;
        upload_box(b->ctx, b->cpu_tu, (const unsigned char*)fr->planes[1],
                   (size_t)fr->stride[1], (size_t)cw * ybpp, (size_t)ch, b->stage);
        upload_box(b->ctx, b->cpu_tv, (const unsigned char*)fr->planes[2],
                   (size_t)fr->stride[2], (size_t)cw * ybpp, (size_t)ch, b->stage);
    } else {
        upload_box(b->ctx, b->cpu_tc, (const unsigned char*)fr->planes[1],
                   (size_t)fr->stride[1], (size_t)fr->width * ybpp,
                   (size_t)((fr->height + 1) / 2), b->stage);
    }
    b->direct_view = false;
}

int tonemap_mode_of(D3D11Backend* b) {   // 0=关 1=PQ 2=HLG，与 GL 的 gl_apply_tonemap 同规则
    if (!b->tonemap_enabled) return 0;
    if (b->trc == MNP_TRC_PQ) return 1;
    if (b->trc == MNP_TRC_HLG) return 2;
    return 0;
}

void d3d_set_colorspace(void* vctx, int csp, int range, int trc) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b) return;
    // 【P1-2b】TRC 变了 ⇒ 旧峰值估计作废（PQ↔HLG↔SDR 的峰值语义不同）
    if (trc != b->trc) mnp_peak_est_reset(&b->peak_est);
    b->csp = csp;
    b->range = range;
    b->trc = trc;
    // 【P4】HDR 分支的唯一自证：GL 那边有 "TRC: PQ" 这行日志，这边原来一声不响，
    // 于是"tone mapping 没生效"与"生效但算得不一样"两种情况在日志里长得一模一样。
    // 只在 (csp,range,trc) 真的变化时打一行，避免每帧刷屏。
    if (b->csp_logged != (csp * 100000 + range * 100 + trc)) {
        b->csp_logged = csp * 100000 + range * 100 + trc;
        MNP_LOGD_OUT("D3D11", "色彩: csp=%d range=%d trc=%d tonemap_mode=%d peak=%.3f ",
                     csp, range, trc, tonemap_mode_of(b), b->tonemap_peak);
    }
}

void d3d_set_paused(void*, int) {}   // 本后端不做与绘制时序相关的暂停切换（P3/P4 再谈）
void d3d_ensure_config(void*, int, int, int, int, int) {}
void d3d_get_video_textures(void*, unsigned*, unsigned*, unsigned*, unsigned*) {}
void d3d_set_view_mode(void* vctx, int mode) {   // 【P4】三档取景，几何在 video_geometry
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || mode < 0 || mode > 2) return;
    if (b->view_mode == mode) return;
    b->view_mode = mode;
    printf("[D3D11] 画面模式=%d（0=适应 1=填充 2=拉伸）\n", mode);
}
void d3d_set_tonemap_peak(void* vctx, float peak) {   // 【P4】MaxCLL/203，0=按 TRC 默认
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (b) b->tonemap_peak = peak;
}
// 【修改263】D3D11 未实现半分辨率 pass：不提供能力槽（不留空实现）
// ── R-P3b：ASS 字幕层 ──────────────────────────────────────────────
// D3D11 的 UpdateSubresource 对**源行距**有 16 字节对齐要求（libass 的 stride、
// 奇数宽位图的 w*4 都不保证满足），所以行距不合规矩时先搬进一个补齐过的暂存行。
// 这不是"防御性编程"：不搬就是上传失败/错位，而失败点离症状很远，最难查。


// 链上每个碎片 = 一张单通道覆盖度位图 + 一个颜色，逐个上传逐个画。
// 语义逐式照抄 gl_render_subtitles（含丢弃 alpha 字节与 ps_sub 里的 a<0.01 discard）。
// 几何：GL 用 `left = 2·dst_x/priv->width - 1` 那套 NDC，除的是**解码帧尺寸**。
// 不变量（#59）：这个除数必须与 libass 的 ass_set_frame_size **同一个值**，否则字幕
// 按比例朝左上错位（实测不同源时画在上半屏、字号 1/3）。pipeline 在流几何已知处调
// SubtitleRenderer::setSubtitleFrameSize 来保证它，后端不需要知道那个字段。
void d3d_render_subtitles(void* vctx, void* vlist) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    ASS_Image* list = (ASS_Image*)vlist;
    if (!b || b->failed || !list) return;         // 没有字幕链：安静（GL 也一样）
    if (!b->ps_sub || !b->sub_cb) {
        if (b->resources_ready) log_once_no_overlay(b);   // 【修改410】同 slot0：空窗不是失败
        return;
    }
    if (!b->rtv || b->video_w <= 0 || b->video_h <= 0) return;
    // 【复审修复】字幕层可能单独重绘（暂停/按键）；显式绑目标，别依赖上一帧遗留
    b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);

    int dw = 0, dh = 0;
    if (b->host->get_drawable_size) b->host->get_drawable_size(b->host->impl, &dw, &dh);
    if (dw < 2 || dh < 2) return;
    const float sx = (float)dw / (float)b->video_w;
    const float sy = (float)dh / (float)b->video_h;

    const float factor[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    int drawn = 0, skipped = 0;
    b->ctx->VSSetShader(b->vs, nullptr, 0);
    b->ctx->PSSetShader(b->ps_sub, nullptr, 0);
    b->ctx->IASetInputLayout(nullptr);
    b->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    b->ctx->PSSetSamplers(0, 1, &b->samp);
    b->ctx->OMSetBlendState(b->blend_layer, factor, 0xFFFFFFFFu);

    for (ASS_Image* img = list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap) continue;
        if (!b->sub_tex || b->sub_w != img->w || b->sub_h != img->h) {
            if (b->sub_srv) { b->sub_srv->Release(); b->sub_srv = nullptr; }
            if (b->sub_tex) { b->sub_tex->Release(); b->sub_tex = nullptr; }
            D3D11_TEXTURE2D_DESC td;
            memset(&td, 0, sizeof(td));
            td.Width = (UINT)img->w;
            td.Height = (UINT)img->h;
            td.MipLevels = 1;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_DEFAULT;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            if (FAILED(b->dev->CreateTexture2D(&td, nullptr, &b->sub_tex)) || !b->sub_tex) {
                fprintf(stderr, "[D3D11] 字幕纹理创建失败（%dx%d）⇒ 本帧字幕不画\n",
                        img->w, img->h);
                break;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC vd;
            memset(&vd, 0, sizeof(vd));
            vd.Format = DXGI_FORMAT_R8_UNORM;
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipLevels = 1;
            if (FAILED(b->dev->CreateShaderResourceView(b->sub_tex, &vd, &b->sub_srv))) {
                b->sub_srv = nullptr;
                fprintf(stderr, "[D3D11] 字幕 SRV 创建失败 ⇒ 本帧字幕不画\n");
                break;
            }
            b->sub_w = img->w;
            b->sub_h = img->h;
        }
        upload_box(b->ctx, b->sub_tex, (const unsigned char*)img->bitmap,
                   (size_t)img->stride, (size_t)img->w, (size_t)img->h, b->stage);
        const float col[4] = {
            (float)((img->color >> 24) & 0xFF) / 255.0f,
            (float)((img->color >> 16) & 0xFF) / 255.0f,
            (float)((img->color >> 8) & 0xFF) / 255.0f,
            1.0f,
        };
        b->ctx->UpdateSubresource(b->sub_cb, 0, nullptr, col, 0, 0);
        D3D11_VIEWPORT vp;
        memset(&vp, 0, sizeof(vp));
        vp.TopLeftX = (float)img->dst_x * sx;
        vp.TopLeftY = (float)img->dst_y * sy;
        vp.Width = (float)img->w * sx;
        vp.Height = (float)img->h * sy;
        vp.MaxDepth = 1.0f;
        if (vp.Width < 1.0f || vp.Height < 1.0f) { skipped++; continue; }
        b->ctx->RSSetViewports(1, &vp);
        b->ctx->PSSetConstantBuffers(1, 1, &b->sub_cb);
        b->ctx->PSSetConstantBuffers(0, 1, &b->cb);   // [P1-4/377] ps_sub 读 hdr_passthrough
        b->ctx->PSSetShaderResources(3, 1, &b->sub_srv);
        b->ctx->Draw(3, 0);
        drawn++;
    }
    ID3D11ShaderResourceView* nul = nullptr;
    b->ctx->PSSetShaderResources(3, 1, &nul);
    b->ctx->OMSetBlendState(b->blend_opaque, factor, 0xFFFFFFFFu);
    if (!b->sub_logged && (drawn || skipped)) {
        b->sub_logged = true;
        printf("[D3D11] 字幕层：画了 %d 个碎片（跳过 %d），除数 %dx%d → drawable %dx%d\n",
               drawn, skipped, b->video_w, b->video_h, dw, dh);
    }
}

// 【复审修复】HDR 直通的交换链存的是 PQ 码值；截图若按 v/1023*255 输出会明显发暗。
// 这里按 tone map 的同口径还原：PQ EOTF → 203nits 参考白 → gamma2.2。
static unsigned pq_code_to_sdr8(unsigned code10) {
    const float m1 = 0.1593017578125f, m2 = 78.84375f;
    const float c1 = 0.8359375f, c2 = 18.8515625f, c3 = 18.6875f;
    const float e = fminf(fmaxf((float)code10 / 1023.0f, 0.0f), 1.0f);
    const float p = powf(e, 1.0f / m2);
    const float n = fmaxf(p - c1, 0.0f);
    const float d = fmaxf(c2 - c3 * p, 1e-6f);
    const float nits = powf(n / d, 1.0f / m1) * 10000.0f;
    const float v = fminf(fmaxf(nits / 203.0f, 0.0f), 1.0f);
    return (unsigned)lroundf(powf(v, 1.0f / 2.2f) * 255.0f);
}

int d3d_save_screenshot(void* vctx, const char* path, int dw, int dh) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !b->swap || dw < 1 || dh < 1) return -1;
    ID3D11Texture2D* back = nullptr;
    if (FAILED(b->swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back)) || !back)
        return -1;
    D3D11_TEXTURE2D_DESC td;
    back->GetDesc(&td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(b->dev->CreateTexture2D(&td, nullptr, &st)) || !st) { back->Release(); return -1; }
    b->ctx->CopyResource(st, back);        // 与 GL 侧同语义：swap **之前**取像素
    D3D11_MAPPED_SUBRESOURCE mp;
    memset(&mp, 0, sizeof(mp));
    HRESULT hr = b->ctx->Map(st, 0, D3D11_MAP_READ, 0, &mp);
    if (FAILED(hr)) { st->Release(); back->Release(); return -1; }
    FILE* fp = fopen(path, "wb");
    if (!fp) { b->ctx->Unmap(st, 0); st->Release(); back->Release(); return -1; }
    fprintf(fp, "P6\n%d %d\n255\n", (int)td.Width, (int)td.Height);
    // D3D 的回读是**左上原点**（GL 是左下）⇒ 这里不翻转，翻转留在 GL 后端里
    const bool ten = (td.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    for (UINT y = 0; y < td.Height; ++y) {
        const unsigned char* row = (const unsigned char*)mp.pData + (size_t)y * mp.RowPitch;
        for (UINT x = 0; x < td.Width; ++x) {
            const unsigned char* px = row + (size_t)x * 4;
            if (ten) {
                // [P1-4] R10G10B10A2：位域 R=0..9 G=10..19 B=20..29；转 8-bit 供 PPM
                const unsigned long v = (unsigned long)px[0] | ((unsigned long)px[1] << 8) |
                                        ((unsigned long)px[2] << 16) | ((unsigned long)px[3] << 24);
                unsigned r, g, bl;
                if (b->swap_hdr10) {
                    r = pq_code_to_sdr8((unsigned)(v & 0x3FFu));
                    g = pq_code_to_sdr8((unsigned)((v >> 10) & 0x3FFu));
                    bl = pq_code_to_sdr8((unsigned)((v >> 20) & 0x3FFu));
                } else {
                    r = (unsigned)(v & 0x3FFu) * 255u / 1023u;
                    g = (unsigned)((v >> 10) & 0x3FFu) * 255u / 1023u;
                    bl = (unsigned)((v >> 20) & 0x3FFu) * 255u / 1023u;
                }
                fputc((int)r, fp); fputc((int)g, fp); fputc((int)bl, fp);
            } else {
                fputc(px[2], fp); fputc(px[1], fp); fputc(px[0], fp);   // B8G8R8A8
            }
        }
    }
    fclose(fp);
    b->ctx->Unmap(st, 0);
    st->Release();
    back->Release();
    return 0;
}

// 渲染侧适配器名。这条路径上"渲染设备就是解码设备"（attach 里 AddRef 的就是帧自带的
// 那个 device），所以这里查出来的卡必然与 [DECODE] 那行一致——**但管线的校验要拿到
// 两个可比字符串**，不能听我说"构造上相同"（修改129 就是这么漏掉的）。
const char* d3d_adapter_name(void* vctx) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    return b->adapter_name.empty() ? "" : b->adapter_name.c_str();
}

const char* d3d_name(void) { return "Direct3D11"; }

GpuApi* gpu_api_create_d3d11_impl(void) {
    D3D11Backend* b = new D3D11Backend();
    GpuApi* a = (GpuApi*)calloc(1, sizeof(GpuApi));
    if (!a) { delete b; return nullptr; }
    a->init = d3d_init;
    a->upload_frame = d3d_upload_frame;
    a->render = d3d_render;
    a->render_subtitles = d3d_render_subtitles;
    a->set_paused = d3d_set_paused;
    a->ensure_config = d3d_ensure_config;
    a->get_video_textures = d3d_get_video_textures;
    a->set_colorspace = d3d_set_colorspace;
    a->set_view_mode = d3d_set_view_mode;
    a->set_tonemap_peak = d3d_set_tonemap_peak;
    a->set_render_scale = nullptr;   // 【修改263】无实现；能力槽为 NULL
    a->save_screenshot = d3d_save_screenshot;
    a->interop_present = nullptr;         // 本后端不需要跨 API 共享（这正是它的目的）
    a->present_hw_frame = d3d_present_hw_frame;
    a->adapter_name = d3d_adapter_name;
    a->vsync_ns = d3d_vsync_ns;      // 【#104】问 DWM 要精确合成栅格；GL/Vulkan 后端不设此槽
    a->video_pass_ms = d3d_video_pass_ms;   // 【#61】本后端自己量，不再让 GL 的 getter 读我的 priv
    a->swap = d3d_swap;                   // 【R-P2b】present 归后端，由管线在 dump/截图之后调
    a->take_fault = d3d_take_fault;       // 【修改269】Present 失败（设备移除/TDR）上报
    a->draw_rgba_layer = d3d_draw_rgba_layer;   // 【R-P3a】OSD/进度条/频谱
    a->destroy = d3d_destroy;
    a->get_name = d3d_name;
    a->priv = b;
    return a;
}

}  // namespace

extern "C" GpuApi* gpu_api_create_d3d11(void) { return gpu_api_create_d3d11_impl(); }

#else   // 非 Windows：符号要有，但恒 NULL ⇒ 上层按"能力不在"回退

extern "C" GpuApi* gpu_api_create_d3d11(void) { return nullptr; }

#endif  // _WIN32
