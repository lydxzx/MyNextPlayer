// C ABI 插件管理器实现
// 跨平台动态库加载：POSIX dlopen / Windows LoadLibrary（#ifdef _WIN32 包裹）
#include "plugin_manager.h"
#include "core/config/mnp_env.h"
#include "control/player_controller.h"
#include "util/log.h"
#include "util/mnp_home.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
#else
    #include <dlfcn.h>
    #include <dirent.h>
    #include <sys/stat.h>
#endif

namespace jishi {
namespace core {
namespace plugin {

namespace {

// 平台：动态库扩展名 / 目录项判定 / home 目录
#if defined(_WIN32)
    constexpr const char* kLibExt = ".dll";
    bool isLibFile(const char* name) {
        size_t n = strlen(name);
        return n > 4 && _stricmp(name + n - 4, kLibExt) == 0;
    }
#else
    constexpr const char* kLibExt = ".so";
    bool isLibFile(const char* name) {
        size_t n = strlen(name);
        return n > 3 && strcmp(name + n - 3, kLibExt) == 0;
    }
#endif

std::string homeDir() {
    return jishi::util::homeDir();
}

bool isDirectory(const std::string& p) {
#if defined(_WIN32)
    DWORD attr = GetFileAttributesA(p.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY);
#else
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

}  // namespace

PluginManager::PluginManager() {
    // 命令传输 = 内部互斥队列（原 SDL_RegisterEvents/PushEvent 摘除）
    api_.abi_version = MNP_PLUGIN_ABI_VERSION;
    api_.user_data = this;
    api_.exec_command = &PluginManager::apiExecTrampoline;
    api_.query_state = &PluginManager::apiQueryTrampoline;
}

PluginManager::~PluginManager() {
    unbindController(nullptr);
    shutdown("destructor");
}

void PluginManager::bindController(jishi::control::PlayerController* controller) {
    std::lock_guard<std::mutex> lk(controller_mu_);
    controller_ = controller;
}

void PluginManager::unbindController(jishi::control::PlayerController* expected) {
    std::unique_lock<std::mutex> lk(controller_mu_);
    if (expected && controller_ != expected) return;
    controller_ = nullptr;
    controller_cv_.wait(lk, [&] { return controller_calls_ == 0; });
}

bool PluginManager::loadOne(const std::string& path) {
    if (path.empty()) return false;

#if defined(_WIN32)
    HMODULE h = LoadLibraryA(path.c_str());
#else
    void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
#endif
    if (!h) {
#if defined(_WIN32)
        // 确定原因：Windows 给系统错误码，POSIX 给 dlerror 文本，不合并。
        MNP_LOGE_ERR("SDK", "plugin.load_failed path=%s loader=LoadLibrary code=%lu",
                     path.c_str(), (unsigned long)GetLastError());
#else
        MNP_LOGE_ERR("SDK", "plugin.load_failed path=%s loader=dlopen detail=%s",
                     path.c_str(), dlerror());
#endif
        return false;
    }

    // 4 符号解析（info/init/on_event 必须；shutdown 可缺省）
#if defined(_WIN32)
    #define MNP_GET_SYM(h, name) GetProcAddress((HMODULE)(h), name)
#else
    #define MNP_GET_SYM(h, name) dlsym((h), name)
#endif
    auto get_info = reinterpret_cast<MnpPluginGetInfoFn>(MNP_GET_SYM(h, "mnp_plugin_info"));
    auto init_fn  = reinterpret_cast<MnpPluginInitFn>(MNP_GET_SYM(h, "mnp_plugin_init"));
    auto on_event = reinterpret_cast<MnpPluginEventFn>(MNP_GET_SYM(h, "mnp_plugin_on_event"));
    auto shut_fn  = reinterpret_cast<MnpPluginShutdownFn>(MNP_GET_SYM(h, "mnp_plugin_shutdown"));

    if (!get_info || !init_fn || !on_event) {
        MNP_LOGE_ERR("SDK", "plugin.reject path=%s reason=missing_symbols "
                            "required=mnp_plugin_info,mnp_plugin_init,mnp_plugin_on_event",
                     path.c_str());
#if defined(_WIN32)
        FreeLibrary((HMODULE)h);
#else
        dlclose(h);
#endif
        return false;
    }

    const MnpPluginInfo* info = get_info();
    if (!info || info->abi_version != MNP_PLUGIN_ABI_VERSION) {
        MNP_LOGE_ERR("SDK", "plugin.reject path=%s reason=abi_mismatch plugin=%u host=%u "
                            "(ABI version mismatch, rejected)",
                     path.c_str(),
                     info ? (unsigned)info->abi_version : 0u,
                     (unsigned)MNP_PLUGIN_ABI_VERSION);
#if defined(_WIN32)
        FreeLibrary((HMODULE)h);
#else
        dlclose(h);
#endif
        return false;
    }

    if (init_fn(&api_) != 0) {
        MNP_LOGE_ERR("SDK", "plugin.reject path=%s reason=init_failed rc=nonzero",
                     path.c_str());
#if defined(_WIN32)
        FreeLibrary((HMODULE)h);
#else
        dlclose(h);
#endif
        return false;
    }

    Instance inst;
    inst.handle = h;
    inst.get_info = get_info;
    inst.on_event = on_event;
    inst.shutdown_fn = shut_fn;
    inst.name = (info->name && *info->name) ? info->name : "unnamed";
    inst.path = path;
    plugins_.push_back(inst);

    MNP_LOGI_ERR("SDK", "plugin.loaded name=%s ver=%s path=%s count=%zu",
                 inst.name.c_str(), info->version ? info->version : "-",
                 path.c_str(), plugins_.size());
    return true;
}

int PluginManager::scanDir(const std::string& dir) {
    if (dir.empty()) return 0;
    int n = 0;
#if defined(_WIN32)
    WIN32_FIND_DATAA fd;
    std::string pattern = dir + "\\*" + kLibExt;
    HANDLE find = FindFirstFileA(pattern.c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) return 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (loadOne(dir + "\\" + fd.cFileName)) n++;
    } while (FindNextFileA(find, &fd));
    FindClose(find);
#else
    DIR* d = opendir(dir.c_str());
    if (!d) return 0;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (!isLibFile(ent->d_name)) continue;
        std::string full = dir + "/" + ent->d_name;
        struct stat st;
        if (stat(full.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (loadOne(full)) n++;
    }
    closedir(d);
#endif
    return n;
}

int PluginManager::loadFromEnvironment() {
    int total = 0;

    // 1) MNP_PLUGINS：':'(POSIX)/';'(Win) 分隔，条目可为目录或文件
#if defined(_WIN32)
    constexpr char kSep = ';';
#else
    constexpr char kSep = ':';
#endif
    const char* env = mnp_env("MNP_PLUGINS");
    if (env && *env) {
        std::string list(env);
        size_t pos = 0;
        while (pos <= list.size()) {
            size_t next = list.find(kSep, pos);
            std::string item = list.substr(
                pos, next == std::string::npos ? std::string::npos : next - pos);
            // trim
            size_t b = item.find_first_not_of(" \t");
            size_t e = item.find_last_not_of(" \t");
            if (b != std::string::npos) {
                item = item.substr(b, e - b + 1);
                if (!item.empty()) {
                    // 目录 → 扫描全部插件；否则按单个文件加载
                    if (isDirectory(item)) {
                        total += scanDir(item);
                    } else {
                        total += loadOne(item) ? 1 : 0;
                    }
                }
            }
            if (next == std::string::npos) break;
            pos = next + 1;
        }
        MNP_LOGI_ERR("SDK", "plugins.env_loaded count=%d env=MNP_PLUGINS", total);
    }

    // 2) 默认插件目录 ~/.jishi_player_plugins/
    std::string home = homeDir();
    if (!home.empty()) {
#if defined(_WIN32)
        std::string dir = home + "\\.jishi_player_plugins";
#else
        std::string dir = home + "/.jishi_player_plugins";
#endif
        int n = scanDir(dir);
        if (n > 0) {
            MNP_LOGI_ERR("SDK", "plugins.dir_loaded dir=%s count=%d", dir.c_str(), n);
            total += n;
        }
    }
    return total;
}

void PluginManager::dispatchEvent(int event, double arg, const char* str) {
    MnpEventData ev{event, arg, str};
    for (Instance& p : plugins_) {
        p.on_event(&ev);
    }
}

void PluginManager::notifyMediaLoaded(const std::string& path) {
    {
        std::lock_guard<std::mutex> lk(controller_mu_);
        media_path_ = path;
    }
    dispatchEvent(MNP_EVENT_LOAD, 0.0, path.c_str());
}

int PluginManager::postCommand(const std::string& cmd) {
    if (cmd.empty()) return -1;
    if (cmd.size() > 4096) return -1;  // 防异常长命令
    char* copy = static_cast<char*>(malloc(cmd.size() + 1));
    if (!copy) return -1;
    memcpy(copy, cmd.c_str(), cmd.size() + 1);
    {
        std::lock_guard<std::mutex> lk(cmd_mu_);
        if (cmd_queue_.size() >= kMaxPendingCommands) {
            // 洪泛封顶：插件线程反复 exec_command 而渲染线程消费不来时，
            // 拒绝新命令（返回 -1 给插件），队列保持有界。
            free(copy);
            return -1;
        }
        cmd_queue_.push_back(copy);   // popCommand 消费后 free
    }
    return 0;
}

char* PluginManager::popCommand() {
    std::lock_guard<std::mutex> lk(cmd_mu_);
    if (cmd_queue_.empty()) return nullptr;
    char* cmd = cmd_queue_.front();
    cmd_queue_.pop_front();
    return cmd;
}

int PluginManager::apiExecTrampoline(void* ud, const char* cmd) {
    auto* self = static_cast<PluginManager*>(ud);
    if (!self || !cmd) return -1;
    std::lock_guard<std::mutex> lk(self->controller_mu_);
    if (!self->controller_) return -1;  // 播放器未就绪（init 期命令不可用）
    return self->postCommand(cmd);
}

const char* PluginManager::apiQueryTrampoline(void* ud, const char* key,
                                              char* buf, uint32_t buf_size) {
    auto* self = static_cast<PluginManager*>(ud);
    if (!self || !key || !buf || buf_size == 0) return nullptr;
    buf[0] = '\0';

    // 无需 controller 的 key
    {
        std::lock_guard<std::mutex> lk(self->controller_mu_);
        if (strcmp(key, "path") == 0) {
            snprintf(buf, buf_size, "%s", self->media_path_.c_str());
            return buf;
        }
        if (strcmp(key, "title") == 0) {
            size_t slash = self->media_path_.find_last_of("/\\");
            snprintf(buf, buf_size, "%s",
                     slash == std::string::npos ? self->media_path_.c_str()
                                                : self->media_path_.c_str() + slash + 1);
            return buf;
        }
    }

    jishi::control::PlayerController* c = nullptr;
    {
        std::lock_guard<std::mutex> lk(self->controller_mu_);
        c = self->controller_;
        if (!c) return nullptr;
        ++self->controller_calls_;
    }
    struct QueryGuard {
        PluginManager* self;
        ~QueryGuard() {
            std::lock_guard<std::mutex> lk(self->controller_mu_);
            --self->controller_calls_;
            if (self->controller_calls_ == 0) self->controller_cv_.notify_all();
        }
    } guard{self};
    std::string v = c->queryState(key);
    if (v.empty()) return nullptr;
    snprintf(buf, buf_size, "%s", v.c_str());
    return buf;
}

void PluginManager::drainCommands() {
    std::lock_guard<std::mutex> lk(cmd_mu_);
    while (!cmd_queue_.empty()) {
        char* cmd = cmd_queue_.front();
        cmd_queue_.pop_front();
        free(cmd);  // 与 popCommand 消费侧同一释放口径
    }
}

void PluginManager::shutdown(const char* reason) {
    if (!plugins_.empty()) {
        MNP_LOGI_ERR("SDK", "plugin.shutdown count=%zu reason=%s",
                     plugins_.size(), reason ? reason : "");
        // 逆序卸载（后加载先关闭）
        for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
            if (it->shutdown_fn) {
                it->shutdown_fn();
            }
#if defined(_WIN32)
            FreeLibrary((HMODULE)it->handle);
#else
            dlclose(it->handle);
#endif
        }
        plugins_.clear();
    }
    // 卸载插件后排空未消费命令：postCommand 的 malloc 串必须有配对释放，
    // 否则退出/重载时残留命令随对象泄漏。
    drainCommands();
}

}  // namespace plugin
}  // namespace core
}  // namespace jishi
