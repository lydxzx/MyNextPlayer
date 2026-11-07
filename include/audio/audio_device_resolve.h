#ifndef JISHI_AUDIO_DEVICE_RESOLVE_H
#define JISHI_AUDIO_DEVICE_RESOLVE_H

// 【W-⑨】把"用户/配置给的设备串"解析成端点列表里的下标——纯函数，不碰 COM。
//
// 为什么单独拆出来：本机只有 1 个活动渲染端点，COM 枚举那条路已由 test_audio_device
// 端到端跑通；**没被证到的正是这段决策本身**（多候选选哪个、同名怎么消歧、
// id 与名谁优先）。拆成纯函数后可以用合成列表确定性地测完，不必等第二块声卡。
// WASAPI 后端必须走这里，别在 open() 里再抄一遍匹配逻辑（两份实现一定会漂移）。
//
// 匹配规则（顺序即优先级，返回命中下标；无命中返回 -1，调用方回退默认设备）：
//   1) req 为空 → 直接返回 -1，由调用方走默认端点；
//   2) 与 id **不分大小写全等** → 命中（id 唯一，所以优先）；
//   3) 与 name **不分大小写全等** → 命中**第一个**（友好名可重复，
//      如同型号双耳机 / 虚拟设备），其余同名项不视为歧义错误；
//   4) 其余一律 -1。
// 刻意**不做**子串/前缀模糊匹配：配置里一个短名可能命中错误的端点，
// 宁可不中而回退默认（有日志），也不要静默播到别的设备上。

#include <string>
#include <vector>

#include "audio/i_audio_system.h"

namespace jishi {
namespace audio {

// ASCII 大小写折叠后全等比较（端点名里的非 ASCII 字节按原样比较）
inline bool audioNameEquals(const std::string& a, const std::string& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        const unsigned char ca = static_cast<unsigned char>(a[i]);
        const unsigned char cb = static_cast<unsigned char>(b[i]);
        const char la = (ca >= 'A' && ca <= 'Z') ? static_cast<char>(ca + 32) : a[i];
        const char lb = (cb >= 'A' && cb <= 'Z') ? static_cast<char>(cb + 32) : b[i];
        if (la != lb) return false;
    }
    return true;
}

inline int resolveEndpointIndex(const std::vector<AudioDeviceInfo>& devs,
                                const std::string& req) {
    if (req.empty()) return -1;
    for (size_t i = 0; i < devs.size(); i++) {
        if (audioNameEquals(devs[i].id, req)) return static_cast<int>(i);
    }
    for (size_t i = 0; i < devs.size(); i++) {
        if (audioNameEquals(devs[i].name, req)) return static_cast<int>(i);
    }
    return -1;
}

}  // namespace audio
}  // namespace jishi

#endif  // JISHI_AUDIO_DEVICE_RESOLVE_H
