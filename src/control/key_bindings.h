#ifndef JISHI_KEY_BINDINGS_H
#define JISHI_KEY_BINDINGS_H

#include <string>
#include <unordered_map>
#include <vector>

#include "platform/mnp_event.h"  // MnpKey（SDL_Keycode 不再进入本层）

namespace jishi {
namespace control {

// 可绑定动作（input.conf 的 command 侧）
enum class KeyAction {
    NONE = 0,
    QUIT,
    PLAY_PAUSE,
    SEEK_BACK,
    SEEK_FWD,
    VOLUME_UP,
    VOLUME_DOWN,
    MUTE,
    SUB_TOGGLE,
    SUB_TRACK,
    AUDIO_TRACK,
    FULLSCREEN,
    VIEW_MODE,
    SCREENSHOT,
    SPEED_DOWN,
    SPEED_UP,
    FRAME_STEP,
    AB_LOOP,
    ITEM_NEXT,
    ITEM_PREV,
    AUDIO_DEVICE,   // 循环切换音频输出设备
    AUDIO_DELAY_UP,   // 音频延后 +0.1s
    AUDIO_DELAY_DOWN, // 音频提前 -0.1s
    DIAG_EXPORT     // 导出脱敏诊断报告 JSON（等价 D 键 / diag_export 命令）
};

// 轻量 input.conf：每行 "KEY command"（# 开头为注释，空白忽略）。
// 仅覆盖出现的键，其余沿用内建默认键位。
// 支持两类扩展（2027-01 P1）：
//   1. 命令原文：command 可以是命令总线任意合法命令（如 `seek_by 30`、
//      `audio_delay_by 0.5`、`screenshot png video`），不再限于动作名表；
//   2. 多命令链：command 用 ';' 分隔多条，按序执行（`KEY q quit; screenshot`）。
// 单键同一时刻要么是动作（map_）要么是命令链（chains_），last-wins 覆盖。
class KeyBindings {
public:
    // 加载绑定文件；失败/不存在 → 空映射（保留默认键位）
    bool load(const std::string& path);

    // 默认路径：~/.jishi_player_input.conf（MNP_INPUT_CONF 可覆盖）
    static std::string defaultPath();

    // 查绑定（未绑定返回 NONE）
    KeyAction actionFor(jishi::platform::MnpKey key) const;

    // 命令链（未绑定返回 nullptr；返回指针指向内部存储，仅同步读取）
    const std::vector<std::string>* chainFor(jishi::platform::MnpKey key) const;

    size_t size() const { return map_.size() + chains_.size(); }
    const std::string& path() const { return path_; }

    // 名称解析（供测试/诊断）
    static jishi::platform::MnpKey parseKeyName(const std::string& name);
    static KeyAction parseCommand(const std::string& cmd);

private:
    std::unordered_map<jishi::platform::MnpKey, KeyAction> map_;
    std::unordered_map<jishi::platform::MnpKey, std::vector<std::string>> chains_;
    std::string path_;
};

}  // namespace control
}  // namespace jishi

#endif  // JISHI_KEY_BINDINGS_H
