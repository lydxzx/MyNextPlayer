#ifndef JISHI_PIPELINE_SESSION_PREFS_RESTORE_H
#define JISHI_PIPELINE_SESSION_PREFS_RESTORE_H

// 换台/新会话恢复用户偏好（视图模式/倍速）的纯逻辑口径。
//
// 与 session_volume_restore.h 同属"全局运行时偏好、换台保持当前设置"：
//   1) 视图模式：cycleViewMode() 轮换后写内存配置 view_mode；恢复时
//      MNP_VIEW_MODE 覆盖配置（像素门禁不写用户配置），合法域 0..2。
//   2) 倍速：setSpeed() 生效后写内存配置 speed；合法域 (0.05, 4.05) 且与
//      1.0 相差 >0.01 才恢复（缺省即 1x，无须下发）；直播强制 1x（直播没有
//      未来数据可追赶），配置值保留供下一条 VOD 恢复。
//
// 恢复来源是 ConfigManager 内存表（用户操作即写内存，stop() 统一落盘），
// 不依赖 cfg.isLoaded()：启动时没有配置文件时，MNP_VIEW_MODE 门禁仍要生效，
// VOD 2x → 直播（forceLiveSpeedOneX 复位 1x）→ 回 VOD 仍要恢复 2x。

#include <cmath>
#include <cstdlib>

namespace jishi {
namespace pipeline {

// env_mode 非空时覆盖 cfg_mode（与 mnp_env 返回 nullptr 的语义一致：空串按 0）。
// 返回 true 表示 out 为合法视图模式（0=适应 1=填充 2=拉伸）。
inline bool resolveSessionViewMode(const char* env_mode, int cfg_mode, int& out) {
    const int vm = (env_mode != nullptr) ? std::atoi(env_mode) : cfg_mode;
    if (vm < 0 || vm > 2) return false;
    out = vm;
    return true;
}

enum class SessionSpeedRestore {
    kNone,      // 配置缺省 / 1x / 越界：不改速度
    kLiveSkip,  // 直播：不改速度，配置值保留
    kApply,     // 恢复到 out
};

inline SessionSpeedRestore resolveSessionSpeed(double cfg_speed, bool is_live, double& out) {
    if (!(cfg_speed > 0.05 && cfg_speed < 4.05) || std::fabs(cfg_speed - 1.0) <= 0.01) {
        return SessionSpeedRestore::kNone;
    }
    if (is_live) return SessionSpeedRestore::kLiveSkip;
    out = cfg_speed;
    return SessionSpeedRestore::kApply;
}

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_SESSION_PREFS_RESTORE_H