# 仓库提交策略（REPO_POLICY）

> 适用范围：MyNextPlayer 公开仓库
> 判定口径：**别人 clone 下来就能直接编出可执行文件，不多一个字节。**
> 本文件是白名单的唯一权威来源；新增例外必须先写入本文件，再提交。

## 1. 两条总原则

1. **可编译最小集**：公开仓库只保留"编译 `jishi_player` / `dist` / `sdk` 必需的源码、头文件、构建脚本和第三方库"，其余一律不入库。
2. **白名单制**：默认不提交；只有本文件明确列出的路径才允许入库。目录级规则优先于个人习惯。

## 2. 必须提交（公开白名单）

| 类别 | 路径 | 说明 |
|---|---|---|
| 播放器源码 | `src/**` | C/C++ 实现 |
| 公开头文件 | `include/**` | 含 `include/mnp/*.h` SDK 入口与导出定义 |
| 构建入口 | `CMakeLists.txt`、`third_party_libs.cmake`、`cmake/**` | `cmake/embed_font.py` 属构建期必需 |
| 构建预设 | `CMakePresets.json`（若新增） | 当前不存在，新增时入库 |
| 依赖获取脚本 | `setup_ffmpeg.sh`、`scripts/setup_windows_deps.sh`、`scripts/fetch_ffmpeg_win.sh` | 已从 `bench/` 迁入 `scripts/` |
| Linux 预编译库 | `third_party/{libass,harfbuzz,fontconfig,freetype,fribidi}/lib`、`include`、`fontconfig/etc`、`fontconfig/share` | 见 `third_party_libs.cmake:30-45` |
| Windows FFmpeg | `third_party/ffmpeg-win/<锁定目录>/include`、`lib`（仅 `.lib/.def`） | DLL 不入库，见 §5.2 |
| GL/KHR 头 | `third_party/GL/**`、`third_party/KHR/**` | Windows SDK 只有 GL 1.1 |
| 字体 | `assets/fonts/DejaVuSerif.ttf` 及其许可证 | `cmake/embed_font.py` 构建期嵌入 |
| SDK 绑定 | `python/mnp_sdk.py`、`mnp_control.py`、`mnp_media_client.py`、`mnp_media_rest.py` | 不含 `test_*` |
| SDK 文档 | `docs/API_GUIDE.md`、`docs/KERNEL_API.md`、`docs/SWITCHES.md` | 对外接入手册、API 调用与开关说明 |
| 构建文档 | `README.md`、`docs/BUILD.md`、`BUILD_NOTES.md`、`docs/FFMPEG_SETUP.md`、`docs/REPO_POLICY.md` | 最小构建说明；`FFMPEG_SETUP.md` 当前在根目录，迁移后入 `docs/` |
| 许可证 | `LICENSE`（GPL-3.0 全文）、`THIRD_PARTY_NOTICES.md`、`third_party/**/LICENSE*` | FFmpeg Windows 包自带 `LICENSE.txt`，其余库的声明见 notices |
| 仓库元数据 | `.gitignore`、`.gitattributes` | — |
| 示例 | `examples/**` | SDK 调用示例，可公开 |

## 3. 禁止提交（私有 / 本地资产）

| 类别 | 路径/模式 | 原因 |
|---|---|---|
| 测试与门禁 | `tests/**`、`bench/**`（除已迁出的依赖脚本）、`tools/**` | ctest 输入、片源夹具、日志门禁属私有 |
| 开发记录 | `BLUEPRINT.md`、`OPTIMIZATION_RECORD.md`、`SUBTITLE_IMPLEMENTATION.md`、`AGENTS.md`、`LIBASS_INTEGRATION.md` | 内部规划与规范 |
| 内部文档/契约 | `docs/LOGGING.md`、`docs/TSAN.md` | 内部约定与契约，集成方不需要 |
| 报告 | `BENCHMARK_REPORT_*.md`、`REPO_AUDIT_*.md`、任何 benchmark/审计报告 | 测试过程产物 |
| 日志/截图/dump | `*.log`、`log/`、`screenshot_*.ppm`、`*.ppm`、`*.dump` | 运行期产物 |
| 构建产物 | `build*/`、`dist/`、`*.exe`、`*.dll`、`*.so`、`*.a`（`third_party/` 除外）、`*.obj`、`*.pdb` | 可再生成 |
| 工具目录 | `.trae/`、`.screenshots/`、`.vscode/`（若含本地配置） | 本机工具 |
| 播放源/媒体 | 任何 `.m3u`、`.m3u8`、`.ts`、`.m4s`、`.mp4`、`.mkv`、`.mpd`、抓包、截图样本 | **敏感 + 体积** |
| 一次性脚本 | `auto_verify.sh`、`compare_benchmark.sh`、`monitor_player.sh`、`test_render_backends.sh`、压测/探针脚本 | 私有测试资产 |
| 本地启动 | `play_hls.sh/.bat`、`mnp_win_play.bat`、`run_linux_player.bat`、`.jishi_player.conf(.example)` | 只服务本机 |
| 字节码 | `*.pyc`、`__pycache__/` | 可再生成 |
| 遗留/脚手架 | `third_party/ffmpeg.deepin-bundled/**`、`third_party/**/tmp/**`、`third_party/**/src/*-stamp/**`、`third_party/fontconfig/var/cache/**` | 遗留包与 FetchContent 中间态 |
| 凭据 | `gh_token.txt`、`.env`、`*.pem`、`*.key` | 安全红线 |

## 4. 通用红线

1. **单文件 > 5 MB 必须在本文件"例外登记"写明用途、来源、许可证与校验值**；未登记的大文件一律拒绝。
2. **二进制只允许出现在 `third_party/`**（以及 `assets/fonts/` 的字体）；`src/`、`include/`、`docs/` 内不得出现任何可执行文件或预编译库。
3. **任何 IP、端口、账号、密码、token、播放源、频道列表不得入库**（包括注释、测试 URL、示例配置）。
4. 新增例外：先改本文件，再提交；例外必须含"为什么编不过 / 为什么必须预编译"。
5. 公开仓库禁止 `git add -A`；只按白名单逐项添加，提交前跑 §7 检查。
6. **`.gitignore` 的边界**：`.gitignore` 只对**未跟踪**文件生效，对**已跟踪**文件无效。要从提交列表移除已跟踪文件，必须先 `git rm --cached <path>`（本地文件保留），再让 `.gitignore` 生效。本项目的最终方案是"新建仓库 + 单次白名单快照提交"，直接按白名单取文件建快照即可，不涉及已跟踪文件问题；只有继续在旧仓库上清理时才需要 `git rm --cached`。

### 例外登记（当前）

| 路径 | 体积 | 必要性 | 许可证 | 校验 |
|---|---|---|---|---|
| `third_party/fontconfig/lib/libfontconfig.a` | 3.39 MB | Linux 静态链接必需（`third_party_libs.cmake:38`） | MIT 风格 | 待补 SHA256 |
| `third_party/harfbuzz/lib/libharfbuzz*.a` | 9.58 MB | libass 文本整形依赖 | MIT | 待补 SHA256 |
| `third_party/libass/lib/libass.a` | 1.75 MB | 字幕渲染核心 | ISC | 待补 SHA256 |
| `third_party/freetype/lib/libfreetype.a` | 1.96 MB | 字体加载 | FTL/GPLv2 | 待补 SHA256 |
| `third_party/fribidi/lib/libfribidi.a` | 0.73 MB | 双向文本 | LGPL-2.1+ | 待补 SHA256 |
| `third_party/ffmpeg-win/.../lib/*.lib` | 1.6 MB | Windows 链接必需；DLL 超 GitHub 100MB 限制 | GPLv3 | 待补 SHA256 |

## 5. 第三方库方案

### 5.1 清单

| 库 | 版本 | 来源 | 许可证 | 已跟踪体积 | 编译必需 | 静态链接 |
|---|---|---|---|---|---|---|
| libass | 0.17.3 | `github.com/libass/libass` | ISC | 1.75 MB | 是 | 是 |
| FreeType | 2.13.2 | `gitlab.freedesktop.org/freetype` | FTL / GPLv2 | 1.96 MB | 是 | 是 |
| FriBidi | 1.0.16 | `github.com/fribidi/fribidi` | LGPL-2.1+ | 0.73 MB | 是 | 是 |
| HarfBuzz | 10.2.0 | `github.com/harfbuzz/harfbuzz` | MIT | 9.58 MB | 是 | 是 |
| Fontconfig | 2.17.1 | `gitlab.freedesktop.org/fontconfig` | MIT 风格 | 24.57 MB（`bin/` 19.86 可裁、`var/cache` 1.09 删） | 是（`lib`+`etc`） | 是 |
| Khronos GL | glext/wglext/glxext | `registry.khronos.org` | Khronos/MIT | 0.86 MB | Windows 必需 | N/A |
| KHR 头 | khrplatform.h | `registry.khronos.org` | Apache-2.0/MIT | 0.01 MB | 是 | N/A |
| FFmpeg (Win) | 9.0 BtbN gpl-shared | `github.com/BtbN/FFmpeg-Builds` | GPLv3 | include 1.3 + `.lib` 1.6（DLL 未跟踪） | 是 | 默认共享；静态需 `MNP_STATIC_LIB=ON` |
| FFmpeg (Linux 遗留) | deepin-bundled | 本地遗留 | 不明 | 61.62 MB | 否 | 建议删除 |
| DejaVuSerif | 2.37 | `dejavu-fonts.github.io` | Bitstream Vera | 0.36 MB | 构建期嵌入 | N/A |

> 体积可优化项：`fontconfig/bin/`（19.86 MB）无 CMake 引用，可移出；`fontconfig/var/cache/`（1.09 MB）应删；`harfbuzz/lib/` 的双架构副本按目标架构保留一份即可。优化后 Linux 必需体积约 **18.5 MB**。

### 5.2 双平台策略

**Windows：预编译包 + 锁定校验（不自编 FFmpeg）**

- 提交：`third_party/ffmpeg-win/<固定目录名>/include/` + `lib/*.lib|*.def`（约 2.9 MB）。
- 不提交：`bin/*.dll`。`avcodec-63.dll` 为 113.5 MiB，**超过 GitHub 单文件 100 MB 硬上限**，无法入库；走脚本 `scripts/fetch_ffmpeg_win.sh`：
  - 固定 URL：`https://github.com/BtbN/FFmpeg-Builds/releases/download/latest/ffmpeg-n9.0-latest-win64-gpl-shared-9.0.zip`
  - 固定 SHA256（首次下载后写入脚本并人工复核）
  - 解压到 `third_party/ffmpeg-win/`，构建后把 `bin/*.dll` 复制到 `build-win/Release/`
- 其余库（libass/freetype/fribidi/harfbuzz/fontconfig/sdl2/vulkan-*）由 vcpkg `x64-windows-static-md` 安装，版本锁定方式：
  - 提供 `vcpkg.json`（manifest 模式）+ `builtin-baseline` 提交哈希，锁定全部传递依赖版本；
  - 或退化方案：`scripts/setup_windows_deps.sh` 中显式写 `name@version`。
- 运行时 DLL 与 GPL 合规：随 `dist/` 分发时保留 `LICENSE.txt` 与源码获取说明（GPLv3 义务）。
- `MNP_STATIC_LIB=ON` 时改用 vcpkg 静态 FFmpeg（首次编译久，不作为默认路径）。

**Linux：仓库内预编译 `.a`（当前选择），脚本化重建作为长期演进**

- 选择理由：发行版 ABI/版本差异大；clone 即编的体验优先。保留 `third_party/*.a`（裁剪后约 18.5 MB）。
- 必须补：为每个 `.a` 记录"版本 + 来源 + 构建方式 + SHA256"（写入 `third_party/MANIFEST.md`，本文件 §5.1 为摘要）。
- 长期可选：`scripts/fetch_linux_deps.sh` 按锁定版本 + SHA256 拉源码编译，替换预编译 `.a`；代价是首次构建 10–20 分钟且需要完整工具链，暂不作为默认。
- 不依赖系统包（避免 Ubuntu/Debian/Fedora 版本漂移导致 ABI 不一致）；FFmpeg 例外：由 `setup_ffmpeg.sh` 拷贝系统开发库到 `third_party/ffmpeg/`（已存在且不入库）。

## 6. 验证方法（待日志迁移收口后执行，本轮不执行）

1. **导出白名单**：按 §2 生成文件列表（`git ls-files` 过滤），用 `rsync --files-from` 复制到临时目录 `D:\tmp\mnp-public`；不得用 `git archive`（会把私有文件一起带出）。
2. **建仓**：临时目录内 `git init`、`git add -A`、一次提交。
3. **干净 clone**：`git clone file:///D:/tmp/mnp-public D:/tmp/mnp-clone`。
4. **按 `docs/BUILD.md` 构建**：
   - Windows：vcpkg 安装 → `scripts/fetch_ffmpeg_win.sh` → configure → `--target jishi_player`；
   - Linux：apt 依赖 → `./setup_ffmpeg.sh` → `cmake -S . -B build` → `--build build -j`。
5. **判据**：
   - 产出 `build-win/Release/jishi_player.exe` 或 `build/jishi_player`；
   - `dumpbin /dependents`（Windows）/ `ldd`（Linux）只依赖系统库与随包 DLL；
   - `--target dist`、`--target sdk` 也能产出；
   - clone 目录中不含任何 `tests/`、`bench/`、`tools/`、报告、`.m3u`、`.ppm`。
6. **反证**：临时删掉 `third_party/libass/lib/libass.a` 与任一 `src/*.cpp`，configure/build 必须失败；证明白名单不是"多带文件才编得过"。
7. 记录：白名单文件数/体积、两平台构建耗时、产物体积、依赖清单。

## 7. 提交前自检

```bash
# 只允许白名单路径
git status --porcelain | awk '{print $2}' | grep -v -E '^(src|include|cmake|third_party|assets|docs|examples|python|scripts)/' \
  | grep -v -E '^(CMakeLists.txt|third_party_libs.cmake|README.md|LICENSE|BUILD_NOTES.md|FFMPEG_SETUP.md|setup_ffmpeg.sh|.gitignore|.gitattributes)$'
# 大文件检查（>5MB 必须已在 §4 登记）
git ls-files -z | xargs -0 -I{} sh -c 'test -f "{}" && s=$(wc -c < "{}") && [ $s -gt 5242880 ] && echo "$s {}"'
# 敏感内容检查
git grep -nE '(udp://|rtp://|rtsp://|igmp://|\b(22[4-9]|23[0-9])\.[0-9.]+\b|#EXTM3U|ghp_|github_pat_)'
```

## 附录 A：`.gitignore` 内容（已落盘到仓库根 `.gitignore`）

> 导出快照时 `.gitignore` 本身属于白名单（仓库配置），随快照提交。

```gitignore
# ===== 构建产物 =====
build/
build-tsan/
# 覆盖 build-asan/、build-win/、build_win_vcpkg/ 等
build*/
build_win_vcpkg*
build_win_*.log*
dist/

# ===== 测试/门禁/私有资产 =====
# 目录级忽略（替代逐文件白名单）
tests/
bench/
tools/
BLUEPRINT.md
OPTIMIZATION_RECORD.md
SUBTITLE_IMPLEMENTATION.md
AGENTS.md
LIBASS_INTEGRATION.md
docs/LOGGING.md
docs/TSAN.md
BENCHMARK_REPORT_*.md
REPO_AUDIT_*.md
auto_verify.sh
compare_benchmark.sh
monitor_player.sh
test_render_backends.sh
test_subtitle.srt
.github/

# ===== 日志/截图/dump =====
log/
*.log
screenshot_*.ppm
*.ppm
*.dump
*.core
.trae/
.screenshots/

# ===== 播放源/媒体样本（红线）=====
*.m3u
*.m3u8
*.ts
*.m4s
*.mpd
*.mp4
*.mkv
*.flv

# ===== 本地脚本/配置 =====
play_hls.sh
play_hls.bat
mnp_win_play.bat
run_linux_player.bat
.jishi_player.conf
.jishi_player.conf.example

# ===== 凭据 =====
gh_token.txt
.env
*.pem
*.key

# ===== Python =====
__pycache__/
*.pyc

# ===== 第三方获取目录/脚手架 =====
third_party/ffmpeg/
third_party/ffmpeg-win/
third_party/ffmpeg.deepin-bundled/
third_party/**/tmp/
third_party/**/src/*-stamp/
third_party/fontconfig/var/cache/
# 待 fontconfig/bin 移出后启用
third_party/fontconfig/bin/

# ===== 临时文件 =====
*.tmp
```

> `bench/setup_windows_deps.sh` 已迁到 `scripts/`，`bench/` 整目录忽略已启用；公开侧通过 `scripts/setup_windows_deps.sh` 获取 Windows 依赖。
