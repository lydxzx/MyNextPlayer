#pragma once
// =====================================================================
// DASH ABR：MPD manifest 解析 + Representation 选择 + 改写
//
// 为什么"改写 manifest"而不是自行展开分段：DASH 分段寻址形态多样
// （SegmentTemplate $Number$/$Time$、SegmentTimeline、SegmentList、
// BaseURL 层级），lavf dashdec 全部内建支持；lavf 对多 Representation
// manifest 的选档不可控（同 HLS master 问题）。故自行解析视频
// Representation 列表选档，把 manifest 改写为"仅含目标 Representation"
// 的临时 mpd 交给 dashdec——分段展开/时间轴/直播 reload 全交 lavf，
// 我方只管选档与切档（切档 = 重写临时文件 + 借 reopen 链重开）。
//
// 纯逻辑（不依赖网络），可单元测试驱动。
// =====================================================================

#include <cstddef>
#include <string>
#include <vector>

#include "hls_abr.h"  // HlsVariant（与 HLS 共用档位结构与决策状态机）

namespace jishi { namespace pipeline {

// 视频档（原文中的 Representation 块区间记录，供改写删除用）
struct DashRep {
    HlsVariant v;         // uri（BaseURL 绝对化）/ bandwidth / width / height / codecs
    std::string id;       // Representation@id（SegmentTemplate $RepresentationID$ 用）
    size_t begin = 0;     // 原文中 '<Representation' 起点
    size_t end = 0;       // 块终点（自闭合 '>' 后 / </Representation> 结束）
};

class DashAbr {
public:
    // body 是否为 MPD manifest（宽松判定：含 "<MPD"）
    static bool isMpdBody(const std::string& body);
    // 动态 MPD 必须由 lavf 按原 URL reload，不能固化为本地缓存。
    static bool isDynamicMpd(const std::string& body);

    // 解析视频 Representation 列表（音频 AdaptationSet 排除）。
    // 视频 判定：AdaptationSet/Representation 的 mimeType|contentType 含 "video"；
    //   无 mime 时兜底"有 width+height 且有 bandwidth"。
    // 相对 BaseURL 以 base_url 所在目录拼接为绝对 URL。
    // 返回视频档数（0 = 无可播视频档）。
    static int parseMpd(const std::string& body, const std::string& base_url,
                        std::vector<DashRep>& out);

    // 改写 manifest：删除 keep_idx 以外的全部 Representation 块（从后往前按
    // parseMpd 记录的区间），再对残留文本做相对 URL 绝对化——
    //   <BaseURL> 文本、SegmentTemplate 的 initialization/media 属性
    //   （保留 $RepresentationID$/$Number$/$Time$ 等模板占位符）。
    // 这样 dashdec 以本地临时文件打开时，分段仍指向源站绝对 URL。
    static bool rewriteMpd(const std::string& body, const std::vector<DashRep>& reps,
                           int keep_idx, const std::string& base_url, std::string& out);

    // 相对 URL 拼接（与 HLS parseMaster 共用同一解析实现）：
    //   http(s):// 直用；//host 协议相对继承 base 的 scheme；/path 以 scheme+host 为基；
    //   纯 query 引用保留 base 路径文件名；其余以 base_url 所在目录拼接
    static std::string joinUrl(const std::string& base_url, const std::string& rel);
};

}} // namespace jishi::pipeline
