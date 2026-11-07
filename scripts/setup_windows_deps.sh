#!/bin/bash
# Windows 原生构建依赖安装（MSVC + vcpkg）
#
# 用法（在 WSL 内执行；脚本会调用 Windows 侧的 vcpkg.exe）：
#   bash scripts/setup_windows_deps.sh
#
# 前置：
#   - VS2022 BuildTools（MSVC 19.4x，含 cl.exe / vcvarsall）
#   - CMake >= 3.15
#   - vcpkg 位于 C:/vcpkg（已 bootstrap）
#
# 产物：build-win/Release/jishi_player.exe

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"
VCPKG="C:/vcpkg/vcpkg.exe"
TRIPLET=x64-windows-static-md

echo "=== [1/3] vcpkg 安装依赖（不含 ffmpeg，见 [2/3]）==="
# ffmpeg 在 vcpkg 下需 msys2 工具链从源码编译（耗时长且易受网络影响），
# 故单独走预编译包。
cmd.exe /c "$VCPKG install \
  sdl2:$TRIPLET \
  libass:$TRIPLET \
  freetype:$TRIPLET \
  fontconfig:$TRIPLET \
  harfbuzz:$TRIPLET \
  fribidi:$TRIPLET \
  vulkan-headers:$TRIPLET \
  vulkan-loader:$TRIPLET"

echo ""
echo "=== [2/3] FFmpeg 9.0 预编译包（BtbN win64-gpl-shared，含 .lib）==="
bash "$SCRIPT_DIR/fetch_ffmpeg_win.sh"

echo ""
echo "=== [3/3] Khronos GL 头（Windows SDK 的 gl.h 仅 GL 1.1）==="
# glext.h / wglext.h / khrplatform.h 已随仓库在 third_party/GL 与 third_party/KHR，
# 无需下载。

echo ""
echo "=== 构建 ==="
cat <<'EOF'
在 Windows 侧（PowerShell/CMD）于仓库根目录执行：

  cmake -B build-win -S . ^
    -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
    -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
  cmake --build build-win --config Release --target jishi_player --parallel 4

运行：build-win\Release\jishi_player.exe <视频>
（或拖拽视频到 mnp_win_play.bat）
EOF
echo "done."
