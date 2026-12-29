# 测试/门禁开关登记表（私有）

> **本文件不进公开镜像**（`tests/**` 在 `docs/REPO_POLICY.md` 禁止提交清单里）。
> 公开开关表只有 `docs/SWITCHES.md`（集成/播放 + 对外诊断）。
> 规则：**新增任何测试/门禁专用 env，必须同轮登记到这里**，写清作用、注入点、归属门禁；
> 提交前跑 `python tools/check_test_hooks.py`（与 `tools/check_logs.py` 同批）。
> 别的 Agent 的检索路径：`AGENTS.md` 规则 → 本文件 → 代码 `文件:行` → 对应门禁脚本。

| 开关 | 取值 / 默认 | 作用 | 注入点 | 归属门禁 |
|---|---|---|---|---|
| `MNP_FAKE_AUDIO_LOST` | 非 0 | 第 30 次音频 write 伪造端点丢失 | `src/core/audio/WasapiAudioBackend.cpp:330`、`src/core/audio/PulseAudioBackend.cpp:449` | `tests/test_audio_device.cpp`；`bench/verify_audio_loss_win.sh`、`verify_audio_loss_linux.sh`；`bench/ci_gate_win.sh` |
| `MNP_FAKE_AUDIO_LOST_ONCE` | 非 0 | 端点丢失注入只做一次（WASAPI，配 `MNP_FAKE_AUDIO_LOST=1`） | `src/core/audio/WasapiAudioBackend.cpp:337` | `bench/verify_audio_loss_win.sh` |
| `MNP_FAKE_ACTIVATE_FAIL` | 非 0 | 强制 `IAudioClient::Activate` 失败，验证 open 在 enumerator/device 已持有时失败仍能完整回收 COM 资源 | `src/core/audio/WasapiAudioBackend.cpp:152` | 手工：设该变量重复启动/重开音频端点，确认句柄不增长、无 COM 泄漏 |
| `MNP_FAKE_COM_CROSS_THREAD` | 非 0 | `close()` 里把当前线程 id 加 1，模拟 close 落在非 init 线程：验证"跨线程跳过 CoUninitialize"告警路径（只验告警，不减真计数） | `src/core/audio/WasapiAudioBackend.cpp:68` | 手工冒烟：`MNP_FAKE_COM_CROSS_THREAD=1` 重开音频端点，日志须出现 `wasapi.com.uninit_cross_thread`；可与 `MNP_FAKE_ACTIVATE_FAIL=1` 同设验证回落 SDL |
| `MNP_FAKE_WASAPI_INIT_FAIL` | 非 0 | 强制 `IAudioClient::Initialize` 失败，覆盖 enumerator/device 已持有、client 未建这条回收分支 | `src/core/audio/WasapiAudioBackend.cpp:194` | ctest `test_wasapi_init_fail`（device，ENV 注入；无活动端点时测试内部 SKIP） |
| `MNP_FAKE_WASAPI_EVENT_FAIL` | 非 0 | 强制 `CreateEventW` 返 NULL，覆盖 client 已持有、事件句柄未建这条回收分支 | `src/core/audio/WasapiAudioBackend.cpp:215` | ctest `test_wasapi_init_fail`（device） |
| `MNP_FAKE_WASAPI_EVENTHANDLE_FAIL` | 非 0 | 强制 `SetEventHandle` 失败，覆盖 client+事件句柄已持有这条回收分支 | `src/core/audio/WasapiAudioBackend.cpp:225` | ctest `test_wasapi_init_fail`（device） |
| `MNP_FAKE_DEFAULT_DEV_CHANGE` | 非 0 | 第 30 个缓冲伪造"默认端点变化"通知（WASAPI，只触发一次） | `src/core/audio/WasapiAudioBackend.cpp:345` | `bench/verify_audio_loss_win.sh` |
| `MNP_FAKE_RESET_NOT_STOPPED` | 非 0 | 首次 `Reset` 伪造 `0x88890005`（验证 Stop→Reset 兜底） | `src/core/audio/WasapiAudioBackend.cpp:477` | `bench/verify_audio_loss_win.sh` |
| `MNP_FAKE_GPU_FAULT` | 非 0 | 第 10 次 Present 伪造 `DXGI_ERROR_DEVICE_REMOVED` | `src/video/out/d3d11_renderer.cpp:230` | `bench/verify_gpu_fault_win.sh`；`bench/ci_gate_win.sh` |
| `MNP_FAKE_VK_FAULT` | 正整数 N | 第 N 次 present 强制一次 `VK_ERROR_DEVICE_LOST`，验证会话内重建（`MNP_VK_RECOVER`） | `src/video/out/vk_renderer.c:1862` | ctest `test_vk_recover`（`CMakeLists.txt:749`，ENV 里注入 N=3） |
| `MNP_FAKE_VK_INIT_FAIL` | 非 0 | VK 后端 init 在碰任何 Vulkan 调用前强制失败，验证入口失败回收 api/priv、状态可重试 | `src/video/out/vk_init.c:1028` | ctest `test_gpu_backend_init_fail`（engine，ENV 注入） |
| `MNP_FAKE_VK_INSTANCE_FAIL` | 非 0 | 伪造 `vkCreateInstance` 返回 `VK_ERROR_INITIALIZATION_FAILED`，覆盖实例创建失败回收 | `src/video/out/vk_init.c:157` | 挂账：headless ctest 不可达（需 VK 实例/表面）；替代取证=真播放器 `--backend vk` 带 env 跑 |
| `MNP_FAKE_VK_SWAPCHAIN_FAIL` | 非 0 | 伪造交换链初始创建/重建失败，覆盖初始创建失败回收与 `fail_new` 中途回收（保留旧链） | `src/video/out/vk_init.c:423`、`src/video/out/vk_renderer.c:642` | 挂账：headless ctest 不可达（需活设备+交换链）；替代取证=真播放器 vk 门禁 |
| `MNP_FAKE_VK_ALLOC_FAIL` | 非 0 | 强制 VK init 各 host 分配（formats/present_modes/images/views/framebuffers/render_finished/overlay_fbs）返 NULL，验证 OOM 判空与回收 | `src/video/out/vk_init.c:311/352/435/450/518/581/998` | 挂账：headless ctest 不可达（需活设备）；替代取证=真播放器 vk 门禁 |
| `MNP_FAKE_GL_INIT_FAIL` | 非 0 | GL 后端 init 在碰任何 GL 调用前强制失败，验证入口失败回收 api/priv、状态可重试 | `src/video/out/gl_renderer.c:1604` | ctest `test_gpu_backend_init_fail`（engine，ENV 注入） |
| `MNP_FAKE_GL_TEX_ALLOC_FAIL` | 非 0 | 强制字幕纹理数组 calloc 返 NULL，覆盖字幕纹理分配失败回收 | `src/video/out/gl_renderer.c:1414` | 挂账：headless ctest 不可达（需 GL 上下文）；替代取证=真播放器 `--backend gl` 带 env 跑 |
| `MNP_FAKE_OSD_ALLOC_FAIL` | 非 0 | 伪造 OSD 位图双缓冲池 malloc 失败（第一块置空），覆盖失败分支新块回收与旧池保留 | `src/render/subtitle_renderer_osd.cpp:791` | ctest `test_osd_pool_alloc_fail`（engine，ENV 注入；存活块计数对称取证） |
| `MNP_FAKE_CONVBUF_ALLOC_FAIL` | 非 0 | 伪造转换帧 `av_frame_get_buffer` 失败，覆盖 conv 帧缓冲分配失败回收（`av_frame_free`） | `src/render/renderer.cpp:558` | 挂账：headless ctest 不可达（需活 GL 上下文 + 已 init 的 Renderer + 非直通 CPU 帧）；替代取证=真播放器跑 422/444 帧带 env 观察 `conv.buffer_alloc_failed` |
| `MNP_FAKE_GL_LOST` | 非 0 | 第 10 次 render 伪造 `GL_CONTEXT_LOST` | `src/video/out/gl_video_pass.c:582` | `bench/verify_gl_lost_win.sh`；`bench/ci_gate_win.sh` |
| `MNP_FAKE_PKT_ALLOC_FAIL` | 非 0 | 模拟 `AVPacket` 分配失败（OOM 路径） | `src/pipeline/pipeline_setup.cpp:94` | `bench/verify_oom_path_win.sh`；`bench/ci_gate_win.sh` |
| `MNP_FAKE_DEC_ALLOC_FAIL` | 非 0 | 强制 `avcodec_alloc_context3` 返 NULL（HW 设备上下文已持有 / SW 纯解两条路径同钩），覆盖 context 未建的回收 | `src/core/decoder/decoder.cpp:676`（HW）、`:851`（SW） | ctest `test_decoder_alloc_fail`（engine，SW 段覆盖；HW 段挂账：headless 不可达，需真实 hwdevice） |
| `MNP_FAKE_DEC_OPEN_FAIL` | 非 0 | 强制 `avcodec_open2` 返 `AVERROR(ENOMEM)`，覆盖 context 已分配的半程回收（free context；HW 路径同时 unref 设备上下文） | `src/core/decoder/decoder.cpp:718`（HW）、`:887`（SW） | ctest `test_decoder_alloc_fail`（engine，SW 段覆盖；HW 段挂账：headless 不可达） |
| `MNP_FAKE_ADEC_ALLOC_FAIL` | 非 0 | 强制音频解码器 `avcodec_alloc_context3` 返 NULL，覆盖音频 context 未建的回收 | `src/core/audio/AudioDecoder.cpp:45` | ctest `test_decoder_alloc_fail`（engine） |
| `MNP_FAKE_ADEC_OPEN_FAIL` | 非 0 | 强制音频 `avcodec_open2` 返 `AVERROR(ENOMEM)`，覆盖音频 context 已分配的回收 | `src/core/audio/AudioDecoder.cpp:64` | ctest `test_decoder_alloc_fail`（engine） |
| `MNP_INJECT_RENDER_FAIL` | 非 0 | `render()` 恒回报"没上屏"（EOF/收尾路径） | `src/render/renderer.cpp:88` | `bench/verify_eof_teardown.sh` |
| `MNP_IO_PARK_MS` | 毫秒；默认 2000 | seek 前 IO worker 停车握手超时注入（确定性命中 abandon 分支） | `src/pipeline/demux_supply.cpp:873` | `bench/verify_ioworker_slow_win.sh`；`bench/ci_gate_win.sh` |
| `MNP_NO_CONFIG_SAVE` | 非 0 | 不写用户配置（防 e2e 的 2x/0.5x 污染下一条真实播放）；同时挡住宿主 `recordHistory` 与媒体层 `mnp_media_history_set`/`clear` 的历史落盘（后者只更内存，不删真实历史文件） | `src/pipeline/playback_lifecycle.cpp:24`、`src/main.cpp:327`、`src/media/mnp_media.cpp:1112,1147` | 全部 ctest（`ctest_win.sh` / `ctest_linux.sh` 统一设置） |
| `MNP_FILL_BURN` | 帧数 N | 重复遍历到离屏 FBO 制造填充压力 | `src/video/out/gl_video_pass.c:696` | P4.1 填充门禁（`bench/verify_p4_1*.sh`） |
| `MNP_DUMP_FRAME` | 帧序号 N | 把第 N 个渲染帧写为 PPM | `src/render/renderer.cpp:179`、`:831` | 像素比色/后端平价门禁 |
| `MNP_DUMP_PTS` | 相对媒体秒 T | 把首个 `rel>=T` 的帧写为 PPM | `src/render/renderer.cpp:182`、`:833` | 跨后端同帧比色门禁 |
| `MNP_FIXED_WINDOW` | 非 0 | 创建不可缩放窗口（dump 尺寸稳定） | `src/render/renderer.cpp:160` | 像素门禁（固定窗口尺寸） |
| `MNP_EARLY_WINDOW` | 非 0 | 不等首帧，提前显示窗口 | `src/render/renderer.cpp:180` | 首帧/窗口门禁 |
| `MNP_CTL_CMD` | 命令文本 | 启动后注入控制命令（分号分隔） | `src/pipeline/render_loop_driver.cpp:250` | seek/倍速/音量等 e2e 门禁 |
| `MNP_CTL_DELAY_MS` | 毫秒；默认 0 | 注入命令前的延迟 | `src/pipeline/render_loop_driver.cpp:261` | 同 `MNP_CTL_CMD` |
| `MNP_HDR_FORCE_CAPABLE` | 非 0 | 假装显示支持 HDR10（SDR 机器验证直通选路/回退） | `src/video/out/d3d11_renderer.cpp:467` | HDR 直通门禁 |
| `MNP_D3D11_SELFTEST` | 非 0 | 执行 D3D11 呈现路径自检 | `src/platform/window_win32.cpp:118` | D3D11 呈现自检门禁 |
| `MNP_D3D11_FAIL_INIT` | 设置即启用（含 0） | 强制 D3D11 初始化失败，验证回退 GL | `src/video/out/d3d11_renderer.cpp:340` | 后端回退门禁 |
| `MNP_D3D11_DIAG_CLEAR` | 设置即启用（含 0） | 清屏色改成可辨颜色 | `src/video/out/d3d11_video_pass.cpp:647` | D3D11 诊断/像素门禁 |
| `MNP_INTEROP_FAIL` | 设置即启用（含 0） | 强制 GL interop 注册失败 | `src/video/out/gl_renderer.c:1127` | interop 降级门禁 |
| `MNP_FAKE_VAAPI_DECERR` | 正整数 N | 前 N 次 VAAPI→EGL 绑定伪造"表面解码失败"（与真实 `VA_STATUS_ERROR_DECODING_ERROR` 同一出口），验证帧级错误只丢帧、不误判 interop 破裂 | `src/video/out/vaapi_egl.c:149` | 挂账：headless ctest 不可达（需真 VAAPI 硬解 + EGL）；替代取证=真机 4K 直播带 env 观察 `vaapi.egl frame_bad` 且零拷贝保持 |
| `MNP_RENDER_INTEROP_FAIL` | 设置即启用（含 0） | 强制嵌入渲染 interop 失败 | `src/control/mnp_render.cpp:942`、`:1063` | 嵌入渲染 interop 门禁 |
| `MNP_AVDISP_FAKE_MS` | 毫秒 | 给 AVDISP 注入固定偏移 | `src/video/out/present_sync.cpp:64` | AVDISP 门禁 |
| `MNP_STALL_FAKE_MS` | 毫秒 | 只停一次渲染心跳，触发停摆看门狗 | `src/pipeline/render_loop_driver.cpp:145` | 停摆看门狗门禁 |
| `MNP_FF_DIAG_HANG` | 设置即启用（含 0） | 首帧路径不消费帧，制造停摆 | `src/pipeline/render_loop_driver.cpp:150` | 首帧停摆门禁 |
| `MNP_FF_DIAG_STARVED` | 设置即启用（含 0） | 模拟首帧前无包可读 | `src/pipeline/sync_diag.h:68` | 首帧停摆门禁 |
| `MNP_TEST_CRASHDIAG` | 非 0 | 测试进程安装崩溃处理器 | `tests/win_crash_diag.h:132` | ctest / `ctest_win.sh` |
| `MNP_TEST_CRASHLOG` | 路径 | 崩溃处理器日志落点 | `tests/win_crash_diag.h:33` | ctest |
| `MNP_TEST_SLOW_FACTOR` | 数字 | 测试里放大 sleep，暴露慢路径 | `tests/test_sleep_pump.h:27` | ctest |
| `MNP_TEST_STATE_DIR` | 目录 | 媒体 ABI 测试的临时状态目录 | `tests/test_media_abi.c:63` | ctest |
| `MNP_TEST_PAUSE_CYCLE` | 非 0 | seek e2e 的暂停/恢复循环 | `tests/test_seek_e2e.cpp:73` | ctest |
| `MNP_TEST_TRIM_DELAY_MS` | 毫秒；默认 0 | 精确 seek 每个被丢弃的追赶帧注入睡眠，确定性制造慢追赶 | `src/pipeline/demux_supply.cpp:469` | `tests/stress_random_seek.py`（配 `MNP_SEEK_EXACT_BUDGET_MS=5000`） |
| `MNP_SEEK_ASSERT` | 非 0；Debug 默认常开，Release 需显式开 | seek 状态机不变式巡检，触发打印现场与最近 trace | `src/pipeline/async_pipeline.cpp:3394` | `out/seek_trace_matrix.py`、`out/auto/final/random100.py` |
| `MNP_GOP_DEGRADE` | 非 0 启用；默认 0（关） | K 落点退化实验开关；默认关，Windows/Linux A/B 均为负收益 | `src/pipeline/seek_coordinator.cpp:111` | 对照实验：`MNP_GOP_DEGRADE=1` 与默认 0 各跑 300 随机 |
| `MNP_REL_SEEK` | `keyframes` 启用；缺省/其他值=exact | 相对 seek 落点模式；keyframes 等价 mpv `--hr-seek=default` | `src/pipeline/async_pipeline.cpp:1147` | 对照实验：`$env:MNP_REL_SEEK='keyframes'` vs 默认 |
| `MNP_DRAG_PREVIEW` | `keyframes` 启用；缺省/其他值=exact | 进度条拖动过程落点模式；松手仍 exact | `src/pipeline/async_pipeline.cpp:1148`、`src/pipeline/ui_events.cpp:23` | 拖动对照实验 |
| `MNP_LIVE_GUARD` | 非 0；默认 0 | 直播路径结算状态机污染断言 | `src/pipeline/async_pipeline.cpp:3454` | `out/auto/live/live_e2e.py` |
| `MNP_AVSYNC_TRACE` | 非 0；默认 0 | 渲染线程每 100ms 采样音画漂移 | `src/pipeline/async_pipeline.cpp:3661` | `out/auto/av_sync/av_sync_linux.py` |
| `MNP_JOINT_PRESENT` | `0` 关闭；默认开 | 关闭联合起播保持，用于 keyup→present 延迟对照 | `src/pipeline/async_pipeline.cpp:188` | `out/auto/final/random_seek_linux.py` |
| `MNP_ASS_DEBUG` | 任意非空 | `test_osd_font` 打印累积的 libass 日志 | `tests/test_osd_font.cpp:299` | 手工：`$env:MNP_ASS_DEBUG='1'; test_osd_font.exe` |
| `MNP_SCALE100` | 任意非空 | `test_libass_min` 切到 H 变体制造空位图 | `tests/test_libass_min.cpp:89` | 手工：`$env:MNP_SCALE100='1'; test_libass_min.exe` |
| `MNP_KEYBIND_SETTLE` | 任意非空（或传第 3 个参数） | `test_keybind` 追加真实节奏长按 + keyup 结算门禁 | `tests/test_keybind.cpp:51` | 手工：`$env:MNP_KEYBIND_SETTLE='1'; test_keybind.exe` |
| `MNP_KEYBIND_TAP_ONLY` | 任意非空（隐含 `MNP_KEYBIND_SETTLE`） | 只跑单发点按对照，跳过 12s 长按 | `tests/test_keybind.cpp:54` | 手工：两个变量同设 |
| `MNP_QC_ADD_SINK` | `1` 才跑；默认不设 | `test_audio_device` 允许真实新增/切换 `mnp_qc_sink` | `tests/test_audio_device.cpp:65` | 音频设备门禁脚本 |
