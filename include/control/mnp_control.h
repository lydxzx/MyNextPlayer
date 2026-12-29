#ifndef MNP_CONTROL_H
#define MNP_CONTROL_H

/* =====================================================================
 * C ABI 控制接口（宿主侧）
 *
 * 与插件侧 ABI（include/plugin/mnp_plugin.h，4 导出符号/7 事件）互补：
 * 插件 ABI 是"宿主 → 插件"的回调与事件；本接口是"外部进程/脚本 → 宿主"
 * 的控制与状态通道，语言无关（ctypes / pybind11 / Qt / IPC 均可绑）。
 *
 * 命令文本协议复用 CommandBus（22 命令，语法校验见 src/core/plugin）：
 *   play | pause | toggle | quit
 *   seek <秒> | seek_by <秒> | volume <0..150> | speed <0.25..4>
 *   screenshot | fullscreen | view_mode | sub_toggle | sub_track
 *   audio_track | frame_step | ab_loop | next | prev | osd <文本>
 *   audio_device <名称> | audio_device_next | loadfile <路径>
 *
 * 线程模型：命令入队异步执行（宿主主循环 pump，不在调用线程执行），
 * 事件与状态为近似读快照。所有函数线程安全。
 * ===================================================================== */

#include <stddef.h>
#include "plugin/mnp_plugin.h"   /* 复用 MnpEventData 与 MNP_EVENT_* */

#ifdef __cplusplus
extern "C" {
#endif

#define MNP_CONTROL_ABI_VERSION 1

/* ABI 版本（宿主/客户端一致性校验） */
int mnp_ctl_version(void);

typedef struct MnpControl MnpControl;

/* 创建/销毁控制上下文。
 * 契约：销毁前调用方须确保其它线程不再并发调用同一非默认句柄。
 * 在 provider 回调内由同线程调用 mnp_ctl_destroy 会被安全拒绝且不释放句柄
 *（只记一条 [SDK] 告警日志），句柄仍可在回调退出后正常销毁。
 * mnp_ctl_default() 是进程内静态对象，mnp_ctl_destroy 对它恒为幂等 no-op。 */
MnpControl* mnp_ctl_create(void);
void mnp_ctl_destroy(MnpControl* ctl);

/* 进程内默认实例（播放器主循环与同进程客户端共用；无需显式创建） */
MnpControl* mnp_ctl_default(void);

/* 投递命令文本。
 * 返回：0=已入队；-1=参数无效（空指针/空串）；-2=解析失败（未知命令/缺参数/参数越界） */
int mnp_ctl_command(MnpControl* ctl, const char* cmd);

/* 宿主侧取出一条待执行命令（FIFO）。
 * 返回：写入 out 的字节数（不含结尾 0）；0=队列空；-1=参数无效 */
int mnp_ctl_pump(MnpControl* ctl, char* out, size_t cap);

/* 广播事件（宿主 → 订阅者）。str 可为 NULL */
void mnp_ctl_emit(MnpControl* ctl, int event, double arg, const char* str);

/* 取出一条事件（FIFO）。返回 1=有事件；0=队列空；-1=参数无效。
 * str_buf 可 NULL（不取字符串）；无字符串时 str_buf[0] = '\0' */
int mnp_ctl_poll(MnpControl* ctl, int* event, double* arg,
                 char* str_buf, size_t str_cap);

/* 状态键值（宿主写入、客户端读取；近似读快照）
 * 说明：mnp_ctl_set_state 是宿主本地快照写入接口；跨进程 IPC 的 "set <k> <v>"
 * 命令仅允许自定义键，写 pos/dur/volume/speed/paused/eof/width/height/audio_device/error
 * 及只读诊断键 renders/drops/sync_diff_ms/queue/fps/decode_ms/render_ms/gpu_pass_ms/
 * decode_backend/render_backend/metrics_json 等保留状态键会被拒绝（返回 ERR reserved_state），
 * 防止外部客户端伪造播放状态。
 * set：0=成功，-1=参数无效；get：返回写入字节数，0=未知 key */
int mnp_ctl_set_state(MnpControl* ctl, const char* key, const char* value);
int mnp_ctl_get_state(MnpControl* ctl, const char* key, char* buf, size_t cap);

/* 【内核 API v1】状态提供者：宿主读取状态时优先问内核（即时值），
 * 返回 >0=写入的字节数，0=未知 key。fn=NULL 清除。
 * 线程安全；回调内不得再调用 mnp_ctl_*（避免锁反转）。
 * 未设置/返回 0 时回退到 set_state 写入的快照 map。 */
typedef int (*MnpStateProviderFn)(void* user, const char* key,
                                  char* buf, size_t cap);
void mnp_ctl_set_state_provider(MnpControl* ctl, MnpStateProviderFn fn,
                                void* user);

/* 清空命令/事件队列（切曲或会话重置用） */
void mnp_ctl_reset(MnpControl* ctl);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_CONTROL_H */
