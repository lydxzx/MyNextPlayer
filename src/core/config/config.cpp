#include "config.h"
#include "util/log.h"
#include "util/mnp_home.h"

#include <fstream>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <algorithm>
#include <limits>
#include <chrono>

// 【Windows 构建适配】MSVC 无 <unistd.h>，目录/存在性检查函数名带下划线前缀。
#ifdef _WIN32
#include <io.h>       // _access
#include <direct.h>   // _mkdir
#include <process.h>  // _getpid
#else
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace jishi {
namespace config {

namespace {
// 用内联函数收口，避免宏污染（同 main.cpp 的做法）
#ifdef _WIN32
inline bool mnp_dir_exists(const std::string& d) { return _access(d.c_str(), 0) == 0; }
inline int  mnp_mkdir(const std::string& d) { return _mkdir(d.c_str()); }
#else
inline bool mnp_dir_exists(const std::string& d) { return access(d.c_str(), F_OK) == 0; }
inline int  mnp_mkdir(const std::string& d) { return mkdir(d.c_str(), 0755); }
#endif
}  // namespace

ConfigManager::ConfigManager() {
}

ConfigManager& ConfigManager::getInstance() {
    static ConfigManager instance;
    return instance;
}

std::string ConfigManager::getDefaultConfigPath() {
    // 家目录语义统一走 util/mnp_home.h：Windows 原生进程没有 HOME，
    // 旧写法 HOME 优先会读到 Git Bash 的 POSIX 路径（同一用户两套配置）。
    const std::string home = jishi::util::homeDir();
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

    std::ifstream file(path);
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

    // 去除value的空白
    value.erase(value.find_last_not_of(" \t\r\n") + 1);
    value.erase(0, value.find_first_not_of(" \t\r\n"));

    // 去除引号
    if (value.size() >= 2) {
        if ((value.front() == '"' && value.back() == '"') ||
            (value.front() == '\'' && value.back() == '\'')) {
            value = value.substr(1, value.size() - 2);
        }
    }

    return !key.empty();
}

std::string ConfigManager::getString(const char* key, const char* default_value) {
    auto it = config_map_.find(key);
    if (it != config_map_.end()) {
        return it->second;
    }
    return default_value ? std::string(default_value) : std::string();
}

int ConfigManager::getInt(const char* key, int default_value) {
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
    config_map_[key] = value;
}

void ConfigManager::setInt(const char* key, int value) {
    config_map_[key] = std::to_string(value);
}

void ConfigManager::setDouble(const char* key, double value) {
    config_map_[key] = std::to_string(value);
}

// 持久化：写回配置文件（原子写 tmp+rename；目录不存在则创建）
bool ConfigManager::save() {
    if (config_path_.empty()) {
        config_path_ = getDefaultConfigPath();
    }
    if (config_path_.empty()) {
        return false;
    }

    // 确保目录存在（~/.jishi_player.conf → ~/.）
    // Windows 下路径分隔符可能是 '\'，两种都认
    size_t slash = config_path_.find_last_of("/\\");
    if (slash != std::string::npos && slash > 0) {
        std::string dir = config_path_.substr(0, slash);
        if (!dir.empty() && !mnp_dir_exists(dir)) {
            mnp_mkdir(dir);
        }
    }

#ifdef _WIN32
    const long long pid = static_cast<long long>(_getpid());
#else
    const long long pid = static_cast<long long>(getpid());
#endif
    const long long stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string tmp_path = config_path_ + ".tmp." + std::to_string(pid) +
                                 "." + std::to_string(stamp);
    FILE* f = fopen(tmp_path.c_str(), "w");
    if (!f) {
        return false;
    }
    bool ok = fprintf(f, "# MyNextPlayer configuration (auto-saved)\n") >= 0;
    for (const auto& kv : config_map_) {
        if (fprintf(f, "%s=%s\n", kv.first.c_str(), kv.second.c_str()) < 0) {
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
        remove(tmp_path.c_str());
        return false;
    }

    if (rename(tmp_path.c_str(), config_path_.c_str()) != 0) {
        remove(tmp_path.c_str());
        return false;
    }
    return true;
}

}}  // namespace jishi::config
