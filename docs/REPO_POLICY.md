# 仓库提交策略（REPO_POLICY）

> 适用范围：MyNextPlayer 公开仓库（GitHub 仓库自 2026-12-16 起为 **public**）
> 判定口径：**别人 clone 下来就能直接编出可执行文件，不多一个字节。**
> 本文件是白名单的唯一权威来源；新增例外必须先写入本文件，再提交。
>
> **public 状态带来的两条新约束**
> 1. 任何入库文件（源码、注释、文档、测试、脚本）不得出现 token/私钥/内网 IP/用户目录绝对路径；
>    提交前必须跑 `pwsh scripts/check_repo_hygiene.ps1`，输出须为 `HYGIENE|OK|files=N|hits=0`（见 §7）。
> 2. GitHub 托管 runner 对公开仓库不计分钟数，`.github/workflows/build.yml` 三作业
>    （build-linux / build-windows / release）常态可绿；云端仍只构建与打包，不跑测试。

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
| 依赖获取脚本 | `setup_ffmpeg.sh`、`scripts/setup_windows_deps.sh`、`scripts/fetch_ffmpeg_win.sh`、`scripts/fetch_static_deps_win.sh`、`scripts/build_linux_deps.sh`、`scripts/make_static_deps_bundle_win.sh` | `docs/BUILD.md` 的 Linux/Windows/打包流程逐条引用 |
| 打包脚本 | `scripts/make_appimage_linux.sh`、`scripts/make_linux_packages.sh` | 生成 Linux 分发物（AppImage / deb / rpm / tar.gz）；产物一律不入库；由云端 `.github/workflows/build.yml` 直接调用 |
| 卫生门禁 | `scripts/check_repo_hygiene.ps1` | public 仓库提交前扫描：token/私钥/内网 IP/用户目录绝对路径；`-SelfTest` 为负样本自检 |
| 依赖清单 | `third_party/MANIFEST.md` | 第三方库版本、来源、许可证与校验对照 |
| Linux 依赖（不入库） | 由 `scripts/build_linux_deps.sh` 源码编到 `MNP_DEPS_PREFIX`；仅 `third_party/fontconfig/etc` 文本配置入库 | 见 §5.1，预编译 `.a` 已于 `898de6e` 移除 |
| Windows FFmpeg（不入库） | 由 `scripts/fetch_ffmpeg_win.sh`（BtbN 包）或 `scripts/fetch_static_deps_win.sh`（Releases 静态依赖包）获取 | DLL 与静态库均不入库，见 §5.2 |
| GL/KHR 头 | `third_party/GL/**`、`third_party/KHR/**` | Windows SDK 只有 GL 1.1 |
| 字体 | `assets/fonts/DejaVuSerif.ttf` 及其许可证 | `cmake/embed_font.py` 构建期嵌入 |
| 图标资源 | `assets/icons/**` | Windows `.rc` 与 Linux `hicolor` 引用；各档均从源图独立重采样 |
| SDK 绑定 | `python/mnp_sdk.py`、`mnp_control.py`、`mnp_media_client.py`、`mnp_media_rest.py` | 不含 `test_*` |
| SDK 文档 | `docs/API_GUIDE.md`、`docs/KERNEL_API.md`、`docs/SWITCHES.md` | 对外接入手册、API 调用与开关说明 |
| 构建文档 | `README.md`、`docs/BUILD.md`、`BUILD_NOTES.md`、`docs/FFMPEG_SETUP.md`、`docs/REPO_POLICY.md` | 最小构建说明；`FFMPEG_SETUP.md` 当前在根目录，迁移后入 `docs/` |
| 设计路线文档 | `docs/NEXT_STEPS.md` | 尚未落地的平台能力路线（VK 零拷贝互操作、Wayland 原生窗口），含实测能力表与验收口径 |
| 许可证 | `LICENSE`（GPL-3.0 全文）、`THIRD_PARTY_NOTICES.md`、`third_party/**/LICENSE*` | FFmpeg Windows 包自带 `LICENSE.txt`，其余库的声明见 notices |
| 仓库元数据 | `.gitignore`、`.gitattributes` | — |
| 示例 | `examples/**` | SDK 调用示例，可公开 |

## 3. 禁止提交（私有 / 本地资产）

| 类别 | 路径/模式 | 原因 |
|---|---|---|
| 测试与门禁 | `tests/**`、`bench/**`（除已迁出的依赖脚本）、`tools/**` | ctest 输入、片源夹具、日志门禁属私有。**例外（已入库，随仓库发布）**：`tests/TEST_HOOKS.md`、`tools/check_logs.py`、`tools/check_test_hooks.py`、`tools/log_baseline.txt`、`tools/check_repo_policy.py` —— 它们是提交前门禁的契约与基线，缺了门禁无法运行 |
| 开发记录 | `BLUEPRINT.md`、`OPTIMIZATION_RECORD.md`、`SUBTITLE_IMPLEMENTATION.md`、`AGENTS.md`、`LIBASS_INTEGRATION.md`、`TOOLS.md`、`FIELD_OWNERSHIP.md` | 内部规划与规范；`TOOLS.md` 是本地脚本/工具地图，`FIELD_OWNERSHIP.md` 是持久化配置字段归属表 |
| 内部文档/契约 | `docs/LOGGING.md`、`docs/TSAN.md` | 内部约定与契约，集成方不需要 |
| 报告 | `BENCHMARK_REPORT_*.md`、`REPO_AUDIT_*.md`、任何 benchmark/审计报告 | 测试过程产物 |
| 日志/截图/dump | `*.log`、`log/`、`screenshot_*.ppm`、`*.ppm`、`*.dump` | 运行期产物 |
| 构建产物/本地临时目录 | `build*/`、`dist/`、`out/`、`*.exe`、`*.dll`、`*.so`、`*.a`（`third_party/` 除外）、`*.obj`、`*.pdb` | 可再生成或本地一次性临时文件（`out/` 为本地临时脚本/产物目录，不入库也不强删） |
| 工具目录 | `.trae/`、`.screenshots/`、`.vscode/`（若含本地配置）、`.qoder/`、`.workbuddy/`、`.codebuddy/` | 本机工具；三个 agent 目录含项目记忆/内部规范，公开快照必须排除 |
| 播放源/媒体 | 任何 `.m3u`、`.m3u8`、`.ts`、`.m4s`、`.mp4`、`.mkv`、`.mpd`、抓包、截图样本 | **敏感 + 体积** |
| 一次性脚本 | `auto_verify.sh`、`compare_benchmark.sh`、`monitor_player.sh`、`test_render_backends.sh`、压测/探针脚本 | 私有测试资产 |
| 本地启动 | `play_hls.sh/.bat`、`mnp_win_play.bat`、`run_linux_player.bat`、`.jishi_player.conf(.example)` | 只服务本机 |
| 本机构建脚本 | `scripts/rebuild_dist_win.bat`、`scripts/rebuild_linux_packages.sh` | 双击/本机一键重建分发物用；前者含本机 vcpkg 前缀与盘符，后者依赖本机 `/opt/jammy-rootfs` + bwrap 命名空间布局；云端 CI 不调用（`build.yml` 直接调打包脚本），公开镜像不适用 |
| 评审/变更历史草稿 | `docs/history/`、`linux.png`、`win.png` | 本机草稿与界面截图，非产品资产 |
| 字节码 | `*.pyc`、`__pycache__/` | 可再生成 |
| 脚手架 | `third_party/**/tmp/**`、`third_party/**/src/*-stamp/**` | FetchContent 中间态 |
| 凭据 | `gh_token.txt`、`.env`、`*.pem`、`*.key` | 安全红线 |

## 4. 通用红线

1. **单文件 > 5 MB 必须在本文件"例外登记"写明用途、来源、许可证与校验值**；未登记的大文件一律拒绝。
2. **二进制只允许出现在 `third_party/`**（以及 `assets/fonts/` 的字体与 `assets/icons/` 的图标位图）；`src/`、`include/`、`docs/` 内不得出现任何可执行文件或预编译库。
3. **任何 IP、端口、账号、密码、token、播放源、频道列表不得入库**（包括注释、测试 URL、示例配置）。
4. 新增例外：先改本文件，再提交；例外必须含"为什么编不过 / 为什么必须预编译"。
5. 公开仓库禁止 `git add -A`；只按白名单逐项添加，提交前跑 §7 检查。
6. **`.gitignore` 的边界**：`.gitignore` 只对**未跟踪**文件生效，对**已跟踪**文件无效。要从提交列表移除已跟踪文件，必须先 `git rm --cached <path>`（本地文件保留），再让 `.gitignore` 生效。本项目的最终方案是"新建仓库 + 单次白名单快照提交"，直接按白名单取文件建快照即可，不涉及已跟踪文件问题；只有继续在旧仓库上清理时才需要 `git rm --cached`。

### 例外登记（当前）

| 路径 | 体积 | 必要性 | 许可证 | 校验 |
|---|---|---|---|---|
| `third_party/ffmpeg-win/.../lib/*.lib` | 1.6 MB | Windows 链接必需；DLL 超 GitHub 100MB 限制 | GPLv3 | 待补 SHA256 |
| `third_party/fontconfig/etc/fonts/` | 6.4 KB | `tests/`、`bench/` 以 `FONTCONFIG_FILE` 引用（文本配置，非库） | MIT 风格 | N/A |

> Linux 字幕栈的预编译 `.a` 已于提交 `898de6e` 移除，不再有需要例外登记的大文件；
> 现有 Linux 依赖全部由 `scripts/build_linux_deps.sh` 在构建机上源码编译，不入库。

## 5. 第三方库方案

### 5.1 清单

| 库 | 版本 | 来源 | 许可证 | 已跟踪体积 | 编译必需 | 静态链接 |
|---|---|---|---|---|---|---|
| libass | 上游最新（构建时解析，本轮 0.17.5） | `github.com/libass/libass` | ISC | 0（编到 `MNP_DEPS_PREFIX`，不入库） | 是 | 否（共享） |
| FreeType | 同上（2.15.0） | `gitlab.freedesktop.org/freetype` | FTL / GPLv2 | 0 | 是 | 否（共享） |
| FriBidi | 同上（1.0.18） | `github.com/fribidi/fribidi` | LGPL-2.1+ | 0 | 是 | 否（共享） |
| HarfBuzz | 同上（15.1.0） | `github.com/harfbuzz/harfbuzz` | MIT | 0 | 是 | 否（共享） |
| Fontconfig | 同上（2.16.0，expat 后端） | `gitlab.freedesktop.org/fontconfig` | MIT 风格 | 6.4 KB（仅 `etc/fonts`） | 是 | 否（共享） |
| Khronos GL | glext/wglext | `registry.khronos.org` | Khronos/MIT | 0.86 MB | Windows 必需 | N/A |
| KHR 头 | khrplatform.h | `registry.khronos.org` | Apache-2.0/MIT | 0.01 MB | 是 | N/A |
| FFmpeg (Win) | 9.0 BtbN gpl-shared | `github.com/BtbN/FFmpeg-Builds` | GPLv3 | include 1.3 + `.lib` 1.6（DLL 未跟踪） | 是 | 默认共享；静态需 `MNP_STATIC_LIB=ON` |
| FFmpeg (Linux) | 9.0.2 源码编 | `ffmpeg.org/releases` | GPLv3 | 0（编到 `MNP_DEPS_PREFIX`） | 是 | 否（共享） |
| DejaVuSerif | 2.37 | `dejavu-fonts.github.io` | Bitstream Vera | 0.36 MB | 构建期嵌入 | N/A |

> 入库体积现状：字幕栈改为源码编到 `MNP_DEPS_PREFIX` 后，仓库只剩
> `fontconfig/etc/fonts`（6.4 KB）；旧预编译库已于提交 `898de6e` 移除。

### 5.2 双平台策略

**Windows：预编译包 + 锁定校验（不自编 FFmpeg）**

- 提交：`third_party/ffmpeg-win/<固定目录名>/include/` + `lib/*.lib|*.def`（约 2.9 MB）。
- 不提交：`bin/*.dll`。`avcodec-63.dll` 为 113.5 MiB，**超过 GitHub 单文件 100 MB 硬上限**，无法入库；走脚本 `scripts/fetch_ffmpeg_win.sh`：
  - 固定 URL（不可变 autobuild 标签，勿用滚动 `latest`）：
    `https://github.com/BtbN/FFmpeg-Builds/releases/download/autobuild-2026-11-07-12-47/ffmpeg-n9.0.2-48-gd4070a14ce-win64-gpl-shared-9.0.zip`
  - 固定 SHA256（首次下载后写入脚本并人工复核）
  - 解压到 `third_party/ffmpeg-win/`，构建后把 `bin/*.dll` 复制到 `build-win/Release/`
- 其余库（libass/freetype/fribidi/harfbuzz/fontconfig/sdl2/vulkan-*）由 vcpkg `x64-windows-static-md` 安装；**不使用** `vcpkg.json` / manifest 版本锁（原因见 `docs/BUILD.md` §1.4），`scripts/setup_windows_deps.sh` 按端口名安装（不带版本号），实际版本以 `docs/BUILD.md` §1.4 的实测表为准。
- 运行时 DLL 与 GPL 合规：随 `dist/` 分发时保留 `LICENSE.txt` 与源码获取说明（GPLv3 义务）。
- `MNP_STATIC_LIB=ON` 时改用 vcpkg 静态 FFmpeg（首次编译久，不作为默认路径）。

**Linux：依赖一律源码获取，编译到 `MNP_DEPS_PREFIX`**

- Linux：`scripts/build_linux_deps.sh` 固定默认版本与 SHA256，从上游归档源码编到 `/opt/mnp`
  （可用 `MNP_DEPS_PREFIX` 改）；`third_party_libs.cmake` 的 Linux 分支只链接该前缀
  下的共享库，头文件也取自同一前缀。
- 仓库不再保存任何 Linux 预编译库：旧静态库批已于提交 `898de6e` 移除（原因见
  `third_party/MANIFEST.md` §3）；旧预置 FFmpeg 包 `third_party/ffmpeg.deepin-bundled`
  （153 文件 / 64,612,246 字节）也已删除（见 `third_party/MANIFEST.md` §2）。
- 外部库缺失时脚本直接报错退出，不允许 configure 静默关闭能力
  （见 `docs/BUILD.md` §2.1“静默降级拦截”）。
- 基线固定 jammy（glibc 2.35），不为 EOL 版本垫兼容（见 `docs/BUILD.md` §0.1）。

## 6. 验证方法（待日志迁移收口后执行，本轮不执行）

1. **导出白名单**：按 §2 生成文件列表（`git ls-files` 过滤），用 `rsync --files-from` 复制到临时目录 `D:\tmp\mnp-public`；不得用 `git archive`（会把私有文件一起带出）。
2. **建仓**：临时目录内 `git init`、`git add -A`、一次提交。
3. **干净 clone**：`git clone file:///D:/tmp/mnp-public D:/tmp/mnp-clone`。
4. **按 `docs/BUILD.md` 构建**：
   - Windows：vcpkg 安装 → `MNP_STATIC_DEPS_SHA256=<release-sha256> bash scripts/fetch_static_deps_win.sh` → configure → `--target jishi_player`；
   - Linux：apt 依赖 → `./setup_ffmpeg.sh` → `cmake -S . -B build` → `--build build -j`。
5. **判据**：
   - 产出 `build-win/Release/jishi_player.exe` 或 `build/jishi_player`；
   - `dumpbin /dependents`（Windows）/ `ldd`（Linux）只依赖系统库与随包 DLL；
   - `--target dist`、`--target sdk` 也能产出；
   - clone 目录中不含任何 `tests/`、`bench/`、`tools/`、报告、`.m3u`、`.ppm`。
6. **反证**：临时把 `MNP_DEPS_PREFIX`（默认 `/opt/mnp`）改名，或删掉任一 `src/*.cpp`，configure/build 必须失败；证明白名单不是"多带文件才编得过"。
7. 记录：白名单文件数/体积、两平台构建耗时、产物体积、依赖清单。

## 7. 提交前自检

```bash
# 白名单路径检查（失败退出码非 0；支持 rename 记录）
python3 tools/check_repo_policy.py
# 大文件检查（>5MB 必须已在 §4 登记）
git ls-files -z | xargs -0 -I{} sh -c 'test -f "{}" && s=$(wc -c < "{}") && [ $s -gt 5242880 ] && echo "$s {}"'
# 敏感内容检查
git grep -nE '(udp://|rtp://|rtsp://|igmp://|\b(22[4-9]|23[0-9])\.[0-9.]+\b|#EXTM3U|ghp_|github_pat_)'
# public 仓库卫生扫描（tracked 文件：token/私钥/内网 IP/用户目录绝对路径；须输出 HYGIENE|OK|files=N|hits=0）
pwsh scripts/check_repo_hygiene.ps1
```

## 8. 平台归属与私有资源

两端（Windows / Linux）共用同一分支，但改动按下列归属执行，避免互相覆盖：

| 范围 | 归属 | 规则 |
|---|---|---|
| `src/video/out/d3d11_*`、`src/platform/win32_*`、`src/core/audio/wasapi_*`、`src/platform/mnp_gl_loader_*` | Windows | 只能在 Windows 侧改；CMake 必须放在 `if(WIN32)` 列表，或文件内部整体 `#ifdef _WIN32` 以保证 Linux 编成空 TU |
| `src/core/audio/pulse_*`、`src/platform/window_x11_egl.cpp`、`vaapi_egl.c` 等 | Linux | 只能在 Linux 侧改；CMake 必须放在 `if(NOT WIN32)` 列表 |
| `src/pipeline/`、`src/render/`、`src/ui/`、`include/`、根/`src/core` 的 `CMakeLists.txt` | 共享 | 改动必须两端可编；平台差异用 `#ifdef _WIN32` / CMake `if(WIN32)`，不得把平台专属源文件无条件塞进共享 target |
| `tests/`、`tools/`、`bench/`、`AGENTS.md`、`docs/LOGGING.md`、`docs/TSAN.md` | 私有 | 只留本机，不入库、不推送；远端仓库只保证 `MNP_BUILD_TESTS=OFF` 能编出二进制 |

同步方式：两端用 `git fetch && git pull` 取同一提交；**不要整目录拷贝**（会把本地私有测试和本机生成物带过去，诱发无意义的互相修改）。平台专属拆分完成并验证后，只提交该平台的源文件与必要的共享 CMake 条件；共享文件被一个平台改动时，另一个平台必须至少完成一次构建验证。

## 9. 注释规范（禁止阶段编号）

注释只写"做什么 / 为什么"，不写蓝图、阶段、任务、批次、档位、序号。以下编号一律不得出现在源码注释（含 CMake、`.def`、着色器内嵌注释）：

- 章节/蓝图：`第N章`、`蓝图 x`、`蓝图 X 项`、`Phase x`、`批次/阶段/步骤/档位`
- 功能编号：`Pn`、`Rn`、`Sn`、`Mn`、`Fn`、`An`、`Dn`、`Tn`、`Qn`、`W-xx`、`VK-Rn`、`R-Pn`
- 任务编号：`任务A`、`任务C`、`任务D`、`#issue`（历史来源写进私有优化记录，不写进代码）

允许的形式：

- 方括号只作**语义主题标签**（≤12 字），如 `【音画同步】`、`【直播守卫】`、`【联合起播】`；不得带编号、日期、批次。
- 格式名/百分位/按键名/测试用例 ID 不是阶段编号，可保留：`P010`、`R8/R16`、`S16`、`PPM`、`P95`、`F1~F12`、`test_audio_ring T7`。
- 一段注释只解释一个机制；先写行为，再写原因与可复现的实测结论。

自检（新增注释应保持为空）：

```bash
grep -rnE '【(第[0-9]+章|蓝图|任务[A-Z]|[PRSTBMFADGQK][0-9]+([ ·]|】))|R-P[0-9]|W-[①-⑩]|T[0-9]+-[①-⑩]|//.*(Batch|Phase)[[:space:]]*[0-9]+|/\*.*(Batch|Phase)[[:space:]]*[0-9]+|#.*(Batch|Phase)[[:space:]]*[0-9]+' src include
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
# 本地一次性脚本与临时产物目录（不入库）
out/

# ===== 测试/门禁/私有资产 =====
# 目录级忽略（替代逐文件白名单）
tests/
bench/
tools/
# 门禁契约例外（已跟踪，不受上面目录忽略影响）：
# tests/TEST_HOOKS.md、tools/check_logs.py、tools/check_test_hooks.py、tools/log_baseline.txt
.qoder/
.workbuddy/
.codebuddy/
BLUEPRINT.md
OPTIMIZATION_RECORD.md
SUBTITLE_IMPLEMENTATION.md
AGENTS.md
LIBASS_INTEGRATION.md
TOOLS.md
docs/LOGGING.md
docs/TSAN.md
BENCHMARK_REPORT_*.md
REPO_AUDIT_*.md
auto_verify.sh
compare_benchmark.sh
monitor_player.sh
test_render_backends.sh
test_subtitle.srt
# .github 私有；仅放行云端纯构建流水线（构建+打包+产物上传，不含测试）
.github/*
!.github/workflows/
.github/workflows/*
!.github/workflows/build.yml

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
third_party/**/tmp/
third_party/**/src/*-stamp/

# ===== 临时文件 =====
*.tmp
```

> `bench/setup_windows_deps.sh` 已迁到 `scripts/`，`bench/` 整目录忽略已启用；公开侧通过 `scripts/setup_windows_deps.sh` 获取 Windows 依赖。
