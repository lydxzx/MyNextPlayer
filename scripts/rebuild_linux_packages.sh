#!/bin/bash
# =============================================================================
# Linux 三产物一键重建：裸二进制 jishi_player / .deb / AppImage
#
# 用法（宿主直接执行，无需下载工具链）：
#   bash scripts/rebuild_linux_packages.sh
#   bash scripts/rebuild_linux_packages.sh --jobs 8 --clean
#   bash scripts/rebuild_linux_packages.sh --outdir /path/to/dist --version 1.0.1
#
# 环境前提（本机既定布局，与 docs/BUILD.md 的 jammy 基线一致）：
#   /opt/jammy-rootfs         jammy 根文件系统，内含 cmake/ninja/g++/dpkg-deb/
#                             git/file/mksquashfs 与 /opt/mnp 私有依赖
#   bwrap                     宿主侧的命名空间工具；宿主本身没有 cmake/g++，
#                             因此编译与打包都在 jammy 命名空间内完成
#   /opt/jammy-rootfs/build/appimage/appimagetool-x86_64.AppImage + runtime-x86_64
#                             离线打包工具（首次由历史构建预取，之后复用）
#
# 相较手工流程修掉的两个坑（否则每轮重建都要重新排障）：
#   1. `--help | head -1` 在 set -o pipefail 下会因 SIGPIPE 让整条链退出，
#      改为先重定向到文件再读首行；
#   2. appimagetool 解包缓存若位于 root 属主目录，脚本内的 rm -rf 会失败，
#      这里把工具复制到工作目录（可写）后再解包，工作目录完全自包含。
#
# 版本号策略（重要）：Debian 的 dpkg 按字符串序比较版本，而 git 短哈希的
# 首字符与提交先后无关——实测 1.0.0+2dfc382 被判为比 1.0.0+8e1bdc1 更旧，
# 尽管前者是更新的提交。因此默认版本用单调递增的构建时间戳
# （1.0.0+YYYYMMDDHHMM），git 哈希只作为构建标识出现在包名与二进制 head= 中。
# 需要固定版本时显式传 --version，或用 MNP_VERSION 环境变量覆盖。
#
# 产物统一落在 --outdir（默认 <repo>/dist-packages），并生成 SHA256SUMS.txt。
# 本脚本只做构建编排，不改变播放器源码，也不影响 Windows 构建路径。
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ROOTFS="${MNP_ROOTFS:-/opt/jammy-rootfs}"
PREFIX="${MNP_DEPS_PREFIX:-/opt/mnp}"
OUTDIR="$ROOT/dist-packages"
WORK="$ROOT/build-cache/rebuild-linux"
# 单调递增版本：日期时间 + 可选 MNP_VERSION 覆盖；git hash 只作构建标识
VERSION="${MNP_VERSION:-1.0.0+$(date +%Y%m%d%H%M)}"
JOBS="${MNP_JOBS:-4}"
CLEAN=0

while [ $# -gt 0 ]; do
    case "$1" in
        --outdir)   OUTDIR="${2:?}"; shift 2 ;;
        --work)     WORK="${2:?}"; shift 2 ;;
        --rootfs)   ROOTFS="${2:?}"; shift 2 ;;
        --deps-prefix) PREFIX="${2:?}"; shift 2 ;;
        --version)  VERSION="${2:?}"; shift 2 ;;
        --jobs)     JOBS="${2:?}"; shift 2 ;;
        --clean)    CLEAN=1; shift ;;
        -h|--help)  sed -n '2,28p' "$0"; exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

REPO_PARENT="$(dirname "$ROOT")"
REPO_NAME="$(basename "$ROOT")"
TOOLCACHE="$ROOTFS/build/appimage"

for p in "$ROOTFS/usr/bin/cmake" "$ROOTFS/usr/bin/ninja" "$ROOTFS/usr/bin/dpkg-deb" \
         "$PREFIX/lib" "$TOOLCACHE/appimagetool-x86_64.AppImage" \
         "$TOOLCACHE/runtime-x86_64"; do
    # 私有依赖与 AppImage 工具在命名空间内解析，宿主侧用 rootfs 下的路径检查
    host_p="$p"
    case "$p" in
        "$PREFIX"/*) host_p="$ROOTFS$p" ;;
    esac
    [ -e "$host_p" ] || { echo "缺少构建前提: $host_p" >&2; exit 2; }
done
command -v bwrap >/dev/null || { echo "缺少 bwrap" >&2; exit 2; }

[ "$CLEAN" = "1" ] && rm -rf "$WORK"
mkdir -p "$WORK/out" "$WORK/appimage" "$OUTDIR" /tmp/git-home
# 离线工具复制到可写工作目录（root 属主缓存不可写，见文件头说明）
cp -f "$TOOLCACHE/appimagetool-x86_64.AppImage" "$WORK/appimage/"
cp -f "$TOOLCACHE/runtime-x86_64" "$WORK/appimage/"
APPIMAGETOOL_SHA="${MNP_APPIMAGETOOL_SHA256:-$(sha256sum "$TOOLCACHE/appimagetool-x86_64.AppImage" | awk '{print $1}')}"
chmod +x "$WORK/appimage/appimagetool-x86_64.AppImage"
rm -rf "$WORK/appimage/appimagetool-root"

echo "[rebuild] repo    : $ROOT"
echo "[rebuild] rootfs  : $ROOTFS"
echo "[rebuild] work    : $WORK"
echo "[rebuild] outdir  : $OUTDIR"

# 在 jammy 命名空间内：configure/build → .deb → AppImage。
# /build 是 rootfs 里已存在的可挂载目录；工作目录绑到它，避免创建挂载点。
bwrap \
  --bind "$ROOTFS" / --dev /dev --proc /proc \
  --bind "$REPO_PARENT" /usr/src \
  --bind "$WORK" /build \
  --bind /tmp /tmp \
  --clearenv \
  --setenv PATH /usr/local/bin:/usr/local/sbin:/usr/sbin:/usr/bin:/sbin:/bin \
  --setenv HOME /tmp/git-home \
  --setenv LANG C.UTF-8 \
  --setenv LD_LIBRARY_PATH "$PREFIX/lib" \
  --setenv MNP_DEPS_PREFIX "$PREFIX" \
  --setenv MNP_APPIMAGETOOL_SHA256 "$APPIMAGETOOL_SHA" \
  /bin/bash -c "
set -euo pipefail
SRC=/usr/src/$REPO_NAME
SHA=\"\$(git -C \"\$SRC\" rev-parse --short HEAD)\"
printf '%s' \"\$SHA\" > /build/SHA
echo \"=== [1/3] build jishi_player (SHA=\$SHA) ===\"
cmake -S \"\$SRC\" -B /build -G Ninja \\
  -DCMAKE_BUILD_TYPE=Release \\
  -DCMAKE_PREFIX_PATH=$PREFIX \\
  -DMNP_DEPS_PREFIX=$PREFIX \\
  -DMNP_BUILD_TESTS=OFF \\
  -DMNP_STATIC_LIB=OFF \\
  -DMNP_XFT_INCLUDE_DIR=/usr/include \\
  -DMNP_XFT_LIBRARY=/usr/lib/x86_64-linux-gnu/libXft.so \\
  -DMNP_XRENDER_LIBRARY=/usr/lib/x86_64-linux-gnu/libXrender.so
cmake --build /build --target jishi_player -j$JOBS
# 避免 pipefail 下的 SIGPIPE：先落文件再读
/build/jishi_player --help > /tmp/mnp_rebuild_help.txt 2>&1 || true
head -1 /tmp/mnp_rebuild_help.txt

echo \"=== [2/3] build .deb ===\"
bash \"\$SRC/scripts/make_linux_packages.sh\" \\
  --bin /build/jishi_player \\
  --version $VERSION --sha \"\$SHA\" \\
  --outdir /build/out \\
  --lib-path $PREFIX/lib \\
  --formats deb

echo \"=== [3/3] build AppImage ===\"
export MNP_SHA=\"\$SHA\"
export MNP_DEPS_PREFIX=$PREFIX
export MNP_APPIMAGE_WORK=/build/appimage
export MNP_APPIMAGE_OUTDIR=/build/out
export MNP_APPIMAGETOOL=/build/appimage/appimagetool-x86_64.AppImage
export MNP_APPIMAGE_RUNTIME=/build/appimage/runtime-x86_64
bash \"\$SRC/scripts/make_appimage_linux.sh\" \\
  /build/jishi_player \\
  \"/build/out/MyNextPlayer-\${SHA}-x86_64-jammy.AppImage\"
echo \"=== BUILD_OK ===\"
"

SHA="$(cat "$WORK/SHA")"
DEB="mynextplayer_${VERSION}+${SHA}_amd64.deb"
APP="MyNextPlayer-${SHA}-x86_64-jammy.AppImage"

echo "=== deliver (SHA=$SHA) ==="
install -m 755 "$WORK/jishi_player" "$OUTDIR/jishi_player"
install -m 644 "$WORK/out/$DEB" "$OUTDIR/$DEB"
install -m 755 "$WORK/out/$APP" "$OUTDIR/$APP"
( cd "$OUTDIR" && sha256sum jishi_player "$DEB" "$APP" > SHA256SUMS.txt )

# 逐项验证：三份产物内二进制哈希一致、均可运行、校验清单通过
echo "=== verify ==="
BIN_HASH="$(sha256sum "$OUTDIR/jishi_player" | cut -d' ' -f1)"
mkdir -p /tmp/mnp-deb-verify
rm -rf /tmp/mnp-deb-verify/*
dpkg-deb -x "$OUTDIR/$DEB" /tmp/mnp-deb-verify
for f in LICENSE.md COPYING.LGPLv2.1; do
  [ -s "/tmp/mnp-deb-verify/usr/share/doc/mynextplayer/ffmpeg/$f" ] || {
    echo "deb 内缺少 FFmpeg 许可证: $f" >&2
    exit 3
  }
done
[ -s /tmp/mnp-deb-verify/usr/share/doc/mynextplayer/libxml2/Copyright ] || {
  echo "deb 内缺少 libxml2 许可证" >&2
  exit 3
}
DEB_HASH="$(sha256sum /tmp/mnp-deb-verify/opt/mynextplayer/bin/jishi_player | cut -d' ' -f1)"
[ "$BIN_HASH" = "$DEB_HASH" ] || { echo "deb 内二进制与裸二进制不一致" >&2; exit 3; }
( cd /tmp/mnp-deb-verify && LD_LIBRARY_PATH=/tmp/mnp-deb-verify/opt/mynextplayer/lib \
    ./opt/mynextplayer/bin/jishi_player --help > /tmp/mnp_deb_help.txt 2>&1 || true )
grep -m1 '^\[Build\]' /tmp/mnp_deb_help.txt
APPIMAGE_EXTRACT_AND_RUN=1 "$OUTDIR/$APP" --help > /tmp/mnp_app_help.txt 2>&1 || true
grep -m1 '^\[Build\]' /tmp/mnp_app_help.txt
mkdir -p /tmp/mnp-app-verify
rm -rf /tmp/mnp-app-verify/*
( cd /tmp/mnp-app-verify && "$OUTDIR/$APP" --appimage-extract >/dev/null 2>&1 )
for f in LICENSE.md COPYING.LGPLv2.1; do
  [ -s "/tmp/mnp-app-verify/squashfs-root/usr/share/licenses/MyNextPlayer/ffmpeg/$f" ] || {
    echo "AppImage 内缺少 FFmpeg 许可证: $f" >&2
    exit 3
  }
done
[ -s /tmp/mnp-app-verify/squashfs-root/usr/share/licenses/MyNextPlayer/libxml2/Copyright ] || {
  echo "AppImage 内缺少 libxml2 许可证" >&2
  exit 3
}
( cd "$OUTDIR" && sha256sum -c SHA256SUMS.txt )
rm -rf /tmp/mnp-deb-verify /tmp/mnp-app-verify /tmp/mnp_deb_help.txt /tmp/mnp_app_help.txt /tmp/mnp_rebuild_help.txt

printf '\n[rebuild] 产物：\n'
ls -la "$OUTDIR"
printf '\n[rebuild] OK  head=%s\n' "$SHA"
