#ifndef JISHI_KEY_BINDINGS_H
#define JISHI_KEY_BINDINGS_H

#include <map>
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
// 支持扩展（2027-01 P1）：
//   1. 修饰键：键名可带 Ctrl/Shift/Alt 前缀（`Ctrl+Left`、`Shift+Home`、
//      `Alt+Q`；段间用 '+' 连接），修饰位取自 MnpEvent::mods；
//   2. 命令原文：command 可以是命令总线任意合法命令（如 `seek_by 30`、
//      `audio_delay_by 0.5`、`screenshot png video`），不再限于动作名表；
//   3. 多命令链：command 用 ';' 分隔多条，按序执行（`KEY q quit; screenshot`）。
// 单键同一时刻要么是动作（map_）要么是命令链（chains_），last-wins 覆盖。
// 内部绑定 id = (mods << 8) | 键值：无修饰绑定与旧格式完全兼容。
class KeyBindings {
public:
    // 加载绑定文件；失败/不存在 → 空映射（保留默认键位）
    bool load(const std::string& path);

    // 默认路径：~/.jishi_player_input.conf（MNP_INPUT_CONF 可覆盖）
    static std::string defaultPath();

    // 查绑定（未绑定返回 NONE；mods 须与绑定时的修饰位一致）
    KeyAction actionFor(jishi::platform::MnpKey key, unsigned mods) const;

    // 命令链（未绑定返回 nullptr；返回指针指向内部存储，仅同步读取）
    const std::vector<std::string>* chainFor(jishi::platform::MnpKey key,
                                             unsigned mods) const;

    // 多键序列（input.conf：`g>g seek 0`、`Ctrl+K>Ctrl+C quit`；最多 4 段）。
    struct SeqBinding {
        KeyAction action = KeyAction::NONE;
        std::vector<std::string> chain;
    };
    // 把 (key,mods) 编码成序列元素 id（与单键绑定编码一致）
    static unsigned bindingIdFor(jishi::platform::MnpKey key, unsigned mods) {
        return bindingId(key, mods);
    }
    // 序列完全命中（未命中返回 nullptr）
    const SeqBinding* seqFor(const std::vector<unsigned>& ids) const;
    // ids 是否为某个更长序列的前缀（用于决定是否延迟执行单键）
    bool isSeqPrefix(const std::vector<unsigned>& ids) const;
    size_t seqCount() const { return seq_map_.size(); }

    // 鼠标手势自定义（input.conf：`GESTURE_RIGHT seek_by 10`）；
    // dir 为大写 UP/DOWN/LEFT/RIGHT；未绑定返回 nullptr（由调用方用内置默认）。
    const SeqBinding* gestureFor(const std::string& dir) const;

    // 右键上下文菜单自定义项（input.conf：`MENU 标签 :: 命令`），按出现顺序追加在
    // 默认菜单项之后；command 可为动作名、命令总线命令或 ';' 命令链。
    struct MenuItem {
        std::string label;
        std::string command;
    };
    const std::vector<MenuItem>& menuItems() const { return menu_items_; }

    size_t size() const {
        return map_.size() + chains_.size() + seq_map_.size() +
               gesture_map_.size() + menu_items_.size();
    }
    const std::string& path() const { return path_; }

    // 名称解析（供测试/诊断）
    static jishi::platform::MnpKey parseKeyName(const std::string& name);
    // 组合键规格解析：修饰段（Ctrl/Shift/Alt，大小写不敏感）+ 键名；
    // 返回 false = 规格非法（空段/未知修饰段/未知键名）。
    static bool parseBindingSpec(const std::string& spec,
                                 jishi::platform::MnpKey* key, unsigned* mods);
    static KeyAction parseCommand(const std::string& cmd);

private:
    static unsigned bindingId(jishi::platform::MnpKey key, unsigned mods) {
        return (mods << 8) | static_cast<unsigned>(key);
    }
    std::unordered_map<unsigned, KeyAction> map_;
    std::unordered_map<unsigned, std::vector<std::string>> chains_;
    std::map<std::vector<unsigned>, SeqBinding> seq_map_;
    std::unordered_map<std::string, SeqBinding> gesture_map_;
    std::vector<MenuItem> menu_items_;
    std::string path_;
};

}  // namespace control
}  // namespace jishi

#endif  // JISHI_KEY_BINDINGS_H
