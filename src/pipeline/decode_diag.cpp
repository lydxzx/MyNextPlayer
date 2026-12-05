// 解码路径诊断：HW 表面池收紧与容量账
// （自 async_pipeline.cpp 原样迁出，行为不变）。
#include "pipeline/async_pipeline.h"

#include "util/log.h"

#include <algorithm>
#include <cstdio>
#include <iostream>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
}

namespace jishi { namespace pipeline {

// 解码表面账：按 FFmpeg 自报的池容量收紧视频队列，并打印单张/合计。
void AsyncPipeline::logHwSurfaceAccounting(const AVFrame* f, bool hw_used) {
    if (f->hw_frames_ctx) {
        const AVHWFramesContext* ft =
            reinterpret_cast<const AVHWFramesContext*>(f->hw_frames_ctx->data);
        // D3D11VA 静态表面池是有限的（实测 720×576 H.264：24 张）。
        // 消费端被模态拖动卡住时，输出队列会一路灌到默认 30 张，把池占满 ⇒
        // avcodec_receive/send 报 "Static surface pool size exceeded"，连错 5 次
        // 被当成硬解坏档永久降软解。队列上限按池容量收紧（pool/3，3~20），
        // 给 DPB 与渲染端在途帧留出余额。
        if (hw_used && ft->initial_pool_size > 0 &&
            hw_pool_cap_applied_ != ft->initial_pool_size) {
            const size_t cap = (size_t)std::max(3, std::min(20, ft->initial_pool_size / 3));
            if (video_queue_ && (video_queue_->capacity() > cap ||
                                 queue_capacity_max_.load(std::memory_order_relaxed) > cap)) {
                video_queue_->setCapacity(cap);
                queue_capacity_max_ = (int)cap;
                queue_capacity_target_ = (int)cap;
                MNP_LOGD_STREAM_OUT("MEM", "静态表面池 " << ft->initial_pool_size
                                << " 张 ⇒ 视频队列上限 " << cap
                                << "（防消费端卡顿时池耗尽被判软解）");
            }
            hw_pool_cap_applied_ = ft->initial_pool_size;
        }
        // 一张表面的真实字节数必须走 av_image_get_buffer_size（按色度子采样与对齐算）。
        // 第一版在这里把 comp[p].depth 直接相加，P010 算出 3.75 B/px（真值 3 B/px）
        // ⇒ 4K 池被高估 25% ——正是会被写进结论的那种数字。
        const int bytes = av_image_get_buffer_size(ft->sw_format, ft->width, ft->height, 1);
        const int pool = ft->initial_pool_size > 0 ? ft->initial_pool_size : 0;
        const double bpp = (bytes > 0 && ft->width > 0 && ft->height > 0)
            ? static_cast<double>(bytes) / (ft->width * (double)ft->height) : 0.0;
        MNP_LOGD_OUT("MEM", "解码表面 pool_size=%d %dx%d fmt=%s sw=%s bpp=%.2f"
                    " ⇒ 单张=%.1fMB 合计=%.1fMB\n",
                    pool, ft->width, ft->height,
                    av_get_pix_fmt_name(ft->format) ? av_get_pix_fmt_name(ft->format) : "?",
                    av_get_pix_fmt_name(ft->sw_format) ? av_get_pix_fmt_name(ft->sw_format) : "?",
                    bpp, (bytes > 0 ? bytes : 0) / 1048576.0,
                    (bytes > 0 ? bytes : 0) * (double)pool / 1048576.0);
    } else {
        MNP_LOGD_OUT("MEM", "解码表面：无 hw_frames_ctx（软解，帧在普通内存）");
    }
}

// 渲染侧路径描述（原 logDecodePathOnce 段原样迁出）。
const char* AsyncPipeline::decodeRenderDesc(bool gpu_render, int sink_state) {
    // 渲染侧措辞必须区分两个 GPU 后端，否则"GL 硬件合成"这句在
    // D3D11 路径上是假的（而这条日志正是外部判断"到底谁在画"的依据）
    // headless（嵌入式）引擎自己**不画**：帧由宿主的 GL 上下文绘制。旧措辞
    // 把"引擎没有渲染器"写成"软件SDL"，与宿主实际走的硬件合成相反。
    return headless_
               ? (sink_state == 1 ? "宿主GL(零拷贝共享纹理)"
                  : sink_state == 2 ? "宿主GL(CPU 上传合成)"
                                    : "宿主GL(待挂接)")
           : renderer_.usingD3D11() ? "D3D11(硬件合成，与解码同 API)"
           : gpu_render ? "GL(硬件合成)"
                        : "软件SDL(CPU 缩放+位图合成)";
}

// 适配器名解析（原 logDecodePathOnce 段原样迁出）。
std::string AsyncPipeline::resolveDecodeAdapter(bool gpu_render, bool have_host,
                                                const std::string& host_name,
                                                bool hwdec, bool* from_gl) {
    std::string adapter = video_decoder_.hwAdapterName();
    *from_gl = false;
    if (adapter.empty() && gpu_render) {
        const std::string glname = renderer_.gpuRendererName();
        if (!glname.empty()) { adapter = glname; *from_gl = true; }
    }
    if (adapter.empty() && headless_ && have_host) {
        adapter = host_name;
        *from_gl = true;
    }
    if (adapter.empty()) adapter = hwdec ? "(未取到)" : "CPU";
    return adapter;
}

// 解码路径结论行（原 logDecodePathOnce 段原样迁出）。
void AsyncPipeline::logDecodePathConclusion(bool first, bool hw_used, bool frame_on_gpu,
                                            const std::string& dec_desc, const char* xfer,
                                            const char* render, const std::string& adapter,
                                            bool adapter_from_gl) {
    MNP_LOGI_STREAM_OUT("Decoder", (first ? "结论 · " : "路径更新 · ")
              << "解码=" << dec_desc
              << " · " << (first ? "首帧在" : "帧在") << (frame_on_gpu ? "显存" : "内存")
              << " · 传输=" << xfer
              << " · 渲染=" << render
              << " · 适配器=" << adapter
              << (adapter_from_gl ? "(取自显示侧 GL)" : ""));

    // 只在"硬解但帧被搬回 CPU"时补一句——这句话的价值就是拦住
    // "看到内存帧就说是软解"这个误读；措辞不再顺带断言渲染方式（那是另一个轴）。
    // 条件从 hwdec 换成 hw_used：软件出帧的会话根本没有"回拷"这回事，
    // 原来那句"这**不是软解**"在 h264 High 4:4:4 上恰好把结论说反了。
    if (hw_used && !frame_on_gpu) {
        MNP_LOGD_STREAM_OUT("Decoder", "提示：解码在 GPU，帧已回拷到 CPU（传输=" << xfer
                        << "）——这**不是软解**；要看真软解用 MNP_NO_HW=1");
    }

}

}} // namespace jishi::pipeline
