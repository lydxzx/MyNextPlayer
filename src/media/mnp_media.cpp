// =====================================================================
// 【媒体层 v1】mnp_media：独立播放列表/媒体管理（不依赖内核）。
// 数据模型 + 持久化 + 当前项/恢复位置；线程安全（单锁）。
// =====================================================================
#include "media/mnp_media.h"

#include "common/mnp_open_policy.h"   // URL 前缀表唯一出处（inputPathIsNetwork）
#include "core/config/mnp_env.h"
#include "util/log.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

// 【复审修复】std::filesystem::u8path 在 Windows 遇到非法 UTF-8 会抛
// filesystem_error——穿过 C ABI 就是进程终止。这里做非抛转换：非法序列
// 退回系统 ACP（path 的窄字符构造不抛），最差得到一个打不开的路径。
std::filesystem::path pathFromUtf8(const std::string& s) {
    if (s.empty()) return {};
    const char* p = s.c_str();
#ifdef _WIN32
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, nullptr, 0);
    if (n > 0) {
        std::wstring w(static_cast<size_t>(n), L'\0');
        if (MultiByteToWideChar(CP_UTF8, 0, p, -1, w.data(), n) > 0) {
            w.resize(static_cast<size_t>(n - 1));
            return std::filesystem::path(w);
        }
    }
    return std::filesystem::path(p);   // 退回本机 ACP
#else
    return std::filesystem::path(p);   // POSIX：字节即路径，不校验 UTF-8
#endif
}

template <typename Writer>
bool writeFileAtomically(const std::string& path, Writer&& writer) {
    static std::atomic<uint64_t> sequence{0};
    const std::filesystem::path target = pathFromUtf8(path);
    if (target.empty()) return false;
#ifdef _WIN32
    const std::string tag = std::to_string(GetCurrentProcessId()) + "." +
                             std::to_string(sequence.fetch_add(1));
    std::filesystem::path temp = target;
    temp += ".tmp." + tag;
#else
    // 历史/列表文件可能保存带 query token 的完整 URL：临时文件从创建起就是
    // 0600，rename 后目标天然保持属主读写权限，不留下先写后 chmod 的窗口。
    // 若 PID 复用撞上旧进程崩溃遗留的同名临时文件（EEXIST），递增序号换新名
    // 重试，既不删来路不明的文件也不会永久写失败。
    std::filesystem::path temp;
    const std::string pid_tag = std::to_string(::getpid()) + ".";
    for (int try_i = 0; try_i < 32; ++try_i) {
        std::filesystem::path cand = target;
        cand += ".tmp." + pid_tag +
                std::to_string(sequence.fetch_add(1));
        const int fd = ::open(cand.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) {
            ::close(fd);
            temp = std::move(cand);
            break;
        }
        if (errno != EEXIST) return false;
    }
    if (temp.empty()) return false;
#endif
    std::ofstream output(temp, std::ios::binary | std::ios::trunc);
    if (!output || !writer(output)) {
        output.close();
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }
    output.flush();
    if (!output) {
        output.close();
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }
    output.close();
    if (!output) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }

#ifdef _WIN32
    // Windows Defender/搜索索引会在目标文件刚被替换时短暂持句柄（不给删除共享），
    // 密集替换同一目标文件时 MoveFileExW 间歇返回 ACCESS_DENIED(5) 或
    // SHARING_VIOLATION(32)。这类瞬时占用做短退避重试；非瞬时错误或重试耗尽才判失败。
    bool moved = false;
    for (int attempt = 0; attempt < 6; ++attempt) {
        if (MoveFileExW(temp.c_str(), target.c_str(),
                        MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        const DWORD err = GetLastError();
        const bool transient = (err == ERROR_ACCESS_DENIED ||
                                err == ERROR_SHARING_VIOLATION ||
                                err == ERROR_LOCK_VIOLATION);
        if (!transient || attempt == 5) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10 * (attempt + 1)));
    }
    if (!moved) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }
#else
    if (::rename(temp.c_str(), target.c_str()) != 0) {
        std::error_code ignored;
        std::filesystem::remove(temp, ignored);
        return false;
    }
#endif
    return true;
}

struct MediaEntry {
    std::string url;
    std::string title;  // 空 = 展示时回退 url 的 basename
};

struct MnpMediaListImpl {
    mutable std::mutex mu;
    std::vector<MediaEntry> items;
    int current = -1;
    int repeat = MNP_MEDIA_REPEAT_OFF;
    double position = 0.0;
};

MnpMediaListImpl* impl_of(MnpMediaList* list) {
    return reinterpret_cast<MnpMediaListImpl*>(list);
}

const MnpMediaListImpl* impl_of(const MnpMediaList* list) {
    return reinterpret_cast<const MnpMediaListImpl*>(list);
}

int copy_out(const std::string& s, char* buf, size_t cap) {
    if (!buf || cap == 0) return MNP_MEDIA_ERR_INVALID;
    const size_t n = s.size() < cap - 1 ? s.size() : cap - 1;
    std::memcpy(buf, s.data(), n);
    buf[n] = '\0';
    return static_cast<int>(n);
}

bool valid_url(const char* url) {
    return url && url[0] != '\0';
}

std::string base_name(const std::string& path) {
    const size_t pos = path.find_last_of("/\\");
    return pos == std::string::npos ? path : path.substr(pos + 1);
}

// 当前项身份由调用方按下标映射同步维护（move/sort/shuffle 都生成旧→新
// 排列）；重复 URL 列表不能用 URL find_if 反查，否则会串到第一条同名项。
bool parse_int_full(const std::string& s, int& out) {
    if (s.empty()) return false;
    // 仅允许可选 '-' 后跟纯 ASCII 数字（允许合法值 current=-1），拒绝前导空白与 '+'。
    size_t i = (s[0] == '-') ? 1 : 0;
    if (i >= s.size()) return false;
    for (; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
    }
    errno = 0;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (end == s.c_str() || *end != '\0' || errno == ERANGE ||
        v < INT_MIN || v > INT_MAX) {
        return false;
    }
    out = static_cast<int>(v);
    return true;
}

// 解析 V2 位置行附带的 LRU touch 序号（纯正整数，无符号/空白）。
bool parse_history_touch(const std::string& s, long long& out) {
    if (s.empty()) return false;
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    errno = 0;
    char* end = nullptr;
    const long long v = std::strtoll(s.c_str(), &end, 10);
    if (errno == ERANGE || end == s.c_str() || *end != '\0' || v < 1) {
        return false;
    }
    out = v;
    return true;
}

std::string trim_cr(std::string s) {
    if (!s.empty() && s.back() == '\r') s.pop_back();
    return s;
}

// 解析历史位置行：必须整串是合法数字（拒绝尾随垃圾如 "42.5abc"、"12 34"），
// 前/尾随空白容忍。成功填 out 返 true；无法解析返 false（按无历史回退）。
bool parse_history_position(const std::string& line, double& out) {
    size_t b = 0;
    size_t e = line.size();
    while (b < e && std::isspace(static_cast<unsigned char>(line[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(line[e - 1]))) --e;
    if (b == e) return false;
    const char* start = line.c_str() + b;
    char* end = nullptr;
    const double v = std::strtod(start, &end);
    if (end == start) return false;                 // 开头无数字
    while (*end != '\0' && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end != '\0') return false;                 // 尾随垃圾
    if (!std::isfinite(v)) return false;
    out = v;
    return true;
}

// 去掉行首尾空白（含制表符与行尾 CR）。真实清单里常见缩进，缩进不能算进路径。
std::string trim_space(const std::string& s) {
    size_t b = 0;
    size_t e = s.size();
    while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r')) ++b;
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r')) --e;
    return s.substr(b, e - b);
}

// 单行条目本身就是网络/URL 地址时，不按"相对清单目录"解析。
// 与 mnp_open_policy.h::inputPathIsNetwork 同一份 10 前缀（http/https/
// rtsp/rtp/udp/rtmp/rtmps/mms/mmst/mmsh，大小写不敏感）+ file://。
// 旧表是手抄 7 前缀且大小写敏感：rtmp:// rtmps:// mmst:// mmsh:// 条目和大写
// HTTP:// / RTSP:// 会被当相对路径拼上清单目录（build\rtmp://...），URL 直接坏掉；
// 纯 URL 清单（无 #EXTM3U 头）首行 rtmp:// 时 looks_like_playlist 也判否。
bool has_url_scheme(const std::string& s) {
    return jishi::media::inputPathIsNetwork(s) ||
           jishi::media::open_policy_detail::startsWithNoCase(s, "file://");
}

// #EXTINF 的标题在第一个**引号外**逗号之后：tvg-id="a,b" 里的逗号不是分隔符。
std::string extinf_title(const std::string& line) {
    bool quoted = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char c = line[i];
        if (c == '"') {
            quoted = !quoted;
        } else if (c == ',' && !quoted) {
            return line.substr(i + 1);
        }
    }
    return std::string();
}

// 清单规模上限：超限整体拒绝（不静默截断），避免把任意大文本/二进制噪声
// 当作清单吃进列表。取值只挡异常输入，远高于真实 IPTV 清单。
constexpr std::uintmax_t kPlaylistMaxBytes = 16u * 1024u * 1024u;  // 16 MiB
constexpr size_t kPlaylistMaxLineBytes = 8u * 1024u;               // 8 KiB
constexpr size_t kPlaylistMaxEntries = 100000u;                    // 10 万条

enum class ParseStatus {
    Ok,
    IoError,         // 打不开 / 读失败
    FileTooLarge,    // 清单文件超过 kPlaylistMaxBytes
    LineTooLong,     // 单行超过 kPlaylistMaxLineBytes
    TooManyEntries,  // 条目数超过 kPlaylistMaxEntries
};

// 控制字符（除制表符）说明这是二进制内容，不是清单条目。
bool has_control_char(const std::string& s) {
    for (unsigned char c : s) {
        if (c < 0x20 && c != '\t') return true;
    }
    return false;
}

// 解析 m3u/m3u8/纯文本清单：每行一个地址；#EXTINF 标题；相对路径按清单目录解析。
// 扩展名不参与判定——能不能当清单看由调用方（mnp_media_is_playlist_file）按内容决定。
ParseStatus parse_playlist_file(const char* path, std::vector<MediaEntry>* out) {
    if (!path || !path[0] || !out) return ParseStatus::IoError;
    const std::filesystem::path list_path = pathFromUtf8(path);

    std::error_code ec;
    const std::uintmax_t bytes = std::filesystem::file_size(list_path, ec);
    if (!ec && bytes > kPlaylistMaxBytes) return ParseStatus::FileTooLarge;

    std::ifstream f(list_path, std::ios::binary);
    if (!f) return ParseStatus::IoError;

    const std::filesystem::path base = list_path.parent_path();
    std::string raw;
    std::string pending_title;
    while (std::getline(f, raw)) {
        if (raw.size() > kPlaylistMaxLineBytes) return ParseStatus::LineTooLong;
        std::string line = trim_space(raw);
        if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) {
            line = trim_space(line.substr(3));   // UTF-8 BOM
        }
        if (line.empty()) continue;
        if (line.rfind("#EXTINF", 0) == 0) {
            pending_title = trim_space(extinf_title(line));
            continue;
        }
        if (line[0] == '#') continue;   // #EXTM3U / #EXTVLCOPT / 普通注释
        if (has_control_char(line)) continue;   // 二进制噪声不当作条目
        if (out->size() >= kPlaylistMaxEntries) return ParseStatus::TooManyEntries;
        if (has_url_scheme(line)) {
            out->push_back({line, pending_title});
        } else {
            std::filesystem::path entry = pathFromUtf8(line);
            if (entry.is_relative() && !base.empty()) entry = base / entry;
            out->push_back({entry.u8string(), pending_title});
        }
        pending_title.clear();
    }
    if (!f.eof() && f.fail()) return ParseStatus::IoError;
    return ParseStatus::Ok;
}

// 解析状态 → 公开错误码：IO 失败与"超限拒收"分开，宿主日志能给出确定原因。
int parse_status_error(ParseStatus st) {
    switch (st) {
        case ParseStatus::Ok: return MNP_MEDIA_OK;
        case ParseStatus::IoError: return MNP_MEDIA_ERR_IO;
        default: return MNP_MEDIA_ERR_LIMIT;
    }
}

// 读文件头部按行判定"内容像不像清单"（扩展名完全不看）：
//   - 出现 #EXTM3U / #EXTINF 标记 ⇒ 是清单；
//   - 整份头部是纯文本、且至少有一行是受支持的 URL ⇒ 是清单；
//   - 第一行实质内容既不是标记也不是 URL ⇒ 不是清单（二进制媒体首行含控制字符、
//     .srt 首行是序号，都会在这里判负）。
bool looks_like_playlist(const std::string& path) {
    std::ifstream f(pathFromUtf8(path), std::ios::binary);
    if (!f) return false;
    std::string head(65536, '\0');
    f.read(&head[0], static_cast<std::streamsize>(head.size()));
    head.resize(static_cast<size_t>(f.gcount()));
    if (head.empty()) return false;

    bool has_url = false;
    size_t pos = 0;
    while (pos < head.size()) {
        size_t nl = head.find('\n', pos);
        const size_t end = (nl == std::string::npos) ? head.size() : nl;
        std::string line = trim_space(head.substr(pos, end - pos));
        pos = (nl == std::string::npos) ? head.size() : nl + 1;
        if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) {
            line = trim_space(line.substr(3));
        }
        if (line.empty()) continue;
        if (line.rfind("#EXTM3U", 0) == 0 || line.rfind("#EXTINF", 0) == 0) {
            return true;
        }
        if (line[0] == '#') continue;
        for (unsigned char c : line) {
            if (c < 0x20 && c != '\t') return false;   // 二进制 ⇒ 不是清单
        }
        if (!has_url_scheme(line)) return false;       // 首行实质内容不是地址
        has_url = true;
    }
    return has_url;
}

}  // namespace

namespace {

struct MnpMediaHistoryImpl {
    mutable std::mutex mu;    // 只保护内存字段，磁盘 I/O 期间不持有
    std::mutex io_mu;         // 串行化本历史对象的磁盘写/删，锁序恒为 io_mu -> mu
    std::string path;         // 创建后不变
    std::string url;
    double pos = 0.0;
    // 【V2 按文件位置表】url → (位置秒, 最近触碰序号)；LRU 上限淘汰最旧条目。
    // 与 latest（"最后一条"）并存：set 同时写两处，position_* 只动表。
    struct PosEntry {
        double pos = 0.0;
        long long touch = 0;
    };
    std::map<std::string, PosEntry> positions;
    static constexpr size_t kMaxPositions = 512;
    uint64_t seq = 0;         // 每次 set/clear 递增；用于判断 I/O 期间是否有更新快照
    bool disk_dirty = false;  // 内存快照尚未提交到磁盘
    bool pending_remove = false;  // 最新待落盘动作是删除历史文件（clear）
};

// 把当前最新内存快照串行提交到磁盘（锁外执行 I/O，仅持 io_mu 串行化本对象的写者）。
// 已落盘的调用立即返回；并发后到的旧请求不会把新快照或 clear 结果写回磁盘。
// 注意：必须放在匿名命名空间（C++ 链接）而非 extern "C" 块内，MSVC /EHsc 假定
// extern "C" 函数不抛 C++ 异常，带非平凡局部对象时异常穿过该栈帧会 fast-fail。
int persistHistoryLatest(MnpMediaHistoryImpl* im) {
    try {
        std::lock_guard<std::mutex> iolk(im->io_mu);

        std::string snap_url, snap_path;
        double snap_pos = 0.0;
        uint64_t snap_seq = 0;
        bool snap_remove = false;
        std::map<std::string, MnpMediaHistoryImpl::PosEntry> snap_positions;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            if (!im->disk_dirty) {
                return MNP_MEDIA_OK;   // 前一个写者已把不旧于本请求的快照写到磁盘
            }
            snap_url = im->url;
            snap_pos = im->pos;
            snap_seq = im->seq;
            snap_remove = im->pending_remove;
            snap_path = im->path;
            snap_positions = im->positions;
        }

        bool ok = false;
        if (snap_remove) {
            // clear 删文件同样可能撞上瞬时文件锁，短退避重试；文件本就不存在算成功。
            for (int attempt = 0; attempt < 6; ++attempt) {
                std::error_code ec;
                std::filesystem::remove(pathFromUtf8(snap_path), ec);
                if (!ec || ec == std::errc::no_such_file_or_directory) {
                    ok = true;
                    break;
                }
                if (ec != std::errc::permission_denied &&
                    ec != std::errc::resource_unavailable_try_again &&
                    ec != std::errc::device_or_resource_busy) {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10 * (attempt + 1)));
            }
        } else {
            ok = writeFileAtomically(snap_path, [&](std::ostream& f) {
                // 前三行与 V1 同构（position= / latest_url），第 4 行起是
                // positions=N 与 N 对 "url\npos\n"，create 读取共用 V1 解析前缀。
                f << "MNP_HISTORY_V2\n";
                char pbuf[64];
                std::snprintf(pbuf, sizeof(pbuf), "%.6f", snap_pos);
                f << "position=" << pbuf << "\n";
                f << snap_url << "\n";
                f << "positions=" << snap_positions.size() << "\n";
                for (const auto& kv : snap_positions) {
                    f << kv.first << "\n";
                    std::snprintf(pbuf, sizeof(pbuf), "%.6f", kv.second.pos);
                    // 附带 touch 序号跨重启保持 LRU 新旧顺序；无 "\t<touch>" 的旧
                    // V2 位置行由 create 按行序回退解析，向下兼容。
                    f << pbuf << "\t" << kv.second.touch << "\n";
                }
                return static_cast<bool>(f);
            });
        }

        if (!ok) return MNP_MEDIA_ERR_IO;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            // 只有期间没有更新写入时才清 dirty；否则排在后面的写者接着提交更新快照。
            if (im->seq == snap_seq) im->disk_dirty = false;
        }
        return MNP_MEDIA_OK;
    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

struct MnpMediaCoordinatorImpl {
    MnpMediaList* list = nullptr;
    MnpMediaPlayFn play = nullptr;
    void* user = nullptr;
};

// 协调器取 URL 的栈缓冲（留 1 字节 '\0'）。URL 超出可写长度时直接报错，
// 不能交给 copy_out 静默截断后再把半截地址喂给播放回调。
constexpr size_t kCoordUrlBuf = 65536;

int coord_play_index(MnpMediaCoordinatorImpl* c, int index) {
    if (!c || !c->list || !c->play) return MNP_MEDIA_ERR_INVALID;
    std::string entry_url;
    {
        auto* im = impl_of(c->list);
        std::lock_guard<std::mutex> lk(im->mu);
        if (index < 0 || index >= static_cast<int>(im->items.size())) {
            return MNP_MEDIA_ERR_STATE;
        }
        entry_url = im->items[index].url;
        if (entry_url.size() >= kCoordUrlBuf) {
            return MNP_MEDIA_ERR_STATE;
        }
    }
    char url[kCoordUrlBuf];
    std::memcpy(url, entry_url.data(), entry_url.size());
    url[entry_url.size()] = '\0';
    return c->play(c->user, url);
}

int coord_advance(MnpMediaCoordinator* c, int delta) {
    auto* im = reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
    if (!im || !im->list || !im->play) return MNP_MEDIA_ERR_INVALID;
    const int idx = (delta >= 0) ? mnp_media_next(im->list)
                                 : mnp_media_prev(im->list);
    if (idx < 0) return idx;  // 没有下一项
    if (coord_play_index(im, idx) != 0) {
        return MNP_MEDIA_ERR_STATE;
    }
    return idx;
}

}  // namespace

extern "C" {

int mnp_media_version(void) {
    return MNP_MEDIA_ABI_VERSION;
}

MnpMediaList* mnp_media_create(void) {
    // 【复审修复】C ABI 边界：分配失败不能把 bad_alloc 抛给宿主
    try {
        return reinterpret_cast<MnpMediaList*>(new MnpMediaListImpl());
    } catch (...) {
        return nullptr;
    }
}

void mnp_media_destroy(MnpMediaList* list) {
    delete impl_of(list);
}

int mnp_media_add(MnpMediaList* list, const char* url) {
    return mnp_media_add_titled(list, url, nullptr);
}

int mnp_media_add_titled(MnpMediaList* list, const char* url,
                         const char* title) {
    try {
        if (!list || !valid_url(url)) return MNP_MEDIA_ERR_INVALID;
        // 行式持久化格式不支持内嵌换行/回车：与 history_set 写侧拦截同口径，
        // 早失败，避免条目入列后到 SAVE 才报 ERR_STATE 且不指向哪一条。
        const std::string u = url;
        const std::string t = title ? std::string(title) : std::string();
        if (u.find('\n') != std::string::npos || u.find('\r') != std::string::npos ||
            t.find('\n') != std::string::npos || t.find('\r') != std::string::npos) {
            return MNP_MEDIA_ERR_STATE;
        }
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        // 写侧上限与解析器 kPlaylistMaxEntries 对齐：满 10 万条拒绝追加，避免
        // "能写进去但读不回来"的持久化裂缝。
        if (im->items.size() >= kPlaylistMaxEntries) return MNP_MEDIA_ERR_STATE;
        im->items.push_back({u, t});
        return static_cast<int>(im->items.size() - 1);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_load_m3u(MnpMediaList* list, const char* path) {
    try {
        if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
        std::vector<MediaEntry> added;
        const ParseStatus st = parse_playlist_file(path, &added);
        if (st != ParseStatus::Ok) return parse_status_error(st);

        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        size_t valid = 0;
        for (const auto& e : added) {
            if (!e.url.empty()) ++valid;
        }
        if (valid > kPlaylistMaxEntries - im->items.size()) {
            return MNP_MEDIA_ERR_LIMIT;   // 整体拒收，不改内存
        }
        if (valid > 0) {
            im->items.reserve(im->items.size() + valid);
            for (auto& e : added) {
                if (!e.url.empty()) im->items.push_back(std::move(e));
            }
        }
        return static_cast<int>(valid);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_is_playlist_file(const char* path) {
    try {
        if (!path || !path[0]) return 0;
        const std::string p(path);
        // 网络清单（HLS/DASH/UDP/RTP/RTSP/MMS）不是本地 .m3u 播放列表：
        // 旧逻辑按扩展名把 http(s)://…/master.m3u8 判成本地清单，
        // mnp_media_load_m3u 用本地文件路径打开必然失败 → "No media file provided"。
        // URL 交给媒体层（AsyncPipeline 会先抓 master、再选 variant 给 lavf）。
        // 口径与解析侧 has_url_scheme 一致，不再只拒 http/https。
        if (has_url_scheme(p)) return 0;
        // 只看内容：扩展名不参与判定，.txt 与 .m3u 的判定结果必须一致。
        return looks_like_playlist(p) ? 1 : 0;

    } catch (...) {
        // OOM 时保守当作非播放列表（不抛出到 C ABI）
        return 0;
    }
}

int mnp_media_load_playlist_at(MnpMediaList* list, int index, const char* path) {
    try {
        if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
        std::vector<MediaEntry> added;
        const ParseStatus st = parse_playlist_file(path, &added);
        if (st != ParseStatus::Ok) return parse_status_error(st);
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        if (index < 0 || index > static_cast<int>(im->items.size())) {
            return MNP_MEDIA_ERR_RANGE;
        }
        std::vector<MediaEntry> valid;
        valid.reserve(added.size());
        for (auto& e : added) {
            if (!e.url.empty()) valid.push_back(std::move(e));
        }
        const int n = static_cast<int>(valid.size());
        if (n == 0) return 0;
        if (static_cast<size_t>(n) > kPlaylistMaxEntries - im->items.size()) {
            return MNP_MEDIA_ERR_LIMIT;   // 整体拒收，不改内存
        }
        im->items.insert(im->items.begin() + index,
                         std::make_move_iterator(valid.begin()),
                         std::make_move_iterator(valid.end()));
        if (im->current >= 0 && index <= im->current) {
            im->current += n;   // 保持当前项身份
        }
        return n;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

// 带标题插入（运行时管理命令用）：与 insert 同位置语义，标题可空。
int mnp_media_insert_titled(MnpMediaList* list, int index, const char* url,
                            const char* title) {
    try {
        if (!list || !valid_url(url)) return MNP_MEDIA_ERR_INVALID;
        const std::string u = url;
        const std::string t = title ? std::string(title) : std::string();
        if (u.find('\n') != std::string::npos || u.find('\r') != std::string::npos ||
            t.find('\n') != std::string::npos || t.find('\r') != std::string::npos) {
            return MNP_MEDIA_ERR_STATE;
        }
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        if (index < 0 || index > static_cast<int>(im->items.size())) {
            return MNP_MEDIA_ERR_RANGE;
        }
        if (im->items.size() >= kPlaylistMaxEntries) return MNP_MEDIA_ERR_STATE;
        im->items.insert(im->items.begin() + index, MediaEntry{u, t});
        if (im->current >= 0 && index <= im->current) {
            ++im->current;
        }
        return index;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_insert(MnpMediaList* list, int index, const char* url) {
    try {
        if (!list || !valid_url(url)) return MNP_MEDIA_ERR_INVALID;
        const std::string u = url;
        if (u.find('\n') != std::string::npos || u.find('\r') != std::string::npos) {
            return MNP_MEDIA_ERR_STATE;
        }
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        if (index < 0 || index > static_cast<int>(im->items.size())) {
            return MNP_MEDIA_ERR_RANGE;
        }
        // 插入同样让条数 +1：满 10 万条拒绝，口径与追加一致。
        if (im->items.size() >= kPlaylistMaxEntries) return MNP_MEDIA_ERR_STATE;
        im->items.insert(im->items.begin() + index, MediaEntry{u, {}});
        if (im->current >= 0 && index <= im->current) {
            ++im->current;  // 保持原当前项身份
        }
        return index;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_remove(MnpMediaList* list, int index) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index >= static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    im->items.erase(im->items.begin() + index);
    if (im->current >= 0) {
        if (index < im->current) {
            --im->current;
        } else if (index == im->current) {
            im->position = 0.0;
            if (im->items.empty()) {
                im->current = -1;
            } else {
                im->current = std::min(index, static_cast<int>(im->items.size()) - 1);
            }
        }
    }
    return MNP_MEDIA_OK;
}

int mnp_media_clear(MnpMediaList* list) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    im->items.clear();
    im->current = -1;
    im->position = 0.0;
    return MNP_MEDIA_OK;
}

int mnp_media_count(const MnpMediaList* list) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    return static_cast<int>(im->items.size());
}

int mnp_media_get(const MnpMediaList* list, int index,
                  char* buf, size_t cap) {
    if (!list || !buf || cap == 0) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index >= static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    return copy_out(im->items[index].url, buf, cap);
}

int mnp_media_get_title(const MnpMediaList* list, int index,
                        char* buf, size_t cap) {
    try {
        if (!list || !buf || cap == 0) return MNP_MEDIA_ERR_INVALID;
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        if (index < 0 || index >= static_cast<int>(im->items.size())) {
            return MNP_MEDIA_ERR_RANGE;
        }
        const MediaEntry& e = im->items[index];
        return copy_out(e.title.empty() ? base_name(e.url) : e.title, buf, cap);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_current(const MnpMediaList* list) {
    if (!list) return -1;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    return im->current;
}

int mnp_media_set_current(MnpMediaList* list, int index) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index >= static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    if (index != im->current) {
        im->position = 0.0;
    }
    im->current = index;
    return MNP_MEDIA_OK;
}

int mnp_media_next(MnpMediaList* list) {
    if (!list) return -1;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    const int n = static_cast<int>(im->items.size());
    if (n == 0) return -1;
    if (im->current < 0) {
        im->current = 0;
        im->position = 0.0;
        return im->current;
    }
    if (im->current + 1 < n) {
        ++im->current;
        im->position = 0.0;
        return im->current;
    }
    if (im->repeat == MNP_MEDIA_REPEAT_LIST) {
        im->current = 0;
        im->position = 0.0;
        return im->current;
    }
    return -1;
}

int mnp_media_prev(MnpMediaList* list) {
    if (!list) return -1;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    const int n = static_cast<int>(im->items.size());
    if (n == 0) return -1;
    if (im->current < 0) {
        im->current = n - 1;
        im->position = 0.0;
        return im->current;
    }
    if (im->current > 0) {
        --im->current;
        im->position = 0.0;
        return im->current;
    }
    if (im->repeat == MNP_MEDIA_REPEAT_LIST) {
        im->current = n - 1;
        im->position = 0.0;
        return im->current;
    }
    return -1;
}

int mnp_media_move(MnpMediaList* list, int from, int to) {
    try {
        if (!list) return MNP_MEDIA_ERR_INVALID;
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        const int n = static_cast<int>(im->items.size());
        if (from < 0 || from >= n || to < 0 || to >= n) {
            return MNP_MEDIA_ERR_RANGE;
        }
        if (from == to) return MNP_MEDIA_OK;
        // 当前项身份按下标精确换算：重复 URL 用字符串查找会指到第一条同名项。
        const int old_cur = im->current;
        MediaEntry item = im->items[from];
        im->items.erase(im->items.begin() + from);
        im->items.insert(im->items.begin() + to, std::move(item));
        if (old_cur >= 0) {
            if (old_cur == from) {
                im->current = to;
            } else {
                int c = old_cur;
                if (from < old_cur) --c;   // 删除前移一位
                if (to <= c) ++c;          // 插入点在其前再后移一位
                im->current = c;
            }
        }
        return MNP_MEDIA_OK;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_sort(MnpMediaList* list) {
    try {
        if (!list) return MNP_MEDIA_ERR_INVALID;
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        const int old_cur = im->current;
        const size_t n = im->items.size();
        std::vector<size_t> order(n);
        for (size_t i = 0; i < n; ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(),
                         [&](size_t a, size_t b) {
                             return im->items[a].url < im->items[b].url;
                         });
        std::vector<MediaEntry> next_items;
        next_items.reserve(n);
        std::vector<int> new_pos(n, -1);
        for (size_t i = 0; i < n; ++i) {
            new_pos[order[i]] = static_cast<int>(i);
            next_items.push_back(std::move(im->items[order[i]]));
        }
        im->items.swap(next_items);
        if (old_cur >= 0 && static_cast<size_t>(old_cur) < n) {
            im->current = new_pos[static_cast<size_t>(old_cur)];
        }
        return MNP_MEDIA_OK;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_shuffle(MnpMediaList* list, unsigned int seed) {
    try {
        if (!list) return MNP_MEDIA_ERR_INVALID;
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        const int old_cur = im->current;
        const size_t n = im->items.size();
        std::vector<size_t> order(n);
        for (size_t i = 0; i < n; ++i) order[i] = i;
        std::mt19937 rng(seed);
        std::shuffle(order.begin(), order.end(), rng);
        std::vector<MediaEntry> next_items;
        next_items.reserve(n);
        std::vector<int> new_pos(n, -1);
        for (size_t i = 0; i < n; ++i) {
            new_pos[order[i]] = static_cast<int>(i);
            next_items.push_back(std::move(im->items[order[i]]));
        }
        im->items.swap(next_items);
        if (old_cur >= 0 && static_cast<size_t>(old_cur) < n) {
            im->current = new_pos[static_cast<size_t>(old_cur)];
        }
        return MNP_MEDIA_OK;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_set_repeat(MnpMediaList* list, int mode) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    if (mode != MNP_MEDIA_REPEAT_OFF && mode != MNP_MEDIA_REPEAT_LIST &&
        mode != MNP_MEDIA_REPEAT_ONE) {
        return MNP_MEDIA_ERR_RANGE;
    }
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    im->repeat = mode;
    return MNP_MEDIA_OK;
}

int mnp_media_get_repeat(const MnpMediaList* list) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    return im->repeat;
}

int mnp_media_set_position(MnpMediaList* list, double seconds) {
    if (!list || !std::isfinite(seconds)) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    im->position = seconds > 0.0 ? seconds : 0.0;
    return MNP_MEDIA_OK;
}

double mnp_media_position(const MnpMediaList* list) {
    if (!list) return 0.0;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    return im->position;
}

int mnp_media_save(MnpMediaList* list, const char* path) {
    try {
        if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
        auto* im = impl_of(list);
        std::vector<MediaEntry> items;
        int current = -1;
        double pos = 0.0;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            items = im->items;
            current = im->current;
            pos = im->position;
        }
        for (const auto& e : items) {
            if (e.url.find('\n') != std::string::npos ||
                e.url.find('\r') != std::string::npos ||
                e.title.find('\n') != std::string::npos ||
                e.title.find('\r') != std::string::npos) {
                return MNP_MEDIA_ERR_STATE;  // 文本格式不支持换行
            }
        }
        const bool ok = writeFileAtomically(path, [&](std::ostream& f) {
            f << "MNP_MEDIA_V2\n";
            f << "current=" << current << "\n";
            char pbuf[64];
            std::snprintf(pbuf, sizeof(pbuf), "%.6f", pos);
            f << "position=" << pbuf << "\n";
            for (const auto& e : items) {
                f << e.url << "\n" << e.title << "\n";
            }
            return static_cast<bool>(f);
        });
        return ok ? MNP_MEDIA_OK : MNP_MEDIA_ERR_IO;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_load(MnpMediaList* list, const char* path) {
    try {
        if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
        const std::filesystem::path file_path = pathFromUtf8(path);
        std::error_code ec;
        const std::uintmax_t fbytes = std::filesystem::file_size(file_path, ec);
        if (!ec && fbytes > kPlaylistMaxBytes) return MNP_MEDIA_ERR_LIMIT;
        std::ifstream f(file_path, std::ios::binary);
        if (!f) return MNP_MEDIA_ERR_IO;
        // 流式累计字节上限读取：不依赖 file_size 一定成功（FIFO/特殊文件会失败），
        // 也绝不先用 getline 把无换行的超大行整行进内存再查长度。最多读入
        // kPlaylistMaxBytes + 1 块缓冲大小，超出立即判 LIMIT。
        std::string raw;
        raw.reserve(std::min<size_t>((size_t)kPlaylistMaxBytes + 1, 65536));
        char chunk[16384];
        const size_t max_bytes = static_cast<size_t>(kPlaylistMaxBytes);
        while (raw.size() <= max_bytes) {
            f.read(chunk, sizeof(chunk));
            const std::streamsize got = f.gcount();
            if (got <= 0) break;
            raw.append(chunk, static_cast<size_t>(got));
            if (raw.size() > max_bytes) return MNP_MEDIA_ERR_LIMIT;
        }
        if (!f.eof() && f.fail()) return MNP_MEDIA_ERR_IO;
        std::istringstream ss(raw);
        std::string header;
        std::getline(ss, header);
        if (header.size() > kPlaylistMaxLineBytes) return MNP_MEDIA_ERR_LIMIT;
        header = trim_cr(header);
        const bool v2 = (header == "MNP_MEDIA_V2");
        if (!v2 && header != "MNP_MEDIA_V1") {
            return MNP_MEDIA_ERR_STATE;
        }
        std::string cur_line, pos_line;
        if (!std::getline(ss, cur_line) || !std::getline(ss, pos_line)) {
            return MNP_MEDIA_ERR_STATE;
        }
        if (cur_line.size() > kPlaylistMaxLineBytes ||
            pos_line.size() > kPlaylistMaxLineBytes) {
            return MNP_MEDIA_ERR_LIMIT;
        }
        cur_line = trim_cr(cur_line);
        pos_line = trim_cr(pos_line);
        if (cur_line.rfind("current=", 0) != 0 || pos_line.rfind("position=", 0) != 0) {
            return MNP_MEDIA_ERR_STATE;
        }
        int current = -1;
        double pos = 0.0;
        // 完整串数字校验：拒绝 current=1garbage / position=3.25xyz 这类脏后缀。
        if (!parse_int_full(cur_line.substr(8), current)) {
            return MNP_MEDIA_ERR_STATE;
        }
        if (!parse_history_position(pos_line.substr(9), pos)) {
            return MNP_MEDIA_ERR_STATE;
        }
        std::vector<MediaEntry> items;
        std::string line;
        while (std::getline(ss, line)) {
            if (line.size() > kPlaylistMaxLineBytes) return MNP_MEDIA_ERR_LIMIT;
            line = trim_cr(line);
            if (!v2) {
                if (!line.empty()) {
                    if (items.size() >= kPlaylistMaxEntries) return MNP_MEDIA_ERR_LIMIT;
                    items.push_back({line, {}});
                }
                continue;
            }
            // V2 成对：URL 行 + 标题行。URL 行为空时也要把成对标题行读掉，
            // 否则标题行被当成下一条 URL、后续条目整体串位；成对标题缺失即文件结束。
            std::string title;
            if (!std::getline(ss, title)) break;
            if (title.size() > kPlaylistMaxLineBytes) return MNP_MEDIA_ERR_LIMIT;
            title = trim_cr(title);
            if (!line.empty()) {
                if (items.size() >= kPlaylistMaxEntries) return MNP_MEDIA_ERR_LIMIT;
                items.push_back({line, title});
            }
        }
        if (!ss.eof() && ss.fail()) return MNP_MEDIA_ERR_IO;
        if (current < 0 || current >= static_cast<int>(items.size())) {
            current = -1;
        }
        if (pos < 0.0 || !std::isfinite(pos)) pos = 0.0;
        auto* im = impl_of(list);
        std::lock_guard<std::mutex> lk(im->mu);
        im->items = std::move(items);
        im->current = current;
        im->position = pos;
        return MNP_MEDIA_OK;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

// ── 媒体层历史/续播 ──
MnpMediaHistory* mnp_media_history_create(const char* path) {
    if (!path || !path[0]) return nullptr;
    try {
    auto* h = new MnpMediaHistoryImpl();
    h->path = path;
    std::ifstream f(pathFromUtf8(path), std::ios::binary);
    if (f) {
        std::string header, pos_line, url;
        std::getline(f, header);
        header = trim_cr(header);
        const bool v2 = (header == "MNP_HISTORY_V2");
        std::getline(f, pos_line);
        std::getline(f, url);
        pos_line = trim_cr(pos_line);
        url = trim_cr(url);
        // V1 线格式兼容两种位置行：带 `position=` 前缀（新写法）与裸数字（旧文件）；
        // 两种都走完整串校验，坏格式按"没有历史"处理，不阻断播放。
        std::string body = pos_line;
        if (pos_line.rfind("position=", 0) == 0) body = pos_line.substr(9);
        double pos = 0.0;
        const bool pos_ok = (header == "MNP_HISTORY_V1" || v2) &&
                            parse_history_position(body, pos);
        // V1 要求 latest_url 非空；V2 允许 latest 为空——自然播完清掉 latest 后，
        // 位置表仍须完整恢复，因此 latest 解析与 positions 解析解耦。
        const bool latest_ok = pos_ok && !url.empty();
        if (v2) {
            // V2 前三行与 V1 同构（position= / latest_url），第 4 行起是
            // positions=N 与 N 对 "url\npos[\ttouch]\n"。latest 也登记进位置表
            // （已存在时以位置表条目及其 touch 为准）。
            std::string count_line;
            if (std::getline(f, count_line)) {
                count_line = trim_cr(count_line);
                int n = 0;
                if (count_line.rfind("positions=", 0) == 0 &&
                    parse_int_full(count_line.substr(10), n) && n >= 0 &&
                    n <= (long long)MnpMediaHistoryImpl::kMaxPositions) {
                    std::string u2, p2;
                    for (long long i = 0; i < n && std::getline(f, u2) &&
                                         std::getline(f, p2); ++i) {
                        u2 = trim_cr(u2);
                        p2 = trim_cr(p2);
                        double pp = 0.0;
                        long long tc = i + 2;  // 旧 V2 无 touch 字段时按行序回退
                        if (u2.empty()) continue;
                        if (!parse_history_position(p2, pp)) {
                            const size_t tab = p2.find('\t');
                            if (tab == std::string::npos ||
                                !parse_history_position(p2.substr(0, tab), pp) ||
                                !parse_history_touch(p2.substr(tab + 1), tc)) {
                                continue;
                            }
                        }
                        h->positions[u2] = {pp > 0.0 ? pp : 0.0, tc};
                    }
                }
            }
            if (latest_ok) {
                h->pos = pos > 0.0 ? pos : 0.0;
                h->url = url;
                if (h->positions.find(url) == h->positions.end()) {
                    h->positions[url] = {h->pos, 1};
                }
            }
            // 把 seq 初始化为已加载的最大 touch：重启后首次 set/position_set 的
            // ++seq 必然大于所有旧条目，不会被 LRU 当成最旧条目优先淘汰。
            long long max_touch = 0;
            for (const auto& kv : h->positions) {
                if (kv.second.touch > max_touch) max_touch = kv.second.touch;
            }
            h->seq = static_cast<uint64_t>(max_touch);
        } else if (latest_ok) {
            h->pos = pos > 0.0 ? pos : 0.0;
            h->url = url;
            // V1 迁移：最后一条带有效位置 ⇒ 进位置表，旧文件升级不丢续播。
            if (h->pos > 0.0) {
                h->positions[url] = {h->pos, 1};
                h->seq = 1;
            }
        }
    }
    return reinterpret_cast<MnpMediaHistory*>(h);
    } catch (...) {
        return nullptr;
    }
}

void mnp_media_history_destroy(MnpMediaHistory* h) {
    delete reinterpret_cast<MnpMediaHistoryImpl*>(h);
}

int mnp_media_history_set(MnpMediaHistory* h, const char* url,
                          double seconds) {
    try {
        if (!h || !url || !url[0] || !std::isfinite(seconds)) return MNP_MEDIA_ERR_INVALID;
        // 线格式（MNP_HISTORY_V1，一行一条）不支持换行/回车：与播放列表保存同口径
        // 在写侧拦截，避免 url 内嵌 \n/\r 把历史文件拆行、重开后读到截断残段。
        const std::string u = url;
        if (u.find('\n') != std::string::npos ||
            u.find('\r') != std::string::npos) {
            return MNP_MEDIA_ERR_STATE;
        }
        auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
        const double pos = seconds > 0.0 ? seconds : 0.0;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            im->url = u;
            im->pos = pos;
            // 按文件位置表同步登记（LRU 淘汰超限最旧条目）
            im->positions[u] = {pos, (long long)(++im->seq)};
            while (im->positions.size() > MnpMediaHistoryImpl::kMaxPositions) {
                auto oldest = im->positions.begin();
                for (auto it = im->positions.begin();
                     it != im->positions.end(); ++it) {
                    if (it->second.touch < oldest->second.touch) oldest = it;
                }
                im->positions.erase(oldest);
            }
            im->pending_remove = false;
            im->disk_dirty = true;
            ++im->seq;
        }
        // 测试/门禁进程禁止落盘（与 stopSessionRuntime 的开关同义）：历史存的是
        // 带查询串的完整地址，e2e 每开一个流就会把它写进真实历史文件。内存态
        // 照旧更新，进程内 get 语义不变，只有"跨进程重开"看不到。
        if (mnp_env("MNP_NO_CONFIG_SAVE")) return MNP_MEDIA_OK;
        return persistHistoryLatest(im);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_history_get(MnpMediaHistory* h, char* url, size_t cap,
                          double* seconds) {
    if (!h || !url || cap == 0) return MNP_MEDIA_ERR_INVALID;
    auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
    std::lock_guard<std::mutex> lk(im->mu);
    if (im->url.empty()) return 0;
    const size_t n = im->url.size() < cap - 1 ? im->url.size() : cap - 1;
    std::memcpy(url, im->url.data(), n);
    url[n] = '\0';
    if (seconds) *seconds = im->pos;
    return 1;
}

int mnp_media_history_clear(MnpMediaHistory* h) {
    try {
        if (!h) return MNP_MEDIA_ERR_INVALID;
        auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
        {
            std::lock_guard<std::mutex> lk(im->mu);
            im->url.clear();
            im->pos = 0.0;
            im->positions.clear();   // clear = 清空全部按文件记忆
            im->pending_remove = true;
            im->disk_dirty = true;
            ++im->seq;
        }
        // 与 set 同口径：测试/门禁进程禁止删除真实用户历史文件（MNP_NO_CONFIG_SAVE），
        // 内存态已更新（get 归空、seq 前进防旧 set 复活），这里只跳过落盘。
        if (mnp_env("MNP_NO_CONFIG_SAVE")) return MNP_MEDIA_OK;
        // clear 也走 io_mu 串行落盘队列：不会被并发旧 set 快照“复活”到磁盘。
        return persistHistoryLatest(im);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

// ── 按文件位置表（V2）：每条 URL 独立记忆续播位置 ──

int mnp_media_history_position_set(MnpMediaHistory* h, const char* url,
                                   double seconds) {
    try {
        if (!h || !url || !url[0] || !std::isfinite(seconds)) {
            return MNP_MEDIA_ERR_INVALID;
        }
        const std::string u = url;
        if (u.find('\n') != std::string::npos ||
            u.find('\r') != std::string::npos) {
            return MNP_MEDIA_ERR_STATE;
        }
        auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
        const double pos = seconds > 0.0 ? seconds : 0.0;
        {
            std::lock_guard<std::mutex> lk(im->mu);
            im->positions[u] = {pos, (long long)(++im->seq)};
            while (im->positions.size() > MnpMediaHistoryImpl::kMaxPositions) {
                auto oldest = im->positions.begin();
                for (auto it = im->positions.begin();
                     it != im->positions.end(); ++it) {
                    if (it->second.touch < oldest->second.touch) oldest = it;
                }
                im->positions.erase(oldest);
            }
            im->disk_dirty = true;
            ++im->seq;
        }
        if (mnp_env("MNP_NO_CONFIG_SAVE")) return MNP_MEDIA_OK;
        return persistHistoryLatest(im);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_history_position_get(MnpMediaHistory* h, const char* url,
                                   double* seconds) {
    if (!h || !url || !url[0] || !seconds) return MNP_MEDIA_ERR_INVALID;
    auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
    std::lock_guard<std::mutex> lk(im->mu);
    auto it = im->positions.find(url);
    if (it == im->positions.end()) return 0;
    *seconds = it->second.pos;
    return 1;
}

int mnp_media_history_position_remove(MnpMediaHistory* h, const char* url) {
    try {
        if (!h || !url || !url[0]) return MNP_MEDIA_ERR_INVALID;
        auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
        {
            std::lock_guard<std::mutex> lk(im->mu);
            im->positions.erase(url);
            // 看完的若是"最后一条"，latest 一并清掉（旧语义：自然播完不续播）
            if (im->url == url) {
                im->url.clear();
                im->pos = 0.0;
            }
            // 表与 latest 都空 ⇒ 文件已无信息，按删除处理
            im->pending_remove = im->positions.empty() && im->url.empty();
            im->disk_dirty = true;
            ++im->seq;
        }
        if (mnp_env("MNP_NO_CONFIG_SAVE")) return MNP_MEDIA_OK;
        return persistHistoryLatest(im);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

// ── 媒体层协调器：列表决定下一条 URL，回调交给宿主/内核 ──
MnpMediaCoordinator* mnp_media_coordinator_create(
    MnpMediaList* list, MnpMediaPlayFn play, void* user) {
    if (!list || !play) return nullptr;
    try {
        auto* c = new MnpMediaCoordinatorImpl();
        c->list = list;
        c->play = play;
        c->user = user;
        return reinterpret_cast<MnpMediaCoordinator*>(c);
    } catch (...) {
        return nullptr;
    }
}

void mnp_media_coordinator_destroy(MnpMediaCoordinator* c) {
    delete reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
}

int mnp_media_coordinator_play_current(MnpMediaCoordinator* c) {
    try {
        auto* im = reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
        if (!im || !im->list || !im->play) return MNP_MEDIA_ERR_INVALID;
        int idx = mnp_media_current(im->list);
        if (idx < 0) {
            if (mnp_media_count(im->list) <= 0) return MNP_MEDIA_ERR_STATE;
            if (mnp_media_set_current(im->list, 0) != 0) return MNP_MEDIA_ERR_STATE;
            idx = 0;
        }
        return coord_play_index(im, idx);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_coordinator_next(MnpMediaCoordinator* c) {
    try {
        return coord_advance(c, +1);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_coordinator_prev(MnpMediaCoordinator* c) {
    try {
        return coord_advance(c, -1);

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

int mnp_media_coordinator_on_eof(MnpMediaCoordinator* c) {
    try {
        auto* im = reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
        if (!im || !im->list || !im->play) return MNP_MEDIA_ERR_INVALID;
        // repeat=ONE 的单曲重播只在 EOF 入口处理：显式 next/prev 始终按列表
        // 顺序/循环规则切歌；重播必须把 position 归零。
        int idx = -1;
        {
            auto* list_im = impl_of(im->list);
            std::lock_guard<std::mutex> lk(list_im->mu);
            const int n = static_cast<int>(list_im->items.size());
            if (list_im->repeat == MNP_MEDIA_REPEAT_ONE &&
                list_im->current >= 0 && list_im->current < n) {
                list_im->position = 0.0;
                idx = list_im->current;
            }
        }
        if (idx < 0) idx = mnp_media_next(im->list);
        if (idx < 0) return 0;  // 已到末尾：内核保持 EOF 状态
        if (coord_play_index(im, idx) != 0) return MNP_MEDIA_ERR_STATE;
        return 1;

    } catch (...) {
        return MNP_MEDIA_ERR_NOMEM;
    }
}

}  // extern "C"
