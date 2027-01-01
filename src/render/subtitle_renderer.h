#ifndef SUBTITLE_RENDERER_H
#define SUBTITLE_RENDERER_H

extern "C" {
    #include <SDL2/SDL.h>
    #include <ass/ass.h>
    // 不再 include FreeType：本类的 ft_face_ 从未参与绘制，已整块删除
    // （文字走 libass，libass 自带字体提供者）。
}

#include <string>
#include <vector>
#include <future>
#include <mutex>
#include <cstdint>

namespace jishi { namespace render {

// libass 字幕渲染器（专业级字幕渲染）
class SubtitleRenderer {
public:
    SubtitleRenderer();
    ~SubtitleRenderer();
    
    // 初始化 libass 库和渲染器（仅记录尺寸，重活延迟到 ensureInitialized）
    bool init(int width, int height);
    
    // 懒加载：首次真正需要字幕/OSD 时才初始化 libass/FreeType/预渲染
    bool ensureInitialized();

    // GPU 路径（无 SDL_Renderer）把 libass 首渲染/OSD 预渲染放到 worker，
    // 与首帧解码/渲染重叠；ensureInitialized 会等它完成。SDL 软件路径不要调用
    // （SDL_Renderer 非线程安全）。
    void preInitAsync();
    
    // 设置 SDL Renderer（用于创建纹理）
    void setSdlRenderer(SDL_Renderer* renderer) { 
        sdl_renderer_ = renderer;
    }
    
    // 加载字幕文件（支持 SRT/ASS/SSA/VTT/MicroDVD）
    bool loadSubtitleFile(const std::string& filepath);

    // 从内存文本加载字幕（内嵌文本字幕合成 ASS 后走同一解析/渲染路径）：
    // content 支持 ASS/SRT/VTT/MicroDVD（与文件路径同一套格式判定与候选回退）；
    // display_name 为轨道显示名（不进入外挂文件注册表）。
    bool loadSubtitleMemory(const std::string& content,
                            const std::string& display_name);
    
    // 添加 OSD 文本（返回 event ID，用于后续清除）
    // position: 0=字幕上方中央（音量/Seek），1=左下角（播放/暂停）
    int addOsdEvent(const std::string& text, double current_time_sec, int duration_ms = 2000, int position = 0);
    
    // 清除所有 OSD 事件
    void clearOsdEvents();
    
    // 渲染当前时间的字幕到纹理
    void render(double current_time);
    
    // 获取渲染结果纹理（供外部使用）
    SDL_Texture* getTexture() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return subtitle_texture_;
    }
    
    // 【OpenGL 支持】获取当前帧的 ASS_Image 链表（不修改 CPU 逻辑）
    ASS_Image* getAssImageList() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return current_ass_images_;
    }
    
    // 【OpenGL OSD 支持】获取 OSD 状态信息
    enum OsdStaticType { OSD_NONE, OSD_PLAY, OSD_PAUSE, OSD_MUTE };
    int getOsdVolumeIndex() const { return current_volume_index_; }
    OsdStaticType getOsdType() const {
        std::lock_guard<std::recursive_mutex> lk(osd_mu_);
        return static_cast<OsdStaticType>(current_osd_type_);
    }
    long long getOsdExpireTime() const { return osd_expire_time_ms_; }
    int getOsdStaticWidth() const { return osd_static_width_; }
    std::string getCurrentTimeText() const { return current_time_text_; }
    // 【取证】未分类 OSD 的原文（这一条就是顶栏该显示的文字本身，
    // 判据必须能读到自己断的那个对象，而不是靠副作用反推）
    std::string getStatusBarText() const {
        std::lock_guard<std::recursive_mutex> lk(osd_mu_);
        return status_bar_text_;
    }
    
    // 【OpenGL OSD 支持】获取预渲染的OSD纹理
    SDL_Texture* getPlayTexture() const { return play_texture_; }
    SDL_Texture* getPauseTexture() const { return pause_texture_; }
    SDL_Texture* getMuteTexture() const { return mute_texture_; }
    SDL_Texture* getVolumeTexture(int index) const { 
        if (index >= 0 && index < MAX_VOLUME_LEVELS) return volume_textures_[index];
        return nullptr;
    }
    int getPlayTextureSize(int& w, int& h) const { w = play_texture_width_; h = play_texture_height_; return 0; }
    int getPauseTextureSize(int& w, int& h) const { w = pause_texture_width_; h = pause_texture_height_; return 0; }
    
    // 【OpenGL OSD】渲染OSD到纹理（CPU端生成位图，供OpenGL使用）
    void renderOsdToTexture(SDL_Renderer* renderer, int video_width, int video_height);

    // 字幕延迟（秒）
    void setSubtitleDelay(double sec) { subtitle_delay_ = sec; }
    double getSubtitleDelay() const { return subtitle_delay_; }

    // 视频帧率（0=未知）：MicroDVD 帧号字幕按此换算时间；未设置时默认 25fps。
    void setVideoFps(double fps) { video_fps_ = (fps > 0.0 && fps <= 240.0) ? fps : 0.0; }
    double videoFps() const { return video_fps_; }

    // 性能统计文本（顶栏右侧按需显示；空串表示隐藏，i 键由上层切换）
    void setStatsText(const std::string& text) {
        std::lock_guard<std::recursive_mutex> lk(osd_mu_);
        if (stats_text_ == text) return;
        stats_text_ = text;
        // 文本变化（含切回隐藏清空）必须触发重合成：否则隐藏后旧统计像素会
        // 留到下一次 OSD 过期/按键才消失，暂停时甚至一直停在画面上。
        stats_texture_pixels_.clear();
        last_stats_update_ms_ = 0;
        osd_dirty_ = true;
    }

    // 【字幕缩放收敛】字号缩放按字幕轨道样式覆盖（subtitle.font_scale）实现，
    // 不再暴露渲染器级 setFontScale（见 applyStyleOverrides）。

    // 运行时样式覆盖（IPC/命令总线），优先级高于 env/config；
    // key ∈ font|font_scale|color|outline；value 为空或 "reset" 清除该项回落默认。
    // 值变化时若已有激活外挂字幕轨，会在锁外重建轨道以重新应用样式。
    bool setRuntimeStyle(const std::string& key, const std::string& value);

    // 外挂多字幕：addSubtitleFile 仅注册（不激活）；loadSubtitleFile
    // 注册并激活；nextSubtitleTrack 循环切换（T 键，OSD 显示文件名）
    bool addSubtitleFile(const std::string& filepath);
    void nextSubtitleTrack();
    // 返回当前外挂字幕文件名（按值拷贝，跨线程读取不返回成员引用）
    std::string currentSubtitleName() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return subtitle_active_name_;
    }
    // 控制条文字：用 OSD 同源字体（libass）把任意文本渲染成
    // 透明底白字 RGBA 位图，供底部控制条合成（与顶栏 OSD 观感一致）。
    bool renderTextImage(const std::string& text, int font_px,
                         std::vector<unsigned char>* rgba,
                         int* out_w, int* out_h);
    // 控制条字幕菜单：文件列表 / 当前激活项 / 关闭字幕
    size_t subtitleFileCount() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return subtitle_files_.size();
    }
    std::string subtitleFileName(size_t index) const;
    int activeSubtitleIndex() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return subtitle_active_valid_ ? (int)subtitle_active_ : -1;
    }
    void disableSubtitle();
    // 按注册表下标激活外挂字幕（-1 = 关闭字幕）；失败保留当前轨道与状态
    bool activateSubtitleIndex(int index);
    // 换源：清空所有外挂字幕注册与当前轨（同一管线二次 load）
    void clearSubtitles();
    void setSubtitlesVisible(bool visible) {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        subtitles_visible_ = visible;
    }
    bool subtitlesVisible() const {
        std::lock_guard<std::recursive_mutex> lk(sub_mu_);
        return subtitles_visible_;
    }
    SDL_Texture* getOsdTexture() const { return osd_texture_; }
    
    // 【死命令】获取OSD位图原始数据（RGBA格式），用于直接上传OpenGL
    unsigned char* getOsdBitmapData() const { return osd_bitmap_data_; }
    int getOsdBitmapWidth() const { return osd_bitmap_width_; }
    int getOsdBitmapHeight() const { return osd_bitmap_height_; }
    bool hasOsdToShow() const { return osd_expire_time_ms_ > 0; }
    // 测试观测：OSD_Corner 样式当前 FontSize（R1-S2 b：renderTextImage 退出必须复位）。
    // 无轨道/样式时返回 -1。
    double osdStyleFontSize() const;

    // 注：这里曾一度提供 osdFontHasGlyph()/getOsdFontPath() 给单测查
    // "OSD 字体有没有字形"。那是**错的判据来源**：顶栏文字实际由 libass 合成
    // （renderTextToTexture → ass_render_frame → fontconfig 逐字回退），
    // 而当时的 ft_face_ 全仓只有 FT_New_Face/Set_Char_Size/Done_Face 三处、
    // **没有任何绘制调用点**——查它证明不了屏幕上画不画得出来。
    // 单测已改为量**合成产物本身的墨点**（test_osd_lifecycle ⑤）。
    // 【已清】那张从不绘制的 ft_face_ 与硬编码字体路径表（含遗留 deepin 目录）
    // 已整块删除，故上面那段历史只作为"判据要量产物"的教训留档。
    // 【性能对打】位图脏标志：内容未变时管线跳过 GPU 重新上传。
    // 线程画像实测：顶栏每帧全幅 CPU 重合成占渲染线程 ~32%（原 底部
    // 进度条另有 ~5%，该条已按 移除），而顶栏内容实际 500ms 才变一次——
    // mpv 的 UI 走 GPU 绘制，无此开销。
    //
    // 【语义勘误（同日修复）】isOsdBitmapDirty 返回的是"**上传 pending**"：
    // 合成完成 → pending=true（GL 要上传新位图）；GL 消费后管线调
    // clear*UploadPending()。与内部的 osd_dirty_（"需要重新合成"）是两回事，
    // 首版把两者混用导致 GPU 纹理永不更新（OSD 冻结在第一帧）。
    bool isOsdBitmapDirty() const { return osd_upload_pending_; }
    void clearOsdUploadPending() { osd_upload_pending_ = false; }
    // 【门禁】音量档位位图预渲染完整性（存量缺陷：数组从未填充 → 音量 OSD 不显示）
    bool isVolumeTextureReady(int index) const {
        return index >= 0 && index < MAX_VOLUME_LEVELS &&
               !volume_texture_pixels_[index].empty();
    }

    // 【时钟修复】管线每帧注入当前播放时间文本（格式 "MM:SS / HH:MM:SS"）。
    // 旧实现顶栏时间只在 showOsd 文本解析时更新一次（时钟冻结在 showOsd 时刻）。
    // 文本变化（秒级）时置 osd_dirty_ 触发重合成；未变化零开销。
    void setTimeText(const std::string& t) {
        if (t != current_time_text_) {
            current_time_text_ = t;
            osd_dirty_ = true;
        }
    }

    // 频谱条位图（RGBA）：bars[0..n_bars) 值域 0..1，
    // 绘制到左下角（距底 14px），宽 = video_width/3（最小 240），高 64
    void renderSpectrum(const float* bars, int n_bars, int video_width);
    unsigned char* getSpectrumBitmapData() const { return spectrum_bitmap_data_; }
    int getSpectrumBitmapWidth() const { return spectrum_bitmap_width_; }
    int getSpectrumBitmapHeight() const { return spectrum_bitmap_height_; }
    
    // 渲染字幕到目标渲染器（内部处理位置计算）
    void renderTo(SDL_Renderer* renderer, int video_width, int video_height);
    
    // 设置**窗口**尺寸（OSD 状态栏的位图坐标系就建立在这对上；名字里的 "video"
    // 是历史遗留——init() 传进来的其实是 renderer_.getWidth()/getHeight()，
    // 而字幕要的那对另走 setSubtitleFrameSize，别把它们合回一个字段）。
    void setVideoSize(int width, int height);

    // 字幕坐标系 = **真视频尺寸**，由 pipeline 在流几何已知时喂进来。
    // 它必须与 setVideoSize 分开：OSD 状态栏那条路径故意把 ass 的 frame 与
    // PlayRes 同步成 (video_width_, statusBarHeight()) 来换"1 ASS 单位 = 1 像素"
    //（缩放修复，那个字段实际是**窗口宽**）；要是把它一起改成
    // 1920，顶栏字号会跟着缩 3 倍。除数那一侧（GL 的 priv->width、D3D11 的
    // video_w）本来就是解码帧尺寸 ⇒ 两边同源才是对的。
    void setSubtitleFrameSize(int width, int height);
    
    // 【测试取证】驱动 OSD 位图双缓冲池扩容；回读池指针/容量快照（只读）。
    // 零产品行为影响，仅测试可达。
    bool osdPoolForTest(size_t bytes);
    void osdPoolForTestSnapshot(unsigned char** data, unsigned char** back, size_t* capacity,
                                long long* live_blocks) const;

    // 清理资源
    void cleanup();

    // 激活指定索引的外挂字幕（重建 ASS 轨道）
    bool activateSubtitleFile(size_t index);

private:
    bool doEnsureInitialized();            // 不做 future 等待的实际初始化
    std::future<bool> pre_init_future_;    // GPU 路径的异步预初始化
    // libass 核心对象
    ASS_Library* ass_library_ = nullptr;
    ASS_Renderer* ass_renderer_ = nullptr;
    ASS_Track* subtitle_track_ = nullptr;  // 字幕轨道
    ASS_Track* osd_track_ = nullptr;       // OSD 轨道
    bool initialized_ = false;             // libass/FreeType 是否已懒初始化
    
    // 字幕纹理（独立）
    SDL_Texture* subtitle_texture_ = nullptr;
    int subtitle_width_ = 0;
    int subtitle_height_ = 0;
    
    // OSD 纹理（独立）
    SDL_Texture* osd_texture_ = nullptr;
    int osd_width_ = 0;
    int osd_height_ = 0;
    
    // 【死命令】OSD原始位图数据（RGBA格式），用于直接上传OpenGL
    // 双缓冲池：osd_bitmap_data_=前缓冲（消费者读取），
    // osd_bitmap_back_=后缓冲（组合写入），帧间复用，OSD 路径 0 分配
    unsigned char* osd_bitmap_data_ = nullptr;
    unsigned char* osd_bitmap_back_ = nullptr;
    size_t osd_bitmap_capacity_ = 0;  // 单缓冲容量（字节）
    // 【取证】当前池存活块数：malloc 成功 +1，free 非空 -1（仅测试断言用）。
    long long pool_live_blocks_ = 0;
    int osd_bitmap_width_ = 0;
    int osd_bitmap_height_ = 0;

    // 频谱条位图（单缓冲，容量复用策略同 OSD 池）
    unsigned char* spectrum_bitmap_data_ = nullptr;
    size_t spectrum_bitmap_capacity_ = 0;
    int spectrum_bitmap_width_ = 0;
    int spectrum_bitmap_height_ = 0;
    
    // SDL Renderer（用于创建纹理）
    SDL_Renderer* sdl_renderer_ = nullptr;
    
    // 视频尺寸
    int video_width_ = 1920;
    int video_height_ = 1080;

    // 字幕专用的 ass frame size（0 = 还没从 pipeline 拿到流几何，先沿用
    // video_width_/height_）。OSD 那条路径继续用 video_width_，两者不得合并。
    int sub_frame_w_ = 0;
    int sub_frame_h_ = 0;

    // 把字幕坐标系按下去（ass_set_frame_size 的唯一出口，OSD 临时切换后也走它恢复）
    void applySubtitleFrame();

    // 字幕延迟（秒）：正=字幕延后，负=提前（z/x 键 ±0.5s）
    double subtitle_delay_ = 0.0;

    // 视频帧率（0=未知）：MicroDVD 帧号字幕换算时间用
    double video_fps_ = 0.0;

    // 运行时样式覆盖（受 sub_mu_ 保护；负倍率/空串表示未覆盖）
    struct RuntimeSubtitleStyle {
        std::string font;
        std::string color;
        double font_scale = -1.0;
        double outline = -1.0;
    };
    RuntimeSubtitleStyle runtime_style_;

    // 外挂多字幕文件列表与当前激活项
    std::vector<std::string> subtitle_files_;
    // 激活请求代号（受 sub_mu_ 保护）：读盘/转码在锁外完成后，只有仍是最新请求
    // 才允许把新轨道装上去；clear/disable/cleanup 也会递增以作废在途加载。
    uint64_t subtitle_request_gen_ = 0;
    size_t subtitle_active_ = 0;
    bool subtitle_active_valid_ = false;   // -1 语义：有文件但未激活
    bool subtitles_visible_ = true;        // 菜单"关闭字幕"
    std::string subtitle_active_name_;

    // 性能统计文本（顶栏右侧；纹理 500ms 节流重渲）
    std::string stats_text_;
    std::vector<unsigned char> stats_texture_pixels_;
    SDL_Texture* stats_texture_ = nullptr;
    int stats_width_ = 0;
    int stats_height_ = 0;
    long long last_stats_update_ms_ = 0;
    
    // OSD 事件 ID（复用同一个事件）
    int osd_event_id_ = -1;
    
    // 【OpenGL 支持】当前帧的 ASS_Image 链表
    ASS_Image* current_ass_images_ = nullptr;
    
    // 【动静分离架构】静态层：预渲染纹理数组
    // 【修复】21 → 31： 音量上限提到 150%（步长 5）后没同步
    // 扩表，105%~150%（index 21-30）全部被边界检查拒绝 → 音量 OSD 不显示，
    // 且从 150% 按下键要 10 次才落回有效档（用户实测"按很多次才显示"）。
    static constexpr int MAX_VOLUME_LEVELS = 31;  // 0-150，步长5，共31级
    SDL_Texture* volume_textures_[MAX_VOLUME_LEVELS];  // 音量纹理数组
    SDL_Texture* play_texture_ = nullptr;   // 播放图标纹理
    SDL_Texture* pause_texture_ = nullptr;  // 暂停图标纹理
    SDL_Texture* mute_texture_ = nullptr;   // 静音图标纹理
    int osd_static_width_ = 0;   // 静态层纹理宽度（通用）
    int osd_static_height_ = 0;  // 静态层纹理高度（通用）
    int play_texture_width_ = 0;   // 播放纹理宽度
    int play_texture_height_ = 0;  // 播放纹理高度
    int pause_texture_width_ = 0;  // 暂停纹理宽度
    int pause_texture_height_ = 0; // 暂停纹理高度
    
    // 【GPU OSD】预渲染图标像素副本（RGBA），用于GPU渲染
    std::vector<uint8_t> play_texture_pixels_;
    std::vector<uint8_t> pause_texture_pixels_;
    std::vector<uint8_t> mute_texture_pixels_;
    std::vector<uint8_t> volume_texture_pixels_[MAX_VOLUME_LEVELS];
    int mute_texture_width_ = 0;
    int mute_texture_height_ = 0;
    int volume_texture_width_[MAX_VOLUME_LEVELS] = {0};
    int volume_texture_height_[MAX_VOLUME_LEVELS] = {0};
    
    // 【动静分离架构】动态层：时间纹理
    SDL_Texture* time_texture_ = nullptr;  // 时间纹理
    int osd_time_width_ = 0;   // 时间纹理宽度
    int osd_time_height_ = 0;  // 时间纹理高度
    std::vector<uint8_t> time_texture_pixels_; // 时间纹理像素
    long long last_time_update_ms_ = 0;  // 上次更新时间戳
    static constexpr int TIME_UPDATE_INTERVAL_MS = 500;  // 时间更新间隔（500ms）
    std::string current_time_text_;  // 当前时间文本（如 "00:05:30 | 01:45:20"）

    // 【未分类 OSD】分类器不命中任何图层时，把 OSD 原文本身画进顶栏。
    // 与时间/统计文本同一条渲染路径（OSD_Corner 样式、同一缓存-复用规则）。
    SDL_Texture* status_texture_ = nullptr;
    std::vector<uint8_t> status_texture_pixels_;
    int status_width_ = 0;
    int status_height_ = 0;
    
    // 【动静分离架构】当前显示的静态层索引
    int current_volume_index_ = -1;  // 当前音量索引（-1=未显示）
    OsdStaticType current_osd_type_ = OSD_NONE;
    long long osd_expire_time_ms_ = 0;  // OSD 过期时间（毫秒时间戳）
    // 【性能对打】脏区跟踪：osd_dirty_ = "需要重新合成"；
    // *_upload_pending_ = "位图已更新、待 GL 上传"（合成完成置 true）
    bool osd_dirty_ = true;
    bool osd_upload_pending_ = true;
    int last_composed_osd_type_ = -1;
    int last_composed_volume_index_ = -1;
    std::string last_composed_time_text_;
    std::string last_composed_status_text_;
    // 【复审修复】OSD 事件来自 demux（重连/切档）与渲染（按键）两路，合成只在
    // 渲染线程；recursive 允许合成入口与内部 getter 重入。
    mutable std::recursive_mutex osd_mu_;
    // 保护外挂字幕轨道/文件表/激活状态/字幕纹理：渲染读取与跨线程切轨/关闭/换源互斥。
    mutable std::recursive_mutex sub_mu_;
    
    // 【底部状态栏】固定区域渲染
    // 【统一缩放】按用户实测校准的两级比例：
    //   字号 = 窗口逻辑高度的 5%（28~80px 夹紧）——昨日验证过的原公式，
    //          4K→80px、1080p→54px、360p→28px，任何分辨率下相对大小恒定；
    //   状态栏高 = 字号 × 1.5（下限 60px）——只做文字容器，不再占 1/6 窗口
    //          （第一版统一缩放把状态栏也定成 1/6，用户实测"黑条太厚、字太小"）。
    static constexpr int STATUS_BAR_MIN_HEIGHT = 60;  // 状态栏最小高度（像素）
    int osdFontSize() const {
        return std::max(28, std::min(80, static_cast<int>(video_height_ * 0.05)));
    }
    int statusBarHeight() const {
        return std::max(STATUS_BAR_MIN_HEIGHT, osdFontSize() * 3 / 2);
    }
    std::string status_bar_text_;  // 状态栏文本
    
    // 【动静分离架构】预渲染辅助函数
    void preRenderOsdTextures();
    SDL_Texture* renderTextToTexture(const std::string& text, int position, int temp_event_id = -1, std::vector<uint8_t>* out_pixels = nullptr, int* out_width = nullptr, int* out_height = nullptr, int font_px_override = 0);
    // 【OSD 图标化】音量/静音图标：字体（DejaVu Serif）没有扬声器字形
    //（U+1F507/1F50A 均缺），这里按像素直接光栅化：喇叭本体 + 音量弧线，
    // 0% 时改画 ×。双平台走同一份代码，不依赖系统 emoji 字体。
    void buildVolumeOsdIcon(int volume_percent, std::vector<uint8_t>& pixels,
                            int& width, int& height);
    SDL_Texture* createTextureFromRgba(const std::vector<uint8_t>& rgba,
                                       int width, int height);

    // OSD 位图双缓冲池：按需扩容，帧间复用（0 分配）
    bool ensureOsdBitmapCapacity(size_t bytes);
    
    // 处理 libass 位图并上传到 GPU，同时可选保存像素到RGBA vector
    void processAssImages(ASS_Image* img_list, SDL_Texture*& texture, int& width, int& height, std::vector<uint8_t>* out_pixels = nullptr);

    // 字幕样式覆盖：按 config/env（env 优先）改写轨道全部样式的
    // FontName / FontSize(缩放) / PrimaryColour / Outline。
    // 键：subtitle.font|font_scale|color|outline；env：MNP_SUB_FONT|FONTSCALE|COLOR|OUTLINE
    // 颜色格式："RRGGBB" 或原生 ASS "&HAABBGGRR"；无覆盖项时零开销直返
    void applyStyleOverrides(ASS_Track* track);

    // 字幕文本 → ASS 候选列表（锁外调用；SRT/VTT/MicroDVD 归一 + ASS 回退）
    std::vector<std::string> buildSubtitleCandidates(const std::string& content) const;
    // 在 sub_mu_ 内解析候选为 ASS_Track（成功返回新轨，调用方负责接管/释放）
    ASS_Track* parseAssCandidatesLocked(const std::vector<std::string>& candidates) const;

    // BGRA 合成缓冲复用：字幕变化帧合成时 0 分配（容量按需增长不缩容）
    std::vector<uint8_t> ass_compose_buffer_;
};

// 纯 SRT → ASS 文本转换：不触碰 libass 句柄/字体栈，可在 headless 单测直接驱动；
// activateSubtitleFile 的 SRT 回退路径共用同一入口（坏样本健壮性据此覆盖真实在跑路径）。
std::string srtToAssText(const std::string& srt);

// 纯 WebVTT → SRT 文本转换：剥离 WEBVTT 头/NOTE/STYLE/REGION 块与 cue settings，
// 短时间格式补小时段；产物交给 srtToAssText 完成后续（内联标签由其统一清洗）。
std::string vttToSrtText(const std::string& vtt);

// MicroDVD（.sub，`{起始帧}{结束帧}文本`）→ SRT 文本：帧号按 fps 换算时间，
// `|` 转行分隔，`{Y:b/i/u}`/`{y:b/i/u}` 等样式开关映射为 <b>/<i>/<u>，其余
// `{...}` 指令丢弃；无任何有效条目时返回空串。fps<=0 时按 25fps。
std::string microdvdToSrtText(const std::string& text, double fps);

}}

#endif
