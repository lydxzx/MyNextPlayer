// =====================================================================
// 【渲染 API】mnp_render 实现：头less 引擎 + 外部 GL 上下文绘制
//
// 引擎侧：AsyncPipeline(headless=true)——无 SDL 窗口/事件/GL 上下文，
// 渲染循环只做帧决策（PTS 对齐/丢帧，音画同步机制原样）并维护显示帧
// 快照（引用计数零拷贝共享）交外部上下文。
// 绘制侧：宿主 GL 上下文线程调用 render_frame——
//   步骤③ 性能对齐（移植 gl_renderer 同源方案）：
// - NV12/NV21 双平面直通（Y=R8 + UV 交错 RG8，shader 内 YUV→RGB）
// - YUV420P 三平面直通（Y/U/V = R8 ×3）
// - P010/R16+RG16 与 YUV420P10/R16×3（10-bit，低位数据 bit_scale×64）
//   - PBO 三缓冲异步上传（fence 保护 + GL_MAP_UNSYNCHRONIZED，失败回退
//     同步 stride 上传）——消除每帧 sws RGBA 全帧转换（4K 实测 113ms→）
//   - 其余格式回退 sws→RGBA 单纹理路径（兼容层）
//   - 信箱式按视频宽高比居中（任意宿主窗口比例不变形）
// =====================================================================
#include "control/mnp_render.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "util/thread_factory.h"

#include "pipeline/async_pipeline.h"
#include "pipeline/metrics_state.h"   // 诊断指标单一实现（与查询接口共用）
#include "control/diag_report.h"      // 脱敏诊断报告（查询/导出共用同一组装）
#include "control/mnp_control.h"
#include "control/render_engine_guard.h"
#include "core/decoder/cuda_gfx.h"   // CUDA↔GL 零拷贝

#include <SDL2/SDL.h>

#include <condition_variable>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixfmt.h>
#include <libswscale/swscale.h>
}

#ifdef _WIN32
    #include <windows.h>
    #include "render/d3d11_interop.h"
    // WGL_NV_DX_interop2：函数经 wglGetProcAddress 运行期解析，
    // 常量/原型不依赖 wglext.h（与 gl_renderer.c 同一写法）。
    #define MNP_WGL_ACCESS_READ_ONLY_NV 0x00000000
    typedef void* (WINAPI* PFN_wglDXOpenDeviceNV)(void* dx_device);
    typedef void* (WINAPI* PFN_wglDXRegisterObjectNV)(void* gl_device, void* dx_object,
                                                      unsigned int name, unsigned int type,
                                                      unsigned int access);
    typedef int (WINAPI* PFN_wglDXUnregisterObjectNV)(void* gl_device, void* object);
    typedef int (WINAPI* PFN_wglDXLockObjectsNV)(void* gl_device, int count, void** objects);
    typedef int (WINAPI* PFN_wglDXUnlockObjectsNV)(void* gl_device, int count, void** objects);
    typedef int (WINAPI* PFN_wglDXCloseDeviceNV)(void* gl_device);
    typedef const char* (WINAPI* PFN_wglGetExtensionsStringARB)(HDC dc);
#endif
#ifndef _WIN32
#define GL_GLEXT_PROTOTYPES  // 启用 OpenGL 扩展函数原型声明（与 gl_renderer.c 一致）
#include <GL/gl.h>
#include <GL/glext.h>
#include <GL/glx.h>   // glXGetCurrentContext：sink 能力查询需要判断上下文
#else
/* Windows：SDK 只带 GL 1.1 的 gl.h，GL 2.0+ 的**常量**
   （GL_COMPILE_STATUS / GL_VERTEX_SHADER / GL_FRAMEBUFFER / GL_R16 / GL_RG16
   / GL_CLAMP_TO_EDGE / GL_PIXEL_UNPACK_BUFFER …）全在
   third_party/GL/glext.h 里。原来这里只 include 加载器头
   （它给的是 gl.h + GL 3.x **函数原型**转发桩），常量一个都没有 →
   全目标构建在 mnp_render 上 20+ 条 C2065。
   正确写法与 gl_renderer.c 一致：gl.h + glext.h + 加载器三者都带，
   且 Windows 下**不定义** GL_GLEXT_PROTOTYPES——那会与加载器转发桩的
   原型并存冲突，原型统一由后者提供。 */
#include <GL/gl.h>
#include <GL/glext.h>
#include "platform/mnp_gl_loader_win32.h"  // GL 3.x 原型（转发桩由 player_core 提供）
#endif

namespace {

// ── YUV→RGB 色彩矩阵（列主序 mat3，与 gl_renderer.c 同源）──
// 推导：rgb = M * (y, cb, cr)，y∈[0,1]，cb/cr∈[-0.5,0.5]（值域展开后）
constexpr float kYuv2rgb601[9] = {
    1.0f,        1.0f,        1.0f,        // 列0：Y 贡献
    0.0f,       -0.344136f,   1.772f,      // 列1：Cb 贡献
    1.402f,     -0.714136f,   0.0f         // 列2：Cr 贡献
};
constexpr float kYuv2rgb709[9] = {
    1.0f,        1.0f,        1.0f,
    0.0f,       -0.187324f,   1.8556f,
    1.5748f,     -0.468124f,   0.0f
};
constexpr float kYuv2rgb2020[9] = {
    1.0f,        1.0f,        1.0f,
    0.0f,       -0.164553f,   1.8814f,
    1.4746f,     -0.571353f,   0.0f
};
// 值域展开参数 {y_off, y_scale, c_off, c_scale}（归一化域，与 gl_renderer 同源）
constexpr float kRange8Limited[4] = {16.0f / 255.0f, 255.0f / 219.0f,
                                     128.0f / 255.0f, 255.0f / 224.0f};
constexpr float kRange8Full[4] = {0.0f, 1.0f, 0.5f, 1.0f};
constexpr float kRange10Limited[4] = {64.0f / 1023.0f, 1023.0f / 876.0f,
                                      512.0f / 1023.0f, 1023.0f / 896.0f};
constexpr float kRange10Full[4] = {0.0f, 1.0f, 0.5f, 1.0f};

constexpr char kVS[] = R"(
#version 330 core
layout (location = 0) in vec2 a_pos;
layout (location = 1) in vec2 a_uv;
out vec2 v_uv;
void main() {
    v_uv = a_uv;
    gl_Position = vec4(a_pos, 0.0, 1.0);
}
)";

// RGBA 直通（sws 回退路径）
constexpr char kFS_RGBA[] = R"(
#version 330 core
in vec2 v_uv;
out vec4 frag_color;
uniform sampler2D u_tex;
void main() {
    frag_color = texture(u_tex, v_uv);
}
)";

// YUV 平面直通：GPU 内完成 YUV→RGB（矩阵/值域按流标记 uniform 下发）
// HDR tone mapping（PQ/HLG → SDR）：PQ EOTF / HLG 逆 OETF → 2020→709
// 色域 → BT.2390 EETF 三次 Hermite 样条 → gamma2.2，与 gl_renderer.c 逐字同源
constexpr char kFS_YUV[] = R"(
#version 330 core
in vec2 v_uv;
out vec4 frag_color;
uniform sampler2D u_tex_y;
uniform sampler2D u_tex_uv;   // 双平面：rg = (U,V)；NV21 由 u_uv_swap 互换
uniform sampler2D u_tex_u;    // 三平面
uniform sampler2D u_tex_v;
uniform int  u_two_plane;     // 1=NV12/P010，0=YUV420P/10
uniform int  u_uv_swap;       // 1=NV21（uv.r=V）
uniform float u_bit_scale;    // YUV420P10 低位数据 ×64 对齐 8-bit 域，其余 ×1
uniform mat3 u_yuv2rgb;
uniform vec4 u_range;         // (y_off, y_scale, c_off, c_scale)
uniform int  u_tonemap_mode;  // 0=关 1=PQ 2=HLG（TRC + MNP_TONEMAP 决定）
uniform float u_tonemap_peak; // 源峰值（MaxCLL/203，SDR 白=1 倍数）
// PQ EOTF（ST 2084）：信号 [0,1] → 线性光 [0,1]（满标 10000nits）
vec3 pqEotf(vec3 c) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(max(c, vec3(0.0)), vec3(1.0 / m2));
    vec3 n = max(p - vec3(c1), vec3(0.0));
    vec3 d = vec3(c2) - vec3(c3) * p;
    return pow(n / d, vec3(1.0 / m1));
}
// HLG 逆 OETF（BT.2100）：信号 → 相对线性（满标 ≈1000nits）
vec3 hlgInverseOetf(vec3 c) {
    vec3 lc = max(c, vec3(0.0));
    vec3 log_seg = (exp((lc - vec3(0.55991073)) / vec3(0.17883277)) + vec3(0.28466892)) / vec3(12.0);
    vec3 lin_seg = lc * lc / vec3(3.0);
    return mix(lin_seg, log_seg, step(vec3(0.5), lc));
}
// PQ OETF（ST 2084 反函数）：线性光 [0,1]（满标 10000nits）→ 信号 [0,1]
vec3 pqOetf(vec3 c) {
    const float m1 = 0.1593017578125;
    const float m2 = 78.84375;
    const float c1 = 0.8359375;
    const float c2 = 18.8515625;
    const float c3 = 18.6875;
    vec3 p = pow(max(c, vec3(0.0)), vec3(m1));
    vec3 n = vec3(c1) + vec3(c2) * p;
    vec3 d = vec3(1.0) + vec3(c3) * p;
    return pow(n / d, vec3(m2));
}
// BT.2390 EETF（ITU-R BT.2390 §5.3.4，libplacebo 同源公式）
// 工作域：PQ 感知信号。x∈[0,srcMax]，srcMax=PQ(源峰值)（10000nits 满标域），
// maxLum = PQ(SDR白203nits)/srcMax。膝下线性直通；膝上三次 Hermite 样条
// P(ks)=ks、P(1)=maxLum、C¹ 连续；膝点 ks=1.5·maxLum−0.5（规范 §5.3.4 默认）
float bt2390Eetf(float x, float srcMax, float maxLum) {
    x /= srcMax;                       // 归一化：源峰值→1.0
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
void main() {
    float y = texture(u_tex_y, v_uv).r * u_bit_scale;
    vec2 uv;
    if (u_two_plane == 1) {
        uv = texture(u_tex_uv, v_uv).rg;
        uv = (u_uv_swap == 1) ? uv.yx : uv;
    } else {
        uv = vec2(texture(u_tex_u, v_uv).r, texture(u_tex_v, v_uv).r);
    }
    float yy = (y - u_range.x) * u_range.y;
    float uu = (uv.x - u_range.z) * u_range.w;
    float vv = (uv.y - u_range.z) * u_range.w;
    vec3 rgb = u_yuv2rgb * vec3(yy, uu, vv);
    // HDR tone mapping（PQ/HLG → SDR；BT.2390 EETF + 2020→709 色域）
    if (u_tonemap_mode > 0) {
        vec3 lin;
        float peak;
        if (u_tonemap_mode == 1) {
            lin = pqEotf(clamp(rgb, 0.0, 1.0)) * 49.26;    // 10000nits / 203SDR白
            peak = 49.26;
        } else {
            lin = hlgInverseOetf(clamp(rgb, 0.0, 1.0)) * 4.926;  // 1000/203
            peak = 4.926;
        }
        lin = mat3(1.6605, -0.1246, -0.0182,
                  -0.5876,  1.1329, -0.1006,
                  -0.0728, -0.0083,  1.1187) * max(lin, vec3(0.0));
        // BT.2390 EETF（PQ 感知域逐通道样条，替旧 Reinhard）
        // 源峰值：MaxCLL（u_tonemap_peak）参与时取 min(峰值, MaxCLL)
        float srcPeak = (u_tonemap_peak > 1.0 && u_tonemap_peak < peak)
                      ? u_tonemap_peak : peak;
        float pq203 = pqOetf(vec3(203.0 / 10000.0)).r;   // PQ(SDR 白)≈0.5796
        float srcMaxPQ = pqOetf(vec3(srcPeak / 49.26)).r;
        float maxLum = pq203 / srcMaxPQ;
        vec3 sig = pqOetf(clamp(lin, vec3(0.0), vec3(srcPeak)) / 49.26);
        sig = vec3(bt2390Eetf(sig.r, srcMaxPQ, maxLum),
                   bt2390Eetf(sig.g, srcMaxPQ, maxLum),
                   bt2390Eetf(sig.b, srcMaxPQ, maxLum)) * srcMaxPQ;
        rgb = pow(clamp(pqEotf(sig) * 49.26, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));
    }
    frag_color = vec4(rgb, 1.0);
}
)";

unsigned int compile_shader(unsigned int type, const char* src) {
    unsigned int s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    int ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        MNP_LOGE_ERR("Renderer", "shader.compile_failed log=%s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

unsigned int link_program(const char* vs_src, const char* fs_src) {
    unsigned int vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    unsigned int fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) return 0;
    unsigned int p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    int ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof(log), nullptr, log);
        MNP_LOGE_ERR("Renderer", "shader.link_failed log=%s", log);
        return 0;
    }
    return p;
}

// YUV 直通平面配置（与 gl_ensure_config 同源；mode 见 yuvModeOf）
struct YuvRes {
    bool ready = false;
    int w = 0, h = 0;
    int mode = -1;  // 0=NV12 1=NV21 2=YUV420P 3=P010 4=YUV420P10
    GLuint prog = 0;
    GLuint tex_y = 0, tex_uv = 0, tex_u = 0, tex_v = 0;
    GLint u_tex_y = -1, u_tex_uv = -1, u_tex_u = -1, u_tex_v = -1;
    GLint u_two_plane = -1, u_uv_swap = -1, u_bit_scale = -1;
    GLint u_matrix = -1, u_range = -1;
    GLint u_tonemap = -1, u_tonemap_peak = -1;  // HDR tone mapping
    // PBO 三缓冲环（每平面 3 槽，fence 保护）
    static constexpr int kRing = 3;
    GLuint pbo[3][kRing] = {};
    GLsync fence[3][kRing] = {};
    GLsizei pbo_size[3] = {};
    int planes = 0;
    int ring = 0;
};

#ifdef _WIN32
// D3D11VA→GL 零拷贝资源（只在宿主 GL 上下文线程使用）
struct DxInteropState {
    bool checked = false;      // 已尝试挂接 sink（失败不反复重试）
    bool available = false;    // 管线已切零拷贝，且本上下文能注册
    bool failed = false;       // 运行期注册/锁定失败，已回退 CPU
    bool procs_ok = false;
    bool has_interop2 = false;
    PFN_wglDXOpenDeviceNV fn_open = nullptr;
    PFN_wglDXRegisterObjectNV fn_reg = nullptr;
    PFN_wglDXUnregisterObjectNV fn_unreg = nullptr;
    PFN_wglDXLockObjectsNV fn_lock = nullptr;
    PFN_wglDXUnlockObjectsNV fn_unlock = nullptr;
    PFN_wglDXCloseDeviceNV fn_close = nullptr;
    void* inst = nullptr;      // MnpD3D11Interop*
    void* gl_device = nullptr; // wglDXOpenDeviceNV
    void* d3d_device = nullptr;// 打开 gl_device 时的 ID3D11Device*
    void* gl_context = nullptr;// 打开/注册时的 HGLRC
    GLuint tex_y = 0, tex_uv = 0;
    void* obj_y = nullptr;
    void* obj_uv = nullptr;
    void* registered_tex = nullptr;
    int w = 0, h = 0;
    bool p010 = false;
    bool locked = false;
    int failures = 0;  // 连续失败计数（seek 后首帧可能瞬时锁失败，先重试）
};
#endif  // _WIN32

// CUDA→GL 零拷贝资源（跨平台；sink 挂接目前 Windows/Linux CUDA）
struct CudaInteropState {
    bool available = false;
    bool failed = false;
    int failures = 0;
    GLuint tex_y = 0, tex_uv = 0;
    int w = 0, h = 0, mode = -1;  // 0=NV12 3=P010
};

struct RenderImpl {
    std::unique_ptr<jishi::pipeline::AsyncPipeline> pipeline;
    std::thread loop_thread;
    bool running = false;

    // 共享全屏四边形（两套程序共用同一 VAO/VBO）
    bool quad_ready = false;
    unsigned int vao = 0;
    unsigned int vbo = 0;

    // sws→RGBA 回退路径（其余格式兼容层）
    bool rgba_ready = false;
    unsigned int prog_rgba = 0;
    unsigned int tex_rgba = 0;
    int tex_w = 0, tex_h = 0;
    struct SwsContext* sws = nullptr;
    std::vector<unsigned char> rgba;

    // YUV 平面直通路径（NV12/YUV420P/P010/YUV420P10）
    YuvRes yuv;

    // MNP_TONEMAP 开关缓存（-1=未读；HDR 源默认启用，SDR 源恒关）
    int tonemap_env = -1;

    bool sink_checked = false;  // sink 挂接只尝试一次（失败不反复重试）
    // 当前 GL 资源的创建上下文句柄（Windows HGLRC / Linux GLXContext；EGL 下为 nullptr）。
    // 用于 forget_context 判断“当前上下文就是属主上下文”才执行 glDelete*，
    // 防止把新上下文里编号碰巧相同的 VAO/纹理/Program 误删。
    void* gl_owner_ctx = nullptr;
    CudaInteropState cuda;      // CUDA 零拷贝 sink（跨平台）
#ifdef _WIN32
    DxInteropState dx;          // D3D11VA 零拷贝 sink
#endif

    // 脏帧检测：显示帧序号 + 目标尺寸未变则跳过重绘（宿主 FBO 持久）
    uint64_t drawn_seq = 0;
    int drawn_w = 0, drawn_h = 0;
    int drawn_fbo = -1;   // 【复审修复】目标 FBO 必须进脏键（宿主多 widget/多 FBO）

    std::mutex gl_mutex;  // 防多 widget 并发 render（常规单线程）
};

RenderImpl* g_impl = nullptr;
std::mutex g_impl_mutex;

int yuvModeOf(const AVFrame* f) {
    switch (f->format) {
        case AV_PIX_FMT_NV12:        return 0;
        case AV_PIX_FMT_NV21:        return 1;
        case AV_PIX_FMT_YUV420P:     return 2;
        case AV_PIX_FMT_P010LE:      return 3;
        case AV_PIX_FMT_YUV420P10LE: return 4;
        default:                     return -1;
    }
}

// ── 共享全屏四边形 ──
bool init_quad(RenderImpl* im) {
    static const float verts[] = {
        // pos        uv（上下翻转：视频帧原点在左上）
        -1.0f, -1.0f, 0.0f, 1.0f,
         1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,
         1.0f,  1.0f, 1.0f, 0.0f,
    };
    glGenVertexArrays(1, &im->vao);
    glGenBuffers(1, &im->vbo);
    glBindVertexArray(im->vao);
    glBindBuffer(GL_ARRAY_BUFFER, im->vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(verts), verts, GL_STATIC_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void*)0);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                          (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(1);
    glBindVertexArray(0);
    im->quad_ready = true;
    return true;
}

// ── 目标 framebuffer：黑底清屏 + 信箱式居中 viewport ──
void begin_target(int fbo, int w, int h, int vw, int vh) {
    glBindFramebuffer(GL_FRAMEBUFFER, (unsigned int)fbo);
    glViewport(0, 0, w, h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    double scale = (double)w / (double)vw;
    double sh = scale * (double)vh;
    if (sh > (double)h) {
        sh = (double)h;
        scale = sh / (double)vh;
    }
    double sw = scale * (double)vw;
    glViewport((int)((w - sw) / 2), (int)((h - sh) / 2), (int)sw, (int)sh);
}

// ── sws→RGBA 回退路径 ──
bool ensure_rgba(RenderImpl* im, int w, int h) {
    if (im->rgba_ready && im->tex_w == w && im->tex_h == h) return true;
    if (!im->prog_rgba) {
        im->prog_rgba = link_program(kVS, kFS_RGBA);
        if (!im->prog_rgba) return false;
    }
    if (im->sws) {
        sws_freeContext(im->sws);
        im->sws = nullptr;
    }
    if (im->tex_rgba) glDeleteTextures(1, &im->tex_rgba);
    im->tex_w = w;
    im->tex_h = h;
    im->rgba.assign((size_t)w * h * 4, 0);
    glGenTextures(1, &im->tex_rgba);
    glBindTexture(GL_TEXTURE_2D, im->tex_rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, 0);
    im->rgba_ready = true;
    return true;
}

int draw_rgba(RenderImpl* im, AVFrame* f, int fbo, int w, int h) {
    if (!ensure_rgba(im, f->width, f->height)) return -2;
    if (!im->sws) {
        im->sws = sws_getContext(f->width, f->height, (AVPixelFormat)f->format,
                                 im->tex_w, im->tex_h, AV_PIX_FMT_RGBA,
                                 SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!im->sws) return -2;
    }
    uint8_t* dst[4] = {im->rgba.data(), nullptr, nullptr, nullptr};
    int dst_stride[4] = {im->tex_w * 4, 0, 0, 0};
    sws_scale(im->sws, f->data, f->linesize, 0, f->height, dst, dst_stride);

    glBindTexture(GL_TEXTURE_2D, im->tex_rgba);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, im->tex_w, im->tex_h,
                    GL_RGBA, GL_UNSIGNED_BYTE, im->rgba.data());

    begin_target(fbo, w, h, f->width, f->height);
    glUseProgram(im->prog_rgba);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, im->tex_rgba);
    glUniform1i(glGetUniformLocation(im->prog_rgba, "u_tex"), 0);
    glBindVertexArray(im->vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    return 1;
}

// ── YUV 平面直通路径 ──
void destroy_yuv_resources(RenderImpl* im) {
    YuvRes* y = &im->yuv;
    for (int p = 0; p < 3; p++) {
        for (int r = 0; r < YuvRes::kRing; r++) {
            if (y->pbo[p][r]) glDeleteBuffers(1, &y->pbo[p][r]);
            if (y->fence[p][r]) glDeleteSync(y->fence[p][r]);
            y->pbo[p][r] = 0;
            y->fence[p][r] = 0;
        }
    }
    if (y->tex_y) glDeleteTextures(1, &y->tex_y);
    if (y->tex_uv) glDeleteTextures(1, &y->tex_uv);
    if (y->tex_u) glDeleteTextures(1, &y->tex_u);
    if (y->tex_v) glDeleteTextures(1, &y->tex_v);
    y->tex_y = y->tex_uv = y->tex_u = y->tex_v = 0;
    y->planes = 0;
    y->ready = false;
}

GLuint create_plane_texture(GLint internal_fmt, GLsizei w, GLsizei h,
                            GLenum data_fmt, GLenum data_type) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, internal_fmt, w, h, 0, data_fmt,
                 data_type, nullptr);
    return tex;
}

// 只编译 YUV 程序/取 uniform（不建上传纹理）。零拷贝路径复用它；
// CPU 上传路径在 ensure_yuv 里继续创建 PBO/纹理。
bool ensure_yuv_program(RenderImpl* im) {
    YuvRes* y = &im->yuv;
    if (y->prog) return true;
    y->prog = link_program(kVS, kFS_YUV);
    if (!y->prog) return false;
    y->u_tex_y = glGetUniformLocation(y->prog, "u_tex_y");
    y->u_tex_uv = glGetUniformLocation(y->prog, "u_tex_uv");
    y->u_tex_u = glGetUniformLocation(y->prog, "u_tex_u");
    y->u_tex_v = glGetUniformLocation(y->prog, "u_tex_v");
    y->u_two_plane = glGetUniformLocation(y->prog, "u_two_plane");
    y->u_uv_swap = glGetUniformLocation(y->prog, "u_uv_swap");
    y->u_bit_scale = glGetUniformLocation(y->prog, "u_bit_scale");
    y->u_matrix = glGetUniformLocation(y->prog, "u_yuv2rgb");
    y->u_range = glGetUniformLocation(y->prog, "u_range");
    y->u_tonemap = glGetUniformLocation(y->prog, "u_tonemap_mode");
    y->u_tonemap_peak = glGetUniformLocation(y->prog, "u_tonemap_peak");
    return true;
}

// 【软件 OpenGL 判定】llvmpipe/softpipe/swrast 下 PBO 环形上传比同步上传慢
// 约 2 倍（实测 20.8ms vs 9.8ms/帧，3840x1632 P010），因此默认关 PBO。
// 判定依据是渲染器能力字符串，不是平台名：真 GPU 驱动不会命中，行为不变。
static bool software_gl_renderer() {
    static int cached = -1;
    if (cached < 0) {
        cached = 0;
        const char* r = (const char*)glGetString(GL_RENDERER);
        if (r && (strstr(r, "llvmpipe") || strstr(r, "softpipe") ||
                  strstr(r, "swrast") || strstr(r, "Software") ||
                  strstr(r, "software"))) {
            cached = 1;
            MNP_LOGI_ERR("Renderer", "gl.software_renderer name=%s action=pbo_ring_disabled", r);
        }
    }
    return cached == 1;
}

bool ensure_yuv(RenderImpl* im, const AVFrame* f) {
    YuvRes* y = &im->yuv;
    int mode = yuvModeOf(f);
    if (y->ready && y->w == f->width && y->h == f->height &&
        y->mode == mode) {
        return true;
    }
    if (!ensure_yuv_program(im)) return false;
    destroy_yuv_resources(im);
    y->w = f->width;
    y->h = f->height;
    y->mode = mode;
    int ten = (mode == 3 || mode == 4);
    int cpp = ten ? 2 : 1;
    int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
    GLenum type = ten ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
    GLint ifmt_y = ten ? GL_R16 : GL_R8;
    GLenum dfmt_y = GL_RED;
    if (mode == 0 || mode == 1 || mode == 3) {
        // 双平面：Y 全分辨率 + UV 交错半分辨率
        GLint ifmt_uv = ten ? GL_RG16 : GL_RG8;
        y->tex_y = create_plane_texture(ifmt_y, y->w, y->h, dfmt_y, type);
        y->tex_uv = create_plane_texture(ifmt_uv, cw, ch, GL_RG, type);
        y->pbo_size[0] = (GLsizei)y->w * y->h * cpp;
        y->pbo_size[1] = (GLsizei)cw * ch * cpp * 2;
        y->planes = 2;
    } else {
        // 三平面：Y/U/V 各 R8/R16 半分辨率色度
        y->tex_y = create_plane_texture(ifmt_y, y->w, y->h, dfmt_y, type);
        y->tex_u = create_plane_texture(ifmt_y, cw, ch, dfmt_y, type);
        y->tex_v = create_plane_texture(ifmt_y, cw, ch, dfmt_y, type);
        y->pbo_size[0] = (GLsizei)y->w * y->h * cpp;
        y->pbo_size[1] = (GLsizei)cw * ch * cpp;
        y->pbo_size[2] = y->pbo_size[1];
        y->planes = 3;
    }
    // PBO 缓冲仅在"会用 PBO"时分配：软件 GL 走同步上传，分配了纯属浪费内存
    // （3840x1632 P010 三环三平面约 90MB）。
    bool alloc_pbo = !software_gl_renderer();
    {
        const char* e = mnp_env("MNP_EMB_NO_PBO");
        if (e && strcmp(e, "0") == 0) alloc_pbo = true;
        else if (e && strcmp(e, "1") == 0) alloc_pbo = false;
    }
    if (alloc_pbo) {
        for (int p = 0; p < y->planes; p++) {
            for (int r = 0; r < YuvRes::kRing; r++) {
                glGenBuffers(1, &y->pbo[p][r]);
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, y->pbo[p][r]);
                glBufferData(GL_PIXEL_UNPACK_BUFFER, y->pbo_size[p], nullptr,
                             GL_STREAM_DRAW);
            }
        }
    }
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    y->ready = true;
    static const char* kNames[] = {"NV12", "NV21", "YUV420P", "P010",
                                   "YUV420P10"};
    MNP_LOGI_ERR("Renderer", "yuv.direct_path %dx%d fmt=%s textures + pbo_ring(%d planes x3)",
                 y->w, y->h, kNames[mode], y->planes);
    return y->tex_y != 0;
}

// 【PBO 异步上传单平面】（与 gl_renderer upload_plane 同源）
// 流程：等 fence → 映射 PBO → memcpy 打包 → 解映射 → 从 PBO 上传 → 置新
// fence；失败（映射失败/PBO 缺失）回退同步 stride 上传
void upload_plane(YuvRes* y, int plane, GLuint tex, GLsizei tw, GLsizei th,
                  GLenum data_fmt, int texel_bytes, GLenum data_type,
                  const uint8_t* src, int src_stride) {
    GLsizei packed = (GLsizei)tw * th * texel_bytes;
    int ring = y->ring;
    GLuint pbo = y->pbo[plane][ring];
    GLsync fence = y->fence[plane][ring];

    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // PBO 开关：MNP_EMB_NO_PBO=1 强制同步；=0 强制 PBO；未设时按渲染器能力
    // 自动选择（软件 GL 走同步，硬件 GL 保留 PBO 异步）。
    static int no_pbo = -1;
    if (no_pbo < 0) {
        const char* e = mnp_env("MNP_EMB_NO_PBO");
        if (e && strcmp(e, "1") == 0) no_pbo = 1;
        else if (e && strcmp(e, "0") == 0) no_pbo = 0;
        else no_pbo = software_gl_renderer() ? 1 : 0;
    }
    if (no_pbo) pbo = 0;

    if (pbo && packed <= y->pbo_size[plane]) {
        // 等 GPU 消费完上一轮该槽的数据（最多等 1 秒）
        if (fence) {
            glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 1000000000ULL);
            glDeleteSync(fence);
            y->fence[plane][ring] = 0;
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        void* dst = glMapBufferRange(GL_PIXEL_UNPACK_BUFFER, 0, packed,
                                     GL_MAP_WRITE_BIT |
                                         GL_MAP_INVALIDATE_BUFFER_BIT |
                                         GL_MAP_UNSYNCHRONIZED_BIT);
        if (dst) {
            if (src_stride == (int)(tw * texel_bytes)) {
                memcpy(dst, src, packed);
            } else {
                // 带 padding 的 stride：逐行拷贝为紧凑布局
                size_t row = (size_t)tw * texel_bytes;
                for (int r = 0; r < th; r++) {
                    memcpy((uint8_t*)dst + r * row,
                           src + (size_t)r * src_stride, row);
                }
            }
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, data_fmt,
                            data_type, (const void*)0);  // PBO 偏移 0
            glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
            y->fence[plane][ring] =
                glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
            return;
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);  // 映射失败，回退同步
    }

    // 同步直接上传（用 stride 跳过 padding）
    glPixelStorei(GL_UNPACK_ROW_LENGTH, src_stride / texel_bytes);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, tw, th, data_fmt, data_type, src);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
}

// AVFrame 传递函数 → tone mapping 模式（与 renderer.cpp mapColorTRC 同源）
int tonemapModeOf(const AVFrame* f) {
    switch (f->color_trc) {
        case AVCOL_TRC_SMPTE2084:    return 1;  // PQ（HDR10）
        case AVCOL_TRC_ARIB_STD_B67: return 2;  // HLG
        default:                     return 0;  // SDR
    }
}

// 色彩矩阵 + 值域（按帧标记；UNSPECIFIED 按 720p 分界启发式 601/709）
void color_params_for(const AVFrame* f, const float** m, const float** r,
                      int* ten) {
    switch (f->colorspace) {
        case AVCOL_SPC_BT709:    *m = kYuv2rgb709;  break;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL: *m = kYuv2rgb2020; break;
        default:
            *m = (f->height >= 720) ? kYuv2rgb709 : kYuv2rgb601;
            break;
    }
    *ten = (f->format == AV_PIX_FMT_P010LE ||
            f->format == AV_PIX_FMT_YUV420P10LE);
    int full = (f->color_range == AVCOL_RANGE_JPEG);
    if (*ten) {
        *r = full ? kRange10Full : kRange10Limited;
    } else {
        *r = full ? kRange8Full : kRange8Limited;
    }
}

// 绑定已就绪的 Y/UV 纹理并绘制（CPU 上传与零拷贝共用）。
// two=1 时 uv1/uv2 都绑定交错 UV 纹理；否则分别绑 U/V。
int draw_yuv_bound(RenderImpl* im, AVFrame* f, int fbo, int w, int h,
                   GLuint tex_y, GLuint uv1, GLuint uv2, int mode) {
    YuvRes* y = &im->yuv;
    int two = (mode == 0 || mode == 1 || mode == 3);
    begin_target(fbo, w, h, f->width, f->height);
    glUseProgram(y->prog);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, tex_y);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, uv1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, uv2);
    glUniform1i(y->u_tex_y, 0);
    glUniform1i(y->u_tex_uv, 1);
    glUniform1i(y->u_tex_u, 1);
    glUniform1i(y->u_tex_v, 2);
    glUniform1i(y->u_two_plane, two);
    glUniform1i(y->u_uv_swap, mode == 1);
    glUniform1f(y->u_bit_scale, mode == 4 ? 64.0f : 1.0f);
    const float* m = nullptr;
    const float* r = nullptr;
    int ten_dummy = 0;
    color_params_for(f, &m, &r, &ten_dummy);
    glUniformMatrix3fv(y->u_matrix, 1, GL_FALSE, m);
    glUniform4f(y->u_range, r[0], r[1], r[2], r[3]);
    // HDR tone mapping：TRC 判定模式（PQ/HLG），MNP_TONEMAP=0 可关；
    // 源峰值取 pipeline 采集的 MaxCLL/203（0=按 TRC 默认，sticky 语义在管线侧）
    if (im->tonemap_env < 0) {
        const char* tm = mnp_env("MNP_TONEMAP");
        im->tonemap_env =
            (!tm || tm[0] == '\0' || strcmp(tm, "0") != 0) ? 1 : 0;
    }
    int tm_mode = im->tonemap_env ? tonemapModeOf(f) : 0;
    glUniform1i(y->u_tonemap, tm_mode);
    glUniform1f(y->u_tonemap_peak,
                im->pipeline ? im->pipeline->displayTonemapPeak() : 0.0f);
    glBindVertexArray(im->vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glActiveTexture(GL_TEXTURE0);
    return 1;
}

int draw_yuv(RenderImpl* im, AVFrame* f, int fbo, int w, int h) {
    YuvRes* y = &im->yuv;
    if (!ensure_yuv(im, f)) return -2;

    int mode = yuvModeOf(f);
    int two = (mode == 0 || mode == 1 || mode == 3);
    int ten = (mode == 3 || mode == 4);
    int cpp = ten ? 2 : 1;
    GLenum type = ten ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE;
    GLenum dfmt_y = GL_RED;
    int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;

    upload_plane(y, 0, y->tex_y, (GLsizei)f->width, (GLsizei)f->height,
                 dfmt_y, cpp, type, f->data[0], f->linesize[0]);
    if (two) {
        upload_plane(y, 1, y->tex_uv, (GLsizei)cw, (GLsizei)ch, GL_RG,
                     cpp * 2, type, f->data[1], f->linesize[1]);
    } else {
        upload_plane(y, 1, y->tex_u, (GLsizei)cw, (GLsizei)ch, dfmt_y, cpp,
                     type, f->data[1], f->linesize[1]);
        upload_plane(y, 2, y->tex_v, (GLsizei)cw, (GLsizei)ch, dfmt_y, cpp,
                     type, f->data[2], f->linesize[2]);
    }
    y->ring = (y->ring + 1) % YuvRes::kRing;

    return draw_yuv_bound(im, f, fbo, w, h, y->tex_y,
                          two ? y->tex_uv : y->tex_u,
                          two ? y->tex_uv : y->tex_v, mode);
}

#ifdef _WIN32
// ── D3D11VA→GL 零拷贝（WGL_NV_DX_interop2）────────────────────
bool dx_load_procs(DxInteropState* dx) {
    if (dx->procs_ok) return dx->has_interop2;
    dx->fn_open = (PFN_wglDXOpenDeviceNV)wglGetProcAddress("wglDXOpenDeviceNV");
    dx->fn_reg = (PFN_wglDXRegisterObjectNV)wglGetProcAddress("wglDXRegisterObjectNV");
    dx->fn_unreg = (PFN_wglDXUnregisterObjectNV)wglGetProcAddress("wglDXUnregisterObjectNV");
    dx->fn_lock = (PFN_wglDXLockObjectsNV)wglGetProcAddress("wglDXLockObjectsNV");
    dx->fn_unlock = (PFN_wglDXUnlockObjectsNV)wglGetProcAddress("wglDXUnlockObjectsNV");
    dx->fn_close = (PFN_wglDXCloseDeviceNV)wglGetProcAddress("wglDXCloseDeviceNV");
    auto getext = (PFN_wglGetExtensionsStringARB)
        wglGetProcAddress("wglGetExtensionsStringARB");
    HDC dc = wglGetCurrentDC();
    const char* exts = (getext && dc) ? getext(dc) : nullptr;
    dx->has_interop2 = exts && strstr(exts, "WGL_NV_DX_interop2");
    dx->procs_ok = dx->fn_open && dx->fn_reg && dx->fn_unreg &&
                   dx->fn_lock && dx->fn_unlock && dx->fn_close &&
                   dx->has_interop2;
    if (!dx->procs_ok) {
        MNP_LOGW_ERR("Renderer", "interop.wgl_unavailable procs=%d ext=%d",
                     dx->fn_open && dx->fn_reg ? 1 : 0, dx->has_interop2 ? 1 : 0);
    }
    return dx->procs_ok;
}

void dx_unregister_planes(DxInteropState* dx) {
    if (dx->gl_device) {
        if (dx->obj_y) dx->fn_unreg(dx->gl_device, dx->obj_y);
        if (dx->obj_uv) dx->fn_unreg(dx->gl_device, dx->obj_uv);
    }
    dx->obj_y = nullptr;
    dx->obj_uv = nullptr;
    if (dx->tex_y) glDeleteTextures(1, &dx->tex_y);
    if (dx->tex_uv) glDeleteTextures(1, &dx->tex_uv);
    dx->tex_y = dx->tex_uv = 0;
    dx->registered_tex = nullptr;
    dx->w = dx->h = 0;
}

bool dx_register_plane(DxInteropState* dx, void* dxgi, GLuint* tex,
                       void** obj, const char* tag) {
    if (!dxgi) {
        MNP_LOGE_ERR("Renderer", "interop.register_failed plane=%s reason=dxgi_resource_missing",
                     tag);
        return false;
    }
    glGenTextures(1, tex);
    glBindTexture(GL_TEXTURE_2D, *tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    *obj = dx->fn_reg(dx->gl_device, dxgi, *tex, GL_TEXTURE_2D,
                      MNP_WGL_ACCESS_READ_ONLY_NV);
    glBindTexture(GL_TEXTURE_2D, 0);
    if (!*obj) {
        MNP_LOGE_ERR("Renderer", "interop.register_failed plane=%s gle=0x%x wle=0x%lx",
                     tag, (unsigned)glGetError(), (unsigned long)GetLastError());
        glDeleteTextures(1, tex);
        *tex = 0;
        return false;
    }
    return true;
}

// 释放互操作资源。GL 侧清理需要当前上下文；上下文已销毁时由驱动回收。
void dx_cleanup(RenderImpl* im) {
    DxInteropState& dx = im->dx;
    if (dx.locked && dx.fn_unlock && dx.gl_device) {
        void* objs[2] = {dx.obj_y, dx.obj_uv};
        dx.fn_unlock(dx.gl_device, 2, objs);
        dx.locked = false;
    }
    dx_unregister_planes(&dx);
    if (dx.gl_device && dx.fn_close) {
        dx.fn_close(dx.gl_device);
    }
    dx.gl_device = nullptr;
    dx.d3d_device = nullptr;
    dx.gl_context = nullptr;
    if (dx.inst) {
        mnp_d3d11_interop_free((MnpD3D11Interop*)dx.inst);
        dx.inst = nullptr;
    }
    dx.available = false;
    dx.failed = false;
    // 与 cuda_cleanup 对齐：清理后旧失败计数必须复位，否则上下文切换/重开
    // 后的新 D3D11 设备会从残留的 1/2 继续数，更早触达 3 次降级（M1 同族：
    // 重建/清理时上一次的错误计数没清）。
    dx.failures = 0;
}

// 运行期注册/锁定失败：先重试（seek 后首帧可能瞬时锁不上），连续 3 次才
// 让管线降回 SYNC-CPU——一次瞬时失败就永久关掉零拷贝会把整场降级。
void dx_note_failure(RenderImpl* im, const char* why) {
    if (++im->dx.failures >= 3) {
        MNP_LOGW_ERR("Renderer", "D3D11 interop failed 3x (%s) -> CPU upload fallback", why);
        if (im->pipeline) im->pipeline->disableExternalGlInterop();
        im->dx.available = false;
        im->dx.failed = true;
    } else {
        MNP_LOGW_ERR("Renderer", "D3D11 interop transient failure (%s) retry=%d/3",
                     why, im->dx.failures);
    }
}

// 首帧绘制前挂接 sink：当前上下文有 WGL_NV_DX_interop2 才向管线申请零拷贝。
void maybe_attach_sink(RenderImpl* im) {
    if (im->sink_checked) return;
    if (!wglGetCurrentContext()) {
        return;  // 没有上下文：下次 render_frame 再试
    }
    im->sink_checked = true;
    const char* gl_name = (const char*)glGetString(GL_RENDERER);
    const char* env = mnp_env("MNP_RENDER_FASTPATH");
    if (env && strcmp(env, "0") == 0) {
        MNP_LOGI_ERR("Renderer", "external GL sink disabled by MNP_RENDER_FASTPATH=0");
        if (im->pipeline) im->pipeline->noteExternalSinkDecision(false, gl_name);
        return;
    }
    if (!im->pipeline) return;
    // CUDA 后端：用一张真实纹理做 CUDA↔GL probe，成功后走 draw_cuda。
    if (im->pipeline->activeDecodeBackend() ==
        (int)jishi::core::HwBackend::CUDA) {
        GLuint probe = create_plane_texture(GL_R8, 16, 16, GL_RED,
                                            GL_UNSIGNED_BYTE);
        const bool ok = im->pipeline->enableExternalCudaInterop(probe);
        if (probe) glDeleteTextures(1, &probe);
        if (ok) im->cuda.available = true;
        im->pipeline->noteExternalSinkDecision(ok, gl_name);
        return;
    }
    if (!dx_load_procs(&im->dx)) {
        im->pipeline->noteExternalSinkDecision(false, gl_name);
        return;
    }
    const bool ok = im->pipeline->enableExternalGlInterop(gl_name);
    if (ok) {
        im->dx.available = true;
    }
    im->pipeline->noteExternalSinkDecision(ok, gl_name);
}

int draw_d3d11(RenderImpl* im, AVFrame* f, int fbo, int w, int h) {
    DxInteropState& dx = im->dx;
    // 内部传输失败不是宿主参数错：返回 0（本帧未绘制），让宿主保留上一帧并
    // 继续调用；连续失败会自动切回 CPU 上传，下一帧即恢复。
    if (!dx.available) return 0;
    // 注入运行期失败：验证 3 次后自动回退 CPU 上传且画面继续。
    if (mnp_env("MNP_RENDER_INTEROP_FAIL")) {
        dx_note_failure(im, "MNP_RENDER_INTEROP_FAIL");
        return 0;
    }
    void* tex = (void*)f->data[0];
    const int slice = (int)(intptr_t)f->data[1];
    int is_p010 = 0;
    void* shared = mnp_d3d11_split_planes(
        (MnpD3D11Interop**)&dx.inst, tex, slice, f->width, f->height, &is_p010);
    if (!shared) {
        dx_note_failure(im, "split planes");
        return 0;
    }
    // D3D 设备或 GL 上下文变化（seek 后解码器重建 / 宿主重建上下文）：
    // 旧 WGL 设备句柄与注册对象全部失效，必须关掉重开、重新注册。
    void* dev = mnp_d3d11_get_device((MnpD3D11Interop*)dx.inst);
    void* cur_ctx = (void*)wglGetCurrentContext();
    const bool reopen = !dx.gl_device || dev != dx.d3d_device ||
                        (cur_ctx && dx.gl_context && cur_ctx != dx.gl_context);
    if (reopen) {
        if (dx.gl_device) {
            MNP_LOGI_ERR("Renderer", "D3D11 interop rebind (d3d=%p->%p glctx=%p->%p)",
                         dx.d3d_device, dev, dx.gl_context, cur_ctx);
            dx_unregister_planes(&dx);
            dx.fn_close(dx.gl_device);
            dx.gl_device = nullptr;
        }
        if (!dev || !(dx.gl_device = dx.fn_open(dev))) {
            dx_note_failure(im, "wglDXOpenDeviceNV");
            return 0;
        }
        dx.d3d_device = dev;
        dx.gl_context = cur_ctx;
        dx.registered_tex = nullptr;
        MNP_LOGI_ERR("Renderer", "D3D11 interop device opened (zero-copy active)");
    }
    if (shared != dx.registered_tex || f->width != dx.w || f->height != dx.h) {
        if (dx.locked) {
            void* objs[2] = {dx.obj_y, dx.obj_uv};
            dx.fn_unlock(dx.gl_device, 2, objs);
            dx.locked = false;
        }
        dx_unregister_planes(&dx);
        MnpD3D11Interop* inst = (MnpD3D11Interop*)dx.inst;
        if (!dx_register_plane(&dx, mnp_d3d11_get_dxgi_y(inst), &dx.tex_y,
                               &dx.obj_y, "Y") ||
            !dx_register_plane(&dx, mnp_d3d11_get_dxgi_uv(inst), &dx.tex_uv,
                               &dx.obj_uv, "UV")) {
            dx_unregister_planes(&dx);
            dx_note_failure(im, "wglDXRegisterObjectNV");
            return 0;
        }
        dx.registered_tex = shared;
        dx.w = f->width;
        dx.h = f->height;
        dx.p010 = is_p010 != 0;
        MNP_LOGI_ERR("Renderer", "D3D11 interop registered %dx%d %s planes (Y tex=%u UV tex=%u)",
                     dx.w, dx.h, dx.p010 ? "P010" : "NV12", dx.tex_y, dx.tex_uv);
    }
    if (!ensure_yuv_program(im)) {
        return -2;
    }
    void* objs[2] = {dx.obj_y, dx.obj_uv};
    if (!dx.fn_lock(dx.gl_device, 2, objs)) {
        const unsigned long gle = (unsigned long)glGetError();
        const unsigned long wle = (unsigned long)GetLastError();
        MNP_LOGE_ERR("Renderer", "D3D11 interop lock failed GLE=0x%lx WLE=0x%lx", gle, wle);
        // 可能是 seek/解码器重建后旧注册失效：丢弃注册，下一帧重新注册。
        dx_unregister_planes(&dx);
        dx_note_failure(im, "wglDXLockObjectsNV");
        return 0;
    }
    dx.locked = true;
    const int mode = dx.p010 ? 3 : 0;  // P010/NV12 双平面
    int rc = draw_yuv_bound(im, f, fbo, w, h, dx.tex_y, dx.tex_uv, dx.tex_uv,
                            mode);
    dx.fn_unlock(dx.gl_device, 2, objs);
    dx.locked = false;
    if (rc == 1) dx.failures = 0;
    return rc;
}
#endif  // _WIN32

// CUDA→GL：cuda_gfx 负责 map/copy，本端只持有 GL 纹理。
void cuda_destroy_textures(RenderImpl* im) {
    CudaInteropState& c = im->cuda;
    if (c.tex_y || c.tex_uv) {
        jishi::gfx::cuda_gfx_shutdown_gl();
        if (c.tex_y) glDeleteTextures(1, &c.tex_y);
        if (c.tex_uv) glDeleteTextures(1, &c.tex_uv);
    }
    c.tex_y = c.tex_uv = 0;
    c.w = c.h = 0;
    c.mode = -1;
}

void cuda_cleanup(RenderImpl* im) {
    cuda_destroy_textures(im);
    im->cuda.available = false;
    im->cuda.failed = false;
    im->cuda.failures = 0;
}

void* currentGlContext() {
#ifdef _WIN32
    return reinterpret_cast<void*>(wglGetCurrentContext());
#else
    return reinterpret_cast<void*>(glXGetCurrentContext());
#endif
}

// 跨上下文/无上下文时只丢弃句柄与状态标志，绝不调用任何 glDelete*/interop 注销：
// GL 对象名是按上下文编号的，在别的上下文（或无上下文）里 glDelete 会误删该上下文
// 自己的同编号对象。只释放与上下文无关的 CPU/设备句柄内存（dx.inst / fn_close）。
void zeroGlHandlesNoDelete(RenderImpl* im) {
    im->quad_ready = false;
    im->vao = 0;
    im->vbo = 0;
    im->rgba_ready = false;
    im->prog_rgba = 0;
    im->tex_rgba = 0;
    im->tex_w = 0;
    im->tex_h = 0;
    im->yuv = YuvRes{};
    im->cuda = CudaInteropState{};
#ifdef _WIN32
    DxInteropState& dx = im->dx;
    if (dx.gl_device && dx.fn_close) dx.fn_close(dx.gl_device);
    if (dx.inst) mnp_d3d11_interop_free(static_cast<MnpD3D11Interop*>(dx.inst));
    im->dx = DxInteropState{};
#endif
    im->sink_checked = false;
    im->drawn_seq = UINT64_MAX;
    im->drawn_w = 0;
    im->drawn_h = 0;
    im->drawn_fbo = -1;
}

void cuda_note_failure(RenderImpl* im, const char* why) {
    if (++im->cuda.failures >= 3) {
        MNP_LOGW_ERR("Renderer", "CUDA interop failed 3x (%s) -> CPU upload fallback", why);
        if (im->pipeline) im->pipeline->disableExternalGlInterop();
        im->cuda.available = false;
        im->cuda.failed = true;
    } else {
        MNP_LOGW_ERR("Renderer", "CUDA interop transient failure (%s) retry=%d/3",
                     why, im->cuda.failures);
    }
}

int draw_cuda(RenderImpl* im, AVFrame* f, int fbo, int w, int h) {
    CudaInteropState& c = im->cuda;
    if (!c.available) return 0;
    if (mnp_env("MNP_RENDER_INTEROP_FAIL")) {
        cuda_note_failure(im, "MNP_RENDER_INTEROP_FAIL");
        return 0;
    }
    if (!f->hw_frames_ctx) {
        cuda_note_failure(im, "missing hw_frames_ctx");
        return 0;
    }
    const auto* fw = (const AVHWFramesContext*)f->hw_frames_ctx->data;
    const int mode = fw->sw_format == AV_PIX_FMT_NV12 ? 0
                   : (fw->sw_format == AV_PIX_FMT_P010LE ||
                      fw->sw_format == AV_PIX_FMT_P010BE) ? 3
                   : -1;
    if (mode < 0) {
        cuda_note_failure(im, "sw_format not interop-capable");
        return 0;
    }
    if (!c.tex_y || c.w != f->width || c.h != f->height || c.mode != mode) {
        cuda_destroy_textures(im);
        const bool ten = (mode == 3);
        c.tex_y = create_plane_texture(ten ? GL_R16 : GL_R8, f->width,
                                       f->height, GL_RED,
                                       ten ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE);
        c.tex_uv = create_plane_texture(ten ? GL_RG16 : GL_RG8,
                                        (f->width + 1) / 2, (f->height + 1) / 2,
                                        GL_RG,
                                        ten ? GL_UNSIGNED_SHORT : GL_UNSIGNED_BYTE);
        c.w = f->width;
        c.h = f->height;
        c.mode = mode;
        MNP_LOGI_ERR("Renderer", "CUDA interop textures %dx%d %s",
                     c.w, c.h, ten ? "P010" : "NV12");
    }
    if (!ensure_yuv_program(im)) return -2;
    if (!jishi::gfx::cuda_gfx_interop_register(c.tex_y, c.tex_uv, c.w, c.h) ||
        !jishi::gfx::cuda_gfx_interop_copy(f)) {
        cuda_note_failure(im, "register/copy");
        return 0;
    }
    int rc = draw_yuv_bound(im, f, fbo, w, h, c.tex_y, c.tex_uv, c.tex_uv,
                            mode);
    if (rc == 1) c.failures = 0;
    return rc;
}

#ifndef _WIN32
// Linux：目前只接 CUDA→GL（VAAPI/DMA-BUF 需要 EGL/DRM 导入，硬件未验证）。
void maybe_attach_sink(RenderImpl* im) {
    if (im->sink_checked) return;
    // 就绪判据改为 GL 自身：Qt6 在 X11/WSLg 上走 EGL，
    // glXGetCurrentContext() 恒为 NULL ⇒ 旧代码永远不挂接 sink（每帧重试、永远失败），
    // Linux 嵌入式因此只有同步 DtoH。render_frame 的契约本就是"宿主上下文已 current"。
    if (!glGetString(GL_VERSION)) return;
    im->sink_checked = true;
    const char* gl_name = (const char*)glGetString(GL_RENDERER);
    const char* env = mnp_env("MNP_RENDER_FASTPATH");
    if (env && strcmp(env, "0") == 0) {
        MNP_LOGI_ERR("Renderer", "external GL sink disabled by MNP_RENDER_FASTPATH=0");
        if (im->pipeline) im->pipeline->noteExternalSinkDecision(false, gl_name);
        return;
    }
    if (!im->pipeline) return;
    if (im->pipeline->activeDecodeBackend() !=
        (int)jishi::core::HwBackend::CUDA) {
        // 非 CUDA 后端没有可接的外部 sink：这也是一个"已决定"的终态，
        // 不报的话 [DECODE] 会永远停在"宿主GL(待挂接)"。
        im->pipeline->noteExternalSinkDecision(false, gl_name);
        return;
    }
    GLuint probe = create_plane_texture(GL_R8, 16, 16, GL_RED,
                                        GL_UNSIGNED_BYTE);
    const bool ok = im->pipeline->enableExternalCudaInterop(probe);
    if (probe) glDeleteTextures(1, &probe);
    if (ok) im->cuda.available = true;
    im->pipeline->noteExternalSinkDecision(ok, gl_name);
}

#endif  // !_WIN32

}  // namespace

extern "C" {

static int mnp_render_gl_start_url_impl(const char* url) {
    // 【Windows 嵌入式修复】移除 setvbuf(stdout)：
    // 嵌入式宿主（历史 PySide6 前端）进程里，Python 层已向 stdout 写过内容
    // （"[Embedded] api loaded"），此时对同一 FILE* 调 setvbuf 是 UB——
    // Windows CRT 直接栈崩溃（0xC0000409，插桩证实崩在此句：step1 都
    // 没打出来）；Linux glibc 容错故门禁从未暴露。
    // 行缓冲原意（宿主 os._exit 不丢日志）改由调用方保证：引擎自身日志
    // 全部走 stderr（无缓冲），不受影响。
    std::lock_guard<std::mutex> lk(g_impl_mutex);
    if (!url || url[0] == '\0') {
        return -2;
    }
    if (g_impl && g_impl->running) {
        return -1;  // 已启动
    }
    delete g_impl;
    g_impl = nullptr;

    // 【Windows 嵌入式修复】**不在引擎启动时初始化 SDL 音频**：
    // 嵌入式宿主（历史 PySide6 前端）把引擎链进宿主进程，此时
    // SDL_Init(SDL_INIT_AUDIO) 触发栈崩溃（0xC0000409 STATUS_STACK_BUFFER_
    // OVERRUN——插桩证实崩在此句：step1 日志都没打出来）。Linux 上同路径
    // 不崩（门禁一直绿），属 Qt 宿主进程 + SDL Windows 音频后端的组合问题。
    // 音频子系统本就由后端懒初始化（SdlAudioBackend::open 内
    // SDL_InitSubSystem(SDL_INIT_AUDIO)；WASAPI 后端完全不碰 SDL），
    // 此处预初始化无存在必要，删除。
    // 无音频流的场景（纯视频）本也不需要音频子系统。

    auto* im = new RenderImpl();
    im->pipeline = std::make_unique<jishi::pipeline::AsyncPipeline>(
        nullptr, /*headless=*/true);
    // 嵌入式前端也可选解码后端（与原生 --hwdec 同名取值）
    if (const char* hw = mnp_env("MNP_HWDEC"); hw && hw[0]) {
        jishi::core::HwBackend hb = jishi::core::HwBackend::AUTO;
        if (jishi::core::hwBackendFromName(hw, &hb)) {
            im->pipeline->setHwBackend(hb);
        }
    }
    if (!im->pipeline->load(url)) {
        MNP_LOGE_ERR("Renderer", "engine.load_failed url=%s", url);
        delete im;
        return -3;
    }

    // start() 在引擎线程运行（阻塞式渲染循环；headless 分支只做帧决策）
    auto* pipeline_raw = im->pipeline.get();
    try {
        im->loop_thread = jishi::util::ThreadFactory::create([pipeline_raw]() {
            jishi::control::runEngineThreadGuarded(
                [pipeline_raw]() { pipeline_raw->start(); },
                [](const char* what) {
                    MNP_LOGE_ERR("Renderer", "engine.start_exception error=%s",
                                 what ? what : "unknown");
                });
        });
    } catch (...) {
        // 线程创建失败（资源耗尽等）：im 尚未登记进 g_impl，属未登记临时对象，
        // 必须在这里随 pipeline 一起回收，不能交给外层 catch（那里拿不到 im）。
        delete im;
        return -3;
    }
    im->running = true;
    g_impl = im;
    MNP_LOGI_ERR("Renderer", "engine.started headless=1 url=%s", url);
    return 0;
}

int mnp_render_gl_start_url(const char* url) {
    // 【复审修复】C ABI 边界：new/thread/load 的异常不得穿过宿主
    try {
        return mnp_render_gl_start_url_impl(url);
    } catch (const std::exception& e) {
        MNP_LOGE_ERR("Renderer", "engine.start_exception error=%s", e.what());
        return -3;
    } catch (...) {
        MNP_LOGE_ERR("Renderer", "engine.start_exception error=unknown");
        return -3;
    }
}

static int mnp_render_gl_stop_impl() {
    std::lock_guard<std::mutex> lk(g_impl_mutex);
    if (!g_impl) {
        return 0;
    }
    auto* im = g_impl;
    // interop 资源属于解码器设备/上下文：必须在 stop() 销毁它们之前
    // 解绑（反过来会在已销毁的 CUDA/D3D 上下文上 unregister → 崩溃）。
    cuda_cleanup(im);
#ifdef _WIN32
    dx_cleanup(im);
#endif
    if (im->running && im->pipeline) {
        im->pipeline->stop();
    }
    if (im->loop_thread.joinable()) {
        im->loop_thread.join();
    }
    im->pipeline.reset();
    im->running = false;
    // GL 资源在宿主上下文创建——若宿主未先销毁上下文则尝试删除（尽力而为）
    if (im->quad_ready) {
        glDeleteVertexArrays(1, &im->vao);
        glDeleteBuffers(1, &im->vbo);
    }
    if (im->rgba_ready) {
        glDeleteTextures(1, &im->tex_rgba);
        glDeleteProgram(im->prog_rgba);
    }
    destroy_yuv_resources(im);
    if (im->yuv.prog) {
        glDeleteProgram(im->yuv.prog);
        im->yuv.prog = 0;
    }
    if (im->sws) {
        sws_freeContext(im->sws);
        im->sws = nullptr;
    }
    delete g_impl;
    g_impl = nullptr;
    MNP_LOGI_ERR("Renderer", "engine.stopped");
    return 0;
}

int mnp_render_gl_stop(void) {
    // C ABI 边界不允许 C++ 异常穿出去（宿主是 ctypes：会变成不可读的
    // WinError 0xe06d7363）。把 what() 留下再返回错误码，至少能定性。
    try {
        return mnp_render_gl_stop_impl();
    } catch (const std::exception& e) {
        MNP_LOGE_ERR("Renderer", "engine.stop_exception error=%s", e.what());
        return -1;
    } catch (...) {
        MNP_LOGE_ERR("Renderer", "engine.stop_exception error=unknown");
        return -1;
    }
}

int mnp_render_gl_render_frame(int fbo, int w, int h) {
    try {
        std::lock_guard<std::mutex> lk(g_impl_mutex);
        if (!g_impl || !g_impl->running || !g_impl->pipeline) {
            return -1;
        }
        if (w <= 0 || h <= 0) {
            return -2;
        }
        RenderImpl* im = g_impl;
        std::lock_guard<std::mutex> glk(im->gl_mutex);

        // 没有 current GL 上下文时不许假装画成功：GL 调用会静默变成空操作，
        // 宿主回读到黑屏却拿到 rc=1（嵌入式 selftest 曾因此把"没画"当成"画了"）。
        if (!glGetString(GL_VERSION)) {
            return -3;
        }

        if (!im->gl_owner_ctx) im->gl_owner_ctx = currentGlContext();

        // 宿主上下文第一次就绪时挂接零拷贝 sink（失败一次即定局）
        maybe_attach_sink(im);

        struct FrameOwner {
            AVFrame* p;
            explicit FrameOwner(AVFrame* f) : p(f) {}
            ~FrameOwner() { if (p) av_frame_free(&p); }
        };
        FrameOwner frame_owner(im->pipeline->lockDisplayFrame());
        AVFrame* f = frame_owner.p;
        if (!f) {
            return 0;  // 尚无可显示帧
        }

        // pinned 异步帧：等 DtoH 拷贝完成再读（原生渲染器在 upload 前同样调用）。
        // 放在 dirty-skip 之前：即使本帧跳过重绘，归还槽位前也必须先排空在途拷贝，
        // 否则下一次传输会复用仍在写入的锁页内存（4K 真窗口实测：黑屏 0/57462）。
        if (f->opaque) {
            jishi::gfx::cuda_gfx_pinned_wait(f->opaque);
        }

        // 脏帧检测：显示帧序号与目标尺寸均未变 → 跳过重绘
        uint64_t seq = im->pipeline->displayFrameSeq();
        if (seq == im->drawn_seq && fbo == im->drawn_fbo &&
            w == im->drawn_w && h == im->drawn_h) {
            return 2;   // f 由 frame_owner 析构释放
        }

        if (!im->quad_ready && !init_quad(im)) {
            return -2;  // f 由 frame_owner 析构释放
        }

        int rc;
        switch (f->format) {
            case AV_PIX_FMT_NV12:
            case AV_PIX_FMT_NV21:
            case AV_PIX_FMT_YUV420P:
            case AV_PIX_FMT_P010LE:
            case AV_PIX_FMT_YUV420P10LE:
                rc = draw_yuv(im, f, fbo, w, h);
                break;
            case AV_PIX_FMT_CUDA:
                rc = draw_cuda(im, f, fbo, w, h);
                break;
#ifdef _WIN32
            case AV_PIX_FMT_D3D11:
                rc = draw_d3d11(im, f, fbo, w, h);
                break;
#endif
            default:
                rc = draw_rgba(im, f, fbo, w, h);
                break;
        }
        if (rc == 1) {
            im->drawn_seq = seq;
            im->drawn_w = w;
            im->drawn_h = h;
            im->drawn_fbo = fbo;
            im->pipeline->notifyFramePresented(seq);
        }
        return rc;
    } catch (const std::exception& e) {
        MNP_LOGE_ERR("Renderer", "engine.render_exception error=%s", e.what());
        return -4;
    } catch (...) {
        MNP_LOGE_ERR("Renderer", "engine.render_exception error=unknown");
        return -4;
    }
}

void mnp_render_gl_report_swap(void) {
    // 预留：显示节奏换手后的时序锚定回报（当前时序决策全在管线内部）
}

// 【嵌入式前端·状态查询】同进程直读管线快照。
//
// 为什么直读而不只靠 mnp_ctl_get_state：状态 map 由渲染循环 500ms 节流写入
// （headless 也会写，但首帧/暂停/刚启动的窗口内可能尚未刷新）。本函数绕过
// 状态表，直接问管线（只读、加锁），给宿主一个无延迟的基础状态快照。
// 支持键：pos / dur / paused / eof / frame_ready / volume / speed / width / height
// 以及结构化诊断键：renders / drops / sync_diff_ms / queue / fps / decode_ms /
// render_ms / gpu_pass_ms / decode_backend / render_backend / stall_cause / metrics_json
//（与 PlayerController::queryState 对应项语义一致；metrics_json 建议 cap >= 512，
//   Python SDK state() 使用 1024 缓冲）。
// 状态键读取（基础键 + 共享诊断键）；未知键返回 false。
static bool queryRenderStateValue(jishi::pipeline::AsyncPipeline& p,
                                  const char* key, std::string* out) {
    std::string v;
    char num[32];
    if (strcmp(key, "pos") == 0) {
        // 内核口径：任何片长下位置不为负，且不越过片长
        double t = p.getCurrentTime();
        const double d = p.getDuration();
        if (!std::isfinite(t) || t < 0.0) t = 0.0;
        if (d > 0 && t > d) t = d;
        snprintf(num, sizeof(num), "%.3f", t);
        v = num;
    } else if (strcmp(key, "dur") == 0) {
        snprintf(num, sizeof(num), "%.3f", p.getDuration());
        v = num;
    } else if (strcmp(key, "paused") == 0) {
        v = p.isPaused() ? "1" : "0";
    } else if (strcmp(key, "eof") == 0) {
        v = p.eofReached() ? "1" : "0";
    } else if (strcmp(key, "frame_ready") == 0) {
        v = (!p.hasVideoStream() || p.hasDisplayFrame()) ? "1" : "0";
    } else if (strcmp(key, "volume") == 0) {
        v = std::to_string(p.getVolume());
    } else if (strcmp(key, "speed") == 0) {
        snprintf(num, sizeof(num), "%.3f", p.getSpeed());
        v = num;
    } else if (strcmp(key, "width") == 0) {
        v = std::to_string(p.getVideoWidth());
    } else if (strcmp(key, "height") == 0) {
        v = std::to_string(p.getVideoHeight());
    } else if (!jishi::pipeline::queryDiagnosticState(
                   p, key, p.isPaused() ? 1 : 0, p.eofReached() ? 1 : 0, &v)) {
        return false;
    }
    if (out) *out = v;
    return true;
}

int mnp_render_query_state(const char* key, char* buf, int cap) {
    if (!key || !buf || cap <= 0) {
        return 0;
    }
    buf[0] = '\0';   // 所有返回 0 的分支都保证留下合法空字符串，不残留旧内容
    try {
        std::lock_guard<std::mutex> lk(g_impl_mutex);
        if (!g_impl || !g_impl->pipeline) {
            return 0;
        }
        std::string v;
        if (!queryRenderStateValue(*g_impl->pipeline, key, &v)) {
            return 0;  // 未知键（buf 已是空串）
        }
        const int n = (int)v.size();
        if (n >= cap) {
            return 0;  // 缓冲不足（buf 保持空串，不截断写出半截值）
        }
        memcpy(buf, v.c_str(), (size_t)n + 1);
        return n;
    } catch (...) {
        buf[0] = '\0';
        return 0;
    }
}

int mnp_render_query_diag(char* buf, int cap) {
    if (!buf || cap <= 0) return 0;
    buf[0] = '\0';
    try {
        std::lock_guard<std::mutex> lk(g_impl_mutex);
        if (!g_impl || !g_impl->pipeline) return 0;
        jishi::pipeline::AsyncPipeline& p = *g_impl->pipeline;
        const std::string json = jishi::control::diagReportLineFromQuery(
            [&p](const char* key) {
                std::string v;
                return queryRenderStateValue(p, key, &v) ? v : std::string();
            });
        const int n = (int)json.size();
        if (n >= cap) return 0;
        memcpy(buf, json.c_str(), (size_t)n + 1);
        return n;
    } catch (...) {
        buf[0] = '\0';
        return 0;
    }
}

int mnp_render_export_diag(const char* path) {
    std::string json;
    try {
        {
            std::lock_guard<std::mutex> lk(g_impl_mutex);
            if (!g_impl || !g_impl->pipeline) return -1;
            jishi::pipeline::AsyncPipeline& p = *g_impl->pipeline;
            json = jishi::control::diagReportLineFromQuery(
                [&p](const char* key) {
                    std::string v;
                    return queryRenderStateValue(p, key, &v) ? v : std::string();
                });
        }
        const std::string target =
            (path && *path) ? std::string(path)
                            : jishi::control::diagDefaultReportPath();
        return jishi::control::diagWriteReportFile(target, json) ? 0 : -2;
    } catch (...) {
        return -1;
    }
}

int mnp_render_gl_running(void) {
    try {
        std::lock_guard<std::mutex> lk(g_impl_mutex);
        return (g_impl && g_impl->running) ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int mnp_render_gl_forget_context(void) {
    try {
        std::lock_guard<std::mutex> lk(g_impl_mutex);
        if (!g_impl) {
            return 0;
        }
        RenderImpl* im = g_impl;
        std::lock_guard<std::mutex> glk(im->gl_mutex);
        void* cur_ctx = currentGlContext();
        // 只有“当前有 GL 上下文且与创建资源的属主上下文相同”时，glDelete* 删的才是
        // 这批句柄原本指向的对象；上下文已销毁/已切换时句柄编号可能已被新上下文重用，
        // 只能丢弃本地记录，绝不在新上下文里按旧编号删对象。
        const bool same_owner_context =
            (cur_ctx != nullptr && im->gl_owner_ctx != nullptr &&
             cur_ctx == im->gl_owner_ctx);
        if (!same_owner_context) {
            const bool any = (im->quad_ready || im->rgba_ready || im->yuv.ready ||
                              im->yuv.prog != 0 || im->cuda.available ||
                              im->cuda.tex_y != 0 || im->gl_owner_ctx != nullptr);
#ifdef _WIN32
            const bool any_win = (im->dx.inst != nullptr || im->dx.gl_device != nullptr);
#else
            const bool any_win = false;
#endif
            zeroGlHandlesNoDelete(im);
            im->gl_owner_ctx = nullptr;
            if (any || any_win) {
                MNP_LOGI_ERR("Renderer",
                             "gl.handles_dropped mode=no_delete_cross_context");
                return 1;
            }
            return 0;
        }

        bool any = false;
        // 同上下文内显式释放：互操作对象先解绑再删 GL 纹理。
        if (im->cuda.available || im->cuda.tex_y) {
            cuda_cleanup(im);
            any = true;
        }
        im->sink_checked = false;
#ifdef _WIN32
        if (im->dx.inst || im->dx.gl_device) {
            dx_cleanup(im);
            any = true;
        }
#endif
        if (im->quad_ready) {
            glDeleteVertexArrays(1, &im->vao);
            glDeleteBuffers(1, &im->vbo);
            im->quad_ready = false;
            im->vao = 0;
            im->vbo = 0;
            any = true;
        }
        if (im->rgba_ready) {
            glDeleteTextures(1, &im->tex_rgba);
            glDeleteProgram(im->prog_rgba);
            im->rgba_ready = false;
            im->tex_rgba = 0;
            im->prog_rgba = 0;
            im->tex_w = 0;
            im->tex_h = 0;
            any = true;
        }
        if (im->yuv.ready) {
            destroy_yuv_resources(im);
            any = true;
        }
        if (im->yuv.prog) {
            glDeleteProgram(im->yuv.prog);
            im->yuv.prog = 0;
            any = true;
        }
        im->drawn_seq = UINT64_MAX;  // 强制下次重绘
        im->drawn_w = 0;
        im->drawn_h = 0;
        im->drawn_fbo = -1;
        im->gl_owner_ctx = nullptr;
        if (any) {
            MNP_LOGI_ERR("Renderer", "gl.resources_dropped mode=in_owner_context");
        }
        return any ? 1 : 0;
    } catch (...) {
        return 0;
    }
}

int mnp_render_version(void) {
    return MNP_RENDER_ABI_VERSION;
}

// sink 能力查询：宿主必须在自己的 GL 上下文 current 时调用。
int mnp_render_gl_query_sink_caps(MnpRenderSinkCaps* out) {
    try {
    if (!out) return -2;
    // 【复审修复】版本必须匹配；0 视为"调用方未填"（Qt ctypes 结构体零初始化，
    // 旧行为就是库回填）——非 0 且不等于本版才拒绝。
    if (out->abi_version != 0 && out->abi_version != MNP_RENDER_ABI_VERSION) return -2;
    std::memset(out, 0, sizeof(*out));
    out->abi_version = MNP_RENDER_ABI_VERSION;
    out->kind = MNP_RENDER_SINK_GL;

#ifdef _WIN32
    if (!wglGetCurrentContext()) return -1;
    auto getext = (PFN_wglGetExtensionsStringARB)
        wglGetProcAddress("wglGetExtensionsStringARB");
    HDC dc = wglGetCurrentDC();
    const char* exts = (getext && dc) ? getext(dc) : nullptr;
    if (exts && strstr(exts, "WGL_NV_DX_interop2")) {
        out->flags |= MNP_RENDER_SINK_GL_D3D11_INTEROP;
    }
#else
    // Qt6 在 X11/WSLg 上走 EGL：glXGetCurrentContext() 恒空会让宿主
    // 永远读到"no current GL context"。用 GL 自身的查询判就绪（GLX/EGL 通用）。
    if (!glGetString(GL_VERSION)) return -1;
#endif
    out->flags |= MNP_RENDER_SINK_GL_CPU_UPLOAD;
    const char* renderer = (const char*)glGetString(GL_RENDERER);
    const char* vendor = (const char*)glGetString(GL_VENDOR);
    if (renderer) std::snprintf(out->renderer, sizeof(out->renderer), "%s", renderer);
    if (vendor) std::snprintf(out->vendor, sizeof(out->vendor), "%s", vendor);

    std::lock_guard<std::mutex> lk(g_impl_mutex);
    if (g_impl && g_impl->pipeline) {
        if (g_impl->cuda.available) {
            out->active_flags = MNP_RENDER_SINK_GL_CUDA_INTEROP;
        }
#ifdef _WIN32
        else if (g_impl->dx.available) {
            out->active_flags = MNP_RENDER_SINK_GL_D3D11_INTEROP;
        }
#endif
        else {
            out->active_flags = MNP_RENDER_SINK_GL_CPU_UPLOAD;
        }
    }
    return 0;
    } catch (...) {
        if (out) out->flags = 0;
        return -1;
    }
}

}  // extern "C"
