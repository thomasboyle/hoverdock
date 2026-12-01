#include "PeripheralBattery.h"

#include <bluetoothapis.h>
#include <cfgmgr32.h>
#include <setupapi.h>

extern "C" {
#include <hidsdi.h>
}

#pragma warning(push)
#pragma warning(disable : 4100 4265 4458 4996 5204 5220 26495)
#include <winrt/Windows.Devices.Bluetooth.Advertisement.h>
#include <winrt/Windows.Devices.Bluetooth.GenericAttributeProfile.h>
#include <winrt/Windows.Devices.Bluetooth.h>
#include <winrt/Windows.Devices.Enumeration.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Storage.Streams.h>
#pragma warning(pop)

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace peripheral_battery;

constexpr DEVPROPKEY kDevKeyDeviceDesc = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 2};
constexpr DEVPROPKEY kDevKeyHardwareIds = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 3};
constexpr DEVPROPKEY kDevKeyFriendlyName = {{0xA45C254E, 0xDF1C, 0x4EFD, {0x80, 0x20, 0x67, 0xD1, 0x46, 0xA8, 0x50, 0xE0}}, 14};
constexpr DEVPROPKEY kDevKeyContainerId = {{0x8C7ED206, 0x3F8A, 0x4827, {0xB3, 0xAB, 0xAE, 0x9E, 0x1F, 0xAE, 0xFC, 0x6C}}, 2};
constexpr DEVPROPKEY kDevKeyBtBattery = {{0x104EA319, 0x6EE2, 0x4701, {0xBD, 0x47, 0x8D, 0xDB, 0xF4, 0x25, 0xBB, 0xE5}}, 2};
constexpr DEVPROPKEY kDevKeyBtAddress = {{0x2BD67D8B, 0x8BEB, 0x48D5, {0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A}}, 1};
constexpr DEVPROPKEY kDevKeyBtClassOfDevice = {{0x2BD67D8B, 0x8BEB, 0x48D5, {0x87, 0xE0, 0x6C, 0xDA, 0x34, 0x28, 0x04, 0x0A}}, 10};
constexpr DEVPROPKEY kDevKeyAepIsConnected = {{0x83DA6326, 0x97A6, 0x4088, {0x94, 0x53, 0xA1, 0x92, 0x3F, 0x57, 0x3B, 0x29}}, 15};

constexpr ULONGLONG kBlePodExpiryMs = 60000ULL;
constexpr ULONGLONG kBleCaseExpiryMs = 1800000ULL;  // Retain last seen case % for 30 min
constexpr ULONGLONG kNegativeGattBasExpiryMs = 60000ULL;
constexpr ULONGLONG kHidppCacheExpiryMs = 30000ULL;
constexpr uint8_t kHidppSwId = 0x0BU;

struct XInputStateStub { DWORD dwPacketNumber; BYTE gamepad[12]; };
struct XInputBatteryInfoStub { BYTE BatteryType; BYTE BatteryLevel; };
using XInputGetStateFn = DWORD(WINAPI*)(DWORD, XInputStateStub*);
using XInputGetBatteryInfoFn = DWORD(WINAPI*)(DWORD, BYTE, XInputBatteryInfoStub*);

std::wstring WideFromHstring(const winrt::hstring& v) { return std::wstring(v.begin(), v.end()); }

template <typename Async>
auto AwaitBounded(const Async& op, uint32_t timeoutMs) -> decltype(op.GetResults()) {
    using Result = decltype(op.GetResults());
    try {
        if (op && op.wait_for(std::chrono::milliseconds(timeoutMs)) ==
                winrt::Windows::Foundation::AsyncStatus::Completed) {
            return op.GetResults();
        }
        if (op) op.Cancel();
    } catch (...) {
    }
    if constexpr (std::is_same_v<Result, bool>) return false;
    else return Result{nullptr};
}

uint64_t ParseBtAddressHex(std::wstring_view text) noexcept {
    uint64_t val = 0;
    size_t digits = 0;
    for (const wchar_t ch : text) {
        const int nib = HexNibble(ch);
        if (nib < 0) continue;
        val = (val << 4U) | static_cast<uint64_t>(nib);
        if (++digits == 12U) return val;
    }
    return 0ULL;
}

uint64_t ParseBtAddressFromWinRtId(std::wstring_view id) noexcept {
    const size_t dash = id.rfind(L'-');
    return (dash != std::wstring_view::npos && dash + 12U <= id.size())
        ? ParseBtAddressHex(id.substr(dash + 1U)) : 0ULL;
}

std::wstring FormatGuidKey(const GUID& g) {
    wchar_t buf[64]{};
    swprintf_s(buf, L"%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
        g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
        g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
    return buf;
}

std::wstring FormatBtAddrKey(uint64_t addr) {
    wchar_t buf[32]{};
    swprintf_s(buf, L"bt:%012llX", static_cast<unsigned long long>(addr));
    return buf;
}

std::wstring CleanPeripheralName(std::wstring name) {
    static constexpr std::wstring_view kSuffixes[] = {
        L" hands-free ag audio", L" hands-free hf audio", L" hands-free audio",
        L" hands-free ag", L" hands-free", L" avrcp transport", L" stereo",
        L" battery service", L" hid device", L" le",
    };
    for (const std::wstring_view s : kSuffixes) {
        if (name.size() > s.size() && EndsWithAsciiI(name, s)) {
            name.resize(name.size() - s.size());
            while (!name.empty() && (name.back() == L' ' || name.back() == L'-' || name.back() == L'_')) {
                name.pop_back();
            }
        }
    }
    return name;
}

bool IsGenericProfileName(std::wstring_view name) noexcept {
    if (name.empty() || StartsWithAsciiI(name, L"service") || StartsWithAsciiI(name, L"generic ")) {
        return true;
    }
    static constexpr std::wstring_view kGeneric[] = {
        L"bluetooth device", L"bluetooth low energy gatt compliant hid device",
        L"hid-compliant mouse", L"hid-compliant keyboard",
        L"hid-compliant vendor-defined device", L"hid-compliant consumer control device",
        L"hid-compliant system controller", L"hid-compliant game controller",
        L"microsoft bluetooth hands-free profile audio device",
        L"microsoft bluetooth a2dp source", L"microsoft bluetooth avrcp transport driver",
    };
    for (const std::wstring_view g : kGeneric) {
        if (EqualsAsciiI(name, g)) return true;
    }
    return false;
}

bool ReadDevPropString(HDEVINFO devInfo, SP_DEVINFO_DATA& devData,
    const DEVPROPKEY& key, std::wstring& out) {
    out.clear();
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    DWORD needed = 0;
    wchar_t stackBuf[512];
    const BOOL ok = SetupDiGetDevicePropertyW(devInfo, &devData, &key, &type,
        reinterpret_cast<PBYTE>(stackBuf), static_cast<DWORD>(sizeof(stackBuf) - sizeof(wchar_t)),
        &needed, 0);
    const wchar_t* raw = nullptr;
    size_t totalChars = 0;
    std::vector<wchar_t> heapBuf;
    if (ok != FALSE && (type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST)) {
        totalChars = needed / sizeof(wchar_t);
        stackBuf[std::min(totalChars, std::size(stackBuf) - 1U)] = L'\0';
        raw = stackBuf;
    } else if (ok == FALSE && GetLastError() == ERROR_INSUFFICIENT_BUFFER &&
               needed >= sizeof(wchar_t) && (type == DEVPROP_TYPE_STRING || type == DEVPROP_TYPE_STRING_LIST)) {
        heapBuf.resize(needed / sizeof(wchar_t) + 1U, L'\0');
        if (SetupDiGetDevicePropertyW(devInfo, &devData, &key, &type,
                reinterpret_cast<PBYTE>(heapBuf.data()), needed, nullptr, 0) == FALSE) {
            return false;
        }
        totalChars = needed / sizeof(wchar_t);
        raw = heapBuf.data();
    } else {
        return false;
    }
    if (type == DEVPROP_TYPE_STRING_LIST) {
        for (size_t pos = 0; pos < totalChars && raw[pos] != L'\0';) {
            if (!out.empty()) out.push_back(L'\n');
            const size_t len = wcslen(raw + pos);
            out.append(raw + pos, len);
            pos += len + 1U;
        }
    } else {
        out.assign(raw);
    }
    return !out.empty();
}

template <typename T>
bool ReadDevPropPod(HDEVINFO devInfo, SP_DEVINFO_DATA& devData,
    const DEVPROPKEY& key, DEVPROPTYPE wantType, T& out, DEVPROPTYPE altType = DEVPROP_TYPE_EMPTY) noexcept {
    DEVPROPTYPE type = DEVPROP_TYPE_EMPTY;
    T val{};
    if (SetupDiGetDevicePropertyW(devInfo, &devData, &key, &type,
            reinterpret_cast<PBYTE>(&val), sizeof(val), nullptr, 0) == FALSE) {
        return false;
    }
    if (type != wantType && (altType == DEVPROP_TYPE_EMPTY || type != altType)) {
        return false;
    }
    out = val;
    return true;
}

struct ClassicBtConnected {
    uint64_t address = 0;
    std::wstring name;
    uint32_t classOfDevice = 0;
};

bool QueryClassicConnectedBluetooth(std::vector<ClassicBtConnected>& out, bool& radioPresent) {
    out.clear();
    radioPresent = false;
    BLUETOOTH_FIND_RADIO_PARAMS radioParams{};
    radioParams.dwSize = sizeof(radioParams);
    HANDLE radio = nullptr;
    HBLUETOOTH_RADIO_FIND radioFind = BluetoothFindFirstRadio(&radioParams, &radio);
    if (radioFind == nullptr) return false;
    radioPresent = true;
    bool radioActive = false;
    do {
        if (radio != nullptr) {
            BLUETOOTH_RADIO_INFO radioInfo{};
            radioInfo.dwSize = sizeof(radioInfo);
            if (BluetoothGetRadioInfo(radio, &radioInfo) == ERROR_SUCCESS) radioActive = true;
            CloseHandle(radio);
            radio = nullptr;
        }
    } while (BluetoothFindNextRadio(radioFind, &radio) != FALSE);
    BluetoothFindRadioClose(radioFind);

    BLUETOOTH_DEVICE_SEARCH_PARAMS search{};
    search.dwSize = sizeof(search);
    search.fReturnAuthenticated = TRUE;
    search.fReturnRemembered = TRUE;
    search.fReturnConnected = TRUE;
    BLUETOOTH_DEVICE_INFO info{};
    info.dwSize = sizeof(info);
    HBLUETOOTH_DEVICE_FIND find = BluetoothFindFirstDevice(&search, &info);
    if (find != nullptr) {
        do {
            if (info.fConnected != FALSE) {
                out.push_back({info.Address.ullLong, info.szName, info.ulClassofDevice});
            }
            info.dwSize = sizeof(info);
        } while (BluetoothFindNextDevice(find, &info) != FALSE);
        BluetoothFindDeviceClose(find);
    }
    return radioActive;
}

// Enumerate Windows PnP Bluetooth & Hands-Free AG devices grouped by ContainerId.
// BTHHFENUM is essential: Windows stores DEVPKEY_Bluetooth_Battery for HFP
// headsets and AirPods on the BTHHFENUM\BthHfAud child node sharing ContainerId.
std::vector<PeripheralBatteryDevice> CollectBluetoothPnpDevices(
    const std::vector<ClassicBtConnected>& classicConnected) {
    struct Bucket {
        GUID guid{};
        std::wstring bestName;
        uint64_t btAddress = 0;
        uint16_t vendorId = 0, productId = 0;
        uint32_t cod = 0;
        int battery = -1;
        bool started = false, hasExplicitConn = false, explicitConn = false;
    };
    std::vector<Bucket> buckets;
    buckets.reserve(16U);
    auto getBucket = [&](const GUID& g) -> Bucket& {
        for (Bucket& b : buckets) {
            if (std::memcmp(&b.guid, &g, sizeof(GUID)) == 0) return b;
        }
        buckets.push_back(Bucket{g});
        return buckets.back();
    };

    std::wstring scratch;
    scratch.reserve(256U);
    for (const wchar_t* enumerator : {L"BTHENUM", L"BTHHFENUM", L"BTHLE", L"BTHLEDEVICE"}) {
        HDEVINFO devInfo = SetupDiGetClassDevsW(nullptr, enumerator, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (devInfo == INVALID_HANDLE_VALUE) continue;
        SP_DEVINFO_DATA devData{};
        devData.cbSize = sizeof(devData);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(devInfo, idx, &devData) != FALSE; ++idx) {
            GUID container{};
            if (!ReadDevPropPod(devInfo, devData, kDevKeyContainerId, DEVPROP_TYPE_GUID, container)) continue;
            Bucket& b = getBucket(container);

            ULONG status = 0, problem = 0;
            if (CM_Get_DevNode_Status(&status, &problem, devData.DevInst, 0) == CR_SUCCESS &&
                (status & DN_STARTED) != 0U && problem == 0U) {
                b.started = true;
            }
            DEVPROP_BOOLEAN isConn = DEVPROP_FALSE;
            if (ReadDevPropPod(devInfo, devData, kDevKeyAepIsConnected, DEVPROP_TYPE_BOOLEAN, isConn)) {
                b.hasExplicitConn = true;
                b.explicitConn = b.explicitConn || (isConn != DEVPROP_FALSE);
            }
            if (b.btAddress == 0ULL && ReadDevPropString(devInfo, devData, kDevKeyBtAddress, scratch)) {
                b.btAddress = ParseBtAddressHex(scratch);
            }
            if (b.cod == 0U) {
                static_cast<void>(ReadDevPropPod(devInfo, devData, kDevKeyBtClassOfDevice,
                    DEVPROP_TYPE_UINT32, b.cod, DEVPROP_TYPE_INT32));
            }
            if ((b.vendorId == 0U || b.productId == 0U) &&
                ReadDevPropString(devInfo, devData, kDevKeyHardwareIds, scratch)) {
                uint16_t vid = 0, pid = 0;
                if (ParseVidPidFromHardwareId(scratch, vid, pid)) {
                    b.vendorId = vid;
                    b.productId = pid;
                }
            }
            BYTE batt = 0;
            if (ReadDevPropPod(devInfo, devData, kDevKeyBtBattery, DEVPROP_TYPE_BYTE, batt, DEVPROP_TYPE_SBYTE) &&
                batt <= 100U) {
                b.battery = static_cast<int>(batt);
            }
            if (ReadDevPropString(devInfo, devData, kDevKeyFriendlyName, scratch) ||
                ReadDevPropString(devInfo, devData, kDevKeyDeviceDesc, scratch)) {
                std::wstring friendly = CleanPeripheralName(scratch);
                if (!friendly.empty() && !IsGenericProfileName(friendly) &&
                    (b.bestName.empty() || friendly.size() < b.bestName.size())) {
                    b.bestName = std::move(friendly);
                }
            }
        }
        SetupDiDestroyDeviceInfoList(devInfo);
    }

    std::vector<PeripheralBatteryDevice> devices;
    devices.reserve(buckets.size());
    for (Bucket& b : buckets) {
        const ClassicBtConnected* classic = nullptr;
        if (b.btAddress != 0ULL) {
            for (const ClassicBtConnected& c : classicConnected) {
                if (c.address == b.btAddress) { classic = &c; break; }
            }
        }
        bool connected = false;
        if (classic != nullptr) {
            connected = true;
            if (!classic->name.empty()) b.bestName = classic->name;
            if (b.cod == 0U) b.cod = classic->classOfDevice;
        } else {
            connected = b.hasExplicitConn ? b.explicitConn : (b.started && b.battery >= 0);
        }
        if (!connected) continue;

        const PeripheralKind kind = ClassifyPeripheral(b.vendorId, b.productId, b.cod, b.bestName);
        const bool isAppleAudio = kind == PeripheralKind::AirPods ||
            kind == PeripheralKind::AirPodsMax || kind == PeripheralKind::BeatsEarbuds;
        if (b.battery < 0 && !isAppleAudio) continue;

        PeripheralBatteryDevice dev;
        dev.bluetoothAddress = b.btAddress;
        dev.id = b.btAddress != 0ULL ? FormatBtAddrKey(b.btAddress) : (L"pnp:" + FormatGuidKey(b.guid));
        dev.name = !b.bestName.empty() ? std::move(b.bestName) : L"Bluetooth Device";
        dev.vendorId = b.vendorId;
        dev.productId = b.productId;
        dev.kind = kind;
        dev.connected = true;
        if (b.vendorId == kAppleVendorId) {
            if (const AirPodsModelSpec* spec = LookupAppleAudioModel(b.productId)) {
                dev.hasSplitPods = spec->hasSplitPods;
                if (dev.name == L"Bluetooth Device") dev.name = spec->name;
            }
        } else if (kind == PeripheralKind::AirPods || kind == PeripheralKind::BeatsEarbuds) {
            dev.hasSplitPods = true;
        }
        if (b.battery >= 0) {
            dev.batteryPercent = b.battery;
            dev.source = BatterySource::BluetoothPnp;
        }
        devices.push_back(std::move(dev));
    }

    // Ensure connected Classic AirPods are always present so BLE beacons enrich
    // them with the user's real paired name and "Connected" status.
    for (const ClassicBtConnected& c : classicConnected) {
        const PeripheralKind kind = ClassifyPeripheral(0U, 0U, c.classOfDevice, c.name);
        if (kind != PeripheralKind::AirPods && kind != PeripheralKind::AirPodsMax &&
            kind != PeripheralKind::BeatsEarbuds) {
            continue;
        }
        const bool exists = std::any_of(devices.begin(), devices.end(),
            [&](const PeripheralBatteryDevice& d) { return d.bluetoothAddress == c.address; });
        if (!exists) {
            PeripheralBatteryDevice dev;
            dev.bluetoothAddress = c.address;
            dev.id = FormatBtAddrKey(c.address);
            dev.name = c.name.empty() ? L"AirPods" : c.name;
            dev.kind = kind;
            dev.hasSplitPods = (kind != PeripheralKind::AirPodsMax);
            dev.connected = true;
            devices.push_back(std::move(dev));
        }
    }
    return devices;
}

// ---- Logitech 2.4 GHz Wireless HID++ 2.0 (Unifying / Logi Bolt / Lightspeed) ----
struct HidppDeviceCacheEntry {
    PeripheralBatteryDevice device;
    ULONGLONG seenAt = 0;
};

struct HidppCandidateIf {
    std::wstring groupKey;
    std::wstring path;
    std::wstring productName;
    uint16_t pid = 0;
    USHORT outLen = 0;
    USHORT inLen = 0;
};

enum class HidppSlotState : uint8_t { Unknown = 0, Empty = 1, Active = 2 };

struct HidppSlotMeta {
    HidppSlotState state = HidppSlotState::Unknown;
    uint16_t batteryFeatureId = 0;
    uint8_t batteryFeatureIdx = 0;
    PeripheralKind kind = PeripheralKind::Unknown;
    std::wstring name;
    ULONGLONG lastEmptyProbeAt = 0;
};

struct HidppPollState {
    std::unordered_map<std::wstring, HidppDeviceCacheEntry> devices;
    std::unordered_map<std::wstring, HidppSlotMeta> slots;
    std::vector<HidppCandidateIf> candidates;
    ULONGLONG interfacesDiscoveredAt = 0;
    bool interfacesValid = false;
};

constexpr ULONGLONG kHidppInterfaceRescanMs = 30000ULL;
constexpr ULONGLONG kHidppEmptySlotBackoffMs = 30000ULL;

bool HidWriteOverlapped(HANDLE h, HANDLE ev, const uint8_t* data, DWORD len) noexcept {
    ResetEvent(ev);
    OVERLAPPED ov{};
    ov.hEvent = ev;
    DWORD written = 0;
    if (WriteFile(h, data, len, &written, &ov) != FALSE) return written == len;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ev, 100) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &written, TRUE);
        return false;
    }
    return GetOverlappedResult(h, &ov, &written, FALSE) != FALSE && written == len;
}

bool HidReadOverlapped(HANDLE h, HANDLE ev, uint8_t* buf, DWORD len, DWORD timeoutMs, DWORD& outRead) noexcept {
    outRead = 0;
    ResetEvent(ev);
    OVERLAPPED ov{};
    ov.hEvent = ev;
    if (ReadFile(h, buf, len, &outRead, &ov) != FALSE) return outRead > 0;
    if (GetLastError() != ERROR_IO_PENDING) return false;
    if (WaitForSingleObject(ev, timeoutMs) != WAIT_OBJECT_0) {
        CancelIoEx(h, &ov);
        GetOverlappedResult(h, &ov, &outRead, TRUE);
        return false;
    }
    return GetOverlappedResult(h, &ov, &outRead, FALSE) != FALSE && outRead > 0;
}

// Send one HID++ 2.0 command and wait for the matching reply (skipping unrelated
// input notifications on the shared HID interface).
bool HidppRequest(HANDLE h, HANDLE ev, USHORT outLen, USHORT inLen,
    uint8_t devIdx, uint8_t featIdx, uint8_t funcId,
    const uint8_t* params, size_t paramLen,
    std::array<uint8_t, 64>& resp, const std::atomic<bool>& stopping,
    ULONGLONG timeoutMs = 140ULL) noexcept {
    if (outLen < 7U || outLen > 64U || inLen < 7U || inLen > 64U) return false;
    std::array<uint8_t, 64> req{};
    req[0] = (outLen >= 20U) ? 0x11U : 0x10U;
    req[1] = devIdx;
    req[2] = featIdx;
    req[3] = static_cast<uint8_t>((funcId << 4U) | (kHidppSwId & 0x0FU));
    if (params != nullptr && paramLen > 0U) {
        const size_t maxParams = static_cast<size_t>(outLen) - 4U;
        std::memcpy(req.data() + 4U, params, std::min(paramLen, maxParams));
    }
    if (!HidWriteOverlapped(h, ev, req.data(), outLen)) return false;

    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (!stopping.load(std::memory_order_acquire)) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;
        DWORD got = 0;
        if (!HidReadOverlapped(h, ev, resp.data(), inLen,
                static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 60ULL)), got)) {
            return false;
        }
        if (got < 7U || (resp[0] != 0x10U && resp[0] != 0x11U) || resp[1] != devIdx) continue;
        if (resp[2] == 0xFFU && resp[3] == featIdx && (resp[4] & 0x0FU) == kHidppSwId) return false;
        if (resp[2] == 0x8FU) return false;  // HID++ 1.0 error (device offline / unsupported)
        if (resp[2] == featIdx && (resp[3] & 0x0FU) == kHidppSwId) return true;
    }
    return false;
}

uint8_t HidppFindFeature(HANDLE h, HANDLE ev, USHORT outLen, USHORT inLen,
    uint8_t devIdx, uint16_t featureId, const std::atomic<bool>& stopping,
    ULONGLONG timeoutMs = 120ULL) noexcept {
    const uint8_t params[2] = {
        static_cast<uint8_t>((featureId >> 8U) & 0xFFU),
        static_cast<uint8_t>(featureId & 0xFFU),
    };
    std::array<uint8_t, 64> resp{};
    if (!HidppRequest(h, ev, outLen, inLen, devIdx, 0x00U, 0x00U, params, 2U, resp, stopping, timeoutMs)) {
        return 0U;
    }
    return resp[4];
}

bool ReadHidppBatteryByFeature(HANDLE h, HANDLE ev, USHORT outLen, USHORT inLen,
    uint8_t devIdx, uint16_t featureId, uint8_t featIdx, HidppBatteryReading& reading,
    const std::atomic<bool>& stopping) noexcept {
    std::array<uint8_t, 64> resp{};
    if (featureId == 0x1004U) {
        return HidppRequest(h, ev, outLen, inLen, devIdx, featIdx, 0x01U, nullptr, 0U, resp, stopping) &&
            ParseHidppUnifiedBattery(resp.data() + 4U, 3U, reading);
    }
    if (featureId == 0x1000U) {
        return HidppRequest(h, ev, outLen, inLen, devIdx, featIdx, 0x00U, nullptr, 0U, resp, stopping) &&
            ParseHidppBatteryStatus(resp.data() + 4U, 3U, reading);
    }
    if (featureId == 0x1001U) {
        return HidppRequest(h, ev, outLen, inLen, devIdx, featIdx, 0x00U, nullptr, 0U, resp, stopping) &&
            ParseHidppBatteryVoltage(resp.data() + 4U, 3U, reading);
    }
    return false;
}

void ProbeLogitechSlot(HANDLE h, HANDLE ev, USHORT outLen, USHORT inLen,
    uint16_t usbPid, uint8_t devIdx, const std::wstring& fallbackName,
    HidppPollState& state, bool forceRefresh, const std::atomic<bool>& stopping) {
    wchar_t keyBuf[48]{};
    swprintf_s(keyBuf, L"logi:%04X:%02X", static_cast<unsigned>(usbPid), static_cast<unsigned>(devIdx));
    const std::wstring slotKey(keyBuf);
    HidppSlotMeta& meta = state.slots[slotKey];
    const ULONGLONG now = GetTickCount64();

    // Skip recently confirmed empty receiver slots for 30 s (avoids 6x55 ms = 330 ms
    // of blocking USB timeouts on every 3-5 s steady poll).
    if (!forceRefresh && meta.state == HidppSlotState::Empty &&
        now - meta.lastEmptyProbeAt < kHidppEmptySlotBackoffMs) {
        return;
    }

    HidppBatteryReading reading{};
    bool gotBattery = false;

    // Fast path: known active slot with cached battery feature index + name + kind
    // performs 1 USB HID round-trip instead of 7-14 discovery round-trips.
    if (meta.state == HidppSlotState::Active && meta.batteryFeatureIdx != 0U) {
        gotBattery = ReadHidppBatteryByFeature(h, ev, outLen, inLen, devIdx,
            meta.batteryFeatureId, meta.batteryFeatureIdx, reading, stopping);
        if (gotBattery && reading.percent >= 0) {
            PeripheralBatteryDevice dev;
            dev.id = slotKey;
            dev.name = meta.name;
            dev.vendorId = kLogitechVendorId;
            dev.productId = usbPid;
            dev.kind = meta.kind;
            dev.source = BatterySource::WirelessHid;
            dev.connected = true;
            dev.batteryPercent = reading.percent;
            dev.charging = reading.charging;
            state.devices[slotKey] = {std::move(dev), now};
            return;
        }
        // Cached slot missed (device asleep, swapped, or re-paired): fall through to full probe.
        meta.state = HidppSlotState::Unknown;
        meta.batteryFeatureId = 0;
        meta.batteryFeatureIdx = 0;
    }

    // Fast-ping IRoot.getProtocolVersion (0x0000 fn 1) with a short 55 ms budget
    // so empty or powered-off receiver slots fail immediately without 3x timeouts.
    std::array<uint8_t, 64> resp{};
    const uint8_t pingParams[3] = {0x00U, 0x00U, 0xAAU};
    if (!HidppRequest(h, ev, outLen, inLen, devIdx, 0x00U, 0x01U, pingParams, 3U, resp, stopping, 55ULL)) {
        meta.state = HidppSlotState::Empty;
        meta.lastEmptyProbeAt = now;
        return;
    }

    uint16_t foundFeatureId = 0;
    uint8_t foundFeatureIdx = 0;
    for (const uint16_t featId : {uint16_t{0x1004U}, uint16_t{0x1000U}, uint16_t{0x1001U}}) {
        const uint8_t idx = HidppFindFeature(h, ev, outLen, inLen, devIdx, featId, stopping);
        if (idx != 0U &&
            ReadHidppBatteryByFeature(h, ev, outLen, inLen, devIdx, featId, idx, reading, stopping)) {
            foundFeatureId = featId;
            foundFeatureIdx = idx;
            gotBattery = true;
            break;
        }
    }
    if (!gotBattery || reading.percent < 0) {
        meta.state = HidppSlotState::Empty;
        meta.lastEmptyProbeAt = now;
        return;
    }

    // Resolve friendly device name & type once via 0x0005 (deviceTypeAndName).
    std::wstring name;
    PeripheralKind kind = PeripheralKind::Unknown;
    if (const uint8_t nameIdx = HidppFindFeature(h, ev, outLen, inLen, devIdx, 0x0005U, stopping); nameIdx != 0U) {
        if (HidppRequest(h, ev, outLen, inLen, devIdx, nameIdx, 0x00U, nullptr, 0U, resp, stopping)) {
            const size_t totalLen = std::min<size_t>(resp[4], 48U);
            const size_t chunkCap = (resp[0] == 0x11U) ? 16U : 3U;
            size_t offset = 0;
            while (offset < totalLen && !stopping.load(std::memory_order_acquire)) {
                const uint8_t offByte = static_cast<uint8_t>(offset);
                if (!HidppRequest(h, ev, outLen, inLen, devIdx, nameIdx, 0x01U, &offByte, 1U, resp, stopping)) break;
                const size_t take = std::min(chunkCap, totalLen - offset);
                for (size_t k = 0; k < take; ++k) {
                    const char ch = static_cast<char>(resp[4U + k]);
                    if (ch == '\0') break;
                    name.push_back(static_cast<wchar_t>(static_cast<unsigned char>(ch)));
                }
                offset += take;
            }
        }
        if (HidppRequest(h, ev, outLen, inLen, devIdx, nameIdx, 0x02U, nullptr, 0U, resp, stopping)) {
            kind = HidppDeviceTypeToKind(resp[4]);
        }
    }
    if (name.empty()) {
        name = !fallbackName.empty() ? fallbackName : L"Logitech Wireless Device";
    }
    if (kind == PeripheralKind::Unknown) {
        kind = ClassifyPeripheral(kLogitechVendorId, usbPid, 0U, name);
    }

    meta.state = HidppSlotState::Active;
    meta.batteryFeatureId = foundFeatureId;
    meta.batteryFeatureIdx = foundFeatureIdx;
    meta.kind = kind;
    meta.name = name;

    PeripheralBatteryDevice dev;
    dev.id = slotKey;
    dev.name = std::move(name);
    dev.vendorId = kLogitechVendorId;
    dev.productId = usbPid;
    dev.kind = kind;
    dev.source = BatterySource::WirelessHid;
    dev.connected = true;
    dev.batteryPercent = reading.percent;
    dev.charging = reading.charging;
    state.devices[slotKey] = {std::move(dev), now};
}

void DiscoverLogitechHidppInterfaces(HidppPollState& state, const std::atomic<bool>& stopping) {
    state.candidates.clear();
    GUID hidGuid{};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) {
        state.interfacesDiscoveredAt = GetTickCount64();
        state.interfacesValid = true;
        return;
    }

    auto stripColSuffix = [](std::wstring_view path) -> std::wstring {
        std::wstring key(path);
        for (size_t i = 0; i + 6U <= key.size(); ++i) {
            if (EqualsAsciiI(std::wstring_view(key).substr(i, 4U), L"&col")) {
                key.erase(i, 6U);
                break;
            }
        }
        return key;
    };

    alignas(SP_DEVICE_INTERFACE_DETAIL_DATA_W) uint8_t detailBuf[2048]{};
    SP_DEVICE_INTERFACE_DATA ifData{};
    ifData.cbSize = sizeof(ifData);
    for (DWORD idx = 0; SetupDiEnumDeviceInterfaces(devInfo, nullptr, &hidGuid, idx, &ifData) != FALSE; ++idx) {
        if (stopping.load(std::memory_order_acquire)) break;
        DWORD reqBytes = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, nullptr, 0, &reqBytes, nullptr);
        if (reqBytes < sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W) || reqBytes > sizeof(detailBuf)) continue;
        auto* detail = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(detailBuf);
        detail->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (SetupDiGetDeviceInterfaceDetailW(devInfo, &ifData, detail, reqBytes, nullptr, nullptr) == FALSE) continue;

        const std::wstring_view pathView(detail->DevicePath);
        if (!ContainsAsciiI(pathView, L"vid_046d") && !ContainsAsciiI(pathView, L"vid&02046d")) continue;

        HANDLE h = CreateFileW(detail->DevicePath, GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;

        HIDD_ATTRIBUTES attrs{};
        attrs.Size = sizeof(attrs);
        PHIDP_PREPARSED_DATA ppd = nullptr;
        HIDP_CAPS caps{};
        const bool ok = HidD_GetAttributes(h, &attrs) != FALSE &&
            attrs.VendorID == kLogitechVendorId &&
            HidD_GetPreparsedData(h, &ppd) != FALSE &&
            HidP_GetCaps(ppd, &caps) == HIDP_STATUS_SUCCESS;
        if (ppd != nullptr) HidD_FreePreparsedData(ppd);
        const bool validPage = (caps.UsagePage == 0xFF00U || caps.UsagePage == 0xFF43U);
        const bool isLong = (caps.OutputReportByteLength == 20U && caps.InputReportByteLength == 20U);
        const bool isShort = (caps.OutputReportByteLength == 7U && caps.InputReportByteLength == 7U);
        std::wstring prodName;
        if (ok && validPage && (isLong || isShort)) {
            wchar_t prodBuf[128]{};
            if (HidD_GetProductString(h, prodBuf, static_cast<ULONG>(sizeof(prodBuf))) != FALSE) {
                prodBuf[127] = L'\0';
                prodName = prodBuf;
            }
        }
        CloseHandle(h);
        if (!ok || !validPage || (!isLong && !isShort)) {
            continue;
        }
        std::wstring groupKey = stripColSuffix(pathView);
        bool replaced = false;
        for (HidppCandidateIf& existing : state.candidates) {
            if (EqualsAsciiI(existing.groupKey, groupKey)) {
                if (isLong && existing.outLen != 20U) {
                    existing = {std::move(groupKey), std::wstring(pathView), std::move(prodName),
                        attrs.ProductID, caps.OutputReportByteLength, caps.InputReportByteLength};
                }
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            state.candidates.push_back({std::move(groupKey), std::wstring(pathView), std::move(prodName),
                attrs.ProductID, caps.OutputReportByteLength, caps.InputReportByteLength});
        }
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    state.interfacesDiscoveredAt = GetTickCount64();
    state.interfacesValid = true;
}

void CollectLogitechHidppDevices(std::vector<PeripheralBatteryDevice>& outDevices,
    HidppPollState& state, bool forceRefresh, const std::atomic<bool>& stopping) {
    const ULONGLONG now = GetTickCount64();
    if (forceRefresh || !state.interfacesValid ||
        now - state.interfacesDiscoveredAt >= kHidppInterfaceRescanMs) {
        DiscoverLogitechHidppInterfaces(state, stopping);
    }

    if (!state.candidates.empty()) {
        HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (ev != nullptr) {
            bool anyOpenFailed = false;
            for (const HidppCandidateIf& cand : state.candidates) {
                if (stopping.load(std::memory_order_acquire)) break;
                HANDLE h = CreateFileW(cand.path.c_str(), GENERIC_READ | GENERIC_WRITE,
                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    anyOpenFailed = true;
                    continue;
                }
                // Probe direct device index (0xFF) and paired wireless receiver slots (1..6).
                for (const uint8_t devIdx : {uint8_t{0xFFU}, uint8_t{1U}, uint8_t{2U}, uint8_t{3U},
                                             uint8_t{4U}, uint8_t{5U}, uint8_t{6U}}) {
                    if (stopping.load(std::memory_order_acquire)) break;
                    ProbeLogitechSlot(h, ev, cand.outLen, cand.inLen, cand.pid, devIdx,
                        cand.productName, state, forceRefresh, stopping);
                }
                CloseHandle(h);
            }
            CloseHandle(ev);
            if (anyOpenFailed) {
                state.interfacesValid = false;
            }
        }
    }

    // Emit fresh cached Logitech devices (keeps sleeping mice visible for 30 s).
    const ULONGLONG emitNow = GetTickCount64();
    for (auto it = state.devices.begin(); it != state.devices.end();) {
        if (emitNow - it->second.seenAt > kHidppCacheExpiryMs) {
            it = state.devices.erase(it);
        } else {
            outDevices.push_back(it->second.device);
            ++it;
        }
    }
}

void CollectBleGattFallback(const std::vector<PeripheralBatteryDevice>& knownPnp,
    std::vector<PeripheralBatteryDevice>& outDevices,
    std::unordered_map<uint64_t, ULONGLONG>& negativeBasCache,
    const std::atomic<bool>& stopping) {
    namespace bt = winrt::Windows::Devices::Bluetooth;
    namespace gatt = winrt::Windows::Devices::Bluetooth::GenericAttributeProfile;
    namespace enum_ns = winrt::Windows::Devices::Enumeration;
    namespace streams = winrt::Windows::Storage::Streams;

    auto hasBattery = [&](uint64_t addr) noexcept {
        if (addr == 0ULL) return false;
        for (const auto& d : knownPnp) if (d.bluetoothAddress == addr && d.HasAnyBattery()) return true;
        for (const auto& d : outDevices) if (d.bluetoothAddress == addr && d.HasAnyBattery()) return true;
        return false;
    };

    try {
        const auto selector = bt::BluetoothLEDevice::GetDeviceSelectorFromConnectionStatus(
            bt::BluetoothConnectionStatus::Connected);
        const auto infos = AwaitBounded(enum_ns::DeviceInformation::FindAllAsync(selector), 1500);
        if (!infos) return;
        const ULONGLONG now = GetTickCount64();
        for (const auto& info : infos) {
            if (stopping.load(std::memory_order_acquire)) return;
            if (!info) continue;
            const winrt::hstring infoId = info.Id();
            const uint64_t preAddr = ParseBtAddressFromWinRtId(std::wstring_view(infoId.begin(), infoId.size()));
            if (preAddr != 0ULL) {
                if (hasBattery(preAddr)) continue;
                const auto it = negativeBasCache.find(preAddr);
                if (it != negativeBasCache.end() && now - it->second < kNegativeGattBasExpiryMs) continue;
            }
            const auto leDev = AwaitBounded(bt::BluetoothLEDevice::FromIdAsync(infoId), 1200);
            if (!leDev) continue;
            const uint64_t addr = leDev.BluetoothAddress();
            if (hasBattery(addr)) continue;

            bool gotReading = false;
            const auto svcRes = AwaitBounded(leDev.GetGattServicesForUuidAsync(
                gatt::GattServiceUuids::Battery(), bt::BluetoothCacheMode::Cached), 1200);
            if (svcRes && svcRes.Status() == gatt::GattCommunicationStatus::Success && svcRes.Services()) {
                for (const auto& svc : svcRes.Services()) {
                    const auto chRes = AwaitBounded(svc.GetCharacteristicsForUuidAsync(
                        gatt::GattCharacteristicUuids::BatteryLevel(), bt::BluetoothCacheMode::Cached), 1000);
                    if (!chRes || chRes.Status() != gatt::GattCommunicationStatus::Success ||
                        !chRes.Characteristics() || chRes.Characteristics().Size() == 0U) {
                        continue;
                    }
                    const auto readRes = AwaitBounded(
                        chRes.Characteristics().GetAt(0).ReadValueAsync(bt::BluetoothCacheMode::Uncached), 1000);
                    if (!readRes || readRes.Status() != gatt::GattCommunicationStatus::Success ||
                        !readRes.Value() || readRes.Value().Length() < 1U) {
                        continue;
                    }
                    const uint8_t pct = streams::DataReader::FromBuffer(readRes.Value()).ReadByte();
                    if (pct > 100U) continue;
                    std::wstring name = CleanPeripheralName(WideFromHstring(leDev.Name()));
                    if (name.empty()) name = CleanPeripheralName(WideFromHstring(info.Name()));
                    PeripheralBatteryDevice dev;
                    dev.bluetoothAddress = addr;
                    dev.id = addr != 0ULL ? FormatBtAddrKey(addr) : WideFromHstring(infoId);
                    dev.name = name.empty() ? L"Bluetooth LE Device" : std::move(name);
                    dev.kind = ClassifyPeripheral(0U, 0U, 0U, dev.name);
                    dev.source = BatterySource::BluetoothGatt;
                    dev.connected = true;
                    dev.batteryPercent = static_cast<int>(pct);
                    outDevices.push_back(std::move(dev));
                    gotReading = true;
                    break;
                }
            }
            if (!gotReading && addr != 0ULL) negativeBasCache[addr] = now;
        }
    } catch (...) {
    }
}

void CollectXInputWireless(std::vector<PeripheralBatteryDevice>& devices) {
    static HMODULE mod = LoadLibraryW(L"xinput1_4.dll");
    static auto getState = mod ? reinterpret_cast<XInputGetStateFn>(GetProcAddress(mod, "XInputGetState")) : nullptr;
    static auto getBatt = mod ? reinterpret_cast<XInputGetBatteryInfoFn>(GetProcAddress(mod, "XInputGetBatteryInformation")) : nullptr;
    if (getState == nullptr || getBatt == nullptr) return;
    for (DWORD slot = 0; slot < 4U; ++slot) {
        XInputStateStub st{};
        XInputBatteryInfoStub info{};
        if (getState(slot, &st) != ERROR_SUCCESS || getBatt(slot, 0x00, &info) != ERROR_SUCCESS) continue;
        if (info.BatteryType != 0x02 && info.BatteryType != 0x03) continue;
        const int pct = XInputLevelToPercent(info.BatteryLevel);
        if (pct < 0) continue;
        PeripheralBatteryDevice dev;
        dev.id = L"xinput:" + std::to_wstring(slot);
        dev.name = slot == 0U ? L"Xbox Wireless Controller" : (L"Xbox Controller " + std::to_wstring(slot + 1U));
        dev.kind = PeripheralKind::Gamepad;
        dev.source = BatterySource::WirelessXInput;
        dev.connected = true;
        dev.batteryPercent = pct;
        devices.push_back(std::move(dev));
    }
}

struct BatteryEngine {
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false, homeVisible = false, pageOpen = false, forceRefresh = false, bleDirty = false, hasPublished = false;
    std::atomic<bool> stopping{false};
    HWND notifyHwnd = nullptr;
    UINT notifyMsg = 0;
    PeripheralBatterySnapshot published;
    std::mutex bleMutex;
    std::unordered_map<uint16_t, AccumulatedAppleBeacon> bleBeacons;
    std::thread worker;
};

BatteryEngine& Engine() { static BatteryEngine eng; return eng; }

class BleAppleWatcher {
public:
    void SetRunning(bool want, bool activeScan) {
        if (want == m_running && (!want || activeScan == m_activeScan)) return;
        Stop();
        if (want) Start(activeScan);
    }
    ~BleAppleWatcher() { Stop(); }

private:
    void Start(bool activeScan) {
        namespace adv = winrt::Windows::Devices::Bluetooth::Advertisement;
        namespace streams = winrt::Windows::Storage::Streams;
        try {
            adv::BluetoothLEAdvertisementWatcher watcher;
            watcher.ScanningMode(activeScan ? adv::BluetoothLEScanningMode::Active
                                            : adv::BluetoothLEScanningMode::Passive);
            try { watcher.AllowExtendedAdvertisements(true); } catch (...) {}
            m_token = watcher.Received([](const auto&, const adv::BluetoothLEAdvertisementReceivedEventArgs& args) {
                try {
                    const int rssi = static_cast<int>(args.RawSignalStrengthInDBm());
                    if (rssi < kBleMinRssiDbm) return;
                    const auto mdList = args.Advertisement().ManufacturerData();
                    if (!mdList) return;
                    for (const auto& md : mdList) {
                        const auto buf = md.Data();
                        if (md.CompanyId() != kAppleVendorId || !buf || buf.Length() < 10U || buf.Length() > 64U) continue;
                        std::array<uint8_t, 64> raw{};
                        const uint32_t len = buf.Length();
                        streams::DataReader::FromBuffer(buf).ReadBytes(winrt::array_view<uint8_t>(raw.data(), len));
                        AppleProximityBattery parsed{};
                        if (!ParseAppleProximityBattery(raw.data(), len, parsed)) continue;
                        parsed.rssi = rssi;
                        BatteryEngine& eng = Engine();
                        bool changed = false;
                        {
                            std::lock_guard<std::mutex> lock(eng.bleMutex);
                            changed = MergeAppleProximityBeacon(
                                eng.bleBeacons[parsed.productId], parsed, GetTickCount64());
                        }
                        if (changed) {
                            { std::lock_guard<std::mutex> lock(eng.mutex); eng.bleDirty = true; }
                            eng.cv.notify_one();
                        }
                    }
                } catch (...) {
                }
            });
            watcher.Start();
            m_watcher = std::move(watcher);
            m_running = true;
            m_activeScan = activeScan;
        } catch (...) {
            m_running = false;
        }
    }

    void Stop() noexcept {
        if (!m_running) return;
        try {
            if (m_watcher) {
                m_watcher.Stop();
                if (m_token.value != 0) m_watcher.Received(m_token);
            }
        } catch (...) {
        }
        m_token = {};
        m_watcher = nullptr;
        m_running = false;
        m_activeScan = false;
    }

    winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcher m_watcher{nullptr};
    winrt::event_token m_token{};
    bool m_running = false;
    bool m_activeScan = false;
};

void PublishSnapshot(PeripheralBatterySnapshot next) {
    BatteryEngine& eng = Engine();
    HWND hwnd = nullptr;
    UINT msg = 0;
    {
        std::lock_guard<std::mutex> lock(eng.mutex);
        if (!eng.hasPublished || !SnapshotsEqualIgnoringStamp(eng.published, next)) {
            eng.published = std::move(next);
            eng.hasPublished = true;
            hwnd = eng.notifyHwnd;
            msg = eng.notifyMsg;
        } else {
            eng.published.stamp = next.stamp;
        }
    }
    if (hwnd != nullptr && msg != 0) PostMessageW(hwnd, msg, 0, 0);
}

void WorkerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    try { winrt::init_apartment(winrt::apartment_type::multi_threaded); } catch (...) {}

    BleAppleWatcher bleWatcher;
    BatteryEngine& eng = Engine();
    std::vector<PeripheralBatteryDevice> cachedAux;
    std::unordered_map<uint64_t, ULONGLONG> negativeBasCache;
    HidppPollState hidppState;

    for (;;) {
        bool homeVisible = false, pageOpen = false, force = false, bleWake = false, firstRun = false;
        {
            std::unique_lock<std::mutex> lock(eng.mutex);
            while (!eng.stopping) {
                const uint32_t intervalMs = DesiredBatteryPollIntervalMs(eng.homeVisible, eng.pageOpen);
                if (intervalMs == 0U) {
                    lock.unlock();
                    bleWatcher.SetRunning(false, false);
                    lock.lock();
                    if (eng.stopping) break;
                    if (DesiredBatteryPollIntervalMs(eng.homeVisible, eng.pageOpen) == 0U) {
                        eng.cv.wait(lock);
                        continue;
                    }
                }
                if (eng.forceRefresh || eng.bleDirty || !eng.hasPublished) break;
                eng.cv.wait_for(lock, std::chrono::milliseconds(intervalMs));
                break;
            }
            if (eng.stopping) break;
            homeVisible = eng.homeVisible;
            pageOpen = eng.pageOpen;
            force = std::exchange(eng.forceRefresh, false);
            bleWake = std::exchange(eng.bleDirty, false);
            firstRun = !eng.hasPublished;
        }
        if (!homeVisible && !pageOpen) { bleWatcher.SetRunning(false, false); continue; }
        bleWatcher.SetRunning(true, pageOpen);

        if (force || firstRun) {
            PeripheralBatterySnapshot scanSnap;
            { std::lock_guard<std::mutex> lock(eng.mutex); scanSnap = eng.published; }
            scanSnap.scanning = true;
            scanSnap.stamp = GetTickCount64();
            PublishSnapshot(std::move(scanSnap));
        }

        std::vector<ClassicBtConnected> classicConnected;
        bool radioPresent = false;
        const bool radioOn = QueryClassicConnectedBluetooth(classicConnected, radioPresent);
        std::vector<PeripheralBatteryDevice> collected = CollectBluetoothPnpDevices(classicConnected);

        if (!bleWake || force || firstRun) {
            if (force) negativeBasCache.clear();
            cachedAux.clear();
            CollectLogitechHidppDevices(cachedAux, hidppState, force || firstRun, eng.stopping);
            CollectBleGattFallback(collected, cachedAux, negativeBasCache, eng.stopping);
            CollectXInputWireless(cachedAux);
        }
        collected.insert(collected.end(), cachedAux.begin(), cachedAux.end());

        std::vector<AppleProximityBattery> activeBeacons;
        {
            const ULONGLONG now = GetTickCount64();
            std::lock_guard<std::mutex> lock(eng.bleMutex);
            for (auto it = eng.bleBeacons.begin(); it != eng.bleBeacons.end();) {
                if (!PruneAppleBeacon(it->second, now, kBlePodExpiryMs, kBleCaseExpiryMs)) {
                    it = eng.bleBeacons.erase(it);
                } else {
                    activeBeacons.push_back(it->second.data);
                    ++it;
                }
            }
        }

        PeripheralBatterySnapshot snap;
        snap.devices = MergePeripheralDevices(std::move(collected), activeBeacons);
        snap.initialized = true;
        snap.scanning = false;
        snap.bluetoothRadioOn = !radioPresent || radioOn;
        snap.stamp = GetTickCount64();
        PublishSnapshot(std::move(snap));
    }

    bleWatcher.SetRunning(false, false);
}

void EnsureWorkerStarted() noexcept {
    BatteryEngine& eng = Engine();
    std::lock_guard<std::mutex> lock(eng.mutex);
    if (eng.started || eng.stopping) return;
    try { eng.started = true; eng.worker = std::thread(WorkerLoop); } catch (...) { eng.started = false; }
}

}  // namespace

void UpdatePeripheralBatteryActivity(HWND notifyHwnd, UINT notifyMsg,
    bool homeTileVisible, bool batteryPageOpen) noexcept {
    const bool active = homeTileVisible || batteryPageOpen;
    if (active) EnsureWorkerStarted();
    BatteryEngine& eng = Engine();
    bool wake = false;
    {
        std::lock_guard<std::mutex> lock(eng.mutex);
        if (notifyHwnd != nullptr && notifyMsg != 0) { eng.notifyHwnd = notifyHwnd; eng.notifyMsg = notifyMsg; }
        const bool wasActive = eng.homeVisible || eng.pageOpen;
        if (eng.homeVisible != homeTileVisible || eng.pageOpen != batteryPageOpen) {
            eng.homeVisible = homeTileVisible;
            eng.pageOpen = batteryPageOpen;
            if (!wasActive && active) eng.forceRefresh = true;
            wake = eng.started;
        }
    }
    if (wake) eng.cv.notify_one();
}

bool LatestPeripheralBatterySnapshot(PeripheralBatterySnapshot& out) {
    BatteryEngine& eng = Engine();
    std::lock_guard<std::mutex> lock(eng.mutex);
    if (!eng.hasPublished) return false;
    out = eng.published;
    return true;
}

void TriggerPeripheralBatteryRefresh() noexcept {
    EnsureWorkerStarted();
    BatteryEngine& eng = Engine();
    { std::lock_guard<std::mutex> lock(eng.mutex); eng.forceRefresh = true; }
    eng.cv.notify_one();
}

void ShutdownPeripheralBattery() noexcept {
    BatteryEngine& eng = Engine();
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(eng.mutex);
        eng.stopping.store(true, std::memory_order_release);
        eng.homeVisible = false;
        eng.pageOpen = false;
        toJoin = std::move(eng.worker);
    }
    eng.cv.notify_one();
    if (toJoin.joinable()) {
        try { toJoin.join(); } catch (...) {}
    }
}
