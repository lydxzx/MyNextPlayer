// D3D11 视频 pass 与共享绘制 helper（自 d3d11_renderer.cpp 迁出）。
// 本 TU 只负责"帧 -> PS 参数 -> 资源绑定 -> 绘制"；设备/交换链/覆盖层/呈现各自独立。
#ifdef _WIN32

#include "d3d11_renderer_internal.h"
#include "d3d11_srv_cache.h"
#include "core/config/mnp_env.h"
#include "pipeline/startup_probe.h"
#include "util/log.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_d3d11va.h>
#include <libavutil/pixdesc.h>
}

namespace {
// 逐帧重复的错误限流（AGENTS 规则 4/7）：同一失败首 3 条照发，其后每 30s
// 发一条带 suppressed=N 的摘要，避免拖拽/坏片源期间按帧刷屏。
struct FrameErrGate {
    int shown = 0, sup = 0;
    unsigned long long last_ms = 0;
    // 返回 true=本条要发；*sup_out 为该条要带的 suppressed 计数（首 3 条恒 0）。
    bool pass(int* sup_out) {
        const unsigned long long now = GetTickCount64();
        if (shown < 3) {
            ++shown;
            last_ms = now;
            *sup_out = 0;
            return true;
        }
        if (now - last_ms >= 30000) {
            last_ms = now;
            *sup_out = sup;
            sup = 0;
            return true;
        }
        ++sup;
        *sup_out = -1;
        return false;
    }
};
}  // namespace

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
    MNP_LOGW_ERR("D3D11", "overlay.unavailable scope=osd,progress,spectrum,subtitle "
                 "action=video_only");
}
void fill_params(D3D11Backend* b, PsParams& p) {
    memset(&p, 0, sizeof(p));
    const bool limited = (b->range == MNP_RANGE_LIMITED);
    // 值域常数按位深分开，与 GL 的 kRange8*/kRange10* 逐字同表。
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
    // tone mapping 模式判定与 GL 的 gl_apply_tonemap **逐式相同**：SDR 源恒 0，
    // HDR 源默认启用，MNP_TONEMAP=0 关。peak 原样传（0 让着色器按 TRC 取默认）。
    p.tonemap_mode = (float)tonemap_mode_of(b);
    p.tonemap_peak = b->tonemap_peak;
    // 一个**视频像素**在纹理 UV 上的步长（解码纹理按宏块对齐时 u/v_scale≠1）
    p.y_texel[0] = b->u_scale / (float)(b->video_w > 0 ? b->video_w : 1);
    p.y_texel[1] = b->v_scale / (float)(b->video_h > 0 ? b->video_h : 1);
    p.sharpen = b->sharpen_amount;
    // MNP_SCALE：源尺寸 + 开关（scale_ratio 由 render 按实际几何填）
    p.video_size[0] = (float)(b->video_w > 0 ? b->video_w : 1);
    p.video_size[1] = (float)(b->video_h > 0 ? b->video_h : 1);
    p.scale_lanczos = b->scale_lanczos_enabled;
    p.dither = b->dither_enabled;   // MNP_DITHER
    p.chroma_cr = b->chroma_cr_enabled;   // MNP_CHROMA（输出高度门控在 draw_current 里覆盖）
    p.deband = b->deband_enabled;   // MNP_DEBAND
    p.linear_light = b->linear_light_enabled;   // MNP_LINEAR_LIGHT
    p.scale_lanczos3 = b->scale_lanczos3_enabled;   // MNP_SCALE=lanczos3
    p.src_2020 = (b->csp == MNP_CSP_BT2020) ? 1 : 0;   //
    p.gamut_mode = b->gamut_mode_enabled;   // MNP_GAMUT
    p.tm_curve = b->tm_curve;               // MNP_TONEMAP_CURVE
    p.probe = 0;                            // 正常绘制不是 probe
    // 【软解直传】CPU 三平面帧的取样系数与取色度方式（由上传路径设置；硬件/两平面帧为 1/0）
    p.bit_scale = b->bit_scale;
    p.three_plane = b->three_plane;
    p.scale_2pass = 0;                      // 由 draw_current 按条件置 1
    p.hdr_passthrough = (b->hdr_passthrough_active && b->swap_hdr10) ? 1 : 0;
    p.out_lsb = b->swap_10bit ? (1.0f / 1023.0f) : (1.0f / 255.0f);
    // 没有 MaxCLL 时用直方图估计的源峰值（只对 PQ 源）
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
            // 同 pts 比色的残差仍是 max|Δ|=2 ⇒ 那点残差**不是矩阵**，是采样相位（后续的活）。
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
            static FrameErrGate g_tex;
            int sup = -1;
            if (g_tex.pass(&sup)) {
                if (sup > 0) {
                    MNP_LOGE_ERR("D3D11", "cpu.texture.create_failed plane=%s w=%d h=%d suppressed=%d",
                                 want[i].name, want[i].w, want[i].h, sup);
                } else {
                    MNP_LOGE_ERR("D3D11", "cpu.texture.create_failed plane=%s w=%d h=%d",
                                 want[i].name, want[i].w, want[i].h);
                }
            }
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
        static FrameErrGate g_srv;
        int sup = -1;
        if (g_srv.pass(&sup)) {
            if (sup > 0) {
                MNP_LOGE_ERR("D3D11", "cpu.texture.srv_failed suppressed=%d", sup);
            } else {
                MNP_LOGE_ERR("D3D11", "cpu.texture.srv_failed");
            }
        }
        return -1;
    }
    b->cpu_w = w;
    b->cpu_h = h;
    b->cpu_ten = ten_bit;
    b->cpu_three = three_plane;
    MNP_LOGD_OUT("D3D11", "CPU 帧纹理就绪 %dx%d ten_bit=%d three_plane=%d",
                 w, h, ten_bit, three_plane);
    return 0;
}

int bind_frame(D3D11Backend* b, AVFrame* f) {
    ID3D11Texture2D* tex = (ID3D11Texture2D*)f->data[0];
    const int slice = (int)(intptr_t)f->data[1];
    if (!tex) return -1;
    // 同管线换台：帧必须来自渲染端绑定的那个设备。换源时设备复用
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
                    MNP_LOGW_ERR("D3D11", "frame.device_mismatch reason=renderer_bound_to_other_device "
                                 "action=skip_frame");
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
    // 缓存命中 ⇒ 解码 SRV 已在，直接复用。判据见 d3d11_srv_cache.h：里面必须带
    // direct_view——CPU 帧路径（软解/降级帧）会把它置 false 而不动键，只比键的话
    // "SW 帧之后又回到同一张解码纹理"会命中，于是这一帧拿 cpu_srv 去画（或直接丢帧）。
    if (jishi::gfx::d3d11SrvCacheHit(b->direct_view, b->tex_key, (void*)tex,
                                     b->slice_key, slice,
                                     b->srv_y != nullptr, b->srv_c != nullptr)) {
        return 0;
    }

    release_views(b);
    const DXGI_FORMAT fy = b->ten_bit ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT fc = b->ten_bit ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    // 解码纹理的绑定标志决定能不能直接建 SRV；不能就得退回 interop/CPU
    D3D11_TEXTURE2D_DESC td;
    tex->GetDesc(&td);
    if (!(td.BindFlags & D3D11_BIND_SHADER_RESOURCE)) {
        if (!b->bind_fail_logged) {
            b->bind_fail_logged = true;
            MNP_LOGW_ERR("D3D11", "frame.bindflags_no_srv bind=0x%x "
                    "reason=decoder_texture_not_shader_resource action=skip_frame",
                    td.BindFlags);
        }
        return -1;
    }
    if ((int)td.ArraySize < slice + 1) {
        if (!b->bind_fail_logged) {
            b->bind_fail_logged = true;
            MNP_LOGW_ERR("D3D11", "frame.slice_out_of_range slice=%d array=%u action=skip_frame",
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
        static FrameErrGate g_plane_srv;
        int sup = -1;
        if (g_plane_srv.pass(&sup)) {
            if (sup > 0) {
                MNP_LOGE_ERR("D3D11", "平面 SRV 创建失败 tex=%ux%u array=%u fmt=%u slice=%d "
                             "bind=0x%x action=skip_frame suppressed=%d",
                             td.Width, td.Height, td.ArraySize, td.Format, slice,
                             td.BindFlags, sup);
            } else {
                MNP_LOGE_ERR("D3D11", "平面 SRV 创建失败 tex=%ux%u array=%u fmt=%u slice=%d "
                             "bind=0x%x action=skip_frame",
                             td.Width, td.Height, td.ArraySize, td.Format, slice,
                             td.BindFlags);
            }
        }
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
    GpuVideoRect r = gpu_video_rect(0.0f, 0.0f, (float)dw, (float)dh,
                                    (float)vw, (float)vh, mode);
    if (mode == 1) {
        *x = 0.0f; *y = 0.0f; *w = (float)dw; *h = (float)dh;
        uvwin[0] = r.u0; uvwin[1] = r.v0;
        uvwin[2] = r.u1 - r.u0; uvwin[3] = r.v1 - r.v0;
        return;
    }
    *x = r.x; *y = r.y; *w = r.w; *h = r.h;
    uvwin[0] = 0.0f; uvwin[1] = 0.0f; uvwin[2] = 1.0f; uvwin[3] = 1.0f;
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
        // 【新后端必须有自证行】教训：GL 有 "GL_ARB_timer_query 可用/不可用"，
        // D3D11 一声不响时，"没接"与"接了但这台机器不支持"在日志里长得一模一样。
        MNP_LOGD_ERR("D3D11", "gpu_timing.timestamp_query %s slots=%d",
                     b->dq_state_ == 1 ? "可用"
                                       : (knob_off ? "不可用（MNP_GPU_TIMING=0）"
                                                   : "不可用（触发口径回退整圈耗时）"),
                     kDqSlots);
    }
    if (b->dq_state_ != 1) return 0;
    if (b->dq_pending_ >= kDqSlots) {
        // 环满 = 查询一直没回收动 ⇒ 读数停在最后一次均值上不再更新。这是"计时静默失效"，
        // 说一次比不说强（那条"新后端必须有自证行"的同族）。
        if (!b->dq_stall_warned_) {
            b->dq_stall_warned_ = true;
            MNP_LOGW_ERR("D3D11", "计时环满 pending=%d reason=queries_not_collected "
                         "action=gpums_frozen", kDqSlots);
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
    // 同一类：想检查一个不存在的成员，念头本身在编译期就被否证。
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

// 峰值估计的 probe 目标：64x36 RGBA8 可渲染纹理 + 读回 staging。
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
        MNP_LOGW_ERR("D3D11", "peak.probe_failed hr=0x%08lx action=disabled",
                     (unsigned long)hr);
        if (b->probe_stage) { b->probe_stage->Release(); b->probe_stage = nullptr; }
        if (b->probe_rtv) { b->probe_rtv->Release(); b->probe_rtv = nullptr; }
        if (b->probe_tex) { b->probe_tex->Release(); b->probe_tex = nullptr; }
        b->probe_failed = 1;
        return -1;
    }
    return 0;
}

// 两遍 scaler 中间层：R10G10B10A2（10-bit，别落 8-bit）+ 16 字节 CB。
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
        MNP_LOGW_ERR("D3D11", "scale.2pass_intermediate_failed hr=0x%08lx action=fallback_single_pass",
                     (unsigned long)hr);
        if (b->h_srv) { b->h_srv->Release(); b->h_srv = nullptr; }
        if (b->h_rtv) { b->h_rtv->Release(); b->h_rtv = nullptr; }
        if (b->h_tex) { b->h_tex->Release(); b->h_tex = nullptr; }
        b->h_failed = 1;
        return -1;
    }
    b->h_w = w;
    b->h_h = h;
    MNP_LOGD_OUT("D3D11", "scale.2pass_intermediate_ready w=%d h=%d", w, h);
    return 0;
}

int draw_current(D3D11Backend* b) {    if (!b || b->failed || !b->dev || !b->ctx) return -1;   // 设备还没建（一帧都没来过）
    int dw = 0, dh = 0;
    if (b->host->get_drawable_size) b->host->get_drawable_size(b->host->impl, &dw, &dh);
    if (dw < 2 || dh < 2) return -1;
    // 三个一次性点把首帧的"第一次画"切成三段：进入 draw（前面是 SRV/几何准备）、
    // 交换链建好、本帧画完。只有第一段能归到"上层"，第二段才能归到 DXGI/DWM。
    static bool t_enter_tick = false;
    if (!t_enter_tick) { t_enter_tick = true; mnpStartupProbeTick("first_draw_enter"); }
    if (ensure_swapchain(b, dw, dh) != 0) {
        // 交换链重建失败（模态拖拽中 DWM/驱动忙、尺寸瞬变）只丢这一帧。
        // 旧实现置 b->failed=true 是永久的：之后 draw/present 全部早退 ⇒ 画面
        // 冻结、空格键的图标也再也没有一次重绘（用户现场"控制栏失效"即此）。
        return -1;
    }
    // passthrough active: PQ frames use HDR10 color space, SDR/HLG switch back to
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
                    MNP_LOGI_OUT("D3D11", "swapchain.colorspace_changed mode=%s",
                                 want_hdr_cs ? "hdr10_pq" : "sdr_srgb");
                }
                sc3->Release();
            }
        }
    }
    // 首帧那 ~120ms 到底是不是"建交换链"：`交换链就绪` 这行是**懒建**的（init 时
    // 只说"设备/交换链待首帧"），所以它天然落在第一帧的 render 里。两个一次性打点把
    // 首帧拆成 交换链 / 其余准备+绘制 两段，不必再靠猜。
    static bool t_swapchain_tick = false;
    if (!t_swapchain_tick) { t_swapchain_tick = true; mnpStartupProbeTick("first_swapchain_ready"); }
    // 画下一帧之前先等"上一帧已送到显示"。没启用（默认）时句柄为空，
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
    if (!sy || !sc) return -1;   // 没有视频层：本帧不能算绘制成功

    float vx, vy, vw, vh, uvwin[4];
    video_geometry(dw, dh, b->video_w, b->video_h, b->view_mode,
                   &vx, &vy, &vw, &vh, uvwin);

    PsParams p;
    fill_params(b, p);
    // 按输出高度门控：4K 原生输出自动退回双线性（§16.4 的 4ms 预算）
    p.chroma_cr = (b->chroma_cr_enabled &&
                   (b->chroma_max_h <= 0 || dh <= b->chroma_max_h)) ? 1 : 0;
    p.uv_win[0] = uvwin[0]; p.uv_win[1] = uvwin[1];
    p.uv_win[2] = uvwin[2]; p.uv_win[3] = uvwin[3];
    // lanczos 的核宽按"显示像素 / 源像素"；fill 模式源窗口被裁，
    // 按裁剪后的源尺寸算（与 GL 的 fill 分支同义）。
    const float src_w = (float)(b->video_w > 0 ? b->video_w : 1)
                      * (uvwin[2] > 0.0f ? uvwin[2] : 1.0f);
    const float src_h = (float)(b->video_h > 0 ? b->video_h : 1)
                      * (uvwin[3] > 0.0f ? uvwin[3] : 1.0f);
    p.scale_ratio[0] = src_w > 0.0f ? (float)vw / src_w : 1.0f;
    p.scale_ratio[1] = src_h > 0.0f ? (float)vh / src_h : 1.0f;
    // 两遍可分离 scaler 的启用条件：放大 + 输出高度门控 + shader/资源就绪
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
    const int dq = dq_begin(b);   // 计时起点：包 H pass + 视频 pass（与 GL 同段）
    // 两遍 scaler 的水平遍：先写中间层（目标宽 × 源高），主 pass 再垂直 6 taps。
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
    // HDR 峰值估计：PQ 源、45 帧一次，把视频 pass 画到 64x36 再读回。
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
                    MNP_LOGI_OUT("D3D11", "peak.estimate_initial nits=%.0f units203=%.3f",
                                 b->peak_est.peak_203 * 203.0f, b->peak_est.peak_203);
                } else {
                    MNP_LOGD_OUT("D3D11", "peak.estimate_update nits=%.0f units203=%.3f",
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
    {   // 【启动分段计时】首帧 GPU 命令已录进上下文（draw 结束、查询收尾/解绑之前）
        static bool t_submit_tick = false;
        if (!t_submit_tick) { t_submit_tick = true; mnpStartupProbeTick("first_draw_submit"); }
    }
    if (dq) dq_end(b);            // 只有关了才 End（否则 End 会落进别人的作用域）
    dq_collect(b);                // 回收每帧都试，与"本帧有没有开新查询"无关
    ID3D11ShaderResourceView* nul[2] = { nullptr, nullptr };
    b->ctx->PSSetShaderResources(0, 2, nul);   // 别把解码纹理挂在管线上带走
    static bool t_done_tick = false;
    if (!t_done_tick) { t_done_tick = true; mnpStartupProbeTick("first_draw_done"); }
    // Present 不在这里：管线约定"截图/dump 在 swap 之前取像素"，而 FLIP_DISCARD
    // 的后备帧在 Present 之后内容未定义 ⇒ 绘制到此为止，呈现由 swap 槽触发。
    return b->failed ? -1 : 0;
}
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
    D3D11_RASTERIZER_DESC rd;
    memset(&rd, 0, sizeof(rd));
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    if (FAILED(b->dev->CreateRasterizerState(&rd, &b->rs_scissor))) return -1;
    return 0;
}

// 视频 pass 不叠层：显式回到"不混合"，别继承上一层留下的状态
void apply_opaque_blend(D3D11Backend* b) {
    if (!b->blend_opaque) return;
    const float f[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    b->ctx->OMSetBlendState(b->blend_opaque, f, 0xFFFFFFFFu);
}
int tonemap_mode_of(D3D11Backend* b) {   // 0=关 1=PQ 2=HLG，与 GL 的 gl_apply_tonemap 同规则
    if (!b->tonemap_enabled) return 0;
    if (b->trc == MNP_TRC_PQ) return 1;
    if (b->trc == MNP_TRC_HLG) return 2;
    return 0;
}


#endif  // _WIN32
