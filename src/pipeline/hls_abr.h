#pragma once
// =====================================================================
// HLS ABR：master playlist 解析 + variant 选择 + 运行期档位决策
//
// 为什么自研而不是交给 lavf：FFmpeg 内置 hls demuxer 打开 master playlist
// 时按内部策略固定选档（无带宽上报、不可控切换），无法做"弱网降码率提示"。
// 故在交给 demuxer 前自行抓取清单解析 variant，仅把选中档的媒体清单交给
// lavf；运行期 ABR 借 已有的重连 reopen 链（flush→close→open→重建
// 解码器→续播）切换 variant。
//
// 决策状态机为纯逻辑（不依赖网络），可单元测试驱动。
// =====================================================================

#include <string>
#include <vector>

namespace jishi { namespace pipeline {

struct HlsVariant {
    std::string uri;        // 解析后的绝对 URL
    double bandwidth = 0;   // BANDWIDTH 属性（bits/s，含音频）
    int width = 0;
    int height = 0;
    std::string codecs;
};

class HlsAbr {
public:
    // ---- master playlist（含 #EXT-X-STREAM-INF）识别与解析 ----
    static bool isMasterBody(const std::string& body);
    // 含独立 EXT-X-MEDIA 音频组时不能只打开视频 variant，应交回 lavf master。
    static bool hasIndependentAudio(const std::string& body);

    // 解析 master：EXT-X-STREAM-INF 属性行 + 下一非注释行为 URI，
    // 相对 URI 以 base_url 所在目录拼接；属性行与 URI 必须成对出现
    static bool parseMaster(const std::string& body, const std::string& base_url,
                            std::vector<HlsVariant>& out);

    // ---- variant 选择 ----
    // 初始选带宽最高档（桌面场景带宽充裕假设）；空表返回 -1
    static int selectInitial(const std::vector<HlsVariant>& vs);

    // ---- 运行期决策（5s 窗口喂一次） ----
    // 输入：lead_sec = demux 缓冲领先播放位置的秒数（可为负 = 视频严重落后；
    //       NaN = 无有效缓冲信息，比较恒 false 两分支都不触发）
    //       stall_ratio = 本窗口慢读时间占比（av_read_frame 阻塞 >100ms 视为慢读）
    // 输出：-1 降档 / 0 维持 / +1 升档（内部 idx_ 随决策自推进）
    //   降档：lead < 1.5s 且 stall > 0.25（网络供血不足）
    //   升档：lead > 5.0s 且 stall < 0.05，连续 2 窗口（滞回防震荡）
    //   驻留：距上次切换 < 10s 内不做任何切换（切换成本 = 一次 reopen）
    // 注意：切档执行失败时调用方须 setIdx() 回滚（决策已推进 idx_）
    void reset(int n_variants, int start_idx);
    int decide(double lead_sec, double stall_ratio, double now_s);
    void setIdx(int idx) { idx_ = idx; }
    int idx() const { return idx_; }

private:
    int n_ = 0;
    int idx_ = 0;
    int healthy_ = 0;             // 连续健康窗口数（升档需 ≥2）
    double last_switch_s_ = -1e9; // 上次切换时刻（dwell 保护）
};

// 抓取 URL 全文（经 lavf avio http/https 协议，deadline 硬约束）。
// 返回 false 时 body 置空。用于 master playlist 预解析。
bool fetchHlsUrl(const std::string& url, std::string& body, int timeout_ms);

namespace detail {
// HLS/DASH 共用的相对引用解析（RFC 3986 §5.2 子集）：继承 base scheme，
// 处理协议相对 //、根相对 /、纯 query 引用（保留 base 文件名）与普通相对路径。
std::string resolvePlaylistUrl(const std::string& uri, const std::string& base_url);
}  // namespace detail

}} // namespace jishi::pipeline
