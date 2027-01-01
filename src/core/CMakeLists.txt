# OpenGL/Vulkan 渲染器源文件
# gpu_selector.c（空文件）已切除；vk_renderer.c 保留编译（ Vulkan Video 备用）
set(GL_RENDERER_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/gl_renderer.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/gl_shader_sources.c   # GLSL 源码常量（自 gl_renderer.c 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/gl_overlay_gl.c       # 字幕/OSD 覆盖层（自 gl_renderer.c 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/gl_video_pass.c       # 视频 pass（自 gl_renderer.c 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/gpu_renderer.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/vk_renderer.c
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/vk_init.c                # Vulkan 实例/设备/交换链/固定管线初始化
    # D3D11 渲染后端（直采解码纹理，不经跨 API 共享）。
    # 非 Windows 也留在表内：文件里是 #ifdef _WIN32 + 返回 NULL 的 #else，
    # 而 gpu_renderer.c 无条件引用该工厂符号 ⇒ 拿掉它 Linux 侧会链接失败。
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_renderer.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_device.cpp           # 设备/显示能力/交换链（自 d3d11_renderer.cpp 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_shader_sources.cpp  # D3D11 HLSL 源码常量（自 d3d11_renderer.cpp 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_shader.cpp          # DXBC 缓存与 shader 编译（自 d3d11_renderer.cpp 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_video_pass.cpp      # 视频 pass 与共享绘制 helper（自 d3d11_renderer.cpp 迁出）
    ${CMAKE_CURRENT_SOURCE_DIR}/../video/out/d3d11_overlay.cpp         # RGBA 层/字幕/截图（自 d3d11_renderer.cpp 迁出）
)

# 高级播放优化模块
# FrameDropManager（决策函数零调用）/ThreadScheduler（仅构造未使用）已切除
set(ADVANCED_PLAYBACK_SOURCES
    predict/DecodePredictor.cpp
)

# X11 探测提前到源表组装前：找不到 X11 开发头时不编入两个 X11 TU
# （它们无条件 #include <X11/Xlib.h>，缺头直接编译失败）；工厂运行期回落 SDL。
# 下方 player_core 块复用同一 X11_FOUND 结果补宏/头目录/链接库。
if(NOT WIN32)
    find_package(X11 QUIET)
endif()

# 平台原生化窗口层：SDL 兜底 + 工厂常驻；原生实现按平台编译
set(PLATFORM_SOURCES
    ../platform/window_sdl.cpp
    ../platform/window_factory.cpp
)
if(WIN32)
    list(APPEND PLATFORM_SOURCES ../platform/window_win32.cpp
        ../platform/win32_utils.cpp
        ../platform/win32_hint.cpp
        ../platform/mnp_gl_loader_win32.cpp   # GL 3.x 转发桩
        ../platform/vk_loader_win32.cpp)     # 单文件 exe：释放内嵌的 vulkan-1.dll
    # 【Windows】D3D11VA→GL 零拷贝 D3D 侧半边（WGL 半边在 gl_renderer.c）
    list(APPEND PLATFORM_SOURCES ../render/d3d11_interop.cpp)
    # D3D11 呈现路径自检（设备+交换链+回读+Present；只在 Windows 编）
    list(APPEND PLATFORM_SOURCES ../video/out/d3d11_selftest.cpp)
    # GL/Vulkan 的 DWM 合成栅格 + 呈现取证（Windows）
    list(APPEND PLATFORM_SOURCES ../video/out/win_vsync_trace.cpp)
    # 每帧显示时刻误差：提交 QPC ↔ vblank QPC 配对（Windows）
    list(APPEND PLATFORM_SOURCES ../video/out/present_sync.cpp)
else()
    if(X11_FOUND)
        list(APPEND PLATFORM_SOURCES ../platform/window_x11.cpp
            ../platform/window_x11_egl.cpp)   # Linux 默认呈现后端（EGL 入口即 Dlopen，缺库回落 GLX）
    endif()
    # 【VAAPI 零拷贝】DRM_PRIME → EGLImage → GL 纹理（Linux 专用，入口点运行期解析）
    list(APPEND PLATFORM_SOURCES ../video/out/vaapi_egl.c)
endif()

# Windows 原生音频后端（WASAPI）仅 Windows 编译
set(AUDIO_BACKEND_SOURCES "")
if(WIN32)
    list(APPEND AUDIO_BACKEND_SOURCES audio/WasapiAudioBackend.cpp audio/wasapi_devices.cpp)
endif()

# Linux 原生音频后端（PulseAudio）：
# libpulse 检测/宏/链接在根 CMakeLists（add_subdirectory 前，目录级传播）。
# 这里只按检测结果决定是否把源文件编进 player_core。
if(NOT WIN32 AND PULSE_LIB AND PULSE_SIMPLE_LIB)
    list(APPEND AUDIO_BACKEND_SOURCES audio/PulseAudioBackend.cpp)
endif()

# 【内嵌字体】把 OSD 图标字体编进二进制（构建期生成 C++ 字节数组）：
# Windows/Linux、本机/CI 走同一逻辑，产物不再依赖 fonts/ 目录。
# 字体是硬要求（图标字形必须由二进制兜底），缺 Python3 直接失败而不是静默降级。
find_package(Python3 COMPONENTS Interpreter QUIET)
set(MNP_OSD_FONT_CPP "${CMAKE_BINARY_DIR}/generated/osd_font_data.cpp")
set(MNP_OSD_FONT_SRC "")
if(NOT Python3_Interpreter_FOUND)
    message(FATAL_ERROR
        "Python3 not found: OSD icon font must be embedded into the binary. "
        "Install Python 3 (build-time only) and re-configure.")
endif()
add_custom_command(OUTPUT "${MNP_OSD_FONT_CPP}"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/generated"
    COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/cmake/embed_font.py"
            "${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSerif.ttf"
            "${MNP_OSD_FONT_CPP}"
    DEPENDS "${CMAKE_SOURCE_DIR}/assets/fonts/DejaVuSerif.ttf"
            "${CMAKE_SOURCE_DIR}/cmake/embed_font.py"
    COMMENT "embed OSD icon font into binary")
set(MNP_OSD_FONT_SRC "${MNP_OSD_FONT_CPP}")
add_compile_definitions(MNP_OSD_FONT_EMBEDDED=1)

# 【Linux 窗口图标】把 256px 图标 PNG 编进二进制：X11 要自己写 _NET_WM_ICON，
# SDL 要喂 SDL_SetWindowIcon，运行期必须拿到像素；不依赖 AppImage 里
# /usr/share/icons 的系统安装，也不读外部文件。
# 只加进非 Windows 的源表：Windows 图标走 .rc 资源 + 窗口类 hIcon。
if(NOT WIN32)
    set(MNP_WINDOW_ICON_CPP "${CMAKE_BINARY_DIR}/generated/window_icon_data.cpp")
    add_custom_command(OUTPUT "${MNP_WINDOW_ICON_CPP}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_BINARY_DIR}/generated"
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_SOURCE_DIR}/cmake/embed_font.py"
                "${CMAKE_SOURCE_DIR}/assets/icons/jishi_player_256.png"
                "${MNP_WINDOW_ICON_CPP}" kWindowIconPngData kWindowIconPngSize
        DEPENDS "${CMAKE_SOURCE_DIR}/assets/icons/jishi_player_256.png"
                "${CMAKE_SOURCE_DIR}/cmake/embed_font.py"
        COMMENT "embed window icon into binary")
    list(APPEND PLATFORM_SOURCES "${MNP_WINDOW_ICON_CPP}"
        ../platform/window_icon.cpp)
endif()

add_library(player_core
    ../ui/control_bar.cpp   # 原生控制条
    ../ui/control_bar_layout.cpp   # 控制栏布局与菜单几何
    ../ui/control_bar_events.cpp   # 控制栏输入事件与显隐状态
    ../ui/control_bar_icons.cpp   # 控制栏图标（自 control_bar.cpp 迁出）
    ../ui/control_bar_host.cpp   # 控制栏宿主职责（tick/389 通知通道/节流）
    ../ui/seek_preview.cpp  # 拖动预览缩略图（独立解码线程）
    demuxer/demuxer.cpp
    decoder/decoder.cpp
    ../util/log_c.cpp   # C 渲染文件的日志薄封装（mnp_log_emit_c，桥进 jishi::log）
    decoder/hwdecoder.cpp
    decoder/hw_decoder_factory.cpp   # 【架构抽取】HW 传输模式协商收口（自 async_pipeline 搬入）
    decoder/vk_video_probe.cpp   # Vulkan Video 能力探测（dlopen）
    decoder/cuda_gfx.cpp
    config/config.cpp
    frame_pool/frame_pool.cpp
    # 【媒体边界】playlist 属"播什么"，归宿主/媒体层（src/media），内核不编
    synchronizer/synchronizer.cpp
    audio/AudioDecoder.cpp
    audio/AudioOutput.cpp
    audio/SdlAudioBackend.cpp
    ${AUDIO_BACKEND_SOURCES}
    audio/LoudnessNormalizer.cpp
    audio/Equalizer.cpp
    audio/DynamicsCompressor.cpp
    audio/SpectrumAnalyzer.cpp
    audio/AudioFrameQueue.cpp
    audio/AudioPacketQueue.cpp
    ../video/VideoFrameQueue.cpp
    subtitle/subtitle_track.cpp
    subtitle/srt_parser.cpp
    subtitle/subtitle_manager.cpp
    subtitle/bitmap_subtitle_decoder.cpp   # 位图字幕（PGS/VobSub）解码 → RGBA 事件
    subtitle/embedded_text_subtitle.cpp    # 内嵌文本字幕（SRT/ASS/WebVTT 等）提取 → ASS
    ../pipeline/async_pipeline.cpp
    ../pipeline/demux_supply.cpp   # demux 音频包入队段（自 async_pipeline.cpp 迁出）
    ../pipeline/pause_ui.cpp   # 暂停态底图/UI（自 async_pipeline.cpp 迁出，行为不变）
    ../pipeline/sync_policy.cpp   # 音画同步策略（自 async_pipeline.cpp 迁出，行为不变）
    ../pipeline/render_frame_present.cpp   # 每帧准入/呈现段（自 async_pipeline.cpp 迁出）
    ../pipeline/pipeline_setup.cpp   # load()/start() 会话准备段（自 async_pipeline.cpp 迁出）
    ../pipeline/playback_lifecycle.cpp   # stop()/resumePlayback() 资源与恢复段（自 async_pipeline.cpp 迁出）
    ../pipeline/pipeline_seek.cpp   # executeSeek 执行分段（自 async_pipeline.cpp 迁出）
    ../pipeline/audio_gate.cpp   # 音频门控释放/解码决策段（自 async_pipeline.cpp 迁出）
    ../pipeline/pace_control.cpp   # vsync 节拍判定/排期/落地统计（自 async_pipeline.cpp 迁出）
    ../pipeline/live_reconnect.cpp   # 直播重连预探测/入口重解析（自 async_pipeline.cpp 迁出）
    ../pipeline/ui_events.cpp   # 控制条动作/外部命令排空（自 async_pipeline.cpp 迁出）
    ../pipeline/decode_diag.cpp   # HW 表面池收紧/容量账（自 async_pipeline.cpp 迁出）
    ../pipeline/overlay_layers.cpp   # GL 合成层 OSD/控制栏/频谱（自 async_pipeline.cpp 迁出）
    ../pipeline/render_loop_driver.cpp   # 渲染主循环（–+圈尾）
    ../pipeline/render_tuner.cpp   # 渲染调优域（/，Host 纯转发）
    ../pipeline/seek_coordinator.cpp  # seek 状态域（请求/意图/trim/门控判定，纯状态迁移）
    ../pipeline/io_worker.cpp      # 可抛弃 IO worker
    ../pipeline/hls_abr.cpp
    ../pipeline/dash_abr.cpp
    ../pipeline/network_resilience.cpp   # 【架构债抽取】网络韧性决策（纯逻辑）
    ../pipeline/firstframe_shape.cpp     # 首帧停摆的形状判据（纯决策，可单元测试）
    ../pipeline/frame_scheduler.cpp      # 【架构债抽取】帧调度决策（纯逻辑）
    ../pipeline/diag_ring.cpp            # 【常开自诊断】seek/音频/门控环记录，停摆落盘
    ../render/renderer.cpp
    ../render/image_encode.cpp   # 截图 PPM → PNG/JPEG 编码（复用 FFmpeg）
    ../render/subtitle_renderer.cpp
    ../render/subtitle_renderer_osd.cpp   # OSD/频谱/文本渲染（自 subtitle_renderer.cpp 迁出）
    ../render/subtitle_renderer_render.cpp # ASS 帧渲染/位图合成/资源释放（自 subtitle_renderer.cpp 迁出）
    ../control/player_controller.cpp
    ../control/key_bindings.cpp
    ../control/mnp_control.cpp      # C ABI 控制接口（宿主侧）
    ../control/mnp_player.cpp       # 【内核 API v1】类型化控制/状态/事件门面
    ../control/mnp_ipc.cpp          # 跨进程控制通道（socket）
    plugin/command_bus.cpp
    plugin/telemetry.cpp
    plugin/plugin_manager.cpp
    ${GL_RENDERER_SOURCES}
    ${ADVANCED_PLAYBACK_SOURCES}
    ${PLATFORM_SOURCES}
    ${MNP_OSD_FONT_SRC}
    embedded_font.cpp               # 内嵌字体访问口（libass / X11 / Win32 共用）
)
# ../platform/audio/video_window 两文件切除：零调用的死代码
# ../render/shader.cpp 切除：Shader 类零调用（GL 走 gl_renderer 直调）

target_include_directories(player_core PRIVATE ${OPENGL_INCLUDE_DIR})

# SDK 各入口共享的实现只编译一次；导出层与依赖仍由各 target 独立决定。
add_library(mnp_control_core OBJECT
    ../control/mnp_player.cpp
    ../control/mnp_control.cpp
    plugin/command_bus.cpp
)
add_library(mnp_render_core OBJECT
    ../control/mnp_render.cpp
    ../control/mnp_render_stubs.c
    ../control/abi_layout_check.cpp
    ../subtitle/osd_manager.cpp
)
add_library(mnp_media_core OBJECT
    ../media/mnp_media.cpp
)
foreach(_core mnp_control_core mnp_render_core mnp_media_core)
    target_include_directories(${_core} PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../../include
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${OPENGL_INCLUDE_DIR})
    set_target_properties(${_core} PROPERTIES POSITION_INDEPENDENT_CODE ON)
endforeach()

# 【渲染 API】mnp_render：头less 引擎 + 外部 GL 上下文绘制（任意语言宿主嵌入，
# mpv_render_context 同款形态）。链 player_core 全引擎（demux/decode/audio/同步）。
# 字幕第三方库（libass/fontconfig/harfbuzz/freetype/fribidi 静态库非 fPIC）以
# 自动生成的空桩替代（mnp_render_stubs.c——headless 不初始化字幕，永不执行；
# 重新生成：bash bench/build_render_stubs.sh）
add_library(mnp_render SHARED
    $<TARGET_OBJECTS:mnp_render_core>
    $<TARGET_OBJECTS:mnp_control_core>
)
target_include_directories(mnp_render PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${OPENGL_INCLUDE_DIR}
)
set_target_properties(mnp_render PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    OUTPUT_NAME mnp_render
)
# 显式导出面（.def）：只导出公开 C ABI。此前 WINDOWS_EXPORT_ALL_SYMBOLS
# 会把 1000+ 个 C++/STL 符号一起导出——第三方可能误绑内部符号，本地一升级就断。
if(WIN32)
    target_sources(mnp_render PRIVATE ../control/mnp_render.def)
endif()

# 【嵌入引擎副本同步】真正的加载路径是 <build>/src/core/Release/mnp_render.dll，
# player_core 的修复必须重新链接进这个 DLL 才对嵌入宿主生效
# ——只编 jishi_player 不会重建它，这正是"原生已修好、嵌入端症状依旧"的原因
# （当年由 Qt 前端踩出）。而 <build>/Release/mnp_render.dll 是一份历史遗留副本
# （曾长期是旧版本，导致 ctypes 缺符号），保持与主产物同步，避免再次误用。
add_custom_command(TARGET mnp_render POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:mnp_render>"
            "$<TARGET_FILE_DIR:jishi_player>"
    COMMENT "sync mnp_render runtime copy next to jishi_player")
target_link_libraries(mnp_render PRIVATE
    player_core ${FFMPEG_LIBRARIES} ${SDL2_LIBRARIES} ${OPENGL_LIBRARIES}
    ${MNP_VULKAN_LIB} ${MNP_PLATFORM_LIBS})
set_property(TARGET player_core PROPERTY POSITION_INDEPENDENT_CODE ON)

target_include_directories(player_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}
)

# X11/GLX（Linux）：编译开关 + 链接（GLX 符号在 libGL 内）
if(NOT WIN32)
    find_package(X11 QUIET)
    if(X11_FOUND)
        target_compile_definitions(player_core PRIVATE MNP_HAVE_X11)
        target_include_directories(player_core PRIVATE ${X11_INCLUDE_DIR})
        target_link_libraries(player_core ${X11_LIBRARIES})
        message(STATUS "Platform window: X11+GLX native backend enabled")

        # 引导文案的中文渲染走 Xft（fontconfig 选字 + freetype 光栅化）：
        # 现代发行版只提供 Xft 字体，核心字体 X 字体名基本为空。
        # 找不到 Xft 开发包 → 不定义宏，window_x11.cpp 退回核心字体，
        # 此时中文一律判否、引导文案走英文，仍然不会出现方块。
        find_path(MNP_XFT_INCLUDE_DIR X11/Xft/Xft.h)
        find_library(MNP_XFT_LIBRARY NAMES Xft)
        find_library(MNP_XRENDER_LIBRARY NAMES Xrender)
        if(MNP_XFT_INCLUDE_DIR AND MNP_XFT_LIBRARY AND MNP_XRENDER_LIBRARY)
            target_compile_definitions(player_core PRIVATE MNP_HAVE_XFT)
            target_include_directories(player_core PRIVATE ${MNP_XFT_INCLUDE_DIR})
            target_link_libraries(player_core
                ${MNP_XFT_LIBRARY} ${MNP_XRENDER_LIBRARY})
            message(STATUS "Platform window: Xft text rendering enabled (${MNP_XFT_LIBRARY})")
        else()
            message(STATUS "Platform window: Xft dev missing (libxft-dev), hint text uses core fonts only")
        endif()
    else()
        message(STATUS "Platform window: X11 dev headers missing, native backend disabled (sdl fallback only)")
    endif()
endif()

# mnp_control：C ABI 控制接口独立共享库（ctypes/Qt/IPC 直接加载，
# 不依赖 SDL/FFmpeg/GL —— 仅命令总线 + 事件/状态队列）
add_library(mnp_control SHARED
    $<TARGET_OBJECTS:mnp_control_core>
    ../control/mnp_ipc.cpp
)
target_include_directories(mnp_control PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
set_target_properties(mnp_control PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    OUTPUT_NAME mnp_control
)
# 显式导出面（.def）：只导出 mnp_ctl_* / mnp_player_* 公开 C ABI。
# 不挂 .def 时 MSVC 对无 dllexport 的 DLL 不生成导出表（也无 .exp/.lib），
# 运行期 ctypes/Qt 按名取符号全部失败；与 mnp_render / mnp_media 同款写法。
if(WIN32)
    target_sources(mnp_control PRIVATE ../control/mnp_control.def)
endif()
# 【Windows 全目标构建修复】mnp_control 把 mnp_ipc.cpp（跨进程控制通道）打进了
# 自己的二进制：Winsock2 的 accept/bind/listen/closesocket/ioctlsocket/htonl…
# 在 MSVC 下不在默认导入库里 → 一串 `__imp_* 无法解析` 的 LNK2019。
# Linux 侧 socket 在 libc 里，所以只在 Windows 追加；同文件下方 player_core
# 已有同款条件链接（ws2_32 d3d11），此处照它的写法补齐，不另立机制。
if(WIN32)
    target_link_libraries(mnp_control ws2_32)
endif()

# 【媒体层 v1】mnp_media：内核外的播放列表/媒体管理（CRUD/排序/循环/
# 持久化/恢复），不依赖 FFmpeg/SDL/GL/内核内部结构；可被 Qt/Python/IPC 前端
# 直接加载。内核只接收它选出的单条 URL。
add_library(mnp_media SHARED
    $<TARGET_OBJECTS:mnp_media_core>
)
target_include_directories(mnp_media PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}
)
set_target_properties(mnp_media PROPERTIES
    POSITION_INDEPENDENT_CODE ON
    OUTPUT_NAME mnp_media
)
# 只导出 mnp_media_* 公开 C ABI。
if(WIN32)
    target_sources(mnp_media PRIVATE ../media/mnp_media.def)
endif()
# 【踩坑】pa_simple 的实现不在 libpulse.so，而在单独的
# libpulse-simple.so——只链 -lpulse 会 undefined reference（实测）。
# 【Windows 断裂修复】原此处写裸 `pulse pulse-simple`，在 MSVC 下生成
# pulse.lib/pulse-simple.lib 进链接 → LNK1181（ Q 项落在 Linux 侧
# 未过 Windows 构建）。改由根 CMakeLists 的 MNP_PULSE_LINK 统一守卫：
# 有 PulseAudio 时是两条完整库路径，Windows/缺失时是空串。
target_link_libraries(player_core ${FFMPEG_LIBRARIES} ${OPENGL_LIBRARIES} ${MNP_PLATFORM_LIBS} ${MNP_PULSE_LINK})
# demuxer TCP 预探测（Windows Winsock）
# D3D11 interop：CopySubresourceRegion/keyed mutex（d3d11.dll 导入库）
# CreateDXGIFactory1 是**真导入**（以前只走 FFmpeg 给的接口指针，
# 靠 vtable 调用 ⇒ 不需要 dxgi 库；枚举适配器必须自己造 factory）
if(WIN32)
    target_link_libraries(player_core ws2_32 d3d11 dxgi d3dcompiler dwmapi)   # d3dcompiler：运行期编译 HLSL；dwmapi：取合成栅格周期
endif()

# =====================================================================
# libmnp：单一 SDK 库（播放内核 + 渲染 + 控制 + 媒体列表）
# 与 mnp_render/mnp_media 同一套源码与 C ABI，额外把媒体层编进来，第三方
# 只需一个库。Windows 产物 libmnp-1.dll（mpv 的 libmpv-2.dll 命名风格）；
# -DMNP_STATIC_LIB=ON 时静态链接 FFmpeg，成为单文件库（imports 只有系统 DLL）。
# 现有 mnp_render.dll / mnp_media.dll 保持不动（Qt 前端与原生 exe 不受影响）。
# =====================================================================
add_library(libmnp SHARED
    $<TARGET_OBJECTS:mnp_render_core>
    $<TARGET_OBJECTS:mnp_control_core>
    $<TARGET_OBJECTS:mnp_media_core>
    ../control/mnp_sdk_stamp.cpp   # SDK 构建标识（只进 libmnp）
)
target_include_directories(libmnp PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/../../include
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${OPENGL_INCLUDE_DIR}
)
if(WIN32)
    target_sources(libmnp PRIVATE ../control/libmnp.def)
    set_target_properties(libmnp PROPERTIES OUTPUT_NAME "libmnp-1")
else()
    set_target_properties(libmnp PROPERTIES
        OUTPUT_NAME mnp VERSION 1.0.0 SOVERSION 1)
endif()
set_target_properties(libmnp PROPERTIES POSITION_INDEPENDENT_CODE ON)

if(MNP_STATIC_LIB AND MNP_STATIC_FFMPEG_LIBS)
    message(STATUS "libmnp: static FFmpeg enabled -> single-file library")
endif()
target_link_libraries(libmnp PRIVATE
    player_core ${FFMPEG_LIBRARIES} ${SDL2_LIBRARIES} ${OPENGL_LIBRARIES}
    ${MNP_VULKAN_LIB} ${MNP_PLATFORM_LIBS})

# ---------------------------------------------------------------------
# SDK 打包：cmake --build <dir> --target sdk --config Release
# 产物目录 <build>/sdk/libmnp-1/：库（+ Windows 导入库）+ 公开头文件（+ 非静态时的 FFmpeg DLL）
# OSD 图标字体已在构建期编进二进制，不再随 SDK 分发 fonts/。
# ---------------------------------------------------------------------
set(MNP_SDK_DIR "${CMAKE_BINARY_DIR}/sdk/libmnp-1")
# Windows 的 C/C++ 调用方需要导入库才能链 libmnp-1.dll（ctypes/LoadLibrary 不需要）。
set(MNP_SDK_IMPORT_LIB "")
if(WIN32)
    set(MNP_SDK_IMPORT_LIB COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "$<TARGET_LINKER_FILE:libmnp>" "${MNP_SDK_DIR}/")
endif()
if(WIN32 AND NOT MNP_STATIC_LIB)
    # 非静态构建：SDK 目录必须带 FFmpeg DLL，否则 libmnp-1.dll 加载失败。
    add_custom_target(sdk DEPENDS libmnp
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${MNP_SDK_DIR}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${MNP_SDK_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libmnp>" "${MNP_SDK_DIR}/"
        ${MNP_SDK_IMPORT_LIB}
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${FFMPEG_ROOT}/bin" "${MNP_SDK_DIR}/"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/mnp" "${MNP_SDK_DIR}/include/mnp"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/control" "${MNP_SDK_DIR}/include/control"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/media" "${MNP_SDK_DIR}/include/media"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/plugin" "${MNP_SDK_DIR}/include/plugin"
        COMMENT "package libmnp SDK (shared FFmpeg) -> ${MNP_SDK_DIR}")
else()
    # Linux 需要 libmnp.so / libmnp.so.1 两个软链供 -lmnp 使用
    set(MNP_SDK_LINUX_LINKS "")
    if(NOT WIN32)
        set(MNP_SDK_LINUX_LINKS
            COMMAND ${CMAKE_COMMAND} -E create_symlink libmnp.so.1.0.0 "${MNP_SDK_DIR}/libmnp.so.1"
            COMMAND ${CMAKE_COMMAND} -E create_symlink libmnp.so.1.0.0 "${MNP_SDK_DIR}/libmnp.so")
    endif()
    add_custom_target(sdk DEPENDS libmnp
        COMMAND ${CMAKE_COMMAND} -E remove_directory "${MNP_SDK_DIR}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${MNP_SDK_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:libmnp>" "${MNP_SDK_DIR}/"
        ${MNP_SDK_IMPORT_LIB}
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/mnp" "${MNP_SDK_DIR}/include/mnp"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/control" "${MNP_SDK_DIR}/include/control"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/media" "${MNP_SDK_DIR}/include/media"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
                "${CMAKE_SOURCE_DIR}/include/plugin" "${MNP_SDK_DIR}/include/plugin"
        ${MNP_SDK_LINUX_LINKS}
        COMMENT "package libmnp SDK (single-file) -> ${MNP_SDK_DIR}")
endif()
