// 【P4.4】遥测实现：JSON 行格式化（纯逻辑）+ 追加写
#include "telemetry.h"

#include <cmath>
#include <cstdio>

namespace jishi {
namespace core {

std::string Telemetry::escapeJson(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if ((unsigned char)c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", (unsigned char)c);
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    return out;
}

std::string Telemetry::formatLine(double ts, double pos, double dur,
                                  int volume, double speed, bool paused,
                                  const std::string& path) {
    // NaN/inf 防御：JSON 不允许，钳为 0（时钟未就绪时 pos/dur 可为 NaN）
    auto sane = [](double v) {
        return std::isfinite(v) ? v : 0.0;
    };
    ts = sane(ts); pos = sane(pos); dur = sane(dur); speed = sane(speed);

    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "{\"ts\":%.2f,\"pos\":%.3f,\"dur\":%.3f,\"volume\":%d,"
                  "\"speed\":%.3f,\"paused\":%s,\"path\":\"",
                  ts, pos, dur, volume, speed, paused ? "true" : "false");
    std::string line(buf);
    line += escapeJson(path);
    line += "\"}";
    return line;
}

}  // namespace core
}  // namespace jishi
