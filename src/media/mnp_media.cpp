// =====================================================================
// 【媒体层 v1】mnp_media：独立播放列表/媒体管理（不依赖内核）。
// 数据模型 + 持久化 + 当前项/恢复位置；线程安全（单锁）。
// =====================================================================
#include "media/mnp_media.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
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
            return std::filesystem::path(w);
        }
    }
    return std::filesystem::path(p);   // 退回本机 ACP
#else
    return std::filesystem::path(p);   // POSIX：字节即路径，不校验 UTF-8
#endif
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

// 排序/移动/随机后按 URL 找回当前项；找不到则置 -1。
void restore_current(MnpMediaListImpl& im, const std::string& want) {
    if (want.empty()) {
        im.current = -1;
        return;
    }
    auto it = std::find_if(im.items.begin(), im.items.end(),
                           [&](const MediaEntry& e) { return e.url == want; });
    im.current = (it == im.items.end())
                     ? -1
                     : static_cast<int>(it - im.items.begin());
    if (im.current < 0) im.position = 0.0;
}

std::string trim_cr(std::string s) {
    if (!s.empty() && s.back() == '\r') s.pop_back();
    return s;
}

std::string lower_copy(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
    }
    return s;
}

bool has_playlist_ext(const std::string& path) {
    const std::string low = lower_copy(path);
    auto ends = [&](const char* ext) {
        const size_t n = std::strlen(ext);
        return low.size() >= n && low.compare(low.size() - n, n, ext) == 0;
    };
    return ends(".m3u") || ends(".m3u8") || ends(".txt");
}

// 解析 m3u/m3u8/纯文本清单：每行一个地址；#EXTINF 标题；相对路径按清单目录解析。
bool parse_playlist_file(const char* path, std::vector<MediaEntry>* out) {
    if (!path || !path[0] || !out) return false;
    const std::filesystem::path list_path = pathFromUtf8(path);
    std::ifstream f(list_path, std::ios::binary);
    if (!f) return false;

    const std::filesystem::path base = list_path.parent_path();
    std::string line;
    std::string pending_title;
    while (std::getline(f, line)) {
        line = trim_cr(line);
        if (line.size() >= 3 && (unsigned char)line[0] == 0xEF &&
            (unsigned char)line[1] == 0xBB && (unsigned char)line[2] == 0xBF) {
            line.erase(0, 3);   // UTF-8 BOM
        }
        if (line.empty()) continue;
        if (line.rfind("#EXTINF:", 0) == 0) {
            const size_t comma = line.find(',');
            if (comma != std::string::npos) {
                pending_title = line.substr(comma + 1);
            } else {
                pending_title.clear();
            }
            continue;
        }
        if (line[0] == '#') continue;
        std::filesystem::path entry = pathFromUtf8(line);
        if (line.find("://") == std::string::npos && entry.is_relative() &&
            !base.empty()) {
            entry = base / entry;
        }
        out->push_back({entry.u8string(), pending_title});
        pending_title.clear();
    }
    if (!f.eof() && f.fail()) return false;
    return true;
}

}  // namespace

namespace {

struct MnpMediaHistoryImpl {
    mutable std::mutex mu;
    std::string path;
    std::string url;
    double pos = 0.0;
};

struct MnpMediaCoordinatorImpl {
    std::mutex mu;
    MnpMediaList* list = nullptr;
    MnpMediaPlayFn play = nullptr;
    void* user = nullptr;
};

int coord_play_index(MnpMediaCoordinatorImpl* c, int index) {
    if (!c || !c->list || !c->play) return MNP_MEDIA_ERR_INVALID;
    char url[65536];
    const int n = mnp_media_get(c->list, index, url, sizeof(url));
    if (n <= 0) return MNP_MEDIA_ERR_STATE;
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
    if (!list || !valid_url(url)) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    im->items.push_back({url, title ? std::string(title) : std::string()});
    return static_cast<int>(im->items.size() - 1);
}

int mnp_media_load_m3u(MnpMediaList* list, const char* path) {
    if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
    std::vector<MediaEntry> added;
    if (!parse_playlist_file(path, &added)) return MNP_MEDIA_ERR_IO;

    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    int appended = 0;
    for (auto& e : added) {
        if (!e.url.empty()) {
            im->items.push_back(std::move(e));
            ++appended;
        }
    }
    return appended;
}

int mnp_media_is_playlist_file(const char* path) {
    if (!path || !path[0]) return 0;
    const std::string p(path);
    // 【修改420·第3档】网络清单（HLS/DASH）不是本地 .m3u 播放列表：
    // 旧逻辑按扩展名把 http(s)://…/master.m3u8 判成本地清单，
    // mnp_media_load_m3u 用本地文件路径打开必然失败 → "No media file provided"。
    // URL 交给媒体层（AsyncPipeline 会先抓 master、再选 variant 给 lavf）。
    if (p.rfind("http://", 0) == 0 || p.rfind("https://", 0) == 0) return 0;
    if (has_playlist_ext(p)) return 1;
    std::ifstream f(pathFromUtf8(p), std::ios::binary);
    if (!f) return 0;
    char head[64] = {0};
    f.read(head, sizeof(head) - 1);
    const char* s = head;
    if ((unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB &&
        (unsigned char)s[2] == 0xBF) {
        s += 3;
    }
    return std::strncmp(s, "#EXTM3U", 7) == 0 ? 1 : 0;
}

int mnp_media_load_playlist_at(MnpMediaList* list, int index, const char* path) {
    if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
    std::vector<MediaEntry> added;
    if (!parse_playlist_file(path, &added)) return MNP_MEDIA_ERR_IO;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index > static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    int n = 0;
    auto it = im->items.begin() + index;
    for (auto& e : added) {
        if (e.url.empty()) continue;
        it = im->items.insert(it, std::move(e)) + 1;
        ++n;
    }
    if (n > 0 && im->current >= 0 && index <= im->current) {
        im->current += n;   // 保持当前项身份
    }
    return n;
}

int mnp_media_insert(MnpMediaList* list, int index, const char* url) {
    if (!list || !valid_url(url)) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index > static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    im->items.insert(im->items.begin() + index, MediaEntry{url, {}});
    if (im->current >= 0 && index <= im->current) {
        ++im->current;  // 保持原当前项身份
    }
    return index;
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
    if (!list || !buf || cap == 0) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    if (index < 0 || index >= static_cast<int>(im->items.size())) {
        return MNP_MEDIA_ERR_RANGE;
    }
    const MediaEntry& e = im->items[index];
    return copy_out(e.title.empty() ? base_name(e.url) : e.title, buf, cap);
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
    if (im->repeat == MNP_MEDIA_REPEAT_ONE && im->current >= 0) {
        return im->current;
    }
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
    if (im->repeat == MNP_MEDIA_REPEAT_ONE && im->current >= 0) {
        return im->current;
    }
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
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    const int n = static_cast<int>(im->items.size());
    if (from < 0 || from >= n || to < 0 || to >= n) {
        return MNP_MEDIA_ERR_RANGE;
    }
    if (from == to) return MNP_MEDIA_OK;
    const std::string cur =
        im->current >= 0 ? im->items[im->current].url : std::string();
    MediaEntry item = im->items[from];
    im->items.erase(im->items.begin() + from);
    im->items.insert(im->items.begin() + to, std::move(item));
    restore_current(*im, cur);
    return MNP_MEDIA_OK;
}

int mnp_media_sort(MnpMediaList* list) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    const std::string cur =
        im->current >= 0 ? im->items[im->current].url : std::string();
    std::sort(im->items.begin(), im->items.end(),
              [](const MediaEntry& a, const MediaEntry& b) {
                  return a.url < b.url;
              });
    restore_current(*im, cur);
    return MNP_MEDIA_OK;
}

int mnp_media_shuffle(MnpMediaList* list, unsigned int seed) {
    if (!list) return MNP_MEDIA_ERR_INVALID;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    const std::string cur =
        im->current >= 0 ? im->items[im->current].url : std::string();
    std::mt19937 rng(seed);
    std::shuffle(im->items.begin(), im->items.end(), rng);
    restore_current(*im, cur);
    return MNP_MEDIA_OK;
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
    if (!list) return MNP_MEDIA_ERR_INVALID;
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
    std::ofstream f(pathFromUtf8(path),
                    std::ios::binary | std::ios::trunc);
    if (!f) return MNP_MEDIA_ERR_IO;
    f << "MNP_MEDIA_V2\n";
    f << "current=" << current << "\n";
    char pbuf[64];
    std::snprintf(pbuf, sizeof(pbuf), "%.6f", pos);
    f << "position=" << pbuf << "\n";
    for (const auto& e : items) {
        f << e.url << "\n" << e.title << "\n";
    }
    if (!f) return MNP_MEDIA_ERR_IO;
    return MNP_MEDIA_OK;
}

int mnp_media_load(MnpMediaList* list, const char* path) {
    if (!list || !path || !path[0]) return MNP_MEDIA_ERR_INVALID;
    std::ifstream f(pathFromUtf8(path), std::ios::binary);
    if (!f) return MNP_MEDIA_ERR_IO;
    std::string header;
    std::getline(f, header);
    header = trim_cr(header);
    const bool v2 = (header == "MNP_MEDIA_V2");
    if (!v2 && header != "MNP_MEDIA_V1") {
        return MNP_MEDIA_ERR_STATE;
    }
    std::string cur_line, pos_line;
    if (!std::getline(f, cur_line) || !std::getline(f, pos_line)) {
        return MNP_MEDIA_ERR_STATE;
    }
    cur_line = trim_cr(cur_line);
    pos_line = trim_cr(pos_line);
    if (cur_line.rfind("current=", 0) != 0 || pos_line.rfind("position=", 0) != 0) {
        return MNP_MEDIA_ERR_STATE;
    }
    int current = -1;
    double pos = 0.0;
    try {
        current = std::stoi(cur_line.substr(8));
        pos = std::stod(pos_line.substr(9));
    } catch (...) {
        return MNP_MEDIA_ERR_STATE;
    }
    std::vector<MediaEntry> items;
    std::string line;
    while (std::getline(f, line)) {
        line = trim_cr(line);
        if (line.empty()) continue;
        if (!v2) {
            items.push_back({line, {}});
            continue;
        }
        std::string title;
        if (!std::getline(f, title)) title.clear();
        items.push_back({line, trim_cr(title)});
    }
    if (current < 0 || current >= static_cast<int>(items.size())) {
        current = -1;
    }
    if (pos < 0.0) pos = 0.0;
    auto* im = impl_of(list);
    std::lock_guard<std::mutex> lk(im->mu);
    im->items = std::move(items);
    im->current = current;
    im->position = pos;
    return MNP_MEDIA_OK;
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
        std::getline(f, pos_line);
        std::getline(f, url);
        header = trim_cr(header);
        pos_line = trim_cr(pos_line);
        url = trim_cr(url);
        if (header == "MNP_HISTORY_V1" && !url.empty()) {
            try {
                const double pos = std::stod(pos_line);
                h->pos = pos > 0.0 ? pos : 0.0;
                h->url = url;
            } catch (...) {
                // 坏文件按"没有历史"处理，不阻断播放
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
    if (!h || !url || !url[0]) return MNP_MEDIA_ERR_INVALID;
    auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
    std::lock_guard<std::mutex> lk(im->mu);
    im->url = url;
    im->pos = seconds > 0.0 ? seconds : 0.0;
    std::ofstream f(pathFromUtf8(im->path),
                    std::ios::binary | std::ios::trunc);
    if (!f) return MNP_MEDIA_ERR_IO;
    f << "MNP_HISTORY_V1\n";
    char pbuf[64];
    std::snprintf(pbuf, sizeof(pbuf), "%.6f", im->pos);
    f << pbuf << "\n";
    f << im->url << "\n";
    if (!f) return MNP_MEDIA_ERR_IO;
    return MNP_MEDIA_OK;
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
    if (!h) return MNP_MEDIA_ERR_INVALID;
    auto* im = reinterpret_cast<MnpMediaHistoryImpl*>(h);
    std::lock_guard<std::mutex> lk(im->mu);
    im->url.clear();
    im->pos = 0.0;
    std::error_code ec;
    std::filesystem::remove(pathFromUtf8(im->path), ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return MNP_MEDIA_ERR_IO;
    }
    return MNP_MEDIA_OK;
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
    auto* im = reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
    if (!im || !im->list || !im->play) return MNP_MEDIA_ERR_INVALID;
    int idx = mnp_media_current(im->list);
    if (idx < 0) {
        if (mnp_media_count(im->list) <= 0) return MNP_MEDIA_ERR_STATE;
        if (mnp_media_set_current(im->list, 0) != 0) return MNP_MEDIA_ERR_STATE;
        idx = 0;
    }
    return coord_play_index(im, idx);
}

int mnp_media_coordinator_next(MnpMediaCoordinator* c) {
    return coord_advance(c, +1);
}

int mnp_media_coordinator_prev(MnpMediaCoordinator* c) {
    return coord_advance(c, -1);
}

int mnp_media_coordinator_on_eof(MnpMediaCoordinator* c) {
    auto* im = reinterpret_cast<MnpMediaCoordinatorImpl*>(c);
    if (!im || !im->list || !im->play) return MNP_MEDIA_ERR_INVALID;
    const int idx = mnp_media_next(im->list);
    if (idx < 0) return 0;  // 已到末尾：内核保持 EOF 状态
    if (coord_play_index(im, idx) != 0) return MNP_MEDIA_ERR_STATE;
    return 1;
}

}  // extern "C"
