#include "subtitle_renderer.h"
#include "render/subtitle_color.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "util/utf8_file.h"
#include "util/thread_factory.h"
#include "render/render_backend.h"  // "哪个后端在合成"的唯一判据
#include "pipeline/startup_probe.h"  // 【启动分段计时】字体栈初始化细分
#include <iostream>
#include <fstream>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <chrono>
#include <limits>
#ifdef _WIN32
#include <windows.h>
#else
#include <iconv.h>
#endif
#include "core/config/config.h"  // 样式覆盖 config 兜底
#include "core/embedded_font.h"  // 图标字形兜底字体（构建期内嵌，不读外部 .ttf）

extern "C" {
    #include <SDL2/SDL.h>
}

namespace {

// OSD 图标（▶ ▮ ×）此前在 Windows 上由 DirectWrite 回退到 Segoe UI Symbol，
// 字形与 Linux 的 DejaVu Serif 不同（▮ 更矮更宽，观感偏大）。这里把 DejaVu Serif
// 在构建期编进二进制、经 libass 内存字体注入，两平台共用同一套字形。
//
// 字体来源优先级：
//   1) 用户显式覆盖：MNP_OSD_ICON_FONT 指到一个 .ttf 才读盘（仅此一处允许外部文件）；
//   2) 构建期内嵌字节（默认，唯一需要保证的路径）。
// 已删除 exe 同目录 fonts/、源码树 assets/、系统 dejavu 目录这些"按相对路径找"的
// 候选——那些会让"删掉字体文件后的行为"取决于环境，无法作为兜底判据。
std::vector<char> loadOsdFontBytes(std::string* source) {
    if (const char* env = mnp_env("MNP_OSD_ICON_FONT")) {
        std::ifstream f = jishi::util::openIfstreamUtf8(env, std::ios::binary | std::ios::ate);
        if (f.good() && f.tellg() > 0) {
            const std::streamsize size = f.tellg();
            std::vector<char> data(static_cast<size_t>(size));
            f.seekg(0);
            if (f.read(data.data(), size)) {
                *source = env;
                return data;
            }
        }
    }
    const unsigned char* bytes = jishi::font::embeddedFontData();
    const std::size_t size = jishi::font::embeddedFontSize();
    if (bytes && size > 0) {
        *source = "embedded";
        return std::vector<char>(bytes, bytes + size);
    }
    source->clear();
    return {};
}

}  // namespace

namespace jishi { namespace render {

SubtitleRenderer::SubtitleRenderer() {
    // 初始化所有指针为 nullptr
    osd_bitmap_data_ = nullptr;
    osd_bitmap_back_ = nullptr;
    osd_bitmap_capacity_ = 0;
    subtitle_texture_ = nullptr;
    osd_texture_ = nullptr;
    play_texture_ = nullptr;
    pause_texture_ = nullptr;
    mute_texture_ = nullptr;
    time_texture_ = nullptr;
    sdl_renderer_ = nullptr;
    ass_library_ = nullptr;
    ass_renderer_ = nullptr;
    subtitle_track_ = nullptr;
    osd_track_ = nullptr;
    
    // 初始化数组
    for (int i = 0; i < MAX_VOLUME_LEVELS; i++) {
        volume_textures_[i] = nullptr;
    }
}

SubtitleRenderer::~SubtitleRenderer() {
    // 异步预初始化可能还在跑：std::async 的 future 析构会等待，
    // 但必须先显式等，避免 cleanup() 先释放它正在用的 libass 对象。
    if (pre_init_future_.valid()) pre_init_future_.wait();
    cleanup();
}

bool SubtitleRenderer::init(int width, int height) {
    // 懒加载：仅记录尺寸。libass/FreeType 初始化与 OSD 预渲染
    // （含 fontconfig 字体匹配，冷启耗时大头）延迟到首次真正需要时执行，
    // 使 load() 路径不再阻塞，解码管线可更早启动（冷启到首帧受益）。
    video_width_ = width;
    video_height_ = height;
    initialized_ = false;
    return true;
}

// 懒加载：幂等的重初始化（load() 不再调用，首帧/首次用字幕时才跑）
bool SubtitleRenderer::ensureInitialized() {
    if (pre_init_future_.valid()) {
        return pre_init_future_.get();   // 等异步预初始化（只取一次）
    }
    return doEnsureInitialized();
}

void SubtitleRenderer::preInitAsync() {
    if (initialized_ || pre_init_future_.valid()) return;
    pre_init_future_ = util::ThreadFactory::createAsync(
        [this] { return doEnsureInitialized(); });
}

bool SubtitleRenderer::doEnsureInitialized() {
    if (initialized_) {
        return ass_renderer_ != nullptr;
    }
    // 【启动分段计时】字体栈初始化细分（一次性）
    mnpStartupProbeTick("ass_init_enter");
    
    // 初始化 libass 库
    ass_library_ = ass_library_init();
    if (!ass_library_) {
        MNP_LOGE_ERR("Subtitle", "ass.library_init_failed");
        return false;
    }
    
    // 设置消息回调（可选）
    ass_set_message_cb(ass_library_, [](int level, const char* fmt, va_list args, void* data) {
        // 可以在此处理 libass 日志
    }, nullptr);
    
    // OSD 图标字体：内嵌的 DejaVu Serif 注入 libass 后，图标行用 {\fnDejaVu Serif}，
    // 不再依赖平台字体回退（Windows 的 Segoe UI Symbol 字形与 Linux 不一致）。
    // 系统字体仍在字幕/普通文本上优先——只有图标行显式点名这个字族。
    std::string osd_font_source;
    std::vector<char> osd_font_data = loadOsdFontBytes(&osd_font_source);
    if (!osd_font_data.empty()) {
        ass_add_font(ass_library_, "DejaVuSerif.ttf", osd_font_data.data(),
                     static_cast<int>(osd_font_data.size()));
        MNP_LOGD_STREAM_OUT("Subtitle", "OSD icon font: " << osd_font_source
                            << " (" << osd_font_data.size() << " bytes)");
    } else {
        MNP_LOGW_ERR("Subtitle", "osd.font_missing reason=not_embedded action=system_font_fallback");
    }
    
    // 初始化渲染器
    ass_renderer_ = ass_renderer_init(ass_library_);
    if (!ass_renderer_) {
        MNP_LOGE_ERR("Subtitle", "ass.renderer_init_failed");
        return false;
    }
    
    // 配置渲染器
    applySubtitleFrame();   /* 字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */
    ass_set_margins(ass_renderer_, 0, 0, 0, 0);
    ass_set_use_margins(ass_renderer_, 0);
    
    // 【修复暂停字幕变亮】禁用 libass 缓存，防止重复渲染导致颜色累积
    ass_set_cache_limits(ass_renderer_, 0, 0);
    
    // 启用字体回退（依赖 Fontconfig）
    ass_set_fonts(ass_renderer_, nullptr, "Sans", 1, nullptr, 1);
    // 字号缩放不再走 libass 渲染器级 ass_set_font_scale（默认 1.0）：
    // 统一由 applyStyleOverrides 按 subtitle.font_scale 改字号。
    
    // 创建字幕轨道（初始为空，由 loadSubtitleFile 创建）
    subtitle_track_ = nullptr;
    
    // 创建 OSD 轨道
    // 【根因修复】OSD track 改由**解析器**创建（MPV 同款做法）。
    // 实证（tests/test_libass_min.cpp 8 变体矩阵）：vcpkg/MSVC 构建的
    // libass 0.17.5 对 `ass_new_track()` 裸 track + `ass_alloc_style/event`
    // 的组合，`ass_render_frame` 恒返回**空 image 链表**（7 个用法变体
    // 全 NULL，且 fontselect 正常、事件时间窗口正确）；而 `ass_read_memory`
    // 解析出的 track + **编程更新事件**正常产出（唯一成功变体 H）。
    // 差异特征：解析 track 的 track_type=1、style_format/event_format 就位；
    // 裸 track 均为 0/NULL。Linux 的 libass 无此限制，故 WSL 下从未暴露。
    // 模板即两个 OSD 样式的合法 ASS 文档（ScaleX/Y=100 为 ASS 百分比语义）。
    static const char kOsdTrackAss[] =
        "[Script Info]\n"
        "ScriptType: v4.00+\n"
        "PlayResX: 640\n"
        "PlayResY: 360\n"
        "WrapStyle: 0\n"
        "\n"
        "[V4+ Styles]\n"
        "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, MarginL, MarginR, MarginV, Encoding\n"
        "Style: OSD_Center,SimSun,28,&H00FFFFFF,&H00FFFFFF,&H80000000,&H00000000,0,0,0,0,100,100,0,0,1,0,0,2,0,0,15,1\n"
        "Style: OSD_Corner,SimSun,28,&H00FFFFFF,&H00FFFFFF,&H80000000,&H00000000,0,0,0,0,100,100,0,0,1,0,0,1,30,0,30,1\n"
        "\n"
        "[Input] \n"
        "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text\n";
    osd_track_ = ass_read_memory(ass_library_, const_cast<char*>(kOsdTrackAss),
                                 (int)sizeof(kOsdTrackAss) - 1, nullptr);
    if (!osd_track_) {
        MNP_LOGE_ERR("Subtitle", "osd.track_parse_failed");
    }
    
    // 这里曾有 FT_Init_FreeType + 一张硬编码字体路径候选表（含遗留
    // /usr/share/fonts/deepin/…）+ FT_New_Face/FT_Set_Char_Size，加载出 ft_face_。
    // 全仓**没有任何绘制调用点用它**：OSD 与字幕文字实际都走 libass
    // （renderTextToTexture → ass_render_frame → libass 自己的 fontconfig/FreeType
    // 字体提供者）。它唯一的可观测效果是在冷启动关键路径上白付一次 FT 库初始化
    // 与一串 open() 尝试，所以整块删除（给了成对 A/B 的实测毫秒数）。

    MNP_LOGD_OUT("Subtitle", "libass initialized successfully (lazy)");
    mnpStartupProbeTick("ass_lib_done");   // libass/字体栈 vs 静态层预渲染的分界

    // 【动静分离架构】初始化后立即预渲染静态层
    if (osd_track_ && ass_renderer_) {
        preRenderOsdTextures();
    }
    mnpStartupProbeTick("ass_init_done");   // 【启动分段计时】含 FT face 加载 + 静态层预渲染

    initialized_ = true;
    return true;
}

// ===================================================================
// 内置 SRT → ASS 转换器
// 根因：早期捆绑的预编译 libass（0.17.3）未编译 SubRip 解析器（归档缺
// subrip.o），任何 .srt 经 ass_read_memory 均解析失败（既有 bug，
// 外挂 SRT 字幕一直不可用）。SRT 格式简单，自行解析转成最小 ASS
// 后交由 libass 渲染，彻底绕开缺失的解析器。
// ===================================================================
namespace {

static bool isValidUtf8(const std::string& s) {
    size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = (unsigned char)s[i];
        size_t n = 0;
        if (c < 0x80) n = 1;
        else if ((c & 0xE0) == 0xC0) n = 2;
        else if ((c & 0xF0) == 0xE0) n = 3;
        else if ((c & 0xF8) == 0xF0) n = 4;
        else return false;
        if (i + n > s.size()) return false;
        for (size_t k = 1; k < n; ++k) {
            if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        }
        i += n;
    }
    return true;
}

static void appendUtf8(std::string& out, unsigned cp);
static std::string utf16ToUtf8(const std::string& raw, bool little_endian) {
    std::string out;
    out.reserve(raw.size());
    const size_t n = raw.size() / 2;
    for (size_t i = 0; i < n; ++i) {
        const unsigned char b0 = (unsigned char)raw[i * 2];
        const unsigned char b1 = (unsigned char)raw[i * 2 + 1];
        unsigned u = little_endian ? (unsigned)b0 | ((unsigned)b1 << 8)
                                   : ((unsigned)b0 << 8) | (unsigned)b1;
        if (u >= 0xD800 && u <= 0xDBFF) {
            if (i + 1 < n) {
                const unsigned char c0 = (unsigned char)raw[(i + 1) * 2];
                const unsigned char c1 = (unsigned char)raw[(i + 1) * 2 + 1];
                const unsigned lo = little_endian ? (unsigned)c0 | ((unsigned)c1 << 8)
                                                  : ((unsigned)c0 << 8) | (unsigned)c1;
                if (lo >= 0xDC00 && lo <= 0xDFFF) {
                    u = 0x10000 + ((u - 0xD800) << 10) + (lo - 0xDC00);
                    ++i;
                } else {
                    u = 0xFFFD;
                }
            } else {
                u = 0xFFFD;
            }
        } else if (u >= 0xDC00 && u <= 0xDFFF) {
            u = 0xFFFD;
        }
        appendUtf8(out, u);
    }
    return out;
}

// 外挂字幕统一转成 UTF-8：识别 UTF-8/UTF-16 BOM；无 BOM 的非 UTF-8 字节按
// 系统 ANSI 代码页（Windows CP_ACP / Linux GB18030）转码，失败时原样尝试。
static std::string normalizeSubtitleEncoding(const std::string& raw) {
    if (raw.size() >= 3 &&
        (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
        (unsigned char)raw[2] == 0xBF) {
        return raw.substr(3);
    }
    if (raw.size() >= 2 && (unsigned char)raw[0] == 0xFF && (unsigned char)raw[1] == 0xFE) {
        return utf16ToUtf8(raw.substr(2), true);
    }
    if (raw.size() >= 2 && (unsigned char)raw[0] == 0xFE && (unsigned char)raw[1] == 0xFF) {
        return utf16ToUtf8(raw.substr(2), false);
    }
    if (isValidUtf8(raw)) return raw;
#ifdef _WIN32
    const int wn = MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), nullptr, 0);
    if (wn <= 0) return raw;
    std::wstring wide((size_t)wn, L'\0');
    if (MultiByteToWideChar(CP_ACP, 0, raw.data(), (int)raw.size(), &wide[0], wn) <= 0) {
        return raw;
    }
    const int un = WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, nullptr, 0, nullptr, nullptr);
    if (un <= 0) return raw;
    std::string out((size_t)un, '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, wide.data(), wn, &out[0], un, nullptr, nullptr) <= 0) {
        return raw;
    }
    return out;
#else
    iconv_t cd = iconv_open("UTF-8", "GB18030");
    if (cd == (iconv_t)-1) return raw;
    std::string out(raw.size() * 4 + 16, '\0');
    char* in = const_cast<char*>(raw.data());
    size_t inleft = raw.size();
    char* outp = &out[0];
    size_t outleft = out.size();
    const size_t rc = iconv(cd, &in, &inleft, &outp, &outleft);
    iconv_close(cd);
    if (rc == (size_t)-1) return raw;
    out.resize(out.size() - outleft);
    return out;
#endif
}

// 去除/映射 SRT 文本里的 HTML 标签，保留普通文本里的“< >”字符。
static void appendAssLiteral(std::string& out, const std::string& text) {
    for (char ch : text) {
        if (ch == '{' || ch == '}') {
            out += '\\';
        }
        out += ch;
    }
}

static void appendUtf8(std::string& out, unsigned cp) {
    if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        out += "\xEF\xBF\xBD";
        return;
    }
    if (cp < 0x80) {
        out += (char)cp;
    } else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

static bool decodeHtmlEntity(const std::string& s, size_t amp, size_t* consumed,
                             std::string* out) {
    const size_t semi = s.find(';', amp + 1);
    if (semi == std::string::npos || semi - amp > 12) return false;
    const std::string body = s.substr(amp + 1, semi - amp - 1);
    if (body.empty()) return false;
    std::string decoded;
    if (body == "amp") decoded = "&";
    else if (body == "lt") decoded = "<";
    else if (body == "gt") decoded = ">";
    else if (body == "quot") decoded = "\"";
    else if (body == "apos") decoded = "'";
    else if (body == "nbsp") decoded = " ";
    else if (body[0] == '#') {
        bool hex = body.size() > 2 && (body[1] == 'x' || body[1] == 'X');
        const size_t pos = hex ? 2 : 1;
        if (pos >= body.size()) return false;
        unsigned long cp = 0;
        for (size_t i = pos; i < body.size(); ++i) {
            const unsigned char c = (unsigned char)body[i];
            unsigned d;
            if (c >= '0' && c <= '9') d = c - '0';
            else if (hex && c >= 'a' && c <= 'f') d = 10 + (c - 'a');
            else if (hex && c >= 'A' && c <= 'F') d = 10 + (c - 'A');
            else return false;
            cp = cp * (hex ? 16u : 10u) + d;
            if (cp > 0x10FFFF) cp = 0x110000;
        }
        appendUtf8(decoded, (unsigned)cp);
    } else {
        return false;
    }
    appendAssLiteral(*out, decoded);
    *consumed = semi - amp + 1;
    return true;
}

static std::string lowerAscii(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

// 解析 <font color="..."> 属性值（#RRGGBB、#RGB 或常见命名颜色）为 RGB。
static bool parseFontColorValue(const std::string& raw_val, int* r, int* g, int* b) {
    const std::string val = lowerAscii(raw_val);
    if (val.empty()) return false;
    auto hexv = [](char h) -> int {
        if (h >= '0' && h <= '9') return h - '0';
        if (h >= 'a' && h <= 'f') return 10 + (h - 'a');
        return -1;
    };
    if (val[0] == '#') {
        if (val.size() == 7) {
            int v[6];
            for (int k = 0; k < 6; ++k) {
                v[k] = hexv(val[k + 1]);
                if (v[k] < 0) return false;
            }
            *r = v[0] * 16 + v[1];
            *g = v[2] * 16 + v[3];
            *b = v[4] * 16 + v[5];
            return true;
        }
        if (val.size() == 4) {
            int v[3];
            for (int k = 0; k < 3; ++k) {
                v[k] = hexv(val[k + 1]);
                if (v[k] < 0) return false;
            }
            *r = v[0] * 17;
            *g = v[1] * 17;
            *b = v[2] * 17;
            return true;
        }
        return false;
    }
    struct Named { const char* name; int r, g, b; };
    static const Named kNamed[] = {
        {"red", 255, 0, 0},       {"blue", 0, 0, 255},       {"green", 0, 128, 0},
        {"lime", 0, 255, 0},      {"yellow", 255, 255, 0},   {"white", 255, 255, 255},
        {"black", 0, 0, 0},       {"cyan", 0, 255, 255},     {"aqua", 0, 255, 255},
        {"magenta", 255, 0, 255}, {"fuchsia", 255, 0, 255},  {"orange", 255, 165, 0},
        {"purple", 128, 0, 128},  {"gray", 128, 128, 128},   {"grey", 128, 128, 128},
        {"silver", 192, 192, 192},{"maroon", 128, 0, 0},     {"navy", 0, 0, 128},
        {"teal", 0, 128, 128},    {"olive", 128, 128, 0},    {"brown", 165, 42, 42},
        {"pink", 255, 192, 203},
    };
    for (const auto& n : kNamed) {
        if (val == n.name) {
            *r = n.r; *g = n.g; *b = n.b;
            return true;
        }
    }
    return false;
}

// 从 <font ...> 标签内容里提取 color= 属性值（支持单双引号或无引号；不匹配 bgcolor 等子串）。
static std::string extractFontColorAttr(const std::string& tag) {
    const std::string lt = lowerAscii(tag);
    size_t cp = lt.find("color");
    while (cp != std::string::npos) {
        const bool boundary_ok = (cp > 0 &&
                                  (std::isspace((unsigned char)lt[cp - 1]) || lt[cp - 1] == '/'));
        if (boundary_ok) {
            size_t q = cp + 5;
            while (q < tag.size() && std::isspace((unsigned char)tag[q])) ++q;
            if (q < tag.size() && tag[q] == '=') {
                ++q;
                while (q < tag.size() && std::isspace((unsigned char)tag[q])) ++q;
                if (q >= tag.size()) return std::string();
                if (tag[q] == '"' || tag[q] == '\'') {
                    const char quote = tag[q++];
                    const size_t end = tag.find(quote, q);
                    if (end == std::string::npos) return tag.substr(q);
                    return tag.substr(q, end - q);
                }
                size_t end = q;
                while (end < tag.size() &&
                       !std::isspace((unsigned char)tag[end]) && tag[end] != '>') {
                    ++end;
                }
                return tag.substr(q, end - q);
            }
        }
        cp = lt.find("color", cp + 5);
    }
    return std::string();
}

static std::string sanitizeSrtText(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 16);
    size_t i = 0;
    while (i < in.size()) {
        const char c = in[i];
        if (c == '<') {
            const size_t gt = in.find('>', i + 1);
            // 标签名必须紧跟 '<'（可选 '/'），像 "a < b > c" 这种比较符是正文。
            if (gt != std::string::npos && i + 1 < in.size() &&
                (std::isalpha((unsigned char)in[i + 1]) || in[i + 1] == '/')) {
                const std::string tag = in.substr(i + 1, gt - i - 1);
                size_t p = 0;
                bool closing = false;
                if (p < tag.size() && tag[p] == '/') { closing = true; ++p; }
                const size_t ns = p;
                while (p < tag.size() && std::isalpha((unsigned char)tag[p])) ++p;
                const std::string name = lowerAscii(tag.substr(ns, p - ns));
                if (!name.empty() &&
                    (p == tag.size() || std::isspace((unsigned char)tag[p]) || tag[p] == '/')) {
                    if (name == "b" || name == "i" || name == "u") {
                        out += "{\\";
                        out += name;
                        out += closing ? "0}" : "1}";
                    } else if (name == "br") {
                        out += "\\N";
                    } else if (name == "font") {
                        if (closing) {
                            // 只复位主色到样式默认（{\c}），不连带清掉 <i>/<b> 等其他样式。
                            out += "{\\c}";
                        } else {
                            int r = 0, g = 0, b = 0;
                            const std::string col_val = extractFontColorAttr(tag);
                            if (parseFontColorValue(col_val, &r, &g, &b)) {
                                char buf[32];
                                // ASS &HBBGGRR&
                                snprintf(buf, sizeof(buf), "{\\c&H%02X%02X%02X&}", b, g, r);
                                out += buf;
                            }
                        }
                    }
                    // 其它成对/未知 HTML 标签只去掉标签本身，保留后面的正文。
                    i = gt + 1;
                    continue;
                }
            }
            out += '<';
            ++i;
            continue;
        }
        if (c == '&') {
            size_t consumed = 0;
            if (decodeHtmlEntity(in, i, &consumed, &out)) {
                i += consumed;
                continue;
            }
        }
        if (c == '{' || c == '}') {
            out += '\\';
        }
        out += c;
        ++i;
    }
    return out;
}

// 去掉行首 BOM 与首尾空白
std::string trimLine(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) {
        ++a;
    }
    // UTF-8 BOM
    if (a + 2 < s.size() &&
        (unsigned char)s[a] == 0xEF && (unsigned char)s[a + 1] == 0xBB &&
        (unsigned char)s[a + 2] == 0xBF) {
        a += 3;
    }
    size_t b = s.size();
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) {
        --b;
    }
    return s.substr(a, b - a);
}

static bool parseSrtDigits(const std::string& s, size_t& pos, size_t min_digits,
                           size_t max_digits, long long* out) {
    const size_t start = pos;
    long long v = 0;
    while (pos < s.size() && std::isdigit((unsigned char)s[pos]) &&
           pos - start < max_digits) {
        v = v * 10 + (s[pos] - '0');
        ++pos;
    }
    const size_t n = pos - start;
    if (n < min_digits || n > max_digits) return false;
    *out = v;
    return true;
}

// 严格解析 SRT 时间码 HH:MM:SS,mmm（或 .mmm）→ 毫秒；失败返回 false。
static bool srtTimeToMs(const std::string& raw, long long* out_ms) {
    const std::string t = trimLine(raw);
    if (t.empty() || !std::isdigit((unsigned char)t[0])) return false;
    size_t p = 0;
    long long h = 0, m = 0, s = 0, ms = 0;
    if (!parseSrtDigits(t, p, 1, 6, &h)) return false;
    if (p >= t.size() || t[p++] != ':') return false;
    if (!parseSrtDigits(t, p, 2, 2, &m)) return false;
    if (p >= t.size() || t[p++] != ':') return false;
    if (!parseSrtDigits(t, p, 2, 2, &s)) return false;
    if (p >= t.size() || (t[p] != ',' && t[p] != '.')) return false;
    ++p;
    const size_t ms_start = p;
    if (!parseSrtDigits(t, p, 1, 3, &ms)) return false;
    const size_t ms_len = p - ms_start;
    if (ms_len == 1) ms *= 100;       // ,5  -> 500ms
    else if (ms_len == 2) ms *= 10;   // ,50 -> 500ms
    if (p != t.size()) return false;
    if (m < 0 || m >= 60 || s < 0 || s >= 60 || ms < 0 || ms >= 1000) return false;
    *out_ms = ((h * 60 + m) * 60 + s) * 1000 + ms;
    return true;
}

static std::string assTimeFromMs(long long total_ms) {
    if (total_ms < 0) total_ms = 0;
    const long long cs = total_ms / 10;
    const long long h = cs / 360000;
    const long long m = (cs / 6000) % 60;
    const long long s = (cs / 100) % 60;
    const long long c = cs % 100;
    char buf[40];
    snprintf(buf, sizeof(buf), "%lld:%02lld:%02lld.%02lld", h, m, s, c);
    return buf;
}

// 判断是否是 SRT 时间码行（含 "-->"）
bool isSrtTimeLine(const std::string& line) {
    return line.find("-->") != std::string::npos;
}

std::string srtToAss(const std::string& srt_input) {
    const std::string srt = normalizeSubtitleEncoding(srt_input);
    std::istringstream ss(srt);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }

    std::string events;
    size_t i = 0;
    int converted = 0;
    int skipped = 0;
    while (i < lines.size()) {
        std::string l = trimLine(lines[i]);
        // 跳过序号行与空行，找时间码行
        if (l.empty() || !isSrtTimeLine(l)) {
            ++i;
            continue;
        }
        // 解析 "start --> end"
        size_t arrow = l.find("-->");
        std::string start = trimLine(l.substr(0, arrow));
        std::string end = trimLine(l.substr(arrow + 3));
        // 时间码后可能跟显示坐标/设置，严格时间部分只取箭头后的第一个空白前 token
        const size_t end_sp = end.find_first_of(" \t");
        if (end_sp != std::string::npos) end = end.substr(0, end_sp);
        ++i;
        // 收集文本行（直到空行或下一条时间码）
        std::vector<std::string> text_lines;
        while (i < lines.size()) {
            std::string t = trimLine(lines[i]);
            if (t.empty() || isSrtTimeLine(t)) {
                break;
            }
            text_lines.push_back(t);
            ++i;
        }
        if (text_lines.empty()) {
            continue;
        }
        long long start_ms = 0, end_ms = 0;
        if (!srtTimeToMs(start, &start_ms) || !srtTimeToMs(end, &end_ms) ||
            end_ms < start_ms) {
            ++skipped;
            continue;
        }
        // 合并多行文本：ASS 用 \N 表示换行
        std::string text;
        for (size_t k = 0; k < text_lines.size(); ++k) {
            if (k > 0) {
                text += "\\N";
            }
            text += sanitizeSrtText(text_lines[k]);
        }
        events += "Dialogue: 0," + assTimeFromMs(start_ms) + "," + assTimeFromMs(end_ms) +
                  ",Default,,0,0,0,," + text + "\n";
        ++converted;
    }

    if (skipped > 0) {
        MNP_LOGD_OUT("Subtitle", "srt.cue_skipped invalid=%d converted=%d", skipped,
                     converted);
    }
    if (converted == 0) {
        return "";
    }
    // 最小 ASS 骨架（PlayRes 由渲染器帧尺寸覆盖前给 384x288 默认）
    std::string ass;
    ass += "[Script Info]\n";
    ass += "ScriptType: v4.00+\n";
    ass += "PlayResX: 384\n";
    ass += "PlayResY: 288\n";
    ass += "WrapStyle: 0\n";
    ass += "ScaledBorderAndShadow: yes\n\n";
    ass += "[V4+ Styles]\n";
    ass += "Format: Name, Fontname, Fontsize, PrimaryColour, SecondaryColour, "
           "OutlineColour, BackColour, Bold, Italic, Underline, StrikeOut, ScaleX, "
           "ScaleY, Spacing, Angle, BorderStyle, Outline, Shadow, Alignment, "
           "MarginL, MarginR, MarginV, Encoding\n";
    ass += "Style: Default,Sans,20,&H00FFFFFF,&H000000FF,&H00000000,&H00000000,"
           "0,0,0,0,100,100,0,0,1,2,1,2,10,10,10,1\n\n";
    // 事件段：ASS 的段名必须是 [Events]；旧写法 [Input] 不被 libass 识别，
    // 转换结果会解析出 0 条事件（SRT 字幕因此完全不显示）。
    // 段名拆成两段字面量：check_logs.py 会把以 [Tag] 开头的字面量当日志前缀
    // 校验，整串写会被误判成未知子系统标签（编译期会拼回同一字符串）。
    ass += "[" "Events]\n";
    ass += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
           "Effect, Text\n";
    ass += events;
    return ass;
}

// ---------------------------------------------------------------------------
// 字幕样式覆盖（颜色解析见 render/subtitle_color.h）
// ---------------------------------------------------------------------------

}  // namespace

// 公开入口：headless 单测直接驱动；内部即匿名命名空间内的纯转换实现。
std::string srtToAssText(const std::string& srt) {
    return srtToAss(srt);
}

// ---------------------------------------------------------------------------
// WebVTT → SRT 文本转换（纯函数）：加载路径把 VTT 归一成 SRT 后复用 srtToAss。
// 处理：WEBVTT 头、NOTE/STYLE/REGION 块（到空行结束）整块跳过、cue-id 行丢弃、
// 时间码行 MM:SS.mmm 短格式补小时段并把毫秒分隔归一成逗号（SRT 口径）、
// cue settings（align/line/position/size）丢弃；文本行交给 srtToAss 的
// sanitizeSrtText（剥 <c>/<v> 等内联标签、<b>/<i>/<u> 转 ASS 标记）。
// ---------------------------------------------------------------------------
namespace {

bool isVttBlockKeyword(const std::string& line) {
    // 整词匹配：关键字后必须是空白或行尾，正文行 "NOTES..." 不得被当成注释块。
    auto startsWord = [&](const char* kw) {
        const size_t n = std::strlen(kw);
        if (line.compare(0, n, kw) != 0) return false;
        return line.size() == n || line[n] == ' ' || line[n] == '\t' ||
               line[n] == '\r';
    };
    return startsWord("NOTE") || startsWord("STYLE") || startsWord("REGION");
}

// VTT 时间码 HH:MM:SS.mmm 或 MM:SS.mmm → 毫秒；失败返回 false。
bool vttTimeToMs(const std::string& raw, long long* out_ms) {
    std::vector<std::string> parts;
    std::string cur;
    for (char c : raw) {
        if (c == ':' || c == '.') {
            parts.push_back(cur);
            cur.clear();
        } else if (c >= '0' && c <= '9') {
            cur += c;
        } else {
            return false;
        }
    }
    parts.push_back(cur);
    if (parts.size() < 3 || parts.size() > 4) return false;
    long long vals[4] = {0, 0, 0, 0};
    int n = (int)parts.size();
    for (int i = 0; i < n; ++i) {
        if (parts[i].empty() || parts[i].size() > 3) return false;
        for (char c : parts[i]) vals[i] = vals[i] * 10 + (c - '0');
    }
    long long h = 0, m = 0, s = 0, ms = 0;
    if (n == 4) {
        h = vals[0];
        m = vals[1];
        s = vals[2];
        ms = vals[3];
    } else {
        m = vals[0];
        s = vals[1];
        ms = vals[2];
    }
    if (m >= 60 || s >= 60 || ms >= 1000) return false;
    *out_ms = ((h * 60 + m) * 60 + s) * 1000 + ms;
    return true;
}

std::string vttMsToSrtTime(long long total_ms) {
    char buf[32];
    const long long h = total_ms / 3600000;
    const long long m = (total_ms / 60000) % 60;
    const long long s = (total_ms / 1000) % 60;
    const long long ms = total_ms % 1000;
    std::snprintf(buf, sizeof(buf), "%02lld:%02lld:%02lld,%03lld", h, m, s, ms);
    return buf;
}

}  // namespace

std::string vttToSrtText(const std::string& vtt) {
    std::istringstream ss(vtt);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }

    std::string out;
    size_t i = 0;
    // WEBVTT 头行（允许 "WEBVTT - 标题"）
    while (i < lines.size()) {
        std::string l = trimLine(lines[i]);
        if (l.empty()) { ++i; continue; }
        if (l.rfind("WEBVTT", 0) == 0) { ++i; break; }
        break;  // 无头行也宽容处理（从当前位置继续）
    }
    int cue_no = 0;
    while (i < lines.size()) {
        std::string l = trimLine(lines[i]);
        if (l.empty()) { ++i; continue; }
        if (isVttBlockKeyword(l)) {
            // 块内到空行为止（含其后所有行）
            ++i;
            while (i < lines.size() && !trimLine(lines[i]).empty()) ++i;
            continue;
        }
        // cue：可选 id 行（下一行是时间码才认），然后时间码行
        std::string timing = l;
        if (timing.find("-->") == std::string::npos) {
            if (i + 1 >= lines.size()) break;
            timing = trimLine(lines[i + 1]);
            if (timing.find("-->") == std::string::npos) {
                // 既非时间码也非块关键字 ⇒ 无法理解的行，跳过
                ++i;
                continue;
            }
            ++i;
        }
        // 时间码行：start --> end[ settings]（settings 与 SRT 一样丢弃）
        const size_t arrow = timing.find("-->");
        if (arrow == std::string::npos) { ++i; continue; }
        std::string end_part = trimLine(timing.substr(arrow + 3));
        const size_t end_sp = end_part.find_first_of(" \t");
        if (end_sp != std::string::npos) end_part = end_part.substr(0, end_sp);
        long long start_ms = 0, end_ms = 0;
        if (!vttTimeToMs(trimLine(timing.substr(0, arrow)), &start_ms) ||
            !vttTimeToMs(end_part, &end_ms) || end_ms < start_ms) {
            ++i;
            continue;
        }
        ++i;
        std::string text;
        while (i < lines.size()) {
            std::string t = trimLine(lines[i]);
            if (t.empty() || isVttBlockKeyword(t) ||
                t.find("-->") != std::string::npos) {
                break;
            }
            if (!text.empty()) text += "\n";
            text += t;
            ++i;
        }
        if (text.empty()) continue;
        ++cue_no;
        out += std::to_string(cue_no) + "\n" + vttMsToSrtTime(start_ms) + " --> " +
               vttMsToSrtTime(end_ms) + "\n" + text + "\n\n";
    }
    return out;
}

// MicroDVD（.sub，`{起始帧}{结束帧}文本`）→ SRT 文本。
// 帧号按 fps 换算毫秒；`|` 转换行；`{Y:b|i|u}` 开、`{y:b|i|u}` 关映射为
// <b>/<i>/<u>（交给 srtToAssText 的统一清洗），其余 {..} 指令丢弃。
std::string microdvdToSrtText(const std::string& text, double fps) {
    if (!(fps > 0.0) || !std::isfinite(fps) || fps > 240.0) fps = 25.0;
    auto frameToMs = [fps](long long frame) -> long long {
        if (frame < 0) frame = 0;
        return static_cast<long long>(std::llround(frame * 1000.0 / fps));
    };
    struct Cue {
        long long start = 0;
        long long end = 0;
        std::string body;
    };
    std::vector<Cue> cues;
    std::istringstream ss(text);
    std::string line;
    while (std::getline(ss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t b = line.find_first_not_of(" \t");
        if (b == std::string::npos) continue;
        if (line[b] != '{') continue;
        const size_t e1 = line.find('}', b + 1);
        if (e1 == std::string::npos || e1 == b + 1) continue;
        const std::string sf = line.substr(b + 1, e1 - (b + 1));
        bool digits = true;
        for (char c : sf) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { digits = false; break; }
        }
        if (!digits) continue;
        if (e1 + 1 >= line.size() || line[e1 + 1] != '{') continue;
        const size_t e2 = line.find('}', e1 + 2);
        if (e2 == std::string::npos) continue;
        const std::string ef = line.substr(e1 + 2, e2 - (e1 + 2));
        bool end_digits = true;
        for (char c : ef) {
            if (!std::isdigit(static_cast<unsigned char>(c))) { end_digits = false; break; }
        }
        if (!ef.empty() && !end_digits) continue;
        const long long f1 = std::strtoll(sf.c_str(), nullptr, 10);
        const long long f2 = ef.empty()
                                 ? (f1 + static_cast<long long>(std::lround(fps * 2.0)))
                                 : std::strtoll(ef.c_str(), nullptr, 10);
        const long long start_ms = frameToMs(f1);
        long long end_ms = frameToMs(f2);
        if (end_ms <= start_ms) end_ms = start_ms + 1000;

        std::string styled;
        bool b_on = false, i_on = false, u_on = false;
        const std::string raw = line.substr(e2 + 1);
        for (size_t i = 0; i < raw.size();) {
            if (raw[i] == '{') {
                const size_t close = raw.find('}', i + 1);
                if (close != std::string::npos) {
                    const std::string tag = raw.substr(i + 1, close - i - 1);
                    if (tag.size() >= 3 && (tag[0] == 'Y' || tag[0] == 'y') &&
                        tag[1] == ':') {
                        const bool on = (tag[0] == 'Y');
                        const char ch = static_cast<char>(
                            std::tolower(static_cast<unsigned char>(tag[2])));
                        if (ch == 'b' || ch == 'i' || ch == 'u') {
                            bool& flag = (ch == 'b') ? b_on
                                                      : (ch == 'i') ? i_on : u_on;
                            if (flag != on) {
                                flag = on;
                                if (on) styled += std::string("<") + ch + ">";
                                else styled += std::string("</") + ch + ">";
                            }
                        }
                    }
                    i = close + 1;
                    continue;
                }
            }
            styled.push_back(raw[i]);
            ++i;
        }
        if (u_on) styled += "</u>";
        if (i_on) styled += "</i>";
        if (b_on) styled += "</b>";

        std::string body;
        std::string seg;
        for (char c : styled) {
            if (c == '|') {
                const std::string t = trimLine(seg);
                if (!t.empty()) body += (body.empty() ? "" : "\n") + t;
                seg.clear();
            } else {
                seg.push_back(c);
            }
        }
        const std::string tail = trimLine(seg);
        if (!tail.empty()) body += (body.empty() ? "" : "\n") + tail;
        if (body.empty()) continue;
        cues.push_back({start_ms, end_ms, std::move(body)});
    }
    if (cues.empty()) return std::string();
    std::string srt;
    srt.reserve(cues.size() * 64);
    for (size_t i = 0; i < cues.size(); ++i) {
        srt += std::to_string(i + 1) + "\n" + vttMsToSrtTime(cues[i].start) + " --> " +
               vttMsToSrtTime(cues[i].end) + "\n" + cues[i].body + "\n\n";
    }
    return srt;
}

// 字幕样式覆盖（成员；env 优先，config 兜底——对齐 频谱接线模式）
void SubtitleRenderer::applyStyleOverrides(ASS_Track* track) {
    if (!track || track->n_styles <= 0) return;

    auto envOrCfgStr = [](const char* env, const char* key) {
        const char* e = mnp_env(env);
        if (e && *e) return std::string(e);
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded()) {
            std::string s = cfg.getString(key, "");
            if (!s.empty()) return s;
        }
        return std::string();
    };

    std::string font = envOrCfgStr("MNP_SUB_FONT", "subtitle.font");
    std::string color = envOrCfgStr("MNP_SUB_COLOR", "subtitle.color");
    // 【字幕缩放收敛】规范键 = subtitle.font_scale（字号级，与 mpv 的字号倍率 /
    // VLC 的 --sub-text-scale 同语义：只放大文字，不连带缩放版式边距）。
    // 旧的 subtitle_scale 曾走 libass 渲染器级 ass_set_font_scale（会把边距/描边
    // 一起缩放，mpv 文档对该做法明确警告“可能破坏 ASS 排版”）——现降级为兼容
    // 别名：仅当规范键缺省时生效，命中打弃用警告；两键不再相乘。
    const char* fs_env = mnp_env("MNP_SUB_FONTSCALE");
    double font_scale = 0.0;
    bool legacy_alias = false;
    if (fs_env && *fs_env) {
        font_scale = atof(fs_env);
    } else {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded()) {
            const double canonical = cfg.getDouble("subtitle.font_scale", 0.0);
            const double legacy = cfg.getDouble("subtitle_scale", 0.0);
            if (canonical > 0.0) {
                font_scale = canonical;
                if (legacy > 0.0) {
                    static bool warned_both = false;
                    if (!warned_both) {
                        warned_both = true;
                        MNP_LOGW_ERR("Subtitle", "config.subtitle_scale_deprecated "
                                     "precedence=subtitle.font_scale multiply=no");
                    }
                }
            } else if (legacy > 0.0) {
                font_scale = legacy;
                legacy_alias = true;
                static bool warned_alias = false;
                if (!warned_alias) {
                    warned_alias = true;
                    MNP_LOGW_ERR("Subtitle", "config.subtitle_scale_deprecated "
                                 "canonical=subtitle.font_scale alias=kept");
                }
            }
        }
    }
    if (font_scale > 0.0 && legacy_alias) {
        // 别名沿用历史范围 0.5~3.0（规范键是 0.1~5.0），避免旧配置行为突变
        if (font_scale < 0.5) {
            MNP_LOGW_ERR("Subtitle", "config.font_scale_clamped value=%f bound=0.5",
                         font_scale);
            font_scale = 0.5;
        } else if (font_scale > 3.0) {
            MNP_LOGW_ERR("Subtitle", "config.font_scale_clamped value=%f bound=3.0",
                         font_scale);
            font_scale = 3.0;
        }
    }
    if (font_scale > 0.0 && (font_scale < 0.1 || font_scale > 5.0)) {
        MNP_LOGW_ERR("Subtitle", "config.font_scale_out_of_range value=%f range=0.1,5.0 action=ignored",
                     font_scale);
        font_scale = 0.0;
    }
    const char* ol_env = mnp_env("MNP_SUB_OUTLINE");
    double outline = 0.0;
    bool has_outline = false;
    if (ol_env && *ol_env) {
        outline = atof(ol_env);
        has_outline = true;
    } else {
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded() && cfg.getDouble("subtitle.outline", -1.0) >= 0.0) {
            outline = cfg.getDouble("subtitle.outline", 2.0);
            has_outline = true;
        }
    }
    if (has_outline) {
        if (!std::isfinite(outline)) {
            MNP_LOGW_ERR("Subtitle", "style.outline_invalid action=reset value=nan");
            outline = 0.0;
        } else if (outline < 0.0 || outline > 10.0) {
            const double clamped = outline < 0.0 ? 0.0 : 10.0;
            MNP_LOGW_ERR("Subtitle", "style.outline_clamped value=%f bound=0,10", outline);
            outline = clamped;
        }
    }

    // 运行时覆盖（IPC/命令总线）优先于 env/config；已在 setRuntimeStyle 校验过范围。
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (!runtime_style_.font.empty()) font = runtime_style_.font;
        if (!runtime_style_.color.empty()) color = runtime_style_.color;
        if (runtime_style_.font_scale > 0.0) font_scale = runtime_style_.font_scale;
        if (runtime_style_.outline >= 0.0) {
            outline = runtime_style_.outline;
            has_outline = true;
        }
    }

    uint32_t color_ass = 0;
    const bool has_font = !font.empty();
    const bool has_color = !color.empty() && parseSubtitleColor(color, color_ass);
    if (color.empty() == false && !has_color) {
        MNP_LOGW_ERR("Subtitle", "invalid subtitle.color '%s' (want RRGGBB or &HAABBGGRR) "
                     "action=ignored", color.c_str());
    }
    if (!has_font && !has_color && font_scale <= 0.0 && !has_outline) {
        return;  // 无任何覆盖项，零开销
    }

    int changed = 0;
    for (int i = 0; i < track->n_styles; i++) {
        ASS_Style* st = &track->styles[i];
        if (has_font && st->FontName) {
            free(st->FontName);
            st->FontName = strdup(font.c_str());
        }
        if (font_scale > 0.0) {
            st->FontSize *= font_scale;
        }
        if (has_color) {
            st->PrimaryColour = color_ass;
        }
        if (has_outline) {
            st->Outline = outline;
            st->BorderStyle = 1;  // 描边+阴影模式（覆盖观感一致）
        }
        changed++;
    }
    // 多段拼接聚合成一行单次输出（AGENTS 规则 6）。
    char line[512];
    int n = snprintf(line, sizeof(line), "style overrides applied to %d styles", changed);
    if (has_font && n > 0 && n < (int)sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, " font=%s", font.c_str());
    if (font_scale > 0.0 && n > 0 && n < (int)sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, " scale=%f", font_scale);
    if (has_color && n > 0 && n < (int)sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, " color=&%08X", color_ass);
    if (has_outline && n > 0 && n < (int)sizeof(line))
        n += snprintf(line + n, sizeof(line) - (size_t)n, " outline=%f", outline);
    if (n > 0) MNP_LOGI_ERR("Subtitle", "%s", line);
}

// 运行时样式覆盖：值非法直接拒绝（保持旧样式不变）；空串/"reset" 清除该项覆盖。
bool SubtitleRenderer::setRuntimeStyle(const std::string& key,
                                       const std::string& value) {
    const std::string v = (value == "reset") ? std::string() : value;
    bool changed = false;
    size_t active_index = 0;
    bool has_active = false;
    bool was_visible = true;

    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (key == "font") {
            if (v.size() > 256) return false;
            if (runtime_style_.font != v) {
                runtime_style_.font = v;
                changed = true;
            }
        } else if (key == "color") {
            if (!v.empty()) {
                uint32_t c = 0;
                if (!parseSubtitleColor(v, c)) return false;
            }
            if (runtime_style_.color != v) {
                runtime_style_.color = v;
                changed = true;
            }
        } else if (key == "font_scale" || key == "outline") {
            double d = -1.0;
            if (!v.empty()) {
                char* end = nullptr;
                d = std::strtod(v.c_str(), &end);
                if (end == v.c_str() || *end != '\0' || !std::isfinite(d)) return false;
                if (key == "font_scale" && (d < 0.1 || d > 5.0)) return false;
                if (key == "outline" && (d < 0.0 || d > 10.0)) return false;
            }
            double& field = (key == "font_scale") ? runtime_style_.font_scale
                                                  : runtime_style_.outline;
            if (field != d) {
                field = d;
                changed = true;
            }
        } else {
            return false;
        }
        if (changed && subtitle_active_valid_) {
            active_index = subtitle_active_;
            was_visible = subtitles_visible_;
            has_active = true;
        }
    }

    // 锁外重建激活轨道：避免对已乘过 font_scale 的旧样式二次累乘，
    // 同时复用 activateSubtitleFile 的读盘/转码/请求代号作废机制。
    if (has_active) {
        activateSubtitleFile(active_index);
        if (!was_visible) setSubtitlesVisible(false);
    }
    return true;
}

// 激活指定索引的外挂字幕（重建 ASS 轨道）
// 字幕内容 → ASS 候选列表（锁外；纯转换，不碰 libass/sub_mu_）。
// 文件加载与内存加载（内嵌文本字幕）共用同一套格式判定与回退顺序。
std::vector<std::string> SubtitleRenderer::buildSubtitleCandidates(
    const std::string& content) const {
    // 纯文本 SRT 转换先在锁外做；ASS/SSA 按行首 [Script Info] 节名识别。
    // 不能用正文子串（如 Dialogue: / [Events]）判 ASS：SRT 台词正文完全可能
    // 含这些词，一旦误判跳过 SRT 转换，无 SubRip 解析器的 libass 会整份拒收。
    bool looks_ass = false;
    {
        std::istringstream ss(content);
        std::string line;
        while (std::getline(ss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            const size_t b = line.find_first_not_of(" \t");
            if (b == std::string::npos) continue;
            static const char kScriptInfoTag[] = "[Script Info]";
            if (line.compare(b, sizeof(kScriptInfoTag) - 1, kScriptInfoTag) == 0 &&
                line.find_first_not_of(" \t", b + sizeof(kScriptInfoTag) - 1) ==
                    std::string::npos) {
                looks_ass = true;
                break;
            }
        }
    }
    // MicroDVD（.sub）：首个非空行须形如 `{帧号}{帧号或空}`；二进制 VobSub
    // （MPEG-PS）不会命中，仍按原路径尝试文本解析（失败由调用方兜底）。
    bool looks_microdvd = false;
    {
        std::istringstream ss(content);
        std::string l;
        while (std::getline(ss, l)) {
            if (!l.empty() && l.back() == '\r') l.pop_back();
            const size_t b = l.find_first_not_of(" \t");
            if (b == std::string::npos) continue;
            if (l[b] == '{') {
                const size_t e1 = l.find('}', b + 1);
                if (e1 != std::string::npos && e1 > b + 1) {
                    bool ok = true;
                    for (size_t i = b + 1; i < e1; ++i) {
                        if (!std::isdigit((unsigned char)l[i])) { ok = false; break; }
                    }
                    looks_microdvd = ok;
                }
            }
            break;
        }
    }
    std::string converted;
    if (content.rfind("WEBVTT", 0) == 0) {
        // WebVTT：先归一成 SRT 再走同一条 srtToAss 转换（内联标签由其清洗）
        converted = srtToAssText(vttToSrtText(content));
    } else if (looks_microdvd) {
        // 帧率优先级：配置 subtitle.fps（>0）> 视频帧率（pipeline 注入）> 25fps
        double fps = video_fps_;
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded()) {
            const double cf = cfg.getDouble("subtitle.fps", 0.0);
            if (cf > 0.0 && cf <= 240.0) fps = cf;
        }
        const std::string srt = microdvdToSrtText(content, fps);
        if (!srt.empty()) converted = srtToAssText(srt);
    } else if (!looks_ass) {
        converted = srtToAssText(content);
    }
    if (!converted.empty()) {
        MNP_LOGD_STREAM_OUT("Subtitle", "SRT detected, converted to ASS ("
                  << converted.size() << " bytes)");
    }
    // 候选列表全部在锁外构造（零拷贝移入）：绝不在 sub_mu_ 内做 SRT↔ASS 转换
    // 或大字符串复制，否则 32MB 上限的字幕会把每帧 render() 拖住。
    // 首选解析失败或产出 0 条事件且仍有下一候选时，依次回退。
    std::vector<std::string> candidates;
    candidates.reserve(2);
    if (!converted.empty()) {
        candidates.push_back(std::move(converted));  // SRT 转换结果优先
        candidates.push_back(content);               // 原始文本兜底
    } else if (looks_ass) {
        // 行首 [Script Info] 可能是 SRT 台词正文（误判 ASS）：原生解析失败/空轨时
        // 回退到锁外预先算好的 SRT 转换文本。
        std::string fallback_srt = srtToAssText(content);
        candidates.push_back(content);
        if (!fallback_srt.empty()) candidates.push_back(std::move(fallback_srt));
    } else {
        candidates.push_back(content);
    }
    return candidates;
}

// 解析候选为 libass 轨道（调用方须持 sub_mu_ 且已 ensureInitialized）。
ASS_Track* SubtitleRenderer::parseAssCandidatesLocked(
    const std::vector<std::string>& candidates) const {
    for (size_t ci = 0; ci < candidates.size(); ++ci) {
        ASS_Track* t = ass_read_memory(ass_library_,
                                       const_cast<char*>(candidates[ci].c_str()),
                                       candidates[ci].size(), "UTF-8");
        if (!t) continue;
        if (t->n_events == 0 && ci + 1 < candidates.size()) {
            ass_free_track(t);
            continue;
        }
        return t;
    }
    return nullptr;
}

// 从内存文本加载字幕（内嵌文本字幕合成 ASS 后走同一解析/渲染路径）。
bool SubtitleRenderer::loadSubtitleMemory(const std::string& content,
                                          const std::string& display_name) {
    if (content.empty()) return false;
    if (!ensureInitialized()) return false;
    uint64_t gen = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        gen = ++subtitle_request_gen_;
    }
    const std::vector<std::string> candidates = buildSubtitleCandidates(content);
    size_t kept_events = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (gen != subtitle_request_gen_) return false;
        ASS_Track* new_track = parseAssCandidatesLocked(candidates);
        if (!new_track) {
            MNP_LOGE_ERR("Subtitle", "subtitle.memory_parse_failed");
            return false;
        }
        applyStyleOverrides(new_track);
        if (subtitle_track_) {
            ass_free_track(subtitle_track_);
        }
        subtitle_track_ = new_track;
        // 不属于 subtitle_files_ 外挂注册表：active index 由 AsyncPipeline 统一
        // 轨道表（内嵌文本虚拟轨）给出，这里只保留显示名与轨道本体。
        subtitle_active_valid_ = false;
        subtitle_active_name_ = display_name;
        subtitles_visible_ = true;
        kept_events = static_cast<size_t>(subtitle_track_->n_events);
    }
    MNP_LOGI_OUT("Subtitle", "subtitle.memory_loaded events=%zu name=%s",
                 kept_events, display_name.c_str());
    return true;
}

bool SubtitleRenderer::activateSubtitleFile(size_t index) {
    std::string filepath;
    uint64_t gen = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (index >= subtitle_files_.size()) {
            return false;
        }
        if (!ensureInitialized()) {
            return false;
        }
        filepath = subtitle_files_[index];
        gen = ++subtitle_request_gen_;
    }

    // 读盘、编码归一化与 SRT→ASS 文本转换都在锁外完成：它们可能耗时较长，
    // 不能占着 sub_mu_ 拖住每帧都要进 render() 的渲染线程。
    constexpr std::streamoff kMaxSubtitleBytes = 32LL * 1024 * 1024;
    std::ifstream file = jishi::util::openIfstreamUtf8(filepath, std::ios::binary);
    if (!file.is_open()) {
        MNP_LOGE_ERR("Subtitle", "subtitle.file_open_failed path=%s", filepath.c_str());
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff subtitle_size = file.tellg();
    if (subtitle_size > kMaxSubtitleBytes) {
        MNP_LOGW_ERR("Subtitle", "subtitle.file_too_large max_bytes=33554432 path=%s action=ignored",
                     filepath.c_str());
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string content = normalizeSubtitleEncoding(buffer.str());
    file.close();

    if (content.empty()) {
        MNP_LOGW_ERR("Subtitle", "subtitle.file_empty path=%s", filepath.c_str());
        return false;
    }

    const std::vector<std::string> candidates = buildSubtitleCandidates(content);

    // 重新上锁检查请求代号：clearSubtitles/disableSubtitle/cleanup 或更新的
    // 激活请求（含并发快速切轨）一旦覆盖本次请求，丢弃解析结果，保留当前状态。
    ASS_Track* new_track = nullptr;
    size_t kept_events = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (gen != subtitle_request_gen_) {
            MNP_LOGD_OUT("Subtitle", "subtitle.load_superseded index=%zu path=%s",
                         index, filepath.c_str());
            return false;
        }
        if (index >= subtitle_files_.size() || subtitle_files_[index] != filepath) {
            return false;
        }

        // libass 轨道解析与替换受 sub_mu_ 保护；候选字符串已就绪，锁内只解析/安装。
        new_track = parseAssCandidatesLocked(candidates);
        if (!new_track) {
            MNP_LOGE_ERR("Subtitle", "subtitle.parse_failed");
            return false;
        }

        // 样式覆盖（config/env）：SRT 转换轨道与原生 ASS/SSA 轨道统一走此路径
        applyStyleOverrides(new_track);

        if (subtitle_track_) {
            ass_free_track(subtitle_track_);
        }
        subtitle_track_ = new_track;
        subtitle_active_ = index;
        subtitle_active_valid_ = true;
        subtitles_visible_ = true;
        // 显示名： basename（无目录）
        const size_t slash = filepath.find_last_of("/\\");
        subtitle_active_name_ = (slash == std::string::npos) ? filepath
                                                             : filepath.substr(slash + 1);
        kept_events = (size_t)subtitle_track_->n_events;
    }
    MNP_LOGI_OUT("Subtitle", "subtitle.track_loaded events=%zu path=%s",
                 kept_events, filepath.c_str());
    return true;
}

bool SubtitleRenderer::addSubtitleFile(const std::string& filepath) {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    // 去重（同路径不重复注册）
    for (const auto& p : subtitle_files_) {
        if (p == filepath) {
            return true;
        }
    }
    subtitle_files_.push_back(filepath);
    MNP_LOGD_STREAM_OUT("Subtitle", "Registered subtitle: " << filepath
              << " (" << subtitle_files_.size() << " total)");
    return true;
}

bool SubtitleRenderer::loadSubtitleFile(const std::string& filepath) {
    addSubtitleFile(filepath);
    // 激活指定路径对应的那条：addSubtitleFile 对已注册路径去重不追加，
    // 此时表尾是别的字幕——必须按路径回查真实索引（旧实现恒取 size()-1，
    // 重载已注册路径会错激活表尾的另一条字幕）。
    size_t index = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        index = subtitle_files_.size();
        for (size_t i = 0; i < subtitle_files_.size(); ++i) {
            if (subtitle_files_[i] == filepath) {
                index = i;
                break;
            }
        }
        if (index >= subtitle_files_.size()) {
            return false;
        }
    }
    // 不持外层锁调用：读盘/转码在 activateSubtitleFile 内锁外完成，
    // 只有最终构造并替换轨道时才短暂持有 sub_mu_。
    return activateSubtitleFile(index);
}

bool SubtitleRenderer::activateSubtitleIndex(int index) {
    if (index < 0) {
        disableSubtitle();
        return true;
    }
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (static_cast<size_t>(index) >= subtitle_files_.size()) {
            return false;
        }
    }
    return activateSubtitleFile(static_cast<size_t>(index));
}

// 循环切换外挂字幕（T 键）
void SubtitleRenderer::nextSubtitleTrack() {
    size_t next = 0;
    size_t total = 0;
    {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        if (subtitle_files_.empty()) {
            MNP_LOGI_OUT("Subtitle", "no external subtitle to switch");
            return;
        }
        if (subtitle_files_.size() == 1) {
            MNP_LOGI_OUT("Subtitle", "only one subtitle, nothing to switch");
            return;
        }
        // 未激活（菜单选过"关闭"）时从第一条开始；否则循环
        next = subtitle_active_valid_
                   ? (subtitle_active_ + 1) % subtitle_files_.size()
                   : 0;
        total = subtitle_files_.size();
    }
    if (activateSubtitleFile(next)) {
        const std::string name = currentSubtitleName();
        MNP_LOGI_OUT("Subtitle", "switched to subtitle %zu/%zu: %s",
                     next + 1, total, name.c_str());
    }
}

// 控制条：菜单项显示名（basename）
std::string SubtitleRenderer::subtitleFileName(size_t index) const {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    if (index >= subtitle_files_.size()) return std::string();
    const std::string p = subtitle_files_[index];
    const size_t slash = p.find_last_of("/\\");
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}

// 换源：清空外部字幕注册表与当前轨（同管线二次 load）
void SubtitleRenderer::clearSubtitles() {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    ++subtitle_request_gen_;   // 作废所有仍在锁外读盘/转码中的激活请求
    if (subtitle_track_) {
        ass_free_track(subtitle_track_);
        subtitle_track_ = nullptr;
    }
    subtitle_files_.clear();
    subtitle_active_ = 0;
    subtitle_active_valid_ = false;
    subtitle_active_name_.clear();
    current_ass_images_ = nullptr;
    if (subtitle_texture_) {
        SDL_DestroyTexture(subtitle_texture_);
        subtitle_texture_ = nullptr;
    }
}

// 控制条：关闭字幕（保留注册表，随时可在菜单里重新选）
void SubtitleRenderer::disableSubtitle() {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    ++subtitle_request_gen_;   // 关闭字幕优先于仍在途的加载请求
    if (subtitle_track_) {
        ass_free_track(subtitle_track_);
        subtitle_track_ = nullptr;
    }
    subtitle_active_valid_ = false;
    subtitle_active_name_.clear();
    current_ass_images_ = nullptr;
    if (subtitle_texture_) {
        SDL_DestroyTexture(subtitle_texture_);
        subtitle_texture_ = nullptr;
    }
    MNP_LOGD_OUT("Subtitle", "subtitle disabled");
}

void SubtitleRenderer::setVideoSize(int width, int height) {
    video_width_ = width;
    video_height_ = height;

    if (ass_renderer_) {
        ass_set_frame_size(ass_renderer_, width, height);
    }
    // 窗口尺寸变了 ⇒ OSD 位图宽度/状态栏字号都跟着变，必须重合成，
    // 否则旧尺寸的位图会被拉伸到新窗口上（最大化后 OSD 文字发糊/变形）。
    osd_dirty_ = true;
}

// 字幕要的是**视频尺寸**，而上面那个字段实际是"窗口尺寸"（OSD 的
// frame==PlayRes 那版修复依赖它）。实测证据：libass 给 pos=(213,324)（在它自己的
// 640x360 帧里=底部居中），而 GL 算出 NDC=(-0.778,+0.339)——y 是正的，画在**上半屏**，
// 因为除数用的是解码帧的 1920x1080。两个数不同源，字幕就整体朝左上缩 3 倍。
void SubtitleRenderer::setSubtitleFrameSize(int width, int height) {
    if (width <= 0 || height <= 0) return;
    if (sub_frame_w_ == width && sub_frame_h_ == height) return;
    sub_frame_w_ = width;
    sub_frame_h_ = height;
    // 这一行会在开播早期打印，那时 init() 还没把窗口尺寸写进 video_width_，
    // 所以**不要**在这里顺手打印 OSD 用的是多大——那个数当时刻的是默认值，
    // 读到日志的人会以为字幕与 OSD 同源（正是这次要消除的误解）。
    MNP_LOGD_OUT("Subtitle", "字幕坐标系=%dx%d", sub_frame_w_, sub_frame_h_);
    if (ass_renderer_) applySubtitleFrame();
}

void SubtitleRenderer::applySubtitleFrame() {
    if (!ass_renderer_) return;
    ass_set_frame_size(ass_renderer_,
                       sub_frame_w_ > 0 ? sub_frame_w_ : video_width_,
                       sub_frame_h_ > 0 ? sub_frame_h_ : video_height_);
}


}}
