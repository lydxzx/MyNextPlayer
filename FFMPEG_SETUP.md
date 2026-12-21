# FFmpeg 依赖管理指南

## 版本要求

项目要求 **FFmpeg ≥ 5.1**。`AudioDecoder` 使用 `AVChannelLayout`、
`codec_ctx->ch_layout` 和 `swr_alloc_set_opts2`，旧版本会在编译阶段失败。
根 `CMakeLists.txt` 现在会读取 `libavcodec/version.h`，版本不足时直接终止 configure。

## Linux

Linux 依赖一律从源码编译到 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`），仓库不随附
预编译 FFmpeg 或字幕栈静态库。

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake ninja-build pkg-config nasm python3-pip \
  libvulkan-dev libgl1-mesa-dev libdrm-dev \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxfixes-dev libxss-dev \
  libxkbcommon-dev libwayland-dev libdecor-0-dev \
  libasound2-dev libpulse-dev libbz2-dev libssl-dev libva-dev libx11-xcb-dev
sudo pip3 install "meson>=1.11.0"
sudo bash scripts/build_linux_deps.sh

cmake -S . -B build -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DMNP_DEPS_PREFIX=/opt/mnp \
  -DCMAKE_PREFIX_PATH=/opt/mnp \
  -DCMAKE_SKIP_RPATH=ON
cmake --build build -j"$(nproc)"
LD_LIBRARY_PATH=/opt/mnp/lib ./build/jishi_player --help
```

`build_linux_deps.sh` 同时固定默认版本和 SHA256。升级某个依赖时，必须同步更新
`MNP_<LIB>_VERSION` 对应的校验值；也可通过 `MNP_<LIB>_SHA256` 显式覆盖校验值。
归档校验失败时脚本会删除残包并终止，不会静默使用未经校验的源码。

完整的 Linux 构建、运行和打包说明见 [docs/BUILD.md](docs/BUILD.md)。

## Windows 共享 FFmpeg

仅 `-DMNP_STATIC_LIB=OFF` 时使用 BtbN 的 `win64-gpl-shared` 包：

```text
third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0/
```

获取脚本：[scripts/fetch_ffmpeg_win.sh](scripts/fetch_ffmpeg_win.sh)。

- 固定 autobuild 标签：`autobuild-2026-11-07-12-47`
- 固定资产：`ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0.zip`
- SHA256：`43F3DA864A1BDFC89926FA250183593C301CED599F22AD5BFCB3D18D45CAEB3F`
- `bin/` 下的 DLL 必须与 exe 或 `libmnp-1.dll` 位于同一目录。

```bat
cmake -B build-win-off -S . -DMNP_STATIC_LIB=OFF
cmake --build build-win-off --config Release --target jishi_player
```

## Windows 静态 FFmpeg

Windows 默认 `MNP_STATIC_LIB=ON`，产物不需要 FFmpeg DLL。`CMakeLists.txt` 按以下顺序查找静态 FFmpeg 前缀（`lib/avcodec.lib` 存在即采用，命中即止）：

1. 显式 `-DMNP_STATIC_FFMPEG_ROOT=<前缀>`（指定后不再走下面三条）
2. `third_party/static-deps-win`（`scripts/fetch_static_deps_win.sh` 解压的预编译包）
3. 本次构建的 vcpkg 安装树 `build-win/vcpkg_installed/<triplet>`
4. 构建机全局 `C:/vcpkg/installed/x64-windows-static-md`

三条候选都不存在时 configure 直接报错；静态依赖的获取方式（预编译包下载 / vcpkg 现场编译）见 `docs/BUILD.md`。

预编译静态资产下载必须显式提供发布页公布的 SHA256：

```bash
MNP_STATIC_DEPS_SHA256=<release-sha256> bash scripts/fetch_static_deps_win.sh
```

未提供校验值时脚本拒绝下载。其余运行时库由 vcpkg 安装，详见
[docs/BUILD.md](docs/BUILD.md) 和 `scripts/setup_windows_deps.sh`。

## 运行时找不到库

- Linux：使用 `LD_LIBRARY_PATH=/opt/mnp/lib`，或安装随包附带的启动包装。
- Windows 共享版：把 `third_party/ffmpeg-win/**/bin/*.dll` 复制到 exe 同目录。
- 版本不兼容：以 CMake 的 FFmpeg 版本检查结果为准，不要通过复制旧库绕过。
