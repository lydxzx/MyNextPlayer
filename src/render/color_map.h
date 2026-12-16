#ifndef MNP_COLOR_MAP_H
#define MNP_COLOR_MAP_H

// AVFrame 色彩标记 → MNP_CSP_*/MNP_RANGE_*/MNP_TRC_* 纯映射（头文件内联，
// 供逻辑单测直含；与 renderer.cpp 原有静态实现逐字等价）。
//   - colorspace：显式矩阵直通；UNSPECIFIED/default 按行业惯例启发式：
//     HD(>=720) 视为 709，SD 视为 601
//   - range：JPEG/full → FULL，其余 LIMITED
//   - trc：SMPTE2084 → PQ，ARIB STD-B67 → HLG，其余 SDR

#include <libavutil/pixfmt.h>

#include "video/out/gpu_api.h"

namespace jishi {
namespace render {

inline int mapColorSpace(AVColorSpace cs, int height) {
    switch (cs) {
        case AVCOL_SPC_BT709:
            return MNP_CSP_BT709;
        case AVCOL_SPC_BT2020_NCL:
        case AVCOL_SPC_BT2020_CL:
            return MNP_CSP_BT2020;
        case AVCOL_SPC_BT470BG:
        case AVCOL_SPC_SMPTE170M:
            return MNP_CSP_BT601;
        case AVCOL_SPC_UNSPECIFIED:
        default:
            return (height >= 720) ? MNP_CSP_BT709 : MNP_CSP_BT601;
    }
}

inline int mapColorRange(AVColorRange r) {
    return (r == AVCOL_RANGE_JPEG) ? MNP_RANGE_FULL : MNP_RANGE_LIMITED;
}

inline int mapColorTRC(AVColorTransferCharacteristic trc) {
    switch (trc) {
        case AVCOL_TRC_SMPTE2084:
            return MNP_TRC_PQ;
        case AVCOL_TRC_ARIB_STD_B67:
            return MNP_TRC_HLG;
        default:
            return MNP_TRC_SDR;
    }
}

}  // namespace render
}  // namespace jishi

#endif  // MNP_COLOR_MAP_H
