#include <winsock2.h>
#include <ws2bth.h>

#include "Bluetooth.h"
#include "AudioPolicy.h"
#include "BluetoothPolicy.h"
#include "Profile.h"

#include <winioctl.h>
#include <bluetoothapis.h>
#include <roapi.h>

#pragma warning(push)
#pragma warning(disable : 4061 4100 4265 4365 4371 4458 4464 4619 4668 4986 5026 5027 5204 5220 5246)
#include <windows.devices.bluetooth.h>
#include <windows.devices.enumeration.h>
#include <windows.devices.radios.h>
#pragma warning(pop)

#include <wrl/client.h>
#include <wrl/event.h>
#include <wrl/implements.h>
#include <wrl/wrappers/corewrappers.h>

#include <algorithm>
#include <cstdio>
#include <cwchar>
#include <cstring>
#include <cwctype>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

using Microsoft::WRL::ComPtr;
using ABI::Windows::Foundation::AsyncStatus;
using ABI::Windows::Foundation::IAsyncInfo;

namespace {

using bluetooth_policy::AddressFromTaggedId;
using bluetooth_policy::AddressFromTwelveHex;
using bluetooth_policy::AudioFallbackMode;
using bluetooth_policy::AudioPagePlan;
using bluetooth_policy::ChooseConnectRoute;
using bluetooth_policy::ComputeAudioPagePlan;
using bluetooth_policy::ComputeDisconnectGuardPlan;
using bluetooth_policy::ConnectRoute;
using bluetooth_policy::ContainsInsensitive;
using bluetooth_policy::DisconnectGuardPlan;
using bluetooth_policy::EnqueueJob;
using bluetooth_policy::EnqueueOutcome;
using bluetooth_policy::GuardRedropMode;
using bluetooth_policy::Job;
using bluetooth_policy::JobKind;
using bluetooth_policy::LooksLikeAddress;
using bluetooth_policy::ParseBluetoothAddress;
using bluetooth_policy::RadioDevice;
using bluetooth_policy::SameDevice;
using bluetooth_policy::ShouldForceWinRtRefreshAfter;
using bluetooth_policy::ShouldRunPostConnectServiceFallback;
using bluetooth_policy::StripProfileSuffix;
using bluetooth_policy::UpsertDevice;

constexpr DWORD kOpTimeoutMs = bluetooth_policy::kOpTimeoutMs;
constexpr DWORD kStatusTimeoutMs = bluetooth_policy::kStatusTimeoutMs;
constexpr DWORD kPairTimeoutMs = bluetooth_policy::kPairTimeoutMs;
constexpr DWORD kDisconnectWaitMs = bluetooth_policy::kDisconnectWaitMs;
constexpr DWORD kToggleLinkWaitMs = bluetooth_policy::kToggleLinkWaitMs;
constexpr DWORD kToggleTotalWaitMs = bluetooth_policy::kToggleTotalWaitMs;
constexpr DWORD kTaskJoinMs = bluetooth_policy::kTaskJoinMs;
constexpr DWORD kTaskChainWaitMs = bluetooth_policy::kTaskChainWaitMs;
// KSPROPSETID_BtAudio (shared/ksmedia.h, 7FA06C40-B8F6-4C7E-8556-E8C33A12E54D).
constexpr GUID kKsPropSetBtAudio = {0x7fa06c40, 0xb8f6, 0x4c7e, {0x85, 0x56, 0xe8, 0xc3, 0x3a, 0x12, 0xe5, 0x4d}};
constexpr ULONG kKsPropOneShotReconnect = 0;  // KSPROPERTY_ONESHOT_RECONNECT
constexpr ULONG kKsPropOneShotDisconnect = 1; // KSPROPERTY_ONESHOT_DISCONNECT
// Graceful audio disconnect: profiles close and the ACL usually drops within
// ~1 s; past this the link is forced down with the disconnect IOCTL.
constexpr DWORD kKsDisconnectWaitMs = bluetooth_policy::kKsDisconnectWaitMs;
constexpr ULONG kKsPropertyTypeGet = 0x00000001; // KSPROPERTY_TYPE_GET
constexpr DWORD kAudioReadyWaitMs = bluetooth_policy::kAudioReadyWaitMs;
constexpr DWORD kAudioReadyRetryKsMs = bluetooth_policy::kAudioReadyRetryKsMs;
constexpr DWORD kAudioReadyPollMs = bluetooth_policy::kAudioReadyPollMs;
constexpr int kMaxRefreshRetries = bluetooth_policy::kMaxRefreshRetries;
constexpr DWORD kRefreshRetryMs = bluetooth_policy::kRefreshRetryMs;
constexpr size_t kMaxPaired = bluetooth_policy::kMaxPaired;
constexpr size_t kMaxDiscovered = bluetooth_policy::kMaxDiscovered;

// Discovery watcher: the selector shape BluetoothDevice / BluetoothLEDevice
// GetDeviceSelectorFromPairingState(false) produce. The IssueInquiry terms
// make Windows actively scan (classic inquiry + LE active scan); without them
// only devices another scanner (Settings) had already found ever appeared.
constexpr wchar_t kBluetoothAqs[] =
    L"(System.Devices.Aep.ProtocolId:=\"{e0cbf06c-cd8b-4647-bb8a-263b43f0f974}\" AND "
    L"(System.Devices.Aep.IsPaired:=System.StructuredQueryType.Boolean#False OR "
    L"System.Devices.Aep.Bluetooth.IssueInquiry:=System.StructuredQueryType.Boolean#True)) OR "
    L"(System.Devices.Aep.ProtocolId:=\"{bb7bb05e-5972-42b5-94fc-76eaa7084d49}\" AND "
    L"(System.Devices.Aep.IsPaired:=System.StructuredQueryType.Boolean#False OR "
    L"System.Devices.Aep.Bluetooth.Le.IssueInquiry:=System.StructuredQueryType.Boolean#True))";

#ifndef FILE_DEVICE_BLUETOOTH
#define FILE_DEVICE_BLUETOOTH 0x00000041
#endif
constexpr DWORD kDisconnectIoctl = CTL_CODE(FILE_DEVICE_BLUETOOTH, 0x03, METHOD_BUFFERED, FILE_ANY_ACCESS);

using RadioListAsync = __FIAsyncOperation_1___FIVectorView_1_Windows__CDevices__CRadios__CRadio;
using RadioList = __FIVectorView_1_Windows__CDevices__CRadios__CRadio;
using AccessAsync = __FIAsyncOperation_1_Windows__CDevices__CRadios__CRadioAccessStatus;
using DeviceListAsync = __FIAsyncOperation_1_Windows__CDevices__CEnumeration__CDeviceInformationCollection;
using DeviceList = __FIVectorView_1_Windows__CDevices__CEnumeration__CDeviceInformation;
using DeviceAsync = __FIAsyncOperation_1_Windows__CDevices__CEnumeration__CDeviceInformation;
using PairAsync = __FIAsyncOperation_1_Windows__CDevices__CEnumeration__CDevicePairingResult;
using PropertyMap = __FIMapView_2_HSTRING_IInspectable;
using AddedHandler =
    __FITypedEventHandler_2_Windows__CDevices__CEnumeration__CDeviceWatcher_Windows__CDevices__CEnumeration__CDeviceInformation;
using UpdatedHandler =
    __FITypedEventHandler_2_Windows__CDevices__CEnumeration__CDeviceWatcher_Windows__CDevices__CEnumeration__CDeviceInformationUpdate;
using StoppedHandler = __FITypedEventHandler_2_Windows__CDevices__CEnumeration__CDeviceWatcher_IInspectable;
using ClassicDeviceAsync = __FIAsyncOperation_1_Windows__CDevices__CBluetooth__CBluetoothDevice;
using LeDeviceAsync = __FIAsyncOperation_1_Windows__CDevices__CBluetooth__CBluetoothLEDevice;
using GattAsync =
    __FIAsyncOperation_1_Windows__CDevices__CBluetooth__CGenericAttributeProfile__CGattDeviceServicesResult;

GUID ServiceUuid(unsigned short shortId) noexcept {
    return GUID{shortId, 0x0000, 0x1000, {0x80, 0x00, 0x00, 0x80, 0x5F, 0x9B, 0x34, 0xFB}};
}

std::wstring HStringToWide(HSTRING value) {
    if (value == nullptr) {
        return {};
    }
    UINT32 length = 0;
    const wchar_t* raw = WindowsGetStringRawBuffer(value, &length);
    if (raw == nullptr || length == 0) {
        return {};
    }
    return std::wstring(raw, length);
}

class HStringIterator : public Microsoft::WRL::RuntimeClass<
                            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
                            ABI::Windows::Foundation::Collections::IIterator<HSTRING>> {
    InspectableClass(L"Hoverdock.HStringIterator", BaseTrust)

public:
    explicit HStringIterator(std::vector<std::wstring> items) : m_items(std::move(items)) {}

    HRESULT STDMETHODCALLTYPE get_Current(HSTRING* current) override {
        if (current == nullptr) {
            return E_POINTER;
        }
        *current = nullptr;
        if (m_index >= m_items.size()) {
            return E_BOUNDS;
        }
        const std::wstring& item = m_items[m_index];
        return WindowsCreateString(item.data(), static_cast<UINT32>(item.size()), current);
    }

    HRESULT STDMETHODCALLTYPE get_HasCurrent(boolean* hasCurrent) override {
        if (hasCurrent == nullptr) {
            return E_POINTER;
        }
        *hasCurrent = m_index < m_items.size() ? TRUE : FALSE;
        return S_OK;
    }

    HRESULT STDMETHODCALLTYPE MoveNext(boolean* hasCurrent) override {
        if (hasCurrent == nullptr) {
            return E_POINTER;
        }
        if (m_index < m_items.size()) {
            ++m_index;
        }
        *hasCurrent = m_index < m_items.size() ? TRUE : FALSE;
        return S_OK;
    }

private:
    std::vector<std::wstring> m_items;
    size_t m_index = 0;
};

class HStringIterable : public Microsoft::WRL::RuntimeClass<
                            Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::WinRt>,
                            ABI::Windows::Foundation::Collections::IIterable<HSTRING>> {
    InspectableClass(L"Hoverdock.HStringIterable", BaseTrust)

public:
    explicit HStringIterable(std::vector<std::wstring> items) : m_items(std::move(items)) {}

    HRESULT STDMETHODCALLTYPE First(
        ABI::Windows::Foundation::Collections::IIterator<HSTRING>** first) override {
        if (first == nullptr) {
            return E_POINTER;
        }
        *first = nullptr;
        auto iterator = Microsoft::WRL::Make<HStringIterator>(m_items);
        if (iterator == nullptr) {
            return E_OUTOFMEMORY;
        }
        *first = iterator.Detach();
        return S_OK;
    }

private:
    std::vector<std::wstring> m_items;
};

ComPtr<ABI::Windows::Foundation::Collections::IIterable<HSTRING>> PropertyList(bool inquiry) {
    std::vector<std::wstring> names{
        L"System.Devices.Aep.DeviceAddress",
        L"System.Devices.Aep.IsConnected",
        L"System.Devices.Aep.IsPaired",
        L"System.Devices.Aep.CanPair",
        L"System.Devices.Aep.SignalStrength",
    };
    if (inquiry) {
        names.emplace_back(L"System.Devices.Aep.Bluetooth.IssueInquiry");
    }
    return Microsoft::WRL::Make<HStringIterable>(std::move(names));
}

bool ReadProperty(PropertyMap* properties, const wchar_t* name, bool& value) {
    if (properties == nullptr || name == nullptr) {
        return false;
    }
    Microsoft::WRL::Wrappers::HStringReference key(name);
    ComPtr<IInspectable> inspected;
    if (FAILED(properties->Lookup(key.Get(), &inspected)) || inspected == nullptr) {
        return false;
    }
    ComPtr<ABI::Windows::Foundation::IPropertyValue> property;
    if (FAILED(inspected.As(&property))) {
        return false;
    }
    boolean stored = FALSE;
    if (FAILED(property->GetBoolean(&stored))) {
        return false;
    }
    value = stored != FALSE;
    return true;
}

bool ReadProperty(PropertyMap* properties, const wchar_t* name, std::wstring& value) {
    if (properties == nullptr || name == nullptr) {
        return false;
    }
    Microsoft::WRL::Wrappers::HStringReference key(name);
    ComPtr<IInspectable> inspected;
    if (FAILED(properties->Lookup(key.Get(), &inspected)) || inspected == nullptr) {
        return false;
    }
    ComPtr<ABI::Windows::Foundation::IPropertyValue> property;
    if (FAILED(inspected.As(&property))) {
        return false;
    }
    HSTRING stored = nullptr;
    if (FAILED(property->GetString(&stored))) {
        return false;
    }
    value = HStringToWide(stored);
    WindowsDeleteString(stored);
    return !value.empty();
}

bool ReadProperty(PropertyMap* properties, const wchar_t* name, int& value) {
    if (properties == nullptr || name == nullptr) {
        return false;
    }
    Microsoft::WRL::Wrappers::HStringReference key(name);
    ComPtr<IInspectable> inspected;
    if (FAILED(properties->Lookup(key.Get(), &inspected)) || inspected == nullptr) {
        return false;
    }
    ComPtr<ABI::Windows::Foundation::IPropertyValue> property;
    if (FAILED(inspected.As(&property))) {
        return false;
    }
    INT32 stored = 0;
    if (FAILED(property->GetInt32(&stored))) {
        return false;
    }
    value = stored;
    return true;
}

bool ForEachRadio(const auto& visit) {
    BLUETOOTH_FIND_RADIO_PARAMS params{};
    params.dwSize = sizeof(params);
    HANDLE radio = nullptr;
    const HBLUETOOTH_RADIO_FIND find = BluetoothFindFirstRadio(&params, &radio);
    if (find == nullptr) {
        return false;
    }
    bool matched = false;
    for (;;) {
        if (radio != nullptr) {
            matched = visit(radio) || matched;
            CloseHandle(radio);
            radio = nullptr;
        }
        if (matched) {
            break;
        }
        if (BluetoothFindNextRadio(find, &radio) == FALSE) {
            break;
        }
    }
    BluetoothFindRadioClose(find);
    if (radio != nullptr) {
        CloseHandle(radio);
    }
    return matched;
}

bool LoadDeviceInfo(HANDLE radio, uint64_t address, BLUETOOTH_DEVICE_INFO& info) {
    info = {};
    info.dwSize = sizeof(info);
    info.Address.ullLong = address;
    return BluetoothGetDeviceInfo(radio, &info) == ERROR_SUCCESS;
}

bool RadioConnected(HANDLE radio, uint64_t address) {
    BLUETOOTH_DEVICE_INFO info{};
    return LoadDeviceInfo(radio, address, info) && info.fConnected != FALSE;
}

// Cached Win32 Bluetooth radio handles owned by the worker thread (reopened
// only when empty, invalidated on radio change, or when a handle goes stale).
class RadioHandles {
public:
    RadioHandles() = default;
    ~RadioHandles() { Clear(); }
    RadioHandles(const RadioHandles&) = delete;
    RadioHandles& operator=(const RadioHandles&) = delete;

    void Clear() noexcept {
        for (HANDLE handle : m_handles) {
            CloseHandle(handle);
        }
        m_handles.clear();
    }

    void Refresh() {
        Clear();
        BLUETOOTH_FIND_RADIO_PARAMS params{};
        params.dwSize = sizeof(params);
        HANDLE radio = nullptr;
        const HBLUETOOTH_RADIO_FIND find = BluetoothFindFirstRadio(&params, &radio);
        if (find == nullptr) {
            return;
        }
        do {
            if (radio != nullptr) {
                m_handles.push_back(radio);
                radio = nullptr;
            }
        } while (BluetoothFindNextRadio(find, &radio) != FALSE);
        BluetoothFindRadioClose(find);
        if (radio != nullptr) {
            CloseHandle(radio);
        }
    }

    void EnsureOpen() {
        if (m_handles.empty()) {
            Refresh();
        }
    }

    [[nodiscard]] bool Any() {
        EnsureOpen();
        return !m_handles.empty();
    }

    bool ForEach(const auto& visit) {
        EnsureOpen();
        bool matched = false;
        for (HANDLE handle : m_handles) {
            if (visit(handle)) {
                matched = true;
                break;
            }
        }
        return matched;
    }

    [[nodiscard]] bool Connected(uint64_t address) {
        EnsureOpen();
        bool sawInvalid = false;
        for (HANDLE handle : m_handles) {
            BLUETOOTH_DEVICE_INFO info{};
            info.dwSize = sizeof(info);
            info.Address.ullLong = address;
            const DWORD rc = BluetoothGetDeviceInfo(handle, &info);
            if (rc == ERROR_SUCCESS) {
                if (info.fConnected != FALSE) {
                    return true;
                }
            } else if (rc == ERROR_INVALID_HANDLE) {
                sawInvalid = true;
            }
        }
        if (sawInvalid) {
            Refresh();
            for (HANDLE handle : m_handles) {
                if (RadioConnected(handle, address)) {
                    return true;
                }
            }
        }
        return false;
    }

    [[nodiscard]] bool Remembered(uint64_t address) {
        EnsureOpen();
        for (HANDLE handle : m_handles) {
            BLUETOOTH_DEVICE_INFO info{};
            if (LoadDeviceInfo(handle, address, info) && info.fRemembered != FALSE) {
                return true;
            }
        }
        return false;
    }

private:
    std::vector<HANDLE> m_handles;
};

enum class LinkWait : uint8_t {
    Reached,
    Timeout,
    Cancelled,
    Extra, // caller-supplied handle (e.g. L2CAP page socket event) signalled
};

// Signal shared with a WinRT ConnectionStatusChanged / async completion callback.
// Held by shared_ptr so a late callback on a thread-pool thread never touches a
// closed handle.
struct LinkSignal {
    HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    LinkSignal() = default;
    LinkSignal(const LinkSignal&) = delete;
    LinkSignal& operator=(const LinkSignal&) = delete;
    ~LinkSignal() {
        if (event != nullptr) {
            CloseHandle(event);
        }
    }
};

template <typename TMemFn>
struct CompletedHandlerTraits;

template <typename TBase, typename THandler>
struct CompletedHandlerTraits<HRESULT (STDMETHODCALLTYPE TBase::*)(THandler*)> {
    using Handler = THandler;
};

template <typename TMemFn>
struct InvokeFirstArg;

template <typename TClass, typename TArg1>
struct InvokeFirstArg<HRESULT (STDMETHODCALLTYPE TClass::*)(TArg1, AsyncStatus)> {
    using Type = TArg1;
};

// Attaches an event-driven WinRT put_Completed callback that signals
// `signal->event` without polling.
template <typename TAsync>
bool AttachAsyncCompleted(TAsync* operation, const std::shared_ptr<LinkSignal>& signal) {
    if (operation == nullptr || signal == nullptr || signal->event == nullptr) {
        return false;
    }
    using Handler = typename CompletedHandlerTraits<decltype(&TAsync::put_Completed)>::Handler;
    using Sender = typename InvokeFirstArg<decltype(&Handler::Invoke)>::Type;
    auto callback = Microsoft::WRL::Callback<Handler>(
        [signal](Sender, AsyncStatus) -> HRESULT {
            if (signal->event != nullptr) {
                SetEvent(signal->event);
            }
            return S_OK;
        });
    return callback != nullptr && SUCCEEDED(operation->put_Completed(callback.Get()));
}

// Timing-only instrumentation (phase 2): same scope names as 9d0c953.
const char* ServiceScopeName(unsigned short id, DWORD state) noexcept {
    const bool enable = state == BLUETOOTH_SERVICE_ENABLE;
    switch (id) {
    case 0x110B:
        return enable ? "Bluetooth::SetServiceState 110B(A2DP sink) enable"
                      : "Bluetooth::SetServiceState 110B(A2DP sink) disable";
    case 0x110E:
        return enable ? "Bluetooth::SetServiceState 110E(AVRCP) enable"
                      : "Bluetooth::SetServiceState 110E(AVRCP) disable";
    case 0x111E:
        return enable ? "Bluetooth::SetServiceState 111E(HFP) enable"
                      : "Bluetooth::SetServiceState 111E(HFP) disable";
    case 0x1108:
        return enable ? "Bluetooth::SetServiceState 1108(HSP) enable"
                      : "Bluetooth::SetServiceState 1108(HSP) disable";
    case 0x1124:
        return enable ? "Bluetooth::SetServiceState 1124(HID) enable"
                      : "Bluetooth::SetServiceState 1124(HID) disable";
    default:
        return enable ? "Bluetooth::SetServiceState other enable" : "Bluetooth::SetServiceState other disable";
    }
}

unsigned short ShortServiceId(const GUID& service) noexcept {
    const GUID base = ServiceUuid(0);
    if (service.Data2 == base.Data2 && service.Data3 == base.Data3 &&
        memcmp(service.Data4, base.Data4, sizeof(base.Data4)) == 0 && (service.Data1 >> 16) == 0) {
        return static_cast<unsigned short>(service.Data1 & 0xFFFFu);
    }
    return 0;
}

DWORD SetServiceScoped(HANDLE radio, BLUETOOTH_DEVICE_INFO& info, const GUID& service, DWORD state) {
    ProfileScope profileScope(ServiceScopeName(ShortServiceId(service), state));
    return BluetoothSetServiceState(radio, &info, &service, state);
}

void SetService(HANDLE radio, BLUETOOTH_DEVICE_INFO& info, unsigned short id, DWORD state) {
    const GUID service = ServiceUuid(id);
    SetServiceScoped(radio, info, service, state);
}

std::vector<GUID> InstalledServices(HANDLE radio, BLUETOOTH_DEVICE_INFO& info) {
    std::vector<GUID> services;
    DWORD count = 0;
    // The sizing call reports ERROR_MORE_DATA (documented as success with the
    // needed count). Treating that as failure made this always return empty.
    const DWORD sized = BluetoothEnumerateInstalledServices(radio, &info, &count, nullptr);
    if ((sized != ERROR_SUCCESS && sized != ERROR_MORE_DATA) || count == 0) {
        return services;
    }
    services.resize(count);
    if (BluetoothEnumerateInstalledServices(radio, &info, &count, services.data()) != ERROR_SUCCESS) {
        services.clear();
        return services;
    }
    services.resize(count);
    return services;
}

bool IsVoiceService(const GUID& service) {
    return IsEqualGUID(service, ServiceUuid(0x1108)) != FALSE ||
           IsEqualGUID(service, ServiceUuid(0x111E)) != FALSE;
}

bool UsesAudio(HANDLE radio, const BLUETOOTH_DEVICE_INFO& info) {
    const ULONG majorClass = (info.ulClassofDevice >> 8) & 0x1Fu;
    if (majorClass == 0x04u || ContainsInsensitive(info.szName, L"AirPod")) {
        return true;
    }
    BLUETOOTH_DEVICE_INFO mutableInfo = info;
    for (const GUID& service : InstalledServices(radio, mutableInfo)) {
        if (IsEqualGUID(service, ServiceUuid(0x110B)) != FALSE) {
            return true;
        }
    }
    return false;
}

void EnableGeneral(HANDLE radio, BLUETOOTH_DEVICE_INFO& info) {
    bool enabled = false;
    for (const GUID& service : InstalledServices(radio, info)) {
        if (IsVoiceService(service) || IsEqualGUID(service, ServiceUuid(0x110B)) != FALSE ||
            IsEqualGUID(service, ServiceUuid(0x110A)) != FALSE) {
            continue;
        }
        SetServiceScoped(radio, info, service, BLUETOOTH_SERVICE_ENABLE);
        enabled = true;
    }
    if (!enabled) {
        SetService(radio, info, 0x1124, BLUETOOTH_SERVICE_ENABLE);
    }
}

// Round 3: blocking BluetoothSetServiceState calls run on a helper thread
// owned by a ServiceTask so the worker can publish link-up / run a
// disconnect while a toggle is still inside the driver. The thread only
// touches the task (shared_ptr), never BluetoothService::Impl.
struct ServiceStep {
    unsigned short id = 0;
    DWORD state = BLUETOOTH_SERVICE_ENABLE;
};

struct ServiceTask {
    uint64_t address = 0;
    const char* scopeName = nullptr;
    const char* resultMark = nullptr; // optional "<prefix><rc>" mark per step
    std::vector<ServiceStep> steps;
    std::shared_ptr<ServiceTask> previous;
    std::atomic<bool> cancel{false};
    std::atomic<bool> leftDisabled{false}; // cancelled between a disable and its enable
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ServiceTask() = default;
    ServiceTask(const ServiceTask&) = delete;
    ServiceTask& operator=(const ServiceTask&) = delete;
    ~ServiceTask() {
        if (done != nullptr) {
            CloseHandle(done);
        }
    }
    [[nodiscard]] bool Done() const noexcept {
        return done == nullptr || WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
    }
};

void MarkServiceResult(unsigned short id, DWORD state, DWORD rc) {
    char text[112]{};
    std::snprintf(text, sizeof(text), "Bluetooth::SetServiceState %04X %s rc=%lu", static_cast<unsigned>(id),
        state == BLUETOOTH_SERVICE_ENABLE ? "enable" : "disable", static_cast<unsigned long>(rc));
    ProfileScope::Mark(text);
}

void RunServiceTask(ServiceTask& task) {
    if (task.previous != nullptr) {
        if (task.previous->done != nullptr &&
            WaitForSingleObject(task.previous->done, kTaskChainWaitMs) != WAIT_OBJECT_0) {
            ProfileScope::Mark("Bluetooth::ServiceTask predecessor still running");
        }
        task.previous.reset();
    }
    ProfileScope taskScope(task.scopeName != nullptr ? task.scopeName : "Bluetooth::ServiceTask");
    bool pendingEnable = false;
    for (const ServiceStep& step : task.steps) {
        if (task.cancel.load()) {
            ProfileScope::Mark("Bluetooth::ServiceTask cancelled before step");
            if (pendingEnable) {
                task.leftDisabled.store(true);
                ProfileScope::Mark("Bluetooth::A2dpToggle cancelled between disable and enable");
            }
            break;
        }
        ForEachRadio([&](HANDLE radio) {
            BLUETOOTH_DEVICE_INFO info{};
            if (LoadDeviceInfo(radio, task.address, info)) {
                const GUID service = ServiceUuid(step.id);
                const DWORD rc = SetServiceScoped(radio, info, service, step.state);
                MarkServiceResult(step.id, step.state, rc);
                if (task.resultMark != nullptr) {
                    char text[112]{};
                    std::snprintf(text, sizeof(text), "%s%lu", task.resultMark, static_cast<unsigned long>(rc));
                    ProfileScope::Mark(text);
                }
            }
            return false;
        });
        pendingEnable = step.state == BLUETOOTH_SERVICE_DISABLE;
    }
    if (task.done != nullptr) {
        SetEvent(task.done);
    }
}

DWORD WINAPI ServiceTaskThread(LPVOID param) {
    std::unique_ptr<std::shared_ptr<ServiceTask>> holder(static_cast<std::shared_ptr<ServiceTask>*>(param));
    if (holder != nullptr && *holder != nullptr) {
        RunServiceTask(**holder);
    }
    return 0;
}

// KSPROPSETID_BtAudio one-shot connect / disconnect: stereo A2DP and Hands-Free
// KS filters + MMDevice IDs are classified separately so Connect pages A2DP
// stereo without blocking on or contending with HFP setup.
struct BtAudioEndpoints {
    std::vector<std::wstring> a2dpFilters;
    std::vector<std::wstring> hfpFilters;
    std::vector<std::wstring> a2dpEndpointIds;
    std::vector<std::wstring> hfpEndpointIds;

    [[nodiscard]] bool Empty() const noexcept {
        return a2dpFilters.empty() && hfpFilters.empty();
    }
};

void AppendUnique(std::vector<std::wstring>& list, const std::wstring& value) {
    if (!value.empty() && std::find(list.begin(), list.end(), value) == list.end()) {
        list.push_back(value);
    }
}

void CollectBtAudioEndpoints(IMMDeviceEnumerator* enumerator, DWORD stateMask,
    const uint64_t* addresses, BtAudioEndpoints* out, size_t count) {
    if (enumerator == nullptr || addresses == nullptr || out == nullptr || count == 0) {
        return;
    }
    ComPtr<IMMDeviceCollection> endpoints;
    if (FAILED(enumerator->EnumAudioEndpoints(eAll, stateMask, &endpoints)) || endpoints == nullptr) {
        return;
    }
    UINT endpointCount = 0;
    endpoints->GetCount(&endpointCount);
    for (UINT index = 0; index < endpointCount; ++index) {
        ComPtr<IMMDevice> endpoint;
        if (FAILED(endpoints->Item(index, &endpoint)) || endpoint == nullptr) {
            continue;
        }
        EDataFlow flow = eRender;
        ComPtr<IMMEndpoint> mmEndpoint;
        if (SUCCEEDED(endpoint.As(&mmEndpoint)) && mmEndpoint != nullptr) {
            static_cast<void>(mmEndpoint->GetDataFlow(&flow));
        }
        const std::wstring endpointId = audio_policy::EndpointDeviceId(endpoint.Get());
        ComPtr<IDeviceTopology> topology;
        if (FAILED(endpoint->Activate(__uuidof(IDeviceTopology), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(topology.GetAddressOf()))) ||
            topology == nullptr) {
            continue;
        }
        UINT connectors = 0;
        topology->GetConnectorCount(&connectors);
        for (UINT c = 0; c < connectors; ++c) {
            ComPtr<IConnector> connector;
            LPWSTR filterId = nullptr;
            if (FAILED(topology->GetConnector(c, &connector)) || connector == nullptr ||
                FAILED(connector->GetDeviceIdConnectedTo(&filterId)) || filterId == nullptr) {
                continue;
            }
            std::wstring filter(filterId);
            CoTaskMemFree(filterId);
            const auto profile = audio_policy::ClassifyBtAudioFilter(filter, flow == eRender);
            if (profile == audio_policy::BtAudioProfile::None) {
                continue;
            }
            for (size_t i = 0; i < count; ++i) {
                if (!audio_policy::FilterMatchesBtAddress(filter, addresses[i])) {
                    continue;
                }
                if (profile == audio_policy::BtAudioProfile::A2dpStereo) {
                    AppendUnique(out[i].a2dpFilters, filter);
                    AppendUnique(out[i].a2dpEndpointIds, endpointId);
                } else {
                    AppendUnique(out[i].hfpFilters, filter);
                    AppendUnique(out[i].hfpEndpointIds, endpointId);
                }
            }
        }
    }
}

BtAudioEndpoints FindBtAudioEndpoints(uint64_t address, IMMDeviceEnumerator* sharedEnum = nullptr) {
    ProfileScope profileScope("Bluetooth::FindBtAudioFilters");
    BtAudioEndpoints found;
    if (address == 0) {
        return found;
    }
    ComPtr<IMMDeviceEnumerator> owned;
    IMMDeviceEnumerator* enumerator = sharedEnum;
    if (enumerator == nullptr) {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&owned)))) {
            return found;
        }
        enumerator = owned.Get();
    }
    CollectBtAudioEndpoints(enumerator,
        DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED | DEVICE_STATE_DISABLED, &address, &found, 1);
    if (found.Empty()) {
        CollectBtAudioEndpoints(enumerator, DEVICE_STATE_NOTPRESENT, &address, &found, 1);
    }
    return found;
}

void EnsureDefaultAudioOutput(IMMDeviceEnumerator* enumerator, const std::wstring& endpointId,
    uint64_t address, bool handsFreeEnabled) {
    if (enumerator == nullptr || endpointId.empty()) {
        return;
    }
    const auto roleDevice = [&](ERole role) {
        ComPtr<IMMDevice> dev;
        static_cast<void>(enumerator->GetDefaultAudioEndpoint(eRender, role, &dev));
        return dev;
    };
    const ComPtr<IMMDevice> console = roleDevice(eConsole);
    const ComPtr<IMMDevice> multi = roleDevice(eMultimedia);
    const ComPtr<IMMDevice> comm = roleDevice(eCommunications);
    const bool setConsole = audio_policy::EndpointDeviceId(console.Get()) != endpointId;
    const bool setMulti = audio_policy::EndpointDeviceId(multi.Get()) != endpointId;
    const bool setComm = audio_policy::EndpointDeviceId(comm.Get()) != endpointId &&
        (!handsFreeEnabled || !audio_policy::IsBluetoothEndpoint(comm.Get(), address));
    if (!setConsole && !setMulti && !setComm) {
        return;
    }
    ComPtr<audio_policy::IPolicyConfig> policy;
    if (FAILED(CoCreateInstance(
            audio_policy::kPolicyConfigClient, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&policy))) ||
        policy == nullptr) {
        return;
    }
    if (setConsole) {
        static_cast<void>(policy->SetDefaultEndpoint(endpointId.c_str(), eConsole));
    }
    if (setMulti) {
        static_cast<void>(policy->SetDefaultEndpoint(endpointId.c_str(), eMultimedia));
    }
    if (setComm) {
        static_cast<void>(policy->SetDefaultEndpoint(endpointId.c_str(), eCommunications));
    }
}

// One-shot `propertyId` on every filter; returns how many accepted it.
int KsOneShot(const std::vector<std::wstring>& filters, ULONG propertyId,
    const std::atomic<bool>* cancel = nullptr, IMMDeviceEnumerator* sharedEnum = nullptr) {
    ProfileScope profileScope(propertyId == kKsPropOneShotDisconnect ? "Bluetooth::KsDisconnect"
                                                                     : "Bluetooth::KsReconnect");
    if (filters.empty()) {
        return 0;
    }
    ComPtr<IMMDeviceEnumerator> owned;
    IMMDeviceEnumerator* enumerator = sharedEnum;
    if (enumerator == nullptr) {
        if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&owned)))) {
            return 0;
        }
        enumerator = owned.Get();
    }
    int accepted = 0;
    for (const std::wstring& filter : filters) {
        if (cancel != nullptr && cancel->load(std::memory_order_acquire)) {
            ProfileScope::Mark("Bluetooth::KsOneShot cancelled before filter");
            break;
        }
        ComPtr<IMMDevice> filterDevice;
        ComPtr<IKsControl> control;
        if (FAILED(enumerator->GetDevice(filter.c_str(), &filterDevice)) || filterDevice == nullptr ||
            FAILED(filterDevice->Activate(__uuidof(IKsControl), CLSCTX_ALL, nullptr,
                reinterpret_cast<void**>(control.GetAddressOf()))) ||
            control == nullptr) {
            ProfileScope::Mark("Bluetooth::KsOneShot filter not activatable");
            continue;
        }
        KSPROPERTY property{};
        property.Set = kKsPropSetBtAudio;
        property.Id = propertyId;
        property.Flags = kKsPropertyTypeGet;
        ULONG returned = 0;
        const HRESULT hr = control->KsProperty(&property, sizeof(property), nullptr, 0, &returned);
        char text[96]{};
        std::snprintf(text, sizeof(text), "Bluetooth::KsOneShot %s hr=0x%08lX",
            propertyId == kKsPropOneShotDisconnect ? "disconnect" : "reconnect", static_cast<unsigned long>(hr));
        ProfileScope::Mark(text);
        if (SUCCEEDED(hr)) {
            ++accepted;
        }
    }
    return accepted;
}

const wchar_t* PairFailureText(
    ABI::Windows::Devices::Enumeration::DevicePairingResultStatus status) noexcept {
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_AlreadyPaired;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_AuthenticationFailure;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_AuthenticationNotAllowed;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_AuthenticationTimeout;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_ConnectionRejected;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_NotReadyToPair;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_Paired;
    using ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_PairingCanceled;
    switch (status) {
    case DevicePairingResultStatus_PairingCanceled:
        return L"Pairing canceled";
    case DevicePairingResultStatus_NotReadyToPair:
        return L"Put the device in pairing mode";
    case DevicePairingResultStatus_ConnectionRejected:
    case DevicePairingResultStatus_AuthenticationFailure:
    case DevicePairingResultStatus_AuthenticationTimeout:
    case DevicePairingResultStatus_AuthenticationNotAllowed:
        return L"Pairing was declined";
    case DevicePairingResultStatus_AlreadyPaired:
    case DevicePairingResultStatus_Paired:
        return L"";
    default:
        return L"Couldn't pair";
    }
}

struct KsReconnectTask {
    std::vector<std::wstring> filters;
    std::atomic<int> accepted{0};
    std::atomic<bool> cancel{false};
    HANDLE done = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    KsReconnectTask() = default;
    KsReconnectTask(const KsReconnectTask&) = delete;
    KsReconnectTask& operator=(const KsReconnectTask&) = delete;
    ~KsReconnectTask() {
        if (done != nullptr) {
            CloseHandle(done);
        }
    }
    [[nodiscard]] bool Done() const noexcept {
        return done == nullptr || WaitForSingleObject(done, 0) == WAIT_OBJECT_0;
    }
};

std::shared_ptr<KsReconnectTask> StartKsReconnect(std::vector<std::wstring> filters) {
    if (filters.empty()) {
        return nullptr;
    }
    auto task = std::make_shared<KsReconnectTask>();
    task->filters = std::move(filters);
    if (task->done == nullptr) {
        return nullptr;
    }
    try {
        std::thread([task]() noexcept {
            const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            if (SUCCEEDED(com) || com == RPC_E_CHANGED_MODE) {
                task->accepted.store(
                    KsOneShot(task->filters, kKsPropOneShotReconnect, &task->cancel),
                    std::memory_order_release);
            }
            if (SUCCEEDED(com)) {
                CoUninitialize();
            }
            SetEvent(task->done);
        }).detach();
    } catch (...) {
        return nullptr;
    }
    return task;
}

class BluetoothBalanceMonitor {
public:
    ~BluetoothBalanceMonitor() { Stop(); }

    void Start(HANDLE wakeEvent) {
        if (m_sink != nullptr) {
            return;
        }
        auto signal = std::make_shared<Signal>();
        signal->wake = wakeEvent;
        signal->dirty.store(true, std::memory_order_release);
        ComPtr<Sink> sink = Microsoft::WRL::Make<Sink>(signal);
        ComPtr<IMMDeviceEnumerator> enumerator;
        if (sink == nullptr ||
            FAILED(CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))) ||
            enumerator == nullptr ||
            FAILED(enumerator->RegisterEndpointNotificationCallback(sink.Get()))) {
            return;
        }
        m_signal = std::move(signal);
        m_sink = std::move(sink);
        m_enumerator = std::move(enumerator);
    }

    void Stop() noexcept {
        if (m_signal != nullptr) {
            std::lock_guard<std::mutex> lock(m_signal->mutex);
            m_signal->wake = nullptr;
        }
        UnwatchVolume();
        if (m_enumerator != nullptr && m_sink != nullptr) {
            static_cast<void>(m_enumerator->UnregisterEndpointNotificationCallback(m_sink.Get()));
        }
        m_enumerator.Reset();
        m_sink.Reset();
        m_signal.reset();
    }

    void MarkDirty() noexcept {
        if (m_signal != nullptr) {
            m_signal->dirty.store(true, std::memory_order_release);
        }
    }

    [[nodiscard]] bool IsDirty() const noexcept {
        return m_signal != nullptr && m_signal->dirty.load(std::memory_order_acquire);
    }

    [[nodiscard]] IMMDeviceEnumerator* Enumerator() const noexcept { return m_enumerator.Get(); }

    [[nodiscard]] HANDLE EndpointActiveEvent() const noexcept {
        return m_signal != nullptr ? m_signal->endpointActive : nullptr;
    }

    [[nodiscard]] uint64_t TopologyEpoch() const noexcept {
        return m_signal != nullptr ? m_signal->topologyEpoch.load(std::memory_order_acquire) : 0;
    }

    void Drain() {
        if (m_signal == nullptr || !m_signal->dirty.exchange(false, std::memory_order_acq_rel) ||
            m_enumerator == nullptr) {
            return;
        }
        ComPtr<IMMDevice> dev;
        if (FAILED(m_enumerator->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev)) ||
            dev == nullptr || !audio_policy::IsBluetoothEndpoint(dev.Get())) {
            UnwatchVolume();
            return;
        }
        std::wstring id = audio_policy::EndpointDeviceId(dev.Get());
        if (m_volume == nullptr || id != m_endpointId) {
            UnwatchVolume();
            if (SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                    reinterpret_cast<void**>(m_volume.GetAddressOf()))) &&
                m_volume != nullptr) {
                static_cast<void>(m_volume->RegisterControlChangeNotify(m_sink.Get()));
                m_endpointId = std::move(id);
            }
        }
        audio_policy::RepairBluetoothBalance(m_volume.Get());
    }

private:
    struct Signal {
        std::mutex mutex;
        HANDLE wake = nullptr;
        HANDLE endpointActive = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        std::atomic<bool> dirty{false};
        std::atomic<uint64_t> topologyEpoch{0};
        ~Signal() {
            if (endpointActive != nullptr) {
                CloseHandle(endpointActive);
            }
        }
        void Trigger() noexcept {
            dirty.store(true, std::memory_order_release);
            std::lock_guard<std::mutex> lock(mutex);
            if (wake != nullptr) {
                SetEvent(wake);
            }
        }
        void SignalEndpointActive() noexcept {
            if (endpointActive != nullptr) {
                SetEvent(endpointActive);
            }
        }
        void NoteTopologyChange() noexcept {
            topologyEpoch.fetch_add(1, std::memory_order_release);
        }
    };

    class Sink final : public Microsoft::WRL::RuntimeClass<
                           Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                           IMMNotificationClient,
                           IAudioEndpointVolumeCallback> {
    public:
        explicit Sink(std::shared_ptr<Signal> s) noexcept : m_s(std::move(s)) {}
        HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD state) override {
            if (m_s && (state == DEVICE_STATE_ACTIVE || state == DEVICE_STATE_UNPLUGGED ||
                           state == DEVICE_STATE_NOTPRESENT)) {
                m_s->NoteTopologyChange();
                if (state == DEVICE_STATE_ACTIVE) {
                    m_s->SignalEndpointActive();
                    m_s->Trigger();
                } else if (state == DEVICE_STATE_UNPLUGGED) {
                    m_s->Trigger();
                }
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
            if (m_s) {
                m_s->NoteTopologyChange();
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
            if (m_s) {
                m_s->NoteTopologyChange();
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole, LPCWSTR) override {
            if (m_s && flow == eRender) {
                m_s->SignalEndpointActive();
                m_s->Trigger();
            }
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override {
            return S_OK;
        }
        HRESULT STDMETHODCALLTYPE OnNotify(PAUDIO_VOLUME_NOTIFICATION_DATA d) override {
            if (m_s && d != nullptr &&
                IsEqualGUID(d->guidEventContext, audio_policy::kVolumeEventContext) == FALSE &&
                d->nChannels >= 2 &&
                audio_policy::NeedsBluetoothBalanceRepair(
                    d->afChannelVolumes, static_cast<size_t>(d->nChannels))) {
                m_s->Trigger();
            }
            return S_OK;
        }

    private:
        std::shared_ptr<Signal> m_s;
    };

    void UnwatchVolume() noexcept {
        if (m_volume != nullptr && m_sink != nullptr) {
            static_cast<void>(m_volume->UnregisterControlChangeNotify(m_sink.Get()));
        }
        m_volume.Reset();
        m_endpointId.clear();
    }

    std::shared_ptr<Signal> m_signal;
    ComPtr<Sink> m_sink;
    ComPtr<IMMDeviceEnumerator> m_enumerator;
    ComPtr<IAudioEndpointVolume> m_volume;
    std::wstring m_endpointId;
};

}  // namespace

struct BluetoothService::Impl {
    HWND notifyWindow = nullptr;
    UINT notifyMessage = 0;
    HANDLE wake = nullptr;
    HANDLE thread = nullptr;
    // Manual-reset. Set when a newer opposite Connect/Disconnect (or Stop)
    // supersedes the in-flight job; reset under queueMutex on every pop.
    HANDLE cancelJob = nullptr;
    // Guarded by queueMutex.
    bool inflightActive = false;
    JobKind inflightKind = JobKind::Refresh;
    std::wstring inflightId;
    // Round 4: HFP policy (UI writes, worker reads) and disconnect guard.
    std::atomic<bool> handsFree{true};
    std::atomic<bool> guardActive{false};
    std::atomic<uint64_t> userConnectSeq{0};
    // Worker-only (round 3): background SetServiceState / KS reconnect tasks.
    std::shared_ptr<ServiceTask> lastTask;
    std::shared_ptr<ServiceTask> toggleTask; // last A2DP toggle / re-enable
    std::shared_ptr<KsReconnectTask> lastKsTask;
    std::vector<HANDLE> taskThreads;
    // Worker-only (P4 bounded refresh retry).
    bool refreshSuspect = false;
    int refreshRetries = 0;
    ULONGLONG retryDueMs = 0;
    std::atomic<bool> running{false};
    std::atomic<bool> pairing{false};
    std::atomic<bool> notifyQueued{false};
    std::atomic<uint64_t> watchGeneration{0};

    std::mutex queueMutex;
    std::vector<Job> queue;

    mutable std::mutex stateMutex;
    BluetoothSnapshot snapshot;

    std::mutex asyncMutex;
    std::mutex callbackMutex;
    ComPtr<IAsyncInfo> outstanding;

    bool winrtReady = false;
    bool accessKnown = false;
    bool accessAllowed = false;
    bool ready = false;
    bool radioPresent = false;
    bool radioOn = false;
    bool discovering = false;
    bool enumerationCompleted = false;
    ULONGLONG lastRadioRefreshMs = 0;
    ULONGLONG lastPairedRefreshMs = 0;
    std::wstring hint;
    std::wstring busyId;
    std::wstring busyText;
    std::wstring errorId;
    std::wstring errorText;
    std::vector<ComPtr<ABI::Windows::Devices::Radios::IRadio>> radios;
    std::vector<RadioDevice> paired;
    std::vector<RadioDevice> discovered;
    // HOVERDOCK_BT_DRYRUN state: simulated results layered over real
    // enumeration so later refreshes do not undo a simulated action.
    const bool dryRun = BluetoothService::DryRun();
    bool dryRadioSet = false;
    bool dryRadioOn = false;
    std::map<std::wstring, bool> dryConnected;
    std::vector<RadioDevice> dryPaired;
    ComPtr<ABI::Windows::Devices::Enumeration::IDeviceWatcher> watcher;
    EventRegistrationToken addedToken{};
    EventRegistrationToken updatedToken{};
    EventRegistrationToken removedToken{};
    EventRegistrationToken completedToken{};
    // Watcher callbacks run on thread-pool threads. They only queue events
    // here (guarded by watchMutex) and wake the worker, which owns `paired` /
    // `discovered`; mutating those from callbacks raced the worker's jobs.
    struct WatchEvent {
        enum class Kind : uint8_t { Added, Updated, Removed, Completed };
        Kind kind = Kind::Added;
        uint64_t generation = 0;
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation> info;
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationUpdate> update;
    };
    std::mutex watchMutex;
    std::vector<WatchEvent> watchInbox;
    // Worker-only: every endpoint the watcher reported, kept so a later
    // update (an LE name arriving after the first advertisement) is applied
    // with IDeviceInformation::Update and the device re-evaluated.
    std::map<std::wstring, ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation>> candidates;
    // Worker-only: structured BT audio KS filters and endpoints per device address.
    std::map<uint64_t, BtAudioEndpoints> btAudio;
    uint64_t btAudioEpoch = 0;
    RadioHandles cachedRadios;
    BluetoothBalanceMonitor balanceMonitor;

    void SyncAudioCacheEpoch() {
        const uint64_t epoch = balanceMonitor.TopologyEpoch();
        if (epoch != btAudioEpoch) {
            btAudioEpoch = epoch;
            btAudio.clear();
        }
    }

    static uint64_t ResolveAddress(const RadioDevice& device) noexcept {
        return bluetooth_policy::ResolveAddress(device.address, device.id);
    }

    void WaitPollSlice(ULONGLONG deadline, DWORD maxSliceMs = 5) const noexcept {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) {
            return;
        }
        const DWORD slice =
            static_cast<DWORD>((std::min<ULONGLONG>)(maxSliceMs, deadline - now));
        if (cancelJob != nullptr) {
            static_cast<void>(WaitForSingleObject(cancelJob, slice));
        } else {
            Sleep(slice);
        }
    }

    void Track(IAsyncInfo* info) {
        std::lock_guard<std::mutex> lock(asyncMutex);
        outstanding = info;
    }

    void CancelOutstanding() noexcept {
        ComPtr<IAsyncInfo> info;
        {
            std::lock_guard<std::mutex> lock(asyncMutex);
            info = outstanding;
        }
        if (info != nullptr) {
            info->Cancel();
        }
    }

    template <typename TAsync>
    HRESULT AwaitAsync(TAsync* operation, IAsyncInfo* info, DWORD timeoutMs) {
        Track(info);
        const auto signal = std::make_shared<LinkSignal>();
        const bool eventDriven = AttachAsyncCompleted(operation, signal);
        HANDLE handles[2]{};
        DWORD handleCount = 0;
        if (eventDriven && signal->event != nullptr) {
            handles[handleCount++] = signal->event;
        }
        if (cancelJob != nullptr) {
            handles[handleCount++] = cancelJob;
        }

        HRESULT hr = S_OK;
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            if (JobCancelled()) {
                info->Cancel();
                hr = E_ABORT;
                break;
            }
            AsyncStatus status = AsyncStatus::Started;
            hr = info->get_Status(&status);
            if (FAILED(hr)) {
                break;
            }
            if (status == AsyncStatus::Completed) {
                hr = S_OK;
                break;
            }
            if (status == AsyncStatus::Error) {
                HRESULT error = E_FAIL;
                info->get_ErrorCode(&error);
                hr = FAILED(error) ? error : E_FAIL;
                break;
            }
            if (status == AsyncStatus::Canceled) {
                hr = E_ABORT;
                break;
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                info->Cancel();
                hr = HRESULT_FROM_WIN32(ERROR_TIMEOUT);
                break;
            }
            if (eventDriven && handleCount > 0) {
                const DWORD remaining = static_cast<DWORD>(deadline - now);
                static_cast<void>(WaitForMultipleObjects(handleCount, handles, FALSE, remaining));
            } else {
                WaitPollSlice(deadline);
            }
        }
        Track(nullptr);
        return hr;
    }

    template <typename TAsync, typename TResult>
    HRESULT WaitResult(TAsync* operation, TResult* result, DWORD timeoutMs) {
        if (operation == nullptr || result == nullptr) {
            return E_POINTER;
        }
        ComPtr<IAsyncInfo> info;
        HRESULT hr = operation->QueryInterface(IID_PPV_ARGS(&info));
        if (FAILED(hr)) {
            return hr;
        }
        hr = AwaitAsync(operation, info.Get(), timeoutMs);
        if (SUCCEEDED(hr)) {
            hr = operation->GetResults(result);
        }
        return hr;
    }

    bool Enqueue(Job job) {
        if (wake == nullptr) {
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            if (!running.load() && job.kind != JobKind::Quit) {
                return false;
            }
            if (job.kind == JobKind::Connect) {
                userConnectSeq.fetch_add(1);
            }
            const EnqueueOutcome outcome = EnqueueJob(
                queue, inflightActive, inflightKind, inflightId, guardActive.load(), std::move(job));
            if (outcome.supersededQueued) {
                ProfileScope::Mark("Bluetooth::Supersede queued");
            }
            if (outcome.endedGuard) {
                ProfileScope::Mark("Bluetooth::Supersede end disconnect guard");
            }
            if (outcome.preemptedRefresh) {
                ProfileScope::Mark("Bluetooth::Supersede preempt refresh");
            }
            if (outcome.cancelInFlight && cancelJob != nullptr) {
                SetEvent(cancelJob);
                if (!outcome.endedGuard && !outcome.preemptedRefresh) {
                    ProfileScope::Mark("Bluetooth::Supersede cancel in-flight");
                }
            }
            if (outcome.prioritizedAheadOfRefresh) {
                ProfileScope::Mark("Bluetooth::Enqueue job ahead of refresh");
            }
            if (outcome.coalesced) {
                return true;
            }
        }
        SetEvent(wake);
        return true;
    }

    void AllowNextNotify() noexcept {
        notifyQueued.store(false);
    }

    void Notify() {
        bool expected = false;
        if (!notifyQueued.compare_exchange_strong(expected, true)) {
            return;
        }
        HWND window = nullptr;
        UINT message = 0;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            window = notifyWindow;
            message = notifyMessage;
        }
        if (window == nullptr || message == 0 || PostMessageW(window, message, 0, 0) == FALSE) {
            notifyQueued.store(false);
        }
    }

    BluetoothSnapshot CopySnapshot() const {
        std::lock_guard<std::mutex> lock(stateMutex);
        return snapshot;
    }

    static bool DeviceInfoEqual(const BluetoothDeviceInfo& a, const BluetoothDeviceInfo& b) {
        return a.id == b.id && a.name == b.name && a.status == b.status && a.connected == b.connected &&
            a.busy == b.busy;
    }

    static bool SnapshotEqual(const BluetoothSnapshot& a, const BluetoothSnapshot& b) {
        if (a.ready != b.ready || a.radioPresent != b.radioPresent || a.radioOn != b.radioOn ||
            a.discovering != b.discovering || a.hiddenPaired != b.hiddenPaired || a.hint != b.hint ||
            a.paired.size() != b.paired.size() || a.discovered.size() != b.discovered.size()) {
            return false;
        }
        for (size_t i = 0; i < a.paired.size(); ++i) {
            if (!DeviceInfoEqual(a.paired[i], b.paired[i])) {
                return false;
            }
        }
        for (size_t i = 0; i < a.discovered.size(); ++i) {
            if (!DeviceInfoEqual(a.discovered[i], b.discovered[i])) {
                return false;
            }
        }
        return true;
    }

    void Publish() {
    ProfileScope profileScope("Bluetooth::Publish");
        BluetoothSnapshot next;
        next.ready = ready;
        next.radioPresent = radioPresent;
        next.radioOn = radioOn;
        next.discovering = discovering;
        next.hint = hint;

        std::vector<RadioDevice> pairedRanked = paired;
        if (dryRun) {
            if (dryRadioSet && radioPresent) {
                next.radioOn = dryRadioOn;
            }
            for (const RadioDevice& simulated : dryPaired) {
                bool present = false;
                for (const RadioDevice& device : pairedRanked) {
                    present = present || device.id == simulated.id;
                }
                if (!present) {
                    pairedRanked.push_back(simulated);
                }
            }
            for (RadioDevice& device : pairedRanked) {
                if (const auto it = dryConnected.find(device.id); it != dryConnected.end()) {
                    device.connected = it->second;
                }
            }
        }
        std::sort(pairedRanked.begin(), pairedRanked.end(), [](const RadioDevice& left, const RadioDevice& right) {
            if (left.connected != right.connected) {
                return left.connected;
            }
            return CompareStringOrdinal(left.name.c_str(), -1, right.name.c_str(), -1, TRUE) ==
                CSTR_LESS_THAN;
        });
        if (pairedRanked.size() > kMaxPaired) {
            next.hiddenPaired = static_cast<int>(pairedRanked.size() - kMaxPaired);
            pairedRanked.resize(kMaxPaired);
        }
        next.paired.reserve(pairedRanked.size());
        for (const RadioDevice& device : pairedRanked) {
            BluetoothDeviceInfo info;
            info.id = device.id;
            info.name = device.name.empty() || LooksLikeAddress(device.name) ? L"Bluetooth device"
                                                                              : device.name;
            info.connected = device.connected;
            info.busy = !busyId.empty() && device.id == busyId;
            if (info.busy) {
                info.status = busyText;
            } else if (!errorId.empty() && device.id == errorId) {
                info.status = errorText;
            } else {
                info.status = device.connected ? L"Connected" : L"Not connected";
            }
            next.paired.push_back(std::move(info));
        }

        std::vector<RadioDevice> found = discovered;
        std::sort(found.begin(), found.end(), [](const RadioDevice& left, const RadioDevice& right) {
            if (left.signal != right.signal) {
                return left.signal > right.signal;
            }
            return CompareStringOrdinal(left.name.c_str(), -1, right.name.c_str(), -1, TRUE) ==
                CSTR_LESS_THAN;
        });
        if (found.size() > kMaxDiscovered) {
            found.resize(kMaxDiscovered);
            if (next.hint.empty()) {
                next.hint = L"More devices are in range";
            }
        }
        next.discovered.reserve(found.size());
        for (const RadioDevice& device : found) {
            BluetoothDeviceInfo info;
            info.id = device.id;
            info.name = device.name;
            info.busy = !busyId.empty() && device.id == busyId;
            if (info.busy) {
                info.status = busyText;
            } else if (!errorId.empty() && device.id == errorId) {
                info.status = errorText;
            } else {
                info.status = L"Available";
            }
            next.discovered.push_back(std::move(info));
        }
        if (discovering && enumerationCompleted && next.discovered.empty() && next.hint.empty()) {
            next.hint = L"Put the device in pairing mode";
        }

        bool changed = true;
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            changed = !SnapshotEqual(snapshot, next);
            snapshot = std::move(next);
        }
        if (changed) {
            Notify();
        }
    }

    RadioDevice* FindMutable(const std::wstring& id) {
        for (RadioDevice& device : paired) {
            if (device.id == id) {
                return &device;
            }
        }
        for (RadioDevice& device : discovered) {
            if (device.id == id) {
                return &device;
            }
        }
        return nullptr;
    }

    bool EnsureAccess() {
        if (accessKnown) {
            return accessAllowed;
        }
        accessKnown = true;
        ComPtr<ABI::Windows::Devices::Radios::IRadioStatics> statics;
        Microsoft::WRL::Wrappers::HStringReference className(
            RuntimeClass_Windows_Devices_Radios_Radio);
        if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics)))) {
            return false;
        }
        ComPtr<AccessAsync> operation;
        if (FAILED(statics->RequestAccessAsync(&operation))) {
            return false;
        }
        ABI::Windows::Devices::Radios::RadioAccessStatus status =
            ABI::Windows::Devices::Radios::RadioAccessStatus_Unspecified;
        if (FAILED(WaitResult(operation.Get(), &status, kStatusTimeoutMs))) {
            // Transient (timeout / stack busy): retry on a later refresh.
            ProfileScope::Mark("Bluetooth::EnsureAccess failed");
            accessKnown = false;
            return false;
        }
        accessAllowed = status == ABI::Windows::Devices::Radios::RadioAccessStatus_Allowed;
        return accessAllowed;
    }

    // P5: IRadio objects are cached indefinitely; each refresh reads
    // get_State (~0.1 ms). Re-enumerate (GetRadiosAsync) only when the cache
    // is empty, a get_State fails, or reenumerate is requested.
    // P4: a failed / timed-out enumeration keeps the last good radio state
    // and flags refreshSuspect so the worker retries (bounded).
    void RefreshRadio(bool reenumerate = false) {
    ProfileScope profileScope("Bluetooth::RefreshRadio");
        if (!EnsureAccess()) {
            if (!accessKnown) {
                refreshSuspect = true; // transient; keep last good radio state
                return;
            }
            radioPresent = false;
            radioOn = false;
            radios.clear();
            hint = L"Bluetooth access was denied";
            return;
        }
        if (!reenumerate && !radios.empty()) {
            ProfileScope cachedScope("Bluetooth::RefreshRadio cached");
            bool stateOk = true;
            bool anyOn = false;
            for (const ComPtr<ABI::Windows::Devices::Radios::IRadio>& radio : radios) {
                ABI::Windows::Devices::Radios::RadioState state =
                    ABI::Windows::Devices::Radios::RadioState_Unknown;
                if (radio == nullptr || FAILED(radio->get_State(&state))) {
                    stateOk = false;
                    break;
                }
                if (state == ABI::Windows::Devices::Radios::RadioState_On) {
                    anyOn = true;
                }
            }
            if (stateOk) {
                radioPresent = true;
                radioOn = anyOn;
                return;
            }
            ProfileScope::Mark("Bluetooth::RefreshRadio cached state failed, re-enumerating");
        }
        ProfileScope enumScope("Bluetooth::RefreshRadio enum");
        const auto keepLast = [&](const char* why) {
            ProfileScope::Mark(why);
            if (!JobCancelled()) {
                refreshSuspect = true;
            }
        };
        ComPtr<ABI::Windows::Devices::Radios::IRadioStatics> statics;
        Microsoft::WRL::Wrappers::HStringReference className(
            RuntimeClass_Windows_Devices_Radios_Radio);
        if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics)))) {
            keepLast("Bluetooth::RefreshRadio keep-last (activation failed)");
            return;
        }
        ComPtr<RadioListAsync> operation;
        if (FAILED(statics->GetRadiosAsync(&operation))) {
            keepLast("Bluetooth::RefreshRadio keep-last (GetRadiosAsync failed)");
            return;
        }
        ComPtr<RadioList> list;
        if (FAILED(WaitResult(operation.Get(), list.GetAddressOf(), kStatusTimeoutMs)) || list == nullptr) {
            keepLast("Bluetooth::RefreshRadio keep-last (GetRadiosAsync timeout/error)");
            return;
        }
        unsigned count = 0;
        if (FAILED(list->get_Size(&count))) {
            keepLast("Bluetooth::RefreshRadio keep-last (list size failed)");
            return;
        }
        std::vector<ComPtr<ABI::Windows::Devices::Radios::IRadio>> found;
        bool foundOn = false;
        for (unsigned index = 0; index < count; ++index) {
            ComPtr<ABI::Windows::Devices::Radios::IRadio> radio;
            if (FAILED(list->GetAt(index, radio.GetAddressOf())) || radio == nullptr) {
                continue;
            }
            ABI::Windows::Devices::Radios::RadioKind kind =
                ABI::Windows::Devices::Radios::RadioKind_Other;
            if (FAILED(radio->get_Kind(&kind)) ||
                kind != ABI::Windows::Devices::Radios::RadioKind_Bluetooth) {
                continue;
            }
            ABI::Windows::Devices::Radios::RadioState state =
                ABI::Windows::Devices::Radios::RadioState_Unknown;
            if (SUCCEEDED(radio->get_State(&state)) &&
                state == ABI::Windows::Devices::Radios::RadioState_On) {
                foundOn = true;
            }
            found.push_back(std::move(radio));
        }
        if (found.empty() && radioPresent && cachedRadios.Any()) {
            // WinRT lists no Bluetooth radio but the Win32 stack still has one
            // (seen during the profile-disable tail): don't publish radio=0.
            keepLast("Bluetooth::RefreshRadio keep-last (WinRT no radio, Win32 radio present)");
            return;
        }
        radios = std::move(found);
        radioPresent = !radios.empty();
        radioOn = foundOn;
        cachedRadios.Refresh();
        lastRadioRefreshMs = GetTickCount64();
        if (radioOn && hint == L"Bluetooth access was denied") {
            hint.clear();
        }
    }

    bool SetRadioState(bool enabled) {
        if (radios.empty()) {
            RefreshRadio(true);
        }
        bool changed = false;
        const ABI::Windows::Devices::Radios::RadioState target = enabled
            ? ABI::Windows::Devices::Radios::RadioState_On
            : ABI::Windows::Devices::Radios::RadioState_Off;
        for (const ComPtr<ABI::Windows::Devices::Radios::IRadio>& radio : radios) {
            if (radio == nullptr) {
                continue;
            }
            ComPtr<AccessAsync> operation;
            if (FAILED(radio->SetStateAsync(target, &operation))) {
                continue;
            }
            ABI::Windows::Devices::Radios::RadioAccessStatus status =
                ABI::Windows::Devices::Radios::RadioAccessStatus_Unspecified;
            if (SUCCEEDED(WaitResult(operation.Get(), &status, kOpTimeoutMs)) &&
                status == ABI::Windows::Devices::Radios::RadioAccessStatus_Allowed) {
                changed = true;
            }
        }
        // P5: read the cached IRadio state; RefreshRadio re-enumerates only if
        // get_State fails (avoids the measured 4.9 s cold GetRadiosAsync).
        RefreshRadio(false);
        cachedRadios.Refresh();
        btAudio.clear();
        return changed || radioOn == enabled;
    }

    ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationStatics2> DeviceStatics() const {
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationStatics2> statics;
        Microsoft::WRL::Wrappers::HStringReference className(
            RuntimeClass_Windows_Devices_Enumeration_DeviceInformation);
        if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics)))) {
            return nullptr;
        }
        return statics;
    }

    RadioDevice DeviceFromInformation(
        ABI::Windows::Devices::Enumeration::IDeviceInformation* info) const {
        RadioDevice device;
        if (info == nullptr) {
            return device;
        }
        HSTRING id = nullptr;
        if (SUCCEEDED(info->get_Id(&id))) {
            device.id = HStringToWide(id);
            WindowsDeleteString(id);
        }
        HSTRING name = nullptr;
        if (SUCCEEDED(info->get_Name(&name))) {
            device.name = HStringToWide(name);
            WindowsDeleteString(name);
        }
        device.lowEnergy = ContainsInsensitive(device.id, L"BluetoothLE");
        ComPtr<PropertyMap> properties;
        if (SUCCEEDED(info->get_Properties(&properties)) && properties != nullptr) {
            std::wstring addressText;
            if (ReadProperty(properties.Get(), L"System.Devices.Aep.DeviceAddress", addressText)) {
                device.address = ParseBluetoothAddress(addressText);
                if (device.address == 0 && addressText.size() == 12) {
                    device.address = AddressFromTwelveHex(addressText.c_str());
                }
            }
            bool connected = false;
            if (ReadProperty(properties.Get(), L"System.Devices.Aep.IsConnected", connected)) {
                device.connected = connected;
            }
            bool canPair = false;
            if (ReadProperty(properties.Get(), L"System.Devices.Aep.CanPair", canPair)) {
                device.canPair = canPair;
            }
            int signal = 0;
            if (ReadProperty(properties.Get(), L"System.Devices.Aep.SignalStrength", signal)) {
                device.signal = signal;
            }
        }
        if (device.address == 0) {
            device.address = ParseBluetoothAddress(device.id);
        }
        if (device.address == 0) {
            device.address = AddressFromTaggedId(device.id);
        }
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation2> info2;
        if (SUCCEEDED(info->QueryInterface(IID_PPV_ARGS(&info2))) && info2 != nullptr) {
            ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationPairing> pairingInfo;
            if (SUCCEEDED(info2->get_Pairing(&pairingInfo)) && pairingInfo != nullptr) {
                boolean isPaired = FALSE;
                boolean canPairNow = FALSE;
                if (SUCCEEDED(pairingInfo->get_IsPaired(&isPaired)) && isPaired != FALSE) {
                    device.canPair = false;
                }
                if (SUCCEEDED(pairingInfo->get_CanPair(&canPairNow))) {
                    device.canPair = canPairNow != FALSE;
                }
            }
        }
        return device;
    }

    bool IsPairedInformation(ABI::Windows::Devices::Enumeration::IDeviceInformation* info) const {
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation2> info2;
        if (SUCCEEDED(info->QueryInterface(IID_PPV_ARGS(&info2))) && info2 != nullptr) {
            ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationPairing> pairingInfo;
            if (SUCCEEDED(info2->get_Pairing(&pairingInfo)) && pairingInfo != nullptr) {
                boolean isPaired = FALSE;
                if (SUCCEEDED(pairingInfo->get_IsPaired(&isPaired))) {
                    return isPaired != FALSE;
                }
            }
        }
        ComPtr<PropertyMap> properties;
        if (SUCCEEDED(info->get_Properties(&properties)) && properties != nullptr) {
            bool isPaired = false;
            if (ReadProperty(properties.Get(), L"System.Devices.Aep.IsPaired", isPaired)) {
                return isPaired;
            }
        }
        return false;
    }

    void Upsert(std::vector<RadioDevice>& list, RadioDevice device) {
        UpsertDevice(list, std::move(device));
    }

    void RemoveId(const std::wstring& id) {
        auto drop = [&](std::vector<RadioDevice>& list) {
            list.erase(std::remove_if(list.begin(), list.end(),
                           [&](const RadioDevice& device) { return device.id == id; }),
                list.end());
        };
        drop(paired);
        drop(discovered);
    }

    void NoteDevice(ABI::Windows::Devices::Enumeration::IDeviceInformation* info, bool fromPairQuery) {
        RadioDevice device = DeviceFromInformation(info);
        if (device.id.empty()) {
            return;
        }
        const bool pairedDevice = fromPairQuery || IsPairedInformation(info);
        if (pairedDevice) {
            device.canPair = false;
            if (device.id == errorId && device.connected) {
                errorId.clear();
                errorText.clear();
            }
            const std::wstring id = device.id;
            const uint64_t address = device.address;
            Upsert(paired, std::move(device));
            discovered.erase(std::remove_if(discovered.begin(), discovered.end(),
                                 [&](const RadioDevice& item) {
                                     return item.id == id || (address != 0 && item.address == address);
                                 }),
                discovered.end());
            return;
        }
        if (!discovering || device.name.empty() || LooksLikeAddress(device.name) || !device.canPair) {
            return;
        }
        bool alreadyPaired = false;
        for (const RadioDevice& known : paired) {
            if (SameDevice(known, device)) {
                alreadyPaired = true;
                break;
            }
        }
        if (!alreadyPaired) {
            Upsert(discovered, std::move(device));
        }
    }

    void ApplyUpdate(ABI::Windows::Devices::Enumeration::IDeviceInformationUpdate* update) {
        if (update == nullptr) {
            return;
        }
        HSTRING idValue = nullptr;
        if (FAILED(update->get_Id(&idValue))) {
            return;
        }
        const std::wstring id = HStringToWide(idValue);
        WindowsDeleteString(idValue);
        RadioDevice* device = FindMutable(id);
        if (device == nullptr) {
            return;
        }
        ComPtr<PropertyMap> properties;
        if (FAILED(update->get_Properties(&properties)) || properties == nullptr) {
            return;
        }
        bool connected = device->connected;
        if (ReadProperty(properties.Get(), L"System.Devices.Aep.IsConnected", connected)) {
            device->connected = connected;
            if (connected && id == errorId) {
                errorId.clear();
                errorText.clear();
            }
        }
        int signal = device->signal;
        if (ReadProperty(properties.Get(), L"System.Devices.Aep.SignalStrength", signal)) {
            device->signal = signal;
        }
    }

    ComPtr<DeviceListAsync> StartCollect(bool lowEnergy) {
        HSTRING selector = nullptr;
        if (lowEnergy) {
            ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothLEDeviceStatics2> statics;
            Microsoft::WRL::Wrappers::HStringReference className(
                RuntimeClass_Windows_Devices_Bluetooth_BluetoothLEDevice);
            if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics))) || statics == nullptr ||
                FAILED(statics->GetDeviceSelectorFromPairingState(TRUE, &selector))) {
                return nullptr;
            }
        } else {
            ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothDeviceStatics2> statics;
            Microsoft::WRL::Wrappers::HStringReference className(
                RuntimeClass_Windows_Devices_Bluetooth_BluetoothDevice);
            if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics))) || statics == nullptr ||
                FAILED(statics->GetDeviceSelectorFromPairingState(TRUE, &selector))) {
                return nullptr;
            }
        }
        if (selector == nullptr) {
            return nullptr;
        }
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationStatics> enumeration;
        Microsoft::WRL::Wrappers::HStringReference deviceClass(
            RuntimeClass_Windows_Devices_Enumeration_DeviceInformation);
        auto properties = PropertyList(false);
        if (FAILED(RoGetActivationFactory(deviceClass.Get(), IID_PPV_ARGS(&enumeration))) ||
            enumeration == nullptr || properties == nullptr) {
            WindowsDeleteString(selector);
            return nullptr;
        }
        // PairingState(true) includes IssueInquiry:=False. IsPaired alone returns nothing.
        ComPtr<DeviceListAsync> operation;
        const HRESULT queried = enumeration->FindAllAsyncAqsFilterAndAdditionalProperties(
            selector, properties.Get(), operation.GetAddressOf());
        WindowsDeleteString(selector);
        if (FAILED(queried) || operation == nullptr) {
            return nullptr;
        }
        return operation;
    }

    // Waits for a query started by StartCollect, until the shared deadline.
    bool CollectPaired(bool lowEnergy, DeviceListAsync* operation, ULONGLONG deadline, std::vector<RadioDevice>& dest) {
    ProfileScope profileScope("Bluetooth::CollectPaired");
        if (operation == nullptr) {
            ProfileScope::Mark(lowEnergy ? "Bluetooth::CollectPaired LE start failed"
                                         : "Bluetooth::CollectPaired classic start failed");
            return false;
        }
        const ULONGLONG now = GetTickCount64();
        const DWORD remaining = now >= deadline ? 1 : static_cast<DWORD>(deadline - now);
        ComPtr<DeviceList> list;
        const HRESULT waited = WaitResult(operation, list.GetAddressOf(), remaining);
        if (FAILED(waited) || list == nullptr) {
            char text[128]{};
            std::snprintf(text, sizeof(text), "Bluetooth::CollectPaired %s hr=0x%08lX",
                lowEnergy ? "LE" : "classic", static_cast<unsigned long>(waited));
            ProfileScope::Mark(text);
            ProfileScope::Mark(lowEnergy ? "Bluetooth::CollectPaired LE timeout/error"
                                         : "Bluetooth::CollectPaired classic timeout/error");
            return false;
        }
        unsigned count = 0;
        if (FAILED(list->get_Size(&count))) {
            return false;
        }
        for (unsigned index = 0; index < count; ++index) {
            ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation> info;
            if (FAILED(list->GetAt(index, info.GetAddressOf())) || info == nullptr) {
                continue;
            }
            RadioDevice device = DeviceFromInformation(info.Get());
            if (device.id.empty()) {
                continue;
            }
            device.lowEnergy = lowEnergy || device.lowEnergy;
            device.canPair = false;
            device.name = StripProfileSuffix(std::move(device.name));
            // Trust AEP IsConnected from DeviceFromInformation. Per-device
            // FromBluetoothAddressAsync (ApplyClassic/LeConnection) dominated
            // RefreshPaired wall time and is not needed for list correctness.
            Upsert(dest, std::move(device));
        }
        return true;
    }

    // One radio enumeration updates classic fConnected for all remembered addresses.
    // Preserves connect/disconnect UI accuracy without N WinRT Async round-trips.
    void ReconcileClassicLinks(std::vector<RadioDevice>& devices) {
        ProfileScope profileScope("Bluetooth::ReconcileClassicLinks");
        bool anyClassic = false;
        for (const RadioDevice& device : devices) {
            if (device.address != 0 && !device.lowEnergy) {
                anyClassic = true;
                break;
            }
        }
        if (!anyClassic) {
            return;
        }
        for (RadioDevice& device : devices) {
            if (device.address != 0 && !device.lowEnergy) {
                device.connected = false;
            }
        }
        cachedRadios.ForEach([&](HANDLE radio) {
            for (RadioDevice& device : devices) {
                if (device.address == 0 || device.lowEnergy) {
                    continue;
                }
                if (RadioConnected(radio, device.address)) {
                    device.connected = true;
                }
            }
            return false; // visit every radio
        });
    }

    void RefreshPaired() {
    ProfileScope profileScope("Bluetooth::RefreshPaired");
        std::vector<RadioDevice> next;
        // Round 3 (4): classic and LE queries run in parallel under ONE
        // kStatusTimeoutMs bound (was two serial 2.5 s timeouts = 5.0 s).
        ComPtr<DeviceListAsync> classicOp;
        ComPtr<DeviceListAsync> leOp;
        {
            ProfileScope startScope("Bluetooth::RefreshPaired start queries");
            classicOp = StartCollect(false);
            leOp = StartCollect(true);
        }
        const ULONGLONG deadline = GetTickCount64() + kStatusTimeoutMs;
        const bool classicOk = CollectPaired(false, classicOp.Get(), deadline, next);
        const bool leOk = CollectPaired(true, leOp.Get(), deadline, next);
        if (JobCancelled()) {
            ProfileScope::Mark("Bluetooth::Refresh preempted by user job");
            return;
        }
        if (!classicOk && !leOk) {
            // P4: both queries failed / timed out: keep the last good list.
            ProfileScope::Mark("Bluetooth::RefreshPaired keep-last (both queries failed)");
            refreshSuspect = true;
            return;
        }
        // P4: a classic device that the Win32 stack still remembers (paired)
        // but that this enumeration dropped is a transient AEP gap (seen
        // after the old profile-disable tail). Keep the last good entry and
        // retry instead of publishing an empty list.
        if (radioOn) {
            for (const RadioDevice& previous : paired) {
                if (previous.address == 0 || previous.lowEnergy) {
                    continue;
                }
                const bool present = std::any_of(next.begin(), next.end(), [&](const RadioDevice& device) {
                    return device.id == previous.id || (device.address != 0 && device.address == previous.address);
                });
                if (!present && cachedRadios.Remembered(previous.address)) {
                    ProfileScope::Mark("Bluetooth::RefreshPaired keep-last (paired device missing from AEP)");
                    refreshSuspect = true;
                    next.push_back(previous);
                }
            }
        }
        if (JobCancelled()) {
            return;
        }
        ReconcileClassicLinks(next);
        paired = std::move(next);
        lastPairedRefreshMs = GetTickCount64();
        PrewarmBtAudioEndpoints();
    }

    void PrewarmBtAudioEndpoints() {
        if (dryRun || JobCancelled()) {
            return;
        }
        SyncAudioCacheEpoch();
        std::vector<uint64_t> missing;
        for (const RadioDevice& device : paired) {
            const uint64_t address = ResolveAddress(device);
            if (!device.lowEnergy && address != 0) {
                const auto it = btAudio.find(address);
                if (it == btAudio.end() || it->second.Empty()) {
                    missing.push_back(address);
                }
            }
        }
        if (missing.empty()) {
            return;
        }
        ComPtr<IMMDeviceEnumerator> owned;
        IMMDeviceEnumerator* enumerator = balanceMonitor.Enumerator();
        if (enumerator == nullptr) {
            if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                    IID_PPV_ARGS(&owned)))) {
                return;
            }
            enumerator = owned.Get();
        }
        std::vector<BtAudioEndpoints> scanned(missing.size());
        CollectBtAudioEndpoints(enumerator,
            DEVICE_STATE_ACTIVE | DEVICE_STATE_UNPLUGGED | DEVICE_STATE_DISABLED,
            missing.data(), scanned.data(), missing.size());
        // Batch NOTPRESENT endpoints off the Connect critical path so disconnected
        // headsets already have warm KS filters ready on the very first Connect.
        std::vector<uint64_t> stillMissing;
        std::vector<size_t> stillMissingIdx;
        for (size_t i = 0; i < missing.size(); ++i) {
            if (!scanned[i].Empty()) {
                btAudio[missing[i]] = std::move(scanned[i]);
            } else {
                stillMissing.push_back(missing[i]);
                stillMissingIdx.push_back(i);
            }
        }
        if (!stillMissing.empty() && !JobCancelled()) {
            std::vector<BtAudioEndpoints> notPresent(stillMissing.size());
            CollectBtAudioEndpoints(enumerator, DEVICE_STATE_NOTPRESENT,
                stillMissing.data(), notPresent.data(), stillMissing.size());
            for (size_t i = 0; i < stillMissing.size(); ++i) {
                if (!notPresent[i].Empty()) {
                    btAudio[stillMissing[i]] = std::move(notPresent[i]);
                }
            }
        }
    }

    void StopWatcher() {
        watchGeneration.fetch_add(1);
        {
            // Wait out a callback that already passed the generation check.
            std::lock_guard<std::mutex> callbackLock(callbackMutex);
        }
        {
            std::lock_guard<std::mutex> inboxLock(watchMutex);
            watchInbox.clear();
        }
        candidates.clear();
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceWatcher> current = watcher;
        watcher.Reset();
        if (current == nullptr) {
            return;
        }
        current->Stop();
        const ULONGLONG deadline = GetTickCount64() + 2000;
        for (;;) {
            ABI::Windows::Devices::Enumeration::DeviceWatcherStatus status =
                ABI::Windows::Devices::Enumeration::DeviceWatcherStatus_Created;
            if (FAILED(current->get_Status(&status)) ||
                status == ABI::Windows::Devices::Enumeration::DeviceWatcherStatus_Stopped ||
                status == ABI::Windows::Devices::Enumeration::DeviceWatcherStatus_Created ||
                status == ABI::Windows::Devices::Enumeration::DeviceWatcherStatus_Aborted ||
                GetTickCount64() >= deadline) {
                break;
            }
            Sleep(20);
        }
        current.Reset();
    }

    bool StartWatcher() {
        StopWatcher();
        auto statics = DeviceStatics();
        auto properties = PropertyList(true);
        if (statics == nullptr || properties == nullptr) {
            return false;
        }
        Microsoft::WRL::Wrappers::HStringReference filter(kBluetoothAqs);
        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceWatcher> created;
        if (FAILED(statics->CreateWatcherWithKindAqsFilterAndAdditionalProperties(filter.Get(),
                properties.Get(),
                ABI::Windows::Devices::Enumeration::DeviceInformationKind_AssociationEndpoint,
                &created)) ||
            created == nullptr) {
            return false;
        }
        const uint64_t generation = watchGeneration.load();
        // Queue for the worker (DrainWatchEvents); never touch device lists here.
        const auto post = [this, generation](WatchEvent event) {
            std::lock_guard<std::mutex> callbackLock(callbackMutex);
            if (generation != watchGeneration.load() || wake == nullptr) {
                return;
            }
            event.generation = generation;
            {
                std::lock_guard<std::mutex> inboxLock(watchMutex);
                watchInbox.push_back(std::move(event));
            }
            SetEvent(wake);
        };
        auto added = Microsoft::WRL::Callback<AddedHandler>(
            [post](ABI::Windows::Devices::Enumeration::IDeviceWatcher*,
                ABI::Windows::Devices::Enumeration::IDeviceInformation* info) -> HRESULT {
                if (info != nullptr) {
                    WatchEvent event;
                    event.kind = WatchEvent::Kind::Added;
                    event.info = info;
                    post(std::move(event));
                }
                return S_OK;
            });
        auto updated = Microsoft::WRL::Callback<UpdatedHandler>(
            [post](ABI::Windows::Devices::Enumeration::IDeviceWatcher*,
                ABI::Windows::Devices::Enumeration::IDeviceInformationUpdate* update) -> HRESULT {
                if (update != nullptr) {
                    WatchEvent event;
                    event.kind = WatchEvent::Kind::Updated;
                    event.update = update;
                    post(std::move(event));
                }
                return S_OK;
            });
        auto removed = Microsoft::WRL::Callback<UpdatedHandler>(
            [post](ABI::Windows::Devices::Enumeration::IDeviceWatcher*,
                ABI::Windows::Devices::Enumeration::IDeviceInformationUpdate* update) -> HRESULT {
                if (update != nullptr) {
                    WatchEvent event;
                    event.kind = WatchEvent::Kind::Removed;
                    event.update = update;
                    post(std::move(event));
                }
                return S_OK;
            });
        auto completed = Microsoft::WRL::Callback<StoppedHandler>(
            [post](ABI::Windows::Devices::Enumeration::IDeviceWatcher*, IInspectable*) -> HRESULT {
                WatchEvent event;
                event.kind = WatchEvent::Kind::Completed;
                post(std::move(event));
                return S_OK;
            });
        if (added == nullptr || updated == nullptr || removed == nullptr || completed == nullptr) {
            return false;
        }
        if (FAILED(created->add_Added(added.Get(), &addedToken)) ||
            FAILED(created->add_Updated(updated.Get(), &updatedToken)) ||
            FAILED(created->add_Removed(removed.Get(), &removedToken)) ||
            FAILED(created->add_EnumerationCompleted(completed.Get(), &completedToken))) {
            return false;
        }
        if (FAILED(created->Start())) {
            return false;
        }
        watcher = std::move(created);
        return true;
    }

    // Worker: apply queued watcher events, then publish once.
    void DrainWatchEvents() {
        std::vector<WatchEvent> events;
        {
            std::lock_guard<std::mutex> inboxLock(watchMutex);
            events.swap(watchInbox);
        }
        if (events.empty()) {
            return;
        }
        const uint64_t generation = watchGeneration.load();
        for (WatchEvent& event : events) {
            if (event.generation != generation) {
                continue;
            }
            switch (event.kind) {
            case WatchEvent::Kind::Added: {
                HSTRING idValue = nullptr;
                if (SUCCEEDED(event.info->get_Id(&idValue))) {
                    candidates[HStringToWide(idValue)] = event.info;
                    WindowsDeleteString(idValue);
                }
                NoteDevice(event.info.Get(), false);
                break;
            }
            case WatchEvent::Kind::Updated: {
                HSTRING idValue = nullptr;
                if (FAILED(event.update->get_Id(&idValue))) {
                    break;
                }
                const std::wstring id = HStringToWide(idValue);
                WindowsDeleteString(idValue);
                const auto found = candidates.find(id);
                if (found != candidates.end() && found->second != nullptr &&
                    SUCCEEDED(found->second->Update(event.update.Get()))) {
                    // Re-evaluate: a name or CanPair may only arrive now.
                    NoteDevice(found->second.Get(), false);
                } else {
                    ApplyUpdate(event.update.Get());
                }
                break;
            }
            case WatchEvent::Kind::Removed: {
                HSTRING idValue = nullptr;
                if (SUCCEEDED(event.update->get_Id(&idValue))) {
                    const std::wstring id = HStringToWide(idValue);
                    WindowsDeleteString(idValue);
                    candidates.erase(id);
                    // Only unpaired results leave; paired rows come from refreshes.
                    discovered.erase(std::remove_if(discovered.begin(), discovered.end(),
                                         [&](const RadioDevice& device) { return device.id == id; }),
                        discovered.end());
                }
                break;
            }
            case WatchEvent::Kind::Completed:
                enumerationCompleted = true;
                if (discovering && discovered.empty()) {
                    hint = L"Put the device in pairing mode";
                }
                break;
            }
        }
        Publish();
    }

    bool ConnectLe(uint64_t address) {
        ProfileScope profileScope("Bluetooth::ConnectLe");
        if (address == 0) {
            return false;
        }
        ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothLEDeviceStatics> statics;
        Microsoft::WRL::Wrappers::HStringReference className(
            RuntimeClass_Windows_Devices_Bluetooth_BluetoothLEDevice);
        if (FAILED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics)))) {
            return false;
        }
        ComPtr<LeDeviceAsync> operation;
        if (FAILED(statics->FromBluetoothAddressAsync(address, &operation))) {
            return false;
        }
        ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothLEDevice> device;
        constexpr DWORD kLeConnectTimeoutMs = bluetooth_policy::kLeConnectTimeoutMs;
        if (FAILED(WaitResult(operation.Get(), device.GetAddressOf(), kLeConnectTimeoutMs)) ||
            device == nullptr) {
            return false;
        }
        bool connected = false;
        ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus connStatus =
            ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus_Disconnected;
        if (SUCCEEDED(device->get_ConnectionStatus(&connStatus)) &&
            connStatus == ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus_Connected) {
            connected = true;
        }
        if (!connected) {
            ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothLEDevice3> gatt;
            if (SUCCEEDED(device.As(&gatt)) && gatt != nullptr) {
                ComPtr<GattAsync> services;
                // Uncached forces Windows to actually establish a BLE radio link
                // (Cached returns registry data without paging the radio).
                if (SUCCEEDED(gatt->GetGattServicesWithCacheModeAsync(
                        ABI::Windows::Devices::Bluetooth::BluetoothCacheMode_Uncached, &services)) &&
                    services != nullptr) {
                    ComPtr<ABI::Windows::Devices::Bluetooth::GenericAttributeProfile::IGattDeviceServicesResult>
                        result;
                    if (SUCCEEDED(WaitResult(services.Get(), result.GetAddressOf(), kLeConnectTimeoutMs)) &&
                        result != nullptr) {
                        ABI::Windows::Devices::Bluetooth::GenericAttributeProfile::GattCommunicationStatus
                            gattStatus = ABI::Windows::Devices::Bluetooth::GenericAttributeProfile::
                                GattCommunicationStatus_Unreachable;
                        if (SUCCEEDED(result->get_Status(&gattStatus)) &&
                            gattStatus == ABI::Windows::Devices::Bluetooth::GenericAttributeProfile::
                                              GattCommunicationStatus_Success) {
                            connected = true;
                        }
                    }
                }
            }
            if (!connected && SUCCEEDED(device->get_ConnectionStatus(&connStatus)) &&
                connStatus == ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus_Connected) {
                connected = true;
            }
        }
        ComPtr<ABI::Windows::Foundation::IClosable> closable;
        if (SUCCEEDED(device.As(&closable)) && closable != nullptr) {
            closable->Close();
        }
        return connected;
    }

    [[nodiscard]] bool JobCancelled() const noexcept {
        return !running.load() ||
            (cancelJob != nullptr && WaitForSingleObject(cancelJob, 0) == WAIT_OBJECT_0);
    }

    // Reusable RAII link-wait session per Connect / Disconnect / Guard operation:
    // opens IBluetoothDevice once, attaches put_Completed so ConnectionStatusChanged
    // registers immediately (~18 ms vs 50-62 ms poll), and stays subscribed across
    // Phase 1 / Phase 2 / ServiceTask / Guard sub-waits without teardown churn.
    struct LinkWaitSession {
        uint64_t address = 0;
        std::shared_ptr<LinkSignal> signal = std::make_shared<LinkSignal>();
        ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothDevice> device;
        ComPtr<ClassicDeviceAsync> opening;
        EventRegistrationToken token{};
        bool registered = false;

        explicit LinkWaitSession(uint64_t addr) : address(addr) {
            if (addr == 0 || signal == nullptr || signal->event == nullptr) {
                return;
            }
            ComPtr<ABI::Windows::Devices::Bluetooth::IBluetoothDeviceStatics> statics;
            Microsoft::WRL::Wrappers::HStringReference className(
                RuntimeClass_Windows_Devices_Bluetooth_BluetoothDevice);
            if (SUCCEEDED(RoGetActivationFactory(className.Get(), IID_PPV_ARGS(&statics))) &&
                statics != nullptr &&
                SUCCEEDED(statics->FromBluetoothAddressAsync(addr, opening.GetAddressOf())) &&
                opening != nullptr) {
                // Wake the worker as soon as FromBluetoothAddressAsync finishes
                // so ConnectionStatusChanged attaches with zero poll lag.
                static_cast<void>(AttachAsyncCompleted(opening.Get(), signal));
            }
        }

        LinkWaitSession(const LinkWaitSession&) = delete;
        LinkWaitSession& operator=(const LinkWaitSession&) = delete;

        ~LinkWaitSession() { Close(); }

        void TryRegister() {
            if (registered || opening == nullptr || signal == nullptr || signal->event == nullptr) {
                return;
            }
            ComPtr<IAsyncInfo> info;
            AsyncStatus status = AsyncStatus::Started;
            if (FAILED(opening.As(&info)) || FAILED(info->get_Status(&status))) {
                opening.Reset();
                return;
            }
            if (status == AsyncStatus::Started) {
                return;
            }
            if (status == AsyncStatus::Completed &&
                SUCCEEDED(opening->GetResults(device.GetAddressOf())) && device != nullptr) {
                const auto sig = signal;
                auto handler = Microsoft::WRL::Callback<
                    __FITypedEventHandler_2_Windows__CDevices__CBluetooth__CBluetoothDevice_IInspectable>(
                    [sig](ABI::Windows::Devices::Bluetooth::IBluetoothDevice*, IInspectable*) -> HRESULT {
                        if (sig->event != nullptr) {
                            SetEvent(sig->event);
                        }
                        return S_OK;
                    });
                if (handler != nullptr &&
                    SUCCEEDED(device->add_ConnectionStatusChanged(handler.Get(), &token))) {
                    registered = true;
                }
            }
            opening.Reset();
        }

        [[nodiscard]] bool DeviceSays(bool wantConnected) const {
            if (!registered || device == nullptr) {
                return false;
            }
            ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus status =
                ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus_Disconnected;
            return SUCCEEDED(device->get_ConnectionStatus(&status)) &&
                (status == ABI::Windows::Devices::Bluetooth::BluetoothConnectionStatus_Connected) ==
                    wantConnected;
        }

        void Close() noexcept {
            if (registered && device != nullptr) {
                device->remove_ConnectionStatusChanged(token);
                registered = false;
            }
            if (opening != nullptr) {
                ComPtr<IAsyncInfo> info;
                if (SUCCEEDED(opening.As(&info))) {
                    info->Cancel();
                }
                opening.Reset();
            }
            if (device != nullptr) {
                ComPtr<ABI::Windows::Foundation::IClosable> closable;
                if (SUCCEEDED(device.As(&closable)) && closable != nullptr) {
                    closable->Close();
                }
                device.Reset();
            }
        }
    };

    // Event-driven link wait using a reusable LinkWaitSession. Wakes immediately
    // on cancelJob, ConnectionStatusChanged, async registration completion, or
    // optional caller handle; uses adaptive fallback poll slice (15 ms while
    // unregistered, 250 ms once OS event delivery is active).
    LinkWait WaitLinkSession(
        LinkWaitSession& session, bool wantConnected, DWORD timeoutMs, HANDLE extra = nullptr) {
        ProfileScope profileScope("Bluetooth::WaitForLink");
        constexpr DWORD kNone = MAXDWORD;
        HANDLE handles[3]{};
        DWORD count = 0;
        if (cancelJob != nullptr) {
            handles[count++] = cancelJob;
        }
        DWORD linkIndex = kNone;
        if (session.signal != nullptr && session.signal->event != nullptr) {
            linkIndex = count;
            handles[count++] = session.signal->event;
        }
        DWORD extraIndex = kNone;
        if (extra != nullptr) {
            extraIndex = count;
            handles[count++] = extra;
        }
        LinkWait result = LinkWait::Timeout;
        const ULONGLONG started = GetTickCount64();
        const ULONGLONG deadline = started + timeoutMs;
        session.TryRegister();
        for (;;) {
            if (cachedRadios.Connected(session.address) == wantConnected ||
                session.DeviceSays(wantConnected)) {
                ProfileScope::Mark(wantConnected ? "Bluetooth::WaitForLink up" : "Bluetooth::WaitForLink down");
                result = LinkWait::Reached;
                break;
            }
            if (JobCancelled()) {
                ProfileScope::Mark("Bluetooth::WaitForLink cancelled");
                result = LinkWait::Cancelled;
                break;
            }
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                ProfileScope::Mark("Bluetooth::WaitForLink timeout");
                break;
            }
            const DWORD pollCap = bluetooth_policy::LinkWaitPollSliceMs(
                static_cast<uint32_t>(now - started), session.registered);
            const DWORD slice = static_cast<DWORD>(std::min<ULONGLONG>(pollCap, deadline - now));
            DWORD waited = WAIT_TIMEOUT;
            if (count == 0) {
                Sleep(slice);
            } else {
                waited = WaitForMultipleObjects(count, handles, FALSE, slice);
            }
            if (linkIndex != kNone && waited == WAIT_OBJECT_0 + linkIndex) {
                ProfileScope::Mark("Bluetooth::WaitForLink event");
            } else if (extraIndex != kNone && waited == WAIT_OBJECT_0 + extraIndex) {
                result = LinkWait::Extra;
                break;
            } else if (waited == WAIT_FAILED) {
                Sleep(slice);
            }
            session.TryRegister();
        }
        return result;
    }

    LinkWait WaitLink(uint64_t address, bool wantConnected, DWORD timeoutMs, HANDLE extra = nullptr) {
        LinkWaitSession session(address);
        return WaitLinkSession(session, wantConnected, timeoutMs, extra);
    }

    // Starts steps on a helper thread, chained after the previous task.
    std::shared_ptr<ServiceTask> StartServiceTask(uint64_t address, const char* scopeName,
        std::vector<ServiceStep> steps, const char* resultMark = nullptr) {
        for (auto it = taskThreads.begin(); it != taskThreads.end();) {
            if (WaitForSingleObject(*it, 0) == WAIT_OBJECT_0) {
                CloseHandle(*it);
                it = taskThreads.erase(it);
            } else {
                ++it;
            }
        }
        auto task = std::make_shared<ServiceTask>();
        task->address = address;
        task->scopeName = scopeName;
        task->resultMark = resultMark;
        task->steps = std::move(steps);
        if (lastTask != nullptr && !lastTask->Done()) {
            task->previous = lastTask;
        }
        if (task->done == nullptr) {
            return nullptr;
        }
        auto* holder = new std::shared_ptr<ServiceTask>(task);
        HANDLE helper = CreateThread(nullptr, 0, ServiceTaskThread, holder, 0, nullptr);
        if (helper == nullptr) {
            delete holder;
            ProfileScope::Mark("Bluetooth::ServiceTask thread failed");
            return nullptr;
        }
        taskThreads.push_back(helper);
        lastTask = task;
        return task;
    }

    // Bounded, cancellable wait for the previous service task (worker).
    bool WaitTaskIdle(DWORD timeoutMs) {
        if (lastTask == nullptr || lastTask->Done()) {
            return true;
        }
        ProfileScope profileScope("Bluetooth::WaitServiceTask");
        HANDLE handles[2]{lastTask->done, cancelJob};
        const DWORD count = cancelJob != nullptr ? 2u : 1u;
        return WaitForMultipleObjects(count, handles, FALSE, timeoutMs) == WAIT_OBJECT_0;
    }

    // Watches the link while a service task runs; returns at link-up even if
    // the task is still inside SetServiceState (round 3, item 2).
    LinkWait WaitLinkDuringTask(LinkWaitSession& session, const std::shared_ptr<ServiceTask>& task) {
        const ULONGLONG deadline = GetTickCount64() + kToggleTotalWaitMs;
        HANDLE extra = task != nullptr ? task->done : nullptr;
        ULONGLONG tailDeadline = deadline;
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            const ULONGLONG until = std::min(deadline, tailDeadline);
            const DWORD remaining = now >= until ? 0 : static_cast<DWORD>(until - now);
            const LinkWait waited = WaitLinkSession(session, true, remaining, extra);
            if (waited != LinkWait::Extra) {
                if (waited == LinkWait::Reached && task != nullptr && !task->Done()) {
                    ProfileScope::Mark("Bluetooth::Connect link-up during service task");
                }
                if (waited == LinkWait::Cancelled && task != nullptr) {
                    task->cancel.store(true);
                }
                return waited;
            }
            ProfileScope::Mark("Bluetooth::ServiceTask done before link");
            extra = nullptr;
            tailDeadline = GetTickCount64() + kToggleLinkWaitMs;
        }
    }

    BtAudioEndpoints& EnsureBtAudioEndpoints(uint64_t address, bool forceRediscover = false) {
        SyncAudioCacheEpoch();
        auto it = btAudio.find(address);
        if (forceRediscover || it == btAudio.end() || it->second.Empty()) {
            BtAudioEndpoints found = FindBtAudioEndpoints(address, balanceMonitor.Enumerator());
            if (!found.Empty()) {
                btAudio[address] = std::move(found);
                return btAudio[address];
            }
            if (it != btAudio.end()) {
                return it->second;
            }
            static BtAudioEndpoints empty;
            return empty;
        }
        return it->second;
    }

    std::vector<std::wstring> ReconnectFilters(uint64_t address, bool forceRediscover) {
        const BtAudioEndpoints& ep = EnsureBtAudioEndpoints(address, forceRediscover);
        return audio_policy::SelectConnectFilters(
            ep.a2dpFilters, ep.hfpFilters, handsFree.load());
    }

    int KsDisconnectAll(uint64_t address) {
        if (address == 0) {
            return 0;
        }
        SyncAudioCacheEpoch();
        IMMDeviceEnumerator* sharedEnum = balanceMonitor.Enumerator();
        if (const auto cached = btAudio.find(address);
            cached != btAudio.end() && !cached->second.Empty()) {
            const int accepted = KsOneShot(
                audio_policy::SelectDisconnectFilters(
                    cached->second.a2dpFilters, cached->second.hfpFilters),
                kKsPropOneShotDisconnect, nullptr, sharedEnum);
            if (accepted > 0) {
                return accepted;
            }
        }
        const BtAudioEndpoints& fresh = EnsureBtAudioEndpoints(address, true);
        return KsOneShot(
            audio_policy::SelectDisconnectFilters(fresh.a2dpFilters, fresh.hfpFilters),
            kKsPropOneShotDisconnect, nullptr, sharedEnum);
    }

    LinkWait PageWithFilters(LinkWaitSession& session, std::vector<std::wstring> filters,
        ULONGLONG deadline, bool& acceptedOut) {
        acceptedOut = false;
        if (filters.empty()) {
            return LinkWait::Timeout;
        }
        if (lastKsTask != nullptr) {
            lastKsTask->cancel.store(true, std::memory_order_release);
        }
        lastKsTask = StartKsReconnect(filters);
        HANDLE extra = lastKsTask != nullptr ? lastKsTask->done : nullptr;
        if (extra == nullptr) {
            acceptedOut = KsOneShot(filters, kKsPropOneShotReconnect, nullptr,
                              balanceMonitor.Enumerator()) > 0;
            if (!acceptedOut) {
                return LinkWait::Timeout;
            }
        }
        for (;;) {
            const ULONGLONG now = GetTickCount64();
            const LinkWait w = WaitLinkSession(
                session, true, now >= deadline ? 0 : static_cast<DWORD>(deadline - now), extra);
            if (w != LinkWait::Extra) {
                acceptedOut = acceptedOut || extra == nullptr ||
                    lastKsTask->accepted.load(std::memory_order_acquire) > 0;
                return w;
            }
            extra = nullptr;
            if (lastKsTask->accepted.load(std::memory_order_acquire) <= 0) {
                return LinkWait::Timeout;
            }
            acceptedOut = true;
        }
    }

    // Audio page: two-phase KS one-shot reconnect on the stereo A2DP filter
    // within one bounded budget, reusing a single LinkWaitSession across phases.
    LinkWait PageAudio(LinkWaitSession& session, const AudioPagePlan& plan, bool& requested) {
        ProfileScope profileScope("Bluetooth::PageAudio");
        const uint64_t address = session.address;
        requested = false;
        SyncAudioCacheEpoch();
        const ULONGLONG started = GetTickCount64();
        const ULONGLONG finalDeadline = started + plan.totalBudgetMs;
        const bool hadCache = btAudio.contains(address) && !btAudio[address].Empty();
        const bool hasSecondAttempt =
            plan.maxKsAttempts >= 2 && plan.nudgeRetryAtMs > 0 && plan.nudgeRetryAtMs < plan.totalBudgetMs;
        const ULONGLONG phase1Deadline =
            hasSecondAttempt ? (started + plan.nudgeRetryAtMs) : finalDeadline;

        std::vector<std::wstring> filters = ReconnectFilters(address, !hadCache);
        LinkWait waited = PageWithFilters(session, filters, phase1Deadline, requested);
        if (waited == LinkWait::Reached || waited == LinkWait::Cancelled) {
            return waited;
        }
        if (JobCancelled()) {
            return LinkWait::Cancelled;
        }
        if (!requested && hadCache) {
            // Cached filter IDs may be stale after sleep/driver restart: refresh now.
            filters = ReconnectFilters(address, true);
            waited = PageWithFilters(session, filters, finalDeadline, requested);
            return (waited == LinkWait::Timeout && JobCancelled()) ? LinkWait::Cancelled : waited;
        }
        if (hasSecondAttempt && requested && !filters.empty() && GetTickCount64() < finalDeadline) {
            ProfileScope::Mark("Bluetooth::PageAudio phase-2 KS nudge");
            bool phase2Accepted = false;
            waited = PageWithFilters(session, std::move(filters), finalDeadline, phase2Accepted);
            requested = requested || phase2Accepted;
            return (waited == LinkWait::Timeout && JobCancelled()) ? LinkWait::Cancelled : waited;
        }
        return (waited == LinkWait::Timeout && JobCancelled()) ? LinkWait::Cancelled : waited;
    }

    // P2 connect. Audio: KS reconnect page (with mid-window nudge), then (only
    // if no KS filter accepted) 110B enable-only when disabled or ONE A2DP
    // toggle on a helper thread, publishing at link-up even mid-toggle.
    LinkWait ConnectClassic(uint64_t address, bool isLowEnergy, bool& audio) {
        ProfileScope profileScope("Bluetooth::ConnectClassic");
        SyncAudioCacheEpoch();
        audio = btAudio.contains(address) && !btAudio[address].Empty();
        if (address == 0 || !running.load()) {
            return LinkWait::Timeout;
        }
        bool alreadyConnected = false;
        bool remembered = false;
        cachedRadios.ForEach([&](HANDLE radio) {
            BLUETOOTH_DEVICE_INFO info{};
            if (!LoadDeviceInfo(radio, address, info)) {
                return false;
            }
            remembered = remembered || info.fRemembered != FALSE;
            audio = audio || UsesAudio(radio, info);
            alreadyConnected = alreadyConnected || info.fConnected != FALSE;
            return alreadyConnected && audio && remembered;
        });
        const ConnectRoute route = ChooseConnectRoute(isLowEnergy, remembered, alreadyConnected, audio);
        if (route == ConnectRoute::AlreadyConnected) {
            ProfileScope::Mark("Bluetooth::Connect already up");
            if (audio) {
                lastKsTask = StartKsReconnect(ReconnectFilters(address, false));
            }
            return LinkWait::Reached;
        }
        if (route == ConnectRoute::LowEnergyDirect) {
            ProfileScope::Mark("Bluetooth::Connect branch=ble-direct");
            return ConnectLe(address) ? LinkWait::Reached : LinkWait::Timeout;
        }
        if (route == ConnectRoute::FailFastUnknown) {
            ProfileScope::Mark("Bluetooth::Connect fail-fast unknown device");
            return LinkWait::Timeout;
        }
        LinkWaitSession linkSession(address);
        if (route == ConnectRoute::ClassicGeneral) {
            const auto nudge = [&](HANDLE radio) {
                BLUETOOTH_DEVICE_INFO info{};
                if (LoadDeviceInfo(radio, address, info)) {
                    EnableGeneral(radio, info);
                }
                return false;
            };
            cachedRadios.ForEach(nudge);
            LinkWait waited = WaitLinkSession(linkSession, true, bluetooth_policy::kGeneralConnectFirstWaitMs);
            if (waited != LinkWait::Timeout) {
                return waited;
            }
            cachedRadios.ForEach(nudge);
            return WaitLinkSession(linkSession, true, bluetooth_policy::kGeneralConnectRetryWaitMs);
        }
        // ClassicAudio path.
        // A superseded toggle may still be inside the driver: never stack a
        // page on top of it (bounded, cancellable).
        if (!WaitTaskIdle(kTaskJoinMs)) {
            if (JobCancelled()) {
                return LinkWait::Cancelled;
            }
            ProfileScope::Mark("Bluetooth::Connect previous service task still running");
        }
        const bool leftDisabled = toggleTask != nullptr && toggleTask->address == address &&
            toggleTask->Done() && toggleTask->leftDisabled.load();
        if (leftDisabled) {
            ProfileScope::Mark("Bluetooth::Connect branch=reenable-a2dp");
            toggleTask = StartServiceTask(address, "Bluetooth::A2dpReenable",
                {ServiceStep{0x110B, BLUETOOTH_SERVICE_ENABLE}});
            if (toggleTask != nullptr) {
                const LinkWait waited = WaitLinkDuringTask(linkSession, toggleTask);
                if (waited != LinkWait::Timeout) {
                    return waited;
                }
            }
        }
        AudioPagePlan pagePlan = ComputeAudioPagePlan(leftDisabled, false, true);
        bool requested = false;
        const LinkWait paged = PageAudio(linkSession, pagePlan, requested);
        if (paged != LinkWait::Timeout) {
            return paged; // Reached or Cancelled
        }
        if (JobCancelled()) {
            return LinkWait::Cancelled;
        }
        if (requested) {
            // The audio stack accepted the reconnect and paged the device but
            // it never answered (off / out of range): report failure now.
            ProfileScope::Mark("Bluetooth::Connect paged, no answer");
            return LinkWait::Timeout;
        }
        // Check whether 110B is currently disabled (externally or from a prior
        // run) before running a full disable+enable toggle (~1.6 s vs ~6.1 s).
        bool a2dpKnown = false;
        bool a2dpInstalled = true;
        cachedRadios.ForEach([&](HANDLE radio) {
            BLUETOOTH_DEVICE_INFO info{};
            if (!LoadDeviceInfo(radio, address, info)) {
                return false;
            }
            const std::vector<GUID> installed = InstalledServices(radio, info);
            if (!installed.empty()) {
                a2dpKnown = true;
                const GUID a2dpGuid = ServiceUuid(0x110B);
                a2dpInstalled = std::any_of(installed.begin(), installed.end(),
                    [&](const GUID& s) { return IsEqualGUID(s, a2dpGuid) != FALSE; });
            }
            return a2dpKnown;
        });
        pagePlan = ComputeAudioPagePlan(leftDisabled, a2dpKnown, a2dpInstalled);
        if (pagePlan.fallbackIfNotRequested == AudioFallbackMode::EnableA2dpOnly) {
            ProfileScope::Mark("Bluetooth::Connect branch=enable-a2dp-only");
            toggleTask = StartServiceTask(address, "Bluetooth::A2dpEnableOnly",
                {ServiceStep{0x110B, BLUETOOTH_SERVICE_ENABLE}});
        } else {
            ProfileScope::Mark("Bluetooth::Connect page failed, A2DP toggle");
            ProfileScope::Mark("Bluetooth::Connect branch=toggle");
            toggleTask = StartServiceTask(address, "Bluetooth::A2dpToggle",
                {ServiceStep{0x110B, BLUETOOTH_SERVICE_DISABLE}, ServiceStep{0x110B, BLUETOOTH_SERVICE_ENABLE}});
        }
        if (toggleTask == nullptr) {
            return LinkWait::Timeout;
        }
        return WaitLinkDuringTask(linkSession, toggleTask);
    }

    // P1: IOCTL_BTH_DISCONNECT_DEVICE only (no BluetoothSetServiceState
    // disables), then an event wait for the link to go down. Runs at once
    // even if a superseded toggle is still in SetServiceState; that task is
    // told to stop before its next step.
    LinkWait DisconnectClassic(uint64_t address) {
        ProfileScope profileScope("Bluetooth::DisconnectClassic");
        if (address == 0) {
            return LinkWait::Timeout;
        }
        if (lastKsTask != nullptr) {
            lastKsTask->cancel.store(true, std::memory_order_release);
        }
        if (lastTask != nullptr && !lastTask->Done() && lastTask->address == address) {
            lastTask->cancel.store(true);
            ProfileScope::Mark("Bluetooth::Disconnect cancel running service task");
        }
        bool issued = false;
        cachedRadios.ForEach([&](HANDLE radio) {
            DWORD returned = 0;
            ProfileScope ioctlScope("Bluetooth::DisconnectIoctl");
            if (DeviceIoControl(radio, kDisconnectIoctl, &address, sizeof(address), nullptr, 0, &returned,
                    nullptr) != FALSE) {
                issued = true;
            }
            return false; // every radio
        });
        if (!issued) {
            ProfileScope::Mark("Bluetooth::DisconnectIoctl failed");
        }
        const LinkWait waited = WaitLink(address, false, kDisconnectWaitMs);
        if (waited == LinkWait::Timeout && !cachedRadios.Connected(address)) {
            return LinkWait::Reached;
        }
        return waited;
    }

    // Audio devices: graceful KS one-shot disconnect of every profile so the
    // headset does not treat it as link loss (and auto-reconnect), and the
    // next one-shot reconnect pages cleanly. Falls back to / finishes with
    // the ACL disconnect IOCTL when no filter accepts or the link stays up.
    LinkWait DisconnectDevice(uint64_t address, bool& audioOut) {
        audioOut = false;
        if (address == 0) {
            return LinkWait::Timeout;
        }
        if (lastKsTask != nullptr) {
            lastKsTask->cancel.store(true, std::memory_order_release);
        }
        SyncAudioCacheEpoch();
        bool audio = btAudio.contains(address) && !btAudio[address].Empty();
        if (!audio) {
            cachedRadios.ForEach([&](HANDLE radio) {
                BLUETOOTH_DEVICE_INFO info{};
                if (!LoadDeviceInfo(radio, address, info)) {
                    return false;
                }
                audio = UsesAudio(radio, info);
                return true;
            });
        }
        audioOut = audio;
        if (audio) {
            if (lastTask != nullptr && !lastTask->Done() && lastTask->address == address) {
                lastTask->cancel.store(true);
                ProfileScope::Mark("Bluetooth::Disconnect cancel running service task");
            }
            if (KsDisconnectAll(address) > 0) {
                const LinkWait waited = WaitLink(address, false, kKsDisconnectWaitMs);
                if (waited != LinkWait::Timeout) {
                    return waited;
                }
                ProfileScope::Mark("Bluetooth::Disconnect KS left link up, forcing ACL down");
            }
        }
        return DisconnectClassic(address);
    }

    // After a disconnect was published: if a superseded service task was
    // still running, wait for it (bounded, cancellable by a newer Connect)
    // and drop the link again if its enable re-paged the device.
    void ReapTaskAfterDisconnect(uint64_t address) {
        if (lastTask == nullptr || lastTask->Done() || lastTask->address != address) {
            return;
        }
        if (!WaitTaskIdle(kTaskJoinMs) || JobCancelled()) {
            return;
        }
        if (cachedRadios.Connected(address)) {
            ProfileScope::Mark("Bluetooth::Disconnect re-drop after service task");
            DisconnectClassic(address);
        }
    }

    // Round 4 / Cycle 10: after a disconnect, watch ~2 s for the link to bounce
    // back and drop it gracefully (KS one-shot before ACL IOCTL for audio
    // headsets so the guard itself does not trigger link-loss auto-reconnect),
    // allowing up to plan.maxRedrops inside the guard window. Ends immediately
    // on ANY newer user job (Connect/Disconnect/SetRadio/Discovery/Pair).
    void GuardAfterDisconnect(uint64_t address, bool isAudio) {
        if (address == 0 || !running.load()) {
            return;
        }
        ProfileScope profileScope("Bluetooth::DisconnectGuard");
        const DisconnectGuardPlan plan = ComputeDisconnectGuardPlan(isAudio);
        const uint64_t connectSeq = userConnectSeq.load();
        const ULONGLONG deadline = GetTickCount64() + plan.windowMs;
        LinkWaitSession linkSession(address);
        int redrops = 0;
        while (redrops < plan.maxRedrops && !JobCancelled() && userConnectSeq.load() == connectSeq) {
            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) {
                ProfileScope::Mark("Bluetooth::Disconnect guard quiet");
                break;
            }
            guardActive.store(true);
            const LinkWait waited = JobCancelled()
                ? LinkWait::Cancelled
                : WaitLinkSession(linkSession, true, static_cast<DWORD>(deadline - now));
            guardActive.store(false);
            if (waited != LinkWait::Reached) {
                ProfileScope::Mark(waited == LinkWait::Cancelled ? "Bluetooth::Disconnect guard cancelled"
                                                                 : "Bluetooth::Disconnect guard quiet");
                break;
            }
            if (JobCancelled() || userConnectSeq.load() != connectSeq) {
                ProfileScope::Mark("Bluetooth::Disconnect guard cancelled");
                break;
            }
            ++redrops;
            ProfileScope::Mark("Bluetooth::Disconnect guard re-drop");
            if (plan.audioRedropMode == GuardRedropMode::GracefulKsThenAcl &&
                KsDisconnectAll(address) > 0) {
                const LinkWait ksDrop = WaitLinkSession(linkSession, false, plan.ksRedropWaitMs);
                if (ksDrop == LinkWait::Reached) {
                    continue;
                }
                if (ksDrop == LinkWait::Cancelled) {
                    break;
                }
            }
            DisconnectClassic(address);
        }
        guardActive.store(false);
    }

    // Round 4: explicit user change of the HFP policy. ONE 111E disable (off)
    // or enable (on) per paired audio device, on a helper task chained after
    // any running toggle so the worker is never blocked by the ~3 s call.
    void ApplyHfpPolicy(bool enabled) {
        if (dryRun) {
            ProfileScope::Mark("Bluetooth::HfpPolicy dry-run skip");
            return;
        }
        for (const RadioDevice& device : paired) {
            uint64_t address = device.address;
            if (address == 0) {
                address = AddressFromTaggedId(device.id);
            }
            if (address == 0 || device.lowEnergy) {
                continue;
            }
            bool act = false;
            cachedRadios.ForEach([&](HANDLE radio) {
                BLUETOOTH_DEVICE_INFO info{};
                if (!LoadDeviceInfo(radio, address, info) || info.fRemembered == FALSE || !UsesAudio(radio, info)) {
                    return false;
                }
                const std::vector<GUID> installed = InstalledServices(radio, info);
                const bool hasHfp = std::any_of(installed.begin(), installed.end(),
                    [](const GUID& service) { return IsEqualGUID(service, ServiceUuid(0x111E)) != FALSE; });
                // Off: disable only if enabled. On: enable only if missing
                // (an empty list means unknown: enabling is non-destructive).
                act = enabled ? !hasHfp : hasHfp;
                return true;
            });
            if (!act) {
                ProfileScope::Mark(enabled ? "Bluetooth::HfpPolicy set on nothing to do"
                                           : "Bluetooth::HfpPolicy set off nothing to do");
                continue;
            }
            StartServiceTask(address, enabled ? "Bluetooth::HfpPolicyEnable" : "Bluetooth::HfpPolicyDisable",
                {ServiceStep{0x111E, enabled ? static_cast<DWORD>(BLUETOOTH_SERVICE_ENABLE) : static_cast<DWORD>(BLUETOOTH_SERVICE_DISABLE)}},
                enabled ? "Bluetooth::HfpPolicy set on enable rc=" : "Bluetooth::HfpPolicy set off disable rc=");
        }
    }

    LinkWait ConnectDevice(const RadioDevice& device, bool& audio) {
        audio = false;
        const uint64_t address = ResolveAddress(device);
        return ConnectClassic(address, device.lowEnergy, audio);
    }

    static bool FindActiveEndpointById(IMMDeviceEnumerator* enumerator,
        const std::vector<std::wstring>& ids, ComPtr<IMMDevice>* outDevice,
        std::wstring* outId) {
        if (enumerator == nullptr) {
            return false;
        }
        for (const std::wstring& id : ids) {
            ComPtr<IMMDevice> dev;
            DWORD state = 0;
            if (!id.empty() && SUCCEEDED(enumerator->GetDevice(id.c_str(), &dev)) &&
                dev != nullptr && SUCCEEDED(dev->GetState(&state)) &&
                state == DEVICE_STATE_ACTIVE) {
                if (outDevice != nullptr) {
                    *outDevice = std::move(dev);
                }
                if (outId != nullptr) {
                    *outId = id;
                }
                return true;
            }
        }
        return false;
    }

    void PostConnect(const Job& job) {
        ProfileScope profileScope("Bluetooth::PostConnect");
        const RadioDevice* device = FindMutable(job.id);
        const uint64_t address = device != nullptr ? ResolveAddress(*device) : 0;
        if (address == 0 || JobCancelled() || !cachedRadios.Connected(address)) {
            return;
        }

        ComPtr<IMMDeviceEnumerator> ownedEnum;
        IMMDeviceEnumerator* enumerator = balanceMonitor.Enumerator();
        if (enumerator == nullptr) {
            static_cast<void>(CoCreateInstance(
                __uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&ownedEnum)));
            enumerator = ownedEnum.Get();
        }

        SyncAudioCacheEpoch();
        BtAudioEndpoints& ep = EnsureBtAudioEndpoints(
            address, !btAudio.contains(address) || btAudio[address].a2dpEndpointIds.empty());

        ComPtr<IMMDevice> activeA2dp;
        std::wstring activeId;
        const bool hasA2dpEndpointOrFilter =
            !ep.a2dpEndpointIds.empty() || !ep.a2dpFilters.empty();

        if (!ep.Empty() && enumerator != nullptr) {
            const ULONGLONG started = GetTickCount64();
            const ULONGLONG deadline = started + kAudioReadyWaitMs;
            const ULONGLONG retryAt = started + kAudioReadyRetryKsMs;
            HANDLE endpointActive = balanceMonitor.EndpointActiveEvent();
            HANDLE waitHandles[2]{};
            DWORD waitCount = 0;
            if (endpointActive != nullptr) {
                waitHandles[waitCount++] = endpointActive;
            }
            if (cancelJob != nullptr) {
                waitHandles[waitCount++] = cancelJob;
            }
            bool retriedKs = false;
            while ((!ep.a2dpEndpointIds.empty() || !ep.a2dpFilters.empty()) && !JobCancelled()) {
                if (FindActiveEndpointById(enumerator, ep.a2dpEndpointIds, &activeA2dp, &activeId)) {
                    break;
                }
                const ULONGLONG now = GetTickCount64();
                if (!retriedKs && now >= retryAt && (lastKsTask == nullptr || lastKsTask->Done())) {
                    retriedKs = true;
                    BtAudioEndpoints refreshed = FindBtAudioEndpoints(address, enumerator);
                    if (!refreshed.Empty()) {
                        btAudio[address] = std::move(refreshed);
                        ep = btAudio[address];
                    }
                    if (FindActiveEndpointById(
                            enumerator, ep.a2dpEndpointIds, &activeA2dp, &activeId)) {
                        break;
                    }
                    lastKsTask = StartKsReconnect(ep.a2dpFilters);
                }
                if (now >= deadline) {
                    break;
                }
                const ULONGLONG nextWake = (!retriedKs && retryAt < deadline) ? retryAt : deadline;
                if (endpointActive != nullptr && waitCount > 0) {
                    const DWORD slice = static_cast<DWORD>(
                        std::min<ULONGLONG>(250ULL, nextWake - now));
                    static_cast<void>(WaitForMultipleObjects(waitCount, waitHandles, FALSE, slice));
                } else {
                    WaitPollSlice(nextWake, kAudioReadyPollMs);
                }
            }
            if (JobCancelled()) {
                return;
            }
            const bool hfpOn = handsFree.load();
            if (activeA2dp != nullptr) {
                EnsureDefaultAudioOutput(enumerator, activeId, address, hfpOn);
                ComPtr<IAudioEndpointVolume> volume;
                if (SUCCEEDED(activeA2dp->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL,
                        nullptr, reinterpret_cast<void**>(volume.GetAddressOf())))) {
                    audio_policy::RepairBluetoothBalance(volume.Get());
                }
                balanceMonitor.MarkDirty();
            }
            const bool anyHfpActive =
                FindActiveEndpointById(enumerator, ep.hfpEndpointIds, nullptr, nullptr);
            if (audio_policy::ShouldReconnectHfpPostConnect(
                    hfpOn, activeA2dp != nullptr, anyHfpActive, !ep.hfpFilters.empty()) &&
                !JobCancelled()) {
                static_cast<void>(StartKsReconnect(ep.hfpFilters));
            }
        }

        // Recover missing A2DP (110B) / AVRCP (110E) / HFP (111E) services if
        // no A2DP filter/endpoint existed (even when an HFP filter was present).
        if (!ShouldRunPostConnectServiceFallback(
                !ep.Empty(), hasA2dpEndpointOrFilter, activeA2dp != nullptr)) {
            return;
        }
        std::vector<ServiceStep> steps;
        cachedRadios.ForEach([&](HANDLE radio) {
            BLUETOOTH_DEVICE_INFO info{};
            if (!LoadDeviceInfo(radio, address, info) || !UsesAudio(radio, info)) {
                return false;
            }
            const std::vector<GUID> installed = InstalledServices(radio, info);
            if (!installed.empty()) {
                const auto has = [&](unsigned short id) {
                    const GUID wanted = ServiceUuid(id);
                    return std::any_of(installed.begin(), installed.end(),
                        [&](const GUID& service) { return IsEqualGUID(service, wanted) != FALSE; });
                };
                if (!has(0x110B)) {
                    steps.push_back(ServiceStep{0x110B, BLUETOOTH_SERVICE_ENABLE});
                }
                if (!has(0x110E)) {
                    steps.push_back(ServiceStep{0x110E, BLUETOOTH_SERVICE_ENABLE});
                }
                if (!has(0x111E) && handsFree.load()) {
                    steps.push_back(ServiceStep{0x111E, BLUETOOTH_SERVICE_ENABLE});
                }
            }
            return true;
        });
        if (!steps.empty() && !JobCancelled()) {
            StartServiceTask(address, "Bluetooth::PostConnectEnable", std::move(steps));
        }
    }

    void RememberError(const std::wstring& id, const wchar_t* text, bool sectionHint) {
        errorId = id;
        errorText = text == nullptr ? L"" : text;
        if (sectionHint) {
            hint = errorText;
        }
    }

    static const char* JobName(JobKind kind) noexcept {
        switch (kind) {
        case JobKind::Refresh:
            return "Bluetooth::Job Refresh";
        case JobKind::SetRadio:
            return "Bluetooth::Job SetRadio";
        case JobKind::Connect:
            return "Bluetooth::Job Connect";
        case JobKind::Disconnect:
            return "Bluetooth::Job Disconnect";
        case JobKind::StartDiscovery:
            return "Bluetooth::Job StartDiscovery";
        case JobKind::StopDiscovery:
            return "Bluetooth::Job StopDiscovery";
        case JobKind::Pair:
            return "Bluetooth::Job Pair";
        case JobKind::PostConnect:
            return "Bluetooth::Job PostConnect";
        case JobKind::HfpPolicy:
            return "Bluetooth::Job HfpPolicy";
        case JobKind::Quit:
            return "Bluetooth::Job Quit";
        }
        return "Bluetooth::Job ?";
    }

    // Simulated mutating job (HOVERDOCK_BT_DRYRUN=1). Same busy/publish
    // sequence as the real path so the UI is exercised end-to-end; no WinRT
    // Radio / pairing / IOCTL calls are made.
    void HandleDryRun(const Job& job) {
        ProfileScope::Mark((std::string("Bluetooth::DryRun ") + JobName(job.kind)).c_str());
        switch (job.kind) {
        case JobKind::SetRadio:
            dryRadioSet = true;
            dryRadioOn = job.enableRadio;
            radioOn = radioPresent && job.enableRadio;
            if (!job.enableRadio) {
                StopWatcher();
                discovering = false;
                discovered.clear();
                enumerationCompleted = false;
                hint.clear();
            }
            Sleep(400);
            break;
        case JobKind::Connect:
        case JobKind::Disconnect: {
            const bool connect = job.kind == JobKind::Connect;
            busyId = job.id;
            busyText = connect ? L"Connecting..." : L"Disconnecting...";
            errorId.clear();
            Publish();
            Sleep(900);
            dryConnected[job.id] = connect;
            busyId.clear();
            busyText.clear();
            break;
        }
        case JobKind::Pair: {
            // Copy up front: watcher callbacks may reshuffle `discovered`.
            const RadioDevice* found = FindMutable(job.id);
            const bool known = found != nullptr;
            RadioDevice simulated = known ? *found : RadioDevice{};
            busyId = job.id;
            busyText = L"Pairing...";
            hint = L"Confirm the pairing prompt";
            Publish();
            Sleep(1200);
            if (known) {
                simulated.canPair = false;
                busyText = L"Connecting...";
                Publish();
                Sleep(700);
                simulated.connected = true;
                dryConnected[simulated.id] = true;
                dryPaired.push_back(simulated);
                RemoveId(job.id);
            }
            busyId.clear();
            busyText.clear();
            hint.clear();
            pairing.store(false);
            break;
        }
        default:
            break;
        }
        ready = true;
        Publish();
    }

    void Handle(const Job& job) {
        // Call-path audit (HOVERDOCK_PROFILE): every job logs the worker tid
        // so it can be compared with the UI thread tid marked on click.
        ProfileScope::Mark(BluetoothService::ThreadTag(JobName(job.kind)).c_str());
        ProfileScope jobScope(JobName(job.kind));
        if (dryRun && (job.kind == JobKind::SetRadio || job.kind == JobKind::Connect ||
                          job.kind == JobKind::Disconnect || job.kind == JobKind::Pair)) {
            HandleDryRun(job);
            return;
        }
        switch (job.kind) {
        case JobKind::Refresh: {
            ProfileScope profileScope("Bluetooth::HandleRefresh");
            RefreshRadio();
            if (!JobCancelled() && !discovering && !pairing.load()) {
                constexpr ULONGLONG kPairedCacheMs = 12000;
                const ULONGLONG now = GetTickCount64();
                const bool cacheFresh = lastPairedRefreshMs != 0 &&
                    (now - lastPairedRefreshMs) < kPairedCacheMs && !paired.empty();
                if (job.forcePaired || !cacheFresh) {
                    RefreshPaired();
                }
            }
            if (JobCancelled()) {
                refreshSuspect = false;
                break;
            }
            // P4: bounded retry when this refresh kept last-good state.
            if (refreshSuspect && refreshRetries < kMaxRefreshRetries) {
                ++refreshRetries;
                retryDueMs = GetTickCount64() + kRefreshRetryMs;
                ProfileScope::Mark("Bluetooth::Refresh retry scheduled");
            } else if (!refreshSuspect) {
                refreshRetries = 0;
                retryDueMs = 0;
            } else {
                ProfileScope::Mark("Bluetooth::Refresh retries exhausted");
                retryDueMs = 0;
            }
            refreshSuspect = false;
            ready = true;
            Publish();
            break;
        }
        case JobKind::SetRadio:
            if (!job.enableRadio) {
                StopWatcher();
                discovering = false;
                discovered.clear();
                enumerationCompleted = false;
            }
            SetRadioState(job.enableRadio);
            if (radioOn && !discovering) {
                RefreshPaired();
            }
            if (!radioOn) {
                hint.clear();
            }
            ready = true;
            Publish();
            break;
        case JobKind::Connect:
        case JobKind::Disconnect: {
            RadioDevice* device = FindMutable(job.id);
            if (device == nullptr) {
                RememberError(job.id, L"Device is no longer available", false);
                Publish();
                break;
            }
            const RadioDevice copy = *device;
            const bool connect = job.kind == JobKind::Connect;
            busyId = job.id;
            busyText = connect ? L"Connecting..." : L"Disconnecting...";
            errorId.clear();
            Publish();
            uint64_t address = copy.address;
            if (address == 0) {
                address = AddressFromTaggedId(copy.id);
            }
            if (address == 0) {
                address = ParseBluetoothAddress(copy.id);
            }
            bool audio = false;
            const LinkWait outcome =
                connect ? ConnectDevice(copy, audio) : DisconnectDevice(address, audio);
            const bool ok = outcome == LinkWait::Reached;
            const bool cancelled = outcome == LinkWait::Cancelled;
            if (connect && ok) {
                ProfileScope::Mark("Bluetooth::Connect marked connected at link-up");
            }
            busyId.clear();
            busyText.clear();
            if (RadioDevice* current = FindMutable(job.id); current != nullptr) {
                if (ok) {
                    current->connected = connect;
                    errorId.clear();
                    errorText.clear();
                    if (hint == L"Couldn't connect" || hint == L"Couldn't disconnect") {
                        hint.clear();
                    }
                } else if (cancelled) {
                    // Superseded by a newer opposite request: no error row;
                    // reflect the real link, the queued job decides the rest.
                    ProfileScope::Mark("Bluetooth::Job superseded");
                    if (address != 0) {
                        current->connected = cachedRadios.Connected(address);
                    }
                } else {
                    RememberError(job.id, connect ? L"Couldn't connect" : L"Couldn't disconnect", false);
                }
            } else if (!ok && !cancelled) {
                RememberError(job.id, connect ? L"Couldn't connect" : L"Couldn't disconnect", false);
            }
            Publish();
            if (!connect && ok && running.load()) {
                ReapTaskAfterDisconnect(address);
                GuardAfterDisconnect(address, audio);
                if (address != 0 && cachedRadios.Connected(address)) {
                    if (RadioDevice* current = FindMutable(job.id); current != nullptr) {
                        current->connected = true;
                    }
                    Publish();
                }
            }
            // Activate stereo audio + default endpoint routing immediately;
            // reconcile classic links cheaply via cached radio handles instead
            // of hammering WinRT FindAllAsync right during AVDTP startup.
            if (ok && running.load()) {
                if (connect && audio) {
                    Job post{JobKind::PostConnect, false, job.id};
                    Enqueue(std::move(post));
                }
                if (ShouldForceWinRtRefreshAfter(job.kind)) {
                    Job refresh{JobKind::Refresh, false, {}};
                    refresh.forcePaired = true;
                    Enqueue(std::move(refresh));
                } else {
                    ReconcileClassicLinks(paired);
                    Publish();
                }
            }
            break;
        }
        case JobKind::PostConnect:
            PostConnect(job);
            break;
        case JobKind::HfpPolicy:
            ApplyHfpPolicy(job.enableRadio);
            break;
        case JobKind::StartDiscovery:
            if (!radioOn) {
                RefreshRadio();
            }
            if (!radioOn) {
                hint = L"Turn Bluetooth on first";
                Publish();
                break;
            }
            discovered.clear();
            enumerationCompleted = false;
            discovering = true;
            hint = L"Searching...";
            errorId.clear();
            errorText.clear();
            if (!StartWatcher()) {
                discovering = false;
                hint = L"Couldn't search for devices";
            }
            if (dryRun && discovering) {
                // Dry-run harness: one simulated nearby device so the pair +
                // connect UI path can be exercised without real hardware.
                RadioDevice fake;
                fake.id = L"dryrun#BluetoothTestSpeaker";
                fake.name = L"HoverDock Dry-Run Speaker With A Very Long Device Name";
                fake.canPair = true;
                fake.signal = -40;
                Upsert(discovered, std::move(fake));
            }
            Publish();
            break;
        case JobKind::StopDiscovery:
            StopWatcher();
            discovering = false;
            discovered.clear();
            enumerationCompleted = false;
            if (hint == L"Searching..." || hint == L"Put the device in pairing mode" ||
                hint == L"More devices are in range") {
                hint.clear();
            }
            Publish();
            {
                // Pick up anything paired meanwhile, as an ordinary queued job.
                Job refresh{JobKind::Refresh, false, {}};
                refresh.forcePaired = true;
                Enqueue(std::move(refresh));
            }
            break;
        case JobKind::Pair: {
            pairing.store(true);
            busyId = job.id;
            busyText = L"Pairing...";
            hint = L"Confirm the pairing prompt";
            Publish();
            const wchar_t* failure = L"Couldn't pair";
            bool pairedOk = false;
            auto statics = DeviceStatics();
            auto properties = PropertyList(false);
            if (statics != nullptr && properties != nullptr) {
                Microsoft::WRL::Wrappers::HStringReference id(job.id.c_str());
                ComPtr<DeviceAsync> created;
                if (SUCCEEDED(statics->CreateFromIdAsyncWithKindAndAdditionalProperties(id.Get(),
                        properties.Get(),
                        ABI::Windows::Devices::Enumeration::DeviceInformationKind_AssociationEndpoint,
                        &created))) {
                    ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation> info;
                    if (SUCCEEDED(WaitResult(created.Get(), info.GetAddressOf(), kOpTimeoutMs)) &&
                        info != nullptr) {
                        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformation2> info2;
                        ComPtr<ABI::Windows::Devices::Enumeration::IDeviceInformationPairing> pairingInfo;
                        if (SUCCEEDED(info.As(&info2)) && info2 != nullptr &&
                            SUCCEEDED(info2->get_Pairing(&pairingInfo)) && pairingInfo != nullptr) {
                            ComPtr<PairAsync> operation;
                            if (SUCCEEDED(pairingInfo->PairAsync(&operation))) {
                                ComPtr<ABI::Windows::Devices::Enumeration::IDevicePairingResult> result;
                                if (SUCCEEDED(WaitResult(operation.Get(), result.GetAddressOf(), kPairTimeoutMs)) &&
                                    result != nullptr) {
                                    ABI::Windows::Devices::Enumeration::DevicePairingResultStatus status =
                                        ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_Failed;
                                    result->get_Status(&status);
                                    if (status ==
                                            ABI::Windows::Devices::Enumeration::DevicePairingResultStatus_Paired ||
                                        status == ABI::Windows::Devices::Enumeration::
                                            DevicePairingResultStatus_AlreadyPaired) {
                                        pairedOk = true;
                                    } else {
                                        failure = PairFailureText(status);
                                    }
                                }
                            }
                        }
                    }
                }
            }
            if (pairedOk) {
                errorId.clear();
                errorText.clear();
                hint.clear();
                uint64_t address = 0;
                if (const RadioDevice* found = FindMutable(job.id); found != nullptr) {
                    address = found->address;
                }
                if (address == 0) {
                    address = AddressFromTaggedId(job.id);
                }
                RemoveId(job.id);
                RefreshPaired();
                // Pair + connect: many headsets link on their own after
                // pairing; if not, connect once (still on this worker).
                RadioDevice* added = nullptr;
                for (RadioDevice& device : paired) {
                    if (device.id == job.id || (address != 0 && device.address == address)) {
                        added = &device;
                        break;
                    }
                }
                if (added != nullptr && !added->connected && running.load()) {
                    const RadioDevice copy = *added;
                    busyId = copy.id;
                    busyText = L"Connecting...";
                    Publish();
                    bool pairAudio = false;
                    const bool linked = ConnectDevice(copy, pairAudio) == LinkWait::Reached;
                    if (linked && pairAudio && running.load()) {
                        Enqueue(Job{JobKind::PostConnect, false, copy.id});
                    }
                    if (RadioDevice* current = FindMutable(copy.id); current != nullptr) {
                        if (linked) {
                            current->connected = true;
                        } else {
                            RememberError(copy.id, L"Paired \u00B7 couldn't connect", false);
                        }
                    }
                } else if (added != nullptr && added->connected && running.load()) {
                    Enqueue(Job{JobKind::PostConnect, false, added->id});
                }
            }
            busyId.clear();
            busyText.clear();
            pairing.store(false);
            if (!pairedOk && running.load()) {
                RememberError(job.id, failure, true);
            }
            Publish();
            break;
        }
        case JobKind::Quit:
            break;
        }
    }

    void ThreadMain() {
        const HRESULT ro = RoInitialize(RO_INIT_MULTITHREADED);
        winrtReady = SUCCEEDED(ro);
        if (!winrtReady) {
            ready = true;
            hint = L"Bluetooth is unavailable";
            Publish();
        } else if (!dryRun) {
            balanceMonitor.Start(wake);
        }
        while (running.load()) {
            DrainWatchEvents();
            balanceMonitor.Drain();
            // One job at a time so a newer Connect/Disconnect can still
            // supersede queued jobs (P3) and cancel the in-flight one.
            Job job;
            bool have = false;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                if (!queue.empty()) {
                    job = std::move(queue.front());
                    queue.erase(queue.begin());
                    have = true;
                    inflightActive = true;
                    inflightKind = job.kind;
                    inflightId = job.id;
                    if (cancelJob != nullptr && running.load()) {
                        ResetEvent(cancelJob);
                    }
                } else {
                    inflightActive = false;
                    inflightId.clear();
                }
            }
            if (!have) {
                if (balanceMonitor.IsDirty()) {
                    continue;
                }
                DWORD timeout = INFINITE;
                if (retryDueMs != 0) {
                    const ULONGLONG now = GetTickCount64();
                    timeout = now >= retryDueMs ? 0 : static_cast<DWORD>(retryDueMs - now);
                }
                if (WaitForSingleObject(wake, timeout) == WAIT_TIMEOUT && retryDueMs != 0) {
                    retryDueMs = 0;
                    Job retry{JobKind::Refresh, false, {}};
                    retry.forcePaired = true;
                    Enqueue(std::move(retry));
                }
                continue;
            }
            if (job.kind == JobKind::Quit || !running.load()) {
                StopWatcher();
                balanceMonitor.Stop();
                cachedRadios.Clear();
                discovering = false;
                if (ro != RPC_E_CHANGED_MODE && SUCCEEDED(ro)) {
                    RoUninitialize();
                }
                return;
            }
            if (winrtReady) {
                Handle(job);
            }
        }
        StopWatcher();
        balanceMonitor.Stop();
        cachedRadios.Clear();
        if (SUCCEEDED(ro)) {
            RoUninitialize();
        }
    }

    bool Stop() noexcept {
        running.store(false);
        pairing.store(false);
        if (cancelJob != nullptr) {
            SetEvent(cancelJob);
        }
        CancelOutstanding();
        if (wake != nullptr) {
            Job quit;
            quit.kind = JobKind::Quit;
            {
                std::lock_guard<std::mutex> lock(queueMutex);
                queue.push_back(std::move(quit));
            }
            SetEvent(wake);
        }
        if (thread != nullptr) {
            if (WaitForSingleObject(thread, 8000) != WAIT_OBJECT_0) {
                return false;
            }
            CloseHandle(thread);
            thread = nullptr;
            // Worker has exited: helper threads only touch their own task.
            // Ask any in-flight toggle to stop between steps, then join
            // finished ones. A thread still inside SetServiceState is
            // detached (its task lives via the thread's own shared_ptr);
            // its HANDLE is left open so CloseHandle is not raced.
            if (lastTask != nullptr) {
                lastTask->cancel.store(true);
            }
            if (lastKsTask != nullptr) {
                lastKsTask->cancel.store(true, std::memory_order_release);
            }
            cachedRadios.Clear();
            for (HANDLE helper : taskThreads) {
                if (WaitForSingleObject(helper, 50) == WAIT_OBJECT_0) {
                    CloseHandle(helper);
                }
            }
            taskThreads.clear();
            lastTask.reset();
            toggleTask.reset();
            lastKsTask.reset();
            if (wake != nullptr) {
                CloseHandle(wake);
                wake = nullptr;
            }
            if (cancelJob != nullptr) {
                CloseHandle(cancelJob);
                cancelJob = nullptr;
            }
        } else {
            if (wake != nullptr) {
                CloseHandle(wake);
                wake = nullptr;
            }
            if (cancelJob != nullptr) {
                CloseHandle(cancelJob);
                cancelJob = nullptr;
            }
        }
        {
            std::lock_guard<std::mutex> lock(stateMutex);
            notifyWindow = nullptr;
            notifyMessage = 0;
        }
        return true;
    }
};

BluetoothService::BluetoothService() : m_impl(std::make_unique<Impl>()) {}

BluetoothService::~BluetoothService() {
    Stop();
}

void BluetoothService::Start(HWND notifyWindow, UINT notifyMessage) {
    Stop();
    m_impl = std::make_unique<Impl>();
    m_impl->notifyWindow = notifyWindow;
    m_impl->notifyMessage = notifyMessage;
    m_impl->wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (m_impl->wake == nullptr) {
        return;
    }
    m_impl->cancelJob = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_impl->running.store(true);
    m_impl->thread = CreateThread(nullptr, 0,
        [](LPVOID param) -> DWORD {
            static_cast<Impl*>(param)->ThreadMain();
            return 0;
        },
        m_impl.get(), 0, nullptr);
    if (m_impl->thread == nullptr) {
        m_impl->running.store(false);
        CloseHandle(m_impl->wake);
        m_impl->wake = nullptr;
        if (m_impl->cancelJob != nullptr) {
            CloseHandle(m_impl->cancelJob);
            m_impl->cancelJob = nullptr;
        }
        return;
    }
    m_impl->Enqueue(Job{JobKind::Refresh, false, {}});
}

void BluetoothService::Stop() noexcept {
    if (m_impl != nullptr && !m_impl->Stop()) {
        // The worker is still inside a pairing prompt. Keep the state alive
        // until process exit instead of freeing it under that thread.
        m_impl.release();
    }
}

void BluetoothService::RequestRefresh(bool forcePaired) {
    if (m_impl != nullptr) {
        Job job{JobKind::Refresh, false, {}};
        job.forcePaired = forcePaired;
        m_impl->Enqueue(std::move(job));
    }
}

void BluetoothService::SetRadioEnabled(bool enabled) {
    if (m_impl != nullptr) {
        m_impl->Enqueue(Job{JobKind::SetRadio, enabled, {}});
    }
}

void BluetoothService::Connect(const std::wstring& id) {
    if (m_impl != nullptr && !id.empty()) {
        m_impl->Enqueue(Job{JobKind::Connect, false, id});
    }
}

void BluetoothService::Disconnect(const std::wstring& id) {
    if (m_impl != nullptr && !id.empty()) {
        m_impl->Enqueue(Job{JobKind::Disconnect, false, id});
    }
}

void BluetoothService::SetHandsFree(bool enabled, bool userChange) {
    if (m_impl == nullptr) {
        return;
    }
    m_impl->handsFree.store(enabled);
    if (userChange) {
        // Only queues work; the 111E change runs off the UI thread.
        m_impl->Enqueue(Job{JobKind::HfpPolicy, enabled, {}});
    }
}

void BluetoothService::StartDiscovery() {
    if (m_impl != nullptr) {
        m_impl->Enqueue(Job{JobKind::StartDiscovery, false, {}});
    }
}

void BluetoothService::StopDiscovery() {
    if (m_impl != nullptr) {
        m_impl->Enqueue(Job{JobKind::StopDiscovery, false, {}});
    }
}

void BluetoothService::Pair(const std::wstring& id) {
    if (m_impl == nullptr || id.empty()) {
        return;
    }
    m_impl->pairing.store(true);
    if (!m_impl->Enqueue(Job{JobKind::Pair, false, id})) {
        m_impl->pairing.store(false);
    }
}

BluetoothSnapshot BluetoothService::GetSnapshot() const {
    if (m_impl == nullptr) {
        return {};
    }
    return m_impl->CopySnapshot();
}

bool BluetoothService::DryRun() noexcept {
    static const bool enabled = []() {
        wchar_t value[8]{};
        return GetEnvironmentVariableW(L"HOVERDOCK_BT_DRYRUN", value, static_cast<DWORD>(std::size(value))) != 0 &&
            value[0] != L'0';
    }();
    return enabled;
}

std::string BluetoothService::ThreadTag(const char* label) {
    char buffer[160]{};
    std::snprintf(buffer, sizeof(buffer), "%s tid=%lu", label == nullptr ? "" : label,
        static_cast<unsigned long>(GetCurrentThreadId()));
    return buffer;
}

bool BluetoothService::IsPairing() const noexcept {
    return m_impl != nullptr && m_impl->pairing.load();
}

void BluetoothService::AllowNextNotify() noexcept {
    if (m_impl != nullptr) {
        m_impl->AllowNextNotify();
    }
}
