// 【任务C 续】跨进程控制通道实现（非阻塞，主线程 tick 驱动）
#include "mnp_ipc.h"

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

namespace jishi {
namespace control {

namespace {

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

void sendAll(int fd, const std::string& s) {
    std::string out = s;
    if (out.empty() || out.back() != '\n') out.push_back('\n');
    size_t off = 0;
    while (off < out.size()) {
#ifdef _WIN32
        int n = ::send((SOCKET)fd, out.data() + off, (int)(out.size() - off), 0);
#else
        ssize_t n = ::send(fd, out.data() + off, out.size() - off, MSG_NOSIGNAL);
#endif
        if (n <= 0) break;
        off += (size_t)n;
    }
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
        ::unlink(unix_path.c_str());
        int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) return false;
        sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", unix_path.c_str());
        if (::bind(fd, (sockaddr*)&addr, sizeof(addr)) != 0 ||
            ::listen(fd, 8) != 0) {
            closeFd(fd);
            return false;
        }
        setNonBlock(fd);
        listen_fd_ = fd;
        unix_path_ = unix_path;
        std::printf("[IPC] listening on unix:%s\n", unix_path.c_str());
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
    std::printf("[IPC] listening on 127.0.0.1:%u\n", (unsigned)port);
    return true;
}

void IpcServer::stop() {
    for (int c : clients_) closeFd(c);
    clients_.clear();
    inbuf_.clear();
    if (listen_fd_ >= 0) {
        closeFd(listen_fd_);
        listen_fd_ = -1;
    }
#ifndef _WIN32
    if (!unix_path_.empty()) ::unlink(unix_path_.c_str());
#endif
}

void IpcServer::acceptNew() {
    if (listen_fd_ < 0) return;
    for (int i = 0; i < 8; i++) {  // 每轮最多接 8 个，防饿死主循环
        int c = (int)::accept(listen_fd_, nullptr, nullptr);
        if (c < 0) break;
        setNonBlock(c);
        clients_.push_back(c);
        inbuf_.emplace_back();
    }
}

std::string IpcServer::handleLine(const std::string& line) {
    if (line.empty()) return "ERR empty";
    if (line.rfind("state ", 0) == 0) {
        std::string key = line.substr(6);
        char buf[256];
        int n = mnp_ctl_get_state(mnp_ctl_default(), key.c_str(), buf, sizeof(buf));
        return n > 0 ? std::string(buf) : "ERR unknown";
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
            size_t idx = (size_t)fd;  // 占位：真实下标由调用方传入见下方修正
            (void)idx;
            // 由 tick() 传入下标不便，这里退化为按 fd 查找
            for (size_t i = 0; i < clients_.size(); i++) {
                if (clients_[i] == fd) {
                    inbuf_[i].append(buf, (size_t)n);
                    size_t pos;
                    while ((pos = inbuf_[i].find('\n')) != std::string::npos) {
                        std::string line = inbuf_[i].substr(0, pos);
                        inbuf_[i].erase(0, pos + 1);
                        if (!line.empty() && line.back() == '\r') line.pop_back();
                        sendAll(fd, handleLine(line));
                    }
                    break;
                }
            }
            continue;
        }
        if (n == 0) {
            // 对端关闭
            for (size_t i = 0; i < clients_.size(); i++) {
                if (clients_[i] == fd) {
                    clients_.erase(clients_.begin() + i);
                    inbuf_.erase(inbuf_.begin() + i);
                    break;
                }
            }
            closeFd(fd);
            return;
        }
#ifdef _WIN32
        if (WSAGetLastError() == WSAEWOULDBLOCK) return;
#else
        if (errno == EAGAIN || errno == EWOULDBLOCK) return;
#endif
        return;
    }
}

void IpcServer::tick() {
    acceptNew();
    if (clients_.empty() || listen_fd_ < 0) return;

#ifndef _WIN32
    std::vector<pollfd> pfds;
    pfds.reserve(clients_.size());
    for (int c : clients_) {
        pollfd p{};
        p.fd = c;
        p.events = POLLIN;
        pfds.push_back(p);
    }
    if (::poll(pfds.data(), pfds.size(), 0) <= 0) return;
    for (size_t i = 0; i < pfds.size(); i++) {
        if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
            service(pfds[i].fd);
        }
    }
#else
    for (int c : clients_) service(c);
#endif
}

}  // namespace control
}  // namespace jishi
