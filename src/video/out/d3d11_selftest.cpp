// =====================================================================
// 【第9章 R 项 / P2a】D3D11 呈现路径自检（仅 Windows 编译）
//
// 目标不是"渲染"，而是把 R-P2 后面每一步都要依赖的四块地基**单独验通**：
//   ① 在已经存在（但尚未创建）GL 上下文的那个 HWND 上建 DXGI 交换链；
//   ② flip 模型（FLIP_DISCARD，DXGI 1.3）在本机驱动上是否可用；
//   ③ 后备缓冲内容能否用 CopyResource→Map 等价回读（GL 路径今天是
//      swap 前 glReadPixels；比色/截图/dump 三类门禁都靠这个语义，
//      新后端没有等价回读 = 门禁失明 = 没有验收）；
//   ④ 设备落在哪块卡（adapter LUID/描述）——R-P2 的硬门控要求
//      "解码卡即渲染卡"（修改129 的跨适配器静默色差），现在就把身份打出来。
//
// 顺序刻意保守：Clear → **CopyResource+Map 读回比对** → Present(1,0)。
// FLIP_DISCARD 下 Present 之后后备缓冲内容不保证还在，而真实的 dump 路径本来就是
// 在 swap **之前**取像素（`Renderer::dumpFrameIfNeeded` 的既有约定），所以这里
// 也按"先回读后呈现"验，语义与 GL 侧一致。
//
// 资源全部在本函数内释放；跑完之后窗口回到"还没有任何 D3D11 交换链"的状态，
// 后续 GL 上下文照旧创建 ⇒ 默认播放路径零影响。
// =====================================================================

#ifdef _WIN32

#include "render/d3d11_selftest.h"

#include <windows.h>
#include <dxgi1_3.h>
#include <d3d11_1.h>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dxgi.lib")

namespace {

struct Rgb { unsigned char r, g, b; };

// 把回读到的一个像素按当前后备格式解释成 RGB。
// B8G8R8A8 与 R8G8B8A8 的字节序相反 ⇒ 期望值必须按格式算，不能写死。
void expectedBytes(DXGI_FORMAT fmt, const Rgb& c, unsigned char out[4])
{
    if (fmt == DXGI_FORMAT_B8G8R8A8_UNORM || fmt == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
        out[0] = c.b; out[1] = c.g; out[2] = c.r; out[3] = 255;
    } else {
        out[0] = c.r; out[1] = c.g; out[2] = c.b; out[3] = 255;
    }
}

HRESULT describeAdapter(ID3D11Device* dev, char* out, size_t n, LUID* luid_out)
{
    // 拿适配器身份的正确路线是 IDXGIDevice::GetAdapter —— 直接在 ID3D11Device 上
    // QueryInterface(IID_IDXGIAdapter) 会失败（第一版就是这么写的，结果
    // adapter="(未知)"、LUID 全 0，而 P2 的同适配器门控恰恰要靠这个 LUID）。
    IDXGIDevice* dxgi_dev = nullptr;
    HRESULT hr = dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgi_dev);
    if (FAILED(hr) || !dxgi_dev) return FAILED(hr) ? hr : E_NOINTERFACE;
    IDXGIAdapter* base = nullptr;
    hr = dxgi_dev->GetAdapter(&base);
    dxgi_dev->Release();
    if (FAILED(hr) || !base) return FAILED(hr) ? hr : E_FAIL;
    IDXGIAdapter1* adapter = nullptr;
    hr = base->QueryInterface(__uuidof(IDXGIAdapter1), (void**)&adapter);
    base->Release();
    if (FAILED(hr) || !adapter) return hr;
    DXGI_ADAPTER_DESC1 d;
    memset(&d, 0, sizeof(d));
    HRESULT h2 = adapter->GetDesc1(&d);
    if (SUCCEEDED(h2)) {
        // 宽字符 → UTF-8（只打名字，不碰任何渲染逻辑）
        char name[128] = { 0 };
        WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, (int)sizeof(name), nullptr, nullptr);
        snprintf(out, n, "%s", name);
        if (luid_out) *luid_out = d.AdapterLuid;
    }
    adapter->Release();
    return h2;
}

}  // namespace

extern "C" int mnp_d3d11_selftest_run(void* hwnd_win, int width, int height)
{
    HWND hwnd = (HWND)hwnd_win;
    if (!hwnd) {
        printf("[D3D11] ok=0 stage=hwnd reason=HWND 为空（非 win32 窗口系统？）\n");
        return 1;
    }
    RECT rc;
    int cw = width, ch = height;
    if (GetClientRect(hwnd, &rc)) { cw = rc.right - rc.left; ch = rc.bottom - rc.top; }
    if (cw < 16 || ch < 16) {
        printf("[D3D11] ok=0 stage=size reason=客户区 %dx%d 太小\n", cw, ch);
        return 1;
    }

    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    D3D_FEATURE_LEVEL got = (D3D_FEATURE_LEVEL)0;
    // BGRA_SUPPORT：交换链要求支持窗口格式；不要求 DEBUG（自检跑在用户播放路径上）
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0,
                                   D3D11_SDK_VERSION, &dev, &got, &ctx);
    if (FAILED(hr) || !dev || !ctx) {
        printf("[D3D11] ok=0 stage=device hr=0x%08lx reason=D3D11CreateDevice 失败\n",
               (unsigned long)hr);
        return 1;
    }

    char adapter[128] = { 0 };
    LUID luid;
    memset(&luid, 0, sizeof(luid));
    describeAdapter(dev, adapter, sizeof(adapter), &luid);

    IDXGIFactory2* factory = nullptr;
    hr = CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void**)&factory);
    if (FAILED(hr) || !factory) {
        printf("[D3D11] ok=0 stage=factory hr=0x%08lx\n", (unsigned long)hr);
        ctx->Release(); dev->Release();
        return 1;
    }

    // flip 模型优先（DXGI 1.3 的 FLIP_DISCARD）；驱动不支持时明确记一条，
    // **不**悄悄退回 bitblt——那会让"这行绿灯"代表的东西和实际不一致。
    DXGI_SWAP_CHAIN_DESC1 sc;
    memset(&sc, 0, sizeof(sc));
    sc.Width = (UINT)cw; sc.Height = (UINT)ch; sc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sc.SampleDesc.Count = 1;
    sc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc.BufferCount = 2;
    sc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    sc.Flags = 0;

    IDXGISwapChain1* swap = nullptr;
    hr = factory->CreateSwapChainForHwnd(dev, hwnd, &sc, nullptr, nullptr, &swap);
    if (FAILED(hr) || !swap) {
        printf("[D3D11] ok=0 stage=swapchain hr=0x%08lx size=%dx%d "
               "reason=FLIP_DISCARD 交换链建不出来（本机驱动/窗口状态不支持，"
               "R-P2 需要先解决这一步再谈视频）\n",
               (unsigned long)hr, cw, ch);
        factory->Release(); ctx->Release(); dev->Release();
        return 1;
    }

    // 三帧已知颜色：全黑 / 纯红 / 一个非对称值（防止 r/b 通道被调换后仍然"看起来对")
    const Rgb kColors[3] = { { 0, 0, 0 }, { 255, 0, 0 }, { 17, 130, 233 } };
    const int kFrames = 3;
    int mismatch = 0;
    HRESULT present_hr = S_OK;

    for (int i = 0; i < kFrames; ++i) {
        ID3D11Texture2D* back = nullptr;
        hr = swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back);
        if (FAILED(hr) || !back) { printf("[D3D11] ok=0 stage=getbuffer hr=0x%08lx\n",
                                         (unsigned long)hr); ++mismatch; break; }

        ID3D11RenderTargetView* rtv = nullptr;
        HRESULT h2 = dev->CreateRenderTargetView(back, nullptr, &rtv);
        if (SUCCEEDED(h2) && rtv) {
            float col[4] = { kColors[i].r / 255.0f, kColors[i].g / 255.0f,
                             kColors[i].b / 255.0f, 1.0f };
            ctx->OMSetRenderTargets(1, &rtv, nullptr);
            ctx->ClearRenderTargetView(rtv, col);
            rtv->Release();
        } else {
            printf("[D3D11] ok=0 stage=rtv hr=0x%08lx\n", (unsigned long)h2);
            ++mismatch;
        }

        // 等价回读路径：staging(DEFAULT_USAGE, CPU_READ)+CopyResource+Map
        D3D11_TEXTURE2D_DESC bd;
        back->GetDesc(&bd);
        bd.Usage = D3D11_USAGE_STAGING;                    // 唯一能被 CPU 读的用法
        bd.BindFlags = 0;
        bd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        bd.MiscFlags = 0;
        bd.ArraySize = 1;                                  // 后备缓冲是单张，别让 ArraySize 干扰
        // 注：D3D11_TEXTURE2D_DESC 没有 Optionals/Flags（那是 D3D12 的字段），不要照抄
        ID3D11Texture2D* stage = nullptr;
        h2 = dev->CreateTexture2D(&bd, nullptr, &stage);
        if (SUCCEEDED(h2) && stage) {
            ctx->CopyResource(stage, back);
            D3D11_MAPPED_SUBRESOURCE mp;
            memset(&mp, 0, sizeof(mp));
            h2 = ctx->Map(stage, 0, D3D11_MAP_READ, 0, &mp);
            if (SUCCEEDED(h2)) {
                // 取画面中心一个像素比对（四角在窗口刚建、尚未显示时可能有边框态）
                const int px = (int)(bd.Width / 2), py = (int)(bd.Height / 2);
                const unsigned char* row = (const unsigned char*)mp.pData + (size_t)py * mp.RowPitch;
                const unsigned char* p = row + (size_t)px * 4;
                unsigned char want[4];
                expectedBytes(sc.Format, kColors[i], want);
                const int diff = (p[0] != want[0]) || (p[1] != want[1]) ||
                                 (p[2] != want[2]) || (p[3] != want[3]);
                printf("[D3D11] frame=%d want=%u,%u,%u,%u got=%u,%u,%u,%u %s\n",
                       i + 1, want[0], want[1], want[2], want[3], p[0], p[1], p[2], p[3],
                       diff ? "MISMATCH" : "ok");
                if (diff) ++mismatch;
                ctx->Unmap(stage, 0);
            } else {
                printf("[D3D11] ok=0 stage=map hr=0x%08lx reason=回读不了 ⇒ "
                       "比色门禁在新后端会失明\n", (unsigned long)h2);
                ++mismatch;
            }
            stage->Release();
        } else {
            printf("[D3D11] ok=0 stage=staging hr=0x%08lx\n", (unsigned long)h2);
            ++mismatch;
        }
        back->Release();

        present_hr = swap->Present(1, 0);   // vsync：与 GL 路径的 SwapInterval(1) 对齐
        if (FAILED(present_hr)) {
            printf("[D3D11] frame=%d present hr=0x%08lx\n", i + 1,
                   (unsigned long)present_hr);
            ++mismatch;
            break;
        }
    }

    const int ok = (mismatch == 0) ? 1 : 0;
    printf("[D3D11] ok=%d frames=%d swapchain=%ux%u format=B8G8R8A8 "
           "flip=DISCARD present_hr=0x%08lx adapter=\"%s\" luid=%d:%d\n",
           ok, kFrames, sc.Width, sc.Height, (unsigned long)present_hr,
           adapter[0] ? adapter : "(未知)", (int)luid.HighPart, (unsigned int)luid.LowPart);

    swap->Release();
    factory->Release();
    ctx->Release();
    dev->Release();
    return ok ? 0 : 1;
}

#endif  // _WIN32
