#ifndef MNP_PRESENT_SYNC_H
#define MNP_PRESENT_SYNC_H

/* Windows-only per-frame present feedback (第 10 章 A).
   Pairs the QPC taken after Present returns with the next real vblank QPC
   (both sources already exist: [MNPPRES] / [MNPVBLK] and the D3D11 vblankLoop),
   then reports the A/V error at the moment the frame is actually scanned out.

   Disabled by default; MNP_AVDISP=1 enables. MNP_AVDISP_FAKE_MS=<ms> is a
   test-only offset used by bench/verify_avdisp.sh to prove the reading moves. */
#ifdef _WIN32
#ifdef __cplusplus
extern "C" {
#endif

int  mnp_present_sync_enabled(void);
void mnp_present_sync_submit(double video_time, double audio_time);
void mnp_present_sync_vblank(long long qpc);
long long mnp_present_sync_last_vblank_steady_ns(void);

#ifdef __cplusplus
}
#endif
#else
static inline int  mnp_present_sync_enabled(void) { return 0; }
static inline void mnp_present_sync_submit(double v, double a) { (void)v; (void)a; }
static inline void mnp_present_sync_vblank(long long q) { (void)q; }
static inline long long mnp_present_sync_last_vblank_steady_ns(void) { return 0; }
#endif

#endif /* MNP_PRESENT_SYNC_H */
