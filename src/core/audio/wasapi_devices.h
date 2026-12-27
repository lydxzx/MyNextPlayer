#ifndef WASAPI_DEVICES_H
#define WASAPI_DEVICES_H

#include <atomic>
#include <string>
#include <vector>

#include <mmdeviceapi.h>

#include "audio/audio_device_resolve.h"

namespace jishi {
namespace audio {

std::wstring wasapiUtf8ToWide(const std::string& text);
std::vector<AudioDeviceInfo> enumerateWasapiOutputDevices(
    IMMDeviceEnumerator* enumerator);
// 创建默认端点变化监听对象：内部自持状态标志，不引用外部对象成员地址，
// 注销后迟到的 COM 回调只会写监听对象自身的 atomic（由 COM 引用计数保活）。
IMMNotificationClient* createDefaultDeviceNotify();
// 读取并清零监听对象内部的变化标志（notify 须由 createDefaultDeviceNotify 创建）。
bool consumeDefaultDeviceChanged(IMMNotificationClient* notify);
HRESULT registerDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                    IMMNotificationClient* notify);
HRESULT unregisterDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                      IMMNotificationClient* notify);

}  // namespace audio
}  // namespace jishi

#endif
