# third_party 依赖清单（MANIFEST）

本目录存放随仓库分发的第三方头文件与库。**只放构建需要的东西**：来源、版本、
构建方式与关键文件 SHA256 记录在此，便于复现与校验。刷新依赖时同步更新本表。

- 校验方法：`sha256sum <文件>`，与本表逐字符比对。
- 许可：各组件许可见各自 `LICENSE*`；对外分发时须随附 FFmpeg 的 `LICENSE.txt`
  （GPLv3）与 libass/fontconfig 等组件的许可声明。

## 1. Windows 共享版 FFmpeg（仅 `-DMNP_STATIC_LIB=OFF`）

| 项 | 值 |
|---|---|
| 路径 | `ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/` |
| 版本 | FFmpeg 9.0（libavcodec 63.1.102 / avformat 63 / avutil 61） |
| 来源 | BtbN FFmpeg-Builds：`win64-gpl-shared`，固定 autobuild 标签（非 latest） |
| 获取 | `bash scripts/fetch_ffmpeg_win.sh`（含 SHA256 校验与解压合并） |
| 构建方式 | 上游预编译，GPL 共享库；仓库只带 `include/` 与 `lib/`，`bin/*.dll` 由脚本补齐 |
| 用途 | Windows 默认已改为静态单文件（见 §6）；仅显式 `-DMNP_STATIC_LIB=OFF` 时链接本包 |

关键文件：

```
adbaf58603310964cce9d0a92e90bb318309d80bb1b05b602ab1101654b4a173  bin/avcodec-63.dll      119067136
b95399beae0fffbb6b8fe55630ddc29e3bdd4ba88cffe37c4ec58fdff6a8af2c  bin/avformat-63.dll      23016448
0f227233ef6a07927b7709307451111cf1f45dcad71a0881462ffb23d6a34fb4  bin/avutil-61.dll         3016704
30f08ee01e2e3003189b282ecab56d2d90f07a5c006ed8a8f9b1b1a64ecbb27b  bin/swscale-10.dll        2332160
552ab0297985ec9308fbb926165fd998de66091b8cfe6d62eb71d03276b61897  bin/swresample-7.dll        734720
```

## 2. Linux 预置 FFmpeg（deepin 打包）——已移除（提交 `1d3cfcb`）

> **状态**：已从仓库删除（153 个文件，64,612,246 字节；其中唯一 blob 22,343,510
> 字节，其余 42,268,736 字节是同一 blob 的三份实体副本）。
>
> **Linux 依赖一律源码获取**：FFmpeg 由 `scripts/build_linux_deps.sh` 从
> `https://ffmpeg.org/releases/ffmpeg-<版本>.tar.xz` 取上游源码，编译到
> `MNP_DEPS_PREFIX`（默认 `/opt/mnp`）；仓库不再保存任何 Linux 预置 FFmpeg 包。
> 依据：本机构建树 `/root/src/ffmpeg-9.0.2/ffbuild/config.log` 记录的 configure
> 行为 `--prefix=/opt/mnp …`，CMake 缓存的 `FFMPEG_INCLUDE_DIRS=/opt/mnp/include`、
> `FFMPEG_LIBRARY_DIRS=/opt/mnp/lib`，与该脚本的获取方式一致。
>
> 移除原因：
> 1. 无任何构建路径引用——`CMakeLists.txt` 的 bundled 分支只认 `third_party/ffmpeg`
>    （本包从不提供该路径），Linux 实际走 pkg-config 解析到 `MNP_DEPS_PREFIX`；
> 2. 版本为 FFmpeg 6.1（libavcodec 60.31.102），与源码编的 9.0.2（63.1.102）
>    差两个主版本，仅作历史遗留；
> 3. 每个 `.so` 以 `.so`/`.so.N`/`.so.N.M` 三份实体文件入库，约 42.27 MB 是重复拷贝。

## 3. Linux 静态库（字幕/字体栈）——已移除（提交 `898de6e`）

> **状态**：已从仓库删除（339 个文件，40,462,211 字节；含 `.gitignore` 调整共
> 340 个文件变更）。Linux 依赖不再来自本目录，改由 `MNP_DEPS_PREFIX`（默认
> `/opt/mnp`）下 `scripts/build_linux_deps.sh` 源码编译的共享库提供，见
> `docs/BUILD.md` 第 2 节。
>
> 移除原因：
> 1. 归档是在高版本 glibc 机器上编的，里面硬引用了 `__isoc23_strtol` 等
>    glibc 2.38+ 符号，在 2.35 基线上链接失败或运行期崩；
> 2. 版本固定在少数几个老版本（harfbuzz 10.2.0、freetype 2.13.2 等），
>    无法跟随上游安全更新，与"只支持受支持版本"的策略冲突。
>
> 同时移除了只服务于它们的配套文件：各库的 `include/`、`lib/pkgconfig`、
> `lib/cmake`、CMake 外部工程戳记（`src/*-stamp/`、`tmp/`），以及
> `fribidi-cmake/`（`FindFribidi.cmake` 查找辅助，全仓无引用）。

以下为移除前的清单，仅作历史记录（文件已不在仓库中）：

| 组件 | 版本（历史） | 曾用路径 | 构建方式 |
|---|---|---|---|
| libass | 0.17.3（`LIBASS_VERSION=0x01703000`） | `libass/lib/libass.a` | 发行版源码 `./configure --enable-static` |
| harfbuzz | 10.2.0（`HB_VERSION_*`） | `harfbuzz/lib/libharfbuzz.a` | 源码 meson `-Ddefault_library=static` |
| freetype | 2.13.2（`FREETYPE_*`） | `freetype/lib/libfreetype.a` | 源码 `./configure --enable-static` |
| fribidi | 1.0.16（`FRIBIDI_*`） | `fribidi/lib/libfribidi.a` | 源码 autotools 静态编译 |
| fontconfig | 2.17.1（`FC_*`） | `fontconfig/lib/libfontconfig.a` | 源码 autotools 静态编译 |

> **仍保留**：`fontconfig/etc/fonts/`（26 个文件，含 `fonts.conf` 与
> `conf.d/*.conf`）。`bench/` 里的脚本仍以 `FONTCONFIG_FILE` 指向它；与之配套的
> `fontconfig/bin/`、`include/`、`lib/`、`share/`、`var/cache/` 已删除。

## 4. 纯头文件（无二进制、无版本库）

| 路径 | 来源 | 用途 |
|---|---|---|
| `GL/glext.h`、`GL/wglext.h` | Khronos OpenGL Registry | Windows/Linux GL 扩展原型 |
| `KHR/khrplatform.h` | Khronos EGL Registry | Vulkan/EGL 基础类型 |

## 5. 刷新流程

1. 上游下载/编译到临时目录，确认许可与版本；
2. 只保留构建需要的 `include/` 与 `lib/`（Windows 另留 `bin/*.dll`）；
3. 覆盖对应目录，运行 `sha256sum`，把新哈希与版本写入本表；
4. 双平台 `cmake --build` + `ctest` 全绿后提交，并在提交信息里写明版本变化。

## 6. Windows 静态依赖（vcpkg `x64-windows-static-md`，默认构建）

Windows 默认 `MNP_STATIC_LIB=ON`：FFmpeg/OpenSSL 静态链接，产物为单文件 exe。
这些库**不入库**（`avcodec.lib` 约 130MB，超过 GitHub 单文件 100MB 上限），由构建机
通过下列三种方式之一提供（按耗时从短到长）：

1. 构建机已有 vcpkg 安装：`C:/vcpkg/installed/x64-windows-static-md/lib/avcodec.lib`
   存在即可，直接复用；
2. 预编译依赖包：`MNP_STATIC_DEPS_SHA256=<release-sha256> bash scripts/fetch_static_deps_win.sh`
   （GitHub Releases 资产，未提供校验值时拒绝下载；release 侧 7 个 `.lib` + 头文件 + 许可证，约 268MB）；
3. vcpkg 现编（较慢）。

实测版本（与 `docs/BUILD.md` 的“实测版本表”一致）：

| 包 | 版本 | 说明 |
|---|---|---|
| ffmpeg | 9.0.2 | features：`avcodec,avformat,swresample,swscale,openssl,version3` |
| openssl | 3.6.5 | 由 `ffmpeg[openssl]` 带入 |
| sdl2 | 2.32.10（port-version 1） | 窗口/音频/输入 |
| libass | 0.17.5 | 字幕渲染 |
| harfbuzz | 14.5.1（feature `freetype`） | 字幕整形 |
| freetype | 2.14.3（features `brotli,bzip2,png,zlib`） | 字体 |
| fribidi | 1.0.17 | 双向文本 |
| fontconfig | 2.17.1（port-version 2） | 字体匹配 |
| vulkan-headers | 1.4.363.0 | Vulkan 头文件 |
| vulkan-loader | 1.4.357.0 | Vulkan 运行库 |

链接用到的 release 侧静态库（合计约 264.68MB）：`avcodec.lib`（130.04MB）、
`libcrypto.lib`（58.61MB）、`avformat.lib`（48.10MB）、`libssl.lib`（12.38MB）、
`swscale.lib`（7.84MB）、`avutil.lib`（6.79MB）、`swresample.lib`（0.93MB）。

> 不使用 `vcpkg.json` / manifest：其 baseline 解析需要 vcpkg 自身 git 元数据
> （`git show <sha>:versions/baseline.json`），zip 发行版 vcpkg 没有 `.git`，会直接失败。
