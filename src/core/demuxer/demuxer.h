#ifndef DEMUXER_H
#define DEMUXER_H

#include <string>
#include <vector>
#include <chrono>
#include <atomic>
#include <memory>
#include <mutex>

extern "C" {
    #include <libavformat/avformat.h>
}

#include "control/media_meta.h"   // StreamInfoView（streams JSON 视图，公开纯头）

namespace jishi { namespace core {
    // 容器章节（来自 AVFormatContext::chapters；时间已换算为秒）
    struct MediaChapterView {
        double start = 0.0;
        double end = 0.0;
        std::string title;
    };
    class Demuxer {
    public:
        Demuxer();
        ~Demuxer();
        bool open(const std::string& path);
        int getVideoStreamIndex() const;
        int getAudioStreamIndex() const;
        // 读取一个包；ret 非空时带回本次 av_read_frame 的原始返回码（调用方应直接用
        // 该出参判 EOF/错误，不要跨会话猜 lastReadRet()）。
        bool read(AVPacket* pkt, int* ret = nullptr);

        // 会话句柄：IO worker 在 start 时绑定自己的连接，之后
        // 即使 Demuxer 已 close/open 换代，残留的旧线程也只读自己那条连接
        // （上下文由句柄续命，读返回才释放），不会侵入新会话。
        using InputHandle = std::shared_ptr<void>;
        // 【复审重构】上下文只通过会话快照暴露：
        //   - 句柄（shared_ptr）保证 ctx 活到调用方用完（close 只放对象引用）；
        //   - `ready_` 保证 open() 初始化全部完成后才发布，期间调用方看到"无会话"，
        //     不会读到半初始化的 streams/格式。
        // 旧 API `getFormatContext()` 返回裸 mirror：重连 close/open 时渲染/音频
        // 线程可能拿到刚被置空或已关闭的指针（UAF/空解引用）。
        struct SessionView {
            InputHandle handle;
            AVFormatContext* fmt = nullptr;
            int video_index = -1;
            explicit operator bool() const { return fmt != nullptr; }
            AVFormatContext* operator->() const { return fmt; }
        };
        SessionView lockSession() const;
        bool hasInput() const;
        InputHandle currentInput() const;
        // static：残留的旧线程在管道销毁后仍可能调用——只碰句柄，不碰 this
        static bool readOn(const InputHandle& session, AVPacket* pkt, int* ret);

        int lastReadRet() const;

        // SEEK 功能
        bool seek(double timestamp);  // timestamp in seconds

        // 视频流是否存在关键帧索引（MKV Cues / MP4 stss 等容器索引）
        bool hasKeyframeIndex() const;

        // 音轨枚举与信息（音轨切换：管线持有活动流索引，此处只读清单）
        int getAudioTrackCount() const;
        // 轨道号 → 流索引（越界返回 -1）
        int getAudioTrackStreamIndex(int track) const;
        // 轨道描述："chi (dts)" / "und (aac)"（OSD 用）
        std::string getAudioTrackInfo(int track) const;

        // 容器总码率（Mbps；容器未提供时按文件大小/时长估算，均无则 0）
        double getBitRateMbps() const;

        // 容器章节与元数据（IPC state chapters/meta；锁内快照拷贝）
        std::vector<MediaChapterView> getChapters() const;
        std::vector<std::pair<std::string, std::string>> getMetadata() const;
        // 全部流的可展示信息（IPC state streams；锁内快照拷贝）
        std::vector<jishi::control::StreamInfoView> getStreamInfos() const;
        // 查找第一个内嵌位图字幕流（PGS / dvdsub / dvb 等）；没有返回 -1
        int findBitmapSubtitleStream() const;
        // 按首选语言列表（如 {"zh","en"}）选择内嵌位图字幕流：先按语言顺序匹配
        // 容器 language 标签（lang_match.h 规则），无命中则 disposition.default
        // 优先，最后回落第一个位图字幕流。列表为空时用系统语言。没有返回 -1。
        int findPreferredBitmapSubtitleStream(
            const std::vector<std::string>& preferred_langs) const;
        // 视频流帧率（avg_frame_rate 优先，回落 av_guess_frame_rate）；无/非法返回 0
        double getVideoFps() const;

        // 网络韧性：关闭当前输入（重连 reopen 前置；流索引复位）
        void close();

        // ---- 可抛弃 IO worker：主动中断在途读 ----
        // 置位后 interrupt 回调返回 1 → av_read_frame 立即返回 AVERROR_EXIT
        // （seek 前停车握手用；停车/恢复成对调用）
        void requestAbort(bool on) {
            std::lock_guard<std::mutex> lk(input_mu_);
            if (input_) input_->abort.store(on);
        }

        // 供 IO worker 回写 av_read_frame 错误码（demux 循环据此判定 EOF/重连）
        void setLastReadRet(int ret) {
            std::lock_guard<std::mutex> lk(input_mu_);
            if (input_) input_->last_ret.store(ret, std::memory_order_relaxed);
        }

        // TCP 预探测（拒绝型长断连根治）：
        // parseHttpHost 解析 http(s) URL 的 host:port（IPv6/userinfo 兼容）；
        // probeTcp 非阻塞 connect（1s 超时）——拒绝/超时立即失败。
        // Demuxer::open 对 http/https 源前置调用（拒绝不进 lavf，避免其内建
        // 重试循环把 open/read 拖 34s+）；AsyncPipeline::reconnectLiveStream
        // 重连前调用（拒绝则跳过本次重连且不消耗预算，等待服务器恢复）。
        // 返回确定原因与耗时，供日志区分 ECONNREFUSED / ETIMEDOUT / 不可达。
        struct TcpProbe {
            bool ok = false;
            int err = 0;              // 最后一次失败的系统错误码（0=未知/DNS 失败）
            bool dns_failed = false;  // getaddrinfo 失败（域名解析不了）
            long long elapsed_ms = 0; // 本次探测总耗时
            std::string reason;       // 失败原因名；成功为空
        };
        static bool parseHttpHost(const std::string& url, std::string* host, int* port);
        static TcpProbe probeTcp(const std::string& host, int port, int timeout_ms);

    private:
        // 每次 open 一条连接，状态与上下文一起共享持有：
        // close() 只放掉本会话的引用——被 detach 的 IO worker 线程仍握着它
        // 自己捕获的那一份在 av_read_frame 里，读返回后由该线程释放。
        // 旧实现 close() 立刻 avformat_close_input，与在途读直接竞争（UAF）：
        // 慢读 park 超时→abandon→reopen 的路径实测每次 SIGSEGV，且若读恰好
        // 在 reopen 前返回，旧线程还会把旧会话的包投进新会话队列。
        struct Input {
            AVFormatContext* fmt = nullptr;
            std::atomic<bool> abort{false};   // IO worker 停车/抛弃
            // open/find_stream_info 阶段的主动取消与总截止（在发布到 input_ 前即可
            // 由 close() 置 open_abort 打断，不与运行期 IO worker 的 abort 混用）。
            std::atomic<bool> open_abort{false};
            std::atomic<long long> open_deadline_ms{0};
            bool watchdog_armed = false;
            std::chrono::steady_clock::time_point last_io_ok{};
            std::atomic<int> last_ret{0};  // 由 IO worker 与 demux 线程并发读写 → 原子
            ~Input();
        };
        // 【复审重构】input_/format_ctx_/索引/音轨清单由 input_mu_ 保护；open 只在
        // 全部初始化完成后（ready_=true）发布，getter/快照期间不会看到半成品。
        mutable std::mutex input_mu_;
        bool ready_ = false;                       // 受 input_mu_ 保护
        std::shared_ptr<Input> input_;            // 当前会话（close 后可仍被在途读持有）
        std::shared_ptr<Input> opening_;          // 正在 open 但未发布会话（input_mu_ 保护）
        AVFormatContext* format_ctx_ = nullptr;   // 当前会话 context 的非拥有镜像（受锁）
        int video_stream_index_ = -1;
        int audio_stream_index_ = -1;
        std::vector<int> audio_streams_;  // 全部音轨流索引（open 时收集）

        // 网络源 IO 看门狗（AVFormatContext.interrupt_callback）：
        // lavf hls 断连后会内建重试（"Failed to open segment" 无限循环），
        // rw_timeout 只能让单次 IO 失败、拦不住重试循环 → av_read_frame 长期
        // 不返回，重连层拿不到信号。看门狗语义：距上一次成功 read 超过 5s 即
        // 中断内部 IO（返回 AVERROR_EXIT），把失败交还给上层重连。仅网络源 armed。
        // opaque 是 Input*（不是 this）：旧会话被抛弃后，其回调必须继续
        // 读旧会话自己的 abort/看门狗状态，不能跟随对象切到新会话。
        static int watchdogCb(void* opaque);
    };
}}
#endif
