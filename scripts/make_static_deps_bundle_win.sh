#!/bin/bash
# 生成可上传到 GitHub Releases 的静态依赖包（仅 Windows 侧 release 库）。
#
# 产物：build-static-deps/mnp-static-deps-win64-ffmpeg-9.0.2-openssl-3.6.5.zip
# 内容：lib/{avcodec,avformat,avutil,swscale,swresample,ssl,crypto}.lib
#       + DASH 所需 libxml2 及其传递依赖 {libxml2,iconv,charset,zs}.lib
#       include/libav* + include/openssl + include/libxml2 + iconv/libcharset/zlib 头
#       share/{libxml2,zlib} CMake 配置（静态根可直接 find_package(LibXml2)）
#       licenses/{ffmpeg,openssl,libxml2,libiconv,zlib}-copyright
#
# 用法（WSL）：bash scripts/make_static_deps_bundle_win.sh
# 然后把 zip 上传为 Release 资产（tag 默认 deps-win-static-v1），
# clone 侧执行 scripts/fetch_static_deps_win.sh 即可。
#
# 为什么不用仓库：avcodec.lib 约 130MB，超过 GitHub 单文件 100MB 硬上限。

# Batch 29：补 pipefail（管道只有 sha256sum|awk）
set -eo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT="$(cd "$SCRIPT_DIR/.." && pwd)"
SRC="${MNP_VCPKG_STATIC_ROOT:-C:/vcpkg/installed/x64-windows-static-md}"
OUT="$PROJECT/build-static-deps"
ASSET="${MNP_STATIC_DEPS_ASSET:-mnp-static-deps-win64-ffmpeg-9.0.2-openssl-3.6.5.zip}"
STAGE="$OUT/stage"

if [ ! -f "$SRC/lib/avcodec.lib" ]; then
    echo "找不到静态 FFmpeg：$SRC/lib/avcodec.lib" >&2
    echo "先安装：vcpkg install \"ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md\"" >&2
    exit 1
fi

rm -rf "$STAGE" "$OUT/$ASSET"
mkdir -p "$STAGE/lib" "$STAGE/include" "$STAGE/licenses"

for lib in avcodec avformat avutil swscale swresample; do
    cp -f "$SRC/lib/$lib.lib" "$STAGE/lib/"
done
# vcpkg 的 openssl 端口在 Windows 落 libssl.lib / libcrypto.lib；而静态 CMake 块
# （CMakeLists.txt find_library(... ssl / crypto)）与包契约按 ssl.lib / crypto.lib
# 查找——落包时按目标名改名拷贝，否则 cp 源文件不存在直接失败。
for pair in libssl:ssl libcrypto:crypto; do
    cp -f "$SRC/lib/${pair%%:*}.lib" "$STAGE/lib/${pair##*:}.lib"
done
# FFmpeg dashdec 硬依赖 libxml2；静态 libxml2 又依赖 iconv/charset/zlib。
for lib in libxml2 iconv charset zs; do
    if [ ! -f "$SRC/lib/$lib.lib" ]; then
        echo "缺少 DASH 依赖：$SRC/lib/$lib.lib（先安装带 xml2 feature 的 ffmpeg+libxml2）" >&2
        exit 1
    fi
    cp -f "$SRC/lib/$lib.lib" "$STAGE/lib/"
done
for inc in "$SRC"/include/libav*; do
    [ -d "$inc" ] && cp -a "$inc" "$STAGE/include/"
done
[ -d "$SRC/include/openssl" ] && cp -a "$SRC/include/openssl" "$STAGE/include/"
[ -d "$SRC/include/libxml2" ] && cp -a "$SRC/include/libxml2" "$STAGE/include/"
for hdr in iconv.h libcharset.h zlib.h zconf.h; do
    [ -f "$SRC/include/$hdr" ] && cp -f "$SRC/include/$hdr" "$STAGE/include/"
done
for cfg in libxml2 zlib; do
    if [ -d "$SRC/share/$cfg" ]; then
        mkdir -p "$STAGE/share/$cfg"
        cp -a "$SRC/share/$cfg/." "$STAGE/share/$cfg/"
    fi
done

for lic in ffmpeg openssl libxml2 libiconv zlib; do
    if [ -f "$SRC/share/$lic/copyright" ]; then
        cp -f "$SRC/share/$lic/copyright" "$STAGE/licenses/$lic-copyright.txt"
        # 与根 CMakeLists.txt 静态 Windows dist 分支对齐：许可证仍按 vcpkg 树的
        # 原路径 `<root>/share/<lic>/copyright` 落包，dist 拷贝该路径取许可证；
        # 仅归到 `licenses/` 会在解压包根下找不到 `share/ffmpeg/copyright`。
        mkdir -p "$STAGE/share/$lic"
        cp -f "$SRC/share/$lic/copyright" "$STAGE/share/$lic/copyright"
    fi
done

if command -v python3 >/dev/null 2>&1; then
    python3 - "$STAGE" "$OUT/$ASSET" <<'PY'
import os, sys, zipfile
stage, out = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(out, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for root, _, files in os.walk(stage):
        for f in files:
            p = os.path.join(root, f)
            z.write(p, os.path.relpath(p, stage))
PY
else
    echo "需要 python3 才能打包" >&2
    exit 1
fi

rm -rf "$STAGE"
echo "生成：$OUT/$ASSET"
echo "字节数：$(stat -c %s "$OUT/$ASSET")"
echo "SHA256=$(sha256sum "$OUT/$ASSET" | awk '{print toupper($1)}')"
