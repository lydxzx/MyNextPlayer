# FFmpeg 依赖管理指南

## 概述

FFmpeg 由根 `CMakeLists.txt` 直接解析（第 11-67 行），按平台分两种来源：

- **Linux**：项目内 `third_party/ffmpeg/`（交付/跨机部署），否则系统 FFmpeg（开发环境）。
- **Windows**：固定使用 BtbN 预编译包
  `third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/`
  （`CMakeLists.txt:14-24`），不做系统 FFmpeg 探测。

`setup_ffmpeg.sh` 只面向 Linux（apt 系发行版）；Windows 依赖用
`scripts/setup_windows_deps.sh`（内部调用 `scripts/fetch_ffmpeg_win.sh` 下载
并校验 FFmpeg 预编译包）。

**版本要求：FFmpeg >= 5.1。** 依据 `src/core/audio/AudioDecoder.cpp:59-85`
使用 `AVChannelLayout` / `codec_ctx->ch_layout` / `swr_alloc_set_opts2`
（这些 API 在 5.1 才齐全）。Windows 预编译包是 9.0（`avcodec-63.dll`），满足要求。

## 优先级（与代码一致）

```
Windows：
  1. third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/{include,lib}
  2. 否则走 pkg-config（Windows 通常没有，基本等同失败）
  3. 都没有 → CMake FATAL_ERROR

Linux：
  1. third_party/ffmpeg/{include,lib} 存在 → 使用项目内 FFmpeg
  2. 否则 pkg-config 找系统 FFmpeg（libavcodec/libavformat/libavutil/libswscale/libswresample）
  3. 都没有 → 构建失败，提示安装方法
```

项目内分支用 `find_library(... NO_DEFAULT_PATH)`，只认 `${FFMPEG_ROOT}/lib`
下的库（`CMakeLists.txt:37-43`），不会混入系统库。

## 使用方法

### Linux：快速开始

```bash
./setup_ffmpeg.sh          # 安装开发库并复制到 third_party/ffmpeg
cmake -S . -B build && cmake --build build
```

### Linux：手动复制

```bash
mkdir -p third_party/ffmpeg/{include,lib}
cp -r /usr/include/x86_64-linux-gnu/libav* third_party/ffmpeg/include/
cp -r /usr/include/x86_64-linux-gnu/libsw* third_party/ffmpeg/include/
cp /usr/lib/x86_64-linux-gnu/libav*.so* third_party/ffmpeg/lib/
cp /usr/lib/x86_64-linux-gnu/libsw*.so* third_party/ffmpeg/lib/
```

配置成功时会打印 `Using bundled FFmpeg from: ...`。

### Linux：使用系统 FFmpeg

```bash
# Ubuntu/Debian/Deepin
sudo apt-get install libavcodec-dev libavformat-dev libavutil-dev libswscale-dev libswresample-dev
# Fedora
sudo dnf install ffmpeg-devel
# Arch
sudo pacman -S ffmpeg
```

配置成功时会打印 `Using system FFmpeg`。

### Windows：预编译包

`scripts/fetch_ffmpeg_win.sh` 会下载 BtbN 的
`autobuild-2026-11-07-12-47` 版本里的
`ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0.zip`（SHA256 校验），解到
`third_party/ffmpeg-win/` 并合并进 `ffmpeg-n9.0-latest-win64-gpl-shared-9.0/`，
再把 `bin/*.dll` 拷到 `build-win/Release/`。固定不可变 tag 而非滚动 `latest`，
否则上游每天换包、校验必然失败。`scripts/setup_windows_deps.sh` 调用它并安装
其余 vcpkg 依赖。shared 构建要求 `bin` 下的 DLL 与 exe 同目录；`MNP_STATIC_LIB=ON`
时不需要。

```bat
cmake -B build-win -S . ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build-win --config Release --target jishi_player --parallel 4
```

## 目录结构

```
MyNextPlayer/
├── third_party/
│   ├── ffmpeg/                    # Linux 项目内 FFmpeg（可选）
│   │   ├── include/               # libavcodec / libavformat / libavutil / libswscale / libswresample
│   │   └── lib/                   # 对应 .so（或 .a）
│   └── ffmpeg-win/
│       └── ffmpeg-n9.0-latest-win64-gpl-shared-9.0/
│           ├── include/
│           ├── lib/               # *.lib 导入库
│           └── bin/               # 7 个 DLL + ffmpeg/ffplay/ffprobe
├── setup_ffmpeg.sh                # Linux 自动安装脚本
├── scripts/
│   ├── setup_windows_deps.sh      # Windows 依赖安装（vcpkg）
│   └── fetch_ffmpeg_win.sh        # Windows FFmpeg 预编译包下载/校验
└── CMakeLists.txt                 # FFmpeg 检测逻辑
```

## 静态链接（仅 Windows）

旧文档"改 `find_library` 就能用静态库"的说法**不对**。正确做法是配置时打开
`-DMNP_STATIC_LIB=ON`（`CMakeLists.txt:81-123`）：

```bat
vcpkg install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl]:x64-windows-static-md"
cmake -B build-win -S . ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md ^
  -DMNP_STATIC_LIB=ON
```

此时 CMake 从 `C:/vcpkg/installed/x64-windows-static-md` 找静态 FFmpeg（可用
`MNP_STATIC_FFMPEG_ROOT` 覆盖），并连带 `ssl/crypto` 与系统库；产物是单文件
`libmnp-1.dll`，无需随包带 FFmpeg DLL。**该开关在非 Windows 上被忽略**，Linux
始终用动态 FFmpeg。

## 故障排除

### CMake 找不到 FFmpeg

症状：`FFmpeg dependency not satisfied`。

- Linux：跑 `./setup_ffmpeg.sh`，或装系统开发包（见上）。
- Windows：确认 `third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/`
  下同时有 `include/` 和 `lib/`。

### 运行时找不到库

Linux：
```bash
sudo ldconfig                                   # 系统 FFmpeg
export LD_LIBRARY_PATH=/path/to/third_party/ffmpeg/lib:$LD_LIBRARY_PATH
```

Windows：提示缺 `avcodec-*.dll` 时，把预编译包 `bin/*.dll` 拷到 exe 同目录，
或改用 `-DMNP_STATIC_LIB=ON`。

### 版本不兼容

编译报 `AVChannelLayout` / `swr_alloc_set_opts2` 不存在 ⇒ FFmpeg < 5.1，
升级后重装（`ffmpeg -version` 可查当前版本）。
