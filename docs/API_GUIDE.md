# MyNextPlayer 接入手册

面向调用方，不要求读源码。你可以用任意语言控制播放器，或者把引擎嵌进自己的窗口。

- 内核 ABI：`MNP_PLAYER_ABI_VERSION = 1`
- 渲染 ABI：`MNP_RENDER_ABI_VERSION = 3`
- 媒体层 ABI：`MNP_MEDIA_ABI_VERSION = 1`
- IPC：行文本协议（UTF-8，一行请求/一行应答），同一端口兼容 mpv 风格 JSON 模式
- 开关/环境变量：[SWITCHES.md](SWITCHES.md)（取值、默认值、0/1 语义与外部语言设置方式）
- 更新日期：2026-12-30

> 验证范围：Python、C# 示例在本机构建上实际跑过（C# socket 片段用 .NET
> Framework csc 编译运行；仓库内另有 C# P/Invoke 门禁）；Rust/Go/Node.js/
> Java 示例只依赖各自标准库的 TCP socket，本机没有对应工具链，未实际编译。
> 协议本身与语言无关，按第 2 节的收发格式即可对接。

## 30 秒版

**控制一个已经运行的播放器（任何语言）：**

1. 启动时加 `MNP_IPC_PORT=18923`；
2. 连 `127.0.0.1:18923`，发一行 `pause\n`，读一行 `OK\n`。

```python
# Python（仓库封装）
import sys
sys.path.insert(0, "python")
from mnp_control import MnpRemote
MnpRemote(port=18923).command("pause")
```

```c
/* C/C++ 宿主进程内（不是跨进程） */
mnp_player_pause(mnp_player_default());
```

**要在自己的窗口里显示视频**：用第 5 节的 `mnp_render_gl_start_url` +
`mnp_render_gl_render_frame`。

---

## 0. 先选接入方式

| 你的场景 | 推荐接口 | 需要链接 C 库吗 |
|---|---|---|
| 用 Python/Rust/Go/Node/Java/C# 控制**已经在运行**的播放器 | **IPC**（TCP 或 Unix socket） | 否 |
| C/C++ 把播放引擎嵌进自己的进程，自己提供 GL 窗口 | **C ABI**：`mnp_render` + `mnp_player` | 是 |
| 管理播放列表、M3U、历史、恢复位置 | `mnp_media` C ABI / `mnp_media_service` / REST | 可选 |
| Python 快速控制 | `MnpRemote`（IPC 封装） | 否 |
| 只想要 HTTP | 媒体层 REST（**只能管列表，不能暂停/seek**） | 否 |

两条最重要的边界：

1. **播放器内核只播一条 URL。** 列表、下一曲、循环、历史都在媒体层，不在内核里。
2. **REST 不是播放控制接口。** `/pause`、`/seek` 这类路径不存在；播放控制走 IPC 或 C ABI。

---

## 0.5 预编译 SDK：libmnp（推荐给第三方）

`build-win/sdk/libmnp-1/`（`cmake --build build-win --target sdk --config Release`
生成）就是"mpv 的 libmpv-2.dll"对应物：

| 文件 | 说明 |
|---|---|
| `libmnp-1.dll` | 播放内核 + 渲染 + 控制 + 媒体列表，一个库（运行时唯一必带文件） |
| `libmnp-1.lib` | Windows 导入库，只给 C/C++ 调用方链接用；ctypes / `LoadLibrary` 不需要，部署时不用带 |
| `include/mnp/{client,render,media,plugin,version}.h` | 公开入口头；`#include "mnp/client.h"` 即可 |
| `include/{control,media,plugin}/*.h` | 聚合头直接引用它们（`mnp/client.h` → `control/mnp_player.h` 等），整棵树都要保留 |
| （仅 `MNP_STATIC_LIB=OFF` 时）FFmpeg 运行库 | `$FFMPEG_ROOT/bin` 整个目录（当前包为 7 个 DLL + 3 个可执行文件）；`MNP_STATIC_LIB=ON` 时为单文件，无其它 DLL |

OSD 图标字体已在构建期编进二进制，SDK 目录不需要 `fonts/`。
Linux 产物在 `build/sdk/libmnp-1/`，三个 `.so` 名字是同一个库：
`libmnp.so.1.0.0` 是库体（SONAME `libmnp.so.1`），`libmnp.so.1` 是运行期名字，
`libmnp.so` 是链接期名字（`-lmnp`）。部署只需 `libmnp.so.1`；编译还需 `libmnp.so`
与 `include/`。Linux 端动态依赖 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`）内由 `scripts/build_linux_deps.sh` 源码构建的 FFmpeg 9.0.2 共享库（soname 主版本 `libavcodec.so.63`、`libavformat.so.63`、`libavutil.so.61`、`libswscale.so.10`、`libswresample.so.7`），不是发行版自带的 FFmpeg。

调用方启动时先校验版本，再调用其它接口：

```c
#include "mnp/version.h"
#include "mnp/client.h"
#include "mnp/render.h"

int v = mnp_client_api_version();
if (!MNP_CLIENT_API_COMPATIBLE(v)) {
    fprintf(stderr, "libmnp ABI mismatch: runtime 0x%08x, built 0x%08x\n",
            v, MNP_CLIENT_API_VERSION);
    return 1;
}
/* 渲染：mnp_render_gl_start_url / render_frame / stop
 * 控制：mnp_player_default + mnp_player_pause/seek/get_state/... */
```

规则：major 相同即 ABI 兼容；结构体只许尾部追加（首字段 `abi_version` 由库
回填）；破坏性变更升 major 并换库文件名（`libmnp-2`），新旧库可共存。
`mnp_render.dll` / `mnp_media.dll` 继续提供（原生 exe 等既有调用方使用），
行为与 `libmnp-1.dll` 内的同名 API 一致。

## 1. 启动播放器并打开 IPC

IPC 默认关闭，必须显式给端口或 Unix socket 路径。

### Windows

```bat
chcp 65001 >nul
set MNP_IPC_PORT=18923
build-win\Release\jishi_player.exe --backend d3d11 "D:\video\test.mkv"
```

（历史说明：曾提供 `qt_remote\launch.cmd` / `MyNextPlayerQt.bat` 的 Qt 嵌入式前端入口，
已随 Qt 前端移除；原生播放器即完整入口，拖拽可用根目录 `mnp_win_play.bat`。）

### Linux

```bash
export MNP_IPC_PORT=18923
./build/jishi_player --backend gl /media/test.mkv

# 或者 Unix socket（仅 Linux）
MNP_IPC_SOCK=/tmp/mnp.sock ./build/jishi_player /media/test.mkv
```

启动成功的日志：

```
[IPC] listening on 127.0.0.1:18923
# 或
[IPC] listening on unix:/tmp/mnp.sock
```

说明：

- TCP 只绑定 `127.0.0.1`，不对外网开放；Unix socket 仅本机。
- Windows 只支持 TCP：**不要设置 `MNP_IPC_SOCK`**（设置后 IPC 启动会失败，不会回退到端口）。
- 同一个播放器可以接多个客户端，命令按到达顺序处理。
- `MNP_IPC_PORT` 和 `MNP_IPC_SOCK` 同时给时，Unix socket 优先（Linux）。
- 没有 IPC 环境变量时播放器行为完全不变。

---

## 2. IPC 行协议（任何语言）

连接后按行收发：

```
<一行请求>\n
<一行应答>\n
```

编码固定 UTF-8。应答共五种形态：

| 应答 | 含义 |
|---|---|
| `OK` | 命令已**入队**（不代表已经执行完成） |
| `ERR <原因>` | 失败，原因见下表 |
| `state`/数值查询的原始值 | 例如 `12.345` |
| `EVENT <id> <arg> <str>` | `poll` 有事件 |
| `CHANGE <key> <value>` | `observe` 订阅的属性值发生变化时异步推送（无请求触发） |
| `NONE` | `poll` 本轮无事件 |

`ERR <原因>` 的取值（`src/control/mnp_ipc.cpp:221-253`）：

| 应答 | 含义 |
|---|---|
| `ERR empty` | 发了空行 |
| `ERR arg` | 参数错（如 `set` 缺值） |
| `ERR parse` | 命令拼写错或参数越界 |
| `ERR full` | 命令队列满（或单连接 `observe` 订阅数超过 32） |
| `ERR unknown` | `state <key>` 的 key 不认识（或 `observe` 订阅了未知 key） |
| `ERR set` | `set <key> <value>` 被拒绝 |

### 2.0 属性订阅 `observe` / `unobserve`

除了一问一答，连接还可以订阅状态键的属性变化（等价 mpv `observe_property`）：

```
→ observe pos 100
← OK
...
← CHANGE pos 12.345        （异步推送，值变化时才推，按订阅周期节流）
→ unobserve pos
← OK
→ unobserve                （无参：清空本连接全部订阅）
← OK
```

- `observe <key> [interval_ms]`：`key` 必须为 `state` 支持的键（未知键返回 `ERR unknown`）；
  `interval_ms` 缺省 `200`，范围 `50..60000`，非法返回 `ERR arg`；单连接最多 32 个订阅（超出 `ERR full`）；
  重订阅同一 key 会更新周期并立即重推一次当前值。首帧推送在注册后立即发生（即使值未变）。
- 推送行 `CHANGE <key> <value>` 与命令应答共用同一连接流，客户端要按行前缀区分；
  值的 CR/LF 会被替换为空格、截断到 4096 字节以保持单行协议。
- 订阅按连接隔离，断开连接自动清理；同一 key 的值未变化时不推送。

### 2.0.1 JSON IPC 模式（mpv 风格）

同一端口支持 JSON IPC：客户端**首次发送以 `{` 开头的行**即锁定该连接的 JSON 模式，此后请求应答与异步事件全部为单行 JSON；发送普通文本行的连接保持行协议，两者可并存（同一连接不混用）。

```json
{"command": ["get_property", "time-pos"], "request_id": 1}
← {"data": 12.345, "error": "success", "request_id": 1}
{"command": ["set_property", "sub-delay", 1.25], "request_id": 2}
← {"error": "success", "request_id": 2}
{"command": ["observe_property", 10, "volume"], "request_id": 3}
← {"error": "success", "request_id": 3}
← {"event": "property-change", "id": 10, "name": "volume", "data": 100}
```

支持的 `command` 数组：

| 命令 | 说明 |
|---|---|
| `get_property <name>` | 按属性类型返回数值 / 布尔 / 内嵌 JSON 对象 / 字符串 |
| `get_property_string <name>` | 始终把原始值以字符串返回 |
| `set_property <name> <value>` | 只走播放参数白名单（或 `pause` 布尔值）；返回 `success` 或错误 |
| `set_property_string <name> <value>` | `set_property` 的别名（同样接受字符串/数字/布尔值） |
| `observe_property <id> <name>` / `unobserve_property <id>` | 属性订阅，`id` 为非负整数，周期 200ms，单连接上限 32 |
| `observe_property_string <id> <name>` | 同 `observe_property`，但事件 `data` 恒为字符串 |
| `client_name` | 返回本连接的客户端名 `ipc-N`（`data` 为字符串） |
| `get_time_us` | 返回单调时钟微秒数（整数，任意起点，用于测时差/心跳） |
| `get_version` | 返回本实现 JSON IPC 协议版本（当前为 `1`，不是 mpv 版本号） |
| `request_log_messages <level>` | 开启 `log-message` 事件推送；`level` 为 `no`/`fatal`/`error`/`warn`/`info`/`v`/`debug`/`trace`，`no` 关闭 |
| `enable_event <name>` / `disable_event <name>` | 事件开关，`name` 为 `all`/`property-change`/`client-message`/`log-message`；未知事件返回 `invalid parameter` |
| `script-message <arg...>`（别名 `client-message`） | 向所有 JSON 连接（含发送者）广播 `client-message` 事件 |
| `script-message-to <client_name> <arg...>` | 仅向指定客户端名广播同一事件；目标不存在返回 `invalid parameter` |
| 其他命令总线命令 | 参数数组按空格拼成文本命令，经 `CommandBus::parse` 校验后入队 |

`log-message` 事件格式：`{"event":"log-message","prefix":"Tag","level":"info","text":"...","terminal":false}`。`request_log_messages` 只推送**请求之后**新产生的日志（不回溯历史）；`prefix` 取自日志行的 `[Tag]`，`level` 为 `error`/`warn`/`info`/`debug`（`fatal` 归入 `error`，`v`/`trace` 归入 `debug`）。每连接每轮最多推 64 条、输出积压过半的慢客户端跳过本轮日志（日志事件允许丢弃）；`disable_event log-message` 与 `request_log_messages no` 都会停止推送，重新启用后不补发禁用期间的日志。`enable_event property-change` 在从禁用恢复时会让已有订阅立即按当前值推一次。

`client-message` 事件格式：`{"event":"client-message","args":["arg1","arg2"]}`。参数只接受字符串/数字/布尔（数字与布尔转成字符串），最多 32 个、单个 ≤4096 字节、总长 ≤8192 字节，含控制字符或非标量（对象/数组/null）返回 `invalid parameter`。发送者先收到命令回执（`{"error":"success",...}`），随后才收到事件；行协议连接没有事件通道、不接收该事件，但同样可以发送 `script-message <arg...>` / `script-message-to <client_name> <arg...>` 文本行（参数按空白分隔，只回 `OK` 或 `ERR`）。

`error` 取值：`success`、`invalid JSON`、`invalid parameter`、`property unavailable`、`command not found`、`queue full`。`request_id` 若存在则原样回传（支持数字或字符串）。

属性名映射（`time-pos`→`pos`、`duration`→`dur`、`pause`→`paused`、`audio-delay`→`audio_delay`、`sub-delay`→`sub_delay`、`track-list`→`track_list`、`audio-device`→`audio_device`；另支持 `volume`、`speed`、`width`、`height`、`eof`、`playlist`、`chapters`、`meta`、`streams`、`diag`、`sub-scale`、`sub-outline`、`sub-color`、`sub-font` 及下划线别名）。数值属性以 JSON 数字返回，`playlist`/`track-list` 等 JSON 状态以内嵌对象返回；`get_property` 对未知键或不可解析数值返回 `property unavailable`。安全边界与行协议一致：状态快照键不可通过 `set_property` 伪造。

### 2.1 命令表

命令是异步的：返回 `OK` 后，实际动作由播放器主循环执行。需要确认结果时轮询状态。

| 命令 | 参数 | 说明 |
|---|---|---|
| `play` | 无 | 从当前位置继续播放；EOF 后从 0 重播 |
| `pause` | 无 | 暂停（片尾 keep-open 时也算 paused） |
| `toggle` | 无 | 播放/暂停切换 |
| `seek <秒>` | >= 0 | 绝对跳转；执行层会钳到片长 |
| `seek_by <秒>` | 任意 | 相对跳转，负数为后退；基准 = `max(当前显示位置, 上次请求目标)`——关键帧落点落后目标一个 GOP 时，连按仍能逐段前进 |
| `volume <0..150>` | 0..150 | 音量，超过 100 为 boost |
| `speed <0.25..4>` | 0.25..4.0 | 播放速度 |
| `screenshot` | 可选 `[png\|jpg\|ppm] [video\|window]` | 截图到播放器工作目录，文件名 `screenshot_YYYYMMDD_HHMMSS.<ext>`；无参时按 `MNP_SCREENSHOT_FORMAT` / 配置 `screenshot.format`（默认 `ppm`）与 `MNP_SCREENSHOT_SUBTITLES` / `screenshot.subtitles`（默认含叠加层）执行。`video` 只截视频画面（不含字幕/OSD/控制栏），`window` 含叠加层 |
| `diag_export` | 无 | 原子导出脱敏诊断报告到播放器工作目录 `diag_report_YYYYMMDD_HHMMSS.json`；IPC 返回 `OK <文件名>` 或 `ERR export`（原生播放器默认键 `D`） |
| `fullscreen` | 无 | 切换全屏 |
| `view_mode` | 无 | 循环切换画面模式 |
| `sub_toggle` | 无 | 字幕开关 |
| `sub_track` | 无 | 循环切换字幕轨 |
| `audio_track` | 无 | 循环切换音轨 |
| `sub_track_set <下标>` | `-1` 或 `0..n-1` | 按索引选择外挂字幕轨；`-1` 关闭字幕；越界拒绝 |
| `audio_track_set <下标>` | `0..n-1` | 按索引选择音轨；越界拒绝 |
| `audio_delay <秒>` | `-10..10` | 设置音频相对视频的延迟；正值=音频延后于视频，负值=音频提前 |
| `audio_delay_by <秒>` | `-10..10` | 在当前音频延迟上增减（如 `audio_delay_by 0.1`）；最终钳在 `[-10, 10]` |
| `sub_delay <秒>` / `sub_delay_by <秒>` | `-10..10` | 字幕延迟绝对设置 / 相对增减；正值=字幕延后 |
| `sub_scale <倍率\|reset>` | `0.1..5.0` 或 `reset` | 运行时字幕字号倍率；`reset` 回落 env/config 默认 |
| `sub_outline <宽度\|reset>` | `0..10` 或 `reset` | 运行时字幕描边宽度；`reset` 回落默认 |
| `sub_color <RRGGBB\|&HAABBGGRR\|reset>` | 颜色串或 `reset` | 运行时字幕主色；`reset` 回落默认 |
| `sub_font <字体名\|reset>` | 字体名（≤256 字节）或 `reset` | 运行时字幕字体；`reset` 回落默认 |
| `audio_device <名称>` | 设备名原文，可含空格 | 按名称选择音频输出设备；空参数拒绝 |
| `audio_device_next` | 无 | 循环切换音频输出设备 |
| `audio_device_default` | 无 | 恢复系统默认音频输出设备 |
| `frame_step` | 无 | 暂停状态下单帧步进 |
| `ab_loop` | 无 | A-B 循环标记/清除 |
| `next` | 无 | 请求下一曲（转发给宿主；宿主没注册 handler 时被忽略） |
| `prev` | 无 | 请求上一曲（同上） |
| `loadfile <路径>` | 路径原文，可含空格 | 由宿主播放列表接住；不打断当前播放 |
| `playlist_add <url>\|<标题>` | 原文，可含空格 | 追加到播放列表末尾；`|` 后为可选标题；清单文件按批量展开追加；返回 `OK` 但列表归属宿主，需宿主注入播放列表 sink 才生效 |
| `playlist_insert <下标> <url>\|<标题>` | 下标 0..n | 插入到指定位置 |
| `playlist_remove <下标>` | 0..n-1 | 移除指定项 |
| `playlist_play <下标>` | 0..n-1 | 切到指定项并播放 |
| `playlist_clear` | 无 | 清空播放列表 |
| `playlist_shuffle [种子]` | 非负整数；缺省按时间 | 随机打乱列表 |
| `playlist_sort [url]` | 无或 `url` | 按 URL 升序排序（保留当前项指向） |
| `playlist_repeat [off\|list\|one]` | 缺省=循环切换 | 设置/切换循环模式 |
| `playlist_save [路径]` | 缺省 `~/.mnp_media_list` | 保存列表 + 当前项 + 位置 |
| `playlist_load <路径>` | 路径原文 | 清空现有列表后载入 |
| `chapter_next` | 无 | 跳到下一章节开头（无章节时拒绝） |
| `chapter_prev` | 无 | 跳到上一章节开头（当前章节开头 2.5s 内再按回上一章） |
| `chapter_seek <下标>` | 0..n-1 | 跳到指定章节开头 |
| `osd <文本>` | 任意文本 | 在 OSD 显示 2 秒 |
| `quit` | 无 | 请求结束播放会话（原生播放器会退出进程；嵌入宿主自行决定窗口去留） |

### 2.2 状态查询

```
state <key>
```

返回原始字符串；未知 key 返回 `ERR unknown`。数值统一用 `.` 小数点，时间单位是秒。

| key | 类型 | 含义 |
|---|---|---|
| `pos` | 秒 | 当前播放位置，已钳在 `[0, dur]` |
| `dur` | 秒 | 总时长；`0` = 未知（直播/未解析） |
| `volume` | 整数 | 0..150 |
| `speed` | 小数 | 0.25..4.0 |
| `paused` | `0`/`1` | 是否暂停（包含片尾 keep-open） |
| `eof` | `0`/`1` | 是否已到片尾 |
| `audio_device` | 字符串 | 实际音频设备名；空 = 默认 |
| `audio_delay` | 秒 | 当前音频延迟补偿（`-10..10`，默认 `0.000`；正=音频延后） |
| `track_list` | JSON | 音轨与外挂字幕轨清单：`{"audio":[{"index":0,"name":"..."}],"audio_active":0,"subtitle":[{"index":0,"name":"..."}],"subtitle_active":-1}`；`subtitle_active=-1` 表示字幕关闭，名称按要求做 JSON 转义 |
| `playlist` | JSON | 播放列表运行时状态：`{"count":n,"current":i,"repeat":"off\|list\|one","items":[{"index":0,"title":"...","url":"..."}]}`；`url` 为原文（本机可信通道，不脱敏，勿写日志）；宿主未注入列表 sink 时恒为空列表 |
| `chapters` | JSON | 容器章节：`[{"index":0,"start":0.000,"end":12.500,"title":"..."}]`；无章节返回 `[]` |
| `meta` | JSON | 容器元数据键值：`{"title":"...","artist":"..."}`；键值按 JSON 转义；无元数据返回 `{}` |
| `streams` | JSON | 全部流的可展示信息：`[{"index":0,"type":"video","codec":"hevc","language":"und","width":3840,"height":2160,"fps":50.000},{"index":1,"type":"audio","codec":"aac","language":"chi","sample_rate":48000,"channels":2,"default":true}]`；视频含宽高/帧率、音频含采样率/声道，`default` 仅在 AV_DISPOSITION_DEFAULT 时出现 |
| `width` | 像素 | 视频源宽；0 = 未知 |
| `height` | 像素 | 视频源高；0 = 未知 |
| `renders` | 整数 | 实例生命周期累计实际送显成功帧数（只有渲染器回报成功后 +1；load/换台/stop 不复位；headless 无送显恒为 0；不等同 SYNCDBG 入口计数） |
| `drops` | 整数 | 实例生命周期累计同步策略丢帧数（仅 DropOne/BatchDrop，不随 SYNCDBG 窗口复位；不含 seek 清队、重锚、直播 PTS 阶跃、联合起播窗、interop 失败、解码 NONREF 跳帧等） |
| `sync_diff_ms` | 毫秒 | 最近一次有效同步判定余量 `video_time - audio_time`（三位小数）；首帧前/纯音频/无有效 PTS 时恒为 `0.000`，不代表已对齐；NaN/Inf 回落 `0.000`，负零归正 |
| `queue` | 整数 | 当前视频帧队列深度 |
| `fps` | 小数 | 最近统计窗口实际上屏帧率（两位小数） |
| `decode_ms` | 毫秒 | 解码平均耗时（三位小数） |
| `render_ms` | 毫秒 | 渲染整圈平均耗时（三位小数） |
| `gpu_pass_ms` | 毫秒 | GPU 视频 pass 实测耗时（三位小数；`<0` 无 GPU timer 能力，`0` 样本未回，`>0` 实测） |
| `decode_backend` | 字符串 | 实际解码后端（`SOFTWARE`/`D3D11VA`/`CUDA`/`VAAPI`/`VULKAN` 等） |
| `render_backend` | 字符串 | 规范渲染后端名（`gl`/`d3d11`/`vk`/`sw`） |
| `stall_cause` | 字符串 | 自动卡顿归因 token：`none`/`paused`/`eof`/`decode`/`render`/`gpu`/`starved`/`sync`；仅当检测到丢帧增长时更新，按内容帧间隔 85% 判定主瓶颈，未发现耗时瓶颈时队列空判 `starved`、否则判 `sync` |
| `metrics_json` | JSON | 上述结构化指标的单键 JSON 快照（含 `renders/drops/fps/queue/sync_diff_ms/decode_ms/render_ms/gpu_pass_ms/decode_backend/render_backend/stall_cause/width/height/paused/eof`；数值均有限，字符串已转义） |

后 12 项是只读诊断指标，直接从管线状态/原子计数读取（`queue` 读取队列深度时加锁），不写日志文件，可用于播放监控、自动化基准或嵌入宿主诊断面板；`renders`/`drops` 是**管线实例生命周期累计值**，load/换台/stop 不复位，基准脚本应取窗口前后差值而不是绝对零值；同一实例播放列表切歌时“单曲 0 帧呈现”判据内部用本场基线求差，不影响外部累计语义。需要一次取全量结构化指标时直接查询 `metrics_json`，无需解析日志文本。原生播放器顶栏统计行在发生丢帧归因时还会追加 `CAUSE <token>`，`none` 不显示。

读取的是即时快照（播放中宿主把状态查询直连管线），不是渲染循环每 500ms 写入的状态缓存；但 provider 仅在播放会话内注册，`stop()` 后或宿主未接管时 `state` 会回退到 500ms 节流快照表，最长约 500ms 滞后。高频轮询仍建议 100–200ms 一次。

### 2.3 事件

```
poll
```

有事件时返回：

```
EVENT <event_id> <arg> <str>
```

没有事件返回 `NONE`。事件行**固定三段** `EVENT <id> <arg> <str>`（应答由
`snprintf("EVENT %d %.6f %s")` 生成；`str` 为空时行尾会留一个空格）。解析时
先去掉 `EVENT ` 前缀，再按空格切两刀得到 id/arg/str，`str` 可能是空串但字段
始终存在。

| id | 名称 | arg | str | 何时产生 |
|---|---|---|---|---|
| 0 | `LOAD` | 0 | 路径 | **仅插件层；IPC 客户端不保证收到** |
| 1 | `PLAY` | 当前秒 | 空 | 恢复播放 |
| 2 | `PAUSE` | 当前秒 | 空 | 暂停 |
| 3 | `SEEK` | 目标秒 | 空 | seek 完成 |
| 4 | `EOF` | 片尾秒 | 空 | 自然播到结尾 |
| 5 | `QUIT` | 当前秒 | 空 | 会话结束/退出 |
| 6 | `TICK` | 当前秒 | 空 | **仅插件层；IPC 客户端请用 `state pos`** |

`EOF` 只表示“播到结尾”，不会自动切歌。切歌逻辑属于宿主/媒体层。

### 2.4 原始会话示例

```
→ pause
← OK
→ state pos
← 12.345
→ state dur
← 634.200
→ seek 30
← OK
→ poll
← EVENT 3 30.000
→ quit
← OK
```

### 2.5 `state` 与 `set`

除了只读状态，IPC 还接受：

```
set <key> <value>
```

这是宿主写入状态快照的通道（主要给宿主/插件用）。普通控制客户端**不要**用它模拟播放状态；暂停请用 `pause`，seek 请用 `seek`。

### 2.6 脱敏诊断报告 `diag`

```
diag
```

无需参数，返回**单行 JSON**（保证以 `{` 开头、`}` 结尾，无换行），适合直接粘给他人排障或喂给自动化脚本。

```json
{"schema":1,"version":"1.0","build":"f58429f","platform":"windows","rss_mb":123.4,"renders":12345,"drops":3,"fps":29.97,"queue":4,"sync_diff_ms":-3.250,"decode_ms":0.512,"render_ms":0.800,"gpu_pass_ms":2.250,"decode_backend":"d3d11va","render_backend":"d3d11","stall_cause":"render","width":3840,"height":2160,"paused":1,"eof":0}
```

`diag_export` 无需参数，把同一份脱敏报告以 `.tmp` + 原子改名写到当前工作目录的 `diag_report_YYYYMMDD_HHMMSS.json`，返回 `OK <文件名>`（失败 `ERR export`）。

| 字段 | 类型 | 来源 / 口径 |
|---|---|---|
| `schema` | 整数 | 固定 `1`（随字段增减升级） |
| `version` | 字符串 | 客户端 API 版本（`MNP_CLIENT_API_MAJOR.MINOR`） |
| `build` | 字符串 | 进程构建 head（`git rev-parse --short HEAD`，未注入时为 `unknown`） |
| `platform` | 字符串 | `windows` / `linux` / `other` |
| `rss_mb` | 小数(1位) | 本进程常驻工作集大小（MB；Windows 为 WorkingSetSize，与日志 MEM 同口径）；取不到为 `-1.0` |
| `renders` | 整数 | 同 `state renders`（实例生命周期累计送显成功帧）；不可用 `-1` |
| `drops` | 整数 | 同 `state drops`（实例生命周期累计同步策略丢帧）；不可用 `-1` |
| `fps` | 小数(2位) | 同 `state fps`；不可用 `-1.00` |
| `queue` | 整数 | 同 `state queue`；不可用 `-1` |
| `sync_diff_ms` | 小数(3位) | 同 `state sync_diff_ms`；不可用 `-1.000` |
| `decode_ms` | 小数(3位) | 同 `state decode_ms`；不可用 `-1.000` |
| `render_ms` | 小数(3位) | 同 `state render_ms`；不可用 `-1.000` |
| `gpu_pass_ms` | 小数(3位) | 同 `state gpu_pass_ms`（`<0` 无 GPU timer，`0` 样本未回）；不可用 `-1.000` |
| `decode_backend` | 字符串 | 同 `state decode_backend`，经过 token 脱敏；不可用 `unknown` |
| `render_backend` | 字符串 | 同 `state render_backend`，经过 token 脱敏；不可用 `unknown` |
| `stall_cause` | 字符串 | 同 `state stall_cause`，经过 token 脱敏；不可用 `unknown` |
| `width` / `height` | 整数 | 同 `state width` / `height`；不可用 `0` |
| `paused` / `eof` | `0`/`1` | 同 `state paused` / `eof` |

**脱敏与隐私（硬约束）**：

- 报告**只由上述白名单字段组成**，不包含文件路径、URL、媒体名、播放列表、音频设备全名、用户名等任何用户数据；
- 所有字符串字段（`version`/`build`/`platform`/`decode_backend`/`render_backend`/`stall_cause`）只允许 `[A-Za-z0-9._+-]`，出现任何其它字符（路径分隔符、空格、中文等）**整串替换为 `redacted`**；空串为 `unknown`；
- 数值项解析失败或非有限（`nan`/`inf`）一律回落到 `-1`，不会把 `nan`/`inf` 写进 JSON；
- provider 不可用（例如嵌入宿主尚未接管、或未开始播放）时仍返回合法 JSON，各指标为 `-1`/`unknown`/`0`；
- 与 `state metrics_json` 的区别：`diag` 额外带 `version`/`build`/`platform`/`rss_mb` 并经 token 脱敏、字段顺序/格式固定，作为**对外分享用的诊断快照**；`metrics_json` 更接近原始键值、不做脱敏，属于本机内部/可信调用方口径。

---

## 3. 各语言示例：暂停 / 跳转 / 读状态

以下都只依赖 TCP socket，不需要链接任何 C 库。把端口换成你的 `MNP_IPC_PORT`。

### 3.1 Python（推荐用仓库封装）

```python
import sys
sys.path.insert(0, "python")
from mnp_control import MnpRemote

with MnpRemote(port=18923) as r:
    print("pause ->", r.command("pause"))
    print("pos   ->", r.get_state("pos"), "/", r.get_state("dur"))
    print("seek  ->", r.command("seek 30"))

    # 非阻塞取事件；生产代码里放在 100–500ms 的循环里
    ev = r.poll()
    if ev:
        print("event ->", ev)   # (event_id, arg, str)
```

### 3.2 Rust（标准库，无第三方 crate）

```rust
use std::io::{BufRead, BufReader, Write};
use std::net::TcpStream;

fn main() -> std::io::Result<()> {
    let mut stream = TcpStream::connect("127.0.0.1:18923")?;
    let mut reader = BufReader::new(stream.try_clone()?);

    for cmd in ["pause", "seek 30", "state pos"] {
        stream.write_all(format!("{}\n", cmd).as_bytes())?;
        stream.flush()?;
        let mut reply = String::new();
        reader.read_line(&mut reply)?;
        print!("{} -> {}", cmd, reply);
    }
    Ok(())
}
```

Rust 也可以直接 FFI 绑定 C ABI（见第 5 节），但**先建议用 IPC**：不需要处理 DLL 搜索路径、调用约定和回调生命周期。

### 3.3 Go

```go
package main

import (
    "bufio"
    "fmt"
    "net"
)

func main() {
    conn, err := net.Dial("tcp", "127.0.0.1:18923")
    if err != nil {
        panic(err)
    }
    defer conn.Close()
    r := bufio.NewReader(conn)
    for _, cmd := range []string{"pause", "seek 30", "state pos"} {
        fmt.Fprintf(conn, "%s\n", cmd)
        line, _ := r.ReadString('\n')
        fmt.Printf("%s -> %s", cmd, line)
    }
}
```

### 3.4 Node.js

```js
const net = require("net");

const sock = net.connect(18923, "127.0.0.1");
sock.setEncoding("utf8");
sock.on("connect", () => sock.write("pause\n"));

let buf = "";
sock.on("data", (chunk) => {
  buf += chunk;
  const i = buf.indexOf("\n");
  if (i >= 0) {
    console.log("reply:", buf.slice(0, i));
    sock.end();
  }
});
```

真实项目里把发送/接收做成请求-应答队列，不要在同一个连接上并发盲写。

### 3.5 Java / Kotlin

```java
import java.io.*;
import java.net.Socket;
import java.nio.charset.StandardCharsets;

public class PauseDemo {
    public static void main(String[] args) throws Exception {
        try (Socket socket = new Socket("127.0.0.1", 18923);
             BufferedReader in = new BufferedReader(
                 new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
             Writer out = new OutputStreamWriter(
                 socket.getOutputStream(), StandardCharsets.UTF_8)) {
            for (String cmd : new String[]{"pause", "seek 30", "state pos"}) {
                out.write(cmd + "\n");
                out.flush();
                System.out.println(cmd + " -> " + in.readLine());
            }
        }
    }
}
```

### 3.6 C#

```csharp
using System;
using System.IO;
using System.Net.Sockets;
using System.Text;

class PauseDemo {
    static void Main() {
        using (var client = new TcpClient("127.0.0.1", 18923))
        using (var stream = client.GetStream())
        using (var reader = new StreamReader(stream, Encoding.UTF8)) {
            foreach (var cmd in new[] { "pause", "seek 30", "state pos" }) {
                var bytes = Encoding.UTF8.GetBytes(cmd + "\n");
                stream.Write(bytes, 0, bytes.Length);
                Console.WriteLine(cmd + " -> " + reader.ReadLine());
            }
        }
    }
}
```

C# 要访问媒体层 C ABI 时可直接 P/Invoke，现成示例：
`examples/media_csharp/MediaDemo.cs`（UTF-8 手工编组、回调保活都有）。

### 3.7 Shell（bash `/dev/tcp`）

```bash
exec 3<>/dev/tcp/127.0.0.1/18923
printf 'pause\n' >&3
read -r reply <&3
echo "$reply"
exec 3<&-
```

---

## 4. 行为与范围

- **异步**：`OK` 只代表命令入队；不要用它判断 seek 已完成。需要确认时轮询 `state pos` 或等 `EVENT 3`。
- **范围在解析层拒绝**：`volume` 超出 0..150、`speed` 超出 0.25..4、负数 `seek` 会直接返回 `ERR parse`，不会静默钳位。
- **EOF 语义**：EOF 后 `paused=1`、`eof=1`；再 `play` 从 0 重播；EOF 后 `seek` 到中段再 `play` 从该处继续。
- **next/prev**：只有宿主注册了媒体导航 handler 才有效（原生 jishi_player 宿主的 `src/main.cpp` 已注册）。headless 嵌入者要么自己用媒体层，要么不依赖这两个命令。
- **截图位置**：播放器进程的当前工作目录。
- **无鉴权**：IPC 只在本机回环地址/Unix socket 上，适合本机自动化；不要把它暴露到公网。
- **命令队列**：队列满返回 `ERR full`，客户端应退避重试。

---

## 5. 进程内 C ABI（C / C++ / Rust FFI）

### 5.1 库与头文件

| 库 | Windows 产物 | Linux 产物 | 导出 |
|---|---|---|---|
| 渲染 + 播放内核 | `build-win/src/core/Release/mnp_render.dll` + `.lib` | `build/src/core/libmnp_render.so` | `mnp_render_*`、`mnp_player_*`、`mnp_ctl_*` |
| 媒体层 | `build-win/Release/mnp_media.dll` | `build/src/core/libmnp_media.so` | `mnp_media_*` |

头文件：

- `include/control/mnp_render.h` — 嵌入渲染
- `include/control/mnp_player.h` — 类型化播放控制/状态/事件
- `include/control/mnp_control.h` — 底层 CommandBus 控制通道
- `include/media/mnp_media.h` — 列表/历史/持久化

Windows 上的 `mnp_render.dll` 依赖 FFmpeg/SDL 等 DLL，运行时把 `build-win/Release` 加入 `PATH` 或与应用同目录。注意：`build-win/Release/mnp_render.dll` 可能是旧副本，**以 `build-win/src/core/Release/` 下的为准**。

### 5.2 C ABI 约定

- 调用约定：Cdecl；函数名不做 C++ 修饰（头文件已 `extern "C"`）。
- 字符串：UTF-8，以 NUL 结尾；输出缓冲由调用方提供。
- 句柄不透明，只能通过对应 destroy 释放；不要跨 DLL 释放。
- 所有控制函数线程安全；控制命令异步入队。
- 调用前先校验版本：`mnp_player_version()` / `mnp_render_version()` / `mnp_media_version()`。

### 5.3 类型化控制 API（`mnp_player.h`）

| 函数 | 作用 |
|---|---|
| `mnp_player_default()` | 取进程内默认播放器（无需创建） |
| `mnp_player_play/pause/toggle` | 控制播放 |
| `mnp_player_seek(seconds)` / `seek_by(delta)` | 跳转 |
| `mnp_player_set_volume(0..150)` / `set_speed(0.25..4)` | 音量/速度 |
| `mnp_player_toggle_subtitle` / `next_subtitle_track` / `next_audio_track` | 字幕/音轨 |
| `mnp_player_ab_loop` / `frame_step` | 功能 |
| `mnp_player_screenshot` / `mnp_player_screenshot_ex(format, include_overlays)` | 截图（扩展版支持 `ppm\|png\|jpg` 与含/不含叠加层） |
| `mnp_player_set_subtitle_track(index)` / `set_audio_track(index)` | 按索引选轨（`-1` 关字幕；越界拒绝） |
| `mnp_player_set_audio_delay(seconds)` / `adjust_audio_delay(delta)` | 音频延迟补偿 |
| `mnp_player_set_audio_device(name)` / `next_audio_device` | 音频设备 |
| `mnp_player_quit` | 退出 |
| `mnp_player_get_state(MnpPlayerState*)` | 即时状态快照 |
| `mnp_player_poll_event(...)` | 非阻塞事件 |

> 播放列表管理（`playlist_*`）与章节跳转（`chapter_*`）暂无逐条类型化包装：
> 经 `mnp_player_command(p, "playlist_add http://... \|标题")` 文本命令口调用，
> 参数校验与语义与 IPC 完全一致；状态用 `mnp_ctl_get_state(mnp_ctl_default(), "playlist"/"chapters"/"meta", ...)` 读取。

### 5.4 最小 C 示例

```c
#include <stdio.h>
#include "control/mnp_player.h"

int main(void) {
    if (mnp_player_version() != MNP_PLAYER_ABI_VERSION) {
        fprintf(stderr, "ABI mismatch\n");
        return 1;
    }
    MnpPlayer* p = mnp_player_default();
    if (!p) return 1;

    mnp_player_pause(p);

    MnpPlayerState st;
    if (mnp_player_get_state(p, &st) == MNP_PLAYER_OK) {
        printf("pos=%.3f dur=%.3f paused=%d eof=%d\n",
               st.position, st.duration, st.paused, st.eof);
    }
    return 0;
}
```

**重要**：这段代码只有在**当前进程里真的有一个引擎**时才有意义。`mnp_player_default()` 取的是进程内的默认 CommandBus；单独链接一个 `mnp_control` 库不会连到别的播放器进程。跨进程请用 IPC。

### 5.5 嵌入渲染（自绘窗口）

`mnp_render` 是 libmpv render API 的同款形态：引擎 headless 运行，你提供 GL 3.3 Core 上下文并逐帧绘制。

```c
// 宿主已有 current 的 GL 上下文
mnp_render_gl_start_url(argv[1]);

while (mnp_render_gl_running()) {
    int rc = mnp_render_gl_render_frame(0, width, height);
    if (rc == 1) {
        // 你的窗口系统 swap（GLFW/SDL/Qt 各自的 swap）
        mnp_render_gl_report_swap();
    }
    // 控制通过与上面相同的 mnp_player_* 完成
}

mnp_render_gl_stop();
```

规则：

- `render_frame` 必须在**创建/持有 GL 上下文的那条线程**调用。返回 `-3` 表示当时没有 current 上下文（不再"假装画成功"，否则宿主回读到黑屏却拿到 `1`）；GLX/EGL 宿主都适用。
- `rc=2` 表示同一帧不重绘，宿主可跳过 swap。
- 状态优先用 `mnp_render_query_state("pos"/"dur"/"paused"/"eof"/"frame_ready"/"volume"/"speed"/"width"/"height")` 直读管线；还支持 12 个结构化诊断键 `"renders"/"drops"/"sync_diff_ms"/"queue"/"fps"/"decode_ms"/"render_ms"/"gpu_pass_ms"/"decode_backend"/"render_backend"/"stall_cause"/"metrics_json"`（与 IPC `state` 同一实现；`metrics_json` 建议缓冲 `>= 512`，Python SDK `state()` 用 1024）。嵌入宿主还可直接用 `mnp_render_query_diag(buf, cap)` 取脱敏单行诊断 JSON（返回写入字节数，0 表示无引擎/缓冲不足），或用 `mnp_render_export_diag(path)` 原子导出到指定路径（`path` 为空用默认时间戳文件名；0 成功、-1 无引擎、-2 写盘失败）；Python SDK 对应 `diag_report()` 与 `export_diag(path=None)`。`mnp_player_get_state` 也可用，但它是通用门面。
  其中 **`frame_ready` 是起播就绪判据**（1=已有可画的第一帧，或纯音频流无视频可画；0=还不该 swap），不能用 `pos` 代替：headless 有音频时媒体钟会冻到宿主第一次真正呈现。
- 上下文丢失/重建后调用 `mnp_render_gl_forget_context()`。
- 解码/渲染路径看引擎的 `[DECODE]` 结论行：嵌入式引擎本身不画，`渲染=` 会写 `宿主GL(...)`；零拷贝 sink 在宿主上下文就绪后挂接，届时会补一行 `[DECODE] 路径更新`（如 `传输=零拷贝 GL interop`）。`mnp_render_gl_query_sink_caps` 在 EGL 宿主上同样可用。
- 零拷贝 sink 细节见 `docs/KERNEL_API.md` 第 6 节。（曾随仓库附带完整 PySide6 宿主示例
  `qt_remote/mnp_embedded.py`，已移除；按第 6 节接口自行实现宿主即可。）

### 5.6 Rust FFI 提示

没有随仓库维护的 Rust binding。推荐两条路：

1. **IPC**（第 2、3 节）——零 FFI。
2. `bindgen` 生成绑定：

```bash
bindgen include/control/mnp_player.h -- -Iinclude > src/mnp_player_sys.rs
```

然后链接 `mnp_render`（Linux `-lmnp_render`；Windows 用 `mnp_render.lib` 并把 DLL 放可执行文件旁）。C ABI 只包含 `extern "C"` 函数和普通结构体，没有 C++ 类型，Rust 可以直接调用；Rust 侧把对应结构体定义为 `#[repr(C)]` 即可，字符串按 UTF-8/NUL 结尾处理。

### 5.7 其他语言的进程内绑定

- C#：`DllImport` + `CallingConvention.Cdecl`，可参考 `examples/media_csharp/MediaDemo.cs`。
- Java/Kotlin：JNA/JNI 均可，但仓库没有维护绑定；一般直接用 IPC 更快。
- Go：`cgo` 可调 C ABI；一般用 IPC。
- Node.js：`koffi`/`ffi-napi` 可调 C ABI；一般用 IPC。

---

## 6. 媒体层（播放列表）

媒体层只回答“播什么、按什么顺序播”，不负责暂停/seek。

### 6.1 独立进程 + 行协议

```bat
build-win\Release\mnp_media_service.exe --port 9190 --state D:\tmp\mnp_list.state
```

```bash
./build/mnp_media_service --port 9190 --state /tmp/mnp_list.state
```

Python 客户端：

```python
import sys
sys.path.insert(0, "python")
from mnp_media_client import MediaClient

with MediaClient(port=9190) as m:
    m.add("/media/a.mkv")
    m.add_titled("/media/b.mkv", "第二集")
    print("count:", m.count(), "current:", m.current())
    print("next index:", m.next())
    print("title:", m.title(1))
    m.save("/tmp/mnp_list.state")   # 可选
```

行协议命令：`PING VERSION ADD ADD_TITLED INSERT REMOVE CLEAR COUNT GET TITLE
CURRENT SET_CURRENT NEXT PREV MOVE SORT SHUFFLE REPEAT POSITION SAVE LOAD
LOAD_M3U QUIT`。成功返回 `OK ...`，失败返回 `ERR <code> <message>`。

### 6.2 REST（只映射媒体层）

```bash
python python/mnp_media_rest.py --listen-port 9191 --service-port 9190
```

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/list` | 列表 + current/repeat/position |
| GET | `/current` | 当前项 |
| GET | `/title/<i>` | 第 i 项标题 |
| POST | `/add` | `{"url": "...", "title": "..."?}` |
| POST | `/m3u` | `{"path": "..."}` |
| POST | `/next` / `/prev` | 前后切 |
| POST | `/repeat/<0\|1\|2>` | OFF/LIST/ONE |
| POST | `/position/<秒>` | 保存恢复位置 |
| PUT | `/current/<i>` | 设当前项 |
| DELETE | `/items/<i>` | 删除条目 |
| GET | `/health` | `{"ok": true}` |

REST 只绑定 `127.0.0.1`，无鉴权、单线程；跨机使用需要自己加反向代理和鉴权。

### 6.3 C ABI 协调器

`mnp_media` 的 `mnp_media_coordinator_*` 把列表和“内核播放回调”接起来：宿主提供 `MnpMediaPlayFn(user, url)`，回调里调用你的播放入口（原生宿主调用 PlayerController，嵌入宿主调用 `mnp_render_gl_start_url`）。`on_eof` 推进下一曲；`repeat=ONE` 重播当前项。

---

## 7. 常见配方

### 7.1 暂停/继续

```python
r.command("pause")   # 暂停
r.command("play")    # 继续
r.command("toggle")  # 切换
```

### 7.2 进度条

```python
pos = float(r.get_state("pos") or 0)
dur = float(r.get_state("dur") or 0)
```

`dur=0` 表示直播/未知；此时不要画比例，显示“直播”或仅显示已播时间。

### 7.3 事件循环

```python
while True:
    ev = r.poll()          # 非阻塞：None 只表示本轮没有事件
    if ev is None:
        time.sleep(0.1)    # 轮询间隔，不要 break（事件可能稍后才到）
        continue
    event_id, arg, text = ev
    if event_id == 4:      # EOF
        ...                # 调媒体层切下一曲
```

### 7.4 音量/速度滑条

```python
r.command(f"volume {int(value)}")   # 0..150
r.command(f"speed {value:.2f}")     # 0.25..4.0
```

### 7.5 字幕/音轨

```python
r.command("sub_toggle")   # 开关字幕
r.command("sub_track")    # 循环下一条字幕轨
r.command("audio_track")  # 循环下一条音轨
```

当前没有“列出所有轨道”的 IPC 命令；需要轨道列表/精确选择时，走 C ABI 或扩展 CommandBus。

### 7.6 自动下一曲

1. 用媒体层维护列表；
2. 收到 `EOF` 后 `media.next()` 得到下一项 URL；
3. 对外部播放器：停当前会话/用 `loadfile`/重启播放器打开新 URL（取决于宿主）；
4. 对嵌入宿主：`mnp_render_gl_stop()` → `mnp_render_gl_start_url(next_url)`。

原生 `jishi_player` 已经在宿主里接好了这条路，外部脚本通常不需要自己重开进程。

---

## 8. 排错

| 现象 | 原因/处理 |
|---|---|
| `ConnectionRefusedError` | 播放器没带 `MNP_IPC_PORT`/`MNP_IPC_SOCK` 启动，或端口不一致 |
| `command()` 返回 `False` | 应答不是 `OK`（任意 `ERR ...`）。要区分原因用 `request()` 拿原始应答（`ERR arg`/`ERR parse`/`ERR full`） |
| `get_state()` 返回 `None` | key 拼错（`ERR unknown`）或该 key 当前取不到；连接断开不会返回 `None`，而是抛 `ConnectionError` |
| seek 后 `pos` 没立刻变 | 命令异步；轮询 `pos` 或等 `EVENT 3` |
| 日志中文乱码 | 控制台不是 UTF-8：Windows 先 `chcp 65001` |
| `MnpControl` 加载共享库失败 | 先按平台构建：Linux 找 `build/src/core/libmnp_control.so`，Windows 找 `build-win/src/core/<Config>/mnp_control.dll`（也可显式传 `lib_path=`） |
| 双击 exe 后看不到日志/一闪而过 | 原生播放器没有后台日志文件；从 cmd/PowerShell 启动，或设 `MNP_LOG_FILE` 落盘 |

---

## 9. 与 mpv 的对照

mpv 的公开资料形态：

- 用户/命令/属性/JSON IPC 手册：`https://mpv.io/manual/master/`（HTML，无官方 PDF，可浏览器打印）
- C API：`libmpv` 的 `include/mpv/client.h`（Doxygen 注释；仓库内 `DOCS/client-api-changes.rst` 记录变更）
- 第三方绑定：Python `python-mpv`、Rust `libmpv-rs`、Go `mpvipc` 等，均为社区维护

对应关系：

| mpv | MyNextPlayer |
|---|---|
| `--input-ipc-server=/tmp/mpvsocket` | `MNP_IPC_SOCK=/tmp/mnp.sock` 或 `MNP_IPC_PORT=...` |
| JSON IPC `{"command":["set_property","pause",true]}` | 行文本 `pause` |
| `get_property time-pos` | `state pos` |
| `observe_property` / 事件 | `poll` 拉取事件 |
| libmpv `mpv_command` / `mpv_get_property` | `mnp_player_*` / `mnp_ctl_*` |
| libmpv render API | `mnp_render_gl_*` |
| 内建播放列表 | 独立媒体层 `mnp_media`（内核刻意不持有列表） |

差异：mpv 的 IPC 是 JSON、能力更全；本项目是行文本，胜在实现简单、任何语言几行 socket 就能接。需要 JSON 时在客户端包一层即可。

---

## 10. 版本与契约

- 各库都有 `*_version()`；调用方启动时校验，不匹配直接拒绝。
- 只允许追加函数/结构体尾部字段；不改变已有函数语义、错误码、句柄生命周期。
- 破坏性变更必须升 ABI 版本，并保留一版迁移说明。
- 完整符号与边界：`include/control/*.h`、`include/media/mnp_media.h`；
  边界门禁见 `bench/verify_kernel_boundary.py`；内核分层说明见 `docs/KERNEL_API.md`。
