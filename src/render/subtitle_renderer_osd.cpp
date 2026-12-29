#include "subtitle_renderer.h"
#include "core/config/mnp_env.h"
#include "util/log.h"
#include "render/render_backend.h"  // "哪个后端在合成"的唯一判据
#include "pipeline/startup_probe.h"  // 【启动分段计时】字体栈初始化细分
#include <iostream>
#include <fstream>
#include <sstream>
#include <cstring>
#include <cstdlib>
#include <cmath>
#include <chrono>
#include "core/config/config.h"  // 样式覆盖 config 兜底
#include "core/embedded_font.h"  // 图标字形兜底字体（构建期内嵌，不读外部 .ttf）

extern "C" {
    #include <SDL2/SDL.h>
}

namespace {

bool isAsciiOnly(const std::string& text) {
    for (unsigned char c : text) {
        if (c >= 0x80) return false;
    }
    return true;
}

}  // namespace

namespace jishi { namespace render {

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
    // 【接线】这条文本现在真的是读取对象：分类器五类都不命中时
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
        // 准入条件从"分隔符字面量"换成**结构判据**：含 ':' 且去掉前导空格之后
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
        MNP_LOGW_ERR("Subtitle", "osd.text_parse_failed text=%s", text.c_str());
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
    // 未分类原文也要清——它是顶栏的一个绘制对象，只清图标/时间会留下残字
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
    // 方形象限：高度取 OSD 字号（1080p=54px），3×3 超采样抗锯齿。
    // 与文字同口径：白色图标外圈加不透明黑描边（紧贴图形边缘，无矩形底），
    // 这样亮背景上图标也不会糊成一片。纹理四周各加 outline_px 像素留边。
    const int size = osdFontSize();
    const int outline_px = std::max(2, size / 16);
    std::vector<uint8_t> base((size_t)size * size, 0);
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
            if (hit > 0) {
                base[(size_t)y * size + x] = (uint8_t)(hit * 255 / 9);
            }
        }
    }

    width = size + outline_px * 2;
    height = size + outline_px * 2;
    pixels.assign((size_t)width * height * 4, 0);
    const int r2 = outline_px * outline_px + outline_px * (outline_px - 1);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const int bx = x - outline_px;
            const int by = y - outline_px;
            const size_t out_idx = ((size_t)y * width + x) * 4;
            uint8_t white_a = 0;
            if (bx >= 0 && bx < size && by >= 0 && by < size) {
                white_a = base[(size_t)by * size + bx];
            }
            if (white_a > 0) {
                pixels[out_idx + 0] = 255;
                pixels[out_idx + 1] = 255;
                pixels[out_idx + 2] = 255;
                pixels[out_idx + 3] = white_a;
                continue;
            }
            uint8_t border_a = 0;
            for (int dy = -outline_px; dy <= outline_px; ++dy) {
                const int ny = by + dy;
                if (ny < 0 || ny >= size) continue;
                for (int dx = -outline_px; dx <= outline_px; ++dx) {
                    if (dx * dx + dy * dy > r2) continue;
                    const int nx = bx + dx;
                    if (nx < 0 || nx >= size) continue;
                    const uint8_t a = base[(size_t)ny * size + nx];
                    if (a > border_a) border_a = a;
                }
            }
            if (border_a > 0) {
                pixels[out_idx + 3] = border_a;  // RGB=0：不透明黑描边
            }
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
        MNP_LOGE_ERR("Subtitle", "osd.texture_create_failed sdl_error=%s", SDL_GetError());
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
        MNP_LOGE_ERR("Subtitle", "osd.event_alloc_failed reason=prerender_aborted");
        return;
    }
    
    // 【用户反馈】OSD 播放/暂停去掉中文只留图标；音量保留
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
SDL_Texture* SubtitleRenderer::renderTextToTexture(const std::string& text, int position, int temp_event_id, std::vector<uint8_t>* out_pixels, int* out_width, int* out_height, int font_px_override) {
    if (!osd_track_ || !ass_renderer_) {
        return nullptr;
    }
    
    // 查找样式（【根因修复】样式已由内嵌 ASS 模板定义，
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
        MNP_LOGE_ERR("Subtitle", "osd.style_missing style=%s", style_name.c_str());
        return nullptr;
    }

    // 动态字号（状态栏坐标系语义）：本函数在下方把 frame/PlayRes 同步为
    // (video_width_, statusBarHeight())，FontSize 即实际像素高。
    // 用 osdFontSize()（窗口高 5%，28~80px）——昨日验证过的相对尺寸，
    // 4K/1080p/720p 下观感比例一致（用户实测校准）。
    //
    // mpv 风格 OSD（用户实测口径）：白字直接叠在视频上，黑色不透明描边
    // 紧贴每个字形边缘，不再画四方形底衬；不透明黑边在亮/杂背景上都能
    // 看清文字，又不遮挡成块画面。描边宽度随字号缩放（54px→3px，28px→2px），
    // 只在本函数渲染期间借用样式，退出前复原，避免影响控制条文字。
    ASS_Style* osd_style = &osd_track_->styles[osd_style_index];
    const auto saved_outline = osd_style->Outline;
    const auto saved_border_style = osd_style->BorderStyle;
    const auto saved_shadow = osd_style->Shadow;
    const auto saved_outline_color = osd_style->OutlineColour;
    const auto saved_back_color = osd_style->BackColour;
    {
        // font_px_override：统计行信息更长，用略小字号（仍按窗口比例）保证单行不超宽度；
        // 其它调用点不传则沿用 osdFontSize()。
        const int font_size = font_px_override > 0 ? font_px_override : osdFontSize();
        if (osd_style->FontSize != (double)font_size) {
            osd_style->FontSize = font_size;
        }
        osd_style->BorderStyle = 1;            // outline + shadow 模式
        osd_style->Outline = std::max(2, font_size / 16);
        osd_style->Shadow = 0;
        osd_style->OutlineColour = 0x00000000u;  // 不透明黑描边（ASS: 00 alpha）
        osd_style->BackColour = 0xFF000000u;     // 透明底（无矩形背景）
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
    
    // 【回归修复】event 时间基准：恢复 Start=0（昨日 Linux 验证过），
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

    // 调用 libass 渲染——【缩放修复】frame 与 PlayRes **同步**为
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

    // 复原 OSD_Corner 样式：控制条 renderTextImage 共用此样式，不能继承描边状态。
    osd_style->Outline = saved_outline;
    osd_style->BorderStyle = saved_border_style;
    osd_style->Shadow = saved_shadow;
    osd_style->OutlineColour = saved_outline_color;
    osd_style->BackColour = saved_back_color;

    // 恢复字幕坐标系（视频尺寸）
    applySubtitleFrame();   /* 字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */
    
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

// 控制条文字位图：与 OSD 同源（libass + 同一 ASS 样式/字体），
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
    // R1-S2 b：进入前保存 OSD_Corner 样式字号，退出（含 alloc 失败早返）后复位——
    // 本函数只借用样式渲染控制条文字，不得把临时字号留在 OSD 轨道上（否则下次
    // 顶栏合成前字号一直是本次 font_px，而不是 osdFontSize() 基线）。
    const double saved_font_size = osd_track_->styles[style_index].FontSize;
    osd_track_->styles[style_index].FontSize = (double)font_px;
    osd_track_->PlayResX = frame_w;
    osd_track_->PlayResY = frame_h;
    ass_set_frame_size(ass_renderer_, frame_w, frame_h);

    const int event_id = ass_alloc_event(osd_track_);
    if (event_id < 0) {
        osd_track_->styles[style_index].FontSize = saved_font_size;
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
    osd_track_->styles[style_index].FontSize = saved_font_size;
    applySubtitleFrame();   // 恢复字幕坐标系（视频尺寸）
    return ok;
}

double SubtitleRenderer::osdStyleFontSize() const {
    if (!osd_track_) return -1.0;
    for (int i = 0; i < osd_track_->n_styles; ++i) {
        if (osd_track_->styles[i].Name &&
            strcmp(osd_track_->styles[i].Name, "OSD_Corner") == 0) {
            return osd_track_->styles[i].FontSize;
        }
    }
    return -1.0;
}

// 单像素 straight-alpha 合成。GPU 覆盖层按 GL_SRC_ALPHA / ONE_MINUS_SRC_ALPHA
// 混合，缓冲区必须保存未预乘 RGB；旧实现直接输出 r*fa，半透明文字边缘会被
// GPU 再乘一次 alpha 变暗。这里统一按 "over" 公式还原 straight RGB。
static void blendPixelToBuffer(uint8_t* dst_buffer, size_t dst_idx,
                               uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (a == 0) return;
    const uint8_t bg_r = dst_buffer[dst_idx + 0];
    const uint8_t bg_g = dst_buffer[dst_idx + 1];
    const uint8_t bg_b = dst_buffer[dst_idx + 2];
    const uint8_t bg_a = dst_buffer[dst_idx + 3];
    const float fa = a / 255.0f;
    const float fbg_a = bg_a / 255.0f;
    const float out_a = fa + fbg_a * (1.0f - fa);
    if (out_a <= 0.0f) return;
    dst_buffer[dst_idx + 0] =
        (uint8_t)((r * fa + bg_r * fbg_a * (1.0f - fa)) / out_a + 0.5f);
    dst_buffer[dst_idx + 1] =
        (uint8_t)((g * fa + bg_g * fbg_a * (1.0f - fa)) / out_a + 0.5f);
    dst_buffer[dst_idx + 2] =
        (uint8_t)((b * fa + bg_b * fbg_a * (1.0f - fa)) / out_a + 0.5f);
    dst_buffer[dst_idx + 3] = (uint8_t)(255.0f * out_a + 0.5f);
}

// 辅助函数：将像素混合到RGBA缓冲区
void blendPixelsToBuffer(const std::vector<uint8_t>& src_pixels, int src_w, int src_h,
                         uint8_t* dst_buffer, int dst_w, int dst_h,
                         int dst_x, int dst_y) {
    for (int row = 0; row < src_h; row++) {
        for (int col = 0; col < src_w; col++) {
            int src_idx = (row * src_w + col) * 4;
            uint8_t a = src_pixels[src_idx + 3];
            if (a == 0) continue;

            int dst_col = dst_x + col;
            int dst_row = dst_y + row;
            if (dst_col < 0 || dst_col >= dst_w || dst_row < 0 || dst_row >= dst_h) {
                continue;
            }
            const size_t dst_idx = ((size_t)dst_row * dst_w + dst_col) * 4;
            blendPixelToBuffer(dst_buffer, dst_idx,
                               src_pixels[src_idx + 0], src_pixels[src_idx + 1],
                               src_pixels[src_idx + 2], a);
        }
    }
}

// OSD 位图双缓冲池：容量按需增长（1.5 倍步进），帧间复用。
// OSD 显示/隐藏/过期都不释放缓冲，稳态下 OSD 路径 0 分配。
namespace {
// 逐帧重复的错误限流（AGENTS 规则 4/7）：同一失败首 3 条照发，其后每 30s
// 发一条带 suppressed=N 的摘要（OSD 逐帧调容量，失败会按帧重复）。
struct FrameErrGate {
    int shown = 0, sup = 0;
    unsigned long long last_ms = 0;
    // 返回 true=本条要发；*sup_out 为该条要带的 suppressed 计数（首 3 条恒 0）。
    bool pass(int* sup_out) {
        const unsigned long long now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        if (shown < 3) {
            ++shown;
            last_ms = now;
            *sup_out = 0;
            return true;
        }
        if (now - last_ms >= 30000) {
            last_ms = now;
            *sup_out = sup;
            sup = 0;
            return true;
        }
        ++sup;
        *sup_out = -1;
        return false;
    }
};
}  // namespace

bool SubtitleRenderer::osdPoolForTest(size_t bytes) {
    return ensureOsdBitmapCapacity(bytes);
}

void SubtitleRenderer::osdPoolForTestSnapshot(unsigned char** data,
                                               unsigned char** back, size_t* capacity,
                                               long long* live_blocks) const {
    if (data) *data = osd_bitmap_data_;
    if (back) *back = osd_bitmap_back_;
    if (capacity) *capacity = osd_bitmap_capacity_;
    if (live_blocks) *live_blocks = pool_live_blocks_;
}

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
    // 测试钩子：伪造第一块分配失败（默认关）；b 作为本轮新块，交失败分支兜底回收。
    if (const char* fk = mnp_env("MNP_FAKE_OSD_ALLOC_FAIL"); fk && fk[0] && fk[0] != '0') {
        a = nullptr;
    }
    if (a) ++pool_live_blocks_;
    if (b) ++pool_live_blocks_;
    if (!a || !b) {
        if (a) { free(a); --pool_live_blocks_; }
        if (b) { free(b); --pool_live_blocks_; }
        static FrameErrGate g_pool;
        int sup = -1;
        if (g_pool.pass(&sup)) {
            if (sup > 0) {
                MNP_LOGE_ERR("OSD", "pool.alloc_failed bytes=%zu suppressed=%d", want, sup);
            } else {
                MNP_LOGE_ERR("OSD", "pool.alloc_failed bytes=%zu", want);
            }
        }
        return false;
    }
    if (osd_bitmap_data_) { free(osd_bitmap_data_); --pool_live_blocks_; }
    if (osd_bitmap_back_) { free(osd_bitmap_back_); --pool_live_blocks_; }
    osd_bitmap_data_ = a;
    osd_bitmap_back_ = b;
    osd_bitmap_capacity_ = want;
    return true;
}

// 频谱条位图（左下角，距底 14px）
void SubtitleRenderer::renderSpectrum(const float* bars, int n_bars, int video_width) {
    static constexpr int SPEC_H = 64;   // 位图高
    // 底部偏移：14px（原 底部进度条条带 10px + 间隙 4，条带已移除但保留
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
    // 原来这句只认 "gl"，于是 `--backend d3d11` 下顶栏**整层不合成**
    //（位图尺寸被置 0，管线拿不到东西可画，症状只是"没有 OSD"，不报任何错）。
    // 判据收进 render_backend.h，GPU 分层合成两条路都算。
    if (!jishi::render::gpuComposeActive()) {
        return;
    }

    // 纯视频比色门禁用：MNP_OSD=0 关闭 OSD 合成，避免顶栏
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

    bool stats_active = !stats_text_.empty();  // 统计常驻时顶栏不随 OSD 过期消失

    if (osd_expire_time_ms_ == 0 && !stats_active) {
        // 不再释放：仅置无效尺寸，管线据此跳过上传；缓冲保留复用
        osd_bitmap_width_ = 0;
        osd_bitmap_height_ = 0;
        osd_dirty_ = true;
        return;
    }

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    long long current_time_ms = ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    if (current_time_ms > osd_expire_time_ms_) {
        // 【需求修复】OSD 过期：图标+时间+音量条必须清除，FPS 常驻。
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
            // 未分类文本同样要过期清除，否则文字冻结在顶栏（脏区检测会认为没变化）
            status_bar_text_.clear();
            status_texture_pixels_.clear();
            if (status_texture_) {
                SDL_DestroyTexture(status_texture_);
                status_texture_ = nullptr;
            }
            osd_dirty_ = true;
        }
        // 不能在这里对 !had_osd 直接 return：OSD 过期后 osd_expire_time_ms_=0，
        // 之后每一帧都会进这个分支，旧实现会把 setVideoSize/统计更新置的脏标志
        // 一律清掉并返回 ⇒ 窗口拉宽/最大化后 OSD 要等下一次按键（showOsd）才重排，
        // 500ms 的 FPS/码率更新也被冻住。改为交给下面的 need 判据统一决定。
        if (!stats_active) {
            osd_bitmap_width_ = 0;
            osd_bitmap_height_ = 0;
            return;
        }
    }
    
    // 【性能对打】脏区跳过：统计/时间文本 500ms 才变一次、图标随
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
        // 未分类原文变化也必须重合成（长/短串换成同一条分类不命中的串时，
        // type/时间/档位三个量都没动，只有这一项能把它揪出来）
        const bool status_changed = (status_bar_text_ != last_composed_status_text_);
        // 输出尺寸变化也算脏：窗口拉宽/最大化后 video_width 变了，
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

    // 确有 OSD 要画：按需初始化（libass/FreeType/OSD 预渲染纹理）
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
    
    // 1. 从双缓冲池取后缓冲（容量不足才扩容，稳态 0 分配）
    int bitmap_width = video_width;
    int bitmap_height = statusBarHeight();
    
    // 容量/下标按 size_t 计算：宽高为 int，极端超宽窗口下 int 乘积可能回绕；
    // 现实上限内新旧口径数值一致（size_t 提升后乘法按无符号 64 位完成）。
    const size_t buffer_size =
        (size_t)bitmap_width * (size_t)bitmap_height * 4;
    if (!ensureOsdBitmapCapacity(buffer_size)) {
        osd_bitmap_width_ = 0;
        osd_bitmap_height_ = 0;
        return;
    }
    unsigned char* dst = osd_bitmap_back_;
    
    // 2. 透明底：文字/图标直接叠在视频上，黑色不透明描边包住字形边缘，
    //    不再铺整行或内容块的四方形黑底（mpv OSD 风格）
    std::memset(dst, 0, buffer_size);

    const int side_margin = 30;

    // 3. 图标 / 音量 / 时间：直接叠加，不画矩形底衬
    const std::vector<uint8_t>* icon_pixels = nullptr;
    int icon_w = 0, icon_h = 0;
    if (current_osd_type_ == OSD_PLAY && !play_texture_pixels_.empty()) {
        icon_pixels = &play_texture_pixels_;
        icon_w = play_texture_width_;
        icon_h = play_texture_height_;
    } else if (current_osd_type_ == OSD_PAUSE && !pause_texture_pixels_.empty()) {
        icon_pixels = &pause_texture_pixels_;
        icon_w = pause_texture_width_;
        icon_h = pause_texture_height_;
    } else if (current_osd_type_ == OSD_MUTE && !mute_texture_pixels_.empty()) {
        icon_pixels = &mute_texture_pixels_;
        icon_w = mute_texture_width_;
        icon_h = mute_texture_height_;
    } else if (current_volume_index_ >= 0 && current_volume_index_ < MAX_VOLUME_LEVELS &&
               !volume_texture_pixels_[current_volume_index_].empty()) {
        icon_pixels = &volume_texture_pixels_[current_volume_index_];
        icon_w = volume_texture_width_[current_volume_index_];
        icon_h = volume_texture_height_[current_volume_index_];
    }
    const bool has_time = !current_time_text_.empty() && !time_texture_pixels_.empty();
    const int time_gap = (icon_pixels && has_time)
                             ? std::max(4, osdFontSize() / 6)
                             : 0;
    if (icon_pixels || has_time) {
        if (icon_pixels) {
            const int icon_y = (bitmap_height - icon_h) / 2;
            blendPixelsToBuffer(*icon_pixels, icon_w, icon_h,
                                dst, bitmap_width, bitmap_height,
                                side_margin, icon_y);
        }
        if (has_time) {
            const int time_x = side_margin + icon_w + time_gap;
            const int time_y = (bitmap_height - osd_time_height_) / 2;
            blendPixelsToBuffer(time_texture_pixels_, osd_time_width_, osd_time_height_,
                                dst, bitmap_width, bitmap_height, time_x, time_y);
        }
    }

    // 4.6 【接线】分类器五类都不命中时，把 OSD 原文本身画进顶栏。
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
            const int sy = (bitmap_height - status_height_) / 2;
            blendPixelsToBuffer(status_texture_pixels_, status_width_, status_height_,
                                dst, bitmap_width, bitmap_height, side_margin, sy);
        }
    }

    // 4.5 性能统计文本（右侧；只在 i 键打开时显示；500ms 节流重渲）
    if (stats_active) {
        if (stats_texture_pixels_.empty() ||
            (current_time_ms - last_stats_update_ms_) > 500) {
            if (stats_texture_) {
                SDL_DestroyTexture(stats_texture_);
                stats_texture_ = nullptr;
            }
            int w = 0, h = 0;
            // 统计行含渲染后端/丢帧/同步差/GPU 耗时等更多字段：字号取 OSD 的 2/3
            // （下限 18px），保证单行不超出顶栏宽度。
            const int stats_font_px = std::max(18, osdFontSize() * 2 / 3);
            stats_texture_ = renderTextToTexture(stats_text_, 1, -1,
                                                 &stats_texture_pixels_, &w, &h,
                                                 stats_font_px);
            if (!stats_texture_pixels_.empty()) {
                stats_width_ = w;
                stats_height_ = h;
                last_stats_update_ms_ = current_time_ms;
            }
        }
        if (!stats_texture_pixels_.empty()) {
            const int sx = std::max(0, bitmap_width - stats_width_ - side_margin);
            const int sy = (bitmap_height - stats_height_) / 2;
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
