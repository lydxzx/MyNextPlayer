// 跨进程控制通道实现（非阻塞，主线程 tick 驱动）
#include "mnp_ipc.h"
#include "control/mnp_control_internal.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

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
        clients_.push_back({c, {}, {}});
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

// 脱敏诊断报告（IPC `diag`）：只拼白名单字段，不含任何路径/URL/媒体名。
std::string buildDiagReportLine() {
    DiagReport r;
    r.version = diagAppVersion();
    r.build = diagBuildHead();
#if defined(_WIN32)
    r.platform = "windows";
#elif defined(__linux__)
    r.platform = "linux";
#else
    r.platform = "other";
#endif
    r.rss_mb = diagProcessRssMb();
    r.renders = diagParseInt(diagQueryState("renders"), -1);
    r.drops = diagParseInt(diagQueryState("drops"), -1);
    r.fps = diagParseDouble(diagQueryState("fps"), -1.0);
    r.queue = static_cast<int>(diagParseInt(diagQueryState("queue"), -1));
    r.sync_diff_ms = diagParseDouble(diagQueryState("sync_diff_ms"), -1.0);
    r.decode_ms = diagParseDouble(diagQueryState("decode_ms"), -1.0);
    r.render_ms = diagParseDouble(diagQueryState("render_ms"), -1.0);
    r.gpu_pass_ms = diagParseDouble(diagQueryState("gpu_pass_ms"), -1.0);
    r.decode_backend = diagQueryState("decode_backend");
    r.render_backend = diagQueryState("render_backend");
    r.width = static_cast<int>(diagParseInt(diagQueryState("width"), 0));
    r.height = static_cast<int>(diagParseInt(diagQueryState("height"), 0));
    r.paused = diagQueryState("paused") == "1" ? 1 : 0;
    r.eof = diagQueryState("eof") == "1" ? 1 : 0;
    return diagReportJson(r);
}

}  // namespace

std::string IpcServer::handleLine(const std::string& line) {
    if (line.empty()) return "ERR empty";
    if (line == "diag") {
        return buildDiagReportLine();
    }
    if (line.rfind("state ", 0) == 0) {
        std::string key = line.substr(6);
        char buf[1024];
        int n = mnp_ctl_get_state(mnp_ctl_default(), key.c_str(), buf, sizeof(buf));
        // 提供者路径可能不写结尾 0：按返回长度构造，不靠 NUL 结束符读
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "ERR unknown";
    }
    if (line.rfind("set ", 0) == 0) {
        size_t sp = line.find(' ', 4);
        if (sp == std::string::npos) return "ERR arg";
        std::string key = line.substr(4, sp - 4);
        std::string val = line.substr(sp + 1);
        // 内核状态快照字段只允许宿主本地写入；外部 IPC 客户端写这些键会伪造
        // 无 provider 回退时的 pos/dur/volume 等状态。自定义键仍按原协议开放。
        if (jishi::control::isReservedStateKey(key.c_str())) {
            return "ERR reserved_state";
        }
        return mnp_ctl_set_state(mnp_ctl_default(), key.c_str(), val.c_str()) == 0
                   ? "OK" : "ERR set";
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
                queueReply(fd, handleLine(line));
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
    if (::poll(pfds.data(), pfds.size(), 0) <= 0) return;
    for (size_t i = 0; i < pfds.size(); i++) {
        if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
            service(pfds[i].fd);
        } else if (pfds[i].revents & POLLOUT) {
            flushClient(pfds[i].fd);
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
}

}  // namespace control
}  // namespace jishi
