#ifndef MNP_PLAYER_H
#define MNP_PLAYER_H

/* =====================================================================
 * 【内核 API v1】语言无关的播放器控制/状态/事件接口。
 *
 * 设计边界：
 *   - 内核拥有播放语义（play/pause/seek/EOF/重播/音量/速度/轨道/...）；
 *     前端只调用这里的函数并显示状态，不自己推断播放规则。
 *   - 命令异步入队（由内核渲染循环消费）；get_state/poll_event 是即时读。
 *   - 所有函数线程安全；不要求调用方持有任何内核对象或 GL 上下文。
 *   - 当前 v1 是进程内单播放器（mnp_player_default）；多实例留给 v2。
 *   - **单媒体边界**：本 API 不含播放列表/下一曲/上一曲/列表追加/持久化/
 *     跨会话恢复——那些属于独立的媒体管理层。内核只播"当前这一条 URL"；
 *     媒体层通过单 URL 的引擎启动入口（mnp_render_gl_start_url）切换当前项。
 *
 * 与 mnp_control.h 的关系：
 *   - 本接口是类型化门面；底层仍复用 CommandBus/mnp_ctl_*（文本命令作为
 *     兼容逃生口 mnp_player_command 保留）。
 *   - 事件值复用 MNP_EVENT_*（plugin/mnp_plugin.h）。
 * ===================================================================== */

#include <stddef.h>

#include "plugin/mnp_plugin.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MNP_PLAYER_ABI_VERSION 1

/* 返回码与 mnp_ctl_command 对齐 */
#define MNP_PLAYER_OK            0
#define MNP_PLAYER_ERR_INVALID  (-1)   /* 空指针/参数非法 */
#define MNP_PLAYER_ERR_REJECTED (-2)   /* 命令解析/范围拒绝 */
#define MNP_PLAYER_ERR_BUSY     (-3)   /* 命令队列满（内核未消费） */

typedef struct MnpPlayer MnpPlayer;

typedef struct MnpPlayerState {
    int abi_version;       /* 调用方无需设置；get_state 会填 MNP_PLAYER_ABI_VERSION */
    double position;       /* 秒；已钳到 [0, duration] */
    double duration;       /* 秒；0=未知 */
    int paused;            /* 1=暂停（含片尾 keep-open） */
    int eof;               /* 1=已到片尾 */
    int volume;            /* 0..150；-1=未知 */
    double speed;          /* 0.25..4.0；-1=未知 */
    int width;             /* 视频源宽；0=未知 */
    int height;            /* 视频源高；0=未知 */
    char audio_device[128];/* 实际音频设备名（空=默认） */
    char error[256];       /* v1 预留；当前为空 */
} MnpPlayerState;

/* 进程内默认播放器（封装 mnp_ctl_default）。宿主/客户端无需创建。 */
MnpPlayer* mnp_player_default(void);

/* 本头文件实现的 ABI 版本。 */
int mnp_player_version(void);

/* 兼容逃生口：直接投递 CommandBus 文本命令（语义与 mnp_ctl_command 相同）。 */
int mnp_player_command(MnpPlayer* p, const char* command);

/* 播放控制。全部异步入队；返回 0 表示已受理，不代表执行完成。 */
int mnp_player_play(MnpPlayer* p);
int mnp_player_pause(MnpPlayer* p);
int mnp_player_toggle(MnpPlayer* p);
int mnp_player_seek(MnpPlayer* p, double seconds);       /* >=0 */
int mnp_player_seek_by(MnpPlayer* p, double delta);      /* 相对跳转（秒）。基准 = max(当前显示位置, 上次请求目标)：
                                                           关键帧落点落后目标一个 GOP 时，连按仍能前进 */
int mnp_player_set_volume(MnpPlayer* p, int volume);     /* 0..150 */
int mnp_player_set_speed(MnpPlayer* p, double speed);    /* 0.25..4.0 */

/* 轨道/功能（与 CommandBus 同名命令一一对应）。 */
int mnp_player_toggle_subtitle(MnpPlayer* p);
int mnp_player_next_subtitle_track(MnpPlayer* p);
int mnp_player_next_audio_track(MnpPlayer* p);
/* 按索引选轨：字幕 -1=关闭，0..n-1=外挂字幕；音轨 0..n-1；越界拒绝。 */
int mnp_player_set_subtitle_track(MnpPlayer* p, int index);
int mnp_player_set_audio_track(MnpPlayer* p, int index);
/* 音频延迟补偿（秒，-10..10；正=音频延后于视频） */
int mnp_player_set_audio_delay(MnpPlayer* p, double seconds);
int mnp_player_adjust_audio_delay(MnpPlayer* p, double delta);
int mnp_player_ab_loop(MnpPlayer* p);
int mnp_player_frame_step(MnpPlayer* p);
int mnp_player_screenshot(MnpPlayer* p);
/* 截图扩展：format=ppm|png|jpg；include_overlays=0 时仅视频（不含字幕/OSD/控制栏） */
int mnp_player_screenshot_ex(MnpPlayer* p, const char* format, int include_overlays);
int mnp_player_set_audio_device(MnpPlayer* p, const char* name); /* 空串=默认 */
int mnp_player_next_audio_device(MnpPlayer* p);
int mnp_player_quit(MnpPlayer* p);

/* 即时状态快照。成功返回 0；out 为空返回 MNP_PLAYER_ERR_INVALID。
 * 状态优先由内核提供者直接读管线；提供者未注册（未开播/已 stop）时回退到
 * 渲染循环每 500ms 写入的状态快照表（最长约 500ms 滞后）。
 * 未知键按结构体默认值处理。 */
int mnp_player_get_state(MnpPlayer* p, MnpPlayerState* out);

/* 事件读取（FIFO，非阻塞）。
 * 返回 1=取到；0=队列空；-1=参数非法。event 为 MNP_EVENT_*；
 * str_buf 可为 NULL（不取字符串）；无字符串时写入空串。 */
int mnp_player_poll_event(MnpPlayer* p, int* event, double* arg,
                          char* str_buf, size_t str_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_PLAYER_H */
