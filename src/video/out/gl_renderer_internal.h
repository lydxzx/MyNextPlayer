#ifndef MNP_GL_RENDERER_INTERNAL_H
#define MNP_GL_RENDERER_INTERNAL_H

// GL 渲染后端内部共享定义（GlRendererPriv 与跨 TU 的少数入口）。
// 只给 gl_renderer.c / gl_overlay_gl.c 使用，不对外安装。

#include "core/config/mnp_env.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#define GL_GLEXT_PROTOTYPES  // 启用 OpenGL 扩展函数原型声明
#include <GL/gl.h>
#include <GL/glext.h>
#else
#include <GL/gl.h>
#include <GL/glext.h>
#include "platform/mnp_gl_loader_win32.h"
#ifndef GL_CONTEXT_LOST
#define GL_CONTEXT_LOST 0x0507
#endif
#endif

#include "platform/mnp_gl_host.h"
#include "pipeline/startup_probe_c.h"
#include "video/out/peak_estimator.h"
#include "util/mnp_log_c.h"

// 默认只打错误/回退；GL 初始化细节归 debug（门禁自己开 debug）。
static inline int mnp_log_debug_c(void) {
    const char* lv = mnp_env("MNP_LOG_LEVEL");
    if (lv && lv[0]) return lv[0] == 'd';
    const char* sd = mnp_env("MNP_SYNCDBG");
    return sd && sd[0] && sd[0] != '0';
}
// GL 文件的调试级日志桥：级别门控交给日志管线（MNP_LOG_LEVEL），不再自带 printf。
#define GL_LOGI(...) do { MNP_LOGD_OUT("GL", __VA_ARGS__); } while (0)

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
    
    GLuint shader_program;  // GLSL 着色器程序（三平面 yuv420p，惰性编译）
    int yuv420p_prog_failed; // 惰性编译失败标记：避免每帧重试，置位后视频层静默
    GLint uniform_y;        // Y 纹理采样器位置
    GLint uniform_u;        // U 纹理采样器位置
    GLint uniform_v;        // V 纹理采样器位置
    GLint uniform_bit_scale; // 三平面位深对齐系数（yuv420p10le 低位数据 ×64）

    // YUV→RGB 矩阵与值域展开 uniform（两个程序各一套）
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
    GLint uniform_bit_scale_nv12;  // NV12/P010 程序位深对齐（P010 ×64）

    // 亮度锐化（unsharp mask）
    GLint uniform_y_texel;         // vec2：Y 平面纹素尺寸
    GLint uniform_sharpen;         // float：锐化强度（0=关）
    GLint uniform_y_texel_nv12;
    GLint uniform_sharpen_nv12;
    float sharpen_amount;          // MNP_SHARP 解析值（0=关；calloc 零初始化）

    // lanczos2 放大（MNP_SCALE）
    GLint uniform_scale_lanczos;       // int：0/1（三平面程序）
    GLint uniform_video_size;          // vec2：视频纹理尺寸
    GLint uniform_scale_lanczos_nv12;
    GLint uniform_video_size_nv12;
    int scale_lanczos_enabled;         // MNP_SCALE 解析值（1=lanczos2 放大）

    // HDR tone mapping uniform
    GLint uniform_tonemap;             // int：tonemap_mode（三平面程序）
    GLint uniform_tonemap_nv12;
    GLint uniform_tonemap_peak;        // float：源峰值（SDR 白=1 倍数）
    GLint uniform_tonemap_peak_nv12;
    float tonemap_peak;                // MaxCLL/203（0=按 TRC 默认 49.26/4.926）

    // lanczos 缩放比 uniform（缩小自适应核宽）
    GLint uniform_scale_ratio;
    GLint uniform_scale_ratio_nv12;

    // 8-bit 输出 dither（MNP_DITHER，默认开；=0 关，供同轮 A/B）
    GLint uniform_dither;
    GLint uniform_dither_nv12;
    int dither_enabled;
    // 色度上采样：1=Catmull-Rom（默认开），0=bilinear
    GLint uniform_chroma_cr;
    GLint uniform_chroma_cr_nv12;
    int chroma_cr_enabled;
    // 输出高度上限：超过它就自动退回双线性（4K 预算）
    int chroma_max_h;
    // 梯度门控抖动（deband 轻量版）：1=按局部亮度梯度调节抖动幅度
    GLint uniform_deband;
    GLint uniform_deband_nv12;
    int deband_enabled;
    // 线性光缩放（MNP_LINEAR_LIGHT，默认关；仅非 1:1 且 SDR 生效）
    GLint uniform_linear_light;
    GLint uniform_linear_light_nv12;
    int linear_light_enabled;
    // lanczos3 亮度缩放（仅放大；受输出高度门控）
    GLint uniform_scale_lanczos3;
    GLint uniform_scale_lanczos3_nv12;
    int scale_lanczos3_enabled;
    int scale_max_h;
    // src_2020（源是 BT.2020）+ gamut_mode（0=关 1=矩阵+裁剪 2=矩阵+保亮度压缩）
    GLint uniform_src_2020;
    GLint uniform_src_2020_nv12;
    GLint uniform_gamut_mode;
    GLint uniform_gamut_mode_nv12;
    int gamut_mode_enabled;
    // tone mapping 曲线（MNP_TONEMAP_CURVE）：0=bt2390（默认）1=reinhard 2=hable 3=mobius
    GLint uniform_tm_curve;
    GLint uniform_tm_curve_nv12;
    int tm_curve;

    // 自适应降分辨率渲染：视频 pass 渲染到半分辨率 FBO，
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
    // HDR 峰值估计：64x36 的 probe FBO + 一个同步读回缓冲
    GLint uniform_probe, uniform_probe_nv12;
    GLuint probe_fbo_, probe_tex_;
    int    probe_failed_;
    MnpPeakEstimator peak_est;
    int    peak_est_enabled;
    // 两遍可分离 scaler（MNP_SCALER=2pass，仅亮度；默认关）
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
    // 视频 pass 的 **GPU 实际耗时**（GL_ARB_timer_query）。
    // 为什么单独立这个量：整圈耗时里 present/VSync 占大头（拆桶实测），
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
    int  dq_stall_warned_;         // 环满只说一次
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
    int blit_prog_failed;          // blit 惰性编译失败标记（置位后自动关降分辨率）

    // 【NV12 双平面支持】Y(R8) + UV交错(RG8)，shader 在 GPU 上完成 YUV->RGB
    GLuint texture_uv;          // UV 交错平面纹理（RG8）
    GLuint shader_program_nv12; // NV12 采样着色器程序
    int nv12_pending;           // 已发射异步编译/链接，状态与 uniform 待首帧回收
    int nv12_prog_failed;       // 回收时确认失败：不再重试，视频层静默
    GLint uniform_y_nv12;       // NV12 程序的 Y 采样器位置
    GLint uniform_uv;           // NV12 程序的 UV 采样器位置
    GLint uniform_uv_swap;      // NV21 时 U/V 互换（1.0=swap）
    int uv_swap;                // 当前帧是否 NV21
    int frame_is_nv12;          // 当前纹理配置：1=双平面（NV12 或 P010），0=YUV420P 三平面
    int frame_is_10bit;         // 当前纹理配置：1=10-bit（R16/RG16），0=8-bit（R8/RG8）

    // 【性能对打】UI 位图脏标志：内容未变时跳过 TexSubImage2D 上传
    //（管线经 gl_set_osd_upload / gl_set_progress_upload 设置；gl_init 置 1 保证首帧上传）
    int osd_upload_dirty_;
    int progress_upload_dirty_;
    // 【复审修复】UI 纹理原先挂在函数内 static 上：上下文重建后旧 ID 在新上下文
    // 失效（OSD/进度条/频谱静默消失），gl_destroy 也删不到。改为 priv 所有。
    GLuint osd_tex_;  int osd_tex_w_, osd_tex_h_;
    GLuint prog_tex_; int prog_tex_w_, prog_tex_h_;
    GLuint spec_tex_; int spec_tex_w_, spec_tex_h_;
    // 【位图字幕层】PGS/VobSub 合成画布（全屏 RGBA）：独立纹理与脏标志
    GLuint bsub_tex_; int bsub_tex_w_, bsub_tex_h_;
    int bsub_upload_dirty_;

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
    
    int paused;             // 【修复】暂停状态标志

    // 当前帧色彩空间/值域/传递函数（默认 601/limited/SDR，兼容旧行为）
    int frame_color_space;  // MNP_CSP_*
    int frame_color_range;  // MNP_RANGE_*
    int frame_color_trc;    // MNP_TRC_*（HDR tone mapping 判定）
    // 上一次**已经说过**的 (csp,range,trc) 编码；-1 = 这一会话还没说过。
    // 为什么不能拿 frame_color_space 自己的初值当"上次说的值"：默认就是 BT.601，
    // 于是"601 片源"这一路永远不打印 ⇒ 恰恰在"默认值碰巧正确"的情形下没有自证
    // （D3D11 那边每个片源都报，两边不对称就是门禁 ⑭-1g 报出来的那条红）。
    int csp_logged;
    int tonemap_enabled;    // MNP_TONEMAP（1=HDR 源自动启用 tone mapping）

    // 窗口缩放模式：0=适应 1=填充 2=拉伸
    int view_mode;

    MnpGlHost host;  // GL 宿主包（swap/interval/drawable/proc；上下文归窗口系统）

    // ── D3D11VA interop 零拷贝（WGL_NV_DX_interop2）──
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

    // ── program 二进制磁盘缓存 ──
    int  progbin_ok;                 // 能力 + 开关都过了才读写
    int  progbin_formats[16];        // 驱动当前广告的二进制格式（读回时校验用）
    int  progbin_nfmt;
    char progbin_dir[512];           // 缓存目录；建不出来就只是没加速
    int  progbin_hits, progbin_misses, progbin_rejects;   // 收尾打一行，供门禁判据

    // 上下文丢失：GL_CONTEXT_LOST（驱动重置/强制重建）或测试钩子置位；
    // 由 take_fault 取走一次，管线据此明确退出而不是黑屏无日志。
    int  device_lost;
    char fault[256];
} GlRendererPriv;

// 视频 pass（实现在 gl_video_pass.c）依赖的着色器/程序/扩展辅助。
void gl_apply_colorspace_to(GlRendererPriv* priv, GLint u_matrix, GLint u_y_off, GLint u_y_scale, GLint u_c_off, GLint u_c_scale, GLint u_bit_scale, int ten_bit, float bit_scale);
void gl_apply_postprocess(GlRendererPriv* priv, GLint u_y_texel, GLint u_sharpen);
void gl_apply_scale(GlRendererPriv* priv, GLint u_lanczos, GLint u_size, GLint u_ratio, float scale_x, float scale_y);
void gl_apply_tonemap(GlRendererPriv* priv, GLint u_tonemap, GLint u_peak, GLint u_curve);
int gl_ensure_blit_program(GlRendererPriv* priv);
int gl_ensure_nv12_resolved(GlRendererPriv* priv);
int gl_ensure_yuv420p_program(GlRendererPriv* priv);
int gl_ext_supported(const char* name);
// 视频 pass 对外入口（实现在 gl_video_pass.c，供 api 表与覆盖层查询）。
int gl_render(void* ctx, int x, int y, int w, int h);
int gl_render_scale_supported(void* ctx);
void gl_set_render_scale(void* ctx, int divisor);
double gl_get_video_pass_ms(void* ctx);
const char* gl_get_renderer_name(void* ctx);

#ifdef _WIN32
void gl_interop_after_render(GlRendererPriv* priv);
#endif
int progbin_build(GlRendererPriv* priv, const char* tag, const char* vs_src, const char* fs_src, GLuint* out);

// 覆盖层入口（实现在 gl_overlay_gl.c）。
void gl_render_subtitles(void* ctx, void* ass_image_list);
void gl_render_osd(void* ctx, unsigned char* osd_bitmap_data, int bitmap_width,
                   int bitmap_height, int video_width, int video_height);

#endif  // MNP_GL_RENDERER_INTERNAL_H
