#include "config.h"
#include "util/log.h"
#include "util/mnp_home.h"
#include "util/utf8_file.h"

#include <atomic>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <limits>
#include <chrono>

#ifdef _WIN32
// MoveFileExA(MOVEFILE_REPLACE_EXISTING)：C rename()（UCRT）目标已存在时
// 返回 -1，旧实现第二次 save() 起必然失败（配置只落盘一次）。
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// 【Windows 构建适配】MSVC 无 <unistd.h>，目录/存在性检查函数名带下划线前缀。
#ifdef _WIN32
#include <io.h>       // _access
#include <direct.h>   // _mkdir
#include <process.h>  // _getpid
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace jishi {
namespace config {


namespace {
// INI 值转义：写侧把值包进双引号并转义反斜杠/引号/换行，保证
// 首尾空格、内嵌换行、`;` `#` `=` 在回读时逐字节还原。
// 仅双引号包裹的值走反转义；无引号旧值保持旧口径（trim，不反转义），兼容旧文件。
std::string escapeIniValue(const std::string& v) {
    std::string out;
    out.reserve(v.size() + 2);
    out.push_back('"');
    for (char c : v) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            default:   out.push_back(c);
        }
    }
    out.push_back('"');
    return out;
}

// 引号内反转义：与 escapeIniValue 对称。
std::string unescapeIniValue(const std::string& v) {
    std::string out;
    out.reserve(v.size());
    for (size_t i = 0; i < v.size(); ++i) {
        if (v[i] == '\\' && i + 1 < v.size()) {
            const char n = v[i + 1];
            switch (n) {
                case '\\': out.push_back('\\'); break;
                case '"':  out.push_back('"'); break;
                case 'n':  out.push_back('\n'); break;
                case 'r':  out.push_back('\r'); break;
                default:   out.push_back(n); break;
            }
            ++i;
        } else {
            out.push_back(v[i]);
        }
    }
    return out;
}
}  // namespace

ConfigManager::ConfigManager() {
}

ConfigManager& ConfigManager::getInstance() {
    static ConfigManager instance;
    return instance;
}

std::string ConfigManager::getDefaultConfigPath() {
    // 下方 load/save 全部使用 UTF-8 路径 API，家目录也必须取 UTF-8 版本
    // （Windows getenv("USERPROFILE") 是 ANSI 字节，混用会解码成乱码目录）。
    const std::string home = jishi::util::homeDirUtf8();
    if (home.empty()) {
        return "";
    }

    std::string path = home;
    path += "/";
    path += CONFIG_FILE_NAME;
    return path;
}

bool ConfigManager::load(const std::string& filepath) {
    std::string path = filepath.empty() ? getDefaultConfigPath() : filepath;
    std::lock_guard<std::mutex> lk(mu_);

    std::ifstream file = jishi::util::openIfstreamUtf8(path, std::ios::in | std::ios::binary);
    if (!file.is_open()) {
        MNP_LOGD_OUT("Config", "No config file found at: %s", path.c_str());
        MNP_LOGD_OUT("Config", "Using default values");
        loaded_ = false;
        config_path_ = path;
        return false;
    }

    MNP_LOGD_OUT("Config", "Loading config from: %s", path.c_str());
    config_path_ = path;

    std::string line;
    int line_number = 0;
    while (std::getline(file, line)) {
        line_number++;

        // 去除空白字符
        line.erase(line.find_last_not_of(" \t\r\n") + 1);
        line.erase(0, line.find_first_not_of(" \t\r\n"));

        // 跳过空行和注释
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }

        std::string key, value;
        if (parseLine(line, key, value)) {
            config_map_[key] = value;
            MNP_LOGD_OUT("Config", "  %s = %s", key.c_str(), value.c_str());
        } else {
            MNP_LOGW_ERR("Config", "Warning: failed to parse line %d: %s", line_number, line.c_str());
        }
    }

    file.close();
    loaded_ = true;
    MNP_LOGD_OUT("Config", "Config loaded successfully");
    return true;
}

bool ConfigManager::parseLine(const std::string& line, std::string& key, std::string& value) {
    size_t eq_pos = line.find('=');
    if (eq_pos == std::string::npos) {
        eq_pos = line.find(':');
    }

    if (eq_pos == std::string::npos) {
        return false;
    }

    key = line.substr(0, eq_pos);
    value = line.substr(eq_pos + 1);

    // 去除key的空白
    key.erase(key.find_last_not_of(" \t") + 1);
    key.erase(0, key.find_first_not_of(" \t"));

    // 去除value的空白（引号外的首尾空白；引号内空格由反转义阶段保留）
    value.erase(value.find_last_not_of(" \t\r\n") + 1);
    value.erase(0, value.find_first_not_of(" \t\r\n"));

    // 双引号包裹：剥壳后反转义（新写文件的口径）。
    if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
        value = unescapeIniValue(value.substr(1, value.size() - 2));
    } else if (value.size() >= 2 &&
               ((value.front() == '\'' && value.back() == '\''))) {
        // 单引号：旧版遗留口径，仅剥壳，不反转义。
        value = value.substr(1, value.size() - 2);
    }

    return !key.empty();
}

std::string ConfigManager::getString(const char* key, const char* default_value) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = config_map_.find(key);
    if (it != config_map_.end()) {
        return it->second;
    }
    return default_value ? std::string(default_value) : std::string();
}

int ConfigManager::getInt(const char* key, int default_value) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = config_map_.find(key);
    if (it != config_map_.end()) {
        try {
            size_t pos;
            int value = std::stoi(it->second, &pos);
            if (pos == it->second.size()) {
                return value;
            }
        } catch (...) {
            // parse error, return default
        }
    }
    return default_value;
}

double ConfigManager::getDouble(const char* key, double default_value) {
    std::lock_guard<std::mutex> lk(mu_);
    auto it = config_map_.find(key);
    if (it != config_map_.end()) {
        try {
            size_t pos;
            double value = std::stod(it->second, &pos);
            if (pos == it->second.size()) {
                return value;
            }
        } catch (...) {
            // parse error, return default
        }
    }
    return default_value;
}

void ConfigManager::setString(const char* key, const std::string& value) {
    std::lock_guard<std::mutex> lk(mu_);
    config_map_[key] = value;
}

void ConfigManager::setInt(const char* key, int value) {
    std::lock_guard<std::mutex> lk(mu_);
    config_map_[key] = std::to_string(value);
}

void ConfigManager::setDouble(const char* key, double value) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.17g", value);
    std::lock_guard<std::mutex> lk(mu_);
    config_map_[key] = buf;
}

// 持久化：写回配置文件（原子写 tmp+rename；目录不存在则创建）
bool ConfigManager::save() {
    std::lock_guard<std::mutex> lk(mu_);
    if (config_path_.empty()) {
        config_path_ = getDefaultConfigPath();
    }
    if (config_path_.empty()) {
        return false;
    }

    // 确保目录存在（多级父目录一并创建，宽字符路径兼容中文目录名）。
    size_t slash = config_path_.find_last_of("/\\");
    if (slash != std::string::npos && slash > 0) {
        const std::string dir = config_path_.substr(0, slash);
        if (!dir.empty()) {
            std::error_code dir_ec;
            std::filesystem::create_directories(jishi::util::pathFromUtf8(dir), dir_ec);
        }
    }

#ifdef _WIN32
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    static std::atomic<uint64_t> tmp_seq{0};
    const long long seq = static_cast<long long>(tmp_seq.fetch_add(1, std::memory_order_relaxed));
    const std::string tmp_path = config_path_ + ".tmp." + std::to_string(pid) +
                                 "." + std::to_string(seq);
    FILE* f = nullptr;
#ifdef _WIN32
    f = jishi::util::openCFileUtf8(tmp_path, "wb");
    if (!f) {
        return false;
    }
#else
    // 配置可能含带 query token 的地址：临时文件从创建起就是 0600，
    // rename 后目标保持属主读写，不存在先写后 chmod 的暴露窗口。
    {
        const int fd = ::open(jishi::util::pathFromUtf8(tmp_path).c_str(),
                              O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0) return false;
        f = fdopen(fd, "w");
        if (!f) {
            ::close(fd);
            jishi::util::removeFileUtf8(tmp_path);
            return false;
        }
    }
#endif
    bool ok = fprintf(f, "# MyNextPlayer configuration (auto-saved)\n") >= 0;
    for (const auto& kv : config_map_) {
        if (fprintf(f, "%s=%s\n", kv.first.c_str(),
                    escapeIniValue(kv.second).c_str()) < 0) {
            ok = false;
        }
    }
    if (fflush(f) != 0) ok = false;
#ifdef _WIN32
    if (_commit(_fileno(f)) != 0) ok = false;
#else
    if (fsync(fileno(f)) != 0) ok = false;
#endif
    if (fclose(f) != 0) ok = false;
    if (!ok) {
        jishi::util::removeFileUtf8(tmp_path);
        return false;
    }

#ifdef _WIN32
    // Windows：C rename() 不覆盖已存在目标（UCRT 返回 -1）→ 用
    // MoveFileExW(MOVEFILE_REPLACE_EXISTING) 宽字符替换，保持原子写语义与中文路径兼容。
    const std::wstring tmp_w = jishi::util::utf8ToWidePathString(tmp_path);
    const std::wstring dst_w = jishi::util::utf8ToWidePathString(config_path_);
    if (!MoveFileExW(tmp_w.c_str(), dst_w.c_str(),
                     MOVEFILE_REPLACE_EXISTING)) {
        jishi::util::removeFileUtf8(tmp_path);
        return false;
    }
#else
    if (std::rename(tmp_path.c_str(), config_path_.c_str()) != 0) {
        jishi::util::removeFileUtf8(tmp_path);
        return false;
    }
#endif
    return true;
}

}}  // namespace jishi::config
