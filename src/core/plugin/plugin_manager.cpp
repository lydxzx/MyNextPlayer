// 【P4.4】C ABI 插件管理器实现
// 跨平台动态库加载：POSIX dlopen / Windows LoadLibrary（#ifdef _WIN32 包裹）
#include "plugin_manager.h"
#include "core/config/mnp_env.h"
#include "control/player_controller.h"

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

constexpr const char* kLogTag = "[SDK] ";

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
#if defined(_WIN32)
    const char* h = getenv("USERPROFILE");
#else
    const char* h = getenv("HOME");
#endif
    return h ? std::string(h) : std::string();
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
    // 【蓝图 K 项】命令传输 = 内部互斥队列（原 SDL_RegisterEvents/PushEvent 摘除）
    api_.abi_version = MNP_PLUGIN_ABI_VERSION;
    api_.user_data = this;
    api_.exec_command = &PluginManager::apiExecTrampoline;
    api_.query_state = &PluginManager::apiQueryTrampoline;
}

PluginManager::~PluginManager() {
    if (!plugins_.empty()) {
        shutdown("destructor");
    }
}

void PluginManager::bindController(jishi::control::PlayerController* controller) {
    controller_ = controller;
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
        fprintf(stderr, "%s LoadLibrary failed: %s (%lu)\n", kLogTag, path.c_str(),
                (unsigned long)GetLastError());
#else
        fprintf(stderr, "%s dlopen failed: %s (%s)\n", kLogTag, path.c_str(), dlerror());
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
        fprintf(stderr, "%s %s: missing required symbols "
                "(mnp_plugin_info/mnp_plugin_init/mnp_plugin_on_event)\n",
                kLogTag, path.c_str());
#if defined(_WIN32)
        FreeLibrary((HMODULE)h);
#else
        dlclose(h);
#endif
        return false;
    }

    const MnpPluginInfo* info = get_info();
    if (!info || info->abi_version != MNP_PLUGIN_ABI_VERSION) {
        fprintf(stderr, "%s %s: ABI version mismatch (plugin=%u host=%u), rejected\n",
                kLogTag, path.c_str(),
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
        fprintf(stderr, "%s %s: init failed (plugin returned non-zero), rejected\n",
                kLogTag, path.c_str());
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

    fprintf(stderr, "%s loaded: %s %s (%s) [%zu]\n", kLogTag, inst.name.c_str(),
            info->version ? info->version : "-", path.c_str(), plugins_.size());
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
        fprintf(stderr, "%s MNP_PLUGINS: %d plugin(s) loaded\n", kLogTag, total);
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
            fprintf(stderr, "%s default dir %s: %d plugin(s)\n", kLogTag, dir.c_str(), n);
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
    media_path_ = path;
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
    if (!self->controller_) return -1;  // 播放器未就绪（init 期命令不可用）
    return self->postCommand(cmd);
}

const char* PluginManager::apiQueryTrampoline(void* ud, const char* key,
                                              char* buf, uint32_t buf_size) {
    auto* self = static_cast<PluginManager*>(ud);
    if (!self || !key || !buf || buf_size == 0) return nullptr;
    buf[0] = '\0';

    // 无需 controller 的 key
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

    jishi::control::PlayerController* c = self->controller_;
    if (!c) return nullptr;
    std::string v = c->queryState(key);
    if (v.empty()) return nullptr;
    snprintf(buf, buf_size, "%s", v.c_str());
    return buf;
}

void PluginManager::shutdown(const char* reason) {
    if (plugins_.empty()) return;
    fprintf(stderr, "%s shutting down %zu plugin(s) (%s)\n", kLogTag,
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

}  // namespace plugin
}  // namespace core
}  // namespace jishi
