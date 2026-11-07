#ifndef CONFIG_MANAGER_H
#define CONFIG_MANAGER_H

#include <string>
#include <map>

extern "C" {
#include "../../../include/common/config.h"
}

namespace jishi {
namespace config {

// 配置管理器单例
class ConfigManager {
public:
    static ConfigManager& getInstance();

    // 加载配置文件
    bool load(const std::string& filepath);

    // 获取字符串配置值
    std::string getString(const char* key, const char* default_value = "");

    // 获取整型配置值
    int getInt(const char* key, int default_value = 0);

    // 获取浮点型配置值
    double getDouble(const char* key, double default_value = 0.0);

    // 设置配置值（仅内存中）
    void setString(const char* key, const std::string& value);
    void setInt(const char* key, int value);
    void setDouble(const char* key, double value);

    // 【P3.6】持久化：写回配置文件（原子写：tmp+rename）；无配置时创建
    bool save();

    // 获取配置文件路径
    const std::string& getConfigPath() const { return config_path_; }

    // 是否加载成功
    bool isLoaded() const { return loaded_; }

private:
    ConfigManager();
    ~ConfigManager() = default;
    ConfigManager(const ConfigManager&) = delete;
    ConfigManager& operator=(const ConfigManager&) = delete;

    // 解析INI文件的一行
    bool parseLine(const std::string& line, std::string& key, std::string& value);

    // 获取默认配置文件路径 (~/.jishi_player.conf)
    std::string getDefaultConfigPath();

    std::map<std::string, std::string> config_map_;
    std::string config_path_;
    bool loaded_ = false;
};

}}  // namespace jishi::config

#endif  // CONFIG_MANAGER_H
