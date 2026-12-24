# FIELD_OWNERSHIP — 持久化配置字段归属表（内部契约）

> `~/.jishi_player.conf` 是**键值自由仓**（`ConfigManager` 不校验键名），任何代码
> 都能 `set*` 写入。本表登记每个持久化字段的唯一归属：谁在什么时机写、谁读。
> **新增持久化字段必须先登记本表再动手**，防止"多写者互踩"（历史教训：
> 直播强制 1x 的会话曾把用户的 2x 偏好抹掉）。
> 锚点一律用 **文件 + 函数名 + 键名**，不用行号（行号随任何编辑漂移，改一行就全烂）。

## 1. 落盘机制（先读这段）

- 落盘 = `ConfigManager::save()`（`src/core/config/config.cpp`）：把**整张
  config_map_** 原子写回（tmp + rename，目录不存在则创建）。因此**运行期任何
  `set*` 的键都会在下一次 `save()` 时被捎带持久化**——"不调 save 就不落盘"
  只对本次进程成立，不构成字段级豁免。
- `save()` 全仓只有两个触发点：
  1. `AsyncPipeline::stopSessionRuntime()`（`src/pipeline/playback_lifecycle.cpp`）
     —— 会话收尾；受 `MNP_NO_CONFIG_SAVE` 门控（测试/门禁进程禁止写用户配置，
     见 `tests/TEST_HOOKS.md`）。
  2. `recordHistory()`（`src/main.cpp` 宿主匿名命名空间）—— 每次开始播放记
     历史后立即落盘；同样受 `MNP_NO_CONFIG_SAVE` 门控（开关置位时整个函数
     直接返回，不写内存也不落盘）。媒体层历史
     `mnp_media_history_set`（`src/media/mnp_media.cpp`）规则一致：置位时
     只更新内存、跳过写盘，进程内 `get` 语义不变。

## 2. 运行期写入的字段（有代码写入路径）

| 键 | 类型/默认 | 运行期写入点（唯一 owner） | 写入时机 | 消费方 |
|---|---|---|---|---|
| `volume` | int（默认 100） | 内存：`AsyncPipeline::setVolume`（`src/pipeline/async_pipeline.cpp`）；落盘回填：`stopSessionRuntime` | 会话内音量变化（按键/IPC/控制条）；stop 回填后随 save 落盘。全局运行时选项（同 mpv：换台/切源保持当前音量，不回落启动值）；**静音走 `IPipeline::setMuted`／`AsyncPipeline::setMuted` 只切输出增益，不改 `volume` 镜像/配置** | `AsyncPipeline::applySessionSettings`（`src/pipeline/pipeline_setup.cpp`）：每场 `start()` 经 `applySessionVolumeFromConfig` 从内存配置恢复当前音量并同步控制器镜像，**不依赖 `cfg.isLoaded()`**；`main()` 启动时只读该键打日志，换台循环不再下发启动快照 |
| `view_mode` | int（默认 0） | 内存：`AsyncPipeline::cycleViewMode`；落盘回填：`stopSessionRuntime` | 会话内视图切换；stop 回填 | `applySessionSettings`（env `MNP_VIEW_MODE` 优先） |
| `speed` | double（默认 1.0） | 内存：`AsyncPipeline::setSpeed`；落盘回填：`stopSessionRuntime` | stop 回填；**直播会话强制不回填**（有效速度被压成 1x，写回会抹掉用户 VOD 倍速偏好） | `applySessionSettings`（直播会话跳过恢复） |
| `audio-device` | string（默认 "" = 系统默认） | 内存：`AsyncPipeline::setAudioDevice` | 会话内音频设备切换；靠 stop 时的 save 捎带落盘（自身不调 save） | `main()`（键 `audio-device`，宏 `CONFIG_KEY_AUDIO_DEVICE`） |
| `history_0`..`history_9` | string（URL 全文，含 query） | 宿主：`recordHistory()`（main.cpp，owner 且即写即 save） | 每次开始播放去重置顶、截断 10 条后立即落盘 | `printHistory()`（`--history` 显示，展示时 redact query） |

运行期字段的三条归属规则：

1. **pipeline 键**（volume/view_mode/speed/audio-device）：内存态归
   `AsyncPipeline`，落盘回填归 `stopSessionRuntime`——其他任何组件不得
   `set*` 这四个键。
2. **宿主键**（history_N）：归宿主 `main.cpp`，pipeline 内核不得触碰
   （`docs/KERNEL_API.md`：历史归媒体层）。
3. 落盘内容 = 内存全表：pipeline 与宿主共享同一个 `ConfigManager` 单例，
   两类键**同一次 save 一起落盘**，只是写入责任按上表划分。

## 3. 只读字段（无代码写入路径，用户手写配置生效）

| 键 | 类型/默认 | 消费方 | 说明 |
|---|---|---|---|
| `backend` | string（默认 "sw"，配置缺省用 "gl"） | `main()`（宏 `CONFIG_KEY_BACKEND`，main.cpp） | 渲染后端 |
| `scale` | string | `main()`（键 `scale`） | 缩放算法；CLI/env 优先 |
| `sharpen` | string | `main()`（键 `sharpen`） | 锐化；`MNP_SHARP` env 优先 |
| `loop` | string（"none"） | `main()`（键 `loop`） | 循环模式；CLI 优先 |
| `auto_resume` | int（0） | `main()`（键 `auto_resume`） | 启动自动续播 |
| `spectrum` | int（0） | `AsyncPipeline::applySessionSettings`（键 `spectrum`） | 频谱开关（须配置文件已加载才生效） |
| `window-width` / `window-height` | int（0 = 不限定） | `main()`（宏 `CONFIG_KEY_WINDOW_WIDTH` / `CONFIG_KEY_WINDOW_HEIGHT`） | 初始窗口尺寸 |
| `osd_duration` | int（ms，0 = 沿用调用方时长） | `PlayerController::PlayerController` 构造（宏 `CONFIG_KEY_OSD_DURATION`，`src/control/player_controller.cpp`） | OSD 显示时长 |
| `subtitle.font` / `subtitle.color` | string | `SubtitleRenderer::applyStyleOverrides`（`src/render/subtitle_renderer.cpp`） | `MNP_SUB_FONT`/`MNP_SUB_COLOR` env 优先 |
| `subtitle.font_scale` | double（0 = 不覆盖） | `applyStyleOverrides` | 字幕字号倍率（规范键，只放大文字不动版式） |
| `subtitle_scale` | double | `applyStyleOverrides` | **弃用别名**：仅规范键缺省时生效并打弃用告警，两键不相乘 |
| `subtitle.outline` | double（-1 = 不覆盖，默认 2.0） | `applyStyleOverrides` | 描边宽度 |

只读键不写 `set*`：它们不会出现在 `save()` 产出的文件里（除非用户手写过），
也不会被运行期行为覆盖。

## 4. 变更流程

- 新增持久化字段 → 本表加行 + 指定唯一 owner + 写明落盘时机；
- 改动上表任何写入点 → 同批更新本表（与改日志串同批改判据同理由）；
- 本文件为内部契约（`docs/REPO_POLICY.md` §3"内部文档/契约"），不入公开仓。
