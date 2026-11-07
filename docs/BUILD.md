# 构建指南（BUILD）— 骨架

> 目标：clone 后按本文档即可产出 `jishi_player`（播放器）、`dist`（分发目录）与 `sdk`。
> 提交白名单与红线见 `docs/REPO_POLICY.md`。测试目标默认关闭（`MNP_BUILD_TESTS=OFF`），公开仓库不含 `tests/`。

## 0. 共同前置

- CMake ≥ 3.15（推荐 3.25+）
- C++17 编译器（Windows: MSVC 19.4x / VS2022 BuildTools；Linux: GCC 11+ 或 Clang 14+）
- Python 3（可选；用于构建期嵌入 OSD 字体，缺失时回退系统字体）
- 约 3 GB 磁盘（依赖 + 构建产物）

## 1. Windows（MSVC + vcpkg）

### 第 1 步：安装依赖

```powershell
# 1) 其余库由 vcpkg 静态安装（x64-windows-static-md）
C:\vcpkg\vcpkg.exe install `
  sdl2:x64-windows-static-md `
  libass:x64-windows-static-md `
  freetype:x64-windows-static-md `
  fontconfig:x64-windows-static-md `
  harfbuzz:x64-windows-static-md `
  fribidi:x64-windows-static-md `
  vulkan-headers:x64-windows-static-md `
  vulkan-loader:x64-windows-static-md

# 2) FFmpeg 9.0 预编译包（BtbN win64-gpl-shared，含 include + .lib）
#    仓库只带 include/ 与 lib/，bin/（运行时 DLL）由脚本下载补齐；
#    脚本同时做 SHA256 校验，解压到
#    third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/
#    注意：PowerShell 里通常没有 bash，请在 WSL 或 Git Bash 中执行：
bash scripts/fetch_ffmpeg_win.sh

# 3) 运行时 DLL（构建完后再执行一次上面的脚本，或手动复制）
#    copy third_party\ffmpeg-win\ffmpeg-n9.0-latest-win64-gpl-shared-9.0\bin\*.dll build-win\Release\
```

### 第 2 步：configure

```powershell
cmake -S . -B build-win `
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake `
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
```

### 第 3 步：build

```powershell
cmake --build build-win --config Release --target jishi_player --parallel
# 可选：dist / sdk
cmake --build build-win --config Release --target dist
cmake --build build-win --config Release --target sdk
```

产物：`build-win/Release/jishi_player.exe`；`dist/player/`、`dist/sdk/libmnp-1.{dll,lib}`。

## 2. Linux（GCC/Clang）

### 第 1 步：安装依赖

```bash
sudo apt-get update
sudo apt-get install -y \
  build-essential cmake pkg-config \
  libsdl2-dev libgl1-mesa-dev libvulkan-dev \
  libexpat1-dev zlib1g-dev libbz2-dev libpng-dev libbrotli-dev

# FFmpeg：拷贝系统开发库到 third_party/ffmpeg（不入库）
./setup_ffmpeg.sh
```

> libass / freetype / fribidi / harfbuzz / fontconfig 使用仓库内 `third_party/*.a`，无需系统包。

### 第 2 步：configure

```bash
cmake -S . -B build
```

### 第 3 步：build

```bash
cmake --build build -j"$(nproc)"
# 可选
cmake --build build --target dist
cmake --build build --target sdk
```

产物：`build/jishi_player`。

## 3. 常见失败点

| 现象 | 原因 | 处理 |
|---|---|---|
| `Could not find SDL2` | 未传 `CMAKE_TOOLCHAIN_FILE` 或 triplet 不对 | 重新 configure，确认 `VCPKG_TARGET_TRIPLET=x64-windows-static-md` |
| `Cannot find source file: tests/...` | 打开了 `-DMNP_BUILD_TESTS=ON` 但公开仓库无 `tests/` | 公开侧保持默认 `OFF`；本机私有 clone 才开启 |
| 运行时 `0xc0000135` / 找不到 DLL | 未把 FFmpeg `bin/*.dll` 复制到 exe 同目录 | 执行第 1 步第 3 条 |
| `FFmpeg dependency not satisfied` | `third_party/ffmpeg` 缺失且系统无 pkg-config FFmpeg | 运行 `setup_ffmpeg.sh` 或安装 `libav*-dev` |
| `undefined reference to ass_*` | 静态库链接顺序错误 | 确保 `third_party_libs.cmake` 在目标链接之后按 `libass → harfbuzz → freetype → fribidi → fontconfig` 顺序 |
| 找不到 `fonts.conf` | `FONTCONFIG_FILE` 指向的 `third_party/fontconfig/etc/fonts/fonts.conf` 缺失 | 确认 fontconfig `etc/` 已随仓库提交 |
| `error C2226: 意外的 _Clock::rep` | `NOMINMAX`/`WIN32_LEAN_AND_MEAN` 未生效 | 必须用根 `CMakeLists.txt` 的 MSVC 选项，勿手写编译命令 |
| 中文注释乱码 / C4819 | 未加 `/utf-8` | 同上，使用项目 CMake 选项 |

## 4. 验证构建（发布前）

```bash
# Windows
dumpbin /dependents build-win\Release\jishi_player.exe
# Linux
ldd build/jishi_player

# 生成一段本地测试视频（不入库），运行 10 秒冒烟
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -t 10 -c:v libx264 /tmp/smoke.mp4
build/jishi_player /tmp/smoke.mp4     # Windows: build-win\Release\jishi_player.exe
```

通过标准：进程正常启动、能解码并渲染、退出码 0；依赖清单中除系统库外只出现随包 DLL/so。

## 5. 备注

- `MNP_STATIC_LIB=ON`（仅 Windows）：SDK 静态链接 vcpkg 静态 FFmpeg，首次需
  `vcpkg install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl]:x64-windows-static-md"`，编译耗时较长，不作为默认。
- 发布 `dist` 时需随附 `LICENSE` 与 FFmpeg 的 `LICENSE.txt`（GPLv3 合规）。
