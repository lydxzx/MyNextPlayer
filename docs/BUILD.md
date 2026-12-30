# 构建指南（BUILD）

> 目标：clone 后按本文档即可产出 `jishi_player`（播放器）、`dist`（分发目录）与 `sdk`。
> 提交白名单与红线见 `docs/REPO_POLICY.md`。测试目标默认关闭（`MNP_BUILD_TESTS=OFF`）。
> 当前仓库包含 `tests/`；发布的源码镜像不含 `tests/`，因此从镜像构建时不要加 `-DMNP_BUILD_TESTS=ON`。

## 0. 共同前置

- CMake ≥ 3.15（推荐 3.25+）
- C++17 编译器（Windows: MSVC 19.4x / VS2022 BuildTools；Linux: GCC 11+ 或 Clang 14+）
- Python 3（**构建必需**：`cmake/embed_font.py` 在构建期把 OSD 图标字体编成字节数组
  编进二进制；缺失时 configure 直接 `FATAL_ERROR`，不再回退 `fonts/` 或系统字体。
  Linux 打 AppImage 的脚本另使用 `sha256sum`、`curl` 与 AppImage 工具链）
- 约 3 GB 磁盘（依赖 + 构建产物）
- Windows：vcpkg 已 bootstrap 到 `C:/vcpkg`（`scripts/setup_windows_deps.sh` 的前置条件）；验证用的
  `dumpbin` 只在 VS2022 开发者命令行（`vcvars64`）里可用，普通 PowerShell 没有
- Linux：`curl` 以及 `unzip` 或 `python3`（下载的预编译包要靠它们解压）；目标机运行 AppImage 需要 FUSE2

## 0.1 版本策略

本项目只支持**下表列出的精确版本**，不承诺"任意旧版本也能编"。三条规则：

1. **版本与校验固定**：Linux 依赖由 `scripts/build_linux_deps.sh` 使用固定版本和 SHA256；
   Windows 共享 FFmpeg 使用不可变 autobuild 标签和固定 SHA256。
2. **升级需显式维护**：升级依赖时同步更新脚本中的版本、校验值和本文实测表；
   运行时环境变量只用于经确认的覆盖，不自动跟随滚动 latest。
3. **不为 EOL 版本垫兼容**：低基线机器上编不出来就明确报错，不靠降级依赖或用旧预编译件凑合。

## 0.2 Linux 基线：Ubuntu 22.04 / glibc 2.35

Linux 分发基线固定在 **glibc 2.35**（Ubuntu 22.04 jammy）。选它而不是更老的
Debian 11（glibc 2.31）是因为 2.31 太老、历史漏洞多；选它而不是构建机自身的
2.43 是因为 AppImage 必须覆盖到主流仍在维护的发行版。

由此产生的取舍：**库版本上限由基线决定**。在 2.35 环境里源码编出来的库，
其 `GLIBC_*` 符号需求最高就是 2.35（实测见第 2.6 节），正好等于基线，不浪费。

## 1. Windows（MSVC + vcpkg）

> 默认配置 = `MNP_STATIC_LIB=ON`：FFmpeg 静态链入，产物是**单文件 exe**（约 29.6MB），
> `dumpbin /dependents` 里没有任何 FFmpeg DLL。`OFF` 时 exe 约 6.8MB，但必须随包
> 分发 avcodec/avformat/avutil/swscale/swresample 五个 DLL（约 146MB），缺一个启动即 `0xc0000135`。
> Linux 侧不使用该选项。
>
> exe 里还编进了 `vulkan-1.dll`（构建期从 vcpkg 安装树的 `bin/` 取，路径由
> `VCPKG_INSTALLED_DIR`/`VCPKG_TARGET_TRIPLET` 推导，不硬编码）：启动早期释放到
> `%TEMP%` 下本进程专属的随机子目录，用绝对路径 `LoadLibraryW` 加载，打开即打删除
> 标记，进程退出不留文件与目录。释放或加载失败不阻断启动——链接侧有
> `/DELAYLOAD:vulkan-1.dll` 兜底系统 loader；系统也没装 Vulkan Runtime 的机器只是
> **该机 VK 后端不可用**（日志 `[VK] vk.loader state=failed reason=... error=...`），
> D3D11/OpenGL 路径不受影响。

### 第 1 步：安装依赖（按耗时从短到长，任选一条）

| 路径 | 适用 | 耗时量级 | 做法 |
|---|---|---|---|
| 1. 构建机已有 vcpkg | 本机装过这套依赖 | 约 0（只 configure） | 确认 `C:/vcpkg/installed/x64-windows-static-md/lib/avcodec.lib` 存在即可跳过 |
| 2. 预编译依赖包 | 新机器，想最快 | 下载约 268MB，视带宽约 2–15 分钟 | `MNP_STATIC_DEPS_SHA256=<release-sha256> bash scripts/fetch_static_deps_win.sh` |
| 3. vcpkg 现编 | 前两条都不可用 | 估算 ffmpeg 20–60 分钟 + openssl 10–20 分钟（4–8 核） | `vcpkg install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md"` |

一次装齐运行时库（已装会自动跳过）：

```powershell
# 1) 其余库由 vcpkg 静态安装（x64-windows-static-md）
C:\vcpkg\vcpkg.exe install sdl2:x64-windows-static-md libass:x64-windows-static-md `
  freetype:x64-windows-static-md fontconfig:x64-windows-static-md `
  harfbuzz:x64-windows-static-md fribidi:x64-windows-static-md `
  vulkan-headers:x64-windows-static-md vulkan-loader:x64-windows-static-md
```

静态 FFmpeg + OpenSSL（单文件 exe 必需；顺序同上表的 1→2→3）：

```powershell
# 路径 1：已有 vcpkg 安装 → 什么都不用做
# 路径 2：预编译包（需先设置 MNP_STATIC_DEPS_SHA256 为 Release 资产校验值）
MNP_STATIC_DEPS_SHA256=<release-sha256> bash scripts/fetch_static_deps_win.sh
# 路径 3：现编（较慢）
C:\vcpkg\vcpkg.exe install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md"
```

CMake 按以下顺序自动查找静态 FFmpeg，**不需要传 `-D`**：
`third_party/static-deps-win` → 本次构建的 `vcpkg_installed/<triplet>` → `C:/vcpkg/installed/<triplet>`。
需要指定别的位置时用 `-DMNP_STATIC_FFMPEG_ROOT=<前缀>`。

`scripts/setup_windows_deps.sh` 的实际顺序与上面不同：先装运行时库，再按
`third_party/static-deps-win` → `C:/vcpkg/installed/x64-windows-static-md` 复用静态 FFmpeg；
都没有时下载预编译包，最后回退 vcpkg 现编。它**不检查** `build-win/vcpkg_installed`。

> 只想构建共享版（6.8MB exe）时：`-DMNP_STATIC_LIB=OFF`，并额外执行
> `bash scripts/fetch_ffmpeg_win.sh` 下载 BtbN 的 shared 包。`third_party/ffmpeg-win`
> 不入库（include/lib/bin 都不在 git 中）。脚本只在 `build-win/Release` 已存在时自动
> 复制 DLL；否则构建后再跑一次脚本，或手动把 `bin/*.dll` 复制到 exe 同目录。

### 第 2 步：configure（默认零参数）

```powershell
cmake -S . -B build-win
# 本机已有 C:/vcpkg 时会自动挂 toolchain 与 x64-windows-static-md；
# vcpkg 装在别处时再显式指定：
#   -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake
#   -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
```

classic 模式直接复用已安装的包；依赖没装时 configure 会因找不到 SDL2 等失败，按第 1 步安装即可。

### 第 3 步：build

```powershell
cmake --build build-win --config Release --target jishi_player --parallel
# 可选：dist / sdk
cmake --build build-win --config Release --target dist
cmake --build build-win --config Release --target sdk
```

产物：`build-win/Release/jishi_player.exe`（单文件，约 29.6MB）；`dist` 目标写到构建目录下的
`build-win/dist/`，即 `build-win/dist/player/`、`build-win/dist/sdk/libmnp-1.{dll,lib}`。

### 1.4 Windows 支持的版本（classic install 实测）

本仓库**不使用** `vcpkg.json` / manifest 版本锁：manifest 的 baseline 解析依赖 vcpkg
自身的 git 元数据（`git show <sha>:versions/baseline.json`），而本项目不要求构建机
使用 git clone 版 vcpkg（zip 发行版没有 `.git`，会直接失败）。依赖版本以下表实测值为准。

Windows 侧**不绕开 vcpkg 自己源码编**：vcpkg 的端口已经覆盖这些库，自建流水线
要额外维护 20+ 个补丁与 ABI 组合，收益不成正比。唯一例外是 OpenSSL：本机 vcpkg
已装 3.6.5，属于既有安装（只读），不主动升级；**不做 4.x 主版本跳跃**。

| 包 | 本机实测版本 | 上游最新稳定版 | 差异 |
|---|---|---|---|
| ffmpeg（features：`avcodec,avformat,swresample,swscale,openssl,version3,vulkan,xml2`） | 9.0.2 | 9.0.2 | 一致 |
| openssl（由 `ffmpeg[openssl]` 带入） | 3.6.5 | 4.1.0（3.5 LTS 为 3.5.9） | **故意不跟**：4.x 未验证，保持 vcpkg 既有版本 |
| sdl2 | 2.32.10#1 | 2.32.10 | 一致 |
| libass | 0.17.5 | 0.17.5 | 一致 |
| harfbuzz（feature `freetype`） | 14.5.1 | 15.1.0 | 差 1 个 minor |
| freetype（features `brotli,bzip2,png,zlib`） | 2.14.3 | 2.15.0 | 差 1 个 minor |
| fribidi | 1.0.17 | 1.0.18 | 差 1 个 minor |
| fontconfig | 2.17.1#2 | 2.18.3 | 差 1 个 minor |
| libpng | 1.6.58 | 1.6.59 | 差 1 个补丁版 |
| zlib | 1.3.2#2 | 1.4 | 差 1 个 minor |
| expat | 2.8.5 | 2.10.0 | 落后 2 个 minor（vcpkg 端口更新滞后） |
| brotli | 1.2.0 | 1.2.1 | 差 1 个补丁版 |
| liblzma | 5.8.4 | 5.8.4 | 一致 |
| vulkan-headers | 1.4.363.0 | 1.4.363.0 | 一致 |
| vulkan-loader | 1.4.357.0 | 1.4.363.0 | 差 6 个补丁版 |

上表差异属于**已知差异**：vcpkg 端口版本由 vcpkg 上游维护者跟进，本项目不为此自建
端口树。要缩小差异就升级 vcpkg 自身（`git pull` 或换新 release），而不是 fork 端口。

**AV1 解码的平台差异（实测，发布前待办）**：本机 vcpkg 的 ffmpeg 构建产物里
`CONFIG_LIBDAV1D_DECODER 0`、`CONFIG_LIBAOM_AV1_DECODER 0`、`CONFIG_LIBVPX 0`，
仅 `CONFIG_AV1_DECODER 1`（原生解码器）；`vcpkg list` 也没有 `dav1d` 依赖包。

当前事实：**Windows 侧没有 dav1d，Linux 侧有（dav1d 1.5.4）**。因此 **Windows 版
AV1 走 FFmpeg 原生解码器，软解速度低于 dav1d**；同一段 AV1 在两边走不同代码路径，
呈现 Linux 快、Windows 慢的不对称。这是已知缺陷，不是配置选择。

状态：**发布前待办**（`TODO(windows-dav1d)`）。本轮不动 `C:\vcpkg`：重装 ffmpeg
端口会连带整套静态库重编，会波及当前 29.6MB 单文件配置，与 Linux 收尾不该并行。

触发条件（满足任一才动）：Windows 版的 AV1 软解成为发布阻碍（例如 4K AV1 无法
实时）；或 `C:\vcpkg` 因其它原因必须整体重建。到时一并装 `dav1d` 并在 ffmpeg 端口
启用 `dav1d` 特性，改完用产物元数据复核 `CONFIG_LIBDAV1D_DECODER` 为 1（不以
端口特性列表为准）。

对应的 classic install 原文（与 `scripts/setup_windows_deps.sh` 完全一致）：

```powershell
C:\vcpkg\vcpkg.exe install sdl2:x64-windows-static-md libass:x64-windows-static-md `
  freetype:x64-windows-static-md fontconfig:x64-windows-static-md `
  harfbuzz:x64-windows-static-md fribidi:x64-windows-static-md `
  vulkan-headers:x64-windows-static-md vulkan-loader:x64-windows-static-md

C:\vcpkg\vcpkg.exe install "ffmpeg[core,avcodec,avformat,swresample,swscale,openssl,version3,xml2,vulkan]:x64-windows-static-md"
```

## 2. Linux（GCC/Clang，基线 glibc 2.35）

### 2.1 第 1 步：编译依赖（源码，追最新）

在 **Ubuntu 22.04** 环境里执行（AppImage 的 glibc 下界由此决定）：

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config nasm python3-pip \
  libvulkan-dev libgl1-mesa-dev libdrm-dev \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev \
  libxkbcommon-dev libwayland-dev libdecor-0-dev \
  libasound2-dev libpulse-dev libbz2-dev libssl-dev libva-dev libx11-xcb-dev
# libva-dev 提供 FFmpeg 的 VAAPI 硬解（Intel/AMD）所需头文件与 libva-drm/libva-x11；
# libx11-xcb-dev 是 libva 的 VA/X11 后端（X11 display 方式初始化）所需
# 方式 A：meson 装到系统路径（/usr/local/bin），sudo 的 secure_path 能找到
sudo pip3 install "meson>=1.11.0"     # scripts/build_linux_deps.sh 在 fontconfig 阶段要求 meson >= 1.11
sudo bash scripts/build_linux_deps.sh

# 方式 B：meson 装到 ~/.local/bin，再把用户 PATH 显式带进 sudo
pip3 install --user "meson>=1.11.0"
sudo env "PATH=$PATH" bash scripts/build_linux_deps.sh
```

不要用非 sudo 的 `pip3 install` 后直接 `sudo bash ...`：pip 无写权限时回落到
`~/.local/bin`，而 sudo 默认 `env_reset` + `secure_path` 不含该目录；脚本要到
fontconfig 阶段才 `need meson`，会在编到一半时才报错。

上面这些 `-dev` 包是硬依赖，但拦截点分三层：FFmpeg 用到的外部库（`bz2/z/lzma/ssl` 与
`dav1d/libass/freetype2/fontconfig/harfbuzz/fribidi`）由脚本在 configure 前用真实链接
探测拦下（见 2.1 末尾"静默降级拦截"）；X11/Wayland/ALSA/Pulse 由 SDL 后端断言拦下；
`libvulkan-dev`、`libdrm-dev`、`libdecor-0-dev` 等要到项目 configure 阶段才报错
（例如缺 `vulkan/vulkan.h`）。缺失时不会静默降级。

脚本把全部依赖编到 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`），顺序为
zlib → libpng → brotli → xz → expat → freetype → fribidi → harfbuzz →
fontconfig → libass → SDL2 → OpenSSL → dav1d → libva → nv-codec-headers →
libxml2 → FFmpeg。

Linux 侧依赖**一律源码获取**：仓库不随附任何预编译 FFmpeg 或其他第三方库
（旧 `third_party/ffmpeg.deepin-bundled` 已删除），上游源码与安装前缀是唯一来源。

Linux 侧支持版本（当前产物实测）：

| 库 | 版本 | 库 | 版本 |
|---|---|---|---|
| zlib | 1.4 | libass | 0.17.5 |
| libpng | 1.6.59 | SDL2 | 2.32.10 |
| brotli | 1.2.1 | OpenSSL | 3.5.9（3.5 LTS） |
| xz / liblzma | 5.8.4 | dav1d | 1.5.4 |
| expat | 2.10.0 | FFmpeg | 9.0.2（`--disable-encoders`） |
| freetype | 2.15.0 | | |
| fribidi | 1.0.18 | | |
| harfbuzz | 15.1.0 | | |
| fontconfig | 2.16.0（expat 后端） | libva | 2.22.0 |
| libxml2 | 2.13.4 | nv-codec-headers | n13.1.15.0（仅头文件） |

关键构建开关（理由附后）：

| 库 | 开关 | 理由 |
|---|---|---|
| harfbuzz | `-Dglib=disabled -Dgobject=disabled -Dicu=disabled -Dgraphite2=disabled -Dfreetype=enabled` | 不把 glib 拖进依赖树 |
| fontconfig | `-Dxml-backend=expat` | 避开 jammy 的 libxml2 2.9.13（历史 CVE 多）；不引 glib |
| freetype | `-DFT_DISABLE_HARFBUZZ=TRUE` | 整形由独立 harfbuzz 负责，避免重复静态链接 |
| libass | `-Drequire-system-font-provider=true` | 使用上面的 fontconfig/freetype，不内置 |
| FFmpeg | `--disable-encoders --disable-avdevice --disable-avfilter` | 项目只解码；avfilter 用不上，关了还能省掉 libass 的重复链接 |
| FFmpeg | `--enable-libdav1d` | AV1 软解用 dav1d（上游默认选择），比 FFmpeg 原生 `av1` 解码器快；原生解码器同时保留 |
| FFmpeg | `--enable-bzlib --enable-zlib --enable-lzma` | bzlib=Matroska 的 bzip2 压缩轨道；zlib=PNG/APNG 与 Matroska 的 zlib 压缩轨道；lzma=TIFF 内的 LZMA 压缩（实测仅 `libavcodec/tiff.c` 引用）。见下方"静默降级拦截" |
| FFmpeg | `--enable-openssl` | lavf 的 `https`（HLS/ABR）需要 TLS 后端，Windows 侧同样启用了 `ffmpeg[openssl]` |
| FFmpeg | `vulkan`（`--enable-vulkan`） | Windows 侧 Vulkan Video 硬件解码（H.264/H.265/VP9）依赖 FFmpeg 的 `*_vulkan_hwaccel`；vcpkg 的默认 `ffmpeg` 特性不含 `vulkan`，漏掉时解码器选型会打 `backend.skip reason=codec_unsupported backend=vulkan` 并退回 D3D11VA/软解。用 `vcpkg list` 确认 `ffmpeg[vulkan]`，或检查 `libavcodec` 的 `CONFIG_H264_VULKAN_HWACCEL`（构建元数据），不要只看 `test_vkprobe` 的扩展探测结果。 |
| FFmpeg | `xml2`（libxml2） | Windows 侧静态 FFmpeg 必须启用 `ffmpeg[xml2]`：`dashdec`（DASH demuxer）硬依赖 libxml2，vcpkg 漏掉该 feature 会编过但 DASH 静默不可用（`ff_dash_demuxer` 缺失）；CMake 静态分支会做构建期硬门禁，Linux 侧 configure 断言 `LIBXML2/DASH_DEMUXER` 为 1 |
| FFmpeg | `vulkan` | 启用 FFmpeg 内置 Vulkan Video 解码器（`--enable-vulkan`），GTX 1050 + 新版 NVIDIA 驱动实测支持 H.264/H.265/VP9；仅当显卡暴露 `VK_KHR_video_decode_*` 且 FFmpeg 带该 feature 时 `--hwdec vulkan` 才会激活。CUDA Maxine 超分不在该 feature 范围内，需 RTX Tensor Core + CUDA/cuDNN，当前机器不满足。 |
| FFmpeg | `--enable-vaapi` | Intel/AMD 硬解（VAAPI）。缺 libva-dev 时 configure 会把它静默关成 0，产物只能软解且运行时不报错，因此脚本对它同样做探测与断言 |
| FFmpeg | `--enable-ffnvcodec --enable-nvdec` | NVIDIA 硬解（NVDEC）。只需要 nv-codec-headers 头文件，运行时 dlopen `libcuda.so.1`，不链接也不分发 CUDA toolkit |
| OpenSSL | 只构建 3.5 LTS | 4.x 刚发主版本，FFmpeg 9 兼容性未验证 |

> SDL2 用源码编（2.32.10），不使用 jammy 自带的 2.0.20。

#### 静默降级拦截（必读）

这些开关有一个共同陷阱：**外部库缺失时 configure 不报错，只是把能力置 0 后继续
构建**。真实发生过一次：构建机没装 `libbz2-dev`，`bzlib` 被静默关掉，产物
`libavformat` 少了 `libbz2.so.1.0`；此后 Matroska 的 bzip2 压缩轨道不解压，把压缩
字节原样当帧数据交出去（实测把 2048 字节 PCM 压成 2202 字节后，旧产物给出 2202 字节
的"帧"并只打一行 `Unsupported encoding type`），播放端只表现为花屏，没有任何一处
报错退出。`scripts/build_linux_deps.sh` 因此对每个需要外部库的开关做三道校验，
任一不满足即中止构建：

1. **configure 前**：用真实链接探测（不只是查头文件）确认库可用——
   `-lbz2`、`-lz`、`-llzma`、`-lssl -lcrypto`、`-lva -lva-drm -lva-x11`，以及 `pkg-config` 的
   `dav1d/libass/freetype2/fontconfig/harfbuzz/fribidi/libva/libva-drm/libva-x11/ffnvcodec`；
2. **configure 后**：读 `config.h`/`config_components.h`，断言
   `CONFIG_BZLIB/ZLIB/LZMA/OPENSSL/LIBDAV1D/LIBASS/LIBFREETYPE/FONTCONFIG/LIBHARFBUZZ/LIBFRIBIDI/LIBDAV1D_DECODER/LIBXML2/DASH_DEMUXER/HLS_DEMUXER/VAAPI/FFNVCODEC/CUDA/NVDEC`
   全为 1，任何一项为 0 立即失败并打印是哪一项；
3. **install 后**：用 `objdump -p` 复核产物确实 `NEEDED` 对应库
   （`libavformat`→`libbz2/libz/libssl/libcrypto`、`libavcodec`→`libdav1d/liblzma/libva`、
   `libfontconfig`→`libexpat`、`libharfbuzz`→`libfreetype`、
   `libass`→`libfontconfig/libfreetype/libharfbuzz/libfribidi`），避免"开关为 1
   但没真链上"。SDL2 另用 `CMakeCache.txt` 断言 `SDL_X11/SDL_WAYLAND/SDL_ALSA/
   SDL_PULSEAUDIO` 均为 `ON`。

### 2.2 第 2 步：configure

```bash
cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DMNP_DEPS_PREFIX=/opt/mnp \
  -DCMAKE_PREFIX_PATH=/opt/mnp \
  -DCMAKE_SKIP_RPATH=ON
```

`-DCMAKE_SKIP_RPATH=ON` 是有意的：产物不在二进制里写死 `/opt/mnp`，
运行时由 `LD_LIBRARY_PATH`（开发）或 AppRun（分发）定位库。

`-DMNP_DEPS_PREFIX` 与 `-DCMAKE_PREFIX_PATH` 必须同时传（默认值本来就相同，改前缀时
两个一起改）：前者决定 libass/freetype/fribidi/harfbuzz/fontconfig 的链接路径，后者让
pkg-config 找到 FFmpeg 等。已实测：在 chroot 里用 `MNP_DEPS_PREFIX=/opt/mnp` 按这套参数
configure 并构建通过，`-DCMAKE_PREFIX_PATH=/opt/mnp` 足以让 `pkg_check_modules` 找到 FFmpeg。

### 2.3 第 3 步：build 与本地运行

```bash
cmake --build build -j"$(nproc)"
LD_LIBRARY_PATH=/opt/mnp/lib ./build/jishi_player --help
```

`third_party/` 里那批预编译 `.a`（libass 0.17.3 / harfbuzz 10.2.0 / freetype 2.13.2 /
fribidi 1.0.16 / fontconfig 2.17.1）**已淘汰**，Linux 不再链接它们，原因见
`third_party/MANIFEST.md` 与 2.5 节。

#### 硬解运行条件与切换

随包 FFmpeg 同时启用两条 Linux 硬解路径：VAAPI（`CONFIG_VAAPI=1`）与
NVDEC（`CONFIG_CUDA=1 / CONFIG_NVDEC=1`）。`--hwdec auto`（默认）的尝试顺序是
**CUDA → VAAPI → VULKAN → VDPAU**；混合显卡上若 GL 与解码卡不同，管线会按
同适配器策略复核并切到 VAAPI，显式 `--hwdec` 不受该自动调整影响。

- **VAAPI**：libva 随包私有（2.22），厂商驱动由目标机提供。Intel 需
  `intel-media-va-driver`（Deepin 为 `intel-media-va-driver-non-free`），
  AMD 需 `mesa-va-drivers`。`vainfo` 能看到 `VAProfileH264*` / `VAProfileHEVC*`
  即表示驱动栈可用。
- **NVDEC**：只需 NVIDIA 驱动（内核模块 + `libcuda.so.1`），不随包携带 CUDA。
  `nvidia-smi` 可运行、`ldconfig -p | grep libcuda.so.1` 有结果即表示可用。
- **切换**：`--hwdec vaapi` 强制集显，`--hwdec cuda` 强制独显，
  `--hwdec none` 软解；嵌入式前端用环境变量 `MNP_HWDEC=<同名取值>`。
- **混合显卡**：NVDEC 经 libcuda 直接建上下文，不依赖 PRIME render offload。
  默认 GL 落集显时，自动硬解会优先切到同卡 VAAPI；只有 GL 也落到 NVIDIA
  时才保留 CUDA→GL interop。显式指定 `--hwdec cuda` 时按用户选择执行。

### 2.4 第 4 步：打 AppImage

```bash
# 在仓库根目录执行（脚本只创建默认输出目录，不创建自定义输出路径的父目录）
SHA=$(git rev-parse --short HEAD)
LD_LIBRARY_PATH=/opt/mnp/lib bash scripts/make_appimage_linux.sh \
  build/jishi_player "dist-packages/MyNextPlayer-${SHA}-x86_64-jammy.AppImage"
```

AppImage 把构建机 `ldd` 出的共享库（glibc / GL / Vulkan / DRM 除外）捆进
`usr/lib`，由 `AppRun` 设 `LD_LIBRARY_PATH`；`.desktop` 用 `Exec=jishi_player %F`
支持拖放。打包脚本用 `python3` 生成图标。

首次下载 appimagetool 时必须设置 `MNP_APPIMAGETOOL_SHA256`；已有缓存工具时可直接复用。
`scripts/rebuild_linux_packages.sh` 会自动计算缓存工具哈希并在命名空间内校验，无需额外设置。
AppImage、DEB/RPM/tar.gz 与 CMake `dist` 都会强制要求并检查 FFmpeg 许可证实际进入成品；
缺少 `share/doc/ffmpeg/LICENSE.md` 或 `COPYING.LGPLv2.1` 时打包失败。

运行前提：目标机需要 FUSE2；没有 FUSE2 时用 `APPIMAGE_EXTRACT_AND_RUN=1` 启动
（见第 4 节），未见其它可行方式。

### 2.5 已知隐患：低基线链接失败（`__isoc23_strtol`）

历史 `third_party/*.a` 是在高版本 glibc 的机器上编的，归档里带了对
`__isoc23_strtol` 等 **glibc 2.38+ 才导出**的符号的硬引用。结果：

- 在 2.35 基线上链接时报 `undefined reference to __isoc23_strtol`；
- 即使侥幸链上，目标机 glibc < 2.38 运行期也会因符号解析失败而崩。

这类问题不会在构建机上暴露（构建机自己就是新 glibc），只在分发时炸。
因此本项目的规则是：**所有第三方库都在目标基线环境内源码编译**，禁止把
别处编好的 `.a` 直接链进来。`scripts/build_linux_deps.sh` 就是这条规则的落地。

### 2.6 实测基线数据（jammy 2.35 产物）

- 主程序自身 `GLIBC_*` 最高需求：**2.34**
- 捆绑库最高需求：**2.35**（`libavcodec/libavformat/libavutil/libharfbuzz` 等）
- 结论：目标机 **glibc ≥ 2.35** 可用；在 2.35 环境内实测可启动（见第 4 节）

## 3. 常见失败点

| 现象 | 原因 | 处理 |
|---|---|---|
| `Could not find SDL2` | 未传 `CMAKE_TOOLCHAIN_FILE` 或 triplet 不对 | 重新 configure，确认 `VCPKG_TARGET_TRIPLET=x64-windows-static-md` |
| `Cannot find source file: tests/...` | 从发布源码镜像构建时开了 `-DMNP_BUILD_TESTS=ON`（镜像不含 `tests/`；当前仓库有） | 用镜像构建时保持默认 `OFF`；当前仓库可开启 |
| 运行时 `0xc0000135` / 找不到 DLL | 未把 FFmpeg `bin/*.dll` 复制到 exe 同目录 | 构建出 `build-win/Release` 后执行 `bash scripts/fetch_ffmpeg_win.sh`，或手动复制 |
| `undefined reference to __isoc23_strtol` | 链入了别处编的 `.a`（高版本 glibc 导出符号） | 别用预编译件，按 2.1 在本基线内源码编 |
| `fatal error: vulkan/vulkan.h` | 未装 `libvulkan-dev` | `sudo apt-get install libvulkan-dev` |
| `cannot find -lbz2` | 未装 `libbz2-dev` | `sudo apt-get install libbz2-dev` |
| `undefined reference to BrotliSharedDictionary*` | brotli 1.2 起 `libbrotlidec` 需要显式链 `libbrotlicommon` | 已在 `CMakeLists.txt` 的 Linux 链接列表补上 |
| `Meson version is X but project requires >= 1.11.0` | 脚本 fontconfig 阶段的 meson 下限（脚本固定 2.16.0；覆盖到 2.18 时上游同样要求 >= 1.11） | `sudo pip3 install -U "meson>=1.11.0"`；不要装到 `~/.local/bin` 后直接 `sudo` 跑脚本（见 2.1） |
| `FFmpeg dependency not satisfied` | pkg-config 找不到 FFmpeg（仓库不预置 FFmpeg，Linux 一律源码编） | 执行 `scripts/build_linux_deps.sh ffmpeg` 并设 `PKG_CONFIG_PATH=/opt/mnp/lib/pkgconfig` |
| 找不到 `fonts.conf` | `FONTCONFIG_FILE` 指向的配置缺失 | Linux 侧程序会按 exe 相对路径查找，找不到就用系统 `/etc/fonts/fonts.conf` |
| `error C2226: 意外的 _Clock::rep` | `NOMINMAX`/`WIN32_LEAN_AND_MEAN` 未生效 | 必须用根 `CMakeLists.txt` 的 MSVC 选项，勿手写编译命令 |
| 中文注释乱码 / C4819 | 未加 `/utf-8` | 同上，使用项目 CMake 选项 |

## 4. 验证构建（发布前）

Windows（在 VS2022 x64 开发者命令行中执行；`dumpbin` 不在普通 PowerShell PATH 里）：

```powershell
dumpbin /dependents build-win\Release\jishi_player.exe

# 冒烟：PATH 里要有带 libx264 的 ffmpeg（如 BtbN win64-gpl-shared 包的 bin）
ffmpeg -f lavfi -i "testsrc2=size=1280x720:rate=30" -t 10 -c:v libx264 "$env:TEMP\smoke.mp4"
.\build-win\Release\jishi_player.exe "$env:TEMP\smoke.mp4"
```

Linux：

```bash
# 开发环境依赖清单
LD_LIBRARY_PATH=/opt/mnp/lib ldd build/jishi_player

# AppImage（本机无 FUSE2 时）
SHA=$(git rev-parse --short HEAD)
APPIMAGE_EXTRACT_AND_RUN=1 "dist-packages/MyNextPlayer-${SHA}-x86_64-jammy.AppImage" --help

# 冒烟：PATH 里要有带 libx264 的 ffmpeg
ffmpeg -f lavfi -i testsrc2=size=1280x720:rate=30 -t 10 -c:v libx264 /tmp/smoke.mp4
build/jishi_player /tmp/smoke.mp4
```

通过标准：进程正常启动、能解码并渲染、退出码 0；依赖清单中除系统库外只出现随包 DLL/so。
`--help` 首行会打印内嵌的 `head=<短 sha> built=<时间>`，可用来确认产物来自哪次提交。

## 5. 产物形态与日志位置

发布包里有**两个二进制**，链接同一套库、子系统不同：

| 文件 | 子系统 | 用途 |
|---|---|---|
| `jishi_player.exe` | GUI（Windows）/ 普通 ELF（Linux） | 正常播放，不弹控制台 |
| `jishi_player.com`（仅 Windows 便携包） | 控制台（CUI） | 排查用：带 `--help`、看 stdout/stderr |

日志落点（两平台都由程序自身决定，不依赖启动目录）：

| 平台 | 位置 |
|---|---|
| Windows | `%LOCALAPPDATA%\MyNextPlayer\logs\jishi_player.log` |
| Linux | `$XDG_STATE_HOME/MyNextPlayer/logs/jishi_player.log`，未设时回落 `~/.local/state/MyNextPlayer/logs/jishi_player.log` |

可用环境变量 `MNP_LOG_FILE` 覆盖路径（显式设置时记录所有级别，供事后取证）；默认
`jishi_player.log` 只写当前 `MNP_LOG_LEVEL` 放行的行，debug 诊断留在环形缓冲供
ERROR/stall dump，文件按约 200ms/64KB 批量刷盘，避免热路径逐行同步写盘。
日志格式与子系统标签见 `docs/LOGGING.md`。

## 6. 备注

- `MNP_STATIC_LIB`（**仅 Windows 生效**）：默认 ON，产物为单文件 exe（约 29.6MB）；
  显式 `OFF` 时 exe 约 6.8MB，但需随包分发 avcodec/avformat/avutil/swscale/swresample
  五个 DLL（合计约 146MB）。Linux 始终用 `/opt/mnp` 共享库，忽略该选项。
- `MNP_DEPS_PREFIX`（Linux）：第三方依赖安装前缀，默认 `/opt/mnp`；改前缀后 configure 时
  必须同时传 `-DMNP_DEPS_PREFIX=<前缀>` 与 `-DCMAKE_PREFIX_PATH=<前缀>`：前者决定
  libass/freetype/fribidi/harfbuzz/fontconfig 的链接路径（`third_party_libs.cmake` 直接按它拼路径），
  后者让 pkg-config 找到 FFmpeg 等。
- 发布 `dist` 时需随附 `LICENSE` 与 FFmpeg 的 `LICENSE.txt`（GPLv3 合规）。
