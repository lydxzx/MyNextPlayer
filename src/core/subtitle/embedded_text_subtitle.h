#ifndef JISHI_SUBTITLE_EMBEDDED_TEXT_SUBTITLE_H
#define JISHI_SUBTITLE_EMBEDDED_TEXT_SUBTITLE_H

// 内嵌文本字幕（容器内 SRT/ASS/SSA/WebVTT/MOV_TEXT 等）提取与 ASS 合成：
// 独立打开本地媒体文件（不干扰主 demux 线程），按语言优先级选一条文本字幕流，
// 解码全部包并合成可直接交 libass 解析的 ASS 文本（ASS 流保留自带样式头）。

#include <cstddef>
#include <string>
#include <vector>

extern "C" {
#include <libavcodec/avcodec.h>
}

namespace jishi {
namespace subtitle {

struct EmbeddedTextSubtitle {
    int stream_index = -1;
    std::string language;      // 容器语言标签（可能为空/und）
    std::string codec;         // 编码名（subrip/ass/webvtt/...）
    std::string display_name;  // 轨道显示名，如 "内嵌: chi (subrip)"
    std::string ass_text;      // 合成 ASS 全文
    size_t event_count = 0;    // 合成事件行数
};

// 是否内嵌文本字幕编码（排除位图字幕 PGS/DVD/DVB/XSUB）
bool isTextSubtitleCodec(AVCodecID id);

// 从本地媒体文件提取内嵌文本字幕：preferred_langs 为空时用系统语言优先；
// 无语言命中则 disposition.default 优先，最后第一条文本字幕流。
// 找到并成功解码出至少一条事件返回 true。
bool extractEmbeddedTextSubtitle(const std::string& path,
                                 const std::vector<std::string>& preferred_langs,
                                 EmbeddedTextSubtitle* out);

// 秒 → ASS 时间 "H:MM:SS.cc"（负值钳 0）
std::string embeddedAssTime(double seconds);

// 合成 ASS 头：extradata 含 ASS 原始头（[Script Info]）时保留到 [Events] 前并
// 补标准 Format 行；否则返回默认骨架（与 SRT→ASS 同款式，PlayRes 384x288）。
std::string buildAssHeaderForStream(const uint8_t* extradata, size_t extradata_size);

// 把 FFmpeg 文本字幕 rect->ass 的两种形态统一成完整 Dialogue 行：
//   - "Dialogue: ..."（ASS 解码器原样透传）：原样返回；
//   - "readorder,layer,style,speaker,m0,m1,m2,effect,text"（无时间字段）：
//     用 start/end 补齐 Layer/Start/End/Style/... 字段；字段不足回落纯文本。
std::string normalizeAssDialogueLine(const std::string& ass,
                                     double start_sec, double end_sec);

// 纯文本 → 完整 Dialogue 行（换行转 \N）
std::string plainTextToAssDialogue(const std::string& text,
                                   double start_sec, double end_sec);

}  // namespace subtitle
}  // namespace jishi

#endif  // JISHI_SUBTITLE_EMBEDDED_TEXT_SUBTITLE_H
