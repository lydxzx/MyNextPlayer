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

}  // namespace sync_window
}  // namespace pipeline
}  // namespace jishi

#endif  // MNP_PIPELINE_SYNC_WINDOWS_H
