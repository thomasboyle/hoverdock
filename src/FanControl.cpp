#include "FanControl.h"
#include "SystemTemps.h"

#include "DellSmmBin.h"
#include "LpcAcpiEcBin.h"
#include "LpcIoBin.h"

#include <Wbemidl.h>
#include <objbase.h>
#include <oleauto.h>
#include <sddl.h>
#include <Shellapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace fan_policy;

namespace {

constexpr DWORD kPawnDeviceType = 41394u << 16;
constexpr DWORD kIoctlLoadBinary = kPawnDeviceType | (0x821u << 2);
constexpr DWORD kIoctlExecuteFn = kPawnDeviceType | (0x841u << 2);
constexpr int kPawnFnNameLength = 32;
constexpr DWORD kWmiTimeoutMs = 2500;
constexpr ULONGLONG kIdentifyDurationMs = 3500;
constexpr wchar_t kFanPipeName[] = L"\\\\.\\pipe\\HoverDockFanControl";
constexpr uint32_t kFanPipeMagic = 0x46444848u;  // 'HHDF'
constexpr uint32_t kFanPipeVersion = 1u;

bool IsProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(token, TokenElevation, &elevation, sizeof(elevation), &size);
    CloseHandle(token);
    return ok && elevation.TokenIsElevated != 0;
}

std::wstring NarrowToWide(const char* text) {
    if (text == nullptr || text[0] == '\0') {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text, -1, nullptr, 0);
    if (needed <= 1) {
        return {};
    }
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text, -1, out.data(), needed);
    return out;
}

std::wstring TrimWide(std::wstring text) {
    const size_t first = text.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) {
        return {};
    }
    const size_t last = text.find_last_not_of(L" \t\r\n");
    return text.substr(first, last - first + 1);
}

std::wstring ShortGpuLabel(std::wstring full) {
    full = TrimWide(std::move(full));
    const wchar_t* prefixes[] = {L"NVIDIA GeForce ", L"NVIDIA ", L"AMD Radeon ", L"AMD "};
    for (const wchar_t* prefix : prefixes) {
        const size_t len = std::wcslen(prefix);
        if (full.size() > len && _wcsnicmp(full.c_str(), prefix, len) == 0) {
            full.erase(0, len);
            break;
        }
    }
    if (full.size() > 22) {
        full.resize(22);
    }
    return full.empty() ? L"GPU" : full;
}

// ---- Synchronized hardware bus mutexes (matching LibreHardwareMonitor) ------
// Opened once per backend lifetime instead of OpenMutexW/CloseHandle every tick.

struct CachedNamedMutex {
    HANDLE handle = nullptr;

    ~CachedNamedMutex() { Close(); }

    void Close() noexcept {
        if (handle != nullptr) {
            CloseHandle(handle);
            handle = nullptr;
        }
    }

    bool Acquire(const wchar_t* name, DWORD timeoutMs) noexcept {
        if (handle == nullptr) {
            handle = OpenMutexW(SYNCHRONIZE, FALSE, name);
            if (handle == nullptr) {
                handle = CreateMutexW(nullptr, FALSE, name);
            }
        }
        return handle != nullptr && WaitForSingleObject(handle, timeoutMs) == WAIT_OBJECT_0;
    }

    void Release() noexcept {
        if (handle != nullptr) {
            ReleaseMutex(handle);
        }
    }
};

struct ScopedBusMutexLock {
    CachedNamedMutex* target = nullptr;
    bool owned = false;

    ScopedBusMutexLock(CachedNamedMutex& mutex, const wchar_t* name, DWORD timeoutMs) noexcept
        : target(&mutex), owned(mutex.Acquire(name, timeoutMs)) {}

    ~ScopedBusMutexLock() {
        if (owned && target != nullptr) {
            target->Release();
        }
    }

    ScopedBusMutexLock(const ScopedBusMutexLock&) = delete;
    ScopedBusMutexLock& operator=(const ScopedBusMutexLock&) = delete;

    [[nodiscard]] bool Ok() const noexcept { return owned; }
};

// ---- PawnIO generic module runner ------------------------------------------

struct PawnIoSession {
    HANDLE handle = INVALID_HANDLE_VALUE;
    bool loaded = false;
    bool accessDenied = false;
    bool deviceMissing = false;

    ~PawnIoSession() { Close(); }

    void Close() noexcept {
        if (handle != INVALID_HANDLE_VALUE) {
            CloseHandle(handle);
            handle = INVALID_HANDLE_VALUE;
        }
        loaded = false;
    }

    bool Load(const unsigned char* blob, size_t blobSize) noexcept {
        Close();
        accessDenied = false;
        deviceMissing = false;
        handle = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (handle == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED || err == ERROR_PRIVILEGE_NOT_HELD) {
                accessDenied = true;
            } else {
                deviceMissing = true;
            }
            return false;
        }
        DWORD returned = 0;
        if (!DeviceIoControl(handle, kIoctlLoadBinary, const_cast<unsigned char*>(blob),
                static_cast<DWORD>(blobSize), nullptr, 0, &returned, nullptr)) {
            Close();
            return false;
        }
        loaded = true;
        return true;
    }

    bool Call(const char* fnName, const uint64_t* inVals, size_t inCount,
        uint64_t* outVals, size_t outCount) const noexcept {
        if (!loaded || handle == INVALID_HANDLE_VALUE || inCount > 8 || outCount > 8) {
            return false;
        }
        alignas(8) unsigned char inBuf[kPawnFnNameLength + 8 * sizeof(uint64_t)]{};
        strncpy_s(reinterpret_cast<char*>(inBuf), kPawnFnNameLength, fnName, _TRUNCATE);
        if (inCount > 0 && inVals != nullptr) {
            std::memcpy(inBuf + kPawnFnNameLength, inVals, inCount * sizeof(uint64_t));
        }
        const DWORD inBytes = static_cast<DWORD>(kPawnFnNameLength + inCount * sizeof(uint64_t));
        const DWORD outBytes = static_cast<DWORD>(outCount * sizeof(uint64_t));
        DWORD returned = 0;
        return DeviceIoControl(handle, kIoctlExecuteFn, inBuf, inBytes,
            outCount > 0 ? static_cast<void*>(outVals) : nullptr, outBytes, &returned, nullptr) != FALSE;
    }
};

// ---- 1. NVIDIA GPU Fan Backend (NVAPI + NVML fallback, unelevated) ---------

struct NvidiaFanChannel {
    int gpuIndex = 0;
    uint32_t coolerId = 0;
    uint32_t legacyCoolerIndex = 0;
    bool useClientCoolers = false;
    bool useNvmlOnly = false;
    uint32_t legacyDefaultPolicy = 0x20U;
    uint32_t legacySettingsVersion = 2U;
    int minPct = 0;
    int maxPct = 100;
    bool modified = false;
    std::wstring id;
    std::wstring name;
};

struct NvidiaFanBackend {
    static constexpr int kMaxNvGpus = 8;
    // NVAPI validates struct size encoded in `version`, so array lengths and
    // reserved padding must match NVAPI's exact 32-item ABI layout.
    static constexpr int kMaxNvCoolers = 32;
    static constexpr uint32_t kNvLevelPolicyManual = 1U;
    static constexpr uint32_t kNvLevelPolicyAuto = 0x20U;

    using QueryInterfaceFn = void* (*)(uint32_t);
    using InitializeFn = int (*)();
    using EnumPhysicalGpusFn = int (*)(void**, int*);
    using GetFullNameFn = int (*)(void*, char[64]);
    using GetTachFn = int (*)(void*, uint32_t*);
    using GenericCoolerFn = int (*)(void*, void*);
    using LegacyGetCoolerFn = int (*)(void*, uint32_t, void*);
    using LegacySetCoolerFn = int (*)(void*, uint32_t, void*);

#pragma pack(push, 8)
    struct ClientCoolerStatusEntry {
        uint32_t coolerId;
        uint32_t currentRpm;
        uint32_t currentMinLevel;
        uint32_t currentMaxLevel;
        uint32_t currentLevel;
        uint32_t reserved[8];
    };
    struct ClientCoolersStatus {
        uint32_t version;
        uint32_t count;
        uint64_t reserved[4];
        ClientCoolerStatusEntry coolers[kMaxNvCoolers];
    };

    struct ClientCoolerControlEntry {
        uint32_t coolerId;
        uint32_t level;
        uint32_t controlMode;  // 0 = Auto, 1 = Manual
        uint32_t reserved[8];
    };
    struct ClientCoolersControl {
        uint32_t version;
        uint32_t reserved0;
        uint32_t count;
        uint32_t reserved[8];
        ClientCoolerControlEntry coolers[kMaxNvCoolers];
    };

    struct LegacyCoolerEntry {
        int32_t type;
        int32_t controller;
        int32_t defaultMin;
        int32_t defaultMax;
        int32_t currentMin;
        int32_t currentMax;
        int32_t currentLevel;
        int32_t defaultPolicy;
        int32_t currentPolicy;
        int32_t target;
        int32_t controlType;
        int32_t active;
    };
    struct LegacyCoolerSettings {
        uint32_t version;
        uint32_t count;
        LegacyCoolerEntry coolers[20];
    };

    struct LegacyCoolerLevelEntry {
        int32_t level;
        int32_t policy;  // 1 = Manual, 0x20 = Default/Auto
    };
    struct LegacyCoolerLevels {
        uint32_t version;
        LegacyCoolerLevelEntry levels[20];
    };
#pragma pack(pop)

    static_assert(sizeof(ClientCoolerStatusEntry) == 52);
    static_assert(sizeof(ClientCoolersStatus) == 1704);
    static_assert(sizeof(ClientCoolerControlEntry) == 44);
    static_assert(sizeof(ClientCoolersControl) == 1452);
    static_assert(sizeof(LegacyCoolerSettings) == 968);
    static_assert(sizeof(LegacyCoolerLevels) == 164);

    // NVML fallback signatures
    using NvmlDevice = struct NvmlDeviceOpaque*;
    using NvmlInitFn = int (*)();
    using NvmlCountFn = int (*)(unsigned int*);
    using NvmlHandleFn = int (*)(unsigned int, NvmlDevice*);
    using NvmlNameFn = int (*)(NvmlDevice, char*, unsigned int);
    using NvmlNumFansFn = int (*)(NvmlDevice, unsigned int*);
    using NvmlFanSpeedFn = int (*)(NvmlDevice, unsigned int*);
    using NvmlFanSpeedV2Fn = int (*)(NvmlDevice, unsigned int, unsigned int*);
    using NvmlSetFanSpeedFn = int (*)(NvmlDevice, unsigned int, unsigned int);
    using NvmlSetDefaultFanFn = int (*)(NvmlDevice, unsigned int);

    HMODULE nvapiMod = nullptr;
    void* gpus[kMaxNvGpus]{};
    int gpuCount = 0;
    GetTachFn getTach = nullptr;
    GenericCoolerFn getCoolersStatus = nullptr;
    GenericCoolerFn getCoolersControl = nullptr;
    GenericCoolerFn setCoolersControl = nullptr;
    LegacyGetCoolerFn legacyGetCooler = nullptr;
    LegacySetCoolerFn legacySetCooler = nullptr;

    HMODULE nvmlMod = nullptr;
    std::vector<NvmlDevice> nvmlDevices;
    NvmlFanSpeedFn nvmlFanSpeed = nullptr;
    NvmlFanSpeedV2Fn nvmlFanSpeedV2 = nullptr;
    NvmlSetFanSpeedFn nvmlSetFanSpeed = nullptr;
    NvmlSetDefaultFanFn nvmlSetDefaultFan = nullptr;

    std::vector<NvidiaFanChannel> channels;

    ~NvidiaFanBackend() { Close(); }

    void RestoreAll() noexcept {
        for (size_t i = 0; i < channels.size(); ++i) {
            if (channels[i].modified) {
                SetAuto(i);
            }
        }
    }

    void Close() noexcept {
        RestoreAll();
        channels.clear();
        gpuCount = 0;
        if (nvapiMod != nullptr) {
            FreeLibrary(nvapiMod);
            nvapiMod = nullptr;
        }
        nvmlDevices.clear();
        if (nvmlMod != nullptr) {
            FreeLibrary(nvmlMod);
            nvmlMod = nullptr;
        }
    }

    void Discover() {
        Close();
        // 1) Try NVAPI (full multi-fan RPM + manual/auto control on RTX & GTX).
        nvapiMod = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (nvapiMod != nullptr) {
            const auto query = reinterpret_cast<QueryInterfaceFn>(
                GetProcAddress(nvapiMod, "nvapi_QueryInterface"));
            if (query != nullptr) {
                const auto init = reinterpret_cast<InitializeFn>(query(0x0150E828U));
                const auto enumGpus = reinterpret_cast<EnumPhysicalGpusFn>(query(0xE5AC921FU));
                const auto getName = reinterpret_cast<GetFullNameFn>(query(0xCEEE8E9FU));
                getTach = reinterpret_cast<GetTachFn>(query(0x5F608315U));
                getCoolersStatus = reinterpret_cast<GenericCoolerFn>(query(0x35AED5E8U));
                getCoolersControl = reinterpret_cast<GenericCoolerFn>(query(0x814B209FU));
                setCoolersControl = reinterpret_cast<GenericCoolerFn>(query(0xA58971A5U));
                legacyGetCooler = reinterpret_cast<LegacyGetCoolerFn>(query(0xDA141340U));
                legacySetCooler = reinterpret_cast<LegacySetCoolerFn>(query(0x891FA0AEU));

                if (init != nullptr && enumGpus != nullptr && init() == 0 &&
                    enumGpus(gpus, &gpuCount) == 0 && gpuCount > 0) {
                    gpuCount = std::min(gpuCount, kMaxNvGpus);
                    for (int g = 0; g < gpuCount; ++g) {
                        char rawName[64]{};
                        std::wstring gpuLabel = L"NVIDIA GPU";
                        if (getName != nullptr && getName(gpus[g], rawName) == 0 && rawName[0] != '\0') {
                            gpuLabel = ShortGpuLabel(NarrowToWide(rawName));
                        }
                        bool addedModern = false;
                        if (getCoolersStatus != nullptr && getCoolersControl != nullptr) {
                            ClientCoolersStatus status{};
                            status.version = static_cast<uint32_t>(sizeof(status)) | (1U << 16U);
                            ClientCoolersControl ctrl{};
                            ctrl.version = static_cast<uint32_t>(sizeof(ctrl)) | (1U << 16U);
                            if (getCoolersStatus(gpus[g], &status) == 0 && status.count > 0 &&
                                getCoolersControl(gpus[g], &ctrl) == 0 && ctrl.count > 0) {
                                const uint32_t ctrlCount =
                                    std::min(ctrl.count, static_cast<uint32_t>(kMaxNvCoolers));
                                const uint32_t statusCount =
                                    std::min(status.count, static_cast<uint32_t>(kMaxNvCoolers));
                                for (uint32_t c = 0; c < ctrlCount; ++c) {
                                    const uint32_t coolerId = ctrl.coolers[c].coolerId;
                                    const ClientCoolerStatusEntry* matchedStatus = nullptr;
                                    for (uint32_t s = 0; s < statusCount; ++s) {
                                        if (status.coolers[s].coolerId == coolerId) {
                                            matchedStatus = &status.coolers[s];
                                            break;
                                        }
                                    }
                                    if (matchedStatus == nullptr) {
                                        continue;
                                    }
                                    NvidiaFanChannel ch;
                                    ch.gpuIndex = g;
                                    ch.coolerId = coolerId;
                                    ch.legacyCoolerIndex = c;
                                    ch.useClientCoolers = true;
                                    ch.minPct = ClampPercent(static_cast<int>(matchedStatus->currentMinLevel));
                                    ch.maxPct = ClampPercent(static_cast<int>(matchedStatus->currentMaxLevel),
                                        ch.minPct, 100);
                                    if (ch.maxPct <= ch.minPct) {
                                        ch.minPct = 0;
                                        ch.maxPct = 100;
                                    }
                                    ch.id = L"nvapi:" + std::to_wstring(g) + L":" + std::to_wstring(ch.coolerId);
                                    ch.name = ctrlCount > 1
                                        ? (gpuLabel + L" Fan " + std::to_wstring(c + 1))
                                        : (gpuLabel + L" Fan");
                                    channels.push_back(std::move(ch));
                                    addedModern = true;
                                }
                            }
                        }
                        if (!addedModern && legacyGetCooler != nullptr) {
                            LegacyCoolerSettings settings{};
                            uint32_t settingsVer = 2U;
                            settings.version = static_cast<uint32_t>(sizeof(settings)) | (2U << 16U);
                            bool gotLegacy = (legacyGetCooler(gpus[g], 7U, &settings) == 0 && settings.count > 0);
                            if (!gotLegacy) {
                                settings = {};
                                settingsVer = 1U;
                                settings.version = static_cast<uint32_t>(sizeof(settings)) | (1U << 16U);
                                gotLegacy = (legacyGetCooler(gpus[g], 7U, &settings) == 0 && settings.count > 0);
                            }
                            if (gotLegacy) {
                                const uint32_t count = std::min(settings.count, 20U);
                                for (uint32_t c = 0; c < count; ++c) {
                                    NvidiaFanChannel ch;
                                    ch.gpuIndex = g;
                                    ch.coolerId = c;
                                    ch.legacyCoolerIndex = c;
                                    ch.useClientCoolers = false;
                                    ch.legacySettingsVersion = settingsVer;
                                    const uint32_t reportedDefault =
                                        settings.coolers[c].defaultPolicy > 0
                                            ? static_cast<uint32_t>(settings.coolers[c].defaultPolicy)
                                            : 0U;
                                    // Never treat Manual (1) as an Auto fallback policy.
                                    ch.legacyDefaultPolicy =
                                        (reportedDefault != 0U && reportedDefault != kNvLevelPolicyManual)
                                            ? reportedDefault
                                            : kNvLevelPolicyAuto;
                                    ch.minPct = ClampPercent(settings.coolers[c].defaultMin);
                                    ch.maxPct = ClampPercent(settings.coolers[c].defaultMax, ch.minPct, 100);
                                    if (ch.maxPct <= ch.minPct) {
                                        ch.minPct = 0;
                                        ch.maxPct = 100;
                                    }
                                    ch.id = L"nvapi_leg:" + std::to_wstring(g) + L":" + std::to_wstring(c);
                                    ch.name = count > 1
                                        ? (gpuLabel + L" Fan " + std::to_wstring(c + 1))
                                        : (gpuLabel + L" Fan");
                                    channels.push_back(std::move(ch));
                                }
                            }
                        }
                    }
                }
            }
            if (channels.empty()) {
                FreeLibrary(nvapiMod);
                nvapiMod = nullptr;
            }
        }

        // 2) Fallback to NVML if NVAPI yielded no fan channels.
        if (!channels.empty()) {
            return;
        }
        nvmlMod = LoadLibraryExW(L"nvml.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (nvmlMod == nullptr) {
            wchar_t path[MAX_PATH]{};
            if (ExpandEnvironmentStringsW(L"%ProgramW6432%\\NVIDIA Corporation\\NVSMI\\nvml.dll",
                    path, MAX_PATH) > 0) {
                nvmlMod = LoadLibraryExW(path, nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            }
        }
        if (nvmlMod == nullptr) {
            return;
        }
        const auto init = reinterpret_cast<NvmlInitFn>(GetProcAddress(nvmlMod, "nvmlInit_v2"));
        const auto countFn = reinterpret_cast<NvmlCountFn>(GetProcAddress(nvmlMod, "nvmlDeviceGetCount_v2"));
        const auto handleFn = reinterpret_cast<NvmlHandleFn>(GetProcAddress(nvmlMod, "nvmlDeviceGetHandleByIndex_v2"));
        const auto nameFn = reinterpret_cast<NvmlNameFn>(GetProcAddress(nvmlMod, "nvmlDeviceGetName"));
        const auto numFansFn = reinterpret_cast<NvmlNumFansFn>(GetProcAddress(nvmlMod, "nvmlDeviceGetNumFans"));
        nvmlFanSpeed = reinterpret_cast<NvmlFanSpeedFn>(GetProcAddress(nvmlMod, "nvmlDeviceGetFanSpeed"));
        nvmlFanSpeedV2 = reinterpret_cast<NvmlFanSpeedV2Fn>(GetProcAddress(nvmlMod, "nvmlDeviceGetFanSpeed_v2"));
        nvmlSetFanSpeed = reinterpret_cast<NvmlSetFanSpeedFn>(GetProcAddress(nvmlMod, "nvmlDeviceSetFanSpeed_v2"));
        nvmlSetDefaultFan = reinterpret_cast<NvmlSetDefaultFanFn>(GetProcAddress(nvmlMod, "nvmlDeviceSetDefaultFanSpeed_v2"));
        unsigned int deviceCount = 0;
        if (init == nullptr || countFn == nullptr || handleFn == nullptr ||
            init() != 0 || countFn(&deviceCount) != 0) {
            FreeLibrary(nvmlMod);
            nvmlMod = nullptr;
            return;
        }
        for (unsigned int d = 0; d < std::min(deviceCount, 8U); ++d) {
            NvmlDevice dev = nullptr;
            if (handleFn(d, &dev) != 0 || dev == nullptr) {
                continue;
            }
            const int idx = static_cast<int>(nvmlDevices.size());
            nvmlDevices.push_back(dev);
            char rawName[96]{};
            std::wstring label = L"NVIDIA GPU";
            if (nameFn != nullptr && nameFn(dev, rawName, sizeof(rawName)) == 0 && rawName[0] != '\0') {
                label = ShortGpuLabel(NarrowToWide(rawName));
            }
            unsigned int fanCount = 0;
            if (numFansFn != nullptr && numFansFn(dev, &fanCount) == 0 && fanCount > 0) {
                fanCount = std::min(fanCount, 4U);
            } else if (nvmlFanSpeed != nullptr) {
                unsigned int speed = 0;
                if (nvmlFanSpeed(dev, &speed) == 0) {
                    fanCount = 1;
                }
            }
            for (unsigned int f = 0; f < fanCount; ++f) {
                NvidiaFanChannel ch;
                ch.gpuIndex = idx;
                ch.coolerId = f;
                ch.useNvmlOnly = true;
                ch.id = L"nvml:" + std::to_wstring(idx) + L":" + std::to_wstring(f);
                ch.name = fanCount > 1
                    ? (label + L" Fan " + std::to_wstring(f + 1))
                    : (label + L" Fan");
                channels.push_back(std::move(ch));
            }
        }
    }

    // Batched per-GPU status cache filled once per tick by BeginPoll() so
    // multi-fan GPUs make 1 NVAPI driver ioctl per GPU instead of 1 per fan.
    mutable ClientCoolersStatus polledClientStatus[kMaxNvGpus]{};
    mutable bool polledClientValid[kMaxNvGpus]{};
    mutable LegacyCoolerSettings polledLegacySettings[kMaxNvGpus]{};
    mutable bool polledLegacyValid[kMaxNvGpus]{};
    mutable int polledTach[kMaxNvGpus]{};

    void BeginPoll() const noexcept {
        for (int g = 0; g < gpuCount; ++g) {
            polledClientValid[g] = false;
            polledLegacyValid[g] = false;
            polledTach[g] = -2;
        }
        for (const NvidiaFanChannel& ch : channels) {
            if (ch.useNvmlOnly || ch.gpuIndex < 0 || ch.gpuIndex >= gpuCount) {
                continue;
            }
            const int g = ch.gpuIndex;
            if (ch.useClientCoolers && getCoolersStatus != nullptr && !polledClientValid[g]) {
                ClientCoolersStatus& st = polledClientStatus[g];
                st = {};
                st.version = static_cast<uint32_t>(sizeof(st)) | (1U << 16U);
                polledClientValid[g] = (getCoolersStatus(gpus[g], &st) == 0);
            } else if (!ch.useClientCoolers && legacyGetCooler != nullptr && !polledLegacyValid[g]) {
                LegacyCoolerSettings& lg = polledLegacySettings[g];
                lg = {};
                lg.version = static_cast<uint32_t>(sizeof(lg)) | (ch.legacySettingsVersion << 16U);
                polledLegacyValid[g] = (legacyGetCooler(gpus[g], 7U, &lg) == 0);
            }
        }
    }

    void PollChannel(size_t index, int& rpmOut, int& pctOut) const noexcept {
        rpmOut = -1;
        pctOut = -1;
        if (index >= channels.size()) {
            return;
        }
        const NvidiaFanChannel& ch = channels[index];
        if (ch.useNvmlOnly) {
            if (ch.gpuIndex < 0 || static_cast<size_t>(ch.gpuIndex) >= nvmlDevices.size()) {
                return;
            }
            NvmlDevice dev = nvmlDevices[static_cast<size_t>(ch.gpuIndex)];
            unsigned int speed = 0;
            if (nvmlFanSpeedV2 != nullptr && nvmlFanSpeedV2(dev, ch.coolerId, &speed) == 0) {
                pctOut = ClampPercent(static_cast<int>(speed));
            } else if (nvmlFanSpeed != nullptr && nvmlFanSpeed(dev, &speed) == 0) {
                pctOut = ClampPercent(static_cast<int>(speed));
            }
            return;
        }
        if (ch.gpuIndex < 0 || ch.gpuIndex >= gpuCount) {
            return;
        }
        const int g = ch.gpuIndex;
        if (ch.useClientCoolers && polledClientValid[g]) {
            const ClientCoolersStatus& status = polledClientStatus[g];
            const uint32_t count = std::min(status.count, static_cast<uint32_t>(kMaxNvCoolers));
            for (uint32_t i = 0; i < count; ++i) {
                if (status.coolers[i].coolerId == ch.coolerId) {
                    rpmOut = static_cast<int>(status.coolers[i].currentRpm);
                    pctOut = ClampPercent(static_cast<int>(status.coolers[i].currentLevel));
                    return;
                }
            }
        } else if (!ch.useClientCoolers && polledLegacyValid[g]) {
            const LegacyCoolerSettings& settings = polledLegacySettings[g];
            if (ch.coolerId < settings.count) {
                pctOut = ClampPercent(settings.coolers[ch.coolerId].currentLevel);
            }
        }
        if (rpmOut < 0 && getTach != nullptr) {
            if (polledTach[g] == -2) {
                uint32_t rpm = 0;
                polledTach[g] = (getTach(gpus[g], &rpm) == 0 && rpm <= 15000U)
                    ? static_cast<int>(rpm) : -1;
            }
            rpmOut = polledTach[g];
        }
    }

    bool SetManual(size_t index, int percent) noexcept {
        if (index >= channels.size()) {
            return false;
        }
        NvidiaFanChannel& ch = channels[index];
        const int clamped = ClampPercent(percent, ch.minPct, ch.maxPct);
        if (ch.useNvmlOnly) {
            if (nvmlSetFanSpeed == nullptr || ch.gpuIndex < 0 ||
                static_cast<size_t>(ch.gpuIndex) >= nvmlDevices.size()) {
                return false;
            }
            if (nvmlSetFanSpeed(nvmlDevices[static_cast<size_t>(ch.gpuIndex)], ch.coolerId,
                    static_cast<unsigned int>(clamped)) == 0) {
                ch.modified = true;
                return true;
            }
            return false;
        }
        if (ch.gpuIndex < 0 || ch.gpuIndex >= gpuCount) {
            return false;
        }
        void* gpu = gpus[ch.gpuIndex];
        if (ch.useClientCoolers && getCoolersControl != nullptr && setCoolersControl != nullptr) {
            ClientCoolersControl ctrl{};
            ctrl.version = static_cast<uint32_t>(sizeof(ctrl)) | (1U << 16U);
            if (getCoolersControl(gpu, &ctrl) == 0 && ctrl.count > 0) {
                const uint32_t count = std::min(ctrl.count, static_cast<uint32_t>(kMaxNvCoolers));
                bool matched = false;
                for (uint32_t i = 0; i < count; ++i) {
                    if (ctrl.coolers[i].coolerId == ch.coolerId) {
                        ctrl.coolers[i].controlMode = 1U;  // Manual
                        ctrl.coolers[i].level = static_cast<uint32_t>(clamped);
                        matched = true;
                    }
                }
                if (matched && setCoolersControl(gpu, &ctrl) == 0) {
                    ch.modified = true;
                    return true;
                }
            }
        }
        if (legacySetCooler != nullptr) {
            LegacyCoolerLevels levels{};
            levels.version = static_cast<uint32_t>(sizeof(levels)) | (1U << 16U);
            levels.levels[0].level = clamped;
            levels.levels[0].policy = static_cast<int32_t>(kNvLevelPolicyManual);
            if (legacySetCooler(gpu, ch.legacyCoolerIndex, &levels) == 0) {
                ch.modified = true;
                return true;
            }
        }
        return false;
    }

    bool SetAuto(size_t index) noexcept {
        if (index >= channels.size()) {
            return false;
        }
        NvidiaFanChannel& ch = channels[index];
        if (ch.useNvmlOnly) {
            if (nvmlSetDefaultFan != nullptr && ch.gpuIndex >= 0 &&
                static_cast<size_t>(ch.gpuIndex) < nvmlDevices.size()) {
                const bool ok = nvmlSetDefaultFan(nvmlDevices[static_cast<size_t>(ch.gpuIndex)],
                    ch.coolerId) == 0;
                if (ok) {
                    ch.modified = false;
                }
                return ok;
            }
            ch.modified = false;
            return false;
        }
        if (ch.gpuIndex < 0 || ch.gpuIndex >= gpuCount) {
            return false;
        }
        void* gpu = gpus[ch.gpuIndex];
        if (ch.useClientCoolers && getCoolersControl != nullptr && setCoolersControl != nullptr) {
            ClientCoolersControl ctrl{};
            ctrl.version = static_cast<uint32_t>(sizeof(ctrl)) | (1U << 16U);
            if (getCoolersControl(gpu, &ctrl) == 0 && ctrl.count > 0) {
                const uint32_t count = std::min(ctrl.count, static_cast<uint32_t>(kMaxNvCoolers));
                bool matched = false;
                for (uint32_t i = 0; i < count; ++i) {
                    if (ctrl.coolers[i].coolerId == ch.coolerId) {
                        ctrl.coolers[i].controlMode = 0U;  // Auto (VBIOS default)
                        ctrl.coolers[i].level = 0U;
                        matched = true;
                    }
                }
                if (matched && setCoolersControl(gpu, &ctrl) == 0) {
                    ch.modified = false;
                    return true;
                }
            }
        }
        if (legacySetCooler != nullptr) {
            // Always try NVAPI_COOLER_POLICY_DEFAULT (0x20 / Auto) first so we
            // hand control back to the VBIOS curve rather than writing level=0
            // under a non-Auto policy (e.g. Manual=1 or Silent=16).
            LegacyCoolerLevels levels{};
            levels.version = static_cast<uint32_t>(sizeof(levels)) | (1U << 16U);
            levels.levels[0].level = 0;
            levels.levels[0].policy = static_cast<int32_t>(kNvLevelPolicyAuto);
            bool ok = (legacySetCooler(gpu, ch.legacyCoolerIndex, &levels) == 0);
            if (!ok && ch.legacyDefaultPolicy != 0U &&
                ch.legacyDefaultPolicy != kNvLevelPolicyManual &&
                ch.legacyDefaultPolicy != kNvLevelPolicyAuto) {
                levels.levels[0].policy = static_cast<int32_t>(ch.legacyDefaultPolicy);
                ok = (legacySetCooler(gpu, ch.legacyCoolerIndex, &levels) == 0);
            }
            if (ok) {
                ch.modified = false;
            }
            return ok;
        }
        return false;
    }

    [[nodiscard]] bool IsControllable(size_t index) const noexcept {
        if (index >= channels.size()) {
            return false;
        }
        const NvidiaFanChannel& ch = channels[index];
        if (ch.useNvmlOnly) {
            return nvmlSetFanSpeed != nullptr;
        }
        return (ch.useClientCoolers && getCoolersControl != nullptr && setCoolersControl != nullptr) ||
            (legacySetCooler != nullptr);
    }
};

// ---- 2. AMD GPU Fan Backend (ADL2 atiadlxx.dll, unelevated) ----------------

struct AmdFanChannel {
    int adapterIndex = -1;
    int adapterId = 0;
    bool supportsOdN = false;
    bool supportsOd5 = false;
    bool modified = false;
    std::wstring id;
    std::wstring name;
};

struct AmdFanBackend {
    static constexpr int kAdlOk = 0;
    static constexpr int kAdlMaxAdapters = 40;
    static constexpr int kPmLogMaxSensors = 256;
    static constexpr int kPmLogFanRpm = 11;
    static constexpr int kPmLogFanPct = 12;
    static constexpr int kSpeedTypePercent = 1;
    static constexpr int kSpeedTypeRpm = 2;

    struct SingleSensor {
        int supported;
        int value;
    };
    struct PmLogOutput {
        int size;
        SingleSensor sensors[kPmLogMaxSensors];
    };
    struct Od5FanSpeedValue {
        int size;
        int speedType;
        int fanSpeed;
        int flags;
    };
    struct OdNFanControl {
        int mode;  // 1 = Auto, 2 = Manual
        int fanControlMode;
        int currentFanSpeedMode;
        int currentFanSpeed;
        int targetFanSpeed;
        int targetTemperature;
        int minPerformanceClock;
        int minFanLimit;
    };

    using AllocFn = void* (__stdcall*)(int);
    using CreateFn = int (__stdcall*)(AllocFn, int, void**);
    using DestroyFn = int (__stdcall*)(void*);
    using CountFn = int (__stdcall*)(void*, int*);
    using ActiveFn = int (__stdcall*)(void*, int, int*);
    using IdFn = int (__stdcall*)(void*, int, int*);
    using PmLogFn = int (__stdcall*)(void*, int, PmLogOutput*);
    using Od5GetFn = int (__stdcall*)(void*, int, int, Od5FanSpeedValue*);
    using Od5SetFn = int (__stdcall*)(void*, int, int, Od5FanSpeedValue*);
    using Od5DefaultFn = int (__stdcall*)(void*, int, int);
    using OdNGetFn = int (__stdcall*)(void*, int, OdNFanControl*);
    using OdNSetFn = int (__stdcall*)(void*, int, OdNFanControl*);

    HMODULE module = nullptr;
    void* context = nullptr;
    DestroyFn destroy = nullptr;
    PmLogFn queryPmLog = nullptr;
    Od5GetFn od5Get = nullptr;
    Od5SetFn od5Set = nullptr;
    Od5DefaultFn od5Default = nullptr;
    OdNGetFn odNGet = nullptr;
    OdNSetFn odNSet = nullptr;
    std::vector<AmdFanChannel> channels;

    static void* __stdcall Alloc(int size) {
        return size > 0 ? std::malloc(static_cast<size_t>(size)) : nullptr;
    }

    ~AmdFanBackend() { Close(); }

    void RestoreAll() noexcept {
        for (size_t i = 0; i < channels.size(); ++i) {
            if (channels[i].modified) {
                SetAuto(i);
            }
        }
    }

    void Close() noexcept {
        RestoreAll();
        channels.clear();
        if (context != nullptr && destroy != nullptr) {
            destroy(context);
            context = nullptr;
        }
        if (module != nullptr) {
            FreeLibrary(module);
            module = nullptr;
        }
    }

    void Discover() {
        Close();
        module = LoadLibraryExW(L"atiadlxx.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module == nullptr) {
            return;
        }
        const auto create = reinterpret_cast<CreateFn>(GetProcAddress(module, "ADL2_Main_Control_Create"));
        destroy = reinterpret_cast<DestroyFn>(GetProcAddress(module, "ADL2_Main_Control_Destroy"));
        const auto countFn = reinterpret_cast<CountFn>(GetProcAddress(module, "ADL2_Adapter_NumberOfAdapters_Get"));
        const auto activeFn = reinterpret_cast<ActiveFn>(GetProcAddress(module, "ADL2_Adapter_Active_Get"));
        const auto idFn = reinterpret_cast<IdFn>(GetProcAddress(module, "ADL2_Adapter_ID_Get"));
        queryPmLog = reinterpret_cast<PmLogFn>(GetProcAddress(module, "ADL2_New_QueryPMLogData_Get"));
        od5Get = reinterpret_cast<Od5GetFn>(GetProcAddress(module, "ADL2_Overdrive5_FanSpeed_Get"));
        od5Set = reinterpret_cast<Od5SetFn>(GetProcAddress(module, "ADL2_Overdrive5_FanSpeed_Set"));
        od5Default = reinterpret_cast<Od5DefaultFn>(GetProcAddress(module, "ADL2_Overdrive5_FanSpeedToDefault_Set"));
        odNGet = reinterpret_cast<OdNGetFn>(GetProcAddress(module, "ADL2_OverdriveN_FanControl_Get"));
        odNSet = reinterpret_cast<OdNSetFn>(GetProcAddress(module, "ADL2_OverdriveN_FanControl_Set"));

        if (create == nullptr || destroy == nullptr || countFn == nullptr ||
            create(&Alloc, 1, &context) != kAdlOk || context == nullptr) {
            Close();
            return;
        }
        int count = 0;
        if (countFn(context, &count) != kAdlOk || count <= 0) {
            Close();
            return;
        }
        count = std::min(count, kAdlMaxAdapters);
        std::vector<int> seenIds;
        for (int index = 0; index < count; ++index) {
            if (activeFn != nullptr) {
                int active = 0;
                if (activeFn(context, index, &active) == kAdlOk && active == 0) {
                    continue;
                }
            }
            int adapterId = index;
            if (idFn != nullptr) {
                int id = 0;
                if (idFn(context, index, &id) == kAdlOk) {
                    adapterId = id;
                }
            }
            if (std::find(seenIds.begin(), seenIds.end(), adapterId) != seenIds.end()) {
                continue;
            }
            bool hasFan = false;
            bool supportsOdN = false;
            bool supportsOd5 = false;
            if (queryPmLog != nullptr) {
                PmLogOutput log{};
                log.size = static_cast<int>(sizeof(log));
                if (queryPmLog(context, index, &log) == kAdlOk &&
                    (log.sensors[kPmLogFanRpm].supported != 0 || log.sensors[kPmLogFanPct].supported != 0)) {
                    hasFan = true;
                }
            }
            if (odNGet != nullptr) {
                OdNFanControl fc{};
                if (odNGet(context, index, &fc) == kAdlOk) {
                    hasFan = true;
                    supportsOdN = (odNSet != nullptr);
                }
            }
            if (od5Get != nullptr) {
                Od5FanSpeedValue val{};
                val.size = static_cast<int>(sizeof(val));
                val.speedType = kSpeedTypePercent;
                if (od5Get(context, index, 0, &val) == kAdlOk) {
                    hasFan = true;
                    supportsOd5 = (od5Set != nullptr);
                }
            }
            if (!hasFan) {
                continue;
            }
            seenIds.push_back(adapterId);
            AmdFanChannel ch;
            ch.adapterIndex = index;
            ch.adapterId = adapterId;
            ch.supportsOdN = supportsOdN;
            ch.supportsOd5 = supportsOd5;
            ch.id = L"adl:" + std::to_wstring(adapterId);
            ch.name = seenIds.size() > 1
                ? (L"Radeon GPU " + std::to_wstring(seenIds.size()) + L" Fan")
                : L"Radeon GPU Fan";
            channels.push_back(std::move(ch));
        }
        if (channels.empty()) {
            Close();
        }
    }

    void PollChannel(size_t index, int& rpmOut, int& pctOut) const noexcept {
        rpmOut = -1;
        pctOut = -1;
        if (context == nullptr || index >= channels.size()) {
            return;
        }
        const int adapter = channels[index].adapterIndex;
        if (queryPmLog != nullptr) {
            PmLogOutput log{};
            log.size = static_cast<int>(sizeof(log));
            if (queryPmLog(context, adapter, &log) == kAdlOk) {
                if (log.sensors[kPmLogFanRpm].supported != 0 && log.sensors[kPmLogFanRpm].value >= 0) {
                    rpmOut = log.sensors[kPmLogFanRpm].value;
                }
                if (log.sensors[kPmLogFanPct].supported != 0 && log.sensors[kPmLogFanPct].value >= 0) {
                    pctOut = ClampPercent(log.sensors[kPmLogFanPct].value);
                }
            }
        }
        if (pctOut < 0 && od5Get != nullptr) {
            Od5FanSpeedValue pct{};
            pct.size = static_cast<int>(sizeof(pct));
            pct.speedType = kSpeedTypePercent;
            if (od5Get(context, adapter, 0, &pct) == kAdlOk) {
                pctOut = ClampPercent(pct.fanSpeed);
            }
        }
        if (rpmOut < 0 && od5Get != nullptr) {
            Od5FanSpeedValue rpm{};
            rpm.size = static_cast<int>(sizeof(rpm));
            rpm.speedType = kSpeedTypeRpm;
            if (od5Get(context, adapter, 0, &rpm) == kAdlOk && rpm.fanSpeed >= 0) {
                rpmOut = rpm.fanSpeed;
            }
        }
    }

    bool SetManual(size_t index, int percent) noexcept {
        if (context == nullptr || index >= channels.size()) {
            return false;
        }
        AmdFanChannel& ch = channels[index];
        const int clamped = ClampPercent(percent);
        // Prefer Overdrive5 for percentage duty control when supported (OverdriveN's
        // target/min fan speed fields are RPM on most adapters).
        if (ch.supportsOd5 && od5Set != nullptr) {
            Od5FanSpeedValue val{};
            val.size = static_cast<int>(sizeof(val));
            val.speedType = kSpeedTypePercent;
            val.fanSpeed = clamped;
            if (od5Set(context, ch.adapterIndex, 0, &val) == kAdlOk) {
                ch.modified = true;
                return true;
            }
        }
        if (ch.supportsOdN && odNGet != nullptr && odNSet != nullptr) {
            OdNFanControl fc{};
            if (odNGet(context, ch.adapterIndex, &fc) == kAdlOk) {
                fc.mode = 3;  // ADLODNControlType::ODNControlType_Manual
                fc.currentFanSpeedMode = kSpeedTypePercent;
                fc.targetFanSpeed = clamped;
                if (odNSet(context, ch.adapterIndex, &fc) == kAdlOk) {
                    ch.modified = true;
                    return true;
                }
            }
        }
        return false;
    }

    bool SetAuto(size_t index) noexcept {
        if (context == nullptr || index >= channels.size()) {
            return false;
        }
        AmdFanChannel& ch = channels[index];
        bool ok = false;
        if (ch.supportsOd5 && od5Default != nullptr) {
            ok = (od5Default(context, ch.adapterIndex, 0) == kAdlOk);
        }
        if (!ok && ch.supportsOdN && odNGet != nullptr && odNSet != nullptr) {
            OdNFanControl fc{};
            if (odNGet(context, ch.adapterIndex, &fc) == kAdlOk) {
                fc.mode = 2;  // ADLODNControlType::ODNControlType_Auto
                ok = (odNSet(context, ch.adapterIndex, &fc) == kAdlOk);
            }
        }
        if (ok) {
            ch.modified = false;
        }
        return ok;
    }
};

// ---- 3. Laptop OEM WMI Backend (ASUS, Lenovo, Alienware/Dell, HP, Acer) ----

struct ScopedBstr {
    explicit ScopedBstr(const wchar_t* text) noexcept : value(SysAllocString(text)) {}
    ~ScopedBstr() { SysFreeString(value); }
    ScopedBstr(const ScopedBstr&) = delete;
    ScopedBstr& operator=(const ScopedBstr&) = delete;
    BSTR value = nullptr;
};

void ApplyWmiBlanket(IUnknown* proxy) noexcept {
    if (proxy != nullptr) {
        CoSetProxyBlanket(proxy, RPC_C_AUTHN_WINNT, RPC_C_AUTHZ_NONE, nullptr,
            RPC_C_AUTHN_LEVEL_CALL, RPC_C_IMP_LEVEL_IMPERSONATE, nullptr, EOAC_NONE);
    }
}

ComPtr<IWbemServices> ConnectWmiNamespace(const wchar_t* path) {
    ComPtr<IWbemLocator> locator;
    if (FAILED(CoCreateInstance(CLSID_WbemLocator, nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(&locator)))) {
        return nullptr;
    }
    ScopedBstr ns(path);
    ComPtr<IWbemServices> services;
    if (FAILED(locator->ConnectServer(ns.value, nullptr, nullptr, nullptr,
            WBEM_FLAG_CONNECT_USE_MAX_WAIT, nullptr, nullptr, &services))) {
        return nullptr;
    }
    ApplyWmiBlanket(services.Get());
    return services;
}

bool FirstWmiInstancePath(IWbemServices* services, const wchar_t* className, std::wstring& outPath) {
    outPath.clear();
    if (services == nullptr) {
        return false;
    }
    const std::wstring query = std::wstring(L"SELECT __RELPATH FROM ") + className;
    ScopedBstr lang(L"WQL");
    ScopedBstr q(query.c_str());
    ComPtr<IEnumWbemClassObject> rows;
    if (FAILED(services->ExecQuery(lang.value, q.value,
            WBEM_FLAG_FORWARD_ONLY | WBEM_FLAG_RETURN_IMMEDIATELY, nullptr, &rows)) || !rows) {
        return false;
    }
    ApplyWmiBlanket(rows.Get());
    ComPtr<IWbemClassObject> row;
    ULONG returned = 0;
    if (FAILED(rows->Next(static_cast<LONG>(kWmiTimeoutMs), 1, &row, &returned)) || returned == 0 || !row) {
        return false;
    }
    VARIANT rel{};
    VariantInit(&rel);
    if (SUCCEEDED(row->Get(L"__RELPATH", 0, &rel, nullptr, nullptr)) && rel.vt == VT_BSTR &&
        rel.bstrVal != nullptr) {
        outPath = rel.bstrVal;
    }
    VariantClear(&rel);
    return !outPath.empty();
}

struct LaptopWmiChannel {
    FanBackendKind backend = FanBackendKind::Unknown;
    uint32_t deviceId = 0;   // ASUS DSTS/DEVS device ID or vendor fan index
    uint32_t curveDevId = 0; // ASUS custom curve DEVS ID (0x110024 / 0x110025)
    int lastSetPct = -1;
    bool controllable = false;
    bool modified = false;
    FanTempSource tempSource = FanTempSource::Cpu;
    std::wstring id;
    std::wstring name;
};

// Cached WMI method prototype + BSTRs so steady-state polls only run
// SpawnInstance + ExecMethod (eliminating GetObject + GetMethod + 3x SysAllocString).
struct CachedWmiMethod {
    BSTR instPath = nullptr;
    BSTR methodName = nullptr;
    ComPtr<IWbemClassObject> inDef;

    ~CachedWmiMethod() { Reset(); }

    void Reset() noexcept {
        inDef.Reset();
        if (instPath != nullptr) {
            SysFreeString(instPath);
            instPath = nullptr;
        }
        if (methodName != nullptr) {
            SysFreeString(methodName);
            methodName = nullptr;
        }
    }

    bool Init(IWbemServices* services, const wchar_t* className, const std::wstring& path,
        const wchar_t* method) noexcept {
        Reset();
        if (services == nullptr || path.empty()) {
            return false;
        }
        ComPtr<IWbemClassObject> cls;
        ScopedBstr clsBstr(className);
        if (FAILED(services->GetObject(clsBstr.value, 0, nullptr, &cls, nullptr)) || !cls) {
            return false;
        }
        methodName = SysAllocString(method);
        instPath = SysAllocString(path.c_str());
        if (methodName == nullptr || instPath == nullptr ||
            FAILED(cls->GetMethod(methodName, 0, &inDef, nullptr))) {
            Reset();
            return false;
        }
        return true;
    }
};

struct LaptopWmiBackend {
    ComPtr<IWbemServices> rootWmi;
    std::wstring asusInstancePath;
    std::wstring lenovoFanPath;
    std::wstring lenovoGameZonePath;
    std::wstring awccPath;
    std::wstring acerPath;
    CachedWmiMethod cachedAsusDsts;
    CachedWmiMethod cachedAsusDevs;
    CachedWmiMethod cachedLenovoGet;
    CachedWmiMethod cachedAwccInfo;
    std::vector<LaptopWmiChannel> channels;

    ~LaptopWmiBackend() { Close(); }

    void RestoreAll() noexcept {
        for (size_t i = 0; i < channels.size(); ++i) {
            if (channels[i].modified) {
                SetAuto(i);
            }
        }
    }

    void Close() noexcept {
        RestoreAll();
        channels.clear();
        cachedAsusDsts.Reset();
        cachedAsusDevs.Reset();
        cachedLenovoGet.Reset();
        cachedAwccInfo.Reset();
        asusInstancePath.clear();
        lenovoFanPath.clear();
        lenovoGameZonePath.clear();
        awccPath.clear();
        acerPath.clear();
        rootWmi.Reset();
    }

    bool CallAsusDsts(uint32_t deviceId, uint32_t& outValue) const {
        if (!rootWmi || !cachedAsusDsts.inDef) {
            return false;
        }
        ComPtr<IWbemClassObject> inParams;
        if (FAILED(cachedAsusDsts.inDef->SpawnInstance(0, &inParams)) || !inParams) {
            return false;
        }
        VARIANT arg{};
        VariantInit(&arg);
        arg.vt = VT_I4;
        arg.lVal = static_cast<LONG>(deviceId);
        inParams->Put(L"Device_ID", 0, &arg, 0);

        ComPtr<IWbemClassObject> outParams;
        const HRESULT hr = rootWmi->ExecMethod(cachedAsusDsts.instPath, cachedAsusDsts.methodName,
            0, nullptr, inParams.Get(), &outParams, nullptr);
        if (FAILED(hr) || !outParams) {
            return false;
        }
        VARIANT ret{};
        VariantInit(&ret);
        bool ok = false;
        if (SUCCEEDED(outParams->Get(L"device_status", 0, &ret, nullptr, nullptr)) &&
            (ret.vt == VT_I4 || ret.vt == VT_UI4)) {
            outValue = static_cast<uint32_t>(ret.ulVal);
            ok = true;
        }
        VariantClear(&ret);
        return ok;
    }

    bool CallAsusDevs(uint32_t deviceId, uint32_t controlStatus) const {
        if (!rootWmi || !cachedAsusDevs.inDef) {
            return false;
        }
        ComPtr<IWbemClassObject> inParams;
        if (FAILED(cachedAsusDevs.inDef->SpawnInstance(0, &inParams)) || !inParams) {
            return false;
        }
        VARIANT idArg{};
        VariantInit(&idArg);
        idArg.vt = VT_I4;
        idArg.lVal = static_cast<LONG>(deviceId);
        inParams->Put(L"Device_ID", 0, &idArg, 0);

        VARIANT valArg{};
        VariantInit(&valArg);
        valArg.vt = VT_I4;
        valArg.lVal = static_cast<LONG>(controlStatus);
        inParams->Put(L"Control_status", 0, &valArg, 0);

        ComPtr<IWbemClassObject> outParams;
        return SUCCEEDED(rootWmi->ExecMethod(cachedAsusDevs.instPath, cachedAsusDevs.methodName,
            0, nullptr, inParams.Get(), &outParams, nullptr));
    }

    bool CallCachedUInt32Method(const CachedWmiMethod& method, const wchar_t* inParamName,
        uint32_t inVal, const wchar_t* outParamName, uint32_t& outVal) const {
        if (!rootWmi || method.instPath == nullptr || method.methodName == nullptr) {
            return false;
        }
        ComPtr<IWbemClassObject> inParams;
        if (method.inDef && inParamName != nullptr) {
            if (FAILED(method.inDef->SpawnInstance(0, &inParams)) || !inParams) {
                return false;
            }
            VARIANT v{};
            VariantInit(&v);
            v.vt = VT_I4;
            v.lVal = static_cast<LONG>(inVal);
            inParams->Put(inParamName, 0, &v, 0);
        }
        ComPtr<IWbemClassObject> outParams;
        if (FAILED(rootWmi->ExecMethod(method.instPath, method.methodName, 0, nullptr,
                inParams.Get(), &outParams, nullptr))) {
            return false;
        }
        if (outParamName != nullptr && outParams) {
            VARIANT ret{};
            VariantInit(&ret);
            bool ok = false;
            if (SUCCEEDED(outParams->Get(outParamName, 0, &ret, nullptr, nullptr))) {
                VARIANT conv{};
                VariantInit(&conv);
                if (SUCCEEDED(VariantChangeType(&conv, &ret, 0, VT_UI4))) {
                    outVal = conv.ulVal;
                    ok = true;
                }
                VariantClear(&conv);
            }
            VariantClear(&ret);
            return ok;
        }
        return true;
    }

    bool CallWmiUInt32Method(const wchar_t* className, const std::wstring& instPath,
        const wchar_t* methodName, const wchar_t* inParamName, uint32_t inVal,
        const wchar_t* outParamName, uint32_t& outVal) const {
        if (!rootWmi || instPath.empty()) {
            return false;
        }
        ComPtr<IWbemClassObject> cls;
        ScopedBstr clsBstr(className);
        if (FAILED(rootWmi->GetObject(clsBstr.value, 0, nullptr, &cls, nullptr)) || !cls) {
            return false;
        }
        ComPtr<IWbemClassObject> inDef;
        ScopedBstr mBstr(methodName);
        if (FAILED(cls->GetMethod(mBstr.value, 0, &inDef, nullptr))) {
            return false;
        }
        ComPtr<IWbemClassObject> inParams;
        if (inDef && inParamName != nullptr) {
            if (FAILED(inDef->SpawnInstance(0, &inParams)) || !inParams) {
                return false;
            }
            VARIANT v{};
            VariantInit(&v);
            v.vt = VT_I4;
            v.lVal = static_cast<LONG>(inVal);
            inParams->Put(inParamName, 0, &v, 0);
        }
        ScopedBstr pBstr(instPath.c_str());
        ComPtr<IWbemClassObject> outParams;
        if (FAILED(rootWmi->ExecMethod(pBstr.value, mBstr.value, 0, nullptr,
                inParams.Get(), &outParams, nullptr))) {
            return false;
        }
        if (outParamName != nullptr && outParams) {
            VARIANT ret{};
            VariantInit(&ret);
            bool ok = false;
            if (SUCCEEDED(outParams->Get(outParamName, 0, &ret, nullptr, nullptr))) {
                VARIANT conv{};
                VariantInit(&conv);
                if (SUCCEEDED(VariantChangeType(&conv, &ret, 0, VT_UI4))) {
                    outVal = conv.ulVal;
                    ok = true;
                }
                VariantClear(&conv);
            }
            VariantClear(&ret);
            return ok;
        }
        return true;
    }

    void Discover() {
        Close();
        rootWmi = ConnectWmiNamespace(L"ROOT\\WMI");
        if (!rootWmi) {
            return;
        }

        // 1) ASUS ROG / TUF / ZenBook / VivoBook (AsusAtkWmi_WMNB)
        if (FirstWmiInstancePath(rootWmi.Get(), L"AsusAtkWmi_WMNB", asusInstancePath) &&
            cachedAsusDsts.Init(rootWmi.Get(), L"AsusAtkWmi_WMNB", asusInstancePath, L"DSTS")) {
            cachedAsusDevs.Init(rootWmi.Get(), L"AsusAtkWmi_WMNB", asusInstancePath, L"DEVS");
            struct AsusProbe {
                uint32_t rpmId;
                uint32_t curveId;
                const wchar_t* suffix;
                const wchar_t* label;
                FanTempSource source;
            };
            constexpr AsusProbe kProbes[] = {
                {0x00110013U, 0x00110024U, L"cpu", L"ASUS CPU Fan", FanTempSource::Cpu},
                {0x00110014U, 0x00110025U, L"gpu", L"ASUS GPU Fan", FanTempSource::Gpu},
                {0x00110031U, 0x00110032U, L"mid", L"ASUS Mid Fan", FanTempSource::MaxCpuGpu},
            };
            for (const AsusProbe& probe : kProbes) {
                uint32_t raw = 0;
                if (CallAsusDsts(probe.rpmId, raw) && (raw & 0x10000U) != 0U) {
                    LaptopWmiChannel ch;
                    ch.backend = FanBackendKind::LaptopAsusWmi;
                    ch.deviceId = probe.rpmId;
                    ch.curveDevId = probe.curveId;
                    ch.controllable = true;
                    ch.tempSource = probe.source;
                    ch.id = std::wstring(L"asus:") + probe.suffix;
                    ch.name = probe.label;
                    channels.push_back(std::move(ch));
                }
            }
            if (!channels.empty()) {
                return;
            }
        }

        // 2) Lenovo Legion / IdeaPad (LENOVO_FAN_METHOD / LENOVO_GAMEZONE_DATA)
        if (FirstWmiInstancePath(rootWmi.Get(), L"LENOVO_FAN_METHOD", lenovoFanPath) &&
            cachedLenovoGet.Init(rootWmi.Get(), L"LENOVO_FAN_METHOD", lenovoFanPath,
                L"Fan_GetCurrentFanSpeed")) {
            for (uint32_t fanId = 1; fanId <= 2; ++fanId) {
                uint32_t rpm = 0;
                if (CallCachedUInt32Method(cachedLenovoGet, L"FanID", fanId,
                        L"CurrentFanSpeed", rpm)) {
                    LaptopWmiChannel ch;
                    ch.backend = FanBackendKind::LaptopLenovoWmi;
                    ch.deviceId = fanId;
                    ch.controllable = true;
                    ch.tempSource = fanId == 1 ? FanTempSource::Cpu : FanTempSource::Gpu;
                    ch.id = L"lenovo:" + std::to_wstring(fanId);
                    ch.name = fanId == 1 ? L"Lenovo CPU Fan" : L"Lenovo GPU Fan";
                    channels.push_back(std::move(ch));
                }
            }
            if (!channels.empty()) {
                return;
            }
        }
        if (FirstWmiInstancePath(rootWmi.Get(), L"LENOVO_GAMEZONE_DATA", lenovoGameZonePath)) {
            uint32_t mode = 0;
            if (CallWmiUInt32Method(L"LENOVO_GAMEZONE_DATA", lenovoGameZonePath,
                    L"GetSmartFanMode", nullptr, 0, L"Data", mode)) {
                LaptopWmiChannel ch;
                ch.backend = FanBackendKind::LaptopLenovoWmi;
                ch.deviceId = 0;
                ch.controllable = true;
                ch.tempSource = FanTempSource::MaxCpuGpu;
                ch.id = L"lenovo:thermal";
                ch.name = L"Lenovo Thermal Fan";
                channels.push_back(std::move(ch));
                return;
            }
        }

        // 3) Dell Alienware / G-Series (AWCCWmiMethodFunction)
        if (FirstWmiInstancePath(rootWmi.Get(), L"AWCCWmiMethodFunction", awccPath) &&
            cachedAwccInfo.Init(rootWmi.Get(), L"AWCCWmiMethodFunction", awccPath,
                L"Thermal_Information")) {
            // Standard AWCC fan sensor IDs 0x32 (CPU) and 0x33 (GPU) via Thermal_Information(arg = (id << 8) | 0x05).
            constexpr uint32_t kAwccFans[2] = {0x32U, 0x33U};
            for (int i = 0; i < 2; ++i) {
                uint32_t rpm = 0;
                const uint32_t arg = (kAwccFans[i] << 8U) | 0x05U;
                if (CallCachedUInt32Method(cachedAwccInfo, L"arg2", arg, L"argr", rpm) &&
                    rpm != 0xFFFFFFFFU && rpm <= 12000U) {
                    LaptopWmiChannel ch;
                    ch.backend = FanBackendKind::LaptopAlienwareWmi;
                    ch.deviceId = kAwccFans[i];
                    ch.controllable = true;
                    ch.tempSource = i == 0 ? FanTempSource::Cpu : FanTempSource::Gpu;
                    ch.id = L"awcc:" + std::to_wstring(i);
                    ch.name = i == 0 ? L"Alienware CPU Fan" : L"Alienware GPU Fan";
                    channels.push_back(std::move(ch));
                }
            }
            if (!channels.empty()) {
                return;
            }
        }

        // 4) Acer Predator / Nitro (AcerGamingSystem / WMID_Gaming)
        if (FirstWmiInstancePath(rootWmi.Get(), L"AcerGamingSystem", acerPath)) {
            LaptopWmiChannel cpu;
            cpu.backend = FanBackendKind::LaptopAcerWmi;
            cpu.deviceId = 1;  // CPU fan
            cpu.controllable = true;
            cpu.tempSource = FanTempSource::Cpu;
            cpu.id = L"acer:cpu";
            cpu.name = L"Acer CPU Fan";
            channels.push_back(std::move(cpu));

            LaptopWmiChannel gpu;
            gpu.backend = FanBackendKind::LaptopAcerWmi;
            gpu.deviceId = 4;  // GPU fan
            gpu.controllable = true;
            gpu.tempSource = FanTempSource::Gpu;
            gpu.id = L"acer:gpu";
            gpu.name = L"Acer GPU Fan";
            channels.push_back(std::move(gpu));
            return;
        }
    }

    void PollChannel(size_t index, int& rpmOut, int& pctOut) const {
        rpmOut = -1;
        pctOut = -1;
        if (index >= channels.size()) {
            return;
        }
        const LaptopWmiChannel& ch = channels[index];
        pctOut = ch.lastSetPct;
        switch (ch.backend) {
        case FanBackendKind::LaptopAsusWmi: {
            uint32_t raw = 0;
            if (CallAsusDsts(ch.deviceId, raw)) {
                const uint32_t val = raw & 0xFFFFU;
                // ASUS reports RPM in 100-RPM units on most ROG/TUF BIOSes (e.g. 24 = 2400 RPM)
                // or direct RPM when >= 200.
                if (val > 0U && val < 200U) {
                    rpmOut = static_cast<int>(val * 100U);
                } else if (val >= 200U && val <= 15000U) {
                    rpmOut = static_cast<int>(val);
                } else {
                    rpmOut = 0;
                }
            }
            break;
        }
        case FanBackendKind::LaptopLenovoWmi:
            if (cachedLenovoGet.instPath != nullptr && ch.deviceId > 0) {
                uint32_t rpm = 0;
                if (CallCachedUInt32Method(cachedLenovoGet, L"FanID", ch.deviceId,
                        L"CurrentFanSpeed", rpm) && rpm <= 15000U) {
                    rpmOut = static_cast<int>(rpm);
                }
            }
            break;
        case FanBackendKind::LaptopAlienwareWmi: {
            uint32_t rpm = 0;
            const uint32_t arg = (ch.deviceId << 8U) | 0x05U;
            if (CallCachedUInt32Method(cachedAwccInfo, L"arg2", arg, L"argr", rpm) &&
                rpm <= 15000U) {
                rpmOut = static_cast<int>(rpm);
            }
            break;
        }
        default:
            break;
        }
    }

    bool SetManual(size_t index, int percent) {
        if (index >= channels.size()) {
            return false;
        }
        LaptopWmiChannel& ch = channels[index];
        const int clamped = ClampPercent(percent);
        bool ok = false;
        switch (ch.backend) {
        case FanBackendKind::LaptopAsusWmi: {
            // Map continuous percentage to ASUS thermal throttle policy:
            // <= 35% Silent (2), 36..74% Balanced (0), >= 75% Turbo (1).
            const uint32_t policy = clamped >= 75 ? 1U : (clamped <= 35 ? 2U : 0U);
            ok = CallAsusDevs(0x00120075U, policy);
            break;
        }
        case FanBackendKind::LaptopLenovoWmi:
            if (!lenovoFanPath.empty() && ch.deviceId > 0) {
                uint32_t ignored = 0;
                const uint32_t level = static_cast<uint32_t>(std::clamp(clamped * 10 / 100, 0, 10));
                ok = CallWmiUInt32Method(L"LENOVO_FAN_METHOD", lenovoFanPath,
                    L"Fan_SetCurrentFanSpeed", L"CurrentFanSpeed", level, nullptr, ignored);
            } else if (!lenovoGameZonePath.empty()) {
                uint32_t ignored = 0;
                const uint32_t mode = clamped >= 75 ? 3U : (clamped <= 35 ? 1U : 2U);
                ok = CallWmiUInt32Method(L"LENOVO_GAMEZONE_DATA", lenovoGameZonePath,
                    L"SetSmartFanMode", L"Data", mode, nullptr, ignored);
            }
            break;
        case FanBackendKind::LaptopAlienwareWmi: {
            // Switch AWCC thermal profile to manual (0xA0) then apply fan boost %.
            uint32_t ignored = 0;
            const uint32_t boostArg = (static_cast<uint32_t>(clamped) << 16U) |
                (ch.deviceId << 8U) | 0x02U;
            ok = CallWmiUInt32Method(L"AWCCWmiMethodFunction", awccPath,
                L"Thermal_Control", L"arg2", boostArg, L"argr", ignored);
            break;
        }
        case FanBackendKind::LaptopAcerWmi: {
            uint32_t ignored = 0;
            const uint32_t arg = (static_cast<uint32_t>(clamped) << 8U) | ch.deviceId;
            ok = CallWmiUInt32Method(L"AcerGamingSystem", acerPath,
                L"SetGamingFanSpeed", L"gmInput", arg, nullptr, ignored);
            break;
        }
        default:
            break;
        }
        if (ok) {
            ch.lastSetPct = clamped;
            ch.modified = true;
        }
        return ok;
    }

    bool SetAuto(size_t index) {
        if (index >= channels.size()) {
            return false;
        }
        LaptopWmiChannel& ch = channels[index];
        bool ok = false;
        switch (ch.backend) {
        case FanBackendKind::LaptopAsusWmi:
            ok = CallAsusDevs(0x00120075U, 0U);  // Balanced/Auto
            break;
        case FanBackendKind::LaptopLenovoWmi:
            if (!lenovoGameZonePath.empty()) {
                uint32_t ignored = 0;
                ok = CallWmiUInt32Method(L"LENOVO_GAMEZONE_DATA", lenovoGameZonePath,
                    L"SetSmartFanMode", L"Data", 2U, nullptr, ignored);
            } else {
                ok = true;
            }
            break;
        case FanBackendKind::LaptopAlienwareWmi: {
            uint32_t ignored = 0;
            // Balanced Auto thermal mode (0xA0 -> 0x00 auto).
            ok = CallWmiUInt32Method(L"AWCCWmiMethodFunction", awccPath,
                L"Thermal_Control", L"arg2", 0x0000A001U, L"argr", ignored);
            break;
        }
        case FanBackendKind::LaptopAcerWmi: {
            uint32_t ignored = 0;
            ok = CallWmiUInt32Method(L"AcerGamingSystem", acerPath,
                L"SetGamingFanBehavior", L"gmInput", 0x00000001U, nullptr, ignored);
            break;
        }
        default:
            break;
        }
        ch.lastSetPct = -1;
        ch.modified = false;
        return ok;
    }
};

// ---- 4. Elevated Hardware Backend (PawnIO Super I/O + Dell SMM + ACPI EC) --
// Runs either directly in-process (if Dock.exe is elevated) or inside the
// existing Dock.exe --cpu-sensor elevated task over a same-user named pipe.

struct ElevatedFanDescriptor {
    FanBackendKind backend = FanBackendKind::Unknown;
    FanTempSource tempSource = FanTempSource::Cpu;
    int channelIndex = 0;       // Super I/O / EC / SMM channel index
    int rpm = -1;
    int dutyPct = -1;
    bool controllable = false;
    bool modified = false;
    uint8_t savedModeByte = 0;
    uint8_t savedPwmByte = 0;
    bool hasSavedMode = false;
    std::wstring id;
    std::wstring name;
};

struct ElevatedHardwareController {
    PawnIoSession lpcIo;
    PawnIoSession acpiEc;
    PawnIoSession dellSmm;
    mutable CachedNamedMutex isaMutex;
    mutable CachedNamedMutex ecMutex;
    mutable int activeNuvotonBank = -1;

    SuperIoChipSpec sioSpec{};
    uint16_t sioBaseAddr = 0;
    LaptopEcProfile ecProfile{};
    bool dellAutoDisabled = false;
    bool accessDenied = false;
    bool pawnIoMissing = false;
    std::wstring chipSummary;
    std::vector<ElevatedFanDescriptor> fans;

    ~ElevatedHardwareController() { Close(); }

    // --- LpcIO helpers ---
    bool LpcPioRead(uint16_t port, uint8_t& val) const noexcept {
        const uint64_t in = port;
        uint64_t out = 0;
        if (!lpcIo.Call("ioctl_pio_inb", &in, 1, &out, 1)) {
            return false;
        }
        val = static_cast<uint8_t>(out & 0xFFU);
        return true;
    }

    bool LpcPioWrite(uint16_t port, uint8_t val) const noexcept {
        const uint64_t in[2] = {port, val};
        return lpcIo.Call("ioctl_pio_outb", in, 2, nullptr, 0);
    }

    bool LpcSioRead8(uint8_t reg, uint8_t& val) const noexcept {
        const uint64_t in = reg;
        uint64_t out = 0;
        if (!lpcIo.Call("ioctl_superio_inb", &in, 1, &out, 1)) {
            return false;
        }
        val = static_cast<uint8_t>(out & 0xFFU);
        return true;
    }

    bool LpcSioRead16(uint8_t reg, uint16_t& val) const noexcept {
        const uint64_t in = reg;
        uint64_t out = 0;
        if (!lpcIo.Call("ioctl_superio_inw", &in, 1, &out, 1)) {
            return false;
        }
        val = static_cast<uint16_t>(out & 0xFFFFU);
        return true;
    }

    bool LpcSioWrite8(uint8_t reg, uint8_t val) const noexcept {
        const uint64_t in[2] = {reg, val};
        return lpcIo.Call("ioctl_superio_outb", in, 2, nullptr, 0);
    }

    bool HwmReadReg(uint8_t reg, uint8_t& val) const noexcept {
        if (!LpcPioWrite(static_cast<uint16_t>(sioBaseAddr + 5U), reg)) {
            return false;
        }
        return LpcPioRead(static_cast<uint16_t>(sioBaseAddr + 6U), val);
    }

    bool HwmWriteReg(uint8_t reg, uint8_t val) const noexcept {
        if (!LpcPioWrite(static_cast<uint16_t>(sioBaseAddr + 5U), reg)) {
            return false;
        }
        return LpcPioWrite(static_cast<uint16_t>(sioBaseAddr + 6U), val);
    }

    bool NuvotonSelectBank(uint8_t bank) const noexcept {
        if (activeNuvotonBank == static_cast<int>(bank)) {
            return true;
        }
        if (!HwmWriteReg(0x4EU, bank)) {
            activeNuvotonBank = -1;
            return false;
        }
        activeNuvotonBank = static_cast<int>(bank);
        return true;
    }

    bool NuvotonReadBanked(uint16_t bankReg, uint8_t& val) const noexcept {
        const uint8_t bank = static_cast<uint8_t>((bankReg >> 8U) & 0xFFU);
        const uint8_t reg = static_cast<uint8_t>(bankReg & 0xFFU);
        if (!NuvotonSelectBank(bank)) {
            return false;
        }
        return HwmReadReg(reg, val);
    }

    bool NuvotonWriteBanked(uint16_t bankReg, uint8_t val) const noexcept {
        const uint8_t bank = static_cast<uint8_t>((bankReg >> 8U) & 0xFFU);
        const uint8_t reg = static_cast<uint8_t>(bankReg & 0xFFU);
        if (!NuvotonSelectBank(bank)) {
            return false;
        }
        return HwmWriteReg(reg, val);
    }

    // --- ACPI EC helpers (ports 0x62 data / 0x66 status+command) ---
    bool EcWaitIbfClear() const noexcept {
        for (int i = 0; i < 200; ++i) {
            const uint64_t port = 0x66U;
            uint64_t status = 0;
            if (!acpiEc.Call("ioctl_pio_read", &port, 1, &status, 1)) {
                return false;
            }
            if ((status & 0x02U) == 0U) {
                return true;
            }
        }
        return false;
    }

    bool EcWaitObfSet() const noexcept {
        for (int i = 0; i < 200; ++i) {
            const uint64_t port = 0x66U;
            uint64_t status = 0;
            if (!acpiEc.Call("ioctl_pio_read", &port, 1, &status, 1)) {
                return false;
            }
            if ((status & 0x01U) != 0U) {
                return true;
            }
        }
        return false;
    }

    bool EcReadByte(uint8_t addr, uint8_t& val) const noexcept {
        ScopedBusMutexLock lock(ecMutex, L"Global\\Access_EC", 50);
        if (!lock.Ok() || !EcWaitIbfClear()) {
            return false;
        }
        const uint64_t cmd[2] = {0x66U, 0x80U};  // RD_EC
        if (!acpiEc.Call("ioctl_pio_write", cmd, 2, nullptr, 0) || !EcWaitIbfClear()) {
            return false;
        }
        const uint64_t reg[2] = {0x62U, addr};
        if (!acpiEc.Call("ioctl_pio_write", reg, 2, nullptr, 0) || !EcWaitObfSet()) {
            return false;
        }
        const uint64_t dataPort = 0x62U;
        uint64_t out = 0;
        if (!acpiEc.Call("ioctl_pio_read", &dataPort, 1, &out, 1)) {
            return false;
        }
        val = static_cast<uint8_t>(out & 0xFFU);
        return true;
    }

    bool EcWriteByte(uint8_t addr, uint8_t val) const noexcept {
        ScopedBusMutexLock lock(ecMutex, L"Global\\Access_EC", 50);
        if (!lock.Ok() || !EcWaitIbfClear()) {
            return false;
        }
        const uint64_t cmd[2] = {0x66U, 0x81U};  // WR_EC
        if (!acpiEc.Call("ioctl_pio_write", cmd, 2, nullptr, 0) || !EcWaitIbfClear()) {
            return false;
        }
        const uint64_t reg[2] = {0x62U, addr};
        if (!acpiEc.Call("ioctl_pio_write", reg, 2, nullptr, 0) || !EcWaitIbfClear()) {
            return false;
        }
        const uint64_t data[2] = {0x62U, val};
        return acpiEc.Call("ioctl_pio_write", data, 2, nullptr, 0);
    }

    // --- Dell SMM helper ---
    bool DellSmmCall(uint32_t eax, uint32_t ebx, uint32_t& outEax) const noexcept {
        const uint64_t in[6] = {eax, 0, 0, ebx, 0, 0};
        uint64_t out[6]{};
        if (!dellSmm.Call("ioctl_query_smm", in, 6, out, 6)) {
            return false;
        }
        outEax = static_cast<uint32_t>(out[0] & 0xFFFFFFFFU);
        return (outEax & 0xFFFFU) != 0xFFFFU;
    }

    void ProbeSuperIo() {
        if (!lpcIo.Load(HoverDockPawnIo::kLpcIoBin, HoverDockPawnIo::kLpcIoBinSize)) {
            accessDenied = accessDenied || lpcIo.accessDenied;
            pawnIoMissing = pawnIoMissing || lpcIo.deviceMissing;
            return;
        }
        ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 100);
        if (!isaLock.Ok()) {
            lpcIo.Close();
            return;
        }
        activeNuvotonBank = -1;

        for (uint64_t slot = 0; slot < 2; ++slot) {
            const uint16_t regPort = slot == 0 ? 0x2EU : 0x4EU;
            if (!lpcIo.Call("ioctl_select_slot", &slot, 1, nullptr, 0)) {
                continue;
            }
            // Try Winbond / Nuvoton / Fintek entry (0x87, 0x87)
            LpcPioWrite(regPort, 0x87U);
            LpcPioWrite(regPort, 0x87U);
            uint16_t chipId = 0;
            uint16_t vendorId = 0;
            if (LpcSioRead16(0x20U, chipId) && chipId != 0x0000U && chipId != 0xFFFFU) {
                SuperIoChipSpec spec = IdentifyNuvotonChip(chipId);
                if (spec.family == SuperIoFamily::None && LpcSioRead16(0x23U, vendorId)) {
                    spec = IdentifyFintekChip(chipId, vendorId);
                }
                if (spec.family != SuperIoFamily::None) {
                    uint16_t bar = 0;
                    if (LpcSioWrite8(0x07U, spec.hwmLdn) && LpcSioRead16(0x60U, bar) &&
                        bar >= 0x100U && bar != 0xFFFFU &&
                        lpcIo.Call("ioctl_find_bars", nullptr, 0, nullptr, 0)) {
                        LpcPioWrite(regPort, 0xAAU);  // exit extended config
                        sioSpec = spec;
                        sioBaseAddr = static_cast<uint16_t>(bar & 0xFFF8U);
                        chipSummary = spec.name;
                        PopulateSuperIoFans();
                        return;
                    }
                }
            }
            LpcPioWrite(regPort, 0xAAU);

            // Try ITE IT87xx/IT86xx entry sequence
            LpcPioWrite(regPort, 0x87U);
            LpcPioWrite(regPort, 0x01U);
            LpcPioWrite(regPort, 0x55U);
            LpcPioWrite(regPort, slot == 0 ? 0x55U : 0xAAU);
            if (LpcSioRead16(0x20U, chipId) && chipId != 0x0000U && chipId != 0xFFFFU) {
                const SuperIoChipSpec spec = IdentifyIteChip(chipId);
                if (spec.family != SuperIoFamily::None) {
                    uint16_t bar = 0;
                    if (LpcSioWrite8(0x07U, spec.hwmLdn) && LpcSioRead16(0x60U, bar) &&
                        bar >= 0x100U && bar != 0xFFFFU &&
                        lpcIo.Call("ioctl_find_bars", nullptr, 0, nullptr, 0)) {
                        LpcSioWrite8(0x02U, 0x02U);  // exit ITE config
                        sioSpec = spec;
                        sioBaseAddr = static_cast<uint16_t>(bar & 0xFFF8U);
                        chipSummary = spec.name;
                        PopulateSuperIoFans();
                        return;
                    }
                }
            }
            LpcSioWrite8(0x02U, 0x02U);
        }
        lpcIo.Close();
    }

    void PopulateSuperIoFans() {
        const FanBackendKind backend = sioSpec.family == SuperIoFamily::NuvotonNct677x
            ? FanBackendKind::SuperIoNuvoton
            : (sioSpec.family == SuperIoFamily::IteIt87xx
                ? FanBackendKind::SuperIoIte
                : FanBackendKind::SuperIoFintek);
        for (int ch = 0; ch < sioSpec.fanCount; ++ch) {
            int rpm = 0;
            int pct = -1;
            ReadSuperIoChannel(ch, rpm, pct);
            const bool controllable = ch < sioSpec.pwmCount;
            // Skip clearly dead / disconnected motherboard headers (0 RPM & 0% or unreadable)
            // unless it's one of the first 2 headers (CPU / Sys fan which may be in zero-RPM stop).
            if (rpm <= 0 && ch >= 2 && (!controllable || pct <= 0)) {
                continue;
            }
            ElevatedFanDescriptor desc;
            desc.backend = backend;
            desc.channelIndex = ch;
            desc.rpm = rpm;
            desc.dutyPct = pct;
            desc.controllable = controllable;
            desc.tempSource = (ch == 0 || ch == 1) ? FanTempSource::Cpu : FanTempSource::MaxCpuGpu;
            desc.id = L"sio:" + std::to_wstring(ch);
            if (sioSpec.family == SuperIoFamily::NuvotonNct677x) {
                desc.name = ch == 1 ? L"CPU Fan"
                    : (ch == 0 ? L"System Fan 1" : (L"Chassis Fan " + std::to_wstring(ch)));
            } else {
                desc.name = ch == 0 ? L"CPU Fan" : (L"System Fan " + std::to_wstring(ch));
            }
            fans.push_back(std::move(desc));
        }
    }

    void ReadSuperIoChannel(int ch, int& rpmOut, int& pctOut) const noexcept {
        rpmOut = 0;
        pctOut = -1;
        if (sioSpec.family == SuperIoFamily::NuvotonNct677x) {
            const NuvotonFanRegisters regs = NuvotonRegistersForChannel(ch, sioSpec.nct679xLayout);
            uint8_t hi = 0;
            uint8_t lo = 0;
            if (regs.rpmHigh != 0 && NuvotonReadBanked(regs.rpmHigh, hi) &&
                NuvotonReadBanked(regs.rpmLow, lo)) {
                rpmOut = DecodeNuvotonRpm(hi, lo);
            }
            uint8_t pwm = 0;
            if (regs.pwmRead != 0 && NuvotonReadBanked(regs.pwmRead, pwm)) {
                pctOut = PwmByteToPercent(pwm);
            }
        } else if (sioSpec.family == SuperIoFamily::IteIt87xx) {
            static constexpr uint8_t kIteTachLo[6] = {0x0DU, 0x0EU, 0x0FU, 0x80U, 0x82U, 0x4CU};
            static constexpr uint8_t kIteTachHi[6] = {0x18U, 0x19U, 0x1AU, 0x81U, 0x83U, 0x4DU};
            static constexpr uint8_t kItePwmVal[5] = {0x63U, 0x6BU, 0x73U, 0x7BU, 0xA3U};
            if (ch >= 0 && ch < 6) {
                uint8_t lo = 0;
                uint8_t hi = 0;
                if (HwmReadReg(kIteTachLo[ch], lo) && HwmReadReg(kIteTachHi[ch], hi)) {
                    rpmOut = DecodeIte16BitRpm(lo, hi);
                }
            }
            if (ch >= 0 && ch < 5) {
                uint8_t pwm = 0;
                if (HwmReadReg(kItePwmVal[ch], pwm)) {
                    pctOut = PwmByteToPercent(pwm);
                }
            }
        } else if (sioSpec.family == SuperIoFamily::FintekF718xx) {
            static constexpr uint8_t kFintekTach[4] = {0xA0U, 0xB0U, 0xC0U, 0xD0U};
            static constexpr uint8_t kFintekPwm[4] = {0xA3U, 0xB3U, 0xC3U, 0xD3U};
            if (ch >= 0 && ch < 4) {
                uint8_t hi = 0;
                uint8_t lo = 0;
                if (HwmReadReg(kFintekTach[ch], hi) &&
                    HwmReadReg(static_cast<uint8_t>(kFintekTach[ch] + 1U), lo)) {
                    rpmOut = DecodeFintekRpm(hi, lo);
                }
                uint8_t pwm = 0;
                if (HwmReadReg(kFintekPwm[ch], pwm)) {
                    pctOut = PwmByteToPercent(pwm);
                }
            }
        }
    }

    void ProbeDellSmm() {
        if (!dellSmm.Load(HoverDockPawnIo::kDellSmmBin, HoverDockPawnIo::kDellSmmBinSize)) {
            accessDenied = accessDenied || dellSmm.accessDenied;
            pawnIoMissing = pawnIoMissing || dellSmm.deviceMissing;
            return;
        }
        // DellSMM.bin refuses to load on non-Dell firmware, so reaching here means verified Dell BIOS.
        for (uint32_t fan = 0; fan < 3; ++fan) {
            uint32_t rpm = 0;
            if (!DellSmmCall(0x02A3U, fan, rpm)) {
                continue;
            }
            ElevatedFanDescriptor desc;
            desc.backend = FanBackendKind::LaptopDellSmm;
            desc.channelIndex = static_cast<int>(fan);
            desc.rpm = rpm <= 15000U ? static_cast<int>(rpm) : 0;
            desc.controllable = true;
            desc.tempSource = fan == 0 ? FanTempSource::Cpu : FanTempSource::Gpu;
            desc.id = L"dell_smm:" + std::to_wstring(fan);
            desc.name = fan == 0 ? L"Dell CPU Fan"
                : (fan == 1 ? L"Dell GPU Fan" : L"Dell Aux Fan");
            fans.push_back(std::move(desc));
        }
        if (!fans.empty() && chipSummary.empty()) {
            chipSummary = L"Dell SMM";
        }
    }

    static std::wstring ReadBiosRegValue(const wchar_t* name) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", 0,
                KEY_QUERY_VALUE, &key) != ERROR_SUCCESS) {
            return {};
        }
        wchar_t buf[128]{};
        DWORD bytes = sizeof(buf);
        DWORD type = 0;
        std::wstring out;
        if (RegQueryValueExW(key, name, nullptr, &type, reinterpret_cast<BYTE*>(buf), &bytes) ==
                ERROR_SUCCESS &&
            type == REG_SZ) {
            buf[std::size(buf) - 1] = L'\0';
            out = buf;
        }
        RegCloseKey(key);
        return out;
    }

    void ProbeLaptopEc() {
        const std::wstring mfg = ReadBiosRegValue(L"SystemManufacturer");
        const std::wstring prod = ReadBiosRegValue(L"SystemProductName");
        const std::wstring fam = ReadBiosRegValue(L"SystemFamily");
        ecProfile = MatchLaptopEcProfile(mfg, prod, fam);
        if (ecProfile.kind == LaptopEcProfileKind::None) {
            return;
        }
        if (!acpiEc.Load(HoverDockPawnIo::kLpcAcpiEcBin, HoverDockPawnIo::kLpcAcpiEcBinSize)) {
            accessDenied = accessDenied || acpiEc.accessDenied;
            pawnIoMissing = pawnIoMissing || acpiEc.deviceMissing;
            return;
        }
        for (int i = 0; i < ecProfile.fanCount; ++i) {
            ElevatedFanDescriptor desc;
            desc.backend = FanBackendKind::LaptopAcpiEc;
            desc.channelIndex = i;
            desc.controllable = true;
            desc.tempSource = i == 0 ? FanTempSource::Cpu : FanTempSource::Gpu;
            desc.id = L"ec:" + std::to_wstring(i);
            if (ecProfile.kind == LaptopEcProfileKind::ThinkPad) {
                desc.name = L"ThinkPad Fan";
            } else {
                desc.name = i == 0 ? L"MSI CPU Fan" : L"MSI GPU Fan";
            }
            fans.push_back(std::move(desc));
        }
        if (chipSummary.empty()) {
            chipSummary = ecProfile.label;
        }
    }

    void Discover() {
        Close();
        ProbeSuperIo();
        if (fans.empty()) {
            ProbeDellSmm();
        }
        if (fans.empty()) {
            ProbeLaptopEc();
        }
    }

    void PollAll() noexcept {
        if (sioSpec.family != SuperIoFamily::None) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            if (isaLock.Ok()) {
                activeNuvotonBank = -1;
                if (sioSpec.family == SuperIoFamily::NuvotonNct677x) {
                    // Batch by bank: read all RPMs (bank 4/6) then all PWMs (bank 0)
                    // -> 2 bank writes total across all fans instead of 3 per fan.
                    for (ElevatedFanDescriptor& fan : fans) {
                        if (fan.backend != FanBackendKind::SuperIoNuvoton) {
                            continue;
                        }
                        const NuvotonFanRegisters regs =
                            NuvotonRegistersForChannel(fan.channelIndex, sioSpec.nct679xLayout);
                        uint8_t hi = 0;
                        uint8_t lo = 0;
                        if (regs.rpmHigh != 0 && NuvotonReadBanked(regs.rpmHigh, hi) &&
                            NuvotonReadBanked(regs.rpmLow, lo)) {
                            fan.rpm = DecodeNuvotonRpm(hi, lo);
                        } else {
                            fan.rpm = 0;
                        }
                    }
                    for (ElevatedFanDescriptor& fan : fans) {
                        if (fan.backend != FanBackendKind::SuperIoNuvoton) {
                            continue;
                        }
                        const NuvotonFanRegisters regs =
                            NuvotonRegistersForChannel(fan.channelIndex, sioSpec.nct679xLayout);
                        uint8_t pwm = 0;
                        if (regs.pwmRead != 0 && NuvotonReadBanked(regs.pwmRead, pwm)) {
                            fan.dutyPct = PwmByteToPercent(pwm);
                        }
                    }
                } else {
                    for (ElevatedFanDescriptor& fan : fans) {
                        if (fan.backend == FanBackendKind::SuperIoIte ||
                            fan.backend == FanBackendKind::SuperIoFintek) {
                            ReadSuperIoChannel(fan.channelIndex, fan.rpm, fan.dutyPct);
                        }
                    }
                }
            }
        }
        for (ElevatedFanDescriptor& fan : fans) {
            if (fan.backend == FanBackendKind::LaptopDellSmm) {
                uint32_t rpm = 0;
                if (DellSmmCall(0x02A3U, static_cast<uint32_t>(fan.channelIndex), rpm) && rpm <= 15000U) {
                    fan.rpm = static_cast<int>(rpm);
                }
            } else if (fan.backend == FanBackendKind::LaptopAcpiEc) {
                uint8_t b0 = 0;
                uint8_t b1 = 0;
                const uint8_t r0 = fan.channelIndex == 0 ? ecProfile.rpmReg0Lo : ecProfile.rpmReg1Lo;
                const uint8_t r1 = fan.channelIndex == 0 ? ecProfile.rpmReg0Hi : ecProfile.rpmReg1Hi;
                if (r0 != 0 && r1 != 0 && EcReadByte(r0, b0) && EcReadByte(r1, b1)) {
                    if (ecProfile.rpmIsPeriod) {
                        fan.rpm = DecodeMsiEcPeriodRpm(b0, b1);
                    } else {
                        const uint16_t raw = static_cast<uint16_t>((static_cast<uint16_t>(b1) << 8U) | b0);
                        fan.rpm = raw <= 15000U ? static_cast<int>(raw) : 0;
                    }
                }
            }
        }
    }

    bool SetManual(size_t index, int percent) noexcept {
        if (index >= fans.size()) {
            return false;
        }
        ElevatedFanDescriptor& fan = fans[index];
        if (!fan.controllable) {
            return false;
        }
        const int clamped = ClampPercent(percent);
        const uint8_t pwmByte = PercentToPwmByte(clamped);

        if (fan.backend == FanBackendKind::SuperIoNuvoton) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            if (!isaLock.Ok()) {
                return false;
            }
            activeNuvotonBank = -1;
            const NuvotonFanRegisters regs = NuvotonRegistersForChannel(fan.channelIndex, sioSpec.nct679xLayout);
            if (regs.pwmWrite == 0 || regs.pwmMode == 0) {
                return false;
            }
            if (!fan.hasSavedMode) {
                uint8_t mode = 0;
                uint8_t oldPwm = 0;
                if (NuvotonReadBanked(regs.pwmMode, mode)) {
                    fan.savedModeByte = mode;
                    if (NuvotonReadBanked(regs.pwmWrite, oldPwm)) {
                        fan.savedPwmByte = oldPwm;
                    }
                    fan.hasSavedMode = true;
                }
            }
            // Clear bits 7:4 (PWM output mode = Manual).
            const uint8_t manualMode = static_cast<uint8_t>(fan.savedModeByte & 0x0FU);
            if (NuvotonWriteBanked(regs.pwmMode, manualMode) &&
                NuvotonWriteBanked(regs.pwmWrite, pwmByte)) {
                fan.modified = true;
                fan.dutyPct = clamped;
                return true;
            }
            return false;
        }

        if (fan.backend == FanBackendKind::SuperIoIte) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            if (!isaLock.Ok()) {
                return false;
            }
            static constexpr uint8_t kIteCtrlReg[5] = {0x15U, 0x16U, 0x17U, 0x7FU, 0xA7U};
            static constexpr uint8_t kItePwmReg[5] = {0x63U, 0x6BU, 0x73U, 0x7BU, 0xA3U};
            if (fan.channelIndex < 0 || fan.channelIndex >= 5) {
                return false;
            }
            if (!fan.hasSavedMode) {
                uint8_t ctrl = 0;
                uint8_t oldPwm = 0;
                if (HwmReadReg(kIteCtrlReg[fan.channelIndex], ctrl)) {
                    fan.savedModeByte = ctrl;
                    HwmReadReg(kItePwmReg[fan.channelIndex], oldPwm);
                    fan.savedPwmByte = oldPwm;
                    fan.hasSavedMode = true;
                }
            }
            // Bit 7 = 0 selects software manual PWM mode on ITE SmartGuardian.
            const uint8_t manualCtrl = static_cast<uint8_t>(fan.savedModeByte & 0x7FU);
            if (HwmWriteReg(kIteCtrlReg[fan.channelIndex], manualCtrl) &&
                HwmWriteReg(kItePwmReg[fan.channelIndex], pwmByte)) {
                fan.modified = true;
                fan.dutyPct = clamped;
                return true;
            }
            return false;
        }

        if (fan.backend == FanBackendKind::SuperIoFintek) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            if (!isaLock.Ok()) {
                return false;
            }
            static constexpr uint8_t kFintekPwm[4] = {0xA3U, 0xB3U, 0xC3U, 0xD3U};
            if (fan.channelIndex < 0 || fan.channelIndex >= 4) {
                return false;
            }
            if (!fan.hasSavedMode) {
                uint8_t mode = 0;
                uint8_t oldPwm = 0;
                if (HwmReadReg(0x96U, mode)) {
                    fan.savedModeByte = mode;
                    HwmReadReg(kFintekPwm[fan.channelIndex], oldPwm);
                    fan.savedPwmByte = oldPwm;
                    fan.hasSavedMode = true;
                }
            }
            // Set manual duty mode bits for this channel in reg 0x96.
            const uint8_t shift = static_cast<uint8_t>(fan.channelIndex * 2);
            const uint8_t manualMode = static_cast<uint8_t>((fan.savedModeByte & ~(0x03U << shift)) |
                (0x03U << shift));
            if (HwmWriteReg(0x96U, manualMode) && HwmWriteReg(kFintekPwm[fan.channelIndex], pwmByte)) {
                fan.modified = true;
                fan.dutyPct = clamped;
                return true;
            }
            return false;
        }

        if (fan.backend == FanBackendKind::LaptopDellSmm) {
            if (!dellAutoDisabled) {
                uint32_t ignored = 0;
                DellSmmCall(0x30A3U, 0U, ignored);  // Disable BIOS fan control
                dellAutoDisabled = true;
            }
            const uint32_t level = clamped == 0 ? 0U : (clamped < 65 ? 1U : 2U);
            const uint32_t arg = static_cast<uint32_t>(fan.channelIndex) | (level << 8U);
            uint32_t ignored = 0;
            if (DellSmmCall(0x01A3U, arg, ignored)) {
                fan.modified = true;
                fan.dutyPct = clamped;
                return true;
            }
            return false;
        }

        if (fan.backend == FanBackendKind::LaptopAcpiEc) {
            if (ecProfile.kind == LaptopEcProfileKind::ThinkPad) {
                if (!fan.hasSavedMode) {
                    uint8_t orig = 0x80U;
                    EcReadByte(ecProfile.controlReg, orig);
                    fan.savedModeByte = orig;
                    fan.hasSavedMode = true;
                }
                if (EcWriteByte(ecProfile.controlReg, ThinkPadPercentToEcByte(clamped))) {
                    fan.modified = true;
                    fan.dutyPct = clamped;
                    return true;
                }
            } else if (ecProfile.kind == LaptopEcProfileKind::MsiModernGaming) {
                uint8_t reg98 = 0;
                if (EcReadByte(ecProfile.controlReg, reg98)) {
                    if (!fan.hasSavedMode) {
                        fan.savedModeByte = reg98;
                        fan.hasSavedMode = true;
                    }
                    // Bit 7 controls MSI Cooler Boost (max speed) vs BIOS curve.
                    const uint8_t next = clamped >= 80 ? static_cast<uint8_t>(reg98 | 0x80U)
                                                       : static_cast<uint8_t>(reg98 & 0x7FU);
                    if (EcWriteByte(ecProfile.controlReg, next)) {
                        fan.modified = true;
                        fan.dutyPct = clamped;
                        return true;
                    }
                }
            }
        }
        return false;
    }

    bool SetAuto(size_t index) noexcept {
        if (index >= fans.size()) {
            return false;
        }
        ElevatedFanDescriptor& fan = fans[index];
        if (!fan.modified) {
            return true;
        }
        if (fan.backend == FanBackendKind::SuperIoNuvoton && fan.hasSavedMode) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            if (isaLock.Ok()) {
                activeNuvotonBank = -1;
                const NuvotonFanRegisters regs =
                    NuvotonRegistersForChannel(fan.channelIndex, sioSpec.nct679xLayout);
                if (regs.pwmMode != 0) {
                    NuvotonWriteBanked(regs.pwmWrite, fan.savedPwmByte);
                    NuvotonWriteBanked(regs.pwmMode, fan.savedModeByte);
                }
            }
        } else if (fan.backend == FanBackendKind::SuperIoIte && fan.hasSavedMode) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            static constexpr uint8_t kIteCtrlReg[5] = {0x15U, 0x16U, 0x17U, 0x7FU, 0xA7U};
            static constexpr uint8_t kItePwmReg[5] = {0x63U, 0x6BU, 0x73U, 0x7BU, 0xA3U};
            if (isaLock.Ok() && fan.channelIndex >= 0 && fan.channelIndex < 5) {
                HwmWriteReg(kItePwmReg[fan.channelIndex], fan.savedPwmByte);
                HwmWriteReg(kIteCtrlReg[fan.channelIndex], fan.savedModeByte);
            }
        } else if (fan.backend == FanBackendKind::SuperIoFintek && fan.hasSavedMode) {
            ScopedBusMutexLock isaLock(isaMutex, L"Global\\Access_ISABUS.HTP.Method", 50);
            static constexpr uint8_t kFintekPwm[4] = {0xA3U, 0xB3U, 0xC3U, 0xD3U};
            if (isaLock.Ok() && fan.channelIndex >= 0 && fan.channelIndex < 4) {
                HwmWriteReg(kFintekPwm[fan.channelIndex], fan.savedPwmByte);
                HwmWriteReg(0x96U, fan.savedModeByte);
            }
        } else if (fan.backend == FanBackendKind::LaptopDellSmm) {
            fan.modified = false;
            bool anyLeft = false;
            for (const ElevatedFanDescriptor& other : fans) {
                if (other.backend == FanBackendKind::LaptopDellSmm && other.modified) {
                    anyLeft = true;
                    break;
                }
            }
            if (!anyLeft && dellAutoDisabled) {
                uint32_t ignored = 0;
                DellSmmCall(0x31A3U, 0U, ignored);  // Re-enable Dell BIOS auto control
                dellAutoDisabled = false;
            }
            return true;
        } else if (fan.backend == FanBackendKind::LaptopAcpiEc) {
            if (ecProfile.kind == LaptopEcProfileKind::ThinkPad) {
                EcWriteByte(ecProfile.controlReg, 0x80U);  // BIOS Auto
            } else if (ecProfile.kind == LaptopEcProfileKind::MsiModernGaming && fan.hasSavedMode) {
                EcWriteByte(ecProfile.controlReg, static_cast<uint8_t>(fan.savedModeByte & 0x7FU));
            }
        }
        fan.modified = false;
        return true;
    }

    void RestoreAll() noexcept {
        for (size_t i = 0; i < fans.size(); ++i) {
            SetAuto(i);
        }
    }

    void Close() noexcept {
        RestoreAll();
        fans.clear();
        sioSpec = {};
        sioBaseAddr = 0;
        ecProfile = {};
        dellAutoDisabled = false;
        chipSummary.clear();
        lpcIo.Close();
        acpiEc.Close();
        dellSmm.Close();
    }
};

// ---- Named-Pipe IPC between unelevated Dock.exe and elevated --cpu-sensor --
// Whitelisted commands ONLY: never exposes raw I/O ports over IPC.

enum class FanPipeCmd : uint32_t {
    Discover = 1,
    Poll = 2,
    SetDuty = 3,
    SetAuto = 4,
    RestoreAll = 5,
    Shutdown = 6,
    PurgeStandbyList = 7,
};

#pragma pack(push, 1)
struct FanPipeRequest {
    uint32_t magic = kFanPipeMagic;
    uint32_t version = kFanPipeVersion;
    uint32_t cmd = 0;
    int32_t fanIndex = -1;
    int32_t percent = 0;
};

struct FanPipeEntry {
    uint8_t backend = 0;
    uint8_t tempSource = 0;
    uint8_t controllable = 0;
    uint8_t reserved = 0;
    int32_t rpm = -1;
    int32_t dutyPct = -1;
    wchar_t id[32]{};
    wchar_t name[48]{};
};

struct FanPipeResponse {
    uint32_t magic = kFanPipeMagic;
    uint32_t version = kFanPipeVersion;
    int32_t status = 0;  // 0 = ok, 1 = accessDenied, 2 = pawnIoMissing, 3 = failed
    uint32_t count = 0;
    wchar_t summary[48]{};
    FanPipeEntry entries[kMaxFans]{};
};
#pragma pack(pop)

// Builds an explicit DACL granting pipe access ONLY to SYSTEM, Administrators,
// and the current token's user SID (never Everyone).
bool BuildCurrentUserPipeSecurity(SECURITY_ATTRIBUTES& sa, PSECURITY_DESCRIPTOR& outSd) {
    outSd = nullptr;
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    if (needed == 0) {
        CloseHandle(token);
        return false;
    }
    std::vector<unsigned char> buf(needed);
    if (!GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        CloseHandle(token);
        return false;
    }
    CloseHandle(token);
    const auto* user = reinterpret_cast<const TOKEN_USER*>(buf.data());
    LPWSTR sidStr = nullptr;
    if (!ConvertSidToStringSidW(user->User.Sid, &sidStr) || sidStr == nullptr) {
        return false;
    }
    std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;";
    sddl += sidStr;
    sddl += L")";
    LocalFree(sidStr);
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
            &outSd, nullptr)) {
        return false;
    }
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = outSd;
    sa.bInheritHandle = FALSE;
    return true;
}

struct ElevatedPipeServerState {
    std::atomic<bool> stop{false};
    std::atomic<bool> started{false};
    std::mutex hwMutex;
    ElevatedHardwareController hw;
    bool discovered = false;
};

ElevatedPipeServerState& PipeServerState() {
    static ElevatedPipeServerState* state = new ElevatedPipeServerState();
    return *state;
}

void FillPipeResponseFromHw(const ElevatedHardwareController& hw, FanPipeResponse& resp) {
    resp.magic = kFanPipeMagic;
    resp.version = kFanPipeVersion;
    resp.status = hw.accessDenied ? 1 : (hw.pawnIoMissing ? 2 : 0);
    wcsncpy_s(resp.summary, hw.chipSummary.c_str(), _TRUNCATE);
    const size_t n = std::min(hw.fans.size(), static_cast<size_t>(kMaxFans));
    resp.count = static_cast<uint32_t>(n);
    for (size_t i = 0; i < n; ++i) {
        const ElevatedFanDescriptor& src = hw.fans[i];
        FanPipeEntry& dst = resp.entries[i];
        dst.backend = static_cast<uint8_t>(src.backend);
        dst.tempSource = static_cast<uint8_t>(src.tempSource);
        dst.controllable = src.controllable ? 1U : 0U;
        dst.rpm = src.rpm;
        dst.dutyPct = src.dutyPct;
        wcsncpy_s(dst.id, src.id.c_str(), _TRUNCATE);
        wcsncpy_s(dst.name, src.name.c_str(), _TRUNCATE);
    }
}

void PipeServerLoop() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    ElevatedPipeServerState& st = PipeServerState();
    SECURITY_ATTRIBUTES sa{};
    PSECURITY_DESCRIPTOR sd = nullptr;
    const bool hasSec = BuildCurrentUserPipeSecurity(sa, sd);

    while (!st.stop.load(std::memory_order_acquire)) {
        HANDLE pipe = CreateNamedPipeW(kFanPipeName,
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_MESSAGE | PIPE_READMODE_MESSAGE | PIPE_WAIT,
            1, sizeof(FanPipeResponse), sizeof(FanPipeRequest), 1500,
            hasSec ? &sa : nullptr);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(2000);
            continue;
        }
        // Blocks with 0% CPU until the unelevated Dock connects.
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (connected && !st.stop.load(std::memory_order_acquire)) {
            FanPipeRequest req{};
            DWORD read = 0;
            if (ReadFile(pipe, &req, sizeof(req), &read, nullptr) && read == sizeof(req) &&
                req.magic == kFanPipeMagic && req.version == kFanPipeVersion) {
                FanPipeResponse resp{};
                std::lock_guard<std::mutex> lock(st.hwMutex);
                switch (static_cast<FanPipeCmd>(req.cmd)) {
                case FanPipeCmd::Discover:
                    st.hw.Discover();
                    st.discovered = true;
                    FillPipeResponseFromHw(st.hw, resp);
                    break;
                case FanPipeCmd::Poll:
                    if (!st.discovered) {
                        st.hw.Discover();
                        st.discovered = true;
                    } else {
                        st.hw.PollAll();
                    }
                    FillPipeResponseFromHw(st.hw, resp);
                    break;
                case FanPipeCmd::SetDuty:
                    if (st.discovered && req.fanIndex >= 0 &&
                        static_cast<size_t>(req.fanIndex) < st.hw.fans.size()) {
                        const bool ok = st.hw.SetManual(static_cast<size_t>(req.fanIndex),
                            ClampPercent(req.percent));
                        resp.status = ok ? 0 : 3;
                    } else {
                        resp.status = 3;
                    }
                    break;
                case FanPipeCmd::SetAuto:
                    if (st.discovered && req.fanIndex >= 0 &&
                        static_cast<size_t>(req.fanIndex) < st.hw.fans.size()) {
                        resp.status = st.hw.SetAuto(static_cast<size_t>(req.fanIndex)) ? 0 : 3;
                    } else {
                        resp.status = 3;
                    }
                    break;
                case FanPipeCmd::RestoreAll:
                    if (st.discovered) {
                        st.hw.RestoreAll();
                    }
                    resp.status = 0;
                    break;
                case FanPipeCmd::Shutdown:
                    if (st.discovered) {
                        st.hw.RestoreAll();
                    }
                    st.stop.store(true, std::memory_order_release);
                    resp.status = 0;
                    break;
                case FanPipeCmd::PurgeStandbyList: {
                    bool purged = false;
                    HANDLE token = nullptr;
                    if (OpenProcessToken(GetCurrentProcess(),
                            TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &token) != FALSE) {
                        LUID luid{};
                        if (LookupPrivilegeValueW(nullptr, SE_PROF_SINGLE_PROCESS_NAME,
                                &luid) != FALSE) {
                            TOKEN_PRIVILEGES tp{};
                            tp.PrivilegeCount = 1;
                            tp.Privileges[0].Luid = luid;
                            tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
                            AdjustTokenPrivileges(token, FALSE, &tp, sizeof(tp), nullptr, nullptr);
                            if (GetLastError() == ERROR_SUCCESS) {
                                using NtSetSystemInfoFn = LONG(NTAPI*)(ULONG, PVOID, ULONG);
                                const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
                                auto* fn = ntdll != nullptr
                                    ? reinterpret_cast<NtSetSystemInfoFn>(
                                          GetProcAddress(ntdll, "NtSetSystemInformation"))
                                    : nullptr;
                                if (fn != nullptr) {
                                    // SystemMemoryListInformation (80), MemoryPurgeStandbyList (4).
                                    constexpr ULONG kSystemMemoryListInformation = 80;
                                    int command = 4;
                                    purged = fn(kSystemMemoryListInformation, &command,
                                                 sizeof(command)) == 0;
                                }
                            }
                        }
                        CloseHandle(token);
                    }
                    resp.status = purged ? 0 : 3;
                    break;
                }
                default:
                    resp.status = 3;
                    break;
                }
                DWORD written = 0;
                WriteFile(pipe, &resp, sizeof(resp), &written, nullptr);
                FlushFileBuffers(pipe);
            }
        }
        DisconnectNamedPipe(pipe);
        CloseHandle(pipe);
        if (st.stop.load(std::memory_order_acquire)) {
            HANDLE shutdownEvent = OpenEventW(EVENT_MODIFY_STATE, FALSE,
                L"Local\\HoverDockCpuSensor.Shutdown");
            if (shutdownEvent != nullptr) {
                SetEvent(shutdownEvent);
                CloseHandle(shutdownEvent);
            }
        }
    }
    if (sd != nullptr) {
        LocalFree(sd);
    }
}

bool SendElevatedPipeRequest(const FanPipeRequest& req, FanPipeResponse& resp) noexcept {
    DWORD written = 0;
    if (CallNamedPipeW(kFanPipeName, const_cast<FanPipeRequest*>(&req), sizeof(req),
            &resp, sizeof(resp), &written, 400) != FALSE &&
        written == sizeof(resp) && resp.magic == kFanPipeMagic && resp.version == kFanPipeVersion) {
        return true;
    }
    return false;
}

// ---- Unified Fan Control Engine (single worker, 0% idle CPU) ---------------

struct ManagedFan {
    enum class OwnerKind : uint8_t {
        Nvidia,
        Amd,
        LaptopWmi,
        ElevatedInProcess,
        ElevatedPipe,
    };

    OwnerKind owner = OwnerKind::Nvidia;
    size_t ownerIndex = 0;
    FanChannelSnapshot snap;
    FanSlewState slew;
    // Identify-pulse state
    bool identifying = false;
    ULONGLONG identifyEndMs = 0;
    FanControlMode preIdentifyMode = FanControlMode::Auto;
    int preIdentifyManualPct = 50;
    std::vector<int> baselineRpms;
    std::vector<int> peakRpms;
};

struct FanEngineBridge {
    std::mutex mutex;
    std::condition_variable wake;
    HWND notifyHwnd = nullptr;
    UINT notifyMsg = 0;
    bool homeTileVisible = false;
    bool fansPageOpen = false;
    bool started = false;
    bool shutdownRequested = false;
    bool rescanRequested = false;
    bool configDirty = false;
    std::vector<SavedFanRule> savedRules;
    FanControlSnapshot published;

    // Queued UI commands (processed immediately on the worker thread).
    struct PendingCmd {
        enum class Kind : uint8_t { SetChannel, SetAll, ToggleIdentify, SetCurve, ResetCurve };
        Kind kind = Kind::SetAll;
        int index = -1;
        FanControlMode mode = FanControlMode::Auto;
        int manualPercent = -1;
        FanCurveArray curve = kCurveBalanced;
        bool isCustom = true;
    };
    std::vector<PendingCmd> commands;
};

FanEngineBridge& EngineBridge() {
    static FanEngineBridge* bridge = new FanEngineBridge();
    return *bridge;
}

struct FanEngineWorker {
    NvidiaFanBackend nvidia;
    AmdFanBackend amd;
    LaptopWmiBackend laptopWmi;
    ElevatedHardwareController localElevated;
    bool useLocalElevated = false;
    bool usePipeElevated = false;
    bool elevatedAccessNeeded = false;
    bool pawnIoMissing = false;
    std::wstring elevatedSummary;
    std::wstring cachedSummarySource;
    std::wstring cachedStatusNote;
    bool rulesDirty = false;
    std::vector<ManagedFan> fans;

    void ApplyHardwareDuty(ManagedFan& fan, int percent) noexcept {
        const int clamped = ClampPercent(percent, fan.snap.minPercent, fan.snap.maxPercent);
        bool ok = false;
        switch (fan.owner) {
        case ManagedFan::OwnerKind::Nvidia:
            ok = nvidia.SetManual(fan.ownerIndex, clamped);
            break;
        case ManagedFan::OwnerKind::Amd:
            ok = amd.SetManual(fan.ownerIndex, clamped);
            break;
        case ManagedFan::OwnerKind::LaptopWmi:
            ok = laptopWmi.SetManual(fan.ownerIndex, clamped);
            break;
        case ManagedFan::OwnerKind::ElevatedInProcess:
            ok = localElevated.SetManual(fan.ownerIndex, clamped);
            break;
        case ManagedFan::OwnerKind::ElevatedPipe: {
            FanPipeRequest req{};
            req.cmd = static_cast<uint32_t>(FanPipeCmd::SetDuty);
            req.fanIndex = static_cast<int32_t>(fan.ownerIndex);
            req.percent = clamped;
            FanPipeResponse resp{};
            ok = SendElevatedPipeRequest(req, resp) && resp.status == 0;
            break;
        }
        }
        if (ok && fan.snap.currentPercent < 0) {
            fan.snap.currentPercent = clamped;
        }
    }

    void ApplyHardwareAuto(ManagedFan& fan) noexcept {
        fan.slew = {};
        switch (fan.owner) {
        case ManagedFan::OwnerKind::Nvidia:
            nvidia.SetAuto(fan.ownerIndex);
            break;
        case ManagedFan::OwnerKind::Amd:
            amd.SetAuto(fan.ownerIndex);
            break;
        case ManagedFan::OwnerKind::LaptopWmi:
            laptopWmi.SetAuto(fan.ownerIndex);
            break;
        case ManagedFan::OwnerKind::ElevatedInProcess:
            localElevated.SetAuto(fan.ownerIndex);
            break;
        case ManagedFan::OwnerKind::ElevatedPipe: {
            FanPipeRequest req{};
            req.cmd = static_cast<uint32_t>(FanPipeCmd::SetAuto);
            req.fanIndex = static_cast<int32_t>(fan.ownerIndex);
            FanPipeResponse resp{};
            SendElevatedPipeRequest(req, resp);
            break;
        }
        }
    }

    void RestoreAllToAuto() noexcept {
        for (ManagedFan& fan : fans) {
            fan.identifying = false;
            fan.snap.identifying = false;
            fan.slew = {};
        }
        nvidia.RestoreAll();
        amd.RestoreAll();
        laptopWmi.RestoreAll();
        if (useLocalElevated) {
            localElevated.RestoreAll();
        }
        if (usePipeElevated) {
            FanPipeRequest req{};
            req.cmd = static_cast<uint32_t>(FanPipeCmd::RestoreAll);
            FanPipeResponse resp{};
            SendElevatedPipeRequest(req, resp);
        }
    }

    void DiscoverAll(const std::vector<SavedFanRule>& savedRules) {
        RestoreAllToAuto();
        fans.clear();
        useLocalElevated = false;
        usePipeElevated = false;
        elevatedAccessNeeded = false;
        pawnIoMissing = false;
        elevatedSummary.clear();

        // 1) NVIDIA GPUs (desktop & laptop dGPU, unelevated)
        nvidia.Discover();
        for (size_t i = 0; i < nvidia.channels.size() && fans.size() < kMaxFans; ++i) {
            ManagedFan mf;
            mf.owner = ManagedFan::OwnerKind::Nvidia;
            mf.ownerIndex = i;
            mf.snap.id = nvidia.channels[i].id;
            mf.snap.name = nvidia.channels[i].name;
            mf.snap.backend = nvidia.channels[i].useNvmlOnly
                ? FanBackendKind::NvidiaNvml
                : FanBackendKind::NvidiaNvapi;
            mf.snap.tempSource = FanTempSource::Gpu;
            mf.snap.minPercent = nvidia.channels[i].minPct;
            mf.snap.maxPercent = nvidia.channels[i].maxPct;
            mf.snap.controllable = nvidia.IsControllable(i);
            fans.push_back(std::move(mf));
        }

        // 2) AMD GPUs (desktop & laptop dGPU, unelevated)
        amd.Discover();
        for (size_t i = 0; i < amd.channels.size() && fans.size() < kMaxFans; ++i) {
            ManagedFan mf;
            mf.owner = ManagedFan::OwnerKind::Amd;
            mf.ownerIndex = i;
            mf.snap.id = amd.channels[i].id;
            mf.snap.name = amd.channels[i].name;
            mf.snap.backend = FanBackendKind::AmdAdl;
            mf.snap.tempSource = FanTempSource::Gpu;
            mf.snap.controllable = amd.channels[i].supportsOdN || amd.channels[i].supportsOd5;
            fans.push_back(std::move(mf));
        }

        // 3) Laptop OEM WMI (ASUS, Lenovo, Alienware, Acer)
        laptopWmi.Discover();
        for (size_t i = 0; i < laptopWmi.channels.size() && fans.size() < kMaxFans; ++i) {
            ManagedFan mf;
            mf.owner = ManagedFan::OwnerKind::LaptopWmi;
            mf.ownerIndex = i;
            mf.snap.id = laptopWmi.channels[i].id;
            mf.snap.name = laptopWmi.channels[i].name;
            mf.snap.backend = laptopWmi.channels[i].backend;
            mf.snap.tempSource = laptopWmi.channels[i].tempSource;
            mf.snap.controllable = laptopWmi.channels[i].controllable;
            fans.push_back(std::move(mf));
        }

        // 4) Desktop Super I/O + Dell SMM + Laptop ACPI EC via PawnIO
        if (IsProcessElevated()) {
            localElevated.Discover();
            useLocalElevated = !localElevated.fans.empty();
            elevatedAccessNeeded = localElevated.accessDenied;
            pawnIoMissing = localElevated.pawnIoMissing;
            elevatedSummary = localElevated.chipSummary;
            for (size_t i = 0; i < localElevated.fans.size() && fans.size() < kMaxFans; ++i) {
                const ElevatedFanDescriptor& src = localElevated.fans[i];
                ManagedFan mf;
                mf.owner = ManagedFan::OwnerKind::ElevatedInProcess;
                mf.ownerIndex = i;
                mf.snap.id = src.id;
                mf.snap.name = src.name;
                mf.snap.backend = src.backend;
                mf.snap.tempSource = src.tempSource;
                mf.snap.rpm = src.rpm;
                mf.snap.currentPercent = src.dutyPct;
                mf.snap.controllable = src.controllable;
                fans.push_back(std::move(mf));
            }
        } else {
            FanPipeRequest req{};
            req.cmd = static_cast<uint32_t>(FanPipeCmd::Discover);
            FanPipeResponse resp{};
            bool pipeConnected = SendElevatedPipeRequest(req, resp);
            if (!pipeConnected && TryStartCpuSensorTask()) {
                // The elevated task exists (e.g. stopped during an in-place
                // update) and was just launched; give it a moment to bind its pipe.
                for (int attempt = 0; attempt < 10 && !pipeConnected; ++attempt) {
                    {
                        std::lock_guard<std::mutex> lock(EngineBridge().mutex);
                        if (EngineBridge().shutdownRequested) {
                            break;
                        }
                    }
                    Sleep(250);
                    pipeConnected = SendElevatedPipeRequest(req, resp);
                }
            }
            if (pipeConnected) {
                usePipeElevated = resp.count > 0;
                elevatedAccessNeeded = (resp.status == 1);
                pawnIoMissing = (resp.status == 2);
                resp.summary[std::size(resp.summary) - 1] = L'\0';
                elevatedSummary = resp.summary;
                const uint32_t n = std::min(resp.count, static_cast<uint32_t>(kMaxFans));
                for (uint32_t i = 0; i < n && fans.size() < kMaxFans; ++i) {
                    const FanPipeEntry& e = resp.entries[i];
                    ManagedFan mf;
                    mf.owner = ManagedFan::OwnerKind::ElevatedPipe;
                    mf.ownerIndex = i;
                    mf.snap.id = e.id;
                    mf.snap.name = e.name;
                    mf.snap.backend = static_cast<FanBackendKind>(e.backend);
                    mf.snap.tempSource = static_cast<FanTempSource>(e.tempSource);
                    mf.snap.rpm = e.rpm;
                    mf.snap.currentPercent = e.dutyPct;
                    mf.snap.controllable = e.controllable != 0U;
                    fans.push_back(std::move(mf));
                }
            } else {
                // Pipe isn't running yet: check if PawnIO device exists so we know whether to
                // offer enabling the elevated helper for desktop/EC fan control.
                HANDLE probe = CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO",
                    GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                    FILE_ATTRIBUTE_NORMAL, nullptr);
                if (probe != INVALID_HANDLE_VALUE) {
                    CloseHandle(probe);
                    elevatedAccessNeeded = true;
                } else {
                    const DWORD err = GetLastError();
                    if (err == ERROR_ACCESS_DENIED || err == ERROR_PRIVILEGE_NOT_HELD) {
                        elevatedAccessNeeded = true;
                    } else {
                        pawnIoMissing = true;
                    }
                }
            }
        }

        // Apply saved rules from dock.ini
        for (ManagedFan& mf : fans) {
            for (const SavedFanRule& rule : savedRules) {
                if (rule.id == mf.snap.id) {
                    mf.snap.pairedTach = rule.pairedTach;
                    if (mf.snap.controllable) {
                        mf.snap.mode = rule.mode;
                        mf.snap.targetPercent = ClampPercent(rule.manualPercent,
                            mf.snap.minPercent, mf.snap.maxPercent);
                        if (rule.hasCustomCurve) {
                            mf.snap.customCurve = rule.customCurve;
                            NormalizeFanCurve(mf.snap.customCurve, mf.snap.minPercent, mf.snap.maxPercent);
                            mf.snap.hasCustomCurve = !IsDefaultBalancedCurve(mf.snap.customCurve);
                        }
                    }
                    break;
                }
            }
        }

        // Precompute static discovery summary & status note once (avoids per-tick
        // string/vector allocations in the steady-state poll loop).
        cachedSummarySource.clear();
        cachedStatusNote.clear();
        std::vector<std::wstring> sources;
        auto addSource = [&](const std::wstring& s) {
            if (!s.empty() && std::find(sources.begin(), sources.end(), s) == sources.end()) {
                sources.push_back(s);
            }
        };
        for (const ManagedFan& mf : fans) {
            addSource(BackendShortName(mf.snap.backend));
        }
        if (!elevatedSummary.empty()) {
            addSource(elevatedSummary);
        }
        for (size_t i = 0; i < sources.size(); ++i) {
            if (i > 0) {
                cachedSummarySource += L" \u00B7 ";
            }
            cachedSummarySource += sources[i];
        }
        if (fans.empty()) {
            if (elevatedAccessNeeded) {
                cachedStatusNote = L"Enable Motherboard / EC Access for desktop or laptop fans.";
            } else if (pawnIoMissing) {
                cachedStatusNote = L"No controllable GPU/WMI fans found. Install PawnIO for motherboard/EC fans.";
            } else {
                cachedStatusNote = L"No controllable fans detected on this machine.";
            }
        } else if (elevatedAccessNeeded && !useLocalElevated && !usePipeElevated) {
            cachedStatusNote = L"Enable Motherboard / EC Access to also detect case & CPU fans.";
        }
        rulesDirty = true;
    }

    void PollSensors() {
        if (!nvidia.channels.empty()) {
            nvidia.BeginPoll();
        }
        if (useLocalElevated) {
            localElevated.PollAll();
        }
        FanPipeResponse pipeResp{};
        bool havePipeResp = false;
        if (usePipeElevated) {
            FanPipeRequest req{};
            req.cmd = static_cast<uint32_t>(FanPipeCmd::Poll);
            havePipeResp = SendElevatedPipeRequest(req, pipeResp);
        }

        for (ManagedFan& fan : fans) {
            int rpm = -1;
            int pct = -1;
            switch (fan.owner) {
            case ManagedFan::OwnerKind::Nvidia:
                nvidia.PollChannel(fan.ownerIndex, rpm, pct);
                break;
            case ManagedFan::OwnerKind::Amd:
                amd.PollChannel(fan.ownerIndex, rpm, pct);
                break;
            case ManagedFan::OwnerKind::LaptopWmi:
                laptopWmi.PollChannel(fan.ownerIndex, rpm, pct);
                break;
            case ManagedFan::OwnerKind::ElevatedInProcess:
                if (fan.ownerIndex < localElevated.fans.size()) {
                    rpm = localElevated.fans[fan.ownerIndex].rpm;
                    pct = localElevated.fans[fan.ownerIndex].dutyPct;
                }
                break;
            case ManagedFan::OwnerKind::ElevatedPipe:
                if (havePipeResp && fan.ownerIndex < pipeResp.count) {
                    rpm = pipeResp.entries[fan.ownerIndex].rpm;
                    pct = pipeResp.entries[fan.ownerIndex].dutyPct;
                }
                break;
            }
            // If Super I/O fan identification paired this PWM with another tach channel,
            // read RPM from the paired channel while keeping this fan's duty readout.
            if (fan.snap.pairedTach >= 0 &&
                static_cast<size_t>(fan.snap.pairedTach) < fans.size() &&
                (fan.owner == ManagedFan::OwnerKind::ElevatedInProcess ||
                 fan.owner == ManagedFan::OwnerKind::ElevatedPipe)) {
                const ManagedFan& paired = fans[static_cast<size_t>(fan.snap.pairedTach)];
                if (paired.owner == ManagedFan::OwnerKind::ElevatedInProcess &&
                    paired.ownerIndex < localElevated.fans.size()) {
                    rpm = localElevated.fans[paired.ownerIndex].rpm;
                } else if (paired.owner == ManagedFan::OwnerKind::ElevatedPipe &&
                           havePipeResp && paired.ownerIndex < pipeResp.count) {
                    rpm = pipeResp.entries[paired.ownerIndex].rpm;
                }
            }
            fan.snap.rpm = rpm;
            if (pct >= 0) {
                fan.snap.currentPercent = pct;
            }
        }
    }

    void StartIdentify(size_t index, ULONGLONG now) {
        if (index >= fans.size() || !fans[index].snap.controllable) {
            return;
        }
        // Cancel any other running identify first so only one fan spins up at a time.
        for (size_t i = 0; i < fans.size(); ++i) {
            if (fans[i].identifying) {
                FinishIdentify(i, false);
            }
        }
        ManagedFan& fan = fans[index];
        fan.preIdentifyMode = fan.snap.mode;
        fan.preIdentifyManualPct = fan.snap.targetPercent;
        fan.identifying = true;
        fan.snap.identifying = true;
        fan.snap.identifyDeltaRpm = 0;
        fan.identifyEndMs = now + kIdentifyDurationMs;
        fan.baselineRpms.resize(fans.size(), -1);
        fan.peakRpms.resize(fans.size(), -1);
        for (size_t i = 0; i < fans.size(); ++i) {
            fan.baselineRpms[i] = fans[i].snap.rpm;
            fan.peakRpms[i] = fans[i].snap.rpm;
        }
        ApplyHardwareDuty(fan, kIdentifyPulsePct);
    }

    void FinishIdentify(size_t index, bool commitPairing) {
        if (index >= fans.size() || !fans[index].identifying) {
            return;
        }
        ManagedFan& fan = fans[index];
        if (commitPairing) {
            const int matched = MatchIdentifiedTachometer(fan.baselineRpms, fan.peakRpms);
            if (matched >= 0 && static_cast<size_t>(matched) < fan.baselineRpms.size()) {
                const int base = std::max(0, fan.baselineRpms[static_cast<size_t>(matched)]);
                fan.snap.identifyDeltaRpm = std::max(0, fan.peakRpms[static_cast<size_t>(matched)] - base);
                if (static_cast<size_t>(matched) != index &&
                    (fan.owner == ManagedFan::OwnerKind::ElevatedInProcess ||
                     fan.owner == ManagedFan::OwnerKind::ElevatedPipe)) {
                    fan.snap.pairedTach = matched;
                    rulesDirty = true;
                }
            }
        }
        fan.identifying = false;
        fan.snap.identifying = false;
        fan.snap.mode = fan.preIdentifyMode;
        fan.snap.targetPercent = fan.preIdentifyManualPct;
        fan.slew = {};
        if (fan.snap.mode == FanControlMode::Auto) {
            ApplyHardwareAuto(fan);
        } else if (fan.snap.mode == FanControlMode::Manual) {
            ApplyHardwareDuty(fan, fan.snap.targetPercent);
        }
    }

    void StepControlLoop(ULONGLONG now, bool pageOpen) {
        bool anyCurve = false;
        for (const ManagedFan& fan : fans) {
            if (!fan.identifying && fan.snap.controllable &&
                (fan.snap.mode == FanControlMode::Quiet ||
                 fan.snap.mode == FanControlMode::Balanced ||
                 fan.snap.mode == FanControlMode::Performance)) {
                anyCurve = true;
                break;
            }
        }

        int cpuC = -1;
        int gpuC = -1;
        if (anyCurve || pageOpen) {
            SystemTempsReading temps{};
            const bool haveTemps = LatestSystemTemps(temps);
            if (!haveTemps || now - temps.stamp > 3000ULL) {
                // Keep HoverDock's shared SystemTemps worker alive WITHOUT overwriting
                // its Home-tile notification message target.
                RequestSystemTemps(nullptr, 0);
            }
            if (haveTemps) {
                cpuC = temps.cpuC;
                gpuC = temps.gpuC;
            }
        }

        for (size_t i = 0; i < fans.size(); ++i) {
            ManagedFan& fan = fans[i];
            if (anyCurve || pageOpen) {
                fan.snap.currentTempC = SelectControlTempC(fan.snap.tempSource, cpuC, gpuC);
            }
            if (fan.identifying) {
                for (size_t j = 0; j < fans.size() && j < fan.peakRpms.size(); ++j) {
                    if (fans[j].snap.rpm > fan.peakRpms[j]) {
                        fan.peakRpms[j] = fans[j].snap.rpm;
                    }
                }
                const int base = i < fan.baselineRpms.size() ? std::max(0, fan.baselineRpms[i]) : 0;
                const int peak = i < fan.peakRpms.size() ? std::max(0, fan.peakRpms[i]) : 0;
                fan.snap.identifyDeltaRpm = std::max(0, peak - base);
                if (now >= fan.identifyEndMs) {
                    FinishIdentify(i, true);
                }
                continue;
            }
            if (!fan.snap.controllable || fan.snap.mode == FanControlMode::Auto) {
                continue;
            }
            int desiredPct = fan.snap.targetPercent;
            bool emergency = false;
            if (fan.snap.mode != FanControlMode::Manual) {
                const int controlTemp = SelectControlTempC(fan.snap.tempSource, cpuC, gpuC);
                if (controlTemp < 0) {
                    continue;  // Wait for valid sensor reading rather than guessing
                }
                emergency = IsThermalEmergency(fan.snap.tempSource, cpuC, gpuC);
                desiredPct = EvaluateFanCurveForChannel(fan.snap.mode, fan.snap.hasCustomCurve,
                    fan.snap.customCurve, controlTemp, fan.snap.minPercent, fan.snap.maxPercent);
            }
            int nextPct = desiredPct;
            const bool write = ComputeNextFanPercent(desiredPct, emergency,
                fan.snap.minPercent, fan.snap.maxPercent,
                fan.snap.mode == FanControlMode::Manual ? 1 : kDefaultHysteresisPct,
                fan.snap.mode == FanControlMode::Manual ? 100 : kDefaultMaxStepUpPct,
                fan.snap.mode == FanControlMode::Manual ? 100 : kDefaultMaxStepDownPct,
                fan.slew, nextPct);
            if (write) {
                ApplyHardwareDuty(fan, nextPct);
            }
        }
    }

    // Zero-allocation steady-state publish: checks whether any field actually
    // changed against `dst` before mutating it (and updates fields in-place when
    // fan count/identity is unchanged, avoiding per-tick string/vector copies).
    bool SyncPublishedLocked(FanControlSnapshot& dst, ULONGLONG now) const {
        bool anyActive = false;
        bool anyIdentify = false;
        for (const ManagedFan& mf : fans) {
            if (mf.snap.mode != FanControlMode::Auto && mf.snap.controllable) {
                anyActive = true;
            }
            if (mf.identifying) {
                anyIdentify = true;
            }
        }

        bool changed = !dst.initialized || dst.scanning ||
            dst.anyActiveControl != anyActive ||
            dst.anyIdentifyActive != anyIdentify ||
            dst.needsElevatedHelper != elevatedAccessNeeded ||
            dst.pawnIoMissing != pawnIoMissing ||
            dst.fans.size() != fans.size() ||
            dst.summarySource != cachedSummarySource ||
            dst.statusNote != cachedStatusNote;

        if (!changed) {
            for (size_t i = 0; i < fans.size(); ++i) {
                if (dst.fans[i] != fans[i].snap) {
                    changed = true;
                    break;
                }
            }
        }
        dst.stamp = now;
        if (!changed) {
            return false;
        }
        dst.initialized = true;
        dst.scanning = false;
        dst.anyActiveControl = anyActive;
        dst.anyIdentifyActive = anyIdentify;
        dst.needsElevatedHelper = elevatedAccessNeeded;
        dst.pawnIoMissing = pawnIoMissing;
        if (dst.summarySource != cachedSummarySource) {
            dst.summarySource = cachedSummarySource;
        }
        if (dst.statusNote != cachedStatusNote) {
            dst.statusNote = cachedStatusNote;
        }
        if (dst.fans.size() != fans.size()) {
            dst.fans.resize(fans.size());
        }
        for (size_t i = 0; i < fans.size(); ++i) {
            const FanChannelSnapshot& src = fans[i].snap;
            FanChannelSnapshot& out = dst.fans[i];
            if (out.id != src.id) {
                out.id = src.id;
            }
            if (out.name != src.name) {
                out.name = src.name;
            }
            out.backend = src.backend;
            out.tempSource = src.tempSource;
            out.mode = src.mode;
            out.rpm = src.rpm;
            out.currentPercent = src.currentPercent;
            out.targetPercent = src.targetPercent;
            out.minPercent = src.minPercent;
            out.maxPercent = src.maxPercent;
            out.pairedTach = src.pairedTach;
            out.identifyDeltaRpm = src.identifyDeltaRpm;
            out.currentTempC = src.currentTempC;
            out.hasCustomCurve = src.hasCustomCurve;
            out.customCurve = src.customCurve;
            out.controllable = src.controllable;
            out.identifying = src.identifying;
        }
        return true;
    }

    std::vector<SavedFanRule> ExportRules() const {
        std::vector<SavedFanRule> rules;
        rules.reserve(fans.size());
        for (const ManagedFan& mf : fans) {
            SavedFanRule r;
            r.id = mf.snap.id;
            r.mode = mf.identifying ? mf.preIdentifyMode : mf.snap.mode;
            r.manualPercent = mf.identifying ? mf.preIdentifyManualPct : mf.snap.targetPercent;
            r.pairedTach = mf.snap.pairedTach;
            r.hasCustomCurve = mf.snap.hasCustomCurve;
            r.customCurve = mf.snap.customCurve;
            rules.push_back(std::move(r));
        }
        return rules;
    }
};

void FanWorkerMain() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    FanEngineBridge& bridge = EngineBridge();
    FanEngineWorker worker;
    bool discovered = false;

    for (;;) {
        bool doRescan = false;
        bool homeVisible = false;
        bool pageOpen = false;
        HWND notifyHwnd = nullptr;
        UINT notifyMsg = 0;
        std::vector<FanEngineBridge::PendingCmd> cmds;
        std::vector<SavedFanRule> initialRules;

        {
            std::unique_lock<std::mutex> lock(bridge.mutex);
            if (bridge.shutdownRequested) {
                break;
            }
            const bool anyActive = bridge.published.anyActiveControl;
            const bool anyIdentify = bridge.published.anyIdentifyActive;
            const uint32_t intervalMs = discovered
                ? DesiredFanPollIntervalMs(bridge.fansPageOpen, bridge.homeTileVisible,
                      anyActive, anyIdentify)
                : 1U;
            if (intervalMs == 0U && bridge.commands.empty() && !bridge.rescanRequested) {
                // Zero-CPU park when panel is closed and every fan is on BIOS Auto.
                bridge.wake.wait(lock, [&] {
                    return bridge.shutdownRequested || bridge.rescanRequested ||
                        !bridge.commands.empty() || bridge.homeTileVisible || bridge.fansPageOpen;
                });
                if (bridge.shutdownRequested) {
                    break;
                }
            }
            doRescan = !discovered || bridge.rescanRequested;
            bridge.rescanRequested = false;
            homeVisible = bridge.homeTileVisible;
            pageOpen = bridge.fansPageOpen;
            notifyHwnd = bridge.notifyHwnd;
            notifyMsg = bridge.notifyMsg;
            cmds.swap(bridge.commands);
            if (doRescan) {
                initialRules = bridge.savedRules;
            }
        }

        const ULONGLONG now = GetTickCount64();
        if (doRescan) {
            {
                std::lock_guard<std::mutex> lock(bridge.mutex);
                bridge.published.scanning = true;
            }
            if (notifyHwnd != nullptr && notifyMsg != 0) {
                PostMessageW(notifyHwnd, notifyMsg, 0, 0);
            }
            worker.DiscoverAll(initialRules);
            discovered = true;
        }

        // Apply queued UI commands immediately.
        for (const auto& cmd : cmds) {
            switch (cmd.kind) {
            case FanEngineBridge::PendingCmd::Kind::SetChannel:
                if (cmd.index >= 0 && static_cast<size_t>(cmd.index) < worker.fans.size()) {
                    ManagedFan& fan = worker.fans[static_cast<size_t>(cmd.index)];
                    if (!fan.snap.controllable) {
                        break;
                    }
                    if (fan.identifying) {
                        worker.FinishIdentify(static_cast<size_t>(cmd.index), false);
                    }
                    fan.snap.mode = cmd.mode;
                    if (cmd.manualPercent >= 0) {
                        fan.snap.targetPercent = ClampPercent(cmd.manualPercent,
                            fan.snap.minPercent, fan.snap.maxPercent);
                    }
                    fan.slew = {};
                    if (cmd.mode == FanControlMode::Auto) {
                        worker.ApplyHardwareAuto(fan);
                    } else if (cmd.mode == FanControlMode::Manual) {
                        worker.ApplyHardwareDuty(fan, fan.snap.targetPercent);
                    }
                    worker.rulesDirty = true;
                }
                break;
            case FanEngineBridge::PendingCmd::Kind::SetAll:
                for (size_t i = 0; i < worker.fans.size(); ++i) {
                    ManagedFan& fan = worker.fans[i];
                    if (!fan.snap.controllable) {
                        continue;
                    }
                    if (fan.identifying) {
                        worker.FinishIdentify(i, false);
                    }
                    fan.snap.mode = cmd.mode;
                    fan.slew = {};
                    if (cmd.mode == FanControlMode::Auto) {
                        worker.ApplyHardwareAuto(fan);
                    }
                }
                worker.rulesDirty = true;
                break;
            case FanEngineBridge::PendingCmd::Kind::ToggleIdentify:
                if (cmd.index >= 0 && static_cast<size_t>(cmd.index) < worker.fans.size()) {
                    if (worker.fans[static_cast<size_t>(cmd.index)].identifying) {
                        worker.FinishIdentify(static_cast<size_t>(cmd.index), false);
                    } else {
                        worker.StartIdentify(static_cast<size_t>(cmd.index), now);
                    }
                }
                break;
            case FanEngineBridge::PendingCmd::Kind::SetCurve:
                if (cmd.index >= 0 && static_cast<size_t>(cmd.index) < worker.fans.size()) {
                    ManagedFan& fan = worker.fans[static_cast<size_t>(cmd.index)];
                    if (!fan.snap.controllable) {
                        break;
                    }
                    FanCurveArray normalized = cmd.curve;
                    NormalizeFanCurve(normalized, fan.snap.minPercent, fan.snap.maxPercent);
                    fan.snap.customCurve = normalized;
                    fan.snap.hasCustomCurve = cmd.isCustom && !IsDefaultBalancedCurve(normalized);
                    fan.slew = {};
                    worker.rulesDirty = true;
                }
                break;
            case FanEngineBridge::PendingCmd::Kind::ResetCurve:
                if (cmd.index >= 0 && static_cast<size_t>(cmd.index) < worker.fans.size()) {
                    ManagedFan& fan = worker.fans[static_cast<size_t>(cmd.index)];
                    if (!fan.snap.controllable) {
                        break;
                    }
                    fan.snap.customCurve = kCurveBalanced;
                    fan.snap.hasCustomCurve = false;
                    fan.slew = {};
                    worker.rulesDirty = true;
                }
                break;
            }
        }

        worker.PollSensors();
        worker.StepControlLoop(now, pageOpen);
        std::vector<SavedFanRule> exported;
        const bool updateRules = worker.rulesDirty;
        if (updateRules) {
            exported = worker.ExportRules();
            worker.rulesDirty = false;
        }

        bool notify = false;
        uint32_t sleepMs = 0;
        {
            std::lock_guard<std::mutex> lock(bridge.mutex);
            notify = worker.SyncPublishedLocked(bridge.published, now);
            if (updateRules) {
                bridge.savedRules = std::move(exported);
            }
            sleepMs = DesiredFanPollIntervalMs(bridge.fansPageOpen, bridge.homeTileVisible,
                bridge.published.anyActiveControl, bridge.published.anyIdentifyActive);
            notifyHwnd = bridge.notifyHwnd;
            notifyMsg = bridge.notifyMsg;
        }

        if (notify && notifyHwnd != nullptr && notifyMsg != 0) {
            PostMessageW(notifyHwnd, notifyMsg, 0, 0);
        }

        if (sleepMs > 0U) {
            std::unique_lock<std::mutex> lock(bridge.mutex);
            bridge.wake.wait_for(lock, std::chrono::milliseconds(sleepMs), [&] {
                return bridge.shutdownRequested || bridge.rescanRequested || !bridge.commands.empty() ||
                    (bridge.fansPageOpen != pageOpen) || (bridge.homeTileVisible != homeVisible);
            });
            if (bridge.shutdownRequested) {
                break;
            }
        }
    }

    worker.RestoreAllToAuto();
    if (SUCCEEDED(comHr)) {
        CoUninitialize();
    }
}

void EnsureFanWorkerStartedLocked(FanEngineBridge& bridge) {
    if (!bridge.started && !bridge.shutdownRequested) {
        bridge.started = true;
        std::thread(FanWorkerMain).detach();
    }
}

}  // namespace

void LoadFanControlConfig(const std::wstring& serializedRules) {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    bridge.savedRules = ParseFanRules(serializedRules);
}

std::wstring ExportFanControlConfig() {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    return FormatFanRules(bridge.savedRules);
}

void UpdateFanControlActivity(HWND notifyHwnd, UINT notifyMsg, bool homeTileVisible,
    bool fansPageOpen) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    if (notifyHwnd != nullptr) {
        bridge.notifyHwnd = notifyHwnd;
        bridge.notifyMsg = notifyMsg;
    }
    const bool changed = (bridge.homeTileVisible != homeTileVisible) ||
        (bridge.fansPageOpen != fansPageOpen);
    bridge.homeTileVisible = homeTileVisible;
    bridge.fansPageOpen = fansPageOpen;
    if (homeTileVisible || fansPageOpen) {
        EnsureFanWorkerStartedLocked(bridge);
    }
    if (changed) {
        bridge.wake.notify_one();
    }
}

bool LatestFanControlSnapshot(FanControlSnapshot& out) {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    if (!bridge.published.initialized && !bridge.published.scanning) {
        return false;
    }
    out = bridge.published;
    return true;
}

void TriggerFanRescan() noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    bridge.rescanRequested = true;
    bridge.wake.notify_one();
}

void SetFanChannelMode(int fanIndex, FanControlMode mode, int manualPercent) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    bridge.commands.push_back({FanEngineBridge::PendingCmd::Kind::SetChannel, fanIndex, mode,
        manualPercent});
    // Optimistically update the cached snapshot for snappy slider/button feedback.
    if (fanIndex >= 0 && static_cast<size_t>(fanIndex) < bridge.published.fans.size()) {
        FanChannelSnapshot& ch = bridge.published.fans[static_cast<size_t>(fanIndex)];
        if (ch.controllable) {
            ch.mode = mode;
            if (manualPercent >= 0) {
                ch.targetPercent = ClampPercent(manualPercent, ch.minPercent, ch.maxPercent);
                if (mode == FanControlMode::Manual) {
                    ch.currentPercent = ch.targetPercent;
                }
            }
        }
    }
    bridge.wake.notify_one();
}

void SetAllFansMode(FanControlMode mode) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    bridge.commands.push_back({FanEngineBridge::PendingCmd::Kind::SetAll, -1, mode, -1});
    for (FanChannelSnapshot& ch : bridge.published.fans) {
        if (ch.controllable) {
            ch.mode = mode;
        }
    }
    bridge.wake.notify_one();
}

void SetFanChannelCurve(int fanIndex, const FanCurveArray& curve, bool isCustom) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    FanEngineBridge::PendingCmd cmd{};
    cmd.kind = FanEngineBridge::PendingCmd::Kind::SetCurve;
    cmd.index = fanIndex;
    cmd.curve = curve;
    cmd.isCustom = isCustom;
    bridge.commands.push_back(cmd);
    if (fanIndex >= 0 && static_cast<size_t>(fanIndex) < bridge.published.fans.size()) {
        FanChannelSnapshot& ch = bridge.published.fans[static_cast<size_t>(fanIndex)];
        if (ch.controllable) {
            FanCurveArray normalized = curve;
            NormalizeFanCurve(normalized, ch.minPercent, ch.maxPercent);
            ch.customCurve = normalized;
            ch.hasCustomCurve = isCustom && !IsDefaultBalancedCurve(normalized);
        }
    }
    bridge.wake.notify_one();
}

void ResetFanChannelCurve(int fanIndex) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    FanEngineBridge::PendingCmd cmd{};
    cmd.kind = FanEngineBridge::PendingCmd::Kind::ResetCurve;
    cmd.index = fanIndex;
    bridge.commands.push_back(cmd);
    if (fanIndex >= 0 && static_cast<size_t>(fanIndex) < bridge.published.fans.size()) {
        FanChannelSnapshot& ch = bridge.published.fans[static_cast<size_t>(fanIndex)];
        if (ch.controllable) {
            ch.customCurve = kCurveBalanced;
            ch.hasCustomCurve = false;
        }
    }
    bridge.wake.notify_one();
}

void ToggleFanIdentify(int fanIndex) noexcept {
    FanEngineBridge& bridge = EngineBridge();
    std::lock_guard<std::mutex> lock(bridge.mutex);
    EnsureFanWorkerStartedLocked(bridge);
    bridge.commands.push_back({FanEngineBridge::PendingCmd::Kind::ToggleIdentify, fanIndex,
        FanControlMode::Auto, -1});
    bridge.wake.notify_one();
}

void RequestFanElevatedHelperInstall() noexcept {
    wchar_t module[MAX_PATH]{};
    const DWORD n = GetModuleFileNameW(nullptr, module, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) {
        return;
    }
    ShellExecuteW(nullptr, L"open", module, L"--install-cpu-sensor", nullptr, SW_SHOWNORMAL);
}

void ShutdownFanControl() noexcept {
    FanEngineBridge& bridge = EngineBridge();
    bool wasStarted = false;
    {
        std::lock_guard<std::mutex> lock(bridge.mutex);
        wasStarted = bridge.started;
        bridge.shutdownRequested = true;
        bridge.homeTileVisible = false;
        bridge.fansPageOpen = false;
    }
    bridge.wake.notify_all();
    if (wasStarted) {
        // Give the worker a brief window to hand every fan cleanly back to BIOS Auto.
        Sleep(120);
    }
}

void StartElevatedFanPipeServer() noexcept {
    ElevatedPipeServerState& st = PipeServerState();
    bool expected = false;
    if (st.started.compare_exchange_strong(expected, true)) {
        std::thread(PipeServerLoop).detach();
    }
}

void StopElevatedFanPipeServer() noexcept {
    ElevatedPipeServerState& st = PipeServerState();
    st.stop.store(true, std::memory_order_release);
    std::lock_guard<std::mutex> lock(st.hwMutex);
    if (st.discovered) {
        st.hw.RestoreAll();
    }
}

bool RequestElevatedFanPipeShutdown() noexcept {
    FanPipeRequest req{};
    req.cmd = static_cast<uint32_t>(FanPipeCmd::Shutdown);
    FanPipeResponse resp{};
    return SendElevatedPipeRequest(req, resp) && resp.status == 0;
}

bool TryActivateFanBoost(FanBoostSavedState& saved) noexcept {
    saved = {};
    try {
        FanControlSnapshot snap{};
        if (!LatestFanControlSnapshot(snap) || !snap.initialized || snap.fans.empty()) {
            return false;
        }
        bool anyChanged = false;
        for (size_t i = 0; i < snap.fans.size(); ++i) {
            const FanChannelSnapshot& ch = snap.fans[i];
            if (!ShouldBoostFanChannel(ch.mode, ch.controllable, ch.hasCustomCurve)) {
                continue;
            }
            saved.channels.push_back({static_cast<int>(i), ch.mode, ch.targetPercent});
            SetFanChannelMode(static_cast<int>(i), FanControlMode::Performance);
            anyChanged = true;
        }
        saved.active = anyChanged;
        return anyChanged;
    } catch (...) {
        return false;
    }
}

void RestoreFanBoost(const FanBoostSavedState& saved) noexcept {
    if (!saved.active || saved.channels.empty()) {
        return;
    }
    try {
        for (const SavedFanChannelMode& ch : saved.channels) {
            SetFanChannelMode(ch.index, ch.mode,
                ch.mode == FanControlMode::Manual ? ch.targetPercent : -1);
        }
    } catch (...) {
    }
}

bool RequestElevatedStandbyListPurge() noexcept {
    FanPipeRequest req{};
    req.cmd = static_cast<uint32_t>(FanPipeCmd::PurgeStandbyList);
    FanPipeResponse resp{};
    return SendElevatedPipeRequest(req, resp) && resp.status == 0;
}
