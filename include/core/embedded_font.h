// 内嵌字体（构建期由 cmake/embed_font.py 编进二进制）的统一访问口。
//
// 用途：OSD 图标字形（▶ ▮ ×）在系统字体里不一定存在——系统装了多少字体都
// 可能与这几个码点无关，所以这几处必须由二进制自带的字体兜底，且运行时
// 不读任何外部 .ttf。系统字体覆盖得住时优先用系统的（见各渲染路径）。
#ifndef MNP_CORE_EMBEDDED_FONT_H
#define MNP_CORE_EMBEDDED_FONT_H

#include <cstddef>

namespace jishi { namespace font {

// 内嵌字体的字族名（libass/GDI/Xft 都按名字引用）。
const char* embeddedFontFamily();

// 内嵌字体字节与其长度；未编入时返回 nullptr / 0。
const unsigned char* embeddedFontData();
std::size_t embeddedFontSize();

// 是否真的编进了二进制（正式构建恒为 true；手工关闭嵌入时会得到 false，
// 各路径据此决定是否报错/降级）。
bool hasEmbeddedFont();

}}  // namespace jishi::font

#endif  // MNP_CORE_EMBEDDED_FONT_H
