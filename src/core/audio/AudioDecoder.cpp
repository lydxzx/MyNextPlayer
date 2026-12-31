#include "audio/AudioDecoder.h"
#include "audio/iec61937.h"
#include "util/log.h"
#include "core/config/mnp_env.h"

#include <cmath>


AudioDecoder::AudioDecoder() {
}

AudioDecoder::~AudioDecoder() {
    close();
}

void AudioDecoder::close() {
    if (swr_ctx_) {
        swr_free(&swr_ctx_);
        swr_ctx_ = nullptr;
    }
    if (codec_ctx_) {
        avcodec_free_context(&codec_ctx_);
        codec_ctx_ = nullptr;
    }
    pts_cursor_valid_ = false;
    next_pts_sec_ = 0.0;
    sample_rate_ = 0;
    channels_ = 0;
    sample_format_ = AV_SAMPLE_FMT_NONE;
    applied_tempo_ = 1.0;
    stream_time_base_ = {0, 1};
    trim_until_pts_.store(-1.0, std::memory_order_relaxed);
    // decode() 先判 passthrough_ 再判 !codec_ctx_；close 后必须复位，
    // 否则误调用会绕过空指针守卫直接推 IEC61937 burst。
    passthrough_ = false;
}

bool AudioDecoder::init(int streamIndex, AVFormatContext* fmtCtx) {
    // 入参校验必须在释放旧上下文之前：越界/非音频流直接拒绝，不先破坏旧状态。
    if (!fmtCtx || !fmtCtx->streams || streamIndex < 0 ||
        streamIndex >= static_cast<int>(fmtCtx->nb_streams) ||
        !fmtCtx->streams[streamIndex] ||
        !fmtCtx->streams[streamIndex]->codecpar ||
        fmtCtx->streams[streamIndex]->codecpar->codec_type != AVMEDIA_TYPE_AUDIO) {
        MNP_LOGW_ERR("Audio", "decoder.init rejected stream=%d nb_streams=%d",
                     streamIndex, fmtCtx ? static_cast<int>(fmtCtx->nb_streams) : -1);
        return false;
    }

    // 可重入：入参校验通过后再释放旧解码/重采样上下文
    close();

    AVCodecParameters* codecpar = fmtCtx->streams[streamIndex]->codecpar;

    // 记录容器流时基：解码帧的 pts 来自包时间戳，必须按流时基换算成秒
    stream_time_base_ = fmtCtx->streams[streamIndex]->time_base;

    // 【S/PDIF 直通】MNP_AUDIO_PASSTHROUGH=1 且源为 AC-3：不解码，按 IEC61937
    // 封装成 48kHz/2ch/S16 承载流（1536 采样 / 6144 字节 / 帧）送音频输出。
    // 其它编码（EAC3/DTS）当前回退正常解码，避免不完整的 burst 时序。
    {
        const char* pt = mnp_env("MNP_AUDIO_PASSTHROUGH");
        passthrough_ = (pt && pt[0] == '1' && codecpar->codec_id == AV_CODEC_ID_AC3);
        if (passthrough_) {
            sample_rate_ = 48000;
            channels_ = 2;
            sample_format_ = AV_SAMPLE_FMT_S16;
            applied_tempo_ = 1.0;
            MNP_LOGI_OUT("Audio", "passthrough.enabled codec=ac3 rate=48000");
            return true;
        }
    }

    // 查找解码器
    const AVCodec* codec = avcodec_find_decoder(codecpar->codec_id);
    if (!codec) {
        return false;
    }
    
    // 分配编解码器上下文
    codec_ctx_ = avcodec_alloc_context3(codec);
    // 测试钩子：伪造音频解码上下文分配失败（默认关）。
    if (const char* fk = mnp_env("MNP_FAKE_ADEC_ALLOC_FAIL"); fk && fk[0] && fk[0] != '0') {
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
    if (const char* fk = mnp_env("MNP_FAKE_ADEC_OPEN_FAIL"); fk && fk[0] && fk[0] != '0') ret = AVERROR(ENOMEM);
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
        swr_free(&swr_ctx_);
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

bool AudioDecoder::decode(AVPacket* pkt, double* out_pts, bool* out_pts_valid) {
    if (out_pts) *out_pts = (double)AV_NOPTS_VALUE;
    if (out_pts_valid) *out_pts_valid = false;
    if (passthrough_) {
        return decodePassthroughAc3(pkt, out_pts, out_pts_valid);
    }
    if (!codec_ctx_) {
        return false;
    }

    bool got = false;
    bool pts_set = false;
    const double codec_rate = codec_ctx_->sample_rate > 0 ? (double)codec_ctx_->sample_rate : 48000.0;

    // 一包可能解出多帧（Opus/FLAC/坏包重组）：receive 抽干到 EAGAIN；
    // send 遇 EAGAIN 先抽干再重试本包。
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

            // 帧时间戳单位是容器流时基；缺失时按上一有效帧的帧时长递推，
            // 保证“已产出 PCM”与“可锚定 PTS”口径一致。
            const int64_t raw = (frame->best_effort_timestamp != AV_NOPTS_VALUE)
                                    ? frame->best_effort_timestamp : frame->pts;
            double fpts = (double)AV_NOPTS_VALUE;
            bool has_pts = false;
            if (raw != AV_NOPTS_VALUE && stream_time_base_.num > 0) {
                fpts = raw * av_q2d(stream_time_base_);
                if (std::isfinite(fpts)) {
                    has_pts = true;
                } else {
                    fpts = (double)AV_NOPTS_VALUE;
                }
            }
            const double frame_dur =
                frame->nb_samples > 0 ? ((double)frame->nb_samples / codec_rate) : 0.0;
            if (!has_pts && pts_cursor_valid_) {
                fpts = next_pts_sec_;
                has_pts = true;
            }
            // 递推游标按源媒体帧时长前进（swr/tempo 只改输出样本数，不改源媒体时长）。
            if (has_pts) {
                next_pts_sec_ = fpts + frame_dur;
                pts_cursor_valid_ = true;
            }

            // 精确 seek：目标前的音频帧（含可递推 PTS 的帧）直接丢弃，
            // 不建立 first_audio_pts_/门控锚点。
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
                if (queue_ &&
                    queue_->pushBlocking((uint8_t*)out_data[0], pcm_size, queue_abort_,
                                         has_pts ? fpts : (double)AV_NOPTS_VALUE)) {
                    if (!pts_set) {
                        pts_set = true;   // 记录第一块成功入队 PCM 的时间基准
                        if (out_pts) *out_pts = has_pts ? fpts : (double)AV_NOPTS_VALUE;
                        if (out_pts_valid) *out_pts_valid = has_pts;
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
    // flush 后不得拿 seek 前的旧递推游标冒充新位置帧 PTS，等下一个真实 PTS 重建。
    pts_cursor_valid_ = false;
    next_pts_sec_ = 0.0;
    // tempo 重采样器内部有少量历史样本；seek 后必须丢弃，
    // 否则旧位置的尾巴会漏进新位置（咔哒声）。原生 1.0 路径行为不变。
    if (swr_ctx_) {
        swr_init(swr_ctx_);
    }
}

// S/PDIF 直通（AC-3）：跳过解码，把压缩帧封成 6144 字节 IEC61937 burst 入队。
// 音频时钟按承载流的已播样本推进（1536 采样 / 48kHz = 32ms）；媒体时间同口径。
bool AudioDecoder::decodePassthroughAc3(AVPacket* pkt, double* out_pts,
                                        bool* out_pts_valid) {
    if (!pkt || !pkt->data || pkt->size < 6) return false;
    constexpr double kRate = 48000.0;
    constexpr double kFrameDur = (double)jishi::audio::kAc3BurstSamples / kRate;

    double fpts = (double)AV_NOPTS_VALUE;
    bool has_pts = false;
    if (pkt->pts != AV_NOPTS_VALUE && stream_time_base_.num > 0) {
        fpts = (double)pkt->pts * av_q2d(stream_time_base_);
        if (std::isfinite(fpts)) {
            has_pts = true;
        } else {
            fpts = (double)AV_NOPTS_VALUE;
        }
    }
    if (!has_pts && pts_cursor_valid_) {
        fpts = next_pts_sec_;
        has_pts = true;
    }
    if (has_pts) {
        next_pts_sec_ = fpts + kFrameDur;
        pts_cursor_valid_ = true;
    }
    const double trim = trim_until_pts_.load(std::memory_order_relaxed);
    if (trim >= 0.0 && has_pts && fpts >= 0.0 && fpts < trim - 1e-3) {
        return false;
    }
    std::vector<uint8_t> burst;
    if (!jishi::audio::iec61937EncapsulateAc3(
            pkt->data, static_cast<size_t>(pkt->size), &burst)) {
        // 坏帧/超大帧：取证细节进 debug，避免坏流刷屏
        MNP_LOGD_STREAM_ERR("Audio", "passthrough.bad_frame size=" << pkt->size);
        return false;
    }
    if (!queue_) return false;
    if (!queue_->pushBlocking(burst.data(), (int)burst.size(), queue_abort_,
                              has_pts ? fpts : (double)AV_NOPTS_VALUE)) {
        return false;
    }
    if (out_pts) *out_pts = has_pts ? fpts : (double)AV_NOPTS_VALUE;
    if (out_pts_valid) *out_pts_valid = has_pts;
    return true;
}
