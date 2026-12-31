#ifndef I_RENDERER_H
#define I_RENDERER_H

#include <string>

extern "C" {
    #include <libavutil/frame.h>
}

namespace jishi { namespace render {

// 渲染器接口（抽象基类）
//
// 下面那批「覆盖层 + 探测」入口原来不在接口里：调度层拿着
// `Renderer::getGpuRenderer()->api->priv` 直接调 GL 函数（共 9 处）。第二后端
// （D3D11）必须先能把这些调用交给"当前后端"去做，所以沉到接口后面。
// 位图/图像列表统一 `void*`：接口头不拖 libass，也不把 GL 词汇渗进 D3D11 实现。
// ** 只搬家、不改行为**，`gpuPathActive()` 尤其要保持原语义（见其注释）。
class IRenderer {
public:
    virtual ~IRenderer() = default;

    // 初始化窗口
    virtual bool init(int width, int height, const char* title) = 0;

    // 渲染一帧。返回值 = **这一帧是否真的合成上屏**（draw/present 成功）。
    // 失败路径（HW 直采/interop 失败、像素格式不支持、sws 转换失败、后端目标缺失……）
    // 必须返回 false：调用方只按 true 累加"呈现帧数"，否则"0 帧呈现"判据会被
    // 静默绕过——画面上什么都没有，进程却以 rc=0 "正常播完"。
    virtual bool render(AVFrame* frame) = 0;

    // 清理资源
    virtual void cleanup() = 0;

    // ── 后端选择与探测 ──
    // GPU 合成路径是否在用。语义**等于**调度层原来那句
    // `getenv("RENDER_BACKEND") && strcmp(...,"gl")==0`，而**不是**"GPU 渲染器
    // 是否建成功"：软解 SDL 分支的选择依赖这个原语义，改它就是在改行为。
    virtual bool gpuPathActive() const = 0;
    // 当前后端的渲染器名（GL 路径 = GL_RENDERER，含厂商型号）；取不到返回空串。
    virtual std::string gpuRendererName() const = 0;
    // 视频 pass 的 GPU 实测耗时均值（ms）。口径是三态，不许把"测不到"写成 0：
    //   < 0 = 当前后端不提供这条能力；0 = 有但还没有回收到的样本；> 0 = 实测。
    // 旧口径"不支持时恒 0"会让"能力缺失"与"GPU 一点活没干"在日志里同形——
    // 而 d3d11 臂那个 0.0 其实来自另一层错误（拿 GL 的 getter 读 D3D11 的 priv）。
    virtual double gpuVideoPassMs() = 0;
    // 显示器栅格周期（纳秒）。三态口径与 gpuVideoPassMs 同一条规矩：
    //   < 0 = 当前后端不提供这条能力；0 = 提供了但这一次没问到；> 0 = 实测周期。
    // 0 与负数**必须**分得开：调用方拿 0 会退化成"逐帧一格"，那是把画面排布交给
    // 一个不存在的栅格；而"没能力"应该整体退回原来的按时钟睡。默认实现给 -1，
    // 未升级的后端（软解 SDL、Vulkan、GL）自动就是"不知道"。
    virtual double gpuVsyncNs() { return -1.0; }
    // 后端是否有"可画目标"（GL 路径 = `api && api->priv` 都在）。
    // 调度层几处 `if (gpu_renderer && gpu_renderer->api && gpu_renderer->api->priv)`
    // 用它照搬——特别是频谱那一层，**画不到就不该做 FFT**，所以判断必须留在调用方，
    // 不能藏在 draw 里面。
    virtual bool gpuOverlayTargetReady() const = 0;

    // ── 覆盖层 ──
    // 暂停时冻结视频层的时序（原 gpu_renderer_set_paused）。
    virtual void setOverlayPausedFlag(bool paused) = 0;
    // 字幕：ass_images 实为 ASS_Image*，调用方保证其存活到本调用返回。返回是否真的画了。
    virtual bool drawSubtitles(void* ass_images) = 0;
    // 顶栏 OSD / 底部进度条。dirty=false ⇒ 位图未变，后端可跳过纹理上传只发 draw。
    // **返回是否真的画了**：调用方持有"位图待上传"的 pending 标志，只有真画了才允许
    // 清除——不这么做的话，"后端不可用"那一帧会把 pending 吞掉，OSD 首帧就没了。
    virtual bool drawOsd(unsigned char* bitmap, int bitmap_w, int bitmap_h,
                         bool dirty) = 0;
    virtual bool drawProgress(unsigned char* bitmap, int bitmap_w, int bitmap_h,
                              bool dirty) = 0;
    // 频谱位图（无脏标志：沿用原来每帧上传的语义， 不改）。
    virtual bool drawSpectrum(unsigned char* bitmap, int bitmap_w, int bitmap_h) = 0;
    // 位图字幕层（PGS/VobSub 合成画布，全屏 RGBA8，按 drawable 尺寸）。
    // 默认空实现（非 GPU / 未接入后端返回 false，调用方据此不置脏清除标志）。
    virtual bool drawBitmapSubtitles(unsigned char* rgba, int bitmap_w, int bitmap_h,
                                     bool dirty) {
        (void)rgba; (void)bitmap_w; (void)bitmap_h; (void)dirty;
        return false;
    }
};

}}

#endif
