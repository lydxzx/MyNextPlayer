// 跨进程控制通道实现（非阻塞，主线程 tick 驱动）
#include "mnp_ipc.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>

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
                return false;   // 普通文件/目录绝不删除
            }
            // 已有 socket：能连上说明有活跃服务，拒绝抢占；连不上才按 stale 清理。
            int probe = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (probe < 0) return false;   // 无法探测活跃服务时不冒险 unlink
            {
                sockaddr_un probe_addr{};
                probe_addr.sun_family = AF_UNIX;
                std::memcpy(probe_addr.sun_path, unix_path.c_str(), unix_path.size() + 1);
                const int prc = ::connect(probe, (sockaddr*)&probe_addr, sizeof(probe_addr));
                ::close(probe);
                if (prc == 0) {
                    MNP_LOGW_ERR("IPC", "listen.rejected socket=unix reason=already_active");
                    return false;
                }
            }
            ::unlink(unix_path.c_str());
        } else if (errno != ENOENT) {
            return false;
        }
        std::memcpy(addr.sun_path, unix_path.c_str(), unix_path.size() + 1);
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return false;
        // 权限时序：bind 出的 socket 权限取自进程 umask，umask 偏松时
        // listen 到 chmod 之间存在同机其他用户可连接的窗口——先收紧 umask
        // 再 bind，chmod 0600 只作兜底不是唯一防线；旧值 bind/listen 结束后
        // 立即恢复，不影响进程后续创建的其他文件。
        const mode_t old_umask = ::umask(0077);
        const bool bind_ok = ::bind(fd, (sockaddr*)&addr, sizeof(addr)) == 0;
        const bool bound = bind_ok && ::listen(fd, 8) == 0;
        ::umask(old_umask);
        if (!bound) {
            closeFd(fd);
            // 只清理本次 bind 成功产生的路径；bind 失败（如并发抢占）绝不删别人文件
            if (bind_ok) ::unlink(unix_path.c_str());
            return false;
        }
        // 仅属主可连接：Unix socket 的访问控制就看文件权限，而目录可能是 /tmp
        // 这类共享位置。TCP 分支仍只绑 127.0.0.1，按"同用户本机进程"信任模型
        // 使用，不引入会破坏既有客户端的 token 握手。
        ::chmod(unix_path.c_str(), 0600);
        setNonBlock(fd);
        listen_fd_ = fd;
        unix_path_ = unix_path;   // 只在成功 bind+listen 后记录，stop 只删自己绑的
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
    if (!unix_path_.empty()) {
        ::unlink(unix_path_.c_str());
        unix_path_.clear();   // 幂等：析构二次 stop 不再对可能被新进程绑定的路径 unlink
    }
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

std::string IpcServer::handleLine(const std::string& line) {
    if (line.empty()) return "ERR empty";
    if (line.rfind("state ", 0) == 0) {
        std::string key = line.substr(6);
        char buf[256];
        int n = mnp_ctl_get_state(mnp_ctl_default(), key.c_str(), buf, sizeof(buf));
        // 提供者路径可能不写结尾 0：按返回长度构造，不靠 NUL 结束符读
        return n > 0 ? std::string(buf, static_cast<size_t>(n)) : "ERR unknown";
    }
    if (line.rfind("set ", 0) == 0) {
        size_t sp = line.find(' ', 4);
        if (sp == std::string::npos) return "ERR arg";
        std::string key = line.substr(4, sp - 4);
        std::string val = line.substr(sp + 1);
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
