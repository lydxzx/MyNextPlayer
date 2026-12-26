#ifndef MNP_CONTROL_INTERNAL_H
#define MNP_CONTROL_INTERNAL_H

#include <cstddef>

struct MnpControl;

namespace jishi { namespace control {

// 仅当当前状态提供者属于 user 时清除它并等待在途回调结束；返回是否执行清除。
bool clearStateProviderIf(MnpControl* ctl, void* user);

// 是否为内核保留的状态快照键（本地宿主经 mnp_ctl_set_state 写快照合法；
// IPC 外部客户端不允许覆盖这些键伪造播放状态，自定义键不受限）。
bool isReservedStateKey(const char* key);

// 一次调用批量读取状态键（keys[i] 写入 bufs[i]，容量 caps[i]，初始全写 '\0'）：
// provider 在时按 keys 顺序逐个询问（回调放在锁外，支持回调内重入清 provider）；
// provider 未覆盖的键最后一次在同一把 mu 锁内从快照 map 批量补齐。
void readStateBatch(MnpControl* ctl, const char* const* keys, char** bufs,
                    const size_t* caps, size_t n);

}}  // namespace jishi::control

#endif