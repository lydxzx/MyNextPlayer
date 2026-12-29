// 【媒体层】独立进程：把 MnpMediaList 通过 127.0.0.1 行协议暴露给任意语言前端。
// 媒体层不依赖内核/FFmpeg/GL；宿主（Qt/C#/脚本）只发文本命令，拿回列表状态。
#include "media/mnp_media.h"
#include "media/port_parse.h"
#include "media/accept_backoff.h"
#include "core/config/mnp_env.h"
#include "util/log.h"

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <chrono>
#include <string>
#include <vector>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
using SockLen = int;
#define MNP_INVALID_SOCKET INVALID_SOCKET
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
using SockLen = socklen_t;
#define MNP_INVALID_SOCKET (-1)
#endif

namespace {

constexpr int kLineMax = 65536;

void closeSocket(int fd) {
#ifdef _WIN32
    closesocket((SOCKET)fd);
#else
    ::close(fd);
#endif
}

// 毫秒级睡眠：Windows Sleep；POSIX usleep（微秒）。只用于 accept 失败退避，
// 不引入线程/并发。
void sleepMs(int ms) {
#ifdef _WIN32
    Sleep(ms);
#else
    usleep(static_cast<useconds_t>(ms) * 1000u);
#endif
}

bool wouldBlockIo() {
#ifdef _WIN32
    return WSAGetLastError() == WSAEWOULDBLOCK;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK;
#endif
}

bool setNonBlocking(int fd) {
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket((SOCKET)fd, FIONBIO, &mode) == 0;
#else
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    return fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0;
#endif
}

// 在非阻塞 socket 上完整发完 text：遇到 EAGAIN 等 select 可写再发，
// 单次发送最长等待 5s（防止卡死读取的慢客户端拖死整个多客户端循环）。
bool sendAll(int fd, const std::string& text) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    size_t off = 0;
    while (off < text.size()) {
#ifdef _WIN32
        int n = ::send((SOCKET)fd, text.data() + off, (int)(text.size() - off), 0);
#else
        ssize_t n = ::send(fd, text.data() + off, text.size() - off, MSG_NOSIGNAL);
#endif
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && wouldBlockIo()) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline) return false;
            const long long remain_ms =
                std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
            timeval tv{};
            tv.tv_sec = static_cast<long>(remain_ms / 1000);
            tv.tv_usec = static_cast<long>((remain_ms % 1000) * 1000);
            fd_set wfds;
            FD_ZERO(&wfds);
            FD_SET(fd, &wfds);
#ifdef _WIN32
            int sel = ::select(0, nullptr, &wfds, nullptr, &tv);
#else
            int sel = ::select(fd + 1, nullptr, &wfds, nullptr, &tv);
#endif
            if (sel <= 0) return false;
            continue;
        }
        return false;
    }
    return true;
}

void reply(int fd, const std::string& line) {
    sendAll(fd, line + "\n");
}

bool parseInt(const std::string& s, long* out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    // 用 64 位中间量解析：既覆盖 LP64（Linux long=64）下 long→int 强转截断，
    // 也让 LLP64（Windows long=32）上的超界用例走同一条范围校验路径。
    long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || !end || *end != '\0') return false;
    // 所有命令参数随后都按 int 传给 mnp_media_*；在解析层统一拒绝超出 int
    // 范围的值，避免 64 位值强转截断（如 4294967296 -> 0）绕过索引校验。
    if (v < INT_MIN || v > INT_MAX) return false;
    *out = static_cast<long>(v);
    return true;
}

bool parseDouble(const std::string& s, double* out) {
    if (s.empty()) return false;
    errno = 0;
    char* end = nullptr;
    double v = std::strtod(s.c_str(), &end);
    if (errno != 0 || !end || *end != '\0') return false;
    *out = v;
    return true;
}

std::string restAfterSpace(const std::string& line, size_t pos) {
    size_t i = pos;
    while (i < line.size() && line[i] == ' ') ++i;
    return line.substr(i);
}

std::string escapeField(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '\t': out += "\\t"; break;
            case '\r': out += "\\r"; break;
            case '\n': out += "\\n"; break;
            default: out += c; break;
        }
    }
    return out;
}

struct Session {
    MnpMediaList* list = nullptr;
    std::string state_path;
    bool dirty = false;   // 仅在真正变更后落盘；只读请求/断连不重写状态文件
};

void persist(Session& s) {
    if (s.state_path.empty() || !s.dirty) return;
    int rc = mnp_media_save(s.list, s.state_path.c_str());
    if (rc != MNP_MEDIA_OK) {
        MNP_LOGE_ERR("Media", "state.save_failed rc=%d path=%s", rc,
                     s.state_path.c_str());
        return;
    }
    s.dirty = false;
}

// 返回 false 表示客户端请求退出服务。
bool handleLine(Session& s, int fd, const std::string& raw) {
    std::string line = raw;
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
    if (line.empty()) return true;

    const size_t sp = line.find(' ');
    const std::string cmd = line.substr(0, sp);
    const std::string arg = (sp == std::string::npos) ? std::string() : line.substr(sp + 1);

    auto intArg = [&](long* v) {
        return parseInt(arg, v) ? true : (reply(fd, "ERR -1 invalid index"), false);
    };

    if (cmd == "PING") {
        reply(fd, "OK PONG");
    } else if (cmd == "VERSION") {
        reply(fd, "OK " + std::to_string(mnp_media_version()));
    } else if (cmd == "ADD") {
        if (arg.empty()) { reply(fd, "ERR -1 empty url"); return true; }
        int idx = mnp_media_add(s.list, arg.c_str());
        if (idx < 0) { reply(fd, "ERR " + std::to_string(idx) + " add failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK " + std::to_string(idx));
    } else if (cmd == "ADD_TITLED") {
        const size_t tab = arg.find('\t');
        if (tab == std::string::npos || tab + 1 >= arg.size()) {
            reply(fd, "ERR -1 usage: ADD_TITLED <title>\\t<url>");
            return true;
        }
        const std::string title = arg.substr(0, tab);
        const std::string url = arg.substr(tab + 1);
        int idx = mnp_media_add_titled(s.list, url.c_str(), title.c_str());
        if (idx < 0) { reply(fd, "ERR " + std::to_string(idx) + " add failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK " + std::to_string(idx));
    } else if (cmd == "INSERT") {
        const size_t sep = arg.find(' ');
        long idx = 0;
        if (sep == std::string::npos || !parseInt(arg.substr(0, sep), &idx)) {
            reply(fd, "ERR -1 usage: INSERT <index> <url>");
            return true;
        }
        std::string url = restAfterSpace(arg, sep);
        if (url.empty()) { reply(fd, "ERR -1 empty url"); return true; }
        int rc = mnp_media_insert(s.list, (int)idx, url.c_str());
        if (rc < 0) { reply(fd, "ERR " + std::to_string(rc) + " insert failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK " + std::to_string(rc));
    } else if (cmd == "REMOVE") {
        long idx = 0; if (!intArg(&idx)) return true;
        int rc = mnp_media_remove(s.list, (int)idx);
        if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " remove failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK");
    } else if (cmd == "CLEAR") {
        int rc = mnp_media_clear(s.list);
        if (rc == MNP_MEDIA_OK) s.dirty = true;
        persist(s);
        reply(fd, rc == MNP_MEDIA_OK ? "OK" : "ERR " + std::to_string(rc) + " clear failed");
    } else if (cmd == "COUNT") {
        reply(fd, "OK " + std::to_string(mnp_media_count(s.list)));
    } else if (cmd == "SNAPSHOT") {
        char head[128];
        std::snprintf(head, sizeof(head), "OK SNAP %d %d %d %.6f",
                      mnp_media_count(s.list), mnp_media_current(s.list),
                      mnp_media_get_repeat(s.list), mnp_media_position(s.list));
        reply(fd, head);
        const int count = mnp_media_count(s.list);
        // 缓冲堆上复用：不再在栈上开两个 64KiB 数组；条目循环内复用同一对缓冲。
        std::vector<char> url_buf(kLineMax);
        std::vector<char> title_buf(kLineMax);
        for (int i = 0; i < count; ++i) {
            int nu = mnp_media_get(s.list, i, url_buf.data(), url_buf.size());
            int nt = mnp_media_get_title(s.list, i, title_buf.data(), title_buf.size());
            if (nu < 0 || nt < 0) {
                reply(fd, "ERR " + std::to_string(nu < 0 ? nu : nt) + " item " +
                           std::to_string(i));
                continue;
            }
            // copy_out 按 cap-1 截断；缓冲写满（n == cap-1）即标注 truncated=1，
            // 不静默吞掉截断。
            const bool url_trunc = nu == static_cast<int>(url_buf.size()) - 1;
            const bool title_trunc = nt == static_cast<int>(title_buf.size()) - 1;
            std::string line = "ITEM " + std::to_string(i) + "\t" +
                               escapeField(url_buf.data()) + "\t" +
                               escapeField(title_buf.data());
            if (url_trunc || title_trunc) line += "\ttruncated=1";
            reply(fd, line);
        }
        reply(fd, "END");
    } else if (cmd == "TITLE") {
        long idx = 0; if (!intArg(&idx)) return true;
        char buf[kLineMax] = {0};
        int n = mnp_media_get_title(s.list, (int)idx, buf, sizeof(buf));
        if (n < 0) reply(fd, "ERR " + std::to_string(n) + " title failed");
        else reply(fd, std::string("OK ") + buf);
    } else if (cmd == "GET") {
        long idx = 0; if (!intArg(&idx)) return true;
        char buf[kLineMax] = {0};
        int n = mnp_media_get(s.list, (int)idx, buf, sizeof(buf));
        if (n < 0) reply(fd, "ERR " + std::to_string(n) + " get failed");
        else reply(fd, std::string("OK ") + buf);
    } else if (cmd == "CURRENT") {
        reply(fd, "OK " + std::to_string(mnp_media_current(s.list)));
    } else if (cmd == "SET_CURRENT") {
        long idx = 0; if (!intArg(&idx)) return true;
        int rc = mnp_media_set_current(s.list, (int)idx);
        if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " set_current failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK");
    } else if (cmd == "NEXT" || cmd == "PREV") {
        int idx = (cmd == "NEXT") ? mnp_media_next(s.list) : mnp_media_prev(s.list);
        if (idx >= 0) { s.dirty = true; persist(s); }
        reply(fd, "OK " + std::to_string(idx));
    } else if (cmd == "MOVE") {
        const size_t sep = arg.find(' ');
        long from = 0, to = 0;
        if (sep == std::string::npos || !parseInt(arg.substr(0, sep), &from) ||
            !parseInt(restAfterSpace(arg, sep), &to)) {
            reply(fd, "ERR -1 usage: MOVE <from> <to>");
            return true;
        }
        int rc = mnp_media_move(s.list, (int)from, (int)to);
        if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " move failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK");
    } else if (cmd == "SORT") {
        int rc = mnp_media_sort(s.list);
        if (rc == MNP_MEDIA_OK) { s.dirty = true; persist(s); }
        reply(fd, rc == MNP_MEDIA_OK ? "OK" : "ERR " + std::to_string(rc) + " sort failed");
    } else if (cmd == "SHUFFLE") {
        long seed = (long)std::time(nullptr);
        if (!arg.empty() && !parseInt(arg, &seed)) {
            reply(fd, "ERR -1 invalid seed");
            return true;
        }
        int rc = mnp_media_shuffle(s.list, (unsigned int)seed);
        if (rc == MNP_MEDIA_OK) { s.dirty = true; persist(s); }
        reply(fd, rc == MNP_MEDIA_OK ? "OK" : "ERR " + std::to_string(rc) + " shuffle failed");
    } else if (cmd == "REPEAT") {
        if (arg.empty()) {
            reply(fd, "OK " + std::to_string(mnp_media_get_repeat(s.list)));
            return true;
        }
        long mode = 0;
        if (!parseInt(arg, &mode)) { reply(fd, "ERR -1 usage: REPEAT <0|1|2>"); return true; }
        int rc = mnp_media_set_repeat(s.list, (int)mode);
        if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " repeat failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK");
    } else if (cmd == "POSITION") {
        if (arg.empty()) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "%.6f", mnp_media_position(s.list));
            reply(fd, std::string("OK ") + buf);
        } else {
            double sec = 0.0;
            if (!parseDouble(arg, &sec)) { reply(fd, "ERR -1 invalid position"); return true; }
            int rc = mnp_media_set_position(s.list, sec);
            if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " position failed"); return true; }
            s.dirty = true;
            persist(s);
            reply(fd, "OK");
        }
    } else if (cmd == "SAVE") {
        const std::string path = arg.empty() ? s.state_path : arg;
        if (path.empty()) { reply(fd, "ERR -1 no path"); return true; }
        int rc = mnp_media_save(s.list, path.c_str());
        reply(fd, rc == MNP_MEDIA_OK ? "OK" : "ERR " + std::to_string(rc) + " save failed");
    } else if (cmd == "LOAD") {
        if (arg.empty()) { reply(fd, "ERR -1 no path"); return true; }
        int rc = mnp_media_load(s.list, arg.c_str());
        if (rc != MNP_MEDIA_OK) { reply(fd, "ERR " + std::to_string(rc) + " load failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK " + std::to_string(mnp_media_count(s.list)));
    } else if (cmd == "LOAD_M3U") {
        if (arg.empty()) { reply(fd, "ERR -1 no path"); return true; }
        int rc = mnp_media_load_m3u(s.list, arg.c_str());
        if (rc < 0) { reply(fd, "ERR " + std::to_string(rc) + " load_m3u failed"); return true; }
        s.dirty = true;
        persist(s);
        reply(fd, "OK " + std::to_string(rc));
    } else if (cmd == "QUIT") {
        reply(fd, "OK BYE");
        return false;
    } else if (cmd == "HELP") {
        reply(fd, "OK PING VERSION ADD ADD_TITLED INSERT REMOVE CLEAR COUNT SNAPSHOT GET TITLE CURRENT "
                  "SET_CURRENT NEXT PREV MOVE SORT SHUFFLE REPEAT POSITION SAVE LOAD "
                  "LOAD_M3U QUIT");
    } else {
        reply(fd, "ERR -1 unknown command");
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        MNP_LOGE_ERR("Media", "wsastartup.failed");
        return 1;
    }
    // 早返路径（usage/list 创建失败/socket/bind/listen 失败）也要配对 WSACleanup：
    // RAII 析构覆盖所有出口，避免逐个 return 漏写清理。
    struct WsaGuard { ~WsaGuard() { WSACleanup(); } } wsa_guard;
#endif

    int port = 0;
    const char* env_port = mnp_env("MNP_MEDIA_PORT");
    if (env_port && *env_port) {
        if (!mnp_media::parsePort(env_port, port)) {
            MNP_LOGE_ERR("Media", "invalid MNP_MEDIA_PORT=%s", env_port);
            return 2;
        }
    }
    std::string state_path;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--port" && i + 1 < argc) {
            int parsed_port = 0;
            if (!mnp_media::parsePort(argv[++i], parsed_port)) {
                MNP_LOGE_ERR("Media", "invalid --port %s", argv[i]);
                return 2;
            }
            port = parsed_port;
        } else if (a == "--state" && i + 1 < argc) {
            state_path = argv[++i];
        } else {
            MNP_LOGE_ERR("Media", "usage argv0=%s args=--port N,--state FILE env=MNP_MEDIA_PORT",
                         argv[0]);
            return 2;
        }
    }

    MnpMediaList* list = mnp_media_create();
    if (!list) {
        MNP_LOGE_ERR("Media", "list.create_failed");
        return 1;
    }

    Session session;
    session.list = list;
    session.state_path = state_path;
    if (!state_path.empty()) {
        int rc = mnp_media_load(list, state_path.c_str());
        MNP_LOGI_OUT("Media", "state.load rc=%d count=%d path=%s", rc,
                     mnp_media_count(list), state_path.c_str());
    }

    int server = (int)socket(AF_INET, SOCK_STREAM, 0);
    if (server == (int)MNP_INVALID_SOCKET) {
        MNP_LOGE_ERR("Media", "socket.create_failed");
        mnp_media_destroy(list);
        return 1;
    }
    int one = 1;
    if (setsockopt(server, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof(one)) != 0) {
        MNP_LOGW_ERR("Media", "setsockopt SO_REUSEADDR failed");
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    if (bind(server, (sockaddr*)&addr, sizeof(addr)) != 0) {
        MNP_LOGE_ERR("Media", "bind.failed host=127.0.0.1 port=%d", port);
        closeSocket(server);
        mnp_media_destroy(list);
        return 1;
    }
    if (listen(server, 4) != 0) {
        MNP_LOGE_ERR("Media", "listen.failed backlog=4");
        closeSocket(server);
        mnp_media_destroy(list);
        return 1;
    }
    SockLen alen = sizeof(addr);
    if (getsockname(server, (sockaddr*)&addr, &alen) == 0) {
        port = ntohs(addr.sin_port);
    }
    MNP_LOGI_OUT("Media", "listen.ready host=127.0.0.1 port=%d count=%d", port,
                 mnp_media_count(list));

    // 非阻塞 listen + 非阻塞客户端 + select 多路复用：
    // REST 等前端会持有常驻长连接，旧实现 accept 后阻塞 recv 到该连接断开才 accept 下一个，
    // 导致长连接占住服务端后第二个客户端永远得不到服务。单线程共享同一个 Session，
    // 不引入额外线程或锁。
    setNonBlocking(server);
    struct ClientConn {
        int fd;
        std::string pending;
    };
    constexpr size_t kMaxClients = 32;   // Windows FD_SETSIZE=64：server + 32 客户端远小于上限
    std::vector<ClientConn> clients;

    bool running = true;
    int acceptFailures = 0;
    while (running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(server, &rfds);
        int max_fd = server;
        for (const auto& c : clients) {
            FD_SET(c.fd, &rfds);
            if (c.fd > max_fd) max_fd = c.fd;
        }
        timeval tv{};
        tv.tv_sec = 0;
        tv.tv_usec = 50000;   // 50ms tick：空闲时低占用，有连接即醒
#ifdef _WIN32
        int sel = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
        int sel = ::select(max_fd + 1, &rfds, nullptr, nullptr, &tv);
#endif
        if (sel < 0) {
#ifdef _WIN32
            if (WSAGetLastError() == WSAEINTR) continue;
#else
            if (errno == EINTR) continue;
#endif
            sleepMs(5);
            continue;
        }

        // 1) 接入新连接
        if (FD_ISSET(server, &rfds)) {
            for (int guard = 0; guard < 16; ++guard) {
                int client = (int)accept(server, nullptr, nullptr);
                if (client == (int)MNP_INVALID_SOCKET) {
                    if (wouldBlockIo()) break;
                    // 连续非阻塞 accept 失败退避，避免占满 CPU。
                    sleepMs(mnp_media::acceptBackoffMs(acceptFailures));
                    ++acceptFailures;
                    break;
                }
                acceptFailures = 0;
                setNonBlocking(client);
                if (clients.size() >= kMaxClients) {
                    reply(client, "ERR -1 too many clients");
                    closeSocket(client);
                    continue;
                }
                clients.push_back({client, std::string()});
            }
        }

        // 2) 服务已连接客户端（断开即清理并按脏标记落盘）
        for (size_t i = 0; i < clients.size() && running;) {
            const int fd = clients[i].fd;
            bool closed = false;
            if (FD_ISSET(fd, &rfds)) {
                char chunk[4096];
                for (;;) {
#ifdef _WIN32
                    int n = ::recv((SOCKET)fd, chunk, sizeof(chunk), 0);
#else
                    ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
#endif
                    if (n > 0) {
                        clients[i].pending.append(chunk, (size_t)n);
                        // 客户端持续不发 '\n' 时 pending 无上界增长：超过 2*kLineMax 即断开。
                        if (clients[i].pending.size() > (size_t)2 * kLineMax) {
                            MNP_LOGW_ERR("Media", "client fd=%d pending=%zu exceeded cap, drop",
                                         fd, clients[i].pending.size());
                            reply(fd, "ERR -1 buffer overflow");
                            closed = true;
                            break;
                        }
                        size_t nl = 0;
                        while ((nl = clients[i].pending.find('\n')) != std::string::npos) {
                            std::string line = clients[i].pending.substr(0, nl);
                            clients[i].pending.erase(0, nl + 1);
                            if (line.size() > kLineMax) {
                                reply(fd, "ERR -1 line too long");
                                continue;
                            }
                            if (!handleLine(session, fd, line)) {
                                running = false;
                                closed = true;
                                break;
                            }
                        }
                        if (closed) break;
                        continue;
                    }
                    if (n == 0) {
                        closed = true;
                        break;
                    }
                    if (wouldBlockIo()) break;
                    closed = true;
                    break;
                }
            }
            if (closed) {
                closeSocket(fd);
                clients.erase(clients.begin() + i);
                persist(session);
                continue;
            }
            ++i;
        }
    }

    for (const auto& c : clients) closeSocket(c.fd);
    closeSocket(server);
    if (!state_path.empty()) persist(session);
    mnp_media_destroy(list);
    // WSACleanup 由 wsa_guard RAII 析构配对（含上面所有早返出口）。
    return 0;
}
