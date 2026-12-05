# 构建系统注意事项

> **勘误（2026-11-24）**：Linux 依赖已改为**源码构建并安装到 `MNP_DEPS_PREFIX`**
> （默认 `/opt/mnp`，见 `docs/BUILD.md` §2.1、`docs/REPO_POLICY.md` §5），
> 仓库不再随附 Linux 预编译 `.a`/`.so`；`third_party_libs.cmake` 现在只负责
> 从该前缀取库。Windows 仍走 vcpkg / BtbN 预编译包。
> 构建目录与依赖目录已分离：删 `build/` 不需要重编依赖。

## 1. 依赖从哪来

| 平台 | 第三方库 | 来源 |
|---|---|---|
| Linux | libass / freetype / fribidi / harfbuzz / fontconfig | 源码构建到 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`），由 `third_party_libs.cmake` 的 Linux 分支从该前缀链接 |
| Windows | 同上一组 | vcpkg `x64-windows-static-md`，只要库名（`ass`/`freetype`/`fribidi`/`harfbuzz`/`fontconfig`），路径由 vcpkg toolchain 注入（`third_party_libs.cmake:13-29`） |
| 两平台 | SDL2 / OpenGL / Vulkan | 系统包或 vcpkg（`CMakeLists.txt:70-71` 等） |
| Linux | FFmpeg | 优先 `third_party/ffmpeg/{include,lib}`，否则系统 pkg-config（`CMAKE_PREFIX_PATH` 指向 `MNP_DEPS_PREFIX`；`CMakeLists.txt:26-92`） |
| Windows | FFmpeg | BtbN 预编译包 `third_party/ffmpeg-win/ffmpeg-n9.0-latest-win64-gpl-shared-9.0`（`CMakeLists.txt:14-24`） |

Windows 依赖安装脚本：`scripts/setup_windows_deps.sh`（vcpkg 包 + FFmpeg 预编译包 + GL 头）。
FFmpeg 的优先级、版本要求与静态库开关见 [FFMPEG_SETUP.md](FFMPEG_SETUP.md)。

## 2. 构建

### Linux

```bash
cmake -S . -B build
cmake --build build -j"$(nproc)"
```

### Windows（MSVC + vcpkg）

```bat
cmake -B build-win -S . ^
  -DCMAKE_TOOLCHAIN_FILE=C:/vcpkg/scripts/buildsystems/vcpkg.cmake ^
  -DVCPKG_TARGET_TRIPLET=x64-windows-static-md
cmake --build build-win --config Release --target jishi_player --parallel 4
```

运行 `build-win\Release\jishi_player.exe <视频>`（shared FFmpeg 构建需把
`third_party/ffmpeg-win/.../bin/*.dll` 放到 exe 同目录，脚本已做拷贝）。

## 3. 清理

现在删构建目录是安全的——第三方库不在构建目录里：

```bash
rm -rf build          # 或 build-win
```

日常改代码直接增量构建即可（`cmake --build build`），不再有"删一次重编十几分钟"的代价。

`third_party/` 现在只保留 Windows 预编译包与公共头（`ffmpeg-win/`、`GL/`、`KHR/`、
`fontconfig/` 等）；Linux 依赖本体在 `MNP_DEPS_PREFIX`，删 `third_party/` 只影响
Windows 构建，Linux 不受影响。

## 4. 常见坑

| 现象 | 原因/处理 |
|---|---|
| `ctest` 找不到测试 | 测试目标默认关闭（`CMakeLists.txt:5`），配置时加 `-DMNP_BUILD_TESTS=ON` |
| 想产出单文件 SDK | Windows 上加 `-DMNP_STATIC_LIB=ON`（`CMakeLists.txt:81-123`）；非 Windows 该开关被忽略，仍用系统 FFmpeg |
| `MNP_STATIC_LIB=ON` 报找不到静态 FFmpeg | 需要 vcpkg 的 `x64-windows-static-md` 已装静态 FFmpeg（含 `openssl`），路径见 `MNP_STATIC_FFMPEG_ROOT` |
| Windows 运行时提示缺 `avcodec-*.dll` | shared FFmpeg：把 `bin/*.dll` 拷到 exe 同目录，或改用 `MNP_STATIC_LIB=ON` |
