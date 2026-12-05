// GL 合成层：OSD/控制栏/频谱（自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "pipeline/startup_probe.h"

#include <iomanip>
#include <sstream>
#include <string>

namespace jishi { namespace pipeline {

// 与 async_pipeline.cpp 同源：OSD/控制栏的时间文本格式。
static std::string formatTime(double seconds) {
    int total_seconds = static_cast<int>(seconds);
    int hours = total_seconds / 3600;
    int minutes = (total_seconds % 3600) / 60;
    int secs = total_seconds % 60;
    std::ostringstream oss;
    if (hours > 0) {
        oss << std::setfill('0') << std::setw(2) << hours << ":";
    }
    oss << std::setfill('0') << std::setw(2) << minutes << ":"
        << std::setfill('0') << std::setw(2) << secs;
    return oss.str();
}

// 顶栏 OSD：时间注入 → libass 位图 → GL 纹理上传。
void AsyncPipeline::composeOsdLayer() {
        // 渲染直通：低延迟模式跳过 OSD 合成层（顶栏统计/消息位图绘制）
        if (!lowlat_passthrough_) {
        // 【时钟语义（按用户需求）】时间文本是"播放/暂停/seek OSD"
        // 的一部分：仅在时间类 OSD 激活期间注入实时时间（时钟在 OSD 存续期
        // 走动）；OSD 过期后停止注入 + compose 清空时间文本 → 时间随 OSD 一起
        // 消失，顶栏只留常驻 FPS/码率。音量/静音 OSD 激活时不注入（不与时间
        // 文本同框）。
        if (subtitle_renderer_.hasOsdToShow()) {
            const auto t = subtitle_renderer_.getOsdType();
            if (t == jishi::render::SubtitleRenderer::OsdStaticType::OSD_PLAY ||
                t == jishi::render::SubtitleRenderer::OsdStaticType::OSD_PAUSE) {
                subtitle_renderer_.setTimeText(formatTime(getCurrentTime()) + " | " +
                                               formatTime(getDuration()));
            }
        }
        subtitle_renderer_.renderOsdToTexture(nullptr,
                                              renderer_.getWidth(),
                                              renderer_.getHeight());
        {   static bool t = false;   // 【启动分段计时】顶栏位图合成首帧
            if (!t) { t = true; mnpStartupProbeTick("first_osd_tex"); }
        }
        // 位图有效性、GL 目标可用性都在 drawOsd 里判；返回真才算"上传过了"，
        // 于是 pending 标志的清除条件与搬之前逐字等价。
        if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                               subtitle_renderer_.getOsdBitmapWidth(),
                               subtitle_renderer_.getOsdBitmapHeight(),
                               subtitle_renderer_.isOsdBitmapDirty())) {
            // 【性能对打】位图未变则跳过纹理重新上传（每帧只发 draw call）
            subtitle_renderer_.clearOsdUploadPending();
            {   static bool t = false;   // 【启动分段计时】顶栏纹理上传首帧
                if (!t) { t = true; mnpStartupProbeTick("first_osd_gl"); }
            }
        }
        }

        {   // 【启动分段计时】OSD 首帧合成点
            static bool t3 = false;
            if (!t3) { t3 = true; mnpStartupProbeTick("first_osd"); }
        }
}

// 控制栏合成；返回 bar 是否占底部（频谱避让用）。
bool AsyncPipeline::composeControlBarLayer() {
        // 底部细进度条已删除：控制栏隐藏时画面只保留
        // 内容本身；控制栏自身的进度条/时间不受影响（同块 tickControlBar 保留）。
        bool bar_showing = false;   // 控制条占底部时，频谱不叠在条上
        if (!lowlat_passthrough_) {
            double dur = getDuration();
            double cur = getCurrentTime();
            // 控制条统一 tick：轨道快照/拖动预览/显隐淡入淡出
            const bool bar_visible = tickControlBar(
                pause_.paused_.load(std::memory_order_relaxed), cur, dur, true);
            bar_showing = bar_visible;
            if (bar_visible) {
                int bw = 0, bh = 0;
                const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
                if (bmp && renderer_.drawProgress(
                               const_cast<unsigned char*>(bmp), bw, bh,
                               control_host_.bar().dirty())) {
                    control_host_.bar().clearDirty();
                }
            }
        }
        return bar_showing;
}

// 频谱：回调旁路快照 → FFT → 位图 → 左下角绘制。
void AsyncPipeline::composeSpectrumLayer(bool bar_showing) {
        // 回调旁路快照 → FFT 分带 → 位图 → 左下角绘制
        // （compute false = 快照被覆盖/无数据，跳过本帧；SDL纹理路径不画，仅 GL）
        // "有没有可画目标"必须留在调用方：画不到就不该做 FFT。
        if (spectrum_enabled_ && !lowlat_passthrough_ && !bar_showing &&
            renderer_.gpuOverlayTargetReady()) {
            float bars[SpectrumAnalyzer::MAX_BARS];
            if (spectrum_.compute(bars, SpectrumAnalyzer::MAX_BARS)) {
                subtitle_renderer_.renderSpectrum(
                    bars, spectrum_.barCount(), renderer_.getWidth());
                renderer_.drawSpectrum(subtitle_renderer_.getSpectrumBitmapData(),
                                       subtitle_renderer_.getSpectrumBitmapWidth(),
                                       subtitle_renderer_.getSpectrumBitmapHeight());
            }
        }
}

// OSD-only 重绘的底图（原 renderOsdOnce 段原样迁出）。
bool AsyncPipeline::redrawLastFrameForOsd() {
    // 【复审修复】OSD-only 重绘也要先重画视频：D3D11 的 FLIP_DISCARD 在 Present
    // 之后后备帧内容未定义，只叠图层会把 OSD 画在残影/黑底上。
    bool redrawn = false;
    {
        AVFrame* base = nullptr;
        {
            std::lock_guard<std::mutex> lk(last_frame_mu_);
            if (last_video_frame_) {
                base = av_frame_alloc();
                if (base) av_frame_ref(base, last_video_frame_);
            }
        }
        if (base) {
            redrawn = renderer_.render(base);
            av_frame_free(&base);
        }
    }
    return redrawn;
}

// OSD-only 重绘的 GPU 合成段（原 renderOsdOnce 段原样迁出）。
void AsyncPipeline::renderOsdOnGpuPath(bool video_redrawn) {
        renderer_.drawSubtitles(subtitle_renderer_.getAssImageList());

        subtitle_renderer_.renderOsdToTexture(nullptr,
                                              renderer_.getWidth(),
                                              renderer_.getHeight());
        if (renderer_.drawOsd(subtitle_renderer_.getOsdBitmapData(),
                              subtitle_renderer_.getOsdBitmapWidth(),
                              subtitle_renderer_.getOsdBitmapHeight(),
                              subtitle_renderer_.isOsdBitmapDirty())) {
            subtitle_renderer_.clearOsdUploadPending();
        }
        // OSD-only 重绘也要带上控制栏：renderOsdOnce 是 seek 期间
        //（handleSeekingState 长按连发）与重绘请求/获焦路径唯一的合成点，
        // 缺这段控制栏只在帧流恢复后由 renderFrameFromQueue 补画——进度条
        // "长按不跟手、松手才更新"。与正常渲染路径同一段位图绘制（drawProgress
        // 内部按 GL/D3D11 分发；SDL 软件路径不支持控制栏，与播放路径一致返回 false）。
        if (!lowlat_passthrough_) {
            int bw = 0, bh = 0;
            const unsigned char* bmp = control_host_.bar().bitmap(&bw, &bh);
            if (bmp && renderer_.drawProgress(
                           const_cast<unsigned char*>(bmp), bw, bh,
                           control_host_.bar().dirty())) {
                control_host_.bar().clearDirty();
            }
        }
        if (video_redrawn && renderer_.swapWindow()) {
            releaseAudioGateAfterFirstPresent();
        }

}

}} // namespace jishi::pipeline
