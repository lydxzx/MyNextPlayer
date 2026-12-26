#ifndef MNP_CONTROL_INTERNAL_H
#define MNP_CONTROL_INTERNAL_H

struct MnpControl;

namespace jishi { namespace control {

// 仅当当前状态提供者属于 user 时清除它并等待在途回调结束；返回是否执行清除。
bool clearStateProviderIf(MnpControl* ctl, void* user);

}}  // namespace jishi::control

#endif