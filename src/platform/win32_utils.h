#ifndef WIN32_UTILS_H
#define WIN32_UTILS_H

#include <cstdint>
#include <string>

#include <windows.h>

#include "platform/mnp_event.h"

namespace jishi {
namespace platform {

std::wstring utf8ToWide(const char* text);
std::string wideToUtf8(const wchar_t* text, int length);
uint64_t steadyMs();
int win32DpiOfWindow(HWND window);
MnpKey vkToMnpKey(WPARAM key);

}  // namespace platform
}  // namespace jishi

#endif
