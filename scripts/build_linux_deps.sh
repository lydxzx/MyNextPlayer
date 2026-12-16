#!/bin/bash
# 源码编译 Linux 全部第三方依赖到 $MNP_DEPS_PREFIX（默认 /opt/mnp）。
#
# 版本策略：
#   1. 默认版本与 SHA256 同时固定，保证构建可复现并拒绝被替换的归档；
#   2. 需要升级时同时更新 MNP_<LIB>_VERSION 与本脚本中的校验值；
#   3. 只支持当前受支持的版本，缺依赖直接报错。
#
# 基线：本脚本须在目标分发基线的发行版内运行（当前基线 Ubuntu 22.04 /
# glibc 2.35）。基线越老，产物可覆盖的目标机越多，但库版本会被迫变旧；
# 库越新，要求的 glibc 越高。二者只能取一个，当前取"基线 2.35 + 追最新库"。
#
# 用法：
#   sudo bash scripts/build_linux_deps.sh            # 全部编译
#   sudo bash scripts/build_linux_deps.sh sdl2 ffmpeg  # 只编指定项（调试用）
set -euo pipefail

PREFIX="${MNP_DEPS_PREFIX:-/opt/mnp}"
JOBS="${MNP_JOBS:-$(nproc)}"
SRC="${MNP_SRC_DIR:-$PREFIX/src}"
mkdir -p "$SRC" "$PREFIX"
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
export PATH="$PREFIX/bin:$PATH"
export CMAKE_PREFIX_PATH="$PREFIX${CMAKE_PREFIX_PATH:+:$CMAKE_PREFIX_PATH}"
export CPPFLAGS="-I$PREFIX/include${CPPFLAGS:+ $CPPFLAGS}"
export LDFLAGS="-L$PREFIX/lib -Wl,-rpath,$PREFIX/lib${LDFLAGS:+ $LDFLAGS}"

log() { printf '[deps] %s\n' "$*"; }

# GitHub 直连在部分构建机上不可用（TCP 握手 133s 后 curl 28 超时）。
# MNP_GH_PROXY 是前缀式镜像（默认 gh-proxy.com），只重写 github.com 与
# api.github.com；ffmpeg.org / code.videolan.org 等上游保持直连。
GH_PROXY="${MNP_GH_PROXY-https://gh-proxy.com/}"
gh_proxy() {
  case "$1" in
    https://github.com/*|https://api.github.com/*) printf '%s%s\n' "$GH_PROXY" "$1" ;;
    *) printf '%s\n' "$1" ;;
  esac
}

# GitHub 最新 release 的 tag（去掉前缀 v）。失败时返回空，由调用方报错。
gh_tag() {
  local repo="$1"
  # 不用 `| head -1`：本脚本 set -euo pipefail，head 读完首行即关管道会让上游 sed/curl 吃
  # SIGPIPE，整条管道 rc=141 误退。改 `sed -n '1p'`（读完全部输入、不早退）取第一行。
  curl -sSL -m 60 "$(gh_proxy "https://api.github.com/repos/$repo/releases/latest")" \
    | sed -n 's/.*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' \
    | sed -n '1p' \
    | sed 's/^v//'
}

# 下载并解包到 $SRC/<name>，返回目录名（兼容 GitHub archive 与 release tarball 差异）。
fetch() {
  local url="$1" name="$2" expected="$3"
  local f="$SRC/$(basename "$url")"
  [ -f "$f" ] || curl -fSL --retry 3 -m 600 -o "$f" "$(gh_proxy "$url")"
  local actual
  actual="$(sha256sum "$f" | awk '{print $1}')"
  if [ "$actual" != "$expected" ]; then
    rm -f "$f"
    die "$name SHA256 mismatch: expected=$expected actual=$actual"
  fi
  rm -rf "$SRC/$name"
  mkdir -p "$SRC/$name.extract"
  case "$f" in
    *.tar.xz) tar -xJf "$f" -C "$SRC/$name.extract" ;;
    *.tar.bz2) tar -xjf "$f" -C "$SRC/$name.extract" ;;
    *.tar.gz|*.tgz) tar -xzf "$f" -C "$SRC/$name.extract" ;;
    *.zip) unzip -q "$f" -d "$SRC/$name.extract" ;;
    *) echo "unsupported archive: $f" >&2; return 1 ;;
  esac
  local d
  # 不用 `| head -1`：pipefail 下 find 会因 SIGPIPE 使管道 rc=141。`-print -quit` 找到首个即退。
  d="$(find "$SRC/$name.extract" -mindepth 1 -maxdepth 1 -type d -print -quit)"
  [ -n "$d" ] || { echo "解包后找不到目录：$SRC/$name.extract" >&2; return 1; }
  mv "$d" "$SRC/$name"
  rm -rf "$SRC/$name.extract"
  echo "$SRC/$name"
}

need() { command -v "$1" >/dev/null || { echo "缺少工具：$1" >&2; exit 1; }; }

# ------------------------------------------------------- 静默降级拦截
# configure/meson/cmake 在外部库缺失时通常**不报错**，而是把对应能力置 0 后继续
# 构建。历史事故：缺 libbz2-dev 时 FFmpeg 的 bzlib 被静默关闭，产物 libavformat
# 少了 libbz2.so.1.0，此后 Matroska 的 bzip2 压缩轨道不解压、把压缩字节原样当
# 帧数据交出去，播放端只看到花屏/错帧，没有任何一处报错。
# 因此：构建前用真实探测拦住缺依赖，构建后断言能力开关为 1，安装后再用 NEEDED
# 复核产物确实链上了库。任何一项不满足即中止，不做降级构建。
die() { echo "依赖不满足：$*" >&2; exit 1; }

# 真实链接探测：只检查头文件发现不了缺 .so 的情况。
cclink() {
  local what="$1"; shift
  local probe="$SRC/.mnp_probe.c" out="$SRC/.mnp_probe"
  printf 'int main(void) { return 0; }\n' > "$probe"
  if ! "${CC:-cc}" -L"$PREFIX/lib" -Wl,-rpath,"$PREFIX/lib" "$@" "$probe" -o "$out" >/dev/null 2>&1; then
    rm -f "$probe" "$out"
    die "$what 链接探测失败（${CC:-cc} $*；对应 -dev 包未安装）"
  fi
  rm -f "$probe" "$out"
}

require_pkg() {
  local what="$1" mod="$2"
  pkg-config --exists "$mod" 2>/dev/null \
    || die "$what：pkg-config 找不到 $mod（PKG_CONFIG_PATH=$PKG_CONFIG_PATH）"
}

# configure 之后的能力断言：CONFIG_<name> 必须为 1（0 即能力被静默关闭）。
assert_ffmpeg_features() {
  local missing=() n names=""
  for n in "$@"; do
    grep -qE "^#define CONFIG_$n 1$" config.h config_components.h 2>/dev/null || missing+=("$n")
  done
  [ ${#missing[@]} -eq 0 ] && return 0
  for n in "${missing[@]}"; do names="${names:+$names }CONFIG_$n"; done
  echo "FFmpeg 能力断言失败：$names 为 0（外部库缺失时 configure 会静默关闭）" >&2
  return 1
}

# 安装之后复核：开关为 1 不等于真链上，产物必须 NEEDED 对应 soname。
# 依赖名按前缀匹配（soname 的主版本号会随上游升级变化）。
assert_needed() {
  local glob="$1"; shift
  local so need dep names="" f
  # 不用 `ls | head -1`：pipefail 下 ls 吃 SIGPIPE → 管道 rc=141 误退。直接按 glob 展开取首个存在项。
  so=""
  for f in $glob; do
    if [ -e "$f" ]; then so="$f"; break; fi
  done
  [ -n "$so" ] || { echo "产物不存在：$glob" >&2; return 1; }
  need="$(objdump -p "$so" | awk '/NEEDED/{print $2}')"
  for dep in "$@"; do
    printf '%s\n' "$need" | awk -v d="$dep" 'index($0, d) == 1 { found = 1 } END { exit !found }' \
      || names="${names:+$names }$dep"
  done
  [ -z "$names" ] && return 0
  echo "$(basename "$so") 未链接：$names（能力开关为 1 但库没被真正使用）" >&2
  return 1
}

# SDL2 的窗口/音频后端：缺对应 -dev 包时 CMake 只会关掉后端，构建照样成功。
assert_sdl_backends() {
  local cache="$1"; shift
  local missing=() n names=""
  [ -f "$cache" ] || { echo "找不到 $cache" >&2; return 1; }
  for n in "$@"; do
    grep -qE "^$n:BOOL=ON" "$cache" || missing+=("$n")
  done
  [ ${#missing[@]} -eq 0 ] && return 0
  for n in "${missing[@]}"; do names="${names:+$names }$n"; done
  echo "SDL2 后端断言失败：$names 未启用（对应 -dev 包未安装）" >&2
  return 1
}

# ---------------------------------------------------------------- zlib
build_zlib() {
  local v="${MNP_ZLIB_VERSION:-1.4}"
  [ -n "$v" ] || { echo "zlib 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/madler/zlib/releases/download/v$v/zlib-$v.tar.gz" "zlib-$v" "${MNP_ZLIB_SHA256:-02dd159783677a749c04adbdd02b55b8a2bcc7e054f51b76b549199a916ad584}")"
  ( cd "$d" && ./configure --prefix="$PREFIX" && make -j"$JOBS" && make install )
  log "zlib $v"
}

# ---------------------------------------------------------------- libpng
build_libpng() {
  local v="${MNP_LIBPNG_VERSION:-1.6.59}"
  [ -n "$v" ] || { echo "libpng 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/pnggroup/libpng/archive/refs/tags/v$v.tar.gz" "libpng-$v" "${MNP_LIBPNG_SHA256:-2540302a1844ad2b2b501977abecfa850f265f97b78f065a712ab4074a89f5b5}")"
  ( cd "$d" && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
      -DPNG_TESTS=OFF -DPNG_SHARED=ON -DPNG_STATIC=OFF \
      && cmake --build build -j"$JOBS" && cmake --install build )
  log "libpng $v"
}

# ---------------------------------------------------------------- brotli
build_brotli() {
  local v="${MNP_BROTLI_VERSION:-1.2.1}"
  [ -n "$v" ] || { echo "brotli 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/google/brotli/archive/refs/tags/v$v.tar.gz" "brotli-$v" "${MNP_BROTLI_SHA256:-98d35d11a78dc453aebb7d10c3748f3f73ff78c8267c0dc697b8631f67bf7e8f}")"
  ( cd "$d" && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
      -DBROTLI_DISABLE_TESTS=ON \
      && cmake --build build -j"$JOBS" && cmake --install build )
  log "brotli $v"
}

# ---------------------------------------------------------------- xz (liblzma)
build_xz() {
  local v="${MNP_XZ_VERSION:-5.8.4}"
  [ -n "$v" ] || { echo "xz 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/tukaani-project/xz/releases/download/v$v/xz-$v.tar.xz" "xz-$v" "${MNP_XZ_SHA256:-4ce24038fd4221e0d13bc1a2de7a4db56e90b92b3bf75321f6c14be73f65de4b}")"
  ( cd "$d" && ./configure --prefix="$PREFIX" --disable-static --enable-shared \
      --disable-doc --disable-nls --disable-scripts \
      && make -j"$JOBS" && make install )
  log "xz $v"
}

# ---------------------------------------------------------------- expat
build_expat() {
  local v="${MNP_EXPAT_VERSION:-2.10.0}"
  [ -n "$v" ] || { echo "expat 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/libexpat/libexpat/releases/download/R_${v//./_}/expat-$v.tar.xz" "expat-$v" "${MNP_EXPAT_SHA256:-c624ba2998fc65df1163a49641ff3f9ab73138b11641d92c86bee0fb01b1bc7f}")"
  ( cd "$d" && ./configure --prefix="$PREFIX" --disable-static --enable-shared --without-docbook \
      && make -j"$JOBS" && make install )
  log "expat $v"
}

# ---------------------------------------------------------------- freetype
build_freetype() {
  local v="${MNP_FREETYPE_VERSION:-2.15.0}"
  [ -n "$v" ] || { echo "freetype 版本解析失败" >&2; return 1; }
  # GitHub archive 里目录名是 freetype-<tag>，tag 形如 2-15-0
  local d; d="$(fetch "https://github.com/freetype/freetype/archive/refs/tags/VER-${v//./-}.tar.gz" "freetype-$v" "${MNP_FREETYPE_SHA256:-87c7f1f8699b91e89f773f7dcfa505b044e1dae67f62a55d4e29c3afdcac4fb8}")"
  # harfbuzz 由本脚本单独编并后置链接，freetype 侧关闭自带 harfbuzz 以避免重复
  ( cd "$d" && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
      -DFT_DISABLE_HARFBUZZ=TRUE -DBUILD_SHARED_LIBS=ON \
      && cmake --build build -j"$JOBS" && cmake --install build )
  log "freetype $v"
}

# ---------------------------------------------------------------- fribidi
build_fribidi() {
  local v="${MNP_FRIBIDI_VERSION:-1.0.18}"
  [ -n "$v" ] || { echo "fribidi 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/fribidi/fribidi/releases/download/v$v/fribidi-$v.tar.xz" "fribidi-$v" "${MNP_FRIBIDI_SHA256:-1de5e8073d035388b71d0b2d452b1da1f8caeea8a7702997b401fe1b6250727f}")"
  ( cd "$d" && meson setup build --prefix="$PREFIX" --buildtype=release \
      --default-library=shared --libdir=lib -Ddocs=false -Dtests=false \
      && ninja -C build && ninja -C build install )
  log "fribidi $v"
}

# ---------------------------------------------------------------- harfbuzz
build_harfbuzz() {
  local v="${MNP_HARFBUZZ_VERSION:-15.1.0}"
  [ -n "$v" ] || { echo "harfbuzz 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/harfbuzz/harfbuzz/releases/download/$v/harfbuzz-$v.tar.xz" "harfbuzz-$v" "${MNP_HARFBUZZ_SHA256:-0fc7c565443a5f4be7da65ac5ee5bd737d9b158dc908708b7689a0a5796b0c8d}")"
  # 只保留 freetype 后端；glib/gobject/icu/graphite2 全部关闭，避免把 glib 拖进依赖树
  ( cd "$d" && meson setup build --prefix="$PREFIX" --buildtype=release \
      --default-library=shared --libdir=lib \
      -Dglib=disabled -Dgobject=disabled -Dicu=disabled -Dgraphite2=disabled \
      -Dfreetype=enabled -Dtests=disabled -Ddocs=disabled \
      && ninja -C build && ninja -C build install \
      && assert_needed "$PREFIX/lib/libharfbuzz.so.*" libfreetype.so )
  log "harfbuzz $v"
}

# ---------------------------------------------------------------- fontconfig
build_fontconfig() {
  # 官方发行包在 freedesktop.org（fontconfig 的 GitHub 仓库不发 Releases，
  # 走 github .../releases/download 一律 404）；版本可用性实测：
  # 2.16.0/2.15.0 存在，2.17.0 起该目录暂无 tar.xz。
  local v="${MNP_FONTCONFIG_VERSION:-2.16.0}"
  [ -n "$v" ] || { echo "fontconfig 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://www.freedesktop.org/software/fontconfig/release/fontconfig-$v.tar.xz" "fontconfig-$v" "${MNP_FONTCONFIG_SHA256:-6a33dc555cc9ba8b10caf7695878ef134eeb36d0af366041f639b1da9b6ed220}")"
  need meson
  # 强制 expat 后端：jammy 的 libxml2 2.9.13 历史 CVE 多，且不引入 glib
  local mver; mver="$(meson --version)"
  case "$mver" in
    1.[0-9].*|1.10.*) echo "fontconfig $v 需要 meson >= 1.11（当前 $mver）" >&2; return 1 ;;
  esac
  ( cd "$d" && meson setup build --prefix="$PREFIX" --buildtype=release \
      --default-library=shared --libdir=lib \
      -Dxml-backend=expat -Dtests=disabled -Ddoc=disabled \
      -Dtools=enabled -Dcache-build=disabled \
      && ninja -C build && ninja -C build install \
      && assert_needed "$PREFIX/lib/libfontconfig.so.*" libexpat.so )
  log "fontconfig $v"
}

# ---------------------------------------------------------------- libass
build_libass() {
  local v="${MNP_LIBASS_VERSION:-0.17.5}"
  [ -n "$v" ] || { echo "libass 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/libass/libass/releases/download/$v/libass-$v.tar.xz" "libass-$v" "${MNP_LIBASS_SHA256:-2dca25c0e0c837ddf00b52011b3f82cac1e4ddd3ad018227806b0c2288864acc}")"
  ( cd "$d" && meson setup build --prefix="$PREFIX" --buildtype=release \
      --default-library=shared --libdir=lib \
      -Dfontconfig=enabled -Drequire-system-font-provider=true -Dtest=disabled \
      && ninja -C build && ninja -C build install \
      && assert_needed "$PREFIX/lib/libass.so.*" libfontconfig.so libfreetype.so \
         libharfbuzz.so libfribidi.so )
  log "libass $v"
}

# ---------------------------------------------------------------- SDL2
build_sdl2() {
  local v="${MNP_SDL2_VERSION:-2.32.10}"
  [ -n "$v" ] || { echo "SDL2 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://github.com/libsdl-org/SDL/releases/download/release-$v/SDL2-$v.tar.gz" "SDL2-$v" "${MNP_SDL2_SHA256:-5f5993c530f084535c65a6879e9b26ad441169b3e25d789d83287040a9ca5165}")"
  ( cd "$d" && cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_INSTALL_PREFIX="$PREFIX" -DCMAKE_INSTALL_LIBDIR=lib \
      -DSDL_SHARED=ON -DSDL_STATIC=OFF -DSDL_TEST=OFF -DSDL_TESTS=OFF \
      -DSDL_DISABLE_INSTALL_DOCS=ON \
      && cmake --build build -j"$JOBS" && cmake --install build \
      && assert_sdl_backends build/CMakeCache.txt SDL_X11 SDL_WAYLAND SDL_ALSA SDL_PULSEAUDIO )
  log "SDL2 $v"
}

# ---------------------------------------------------------------- OpenSSL
# 只取 3.5 LTS 系列：4.x 是刚发的主版本，FFmpeg 9 兼容性未验证；3.5 仍在支持期。
build_openssl() {
  local v="${MNP_OPENSSL_VERSION:-3.5.9}"
  [ -n "$v" ] || { echo "OpenSSL 版本解析失败" >&2; return 1; }
  case "$v" in
    3.5.*) ;;
    *) echo "OpenSSL 只构建 3.5 LTS 系列（解析到 $v，请用 MNP_OPENSSL_VERSION 指定 3.5.x）" >&2; return 1 ;;
  esac
  local d; d="$(fetch "https://github.com/openssl/openssl/releases/download/openssl-$v/openssl-$v.tar.gz" "openssl-$v" "${MNP_OPENSSL_SHA256:-603f5602e2eef00d77fbd429d34dcd5822bb301757a1bc9cdb24c670f1eb859a}")"
  ( cd "$d" && ./Configure linux-x86_64 --prefix="$PREFIX" --libdir=lib \
      shared no-tests no-docs && make -j"$JOBS" build_libs && make install_dev )
  log "OpenSSL $v"
}

# ---------------------------------------------------------------- dav1d
# AV1 软解后端。上游"最新 release"字段长期停在旧 tag，故取 tags 列表里最高的版本。
build_dav1d() {
  local v="${MNP_DAV1D_VERSION:-1.5.4}"
  [ -n "$v" ] || { echo "dav1d 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://code.videolan.org/videolan/dav1d/-/archive/$v/dav1d-$v.tar.gz" "dav1d-$v" "${MNP_DAV1D_SHA256:-a1d5b63d2d38ec9bd03acf643caa51fa22edd1e89c5a109c4807717216bbec07}")"
  ( cd "$d" && meson setup build --prefix="$PREFIX" --buildtype=release \
      --default-library=shared --libdir=lib \
      -Denable_tools=false -Denable_tests=false \
      && ninja -C build && ninja -C build install )
  log "dav1d $v"
}

# ---------------------------------------------------------------- libva
# 硬解接口层：FFmpeg 的 VAAPI 经 libva 与厂商驱动通信。发行版自带的 libva
# 通常落后于目标机的驱动（新 iHD 要求 libva >= 2.20），因此源码编一份随包
# 分发；厂商驱动（iHD/radeonsi）仍由目标机提供，与内核和 GPU 保持匹配。
build_libva() {
  local v="${MNP_LIBVA_VERSION:-2.22.0}"
  require_pkg "libva 依赖 libdrm" libdrm
  local d; d="$(fetch "https://github.com/intel/libva/releases/download/$v/libva-$v.tar.bz2" "libva-$v" "${MNP_LIBVA_SHA256:-e3da2250654c8d52b3f59f8cb3f3d8e7fb1a2ee64378dbc400fbc5663de7edb8}")"
  # 厂商驱动不随包：默认驱动目录指向目标发行版的 dri，而不是私有前缀
  # （否则 libva 只会在 /opt/mnp/lib/dri 里找驱动，目标机必然找不到）。
  ( cd "$d" && ./configure --prefix="$PREFIX" \
      --with-drivers-path=/usr/lib/x86_64-linux-gnu/dri \
      --enable-x11 --disable-glx \
      --disable-static --enable-shared --disable-docs \
      && make -j"$JOBS" && make install )
  log "libva $v"
}

# ------------------------------------------------------- nv-codec-headers
# NVDEC 只需要 ffnvcodec 头文件：FFmpeg 运行时 dlopen libcuda.so.1，不链接
# CUDA toolkit，因此不把整套 CUDA 放进构建机依赖，包里也不带 NVIDIA 库。
build_ffnvcodec() {
  local v="${MNP_FFNVCODEC_VERSION:-n13.1.15.0}"
  local d; d="$(fetch "https://github.com/FFmpeg/nv-codec-headers/archive/refs/tags/$v.tar.gz" "nv-codec-headers-$v" "${MNP_FFNVCODEC_SHA256:-2255bc74d038b95aa4be30f5f66322c2176acbdb90ada1851db6993536fbeaf7}")"
  ( cd "$d" && make install PREFIX="$PREFIX" )
  log "nv-codec-headers $v"
}

# ---------------------------------------------------------------- libxml2
# FFmpeg 的 DASH demuxer 硬依赖 libxml2；缺它时 configure 会静默关闭 DASH。
build_libxml2() {
  local v="${MNP_LIBXML2_VERSION:-2.13.4}"
  local url="https://github.com/GNOME/libxml2/archive/refs/tags/v$v.tar.gz"
  local d; d="$(fetch "$url" "libxml2-$v" "${MNP_LIBXML2_SHA256:-a8e3bb394654d5001b3afdec1666b656940c514088def4bcc6804c598c7fe0d0}")"
  cmake -S "$d" -B "$d/build" \
      -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$PREFIX" \
      -DBUILD_SHARED_LIBS=ON -DLIBXML2_WITH_PYTHON=OFF \
      -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_PROGRAMS=OFF \
      -DLIBXML2_WITH_HTTP=OFF -DLIBXML2_WITH_ICONV=OFF \
      -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ZLIB=OFF
  cmake --build "$d/build" -j"$JOBS"
  cmake --install "$d/build"
  install -d "$PREFIX/share/doc/libxml2"
  install -m 644 "$d/Copyright" "$PREFIX/share/doc/libxml2/Copyright"
  log "libxml2 $v"
}

# ---------------------------------------------------------------- FFmpeg
# 项目只用 avcodec/avformat/avutil/swscale/swresample：关 avdevice/avfilter 与
# 全部编码器（只保留解码器）。openssl 用于 lavf 的 https（HLS）协议。
build_ffmpeg() {
  # 构建前先挡住缺依赖：这些库缺失时 configure 不会失败，只会把能力静默关成 0。
  cclink "FFmpeg bzlib（Matroska bzip2 压缩轨道）" -lbz2
  cclink "FFmpeg zlib" -lz
  cclink "FFmpeg lzma（TIFF 内的 LZMA 压缩）" -llzma
  cclink "FFmpeg openssl（lavf 的 https/HLS）" -lssl -lcrypto
  # VAAPI 硬解是可选能力：缺 libva 时 configure 只把 CONFIG_VAAPI 置 0，
  # 构建照样成功，产物完全不能硬解且运行时没有任何提示。因此先做真实
  # 链接探测，构建后再断言开关与 NEEDED，绝不接受静默降级的产物。
  cclink "FFmpeg vaapi（Intel/AMD 硬解）" -lva -lva-drm -lva-x11
  require_pkg "FFmpeg vaapi" libva
  require_pkg "FFmpeg vaapi（DRM）" libva-drm
  require_pkg "FFmpeg vaapi（X11）" libva-x11
  require_pkg "FFmpeg ffnvcodec（NVDEC）" ffnvcodec
  require_pkg "FFmpeg libxml2（DASH）" libxml-2.0
  require_pkg "FFmpeg dav1d" dav1d
  require_pkg "FFmpeg libass" libass
  require_pkg "FFmpeg freetype" freetype2
  require_pkg "FFmpeg fontconfig" fontconfig
  require_pkg "FFmpeg harfbuzz" harfbuzz
  require_pkg "FFmpeg fribidi" fribidi
  local v="${MNP_FFMPEG_VERSION:-9.0.2}"
  [ -n "$v" ] || { echo "FFmpeg 版本解析失败" >&2; return 1; }
  local d; d="$(fetch "https://ffmpeg.org/releases/ffmpeg-$v.tar.xz" "ffmpeg-$v" "${MNP_FFMPEG_SHA256:-8c3850283eb25fa026482078a04051e0be17347b09ef81a0849bec15a96e002e}")"
  ( cd "$d" && ./configure \
      --prefix="$PREFIX" \
      --disable-static --enable-shared \
      --disable-programs --disable-doc --disable-debug \
      --disable-avdevice --disable-avfilter \
      --disable-encoders \
      --enable-libass --enable-libfreetype --enable-fontconfig \
      --enable-libharfbuzz --enable-libfribidi \
      --enable-zlib --enable-bzlib --enable-lzma --enable-openssl \
      --enable-libdav1d --enable-vaapi \
      --enable-ffnvcodec --enable-nvdec --enable-libxml2 \
      --extra-cflags="-I$PREFIX/include" \
      --extra-ldflags="-L$PREFIX/lib -Wl,-rpath,$PREFIX/lib" \
      && assert_ffmpeg_features BZLIB ZLIB LZMA OPENSSL LIBDAV1D LIBASS \
         LIBFREETYPE FONTCONFIG LIBHARFBUZZ LIBFRIBIDI LIBDAV1D_DECODER \
         LIBXML2 DASH_DEMUXER HLS_DEMUXER VAAPI FFNVCODEC CUDA NVDEC \
      && make -j"$JOBS" && make install \
      && install -d "$PREFIX/share/doc/ffmpeg" \
      && install -m 644 LICENSE.md "$PREFIX/share/doc/ffmpeg/LICENSE.md" \
      && install -m 644 COPYING.LGPLv2.1 "$PREFIX/share/doc/ffmpeg/COPYING.LGPLv2.1" \
      && assert_needed "$PREFIX/lib/libavformat.so.*" libbz2.so libz.so libssl.so libcrypto.so libxml2.so \
      && assert_needed "$PREFIX/lib/libavcodec.so.*" libdav1d.so liblzma.so libva.so )
  log "FFmpeg $v"
}

ALL=(zlib libpng brotli xz expat freetype fribidi harfbuzz fontconfig libass sdl2 openssl dav1d libva ffnvcodec libxml2 ffmpeg)
# 无参数时必须取全部目标："${@:-}" 在 $# 为 0 时会展开成一个空字符串元素，
# 后续循环把它当目标名，报"未知目标："后直接退出。
if [ $# -eq 0 ]; then
  targets=("${ALL[@]}")
else
  targets=("$@")
fi

for t in "${targets[@]}"; do
  case "$t" in
    zlib|libpng|brotli|xz|expat|freetype|fribidi|harfbuzz|fontconfig|libass|sdl2|openssl|dav1d|libva|ffnvcodec|libxml2|ffmpeg)
      "build_$t" ;;
    *) echo "未知目标：$t（可用：${ALL[*]}）" >&2; exit 2 ;;
  esac
done

log "完成，前缀：$PREFIX"
