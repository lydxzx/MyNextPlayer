// 跨进程控制通道实现（非阻塞，主线程 tick 驱动）
#include "mnp_ipc.h"
#include "control/mnp_control_internal.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SockLen = int;
#define MNPSOCK_INVALID INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
using SockLen = socklen_t;
#define MNPSOCK_INVALID (-1)
#endif

extern "C" {
#include "control/mnp_control.h"
}

#include "util/log.h"
#include "control/diag_report.h"
#include "control/ipc_json.h"
#include "core/plugin/command_bus.h"

namespace jishi {
namespace control {

namespace {

// 单行上限：无换行的超长输入直接断开，避免接收缓冲无界增长。
constexpr size_t kMaxLineBytes = 64 * 1024;
constexpr size_t kMaxPendingOutputBytes = 256 * 1024;

void setNonBlock(int fd) {
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket((SOCKET)fd, FIONBIO, &mode);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
}

void closeFd(int fd) {
    if (fd < 0) return;
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    ::close(fd);
#endif
}

#ifndef _WIN32
enum class UnixProbe { Free, Active, StaleRefused, Ambiguous };

// 非阻塞探测 AF_UNIX 路径活性：
// - Free：路径已不存在；
// - Active：能建立连接（确有活跃服务）；
// - StaleRefused：明确收到 ECONNREFUSED（无监听者，可能是 backlog 瞬时满）；
// - Ambiguous：超时、EACCES、其他错误或 poll 异常——一律按"不能动它"处理，绝不 unlink。
UnixProbe probeUnixSocket(const std::string& path) {
    struct stat st{};
    if (::lstat(path.c_str(), &st) != 0) {
        return (errno == ENOENT) ? UnixProbe::Free : UnixProbe::Ambiguous;
    }
    int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (probe < 0) return UnixProbe::Ambiguous;
    setNonBlock(probe);
    sockaddr_un paddr{};
    paddr.sun_family = AF_UNIX;
    std::memcpy(paddr.sun_path, path.c_str(), path.size() + 1);
    const int rc = ::connect(probe, reinterpret_cast<sockaddr*>(&paddr), sizeof(paddr));
    if (rc == 0) {
        closeFd(probe);
        return UnixProbe::Active;
    }
    if (errno == ENOENT) {
        closeFd(probe);
        return UnixProbe::Free;
    }
    if (errno == ECONNREFUSED) {
        closeFd(probe);
        return UnixProbe::StaleRefused;
    }
    if (errno != EINPROGRESS) {
        closeFd(probe);
        return UnixProbe::Ambiguous;
    }
    struct pollfd pfd{};
    pfd.fd = probe;
    pfd.events = POLLOUT;
    const int pr = ::poll(&pfd, 1, 150);
    if (pr <= 0) {
        closeFd(probe);
        return UnixProbe::Ambiguous;   // 超时无响应：宁拒启动不误删
    }
    int so_err = 0;
    socklen_t olen = sizeof(so_err);
    if (::getsockopt(probe, SOL_SOCKET, SO_ERROR, &so_err, &olen) != 0) {
        closeFd(probe);
        return UnixProbe::Ambiguous;
    }
    closeFd(probe);
    if (so_err == 0) return UnixProbe::Active;
    if (so_err == ECONNREFUSED) return UnixProbe::StaleRefused;
    return UnixProbe::Ambiguous;
}
#endif  // !_WIN32

}  // namespace

IpcServer::~IpcServer() {
    stop();
}

bool IpcServer::start(uint16_t port, const std::string& unix_path) {
    if (port == 0 && unix_path.empty()) {
        return false;  // 未配置 → 不启用
    }
#ifdef _WIN32
    if (!unix_path.empty()) return false;  // Windows 走 TCP
    WSADATA wsa;
    static bool wsa_init = false;
    if (!wsa_init) { WSAStartup(MAKEWORD(2, 2), &wsa); wsa_init = true; }
#endif

    if (!unix_path.empty()) {
#ifndef _WIN32
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        if (unix_path.size() >= sizeof(addr.sun_path)) {
            MNP_LOGE_ERR("IPC", "listen.failed socket=unix reason=path_too_long");
            return false;   // 不截断：bind/chmod/stop 必须使用同一完整路径
        }
        struct stat st{};
        if (::lstat(unix_path.c_str(), &st) == 0) {
            if (!S_ISSOCK(st.st_mode)) {
                MNP_LOGE_ERR("IPC", "listen.failed socket=unix reason=path_not_socket");
                return false;   // 普通文件/目录绝不删除或覆盖
            }
            // 只有两次间隔 50ms 的非阻塞探测都明确 ECONNREFUSED 才视为陈旧无监听；
            // Active / 超时 / EACCES / backlog 瞬时满一律拒绝启动，绝不误删。
            const UnixProbe p1 = probeUnixSocket(unix_path);
            if (p1 == UnixProbe::Ambiguous) {
                MNP_LOGW_ERR("IPC", "listen.rejected socket=unix reason=probe_inconclusive");
                return false;
            }
            if (p1 == UnixProbe::Active) {
                MNP_LOGW_ERR("IPC", "listen.rejected socket=unix reason=already_active");
                return false;
            }
            if (p1 == UnixProbe::StaleRefused) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                const UnixProbe p2 = probeUnixSocket(unix_path);
                if (p2 == UnixProbe::Active) {
                    MNP_LOGW_ERR("IPC", "listen.rejected socket=unix reason=already_active");
                    return false;
                }
                if (p2 == UnixProbe::Ambiguous) {
                    MNP_LOGW_ERR("IPC", "listen.rejected socket=unix reason=probe_inconclusive");
                    return false;
                }
            }
        } else if (errno != ENOENT) {
            return false;
        }

        // 先 bind 到同目录临时 socket 路径，listen+chmod 后原子 rename 到目标路径：
        // 全程不先 unlink 目标路径，消除“unlink 与 bind 之间目标不存在/被抢占”窗口。
        const size_t slash_pos = unix_path.find_last_of('/');
        const std::string dir_prefix = (slash_pos == std::string::npos) ? "" : unix_path.substr(0, slash_pos + 1);
        const std::string tmp_path = dir_prefix + ".mnp-ipc-" +
                                     std::to_string(static_cast<long long>(::getpid())) + ".sock";
        if (tmp_path.size() >= sizeof(addr.sun_path)) {
            MNP_LOGE_ERR("IPC", "listen.failed socket=unix reason=tmp_path_too_long");
            return false;
        }
        struct stat tst{};
        if (::lstat(tmp_path.c_str(), &tst) == 0) {
            if (!S_ISSOCK(tst.st_mode) || tst.st_uid != ::geteuid()) {
                MNP_LOGE_ERR("IPC", "listen.failed socket=unix reason=tmp_path_conflict");
                return false;
            }
            ::unlink(tmp_path.c_str());
        }
        sockaddr_un taddr{};
        taddr.sun_family = AF_UNIX;
        std::memcpy(taddr.sun_path, tmp_path.c_str(), tmp_path.size() + 1);

        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return false;
        const mode_t old_umask = ::umask(0077);
        const bool bind_ok = ::bind(fd, (sockaddr*)&taddr, sizeof(taddr)) == 0;
        const bool bound = bind_ok && ::listen(fd, 128) == 0;
        ::umask(old_umask);
        if (!bound) {
            closeFd(fd);
            if (bind_ok) ::unlink(tmp_path.c_str());
            return false;
        }
        ::chmod(tmp_path.c_str(), 0600);
        setNonBlock(fd);
        if (::rename(tmp_path.c_str(), unix_path.c_str()) != 0) {
            closeFd(fd);
            ::unlink(tmp_path.c_str());
            return false;
        }
        listen_fd_ = fd;
        unix_path_ = unix_path;
        bound_unix_valid_ = false;
        if (::lstat(unix_path_.c_str(), &st) == 0 && S_ISSOCK(st.st_mode)) {
            bound_dev_ = static_cast<unsigned long long>(st.st_dev);
            bound_ino_ = static_cast<unsigned long long>(st.st_ino);
            bound_unix_valid_ = true;
        }
        MNP_LOGI_OUT("IPC", "listen.ready socket=unix path=%s", unix_path.c_str());
        return true;
#else
        return false;
#endif
    }

    int fd = (int)::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);  // 仅本机
    addr.sin_port = ::htons(port);
    if (::bind(fd, (sockaddr*)&addr, sizeof(addr)) != 0 || ::listen(fd, 8) != 0) {
        closeFd(fd);
        return false;
    }
    setNonBlock(fd);
    listen_fd_ = fd;
    port_ = port;
    MNP_LOGI_OUT("IPC", "listen.ready host=127.0.0.1 port=%u", (unsigned)port);
    return true;
}

void IpcServer::stop() {
    for (const auto& client : clients_) closeFd(client.fd);
    clients_.clear();
    if (listen_fd_ >= 0) {
        closeFd(listen_fd_);
        listen_fd_ = -1;
    }
#ifndef _WIN32
    if (bound_unix_valid_ && !unix_path_.empty()) {
        struct stat cur{};
        // 只删除仍是本实例绑定 inode 的 socket；若路径已被后来的实例原子替换，
        // 当前 inode 不一致则绝不动它。
        if (::lstat(unix_path_.c_str(), &cur) == 0 && S_ISSOCK(cur.st_mode) &&
            static_cast<unsigned long long>(cur.st_dev) == bound_dev_ &&
            static_cast<unsigned long long>(cur.st_ino) == bound_ino_) {
            ::unlink(unix_path_.c_str());
        }
    }
    unix_path_.clear();
    bound_dev_ = 0;
    bound_ino_ = 0;
    bound_unix_valid_ = false;
#endif
}

void IpcServer::acceptNew() {
    if (listen_fd_ < 0) return;
    for (int i = 0; i < 8; i++) {  // 每轮最多接 8 个，防饿死主循环
        int c = (int)::accept(listen_fd_, nullptr, nullptr);
        if (c < 0) break;
        if (clients_.size() >= kMaxClients) {
            // 连接数封顶（OBS-IPC-CLIENTS）：直接关掉新来者，既不为它分配
            // 输入/输出缓冲，也不动既有连接；continue 继续排空 backlog
            //（每轮最多处理 8 个），避免监听队列长期堆满。
            closeFd(c);
            continue;
        }
        setNonBlock(c);
        Client client{};
        client.fd = c;
        client.name = "ipc-" + std::to_string(++next_client_seq_);
        clients_.push_back(std::move(client));
    }
}

void IpcServer::dropClient(int fd) {
    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        if (it->fd == fd) {
            clients_.erase(it);
            break;
        }
    }
    closeFd(fd);
}

void IpcServer::queueReply(int fd, const std::string& reply) {
    // 先标记、跳出迭代后再统一清理：旧写法在 range-for 内 dropClient(fd)
    // 直接 erase 当前元素，虽因紧随其后的 return 侥幸安全，但任何后续改动
    // 都会踩到失效迭代器。这里把"追加"和"摘除"分成两步。
    bool overflow = false;
    for (auto& client : clients_) {
        if (client.fd != fd) continue;
        client.output += reply;
        if (client.output.empty() || client.output.back() != '\n') {
            client.output.push_back('\n');
        }
        overflow = client.output.size() > kMaxPendingOutputBytes;
        break;
    }
    if (overflow) dropClient(fd);
}

bool IpcServer::flushClient(int fd) {
    for (auto it = clients_.begin(); it != clients_.end(); ++it) {
        if (it->fd != fd) continue;
        while (!it->output.empty()) {
#ifdef _WIN32
            int n = ::send((SOCKET)fd, it->output.data(),
                           (int)std::min<size_t>(it->output.size(), 64 * 1024), 0);
            if (n > 0) {
                it->output.erase(0, (size_t)n);
                continue;
            }
            if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) return true;
#else
            ssize_t n = ::send(fd, it->output.data(),
                               std::min<size_t>(it->output.size(), 64 * 1024), MSG_NOSIGNAL);
            if (n > 0) {
                it->output.erase(0, (size_t)n);
                continue;
            }
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) {
                return true;
            }
#endif
            clients_.erase(it);
            closeFd(fd);
            return false;
        }
        return true;
    }
    return false;
}

namespace {

// 从状态提供者/快照读一个键的文本；未知键返回空串。
std::string diagQueryState(const char* key) {
    char buf[256];
    const int n = mnp_ctl_get_state(mnp_ctl_default(), key, buf, sizeof(buf));
    return n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string();
}

// state / observe / pushObserves 统一状态查询缓冲：长 JSON（如带标题的播放列表）
// 不能被 1024 字节缓冲静默截断成非法 JSON；超限时由 provider 返回明确错误对象。
constexpr size_t kIpcStateBuf = 64 * 1024;

int queryStateValue(const std::string& key, std::string* out) {
    std::vector<char> buf(kIpcStateBuf);
    const int n = mnp_ctl_get_state(mnp_ctl_default(), key.c_str(),
                                    buf.data(), buf.size());
    if (out) {
        out->clear();
        if (n > 0) out->assign(buf.data(), static_cast<size_t>(n));
    }
    return n;
}

// 脱敏诊断报告（IPC `diag`）：只拼白名单字段，不含任何路径/URL/媒体名。
std::string buildDiagReportLine() {
    return diagReportLineFromQuery(
        [](const char* key) { return diagQueryState(key); });
}

}  // namespace

std::string IpcServer::handleLine(const std::string& line) {
    if (line.empty()) return "ERR empty";
    // 客户端消息广播（mpv script-message 语义）：行协议连接也可触发，
    // 事件只推给 JSON 模式连接（行协议本身没有事件通道）。
    if (line == "script-message" || line.rfind("script-message ", 0) == 0 ||
        line == "client-message" || line.rfind("client-message ", 0) == 0) {
        std::istringstream iss(line);
        std::string cmd, tok;
        iss >> cmd;
        std::vector<std::string> args;
        while (iss >> tok) args.push_back(tok);
        const std::string err = queueClientMessage(std::string(), args);
        return err.empty() ? std::string("OK") : err;
    }
    if (line == "script-message-to" || line.rfind("script-message-to ", 0) == 0) {
        std::istringstream iss(line);
        std::string cmd, target, tok;
        iss >> cmd >> target;
        if (target.empty()) return "ERR arg";
        std::vector<std::string> args;
        while (iss >> tok) args.push_back(tok);
        const std::string err = queueClientMessage(target, args);
        return err.empty() ? std::string("OK") : err;
    }
    if (line == "diag") {
        return buildDiagReportLine();
    }
    if (line == "diag_export") {
        const std::string name = diagDefaultReportFileName();
        return diagWriteReportFile(name, buildDiagReportLine()) ? ("OK " + name)
                                                                : std::string("ERR export");
    }
    if (line.rfind("state ", 0) == 0) {
        std::string key = line.substr(6);
        std::string val;
        // 提供者路径可能不写结尾 0：按返回长度构造，不靠 NUL 结束符读
        return queryStateValue(key, &val) > 0 ? val : "ERR unknown";
    }
    if (line.rfind("set ", 0) == 0) {
        size_t sp = line.find(' ', 4);
        if (sp == std::string::npos) return "ERR arg";
        return handleSetProperty(line.substr(4, sp - 4), line.substr(sp + 1));
    }
    if (line == "poll") {
        int ev = 0;
        double arg = 0.0;
        char sbuf[256];
        if (mnp_ctl_poll(mnp_ctl_default(), &ev, &arg, sbuf, sizeof(sbuf)) == 1) {
            char out[320];
            std::snprintf(out, sizeof(out), "EVENT %d %.6f %s", ev, arg, sbuf);
            return std::string(out);
        }
        return "NONE";
    }
    // 其余按命令文本投递（返回码区分：0 ok / -1 arg / -2 parse / -3 full）
    int rc = mnp_ctl_command(mnp_ctl_default(), line.c_str());
    if (rc == 0) return "OK";
    if (rc == -1) return "ERR arg";
    if (rc == -3) return "ERR full";
    return "ERR parse";
}

std::string IpcServer::handleSetProperty(const std::string& key,
                                         const std::string& val) {
    // 播放参数属性写入（白名单 → 命令总线执行，与 mpv set_property 对齐）。
    // 必须走命令总线而非 set_state：后者只写状态缓存，会伪造 pos/volume 等快照。
    struct PropCmd { const char* prop; const char* cmd; bool allow_reset; };
    static const PropCmd kProps[] = {
        {"audio-delay", "audio_delay", false},
        {"sub-delay",   "sub_delay",   false},
        {"sub-scale",   "sub_scale",   true},
        {"sub-outline", "sub_outline", true},
        {"sub-color",   "sub_color",   true},
        {"sub-font",    "sub_font",    true},
        {"volume",      "volume",      false},
        {"speed",       "speed",       false},
    };
    for (const auto& p : kProps) {
        if (key != p.prop) continue;
        if (val.empty() || val.size() > 256) return "ERR arg";
        for (unsigned char ch : val) {
            if (ch < 0x20 || ch == 0x7f) return "ERR arg";
        }
        if (!p.allow_reset && (val == "reset" || val == "default")) return "ERR arg";
        const std::string cmd = std::string(p.cmd) + " " + val;
        const int rc = mnp_ctl_command(mnp_ctl_default(), cmd.c_str());
        return rc == 0 ? "OK" : (rc == -3 ? "ERR full" : "ERR arg");
    }
    // 内核状态快照字段只允许宿主本地写入；外部 IPC 客户端写这些键会伪造
    // 无 provider 回退时的 pos/dur/volume 等状态。自定义键仍按原协议开放。
    if (jishi::control::isReservedStateKey(key.c_str())) {
        return "ERR reserved_state";
    }
    return mnp_ctl_set_state(mnp_ctl_default(), key.c_str(), val.c_str()) == 0
               ? "OK" : "ERR set";
}

namespace {

// mpv 风格属性名 → 现有 state 键与 JSON 值类型映射。
enum class IpcPropKind { Number, Bool, RawJson, String };
struct IpcPropMap {
    const char* mpv;
    const char* state;
    IpcPropKind kind;
};
const IpcPropMap kIpcProps[] = {
    {"time-pos", "pos", IpcPropKind::Number},
    {"pos", "pos", IpcPropKind::Number},
    {"duration", "dur", IpcPropKind::Number},
    {"dur", "dur", IpcPropKind::Number},
    {"volume", "volume", IpcPropKind::Number},
    {"speed", "speed", IpcPropKind::Number},
    {"audio-delay", "audio_delay", IpcPropKind::Number},
    {"audio_delay", "audio_delay", IpcPropKind::Number},
    {"sub-delay", "sub_delay", IpcPropKind::Number},
    {"sub_delay", "sub_delay", IpcPropKind::Number},
    {"width", "width", IpcPropKind::Number},
    {"height", "height", IpcPropKind::Number},
    {"pause", "paused", IpcPropKind::Bool},
    {"paused", "paused", IpcPropKind::Bool},
    {"eof", "eof", IpcPropKind::Bool},
    {"audio-device", "audio_device", IpcPropKind::String},
    {"audio_device", "audio_device", IpcPropKind::String},
    {"track-list", "track_list", IpcPropKind::RawJson},
    {"track_list", "track_list", IpcPropKind::RawJson},
    {"playlist", "playlist", IpcPropKind::RawJson},
    {"chapters", "chapters", IpcPropKind::RawJson},
    {"meta", "meta", IpcPropKind::RawJson},
    {"streams", "streams", IpcPropKind::RawJson},
};

const IpcPropMap* findIpcProp(const std::string& name) {
    for (const auto& p : kIpcProps) {
        if (name == p.mpv) return &p;
    }
    return nullptr;
}

using ipcjson::Value;

Value jsonString(const std::string& s) {
    Value v;
    v.type = Value::Type::String;
    v.str = s;
    return v;
}
Value jsonNumber(double n) {
    Value v;
    v.type = Value::Type::Number;
    v.num = n;
    return v;
}
Value jsonBool(bool b) {
    Value v;
    v.type = Value::Type::Bool;
    v.b = b;
    return v;
}

// 把 state 原始值按属性类型转为 JSON 值；无法解析的数值/JSON 视作不可用。
bool typedStateValue(const std::string& state_key, const std::string& raw,
                     IpcPropKind kind, Value* out) {
    if (raw.empty()) return false;
    switch (kind) {
        case IpcPropKind::Number: {
            char* end = nullptr;
            const double d = std::strtod(raw.c_str(), &end);
            if (end == raw.c_str() || *end != '\0' || !std::isfinite(d)) return false;
            *out = jsonNumber(d);
            return true;
        }
        case IpcPropKind::Bool:
            *out = jsonBool(raw == "1" || raw == "true");
            return true;
        case IpcPropKind::RawJson:
            if (ipcjson::parse(raw, out)) return true;
            *out = jsonString(raw);
            return true;
        case IpcPropKind::String:
            *out = jsonString(raw);
            return true;
    }
    return false;
}

// mpv 命令数组参数 → CommandBus 文本命令；仅允许解析层认可的命令。
// 字符串参数若含空白，只允许出现在原文参数类命令中（避免任意命令注入）。
bool jsonCommandToText(const std::vector<Value>& args, std::string* out) {
    if (args.empty() || !args[0].isString()) return false;
    const std::string name = args[0].str;
    const size_t sp = name.find(' ');
    if (sp != std::string::npos) return false;
    const bool raw_arg_cmd =
        name == "osd" || name == "audio_device" || name == "loadfile" ||
        name == "playlist_add" || name == "playlist_load" ||
        name == "playlist_insert" || name == "playlist_save" ||
        name == "sub_font" || name == "sub_color" ||
        name == "sub_scale" || name == "sub_outline";
    std::string text = name;
    for (size_t i = 1; i < args.size(); ++i) {
        std::string tok;
        switch (args[i].type) {
            case Value::Type::String: tok = args[i].str; break;
            case Value::Type::Number: tok = ipcjson::numberToString(args[i].num); break;
            case Value::Type::Bool:   tok = args[i].b ? "true" : "false"; break;
            default: return false;
        }
        if (tok.empty() || tok.find_first_of("\r\n\t") != std::string::npos) return false;
        const bool has_space = tok.find(' ') != std::string::npos;
        if (has_space && !raw_arg_cmd) return false;
        text.push_back(' ');
        text += tok;
    }
    if (!jishi::control::CommandBus::parse(text).ok) return false;
    *out = text;
    return true;
}

std::string jsonReply(const Value& req, const char* error,
                      const Value* data = nullptr) {
    Value rep;
    rep.type = Value::Type::Object;
    if (data) rep.obj.emplace_back("data", *data);
    rep.obj.emplace_back("error", jsonString(error));
    if (const Value* rid = req.find("request_id")) {
        rep.obj.emplace_back("request_id", *rid);
    }
    return ipcjson::dump(rep);
}

// client-message 广播参数上限：防止单条消息放大成对全部连接的输出洪泛。
constexpr size_t kMaxClientMessageArgs = 32;
constexpr size_t kMaxClientMessageArgLen = 4096;
constexpr size_t kMaxClientMessageBytes = 8192;

std::string buildClientMessageLine(const std::vector<std::string>& args) {
    Value ev;
    ev.type = Value::Type::Object;
    ev.obj.emplace_back("event", jsonString("client-message"));
    Value arr;
    arr.type = Value::Type::Array;
    arr.arr.reserve(args.size());
    for (const auto& a : args) arr.arr.push_back(jsonString(a));
    ev.obj.emplace_back("args", std::move(arr));
    return ipcjson::dump(ev);
}

// 整数字段的 JSON 回复：不经 double 中转，避免 %.17g 对 15 位以上微秒数
// 输出多余小数位或丢精度。
std::string jsonReplyInt(const Value& req, long long value) {
    std::string out = "{\"data\":" + std::to_string(value) + ",\"error\":\"success\"";
    if (const Value* rid = req.find("request_id")) {
        out += ",\"request_id\":";
        out += ipcjson::dump(*rid);
    }
    out += "}";
    return out;
}

// request_log_messages 级别映射：mpv 字符串 → 仓库 Level 数字
// （-2=no 关闭；-3=非法）。
int parseLogRequestLevel(const std::string& name) {
    if (name == "no") return -2;
    if (name == "fatal" || name == "error") return static_cast<int>(jishi::log::Level::Error);
    if (name == "warn" || name == "warning") return static_cast<int>(jishi::log::Level::Warn);
    if (name == "info") return static_cast<int>(jishi::log::Level::Info);
    if (name == "v" || name == "verbose" || name == "debug" || name == "trace") {
        return static_cast<int>(jishi::log::Level::Debug);
    }
    return -3;
}

const char* logLevelWireName(int lv) {
    switch (lv) {
        case 0: return "error";
        case 1: return "warn";
        case 2: return "info";
        default: return "debug";
    }
}

// 日志行形如 "[Tag] text"（emitText 统一加前缀）；无前缀时 prefix 为空。
void splitLogLine(const std::string& line, std::string* prefix, std::string* text) {
    prefix->clear();
    *text = line;
    if (line.size() >= 4 && line[0] == '[') {
        const size_t close = line.find(']');
        if (close != std::string::npos && close > 1 && close + 1 < line.size() &&
            line[close + 1] == ' ') {
            *prefix = line.substr(1, close - 1);
            *text = line.substr(close + 2);
        }
    }
}

std::string buildLogEventLine(const jishi::log::Entry& e) {
    std::string prefix, text;
    splitLogLine(e.line, &prefix, &text);
    Value ev;
    ev.type = Value::Type::Object;
    ev.obj.emplace_back("event", jsonString("log-message"));
    ev.obj.emplace_back("prefix", jsonString(prefix));
    ev.obj.emplace_back("level", jsonString(logLevelWireName(static_cast<int>(e.level))));
    ev.obj.emplace_back("text", jsonString(text));
    ev.obj.emplace_back("terminal", jsonBool(false));
    return ipcjson::dump(ev);
}

unsigned long long latestLogSeq() {
    std::lock_guard<std::mutex> lk(jishi::log::mutexRef());
    const auto& ring = jishi::log::ringRef();
    return ring.empty() ? 0ULL : ring.back().seq;
}

}  // namespace

namespace {

long long ipcSteadyMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

}  // namespace

std::string IpcServer::handleObserve(int fd, const std::string& line, bool remove) {
    Client* cl = nullptr;
    for (auto& c : clients_) {
        if (c.fd == fd) {
            cl = &c;
            break;
        }
    }
    if (!cl) return "ERR client";

    std::istringstream iss(line);
    std::string cmd, key, extra;
    iss >> cmd;
    if (!(iss >> key)) {
        if (remove) {
            cl->observes.clear();   // unobserve 无参：清空本连接全部订阅
            return "OK";
        }
        return "ERR arg";
    }
    if (remove) {
        for (auto it = cl->observes.begin(); it != cl->observes.end(); ++it) {
            if (it->key == key) {
                cl->observes.erase(it);
                break;
            }
        }
        return "OK";
    }
    // 只接受当前可读的状态键（未知 key 拒绝，避免订阅永远推不出值的属性）
    if (queryStateValue(key, nullptr) <= 0) return "ERR unknown";

    int interval = 200;
    if (iss >> extra) {
        char* end = nullptr;
        errno = 0;
        const long v = std::strtol(extra.c_str(), &end, 10);
        if (errno != 0 || end == extra.c_str() || *end != '\0' ||
            v < 50 || v > 60000) {
            return "ERR arg";
        }
        interval = static_cast<int>(v);
    }
    for (auto& ob : cl->observes) {
        if (ob.key == key) {
            // 重订阅：更新周期并立即重推一次当前值
            ob.interval_ms = interval;
            ob.next_due_ms = ipcSteadyMs();
            ob.has_last = false;
            return "OK";
        }
    }
    if (cl->observes.size() >= 32) return "ERR full";  // 每连接订阅上限
    Observe ob;
    ob.key = key;
    ob.interval_ms = interval;
    ob.next_due_ms = ipcSteadyMs();
    cl->observes.push_back(std::move(ob));
    return "OK";
}

std::string IpcServer::handleJsonLine(int fd, const std::string& line) {
    Value req;
    if (!ipcjson::parse(line, &req) || req.type != Value::Type::Object) {
        return "{\"error\":\"invalid JSON\"}";
    }
    const Value* cmd = req.find("command");
    if (!cmd || !cmd->isArray() || cmd->arr.empty() || !cmd->arr[0].isString()) {
        return jsonReply(req, "invalid parameter");
    }
    const std::string name = cmd->arr[0].str;
    const size_t n = cmd->arr.size();

    if (name == "client_name") {
        std::string cname;
        for (const auto& c : clients_) {
            if (c.fd == fd) { cname = c.name; break; }
        }
        if (cname.empty()) return jsonReply(req, "invalid parameter");
        Value out = jsonString(cname);
        return jsonReply(req, "success", &out);
    }

    if (name == "get_time_us") {
        // 单调时钟微秒（任意 offset，用于客户端测时差/心跳），整数直出。
        const long long us = std::chrono::duration_cast<std::chrono::microseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
        return jsonReplyInt(req, us);
    }

    if (name == "get_version") {
        // 本实现不是 mpv：返回自身 JSON IPC 协议版本（1），避免被误当 mpv 版本号。
        return jsonReplyInt(req, 1);
    }

    if (name == "request_log_messages") {
        if (n != 2 || !cmd->arr[1].isString()) return jsonReply(req, "invalid parameter");
        const int lv = parseLogRequestLevel(cmd->arr[1].str);
        if (lv == -3) return jsonReply(req, "invalid parameter");
        Client* cl = nullptr;
        for (auto& c : clients_) {
            if (c.fd == fd) { cl = &c; break; }
        }
        if (!cl) return jsonReply(req, "invalid parameter");
        cl->log_level = (lv == -2) ? -1 : lv;
        cl->last_log_seq = latestLogSeq();  // 只推请求之后产生的新日志
        return jsonReply(req, "success");
    }

    if (name == "enable_event" || name == "disable_event") {
        if (n != 2 || !cmd->arr[1].isString()) return jsonReply(req, "invalid parameter");
        const std::string ev = cmd->arr[1].str;
        const bool on = (name == "enable_event");
        if (ev != "all" && ev != "property-change" && ev != "client-message" &&
            ev != "log-message") {
            return jsonReply(req, "invalid parameter");
        }
        Client* cl = nullptr;
        for (auto& c : clients_) {
            if (c.fd == fd) { cl = &c; break; }
        }
        if (!cl) return jsonReply(req, "invalid parameter");
        if (ev == "all" || ev == "property-change") {
            const bool was = cl->ev_property_change;
            cl->ev_property_change = on;
            if (on && !was) {
                // 重新启用：让已有订阅立即按当前值推一次
                for (auto& ob : cl->observes) {
                    if (ob.json_id > 0) {
                        ob.has_last = false;
                        ob.next_due_ms = ipcSteadyMs();
                    }
                }
            }
        }
        if (ev == "all" || ev == "client-message") cl->ev_client_message = on;
        if (ev == "all" || ev == "log-message") {
            cl->ev_log_message = on;
            if (on) cl->last_log_seq = latestLogSeq();
        }
        return jsonReply(req, "success");
    }

    // client-message 广播：script-message 发给所有 JSON 连接；
    // script-message-to <client_name> 定向；client-message 作为等价别名。
    if (name == "script-message" || name == "client-message" ||
        name == "script-message-to") {
        size_t first_arg = 1;
        std::string target;
        if (name == "script-message-to") {
            if (n < 2 || !cmd->arr[1].isString()) return jsonReply(req, "invalid parameter");
            target = cmd->arr[1].str;
            first_arg = 2;
        }
        std::vector<std::string> args;
        args.reserve(n > first_arg ? n - first_arg : 0);
        for (size_t i = first_arg; i < n; ++i) {
            const Value& a = cmd->arr[i];
            switch (a.type) {
                case Value::Type::String: args.push_back(a.str); break;
                case Value::Type::Number: args.push_back(ipcjson::numberToString(a.num)); break;
                case Value::Type::Bool:   args.push_back(a.b ? "true" : "false"); break;
                default: return jsonReply(req, "invalid parameter");
            }
        }
        const std::string err = queueClientMessage(target, args);
        if (!err.empty()) return jsonReply(req, "invalid parameter");
        return jsonReply(req, "success");
    }

    if (name == "get_property" || name == "get_property_string") {
        if (n != 2 || !cmd->arr[1].isString()) return jsonReply(req, "invalid parameter");
        const std::string prop = cmd->arr[1].str;
        if (prop == "diag") {
            const std::string raw = buildDiagReportLine();
            Value d;
            if (!ipcjson::parse(raw, &d)) return jsonReply(req, "property unavailable");
            const Value out = (name == "get_property_string") ? jsonString(raw) : d;
            return jsonReply(req, "success", &out);
        }
        const IpcPropMap* p = findIpcProp(prop);
        if (!p) return jsonReply(req, "property unavailable");
        std::string raw;
        if (queryStateValue(p->state, &raw) <= 0) return jsonReply(req, "property unavailable");
        Value v;
        if (name == "get_property_string") {
            v = jsonString(raw);
        } else if (!typedStateValue(p->state, raw, p->kind, &v)) {
            return jsonReply(req, "property unavailable");
        }
        return jsonReply(req, "success", &v);
    }

    if (name == "set_property" || name == "set_property_string") {
        if (n < 3 || !cmd->arr[1].isString()) return jsonReply(req, "invalid parameter");
        const std::string prop = cmd->arr[1].str;
        const Value& val = cmd->arr[2];
        if (prop == "pause" || prop == "paused") {
            bool pause = false;
            if (val.isBool()) pause = val.b;
            else if (val.isNumber() && (val.num == 0 || val.num == 1)) pause = (val.num != 0);
            else return jsonReply(req, "invalid parameter");
            const std::string text = pause ? "pause" : "play";
            const int rc = mnp_ctl_command(mnp_ctl_default(), text.c_str());
            return jsonReply(req, rc == 0 ? "success"
                                          : (rc == -3 ? "queue full" : "invalid parameter"));
        }
        const IpcPropMap* p = findIpcProp(prop);
        if (!p) return jsonReply(req, "property unavailable");
        std::string raw;
        switch (val.type) {
            case Value::Type::String: raw = val.str; break;
            case Value::Type::Number: raw = ipcjson::numberToString(val.num); break;
            case Value::Type::Bool:   raw = val.b ? "true" : "false"; break;
            default: return jsonReply(req, "invalid parameter");
        }
        std::string prop_key = prop;
        for (char& ch : prop_key) {
            if (ch == '_') ch = '-';
        }
        const std::string rep = handleSetProperty(prop_key, raw);
        if (rep == "OK") return jsonReply(req, "success");
        if (rep == "ERR reserved_state" || rep == "ERR unknown")
            return jsonReply(req, "property unavailable");
        return jsonReply(req, "invalid parameter");
    }

    if (name == "observe_property" || name == "observe_property_string" ||
        name == "unobserve_property") {
        Client* cl = nullptr;
        for (auto& c : clients_) {
            if (c.fd == fd) { cl = &c; break; }
        }
        if (!cl || n < 2 || !cmd->arr[1].isNumber()) return jsonReply(req, "invalid parameter");
        const double idv = cmd->arr[1].num;
        if (idv < 0 || idv > 1000000 || idv != std::floor(idv)) {
            return jsonReply(req, "invalid parameter");
        }
        const int id = static_cast<int>(idv);
        if (name == "unobserve_property") {
            for (auto it = cl->observes.begin(); it != cl->observes.end(); ++it) {
                if (it->json_id == id) { cl->observes.erase(it); break; }
            }
            return jsonReply(req, "success");
        }
        if (n != 3 || !cmd->arr[2].isString()) return jsonReply(req, "invalid parameter");
        const bool string_data = (name == "observe_property_string");
        const std::string prop = cmd->arr[2].str;
        const IpcPropMap* p = findIpcProp(prop);
        if (!p || queryStateValue(p->state, nullptr) <= 0) {
            return jsonReply(req, "property unavailable");
        }
        for (auto& ob : cl->observes) {
            if (ob.json_id == id) {
                ob.key = p->state;
                ob.json_name = prop;
                ob.interval_ms = 200;
                ob.next_due_ms = ipcSteadyMs();
                ob.has_last = false;
                ob.json_string_data = string_data;
                return jsonReply(req, "success");
            }
        }
        if (cl->observes.size() >= 32) return jsonReply(req, "queue full");
        Observe ob;
        ob.key = p->state;
        ob.json_id = id;
        ob.json_name = prop;
        ob.json_string_data = string_data;
        ob.interval_ms = 200;
        ob.next_due_ms = ipcSteadyMs();
        cl->observes.push_back(std::move(ob));
        return jsonReply(req, "success");
    }

    std::string text;
    if (!jsonCommandToText(cmd->arr, &text)) return jsonReply(req, "command not found");
    const int rc = mnp_ctl_command(mnp_ctl_default(), text.c_str());
    if (rc == 0) return jsonReply(req, "success");
    if (rc == -3) return jsonReply(req, "queue full");
    return jsonReply(req, "invalid parameter");
}

void IpcServer::pushObserves() {
    if (clients_.empty()) return;
    struct Out {
        int fd;
        std::string line;
    };
    std::vector<Out> outs;
    const long long now = ipcSteadyMs();
    for (auto& c : clients_) {
        if (c.observes.empty()) continue;
        // 慢客户端：输出缓冲积压过半时先不堆推送，等它消费后再推
        if (c.output.size() > kMaxPendingOutputBytes / 2) continue;
        for (auto& ob : c.observes) {
            if (now < ob.next_due_ms) continue;
            ob.next_due_ms = now + ob.interval_ms;
            std::string val;
            const int n = queryStateValue(ob.key, &val);
            if (n <= 0) val.clear();
            // 行协议单行约束：值内 CR/LF/NUL 替换为空格；查询缓冲写满视作超限，
            // 以合法错误对象替代半截 JSON（不静默截断）。
            for (char& ch : val) {
                if (ch == '\r' || ch == '\n' || ch == '\0') ch = ' ';
            }
            if (val.size() >= kIpcStateBuf - 1) {
                val = "{\"error\":\"state_too_large\"}";
            }
            if (ob.has_last && val == ob.last_value) continue;  // 值未变不推
            ob.last_value = val;
            ob.has_last = true;
            if (c.json_mode && ob.json_id > 0) {
                if (!c.ev_property_change) continue;  // 禁用期间不推（水位已更新）
                Value ev;
                ev.type = Value::Type::Object;
                ev.obj.emplace_back("event", jsonString("property-change"));
                ev.obj.emplace_back("id", jsonNumber(ob.json_id));
                ev.obj.emplace_back("name", jsonString(ob.json_name));
                const IpcPropMap* p = findIpcProp(ob.json_name);
                Value data;
                if (ob.json_string_data) {
                    data = jsonString(val);
                } else if (!p || !typedStateValue(ob.key, val, p->kind, &data)) {
                    data = jsonString(val);
                }
                ev.obj.emplace_back("data", data);
                outs.push_back({c.fd, ipcjson::dump(ev)});
            } else {
                outs.push_back({c.fd, "CHANGE " + ob.key + " " + val});
            }
        }
    }
    // 统一在迭代外入队/冲刷：queueReply 满缓冲时会 dropClient（erase），
    // 在遍历 clients_ 期间调用会踩失效迭代器。
    for (const auto& o : outs) {
        queueReply(o.fd, o.line);
        flushClient(o.fd);
    }
}

std::string IpcServer::queueClientMessage(const std::string& target,
                                          const std::vector<std::string>& args) {
    if (args.size() > kMaxClientMessageArgs) return "ERR arg";
    size_t total = 0;
    for (const auto& a : args) {
        if (a.size() > kMaxClientMessageArgLen) return "ERR arg";
        total += a.size();
        if (total > kMaxClientMessageBytes) return "ERR arg";
        for (unsigned char ch : a) {
            if (ch < 0x20 || ch == 0x7f) return "ERR arg";
        }
    }
    if (!target.empty()) {
        bool found = false;
        for (const auto& c : clients_) {
            if (c.name == target) {
                found = true;
                break;
            }
        }
        if (!found) return "ERR unknown-client";
    }
    pending_casts_.push_back({target, buildClientMessageLine(args)});
    return std::string();
}

void IpcServer::flushPendingCasts() {
    if (pending_casts_.empty()) return;
    // 先取出再发：queueReply 溢出可能 dropClient（erase clients_），
    // 不能在遍历 clients_ 期间修改它。
    std::vector<PendingCast> casts;
    casts.swap(pending_casts_);
    for (const auto& cast : casts) {
        std::vector<int> targets;
        for (const auto& c : clients_) {
            if (!c.json_mode) continue;  // 行协议连接没有事件通道
            if (!c.ev_client_message) continue;  // disable_event client-message
            if (!cast.target.empty() && c.name != cast.target) continue;
            if (c.output.size() > kMaxPendingOutputBytes / 2) continue;  // 慢客户端保护
            targets.push_back(c.fd);
        }
        for (int fd : targets) {
            queueReply(fd, cast.line);
            flushClient(fd);
        }
    }
}

void IpcServer::pushLogMessages() {
    bool any = false;
    unsigned long long min_last = ~0ULL;
    for (const auto& c : clients_) {
        if (!c.json_mode || c.log_level < 0 || !c.ev_log_message) continue;
        any = true;
        if (c.last_log_seq < min_last) min_last = c.last_log_seq;
    }
    if (!any) return;

    // 持日志锁取增量副本（ring 尾部 seq > min_last 的部分）；倒扫到水位即停，
    // 平时每 tick 只碰 0~1 条，不会全量复制 8192 条 ring。
    std::vector<jishi::log::Entry> tail;
    unsigned long long latest = 0;
    {
        std::lock_guard<std::mutex> lk(jishi::log::mutexRef());
        const auto& ring = jishi::log::ringRef();
        if (ring.empty()) return;
        latest = ring.back().seq;
        if (latest <= min_last) return;
        for (auto it = ring.rbegin(); it != ring.rend(); ++it) {
            if (it->seq <= min_last) break;
            tail.push_back(*it);
        }
        std::reverse(tail.begin(), tail.end());
    }

    struct Out {
        int fd;
        std::string line;
    };
    std::vector<Out> outs;
    constexpr size_t kMaxLogEventsPerTick = 64;
    for (auto& c : clients_) {
        if (!c.json_mode || c.log_level < 0 || !c.ev_log_message) continue;
        if (c.output.size() > kMaxPendingOutputBytes / 2) {
            c.last_log_seq = latest;  // 慢客户端丢日志，避免下轮无限重扫
            continue;
        }
        size_t sent = 0;
        for (const auto& e : tail) {
            if (e.seq <= c.last_log_seq) continue;
            if (static_cast<int>(e.level) > c.log_level) continue;
            if (sent >= kMaxLogEventsPerTick) break;  // 日志事件可丢，防单 tick 洪泛
            outs.push_back({c.fd, buildLogEventLine(e)});
            ++sent;
        }
        c.last_log_seq = latest;
    }
    for (const auto& o : outs) {
        queueReply(o.fd, o.line);
        flushClient(o.fd);
    }
}

void IpcServer::service(int fd) {
    char buf[1024];
    for (;;) {
#ifdef _WIN32
        int n = ::recv((SOCKET)fd, buf, sizeof(buf), 0);
#else
        ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
#endif
        if (n > 0) {
            auto client = std::find_if(clients_.begin(), clients_.end(),
                                       [fd](const Client& c) { return c.fd == fd; });
            if (client == clients_.end()) return;
            client->input.append(buf, (size_t)n);
            if (client->input.size() > kMaxLineBytes) {
                dropClient(fd);
                return;
            }
            size_t pos;
            while ((pos = client->input.find('\n')) != std::string::npos) {
                std::string line = client->input.substr(0, pos);
                client->input.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                // 首次发送 '{' 开头的行即锁定 JSON 模式；同一连接不混用两种协议。
                if (!client->json_mode && !line.empty() && line[0] == '{') {
                    client->json_mode = true;
                }
                // observe/unobserve 需要连接上下文（订阅表挂在 Client 上）
                std::string reply;
                if (client->json_mode) {
                    reply = handleJsonLine(fd, line);
                } else if (line.rfind("unobserve", 0) == 0 &&
                    (line.size() == 9 || line[9] == ' ' || line[9] == '\t')) {
                    reply = handleObserve(fd, line, true);
                } else if (line.rfind("observe", 0) == 0 &&
                           (line.size() == 7 || line[7] == ' ' || line[7] == '\t')) {
                    reply = handleObserve(fd, line, false);
                } else {
                    reply = handleLine(line);
                }
                queueReply(fd, reply);
                // 回复先入队再冲刷 client-message 广播，保证发送者先收到
                // 命令回执、再收到事件（同一 output FIFO）。
                flushPendingCasts();
                if (std::none_of(clients_.begin(), clients_.end(),
                                 [fd](const Client& c) { return c.fd == fd; })) {
                    return;
                }
            }
            continue;
        }
        if (n == 0) {
            dropClient(fd);
            return;
        }
#ifdef _WIN32
        if (WSAGetLastError() == WSAEWOULDBLOCK) break;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
#endif
        dropClient(fd);
        return;
    }
    flushClient(fd);
}

void IpcServer::tick() {
    acceptNew();
    if (clients_.empty() || listen_fd_ < 0) return;

#ifndef _WIN32
    std::vector<pollfd> pfds;
    pfds.reserve(clients_.size());
    for (const auto& client : clients_) {
        pollfd p{};
        p.fd = client.fd;
        p.events = POLLIN | (client.output.empty() ? 0 : POLLOUT);
        pfds.push_back(p);
    }
    // poll<=0（无 socket 活动或 EINTR）只跳过收发，不能早退：
    // 订阅客户端处于只收不发的空闲态时，observe 仍须按周期推送 CHANGE。
    if (::poll(pfds.data(), pfds.size(), 0) > 0) {
        for (size_t i = 0; i < pfds.size(); i++) {
            if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
                service(pfds[i].fd);
            } else if (pfds[i].revents & POLLOUT) {
                flushClient(pfds[i].fd);
            }
        }
    }
#else
    std::vector<int> snapshot;
    snapshot.reserve(clients_.size());
    for (const auto& client : clients_) snapshot.push_back(client.fd);
    for (int fd : snapshot) {
        service(fd);
        flushClient(fd);
    }
#endif
    pushObserves();
    pushLogMessages();
}

}  // namespace control
}  // namespace jishi
