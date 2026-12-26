#ifndef JISHI_TELEMETRY_H
#define JISHI_TELEMETRY_H

#include <string>
#include <cstdio>
#include "util/utf8_file.h"

// 遥测：JSON 行格式追加写本地文件（1s 节流由调用方控制）。
// 默认关闭（MNP_TELEMETRY=1 启用；MNP_TELEMETRY_PATH 覆盖路径）。
// formatLine/escapeJson 为纯逻辑，可独立单测。
namespace jishi {
namespace core {

class Telemetry {
public:
    ~Telemetry() { disable(); }

    // 追加模式打开；失败返回 false（静默降级为禁用，不影响播放）
    bool enable(const std::string& path) {
        disable();
        if (path.empty()) return false;
        f_ = jishi::util::openCFileUtf8(path, "ab");
        return f_ != nullptr;
    }

    void disable() {
        if (f_) {
            std::fclose(f_);
            f_ = nullptr;
        }
    }

    bool enabled() const { return f_ != nullptr; }
    void write(const std::string& line) {
        if (!f_) return;
        std::fwrite(line.c_str(), 1, line.size(), f_);
        std::fputc('\n', f_);
        std::fflush(f_);  // 每行落盘（低频 1s 一行，代价可忽略）
    }

    // JSON 字符串转义（", \, 控制字符）
    static std::string escapeJson(const std::string& s);

    // 一行遥测 JSON：
    // {"ts":..,"pos":..,"dur":..,"volume":..,"speed":..,"paused":bool,"path":".."}
    static std::string formatLine(double ts, double pos, double dur,
                                  int volume, double speed, bool paused,
                                  const std::string& path);

private:
    std::FILE* f_ = nullptr;
};

}  // namespace core
}  // namespace jishi

#endif  // JISHI_TELEMETRY_H
