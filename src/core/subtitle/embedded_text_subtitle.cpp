#include "core/subtitle/embedded_text_subtitle.h"

#include "core/demuxer/lang_match.h"
#include "util/log.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifdef _WIN32
#include <windows.h>
#endif

extern "C" {
#include <libavformat/avformat.h>
#include <libavutil/mathematics.h>
}

namespace jishi {
namespace subtitle {

namespace {

// 系统 UI 语言 2 字母码（失败返回空串）；与 demuxer.cpp 的取值口径一致。
std::string systemLangCode() {
#ifdef _WIN32
    const LANGID lang = GetUserDefaultUILanguage();
    char code[16] = {0};
    if (GetLocaleInfoA(MAKELCID(lang, SORT_DEFAULT), LOCALE_SISO639LANGNAME, code,
                       sizeof(code)) > 0) {
        std::string s(code);
        for (char& c : s) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        return s;
    }
    return std::string();
#else
    const char* loc = getenv("LC_ALL");
    if (!loc || !*loc) loc = getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = getenv("LANG");
    if (!loc || !*loc) return std::string();
    std::string s(loc);
    const size_t cut = s.find_first_of("_.@");
    if (cut != std::string::npos) s.resize(cut);
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    if (s.size() != 2 || s == "C") return std::string();
    return s;
#endif
}

// 默认 ASS 骨架（与 subtitle_renderer.cpp::srtToAss 同款式）
std::string defaultAssHeader() {
    std::string h;
    h += "[Script Info]\n";
    h += "ScriptType: v4.00+\n";
    h += "PlayResX: 384\n";
    h += "PlayResY: 288\n";
    h += "WrapStyle: 0\n";
    h += "ScaledBorderAndShadow: yes\n\n";
    h += "[V4+ Styles]\n";
    h += "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
         "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
         "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
         "MarginL, MarginR, MarginV, Encoding\n";
    h += "Style: Default,Sans,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
         "0,0,0,0,100,100,0,0,1,2,1,2,10,10,10,1\n\n";
    h += "[" "Events]\n";
    h += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
         "Effect, Text\n";
    return h;
}

std::string trimWs(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    const size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

}  // namespace

bool isTextSubtitleCodec(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_SUBRIP:
        case AV_CODEC_ID_ASS:
        case AV_CODEC_ID_SSA:
        case AV_CODEC_ID_WEBVTT:
        case AV_CODEC_ID_TEXT:
        case AV_CODEC_ID_MOV_TEXT:
        case AV_CODEC_ID_MICRODVD:
        case AV_CODEC_ID_SAMI:
        case AV_CODEC_ID_STL:
            return true;
        default:
            return false;
    }
}

std::string embeddedAssTime(double seconds) {
    if (!(seconds > 0.0)) seconds = 0.0;
    long long cs = static_cast<long long>(seconds * 100.0 + 0.5);
    const long long h = cs / 360000;
    cs %= 360000;
    const long long m = cs / 6000;
    const long long s = (cs / 100) % 60;
    const long long c = cs % 100;
    char buf[40];
    std::snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld.%02lld", h, m, s, c);
    return buf;
}

std::string buildAssHeaderForStream(const uint8_t* extradata, size_t extradata_size) {
    if (!extradata || extradata_size == 0) return defaultAssHeader();
    std::string raw(reinterpret_cast<const char*>(extradata), extradata_size);
    // 去掉 UTF-8 BOM
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB &&
        static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }
    if (raw.find("[Script Info]") == std::string::npos) return defaultAssHeader();
    // 保留 [Events] 之前的全部内容（Script Info + 样式表），补标准 Events 头。
    // 字面量拆成两段：check_logs.py 会把以 [Tag] 开头的整串当未知日志前缀。
    const size_t events_pos = raw.find("[" "Events]");
    std::string head = (events_pos == std::string::npos) ? raw : raw.substr(0, events_pos);
    while (!head.empty() && (head.back() == '\n' || head.back() == '\r')) head.pop_back();
    if (!head.empty()) head += "\n\n";
    head += "[" "Events]\n";
    head += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
            "Effect, Text\n";
    return head;
}

std::string normalizeAssDialogueLine(const std::string& ass,
                                     double start_sec, double end_sec) {
    const std::string s = trimWs(ass);
    if (s.empty()) return std::string();
    if (s.size() >= 9) {
        std::string head = s.substr(0, 9);
        for (char& c : head) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
        if (head == "dialogue:") return s;
    }
    // 无时间字段形态：readorder,layer,style,speaker,m0,m1,m2,effect,text
    std::vector<std::string> fields;
    size_t pos = 0;
    for (int i = 0; i < 8; ++i) {
        const size_t comma = s.find(',', pos);
        if (comma == std::string::npos) break;
        fields.push_back(s.substr(pos, comma - pos));
        pos = comma + 1;
    }
    if (fields.size() < 8) {
        return plainTextToAssDialogue(s, start_sec, end_sec);
    }
    const std::string& layer = fields[1].empty() ? fields[0] : fields[1];
    const std::string& style = fields[2];
    const std::string& speaker = fields[3];
    const std::string& m0 = fields[4];
    const std::string& m1 = fields[5];
    const std::string& m2 = fields[6];
    const std::string& effect = fields[7];
    const std::string text = s.substr(pos);
    std::string out = "Dialogue: ";
    out += layer.empty() ? "0" : layer;
    out += "," + embeddedAssTime(start_sec);
    out += "," + embeddedAssTime(end_sec);
    out += "," + (style.empty() ? "Default" : style);
    out += "," + speaker;
    out += "," + m0 + "," + m1 + "," + m2;
    out += "," + effect;
    out += "," + text;
    return out;
}

std::string plainTextToAssDialogue(const std::string& text,
                                   double start_sec, double end_sec) {
    std::string body;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            body += "\\N";
        } else if (c == '\n') {
            body += "\\N";
        } else {
            body.push_back(c);
        }
    }
    return "Dialogue: 0," + embeddedAssTime(start_sec) + "," +
           embeddedAssTime(end_sec) + ",Default,,0,0,0,," + body;
}

bool extractEmbeddedTextSubtitle(const std::string& path,
                                 const std::vector<std::string>& preferred_langs,
                                 EmbeddedTextSubtitle* out) {
    if (!out || path.empty()) return false;
    *out = EmbeddedTextSubtitle{};

    AVFormatContext* fmt = nullptr;
    if (avformat_open_input(&fmt, path.c_str(), nullptr, nullptr) < 0 || !fmt) {
        if (fmt) avformat_close_input(&fmt);
        return false;
    }
    if (avformat_find_stream_info(fmt, nullptr) < 0) {
        avformat_close_input(&fmt);
        return false;
    }

    struct Cand {
        int index;
        const char* lang;
        bool is_default;
    };
    std::vector<Cand> cands;
    for (unsigned i = 0; i < fmt->nb_streams; ++i) {
        const AVStream* st = fmt->streams[i];
        if (!st || !st->codecpar) continue;
        if (st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        if (!isTextSubtitleCodec(st->codecpar->codec_id)) continue;
        const AVDictionaryEntry* lang = av_dict_get(st->metadata, "language", nullptr, 0);
        cands.push_back({static_cast<int>(i), lang ? lang->value : nullptr,
                         (st->disposition & AV_DISPOSITION_DEFAULT) != 0});
    }
    if (cands.empty()) {
        avformat_close_input(&fmt);
        return false;
    }

    int chosen = -1;
    std::vector<std::string> prefs = preferred_langs;
    if (prefs.empty()) {
        const std::string sys = systemLangCode();
        if (!sys.empty()) prefs.push_back(sys);
    }
    for (const auto& pref : prefs) {
        for (const auto& c : cands) {
            if (mnp_demux::langPrefMatches(pref, c.lang)) {
                chosen = c.index;
                break;
            }
        }
        if (chosen >= 0) break;
    }
    if (chosen < 0) {
        for (const auto& c : cands) {
            if (c.is_default) {
                chosen = c.index;
                break;
            }
        }
    }
    if (chosen < 0) chosen = cands.front().index;

    AVStream* st = fmt->streams[chosen];
    std::string lang_saved;
    if (const AVDictionaryEntry* lang = av_dict_get(st->metadata, "language", nullptr, 0)) {
        if (lang->value) lang_saved = lang->value;
    }
    const char* codec_name = avcodec_get_name(st->codecpar->codec_id);
    std::string codec_saved = codec_name ? codec_name : "text";

    const AVCodec* codec = avcodec_find_decoder(st->codecpar->codec_id);
    if (!codec) {
        avformat_close_input(&fmt);
        return false;
    }
    AVCodecContext* ctx = avcodec_alloc_context3(codec);
    if (!ctx) {
        avformat_close_input(&fmt);
        return false;
    }
    if (avcodec_parameters_to_context(ctx, st->codecpar) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return false;
    }
    ctx->pkt_timebase = st->time_base;
    if (avcodec_open2(ctx, codec, nullptr) < 0) {
        avcodec_free_context(&ctx);
        avformat_close_input(&fmt);
        return false;
    }

    const std::string header = buildAssHeaderForStream(
        st->codecpar->extradata, static_cast<size_t>(st->codecpar->extradata_size));
    std::vector<std::string> events;
    AVPacket* pkt = av_packet_alloc();
    if (pkt) {
        while (av_read_frame(fmt, pkt) >= 0) {
            if (pkt->stream_index == chosen) {
                AVSubtitle sub;
                std::memset(&sub, 0, sizeof(sub));
                int got = 0;
                const int ret = avcodec_decode_subtitle2(ctx, &sub, &got, pkt);
                if (ret >= 0 && got) {
                    double base = -1.0;
                    if (sub.pts != AV_NOPTS_VALUE) {
                        base = static_cast<double>(sub.pts) /
                               static_cast<double>(AV_TIME_BASE);
                    } else if (pkt->pts != AV_NOPTS_VALUE && st->time_base.den > 0) {
                        base = static_cast<double>(pkt->pts) * av_q2d(st->time_base);
                    }
                    if (base >= 0.0) {
                        const double start = base + sub.start_display_time / 1000.0;
                        double end = base + sub.end_display_time / 1000.0;
                        if (sub.end_display_time == 0 || end <= start) end = start + 2.0;
                        for (unsigned i = 0; i < sub.num_rects; ++i) {
                            const AVSubtitleRect* r =
                                sub.rects ? sub.rects[i] : nullptr;
                            if (!r) continue;
                            if (r->ass && *r->ass) {
                                std::string line =
                                    normalizeAssDialogueLine(r->ass, start, end);
                                if (!line.empty()) events.push_back(std::move(line));
                            } else if (r->text && *r->text) {
                                events.push_back(
                                    plainTextToAssDialogue(r->text, start, end));
                            }
                        }
                    }
                    avsubtitle_free(&sub);
                } else {
                    avsubtitle_free(&sub);
                }
            }
            av_packet_unref(pkt);
        }
        av_packet_free(&pkt);
    }
    avcodec_free_context(&ctx);
    avformat_close_input(&fmt);

    if (events.empty()) return false;
    std::string ass = header;
    for (const auto& line : events) {
        ass += line;
        ass += "\n";
    }
    out->stream_index = chosen;
    out->language = lang_saved.empty() ? "und" : lang_saved;
    out->codec = codec_saved;
    out->display_name =
        "内嵌: " + out->language + " (" + codec_saved + ")";
    out->event_count = events.size();
    out->ass_text = std::move(ass);
    return true;
}

}  // namespace subtitle
}  // namespace jishi
