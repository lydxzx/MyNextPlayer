#ifndef I_PIPELINE_H
#define I_PIPELINE_H

#include <string>
#include <vector>

namespace jishi { namespace pipeline {

/**
 * 播放引擎抽象接口
 * PlayerController 通过此接口与 Pipeline / AsyncPipeline 解耦
 */
class IPipeline {
public:
    virtual ~IPipeline() = default;

    // ---- 播放控制 ----
    virtual void pausePlayback() = 0;
    virtual void resumePlayback() = 0;
    virtual void stopPlayback() = 0;
    virtual void setVolume(int volume) = 0;
    // 静音切换（只切输出增益；不得改写用户音量镜像或持久化配置 volume）。
    // 默认空实现，兼容其他 IPipeline 实现；AsyncPipeline 覆写为输出静音/恢复。
    virtual void setMuted(bool muted) { (void)muted; }
    // 显示/隐藏顶栏性能统计（默认隐藏，i 键切换；同 mpv 按需查看）。
    // 默认空实现，兼容其他 IPipeline 实现。
    virtual void toggleStats() {}
    virtual void requestImmediateRender() = 0;
    virtual void requestRepaint() = 0;

    // ---- SEEK ----
    virtual void seek(double timestamp) = 0;
    // 相对 seek：默认按当前显示位置；AsyncPipeline 覆写为
    // max(显示位置, 上次请求目标)，避免关键帧落点让连按原地踏步。
    // 返回本次请求的目标时刻（供调用方显示 seek OSD）。
    virtual double seekBy(double delta) {
        const double t = getCurrentTime() + delta;
        seek(t);
        return t;
    }
    virtual bool isSeeking() const = 0;
    // 松手结算：连击/长按结束后补一次精确 seek 到累积目标。
    // 默认空实现（其他 IPipeline 实现/纯逻辑测试无需关心）；AsyncPipeline
    // 覆写为投递请求化标记，由 demux 线程在最后一拍落点帧产出后消费。
    virtual void seekSettle() {}

    // ---- 状态查询 ----
    virtual double getCurrentTime() const = 0;
    virtual double getAudioClock() const = 0;
    virtual double getDuration() const = 0;
    // 【内核 API v1】片尾状态（默认 false；AsyncPipeline 覆盖）
    virtual bool eofReached() const { return false; }

    // ---- 字幕 ----
    virtual void toggleSubtitle(bool show) = 0;
    // 当前真实字幕可见性（默认 true 供轻量测试实现兼容；AsyncPipeline 覆写为渲染层真实值）。
    virtual bool subtitlesVisible() const { return true; }

    // ---- 【嵌入式前端·窗口自适应】视频原始尺寸 ----
    // 默认 0（未就绪/其他实现不关心），AsyncPipeline 覆写为渲染器帧尺寸
    virtual int getVideoWidth() const { return 0; }
    virtual int getVideoHeight() const { return 0; }

    // ---- 播放控制（默认空实现，兼容其他 IPipeline 实现） ----
    virtual void setSpeed(double speed) { (void)speed; }
    virtual double getSpeed() const { return 1.0; }
    virtual void toggleFullscreen() {}
    virtual void cycleViewMode() {}
    virtual void requestScreenshot() {}
    virtual void toggleAbLoop() {}
    virtual void frameStep() {}

    virtual void switchAudioTrack() {}  // 循环切换音轨
    // 控制条音轨菜单：枚举 + 按索引切换（默认实现保持旧行为）
    virtual int getAudioTrackCount() const { return 0; }
    virtual int getCurrentAudioTrack() const { return -1; }
    virtual std::string getAudioTrackName(int index) const { (void)index; return std::string(); }
    virtual bool switchAudioTrack(int index) { (void)index; return false; }
    virtual void adjustSubtitleDelay(double delta) { (void)delta; }
    virtual void nextSubtitleTrack() {}  // 循环切换外挂字幕
    virtual bool addSubtitle(const std::string& path) { (void)path; return false; }

    // ---- 音频设备选择（默认空实现：无音频设备的实现返回空列表） ----
    virtual std::vector<std::string> listAudioDevices() { return {}; }
    virtual bool setAudioDevice(const std::string& name) { (void)name; return false; }
    virtual std::string currentAudioDevice() const { return std::string(); }
};

}} // namespace jishi::pipeline

#endif // I_PIPELINE_H
