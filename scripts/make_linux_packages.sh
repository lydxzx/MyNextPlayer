#!/bin/bash
# =============================================================================
# Linux 原生分发包：.deb / 免安装 .tar.gz（具备 rpmbuild 时另出 .rpm）
#
# 依赖策略（与 AppImage 一致的"自带库"原则）
#   * 全部非 glibc 依赖私有化到 /opt/mynextplayer/lib：FFmpeg 各库、libass、
#     freetype、harfbuzz、fribidi、fontconfig、expat、SDL2、dav1d、libpng、
#     zlib、brotli、xz、bz2、OpenSSL、libpulse、libX11/Xft/Xrender 等。
#     运行时由启动包装 /usr/bin/mynextplayer 把私有目录放到 LD_LIBRARY_PATH
#     最前面，目标机不需要预装这些库。
#   * 不能安全私有化的按惯例走 Depends：glibc（libc6 >= 2.35，本构建基线
#     jammy）、libgcc-s1、libstdc++6；GL/Vulkan 是显卡驱动侧接口（libglvnd
#     与 ICD 必须和目标机驱动匹配），同样不私有化，声明 libgl1 / libglx0 /
#     libopengl0 / libvulkan1。
#   * 字体已由 cmake/embed_font.py 构建期嵌入二进制，图标取 assets/icons
#     各档位图，包内不再安装任何字体文件，不依赖系统字体资源。
#
# 用法（一条命令出全部格式）
#   bash scripts/make_linux_packages.sh \
#       --bin build/dist/player/jishi_player \
#       --version 1.0.0 --sha 1a2b3c4 --formats all
#
# 参数
#   --bin PATH      输入二进制（必需）
#   --version STR   版本号（默认 1.0.0）
#   --sha STR       短提交号（默认 git rev-parse --short HEAD）
#   --outdir DIR    产物目录（默认 <repo>/dist-packages）
#   --lib-path DIR  私有库来源目录（默认 $MNP_DEPS_PREFIX/lib 或 /opt/mnp/lib）
#   --glibc-floor V 声明的 glibc 下界（默认 2.35，即 jammy 基线）；二进制实际
#                   要求高于它时直接报错，避免打出 Depends 不实的包
#   --formats LIST  deb / tar.gz / rpm 逗号组合，或 all（默认 all）；
#                   none = 只做暂存布局、不产出任何包（校验依赖闭包用）
#   --list-libs     只打印依赖分类（私有化 / 走 Depends），不产出任何包
#
# 依赖工具：dpkg-deb（deb）、tar（tar.gz）、rpmbuild（rpm，缺失则跳过该格式）
# =============================================================================
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BIN=""
VERSION="1.0.0"
SHA=""
OUTDIR="$ROOT/dist-packages"
LIB_PATH="${MNP_DEPS_PREFIX:-/opt/mnp}/lib"
GLIBC_FLOOR="2.35"
FORMATS="all"
LIST_ONLY=0

while [ $# -gt 0 ]; do
    case "$1" in
        --bin) BIN="${2:?}"; shift 2 ;;
        --version) VERSION="${2:?}"; shift 2 ;;
        --sha) SHA="${2:?}"; shift 2 ;;
        --outdir) OUTDIR="${2:?}"; shift 2 ;;
        --lib-path) LIB_PATH="${2:?}"; shift 2 ;;
        --glibc-floor) GLIBC_FLOOR="${2:?}"; shift 2 ;;
        --formats) FORMATS="${2:?}"; shift 2 ;;
        --list-libs) LIST_ONLY=1; shift ;;
        -h|--help) sed -n '2,30p' "$0"; exit 0 ;;
        *) echo "unknown arg: $1" >&2; exit 2 ;;
    esac
done

DEPS_PREFIX="$(dirname "$LIB_PATH")"
[ -n "$BIN" ] || { echo "--bin is required" >&2; exit 2; }
[ -f "$BIN" ] || { echo "binary not found: $BIN" >&2; exit 2; }
[ -n "$SHA" ] || SHA="$(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null || echo unknown)"

# glibc 家族 + libgcc_s/libstdc++ + 显卡驱动侧库：不进私有目录
EXCLUDE='^(ld-linux|libc\.so|libm\.so|libmvec\.so|libpthread\.so|libdl\.so|librt\.so|libresolv\.so|libnss_|libstdc\+\+\.so|libgcc_s\.so|libGLX\.so|libOpenGL\.so|libGL\.so|libEGL\.so|libGLdispatch\.so|libvulkan\.so|libdrm\.so|libgbm\.so)'

echo "[pkg] binary : $BIN"
echo "[pkg] version: $VERSION+$SHA"
echo "[pkg] libsrc : $LIB_PATH"

[ -d "$LIB_PATH" ] || { echo "private lib source not found: $LIB_PATH" >&2; exit 2; }

# 完整依赖闭包：ldd 一次给出全部传递依赖；私有前缀排在最前，同名库优先取私有版本
LDD_ENV=(env "LD_LIBRARY_PATH=$LIB_PATH${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}")
CLOSURE="$("${LDD_ENV[@]}" ldd "$BIN" | awk '/=>/ && $3 ~ /^\// { print $3 }' | sort -u)"
[ -n "$CLOSURE" ] || { echo "ldd produced no dependencies" >&2; exit 3; }

MISSING="$("${LDD_ENV[@]}" ldd "$BIN" | awk '/=> not found/ { print $1 }')"
[ -z "$MISSING" ] || { echo "unresolved dependencies:" >&2; echo "$MISSING" >&2; exit 3; }

# glibc 下界校验：Depends 里写的是 GLIBC_FLOOR，二进制实际要求更高就说明它
# 不是在基线环境里编的（例如在宿主新 glibc 上直接编译），此时必须报错，
# 否则打出的包在声明的最低系统上起不来。
if command -v objdump >/dev/null; then
    REQ_GLIBC="$(objdump -T "$BIN" 2>/dev/null | grep -o 'GLIBC_[0-9][0-9.]*' \
                 | sort -uV | tail -1 | sed 's/GLIBC_//')"
    echo "[pkg] glibc req : ${REQ_GLIBC:-none} (陈述下界 $GLIBC_FLOOR)"
    if [ -n "${REQ_GLIBC:-}" ] && \
       [ "$(printf '%s\n%s\n' "$GLIBC_FLOOR" "$REQ_GLIBC" | sort -V | tail -1)" != "$GLIBC_FLOOR" ]; then
        echo "[pkg] ERROR: 二进制要求 glibc $REQ_GLIBC，高于声明的 $GLIBC_FLOOR。" >&2
        echo "        请在基线环境（jammy chroot）内重新构建，或用 --glibc-floor $REQ_GLIBC 明确抬升声明。" >&2
        exit 5
    fi
fi

PRIVATE="$(printf '%s\n' "$CLOSURE" | while read -r f; do
    b="$(basename "$f")"
    echo "$b" | grep -Eq "$EXCLUDE" || echo "$f"
done)"
EXCLUDED="$(printf '%s\n' "$CLOSURE" | while read -r f; do
    b="$(basename "$f")"
    echo "$b" | grep -Eq "$EXCLUDE" && echo "$b" || true
done)"

if [ "$LIST_ONLY" = "1" ]; then
    echo "== 私有化（随包进 /opt/mynextplayer/lib） =="
    printf '%s\n' "$PRIVATE" | sed 's|.*/||' | sort
    echo "== 走 Depends / 目标机系统库 =="
    printf '%s\n' "$EXCLUDED" | sort
    echo "PRIVATE_COUNT=$(printf '%s\n' "$PRIVATE" | grep -c . || true)"
    exit 0
fi

# 格式归一化：all / 逗号或空格分隔；接受 tar、tgz 作为 tar.gz 别名
normalize_formats() {
    local list="$1" out="" it
    [ "$list" = "all" ] && list="deb,rpm,tar.gz"
    list="${list// /,}"
    IFS=',' read -r -a _items <<< "$list"
    for it in "${_items[@]}"; do
        case "$it" in
            ""|all|none) ;;
            deb)  out="$out,deb" ;;
            rpm)  out="$out,rpm" ;;
            tar|tgz|targz|tar.gz) out="$out,tar.gz" ;;
            *) echo "unknown format: $it" >&2; exit 2 ;;
        esac
    done
    echo "${out#,}"
}
FORMATS="$(normalize_formats "$FORMATS")"

FULLVER="${VERSION}+${SHA}"
NAME="mynextplayer"
INSTALL_DIR="/opt/$NAME"
WORK="${MNP_PKG_WORK:-${TMPDIR:-/tmp}/mnp-pkg-$SHA}"
STAGE="$WORK/stage"
rm -rf "$WORK"
mkdir -p "$STAGE$INSTALL_DIR/bin" "$STAGE$INSTALL_DIR/lib" \
         "$STAGE/usr/bin" "$STAGE/usr/share/applications" \
         "$STAGE/usr/share/doc/$NAME"

# 主程序
install -m 755 "$BIN" "$STAGE$INSTALL_DIR/bin/jishi_player"

# 私有库（install 解引用符号链接，落到 SONAME 文件名）
printf '%s\n' "$PRIVATE" | while read -r f; do
    [ -n "$f" ] || continue
    install -m 644 "$f" "$STAGE$INSTALL_DIR/lib/$(basename "$f")"
done

# libva 的 X11 display 后端由 libva 在运行时 dlopen，不会出现在 ldd 闭包里，
# 必须显式随包，否则 X11 display 方式初始化 VAAPI 时找不到 libva-x11.so.2。
lvx11="$(readlink -f "$LIB_PATH/libva-x11.so.2" 2>/dev/null || true)"
if [ -n "$lvx11" ] && [ -f "$lvx11" ]; then
    install -m 644 "$lvx11" "$STAGE$INSTALL_DIR/lib/$(basename "$lvx11")"
    ln -sf "$(basename "$lvx11")" "$STAGE$INSTALL_DIR/lib/libva-x11.so.2"
fi

# 启动包装：私有目录置于搜索路径最前，其余保持调用方原有设置
cat > "$STAGE/usr/bin/$NAME" <<EOF
#!/bin/sh
LD_LIBRARY_PATH="$INSTALL_DIR/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
# 随包不自带 fontconfig 配置文本，委托发行版配置（引导窗提示/字幕字体需要）
if [ -r /etc/fonts/fonts.conf ]; then
    FONTCONFIG_FILE=/etc/fonts/fonts.conf
    export FONTCONFIG_FILE
fi
# libva 随包私有，但厂商驱动由目标机提供：私有 libva 的默认搜索目录是构建
# 前缀，这里显式指向发行版驱动目录（调用方已设置时以其为准）。
if [ -z "\${LIBVA_DRIVERS_PATH:-}" ] && [ -d /usr/lib/x86_64-linux-gnu/dri ]; then
    LIBVA_DRIVERS_PATH=/usr/lib/x86_64-linux-gnu/dri
    export LIBVA_DRIVERS_PATH
fi
exec "$INSTALL_DIR/bin/jishi_player" "\$@"
EOF
chmod 755 "$STAGE/usr/bin/$NAME"

# 桌面项：Exec 指向包装，%F 支持文件管理器把文件拖到图标上
cat > "$STAGE/usr/share/applications/$NAME.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=MyNextPlayer
Comment=轻量视频播放器
Exec=/usr/bin/$NAME %F
Icon=$NAME
Terminal=false
Categories=AudioVideo;Video;Player;
MimeType=video/mp4;video/x-matroska;video/webm;video/quicktime;video/x-msvideo;video/mpeg;audio/mpeg;audio/flac;audio/ogg;audio/x-wav;application/x-mpegURL;application/vnd.apple.mpegurl;
StartupNotify=false
EOF

# hicolor 七档图标（与 assets/icons 同一批位图，源图不入库）
for s in 16 24 32 48 64 128 256; do
    src="$ROOT/assets/icons/jishi_player_${s}.png"
    [ -f "$src" ] || { echo "missing icon: $src" >&2; exit 4; }
    mkdir -p "$STAGE/usr/share/icons/hicolor/${s}x${s}/apps"
    install -m 644 "$src" "$STAGE/usr/share/icons/hicolor/${s}x${s}/apps/$NAME.png"
done

# 许可证 / GPL 合规：FFmpeg 许可证缺失必须在打包前失败，不能静默出缺证包。
for f in LICENSE THIRD_PARTY_NOTICES.md assets/fonts/LICENSE-DejaVu.txt; do
    install -m 644 "$ROOT/$f" "$STAGE/usr/share/doc/$NAME/$(basename "$f")"
done
FFMPEG_LICENSE_DIR="$DEPS_PREFIX/share/doc/ffmpeg"
for f in LICENSE.md COPYING.LGPLv2.1; do
    [ -s "$FFMPEG_LICENSE_DIR/$f" ] || {
        echo "missing FFmpeg license: $FFMPEG_LICENSE_DIR/$f" >&2
        exit 6
    }
done
install -d "$STAGE/usr/share/doc/$NAME/ffmpeg"
install -m 644 "$FFMPEG_LICENSE_DIR/LICENSE.md" \
               "$FFMPEG_LICENSE_DIR/COPYING.LGPLv2.1" \
               "$STAGE/usr/share/doc/$NAME/ffmpeg/"
for f in LICENSE.md COPYING.LGPLv2.1; do
    [ -s "$STAGE/usr/share/doc/$NAME/ffmpeg/$f" ] || {
        echo "FFmpeg license missing after staging: $f" >&2
        exit 6
    }
done
[ -s "$DEPS_PREFIX/share/doc/libxml2/Copyright" ] || {
    echo "missing libxml2 license: $DEPS_PREFIX/share/doc/libxml2/Copyright" >&2
    exit 6
}
install -d "$STAGE/usr/share/doc/$NAME/libxml2"
install -m 644 "$DEPS_PREFIX/share/doc/libxml2/Copyright" \
    "$STAGE/usr/share/doc/$NAME/libxml2/Copyright"
cat > "$STAGE/usr/share/doc/$NAME/copyright" <<EOF
Format: https://www.debian.org/doc/packaging-manuals/copyright-format/1.0/
Upstream-Name: MyNextPlayer

Files: *
License: GPL-3.0
 本程序以 GPL-3.0 授权，全文见同目录 LICENSE；
 随包第三方组件（FFmpeg GPLv3 等）的许可证与来源见 THIRD_PARTY_NOTICES.md。
EOF

# 包内校验清单（相对安装根，安装后可 cd / && sha256sum -c 复核）
( cd "$STAGE" && find "opt/$NAME" usr/bin usr/share/icons usr/share/applications -type f -print0 \
    | sort -z | xargs -0 sha256sum | sort -k2 > "usr/share/doc/$NAME/SHA256SUMS.txt" )
chmod 644 "$STAGE/usr/share/doc/$NAME/SHA256SUMS.txt"

# Installed-Size 必须只统计载荷（DEBIAN/ 不计入）
INSTALLED_SIZE="$(du -sk "$STAGE" | cut -f1)"

mkdir -p "$STAGE/DEBIAN"
cat > "$STAGE/DEBIAN/control" <<EOF
Package: $NAME
Version: $FULLVER
Architecture: amd64
Maintainer: MyNextPlayer <noreply@mynextplayer.local>
Installed-Size: $INSTALLED_SIZE
Section: video
Priority: optional
Description: 轻量视频播放器（自带私有依赖，无需预装 FFmpeg/libass/SDL2）
 随包携带 FFmpeg、libass、freetype、harfbuzz、fribidi、fontconfig、expat、
 SDL2、dav1d、libpng、zlib、brotli、xz、bz2、OpenSSL、libva 等到 $INSTALL_DIR/lib，
 运行时由 /usr/bin/$NAME 包装定位。仅依赖 glibc（>= $GLIBC_FLOOR）、libgcc-s1、
 libstdc++6 与 GL/Vulkan/VA-API 驱动侧库。
 VA-API 的厂商驱动（iHD/radeonsi）由目标机提供，以便与内核和 GPU 匹配：
 Intel 显卡需 intel-media-va-driver（Deepin 为 intel-media-va-driver-non-free）；
 NVDEC 走 NVIDIA 驱动运行时 dlopen libcuda.so.1，不随包携带 CUDA。
Depends: libc6 (>= $GLIBC_FLOOR), libgcc-s1, libstdc++6, libgl1, libglx0, libopengl0, libvulkan1, libdrm2, intel-media-va-driver | intel-media-va-driver-non-free
EOF

# 文件校验和（dpkg -V / dpkg --verify 可用；路径不带 ./ 前缀）
( cd "$STAGE" && find opt usr -type f -print0 | sort -z | xargs -0 md5sum ) \
    > "$STAGE/DEBIAN/md5sums"

# 安装后刷新桌面项与图标缓存（工具缺失时静默跳过，不影响包安装）
cat > "$STAGE/DEBIAN/postinst" <<EOF
#!/bin/sh
set -e
command -v update-desktop-database >/dev/null 2>&1 && \
    update-desktop-database -q /usr/share/applications || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && \
    gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
exit 0
EOF

# 卸载：remove 由 dpkg 按清单删文件；purge 时兜底清掉私有目录残留
cat > "$STAGE/DEBIAN/postrm" <<EOF
#!/bin/sh
set -e
if [ "\$1" = "remove" ] || [ "\$1" = "purge" ]; then
    command -v update-desktop-database >/dev/null 2>&1 && \
        update-desktop-database -q /usr/share/applications || true
    command -v gtk-update-icon-cache >/dev/null 2>&1 && \
        gtk-update-icon-cache -q -t -f /usr/share/icons/hicolor || true
fi
if [ "\$1" = "purge" ]; then
    rm -rf "$INSTALL_DIR"
fi
exit 0
EOF
chmod 755 "$STAGE/DEBIAN/postinst" "$STAGE/DEBIAN/postrm"

mkdir -p "$OUTDIR"

write_sums() {   # $1=目录 $2=输出文件名
    ( cd "$1" && find . -type f ! -name "$2" -print0 | sort -z | xargs -0 sha256sum ) > "$1/$2"
}

verify_package_ffmpeg_licenses() {
    local package="$1" format="$2" listing f
    case "$format" in
        deb) listing="$(dpkg-deb -c "$package")" ;;
        rpm) listing="$(rpm -qlp "$package")" ;;
        tar.gz) listing="$(tar -tzf "$package")" ;;
        *) echo "unknown package format: $format" >&2; return 1 ;;
    esac
    for f in LICENSE.md COPYING.LGPLv2.1; do
        if ! printf '%s\n' "$listing" | grep -Fq "/ffmpeg/$f"; then
            echo "FFmpeg license missing from $format package: $f" >&2
            return 1
        fi
    done
    if ! printf '%s\n' "$listing" | grep -Fq '/libxml2/Copyright'; then
        echo "libxml2 license missing from $format package" >&2
        return 1
    fi
}

build_deb() {
    command -v dpkg-deb >/dev/null || { echo "[deb] dpkg-deb missing, skipped" >&2; return 1; }
    local out="$OUTDIR/${NAME}_${FULLVER}_amd64.deb"
    dpkg-deb --build --root-owner-group "$STAGE" "$out" >/dev/null
    verify_package_ffmpeg_licenses "$out" deb || return 1
    echo "DEB=$out"
    echo "DEB_BYTES=$(stat -c %s "$out")"
}

build_tarball() {
    local d="$WORK/$NAME-$FULLVER"
    mkdir -p "$d/icons"
    cp -a "$STAGE$INSTALL_DIR" "$d/private"
    install -m 644 "$STAGE/usr/share/applications/$NAME.desktop" "$d/$NAME.desktop"
    for s in 16 24 32 48 64 128 256; do
        install -m 644 "$STAGE/usr/share/icons/hicolor/${s}x${s}/apps/$NAME.png" "$d/icons/${NAME}_${s}.png"
    done
    install -m 644 "$STAGE/usr/share/doc/$NAME/LICENSE" \
                   "$STAGE/usr/share/doc/$NAME/THIRD_PARTY_NOTICES.md" \
                   "$STAGE/usr/share/doc/$NAME/LICENSE-DejaVu.txt" \
                   "$STAGE/usr/share/doc/$NAME/copyright" "$d/"
    cp -a "$STAGE/usr/share/doc/$NAME/ffmpeg" "$d/ffmpeg"
    cp -a "$STAGE/usr/share/doc/$NAME/libxml2" "$d/libxml2"
    cat > "$d/$NAME" <<EOF
#!/bin/sh
HERE="\$(cd "\$(dirname "\$0")" && pwd)"
LD_LIBRARY_PATH="\$HERE/private/lib\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
export LD_LIBRARY_PATH
exec "\$HERE/private/bin/jishi_player" "\$@"
EOF
    chmod 755 "$d/$NAME"
    cat > "$d/README.txt" <<EOF
MyNextPlayer $FULLVER（免安装绿色包）

运行：./$NAME <媒体文件或 URL>
私有依赖：private/lib（FFmpeg/libass/freetype/harfbuzz/fribidi/fontconfig/
expat/SDL2/dav1d/libpng/zlib/brotli/xz/bz2/OpenSSL 等），无需系统预装。
目标机只需 glibc >= $GLIBC_FLOOR、libgcc_s、libstdc++ 与 GL/Vulkan 驱动侧库。
图标：icons/ 七档，桌面项：$NAME.desktop（可按需复制到 ~/.local/share/applications）。
校验：sha256sum -c SHA256SUMS.txt
EOF
    write_sums "$d" SHA256SUMS.txt
    local out="$OUTDIR/${NAME}_${FULLVER}_x86_64.tar.gz"
    tar -C "$WORK" -czf "$out" "$NAME-$FULLVER"
    verify_package_ffmpeg_licenses "$out" tar.gz || return 1
    echo "TAR=$out"
    echo "TAR_BYTES=$(stat -c %s "$out")"
}

build_rpm() {
    if ! command -v rpmbuild >/dev/null; then
        echo "[rpm] rpmbuild missing, skipped (install rpm-build then re-run --formats rpm)" >&2
        return 1
    fi
    local top="$WORK/rpmbuild"
    mkdir -p "$top"/{BUILD,BUILDROOT,RPMS,SOURCES,SPECS,SRPMS}
    # Requires 交给 rpm 的自动依赖生成：按 ELF NEEDED 生成 soname 依赖
    # （libc.so.6(GLIBC_2.35)(64bit)、libGL.so.1()(64bit) 等），比手写包名精确。
    cat > "$top/SPECS/$NAME.spec" <<EOF
Name: $NAME
Version: $VERSION
Release: 1
Summary: 轻量视频播放器（自带私有依赖，无需预装 FFmpeg/libass/SDL2）
License: GPL-3.0-only
BuildArch: x86_64
AutoReqProv: yes

%description
随包携带 FFmpeg、libass、freetype、harfbuzz、fribidi、fontconfig、expat、
SDL2、dav1d、libpng、zlib、brotli、xz、bz2、OpenSSL 等到 $INSTALL_DIR/lib，
运行时由 /usr/bin/$NAME 包装定位。

%install
mkdir -p %{buildroot}
cp -a "$STAGE/opt" %{buildroot}/
mkdir -p %{buildroot}/usr
cp -a "$STAGE/usr/bin" %{buildroot}/usr/
cp -a "$STAGE/usr/share" %{buildroot}/usr/

%files
$INSTALL_DIR
/usr/bin/$NAME
/usr/share/applications/$NAME.desktop
/usr/share/icons/hicolor/*/apps/$NAME.png
/usr/share/doc/$NAME

%postun
if [ "\$1" = 0 ]; then rm -rf $INSTALL_DIR; fi
EOF
    rpmbuild --define "_topdir $top" --define "_binary_payload w9.xzdio" \
             -bb "$top/SPECS/$NAME.spec" >/dev/null
    local built
    # 不用 `| head -1`：本脚本 set -euo pipefail，find 会因 SIGPIPE 让管道 rc=141（Batch 29 同 build_linux_deps 收口）
    built="$(find "$top/RPMS" -name '*.rpm' -print -quit)"
    [ -n "$built" ] || { echo "[rpm] rpmbuild 未产出包" >&2; return 1; }
    local out="$OUTDIR/${NAME}-${FULLVER}-1.x86_64.rpm"
    cp "$built" "$out"
    verify_package_ffmpeg_licenses "$out" rpm || return 1
    echo "RPM=$out"
    echo "RPM_BYTES=$(stat -c %s "$out")"
}

FAIL=0
RFMT="$FORMATS"
IFS=',' read -r -a _fmts <<< "$RFMT"
for f in "${_fmts[@]}"; do
    case "$f" in
        deb) build_deb || FAIL=1 ;;
        tar.gz) build_tarball || FAIL=1 ;;
        rpm) build_rpm || FAIL=1 ;;
    esac
done

echo "[pkg] private libs: $(printf '%s\n' "$PRIVATE" | grep -c . || true)"
echo "[pkg] installed-size: ${INSTALLED_SIZE} KiB"
exit "$FAIL"
