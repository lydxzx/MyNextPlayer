#ifndef JISHI_PLUGIN_MANAGER_H
#define JISHI_PLUGIN_MANAGER_H

#include <string>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <cstdint>

#include "core/plugin/command_bus.h"
#include "plugin/mnp_plugin.h"  // include/plugin 公共 C ABI 头

namespace jishi { namespace control { class PlayerController; } }

// C ABI 插件管理器：
//   - dlopen/LoadLibrary 加载共享库（.so/.dll），校验 ABI 版本后 init
//   - 渲染线程 dispatchEvent 广播事件（LOAD/PLAY/PAUSE/SEEK/EOF/QUIT/TICK）
//   - 插件命令经内部互斥队列投递到渲染线程执行（任意插件线程可调；
// 原 SDL_PushEvent 传输层替换为队列，时序契约不变：
//     malloc→push→渲染线程 handleEvents pop 后 free）
// 生命周期：main 持有实例；AsyncPipeline::setPluginManager 注入 controller 并接线。
namespace jishi {
namespace core {
namespace plugin {

class PluginManager {
public:
    PluginManager();
    ~PluginManager();  // 未显式 shutdown 时兜底

    PluginManager(const PluginManager&) = delete;
    PluginManager& operator=(const PluginManager&) = delete;

    // 绑定命令执行/状态查询目标（AsyncPipeline::setPluginManager 内调用）
    void bindController(jishi::control::PlayerController* controller);
    void unbindController(jishi::control::PlayerController* expected);

    // 加载单个插件文件；返回 false（原因已打日志）
    bool loadOne(const std::string& path);

    // 扫描目录下全部插件文件；返回成功加载数
    int scanDir(const std::string& dir);

    // 从环境加载：MNP_PLUGINS（分隔符 ':' 或 ';'，条目可为目录或文件）
    // + 默认目录 ~/.jishi_player_plugins/（不存在则跳过）。返回成功加载数。
    int loadFromEnvironment();

    // 渲染线程调用：广播事件给全部插件
    void dispatchEvent(int event, double arg, const char* str);

    // 媒体加载完成：记录 path（query_state 的 path/title 来源）+ 广播 LOAD
    void notifyMediaLoaded(const std::string& path);

    // 渲染线程调用：取一条待执行命令（malloc 字符串，调用方
    // free）。队列空返回 nullptr。替代原 SDL 自定义事件传输。
    char* popCommand();

    // 待执行命令队列上限：插件线程经 api->exec_command 洪泛投递时封顶
    // （每条命令 ≤4KB ⇒ 256 条 = 1MB 上界），超限时 postCommand 返回 -1
    // 且不分配/不入队；测试引用同一常量。
    static constexpr size_t kMaxPendingCommands = 256;

    size_t count() const { return plugins_.size(); }
    bool empty() const { return plugins_.empty(); }

    // 逆序调用插件 shutdown 并卸载库
    void shutdown(const char* reason);

private:
    friend class PluginManagerCmdQueueTest;

    struct Instance {
        void* handle = nullptr;      // 库句柄（平台相关）
        MnpPluginGetInfoFn get_info = nullptr;
        MnpPluginEventFn on_event = nullptr;
        MnpPluginShutdownFn shutdown_fn = nullptr;  // 可为 NULL
        std::string name;
        std::string path;
    };

    // MnpPlayerApi 回调（trampoline）
    static int apiExecTrampoline(void* ud, const char* cmd);
    static const char* apiQueryTrampoline(void* ud, const char* key,
                                          char* buf, uint32_t buf_size);
    int postCommand(const std::string& cmd);  // 内部队列投递（渲染线程 popCommand 消费）
    void drainCommands();  // 排空残留命令队列（shutdown/析构时释放未消费的 malloc 串）

    MnpPlayerApi api_{};
    std::vector<Instance> plugins_;
    jishi::control::PlayerController* controller_ = nullptr;
    std::mutex controller_mu_;
    std::condition_variable controller_cv_;
    int controller_calls_ = 0;
    std::string media_path_;
    // 插件线程 → 渲染线程命令队列（malloc 字符串；pop 后调用方 free）
    std::mutex cmd_mu_;
    std::deque<char*> cmd_queue_;
};

}  // namespace plugin
}  // namespace core
}  // namespace jishi

#endif  // JISHI_PLUGIN_MANAGER_H
