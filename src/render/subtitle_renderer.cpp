#include "subtitle_renderer.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "render/render_backend.h"  // 【R-P3】"哪个后端在合成"的唯一判据
#include "pipeline/startup_probe.h"  // 【启动分段计时】字体栈初始化细分
#include <iostream>
#include <fstream>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <chrono>
#include "core/config/config.h"  // 【P3.2】样式覆盖 config 兜底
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
        std::ifstream f(env, std::ios::binary | std::ios::ate);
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

// 判断文本是否全为 ASCII（不含中文/图标等非 ASCII 码点）。
bool isAsciiOnly(const std::string& text) {
    for (unsigned char c : text) {
        if (c >= 0x80) return false;
    }
    return true;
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
    // 【G⑧】异步预初始化可能还在跑：std::async 的 future 析构会等待，
    // 但必须先显式等，避免 cleanup() 先释放它正在用的 libass 对象。
    if (pre_init_future_.valid()) pre_init_future_.wait();
    cleanup();
}

bool SubtitleRenderer::init(int width, int height) {
    // 【蓝图 1.5】懒加载：仅记录尺寸。libass/FreeType 初始化与 OSD 预渲染
    // （含 fontconfig 字体匹配，冷启耗时大头）延迟到首次真正需要时执行，
    // 使 load() 路径不再阻塞，解码管线可更早启动（冷启到首帧受益）。
    video_width_ = width;
    video_height_ = height;
    initialized_ = false;
    return true;
}

// 【蓝图 1.5】懒加载：幂等的重初始化（load() 不再调用，首帧/首次用字幕时才跑）
bool SubtitleRenderer::ensureInitialized() {
    if (pre_init_future_.valid()) {
        return pre_init_future_.get();   // 【G⑧】等异步预初始化（只取一次）
    }
    return doEnsureInitialized();
}

void SubtitleRenderer::preInitAsync() {
    if (initialized_ || pre_init_future_.valid()) return;
    pre_init_future_ = std::async(std::launch::async,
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
        std::cerr << "[Subtitle] Failed to initialize ASS library" << "\n";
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
        std::cerr << "[Subtitle] OSD icon font missing (build did not embed it);"
                     " icon glyphs fall back to system font" << "\n";
    }
    
    // 初始化渲染器
    ass_renderer_ = ass_renderer_init(ass_library_);
    if (!ass_renderer_) {
        std::cerr << "[Subtitle] Failed to initialize ASS renderer" << "\n";
        return false;
    }
    
    // 配置渲染器
    applySubtitleFrame();   /* 【#59】字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */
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
    // 【根因修复 2026-10-18】OSD track 改由**解析器**创建（MPV 同款做法）。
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
        std::cerr << "[Subtitle] OSD track: ass_read_memory failed" << "\n";
    }
    
    // 【W-⑤】这里曾有 FT_Init_FreeType + 一张硬编码字体路径候选表（含遗留
    // /usr/share/fonts/deepin/…）+ FT_New_Face/FT_Set_Char_Size，加载出 ft_face_。
    // 全仓**没有任何绘制调用点用它**：OSD 与字幕文字实际都走 libass
    // （renderTextToTexture → ass_render_frame → libass 自己的 fontconfig/FreeType
    // 字体提供者）。它唯一的可观测效果是在冷启动关键路径上白付一次 FT 库初始化
    // 与一串 open() 尝试，所以整块删除（修改103 给了成对 A/B 的实测毫秒数）。

    MNP_LOGD_OUT("Subtitle", "libass initialized successfully (lazy)");
    mnpStartupProbeTick("ass_lib_done");   // 【G⑧】libass/字体栈 vs 静态层预渲染的分界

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

// 去除 SRT 文本里的 HTML 标签（<i>/<b>/<font ...> 等），保留纯文本
std::string stripSrtTags(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    bool in_tag = false;
    for (char c : in) {
        if (c == '<') {
            in_tag = true;
        } else if (c == '>') {
            in_tag = false;
        } else if (!in_tag) {
            out += c;
        }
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

// "00:00:01,000" → ASS 的 "0:00:01.00"（厘秒）
std::string srtTimeToAss(const std::string& t) {
    int h = 0, m = 0, s = 0, ms = 0;
    if (sscanf(t.c_str(), "%d:%d:%d,%d", &h, &m, &s, &ms) >= 3 ||
        sscanf(t.c_str(), "%d:%d:%d.%d", &h, &m, &s, &ms) >= 3) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%d:%02d:%02d.%02d", h, m, s, ms / 10);
        return buf;
    }
    return "0:00:00.00";
}

// 判断是否是 SRT 时间码行（含 "-->"）
bool isSrtTimeLine(const std::string& line) {
    return line.find("-->") != std::string::npos;
}

std::string srtToAss(const std::string& srt) {
    std::istringstream ss(srt);
    std::string line;
    std::vector<std::string> lines;
    while (std::getline(ss, line)) {
        lines.push_back(line);
    }

    std::string events;
    size_t i = 0;
    int converted = 0;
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
        // 合并多行文本：ASS 用 \N 表示换行
        std::string text;
        for (size_t k = 0; k < text_lines.size(); ++k) {
            if (k > 0) {
                text += "\\N";
            }
            text += stripSrtTags(text_lines[k]);
        }
        events += "Dialogue: 0," + srtTimeToAss(start) + "," + srtTimeToAss(end) +
                  ",Default,,0,0,0,," + text + "\n";
        ++converted;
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
    // 事件段
    ass += "[Input] \n";
    ass += "Format: Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, "
           "Effect, Text\n";
    ass += events;
    return ass;
}

// ---------------------------------------------------------------------------
// 【P3.2】字幕样式覆盖
// ---------------------------------------------------------------------------
// 解析颜色："RRGGBB" → ASS &H00BBGGRR；"&HAABBGGRR" 原生透传。失败返回 false
static bool parseSubtitleColor(const std::string& in, uint32_t& out) {
    if (in.empty()) return false;
    if (in[0] == '&' && in.size() >= 8) {  // 原生 ASS 透传（跳过 '&'）
        unsigned v = 0;
        if (sscanf(in.c_str() + 1, "%x", &v) == 1) {
            out = v;
            return true;
        }
        return false;
    }
    if (in.size() != 6) return false;
    unsigned r = 0, g = 0, b = 0;
    if (sscanf(in.c_str(), "%2x%2x%2x", &r, &g, &b) != 3) return false;
    out = 0x00000000u | (b << 16) | (g << 8) | r;  // A=0（不透明）
    return true;
}

}  // namespace

// 【P3.2】字幕样式覆盖（成员；env 优先，config 兜底——对齐 P3.3 频谱接线模式）
void SubtitleRenderer::applyStyleOverrides(ASS_Track* track) {
    if (!track || track->n_styles <= 0) return;

    auto envOrCfgStr = [](const char* env, const char* key) {
        const char* e = getenv(env);
        if (e && *e) return std::string(e);
        auto& cfg = jishi::config::ConfigManager::getInstance();
        if (cfg.isLoaded()) {
            std::string s = cfg.getString(key, "");
            if (!s.empty()) return s;
        }
        return std::string();
    };

    const std::string font = envOrCfgStr("MNP_SUB_FONT", "subtitle.font");
    const std::string color = envOrCfgStr("MNP_SUB_COLOR", "subtitle.color");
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
                        std::cerr << "[Subtitle] subtitle_scale is deprecated; "
                                     "subtitle.font_scale takes precedence and the two no longer multiply"
                                  << "\n";
                    }
                }
            } else if (legacy > 0.0) {
                font_scale = legacy;
                legacy_alias = true;
                static bool warned_alias = false;
                if (!warned_alias) {
                    warned_alias = true;
                    std::cerr << "[Subtitle] subtitle_scale is deprecated; "
                                 "use subtitle.font_scale (alias kept for this session)"
                              << "\n";
                }
            }
        }
    }
    if (font_scale > 0.0 && legacy_alias) {
        // 别名沿用历史范围 0.5~3.0（规范键是 0.1~5.0），避免旧配置行为突变
        if (font_scale < 0.5) {
            std::cerr << "[Subtitle] subtitle_scale " << font_scale
                      << " clamped to 0.5" << "\n";
            font_scale = 0.5;
        } else if (font_scale > 3.0) {
            std::cerr << "[Subtitle] subtitle_scale " << font_scale
                      << " clamped to 3.0" << "\n";
            font_scale = 3.0;
        }
    }
    if (font_scale > 0.0 && (font_scale < 0.1 || font_scale > 5.0)) {
        std::cerr << "[Subtitle] font_scale " << font_scale
                  << " out of range [0.1,5.0], ignored" << "\n";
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

    uint32_t color_ass = 0;
    const bool has_font = !font.empty();
    const bool has_color = !color.empty() && parseSubtitleColor(color, color_ass);
    if (color.empty() == false && !has_color) {
        std::cerr << "[Subtitle] invalid subtitle.color '" << color
                  << "' (want RRGGBB or &HAABBGGRR), ignored" << "\n";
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
        if (has_outline && outline >= 0.0) {
            st->Outline = outline;
            st->BorderStyle = 1;  // 描边+阴影模式（覆盖观感一致）
        }
        changed++;
    }
    std::cout << "[Subtitle] style overrides applied to " << changed
              << " styles";
    if (has_font) std::cout << " font=" << font;
    if (font_scale > 0.0) std::cout << " scale=" << font_scale;
    if (has_color) printf(" color=&%08X", color_ass);
    if (has_outline) std::cout << " outline=" << outline;
    std::cout << "\n";
}

// 【P3.2】激活指定索引的外挂字幕（重建 ASS 轨道）
bool SubtitleRenderer::activateSubtitleFile(size_t index) {
    if (index >= subtitle_files_.size()) {
        return false;
    }
    // 【蓝图 1.5】按需初始化 libass
    if (!ensureInitialized()) {
        return false;
    }

    const std::string& filepath = subtitle_files_[index];

    // 读取字幕文件内容（外挂字幕来自用户路径：限制 32MB 上限，
    // 超大/畸形文件不再整体读进内存把解析拖死）
    constexpr std::streamoff kMaxSubtitleBytes = 32LL * 1024 * 1024;
    std::ifstream file(filepath, std::ios::binary);
    if (!file.is_open()) {
        std::cerr << "[Subtitle] Failed to open subtitle file: " << filepath << "\n";
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff subtitle_size = file.tellg();
    if (subtitle_size > kMaxSubtitleBytes) {
        std::cerr << "[Subtitle] subtitle file too large (>32MB), ignored: "
                  << filepath << "\n";
        return false;
    }
    file.seekg(0, std::ios::beg);
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string content = buffer.str();
    file.close();

    if (content.empty()) {
        std::cerr << "[Subtitle] Empty subtitle file" << "\n";
        return false;
    }

    // 释放旧的字幕轨道（如果存在）
    if (subtitle_track_) {
        ass_free_track(subtitle_track_);
        subtitle_track_ = nullptr;
    }

    // 解析字幕内容（libass 自动检测格式：ASS/SSA；SRT 由内置转换器转 ASS）
    subtitle_track_ = ass_read_memory(ass_library_,
                                  const_cast<char*>(content.c_str()),
                                  content.size(),
                                  "UTF-8");  // 指定编码

    if (!subtitle_track_) {
        // 【P3.2】SRT 回退：捆绑 libass 缺 SubRip 解析器（既有 bug），
        // 自行转成最小 ASS 后重试
        std::string converted = srtToAss(content);
        if (!converted.empty()) {
            MNP_LOGD_STREAM_OUT("Subtitle", "SRT detected, converted to ASS ("
                      << converted.size() << " bytes)");
            subtitle_track_ = ass_read_memory(ass_library_,
                                          const_cast<char*>(converted.c_str()),
                                          converted.size(),
                                          "UTF-8");
        }
    }

    if (!subtitle_track_) {
        std::cerr << "[Subtitle] Failed to parse subtitle file" << "\n";
        return false;
    }

    // 【P3.2】样式覆盖（config/env）：SRT 转换轨道与原生 ASS/SSA 轨道统一走此路径
    applyStyleOverrides(subtitle_track_);

    subtitle_active_ = index;
    subtitle_active_valid_ = true;
    subtitles_visible_ = true;
    // 显示名： basename（无目录）
    size_t slash = filepath.find_last_of("/\\");
    subtitle_active_name_ = (slash == std::string::npos) ? filepath
                                                         : filepath.substr(slash + 1);
    std::cout << "[Subtitle] Loaded " << subtitle_track_->n_events
              << " subtitle events from: " << filepath << "\n";
    return true;
}

bool SubtitleRenderer::addSubtitleFile(const std::string& filepath) {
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
    // 激活刚注册的（即最后一个）
    return activateSubtitleFile(subtitle_files_.size() - 1);
}

// 【P3.2】循环切换外挂字幕（T 键）
void SubtitleRenderer::nextSubtitleTrack() {
    if (subtitle_files_.empty()) {
        std::cout << "[Subtitle] no external subtitle to switch" << "\n";
        return;
    }
    if (subtitle_files_.size() == 1) {
        std::cout << "[Subtitle] only one subtitle, nothing to switch" << "\n";
        return;
    }
    // 【修改339】未激活（菜单选过"关闭"）时从第一条开始；否则循环
    size_t next = subtitle_active_valid_
                      ? (subtitle_active_ + 1) % subtitle_files_.size()
                      : 0;
    if (activateSubtitleFile(next)) {
        std::cout << "[Subtitle] switched to subtitle " << (next + 1) << "/"
                  << subtitle_files_.size() << ": " << subtitle_active_name_ << "\n";
    }
}

// 【修改339】控制条：菜单项显示名（basename）
std::string SubtitleRenderer::subtitleFileName(size_t index) const {
    if (index >= subtitle_files_.size()) return std::string();
    const std::string& p = subtitle_files_[index];
    const size_t slash = p.find_last_of("/\\");
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}

// 【修改343】换源：清空外部字幕注册表与当前轨（同管线二次 load）
void SubtitleRenderer::clearSubtitles() {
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

// 【修改339】控制条：关闭字幕（保留注册表，随时可在菜单里重新选）
void SubtitleRenderer::disableSubtitle() {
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

void SubtitleRenderer::render(double current_time) {
    // 【P3.2】字幕延迟：正延迟=字幕延后显示（渲染时间轴后移）
    double delayed_time = current_time - subtitle_delay_;

    // 【蓝图 1.5】无字幕且无 OSD 活动时完全跳过（libass 保持未初始化）
    bool has_subtitle =
        subtitles_visible_ && (subtitle_track_ && subtitle_track_->n_events > 0);
    bool osd_active = (osd_expire_time_ms_ > 0) || (osd_track_ && osd_track_->n_events > 0);
    if (!has_subtitle && !osd_active) {
        if (subtitle_texture_) {
            SDL_DestroyTexture(subtitle_texture_);
            subtitle_texture_ = nullptr;
        }
        current_ass_images_ = nullptr;  // 清除链表指针
        return;
    }
    
    if (!ensureInitialized()) {
        return;
    }
    
    // 确保 ass 的 frame size 是**字幕坐标系**那一对值（OSD 会临时把它切成状态栏
    // 尺寸，所以每次渲染前都要恢复）
    applySubtitleFrame();   /* 【#59】字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */
    
    // 转换时间为毫秒（【P3.2】字幕轨用延迟后的时间轴；OSD 走实时钟不受影响）
    long long timestamp_ms = static_cast<long long>(delayed_time * 1000);
    
    // 渲染字幕轨道
    if (subtitles_visible_ && subtitle_track_ && subtitle_track_->n_events > 0) {
        int subtitle_changed = 0;
        ASS_Image* subtitle_img_list = ass_render_frame(ass_renderer_, subtitle_track_, timestamp_ms, &subtitle_changed);
        
        // 【OpenGL 支持】保存当前帧的 ASS_Image 链表（不修改 CPU 逻辑）
        current_ass_images_ = subtitle_img_list;
        
        // 【性能优化】如果字幕未变化且已有纹理，跳过渲染（防止暂停时重复渲染导致加黑）
        if (subtitle_changed || !subtitle_texture_) {
            if (subtitle_img_list) {
                processAssImages(subtitle_img_list, subtitle_texture_, subtitle_width_, subtitle_height_);
            } else if (subtitle_texture_) {
                SDL_DestroyTexture(subtitle_texture_);
                subtitle_texture_ = nullptr;
            }
        }
    } else if (subtitle_texture_) {
        SDL_DestroyTexture(subtitle_texture_);
        subtitle_texture_ = nullptr;
        current_ass_images_ = nullptr;  // 清除链表指针
    }
    
    // 【动静分离架构】OSD 静态层已在启动时预渲染，此处无需调用 libass
}

void SubtitleRenderer::processAssImages(ASS_Image* img_list, SDL_Texture*& texture, int& width, int& height, std::vector<uint8_t>* out_pixels) {
    if (!img_list) {
        return;
    }
    // 【复审修复】GPU 路径（GL/D3D11）直接用 ASS_Image 链表绘制，不需要 CPU
    // 合成缓冲；旧实现在 GPU 路径也每帧 memset+逐像素合并 0.4~1.6MB 后丢弃。
    if (!sdl_renderer_ && out_pixels == nullptr) {
        return;
    }
    
    // 计算所有位图的边界框
    int min_x = img_list->dst_x;
    int min_y = img_list->dst_y;
    int max_x = img_list->dst_x + img_list->w;
    int max_y = img_list->dst_y + img_list->h;
    
    for (ASS_Image* img = img_list->next; img; img = img->next) {
        min_x = std::min(min_x, img->dst_x);
        min_y = std::min(min_y, img->dst_y);
        max_x = std::max(max_x, img->dst_x + img->w);
        max_y = std::max(max_y, img->dst_y + img->h);
    }
    
    width = max_x - min_x;
    height = max_y - min_y;
    
    if (width <= 0 || height <= 0) {
        return;
    }
    
    // 【P1.4】BGRA 合成缓冲复用（成员，容量按需增长）：字幕变化帧合成 0 分配
    // memset 清零不可省：合并循环对 alpha==0 跳过写入，重叠位图时后画透明像素
    // 须保留先画值，语义依赖"背景为 0"
    size_t need = static_cast<size_t>(width) * height * 4;
    if (ass_compose_buffer_.size() < need) {
        ass_compose_buffer_.resize(need);
    }
    std::vector<uint8_t>& bgra_buffer = ass_compose_buffer_;
    memset(bgra_buffer.data(), 0, need);
    
    // 合并所有位图到缓冲区（libass 使用 Premultiplied Alpha）
    for (ASS_Image* img = img_list; img; img = img->next) {
        int x = img->dst_x - min_x;
        int y = img->dst_y - min_y;
        
        for (int row = 0; row < img->h; row++) {
            for (int col = 0; col < img->w; col++) {
                unsigned char alpha = img->bitmap[row * img->stride + col];
                if (alpha == 0) continue;
                
                int dst_idx = ((y + row) * width + (x + col)) * 4;
                
                // libass 颜色格式: 0xAABBGGRR (ASS 标准)
                // 但实际上 img->color 是 0xAARRGGBB 格式
                unsigned char r = (img->color >> 24) & 0xFF;  // Red (最高字节)
                unsigned char g = (img->color >> 16) & 0xFF;  // Green
                unsigned char b = (img->color >> 8) & 0xFF;   // Blue
                
                // libass 位图 alpha: 255=不透明, 0=透明
                // 写入 BGRA 格式（SDL 需要）
                bgra_buffer[dst_idx + 0] = b;  // Blue
                bgra_buffer[dst_idx + 1] = g;  // Green
                bgra_buffer[dst_idx + 2] = r;  // Red
                bgra_buffer[dst_idx + 3] = alpha;  // Alpha (使用位图的 alpha，不是颜色的)
            }
        }
    }
    
    // 如果需要保存像素，转换为RGBA并保存
    if (out_pixels != nullptr) {
        out_pixels->resize(width * height * 4);
        for (int i = 0; i < width * height; ++i) {
            int src_idx = i * 4;
            int dst_idx = i * 4;
            (*out_pixels)[dst_idx + 0] = bgra_buffer[src_idx + 2];  // R
            (*out_pixels)[dst_idx + 1] = bgra_buffer[src_idx + 1];  // G
            (*out_pixels)[dst_idx + 2] = bgra_buffer[src_idx + 0];  // B
            (*out_pixels)[dst_idx + 3] = bgra_buffer[src_idx + 3];  // A
        }
    }
    
    // 只有有SDL渲染器时才创建SDL纹理
    if (sdl_renderer_) {
        // 【P1.4】尺寸匹配时复用纹理就地全量更新，避免每变帧销毁/重建 GPU 资源
        // （SDL_UpdateTexture 全量覆盖所有像素，无残影风险；仅尺寸变化才重建）
        Uint32 tex_fmt = 0;
        int tex_access = 0, tex_w = 0, tex_h = 0;
        bool reusable = texture &&
                        SDL_QueryTexture(texture, &tex_fmt, &tex_access, &tex_w, &tex_h) == 0 &&
                        tex_fmt == SDL_PIXELFORMAT_ABGR8888 &&
                        tex_w == width && tex_h == height;
        if (!reusable) {
            if (texture) {
                SDL_DestroyTexture(texture);
                texture = nullptr;
            }
            texture = SDL_CreateTexture(sdl_renderer_,
                                        SDL_PIXELFORMAT_ABGR8888,  // BGRA 格式
                                        SDL_TEXTUREACCESS_STREAMING,
                                        width, height);
            if (!texture) {
                std::cerr << "[Subtitle] Failed to create texture: " << SDL_GetError() << "\n";
                return;
            }
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
        }

        // 更新纹理数据
        SDL_UpdateTexture(texture, nullptr, bgra_buffer.data(), width * 4);
    }
}

void SubtitleRenderer::renderTo(SDL_Renderer* renderer, int video_width, int video_height) {
    if (!renderer) {
        return;
    }
    
    // 【蓝图 1.5】SW 路径的 OSD/字幕纹理来自预渲染，按需初始化
    if (!ensureInitialized()) {
        return;
    }
    
    // 1. 渲染字幕纹理（底部居中）
    if (subtitle_texture_) {
        SDL_Rect dst_rect;
        dst_rect.w = subtitle_width_;
        dst_rect.h = subtitle_height_;
        dst_rect.x = (video_width - subtitle_width_) / 2;  // 水平居中
        dst_rect.y = video_height - subtitle_height_ - 60;  // 垂直底部
        
        SDL_RenderCopy(renderer, subtitle_texture_, nullptr, &dst_rect);
    }
    
    // 2. 【顶部状态栏】渲染固定区域（从底部移到顶部）
    if (osd_expire_time_ms_ > 0) {
        // 检查是否过期
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        long long current_time_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        
        if (current_time_ms <= osd_expire_time_ms_) {
            // 绘制状态栏背景（半透明黑色）
            SDL_Rect bar_rect;
            bar_rect.x = 0;
            bar_rect.y = 0;  // 【修改】从底部移到顶部
            bar_rect.w = video_width;
            bar_rect.h = statusBarHeight();
            
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);  // 半透明黑色
            SDL_RenderFillRect(renderer, &bar_rect);
            
            // 【关键修复】使用预渲染的图标纹理，而不是实时渲染
            SDL_Texture* icon_texture = nullptr;
            int icon_width = 0, icon_height = 0;
            
            if (current_osd_type_ == OSD_PLAY && play_texture_) {
                icon_texture = play_texture_;
                icon_width = play_texture_width_;
                icon_height = play_texture_height_;
            } else if (current_osd_type_ == OSD_PAUSE && pause_texture_) {
                icon_texture = pause_texture_;
                icon_width = pause_texture_width_;
                icon_height = pause_texture_height_;
            } else if (current_osd_type_ == OSD_MUTE && mute_texture_) {
                icon_texture = mute_texture_;
                SDL_QueryTexture(icon_texture, nullptr, nullptr, &icon_width, &icon_height);
            } else if (current_volume_index_ >= 0 && current_volume_index_ < MAX_VOLUME_LEVELS && volume_textures_[current_volume_index_]) {
                icon_texture = volume_textures_[current_volume_index_];
                SDL_QueryTexture(icon_texture, nullptr, nullptr, &icon_width, &icon_height);
            }
            
            // 渲染图标
            if (icon_texture) {
                SDL_Rect icon_rect;
                icon_rect.w = icon_width;
                icon_rect.h = icon_height;
                icon_rect.x = 30;  // 距左边 30px
                icon_rect.y = (statusBarHeight() - icon_height) / 2;  // 【修改】垂直居中（相对于顶部状态栏）
                
                SDL_RenderCopy(renderer, icon_texture, nullptr, &icon_rect);
            }
            
            // 【分层渲染】渲染时间文本（播放/暂停/SEEK 状态下显示）
            if (!current_time_text_.empty()) {
                // 【频率限制】每 500ms 更新一次时间纹理
                if (time_texture_ == nullptr || (current_time_ms - last_time_update_ms_) > TIME_UPDATE_INTERVAL_MS) {
                    // 重新渲染时间文本
                    if (time_texture_) {
                        SDL_DestroyTexture(time_texture_);
                        time_texture_ = nullptr;
                    }
                    
                    time_texture_ = renderTextToTexture(current_time_text_, 1);  // position=1 表示左下角
                    if (time_texture_) {
                        SDL_QueryTexture(time_texture_, nullptr, nullptr, &osd_time_width_, &osd_time_height_);
                        last_time_update_ms_ = current_time_ms;
                    }
                }
                
                // 渲染时间纹理（紧贴当前图标的实际右边缘）
                // 为什么不再用 osd_static_width_：那是"所有图标里的最大宽度"，
                // 音量图标带百分比后比 ▶/▮▮ 宽得多，暂停态时间会被推到音量
                // 图标宽度之后，留下明显空当（用户实测）。时间位置只需跟随
                // 当前这一档图标的真实宽度，图标本身在 OSD 期间不会变宽。
                if (time_texture_) {
                    const int icon_gap = icon_texture ? std::max(4, osdFontSize() / 6) : 0;
                    SDL_Rect time_rect;
                    time_rect.w = osd_time_width_;
                    time_rect.h = osd_time_height_;
                    time_rect.x = 30 + (icon_texture ? icon_width + icon_gap : 0);
                    time_rect.y = (statusBarHeight() - osd_time_height_) / 2;  // 【修改】垂直居中（相对于顶部状态栏）
                    
                    SDL_RenderCopy(renderer, time_texture_, nullptr, &time_rect);
                }
            }

            // 【R3 接线 2026-10-20】SW 路径与 GL 位图路径同一条规则：分类不命中时
            // 把 OSD 原文画进顶栏（GL 侧见 renderOsdToTexture 的 4.6 段）
            if (current_osd_type_ == OSD_NONE && current_volume_index_ < 0 &&
                current_time_text_.empty() && !status_bar_text_.empty()) {
                if (status_texture_ == nullptr || status_bar_text_ != last_composed_status_text_) {
                    if (status_texture_) {
                        SDL_DestroyTexture(status_texture_);
                        status_texture_ = nullptr;
                    }
                    status_texture_ = renderTextToTexture(status_bar_text_, 1);
                    if (status_texture_) {
                        SDL_QueryTexture(status_texture_, nullptr, nullptr,
                                         &status_width_, &status_height_);
                    }
                    last_composed_status_text_ = status_bar_text_;
                }
                if (status_texture_) {
                    SDL_Rect st_rect;
                    st_rect.w = status_width_;
                    st_rect.h = status_height_;
                    st_rect.x = 30;
                    st_rect.y = (statusBarHeight() - status_height_) / 2;
                    SDL_RenderCopy(renderer, status_texture_, nullptr, &st_rect);
                }
            }
        } else {
            // 过期，清除状态
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            status_bar_text_.clear();
            osd_expire_time_ms_ = 0;
            last_composed_status_text_.clear();
            
            // 【清除逻辑】销毁时间纹理
            if (time_texture_) {
                SDL_DestroyTexture(time_texture_);
                time_texture_ = nullptr;
                osd_time_width_ = 0;
                osd_time_height_ = 0;
            }
            // 【R3】状态文本纹理同样要销毁，否则下一条同位置的文字会复用旧图
            if (status_texture_) {
                SDL_DestroyTexture(status_texture_);
                status_texture_ = nullptr;
                status_width_ = 0;
                status_height_ = 0;
            }
        }
    }
}

void SubtitleRenderer::setVideoSize(int width, int height) {
    video_width_ = width;
    video_height_ = height;

    if (ass_renderer_) {
        ass_set_frame_size(ass_renderer_, width, height);
    }
    // 【修改346】窗口尺寸变了 ⇒ OSD 位图宽度/状态栏字号都跟着变，必须重合成，
    // 否则旧尺寸的位图会被拉伸到新窗口上（最大化后 OSD 文字发糊/变形）。
    osd_dirty_ = true;
}

// 【#59】字幕要的是**视频尺寸**，而上面那个字段实际是"窗口尺寸"（OSD 的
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

void SubtitleRenderer::cleanup() {
    // 防止重复清理
    if (!ass_library_) {
        return;
    }
    
    // 【动静分离架构】销毁静态层纹理
    for (int i = 0; i < MAX_VOLUME_LEVELS; i++) {
        if (volume_textures_[i]) {
            SDL_DestroyTexture(volume_textures_[i]);
            volume_textures_[i] = nullptr;
        }
    }
    if (play_texture_) {
        SDL_DestroyTexture(play_texture_);
        play_texture_ = nullptr;
    }
    if (pause_texture_) {
        SDL_DestroyTexture(pause_texture_);
        pause_texture_ = nullptr;
    }
    if (mute_texture_) {
        SDL_DestroyTexture(mute_texture_);
        mute_texture_ = nullptr;
    }
    
    // 【动静分离架构】销毁动态层纹理
    if (time_texture_) {
        SDL_DestroyTexture(time_texture_);
        time_texture_ = nullptr;
    }

    // 【R3】未分类 OSD 原文的纹理与像素缓存
    if (status_texture_) {
        SDL_DestroyTexture(status_texture_);
        status_texture_ = nullptr;
    }
    status_texture_pixels_.clear();
    status_width_ = 0;
    status_height_ = 0;
    
    // 销毁字幕纹理
    if (subtitle_texture_) {
        SDL_DestroyTexture(subtitle_texture_);
        subtitle_texture_ = nullptr;
    }
    
    if (osd_texture_) {
        SDL_DestroyTexture(osd_texture_);
        osd_texture_ = nullptr;
    }
    
    // 释放字幕轨道
    if (subtitle_track_) {
        ass_free_track(subtitle_track_);
        subtitle_track_ = nullptr;
    }
    
    // 释放 OSD 轨道
    if (osd_track_) {
        ass_free_track(osd_track_);
        osd_track_ = nullptr;
    }
    
    // 销毁渲染器
    if (ass_renderer_) {
        ass_renderer_done(ass_renderer_);
        ass_renderer_ = nullptr;
    }
    
    // 销毁库
    if (ass_library_) {
        ass_library_done(ass_library_);
        ass_library_ = nullptr;
    }
    
    // 【蓝图 1.5】重置懒初始化标志（cleanup 后可再次按需初始化）
    initialized_ = false;
    
    // 释放 OSD 位图双缓冲池（蓝图 1.3）
    if (osd_bitmap_data_) {
        free(osd_bitmap_data_);
        osd_bitmap_data_ = nullptr;
    }
    if (osd_bitmap_back_) {
        free(osd_bitmap_back_);
        osd_bitmap_back_ = nullptr;
    }
    osd_bitmap_capacity_ = 0;
    osd_bitmap_width_ = 0;
    osd_bitmap_height_ = 0;

    // 释放频谱位图（P3.3）
    if (spectrum_bitmap_data_) {
        free(spectrum_bitmap_data_);
        spectrum_bitmap_data_ = nullptr;
    }
    spectrum_bitmap_capacity_ = 0;
    spectrum_bitmap_width_ = 0;
    spectrum_bitmap_height_ = 0;
}

int SubtitleRenderer::addOsdEvent(const std::string& text, double current_time_sec, int duration_ms, int position) {
    // 【复审修复】可能来自 demux 线程（重连/切档）或渲染线程（按键）
    std::lock_guard<std::recursive_mutex> lk(osd_mu_);
    // 【动静分离架构】解析文本，匹配预渲染纹理
    
    // 【关键修复】计算过期时间（当前系统时间 + duration_ms）
    // 每次添加新 OSD 都要更新过期时间，确保新 OSD 能正确显示
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long current_time_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    osd_expire_time_ms_ = current_time_ms + duration_ms;
    
    // 【底部状态栏】保存完整文本
    // 【R3 接线 2026-10-20】这条文本现在真的是读取对象：分类器五类都不命中时
    // 由 compose 把它本身画进顶栏（见 renderOsdToTexture 的 4.6 段）。
    // 事件一到就必须置脏——未命中分支把 type/时间/档位全清空，若清空后的状态
    // 恰好等于 last_composed_*，脏区短路会把这条 OSD 整个吞掉（屏幕上无反馈）。
    status_bar_text_ = text;
    osd_dirty_ = true;
    
    try {
        // 检查是否是音量文本
        if (text.find("音量:") != std::string::npos || text.find("音量：") != std::string::npos) {
            // 【关键修复】先清除所有状态，避免与其他 OSD 混合
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            
            // 提取音量数字
            size_t pos = text.find_first_of("0123456789");
            if (pos != std::string::npos) {
                int volume = std::stoi(text.substr(pos));
                int index = volume / 5;  // 步长5
                if (index >= 0 && index < MAX_VOLUME_LEVELS) {
                    current_volume_index_ = index;
                    return 0;
                }
            }
        }
        
        // 检查是否是静音
        if (text.find("静音") != std::string::npos || text.find("🔇") != std::string::npos) {
            // 【关键修复】先清除所有状态
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            
            current_volume_index_ = 0;  // 音量为0
            current_osd_type_ = OSD_MUTE;
            return 0;
        }
        
        // 检查是否是播放
        if (text.find("播放") != std::string::npos || text.find("▶") != std::string::npos) {
            // 【关键修复】先清除所有状态
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            
            current_osd_type_ = OSD_PLAY;
            
            // 【分层渲染】提取时间文本（如 "00:05:30 | 01:45:20" 或 "05:30 | 30:00"）
            // 查找时间格式：支持 "HH:MM:SS"、"H:MM:SS"、"MM:SS"、"M:SS"
            size_t time_pos = text.find(":");
            if (time_pos != std::string::npos) {
                // 找到 ":" 之前的第一个数字字符，从那里开始提取
                size_t start_pos = time_pos;
                while (start_pos > 0 && std::isdigit(static_cast<unsigned char>(text[start_pos - 1]))) {
                    start_pos--;
                }
                current_time_text_ = text.substr(start_pos);  // 从第一个数字开始提取
            }
            return 0;
        }
        
        // 检查是否是暂停
        if (text.find("暂停") != std::string::npos || text.find("⏸") != std::string::npos) {
            // 【关键修复】先清除所有状态
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            
            current_osd_type_ = OSD_PAUSE;
            
            // 【分层渲染】提取时间文本（如 "00:05:30 | 01:45:20" 或 "05:30 | 30:00"）
            // 查找时间格式：支持 "HH:MM:SS"、"H:MM:SS"、"MM:SS"、"M:SS"
            size_t time_pos = text.find(":");
            if (time_pos != std::string::npos) {
                // 找到 ":" 之前的第一个数字字符，从那里开始提取
                size_t start_pos = time_pos;
                while (start_pos > 0 && std::isdigit(static_cast<unsigned char>(text[start_pos - 1]))) {
                    start_pos--;
                }
                current_time_text_ = text.substr(start_pos);  // 从第一个数字开始提取
            }
            return 0;
        }
        
        // 【关键修复】检查是否是 SEEK 文本（产品形态：" 00:05:30 | 01:45:20"）
        // 【#89 修改209】准入条件从"分隔符字面量"换成**结构判据**：含 ':' 且去掉前导空格之后
        // 第一个字符是数字。原来写的是 `text.find("/")`（后来是 `find("|")`），而分隔符由
        // `player_controller.cpp` / `async_pipeline.cpp` 拼——**跨文件耦合**：改排版字符不会
        // 让任何东西编译失败或变红，只会让这条分支静默落到"未分类"，时间图层换成顶栏原文。
        // 结构判据把这条耦合切断：排版怎么改，分类都不跟着漂。
        // 与"字幕: …""音量: …""A-B: A=…"这类带标签的串仍然分得开（它们首字符不是数字）；
        // ☸ 这类不识别的图标**也不再被吞掉**（这正是旧判据的假绿，见 test_osd_lifecycle ⑤）。
        size_t seek_lead = text.find_first_not_of(' ');
        if (text.find(":") != std::string::npos && seek_lead != std::string::npos &&
            std::isdigit(static_cast<unsigned char>(text[seek_lead]))) {
            // 【关键修复】先清除所有状态
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            
            // 提取完整的时间文本（目标时间 | 总时长）
            size_t time_start = text.find_first_of("0123456789");
            if (time_start != std::string::npos) {
                current_time_text_ = text.substr(time_start);  // 从第一个数字开始到末尾
            }
            
            // SEEK 不显示图标，只显示时间
            return 0;
        }
        
        // 【关键修复】对于未知类型的 OSD（如"播放器已启动"），也需要更新状态
        // 确保这类 OSD 能正常显示
        current_osd_type_ = OSD_NONE;
        current_volume_index_ = -1;
        current_time_text_.clear();
        
    } catch (...) {
        // 解析失败，忽略
        std::cerr << "[Subtitle] Failed to parse OSD text: " << text << "\n";
    }
    
    // 未知类型，返回成功但不设置特殊状态
    return 0;
}

void SubtitleRenderer::clearOsdEvents() {
    std::lock_guard<std::recursive_mutex> lk(osd_mu_);
    // 【动静分离架构】清除静态层状态
    current_volume_index_ = -1;
    current_osd_type_ = OSD_NONE;
    current_time_text_.clear();
    // 【R3】未分类原文也要清——它是顶栏的一个绘制对象，只清图标/时间会留下残字
    status_bar_text_.clear();
    status_texture_pixels_.clear();
    if (status_texture_) {
        SDL_DestroyTexture(status_texture_);
        status_texture_ = nullptr;
        status_width_ = 0;
        status_height_ = 0;
    }
}

// 【OSD 图标化】按像素光栅化音量/静音图标（坐标 100×100）：
// 字体里不存在扬声器字形（DejaVu Serif 无 U+1F507/U+1F50A），
// 与其依赖各平台 emoji 回退（Windows 彩色/ Linux tofu 不一致），
// 不如直接画出同一组图标，保证双平台像素一致。
namespace {

bool pointInTriangle(double px, double py,
                     double ax, double ay, double bx, double by,
                     double cx, double cy) {
    const double d1 = (px - bx) * (ay - by) - (ax - bx) * (py - by);
    const double d2 = (px - cx) * (by - cy) - (bx - cx) * (py - cy);
    const double d3 = (px - ax) * (cy - ay) - (cx - ax) * (py - ay);
    const bool neg = (d1 < 0) || (d2 < 0) || (d3 < 0);
    const bool pos = (d1 > 0) || (d2 > 0) || (d3 > 0);
    return !(neg && pos);
}

bool pointInThickSegment(double px, double py,
                         double x1, double y1, double x2, double y2,
                         double half_thickness) {
    const double dx = x2 - x1, dy = y2 - y1;
    const double len2 = dx * dx + dy * dy;
    if (len2 <= 0.0) return false;
    double t = ((px - x1) * dx + (py - y1) * dy) / len2;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    const double qx = x1 + t * dx, qy = y1 + t * dy;
    const double ddx = px - qx, ddy = py - qy;
    return ddx * ddx + ddy * ddy <= half_thickness * half_thickness;
}

bool insideVolumeIcon(double u, double v, int volume_percent) {
    // 喇叭：左侧矩形箱体 + 向右张开的锥面
    const bool body = (u >= 4.0 && u <= 22.0 && v >= 40.0 && v <= 60.0);
    const bool cone = pointInTriangle(u, v, 22, 38, 48, 8, 48, 92) ||
                      pointInTriangle(u, v, 22, 38, 48, 92, 22, 62);
    if (body || cone) {
        return true;
    }
    if (volume_percent <= 0) {
        // 静音：喇叭右侧画 ×（不再画声波弧）
        return pointInThickSegment(u, v, 58, 30, 88, 70, 4.2) ||
               pointInThickSegment(u, v, 58, 70, 88, 30, 4.2);
    }
    // 音量：按档位画 1~3 道声波弧（半径越大越靠外）
    int arcs = 1;
    if (volume_percent > 100) arcs = 3;
    else if (volume_percent > 50) arcs = 2;
    static const double radii[3] = {18.0, 29.0, 40.0};
    const double cx = 48.0, cy = 50.0;
    const double dx = u - cx, dy = v - cy;
    const double r = std::sqrt(dx * dx + dy * dy);
    const double angle = std::atan2(dy, dx);  // 0 = 正右方
    const double limit = 55.0 * 3.14159265358979323846 / 180.0;
    for (int i = 0; i < arcs; ++i) {
        if (std::fabs(angle) > limit) {
            continue;
        }
        if (std::fabs(r - radii[i]) <= 3.8) {
            return true;
        }
    }
    return false;
}

}  // namespace

void SubtitleRenderer::buildVolumeOsdIcon(int volume_percent,
                                          std::vector<uint8_t>& pixels,
                                          int& width, int& height) {
    // 方形象限：高度取 OSD 字号（1080p=54px），3×3 超采样抗锯齿
    const int size = osdFontSize();
    width = size;
    height = size;
    pixels.assign((size_t)size * size * 4, 0);
    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            int hit = 0;
            for (int sy = 0; sy < 3; ++sy) {
                for (int sx = 0; sx < 3; ++sx) {
                    const double u = (x + (sx + 0.5) / 3.0) * 100.0 / size;
                    const double v = (y + (sy + 0.5) / 3.0) * 100.0 / size;
                    if (insideVolumeIcon(u, v, volume_percent)) {
                        ++hit;
                    }
                }
            }
            if (hit == 0) {
                continue;
            }
            const size_t idx = ((size_t)y * size + x) * 4;
            pixels[idx + 0] = 255;
            pixels[idx + 1] = 255;
            pixels[idx + 2] = 255;
            pixels[idx + 3] = (uint8_t)(hit * 255 / 9);
        }
    }
}

SDL_Texture* SubtitleRenderer::createTextureFromRgba(
        const std::vector<uint8_t>& rgba, int width, int height) {
    if (!sdl_renderer_ || width <= 0 || height <= 0 ||
        rgba.size() < (size_t)width * height * 4) {
        return nullptr;
    }
    // ABGR8888 在小端内存里的字节序为 R,G,B,A —— 与像素数组同序，直接上传
    SDL_Texture* tex = SDL_CreateTexture(sdl_renderer_, SDL_PIXELFORMAT_ABGR8888,
                                         SDL_TEXTUREACCESS_STREAMING, width, height);
    if (!tex) {
        std::cerr << "[Subtitle] Failed to create OSD icon texture: "
                  << SDL_GetError() << "\n";
        return nullptr;
    }
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_UpdateTexture(tex, nullptr, rgba.data(), width * 4);
    return tex;
}

// 前向声明：定义在文件后部（OSD 合成段共用同一混合实现）
void blendPixelsToBuffer(const std::vector<uint8_t>& src_pixels, int src_w, int src_h,
                         uint8_t* dst_buffer, int dst_w, int dst_h,
                         int dst_x, int dst_y);

// 【动静分离架构】预渲染静态层纹理
void SubtitleRenderer::preRenderOsdTextures() {
    // 【复审修复】启动期异步预渲染与 demux 线程的 addOsdEvent 可能并发
    std::lock_guard<std::recursive_mutex> lk(osd_mu_);
    if (!osd_track_ || !ass_renderer_) {
        return;
    }
    
    // 初始化数组
    for (int i = 0; i < MAX_VOLUME_LEVELS; i++) {
        volume_textures_[i] = nullptr;
    }
    
    // 【关键修复】创建一个临时事件用于预渲染（复用，避免内存泄漏）
    int temp_event_id = ass_alloc_event(osd_track_);
    if (temp_event_id < 0) {
        std::cerr << "[Subtitle] Failed to allocate temp event for pre-rendering" << "\n";
        return;
    }
    
    // 【用户反馈 2026-10-26】OSD 播放/暂停去掉中文只留图标；音量保留
    // "图标 + 百分比数字"，只去掉"音量"两个字（百分比是调节时的必要反馈）。
    // 字体栈里没有扬声器/静音字形，图标由 buildVolumeOsdIcon 直接光栅化，
    // 数字仍走 libass（"50%"），双平台同一份像素。
    int play_w = 0, play_h = 0;
    int pause_w = 0, pause_h = 0;
    const std::string icon_font =
        std::string("{\\fn") + jishi::font::embeddedFontFamily() + "}";
    const std::string play_txt = icon_font + "▶";
    const std::string pause_txt = icon_font + "▮▮";
    play_texture_ = renderTextToTexture(play_txt, 1, temp_event_id, &play_texture_pixels_, &play_w, &play_h);
    pause_texture_ = renderTextToTexture(pause_txt, 1, temp_event_id, &pause_texture_pixels_, &pause_w, &pause_h);

    // 静音图标（M 键切换静音时只显示图标）
    buildVolumeOsdIcon(0, mute_texture_pixels_, mute_texture_width_, mute_texture_height_);
    mute_texture_ = createTextureFromRgba(mute_texture_pixels_,
                                          mute_texture_width_, mute_texture_height_);

    // 音量档位（31 档 0~150）：图标 + 百分比，0% 自动使用静音图标
    auto build_volume_entry = [this, temp_event_id](
            int percent, std::vector<uint8_t>& out, int& out_w, int& out_h) {
        std::vector<uint8_t> icon;
        int icon_w = 0, icon_h = 0;
        buildVolumeOsdIcon(percent, icon, icon_w, icon_h);

        std::vector<uint8_t> text;
        int text_w = 0, text_h = 0;
        const std::string label = std::to_string(percent) + "%";
        SDL_Texture* text_tex = renderTextToTexture(label, 1, temp_event_id,
                                                   &text, &text_w, &text_h);
        if (text_tex) {
            SDL_DestroyTexture(text_tex);  // 只要像素，纹理用完即弃
        }

        const int gap = std::max(2, osdFontSize() / 8);
        const int text_off = text.empty() ? 0 : gap + text_w;
        out_w = std::max(1, icon_w + text_off);
        out_h = std::max(icon_h, text_h);
        out.assign((size_t)out_w * out_h * 4, 0);
        blendPixelsToBuffer(icon, icon_w, icon_h, out.data(), out_w, out_h,
                            0, (out_h - icon_h) / 2);
        if (!text.empty()) {
            blendPixelsToBuffer(text, text_w, text_h, out.data(), out_w, out_h,
                                icon_w + gap, (out_h - text_h) / 2);
        }
    };

    for (int i = 0; i < MAX_VOLUME_LEVELS; i++) {
        int vw = 0, vh = 0;
        build_volume_entry(i * 5, volume_texture_pixels_[i], vw, vh);
        volume_texture_width_[i] = vw;
        volume_texture_height_[i] = vh;
        volume_textures_[i] = createTextureFromRgba(volume_texture_pixels_[i], vw, vh);
    }

    // 【关键修复】记录每个图标的实际尺寸
    int max_width = 0;
    int max_height = 0;
    
    if (!play_texture_pixels_.empty()) {
        play_texture_width_ = play_w;
        play_texture_height_ = play_h;
        if (play_texture_width_ > max_width) max_width = play_texture_width_;
        if (play_texture_height_ > max_height) max_height = play_texture_height_;
    }
    if (!pause_texture_pixels_.empty()) {
        pause_texture_width_ = pause_w;
        pause_texture_height_ = pause_h;
        if (pause_texture_width_ > max_width) max_width = pause_texture_width_;
        if (pause_texture_height_ > max_height) max_height = pause_texture_height_;
    }
    if (!mute_texture_pixels_.empty()) {
        if (mute_texture_width_ > max_width) max_width = mute_texture_width_;
        if (mute_texture_height_ > max_height) max_height = mute_texture_height_;
    }
    for (int i = 0; i < MAX_VOLUME_LEVELS; i++) {
        if (volume_texture_width_[i] > max_width) max_width = volume_texture_width_[i];
        if (volume_texture_height_[i] > max_height) max_height = volume_texture_height_[i];
    }
    
    // 【关键修复】使用所有图标中最大的宽度作为静态层宽度（确保时间文本位置固定）
    osd_static_width_ = max_width;
    osd_static_height_ = max_height;
    
    // 清理临时事件
    ASS_Event* temp_event = &osd_track_->events[temp_event_id];
    if (temp_event->Text) {
        free(temp_event->Text);
        temp_event->Text = nullptr;
    }
    ass_free_event(osd_track_, temp_event_id);
    // libass 约定：释放事件后必须将 n_events 调整到 <= 被释放的事件 id，否则后续 ass_free_track 会重复释放
    if (osd_track_->n_events > temp_event_id) {
        osd_track_->n_events = temp_event_id;
    }
    
    MNP_LOGD_OUT("Subtitle", "OSD static textures pre-rendered successfully");
}

// 【动静分离架构】渲染文本到纹理（辅助函数）
SDL_Texture* SubtitleRenderer::renderTextToTexture(const std::string& text, int position, int temp_event_id, std::vector<uint8_t>* out_pixels, int* out_width, int* out_height) {
    if (!osd_track_ || !ass_renderer_) {
        return nullptr;
    }
    
    // 查找样式（【根因修复 2026-10-18】样式已由内嵌 ASS 模板定义，
    // 此处只按名查找、不再编程创建——裸 track 上编程建 style 是
    // Windows libass 渲染不出的根因，见 ensureInitialized 处注释）
    int osd_style_index = -1;
    std::string style_name = position == 0 ? "OSD_Center" : "OSD_Corner";

    for (int i = 0; i < osd_track_->n_styles; i++) {
        if (osd_track_->styles[i].Name && strcmp(osd_track_->styles[i].Name, style_name.c_str()) == 0) {
            osd_style_index = i;
            break;
        }
    }

    if (osd_style_index == -1) {
        // 模板损坏才会走到这里（正常路径不会）
        std::cerr << "[Subtitle] OSD style '" << style_name
                  << "' missing from template track" << "\n";
        return nullptr;
    }

    // 动态字号（状态栏坐标系语义）：本函数在下方把 frame/PlayRes 同步为
    // (video_width_, statusBarHeight())，FontSize 即实际像素高。
    // 用 osdFontSize()（窗口高 5%，28~80px）——昨日验证过的相对尺寸，
    // 4K/1080p/720p 下观感比例一致（用户实测校准）。
    {
        ASS_Style* st = &osd_track_->styles[osd_style_index];
        int font_size = osdFontSize();
        if (st->FontSize != (double)font_size) {
            st->FontSize = font_size;
        }
    }
    
    // 使用传入的临时事件 ID，或者创建新的事件
    int event_id = temp_event_id;
    bool should_free_event = false;
    
    if (event_id < 0) {
        event_id = ass_alloc_event(osd_track_);
        if (event_id < 0) {
            return nullptr;
        }
        should_free_event = true;
    }
    
    ASS_Event* event = &osd_track_->events[event_id];
    
    // 清理旧文本
    if (event->Text) {
        free(event->Text);
        event->Text = nullptr;
    }
    
    // 【回归修复 2026-10-18】event 时间基准：恢复 Start=0（昨日 Linux 验证过），
    // 但 Duration 从 24h 扩大为 **100 年**。
    //   为什么不是 Start=now：今天曾把 Start 锚定到 CLOCK_MONOTONIC 绝对值，
    //   与字幕路径传入的媒体时间（从 0 起算）在**同一个 ass_renderer_** 上
    //   来回横跳，叠加 frame size 频繁切换，两平台 OSD 全部失效——用户实测
    //   "昨天两个系统都正常，今天构建 exe 后都坏了"，即为本次回归。
    //   Start=0 + 超长 Duration 对两平台语义一致：事件永不过期
    //   （Windows 真机开机 41h 曾触发 24h 过期，100 年彻底覆盖）。
    //   长期正解（待做）：OSD 独立 ass_renderer_，与字幕渲染器隔离。
    event->Start = 0;
    event->Duration = 100LL * 365 * 24 * 60 * 60 * 1000;  // 100 年（毫秒）
    event->Style = osd_style_index;
    // 纯 ASCII 的 OSD 文本（时间、统计、FPS）显式点名内嵌字体：libass 的字形
    // 回退链来自 fontconfig，系统一个字体都没有时回退链是空的，内存字体只有
    // 按名字才够得着。含中文的 OSD（"全屏"、"字幕: …"）保持系统字体——内嵌的
    // DejaVu 没有 CJK 字形，点名它只会得到方块。
    std::string event_text = text;
    if (jishi::font::hasEmbeddedFont() && isAsciiOnly(text)) {
        event_text = std::string("{\\fn") + jishi::font::embeddedFontFamily() + "}" + text;
    }
    event->Text = strdup(event_text.c_str());
    event->Layer = 100;

    // 调用 libass 渲染——【缩放修复 2026-10-18】frame 与 PlayRes **同步**为
    // 状态栏坐标系，保证 1:1 渲染。
    //
    // 为什么必须两者都设：ass_renderer_ 与字幕路径共用，字幕每帧会把
    // frame size 改成**视频尺寸**（1080p 视频即 1920x1080）；而模板 track
    // 的 PlayRes 是固定值（640x360）。frame/PlayRes 不一致时 libass 按
    // 比例缩放——1080p 下放大 3 倍，28px 字号变 84px，塞进 60px 状态栏
    // 只露出下半截（用户实测"文字被放大、只显示一半"，两平台一致；
    // 我此前 640x360 测试窗口恰好 frame==PlayRes 所以未暴露）。
    //
    // 与上午已回退的那版"frame size 切换"的区别：那版只切了 frame、
    // PlayRes 仍是 640x360 → 1/6 缩放 → Linux 回归；本版 **frame==PlayRes**
    // 强制 1:1，字号即像素，无缩放参与。
    // 渲染后恢复字幕的 frame size（视频坐标系）。
    osd_track_->PlayResX = video_width_;
    osd_track_->PlayResY = statusBarHeight();
    ass_set_frame_size(ass_renderer_, video_width_, statusBarHeight());

    struct timespec osd_ts;
    clock_gettime(CLOCK_MONOTONIC, &osd_ts);
    const long long system_time_ms = osd_ts.tv_sec * 1000 + osd_ts.tv_nsec / 1000000;

    int changed = 0;
    ASS_Image* img_list = ass_render_frame(ass_renderer_, osd_track_, system_time_ms, &changed);

    // 恢复字幕坐标系（视频尺寸）
    applySubtitleFrame();   /* 【#59】字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */
    
    SDL_Texture* texture = nullptr;
    int width = 0, height = 0;
    
    if (img_list) {
        processAssImages(img_list, texture, width, height, out_pixels);
        
        // 保存宽和高
        if (out_width) {
            *out_width = width;
        }
        if (out_height) {
            *out_height = height;
        }
    }
    
    // 【状态重置】强制还原 SDL 状态，防止预渲染污染运行时
    if (texture && sdl_renderer_) {
        SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
    }
    if (sdl_renderer_) {
        SDL_SetRenderTarget(sdl_renderer_, nullptr);  // 解除渲染目标绑定
    }
    
    // 如果是我们自己创建的事件，才释放
    if (should_free_event) {
        if (event->Text) {
            free(event->Text);
            event->Text = nullptr;
        }
        ass_free_event(osd_track_, event_id);
        // libass 约定：释放事件后必须将 n_events 调整到 <= 被释放的事件 id，否则后续 ass_free_track 会重复释放
        if (osd_track_->n_events > event_id) {
            osd_track_->n_events = event_id;
        }
    }
    
    return texture;
}

// 【修改340】控制条文字位图：与 OSD 同源（libass + 同一 ASS 样式/字体），
// 透明底白字；控制条直接 alpha 合成到自己的 RGBA 画布。
// 注意：本方法会临时改 osd_track_ 的 PlayRes / 渲染 frame，结束后恢复字幕坐标系。
bool SubtitleRenderer::renderTextImage(const std::string& text, int font_px,
                                       std::vector<unsigned char>* rgba,
                                       int* out_w, int* out_h) {
    if (!rgba || text.empty()) return false;
    if (font_px < 8) font_px = 8;
    if (font_px > 96) font_px = 96;
    if (!ensureInitialized() || !osd_track_ || !ass_renderer_) return false;

    int style_index = -1;
    for (int i = 0; i < osd_track_->n_styles; ++i) {
        if (osd_track_->styles[i].Name &&
            strcmp(osd_track_->styles[i].Name, "OSD_Corner") == 0) {
            style_index = i;
            break;
        }
    }
    if (style_index < 0) return false;

    const int frame_w = std::max(160, font_px * ((int)text.size() + 2));
    const int frame_h = font_px * 2;
    osd_track_->styles[style_index].FontSize = (double)font_px;
    osd_track_->PlayResX = frame_w;
    osd_track_->PlayResY = frame_h;
    ass_set_frame_size(ass_renderer_, frame_w, frame_h);

    const int event_id = ass_alloc_event(osd_track_);
    if (event_id < 0) {
        applySubtitleFrame();
        return false;
    }
    ASS_Event* ev = &osd_track_->events[event_id];
    if (ev->Text) {
        free(ev->Text);
        ev->Text = nullptr;
    }
    char pos[96];
    std::snprintf(pos, sizeof(pos), "{\\an5\\pos(%d,%d)}", frame_w / 2, frame_h / 2);
    const std::string ass_text = std::string(pos) + text;
    ev->Start = 0;
    ev->Duration = 100LL * 365 * 24 * 60 * 60 * 1000;
    ev->Style = style_index;
    ev->Text = strdup(ass_text.c_str());
    ev->Layer = 100;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    const long long now_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    int changed = 0;
    ASS_Image* imgs = ass_render_frame(ass_renderer_, osd_track_, now_ms, &changed);

    bool ok = false;
    if (imgs) {
        int min_x = imgs->dst_x, min_y = imgs->dst_y;
        int max_x = imgs->dst_x + imgs->w, max_y = imgs->dst_y + imgs->h;
        for (ASS_Image* im = imgs->next; im; im = im->next) {
            min_x = std::min(min_x, im->dst_x);
            min_y = std::min(min_y, im->dst_y);
            max_x = std::max(max_x, im->dst_x + im->w);
            max_y = std::max(max_y, im->dst_y + im->h);
        }
        const int w = max_x - min_x;
        const int h = max_y - min_y;
        if (w > 0 && h > 0) {
            rgba->assign((size_t)w * (size_t)h * 4, 0);
            for (ASS_Image* im = imgs; im; im = im->next) {
                const unsigned char r = (im->color >> 24) & 0xFF;
                const unsigned char g = (im->color >> 16) & 0xFF;
                const unsigned char b = (im->color >> 8) & 0xFF;
                for (int row = 0; row < im->h; ++row) {
                    for (int col = 0; col < im->w; ++col) {
                        const unsigned char alpha =
                            im->bitmap[row * im->stride + col];
                        if (alpha == 0) continue;
                        const int dx = im->dst_x - min_x + col;
                        const int dy = im->dst_y - min_y + row;
                        unsigned char* p =
                            rgba->data() + ((size_t)dy * w + dx) * 4;
                        if (p[3] > alpha) continue;   // 字形重叠时取更实的一层
                        p[0] = r;
                        p[1] = g;
                        p[2] = b;
                        p[3] = alpha;
                    }
                }
            }
            if (out_w) *out_w = w;
            if (out_h) *out_h = h;
            ok = true;
        }
    }

    if (ev->Text) {
        free(ev->Text);
        ev->Text = nullptr;
    }
    ass_free_event(osd_track_, event_id);
    if (osd_track_->n_events > event_id) osd_track_->n_events = event_id;
    applySubtitleFrame();   // 恢复字幕坐标系（视频尺寸）
    return ok;
}

// 辅助函数：将像素混合到RGBA缓冲区
void blendPixelsToBuffer(const std::vector<uint8_t>& src_pixels, int src_w, int src_h,
                         uint8_t* dst_buffer, int dst_w, int dst_h,
                         int dst_x, int dst_y) {
    for (int row = 0; row < src_h; row++) {
        for (int col = 0; col < src_w; col++) {
            int src_idx = (row * src_w + col) * 4;
            uint8_t a = src_pixels[src_idx + 3];
            
            if (a > 0) {
                int dst_col = dst_x + col;
                int dst_row = dst_y + row;
                
                if (dst_col >= 0 && dst_col < dst_w && dst_row >= 0 && dst_row < dst_h) {
                    int dst_idx = (dst_row * dst_w + dst_col) * 4;
                    
                    uint8_t r = src_pixels[src_idx + 0];
                    uint8_t g = src_pixels[src_idx + 1];
                    uint8_t b = src_pixels[src_idx + 2];
                    
                    uint8_t bg_r = dst_buffer[dst_idx + 0];
                    uint8_t bg_g = dst_buffer[dst_idx + 1];
                    uint8_t bg_b = dst_buffer[dst_idx + 2];
                    uint8_t bg_a = dst_buffer[dst_idx + 3];
                    
                    float fa = a / 255.0f;
                    float fbg_a = bg_a / 255.0f;
                    
                    dst_buffer[dst_idx + 0] = (uint8_t)(r * fa + bg_r * fbg_a * (1.0f - fa));
                    dst_buffer[dst_idx + 1] = (uint8_t)(g * fa + bg_g * fbg_a * (1.0f - fa));
                    dst_buffer[dst_idx + 2] = (uint8_t)(b * fa + bg_b * fbg_a * (1.0f - fa));
                    dst_buffer[dst_idx + 3] = (uint8_t)(255.0f * (fa + fbg_a * (1.0f - fa)));
                }
            }
        }
    }
}

// 【蓝图 1.3】OSD 位图双缓冲池：容量按需增长（1.5 倍步进），帧间复用。
// OSD 显示/隐藏/过期都不释放缓冲，稳态下 OSD 路径 0 分配。
bool SubtitleRenderer::ensureOsdBitmapCapacity(size_t bytes) {
    if (osd_bitmap_capacity_ >= bytes && osd_bitmap_data_ && osd_bitmap_back_) {
        return true;
    }
    size_t want = osd_bitmap_capacity_ ? osd_bitmap_capacity_ : 65536;
    while (want < bytes) {
        want += want / 2;
    }
    unsigned char* a = (unsigned char*)malloc(want);
    unsigned char* b = (unsigned char*)malloc(want);
    if (!a || !b) {
        free(a);
        free(b);
        fprintf(stderr, "[OSD] Failed to allocate RGBA pool (%zu bytes)\n", want);
        return false;
    }
    free(osd_bitmap_data_);
    free(osd_bitmap_back_);
    osd_bitmap_data_ = a;
    osd_bitmap_back_ = b;
    osd_bitmap_capacity_ = want;
    return true;
}

// 【P3.3 频谱 OSD】频谱条位图（左下角，距底 14px）
void SubtitleRenderer::renderSpectrum(const float* bars, int n_bars, int video_width) {
    static constexpr int SPEC_H = 64;   // 位图高
    // 底部偏移：14px（原 P3.4 底部进度条条带 10px + 间隙 4，条带已移除但保留
    // 相对底边距；gl_render_spectrum 同值对齐）
    if (!bars || n_bars <= 0 || video_width <= 0) {
        spectrum_bitmap_width_ = 0;
        spectrum_bitmap_height_ = 0;
        return;
    }
    int w = video_width / 3;
    if (w < 240) w = 240;
    if (w > video_width) w = video_width;

    size_t need = (size_t)w * SPEC_H * 4;
    if (spectrum_bitmap_capacity_ < need) {
        free(spectrum_bitmap_data_);
        spectrum_bitmap_data_ = (unsigned char*)malloc(need);
        if (!spectrum_bitmap_data_) {
            spectrum_bitmap_capacity_ = 0;
            spectrum_bitmap_width_ = 0;
            spectrum_bitmap_height_ = 0;
            return;
        }
        spectrum_bitmap_capacity_ = need;
    }
    unsigned char* dst = spectrum_bitmap_data_;
    memset(dst, 0, need);  // 全透明背景

    // 条形布局：条宽占 70%，间隙 30%（半透明底衬增强可读性）
    float slot = (float)w / n_bars;
    int bar_w = (int)(slot * 0.7f);
    if (bar_w < 2) bar_w = 2;

    // 半透明底衬（低透明黑，弱化背景干扰）
    for (int y = 0; y < SPEC_H; y++) {
        unsigned char* row = dst + (size_t)y * w * 4;
        for (int x = 0; x < w; x++) {
            row[(size_t)x * 4 + 3] = 90;   // A=90，RGB 保持 0
        }
    }

    for (int b = 0; b < n_bars; b++) {
        float v = bars[b];
        if (v < 0.0f) v = 0.0f;
        if (v > 1.0f) v = 1.0f;
        int h = (int)(v * (SPEC_H - 2));
        int x0 = (int)(b * slot);
        if (x0 + bar_w > w) bar_w = w - x0;
        // 低→高：绿(80,200,80) → 黄(230,200,60) → 红(230,90,60)
        for (int y = 0; y < h; y++) {
            float t = (SPEC_H > 1) ? (float)y / (SPEC_H - 1) : 0.0f;  // 0=底 1=顶
            unsigned char r, g, bl;
            if (t < 0.6f) {
                float k = t / 0.6f;
                r = (unsigned char)(80 + k * 150);
                g = (unsigned char)(200 - k * 0);
                bl = (unsigned char)(80 - k * 20);
            } else {
                float k = (t - 0.6f) / 0.4f;
                r = (unsigned char)(230);
                g = (unsigned char)(200 - k * 110);
                bl = (unsigned char)(60);
            }
            unsigned char* row = dst + (size_t)(SPEC_H - 1 - y) * w * 4;
            for (int x = x0; x < x0 + bar_w && x < w; x++) {
                unsigned char* p = row + (size_t)x * 4;
                p[0] = r; p[1] = g; p[2] = bl; p[3] = 235;
            }
        }
    }
    spectrum_bitmap_width_ = w;
    spectrum_bitmap_height_ = SPEC_H;
}

// 【OpenGL OSD】渲染OSD到位图（供OpenGL使用）
void SubtitleRenderer::renderOsdToTexture(SDL_Renderer* renderer, int video_width, int video_height) {
    // 【复审修复】与 addOsdEvent（可能来自 demux 线程）互斥
    std::lock_guard<std::recursive_mutex> lk(osd_mu_);
    // 【R-P3】原来这句只认 "gl"，于是 `--backend d3d11` 下顶栏**整层不合成**
    //（位图尺寸被置 0，管线拿不到东西可画，症状只是"没有 OSD"，不报任何错）。
    // 判据收进 render_backend.h，GPU 分层合成两条路都算。
    if (!jishi::render::gpuComposeActive()) {
        return;
    }

    // 【修改321】纯视频比色门禁用：MNP_OSD=0 关闭 OSD 合成，避免顶栏
    // 随启动 OSD 的生存期进入或离开截图，把视频层的像素差读成后端偏差。
    static const bool osd_disabled = [] {
        const char* s = mnp_env("MNP_OSD");
        return s && s[0] == '0';
    }();
    if (osd_disabled) {
        osd_bitmap_width_ = 0;
        osd_bitmap_height_ = 0;
        osd_dirty_ = true;
        return;
    }

    bool stats_active = !stats_text_.empty();  // 【P3.4】统计常驻时顶栏不随 OSD 过期消失

    if (osd_expire_time_ms_ == 0 && !stats_active) {
        // 【蓝图 1.3】不再释放：仅置无效尺寸，管线据此跳过上传；缓冲保留复用
        osd_bitmap_width_ = 0;
        osd_bitmap_height_ = 0;
        osd_dirty_ = true;
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long current_time_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    if (current_time_ms > osd_expire_time_ms_) {
        // 【需求修复 2026-10-17】OSD 过期：图标+时间+音量条必须清除，FPS 常驻。
        //   · 无 FPS → 整个顶栏消失（width=0）
        //   · 有 FPS → 重合成"纯 FPS 顶栏"（无图标无时间无音量条）
        // 【音量修复】had_osd 必须包含 current_volume_index_（音量 OSD 的激活
        // 标志是音量档位而非 type），且过期时同步清档位——否则音量条冻结在
        // 位图上永不消失，且冻结态 osd_dirty_=false 会短路后续 vol_changed
        // 检测 → "按好几次音量键才更新"。
        const bool had_osd = (current_osd_type_ != OSD_NONE) ||
                             !current_time_text_.empty() ||
                             !status_bar_text_.empty() ||
                             (current_volume_index_ >= 0);
        osd_expire_time_ms_ = 0;
        if (had_osd) {
            // 真有事件要清：清字段并置脏，落到下方合成"纯统计顶栏"
            current_osd_type_ = OSD_NONE;
            current_volume_index_ = -1;
            current_time_text_.clear();
            // 【R3】未分类文本同样要过期清除，否则文字冻结在顶栏（脏区检测会认为没变化）
            status_bar_text_.clear();
            status_texture_pixels_.clear();
            if (status_texture_) {
                SDL_DestroyTexture(status_texture_);
                status_texture_ = nullptr;
            }
            osd_dirty_ = true;
        }
        // 【修改348】不能在这里对 !had_osd 直接 return：OSD 过期后 osd_expire_time_ms_=0，
        // 之后每一帧都会进这个分支，旧实现会把 setVideoSize/统计更新置的脏标志
        // 一律清掉并返回 ⇒ 窗口拉宽/最大化后 OSD 要等下一次按键（showOsd）才重排，
        // 500ms 的 FPS/码率更新也被冻住。改为交给下面的 need 判据统一决定。
        if (!stats_active) {
            osd_bitmap_width_ = 0;
            osd_bitmap_height_ = 0;
            return;
        }
    }
    
    // 【性能对打 2026-10-17】脏区跳过：统计/时间文本 500ms 才变一次、图标随
    // showOsd 事件才变——内容未变时直接复用 front 缓冲，跳过全幅重合成
    // （线程画像实测该层占渲染线程 ~32% CPU，是"硬解打不过 mpv 软解"的主因）
    {
        const bool stats_dirty = stats_active &&
            (stats_texture_pixels_.empty() ||
             (current_time_ms - last_stats_update_ms_) > 500);
        const bool time_dirty = !current_time_text_.empty() &&
            (time_texture_pixels_.empty() ||
             (current_time_ms - last_time_update_ms_) > TIME_UPDATE_INTERVAL_MS);
        const bool type_changed = (current_osd_type_ != last_composed_osd_type_);
        // 【时钟/音量修复】时间文本与音量档位变化必须触发重合成，
        // 否则音量键 OSD 不显示、顶栏时钟冻结（首版漏检的两项）
        const bool text_changed = (current_time_text_ != last_composed_time_text_);
        const bool vol_changed = (current_volume_index_ != last_composed_volume_index_);
        // 【R3】未分类原文变化也必须重合成（长/短串换成同一条分类不命中的串时，
        // type/时间/档位三个量都没动，只有这一项能把它揪出来）
        const bool status_changed = (status_bar_text_ != last_composed_status_text_);
        // 【修改347】输出尺寸变化也算脏：窗口拉宽/最大化后 video_width 变了，
        // 若此时内容没变（统计 500ms 未到、暂停态），旧位图会被按新宽度画出
        // ——GL 侧表现为"上屏只有旧宽那一条、右边没铺满"（用户实测）。
        const bool size_changed = (osd_bitmap_width_ != video_width ||
                                   osd_bitmap_height_ != statusBarHeight());
        const bool need = osd_dirty_ || stats_dirty || time_dirty ||
                          type_changed || text_changed || vol_changed || status_changed ||
                          size_changed;
        if (!need) {
            osd_dirty_ = false;   // front 缓冲内容仍有效，GL 侧跳过重新上传
            return;
        }
    }

    // 【蓝图 1.5】确有 OSD 要画：按需初始化（libass/FreeType/OSD 预渲染纹理）
    if (!ensureInitialized()) {
        return;
    }
    
    // 【更新时间纹理和像素（如果需要）
    if (!current_time_text_.empty()) {
        if (time_texture_pixels_.empty() || (current_time_ms - last_time_update_ms_) > TIME_UPDATE_INTERVAL_MS) {
            if (time_texture_) {
                SDL_DestroyTexture(time_texture_);
                time_texture_ = nullptr;
            }
            int w = 0, h = 0;
            time_texture_ = renderTextToTexture(current_time_text_, 1, -1, &time_texture_pixels_, &w, &h);
            if (!time_texture_pixels_.empty()) {
                osd_time_width_ = w;
                osd_time_height_ = h;
                last_time_update_ms_ = current_time_ms;
            }
        }
    }
    
    // 1. 【蓝图 1.3】从双缓冲池取后缓冲（容量不足才扩容，稳态 0 分配）
    int bitmap_width = video_width;
    int bitmap_height = statusBarHeight();
    
    int buffer_size = bitmap_width * bitmap_height * 4;
    if (!ensureOsdBitmapCapacity((size_t)buffer_size)) {
        osd_bitmap_width_ = 0;
        osd_bitmap_height_ = 0;
        return;
    }
    unsigned char* dst = osd_bitmap_back_;
    
    // 2. 绘制状态栏背景（半透明黑色）
    for (int y = 0; y < bitmap_height; y++) {
        for (int x = 0; x < bitmap_width; x++) {
            int idx = (y * bitmap_width + x) * 4;
            dst[idx + 0] = 0;
            dst[idx + 1] = 0;
            dst[idx + 2] = 0;
            dst[idx + 3] = 180;
        }
    }
    
    // 3. 渲染图标/音量到缓冲区（同时记下这一档图标的真实宽度，供时间定位）
    int icon_y = (statusBarHeight() - osd_static_height_) / 2;
    int cur_icon_width = 0;
    
    if (current_osd_type_ == OSD_PLAY && !play_texture_pixels_.empty()) {
        cur_icon_width = play_texture_width_;
        blendPixelsToBuffer(play_texture_pixels_, play_texture_width_, play_texture_height_,
                          dst, bitmap_width, bitmap_height, 30, icon_y);
    } else if (current_osd_type_ == OSD_PAUSE && !pause_texture_pixels_.empty()) {
        cur_icon_width = pause_texture_width_;
        blendPixelsToBuffer(pause_texture_pixels_, pause_texture_width_, pause_texture_height_,
                          dst, bitmap_width, bitmap_height, 30, icon_y);
    } else if (current_osd_type_ == OSD_MUTE && !mute_texture_pixels_.empty()) {
        cur_icon_width = mute_texture_width_;
        blendPixelsToBuffer(mute_texture_pixels_, mute_texture_width_, mute_texture_height_,
                          dst, bitmap_width, bitmap_height, 30, icon_y);
    } else if (current_volume_index_ >= 0 && current_volume_index_ < MAX_VOLUME_LEVELS && !volume_texture_pixels_[current_volume_index_].empty()) {
        cur_icon_width = volume_texture_width_[current_volume_index_];
        blendPixelsToBuffer(volume_texture_pixels_[current_volume_index_], volume_texture_width_[current_volume_index_], volume_texture_height_[current_volume_index_],
                          dst, bitmap_width, bitmap_height, 30, icon_y);
    }
    
    // 4. 渲染时间文本到缓冲区（紧贴当前图标右边缘 + 一个小间隙）
    // osd_static_width_ 是"所有图标的最大宽度"（音量图标含百分比后远宽于
    // ▶/▮▮），拿它定位会让暂停态时间被推到音量图标宽度之后，中间空一大段。
    if (!current_time_text_.empty() && !time_texture_pixels_.empty()) {
        const int time_gap = cur_icon_width > 0 ? std::max(4, osdFontSize() / 6) : 0;
        int time_y = (statusBarHeight() - osd_time_height_) / 2;
        blendPixelsToBuffer(time_texture_pixels_, osd_time_width_, osd_time_height_,
                          dst, bitmap_width, bitmap_height,
                          30 + cur_icon_width + time_gap, time_y);
    }

    // 4.6 【R3 接线 2026-10-20】分类器五类都不命中时，把 OSD 原文本身画进顶栏。
    // 为什么判据要盯这一条：产品有二十多处 showOsd 发的串不命中"音量/静音/播放/
    // 暂停/时间"任何一类（"字幕: …"、"下一曲"、"全屏"、"缩放: …"、"A-B: …"、
    // "音轨: …"、"网络中断，重连中…"、"已截图: …"、"音频设备: …"），未命中分支
    // 只把状态清空 ⇒ 按键后屏幕上**一个像素都不变**，用户看到的是一次彻底无反馈的操作。
    // 只在"没有别的图层"时画原文，避免与图标/时间文本重复表达同一条信息。
    const bool no_other_element = (current_osd_type_ == OSD_NONE) &&
                                  (current_volume_index_ < 0) &&
                                  current_time_text_.empty();
    if (no_other_element && !status_bar_text_.empty()) {
        if (status_bar_text_ != last_composed_status_text_ || status_texture_pixels_.empty()) {
            if (status_texture_) {
                SDL_DestroyTexture(status_texture_);
                status_texture_ = nullptr;
            }
            int w = 0, h = 0;
            status_texture_ = renderTextToTexture(status_bar_text_, 1, -1,
                                                  &status_texture_pixels_, &w, &h);
            status_width_ = w;
            status_height_ = h;
        }
        if (!status_texture_pixels_.empty()) {
            int sy = (statusBarHeight() - status_height_) / 2;
            blendPixelsToBuffer(status_texture_pixels_, status_width_, status_height_,
                              dst, bitmap_width, bitmap_height, 30, sy);
        }
    }

    // 4.5 【P3.4】性能统计文本（右侧；500ms 节流重渲）
    if (stats_active) {
        if (stats_texture_pixels_.empty() ||
            (current_time_ms - last_stats_update_ms_) > 500) {
            if (stats_texture_) {
                SDL_DestroyTexture(stats_texture_);
                stats_texture_ = nullptr;
            }
            int w = 0, h = 0;
            stats_texture_ = renderTextToTexture(stats_text_, 1, -1,
                                                 &stats_texture_pixels_, &w, &h);
            if (!stats_texture_pixels_.empty()) {
                stats_width_ = w;
                stats_height_ = h;
                last_stats_update_ms_ = current_time_ms;
            }
        }
        if (!stats_texture_pixels_.empty()) {
            int sx = bitmap_width - stats_width_ - 20;
            int sy = (statusBarHeight() - stats_height_) / 2;
            blendPixelsToBuffer(stats_texture_pixels_, stats_width_, stats_height_,
                              dst, bitmap_width, bitmap_height, sx, sy);
        }
    }
    
    // 5. 交换双缓冲：前缓冲（消费者读取）指向刚组合完的数据；
    //    后缓冲变为上一帧内容（下次覆写）——GPU 上传期间前驱帧数据仍可读
    unsigned char* tmp = osd_bitmap_data_;
    osd_bitmap_data_ = dst;
    osd_bitmap_back_ = tmp;

    osd_bitmap_width_ = bitmap_width;
    osd_bitmap_height_ = bitmap_height;
    osd_dirty_ = false;                    // 本次已合成，进入干净态
    osd_upload_pending_ = true;            // 【语义勘误】新位图待 GL 上传
    last_composed_osd_type_ = current_osd_type_;
    last_composed_volume_index_ = current_volume_index_;
    last_composed_time_text_ = current_time_text_;
    last_composed_status_text_ = status_bar_text_;
}

}}
