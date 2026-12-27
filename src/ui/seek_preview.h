#ifndef MNP_UI_SEEK_PREVIEW_H
#define MNP_UI_SEEK_PREVIEW_H

// 拖动预览缩略图：独立于播放链路的"二次解码"
//
// 不能拿播放队列里已有的帧：Drag 的目标位置与播放位置无关。这里用第二个
// AVFormatContext 定位到目标附近的关键帧、软件解一帧、缩到 ≤256px 的 RGBA，
// 由控制条画在进度条上方。与 mpv 生态的 thumbfast 思路相同（外部解码器）。
//
// 约束：
//   - 只对本地文件启用（含 "://" 的网络源直接禁用）；
//   - 请求合并：拖动时只保留最新目标，解码完发现目标已变（>1.5s）就丢弃重来；
//   - 单次解码限时 1.5s / 120 个包，超时放弃本次（不阻塞 UI，也不拖累播放）；
//   - 打开与 find_stream_info 另有 rw_timeout + 8s 总截止，换源/析构主动中断，
//     "只连不回"的输入不会卡住预览线程或拖住窗口关闭；
//   - MNP_PREVIEW=0 整体关闭。

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace jishi {
namespace ui {

struct PreviewImage {
    std::vector<unsigned char> rgba;
    int width = 0;
    int height = 0;
    double time = 0.0;   // 实际帧媒体时间（秒），回退帧也报告真实 PTS
};

class SeekPreview {
public:
    SeekPreview();
    ~SeekPreview();
    SeekPreview(const SeekPreview&) = delete;
    SeekPreview& operator=(const SeekPreview&) = delete;

    void setSource(const std::string& path);
    void request(double seconds);
    void clear();
    // 有新图时返回 true 并拷贝（管线每帧调用，未更新时零拷贝开销）
    bool fetch(PreviewImage* out);
    bool enabled() const;
    // 诊断/测试用：工作线程当前是否空闲（无请求在处理）
    bool idleForTest() const;
    // 诊断/测试用：当前是否挂着待处理请求 / 代次是否被 clear() 收口（U1-S4）
    bool hasReqForTest() const;
    bool clearedForTest() const;
    // 诊断/测试用：请求起点（持锁清 abort 并解锁后）的一次性回调，用于确定性
    // 注入并发 setSource()/析构竞态，验证中止标记不会被新请求清掉。
    void setAbortRaceHookForTest(std::function<void()> hook);
    // 诊断/测试用：强制 chosen 帧引用失败，确定性覆盖 first_frame 回退分支
    // （该分支汇报 first_frame 的真实 PTS，而不是冒充 target）。
    void setChosenRefFailForTest(bool fail);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace ui
}  // namespace jishi

#endif  // MNP_UI_SEEK_PREVIEW_H
