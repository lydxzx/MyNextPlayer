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
        SUB_DELAY,         // arg = 字幕延迟绝对秒（-10..10；正=字幕延后）
        SUB_DELAY_BY,      // arg = 字幕延迟相对增量（-10..10）
        SUB_SCALE,         // str = 字号倍率 0.1..5.0，空 = 回落 env/config
        SUB_OUTLINE,       // str = 描边 0..10，空 = 回落 env/config
        SUB_COLOR,         // str = "RRGGBB" / "&HAABBGGRR"，空 = 回落默认
        SUB_FONT,          // str = 字体名，空 = 回落默认
        PLAYLIST_ADD,      // str = "url[|title]"（追加）
        PLAYLIST_INSERT,   // arg = 下标；str = "url[|title]"（插入）
        PLAYLIST_REMOVE,   // arg = 下标（移除）
        PLAYLIST_PLAY,     // arg = 下标（切到该项并播放）
        PLAYLIST_CLEAR,    // 清空
        PLAYLIST_SHUFFLE,  // arg = 随机种子（0=按时间）
        PLAYLIST_SORT,     // 按 URL 升序排序（保留当前项指向）
        PLAYLIST_REPEAT,   // arg = -1 循环切换 / 0 off / 1 list / 2 one
        PLAYLIST_SAVE,     // str = 路径（空 = 默认 ~/.mnp_media_list）
        PLAYLIST_LOAD,     // str = 路径（清空现有列表后载入）
        CHAPTER_NEXT,      // 跳到下一章节开头
        CHAPTER_PREV,      // 跳到上一章节开头（当前章节开头 2.5s 内再按回上一章）
        CHAPTER_SEEK,      // arg = 章节下标（0..n-1）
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
