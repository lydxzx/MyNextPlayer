#ifndef DECODER_H
#define DECODER_H

#include <chrono>
#include <mutex>
#include <atomic>
#include <deque>
#include <string>

extern "C" {
    #include <libavcodec/avcodec.h>
    #include <libavformat/avformat.h>
    #include <libavutil/frame.h>
    #include <libavutil/hwcontext.h>
}

#include "hwdecoder.h"
#include "deferred_fallback_packet.h"

// 前向声明
namespace jishi { namespace core {
    class DecodePredictor;
}}

namespace jishi { namespace core {

class Decoder {
public:
    Decoder();
    ~Decoder();

    // 视频接口
    // init() 自动尝试硬件解码，失败后降级到软件解码
    bool init(int streamIndex, AVFormatContext* fmtCtx);

    // 解码一帧。返回的帧总是 CPU 可访问的（HW 帧内部自动传输到 CPU）
    // 调用者负责 av_frame_free()
    AVFrame* decode(AVPacket* pkt);

    bool flush();
    AVRational get_time_base() const { return time_base_; }
    int64_t get_last_pts() const { return last_pts_; }
    int64_t get_video_start_pts() const { return video_start_pts_; }

    // 硬件解码控制
    void setPreferredHwBackend(HwBackend backend) { preferred_hw_backend_ = backend; }
    HwBackend getPreferredHwBackend() const { return preferred_hw_backend_; }

    // D3D11VA 适配器选择（--gpu-adapter）。空=不选，行为与历史一致。
    void setGpuAdapter(const std::string& s) { gpu_adapter_ = s; }
    HwBackend getActiveHwBackend() const { return active_hw_backend_; }
    bool isHardwareDecoding() const { return active_hw_backend_ != HwBackend::NONE; }
    // "请求到 HW 设备"与"这一帧真是硬件解出来的"是两件事：前者只看
    // avcodec_open2 成不成功，后者由帧上的 hw_frames_ctx 说话。profile 不支持
    // （h264 High 4:4:4）时 FFmpeg 会自己退回软件格式并正常出帧，于是 isHardwareDecoding()
    // 为真而实际全程 CPU 在解。所有"到底在不在硬解"的对外表述都要读这个标志。
    bool hwPathEngaged() const { return hw_path_engaged_; }

    // 【方案1】HW 帧传输模式（cuda_gfx.h 中 CudaTransferMode）：
    // 0=同步 av_hwframe_transfer_data，1=pinned 异步，2=GL interop 零拷贝直通，
    // 3=同 API 直采直通：帧原样交给渲染侧（D3D11 后端），
    //   既不回读 CPU 也不跨 API 共享
    void setTransferMode(int mode) { transfer_mode_ = mode; }
    // 【interop 协商下沉】load 阶段 hw_frames_ctx 未挂载（FFmpeg 首帧协商才
    // 建），getHwSwFormat 读不到 sw_format——协商结果由管线传此标志，
    // postProcessHwFrame 首帧时补完成 0→2 升级
    void setInteropAvailable(bool avail) { interop_available_ = avail; }
    // 【协商下沉】首帧 hw_frames_ctx 就绪时，模式 0 该升到哪一档：
    // 2=GL interop（历史默认），3=D3D11 后端同 API 直采。由管线按渲染后端设定。
    void setPassthroughTarget(int mode) { passthrough_target_ = mode; }
    // 宿主 GL 上下文在运行期才就绪（嵌入式 Qt 先起引擎、
    // 后建窗）：拿到当前上下文后请求下一帧起切零拷贝直通。带锁，避免与
    // decode()/postProcessHwFrame 竞争 transfer_mode_。
    void enableInteropPassthrough(int target);
    void disableInteropPassthrough();
    // 【同 API 直采】渲染端要直接采样解码纹理 ⇒ D3D11VA 纹理必须
    // D3D11_BIND_SHADER_RESOURCE（FFmpeg 默认只给 BIND_DECODER）。**必须在
    // init()/打开解码器之前设**，设备上下文建好就来不及了。默认 false ⇒ 历史行为。
    void setHwTexSrvBind(bool on) { hw_tex_srv_bind_ = on; }
    int getTransferMode() const { return transfer_mode_; }
    // 暴露 CUDA HW 设备上下文（供管线在 load 阶段提取 CUcontext 做探测）
    AVBufferRef* getHwDeviceCtx() { return hw_device_ctx_; }
    // 同管线换台：init() 可重入。成功后把 D3D11 设备留一份引用，
    // 下次 init 优先复用它——渲染端在首帧时已 AddRef 并绑定该设备（同 API
    // 直采），换源若另建一个设备，新旧两个 device 交替 Present/采样就是
    // DXGI_ERROR_DEVICE_REMOVED 的直接来源。
    void setHwDeviceReuse(AVBufferRef* ref) {
        av_buffer_unref(&hw_device_reuse_);
        if (ref) hw_device_reuse_ = av_buffer_ref(ref);
    }
    // 【解码路径可观测】"到底是哪块卡在解码"。D3D11VA 从自己的设备上下文里取
    // DXGI 适配器名（带厂商，如 "Intel(R) HD Graphics 630 (0x8086)"），只查一次并
    // 缓存——COM 查询不是每帧该做的事。非 D3D11/无设备上下文时返回空串，
    // 由上层改用显示侧（GL_RENDERER）的名字。
    // 为什么需要它：日志里三行 hevc "候选顺序噪声"在**硬件路径同样出现**（实测），
    // "transfer mode: 0" 又可能在首帧被重判为 zero-copy ⇒ 人/AI 都判不对软硬解，
    // 外部据此误报过一次"跑的是 CPU 软解"。结论必须有一行说清楚。
    std::string hwAdapterName();
    // 查询 HW 帧池 SW 像素格式（NV12/P010...），供管线协商 interop/pinned 传输模式
    AVPixelFormat getHwSwFormat() const;
    // 延迟软解回退期间内部 pending 队列已达软水位（供上游暂停喂包做闭环背压，
    // 而不是把无上限包积压进解码器；绝不因此丢包）。线程安全。
    bool decodeBackpressured() const;
    // 供管线在 interop 运行期失败时手动降级传输（渲染线程调用）。
    // 返回新分配的 CPU 帧（调用方用 VideoFrameQueue::releaseFrame 归还）；
    // **hw_frame 所有权不变**，仍由调用方归还——本函数只借用它做回读。
    AVFrame* transferHwToCpu(AVFrame* hw_frame);

    // 高级优化模块接口（可选）
    void setDecodePredictor(DecodePredictor* predictor) { decode_predictor_ = predictor; }
    DecodePredictor* getDecodePredictor() { return decode_predictor_; }
    void setHighPerformanceDecode(bool is_high_perf) { is_high_perf_decode_ = is_high_perf; }
    bool isHighPerformanceDecode() const { return is_high_perf_decode_; }

    // 
    // 按分辨率选择软解/硬解码线程数（1080p→6、4K→8，小机器按 2×核数封顶）
    static int chooseThreadCount(int width, int height);
    // 弱机降级：跳过非参考帧的环路滤波（AVDISCARD_NONREF），解码提速、画质略降
    void setSkipLoopFilterNonRef(bool enable);
    // 【seek 追赶】trim 追赶段跳过非参考帧（mpv hr-seek 的 framedrop 策略）。
    // 仅影响后续送包的解码；调用方负责在落点前恢复 false。
    void setSkipNonRef(bool on);

    // 查询解码的视频分辨率
    int getWidth() const { return width_; }
    int getHeight() const { return height_; }

    // 测试取证：当前持有的解码上下文 / HW 设备上下文（失败回收后应为 nullptr）。
    // 只读快照，零产品行为影响。
    AVCodecContext* codecCtxForTest() const { return codec_ctx_; }
    AVBufferRef* hwDeviceCtxForTest() { return hw_device_ctx_; }

    // 【MEM 取证·MNP_MEM_DIAG】软解 get_buffer2 计数（累计分配字节/次数）。
    // 为什么不用外部 RSS 反推：4K10 一帧 18.8MB，差值只能估"约 17 帧"；
    // 这里直接量化 FFmpeg 内部 AVBufferPool 的实际分配（池按需新建、空闲复用），
    // 再与队列持有字节对比就能把"解码 DPB"和"输出队列"拆开。
    static long long diagAllocBytes();
    static long long diagAllocCount();
    static void diagReset();

private:
    friend class DecoderFallbackTest;

    // 尝试初始化硬件解码
    bool tryInitHwDecoder(AVCodecParameters* codecpar, AVFormatContext* fmtCtx,
                          const HwBackend* priority, int count);

    // 用指定解码器遍历目标设备类型建 HW 上下文（tryInitHwDecoder
    // 的解码器候选 × 设备类型双层循环内层）
    bool tryOpenHwWithCodec(AVCodecParameters* codecpar, const AVCodec* codec,
                            const HwBackend* priority, int count,
                            const AVHWDeviceType* target_types, int num_types);

    // 初始化软件解码（原逻辑）
    bool tryInitSwDecoder(AVCodecParameters* codecpar);

    // get_format 回调（静态，用于选择 HW 像素格式）
    static AVPixelFormat getHwFormat(AVCodecContext* ctx, const AVPixelFormat* pixFmts);

    // 【MEM 取证】软解计数用 get_buffer2：行为与默认完全一致，只累加 buf 字节
    static int countedGetBuffer2(AVCodecContext* ctx, AVFrame* frame, int flags);

    // 将 HW 帧传输到 CPU
    AVFrame* transferHwFrame(AVFrame* hw_frame);

    // 【方案1】按 transfer_mode_ 后处理 HW 帧：
    // 直通（interop 零拷贝）/ pinned 异步拷贝 / 同步 CPU 拷贝，失败自动降级
    AVFrame* postProcessHwFrame(AVFrame* hw_frame);

    // 从解码器收一帧并做 HW 后处理/预测记录（decode() 公共尾部逻辑）
    AVFrame* receiveDecodedFrame(AVPacket* current_sent_packet);

    // HW 判死回退：记录会话坏档 + 释放 HW 上下文 + 复用
    // tryInitSwDecoder 重建。receive 错误与 send 错误（如 get_format 协商
    // 失败 EINVAL）共用。调用方须持有 codec_mutex_。
    bool fallbackToSw();
    void cachePendingPacket(AVPacket* packet);
    void promoteDeferredFallbackPacket();
    void fallbackAndCachePacket(AVPacket* packet);

    AVCodecContext* codec_ctx_ = nullptr;
    AVRational time_base_ = {0, 1};
    int64_t last_pts_ = AV_NOPTS_VALUE;
    int64_t video_start_pts_ = 0;
    int width_ = 0;
    int height_ = 0;

    // 硬件解码相关
    std::atomic<HwBackend> preferred_hw_backend_{HwBackend::AUTO};
    std::string gpu_adapter_;   // 空=默认选卡
    std::atomic<HwBackend> active_hw_backend_{HwBackend::NONE};
    // 第一帧带 hw_frames_ctx 时才置真——见 hwPathEngaged() 的注释
    std::atomic<bool> hw_path_engaged_{false};
    bool hw_sw_frame_warned_ = false;   // HW 通道却没 hw_frames_ctx：只报一次
    // get_format 是 FFmpeg 在**解码时**回调的，而它要读的设备类型原先是初始化循环里的
    //   栈上局部量 ⇒ codec_ctx_->opaque 指向已经结束的栈帧。没崩的时候也不代表对，只是那块栈
    //   恰好还可读。存放点必须与解码器同寿。
    AVHWDeviceType get_format_hw_type_ = AV_HWDEVICE_TYPE_NONE;
    AVBufferRef* hw_device_ctx_ = nullptr;
    AVBufferRef* hw_device_reuse_ = nullptr;   // 跨 session 复用的 D3D11 设备
    std::string hw_adapter_name_;      // 【解码路径可观测】缓存的解码侧适配器名
    bool hw_adapter_queried_ = false;  // 只查一次（COM/驱动查询不进每帧路径）
    AVBufferRef* hw_frames_ctx_ = nullptr;
    int consecutive_hw_errors_ = 0;  // 连续HW错误计数
    static constexpr int HW_ERROR_THRESHOLD = 5;  // 稳态：连续5次错误才回退
    // 当前 HW 上下文成功解出的帧数（0 = 启动窗口：首个真实解码
    // 错误即判死回退——hwaccel 注册表不校验 GPU 代际，open 成功 ≠ 真能解）
    unsigned long long hw_decoded_frames_ = 0;

    // 【方案1】传输模式与日志去重
    std::atomic<int> transfer_mode_{0};          // CudaTransferMode（默认同步 CPU）
    std::atomic<bool> interop_available_{false};   // 【interop 协商下沉】load 阶段管线传入
    std::atomic<int> passthrough_target_{2};       // 默认 2=保持历史语义（GL interop）
    bool hw_tex_srv_bind_ = false;     // true=解码纹理加 SHADER_RESOURCE 绑定
    bool interop_neg_failed_ = false;  // sw_format 不支持/协商失败（不再重试）
    bool transfer_mode_logged_ = false;

    // EAGAIN 时缓存的 packet 队列（send_packet 输入队列满，按序补发）
    // 破坏码流顺序是 HEVC 参考链断裂（RPS 错误）的根源，禁止丢弃。
    // 【丢包修复】旧实现为单包 pending：补发 EAGAIN 时当前包被直接丢弃
    // （解码慢 → EAGAIN 频发 → 大量丢包 → 视频内容快进甩开音频），
    // 改为队列：EAGAIN 时当前包入队，按码流顺序补发。
    std::deque<AVPacket*> pending_pkts_;

    // 回退因 pinned 槽仍活跃而延迟时，触发包必须与后续包分开保存。
    DeferredFallbackPacket deferred_fallback_pkt_;
    bool fallback_deferred_ = false;
    // 延迟回退的重试退避与一次性 GL interop 清理标志（持 codec_mutex_ 访问）。
    bool fallback_gl_shutdown_done_ = false;
    std::chrono::steady_clock::time_point fallback_next_try_{};
    int fallback_retry_shift_ = 0;
    // 延迟回退期间弹出 out_frames_ 已收干帧返回下游（标准 CPU 传输，不占 pinned 槽）。
    // 调用方须持有 codec_mutex_。
    AVFrame* popDeferredOutputFrame();

    // 【POC 修复】收干式驱动的内部帧输出队列。
    // ffplay/CLI 均为 send 后循环 receive 到 EAGAIN（收干解码器输出）；
    // 旧的 1:1 send/receive 模式让输出长期积压，破坏 frame threading
    // 的 DPB 参考管理（实测 4K 10-bit HEVC 报 2746 个 "Could not find
    // ref with POC"，而同库同参数收干驱动为 0）。decode() 收干后一次
    // 返回一帧，余帧在此排队由后续调用逐次返回。
    std::deque<AVFrame*> out_frames_;

    // 高级优化模块（可选）
    DecodePredictor* decode_predictor_ = nullptr;
    bool is_high_perf_decode_ = false;

    // 线程安全
    mutable std::mutex codec_mutex_;
};

}} // namespace jishi::core

#endif // DECODER_H