#ifndef STATS_VISIBILITY_H
#define STATS_VISIBILITY_H

#include <cstring>

namespace jishi { namespace pipeline {

// 顶栏性能统计的启动可见性：默认隐藏。只有显式 MNP_STATS=1 才在启动时显示；
// 未设置或 MNP_STATS=0 都隐藏。运行期由 i 键切换（同 mpv：统计按需查看）。
inline bool statsVisibleFromEnv(const char* value) {
    return value && std::strcmp(value, "1") == 0;
}

}}  // namespace jishi::pipeline

#endif  // STATS_VISIBILITY_H