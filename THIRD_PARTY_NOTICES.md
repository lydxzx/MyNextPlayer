# 第三方组件声明（THIRD_PARTY_NOTICES）

本项目整体以 **GPL-3.0** 发布（见 `LICENSE`）。原因：Windows 发行版链接了 BtbN 的
`ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0`（合并进仓库内的
`third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/`），其构建配置包含
`--enable-gpl --enable-version3` 以及 `--enable-libx264 --enable-libx265 --enable-libxvid`，
属于 GPLv3 组件；不含 `--enable-nonfree`。

| 组件 | 版本 | 许可证 | 来源 | 随包形态 |
|---|---|---|---|---|
| FFmpeg | 9.0（`n9.0.2-48-gd4070a14ce`，BtbN autobuild-2026-11-07-12-47） | GPLv3 | https://ffmpeg.org/ · https://github.com/BtbN/FFmpeg-Builds | Windows：`third_party/ffmpeg-win/**/bin/*.dll`（shared）；源码由 `scripts/fetch_ffmpeg_win.sh` 获取的同一包内 `LICENSE.txt` 覆盖 |
| libxml2 | 2.13.4 | MIT | https://gitlab.gnome.org/GNOME/libxml2 | Linux 源码编为共享库，供 FFmpeg DASH demuxer 解析 MPD |
| libass | 0.17.5 | ISC | https://github.com/libass/libass | Linux 源码编为共享库；Windows 由 vcpkg 静态链接 |
| Fontconfig | 2.18.3 | MIT 风格 | https://gitlab.freedesktop.org/fontconfig/fontconfig | Linux 源码编为共享库；Windows 由 vcpkg 静态链接 |
| HarfBuzz | 15.1.0 | MIT | https://github.com/harfbuzz/harfbuzz | Linux 源码编为共享库；Windows 由 vcpkg 静态链接 |
| FreeType | 2.15.0 | FTL / GPLv2 双许可 | https://gitlab.freedesktop.org/freetype/freetype | Linux 源码编为共享库；Windows 由 vcpkg 静态链接 |
| FriBidi | 1.0.18 | LGPL-2.1+ | https://github.com/fribidi/fribidi | Linux 源码编为共享库；Windows 由 vcpkg 静态链接 |
| Khronos GL 头 | glext/wglext/glxext | Khronos/MIT 风格 | https://registry.khronos.org/OpenGL/ | 头文件（`third_party/GL`） |
| Khronos KHR 头 | khrplatform.h | Apache-2.0/MIT 风格 | https://registry.khronos.org/ | 头文件（`third_party/KHR`） |
| DejaVu Serif | 2.37 | Bitstream Vera | https://dejavu-fonts.github.io/ | 构建期由 `cmake/embed_font.py` 编成字节数组**写进可执行文件**（运行时不随包分发字体文件）；许可证文本 `assets/fonts/LICENSE-DejaVu.txt` |
| SDL2 | 系统/vcpkg | zlib | https://www.libsdl.org/ | 动态/静态系统库 |
| Vulkan Loader/Headers | 系统/vcpkg | Apache-2.0 | https://www.vulkan.org/ | 动态/静态系统库 |
| zlib / expat / bzip2 / libpng / brotli | 见 docs/BUILD.md 实测表 | zlib / MIT / BSD / libpng / MIT | 各自官网 | Linux 从 `MNP_DEPS_PREFIX` 共享库链接 |

## FFmpeg Windows 构建配置证据

`third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/bin/ffmpeg.exe -version` 输出：

```
ffmpeg version n9.0.2-48-gd4070a14ce-20261107
configuration: ... --enable-gpl --enable-version3 --enable-shared --enable-libx264
               --enable-libx265 --enable-libxvid ... （无 --enable-nonfree）
```

（完整 configuration 中与许可相关的开关：`--enable-gpl`、`--enable-version3`、
`--enable-libx264`、`--enable-libx265`、`--enable-libxvid`；未见 `--enable-nonfree`。）

即：GPLv3、动态链接（DLL），并静态编入了 libass/fontconfig/harfbuzz/freetype/fribidi
等依赖。因此分发的 Windows 可执行文件与 DLL 受 GPLv3 约束。

## 义务与合规说明

1. **提供源码**：本项目源码即公开仓库；FFmpeg 源码可通过
   `https://ffmpeg.org/download.html` 或 BtbN 构建仓库获取，构建配置见上。
2. **保留声明**：发布 `dist/` 时必须随附 `LICENSE`、本文件以及 FFmpeg 对应许可证
   （Windows shared 包 `LICENSE.txt`；Linux `FFmpeg-LICENSE.md` 与 `FFmpeg-COPYING.LGPLv2.1`）。
3. **LGPL 组件（FriBidi）**：以 GPL-3.0 整体发布并提供完整源码，满足 LGPL-2.1+
   关于源码可得性与重新链接的要求；如需单独替换 FriBidi，可按
   `third_party_libs.cmake` 的 Linux 共享库路径替换后重建。
4. **字体**：`assets/fonts/` 内附 Bitstream Vera 许可证文本，随二进制内嵌字体时保留该声明。
5. **校验**：Windows FFmpeg 预编译包固定使用不可变 autobuild 标签
   `autobuild-2026-11-07-12-47` 的
   `ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0.zip`，SHA256：
   `43F3DA864A1BDFC89926FA250183593C301CED599F22AD5BFCB3D18D45CAEB3F`
   （由 `scripts/fetch_ffmpeg_win.sh` 强制校验；上游若更新导致校验失败，会拒绝构建而不是静默换包）。
