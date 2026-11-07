# 构建系统注意事项

> **勘误（2026-11-05）**：本文件旧版按"CMake `ExternalProject_Add` 编译第三方库"撰写，
> 该方案已不存在。当前仓库由 [`third_party_libs.cmake`](third_party_libs.cmake)（根目录）
> 直接链接**预编译库**（第 1-2 行明确"不使用 ExternalProject_Add"）。因此旧版
> "`make clean` 会删掉第三方库编译产物、要重编 10-30 分钟"的说法**已失效**。
> 旧版里的 `/home/admin/...` 绝对路径也不再适用。

## 1. 依赖从哪来

| 平台 | 第三方库 | 来源 |
|---|---|---|
| Linux | libass / freetype / fribidi / harfbuzz / fontconfig | `third_party/<lib>/lib/*.a`，由 `third_party_libs.cmake:30-45` 直接链接 |
| Windows | 同上一组 | vcpkg `x64-windows-static-md`，只要库名（`ass`/`freetype`/`fribidi`/`harfbuzz`/`fontconfig`），路径由 vcpkg toolchain 注入（`third_party_libs.cmake:13-29`） |
| 两平台 | SDL2 / OpenGL / Vulkan | 系统包或 vcpkg（`CMakeLists.txt:70-71` 等） |
| Linux | FFmpeg | `third_party/ffmpeg/{include,lib}`，否则系统 pkg-config（`CMakeLists.txt:26-67`） |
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
不要手动删除 `third_party/`，那是预编译库本体。

## 4. 常见坑

| 现象 | 原因/处理 |
|---|---|
| `ctest` 找不到测试 | 测试目标默认关闭（`CMakeLists.txt:5`），配置时加 `-DMNP_BUILD_TESTS=ON` |
| 想产出单文件 SDK | Windows 上加 `-DMNP_STATIC_LIB=ON`（`CMakeLists.txt:81-123`）；非 Windows 该开关被忽略，仍用系统 FFmpeg |
| `MNP_STATIC_LIB=ON` 报找不到静态 FFmpeg | 需要 vcpkg 的 `x64-windows-static-md` 已装静态 FFmpeg（含 `openssl`），路径见 `MNP_STATIC_FFMPEG_ROOT` |
| Windows 运行时提示缺 `avcodec-*.dll` | shared FFmpeg：把 `bin/*.dll` 拷到 exe 同目录，或改用 `MNP_STATIC_LIB=ON` |
