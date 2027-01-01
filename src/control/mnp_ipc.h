#ifndef JISHI_MNP_IPC_H
#define JISHI_MNP_IPC_H

// =====================================================================
// 跨进程控制通道（行文本协议 over TCP/Unix socket；兼容 mpv 风格 JSON IPC）
//
// 背景：C ABI（mnp_control.h）只解决"同进程/同库"调用；外部进程
// （Python ctypes 脚本、Qt 前端、遥控器 App）需要跨进程通道。
// 本实现最小化：非阻塞 accept/read，主线程每轮 tick() 驱动（无额外线程），
// 协议与 CommandBus 文本命令一致，另加 state/poll 查询。
//
// 协议（一问一答，行以 \n 结尾；observe 订阅后另有异步推送行）：
//   <command text>        → "OK" | "ERR <reason>"
//   state <key>           → "<value>" | "ERR unknown"
//   set <key> <value>     → "OK"
//   diag                  → 单行 JSON 脱敏诊断报告（版本/构建/后端/fps/丢帧/队列/
//                           音画差/GPU 耗时/RSS；不含任何路径明文）
//   poll                  → "EVENT <type> <arg> <str>" | "NONE"
//   observe <key> [ms]    → "OK"（注册属性订阅；缺省 200ms，范围 50..60000）；
//                           值变化时异步推送 "CHANGE <key> <value>"
//   unobserve [key]       → "OK"（取消单键订阅；无参清空本连接全部订阅）
//
// JSON 模式（同一端口自动识别，客户端首次发送以 '{' 开头的行即锁定 JSON 模式）：
//   {"command":["get_property","time-pos"],"request_id":1}
//   {"command":["get_property_string","volume"],"request_id":2}
//   {"command":["set_property","sub-delay",1.25],"request_id":3}
//   {"command":["observe_property",10,"volume"],"request_id":4}
//   {"command":["unobserve_property",10],"request_id":5}
//   {"command":["seek",12],"request_id":6}
//   {"command":["client_name"]}                       → {"data":"ipc-1",...}
//   {"command":["script-message","hello","world"]}    → 广播 client-message 事件
//   {"command":["script-message-to","ipc-2","hi"]}    → 定向给指定客户端
//   {"command":["set_property_string","volume","40"]} → set_property 别名
//   {"command":["observe_property_string",11,"volume"]} → 事件 data 恒为字符串
//   {"command":["get_time_us"]} / {"command":["get_version"]} → 整数
//   {"command":["request_log_messages","info"]}       → 之后推 log-message 事件
//   {"command":["enable_event","client-message"]} / disable_event → 事件开关
//   响应：{"data":...,"error":"success","request_id":...}；
//   订阅事件：{"event":"property-change","id":10,"name":"volume","data":...}
//   客户端消息事件：{"event":"client-message","args":["hello","world"]}
//   日志事件：{"event":"log-message","prefix":"Tag","level":"info","text":"...","terminal":false}
//   （行协议连接也可发送 script-message / script-message-to 文本行广播给 JSON
//   连接；行协议本身没有事件通道，不接收 client-message 事件）
// 安全：TCP 仅绑定 127.0.0.1；Unix socket 文件权限收紧为 0600（仅属主可连）。
// 默认不启用（需 MNP_IPC_PORT / MNP_IPC_SOCK）。
// =====================================================================

#include <cstdint>
#include <string>
#include <vector>

namespace jishi {
namespace control {

class IpcServer {
public:
    IpcServer() = default;
    ~IpcServer();

    // port=0 且 path 为空 → 不启用。返回是否成功监听。
    bool start(uint16_t port, const std::string& unix_path = std::string());
    void stop();
    bool running() const { return listen_fd_ >= 0; }

    // 非阻塞驱动（主循环每轮调用；内部 poll timeout=0；末尾推送到期订阅）
    void tick();

    uint16_t port() const { return port_; }

    // 同时在线客户端上限（acceptNew 封顶，超出者立即关闭；防止失控客户端
    // 循环 connect 把 clients_ 撑爆 / 耗尽 fd）。测试直接引用此常量。
    static constexpr size_t kMaxClients = 32;

private:
    struct Observe {
        std::string key;
        int interval_ms = 200;
        long long next_due_ms = 0;
        std::string last_value;
        bool has_last = false;
        int json_id = 0;                 // 0 = 行协议订阅；>0 = JSON property-change 的 id
        std::string json_name;           // 订阅时使用的 mpv 属性名（事件回显）
        bool json_string_data = false;   // observe_property_string：data 恒为字符串
    };
    struct Client {
        int fd;
        std::string input;
        std::string output;
        std::vector<Observe> observes;   // 本连接的属性订阅（断开即随对象销毁）
        bool json_mode = false;          // 首次发送 JSON 行后锁定，响应/事件统一 JSON
        std::string name;                // 连接名 ipc-N（client_name / script-message-to）
        // request_log_messages：-1=关闭；否则最低日志级别（0=Error..3=Debug）
        int log_level = -1;
        unsigned long long last_log_seq = 0;   // 已推/已跳过的日志序号水位
        bool ev_property_change = true;        // enable_event/disable_event 开关
        bool ev_client_message = true;
        bool ev_log_message = true;
    };
    // 待广播的 client-message 事件：target 为空 = 所有 JSON 连接，
    // 否则仅发给同名连接。先收集、后在 service 中冲刷，保证"先回复后事件"且
    // 不在遍历 clients_ 时因 queueReply 溢出 dropClient 踩失效迭代器。
    struct PendingCast {
        std::string target;
        std::string line;
    };

    void acceptNew();
    void dropClient(int fd);
    void queueReply(int fd, const std::string& reply);
    bool flushClient(int fd);
    void service(int fd);
    std::string handleLine(const std::string& line);
    std::string handleJsonLine(int fd, const std::string& line);
    // set <key> <value> 的共用实现（行协议 set 与 JSON set_property 共用）
    std::string handleSetProperty(const std::string& key, const std::string& val);
    // observe/unobserve 需要连接上下文（订阅表挂在 Client 上）
    std::string handleObserve(int fd, const std::string& line, bool remove);
    // script-message / script-message-to：校验参数并挂起广播；返回错误串（空=成功）
    std::string queueClientMessage(const std::string& target,
                                   const std::vector<std::string>& args);
    void flushPendingCasts();
    void pushObserves();
    // request_log_messages 增量推送 log-message 事件（按 ring entry seq 水位）
    void pushLogMessages();

    int listen_fd_ = -1;
    uint16_t port_ = 0;
    std::string unix_path_;
    // 本实例绑定成功的 Unix socket inode 身份（POSIX st_dev/st_ino）：
    // stop() 只在磁盘上该路径仍是同一个 inode 时才 unlink，避免误删后来者的 socket。
    unsigned long long bound_dev_ = 0;
    unsigned long long bound_ino_ = 0;
    bool bound_unix_valid_ = false;
    std::vector<Client> clients_;
    unsigned next_client_seq_ = 0;       // 连接名 ipc-N 的自增序号
    std::vector<PendingCast> pending_casts_;
};

}  // namespace control
}  // namespace jishi

#endif  // JISHI_MNP_IPC_H
