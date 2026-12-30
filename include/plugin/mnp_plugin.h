/*
 * MyNextPlayer 插件系统 — C ABI 公共接口
 *
 * 插件作者唯一依赖此头。插件为共享库（Linux .so / Windows .dll），
 * 必须导出 4 个符号（均为 C 链接，无 C++ 运行时依赖）：
 *
 *   const MnpPluginInfo* mnp_plugin_info(void);                 // 必须
 *   int  mnp_plugin_init(MnpPlayerApi* api);                    // 必须，返回 0=成功
 *   void mnp_plugin_on_event(const MnpEventData* ev);           // 必须
 *   void mnp_plugin_shutdown(void);                             // 可为 NULL
 *
 * 线程模型：
 *   - on_event 全部在渲染线程回调（LOAD/PLAY/PAUSE/SEEK/EOF/QUIT/TICK）。
 *   - exec_command/query_state 可从插件任意线程调用：
 *     exec_command 经 SDL 事件队列投递到渲染线程执行（异步，返回投递结果）；
 *     query_state 直接读状态（近似值，无锁）。
 *   - C ABI 插件与宿主同进程同地址空间：插件崩溃即宿主崩溃（mpv 同语义）。
 *
 * 控制命令文本协议（exec_command 接受，空格分隔）：
 *   play / pause / toggle / quit
 *   seek <sec>        绝对跳转
 *   seek_by <±sec>    相对跳转
 *   volume <0..150>
 *   speed <0.25..4>
 *   audio_device <name|id>
 *   audio_device_default
 *   loadfile <path>   加入播放列表
 *   diag_export       导出脱敏诊断报告到当前目录
 *   screenshot / fullscreen / view_mode
 *   sub_toggle / sub_track / audio_track
 *   frame_step / ab_loop / next / prev
 *   osd <text>        在 OSD 显示文本
 *
 * 状态查询 key（query_state）：
 *   pos / dur / volume / speed / paused / eof / audio_device / width / height
 *   path / title
 *   以及结构化诊断键 renders / drops / sync_diff_ms / queue / fps / decode_ms /
 *   render_ms / gpu_pass_ms / decode_backend / render_backend / stall_cause /
 *   metrics_json
 *   （与 PlayerController::queryState 同口径；未知 key 返回 NULL）
 */
#ifndef MNP_PLUGIN_H
#define MNP_PLUGIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ABI 版本：不兼容变更时递增；宿主加载时校验，不匹配拒绝加载 */
#define MNP_PLUGIN_ABI_VERSION 1

/* 插件描述（固定布局，abi_version 必须填 MNP_PLUGIN_ABI_VERSION） */
typedef struct MnpPluginInfo {
    uint32_t    abi_version;
    const char* name;         /* 短名（日志标识），如 "autovol" */
    const char* version;      /* 插件版本字符串 */
    const char* description;
} MnpPluginInfo;

/* 事件类型 */
enum {
    MNP_EVENT_LOAD = 0,   /* 媒体加载完成；str=文件路径 */
    MNP_EVENT_PLAY,       /* 恢复播放 */
    MNP_EVENT_PAUSE,      /* 暂停 */
    MNP_EVENT_SEEK,       /* seek 请求；arg=目标秒 */
    MNP_EVENT_EOF,        /* 自然播放到结尾 */
    MNP_EVENT_QUIT,       /* 本次播放会话结束（退出/切曲） */
    MNP_EVENT_TICK        /* 周期心跳（1s 节流）；arg=当前播放位置秒 */
};

typedef struct MnpEventData {
    int         event;    /* MNP_EVENT_* */
    double      arg;      /* 时间/位置类参数；无参数事件为 0 */
    const char* str;      /* 字符串参数（路径/文本）；无则 NULL。仅在回调内有效 */
} MnpEventData;

/* 宿主控制接口（init 时传入；指针仅在宿主存活期有效） */
typedef struct MnpPlayerApi MnpPlayerApi;
struct MnpPlayerApi {
    uint32_t abi_version;
    void* user_data;  /* 宿主内部，回调第一参数透传 */
    /* 执行控制命令（文本协议见文件头）。返回 0=已投递；<0=失败（未就绪/队列满/解析失败）。
     * 命令在渲染线程异步执行，本调用不等待执行结果。 */
    int (*exec_command)(void* user_data, const char* cmd);
    /* 查询状态 key→值（写入 buf，返回 buf；未知 key 返回 NULL）。
     * 近似读：从插件线程查询时不与渲染线程互斥。 */
    const char* (*query_state)(void* user_data, const char* key,
                               char* buf, uint32_t buf_size);
};

/* 插件导出函数签名 typedef（宿主 dlsym 解析用；插件按同签名定义即可） */
typedef const MnpPluginInfo* (*MnpPluginGetInfoFn)(void);
typedef int   (*MnpPluginInitFn)(MnpPlayerApi* api);
typedef void  (*MnpPluginEventFn)(const MnpEventData* ev);
typedef void  (*MnpPluginShutdownFn)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_PLUGIN_H */
