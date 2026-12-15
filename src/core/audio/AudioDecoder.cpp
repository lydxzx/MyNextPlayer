#include "audio/AudioDecoder.h"
#include "util/log.h"
#include "core/config/mnp_env.h"

#include <cmath>


AudioDecoder::AudioDecoder() {
}

AudioDecoder::~AudioDecoder() {
    if (swr_ctx_) {
        swr_free(&swr_ctx_);
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
    }
}

bool AudioDecoder::init(int streamIndex, AVFormatContext* fmtCtx) {
    // 可重入：音轨切换时先释放旧解码/重采样上下文
    if (swr_ctx_) {
        swr_free(&swr_ctx_);
        swr_ctx_ = nullptr;
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }

    AVCodecParameters* codecpar = fmtCtx->streams[streamIndex]->codecpar;

    // 记录容器流时基：解码帧的 pts 来自包时间戳，必须按流时基换算成秒
    stream_time_base_ = fmtCtx->streams[streamIndex]->time_base;

    // 查找解码器
    const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) {
        return false;
    }
    
    // 分配编解码器上下文
    codec_ctx_ = avcodec_alloc_context3(codec);
    // 测试钩子：伪造音频解码上下文分配失败（默认关）。
    if (mnp_env("MNP_FAKE_ADEC_ALLOC_FAIL")) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }
    if (!codec_ctx_) {
        return false;
    }

    // 复制参数到上下文
    int ret = avcodec_parameters_to_context(codec_ctx_, codecpar);
    if (ret < 0) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
        return false;
    }

    // 打开解码器
    ret = avcodec_open2(codec_ctx_, codec, nullptr);
    // 测试钩子：伪造音频解码打开失败（默认关）；失败必须释放已分配的 context。
    if (mnp_env("MNP_FAKE_ADEC_OPEN_FAIL")) ret = AVERROR(ENOMEM);
    if (ret < 0) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
        return false;
    }
    
    // 初始化重采样器（转换为 SDL 支持的格式：S16，立体声）
    // 使用 swr_alloc_set_opts2 直接设置声道布局，兼容 FFmpeg 5.1+ / 6.1 / 8.0
    AVChannelLayout out_ch_layout;
    av_channel_layout_default(&out_ch_layout, 2);  // 输出立体声

    // display-tempo：输入率虚标 tempo 倍 ⇒ 输出率不变时消费更快。
    // 48000×1.001=48048 ⇒ 精确 1000/1001；实际倍率回读给媒体时钟用。
    // 输出率可固定为设备率（换轨不重开设备）：此时 swr 同时承担
    // 44.1k→48k 这类重采样。tempo 的"虚标"必须乘在**源**采样率上，
    // 实际倍率 = 虚标输入率 / 源采样率（不是 / 输出率，否则重采样时媒体时钟会错）。
    const int codec_rate = codec_ctx_->sample_rate;
    const int out_rate = (out_rate_req_ > 0) ? out_rate_req_ : codec_rate;
    int in_rate = codec_rate;
    if (std::fabs(tempo_req_ - 1.0) > 1e-9 && codec_rate > 0) {
        in_rate = (int)std::llround(codec_rate * tempo_req_);
        if (in_rate < 2) in_rate = codec_rate;
    }
    applied_tempo_ = (codec_rate > 0) ? (double)in_rate / (double)codec_rate : 1.0;
    if (in_rate != codec_rate || out_rate != codec_rate) {
        MNP_LOGI_OUT("Audio", "decoder.tempo tempo=%.6f in_rate=%d out_rate=%d codec_rate=%d",
                     applied_tempo_, in_rate, out_rate, codec_rate);
    }

    int ret2 = swr_alloc_set_opts2(&swr_ctx_,
                                   &out_ch_layout, AV_SAMPLE_FMT_S16, out_rate,
                                   &codec_ctx_->ch_layout, codec_ctx_->sample_fmt, in_rate,
                                   0, nullptr);
    av_channel_layout_uninit(&out_ch_layout);
    if (ret2 < 0 || !swr_ctx_) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
        return false;
    }

    if (swr_init(swr_ctx_) < 0) {
        swr_free(&swr_ctx_);
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
        return false;
    }
    
    // 保存音频参数（供 AudioOutput 使用，必须与 swr 的输出一致：立体声 S16）
    sample_rate_ = out_rate;
    channels_ = 2;
    sample_format_ = AV_SAMPLE_FMT_S16;
    
    return true;
}

bool AudioDecoder::decode(AVPacket* pkt, double* out_pts) {
    if (!codec_ctx_) {
        return false;
    }

    bool got = false;
    bool pts_set = false;

    // 【复审修复】一包可能解出多帧（Opus/FLAC/坏包重组）。旧实现每包只
    // receive 一帧，且 send 遇 EAGAIN 直接丢包 ⇒ PCM 中段空洞、时钟永久错位。
    // 这里把 receive 抽干到 EAGAIN；send 遇 EAGAIN 先抽干再重试本包。
    auto drain = [&]() -> int {   // 0=ok  -1=硬错误/分配失败
        for (;;) {
            AVFrame* frame = av_frame_alloc();
            if (!frame) return -1;
            const int r = avcodec_receive_frame(codec_ctx_, frame);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) {
                av_frame_free(&frame);
                return 0;
            }
            if (r < 0) {
                av_frame_free(&frame);
                return -1;
            }

            // 帧时间戳继承自包的 pts，单位是**容器流时基**（见下方原注释）
            double fpts = (double)AV_NOPTS_VALUE;
            int64_t raw = frame->best_effort_timestamp;
            if (raw == AV_NOPTS_VALUE) raw = frame->pts;
            if (raw != AV_NOPTS_VALUE && stream_time_base_.num > 0) {
                fpts = raw * av_q2d(stream_time_base_);
            }
            const bool has_pts = (fpts != (double)AV_NOPTS_VALUE);

            // 精确 seek：目标前的音频帧直接丢弃（不重采样、不入队，
            // 也不建立 first_audio_pts_/门控锚点）。
            const double trim = trim_until_pts_.load(std::memory_order_relaxed);
            if (trim >= 0.0 && has_pts && fpts >= 0.0 && fpts < trim - 1e-3) {
                av_frame_free(&frame);
                continue;
            }

            int out_samples = swr_get_out_samples(swr_ctx_, frame->nb_samples);
            if (out_samples <= 0) out_samples = frame->nb_samples * 2;

            uint8_t* out_data[2] = { nullptr, nullptr };
            int out_linesize = 0;
            if (av_samples_alloc(out_data, &out_linesize, 2, out_samples,
                                 AV_SAMPLE_FMT_S16, 0) < 0) {
                av_frame_free(&frame);
                return -1;
            }
            const int converted = swr_convert(swr_ctx_, out_data, out_samples,
                                              (const uint8_t**)frame->data,
                                              frame->nb_samples);
            if (converted > 0) {
                const int pcm_size = converted * 2 * (int)sizeof(int16_t);
                // 背压：满时等待消费，绝不丢 PCM（队列内部按 abort 放弃）
                // 推送失败（seek/flush 放弃或队列清空）时不能记成"已产出"：
                // 否则调用方会把旧位置的 PTS 当成首帧锚点。
                if (queue_ &&
                    queue_->pushBlocking((uint8_t*)out_data[0], pcm_size, queue_abort_,
                                         has_pts ? fpts : (double)AV_NOPTS_VALUE)) {
                    if (out_pts && !pts_set && has_pts) {
                        *out_pts = fpts;
                        pts_set = true;
                    }
                    got = true;
                }
            }
            av_freep(&out_data[0]);
            av_frame_free(&frame);
        }
    };

    int ret = avcodec_send_packet(codec_ctx_, pkt);
    if (ret == AVERROR(EAGAIN)) {
        if (drain() < 0) return false;
        ret = avcodec_send_packet(codec_ctx_, pkt);
    }
    if (ret < 0 && ret != AVERROR_EOF) {
        return false;
    }
    if (drain() < 0) return false;
    return got;
}

void AudioDecoder::flush() {
    if (codec_ctx_) {
        avcodec_flush_buffers(codec_ctx_);
    }
    // tempo 重采样器内部有少量历史样本；seek 后必须丢弃，
    // 否则旧位置的尾巴会漏进新位置（咔哒声）。原生 1.0 路径行为不变。
    if (swr_ctx_) {
        swr_init(swr_ctx_);
    }
}
