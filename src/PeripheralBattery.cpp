#include <winsock2.h>
#include <ws2bth.h>

#include "PeripheralBattery.h"

#include <bluetoothapis.h>
#include <cfgmgr32.h>
#include <setupapi.h>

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
constexpr GUID kAppleAapRfcommGuid = {0x74EC2172, 0x0BAD, 0x4D01, {0x8F, 0x77, 0x99, 0x7B, 0x2B, 0xE0, 0x72, 0x2A}};

constexpr ULONGLONG kBleBeaconExpiryMs = 45000ULL;
constexpr ULONGLONG kAapRetryCooldownMs = 15000ULL;
constexpr ULONGLONG kAapReadingExpiryMs = 30000ULL;
constexpr ULONGLONG kNegativeGattBasExpiryMs = 60000ULL;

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
        L" hands-free", L" avrcp transport", L" stereo",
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
    BLUETOOTH_FIND_RADIO_PARAMS radioParams{sizeof(radioParams)};
    HANDLE radio = nullptr;
    HBLUETOOTH_RADIO_FIND radioFind = BluetoothFindFirstRadio(&radioParams, &radio);
    if (radioFind == nullptr) return false;
    radioPresent = true;
    bool radioActive = false;
    do {
        if (radio != nullptr) {
            BLUETOOTH_RADIO_INFO radioInfo{sizeof(radioInfo)};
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
    BLUETOOTH_DEVICE_INFO info{sizeof(info)};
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
    for (const wchar_t* enumerator : {L"BTHENUM", L"BTHLE", L"BTHLEDEVICE"}) {
        HDEVINFO devInfo = SetupDiGetClassDevsW(nullptr, enumerator, nullptr, DIGCF_ALLCLASSES | DIGCF_PRESENT);
        if (devInfo == INVALID_HANDLE_VALUE) continue;
        SP_DEVINFO_DATA devData{sizeof(devData)};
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

    // Ensure connected Classic AirPods remain AAP candidates even without PnP battery.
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
        if (info.BatteryType != 0x02 && info.BatteryType != 0x03) continue;  // ALKALINE / NIMH only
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

bool PollSocketUntil(SOCKET sock, SHORT events, ULONGLONG deadline,
    const std::atomic<bool>& stopping) noexcept {
    while (!stopping.load(std::memory_order_acquire)) {
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) return false;
        WSAPOLLFD pfd{sock, events, 0};
        const int rc = WSAPoll(&pfd, 1, static_cast<int>(std::min<ULONGLONG>(deadline - now, 150ULL)));
        if (rc > 0) return (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) == 0;
        if (rc < 0) return false;
    }
    return false;
}

bool ProbeAppleAapBattery(uint64_t btAddress, const std::atomic<bool>& stopping, AppleAapBattery& out) {
    out = {};
    if (btAddress == 0ULL || stopping.load(std::memory_order_acquire)) return false;
    SOCKET sock = socket(AF_BTH, SOCK_STREAM, BTHPROTO_RFCOMM);
    if (sock == INVALID_SOCKET) return false;
    struct SocketCloser { SOCKET s; ~SocketCloser() { closesocket(s); } } closer{sock};

    u_long nonBlocking = 1;
    ioctlsocket(sock, FIONBIO, &nonBlocking);
    SOCKADDR_BTH addr{};
    addr.addressFamily = AF_BTH;
    addr.btAddr = btAddress;
    addr.serviceClassId = kAppleAapRfcommGuid;

    if (connect(sock, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        if (WSAGetLastError() != WSAEWOULDBLOCK ||
            !PollSocketUntil(sock, POLLWRNORM, GetTickCount64() + 1200ULL, stopping)) {
            return false;
        }
        int sockErr = 0, len = sizeof(sockErr);
        if (getsockopt(sock, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&sockErr), &len) != 0 || sockErr != 0) {
            return false;
        }
    }

    auto sendAll = [&](const uint8_t* p, size_t n) {
        return send(sock, reinterpret_cast<const char*>(p), static_cast<int>(n), 0) == static_cast<int>(n);
    };
    if (!sendAll(kAapHandshakePacket.data(), kAapHandshakePacket.size())) return false;
    Sleep(45);
    if (stopping.load(std::memory_order_acquire) ||
        !sendAll(kAapSubscribeNotificationsPacket.data(), kAapSubscribeNotificationsPacket.size())) {
        return false;
    }

    const ULONGLONG deadline = GetTickCount64() + 900ULL;
    uint8_t buf[256]{};
    while (PollSocketUntil(sock, POLLRDNORM, deadline, stopping)) {
        const int n = recv(sock, reinterpret_cast<char*>(buf), sizeof(buf), 0);
        if (n <= 0) break;
        for (int off = 0; off + 12 <= n; ++off) {
            if (ParseAppleAapBatteryPacket(buf + off, static_cast<size_t>(n - off), out)) return true;
        }
    }
    return false;
}

struct CachedBleBeacon { AppleProximityBattery data{}; ULONGLONG seenAt = 0; };
struct CachedAapEntry { AppleAapBattery data{}; ULONGLONG validAt = 0, lastAttemptAt = 0; bool valid = false; };

struct BatteryEngine {
    std::mutex mutex;
    std::condition_variable cv;
    bool started = false, homeVisible = false, pageOpen = false, forceRefresh = false, bleDirty = false, hasPublished = false;
    std::atomic<bool> stopping{false};
    HWND notifyHwnd = nullptr;
    UINT notifyMsg = 0;
    PeripheralBatterySnapshot published;
    std::mutex bleMutex;
    std::unordered_map<uint16_t, CachedBleBeacon> bleBeacons;
    std::unordered_map<uint64_t, CachedAapEntry> aapCache;
    std::thread worker;
};

BatteryEngine& Engine() { static BatteryEngine eng; return eng; }

class BleAppleWatcher {
public:
    void SetRunning(bool want) { if (want != m_running) { want ? Start() : Stop(); } }
    ~BleAppleWatcher() { Stop(); }

private:
    void Start() {
        namespace adv = winrt::Windows::Devices::Bluetooth::Advertisement;
        namespace streams = winrt::Windows::Storage::Streams;
        try {
            adv::BluetoothLEAdvertisementWatcher watcher;
            watcher.ScanningMode(adv::BluetoothLEScanningMode::Passive);
            adv::BluetoothLEManufacturerData filter;
            filter.CompanyId(kAppleVendorId);
            watcher.AdvertisementFilter().Advertisement().ManufacturerData().Append(filter);
            m_token = watcher.Received([](const auto&, const adv::BluetoothLEAdvertisementReceivedEventArgs& args) {
                try {
                    if (args.RawSignalStrengthInDBm() < kBleMinRssiDbm) return;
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
                        BatteryEngine& eng = Engine();
                        bool changed = false;
                        {
                            std::lock_guard<std::mutex> lock(eng.bleMutex);
                            CachedBleBeacon& slot = eng.bleBeacons[parsed.productId];
                            changed = slot.seenAt == 0ULL ||
                                slot.data.leftPercent != parsed.leftPercent || slot.data.rightPercent != parsed.rightPercent ||
                                slot.data.casePercent != parsed.casePercent || slot.data.leftCharging != parsed.leftCharging ||
                                slot.data.rightCharging != parsed.rightCharging || slot.data.caseCharging != parsed.caseCharging ||
                                slot.data.lidOpen != parsed.lidOpen;
                            slot = {parsed, GetTickCount64()};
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
    }

    winrt::Windows::Devices::Bluetooth::Advertisement::BluetoothLEAdvertisementWatcher m_watcher{nullptr};
    winrt::event_token m_token{};
    bool m_running = false;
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
    WSADATA wsaData{};
    const bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsaData) == 0);

    BleAppleWatcher bleWatcher;
    BatteryEngine& eng = Engine();
    std::vector<PeripheralBatteryDevice> cachedAux;
    std::unordered_map<uint64_t, ULONGLONG> negativeBasCache;

    for (;;) {
        bool homeVisible = false, pageOpen = false, force = false, bleWake = false, firstRun = false;
        {
            std::unique_lock<std::mutex> lock(eng.mutex);
            while (!eng.stopping) {
                const uint32_t intervalMs = DesiredBatteryPollIntervalMs(eng.homeVisible, eng.pageOpen);
                if (intervalMs == 0U) {
                    lock.unlock();
                    bleWatcher.SetRunning(false);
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
        if (!homeVisible && !pageOpen) { bleWatcher.SetRunning(false); continue; }
        bleWatcher.SetRunning(true);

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
            CollectBleGattFallback(collected, cachedAux, negativeBasCache, eng.stopping);
            CollectXInputWireless(cachedAux);
        }
        collected.insert(collected.end(), cachedAux.begin(), cachedAux.end());

        if (wsaOk && (pageOpen || force || !bleWake)) {
            const ULONGLONG now = GetTickCount64();
            for (PeripheralBatteryDevice& dev : collected) {
                if (eng.stopping.load(std::memory_order_acquire)) break;
                if (dev.bluetoothAddress == 0ULL || (dev.kind != PeripheralKind::AirPods &&
                    dev.kind != PeripheralKind::AirPodsMax && dev.kind != PeripheralKind::BeatsEarbuds)) {
                    continue;
                }
                CachedAapEntry& cache = eng.aapCache[dev.bluetoothAddress];
                const bool fresh = cache.valid && (now - cache.validAt) < kAapReadingExpiryMs;
                const bool cooled = cache.lastAttemptAt == 0ULL || (now - cache.lastAttemptAt) >= kAapRetryCooldownMs;
                if (force || (!fresh && cooled)) {
                    cache.lastAttemptAt = now;
                    AppleAapBattery aap{};
                    if (ProbeAppleAapBattery(dev.bluetoothAddress, eng.stopping, aap)) {
                        cache.data = aap;
                        cache.valid = true;
                        cache.validAt = GetTickCount64();
                    }
                }
                if (cache.valid && (GetTickCount64() - cache.validAt) < kAapReadingExpiryMs * 2ULL) {
                    ApplyAapBattery(dev, cache.data);
                }
            }
        }

        std::vector<AppleProximityBattery> activeBeacons;
        {
            const ULONGLONG now = GetTickCount64();
            std::lock_guard<std::mutex> lock(eng.bleMutex);
            for (auto it = eng.bleBeacons.begin(); it != eng.bleBeacons.end();) {
                if (now - it->second.seenAt > kBleBeaconExpiryMs) it = eng.bleBeacons.erase(it);
                else { activeBeacons.push_back(it->second.data); ++it; }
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

    bleWatcher.SetRunning(false);
    if (wsaOk) WSACleanup();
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
