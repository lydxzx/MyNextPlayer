#ifndef MNP_UI_CONTROL_BAR_H
#define MNP_UI_CONTROL_BAR_H

// 【修改338】原生控制条（mpv OSC 思路的 C++ 实现）
//
// 不引入任何 UI 框架：位图由 CPU 绘制（矩形/三角形/5x7 点阵数字），
// 复用现有底部叠加层（Renderer::drawProgress，GL/D3D11 双后端），
// 鼠标事件来自已有的 MnpEvent 流。控制条只是"叠加层 + 命中测试"，
// 不创建子窗口，因此没有焦点分裂问题。
//
// 【修改339·二期】位图从"只有底栏"变成"底栏 + 上方弹出区"的可变高度画布：
//   - 字幕/音轨/倍速 菜单从按钮上方弹出（行可点，点外关闭）；
//   - 拖动进度条时显示预览缩略图 + 时间气泡（图由 SeekPreview 异步解码）；
//   - 显示/隐藏改为 160ms 淡入淡出（冻结时立即出现，隐藏前淡出）；
//   - 新增截图按钮（触发后按钮闪一下作为反馈；落盘由管线负责）。
// 画布高度变化时 GL/D3D11 各自会重建覆盖层纹理（尺寸变化已有路径）。

#include "platform/mnp_event.h"

#include <cstdint>
#include <cmath>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace jishi {
namespace ui {

// 【修改339】轨道/倍速快照（管线按节流推过来；菜单打开时用它渲染行）
struct ControlBarTracks {
    std::vector<std::string> subtitles;   // 外挂字幕显示名（文件 basename）
    int active_subtitle = -1;             // -1 = 字幕关闭
    std::vector<std::string> audios;      // 音轨描述（如 "chi (dts)"）
    int active_audio = -1;
    double speed = 1.0;
};

// 【修改341】播放列表快照（宿主的媒体层每 250ms 推一次；内核不持有列表）
struct ControlBarPlaylist {
    std::vector<std::string> titles;
    int current = -1;
};

struct ControlBarAction {
    enum Type {
        None, TogglePlay, Seek, SetVolume, ToggleFullscreen,
        Screenshot,       // 截图：落盘由管线 requestScreenshot 负责
        SetSpeed,         // value = 倍率
        SetAudioTrack,    // index = 0..n-1
        SetSubtitleTrack, // index = -1 表示关闭字幕
        PrevMedia,        // 【修改341】上一频道（宿主/媒体层处理）
        NextMedia,        // 【修改341】下一频道
        SelectPlaylist    // 【修改341】index = 播放列表下标
    };
    Type type = None;
    double value = 0.0;   // Seek: 目标秒；SetVolume: 0..150；SetSpeed: 倍率
    int index = -1;
};

class ControlBar {
public:
    // 处理一个输入事件；返回 true=事件被控制条消费（调用方不要再分发）。
    // 产生的动作写入 *out（可能为 None）。
    bool handleEvent(const jishi::platform::MnpEvent& ev,
                     int win_w, int win_h, bool paused,
                     double pos, double dur, int volume,
                     long long now_ms, ControlBarAction* out);

    // 每帧调用：更新显隐/淡入淡出/重建位图。返回 true 表示当前应绘制控制条。
    // periodic=false：可见时不按 100ms 兜底重绘（暂停路径省 CPU，只在 dirty 时画）
    bool update(int win_w, int win_h, bool paused, double pos, double dur,
                int volume, long long now_ms, bool periodic = true);

    // 位图（RGBA，宽=win_w，高=画布高）；未构建/隐藏时返回 nullptr。
    const unsigned char* bitmap(int* w, int* h) const;
    bool dirty() const { return dirty_; }
    void clearDirty() { dirty_ = false; }

    void show(long long now_ms, long long hold_ms = 3000);

    // 【修改389】seek 目标先行：让缩略条/时间文本立刻顶到目标值（不等落地），
    // 由 update() 的收敛判据（|pos-pending|<0.6）切回真实位置。
    // 原先只有鼠标拖动路径（handleEvent 内部）会调；键盘 seek 走管线的
    // 请求化通道（AsyncPipeline::seek → tickControlBar），故须公开。
    void noteSeekTarget(double t, long long now_ms);

    // 【修改339】窗口 drawable 尺寸（物理像素）。控制条画在视频坐标系里，
    // 4K 片源在 1080p 窗口上坐标差 2.7~3 倍；UI 尺寸必须按物理像素定，
    // 否则 4K 下控制条只有 20 多像素高、字全糊。
    void setPixelViewport(int drawable_w, int drawable_h);

    // 【修改339】轨道菜单数据（只在变化时置脏，避免每帧重绘）
    void setTracks(const ControlBarTracks& tracks);
    // 【修改341】播放列表快照（面板打开时即时刷新）
    void setPlaylist(const ControlBarPlaylist& playlist);
    // 【修改339】拖动预览缩略图（RGBA，拷贝一份；由管线在拖动期间喂）
    void setPreview(const unsigned char* rgba, int w, int h, double time_sec);
    void clearPreview();

    // 【修改340】文字改用 OSD 同源字体（libass）渲染成位图；回调由管线注入。
    // 回调不可用（headless/未初始化）时回退到内置点阵字体。
    using TextRenderFn = std::function<bool(const std::string&, int pixel_h,
                                            std::vector<unsigned char>* rgba,
                                            int* w, int* h)>;
    void setTextRenderer(TextRenderFn fn) { text_render_ = std::move(fn); }

    bool dragging() const { return dragging_; }
    bool menuOpen() const { return menu_ >= 0; }
    // 拖动位置（供管线请求预览；无拖动返回 -1）
    double dragTime() const { return dragging_ ? drag_time_ : -1.0; }
    // 【修改340】最近一次绘制采用的显示时间（诊断/单测：验证 seek 落地前不跳回）
    double displayTime() const { return display_time_; }

private:
    struct Rect {
        int x = 0, y = 0, w = 0, h = 0;
        bool empty() const { return w <= 0 || h <= 0; }
        bool contains(float px, float py) const {
            return !empty() && px >= x && px < x + w && py >= y && py < y + h;
        }
    };

    enum MenuKind { kMenuNone = -1, kMenuSubtitle = 0, kMenuAudio = 1, kMenuSpeed = 2,
                    kMenuPlaylist = 3 };

    struct MenuRow {
        Rect rc;
        std::string text;
        int index = -1;
        double value = 0.0;
        bool active = false;
    };

    void layout(int win_w, int win_h);
    void layoutCanvas();
    void buildMenu();
    void paint(int win_w, int win_h, bool paused, double pos, double dur,
               int volume, long long now_ms);

    void drawBar(bool paused, double pos, double dur, int volume, long long now_ms);
    void drawMenu();
    void drawPreview(double pos, double dur);
    void drawIcons();
    void paintRow(const MenuRow& row, bool hover);

    void fillRect(int x, int y, int w, int h, unsigned char r, unsigned char g,
                  unsigned char b, unsigned char a);
    void blendRect(int x, int y, int w, int h, unsigned char r, unsigned char g,
                   unsigned char b, unsigned char a);
    void blitRGBA(const unsigned char* src, int sw, int sh, const Rect& dst);
    void blitAlpha(const unsigned char* src, int sw, int sh, int x, int y,
                   int clip_right);
    void drawPlayIcon(const Rect& rc, bool paused);
    void drawFullscreenIcon(const Rect& rc);
    void drawVolumeIcon(int x, int y, int size);
    void drawSubtitleIcon(const Rect& rc);
    void drawAudioIcon(const Rect& rc);
    void drawShotIcon(const Rect& rc);
    void drawPrevNextIcon(const Rect& rc, bool next);
    void drawPlaylistIcon(const Rect& rc);
    void drawText(const char* s, int x, int y, int scale,
                  unsigned char r, unsigned char g, unsigned char b);
    // 【修改340】OSD 字体的文字位图：缓存 + 回退点阵
    struct TextBitmap {
        std::vector<unsigned char> rgba;
        int w = 0, h = 0;
    };
    const TextBitmap* textBitmap(const std::string& s, int px);
    int stringWidth(const std::string& s, int px);
    void drawString(const std::string& s, int x, int y_center, int px);
    int textPx() const {
        return std::max(10, (int)std::lround(16.0 * ui_scale_));
    }
    int playlistMaxRows() const;
    Rect atBar(const Rect& r) const { Rect o = r; o.y += bar_top_; return o; }
    static Rect expand(const Rect& r, int d) {
        Rect o{r.x - d, r.y - d, r.w + 2 * d, r.h + 2 * d};
        return o;
    }
    int textWidth(const std::string& s, int scale) const {
        return (int)s.size() * 6 * scale;
    }
    std::string menuLabel(const std::string& raw, size_t max_chars);
    static std::string speedLabel(double speed);

    int win_w_ = 0, win_h_ = 0;
    int drawable_w_ = 0, drawable_h_ = 0;
    double ui_scale_ = 1.0;   // 视频坐标 / 物理像素
    int bar_h_ = 0;       // 底栏高
    int canvas_h_ = 0;    // 画布总高（底栏 + 弹出区）
    int bar_top_ = 0;     // 底栏在画布里的 y
    Rect play_, track_, vol_, fs_, sub_, aud_, spd_, shot_;
    Rect prev_, next_, pl_;   // 【修改341】上一/下一频道、播放列表
    int margin_ = 12;
    int time_x_ = 0;
    int text_scale_ = 2;
    bool compact_ = false;   // 窄窗口：收起字幕/音轨/倍速/截图按钮

    // 菜单
    int menu_ = kMenuNone;
    Rect menu_rect_;
    std::vector<MenuRow> menu_rows_;
    int hover_row_ = -1;
    int menu_scale_ = 2;
    int menu_row_h_ = 26;
    int menu_pad_ = 8;
    ControlBarTracks tracks_;
    ControlBarPlaylist playlist_;   // 【修改341】
    int playlist_scroll_ = 0;       // 【修改341】面板滚动起点（行）
    int playlist_sel_ = -1;         // 【修改344】键盘高亮（绝对下标；-1=跟随当前项）
    Rect close_rect_;               // 【修改342】列表面板右上角关闭叉
    Rect sb_track_{};               // 【修改344】列表面板滚动条轨道
    Rect sb_thumb_{};               // 【修改344】滚动条拇指（可拖拽）
    bool sb_drag_ = false;          // 【修改344】正在拖滚动条
    int sb_drag_dy_ = 0;            // 【修改344】按下点相对拇指顶的偏移
    int header_h_ = 0;              // 【修改342】列表面板标题栏高
    bool hover_close_ = false;
    int logged_menu_ = -2;          // 【修改341】几何自证日志去重
    int logged_rows_ = -1;
    int logged_scroll_ = -1;
    int logged_sel_ = -2;           // 【修改344】键盘选择变化也进日志（E2E 判据）

    // 预览
    Rect preview_rect_;
    Rect preview_label_;
    std::vector<unsigned char> preview_pixels_;
    int preview_w_ = 0, preview_h_ = 0;
    double preview_time_ = 0.0;
    bool preview_valid_ = false;

    // 状态
    long long show_until_ms_ = 0;
    long long last_paint_ms_ = 0;
    long long flash_until_ms_ = 0;
    int fade_alpha_ = 0;
    long long last_fade_ms_ = 0;
    int last_paint_alpha_ = -1;
    bool visible_ = false;
    bool started_ = false;
    bool dirty_ = false;
    bool dragging_ = false;
    double drag_time_ = 0.0;
    int hover_ = 0;   // 0=none 1=play 2=track 3=volume 4=fullscreen 5=sub 6=audio 7=speed 8=shot
    float last_mx_ = 0, last_my_ = 0;
    bool has_mouse_ = false;
    double last_pos_ = 0.0;
    double last_dur_ = 0.0;
    bool last_paused_ = false;
    // 【修改340】点击/拖动后的目标位置：在 seek 真正落地前顶住显示，
    // 否则松手瞬间读到的还是旧时钟，进度条会"跳回当前点再跳过去"。
    double pending_time_ = 0.0;
    long long pending_until_ms_ = 0;
    bool pending_valid_ = false;
    long long last_seek_emit_ms_ = -1000;   // 拖动 seek 节流（≥90ms 一次）
    double display_time_ = 0.0;             // 最近绘制采用的显示时间
    TextRenderFn text_render_;
    std::map<std::pair<std::string, int>, TextBitmap> text_cache_;
    std::vector<unsigned char> pixels_;
};

}  // namespace ui
}  // namespace jishi

#endif  // MNP_UI_CONTROL_BAR_H
