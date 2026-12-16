#!/bin/bash
# 下载预编译静态依赖包（FFmpeg 9.0.2 + OpenSSL 3.6.5，release 侧 7 个 .lib + 头文件）
# 用于 MNP_STATIC_LIB=ON 的单文件 exe 构建，默认落到 third_party/static-deps-win/。
#
# 用法（WSL 内）：
#   bash scripts/fetch_static_deps_win.sh
#   MNP_STATIC_DEPS_URL=<自定义地址> bash scripts/fetch_static_deps_win.sh
#
# 资产由 scripts/make_static_deps_bundle_win.sh 生成，挂在 GitHub Releases。
# 为什么走 Releases：avcodec.lib 130MB，超过 GitHub 普通仓库单文件 100MB 上限。
#
# 校验：必须显式提供 MNP_STATIC_DEPS_SHA256；未提供时拒绝下载。

# Batch 29：补 pipefail（管道只有 tr/awk/wc，均读完全部输入）
set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"
DEST="$PROJECT/third_party/static-deps-win"
TAG="${MNP_STATIC_DEPS_TAG:-deps-win-static-v1}"
ASSET="${MNP_STATIC_DEPS_ASSET:-mnp-static-deps-win64-ffmpeg-9.0.2-openssl-3.6.5.zip}"
URL="${MNP_STATIC_DEPS_URL:-https://github.com/lydxzx/MyNextPlayer/releases/download/$TAG/$ASSET}"
ZIP="$PROJECT/third_party/.static-deps-win.zip"

if [ -f "$DEST/lib/avcodec.lib" ]; then
    echo "静态依赖已存在：$DEST"
    exit 0
fi

EXPECTED_SHA="${MNP_STATIC_DEPS_SHA256:-}"
if [ -z "$EXPECTED_SHA" ]; then
    echo "拒绝下载：必须设置 MNP_STATIC_DEPS_SHA256 为发布资产公布的 SHA256。" >&2
    exit 2
fi
EXPECTED_SHA="$(printf '%s' "$EXPECTED_SHA" | tr 'a-f' 'A-F')"

mkdir -p "$PROJECT/third_party"
echo "下载 $URL"
curl -L --fail --retry 5 --retry-delay 3 --retry-all-errors -C - -o "$ZIP" "$URL" || {
    echo "下载失败：预编译依赖包尚未发布，或网络不可达。" >&2
    echo "生成资产：bash scripts/make_static_deps_bundle_win.sh（把产物上传到 Releases）。" >&2
    exit 1
}

ACTUAL="$(sha256sum "$ZIP" | awk '{print toupper($1)}')"
if [ "$ACTUAL" != "$EXPECTED_SHA" ]; then
    echo "SHA256 校验失败：期望 $EXPECTED_SHA，实际 $ACTUAL" >&2
    exit 1
fi
echo "SHA256=$ACTUAL"

rm -rf "$DEST"
mkdir -p "$DEST"
if command -v unzip >/dev/null 2>&1; then
    unzip -q -o "$ZIP" -d "$DEST"
elif command -v python3 >/dev/null 2>&1; then
    python3 -c 'import sys, zipfile; zipfile.ZipFile(sys.argv[1]).extractall(sys.argv[2])' "$ZIP" "$DEST"
else
    echo "需要 unzip 或 python3 才能解压" >&2
    exit 1
fi

# 归一化：压缩包里若只有一个顶层目录，把内容上移到 DEST。
entries="$(find "$DEST" -mindepth 1 -maxdepth 1 | wc -l)"
if [ "$entries" -eq 1 ] && [ -d "$(find "$DEST" -mindepth 1 -maxdepth 1 -type d)" ]; then
    top="$(find "$DEST" -mindepth 1 -maxdepth 1 -type d)"
    mv "$top"/* "$DEST"/ 2>/dev/null || true
    rmdir "$top"
fi

rm -f "$ZIP"

if [ ! -f "$DEST/lib/avcodec.lib" ]; then
    echo "包内容不完整：缺少 $DEST/lib/avcodec.lib" >&2
    exit 1
fi

echo "静态依赖就绪：$DEST"
echo "CMake 会自动按此目录搜索，无需额外 -D（也可显式 -DMNP_STATIC_FFMPEG_ROOT=$DEST）。"
