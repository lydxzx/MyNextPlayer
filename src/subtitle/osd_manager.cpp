#include "osd_manager.h"
#include "render/subtitle_renderer.h"

namespace jishi {
namespace subtitle {

OsdManager::OsdManager() {
}

OsdManager::~OsdManager() {
}

void OsdManager::setSubtitleRenderer(jishi::render::SubtitleRenderer* renderer) {
    renderer_ = renderer;
}

void OsdManager::show_osd(const std::string& text, double current_time_sec, int duration_ms, int position) {
    if (renderer_) {
        renderer_->addOsdEvent(text, current_time_sec, duration_ms, position);
    }
}

void OsdManager::clear_osd() {
    if (renderer_) {
        renderer_->clearOsdEvents();
    }
}

} // namespace subtitle
} // namespace jishi
