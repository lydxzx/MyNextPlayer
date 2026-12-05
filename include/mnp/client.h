#ifndef MNP_CLIENT_H
#define MNP_CLIENT_H

/* libmnp 公开入口：播放控制 / 状态 / 事件（内核 ABI v1）。
 * 自包含声明仍以 control/mnp_player.h 为唯一来源；SDK 包会带上
 * include/{mnp,control,media,plugin} 整棵公开头树。 */
#include "mnp/version.h"
#include "control/mnp_player.h"
#include "control/mnp_control.h"

#endif /* MNP_CLIENT_H */
