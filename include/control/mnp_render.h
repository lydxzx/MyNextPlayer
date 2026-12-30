#ifndef MNP_RENDER_H
#define MNP_RENDER_H

/* =====================================================================
 * 【渲染 API】C ABI 渲染接口（宿主侧）
 *
 * libmpv_render_context 同款形态：引擎以头less 模式运行（无 SDL 窗口/
 * 事件/GL 上下文），宿主（Qt/任意 GL 宿主）提供 OpenGL 上下文并按自己
 * 的节奏调用 render_frame 绘制当前应显示帧。
 *
 *   宿主职责：
 *     1. 创建 3.3 Core 兼容 GL 上下文并 makeCurrent
 *     2. mnp_render_gl_start_url(url)           启动头less 引擎（单 URL）
 *     3. 每帧:  mnp_render_gl_render_frame(fbo, w, h)  → swap（QOpenGLWidget
 *        的 swap 由框架做）
 *     4. 退出前 mnp_render_gl_stop()
 *   命令/状态/事件复用 mnp_control.h 的 mnp_ctl_*（同进程共享 default 实例）。
 *
 * 线程模型：start 内部起引擎线程（demux/decode/音频/帧决策）；render_frame
 * 必须在宿主 GL 上下文线程调用；显示帧快照经引用计数共享（零拷贝）。
 * ===================================================================== */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MNP_RENDER_ABI_VERSION 3

/* 【渲染 sink 能力契约】宿主在当前 GL 上下文中查询；内核据此选择
 * 最优帧交接方式。能力与"当前已启用"分开：active_flags 反映运行期状态。
 * kind 恒为 MNP_RENDER_SINK_GL；flags 是能力位，未知位必须忽略。 */
#define MNP_RENDER_SINK_GL             1
#define MNP_RENDER_SINK_GL_CPU_UPLOAD  0x1  /* CPU 平面 → GL 纹理上传（恒可用） */
#define MNP_RENDER_SINK_GL_D3D11_INTEROP 0x2 /* WGL_NV_DX_interop2 直采 D3D11 纹理 */
#define MNP_RENDER_SINK_GL_CUDA_INTEROP 0x4  /* CUDA↔GL interop（运行期 active 才有） */

typedef struct MnpRenderSinkCaps {
    int abi_version;   /* 调用方置 MNP_RENDER_ABI_VERSION；返回时回填 */
    int kind;          /* MNP_RENDER_SINK_GL */
    int flags;         /* 当前上下文支持的能力位 */
    int active_flags;  /* 引擎当前实际使用的交接方式（CPU_UPLOAD/D3D11_INTEROP） */
    char renderer[128];/* GL_RENDERER（空=无当前上下文） */
    char vendor[128];  /* GL_VENDOR */
} MnpRenderSinkCaps;

/* 当前库的 ABI 版本。 */
int  mnp_render_version(void);

/* 查询当前 GL 上下文的 sink 能力。必须在宿主 GL 上下文 current 时调用。
 * 返回 0=已填；-1=无当前上下文；-2=参数非法。 */
int  mnp_render_gl_query_sink_caps(MnpRenderSinkCaps* out);

/* 【内核单 URL 边界】启动头less 引擎播放一条 URL。
 * 媒体层负责选择"当前项"并在切歌时 stop→start_url；内核不持有列表。
 * 返回 0=成功；-1=已启动；-2=参数无效；-3=引擎加载失败 */
int  mnp_render_gl_start_url(const char* url);

/* 停止引擎并回收线程。重复调用安全。 */
int  mnp_render_gl_stop(void);

/* 在宿主 GL 上下文内绘制当前应显示帧（fbo=0 为默认帧缓冲）。
 * 返回 1=已绘制；2=同帧未重绘（显示帧序号未变，宿主 FBO 保持上一帧，
 *       宿主可跳过 swap/重绘）；0=当前无帧；-1=未启动；-2=参数无效；
 *      -3=没有 current GL 上下文（不再假装画成功——GL 调用会静默
 *        变空操作，宿主会回读到黑屏却拿到 1）；-4=内部异常已拦截（未穿
 *        越 C ABI 边界；所有路径已取出的显示帧均自动释放引用） */
int  mnp_render_gl_render_frame(int fbo, int w, int h);

/* 呈现完成回报（预留：时序锚定喂狗；当前实现为 no-op） */
void mnp_render_gl_report_swap(void);

/* 引擎是否在运行（1/0） */
int  mnp_render_gl_running(void);
// 【嵌入式前端·状态查询】同进程直读管线快照。
// 支持键：pos / dur / paused / eof / frame_ready / volume / speed / width / height，
// 以及结构化诊断键 renders / drops / sync_diff_ms / queue / fps / decode_ms /
// render_ms / gpu_pass_ms / decode_backend / render_backend / stall_cause / metrics_json
// （与 PlayerController::queryState / IPC state 同一实现；metrics_json 建议 cap>=512）。
// 返回：写入字节数（不含结尾 NUL）；0=参数无效/引擎未启动/未知键/缓冲不足——
// 凡 cap>0 且 buf 非空，返回 0 时 buf[0] 保证为 '\0'（不残留旧数据，不输出截断值）。
int  mnp_render_query_state(const char* key, char* buf, int cap);

/* 【嵌入式诊断报告】返回当前引擎的脱敏单行 JSON（schema=1，含 stall_cause）。
 * 语义同 IPC `diag`：只包含白名单字段，字符串字段过 token 脱敏，不含路径/URL/媒体名。
 * 返回：写入字节数（不含 NUL）；0=参数无效/引擎未启动/缓冲不足（buf 置空）。
 * 建议 cap>=1024。 */
int  mnp_render_query_diag(char* buf, int cap);

/* 【嵌入式诊断报告落盘】把同一份脱敏 JSON 原子写入 path（先写唯一同目录 .tmp 再 rename；
 * 并发写同一路径为原子后写覆盖先写）；
 * path 为空/NULL 时写到当前目录 diag_report_YYYYMMDD_HHMMSS.json。
 * 返回：0=成功；-1=参数/引擎不可用；-2=写盘/替换失败（.tmp 已清理）。 */
int  mnp_render_export_diag(const char* path);

/* 丢弃已创建的 GL 资源的本地记录，下次 render_frame 在当前上下文重新创建。
 * 上下文已失效/切换（当前无 GL 上下文，或当前上下文不是资源创建时的属主上下文）时，
 * 只清零句柄与状态标志、释放非上下文内存，绝不调用 glDelete* 去删其它上下文里
 * 编号相同的对象；仅当当前上下文正是属主上下文时才执行真实 glDelete 清理。
 * 返回 0=无引擎或本就未初始化；1=已丢弃 */
int  mnp_render_gl_forget_context(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_RENDER_H */
