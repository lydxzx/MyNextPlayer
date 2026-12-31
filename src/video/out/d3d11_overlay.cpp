// D3D11 覆盖层：RGBA 层（OSD/控制栏）、字幕层、截图回读（自 d3d11_renderer.cpp 迁出）。
#ifdef _WIN32

#include "d3d11_renderer_internal.h"
#include "util/log.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

extern "C" {
#include <ass/ass.h>
}

namespace {
// 逐帧重复的错误限流（AGENTS 规则 4/7）：同一失败首 3 条照发，其后每 30s
// 发一条带 suppressed=N 的摘要（字幕纹理/SRV 建失败会按帧重试）。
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

// 统一覆盖层合成入口（GpuApi::draw_overlay_layer 的 D3D11 实现）：
// 纯搬移——按 slot 把既有像素式叠加层矩形（与原 renderer.cpp::layerRect 逐式相同）
// 算好后转发既有 d3d_draw_rgba_layer；混合公式 / 绘制顺序 / 几何 / 值域 /
// 脏区语义一律不动。slot: 0=OSD 顶栏 1=进度条 2=频谱（与 draw_rgba_layer 同族编号）。
void d3d11_draw_overlay_layer(void* vctx, int slot, const unsigned char* bitmap,
                              int bitmap_w, int bitmap_h, int video_w, int video_h,
                              int dirty) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || !bitmap || bitmap_w <= 0 || bitmap_h <= 0 ||
        video_w <= 0 || video_h <= 0) return;
    int dw = 0, dh = 0;
    if (b->host && b->host->get_drawable_size)
        b->host->get_drawable_size(b->host->impl, &dw, &dh);
    if (dw < 2 || dh < 2) return;

    // 像素式矩形（drawable 像素、左上原点）：宽 = drawable_w * bw / 窗口宽，
    // 高 = drawable_h * bh / 窗口高。窗口宽≠drawable 时同样各向异性拉伸——照抄原行为，
    // 不为"与 GL 统一"而改几何。
    const float w_px = (float)dw * (float)bitmap_w / (float)video_w;
    const float h_px = (float)dh * (float)bitmap_h / (float)video_h;
    float x = 0.0f, y = 0.0f, rw = w_px, rh = h_px;
    switch (slot) {
    case 0:  // kLayerTop：OSD 顶栏贴顶
        y = 0.0f;
        break;
    case 1:  // kLayerBottom：进度条满宽贴底
        rw = (float)dw;
        y = (float)dh - h_px;
        break;
    case 2:  // kLayerBottomLeft：频谱贴左下，进度条(10)+间隙(4) 上方 14px
        y = (float)dh - h_px - (float)dh * (14.0f / (float)video_h);
        break;
    case 3:  // 位图字幕层（PGS/VobSub 合成画布）：全屏铺满 drawable
        rw = (float)dw;
        rh = (float)dh;
        break;
    default:
        return;
    }
    // 频谱槽既有实现每帧重传位图（dirty 恒 1），与搬之前一致。
    const int layer_dirty = (slot == 2) ? 1 : dirty;
    d3d_draw_rgba_layer(vctx, bitmap, bitmap_w, bitmap_h,
                        x, y, rw, rh, layer_dirty, slot);
}

void d3d_draw_rgba_layer(void* vctx, const unsigned char* rgba, int w, int h,
                         float x, float y, float rw, float rh, int dirty, int slot) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    if (!b || b->failed || !rgba || w <= 0 || h <= 0 || rw < 1.0f || rh < 1.0f) return;
    if (slot < 0 || slot >= kMaxLayers) slot = 0;
    if (!b->ps_layer) {
        // 资源还没建（设备没到位）不是"不可用"：静默等，别把空窗写成降级说明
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
            MNP_LOGE_ERR("D3D11", "overlay.texture_create_failed slot=%d w=%d h=%d action=layer_dropped",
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
            MNP_LOGE_ERR("D3D11", "overlay.srv_create_failed action=layer_dropped");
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
    // overlay shaders read hdr_passthrough from b0: bind it explicitly (the video
    // pass normally leaves it bound, but a frame with no video layer must not read stale state).
    b->ctx->PSSetConstantBuffers(0, 1, &b->cb);
    b->ctx->PSSetShaderResources(2, 1, &L.srv);
    b->ctx->Draw(3, 0);
    ID3D11ShaderResourceView* nul = nullptr;
    b->ctx->PSSetShaderResources(2, 1, &nul);
    b->ctx->OMSetBlendState(b->blend_opaque, factor, 0xFFFFFFFFu);
}
void d3d_render_subtitles(void* vctx, void* vlist) {
    D3D11Backend* b = (D3D11Backend*)vctx;
    ASS_Image* list = (ASS_Image*)vlist;
    if (!b || b->failed || !list) return;         // 没有字幕链：安静（GL 也一样）
    if (!b->ps_sub || !b->sub_cb) {
        if (b->resources_ready) log_once_no_overlay(b);   // 同 slot0：空窗不是失败
        return;
    }
    if (!b->rtv || b->video_w <= 0 || b->video_h <= 0) return;
    // 【复审修复】字幕层可能单独重绘（暂停/按键）；显式绑目标，别依赖上一帧遗留
    b->ctx->OMSetRenderTargets(1, &b->rtv, nullptr);

    int dw = 0, dh = 0;
    if (b->host->get_drawable_size) b->host->get_drawable_size(b->host->impl, &dw, &dh);
    if (dw < 2 || dh < 2) return;
    GpuVideoRect rect = gpu_video_rect(0.0f, 0.0f, (float)dw, (float)dh,
                                       (float)b->video_w, (float)b->video_h,
                                       b->view_mode);
    const float sx = rect.w / (float)b->video_w;
    const float sy = rect.h / (float)b->video_h;
    D3D11_RECT clip = {0, 0, (LONG)dw, (LONG)dh};
    b->ctx->RSSetScissorRects(1, &clip);
    b->ctx->RSSetState(b->rs_scissor);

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
                static FrameErrGate g_sub_tex;
                int sup = -1;
                if (g_sub_tex.pass(&sup)) {
                    if (sup > 0) {
                        MNP_LOGE_ERR("D3D11", "subtitle.texture_create_failed w=%d h=%d "
                                     "action=skip_frame_subtitle suppressed=%d",
                                     img->w, img->h, sup);
                    } else {
                        MNP_LOGE_ERR("D3D11", "subtitle.texture_create_failed w=%d h=%d "
                                     "action=skip_frame_subtitle", img->w, img->h);
                    }
                }
                break;
            }
            D3D11_SHADER_RESOURCE_VIEW_DESC vd;
            memset(&vd, 0, sizeof(vd));
            vd.Format = DXGI_FORMAT_R8_UNORM;
            vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            vd.Texture2D.MipLevels = 1;
            if (FAILED(b->dev->CreateShaderResourceView(b->sub_tex, &vd, &b->sub_srv))) {
                b->sub_srv = nullptr;
                static FrameErrGate g_sub_srv;
                int sup = -1;
                if (g_sub_srv.pass(&sup)) {
                    if (sup > 0) {
                        MNP_LOGE_ERR("D3D11", "subtitle.srv_create_failed "
                                     "action=skip_frame_subtitle suppressed=%d", sup);
                    } else {
                        MNP_LOGE_ERR("D3D11", "subtitle.srv_create_failed "
                                     "action=skip_frame_subtitle");
                    }
                }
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
        vp.TopLeftX = rect.x + (float)img->dst_x * sx;
        vp.TopLeftY = rect.y + (float)img->dst_y * sy;
        vp.Width = (float)img->w * sx;
        vp.Height = (float)img->h * sy;
        vp.MaxDepth = 1.0f;
        if (vp.Width < 1.0f || vp.Height < 1.0f) { skipped++; continue; }
        b->ctx->RSSetViewports(1, &vp);
        b->ctx->PSSetConstantBuffers(1, 1, &b->sub_cb);
        b->ctx->PSSetConstantBuffers(0, 1, &b->cb);   // ps_sub 读 hdr_passthrough
        b->ctx->PSSetShaderResources(3, 1, &b->sub_srv);
        b->ctx->Draw(3, 0);
        drawn++;
    }
    ID3D11ShaderResourceView* nul = nullptr;
    b->ctx->PSSetShaderResources(3, 1, &nul);
    b->ctx->OMSetBlendState(b->blend_opaque, factor, 0xFFFFFFFFu);
    b->ctx->RSSetState(nullptr);
    if (!b->sub_logged && (drawn || skipped)) {
        b->sub_logged = true;
        MNP_LOGI_OUT("D3D11", "字幕层：画了 %d 个碎片（跳过 %d），除数 %dx%d → drawable %dx%d",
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
                // R10G10B10A2：位域 R=0..9 G=10..19 B=20..29；转 8-bit 供 PPM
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


#endif  // _WIN32
