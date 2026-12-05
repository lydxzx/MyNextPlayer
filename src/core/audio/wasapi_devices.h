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
IMMNotificationClient* createDefaultDeviceNotify(std::atomic<bool>* changed);
HRESULT registerDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                    IMMNotificationClient* notify);
HRESULT unregisterDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                      IMMNotificationClient* notify);

}  // namespace audio
}  // namespace jishi

#endif
