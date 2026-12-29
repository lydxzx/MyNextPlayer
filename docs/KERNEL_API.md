# 内核 API 与媒体层边界（v1）

> 运行时开关/环境变量总表：[SWITCHES.md](SWITCHES.md)。本文件只讲 ABI/分层契约。

本文是内核对外契约与职责边界的唯一说明。代码变更若触碰边界，先看
`bench/verify_kernel_boundary.py` 的判据。

面向调用方的分语言使用说明（IPC/C ABI/Python/Rust/C# 等）见
[`API_GUIDE.md`](API_GUIDE.md)；本文只讲分层和契约。

## 1. 分层

| 层 | 回答的问题 | 入口 | 不负责 |
|---|---|---|---|
| 内核 | 如何播放**这一条 URL** | `mnp_player.h`、`mnp_render.h`、`mnp_control.h` | 列表、排序、循环、历史、跨会话恢复、下一曲是谁 |
| 媒体层 | 播什么、按什么顺序播 | `mnp_media.h`、`mnp_media_service` | 解码、渲染、时钟、音频设备 |
| 宿主 | 组合两者并处理输入/UI | `src/main.cpp`、C# 示例 | 不重实现播放语义 |

规则：

1. 内核不持有列表/索引/历史，不判断"哪些文件能播"。
2. 媒体层不链接内核、FFmpeg、SDL、GL；只做 URL 列表与当前项。
3. 前端通过媒体层取 `current url`，再调内核单 URL 入口播放。
4. 切歌 = 宿主停当前会话 → 媒体层选下一条 → 内核用新 URL 重开。
5. 内核收到的 next/prev 只是"意图"：转发给宿主注入的 handler；没有
   handler 时明确返回未处理，绝不自行推进列表。

## 2. 内核 API

### 2.1 `mnp_player.h`（ABI v1，进程内单播放器）

控制（全部异步入队，返回 0 只代表受理）：

```
mnp_player_play / pause / toggle
mnp_player_seek(seconds) / seek_by(delta)
mnp_player_set_volume(0..150) / set_speed(0.25..4.0)
mnp_player_toggle_subtitle / next_subtitle_track / next_audio_track
mnp_player_ab_loop / frame_step / screenshot
mnp_player_set_audio_device(name) / next_audio_device
mnp_player_quit
mnp_player_command(text)        # CommandBus 兼容逃生口
```

即时读：

```
mnp_player_get_state(MnpPlayerState*)
mnp_player_poll_event(int* event, double* arg, char* str, size_t cap)
```

`MnpPlayerState` 的 `position` 已钳到 `[0, duration]`；`paused=1` 包含
片尾 keep-open；`eof=1` 表示已到片尾。EOF 后的播放语义由内核决定：
再次 `play` 从 0 重播，seek 到中段后从该处继续。

事件：`MNP_EVENT_LOAD/PLAY/PAUSE/SEEK/EOF/QUIT/TICK`，FIFO、非阻塞。

### 2.2 `mnp_render.h`（ABI v3，宿主提供 GL 上下文）

```
mnp_render_gl_start_url(url)     # 唯一启动入口：单 URL
mnp_render_gl_stop()
mnp_render_gl_render_frame(fbo, w, h)
mnp_render_gl_report_swap()
mnp_render_gl_running()
mnp_render_query_state(key, buf, cap)
mnp_render_gl_forget_context()
```

`mnp_render_gl_start(media[], count)` 已在 #145 删除：它把列表语义带回
内核。旧调用方改用 `start_url`。

`mnp_render_query_state(key, buf, cap)` 除基础键 `pos/dur/paused/eof/frame_ready/volume/speed/width/height`
外，还支持结构化诊断键 `renders/drops/sync_diff_ms/queue/fps/decode_ms/render_ms/gpu_pass_ms/decode_backend/render_backend/metrics_json`
（与 `PlayerController::queryState` / IPC `state` 同一实现与口径，缓冲不足返回 0 且输出空串；
`metrics_json` 建议 `cap >= 512`）。

### 2.3 next/prev 的边界

键盘 PGUP/PGDN、命令总线 `next/prev`、IPC 文本 `next/prev` 仍存在，但
`PlayerController` 只调用 `requestMediaNav(delta)`：

- 有宿主 handler：记录方向、显示 OSD、调用 handler；handler 停当前会话。
- 无 handler：打印 `[MEDIA] next/prev ignored`，返回未处理。

内核没有 `media_index/media_count/takeItemRequest`。

## 3. 媒体层 API

`mnp_media.h`（ABI v1）提供：

- 列表 CRUD：`mnp_media_add/insert/remove/clear/count/get`
- M3U：`mnp_media_load_m3u`（追加；相对路径按清单目录解析；#EXTINF 标题保存）
- 清单识别/展开：`mnp_media_is_playlist_file`（**只看内容**：出现 `#EXTM3U`/`#EXTINF`，或头部是纯文本且条目为 URL；扩展名不参与判定，`.txt` 与 `.m3u` 一致）、`mnp_media_load_playlist_at`（解析后插入指定下标，保留 `#EXTINF` 标题与清单目录相对路径）
- 标题：`mnp_media_add_titled/get_title`（无显式标题时回退 URL basename）
- 当前项/上下曲：`current/set_current/next/prev`
- 排序/移动/随机：`move/sort/shuffle`
- 循环：`set_repeat/get_repeat`（OFF/LIST/ONE）
- 恢复位置：`set_position/position`
- 持久化：`save/load`（`MNP_MEDIA_V2` 文本，带标题；仍可读 V1）
- 协调器：`coordinator_create/play_current/next/prev/on_eof`，播放回调由宿主注入
- 历史：`history_create/set/get/clear`（`MNP_HISTORY_V1`）

错误码：`0` 成功，`-1` 参数，`-2` 越界，`-3` IO，`-4` 状态。
所有句柄不透明，头文件是纯 C；字符串按 UTF-8。

`mnp_media_service` 把同一张表暴露为 127.0.0.1 行协议（`--port`、
`--state`）。任意语言前端可以不加载共享库直接管理列表；协议命令见
`src/media/media_service.cpp`，Python 客户端见 `python/mnp_media_client.py`。

原生 `jishi_player` 把位置参数交给媒体层：`.m3u/.m3u8/.txt` 走
`mnp_media_load_m3u`（其余参数逐条 `mnp_media_add`，见 `src/main.cpp:443-462`），
列表标题用 `mnp_media_get_title`；控制条右侧的播放列表按钮打开列表面板，
面板内 ↑/↓、PgUp/PgDn、Home/End 选择，Enter 切歌（`src/ui/control_bar_events.cpp:129-169`）。

REST 包装：`python/mnp_media_rest.py --listen-port 9191 --service-port 9190`
把同一服务映射为 HTTP/JSON（`GET /list,/current,/title/<i>`；
`POST /add,/m3u,/next,/prev,/repeat/<m>,/position/<s>`；
`PUT /current/<i>`；`DELETE /items/<i>`）。

## 4. 版本策略

- `MNP_PLAYER_ABI_VERSION`、`MNP_RENDER_ABI_VERSION`、`MNP_MEDIA_ABI_VERSION`
  是各模块的契约版本。
- **客户端 API 版本（仿 mpv）**：`MNP_CLIENT_API_MAJOR/MINOR` +
  `mnp_client_api_version()`，编码为 `(major<<16)|minor`。调用方启动时用
  `MNP_CLIENT_API_COMPATIBLE(runtime)` 检查：**major 必须相等，运行时 minor
  ≥ 编译时 minor**。
- 只允许追加函数/追加结构体尾部字段；不得改变已有函数语义、错误码或
  不透明句柄生命周期。结构体首字段必须保留 `abi_version`（或等价 size），
  由库回填。
- 破坏性变更必须升 **major**，并以新的库文件名发布（如 `libmnp-2.dll`），
  新旧库允许共存；minor 只增不改。
- `tests/test_abi_layout.cpp` 用 `offsetof/sizeof` 金值把上述规则钉住，
  Windows/Linux 双平台在 ctest 里跑。
- `MnpPlayerState.abi_version` 由 `get_state` 填写，调用方先验证再读。
- 破坏性变更必须升版本号，并保留一个版本的旧入口或明确迁移说明。

## 5. 边界门禁

```bash
# Windows（解析 PE 导出表）
python bench/verify_kernel_boundary.py build-win

# Linux/WSL（nm -D 符号表）
python3 bench/verify_kernel_boundary.py build
```

判据：

1. `player_core` 源列表不含 playlist/媒体层实现。
2. 内核公开头文件不出现 `mnp_media_*`、`Playlist`、`media_index/count`、
   `requestPlaylistItem/takeItemRequest`、`mnp_render_gl_start(`。
3. 内核源码不 include 媒体层头文件。
4. 二进制：`mnp_render` 导出单 URL 入口、无旧列表入口、无 `mnp_media_*`；
   `mnp_media` 不引用内核/FFmpeg/SDL 符号。

当前结果：Windows 8/8、Linux 8/8。配套门禁：`test_media_abi`（C ABI）、
`test_media_list`（媒体层）、`bench/verify_media_ipc.py`（跨进程）、
`bench/verify_media_csharp.sh`（P/Invoke）、`bench/verify_render_sink.py`
（零拷贝开关 + P010/NV12 像素平价，Windows）、
`bench/verify_render_sink_resilience.py`（多次 seek + GL 上下文重建后
interop 仍 active，Windows）、`bench/verify_media_rest.py`（REST 全流程）。

## 6. 渲染 sink（ABI v3）

`mnp_render.h` 提供能力查询（必须在宿主 GL 上下文 current 时调用）：

```c
MnpRenderSinkCaps caps;
mnp_render_gl_query_sink_caps(&caps);
// caps.flags: CPU_UPLOAD / D3D11_INTEROP（能力）
// caps.active_flags: 引擎当前实际使用的方式
```

`mnp_render_gl_render_frame` 首次在宿主上下文调用时会自动挂接：

- Windows + D3D11VA + 同厂商 + `WGL_NV_DX_interop2`：解码输出切零拷贝
  直通，Y/UV 平面经 `mnp_d3d11_split_planes` → `wglDXRegisterObjectNV` 采样，
  不再每帧 DtoH。
- Windows/Linux(GLX) + CUDA：用当前 GL 纹理做 CUDA↔GL probe，成功后
  Y/UV 平面经 `cuda_gfx_interop_register/copy` 直采；嵌入式前端可用
  `MNP_HWDEC=cuda` 选择该后端。
- 不满足（软解、跨厂商、无扩展、`MNP_RENDER_FASTPATH=0`）：保持 CPU 平面
  上传，行为与旧版一致。
- 运行期注册/锁定失败：自动 `disableExternalGlInterop()` 回退 CPU 上传。

## 7. 已知缺口

- 零拷贝 fast path 覆盖 Windows D3D11VA→WGL GL、Windows/Linux(GLX)
  CUDA→GL；Linux VAAPI/DMABUF 仍是 CPU 上传（能力位不会谎报）。
- Linux CUDA sink 依赖 GLX 当前上下文；WSLg 是 EGL/D3D12，实测 attach 被
  跳过（`sink caps <no current GL context>`），走 pinned/CPU。本机 WSL 也
  无 `/dev/dri`、无 vainfo，VAAPI 路径无法验证。
- REST 包装仍只绑定 127.0.0.1、无鉴权、单线程；跨机/多客户端需要反向代理。
- CUDA 驱动函数解析优先 `*_v2`（64 位 ABI）；只有旧驱动缺失 `_v2` 时才回退
  legacy 符号，那条回退路径未验证。
- `mnp_media_service` 无鉴权、仅 loopback、单连接顺序处理；跨机/REST 前端
  需要额外包装。
- 媒体层暂不持久化 repeat 模式，也不监控文件系统/网络 URL；M3U 只做一次性
  加载（`#EXTINF` 标题随 V2 state 保存）。
- 原生 `jishi_player` 已直接使用 `mnp_media`；原 C++ `Playlist` 已删除。
