#ifndef MNP_WIN_VSYNC_TRACE_H
#define MNP_WIN_VSYNC_TRACE_H

/* Windows-only helpers shared by the GL/Vulkan present path and the D3D11
   backend. Empty header on other platforms, so C sources can include it
   inside #ifdef _WIN32. */
#ifdef _WIN32
#ifdef __cplusplus
extern "C" {
#endif

/* Nanoseconds per composition refresh; 0 = unknown. Same source as the
   D3D11 backend uses: DwmGetCompositionTimingInfo's rational rateRefresh. */
long long mnp_win_vsync_ns(void* ctx);

/* Call immediately after SwapBuffers returns. First call starts the
   [MNPVBLK] observer (DXGI desktop output) and prints the qpc_freq /
   observer-start lines; later calls print the seq= q= present line.
   No-op unless MNP_PRESENT_TRACE / MNP_AVDISP / MNP_PACE_PHASE_LOCK. */
void mnp_win_present_trace_mark(void);

#ifdef __cplusplus
}
#endif
#endif /* _WIN32 */
#endif /* MNP_WIN_VSYNC_TRACE_H */
