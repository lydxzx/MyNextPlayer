#ifndef MNP_D3D11_RENDERER_INTERNAL_H
#define MNP_D3D11_RENDERER_INTERNAL_H

// D3D11 渲染后端内部共享定义（D3D11Backend / PsParams / 跨 TU 入口）。
// 只给 d3d11_renderer.cpp / d3d11_shader.cpp 使用，不对外安装。

#ifdef _WIN32

#include <windows.h>
#include <d3d11_1.h>
#include <d3d11_3.h>
#include <d3d11_4.h>
#include <dxgi1_3.h>
#include <dxgi1_6.h>

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include "gpu_api.h"
#include "platform/mnp_gl_host.h"
#include "video/out/peak_estimator.h"

extern const char g_d3d11_hlsl[];

struct PsParams {
    float y_bias, y_scale, c_bias, c_scale;
    float m0[4], m1[4], m2[4];         // 每行补齐到 16 字节，与 HLSL 一致
    float uv_swap, u_scale, v_scale, pad0;
    float uv_win[4];                   // xy=起点 zw=跨度（有效画面单位）
    float tonemap_mode, tonemap_peak, pad2, pad3;   // HDR：见 HLSL 里的同名量
    float y_texel[2], sharpen, pad4;   // MNP_SHARP：UV 步长与强度
    float video_size[2], scale_ratio[2];   // MNP_SCALE：源尺寸/显示缩放比
    int scale_lanczos; float pad5, pad6, pad7;
    int dither; int chroma_cr; int deband; int linear_light;   //
    int scale_lanczos3; float pad9, pad10, pad11;   // lanczos3 开关
    int src_2020; int gamut_mode; float pad12, pad13;   // 色域
    int tm_curve; float pad14, pad15, pad16;   // tone mapping 曲线
    int probe; float bit_scale; int three_plane; float pad19;   //
    int scale_2pass; float pad20, pad21, pad22;  // 两遍 scaler
    int hdr_passthrough; float out_lsb; float pad23, pad24;
};
static_assert(sizeof(PsParams) == 272, "PsParams 必须与 HLSL cbuffer 逐字节对齐（16×16）");

constexpr int kMaxLayers = 4;   // 0=OSD 顶栏 1=进度条 2=频谱 3=位图字幕层（ASS 字幕另有入口）

// 一次 GPU 计时 = 一对时间戳 + 包住它们的 disjoint（变频时这一对作废）。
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
    int view_mode = 0;    // 0=适应 1=填充 2=拉伸，与 GL 的 priv->view_mode 同一编号
    // 这里原先另存一份 ref_w/ref_h，注释写成"字幕/覆盖层的除数是它"，
    // 但实际除数一直是 video_w/video_h（与 GL 的 priv->width/height 同源），那对字段
    // 只出现在一行日志里 ⇒ 删掉。字幕真正的坐标系参考在 SubtitleRenderer 一侧，
    // 见 setSubtitleFrameSize（libass 的 frame size 必须与这里的除数是同一个值）。

    ID3D11Device* dev = nullptr;
    // DXBC 磁盘缓存：省掉每次启动把同一份 kHlsl 编四遍（实测 ≈53ms）
    bool dxbc_inited = false;
    bool dxbc_ok = false;
    char dxbc_dir[512] = { 0 };
    int dxbc_hit = 0, dxbc_miss = 0, dxbc_reject = 0;
    ID3D11Device3* dev3 = nullptr;  // 带 PlaneSlice 的 SRV 只有 CreateShaderResourceView1 能建（在 ID3D11Device3 上）
    ID3D11DeviceContext* ctx = nullptr;
    IDXGISwapChain1* swap = nullptr;
    // MNP_VSYNC_WAIT=1 时向 DXGI 要一个"上一帧已上屏"的事件句柄（画下一帧之前等它）。
    // 默认关：#97-a 实测 `Present(1,0)` 只花 0.4ms 就返回，"决定画"到"真上屏"那 0~16.2ms
    // 在 CPU 侧完全不可见——这个句柄是那条时间的第一手锚点，也是把节拍钉到 vblank 栅格的做法。
    void* vsync_wait = nullptr;   // HANDLE，随交换链生死；空=未启用
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11PixelShader* ps_layer = nullptr;   // 覆盖层（RGBA 位图 + alpha 混合）
    ID3D11PixelShader* ps_sub = nullptr;     // ASS 字幕（覆盖度位图 + 单色）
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
    ID3D11RasterizerState* rs_scissor = nullptr; // 字幕填充模式裁剪到 drawable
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
    int tonemap_enabled = 0;    // MNP_TONEMAP（默认开）：与 GL 同一规则、同一默认值
    float tonemap_peak = 0.0f;  // MaxCLL/203（0=按 TRC 用默认峰值），来自 set_tonemap_peak
    float sharpen_amount = 0.0f; // MNP_SHARP（0=关）：亮度 unsharp 强度
    int scale_lanczos_enabled = 0; // MNP_SCALE（1=lanczos2 放大/缩小）
    int dither_enabled = 1;        // MNP_DITHER（1=8-bit 输出 dither）
    int chroma_cr_enabled = 1;      // MNP_CHROMA（1=Catmull-Rom 色度上采样）
    int chroma_max_h = 1080; // 输出高度上限：超过就退回双线性
    int deband_enabled = 0;          // MNP_DEBAND（1=梯度门控抖动）
    int linear_light_enabled = 0;     // MNP_LINEAR_LIGHT（1=亮度域线性缩放）
    int scale_lanczos3_enabled = 0;   // MNP_SCALE=lanczos3
    int scale_max_h = 1080;            // 输出高度上限（超过退回 lanczos2）
    int gamut_mode_enabled = 1;        // MNP_GAMUT（1=2020->709 矩阵+裁剪）
    int tm_curve = 0;                  // MNP_TONEMAP_CURVE（0=bt2390）
    // 峰值估计（MNP_PEAK_EST）：64x36 probe + 直方图；资源懒建
    int peak_est_enabled = 1;
    MnpPeakEstimator peak_est;
    ID3D11Texture2D* probe_tex = nullptr;
    ID3D11RenderTargetView* probe_rtv = nullptr;
    ID3D11Texture2D* probe_stage = nullptr;
    int probe_failed = 0;
    // 显示 HDR 能力（IDXGIOutput6::GetDesc1）：0=未知/不支持，1=HDR10 输出
    int display_hdr_capable = 0;
    int hdr_caps_logged = 0;
    int icc_logged = 0;   // 显示 ICC 探测只做一次
    // HDR 直通：请求 / 注入 / 生效 + 交换链位深与色彩空间
    int hdr_passthrough_req = 0;     // MNP_HDR_PASSTHROUGH=1
    int hdr_force_capable = 0;       // MNP_HDR_FORCE_CAPABLE=1（门禁注入，模拟有 HDR 屏）
    int hdr_passthrough_active = 0;  // 协商成功：交换链 10-bit 且 HDR10 色彩空间被接受
    int swap_10bit = 0;
    int swap_hdr10 = 0;
    // 两遍可分离 scaler（MNP_SCALER=2pass，仅亮度，opt-in）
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
    // 视频 pass 的 GPU 实测耗时。字段与 GL 的 dq_* 一一对应，环也是同一个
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
    // 资源是否已经**尝试构建完成**：backend 对象在窗口 attach 时就存在，
    // 而 shader/纹理要等设备到位（直采复用解码器设备，往往首帧解码后才有）才建。
    // 这段空窗里 ps_layer 必然为空，但它不是"shader 不可用" —— 老代码把它当失败报
    // 一行降级说明（实测 0.798s 报"只有视频层"，而资源 0.931s 就绪、之后一直在画
    // slot0）。判据必须区分"还没建"与"建了但没有"。
    bool resources_ready = false;
    bool bind_fail_logged = false;                // 【复审修复】帧级 bind 失败只记一次、允许恢复
    // 交换链重建失败可重试（模态拖拽期间窗口尺寸每帧都在变，DWM/驱动忙时
    // CreateSwapChainForHwnd 偶发失败）。旧实现一次失败就把 b->failed 钉死 ⇒ 画面与
    // 控制栏从此不刷新（用户现场"多次拖动后空格没反应、按钮不变"）。
    // 同尺寸 250ms 退避，避免每帧重建 + 刷日志；尺寸再变/时间到就再试。
    int swap_fail_w = 0, swap_fail_h = 0;
    unsigned long long swap_fail_tick_ms = 0;
    unsigned long long swap_fail_log_ms = 0;
    // Present 失败（设备移除/TDR/重置）：置位后停止再提交，故障原因由
    // take_fault 槽取走一次。此前 Present 的 HRESULT 被丢弃 ⇒ 画面静默冻结、音频照走。
    bool device_lost = false;
    // 【复审修复】#105 观察线程的停旗按后端持有（进程级 static 会让同进程第二次
    // start/stop 的取证永远起不来）；shared_ptr 保证线程退出前旗子仍有效。
    std::shared_ptr<std::atomic<bool>> vb_stop;
    bool vb_trace_started = false;
    char fault[256] = {0};
    // MNP_FAKE_GPU_FAULT 测试钩子计数（原为函数级 static：后端重建后
    // 计数不重置、多实例共享；改后端实例成员，仅渲染线程读写）
    int fake_fault_count_ = 0;
};

// 共享绘制 helper（定义在 d3d11_video_pass.cpp）
struct AVFrame;
void release_views(D3D11Backend* b);
void upload_box(ID3D11DeviceContext* ctx, ID3D11Texture2D* tex,
                const unsigned char* src, size_t src_pitch, size_t row_bytes,
                size_t rows, std::vector<unsigned char>& stage);
void log_once_no_overlay(D3D11Backend* b);
int build_layer_state(D3D11Backend* b);
void apply_opaque_blend(D3D11Backend* b);
int tonemap_mode_of(D3D11Backend* b);
double d3d_video_pass_ms(void* vctx);

// 覆盖层（定义在 d3d11_overlay.cpp）
void d3d_draw_rgba_layer(void* vctx, const unsigned char* rgba, int w, int h,
                         float x, float y, float rw, float rh, int dirty, int slot);
// 统一覆盖层合成入口（GpuApi::draw_overlay_layer 的 D3D11 实现，定义在 d3d11_overlay.cpp）
void d3d11_draw_overlay_layer(void* vctx, int slot, const unsigned char* bitmap,
                              int bitmap_w, int bitmap_h, int video_w, int video_h,
                              int dirty);
void d3d_render_subtitles(void* vctx, void* vlist);
int d3d_save_screenshot(void* vctx, const char* path, int dw, int dh);

// 主文件内、视频 pass 需要调用的入口
HRESULT make_plane_srv(D3D11Backend* b, ID3D11Texture2D* tex, int slice, int plane,
                       DXGI_FORMAT fmt, ID3D11ShaderResourceView** out);

// 设备、显示能力与交换链（定义在 d3d11_device.cpp）
int attach_decoder_device(D3D11Backend* b, AVFrame* f);
int ensure_own_device(D3D11Backend* b);
long long d3d_vsync_ns(void* vctx);
void log_display_icc(D3D11Backend* b);
int ensure_swapchain(D3D11Backend* b, int w, int h);

// 视频 pass（定义在 d3d11_video_pass.cpp）
void fill_params(D3D11Backend* b, PsParams& p);
void release_cpu_textures(D3D11Backend* b);
int ensure_cpu_textures(D3D11Backend* b, int w, int h, int ten_bit, int three_plane);
int bind_frame(D3D11Backend* b, struct AVFrame* f);
void video_geometry(int dw, int dh, int vw, int vh, int mode,
                    float* x, float* y, float* w, float* h, float uvwin[4]);
int dq_begin(D3D11Backend* b);
void dq_end(D3D11Backend* b);
void dq_collect(D3D11Backend* b);
int ensure_probe(D3D11Backend* b);
int ensure_hscale(D3D11Backend* b, int w, int h);
int draw_current(D3D11Backend* b);

// 跨 TU 入口
void dxbc_init(D3D11Backend* b);
bool compile_shaders(D3D11Backend* b);

#endif  // _WIN32

#endif  // MNP_D3D11_RENDERER_INTERNAL_H
