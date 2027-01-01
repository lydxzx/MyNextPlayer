#include "pipeline/async_pipeline.h"
#include "util/detached_thread.h"      // 退出收尾读 detach 线程存活计数
#include "util/thread_factory.h"       // 线程构造可注入收口（默认等价裸 std::thread）
#include "core/config/mnp_env.h"
#include "subtitle/osd_manager.h"
#include "core/config/config.h"
#include "core/plugin/plugin_manager.h"
#include "pipeline/startup_probe.h"
#include "pipeline/diag_ring.h"        // 【常开自诊断】首行 head 注入（落盘文件名用）
#include "render/render_backend.h"   // 收口日志要说清"到底哪个后端在画"，用那份唯一的表
#include "platform/platform_window.h"  // 窗口系统（GL 探测）
#include "platform/vk_loader_win32.h"  // 单文件 exe：内嵌 vulkan-1.dll 的释放/加载
#include "media/mnp_media.h"          // 【媒体层】历史/续播在内核外
#include "util/log.h"                  // 日志分级/环形缓冲/出错落盘
#include "util/mnp_home.h"             // 家目录唯一入口
#include "control/playlist_state.h"    // 播放列表状态 JSON 组装（宿主 sink 用）
#include "util/utf8_file.h"            // UTF-8 路径打开（字幕自动探测）
#include "util/subtitle_autodetect.h"  // 同名外挂字幕候选探测

#include <string>
#include <vector>
#include <memory>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <chrono>
#include <thread>
#include <iostream>   // 构建标识行

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>   // CommandLineToArgvW
#endif

extern "C" {
    #include <libavutil/log.h>
    #include <SDL2/SDL.h>
    #include <string.h>
    #include <signal.h>
    #include <fcntl.h>
    #include <time.h>
}

// 【媒体层】内核外历史文件：与配置文件分开，内核不读不写。
static std::string mediaHistoryPath() {
    // 家目录语义统一走 util/mnp_home.h（Windows 原生进程没有 HOME）。
    const std::string home = jishi::util::homeDirUtf8();
    return (home.empty() ? std::string(".") : home) + "/.mnp_media_history";
}

// 【媒体层】原生宿主与 Qt 共用 mnp_media：这里是宿主侧的小工具，不复制列表状态。
static std::string mediaUrlAt(MnpMediaList* list, int index) {
    char buf[65536] = {0};
    if (!list || index < 0) return std::string();
    if (mnp_media_get(list, index, buf, sizeof(buf)) <= 0) return std::string();
    return std::string(buf);
}

static std::string mediaCurrentUrl(MnpMediaList* list) {
    return mediaUrlAt(list, mnp_media_current(list));
}


// ===================================================================
// 【Windows 构建适配】POSIX I/O 在 MSVC 下带下划线前缀
// （_open / _write / _close / _unlink），且没有 <unistd.h>。
// 这里用**内联函数**收口而不是宏：宏会把 STL / SDL 头文件内部的同名
// 符号一并替换掉，造成难以定位的编译错误。
// ===================================================================
#ifdef _WIN32
#include <io.h>
#include <process.h>   // _exit
#include <direct.h>
#include <stdlib.h>    // _putenv_s
#include <windows.h>   // GetModuleFileNameA
#include <objbase.h>   // CoInitializeEx（渲染线程自己初始化 COM）
namespace {
inline int mnp_open_w(const char* p, int flags, int mode) { return _open(p, flags, mode); }
inline int mnp_write_fd(int fd, const void* b, unsigned n) { return _write(fd, b, n); }
inline int mnp_close_fd(int fd) { return _close(fd); }
inline int mnp_unlink(const char* p) { return _unlink(p); }
// setenv(name, value, overwrite) → MSVC 的 _putenv_s（本身就是覆盖语义）
inline int mnp_setenv(const char* name, const char* value) { return _putenv_s(name, value); }
// 删除环境变量（MSVC 用 _putenv_s(name, "") 移除，语义同 unsetenv）
inline void mnp_unsetenv(const char* name) { _putenv_s(name, ""); }

// exe 所在目录（用于定位项目根的 third_party/...）
inline std::string mnp_exe_dir() {
    char buf[MAX_PATH];
    DWORD n = GetModuleFileNameA(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return "";
    std::string p(buf, n);
    size_t slash = p.find_last_of("\\/");
    return slash == std::string::npos ? "" : p.substr(0, slash);
}
}  // namespace
#else
#include <unistd.h>
#include <limits.h>
#include <sys/stat.h>   // fchmod：崩溃标记只给属主读写
namespace {
inline int mnp_open_w(const char* p, int flags, int mode) { return open(p, flags, mode); }
inline int mnp_write_fd(int fd, const void* b, unsigned n) { return (int)write(fd, b, n); }
inline int mnp_close_fd(int fd) { return close(fd); }
inline int mnp_unlink(const char* p) { return unlink(p); }
inline int mnp_setenv(const char* name, const char* value) { return setenv(name, value, 1); }
inline void mnp_unsetenv(const char* name) { unsetenv(name); }

inline std::string mnp_exe_dir() {
    char buf[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n <= 0) return "";
    buf[n] = '\0';
    std::string p(buf);
    size_t slash = p.find_last_of('/');
    return slash == std::string::npos ? "" : p.substr(0, slash);
}
}  // namespace
#endif

// 【真机修复】定位项目根的 fontconfig 配置：从 exe 目录逐级向上找
// third_party/fontconfig/etc/fonts/fonts.win.conf（最多 4 层）。
// exe 在 <root>/build-win/Release/，向上 3 级即到项目根。
static std::string findFontconfigConf() {
    std::string dir = mnp_exe_dir();
    if (!dir.empty()) {
        const char* rel = "/third_party/fontconfig/etc/fonts/fonts.win.conf";
        for (int i = 0; i < 4 && !dir.empty(); ++i) {
            std::string cand = dir + rel;
            FILE* f = fopen(cand.c_str(), "rb");
            if (f) { fclose(f); return cand; }
            size_t slash = dir.find_last_of("/\\");
            if (slash == std::string::npos) break;
            dir = dir.substr(0, slash);
        }
    }
#ifndef _WIN32
    // Linux 发布包把库私有化后，编译期前缀 /opt/mnp/etc/fonts 在目标机并不
    // 存在（随包只带 fonts.conf 文本），此时退回发行版配置：否则 fontconfig
    // 报 "Cannot load default config file"，引导窗提示与字幕字体全部失效。
    if (FILE* f = fopen("/etc/fonts/fonts.conf", "rb")) {
        fclose(f);
        return "/etc/fonts/fonts.conf";
    }
#endif
    return "";
}

// 启动分段计时：见 include/pipeline/startup_probe.h（跨文件共用，
// async_pipeline.cpp 内的细粒度阶段也走同一打点器）
#define startupTimerInit() mnpStartupProbeInit()
#define startupTick(phase) mnpStartupProbeTick(phase)

// ===================================================================
// 崩溃自恢复：信号处理器记录崩溃现场（信号号 + 当前文件），
// 下次启动提示并可自动续播（进度已由 3s 节流落盘保存）。
// 处理器内只使用 async-signal-safe 调用（open/write/close/_exit）。
// ===================================================================
namespace {

char g_current_file[4096] = {0};
size_t g_current_file_len = 0;   // 与 g_current_file 同步更新，处理器内不调 strlen
char g_crash_path[4200] = {0};   // 启动时预计算：处理器内不调 getenv/snprintf

// 启动阶段预计算崩溃标记路径（必须在 installCrashHandlers 之前）。
// 旧实现处理器里查 HOME：Windows 原生进程没有 HOME ⇒ 标记写不出、恢复链路失效。
void initCrashArtifacts() {
    const char* home = mnp_home_dir();
    if (!home) return;
    const int n = snprintf(g_crash_path, sizeof(g_crash_path),
                           "%s/.jishi_player.crash", home);
    if (n < 0 || (size_t)n >= sizeof(g_crash_path)) g_crash_path[0] = '\0';
}

void crashHandler(int sig) {
    // 异步信号安全：只做 open/write/fchmod/close。路径已预计算，信号号用
    // 栈上十进制转换，不调用 getenv/snprintf/strlen（POSIX 均不在安全清单内）。
    if (!g_crash_path[0]) _exit(128 + sig);
    int fd = mnp_open_w(g_crash_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd >= 0) {
#ifndef _WIN32
        fchmod(fd, 0600);   // 旧版本留下的 0644 也一并收紧（异步信号安全）
#endif
        char num[12];
        int ni = 0;
        unsigned v = (sig < 0) ? 0u : (unsigned)sig;
        if (v == 0) {
            num[ni++] = '0';
        } else {
            char rev[12];
            int ri = 0;
            while (v > 0) {
                rev[ri++] = (char)('0' + (v % 10u));
                v /= 10u;
            }
            while (ri > 0) num[ni++] = rev[--ri];
        }
        (void)!mnp_write_fd(fd, "signal=", 7);
        (void)!mnp_write_fd(fd, num, (unsigned)ni);
        (void)!mnp_write_fd(fd, "\nfile=", 6);
        if (g_current_file_len > 0) {
            (void)!mnp_write_fd(fd, g_current_file, (unsigned)g_current_file_len);
        }
        (void)!mnp_write_fd(fd, "\n", 1);
        mnp_close_fd(fd);
    }
    _exit(128 + sig);
}

void installCrashHandlers() {
    signal(SIGSEGV, crashHandler);
    signal(SIGABRT, crashHandler);
    signal(SIGFPE, crashHandler);
    signal(SIGILL, crashHandler);
    // Windows 无 SIGBUS（该信号属 POSIX/UNIX），崩溃处理器跳过它即可
#ifndef _WIN32
    signal(SIGBUS, crashHandler);
#endif
}

// ===================================================================
// 【信号收尾】SIGINT/SIGTERM 原先走**默认动作＝直接死**：
// `plugins.shutdown("app exit")`、遥测 flush、线程 join 一条都不跑
// （观测：verify_p4.4 的 `[EXPLUGIN] shutdown` / `[Plugin] shutting down` 两项恒红，
// 日志末行停在播放中途；kill -INT 与 kill -TERM 表现相同）。
// 处理器里只做异步信号安全的一步：给当前管线置停止位（两次 relaxed store，不加锁、
// 不 join、不打日志）。真正的收尾由被中断的那个线程按正常退出路径完成。
// ===================================================================
volatile sig_atomic_t g_quit_sig = 0;

void quitHandler(int sig) {
    // 异步信号安全：只写 sig_atomic_t 并恢复默认动作，不触碰任何 C++ 对象。
    // "置停止位"的语义由会话内的看护线程（普通线程）转成 requestQuitFromSignal()，
    // 从而消除"信号处理器持有对象指针"的生命周期/重入问题。
    g_quit_sig = sig;
    // 同类信号第二次回到默认动作：本项目有"收尾卡在 join"的前科，
    // 必须给使用者留着硬退出的路（不能让一个坏掉的收尾把进程彻底锁死）。
    signal(sig, SIG_DFL);
}

void installQuitHandlers() {
    // SDL 会在 SDL_Init(VIDEO/EVENTS) 时装自己的 SIGINT/SIGTERM 处理器并派 SDL_QUIT；
    // 本机实测那条路**没有生效**（进程照样直接死），所以先关掉 SDL 的信号接管，
    // 让上面这个"置停止位"的处理器成为唯一入口——收尾路径与 ESC/关窗完全一致。
    SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1");
    signal(SIGINT, quitHandler);
    signal(SIGTERM, quitHandler);
}

// 读取并清除崩溃标记；返回提示文本（无标记返回空）
std::string takeCrashNotice() {
    if (!g_crash_path[0]) {
        return "";
    }
    FILE* f = fopen(g_crash_path, "r");
    if (!f) {
        return "";
    }
    char sig_line[64] = {0};
    char file_line[4096] = {0};
    if (fgets(sig_line, sizeof(sig_line), f)) {
        if (fgets(file_line, sizeof(file_line), f)) {
            size_t n = strlen(file_line);
            while (n > 0 && (file_line[n - 1] == '\n' || file_line[n - 1] == '\r')) {
                file_line[--n] = '\0';
            }
        }
    }
    fclose(f);
    mnp_unlink(g_crash_path);  // 只提示一次

    std::string notice = "上次会话异常退出（";
    notice += (strstr(sig_line, "signal=") == sig_line) ? (sig_line + 7) : "?";
    size_t sl = strlen(notice.c_str());
    if (sl && notice[sl - 1] == '\n') notice.erase(sl - 1);
    notice += "），已自动恢复播放进度";
    return notice;
}

}  // namespace

// ===================================================================
// 播放历史：最近 10 条（去重，最新在前），持久化到配置
// ===================================================================
namespace {

constexpr int HISTORY_MAX = 10;

// 打印历史时去掉查询串/片段：IPTV 常把账号令牌放在 query 里。
// 只影响终端输出，落盘仍保留完整地址（续播要用）。
std::string redactUrlForDisplay(const std::string& url) {
    const size_t cut = url.find_first_of("?#");
    return cut == std::string::npos ? url : url.substr(0, cut) + "?<redacted>";
}

// 打印历史并退出（--history）
void printHistory() {
    auto& cfg = jishi::config::ConfigManager::getInstance();
    printf("播放历史（最多 %d 条，最新在前）：\n", HISTORY_MAX);
    bool any = false;
    for (int i = 0; i < HISTORY_MAX; i++) {
        std::string p = cfg.getString(("history_" + std::to_string(i)).c_str(), "");
        if (p.empty()) {
            continue;
        }
        any = true;
        printf("  %2d. %s\n", i + 1, redactUrlForDisplay(p).c_str());
    }
    if (!any) {
        printf("  （空）\n");
    }
}

// 记录一条历史：若已存在则提到最前，否则插入队首并截断到 HISTORY_MAX
void recordHistory(const std::string& path) {
    if (path.empty()) {
        return;
    }
    // 测试/门禁进程禁止写用户配置：e2e 每开一条片源都会把带查询串的完整
    // 地址写进真实 ~/.jishi_player.conf（ctest 靠 HOME 沙箱兜底，但直接跑
    // build 里的 exe 时没有那层兜底）。
    if (mnp_env("MNP_NO_CONFIG_SAVE")) {
        return;
    }
    auto& cfg = jishi::config::ConfigManager::getInstance();
    std::vector<std::string> items;
    for (int i = 0; i < HISTORY_MAX; i++) {
        std::string p = cfg.getString(("history_" + std::to_string(i)).c_str(), "");
        if (!p.empty() && p != path) {
            items.push_back(p);
        }
    }
    items.insert(items.begin(), path);
    if ((int)items.size() > HISTORY_MAX) {
        items.resize(HISTORY_MAX);
    }
    for (int i = 0; i < HISTORY_MAX; i++) {
        std::string key = "history_" + std::to_string(i);
        if (i < (int)items.size()) {
            cfg.setString(key.c_str(), items[i]);
        } else {
            cfg.setString(key.c_str(), "");
        }
    }
    cfg.save();
}

}  // namespace

// GUI 版没有 stdout：致命错误必须弹窗，否则双击后只是"什么都没发生"。
// 控制台版（有可用标准输出）维持原有输出，不打断脚本/门禁。
//
// 一律走 MessageBoxW：项目全局开了 /utf-8，窄字面量与运行时拼出的路径都是
// UTF-8 字节；MessageBoxA 会按当前 ANSI 代码页(936/GBK) 解码 ⇒ 中文乱码。
// 正文由字面量 + argv/filesystem 路径在运行期拼成，统一 MultiByteToWideChar
// 转宽比混用 L"" 更可靠，也覆盖了文件名里的中文。
void guiNotice(const std::string& text, unsigned icon, bool withLogPath) {
#ifdef _WIN32
    if (jishi::log::consoleAvailable()) return;
    std::string msg = text;
    if (withLogPath) {
        msg += "\n\n日志文件: ";
        msg += jishi::log::filePath().empty() ? std::string("(不可写)")
                                              : jishi::log::filePath();
    }
    auto toWide = [](const std::string& s) {
        if (s.empty()) return std::wstring();
        const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(),
                                          static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return std::wstring();
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()),
                            w.data(), n);
        return w;
    };
    const std::wstring wmsg = toWide(msg);
    MessageBoxW(nullptr, wmsg.c_str(), L"MyNextPlayer", MB_OK | icon);
#else
    (void)text;
    (void)icon;
    (void)withLogPath;
#endif
}

void fatalNotice(const std::string& reason) {
#ifdef _WIN32
    guiNotice(reason, MB_ICONERROR, true);
#else
    (void)reason;
#endif
}

// 双击启动且没有文件参数不是故障：给中性引导，不用红叉。
void welcomeNotice() {
#ifdef _WIN32
    guiNotice("把视频文件拖到本程序图标上即可播放；\n也可以在命令行传入文件路径。",
              MB_ICONINFORMATION, false);
#endif
}

// 引导文字跟随系统语言（中文系统中文，其余英文）。
// 但"中文系统"不等于"这个后端画得出中文"：X11 核心字体/SDL 无文字栈时，
// 中文会变成方块（用户无法区分是缺字体还是程序坏了）⇒ 能力不足一律用英文。
bool pickerUiIsChinese() {
#ifdef _WIN32
    return PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_CHINESE;
#else
    const char* lc = std::getenv("LC_ALL");
    if (!lc || !*lc) lc = std::getenv("LC_MESSAGES");
    if (!lc || !*lc) lc = std::getenv("LANG");
    return lc && std::strstr(lc, "zh");
#endif
}

// 引导窗实际会画的两段中文。CJK 能力探测拿这两段拼起来做样本：字体必须
// 覆盖到每一个字才允许用中文，否则整段退回英文（宁可英文，也不出方块）。
const char kPickerZhHint[] = "把视频文件拖到这里，或拖到程序图标上";
const char kPickerZhOpenFail[] = "无法打开这个文件，请拖入视频文件";

bool pickerUseChinese() {
    if (!pickerUiIsChinese()) return false;
    const std::string sample =
        std::string(kPickerZhHint) + " " + kPickerZhOpenFail;
    return jishi::platform::platformCanRenderCjk(sample.c_str());
}

const char* pickerHintText() {
    return pickerUseChinese() ? kPickerZhHint
                              : "Drag a video file here, or drop it onto the app icon";
}

// 拖进来的东西打不开：留在窗口里说明（不弹系统 MessageBox），继续等下一次拖放。
const char* pickerOpenFailText() {
    return pickerUseChinese() ? kPickerZhOpenFail
                              : "Cannot open this file. Please drop a video file.";
}

// FFmpeg 会把纯文本当"流"打开（tty 分解器 + ansi/bintext/xbin/idf 字符画解码器），
// 所以这里**不再**用"流类型白名单"预判能不能播：那样做等于把判定权从管线手里抢走，
// 还会让"拖到图标"（argv 直通）与"拖进窗口"（探针）走出两种结果。
// 两个入口现在都只做同一件事：按内容把文件入列，能不能播由管线打开后自己判定；
// 判定失败就回到引导窗提示并保留窗口（见 main 里的 retry 支），不退出。

struct DropPickerResult {
    bool quit = false;
};

// 两条入口（命令行参数 / 引导窗拖放）共用的入列规则：
//   按内容判定是不是清单（扩展名不参与），清单展开成多条，其它当单条媒体。
// 返回真正入列的条数；0 = 这个文件既不是可解析的清单，也没能进列表。
int enqueueMediaPath(MnpMediaList* list, const std::string& path) {
    if (mnp_media_is_playlist_file(path.c_str())) {
        const int n = mnp_media_load_m3u(list, path.c_str());
        if (n < 0) {
            // 超限与 IO 失败分开记录：前者是拒收（不截断），后者是读不了。
            fprintf(stderr,
                    "[Playlist] playlist.load state=fail rc=%d reason=%s path=%s\n",
                    n, n == MNP_MEDIA_ERR_LIMIT ? "limit" : "io", path.c_str());
            return 0;
        }
        printf("[Playlist] M3U loaded %d item(s): %s\n", n, path.c_str());
        fflush(stdout);
        return n;
    }
    if (mnp_media_add(list, path.c_str()) < 0) {
        fprintf(stderr, "[Playlist] add failed: %s\n", path.c_str());
        return 0;
    }
    return 1;
}

// 引导窗：等一次拖放并按上面的同一套规则入列。入列失败就留在窗口里提示、
// 继续等下一次拖放（不静默、不退出）。
DropPickerResult runDropPicker(MnpMediaList* list, const char* hint) {
    DropPickerResult r;
    std::unique_ptr<jishi::platform::IWindowSystem> ws(
        jishi::platform::createWindowSystem());
    if (!ws) {
        r.quit = true;
        return r;
    }
    jishi::platform::WindowConfig cfg;
    cfg.width = 960;
    cfg.height = 540;
    cfg.title = "MyNextPlayer";
    cfg.gl = true;
    cfg.deferShow = false;
    cfg.hint = hint ? hint : pickerHintText();
    if (!ws->createWindow(cfg)) {
        // 建窗失败（无显示/上下文不可用）：退回图标引导，不静默退出。
        welcomeNotice();
        r.quit = true;
        return r;
    }

    std::vector<std::string> dropped;
    while (!r.quit) {
        ws->pumpEvents();
        jishi::platform::MnpEvent ev;
        while (ws->pollEvent(ev)) {
            if (ev.type == jishi::platform::MnpEventType::Quit) {
                r.quit = true;
                break;
            }
            if (ev.type == jishi::platform::MnpEventType::DropFile &&
                !ev.drop_path.empty()) {
                dropped.push_back(ev.drop_path);
            }
        }
        // 一次拖放的多个文件在同一个事件批次里到达（Win32 一个 WM_DROPFILES 就带
        // 整个 HDROP），拿到当前批次就能起播，不必再等固定收齐窗口。批次之后再来的
        // 拖放由播放器接管：PlayerController 的 DropFile 分支会 addMediaFile 追加。
        if (!dropped.empty()) {
            std::vector<std::string> batch;
            batch.swap(dropped);
            int added = 0;
            for (const auto& p : batch) {
                added += enqueueMediaPath(list, p);
            }
            MNP_LOGD_OUT("Playlist", "drop.enqueue items=%d files=%d", added,
                         static_cast<int>(batch.size()));
            if (added <= 0) {
                ws->setHintText(pickerOpenFailText());
                continue;
            }
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!r.quit) {
        ws->setHintText(nullptr);
        jishi::platform::offerWindowSystem(ws.release());
    }
    return r;
}

// 【切台参考帧噪声限流】HLS 直播沿常落在半 GOP：FFmpeg 会按帧线程逐个报
// "Could not find ref with POC" / "Error constructing the frame RPS" /
// "Skipping invalid undecodable NALU"，一条 GOP 上百行，把真正的错误淹没。
// 这些是同一原因的重复取证（不是不同故障），汇总为 5s 一行的计数；其它
// FFmpeg 日志原样转发。真正的解码失败仍走 Decoder/ERROR 路径。
static std::atomic<int> g_rps_gap_suppressed{0};
static std::atomic<long long> g_rps_gap_last_ms{0};
// 【切台 POC 重复限流】直播沿/换台随机接入时 HEVC DPB 会报
// "Duplicate POC in a sequence"（ERROR 级，默认染红）。它只丢当前一帧，
// 下一个 IRAP 自动恢复；与上面的 RPS 族同源但原因不同，单独计数 30s 摘要。
static std::atomic<int> g_poc_dup_suppressed{0};
static std::atomic<long long> g_poc_dup_last_ms{0};

static void mnpAvLogCallback(void* avcl, int level, const char* fmt, va_list vl) {
    if (fmt) {
        const bool ref_gap =
            std::strstr(fmt, "Could not find ref with POC") != nullptr ||
            std::strstr(fmt, "Error constructing the frame RPS") != nullptr ||
            std::strstr(fmt, "Skipping invalid undecodable NALU") != nullptr;
        if (ref_gap) {
            const int n = g_rps_gap_suppressed.fetch_add(1) + 1;
            const long long now =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            const long long last = g_rps_gap_last_ms.load(std::memory_order_relaxed);
            if (last == 0 || now - last >= 30000) {
                g_rps_gap_last_ms.store(now, std::memory_order_relaxed);
                MNP_LOGW_ERR("Decoder",
                             "decode.rps_gap state=%s total=%d "
                             "reason=missing_reference_at_gop_entry",
                             n == 1 ? "begin" : "ongoing", n);
            }
            return;
        }
        const bool poc_dup =
            std::strstr(fmt, "Duplicate POC in a sequence") != nullptr;
        if (poc_dup) {
            const int n = g_poc_dup_suppressed.fetch_add(1) + 1;
            const long long now =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
            const long long last = g_poc_dup_last_ms.load(std::memory_order_relaxed);
            if (last == 0 || now - last >= 30000) {
                g_poc_dup_last_ms.store(now, std::memory_order_relaxed);
                MNP_LOGW_ERR("Decoder",
                             "decode.poc_dup state=%s total=%d "
                             "reason=stream_poc_repeat_at_live_join",
                             n == 1 ? "begin" : "ongoing", n);
            }
            return;
        }
    }
    av_log_default_callback(avcl, level, fmt, vl);
}

static void mnpResetRpsGapCounter() {
    g_rps_gap_suppressed.store(0, std::memory_order_relaxed);
    g_rps_gap_last_ms.store(0, std::memory_order_relaxed);
    g_poc_dup_suppressed.store(0, std::memory_order_relaxed);
    g_poc_dup_last_ms.store(0, std::memory_order_relaxed);
}

int main(int argc, char* argv[]) {
    // 存储区生命周期必须覆盖整个 main，不能放在内层花括号作用域里。
    std::vector<std::string> argv_utf8_storage;
    std::vector<char*> argv_utf8_ptrs;
#ifdef _WIN32
    // 把视频拖到 exe 上启动时不会经过 .bat，控制台保持默认 936(GBK)，
    // 而日志/路径是 UTF-8 → 中文显示成乱码（"迅雷下载"变"杩呴浄涓嬭浇"）。
    // 这里主动把控制台输入/输出切到 UTF-8；输出被重定向时失败无副作用。
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
    // MSVC 的 main argv 是 ANSI(ACP) 窄字符，而内部文件接口（openIfstreamUtf8、
    // FFmpeg 等）统一按 UTF-8 解析路径；改用宽命令行重新取参并转 UTF-8，
    // 保证中文文件名经命令行/拖到图标启动时与窗口内拖放行为一致。
    int wargc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
    if (wargv && wargc > 0) {
        argv_utf8_storage.reserve(static_cast<size_t>(wargc));
        argv_utf8_ptrs.reserve(static_cast<size_t>(wargc) + 1);
        bool converted_all = true;
        for (int i = 0; i < wargc; ++i) {
            const int len = static_cast<int>(wcslen(wargv[i]));
            if (len == 0) {
                argv_utf8_storage.emplace_back();
                continue;
            }
            const int un = WideCharToMultiByte(CP_UTF8, 0, wargv[i], len, nullptr,
                                               0, nullptr, nullptr);
            if (un <= 0) { converted_all = false; break; }
            std::string s(static_cast<size_t>(un), '\0');
            if (WideCharToMultiByte(CP_UTF8, 0, wargv[i], len, &s[0], un,
                                    nullptr, nullptr) != un) {
                converted_all = false;
                break;
            }
            argv_utf8_storage.push_back(std::move(s));
        }
        if (converted_all) {
            for (auto& s : argv_utf8_storage) argv_utf8_ptrs.push_back(s.data());
            argv_utf8_ptrs.push_back(nullptr);
            argc = static_cast<int>(argv_utf8_storage.size());
            argv = argv_utf8_ptrs.data();
        }
    }
    if (wargv) LocalFree(wargv);
#endif
    // 【构建标识】日志文件始终落盘，首行写 head+编译时刻；控制台按是否可用单独输出。
    char build_line[192];
    std::snprintf(build_line, sizeof(build_line), "[Build] head=%s built=%s %s",
                  MNP_BUILD_HEAD, __DATE__, __TIME__);
    jishi::log::initPlayer(build_line);
    if (jishi::log::consoleAvailable()) {
        std::fputs(build_line, stdout);
        std::fputc('\n', stdout);
        std::fflush(stdout);
    }
#ifdef _WIN32
    // 单文件 exe：先把内嵌的 vulkan-1.dll 释放并加载。失败不阻断启动——
    // 链接侧有 /DELAYLOAD，系统 loader 仍可兜底；两者都没有时仅 VK 后端不可用。
    jishi::platform::preloadEmbeddedVulkanLoader();
#endif
    // 【常开自诊断】落盘文件名/首行标注本二进制 head（须早于首次 record）
    jishi::pipeline::diag::set_build_head(MNP_BUILD_HEAD);
    startupTimerInit();   // 冷启动计时起点（必须早于任何初始化）
    // 解析命令行参数
    // 多个位置参数构成播放列表（.m3u 结尾的参数按 M3U 清单加载）
    const char* backend = nullptr;
    // 用户是否**明确**选过后端（--backend 或配置里 backend=）。选过就不替他换后端，
    // 那种情况下"静默换个能用的"才是错；只有默认路径才需要"建不起来也要能放"。
    bool user_pinned_backend = false;
    std::string hwdec_req;   // --hwdec：<后端名>|none（解码后端偏好，load 前生效）
    std::string cli_scale;   // --scale：lanczos|lanczos3|bilinear（上采样算法）
    std::string cli_sharpen; // --sharpen：0~2（亮度 unsharp 强度）
    std::string adapter_req; // --gpu-adapter：#idx | 0x10de | 卡名子串
    std::vector<std::string> media_args;
    int cli_w = 0, cli_h = 0;
    bool cli_resume = false;  // --resume：本次会话从上次进度续播
    std::vector<std::string> forced_subtitles;  // --subtitle 可重复指定
    std::vector<std::string> forced_plugins;    // --plugin 可重复指定
    int seek_stress = 0;      // 【缺陷修复】--seek-stress：seek 键压测键数（门禁）
    bool cli_verbose = false; // -v/--verbose：本次进程输出 debug 行
    bool performance_mode = false;
    std::string cli_http_headers, cli_http_referer, cli_http_ua;  // 仅内存覆盖，不写配置

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
            backend = argv[++i];
            user_pinned_backend = true;
        } else if (strcmp(argv[i], "--list-gpu-adapters") == 0) {
            // 可观测出口：没有这行，"选到哪张卡"只能靠猜（门禁也判不了）
            std::string lst = jishi::core::listGpuAdapters();
            if (lst.empty()) puts("[Renderer] no DXGI enumeration on this platform");
            else fputs(lst.c_str(), stdout);
            return 0;
        } else if (strcmp(argv[i], "--gpu-adapter") == 0 && i + 1 < argc) {
            adapter_req = argv[++i];
        } else if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            // 上采样算法：lanczos|lanczos3|bilinear（等价于 MNP_SCALE，CLI 优先）
            cli_scale = argv[++i];
        } else if (strcmp(argv[i], "--sharpen") == 0 && i + 1 < argc) {
            // 亮度 unsharp 强度 0~2（等价于 MNP_SHARP，CLI 优先）
            cli_sharpen = argv[++i];
        } else if (strcmp(argv[i], "--hwdec") == 0 && i + 1 < argc) {
            // 打错名字必须当场拒，不能静默退回 AUTO——那样每次硬解实验
            // 都可能测的是"其实没生效"的配置（对手配置教训同源）。
            jishi::core::HwBackend hb;
            if (!jishi::core::hwBackendFromName(argv[i + 1], &hb)) {
                fprintf(stderr,
                        "[ERROR] --hwdec: 未知后端名 '%s'（可用：auto|none|software|"
                        "d3d11va|cuda|vaapi|vulkan|dxva2|vdpau）\n", argv[i + 1]);
                return 1;
            }
            hwdec_req = argv[++i];
        } else if (strcmp(argv[i], "--performance-mode") == 0) {
            performance_mode = true;
        } else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) {
            cli_verbose = true;   // 只影响本进程日志级别，不是产品状态
        } else if (strcmp(argv[i], "--resume") == 0) {
            // 本次会话从上次进度续播（默认关：避免片头被跳过）
            cli_resume = true;
        } else if (strcmp(argv[i], "--audio-devices") == 0) {
            // 可观测出口：打印**当前后端能选中的**输出端点（不初始化窗口）。
            // 门禁与用户都需要它——没有这行，"选到哪个端点"只能靠猜。
            const auto devs = AudioOutput::listDevicesDetailed();
            for (const auto& d : devs) {
                printf("[Audio] %s%-40s | %s\n",
                       d.is_default ? "* " : "  ", d.name.c_str(), d.id.c_str());
            }
            printf("[Audio] count=%zu（* = 系统默认；setDevice 接受 name 或 id）\n",
                   devs.size());
            return 0;
        } else if (strcmp(argv[i], "--history") == 0) {
            // 打印播放历史后退出（不初始化 SDL/窗口）
            jishi::config::ConfigManager::getInstance().load("");  // 空路径→默认配置
            printHistory();
            return 0;
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            printf("Usage: %s [OPTIONS] <video_file> [more_files | playlist.m3u ...]\n", argv[0]);
            printf("Options:\n");
            printf("  --backend <d3d11|gl|vk|sw>  Set render backend (default: d3d11 on Windows, gl otherwise)\n");
            printf("  --scale <lanczos|lanczos3|bilinear>  Upscale filter (default: bilinear)\n");
            printf("  --sharpen <0..2>   Luma unsharp strength (default: off)\n");
            printf("  --hwdec <name>     Prefer decode backend: auto|none|d3d11va|cuda|"
                   "vaapi|vulkan|dxva2|vdpau (unknown name is rejected)\n");
            printf("  --performance-mode  Use NVIDIA PRIME rendering + CUDA decode (Linux)\n"
                   "  --gpu-adapter <#idx|0xvendor|name>  Select DXGI adapter (diagnostic)\n");
            printf("  --list-gpu-adapters  List DXGI adapters and exit\n");
            printf("  --subtitle <file>  Specify subtitle file\n");
            printf("  --plugin <path>    Load plugin (.so/.dll or dir); repeatable\n");
            printf("  --seek-stress <n>  Simulate n rapid Left/Right key presses (gate)\n");
            printf("  --loop <none|list|single>  Playlist loop mode (default: none)\n");
            printf("  --width <px> --height <px>  Window geometry (default: video size)\n");
            printf("  --history             Print recent playback history and exit\n");
            printf("  --audio-devices       List selectable audio output endpoints and exit\n"
                   "  --http-headers <h>    Custom HTTP headers ('Key: Value', '|' separated)\n"
                   "  --http-referer <url>  HTTP Referer for network streams\n"
                   "  --http-user-agent <s> HTTP User-Agent for network streams\n");
            printf("  --resume              Resume from last position this session\n");
            printf("                        (default off; config auto_resume=1 to always)\n");
            printf("  -v, --verbose         Print diagnostic logs (same as MNP_LOG_LEVEL=debug)\n");
            printf("  PGUP / PGDN           Previous / next playlist item\n");
            printf("  --help, -h         Show this help\n");
            return 0;
        } else if (strcmp(argv[i], "--loop") == 0 && i + 1 < argc) {
            // 循环模式稍后应用（playlist 构建后）
            media_args.push_back(std::string("--loop=") + argv[++i]);
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            cli_w = atoi(argv[++i]);    // 窗口几何
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            cli_h = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--subtitle") == 0 && i + 1 < argc) {
            // 须在主循环消费参数值：旧实现把 --subtitle 及其
            // 值漏进 media_args → 字幕文件被当成播放列表媒体项（加载失败刷屏）
            forced_subtitles.push_back(argv[++i]);
        } else if (strcmp(argv[i], "--plugin") == 0 && i + 1 < argc) {
            // 强制加载插件（.so/.dll 或目录）；另可经 MNP_PLUGINS 环境变量
            forced_plugins.push_back(argv[++i]);
        } else if (strcmp(argv[i], "--http-headers") == 0 && i + 1 < argc) {
            cli_http_headers = argv[++i];
        } else if (strcmp(argv[i], "--http-referer") == 0 && i + 1 < argc) {
            cli_http_referer = argv[++i];
        } else if (strcmp(argv[i], "--http-user-agent") == 0 && i + 1 < argc) {
            cli_http_ua = argv[++i];
        } else if (strcmp(argv[i], "--seek-stress") == 0 && i + 1 < argc) {
            // 【缺陷修复】seek 键压测（门禁用）：模拟连续敲击左右键 n 次
            seek_stress = atoi(argv[++i]);
        } else {
            media_args.push_back(argv[i]);
        }
    }

    if (cli_verbose) {
        jishi::log::setLevel(jishi::log::Level::Debug);
    }
    // FFmpeg 默认只报 error；debug 时恢复 info（MNP_FFMPEG_LOG 可单独覆盖）。
    {
        const char* fl = mnp_env("MNP_FFMPEG_LOG");
        int avl = jishi::log::debugEnabled() ? AV_LOG_INFO : AV_LOG_ERROR;
        if (fl && *fl) {
            if (strcmp(fl, "info") == 0) avl = AV_LOG_INFO;
            else if (strcmp(fl, "warning") == 0) avl = AV_LOG_WARNING;
            else if (strcmp(fl, "debug") == 0) avl = AV_LOG_DEBUG;
            else if (strcmp(fl, "error") == 0) avl = AV_LOG_ERROR;
        }
        av_log_set_level(avl);
        av_log_set_callback(mnpAvLogCallback);
    }
    const char* performance_env = mnp_env("MNP_PERFORMANCE_MODE");
    if (performance_env && strcmp(performance_env, "1") == 0) {
        performance_mode = true;
    }
    if (performance_mode) {
#ifdef _WIN32
        MNP_LOGE_ERR("ERROR", "gpu.performance state=rejected reason=linux_only");
        return 2;
#else
        if (backend && strcmp(backend, "gl") != 0) {
            MNP_LOGE_ERR("ERROR", "gpu.performance state=rejected reason=backend_not_gl value=%s",
                         backend);
            return 2;
        }
        if (!hwdec_req.empty() && strcmp(hwdec_req.c_str(), "cuda") != 0 &&
            strcmp(hwdec_req.c_str(), "nvdec") != 0) {
            MNP_LOGE_ERR("ERROR", "gpu.performance state=rejected reason=decoder_not_cuda value=%s",
                         hwdec_req.c_str());
            return 2;
        }
        if (access("/dev/nvidiactl", F_OK) != 0) {
            MNP_LOGE_ERR("ERROR", "gpu.performance state=rejected reason=nvidia_unavailable");
            return 2;
        }
        mnp_setenv("__NV_PRIME_RENDER_OFFLOAD", "1");
        mnp_setenv("MNP_PERFORMANCE_MODE", "1");
        backend = "gl";
        user_pinned_backend = true;
        if (hwdec_req.empty()) hwdec_req = "cuda";
        MNP_LOGI_OUT("Config", "gpu.performance state=requested renderer=gl decoder=cuda");
#endif
    }

    // 媒体参数检查移至播放列表构建后（playlist.empty() 判定）

    // 崩溃自恢复：预计算落盘路径 + 安装信号处理器 + 读取上次崩溃标记
    initCrashArtifacts();
    installCrashHandlers();
    installQuitHandlers();   // 【信号收尾】Ctrl+C / kill 也要走正常收尾
    std::string crash_notice = takeCrashNotice();
    // 回退只允许一次：换到 gl 之后还是不出帧就是另一件事，
    // 再换一次只会变成"无限重载同一条媒体"——用户看到的是重启而不是报错。
    bool ffwd_used = false;
    std::string ffwd_notice;
    int session_exit = 0;   // 会话级失败的退出码：0=正常播完/用户退出
    if (!crash_notice.empty()) {
        fprintf(stderr, "[IPC] %s\n", crash_notice.c_str());
    }

    // SDL_Init 移除：窗口系统在 Renderer::init 懒初始化
    // （sdl 兜底构造函数内 SDL_Init；原生后端不碰 SDL），音频由 AudioOutput
    // 懒开（SDL_InitSubSystem(SDL_INIT_AUDIO)）。此处保留启动打点锚。
    startupTick("sdl_init");

    // 只有在用户明确指定 --backend 时才设置环境变量
    // 否则进行自动检测
    if (backend) {
        // 【复检·白名单】--backend 是用户输入，只放行白名单值（vk 必须显式选，
        // 不参与默认/自动；MVP 的能力边界见 vk_renderer.c 顶部注释）。
        if (!jishi::render::renderBackendNameValid(backend)) {
            fprintf(stderr, "未知 --backend '%s'（可选 gl|d3d11|vk|sw）\n", backend);
            return 2;
        }
        mnp_setenv("RENDER_BACKEND", backend);
#ifdef _WIN32
    } else if (!mnp_env("RENDER_BACKEND")) {
        // 【转默认】Windows 默认走 D3D11（解码与渲染同一个 API）。
        // 依据（同轮配对，Intel HD 630）：CPU 0.42~0.51 倍、RSS 168→123 / 330→279 /
        // 1047→950MB、4K 与 10bit/HDR 逐像素平价（verify_r_d3d11 **75/0**，含 ⑭ 色彩矩阵
        // 选择平价——此前补的；这一格在转默认时其实没测过，见该条记录）。
        // 两道保险：①首帧 8s 不到 => 看门狗换 gl 重开（#64/#65）；②渲染器建不起来 =>
        // 当场换 gl 重开（#66）。都只退一次，且都在 OSD/日志里说出来，不静默。
        // 这里**不做** GL 探测：那是多建一个隐藏窗口+上下文的纯开销（启动时间门禁盯着它），
        // GL 现在是回退与显式选项，不是默认。
        mnp_setenv("RENDER_BACKEND", "d3d11");
        MNP_LOGD_OUT("Diag", "Windows 默认后端 = d3d11（gl 作为回退与显式选项；--backend 可指定）");
#endif
    } else {
        // GL 探测走窗口系统 probeGl33：
        //   native 后端 = X11 PBuffer / Win32 隐藏窗（不再建 SDL 测试窗口）
        //   sdl 兜底    = 1x1 隐藏窗口（原行为）
        MNP_LOGD_OUT("Diag", "Starting GPU backend detection...");
        jishi::platform::IWindowSystem* probe_ws =
            jishi::platform::createWindowSystem();
        if (probe_ws) {
            if (probe_ws->probeGl33()) {
                mnp_setenv("RENDER_BACKEND", "gl");
            } else {
                MNP_LOGD_OUT("Diag", "OpenGL 3.3 unavailable, using Software");
            }
            delete probe_ws;
        }
    }

    startupTick("gl_probe");

    // 【Windows 真机修复】字体配置兜底：Linux 侧 fontconfig 配置由 bench 脚本
    // export FONTCONFIG_FILE 指向打包的 fonts.conf，但**程序自身从不设置**该变量
    // —— 于是直接运行（尤其 Windows，无 bench 脚本）时 fontconfig 用默认配置扫
    // 不到字体。
    //
    // ⚠️ Windows 下**故意不设**：vcpkg 的 libass 同时编译了 fontconfig 与
    // DirectWrite 两个 provider，一旦设置 FONTCONFIG_FILE，libass 会优先走
    // fontconfig 分支；而 Windows 上 fontconfig 扫描 C:/Windows/Fonts 后
    // 对 "Sans"/"SimSun" 的匹配不可靠（真机实测：ass_render_frame 返回空
    // image 链表 → OSD 一个字都不渲染）。不设时 libass 走 DirectWrite，
    // 直接查系统字体表，最可靠。
    // （FreeType 那条路径是硬编码字体文件路径，不依赖本变量，故不受影响。）
#ifndef _WIN32
    if (!getenv("FONTCONFIG_FILE")) {
        std::string fc = findFontconfigConf();
        if (!fc.empty()) {
            mnp_setenv("FONTCONFIG_FILE", fc.c_str());
            MNP_LOGD_OUT("Config", "FONTCONFIG_FILE = %s", fc.c_str());
        }
    }
#endif

    // 创建 OSD 管理器
    jishi::subtitle::OsdManager osd_manager;

    // 加载配置文件（~/.jishi_player.conf；CLI 参数优先于配置）
    auto& cfg = jishi::config::ConfigManager::getInstance();
    cfg.load("");
    // CLI 请求头仅覆盖本次进程内存配置（不写回用户配置文件）
    if (!cli_http_headers.empty()) cfg.setString("http_headers", cli_http_headers);
    if (!cli_http_referer.empty()) cfg.setString("http_referer", cli_http_referer);
    if (!cli_http_ua.empty()) cfg.setString("http_user_agent", cli_http_ua);
    if (!backend && !cfg.getString(CONFIG_KEY_BACKEND, "").empty()) {
        std::string b = cfg.getString(CONFIG_KEY_BACKEND, "gl");
        // 【复检·白名单】配置文件同 --backend 一样只放行白名单值（vk 必须显式写，
        // 告警后忽略，保持配置里其余键生效——不 return，配置是长生命周期文件）
        if (!jishi::render::renderBackendNameValid(b.c_str())) {
            MNP_LOGW_ERR("Config", "未知 backend '%s'（gl|d3d11|vk|sw），忽略", b.c_str());
        } else {
            mnp_setenv("RENDER_BACKEND", b.c_str());
            user_pinned_backend = true;   // 配置里写死过后端 => 不替他换
            MNP_LOGD_OUT("Config", "backend = %s", b.c_str());
        }
    }
    // Vulkan MVP 只接 CPU 上传路径：用户没显式写 --hwdec 时用软解，
    // 避免 d3d11va/cuda 的 GPU 帧落进 GL interop（vk 路径没有 GL 上下文）。
    // 显式 --hwdec 仍然尊重（管线会在回读失败时自行降级）。
    if (jishi::render::renderBackendIsVk() && hwdec_req.empty()) {
        hwdec_req = "none";
        MNP_LOGD_OUT("Config", "vk 后端 MVP：未指定 --hwdec ⇒ 软解（CPU 上传）");
    }
    // 显式硬解在 vk 下**不是被忽略**：GPU 帧会走 CPU 回读（vk 没有
    // interop_present 槽），可能比软解更慢。只提示代价，不覆盖用户显式指定的意图。
    if (jishi::render::renderBackendIsVk() && !hwdec_req.empty() &&
        hwdec_req != "none" && hwdec_req != "software" && hwdec_req != "sw") {
        MNP_LOGW_ERR("Config",
                     "vk 后端无硬解互操作（interop_present=NULL）：--hwdec %s 的帧将回读 CPU，"
                     "可能比软解更慢；如无特殊需要建议 --hwdec none",
                     hwdec_req.c_str());
    }
    // MNP_SCALE 环境变量入口也做白名单：非法值（如 cubic）一次性
    // 告警后忽略并回落默认 bilinear，不再被后端静默当作 lanczos2——与
    // --scale/配置"告警后忽略"同语义。合法值保持原行为：lanczos / lanczos3 /
    // bilinear / 空串(=bilinear)，并兼容旧的 0(=bilinear) / 1(=lanczos2)。
    bool scale_env_invalid = false;
    {
        const char* sc = mnp_env("MNP_SCALE");
        if (sc && sc[0] && strcmp(sc, "lanczos") != 0 &&
            strcmp(sc, "lanczos3") != 0 && strcmp(sc, "bilinear") != 0 &&
            strcmp(sc, "0") != 0 && strcmp(sc, "1") != 0) {
            MNP_LOGW_ERR("Config",
                         "环境变量 MNP_SCALE='%s' 非法（lanczos|lanczos3|bilinear），"
                         "忽略并回落默认 bilinear", sc);
            mnp_unsetenv("MNP_SCALE");
            scale_env_invalid = true;
        }
    }
    // 画面增强：CLI > 环境变量 > 配置（后端在 init 时读这两个 env）。
    {
        std::string scale_val = cli_scale;
        // 环境变量已被判非法并忽略时不再回落配置（与 --scale 非法值一致：回落默认值）
        if (scale_val.empty() && !mnp_env("MNP_SCALE") && !scale_env_invalid) {
            scale_val = cfg.getString("scale", "");
        }
        if (!scale_val.empty()) {
            // lanczos3 与 MNP_SCALE 语义对齐（GL/D3D11 后端都能读）
            if (scale_val == "lanczos" || scale_val == "lanczos3" ||
                scale_val == "bilinear") {
                mnp_setenv("MNP_SCALE", scale_val.c_str());
                MNP_LOGD_OUT("Config", "scale = %s", scale_val.c_str());
            } else {
                MNP_LOGW_ERR("Config", "未知 scale '%s'（lanczos|lanczos3|bilinear），忽略",
                             scale_val.c_str());
            }
        }
        std::string sharp_val = cli_sharpen;
        if (sharp_val.empty() && !mnp_env("MNP_SHARP")) sharp_val = cfg.getString("sharpen", "");
        if (!sharp_val.empty()) {
            mnp_setenv("MNP_SHARP", sharp_val.c_str());
            MNP_LOGD_OUT("Config", "sharpen = %s", sharp_val.c_str());
        }
    }
    // 音量是全局运行时选项（同 mpv：换台/切源保持当前音量，不回落启动值）。
    // 启动这里只把配置值打日志；真正的恢复由每场 start() 内的
    // applySessionSettings 从内存配置读取"当前音量"完成。宿主侧不得再持有一份
    // 启动快照并在换台时重新下发——那会把用户播放中调过的音量覆盖回旧值。
    {
        const int startup_volume = cfg.getInt("volume", 100);
        if (startup_volume != 100) {
            MNP_LOGD_OUT("Config", "volume = %d", startup_volume);
        }
    }
    // 音频输出设备（空 = 系统默认）
    std::string audio_device = cfg.getString(CONFIG_KEY_AUDIO_DEVICE, "");
    if (!audio_device.empty()) {
        MNP_LOGD_OUT("Config", "audio-device = %s", audio_device.c_str());
    }
    int win_w = cfg.getInt(CONFIG_KEY_WINDOW_WIDTH, 0);
    int win_h = cfg.getInt(CONFIG_KEY_WINDOW_HEIGHT, 0);
    if (cli_w > 0) win_w = cli_w;  // CLI 覆盖配置
    if (cli_h > 0) win_h = cli_h;

    startupTick("config_load");

    // 插件管理器：--plugin 强制项 + MNP_PLUGINS 环境 + 默认目录
    jishi::core::plugin::PluginManager plugins;
    for (const std::string& p : forced_plugins) {
        plugins.loadOne(p);
    }
    plugins.loadFromEnvironment();
    if (!plugins.empty()) {
        fprintf(stderr, "[IPC] %zu plugin(s) active\n", plugins.count());
    }
    // config_load→playlist_built 这段实测有 265~470ms 落在"静置后首启"上，
    //   而两个累计 tick 之间混着插件目录扫描、Playlist 构建与几个 setter。这一刀把它劈成
    //   "插件段/目录首触"与"其余"，一轮就能看出是哪半段在花钱。
    startupTick("plugins_done");

    // 【媒体层】构建播放列表：原生宿主与 Qt 共用 mnp_media（不再有第二份列表实现）
    MnpMediaList* media_list = mnp_media_create();
    if (!media_list) {
        MNP_LOGE_ERR("ERROR", "media list create failed");
        fatalNotice("播放失败：无法创建播放列表（内存不足）");
        SDL_Quit();
        return 1;
    }
    std::string forced_subtitle;
    int repeat_mode = MNP_MEDIA_REPEAT_OFF;
    {
        // 循环模式：CLI --loop 优先，否则取配置（none/list/single）
        std::string cli_loop;
        for (const std::string& arg : media_args) {
            if (arg.rfind("--loop=", 0) == 0) {
                cli_loop = arg.substr(7);
            }
        }
        std::string m = !cli_loop.empty() ? cli_loop : cfg.getString("loop", "none");
        if (m == "list") repeat_mode = MNP_MEDIA_REPEAT_LIST;
        else if (m == "single") repeat_mode = MNP_MEDIA_REPEAT_ONE;
    }
    bool had_media_arg = false;
    for (const std::string& arg : media_args) {
        if (arg.rfind("--loop=", 0) == 0) {
            continue;
        }
        had_media_arg = true;
        enqueueMediaPath(media_list, arg);
    }
    mnp_media_set_repeat(media_list, repeat_mode);
    if (mnp_media_count(media_list) == 0) {
        // 无参数启动不是错误：开引导窗口等拖放（同一窗口随后直接播放）。
        // 有参数却一条都没入列（打不开/清单为空）时用"无法打开"提示，说明原因。
        const DropPickerResult picked =
            runDropPicker(media_list, had_media_arg ? pickerOpenFailText()
                                                    : pickerHintText());
        if (picked.quit || mnp_media_count(media_list) == 0) {
            mnp_media_destroy(media_list);
            SDL_Quit();
            return 0;
        }
    }
    if (mnp_media_current(media_list) < 0) {
        mnp_media_set_current(media_list, 0);
    }
    {
        const int n = mnp_media_count(media_list);
        const int cur = mnp_media_current(media_list);
        MNP_LOGD_OUT("Playlist", "=== Playlist (size=%d, current=%d, repeat=%d) ===",
                     n, cur, mnp_media_get_repeat(media_list));
        for (int i = 0; i < n; ++i) {
            char title[1024] = {0};
            mnp_media_get_title(media_list, i, title, sizeof(title));
            MNP_LOGD_OUT("Playlist", "%s %d: %s", i == cur ? ">>>" : "   ", i + 1,
                         title);
        }
        MNP_LOGD_OUT("Playlist", "============================================");
    }
    // playlist_built 这个 tick 打在 AsyncPipeline 构造**之后**，所以它的
    //   名字并不说明它的内容：上一轮 281ms 的停顿究竟是建列表还是建管线，看不出来。
    //   这里补两个点把它劈开（只在 MNP_STARTUP_PROFILE=1 时打印）。
    startupTick("playlist_ready");

    // 【媒体层】历史/续播：内核只播当前 URL，不读配置、不落盘进度。
    // main 负责"上次播到哪"，并通过 setStartPosition 把起始位置交给内核。
    MnpMediaHistory* media_hist =
        mnp_media_history_create(mediaHistoryPath().c_str());
    std::string hist_url;
    double hist_pos = 0.0;
    if (media_hist) {
        char hb[4096] = {0};
        double hp = 0.0;
        if (mnp_media_history_get(media_hist, hb, sizeof(hb), &hp) == 1) {
            hist_url = hb;
            hist_pos = hp;
            MNP_LOGD_ERR("Media", "history: %s @ %.1fs",
                         hist_url.c_str(), hist_pos);
        }
    }
    const bool crash_resume = !crash_notice.empty();
    const bool auto_resume_cfg = cfg.getInt("auto_resume", 0) != 0;

    // 切台复用同一管线：窗口/渲染器/控制条/列表面板不重建。
    // 只有首次启动、后端回退、加载失败才换新实例。
    std::atomic<int> nav_req{0};
    std::unique_ptr<jishi::pipeline::AsyncPipeline> pipeline_holder;
    bool build_new_pipeline = true;

    // 本次会话是不是"一帧都没呈现"收尾（自然 EOF）：失败后是否回引导窗靠它判定。
    bool zero_present = false;
    // 【同窗口失败回滚】最近一次成功 load 的列表下标：用户选到打不开的条目
    // （典型是拖进来的不支持格式/坏文件，且恰好是末项）时回到上一台继续播，
    // 而不是 break 退出整个播放器。
    int last_ok_index = -1;
    int consecutive_load_failures = 0;
    // 打不开 / 一帧都没呈现：**两条入口**都回到引导窗提示并继续等，不退出。
    // 返回 true = 用户又拖进了可入列的文件；false = 用户关窗，结束播放循环。
    auto backToPicker = [&](const std::string& failed_path) -> bool {
        MNP_LOGI_OUT("Playlist", "playback.unplayable path=%s action=back_to_picker",
                     failed_path.c_str());
        pipeline_holder.reset();   // 先放掉占用窗口的管线，引导窗要重新建
        build_new_pipeline = true;
        session_exit = 0;
        mnp_media_clear(media_list);
        const DropPickerResult again =
            runDropPicker(media_list, pickerOpenFailText());
        if (again.quit || mnp_media_count(media_list) == 0) return false;
        mnp_media_set_current(media_list, 0);
        return true;
    };

    // 顺序播放循环：EOF → 下一曲；用户退出（ESC/关窗）→ 终止全部
    while (true) {
        // 【信号收尾】信号若落在 load/上一曲收尾期间（此刻没有管线可通知），
        // 在这里收口：不再起下一曲，直接走 main 的正常清理路径
        if (g_quit_sig != 0) {
            break;
        }

        const int current_index = mnp_media_current(media_list);
        const std::string item_path = mediaUrlAt(media_list, current_index);
        if (item_path.empty()) break;
        zero_present = false;
        mnpResetRpsGapCounter();   // 参考帧缺口计数按频道计，不跨台累加
        MNP_LOGI_OUT("Playlist", "(%d/%d) playing: %s", current_index + 1,
                     mnp_media_count(media_list), item_path.c_str());

        // 同一实例换源：load/start 二次进入，窗口与面板保留
        nav_req.store(0);
        if (!pipeline_holder) build_new_pipeline = true;
        if (build_new_pipeline) {
            build_new_pipeline = false;
            pipeline_holder =
                std::make_unique<jishi::pipeline::AsyncPipeline>(&osd_manager);
            startupTick("pipeline_ctor");
            jishi::pipeline::AsyncPipeline* raw = pipeline_holder.get();
            // 【媒体边界】next/prev 由媒体层（本函数的 playlist）处理：控制器
            // 只把意图转给 handler；handler 停当前会话，列表循环再选下一条 URL。
            raw->setMediaNavHandler([raw, &nav_req, media_list](int delta) {
                // 【切台去重·列表边界】已是末项按 next / 首项按 prev 时，旧行为
                // 仍会 stop 当前会话、main 再以"already last/current"重开同一
                // URL ⇒ 与重复点击一样出现两条 playing + 二次解码。这里在
                // 停止之前就把无效方向吃掉（repeat=LIST 时仍按循环语义放行）。
                const int cur = mnp_media_current(media_list);
                const int n = mnp_media_count(media_list);
                const int rep = mnp_media_get_repeat(media_list);
                const bool at_edge = (delta > 0 && cur >= n - 1) ||
                                     (delta < 0 && cur <= 0);
                if (at_edge && rep != MNP_MEDIA_REPEAT_LIST) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    const long long now_ms =
                        (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                    static long long last_log_ms = 0;
                    static int suppressed = 0;
                    if (now_ms - last_log_ms >= 30000) {
                        MNP_LOGI_OUT("Media",
                                     "nav.ignored reason=playlist_edge delta=%d "
                                     "index=%d size=%d suppressed=%d",
                                     delta, cur, n, suppressed);
                        last_log_ms = now_ms;
                        suppressed = 0;
                    } else {
                        ++suppressed;
                    }
                    return;
                }
                nav_req.store(delta);
                raw->requestStopPlayback();
            });
            // "这是回退后的会话"必须由 main 在构造处交给它
            raw->setFirstFrameRetryUsed(ffwd_used);
            raw->setPluginManager(&plugins);  // 注入插件总线（load 前生效）
            // 【拖放语义】拖入即生效：清单展开/单文件都插在"当前之后"（保留已有
            // 队列），但立刻选中新内容的第一项并重开会话——用户拖进来的意图就是
            // 现在看它。旧实现只有"当前是直播 + 拖单文件"才播，且拖清单永远不播，
            // 于是"拖了新清单却还停在旧视频"。
            raw->setOnDroppedFile([raw, media_list, &nav_req](const std::string& path) {
                if (path.empty()) return false;
                const int cur = mnp_media_current(media_list);
                const int at = cur < 0 ? mnp_media_count(media_list) : cur + 1;
                int play_at = -1;
                bool is_playlist = false;
                if (mnp_media_is_playlist_file(path.c_str())) {
                    const int n =
                        mnp_media_load_playlist_at(media_list, at, path.c_str());
                    if (n > 0) {
                        play_at = at;   // 展开后的第一项
                        is_playlist = true;
                        printf("[Playlist] playlist expanded: +%d (size=%d)\n", n,
                               mnp_media_count(media_list));
                        fflush(stdout);
                    } else {
                        fprintf(stderr, "[Playlist] playlist empty/unreadable: %s\n",
                                path.c_str());
                        return false;
                    }
                } else {
                    const int rc = cur < 0 ? mnp_media_add(media_list, path.c_str())
                                           : mnp_media_insert(media_list, at, path.c_str());
                    if (rc < 0) return false;
                    play_at = at;
                }
                // 字幕文件不是可播放媒体：只入列，不打断当前播放。
                const size_t dot = path.find_last_of('.');
                std::string ext;
                if (dot != std::string::npos) {
                    ext = path.substr(dot + 1);
                    for (char& c : ext) c = (char)tolower((unsigned char)c);
                }
                const bool subtitle = (ext == "srt" || ext == "ass" ||
                                       ext == "ssa" || ext == "vtt" ||
                                       ext == "sub" || ext == "idx");
                if (cur >= 0 && play_at >= 0 && !subtitle &&
                    mnp_media_set_current(media_list, play_at) == 0) {
                    nav_req.store(2);   // 2=已指定当前项，main 不再自动推进
                    MNP_LOGI_OUT("Playlist",
                                 "drop.play_now index=%d kind=%s",
                                 play_at, is_playlist ? "playlist" : "file");
                    raw->requestStopPlayback();
                }
                printf("[Playlist] size=%d after insert\n",
                       mnp_media_count(media_list));
                fflush(stdout);
                return true;
            });
            // 控制条播放列表面板：读标题/当前项；选中项由宿主切歌
            raw->setPlaylistSource(
                [media_list](std::vector<std::string>* titles, int* current) {
                    if (!titles) return false;
                    const int n = mnp_media_count(media_list);
                    titles->clear();
                    if (n <= 0) return false;
                    titles->reserve((size_t)n);
                    for (int i = 0; i < n; ++i) {
                        char t[512] = {0};
                        if (mnp_media_get_title(media_list, i, t, sizeof(t)) < 0 ||
                            !t[0]) {
                            titles->push_back("?");
                        } else {
                            titles->push_back(t);
                        }
                    }
                    if (current) *current = mnp_media_current(media_list);
                    return true;
                });
            raw->setPlaylistSelect([raw, media_list, &nav_req](int index) {
                // 【切台去重】列表/键盘重复投递（X11 按住 Enter 自动重复、双击
                // 同一行）会把"当前正在播的这一项"再选一次。旧实现照样
                // requestStopPlayback → main 以 req=2 重开同一条 URL：日志里
                // 同一索引连续两条 playing，解码器被顺序重建两次（第二份
                // 上下文还会从半 GOP 起解，刷 RPS 错误）。
                // 选中的就是当前项 ⇒ 这是重复命令，不是换台，直接丢弃。
                // 正常换台（index != current）语义不变。
                if (index == mnp_media_current(media_list)) {
                    struct timespec ts;
                    clock_gettime(CLOCK_MONOTONIC, &ts);
                    const long long now_ms =
                        (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
                    static long long last_log_ms = 0;
                    static int suppressed = 0;
                    if (now_ms - last_log_ms >= 30000) {
                        MNP_LOGI_OUT("Media",
                                     "select.ignored reason=same_index index=%d "
                                     "suppressed=%d", index, suppressed);
                        last_log_ms = now_ms;
                        suppressed = 0;
                    } else {
                        ++suppressed;
                    }
                    return;
                }
                if (mnp_media_set_current(media_list, index) < 0) return;
                nav_req.store(2);   // 2=已指定当前项，main 不再自动推进
                raw->requestStopPlayback();
            });
            // 播放列表运行时管理（IPC/命令总线 → 媒体层闭环）：media_list
            // 归 main 所有，这里把宿主操作注入管线，内核只转发不持有列表。
            {
                jishi::pipeline::AsyncPipeline::PlaylistCommandOps pops;
                pops.add = [media_list](const std::string& url,
                                        const std::string& title) -> bool {
                    if (url.empty()) return false;
                    // 清单文件当批量展开追加（与拖放语义一致），否则单条目。
                    if (mnp_media_is_playlist_file(url.c_str())) {
                        return mnp_media_load_playlist_at(
                                   media_list, mnp_media_count(media_list),
                                   url.c_str()) > 0;
                    }
                    const int rc = title.empty()
                                       ? mnp_media_add(media_list, url.c_str())
                                       : mnp_media_add_titled(media_list,
                                                              url.c_str(),
                                                              title.c_str());
                    return rc >= 0;
                };
                pops.insert = [media_list](int index, const std::string& url,
                                           const std::string& title) -> bool {
                    if (url.empty() || index < 0) return false;
                    return mnp_media_insert_titled(media_list, index,
                                                   url.c_str(),
                                                   title.c_str()) >= 0;
                };
                pops.remove = [media_list](int index) -> bool {
                    return mnp_media_remove(media_list, index) == MNP_MEDIA_OK;
                };
                pops.clear = [media_list]() -> bool {
                    return mnp_media_clear(media_list) == MNP_MEDIA_OK;
                };
                pops.shuffle = [media_list](unsigned seed) -> bool {
                    const unsigned s =
                        seed != 0 ? seed : (unsigned)std::time(nullptr);
                    return mnp_media_shuffle(media_list, s) == MNP_MEDIA_OK;
                };
                pops.sort = [media_list]() -> bool {
                    return mnp_media_sort(media_list) == MNP_MEDIA_OK;
                };
                pops.set_repeat = [media_list](int mode) -> bool {
                    if (mode < -1 || mode > 2) return false;
                    int m = mode;
                    if (m < 0) m = (mnp_media_get_repeat(media_list) + 1) % 3;
                    return mnp_media_set_repeat(media_list, m) == MNP_MEDIA_OK;
                };
                pops.save = [media_list](const std::string& path) -> bool {
                    const std::string p = path.empty()
                        ? (jishi::util::homeDirUtf8() + "/.mnp_media_list")
                        : path;
                    return mnp_media_save(media_list, p.c_str()) == MNP_MEDIA_OK;
                };
                pops.load = [media_list](const std::string& path) -> bool {
                    if (path.empty()) return false;
                    return mnp_media_load(media_list, path.c_str()) == MNP_MEDIA_OK;
                };
                pops.play_index = [raw, media_list, &nav_req](int index) -> bool {
                    if (mnp_media_set_current(media_list, index) != MNP_MEDIA_OK) {
                        return false;
                    }
                    nav_req.store(2);   // 已指定当前项，main 不再自动推进
                    raw->requestStopPlayback();
                    return true;
                };
                pops.json = [media_list]() -> std::string {
                    std::vector<jishi::control::PlaylistEntryView> items;
                    const int n = mnp_media_count(media_list);
                    items.reserve((size_t)std::max(n, 0));
                    for (int i = 0; i < n; ++i) {
                        jishi::control::PlaylistEntryView e;
                        e.index = i;
                        char t[512] = {0};
                        if (mnp_media_get_title(media_list, i, t, sizeof(t)) > 0) {
                            e.title = t;
                        }
                        char u[2048] = {0};
                        if (mnp_media_get(media_list, i, u, sizeof(u)) > 0) {
                            e.url = u;
                        }
                        items.push_back(std::move(e));
                    }
                    static const char* kRepeatNames[] = {"off", "list", "one"};
                    const int rep = mnp_media_get_repeat(media_list);
                    return jishi::control::playlistJson(
                        n, mnp_media_current(media_list),
                        kRepeatNames[rep >= 0 && rep <= 2 ? rep : 0], items);
                };
                raw->setPlaylistCommands(std::move(pops));
            }
            if (seek_stress > 0) {
                raw->setSeekStress(seek_stress);  // 【缺陷修复】seek 键压测（门禁）
            }
            if (win_w > 0 && win_h > 0) {
                raw->setWindowSize(win_w, win_h);  // 窗口几何（须在 load 前）
            }
            if (!adapter_req.empty()) {
                raw->setGpuAdapter(adapter_req);   // 须在 load 前
                MNP_LOGD_OUT("Config", "--gpu-adapter=%s", adapter_req.c_str());
            }
            if (!hwdec_req.empty()) {
                // 解析已在参数阶段验过，这里只取枚举值（须在 load 前）
                jishi::core::HwBackend hb = jishi::core::HwBackend::AUTO;
                if (jishi::core::hwBackendFromName(hwdec_req.c_str(), &hb)) {
                    raw->setHwBackend(hb);
                }
            }
        }
        jishi::pipeline::AsyncPipeline& pipeline = *pipeline_holder;

        startupTick("playlist_built");
        if (!pipeline.load(item_path)) {
            // "这一档后端在这台机器上建不起来"不能等于
            // "播放器不放"。只在**默认路径**上自动换 gl 重开：用户写了 --backend 或配置里
            // 固定了后端就尊重它（那种情况下静默换后端才是错），把失败如实报出来。
            if (pipeline.rendererInitFailed() && !ffwd_used && !user_pinned_backend) {
                ffwd_used = true;
                MNP_LOGI_OUT("Pipeline",
                             "session.retry reason=renderer_init_failed attempt=1 "
                             "max=1 backend=gl");
                const char* backend_env = mnp_env("RENDER_BACKEND");
                fprintf(stderr, "[Pipeline] %s 渲染器初始化失败 => 本条媒体改用 gl 重开\n",
                        backend_env ? backend_env : "-");
                fflush(stderr);
                ffwd_notice = "默认后端不可用：已自动改用 gl";
                mnp_setenv("RENDER_BACKEND", "gl");
                pipeline_holder.reset();
                build_new_pipeline = true;
                continue;   // 不推进播放列表：重播同一条
            }
            MNP_LOGE_ERR("ERROR", "Failed to load video file: %s", item_path.c_str());
            const bool renderer_ready = pipeline.rendererReady();
            // 【同窗口切台】渲染器已就绪 = 窗口/GL 上下文属于当前管线实例。
            // 单条流打不开（死链/404/超时）时不能 reset 管线：那会销毁窗口，
            // 下一条只能在**新窗口**里打开（现场"有时同窗口、有时关掉再开一个"）。
            // 保留实例直接 load 下一条，窗口/控制条/列表面板全部原地保留。
            if (!renderer_ready) {
                pipeline_holder.reset();
                build_new_pipeline = true;
            } else {
                MNP_LOGI_OUT("Pipeline", "session.load_failed action=keep_window "
                             "path=%s", item_path.c_str());
            }
            ++consecutive_load_failures;
            if (mnp_media_next(media_list) < 0) {
                // 没有下一条：先回滚到最近一次成功播放的条目，保持同一窗口；
                // 典型现场是"直播中拖入一个打不开的本地文件，选中后它是末项"，
                // 旧逻辑直接 break 会让播放器退出。
                if (renderer_ready && last_ok_index >= 0 &&
                    last_ok_index != current_index &&
                    mnp_media_set_current(media_list, last_ok_index) == 0) {
                    MNP_LOGI_OUT("Pipeline",
                                 "session.load_failed action=rollback index=%d",
                                 last_ok_index);
                    continue;
                }
                // 没有可回滚的条目：渲染器还在就停在原窗口（给出错误提示），
                // 不再拉起引导窗（引导窗是另一个窗口，会被读成"又开了一个"）。
                if (renderer_ready) {
                    pipeline.showOsd("文件不可播放，请从播放列表另选", 3000, 1);
                    break;
                }
                // 两条入口一致：打不开就回到引导窗提示并继续等（argv 入口同样给窗口），
                // 不再"弹一次窗就退出"。
                if (backToPicker(item_path)) {
                    consecutive_load_failures = 0;
                    continue;
                }
                break;
            }
            if (consecutive_load_failures >= mnp_media_count(media_list)) {
                MNP_LOGE_ERR("ERROR", "All playlist items failed to load: %d",
                             consecutive_load_failures);
                if (renderer_ready) {
                    pipeline.showOsd("文件不可播放，请从播放列表另选", 3000, 1);
                    break;
                }
                if (backToPicker(item_path)) {
                    consecutive_load_failures = 0;
                    continue;
                }
                break;
            }
            continue;  // 单文件加载失败 → 跳到下一曲
        }
        // 本条已成功加载：记录可回滚点（同窗口失败回滚用）。
        last_ok_index = current_index;
        consecutive_load_failures = 0;

        // 字幕（多外挂）：--subtitle 可重复指定；否则按视频文件名
        // 自动探测全部候选（同基名 .srt/.ass/.ssa/.sub/.vtt）。
        // 第一个加载并激活，其余注册待切换（T 键循环）。
        std::vector<std::string> subtitle_files = forced_subtitles;
        if (subtitle_files.empty()) {
            subtitle_files = jishi::util::findAutoSubtitleCandidates(item_path);
            for (const auto& candidate : subtitle_files) {
                MNP_LOGD_ERR("Diag", "Auto-detected subtitle: %s",
                             candidate.c_str());
            }
        }
        for (size_t si = 0; si < subtitle_files.size(); ++si) {
            if (si == 0) {
                pipeline.loadSubtitle(subtitle_files[si]);  // 首个：加载并激活
            } else {
                pipeline.addSubtitle(subtitle_files[si]);   // 其余：注册待切换
            }
        }
        // 没有字幕时不加载 /dev/null 占位符：旧行为会打印一次假的
        // "Failed to open subtitle file: /dev/null"，还会注册一条幽灵字幕。
        // 音量不在这里下发：换台保持当前音量（全局运行时选项，mpv 语义），
        // 由 start() → applySessionSettings 从内存配置恢复并同步控制器镜像。

        // 音频输出设备：播放开始前设定，首次 start() 时按此名打开设备
        if (!audio_device.empty()) {
            pipeline.setAudioDevice(audio_device);
        }

        // 当前文件（崩溃处理器写入现场用）；长度一并缓存，处理器内不再 strlen
        snprintf(g_current_file, sizeof(g_current_file), "%s", item_path.c_str());
        g_current_file_len = strlen(g_current_file);
        // 【媒体层】续播策略在这里：URL 匹配 + 位置窗口，再把起点交给内核。
        // 优先按文件位置表（每条 URL 独立记忆，列表内逐项生效），
        // 无表项时回退旧"最后一条"匹配口径。
        const bool allow_resume = cli_resume || crash_resume || auto_resume_cfg;
        double resume_pos = 0.0;
        bool has_resume = false;
        if (media_hist && allow_resume) {
            double ppos = 0.0;
            if (mnp_media_history_position_get(media_hist, item_path.c_str(),
                                               &ppos) == 1) {
                resume_pos = ppos;
                has_resume = true;
            } else if (!hist_url.empty() && hist_url == item_path) {
                resume_pos = hist_pos;
                has_resume = true;
            }
        }
        if (has_resume) {
            const double dur = pipeline.getDuration();
            if (resume_pos > 5.0 && dur > 10.0 && resume_pos < dur - 5.0) {
                pipeline.setStartPosition(resume_pos);
                fprintf(stderr, "[Media] resume %s at %.1fs\n",
                        item_path.c_str(), resume_pos);
            }
        }
        if (!crash_notice.empty()) {
            pipeline.setStartupNotice(crash_notice);  // 首次启动提示异常退出
            crash_notice.clear();
        }
        if (!ffwd_notice.empty()) {
            // 换过后端必须让用户看见"现在播的是回退路径"：画面突然正常了而原因被藏起来，
            // 就是那条"静默降级最贵"的老形状。
            pipeline.setStartupNotice(ffwd_notice);
            ffwd_notice.clear();
        }

        startupTick("pipeline_loaded");
        // 【修复】启动 OSD 移到首帧呈现后显示（见 releaseAudioGateAfterFirstPresent）：
        // showOsd 的过期时间从调用时刻起算，而冷启动到首帧 ~3s > OSD 时限 2s，
        // 在这里调用 = OSD 首帧出来前就已过期 → 播放开头永远看不到播放 OSD。
        startupTick("subtitle_ready");
        recordHistory(item_path);  // 播放历史（最近 10 条，去重）
        // 【信号收尾】处理器只置 g_quit_sig；本线程在会话存续期内每 50ms 看一次，
        // 命中后调 requestQuitFromSignal()（普通线程调用，不再从信号上下文触达对象）。
        // 线程在 start() 返回后、pipeline 析构前 join，生命周期由作用域保证。
        std::atomic<bool> quit_watch_stop{false};
        std::thread quit_watch = jishi::util::ThreadFactory::create([&pipeline, &quit_watch_stop]() {
            while (!quit_watch_stop.load(std::memory_order_relaxed)) {
                if (g_quit_sig != 0) {
                    pipeline.requestQuitFromSignal();
                    return;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
        });
        // SDL 的窗口/事件子系统在 pipeline.load() 里才懒初始化，可能覆盖早先装好的
        // 处理器（SDL 自己也要 SIGINT/SIGTERM 去派 SDL_QUIT）⇒ 每次开播前重新声明一次
        installQuitHandlers();
        // 【媒体层】3s 节流记录历史；与内核解耦（内核不知道列表/续播）。
        std::atomic<bool> hist_stop{false};
        std::thread hist_thread;
        if (media_hist) {
            hist_thread = jishi::util::ThreadFactory::create(
                [&pipeline, media_hist, item_path, &hist_stop]() {
                    while (!hist_stop.load(std::memory_order_relaxed)) {
                        for (int i = 0;
                             i < 30 && !hist_stop.load(std::memory_order_relaxed);
                             ++i) {
                            std::this_thread::sleep_for(
                                std::chrono::milliseconds(100));
                        }
                        if (hist_stop.load(std::memory_order_relaxed)) break;
                        const double cur = pipeline.getCurrentTime();
                        if (cur > 0.0 && pipeline.getDuration() > 0.0) {
                            mnp_media_history_set(media_hist, item_path.c_str(),
                                                  cur);
                        }
                    }
                });
        }
        // 窗口消息泵与渲染循环解耦（原生 Win32）。
        // 为什么：拖动边框/标题栏时系统进入**模态 resize/move 循环**，旧单线程
        // 架构下 PeekMessage+渲染+输入全在同一线程 ⇒ 拖拽期间画面/控制栏/空格
        // 全部停摆，松开后 demux 背压再把音频拖成欠载。VLC（独立 vout 线程 +
        // Win32 事件线程）、GStreamer d3d11videosink（独立 GThread 泵窗口消息）、
        // MPC-HC（PresentThread）都是同一拆法：owner 线程只泵消息，渲染另起线程。
        // 能力门控：只有窗口后端声明 supportsEventThread()（当前为 Win32 原生）
        // 才拆；X11 无系统模态循环、SDL 有线程亲和，两者继续单线程旧路径。
        // MNP_RENDER_THREAD=0 退回单线程（诊断/对照门禁用）。
        static const bool render_thread_off = [] {
            const char* s = mnp_env("MNP_RENDER_THREAD");
            return s && s[0] == '0';
        }();
        if (pipeline.supportsRenderThreadSplit() && !render_thread_off) {
            std::atomic<bool> render_done{false};
            pipeline.setExternalWindowPump(true);
            MNP_LOGD_ERR("Pipeline", "render thread split ON (%s): owner thread pumps messages, "
                               "render loop on dedicated thread",
                         backend ? backend : "-");
            // GL 上下文先从 main 解绑：WGL 上下文同一时刻只能绑定一条线程。
            pipeline.releaseRenderThreadContext();
            std::thread render_thread = jishi::util::ThreadFactory::create([&pipeline, &render_done]() {
#ifdef _WIN32
                // WASAPI 等 COM 调用在 start() 里可能首次发生在渲染线程上：
                // 每条使用 COM 的线程都要自报套间（与 WASAPI 后端自身一致）。
                const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
#endif
                pipeline.start();   // 阻塞至 EOF / 用户退出 / 切曲请求 / 终止信号
                pipeline.releaseRenderThreadContext();
#ifdef _WIN32
                if (SUCCEEDED(co)) CoUninitialize();
#endif
                render_done.store(true, std::memory_order_release);
            });
            // main 只做 owner 线程的事：泵消息、等消息。不 Sleep 轮询——
            // waitWindowEvents 在新消息到达时立即返回（Windows 默认 15.6ms
            // 定时器粒度会让空格/尺寸响应变钝）。
            while (!render_done.load(std::memory_order_acquire)) {
                pipeline.pumpWindowEvents();
                if (render_done.load(std::memory_order_acquire)) break;
                pipeline.waitWindowEvents(4);
            }
            render_thread.join();
            // 渲染线程已退出，上下文交回 main：换台/下次 load/cleanup 仍在
            // 创建窗口的线程上做（Win32 窗口 API 的线程归属不变）。
            pipeline.adoptCurrentThreadContext();
        } else {
            MNP_LOGD_ERR("Pipeline", "render thread split OFF (single-thread path; %s)",
                         render_thread_off ? "MNP_RENDER_THREAD=0"
                                           : "window backend has no modal message loop");
            pipeline.start();  // 单线程旧路径（X11/SDL/诊断开关）
        }
        hist_stop.store(true, std::memory_order_relaxed);
        if (hist_thread.joinable()) hist_thread.join();
        quit_watch_stop.store(true, std::memory_order_relaxed);
        if (quit_watch.joinable()) quit_watch.join();
        const int req = nav_req.exchange(0);
        // 自然播完清当前条目的续播记忆（其余文件的记忆保留）；用户退出/切曲/
        // 停摆/故障/OOM 保留现场。
        if (media_hist && req == 0 && !pipeline.userQuitRequested() &&
            g_quit_sig == 0 && pipeline.renderFaultReason().empty() &&
            !pipeline.firstFrameStalled() && !pipeline.startAllocFailed()) {
            mnp_media_history_position_remove(media_hist, item_path.c_str());
            MNP_LOGD_ERR("Media", "history cleared (natural EOF)");
        }

        if (pipeline.userQuitRequested() || g_quit_sig != 0) {
            break;  // 用户主动退出（含信号）→ 终止整个播放列表
        }

        // start() 内部 AVPacket 分配失败（OOM）：已收尾，按失败退出。
        if (pipeline.startAllocFailed()) {
            MNP_LOGE_ERR("ERROR", "启动失败：内存不足（AVPacket 分配）");
            fflush(stderr);
            fatalNotice("启动失败：内存不足（AVPacket 分配）");
            session_exit = 1;
            break;
        }

        // 渲染设备移除/TDR：管线已停止本次播放并带回原因。这里明确报错
        // 并以非零码退出，不尝试静默回退/重播——设备都可能不在了，重开只会再撞一次。
        if (!pipeline.renderFaultReason().empty()) {
            MNP_LOGE_ERR("ERROR", "本次会话因渲染设备丢失而终止：%s",
                         pipeline.renderFaultReason().c_str());
            fflush(stderr);
            fatalNotice("播放终止：渲染设备丢失\n" + pipeline.renderFaultReason());
            session_exit = 1;
            break;
        }

        // 管线判定停摆 ⇒ 换后端原地重开同一条媒体，而不是让用户对着一
        // 个静止窗口无限等。放在 userQuit 之后：用户主动退出/发信号的意图优先于我们的自动决定。
        // 这条重开在此之前是坏的：WM_DESTROY 的 PostQuitMessage 会留在**线程**队列里，
        // 把下一场在渲染循环第一步就判成"用户退出"（0 帧、立刻收尾）——#65 在窗口层把
        // 那颗 WM_QUIT 弹掉了，才让"自动回退"真的有资格上线。
        // 显式钉过后端（--backend 或配置 backend=）时**不做静默回退**：
        // 停摆就停住并报错。这与 #66 给 rendererInitFailed 那条已经立好的规矩一致
        //（那边早就检查了 !user_pinned_backend，这边漏了 ⇒ 同一种"尊重显式选择"在两条
        // 回退路径上行为不同）。回退只属于默认路径。
        if (pipeline.firstFrameStalled() && !ffwd_used && !user_pinned_backend) {
            ffwd_used = true;
            // 【同窗口重试】Linux 默认后端就是 gl：再"回退到 gl"没有第二个
            // 后端可换，却会 reset 管线 ⇒ 关掉当前窗口再开一个新的（现场
            // "有时同窗口、有时另开一个"）。已在 gl 时就在**同一实例**重载
            // 同一条，窗口/上下文原地保留；只有当前不是 gl 才需要重建实例。
            if (jishi::render::renderBackendIsGl()) {
                MNP_LOGI_OUT("Pipeline",
                             "session.retry reason=first_frame_stall attempt=1 "
                             "max=1 backend=gl mode=inplace");
                ffwd_notice = "首帧超时：已在当前窗口重试";
                continue;   // 不推进播放列表、不 reset 管线
            }
            MNP_LOGI_OUT("Pipeline",
                         "session.retry reason=first_frame_stall attempt=1 max=1 "
                         "backend=gl mode=rebuild");
            fprintf(stderr, "[Pipeline] 首帧超时：本条媒体改用 gl 重开（原后端=%s）\n",
                    backend ? backend : "-");
            fflush(stderr);
            ffwd_notice = "首帧超时：已自动改用 gl 后端";
            mnp_setenv("RENDER_BACKEND", "gl");
            // "下一次是回退后的会话"由上面构造处的 setFirstFrameRetryUsed(ffwd_used)
            // 交给新管线——这里不要再设第二次（对象每场全新构造，挂在这里反而会被丢掉）。
            pipeline_holder.reset();
            build_new_pipeline = true;
            continue;   // 不推进播放列表：重播同一条
        }
        if (pipeline.firstFrameStalled()) {
            MNP_LOGE_ERR("Pipeline",
                         "session.retry state=giveup reason=first_frame_stall "
                         "attempts=%d", ffwd_used ? 1 : 0);
            // 这条从"写了但不可达"变成真会走到：回退后的会话现在也会声明停摆。
            // 它现在有第二个入口：用户钉了后端 ⇒ 不回退，直接走到这里收口。
            // 两种来路的措辞必须分开——对钉过卡的人说"已回退过一次"是假的（从没回退过）。
            // 后端名走 render_backend.h 那张表：`backend` 是 CLI 上那一个词，回退之后它早就
            // 不是真相了（实测第一版就在这里把实际在跑的 gl 打印成了 d3d11）。
            const char* now = jishi::render::renderBackendIsD3D11() ? "d3d11"
                              : (jishi::render::renderBackendIsGl() ? "gl"
                                                                    : (backend ? backend : "-"));
            fprintf(stderr, "[Pipeline] 首帧超时%s ⇒ 停止本次运行（后端=%s）\n",
                    ffwd_used ? "且已回退过一次" : "（用户指定后端，不做静默回退）", now);
            fflush(stderr);
            fatalNotice(std::string("首帧超时") +
                        (ffwd_used ? "（已回退过一次）" : "（用户指定后端，不做静默回退）") +
                        "\n后端=" + now);
            session_exit = 1;   // 非零退出：静默 return 0 会让脚本/门禁把"一帧都没画"读成"正常播完"
            break;
        }
        // "流读到了结尾"不等于"用户看见了画面"。这一条走的是自然 EOF 路径，
        // 所以停摆分支（要求 firstFrameStalled()）接不住它：帧从来没进过渲染队列时，
        // 背压消失 ⇒ demux 一路冲到文件尾 ⇒ 管线报 natural EOF、进程 rc=0。
        // 这里把它记成失败但**不打断播放列表**（这一条确实已经读完了），退出码留给最后。
        if (pipeline.zeroPresentation()) {
            MNP_LOGE_ERR("ERROR", "本次会话 0 帧呈现（有视频流、非无头）"
                         "——文件读到了结尾但屏幕上什么都没有，按失败处理");
            fflush(stderr);
            session_exit = 1;
            zero_present = true;
        }

        // PGUP/PGDN 切曲请求优先于自然推进（req 已在 start 返回后取走）
        if (req == 2) {
            continue;   // 播放列表面板指定了当前项：按已设置的 current 重开
        }
        if (req < 0) {
            mnp_media_prev(media_list);  // 已是首项（repeat OFF）返回 -1：原地重播
            continue;
        }
        if (mnp_media_next(media_list) < 0) {
            // 用户显式点“下一频道”但已是末项：停在本条重播，
            // 不能像自然播完那样退出整个播放器
            if (req > 0) {
                printf("[Playlist] already last item; staying on current\n");
                fflush(stdout);
                continue;
            }
            // 列表走完但本次一帧都没呈现（纯文本会被 FFmpeg 当字符画"视频"读到
            // 文件尾）：与 argv 入口一致——回引导窗提示并继续等，不静默退出。
            if (zero_present && backToPicker(item_path)) continue;
            break;  // 列表播完（不循环）
        }
    }

    // 清理资源
    if (media_hist) {
        mnp_media_history_destroy(media_hist);
        media_hist = nullptr;
    }
    mnp_media_destroy(media_list);
    plugins.shutdown("app exit");  // 逆序卸载插件（引擎仍在，安全回调）
    SDL_Quit();
    // DetachedThread 存活观测兑现（退出收尾读一次）：收尾时仍有 detach 线程
    // 存活属设计内常态（DWM vblank 轮询、诊断 watchdog 等随进程退出），
    // 不是可恢复异常 → 取证级 debug，不设 warn。
    MNP_LOGD_OUT("Diag", "exit.detached_alive count=%d",
                 jishi::util::DetachedThread::alive());

    return session_exit;   // 只有"回退后仍停摆"或"0 帧呈现的播完"会置非零
}
