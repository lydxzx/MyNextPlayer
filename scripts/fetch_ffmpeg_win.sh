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

# Batch 29：补 pipefail（其余管道 awk/tr/wc 都读完全部输入，不受 SIGPIPE 影响）
set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"

PKG_NAME="ffmpeg-n9.0-latest-win64-gpl-shared-9.0"
PKG_ASSET="ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0.zip"
# 固定到不可变的 autobuild 标签：BtbN 的 latest 是滚动地址，内容每天变，
# 无法用于可复现构建。
PKG_TAG="autobuild-2026-11-07-12-47"
PKG_URL="https://github.com/BtbN/FFmpeg-Builds/releases/download/${PKG_TAG}/${PKG_ASSET}"
PKG_SHA256="43F3DA864A1BDFC89926FA250183593C301CED599F22AD5BFCB3D18D45CAEB3F"

DEST="$PROJECT/third_party/ffmpeg-win"
ZIP="$DEST/$PKG_ASSET"

mkdir -p "$DEST"

if [ -d "$DEST/$PKG_NAME/include" ] && [ -d "$DEST/$PKG_NAME/lib" ] && [ -d "$DEST/$PKG_NAME/bin" ]; then
    echo "FFmpeg 已存在（含 bin）：$DEST/$PKG_NAME"
else
    # 仓库只提交 include/ 与 lib/，bin/（DLL）需由本脚本下载补齐，
    # 否则构建出的 exe 会在运行期找不到 avcodec-*.dll。
    download() {
        echo "下载 $PKG_URL"
        # 断点续传 + 重试：大文件在弱网下容易中断
        curl -L --fail --retry 5 --retry-delay 3 --retry-all-errors -C - -o "$ZIP" "$PKG_URL"
    }

    [ -f "$ZIP" ] || download

    echo "校验 SHA256 ..."
    ACTUAL="$(sha256sum "$ZIP" | awk '{print toupper($1)}')"
    if [ "$ACTUAL" != "$PKG_SHA256" ]; then
        # 常见原因：上次下载中断留下残包。删掉重下一次再判。
        echo "校验不符（可能是残包），重新下载 ..."
        rm -f "$ZIP"
        download
        ACTUAL="$(sha256sum "$ZIP" | awk '{print toupper($1)}')"
    fi
    if [ "$ACTUAL" != "$PKG_SHA256" ]; then
        echo "校验失败：期望 $PKG_SHA256，实际 $ACTUAL" >&2
        echo "确认上游包是否已变更（变更需同步更新本脚本与 THIRD_PARTY_NOTICES.md）" >&2
        exit 1
    fi

    echo "解压到 $DEST"
    if command -v unzip >/dev/null 2>&1; then
        unzip -q -o "$ZIP" -d "$DEST"
    elif command -v python3 >/dev/null 2>&1; then
        python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$ZIP" "$DEST"
    else
        echo "需要 unzip 或 python3 才能解压 $ZIP" >&2
        exit 1
    fi

    # 上游解压目录带具体构建号；仓库和 CMake 使用固定目录名，
    # 这里把各子目录并入规范目录后删掉多余目录。
    SRC_DIR="$DEST/${PKG_ASSET%.zip}"
    if [ ! -d "$SRC_DIR" ]; then
        SRC_DIR="$(find "$DEST" -maxdepth 1 -type d -name 'ffmpeg-*' ! -name "$PKG_NAME" -print -quit)"
    fi
    if [ -n "$SRC_DIR" ] && [ -d "$SRC_DIR" ] && [ "$SRC_DIR" != "$DEST/$PKG_NAME" ]; then
        mkdir -p "$DEST/$PKG_NAME"
        for part in include lib bin LICENSE.txt; do
            [ -e "$SRC_DIR/$part" ] && cp -a "$SRC_DIR/$part" "$DEST/$PKG_NAME/"
        done
        rm -rf "$SRC_DIR"
    fi
fi

# shared 构建运行时需要 bin/*.dll 与 exe 同目录
if [ -d "$PROJECT/build-win/Release" ]; then
    cp -f "$DEST/$PKG_NAME/bin/"*.dll "$PROJECT/build-win/Release/"
    echo "已复制 DLL 到 build-win/Release/"
else
    echo "build-win/Release 尚未生成，构建后再执行本脚本或手动复制 bin/*.dll"
fi
