#ifndef CONFIG_H
#define CONFIG_H

// 配置项名称定义
namespace jishi {
namespace config {

// 渲染后端
#define CONFIG_KEY_BACKEND "backend"
#define CONFIG_DEFAULT_BACKEND "sw"

// 【P3.3】音频输出设备名（空 = 系统默认设备）
#define CONFIG_KEY_AUDIO_DEVICE "audio-device"
#define CONFIG_DEFAULT_AUDIO_DEVICE ""

// 默认窗口尺寸
#define CONFIG_KEY_WINDOW_WIDTH "window-width"
#define CONFIG_DEFAULT_WINDOW_WIDTH 1280

#define CONFIG_KEY_WINDOW_HEIGHT "window-height"
#define CONFIG_DEFAULT_WINDOW_HEIGHT 720

// OSD显示时长(ms)；键名与配置文件一致用下划线（0=沿用调用方时长）
#define CONFIG_KEY_OSD_DURATION "osd_duration"

// 配置文件路径
#define CONFIG_FILE_NAME ".jishi_player.conf"

}}  // namespace jishi::config

#endif  // CONFIG_H
