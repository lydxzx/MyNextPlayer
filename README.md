# MyNextPlayer

A next-generation high-performance media player built with C++17.

Native control bar (play/pause, previous/next channel, playlist panel with arrow-key navigation, wheel scrolling and a draggable scrollbar, seek with drag preview thumbnail, volume, subtitle/audio/speed menus, screenshot, fullscreen, right-click context menu) is drawn by the player's own overlay renderer -- no Qt or other UI framework. Channel switching is in-place: the same window and the playlist panel stay put while the demuxer/decoders reload. Disable the bar with `MNP_CONTROLBAR=0`; disable drag preview with `MNP_PREVIEW=0`.

## Architecture

```
MyNextPlayer/
├── include/                  # Public headers
│   ├── mnp/                 # client / render / media / plugin / version（第三方入口）
│   ├── control/ media/ plugin/
│   └── audio/ video/ render/ subtitle/ pipeline/ common/ util/ core/ platform/
├── src/
│   ├── core/                # Core engine (data plane)
│   │   ├── demuxer/         # Demultiplexer
│   │   ├── decoder/         # Decoder (HW/SW)
│   │   ├── frame_pool/      # Zero-copy frame pool
│   │   ├── synchronizer/    # A/V sync
│   │   ├── audio/           # Audio decode/output/EQ/DRC
│   │   ├── config/ plugin/ predict/ subtitle/
│   ├── pipeline/            # Playback pipeline (scheduler, clocks)
│   ├── render/              # 渲染抽象层 + 字幕/OSD 合成（GL/D3D11/VK 后端在 video/out）
│   ├── video/out/           # Video output backends (incl. Vulkan)
│   ├── control/             # Control plane (C ABI, IPC, PlayerController)
│   ├── ui/                  # Native control bar & seek preview (self-drawn)
│   ├── media/               # Media layer (list/M3U/history/service)
│   ├── subtitle/            # Subtitle parsing
│   └── platform/            # Window systems (Win32 / X11 / SDL) + GL loader
└── third_party/              # FFmpeg/GL 头文件（Windows 预编译包；Linux 依赖装在 MNP_DEPS_PREFIX）
```

## Documentation

- [API 接入手册（中文）](docs/API_GUIDE.md) — IPC 行协议、C ABI、Python/Rust/C#/Go/Node.js/Java 示例，以及“暂停/seek/播放列表”怎么调
- [开关与环境变量总表](docs/SWITCHES.md) — 对外运行/诊断开关的取值、默认值、0/1 语义，以及外部语言如何设置
- [内核 API 与分层边界](docs/KERNEL_API.md) — 内核/媒体层/宿主的职责边界、ABI 版本与门禁
- 公开头文件：`include/mnp/client.h`、`mnp/render.h`、`mnp/media.h`、`mnp/version.h`
  （`include/control/mnp_player.h`、`mnp_render.h`、`mnp_control.h`、`include/media/mnp_media.h` 为下层实现来源）

## Build Requirements

- CMake >= 3.15
- C++17 compatible compiler
- FFmpeg >= 5.1 (libavcodec, libavformat, libavutil, libswscale, libswresample)
- SDL2
- OpenGL
- libass / FreeType / FriBidi / HarfBuzz / Fontconfig
  - Linux：依赖源码构建并安装到 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`，见 `docs/BUILD.md`、`docs/REPO_POLICY.md`）；仓库不随附 Linux 预编译库
  - Windows：vcpkg `x64-windows-static-md` 安装
    `sdl2 libass freetype fontconfig harfbuzz fribidi vulkan-headers vulkan-loader`
    （`scripts/setup_windows_deps.sh`；Vulkan loader 在 Windows 编译期必需）
- Python 3（构建必需：构建期由 `cmake/embed_font.py` 把 OSD 图标字体编进二进制，
  运行时不再读任何外部 `.ttf`；缺失时 configure 直接失败，不做静默降级）

## Build Instructions

```bash
mkdir build && cd build
cmake ..
make -j$(nproc)
```

## SDK: libmnp（第三方集成用）

播放内核 + 渲染 + 控制 + 媒体列表合并为一个库，接口形态与 mpv 的
`libmpv-2.dll` 相同（render API + 类型化控制）。

```bash
# 单文件版（静态链接 FFmpeg；Windows 需先装静态依赖）
vcpkg install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl]:x64-windows-static-md"
cmake -S . -B build-win -DMNP_STATIC_LIB=ON
cmake --build build-win --target sdk --config Release
# 产物：build-win/sdk/libmnp-1/  （libmnp-1.dll + libmnp-1.lib + include/）
```

显式 `-DMNP_STATIC_LIB=OFF`（Linux 默认；Windows 默认 `ON`）时，SDK 目录会把 `${FFMPEG_ROOT}/bin` **整个**拷进去
（当前预编译包为 7 个 DLL + `ffmpeg.exe`/`ffplay.exe`/`ffprobe.exe` 3 个可执行文件），
再加 `libmnp-1.dll`、`libmnp-1.lib` 与 `include/`；行为与单文件版相同。
入口头文件：`include/mnp/client.h`、`mnp/render.h`、`mnp/media.h`；
版本检查：`mnp_client_api_version()` 与 `MNP_CLIENT_API_COMPATIBLE`。

### 交付物（dist）

```bash
cmake --build build-win --target dist --config Release
# dist/player/jishi_player.exe   ← 单文件播放器（FFmpeg/引擎/媒体层/OSD 字体全内置）
# dist/sdk/libmnp-1.dll + libmnp-1.lib + include/ ← 单文件 SDK
```

播放器与 SDK 都不再需要 `fonts/` 目录（字体在构建期由 `cmake/embed_font.py`
编入二进制）。测试程序默认**不构建**，需要时配置 `-DMNP_BUILD_TESTS=ON`。

## Design Principles

1. **Modern C++**: No malloc/free, use smart pointers exclusively
2. **STL Containers**: std::vector, std::queue for data management
3. **Class Encapsulation**: All modules wrapped in classes, no global variables
4. **C Interface**: extern "C" for Python/C# integration
5. **Zero-Copy**: Frame pool for efficient memory usage
6. **Decoupled**: Control plane separated from data plane

## License

本项目以 **GNU General Public License v3.0** 发布，全文见 `LICENSE`。
选择 GPLv3 的原因是 Windows 发行版链接的 FFmpeg 预编译包启用了
`--enable-gpl --enable-version3` 与 `--enable-libx264/--enable-libx265/--enable-libxvid`，
属于 GPLv3 组件（未启用 `--enable-nonfree`）。各第三方组件的版本、许可证、来源与
源码获取方式见 `THIRD_PARTY_NOTICES.md`。

Linux 构建可使用发行版自带的 FFmpeg（通常为 LGPL 或 GPL 构建）；无论哪种，
本仓库整体仍按 GPL-3.0 分发，以保持双平台许可一致。
