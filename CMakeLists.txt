cmake_minimum_required(VERSION 3.15)

# Windows 默认零参数配置：本机已有 C:/vcpkg 时自动挂 toolchain 与 triplet，
# 这样 docs/BUILD.md 里“不带任何 -D”的 configure 也能找到 SDL2/libass 等依赖。
# 显式传 -DCMAKE_TOOLCHAIN_FILE=... 时以用户为准。
if(WIN32 AND NOT DEFINED CMAKE_TOOLCHAIN_FILE AND EXISTS "C:/vcpkg/scripts/buildsystems/vcpkg.cmake")
    set(CMAKE_TOOLCHAIN_FILE "C:/vcpkg/scripts/buildsystems/vcpkg.cmake" CACHE STRING "vcpkg toolchain")
    set(VCPKG_TARGET_TRIPLET "x64-windows-static-md" CACHE STRING "vcpkg triplet")
endif()

project(MyNextPlayer VERSION 1.0 LANGUAGES C CXX)

# 默认只构建可用程序（exe/dll/so + SDK）；测试目标需要显式打开。
option(MNP_BUILD_TESTS "构建单元/设备测试程序（发布构建建议 OFF）" OFF)

# MNP_STATIC_LIB 的默认值必须在 FFmpeg 依赖解析之前确定：
# Windows 默认 ON（单文件 exe，运行时不需要 FFmpeg DLL）；
# OFF 则 exe 约 6.8MB，但必须随包分发 avcodec/avformat/avutil/swscale/swresample
# 五个 DLL（合计约 146MB），缺一个启动即 0xc0000135。Linux 保持 OFF（行为不变）。
if(WIN32)
    set(_MNP_STATIC_LIB_DEFAULT ON)
else()
    set(_MNP_STATIC_LIB_DEFAULT OFF)
endif()
option(MNP_STATIC_LIB "libmnp 静态链接 FFmpeg（Windows 默认 ON，单文件 exe）" ${_MNP_STATIC_LIB_DEFAULT})

# 强制使用 C++17
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# FFmpeg 路径配置：优先使用项目内 THIRD_PARTY，否则自动下载或使用系统 FFmpeg
set(FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/third_party/ffmpeg")

if(WIN32)
    # ===================================================================
    # 
    # FFmpeg 用 BtbN 预编译包（win64-gpl-shared，含 include/ + lib/*.lib）。
    # 未从 vcpkg 从源码编译的原因：该包需要 msys2 工具链 + 从源码编译，
    # 本机网络不稳定会反复失败；预编译包一次到位且与 vcpkg 版本对齐（9.0）。
    # 获取方式：scripts/setup_windows_deps.sh
    # 注意：shared 构建 → 运行时需把 bin/*.dll 放到 exe 同目录（见该脚本）。
    # ===================================================================
    set(FFMPEG_ROOT "${CMAKE_SOURCE_DIR}/third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0")
endif()

# 静态模式（Windows 默认）不使用 third_party/ffmpeg-win 的 shared 包，
# FFmpeg 的 include/lib 全部由下面的静态块从 MNP_STATIC_FFMPEG_ROOT 解析；
# 非静态模式仍按原来的 bundled / 系统 pkg-config 顺序查找。
if(WIN32 AND MNP_STATIC_LIB)
    message(STATUS "FFmpeg: static mode (MNP_STATIC_LIB=ON), skip bundled shared package")
elseif(EXISTS "${FFMPEG_ROOT}/include" AND EXISTS "${FFMPEG_ROOT}/lib")
    # 使用项目内的 FFmpeg
    message(STATUS "Using bundled FFmpeg from: ${FFMPEG_ROOT}")
    
    # 设置 include 路径
    set(FFMPEG_INCLUDE_DIRS "${FFMPEG_ROOT}/include")
    
    # 设置库路径
    set(FFMPEG_LIBRARY_DIRS "${FFMPEG_ROOT}/lib")
    
    # 查找 FFmpeg 库
    find_library(AVCODEC_LIB avcodec PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH)
    find_library(AVFORMAT_LIB avformat PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH)
    find_library(AVUTIL_LIB avutil PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH)
    find_library(SWSCALE_LIB swscale PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH)
    find_library(SWRESAMPLE_LIB swresample PATHS ${FFMPEG_LIBRARY_DIRS} NO_DEFAULT_PATH)
    
    set(FFMPEG_LIBRARIES ${AVCODEC_LIB} ${AVFORMAT_LIB} ${AVUTIL_LIB} ${SWSCALE_LIB} ${SWRESAMPLE_LIB})
    
    if(NOT AVCODEC_LIB OR NOT AVFORMAT_LIB OR NOT AVUTIL_LIB)
        message(FATAL_ERROR "FFmpeg libraries not found in ${FFMPEG_LIBRARY_DIRS}. Please ensure libavcodec, libavformat, and libavutil are present.")
    endif()
else()
    # 尝试使用系统 FFmpeg
    message(STATUS "Bundled FFmpeg not found, checking system FFmpeg...")
    
    find_package(PkgConfig QUIET)
    if(PKG_CONFIG_FOUND)
        pkg_check_modules(FFMPEG QUIET libavcodec libavformat libavutil libswscale libswresample)
    endif()
    
    if(FFMPEG_FOUND)
        message(STATUS "Using system FFmpeg")
        set(FFMPEG_INCLUDE_DIRS ${FFMPEG_INCLUDE_DIRS})
        set(FFMPEG_LIBRARIES ${FFMPEG_LIBRARIES})
    else()
        message(WARNING "FFmpeg not found. Please either:")
        message(WARNING "  1. Copy FFmpeg to third_party/ffmpeg/include and lib")
        message(WARNING "  2. Install system FFmpeg: sudo apt-get install libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev")
        message(FATAL_ERROR "FFmpeg dependency not satisfied")
    endif()
endif()

# 查找其他系统依赖
find_package(SDL2 REQUIRED)
find_package(OpenGL REQUIRED)

# ===================================================================
# libmnp 单文件 SDK：静态链接 FFmpeg（仿 mpv 的静态构建）
#   - OFF（默认）：与产品一致，链接 third_party/ffmpeg-win 的共享库
#   - ON：libmnp-1.dll 静态链接 vcpkg x64-windows-static-md 的 FFmpeg，
#         imports 只剩系统 DLL，第三方只需拷一个文件
#   vcpkg 依赖安装：
#     vcpkg install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md"
# ===================================================================
# Windows 默认 ON：产物是单文件 exe，运行时不需要 FFmpeg DLL；
# OFF 则 exe 约 6.8MB，但必须随包分发 avcodec/avformat/avutil/swscale/swresample
# 五个 DLL（合计约 146MB），缺一个启动即 0xc0000135。Linux 保持 OFF（不动）。
# 具体默认值与静态库搜索逻辑见文件开头（option 与静态块）。
# ===================================================================
if(MNP_STATIC_LIB)
    if(WIN32)
        # 静态 FFmpeg 搜索顺序（“能下就不编”）：
        #   1) 显式 -DMNP_STATIC_FFMPEG_ROOT=...（用户指定优先）
        #   2) third_party/static-deps-win（scripts/fetch_static_deps_win.sh 解压的预编译包）
        #   3) 本次构建的 vcpkg manifest 安装树（<build>/vcpkg_installed/<triplet>）
        #   4) 构建机全局 vcpkg 安装树 C:/vcpkg/installed/<triplet>
        # 都找不到时由下面的 find_library 报错，错误信息里给出三种获取方式。
        if(NOT DEFINED MNP_STATIC_FFMPEG_ROOT)
            foreach(_mnp_candidate
                    "${CMAKE_SOURCE_DIR}/third_party/static-deps-win"
                    "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}"
                    "C:/vcpkg/installed/x64-windows-static-md")
                if(EXISTS "${_mnp_candidate}/lib/avcodec.lib")
                    set(MNP_STATIC_FFMPEG_ROOT "${_mnp_candidate}"
                        CACHE PATH "静态 FFmpeg 前缀（vcpkg triplet 布局）")
                    break()
                endif()
            endforeach()
        endif()
        set(MNP_STATIC_FFMPEG_INCLUDE_DIRS "${MNP_STATIC_FFMPEG_ROOT}/include")
        foreach(_av avcodec avformat avutil swscale swresample)
            find_library(MNP_STATIC_${_av}_LIB ${_av}
                PATHS "${MNP_STATIC_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH)
        endforeach()
        set(MNP_STATIC_FFMPEG_LIBS
            ${MNP_STATIC_avcodec_LIB} ${MNP_STATIC_avformat_LIB}
            ${MNP_STATIC_avutil_LIB} ${MNP_STATIC_swscale_LIB}
            ${MNP_STATIC_swresample_LIB})
        # 该 FFmpeg 用 --enable-openssl 构建：https/HLS 需要静态 OpenSSL
        find_library(MNP_STATIC_ssl_LIB ssl
            PATHS "${MNP_STATIC_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH)
        find_library(MNP_STATIC_crypto_LIB crypto
            PATHS "${MNP_STATIC_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH)
        if(MNP_STATIC_ssl_LIB AND MNP_STATIC_crypto_LIB)
            list(APPEND MNP_STATIC_FFMPEG_LIBS
                ${MNP_STATIC_ssl_LIB} ${MNP_STATIC_crypto_LIB})
        endif()
        if(NOT MNP_STATIC_avcodec_LIB OR NOT MNP_STATIC_avformat_LIB OR
           NOT MNP_STATIC_avutil_LIB)
            message(FATAL_ERROR
                "MNP_STATIC_LIB=ON（Windows 默认）但找不到静态 FFmpeg（${MNP_STATIC_FFMPEG_ROOT}/lib）。"
                "按耗时从短到长依次选一种：\n"
                "  1) 已有 vcpkg 安装：确认 C:/vcpkg/installed/x64-windows-static-md/lib/avcodec.lib 存在\n"
                "  2) 预编译包：bash scripts/fetch_static_deps_win.sh\n"
                "  3) 现编（较慢）：vcpkg install \"ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md\"\n"
                "若只需要共享 FFmpeg 的 6.8MB exe（需随包 5 个 DLL），可显式 -DMNP_STATIC_LIB=OFF。")
        endif()
        # FFmpeg dashdec 硬依赖 libxml2；必须用 imported target 把 iconv/zlib 等
        # 传递依赖一起带进链接行，不能只手抄 libxml2.lib 造成 LNK2019。
        list(APPEND CMAKE_PREFIX_PATH "${MNP_STATIC_FFMPEG_ROOT}")
        find_package(LibXml2 CONFIG REQUIRED)
        list(APPEND MNP_STATIC_FFMPEG_LIBS LibXml2::LibXml2)
        # 非 vcpkg wrapper 场景（预编译依赖包）补 libiconv 的 libcharset 传递库。
        find_library(MNP_STATIC_charset_LIB charset
            PATHS "${MNP_STATIC_FFMPEG_ROOT}/lib" NO_DEFAULT_PATH)
        if(MNP_STATIC_charset_LIB)
            list(APPEND MNP_STATIC_FFMPEG_LIBS ${MNP_STATIC_charset_LIB})
        endif()
        # FFmpeg 静态库的系统依赖（vcpkg Usage 所列 + Windows 网络/加密）
        set(MNP_STATIC_FFMPEG_SYS_LIBS
            bcrypt ws2_32 secur32 mfuuid strmiids ole32 user32 gdi32 shell32
            advapi32 crypt32)
        # 整棵构建树统一切到静态 FFmpeg：否则 player_core 会把共享
        # import lib 一起传给 libmnp，链接器混合解析后 DLL 仍依赖 avcodec-63.dll
        # （实测 24MB + avcodec-63.dll）。统一切换后 exe/测试也变成自带 FFmpeg。
        set(FFMPEG_INCLUDE_DIRS "${MNP_STATIC_FFMPEG_INCLUDE_DIRS}")
        set(FFMPEG_LIBRARIES ${MNP_STATIC_FFMPEG_LIBS} ${MNP_STATIC_FFMPEG_SYS_LIBS})
        # 构建期硬门禁：静态 avformat 必须真实含 ff_dash_demuxer（缺 xml2 时
        # vcpkg 会编过一个没有 DASH 的残功能 FFmpeg，配置阶段必须直接拦截）。
        include(CheckCSourceCompiles)
        unset(MNP_STATIC_FFMPEG_HAS_DASH_DEMUXER CACHE)
        set(CMAKE_REQUIRED_LIBRARIES ${FFMPEG_LIBRARIES})
        check_c_source_compiles(
            "extern int ff_dash_demuxer;\nint main(void){ return &ff_dash_demuxer ? 0 : 1; }\n"
            MNP_STATIC_FFMPEG_HAS_DASH_DEMUXER)
        unset(CMAKE_REQUIRED_LIBRARIES)
        if(NOT MNP_STATIC_FFMPEG_HAS_DASH_DEMUXER)
            message(FATAL_ERROR
                "静态 FFmpeg 的 avformat 不含 ff_dash_demuxer（DASH 解复用器未编入）："
                "vcpkg 安装 ffmpeg 时必须启用 xml2 feature（libxml2），"
                "例如 ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]"
                "；当前静态根：${MNP_STATIC_FFMPEG_ROOT}。")
        endif()
        message(STATUS "MNP_STATIC_LIB: FFmpeg switched to static ${MNP_STATIC_FFMPEG_ROOT}")
    else()
        message(STATUS "MNP_STATIC_LIB ignored on non-Windows (system FFmpeg is used)")
    endif()
endif()

# FFmpeg 5.1+ 是 AudioDecoder 的硬门槛；只找到库但版本过低时在 configure 阶段失败。
find_file(MNP_FFMPEG_VERSION_HEADER_FILE NAMES libavcodec/version.h
          HINTS ${FFMPEG_INCLUDE_DIRS})
if(NOT MNP_FFMPEG_VERSION_HEADER_FILE)
    message(FATAL_ERROR "FFmpeg version header not found; cannot verify FFmpeg >= 5.1")
endif()
get_filename_component(_mnp_ffmpeg_header_dir "${MNP_FFMPEG_VERSION_HEADER_FILE}" DIRECTORY)
set(_mnp_ffmpeg_version_lines "")
if(EXISTS "${_mnp_ffmpeg_header_dir}/version_major.h")
    file(STRINGS "${_mnp_ffmpeg_header_dir}/version_major.h" _mnp_ffmpeg_major_lines
         REGEX "^#define LIBAVCODEC_VERSION_MAJOR[ \t]+[0-9]+$")
    list(APPEND _mnp_ffmpeg_version_lines ${_mnp_ffmpeg_major_lines})
endif()
file(STRINGS "${MNP_FFMPEG_VERSION_HEADER_FILE}" _mnp_ffmpeg_minor_lines
     REGEX "^#define LIBAVCODEC_VERSION_(MAJOR|MINOR|MICRO)[ \t]+[0-9]+$")
list(APPEND _mnp_ffmpeg_version_lines ${_mnp_ffmpeg_minor_lines})
foreach(_part MAJOR MINOR MICRO)
    string(REGEX MATCH "LIBAVCODEC_VERSION_${_part}[ \t]+([0-9]+)" _mnp_ffmpeg_match
           "${_mnp_ffmpeg_version_lines}")
    if(NOT _mnp_ffmpeg_match)
        message(FATAL_ERROR "Cannot parse FFmpeg LIBAVCODEC_VERSION_${_part}")
    endif()
    set(_mnp_ffmpeg_${_part} "${CMAKE_MATCH_1}")
endforeach()
if("${_mnp_ffmpeg_MAJOR}.${_mnp_ffmpeg_MINOR}" VERSION_LESS "5.1")
    message(FATAL_ERROR "FFmpeg >= 5.1 is required (found ${_mnp_ffmpeg_MAJOR}.${_mnp_ffmpeg_MINOR}.${_mnp_ffmpeg_MICRO})")
endif()
message(STATUS "FFmpeg version: ${_mnp_ffmpeg_MAJOR}.${_mnp_ffmpeg_MINOR}.${_mnp_ffmpeg_MICRO}")

# ===================================================================
# 平台相关系统库
#   - pthread / dl：MSVC 无独立库——线程用 std::thread，
#     动态加载用 LoadLibrary/GetProcAddress（见 cuda_gfx / vk_video_probe）
#   - m（math）：MSVC 数学函数在 CRT 内，无需单独链接
#   - vulkan：本项目**运行时** dlopen/LoadLibrary 加载，编译期不链接，
#     只需 vulkan/vulkan.h 头文件（由 vcpkg vulkan-headers 提供）
# Linux 侧行为保持不变（pthread / dl / m / vulkan），不影响 CI。
# ===================================================================
if(WIN32)
    # NOMINMAX / WIN32_LEAN_AND_MEAN 必须在任何源文件 include
    # <windows.h> 之前生效：windows.h 的 min/max 宏会污染 <chrono>、
    # <algorithm> 等标准库头（表现为 __msvc_chrono.hpp 报
    # "error C2226: 语法错误: 意外的 _Clock::rep 类型"）。
    # /utf-8：源文件为 UTF-8，避免 MSVC 按本机代码页(936) 解析导致
    #         中文注释/字符串变乱码（warning C4819）。
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN)
    add_compile_options(/utf-8)
    # 跨平台时间 API 兼容层（MSVC 无 clock_gettime/localtime_r）。
    # 用 /FI 强制包含，避免逐个源文件改 include。
    add_compile_options(/FI"${CMAKE_SOURCE_DIR}/include/common/mnp_time.h")
    # wglext.h：WGL 3.x 扩展声明（Windows SDK 只带 gl.h，不带 wglext.h），
    # 来自 Khronos OpenGL-Registry。代码里写的是 #include <GL/wglext.h>，
    # 故 include 根要指向 third_party/（其下有 GL/wglext.h）。
    include_directories("${CMAKE_SOURCE_DIR}/third_party")

    # WASAPI 音频后端需要 COM（CoInitializeEx /
    # CoCreateInstance / CoTaskMemFree）
    set(MNP_PLATFORM_LIBS ole32 dbghelp) # MiniDumpWriteDump
    # vk_renderer.c 是**直接调用** Vulkan API（非 dlopen），故必须链接
    # vulkan-1.lib（vcpkg vulkan-loader 提供）。仅 vk_video_probe 走 dlopen。
    set(MNP_VULKAN_LIB   vulkan-1)
    # vcpkg 静态库的传递依赖（freetype 的 gzip/bzip2/PNG/WOFF2 支持、
    # fontconfig 的 XML 解析）。这六个库是**间接依赖**：我们的代码不直接
    # 调用它们，但静态链 freetype/fontconfig 时符号要在这里解析。
    #
    # 必须按「真实文件名」解析后链接，不能写裸库名：裸名要求库文件恰好
    # 叫这个名字，而 vcpkg 的产物名随版本/基线变化——zlib 1.4 在开发机上是
    # zs.lib，在干净的 CI runner 上就是别的名字，于是链接期报
    #   LNK1181: cannot open input file 'zs.lib'
    # （与 292 行 pulse 裸名那次是同一个坑，只是藏得更深：本机有文件，
    #  云端没有，本地永远复现不出来）。
    # 这里在 vcpkg 库目录里按候选名解析，找不到就在 Configure 阶段报错——
    # 问题提前到能看懂的地方，而不是留给链接器猜。
    if(VCPKG_INSTALLED_DIR AND VCPKG_TARGET_TRIPLET)
        set(_mnp_vcpkg_libdir "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib")
    else()
        set(_mnp_vcpkg_libdir "")
    endif()
    # zlib：产物名随 vcpkg 版本在 zs.lib / zlib.lib 之间变化，两种都认
    find_library(MNP_LIB_ZLIB      NAMES zlib zs      PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)
    find_library(MNP_LIB_BZ2       NAMES bz2          PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)
    find_library(MNP_LIB_PNG       NAMES libpng16 png16 PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)
    find_library(MNP_LIB_BROTLIDEC NAMES brotlidec    PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)
    find_library(MNP_LIB_BROTLICOMMON NAMES brotlicommon PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)
    # expat：vcpkg 静态多线程运行库版本叫 libexpatMD，普通版本叫 expat
    find_library(MNP_LIB_EXPAT     NAMES expat libexpatMD expatMD libexpat
                                   PATHS "${_mnp_vcpkg_libdir}" NO_DEFAULT_PATH)

    set(MNP_EXTRA_SYS_LIBS
        ${MNP_LIB_EXPAT}
        ${MNP_LIB_ZLIB}
        ${MNP_LIB_BZ2}
        ${MNP_LIB_PNG}
        ${MNP_LIB_BROTLIDEC}
        ${MNP_LIB_BROTLICOMMON})

    foreach(_mnp_libvar
            MNP_LIB_EXPAT MNP_LIB_ZLIB MNP_LIB_BZ2
            MNP_LIB_PNG MNP_LIB_BROTLIDEC MNP_LIB_BROTLICOMMON)
        if(NOT ${_mnp_libvar})
            message(FATAL_ERROR
                "${_mnp_libvar} 未找到：vcpkg 库目录为 '${_mnp_vcpkg_libdir}'。\n"
                "freetype/fontconfig 的静态依赖（expat / zlib / bz2 / libpng / brotli）\n"
                "必须能在该目录解析到。请确认 vcpkg 已安装 "
                "freetype[brotli,bzip2,core,png,zlib] 与 fontconfig，"
                "或检查 VCPKG_INSTALLED_DIR / VCPKG_TARGET_TRIPLET 是否正确。")
        endif()
    endforeach()
else()
    set(MNP_PLATFORM_LIBS pthread dl m)
    set(MNP_VULKAN_LIB   vulkan)
    set(MNP_EXTRA_SYS_LIBS expat z bz2 png16 brotlidec brotlicommon)
endif()

# 静态编译第三方库（libass 及其依赖）
include(${CMAKE_SOURCE_DIR}/third_party_libs.cmake)

include_directories(include src ${FFMPEG_INCLUDE_DIRS} ${SDL2_INCLUDE_DIRS}
    ${LIBASS_INCLUDE_DIR}
    ${FREETYPE_INCLUDE_DIR}
    ${FRIBIDI_INCLUDE_DIR}
    ${HARFBUZZ_INCLUDE_DIR}
    ${FONTCONFIG_INCLUDE_DIR}
)

# vcpkg 的 include/lib 路径。
# 项目用 ${SDL2_LIBRARIES} 等变量而非 target（SDL2::SDL2），
# 因此需显式补 vcpkg 的安装前缀，否则 SDL2/SDL.h 等头文件找不到。
# 注意 VCPKG_INSTALLED_DIR 只到 installed/，真正的库在
# installed/<triplet>/ 下，故再拼一层 triplet。
if(WIN32 AND VCPKG_INSTALLED_DIR)
    include_directories("${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include")
    link_directories("${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/lib")
    message(STATUS "vcpkg prefix: ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
endif()
link_directories(${FFMPEG_LIBRARY_DIRS})

# libpulse 检测（Linux 原生音频后端）：
# 找到 → 全项目定义 MNP_HAVE_PULSE 并链接 libpulse（目录级 link_libraries
# 自动传播到所有 target，含直接编译 AudioOutput.cpp 的单测目标——
# 静态库 player_core 内的 pa_simple 符号引用需要显式链接才能解析）；
# 找不到（极简 CI 镜像）→ 不定义宏，自动回退 SdlAudioBackend，构建不受影响。
find_library(PULSE_LIB pulse)
find_library(PULSE_SIMPLE_LIB pulse-simple)
# pa_simple 的实现不在 libpulse.so，而在单独的
# libpulse-simple.so——只链 -lpulse 会 undefined reference（实测）。
# 故两者都要；缺任一即视为无 PulseAudio，回退 SdlAudioBackend。
if(NOT WIN32 AND PULSE_LIB AND PULSE_SIMPLE_LIB)
    add_definitions(-DMNP_HAVE_PULSE=1)
    link_libraries(${PULSE_LIB} ${PULSE_SIMPLE_LIB})
    # 统一出口：所有需要 pulse 的 target 一律用 ${MNP_PULSE_LINK}，
    # 不要再写裸库名——裸 `pulse pulse-simple` 在 Windows 上会生成
    # pulse.lib/pulse-simple.lib 并进链接 → LNK1181（本条即为此而改）。
    set(MNP_PULSE_LINK "${PULSE_LIB};${PULSE_SIMPLE_LIB}")
    message(STATUS "PulseAudio backend: enabled (${PULSE_LIB};${PULSE_SIMPLE_LIB})")
else()
    set(MNP_PULSE_LINK "")
    message(STATUS "PulseAudio backend: disabled (WIN32=${WIN32} pulse=${PULSE_LIB} pulse-simple=${PULSE_SIMPLE_LIB})")
endif()

# 核心逻辑库
add_subdirectory(src/core)

# 主程序入口（两个 target 共用同一份源列表：以后加文件只改这里）
# Windows 同源链接两次：
#   jishi_player.exe —— GUI 子系统，双击/拖文件无黑窗
#   jishi_player.com —— 控制台子系统，命令行敲 jishi_player 由 PATHEXT 命中
# 必须独立链接第二个 target；复制改名只能改文件名，PE 头里的子系统标志仍是 GUI。
set(MNP_PLAYER_SOURCES
    src/main.cpp
    src/subtitle/osd_manager.cpp
    # 媒体层直接编进 exe：播放器交付物不再依赖 mnp_media.dll
    src/media/mnp_media.cpp
)
add_executable(jishi_player ${MNP_PLAYER_SOURCES})

set(MNP_PLAYER_TARGETS jishi_player)
if(WIN32)
    add_executable(jishi_player_console ${MNP_PLAYER_SOURCES})
    set_target_properties(jishi_player_console PROPERTIES
        OUTPUT_NAME "jishi_player"
        SUFFIX ".com"
        WIN32_EXECUTABLE FALSE)
    # 两个 target 的 TargetName 都是 jishi_player（.com 只是后缀不同），默认会写
    # 同一个 jishi_player.pdb；-j 并行链接时互相覆盖 → LNK1201。给控制台目标
    # 独立的 PDB 名，消除并行构建的写竞争。
    set_target_properties(jishi_player_console PROPERTIES
        PDB_NAME "jishi_player_console"
        COMPILE_PDB_NAME "jishi_player_console")
    set_target_properties(jishi_player PROPERTIES WIN32_EXECUTABLE TRUE)
    list(APPEND MNP_PLAYER_TARGETS jishi_player_console)

    # 应用图标：.rc 把 assets/icons 的 7 档 .ico 编进可执行文件。exe 与 .com
    # 都挂同一图标（dist/player 下两个文件并列，否则 .com 会顶着默认图标）。
    # RC 编译器只在 Windows 可用，故在此分支内启用，Linux 分支不受影响。
    enable_language(RC)
    foreach(_t jishi_player jishi_player_console)
        target_sources(${_t} PRIVATE
            "${CMAKE_SOURCE_DIR}/assets/icons/jishi_player.rc")
    endforeach()

    # 单文件 exe：vulkan-1.dll 无法静态链接（vcpkg 端口写死 dynamic，上游
    # Windows 分支固定 SHARED），所以把 loader 作为 RCDATA 编进 exe。
    # 启动早期由 src/platform/vk_loader_win32.cpp 释放到本进程专属临时目录后
    # LoadLibraryW；链接侧再补 /DELAYLOAD，释放失败时回退系统 loader。
    # DLL 路径取 vcpkg 安装树（同一变量也用于导入库），不硬编码绝对路径。
    find_file(MNP_VULKAN_DLL_PATH NAMES vulkan-1.dll
        PATHS "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin"
              "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/debug/bin"
        NO_DEFAULT_PATH)
    if(NOT MNP_VULKAN_DLL_PATH)
        message(FATAL_ERROR
            "找不到 vulkan-1.dll（vcpkg 的 vulkan-loader 未安装？路径："
            "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin）")
    endif()
    # rc.exe 会把字符串里的反斜杠当转义（\x64 会被吃掉），所以统一用正斜杠。
    file(TO_CMAKE_PATH "${MNP_VULKAN_DLL_PATH}" _mnp_vk_dll_native)
    set(_mnp_vk_rc "${CMAKE_BINARY_DIR}/generated/vulkan_dll.rc")
    file(WRITE "${_mnp_vk_rc}"
        "// 由 CMake 生成：把 vulkan-1.dll 作为 RCDATA 编进 exe。\n"
        "// 资源 ID 必须与 src/platform/vk_loader_win32.cpp 的 kIdrVulkanDll 一致。\n"
        "1001 RCDATA \"${_mnp_vk_dll_native}\"\n")
    foreach(_t ${MNP_PLAYER_TARGETS})
        target_sources(${_t} PRIVATE "${_mnp_vk_rc}")
        target_link_options(${_t} PRIVATE "/DELAYLOAD:vulkan-1.dll")
        target_link_libraries(${_t} delayimp)
    endforeach()
endif()

# 构建标识（运行时验证跑的是哪份二进制；configure 时取
# HEAD 哈希，不运行时调 git）：main() 启动打印 head + 编译时刻。
# Windows 构建机可能没有 git 命令 → 直接解析 .git/HEAD（ref 文件或裸哈希）。
set(_mnp_build_head "unknown")
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD")
    file(READ "${CMAKE_CURRENT_SOURCE_DIR}/.git/HEAD" _mnp_git_head)
    string(STRIP "${_mnp_git_head}" _mnp_git_head)
    if(_mnp_git_head MATCHES "^ref:[ \t]*refs/[^ \t]+[ \t]*$")
        string(REGEX REPLACE "^ref:[ \t]*" "" _mnp_ref_path "${_mnp_git_head}")
        if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/.git/${_mnp_ref_path}")
            set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
                "${CMAKE_CURRENT_SOURCE_DIR}/.git/${_mnp_ref_path}")
            file(READ "${CMAKE_CURRENT_SOURCE_DIR}/.git/${_mnp_ref_path}" _mnp_head_raw)
            string(STRIP "${_mnp_head_raw}" _mnp_head_raw)
            string(SUBSTRING "${_mnp_head_raw}" 0 7 _mnp_build_head)
        endif()
    elseif(_mnp_git_head MATCHES "^[0-9a-fA-F]+$")
        # 分离头指针（CI 里常见：clone 后 checkout 某 commit）时 HEAD 直接是裸哈希。
        # CMake 正则不支持 {7,40} 这类限定重复，故只判“全十六进制”，长度由 SUBSTRING 自然截断。
        string(SUBSTRING "${_mnp_git_head}" 0 7 _mnp_build_head)
    endif()
endif()
foreach(_t ${MNP_PLAYER_TARGETS})
    target_compile_definitions(${_t} PRIVATE
        MNP_BUILD_HEAD="${_mnp_build_head}")
endforeach()
# player_core（含 IPC diag 报告）与独立的 mnp_control 共享库也注入构建标识；
# 不把 diag_ring.cpp 拖进 mnp_control，保持控制库无播放器内核依赖。
target_compile_definitions(player_core PRIVATE MNP_BUILD_HEAD="${_mnp_build_head}")
target_compile_definitions(mnp_control PRIVATE MNP_BUILD_HEAD="${_mnp_build_head}")
# SDK 库也带构建标识：宿主 strings 查 "head=<hash>" 就能确认加载的是哪份
# libmnp（SDK 交付物跨机分发，光看 player 的启动行不够）。
target_compile_definitions(libmnp PRIVATE
    MNP_BUILD_HEAD="${_mnp_build_head}")

# OSD 图标字体在构建期编进二进制（src/core/CMakeLists.txt 生成字节数组），
# 产物不再需要 fonts/ 目录，也没有任何"复制 ttf 到输出目录"的步骤。

# 【媒体层】独立进程：127.0.0.1 行协议，任意语言前端（脚本/C#/Qt）
# 无需加载共享库即可管理列表；列表持久化由 --state 文件承担。
add_executable(mnp_media_service src/media/media_service.cpp)
target_link_libraries(mnp_media_service mnp_media)
if(WIN32)
    target_link_libraries(mnp_media_service ws2_32)
endif()
if(TARGET mnp_media)
    add_custom_command(TARGET mnp_media_service POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:mnp_media>" "$<TARGET_FILE_DIR:mnp_media_service>"
        COMMENT "copy mnp_media runtime next to mnp_media_service")
endif()
foreach(_t ${MNP_PLAYER_TARGETS})
target_link_libraries(${_t}
    player_core
    # libpulse 必须紧跟 player_core（链接器从左到右
    # 解析符号，player_core.a 内 PulseAudioBackend.o 的 pa_simple 引用要靠
    # 其后的 -lpulse 解析；放列表末尾会被 CMake 重排到 player_core 之前
    # 而失效——实测 undefined reference）。未找到时 MNP_PULSE_LINK 为空串，
    # 不会污染链接（见上方 find_library 处的 LNK1181 说明）
    ${MNP_PULSE_LINK}
    ${SDL2_LIBRARIES}
    ${OPENGL_LIBRARIES}
    ${FFMPEG_LIBRARIES}
    # Vulkan（见上方 MNP_VULKAN_LIB 说明）
    ${MNP_VULKAN_LIB}
    # 必须静态链接的核心库
    ${LIBASS_LIBRARY}
    ${FONTCONFIG_LIBRARY}
    ${HARFBUZZ_LIBRARY}
    ${FRIBIDI_LIBRARY}
    ${FREETYPE_LIBRARY}
    # 系统动态库（允许）
    ${MNP_EXTRA_SYS_LIBS}
    ${MNP_PLATFORM_LIBS}
)
endforeach()

# 停摆 minidump 里只有 RVA：Release 也产 PDB（函数名/行号），
# 否则 bench/minidump_stack.py 拿到的现场不可读。/Zi 只加在产品目标与
# player_core 上（看门狗与渲染循环都在 player_core），测试目标不带。
# /DEBUG 会把链接器默认从 /OPT:REF,ICF 翻成 NOREF,NOICF，
# 静态 FFmpeg 的未引用 COMDAT 全被保留（36.4MB -> 29.5MB 实测）。显式写回，
# PDB 与 minidump 符号化不受影响（/OPT:REF 只丢不可达函数）。
if(MSVC)
    target_compile_options(player_core PRIVATE /Zi)
    foreach(_t ${MNP_PLAYER_TARGETS})
        target_compile_options(${_t} PRIVATE /Zi)
        target_link_options(${_t} PRIVATE /DEBUG /OPT:REF /OPT:ICF)
    endforeach()
    # 【本地构建修复】MSBuild 文件跟踪（Tracker）开启时，jishi_player 的 link.exe /DEBUG
    # 在本机会在写出 exe/pdb 后继续单核空转永不退出（MSBuild 报 MSB6006 code -1）；
    # 手动执行同一响应文件 11s 成功，加 /p:TrackFileAccess=false 也成功。
    # 只在 jishi_player 的 Link 目标执行前关闭跟踪：编译、自定义规则和增量构建的
    # 文件跟踪保持不变，同时保留 Release PDB（minidump 符号化需要）。
    if(CMAKE_GENERATOR MATCHES "Visual Studio")
        # 仅在内容变化时写文件（避免每次 configure 更新 mtime 触发 MSBuild 全量重编）；
        # 已存在且不是本脚本生成的文件保留不动并提示。
        set(_mnp_dbt_path "${CMAKE_BINARY_DIR}/Directory.Build.targets")
        set(_mnp_dbt_content [=[<Project>
  <Target Name="MnpDisableLinkTracking" BeforeTargets="Link" Condition="'$(MSBuildProjectName)' == 'jishi_player' Or '$(MSBuildProjectName)' == 'jishi_player_console'">
    <PropertyGroup>
      <TrackFileAccess>false</TrackFileAccess>
    </PropertyGroup>
  </Target>
</Project>
]=])
        set(_mnp_dbt_write TRUE)
        if(EXISTS "${_mnp_dbt_path}")
            file(READ "${_mnp_dbt_path}" _mnp_dbt_old)
            if(NOT _mnp_dbt_old MATCHES "MnpDisableLinkTracking")
                set(_mnp_dbt_write FALSE)
                message(WARNING "保留已有非本工程生成的 ${_mnp_dbt_path}（未覆盖）")
            elseif(_mnp_dbt_old STREQUAL _mnp_dbt_content)
                set(_mnp_dbt_write FALSE)
            endif()
        endif()
        if(_mnp_dbt_write)
            file(WRITE "${_mnp_dbt_path}" "${_mnp_dbt_content}")
        endif()
        unset(_mnp_dbt_path)
        unset(_mnp_dbt_content)
        unset(_mnp_dbt_old)
        unset(_mnp_dbt_write)
    endif()
endif()

# 【Windows 测试目标纳入构建纪律】测试层专属的 MSVC 补丁，一处定义三处用
# （mnp_add_test 走它，手写 add_executable 的老目标也得走它——否则同类补丁
#   会因目标创建方式不同而漏挂，test_osd_font 第一次就栽在这上面）：
#   /FI 强制包含 include/common/mnp_posix_compat.h
#     （setenv/unsetenv/access+R_OK/unlink/realpath/PATH_MAX/_USE_MATH_DEFINES），
#     沿用 mnp_time.h 的既有机制，不在 11 个测试文件里各写一套平台分叉；
#     只挂测试目标，产品二进制一个都不碰。
#   SDL_MAIN_HANDLED：vcpkg 的 SDL2 配置把 manual-link/SDL2main.lib 排进链接行，
#     那个 obj 提供 main 并引用 SDL_main；测试自带 int main()，按此宏关掉 SDL
#     的 main 改写机制即可两清（jishi_player.exe 走 SDL_main 正规路径，不受影响）
function(mnp_apply_win_test_compat name)
    if(WIN32)
        target_compile_options(${name} PRIVATE
            /FI"${CMAKE_SOURCE_DIR}/include/common/mnp_posix_compat.h")
        target_compile_definitions(${name} PRIVATE SDL_MAIN_HANDLED)
    endif()
endfunction()

if(MNP_BUILD_TESTS)

# 音频模块独立测试程序
add_executable(test_audio tests/test_audio.cpp)
target_link_libraries(test_audio ${SDL2_LIBRARIES} ${FFMPEG_LIBRARIES})

# OSD 字体回归测试（中文渲染有效性：libass + fontconfig 静态链，不依赖
# player_core。历史上该目标曾在"代码覆盖"事件中从 CMakeLists 丢失，本地
# 靠 build/ 陈旧二进制侥幸工作、全新 configure（CI）必然缺失——
# auto_verify / verify_p1.4 / ci_gate 均引用，2026-10-16 补回）
add_executable(test_osd_font tests/test_osd_font.cpp)
mnp_apply_win_test_compat(test_osd_font)
target_link_libraries(test_osd_font
    ${LIBASS_LIBRARY}
    ${FONTCONFIG_LIBRARY}
    ${HARFBUZZ_LIBRARY}
    ${FRIBIDI_LIBRARY}
    ${FREETYPE_LIBRARY}
    ${MNP_EXTRA_SYS_LIBS}
    ${MNP_PLATFORM_LIBS}
)

# Vulkan Video 能力探测（独立可执行文件，CI/排障用）
add_executable(test_vkprobe tests/test_vkprobe.cpp src/core/decoder/vk_video_probe.cpp)
target_include_directories(test_vkprobe PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
target_link_libraries(test_vkprobe ${CMAKE_DL_LIBS})

# libass OSD 文本渲染最小复现（Windows/MSVC 专用）
# 用途：用 7 个用法变体矩阵定位"ass_render_frame 返回空 image 链表"的根因，
#       区分 libass 构建问题与项目用法问题。Linux 下 libass OSD 本就正常，
#       故仅注册到 Windows 构建，避免给 Linux CI 增加无意义用例。
if(WIN32)
    add_executable(test_libass_min tests/test_libass_min.cpp)
    target_include_directories(test_libass_min PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(test_libass_min
        ${LIBASS_LIBRARY} ${FREETYPE_LIBRARY} ${FRIBIDI_LIBRARY}
        ${HARFBUZZ_LIBRARY} ${FONTCONFIG_LIBRARY}
        ${MNP_EXTRA_SYS_LIBS} ${MNP_PLATFORM_LIBS})
    enable_testing()
    add_test(NAME test_libass_min COMMAND test_libass_min)
endif()

# HANG-LIBASS：真机 libass 位图 golden（结构性断言 + 可选 pxdiff 基准比色）。
# 基准图 bench/libass_golden.baseline.ppm 机器本地生成；基准缺失时只跑结构断言。
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/tests/test_libass_golden.cpp")
    add_executable(test_libass_golden tests/test_libass_golden.cpp)
    target_include_directories(test_libass_golden PRIVATE
        ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/include)
    target_link_libraries(test_libass_golden
        ${LIBASS_LIBRARY} ${FREETYPE_LIBRARY} ${FRIBIDI_LIBRARY}
        ${HARFBUZZ_LIBRARY} ${FONTCONFIG_LIBRARY}
        ${MNP_EXTRA_SYS_LIBS} ${MNP_PLATFORM_LIBS})
    enable_testing()
    add_test(NAME test_libass_golden COMMAND test_libass_golden)
endif()

# 字幕功能测试程序（已移除，使用 libass）
# add_executable(test_subtitle tests/test_subtitle.cpp)
# target_link_libraries(test_subtitle player_core ${SDL2_LIBRARIES} ${OPENGL_LIBRARIES} ${FFMPEG_LIBRARIES} ${SDL2_TTFLIBRARIES})

# =========================================================================
# 单元测试统一纳管（2026-10-17 工程地基）
#
# 背景：修过 test_osd_font 目标从 CMakeLists 丢失、CI 全新 configure
# 必挂的问题——当时其余 15 个测试仍靠 bench/verify_*.sh 现场 g++ 编译，
# 不受构建系统保护（源文件重命名/目标丢失都不会被 fresh configure 发现）。
# 此处把 tests/*.cpp 全部纳入 CMake + ctest：
#   LABELS logic  —— 纯逻辑单测，无窗口/音频设备要求（ctest -L logic）
#   LABELS device —— 需 SDL 视频/音频子系统与 DISPLAY
# 全新目录预检（防陈旧 build/ 掩盖）：bash bench/fresh_precheck.sh
# =========================================================================
enable_testing()

set(MNP_SUBTITLE_DEPS
    ${LIBASS_LIBRARY}
    ${FONTCONFIG_LIBRARY}
    ${HARFBUZZ_LIBRARY}
    ${FRIBIDI_LIBRARY}
    ${FREETYPE_LIBRARY}
    # 原先硬编码 Linux 库名 `expat z bz2 png16 brotlidec` → Windows 下
    # 链接器报 `LNK1181 无法打开输入文件 expat.lib`（vcpkg 的对应名是
    # libexpatMD/zs/bz2/libpng16/brotlidec/brotlicommon）。改用已在 WIN32/else
    # 两支分别定义好的 MNP_EXTRA_SYS_LIBS：Linux 侧取值与原来逐字相同（零变化），
    # Windows 侧拿到正确库名。
    ${MNP_EXTRA_SYS_LIBS}
)
set(MNP_TEST_DEPS
    ${FFMPEG_LIBRARIES} ${SDL2_LIBRARIES} ${OPENGL_LIBRARIES}
    ${MNP_VULKAN_LIB} ${MNP_PLATFORM_LIBS}
)

# 标准测试片源（seek/播放类单测用）：优先 bench 生成片，回退标准 4K 片源
set(MNP_TEST_MEDIA "" CACHE FILEPATH "单测用标准片源")
if(NOT MNP_TEST_MEDIA)
    # 兜底只认仓库内 bench 生成片；历史上曾硬编码 WSL 路径
    # `/mnt/d/迅雷下载/1.mkv`（Windows 构建机不可见，纯本机残留），已移除。
    set(_c "${CMAKE_SOURCE_DIR}/bench/media/bench_1080p_h264.mp4")
    if(EXISTS "${_c}")
        set(MNP_TEST_MEDIA "${_c}")
    endif()
endif()

function(mnp_test_env name value)
    get_test_property(${name} ENVIRONMENT _mnp_test_env)
    if(NOT _mnp_test_env)
        set(_mnp_test_env "")
    endif()
    list(APPEND _mnp_test_env "${value}")
    set_tests_properties(${name} PROPERTIES ENVIRONMENT "${_mnp_test_env}")
endfunction()

# mnp_add_test(<name> <mode> <sources...> [ARGS <arg>...])
#   mode=logic  只编译被测模块，不链引擎
#   mode=engine 链 player_core（demux/解码级，无窗口）
#   mode=device 链 player_core + osd_manager，需 DISPLAY/音频设备
# 注：参数直接写进 add_test 的 COMMAND（不用 ARGS 属性——实测 CMake 4.2 下
#     set_tests_properties(... ARGS ...) 会被 ctest 忽略，导致测试按无参运行）
function(mnp_add_test name mode)
    cmake_parse_arguments(MT "" "" "ARGS" ${ARGN})
    add_executable(${name} ${MT_UNPARSED_ARGUMENTS})
    target_include_directories(${name} PRIVATE
        ${CMAKE_SOURCE_DIR}/include ${CMAKE_SOURCE_DIR}/src)
    # 测试层 MSVC 补丁（机制说明见 mnp_apply_win_test_compat 定义处）
    mnp_apply_win_test_compat(${name})
    if(mode STREQUAL "device")
        target_sources(${name} PRIVATE ${CMAKE_SOURCE_DIR}/src/subtitle/osd_manager.cpp)
        # pulse + pulse-simple：player_core 静态库内的 pa_simple 符号需要显式链接
        target_link_libraries(${name} player_core ${MNP_TEST_DEPS} ${MNP_SUBTITLE_DEPS} ${MNP_PULSE_LINK})
        set(_label device)
        set(_timeout 300)
    elseif(mode STREQUAL "engine")
        target_link_libraries(${name} player_core ${MNP_TEST_DEPS} ${MNP_PULSE_LINK})
        set(_label logic)
        set(_timeout 180)
    else()
        target_link_libraries(${name} ${MNP_TEST_DEPS} ${MNP_PULSE_LINK})
        set(_label logic)
        set(_timeout 120)
    endif()
    add_test(NAME ${name} COMMAND ${name} ${MT_ARGS})
    # 工作目录统一为项目根：部分用例内部仍用相对片源路径（bench/media/...）
    # e2e 会切 2x/0.5x 验证功能；禁止测试进程落盘用户配置，
    # 否则 ~/.jishi_player.conf 的 speed 会被写成 2.0，下一次真实播放
    # 启动即 2x（直播流尤其会音画失步）。
    set_tests_properties(${name} PROPERTIES
        LABELS "${_label}" TIMEOUT ${_timeout}
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
    mnp_test_env(${name} "MNP_NO_CONFIG_SAVE=1")
endfunction()

# ── 纯逻辑单测（秒级，任何环境可跑） ──
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_decoder_pts.cpp")
    mnp_add_test(test_audio_decoder_pts logic tests/test_audio_decoder_pts.cpp
        src/core/audio/AudioDecoder.cpp src/core/audio/AudioFrameQueue.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_synchronizer.cpp")
    mnp_add_test(test_synchronizer logic tests/test_synchronizer.cpp
        src/core/synchronizer/synchronizer.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_demuxer_open_cancel.cpp")
    mnp_add_test(test_demuxer_open_cancel engine tests/test_demuxer_open_cancel.cpp)
    mnp_test_env(test_demuxer_open_cancel "SDL_AUDIODRIVER=dummy")
endif()
# Windows 静态 FFmpeg 必须带 DASH 解复用器：真实 Demuxer::open 冒烟（缺 xml2 时 open 失败）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dash_open_smoke.cpp")
    mnp_add_test(test_dash_open_smoke engine tests/test_dash_open_smoke.cpp)
    mnp_test_env(test_dash_open_smoke "SDL_AUDIODRIVER=dummy")
endif()
mnp_add_test(test_hls_abr   logic  tests/test_hls_abr.cpp
    src/pipeline/hls_abr.cpp src/core/config/config.cpp)
# 音画同步纯决策（sync_decision.h + FrameScheduler::classify 组合）
mnp_add_test(test_sync_decision logic tests/test_sync_decision.cpp
    src/pipeline/frame_scheduler.cpp)
mnp_add_test(test_dash_abr  logic  tests/test_dash_abr.cpp
    src/pipeline/dash_abr.cpp src/pipeline/hls_abr.cpp
    src/core/config/config.cpp)
mnp_add_test(test_plugin_bus logic tests/test_plugin_bus.cpp
    src/core/plugin/command_bus.cpp src/core/plugin/telemetry.cpp)
# 媒体层 C ABI 稳定性：纯 C 编译消费者（头文件/符号/错误码/回调）
mnp_add_test(test_media_abi logic tests/test_media_abi.c)
target_link_libraries(test_media_abi mnp_media)
mnp_test_env(test_media_abi "MNP_TEST_STATE_DIR=${CMAKE_BINARY_DIR}")
if(WIN32 AND TARGET mnp_media)
    add_custom_command(TARGET test_media_abi POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:mnp_media>" "$<TARGET_FILE_DIR:test_media_abi>"
        COMMENT "copy mnp_media runtime next to test_media_abi")
endif()
# 类型化门面 → CommandBus 映射、状态提供者/回退、事件、错误码
mnp_add_test(test_player_api logic tests/test_player_api.cpp
    src/control/mnp_player.cpp src/control/mnp_control.cpp
    src/core/plugin/command_bus.cpp)
# 控制层 OOM 兜底：导出函数吞 bad_alloc、保守返回
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_control_oom.cpp")
    mnp_add_test(test_control_oom logic tests/test_control_oom.cpp
        src/control/mnp_player.cpp src/control/mnp_control.cpp
        src/core/plugin/command_bus.cpp)
endif()
mnp_add_test(test_ipc logic tests/test_ipc.cpp
    src/control/mnp_ipc.cpp src/control/mnp_player.cpp
    src/control/mnp_control.cpp src/core/plugin/command_bus.cpp)
if(WIN32)
    target_link_libraries(test_ipc ws2_32)
endif()
# JSON IPC 解析/序列化纯逻辑单测（无外部依赖）
mnp_add_test(test_ipc_json logic tests/test_ipc_json.cpp)
if(WIN32)
    target_link_libraries(test_ipc_json ws2_32)
endif()
# 内核外列表：CRUD/上下曲/循环/排序/随机/持久化/恢复
mnp_add_test(test_media_list logic tests/test_media_list.cpp
    src/media/mnp_media.cpp)
# mnp_media C ABI 边界分配失败兜底（全局 operator new 倒计数注入）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_abi_nomem.cpp")
    mnp_add_test(test_media_abi_nomem logic tests/test_media_abi_nomem.cpp
        src/media/mnp_media.cpp)
endif()
mnp_add_test(test_loudnorm  logic  tests/test_loudnorm.cpp
    src/core/audio/LoudnessNormalizer.cpp)
mnp_add_test(test_eq_drc logic tests/test_eq_drc.cpp
    src/core/audio/Equalizer.cpp src/core/audio/DynamicsCompressor.cpp)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_packet_queue.cpp")
    mnp_add_test(test_audio_packet_queue logic tests/test_audio_packet_queue.cpp
        src/core/audio/AudioPacketQueue.cpp)
    target_include_directories(test_audio_packet_queue PRIVATE ${CMAKE_SOURCE_DIR}/src/core/audio)
endif()
mnp_add_test(test_net_resilience logic tests/test_net_resilience.cpp
    src/pipeline/network_resilience.cpp)
# 首帧停摆的形状判据：现场门禁验"链走通了"，这一支验"边界画在哪"
#（停摆与弱网起播在"等了多久"上同读数，只能靠形状区分 ⇒ 每个形状都要有正例与反例）
mnp_add_test(test_firstframe_shape logic tests/test_firstframe_shape.cpp
    src/pipeline/firstframe_shape.cpp)
# 呈现记账口径：render() 回报失败时不许计数，且 0 帧判据必须仍能判负
#（反证：把计数改回"失败也自增"，本支必须红）
mnp_add_test(test_presentation_count logic tests/test_presentation_count.cpp)

# predictor reset 首样本锚定对照（reset→单样本→avg==样本值，非 α 混合）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_predictor_reset.cpp")
    mnp_add_test(test_predictor_reset logic tests/test_predictor_reset.cpp
        src/core/predict/DecodePredictor.cpp)
endif()

# ThreadFactory 默认路径等价裸 std::thread；注入 system_error 不泄漏 / 不双 join
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_thread_factory.cpp")
    mnp_add_test(test_thread_factory logic tests/test_thread_factory.cpp)
endif()

# 引擎线程入口兜底：start() 抛异常时在本线程接住，不得触发 std::terminate/自 join
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_engine_thread_guard.cpp")
    mnp_add_test(test_engine_thread_guard logic tests/test_engine_thread_guard.cpp)
endif()

# DetachedThread 计数在构造抛错路径不泄漏；日志级别解析与门控边界
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_detached_thread.cpp")
    mnp_add_test(test_detached_thread logic tests/test_detached_thread.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_level.cpp")
    mnp_add_test(test_log_level logic tests/test_log_level.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_hotpath.cpp")
    mnp_add_test(test_log_hotpath logic tests/test_log_hotpath.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_error_dump_retry.cpp")
    mnp_add_test(test_log_error_dump_retry logic tests/test_log_error_dump_retry.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_stall_error_dump.cpp")
    mnp_add_test(test_log_stall_error_dump logic tests/test_log_stall_error_dump.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_ring_disabled_flush.cpp")
    mnp_add_test(test_log_ring_disabled_flush logic tests/test_log_ring_disabled_flush.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_concurrent_dump.cpp")
    mnp_add_test(test_log_concurrent_dump logic tests/test_log_concurrent_dump.cpp)
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_dump_failure_notice.cpp")
    mnp_add_test(test_log_dump_failure_notice logic tests/test_log_dump_failure_notice.cpp)
endif()
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_log_stage1_retry_backoff.cpp")
    mnp_add_test(test_log_stage1_retry_backoff logic tests/test_log_stage1_retry_backoff.cpp)
endif()

# P2-S4 / P3-S1：Win32 VK 与 SDL keysym → MnpKey 同表映射对照（Win32 TU 仅 Windows 可编）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_key_map.cpp")
    mnp_add_test(test_key_map logic tests/test_key_map.cpp
        src/platform/win32_utils.cpp)
    target_link_libraries(test_key_map user32)
endif()

# 小键盘 +/- 三后端键位映射（SDL SDLK_KP_PLUS/KP_MINUS、Win32 VK_SUBTRACT）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_keypad_map.cpp")
    mnp_add_test(test_keypad_map logic tests/test_keypad_map.cpp
        src/platform/win32_utils.cpp)
    target_link_libraries(test_keypad_map user32)
endif()

# P2-S2 / P2-S6：WGL 坏 proc 哨兵判定（NULL / 1..7 / -1）纯头文件回归钉（Win32 TU）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wgl_proc_sentinel.cpp")
    mnp_add_test(test_wgl_proc_sentinel logic tests/test_wgl_proc_sentinel.cpp)
endif()

# P2-S5：内嵌 Vulkan loader 重入守卫真机回归（Win32；测试二进制同挂内嵌 vulkan-1.dll 资源）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vk_loader_reentry.cpp")
    mnp_add_test(test_vk_loader_reentry logic tests/test_vk_loader_reentry.cpp
        src/platform/vk_loader_win32.cpp)
    if(EXISTS "${CMAKE_BINARY_DIR}/generated/vulkan_dll.rc")
        target_sources(test_vk_loader_reentry PRIVATE
            "${CMAKE_BINARY_DIR}/generated/vulkan_dll.rc")
    endif()
endif()

# M1-S3：键位绑定规则（重复绑定 last-wins；未知键/命令忽略）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_keybind_rules.cpp")
    mnp_add_test(test_keybind_rules logic tests/test_keybind_rules.cpp
        src/control/key_bindings.cpp src/core/plugin/command_bus.cpp)
endif()

# INI 配置写入→回读→逐字节相等（= ; # 空格 \n 中文 4KB）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_config_roundtrip.cpp")
    mnp_add_test(test_config_roundtrip logic tests/test_config_roundtrip.cpp
        src/core/config/config.cpp)
endif()
# 中文 USERPROFILE（UTF-16 非 ASCII）下默认配置 load/save 路径一致性回归
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_config_utf8_home.cpp")
    mnp_add_test(test_config_utf8_home logic tests/test_config_utf8_home.cpp
        src/core/config/config.cpp)
endif()

# SRT 坏样本健壮性（不崩/不越界/干净返回，九类畸形输入）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_srt_robust.cpp")
    mnp_add_test(test_srt_robust logic tests/test_srt_robust.cpp
        src/core/subtitle/srt_parser.cpp
        src/core/subtitle/subtitle_track.cpp)
endif()

# M1-S1：PlayerController 空管线守卫回归（setVolume/mute/unmute/stop；engine 链 player_core）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_controller_null_pipeline.cpp")
    mnp_add_test(test_controller_null_pipeline engine tests/test_controller_null_pipeline.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_controller_null_pipeline ${MNP_SUBTITLE_DEPS})
endif()
# 多键序列与鼠标手势（PlayerController 状态机；engine）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_key_sequences.cpp")
    mnp_add_test(test_key_sequences engine tests/test_key_sequences.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_key_sequences ${MNP_SUBTITLE_DEPS})
endif()

# 只读诊断指标状态键（renders/drops/sync_diff_ms/queue/fps/后端/耗时/JSON；engine 链 player_core）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metrics_state.cpp")
    mnp_add_test(test_metrics_state engine tests/test_metrics_state.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_metrics_state ${MNP_SUBTITLE_DEPS})
endif()
# 诊断状态键保留集（IPC 外部 set 拒绝伪造；logic 链 mnp_control）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metrics_protocol.cpp")
    mnp_add_test(test_metrics_protocol logic tests/test_metrics_protocol.cpp
        src/control/mnp_control.cpp src/core/plugin/command_bus.cpp)
endif()
# 播放诊断仪·顶栏统计行文本格式（纯头 pipeline/stats_line.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stats_line.cpp")
    mnp_add_test(test_stats_line logic tests/test_stats_line.cpp)
endif()
# 播放诊断仪·自动卡顿归因纯函数（纯头 pipeline/stall_attribution.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_stall_attribution.cpp")
    mnp_add_test(test_stall_attribution logic tests/test_stall_attribution.cpp)
endif()
# 播放诊断仪·诊断报告组装与原子导出（纯头 control/diag_report.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diag_export.cpp")
    mnp_add_test(test_diag_export logic tests/test_diag_export.cpp)
endif()
# 播放诊断仪·脱敏诊断报告（diag JSON + 脱敏/解析边界 + IPC `diag` 往返；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_diag_report.cpp")
    mnp_add_test(test_diag_report logic tests/test_diag_report.cpp
        src/control/mnp_ipc.cpp src/control/mnp_player.cpp
        src/control/mnp_control.cpp src/core/plugin/command_bus.cpp
        src/pipeline/diag_ring.cpp)
    if(WIN32)
        target_link_libraries(test_diag_report ws2_32)
    endif()
endif()
# 轨道清单 JSON + 按索引选轨命令解析（纯头 control/track_list.h + command_bus；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_track_list.cpp")
    mnp_add_test(test_track_list logic tests/test_track_list.cpp
        src/core/plugin/command_bus.cpp)
endif()
# 自定义 HTTP headers/UA/Referer 规范化（纯头 common/http_options.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_http_options.cpp")
    mnp_add_test(test_http_options logic tests/test_http_options.cpp)
endif()
# 音频延迟补偿命令解析 + C ABI 校验（logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_delay.cpp")
    mnp_add_test(test_audio_delay logic tests/test_audio_delay.cpp
        src/control/mnp_player.cpp src/control/mnp_control.cpp
        src/core/plugin/command_bus.cpp)
    if(WIN32)
        target_link_libraries(test_audio_delay ws2_32)
    endif()
endif()
# 截图格式 PNG/JPG + 仅视频选项（PPM 解析/真实编码 + 命令解析；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screenshot_options.cpp")
    mnp_add_test(test_screenshot_options engine tests/test_screenshot_options.cpp
        src/control/mnp_player.cpp src/control/mnp_control.cpp
        src/core/plugin/command_bus.cpp)
endif()
# 播放列表运行时管理：命令解析 + JSON 组装（纯头 control/playlist_state.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_playlist_commands.cpp")
    mnp_add_test(test_playlist_commands logic tests/test_playlist_commands.cpp
        src/core/plugin/command_bus.cpp)
endif()
# 章节与元数据 JSON 组装 + 章节命令解析（纯头 control/media_meta.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_meta.cpp")
    mnp_add_test(test_media_meta logic tests/test_media_meta.cpp
        src/core/plugin/command_bus.cpp)
endif()
# 按文件续播记忆（MnpMediaHistory V2 位置表：写读/迁移/LRU/单条清除；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_history_map.cpp")
    mnp_add_test(test_media_history_map logic tests/test_media_history_map.cpp
        src/media/mnp_media.cpp)
endif()
# input.conf 多命令链与原文命令解析（logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_key_chains.cpp")
    mnp_add_test(test_key_chains logic tests/test_key_chains.cpp
        src/control/key_bindings.cpp src/core/plugin/command_bus.cpp)
endif()
# WebVTT → SRT → ASS 转换（真实在跑路径 subtitle_renderer.cpp::vttToSrtText；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vtt_to_ass.cpp")
    mnp_add_test(test_vtt_to_ass engine tests/test_vtt_to_ass.cpp)
    target_link_libraries(test_vtt_to_ass ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_vtt_to_ass "SDL_AUDIODRIVER=dummy")
endif()
# IEC 61937 AC-3 burst 封装（纯头 audio/iec61937.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_iec61937.cpp")
    mnp_add_test(test_iec61937 logic tests/test_iec61937.cpp)
endif()
# 内嵌文本字幕 ASS 合成纯函数（logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_embedded_text_subtitle.cpp")
    mnp_add_test(test_embedded_text_subtitle logic
        tests/test_embedded_text_subtitle.cpp
        src/core/subtitle/embedded_text_subtitle.cpp)
endif()
# 位图字幕时间轴与 RGBA 合成（纯头 subtitle/bitmap_subtitle.h；logic）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bitmap_subtitle.cpp")
    mnp_add_test(test_bitmap_subtitle logic tests/test_bitmap_subtitle.cpp)
endif()
# 位图字幕真实解码往返：dvdsub 编码 → 解码器 → RGBA 合成（engine）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bitmap_dvdsub_roundtrip.cpp")
    mnp_add_test(test_bitmap_dvdsub_roundtrip engine
        tests/test_bitmap_dvdsub_roundtrip.cpp)
endif()
# 外挂 VobSub（.idx/.sub）解码往返（engine 链 FFmpeg）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vobsub_file.cpp")
    mnp_add_test(test_vobsub_file engine tests/test_vobsub_file.cpp)
endif()

# PluginManager 命令队列封顶（OBS-PLUGIN-CMDQUEUE；engine 链 player_core）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_plugin_cmd_queue.cpp")
    mnp_add_test(test_plugin_cmd_queue engine tests/test_plugin_cmd_queue.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_plugin_cmd_queue ${MNP_SUBTITLE_DEPS})
endif()

# 真实在跑的 SRT→ASS 转换路径（subtitle_renderer.cpp::srtToAssText）
# 九类坏样本不崩/不越界/干净返回；engine 链 player_core，headless 不开设备。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_srt_to_ass_renderer.cpp")
    mnp_add_test(test_srt_to_ass_renderer engine tests/test_srt_to_ass_renderer.cpp)
    target_link_libraries(test_srt_to_ass_renderer ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_srt_to_ass_renderer "SDL_AUDIODRIVER=dummy")
endif()
# 外挂 SRT 激活加载回归（正文含 ASS 标记词时仍须按 SRT 转换并渲染出位图）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_srt_activate_regression.cpp")
    mnp_add_test(test_srt_activate_regression engine tests/test_srt_activate_regression.cpp)
    target_link_libraries(test_srt_activate_regression ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_srt_activate_regression "SDL_AUDIODRIVER=dummy")
endif()
# WASAPI 位置时钟频率与跨线程查询并发（仅 Windows device 测试，本机有声卡才实跑）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_wasapi_clock_and_uaf.cpp")
    mnp_add_test(test_wasapi_clock_and_uaf device tests/test_wasapi_clock_and_uaf.cpp)
    mnp_test_env(test_wasapi_clock_and_uaf "SDL_AUDIODRIVER=dummy")
endif()
# 中文 USERPROFILE 下临时 DASH MPD 写入与析构清理 UTF-8 编码一致性（无窗口/不起播）
if(WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dash_temp_cleanup_utf8.cpp")
    mnp_add_test(test_dash_temp_cleanup_utf8 device tests/test_dash_temp_cleanup_utf8.cpp)
    mnp_test_env(test_dash_temp_cleanup_utf8 "SDL_AUDIODRIVER=dummy")
endif()
mnp_add_test(test_frame_scheduler logic tests/test_frame_scheduler.cpp
    src/pipeline/frame_scheduler.cpp)
# E1 BatchDrop 判停：基线 NOPTS（跨线程清基线窄窗）不得用 INT64_MIN 减法包装出
# 大负值把 >=clock 判停打成恒假（一路丢到 batch_drop_cap=90，过丢）。
# 测试 .cpp 在 gitignored tests/ 内：仓库缺源时不登记该目标，避免云端编不存在的源。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_e1_batchdrop_nopts.cpp")
    mnp_add_test(test_e1_batchdrop_nopts logic tests/test_e1_batchdrop_nopts.cpp
        src/pipeline/frame_scheduler.cpp)
endif()
# seek 状态机：精确目标清零（视频落点+音频确认）、结算宽限、
# 连击判据只看请求静默时长。纯状态，不需要片源/解码器/窗口。
mnp_add_test(test_seek_state logic tests/test_seek_state.cpp
    src/pipeline/seek_coordinator.cpp)
# 直播起播对齐决策：δ 的容差/方向/纪元差边界（现场 143~395ms）
mnp_add_test(test_live_start_align logic tests/test_live_start_align.cpp)
# C3-S8：http(s) 端口后缀严格解析（空/非数字/0/负数/越界判非法，纯头文件）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_url_port_parse.cpp")
    mnp_add_test(test_url_port_parse logic tests/test_url_port_parse.cpp)
endif()
# MED-9：媒体服务监听端口严格解析（纯头文件，纯函数）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_port_parse.cpp")
    mnp_add_test(test_media_port_parse logic tests/test_media_port_parse.cpp)
endif()
# MED-10：accept 连续失败退避时长纯函数（纯头文件，不挂 socket）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_accept_backoff.cpp")
    mnp_add_test(test_media_accept_backoff logic tests/test_media_accept_backoff.cpp)
endif()
# X11 XDND URI 解码：网络 URL 保留 percent-encoding，本地路径才解码（纯头文件）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_xdnd_decode.cpp")
    mnp_add_test(test_xdnd_decode logic tests/test_xdnd_decode.cpp)
endif()
# 去隔行 blend：packed 像素格式整帧跳过；planar 行宽/混合/防越界回归
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_deinterlace_blend.cpp")
    mnp_add_test(test_deinterlace_blend engine tests/test_deinterlace_blend.cpp)
    target_sources(test_deinterlace_blend PRIVATE ${CMAKE_SOURCE_DIR}/src/subtitle/osd_manager.cpp)
    target_link_libraries(test_deinterlace_blend ${MNP_SUBTITLE_DEPS})
endif()
# Vulkan 交换链截图用途静态断言：初始创建/重建均须含 TRANSFER_SRC_BIT
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vk_swapchain_usage.cpp")
    mnp_add_test(test_vk_swapchain_usage logic tests/test_vk_swapchain_usage.cpp)
endif()
# GLSL 权重和除法守卫：sampleYLuma/sampleChroma 必须 max(...,1e-6)
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gl_shader_weight_guard.cpp")
    mnp_add_test(test_gl_shader_weight_guard logic tests/test_gl_shader_weight_guard.cpp
        src/video/out/gl_shader_sources.c)
endif()
# gl_render_osd 空指针防御：直接以 NULL ctx 调用不得崩
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gl_osd_null_ctx.cpp")
    mnp_add_test(test_gl_osd_null_ctx engine tests/test_gl_osd_null_ctx.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_gl_osd_null_ctx ${MNP_SUBTITLE_DEPS})
endif()
# GL 填充烧机诊断：gl_ensure_burn_fb 必须保存/恢复 FBO/纹理绑定，调用点先取 prev_fb
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gl_burn_fb_guard.cpp")
    mnp_add_test(test_gl_burn_fb_guard logic tests/test_gl_burn_fb_guard.cpp)
endif()
# 诊断指标/呈现记账静态守卫：送显准入、DropOne/BatchDrop 计数、跨曲基线、键表单一来源
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_metrics_invariants_guard.cpp")
    mnp_add_test(test_metrics_invariants_guard logic tests/test_metrics_invariants_guard.cpp)
endif()
# AudioFrameQueue::dropBefore 必须把 NaN PTS 块随前缀丢弃，不得写入 first_kept_pts
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_drop_nan.cpp")
    mnp_add_test(test_audio_drop_nan logic tests/test_audio_drop_nan.cpp
        src/core/audio/AudioFrameQueue.cpp)
endif()
# 同名外挂字幕自动探测：UTF-8 中文路径走 openCFileUtf8
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_subtitle_autodetect.cpp")
    mnp_add_test(test_subtitle_autodetect logic tests/test_subtitle_autodetect.cpp)
endif()
# 光标自动隐藏看实际窗口全屏态（WM 拒绝全屏不得误隐藏），500ms 节流缓存
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_cursor_visibility_fullscreen.cpp")
    mnp_add_test(test_cursor_visibility_fullscreen engine tests/test_cursor_visibility_fullscreen.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_cursor_visibility_fullscreen ${MNP_SUBTITLE_DEPS})
endif()
# Linux PulseAudioBackend 并发压测（Windows 不编译 Pulse 后端）
if(NOT WIN32 AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_pulse_backend_concurrency.cpp")
    mnp_add_test(test_pulse_backend_concurrency logic tests/test_pulse_backend_concurrency.cpp
        src/core/audio/PulseAudioBackend.cpp)
endif()
# 媒体历史 clear 受 MNP_NO_CONFIG_SAVE 门控：禁止测试删除真实用户历史文件
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_media_history_nosave.cpp")
    mnp_add_test(test_media_history_nosave logic tests/test_media_history_nosave.cpp
        src/media/mnp_media.cpp)
    mnp_test_env(test_media_history_nosave "MNP_TEST_STATE_DIR=${CMAKE_BINARY_DIR}")
endif()
# 控制层 mnp_ctl_get_state provider 路径 NUL 终止/cap 钳制（与 readStateBatch 对齐）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ctl_provider_nul.cpp")
    mnp_add_test(test_ctl_provider_nul logic tests/test_ctl_provider_nul.cpp
        src/control/mnp_control.cpp src/core/plugin/command_bus.cpp)
endif()
# 字幕颜色解析纯函数（纯头文件，不挂 libass/SDL）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_subtitle_color.cpp")
    mnp_add_test(test_subtitle_color logic tests/test_subtitle_color.cpp)
endif()
# 视频取景几何纯函数（只含 gpu_api.h，不挂 GL/VK/D3D11/窗口）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gpu_video_rect.cpp")
    mnp_add_test(test_gpu_video_rect logic tests/test_gpu_video_rect.cpp)
endif()
# 视频显示缩放比 gpu_video_scale（纯头文件，从 gpu_video_rect 导出）：
# 钉住 GL render_compute_scale 在"窗口比视频窄/高"（wa<va）时纵比误用窗口宽高比，
# 以及 stretch 模式在 wa>va 时横比跟着错。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gpu_scale_ratio.cpp")
    mnp_add_test(test_gpu_scale_ratio logic tests/test_gpu_scale_ratio.cpp)
endif()
# 直播长暂停恢复判据（毫秒精度比较 SEEK_THRESHOLD，钉住整秒截断吞掉 5.0~5.999s）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_live_pause_policy.cpp")
    mnp_add_test(test_live_pause_policy logic tests/test_live_pause_policy.cpp)
endif()
# detectLiveStream 时长判据（AV_TIME_BASE 整数除法截断把 <1s 片段误判直播）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_live_duration_policy.cpp")
    mnp_add_test(test_live_duration_policy logic tests/test_live_duration_policy.cpp)
endif()
# seek/seekBy 目标夹取（duration<0.1s 时上界 duration-EPSILON 为负）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_seek_clamp.cpp")
    mnp_add_test(test_seek_clamp logic tests/test_seek_clamp.cpp)
endif()
# VK 字幕 CPU 合成画布包围盒（maxx/maxy 向零截断 vs ceil）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_vk_sub_canvas.cpp")
    mnp_add_test(test_vk_sub_canvas logic tests/test_vk_sub_canvas.cpp)
endif()
# 多音轨语言标签匹配（已知语言不做任意前缀匹配，"es" 不能命中 "est"）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_lang_match.cpp")
    mnp_add_test(test_lang_match logic tests/test_lang_match.cpp)
endif()
# 网络源判定与协议白名单同源（rtmps/mmst/mmsh、大小写不敏感）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_open_policy_net.cpp")
    mnp_add_test(test_open_policy_net logic tests/test_open_policy_net.cpp)
endif()
# HLS/DASH 清单源判定同源（.m3u8/.m3u/.mpd，大小写不敏感、只看 ?/# 前路径）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_playlist_path.cpp")
    mnp_add_test(test_playlist_path logic tests/test_playlist_path.cpp)
endif()
# 播放列表条目协议前缀同源（rtmp/rtmps/mmst/mmsh、大小写不敏感、file://）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_playlist_schemes.cpp")
    mnp_add_test(test_playlist_schemes logic tests/test_playlist_schemes.cpp src/media/mnp_media.cpp)
endif()
# ASS_Image 颜色 → SDL 纹理字节序配对（ARGB8888 小端 B,G,R,A）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ass_sdl_format.cpp")
    mnp_add_test(test_ass_sdl_format logic tests/test_ass_sdl_format.cpp)
endif()
# --gpu-adapter 请求串匹配（#idx / 0xvvvv:dddd 四种写法 / 卡名子串）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hw_adapter_match.cpp")
    mnp_add_test(test_hw_adapter_match logic tests/test_hw_adapter_match.cpp)
endif()
# 动态压缩器自动 makeup 增益（|threshold|*(1-1/ratio)*0.5 钳 [0,12]）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_drc_makeup.cpp")
    mnp_add_test(test_drc_makeup logic tests/test_drc_makeup.cpp src/core/audio/DynamicsCompressor.cpp)
endif()
# 续播音量恢复（0..150 全值域 + 经 PlayerController 镜像恢复）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_session_volume.cpp")
    mnp_add_test(test_session_volume engine tests/test_session_volume.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_session_volume ${MNP_SUBTITLE_DEPS})
endif()
# 换台/切源保持当前音量（mpv 语义：全局运行时选项；宿主不重放启动快照，
# 无配置文件（isLoaded()==false）时本次会话调过的音量换台也保持）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_volume_persist_switch.cpp")
    mnp_add_test(test_volume_persist_switch engine tests/test_volume_persist_switch.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_volume_persist_switch ${MNP_SUBTITLE_DEPS})
endif()
# 静音不改写音量（静音只切输出增益；静音后换台/重启恢复用户音量而非 0）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_mute_preserves_volume.cpp")
    mnp_add_test(test_mute_preserves_volume engine tests/test_mute_preserves_volume.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_mute_preserves_volume ${MNP_SUBTITLE_DEPS})
endif()
# 换台/直播往返恢复视图模式与倍速（不依赖 cfg.isLoaded()，无配置文件也保持）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_session_prefs_restore.cpp")
    mnp_add_test(test_session_prefs_restore logic tests/test_session_prefs_restore.cpp)
endif()
# OSD 顶栏按需显示（默认隐藏，i 键切换统计；背景只包内容，不铺全宽黑带）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_osd_stats_toggle.cpp")
    mnp_add_test(test_osd_stats_toggle engine tests/test_osd_stats_toggle.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_osd_stats_toggle ${MNP_SUBTITLE_DEPS})
endif()
# isHwPixelFormat 硬件帧格式判定（DXVA2_VLD 缺口）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_hw_pixfmt.cpp")
    mnp_add_test(test_hw_pixfmt logic tests/test_hw_pixfmt.cpp)
endif()
# 多音轨自动选择优先级（系统语言 > DEFAULT > 首条）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_track_select.cpp")
    mnp_add_test(test_audio_track_select logic tests/test_audio_track_select.cpp)
endif()
# AVFrame 色彩标记纯映射（color_map.h，纯头文件，不挂 libass/SDL）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_color_map.cpp")
    mnp_add_test(test_color_map logic tests/test_color_map.cpp)
endif()
mnp_add_test(test_hw_fallback logic tests/test_hw_fallback.cpp) # HW 回退决策
mnp_add_test(test_deferred_fallback_packet logic tests/test_deferred_fallback_packet.cpp)
if(NOT WIN32)
    mnp_add_test(test_decoder_fallback_delay engine tests/test_decoder_fallback_delay.cpp)
    target_link_libraries(test_decoder_fallback_delay ${MNP_SUBTITLE_DEPS})
    target_sources(test_decoder_fallback_delay PRIVATE src/subtitle/osd_manager.cpp)
    target_link_options(test_decoder_fallback_delay PRIVATE
        "LINKER:--wrap=avcodec_send_packet"
        "LINKER:--wrap=avcodec_receive_frame"
        "LINKER:--wrap=_ZN5jishi3gfx28cuda_gfx_try_release_sessionEv")
endif()

# B8-06：解码器 alloc/open2 失败回收回归（headless，合成 codecpar；HW 设备段见挂账）
# 测试 .cpp 在 gitignored tests/ 内：仓库缺源时不登记该目标，避免全新 configure 报错。
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_decoder_alloc_fail.cpp")
    mnp_add_test(test_decoder_alloc_fail engine tests/test_decoder_alloc_fail.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_decoder_alloc_fail ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_decoder_alloc_fail "SDL_AUDIODRIVER=dummy")
endif()

# B8-07：OSD 位图双缓冲池 alloc 失败回收回归（engine，headless；
# renderer.cpp conv 缓冲路径 headless 不可达，见挂账）。
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_osd_pool_alloc_fail.cpp")
    mnp_add_test(test_osd_pool_alloc_fail engine tests/test_osd_pool_alloc_fail.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_osd_pool_alloc_fail ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_osd_pool_alloc_fail "SDL_AUDIODRIVER=dummy")
endif()

# HANG-HWCTX：解码器未打开（codec_ctx_ 空）与帧缺 hw_frames_ctx 两态分离回归
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_decoder_hwctx.cpp")
    mnp_add_test(test_decoder_hwctx engine tests/test_decoder_hwctx.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_decoder_hwctx ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_decoder_hwctx "SDL_AUDIODRIVER=dummy")
endif()
# 私有回归（gitignored tests/）：
# - Win32 全屏跨线程目标态/幂等/销毁复位（device）
# - reopen 流索引、音频失败降级、失败 teardown 与无音轨 rebuffer（engine headless）
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/tests/test_window_win32_fullscreen.cpp")
    mnp_add_test(test_window_win32_fullscreen device tests/test_window_win32_fullscreen.cpp)
    mnp_test_env(test_window_win32_fullscreen "SDL_AUDIODRIVER=dummy")
endif()
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_reopen_stream_indices.cpp")
    mnp_add_test(test_reopen_stream_indices engine tests/test_reopen_stream_indices.cpp
        ARGS "${CMAKE_SOURCE_DIR}/out")
    # engine 模式不带 osd_manager.cpp，但 player_core 内 player_controller 引用其符号
    target_sources(test_reopen_stream_indices PRIVATE ${CMAKE_SOURCE_DIR}/src/subtitle/osd_manager.cpp)
    target_link_libraries(test_reopen_stream_indices ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_reopen_stream_indices "SDL_AUDIODRIVER=dummy")
endif()

# 顶栏"解码路径"标签的映射：Windows 默认后端是 D3D11（同 API 直采=mode 3），
# 而这段映射原来只认 mode 2 为零拷贝 ⇒ 屏幕上常年写着 "HW·DtoH"。纯头文件函数，无依赖。
mnp_add_test(test_path_tag logic tests/test_path_tag.cpp)
# D3D11 直采 SRV 缓存命中判定（纯头文件，无 D3D 设备）：钉住
# "CPU 帧之后又回到同一张解码纹理"这一格——旧三元组判据会命中，导致这一帧
# 采样上一张软解帧的 SRV，或（cpu_srv 为空时）draw_current 返回 -1 丢掉 HW 帧。
mnp_add_test(test_d3d11_srv_cache logic tests/test_d3d11_srv_cache.cpp)
# Vulkan 取图结果处置（纯头文件，无 Vulkan 设备）：钉住 VK_SUBOPTIMAL_KHR
# 必须按"图已到手"继续，不能与 VK_ERROR_OUT_OF_DATE_KHR 一起当取图失败
# （否则 image_available 信号量留在 signal 态，下一帧 acquire 非法）。
mnp_add_test(test_vk_acquire_action logic tests/test_vk_acquire_action.cpp)
# HANG-PEAK：峰值估计器 n=1 修剪边界特征钉（纯头文件内联，无依赖）
if(EXISTS "${CMAKE_SOURCE_DIR}/tests/test_peak_estimator.cpp")
    mnp_add_test(test_peak_estimator logic tests/test_peak_estimator.cpp)
endif()
# 确定性 2/3 节拍（纯头文件，无依赖）。它先离线回答"照 Bresenham 排布
# 能不能把 #103 量到的 41.6% 同值游程压到 <2%"，答"能"才允许去动渲染循环。
mnp_add_test(test_vsync_pacer logic tests/test_vsync_pacer.cpp)
# 音频端点匹配规则（纯函数）：本机只有 1 个活动渲染端点，多候选/同名消歧
# 无法端到端证，故把决策拆成纯函数用合成列表覆盖。无依赖 → 归 logic，CI 也能跑。
mnp_add_test(test_audio_resolve logic tests/test_audio_resolve.cpp)
mnp_add_test(test_osd_lifecycle engine tests/test_osd_lifecycle.cpp)
# engine 模式链 player_core（含 subtitle_renderer）；OSD 门禁另需 libass/
# freetype/fontconfig（与 device 模式的 MNP_SUBTITLE_DEPS 同集）。
# 无 SDL 窗口需求 → 归 logic（headless CI 也可跑）。
target_link_libraries(test_osd_lifecycle ${MNP_SUBTITLE_DEPS})
mnp_add_test(test_audio_ring logic tests/test_audio_ring.cpp
    src/core/audio/AudioFrameQueue.cpp)
# C ABI 布局金值：结构体只能尾部追加，破坏性变更必须升 major
mnp_add_test(test_abi_layout logic tests/test_abi_layout.cpp)
# 控制条命中测试/动作/显隐（纯逻辑，不依赖窗口）
mnp_add_test(test_control_bar logic tests/test_control_bar.cpp
    src/ui/control_bar.cpp src/ui/control_bar_layout.cpp
    src/ui/control_bar_events.cpp src/ui/control_bar_icons.cpp)
mnp_add_test(test_spectrum  logic  tests/test_spectrum.cpp
    src/core/audio/SpectrumAnalyzer.cpp)
# wasapi_devices.h 直接包含 Windows SDK 的 mmdeviceapi.h，非 Windows 不编该 TU
set(_mnp_wasapi_device_sources "")
if(WIN32)
    set(_mnp_wasapi_device_sources src/core/audio/wasapi_devices.cpp)
endif()
mnp_add_test(test_audio_wsola logic tests/test_audio_wsola.cpp
    src/core/audio/AudioOutput.cpp src/core/audio/AudioFrameQueue.cpp
    # AudioOutput 经 IAudioSystem 持后端，单测需带上后端实现；
    # MNP_HAVE_PULSE 全局定义后 AudioOutput 会引用 PulseAudioBackend，须同编
    src/core/audio/SdlAudioBackend.cpp src/core/audio/PulseAudioBackend.cpp
    # 同理补 WASAPI：WasapiAudioBackend.cpp 整体在 #ifdef _WIN32 内，
    # Linux 下编成空 TU 无副作用——与上面 PulseAudioBackend 的 #ifndef _WIN32
    # 是对称写法。此前 Windows 链接报 WasapiAudioBackend 构造函数未解析，
    # 就是这个源文件没跟着 Q 项重构加进来。
    src/core/audio/WasapiAudioBackend.cpp
    ${_mnp_wasapi_device_sources}
    src/core/audio/LoudnessNormalizer.cpp src/core/audio/SpectrumAnalyzer.cpp
    src/core/audio/Equalizer.cpp src/core/audio/DynamicsCompressor.cpp
    # AudioOutput 的 start/stop/flush 会记 diag 事件，单测须同编
    src/pipeline/diag_ring.cpp)
# AudioOutput 响度归一化开关（setLoudnessNorm 赋值后不得清零 enabled_）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_loudnorm_switch.cpp")
    mnp_add_test(test_loudnorm_switch logic tests/test_loudnorm_switch.cpp
        src/core/audio/AudioOutput.cpp src/core/audio/AudioFrameQueue.cpp
        src/core/audio/SdlAudioBackend.cpp src/core/audio/PulseAudioBackend.cpp
        src/core/audio/WasapiAudioBackend.cpp ${_mnp_wasapi_device_sources}
        src/core/audio/LoudnessNormalizer.cpp src/core/audio/SpectrumAnalyzer.cpp
        src/core/audio/Equalizer.cpp src/core/audio/DynamicsCompressor.cpp
        src/pipeline/diag_ring.cpp)
endif()

# ── 引擎级（demux/解码，无窗口） ──
if(MNP_TEST_MEDIA)
    mnp_add_test(test_seek engine tests/test_seek.cpp ARGS "${MNP_TEST_MEDIA}" 5)
    mnp_test_env(test_seek "SDL_AUDIODRIVER=dummy")
else()
    mnp_add_test(test_seek engine tests/test_seek.cpp)
    set_tests_properties(test_seek PROPERTIES DISABLED TRUE)
endif()

# 预览线程超时/中断：本地清单指向"只连不回"的端口，open 必须按预算失败；
# 请求在途中析构（关窗口路径）不得被 join 拖住。
mnp_add_test(test_seek_preview engine tests/test_seek_preview.cpp)
mnp_test_env(test_seek_preview "SDL_AUDIODRIVER=dummy")

# B5-A M1 残留回钉：cuda_gfx 锁页环四标志 / 字幕开关镜像换会话复位（engine 链 player_core）
# 测试 .cpp 在 gitignored tests/ 内：仓库缺源时不登记该目标，避免全新 configure 报错。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_session_reset.cpp")
    mnp_add_test(test_session_reset engine tests/test_session_reset.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_session_reset ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_session_reset "SDL_AUDIODRIVER=dummy")
endif()

# GPU 后端创建入口失败回收回归（headless；失败回收 api/priv + 存活计数回 0）
# 测试 .cpp 在 gitignored tests/ 内：仓库缺源时不登记该目标，避免全新 configure 报错。
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_gpu_backend_init_fail.cpp")
    mnp_add_test(test_gpu_backend_init_fail engine tests/test_gpu_backend_init_fail.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_gpu_backend_init_fail ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_gpu_backend_init_fail "SDL_AUDIODRIVER=dummy")
endif()

# ── 设备级（SDL 窗口/音频） ──
mnp_add_test(test_p3_1 device tests/test_p3_1.cpp ARGS "${MNP_TEST_MEDIA}")
mnp_add_test(test_p3_2 device tests/test_p3_2.cpp ARGS "${MNP_TEST_MEDIA}")
mnp_add_test(test_keybind device tests/test_keybind.cpp ARGS "${MNP_TEST_MEDIA}")
mnp_add_test(test_render_backend logic tests/test_render_backend.cpp)
# interop 路径独立失败计数/破裂状态
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_interop_health.cpp")
    mnp_add_test(test_interop_health engine tests/test_interop_health.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_interop_health ${MNP_SUBTITLE_DEPS})
endif()
# resetDevice 作废音频钟（默认端点迁移后旧时钟不得残留有效）
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_reset_clock.cpp")
    mnp_add_test(test_audio_reset_clock engine tests/test_audio_reset_clock.cpp
        src/subtitle/osd_manager.cpp)
    target_link_libraries(test_audio_reset_clock ${MNP_SUBTITLE_DEPS})
    mnp_test_env(test_audio_reset_clock "SDL_AUDIODRIVER=dummy")
    mnp_test_env(test_audio_reset_clock "MNP_AUDIO_BACKEND=sdl")
endif()
if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_audio_recover_sync.cpp")
    mnp_add_test(test_audio_recover_sync device tests/test_audio_recover_sync.cpp
        ARGS "${MNP_TEST_MEDIA}")
    mnp_test_env(test_audio_recover_sync "SDL_AUDIODRIVER=dummy")
    mnp_test_env(test_audio_recover_sync "MNP_AUDIO_BACKEND=sdl")
endif()
mnp_add_test(test_playlist_switch device tests/test_playlist_switch.cpp
    ARGS "${MNP_TEST_MEDIA}")
mnp_add_test(test_subtitle_switch device tests/test_subtitle_switch.cpp
    ARGS "${MNP_TEST_MEDIA}"
         "${CMAKE_SOURCE_DIR}/bench/media/subtest.srt"
         "${CMAKE_SOURCE_DIR}/bench/media/subtest.ass")
mnp_add_test(test_seek_e2e device tests/test_seek_e2e.cpp
    ARGS "${MNP_TEST_MEDIA}" 3)
# 暂停/播放/双向 seek 循环（MNP_TEST_PAUSE_CYCLE=1）。
# 判据：音频钟连续 5×100ms 不变 / 视频呈现不前进 / 包队列 overflow 递增 → 判红。
# 先例：真实硬件日志里 pause → 暂停态 seek → play 后音频再也起不来（死亡链）。
mnp_add_test(test_pause_seek_cycle device tests/test_seek_e2e.cpp
    ARGS "${MNP_TEST_MEDIA}" 10)
mnp_add_test(test_audio_device device tests/test_audio_device.cpp)
# B8-09：WASAPI Initialize/CreateEvent/SetEventHandle 失败回收回归（device，需真实端点；
# 基线无活动渲染端点时测试内部 SKIP）。测试 .cpp 在 gitignored tests/ 内，缺源不登记。
# 必须带 WIN32：WasapiAudioBackend 只有 Windows 实现，Linux 侧源码存在时会编不过。
if(WIN32 AND EXISTS "${CMAKE_SOURCE_DIR}/tests/test_wasapi_init_fail.cpp")
    mnp_add_test(test_wasapi_init_fail device tests/test_wasapi_init_fail.cpp)
endif()
# 默认后端的进程内 e2e 变体（仅 Windows：d3d11 是 Windows 后端）
# 上面那批 device 测试把 RENDER_BACKEND 钉在 gl，而产品默认自此版本起已是 d3d11
# （main.cpp:377-386 在 CLI 层写 env）→ 默认那条路径在进程内 e2e 里覆盖为 0。
# 身份走**编译期**（MNP_TEST_BACKEND）而不是运行期 env：exe 名字自带后端，存档日志
# 不会被"谁设了什么环境变量"污染，Linux 侧也不会误跑。
if(WIN32 AND MNP_TEST_MEDIA)
    mnp_add_test(test_p3_1_d3d11 device tests/test_p3_1.cpp ARGS "${MNP_TEST_MEDIA}")
    mnp_add_test(test_p3_2_d3d11 device tests/test_p3_2.cpp ARGS "${MNP_TEST_MEDIA}")
    mnp_add_test(test_seek_e2e_d3d11 device tests/test_seek_e2e.cpp
        ARGS "${MNP_TEST_MEDIA}" 3)
    mnp_add_test(test_pause_seek_cycle_d3d11 device tests/test_seek_e2e.cpp
        ARGS "${MNP_TEST_MEDIA}" 10)
    foreach(_t test_p3_1_d3d11 test_p3_2_d3d11 test_seek_e2e_d3d11
              test_pause_seek_cycle_d3d11)
        target_compile_definitions(${_t} PRIVATE MNP_TEST_BACKEND="d3d11")
    endforeach()
endif()

# device 测试也产 PDB：停摆/崩溃 dump 的主模块是测试 exe，没有它的 PDB
# 就只能看 RVA。只给 device 类目标（会起窗口/管线/音频），不给 30+ 个纯单测；
# 每个 PDB 约 65MB（player_core 调试信息占大头），D: 有充足空间。
option(MNP_TEST_PDB "Build device test executables with /Zi+/DEBUG (PDB for dumps)" ON)
if(MSVC AND MNP_TEST_PDB)
    foreach(_t test_p3_1 test_p3_2 test_keybind test_playlist_switch
               test_subtitle_switch test_seek_e2e test_pause_seek_cycle
               test_audio_device test_p3_1_d3d11 test_p3_2_d3d11
               test_seek_e2e_d3d11 test_pause_seek_cycle_d3d11)
        if(TARGET ${_t})
            target_compile_options(${_t} PRIVATE /Zi)
            target_link_options(${_t} PRIVATE /DEBUG /OPT:REF /OPT:ICF)
        endif()
    endforeach()
endif()


# 启动关键路径上那 ~278ms 的设备创建：一次性的驱动载入，还是每次都要付？
# 只在 Windows 注册（d3d11 是 Windows 后端，Linux 上这条路不存在），不建窗口、不放管线。
if(WIN32)
    mnp_add_test(test_d3d11_devprobe logic tests/test_d3d11_devprobe.cpp)
    target_link_libraries(test_d3d11_devprobe d3d11 dxgi)
    # 它是**探针**不是断言（两种判定都是有意义的读数），所以退出码不能当判据；
    # 真正要防的是"调用失败却像跑过了" ⇒ 收尾行 DEVPROBE|done 必须出现。
    set_tests_properties(test_d3d11_devprobe PROPERTIES
        PASS_REGULAR_EXPRESSION "DEVPROBE\\|done")
endif()

# ── 既有目标补 ctest 登记 ──
if(TARGET test_audio)
    add_test(NAME test_audio COMMAND test_audio ${MNP_TEST_MEDIA})
    set_tests_properties(test_audio PROPERTIES LABELS "device" TIMEOUT 120
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")
endif()
if(TARGET test_osd_font)
    add_test(NAME test_osd_font COMMAND test_osd_font)
    set_tests_properties(test_osd_font PROPERTIES LABELS "logic" TIMEOUT 120)
endif()
if(TARGET test_vkprobe)
    add_test(NAME test_vkprobe COMMAND test_vkprobe)
    # 探测程序在无 VK_KHR_video_* 的环境（如 llvmpipe）按设计返回非 0，
    # 判据改为"必须打印出判定行 USABLE"，崩溃/无输出才算失败。
    # 原判据 "device=" 随探测改成多设备遍历（输出行为 "#0 <名> ..."）
    # 失配——判据要跟输出一起搬，否则测试会假红。
    set_tests_properties(test_vkprobe PROPERTIES
        LABELS "logic" TIMEOUT 60
        PASS_REGULAR_EXPRESSION "USABLE"
        FAIL_REGULAR_EXPRESSION "SELFTEST FAIL")
endif()

# vk 设备丢失会话内重建门禁：MNP_FAKE_VK_FAULT=N 注入一次
# VK_ERROR_DEVICE_LOST，断言 vk.recovered 行出现（不需要真 TDR）。硬件前提=Vulkan
# ICD（HD 630/UHD 实测可用）；无 Vulkan 的 Windows 机器与 d3d11 devprobe 同属设备级
# 用例，会红——这是能力门禁不是逻辑门禁。媒体来自 bench/（gitignored），缺失则不登记。
if(WIN32 AND TARGET jishi_player)
    set(_mnp_vk_gate_media "${CMAKE_SOURCE_DIR}/bench/media/bench_pq10_4s.mp4")
    if(NOT EXISTS "${_mnp_vk_gate_media}")
        set(_mnp_vk_gate_media "${CMAKE_SOURCE_DIR}/bench/media/bench_1080p_10bit.mp4")
    endif()
    if(EXISTS "${_mnp_vk_gate_media}")
        add_test(NAME test_vk_recover COMMAND $<TARGET_FILE:jishi_player>
                 --backend vk --hwdec none "${_mnp_vk_gate_media}")
        set_tests_properties(test_vk_recover PROPERTIES
            LABELS "device" TIMEOUT 180
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            PASS_REGULAR_EXPRESSION "vk\\.recovered count=")
        mnp_test_env(test_vk_recover "MNP_WINDOW=native")
        mnp_test_env(test_vk_recover "MNP_LOG_LEVEL=info")
        mnp_test_env(test_vk_recover "MNP_VK_RECOVER=1")
        mnp_test_env(test_vk_recover "MNP_FAKE_VK_FAULT=3")
    endif()
endif()

# device 级测试的公共运行环境（WSLg + 静态 fontconfig；音频用 dummy 驱动免设备）
set(_mnp_device_env
    "DISPLAY=:0"
    "WAYLAND_DISPLAY=wayland-0"
    "GALLIUM_DRIVER=d3d12"
    "SDL_AUDIODRIVER=dummy"
    "FONTCONFIG_FILE=${CMAKE_SOURCE_DIR}/third_party/fontconfig/etc/fonts/fonts.conf"
)
foreach(_t test_p3_1 test_p3_2 test_keybind test_playlist_switch
           test_subtitle_switch test_seek_e2e test_pause_seek_cycle
           test_audio_device test_audio
           test_p3_1_d3d11 test_p3_2_d3d11 test_seek_e2e_d3d11
           test_pause_seek_cycle_d3d11)
    if(TARGET ${_t})
        foreach(_env IN LISTS _mnp_device_env)
            mnp_test_env(${_t} "${_env}")
        endforeach()
    endif()
endforeach()
# test_keybind 依赖自定义键位文件（原由 verify_p3.6b.sh 在 /tmp 生成，
# 改为仓库内 fixture，保证 fresh 环境可复现）
if(TARGET test_keybind)
    mnp_test_env(test_keybind "MNP_INPUT_CONF=${CMAKE_SOURCE_DIR}/tests/data/input_test.conf")
endif()
# 视频 e2e 用例在 `ctest -j` 全量并行时会互相抢 CPU：test_p3_1 的
# "3s 内 ≥30 帧 / ≥20 个心跳采样"判据会被压到 <10fps 而假红（实测单跑 41/41，并行
# 各出现 1 次）。已核对：这些用例之间**没有端口/共享文件/全局状态冲突**（无 socket、
# 无固定 TEMP 文件名），只是 CPU 争用 —— 用 CTest 资源锁把"重解码视频"这一段串行化，
# 判据本身不放水。音频设备用例不在锁内（它们不解码视频，且需要设备时序）。
foreach(_t test_p3_1 test_p3_2 test_keybind test_playlist_switch
           test_subtitle_switch test_seek_e2e test_pause_seek_cycle
           test_p3_1_d3d11 test_p3_2_d3d11 test_seek_e2e_d3d11
           test_pause_seek_cycle_d3d11)
    if(TARGET ${_t})
        set_tests_properties(${_t} PROPERTIES RESOURCE_LOCK mnp_video_e2e)
    endif()
endforeach()

# 暂停/播放/seek 循环用例：打开循环模式，并放宽超时
#（10 轮 × ~5s；TSan 构建按 10x 放大时间预算）
foreach(_t test_pause_seek_cycle test_pause_seek_cycle_d3d11)
    if(TARGET ${_t})
        mnp_test_env(${_t} "MNP_TEST_PAUSE_CYCLE=1")
        set_tests_properties(${_t} PROPERTIES TIMEOUT 900)
    endif()
endforeach()

# 【乱序长按验收】乱序/大跨度/长按 seek 压测：耗时（单种子
# 几十秒到几分钟），默认不注册；显式 -DMNP_STRESS_MEDIA=<长片> 才进入 ctest，
# 单独作为 stress_random_seek 目标跑。判据与取证口径见脚本头注释。
set(MNP_STRESS_MEDIA "" CACHE FILEPATH
    "乱序长按压测用长片源（给出时才注册 stress_random_seek）")
if(MNP_STRESS_MEDIA)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    add_test(NAME stress_random_seek COMMAND ${Python3_EXECUTABLE}
        ${CMAKE_SOURCE_DIR}/tests/stress_random_seek.py
        --exe $<TARGET_FILE:jishi_player>
        --media ${MNP_STRESS_MEDIA}
        --seed 1001 --seed 2002 --seed 3003
        --duration 90
        --logdir ${CMAKE_BINARY_DIR}/stress_ctest)
    set_tests_properties(stress_random_seek PROPERTIES
        LABELS "stress" TIMEOUT 3600)
    foreach(_env IN LISTS _mnp_device_env)
        mnp_test_env(stress_random_seek "${_env}")
    endforeach()
endif()

# 静态检查：阶段编号/双前缀/未知标签/std::endl（规则见 docs/LOGGING.md）。
# 历史违规在 tools/log_baseline.txt（只减不增）；无 Python 时跳过而不是让 ctest 红。
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME test_log_contract
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_logs.py
                --root ${CMAKE_SOURCE_DIR})
    set_tests_properties(test_log_contract PROPERTIES LABELS "logic" TIMEOUT 120)
    # 规则自检：每条规则（含"白名单只减不增"预算锚点）都必须能判负，
    # 防止检查脚本本身退化成永远绿。
    add_test(NAME test_log_contract_selftest
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_logs.py --selftest)
    set_tests_properties(test_log_contract_selftest PROPERTIES LABELS "logic" TIMEOUT 60)
    add_test(NAME test_test_hooks_contract
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_test_hooks.py
                --root ${CMAKE_SOURCE_DIR})
    add_test(NAME test_test_hooks_selftest
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tools/check_test_hooks.py --selftest)
    set_tests_properties(test_test_hooks_contract test_test_hooks_selftest PROPERTIES
        LABELS "logic" TIMEOUT 60)
endif()

if(Python3_Interpreter_FOUND)
    add_test(NAME test_ctest_env
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/check_ctest_env.py
                --ctest "${CMAKE_CTEST_COMMAND}"
                --build-dir "${CMAKE_BINARY_DIR}"
                --config "$<CONFIG>")
    add_test(NAME test_ctest_env_selftest
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/tests/check_ctest_env.py --selftest)
    set_tests_properties(test_ctest_env test_ctest_env_selftest PROPERTIES
        LABELS "logic" TIMEOUT 60)
endif()

# python 客户端回归：控制库平台定位（Windows dll / Linux so）+ 媒体层 SNAPSHOT 解析。
if(Python3_Interpreter_FOUND AND EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_python_clients.py")
    add_test(NAME test_python_clients
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_python_clients.py)
    set_tests_properties(test_python_clients PROPERTIES LABELS "device" TIMEOUT 60 RUN_SERIAL TRUE)
endif()

get_property(_mnp_test_names DIRECTORY PROPERTY TESTS)
foreach(_test IN LISTS _mnp_test_names)
    get_test_property(${_test} ENVIRONMENT _mnp_test_env)
    if(NOT _mnp_test_env)
        set(_mnp_test_env "")
    endif()
    if(NOT "MNP_NO_CONFIG_SAVE=1" IN_LIST _mnp_test_env)
        mnp_test_env(${_test} "MNP_NO_CONFIG_SAVE=1")
    endif()
endforeach()

endif()  # MNP_BUILD_TESTS

# ===================================================================
# dist：最终交付物只有两份——player 与 SDK（单文件库）
#   Windows: dist/player/jishi_player.exe + jishi_player.com(+fonts)；
#            dist/sdk/libmnp-1.dll(+include)
#   Linux  : dist/player/jishi_player(+fonts)；dist/sdk/libmnp.so(+include)
# 构建树（.dir/obj/中间库）只是增量编译缓存，不属于交付物。
# ===================================================================
set(MNP_DIST_DIR "${CMAKE_BINARY_DIR}/dist")
set(MNP_DIST_PLAYER_COPY "")
if(WIN32)
    # .com 是独立链接的控制台子系统产物，不是 .exe 改名。
    set(MNP_DIST_PLAYER_COPY
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "$<TARGET_FILE:jishi_player_console>" "${MNP_DIST_DIR}/player/")
endif()
set(MNP_DIST_FFMPEG_LICENSE_COPY "")
if(WIN32 AND MNP_STATIC_LIB)
    set(MNP_DIST_FFMPEG_LICENSE_COPY
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MNP_STATIC_FFMPEG_ROOT}/share/ffmpeg/copyright"
                "${MNP_DIST_DIR}/licenses/FFmpeg-copyright.txt")
elseif(WIN32)
    set(MNP_DIST_FFMPEG_LICENSE_COPY
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${FFMPEG_ROOT}/LICENSE.txt" "${MNP_DIST_DIR}/licenses/FFmpeg-LICENSE.txt")
else()
    set(MNP_DIST_FFMPEG_LICENSE_COPY
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MNP_DEPS_PREFIX}/share/doc/ffmpeg/LICENSE.md"
                "${MNP_DIST_DIR}/licenses/FFmpeg-LICENSE.md"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MNP_DEPS_PREFIX}/share/doc/ffmpeg/COPYING.LGPLv2.1"
                "${MNP_DIST_DIR}/licenses/FFmpeg-COPYING.LGPLv2.1"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
                "${MNP_DEPS_PREFIX}/share/doc/libxml2/Copyright"
                "${MNP_DIST_DIR}/licenses/libxml2-Copyright.txt")
endif()
add_custom_target(dist DEPENDS ${MNP_PLAYER_TARGETS} libmnp sdk
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${MNP_DIST_DIR}/player"
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${MNP_DIST_DIR}/sdk"
    COMMAND ${CMAKE_COMMAND} -E remove_directory "${MNP_DIST_DIR}/licenses"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${MNP_DIST_DIR}/player"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "$<TARGET_FILE:jishi_player>" "${MNP_DIST_DIR}/player/"
    ${MNP_DIST_PLAYER_COPY}
    COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_BINARY_DIR}/sdk/libmnp-1" "${MNP_DIST_DIR}/sdk"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${MNP_DIST_DIR}/licenses"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/LICENSE" "${MNP_DIST_DIR}/licenses/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/THIRD_PARTY_NOTICES.md" "${MNP_DIST_DIR}/licenses/"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${CMAKE_SOURCE_DIR}/assets/fonts/LICENSE-DejaVu.txt" "${MNP_DIST_DIR}/licenses/"
    ${MNP_DIST_FFMPEG_LICENSE_COPY}
    COMMENT "dist: player + SDK + licenses -> ${MNP_DIST_DIR}")
