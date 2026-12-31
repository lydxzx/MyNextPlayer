#ifndef JISHI_COMMAND_BUS_H
#define JISHI_COMMAND_BUS_H

#include <string>

// 控制命令总线：文本命令 → 结构化动作（纯逻辑，可单测）。
// 来源：C ABI 插件 exec_command / 未来 IPC / 键位层复用。
// 协议见 include/plugin/mnp_plugin.h 文件头。
namespace jishi {
namespace control {

struct ParsedCommand {
    enum class Type {
        NONE = 0,
        PLAY, PAUSE, TOGGLE, QUIT,
        SEEK,        // arg = 绝对秒
        SEEK_BY,     // arg = 相对秒（可负）
        VOLUME,      // arg = 0..150
        SPEED,       // arg = 0.25..4
        SCREENSHOT, FULLSCREEN, VIEW_MODE,
        SUB_TOGGLE, SUB_TRACK, AUDIO_TRACK,
        SUB_TRACK_SET,     // arg = 外挂字幕下标（-1 = 关闭字幕）
        AUDIO_TRACK_SET,   // arg = 音轨下标（0..n-1）
        AUDIO_DELAY,       // arg = 音频延迟绝对秒（-10..10；正=音频延后）
        AUDIO_DELAY_BY,    // arg = 音频延迟相对增量（-10..10）
        FRAME_STEP, AB_LOOP, NEXT, PREV,
        OSD,               // str = 文本
        AUDIO_DEVICE,      // str = 端点名或 id（具名选择，与启动配置同一语义）
        AUDIO_DEVICE_DEFAULT, // 恢复系统默认输出设备
        AUDIO_DEVICE_NEXT, // 循环切换（等价 A 键）
        LOADFILE,          // str = 文件路径（拖放的文本命令对等物：加入播放列表）
        DIAG_EXPORT        // 导出脱敏诊断报告 JSON 到当前目录（时间戳文件名）
    };

    Type type = Type::NONE;
    double arg = 0.0;
    std::string str;
    bool ok = false;   // 语法有效（未知命令/缺参数 → false）
};

class CommandBus {
public:
    // 解析一行命令文本（trim；首个 token 为命令名；无参数命令忽略多余参数）
    static ParsedCommand parse(const std::string& line);
};

}  // namespace control
}  // namespace jishi

#endif  // JISHI_COMMAND_BUS_H
