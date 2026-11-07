#!/bin/bash
# Windows 侧 FFmpeg 预编译包（BtbN win64-gpl-shared，含 include + .lib）
#
# 用法（在 WSL 内执行）：
#   bash scripts/fetch_ffmpeg_win.sh
#
# 产物：
#   third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/{include,lib,bin}
#
# 版本与 URL 固定：CMakeLists.txt 只认这个目录名；校验和固定，避免静默换包
# 带来的 ABI/许可漂移（该包为 GPLv3 构建，详见 THIRD_PARTY_NOTICES.md）。

set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"

PKG_NAME="ffmpeg-n9.0-latest-win64-gpl-shared-9.0"
PKG_URL="https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/${PKG_NAME}.zip"
PKG_SHA256="0FD38515F7DD366980DC49CEAFECE254F21257445DC754CDDE2FB4F525E3C0E7"

DEST="$PROJECT/third_party/ffmpeg-win"
ZIP="$DEST/ffmpeg-win64.zip"

mkdir -p "$DEST"

if [ -d "$DEST/$PKG_NAME/include" ] && [ -d "$DEST/$PKG_NAME/lib" ]; then
    echo "FFmpeg 已存在：$DEST/$PKG_NAME（如需重装请先删除该目录）"
else
    if [ ! -f "$ZIP" ]; then
        echo "下载 $PKG_URL"
        curl -L --fail -o "$ZIP" "$PKG_URL"
    fi

    echo "校验 SHA256 ..."
    ACTUAL="$(sha256sum "$ZIP" | awk '{print toupper($1)}')"
    if [ "$ACTUAL" != "$PKG_SHA256" ]; then
        echo "校验失败：期望 $PKG_SHA256，实际 $ACTUAL" >&2
        echo "删除 $ZIP 后重试，或确认上游包是否已变更（变更需同步更新本脚本与 THIRD_PARTY_NOTICES.md）" >&2
        exit 1
    fi

    echo "解压到 $DEST"
    unzip -q -o "$ZIP" -d "$DEST"
fi

# shared 构建运行时需要 bin/*.dll 与 exe 同目录
if [ -d "$PROJECT/build-win/Release" ]; then
    cp -f "$DEST/$PKG_NAME/bin/"*.dll "$PROJECT/build-win/Release/"
    echo "已复制 DLL 到 build-win/Release/"
else
    echo "build-win/Release 尚未生成，构建后再执行本脚本或手动复制 bin/*.dll"
fi
