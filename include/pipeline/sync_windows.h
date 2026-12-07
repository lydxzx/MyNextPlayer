#ifndef MNP_PIPELINE_SYNC_WINDOWS_H
#define MNP_PIPELINE_SYNC_WINDOWS_H

// 音画同步策略里的"经验时间窗"集中登记处。
//
// 为什么集中：这些值全部来自实测（见 .qoder/MEMORY.md §4c 系列），原先散在
// sync_policy.cpp 的判定语句里，注释解释了"为什么是这个数"，但数值本身没有名字，
// 既无法被表驱动测试引用，改一个值也要靠肉眼找全调用点。
//
// 约束：
//   · 本文件**只放数值**，不放判定逻辑——判定仍在 sync_policy.cpp 原地；
//   · 单位进名字（_ms / _s），与日志 key 的约定一致；
//   · 改值必须先有实测依据，且同步更新这里的注释与 MEMORY 记录。

namespace jishi {
namespace pipeline {
namespace sync_window {

// 音频钟"无效→有效"的过渡窗：这段时间内负的 avdiff 按 0 处理（只呈现、不追赶），
// 否则恢复瞬间会连丢数帧去追一个并不存在的内容差（实测 BatchDrop -2.0s 丢 5 帧）。
constexpr long long kAclkValidSettleMs = 300;

// 门控钉帧到期：门控武装/待起播超过该时长后不再把普通帧压回队首。
// 无上限会让"无呈现 → 门控不放行 → 更无呈现"的闭环永久冻屏。
constexpr long long kGatePinExpireMs = 300;

// 门控"待起播"段允许等待的上限（覆盖 burst 250ms + 门控释放推迟 1s 的预算）。
constexpr long long kGatePendingCapMs = 1600;

// 音画配对偏移 δ_synced 的有效期：超过则视为过期，直播 PTS 阶跃处置退回就地重锚。
constexpr long long kPairFreshMs = 30000;

// 门控期普通帧允许越过门控锚点的提前量（秒）。落点帧豁免本限制。
constexpr double kGatePinAdvanceS = 0.10;

// 音画配对容差（秒）：只有 |avdiff| 落在容差内才更新 δ_synced，
// 避免解码断档/抖动污染配对偏移。
constexpr double kPairToleranceS = 0.15;

// 门控锚点相对落点的合法读前/读后容差（秒）：超出即判陈旧锚点。
// 与 async_pipeline.cpp discardStaleAudioGate 的窗口同一口径。
constexpr double kStaleAnchorToleranceS = 0.75;
// gate_ref_fix_ 路径：锚点超前落点的上界（秒）；超过视为纪元错位/连击残帧。
constexpr double kStaleAnchorAheadS = 3.0;

// 门控兜底释放超时（毫秒）。注意与 kGatePinExpireMs（门控钉帧到期）语义不同。
constexpr long long kGateReleaseTimeoutMs = 300;    // 普通路径门控兜底
constexpr long long kGateExactPendingMs = 1500;     // 精确 seek 在途预算
constexpr long long kGateHeadlessTimeoutMs = 10000; // 无头（无视频流）路径门控超时
// 解码/渲染线程看门狗强制起播预算：门控武装后超过该时长仍未释放，强制按落点起播。
// 与 kGateExactPendingMs 同值 1500ms，但适用全部武装态（不只精确 seek 在途），
// 是独立的兜底预算，不要与 exact 预算互相改名复用。
constexpr long long kGateWatchdogForceMs = 1500;
// 音频领先等待封顶（毫秒）：门控等待音频追平锚点时的最长停顿预算。
constexpr long long kGateLeadWaitCapMs = 1000;

}  // namespace sync_window
}  // namespace pipeline
}  // namespace jishi

#endif  // MNP_PIPELINE_SYNC_WINDOWS_H
