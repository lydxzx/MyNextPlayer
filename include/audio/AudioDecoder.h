#ifndef AUDIO_DECODER_H
#define AUDIO_DECODER_H

#include "audio/AudioFrameQueue.h"

#include <atomic>
#include <functional>

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libswresample/swresample.h>
    #include <libavutil/opt.h>
}

class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();
    
    // 初始化解码器
    bool init(int streamIndex, AVFormatContext* fmtCtx);

    // 幂等释放解码/重采样上下文与解码参数；无音轨会话或析构时调用。
    void close();
    void reset() { close(); }
    
    // 设置帧队列
    void setQueue(AudioFrameQueue* queue) { queue_ = queue; }

    // 【音频背压】队列满时是否放弃本帧（返回 true = 退出/seek/flush）。
    // 由管线注入（running_/is_seeking_/audio_flush_req_）；未设置时阻塞等待。
    void setQueueAbortCheck(std::function<bool()> fn) { queue_abort_ = std::move(fn); }

    // 精确 seek：丢弃 PTS 小于该值的音频帧（秒；<0=关闭）。
    // 与视频端同一阈值 ⇒ 队列里的首个音频帧就落在落点附近，不再需要
    // "按字节跳过"（那个方案在 seek 连击/门控乱序时会把跳过量算成几十秒）。
    void setTrimUntil(double pts) {
        trim_until_pts_.store(pts, std::memory_order_relaxed);
    }
    
    // 解码音频包并把 PCM 推入队列；返回 true 表示本轮至少有一块 PCM 成功入队。
    // 返回 true 时 *out_pts 一定被写入：有原始或连续递推 PTS 时写入有效媒体秒，
    // 并置 *out_pts_valid=true；完全无时间基准时写 AV_NOPTS_VALUE 且置 false，
    // 调用方不得再把初值 0.0 当首帧锚点。flush()/init() 后递推基准重置。
    bool decode(AVPacket* pkt, double* out_pts = nullptr,
                bool* out_pts_valid = nullptr);
    
    // 刷新解码器缓冲区（SEEK 时调用）
    void flush();

    // display-tempo：按 tempo 倍消费源（48Hz 下 23.976→24.0）。
    // 实现为 swr 输入率虚标 tempo 倍：输出率不变，每输出秒消费 tempo 源秒。
    // 必须在 init() 前设置；init 后 appliedTempo() 返回**实际**取整后的倍率
    //（媒体时钟必须用实际值，否则重采样与时钟各差一点会长期漂移）。
    void setTempo(double tempo) {
        tempo_req_ = (tempo > 0.0) ? tempo : 1.0;
        applied_tempo_ = 1.0;
    }
    double appliedTempo() const { return applied_tempo_; }

    // 固定输出采样率：控制条切轨时设备不重开，所有轨由 swr
    // 重采样到同一输出率（0 = 跟随源流采样率，load 时的默认语义）。
    void setOutputRate(int rate) { out_rate_req_ = (rate > 0) ? rate : 0; }
    
    // 测试取证：当前持有的解码上下文（失败回收后应为 nullptr）。零产品行为影响。
    AVCodecContext* codecCtxForTest() const { return codec_ctx_; }

    // 获取音频参数
    int getSampleRate() const { return sample_rate_; }
    int getChannels() const { return channels_; }
    AVSampleFormat getSampleFormat() const { return sample_format_; }
    // S/PDIF 直通是否生效（MNP_AUDIO_PASSTHROUGH=1 且源为 AC-3；输出为
    // 48kHz/2ch/S16 的 IEC61937 承载流，不解码）
    bool isPassthrough() const { return passthrough_; }
    
private:
    bool decodePassthroughAc3(AVPacket* pkt, double* out_pts, bool* out_pts_valid);
    bool passthrough_ = false;
    AVCodecContext* codec_ctx_ = nullptr;
    SwrContext* swr_ctx_ = nullptr;  // 重采样上下文
    AudioFrameQueue* queue_ = nullptr;
    std::function<bool()> queue_abort_;
    std::atomic<double> trim_until_pts_{-1.0};
    // 仅解码线程访问的连续 PTS 递推状态：遇到无 PTS 帧时沿上一有效帧按帧时长推进，
    // 避免把缺时间戳的 PCM 块伪装成媒体 0s 或造成 seek 裁剪漏裁。
    bool pts_cursor_valid_ = false;
    double next_pts_sec_ = 0.0;

    // 【seek 音频 PTS 单位错】解码帧继承的是**容器流时基**下的包时间戳
    // （MKV 常见 1/1000），并非 codec_ctx_->time_base（音频常为 1/sample_rate）。
    // 之前用 codec 时基换算，seek 后锚点会差 sample_rate/1000 倍（实测 48000×）。
    AVRational stream_time_base_ = {0, 1};

    int sample_rate_ = 0;
    int channels_ = 0;
    AVSampleFormat sample_format_ = AV_SAMPLE_FMT_NONE;
    double tempo_req_ = 1.0;
    double applied_tempo_ = 1.0;
    int out_rate_req_ = 0; // 0=跟随源流；>0=固定设备输出率
};

#endif
