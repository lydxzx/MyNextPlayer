// 字幕渲染段：ASS 帧渲染、位图合成、纹理上传与资源释放。
// 从 subtitle_renderer.cpp 迁出，解析/轨道/样式仍留在原文件。
#include "subtitle_renderer.h"
#include "render/ass_image_bytes.h"   // ASS 颜色→SDL 纹理字节/格式（R/B 置换修复）
#include "util/log.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <vector>

#include <SDL2/SDL.h>

extern "C" {
#include <ass/ass.h>
}

namespace jishi { namespace render {

void SubtitleRenderer::render(double current_time) {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    // 字幕延迟：正延迟=字幕延后显示（渲染时间轴后移）
    double delayed_time = current_time - subtitle_delay_;

    // 无字幕且无 OSD 活动时完全跳过（libass 保持未初始化）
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
    applySubtitleFrame();   /* 字幕坐标系与 OSD 的窗口坐标系分家，见 setSubtitleFrameSize */

    // 转换时间为毫秒（字幕轨用延迟后的时间轴；OSD 走实时钟不受影响）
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

    // BGRA 合成缓冲复用（成员，容量按需增长）：字幕变化帧合成 0 分配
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

                // libass ASS_Image::color 实测位序 0xRRGGBBAA（复核：旧注释所写
                // 0xAABBGGRR 不成立；R=>>24 G=>>16 B=>>8 与 GL/D3D11/VK 路径一致）。
                // 像素按 SDL 纹理内存序 B,G,R,A 写入；纹理格式见 ass_image_bytes.h 的
                // kAssSdlTextureFormat，两者必须配对（旧实现写 B,G,R,A 却建 ABGR8888 纹理
                // ⇒ 软件 SDL 路径彩色字幕 R/B 互换）。
                unsigned char px[4];
                assImageToSdlBytes(img->color, alpha, px);
                bgra_buffer[dst_idx + 0] = px[0];  // Blue
                bgra_buffer[dst_idx + 1] = px[1];  // Green
                bgra_buffer[dst_idx + 2] = px[2];  // Red
                bgra_buffer[dst_idx + 3] = px[3];  // Alpha (coverage)
            }
        }
    }

    // 如果需要保存像素，转换为RGBA并保存
    if (out_pixels != nullptr) {
        // 与上方合成缓冲同一口径：先转 size_t 再相乘。int 相乘在 8K 以上
        // 字幕画布（7680×4320×4 = 132M 仍在范围内）之后会翻负，属隐患。
        const size_t px_count = static_cast<size_t>(width) * static_cast<size_t>(height);
        out_pixels->resize(px_count * 4);
        for (size_t i = 0; i < px_count; ++i) {
            const size_t idx = i * 4;
            (*out_pixels)[idx + 0] = bgra_buffer[idx + 2];  // R
            (*out_pixels)[idx + 1] = bgra_buffer[idx + 1];  // G
            (*out_pixels)[idx + 2] = bgra_buffer[idx + 0];  // B
            (*out_pixels)[idx + 3] = bgra_buffer[idx + 3];  // A
        }
    }

    // 只有有SDL渲染器时才创建SDL纹理
    if (sdl_renderer_) {
        // 尺寸匹配时复用纹理就地全量更新，避免每变帧销毁/重建 GPU 资源
        // （SDL_UpdateTexture 全量覆盖所有像素，无残影风险；仅尺寸变化才重建）
        Uint32 tex_fmt = 0;
        int tex_access = 0, tex_w = 0, tex_h = 0;
        bool reusable = texture &&
                        SDL_QueryTexture(texture, &tex_fmt, &tex_access, &tex_w, &tex_h) == 0 &&
                        tex_fmt == kAssSdlTextureFormat &&
                        tex_w == width && tex_h == height;
        if (!reusable) {
            if (texture) {
                SDL_DestroyTexture(texture);
                texture = nullptr;
            }
            texture = SDL_CreateTexture(sdl_renderer_,
                                        kAssSdlTextureFormat,  // 小端内存 B,G,R,A（与写入序配对）
                                        SDL_TEXTUREACCESS_STREAMING,
                                        width, height);
            if (!texture) {
                MNP_LOGE_STREAM_ERR("Subtitle", "subtitle.texture.create_failed sdl_error=" << SDL_GetError());
                return;
            }
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND);
        }

        // 更新纹理数据
        SDL_UpdateTexture(texture, nullptr, bgra_buffer.data(), width * 4);
    }
}

void SubtitleRenderer::renderTo(SDL_Renderer* renderer, int video_width, int video_height) {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    if (!renderer) {
        return;
    }

    // SW 路径的 OSD/字幕纹理来自预渲染，按需初始化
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
            bar_rect.y = 0;  // 从底部移到顶部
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
                icon_rect.y = (statusBarHeight() - icon_height) / 2;  // 垂直居中（相对于顶部状态栏）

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
                    time_rect.y = (statusBarHeight() - osd_time_height_) / 2;  // 垂直居中（相对于顶部状态栏）

                    SDL_RenderCopy(renderer, time_texture_, nullptr, &time_rect);
                }
            }

            // 【接线】SW 路径与 GL 位图路径同一条规则：分类不命中时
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
            // 状态文本纹理同样要销毁，否则下一条同位置的文字会复用旧图
            if (status_texture_) {
                SDL_DestroyTexture(status_texture_);
                status_texture_ = nullptr;
                status_width_ = 0;
                status_height_ = 0;
            }
        }
    }
}

void SubtitleRenderer::cleanup() {
    std::lock_guard<std::recursive_mutex> lk(sub_mu_);
    ++subtitle_request_gen_;   // 清理后禁止在途激活再碰 ass_library_
    // 位图双缓冲池 / 频谱池是 malloc 裸块，与 libass 是否初始化无关：先释放，
    // 避免"未走 libass 初始化但池已扩容"这条析构路径漏 free 裸块。
    if (osd_bitmap_data_) {
        free(osd_bitmap_data_);
        osd_bitmap_data_ = nullptr;
        --pool_live_blocks_;
    }
    if (osd_bitmap_back_) {
        free(osd_bitmap_back_);
        osd_bitmap_back_ = nullptr;
        --pool_live_blocks_;
    }
    osd_bitmap_capacity_ = 0;
    osd_bitmap_width_ = 0;
    osd_bitmap_height_ = 0;
    if (spectrum_bitmap_data_) {
        free(spectrum_bitmap_data_);
        spectrum_bitmap_data_ = nullptr;
    }
    spectrum_bitmap_capacity_ = 0;
    spectrum_bitmap_width_ = 0;
    spectrum_bitmap_height_ = 0;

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

    // 未分类 OSD 原文的纹理与像素缓存
    if (status_texture_) {
        SDL_DestroyTexture(status_texture_);
        status_texture_ = nullptr;
    }
    status_texture_pixels_.clear();
    status_width_ = 0;
    status_height_ = 0;

    // 性能统计文本纹理（与 status/time 同属动态层，此前漏销毁 ⇒ 退出时泄漏一张 SDL 纹理）
    if (stats_texture_) {
        SDL_DestroyTexture(stats_texture_);
        stats_texture_ = nullptr;
    }
    stats_texture_pixels_.clear();
    stats_width_ = 0;
    stats_height_ = 0;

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

    // 重置懒初始化标志（cleanup 后可再次按需初始化）
    initialized_ = false;
}

}}  // namespace jishi::render
