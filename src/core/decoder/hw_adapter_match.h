#pragma once
// --gpu-adapter 请求串与 DXGI 适配器（VendorId/DeviceId/名字）的匹配判定（纯逻辑，可单测）。
// 从 decoder.cpp::adapterMatches 抽出：原先直接依赖 DXGI_ADAPTER_DESC1，没法在 logic 测试里
// 钉住它自己注释承诺的词法（#idx / 0x10de / 10de / 0x8086:5912 / 卡名子串）。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace jishi { namespace core {

inline std::string hwAdapterLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

// 返回 true 表示 want 命中该适配器。
//   #idx        : 枚举序号（strtoul 口径，非数字按 0）
//   0xV:id 系列 : 厂商:设备 id（大小写不敏感）
//   纯 id       : "0x10de" / "10de"（对 "0xVVVV:0xDDDD" 的子串匹配）
//   其它        : 卡名 UTF-8 子串（大小写不敏感）
inline bool hwAdapterRequestMatches(unsigned vendor, unsigned device,
                                    const std::string& name_utf8,
                                    const std::string& want, unsigned index) {
    if (want.empty()) return false;   // 调用方原有守卫上提：空串不匹配任何适配器
    if (want[0] == '#') {
        return static_cast<size_t>(index) ==
               static_cast<size_t>(strtoul(want.c_str() + 1, nullptr, 10));
    }
    char ids[48];
    std::snprintf(ids, sizeof(ids), "0x%04x:0x%04x", vendor, device);
    const std::string low = hwAdapterLowerAscii(want);
    // 厂商:设备 id 的四种常见写法（是否带第二段 0x）都认：
    // 旧实现只拼 "0x%04x:0x%04x" 再做 strstr ⇒ 只命中前两种，注释点名的
    // "0x8086:5912" 与 "8086:5912" 永不命中（静默回退默认选卡）。
    if (std::strchr(low.c_str(), ':') != nullptr) {
        char id4[48];
        std::snprintf(id4, sizeof(id4), "0x%04x:0x%04x", vendor, device);
        if (low == id4) return true;
        std::snprintf(id4, sizeof(id4), "%04x:0x%04x", vendor, device);
        if (low == id4) return true;
        std::snprintf(id4, sizeof(id4), "0x%04x:%04x", vendor, device);
        if (low == id4) return true;
        std::snprintf(id4, sizeof(id4), "%04x:%04x", vendor, device);
        if (low == id4) return true;
    }
    if (std::strstr(ids, low.c_str()) != nullptr) return true;
    char ids2[32];
    std::snprintf(ids2, sizeof(ids2), "%04x", vendor);
    if (low == ids2) return true;
    const std::string nl = hwAdapterLowerAscii(name_utf8);
    return nl.find(low) != std::string::npos;
}

}}  // namespace jishi::core