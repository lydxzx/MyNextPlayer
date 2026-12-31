#ifndef MNP_MEDIA_H
#define MNP_MEDIA_H

/* =====================================================================
 * 【媒体层 v1】播放列表面向内核之外：列表 CRUD/排序/循环/持久化/恢复。
 *
 * 边界：
 *   - **不依赖内核**。本层不知道 FFmpeg/解码/渲染；只管理"播什么"。
 *   - 前端/协调器从本层取 next/current URL，再调内核单 URL 播放入口
 *     （mnp_render_gl_start_url / 原生 PlayerController::load）。
 *   - 线程安全；所有字符串按 UTF-8 处理。
 *   - 持久化是简单文本格式（见实现），用于列表 + 当前项 + 恢复位置。
 * ===================================================================== */

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MNP_MEDIA_ABI_VERSION 1

#define MNP_MEDIA_OK           0
#define MNP_MEDIA_ERR_INVALID (-1)
#define MNP_MEDIA_ERR_RANGE   (-2)
#define MNP_MEDIA_ERR_IO      (-3)
#define MNP_MEDIA_ERR_STATE   (-4)
#define MNP_MEDIA_ERR_LIMIT   (-5)   /* 清单超限（文件 16 MiB / 单行 8 KiB / 10 万条） */
#define MNP_MEDIA_ERR_NOMEM   (-6)   /* 内存不足：C ABI 边界拦截 std::bad_alloc/length_error 等异常 */

/* 循环模式 */
#define MNP_MEDIA_REPEAT_OFF  0
#define MNP_MEDIA_REPEAT_LIST 1
#define MNP_MEDIA_REPEAT_ONE  2

typedef struct MnpMediaList MnpMediaList;

/* 【媒体层协调器】把"列表的下一曲"与"内核播放"连接起来：
 * 回调由宿主提供（通常调用内核的单 URL 播放入口），媒体层不依赖内核。
 * 列表必须比协调器活得久；回调在调用者线程执行，返回值 0=已交给内核。 */
typedef int (*MnpMediaPlayFn)(void* user, const char* url);
typedef struct MnpMediaCoordinator MnpMediaCoordinator;

MnpMediaCoordinator* mnp_media_coordinator_create(
    MnpMediaList* list, MnpMediaPlayFn play, void* user);
void mnp_media_coordinator_destroy(MnpMediaCoordinator* c);

/* 播放当前项（current=-1 时从 0 开始）。返回回调的返回码，失败为负数。 */
int mnp_media_coordinator_play_current(MnpMediaCoordinator* c);
/* 上/下一曲并播放。成功返回新下标；没有下一项返回 -1；
 * 回调失败返回 MNP_MEDIA_ERR_STATE（当前项已推进，宿主可重试）。 */
int mnp_media_coordinator_next(MnpMediaCoordinator* c);
int mnp_media_coordinator_prev(MnpMediaCoordinator* c);
/* 内核 EOF 事件入口：能前进并成功交给内核返回 1；已到末尾返回 0；
 * 回调失败返回负数。repeat=ONE 会重播当前项。 */
int mnp_media_coordinator_on_eof(MnpMediaCoordinator* c);

MnpMediaList* mnp_media_create(void);
void mnp_media_destroy(MnpMediaList* list);
int mnp_media_version(void);

/* CRUD。add/insert 返回新元素下标；其余成功返回 MNP_MEDIA_OK。 */
int mnp_media_add(MnpMediaList* list, const char* url);              /* 追加 */
int mnp_media_insert(MnpMediaList* list, int index, const char* url);
/* 带标题插入（标题可 NULL/空；运行时管理命令用）。返回插入下标或负错误码。 */
int mnp_media_insert_titled(MnpMediaList* list, int index, const char* url,
                            const char* title);
/* 带标题追加（title 可为 NULL/空；展示时回退 URL 的 basename）。 */
int mnp_media_add_titled(MnpMediaList* list, const char* url,
                         const char* title);
/* 追加 M3U 清单条目（相对路径按清单目录解析；#EXTINF 标题一并保存）。
 * 返回新增条数（>=0）；打不开 MNP_MEDIA_ERR_IO，参数错 ERR_INVALID，
 * 超出规模上限（文件 16 MiB / 单行 8 KiB / 10 万条）ERR_LIMIT（整体拒绝，不截断）。 */
int mnp_media_load_m3u(MnpMediaList* list, const char* path);
/* Playlist detection by CONTENT only (extension is ignored, so `.txt` and
 * `.m3u` behave the same): the first meaningful line is `#EXTM3U` / `#EXTINF`,
 * or the file head is plain text whose entries are URLs (http/https/udp/rtp/
 * rtsp/mms/file). Network addresses (`http(s)://...`) are never local playlists.
 * Returns 1 when the path is a playlist, 0 otherwise. */
int mnp_media_is_playlist_file(const char* path);
/* Parse a playlist (m3u/m3u8/plain text, one URL per line, #EXTINF title,
 * relative paths resolved against the playlist directory) and insert the
 * entries at `index`. Returns inserted count, or negative error code. */
int mnp_media_load_playlist_at(MnpMediaList* list, int index, const char* path);
int mnp_media_remove(MnpMediaList* list, int index);
int mnp_media_clear(MnpMediaList* list);
int mnp_media_count(const MnpMediaList* list);

/* 读元素。成功返回写入字节数（不含 0）；越界/参数错返回负数。 */
int mnp_media_get(const MnpMediaList* list, int index,
                  char* buf, size_t cap);
/* 读标题：显式标题（M3U #EXTINF / add_titled）优先，否则 URL basename。 */
int mnp_media_get_title(const MnpMediaList* list, int index,
                        char* buf, size_t cap);

/* 当前项。current 返回下标（空/未选=-1）；set_current 只接受有效下标。 */
int mnp_media_current(const MnpMediaList* list);
int mnp_media_set_current(MnpMediaList* list, int index);

/* 上下曲。返回新的当前下标；没有下一项（repeat=OFF 到端点）返回 -1。
 * 空列表返回 -1。current=-1 时 next→0、prev→末尾。 */
int mnp_media_next(MnpMediaList* list);
int mnp_media_prev(MnpMediaList* list);

/* 排序/移动/随机。按下标身份保留当前项（重复 URL 也不串位）；当前项无效保持 -1。 */
int mnp_media_move(MnpMediaList* list, int from, int to);
int mnp_media_sort(MnpMediaList* list);
int mnp_media_shuffle(MnpMediaList* list, unsigned int seed);

int mnp_media_set_repeat(MnpMediaList* list, int mode);
int mnp_media_get_repeat(const MnpMediaList* list);

/* 恢复位置（秒）。set_current 会把位置重置为 0；宿主可随后 set_position。 */
int mnp_media_set_position(MnpMediaList* list, double seconds);
double mnp_media_position(const MnpMediaList* list);

/* 持久化：列表 + current + position。load 会清空现有列表。 */
int mnp_media_save(MnpMediaList* list, const char* path);
int mnp_media_load(MnpMediaList* list, const char* path);

/* 【媒体层历史/续播】内核外保存"最后一条 URL + 位置"，用于跨会话恢复。
 * 内核只接收宿主算出的起始位置（不读配置/不写历史）。线程安全。 */
typedef struct MnpMediaHistory MnpMediaHistory;
MnpMediaHistory* mnp_media_history_create(const char* path);
void mnp_media_history_destroy(MnpMediaHistory* h);
int mnp_media_history_set(MnpMediaHistory* h, const char* url, double seconds);
/* 返回 1=有历史；0=没有；负数=参数错。 */
int mnp_media_history_get(MnpMediaHistory* h, char* url, size_t cap,
                          double* seconds);
int mnp_media_history_clear(MnpMediaHistory* h);
/* 【V2 按文件位置表】每条 URL 独立记忆续播位置（LRU 上限 512 条）。
 * set 同时更新"最后一条"与位置表；position_set 只动位置表。 */
int mnp_media_history_position_set(MnpMediaHistory* h, const char* url,
                                   double seconds);
/* 返回 1=有记忆；0=无；负数=参数错。 */
int mnp_media_history_position_get(MnpMediaHistory* h, const char* url,
                                   double* seconds);
/* 清除单条记忆（自然播完调用）；若它同时是"最后一条"则一并清除。
 * 全部记忆为空时删除历史文件。 */
int mnp_media_history_position_remove(MnpMediaHistory* h, const char* url);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_MEDIA_H */
