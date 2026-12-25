#include "cuda_gfx.h"
#include "util/log.h"

// 【方案1：CUDA-GL 零拷贝】
// 通过 dlopen/LoadLibrary 加载 CUDA Driver API，编译期不依赖 CUDA SDK。

#include <iostream>
#include <cstring>
#include <cstdio>
#include <string>
#include <vector>
#include <memory>
#include <mutex>
#include <condition_variable>
#include <atomic>
#include <algorithm>
#include <chrono>

extern "C" {
    #include <libavutil/frame.h>
    #include <libavutil/buffer.h>
    #include <libavutil/hwcontext.h>
    #include <libavutil/pixfmt.h>
}

#include <cstdlib>
#ifdef _WIN32
    #include <windows.h>
    #include <malloc.h>
#else
    #include <dlfcn.h>
#endif

namespace jishi { namespace gfx {

namespace {

// ─────────────────────────────────────────────────────
// CUDA Driver API 最小类型镜像（与官方 cuda.h 布局一致）
// ─────────────────────────────────────────────────────
typedef int CUresult;
#if defined(_WIN64) || defined(__LP64__)
typedef unsigned long long CUdeviceptr;
#else
typedef unsigned int CUdeviceptr;
#endif
typedef void* CUcontext;
typedef void* CUstream;
typedef void* CUarray;
typedef void* CUgraphicsResource;
typedef void* CUevent;
typedef int CUdevice;   // 设备名查询

typedef struct MnpCUDAMemcpy2D {
    size_t srcXInBytes;  size_t srcY;
    unsigned int srcMemoryType;
    const void* srcHost;  CUdeviceptr srcDevice;  CUarray srcArray;  size_t srcPitch;
    size_t dstXInBytes;  size_t dstY;
    unsigned int dstMemoryType;
    void* dstHost;  CUdeviceptr dstDevice;  CUarray dstArray;  size_t dstPitch;
    size_t WidthInBytes;  size_t Height;
} MnpCUDAMemcpy2D;

enum {
    CU_MEMORYTYPE_HOST   = 0x01,
    CU_MEMORYTYPE_DEVICE = 0x02,
    CU_MEMORYTYPE_ARRAY  = 0x03,
};
enum { CU_EVENT_BLOCKING_SYNC = 0x02 };
enum { CU_STREAM_NON_BLOCKING = 0x01 };
enum { CU_MEMHOSTALLOC_PORTABLE = 0x01, CU_MEMHOSTALLOC_DEVICEMAP = 0x02 };
enum { CU_POINTER_ATTRIBUTE_CONTEXT = 1 };
enum { GL_TEXTURE_2D_ENUM = 0x0DE1 };

// ─────────────────────────────────────────────────────
// Driver API 函数指针
// ─────────────────────────────────────────────────────
typedef CUresult (*pfn_cuInit)(unsigned);
typedef CUresult (*pfn_cuCtxPushCurrent)(CUcontext);
typedef CUresult (*pfn_cuCtxPopCurrent)(CUcontext*);
typedef CUresult (*pfn_cuCtxGetCurrent)(CUcontext*);
typedef CUresult (*pfn_cuCtxGetDevice)(CUdevice*);
typedef CUresult (*pfn_cuDeviceGetName)(char*, int, CUdevice);
typedef CUresult (*pfn_cuStreamGetCtx)(CUstream, CUcontext*);
typedef CUresult (*pfn_cuStreamCreate)(CUstream*, unsigned);
typedef CUresult (*pfn_cuStreamDestroy)(CUstream);
typedef CUresult (*pfn_cuStreamSynchronize)(CUstream);
typedef CUresult (*pfn_cuMemcpy2DAsync)(const MnpCUDAMemcpy2D*, CUstream);
typedef CUresult (*pfn_cuMemcpy2D)(const MnpCUDAMemcpy2D*);
typedef CUresult (*pfn_cuPointerGetAttribute)(void*, unsigned, CUdeviceptr);
typedef CUresult (*pfn_cuEventCreate)(CUevent*, unsigned);
typedef CUresult (*pfn_cuEventRecord)(CUevent, CUstream);
typedef CUresult (*pfn_cuEventSynchronize)(CUevent);
typedef CUresult (*pfn_cuEventDestroy)(CUevent);
typedef CUresult (*pfn_cuMemAllocHost)(void**, size_t);
typedef CUresult (*pfn_cuMemHostAlloc)(void**, size_t, unsigned);
typedef CUresult (*pfn_cuMemFreeHost)(void*);
typedef CUresult (*pfn_cuGraphicsGLRegisterImage)(CUgraphicsResource*, unsigned, unsigned, unsigned);
typedef CUresult (*pfn_cuGraphicsUnregisterResource)(CUgraphicsResource);
typedef CUresult (*pfn_cuGraphicsMapResources)(unsigned, CUgraphicsResource*, CUstream);
typedef CUresult (*pfn_cuGraphicsUnmapResources)(unsigned, CUgraphicsResource*, CUstream);
typedef CUresult (*pfn_cuGraphicsSubResourceGetMappedArray)(CUarray*, CUgraphicsResource, unsigned, unsigned);

struct CudaFns {
    bool ok = false;
    pfn_cuInit cuInit = nullptr;
    pfn_cuCtxPushCurrent cuCtxPushCurrent = nullptr;
    pfn_cuCtxPopCurrent cuCtxPopCurrent = nullptr;
    pfn_cuCtxGetCurrent cuCtxGetCurrent = nullptr;
    pfn_cuCtxGetDevice cuCtxGetDevice = nullptr;
    pfn_cuDeviceGetName cuDeviceGetName = nullptr;
    pfn_cuStreamGetCtx cuStreamGetCtx = nullptr;
    pfn_cuStreamCreate cuStreamCreate = nullptr;
    pfn_cuStreamDestroy cuStreamDestroy = nullptr;
    pfn_cuStreamSynchronize cuStreamSynchronize = nullptr;
    pfn_cuMemcpy2DAsync cuMemcpy2DAsync = nullptr;
    pfn_cuMemcpy2D cuMemcpy2D = nullptr;
    pfn_cuPointerGetAttribute cuPointerGetAttribute = nullptr;
    pfn_cuEventCreate cuEventCreate = nullptr;
    pfn_cuEventRecord cuEventRecord = nullptr;
    pfn_cuEventSynchronize cuEventSynchronize = nullptr;
    pfn_cuEventDestroy cuEventDestroy = nullptr;
    pfn_cuMemAllocHost cuMemAllocHost = nullptr;
    pfn_cuMemHostAlloc cuMemHostAlloc = nullptr;
    pfn_cuMemFreeHost cuMemFreeHost = nullptr;
    pfn_cuGraphicsGLRegisterImage cuGraphicsGLRegisterImage = nullptr;
    pfn_cuGraphicsUnregisterResource cuGraphicsUnregisterResource = nullptr;
    pfn_cuGraphicsMapResources cuGraphicsMapResources = nullptr;
    pfn_cuGraphicsUnmapResources cuGraphicsUnmapResources = nullptr;
    pfn_cuGraphicsSubResourceGetMappedArray cuGraphicsSubResourceGetMappedArray = nullptr;
};

static CudaFns g_fns;
static void* g_lib = nullptr;

static void* open_libcuda() {
#ifdef _WIN32
    return (void*)LoadLibraryA("nvcuda.dll");
#else
    return dlopen("libcuda.so.1", RTLD_NOW | RTLD_GLOBAL);
#endif
}

static void* resolve_sym(void* lib, const char* name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

static bool cuda_gfx_load() {
    static bool loaded = false;
    static bool tried = false;
    if (tried) return loaded;
    tried = true;

    g_lib = open_libcuda();
    if (!g_lib) {
        MNP_LOGW_STREAM_ERR("Decoder", "cuda.load state=disabled reason=libcuda_unavailable");
        return false;
    }

// CUDA 64 位 ABI：官方 cuda.h 把多数 API 别名到 *_v2；直接取未版本化
// legacy 符号会在新上下文里报 201（实测 cuMemAlloc/cuMemGetInfo/
// cuMemcpy2DAsync 全部 201，而 ctx 查询/同步正常）。优先 _v2，缺失再回退。
#define MNP_SYM(field, name) \
    g_fns.field = (pfn_##field)resolve_sym(g_lib, name "_v2"); \
    if (!g_fns.field) g_fns.field = (pfn_##field)resolve_sym(g_lib, name); \
    if (!g_fns.field) { MNP_LOGW_STREAM_ERR("Decoder", "cuda.load state=disabled reason=symbol_missing name=" << name); return false; }

    MNP_SYM(cuInit, "cuInit")
    MNP_SYM(cuCtxPushCurrent, "cuCtxPushCurrent")
    MNP_SYM(cuCtxPopCurrent, "cuCtxPopCurrent")
    MNP_SYM(cuCtxGetCurrent, "cuCtxGetCurrent")
    MNP_SYM(cuCtxGetDevice, "cuCtxGetDevice")
    MNP_SYM(cuDeviceGetName, "cuDeviceGetName")
    MNP_SYM(cuStreamGetCtx, "cuStreamGetCtx")
    MNP_SYM(cuStreamCreate, "cuStreamCreate")
    MNP_SYM(cuStreamDestroy, "cuStreamDestroy")
    MNP_SYM(cuStreamSynchronize, "cuStreamSynchronize")
    MNP_SYM(cuMemcpy2DAsync, "cuMemcpy2DAsync")
    MNP_SYM(cuMemcpy2D, "cuMemcpy2D")
    MNP_SYM(cuPointerGetAttribute, "cuPointerGetAttribute")
    MNP_SYM(cuEventCreate, "cuEventCreate")
    MNP_SYM(cuEventRecord, "cuEventRecord")
    MNP_SYM(cuEventSynchronize, "cuEventSynchronize")
    MNP_SYM(cuEventDestroy, "cuEventDestroy")
    MNP_SYM(cuMemAllocHost, "cuMemAllocHost")
    MNP_SYM(cuMemHostAlloc, "cuMemHostAlloc")
    MNP_SYM(cuMemFreeHost, "cuMemFreeHost")
    MNP_SYM(cuGraphicsGLRegisterImage, "cuGraphicsGLRegisterImage")
    MNP_SYM(cuGraphicsUnregisterResource, "cuGraphicsUnregisterResource")
    MNP_SYM(cuGraphicsMapResources, "cuGraphicsMapResources")
    MNP_SYM(cuGraphicsUnmapResources, "cuGraphicsUnmapResources")
    MNP_SYM(cuGraphicsSubResourceGetMappedArray, "cuGraphicsSubResourceGetMappedArray")
#undef MNP_SYM

    if (g_fns.cuInit(0) != 0) {
        MNP_LOGW_STREAM_ERR("Decoder", "cuda.load state=disabled reason=cuinit_failed");
        return false;
    }
    g_fns.ok = true;
    loaded = true;
    MNP_LOGD_OUT("Decoder", "CUDA driver API loaded");
    return true;
}

// ─────────────────────────────────────────────────────
// CUDA 上下文（来自 FFmpeg 的 AVHWDeviceContext）
// ─────────────────────────────────────────────────────
static CUcontext g_ctx = nullptr;
static CUstream g_stream = nullptr;
static bool g_own_stream = false;
static bool g_ctx_ready = false;
static std::string g_device_name;   // 当前上下文设备名

// RAII：将 FFmpeg 的 CUDA 上下文压入当前线程
struct CtxGuard {
    bool pushed = false;
    CtxGuard() {
        if (g_fns.ok && g_ctx && g_fns.cuCtxPushCurrent(g_ctx) == 0) pushed = true;
    }
    ~CtxGuard() {
        if (pushed) { CUcontext prev = nullptr; g_fns.cuCtxPopCurrent(&prev); }
    }
};

// ─────────────────────────────────────────────────────
// 模式 2：interop 状态（渲染线程专用）
// ─────────────────────────────────────────────────────
static CUgraphicsResource g_res_y = nullptr;
static CUgraphicsResource g_res_uv = nullptr;
static unsigned g_reg_y = 0, g_reg_uv = 0;
static int g_reg_w = 0, g_reg_h = 0;
// 注册时绑定的 CUDA 上下文。换台会换解码器/设备上下文，旧资源在新上下文里
// 既不能映射也不能注销；只比纹理 ID 会把旧资源当成“已注册”。
static CUcontext g_reg_ctx = nullptr;
static std::atomic<bool> g_interop_broken{false};
static std::atomic<bool> g_interop_err_logged{false};
static std::atomic<int> g_last_gl_interop_err{0};
static const char* g_last_gl_interop_reason = "none";

static std::atomic<int> g_interop_fail_streak{0};   // 连续 interop 失败次数（成功清零）

static void mark_interop_broken(const char* where, CUresult r) {
    // 记录真实失败环节与返回码：降级日志若只写固定 reason，取证会失真。
    // 连续 3 次才判定 interop 基础设施破裂（与 Renderer::noteInteropFailure
    // 同口径）：此前任一瞬时失败即永久置 g_interop_broken，使上层的"3 次
    // 重试、成功清零"形同虚设，一次抖动就把整场 4K 变成 CPU 回拷。
    g_last_gl_interop_reason = where;
    if (r != 0) g_last_gl_interop_err.store((int)r);
    const int streak = g_interop_fail_streak.fetch_add(1, std::memory_order_relaxed) + 1;
    if (streak >= 3) {
        g_interop_broken.store(true, std::memory_order_release);
        bool expected = false;
        if (g_interop_err_logged.compare_exchange_strong(expected, true)) {
            MNP_LOGW_STREAM_ERR("Decoder", "cuda.interop state=broken where=" << where
                            << " CUresult=" << r << " retries=" << streak
                            << " limit=3 action=cpu_transfer");
        }
        return;
    }
    MNP_LOGW_STREAM_ERR("Decoder", "cuda.interop state=retry where=" << where
                    << " CUresult=" << r << " retry=" << streak << " limit=3");
}

// 输入帧/上下文状态类错误：不视为 interop 基础设施故障、不计入降级计数，
// 返回 false 让下一帧走重注册或正常路径恢复（仅记录原因供诊断）。
static void note_interop_nonfatal(const char* where) {
    g_last_gl_interop_reason = where;
}

// ─────────────────────────────────────────────────────
// 模式 1：锁页内存槽位环（demux 线程提交 / 渲染线程等待）
// ─────────────────────────────────────────────────────
static constexpr uint32_t kSlotMagic = 0x4D4E5050u;  // "MNPP"

struct PinSlot {
    uint32_t magic = kSlotMagic;
    void* base = nullptr;        // 锁页内存：Y 平面在前，UV 平面紧随其后
    size_t total = 0;
    CUevent ev = nullptr;
    std::atomic<bool> in_flight{false};
    bool active = false;         // 正被某个 AVFrame 引用（g_slot_mutex 保护）
};

static std::vector<std::unique_ptr<PinSlot>> g_slots;
static size_t g_slot_total = 0;
static size_t g_y_size = 0;
static int g_slot_count = 0;
static int g_slot_next = 0;
static int g_y_pitch = 0, g_uv_pitch = 0;
static int g_bpp = 0;                    // 每采样字节数：NV12=1，P010=2（10-bit 支持）
static AVPixelFormat g_sw_fmt = AV_PIX_FMT_NONE;  // 槽位环对应的 SW 像素格式
static int g_slot_w = 0, g_slot_h = 0;            // 槽位环对应的分辨率
static std::mutex g_slot_mutex;
static std::condition_variable g_slot_cv;
static std::atomic<bool> g_pinned_shutdown{false};
static std::atomic<bool> g_pinned_failed{false};
// 槽位内存/DtoH 拷贝的运行期降级标志（WSLg 等环境）；按场复位，见 init_pinned_slots。
static bool g_malloc_ring = false;
static bool g_use_sync_memcpy = false;   // WSLg dxg 可能仅实现同步 DtoH
static bool g_use_ffmpeg_transfer = false;  // 裸 memcpy2D 完全不可用：用 FFmpeg 内建 DtoH 写槽位
static int g_ff_fail_count = 0;

static bool init_pinned_slots(int width, int height, AVPixelFormat sw_format) {
    // 新的一轮初始化：清掉上一场留下的关闭/失败闩，否则一次失败会让后续每场都走同步回读。
    g_pinned_shutdown = false;
    g_pinned_failed = false;
    // 降级路径标志同样按场复位：否则上一场 WSLg 锁页 DMA 不可用留下的
    // g_malloc_ring 会让新场用 cuMemHostAlloc 取得的锁页内存在释放时走错
    // free 路径（分配/释放不配对）；g_use_* 残留也会让新场永久停在降级拷贝。
    g_malloc_ring = false;
    g_use_sync_memcpy = false;
    g_use_ffmpeg_transfer = false;
    g_ff_fail_count = 0;
    // 打包布局：stride = width × bpp 字节。
    // NV12: Y 每行 width 字节，UV 每行 width/2×2 = width 字节；
    // P010: Y 每行 width×2 字节，UV 每行 width/2 纹素×4 = width×2 字节。
    // 与 GL PBO 上传路径的"紧凑布局快路径"（src_stride == tex_w*bpp）对齐。
    g_bpp = (sw_format == AV_PIX_FMT_P010LE || sw_format == AV_PIX_FMT_P010BE) ? 2 : 1;
    g_sw_fmt = sw_format;
    g_slot_w = width;
    g_slot_h = height;
    g_y_pitch = width * g_bpp;
    g_uv_pitch = width * g_bpp;
    g_y_size = (size_t)width * height * g_bpp;
    g_slot_total = g_y_size + (size_t)width * (height / 2) * g_bpp;

    constexpr int kSlotCount = 4;  // 三缓冲 + 1 余量，≈1.5×W×H×4B（4K 约 50MB）
    CtxGuard g;
    if (!g.pushed) return false;

    for (int i = 0; i < kSlotCount; i++) {
        auto s = std::make_unique<PinSlot>();
        CUresult r = g_fns.cuMemAllocHost(&s->base, g_slot_total);
        if (r != 0 || !s->base) {
            // WSLg 下 cuMemAllocHost 可能不被支持，尝试 cuMemHostAlloc 备选
            // （PORTABLE|DEVICEMAP：导出设备映射，异步 DMA 需要设备可寻址；
            //   若驱动不支持该标志组合则退回纯 PORTABLE）
            r = g_fns.cuMemHostAlloc(&s->base, g_slot_total,
                                     CU_MEMHOSTALLOC_PORTABLE | CU_MEMHOSTALLOC_DEVICEMAP);
            if (r != 0 || !s->base) {
                r = g_fns.cuMemHostAlloc(&s->base, g_slot_total, CU_MEMHOSTALLOC_PORTABLE);
            }
        }
        if (r != 0 || !s->base) {
            MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned.alloc_failed bytes=" << g_slot_total
                            << " CUresult=" << r << " -> pinned mode unavailable");
            g_slot_count = i;
            return g_slot_count > 0;  // 至少 1 个槽位也可用（牺牲流水深度）
        }
        if (g_fns.cuEventCreate(&s->ev, CU_EVENT_BLOCKING_SYNC) != 0) {
            g_fns.cuMemFreeHost(s->base);
            MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned.event_create_failed");
            g_slot_count = i;
            return g_slot_count > 0;
        }
        s->total = g_slot_total;
        g_slots.push_back(std::move(s));
        g_slot_count = i + 1;
    }
    MNP_LOGD_STREAM_OUT("Decoder", "pinned ring ready: " << g_slot_count << " slots x "
                    << (g_slot_total / (1024 * 1024)) << " MB (pinned)");
    return true;
}

static void release_slot_notify(PinSlot* s) {
    {
        std::lock_guard<std::mutex> lk(g_slot_mutex);
        s->active = false;
    }
    g_slot_cv.notify_all();
}

static PinSlot* acquire_slot() {
    std::unique_lock<std::mutex> lk(g_slot_mutex);
    for (;;) {
        for (int i = 0; i < g_slot_count; i++) {
            int idx = (g_slot_next + i) % g_slot_count;
            if (!g_slots[idx]->active) {
                g_slots[idx]->active = true;
                g_slot_next = (idx + 1) % g_slot_count;
                return g_slots[idx].get();
            }
        }
        if (g_pinned_shutdown.load()) return nullptr;
        // 环耗尽（渲染消费慢）：等待渲染线程释放槽位
        g_slot_cv.wait_for(lk, std::chrono::milliseconds(50));
        if (g_pinned_shutdown.load()) return nullptr;
    }
}

static void pinned_slot_release(void* opaque, uint8_t* /*data*/) {
    PinSlot* s = (PinSlot*)opaque;
    if (!s || s->magic != kSlotMagic) return;  // 防御非本模块的 opaque
    release_slot_notify(s);
}

// ── 槽位内存：默认锁页；WSLg 锁页 DMA 不可用时降级为普通内存环 ──
static void* g_scratch = nullptr;        // 一次性诊断缓冲（普通内存）

static void* alloc_slot_mem(size_t size) {
#ifdef _WIN32
    return _aligned_malloc(size, 4096);
#else
    void* p = nullptr;
    if (posix_memalign(&p, 4096, size) != 0) return nullptr;
    return p;
#endif
}

static void free_slot_mem(void* p, bool malloc_ring) {
    if (!p) return;
    if (malloc_ring) {
#ifdef _WIN32
        _aligned_free(p);
#else
        free(p);
#endif
        return;
    }
    g_fns.cuMemFreeHost(p);
}

static bool ensure_scratch() {
    if (g_scratch) return true;
    g_scratch = alloc_slot_mem(g_slot_total);
    return g_scratch != nullptr;
}

// 重建槽位环为普通内存（保留紧凑打包与槽位复用，仅失去锁页 DMA 异步性）
static void rebuild_ring_malloc() {
    g_malloc_ring = true;
    for (auto& sp : g_slots) {
        PinSlot& s = *sp;
        free_slot_mem(s.base, false);  // 原内存是锁页分配
        s.base = alloc_slot_mem(s.total);
    }
    if (g_scratch) { free_slot_mem(g_scratch, true); g_scratch = nullptr; }
}

// DtoH 拷贝统一入口：按 g_use_sync_memcpy 选择同步/异步
static CUresult dtoh_copy(MnpCUDAMemcpy2D& y, MnpCUDAMemcpy2D& uv, CUstream stream) {
    if (g_use_sync_memcpy) {
        CUresult r = g_fns.cuMemcpy2D(&y);
        if (r != 0) return r;
        return g_fns.cuMemcpy2D(&uv);
    }
    CUresult r = g_fns.cuMemcpy2DAsync(&y, stream);
    if (r != 0) return r;
    return g_fns.cuMemcpy2DAsync(&uv, stream);
}

// 用槽位内存组装 CPU 帧（NV12/P010，free 时槽位自动归还）
static AVFrame* build_slot_cpu_frame(PinSlot* slot, const AVFrame* hw_frame) {
    AVFrame* f = av_frame_alloc();
    if (!f) return nullptr;
    f->format = g_sw_fmt;
    f->width = hw_frame->width;
    f->height = hw_frame->height;
    f->buf[0] = av_buffer_create((uint8_t*)slot->base, g_slot_total,
                                 pinned_slot_release, slot, 0);
    if (!f->buf[0]) { av_frame_free(&f); return nullptr; }
    f->data[0] = (uint8_t*)slot->base;
    f->data[1] = (uint8_t*)slot->base + g_y_size;
    f->linesize[0] = g_y_pitch;
    f->linesize[1] = g_uv_pitch;
    f->extended_data = f->data;
    f->opaque = slot;
    return f;
}

} // anonymous namespace

// ─────────────────────────────────────────────────────
// 公共接口
// ─────────────────────────────────────────────────────

void cuda_gfx_set_context(AVBufferRef* cuda_hw_device_ctx) {
    if (!cuda_gfx_load() || !cuda_hw_device_ctx) return;

    // AVCUDADeviceContext 布局镜像（3 个指针，避免依赖 CUDA SDK 的 cuda.h）
    struct MnpCUDADeviceCtx { void* cuda_ctx; void* stream; void* internal; };
    AVHWDeviceContext* dctx = (AVHWDeviceContext*)cuda_hw_device_ctx->data;
    MnpCUDADeviceCtx* cctx = (MnpCUDADeviceCtx*)dctx->hwctx;

    CUcontext new_ctx = (CUcontext)cctx->cuda_ctx;
    if (!new_ctx) {
        MNP_LOGW_STREAM_ERR("Decoder", "cuda.context state=null");
        return;
    }
    if (g_ctx && new_ctx != g_ctx) {
        // 兜底：正常路径由 Decoder::init 先调 cuda_gfx_release_session()（旧上下文
        // 仍有效时注销资源/释放锁页环）。走到这里说明旧上下文可能已经销毁，
        // 不能再执行任何 CUDA 调用，只能丢弃句柄，避免拿旧事件同步或越界写。
        g_res_y = nullptr;
        g_res_uv = nullptr;
        g_reg_y = g_reg_uv = 0;
        g_reg_w = g_reg_h = 0;
        g_reg_ctx = nullptr;
        g_interop_broken.store(false, std::memory_order_release);
        g_interop_fail_streak.store(0, std::memory_order_relaxed);
        g_interop_err_logged.store(false, std::memory_order_relaxed);
        g_last_gl_interop_err.store(0);
        g_last_gl_interop_reason = "none";
        {
            std::lock_guard<std::mutex> lk(g_slot_mutex);
            g_slots.clear();          // 旧上下文已回收其锁页内存/事件
            g_slot_count = 0;
        }
        g_scratch = nullptr;
        g_pinned_shutdown = false;
        g_pinned_failed = false;
        // 旧 stream 属于旧上下文，可能已随之销毁：只能丢弃句柄，不能再销毁它。
        g_stream = nullptr;
        g_own_stream = false;
        g_ctx_ready = false;
        MNP_LOGD_STREAM_OUT("Decoder", "cuda context changed -> interop/pinned state dropped");
    }
    g_ctx = new_ctx;
    if (!g_ctx) {
        MNP_LOGW_STREAM_ERR("Decoder", "cuda.context state=null");
        return;
    }

    {
        CtxGuard g;
        if (!g.pushed) return;
        if (cctx->stream) {
            g_stream = (CUstream)cctx->stream;
            g_own_stream = false;
        } else {
            if (g_fns.cuStreamCreate(&g_stream, CU_STREAM_NON_BLOCKING) == 0) {
                g_own_stream = true;
            }
        }
        // 设备名：headless/嵌入式（Qt 内嵌）没有 GL 渲染器可借名，
        // [DECODE] 适配器= 会写成“未取到”。pinned/interop 正需要这块卡的名字。
        CUdevice dev = 0;
        if (g_fns.cuCtxGetDevice && g_fns.cuCtxGetDevice(&dev) == 0) {
            char nm[256] = {0};
            if (g_fns.cuDeviceGetName && g_fns.cuDeviceGetName(nm, (int)sizeof(nm), dev) == 0 && nm[0]) {
                g_device_name = nm;
            }
        }
    }

    g_ctx_ready = (g_stream != nullptr);
    if (g_ctx_ready) {
        MNP_LOGD_STREAM_OUT("Decoder", "context ready: ctx=" << g_ctx
                        << " stream=" << g_stream << (g_own_stream ? " (own)" : " (ffmpeg)"));
    }
}

const char* cuda_gfx_device_name() {
    return g_device_name.c_str();
}

bool cuda_gfx_context_ready() {
    return g_ctx_ready;
}

int cuda_gfx_last_gl_interop_error() {
    return g_last_gl_interop_err.load();
}

const char* cuda_gfx_last_gl_interop_reason() {
    return g_last_gl_interop_reason ? g_last_gl_interop_reason : "none";
}

bool cuda_gfx_probe_gl_interop(unsigned probe_tex, unsigned gl_target) {
    if (!cuda_gfx_load() || !g_ctx_ready) return false;
    CtxGuard g;
    if (!g.pushed) return false;
    CUgraphicsResource res = nullptr;
    CUresult r = g_fns.cuGraphicsGLRegisterImage(&res, probe_tex, gl_target, 0);
    g_last_gl_interop_err.store((int)r);
    if (r == 0) {
        g_fns.cuGraphicsUnregisterResource(res);
        MNP_LOGI_STREAM_OUT("Decoder", "cuda.interop.probe result=supported (zero-copy path available)");
        return true;
    }
    MNP_LOGW_STREAM_ERR("Decoder", "cuda.interop.probe result=unsupported CUresult=" << r
                    << " (e.g. WSLg/hypervirtual GL) -> fallback chain");
    return false;
}

bool cuda_gfx_pinned_available() {
    return cuda_gfx_load() && g_fns.ok;
}

// ─────────────────────────────────────────────────────
// 模式 1：pinned 异步 DtoH
// ─────────────────────────────────────────────────────

AVFrame* cuda_gfx_pinned_transfer(AVFrame* hw_frame) {
    if (g_pinned_failed.load() || g_pinned_shutdown.load()) return nullptr;
    if (!cuda_gfx_load() || !g_ctx_ready) return nullptr;
    if (!hw_frame || hw_frame->format != AV_PIX_FMT_CUDA || !hw_frame->hw_frames_ctx) {
        static bool fmt_logged = false;
        if (!fmt_logged) {
            fmt_logged = true;
            MNP_LOGD_STREAM_OUT("Decoder", "cuda.pinned.frame_unexpected fmt="
                            << (hw_frame ? hw_frame->format : -1)
                            << " hw_frames_ctx=" << (hw_frame ? (void*)hw_frame->hw_frames_ctx : nullptr));
        }
        return nullptr;
    }

    AVHWFramesContext* fw = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
    if (fw->sw_format != AV_PIX_FMT_NV12 &&
        fw->sw_format != AV_PIX_FMT_P010LE && fw->sw_format != AV_PIX_FMT_P010BE) {
        static bool sw_logged = false;
        if (!sw_logged) {
            sw_logged = true;
            MNP_LOGD_STREAM_OUT("Decoder", "cuda.pinned.swfmt_unsupported sw_format=" << fw->sw_format
                            << " (expect NV12/P010)");
        }
        return nullptr;
    }

    // 槽位环按 (分辨率, 格式) 初始化。换台会换分辨率/位深：环还沿用上一场的
    // 行距与容量就会按新帧尺寸写穿锁页内存（越界），必须整环重建。
    if (g_slot_count > 0 &&
        (hw_frame->width != g_slot_w || hw_frame->height != g_slot_h ||
         fw->sw_format != g_sw_fmt)) {
        MNP_LOGD_STREAM_OUT("Decoder", "pinned ring rebuild: " << g_slot_w << "x" << g_slot_h
                        << " -> " << hw_frame->width << "x" << hw_frame->height);
        if (!cuda_gfx_release_pinned()) {
            MNP_LOGW_ERR("Decoder", "pinned ring rebuild deferred reason=active_frames");
            return nullptr;
        }
    }
    if (g_slot_count == 0 && !init_pinned_slots(hw_frame->width, hw_frame->height, fw->sw_format)) {
        g_pinned_failed = true;
        return nullptr;
    }
    if (g_sw_fmt != fw->sw_format) {
        static bool mismatch_logged = false;
        if (!mismatch_logged) {
            mismatch_logged = true;
            MNP_LOGD_STREAM_OUT("Decoder", "cuda.pinned.ring_swfmt_mismatch ("
                            << g_sw_fmt << " != " << fw->sw_format << ") -> fallback");
        }
        return nullptr;
    }

    PinSlot* slot = acquire_slot();
    if (!slot) return nullptr;

    {
        CtxGuard g;
        if (!g.pushed) { release_slot_notify(slot); return nullptr; }

        // Y 平面：设备行距 linesize[0] → 锁页内存紧凑行距 width×bpp
        MnpCUDAMemcpy2D y; memset(&y, 0, sizeof(y));
        y.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        y.srcDevice = (CUdeviceptr)hw_frame->data[0];
        y.srcPitch = (size_t)hw_frame->linesize[0];
        y.dstMemoryType = CU_MEMORYTYPE_HOST;
        y.dstHost = slot->base;
        y.dstPitch = (size_t)g_y_pitch;
        y.WidthInBytes = (size_t)hw_frame->width * g_bpp;
        y.Height = (size_t)hw_frame->height;

        // UV 交错平面：设备行距 linesize[1] → 紧凑行距 width×bpp
        // （NV12: w/2 纹素×2B；P010: w/2 纹素×2 采样×2B = 2w）
        MnpCUDAMemcpy2D uv; memset(&uv, 0, sizeof(uv));
        uv.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        uv.srcDevice = (CUdeviceptr)hw_frame->data[1];
        uv.srcPitch = (size_t)hw_frame->linesize[1];
        uv.dstMemoryType = CU_MEMORYTYPE_HOST;
        uv.dstHost = (void*)((uint8_t*)slot->base + g_y_size);
        uv.dstPitch = (size_t)g_uv_pitch;
        uv.WidthInBytes = (size_t)hw_frame->width * g_bpp;
        uv.Height = (size_t)hw_frame->height / 2;

        CUresult ry = 0;
        if (!g_use_ffmpeg_transfer) {
            ry = dtoh_copy(y, uv, g_stream);
            if (ry != 0) {
                // 诊断：当前上下文 / 流归属上下文 / 源指针归属上下文（一次性）
                static bool diag_logged = false;
                if (!diag_logged) {
                    diag_logged = true;
                    CUcontext cur = nullptr, sctx = nullptr, pctx = nullptr;
                    g_fns.cuCtxGetCurrent(&cur);
                    g_fns.cuStreamGetCtx(g_stream, &sctx);
                    CUresult rpa = g_fns.cuPointerGetAttribute(
                        &pctx, CU_POINTER_ATTRIBUTE_CONTEXT,
                        (CUdeviceptr)hw_frame->data[0]);
                    CUcontext fctx = nullptr;
                    if (hw_frame->hw_frames_ctx) {
                        auto* fw2 = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
                        if (fw2->device_ctx && fw2->device_ctx->hwctx) {
                            struct MnpCtx { void* c; void* s; void* i; };
                            fctx = (CUcontext)((MnpCtx*)fw2->device_ctx->hwctx)->c;
                        }
                    }
                    MNP_LOGD_STREAM_OUT("Decoder", "cuda.pinned.diag g_ctx=" << g_ctx << " current=" << cur
                                    << " stream_ctx=" << sctx << " src_ctx=" << pctx
                                    << " ptr_rc=" << rpa << " frame_dev_ctx=" << fctx
                                    << " stream=" << g_stream << " err=" << ry
                                    << " data0=" << (void*)hw_frame->data[0]
                                    << " pitch=" << hw_frame->linesize[0]);

                    // ① 换 NULL（legacy）流重试
                    ry = g_fns.cuMemcpy2DAsync(&y, nullptr);
                    if (ry == 0) ry = g_fns.cuMemcpy2DAsync(&uv, nullptr);
                    if (ry == 0) {
                        MNP_LOGI_STREAM_OUT("Decoder", "cuda.pinned.retry result=null_stream_ok -> switching to legacy stream");
                        g_stream = nullptr;
                        g_own_stream = false;
                    }

                    // ② 同步 memcpy 重试（WSLg dxg 可能仅实现同步 DtoH）
                    if (ry != 0) {
                        ry = g_fns.cuMemcpy2D(&y);
                        if (ry == 0) ry = g_fns.cuMemcpy2D(&uv);
                        if (ry == 0) {
                            g_use_sync_memcpy = true;
                            MNP_LOGI_STREAM_OUT("Decoder", "cuda.pinned.retry result=sync_memcpy_ok -> switching to synchronous DtoH");
                        }
                    }

                    // ③ 普通内存目标重试（判断是否锁页内存不被 WSLg DMA 支持）
                    if (ry != 0 && ensure_scratch()) {
                        y.dstHost = g_scratch;
                        uv.dstHost = (void*)((uint8_t*)g_scratch + g_y_size);
                        ry = g_fns.cuMemcpy2DAsync(&y, nullptr);
                        if (ry == 0) ry = g_fns.cuMemcpy2DAsync(&uv, nullptr);
                        if (ry == 0) {
                            MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned state=downgraded reason=pinned_dma_unusable -> rebuilding ring");
                            rebuild_ring_malloc();
                            y.dstHost = slot->base;
                            uv.dstHost = (void*)((uint8_t*)slot->base + g_y_size);
                            ry = dtoh_copy(y, uv, g_stream);
                            if (ry == 0)
                                MNP_LOGI_STREAM_OUT("Decoder", "cuda.pinned.ring state=pageable_malloc -> keeping slot ring");
                        } else {
                            MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned.retry state=failed err=" << ry);
                        }
                    }

                    // ④ 裸 memcpy2D 全面不可用：标记改用 FFmpeg 内建 DtoH 引擎
                    if (ry != 0) {
                        g_use_ffmpeg_transfer = true;
                        MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned state=downgraded reason=raw_memcpy2d_unusable -> FFmpeg DtoH engine (slot ring kept)");
                    }
                }
            }
        }

        if (ry != 0 || g_use_ffmpeg_transfer) {
            // ④ FFmpeg 内建 DtoH 引擎直接写入槽位（同步返回，规避 WSLg dxg 裸 memcpy2D 限制）
            AVFrame* f = build_slot_cpu_frame(slot, hw_frame);
            if (!f) { release_slot_notify(slot); return nullptr; }
            av_frame_copy_props(f, hw_frame);
            // av_frame_copy_props 用源帧的 opaque 覆盖目标（HW 帧为 nil），
            // 槽位指针必须在此之后重新挂上，否则渲染线程的 pinned_wait 是死判据。
            f->opaque = slot;
            if (av_hwframe_transfer_data(f, hw_frame, 0) != 0) {
                av_frame_free(&f);  // buf free → 槽位归还
                if (++g_ff_fail_count >= 5) {
                    g_pinned_failed = true;
                    MNP_LOGW_STREAM_ERR("Decoder", "cuda.pinned state=disabled reason=ffmpeg_dtoh_repeated_failure");
                }
                return nullptr;
            }
            g_ff_fail_count = 0;
            return f;  // 槽位由 f->buf[0] 持有；拷贝已同步完成，无需事件等待
        }

        g_fns.cuEventRecord(slot->ev, g_stream);
        slot->in_flight = true;
    }

    // 组装携带锁页内存的 CPU 帧（free 时槽位自动归还）
    AVFrame* f = build_slot_cpu_frame(slot, hw_frame);
    if (!f) { release_slot_notify(slot); return nullptr; }

    av_frame_copy_props(f, hw_frame);
    f->opaque = slot;   // 同上：copy_props 会把 opaque 覆盖成 nil
    return f;
}

void cuda_gfx_pinned_wait(const void* opaque_slot) {
    PinSlot* s = (PinSlot*)opaque_slot;
    if (!s || s->magic != kSlotMagic) return;  // 非本模块槽位，忽略
    if (!s->in_flight.load(std::memory_order_acquire)) return;
    if (!g_fns.ok || !g_ctx_ready) {
        s->in_flight = false;
        return;
    }
    CtxGuard g;
    if (g.pushed) {
        g_fns.cuEventSynchronize(s->ev);
    }
    s->in_flight = false;
}

// ─────────────────────────────────────────────────────
// 模式 2：CUDA-GL interop 零拷贝
// ─────────────────────────────────────────────────────

bool cuda_gfx_interop_register(unsigned tex_y, unsigned tex_uv, int width, int height) {
    if (g_interop_broken.load()) return false;
    // 注册只在“同一 CUDA 上下文 + 同一纹理 ID + 同一尺寸”时复用。
    // 换台后上下文变了，旧资源属于已销毁的上下文，复用会让 map 返回 400。
    if (g_reg_ctx == g_ctx && tex_y == g_reg_y && tex_uv == g_reg_uv &&
        width == g_reg_w && height == g_reg_h && g_res_y && g_res_uv) {
        return true;
    }
    if (!cuda_gfx_load() || !g_ctx_ready) {
        g_last_gl_interop_reason = "context_not_ready";
        return false;
    }

    CtxGuard g;
    if (!g.pushed) {
        g_last_gl_interop_reason = "context_push_failed";
        return false;
    }

    // 只有“资源确实属于当前上下文”才能注销；否则只能丢弃句柄（旧上下文已释放）。
    if (g_res_y || g_res_uv) {
        if (g_reg_ctx == g_ctx) {
            if (g_res_y) { g_fns.cuGraphicsUnregisterResource(g_res_y); g_res_y = nullptr; }
            if (g_res_uv) { g_fns.cuGraphicsUnregisterResource(g_res_uv); g_res_uv = nullptr; }
        } else {
            g_res_y = nullptr;
            g_res_uv = nullptr;
        }
    }
    g_reg_y = g_reg_uv = 0;
    g_reg_ctx = nullptr;

    CUresult r1 = g_fns.cuGraphicsGLRegisterImage(&g_res_y, tex_y, GL_TEXTURE_2D_ENUM, 0);
    if (r1 != 0) {
        g_res_y = nullptr;
        mark_interop_broken("register_y", r1);
        return false;
    }
    CUresult r2 = g_fns.cuGraphicsGLRegisterImage(&g_res_uv, tex_uv, GL_TEXTURE_2D_ENUM, 0);
    if (r2 != 0) {
        g_fns.cuGraphicsUnregisterResource(g_res_y);
        g_res_y = nullptr;
        mark_interop_broken("register_uv", r2);
        return false;
    }

    g_reg_y = tex_y; g_reg_uv = tex_uv;
    g_reg_w = width; g_reg_h = height;
    g_reg_ctx = g_ctx;
    g_interop_fail_streak.store(0, std::memory_order_relaxed);
    g_last_gl_interop_err.store(0);
    g_last_gl_interop_reason = "none";
    MNP_LOGD_STREAM_OUT("Decoder", "interop textures registered: y=" << tex_y << " uv=" << tex_uv
                    << " (" << width << "x" << height << ")");
    return true;
}

bool cuda_gfx_interop_registered(unsigned tex_y, unsigned tex_uv, int width, int height) {
    return !g_interop_broken.load() && g_res_y && g_res_uv &&
           g_reg_ctx == g_ctx && g_ctx != nullptr &&
           tex_y == g_reg_y && tex_uv == g_reg_uv &&
           width == g_reg_w && height == g_reg_h;
}

void cuda_gfx_interop_invalidate() {
    if (g_fns.ok && g_ctx_ready && g_ctx && g_reg_ctx == g_ctx) {
        CtxGuard g;
        if (g.pushed) {
            if (g_res_y) { g_fns.cuGraphicsUnregisterResource(g_res_y); }
            if (g_res_uv) { g_fns.cuGraphicsUnregisterResource(g_res_uv); }
        }
    }
    // 上下文不匹配时不能调用 CUDA（旧上下文可能已销毁），只丢句柄。
    g_res_y = nullptr;
    g_res_uv = nullptr;
    g_reg_y = g_reg_uv = 0;
    g_reg_w = g_reg_h = 0;
    g_reg_ctx = nullptr;
    g_interop_broken.store(false, std::memory_order_release);
    g_interop_fail_streak.store(0, std::memory_order_relaxed);
    g_interop_err_logged.store(false, std::memory_order_relaxed);
    g_last_gl_interop_err.store(0);
    g_last_gl_interop_reason = "none";
}

bool cuda_gfx_interop_copy(AVFrame* hw_frame) {
    if (g_interop_broken.load()) return false;
    if (!g_res_y || !g_res_uv || !hw_frame ||
        hw_frame->format != AV_PIX_FMT_CUDA || !hw_frame->hw_frames_ctx) {
        note_interop_nonfatal("invalid_frame");
        return false;
    }
    if (g_reg_ctx != g_ctx || !g_ctx) {
        // 资源属于另一个（可能已销毁的）CUDA 上下文：映射会失败甚至挂死驱动。
        // 不在此降级：仅返回 false，下一帧 cuda_gfx_interop_register 会因
        // g_reg_ctx != g_ctx 注销旧句柄并重新注册（若置 broken 会把这条路堵死）。
        note_interop_nonfatal("context_mismatch");
        return false;
    }

    CtxGuard g;
    if (!g.pushed) {
        mark_interop_broken("context_push_failed", -1);
        return false;
    }

    // 按帧池 sw_format 区分行字节宽：
    // NV12：Y 行 w 字节（1B/采样），UV 行 w/2 纹素×2B = w 字节
    // P010：Y 行 w×2 字节（2B/采样，10-bit 高位对齐），UV 行 w/2 纹素×2采样×2B = 2w 字节
    AVHWFramesContext* fw = (AVHWFramesContext*)hw_frame->hw_frames_ctx->data;
    bool is_p010 = (fw->sw_format == AV_PIX_FMT_P010LE || fw->sw_format == AV_PIX_FMT_P010BE);
    size_t y_row_bytes = (size_t)hw_frame->width * (is_p010 ? 2 : 1);
    size_t uv_row_bytes = (size_t)hw_frame->width * (is_p010 ? 2 : 1);

    CUgraphicsResource res[2] = { g_res_y, g_res_uv };
    CUresult r = g_fns.cuGraphicsMapResources(2, res, g_stream);
    if (r != 0) {
        MNP_LOGD_STREAM_OUT("Decoder", "cuda.interop.copy_detail stage=map rc=" << r);
        mark_interop_broken("map", r);
        return false;
    }

    CUarray arr_y = nullptr, arr_uv = nullptr;
    CUresult r_ay = g_fns.cuGraphicsSubResourceGetMappedArray(&arr_y, g_res_y, 0, 0);
    CUresult r_au = g_fns.cuGraphicsSubResourceGetMappedArray(&arr_uv, g_res_uv, 0, 0);
    bool ok = (r_ay == 0 && r_au == 0);
    CUresult r_my = -1, r_mu = -1, r_sync = -1;

    if (ok) {
        // Y 平面：设备指针 → 已映射 GL 数组（R8 或 R16，w×h）
        MnpCUDAMemcpy2D y; memset(&y, 0, sizeof(y));
        y.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        y.srcDevice = (CUdeviceptr)hw_frame->data[0];
        y.srcPitch = (size_t)hw_frame->linesize[0];
        y.dstMemoryType = CU_MEMORYTYPE_ARRAY;
        y.dstArray = arr_y;
        y.WidthInBytes = y_row_bytes;
        y.Height = (size_t)hw_frame->height;

        // UV 交错平面：设备指针 → RG8/RG16 数组（w/2×h/2）
        MnpCUDAMemcpy2D uv; memset(&uv, 0, sizeof(uv));
        uv.srcMemoryType = CU_MEMORYTYPE_DEVICE;
        uv.srcDevice = (CUdeviceptr)hw_frame->data[1];
        uv.srcPitch = (size_t)hw_frame->linesize[1];
        uv.dstMemoryType = CU_MEMORYTYPE_ARRAY;
        uv.dstArray = arr_uv;
        uv.WidthInBytes = uv_row_bytes;
        uv.Height = (size_t)hw_frame->height / 2;

        r_my = g_fns.cuMemcpy2DAsync(&y, g_stream);
        r_mu = g_fns.cuMemcpy2DAsync(&uv, g_stream);
        ok = (r_my == 0 && r_mu == 0);
    }

    // 等待拷贝完成再 unmap，保证随后 GL 采样可见
    if (ok) {
        r_sync = g_fns.cuStreamSynchronize(g_stream);
        ok = (r_sync == 0);
    }

    g_fns.cuGraphicsUnmapResources(2, res, g_stream);

    if (!ok) {
        MNP_LOGD_STREAM_OUT("Decoder", "cuda.interop.copy_detail arrY=" << r_ay
                        << " arrUV=" << r_au << " memY=" << r_my
                        << " memUV=" << r_mu << " sync=" << r_sync
                        << " size=" << hw_frame->width << "x" << hw_frame->height
                        << " ypitch=" << hw_frame->linesize[0]
                        << " uvpitch=" << hw_frame->linesize[1]);
        // 报真实失败环节与返回码：数组/拷贝/同步三类失败不能合并成一句 "copy"。
        if (r_ay != 0 || r_au != 0) {
            mark_interop_broken("array", r_ay != 0 ? r_ay : r_au);
        } else if (r_my != 0 || r_mu != 0) {
            mark_interop_broken("copy", r_my != 0 ? r_my : r_mu);
        } else {
            mark_interop_broken("sync", r_sync);
        }
        return false;
    }
    g_interop_fail_streak.store(0, std::memory_order_relaxed);
    return true;
}

bool cuda_gfx_interop_broken() {
    return g_interop_broken.load();
}

// ─────────────────────────────────────────────────────
// 清理
// ─────────────────────────────────────────────────────

void cuda_gfx_shutdown_gl() {
    if (!g_fns.ok || !g_ctx_ready) return;
    CtxGuard g;
    if (!g.pushed) return;
    if (g_res_y) { g_fns.cuGraphicsUnregisterResource(g_res_y); g_res_y = nullptr; }
    if (g_res_uv) { g_fns.cuGraphicsUnregisterResource(g_res_uv); g_res_uv = nullptr; }
    g_reg_y = g_reg_uv = 0;
    g_reg_w = g_reg_h = 0;
    g_reg_ctx = nullptr;
    MNP_LOGD_OUT("Decoder", "interop resources released");
}

bool cuda_gfx_release_pinned() {
    g_pinned_shutdown = true;
    g_slot_cv.notify_all();
    if (g_scratch) { free_slot_mem(g_scratch, true); g_scratch = nullptr; }
    if (!g_fns.ok || g_slots.empty()) {
        g_pinned_shutdown = false;
        return true;
    }

    CtxGuard g;
    if (!g.pushed) return false;

    for (auto& sp : g_slots) {
        PinSlot& s = *sp;
        if (s.in_flight.load()) {
            g_fns.cuEventSynchronize(s.ev);
            s.in_flight = false;
        }
    }
    {
        std::unique_lock<std::mutex> lk(g_slot_mutex);
        const auto inactive = [&] {
            return std::none_of(g_slots.begin(), g_slots.end(),
                                [](const std::unique_ptr<PinSlot>& s) { return s->active; });
        };
        if (!g_slot_cv.wait_for(lk, std::chrono::seconds(2), inactive)) {
            return false;
        }
        for (auto& sp : g_slots) {
            PinSlot& s = *sp;
            if (s.base) { free_slot_mem(s.base, g_malloc_ring); s.base = nullptr; }
            if (s.ev) { g_fns.cuEventDestroy(s.ev); s.ev = nullptr; }
        }
        g_slots.clear();
        g_slot_count = 0;
    }
    g_pinned_shutdown = false;
    MNP_LOGD_OUT("Decoder", "pinned ring released");
    return true;
}

bool cuda_gfx_release_session() {
    // 旧 CUDA 设备上下文即将销毁：凡属于它的资源都必须在这里归还。
    // 顺序：先 GL interop 资源，再锁页环，最后自有 stream。
    cuda_gfx_shutdown_gl();
    if (!cuda_gfx_release_pinned()) return false;

    if (g_own_stream && g_stream && g_fns.ok && g_ctx_ready) {
        CtxGuard g;
        if (g.pushed) g_fns.cuStreamDestroy(g_stream);
    }

    // 上下文句柄归 FFmpeg 所有（随后由上层 unref 销毁），这里只清本模块镜像。
    g_stream = nullptr;
    g_own_stream = false;
    g_ctx = nullptr;
    g_ctx_ready = false;
    g_device_name.clear();
    g_res_y = nullptr;
    g_res_uv = nullptr;
    g_reg_y = g_reg_uv = 0;
    g_reg_w = g_reg_h = 0;
    g_reg_ctx = nullptr;
    g_interop_broken.store(false, std::memory_order_release);
    g_interop_fail_streak.store(0, std::memory_order_relaxed);
    g_interop_err_logged.store(false, std::memory_order_relaxed);
    g_last_gl_interop_err.store(0);
    g_last_gl_interop_reason = "none";
    g_pinned_shutdown = false;
    g_pinned_failed = false;
    // 锁页环/拷贝降级标志随会话一并复位（与 init_pinned_slots 双保险），
    // 避免下一场按上一场的降级口径分配或释放内存。
    g_malloc_ring = false;
    g_use_sync_memcpy = false;
    g_use_ffmpeg_transfer = false;
    g_ff_fail_count = 0;
    g_slot_w = g_slot_h = 0;
    return true;
}

// 测试取证：读/写锁页环四枚降级标志（无 CUDA/GL 副作用）。
void cuda_gfx_pinned_flags_for_test(bool* malloc_ring, bool* sync_memcpy,
                                    bool* ffmpeg_transfer, int* ff_fail_count) {
    if (malloc_ring) *malloc_ring = g_malloc_ring;
    if (sync_memcpy) *sync_memcpy = g_use_sync_memcpy;
    if (ffmpeg_transfer) *ffmpeg_transfer = g_use_ffmpeg_transfer;
    if (ff_fail_count) *ff_fail_count = g_ff_fail_count;
}

void cuda_gfx_pinned_flags_set_for_test(bool malloc_ring, bool sync_memcpy,
                                        bool ffmpeg_transfer, int ff_fail_count) {
    g_malloc_ring = malloc_ring;
    g_use_sync_memcpy = sync_memcpy;
    g_use_ffmpeg_transfer = ffmpeg_transfer;
    g_ff_fail_count = ff_fail_count;
}

}} // namespace jishi::gfx
