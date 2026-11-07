# 第三方组件声明（THIRD_PARTY_NOTICES）

本项目整体以 **GPL-3.0** 发布（见 `LICENSE`）。原因：Windows 发行版链接了 BtbN 的
`ffmpeg-n9.0-latest-win64-gpl-shared-9.0`，其构建配置包含 `--enable-gpl --enable-version3`
以及 `--enable-libx264 --enable-libx265 --enable-libxvid`，属于 GPLv3 组件；不含 `--enable-nonfree`。

| 组件 | 版本 | 许可证 | 来源 | 随包形态 |
|---|---|---|---|---|
| FFmpeg | 9.0（`n9.0.2-28-g669f5ab083-20261017`） | GPLv3 | https://ffmpeg.org/ · https://github.com/BtbN/FFmpeg-Builds | Windows：`third_party/ffmpeg-win/**/bin/*.dll`（shared）；源码由 `scripts/fetch_ffmpeg_win.sh` 获取的同一包内 `LICENSE.txt` 覆盖 |
| libass | 0.17.3 | ISC | https://github.com/libass/libass | Linux 静态 `.a`；Windows 由 vcpkg 静态链接 |
| Fontconfig | 2.17.1 | MIT 风格 | https://gitlab.freedesktop.org/fontconfig/fontconfig | Linux 静态 `.a` + `etc/` + `share/` |
| HarfBuzz | 10.2.0 | MIT | https://github.com/harfbuzz/harfbuzz | Linux 静态 `.a` |
| FreeType | 2.13.2 | FTL / GPLv2 双许可 | https://gitlab.freedesktop.org/freetype/freetype | Linux 静态 `.a` |
| FriBidi | 1.0.16 | LGPL-2.1+ | https://github.com/fribidi/fribidi | Linux 静态 `.a` |
| Khronos GL 头 | glext/wglext/glxext | Khronos/MIT 风格 | https://registry.khronos.org/OpenGL/ | 头文件（`third_party/GL`） |
| Khronos KHR 头 | khrplatform.h | Apache-2.0/MIT 风格 | https://registry.khronos.org/ | 头文件（`third_party/KHR`） |
| DejaVu Serif | 2.37 | Bitstream Vera | https://dejavu-fonts.github.io/ | `assets/fonts/DejaVuSerif.ttf` |
| SDL2 | 系统/vcpkg | zlib | https://www.libsdl.org/ | 动态/静态系统库 |
| Vulkan Loader/Headers | 系统/vcpkg | Apache-2.0 | https://www.vulkan.org/ | 动态/静态系统库 |
| zlib / expat / bzip2 / libpng / brotli | 系统 | zlib / MIT / BSD / libpng / MIT | 各自官网 | Linux 链接 `third_party/*.a` 的传递依赖 |

## FFmpeg Windows 构建配置证据

`third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/bin/ffmpeg.exe -version` 输出：

```
ffmpeg version n9.0.2-28-g669f5ab083-20261017
configuration: ... --enable-gpl --enable-version3 --enable-shared --enable-libx264
               --enable-libx265 --enable-libxvid ... （无 --enable-nonfree）
```

即：GPLv3、动态链接（DLL），并静态编入了 libass/fontconfig/harfbuzz/freetype/fribidi
等依赖。因此分发的 Windows 可执行文件与 DLL 受 GPLv3 约束。

## 义务与合规说明

1. **提供源码**：本项目源码即公开仓库；FFmpeg 源码可通过
   `https://ffmpeg.org/download.html` 或 BtbN 构建仓库获取，构建配置见上。
2. **保留声明**：发布 `dist/` 时必须随附 `LICENSE`、本文件以及
   `third_party/ffmpeg-win/**/LICENSE.txt`。
3. **LGPL 组件（FriBidi）**：以 GPL-3.0 整体发布并提供完整源码，满足 LGPL-2.1+
   关于源码可得性与重新链接的要求；如需单独替换 FriBidi，可按
   `third_party_libs.cmake` 的路径替换对应 `.a` 后重建。
4. **字体**：`assets/fonts/` 内附 Bitstream Vera 许可证文本，随二进制内嵌字体时保留该声明。
5. **校验**：Windows FFmpeg 预编译包固定使用
   `ffmpeg-win64.zip`，SHA256：
   `0FD38515F7DD366980DC49CEAFECE254F21257445DC754CDDE2FB4F525E3C0E7`
   （由 `scripts/fetch_ffmpeg_win.sh` 强制校验；上游若更新导致校验失败，会拒绝构建而不是静默换包）。
