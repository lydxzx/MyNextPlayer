#ifndef OSD_MANAGER_H
#define OSD_MANAGER_H

#include <string>

// 前向声明
namespace jishi { namespace render {
    class SubtitleRenderer;
}}

namespace jishi {
namespace subtitle {

class OsdManager {
public:
    OsdManager();
    ~OsdManager();
    
    // 设置 SubtitleRenderer 引用
    void setSubtitleRenderer(jishi::render::SubtitleRenderer* renderer);
    
    // 显示 OSD 文本
    // position: 0=字幕上方中央（音量/Seek），1=左下角（播放/暂停）
    void show_osd(const std::string& text, double current_time_sec, int duration_ms = 2000, int position = 0);
    
    // 清除所有 OSD 事件
    void clear_osd();
    
private:
    jishi::render::SubtitleRenderer* renderer_ = nullptr;
};

} // namespace subtitle
} // namespace jishi

#endif // SUBTITLE_MANAGER_H
