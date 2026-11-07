#ifndef MNP_RENDER_PUBLIC_H
#define MNP_RENDER_PUBLIC_H

/* libmnp 公开入口：宿主 GL 渲染（渲染 ABI v3）。
 * 形态与 mpv 的 render API 相同：引擎 headless，宿主提供 GL 3.3 Core
 * 上下文并逐帧调用 mnp_render_gl_render_frame。 */
#include "mnp/version.h"
#include "control/mnp_render.h"

#endif /* MNP_RENDER_PUBLIC_H */
