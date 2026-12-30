#!/bin/bash
# Windows 原生构建依赖安装（MSVC + vcpkg）
#
# 用法（在 WSL 内执行；脚本会调用 Windows 侧的 vcpkg.exe）：
#   bash scripts/setup_windows_deps.sh
#
# 前置：VS2022 BuildTools（MSVC 19.4x）、CMake >= 3.15、vcpkg 位于 C:/vcpkg（已 bootstrap）。
#
# 依赖获取顺序（“能下就不编”）：
#   1) 构建机 vcpkg 已装 → 直接用，0 下载
#   2) 预编译静态依赖包 → scripts/fetch_static_deps_win.sh 从 GitHub Releases 取
#   3) 都没有 → vcpkg 现编（ffmpeg/openssl 从源码编译，最慢）
#
# 默认构建 MNP_STATIC_LIB=ON → 单文件 exe，不需要 FFmpeg DLL。

# pipefail（Batch 29）：管道中任一段失败都让脚本失败——否则 `uname -r | grep -qi microsoft`
# 之外的管道（将来新增）出错会被最后一段的成功吞掉。本脚本各段变量均有定义，可带 -u。
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"
VCPKG="C:/vcpkg/vcpkg.exe"
TRIPLET=x64-windows-static-md
STATIC_DEPS="$PROJECT/third_party/static-deps-win"

# vcpkg 统一收口：WSL 经 cmd.exe interop（本机已验证）；GitHub runner 的
# Git Bash 下 cmd.exe /c 的多层引号会被剥掉，导致 install 整段静默跳过
# （cmd 打开横幅后直接返回），改为直接执行 vcpkg.exe。两种宿主都先 cd
# 到 C 盘根目录，避免仓库 cwd 的 vcpkg.json 把调用切到 manifest 模式。
run_vcpkg() {
    if uname -r | grep -qi microsoft; then
        cmd.exe /c "cd /d C:\\ && \"$VCPKG\" install $*"
    else
        ( cd /c/ 2>/dev/null || cd /mnt/c/ ) && "$VCPKG" install "$@"
    fi
}

have_static_ffmpeg() {
    [ -f "$1/lib/avcodec.lib" ]
}

echo "=== [1/4] 运行时第三方库（vcpkg；已装会直接跳过）==="
run_vcpkg \
  sdl2:$TRIPLET \
  libass:$TRIPLET \
  freetype:$TRIPLET \
  fontconfig:$TRIPLET \
  harfbuzz:$TRIPLET \
  fribidi:$TRIPLET \
  vulkan-headers:$TRIPLET \
  vulkan-loader:$TRIPLET

echo ""
echo "=== [2/4] 静态 FFmpeg + OpenSSL（单文件 exe 必需）==="
if have_static_ffmpeg "$STATIC_DEPS"; then
    echo "使用预编译依赖包：$STATIC_DEPS"
elif have_static_ffmpeg "C:/vcpkg/installed/$TRIPLET"; then
    echo "使用构建机已有 vcpkg 安装：C:/vcpkg/installed/$TRIPLET"
else
    echo "本机没有静态 FFmpeg，尝试预编译依赖包 ..."
    if bash "$SCRIPT_DIR/fetch_static_deps_win.sh"; then
        echo "预编译依赖包就绪：$STATIC_DEPS"
    else
        echo "预编译包不可用，回退到 vcpkg 现编（耗时较长）..."
        run_vcpkg "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:$TRIPLET"
    fi
fi

echo ""
echo "=== [3/4] 共享 FFmpeg 预编译包（仅 -DMNP_STATIC_LIB=OFF 需要）==="
if [ "${MNP_FETCH_SHARED_FFMPEG:-0}" = "1" ]; then
    bash "$SCRIPT_DIR/fetch_ffmpeg_win.sh"
else
    echo "默认静态构建不需要；要出共享版（6.8MB exe + 5 个 DLL）时：MNP_FETCH_SHARED_FFMPEG=1 再运行本脚本"
fi

echo ""
echo "=== [4/4] 构建（默认配置，无需任何 -D）==="
cat <<'EOF'
在 Windows 侧于仓库根目录执行：

  cmake -B build-win -S .
  cmake --build build-win --config Release --target jishi_player --parallel

产物：build-win/Release/jishi_player.exe（单文件，运行时不需要 FFmpeg DLL）
运行：build-win\Release\jishi_player.exe <视频>

可选：cmake -B build-win-off -S . -DMNP_STATIC_LIB=OFF
      此时 exe 约 6.8MB，必须把 avcodec/avformat/avutil/swscale/swresample
      五个 DLL 放到 exe 同目录。
EOF
echo "done."
