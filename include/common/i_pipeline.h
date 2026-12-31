#ifndef I_PIPELINE_H
#define I_PIPELINE_H

#include <cstddef>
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
    // ---- 只读诊断指标（默认 0，兼容其他 IPipeline 实现） ----
    // 口径与 IPC state / metrics_json / 嵌入式 mnp_render_query_state 一致：
    //   renderedFrames = 实际送显成功帧数（只有渲染器回报成功后 +1；不等同
    //                    SYNCDBG 入口计数，headless/渲染失败不计数）
    //   droppedFrames  = 同步策略 DropOne/BatchDrop 丢帧总数（不含 seek 清队、
    //                    重锚、直播 PTS 阶跃、NONREF 跳帧等非同步策略丢帧）
    //   lastSyncDiff   = 最近一次有效同步判定 video_time - audio_time（秒）；
    //                    首帧前/纯音频/无有效 PTS 时保持 0，不代表已经对齐
    //   videoQueueDepth= 当前视频帧队列深度
    // 累计字段均为管线实例生命周期累计：load/换台/stop 不清零。
    virtual long long renderedFrames() const { return 0; }
    virtual long long droppedFrames() const { return 0; }
    virtual double lastSyncDiff() const { return 0.0; }
    virtual int videoQueueDepth() const { return 0; }
    // 结构化运行指标补充：fps / 解码耗时 / 渲染耗时 / GPU pass 耗时 / 后端名。
    // gpuVideoPassMs 沿用三态口径：<0 无能力，0 样本未回，>0 实测毫秒。
    virtual double statsFps() const { return 0.0; }
    virtual double avgDecodeMs() { return 0.0; }
    virtual double avgRenderMs() { return 0.0; }
    virtual double gpuVideoPassMs() const { return -1.0; }
    virtual std::string decodeBackendName() const { return std::string(); }
    virtual std::string renderBackendName() const { return std::string(); }
    // 自动卡顿归因 token（none/decode/render/gpu/starved/sync/paused/eof）；
    // 默认 none，AsyncPipeline 在丢帧被观察到时更新最近一次归因结果。
    virtual std::string stallCauseName() const { return "none"; }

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
    virtual void requestScreenshot(const std::string& format, bool include_overlays) {
        (void)format;
        (void)include_overlays;
        requestScreenshot();
    }
    virtual void toggleAbLoop() {}
    virtual void frameStep() {}

    virtual void switchAudioTrack() {}  // 循环切换音轨
    // 控制条音轨菜单：枚举 + 按索引切换（默认实现保持旧行为）
    virtual int getAudioTrackCount() const { return 0; }
    virtual int getCurrentAudioTrack() const { return -1; }
    virtual std::string getAudioTrackName(int index) const { (void)index; return std::string(); }
    virtual bool switchAudioTrack(int index) { (void)index; return false; }
    virtual void adjustSubtitleDelay(double delta) { (void)delta; }
    // 字幕延迟绝对值与查询（秒）；IPC/命令总线与键位共用同一状态。
    virtual void setSubtitleDelay(double sec) { (void)sec; }
    virtual double getSubtitleDelay() const { return 0.0; }
    // 运行时字幕样式覆盖：key ∈ font|font_scale|color|outline；
    // value 为空或 "reset" 清除该项覆盖、回落 env/config 默认。
    virtual bool setSubtitleStyle(const std::string& key,
                                  const std::string& value) {
        (void)key; (void)value; return false;
    }
    // 音频延迟补偿（秒；正值=音频延后于视频，负值=音频提前；默认 0）。
    virtual void setAudioDelay(double sec) { (void)sec; }
    virtual void adjustAudioDelay(double delta) { (void)delta; }
    virtual double getAudioDelay() const { return 0.0; }
    virtual void nextSubtitleTrack() {}  // 循环切换外挂字幕
    virtual bool addSubtitle(const std::string& path) { (void)path; return false; }
    // 外挂字幕按索引选择（-1=关闭）与轨道清单查询（IPC/C ABI 暴露）。
    // 这些名字与 ControlBarHost::Host 的同名方法区分开，避免多重继承歧义。
    virtual void switchSubtitle(int index) { (void)index; }
    virtual size_t getSubtitleTrackCount() const { return 0; }
    virtual std::string getSubtitleTrackName(int index) const {
        (void)index;
        return std::string();
    }
    virtual int getActiveSubtitleIndex() const { return -1; }
    virtual std::string trackListJson() {
        return "{\"audio\":[],\"audio_active\":-1,\"subtitle\":[],\"subtitle_active\":-1}";
    }

    // ---- 播放列表运行时管理（宿主注入 sink；默认拒绝=宿主未接列表） ----
    virtual bool playlistAdd(const std::string& url, const std::string& title) {
        (void)url; (void)title;
        return false;
    }
    virtual bool playlistInsert(int index, const std::string& url, const std::string& title) {
        (void)index; (void)url; (void)title;
        return false;
    }
    virtual bool playlistRemove(int index) { (void)index; return false; }
    virtual bool playlistClear() { return false; }
    virtual bool playlistShuffle(unsigned seed) { (void)seed; return false; }
    virtual bool playlistSort() { return false; }
    // mode: -1=循环切换 0=off 1=list 2=one
    virtual bool playlistSetRepeat(int mode) { (void)mode; return false; }
    virtual bool playlistSave(const std::string& path) { (void)path; return false; }
    virtual bool playlistLoad(const std::string& path) { (void)path; return false; }
    virtual bool playlistPlayIndex(int index) { (void)index; return false; }
    virtual std::string playlistJson() { return "{\"count\":0,\"current\":-1,\"repeat\":\"off\",\"items\":[]}"; }

    // ---- 容器章节与元数据（默认无章节） ----
    virtual int chapterCount() const { return 0; }
    // 章节起始秒；越界返回 -1
    virtual double chapterStartTime(int index) const { (void)index; return -1.0; }
    virtual std::string chaptersJson() { return "[]"; }
    virtual std::string mediaMetaJson() { return "{}"; }
    virtual std::string streamsJson() { return "[]"; }

    // ---- 音频设备选择（默认空实现：无音频设备的实现返回空列表） ----
    virtual std::vector<std::string> listAudioDevices() { return {}; }
    virtual bool setAudioDevice(const std::string& name) { (void)name; return false; }
    virtual std::string currentAudioDevice() const { return std::string(); }
};

}} // namespace jishi::pipeline

#endif // I_PIPELINE_H
