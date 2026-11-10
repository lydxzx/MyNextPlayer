# MyNextPlayer 开关与环境变量参考

> 面向**外部调用方**（Python/Rust/Go/Node/Java/C#/Shell/嵌入宿主）的开关总表。
> 主要文档：[API 接入手册](API_GUIDE.md)（IPC/C ABI）、[内核 API](KERNEL_API.md)。
> 本表以代码为准；`getenv` 在进程启动时读取（部分表注明），**运行中改环境变量不生效**。
>
> **0/1 约定**：本表所有新式布尔开关统一 **`0`=关闭，`1`=开启，未设置=代码默认**。
> 少数历史测试钩子标注 ⚠️“设置即启用（含 0）”，这类只供门禁，不要当产品开关使用。
> 非布尔开关（路径/数值/枚举）看“取值”列，不能套 0/1 规则。

## 1. 集成与播放开关（外部调用方可用）

| 开关 | 取值 / 默认 | 语义 |
|---|---|---|
| `RENDER_BACKEND` | `d3d11` / `gl` / `vk`（别名 `vulkan`）/ `sw`；Windows 默认 `d3d11`，Linux 默认 `gl`，`vk` **必须显式指定**（不参与默认/自动回退） | 选择渲染后端；`--backend` 优先于它。`vk` 的能力与限制见下方[渲染后端矩阵](#渲染后端矩阵) |
| `MNP_WINDOW` | `native` / `sdl`；默认 `native` | 窗口系统；native 不可用时自动回退 `sdl` |
| `MNP_X11_GL` | `glx`；默认未设置=EGL 优先 | Linux X11 的 GL 上下文后端：默认先建 EGL（初始化/上下文/表面失败自动回落 GLX）；设 `glx` 强制走 GLX（驱动兼容/对照诊断）。探测与实际建窗共用同一开关，不会出现"探测 EGL、实际建 GLX" |
| `MNP_RENDER_THREAD` | `0` / `1`；默认 `1`（仅 Windows 原生窗口） | `1`=窗口消息泵留在 owner 线程、渲染循环独立线程（拖动边框时画面/输入不停摆）；`0` 回退单线程（诊断/对照）。X11/SDL 无系统模态 resize 循环，恒走单线程 |
| `MNP_HWDEC` | `auto` / `none`（别名 `software`/`sw`）/ `d3d11va`（`d3d11`）/ `cuda`（`nvdec`）/ `vaapi` / `vulkan` / `dxva2` / `vdpau`；默认 `auto` | 硬解后端偏好；`--hwdec` 优先。详见 [KERNEL_API.md](KERNEL_API.md) |
| `MNP_AUDIO_BACKEND` | `sdl`；默认原生后端（Windows WASAPI / Linux PulseAudio） | `sdl` 强制走 SDL 兜底后端，便于设备兼容/门禁对照 |
| `MNP_IPC_PORT` | 端口号；默认未设置=不启用 | 启用到进程的 TCP 行协议（只绑 `127.0.0.1`）；见 [API_GUIDE §1](API_GUIDE.md) |
| `MNP_IPC_SOCK` | Unix socket 路径；默认未设置=不启用 | Linux 专用；与 `MNP_IPC_PORT` 同时给时 socket 优先。Windows 不要设置 |
| `MNP_MEDIA_PORT` | 端口号；默认 `0`=由内核分配临时端口 | 启动媒体层列表服务 `mnp_media_service` 的 TCP 行协议监听端口（只绑 `127.0.0.1`）。`0` 不是"不启动"：仍会启动并让内核挑一个临时端口，实际值看启动日志 `[MNP_MEDIA] listening on 127.0.0.1:<端口>`。这不是 REST 服务，REST 需另跑 `python/mnp_media_rest.py` |
| `MNP_LOG_LEVEL` | `debug` / `info` / `warn` / `error` / `quiet`；默认 `info` | 全局控制台日志级别；`quiet` 只保留 ERROR |
| `MNP_SYNCDBG` | `0` / `1`；默认 `0` | `1` 等价 `MNP_LOG_LEVEL=debug`，兼容旧门禁 |
| `MNP_LOG_RING` | `0`=关 / `1`=开；默认开 | 保留最近 8192 条诊断行；`0` 只用于性能实验 |
| `MNP_LOG_FILE` | 文件路径；默认未设置=不写文件 | 把**所有级别（含 debug）**追加写入该文件，CMD 仍按级别安静 |
| `MNP_FFMPEG_LOG` | `error` / `warning` / `info` / `debug`；默认 `error` | 覆盖 FFmpeg 库日志级别；debug 模式默认 `info` |
| `MNP_OSD` | `0` / `1`；默认 `1`（正常 OSD） | **诊断用**：`0` 关闭 OSD 合成，只用于纯视频比色；不是用户功能开关 |
| `MNP_STATS` | `0` / `1`；默认 `1` | `0` 关闭顶栏 FPS/码率统计 |
| `MNP_CONTROLBAR` | `0` / `1`；默认 `1` | `0` 关闭原生控制条（底部叠加层：播放/进度/音量/全屏）；嵌入宿主自绘 UI 时用。关闭后控制条位图与鼠标/键盘命中全部停用，画面不再有任何进度条（原 P3.4 底部细进度条已删除，见下方自绘 UI 说明） |
| `MNP_PREVIEW` | `0` / `1`；默认 `1` | `0` 关闭拖动进度条时的预览缩略图（独立解码线程；网络源自动禁用） |
| `MNP_VIEW_MODE` | `0`=适应 / `1`=填充 / `2`=拉伸；默认配置值/0 | 覆盖配置文件里的画面模式（门禁/宿主可钉档） |
| `MNP_SCALE` | `0` / `bilinear` / 空串（默认）→ 双线性；`lanczos` / `1` → lanczos2；`lanczos3` → lanczos2 + lanczos3 | 缩放算法。优先级 `--scale` > 环境变量 > 配置 `scale`；三处入口同一白名单（`lanczos`/`lanczos3`/`bilinear`，兼容旧值 `0`/`1`），非法值一次性告警后忽略并回落默认 `bilinear`（`src/main.cpp`；环境变量入口见修改415）。`lanczos3` 是**单 pass 6×6 taps**（仅放大），实测 1080p 视频 pass 0.10→3.14ms（d3d11）/ 0.17→4.14ms（gl）⇒ **只作按需实验，别当默认**；输出高过 `MNP_SCALE_MAXH` 自动退回 lanczos2。GL/D3D11 解析与落点一致（`gl_renderer.c:2474-2498` / `d3d11_renderer.cpp:2524-2531`、`2568-2577`）；亮度 lanczos2 放大/缩小都生效，色度仅在放大时走 lanczos（`gl_renderer.c:604` / `d3d11_renderer.cpp:268`）。**`vk` 后端无效**（恒硬件线性采样，设了会一次性告警） |
| `MNP_SHARP` | `0..2`；默认 `0`（关） | 亮度 unsharp 强度；`--sharpen` 优先。**`vk` 后端无效**（未接锐化，设了会一次性告警） |
| `MNP_TONEMAP` | `0` / `1`；HDR 源默认 `1`，SDR 恒关 | `0` 关闭 HDR tone mapping |
| `MNP_TONEMAP_CURVE` | `bt2390`（默认）/ `reinhard` / `hable` / `mobius`（也接受 `0..3`） | HDR tone mapping 曲线：`bt2390`=PQ 感知域 EETF（Default）；其余三档在归一化 PQ 域按通道映射，峰值→SDR 白。只在 HDR 源生效；无 MaxCLL 时源峰值由 `MNP_PEAK_EST` 估计（否则按 10000nits 归一化，三档会偏暗）。GL 与 D3D11 同一实现、同一默认 |
| `MNP_HDR_PASSTHROUGH` | `0` / `1`；默认 `0` | **HDR 直通**（仅 D3D11）：PQ 源不做 tone map，直接以 10-bit `R10G10B10A2` + HDR10 色彩空间输出。需要显示输出支持 HDR10（探测 `HDR10=yes`），否则明确拒绝并保持 tone map→SDR；SDR/HLG 源仍走 SDR 路径并切回 sRGB 色彩空间。无 HDR 屏时打开它不会启用（除非用下一条的注入臂） |
| `MNP_HDR_FORCE_CAPABLE` | `0` / `1`；默认 `0` | **门禁注入**：假装显示支持 HDR10，用来在 SDR 机器上验证直通选路/回退。不是产品开关，正常播放不要设置 |
| `MNP_PEAK_EST` | `0` / `1`；默认 `1` | HDR **峰值估计**：无 MaxCLL 的 PQ 源每 ~45 帧把视频缩到 64×36 画一次（probe 直出源 PQ 信号），按 99.5 分位估峰值（下限 203nits、快升慢降），喂给 tone mapping；`0`=关（回退到按 10000nits 归一化）。HLG 不估（场景参考无峰值语义）；有 MaxCLL 时以元数据为准。`MNP_PEAK_EST_DUMP=1` 可把 probe 采样图落成 `%TEMP%/mnp_peak_probe_gl.ppm`（GL） |
| `MNP_DITHER` | `0` / `1`；默认 `1` | `0` 关闭 8-bit 输出抖动（Bayer 4×4，±0.5 LSB）；开启后两后端像素可能有 ±1 差异 |
| `MNP_SCALE_MAXH` | 像素；默认 `1080`（`0`=不限） | 输出高度超过它就自动退回 lanczos2（lanczos3 在 4K 上必超 4ms 预算） |
| `MNP_SCALER` | `2pass`；默认未设置=单遍 | **两遍可分离缩放**（亮度 6 taps + 色度 4 taps 水平遍写 10-bit 中间层，主 pass 只做垂直；仅放大、受 `MNP_SCALE_MAXH` 门控）。画质≈/略优于单遍 lanczos3+CR（色度边缘 +1.9%），成本：GL 1.04ms vs 单遍 3.17ms、D3D11 0.47ms vs 2.36ms（1262×673 输出，含水平遍）；1080p 外推仍高于 §16.9 的 0.6ms 预算 ⇒ **opt-in，默认仍单遍** |
| `MNP_GAMUT` | `0` / `1` / `2`；默认 `1` | BT.2020→BT.709：`1`=矩阵+硬裁；`2`=矩阵+保亮度色域压缩（SDR 在 gamma 域压越界，HDR 在 tone map 前把矩阵后的负通道按亮度拉回）；`0`=关（SDR 2020 源不转换；HDR 仍做矩阵，只是不压缩） |
| `MNP_LINEAR_LIGHT` | `0` / `1`；默认 `0` | 亮度域线性缩放（Y' 解码→加权→再编码，色度不变）：只在**非 1:1 且 SDR** 时生效，消掉 gamma 域缩放的边缘暗侧拖尾；与 luma unsharp 互斥；成本 1080p 约 +0.05~0.08ms |
| `MNP_DEBAND` | `0` / `1`；默认 `1` | 梯度门控抖动：平坦区保留抖动破条带，细节区把幅度压到 0（少加噪）；`0` 关闭 |
| `MNP_CHROMA` | `cr` / `catmull` / `bilinear` / `0`；默认 `cr` | 色度上采样：Catmull-Rom（更锐，彩条色度边缘能量 +24%）还是硬件双线性；受 `MNP_CHROMA_MAXH` 的输出高度门控。**`vk` 后端无效**（亮度/色度共用线性采样器，设了会一次性告警） |
| `MNP_CHROMA_MAXH` | 像素；默认 `1080`（`0`=不限） | 输出高度超过它就自动退回双线性（4K 原生输出要保 4ms 预算） |
| `MNP_DEINT` | `0` / `1`；默认 `1` | `0` 关闭去隔行（隔行源默认 blend） |
| `MNP_DOWNSCALE` | `0` / `1` / 未设=auto | `0` 强制原生、`1` 强制半分辨率；auto 按后端能力和收益自证 |
| `MNP_LOWLAT` | `0` / `1`；默认 `0` | 低延迟模式：3 帧队列、短预取、小音频回调 |
| `MNP_LOWLAT_OSD` | `0` / `1`；默认 `0` | 仅在 `MNP_LOWLAT=1` 时有意义；`1` 保留 OSD 合成 |
| `MNP_ANCHOR_WAIT_MS` | `0..5000` ms；默认 `300` | 首帧等音频锚点的预算；`0`=立即 video-led |
| `MNP_SEEK_EXACT_BUDGET_MS` | `>=0` ms；默认 `700` | 精确 seek 解码预算；`0`=强制关键帧模式（诊断/门禁） |
| `MNP_VQ_CAP` | `1..30`；默认动态 | 覆盖视频队列深度（性能实验）。**默认不改**：4K 软解实测 cap30→cap3 攒下 231MB RSS（643→412MB），但稳态占用只有 3~4 帧、1s 网络断流两臂都 0 丢帧（IO 预取已吸收），压小的代价只是解码突发余量从 1.2s 降到 0.12s；详见 OPTIMIZATION_RECORD“修改421”。**修改423 起**：软解 4K10 已由 `MNP_SW_PREFILL`（默认 5 帧）接管，二者同时设置时取更小值 |
| `MNP_SW_PREFILL` | `0` 或 `1..30` 帧；默认 `5`（仅软解 + 高度≥1440 + 10bit） | **软解 4K 10bit 的视频队列深度**（修改423）。原因：FFmpeg 帧线程 `AVBufferPool` **只涨不缩**，队列入队过的峰值帧数会永久留在 RSS 里；实测 HD 630 / 3840×1632 HEVC Main10 软解 30s：810MB → **540MB**（峰值 541MB），丢帧 0、CPU 不变、48kHz 无欠载。1s 卡顿注入：5 帧臂丢 1 帧，"30 帧深队列"臂丢 21 帧（卡顿后队列里全是过期帧）⇒ 收紧并不会让抗抖动变差。`0`=关闭（回退动态容量 30）。**不改画质**，只影响缓冲深度与迟到帧丢弃；硬解、非 4K10、`MNP_LOWLAT`（容量更小）完全不受影响 |
| `MNP_SW_THREADS` | `1..16`；默认未设置=按分辨率自动 | **软解解码线程数覆盖**（硬解固定 2 线程，不受影响）。每个帧线程各持一份独立帧池：实测 6→2 线程再省 ~125MB（541→416MB），CPU 与丢帧在噪声内不变。**默认不改**；内存紧、CPU 有余量时可显式调低 |
| `MNP_MEM_DIAG` | `0` / `1`；默认 `0` | **默认关，想用自己开**。每 ~1s 打一行 `[MEM] rss=… peak=… queue=…MB(n帧 qmax=…) cur=…MB`，解码器 init 时再打一行 `[MEM] 软解解码器: 3840x1632 threads=6 active_type=1 has_b_frames=5 refs=1`。纯只读诊断，**零画质、零延迟影响**；用来区分"队列/解码池/当前帧"三块内存 |
| `MNP_8BIT_3PLANE` | `0` / `1`；默认 `0` | **默认关，想用自己开**。8bit YUV420P 上传：`0`=旧路径 U/V 逐行交错成 NV12（多一次 `w*h/2` CPU 拷贝，像素与旧版逐字节一致）；`1`=Y/U/V 三平面直传，省掉该拷贝。实测 1080p 0.45~0.70ms/帧、4K 2.1~2.3ms/帧；4K 软解端到端 CPU 11.50→10.48s/12s（-8.5%）；视频区像素差 max=0（2.85M 通道逐字节相同）。`MNP_SYNCDBG=1` 时打印 `[P4] uv_interleave=…ms/frame` |
| `MNP_G_FIX` | `0` / `1`；默认 `1` | 门控参考落点/基线对齐修复：起播门控用真实落点做参考、并把视频基线对齐到音频锚点。**`0`=回退旧口径**（仅 A/B 取证）。影响起播/seek 落点与 latch 对齐，**不改画质**；默认开，不建议生产关闭 |
| `MNP_A2_LEAD_FIX` | `0` / `1`；默认 `1` | 门控放行时按"音频锚点−当前视频钟"做超前补偿（默认）；`0`=回退旧判据（anchor−请求目标，0.5s 窗口）。影响起播点（是否早/晚半拍），**不改画质**。若视频钟异常会放大起播偏差，怀疑时钟问题时用它 A/B |
| `MNP_F6_PIN_RELEASE` | `0` / `1`；默认 `1` | 冷启动基线钉帧（首帧音频锚点未就绪时先钉住视频基线）；`0`=回退旧行为。影响冷启动首帧对齐，**不改画质**。默认开 |
| `MNP_SEEK_WAITABLE` | `0` / `1`；默认 `1` | seek 等待用可唤醒等待（事件/条件变量）；`0`=回到 `sleep_for(10ms)` 轮询。`0` 最多多 10ms 响应延迟，**不改画质**；仅 A/B 取证或排查唤醒风暴时关 |
| `MNP_SEEK_LOG` | `0` / `1`；默认 `0` | **默认关，想用自己开**。seek 路径的诊断行（`[Seek] trim decide …`、`[Seek] audio trim …`）是否打印。这两行在 `demux` 线程的**首个解码帧决策点**，`std::endl` 在 Windows 重定向到文件时偶发同步写盘 **94.8 / 97.5 ms**（12 次 seek 中 2 次），正好落在首帧延迟关键路径上（1080p p95 被抬到 359ms 的主因之一）。关掉后 p50 125→31~47ms、p95 359→265~282ms（同脚本同目标，`MNP_SEEK_PROF` 开/关各一组）。判据行 `[Seek] first frame after seek: e2e latency` **不受影响**，门禁照常解析 |
| `MNP_PARK_NOTIFY` | `0` / `1`；默认 `1` | IO worker 停车时 `notify_all` 叫醒等待空位的 worker（省掉最多 10ms 空等）；`0`=旧行为（纯轮询）。影响 seek 前后预读延迟，**不改画质** |
| `MNP_POP_NOTIFY` | `0` / `1`；默认 `1` | 队列腾出空位后立即叫醒 IO worker 续读（trim 期间尤其明显）；`0`=旧行为（最多白等 10ms）。影响预读/首解码延迟，**不改画质**。4 核机上与 slice 解码抢 CPU 时可 A/B |
| `MNP_VK_RECOVER` | `0` / `1`；默认 `1` | **仅 `vk` 后端**：设备丢失（TDR/驱动重置/`VK_ERROR_DEVICE_LOST`）时做**会话内重建**（销毁并重建 instance/surface/device/交换链/管线，最多 3 次/会话）。`0`=旧行为（只记故障并结束会话）。重建约数十 ms，期间丢 1~2 帧；**不改画质**，成功后继续播放并打印 `[VK] 设备重建完成` |
| `MNP_VK_HDR_DEGRADE` | `0` / `1`；默认 `1` | **仅 `vk` 后端**：HDR 源（TRC=PQ/HLG）**明确降级**为 tone map→SDR（BT.2390 + BT.2020→709，8-bit 输出，与 GL/D3D11 同公式），并打一行 `[VK] HDR 降级: ...`。`0`=直出 PQ/HLG 码值（颜色偏暗/偏淡，仅对照用）。**不改画质默认值**：SDR 源完全不受影响；本后端无 HDR10 直通 |
| `MNP_VSYNC_PACE` | `0` / `1`；默认 `1` | D3D11 的 vsync 节拍器；`0` 回退按音频时钟睡 |
| `MNP_VSYNC_PACE_LEAD_MS` | 毫秒；默认自动（0.6 格位置时钟 / 1.2 格 delivered） | 节拍器提前量覆盖 |
| `MNP_VSYNC_WAIT` | `0` / `1`；D3D11 默认 `1` | `0` 关闭 waitable 交换链等待 |
| `MNP_AUDIO_CLOCK_POS` | `0` / `1`；默认 `1` | `1` 用设备播放位置时钟；`0` 用 delivered 字节时钟 |
| `MNP_AUDIO_CLOCK_PADDING` | `0` / `1`；默认 `0` | `1` 把设备未播出的 padding 从音频时钟里减掉（仅 WASAPI 有该读数） |
| `MNP_DISPLAY_TEMPO` | `auto` 或 `0.98..1.02`；默认未设置=1.0 | 48Hz 等非整数倍刷新下的音视频重定时（opt-in） |
| `MNP_LIVE_SKIPNONREF` | `0` / `1`；默认 `1` | 直播 + **软解**时在会话启动前设置 `AVDISCARD_NONREF`（跳过非参考帧解码，降低 4K10/50 软解负载，视频更省但帧率略降；不改直播+硬解与所有点播）。软解帧线程不允许运行期切换，所以只在新会话生效；`0` 关闭。打点：`[Pipeline] live.skip_nonref state=on reason=sw_live` |
| `MNP_LIVE_AUDIO_PRIME` | `0` / `1`；默认 `1` | 直播 + 音频队列低于 `MNP_LIVE_PRIME_AQ_MS`（默认 `500` 毫秒）时，视频队列满不再就地阻塞：把视频**编码包**按序暂存（不丢、≤96 包且 PTS 跨度 ≤`MNP_LIVE_PRIME_MAX_MS`，默认 `2000` 毫秒），让 demux 继续读到音频包；音频垫起后恢复按序解码。到上限仍无音频则回到阻塞背压。`0` 关闭。打点仅在状态变化时各一行（10s 内重复计入 `suppressed=N`）：`[Demuxer] live.audio_prime state=begin/end …` |
| `MNP_LIVE_PRIME_AQ_MS` | `0..5000` 毫秒；默认 `500` | 直播 priming 的音频低水位：音频队列低于它才暂存视频编码包（配合 `MNP_LIVE_AUDIO_PRIME`） |
| `MNP_LIVE_PRIME_MAX_MS` | `100..8000` 毫秒；默认 `2000` | 直播 priming 的暂存上限（PTS 跨度）：到上限仍无音频就回到阻塞背压；同时受 ≤96 包限制 |
| `MNP_LIVE_PROF` | `0` / `1`；默认 `0` | 直播读侧取证：每 2s 一行 `[Demuxer] live.prof`（读耗时/包率/码率/视频队列阻塞/音频水位/ioworker）。诊断专用，默认关闭；开启后只按固定周期输出、非事件流 |
| `MNP_IOWORKER` | `0` / `1`；默认 `1` | `0` 回退为 demux 线程直读（诊断） |
| `MNP_TIMER_RES` | `0` / `1`；Windows 默认 `1` | `0` 不请求 1ms `timeBeginPeriod` |
| `MNP_STALL_SEC` | `0`=关 / `>=3` 秒；默认 `15` | 渲染心跳停摆检测窗口 |
| `MNP_STALL_EXIT_SEC` | `0`=只记录 / 秒；默认 `60` | 停摆持续到点后安全退出（rc=2）；小于 `STALL_SEC+5` 会被抬高 |
| `MNP_SHADER_CACHE` | `0` / `1`；默认 `1` | GL/D3D11 着色器/程序二进制磁盘缓存 |
| `MNP_SHADER_CACHE_DIR` | 目录；默认用户缓存目录 | 缓存根目录覆盖 |
| `MNP_FORCE_INTEROP` | `1`；默认未设置 | 强制尝试 CUDA/GL interop（诊断） |
| `MNP_NO_INTEROP` | `1`；默认未设置 | 禁用跨 API interop，落 CPU 回读（诊断） |
| `MNP_RENDER_FASTPATH` | `0` / `1`；默认 `1` | `0` 关闭嵌入 GL sink 的直采 fast path |
| `MNP_NO_HW` | 设置即禁用（任意非空，⚠️含 0）；默认未设置 | 完全禁用硬解（软解基线） |
| `MNP_NO_CUDA` | 设置即禁用（任意非空，⚠️含 0）；默认未设置 | 硬解候选里排除 CUDA |
| `MNP_NO_FAST` | 设置即禁用（任意非空，⚠️含 0）；默认未设置 | 关闭 HEVC `AV_CODEC_FLAG2_FAST` |
| `MNP_EMB_NO_PBO` | `0`=强制 PBO / `1`=强制同步；默认按后端能力 | 嵌入渲染的 PBO 上传开关 |
| `MNP_LOUDNORM` | `0` / `1`；默认 `0` | 响度归一化 |
| `MNP_LOUDNORM_TARGET` | `-40..0` dBFS；默认 `-20` | 响度归一目标 |
| `MNP_EQ` | `0` / `1`；默认 `0` | 10 段参量 EQ |
| `MNP_EQ_BANDS` | 逗号分隔 dB 增益，如 `0,0,3,-2,...` | EQ 各段增益；未设=flat |
| `MNP_DRC` | `0` / `1`；默认 `0` | 动态压缩 |
| `MNP_DRC_THRESH` | `-60..-0.5` dB；默认 `-18` | DRC 阈值 |
| `MNP_DRC_RATIO` | `1..20`；默认 `4` | DRC 压缩比 |
| `MNP_DRC_ATTACK` | `0.5..500` ms；默认 `15` | DRC attack |
| `MNP_DRC_RELEASE` | `20..2000` ms；默认 `250` | DRC release |
| `MNP_SPECTRUM` | `0` / `1`；默认 `0` | 频谱 OSD；也可由配置 `spectrum=1` 开启 |
| `MNP_ABR` | `0` / `1`；默认 `1` | `0` 关闭 HLS/DASH ABR 切档 |
| `MNP_TELEMETRY` | `0` / `1`；默认 `0` | JSONL 遥测 |
| `MNP_TELEMETRY_PATH` | 文件路径；默认 `$HOME/.jishi_player_telemetry.jsonl` | 遥测输出路径 |
| `MNP_PLUGINS` | 插件路径（可多个） | 启动时加载插件；`--plugin` 追加 |
| `MNP_INPUT_CONF` | 文件路径；默认 `~/.jishi_player_input.conf` | 键位绑定文件覆盖 |
| `MNP_OSD_ICON_FONT` | 字体文件路径 | 仅调试用：覆盖**内嵌**的 DejaVu Serif OSD 图标字体（默认只用二进制内嵌字节，不读盘；这是唯一允许的外部字体文件入口，且不参与兜底判断） |
| `MNP_SUB_FONT` | 字体族名 | 字幕字体覆盖（配置 `subtitle.font` 的 env 优先） |
| `MNP_SUB_COLOR` | 颜色值（如 `&H00FFFFFF`） | 字幕主色覆盖（配置 `subtitle.color`） |
| `MNP_SUB_FONTSCALE` | `0.1..5.0`（越界忽略）；默认按配置 | 字幕字号缩放（配置 `subtitle.font_scale`） |
| `MNP_SUB_OUTLINE` | 像素宽度 | 字幕描边宽度（配置 `subtitle.outline`） |

> 字幕字号缩放的规范键是配置 `subtitle.font_scale`（字号级，等价于 mpv 的字号倍率 /
> VLC 的 `--sub-text-scale`）。旧键 `subtitle_scale` 已弃用，仅作兼容别名：只在
> `subtitle.font_scale` 缺省时生效（沿用历史范围 `0.5..3.0`），命中会打弃用告警；
> 两键同时设置时以规范键为准，**不再相乘**。别名不再触发 libass 渲染器级缩放，
> 因此描边/边距不再随旧键一起放大。

### 渲染后端矩阵

| 后端 | 何时用 | 平台 | 支持 | 不支持 / 说明 |
|---|---|---|---|---|
| `d3d11`（别名 `direct3d11`） | Windows 默认 | Windows | 硬解同 API 直采、HDR 直通、`MNP_SCALE`/`MNP_CHROMA`/`MNP_SHARP` 等增强、着色器缓存 | 建不起来或首帧超时会一次性回退 `gl`（`src/main.cpp:459-470`） |
| `gl` | Linux 默认（`probeGl33` 失败则回退 `sw`）；Windows 的回退/显式选项 | Windows / Linux | 硬解互操作（WGL/GLX）、与 D3D11 同一套缩放/色度/锐化实现、着色器缓存 | HDR 直通仅 D3D11 |
| `vk` | 必须显式 `--backend vk`（或配置 `backend=vk`） | **仅 Windows**（Linux 的 X11/Wayland surface 未接，创建会明确失败） | NV12 / NV21 / YUV420P / P010 / YUV420P10（8/10-bit）、BT.601/709/2020 × limited/full、4 个叠加槽（OSD/字幕/控制栏/频谱）、截图、`set_view_mode` 三档（适应/填充/拉伸）、`MNP_VK_DEVICE` 选卡、**设备丢失会话内重建**（`MNP_VK_RECOVER`+`MNP_FAKE_VK_FAULT`）、**HDR 源 tone map→SDR**（`MNP_VK_HDR_DEGRADE`） | 无 HDR10 直通（PQ/HLG 源只能 tone map→SDR，8-bit 输出）；无硬解互操作（任何 GPU 帧都回读 CPU，含 `MNP_HWDEC=vulkan` 的 Vulkan Video 帧）；`MNP_SCALE` / `MNP_CHROMA` / `MNP_SHARP` / `MNP_GAMUT` 无效（设置了会打一次性告警）；未显式 `--hwdec` 时默认软解 |
| `sw` | 兜底（GL/D3D11 不可用） | 全平台 | 纯 CPU 呈现 | 无上述增强开关 |

补充：`vk` 下显式 `--hwdec d3d11va|cuda|...` **不会**被忽略，但因为没有
`interop_present` 槽，GPU 帧会回读 CPU（可能比软解更慢），并打 `[Config]` 告警；
无特殊需要建议 `--hwdec none`（`src/main.cpp:530-545`）。

### `MNP_CONTROLBAR=0`：嵌入式宿主自绘 UI

关闭内置控制栏后，宿主自己查询状态并绘制。可用查询：

- `mnp_ctl_get_state()`（进程内 / IPC `state <key>`）：`pos` / `dur` / `volume` / `speed` / `paused` / `eof` / `audio_device` / `width` / `height`；`dur=0` 表示直播/未知，不要画比例（见 [API_GUIDE §7.2](API_GUIDE.md)）。
- 交互仍走 `mnp_ctl_command()` / IPC 命令：`play` / `pause` / `toggle` / `seek <秒>` / `seek_by <秒>` / `volume <0..150>` / `speed <0.25..4>` 等（全表见 [API_GUIDE §2.1](API_GUIDE.md)）。
- 嵌入式引擎另有 `mnp_render_query_state()`（`pos`/`dur`/`paused`/`eof`/`frame_ready`/`volume`/`speed`/`width`/`height`），直读管线，不受快照写入节流影响；其中 `frame_ready` 是宿主起播就绪的判据（有视频流时表示已有可画的第一帧，纯音频恒为 1）。

注意点：

- 本开关只关控制条自身（位图合成与鼠标/键盘命中，`ControlBar::update/handleEvent` 直接返回）。内置 OSD（顶栏统计 `MNP_STATS`、通知与 `MNP_OSD`）与字幕**仍照常绘制**，需要一并关闭/接管时分别设置。
- 全屏（`F`/`F11`、`fullscreen` 命令）与画面缩放（`V`、`view_mode`、`MNP_VIEW_MODE`）由内核处理，不依赖控制条。
- 控制条原本随窗口/绘制区尺寸变化自动重排版；关闭后宿主自绘 UI 需自己跟随尺寸变化重排。`width`/`height` 是**视频源**尺寸（不是窗口尺寸）。
- OSD 文案的生命周期（如 seek 提示、音频自愈提示）不受本开关影响；内置提示是否要在自绘 UI 场景屏蔽，**需确认**。

## 2. 诊断/测量开关（不改变正常播放结果，除标注的 dump/窗口行为）

| 开关 | 取值 / 默认 | 语义 |
|---|---|---|
| `MNP_ACLK_TRACE` | `0` / `1`；默认 `0` | `1` 每 4 个同步样本打 `[ACLK]` |
| `MNP_AVDISP` | `0` / `1`；默认 `0` | `1` 打开显示时刻误差 `[AVDISP]`（D3D11） |
| `MNP_PRESENT_TRACE` | `0` / `1`；默认 `0` | `1` 打开提交↔vblank 取证（D3D11/GL） |
| `MNP_PACE_PHASE_LOCK` | `0` / `1`；默认 `1` | `1` 把节拍器锚点锁到 vblank 相位；`0` 用任意 now 锚 |
| `MNP_DWMDBG` | `0` / `1`；默认 `0` | `1` 打印 DWM 合成栅格/呈现时间诊断 |
| `MNP_GPU_TIMING` | `0` / `1`；D3D11 默认 `1` | `0` 关闭 GPU 时间戳查询（模拟无计时能力） |
| `MNP_DUMP_FRAME` | 帧序号 N；默认未设置 | 把第 N 个渲染帧写为 PPM（像素门禁） |
| `MNP_DUMP_PTS` | 相对媒体秒 T；默认未设置 | 把首个 `rel>=T` 的帧写为 PPM（跨后端同帧比色） |
| `MNP_SUB_DEBUG` | 每 N 个有字幕帧；默认 0=关 | 打字幕碎片/回读诊断 |
| `MNP_VKPROBE` | `0` / `1`；默认 `0` | `1` 打印 Vulkan Video **解码**探测细节（与 `vk` 渲染后端无关） |
| `MNP_VK_DEVICE` | 设备名字子串；默认未设置=自动打分（独显优先） | **`vk` 渲染后端**选卡覆盖：取第一个名字包含该子串的物理设备；无匹配则回退打分并打印提示。仅 `vk` 生效 |
| `MNP_FILL_BURN` | 帧数 N；默认未设置 | 重复遍历到离屏 FBO 制造填充压力（P4.1 门禁） |
| `MNP_FIXED_WINDOW` | `0` / `1`；默认 `0` | `1` 创建不可缩放窗口（dump 尺寸稳定） |
| `MNP_EARLY_WINDOW` | `0` / `1`；默认 `0` | `1` 不等首帧，提前显示窗口 |
| `MNP_STARTUP_PROFILE` | `0` / `1`；默认 `0` | `1` 打印 `[STARTUP]` 分段耗时 |
| `MNP_CTL_CMD` | 命令文本；默认未设置 | 启动后注入一条控制命令（门禁） |
| `MNP_CTL_DELAY_MS` | 毫秒；默认 0 | 注入命令前的延迟 |
| `MNP_IO_PARK_MS` | 毫秒；默认 `2000` | seek 前 IO worker 停车超时（门禁复现 abandon） |
| `MNP_SEEK_PROF` | `0` / `1`；默认 `0` | **默认关，想用自己开**。seek 分段计时（请求/消费/首帧/flush 等）打印 `[SeekProf]`；只增加日志，**零行为变化、零画质影响**。排查 seek 延迟时开 |
| `MNP_ANCHOR_DIAG` | `0` / `1`；默认 `0` | **默认关，想用自己开**。每次起播判定多打一行 anchor/landing 偏差 + 连击状态取证；判定与起播语义完全不变，**零画质影响**。只在定位 `anchor vs landing WARN` 时开 |
| `MNP_OBS` | `0` / `1`；默认 `0` | **默认关，想用自己开**。每 500ms 一行只读验收快照（位置/暂停态/上屏帧 pts/avdiff/overflow/drop）；不参与任何决策，**零画质影响**，仅压测采集证据 |

## 3. 测试注入开关 ⚠️（只给门禁，不要在生产设置）

| 开关 | 取值 | 语义 |
|---|---|---|
| `MNP_NO_CONFIG_SAVE` | 非空即启用；默认未设置 | 进程退出时不写用户配置（`~/.jishi_player.conf`）。ctest/回归脚本用它防止 e2e 切的倍速/视图模式落盘、污染下一次真实播放 |
| `MNP_FAKE_AUDIO_LOST` | 非 0 | 第 30 次音频 write 伪造端点丢失 |
| `MNP_FAKE_AUDIO_LOST_ONCE` | 非 0 | 端点丢失注入只做一次（WASAPI；配 `MNP_FAKE_AUDIO_LOST=1`，验证"重开后健康"） |
| `MNP_FAKE_DEFAULT_DEV_CHANGE` | 非 0 | 第 30 个缓冲伪造"默认端点变化"通知（WASAPI，只触发一次） |
| `MNP_FAKE_RESET_NOT_STOPPED` | 非 0 | 首次 `Reset` 伪造 `0x88890005`，验证 Stop→Reset 兜底（WASAPI） |
| `MNP_FAKE_GPU_FAULT` | 非 0 | 第 10 次 Present 伪造 `DXGI_ERROR_DEVICE_REMOVED` |
| `MNP_FAKE_VK_FAULT` | 正整数 N；默认未设置=不注入 | 第 N 次 present 强制一次 `VK_ERROR_DEVICE_LOST`（只触发一次），验证 `MNP_VK_RECOVER` 会话内重建；门禁用，**不是产品开关** |
| `MNP_FAKE_GL_LOST` | 非 0 | 第 10 次 render 伪造 `GL_CONTEXT_LOST` |
| `MNP_FAKE_PKT_ALLOC_FAIL` | 非 0 | 模拟 AVPacket 分配失败（OOM 路径） |
| `MNP_AVDISP_FAKE_MS` | 毫秒 | 给 AVDISP 注入固定偏移 |
| `MNP_STALL_FAKE_MS` | 毫秒 | 只停一次渲染心跳，触发停摆看门狗 |
| `MNP_D3D11_SELFTEST` | 非 0 | 执行 D3D11 呈现路径自检 |
| `MNP_D3D11_FAIL_INIT` | 设置即启用（⚠️含 0） | 强制 D3D11 初始化失败，验证回退 GL |
| `MNP_D3D11_DIAG_CLEAR` | 设置即启用（⚠️含 0） | 把清屏色改成可辨颜色 |
| `MNP_INTEROP_FAIL` | 设置即启用（⚠️含 0） | 强制 GL interop 注册失败 |
| `MNP_RENDER_INTEROP_FAIL` | 设置即启用（⚠️含 0） | 强制嵌入渲染 interop 失败 |
| `MNP_FF_DIAG_HANG` | 设置即启用（⚠️含 0） | 首帧路径不消费帧，制造停摆 |
| `MNP_FF_DIAG_STARVED` | 设置即启用（⚠️含 0） | 模拟首帧前无包可读 |

## 4. CLI 参数

完整列表见 `jishi_player --help`；与外部调用相关的：

| 参数 | 语义 |
|---|---|
| `--backend <d3d11\|gl\|vk\|sw>` | 后端；优先于 `RENDER_BACKEND`（`vk` 仅 Windows，且只有显式指定才会用） |
| `--hwdec <auto\|none\|d3d11va\|cuda\|vaapi\|vulkan\|dxva2\|vdpau>` | 解码后端偏好（`vulkan` 指 Vulkan Video 解码） |
| `--scale <lanczos\|lanczos3\|bilinear>` / `--sharpen <0..2>` | 上采样/锐化 |
| `--width/--height <px>` | 窗口尺寸 |
| `--subtitle <file>` / `--plugin <path>` | 字幕/插件 |
| `--loop <none\|list\|single>` / `--resume` | 播放列表循环/续播 |
| `--audio-devices` / `--history` | 枚举音频端点 / 打印历史 |
| `--gpu-adapter <#idx\|0xvendor\|name>` | 选卡（诊断/多卡） |
| `--list-gpu-adapters` | 列 DXGI 适配器 |
| `-v` / `--verbose` | 本次进程打印 debug（等价 `MNP_LOG_LEVEL=debug`） |
| `--seek-stress <n>` | 门禁用的快速 seek 压测 |

## 5. 外部语言怎么设置

环境变量是**子进程**属性；在任何语言里用“启动进程时传 env”的方式设置，不要改父进程全局环境：

```python
import os, subprocess
env = dict(os.environ)
env.update({
    "MNP_IPC_PORT": "18923",
    "MNP_LOG_LEVEL": "info",          # 默认；调试改 debug
    "MNP_LOG_FILE": "/tmp/mnp.log",  # 可选：保留全量日志
})
p = subprocess.Popen([player, media], env=env,
                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
```

对应关系：Rust `Command::env`、Go `exec.Cmd.Env`、Node `spawn(..., {env})`、
Java `ProcessBuilder.environment()`、C# `ProcessStartInfo.Environment`。
进程内 C ABI/嵌入宿主在调用 `mnp_render_gl_start_url` **之前**设置环境变量；
本项目**没有日志回调 ABI**，需要实时日志就捕获子进程 stdout/stderr 或读 `MNP_LOG_FILE`。

**不要把日志当 API**：日志 tag/文案可能随版本变化，控制请走 IPC（`MNP_IPC_PORT`）或
C ABI；日志只用于排障和门禁。默认输出是 6~7 行/10 秒；需要细节用 `-v`，
需要事后取证用 `MNP_LOG_FILE`，ERROR 会自动落 `%TEMP%/mnp_diag_*.log` 并打印 `[DIAG]` 路径。
Windows CMD 读中文先 `chcp 65001`，或直接看 `MNP_LOG_FILE`。

> 说明：`MNP_MEDIA_V1` / `MNP_MEDIA_V2` / `MNP_HISTORY_V1` 是持久化文件格式标记，不是运行时开关。

## 6. 配置文件（不是环境变量）

`~/.jishi_player.conf`（INI）由 `ConfigManager` 读取；常用键：
`backend`、`volume`、`loop`、`audio-device`、`scale`、`sharpen`、
`window-width`、`window-height`、`auto_resume`、`view_mode`、`speed`、
`osd_duration`、`spectrum`、`subtitle.font`、`subtitle.color`、`subtitle.outline`、
`subtitle.font_scale`、`history_0..9`。优先级通常是 **CLI > env > 配置**（具体键见
`src/core/config/config.cpp` 与启动代码）。历史/续播文件独立在 `~/.mnp_media_history`。

`subtitle_scale` 是已弃用的兼容别名（仅当 `subtitle.font_scale` 缺省时生效，命中告警），
新配置请只写 `subtitle.font_scale`。
