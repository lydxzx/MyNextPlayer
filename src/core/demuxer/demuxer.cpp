#include "demuxer.h"

#include "url_parse.h"                // 严格端口后缀解析（空/非数字/越界判非法）
#include "audio_track_select.h"       // 多音轨自动选择（纯逻辑可单测）
#include "common/mnp_open_policy.h"   // 协议白名单唯一出处（顶层 + 嵌套）
#include "common/http_options.h"      // 自定义 HTTP headers/UA/Referer
#include "core/config/config.h"       // 配置兜底（env 优先）
#include "core/config/mnp_env.h"
#include "util/log.h"

#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cerrno>
#include <chrono>
#include <thread>

#ifdef _WIN32
    #include <windows.h>
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <fcntl.h>
    #include <unistd.h>
    #include <poll.h>
    #include <sys/socket.h>
    #include <sys/types.h>
    #include <netdb.h>
    #include <netinet/in.h>
#endif

// ===================================================================
// TCP 预探测（拒绝型长断连根治·open 路径）
// connect 拒绝/超时时 lavf 的内建重试循环（hls 分段 open → reload）
// 不查询中断回调、不受 max_reload 约束，会把 av_read_frame 拖 34s+。
// 在 avformat_open_input 之前自建非阻塞 TCP connect（1s 超时）：
// 拒绝/超时立即返回失败，URL 不进 lavf——我方主动 open（初次加载/
// 重连/ABR 切档）路径的长时间陷入被根除，重连层 2s 节流接管节奏。
// ===================================================================
namespace {

#ifdef _WIN32
// Winsock 一次性初始化（进程内首个探测时执行）
bool winsockReady() {
    static bool ok = []() {
        WSADATA d;
        return WSAStartup(MAKEWORD(2, 2), &d) == 0;
    }();
    return ok;
}
#endif

void closeSock(int fd) {
#ifdef _WIN32
    closesocket(fd);
#else
    ::close(fd);
#endif
}

// 取最近一次 socket 错误码（跨平台）
int lastSockErr() {
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif
}

// avformat 错误码 → HTTP 状态码；非 HTTP 错误返回 0。
// 用途：open 失败取证（http= 字段）与"仅 HTTP 状态错误才重试"的判定。
int httpStatusFromAvError(int err) {
    switch (err) {
        case AVERROR_HTTP_BAD_REQUEST:       return 400;
        case AVERROR_HTTP_UNAUTHORIZED:      return 401;
        case AVERROR_HTTP_FORBIDDEN:         return 403;
        case AVERROR_HTTP_NOT_FOUND:         return 404;
        case AVERROR_HTTP_TOO_MANY_REQUESTS: return 429;
        default:                             return 0;  // AVERROR_HTTP_OTHER 走 reason 字符串
    }
}

// 超时不是连接被拒：两种故障必须分开报，否则日志无法判断是服务器关了
// 还是链路黑洞（用户实测的 "refused/timeout" 就是这种信息损失的例子）。
#ifdef _WIN32
constexpr int kProbeTimeoutErr = WSAETIMEDOUT;
#else
constexpr int kProbeTimeoutErr = ETIMEDOUT;
#endif

// 系统错误码 → 日志原因名（只保留运维能据此定位的几类）
const char* sockErrName(int err) {
#ifdef _WIN32
    switch (err) {
        case WSAECONNREFUSED:  return "ECONNREFUSED";
        case WSAETIMEDOUT:     return "ETIMEDOUT";
        case WSAEHOSTUNREACH:  return "EHOSTUNREACH";
        case WSAENETUNREACH:   return "ENETUNREACH";
        case WSAENETDOWN:      return "ENETDOWN";
        case WSAEADDRNOTAVAIL: return "EADDRNOTAVAIL";
        default:               return "ECONNFAILED";
    }
#else
    switch (err) {
        case ECONNREFUSED:  return "ECONNREFUSED";
        case ETIMEDOUT:     return "ETIMEDOUT";
        case EHOSTUNREACH:  return "EHOSTUNREACH";
        case ENETUNREACH:   return "ENETUNREACH";
        case ENETDOWN:      return "ENETDOWN";
        case EADDRNOTAVAIL: return "EADDRNOTAVAIL";
        default:            return "ECONNFAILED";
    }
#endif
}

}  // namespace

namespace jishi { namespace core {

bool Demuxer::parseHttpHost(const std::string& url, std::string* host, int* port) {
    const bool https = url.rfind("https://", 0) == 0;
    const char* pfx = https ? "https://" : "http://";
    const size_t pfx_len = strlen(pfx);
    if (url.rfind(pfx, 0) != 0) return false;

    size_t e = pfx_len;
    while (e < url.size() && url[e] != '/' && url[e] != '?' && url[e] != '#') e++;
    std::string authority = url.substr(pfx_len, e - pfx_len);
    if (authority.empty()) return false;

    // 去 userinfo（user:pass@host）
    size_t at = authority.rfind('@');
    if (at != std::string::npos) authority = authority.substr(at + 1);
    if (authority.empty()) return false;

    int default_port = https ? 443 : 80;
    if (authority[0] == '[') {  // IPv6 字面量 [::1]:8080
        size_t ce = authority.find(']');
        if (ce == std::string::npos) return false;
        if (host) *host = authority.substr(1, ce - 1);
        if (port) {
            *port = default_port;
            if (ce + 1 < authority.size() && authority[ce + 1] == ':') {
                if (!parseHttpPortSuffix(authority.substr(ce + 2), port)) return false;
            }
        }
    } else {
        size_t c = authority.rfind(':');
        if (c != std::string::npos) {
            if (host) *host = authority.substr(0, c);
            if (port) {
                if (!parseHttpPortSuffix(authority.substr(c + 1), port)) return false;
            }
        } else {
            if (host) *host = authority;
            if (port) *port = default_port;
        }
    }
    return !host || !host->empty();
}

Demuxer::TcpProbe Demuxer::probeTcp(const std::string& host, int port, int timeout_ms) {
    const auto t0 = std::chrono::steady_clock::now();
    TcpProbe r;
    auto done = [&]() {
        if (!r.ok) r.reason = r.dns_failed ? "DNS_FAIL" : sockErrName(r.err);
        r.elapsed_ms = (long long)std::chrono::duration_cast<std::chrono::milliseconds>(
                           std::chrono::steady_clock::now() - t0).count();
        return r;
    };
#ifdef _WIN32
    if (!winsockReady()) return done();
#endif
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo* res = nullptr;
    if (getaddrinfo(host.c_str(), port_str, &hints, &res) != 0 || !res) {
        r.dns_failed = true;
        return done();
    }

    for (struct addrinfo* p = res; p && !r.ok; p = p->ai_next) {
        int fd = (int)socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) {
            r.err = lastSockErr();
            continue;
        }
#ifdef _WIN32
        u_long nonblock = 1;
        ioctlsocket(fd, FIONBIO, &nonblock);
#else
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
        if (connect(fd, p->ai_addr, (int)p->ai_addrlen) == 0) {
            r.ok = true;  // 立即连上（本地回环常见）
        } else {
            // 非阻塞 connect：EINPROGRESS 等可写；拒绝/不可达可能立即失败。
            const int connect_err = lastSockErr();
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLOUT;
            pfd.revents = 0;
            int pr;
#ifdef _WIN32
            pr = WSAPoll(&pfd, 1, timeout_ms);
#else
            pr = poll(&pfd, 1, timeout_ms);
#endif
            if (pr > 0) {
                int err = 0;
                socklen_t elen = sizeof(err);
                if (getsockopt(fd, SOL_SOCKET, SO_ERROR, (char*)&err, &elen) == 0 &&
                    err == 0) {
                    r.ok = true;
                } else {
                    r.err = err != 0 ? err : connect_err;
                }
            } else if (pr == 0) {
                r.err = kProbeTimeoutErr;  // 端口黑洞：无响应，不是拒绝
            } else {
                r.err = lastSockErr();
            }
        }
        closeSock(fd);
    }
    freeaddrinfo(res);
    return done();
}

// 网络源 IO 看门狗回调（AVFormatContext.interrupt_callback）。
// 静态成员：距上次成功 read 超 5s → 返回 1 中断内部 IO（AVERROR_EXIT），
// 用于打破 lavf hls 断连后的内建重试循环（"Failed to open segment" 无限重试）。
// 注意：AVIO 内部仅在每次操作边界检查回调，故只在"完全无进展"时触发，
// 正常慢速流式下载（数据持续到达 → read 持续成功喂狗）不受影响。
// 5s 与 rw_timeout 对齐且短于重连预算（5 次尝试 × 2s 间隔），保证断连恢复
// 窗口落在重连层接管范围内（实测 lavf 自愈在 ~4s 断连内完成，>5s 必触发）
int Demuxer::watchdogCb(void* opaque) {
    auto* self = static_cast<Input*>(opaque);
    if (!self) return 0;
    // 主动中断优先（运行期 IO worker 停车握手或 open 阶段的 close 取消）：立即返回 1。
    if (self->abort.load() || self->open_abort.load(std::memory_order_acquire)) {
        return 1;
    }
    // open/find_stream_info 阶段看总截止预算（此阶段无 readOn 喂狗，不能用 idle 判据）。
    const long long odl = self->open_deadline_ms.load(std::memory_order_relaxed);
    if (odl > 0) {
        const long long now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        return now_ms > odl ? 1 : 0;
    }
    if (!self->watchdog_armed) {
        return 0;
    }
    auto idle = std::chrono::steady_clock::now() - self->last_io_ok;
    return std::chrono::duration_cast<std::chrono::seconds>(idle).count() >= 5 ? 1 : 0;
}

#include "lang_match.h"               // 多音轨语言标签匹配（纯函数，可单测）

namespace {

std::string toLower(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    }
    return s;
}

// 获取系统 UI 语言的 2 字母代码（失败返回空串）
std::string getSystemLanguageCode() {
#ifdef _WIN32
    // Windows：用户 UI 语言 LANGID → ISO 639-1（如 0x0804 → "zh"）
    LANGID lang = GetUserDefaultUILanguage();
    char code[16] = {0};
    if (GetLocaleInfoA(MAKELCID(lang, SORT_DEFAULT),
                       LOCALE_SISO639LANGNAME, code, sizeof(code)) > 0) {
        return code;
    }
    return "";
#else
    // Linux：LC_ALL → LC_MESSAGES → LANG（如 "zh_CN.UTF-8" → "zh"）
    const char* loc = getenv("LC_ALL");
    if (!loc || !*loc) loc = getenv("LC_MESSAGES");
    if (!loc || !*loc) loc = getenv("LANG");
    if (!loc || !*loc) return "";
    std::string s(loc);
    size_t cut = s.find_first_of("_.@");
    if (cut != std::string::npos) s.resize(cut);
    if (s.size() != 2 || s == "C") return "";
    return toLower(s);
#endif
}

// 流语言标签是否与系统语言匹配（改调纯函数 lang_match.h::langTagMatches）
bool languageMatches(const std::string& sys, const char* raw_tag) {
    return mnp_demux::langTagMatches(sys, raw_tag);
}

} // namespace


Demuxer::Demuxer() : format_ctx_(nullptr), video_stream_index_(-1) {
}

Demuxer::Input::~Input() {
    if (fmt) {
        avformat_close_input(&fmt);
    }
}

Demuxer::~Demuxer() {
    close();          // 通知可能在途的 open 立即中止
    input_.reset();   // 若仍有在途读持有旧会话，由其返回后释放
    format_ctx_ = nullptr;
}

// 网络韧性：关闭当前输入（重连流程：close → open(url)）；同时取消正在进行的 open。
void Demuxer::close() {
    // 先撤发布（ready_）再清引用：其它线程要么看到"无会话"，要么已经持有
    // SessionView 的 Input 引用（上下文推迟到它用完再关）。对仍在 open 的会话
    // 设置 open_abort，interrupt_callback 在 IO 边界立即返回中断。
    std::lock_guard<std::mutex> lk(input_mu_);
    if (opening_) {
        opening_->open_abort.store(true, std::memory_order_release);
    }
    ready_ = false;
    format_ctx_ = nullptr;
    input_.reset();
    video_stream_index_ = -1;
    audio_stream_index_ = -1;
    audio_streams_.clear();
}

bool Demuxer::open(const std::string& path) {
    // 会话状态在阻塞 IO 开始前就建好并登记到 opening_：close() 可随时通过
    // open_abort + 已挂载的 interrupt_callback 打断 open/find_stream_info。
    auto in = std::make_shared<Input>();
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        if (opening_) opening_->open_abort.store(true, std::memory_order_release);
        opening_ = in;
    }
    std::shared_ptr<void> open_scope(reinterpret_cast<void*>(1), [this, in](void*) {
        std::lock_guard<std::mutex> lk(input_mu_);
        if (opening_ == in) opening_.reset();
        in->open_deadline_ms.store(0, std::memory_order_relaxed);
    });
    auto now_ms = []() -> long long {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    };
    auto armOpenInterrupt = [&](AVFormatContext* ctx, int budget_ms) {
        ctx->interrupt_callback.callback = Demuxer::watchdogCb;
        ctx->interrupt_callback.opaque = in.get();
        in->open_deadline_ms.store(now_ms() + budget_ms, std::memory_order_relaxed);
    };
    auto clearPublishedStateLocked = [&]() {
        ready_ = false;
        format_ctx_ = nullptr;
        input_.reset();
        video_stream_index_ = -1;
        audio_stream_index_ = -1;
        audio_streams_.clear();
    };
    constexpr int kOpenIoBudgetMs = 15000;
    constexpr int kStreamInfoBudgetMs = 15000;

    // 网络源 IO 超时：avformat_open_input 不设 rw_timeout 时，lavf hls
    // 在服务器断连后会内建重试并长时间阻塞 av_read_frame（实测 34s+ 不返回），
    // 播放器重连层永远拿不到失败信号。设 5s 无数据即返回错误，交给上层重连。
    // 本地文件不受影响（无超时选项）。
    AVDictionary* opts = nullptr;
    // 协议白名单（顶层 + 嵌套同一份）：本地只放 file，网络只放它依赖的协议。
    // 拼接类协议（concat:/subfile:/data:/crypto:）与跨边界引用（远端清单指向
    // 本地文件、HTTP 重定向到非 http(s) 目标）都在这里被拒。
    {
        const std::string whitelist = jishi::media::inputProtocolWhitelist(path);
        if (!whitelist.empty()) {
            av_dict_set(&opts, "protocol_whitelist", whitelist.c_str(), 0);
        }
    }
    {
        // 网络判定统一走 mnp_open_policy.h::inputPathIsNetwork
        // （与协议白名单同一份前缀表，含 rtmps/mmst/mmsh，大小写不敏感）
        const bool is_net = jishi::media::inputPathIsNetwork(path);
        if (is_net) {
            // TCP 预探测门禁（仅 http/https）：connect 拒绝/超时立即
            // 失败返回，URL 不进 lavf（拒绝路径 lavf 内建重试会把 open/read
            // 拖 34s+ 且中断回调不被查询）。失败语义与 avformat_open_input
            // 失败一致，交上层（重连层 2s 节流 / ABR 切档回滚）处理。
            if (jishi::media::open_policy_detail::startsWithNoCase(path, "http://") ||
                jishi::media::open_policy_detail::startsWithNoCase(path, "https://")) {
                std::string host;
                int port = 0;
                if (parseHttpHost(path, &host, &port)) {
                    const TcpProbe pr = probeTcp(host, port, 1000);
                    if (!pr.ok) {
                        // 探测失败=本次 open 放弃：确定原因+耗时单列，交给上层重连/ABR。
                        // opts（白名单字典）尚未交给 avformat_open_input，此处自行释放。
                        av_dict_free(&opts);
                        MNP_LOGW_ERR("Net",
                                     "net.probe state=fail scope=open host=%s port=%d "
                                     "reason=%s elapsed_ms=%lld -> skip lavf open",
                                     host.c_str(), port, pr.reason.c_str(), pr.elapsed_ms);
                        return false;
                    } else if (in->open_abort.load(std::memory_order_acquire)) {
                        av_dict_free(&opts);
                        MNP_LOGI_OUT("Demuxer", "open.cancelled path=%s stage=probe", path.c_str());
                        return false;
                    }
                }
            }
            {
                // 自定义 HTTP 请求头（env 优先于配置）：鉴权流/IPTV 常要求
                // Referer/Origin/Authorization/Cookie。仅网络源注入，本地文件不沾。
                jishi::config::ConfigManager& cfg = jishi::config::ConfigManager::getInstance();
                const auto hopts = jishi::media::mnpResolveHttpOptions(
                    [&](const char* key) { return cfg.getString(key, ""); });
                if (!hopts.headers.empty()) av_dict_set(&opts, "headers", hopts.headers.c_str(), 0);
                if (!hopts.user_agent.empty()) {
                    av_dict_set(&opts, "user_agent", hopts.user_agent.c_str(), 0);
                }
            }
            av_dict_set(&opts, "rw_timeout", "5000000", 0);  // µs
            // hls/dash 清单源：限制 lavf 内建重试上限（max_reload 默认
            // 100！）。断连时 lavf 在 segment/playlist reload 循环里无限重试且
            // interrupt 回调在 connect 拒绝路径上不被查询 → av_read_frame 长期
            // 不返回。上限调小后错误快速上抛，重连层确定性接管（fresh reopen）。
            // dashdec 认识同名 max_reload；不认识的 demuxer 仅告警，无害。
            // 清单源判定与 open_policy 同源（大小写不敏感、只看
            // ?/# 前路径段，.m3u8/.m3u/.mpd；旧 4 个 find 子串漏 .m3u 与混合大小写）
            if (jishi::media::inputIsPlaylistPath(path)) {
                av_dict_set(&opts, "max_reload", "2", 0);
                av_dict_set(&opts, "seg_max_retry", "2", 0);
            }
        } else {
            // 本地输入的协议白名单已由上方 inputProtocolWhitelist 统一给出：
            // 普通媒体只有 file，本地 .mpd 额外放开 http(s)/tcp/tls 供 dashdec
            // 拉远端分段。这里不再单独覆盖，避免两处策略漂移。
        }
    }
    if (in->open_abort.load(std::memory_order_acquire)) {
        av_dict_free(&opts);
        MNP_LOGI_OUT("Demuxer", "open.cancelled path=%s stage=before_open", path.c_str());
        return false;
    }

    // avformat_open_input 失败时会自行释放传入上下文并把 fc 置 NULL：因此 in->fmt
    // 只在成功后接管所有权，杜绝失败路径 double-free 或泄漏。
    AVFormatContext* fc = avformat_alloc_context();
    if (!fc) {
        av_dict_free(&opts);
        return false;
    }
    armOpenInterrupt(fc, kOpenIoBudgetMs);
    const auto open_t0 = std::chrono::steady_clock::now();
    int ret = avformat_open_input(&fc, path.c_str(), nullptr,
                                  opts ? &opts : nullptr);
    // HTTP 状态错误（瞬时 403 等）短退避重试一次；退避睡眠可被 open_abort 立即打断。
    int attempts = 1;
    if (ret < 0 && httpStatusFromAvError(ret) > 0 &&
        !in->open_abort.load(std::memory_order_acquire)) {
        MNP_LOGD_OUT("Demuxer", "open.retry http=%d wait_ms=800",
                     httpStatusFromAvError(ret));
        for (int i = 0; i < 40; ++i) {
            if (in->open_abort.load(std::memory_order_acquire)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!in->open_abort.load(std::memory_order_acquire)) {
            fc = avformat_alloc_context();
            if (fc) {
                armOpenInterrupt(fc, kOpenIoBudgetMs);
                ret = avformat_open_input(&fc, path.c_str(), nullptr,
                                          opts ? &opts : nullptr);
            } else {
                ret = AVERROR(ENOMEM);
            }
            attempts = 2;
        }
    }
    av_dict_free(&opts);
    if (ret < 0 || !fc) {
        in->open_deadline_ms.store(0, std::memory_order_relaxed);
        if (in->open_abort.load(std::memory_order_acquire)) {
            MNP_LOGI_OUT("Demuxer", "open.cancelled path=%s stage=open_input", path.c_str());
            return false;
        }
        const int elapsed_ms = (int)std::chrono::duration_cast<
            std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                       open_t0).count();
        char errbuf[256];
        av_strerror(ret, errbuf, sizeof(errbuf));
        MNP_LOGE_ERR("Demuxer", "open.failed path=%s reason=%s http=%d "
                     "elapsed_ms=%d attempts=%d",
                     path.c_str(), errbuf, httpStatusFromAvError(ret),
                     elapsed_ms, attempts);
        return false;
    }
    // 成功后立即由 in 托管上下文；后续所有早退都由 ~Input 关闭 fc。
    in->fmt = fc;
    if (in->open_abort.load(std::memory_order_acquire)) {
        in->open_deadline_ms.store(0, std::memory_order_relaxed);
        MNP_LOGI_OUT("Demuxer", "open.cancelled path=%s stage=after_open", path.c_str());
        return false;
    }

    // 获取流信息（独立总预算，期间仍受 open_abort 立即取消）
    in->open_deadline_ms.store(now_ms() + kStreamInfoBudgetMs, std::memory_order_relaxed);
    ret = avformat_find_stream_info(fc, nullptr);
    in->open_deadline_ms.store(0, std::memory_order_relaxed);
    if (ret < 0 || in->open_abort.load(std::memory_order_acquire)) {
        if (!in->open_abort.load(std::memory_order_acquire)) {
            std::lock_guard<std::mutex> lk(input_mu_);
            clearPublishedStateLocked();
        }
        return false;
    }

    // 网络源 IO 看门狗：rw_timeout 拦不住 hls 内建重试循环（单次 IO
    // 失败后重试，av_read_frame 仍不返回），用 interrupt_callback 做无进展
    // 看门狗——距上次成功 read 超 8s 即中断内部 IO，失败上抛给重连层。
    // 仅网络源 armed（本地 seek/慢盘不受影响）；open 后初始化看门狗基线。
    {
        // 网络判定统一走 mnp_open_policy.h::inputPathIsNetwork
        if (jishi::media::inputPathIsNetwork(path)) {
            in->watchdog_armed = true;
        }
        // 回调对所有源挂载：网络源走看门狗语义，本地源仅用于
        // IO worker 的主动中断（seek 停车握手）。未置位时恒返回 0，无副作用。
        fc->interrupt_callback.callback = Demuxer::watchdogCb;
        fc->interrupt_callback.opaque = in.get();   // 旧会话用自己的状态
        in->last_io_ok = std::chrono::steady_clock::now();
    }

    // 【10-bit mkv 音画失步修复】find_stream_info 内部会消耗开头的数据包
    // （4K HEVC + DTS 探测需读取约 0.5~1.2s 数据），av_read_frame 随后从中途
    // 开始出包 → 解码器从非关键帧起步 → x265 open-GOP/LTR 参考链永久断裂
    // （海量 "Could not find ref with POC" / "Error constructing the frame RPS"）
    // → 花屏 + PTS 紊乱 + 音画失步。回退 seek 到起点重新出包（ffplay 同款做法）。
    // 直播流（不可 seek）av_seek_frame 失败即忽略，行为不变。
    {
        int64_t start = fc->start_time;
        if (start == AV_NOPTS_VALUE || start < 0) start = 0;
        if (av_seek_frame(fc, -1, start, AVSEEK_FLAG_BACKWARD) < 0) {
            av_seek_frame(fc, -1, 0, AVSEEK_FLAG_BACKWARD);
        }
    }

    // 【复审重构】索引/音轨清单与发布在同一把锁内完成：open 期间读者要么看到
    // 旧会话（安全、由句柄续命），要么等这一小段扫描后看到完整的新会话，
    // 不会读到半初始化的 streams/vector。
    {
        std::lock_guard<std::mutex> lk(input_mu_);
        if (in->open_abort.load(std::memory_order_acquire)) {
            return false;
        }
        ready_ = false;
        // 找到视频流；音频流收集候选（首条 / 容器 DEFAULT 标记）
        int first_audio = -1;
        int default_audio = -1;
        video_stream_index_ = -1;
        audio_stream_index_ = -1;
        audio_streams_.clear();
        for (unsigned int i = 0; i < fc->nb_streams; i++) {
            AVStream* st = fc->streams[i];
            if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                if (video_stream_index_ == -1) {
                    video_stream_index_ = i;
                }
            } else if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {
                audio_streams_.push_back((int)i);  // 全部音轨
                if (first_audio == -1) {
                    first_audio = i;
                }
                if (default_audio == -1 && (st->disposition & AV_DISPOSITION_DEFAULT)) {
                    default_audio = i;
                }
            }
        }

        if (video_stream_index_ == -1) {
            // 与 find_stream_info 失败路径（上方 close()）口径一致：放弃旧会话
            // 引用。新连接由局部 in 析构关闭；不复位会让上一场的
            // AVFormatContext 残留到下次 open/析构，与同函数其它失败路径不一致。
            input_.reset();
            format_ctx_ = nullptr;
            return false;
        }

        // 系统语言匹配 > 容器 DEFAULT 标记 > 第一条音轨
        // （如 1.mkv 含 chi(默认)/eng 多条音轨，中文系统应自动选中中文轨）
        // 判据收进纯头 audio_track_select.h：语言命中的恰好是首条时不得被 DEFAULT 顶掉。
        std::string sys_lang = getSystemLanguageCode();
        std::vector<bool> lang_match(audio_streams_.size(), false);
        int default_pos = -1;
        for (size_t k = 0; k < audio_streams_.size(); ++k) {
            AVStream* st = fc->streams[audio_streams_[k]];
            if (!sys_lang.empty()) {
                const AVDictionaryEntry* lang =
                    av_dict_get(st->metadata, "language", nullptr, 0);
                lang_match[k] = languageMatches(sys_lang, lang ? lang->value : nullptr);
            }
            if (default_audio != -1 && audio_streams_[k] == default_audio) {
                default_pos = static_cast<int>(k);
            }
        }
        audio_stream_index_ = jishi::media::selectAudioTrackIndex(
            audio_streams_, lang_match, default_pos);
        if (audio_stream_index_ >= 0) {
            const AVDictionaryEntry* lang =
                av_dict_get(fc->streams[audio_stream_index_]->metadata,
                            "language", nullptr, 0);
            MNP_LOGI_OUT("Demuxer", "audio.track_selected index=%d lang=%s system=%s",
                         audio_stream_index_,
                         (lang && lang->value) ? lang->value : "und",
                         sys_lang.empty() ? "unknown" : sys_lang.c_str());
        } else {
            MNP_LOGI_OUT("Demuxer", "audio.track_missing reason=video_only");
        }

        // 初始化全部完成，一次性发布
        input_ = in;
        format_ctx_ = fc;
        ready_ = true;
    }
    return true;
}

int Demuxer::getVideoStreamIndex() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return ready_ ? video_stream_index_ : -1;
}

// 轨道号 → 流索引
int Demuxer::getAudioTrackStreamIndex(int track) const {
    std::lock_guard<std::mutex> lk(input_mu_);
    if (!ready_ || track < 0 || track >= (int)audio_streams_.size()) {
        return -1;
    }
    return audio_streams_[track];
}

// 轨道描述："chi (dts)" / "und (aac)"
std::string Demuxer::getAudioTrackInfo(int track) const {
    std::lock_guard<std::mutex> lk(input_mu_);
    if (!ready_ || track < 0 || track >= (int)audio_streams_.size() || !format_ctx_) {
        return "?";
    }
    AVStream* st = format_ctx_->streams[audio_streams_[track]];
    const AVDictionaryEntry* lang =
        av_dict_get(st->metadata, "language", nullptr, 0);
    const char* codec = avcodec_get_name(st->codecpar->codec_id);
    char buf[96];
    snprintf(buf, sizeof(buf), "%s (%s)",
             (lang && lang->value) ? lang->value : "und",
             codec ? codec : "?");
    return buf;
}

int Demuxer::getAudioStreamIndex() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return ready_ ? audio_stream_index_ : -1;
}

// 容器总码率（Mbps）：优先容器标记，否则按文件大小/时长估算
double Demuxer::getBitRateMbps() const {
    // 用会话句柄而不是持锁：avio_size 在部分协议上可能触碰 IO，持 input_mu_
    // 会连带阻塞渲染/音频线程的 lockSession。
    SessionView sess = lockSession();
    AVFormatContext* fc = sess.fmt;
    if (!fc) {
        return 0.0;
    }
    if (fc->bit_rate > 0) {
        return (double)fc->bit_rate / 1e6;
    }
    double dur = (fc->duration > 0) ? fc->duration / 1e6 : 0.0;
    if (dur > 0.5 && fc->pb) {
        int64_t sz = avio_size(fc->pb);
        if (sz > 0) {
            return (double)sz * 8.0 / dur / 1e6;
        }
    }
    return 0.0;
}

std::vector<MediaChapterView> Demuxer::getChapters() const {
    // 章节是 AVFormatContext 的静态结构（open 后不再变化）：持锁快照拷贝，
    // 量级通常 <100 条，开销可忽略。
    std::lock_guard<std::mutex> lk(input_mu_);
    std::vector<MediaChapterView> out;
    if (!ready_ || !format_ctx_) return out;
    out.reserve(format_ctx_->nb_chapters);
    for (unsigned i = 0; i < format_ctx_->nb_chapters; ++i) {
        const AVChapter* ch = format_ctx_->chapters[i];
        if (!ch) continue;
        MediaChapterView c;
        c.start = (double)ch->start * av_q2d(ch->time_base);
        c.end = (double)ch->end * av_q2d(ch->time_base);
        if (const AVDictionaryEntry* t =
                av_dict_get(ch->metadata, "title", nullptr, 0)) {
            c.title = t->value;
        }
        out.push_back(std::move(c));
    }
    return out;
}

std::vector<std::pair<std::string, std::string>> Demuxer::getMetadata() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    std::vector<std::pair<std::string, std::string>> out;
    if (!ready_ || !format_ctx_) return out;
    // av_dict_get(key="") + AV_DICT_IGNORE_SUFFIX 遍历全部键值（兼容 5.1，
    // av_dict_iterate 是 5.4+ 新 API，不能用）。
    const AVDictionaryEntry* e = nullptr;
    while ((e = av_dict_get(format_ctx_->metadata, "", e,
                            AV_DICT_IGNORE_SUFFIX)) != nullptr) {
        out.emplace_back(e->key, e->value);
    }
    return out;
}

int Demuxer::findBitmapSubtitleStream() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    if (!ready_ || !format_ctx_) return -1;
    for (unsigned i = 0; i < format_ctx_->nb_streams; ++i) {
        const AVStream* st = format_ctx_->streams[i];
        if (!st || st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) continue;
        switch (st->codecpar->codec_id) {
            case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
            case AV_CODEC_ID_DVD_SUBTITLE:
            case AV_CODEC_ID_DVB_SUBTITLE:
            case AV_CODEC_ID_XSUB:
                return static_cast<int>(i);
            default:
                break;
        }
    }
    return -1;
}

double Demuxer::getVideoFps() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    if (!ready_ || !format_ctx_) return 0.0;
    for (unsigned i = 0; i < format_ctx_->nb_streams; ++i) {
        const AVStream* st = format_ctx_->streams[i];
        if (!st || st->codecpar->codec_type != AVMEDIA_TYPE_VIDEO) continue;
        AVRational fr = st->avg_frame_rate;
        if (fr.den <= 0 || fr.num <= 0) {
            fr = av_guess_frame_rate(format_ctx_, const_cast<AVStream*>(st), nullptr);
        }
        if (fr.den > 0 && fr.num > 0) {
            const double fps = static_cast<double>(fr.num) / static_cast<double>(fr.den);
            if (fps > 0.0 && fps <= 240.0) return fps;
        }
        return 0.0;
    }
    return 0.0;
}

// 首选语言列表单项与容器语言标签比较：支持 "zh" / "chi" / "zh-Hans" / "zh_CN"。
static bool langMatchesPreferred(const std::string& pref, const char* raw_tag) {
    return mnp_demux::langPrefMatches(pref, raw_tag);
}

int Demuxer::findPreferredBitmapSubtitleStream(
    const std::vector<std::string>& preferred_langs) const {
    std::lock_guard<std::mutex> lk(input_mu_);
    if (!ready_ || !format_ctx_) return -1;
    auto is_bitmap_sub = [](const AVStream* st) {
        if (!st || st->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE) return false;
        switch (st->codecpar->codec_id) {
            case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
            case AV_CODEC_ID_DVD_SUBTITLE:
            case AV_CODEC_ID_DVB_SUBTITLE:
            case AV_CODEC_ID_XSUB:
                return true;
            default:
                return false;
        }
    };
    std::vector<std::string> prefs = preferred_langs;
    if (prefs.empty()) {
        const std::string sys = getSystemLanguageCode();
        if (!sys.empty()) prefs.push_back(sys);
    }
    // 按首选语言顺序：第一个语言有命中即选（同语言多流取先出现的）
    for (const auto& pref : prefs) {
        for (unsigned i = 0; i < format_ctx_->nb_streams; ++i) {
            const AVStream* st = format_ctx_->streams[i];
            if (!is_bitmap_sub(st)) continue;
            const AVDictionaryEntry* lang =
                av_dict_get(st->metadata, "language", nullptr, 0);
            if (langMatchesPreferred(pref, lang ? lang->value : nullptr)) {
                return static_cast<int>(i);
            }
        }
    }
    // 无语言命中：disposition.default 优先，否则按流顺序第一个位图字幕流
    int first = -1;
    for (unsigned i = 0; i < format_ctx_->nb_streams; ++i) {
        const AVStream* st = format_ctx_->streams[i];
        if (!is_bitmap_sub(st)) continue;
        if (first < 0) first = static_cast<int>(i);
        if ((st->disposition & AV_DISPOSITION_DEFAULT) != 0) {
            return static_cast<int>(i);
        }
    }
    return first;
}

std::vector<jishi::control::StreamInfoView> Demuxer::getStreamInfos() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    std::vector<jishi::control::StreamInfoView> out;
    if (!ready_ || !format_ctx_) return out;
    out.reserve(format_ctx_->nb_streams);
    for (unsigned i = 0; i < format_ctx_->nb_streams; ++i) {
        const AVStream* st = format_ctx_->streams[i];
        if (!st) continue;
        jishi::control::StreamInfoView s;
        s.index = static_cast<int>(i);
        switch (st->codecpar->codec_type) {
            case AVMEDIA_TYPE_VIDEO: s.type = "video"; break;
            case AVMEDIA_TYPE_AUDIO: s.type = "audio"; break;
            case AVMEDIA_TYPE_SUBTITLE: s.type = "subtitle"; break;
            default: s.type = "data"; break;
        }
        const char* codec = avcodec_get_name(st->codecpar->codec_id);
        s.codec = codec ? codec : "?";
        if (const AVDictionaryEntry* lang =
                av_dict_get(st->metadata, "language", nullptr, 0)) {
            s.language = lang->value ? lang->value : "und";
        }
        if (s.language.empty()) s.language = "und";
        s.is_default = (st->disposition & AV_DISPOSITION_DEFAULT) != 0;
        if (s.type == "video") {
            s.width = st->codecpar->width;
            s.height = st->codecpar->height;
            const AVRational fr = st->avg_frame_rate;
            if (fr.den > 0) s.fps = (double)fr.num / (double)fr.den;
        } else if (s.type == "audio") {
            s.sample_rate = st->codecpar->sample_rate;
            s.channels = st->codecpar->ch_layout.nb_channels;
        }
        out.push_back(std::move(s));
    }
    return out;
}

Demuxer::SessionView Demuxer::lockSession() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    SessionView v;
    if (ready_ && input_) {
        v.handle = input_;       // 复制一份引用：调用方用完前 ctx 不会被 close
        v.fmt = input_->fmt;
        v.video_index = video_stream_index_;
    }
    return v;
}

bool Demuxer::hasInput() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return ready_ && input_ && input_->fmt;
}

Demuxer::InputHandle Demuxer::currentInput() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return input_;
}

int Demuxer::lastReadRet() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return input_ ? input_->last_ret.load(std::memory_order_relaxed) : 0;
}

int Demuxer::getAudioTrackCount() const {
    std::lock_guard<std::mutex> lk(input_mu_);
    return ready_ ? static_cast<int>(audio_streams_.size()) : 0;
}

bool Demuxer::readOn(const InputHandle& session, AVPacket* pkt, int* ret) {
    // 按句柄读：函数执行中 close()/open() 只会换掉对象上的
    // 引用，绝不能在 av_read_frame 期间释放 fmt；会话换代后旧线程读到的
    // 仍是它绑定那一刻的连接，由代次守卫丢弃结果。
    auto in = std::static_pointer_cast<Input>(session);
    if (!in || !in->fmt) {
        if (ret) *ret = 0;
        return false;
    }

    int r = av_read_frame(in->fmt, pkt);
    in->last_ret.store(r, std::memory_order_relaxed);
    if (r < 0) {
        // 记录真实错误码：仅 AVERROR_EOF 才允许调用方置位 eof_reached_，
        // 瞬时 IO 错误（drvfs 抖动等）只重试，否则会误判播放结束
        if (ret) *ret = r;
        return false;
    }
    if (ret) *ret = 0;
    // 看门狗喂狗（成功 read = IO 有进展）
    if (in->watchdog_armed) {
        in->last_io_ok = std::chrono::steady_clock::now();
    }
    return true;
}

bool Demuxer::read(AVPacket* pkt, int* ret) {
    return readOn(currentInput(), pkt, ret);
}

bool Demuxer::seek(double timestamp) {
    if (!std::isfinite(timestamp) || timestamp < 0.0) return false;
    // 【复审重构】句柄快照保证 seek 期间上下文不被 close 释放；video 索引同批发布。
    SessionView sess = lockSession();
    AVFormatContext* fc = sess.fmt;
    const int vs = sess.video_index;
    if (!fc) {
        return false;
    }

    // seek 精确化：优先在视频流时间基上做索引二分定位（O(log n)），
    // 落点为目标前最近的关键帧（BACKWARD）——解码器从干净 IDR 起步，
    // 首帧即有效画面。旧实现用 AVSEEK_FLAG_ANY 允许落入中段 GOP，
    // 首帧要等到下一个 IDR（最坏一个 GOP 时长）才出干净画面。
    // 无容器索引时（裸流等）回退格式级 seek，由 FFmpeg 自行处理。
    auto t0 = std::chrono::steady_clock::now();
    int ret = -1;
    if (vs >= 0) {
        AVStream* vst = fc->streams[vs];
        int64_t ts = av_rescale_q((int64_t)(timestamp * AV_TIME_BASE),
                                  AV_TIME_BASE_Q, vst->time_base);
        ret = av_seek_frame(fc, vs, ts, AVSEEK_FLAG_BACKWARD);
    } else {
        int64_t ts = (int64_t)(timestamp * AV_TIME_BASE);
        ret = av_seek_frame(fc, -1, ts, AVSEEK_FLAG_BACKWARD);
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    MNP_LOGI_OUT("Demuxer", "seek(%.3fs) rc=%d took_ms=%.1f keyframe_index=%s",
                 timestamp, ret, ms, hasKeyframeIndex() ? "yes" : "no");

    return ret >= 0;
}


bool Demuxer::hasKeyframeIndex() const {
    SessionView sess = lockSession();
    AVFormatContext* fc = sess.fmt;
    const int vs = sess.video_index;
    if (!fc || vs < 0) {
        return false;
    }
    AVStream* vst = fc->streams[vs];
    // 半程处能索引到关键帧 ⇒ 容器具备关键帧索引（探测法，不依赖内部结构）
    int64_t probe = 0;
    if (fc->duration > 0) {
        probe = av_rescale_q(fc->duration / 2, AV_TIME_BASE_Q, vst->time_base);
    }
    return av_index_search_timestamp(vst, probe, AVSEEK_FLAG_BACKWARD) >= 0;
}

}}
