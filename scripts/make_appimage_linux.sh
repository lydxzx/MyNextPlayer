#!/bin/bash
# 生成 Linux AppImage 分发包。
# 依赖策略：直接捆绑构建机 ldd 出的共享库（glibc/GL/驱动类除外），
# 由 AppRun 通过 LD_LIBRARY_PATH 定位，不改写二进制 RPATH（无需 patchelf）。
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN="${1:-$ROOT/build/dist/player/jishi_player}"
SHA="${MNP_SHA:-$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)}"
WORK="${MNP_APPIMAGE_WORK:-$ROOT/build-cache/appimage}"
OUTDIR="${MNP_APPIMAGE_OUTDIR:-$ROOT/dist-packages}"
OUT="${2:-$OUTDIR/MyNextPlayer-$SHA-x86_64.AppImage}"

[ -x "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 1; }
mkdir -p "$WORK" "$OUTDIR"

# 1) appimagetool（官方 continuous release，单文件 x86_64）
AT="${MNP_APPIMAGETOOL:-$WORK/appimagetool-x86_64.AppImage}"
EXPECTED_SHA="${MNP_APPIMAGETOOL_SHA256:-}"
if [ -n "$EXPECTED_SHA" ] && ! printf '%s' "$EXPECTED_SHA" | grep -Eq '^[0-9a-fA-F]{64}$'; then
  echo "[appimage] MNP_APPIMAGETOOL_SHA256 必须是 64 位十六进制。" >&2
  exit 2
fi
EXPECTED_SHA="$(printf '%s' "$EXPECTED_SHA" | tr 'A-F' 'a-f')"
if [ ! -f "$AT" ]; then
  if [ -z "$EXPECTED_SHA" ]; then
    echo "[appimage] 拒绝下载：必须设置 MNP_APPIMAGETOOL_SHA256。" >&2
    exit 2
  fi
  echo "[appimage] download appimagetool"
  curl -fsSL -m 180 -o "$AT.download" \
    https://github.com/AppImage/appimagetool/releases/download/continuous/appimagetool-x86_64.AppImage
  ACTUAL_SHA="$(sha256sum "$AT.download" | awk '{print $1}')"
  if [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
    rm -f "$AT.download"
    echo "[appimage] appimagetool SHA256 mismatch" >&2
    exit 1
  fi
  mv "$AT.download" "$AT"
fi
if [ -n "$EXPECTED_SHA" ]; then
  ACTUAL_SHA="$(sha256sum "$AT" | awk '{print $1}')"
  if [ "$ACTUAL_SHA" != "$EXPECTED_SHA" ]; then
    echo "[appimage] cached appimagetool SHA256 mismatch" >&2
    exit 1
  fi
fi
ATROOT="$WORK/appimagetool-root"
if [ ! -d "$ATROOT/squashfs-root/usr/bin" ]; then
  rm -rf "$ATROOT"; mkdir -p "$ATROOT"
  chmod +x "$AT"
  ( cd "$ATROOT" && "$AT" --appimage-extract >/dev/null 2>&1 )
fi

# 2) AppDir 骨架
APPDIR="$WORK/AppDir"
rm -rf "$APPDIR"
mkdir -p "$APPDIR/usr/bin" \
         "$APPDIR/usr/lib" \
         "$APPDIR/usr/share/applications" \
         "$APPDIR/usr/share/licenses/MyNextPlayer"

cp "$BIN" "$APPDIR/usr/bin/jishi_player"
chmod +x "$APPDIR/usr/bin/jishi_player"
cp "$ROOT/LICENSE" "$ROOT/THIRD_PARTY_NOTICES.md" "$ROOT/assets/fonts/LICENSE-DejaVu.txt" \
   "$APPDIR/usr/share/licenses/MyNextPlayer/"
DEPS_PREFIX="${MNP_DEPS_PREFIX:-/opt/mnp}"
FFMPEG_LICENSE_DIR="$DEPS_PREFIX/share/doc/ffmpeg"
for f in LICENSE.md COPYING.LGPLv2.1; do
  [ -s "$FFMPEG_LICENSE_DIR/$f" ] || {
    echo "[appimage] missing FFmpeg license: $FFMPEG_LICENSE_DIR/$f" >&2
    exit 6
  }
done
mkdir -p "$APPDIR/usr/share/licenses/MyNextPlayer/ffmpeg"
install -m 644 "$FFMPEG_LICENSE_DIR/LICENSE.md" \
               "$FFMPEG_LICENSE_DIR/COPYING.LGPLv2.1" \
               "$APPDIR/usr/share/licenses/MyNextPlayer/ffmpeg/"
for f in LICENSE.md COPYING.LGPLv2.1; do
  [ -s "$APPDIR/usr/share/licenses/MyNextPlayer/ffmpeg/$f" ] || {
    echo "[appimage] FFmpeg license missing after staging: $f" >&2
    exit 6
  }
done
[ -s "$DEPS_PREFIX/share/doc/libxml2/Copyright" ] || {
  echo "[appimage] missing libxml2 license: $DEPS_PREFIX/share/doc/libxml2/Copyright" >&2
  exit 6
}
mkdir -p "$APPDIR/usr/share/licenses/MyNextPlayer/libxml2"
install -m 644 "$DEPS_PREFIX/share/doc/libxml2/Copyright" \
  "$APPDIR/usr/share/licenses/MyNextPlayer/libxml2/Copyright"

# 3) 图标：仓库 assets/icons 里每档都是从 2048 原图独立重采样的位图，
#    直接装进 hicolor 对应目录（AppImage 根图标用 256 档）
for s in 16 24 32 48 64 128 256; do
  mkdir -p "$APPDIR/usr/share/icons/hicolor/${s}x${s}/apps"
  cp "$ROOT/assets/icons/jishi_player_${s}.png" \
     "$APPDIR/usr/share/icons/hicolor/${s}x${s}/apps/jishi_player.png"
done
cp "$ROOT/assets/icons/jishi_player_256.png" "$APPDIR/jishi_player.png"
# .DirIcon 写成实体文件：部分文件管理器的 AppImage 图标读取器不跟随符号链接。
cp "$ROOT/assets/icons/jishi_player_256.png" "$APPDIR/.DirIcon"

# 4) .desktop：%F 支持把文件/多个文件拖到图标上
cat > "$APPDIR/jishi_player.desktop" <<'EOF'
[Desktop Entry]
Type=Application
Name=MyNextPlayer
Comment=轻量视频播放器
Exec=jishi_player %F
Icon=jishi_player
Terminal=false
Categories=AudioVideo;Video;Player;
MimeType=video/mp4;video/x-matroska;video/webm;video/quicktime;video/x-msvideo;video/mpeg;audio/mpeg;audio/flac;audio/ogg;audio/x-wav;application/x-mpegURL;application/vnd.apple.mpegurl;
StartupNotify=false
EOF
cp "$APPDIR/jishi_player.desktop" "$APPDIR/usr/share/applications/jishi_player.desktop"

# 5) 捆绑共享库（不捆 glibc / GL / 显卡驱动侧库）
# ldd 必须优先解析构建前缀：否则会把构建机系统的旧 libva 等当成依赖拷进包，
# 私有化的新版本反而不会被带上。
: "${MNP_DEPS_PREFIX:=/opt/mnp}"
export LD_LIBRARY_PATH="$MNP_DEPS_PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
EXCLUDE='^(ld-linux|libc\.so|libm\.so|libmvec\.so|libpthread\.so|libdl\.so|librt\.so|libresolv\.so|libnss_|libGL\.so|libGLX\.so|libGLESv2\.so|libGLdispatch\.so|libOpenGL\.so|libEGL\.so|libdrm\.so|libgbm\.so|libvulkan\.so)'
ldd "$BIN" | awk '/=>/{print $3}' | sort -u | while read -r f; do
  [ -f "$f" ] || continue
  b="$(basename "$f")"
  if echo "$b" | grep -Eq "$EXCLUDE"; then continue; fi
  cp -L "$f" "$APPDIR/usr/lib/$b"
done

# libva 的 X11 display 后端由 libva 运行时 dlopen，不在 ldd 闭包里，需显式带上
lvx11="$(readlink -f "$MNP_DEPS_PREFIX/lib/libva-x11.so.2" 2>/dev/null || true)"
if [ -n "$lvx11" ] && [ -f "$lvx11" ]; then
  cp -L "$lvx11" "$APPDIR/usr/lib/$(basename "$lvx11")"
  ln -sf "$(basename "$lvx11")" "$APPDIR/usr/lib/libva-x11.so.2"
fi

# 6) AppRun：$APPDIR 定位库，再 exec 真正的二进制
cat > "$APPDIR/AppRun" <<'EOF'
#!/bin/sh
HERE="$(dirname "$(readlink -f "$0")")"
export LD_LIBRARY_PATH="$HERE/usr/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
# 随包不自带 fontconfig 配置文本，委托发行版配置（引导窗提示/字幕字体需要）
if [ -r /etc/fonts/fonts.conf ]; then
  FONTCONFIG_FILE=/etc/fonts/fonts.conf
  export FONTCONFIG_FILE
fi
# libva 随包私有，但厂商驱动由目标机提供：私有 libva 的默认搜索目录是构建
# 前缀，这里显式指向发行版驱动目录（调用方已设置时以其为准）。
if [ -z "${LIBVA_DRIVERS_PATH:-}" ] && [ -d /usr/lib/x86_64-linux-gnu/dri ]; then
  LIBVA_DRIVERS_PATH=/usr/lib/x86_64-linux-gnu/dri
  export LIBVA_DRIVERS_PATH
fi
exec "$HERE/usr/bin/jishi_player" "$@"
EOF
chmod +x "$APPDIR/AppRun"

# 7) 打包
export ARCH=x86_64
export APPDIR="$ATROOT/squashfs-root"
export LD_LIBRARY_PATH="$APPDIR/usr/lib"
rm -f "$OUT"
# 离线环境（无网下载 runtime）时用 MNP_APPIMAGE_RUNTIME 指到本地 runtime-x86_64：
# appimagetool 默认会去 GitHub 取 runtime，取不到则整包失败。
RUNTIME="${MNP_APPIMAGE_RUNTIME:-}"
if [ -n "$RUNTIME" ]; then
  "$APPDIR/AppRun" --runtime-file "$RUNTIME" "$WORK/AppDir" "$OUT"
else
  "$APPDIR/AppRun" "$WORK/AppDir" "$OUT"
fi
VERIFY_DIR="$WORK/appimage-verify"
rm -rf "$VERIFY_DIR"
mkdir -p "$VERIFY_DIR"
( cd "$VERIFY_DIR" && "$OUT" --appimage-extract >/dev/null 2>&1 )
for f in LICENSE.md COPYING.LGPLv2.1; do
  [ -s "$VERIFY_DIR/squashfs-root/usr/share/licenses/MyNextPlayer/ffmpeg/$f" ] || {
    echo "[appimage] FFmpeg license missing from package: $f" >&2
    exit 6
  }
done
[ -s "$VERIFY_DIR/squashfs-root/usr/share/licenses/MyNextPlayer/libxml2/Copyright" ] || {
  echo "[appimage] libxml2 license missing from package" >&2
  exit 6
}
rm -rf "$VERIFY_DIR"
echo "APPIMAGE=$OUT"
echo "APPIMAGE_BYTES=$(stat -c %s "$OUT")"
