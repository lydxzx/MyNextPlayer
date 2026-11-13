#ifndef PIPELINE_SEEK_COORDINATOR_H
#define PIPELINE_SEEK_COORDINATOR_H

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace jishi {
namespace pipeline {

// =====================================================================
// 【修改394a·蓝图 §18.13 阶段 2a】从 AsyncPipeline 拆出的 seek 状态域：
//   · 请求化通道（连击合并）：seek_req_* / seek_in_flight_ / seek_post_ms_
//   · intent/target 记账：seek_target_time_ / seek_intent_time_ / just_seeked_
//   · trim 区间（修改316 精确 seek）：seek_trim_* / seek_exact_target_
//   · 音画门控判定（修改317 统一裁剪决策）：seek_audio_decide_* / seek_gen_
//   · 完成事件记账：seek_done_flag_ / seek_done_target_
//
// 边界依据（与拆出前一字不差，388 轮已原子化的字段原样随搬）：
//   - 字段类型与 memory_order 全部保持原样：搬家只改归属，不改同步语义。
//   - 写点线程不变：seek()/seekBy() 在调用方线程（控制/渲染/测试），
//     消费与 arm/reset 在 demux 线程（executeSeek / demuxLoop 顶部），
//     decide 消费在 demux 线程解码路径，awaitAudioSeekDecision 消费在
//     音频解码线程——**执行位置与线程拓扑零变化**（见 async_pipeline.cpp
//     各调用点，原行号见 OPTIMIZATION_RECORD.md 修改394a 对照表）。
//   - seek_request_ms_ 保持裸 long long、seek_audio_gate_retries_ 保持裸
//     int：与拆出前相同（既有口径，不做本阶段范围外的原子化增改）。
//
// 副作用边界：本类不触达队列/解码器/时钟/OSD——executeSeek 里的
// demuxer_.seek / flush / 队列 clear / clock_offset_ 重锚等执行体仍在
// AsyncPipeline 原位置执行，本类只承载其中的纯状态读写。
// =====================================================================
class SeekCoordinator {
public:
    // ---- 请求化通道（连击合并：新请求覆盖 pending target） ----
    // 写：任意控制/渲染/测试线程（seek()）；读/消费：demux 线程。
    std::atomic<bool> seek_req_pending_{false};
    // 【片尾重播竞态】请求投递 → demux 消费 → executeSeek 完成之间都算
    // "seek 在途"：渲染线程的片尾位置判定/EOF 终结必须让路，否则重播
    // 会在 seek 落 0 前的几毫秒又被判成 EOF 并暂停。
    std::atomic<bool> seek_in_flight_{false};
    // 【修改397】连击判据——攒拍计数：postRequest 每拍 fetch_add req_seq；
    // takePendingRequest 消费时 arrivals = req_seq - consumed_seq（自上次消费
    // 以来的投递数）。单发=1（精确模式）；消费节流攒下的连击 >=2（关键帧
    // 模式跟手）。取代时间窗判据——消费自己的请求时"距最后投递"恒小，
    // 单发会被误判连击（自包含缺陷）。
    std::atomic<uint64_t> seek_req_seq_{0};
    uint64_t seek_consumed_seq_ = 0;   // demux 线程私有（仅 takePendingRequest 触达）
    uint64_t last_consume_arrivals_ = 0;  // 最近一次消费对应的攒拍数（demux 私有，executeSeek 读）
    // 【A 取证 2026-11-06】上面两个是 demux 私有；音频锚点自检在渲染/音频线程也要
    // 读"当时的 request/consume 差值"，这里留一份跨线程只读快照（诊断用，不参与决策）。
    std::atomic<uint64_t> diag_consumed_seq_{0};
    std::atomic<uint64_t> diag_last_arrivals_{0};
    std::atomic<long long> seek_post_ms_{0};        // 【R4】请求投递时刻（排队时长锚点）
    // 【A12】最近一次用户 seek 请求（含松手结算）的投递时刻，只写不清：
    // 门控放行用它判断"连击静默窗"——连击节奏（60~90ms/拍）下两拍之间
    // pending 会短暂为 false，放行若只看 pending/in_flight 会让音频在
    // 长按中途反复起停，与视频供数（trim 解码占用 demux）形成渐进分化。
    std::atomic<long long> last_req_ms_{0};
    std::atomic<double> seek_req_target_{0.0};     // 连击覆盖写
    std::atomic<int> seek_done_flag_{0};           // SEEK 完成事件待渲染线程 dispatch
    std::atomic<double> seek_done_target_{0.0};
    std::atomic<uint64_t> seek_gen_{0};  // seek 代数（executeSeek 递增）——
                                         // 渲染等待循环据此检测时钟坐标系更换

    // ---- intent/target 记账 ----
    // 【暂停态 seek 显示 2026-10-27】控制线程（seek() 投递时预置显示意图）
    // 与 demux 线程（executeSeek / 首帧回调）共同读写 ⇒ 原子（388 轮口径）。
    std::atomic<double> seek_target_time_{0.0};
    // 用户最后一次请求的 seek 目标（不随落点 K 回写）；seekBy 的基准。
    // load() 复位；与 seek_target_time_ 分开保存，避免关键帧落点把意图抹掉。
    std::atomic<double> seek_intent_time_{-1.0};
    std::atomic<bool> just_seeked_{false};
    // 【修改316】seek 落点一致性：首个落点帧到达时把 clock_offset_ 从
    // "请求目标"校正到"实际落点帧"（关键帧模式落后 T-K 秒；精确模式≈T）。
    std::atomic<bool> seek_anchor_pending_{false};
    std::atomic<bool> seek_landing_known_{false};   // 【修改317】本 seek 的落点是否已锚定
    long long seek_request_ms_ = 0;  // 【P2.4】seek 请求时刻（首帧延迟计量）

    // ---- trim 区间（【修改316】精确 seek）----
    // >=0 时丢弃 PTS 小于该值的帧（解码并丢弃关键帧→目标之间的内容；
    // 下一次 seek 覆盖，无需清除）。
    std::atomic<double> seek_trim_video_until_{-1.0};
    std::atomic<long long> seek_trim_deadline_ms_{0};   // 视频追赶的墙钟上限（ms）
    std::atomic<bool> seek_trim_decide_pending_{false};  // 待用首个解码帧(K)决定是否追
    std::atomic<double> seek_trim_budget_ms_{700.0};
    std::atomic<double> seek_trim_frame_dur_{1.0 / 30.0};
    // 本次 seek 的精确目标（-1=关键帧模式）。首个落点帧到达前，音频门控
    // 需要据此延长等待（精确 seek 首帧要含追赶解码，300ms 会误判超时）。
    std::atomic<double> seek_exact_target_{-1.0};

    // ---- 音画门控判定（【修改317】音视频统一裁剪决策）----
    // 视频首个解码帧给出 K 后一次性决定"是否裁剪到 T"，音频解码等这个
    // 决策（约一帧解码时间），避免"视频落 K、音频裁到 T"的反向错位。
    std::atomic<bool> seek_audio_decide_pending_{false};
    std::atomic<long long> seek_audio_decide_deadline_ms_{0};
    // 【修改394c·TSan 曝光的 388 同族漏网字段】陈旧门控重试计数：demux 线程
    //（executeSeek 布防时置 0）与音频/渲染线程（discardStaleAudioGate 读/自增）
    // 并发访问，修改317 起即为裸 int（基线潜伏，394 轮 TSan 抓到曝光窗口）。
    // 原子化只消竞争，计数语义不变（自增=fetch_add，比较=隐式 load）。
    std::atomic<int> seek_audio_gate_retries_{0};

    // ---- 【修改398】松手结算（keyup → 补一次精确 seek 到累积目标）----
    // 写：控制/渲染线程（postSettleRequest）；读/消费：demux 线程
    //（takeSettleRequest）。settle_req_pending_ 只是"松手意图"标记，不覆盖
    // seek_req_target_：连击的最后一拍仍按原请求执行，结算在其落点帧产出后
    // 才补跳（397 的消费节流口径不变）。
    std::atomic<bool> settle_req_pending_{false};
    // 收到 keyup 结算请求的累计次数（诊断/门禁用；单发点按必须为 0 增量）。
    std::atomic<uint64_t> settle_req_count_{0};
    // demux 线程真正消费（执行）结算的次数：门禁据此等"结算已发生"再读落点。
    std::atomic<uint64_t> settle_done_count_{0};
    // keyup 时刻的 seek_req_seq_ 快照：静默窗内若又有 KeyDown 投递（X11 按住
    // 自动重复会成对发 KeyRelease/KeyPress），说明这不是真实松手 ⇒ 丢弃本次
    // 结算，而不是在连按中途补一次精确 seek。Win32/SDL 的自动重复只发
    // KeyDown，不受此影响。
    std::atomic<uint64_t> settle_post_seq_{0};
    std::atomic<long long> settle_post_ms_{0};
    // demux 线程私有：上一次 executeSeek 是否落在关键帧（需要松手补跳）。
    // 由 armTrimRegion（!can_trim）与 decideTrimBudget（精确取消且真实落后）
    // 置位，takeSettleRequest 消费后清零。仅 demux 线程触达，裸 bool 即可。
    bool need_settle_ = false;

    // ---- 【修改402·3b-C3】片尾 seek 策略（原 AsyncPipeline 裸 bool）----
    // just_seeked_to_eof_：本次 seek 落在片尾附近（executeSeek 置位，渲染线程
    //   A13 / adoptSeekLandingClock / handleEof 消费并清除）。
    // reached_eof_by_seek_：seek 目标 >= duration-1s（demux 线程写；渲染线程
    //   在 A13 与 handleEof 读，用于"留时间显示末帧"）。
    // 跨线程（demux 写 / 渲染读+清）⇒ 原子化后并入本域，写点随迁。
    std::atomic<bool> just_seeked_to_eof_{false};
    std::atomic<bool> reached_eof_by_seek_{false};

    // ---- 纯状态迁移（原 AsyncPipeline 内联序列逐字迁移，调用点与线程不变）----

    // load() 复位：上一片的请求/排队锚点/意图不带进新片（原 246-248 行）。
    void resetForLoad();

    // 【修改398】松手结算请求投递（任意线程）：只记快照与标记，不投 seek 请求。
    void postSettleRequest();

    // 【修改398】demux 线程消费：静默窗未过 → 继续等；之后又有新 KeyDown
    //（seq 变化）→ 丢弃；上一次 seek 已精确 → 不补跳（单发/慢点按不额外多跳）。
    // 返回 true 时 *target = 累积目标（seek_intent_time_，不随落点回写）。
    bool takeSettleRequest(double* target, long long now_ms);

    // seek() 的状态记账（原 seek() 主体状态段）：连击覆盖写请求目标、
    // 预置显示意图（target/intent/just_seeked）、首个请求记 post_ms、
    // 置 in_flight。调用方须先完成 video_queue_->clear()（唤醒 demux），
    // pending 最后置位 ⇒ demux 消费时意图必已可见（原顺序保持）。
    void postRequest(double target_pts);

    // demuxLoop 顶部消费：pending 在则取目标并清 pending（原 2844-2846）。
    bool takePendingRequest(double* target);

    // 【2026-11-06 控制面】可中断的等拍睡眠（demux 线程用，替代 throttle 的
    // sleep_for(10ms)）：只有请求投递会提前唤醒，稳态等待时长不变。
    // 线程归属：仅 demux 线程调用；wait_mu_/wait_cv_ 只保护这一个等待点。
    void sleepUnlessPending(int ms);
    // 请求投递后的唤醒（postRequest / postSettleRequest 尾部调用）。
    void notifyRequestWaiters();

    // 排队时长锚点取走（exchange(0)，原 2859 行）。
    long long takeQueuedPostMs();

    // seek 代数递增（原 executeSeek 首行）：渲染等待循环据此逃逸旧坐标系。
    void bumpGen();

    // demuxer_.seek 失败回滚（原 2182-2187）：撤销预置意图 + 取消 trim/决策。
    void rollbackOnSeekFailure();

    // 关键帧模式收口（原 4257-4260 / 失败分支共用）：取消视频裁剪与音频决策。
    // 顺序契约：先写裁剪阈值/精确标记，最后 release 清 pending——音频线程
    // acquire 看到 false 时前两者已可见。
    void cancelTrimToKeyframe();

    // 【F1】精确追赶超预算放弃、落点落后目标超过 1.2 帧时置位：松手结算补一次
    // 精确 seek 到累积目标（与 decideTrimBudget 现场取消同口径）。demux 线程调用。
    void markNeedSettle() { need_settle_ = true; }

    // 精确 seek 布防（原 2220-2225）：trim 区间 + 预算 + 帧间隔 + 精确标记清位。
    void armTrimRegion(double target_pts, bool can_trim, double budget_ms,
                       double frame_dur);

    // 音频统一决策布防（原 2232-2251）：decide pending、门控重试清零、
    // 落点未知、决策 deadline（+1s）、追赶墙钟 deadline（budget+200ms）、
    // 落点锚点待定。调用方须先 audio_decoder_.setTrimUntil(-1.0)。
    void armAudioDecideAndDeadline(bool can_trim, double budget_ms);

    // executeSeek 成功路径记账（原 2288-2300）：显示意图三连写 + 请求时刻。
    void noteExecuteTarget(double target_pts);

    // 完成事件记账（原 2322-2323）：渲染线程 dispatchPluginEvent 消费。
    void noteSeekDone(double target_pts);

    // demux 线程：首个解码帧(K)现场决策是否追赶到目标（原 3024-3053 的
    // 状态与决策段；av 帧读取与 audio_decoder_ 副作用留调用方）。
    // 返回 keep=true 表示精确模式继续丢弃到 T；false 已当场取消裁剪。
    bool takeTrimDecidePending();
    bool decideTrimBudget(double keyframe_sec, double trim_target,
                          double avg_decode_ms);

    // 音频裁剪落定（原 3060-3067）：精确标记 + release 清 pending + 日志。
    // 调用方须先 audio_decoder_.setTrimUntil(keep ? trim_v : -1.0)。
    void settleAudioDecide(double trim_value);

private:
    // 【2026-11-06 控制面】只用于 sleepUnlessPending 这一个等待点：
    // 谓词读 seek_req_pending_/settle_req_pending_，投递侧 notify_all。
    std::mutex wait_mu_;
    std::condition_variable wait_cv_;
};

}} // namespace jishi::pipeline

#endif // PIPELINE_SEEK_COORDINATOR_H
