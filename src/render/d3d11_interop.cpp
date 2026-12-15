// =====================================================================
// D3D11VA→GL 零拷贝：D3D11 侧半边实现
// （设计契约与"为什么必须拆分"见 d3d11_interop.h 头注释；GL/WGL 半边
//   在 gl_renderer.c）
//
// 线程模型：解码线程在 FFmpeg 的 immediate context 上提交解码命令；本模块
// 在渲染线程对同一 immediate context 提交绘制——经
// ID3D11Multithread::SetMultithreadProtected(TRUE) 打开 D3D11 内部锁
// （FFmpeg d3d11va 同样依赖该机制）。解码器对某 slice 的写入在帧归还前
// 完成，且同一 slice 在本方 AVFrame 持有期间不会被复用，无读写竞态。
// =====================================================================

#ifdef _WIN32

#include "d3d11_interop.h"
#include "util/log.h"

#include <chrono>   // 把 D3D 侧一段拆成拷贝/互斥锁/两个 pass 三块分别计时
#include <cstdlib>  // getenv（MNP_SYNCDBG 门控）

#include <windows.h>
#include <d3d11.h>
#include <d3d11_4.h>   // ID3D11Multithread（解码/渲染跨线程提交保护）
#include <d3dcompiler.h>
#include <cstdio>

namespace {

// 逐帧重复的错误限流（AGENTS 规则 4/7）：同一失败首 3 条照发，其后每 30s
// 发一条带 suppressed=N 的摘要（坏片源会让 split 按帧重试同一种失败）。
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

// 全屏拆分 pass：从 planar SRV 取样写入非 planar RT。
// 用 Sample + POINT 采样器而非 Load——避开 Load 坐标分量次序歧义；uv 已按
// dst/src 尺寸比预缩放，采样点正落纹素中心 → 精确 1:1，且顺带裁掉 surface
// 的对齐填充（如 4K 的 2176 → 2160 行）。
const char kSplitHlsl[] =
    "cbuffer CB : register(b0) {\n"
    "    float2 uvScale;\n"      // (dstW/srcW, dstH/srcH)
    "    float2 pad;\n"
    "};\n"
    "Texture2D<float>  srcY  : register(t0);\n"
    "Texture2D<float2> srcUV : register(t1);\n"
    "SamplerState smp : register(s0);\n"
    "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VSOut VS(uint id : SV_VertexID) {\n"
    "    float2 tc = float2(float((id << 1) & 2), float(id & 2));\n"
    "    VSOut o;\n"
    "    o.pos = float4(tc.x * 2.0 - 1.0, 1.0 - tc.y * 2.0, 0.0, 1.0);\n"
    "    o.uv = tc * uvScale;\n"
    "    return o;\n"
    "}\n"
    "float  PS_Y (VSOut i) : SV_Target { return srcY.Sample(smp, i.uv); }\n"
    "float2 PS_UV(VSOut i) : SV_Target { return srcUV.Sample(smp, i.uv); }\n";

typedef HRESULT (WINAPI *PFN_D3DCompile)(LPCVOID, SIZE_T, LPCSTR,
                                         const D3D_SHADER_MACRO*, ID3DInclude*,
                                         LPCSTR, LPCSTR, UINT, UINT,
                                         ID3DBlob**, ID3DBlob**);

// d3dcompiler_47.dll 运行期解析（Win8+ 随系统提供）——避免硬链接依赖，
// 与 vk_video_probe / WGL 扩展的运行期解析风格一致；缺失则拆分失败 → 降级。
PFN_D3DCompile load_d3dcompile() {
    static PFN_D3DCompile fn = nullptr;
    static bool tried = false;
    if (tried) return fn;
    tried = true;
    HMODULE m = LoadLibraryA("d3dcompiler_47.dll");
    if (!m) {
        MNP_LOGE_ERR("GL", "d3dcompiler.load_failed gle=%lu", (unsigned long)GetLastError());
        return nullptr;
    }
    fn = (PFN_D3DCompile)(void*)GetProcAddress(m, "D3DCompile");
    if (!fn) MNP_LOGE_ERR("GL", "d3dcompiler.entry_missing");
    return fn;   // 有意不 FreeLibrary：进程生命周期内持有
}

} // namespace

struct MnpD3D11Interop {
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;

    // 拆分 pass 管线（一次性）
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps_y = nullptr;
    ID3D11PixelShader* ps_uv = nullptr;
    ID3D11Buffer* cb = nullptr;
    ID3D11SamplerState* sampler = nullptr;

    // 中转纹理 + 其上的 planar SRV。
    // 解码器 array 纹理只带 BIND_DECODER（实测 BindFlags=0x200，无
    // SHADER_RESOURCE → 直接建 SRV 返回 E_INVALIDARG 0x80070057），故先
    // GPU 内 CopySubresourceRegion 到本方自建的 standalone 同格式纹理
    //（带 SHADER_RESOURCE），再在其上建 plane0/plane1 SRV。拷贝纯 GPU 内
    //（4K P010 ~12MB，约 0.1ms），不经 CPU，零拷贝语义不变。
    ID3D11Texture2D* stage = nullptr;
    UINT stage_w = 0, stage_h = 0;
    DXGI_FORMAT stage_fmt = DXGI_FORMAT_UNKNOWN;
    ID3D11ShaderResourceView* srv_y = nullptr;
    ID3D11ShaderResourceView* srv_uv = nullptr;

    // 输出：Y / UV 两张非 planar 可共享纹理（keyed mutex 与 GL 侧互斥）
    ID3D11Texture2D* tex_y = nullptr;
    ID3D11Texture2D* tex_uv = nullptr;
    ID3D11RenderTargetView* rtv_y = nullptr;
    ID3D11RenderTargetView* rtv_uv = nullptr;
    IDXGIKeyedMutex* mutex_y = nullptr;
    IDXGIKeyedMutex* mutex_uv = nullptr;
    IDXGIResource* dxgi_y = nullptr;
    IDXGIResource* dxgi_uv = nullptr;

    int w = 0, h = 0;
    int src_w = 0, src_h = 0;   // 源 surface 对齐尺寸（uvScale 用）
    int is_p010 = -1;
    bool mt_protected = false;
};

// ── 资源释放 ────────────────────────────────────────────
static void release_views(MnpD3D11Interop* inst) {
    if (inst->srv_y) { inst->srv_y->Release(); inst->srv_y = nullptr; }
    if (inst->srv_uv) { inst->srv_uv->Release(); inst->srv_uv = nullptr; }
    if (inst->stage) { inst->stage->Release(); inst->stage = nullptr; }
    inst->stage_w = inst->stage_h = 0;
    inst->stage_fmt = DXGI_FORMAT_UNKNOWN;
}

static void release_targets(MnpD3D11Interop* inst) {
    if (inst->rtv_y) { inst->rtv_y->Release(); inst->rtv_y = nullptr; }
    if (inst->rtv_uv) { inst->rtv_uv->Release(); inst->rtv_uv = nullptr; }
    if (inst->dxgi_y) { inst->dxgi_y->Release(); inst->dxgi_y = nullptr; }
    if (inst->dxgi_uv) { inst->dxgi_uv->Release(); inst->dxgi_uv = nullptr; }
    if (inst->mutex_y) { inst->mutex_y->Release(); inst->mutex_y = nullptr; }
    if (inst->mutex_uv) { inst->mutex_uv->Release(); inst->mutex_uv = nullptr; }
    if (inst->tex_y) { inst->tex_y->Release(); inst->tex_y = nullptr; }
    if (inst->tex_uv) { inst->tex_uv->Release(); inst->tex_uv = nullptr; }
    inst->w = inst->h = 0;
    inst->is_p010 = -1;
}

void mnp_d3d11_interop_free(MnpD3D11Interop* inst) {
    if (!inst) return;
    release_views(inst);
    release_targets(inst);
    if (inst->sampler) inst->sampler->Release();
    if (inst->cb) inst->cb->Release();
    if (inst->ps_uv) inst->ps_uv->Release();
    if (inst->ps_y) inst->ps_y->Release();
    if (inst->vs) inst->vs->Release();
    if (inst->context) inst->context->Release();
    if (inst->device) inst->device->Release();
    delete inst;
}

void* mnp_d3d11_get_device(MnpD3D11Interop* inst) {
    return inst ? (void*)inst->device : nullptr;
}

void* mnp_d3d11_get_dxgi_y(MnpD3D11Interop* inst) {
    return inst ? (void*)inst->dxgi_y : nullptr;
}

void* mnp_d3d11_get_dxgi_uv(MnpD3D11Interop* inst) {
    return inst ? (void*)inst->dxgi_uv : nullptr;
}

// ── shader / 采样器 / cbuffer（一次性） ──────────────────
static bool ensure_pipeline(MnpD3D11Interop* inst) {
    if (inst->vs) return true;

    PFN_D3DCompile compile = load_d3dcompile();
    if (!compile) return false;

    ID3DBlob* err = nullptr;
    const char* entries[3] = {"VS", "PS_Y", "PS_UV"};
    ID3DBlob* blobs[3] = {nullptr, nullptr, nullptr};
    for (int i = 0; i < 3; ++i) {
        HRESULT hr = compile(kSplitHlsl, sizeof(kSplitHlsl) - 1, "mnp_split.hlsl",
                             nullptr, nullptr, entries[i],
                             i == 0 ? "vs_5_0" : "ps_5_0",
                             D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &blobs[i], &err);
        if (FAILED(hr)) {
            MNP_LOGE_ERR("GL", "shader.compile_failed entry=%s hr=0x%08lx error=%s",
                         entries[i], (unsigned long)hr,
                         err ? (const char*)err->GetBufferPointer() : "");
            if (err) err->Release();
            for (ID3DBlob* b : blobs) if (b) b->Release();
            return false;
        }
    }
    if (err) { err->Release(); err = nullptr; }

    HRESULT hr = inst->device->CreateVertexShader(blobs[0]->GetBufferPointer(),
                                                  blobs[0]->GetBufferSize(), nullptr, &inst->vs);
    if (SUCCEEDED(hr))
        hr = inst->device->CreatePixelShader(blobs[1]->GetBufferPointer(),
                                             blobs[1]->GetBufferSize(), nullptr, &inst->ps_y);
    if (SUCCEEDED(hr))
        hr = inst->device->CreatePixelShader(blobs[2]->GetBufferPointer(),
                                             blobs[2]->GetBufferSize(), nullptr, &inst->ps_uv);
    for (ID3DBlob* b : blobs) if (b) b->Release();
    if (FAILED(hr)) {
        MNP_LOGE_ERR("GL", "shader.create_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }

    D3D11_BUFFER_DESC bd{};
    bd.ByteWidth = 16;                      // float2 + float + float
    bd.Usage = D3D11_USAGE_DEFAULT;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = inst->device->CreateBuffer(&bd, nullptr, &inst->cb);
    if (FAILED(hr)) {
        MNP_LOGE_ERR("GL", "cbuffer.create_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }

    D3D11_SAMPLER_DESC sp{};
    sp.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;   // 精确 1:1，不过滤
    sp.AddressU = sp.AddressV = sp.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sp.MaxLOD = D3D11_FLOAT32_MAX;
    hr = inst->device->CreateSamplerState(&sp, &inst->sampler);
    if (FAILED(hr)) {
        MNP_LOGE_ERR("GL", "sampler.create_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    return true;
}

// ── 输出：两张非 planar 可共享 RT 纹理 ────────────────────
static bool create_shared_plane(MnpD3D11Interop* inst, DXGI_FORMAT fmt, UINT w, UINT h,
                                ID3D11Texture2D** out_tex, ID3D11RenderTargetView** out_rtv,
                                IDXGIKeyedMutex** out_mtx, IDXGIResource** out_dxgi) {
    // R8/R16_UNORM 与 R8G8/R16G16_UNORM 的 RENDER_TARGET 支持在 D3D11 属**非强制**项
    // （FL11_0 必需表里没有），故先查能力，不支持则干净失败 → 调用方降级 SYNC-CPU
    UINT sup = 0;
    if (FAILED(inst->device->CheckFormatSupport(fmt, &sup)) ||
        !(sup & D3D11_FORMAT_SUPPORT_RENDER_TARGET)) {
        MNP_LOGW_ERR("GL", "format.rt_unsupported fmt=%d sup=0x%x action=fallback_sync_cpu",
                     (int)fmt, sup);
        return false;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    // 旧式 KEYEDMUTEX（不带 NTHANDLE）：NTHANDLE 变体要求先
    // wglDXSetResourceShareHandleNV 交 NT 共享句柄，缺它注册必失败
    // （实测 WLE=0xc007006e ERROR_INVALID_HANDLE）。旧式同进程跨 device
    // 可直接注册（mpv 同款模式），锁语义不变（GL wglDXLockObjectsNV 同一把）。
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    HRESULT hr = inst->device->CreateTexture2D(&td, nullptr, out_tex);
    if (FAILED(hr) || !*out_tex) {
        MNP_LOGW_ERR("GL", "texture.create_failed w=%u h=%u fmt=%d hr=0x%08lx",
                     w, h, (int)fmt, (unsigned long)hr);
        return false;
    }
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = fmt;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    rv.Texture2D.MipSlice = 0;
    hr = inst->device->CreateRenderTargetView(*out_tex, &rv, out_rtv);
    if (FAILED(hr)) {
        MNP_LOGW_ERR("GL", "rtv.create_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    hr = (*out_tex)->QueryInterface(__uuidof(IDXGIKeyedMutex), (void**)out_mtx);
    if (FAILED(hr)) {
        MNP_LOGW_ERR("GL", "qi.keyedmutex_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    // wglDXRegisterObjectNV 的 hObject 规范类型是 IDXGIResource*
    hr = (*out_tex)->QueryInterface(__uuidof(IDXGIResource), (void**)out_dxgi);
    if (FAILED(hr)) {
        MNP_LOGW_ERR("GL", "qi.dxgiresource_failed hr=0x%08lx", (unsigned long)hr);
        return false;
    }
    return true;
}

static bool ensure_targets(MnpD3D11Interop* inst, int w, int h, int src_w, int src_h,
                           int is_p010) {
    if (inst->tex_y && inst->w == w && inst->h == h &&
        inst->src_w == src_w && inst->src_h == src_h && inst->is_p010 == is_p010) {
        return true;
    }
    release_targets(inst);
    inst->src_w = src_w;
    inst->src_h = src_h;

    const DXGI_FORMAT fy  = is_p010 ? DXGI_FORMAT_R16_UNORM    : DXGI_FORMAT_R8_UNORM;
    const DXGI_FORMAT fuv = is_p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;

    if (!create_shared_plane(inst, fy, (UINT)w, (UINT)h, &inst->tex_y, &inst->rtv_y,
                             &inst->mutex_y, &inst->dxgi_y)) {
        release_targets(inst);
        return false;
    }
    if (!create_shared_plane(inst, fuv, (UINT)(w / 2), (UINT)(h / 2), &inst->tex_uv,
                             &inst->rtv_uv, &inst->mutex_uv, &inst->dxgi_uv)) {
        release_targets(inst);
        return false;
    }
    inst->w = w;
    inst->h = h;
    inst->is_p010 = is_p010;
    MNP_LOGI_OUT("GL", "split targets ready: Y %dx%d %s + UV %dx%d %s (src %dx%d)",
                 w, h, is_p010 ? "R16" : "R8", w / 2, h / 2, is_p010 ? "R16G16" : "R8G8",
                 src_w, src_h);
    return true;
}

// ── 中转纹理（standalone、带 SHADER_RESOURCE）+ 其上的 planar SRV ──
static bool ensure_stage(MnpD3D11Interop* inst, const D3D11_TEXTURE2D_DESC& sd,
                         int is_p010) {
    if (inst->stage && inst->stage_w == sd.Width && inst->stage_h == sd.Height &&
        inst->stage_fmt == sd.Format) {
        return true;
    }
    release_views(inst);

    D3D11_TEXTURE2D_DESC td{};
    td.Width = sd.Width;
    td.Height = sd.Height;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = sd.Format;              // 同格式 → CopySubresourceRegion 合法
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = inst->device->CreateTexture2D(&td, nullptr, &inst->stage);
    if (FAILED(hr) || !inst->stage) {
        MNP_LOGW_ERR("GL", "stage.texture_create_failed hr=0x%08lx", (unsigned long)hr);
        release_views(inst);
        return false;
    }

    // planar SRV：plane0 = 亮度（R16/R8_UNORM），plane1 = 色度（R16G16/R8G8_UNORM）。
    // stage 的 ArraySize=1 → 用 TEXTURE2D 视图（HLSL 侧声明 Texture2D）
    D3D11_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    sv.Texture2D.MostDetailedMip = 0;
    sv.Texture2D.MipLevels = 1;
    sv.Format = is_p010 ? DXGI_FORMAT_R16_UNORM : DXGI_FORMAT_R8_UNORM;
    hr = inst->device->CreateShaderResourceView(inst->stage, &sv, &inst->srv_y);
    if (FAILED(hr)) {
        MNP_LOGW_ERR("GL", "stage.srv_failed plane=0 hr=0x%08lx fmt=%d",
                     (unsigned long)hr, (int)sd.Format);
        release_views(inst);
        return false;
    }
    sv.Format = is_p010 ? DXGI_FORMAT_R16G16_UNORM : DXGI_FORMAT_R8G8_UNORM;
    hr = inst->device->CreateShaderResourceView(inst->stage, &sv, &inst->srv_uv);
    if (FAILED(hr)) {
        MNP_LOGW_ERR("GL", "stage.srv_failed plane=1 hr=0x%08lx", (unsigned long)hr);
        release_views(inst);
        return false;
    }
    inst->stage_w = sd.Width;
    inst->stage_h = sd.Height;
    inst->stage_fmt = sd.Format;
    MNP_LOGI_OUT("GL", "stage.ready %ux%u fmt=%d planes=srv0,srv1",
                 sd.Width, sd.Height, (int)sd.Format);
    return true;
}

// ── 主入口：拆分一个 slice 到 Y/UV 两张共享纹理 ───────────
void* mnp_d3d11_split_planes(MnpD3D11Interop** inst_p, void* d3d11_texture,
                             int slice_index, int video_w, int video_h,
                             int* out_is_p010) {
    if (!inst_p || !d3d11_texture || slice_index < 0) return nullptr;
    if (video_w <= 0 || video_h <= 0 || (video_w & 1) || (video_h & 1)) return nullptr;
    ID3D11Texture2D* src = (ID3D11Texture2D*)d3d11_texture;

    // 实例懒建 / 换设备重建（多 GPU 极少见，但不可错配）
    MnpD3D11Interop* inst = *inst_p;
    ID3D11Device* dev = nullptr;
    src->GetDevice(&dev);
    if (!dev) return nullptr;
    if (inst && inst->device != dev) {
        mnp_d3d11_interop_free(inst);
        inst = nullptr;
    }
    if (!inst) {
        inst = new MnpD3D11Interop();
        inst->device = dev;                 // 接管本次 GetDevice 的引用
        // GetImmediateContext（D3D11 返回 void，不产 HRESULT）返空：不挂到
        // *inst_p，当场回收实例与 device 引用。旧实现把实例挂进 *inst_p 后只
        // 早退，空 ctx 拖到 destroy 才释放；下次同设备复用时 inst->context 仍
        // 为空，直接踩 context->QueryInterface。
        dev->GetImmediateContext(&inst->context);
        if (!inst->context) {
            mnp_d3d11_interop_free(inst);
            inst = nullptr;
            *inst_p = nullptr;
            return nullptr;
        }
        *inst_p = inst;
    } else {
        dev->Release();                     // 实例已持有，释放本次多余的
    }
    if (!inst->context) return nullptr;

    // 多线程提交保护（一次）
    if (!inst->mt_protected) {
        ID3D11Multithread* mt = nullptr;
        if (SUCCEEDED(inst->context->QueryInterface(__uuidof(ID3D11Multithread),
                                                    (void**)&mt)) && mt) {
            mt->SetMultithreadProtected(TRUE);
            mt->Release();
            inst->mt_protected = true;
        }
    }

    D3D11_TEXTURE2D_DESC sd{};
    src->GetDesc(&sd);
    const int is_p010 = (sd.Format == DXGI_FORMAT_P010) ? 1 : 0;
    if (sd.Format != DXGI_FORMAT_P010 && sd.Format != DXGI_FORMAT_NV12) {
        static FrameErrGate g_fmt;
        int sup = -1;
        if (g_fmt.pass(&sup)) {
            if (sup > 0) {
                MNP_LOGE_ERR("GL", "source.format_unsupported fmt=%d supported=NV12,P010 suppressed=%d",
                             (int)sd.Format, sup);
            } else {
                MNP_LOGE_ERR("GL", "source.format_unsupported fmt=%d supported=NV12,P010",
                             (int)sd.Format);
            }
        }
        return nullptr;
    }

    if (!ensure_pipeline(inst)) return nullptr;
    if (!ensure_targets(inst, video_w, video_h, (int)sd.Width, (int)sd.Height, is_p010))
        return nullptr;
    if (!ensure_stage(inst, sd, is_p010)) return nullptr;

    // GPU 内拷贝：解码器 array 纹理的该 slice → 中转纹理（同格式，故合法）。
    // 同一 immediate context 内顺序执行，后续 pass 读到的必是本次拷贝结果。
    using d3clk = std::chrono::steady_clock;
    const auto t_a = d3clk::now();
    inst->context->CopySubresourceRegion(inst->stage, 0, 0, 0, 0,
                                         src, (UINT)slice_index, nullptr);

    // cbuffer：uvScale 把 [0,1] 的 dst 归一化坐标映射到 src 的对齐尺寸上，
    // 只取左上 video_w×video_h 区域（裁掉对齐填充行）
    float cbdata[4];
    cbdata[0] = (float)video_w / (float)sd.Width;
    cbdata[1] = (float)video_h / (float)sd.Height;
    cbdata[2] = 0.0f;
    cbdata[3] = 0.0f;
    inst->context->UpdateSubresource(inst->cb, 0, nullptr, cbdata, 0, 0);
    const auto t_b = d3clk::now();   // 拷贝 + cbuffer 结束

    // keyed mutex：GL 侧 wglDXLockObjectsNV 用同一把锁（key 0）。
    // 【复审修复】旧实现 INFINITE：GL 侧异常/上下文丢失未解锁时渲染线程静默挂死。
    // 2s 上限 ⇒ 失败按"本帧传输失败"返回，上层可降级 CPU 回读。
    constexpr DWORD kInteropLockMs = 2000;
    const HRESULT y_hr = inst->mutex_y->AcquireSync(0, kInteropLockMs);
    if (FAILED(y_hr)) {
        MNP_LOGW_ERR("GL", "mutex.acquire_failed plane=Y hr=0x%08lx timeout_ms=%u action=skip_frame",
                     (unsigned long)y_hr, (unsigned)kInteropLockMs);
        return nullptr;
    }
    const HRESULT uv_hr = inst->mutex_uv->AcquireSync(0, kInteropLockMs);
    if (FAILED(uv_hr)) {
        MNP_LOGW_ERR("GL", "mutex.acquire_failed plane=UV hr=0x%08lx timeout_ms=%u action=skip_frame",
                     (unsigned long)uv_hr, (unsigned)kInteropLockMs);
        inst->mutex_y->ReleaseSync(0);
        return nullptr;
    }

    const auto t_c = d3clk::now();   // keyed-mutex 两次往返结束
    ID3D11DeviceContext* ctx = inst->context;
    // 无顶点缓冲：全屏三角形由 SV_VertexID 生成
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(inst->vs, nullptr, 0);
    ctx->PSSetSamplers(0, 1, &inst->sampler);
    // VS 读 uvScale、PS 读 arrayIdx → 两级都要绑
    ctx->VSSetConstantBuffers(0, 1, &inst->cb);
    ctx->PSSetConstantBuffers(0, 1, &inst->cb);

    // pass 1：Y（全分辨率，plane0）
    {
        D3D11_VIEWPORT vp{};
        vp.Width = (float)video_w;
        vp.Height = (float)video_h;
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);
        ctx->PSSetShader(inst->ps_y, nullptr, 0);
        ctx->PSSetShaderResources(0, 1, &inst->srv_y);
        ctx->OMSetRenderTargets(1, &inst->rtv_y, nullptr);
        ctx->Draw(3, 0);
    }
    // pass 2：UV（半分辨率，plane1）
    {
        D3D11_VIEWPORT vp{};
        vp.Width = (float)(video_w / 2);
        vp.Height = (float)(video_h / 2);
        vp.MaxDepth = 1.0f;
        ctx->RSSetViewports(1, &vp);
        ctx->PSSetShader(inst->ps_uv, nullptr, 0);
        ctx->PSSetShaderResources(1, 1, &inst->srv_uv);
        ctx->OMSetRenderTargets(1, &inst->rtv_uv, nullptr);
        ctx->Draw(3, 0);
    }

    // 解绑：本 context 与解码器共用，留着绑定会妨碍后续使用
    ID3D11RenderTargetView* null_rtv[1] = {nullptr};
    ctx->OMSetRenderTargets(1, null_rtv, nullptr);
    ID3D11ShaderResourceView* null_srv[2] = {nullptr, nullptr};
    ctx->PSSetShaderResources(0, 2, null_srv);
    ctx->PSSetShader(nullptr, nullptr, 0);
    ctx->VSSetShader(nullptr, nullptr, 0);

    inst->mutex_uv->ReleaseSync(0);
    inst->mutex_y->ReleaseSync(0);
    const auto t_d = d3clk::now();   // 两个 pass + 解绑 + 两次 ReleaseSync 结束

    // 三段拆分（只在 MNP_SYNCDBG 下累加打印，关掉时只剩两次 now()）：
    //   copy  = CopySubresourceRegion + UpdateSubresource
    //   sync  = 两次 AcquireSync（keyed mutex 在 Intel 驱动上按次收费）
    //   pass  = 两个全屏 Draw + 解绑 + 两次 ReleaseSync
    {
        static const bool seg_dbg = jishi::log::envOn("MNP_SYNCDBG");
        static int seg_n = 0;
        static double s_copy = 0.0, s_sync = 0.0, s_pass = 0.0;
        if (seg_dbg) {
            s_copy += std::chrono::duration<double, std::milli>(t_b - t_a).count();
            s_sync += std::chrono::duration<double, std::milli>(t_c - t_b).count();
            s_pass += std::chrono::duration<double, std::milli>(t_d - t_c).count();
            if (++seg_n % 60 == 0) {
                MNP_LOGD_ERR("D3D11", "split.timing copy=%.2fms sync=%.2fms pass=%.2fms n=60",
                             s_copy / 60.0, s_sync / 60.0, s_pass / 60.0);
                s_copy = 0.0; s_sync = 0.0; s_pass = 0.0;
            }
        }
    }

    if (out_is_p010) *out_is_p010 = is_p010;
    return (void*)inst->tex_y;
}

#endif // _WIN32
