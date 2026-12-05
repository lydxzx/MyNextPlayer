// D3D11 着色器源码（自 d3d11_renderer.cpp 迁出）。
// 独立 TU 的目的：后端主文件不再同时承载 HLSL 文本、资源与呈现逻辑。
#ifdef _WIN32

extern const char g_d3d11_hlsl[];

const char g_d3d11_hlsl[] = R"HLSL(
struct PSIn { float4 pos : SV_Position; float2 uv : TEX0; };
cbuffer CB : register(b0) {
    float y_bias; float y_scale; float c_bias; float c_scale;
    float4 m0; float4 m1; float4 m2;   // YUV→RGB 矩阵的三行（xyz 有效）
    float uv_swap; float u_scale; float v_scale; float pad0;
    // 画面模式的取景框：xy = 起点(u,v)，zw = 跨度(du,dv)，单位是**有效画面**
    //（0..1，再乘 u_scale/v_scale 收到纹理的有效区）。letterbox 用满 (0,0,1,1)，
    // 填充/拉伸把视口铺满整个目标、改由这块窗口决定采样到哪一段——GL 那边是靠
    // 顶点超出裁剪面被裁掉，D3D11 的视口不许越出目标，所以等价改写成了 uv 窗口。
    float4 uv_win;
    // HDR：mode 0=关 1=PQ 2=HLG（与 GL 的 tonemap_mode 同编号），peak = MaxCLL/203
    //（0 ⇒ 着色器里按 TRC 用默认 49.26 / 4.926，与 GL 同规则）
    float tonemap_mode; float tonemap_peak; float pad2; float pad3;
    // MNP_SHARP：y_texel=纹理 UV 上的一个视频像素步长；sharpen=0 关
    float2 y_texel; float sharpen; float pad4;
    // MNP_SCALE：video_size=源像素尺寸；scale_ratio=显示/源；0=bilinear
    float2 video_size; float2 scale_ratio;
    int scale_lanczos; float pad5; float pad6; float pad7;
    // 8-bit 输出 dither（MNP_DITHER，默认开；=0 关）
    // chroma_cr：色度上采样 1=Catmull-Rom（默认）0=bilinear（复用原 pad8 槽位）
    int dither; int chroma_cr; int deband; int linear_light;
    // scale_lanczos3 单独占一行（保持 cbuffer 与 PsParams 逐 16 字节对齐）
    int scale_lanczos3; float pad9; float pad10; float pad11;
    // src_2020（源是 BT.2020）+ gamut_mode（0=关 1=矩阵+裁剪 2=矩阵+保亮度压缩）
    int src_2020; int gamut_mode; float pad12; float pad13;
    // MNP_TONEMAP_CURVE：0=bt2390 1=reinhard 2=hable 3=mobius
    int tm_curve; float pad14; float pad15; float pad16;
    // probe=1：只输出源 PQ 信号（64x36 峰值估计用，不画屏）
    // 【软解直传】bit_scale=采样值对齐系数（YUV420P10LE 低位 10-bit → 64，P010 高位 → 1）；
    // three_plane=1 时色度从 t5/t6 两张 R 纹理各取一路（不再 CPU 交错成 RG）
    int probe; float bit_scale; int three_plane; float pad19;
    // 两遍 scaler：1=亮度从 hscale 中间层取（只做垂直 6 taps）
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
// 两遍 scaler 的水平遍中间层（单切片Texture2D SRV 绑到 t4）
Texture2D<float4> thy : register(t4);   // R10G10B10A2：r=Y g=Cb b=Cr

// ── lanczos2 缩放：逐式照抄 gl_renderer.c 的 lanczos2/sampleYLuma/sampleChroma ──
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
// 两遍可分离：水平遍已写进 thy（目标宽 × 源高），这里只做垂直 6 taps。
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
// Catmull-Rom 核（a=-0.5）+ 色度 4x4 上采样（与 GL 逐式相同）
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

// 有序 dither：Bayer 4x4，±0.5 LSB。只用于 8-bit 输出。
float bayer4(float2 p) {
    int2 i = int2(p) & 3;
    int idx = i.y * 4 + i.x;
    static const float m[16] = {0.0,8.0,2.0,10.0,12.0,4.0,14.0,6.0,
                                3.0,11.0,1.0,9.0,15.0,7.0,13.0,5.0};
    return (m[idx] + 0.5) / 16.0 - 0.5;
}

// ── HDR tone mapping：以下四个函数逐字照抄 gl_renderer.c 的 PQ/HLG/BT.2390 实现 ──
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
// SDR UI (OSD/subtitle/control bar) inside an HDR10 surface: sRGB→linear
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
// tone mapping 曲线（MNP_TONEMAP_CURVE），与 GL 侧逐式一致：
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
// 保亮度色域压缩（HDR 路径）：矩阵后 <0 的通道按亮度不变拉回（与 GL 同式）
float3 compressGamutLinear(float3 c) {
    float lum = dot(c, float3(0.2126, 0.7152, 0.0722));
    float mn = min(c.r, min(c.g, c.b));
    if (mn >= 0.0 || lum <= 1e-5) return c;
    float s = min(lum / max(lum - mn, 1e-5), 1.0);
    return float3(lum, lum, lum) + (c - float3(lum, lum, lum)) * s;
}
// 色度两遍：水平 CR 在 H 遍（写中间层 G/B），这里只做垂直 4 taps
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
    // 两遍可分离（MNP_SCALER=2pass）：水平已在 hscale 遍做完
    if (scale_2pass != 0) {
        y = sampleYLuma2P(vuv);
    } else if (scale_lanczos3 != 0 && scale_ratio.x >= 1.0 && scale_ratio.y >= 1.0) {
        y = sampleYLumaL3(vuv);
    }
    // 【软解直传】低位 10-bit（YUV420P10LE）按 bit_scale=64 对齐到 P010 的归一化域；
    // 两平面 P010/8-bit 为 1。放在缩放之后：线性滤波与缩放对系数不敏感。
    y *= bit_scale;
    // 亮度 unsharp（与 gl_renderer.c 同一算法/同一权重）：3x3 高斯
    // 1-2-1/16 模糊只在 Y 上做，强度由 MNP_SHARP 控制。DC 增益为 0（权重和为 1）。
    y = y * y_scale + y_bias;
    // 线性光缩放：非 1:1 且 SDR 时，亮度域做 gamma 解码→加权→再编码。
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
    // 峰值估计 probe：直接输出源 PQ 信号（不做 2020→709 / tone map）
    if (probe != 0) return float4(saturate(rgb), 1.0);
    // SDR 的 BT.2020 源此前没有 2020->709 转换（只 HDR 路径有）
    if (src_2020 != 0 && tonemap_mode < 0.5 && gamut_mode > 0) {
        rgb = gamut2020To709(rgb);
    }
    // HDR tone mapping（PQ/HLG → SDR；BT.2390 EETF + 2020→709 色域），逐式照抄 GL。
    // 唯一必须小心的是那次矩阵写法：GLSL 的 mat3(...) 按**列**主序填，GL 里那串
    // 1.6605,-0.1246,-0.0182, -0.5876,1.1329,-0.1006, -0.0728,-0.0083,1.1187 是三**列**；
    // HLSL 的 dot 组合要按**行**写 ⇒ 这里必须转置着写，写错的症状是"颜色有点不对"而不是崩。
    if (tonemap_mode > 0.5 && hdr_passthrough != 0) {
        // passthrough: source PQ signal (BT.2020) straight to the 10-bit HDR10 swapchain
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
        // MNP_GAMUT=2：保亮度压缩越界色度（不把负通道硬裁成 0）
        if (gamut_mode == 2) lin = compressGamutLinear(lin);
        // 守卫用 >0（<1 的合法峰值不能被当"未设置"吞掉）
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
            // Reinhard/Hable/Mobius：曲线作用在归一化 PQ 域，再按 pq203 缩放
            float3 sig = tonemapCurve(xq) * pq203;
            rgb = pow(saturate(pqEotf(sig) * 49.26), 1.0 / 2.2);
        }
    }
    // 8-bit 输出 dither（正值域，gamma 编码之后加）
    // 梯度门控：平坦区保抖动破条带，细节区把幅度压到 0（不额外加噪）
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

// 覆盖层：一张 RGBA8 位图按 alpha 混合叠上去。顶点着色器与视频共用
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

// ASS 字幕：libass 给的是**单通道覆盖度位图** + 一个颜色，语义必须与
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
// 两遍可分离 scaler 的**水平遍**（独立入口点 + 自己的 cbuffer）：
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

#endif  // _WIN32
