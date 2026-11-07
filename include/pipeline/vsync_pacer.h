#ifndef JISHI_PIPELINE_VSYNC_PACER_H
#define JISHI_PIPELINE_VSYNC_PACER_H
// 【#104 第一步：只做纯函数，先不碰渲染循环】
//
// 要解决的问题（#103 实测，bench/cadence_stats.py）：4K 23.976fps 跑在 59.997Hz 上，
// 每帧实际停留 2 或 3 个 vsync，**贴栅格率 91.1%**（说明节拍是被 vsync 锁住的），
// 但"这次停 2 还是停 3"的排布**近乎随机**：同值游程 ≥2 占 41.6%，而
//   理想（确定性 Bresenham 排布）≈ 0.5%，随机 = 51.0%。
// 根因：每帧停多久是 `delayMsFor(diff)` 决定的，而 diff 来自 10ms 量子的音频时钟
// （#98 实测 padms 恒定 12.0ms、时钟步进 0.010s）加睡过头 ⇒ 落在栅格上的相位是抖的，
// 2/3 的选择就跟着抖。
//
// 这个类只回答一件事：**第 k 帧应该落在第几个 vsync 上**。整数累加，不用浮点累加
// （浮点每帧加 ratio 在百万帧后会漂出半格；这里用 round(k·frame/vsync) 的整数形式）。
// 接线（用它取代"按音频时钟睡到到期"）是下一步，且必须与音频漂移修正成对做——
// 只锁画面会让画面与声音慢慢分家，那正是 mpv display-resume 要同时改音频速率的原因。
//
// 判据：tests/test_vsync_pacer.cpp（logic 标签）——含"理想排布的游程占比必须远小于
// 实测 41.6%"这条**预测性**断言：它先证明"照这个函数排布就能把不规则性拿掉"，
// 再决定要不要动循环。做不到就不做第二步，省一次架构风险。
#include <cstdint>

namespace jishi {
namespace pipeline {

class VsyncPacer {
public:
    // vsync_ns：一个 vsync 的纳秒数（59.997Hz ⇒ ≈16668000）
    // frame_ns ：一帧内容的纳秒数（23.976fps ⇒ 1001/24000 s ≈ 41708333）
    VsyncPacer(long long vsync_ns, long long frame_ns)
        : vsync_(vsync_ns), frame_(frame_ns) {}

    // 第 k 帧（k≥0，k 是本次会话内的帧序号）的目标 vsync 序号 = round(k·frame/vsync)。
    // 溢出边界：k·frame·2 在 k≤2×10⁸（约 24fps 跑 97 天）内不溢出 int64。
    long long slot(long long k) const {
        if (vsync_ <= 0 || frame_ <= 0) return k;      // 参数非法 ⇒ 逐帧一格，绝不崩
        if (k <= 0) return 0;
        return (2 * k * frame_ + vsync_) / (2 * vsync_);
    }

    // 第 k 帧停留几个 vsync（k≥1）。k=0 返回它自己的槽位差（无意义，给 0）。
    long long hold(long long k) const {
        if (k <= 0) return 0;
        return slot(k) - slot(k - 1);
    }

    // 漂移修正量：音频时钟与栅格已经差 drift_vsyncs 格（可为小数），需要把整条序列
    // 平移几格。四舍五入**远离零**（±0.5 都算一格），因为"差半格"意味着下一帧就会
    // 提前/滞后一个整格，先把锚点挪对更省一次抖动。
    static long long shiftFor(double drift_vsyncs) {
        if (drift_vsyncs >= 0.0) return (long long)(drift_vsyncs + 0.5);
        return (long long)(drift_vsyncs - 0.5);
    }

    // 离线预演：前 n 帧的排布统计（用来在**改循环之前**回答"这样排能不能把
    // 同值游程压下去"）。twos/threes 是停留 2/3 格的帧数，run2plus 是"与前一帧
    // 停留格数相同"的帧占比（#103 的指标同名同算法，可直接与实测 41.6% 比）。
    struct Pattern {
        long long n = 0;        // 参与统计的帧数（hold 有定义的帧）
        long long twos = 0;
        long long threes = 0;
        long long other = 0;    // 既不是 2 也不是 3 ⇒ 排布超出预期，必须被测试抓到
        long long run2plus = 0; // 与前一帧停留格数相同的帧数
        long long max_run = 0;  // 最长同值游程
        double run2plus_pct = 0.0;
    };
    Pattern preview(long long n) const {
        Pattern p;
        if (n < 2) return p;
        long long prev = -1, run = 0;
        for (long long k = 1; k <= n; ++k) {
            const long long h = hold(k);
            p.n++;
            if (h == 2) p.twos++; else if (h == 3) p.threes++; else p.other++;
            if (h == prev) {
                run++;
                p.run2plus++;               // 第 2 个（及以后）与前一帧同格的才算
            } else {
                if (run > p.max_run) p.max_run = run;
                prev = h; run = 1;
            }
        }
        if (run > p.max_run) p.max_run = run;
        p.run2plus_pct = p.n ? 100.0 * (double)p.run2plus / (double)p.n : 0.0;
        return p;
    }

    // ── 接线用（#104 第二步）：把"这一帧什么时候醒"落到整格上 ──────────────
    // 现在睡的是 diff 的原值，于是相邻两次醒来的间隔是 32.19ms 这种**非整格**的数
    // （#105 用显示器自己报的栅格量到：1.932 格）。间隔带小数 ⇒ 呈现相位每帧往前游走，
    // 攒够一格就有一帧少停一个 vsync ⇒ 停错格（4K 47~56%、30fps 对照 27~32%）。
    //
    // 【为什么锚点是固定的 anchor 而不是"上一次醒来的时刻"】若每帧都拿
    // `now + diff` 当到期时刻，就把那个 10ms 量子的音频时钟**原样请了回来**——那正是
    // 41.6%/47~56% 的成因。这里的到期时刻只由 **PTS 与锚点**推出（`due = wall0 +
    // (video_time − media0)`），所以 n 的序列由内容帧率与栅格之比唯一决定（= Bresenham），
    // 而音频误差只能通过 `reanchor()` **整格**地搬动锚点：小于半格不动，动就动一整格。
    //
    // 递推性质（tests/test_vsync_pacer.cpp ⑧）：23.976@59.997 两万次得
    // 格差 2:9953 / 3:10047（3 占比 0.5024 与 ratio 小数部分吻合）、零停留 0 次；
    // 30fps@60Hz 格差恒 2。栅格或锚点未知时 **valid=false**，调用方必须退回原逻辑
    // （n 本身可以是 0 或负，不能拿来当"接管与否"的旗——第一版就是这么混用的）。
    struct Pace {
        bool valid = false;         // false ⇒ 栅格/锚点未知，调用方必须走原逻辑
        long long n = 0;            // 锚点之后的第几格（可为 0 或负，不拿来当"接管与否"的旗）
        long long target_ns = 0;    // 本帧的目标醒来时刻（墙上单调时钟，锚点+整格）
        long long sleep_ns = 0;     // target − now，已夹到 ≥0
        double resid_ms = 0.0;      // target − due：整格化引入的偏差（|·| ≤ 半格）
    };
    static Pace paceFor(long long due_wall_ns, long long now_wall_ns,
                        long long anchor_ns, long long vsync_ns) {
        Pace p;
        if (vsync_ns <= 0 || anchor_ns <= 0 || due_wall_ns <= 0) return p;
        p.valid = true;
        const long long span = due_wall_ns - anchor_ns;
        long long n = span >= 0 ? (2 * span + vsync_ns) / (2 * vsync_ns)
                                : -((-2 * span + vsync_ns) / (2 * vsync_ns));
        const long long wake = anchor_ns + n * vsync_ns;
        p.n = n;
        p.target_ns = wake;
        p.sleep_ns = wake > now_wall_ns ? wake - now_wall_ns : 0;
        p.resid_ms = (double)(wake - due_wall_ns) / 1e6;
        return p;
    }

    // 【#107 为什么这里没有"音频校正"】原本有一个 reanchor()：按音频误差把锚点
    // 整格搬一搬。写成断言一验就穿帮了（tests ⑧ 的最后一条）：
    //     n' = round((due − (anchor + k·vs))/vs) = n − k
    //     target' = (anchor + k·vs) + (n − k)·vs = anchor + n·vs = target
    // **整格平移锚点对 target 是恒等变换** ⇒ 那一路对逐帧落点毫无影响，连"会不会
    // 来回抖"都问不出来（实测那批 40s 里"整格平移 13~26 次/累计 1~2 格"全是记账，
    // 两批之间的差别是 4K 场景自身的场间散布，不是它造成的）。所以整段删掉，
    // 不留在热路径上假装在纠偏。
    // 那音频漂移由谁管？**粗校正仍在 FrameScheduler**：|diff| > 100ms 时它走
    // Wait/DropOne/BatchDrop（那条路逐帧重读音频时钟，是闭环）。节拍器只接管
    // ≤100ms 的那一档——也就是只决定"这一帧落在哪个 vsync 上"，不承担长期跟音频。
    // 真要细调，正确做法是给 target 加一个**亚格**相位偏置（不是整格搬锚点），
    // 那需要单独量，本轮不做。
    long long vsyncNs() const { return vsync_; }
    long long frameNs() const { return frame_; }

private:
    long long vsync_;
    long long frame_;
};

}  // namespace pipeline
}  // namespace jishi

#endif  // JISHI_PIPELINE_VSYNC_PACER_H
