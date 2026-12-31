#include "gpu_api.h"
#include "core/config/mnp_env.h"
#include "util/mnp_home.h"             // 家目录唯一入口（缓存目录兜底）
#include "pipeline/startup_probe_c.h"  // 【启动分段计时】MNP_STARTUP_PROFILE=1 时打点
#include "util/mnp_log_c.h"

#include <stdlib.h>

#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <time.h>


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
#include "platform/mnp_gl_loader_win32.h"  /* GL 3.x 原型（转发桩由 player_core 提供） */
#ifndef GL_CONTEXT_LOST
#define GL_CONTEXT_LOST 0x0507
#endif
#endif
#ifdef _WIN32
// GL 也拿得到合成栅格：问的是 DWM 的 rateRefresh，与渲染 API 无关；
// 呈现取证（[MNPPRES]）由 Renderer::swapWindow 在 SwapBuffers 返回后补。
#include "video/out/win_vsync_trace.h"
#endif
#include "platform/mnp_gl_host.h"  // GL 宿主包（窗口+上下文归窗口系统所有）
#include "video/out/gl_renderer_internal.h"
#include "video/out/peak_estimator.h"  // HDR 峰值估计（probe pass + 直方图）
#include "video/out/gl_shader_sources.h"
#include <ass/ass.h>  // 【OpenGL 字幕支持】需要 ASS_Image 定义

#ifdef _WIN32
// D3D11VA interop 零拷贝：D3D11 侧半边（C ABI）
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


// 视图模式名（OSD 用）
static const char* viewModeName(int mode) {
    switch (mode) {
        case 1:  return "fill";
        case 2:  return "stretch";
        default: return "fit";
    }
}

// 同一错误状态按帧重复时的限流：首 3 条 + 状态变化立即放行 + 之后每 30s 一条摘要
// （AGENTS 规则 4）。code 变化视为状态变化；放行后由调用方清零 suppressed。
static int gl_err_should_log(int* seen, int* suppressed, time_t* last, unsigned code) {
    static unsigned last_code = 0;
    (*seen)++;
    const time_t now = time(NULL);
    if (code != last_code || *seen <= 3 || now - *last >= 30) {
        last_code = code;
        *last = now;
        return 1;
    }
    (*suppressed)++;
    return 0;
}

// 【YUV 转 RGB 的 GLSL 着色器】


// 【NV12 双平面 Fragment Shader】Y 平面 R8 + UV 交错平面 RG8，GPU 上完成 YUV->RGB
// uv.r = U, uv.g = V；NV21 时由 uv_swap uniform 互换

// 【Step 1: 字幕 Fragment Shader】

// blit Fragment Shader：全屏采样降分辨率 FBO 纹理（双线性放大）

// 【OSD专用Shader】直接输出RGBA颜色，不做任何变色
// 两遍可分离 scaler 的**水平遍**：6 taps lanczos3，
// 输出到 (目标宽 × 源高) 的中间层；只重采样亮度（Y 平面原始归一化值，
// 不含 bit_scale/值域展开——那些仍由主 pass 统一做）。



// ─────────────────────────────────────────────────────
// YUV→RGB 矩阵（limited-range 标准系数，列主序供 glUniformMatrix3fv）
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

// 值域展开参数 {y_off, y_scale, c_off, c_scale}（归一化域，bit_scale 之后）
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

// 把当前帧色彩参数推到指定程序的 uniform（render 时按程序调用）
// bit_scale 由调用方显式给出：三平面 YUV420P10（低位数据）×64；P010（高位数据，
// 归一化后已与 8-bit 同域）×1；8-bit ×1。ten_bit 仅决定值域常数选 10-bit 还是 8-bit。
void gl_apply_colorspace_to(GlRendererPriv* priv,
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

// 色彩空间/值域/传递函数切换（变化时打印，供 bench/verify_p2.2*.sh 抓取）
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
    // TRC 变了等于内容语义变了（PQ↔HLG↔SDR），旧的峰值估计作废
    if (color_trc != priv->frame_color_trc) {
        mnp_peak_est_reset(&priv->peak_est);
    }
    priv->frame_color_space = color_space;
    priv->frame_color_range = color_range;
    priv->frame_color_trc = color_trc;
    if (priv->csp_logged == enc) return;   // 同一组参数不重复刷屏
    // 原来这里是"三元组没变就 return"，把"打印"和"赋值"绑在一起 ⇒
    // 默认值 BT.601 的片源一个字都不说。D3D11 侧（建的自证）每个片源都报，
    // 于是同一件事两边日志不对称，门禁只能看见一边。编码方式也照 D3D11 来，
    // 让两臂的日志形状可对照。
    priv->csp_logged = enc;
    GL_LOGI("gl.colorspace csp=%s range=%s trc=%s",
            cspName(color_space),
            color_range == MNP_RANGE_FULL ? "full" : "limited",
            trcName(color_trc));
}

// GPU 后处理参数（unsharp 亮度锐化）：Y 纹素步长 + 强度
void gl_apply_postprocess(GlRendererPriv* priv, GLint u_y_texel, GLint u_sharpen) {
    glUniform2f(u_y_texel,
                1.0f / (float)(priv->width > 0 ? priv->width : 1),
                1.0f / (float)(priv->height > 0 ? priv->height : 1));
    glUniform1f(u_sharpen, priv->sharpen_amount);
}

// HDR tone mapping 模式：TRC + MNP_TONEMAP 开关共同决定
// （SDR 源恒为 0；HDR 源默认启用，MNP_TONEMAP=0 关闭）
// 峰值：MaxCLL/203 优先，缺省按 TRC（PQ=10000nits、HLG=1000nits → SDR 白倍数）
void gl_apply_tonemap(GlRendererPriv* priv, GLint u_tonemap, GLint u_peak, GLint u_curve) {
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
        peak = priv->tonemap_peak;   // MaxCLL 元数据优先
    } else if (priv->frame_color_trc == MNP_TRC_PQ && priv->peak_est.peak_203 > 0.0f) {
        peak = priv->peak_est.peak_203;   // 无 MaxCLL：用直方图估计（MNP_PEAK_EST）
    }
    glUniform1f(u_peak, peak);
    glUniform1i(u_curve, priv->tm_curve);   // MNP_TONEMAP_CURVE
}

// 设置 tone mapping 源峰值（MaxCLL/203；0=恢复 TRC 默认）
static void gl_set_tonemap_peak(void* ctx, float peak) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (priv->tonemap_peak != peak) {
        priv->tonemap_peak = peak;
        GL_LOGI("gl.tonemap_peak peak=%.2f", peak);
    }
}

// lanczos2 缩放开关（MNP_SCALE）：放大/缩小均启用——
// 核宽按 scale_ratio 自适应（缩小抗混叠），放大 4 taps、缩小最多 8 taps
void gl_apply_scale(GlRendererPriv* priv, GLint u_lanczos, GLint u_size,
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
        MNP_LOGE_ERR("GL", "gl.shader_compile_failed log=%s", info_log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

// 同 compile_shader，但**不查 GL_COMPILE_STATUS**——那次查询会让驱动
// 等到编译结束，异步就白做了。错误由后续 link（以及 link 状态查询）兜住。
static GLuint compile_shader_nowait(GLenum type, const char* src) {
    GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &src, NULL);
    glCompileShader(shader);
    return shader;
}

// 驱动是否支持异步着色器编译（GL_ARB/KHR_parallel_shader_compile）。
// 注意：这是"发射命令后由驱动自己的线程编译"，主线程可以继续跑 decoder_init。
// 本项目的上下文两边都是 **3.3 Core**（window_win32.cpp / window_x11.cpp 显式
// 要 CORE_PROFILE_BIT），而 Core profile 里 `glGetString(GL_EXTENSIONS)` 恒为
// NULL（废弃查询）——必须走 glGetStringi 逐个枚举，否则探测必然假阴、
// 异步路径永远不生效（第一版就踩了这坑：WSLg 明明支持却走同步）。
int gl_ext_supported(const char* name) {
    // 原来第一行就是 `glGetString(GL_EXTENSIONS)` —— 这个枚举在 GL 3.0+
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
 * program 二进制磁盘缓存
 *
 * 为什么要：本机 Intel HD 630 冷编译 nv12 程序 ~220ms（三轮 203/234/219，
 * 驱动自己不缓存；又证明没有并行编译扩展可重叠），这是原生 Windows 首帧
 * 路径上最后一块**确定可省**的时间。GL_ARB_get_program_binary 让驱动导出编译结果，
 * 下次 glProgramBinary 直接装回，跳过前端+后端。能力实测（探针行）：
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
        GL_LOGI("gl.progbin.disabled reason=MNP_SHADER_CACHE_0");
        return;
    }
    if (!gl_ext_supported("GL_ARB_get_program_binary")) {
        GL_LOGI("gl.progbin.unavailable reason=no_ARB_get_program_binary");
        return;
    }
    GLint nfmt = 0;
    glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
    if (nfmt <= 0) {
        GL_LOGI("gl.progbin.unavailable reason=no_binary_formats formats=0");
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
            GL_LOGI("gl.progbin.disabled reason=MNP_SHADER_CACHE_DIR_too_long");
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
            c = mnp_home_dir();
            if (c && *c && progbin_join(root, sizeof(root), c, "/.cache") < 0) c = NULL;
        }
#endif
        if (!root[0]) {
            GL_LOGI("gl.progbin.unavailable reason=no_writable_cache_root");
            return;
        }
        char dir[512];
        if (progbin_join(dir, sizeof(dir), root, "/jishi_player") < 0) {
            GL_LOGI("gl.progbin.disabled reason=cache_root_too_long");
            return;
        }
        progbin_mkdirs(dir);             /* 已存在/EEXIST 都无所谓 */
        if (progbin_join(priv->progbin_dir, sizeof(priv->progbin_dir), dir, "/shaders") < 0) {
            GL_LOGI("gl.progbin.disabled reason=cache_dir_too_long");
            priv->progbin_dir[0] = '\0';
            return;
        }
        progbin_mkdirs(priv->progbin_dir);
    }
    priv->progbin_ok = 1;
    GL_LOGI("gl.progbin.enabled dir=%s formats=%d",
            priv->progbin_dir, priv->progbin_nfmt);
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
        GL_LOGI("gl.progbin.rejected program=%s reason=validation_failed action=recompile", tag);
        return 0;
    }
    priv->progbin_hits++;
    GL_LOGI("gl.progbin.hit program=%s action=skip_compile", tag);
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
        GL_LOGI("gl.progbin.save_skipped program=%s reason=binary_length=%d", tag, (int)len);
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
        GL_LOGI("gl.progbin.save_skipped program=%s reason=get_program_binary_error "
                "err=0x%x got=%d len=%d",
                tag, (unsigned)err, (int)got, (int)len);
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
                GL_LOGI("gl.progbin.saved program=%s bytes=%d fmt=0x%x",
                        tag, (int)got, (unsigned)fmt);
            }
        } else {
            remove(tmp);
        }
    }
    free(buf);
}

/* 建一个 program：先试缓存，未命中就编译+链接并尝试存缓存。
   返回 1=命中二进制，0=新链接成功，-1=失败（调用方按原有失败路径处理） */
int progbin_build(GlRendererPriv* priv, const char* tag,
                         const char* vs_src, const char* fs_src, GLuint* out) {
    GLuint p = progbin_try_load(priv, tag, vs_src, fs_src);
    if (p) { *out = p; return 1; }

    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        MNP_LOGE_ERR("GL", "gl.program_build_failed program=%s step=compile", tag);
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
        MNP_LOGE_ERR("GL", "gl.program_build_failed program=%s step=link log=%s", tag, log);
        glDeleteProgram(p);
        return -1;
    }
    progbin_save(priv, p, tag, vs_src, fs_src);
    *out = p;
    return 0;
}


// 【惰性编译三平面 yuv420p 程序】
// 定靶数据：这个 program 的编译+链接占 266ms，是 gl_shaders 的最大单项，也是
// 首帧等待期的最大可削项。而硬解片源（NV12/P010，含标准 4K 测试源）走双平面
// 程序，一场播放里根本不会用到三平面程序——为它付 266ms 纯属白给。
// 于是把编译从 gl_init 挪到首次真正要画 CPU 帧之前：硬解路径直接省掉 266ms，
// 软解路径总耗时不变（只是从"开机等"变成"首帧等"，且窗口在首帧才揭示）。
// 返回 0=可用，-1=编译失败或已失败过（调用方跳过视频层，不致命：字幕/OSD 仍可画）。
int gl_ensure_yuv420p_program(GlRendererPriv* priv) {
    if (priv->shader_program) return 0;
    if (priv->yuv420p_prog_failed) return -1;

    // 编译/链接走统一的"先试二进制缓存"路径（软解片源首帧才用到这个程序，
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
    // 色彩管理 uniform（三平面程序）
    priv->uniform_yuv2rgb = glGetUniformLocation(priv->shader_program, "yuv2rgb");
    priv->uniform_y_off = glGetUniformLocation(priv->shader_program, "y_off");
    priv->uniform_y_scale = glGetUniformLocation(priv->shader_program, "y_scale");
    priv->uniform_c_off = glGetUniformLocation(priv->shader_program, "c_off");
    priv->uniform_c_scale = glGetUniformLocation(priv->shader_program, "c_scale");
    // 后处理 uniform（三平面程序）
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

    GL_LOGI("gl.yuv420p_program_linked mode=lazy_at_first_cpu_frame");
    GL_LOGI("gl.uniform_locations tex_y=%d tex_u=%d tex_v=%d",
            priv->uniform_y, priv->uniform_u, priv->uniform_v);
    if (priv->uniform_y < 0 || priv->uniform_u < 0 || priv->uniform_v < 0) {
        MNP_LOGE_ERR("GL", "gl.uniform_not_found names=tex_y,tex_u,tex_v reason=optimized_out");
        char log[1024];
        glGetProgramInfoLog(priv->shader_program, sizeof(log), NULL, log);
        MNP_LOGE_ERR("GL", "gl.program_info_log log=%s", log);
    }
    mnp_startup_c_tick("gl_sh_p1_yuv420p");   // 惰性：此时间戳是"首次使用时刻"，非 init 内
    return 0;
}

// 【惰性编译 blit 程序 + 专用几何】降分辨率渲染（MNP_RENDER_SCALE>=2）
// 才用得到，默认播放根本不进入。-a 之前它蹭了三平面程序已编译好的同一份
// 顶点着色器（驱动着色器缓存），实测 0ms；三平面程序改成惰性后它变成冷编译
// ~125ms——所以必须一起挪到首次使用时。失败就关掉降分辨率：视频直接画到默认
// FB（本帧画面会丢一帧，下一帧起恢复正常）。
int gl_ensure_blit_program(GlRendererPriv* priv) {
    if (priv->shader_blit_ && priv->blit_vao_) return 0;
    if (priv->blit_prog_failed) return -1;

    GLuint blit_prog = 0;   // 同样先试二进制缓存（冷编译 ~125ms）
    if (progbin_build(priv, "p2_blit", vertex_shader_src, blit_fragment_shader_src,
                      &blit_prog) < 0) {
        MNP_LOGW_ERR("GL", "gl.blit_program_failed step=link action=disable_render_scale");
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

    GL_LOGI("gl.blit_program_linked blit_tex=%d mode=lazy_at_first_fbo_frame",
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
    // 色彩管理 uniform（NV12/P010 程序）
    priv->uniform_yuv2rgb_nv12 = glGetUniformLocation(priv->shader_program_nv12, "yuv2rgb");
    priv->uniform_y_off_nv12 = glGetUniformLocation(priv->shader_program_nv12, "y_off");
    priv->uniform_y_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "y_scale");
    priv->uniform_c_off_nv12 = glGetUniformLocation(priv->shader_program_nv12, "c_off");
    priv->uniform_c_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "c_scale");
    priv->uniform_bit_scale_nv12 = glGetUniformLocation(priv->shader_program_nv12, "bit_scale");
    // 后处理 uniform（NV12/P010 程序）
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
    GL_LOGI("gl.nv12_program_linked tex_y=%d tex_uv=%d uv_swap=%d",
            priv->uniform_y_nv12, priv->uniform_uv, priv->uniform_uv_swap);
}

// 【回收异步编译】首帧真要用双平面程序之前调一次。
// glGetProgramiv(GL_LINK_STATUS) 是链接命令的依赖查询，驱动必须在这里等编译
// 结束——这是唯一的安全同步点。之所以还能省时间：发射命令之后主线程回到
// gl_init → decoder_init → ass_init → 首帧解码，这些 CPU 工作与驱动的编译
// 线程并行，nv12 的 ~200ms 因此离开关键路径。
// 失败（编译/链接报错）只让视频层静默，不影响窗口与 OSD 存活。
int gl_ensure_nv12_resolved(GlRendererPriv* priv) {
    if (!priv->nv12_pending) return priv->nv12_prog_failed ? -1 : 0;
    priv->nv12_pending = 0;
    GLint ok = 0;
    glGetProgramiv(priv->shader_program_nv12, GL_LINK_STATUS, &ok);
    if (!ok) {
        char info_log[512];
        glGetProgramInfoLog(priv->shader_program_nv12, 512, NULL, info_log);
        MNP_LOGE_ERR("GL", "gl.nv12_program_link_failed stage=resolve log=%s", info_log);
        glDeleteProgram(priv->shader_program_nv12);
        priv->shader_program_nv12 = 0;
        priv->nv12_prog_failed = 1;
        return -1;
    }
    gl_bind_nv12_uniforms(priv);
    /* 异步路径链接成功的地方——支持并行编译的驱动（WSLg/Mesa）也要能存缓存 */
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
        int can_map = 1;
        // 等 GPU 消费完上一轮该槽的数据（最多等 1 秒）
        if (fence) {
            GLenum waited = glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
            glDeleteSync(fence);
            priv->pbo_fence[plane][ring] = 0;
            if (waited != GL_ALREADY_SIGNALED && waited != GL_CONDITION_SATISFIED) {
                can_map = 0;
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            }
        }
        if (can_map) {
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
    }

    // 同步直接上传（用 stride 跳过 padding）。GL_UNPACK_ROW_LENGTH 的单位是
    // 纹素（像素）而非字节，每行纹素数 = 字节 stride / bpp（与 mnp_render.cpp
    // 上传口径一致）；直接传字节 stride 在 16-bit 平面上会把行间距放大 bpp 倍。
    glPixelStorei(GL_UNPACK_ROW_LENGTH, bpp > 0 ? src_stride / bpp : 0);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tex_w, tex_h, data_fmt, data_type, src);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

// 【方案1】确保纹理/PBO 配置与目标帧一致（供零拷贝路径与常规上传共用）
// ten_bit: 1=10-bit 纹理（R16/RG16），0=8-bit（R8/RG8）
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
    GL_LOGI("gl.frame_config_changed old=%dx%d_%s new=%dx%d_%s action=recreate_resources",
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
        GL_LOGI("gl.textures_created fmt=P010 y=%dx%d uv=%dx%d y_fmt=R16 uv_fmt=RG16 pbo_planes=2",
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
        GL_LOGI("gl.textures_created fmt=NV12 y=%dx%d uv=%dx%d y_fmt=R8 uv_fmt=RG8 pbo_planes=2",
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
        GL_LOGI("gl.textures_created fmt=YUV420P10 y=%dx%d u=%dx%d v=%dx%d plane_fmt=R16 pbo_planes=3",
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
        GL_LOGI("gl.textures_recreated fmt=YUV420P y=%dx%d u=%dx%d v=%dx%d plane_fmt=R8 pbo_planes=3",
                priv->width, priv->height, priv->width/2, priv->height/2, priv->width/2, priv->height/2);
    }
    // 【启动分段计时】纹理/PBO 首建耗时（配置变化时重建会重复打点，正常仅一次）
    mnp_startup_c_tick("gl_tex_pbo_create");
    // 【根治的一半：把静默变响】本线程没有当前上下文时 glGenTextures/glGenBuffers
    // 返回 0 且**不置 GL error**，于是 texture_y 恒为 0 → 上面的守卫每帧都判"配置变了"、
    // 反复销毁重建（实测 14s 内 379 次），而画面其实一片黑却无任何提示。这里只警告一次，
    // 因为"黑屏 + 无报错"是所有缺陷里最难查的一类。
    if (!priv->texture_y) {
        static int warned = 0;
        if (!warned) {
            warned = 1;
            MNP_LOGE_ERR("GL", "gl.texture_create_failed reason=no_current_gl_context "
                         "effect=video_black_recreate_loop fix=create_on_render_thread");
        }
    }
}

// 【GpuApi 适配】公开接口扩 ten_bit（interop 路径支持 8-bit NV12 / 10-bit P010）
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
        MNP_LOGE_ERR("GL", "gl.interop_unavailable reason=wgl_dx_interop_functions_missing");
        return 0;
    }
    return 1;
}

// ─────────────────────────────────────────────────────
// D3D11VA interop 零拷贝（WGL_NV_DX_interop2）
// 调用序：mnp_d3d11_copy_to_shared（D3D 半边：解码器 slice → 可共享
// standalone 纹理，keyed mutex 已释放）→ wglDXRegisterObjectNV 注册为单个
// GL 纹理（纹理实例变化时重注册）→ wglDXLockObjectsNV 锁定 → gl_render
// 用 interop 程序绘制 → gl_interop_after_render 解锁。
// 返回 0 成功（调用方随后 render()），-1 失败（调用方降级 sync CPU 回读）。
// ─────────────────────────────────────────────────────
// 注册一个平面：建 GL 纹理名 → 设采样参数 → wglDXRegisterObjectNV。
// 纹理名须由 glGenTextures 产生且**不预分配存储**（存储由驱动在注册时从
// DX 资源映射）；hObject 规范类型是 IDXGIResource*。
void gl_interop_after_render(GlRendererPriv* priv);

static int dx_register_plane(GlRendererPriv* priv, void* dxgi, GLuint* out_tex,
                             void** out_obj, const char* tag) {
    *out_tex = 0;
    *out_obj = NULL;
    if (!dxgi) {
        MNP_LOGE_ERR("GL", "gl.interop_register_failed plane=%s reason=dxgi_resource_missing", tag);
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
        MNP_LOGE_ERR("GL", "gl.interop_register_failed plane=%s gle=0x%x wle=0x%lx",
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
            MNP_LOGE_ERR("GL", "gl.interop_open_failed step=wgl_dx_open_device");
            return -1;
        }
        MNP_LOGI_OUT("GL", "gl.interop_opened path=zero_copy_d3d11va");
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
        GL_LOGI("gl.interop_registered w=%d h=%d fmt=%s y_tex=%u uv_tex=%u", w, h,
                priv->frame_is_interop_10bit ? "P010" : "NV12",
                (unsigned)priv->interop_tex_y, (unsigned)priv->interop_tex_uv);
    }

    // ④ 锁定两个平面（GL 侧获取各自 keyed mutex）→ 供本帧 render 采样。
    // 顺序与 D3D 侧 AcquireSync 一致（Y 先），避免交叉等待。
    void* objs[2] = { priv->dx_reg_obj_y, priv->dx_reg_obj_uv };
    if (!g_fn_dx_lock(priv->dx_gl_dev, 2, objs)) {
        static int seen = 0, sup = 0; static time_t last = 0;
        if (gl_err_should_log(&seen, &sup, &last, 0)) {
            MNP_LOGE_ERR("GL", "gl.interop_lock_failed step=wgl_dx_lock_objects "
                         "seen=%d suppressed=%d", seen, sup);
            sup = 0;
        }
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
                MNP_LOGD_ERR("GL", "gl.interop_probe plane=%s tex=%u size=%dx%d bits_r=%d bits_g=%d",
                             p == 0 ? "Y" : "UV", (unsigned)texs[p], v[0], v[1], v[2], v[3]);
            }
            glBindTexture(GL_TEXTURE_2D, 0);
        }
    }
    return 0;
}

// gl_render 视频绘制完成后解锁（释放 keyed mutex 给下一帧 D3D 写入）
void gl_interop_after_render(GlRendererPriv* priv) {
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
// 【性能对打】UI 位图脏标志入口（管线在位图内容变化时置 1）
// 单窗口假设（与 一致）：文件级 priv 指针在 gl_init 时登记
static GlRendererPriv* g_mnp_gl_priv = NULL;

// ──gl_init 拆出的五段（只搬不改：段为原 4 缩进顶层语句，逐字迁移；
//   int 段的 return -1 错误路径原样保留，结尾补 return 0 落回主流程）──

static void gl_init_parse_switches(GlRendererPriv* priv) {
    // 默认色彩参数（BT.601/limited/SDR，旧行为；首帧上传时按流标记更新）
    priv->frame_color_space = MNP_CSP_BT601;
    priv->frame_color_range = MNP_RANGE_LIMITED;
    priv->frame_color_trc = MNP_TRC_SDR;
    priv->csp_logged = -1;   // 首个真正生效的色彩参数必须被说出来

    // MNP_TONEMAP：HDR（PQ/HLG）源 tone mapping，默认自动启用（HDR 源生效）；
    // =0 关闭。SDR 源不受影响。
    {
        const char* tm = mnp_env("MNP_TONEMAP");
        if (!tm || tm[0] == '\0' || strcmp(tm, "0") != 0) {
            priv->tonemap_enabled = 1;
        }
    }

    // MNP_TONEMAP_CURVE：HDR tone mapping 曲线。默认 bt2390（既有行为）；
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
        GL_LOGI("gl.setting_applied name=MNP_TONEMAP_CURVE curve=%d", priv->tm_curve);
    }

    // MNP_PEAK_EST：无 MaxCLL 的 PQ 源用 64x36 probe + 直方图估峰值，
    // 默认开；=0 关（回退到"按 10000nits 归一化"的旧行为）。只影响 PQ 源。
    {
        const char* pe = mnp_env("MNP_PEAK_EST");
        priv->peak_est_enabled = !(pe && pe[0] == '0');
        mnp_peak_est_reset(&priv->peak_est);
        GL_LOGI("gl.setting_applied name=MNP_PEAK_EST state=%s",
                priv->peak_est_enabled ? "on" : "off");
    }

    // MNP_SCALER=2pass：两遍可分离（亮度）替代单遍 lanczos2/lanczos3；默认单遍。
    {
        const char* sc = mnp_env("MNP_SCALER");
        priv->scale_2pass_enabled = (sc && strcmp(sc, "2pass") == 0) ? 1 : 0;
        GL_LOGI("gl.setting_applied name=MNP_SCALER mode=%s",
                priv->scale_2pass_enabled ? "2pass_luma" : "single_pass");
    }
    // HDR 直通只在 D3D11 实现；GL 上显式说明，避免“开关没生效”
    {
        const char* hp = mnp_env("MNP_HDR_PASSTHROUGH");
        if (hp && hp[0] == '1') {
            MNP_LOGW_ERR("GL", "gl.setting_ignored name=MNP_HDR_PASSTHROUGH "
                         "reason=d3d11_only fallback=tone_map_to_sdr");
        }
    }

    // MNP_DOWNSCALE：降分辨率渲染。=1 强制半分辨率；=0 强制关；
    // 未设=自动（管线按渲染瓶颈自适应切换，见 async_pipeline）
    priv->render_scale_ = 0;
    {
        const char* ds = mnp_env("MNP_DOWNSCALE");
        if (ds && strcmp(ds, "1") == 0) {
            priv->render_scale_ = 2;
            GL_LOGI("gl.setting_applied name=MNP_DOWNSCALE state=forced_on");
        }
    }

    // MNP_SHARP：亮度锐化开关。=1/on/true → 0.5；或直接给强度值（0~2）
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
                GL_LOGI("gl.setting_applied name=MNP_SHARP amount=%.2f",
                        priv->sharpen_amount);
            }
        }
    }

    // MNP_SCALE：缩放算法。lanczos/1 → lanczos2；
    // bilinear/0/未设置 → GL_LINEAR（零额外开销）。
    // 亮度 lanczos2 放大/缩小都生效（sampleYLuma 按 scale_ratio 扩核宽，
    // 缩小时最多 8 taps 抗混叠）；色度只在放大时 lanczos2，缩小时保持
    // bilinear（sampleChroma 在 scale_ratio < 1 处直接返回线性采样）。
    {
        const char* sc = mnp_env("MNP_SCALE");
    // MNP_GAMUT：0=关（现状）1=2020->709 矩阵+裁剪（默认）2=矩阵+保亮度色域压缩
    {
        const char* gm = mnp_env("MNP_GAMUT");
        priv->gamut_mode_enabled = (gm && gm[0]) ? atoi(gm) : 1;
        if (priv->gamut_mode_enabled < 0 || priv->gamut_mode_enabled > 2) {
            priv->gamut_mode_enabled = 1;
        }
        GL_LOGI("gl.setting_applied name=MNP_GAMUT mode=%d", priv->gamut_mode_enabled);
    }

        // MNP_SCALE=lanczos3 → 亮度走 lanczos3（6x6 taps，仅放大）
        if (sc && strcmp(sc, "lanczos3") == 0) {
            priv->scale_lanczos3_enabled = 1;
            priv->scale_lanczos_enabled = 1;
        }
        const char* smh = mnp_env("MNP_SCALE_MAXH");
        priv->scale_max_h = (smh && smh[0]) ? atoi(smh) : 1080;
        if (sc && sc[0] && strcmp(sc, "0") != 0 && strcmp(sc, "bilinear") != 0) {
            priv->scale_lanczos_enabled = 1;
            GL_LOGI("gl.setting_applied name=MNP_SCALE mode=lanczos2 value=%s", sc);
        }
    }

    // MNP_DITHER：8-bit 输出有序抖动，默认开；=0 关（同轮 A/B / 回退）。
    {
        const char* dt = mnp_env("MNP_DITHER");
        priv->dither_enabled = !(dt && dt[0] == '0');
        GL_LOGI("gl.setting_applied name=MNP_DITHER state=%s",
                priv->dither_enabled ? "on" : "off");
    }
    // MNP_LINEAR_LIGHT：亮度域线性缩放（gamma 解码→加权→再编码），默认关。
    {
        const char* ll = mnp_env("MNP_LINEAR_LIGHT");
        priv->linear_light_enabled = (ll && ll[0] && ll[0] != '0');
        GL_LOGI("gl.setting_applied name=MNP_LINEAR_LIGHT state=%s",
                priv->linear_light_enabled ? "on" : "off");
    }

    // MNP_DEBAND：梯度门控抖动（平坦区保抖动、细节区抑制），默认开；=0 关。
    {
        const char* db = mnp_env("MNP_DEBAND");
        priv->deband_enabled = !(db && db[0] == '0');
        GL_LOGI("gl.setting_applied name=MNP_DEBAND state=%s",
                priv->deband_enabled ? "on" : "off");
    }
    // MNP_CHROMA：色度上采样。cr/catmull → Catmull-Rom（默认）；
    // 0/bilinear → 硬件双线性。
    {
        const char* cr = mnp_env("MNP_CHROMA");
        // 默认 Catmull-Rom；MNP_CHROMA=0/bilinear 强制关
        priv->chroma_cr_enabled = !(cr && cr[0] &&
                                   (strcmp(cr, "0") == 0 || strcmp(cr, "bilinear") == 0));
        const char* cm = mnp_env("MNP_CHROMA_MAXH");
        priv->chroma_max_h = (cm && cm[0]) ? atoi(cm) : 1080;
        GL_LOGI("gl.setting_applied name=MNP_CHROMA mode=%s",
                priv->chroma_cr_enabled ? "catmull_rom" : "bilinear");
    }
}

static int gl_init_create_textures(GlRendererPriv* priv, int width, int height) {
    // 创建 YUV 纹理（默认三平面 YUV420P；收到 NV12/P010 帧时按需重建为对应配置）
    priv->texture_y = create_plane_texture(GL_R8, width, height, GL_RED, GL_UNSIGNED_BYTE);
    priv->texture_u = create_plane_texture(GL_R8, width / 2, height / 2, GL_RED, GL_UNSIGNED_BYTE);
    priv->texture_v = create_plane_texture(GL_R8, width / 2, height / 2, GL_RED, GL_UNSIGNED_BYTE);

    GL_LOGI("gl.yuv_textures_created y=%dx%d u=%dx%d v=%dx%d",
            width, height, width/2, height/2, width/2, height/2);
    
    // 【创建 per-image 字幕纹理数组】
    priv->max_subtitle_textures = 10;  // 最多支持 10 个 img 碎片
    priv->subtitle_textures = (GLuint*)calloc(priv->max_subtitle_textures, sizeof(GLuint));
    // 测试钩子：伪造字幕纹理数组分配失败（默认关），覆盖 calloc 失败→回收路径。
    {
        const char* ga = mnp_env("MNP_FAKE_GL_TEX_ALLOC_FAIL");
        if (ga && ga[0] && ga[0] != '0') {
            free(priv->subtitle_textures);
            priv->subtitle_textures = NULL;
        }
    }
    if (!priv->subtitle_textures) {
        MNP_LOGE_ERR("GL", "gl.subtitle_texture_alloc_failed reason=oom");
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
    GL_LOGI("gl.subtitle_textures_created count=%d", priv->max_subtitle_textures);
    
    return 0;
}

static int gl_init_build_nv12_program(GlRendererPriv* priv) {
    // 【定靶计时】各 program 编译+链接耗时（MNP_STARTUP_PROFILE 未设时零开销）
    mnp_startup_c_tick("gl_sh_begin");
    // 三平面 yuv420p 程序（原 266ms 最大单项）与 blit 程序
    //（含专用几何，冷编译 ~125ms）都不在 init 期编译：前者等首次画 CPU 帧、
    // 后者等首次用降分辨率 FBO。硬解零拷贝片源两个都不会用到。
    // 【NV12 双平面着色器】编译与链接（供 NV12/NV21/P010 帧与 interop 使用）
    // 首帧必用，惰性化无效（省不掉，只是从 init 挪到首帧）；能省的是
    // **让它和 decoder_init 重叠**：支持平行编译的驱动上先发射命令、不查状态，
    // 到首帧再回收（见 gl_ensure_nv12_resolved）。不支持则退回原来的同步写法。
    int nv12_from_cache = 0;
    {   /* 命中二进制就整段跳过（连异步发射也不用），省掉本机 ~220ms 冷编译 */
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
        GL_LOGI("gl.context_info version=%s parallel_shader_compile=%s",
                (const char*)glGetString(GL_VERSION), async_nv12 ? "yes" : "no");
        if (async_nv12) {
            nv12_vert = compile_shader_nowait(GL_VERTEX_SHADER, vertex_shader_src);
            nv12_frag = compile_shader_nowait(GL_FRAGMENT_SHADER, fragment_shader_nv12_src);
        } else {
            nv12_vert = compile_shader(GL_VERTEX_SHADER, vertex_shader_src);
            nv12_frag = compile_shader(GL_FRAGMENT_SHADER, fragment_shader_nv12_src);
            if (!nv12_vert || !nv12_frag) {
                MNP_LOGE_ERR("GL", "gl.nv12_program_build_failed step=compile");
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
            GL_LOGI("gl.nv12_compile_issued mode=async action=resolve_at_first_frame");
        } else {
            GLint nv12_link_ok = 0;
            glGetProgramiv(priv->shader_program_nv12, GL_LINK_STATUS, &nv12_link_ok);
            if (!nv12_link_ok) {
                char info_log[512];
                glGetProgramInfoLog(priv->shader_program_nv12, 512, NULL, info_log);
                MNP_LOGE_ERR("GL", "gl.nv12_program_link_failed stage=init log=%s", info_log);
                glDeleteProgram(priv->shader_program_nv12);
                priv->shader_program_nv12 = 0;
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
    // 【Step 1: 准备字幕 Shader】先试二进制缓存
    GLuint subtitle_prog = 0;
    if (progbin_build(priv, "p4_subtitle", vertex_shader_src,
                      subtitle_fragment_shader_src, &subtitle_prog) < 0) {
        MNP_LOGE_ERR("GL", "gl.subtitle_program_build_failed");
        return -1;
    }
    priv->subtitle_shader_program = subtitle_prog;
    GL_LOGI("gl.subtitle_program_ready id=%u",
            priv->subtitle_shader_program);

    // 获取字幕着色器 uniform 位置
    priv->subtitle_uniform_text_texture = glGetUniformLocation(priv->subtitle_shader_program, "textTexture");
    priv->subtitle_uniform_text_color = glGetUniformLocation(priv->subtitle_shader_program, "textColor");
    
    GL_LOGI("gl.subtitle_uniform_locations text_texture=%d text_color=%d",
            priv->subtitle_uniform_text_texture, priv->subtitle_uniform_text_color);
    
    mnp_startup_c_tick("gl_sh_p4_subtitle");
        // 【OSD专用Shader】先试二进制缓存
    GLuint osd_prog = 0;
    if (progbin_build(priv, "p5_osd", osd_vertex_shader_src,
                      osd_fragment_shader_src, &osd_prog) < 0) {
        MNP_LOGE_ERR("GL", "gl.osd_program_build_failed");
        return -1;
    }
    priv->osd_shader_program = osd_prog;
    GL_LOGI("gl.osd_program_ready id=%u", priv->osd_shader_program);
    mnp_startup_c_tick("gl_shaders");   // init 期 3 个 program 完成（三平面/blit 已改惰性，见 -a/b）
    // init 期就把计数打出来：门禁是"首帧一到就杀进程"的，等不到收尾那行
    GL_LOGI("gl.progbin_stats hit=%d miss=%d reject=%d enabled=%d",
            priv->progbin_hits, priv->progbin_misses, priv->progbin_rejects, priv->progbin_ok);

    // 获取 OSD Shader uniform 位置
    priv->osd_uniform_texture = glGetUniformLocation(priv->osd_shader_program, "osdTexture");
    GL_LOGI("gl.osd_uniform_locations osd_texture=%d", priv->osd_uniform_texture);
    
    return 0;
}

static void gl_init_create_vao(GlRendererPriv* priv) {
    // 【关键修复】创建 VAO 和 VBO（现代 OpenGL 必需）
    // 属性位置由 vertex_shader_src 的 layout(location=0/1) 显式钉死，与下面
    // glVertexAttribPointer 的索引一一对应——所以建 VAO 前无需 glUseProgram
    // 某个 program（三平面程序已不在 init 期编译，这里也没有 program 可绑）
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

    GL_LOGI("gl.vao_vbo_created");
}

static int gl_init(void* ctx, void* gl_host, int width, int height) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

    // 测试钩子：在碰任何 GL 调用前强制初始化失败（默认关）。
    // 覆盖"后端入口失败 → 上层回收 api/priv → 状态可重试"路径；不造壳、不 stub 驱动。
    {
        const char* gf = mnp_env("MNP_FAKE_GL_INIT_FAIL");
        if (gf && gf[0] && gf[0] != '0') {
            MNP_LOGE_ERR("GL", "gl.init.failed step=entry reason=injected MNP_FAKE_GL_INIT_FAIL");
            return -1;
        }
    }

    g_mnp_gl_priv = priv;                  // 【性能对打】脏标志入口登记
    priv->osd_upload_dirty_ = 1;           // 首帧必须上传
    priv->progress_upload_dirty_ = 1;
    priv->bsub_upload_dirty_ = 1;

    // GL 上下文由窗口系统（IWindowSystem）创建并持有；
    // 此处只接宿主包（swap/interval/drawable/proc），不再 SDL_GL_CreateContext
    if (!gl_host) {
        MNP_LOGE_ERR("GL", "gl.init.failed step=host reason=gl_host_missing");
        return -1;
    }
    priv->host = *(MnpGlHost*)gl_host;
    if (priv->host.set_swap_interval && priv->host.impl) {
        // 【关键修复】设置垂直同步，防止黑屏闪烁（原 SDL_GL_SetSwapInterval(1)）
        priv->host.set_swap_interval(priv->host.impl, 1);
        GL_LOGI("gl.vsync_enabled");
    }
    mnp_startup_c_tick("gl_context");

    // 打印 OpenGL 版本信息
    const char* version = (const char*)glGetString(GL_VERSION);
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    const char* renderer_str = (const char*)glGetString(GL_RENDERER);
    snprintf(priv->renderer_name_, sizeof(priv->renderer_name_), "%s",
             renderer_str ? renderer_str : "");
    GL_LOGI("gl.context version=%s vendor=%s renderer=%s",
            version ? version : "Unknown", vendor ? vendor : "Unknown",
            renderer_str ? renderer_str : "Unknown");

    // program 二进制缓存的前提是驱动真的能产出/消费二进制：
    // ARB_get_program_binary 在列 **且** GL_NUM_PROGRAM_BINARY_FORMATS>0（扩展在而
    // 格式数为 0 = 驱动拒绝使用二进制）。本机 Intel 驱动已证明没有
    // GL_KHR_parallel_shader_compile（#8 标了完成但在这块卡上从未生效），
    // 所以能力必须在写任何缓存代码之前打成一行，不在就把立项关掉。
    {
#ifndef GL_NUM_PROGRAM_BINARY_FORMATS
#define GL_NUM_PROGRAM_BINARY_FORMATS 0x87FE
#endif
        GLint nfmt = -1;
        const int has_gpb = gl_ext_supported("GL_ARB_get_program_binary");
        const int has_loader = gl_ext_supported("GL_EXT_shader_binary_loader_fallback");
        glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &nfmt);
        GL_LOGI("gl.progbin_capability arb_get_program_binary=%d loader_fallback=%d formats=%d",
                has_gpb, has_loader, (int)nfmt);
    }
    progbin_init(priv);   // 能力+开关+目录定完，后面每个 program 走它
    
    priv->width = width;
    priv->height = height;

    // 默认色彩参数 + 全部 MNP_* 渲染开关解析迁至 gl_init_parse_switches。
    gl_init_parse_switches(priv);

    // YUV/字幕纹理创建迁至 gl_init_create_textures（-1=失败）。
    if (gl_init_create_textures(priv, width, height) < 0) return -1;

    // NV12 程序（二进制缓存/异步发射/同步链接）迁至 gl_init_build_nv12_program。
    if (gl_init_build_nv12_program(priv) < 0) return -1;

    // 字幕/OSD 程序与 uniform 接线迁至 gl_init_build_overlay_programs。
    if (gl_init_build_overlay_programs(priv) < 0) return -1;

    // 全屏 VAO/VBO 创建迁至 gl_init_create_vao。
    gl_init_create_vao(priv);


    GL_LOGI("gl.initialized w=%d h=%d", width, height);
    mnp_startup_c_tick("gl_init_done");
    return 0;
}

// 【上传视频帧到 GPU 纹理】
// 【方案2+方案3】按帧格式分支：NV12/NV21 两平面(R8+RG8) / P010 两平面(R16+RG16) /
// YUV420P10 三平面(R16×3) / YUV420P 三平面(R8×3)，上传统一走 PBO 三缓冲异步路径
// 10-bit 帧零 CPU 转换直通：数据在 16-bit 高位，shader 归一化采样无需降位深
static int gl_upload_frame(void* ctx, const GpuVideoFrame* frame) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!priv || !frame || !frame->planes[0]) return -1;
    priv->frame_is_interop = 0;  // CPU 上传路径接管本帧（退出 interop 双纹理路径）

    static int upload_ticked = 0;
    if (!upload_ticked) {
        upload_ticked = 1;
        mnp_startup_c_tick("gl_first_upload");
    }

    static int frame_count = 0;
    if (frame_count < 5) {
        GL_LOGI("gl.frame_upload n=%d fmt=%s w=%d h=%d stride=%d,%d,%d",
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

    // 按帧标记选择 YUV→RGB 矩阵与值域展开参数（含 TRC，HDR tone mapping 判定）
    gl_set_colorspace(priv, frame->color_space, frame->color_range, frame->color_trc);

    if (is_p010 || priv->frame_is_nv12) {
        if (!priv->texture_y || !priv->texture_uv) return -1;
    } else if (!priv->texture_y || !priv->texture_u || !priv->texture_v) {
        return -1;
    }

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
    return glGetError() == GL_NO_ERROR ? 0 : -1;
}

// 确保降分辨率 FBO 存在且尺寸匹配（尺寸变化时重建）


// 【清理资源】
static void gl_destroy(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

#ifdef _WIN32
    // interop 资源（注册对象/GL 纹理/WGL 设备/D3D 半边实例）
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
    if (priv->bsub_tex_) glDeleteTextures(1, &priv->bsub_tex_);
    
    if (priv->shader_program) glDeleteProgram(priv->shader_program);
    if (priv->shader_program_nv12) glDeleteProgram(priv->shader_program_nv12);  // 清理 NV12 着色器
    if (priv->subtitle_shader_program) glDeleteProgram(priv->subtitle_shader_program);  // 清理字幕着色器
    if (priv->osd_shader_program) glDeleteProgram(priv->osd_shader_program);  // 清理OSD着色器
    // 清理降分辨率 FBO 与 blit 着色器/几何
    if (priv->shader_blit_) glDeleteProgram(priv->shader_blit_);
    if (priv->blit_vbo_pos_) glDeleteBuffers(1, &priv->blit_vbo_pos_);
    if (priv->blit_vbo_tex_) glDeleteBuffers(1, &priv->blit_vbo_tex_);
    if (priv->blit_vao_) glDeleteVertexArrays(1, &priv->blit_vao_);
    if (priv->fbo_tex_) glDeleteTextures(1, &priv->fbo_tex_);
    if (priv->fbo_) glDeleteFramebuffers(1, &priv->fbo_);
    // 【W-⑫-b】烧机草稿 FBO（只在 MNP_FILL_BURN>1 时存在）
    if (priv->burn_tex_) glDeleteTextures(1, &priv->burn_tex_);
    if (priv->burn_fb_) glDeleteFramebuffers(1, &priv->burn_fb_);
    // 峰值估计 probe 目标
    if (priv->probe_tex_) glDeleteTextures(1, &priv->probe_tex_);
    if (priv->probe_fbo_) glDeleteFramebuffers(1, &priv->probe_fbo_);
    // 两遍 scaler 资源
    if (priv->hscale_prog_) glDeleteProgram(priv->hscale_prog_);
    if (priv->hscale_vbo_) glDeleteBuffers(1, &priv->hscale_vbo_);
    if (priv->hscale_vao_) glDeleteVertexArrays(1, &priv->hscale_vao_);
    if (priv->h_tex_) glDeleteTextures(1, &priv->h_tex_);
    if (priv->h_fbo_) glDeleteFramebuffers(1, &priv->h_fbo_);
    // 视频 pass 的 GPU 计时查询对象
    if (priv->dq_state_ == 1) glDeleteQueries(8, priv->dq_ids_);
    // GL 上下文归窗口系统所有，此处不再 SDL_GL_DeleteContext

    // 缓存计数：门禁 bench/verify_p48b_shadercache.sh 读这一行判命中/回退
    GL_LOGI("gl.progbin_stats hit=%d miss=%d reject=%d enabled=%d dir=%s",
            priv->progbin_hits, priv->progbin_misses, priv->progbin_rejects,
            priv->progbin_ok, priv->progbin_dir[0] ? priv->progbin_dir : "-");

    free(priv);
    GL_LOGI("gl.destroyed");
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

// 设置窗口缩放模式
static void gl_set_view_mode(void* ctx, int mode) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (mode < 0) mode = 0;
    if (mode > 2) mode = 2;
    if (priv->view_mode != mode) {
        priv->view_mode = mode;
        GL_LOGI("gl.view_mode mode=%s", viewModeName(mode));
    }
}

// 截图：后备帧 → PPM（行序翻转）。调用方需在 swap 前调用
// 并提供 drawable 尺寸（GL 上下文可能不在当前线程 current）
static int gl_save_screenshot(void* ctx, const char* path, int w, int h) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    (void)priv;
    if (!path || w <= 0 || h <= 0) {
        return -1;
    }
    uint8_t* pixels = (uint8_t*)malloc((size_t)w * h * 3);
    if (!pixels) {
        MNP_LOGE_ERR("GL", "gl.screenshot_failed reason=oom w=%d h=%d", w, h);
        return -1;
    }
    // 【修复】奇数宽时 GL 默认 4 字节行对齐会越界写（同 dumpFrameIfNeeded）
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, pixels);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    FILE* f = fopen(path, "wb");
    if (!f) {
        MNP_LOGE_ERR("GL", "gl.screenshot_failed step=fopen path=%s reason=%s",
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

// 位图字幕层绘制（PGS/VobSub 合成画布）：全屏 RGBA 纹理，独立纹理与脏标志。
// 几何口径：画布已是 drawable 全屏像素，直接铺满 NDC [-1,1]^2（与 OSD 同着色器/混合）。
static void gl_render_bitmap_sub(void* ctx, unsigned char* bitmap_data,
                                 int bitmap_width, int bitmap_height,
                                 int video_width, int video_height) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    (void)video_width;
    (void)video_height;
    if (!bitmap_data || !priv->osd_shader_program ||
        bitmap_width <= 0 || bitmap_height <= 0) {
        return;
    }
    glUseProgram(priv->osd_shader_program);
    glBindVertexArray(priv->vao);

    if (priv->bsub_tex_ == 0 || priv->bsub_tex_w_ != bitmap_width ||
        priv->bsub_tex_h_ != bitmap_height) {
        if (priv->bsub_tex_ == 0) glGenTextures(1, &priv->bsub_tex_);
        glBindTexture(GL_TEXTURE_2D, priv->bsub_tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->bsub_tex_w_ = bitmap_width;
        priv->bsub_tex_h_ = bitmap_height;
        priv->bsub_upload_dirty_ = 1;   // 新纹理内容未定义：必须上传
    } else {
        glBindTexture(GL_TEXTURE_2D, priv->bsub_tex_);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    if (priv->bsub_upload_dirty_) {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap_width, bitmap_height,
                        GL_RGBA, GL_UNSIGNED_BYTE, bitmap_data);
        priv->bsub_upload_dirty_ = 0;
    }

    const GLfloat vertices[] = {
        -1.0f, -1.0f,
         1.0f, -1.0f,
         1.0f,  1.0f,
        -1.0f,  1.0f
    };
    const GLfloat texcoords[] = {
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
    glBindTexture(GL_TEXTURE_2D, priv->bsub_tex_);
    glUniform1i(priv->osd_uniform_texture, 0);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_BLEND);
}

// 底部进度条绘制（与 OSD 同管线，条带位于屏幕底部）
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

// 频谱条绘制：位图贴到左下角（进度条上方）。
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

// 统一覆盖层合成入口（GpuApi::draw_overlay_layer 的 GL 实现）：
// 纯搬移——只按 slot 分派到既有的 osd/progress/spectrum 三个实现体，
// 不改动混合公式、绘制顺序、几何与脏区语义；入参原样透传。
// slot: 0=OSD 顶栏 1=进度条 2=频谱（与 draw_rgba_layer 同族编号）。
static void gl_draw_overlay_layer(void* ctx, int slot, const unsigned char* bitmap,
                                  int bitmap_w, int bitmap_h, int video_w, int video_h,
                                  int dirty) {
    switch (slot) {
    case 0:
        gl_set_osd_upload(dirty);
        gl_render_osd(ctx, (unsigned char*)bitmap, bitmap_w, bitmap_h, video_w, video_h);
        break;
    case 1:
        gl_set_progress_upload(dirty);
        gl_render_progress(ctx, (unsigned char*)bitmap, bitmap_w, bitmap_h,
                           video_w, video_h);
        break;
    case 2:
        gl_render_spectrum(ctx, (unsigned char*)bitmap, bitmap_w, bitmap_h,
                           video_w, video_h);
        break;
    case 3:
        // 位图字幕层（PGS/VobSub 合成画布）：全屏 RGBA，脏区语义与 OSD/进度条一致
        if (g_mnp_gl_priv) g_mnp_gl_priv->bsub_upload_dirty_ = dirty;
        gl_render_bitmap_sub(ctx, (unsigned char*)bitmap, bitmap_w, bitmap_h,
                             video_w, video_h);
        break;
    default:
        break;
    }
}

static int gl_take_fault(void* ctx, char* buf, int n) {
    GlRendererPriv* p = (GlRendererPriv*)ctx;
    if (!p || !p->device_lost) return 0;
    if (buf && n > 0) snprintf(buf, (size_t)n, "%s", p->fault);
    p->device_lost = 0;
    return 1;
}

GpuApi* gpu_api_create_gl(void) {    // calloc 而不是 malloc：上层到处按"槽为 NULL ⇒ 后端没这个能力"判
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
    api->set_paused = gl_set_paused;  // 【修复】设置暂停状态
    api->ensure_config = gl_ensure_config_api;          // 【方案1】纹理配置（公开接口固定 8-bit）
    api->get_video_textures = gl_get_video_textures;    // 【方案1】纹理 ID 查询
    api->set_colorspace = gl_set_colorspace;            // 色彩空间/值域（interop 路径）
    api->set_view_mode = gl_set_view_mode;              // 窗口缩放模式
    api->save_screenshot = gl_save_screenshot;          // 截图（PPM）
    api->set_tonemap_peak = gl_set_tonemap_peak;        // tone mapping 峰值
    api->set_render_scale = gl_set_render_scale;        // 自适应降分辨率
    api->render_scale_supported = gl_render_scale_supported;   // 能力自证
    api->present_hw_frame = NULL;   // GL 后端不直采（它必须经 interop/回读）
    api->adapter_name = gl_get_renderer_name;   // 同一个东西，只是从 vtable 问
    api->video_pass_ms = gl_get_video_pass_ms;  // 以前上层是拿 GL 的 getter 直接读 api->priv
#ifdef _WIN32
    api->vsync_ns = mnp_win_vsync_ns;   // GL 与 D3D11 同源（DWM 合成周期）
#endif
    api->swap = NULL;   // GL 的 present 在窗口系统（WGL SwapBuffers），不走后端
    api->draw_rgba_layer = NULL;  // GL 的覆盖层仍走 gl_render_osd/progress/spectrum
    api->draw_overlay_layer = gl_draw_overlay_layer;  // 覆盖层合成统一入口（GL 分派到既有三体）
    api->interop_present = NULL;  // 非 Windows 没有这条路径（表本身已 calloc 零初始化，#92）
#ifdef _WIN32
    api->interop_present = gl_interop_present;          // D3D11VA 零拷贝
#endif
    api->destroy = gl_destroy;
    api->get_name = gl_get_name;
    api->take_fault = gl_take_fault;   // GL_CONTEXT_LOST 上报
    api->priv = priv;
    
    return api;
}
