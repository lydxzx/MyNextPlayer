#include "gpu_api.h"
#include "core/config/mnp_env.h"
#include "pipeline/startup_probe_c.h"  // 【启动分段计时】MNP_STARTUP_PROFILE=1 时打点






#include <stdlib.h>

// 【修改320】默认只打错误/回退；GL 初始化细节归 debug（门禁自己开 debug）。
static int mnp_log_debug_c(void) {
    const char* lv = mnp_env("MNP_LOG_LEVEL");
    if (lv && lv[0]) return lv[0] == 'd';
    const char* sd = mnp_env("MNP_SYNCDBG");
    return sd && sd[0] && sd[0] != '0';
}
#define GL_LOGI(...) do { if (mnp_log_debug_c()) printf(__VA_ARGS__); } while (0)
#include <stdio.h>
#include <string.h>
#include <errno.h>

// 【死命令】只能包含 OpenGL 头文件
#ifndef _WIN32
#define GL_GLEXT_PROTOTYPES  // 启用 OpenGL 扩展函数原型声明
#include <GL/gl.h>
#include <GL/glext.h>
#else
/* Windows：SDK 的 gl.h 只有 OpenGL 1.1，GL 3.x 的**常量**（GL_R8 /
   GL_FRAMEBUFFER / GL_ARRAY_BUFFER / GL_CLAMP_TO_EDGE ...）都在
   glext.h 里（Khronos OpenGL-Registry，third_party/GL/glext.h）。
   函数原型不走 GL_GLEXT_PROTOTYPES——那会与 mnp_gl_loader_win32.h
   的转发桩原型并存，统一由后者提供。 */
#include <GL/gl.h>
#include <GL/glext.h>
#include "platform/mnp_gl_loader_win32.h"  /* 【K 项·阶段③】GL 3.x 原型（转发桩由 player_core 提供） */
#ifndef GL_CONTEXT_LOST
#define GL_CONTEXT_LOST 0x0507
#endif
#endif
#ifdef _WIN32
// 【B-4】GL 也拿得到合成栅格：问的是 DWM 的 rateRefresh，与渲染 API 无关；
// 呈现取证（[MNPPRES]）由 Renderer::swapWindow 在 SwapBuffers 返回后补。
#include "video/out/win_vsync_trace.h"
#endif
#include "platform/mnp_gl_host.h"  // 【蓝图 K 项】GL 宿主包（窗口+上下文归窗口系统所有）
#include "video/out/peak_estimator.h"  // 【P1-2b】HDR 峰值估计（probe pass + 直方图）
#include <ass/ass.h>  // 【OpenGL 字幕支持】需要 ASS_Image 定义

#ifdef _WIN32
// 【蓝图 P 项 / P2.1 Windows】D3D11VA interop 零拷贝：D3D11 侧半边（C ABI）
#include "render/d3d11_interop.h"
// WGL_NV_DX_interop 函数经宿主 get_proc_address 运行期解析（同 GL 扩展约定，
// 不依赖 wglext.h 原型；access/type 常量取自 WGL_NV_DX_interop 规范）
#define MNP_WGL_ACCESS_READ_ONLY_NV 0x00000000
typedef void* (__stdcall *PFN_wglDXOpenDeviceNV_t)(void* dxDevice);
typedef void* (__stdcall *PFN_wglDXRegisterObjectNV_t)(void* hDevice, void* dxObject,
                                                    unsigned int name,
                                                    unsigned int type,
                                                    unsigned int access);
typedef int (__stdcall *PFN_wglDXUnregisterObjectNV_t)(void* hDevice, void* hObject);
typedef int (__stdcall *PFN_wglDXLockObjectsNV_t)(void* hDevice, int count, void** hObjects);
typedef int (__stdcall *PFN_wglDXUnlockObjectsNV_t)(void* hDevice, int count, void** hObjects);
typedef int (__stdcall *PFN_wglDXCloseDeviceNV_t)(void* hDevice);
static PFN_wglDXOpenDeviceNV_t      g_fn_dx_open = NULL;
static PFN_wglDXRegisterObjectNV_t  g_fn_dx_reg = NULL;
static PFN_wglDXUnregisterObjectNV_t g_fn_dx_unreg = NULL;
static PFN_wglDXLockObjectsNV_t     g_fn_dx_lock = NULL;
static PFN_wglDXUnlockObjectsNV_t   g_fn_dx_unlock = NULL;
static PFN_wglDXCloseDeviceNV_t     g_fn_dx_close = NULL;
static int g_dx_procs_resolved = 0;
#endif // _WIN32

// 【OpenGL 上下文私有数据】
typedef struct {
    GLuint texture_y;       // Y 平面纹理
    GLuint texture_u;       // U 平面纹理
    GLuint texture_v;       // V 平面纹理
    
    // 【字幕纹理】每个 img 碎片的独立纹理数组
    GLuint* subtitle_textures;  // per-image 纹理数组
    int max_subtitle_textures;  // 最大纹理数量
    
    // 【Step 1: 字幕着色器】
    GLuint subtitle_shader_program;  // 字幕着色器程序 ID
    GLint subtitle_uniform_text_texture;  // 字幕纹理采样器位置
    GLint subtitle_uniform_text_color;  // 字幕颜色 uniform
    
    // 【OSD专用Shader】
    GLuint osd_shader_program;  // OSD着色器程序 ID
    GLint osd_uniform_texture;  // OSD纹理采样器位置
    
    GLuint shader_program;  // GLSL 着色器程序（三平面 yuv420p，【S3-a】惰性编译）
    int yuv420p_prog_failed; // 【S3-a】惰性编译失败标记：避免每帧重试，置位后视频层静默
    GLint uniform_y;        // Y 纹理采样器位置
    GLint uniform_u;        // U 纹理采样器位置
    GLint uniform_v;        // V 纹理采样器位置
    GLint uniform_bit_scale; // 【蓝图 2.1】三平面位深对齐系数（yuv420p10le 低位数据 ×64）

    // 【P2.2 色彩管理】YUV→RGB 矩阵与值域展开 uniform（两个程序各一套）
    GLint uniform_yuv2rgb;      // mat3：YUV→RGB 矩阵（列主序）
    GLint uniform_y_off;        // limited range 黑色电平（归一化域）
    GLint uniform_y_scale;      // limited range 亮度缩放（1/动态范围）
    GLint uniform_c_off;        // 色度中心（0.5）
    GLint uniform_c_scale;      // 色度缩放（1/动态范围）
    GLint uniform_yuv2rgb_nv12;
    GLint uniform_y_off_nv12;
    GLint uniform_y_scale_nv12;
    GLint uniform_c_off_nv12;
    GLint uniform_c_scale_nv12;
    GLint uniform_bit_scale_nv12;  // 【蓝图 2.1】NV12/P010 程序位深对齐（P010 ×64）

    // 【P2.5 GPU 后处理】亮度锐化（unsharp mask）
    GLint uniform_y_texel;         // vec2：Y 平面纹素尺寸
    GLint uniform_sharpen;         // float：锐化强度（0=关）
    GLint uniform_y_texel_nv12;
    GLint uniform_sharpen_nv12;
    float sharpen_amount;          // MNP_SHARP 解析值（0=关；calloc 零初始化）

    // 【P2.5】lanczos2 放大（MNP_SCALE）
    GLint uniform_scale_lanczos;       // int：0/1（三平面程序）
    GLint uniform_video_size;          // vec2：视频纹理尺寸
    GLint uniform_scale_lanczos_nv12;
    GLint uniform_video_size_nv12;
    int scale_lanczos_enabled;         // MNP_SCALE 解析值（1=lanczos2 放大）

    // 【P2.2】HDR tone mapping uniform
    GLint uniform_tonemap;             // int：tonemap_mode（三平面程序）
    GLint uniform_tonemap_nv12;
    GLint uniform_tonemap_peak;        // float：源峰值（SDR 白=1 倍数）
    GLint uniform_tonemap_peak_nv12;
    float tonemap_peak;                // MaxCLL/203（0=按 TRC 默认 49.26/4.926）

    // 【P2.5】lanczos 缩放比 uniform（缩小自适应核宽）
    GLint uniform_scale_ratio;
    GLint uniform_scale_ratio_nv12;

    // 【P0-1】8-bit 输出 dither（MNP_DITHER，默认开；=0 关，供同轮 A/B）
    GLint uniform_dither;
    GLint uniform_dither_nv12;
    int dither_enabled;
    // 【P0-3】色度上采样：1=Catmull-Rom（默认开），0=bilinear
    GLint uniform_chroma_cr;
    GLint uniform_chroma_cr_nv12;
    int chroma_cr_enabled;
    // 输出高度上限：超过它就自动退回双线性（4K 预算，修改359）
    int chroma_max_h;
    // 【P0-2】梯度门控抖动（deband 轻量版）：1=按局部亮度梯度调节抖动幅度
    GLint uniform_deband;
    GLint uniform_deband_nv12;
    int deband_enabled;
    // 【P0-4】线性光缩放（MNP_LINEAR_LIGHT，默认关；仅非 1:1 且 SDR 生效）
    GLint uniform_linear_light;
    GLint uniform_linear_light_nv12;
    int linear_light_enabled;
    // 【P1-1】lanczos3 亮度缩放（仅放大；受输出高度门控）
    GLint uniform_scale_lanczos3;
    GLint uniform_scale_lanczos3_nv12;
    int scale_lanczos3_enabled;
    int scale_max_h;
    // 【P1-3】src_2020（源是 BT.2020）+ gamut_mode（0=关 1=矩阵+裁剪 2=矩阵+保亮度压缩）
    GLint uniform_src_2020;
    GLint uniform_src_2020_nv12;
    GLint uniform_gamut_mode;
    GLint uniform_gamut_mode_nv12;
    int gamut_mode_enabled;
    // 【P1-2】tone mapping 曲线（MNP_TONEMAP_CURVE）：0=bt2390（默认）1=reinhard 2=hable 3=mobius
    GLint uniform_tm_curve;
    GLint uniform_tm_curve_nv12;
    int tm_curve;

    // 【P4.1】自适应降分辨率渲染：视频 pass 渲染到半分辨率 FBO，
    // 再 blit 回默认帧缓冲（字幕/OSD/进度仍在全分辨率默认 FB 上绘制）。
    // render_scale_=0 关，2=半分辨率。
    // 【W-⑫ 勘误】这里曾写"像素量降 75%，是音画同步地板(~0.12s)的根治手段"——
    // 实测不成立：`[REND-TIMING]` 四段拆分显示，介入前后 video pass 中位数
    // 9.6 → 9.5ms（没省），因为这段成本主要是**源帧上传**（PBO 映射+memcpy，按源
    // 尺寸算，与 render_scale 无关）+ 提交；而当时的瓶颈大头在 **present（swap 段
    // 12.7~13.8ms，按窗口尺寸算，VSync 绑定）**，半分辨率也碰不到它。
    // 所以本路径只在"GPU 填充真的是瓶颈"（如 4K + lanczos/sharpen/HDR 合成）时才有
    // 可能生效；触发指标 avg_render 覆盖 upload+draw+合成+present，与实际可省的
    // 那一段不是同一件事（判据基线见 bench/verify_p4.1.sh ③ 的四段打印）。
    int render_scale_;             // 0=关 2=半分辨率（除数）
    GLuint fbo_;                   // 降分辨率渲染目标
    GLuint fbo_tex_;               // FBO 颜色附件（RGB10_A2：中间层不落 8-bit）
    int fbo_w_, fbo_h_;
    // 【W-⑫-b】MNP_FILL_BURN 的离屏草稿 FBO（只画到这里，绝不可能碰到可见画面）
    GLuint burn_fb_, burn_tex_;
    int burn_w_, burn_h_;
    // 【P1-2b】HDR 峰值估计：64x36 的 probe FBO + 一个同步读回缓冲
    GLint uniform_probe, uniform_probe_nv12;
    GLuint probe_fbo_, probe_tex_;
    int    probe_failed_;
    MnpPeakEstimator peak_est;
    int    peak_est_enabled;
    // 【P1-1/修改370】两遍可分离 scaler（MNP_SCALER=2pass，仅亮度；默认关）
    int    scale_2pass_enabled;
    int    hscale_failed_;
    GLuint hscale_prog_, hscale_vao_, hscale_vbo_;
    GLint  h_uniform_tex_, h_uniform_video_size_;
    GLint  h_uniform_tex_u_, h_uniform_tex_v_, h_uniform_tex_uv_;
    GLint  h_uniform_two_plane_, h_uniform_bit_scale_;
    GLuint h_tex_, h_fbo_;
    int    h_w_, h_h_;
    GLint  uniform_tex_hy, uniform_tex_hy_nv12;
    GLint  uniform_scale_2pass, uniform_scale_2pass_nv12;
    // 【R2】视频 pass 的 **GPU 实际耗时**（GL_ARB_timer_query）。
    // 为什么单独立这个量：整圈耗时里 present/VSync 占大头（修改107 拆桶实测），
    // 而降分辨率只能缩"绘制目标像素数"这一段 ⇒ 触发该看这一段，否则在 present
    // 主导的机器上必然"介入了却什么都没省"（W-⑫ 的原病根）。
    // 驱动/加载器不支持时 dq_state_<0 ⇒ getter 返回 **-1**（"没这条能力"）而不是 0：
    // 0 留给"能力可用但还没有回收样本"。上层对 <=0 的处置相同（退回旧口径，
    // 能力门控＋可回退），但日志里这两件事必须长得不一样（#61）。
    int  dq_state_;                // 0=未探测 1=可用 -1=不可用
    GLuint dq_ids_[8];             // 时间查询环
    int  dq_write_, dq_read_, dq_pending_;
    double dq_smooth_ms_;          // 已回收结果的滑动均值（ms）
    int  dq_samples_;              // 已回收样本数（上层据此判断"够不够可信"）
    int  dq_stall_warned_;         // 【#61】环满只说一次
    // 【解码路径可观测】建上下文时抓一次 GL_RENDERER（含厂商名），此后只读缓存，
    // 任何线程都能取——不需要当前上下文，专为"管线打印一行结论"服务
    char renderer_name_[160];
    GLuint shader_blit_;           // blit 程序（顶点着色器复用，采样 FBO 纹理）
    GLint uniform_blit_tex_;
    // blit 专用 VAO/VBO：FBO 纹理行序与 CPU 上传纹理相反（FBO v=0 = GL y=0
    // = 渲染内容底部），必须用未翻转的 texcoords，否则画面垂直颠倒
    GLuint blit_vao_;
    GLuint blit_vbo_pos_;
    GLuint blit_vbo_tex_;
    int blit_prog_failed;          // 【S3-b】blit 惰性编译失败标记（置位后自动关降分辨率）

    // 【NV12 双平面支持】Y(R8) + UV交错(RG8)，shader 在 GPU 上完成 YUV->RGB
    GLuint texture_uv;          // UV 交错平面纹理（RG8）
    GLuint shader_program_nv12; // NV12 采样着色器程序
    int nv12_pending;           // 【S3-c】已发射异步编译/链接，状态与 uniform 待首帧回收
    int nv12_prog_failed;       // 【S3-c】回收时确认失败：不再重试，视频层静默
    GLint uniform_y_nv12;       // NV12 程序的 Y 采样器位置
    GLint uniform_uv;           // NV12 程序的 UV 采样器位置
    GLint uniform_uv_swap;      // NV21 时 U/V 互换（1.0=swap）
    int uv_swap;                // 当前帧是否 NV21
    int frame_is_nv12;          // 当前纹理配置：1=双平面（NV12 或 P010），0=YUV420P 三平面
    int frame_is_10bit;         // 当前纹理配置：1=10-bit（R16/RG16），0=8-bit（R8/RG8）

    // 【性能对打 2026-10-17】UI 位图脏标志：内容未变时跳过 TexSubImage2D 上传
    //（管线经 gl_set_osd_upload / gl_set_progress_upload 设置；gl_init 置 1 保证首帧上传）
    int osd_upload_dirty_;
    int progress_upload_dirty_;
    // 【复审修复】UI 纹理原先挂在函数内 static 上：上下文重建后旧 ID 在新上下文
    // 失效（OSD/进度条/频谱静默消失），gl_destroy 也删不到。改为 priv 所有。
    GLuint osd_tex_;  int osd_tex_w_, osd_tex_h_;
    GLuint prog_tex_; int prog_tex_w_, prog_tex_h_;
    GLuint spec_tex_; int spec_tex_w_, spec_tex_h_;

    // 【PBO 异步上传】像素缓冲三缓冲轮转
#define GLR_PBO_RING 3
    GLuint pbo[3][GLR_PBO_RING];       // [平面][轮转槽]
    GLsync pbo_fence[3][GLR_PBO_RING]; // 每槽的 GPU 完成 fence
    GLsizei pbo_size[3];               // 每平面打包数据大小（字节）
    int pbo_planes;                    // PBO 管理的平面数（2=NV12, 3=YUV420P, 0=未初始化）
    int pbo_ring;                      // 当前轮转索引
    
    // 【新增】VAO 和 VBO
    GLuint vao;             // 顶点数组对象
    GLuint vbo_vertices;    // 顶点缓冲区
    GLuint vbo_texcoords;   // 纹理坐标缓冲区
    
    int width;              // 视频宽度
    int height;             // 视频高度
    
    int paused;             // 【修复 2】暂停状态标志

    // 【P2.2 色彩管理】当前帧色彩空间/值域/传递函数（默认 601/limited/SDR，兼容旧行为）
    int frame_color_space;  // MNP_CSP_*
    int frame_color_range;  // MNP_RANGE_*
    int frame_color_trc;    // MNP_TRC_*（【P2.2】HDR tone mapping 判定）
    // 【#56 ⑭】上一次**已经说过**的 (csp,range,trc) 编码；-1 = 这一会话还没说过。
    // 为什么不能拿 frame_color_space 自己的初值当"上次说的值"：默认就是 BT.601，
    // 于是"601 片源"这一路永远不打印 ⇒ 恰恰在"默认值碰巧正确"的情形下没有自证
    // （D3D11 那边每个片源都报，两边不对称就是门禁 ⑭-1g 报出来的那条红）。
    int csp_logged;
    int tonemap_enabled;    // 【P2.2】MNP_TONEMAP（1=HDR 源自动启用 tone mapping）

    // 【P3.1】窗口缩放模式：0=适应 1=填充 2=拉伸
    int view_mode;

    MnpGlHost host;  // 【蓝图 K 项】GL 宿主包（swap/interval/drawable/proc；上下文归窗口系统）

    // ── 【蓝图 P 项 / P2.1 Windows】D3D11VA interop 零拷贝（WGL_NV_DX_interop2）──
    // 双纹理路径：D3D 侧把 planar P010/NV12 拆成 Y(R16/R8) + UV(RG16/RG8)
    // 两张**非 planar** 共享纹理——WGL interop 不支持 planar 格式（注册 P010
    // 只映射出亮度面，色度采样恒 0 → 画面纯绿）。注册后直接复用上面的
    // 双平面程序 shader_program_nv12（位深由 frame_is_interop_10bit 决定）。
    int frame_is_interop;            // 当前帧走 interop（CPU 上传时清零）
    int frame_is_interop_10bit;      // interop 帧位深（P010=1）
    GLuint interop_tex_y;            // 驱动映射的 Y 平面纹理
    GLuint interop_tex_uv;           // 驱动映射的 UV 平面纹理
    int interop_w, interop_h;        // 已注册纹理的视频尺寸
    int interop_locked;              // 本帧已 wglDXLockObjectsNV（gl_render 尾部解锁）
    void* d3d_interop_inst;          // MnpD3D11Interop*（D3D 侧半边实例）
    void* dx_gl_dev;                 // wglDXOpenDeviceNV 句柄
    void* dx_reg_obj_y;              // 已注册对象句柄（Y 平面）
    void* dx_reg_obj_uv;             // 已注册对象句柄（UV 平面）
    void* dx_reg_tex;                // 已注册的 D3D Y 纹理（变化时重注册）

    // ── 【#48-B】program 二进制磁盘缓存 ──
    int  progbin_ok;                 // 能力 + 开关都过了才读写
    int  progbin_formats[16];        // 驱动当前广告的二进制格式（读回时校验用）
    int  progbin_nfmt;
    char progbin_dir[512];           // 缓存目录；建不出来就只是没加速
    int  progbin_hits, progbin_misses, progbin_rejects;   // 收尾打一行，供门禁判据

    // 【修改275】上下文丢失：GL_CONTEXT_LOST（驱动重置/强制重建）或测试钩子置位；
    // 由 take_fault 取走一次，管线据此明确退出而不是黑屏无日志。
    int  device_lost;
    char fault[256];
} GlRendererPriv;

// 【P3.1】视图模式名（OSD 用）
static const char* viewModeName(int mode) {
    switch (mode) {
        case 1:  return "填充";
        case 2:  return "拉伸";
        default: return "适应";
    }
}

// 【YUV 转 RGB 的 GLSL 着色器】
static const char* vertex_shader_src = 
    "#version 330 core\n"
    "layout (location = 0) in vec2 aPos;\n"
    "layout (location = 1) in vec2 aTex;\n"
    "out vec2 vTex;\n"
    "void main() {\n"
    "    gl_Position = vec4(aPos, 0.0, 1.0);\n"
    "    vTex = aTex;\n"
    "}\n";

static const char* fragment_shader_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "uniform sampler2D tex_y;\n"
    "uniform sampler2D tex_u;\n"
    "uniform sampler2D tex_v;\n"
    "uniform float bit_scale;\n"   // 【蓝图 2.1】yuv420p10le 数据在 uint16 低位（10-bit 值 0~1023），
                                   // R16 归一化值比 8-bit 域小 64 倍，需乘 64 对齐；8-bit 纹理填 1.0
    "uniform mat3 yuv2rgb;\n"      // 【P2.2】YUV→RGB 矩阵（按流标记选择 601/709/2020）
    "uniform float y_off;\n"       // 【P2.2】limited range 黑色电平（归一化域）
    "uniform float y_scale;\n"     // 【P2.2】limited range 亮度缩放
    "uniform float c_off;\n"       // 【P2.2】色度中心（0.5）
    "uniform float c_scale;\n"     // 【P2.2】色度缩放
    "uniform vec2 y_texel;\n"      // 【P2.5】Y 平面纹素尺寸（1/宽, 1/高），unsharp 采样步长
    "uniform float sharpen;\n"     // 【P2.5】亮度锐化强度（0=关，MNP_SHARP 控制）
    "uniform int scale_lanczos;\n" // 【P2.5】lanczos2 缩放开关（MNP_SCALE）
    "uniform vec2 video_size;\n"   // 【P2.5】视频纹理像素尺寸（lanczos 相位计算用）
    "uniform vec2 scale_ratio;\n"  // 【P2.5】显示/视频 缩放比（<1=缩小，核宽自适应）
    "uniform int tonemap_mode;\n"  // 【P2.2】0=关 1=PQ 2=HLG（TRC + MNP_TONEMAP 决定）
    "uniform float tonemap_peak;\n"
    "uniform int dither;\n"
    "uniform int chroma_cr;\n"
    "uniform int deband;\n"
    "uniform int linear_light;\n"
    "uniform int scale_lanczos3;\n"
    "uniform int src_2020;\n"
    "uniform int gamut_mode;\n" // 【P2.2】源峰值（MaxCLL/203，SDR 白=1 倍数）
    "uniform int tm_curve;\n"   // 【P1-2】0=bt2390 1=reinhard 2=hable 3=mobius（MNP_TONEMAP_CURVE）
    "uniform int probe;\n"      // 【P1-2b】1=只输出源 PQ 信号（64x36 峰值估计用，不画屏）
    "uniform sampler2D tex_hy;\n"  // 【P1-1】两遍 scaler 的水平遍中间层（MNP_SCALER=2pass）
    "uniform int scale_2pass;\n"   // 【P1-1】1=亮度走 hscale 中间层（只做垂直 6 taps）
    "out vec4 FragColor;\n"
    "// 【P2.2】PQ EOTF（ST 2084）：信号 [0,1] → 线性光 [0,1]（满标 10000nits）\n"
    "vec3 pqEotf(vec3 c) {\n"
    "    const float m1 = 0.1593017578125;\n"
    "    const float m2 = 78.84375;\n"
    "    const float c1 = 0.8359375;\n"
    "    const float c2 = 18.8515625;\n"
    "    const float c3 = 18.6875;\n"
    "    vec3 p = pow(max(c, vec3(0.0)), vec3(1.0 / m2));\n"
    "    vec3 n = max(p - vec3(c1), vec3(0.0));\n"
    "    vec3 d = vec3(c2) - vec3(c3) * p;\n"
    "    return pow(n / d, vec3(1.0 / m1));\n"
    "}\n"
    "// 【P2.2】HLG 逆 OETF（BT.2100）：信号 → 相对线性（满标 ≈1000nits）\n"
    "vec3 hlgInverseOetf(vec3 c) {\n"
    "    vec3 lc = max(c, vec3(0.0));\n"
    "    vec3 log_seg = (exp((lc - vec3(0.55991073)) / vec3(0.17883277)) + vec3(0.28466892)) / vec3(12.0);\n"
    "    vec3 lin_seg = lc * lc / vec3(3.0);\n"
    "    return mix(lin_seg, log_seg, step(vec3(0.5), lc));\n"
    "}\n"
    "// 【P2.2】线性光 Reinhard 扩展（white=映射到 1.0 的亮度）\n"
    "vec3 tonemapReinhard(vec3 c, float white) {\n"
    "    return c * (1.0 + c / vec3(white * white)) / (1.0 + c);\n"
    "}\n"
    "// 【P1-2】tone mapping 曲线（MNP_TONEMAP_CURVE）：输入/输出都是归一化 PQ 信号 x∈[0,1]，\n"
    "// 三者都满足 f(0)=0、f(1)=1（源峰值→SDR 白）且单调递增。\n"
    "float hableU(float t) {\n"
    "    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;\n"
    "    return ((t * (A * t + C * B) + D * E) / (t * (A * t + B) + D * F)) - E / F;\n"
    "}\n"
    "float tonemapCurve1(float x) {\n"
    "    if (tm_curve == 2) return hableU(2.0 * x) / hableU(2.0);   // Uncharted2 filmic，曝光 2\n"
    "    if (tm_curve == 3) {   // Mobius：膝点 t=0.5，肩部 f(1)=0.75 ⇒ 再除 0.75\n"
    "        float g = (x < 0.5) ? x : 0.5 + (x - 0.5) / (2.0 * x);\n"
    "        return g / 0.75;\n"
    "    }\n"
    "    return 2.0 * x / (1.0 + x);   // Reinhard：f(1)=0.5 ⇒ 2x/(1+x)\n"
    "}\n"
    "vec3 tonemapCurve(vec3 x) {\n"
    "    return vec3(tonemapCurve1(x.r), tonemapCurve1(x.g), tonemapCurve1(x.b));\n"
    "}\n"
    "// 【P2.2 精化】PQ OETF（ST 2084 反函数）：线性光 [0,1]（满标 10000nits）→ 信号 [0,1]\n"
    "vec3 pqOetf(vec3 c) {\n"
    "    const float m1 = 0.1593017578125;\n"
    "    const float m2 = 78.84375;\n"
    "    const float c1 = 0.8359375;\n"
    "    const float c2 = 18.8515625;\n"
    "    const float c3 = 18.6875;\n"
    "    vec3 p = pow(max(c, vec3(0.0)), vec3(m1));\n"
    "    vec3 n = vec3(c1) + vec3(c2) * p;\n"
    "    vec3 d = vec3(1.0) + vec3(c3) * p;\n"
    "    return pow(n / d, vec3(m2));\n"
    "}\n"
    "// 【P2.2 精化】BT.2390 EETF（ITU-R BT.2390 §5.3.4，libplacebo 同源公式）\n"
    "// 工作域：PQ 感知信号。x∈[0,srcMax]，srcMax=PQ(源峰值)（10000nits 满标域），\n"
    "// maxLum = PQ(SDR白203nits)/srcMax。膝下线性直通；膝上三次 Hermite 样条\n"
    "// P(ks)=ks、P(1)=maxLum、C¹ 连续；膝点 ks=1.5·maxLum−0.5（规范 §5.3.4 默认）\n"
    "float bt2390Eetf(float x, float srcMax, float maxLum) {\n"
    "    x /= srcMax;                       // 归一化：源峰值→1.0\n"
    "    float ks = 1.5 * maxLum - 0.5;\n"
    "    if (ks < 1.0) {\n"
    "        float tb = (x - ks) / (1.0 - ks);\n"
    "        float tb2 = tb * tb;\n"
    "        float tb3 = tb2 * tb;\n"
    "        float pb = (2.0 * tb3 - 3.0 * tb2 + 1.0) * ks\n"
    "                 + (tb3 - 2.0 * tb2 + tb) * (1.0 - ks)\n"
    "                 + (-2.0 * tb3 + 3.0 * tb2) * maxLum;\n"
    "        x = (x < ks) ? x : pb;\n"
    "    }\n"
    "    return x;\n"
    "}\n"
    "// 【P2.5】lanczos 窗函数（a=2）：|x|>=2 处为 0，x→0 处为 1\n"
    "float lanczos2(float x) {\n"
    "    x = abs(x);\n"
    "    if (x < 0.001) return 1.0;\n"
    "    if (x >= 2.0) return 0.0;\n"
    "    float pix = 3.14159265 * x;\n"
    "    return 2.0 * sin(pix) * sin(pix / 2.0) / (pix * pix);\n"
    "}\n"
    "// 【P2.5】lanczos2 可分离核亮度重采样（自适应支持宽度）：\n"
    "// 放大 S=1（4 taps/轴，边缘锐利无 bilinear 柔化）；缩小 S=1/scale_ratio\n"
    "// （核宽随缩小比扩展抗混叠，上限 8 taps/轴）；色度保持 bilinear\n"
"float sampleYLumaLinear(vec2 uv) {\n"
"    // 4 tap 手动 bilinear（亮度域）：每个 tap 先解到线性亮度，加权后重新编码\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    vec2 f = fract(src);\n"
"    vec2 b = floor(src);\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 2; j++) {\n"
"        for (int i = 0; i < 2; i++) {\n"
"            vec2 tuv = (b + vec2(float(i), float(j)) + 0.5) / video_size;\n"
"            float yn = (texture(tex_y, tuv).r * bit_scale - y_off) * y_scale;\n"
"            float lin = pow(clamp(yn, 0.0, 1.0), 2.2);\n"
"            float w = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);\n"
"            acc += lin * w;\n"
"        }\n"
"    }\n"
"    return pow(max(acc, 0.0), 1.0 / 2.2);\n"
"}\n"
"float lanczos3(float x) {\n"
"    x = abs(x);\n"
"    if (x < 0.0001) return 1.0;\n"
"    if (x >= 3.0) return 0.0;\n"
"    float pix = 3.14159265 * x;\n"
"    return 3.0 * sin(pix) * sin(pix / 3.0) / (pix * pix);\n"
"}\n"
"float sampleYLumaL3(vec2 uv) {\n"
"    // lanczos3（半径 3）6x6 taps，仅放大路径用\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    int i0x = int(floor(src.x)) - 2;\n"
"    int i0y = int(floor(src.y)) - 2;\n"
"    float wx[6]; float wy[6];\n"
"    float sx = 0.0; float sy = 0.0;\n"
"    for (int k = 0; k < 6; k++) {\n"
"        wx[k] = lanczos3(float(i0x + k) - src.x);\n"
"        wy[k] = lanczos3(float(i0y + k) - src.y);\n"
"        sx += wx[k]; sy += wy[k];\n"
"    }\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 6; j++) {\n"
"        for (int i = 0; i < 6; i++) {\n"
"            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / video_size;\n"
"            acc += texture(tex_y, tuv).r * wx[i] * wy[j];\n"
"        }\n"
"    }\n"
"    return acc / max(sx * sy, 1e-6);\n"
"}\n"
"// 【P1-1/修改370】两遍可分离：水平遍已写进 tex_hy（目标宽度 × 源高），\n"
"// 这里只做垂直 6 taps —— 总读取 12 次，而不是单遍 lanczos3 的 36 次。\n"
"float sampleYLuma2P(vec2 uv) {\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    int i0y = int(floor(src.y)) - 2;\n"
"    float wy[6]; float sy = 0.0;\n"
"    for (int k = 0; k < 6; k++) {\n"
"        wy[k] = lanczos3(float(i0y + k) - src.y);\n"
"        sy += wy[k];\n"
"    }\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 6; j++) {\n"
"        acc += texture(tex_hy, vec2(uv.x, (float(i0y + j) + 0.5) / video_size.y)).r * wy[j];\n"
"    }\n"
"    return acc / max(sy, 1e-6);\n"
"}\n"
    "float sampleYLuma(vec2 uv) {\n"
    "    if (scale_lanczos == 0) return texture(tex_y, uv).r;\n"
    "    vec2 src = uv * video_size - 0.5;\n"
    "    vec2 S = max(vec2(1.0), 1.0 / max(scale_ratio, vec2(0.25)));\n"
    "    vec2 taps = min(ceil(S * 4.0), vec2(8.0));\n"
    "    int i0x = int(floor(src.x)) - int(taps.x) / 2 + 1;\n"
    "    int i0y = int(floor(src.y)) - int(taps.y) / 2 + 1;\n"
    "    float wx[8]; float wy[8];\n"
    "    float sx = 0.0; float sy = 0.0;\n"
    "    for (int k = 0; k < 8; k++) {\n"
    "        wx[k] = (float(k) < taps.x) ? lanczos2((float(i0x + k) - src.x) / S.x) : 0.0;\n"
    "        wy[k] = (float(k) < taps.y) ? lanczos2((float(i0y + k) - src.y) / S.y) : 0.0;\n"
    "        sx += wx[k]; sy += wy[k];\n"
    "    }\n"
    "    float acc = 0.0;\n"
    "    for (int j = 0; j < 8; j++) {\n"
    "        if (float(j) >= taps.y) continue;\n"
    "        for (int i = 0; i < 8; i++) {\n"
    "            if (float(i) >= taps.x) continue;\n"
    "            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / video_size;\n"
    "            acc += texture(tex_y, tuv).r * wx[i] * wy[j];\n"
    "        }\n"
    "    }\n"
    "    return acc / (sx * sy);\n"
    "}\n"
    "// 【P2.5】色度平面自适应 lanczos（半分辨率）：消除放大时 bilinear 色度\n"
    "// 造成的彩色镶边（color fringing）\n"
    "float bayer4(vec2 p){\n"
    "    ivec2 i = ivec2(mod(p, 4.0));\n"
    "    int idx = i.y * 4 + i.x;\n"
    "    const float m[16] = float[16](0.0,8.0,2.0,10.0,12.0,4.0,14.0,6.0,\n"
    "                                3.0,11.0,1.0,9.0,15.0,7.0,13.0,5.0);\n"
    "    return (m[idx] + 0.5) / 16.0 - 0.5;\n"
    "}\n"
    "float catmullRom(float d) {\n"
    "    d = abs(d);\n"
    "    if (d < 1.0) return 0.5 * (1.5 * d * d * d - 2.5 * d * d + 1.0);\n"
    "    if (d < 2.0) return 0.5 * (-0.5 * d * d * d + 2.5 * d * d - 4.0 * d + 2.0);\n"
    "    return 0.0;\n"
    "}\n"
    "vec2 sampleChromaCR(vec2 uv, sampler2D tex) {\n"
    "    vec2 csz = video_size * 0.5;\n"
    "    vec2 pos = uv * csz - 0.5;\n"
    "    vec2 f = fract(pos);\n"
    "    vec2 b = floor(pos);\n"
    "    float wx[4]; float wy[4];\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "        wx[i] = catmullRom(float(i) - 1.0 - f.x);\n"
    "        wy[i] = catmullRom(float(i) - 1.0 - f.y);\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    float ws = 0.0;\n"
    "    for (int j = 0; j < 4; j++) {\n"
    "        for (int i = 0; i < 4; i++) {\n"
    // 权重 CR(i-1-f) 属于纹素 b-1..b+2，取样必须同址（旧实现从 b 起取样 ⇒
    // 色度整体右下偏 1 个色度纹素 = 2 个亮度像素；两后端同错，比色门禁看不见）
    "            vec2 tuv = (b + vec2(float(i) - 1.0, float(j) - 1.0) + 0.5) / csz;\n"
    "            float w = wx[i] * wy[j];\n"
    "            acc += texture(tex, tuv).rg * w;\n"
    "            ws += w;\n"
    "        }\n"
    "    }\n"
    "    return acc / max(ws, 1e-6);\n"
    "}\n"
"vec3 gamut2020To709(vec3 c) {\n"
"    // BT.2020 -> BT.709 矩阵（与 HDR 分支同一组常数）\n"
"    vec3 o = vec3(dot(vec3(1.6605, -0.5876, -0.0728), c),\n"
"                  dot(vec3(-0.1246, 1.1329, -0.0083), c),\n"
"                  dot(vec3(-0.0182, -0.1006, 1.1187), c));\n"
"    if (gamut_mode == 2) {\n"
"        // 保亮度色域压缩：亮度不动，色度按需缩到不越界（不硬 clip）\n"
"        float lum = dot(o, vec3(0.2126, 0.7152, 0.0722));\n"
"        float mx = max(o.r, max(o.g, o.b));\n"
"        if (mx > 1.0 && lum < 1.0) {\n"
"            float sc = (1.0 - lum) / max(mx - lum, 1e-4);\n"
"            o = vec3(lum, lum, lum) + (o - vec3(lum, lum, lum)) * sc;\n"
"        }\n"
"    }\n"
"    return clamp(o, 0.0, 1.0);\n"
"}\n"
"// 【P1-3b】保亮度色域压缩（HDR 路径）：2020→709 矩阵后 <0 的通道按亮度不变拉回，\n"
"// 高光由 tone map 保证 ≤1；gamut_mode=1 仍走原来的硬 clip（最后那次 clamp）。\n"
"vec3 compressGamutLinear(vec3 c) {\n"
"    float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
"    float mn = min(c.r, min(c.g, c.b));\n"
"    if (mn >= 0.0 || lum <= 1e-5) return c;\n"
"    float s = min(lum / max(lum - mn, 1e-5), 1.0);\n"
"    return vec3(lum, lum, lum) + (c - vec3(lum, lum, lum)) * s;\n"
"}\n"
    "vec2 sampleChroma(vec2 uv, sampler2D tex) {\n"
    "    if (chroma_cr != 0) return sampleChromaCR(uv, tex);\n"
    "    if (scale_lanczos == 0 || scale_ratio.x < 1.0 || scale_ratio.y < 1.0) return texture(tex, uv).rg;\n"
    "    vec2 csz = video_size * 0.5;\n"
    "    vec2 src = uv * csz - 0.5;\n"
    "    vec2 S = max(vec2(1.0), 1.0 / max(scale_ratio, vec2(0.25)));\n"
    "    vec2 taps = min(ceil(S * 4.0), vec2(8.0));\n"
    "    int i0x = int(floor(src.x)) - int(taps.x) / 2 + 1;\n"
    "    int i0y = int(floor(src.y)) - int(taps.y) / 2 + 1;\n"
    "    float wx[8]; float wy[8];\n"
    "    float sx = 0.0; float sy = 0.0;\n"
    "    for (int k = 0; k < 8; k++) {\n"
    "        wx[k] = (float(k) < taps.x) ? lanczos2((float(i0x + k) - src.x) / S.x) : 0.0;\n"
    "        wy[k] = (float(k) < taps.y) ? lanczos2((float(i0y + k) - src.y) / S.y) : 0.0;\n"
    "        sx += wx[k]; sy += wy[k];\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    for (int j = 0; j < 8; j++) {\n"
    "        if (float(j) >= taps.y) continue;\n"
    "        for (int i = 0; i < 8; i++) {\n"
    "            if (float(i) >= taps.x) continue;\n"
    "            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / csz;\n"
    "            acc += texture(tex, tuv).rg * wx[i] * wy[j];\n"
    "        }\n"
    "    }\n"
    "    return acc / (sx * sy);\n"
    "}\n"
    "// 【P1-1/修改373】色度也进两遍（§16.9 第 2 步）：水平 CR 在 H 遍做（写中间层 G/B，\n"
    "// 只写在偶数行 = 源色度行 2c），这里只做垂直 4 taps CR ⇒ 16 次读取降到 4 次。\n"
    "vec2 sampleChroma2P(vec2 uv) {\n"
    "    vec2 csz = vec2(video_size.x * 0.5, max(ceil(video_size.y * 0.5), 1.0));\n"
    "    vec2 pos = uv * csz - 0.5;\n"
    "    float fy = fract(pos.y);\n"
    "    float by = floor(pos.y);\n"
    "    float wy[4]; float ws = 0.0;\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "        wy[k] = catmullRom(float(k) - 1.0 - fy);\n"
    "        ws += wy[k];\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "        float ty = (2.0 * (by + float(k) - 1.0) + 0.5) / video_size.y;\n"
    "        acc += texture(tex_hy, vec2(uv.x, ty)).gb * wy[k];\n"
    "    }\n"
    "    return (acc / max(ws, 1e-6) - vec2(0.25)) * 2.0;   // 还原色度余量\n"
    "}\n"
    "void main() {\n"
    "    float y0 = sampleYLuma(vTex) * bit_scale;\n"
    "    if (scale_2pass != 0) {\n"
    "        y0 = sampleYLuma2P(vTex);   // H 遍已乘 bit_scale（中间层存 10-bit 对齐域）\n"
    "    } else if (scale_lanczos3 != 0 && scale_ratio.x >= 1.0 && scale_ratio.y >= 1.0) {\n"
    "        y0 = sampleYLumaL3(vTex) * bit_scale;\n"
    "    }\n"
    "    float y = (y0 - y_off) * y_scale;\n"
    "    if (linear_light != 0 && tonemap_mode == 0\n"
    "        && (scale_ratio.x != 1.0 || scale_ratio.y != 1.0)) {\n"
    "        y = sampleYLumaLinear(vTex);\n"
    "        y0 = y;\n"
    "    }\n"
    "    if (sharpen > 0.0 && linear_light == 0) {\n"
    "        // 【P2.5】3x3 高斯模糊 Y（权重 1-2-1），unsharp mask 加回亮度域\n"
    "        vec2 t = y_texel;\n"
    "        float b = texture(tex_y, vTex + t * vec2(-1.0, -1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2( 0.0, -1.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0, -1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2(-1.0,  0.0)).r * bit_scale * 2.0\n"
    "                + y0 * 4.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0,  0.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2(-1.0,  1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2( 0.0,  1.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0,  1.0)).r * bit_scale;\n"
    "        b /= 16.0;\n"
    "        float blur = (b - y_off) * y_scale;\n"
    "        y += sharpen * (y - blur);\n"
    "    }\n"
    "    float u, v;\n"
    "    if (scale_2pass != 0) {\n"
    "        vec2 c2 = sampleChroma2P(vTex);   // H 遍已乘 bit_scale\n"
    "        u = (c2.r - c_off) * c_scale;\n"
    "        v = (c2.g - c_off) * c_scale;\n"
    "    } else {\n"
    "        u = (sampleChroma(vTex, tex_u).r * bit_scale - c_off) * c_scale;\n"
    "        v = (sampleChroma(vTex, tex_v).r * bit_scale - c_off) * c_scale;\n"
    "    }\n"
    "    \n"
    "    // 【P2.2】矩阵按 color_space 选择（BT.601/709/2020），值域按 range 展开\n"
    "    vec3 rgb = yuv2rgb * vec3(y, u, v);\n"
    "    // 【P1-2b】峰值估计 probe：直接输出源 PQ 信号（不做 2020→709 / tone map），\n"
    "    // 每 ~45 帧画一次 64x36，读回取 99.5 分位当源峰值（MNP_PEAK_EST）。\n"
    "    if (probe != 0) { FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0); return; }\n"
    "    // 【P1-3】SDR 的 BT.2020 源此前没有 2020->709 转换（只 HDR 路径有）\n"
    "    if (src_2020 != 0 && tonemap_mode == 0 && gamut_mode > 0) {\n"
    "        rgb = gamut2020To709(rgb);\n"
    "    }\n"
    "    // 【P2.2】HDR tone mapping（PQ/HLG → SDR；BT.2390 EETF + 2020→709 色域）\n"
    "    if (tonemap_mode > 0) {\n"
    "        vec3 lin;\n"
    "        float peak;\n"
    "        if (tonemap_mode == 1) {\n"
    "            lin = pqEotf(clamp(rgb, 0.0, 1.0)) * 49.26;\n"   // 10000nits / 203SDR白
    "            peak = 49.26;\n"
    "        } else {\n"
    "            lin = hlgInverseOetf(clamp(rgb, 0.0, 1.0)) * 4.926;\n"  // 1000/203
    "            peak = 4.926;\n"
    "        }\n"
    "        lin = mat3(1.6605, -0.1246, -0.0182,\n"
    "                  -0.5876,  1.1329, -0.1006,\n"
    "                  -0.0728, -0.0083,  1.1187) * max(lin, vec3(0.0));\n"
    "        // 【P1-3b】MNP_GAMUT=2：保亮度压缩越界色度（不把负通道硬裁成 0）\n"
    "        if (gamut_mode == 2) lin = compressGamutLinear(lin);\n"
    "        // 源峰值：MaxCLL（tonemap_peak）参与时取 min(峰值, MaxCLL)\n"
    "        // 【P1-2b】守卫用 >0 而不是 >1：估计值可能 <1（峰值低于 203nits 的源），\n"
    "        // 旧守卫会把这类合法峰值当（未设置）吞掉（实测 gray50 96nits 被忽略）。\n"
    "        float srcPeak = (tonemap_peak > 0.0 && tonemap_peak < peak)\n"
    "                      ? tonemap_peak : peak;\n"
    "        float pq203 = pqOetf(vec3(203.0 / 10000.0)).r;   // PQ(SDR 白)≈0.5796\n"
    "        float srcMaxPQ = pqOetf(vec3(srcPeak / 49.26)).r;\n"
    "        vec3 xq = pqOetf(clamp(lin, vec3(0.0), vec3(srcPeak)) / 49.26) / srcMaxPQ;\n"
    "        if (tm_curve == 0) {\n"
    "            // 【P2.2 精化】BT.2390 EETF（PQ 感知域逐通道样条，替旧 Reinhard）\n"
    "            // EETF 内部自己做 /srcMax 归一化，这里必须传未归一化信号（xq*srcMax）——\n"
    "            // 传 xq 就是归一化两次，MaxCLL 夹具上会把画面压成白（修改366 修正）。\n"
    "            float maxLum = pq203 / srcMaxPQ;\n"
    "            vec3 sig = vec3(bt2390Eetf(xq.r * srcMaxPQ, srcMaxPQ, maxLum),\n"
    "                            bt2390Eetf(xq.g * srcMaxPQ, srcMaxPQ, maxLum),\n"
    "                            bt2390Eetf(xq.b * srcMaxPQ, srcMaxPQ, maxLum)) * srcMaxPQ;\n"
    "            rgb = pow(clamp(pqEotf(sig) * 49.26, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));\n"
    "        } else {\n"
    "            // 【P1-2】Reinhard/Hable/Mobius：曲线作用在归一化 PQ 域，再按 pq203 缩放\n"
    "            // ⇒ 源峰值落到 SDR 白、黑保持 0；中间调比 BT.2390 更暗（见 BLUEPRINT §16.10）。\n"
    "            vec3 sig = tonemapCurve(xq) * pq203;\n"
    "            rgb = pow(clamp(pqEotf(sig) * 49.26, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));\n"
    "        }\n"
    "    }\n"
    "    \n"
    "    float ditherAmp = 1.0;\n"
    "    if (deband != 0) {\n"
    "        float gx = texture(tex_y, vTex + vec2(y_texel.x, 0.0)).r\n"
    "               - texture(tex_y, vTex - vec2(y_texel.x, 0.0)).r;\n"
    "        float gy = texture(tex_y, vTex + vec2(0.0, y_texel.y)).r\n"
    "               - texture(tex_y, vTex - vec2(0.0, y_texel.y)).r;\n"
    "        ditherAmp = 1.0 - smoothstep(0.002, 0.03, sqrt(gx * gx + gy * gy));\n"
    "    }\n"
    "    if (dither != 0) rgb += bayer4(gl_FragCoord.xy) / 255.0 * ditherAmp;\n"
    "    FragColor = vec4(clamp(rgb, vec3(0.0), vec3(1.0)), 1.0);\n"
    "}\n";

// 【NV12 双平面 Fragment Shader】Y 平面 R8 + UV 交错平面 RG8，GPU 上完成 YUV->RGB
// uv.r = U, uv.g = V；NV21 时由 uv_swap uniform 互换
static const char* fragment_shader_nv12_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "uniform sampler2D tex_y;\n"
    "uniform sampler2D tex_uv;\n"
    "uniform float uv_swap;\n"
    "uniform float bit_scale;\n"   // 【蓝图 2.1】本程序恒为 1.0：P010 数据在 16-bit
                                   // 高位，R16/RG16 归一化后已与 8-bit 同域；
                                   // 三平面 YUV420P10（低位数据）的 ×64 在另一程序
    "uniform mat3 yuv2rgb;\n"      // 【P2.2】YUV→RGB 矩阵
    "uniform float y_off;\n"       // 【P2.2】limited range 黑色电平
    "uniform float y_scale;\n"     // 【P2.2】limited range 亮度缩放
    "uniform float c_off;\n"       // 【P2.2】色度中心
    "uniform float c_scale;\n"     // 【P2.2】色度缩放
    "uniform vec2 y_texel;\n"      // 【P2.5】Y 平面纹素尺寸（1/宽, 1/高）
    "uniform float sharpen;\n"     // 【P2.5】亮度锐化强度（0=关，MNP_SHARP 控制）
    "uniform int scale_lanczos;\n" // 【P2.5】lanczos2 缩放开关（与三平面程序一致）
    "uniform vec2 video_size;\n"   // 【P2.5】视频纹理像素尺寸
    "uniform vec2 scale_ratio;\n"  // 【P2.5】显示/视频 缩放比
    "uniform int tonemap_mode;\n"  // 【P2.2】0=关 1=PQ 2=HLG
    "uniform float tonemap_peak;\n"
    "uniform int dither;\n"
    "uniform int chroma_cr;\n"
    "uniform int deband;\n"
    "uniform int linear_light;\n"
    "uniform int scale_lanczos3;\n"
    "uniform int src_2020;\n"
    "uniform int gamut_mode;\n" // 【P2.2】源峰值（MaxCLL/203）
    "uniform int tm_curve;\n"   // 【P1-2】0=bt2390 1=reinhard 2=hable 3=mobius（MNP_TONEMAP_CURVE）
    "uniform int probe;\n"      // 【P1-2b】1=只输出源 PQ 信号（64x36 峰值估计用，不画屏）
    "uniform sampler2D tex_hy;\n"  // 【P1-1】两遍 scaler 的水平遍中间层（MNP_SCALER=2pass）
    "uniform int scale_2pass;\n"   // 【P1-1】1=亮度走 hscale 中间层（只做垂直 6 taps）
    "out vec4 FragColor;\n"
    "vec3 pqEotf(vec3 c) {\n"
    "    const float m1 = 0.1593017578125;\n"
    "    const float m2 = 78.84375;\n"
    "    const float c1 = 0.8359375;\n"
    "    const float c2 = 18.8515625;\n"
    "    const float c3 = 18.6875;\n"
    "    vec3 p = pow(max(c, vec3(0.0)), vec3(1.0 / m2));\n"
    "    vec3 n = max(p - vec3(c1), vec3(0.0));\n"
    "    vec3 d = vec3(c2) - vec3(c3) * p;\n"
    "    return pow(n / d, vec3(1.0 / m1));\n"
    "}\n"
    "vec3 hlgInverseOetf(vec3 c) {\n"
    "    vec3 lc = max(c, vec3(0.0));\n"
    "    vec3 log_seg = (exp((lc - vec3(0.55991073)) / vec3(0.17883277)) + vec3(0.28466892)) / vec3(12.0);\n"
    "    vec3 lin_seg = lc * lc / vec3(3.0);\n"
    "    return mix(lin_seg, log_seg, step(vec3(0.5), lc));\n"
    "}\n"
    "vec3 tonemapReinhard(vec3 c, float white) {\n"
    "    return c * (1.0 + c / vec3(white * white)) / (1.0 + c);\n"
    "}\n"
    "// 【P1-2】tone mapping 曲线（MNP_TONEMAP_CURVE）：输入/输出都是归一化 PQ 信号 x∈[0,1]，\n"
    "// 三者都满足 f(0)=0、f(1)=1（源峰值→SDR 白）且单调递增。\n"
    "float hableU(float t) {\n"
    "    const float A = 0.15, B = 0.50, C = 0.10, D = 0.20, E = 0.02, F = 0.30;\n"
    "    return ((t * (A * t + C * B) + D * E) / (t * (A * t + B) + D * F)) - E / F;\n"
    "}\n"
    "float tonemapCurve1(float x) {\n"
    "    if (tm_curve == 2) return hableU(2.0 * x) / hableU(2.0);   // Uncharted2 filmic，曝光 2\n"
    "    if (tm_curve == 3) {   // Mobius：膝点 t=0.5，肩部 f(1)=0.75 ⇒ 再除 0.75\n"
    "        float g = (x < 0.5) ? x : 0.5 + (x - 0.5) / (2.0 * x);\n"
    "        return g / 0.75;\n"
    "    }\n"
    "    return 2.0 * x / (1.0 + x);   // Reinhard：f(1)=0.5 ⇒ 2x/(1+x)\n"
    "}\n"
    "vec3 tonemapCurve(vec3 x) {\n"
    "    return vec3(tonemapCurve1(x.r), tonemapCurve1(x.g), tonemapCurve1(x.b));\n"
    "}\n"
    "// 【P2.2 精化】PQ OETF（ST 2084 反函数）\n"
    "vec3 pqOetf(vec3 c) {\n"
    "    const float m1 = 0.1593017578125;\n"
    "    const float m2 = 78.84375;\n"
    "    const float c1 = 0.8359375;\n"
    "    const float c2 = 18.8515625;\n"
    "    const float c3 = 18.6875;\n"
    "    vec3 p = pow(max(c, vec3(0.0)), vec3(m1));\n"
    "    vec3 n = vec3(c1) + vec3(c2) * p;\n"
    "    vec3 d = vec3(1.0) + vec3(c3) * p;\n"
    "    return pow(n / d, vec3(m2));\n"
    "}\n"
    "// 【P2.2 精化】BT.2390 EETF（ITU-R BT.2390 §5.3.4，libplacebo 同源公式）\n"
    "float bt2390Eetf(float x, float srcMax, float maxLum) {\n"
    "    x /= srcMax;\n"
    "    float ks = 1.5 * maxLum - 0.5;\n"
    "    if (ks < 1.0) {\n"
    "        float tb = (x - ks) / (1.0 - ks);\n"
    "        float tb2 = tb * tb;\n"
    "        float tb3 = tb2 * tb;\n"
    "        float pb = (2.0 * tb3 - 3.0 * tb2 + 1.0) * ks\n"
    "                 + (tb3 - 2.0 * tb2 + tb) * (1.0 - ks)\n"
    "                 + (-2.0 * tb3 + 3.0 * tb2) * maxLum;\n"
    "        x = (x < ks) ? x : pb;\n"
    "    }\n"
    "    return x;\n"
    "}\n"
    "float lanczos2(float x) {\n"
    "    x = abs(x);\n"
    "    if (x < 0.001) return 1.0;\n"
    "    if (x >= 2.0) return 0.0;\n"
    "    float pix = 3.14159265 * x;\n"
    "    return 2.0 * sin(pix) * sin(pix / 2.0) / (pix * pix);\n"
    "}\n"
"float sampleYLumaLinear(vec2 uv) {\n"
"    // 4 tap 手动 bilinear（亮度域）：每个 tap 先解到线性亮度，加权后重新编码\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    vec2 f = fract(src);\n"
"    vec2 b = floor(src);\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 2; j++) {\n"
"        for (int i = 0; i < 2; i++) {\n"
"            vec2 tuv = (b + vec2(float(i), float(j)) + 0.5) / video_size;\n"
"            float yn = (texture(tex_y, tuv).r * bit_scale - y_off) * y_scale;\n"
"            float lin = pow(clamp(yn, 0.0, 1.0), 2.2);\n"
"            float w = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);\n"
"            acc += lin * w;\n"
"        }\n"
"    }\n"
"    return pow(max(acc, 0.0), 1.0 / 2.2);\n"
"}\n"
"float lanczos3(float x) {\n"
"    x = abs(x);\n"
"    if (x < 0.0001) return 1.0;\n"
"    if (x >= 3.0) return 0.0;\n"
"    float pix = 3.14159265 * x;\n"
"    return 3.0 * sin(pix) * sin(pix / 3.0) / (pix * pix);\n"
"}\n"
"float sampleYLumaL3(vec2 uv) {\n"
"    // lanczos3（半径 3）6x6 taps，仅放大路径用\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    int i0x = int(floor(src.x)) - 2;\n"
"    int i0y = int(floor(src.y)) - 2;\n"
"    float wx[6]; float wy[6];\n"
"    float sx = 0.0; float sy = 0.0;\n"
"    for (int k = 0; k < 6; k++) {\n"
"        wx[k] = lanczos3(float(i0x + k) - src.x);\n"
"        wy[k] = lanczos3(float(i0y + k) - src.y);\n"
"        sx += wx[k]; sy += wy[k];\n"
"    }\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 6; j++) {\n"
"        for (int i = 0; i < 6; i++) {\n"
"            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / video_size;\n"
"            acc += texture(tex_y, tuv).r * wx[i] * wy[j];\n"
"        }\n"
"    }\n"
"    return acc / max(sx * sy, 1e-6);\n"
"}\n"
"// 【P1-1/修改370】两遍可分离：水平遍已写进 tex_hy（目标宽度 × 源高），\n"
"// 这里只做垂直 6 taps —— 总读取 12 次，而不是单遍 lanczos3 的 36 次。\n"
"float sampleYLuma2P(vec2 uv) {\n"
"    vec2 src = uv * video_size - 0.5;\n"
"    int i0y = int(floor(src.y)) - 2;\n"
"    float wy[6]; float sy = 0.0;\n"
"    for (int k = 0; k < 6; k++) {\n"
"        wy[k] = lanczos3(float(i0y + k) - src.y);\n"
"        sy += wy[k];\n"
"    }\n"
"    float acc = 0.0;\n"
"    for (int j = 0; j < 6; j++) {\n"
"        acc += texture(tex_hy, vec2(uv.x, (float(i0y + j) + 0.5) / video_size.y)).r * wy[j];\n"
"    }\n"
"    return acc / max(sy, 1e-6);\n"
"}\n"
    "float sampleYLuma(vec2 uv) {\n"
    "    if (scale_lanczos == 0) return texture(tex_y, uv).r;\n"
    "    vec2 src = uv * video_size - 0.5;\n"
    "    vec2 S = max(vec2(1.0), 1.0 / max(scale_ratio, vec2(0.25)));\n"
    "    vec2 taps = min(ceil(S * 4.0), vec2(8.0));\n"
    "    int i0x = int(floor(src.x)) - int(taps.x) / 2 + 1;\n"
    "    int i0y = int(floor(src.y)) - int(taps.y) / 2 + 1;\n"
    "    float wx[8]; float wy[8];\n"
    "    float sx = 0.0; float sy = 0.0;\n"
    "    for (int k = 0; k < 8; k++) {\n"
    "        wx[k] = (float(k) < taps.x) ? lanczos2((float(i0x + k) - src.x) / S.x) : 0.0;\n"
    "        wy[k] = (float(k) < taps.y) ? lanczos2((float(i0y + k) - src.y) / S.y) : 0.0;\n"
    "        sx += wx[k]; sy += wy[k];\n"
    "    }\n"
    "    float acc = 0.0;\n"
    "    for (int j = 0; j < 8; j++) {\n"
    "        if (float(j) >= taps.y) continue;\n"
    "        for (int i = 0; i < 8; i++) {\n"
    "            if (float(i) >= taps.x) continue;\n"
    "            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / video_size;\n"
    "            acc += texture(tex_y, tuv).r * wx[i] * wy[j];\n"
    "        }\n"
    "    }\n"
    "    return acc / (sx * sy);\n"
    "}\n"
    "float bayer4(vec2 p){\n"
    "    ivec2 i = ivec2(mod(p, 4.0));\n"
    "    int idx = i.y * 4 + i.x;\n"
    "    const float m[16] = float[16](0.0,8.0,2.0,10.0,12.0,4.0,14.0,6.0,\n"
    "                                3.0,11.0,1.0,9.0,15.0,7.0,13.0,5.0);\n"
    "    return (m[idx] + 0.5) / 16.0 - 0.5;\n"
    "}\n"
    "float catmullRom(float d) {\n"
    "    d = abs(d);\n"
    "    if (d < 1.0) return 0.5 * (1.5 * d * d * d - 2.5 * d * d + 1.0);\n"
    "    if (d < 2.0) return 0.5 * (-0.5 * d * d * d + 2.5 * d * d - 4.0 * d + 2.0);\n"
    "    return 0.0;\n"
    "}\n"
    "vec2 sampleChromaCR(vec2 uv, sampler2D tex) {\n"
    "    vec2 csz = video_size * 0.5;\n"
    "    vec2 pos = uv * csz - 0.5;\n"
    "    vec2 f = fract(pos);\n"
    "    vec2 b = floor(pos);\n"
    "    float wx[4]; float wy[4];\n"
    "    for (int i = 0; i < 4; i++) {\n"
    "        wx[i] = catmullRom(float(i) - 1.0 - f.x);\n"
    "        wy[i] = catmullRom(float(i) - 1.0 - f.y);\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    float ws = 0.0;\n"
    "    for (int j = 0; j < 4; j++) {\n"
    "        for (int i = 0; i < 4; i++) {\n"
    // 权重 CR(i-1-f) 属于纹素 b-1..b+2，取样必须同址（旧实现从 b 起取样 ⇒
    // 色度整体右下偏 1 个色度纹素 = 2 个亮度像素；两后端同错，比色门禁看不见）
    "            vec2 tuv = (b + vec2(float(i) - 1.0, float(j) - 1.0) + 0.5) / csz;\n"
    "            float w = wx[i] * wy[j];\n"
    "            acc += texture(tex, tuv).rg * w;\n"
    "            ws += w;\n"
    "        }\n"
    "    }\n"
    "    return acc / max(ws, 1e-6);\n"
    "}\n"
"vec3 gamut2020To709(vec3 c) {\n"
"    // BT.2020 -> BT.709 矩阵（与 HDR 分支同一组常数）\n"
"    vec3 o = vec3(dot(vec3(1.6605, -0.5876, -0.0728), c),\n"
"                  dot(vec3(-0.1246, 1.1329, -0.0083), c),\n"
"                  dot(vec3(-0.0182, -0.1006, 1.1187), c));\n"
"    if (gamut_mode == 2) {\n"
"        // 保亮度色域压缩：亮度不动，色度按需缩到不越界（不硬 clip）\n"
"        float lum = dot(o, vec3(0.2126, 0.7152, 0.0722));\n"
"        float mx = max(o.r, max(o.g, o.b));\n"
"        if (mx > 1.0 && lum < 1.0) {\n"
"            float sc = (1.0 - lum) / max(mx - lum, 1e-4);\n"
"            o = vec3(lum, lum, lum) + (o - vec3(lum, lum, lum)) * sc;\n"
"        }\n"
"    }\n"
"    return clamp(o, 0.0, 1.0);\n"
"}\n"
"// 【P1-3b】保亮度色域压缩（HDR 路径）：2020→709 矩阵后 <0 的通道按亮度不变拉回，\n"
"// 高光由 tone map 保证 ≤1；gamut_mode=1 仍走原来的硬 clip（最后那次 clamp）。\n"
"vec3 compressGamutLinear(vec3 c) {\n"
"    float lum = dot(c, vec3(0.2126, 0.7152, 0.0722));\n"
"    float mn = min(c.r, min(c.g, c.b));\n"
"    if (mn >= 0.0 || lum <= 1e-5) return c;\n"
"    float s = min(lum / max(lum - mn, 1e-5), 1.0);\n"
"    return vec3(lum, lum, lum) + (c - vec3(lum, lum, lum)) * s;\n"
"}\n"
    "vec2 sampleChroma(vec2 uv, sampler2D tex) {\n"
    "    if (chroma_cr != 0) return sampleChromaCR(uv, tex);\n"
    "    if (scale_lanczos == 0 || scale_ratio.x < 1.0 || scale_ratio.y < 1.0) return texture(tex, uv).rg;\n"
    "    vec2 csz = video_size * 0.5;\n"
    "    vec2 src = uv * csz - 0.5;\n"
    "    vec2 S = max(vec2(1.0), 1.0 / max(scale_ratio, vec2(0.25)));\n"
    "    vec2 taps = min(ceil(S * 4.0), vec2(8.0));\n"
    "    int i0x = int(floor(src.x)) - int(taps.x) / 2 + 1;\n"
    "    int i0y = int(floor(src.y)) - int(taps.y) / 2 + 1;\n"
    "    float wx[8]; float wy[8];\n"
    "    float sx = 0.0; float sy = 0.0;\n"
    "    for (int k = 0; k < 8; k++) {\n"
    "        wx[k] = (float(k) < taps.x) ? lanczos2((float(i0x + k) - src.x) / S.x) : 0.0;\n"
    "        wy[k] = (float(k) < taps.y) ? lanczos2((float(i0y + k) - src.y) / S.y) : 0.0;\n"
    "        sx += wx[k]; sy += wy[k];\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    for (int j = 0; j < 8; j++) {\n"
    "        if (float(j) >= taps.y) continue;\n"
    "        for (int i = 0; i < 8; i++) {\n"
    "            if (float(i) >= taps.x) continue;\n"
    "            vec2 tuv = (vec2(float(i0x + i), float(i0y + j)) + 0.5) / csz;\n"
    "            acc += texture(tex, tuv).rg * wx[i] * wy[j];\n"
    "        }\n"
    "    }\n"
    "    return acc / (sx * sy);\n"
    "}\n"
    "// 【P1-1/修改373】色度也进两遍（§16.9 第 2 步）：水平 CR 在 H 遍做（写中间层 G/B，\n"
    "// 只写在偶数行 = 源色度行 2c），这里只做垂直 4 taps CR ⇒ 16 次读取降到 4 次。\n"
    "vec2 sampleChroma2P(vec2 uv) {\n"
    "    vec2 csz = vec2(video_size.x * 0.5, max(ceil(video_size.y * 0.5), 1.0));\n"
    "    vec2 pos = uv * csz - 0.5;\n"
    "    float fy = fract(pos.y);\n"
    "    float by = floor(pos.y);\n"
    "    float wy[4]; float ws = 0.0;\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "        wy[k] = catmullRom(float(k) - 1.0 - fy);\n"
    "        ws += wy[k];\n"
    "    }\n"
    "    vec2 acc = vec2(0.0);\n"
    "    for (int k = 0; k < 4; k++) {\n"
    "        float ty = (2.0 * (by + float(k) - 1.0) + 0.5) / video_size.y;\n"
    "        acc += texture(tex_hy, vec2(uv.x, ty)).gb * wy[k];\n"
    "    }\n"
    "    return (acc / max(ws, 1e-6) - vec2(0.25)) * 2.0;   // 还原色度余量\n"
    "}\n"
    "void main() {\n"
    "    float y0 = sampleYLuma(vTex) * bit_scale;\n"
    "    if (scale_2pass != 0) {\n"
    "        y0 = sampleYLuma2P(vTex);   // H 遍已乘 bit_scale（中间层存 10-bit 对齐域）\n"
    "    } else if (scale_lanczos3 != 0 && scale_ratio.x >= 1.0 && scale_ratio.y >= 1.0) {\n"
    "        y0 = sampleYLumaL3(vTex) * bit_scale;\n"
    "    }\n"
    "    float y = (y0 - y_off) * y_scale;\n"
    "    if (linear_light != 0 && tonemap_mode == 0\n"
    "        && (scale_ratio.x != 1.0 || scale_ratio.y != 1.0)) {\n"
    "        y = sampleYLumaLinear(vTex);\n"
    "        y0 = y;\n"
    "    }\n"
    "    if (sharpen > 0.0 && linear_light == 0) {\n"
    "        // 【P2.5】3x3 高斯模糊 Y，unsharp mask 加回亮度域\n"
    "        vec2 t = y_texel;\n"
    "        float b = texture(tex_y, vTex + t * vec2(-1.0, -1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2( 0.0, -1.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0, -1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2(-1.0,  0.0)).r * bit_scale * 2.0\n"
    "                + y0 * 4.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0,  0.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2(-1.0,  1.0)).r * bit_scale\n"
    "                + texture(tex_y, vTex + t * vec2( 0.0,  1.0)).r * bit_scale * 2.0\n"
    "                + texture(tex_y, vTex + t * vec2( 1.0,  1.0)).r * bit_scale;\n"
    "        b /= 16.0;\n"
    "        float blur = (b - y_off) * y_scale;\n"
    "        y += sharpen * (y - blur);\n"
    "    }\n"
    "    vec2 uv_raw = (scale_2pass != 0) ? sampleChroma2P(vTex)\n"
    "                                    : sampleChroma(vTex, tex_uv).rg * bit_scale;\n"
    "    float u = (mix(uv_raw.r, uv_raw.g, uv_swap) - c_off) * c_scale;\n"
    "    float v = (mix(uv_raw.g, uv_raw.r, uv_swap) - c_off) * c_scale;\n"
    "    \n"
    "    // 【P2.2】矩阵按 color_space 选择（BT.601/709/2020），值域按 range 展开\n"
    "    vec3 rgb = yuv2rgb * vec3(y, u, v);\n"
    "    // 【P1-2b】峰值估计 probe：直接输出源 PQ 信号（不做 2020→709 / tone map），\n"
    "    // 每 ~45 帧画一次 64x36，读回取 99.5 分位当源峰值（MNP_PEAK_EST）。\n"
    "    if (probe != 0) { FragColor = vec4(clamp(rgb, 0.0, 1.0), 1.0); return; }\n"
    "    // 【P1-3】SDR 的 BT.2020 源此前没有 2020->709 转换（只 HDR 路径有）\n"
    "    if (src_2020 != 0 && tonemap_mode == 0 && gamut_mode > 0) {\n"
    "        rgb = gamut2020To709(rgb);\n"
    "    }\n"
    "    // 【P2.2】HDR tone mapping（BT.2390 EETF，与三平面程序一致）\n"
    "    if (tonemap_mode > 0) {\n"
    "        vec3 lin;\n"
    "        float peak;\n"
    "        if (tonemap_mode == 1) {\n"
    "            lin = pqEotf(clamp(rgb, 0.0, 1.0)) * 49.26;\n"
    "            peak = 49.26;\n"
    "        } else {\n"
    "            lin = hlgInverseOetf(clamp(rgb, 0.0, 1.0)) * 4.926;\n"
    "            peak = 4.926;\n"
    "        }\n"
    "        lin = mat3(1.6605, -0.1246, -0.0182,\n"
    "                  -0.5876,  1.1329, -0.1006,\n"
    "                  -0.0728, -0.0083,  1.1187) * max(lin, vec3(0.0));\n"
    "        // 【P1-3b】MNP_GAMUT=2：保亮度压缩越界色度（不把负通道硬裁成 0）\n"
    "        if (gamut_mode == 2) lin = compressGamutLinear(lin);\n"
    "        float srcPeak = (tonemap_peak > 0.0 && tonemap_peak < peak)\n"
    "                      ? tonemap_peak : peak;\n"
    "        float pq203 = pqOetf(vec3(203.0 / 10000.0)).r;\n"
    "        float srcMaxPQ = pqOetf(vec3(srcPeak / 49.26)).r;\n"
    "        vec3 xq = pqOetf(clamp(lin, vec3(0.0), vec3(srcPeak)) / 49.26) / srcMaxPQ;\n"
    "        if (tm_curve == 0) {\n"
    "            // 【P2.2 精化】BT.2390 EETF（PQ 感知域逐通道样条，替旧 Reinhard）\n"
    "            // EETF 内部自己做 /srcMax 归一化，这里必须传未归一化信号（xq*srcMax）——\n"
    "            // 传 xq 就是归一化两次，MaxCLL 夹具上会把画面压成白（修改366 修正）。\n"
    "            float maxLum = pq203 / srcMaxPQ;\n"
    "            vec3 sig = vec3(bt2390Eetf(xq.r * srcMaxPQ, srcMaxPQ, maxLum),\n"
    "                            bt2390Eetf(xq.g * srcMaxPQ, srcMaxPQ, maxLum),\n"
    "                            bt2390Eetf(xq.b * srcMaxPQ, srcMaxPQ, maxLum)) * srcMaxPQ;\n"
    "            rgb = pow(clamp(pqEotf(sig) * 49.26, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));\n"
    "        } else {   // 【P1-2】Reinhard/Hable/Mobius（与三平面程序逐式一致）\n"
    "            vec3 sig = tonemapCurve(xq) * pq203;\n"
    "            rgb = pow(clamp(pqEotf(sig) * 49.26, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));\n"
    "        }\n"
    "    }\n"
    "    \n"
    "    float ditherAmp = 1.0;\n"
    "    if (deband != 0) {\n"
    "        float gx = texture(tex_y, vTex + vec2(y_texel.x, 0.0)).r\n"
    "               - texture(tex_y, vTex - vec2(y_texel.x, 0.0)).r;\n"
    "        float gy = texture(tex_y, vTex + vec2(0.0, y_texel.y)).r\n"
    "               - texture(tex_y, vTex - vec2(0.0, y_texel.y)).r;\n"
    "        ditherAmp = 1.0 - smoothstep(0.002, 0.03, sqrt(gx * gx + gy * gy));\n"
    "    }\n"
    "    if (dither != 0) rgb += bayer4(gl_FragCoord.xy) / 255.0 * ditherAmp;\n"
    "    FragColor = vec4(clamp(rgb, vec3(0.0), vec3(1.0)), 1.0);\n"
    "}\n";

// 【Step 1: 字幕 Fragment Shader】
static const char* subtitle_fragment_shader_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "out vec4 FragColor;\n"
    "uniform sampler2D textTexture;\n"
    "uniform vec4 textColor;\n"
    "void main() {\n"
    "    float alpha = texture(textTexture, vTex).r;\n"  // GL_R8 自动归一化: bitmap=255 -> 1.0, bitmap=0 -> 0.0
    "    if (alpha < 0.01) discard;\n"  // 完全透明的像素丢弃
    "    FragColor = vec4(textColor.rgb, alpha);\n"  // 白色文字 + alpha 混合
    "}\n";

// 【P4.1】blit Fragment Shader：全屏采样降分辨率 FBO 纹理（双线性放大）
static const char* blit_fragment_shader_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "uniform sampler2D blitTex;\n"
    "out vec4 FragColor;\n"
    "void main() {\n"
    "    FragColor = texture(blitTex, vTex);\n"
    "}\n";

// 【OSD专用Shader】直接输出RGBA颜色，不做任何变色
// 【P1-1/修改370】两遍可分离 scaler 的**水平遍**：6 taps lanczos3，
// 输出到 (目标宽 × 源高) 的中间层；只重采样亮度（Y 平面原始归一化值，
// 不含 bit_scale/值域展开——那些仍由主 pass 统一做）。
static const char* hscale_fragment_shader_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "uniform sampler2D tex_y;\n"
    "uniform sampler2D tex_u;\n"
    "uniform sampler2D tex_v;\n"
    "uniform sampler2D tex_uv;\n"
    "uniform int two_plane;\n"
    "uniform float bit_scale;\n"
    "uniform vec2 video_size;\n"
    "out vec4 FragColor;\n"
    "float lanczos3(float x) {\n"
    "    x = abs(x);\n"
    "    if (x < 0.0001) return 1.0;\n"
    "    if (x >= 3.0) return 0.0;\n"
    "    float pix = 3.14159265 * x;\n"
    "    return 3.0 * sin(pix) * sin(pix / 3.0) / (pix * pix);\n"
    "}\n"
    "float catmullRom(float d) {\n"
    "    d = abs(d);\n"
    "    if (d < 1.0) return 0.5 * (1.5 * d * d * d - 2.5 * d * d + 1.0);\n"
    "    if (d < 2.0) return 0.5 * (-0.5 * d * d * d + 2.5 * d * d - 4.0 * d + 2.0);\n"
    "    return 0.0;\n"
    "}\n"
    "void main() {\n"
    "    // 行号；偶数行 = 源色度行 2c，同时写色度（G/B）\n"
    "    float sry = vTex.y * video_size.y - 0.5;\n"
    "    int yr = int(floor(sry + 0.5));\n"
    "    vec2 g = vec2(0.0);\n"
    "    if ((yr & 1) == 0) {\n"
    "        vec2 csz = vec2(video_size.x * 0.5, max(ceil(video_size.y * 0.5), 1.0));\n"
    "        float cpx = vTex.x * csz.x - 0.5;\n"
    "        float fx = fract(cpx);\n"
    "        float bx = floor(cpx);\n"
    "        float wx[4]; float ws = 0.0;\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            wx[k] = catmullRom(float(k) - 1.0 - fx);\n"
    "            ws += wx[k];\n"
    "        }\n"
    "        float crow = (float(yr / 2) + 0.5) / csz.y;\n"
    "        vec2 acc2 = vec2(0.0);\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            vec2 c = vec2((bx + float(k) - 1.0 + 0.5) / csz.x, crow);\n"
    "            vec2 s = (two_plane != 0) ? texture(tex_uv, c).rg\n"
    "                                      : vec2(texture(tex_u, c).r, texture(tex_v, c).r);\n"
    "            acc2 += s * wx[k];\n"
    "        }\n"
    "        g = acc2 / max(ws, 1e-6);\n"
    "    }\n"
    "    float sx = vTex.x * video_size.x - 0.5;\n"
    "    int i0x = int(floor(sx)) - 2;\n"
    "    float wx6[6]; float sum = 0.0;\n"
    "    for (int k = 0; k < 6; k++) {\n"
    "        wx6[k] = lanczos3(float(i0x + k) - sx);\n"
    "        sum += wx6[k];\n"
    "    }\n"
    "    float acc = 0.0;\n"
    "    for (int i = 0; i < 6; i++) {\n"
    "        float u = (float(i0x + i) + 0.5) / video_size.x;\n"
    "        acc += texture(tex_y, vec2(u, vTex.y)).r * wx6[i];\n"
    "    }\n"
    "    // bit_scale 在 H 遍统一乘掉（三平面 10-bit 的原始值只有 1/64，\n"
    "    // 落 10-bit 中间层前不放大就只剩 ~3 个码值的精度）\n"
    "    // 色度压到 [0.25,0.75]：UNORM 会裁掉 CR 的过冲（过冲是锐度的一部分），\n"
    "    // 留 ±0.25 余量后主 pass 再还原（实测色度边缘能量差从 -5% 收敛）。\n"
    // 色度也必须先乘 bit_scale 再打包：三平面 10-bit 的原始值只有 1/64，
    // 不放大就打包会落进 [0.25,0.75] 的窄域，主 pass 解包后幅度全错；
    // 放大后**不能再乘第二次**（旧实现乘两次，RGB10_A2 直接截到 1.0 ⇒ 色度饱和）。
    "    g = g * bit_scale;\n"
    "    g = g * 0.5 + vec2(0.25);\n"
    "    FragColor = vec4(acc / max(sum, 1e-6) * bit_scale, g.r, g.g, 1.0);\n"
    "}\n";

static const char* osd_vertex_shader_src =
    "#version 330 core\n"
    "layout (location = 0) in vec2 aPos;\n"
    "layout (location = 1) in vec2 aTex;\n"
    "out vec2 vTex;\n"
    "void main() {\n"
    "    gl_Position = vec4(aPos.x, aPos.y, 0.0, 1.0);\n"
    "    vTex = aTex;\n"
    "}\n";

static const char* osd_fragment_shader_src =
    "#version 330 core\n"
    "in vec2 vTex;\n"
    "out vec4 FragColor;\n"
    "uniform sampler2D osdTexture;\n"
    "void main() {\n"
    "    FragColor = texture(osdTexture, vTex);\n"  // 直接输出RGBA颜色
    "}\n";

// ─────────────────────────────────────────────────────
// 【P2.2 色彩管理】YUV→RGB 矩阵（limited-range 标准系数，列主序供 glUniformMatrix3fv）
// 推导：rgb = M * (y, cb, cr)，y∈[0,1]，cb/cr∈[-0.5,0.5]（值域展开后）
// ─────────────────────────────────────────────────────
static const float kYuv2rgb601[9] = {
    1.0f,        1.0f,        1.0f,        // 列0：Y 贡献（R,G,B 各 +1×Y）
    0.0f,       -0.344136f,   1.772f,      // 列1：Cb 贡献
    1.402f,     -0.714136f,   0.0f         // 列2：Cr 贡献
};
static const float kYuv2rgb709[9] = {
    1.0f,        1.0f,        1.0f,
    0.0f,       -0.187324f,   1.8556f,
    1.5748f,     -0.468124f,   0.0f
};
static const float kYuv2rgb2020[9] = {
    1.0f,        1.0f,        1.0f,
    0.0f,       -0.164553f,   1.8814f,
    1.4746f,     -0.571353f,   0.0f
};

// 【P2.2】值域展开参数 {y_off, y_scale, c_off, c_scale}（归一化域，bit_scale 之后）
// limited 8-bit: Y[16,235]/255, UV[16,240] 中心 128
static const float kRange8Limited[4] = {16.0f/255.0f, 255.0f/219.0f, 128.0f/255.0f, 255.0f/224.0f};
// full 8-bit: Y[0,255], UV[0,255] 中心 128
static const float kRange8Full[4]    = {0.0f, 1.0f, 0.5f, 1.0f};
// limited 10-bit: Y[64,940]/1023, UV[64,960] 中心 512
static const float kRange10Limited[4] = {64.0f/1023.0f, 1023.0f/876.0f, 512.0f/1023.0f, 1023.0f/896.0f};
// full 10-bit: Y[0,1023], UV[0,1023] 中心 512
static const float kRange10Full[4]    = {0.0f, 1.0f, 0.5f, 1.0f};

static const char* cspName(int csp) {
    switch (csp) {
        case MNP_CSP_BT709:  return "BT.709";
        case MNP_CSP_BT2020: return "BT.2020";
        default:             return "BT.601";
    }
}

// 【P2.2】把当前帧色彩参数推到指定程序的 uniform（render 时按程序调用）
// bit_scale 由调用方显式给出：三平面 YUV420P10（低位数据）×64；P010（高位数据，
// 归一化后已与 8-bit 同域）×1；8-bit ×1。ten_bit 仅决定值域常数选 10-bit 还是 8-bit。
static void gl_apply_colorspace_to(GlRendererPriv* priv,
                                   GLint u_matrix, GLint u_y_off, GLint u_y_scale,
                                   GLint u_c_off, GLint u_c_scale,
                                   GLint u_bit_scale, int ten_bit, float bit_scale) {
    const float* m = kYuv2rgb601;
    if (priv->frame_color_space == MNP_CSP_BT709) {
        m = kYuv2rgb709;
    } else if (priv->frame_color_space == MNP_CSP_BT2020) {
        m = kYuv2rgb2020;
    }
    const float* r = ten_bit
        ? (priv->frame_color_range == MNP_RANGE_FULL ? kRange10Full : kRange10Limited)
        : (priv->frame_color_range == MNP_RANGE_FULL ? kRange8Full : kRange8Limited);

    if (u_bit_scale >= 0) {
        glUniform1f(u_bit_scale, bit_scale);
    }
    glUniformMatrix3fv(u_matrix, 1, GL_FALSE, m);
    glUniform1f(u_y_off, r[0]);
    glUniform1f(u_y_scale, r[1]);
    glUniform1f(u_c_off, r[2]);
    glUniform1f(u_c_scale, r[3]);
}

// 【P2.2】色彩空间/值域/传递函数切换（变化时打印，供 bench/verify_p2.2*.sh 抓取）
static const char* trcName(int trc) {
    switch (trc) {
        case MNP_TRC_PQ:  return "PQ";
        case MNP_TRC_HLG: return "HLG";
        default:          return "SDR";
    }
}

static void gl_set_colorspace(void* ctx, int color_space, int color_range, int color_trc) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    const int enc = color_space * 100000 + color_range * 100 + color_trc;
    // 【P1-2b】TRC 变了等于内容语义变了（PQ↔HLG↔SDR），旧的峰值估计作废
    if (color_trc != priv->frame_color_trc) {
        mnp_peak_est_reset(&priv->peak_est);
    }
    priv->frame_color_space = color_space;
    priv->frame_color_range = color_range;
    priv->frame_color_trc = color_trc;
    if (priv->csp_logged == enc) return;   // 同一组参数不重复刷屏
    // 【#56 ⑭】原来这里是"三元组没变就 return"，把"打印"和"赋值"绑在一起 ⇒
    // 默认值 BT.601 的片源一个字都不说。D3D11 侧（修改155 建的自证）每个片源都报，
    // 于是同一件事两边日志不对称，门禁只能看见一边。编码方式也照 D3D11 来，
    // 让两臂的日志形状可对照。
    priv->csp_logged = enc;
    GL_LOGI("[GL] color matrix: %s, %s range, TRC: %s\n",
           cspName(color_space),
           color_range == MNP_RANGE_FULL ? "full" : "limited",
           trcName(color_trc));
}

// 【P2.5】GPU 后处理参数（unsharp 亮度锐化）：Y 纹素步长 + 强度
static void gl_apply_postprocess(GlRendererPriv* priv, GLint u_y_texel, GLint u_sharpen) {
    glUniform2f(u_y_texel,
                1.0f / (float)(priv->width > 0 ? priv->width : 1),
                1.0f / (float)(priv->height > 0 ? priv->height : 1));
    glUniform1f(u_sharpen, priv->sharpen_amount);
}

// 【P2.2】HDR tone mapping 模式：TRC + MNP_TONEMAP 开关共同决定
// （SDR 源恒为 0；HDR 源默认启用，MNP_TONEMAP=0 关闭）
// 峰值：MaxCLL/203 优先，缺省按 TRC（PQ=10000nits、HLG=1000nits → SDR 白倍数）
static void gl_apply_tonemap(GlRendererPriv* priv, GLint u_tonemap, GLint u_peak, GLint u_curve) {
    int mode = 0;
    if (priv->tonemap_enabled) {
        if (priv->frame_color_trc == MNP_TRC_PQ) {
            mode = 1;
        } else if (priv->frame_color_trc == MNP_TRC_HLG) {
            mode = 2;
        }
    }
    glUniform1i(u_tonemap, mode);
    float peak = (priv->frame_color_trc == MNP_TRC_HLG) ? 4.926f : 49.26f;
    if (priv->tonemap_peak > 0.0f) {
        peak = priv->tonemap_peak;   // 【P1-2b】MaxCLL 元数据优先
    } else if (priv->frame_color_trc == MNP_TRC_PQ && priv->peak_est.peak_203 > 0.0f) {
        peak = priv->peak_est.peak_203;   // 无 MaxCLL：用直方图估计（MNP_PEAK_EST）
    }
    glUniform1f(u_peak, peak);
    glUniform1i(u_curve, priv->tm_curve);   // 【P1-2】MNP_TONEMAP_CURVE
}

// 【P2.2】设置 tone mapping 源峰值（MaxCLL/203；0=恢复 TRC 默认）
static void gl_set_tonemap_peak(void* ctx, float peak) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (priv->tonemap_peak != peak) {
        priv->tonemap_peak = peak;
        GL_LOGI("[GL] tonemap peak = %.2f (SDR white units)\n", peak);
    }
}

// 【P2.5】lanczos2 缩放开关（MNP_SCALE）：放大/缩小均启用——
// 核宽按 scale_ratio 自适应（缩小抗混叠），放大 4 taps、缩小最多 8 taps
static void gl_apply_scale(GlRendererPriv* priv, GLint u_lanczos, GLint u_size,
                           GLint u_ratio, float scale_x, float scale_y) {
    glUniform1i(u_lanczos, priv->scale_lanczos_enabled ? 1 : 0);
    glUniform2f(u_size, (float)priv->width, (float)priv->height);
    glUniform2f(u_ratio, scale_x, scale_y);
}

// 【辅助函数】编译着色器
static GLuint compile_shader(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    
    GLint success;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &success);
    if (!success) {
        char info_log[512];
        glGetShaderInfoLog(shader, 512, NULL, info_log);
        fprintf(stderr, "[GL] Shader compilation failed: %s\n", info_log);
        return 0;
    }
    return shader;
}

// 【S3-c】同 compile_shader，但**不查 GL_COMPILE_STATUS**——那次查询会让驱动
// 等到编译结束，异步就白做了。错误由后续 link（以及 link 状态查询）兜住。
static GLuint compile_shader_nowait(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    return shader;
}

// 【S3-c】驱动是否支持异步着色器编译（GL_ARB/KHR_parallel_shader_compile）。
// 注意：这是"发射命令后由驱动自己的线程编译"，主线程可以继续跑 decoder_init。
// 本项目的上下文两边都是 **3.3 Core**（window_win32.cpp / window_x11.cpp 显式
// 要 CORE_PROFILE_BIT），而 Core profile 里 `glGetString(GL_EXTENSIONS)` 恒为
// NULL（废弃查询）——必须走 glGetStringi 逐个枚举，否则探测必然假阴、
// 异步路径永远不生效（第一版就踩了这坑：WSLg 明明支持却走同步）。
static int gl_ext_supported(const char* name) {
    // 【#93 修改212】原来第一行就是 `glGetString(GL_EXTENSIONS)` —— 这个枚举在 GL 3.0+
    // 的核心剖面里是**非法参数**：调用自己会留下 GL_INVALID_VALUE(0x500) 并返回 NULL，
    // 于是每场播放都固定有一行 "[GL Renderer] OpenGL error after render: 0x500"。
    // 它不是渲染缺陷也不是能力问题，纯粹是探测动作自己造的噪声——但它必须消失，
    // 因为 `glGetError` 是**粘性队列**：这条噪声会污染其后任何一处"渲染后无错误"的判据
    // （`gl_render` 末尾那个检查就是），真错误反而被它盖住。
    //
    // 判版本用 `glGetString(GL_VERSION)`：它在**所有** GL 版本里都合法，
    // 所以这条分支本身不会往队列里放任何东西（用 glGetIntegerv(GL_MAJOR_VERSION)
    // 判也行，但在 2.1 上它自己就是 GL_INVALID_ENUM，等于换个地方造同一种噪声）。
    const char* ver = (const char*)glGetString(GL_VERSION);
    const int major = ver ? atoi(ver) : 0;   // "3.3.0 NVIDIA ..." -> 3
    if (major >= 3) {
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        if (n <= 0) return 0;                // 拿不到就按"不支持"办，宁可不加速
        for (GLint i = 0; i < n; ++i) {
            const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (e && strcmp(e, name) == 0) return 1;
        }
        return 0;
    }
    const char* exts = (const char*)glGetString(GL_EXTENSIONS);   // 2.1 及以下：这条才合法
    if (exts) return strstr(exts, name) != NULL;
    return 0;
}

static int gl_parallel_compile_available(void) {
    return gl_ext_supported("GL_KHR_parallel_shader_compile") ||
           gl_ext_supported("GL_ARB_parallel_shader_compile");
}

/* ═══════════════════════════════════════════════════════════════════
 * 【#48-B】program 二进制磁盘缓存
 *
 * 为什么要：本机 Intel HD 630 冷编译 nv12 程序 ~220ms（修改139 三轮 203/234/219，
 * 驱动自己不缓存；修改141 又证明没有并行编译扩展可重叠），这是原生 Windows 首帧
 * 路径上最后一块**确定可省**的时间。GL_ARB_get_program_binary 让驱动导出编译结果，
 * 下次 glProgramBinary 直接装回，跳过前端+后端。能力实测（修改144 的探针行）：
 * ARB_get_program_binary=1、formats=1。
 *
 * 风险面（这是本项目里"最容易静默画错"的一类缓存，所以三层都上）：
 *   ① 键 = program 名 + 两段 GLSL 源 + GL_VERSION + GL_RENDERER
 *      → 换卡、驱动升级（GL_VERSION 里的 Build 号就是驱动版本）、改 shader 源码，
 *        都会自然 miss，绝不复用旧二进制；
 *   ② 读回校验 = 魔数/版本/长度自洽 + binaryFormat 必须在驱动**当前**广告列表里 +
 *      glProgramBinary 之后 GL_NO_ERROR + glValidateProgram 通过；
 *      任一条不满足 → **删文件**再走全量编译（宁可慢，不许画错）；
 *   ③ 目录/写盘失败只等于"没加速"，不参与正确性。
 * 门禁 bench/verify_p48b_shadercache.sh 逐位比"缓存命中帧 vs 冷编译帧"，并反证
 * "塞损坏文件必须回退""删文件仍能播"。开关：MNP_SHADER_CACHE=0 全关，
 * MNP_SHADER_CACHE_DIR 覆盖目录。
 * ═══════════════════════════════════════════════════════════════════ */
#ifdef _WIN32
#include <direct.h>
#define MNP_PROGBIN_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <sys/types.h>
#define MNP_PROGBIN_MKDIR(p) mkdir(p, 0777)
#endif

// 逐级建目录（等价 mkdir -p）：缓存目录常是多级路径（<base>/jishi_player/shaders），
// 只建最后一级在父目录不存在时会静默失败——缓存"看起来开着"却一个文件也写不进去。
static void progbin_mkdirs(char* path) {
    for (char* p = path + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = '\0';
            MNP_PROGBIN_MKDIR(path);
            *p = save;
        }
    }
    MNP_PROGBIN_MKDIR(path);
}

#ifndef GL_PROGRAM_BINARY_LENGTH
#define GL_PROGRAM_BINARY_LENGTH 0x8741
#endif
#ifndef GL_PROGRAM_BINARY_FORMATS
#define GL_PROGRAM_BINARY_FORMATS 0x87FD
#endif
#ifndef GL_NUM_PROGRAM_BINARY_FORMATS
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#endif

#define MNP_PROGBIN_MAGIC   0x4E494742u   /* "BGIN" */
#define MNP_PROGBIN_STRUCTV 1u             /* 文件头布局版本，改了就不认旧文件 */
#define MNP_PROGBIN_MAXLEN  (8u * 1024u * 1024u)

typedef struct {
    unsigned magic;    /* MNP_PROGBIN_MAGIC */
    unsigned structv;  /* MNP_PROGBIN_STRUCTV */
    unsigned format;   /* GL 二进制格式枚举（还要求在当前广告列表内） */
    unsigned length;   /* 紧随其后的二进制字节数 */
    unsigned long long key;  /* 源+驱动哈希，路径名之外的第二道校验 */
} MnpProgBinHeader;

static unsigned long long mnp_fnv1a_str(unsigned long long h, const char* s) {
    if (!s) return h;
    for (; *s; ++s) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

/* 键含 GL_VERSION 与 GL_RENDERER：换驱动/换卡必然换键 */
static unsigned long long progbin_key(const GlRendererPriv* priv, const char* tag,
                                      const char* vs, const char* fs) {
    unsigned long long h = 1469598103934665603ULL;
    h = mnp_fnv1a_str(h, tag);
    h = mnp_fnv1a_str(h, vs);
    h = mnp_fnv1a_str(h, fs);
    h = mnp_fnv1a_str(h, (const char*)glGetString(GL_VERSION));
    h = mnp_fnv1a_str(h, priv->renderer_name_);
    return h;
}

static void progbin_path(const GlRendererPriv* priv, const char* tag,
                         unsigned long long key, char* out, size_t n) {
    snprintf(out, n, "%s/%s_%016llx.bin", priv->progbin_dir, tag, key);
}

/* 目录：MNP_SHADER_CACHE_DIR > %LOCALAPPDATA%/%APPDATA%(Win) 或 $XDG_CACHE_HOME/$HOME(Linux)
   > 可执行文件当前目录。建不出来就关掉缓存，不影响播放。 */
// 拼接路径并**检查截断**：snprintf 总会 NUL 结尾（不越界），但截断后的目录不是用户指定的
// 那个——静默用错目录（或撞上别人的缓存）比没有缓存更难查。超长 ⇒ 关缓存并说明。
static int progbin_join(char* dst, size_t cap, const char* a, const char* b) {
    const int n = snprintf(dst, cap, "%s%s", a, b);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

static void progbin_init(GlRendererPriv* priv) {
    priv->progbin_ok = 0;
    priv->progbin_dir[0] = '\0';
    priv->progbin_nfmt = 0;

    const char* off = mnp_env("MNP_SHADER_CACHE");
    if (off && off[0] == '0') {
        GL_LOGI("[GL] program 二进制缓存: 关闭（MNP_SHADER_CACHE=0）\n");
        return;
    }
    if (!gl_ext_supported("GL_ARB_get_program_binary")) {
        GL_LOGI("[GL] program 二进制缓存: 无（驱动不暴露 ARB_get_program_binary）\n");
        return;
    }
    GLint nfmt = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
    if (nfmt <= 0) {
        GL_LOGI("[GL] program 二进制缓存: 无（formats=0，驱动拒绝使用二进制）\n");
        return;
    }
    priv->progbin_nfmt = (int)(nfmt > 16 ? 16 : nfmt);
    glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, priv->progbin_formats);

    const char* base = mnp_env("MNP_SHADER_CACHE_DIR");
    char root[400];
    root[0] = '\0';
    if (base && *base) {
        /* 显式指定就当**最终目录**用（门禁要能删/毁这个目录，不再往里套一层） */
        if (progbin_join(priv->progbin_dir, sizeof(priv->progbin_dir), base, "") < 0) {
            GL_LOGI("[GL] program 二进制缓存: 关闭（MNP_SHADER_CACHE_DIR 过长，目录名会被截断）\n");
            priv->progbin_dir[0] = '\0';
            return;
        }
        progbin_mkdirs(priv->progbin_dir);
    } else {
        const char* c = NULL;
#ifdef _WIN32
        c = getenv("LOCALAPPDATA");
        if (!c || !*c) c = getenv("APPDATA");
        if (c && *c && progbin_join(root, sizeof(root), c, "") < 0) c = NULL;
#else
        c = getenv("XDG_CACHE_HOME");
        if (c && *c) {
            if (progbin_join(root, sizeof(root), c, "") < 0) c = NULL;
        } else {
            c = getenv("HOME");
            if (c && *c && progbin_join(root, sizeof(root), c, "/.cache") < 0) c = NULL;
        }
#endif
        if (!root[0]) {
            GL_LOGI("[GL] program 二进制缓存: 无（找不到可写的缓存根目录）\n");
            return;
        }
        char dir[512];
        if (progbin_join(dir, sizeof(dir), root, "/jishi_player") < 0) {
            GL_LOGI("[GL] program 二进制缓存: 关闭（缓存根目录过长，拼不出完整目录）\n");
            return;
        }
        progbin_mkdirs(dir);             /* 已存在/EEXIST 都无所谓 */
        if (progbin_join(priv->progbin_dir, sizeof(priv->progbin_dir), dir, "/shaders") < 0) {
            GL_LOGI("[GL] program 二进制缓存: 关闭（缓存目录过长，拼不出完整目录）\n");
            priv->progbin_dir[0] = '\0';
            return;
        }
        progbin_mkdirs(priv->progbin_dir);
    }
    priv->progbin_ok = 1;
    GL_LOGI("[GL] program 二进制缓存: 开（目录=%s，formats=%d）\n",
           priv->progbin_dir, priv->progbin_nfmt);
    fflush(stdout);
}

/* 命中返回 program 对象（调用方直接用）；未命中/校验失败返回 0 并把坏文件删掉 */
static GLuint progbin_try_load(GlRendererPriv* priv, const char* tag,
                               const char* vs, const char* fs) {
    if (!priv->progbin_ok) return 0;
    const unsigned long long key = progbin_key(priv, tag, vs, fs);
    char path[704];
    progbin_path(priv, tag, key, path, sizeof(path));

    FILE* f = fopen(path, "rb");
    if (!f) { priv->progbin_misses++; return 0; }

    MnpProgBinHeader h;
    void* buf = NULL;
    GLuint prog = 0;
    int bad = 0;
    if (fread(&h, sizeof(h), 1, f) != 1) bad = 1;
    if (!bad && (h.magic != MNP_PROGBIN_MAGIC || h.structv != MNP_PROGBIN_STRUCTV ||
                 h.key != key || h.length == 0 || h.length > MNP_PROGBIN_MAXLEN)) bad = 1;
    if (!bad) {
        int i, seen = 0;
        for (i = 0; i < priv->progbin_nfmt; ++i)
            if ((unsigned)priv->progbin_formats[i] == h.format) { seen = 1; break; }
        if (!seen) bad = 1;          /* 驱动换了口味 ⇒ 旧二进制不作数 */
    }
    if (!bad) {
        buf = malloc(h.length);
        if (!buf) bad = 1;
        else if (fread(buf, h.length, 1, f) != 1) bad = 1;
    }
    fclose(f);
    if (!bad) {
        glGetError();                /* 清掉历史错误，下面只看这一次调用的 */
        prog = glCreateProgram();
        glProgramBinary(prog, (GLenum)h.format, buf, (GLsizei)h.length);
        if (glGetError() != GL_NO_ERROR) bad = 1;
    }
    if (!bad) {
        // 【复审修复】缓存命中只校验"是否成功链接"：glValidateProgram 校验的是
        // **当前绑定状态下的可执行性**（要求 sampler 指向完整纹理），用它当缓存
        // 判据会让缓存永远判失败、每次重编译。
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok) bad = 1;
    }
    free(buf);
    if (bad) {
        if (prog) { glDeleteProgram(prog); prog = 0; }
        remove(path);                /* 坏档不重试第二次 */
        priv->progbin_rejects++;
        GL_LOGI("[GL] program 二进制缓存: %s **命中但校验失败**⇒删档重编译\n", tag);
        fflush(stdout);
        return 0;
    }
    priv->progbin_hits++;
    GL_LOGI("[GL] program 二进制缓存: %s 命中（跳过编译）\n", tag);
    fflush(stdout);
    return prog;
}

/* 把刚链接好的程序存成二进制。任何失败都只是"下次还要编译" */
static void progbin_save(GlRendererPriv* priv, GLuint prog, const char* tag,
                         const char* vs, const char* fs) {
    if (!priv->progbin_ok || !prog) return;
    GLint len = 0;
    glGetProgramiv(prog, GL_PROGRAM_BINARY_LENGTH, &len);
    if (len <= 0 || (unsigned)len > MNP_PROGBIN_MAXLEN) {
        // 打出来才有救：p3_nv12 首版就是"静默不存"，只能靠这行定位
        GL_LOGI("[GL] program 二进制缓存: %s 不存（binary length=%d）\n", tag, (int)len);
        fflush(stdout);
        return;
    }

    void* buf = malloc((size_t)len);
    if (!buf) return;
    GLsizei got = 0;
    GLenum fmt = 0;
    while (glGetError() != GL_NO_ERROR) {}   /* 清历史错误：下面只判这次调用的 */
    glGetProgramBinary(prog, len, &got, &fmt, buf);
    const GLenum err = glGetError();
    if (err != GL_NO_ERROR || got <= 0) {
        GL_LOGI("[GL] program 二进制缓存: %s 不存（glGetProgramBinary err=0x%x got=%d len=%d）\n",
               tag, (unsigned)err, (int)got, (int)len);
        fflush(stdout);
        free(buf);
        return;
    }

    const unsigned long long key = progbin_key(priv, tag, vs, fs);
    char path[704], tmp[720];
    progbin_path(priv, tag, key, path, sizeof(path));
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);

    MnpProgBinHeader h;
    h.magic = MNP_PROGBIN_MAGIC;
    h.structv = MNP_PROGBIN_STRUCTV;
    h.format = (unsigned)fmt;
    h.length = (unsigned)got;
    h.key = key;
    FILE* f = fopen(tmp, "wb");
    if (f) {
        int ok = fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(buf, (size_t)got, 1, f) == 1;
        fclose(f);
        if (ok) {
            remove(path);
            if (rename(tmp, path) == 0) {
                GL_LOGI("[GL] program 二进制缓存: %s 已存（%d 字节，fmt=0x%x）\n",
                       tag, (int)got, (unsigned)fmt);
                fflush(stdout);
            }
        } else {
            remove(tmp);
        }
    }
    free(buf);
}

/* 建一个 program：先试缓存，未命中就编译+链接并尝试存缓存。
   返回 1=命中二进制，0=新链接成功，-1=失败（调用方按原有失败路径处理） */
static int progbin_build(GlRendererPriv* priv, const char* tag,
                         const char* vs_src, const char* fs_src, GLuint* out) {
    GLuint p = progbin_try_load(priv, tag, vs_src, fs_src);
    if (p) { *out = p; return 1; }

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        fprintf(stderr, "[GL] FATAL: %s shader compilation failed\n", tag);
        return -1;
    }
    p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), NULL, log);
        fprintf(stderr, "[GL] FATAL: %s program linking failed: %s\n", tag, log);
        glDeleteProgram(p);
        return -1;
    }
    progbin_save(priv, p, tag, vs_src, fs_src);
    *out = p;
    return 0;
}


// 【S3-a 惰性编译三平面 yuv420p 程序】
// 定靶数据：这个 program 的编译+链接占 266ms，是 gl_shaders 的最大单项，也是
// 首帧等待期的最大可削项。而硬解片源（NV12/P010，含标准 4K 测试源）走双平面
// 程序，一场播放里根本不会用到三平面程序——为它付 266ms 纯属白给。
// 于是把编译从 gl_init 挪到首次真正要画 CPU 帧之前：硬解路径直接省掉 266ms，
// 软解路径总耗时不变（只是从"开机等"变成"首帧等"，且窗口在首帧才揭示）。
// 返回 0=可用，-1=编译失败或已失败过（调用方跳过视频层，不致命：字幕/OSD 仍可画）。
static int gl_ensure_yuv420p_program(GlRendererPriv* priv) {
    if (priv->shader_program) return 0;
    if (priv->yuv420p_prog_failed) return -1;

    // 【#48-B】编译/链接走统一的"先试二进制缓存"路径（软解片源首帧才用到这个程序，
    // 冷编译 ~266ms；命中则整段跳过）
    GLuint yuv420p_prog = 0;
    if (progbin_build(priv, "p1_yuv420p", vertex_shader_src, fragment_shader_src,
                      &yuv420p_prog) < 0) {
        priv->yuv420p_prog_failed = 1;
        priv->shader_program = 0;
        return -1;
    }
    priv->shader_program = yuv420p_prog;

    // 获取 uniform 位置
    priv->uniform_y = glGetUniformLocation(priv->shader_program, "tex_y");
    priv->uniform_u = glGetUniformLocation(priv->shader_program, "tex_u");
    priv->uniform_v = glGetUniformLocation(priv->shader_program, "tex_v");
    priv->uniform_bit_scale = glGetUniformLocation(priv->shader_program, "bit_scale");
    // 【P2.2】色彩管理 uniform（三平面程序）
    priv->uniform_yuv2rgb = glGetUniformLocation(priv->shader_program, "yuv2rgb");
    priv->uniform_y_off = glGetUniformLocation(priv->shader_program, "y_off");
    priv->uniform_y_scale = glGetUniformLocation(priv->shader_program, "y_scale");
    priv->uniform_c_off = glGetUniformLocation(priv->shader_program, "c_off");
    priv->uniform_c_scale = glGetUniformLocation(priv->shader_program, "c_scale");
    // 【P2.5】后处理 uniform（三平面程序）
    priv->uniform_y_texel = glGetUniformLocation(priv->shader_program, "y_texel");
    priv->uniform_sharpen = glGetUniformLocation(priv->shader_program, "sharpen");
    priv->uniform_scale_lanczos = glGetUniformLocation(priv->shader_program, "scale_lanczos");
    priv->uniform_video_size = glGetUniformLocation(priv->shader_program, "video_size");
    priv->uniform_scale_ratio = glGetUniformLocation(priv->shader_program, "scale_ratio");
    priv->uniform_tonemap = glGetUniformLocation(priv->shader_program, "tonemap_mode");
    priv->uniform_tonemap_peak = glGetUniformLocation(priv->shader_program, "tonemap_peak");
    priv->uniform_dither = glGetUniformLocation(priv->shader_program, "dither");
    priv->uniform_chroma_cr = glGetUniformLocation(priv->shader_program, "chroma_cr");
    priv->uniform_deband = glGetUniformLocation(priv->shader_program, "deband");
    priv->uniform_linear_light = glGetUniformLocation(priv->shader_program, "linear_light");
    priv->uniform_scale_lanczos3 = glGetUniformLocation(priv->shader_program, "scale_lanczos3");
    priv->uniform_src_2020 = glGetUniformLocation(priv->shader_program, "src_2020");
    priv->uniform_gamut_mode = glGetUniformLocation(priv->shader_program, "gamut_mode");
    priv->uniform_tm_curve = glGetUniformLocation(priv->shader_program, "tm_curve");
    priv->uniform_probe = glGetUniformLocation(priv->shader_program, "probe");
    priv->uniform_tex_hy = glGetUniformLocation(priv->shader_program, "tex_hy");
    priv->uniform_scale_2pass = glGetUniformLocation(priv->shader_program, "scale_2pass");

    GL_LOGI("[GL] Shader program linked successfully (lazy at first CPU frame)\n");
    GL_LOGI("[GL] Uniform locations: tex_y=%d, tex_u=%d, tex_v=%d\n",
           priv->uniform_y, priv->uniform_u, priv->uniform_v);
    if (priv->uniform_y < 0 || priv->uniform_u < 0 || priv->uniform_v < 0) {
        fprintf(stderr, "[GL] ERROR: Uniforms not found! Shader may be optimized out.\n");
        char log[1024];
        glGetProgramInfoLog(priv->shader_program, sizeof(log), NULL, log);
        fprintf(stderr, "[GL] Program info log: %s\n", log);
    }
    mnp_startup_c_tick("gl_sh_p1_yuv420p");   // 惰性：此时间戳是"首次使用时刻"，非 init 内
    return 0;
}

// 【S3-b 惰性编译 blit 程序 + 专用几何】降分辨率渲染（MNP_RENDER_SCALE>=2）
// 才用得到，默认播放根本不进入。S3-a 之前它蹭了三平面程序已编译好的同一份
// 顶点着色器（驱动着色器缓存），实测 0ms；三平面程序改成惰性后它变成冷编译
// ~125ms——所以必须一起挪到首次使用时。失败就关掉降分辨率：视频直接画到默认
// FB（本帧画面会丢一帧，下一帧起恢复正常）。
static int gl_ensure_blit_program(GlRendererPriv* priv) {
    if (priv->shader_blit_ && priv->blit_vao_) return 0;
    if (priv->blit_prog_failed) return -1;

    GLuint blit_prog = 0;   // 【#48-B】同样先试二进制缓存（冷编译 ~125ms）
    if (progbin_build(priv, "p2_blit", vertex_shader_src, blit_fragment_shader_src,
                      &blit_prog) < 0) {
        fprintf(stderr, "[GL] FATAL: blit shader link failed!\n");
        priv->shader_blit_ = 0;
        priv->blit_prog_failed = 1;
        return -1;
    }
    priv->shader_blit_ = blit_prog;
    priv->uniform_blit_tex_ = glGetUniformLocation(priv->shader_blit_, "blitTex");

    // blit 专用几何：全屏四边形 + 未翻转 texcoords（FBO 行序修正）
    GLfloat pos[] = {-1.0f, -1.0f,  1.0f, -1.0f,  1.0f, 1.0f,  -1.0f, 1.0f};
    GLfloat tex[] = { 0.0f,  0.0f,  1.0f,  0.0f,  1.0f, 1.0f,   0.0f, 1.0f};
    glGenVertexArrays(1, &priv->blit_vao_);
    glBindVertexArray(priv->blit_vao_);
    glGenBuffers(1, &priv->blit_vbo_pos_);
    glBindBuffer(GL_ARRAY_BUFFER, priv->blit_vbo_pos_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(pos), pos, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(0);
    glGenBuffers(1, &priv->blit_vbo_tex_);
    glBindBuffer(GL_ARRAY_BUFFER, priv->blit_vbo_tex_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(tex), tex, GL_STATIC_DRAW);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);

    GL_LOGI("[GL] blit shader linked (blitTex=%d, lazy at first FBO frame)\n",
           priv->uniform_blit_tex_);
    mnp_startup_c_tick("gl_sh_p2_blit");
    return 0;
}

// 双平面（NV12/P010）程序的 uniform 回收——异步路径在首帧解析时调，同步路径在
// init 里调，两条路径共用同一份映射，避免两处各写一遍再各自漂移
static void gl_bind_nv12_uniforms(GlRendererPriv* priv) {
    priv->uniform_y_nv12 = glGetUniformLocation(priv->shader_program_nv12, "tex_y");
    priv->uniform_uv = glGetUniformLocation(priv->shader_program_nv12, "tex_uv");
    priv->uniform_uv_swap = glGetUniformLocation(priv->shader_program_nv12, "uv_swap");
    // 【P2.2】色彩管理 uniform（NV12/P010 程序）
    priv->uniform_yuv2rgb_nv12 = glGetUniformLocation(priv->shader_program_nv12, "yuv2rgb");
    priv->uniform_y_off_nv12 = glGetUniformLocation(priv->shader_program_nv12, "y_off");
    priv->uniform_y_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "y_scale");
    priv->uniform_c_off_nv12 = glGetUniformLocation(priv->shader_program_nv12, "c_off");
    priv->uniform_c_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "c_scale");
    priv->uniform_bit_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "bit_scale");
    // 【P2.5】后处理 uniform（NV12/P010 程序）
    priv->uniform_y_texel_nv12 = glGetUniformLocation(priv->shader_program_nv12, "y_texel");
    priv->uniform_sharpen_nv12 = glGetUniformLocation(priv->shader_program_nv12, "sharpen");
    priv->uniform_scale_lanczos_nv12 = glGetUniformLocation(priv->shader_program_nv12, "scale_lanczos");
    priv->uniform_video_size_nv12 = glGetUniformLocation(priv->shader_program_nv12, "video_size");
    priv->uniform_tonemap_nv12 = glGetUniformLocation(priv->shader_program_nv12, "tonemap_mode");
    priv->uniform_tonemap_peak_nv12 = glGetUniformLocation(priv->shader_program_nv12, "tonemap_peak");
    priv->uniform_dither_nv12 = glGetUniformLocation(priv->shader_program_nv12, "dither");
    priv->uniform_chroma_cr_nv12 = glGetUniformLocation(priv->shader_program_nv12, "chroma_cr");
    priv->uniform_deband_nv12 = glGetUniformLocation(priv->shader_program_nv12, "deband");
    priv->uniform_linear_light_nv12 = glGetUniformLocation(priv->shader_program_nv12, "linear_light");
    priv->uniform_scale_lanczos3_nv12 = glGetUniformLocation(priv->shader_program_nv12, "scale_lanczos3");
    priv->uniform_src_2020_nv12 = glGetUniformLocation(priv->shader_program_nv12, "src_2020");
    priv->uniform_gamut_mode_nv12 = glGetUniformLocation(priv->shader_program_nv12, "gamut_mode");
    priv->uniform_tm_curve_nv12 = glGetUniformLocation(priv->shader_program_nv12, "tm_curve");
    priv->uniform_probe_nv12 = glGetUniformLocation(priv->shader_program_nv12, "probe");
    priv->uniform_tex_hy_nv12 = glGetUniformLocation(priv->shader_program_nv12, "tex_hy");
    priv->uniform_scale_2pass_nv12 = glGetUniformLocation(priv->shader_program_nv12, "scale_2pass");
    priv->uniform_scale_ratio_nv12 = glGetUniformLocation(priv->shader_program_nv12, "scale_ratio");
    GL_LOGI("[GL] NV12 shader linked (tex_y=%d, tex_uv=%d, uv_swap=%d)\n",
           priv->uniform_y_nv12, priv->uniform_uv, priv->uniform_uv_swap);
}

// 【S3-c 回收异步编译】首帧真要用双平面程序之前调一次。
// glGetProgramiv(GL_LINK_STATUS) 是链接命令的依赖查询，驱动必须在这里等编译
// 结束——这是唯一的安全同步点。之所以还能省时间：发射命令之后主线程回到
// gl_init → decoder_init → ass_init → 首帧解码，这些 CPU 工作与驱动的编译
// 线程并行，nv12 的 ~200ms 因此离开关键路径。
// 失败（编译/链接报错）只让视频层静默，不影响窗口与 OSD 存活。
static int gl_ensure_nv12_resolved(GlRendererPriv* priv) {
    if (!priv->nv12_pending) return priv->nv12_prog_failed ? -1 : 0;
    priv->nv12_pending = 0;
    GLint ok = 0;
    glGetProgramiv(priv->shader_program_nv12, GL_LINK_STATUS, &ok);
    if (!ok) {
        char info_log[512];
        glGetProgramInfoLog(priv->shader_program_nv12, 512, NULL, info_log);
        fprintf(stderr, "[GL] FATAL: NV12 shader program linking failed: %s\n", info_log);
        priv->nv12_prog_failed = 1;
        return -1;
    }
    gl_bind_nv12_uniforms(priv);
    /* 【#48-B】异步路径链接成功的地方——支持并行编译的驱动（WSLg/Mesa）也要能存缓存 */
    progbin_save(priv, priv->shader_program_nv12, "p3_nv12",
                 vertex_shader_src, fragment_shader_nv12_src);
    mnp_startup_c_tick("gl_nv12_resolved");   // 异步编译在此结束等待（对比 gl_shaders）
    return 0;
}

// ─────────────────────────────────────────────────────
// 【纹理与 PBO 资源管理辅助函数】
// ─────────────────────────────────────────────────────

// 创建单平面纹理（R8/RG8 用 GL_UNSIGNED_BYTE；R16/RG16 用 GL_UNSIGNED_SHORT）
static GLuint create_plane_texture(GLint internal_fmt, GLsizei w, GLsizei h, GLenum data_fmt,
                                   GLenum data_type) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0, data_fmt, data_type, NULL);
    return tex;
}

// 销毁视频平面纹理（含 NV12 的 texture_uv）
static void destroy_video_textures(GlRendererPriv* priv) {
    if (priv->texture_y) glDeleteTextures(1, &priv->texture_y);
    if (priv->texture_u) glDeleteTextures(1, &priv->texture_u);
    if (priv->texture_v) glDeleteTextures(1, &priv->texture_v);
    if (priv->texture_uv) glDeleteTextures(1, &priv->texture_uv);
    priv->texture_y = priv->texture_u = priv->texture_v = priv->texture_uv = 0;
}

// 销毁 PBO 环与 fence
static void destroy_pbo_ring(GlRendererPriv* priv) {
    for (int p = 0; p < 3; p++) {
        for (int r = 0; r < GLR_PBO_RING; r++) {
            if (priv->pbo[p][r]) glDeleteBuffers(1, &priv->pbo[p][r]);
            if (priv->pbo_fence[p][r]) glDeleteSync(priv->pbo_fence[p][r]);
            priv->pbo[p][r] = 0;
            priv->pbo_fence[p][r] = 0;
        }
    }
    priv->pbo_planes = 0;
}

// 创建 PBO 环（每平面 GLR_PBO_RING 个，预分配流式存储）
static void create_pbo_ring(GlRendererPriv* priv, int planes) {
    destroy_pbo_ring(priv);
    for (int p = 0; p < planes; p++) {
        for (int r = 0; r < GLR_PBO_RING; r++) {
            glGenBuffers(1, &priv->pbo[p][r]);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, priv->pbo[p][r]);
            glBufferData(GL_PIXEL_UNPACK_BUFFER, priv->pbo_size[p], NULL, GL_STREAM_DRAW);
        }
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    priv->pbo_planes = planes;
}

// 【PBO 异步上传单平面】
// 流程：等 fence -> 映射 PBO -> memcpy 打包 -> 解映射 -> 从 PBO 上传纹理 -> 置新 fence
// 失败（映射失败/PBO 缺失）时回退为同步直接上传
static void upload_plane(GlRendererPriv* priv, int plane, GLuint tex,
                         GLsizei tex_w, GLsizei tex_h,
                         GLenum data_fmt, int bpp, GLenum data_type,
                         const uint8_t* src, int src_stride) {
    GLsizei packed = (GLsizei)tex_w * tex_h * bpp;
    int ring = priv->pbo_ring;
    GLuint pbo = priv->pbo[plane][ring];
    GLsync fence = priv->pbo_fence[plane][ring];

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    if (pbo && packed <= priv->pbo_size[plane]) {
        // 等 GPU 消费完上一轮该槽的数据（最多等 1 秒）
        if (fence) {
            glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
            glDeleteSync(fence);
            priv->pbo_fence[plane][ring] = 0;
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        void* dst = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, packed,
                                     GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT |
                                     GL_MAP_UNSYNCHRONIZED_BIT);
        if (dst) {
            if (src_stride == tex_w * bpp) {
                memcpy(dst, src, packed);
            } else {
                // 带 padding 的 stride：逐行拷贝为紧凑布局
                size_t row = (size_t)tex_w * bpp;
                for (int r = 0; r < tex_h; r++) {
                    memcpy((uint8_t*)dst + r * row, src + (size_t)r * src_stride, row);
                }
            }
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            // PBO 上传：数据指针为偏移量，紧凑布局无 padding
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_w, tex_h, data_fmt, data_type, 0);
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            priv->pbo_fence[plane][ring] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            return;
        }
        // 映射失败，回退同步路径
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }

    // 同步直接上传（用 stride 跳过 padding）
    glPixelStorei(GL_UNPACK_ROW_LENGTH, src_stride);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_w, tex_h, data_fmt, data_type, src);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

// 【方案1】确保纹理/PBO 配置与目标帧一致（供零拷贝路径与常规上传共用）
// 【蓝图 2.1】ten_bit: 1=10-bit 纹理（R16/RG16），0=8-bit（R8/RG8）
static void gl_ensure_config(void* ctx, int w, int h, int two_plane, int ten_bit, int uv_swap) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

    int want_nv12 = two_plane ? 1 : 0;
    if (priv->texture_y && w == priv->width && h == priv->height &&
        want_nv12 == priv->frame_is_nv12 && ten_bit == priv->frame_is_10bit) {
        priv->uv_swap = uv_swap;
        return;
    }

    const char* fmt_old = priv->frame_is_10bit ? (priv->frame_is_nv12 ? "P010" : "YUV420P10")
                                               : (priv->frame_is_nv12 ? "NV12" : "YUV420P");
    const char* fmt_new = ten_bit ? (want_nv12 ? "P010" : "YUV420P10")
                                  : (want_nv12 ? "NV12" : "YUV420P");
    GL_LOGI("[GL] Frame config changed: %dx%d %s -> %dx%d %s, recreating resources...\n",
           priv->width, priv->height, fmt_old, w, h, fmt_new);

    destroy_video_textures(priv);
    destroy_pbo_ring(priv);

    priv->width = w;
    priv->height = h;
    priv->frame_is_nv12 = want_nv12;
    priv->frame_is_10bit = ten_bit;
    priv->uv_swap = uv_swap;

    if (want_nv12 && ten_bit) {
        // P010：Y 平面 R16（全分辨率，2 字节/纹素）+ UV 交错平面 RG16（半分辨率，4 字节/纹素）
        // 10-bit 采样在 16-bit 高位，GL 归一化采样值与 8-bit 路径同域，shader 复用
        priv->texture_y = create_plane_texture(GL_R16, priv->width, priv->height, GL_RED,
                                               GL_UNSIGNED_SHORT);
        priv->texture_uv = create_plane_texture(GL_RG16, priv->width / 2, priv->height / 2, GL_RG,
                                                GL_UNSIGNED_SHORT);
        priv->pbo_size[0] = priv->width * priv->height * 2;          // Y 打包大小（2B/纹素）
        priv->pbo_size[1] = priv->width * priv->height / 2 * 2;      // UV 打包大小（2 采样×2B）
        create_pbo_ring(priv, 2);
        GL_LOGI("[GL] Created P010 textures: Y %dx%d R16, UV %dx%d RG16 + PBO ring(2 planes)\n",
               priv->width, priv->height, priv->width / 2, priv->height / 2);
    } else if (want_nv12) {
        // NV12：Y 平面 R8（全分辨率）+ UV 交错平面 RG8（半分辨率，每纹素 2 字节）
        priv->texture_y = create_plane_texture(GL_R8, priv->width, priv->height, GL_RED,
                                               GL_UNSIGNED_BYTE);
        priv->texture_uv = create_plane_texture(GL_RG8, priv->width / 2, priv->height / 2, GL_RG,
                                                GL_UNSIGNED_BYTE);
        priv->pbo_size[0] = priv->width * priv->height;          // Y 打包大小
        priv->pbo_size[1] = priv->width * priv->height / 2;      // UV 打包大小
        create_pbo_ring(priv, 2);
        GL_LOGI("[GL] Created NV12 textures: Y %dx%d R8, UV %dx%d RG8 + PBO ring(2 planes)\n",
               priv->width, priv->height, priv->width / 2, priv->height / 2);
    } else if (ten_bit) {
        // YUV420P10：三平面 R16
        priv->texture_y = create_plane_texture(GL_R16, priv->width, priv->height, GL_RED,
                                               GL_UNSIGNED_SHORT);
        priv->texture_u = create_plane_texture(GL_R16, priv->width / 2, priv->height / 2, GL_RED,
                                               GL_UNSIGNED_SHORT);
        priv->texture_v = create_plane_texture(GL_R16, priv->width / 2, priv->height / 2, GL_RED,
                                               GL_UNSIGNED_SHORT);
        priv->pbo_size[0] = priv->width * priv->height * 2;
        priv->pbo_size[1] = priv->width / 2 * (priv->height / 2) * 2;
        priv->pbo_size[2] = priv->pbo_size[1];
        create_pbo_ring(priv, 3);
        GL_LOGI("[GL] Created YUV420P10 textures: %dx%d, %dx%d, %dx%d (R16) + PBO ring(3 planes)\n",
               priv->width, priv->height, priv->width/2, priv->height/2, priv->width/2, priv->height/2);
    } else {
        // YUV420P：三平面 R8
        priv->texture_y = create_plane_texture(GL_R8, priv->width, priv->height, GL_RED,
                                               GL_UNSIGNED_BYTE);
        priv->texture_u = create_plane_texture(GL_R8, priv->width / 2, priv->height / 2, GL_RED,
                                               GL_UNSIGNED_BYTE);
        priv->texture_v = create_plane_texture(GL_R8, priv->width / 2, priv->height / 2, GL_RED,
                                               GL_UNSIGNED_BYTE);
        priv->pbo_size[0] = priv->width * priv->height;
        priv->pbo_size[1] = priv->width / 2 * (priv->height / 2);
        priv->pbo_size[2] = priv->pbo_size[1];
        create_pbo_ring(priv, 3);
        GL_LOGI("[GL] Recreated YUV420P textures (%dx%d, %dx%d, %dx%d) + PBO ring(3 planes)\n",
               priv->width, priv->height, priv->width/2, priv->height/2, priv->width/2, priv->height/2);
    }
    // 【启动分段计时】纹理/PBO 首建耗时（配置变化时重建会重复打点，正常仅一次）
    mnp_startup_c_tick("gl_tex_pbo_create");
    // 【W-⑧ 根治的一半：把静默变响】本线程没有当前上下文时 glGenTextures/glGenBuffers
    // 返回 0 且**不置 GL error**，于是 texture_y 恒为 0 → 上面的守卫每帧都判"配置变了"、
    // 反复销毁重建（实测 14s 内 379 次），而画面其实一片黑却无任何提示。这里只警告一次，
    // 因为"黑屏 + 无报错"是所有缺陷里最难查的一类。
    if (!priv->texture_y) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            fprintf(stderr, "[GL] FATAL: glGenTextures 返回 0——本线程没有当前 GL"
                            " 上下文（上下文仍 current 在创建它的线程？）。视频层不会显示，"
                            "且每帧都会误判重建纹理。产品要求窗口/GL 的创建·使用·销毁与"
                            "渲染循环同线程。\n");
        }
    }
}

// 【GpuApi 适配】【P2.1】公开接口扩 ten_bit（interop 路径支持 8-bit NV12 / 10-bit P010）
static void gl_ensure_config_api(void* ctx, int w, int h, int two_plane, int ten_bit, int uv_swap) {
    gl_ensure_config(ctx, w, h, two_plane, ten_bit, uv_swap);
}

// 【方案1】获取视频平面纹理 ID（供 CUDA interop 注册）
static void gl_get_video_textures(void* ctx, unsigned int* y, unsigned int* uv,
                                  unsigned int* u, unsigned int* v) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (y) *y = priv->texture_y;
    if (uv) *uv = priv->texture_uv;
    if (u) *u = priv->texture_u;
    if (v) *v = priv->texture_v;
}

#ifdef _WIN32
// 宿主包解析 WGL 互操作函数（GL 上下文当前时调用；一次性）
static int gl_resolve_dx_procs(GlRendererPriv* priv) {
    if (g_dx_procs_resolved) {
        return g_fn_dx_open && g_fn_dx_reg && g_fn_dx_unreg &&
               g_fn_dx_lock && g_fn_dx_unlock && g_fn_dx_close;
    }
    g_dx_procs_resolved = 1;
    if (!priv->host.get_proc_address || !priv->host.impl) return 0;
    g_fn_dx_open   = (PFN_wglDXOpenDeviceNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXOpenDeviceNV");
    g_fn_dx_reg    = (PFN_wglDXRegisterObjectNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXRegisterObjectNV");
    g_fn_dx_unreg  = (PFN_wglDXUnregisterObjectNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXUnregisterObjectNV");
    g_fn_dx_lock   = (PFN_wglDXLockObjectsNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXLockObjectsNV");
    g_fn_dx_unlock = (PFN_wglDXUnlockObjectsNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXUnlockObjectsNV");
    g_fn_dx_close  = (PFN_wglDXCloseDeviceNV_t)priv->host.get_proc_address(priv->host.impl, "wglDXCloseDeviceNV");
    if (!g_fn_dx_open || !g_fn_dx_reg || !g_fn_dx_unreg ||
        !g_fn_dx_lock || !g_fn_dx_unlock || !g_fn_dx_close) {
        fprintf(stderr, "[GL] WGL_NV_DX_interop functions missing\n");
        return 0;
    }
    return 1;
}

// ─────────────────────────────────────────────────────
// 【蓝图 P 项 / P2.1 Windows】D3D11VA interop 零拷贝（WGL_NV_DX_interop2）
// 调用序：mnp_d3d11_copy_to_shared（D3D 半边：解码器 slice → 可共享
// standalone 纹理，keyed mutex 已释放）→ wglDXRegisterObjectNV 注册为单个
// GL 纹理（纹理实例变化时重注册）→ wglDXLockObjectsNV 锁定 → gl_render
// 用 interop 程序绘制 → gl_interop_after_render 解锁。
// 返回 0 成功（调用方随后 render()），-1 失败（调用方降级 sync CPU 回读）。
// ─────────────────────────────────────────────────────
// 注册一个平面：建 GL 纹理名 → 设采样参数 → wglDXRegisterObjectNV。
// 纹理名须由 glGenTextures 产生且**不预分配存储**（存储由驱动在注册时从
// DX 资源映射）；hObject 规范类型是 IDXGIResource*。
static void gl_interop_after_render(GlRendererPriv* priv);

static int dx_register_plane(GlRendererPriv* priv, void* dxgi, GLuint* out_tex,
                             void** out_obj, const char* tag) {
    *out_tex = 0;
    *out_obj = NULL;
    if (!dxgi) {
        fprintf(stderr, "[GL] %s 平面 DXGI 资源缺失\n", tag);
        return 0;
    }
    glGenTextures(1, out_tex);
    glBindTexture(GL_TEXTURE_2D, *out_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    *out_obj = g_fn_dx_reg(priv->dx_gl_dev, dxgi, *out_tex, GL_TEXTURE_2D,
                           MNP_WGL_ACCESS_READ_ONLY_NV);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (!*out_obj) {
        fprintf(stderr, "[GL] %s 平面注册失败: GLE=0x%x WLE=0x%lx\n",
                tag, (unsigned)glGetError(), (unsigned long)GetLastError());
        glDeleteTextures(1, out_tex);
        *out_tex = 0;
        return 0;
    }
    return 1;
}

static void dx_unregister_planes(GlRendererPriv* priv) {
    if (priv->dx_gl_dev) {
        if (priv->dx_reg_obj_y) g_fn_dx_unreg(priv->dx_gl_dev, priv->dx_reg_obj_y);
        if (priv->dx_reg_obj_uv) g_fn_dx_unreg(priv->dx_gl_dev, priv->dx_reg_obj_uv);
    }
    priv->dx_reg_obj_y = NULL;
    priv->dx_reg_obj_uv = NULL;
    if (priv->interop_tex_y) {
        glDeleteTextures(1, &priv->interop_tex_y);
        priv->interop_tex_y = 0;
    }
    if (priv->interop_tex_uv) {
        glDeleteTextures(1, &priv->interop_tex_uv);
        priv->interop_tex_uv = 0;
    }
}

static int gl_interop_present(void* ctx, void* d3d11_texture, int slice_index,
                              int w, int h, int ten_bit) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!d3d11_texture || w <= 0 || h <= 0) return -1;
    if (!gl_resolve_dx_procs(priv)) return -1;
    // 【门禁钩子】强制首帧失败，用于验证"运行期降级 → SYNC-CPU"路径
    //（MNP_NO_INTEROP 走的是协商期关闭，覆盖不到这条运行期分支）
    if (mnp_env("MNP_INTEROP_FAIL")) return -1;

    // ① D3D 侧半边：planar P010/NV12 → Y + UV 两张非 planar 共享纹理
    int is_p010 = 0;
    void* shared = mnp_d3d11_split_planes(
        (MnpD3D11Interop**)&priv->d3d_interop_inst,
        d3d11_texture, slice_index, w, h, &is_p010);
    if (!shared) return -1;
    priv->frame_is_interop_10bit = ten_bit ? 1 : is_p010;

    // ② WGL 设备句柄懒打开（用 D3D 半边实例持有的 ID3D11Device*）
    if (!priv->dx_gl_dev) {
        void* dev = mnp_d3d11_get_device((MnpD3D11Interop*)priv->d3d_interop_inst);
        if (!dev) return -1;
        priv->dx_gl_dev = g_fn_dx_open(dev);
        if (!priv->dx_gl_dev) {
            fprintf(stderr, "[GL] wglDXOpenDeviceNV failed\n");
            return -1;
        }
        printf("[GL] wglDX device opened (zero-copy D3D11VA path active)\n");
    }

    // ③ 共享纹理实例变化（首帧/尺寸/重建）→ 两个平面一并重注册
    if (shared != priv->dx_reg_tex || w != priv->interop_w || h != priv->interop_h) {
        if (priv->interop_locked) {
            gl_interop_after_render(priv);
        }
        dx_unregister_planes(priv);
        MnpD3D11Interop* inst = (MnpD3D11Interop*)priv->d3d_interop_inst;
        if (!dx_register_plane(priv, mnp_d3d11_get_dxgi_y(inst), &priv->interop_tex_y,
                               &priv->dx_reg_obj_y, "Y")) {
            return -1;
        }
        if (!dx_register_plane(priv, mnp_d3d11_get_dxgi_uv(inst), &priv->interop_tex_uv,
                               &priv->dx_reg_obj_uv, "UV")) {
            dx_unregister_planes(priv);   // Y 已注册，回滚避免半注册状态
            return -1;
        }
        priv->dx_reg_tex = shared;
        priv->interop_w = w;
        priv->interop_h = h;
        GL_LOGI("[GL] registered %dx%d %s zero-copy planes "
               "(Y tex=%u + UV tex=%u)\n", w, h,
               priv->frame_is_interop_10bit ? "P010" : "NV12",
               (unsigned)priv->interop_tex_y, (unsigned)priv->interop_tex_uv);
    }

    // ④ 锁定两个平面（GL 侧获取各自 keyed mutex）→ 供本帧 render 采样。
    //    顺序与 D3D 侧 AcquireSync 一致（Y 先），避免交叉等待。
    void* objs[2] = { priv->dx_reg_obj_y, priv->dx_reg_obj_uv };
    if (!g_fn_dx_lock(priv->dx_gl_dev, 2, objs)) {
        fprintf(stderr, "[GL] wglDXLockObjectsNV failed\n");
        return -1;
    }
    priv->interop_locked = 1;
    priv->frame_is_interop = 1;
    priv->width = w;
    priv->height = h;

    // 【拆分验证探针】驱动映射出的两平面尺寸/位深——Y 应 w×h、UV 应 w/2×h/2，
    // 位深 16=P010 / 8=NV12；色度 green_size 为 0 即拆分失败（画面会纯绿）
    {
        static int probe_done = 0;
        if (!probe_done) {
            probe_done = 1;
            GLint v[8];
            GLuint texs[2] = { priv->interop_tex_y, priv->interop_tex_uv };
            for (int p = 0; p < 2; ++p) {
                glBindTexture(GL_TEXTURE_2D, texs[p]);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &v[0]);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &v[1]);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_RED_SIZE, &v[2]);
                glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_GREEN_SIZE, &v[3]);
                fprintf(stderr, "[GL] %s tex=%u size=%dx%d bits R=%d G=%d\n",
                        p == 0 ? "Y " : "UV", (unsigned)texs[p], v[0], v[1], v[2], v[3]);
            }
            glBindTexture(GL_TEXTURE_2D, 0);
        }
    }
    return 0;
}

// gl_render 视频绘制完成后解锁（释放 keyed mutex 给下一帧 D3D 写入）
static void gl_interop_after_render(GlRendererPriv* priv) {
    if (priv->interop_locked && priv->dx_gl_dev &&
        priv->dx_reg_obj_y && priv->dx_reg_obj_uv) {
        void* objs[2] = { priv->dx_reg_obj_y, priv->dx_reg_obj_uv };
        g_fn_dx_unlock(priv->dx_gl_dev, 2, objs);
    }
    priv->interop_locked = 0;
}

// 析构清理（GL 上下文仍有效时调用）
static void gl_interop_destroy(GlRendererPriv* priv) {
    gl_interop_after_render(priv);
    dx_unregister_planes(priv);
    if (priv->dx_gl_dev) {
        g_fn_dx_close(priv->dx_gl_dev);
        priv->dx_gl_dev = NULL;
    }
    mnp_d3d11_interop_free((MnpD3D11Interop*)priv->d3d_interop_inst);
    priv->d3d_interop_inst = NULL;
    priv->dx_reg_tex = NULL;
}
#endif // _WIN32

// 【初始化 OpenGL 上下文】
// 【性能对打 2026-10-17】UI 位图脏标志入口（管线在位图内容变化时置 1）
// 单窗口假设（与蓝图任务 F 一致）：文件级 priv 指针在 gl_init 时登记
static GlRendererPriv* g_mnp_gl_priv = NULL;

// ──【修改392】gl_init 拆出的五段（只搬不改：段为原 4 缩进顶层语句，逐字迁移；
//   int 段的 return -1 错误路径原样保留，结尾补 return 0 落回主流程）──

static void gl_init_parse_switches(GlRendererPriv* priv) {
    // 【P2.2】默认色彩参数（BT.601/limited/SDR，旧行为；首帧上传时按流标记更新）
    priv->frame_color_space = MNP_CSP_BT601;
    priv->frame_color_range = MNP_RANGE_LIMITED;
    priv->frame_color_trc = MNP_TRC_SDR;
    priv->csp_logged = -1;   // 【#56 ⑭】首个真正生效的色彩参数必须被说出来

    // 【P2.2】MNP_TONEMAP：HDR（PQ/HLG）源 tone mapping，默认自动启用（HDR 源生效）；
    // =0 关闭。SDR 源不受影响。
    {
        const char* tm = mnp_env("MNP_TONEMAP");
        if (!tm || tm[0] == '\0' || strcmp(tm, "0") != 0) {
            priv->tonemap_enabled = 1;
        }
    }

    // 【P1-2】MNP_TONEMAP_CURVE：HDR tone mapping 曲线。默认 bt2390（P2.2 的既有行为）；
    // 其余三档只在 HDR 源上生效（SDR 源的 tonemap_mode 恒 0）。两端解析必须逐字相同。
    {
        const char* tc = mnp_env("MNP_TONEMAP_CURVE");
        priv->tm_curve = 0;
        if (tc && tc[0]) {
            if (strcmp(tc, "reinhard") == 0 || strcmp(tc, "1") == 0) {
                priv->tm_curve = 1;
            } else if (strcmp(tc, "hable") == 0 || strcmp(tc, "2") == 0) {
                priv->tm_curve = 2;
            } else if (strcmp(tc, "mobius") == 0 || strcmp(tc, "3") == 0) {
                priv->tm_curve = 3;
            }
        }
        GL_LOGI("[GL] tonemap curve %d (MNP_TONEMAP_CURVE)\n", priv->tm_curve);
    }

    // 【P1-2b】MNP_PEAK_EST：无 MaxCLL 的 PQ 源用 64x36 probe + 直方图估峰值，
    // 默认开；=0 关（回退到"按 10000nits 归一化"的旧行为）。只影响 PQ 源。
    {
        const char* pe = mnp_env("MNP_PEAK_EST");
        priv->peak_est_enabled = !(pe && pe[0] == '0');
        mnp_peak_est_reset(&priv->peak_est);
        GL_LOGI("[GL] peak estimate %s (MNP_PEAK_EST)\n",
                priv->peak_est_enabled ? "on" : "off");
    }

    // 【P1-1】MNP_SCALER=2pass：两遍可分离（亮度）替代单遍 lanczos2/lanczos3；默认单遍。
    {
        const char* sc = mnp_env("MNP_SCALER");
        priv->scale_2pass_enabled = (sc && strcmp(sc, "2pass") == 0) ? 1 : 0;
        GL_LOGI("[GL] scaler %s (MNP_SCALER)\n",
                priv->scale_2pass_enabled ? "2pass (luma only, opt-in)" : "single pass");
    }
    // 【P1-4】HDR 直通只在 D3D11 实现；GL 上显式说明，避免“开关没生效”
    {
        const char* hp = mnp_env("MNP_HDR_PASSTHROUGH");
        if (hp && hp[0] == '1') {
            printf("[GL] HDR passthrough 只在 D3D11 后端实现（--backend d3d11）；"
                   "本后端忽略，保持 tone map->SDR\n");
        }
    }

    // 【P4.1】MNP_DOWNSCALE：降分辨率渲染。=1 强制半分辨率；=0 强制关；
    // 未设=自动（管线按渲染瓶颈自适应切换，见 async_pipeline）
    priv->render_scale_ = 0;
    {
        const char* ds = mnp_env("MNP_DOWNSCALE");
        if (ds && strcmp(ds, "1") == 0) {
            priv->render_scale_ = 2;
            GL_LOGI("[GL] downscale forced ON (MNP_DOWNSCALE=1)\n");
        }
    }

    // 【P2.5】MNP_SHARP：亮度锐化开关。=1/on/true → 0.5；或直接给强度值（0~2）
    {
        const char* sh = mnp_env("MNP_SHARP");
        if (sh && sh[0]) {
            if (strcmp(sh, "1") == 0 || strcmp(sh, "on") == 0 || strcmp(sh, "true") == 0) {
                priv->sharpen_amount = 0.5f;
            } else {
                float v = (float)atof(sh);
                if (v < 0.0f) v = 0.0f;
                if (v > 2.0f) v = 2.0f;
                priv->sharpen_amount = v;
            }
            if (priv->sharpen_amount > 0.0f) {
                GL_LOGI("[GL] luma unsharp enabled: amount=%.2f (MNP_SHARP)\n",
                       priv->sharpen_amount);
            }
        }
    }

    // 【P2.5】MNP_SCALE：缩放算法。lanczos/1 → lanczos2；
    // bilinear/0/未设置 → GL_LINEAR（零额外开销）。
    // 亮度 lanczos2 放大/缩小都生效（sampleYLuma 按 scale_ratio 扩核宽，
    // 缩小时最多 8 taps 抗混叠）；色度只在放大时 lanczos2，缩小时保持
    // bilinear（sampleChroma 在 scale_ratio < 1 处直接返回线性采样）。
    {
        const char* sc = mnp_env("MNP_SCALE");
    // 【P1-3】MNP_GAMUT：0=关（现状）1=2020->709 矩阵+裁剪（默认）2=矩阵+保亮度色域压缩
    {
        const char* gm = mnp_env("MNP_GAMUT");
        priv->gamut_mode_enabled = (gm && gm[0]) ? atoi(gm) : 1;
        if (priv->gamut_mode_enabled < 0 || priv->gamut_mode_enabled > 2) {
            priv->gamut_mode_enabled = 1;
        }
        GL_LOGI("[GL] gamut mode %d (MNP_GAMUT)\n", priv->gamut_mode_enabled);
    }

        // 【P1-1】MNP_SCALE=lanczos3 → 亮度走 lanczos3（6x6 taps，仅放大）
        if (sc && strcmp(sc, "lanczos3") == 0) {
            priv->scale_lanczos3_enabled = 1;
            priv->scale_lanczos_enabled = 1;
        }
        const char* smh = mnp_env("MNP_SCALE_MAXH");
        priv->scale_max_h = (smh && smh[0]) ? atoi(smh) : 1080;
        if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
            priv->scale_lanczos_enabled = 1;
            GL_LOGI("[GL] lanczos2 upscale enabled (MNP_SCALE=%s)\n", sc);
        }
    }

    // 【P0-1】MNP_DITHER：8-bit 输出有序抖动，默认开；=0 关（同轮 A/B / 回退）。
    {
        const char* dt = mnp_env("MNP_DITHER");
        priv->dither_enabled = !(dt && dt[0] == '0');
        GL_LOGI("[GL] dither %s (MNP_DITHER)\n",
                priv->dither_enabled ? "on (8-bit output)" : "off");
    }
    // 【P0-4】MNP_LINEAR_LIGHT：亮度域线性缩放（gamma 解码→加权→再编码），默认关。
    {
        const char* ll = mnp_env("MNP_LINEAR_LIGHT");
        priv->linear_light_enabled = (ll && ll[0] && ll[0] != '0');
        GL_LOGI("[GL] linear-light scaling %s (MNP_LINEAR_LIGHT)\n",
                priv->linear_light_enabled ? "on" : "off");
    }

    // 【P0-2】MNP_DEBAND：梯度门控抖动（平坦区保抖动、细节区抑制），默认开；=0 关。
    {
        const char* db = mnp_env("MNP_DEBAND");
        priv->deband_enabled = !(db && db[0] == '0');
        GL_LOGI("[GL] deband %s (MNP_DEBAND)\n",
                priv->deband_enabled ? "on (gradient-gated dither)" : "off");
    }
    // 【P0-3】MNP_CHROMA：色度上采样。cr/catmull → Catmull-Rom（默认）；
    // 0/bilinear → 硬件双线性。
    {
        const char* cr = mnp_env("MNP_CHROMA");
        // 默认 Catmull-Rom；MNP_CHROMA=0/bilinear 强制关
        priv->chroma_cr_enabled = !(cr && cr[0] &&
                                   (strcmp(cr, "0") == 0 || strcmp(cr, "bilinear") == 0));
        const char* cm = mnp_env("MNP_CHROMA_MAXH");
        priv->chroma_max_h = (cm && cm[0]) ? atoi(cm) : 1080;
        GL_LOGI("[GL] chroma upsample %s (MNP_CHROMA)\n",
                priv->chroma_cr_enabled ? "catmull-rom" : "bilinear");
    }
}

static int gl_init_create_textures(GlRendererPriv* priv, int width, int height) {
    // 创建 YUV 纹理（默认三平面 YUV420P；收到 NV12/P010 帧时按需重建为对应配置）
    priv->texture_y = create_plane_texture(GL_R8, width, height, GL_RED, GL_UNSIGNED_BYTE);
    priv->texture_u = create_plane_texture(GL_R8, width / 2, height / 2, GL_RED, GL_UNSIGNED_BYTE);
    priv->texture_v = create_plane_texture(GL_R8, width / 2, height / 2, GL_RED, GL_UNSIGNED_BYTE);

    GL_LOGI("[GL] YUV textures created (%dx%d, %dx%d, %dx%d)\n",
           width, height, width/2, height/2, width/2, height/2);
    
    // 【创建 per-image 字幕纹理数组】
    priv->max_subtitle_textures = 10;  // 最多支持 10 个 img 碎片
    priv->subtitle_textures = (GLuint*)calloc(priv->max_subtitle_textures, sizeof(GLuint));
    if (!priv->subtitle_textures) {
        fprintf(stderr, "[GL] FATAL: Failed to allocate subtitle texture array!\n");
        return -1;
    }
    // 预生成纹理 ID
    glGenTextures(priv->max_subtitle_textures, priv->subtitle_textures);
    for (int i = 0; i < priv->max_subtitle_textures; i++) {
        glBindTexture(GL_TEXTURE_2D, priv->subtitle_textures[i]);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RED, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
    }
    GL_LOGI("[GL] Created %d per-image subtitle textures\n", priv->max_subtitle_textures);
    
    return 0;
}

static int gl_init_build_nv12_program(GlRendererPriv* priv) {
    // 【S1 定靶计时】各 program 编译+链接耗时（MNP_STARTUP_PROFILE 未设时零开销）
    mnp_startup_c_tick("gl_sh_begin");
    // 【S3-a/S3-b】三平面 yuv420p 程序（原 266ms 最大单项）与 blit 程序
    //（含专用几何，冷编译 ~125ms）都不在 init 期编译：前者等首次画 CPU 帧、
    // 后者等首次用降分辨率 FBO。硬解零拷贝片源两个都不会用到。
    // 【NV12 双平面着色器】编译与链接（供 NV12/NV21/P010 帧与 interop 使用）
    // 【S3-c】首帧必用，惰性化无效（省不掉，只是从 init 挪到首帧）；能省的是
    // **让它和 decoder_init 重叠**：支持平行编译的驱动上先发射命令、不查状态，
    // 到首帧再回收（见 gl_ensure_nv12_resolved）。不支持则退回原来的同步写法。
    int nv12_from_cache = 0;
    {   /* 【#48-B】命中二进制就整段跳过（连异步发射也不用），省掉本机 ~220ms 冷编译 */
        GLuint cached = progbin_try_load(priv, "p3_nv12",
                                         vertex_shader_src, fragment_shader_nv12_src);
        if (cached) {
            priv->shader_program_nv12 = cached;
            gl_bind_nv12_uniforms(priv);
            nv12_from_cache = 1;
        }
    }
    if (!nv12_from_cache) {
        const int async_nv12 = gl_parallel_compile_available();
        GLuint nv12_vert, nv12_frag;
        // 一行说明"为什么加速没生效"——本项目的上下文是 3.3 Core，扩展只能
        // glGetStringi 枚举，不同驱动支持度差异大，缺这行只能靠猜
        GL_LOGI("[GL] GL %s | parallel_shader_compile=%s\n",
               (const char*)glGetString(GL_VERSION), async_nv12 ? "yes" : "no");
        if (async_nv12) {
            nv12_vert = compile_shader_nowait(GL_VERTEX_SHADER, vertex_shader_src);
            nv12_frag = compile_shader_nowait(GL_FRAGMENT_SHADER, fragment_shader_nv12_src);
        } else {
            nv12_vert = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
            nv12_frag = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_nv12_src);
            if (!nv12_vert || !nv12_frag) {
                fprintf(stderr, "[GL] FATAL: NV12 shader compilation failed!\n");
                if (nv12_vert) glDeleteShader(nv12_vert);
                if (nv12_frag) glDeleteShader(nv12_frag);
                return -1;
            }
        }
        priv->shader_program_nv12 = glCreateProgram();
        glAttachShader(priv->shader_program_nv12, nv12_vert);
        glAttachShader(priv->shader_program_nv12, nv12_frag);
        glLinkProgram(priv->shader_program_nv12);
        glDeleteShader(nv12_vert);
        glDeleteShader(nv12_frag);

        if (async_nv12) {
            priv->nv12_pending = 1;
            GL_LOGI("[GL] NV12 program issued async (parallel_shader_compile),"
                   " resolve at first frame\n");
        } else {
            GLint nv12_link_ok = 0;
            glGetProgramiv(priv->shader_program_nv12, GL_LINK_STATUS, &nv12_link_ok);
            if (!nv12_link_ok) {
                char info_log[512];
                glGetProgramInfoLog(priv->shader_program_nv12, 512, NULL, info_log);
                fprintf(stderr, "[GL] FATAL: NV12 shader program linking failed: %s\n", info_log);
                return -1;
            }
            gl_bind_nv12_uniforms(priv);
            /* 同步路径链接完了，顺手存二进制（异步路径在 resolve 那里存） */
            progbin_save(priv, priv->shader_program_nv12, "p3_nv12",
                         vertex_shader_src, fragment_shader_nv12_src);
        }
    }

    mnp_startup_c_tick("gl_sh_p3_nv12");
    return 0;
}

static int gl_init_build_overlay_programs(GlRendererPriv* priv) {
    // 【Step 1: 准备字幕 Shader】【#48-B】先试二进制缓存
    GLuint subtitle_prog = 0;
    if (progbin_build(priv, "p4_subtitle", vertex_shader_src,
                      subtitle_fragment_shader_src, &subtitle_prog) < 0) {
        fprintf(stderr, "[GL] FATAL: Subtitle shader program build failed!\n");
        return -1;
    }
    priv->subtitle_shader_program = subtitle_prog;
    GL_LOGI("[GL] Subtitle shader program ready (ID=%u)\n",
           priv->subtitle_shader_program);

    // 获取字幕着色器 uniform 位置
    priv->subtitle_uniform_text_texture = glGetUniformLocation(priv->subtitle_shader_program, "textTexture");
    priv->subtitle_uniform_text_color = glGetUniformLocation(priv->subtitle_shader_program, "textColor");
    
    GL_LOGI("[GL] Subtitle uniform locations: textTexture=%d, textColor=%d\n",
           priv->subtitle_uniform_text_texture, priv->subtitle_uniform_text_color);
    
    mnp_startup_c_tick("gl_sh_p4_subtitle");
        // 【OSD专用Shader】【#48-B】先试二进制缓存
    GLuint osd_prog = 0;
    if (progbin_build(priv, "p5_osd", osd_vertex_shader_src,
                      osd_fragment_shader_src, &osd_prog) < 0) {
        fprintf(stderr, "[GL] FATAL: OSD shader program build failed\n");
        return -1;
    }
    priv->osd_shader_program = osd_prog;
    GL_LOGI("[GL] OSD shader program ready (ID=%u)\n", priv->osd_shader_program);
    mnp_startup_c_tick("gl_shaders");   // init 期 3 个 program 完成（三平面/blit 已改惰性，见 S3-a/b）
    // 【#48-B】init 期就把计数打出来：门禁是"首帧一到就杀进程"的，等不到收尾那行
    GL_LOGI("[GL] hit=%d miss=%d reject=%d enabled=%d\n",
           priv->progbin_hits, priv->progbin_misses, priv->progbin_rejects, priv->progbin_ok);
    fflush(stdout);

    // 获取 OSD Shader uniform 位置
    priv->osd_uniform_texture = glGetUniformLocation(priv->osd_shader_program, "osdTexture");
    GL_LOGI("[GL] OSD uniform location: osdTexture=%d\n", priv->osd_uniform_texture);
    
    return 0;
}

static void gl_init_create_vao(GlRendererPriv* priv) {
    // 【关键修复】创建 VAO 和 VBO（现代 OpenGL 必需）
    // 属性位置由 vertex_shader_src 的 layout(location=0/1) 显式钉死，与下面
    // glVertexAttribPointer 的索引一一对应——所以建 VAO 前无需 glUseProgram
    // 某个 program（【S3-a】三平面程序已不在 init 期编译，这里也没有 program 可绑）
    glGenVertexArrays(1, &priv->vao);
    glBindVertexArray(priv->vao);
    
    // 全屏四边形的顶点坐标
    GLfloat vertices[] = {
        -1.0f, -1.0f,  // 左下
         1.0f, -1.0f,  // 右下
         1.0f,  1.0f,  // 右上
        -1.0f,  1.0f   // 左上
    };
    
    glGenBuffers(1, &priv->vbo_vertices);
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferData(GL_ARRAY_BUFFER, sizeof(vertices), vertices, GL_STATIC_DRAW);
    
    // 设置位置属性指针（location = 0）
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(0);
    
    // 纹理坐标（修正：Y轴翻转，因为OpenGL原点在左下角，而FFmpeg图像原点在左上角）
    GLfloat texcoords[] = {
        0.0f, 1.0f,  // 左下 - 对应图像的底部
        1.0f, 1.0f,  // 右下 - 对应图像的底部
        1.0f, 0.0f,  // 右上 - 对应图像的顶部
        0.0f, 0.0f   // 左上 - 对应图像的顶部
    };
    
    glGenBuffers(1, &priv->vbo_texcoords);
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferData(GL_ARRAY_BUFFER, sizeof(texcoords), texcoords, GL_STATIC_DRAW);
    
    // 【关键修复】重新绑定 VBO 后再设置属性指针
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 0, 0);
    glEnableVertexAttribArray(1);
    
    glBindVertexArray(0);

    GL_LOGI("[GL] VAO and VBO created successfully\n");
}

static int gl_init(void* ctx, void* gl_host, int width, int height) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    g_mnp_gl_priv = priv;                  // 【性能对打】脏标志入口登记
    priv->osd_upload_dirty_ = 1;           // 首帧必须上传
    priv->progress_upload_dirty_ = 1;

    // 【蓝图 K 项】GL 上下文由窗口系统（IWindowSystem）创建并持有；
    // 此处只接宿主包（swap/interval/drawable/proc），不再 SDL_GL_CreateContext
    if (!gl_host) {
        fprintf(stderr, "[GL] gl_host missing\n");
        return -1;
    }
    priv->host = *(MnpGlHost*)gl_host;
    if (priv->host.set_swap_interval && priv->host.impl) {
        // 【关键修复】设置垂直同步，防止黑屏闪烁（原 SDL_GL_SetSwapInterval(1)）
        priv->host.set_swap_interval(priv->host.impl, 1);
        GL_LOGI("[GL] VSync enabled\n");
    }
    mnp_startup_c_tick("gl_context");

    // 打印 OpenGL 版本信息
    const char* version = (const char*)glGetString(GL_VERSION);
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    const char* renderer_str = (const char*)glGetString(GL_RENDERER);
    snprintf(priv->renderer_name_, sizeof(priv->renderer_name_), "%s",
             renderer_str ? renderer_str : "");
    GL_LOGI("[GL] OpenGL Version: %s\n", version ? version : "Unknown");
    GL_LOGI("[GL] Vendor: %s\n", vendor ? vendor : "Unknown");
    GL_LOGI("[GL] Renderer: %s\n", renderer_str ? renderer_str : "Unknown");

    // 【#48-B 前置判据】program 二进制缓存的前提是驱动真的能产出/消费二进制：
    // ARB_get_program_binary 在列 **且** GL_NUM_PROGRAM_BINARY_FORMATS>0（扩展在而
    // 格式数为 0 = 驱动拒绝使用二进制）。本机 Intel 驱动已证明没有
    // GL_KHR_parallel_shader_compile（修改141：#8 标了完成但在这块卡上从未生效），
    // 所以能力必须在写任何缓存代码之前打成一行，不在就把立项关掉。
    {
#ifndef GL_NUM_PROGRAM_BINARY_FORMATS
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#endif
        GLint nfmt = -1;
        const int has_gpb = gl_ext_supported("GL_ARB_get_program_binary");
        const int has_loader = gl_ext_supported("GL_EXT_shader_binary_loader_fallback");
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
        GL_LOGI("[GL] program_binary: ARB_get_program_binary=%d "
               "loader_fallback=%d formats=%d\n", has_gpb, has_loader, (int)nfmt);
    }
    progbin_init(priv);   // 【#48-B】能力+开关+目录定完，后面每个 program 走它
    
    priv->width = width;
    priv->height = height;

    // 【修改392】默认色彩参数 + 全部 MNP_* 渲染开关解析迁至 gl_init_parse_switches。
    gl_init_parse_switches(priv);

    // 【修改392】YUV/字幕纹理创建迁至 gl_init_create_textures（-1=失败）。
    if (gl_init_create_textures(priv, width, height) < 0) return -1;

    // 【修改392】NV12 程序（二进制缓存/异步发射/同步链接）迁至 gl_init_build_nv12_program。
    if (gl_init_build_nv12_program(priv) < 0) return -1;

    // 【修改392】字幕/OSD 程序与 uniform 接线迁至 gl_init_build_overlay_programs。
    if (gl_init_build_overlay_programs(priv) < 0) return -1;

    // 【修改392】全屏 VAO/VBO 创建迁至 gl_init_create_vao。
    gl_init_create_vao(priv);


    GL_LOGI("[GL] Initialized successfully (%dx%d)\n", width, height);
    mnp_startup_c_tick("gl_init_done");
    return 0;
}

// 【上传视频帧到 GPU 纹理】
// 【方案2+方案3】按帧格式分支：NV12/NV21 两平面(R8+RG8) / P010 两平面(R16+RG16) /
// YUV420P10 三平面(R16×3) / YUV420P 三平面(R8×3)，上传统一走 PBO 三缓冲异步路径
// 【蓝图 2.1】10-bit 帧零 CPU 转换直通：数据在 16-bit 高位，shader 归一化采样无需降位深
static void gl_upload_frame(void* ctx, const GpuVideoFrame* frame) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    priv->frame_is_interop = 0;  // 【蓝图 P 项】CPU 上传路径接管本帧（退出 interop 双纹理路径）

    static int upload_ticked = 0;
    if (!upload_ticked) {
        upload_ticked = 1;
        mnp_startup_c_tick("gl_first_upload");
    }

    static int frame_count = 0;
    if (frame_count < 5) {
        GL_LOGI("[GL] Uploading frame %d: fmt=%s, %dx%d, stride=[%d,%d,%d]\n",
               frame_count + 1,
               frame->format == MNP_PIX_FMT_NV12 ? "NV12" :
               frame->format == MNP_PIX_FMT_NV21 ? "NV21" :
               frame->format == MNP_PIX_FMT_P010 ? "P010" :
               frame->format == MNP_PIX_FMT_YUV420P10 ? "YUV420P10" : "YUV420P",
               frame->width, frame->height,
               frame->stride[0], frame->stride[1], frame->stride[2]);
    }
    frame_count++;

    // 【按格式分支】
    int is_p010 = (frame->format == MNP_PIX_FMT_P010);
    int is_yuv10 = (frame->format == MNP_PIX_FMT_YUV420P10);
    int is_10bit_frame = is_p010 || is_yuv10;
    int is_nv12_frame = (frame->format == MNP_PIX_FMT_NV12 ||
                         frame->format == MNP_PIX_FMT_NV21);

    // 【资源重建】尺寸或平面配置变化时，重建纹理与 PBO 环（与零拷贝路径共用）
    gl_ensure_config(priv, frame->width, frame->height,
                     is_nv12_frame || is_p010, is_10bit_frame,
                     (frame->format == MNP_PIX_FMT_NV21) ? 1 : 0);

    priv->uv_swap = (frame->format == MNP_PIX_FMT_NV21) ? 1 : 0;

    // 【P2.2】按帧标记选择 YUV→RGB 矩阵与值域展开参数（含 TRC，HDR tone mapping 判定）
    gl_set_colorspace(priv, frame->color_space, frame->color_range, frame->color_trc);

    if (is_p010) {
        // P010：Y(R16, 2字节/纹素) + UV 交错(RG16, 4字节/纹素)
        upload_plane(priv, 0, priv->texture_y, priv->width, priv->height,
                     GL_RED, 2, GL_UNSIGNED_SHORT, frame->planes[0], frame->stride[0]);
        upload_plane(priv, 1, priv->texture_uv, priv->width / 2, priv->height / 2,
                     GL_RG, 4, GL_UNSIGNED_SHORT, frame->planes[1], frame->stride[1]);
    } else if (is_yuv10) {
        // YUV420P10：三平面 R16（2字节/纹素）
        upload_plane(priv, 0, priv->texture_y, priv->width, priv->height,
                     GL_RED, 2, GL_UNSIGNED_SHORT, frame->planes[0], frame->stride[0]);
        upload_plane(priv, 1, priv->texture_u, priv->width / 2, priv->height / 2,
                     GL_RED, 2, GL_UNSIGNED_SHORT, frame->planes[1], frame->stride[1]);
        upload_plane(priv, 2, priv->texture_v, priv->width / 2, priv->height / 2,
                     GL_RED, 2, GL_UNSIGNED_SHORT, frame->planes[2], frame->stride[2]);
    } else if (priv->frame_is_nv12) {
        // NV12：Y(R8, 1字节/纹素) + UV(RG8, 2字节/纹素)
        upload_plane(priv, 0, priv->texture_y, priv->width, priv->height,
                     GL_RED, 1, GL_UNSIGNED_BYTE, frame->planes[0], frame->stride[0]);
        upload_plane(priv, 1, priv->texture_uv, priv->width / 2, priv->height / 2,
                     GL_RG, 2, GL_UNSIGNED_BYTE, frame->planes[1], frame->stride[1]);
    } else {
        // YUV420P：三平面 R8
        upload_plane(priv, 0, priv->texture_y, priv->width, priv->height,
                     GL_RED, 1, GL_UNSIGNED_BYTE, frame->planes[0], frame->stride[0]);
        upload_plane(priv, 1, priv->texture_u, priv->width / 2, priv->height / 2,
                     GL_RED, 1, GL_UNSIGNED_BYTE, frame->planes[1], frame->stride[1]);
        upload_plane(priv, 2, priv->texture_v, priv->width / 2, priv->height / 2,
                     GL_RED, 1, GL_UNSIGNED_BYTE, frame->planes[2], frame->stride[2]);
    }
    priv->pbo_ring = (priv->pbo_ring + 1) % GLR_PBO_RING;

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
}

// 【P4.1】确保降分辨率 FBO 存在且尺寸匹配（尺寸变化时重建）
static int gl_ensure_fbo(GlRendererPriv* priv, int w, int h) {
    if (w <= 0 || h <= 0) {
        return 0;
    }
    if (priv->fbo_ && priv->fbo_w_ == w && priv->fbo_h_ == h) {
        return 1;
    }
    if (priv->fbo_tex_) {
        glDeleteTextures(1, &priv->fbo_tex_);
        priv->fbo_tex_ = 0;
    }
    if (priv->fbo_) {
        glDeleteFramebuffers(1, &priv->fbo_);
        priv->fbo_ = 0;
    }
    glGenTextures(1, &priv->fbo_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->fbo_tex_);
    // 【P0-5/修改360】降分辨率的**中间层**用 RGB10_A2（同样是 4 字节/像素）而不是 RGBA8：
    // 半分辨率渲染后再放大回来时，中间层的 8-bit 截断会变成放大的条带。
    // 10-bit 源在中间层保持 10-bit，量化只发生在最终输出那一次。
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->fbo_tex_, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[GL] downscale FBO incomplete -> disabled\n");
        glDeleteFramebuffers(1, &priv->fbo_);
        glDeleteTextures(1, &priv->fbo_tex_);
        priv->fbo_ = 0;
        priv->fbo_tex_ = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    priv->fbo_w_ = w;
    priv->fbo_h_ = h;
    GL_LOGI("[GL] downscale FBO ready: %dx%d\n", w, h);
    return 1;
}

// 【P1-2b】峰值估计的 probe 目标：64x36 RGBA8（PQ 信号 8-bit 足够估峰值）
// 注意：本函数在视频绘制的纹理/程序绑定**之后**被调用，必须完整保存/恢复
// 活动纹理单元、2D 绑定与 FBO 绑定——否则会把 Y/UV 纹理顶掉，且 probe 纹理
// 若还挂在采样单元上就成了"边采样边渲染"（实测输出 (0,255,0) 全绿）。
static int gl_ensure_probe_fb(GlRendererPriv* priv) {
    if (priv->probe_fbo_) return 1;
    if (priv->probe_failed_) return 0;
    GLint prev_unit = GL_TEXTURE0, prev_tex = 0, prev_fb = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_unit);
    glActiveTexture(GL_TEXTURE7);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGenTextures(1, &priv->probe_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->probe_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, MNP_PEAK_EST_W, MNP_PEAK_EST_H,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->probe_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->probe_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->probe_tex_, 0);
    int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_unit);
    if (!ok) {
        fprintf(stderr, "[GL] peak probe FBO incomplete -> estimate disabled\n");
        glDeleteFramebuffers(1, &priv->probe_fbo_);
        glDeleteTextures(1, &priv->probe_tex_);
        priv->probe_fbo_ = 0;
        priv->probe_tex_ = 0;
        priv->probe_failed_ = 1;
        return 0;
    }
    GL_LOGI("[GL] peak probe ready: %dx%d\n", MNP_PEAK_EST_W, MNP_PEAK_EST_H);
    return 1;
}

// 【P1-1/修改370】两遍 scaler 的资源：水平遍程序/VAO + (目标宽 × 源高) 中间层。
// 中间层用 RGB10_A2（10-bit，和 P0-5 的中间层同一条教训：别落 8-bit）。
static int gl_ensure_hscale(GlRendererPriv* priv, int w, int h) {
    if (priv->hscale_failed_) return 0;
    if (!priv->hscale_prog_) {
        if (progbin_build(priv, "p3_hscale", vertex_shader_src, hscale_fragment_shader_src,
                          &priv->hscale_prog_) < 0 || !priv->hscale_prog_) {
            priv->hscale_failed_ = 1;
            priv->hscale_prog_ = 0;
            fprintf(stderr, "[GL] 2pass hscale 程序编译失败 -> 退回单遍\n");
            return 0;
        }
        priv->h_uniform_tex_ = glGetUniformLocation(priv->hscale_prog_, "tex_y");
        priv->h_uniform_video_size_ = glGetUniformLocation(priv->hscale_prog_, "video_size");
        priv->h_uniform_tex_u_ = glGetUniformLocation(priv->hscale_prog_, "tex_u");
        priv->h_uniform_tex_v_ = glGetUniformLocation(priv->hscale_prog_, "tex_v");
        priv->h_uniform_tex_uv_ = glGetUniformLocation(priv->hscale_prog_, "tex_uv");
        priv->h_uniform_two_plane_ = glGetUniformLocation(priv->hscale_prog_, "two_plane");
        priv->h_uniform_bit_scale_ = glGetUniformLocation(priv->hscale_prog_, "bit_scale");
    }
    if (!priv->hscale_vao_) {
        static const float quad[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
        };
        glGenVertexArrays(1, &priv->hscale_vao_);
        glBindVertexArray(priv->hscale_vao_);
        glGenBuffers(1, &priv->hscale_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, priv->hscale_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              (void*)(2 * sizeof(float)));
        glBindVertexArray(0);
    }
    if (w <= 0 || h <= 0) return 0;
    if (priv->h_fbo_ && priv->h_w_ == w && priv->h_h_ == h) return 1;
    if (priv->h_tex_) { glDeleteTextures(1, &priv->h_tex_); priv->h_tex_ = 0; }
    if (priv->h_fbo_) { glDeleteFramebuffers(1, &priv->h_fbo_); priv->h_fbo_ = 0; }
    GLint prev_unit = GL_TEXTURE0, prev_tex = 0, prev_fb = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_unit);
    glActiveTexture(GL_TEXTURE7);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGenTextures(1, &priv->h_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->h_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->h_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->h_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->h_tex_, 0);
    const int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_unit);
    if (!ok) {
        fprintf(stderr, "[GL] 2pass 中间层 FBO 不完整 -> 退回单遍\n");
        glDeleteFramebuffers(1, &priv->h_fbo_);
        glDeleteTextures(1, &priv->h_tex_);
        priv->h_fbo_ = 0;
        priv->h_tex_ = 0;
        priv->hscale_failed_ = 1;
        return 0;
    }
    priv->h_w_ = w;
    priv->h_h_ = h;
    GL_LOGI("[GL] 2pass 中间层 ready: %dx%d\n", w, h);
    return 1;
}

// 【W-⑫-b】烧机用的离屏 FBO：尺寸＝**当前绘制目标**（半分辨率时就是半分辨率），
// 重复遍只写到这里 ⇒ 填充量/带宽真实发生，可见画面一律不受影响。
// 只在 MNP_FILL_BURN>1 时分配（诊断路径，默认不占显存）。
static int gl_ensure_burn_fb(GlRendererPriv* priv, int w, int h) {
    if (w <= 0 || h <= 0) return 0;
    if (priv->burn_fb_ && priv->burn_w_ == w && priv->burn_h_ == h) return 1;
    if (priv->burn_fb_) {
        glDeleteFramebuffers(1, &priv->burn_fb_);
        priv->burn_fb_ = 0;
    }
    if (priv->burn_tex_) {
        glDeleteTextures(1, &priv->burn_tex_);
        priv->burn_tex_ = 0;
    }
    glGenTextures(1, &priv->burn_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->burn_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &priv->burn_fb_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->burn_fb_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->burn_tex_, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[GL] burn FBO 不完整 -> 烧机跳过\n");
        glDeleteFramebuffers(1, &priv->burn_fb_);
        glDeleteTextures(1, &priv->burn_tex_);
        priv->burn_fb_ = 0;
        priv->burn_tex_ = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return 0;
    }
    priv->burn_w_ = w;
    priv->burn_h_ = h;
    fprintf(stderr, "[GL] burn FBO ready: %dx%d\n", w, h);
    return 1;
}

// 【R2】视频 pass 的 GPU 耗时测量：begin/end 包住"绘制到当前目标"这一段。
// 非阻塞回收：查询结果通常滞后几帧才可用，环里最多挂 8 个；拿不到就不发新查询，
// 绝不在这里 glFinish/glGetQueryObjectiv(阻塞版)——那会把异步管线变成同步等待，
// 为了"测得准"而把性能测没了是本末倒置。
static int video_pass_query_begin(GlRendererPriv* priv) {
    if (priv->dq_state_ == 0) {
        // 【#61 反证用诊断开关】MNP_GPU_TIMING=0 ⇒ 当作"这台机器没这条能力"。
        // 门禁拿它证明"量不到"读成 NA 而不是 0.0——没有这个开关，那条口径就只能在
        // 恰好没有 timer query 的机器上证，而那类机器上本来也没有别的判据可跑。
        const char* gt = mnp_env("MNP_GPU_TIMING");
        const int knob_off = (gt && strcmp(gt, "0") == 0);
        priv->dq_state_ = (!knob_off && gl_ext_supported("GL_ARB_timer_query")) ? 1 : -1;
        if (priv->dq_state_ == 1) glGenQueries(8, priv->dq_ids_);
        if (mnp_log_debug_c())
            fprintf(stderr, "[GL] GL_ARB_timer_query %s（视频 pass GPU 计时）\n",
                    priv->dq_state_ == 1 ? "可用"
                                         : (knob_off ? "不可用（MNP_GPU_TIMING=0）"
                                                     : "不可用（触发口径回退整圈耗时）"));
    }
    if (priv->dq_state_ != 1) {
        return 0;
    }
    if (priv->dq_pending_ >= 8) {
        // 【#61 同族】环满 = 计时静默停表，读数不再更新却看不出来 ⇒ 说一次。
        // 与 D3D11 侧同一句话，两后端的行为要能用同一份日志形状核对。
        if (!priv->dq_stall_warned_) {
            priv->dq_stall_warned_ = 1;
            fprintf(stderr, "[GL] 计时环满（8 个查询未回收）⇒ gpums 读数停止更新\n");
        }
        return 0;
    }
    glBeginQuery(GL_TIME_ELAPSED, priv->dq_ids_[priv->dq_write_]);
    priv->dq_write_ = (priv->dq_write_ + 1) % 8;
    priv->dq_pending_++;
    return 1;
}

static void video_pass_query_end(GlRendererPriv* priv) {
    glEndQuery(GL_TIME_ELAPSED);
}

// 【#61】回收必须**独立于**"本帧有没有开新查询"。原先它与 glEndQuery 写在同一支函数里，
// 调用点是 `if (dq) …end_collect(priv)` ⇒ 一旦环满（连续 8 帧结果没回来，负载高时是
// 可达的），dq_begin 返回 0 ⇒ 回收也不再执行 ⇒ 计时静默永久停止，读数停在最后一次
// 的均值或 0。D3D11 侧第一轮实测就是这个形状（222 帧全 0.0ms）。
static void video_pass_query_collect(GlRendererPriv* priv) {
    if (priv->dq_state_ != 1 || priv->dq_pending_ <= 0) {
        return;
    }
    const GLuint oldest = priv->dq_ids_[priv->dq_read_];
    GLuint ready = 0;
    glGetQueryObjectuiv(oldest, GL_QUERY_RESULT_AVAILABLE, &ready);
    if (!ready) {
        return;   // 还没回来：下一帧再试（不等）
    }
    GLuint64 ns = 0;   // 用 glext.h 的类型：LP64 下 GLuint64 是 unsigned long，不是 long long
    glGetQueryObjectui64v(oldest, GL_QUERY_RESULT, &ns);
    const double ms = (double)ns / 1e6;
    // 滑动均值（0.7/0.3）：单帧查询有噪声，而触发判定每 120 帧才看一次
    priv->dq_smooth_ms_ = priv->dq_samples_ == 0
                              ? ms
                              : priv->dq_smooth_ms_ * 0.7 + ms * 0.3;
    if (priv->dq_samples_ < 1000) priv->dq_samples_++;
    priv->dq_read_ = (priv->dq_read_ + 1) % 8;
    priv->dq_pending_--;
}

// 【R2】给上层读：最近若干帧"视频 pass GPU 耗时"的均值（ms）。
// 【#61】口径改成三态：<0 = 这台机器/这个后端没有这条能力，0 = 有但还没回收样本，
// >0 = 实测。原先两种情况都返回 0，于是"能力缺失"在日志里与"GPU 一点活没干"同形。
double gl_get_video_pass_ms(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!priv || priv->dq_state_ == -1) {
        return -1.0;
    }
    if (priv->dq_state_ != 1 || priv->dq_samples_ == 0) {
        return 0.0;
    }
    return priv->dq_smooth_ms_;
}

// 【解码路径可观测】返回建上下文时缓存的 GL_RENDERER（含厂商与型号）。
// 不碰 GL 状态，任何线程任何时候可读；非 GL 路径返回空串。
const char* gl_get_renderer_name(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    return priv ? priv->renderer_name_ : "";
}

// 【修改263】能力槽：GL 路径真的实现了半分辨率 FBO
static int gl_render_scale_supported(void* ctx) {
    (void)ctx;
    return 1;
}

// 【P4.1】设置降分辨率除数（0=关，2=半分辨率）
static void gl_set_render_scale(void* ctx, int divisor) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (divisor < 0) divisor = 0;
    if (divisor > 4) divisor = 4;
    if (divisor != 0 && divisor != 2) {
        divisor = 2;  // 当前仅实现半分辨率
    }
    if (priv->render_scale_ == divisor) {
        return;
    }
    priv->render_scale_ = divisor;
    GL_LOGI("[GL] render scale -> %s\n",
           divisor ? "half (downscale)" : "full (native)");
    if (divisor == 0 && priv->fbo_) {
        // 关闭即释放，避免长期占用 8MB+ 显存
        glDeleteTextures(1, &priv->fbo_tex_);
        glDeleteFramebuffers(1, &priv->fbo_);
        priv->fbo_tex_ = 0;
        priv->fbo_ = 0;
        priv->fbo_w_ = priv->fbo_h_ = 0;
    }
}

// 【渲染当前帧】
// ──【修改392】gl_render 拆出的七段（只搬不改；8 缩进段剥 4 入函数体；
//   分支体的 draw_video=0 由 helper 局部量承接并 return，语义一致）──

static void render_compute_scale(GlRendererPriv* priv, int drawable_w, int drawable_h,
                                 float* out_x, float* out_y) {
    // 【P2.5】显示区尺寸 → 缩放比（lanczos 仅放大时启用；提前计算供 uniform 用）
    float scale_x = 1.0f, scale_y = 1.0f;
    {
        float va = (priv->height > 0) ? (float)priv->width / (float)priv->height : 1.0f;
        float wa = (drawable_h > 0) ? (float)drawable_w / (float)drawable_h : 1.0f;
        if (wa > va) {
            scale_y = (float)drawable_h;
            scale_x = scale_y * va;
        } else {
            scale_x = (float)drawable_w;
            scale_y = (wa > 0.0f) ? scale_x / wa : scale_x;
        }
        scale_x = (priv->width > 0) ? scale_x / (float)priv->width : 1.0f;
        scale_y = (priv->height > 0) ? scale_y / (float)priv->height : 1.0f;
        // 填充模式：显示区覆盖整窗，按覆盖尺寸判定放大
        if (priv->view_mode == 1) {
            if (wa > va) {
                scale_y *= (va > 0.0f) ? wa / va : 1.0f;
            } else {
                scale_x *= (wa > 0.0f) ? va / wa : 1.0f;
            }
        }
    }
    *out_x = scale_x;
    *out_y = scale_y;
}

static int render_setup_nv12_pass(GlRendererPriv* priv, GLuint plane_y, GLuint plane_uv,
                                  int uv_swap, int ten_bit, float scale_x, float scale_y) {
    int draw_video = 1;
    // 【S3-c】异步发射的双平面程序在此回收（驱动编译已结束或此处等完）
    if (gl_ensure_nv12_resolved(priv) < 0) draw_video = 0;
    glUseProgram(priv->shader_program_nv12);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, plane_y);
    glUniform1i(priv->uniform_y_nv12, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, plane_uv);
    glUniform1i(priv->uniform_uv, 1);
    glUniform1f(priv->uniform_uv_swap, uv_swap ? 1.0f : 0.0f);
    // 【P2.2】矩阵 + 值域展开。bit_scale=1：P010 数据在 16-bit 高位，
    // R16/RG16 归一化后已与 8-bit 同域（与三平面 YUV420P10 的低位数据相反）
    gl_apply_colorspace_to(priv,
                           priv->uniform_yuv2rgb_nv12,
                           priv->uniform_y_off_nv12, priv->uniform_y_scale_nv12,
                           priv->uniform_c_off_nv12, priv->uniform_c_scale_nv12,
                           priv->uniform_bit_scale_nv12,
                           ten_bit, 1.0f);
    // 【P2.5】亮度锐化（MNP_SHARP，0=关）+ lanczos 放大
    gl_apply_postprocess(priv, priv->uniform_y_texel_nv12, priv->uniform_sharpen_nv12);
    gl_apply_scale(priv, priv->uniform_scale_lanczos_nv12, priv->uniform_video_size_nv12,
                   priv->uniform_scale_ratio_nv12, scale_x, scale_y);
    // 【P2.2】HDR tone mapping
    gl_apply_tonemap(priv, priv->uniform_tonemap_nv12, priv->uniform_tonemap_peak_nv12,
                     priv->uniform_tm_curve_nv12);
    glUniform1i(priv->uniform_dither_nv12, priv->dither_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->chroma_cr_enabled &&
                           (priv->chroma_max_h <= 0 || oh <= priv->chroma_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_chroma_cr_nv12, eff);
    }
    glUniform1i(priv->uniform_deband_nv12, priv->deband_enabled);
    glUniform1i(priv->uniform_linear_light_nv12, priv->linear_light_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->scale_lanczos3_enabled &&
                           (priv->scale_max_h <= 0 || oh <= priv->scale_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_scale_lanczos3_nv12, eff);
    glUniform1i(priv->uniform_src_2020_nv12, priv->frame_color_space == MNP_CSP_BT2020 ? 1 : 0);
    glUniform1i(priv->uniform_gamut_mode_nv12, priv->gamut_mode_enabled);
    glUniform1i(priv->uniform_tex_hy_nv12, 3);
    glUniform1i(priv->uniform_scale_2pass_nv12, 0);   // 由 H pass 成功后置 1
    }
    return draw_video;
}

static int render_setup_yuv420p_pass(GlRendererPriv* priv, float scale_x, float scale_y) {
    int draw_video = 1;
    // 【S3-a】三平面程序首次要画 CPU 帧时才编译链接（省掉 init 期 266ms；
    // 硬解 NV12/P010 片源根本不走这条分支）。失败则本帧不画视频层。
    if (gl_ensure_yuv420p_program(priv) < 0) draw_video = 0;
    glUseProgram(priv->shader_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->texture_y);
    glUniform1i(priv->uniform_y, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, priv->texture_u);
    glUniform1i(priv->uniform_u, 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, priv->texture_v);
    glUniform1i(priv->uniform_v, 2);
    // 【P2.2】矩阵 + 值域展开 + 位深对齐（yuv420p10le 低位数据 ×64；8-bit ×1.0）
    gl_apply_colorspace_to(priv,
                           priv->uniform_yuv2rgb,
                           priv->uniform_y_off, priv->uniform_y_scale,
                           priv->uniform_c_off, priv->uniform_c_scale,
                           priv->uniform_bit_scale,
                           priv->frame_is_10bit,
                           priv->frame_is_10bit ? 64.0f : 1.0f);
    // 【P2.5】亮度锐化（MNP_SHARP，0=关）+ lanczos 放大
    gl_apply_postprocess(priv, priv->uniform_y_texel, priv->uniform_sharpen);
    gl_apply_scale(priv, priv->uniform_scale_lanczos, priv->uniform_video_size,
                   priv->uniform_scale_ratio, scale_x, scale_y);
    // 【P2.2】HDR tone mapping
    gl_apply_tonemap(priv, priv->uniform_tonemap, priv->uniform_tonemap_peak,
                     priv->uniform_tm_curve);
    glUniform1i(priv->uniform_dither, priv->dither_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->chroma_cr_enabled &&
                           (priv->chroma_max_h <= 0 || oh <= priv->chroma_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_chroma_cr, eff);
    }
    glUniform1i(priv->uniform_deband, priv->deband_enabled);
    glUniform1i(priv->uniform_linear_light, priv->linear_light_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->scale_lanczos3_enabled &&
                           (priv->scale_max_h <= 0 || oh <= priv->scale_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_scale_lanczos3, eff);
    glUniform1i(priv->uniform_src_2020, priv->frame_color_space == MNP_CSP_BT2020 ? 1 : 0);
    glUniform1i(priv->uniform_gamut_mode, priv->gamut_mode_enabled);
    glUniform1i(priv->uniform_tex_hy, 3);
    glUniform1i(priv->uniform_scale_2pass, 0);   // 由 H pass 成功后置 1
    }
    return draw_video;
}

static void render_letterbox_vbo(GlRendererPriv* priv, int drawable_w, int drawable_h) {
    // 【关键修复】计算保持宽高比的顶点坐标（使用 drawable 大小）
    // 【P3.1】视图模式：0=适应(letterbox) 1=填充(裁剪溢出) 2=拉伸(忽略宽高比)
    float video_aspect = (float)priv->width / (float)priv->height;
    float window_aspect = (float)drawable_w / (float)drawable_h;

    float left, right, bottom, top;
    if (priv->view_mode == 2) {
        // 拉伸：铺满窗口，忽略宽高比
        left = -1.0f;
        right = 1.0f;
        bottom = -1.0f;
        top = 1.0f;
    } else if (priv->view_mode == 1) {
        // 填充：缩放覆盖整个窗口，溢出部分裁剪
        if (window_aspect > video_aspect) {
            // 窗口更宽：以宽度铺满，上下溢出
            float scale = window_aspect / video_aspect;
            left = -1.0f;
            right = 1.0f;
            bottom = -scale;
            top = scale;
        } else {
            // 窗口更高：以高度铺满，左右溢出
            float scale = video_aspect / window_aspect;
            left = -scale;
            right = scale;
            bottom = -1.0f;
            top = 1.0f;
        }
    } else {
        // 适应：保持宽高比，letterbox
        if (window_aspect > video_aspect) {
            // 窗口更宽，以高度为准，左右留黑边
            float scale = video_aspect / window_aspect;
            left = -scale;
            right = scale;
            bottom = -1.0f;
            top = 1.0f;
        } else {
            // 窗口更高，以宽度为准，上下留黑边
            float scale = window_aspect / video_aspect;
            left = -1.0f;
            right = 1.0f;
            bottom = -scale;
            top = scale;
        }
    }
    
    // 动态更新顶点缓冲区
    GLfloat vertices[] = {
        left, bottom,   // 左下
        right, bottom,  // 右下
        right, top,     // 右上
        left, top       // 左上
    };
    
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);
}

static void render_peak_est_probe(GlRendererPriv* priv, int two_plane) {
    // 【P1-2b】HDR 峰值估计：把视频 pass 缩到 64x36 再画一次（probe 分支只输出
    // 源 PQ 信号），同步读回 9KB 取 99.5 分位。只在 PQ 源 + 估计开启时做，45 帧一次。
    if (priv->peak_est_enabled && priv->frame_color_trc == MNP_TRC_PQ &&
        mnp_peak_est_due(&priv->peak_est) && gl_ensure_probe_fb(priv)) {
        GLint prev_fb = 0, prev_vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
        glGetIntegerv(GL_VIEWPORT, prev_vp);
        GLint u_probe = two_plane ? priv->uniform_probe_nv12 : priv->uniform_probe;
        unsigned char px[MNP_PEAK_EST_W * MNP_PEAK_EST_H * 4];
        GLfloat prev_cc[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, prev_cc);
        glBindFramebuffer(GL_FRAMEBUFFER, priv->probe_fbo_);
        glViewport(0, 0, MNP_PEAK_EST_W, MNP_PEAK_EST_H);
        // 非 16:9 内容时视频四边形盖不满 64x36（letterbox 条带不写），
        // 未初始化像素会进直方图 ⇒ 峰值虚高、整片被压暗。先清成黑（PQ 0）。
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform1i(u_probe, 1);
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        glUniform1i(u_probe, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, MNP_PEAK_EST_W, MNP_PEAK_EST_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        // 诊断：MNP_PEAK_EST_DUMP=1 把 probe 采样图落成 PPM（排查估计值异常用）
        static int dump_wanted = -1;
        if (dump_wanted < 0) {
            const char* e = mnp_env("MNP_PEAK_EST_DUMP");
            dump_wanted = (e && e[0] && e[0] != '0');
        }
        if (dump_wanted && priv->peak_est.updates == 0) {
            char path[256];
            const char* tmp = getenv("TEMP");
            if (!tmp || !*tmp) tmp = ".";
            snprintf(path, sizeof(path), "%s/mnp_peak_probe_gl.ppm", tmp);
            FILE* f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", MNP_PEAK_EST_W, MNP_PEAK_EST_H);
                for (int i = 0; i < MNP_PEAK_EST_W * MNP_PEAK_EST_H; ++i)
                    fwrite(px + i * 4, 1, 3, f);
                fclose(f);
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        glClearColor(prev_cc[0], prev_cc[1], prev_cc[2], prev_cc[3]);
        const int first = priv->peak_est.updates == 0;
        const int changed = mnp_peak_est_feed(&priv->peak_est, px,
                                              MNP_PEAK_EST_W * MNP_PEAK_EST_H);
        if (changed) {
            if (first) {
                printf("[GL] peak estimate %.0f nits (%.3f SDR-white units)\n",
                       priv->peak_est.peak_203 * 203.0f, priv->peak_est.peak_203);
            } else {
                GL_LOGI("[GL] peak estimate -> %.0f nits (%.3f)\n",
                        priv->peak_est.peak_203 * 203.0f, priv->peak_est.peak_203);
            }
        }
    }
}

static void render_blit_scaled(GlRendererPriv* priv, int drawable_w, int drawable_h) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, drawable_w, drawable_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    // 【S3-b】blit 程序首次用到时才编译；编译不了就关掉降分辨率，
    // 下一帧起视频直接画到默认 FB（本帧丢一帧黑，属可自愈的降级）
    if (gl_ensure_blit_program(priv) < 0) {
        priv->render_scale_ = 0;
    } else {
        glBindVertexArray(priv->blit_vao_);
        glUseProgram(priv->shader_blit_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, priv->fbo_tex_);
        glUniform1i(priv->uniform_blit_tex_, 0);
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    }
}

static void render_check_gl_fault(GlRendererPriv* priv, int render_count) {
    // 检查 OpenGL 错误
    GLenum err = glGetError();
    // 【修改275】上下文丢失：驱动重置/强制重建后 GL 调用可能全部静默无效（黑屏无日志）。
    // 与 D3D11 的 Present 故障共用同一条出口：置故障，由管线停止并明确报错。
    if (err == GL_CONTEXT_LOST) {
        snprintf(priv->fault, sizeof(priv->fault), "GL_CONTEXT_LOST");
        priv->device_lost = 1;
        fprintf(stderr, "[ERROR] GL context lost\n");
    } else if (err != GL_NO_ERROR && render_count <= 5) {
        fprintf(stderr, "[GL] OpenGL error after render: 0x%x\n", err);
    }
    // 【修改275】测试钩子：第 10 次 render 伪造上下文丢失（不需要真重置驱动）。
    static int fake_lost = -1;
    if (fake_lost < 0) {
        const char* s = mnp_env("MNP_FAKE_GL_LOST");
        fake_lost = (s && s[0] && s[0] != '0') ? 1 : 0;
    }
    static int fake_n = 0;
    if (fake_lost && ++fake_n == 10) {
        snprintf(priv->fault, sizeof(priv->fault), "fake GL context lost (test only)");
        priv->device_lost = 1;
        fprintf(stderr, "[ERROR] fake GL context lost (test only)\n");
    }
}

static void gl_render(void* ctx, int x, int y, int w, int h) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

    static int render_ticked = 0;
    if (!render_ticked) {
        render_ticked = 1;
        mnp_startup_c_tick("gl_first_render");
    }

    // 【修复 2：暂停时不清屏，解决闪烁问题】
    // 注意：这个函数只在有新帧数据时调用，暂停时不会调用
    // 所以这里的 glClear 只在新帧渲染时执行，不会导致暂停闪烁

    static int render_count = 0;
    if (render_count < 3) {
        GL_LOGI("[GL] Rendering frame %d: viewport=(%d,%d,%d,%d), video=%dx%d\n",
               render_count + 1, x, y, w, h, priv->width, priv->height);
    }
    render_count++;

    // 【关键修复】获取实际的 drawable 大小（考虑 DPI 缩放）
    // 【蓝图 K 项】经宿主包查询（窗口系统负责 DPI）
    int drawable_w = w, drawable_h = h;
    if (priv->host.get_drawable_size && priv->host.impl) {
        priv->host.get_drawable_size(priv->host.impl, &drawable_w, &drawable_h);
    }

    // 【P4.1】降分辨率路径：视频 pass 渲染到半分辨率 FBO（同宽高比，
    // letterbox 顶点坐标不变），随后 blit 回默认 FB。字幕/OSD/进度由
    // 调用方在默认 FB 上绘制，不受影响。
    int target_w = drawable_w, target_h = drawable_h;
    GLuint target_fb = 0;
    if (priv->render_scale_ >= 2 &&
        gl_ensure_fbo(priv, drawable_w / priv->render_scale_,
                      drawable_h / priv->render_scale_)) {
        target_fb = priv->fbo_;
        target_w = priv->fbo_w_;
        target_h = priv->fbo_h_;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    // 设置视口为实际的 drawable 大小
    glViewport(0, 0, target_w, target_h);

    // 【修改392】显示区→缩放比计算迁至 render_compute_scale（lanczos 判据供 uniform 用）。
    float scale_x = 1.0f, scale_y = 1.0f;
    render_compute_scale(priv, drawable_w, drawable_h, &scale_x, &scale_y);

    // 【修复 2：暂停时不清屏，解决闪烁问题】
    if (!priv->paused) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    
    // 【关键修复】使用 VAO 和着色器（现代 OpenGL 标准方法）
    glBindVertexArray(priv->vao);

    // 【按格式分支】NV12/P010 双平面 / YUV420P 三平面
    // 【蓝图 P 项】Windows D3D11VA interop：D3D 侧拆出的 Y/UV 两张映射纹理
    // 与 CPU 上传路径**共用同一个双平面程序**，仅纹理来源不同（已由
    // gl_interop_present 注册并锁定）。planar 格式无法直接注册（WGL interop
    // 只映射亮度面），故不再有单纹理 interop 变体。
    GLuint plane_y = priv->texture_y;
    GLuint plane_uv = priv->texture_uv;
    int two_plane = priv->frame_is_nv12;
    int ten_bit = priv->frame_is_10bit;
    int uv_swap = priv->uv_swap;
    int draw_video = 1;   // 三平面程序惰性编译失败时置 0（本帧只留清屏黑底）
#ifdef _WIN32
    if (priv->frame_is_interop && priv->interop_tex_y && priv->interop_tex_uv) {
        plane_y = priv->interop_tex_y;
        plane_uv = priv->interop_tex_uv;
        two_plane = 1;
        ten_bit = priv->frame_is_interop_10bit;
        uv_swap = 0;   // D3D11VA 色度恒 NV12 序（U 在前）
    }
#endif
    if (two_plane) {
        // 【修改392】双平面 uniform 绑定段迁至 render_setup_nv12_pass（返回 0=程序未就绪，本帧不画视频层）。
        draw_video = render_setup_nv12_pass(priv, plane_y, plane_uv, uv_swap,
                                            ten_bit, scale_x, scale_y);
    } else {
        // 【修改392】三平面 uniform 绑定段迁至 render_setup_yuv420p_pass（同上）。
        draw_video = render_setup_yuv420p_pass(priv, scale_x, scale_y);
    }

    // 【修改392】视图模式顶点计算 + VBO 更新迁至 render_letterbox_vbo。
    render_letterbox_vbo(priv, drawable_w, drawable_h);

    // 绘制全屏四边形（4个顶点）
    // 【W-⑫-b 诊断】MNP_FILL_BURN=N：把视频 pass 的**同等代价**重复 N-1 遍，造出
    // "填充主导"。本机 drawable 最大 1728x972、又没有 4K 面板，用不到硬件也能把
    // "每像素单价"抬上去（≈慢 N 倍的 GPU）；`render_scale=2` 时重复遍跑在 1/4 像素的
    // 离屏 FBO 上 ⇒ 贵的 pass 总量真的缩到 1/4，可证 P4.1 的"有效"分支可达
    //（即自证闭环不是变相禁用）。
    // 为什么必须画到**离屏 FBO**而不是直接重复 N 遍：实测重复写可见目标会改画面
    //（视频四边形在残留 GL_BLEND 状态下参与混合，叠 N 次不幂等，295 个像素不同），
    // 画面不可信的性能数字没有意义；而只关颜色写入的重复遍在这条栈上**一点都不花钱**
    //（b=48 与 b=1 整圈都是 22.7ms ⇒ 被烧掉的确实"是写"，不是着色器 ALU）。
    // ⚠ 边界：它不放大 present / 放大写出那两趟，真 4K 面板会把三者一起放大
    // ⇒ 本 knob 回答"贵的 pass 是否随 render_scale 一起缩"，不回答"半分辨率能不能救 present"。
    static int burn = -1;
    if (burn < 0) {
        const char* e = mnp_env("MNP_FILL_BURN");
        int n = (e && atoi(e) > 1) ? atoi(e) : 1;
        burn = (n > 64) ? 64 : n;
        if (burn > 1) {
            fprintf(stderr, "[GL] MNP_FILL_BURN=%d：视频 pass 重复绘制到离屏 FBO"
                            "（纯诊断，不碰可见画面）\n", burn);
        }
    }
    if (draw_video) {
        // 【修改392】HDR 峰值估计 probe 段（含启用判定）迁至 render_peak_est_probe。
        render_peak_est_probe(priv, two_plane);

        const int dq = video_pass_query_begin(priv);   // 【R2】GPU 计时起点
    // 【P1-1/修改370】两遍可分离 scaler：先把水平方向重采样到中间层（目标宽 × 源高），
    // 主 pass 只做垂直 6 taps。仅放大、且输出高度在 MNP_SCALE_MAXH 内时启用（opt-in）。
    // 中间层宽度 = **视频显示宽度**（不是整个 drawable）：否则主 pass 按 uv.x 采样时
    // 落在两个中间层 texel 之间，会多一次分数列插值（实测色度边缘能量 -5%）。
    int h_w_px = target_w;
    if (priv->view_mode == 0) {
        const float va = (priv->height > 0) ? (float)priv->width / (float)priv->height : 1.0f;
        const float wa = (target_h > 0) ? (float)target_w / (float)target_h : 1.0f;
        if (wa > va) h_w_px = (int)((float)target_h * va + 0.5f);
    }
    if (h_w_px < 16) h_w_px = 16;
    if (draw_video && priv->scale_2pass_enabled && scale_x >= 1.0f && scale_y >= 1.0f &&
        (priv->scale_max_h <= 0 || drawable_h <= priv->scale_max_h) &&
        gl_ensure_hscale(priv, h_w_px, priv->height)) {
        GLint prev_fb = 0, prev_vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
        glGetIntegerv(GL_VIEWPORT, prev_vp);
        glBindFramebuffer(GL_FRAMEBUFFER, priv->h_fbo_);
        glViewport(0, 0, priv->h_w_, priv->h_h_);
        glUseProgram(priv->hscale_prog_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, plane_y);
        glUniform1i(priv->h_uniform_tex_, 0);
        glUniform1i(priv->h_uniform_tex_u_, 1);
        glUniform1i(priv->h_uniform_tex_v_, 2);
        glUniform1i(priv->h_uniform_tex_uv_, 1);
        glUniform1i(priv->h_uniform_two_plane_, two_plane ? 1 : 0);
        glUniform1f(priv->h_uniform_bit_scale_, two_plane ? 1.0f : (ten_bit ? 64.0f : 1.0f));
        glUniform2f(priv->h_uniform_video_size_, (float)(priv->width > 0 ? priv->width : 1),
                    (float)(priv->height > 0 ? priv->height : 1));
        glBindVertexArray(priv->hscale_vao_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        glBindVertexArray(priv->vao);
        glUseProgram(two_plane ? priv->shader_program_nv12 : priv->shader_program);
        {
            GLint u2 = two_plane ? priv->uniform_scale_2pass_nv12 : priv->uniform_scale_2pass;
            GLint ut = two_plane ? priv->uniform_tex_hy_nv12 : priv->uniform_tex_hy;
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, priv->h_tex_);
            glUniform1i(ut, 3);
            glUniform1i(u2, 1);
        }
    }

        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        if (burn > 1 && gl_ensure_burn_fb(priv, target_w, target_h)) {
            GLint prev_fb = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
            glBindFramebuffer(GL_FRAMEBUFFER, priv->burn_fb_);
            glViewport(0, 0, priv->burn_w_, priv->burn_h_);
            for (int i = 1; i < burn; i++) glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
            glViewport(0, 0, target_w, target_h);
            glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        }
        if (dq) video_pass_query_end(priv);            // 【#61】只有关了才 End
        video_pass_query_collect(priv);                // 每帧都试回收（与 dq 无关）
    }

#ifdef _WIN32
    // 【蓝图 P 项】interop 帧绘制完成 → 解锁 keyed mutex（释放给下一帧 D3D 写入）
    if (priv->frame_is_interop) {
        gl_interop_after_render(priv);
    }
#endif

    // 【P4.1】降分辨率 blit：FBO → 默认帧缓冲（段迁至 render_blit_scaled，注释随段走）。
    if (target_fb) {
        render_blit_scaled(priv, drawable_w, drawable_h);
    }

    glBindVertexArray(0);
    glUseProgram(0);

    // 【启动分段计时】首帧 gl_render 主体（含字幕/OSD/进度条合成，不含 swap）
    static int render_done_ticked = 0;
    if (!render_done_ticked) {
        render_done_ticked = 1;
        mnp_startup_c_tick("gl_first_render_done");
    }
    // 【修改392】上下文丢失/错误检查与测试钩子迁至 render_check_gl_fault。
    render_check_gl_fault(priv, render_count);
}

// 【渲染字幕】
// 【#72 诊断】MNP_SUB_DEBUG=N：每 N 个"有字幕的渲染帧"打一行现场，并在那一帧上把
// 第一块碎片覆盖的视口矩形**画前/画后各回读一次**，直接回答"这一趟改了几像素"。
// 为什么非要新加一条而不能沿用下面那些 call_count<5 的打印：drawSubtitles 只在链
// 非空时才被调（renderer.cpp 对 NULL 直接 return false），所以"前 5 次"恰好落在
// **第一段字幕的头 5 帧**（本夹具 2.40s 起），而门禁取的是 pts≈2.62 那一帧——用它
// 推断那一帧等于猜（修改173 已经在同类"一次性打印当稳态证据"上栽过一次）。
// 默认关：不 pollute 既有门禁的日志判据，也不给每帧加 glReadPixels。
static int subDebugCadence(void) {
    static int cadence = -1;
    if (cadence < 0) {
        const char* e = mnp_env("MNP_SUB_DEBUG");
        cadence = (e && atoi(e) > 0) ? atoi(e) : 0;
    }
    return cadence;
}

// 把碎片框换算成视口像素矩形：逐式复用字幕 pass 自己的那四个 NDC 公式，
// 这样"回读的区域"就是"绘制覆盖的区域"，不是另一个近似。返回 0=算不出来。
static int subQuadRect(GlRendererPriv* priv, const ASS_Image* img,
                       int* rx, int* ry, int* rw, int* rh) {
    GLint vp[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] <= 0 || vp[3] <= 0 || priv->width <= 0 || priv->height <= 0) return 0;
    const float l = (2.0f * img->dst_x) / priv->width - 1.0f;
    const float r = (2.0f * (img->dst_x + img->w)) / priv->width - 1.0f;
    const float b = 1.0f - (2.0f * (img->dst_y + img->h)) / priv->height;
    const float t = 1.0f - (2.0f * img->dst_y) / priv->height;
    int x0 = vp[0] + (int)(((l + 1.0f) * 0.5f) * (float)vp[2]);
    int x1 = vp[0] + (int)(((r + 1.0f) * 0.5f) * (float)vp[2]);
    int y0 = vp[1] + (int)(((b + 1.0f) * 0.5f) * (float)vp[3]);
    int y1 = vp[1] + (int)(((t + 1.0f) * 0.5f) * (float)vp[3]);
    if (x0 < vp[0]) x0 = vp[0];
    if (y0 < vp[1]) y0 = vp[1];
    if (x1 > vp[0] + vp[2]) x1 = vp[0] + vp[2];
    if (y1 > vp[1] + vp[3]) y1 = vp[1] + vp[3];
    *rx = x0; *ry = y0; *rw = x1 - x0; *rh = y1 - y0;
    return (*rw > 0 && *rh > 0 && (long)(*rw) * (*rh) <= 400000L);
}

static void subRectRead(int x, int y, int w, int h, unsigned char* buf) {
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, w, h, GL_RGB, GL_UNSIGNED_BYTE, buf);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
}

// ──【修改392】gl_render_subtitles 拆出的两段（只搬不改：代码逐字迁移 + 反缩进）──

// 字幕 pass 开场段：混合/VAO/program 切换 + 状态自证（原主函数 3719-3740 原样）
static void sub_begin_pass(GlRendererPriv* priv, int call_count) {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);

    // 【关键修复】先绑定VAO，再切换shader
    glBindVertexArray(priv->vao);
    glUseProgram(priv->subtitle_shader_program);

    // 检查OpenGL状态
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        printf("[Subtitle] ERROR before drawing: 0x%X\n", err);
    }

    // 【验证】确认shader program已绑定
    if (call_count < 5) {
        GLint current_program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current_program);
        printf("[Subtitle] Current program ID=%u (expected %u)\n",
               current_program, priv->subtitle_shader_program);
    }
}

// 单碎片上传+绘制体（原循环体原样，反缩进一级）。返回 1=本碎片已画。
// err 在段内两处使用（上传后/绘制后）：原实现复用主函数变量，搬出后为本
// 函数局部量——GL 调用序列与打印内容一字不变。drawn_count++ 从"draw 之后、
// 绘制错误检查之前"移到调用方累加返回值，该计数仅用于末尾的调试打印，
// 取值不变。
static int sub_draw_fragment(GlRendererPriv* priv, ASS_Image* img,
                             int img_index, int call_count) {
    // 【Step 2: 接收数据】上传当前碎片到独立纹理
    glActiveTexture(GL_TEXTURE0);

    // 使用独立纹理（每个 img 碎片一个纹理）
    GLuint current_tex = priv->subtitle_textures[img_index % priv->max_subtitle_textures];
    glBindTexture(GL_TEXTURE_2D, current_tex);

    // 【关键修复】设置正确的stride/pitch
    // libass bitmap的stride可能大于width（有padding）
    glPixelStorei(GL_UNPACK_ROW_LENGTH, img->stride);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // 先分配纹理内存
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, img->w, img->h, 0,
                GL_RED, GL_UNSIGNED_BYTE, NULL);

    // 上传数据（OpenGL会自动使用stride信息）
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img->w, img->h,
                   GL_RED, GL_UNSIGNED_BYTE, img->bitmap);

    // 重置unpack参数
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    // 检查纹理上传是否成功
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        printf("[Subtitle] ERROR uploading texture[%d]: 0x%X\n", img_index, err);
    }

    // 【验证】检查bitmap内容
    if (call_count < 10 && img_index == 0) {
        unsigned char* bitmap_data = (unsigned char*)img->bitmap;
        int sample_size = (img->w * img->h < 20) ? (img->w * img->h) : 20;
        printf("[Subtitle] Bitmap data sample (first %d pixels of %dx%d=%d): ",
               sample_size, img->w, img->h, img->w * img->h);
        for (int i = 0; i < sample_size; i++) {
            printf("%d ", bitmap_data[i]);
        }
        printf("\n");

        // 统计非零像素数量
        int non_zero_count = 0;
        int max_value = 0;
        int min_nonzero = 255;
        for (int i = 0; i < img->w * img->h; i++) {
            if (bitmap_data[i] > 0) {
                non_zero_count++;
                if (bitmap_data[i] > max_value) max_value = bitmap_data[i];
                if (bitmap_data[i] < min_nonzero) min_nonzero = bitmap_data[i];
            }
        }
        printf("[Subtitle] Non-zero pixels: %d / %d (%.1f%%), max=%d, min_nonzero=%d\n",
               non_zero_count, img->w * img->h,
               100.0f * non_zero_count / (img->w * img->h),
               max_value, min_nonzero);

        // 检查stride
        printf("[Subtitle] stride=%d, w=%d, h=%d, stride-w=%d\n",
               img->stride, img->w, img->h, img->stride - img->w);
    }

    // 【修复：使用 img->color 的正确解析】
    // libass color 格式：0xAABBGGRR (小端序系统)
    // 但实际上在 x86 上是 0xAARRGGBB
    unsigned char r = (img->color >> 24) & 0xFF;
    unsigned char g = (img->color >> 16) & 0xFF;
    unsigned char b = (img->color >> 8) & 0xFF;
    unsigned char a = img->color & 0xFF;

    float red = r / 255.0f;
    float green = g / 255.0f;
    float blue = b / 255.0f;
    float color_alpha = 1.0f;  // 颜色alpha始终为1，透明度由texture bitmap控制

    glUniform1i(priv->subtitle_uniform_text_texture, 0);
    glUniform4f(priv->subtitle_uniform_text_color, red, green, blue, color_alpha);

    if (call_count < 5 && img_index < 3) {
        printf("[Subtitle] img[%d]: color=0x%08X -> RGB=(%.2f,%.2f,%.2f), A=%.2f\n",
               img_index, img->color, red, green, blue, color_alpha);
    }

    // 计算当前碎片的归一化坐标
    float left = (2.0f * img->dst_x) / priv->width - 1.0f;
    float right = (2.0f * (img->dst_x + img->w)) / priv->width - 1.0f;
    float top = 1.0f - (2.0f * img->dst_y) / priv->height;
    float bottom = 1.0f - (2.0f * (img->dst_y + img->h)) / priv->height;

    if (call_count < 5 && img_index < 3) {
        printf("[Subtitle] img[%d]: pos=(%d,%d), size=%dx%d, NDC=(%.3f,%.3f)-(%.3f,%.3f)\n",
               img_index, img->dst_x, img->dst_y, img->w, img->h,
               left, bottom, right, top);
    }

    // 绘制四边形
    GLfloat vertices[] = {
        left, bottom,
        right, bottom,
        right, top,
        left, top
    };

    GLfloat texcoords[] = {
        0.0f, 1.0f,
        1.0f, 1.0f,
        1.0f, 0.0f,
        0.0f, 0.0f
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    glBindVertexArray(priv->vao);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

    // 检查绘制是否成功
    err = glGetError();
    if (err != GL_NO_ERROR) {
        printf("[Subtitle] ERROR drawing image[%d]: 0x%X\n", img_index, err);
    }
    return 1;
}

// 【渲染字幕】
void gl_render_subtitles(void* ctx, void* ass_image_list) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    ASS_Image* img_list = (ASS_Image*)ass_image_list;
    
    static int call_count = 0;
    
    // 【检查数据】
    if (!img_list || !priv->subtitle_textures) {
        if (call_count < 5) {
            printf("[Subtitle] No subtitles or texture array not created: img_list=%p, textures=%p\n",
                   img_list, (void*)priv->subtitle_textures);
        }
        if (subDebugCadence() > 0 && call_count % subDebugCadence() == 0) {
            printf("[Subtitle] call=%d EARLY-RETURN img_list=%p textures=%p（这一帧字幕没画）\n",
                   call_count, img_list, (void*)priv->subtitle_textures);
            fflush(stdout);
        }
        call_count++;
        return;
    }
    
    if (call_count < 5) {
        printf("[Subtitle] ========== FRAME %d ==========\n", call_count);
        printf("[Subtitle] img_list chain: ");
        int chain_len = 0;
        for (ASS_Image* tmp = img_list; tmp; tmp = tmp->next) {
            chain_len++;
            if (chain_len <= 10) {
                printf("%dx%d@(%d,%d)[color=0x%08X] ",
                       tmp->w, tmp->h, tmp->dst_x, tmp->dst_y, tmp->color);
            }
        }
        printf("(total %d images)\n", chain_len);
    }
    
    // 【关键修复】在绘制前清除所有纹理，避免旧数据残留
    for (int i = 0; i < priv->max_subtitle_textures; i++) {
        glBindTexture(GL_TEXTURE_2D, priv->subtitle_textures[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
    }
    
    // 【Step 3: 搬运数据】遍历 ASS_Image 链表，每个碎片单独上传和绘制
    int img_index = 0;
    int drawn_count = 0;
    
    // 【修复：在所有图层绘制前开启混合模式和绑定着色器】
    // 【修改392】开场段（混合/VAO/program/状态自证）整体迁至 sub_begin_pass。
    sub_begin_pass(priv, call_count);

    // 【#72 诊断】画前回读第一块碎片覆盖的那块矩形（碎片框与绘制公式同源，见 subQuadRect）
    const int dbg = subDebugCadence();
    const int dbg_hit = (dbg > 0) && (call_count % dbg == 0);
    int rx = 0, ry = 0, rw = 0, rh = 0;
    unsigned char* before = NULL;
    unsigned char* after = NULL;
    if (dbg_hit) {
        for (ASS_Image* t = img_list; t; t = t->next) {
            if (t->w > 0 && t->h > 0 && t->bitmap && subQuadRect(priv, t, &rx, &ry, &rw, &rh)) {
                before = (unsigned char*)malloc((size_t)rw * rh * 3);
                after = (unsigned char*)malloc((size_t)rw * rh * 3);
                if (before && after) {
                    subRectRead(rx, ry, rw, rh, before);
                } else {
                    // 分配失败就整趟放弃（不是"少读一半"）：两个指针都要清空，
                    // 否则末尾那对 free 会把已经释放的那个再 free 一次
                    free(before); free(after);
                    before = NULL; after = NULL;
                }
                break;
            }
        }
    }
    
    for (ASS_Image* img = img_list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap) {
            img_index++;
            continue;
        }
        
        // 【修改392】单碎片上传+绘制体整体迁至 sub_draw_fragment（返回 1=已画）。
        drawn_count += sub_draw_fragment(priv, img, img_index, call_count);
        img_index++;
    }
    
    if (call_count < 5) {
        printf("[Subtitle] Drawn %d images out of %d\n", drawn_count, img_index);
    }

    // 【#72 诊断】画后同一矩形再回读一次 ⇒ "这一趟改了几像素"是打印出来的事实，
    // 不是从两次取帧的差值里反推的。changed=0 而 drawn>0 ⇒ 这趟在 GL 管线里就是空转；
    // changed>0 而门禁量不到 ⇒ 问题在回读/取帧那一侧，不在字幕 pass。
    if (dbg_hit && before && after) {
        subRectRead(rx, ry, rw, rh, after);
        int changed = 0, max_delta = 0;
        for (long i = 0; i < (long)rw * rh * 3; i++) {
            int d = (int)before[i] - (int)after[i];
            if (d < 0) d = -d;
            if (d) changed++;
            if (d > max_delta) max_delta = d;
        }
        GLint vp[4] = {0,0,0,0}, sb[4] = {0,0,0,0};
        GLint fb = 0, scis = 0, depth = 0, blend = 0, prog = 0, cull = 0;
        glGetIntegerv(GL_VIEWPORT, vp);
        glGetIntegerv(GL_SCISSOR_BOX, sb);
        glGetIntegerv(GL_SCISSOR_TEST, &scis);
        glGetIntegerv(GL_DEPTH_TEST, &depth);
        glGetIntegerv(GL_BLEND, &blend);
        glGetIntegerv(GL_CULL_FACE, &cull);
        glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
        const GLenum e2 = glGetError();
        printf("[Subtitle] call=%d priv=%dx%d fb=%d prog=%d vp=%d,%d,%d,%d scissor_test=%d "
               "scissor=%d,%d,%d,%d depth_test=%d blend=%d cull=%d imgs=%d drawn=%d "
               "rect=%d,%d,%d,%d changed=%d/%d maxdelta=%d err=0x%X\n",
               call_count, priv->width, priv->height, fb, prog,
               vp[0], vp[1], vp[2], vp[3], scis, sb[0], sb[1], sb[2], sb[3],
               depth, blend, cull, img_index, drawn_count, rx, ry, rw, rh,
               changed, rw * rh * 3, max_delta, e2);
        fflush(stdout);
    }
    free(before);
    free(after);

    // 绘制完成后恢复状态
    glBindVertexArray(0);
    glDisable(GL_BLEND);
    if (priv->shader_program) glUseProgram(priv->shader_program);  // 【S3-a】未编译时不绑
    
    call_count++;
}

// ──【修改392】gl_render_osd 拆出的三段（只搬不改：代码逐字迁移，static 调试
// 计数器随各自代码块走；gl_render_osd 的 osd_call_count 以值传入仅作打印门槛）──

// 纹理段：创建/重分配/上传（【性能对打】脏区跳过、【修改347】尺寸跟随均原样）
static void osd_upload_texture(GlRendererPriv* priv, const unsigned char* osd_bitmap_data,
                               int bitmap_width, int bitmap_height,
                               int video_width, int video_height, int call_count) {
    if (priv->osd_tex_ == 0) {
        glGenTextures(1, &priv->osd_tex_);
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);

        // 设置纹理参数（与字幕一致）
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        // 预分配纹理内存（RGBA8格式，直接存储颜色）
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                    GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->osd_tex_w_ = bitmap_width;
        priv->osd_tex_h_ = bitmap_height;
        priv->osd_upload_dirty_ = 1;

        if (call_count <= 3 && mnp_log_debug_c()) {
            printf("[OSD] Created texture ID=%u, size=%dx%d\n", priv->osd_tex_, bitmap_width, bitmap_height);
        }
    } else if (priv->osd_tex_w_ != bitmap_width || priv->osd_tex_h_ != bitmap_height) {
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->osd_tex_w_ = bitmap_width;
        priv->osd_tex_h_ = bitmap_height;
        priv->osd_upload_dirty_ = 1;
        GL_LOGI("[OSD] resize texture -> %dx%d (video %dx%d)\n",
                bitmap_width, bitmap_height, video_width, video_height);
    } else {
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);
    }
    if (priv->osd_upload_dirty_) {
        // 【关键】直接上传RGBA位图数据到GPU（不许经过SDL）
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);  // RGBA需要4字节对齐
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap_width, bitmap_height,
                       GL_RGBA, GL_UNSIGNED_BYTE, osd_bitmap_data);
        priv->osd_upload_dirty_ = 0;
    }
    mnp_startup_c_tick("osd_gl_upload");    // 【启动分段计时】纹理上传后
}

// VBO 段：顶点/纹理坐标更新（翻转坐标注释与调试打印随代码块迁移）
static void osd_update_vbo(GlRendererPriv* priv, float left, float right,
                            float bottom, float top) {
    glBindVertexArray(priv->vao);

    GLfloat vertices[] = {
        left, bottom,   // 左下
        right, bottom,  // 右下
        right, top,     // 右上
        left, top       // 左上
    };

    // 【关键修复】OSD也需要更新纹理坐标
    // FreeType位图y=0在顶部，上传到OpenGL纹理后，纹理y=0存储的是位图y=0（顶部）
    // VAO初始化的纹理坐标是翻转的：左下(0,1)对应纹理顶部
    // 所以OSD也使用相同的翻转纹理坐标，这样顶点"左下"就能采样到位图顶部
    GLfloat texcoords[] = {
        0.0f, 1.0f,  // 左下 - 对应纹理顶部（位图y=0）
        1.0f, 1.0f,  // 右下 - 对应纹理顶部（位图y=0）
        1.0f, 0.0f,  // 右上 - 对应纹理底部（位图y=max）
        0.0f, 0.0f   // 左上 - 对应纹理底部（位图y=max）
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    // 【调试】验证顶点数据
    static int debug_vertex_count = 0;
    if (debug_vertex_count < 3 && mnp_log_debug_c()) {
        printf("[OSD] Vertices: (%.2f,%.2f) (%.2f,%.2f) (%.2f,%.2f) (%.2f,%.2f)\n",
               vertices[0], vertices[1], vertices[2], vertices[3],
               vertices[4], vertices[5], vertices[6], vertices[7]);
    }
    debug_vertex_count++;
}

// 绘制尾段：混合/绑纹理/uniform/绘制/恢复状态（调试计数器随块迁移）
static void osd_draw_quad(GlRendererPriv* priv, float left, float bottom,
                          float right, float top, int call_count) {
    // 【启用混合】
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // 7. 【绑定纹理】激活纹理单元0
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);

    // 8. 【设置uniform】
    glUniform1i(priv->osd_uniform_texture, 0);

    // 【调试】检查OpenGL错误
    GLenum err = glGetError();
    static int debug_error_count = 0;
    if (debug_error_count < 5 && err != GL_NO_ERROR) {
        printf("[OSD] Before draw: 0x%X\n", err);
    }
    debug_error_count++;

    // 【调试】验证纹理绑定
    GLint bound_tex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound_tex);
    static int debug_tex_count = 0;
    if (debug_tex_count < 3 && mnp_log_debug_c()) {
        printf("[OSD] Bound texture ID=%u (expected %u), uniform=%d\n",
               bound_tex, priv->osd_tex_, priv->osd_uniform_texture);
    }
    debug_tex_count++;

    if (call_count <= 3 && mnp_log_debug_c()) {
        printf("[OSD] Drawing at NDC (%.2f,%.2f)-(%.2f,%.2f)\n",
               left, bottom, right, top);
    }

    // 9. 【绘制】
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    mnp_startup_c_tick("osd_gl_draw");      // 【启动分段计时】首次驱动管线编译后

    // 10. 【清理状态】恢复OpenGL状态
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
}

// 【OpenGL OSD】绘制顶部状态栏（完全复用字幕渲染通路）
// 【死命令】不许碰SDL渲染器，直接接收RGBA位图数据
void gl_render_osd(void* ctx, unsigned char* osd_bitmap_data, int bitmap_width, int bitmap_height, int video_width, int video_height) {
    // 定义状态栏高度（与 subtitle_renderer.h 保持一致）
    
    static int entry_count = 0;
    if (entry_count < 5 && mnp_log_debug_c()) {
        printf("[OSD] Function called! bitmap=%p, size=%dx%d, video=%dx%d\n",
               osd_bitmap_data, bitmap_width, bitmap_height, video_width, video_height);
    }
    entry_count++;
    
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    
    // 【S3-a】存活判据改用 OSD 程序本身：三平面程序已惰性编译，硬解片源下
    // priv->shader_program 可能永远是 0，用它当门会把 OSD 整个关掉
    if (!osd_bitmap_data || !priv->osd_shader_program || bitmap_width <= 0 || bitmap_height <= 0) {
        if (entry_count <= 5 && mnp_log_debug_c()) {
            printf("[OSD] Early return: bitmap=%p, shader=%d, w=%d, h=%d\n",
                   osd_bitmap_data, priv ? priv->osd_shader_program : 0, bitmap_width, bitmap_height);
        }
        return;
    }
    
    static int osd_call_count = 0;
    if (osd_call_count < 5 && mnp_log_debug_c()) {
        printf("[OSD] Rendering OSD bitmap: %dx%d -> video %dx%d\n", 
               bitmap_width, bitmap_height, video_width, video_height);
    }
    osd_call_count++;
    
    // 1. 【关键修复】先切换到OSD shader，再绑定VAO
    glUseProgram(priv->osd_shader_program);
    glBindVertexArray(priv->vao);
    mnp_startup_c_tick("osd_gl_program");   // 【启动分段计时】program 切换后
    
    static int debug_vao_count = 0;
    if (debug_vao_count < 3 && mnp_log_debug_c()) {
        GLint current_prog = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current_prog);
        GLint bound_vao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound_vao);
        printf("[OSD] VAO=%u, Program=%u, Expected VAO=%u\n",
               bound_vao, current_prog, priv->vao);
    }
    debug_vao_count++;
    
    // 2. 【上传纹理】创建或更新OSD纹理
    // 【性能对打 2026-10-17】脏区跳过：位图内容未变时跳过 TexSubImage2D
    // （190KB/帧的上传在共享内存 d3d12 路径上并不便宜），仅重新绘制已有纹理
    // 【修改347】纹理尺寸必须跟着位图走：窗口缩放/最大化后 OSD 位图宽度变了，
    // 旧实现只在**首次** glTexImage2D 分配尺寸，之后即使上传脏也只调
    // glTexSubImage2D(新宽,新高) ⇒ 越界被 GL 拒绝，纹理仍是旧尺寸；
    // 而四边形按新位图宽度算 ⇒ 只能画出旧宽那一条（用户实测"OSD 只显示一点、
    // 右边没铺满，最大化最明显"）。尺寸变化时重新分配纹理。
    // 【修改392】纹理段（创建/重分配/上传 + 脏区跳过）整体迁至 osd_upload_texture。
    osd_upload_texture(priv, osd_bitmap_data, bitmap_width, bitmap_height,
                       video_width, video_height, osd_call_count);
    
    if (osd_call_count <= 3 && mnp_log_debug_c()) {
        printf("[OSD] Uploaded RGBA data: first pixel=(%d,%d,%d,%d)\n",
               osd_bitmap_data[0], osd_bitmap_data[1], 
               osd_bitmap_data[2], osd_bitmap_data[3]);
        
        // 【调试】检查位图数据的分布
        int top_row_pixels = 0;
        int bottom_row_pixels = 0;
        for (int x = 0; x < bitmap_width; x++) {
            if (osd_bitmap_data[x * 4 + 3] > 0) top_row_pixels++;
            int idx = ((bitmap_height - 1) * bitmap_width + x) * 4;
            if (osd_bitmap_data[idx + 3] > 0) bottom_row_pixels++;
        }
        printf("[OSD] Top row non-zero pixels: %d, Bottom row: %d\n", 
               top_row_pixels, bottom_row_pixels);
    }
    
    // 3. 【顶点位置】计算顶部Quad坐标
    // 【统一缩放 2026-10-18】状态栏显示高度 = **位图实际高度 / 视频高度**。
    // 原用固定 STATUS_BAR_HEIGHT(60)：360p 窗口下恰为 1/6 观感正常，
    // 4K（video_height=2160）下 60/2160=1/36 → 状态栏细成一条线，
    // 与 subtitle_renderer 侧的动态位图高度（video_height/6）也不匹配。
    // 位图高度由上游按 video_height/6 动态生成，此处直接跟随即可，
    // 任意分辨率下状态栏/字号占屏幕比例恒定。
    float bar_ndc_h = 2.0f * ((float)bitmap_height / (float)video_height);
    
    // 【关键修复】OSD 位图是**整窗宽**的状态栏条：宽度就按整窗铺满。
    // 【修改347】旧实现用 bitmap_width/video_width 算 NDC，一旦位图比窗口窄
    // （换尺寸那一帧还是旧位图），上屏就只剩左边一条、右边不铺——用户实测
    // "OSD 只显示一点、没铺满，最大化最明显"。D3D11 侧本来就是按窗口缩放，
    // 这里改成同口径：宽=整窗，高=位图高/窗口高；内容再旧也只是拉伸一帧，
    // 不会再截断。真正的重合成由 subtitle_renderer 的 size_changed 保证。
    float ndc_width = 2.0f;
    
    // 顶部位置：y从1.0向下延伸，x从左边开始显示实际宽度
    float left = -1.0f;  // 左对齐
    float right = left + ndc_width;
    float bottom = 1.0f - bar_ndc_h;  // 顶部
    float top = 1.0f;  // 屏幕最顶部

    // 【修改347】几何自证：位图/视频/NDC 与真实 viewport 同一行打出来。
    // "OSD 只铺到旧宽度"这类问题只能靠这一行定位（位图没换 vs viewport 没换）。
    {
        static int dbg_bw = -1, dbg_bh = -1, dbg_vw = -1;
        if (bitmap_width != dbg_bw || bitmap_height != dbg_bh || video_width != dbg_vw) {
            GLint vp[4] = {0, 0, 0, 0};
            glGetIntegerv(GL_VIEWPORT, vp);
            GL_LOGI("[OSD] geo bitmap=%dx%d video=%dx%d ndc_right=%.3f viewport=%d,%d,%d,%d\n",
                    bitmap_width, bitmap_height, video_width, video_height,
                    right, vp[0], vp[1], vp[2], vp[3]);
            dbg_bw = bitmap_width;
            dbg_bh = bitmap_height;
            dbg_vw = video_width;
        }
    }
    
    // 4. 【更新VBO】使用原始顶点顺序
    // 【修改392】VBO 段迁至 osd_update_vbo；混合/绘制/恢复状态尾段迁至 osd_draw_quad。
    osd_update_vbo(priv, left, right, bottom, top);

    osd_draw_quad(priv, left, bottom, right, top, osd_call_count);
}

// 【清理资源】
static void gl_destroy(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

#ifdef _WIN32
    // 【蓝图 P 项】interop 资源（注册对象/GL 纹理/WGL 设备/D3D 半边实例）
    gl_interop_destroy(priv);
#endif

    if (priv->vao) glDeleteVertexArrays(1, &priv->vao);
    if (priv->vbo_vertices) glDeleteBuffers(1, &priv->vbo_vertices);
    if (priv->vbo_texcoords) glDeleteBuffers(1, &priv->vbo_texcoords);
    destroy_pbo_ring(priv);        // 【PBO】释放像素缓冲与 fence
    destroy_video_textures(priv);  // 释放视频平面纹理（含 NV12 的 texture_uv）
    
    // 【修复 1：清理 per-image 纹理数组】
    if (priv->subtitle_textures) {
        glDeleteTextures(priv->max_subtitle_textures, priv->subtitle_textures);
        free(priv->subtitle_textures);
    }
    // 【复审修复】OSD/进度条/频谱纹理（原先函数静态、从不解构）
    if (priv->osd_tex_) glDeleteTextures(1, &priv->osd_tex_);
    if (priv->prog_tex_) glDeleteTextures(1, &priv->prog_tex_);
    if (priv->spec_tex_) glDeleteTextures(1, &priv->spec_tex_);
    
    if (priv->shader_program) glDeleteProgram(priv->shader_program);
    if (priv->shader_program_nv12) glDeleteProgram(priv->shader_program_nv12);  // 清理 NV12 着色器
    if (priv->subtitle_shader_program) glDeleteProgram(priv->subtitle_shader_program);  // 清理字幕着色器
    if (priv->osd_shader_program) glDeleteProgram(priv->osd_shader_program);  // 清理OSD着色器
    // 【P4.1】清理降分辨率 FBO 与 blit 着色器/几何
    if (priv->shader_blit_) glDeleteProgram(priv->shader_blit_);
    if (priv->blit_vbo_pos_) glDeleteBuffers(1, &priv->blit_vbo_pos_);
    if (priv->blit_vbo_tex_) glDeleteBuffers(1, &priv->blit_vbo_tex_);
    if (priv->blit_vao_) glDeleteVertexArrays(1, &priv->blit_vao_);
    if (priv->fbo_tex_) glDeleteTextures(1, &priv->fbo_tex_);
    if (priv->fbo_) glDeleteFramebuffers(1, &priv->fbo_);
    // 【W-⑫-b】烧机草稿 FBO（只在 MNP_FILL_BURN>1 时存在）
    if (priv->burn_tex_) glDeleteTextures(1, &priv->burn_tex_);
    if (priv->burn_fb_) glDeleteFramebuffers(1, &priv->burn_fb_);
    // 【P1-2b】峰值估计 probe 目标
    if (priv->probe_tex_) glDeleteTextures(1, &priv->probe_tex_);
    if (priv->probe_fbo_) glDeleteFramebuffers(1, &priv->probe_fbo_);
    // 【P1-1】两遍 scaler 资源
    if (priv->hscale_prog_) glDeleteProgram(priv->hscale_prog_);
    if (priv->hscale_vbo_) glDeleteBuffers(1, &priv->hscale_vbo_);
    if (priv->hscale_vao_) glDeleteVertexArrays(1, &priv->hscale_vao_);
    if (priv->h_tex_) glDeleteTextures(1, &priv->h_tex_);
    if (priv->h_fbo_) glDeleteFramebuffers(1, &priv->h_fbo_);
    // 【R2】视频 pass 的 GPU 计时查询对象
    if (priv->dq_state_ == 1) glDeleteQueries(8, priv->dq_ids_);
    // 【蓝图 K 项】GL 上下文归窗口系统所有，此处不再 SDL_GL_DeleteContext

    // 【#48-B】缓存计数：门禁 bench/verify_p48b_shadercache.sh 读这一行判命中/回退
    GL_LOGI("[GL] hit=%d miss=%d reject=%d enabled=%d dir=%s\n",
           priv->progbin_hits, priv->progbin_misses, priv->progbin_rejects,
           priv->progbin_ok, priv->progbin_dir[0] ? priv->progbin_dir : "-");

    free(priv);
    GL_LOGI("[GL] Destroyed\n");
}

// 【修复 2：设置暂停状态】
static void gl_set_paused(void* ctx, int paused) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    priv->paused = paused;
}

// 【获取后端名称】
static const char* gl_get_name(void) {
    return "OpenGL";
}

// 【P3.1】设置窗口缩放模式
static void gl_set_view_mode(void* ctx, int mode) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    if (priv->view_mode != mode) {
        priv->view_mode = mode;
        GL_LOGI("[GL] view mode: %s\n", viewModeName(mode));
    }
}

// 【P3.1】截图：后备帧 → PPM（P6，行序翻转）。调用方需在 swap 前调用
// 并提供 drawable 尺寸（GL 上下文可能不在当前线程 current）
static int gl_save_screenshot(void* ctx, const char* path, int w, int h) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    (void)priv;
    if (!path || w <= 0 || h <= 0) {
        return -1;
    }
    uint8_t* pixels = (uint8_t*)malloc((size_t)w * h * 3);
    if (!pixels) {
        fprintf(stderr, "[GL] screenshot: OOM %dx%d\n", w, h);
        return -1;
    }
    // 【修复】奇数宽时 GL 默认 4 字节行对齐会越界写（同 dumpFrameIfNeeded）
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    FILE* f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "[GL] screenshot: fopen '%s' failed: %s\n",
                path, strerror(errno));
        free(pixels);
        return -1;
    }
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = h - 1; y >= 0; y--) {
        fwrite(pixels + (size_t)y * w * 3, 1, (size_t)w * 3, f);
    }
    fclose(f);
    free(pixels);
    return 0;
}

// 【P3.4】底部进度条绘制（与 OSD 同管线，条带位于屏幕底部）
void gl_render_progress(void* ctx, unsigned char* bitmap_data, int bitmap_width,
                        int bitmap_height, int video_width, int video_height) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!bitmap_data || !priv->osd_shader_program || bitmap_width <= 0 || bitmap_height <= 0) {
        return;
    }

    glUseProgram(priv->osd_shader_program);
    glBindVertexArray(priv->vao);

    // 纹理（随 priv 生命周期，尺寸变化时重建）
    if (priv->prog_tex_ == 0 || priv->prog_tex_w_ != bitmap_width || priv->prog_tex_h_ != bitmap_height) {
        if (priv->prog_tex_ == 0) {
            glGenTextures(1, &priv->prog_tex_);
        }
        glBindTexture(GL_TEXTURE_2D, priv->prog_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->prog_tex_w_ = bitmap_width;
        priv->prog_tex_h_ = bitmap_height;
    } else {
        glBindTexture(GL_TEXTURE_2D, priv->prog_tex_);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (priv->progress_upload_dirty_) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap_width, bitmap_height,
                        GL_RGBA, GL_UNSIGNED_BYTE, bitmap_data);
        priv->progress_upload_dirty_ = 0;
    }

    // 底部条带 NDC：y ∈ [-1, -1 + 2*h/video_h]
    float bar_ndc_h = 2.0f * ((float)bitmap_height / (float)video_height);
    float left = -1.0f;
    float right = 1.0f;
    float bottom = -1.0f;
    float top = -1.0f + bar_ndc_h;

    GLfloat vertices[] = {
        left, bottom,
        right, bottom,
        right, top,
        left, top
    };
    GLfloat texcoords[] = {
        0.0f, 1.0f,
        1.0f, 1.0f,
        1.0f, 0.0f,
        0.0f, 0.0f
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->prog_tex_);
    glUniform1i(priv->osd_uniform_texture, 0);

    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_BLEND);
}

// 【P3.3 频谱 OSD】频谱条绘制：位图贴到左下角（进度条上方）。
// 布局常量与 SubtitleRenderer::renderSpectrum 对齐（STRIP_H=10 + gap 4）
void gl_render_spectrum(void* ctx, unsigned char* bitmap_data, int bitmap_width,
                        int bitmap_height, int video_width, int video_height) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!bitmap_data || !priv->osd_shader_program || bitmap_width <= 0 || bitmap_height <= 0) {
        return;
    }

    glUseProgram(priv->osd_shader_program);
    glBindVertexArray(priv->vao);

    // 纹理（随 priv 生命周期，尺寸变化时重建）
    if (priv->spec_tex_ == 0 || priv->spec_tex_w_ != bitmap_width || priv->spec_tex_h_ != bitmap_height) {
        if (priv->spec_tex_ == 0) {
            glGenTextures(1, &priv->spec_tex_);
        }
        glBindTexture(GL_TEXTURE_2D, priv->spec_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->spec_tex_w_ = bitmap_width;
        priv->spec_tex_h_ = bitmap_height;
    } else {
        glBindTexture(GL_TEXTURE_2D, priv->spec_tex_);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap_width, bitmap_height,
                    GL_RGBA, GL_UNSIGNED_BYTE, bitmap_data);

    // 左下角：宽 = 位图宽/视频宽，bottom = 进度条(10px)+间隙(4px) 上方
    float sx = 2.0f * (float)bitmap_width / (float)video_width;
    float sy = 2.0f * (float)bitmap_height / (float)video_height;
    float bottom = -1.0f + 2.0f * (14.0f / (float)video_height);
    float left = -1.0f;
    float right = -1.0f + sx;
    float top = bottom + sy;

    GLfloat vertices[] = {
        left, bottom,
        right, bottom,
        right, top,
        left, top
    };
    GLfloat texcoords[] = {
        0.0f, 1.0f,
        1.0f, 1.0f,
        1.0f, 0.0f,
        0.0f, 0.0f
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->spec_tex_);
    glUniform1i(priv->osd_uniform_texture, 0);

    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_BLEND);
}

// 【工厂函数】创建 OpenGL 后端实例
void gl_set_osd_upload(int dirty) {
    if (g_mnp_gl_priv) g_mnp_gl_priv->osd_upload_dirty_ = dirty;
}
void gl_set_progress_upload(int dirty) {
    if (g_mnp_gl_priv) g_mnp_gl_priv->progress_upload_dirty_ = dirty;
}

static int gl_take_fault(void* ctx, char* buf, int n) {
    GlRendererPriv* p = (GlRendererPriv*)ctx;
    if (!p || !p->device_lost) return 0;
    if (buf && n > 0) snprintf(buf, (size_t)n, "%s", p->fault);
    p->device_lost = 0;
    return 1;
}

GpuApi* gpu_api_create_gl(void) {    // 【#92 修改211】calloc 而不是 malloc：上层到处按"槽为 NULL ⇒ 后端没这个能力"判
    //（gpu_renderer.c 的每个转发函数都是这个形状）。以前靠下面那一串显式 `= NULL` 手工补齐，
    // 于是"给 GpuApi 加一个槽"就变成一次跨两个后端的记忆测试——漏一处不是崩溃就是读到垃圾指针。
    GpuApi* api = (GpuApi*)calloc(1, sizeof(GpuApi));
    if (!api) return NULL;
    
    GlRendererPriv* priv = (GlRendererPriv*)calloc(1, sizeof(GlRendererPriv));
    if (!priv) {
        free(api);
        return NULL;
    }
    
    api->init = gl_init;
    api->upload_frame = gl_upload_frame;
    api->render = gl_render;
    api->render_subtitles = gl_render_subtitles;  // 【OpenGL 字幕支持】
    api->set_paused = gl_set_paused;  // 【修复 2】设置暂停状态
    api->ensure_config = gl_ensure_config_api;          // 【方案1】纹理配置（公开接口固定 8-bit）
    api->get_video_textures = gl_get_video_textures;    // 【方案1】纹理 ID 查询
    api->set_colorspace = gl_set_colorspace;            // 【P2.2】色彩空间/值域（interop 路径）
    api->set_view_mode = gl_set_view_mode;              // 【P3.1】窗口缩放模式
    api->save_screenshot = gl_save_screenshot;          // 【P3.1】截图（PPM）
    api->set_tonemap_peak = gl_set_tonemap_peak;        // 【P2.2】tone mapping 峰值
    api->set_render_scale = gl_set_render_scale;        // 【P4.1】自适应降分辨率
    api->render_scale_supported = gl_render_scale_supported;   // 【修改263】能力自证
    api->present_hw_frame = NULL;   // 【R-P2b】GL 后端不直采（它必须经 interop/回读）
    api->adapter_name = gl_get_renderer_name;   // 同一个东西，只是从 vtable 问
    api->video_pass_ms = gl_get_video_pass_ms;  // 【#61】以前上层是拿 GL 的 getter 直接读 api->priv
#ifdef _WIN32
    api->vsync_ns = mnp_win_vsync_ns;   // 【B-4】GL 与 D3D11 同源（DWM 合成周期）
#endif
    api->swap = NULL;   // 【R-P2b】GL 的 present 在窗口系统（WGL SwapBuffers），不走后端
    api->draw_rgba_layer = NULL;  // 【R-P3a】GL 的覆盖层仍走 gl_render_osd/progress/spectrum
    api->interop_present = NULL;  // 【蓝图 P 项】非 Windows 没有这条路径（表本身已 calloc 零初始化，#92）
#ifdef _WIN32
    api->interop_present = gl_interop_present;          // 【蓝图 P 项】D3D11VA 零拷贝
#endif
    api->destroy = gl_destroy;
    api->get_name = gl_get_name;
    api->take_fault = gl_take_fault;   // 【修改275】GL_CONTEXT_LOST 上报
    api->priv = priv;
    
    return api;
}
