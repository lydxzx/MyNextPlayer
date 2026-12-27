#include "wasapi_devices.h"

#include <cstdio>
#include <type_traits>
#include <utility>

#include <propsys.h>

namespace jishi {
namespace audio {

namespace {

std::string wideToUtf8(const wchar_t* text) {
    if (!text) return {};
    const int length = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0,
                                           nullptr, nullptr);
    if (length <= 1) return {};
    std::string out(static_cast<size_t>(length - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, &out[0], length, nullptr, nullptr);
    return out;
}

std::string friendlyNameOf(IMMDevice* device) {
    if (!device) return {};
    IPropertyStore* store = nullptr;
    if (FAILED(device->OpenPropertyStore(STGM_READ, &store)) || !store) return {};
    std::string out;
    DWORD count = 0;
    store->GetCount(&count);
    for (DWORD i = 0; i < count && out.empty(); ++i) {
        PROPERTYKEY key;
        if (FAILED(store->GetAt(i, &key))) continue;
        if (key.fmtid.Data1 != 0xa45c254e || key.pid != 14) continue;
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(store->GetValue(key, &value)) && value.vt == VT_LPWSTR) {
            out = wideToUtf8(value.pwszVal);
        }
        PropVariantClear(&value);
    }
    store->Release();
    return out;
}

std::string idOf(IMMDevice* device) {
    if (!device) return {};
    LPWSTR id = nullptr;
    std::string out;
    if (SUCCEEDED(device->GetId(&id)) && id) {
        out = wideToUtf8(id);
        CoTaskMemFree(id);
    }
    return out;
}

template <typename E, typename = void>
struct HasRegisterCallback : std::false_type {};

template <typename E>
struct HasRegisterCallback<E,
    std::void_t<decltype(&E::RegisterEndpointNotificationCallback)>>
    : std::true_type {};

template <typename E>
HRESULT registerNotify(E* enumerator, IMMNotificationClient* notify) {
    if constexpr (HasRegisterCallback<E>::value) {
        return enumerator->RegisterEndpointNotificationCallback(notify);
    } else {
        return enumerator->RegisterEndpointNotificationData(notify);
    }
}

template <typename E>
HRESULT unregisterNotify(E* enumerator, IMMNotificationClient* notify) {
    if constexpr (HasRegisterCallback<E>::value) {
        return enumerator->UnregisterEndpointNotificationCallback(notify);
    } else {
        return enumerator->UnregisterEndpointNotificationData(notify);
    }
}

inline constexpr bool kPvcKeyByValue = std::is_same_v<
    HRESULT (STDMETHODCALLTYPE IMMNotificationClient::*)(LPCWSTR, PROPERTYKEY),
    decltype(&IMMNotificationClient::OnPropertyValueChanged)>;
using PvcKeyParam = std::conditional_t<kPvcKeyByValue,
                                       const PROPERTYKEY, const PROPERTYKEY&>;

class DefaultDeviceNotify final : public IMMNotificationClient {
public:
    DefaultDeviceNotify() = default;

    STDMETHODIMP QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) {
            *out = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    STDMETHODIMP_(ULONG) Release() override {
        // COM 契约：引用计数归零必须自销毁，否则每次 open/close 泄漏一个
        // DefaultDeviceNotify（new 出来、close 时仅 Release 一次）。
        const ULONG n = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (n == 0) delete this;
        return n;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
        if (flow == eRender) changed_.store(true, std::memory_order_relaxed);
        return S_OK;
    }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, PvcKeyParam) override { return S_OK; }

    bool takeChanged() {
        return changed_.exchange(false, std::memory_order_relaxed);
    }

private:
    // 状态存放在监听对象自身（生命周期由 COM AddRef/Release 保活）：
    // 即使注销回调后仍有在飞的 RPC 回调，也绝不会写外部已析构的宿主地址。
    std::atomic<bool> changed_{false};
    std::atomic<ULONG> refs_{1};
};

}  // namespace

std::wstring wasapiUtf8ToWide(const std::string& text) {
    if (text.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (length <= 0) return {};
    std::wstring out(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, &out[0], length);
    out.resize(out.size() - 1);
    return out;
}

std::vector<AudioDeviceInfo> enumerateWasapiOutputDevices(
    IMMDeviceEnumerator* enumerator) {
    std::vector<AudioDeviceInfo> out;
    if (!enumerator) return out;
    std::string default_id;
    IMMDevice* default_device = nullptr;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &default_device)) &&
        default_device) {
        default_id = idOf(default_device);
        default_device->Release();
    }

    IMMDeviceCollection* collection = nullptr;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &collection)) ||
        !collection) {
        return out;
    }
    UINT count = 0;
    collection->GetCount(&count);
    for (UINT i = 0; i < count; ++i) {
        IMMDevice* device = nullptr;
        if (FAILED(collection->Item(i, &device)) || !device) continue;
        AudioDeviceInfo info;
        info.id = idOf(device);
        info.name = friendlyNameOf(device);
        if (info.name.empty()) info.name = info.id;
        info.is_default = !default_id.empty() && info.id == default_id;
        device->Release();
        out.push_back(std::move(info));
    }
    collection->Release();
    return out;
}

IMMNotificationClient* createDefaultDeviceNotify() {
    return new DefaultDeviceNotify();
}

bool consumeDefaultDeviceChanged(IMMNotificationClient* notify) {
    if (!notify) return false;
    return static_cast<DefaultDeviceNotify*>(notify)->takeChanged();
}

HRESULT registerDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                    IMMNotificationClient* notify) {
    return enumerator ? registerNotify(enumerator, notify) : E_POINTER;
}

HRESULT unregisterDefaultDeviceNotify(IMMDeviceEnumerator* enumerator,
                                      IMMNotificationClient* notify) {
    return enumerator ? unregisterNotify(enumerator, notify) : E_POINTER;
}

}  // namespace audio
}  // namespace jishi
