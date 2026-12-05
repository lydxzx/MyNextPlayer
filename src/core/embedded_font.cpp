#include "core/embedded_font.h"

#ifdef MNP_OSD_FONT_EMBEDDED
// 构建期由 cmake/embed_font.py 生成（${CMAKE_BINARY_DIR}/generated/osd_font_data.cpp）
extern const unsigned char kOsdFontData[];
extern const size_t kOsdFontSize;
#endif

namespace jishi { namespace font {

const char* embeddedFontFamily() { return "DejaVu Serif"; }

const unsigned char* embeddedFontData() {
#ifdef MNP_OSD_FONT_EMBEDDED
    return kOsdFontData;
#else
    return nullptr;
#endif
}

std::size_t embeddedFontSize() {
#ifdef MNP_OSD_FONT_EMBEDDED
    return kOsdFontSize;
#else
    return 0;
#endif
}

bool hasEmbeddedFont() { return embeddedFontData() != nullptr && embeddedFontSize() > 0; }

}}  // namespace jishi::font
