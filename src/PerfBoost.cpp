#include "PerfBoost.h"
#include "PerfBoostPolicy.h"
#include "FanControl.h"

#include <Psapi.h>
#include <TlHelp32.h>
#include <WtsApi32.h>
#include <WinReg.h>
#include <ShlObj.h>
#include <ShObjIdl.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <powrprof.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace {

using namespace perf_boost_policy;

constexpr size_t kMaxCandidates = 40;
constexpr DWORD kCpuSampleDelayMs = 400;

// Ultimate Performance source GUID & Windows 11 Best Performance overlay GUID.
constexpr GUID kUltimatePowerSchemeSource = {
    0xe9a42b02, 0xd5df, 0x448d, {0xaa, 0x00, 0x03, 0xf1, 0x47, 0x49, 0xeb, 0x61}
};
constexpr GUID kBestPerformanceOverlayGuid = {
    0xded574b5, 0x45a0, 0x4f42, {0x87, 0x37, 0x46, 0x34, 0x5c, 0x09, 0xc2, 0x38}
};

std::wstring ToLower(std::wstring value) {
    _wcslwr_s(value.data(), value.size() + 1);
    return value;
}

bool EqualInsensitive(const std::wstring& left, const std::wstring& right) {
    return left.size() == right.size() && _wcsicmp(left.c_str(), right.c_str()) == 0;
}

std::wstring FileNameOfStr(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

std::wstring SystemRootDirectory() {
    std::wstring root(32768, L'\0');
    const UINT length = GetWindowsDirectoryW(root.data(), static_cast<UINT>(root.size()));
    if (length == 0 || length >= root.size()) {
        return {};
    }
    root.resize(length);
    return ToLower(root);
}

const std::wstring& CachedSystemRoot() {
    static const std::wstring root = SystemRootDirectory();
    return root;
}

bool IsUnderSystemRoot(const std::wstring& exePath) {
    return PathUnderDirectory(exePath, CachedSystemRoot());
}

DWORD ForegroundProcessId() {
    const HWND foreground = GetForegroundWindow();
    DWORD pid = 0;
    if (foreground != nullptr) {
        GetWindowThreadProcessId(foreground, &pid);
    }
    return pid;
}

std::wstring ProcessImagePath(HANDLE process) {
    // 512-wchar stack buffer covers >99.9% of Windows paths with zero transient
    // 64 KB heap allocation per enumerated process.
    wchar_t stackBuf[512]{};
    DWORD length = static_cast<DWORD>(std::size(stackBuf));
    if (QueryFullProcessImageNameW(process, 0, stackBuf, &length) != FALSE) {
        return std::wstring(stackBuf, length);
    }
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) {
        return {};
    }
    std::wstring path(32768, L'\0');
    length = static_cast<DWORD>(path.size());
    if (QueryFullProcessImageNameW(process, 0, path.data(), &length) == FALSE) {
        return {};
    }
    path.resize(length);
    return path;
}

bool ProcessCreationTime(HANDLE process, uint64_t& outCreation100ns) {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user) == FALSE) {
        return false;
    }
    ULARGE_INTEGER start{};
    start.LowPart = created.dwLowDateTime;
    start.HighPart = created.dwHighDateTime;
    outCreation100ns = start.QuadPart;
    return true;
}

uint64_t ProcessAgeSeconds(HANDLE process) {
    uint64_t start = 0;
    if (!ProcessCreationTime(process, start)) {
        return 0;
    }
    FILETIME now{};
    GetSystemTimeAsFileTime(&now);
    ULARGE_INTEGER current{};
    current.LowPart = now.dwLowDateTime;
    current.HighPart = now.dwHighDateTime;
    if (current.QuadPart <= start) {
        return 0;
    }
    return (current.QuadPart - start) / 10000000ULL;
}

// Prefer private commit bytes (PrivateUsage) so shared DLLs are not
// double-counted across multi-process Chromium/Electron apps.
uint64_t ProcessPrivateMemoryBytes(HANDLE process) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(process, reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
            sizeof(counters)) != FALSE) {
        return counters.PrivateUsage > 0
            ? static_cast<uint64_t>(counters.PrivateUsage)
            : static_cast<uint64_t>(counters.WorkingSetSize);
    }
    HANDLE memoryProcess = OpenProcess(PROCESS_QUERY_INFORMATION | PROCESS_VM_READ, FALSE,
        GetProcessId(process));
    if (memoryProcess == nullptr) {
        return 0;
    }
    const BOOL ok = GetProcessMemoryInfo(memoryProcess,
        reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters));
    CloseHandle(memoryProcess);
    if (ok == FALSE) {
        return 0;
    }
    return counters.PrivateUsage > 0
        ? static_cast<uint64_t>(counters.PrivateUsage)
        : static_cast<uint64_t>(counters.WorkingSetSize);
}

uint64_t CpuTime100ns(HANDLE process) {
    FILETIME created{};
    FILETIME exited{};
    FILETIME kernel{};
    FILETIME user{};
    if (GetProcessTimes(process, &created, &exited, &kernel, &user) == FALSE) {
        return 0;
    }
    ULARGE_INTEGER kernelTime{};
    kernelTime.LowPart = kernel.dwLowDateTime;
    kernelTime.HighPart = kernel.dwHighDateTime;
    ULARGE_INTEGER userTime{};
    userTime.LowPart = user.dwLowDateTime;
    userTime.HighPart = user.dwHighDateTime;
    return kernelTime.QuadPart + userTime.QuadPart;
}

bool QuerySystemMemory(uint64_t& availOut, uint64_t& totalOut) {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (GlobalMemoryStatusEx(&status) == FALSE) {
        return false;
    }
    availOut = static_cast<uint64_t>(status.ullAvailPhys);
    totalOut = static_cast<uint64_t>(status.ullTotalPhys);
    return true;
}

// Local WASAPI session interfaces matching Windows' audiopolicy.h ABI
// (avoids case-insensitive header collision with src/AudioPolicy.h).
constexpr int kWasapiSessionStateActive = 1;
constexpr GUID kIidAudioSessionManager2 = {
    0x77aa99a0, 0x1bd6, 0x484f, {0x8b, 0xc7, 0x2c, 0x65, 0x4c, 0x9a, 0x9b, 0x6f}
};
constexpr GUID kIidAudioSessionControl2 = {
    0xbfb7ff88, 0x7239, 0x4fc9, {0x8f, 0xa2, 0x07, 0xc9, 0x50, 0xbe, 0x9c, 0x6d}
};

struct IWasapiSessionControl : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetState(int* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDisplayName(LPWSTR* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDisplayName(LPCWSTR value, LPCGUID eventContext) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetIconPath(LPWSTR* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetIconPath(LPCWSTR value, LPCGUID eventContext) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetGroupingParam(GUID* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetGroupingParam(LPCGUID overrideParam, LPCGUID eventContext) = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterAudioSessionNotification(IUnknown* notifications) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterAudioSessionNotification(IUnknown* notifications) = 0;
};

struct IWasapiSessionControl2 : public IWasapiSessionControl {
    virtual HRESULT STDMETHODCALLTYPE GetSessionIdentifier(LPWSTR* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSessionInstanceIdentifier(LPWSTR* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessId(DWORD* pRetVal) = 0;
    virtual HRESULT STDMETHODCALLTYPE IsSystemSoundsSession() = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDuckingPreference(BOOL optOut) = 0;
};

struct IWasapiSessionEnumerator : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetCount(int* sessionCount) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSession(int sessionIndex, IWasapiSessionControl** session) = 0;
};

struct IWasapiSessionManager : public IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetAudioSessionControl(LPCGUID audioSessionGuid,
        DWORD streamFlags, IWasapiSessionControl** sessionControl) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetSimpleAudioVolume(LPCGUID audioSessionGuid,
        DWORD streamFlags, IUnknown** audioVolume) = 0;
};

struct IWasapiSessionManager2 : public IWasapiSessionManager {
    virtual HRESULT STDMETHODCALLTYPE GetSessionEnumerator(
        IWasapiSessionEnumerator** sessionEnum) = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterSessionNotification(IUnknown* notification) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterSessionNotification(IUnknown* notification) = 0;
    virtual HRESULT STDMETHODCALLTYPE RegisterDuckNotification(LPCWSTR sessionId,
        IUnknown* duckNotification) = 0;
    virtual HRESULT STDMETHODCALLTYPE UnregisterDuckNotification(IUnknown* duckNotification) = 0;
};

// Collect all PIDs currently owning an active WASAPI audio session (render or
// capture) so music, Discord voice, calls, and recording apps are never
// throttled, trimmed, or closed.
std::unordered_set<DWORD> CollectActiveAudioPids() {
    std::unordered_set<DWORD> pids;
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
        return pids;
    }

    IMMDeviceEnumerator* enumerator = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
            IID_PPV_ARGS(&enumerator))) &&
        enumerator != nullptr) {
        constexpr EDataFlow kFlows[2] = {eRender, eCapture};
        for (EDataFlow flow : kFlows) {
            IMMDeviceCollection* collection = nullptr;
            if (FAILED(enumerator->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &collection)) ||
                collection == nullptr) {
                continue;
            }
            UINT deviceCount = 0;
            if (SUCCEEDED(collection->GetCount(&deviceCount))) {
                for (UINT i = 0; i < deviceCount; ++i) {
                    IMMDevice* device = nullptr;
                    if (FAILED(collection->Item(i, &device)) || device == nullptr) {
                        continue;
                    }
                    IWasapiSessionManager2* manager = nullptr;
                    if (SUCCEEDED(device->Activate(kIidAudioSessionManager2, CLSCTX_ALL,
                            nullptr, reinterpret_cast<void**>(&manager))) &&
                        manager != nullptr) {
                        IWasapiSessionEnumerator* sessions = nullptr;
                        if (SUCCEEDED(manager->GetSessionEnumerator(&sessions)) &&
                            sessions != nullptr) {
                            int sessionCount = 0;
                            if (SUCCEEDED(sessions->GetCount(&sessionCount))) {
                                for (int s = 0; s < sessionCount; ++s) {
                                    IWasapiSessionControl* control = nullptr;
                                    if (FAILED(sessions->GetSession(s, &control)) ||
                                        control == nullptr) {
                                        continue;
                                    }
                                    int state = 0;
                                    if (SUCCEEDED(control->GetState(&state)) &&
                                        state == kWasapiSessionStateActive) {
                                        IWasapiSessionControl2* control2 = nullptr;
                                        if (SUCCEEDED(control->QueryInterface(
                                                kIidAudioSessionControl2,
                                                reinterpret_cast<void**>(&control2))) &&
                                            control2 != nullptr) {
                                            DWORD pid = 0;
                                            if (SUCCEEDED(control2->GetProcessId(&pid)) &&
                                                pid != 0) {
                                                pids.insert(pid);
                                            }
                                            control2->Release();
                                        }
                                    }
                                    control->Release();
                                }
                            }
                            sessions->Release();
                        }
                        manager->Release();
                    }
                    device->Release();
                }
            }
            collection->Release();
        }
        enumerator->Release();
    }

    if (comOwned) {
        CoUninitialize();
    }
    return pids;
}

bool IsWindowCloaked(HWND window) {
    DWORD cloaked = 0;
    return SUCCEEDED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
        cloaked != 0;
}

struct WindowBucket {
    bool hasWindow = false;
    bool hasVisibleWindow = false;
    bool hasNonMinimizedVisible = false;
    bool hasUnoccludedVisible = false;
    std::wstring visibleTitle;
    std::wstring anyTitle;
};

struct WindowWalk {
    std::unordered_map<DWORD, WindowBucket>* buckets = nullptr;
    bool hasFullscreenOccluder = false;
    DWORD occluderPid = 0;
    HMONITOR occluderMonitor = nullptr;
    RECT occluderRect{};
    bool readTitles = true;
};

bool RectMostlyCoveredBy(const RECT& inner, const RECT& outer) {
    if (inner.right <= inner.left || inner.bottom <= inner.top) {
        return true;
    }
    return inner.left >= outer.left - 8 && inner.top >= outer.top - 8 &&
        inner.right <= outer.right + 8 && inner.bottom <= outer.bottom + 8;
}

BOOL CALLBACK CollectTopWindows(HWND window, LPARAM data) {
    auto* walk = reinterpret_cast<WindowWalk*>(data);
    if (GetWindow(window, GW_OWNER) != nullptr) {
        return TRUE;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == 0) {
        return TRUE;
    }
    auto& bucket = (*walk->buckets)[pid];
    bucket.hasWindow = true;

    const bool visible = IsWindowVisible(window) != FALSE && !IsWindowCloaked(window);
    if (visible) {
        bucket.hasVisibleWindow = true;
        const bool minimized = IsIconic(window) != FALSE;
        if (!minimized) {
            bucket.hasNonMinimizedVisible = true;
            bool occluded = false;
            if (walk->hasFullscreenOccluder && pid != walk->occluderPid) {
                RECT wr{};
                if (GetWindowRect(window, &wr) != FALSE) {
                    const HMONITOR mon = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST);
                    if (mon == walk->occluderMonitor && RectMostlyCoveredBy(wr, walk->occluderRect)) {
                        occluded = true;
                    }
                }
            }
            if (!occluded) {
                bucket.hasUnoccludedVisible = true;
            }
        }
    }

    if (!walk->readTitles) {
        return TRUE;
    }
    // Never use GetWindowTextW / GetWindowTextLengthW: both send WM_GETTEXT
    // cross-process and can block forever on a hung UI thread.
    wchar_t titleBuf[513]{};
    DWORD_PTR sent = 0;
    if (SendMessageTimeoutW(window, WM_GETTEXT, static_cast<WPARAM>(std::size(titleBuf)),
            reinterpret_cast<LPARAM>(titleBuf), SMTO_ABORTIFHUNG | SMTO_BLOCK, 50,
            &sent) == 0 ||
        sent == 0 || titleBuf[0] == 0) {
        return TRUE;
    }
    const std::wstring title = titleBuf;
    if (bucket.anyTitle.empty()) {
        bucket.anyTitle = title;
    }
    if (bucket.visibleTitle.empty() && visible) {
        bucket.visibleTitle = title;
    }
    return TRUE;
}

void PopulateFullscreenOccluder(DWORD detectedGamePid, WindowWalk& walk) {
    if (detectedGamePid == 0) {
        return;
    }
    struct GameWinSearch {
        DWORD pid = 0;
        HWND best = nullptr;
        RECT bestRect{};
        HMONITOR bestMonitor = nullptr;
    } search{detectedGamePid};
    EnumWindows(
        [](HWND hwnd, LPARAM data) -> BOOL {
            auto* st = reinterpret_cast<GameWinSearch*>(data);
            if (GetWindow(hwnd, GW_OWNER) != nullptr || IsWindowVisible(hwnd) == FALSE ||
                IsIconic(hwnd) != FALSE) {
                return TRUE;
            }
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != st->pid) {
                return TRUE;
            }
            RECT wr{};
            if (GetWindowRect(hwnd, &wr) == FALSE) {
                return TRUE;
            }
            const HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{sizeof(mi)};
            if (mon != nullptr && GetMonitorInfoW(mon, &mi) != FALSE) {
                const RECT& m = mi.rcMonitor;
                if (wr.left <= m.left + 8 && wr.top <= m.top + 8 &&
                    wr.right >= m.right - 8 && wr.bottom >= m.bottom - 8) {
                    st->best = hwnd;
                    st->bestRect = m;
                    st->bestMonitor = mon;
                    return FALSE;
                }
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    if (search.best != nullptr) {
        walk.hasFullscreenOccluder = true;
        walk.occluderPid = detectedGamePid;
        walk.occluderMonitor = search.bestMonitor;
        walk.occluderRect = search.bestRect;
    }
}

struct LiveProcessInfo {
    DWORD pid = 0;
    DWORD parentPid = 0;
    std::wstring name;
    std::wstring exePath;
    uint64_t privateBytes = 0;
    double cpuPercent = 0.0;
    uint64_t ageSeconds = 0;
    bool isSystemRoot = false;
    bool hasWindow = false;
    bool hasVisibleWindow = false;
    bool isMinimized = false;
    bool isOccluded = false;
    bool hasActiveAudio = false;
    bool isRecentlyFocused = false;
    bool inProtectedTree = false;
    std::wstring windowTitle;
};

struct SystemProcessSnapshot {
    std::vector<LiveProcessInfo> processes;
    std::vector<uint32_t> protectedPidsSorted;
    std::unordered_set<std::wstring> exesWithVisibleWindows;

    [[nodiscard]] bool IsProtectedPid(DWORD pid) const noexcept {
        return std::binary_search(protectedPidsSorted.begin(), protectedPidsSorted.end(),
            static_cast<uint32_t>(pid));
    }
};

SystemProcessSnapshot CaptureSessionSnapshot(DWORD protectedForegroundPid, DWORD detectedGamePid,
    bool readWindowTitles, const std::vector<DWORD>* recentForegroundPids = nullptr,
    DWORD cpuSampleMs = 0, bool needAge = false, bool needVisibleExeSet = false,
    const std::unordered_set<DWORD>* skipCpuSamplePids = nullptr) {
    SystemProcessSnapshot snap;
    const DWORD selfPid = GetCurrentProcessId();
    DWORD selfSession = 0;
    ProcessIdToSessionId(selfPid, &selfSession);
    const DWORD currentFgPid = ForegroundProcessId();

    const std::unordered_set<DWORD> activeAudioPids = CollectActiveAudioPids();

    std::unordered_map<DWORD, WindowBucket> buckets;
    WindowWalk walk{&buckets};
    walk.readTitles = readWindowTitles;
    PopulateFullscreenOccluder(detectedGamePid, walk);
    EnumWindows(&CollectTopWindows, reinterpret_cast<LPARAM>(&walk));

    HANDLE toolhelp = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (toolhelp == INVALID_HANDLE_VALUE) {
        return snap;
    }

    std::vector<ProcessLink> links;
    links.reserve(256);

    struct PendingCpuSample {
        size_t procIndex = 0;
        HANDLE handle = nullptr;
        uint64_t firstCpu = 0;
    };
    std::vector<PendingCpuSample> cpuSamples;
    if (cpuSampleMs > 0) {
        cpuSamples.reserve(64);
    }

    std::unordered_set<DWORD> recentSet;
    if (recentForegroundPids != nullptr) {
        recentSet.reserve(recentForegroundPids->size());
        for (DWORD recentPid : *recentForegroundPids) {
            if (recentPid != 0 && recentPid != selfPid) {
                recentSet.insert(recentPid);
            }
        }
    }

    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = Process32FirstW(toolhelp, &entry); more != FALSE;
         more = Process32NextW(toolhelp, &entry)) {
        const DWORD pid = entry.th32ProcessID;
        if (pid == 0 || pid == 4) {
            continue;
        }
        DWORD session = 0;
        if (ProcessIdToSessionId(pid, &session) == FALSE || session != selfSession) {
            continue;
        }
        const std::wstring shortName = entry.szExeFile;
        links.push_back({static_cast<uint32_t>(pid), static_cast<uint32_t>(entry.th32ParentProcessID),
            IsShellRootProcessName(shortName)});

        if (pid == selfPid) {
            continue;
        }

        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (process == nullptr) {
            continue;
        }
        LiveProcessInfo info;
        info.pid = pid;
        info.parentPid = entry.th32ParentProcessID;
        info.exePath = ProcessImagePath(process);
        info.name = info.exePath.empty() ? shortName : FileNameOfStr(info.exePath);
        info.privateBytes = ProcessPrivateMemoryBytes(process);
        if (needAge) {
            info.ageSeconds = ProcessAgeSeconds(process);
        }
        info.isSystemRoot = !info.exePath.empty() && IsUnderSystemRoot(info.exePath);
        info.hasActiveAudio = activeAudioPids.contains(pid);
        info.isRecentlyFocused = recentSet.contains(pid);

        const auto winIt = buckets.find(pid);
        if (winIt != buckets.end() && winIt->second.hasWindow) {
            info.hasWindow = true;
            info.hasVisibleWindow = winIt->second.hasVisibleWindow;
            info.isMinimized = winIt->second.hasVisibleWindow && !winIt->second.hasNonMinimizedVisible;
            info.isOccluded = winIt->second.hasNonMinimizedVisible && !winIt->second.hasUnoccludedVisible;
            if (readWindowTitles) {
                info.windowTitle = !winIt->second.visibleTitle.empty()
                    ? winIt->second.visibleTitle
                    : winIt->second.anyTitle;
            }
            if (needVisibleExeSet && winIt->second.hasNonMinimizedVisible && !info.exePath.empty()) {
                snap.exesWithVisibleWindows.insert(ToLower(info.exePath));
            }
        }

        // Reuse the already-open handle for CPU sampling (1x OpenProcess vs 3x).
        const bool wantCpu = cpuSampleMs > 0 &&
            !info.isSystemRoot && !info.hasActiveAudio && !info.isRecentlyFocused &&
            pid != currentFgPid && pid != protectedForegroundPid && pid != detectedGamePid &&
            !(info.hasVisibleWindow && !info.isMinimized && !info.isOccluded) &&
            !IsCriticalProcessName(info.name) && !IsEssentialUserAppName(info.name) &&
            (skipCpuSamplePids == nullptr || !skipCpuSamplePids->contains(pid));
        const size_t procIndex = snap.processes.size();
        snap.processes.push_back(std::move(info));
        if (wantCpu) {
            cpuSamples.push_back({procIndex, process, CpuTime100ns(process)});
        } else {
            CloseHandle(process);
        }
    }
    CloseHandle(toolhelp);

    std::vector<uint32_t> seeds;
    seeds.reserve(activeAudioPids.size() + recentSet.size() + 4U);
    if (currentFgPid != 0 && currentFgPid != selfPid) {
        seeds.push_back(static_cast<uint32_t>(currentFgPid));
    }
    if (protectedForegroundPid != 0 && protectedForegroundPid != selfPid) {
        seeds.push_back(static_cast<uint32_t>(protectedForegroundPid));
    }
    if (detectedGamePid != 0 && detectedGamePid != selfPid) {
        seeds.push_back(static_cast<uint32_t>(detectedGamePid));
    }
    for (DWORD recentPid : recentSet) {
        seeds.push_back(static_cast<uint32_t>(recentPid));
    }
    for (DWORD audioPid : activeAudioPids) {
        if (audioPid != 0 && audioPid != selfPid) {
            seeds.push_back(static_cast<uint32_t>(audioPid));
        }
    }
    CollectProtectedPids(links, seeds, snap.protectedPidsSorted);
    std::sort(snap.protectedPidsSorted.begin(), snap.protectedPidsSorted.end());

    for (LiveProcessInfo& info : snap.processes) {
        info.inProtectedTree = snap.IsProtectedPid(info.pid);
    }

    // Filter out any handle whose process turned out to be in the protected tree
    // before sleeping, so RefreshSession sleeps 0 ms when no new candidates exist.
    bool anyPendingCpu = false;
    for (PendingCpuSample& sample : cpuSamples) {
        if (snap.processes[sample.procIndex].inProtectedTree) {
            CloseHandle(sample.handle);
            sample.handle = nullptr;
        } else {
            anyPendingCpu = true;
        }
    }

    if (anyPendingCpu) {
        Sleep(cpuSampleMs);
        SYSTEM_INFO sysInfo{};
        GetSystemInfo(&sysInfo);
        const DWORD cpus = (std::max)(1UL, sysInfo.dwNumberOfProcessors);
        for (PendingCpuSample& sample : cpuSamples) {
            if (sample.handle == nullptr) {
                continue;
            }
            const uint64_t second = CpuTime100ns(sample.handle);
            CloseHandle(sample.handle);
            if (second >= sample.firstCpu) {
                const double deltaMs = static_cast<double>(second - sample.firstCpu) / 10000.0;
                snap.processes[sample.procIndex].cpuPercent =
                    deltaMs / static_cast<double>(cpuSampleMs) * 100.0 /
                    static_cast<double>(cpus);
            }
        }
    }
    return snap;
}

// ---- Dynamic ntdll I/O priority & powrprof overlay helpers -----------------
constexpr ULONG kProcessIoPriorityClass = 33;
constexpr ULONG kIoPriorityVeryLow = 0;

using NtQueryInfoProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using NtSetInfoProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG);
using PowerGetEffectiveOverlayFn = DWORD(WINAPI*)(GUID*);
using PowerSetActiveOverlayFn = DWORD(WINAPI*)(const GUID*);

NtQueryInfoProcessFn ResolveNtQueryInfoProcess() noexcept {
    static NtQueryInfoProcessFn fn = []() -> NtQueryInfoProcessFn {
        const HMODULE mod = GetModuleHandleW(L"ntdll.dll");
        return mod != nullptr
            ? reinterpret_cast<NtQueryInfoProcessFn>(GetProcAddress(mod, "NtQueryInformationProcess"))
            : nullptr;
    }();
    return fn;
}

NtSetInfoProcessFn ResolveNtSetInfoProcess() noexcept {
    static NtSetInfoProcessFn fn = []() -> NtSetInfoProcessFn {
        const HMODULE mod = GetModuleHandleW(L"ntdll.dll");
        return mod != nullptr
            ? reinterpret_cast<NtSetInfoProcessFn>(GetProcAddress(mod, "NtSetInformationProcess"))
            : nullptr;
    }();
    return fn;
}

PowerGetEffectiveOverlayFn ResolvePowerGetOverlay() noexcept {
    static PowerGetEffectiveOverlayFn fn = []() -> PowerGetEffectiveOverlayFn {
        HMODULE mod = GetModuleHandleW(L"powrprof.dll");
        if (mod == nullptr) {
            mod = LoadLibraryW(L"powrprof.dll");
        }
        return mod != nullptr
            ? reinterpret_cast<PowerGetEffectiveOverlayFn>(
                  GetProcAddress(mod, "PowerGetEffectiveOverlayScheme"))
            : nullptr;
    }();
    return fn;
}

PowerSetActiveOverlayFn ResolvePowerSetOverlay() noexcept {
    static PowerSetActiveOverlayFn fn = []() -> PowerSetActiveOverlayFn {
        HMODULE mod = GetModuleHandleW(L"powrprof.dll");
        if (mod == nullptr) {
            mod = LoadLibraryW(L"powrprof.dll");
        }
        return mod != nullptr
            ? reinterpret_cast<PowerSetActiveOverlayFn>(
                  GetProcAddress(mod, "PowerSetActiveOverlayScheme"))
            : nullptr;
    }();
    return fn;
}

bool FindUltimatePowerScheme(GUID& outScheme) {
    for (DWORD index = 0; index <= 255; ++index) {
        GUID candidate{};
        DWORD bytes = sizeof(candidate);
        if (PowerEnumerate(nullptr, nullptr, nullptr, ACCESS_SCHEME, static_cast<UCHAR>(index),
                reinterpret_cast<UCHAR*>(&candidate), &bytes) != ERROR_SUCCESS) {
            break;
        }
        if (IsEqualGUID(candidate, kUltimatePowerSchemeSource) != FALSE) {
            outScheme = candidate;
            return true;
        }
        DWORD nameBytes = 0;
        if (PowerReadFriendlyName(nullptr, &candidate, nullptr, nullptr, nullptr, &nameBytes) ==
                ERROR_SUCCESS &&
            nameBytes >= sizeof(wchar_t)) {
            std::wstring name(nameBytes / sizeof(wchar_t), L'\0');
            if (PowerReadFriendlyName(nullptr, &candidate, nullptr, nullptr,
                    reinterpret_cast<UCHAR*>(name.data()), &nameBytes) == ERROR_SUCCESS) {
                name.resize(wcslen(name.c_str()));
                if (EqualsIgnoreCase(name, L"Ultimate Performance")) {
                    outScheme = candidate;
                    return true;
                }
            }
        }
    }
    return false;
}

// ---- Reversible Boost Session State ----------------------------------------

struct SavedProcessState {
    DWORD pid = 0;
    DWORD parentPid = 0;
    uint64_t creationTime100ns = 0;
    std::wstring name;
    uint64_t privateBytes = 0;
    bool isGameBoost = false;
    bool changedPriority = false;
    DWORD originalPriorityClass = NORMAL_PRIORITY_CLASS;
    bool changedEcoQos = false;
    bool changedMemoryPriority = false;
    ULONG originalMemoryPriority = MEMORY_PRIORITY_NORMAL;
    bool changedIoPriority = false;
    ULONG originalIoPriority = 2;  // IoPriorityNormal
};

struct BoostSessionState {
    std::mutex mutex;
    std::atomic<bool> active{false};
    std::atomic<bool> hasThrottledProcesses{false};
    bool autoActivated = false;
    ULONGLONG startedTick = 0;
    uint64_t activationMs = 0;
    std::unordered_map<DWORD, SavedProcessState> managedProcesses;
    std::unordered_set<DWORD> throttledParentPids;
    size_t shieldedCount = 0;
    size_t trimmedCount = 0;
    uint64_t reclaimedBytes = 0;
    std::wstring boostedGameName;

    bool savedPowerSchemeValid = false;
    GUID savedPowerScheme{};
    bool savedPowerOverlayValid = false;
    GUID savedPowerOverlay{};
    bool powerPlanBoosted = false;
    std::wstring activePowerLabel;

    bool savedGameModeValid = false;
    bool savedGameModeExisted = false;
    DWORD savedGameModeValue = 1;
    bool gameModeEnabled = false;

    FanBoostSavedState savedFans;
    bool standbyPurged = false;
    std::wstring summaryNote;
};

BoostSessionState& SessionState() {
    static BoostSessionState* state = new BoostSessionState();
    return *state;
}

bool RestoreOneProcess(const SavedProcessState& saved) {
    HANDLE process = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION,
        FALSE, saved.pid);
    if (process == nullptr) {
        return false;
    }
    uint64_t liveCreation = 0;
    if (!ProcessCreationTime(process, liveCreation) || liveCreation != saved.creationTime100ns) {
        // PID was reused by a different process: never touch it.
        CloseHandle(process);
        return false;
    }
    if (saved.changedPriority) {
        static_cast<void>(SetPriorityClass(process, saved.originalPriorityClass));
    }
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
    if (saved.changedEcoQos) {
        PROCESS_POWER_THROTTLING_STATE throttle{};
        throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        // Clearing ControlMask hands EcoQoS control cleanly back to Windows.
        throttle.ControlMask = 0;
        throttle.StateMask = 0;
        static_cast<void>(SetProcessInformation(process, ProcessPowerThrottling, &throttle,
            sizeof(throttle)));
    }
#endif
#ifdef MEMORY_PRIORITY_NORMAL
    if (saved.changedMemoryPriority) {
        MEMORY_PRIORITY_INFORMATION mem{};
        mem.MemoryPriority = saved.originalMemoryPriority;
        static_cast<void>(SetProcessInformation(process, ProcessMemoryPriority, &mem, sizeof(mem)));
    }
#endif
    if (saved.changedIoPriority) {
        if (auto* setInfo = ResolveNtSetInfoProcess(); setInfo != nullptr) {
            ULONG io = saved.originalIoPriority;
            static_cast<void>(setInfo(process, kProcessIoPriorityClass, &io, sizeof(io)));
        }
    }
    CloseHandle(process);
    return true;
}

bool ApplyProcessAction(const LiveProcessInfo& info, SessionProcessAction action,
    SavedProcessState& outSaved, bool& outTrimmed) {
    outTrimmed = false;
    const DWORD access = PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION |
        (action == SessionProcessAction::ThrottleAndTrim ? PROCESS_SET_QUOTA : 0);
    HANDLE process = OpenProcess(access, FALSE, info.pid);
    if (process == nullptr && action == SessionProcessAction::ThrottleAndTrim) {
        process = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
            info.pid);
        action = SessionProcessAction::ThrottleBackground;
    }
    if (process == nullptr) {
        return false;
    }

    uint64_t created = 0;
    if (!ProcessCreationTime(process, created)) {
        CloseHandle(process);
        return false;
    }

    SavedProcessState saved;
    saved.pid = info.pid;
    saved.parentPid = info.parentPid;
    saved.creationTime100ns = created;
    saved.name = info.name;
    saved.privateBytes = info.privateBytes;
    saved.isGameBoost = (action == SessionProcessAction::BoostGame);

    bool anyApplied = false;
    const DWORD origPriority = GetPriorityClass(process);
    if (action == SessionProcessAction::BoostGame) {
        if (origPriority != 0 && origPriority != ABOVE_NORMAL_PRIORITY_CLASS &&
            origPriority != HIGH_PRIORITY_CLASS && origPriority != REALTIME_PRIORITY_CLASS) {
            if (SetPriorityClass(process, ABOVE_NORMAL_PRIORITY_CLASS) != FALSE) {
                saved.changedPriority = true;
                saved.originalPriorityClass = origPriority;
                anyApplied = true;
            }
        }
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
        PROCESS_POWER_THROTTLING_STATE throttle{};
        throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        throttle.StateMask = 0;
        if (SetProcessInformation(process, ProcessPowerThrottling, &throttle, sizeof(throttle)) !=
            FALSE) {
            saved.changedEcoQos = true;
            anyApplied = true;
        }
#endif
#ifdef MEMORY_PRIORITY_NORMAL
        MEMORY_PRIORITY_INFORMATION origMem{};
        if (GetProcessInformation(process, ProcessMemoryPriority, &origMem, sizeof(origMem)) !=
            FALSE && origMem.MemoryPriority < MEMORY_PRIORITY_NORMAL) {
            MEMORY_PRIORITY_INFORMATION targetMem{};
            targetMem.MemoryPriority = MEMORY_PRIORITY_NORMAL;
            if (SetProcessInformation(process, ProcessMemoryPriority, &targetMem,
                    sizeof(targetMem)) != FALSE) {
                saved.changedMemoryPriority = true;
                saved.originalMemoryPriority = origMem.MemoryPriority;
                anyApplied = true;
            }
        }
#endif
    } else {
        if (origPriority != 0 && origPriority != BELOW_NORMAL_PRIORITY_CLASS &&
            origPriority != IDLE_PRIORITY_CLASS) {
            if (SetPriorityClass(process, BELOW_NORMAL_PRIORITY_CLASS) != FALSE) {
                saved.changedPriority = true;
                saved.originalPriorityClass = origPriority;
                anyApplied = true;
            }
        }
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
        PROCESS_POWER_THROTTLING_STATE throttle{};
        throttle.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        throttle.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        throttle.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        if (SetProcessInformation(process, ProcessPowerThrottling, &throttle, sizeof(throttle)) !=
            FALSE) {
            saved.changedEcoQos = true;
            anyApplied = true;
        }
#endif
#ifdef MEMORY_PRIORITY_LOW
        MEMORY_PRIORITY_INFORMATION origMem{};
        if (GetProcessInformation(process, ProcessMemoryPriority, &origMem, sizeof(origMem)) !=
            FALSE && origMem.MemoryPriority > MEMORY_PRIORITY_LOW) {
            MEMORY_PRIORITY_INFORMATION targetMem{};
            targetMem.MemoryPriority = MEMORY_PRIORITY_LOW;
            if (SetProcessInformation(process, ProcessMemoryPriority, &targetMem,
                    sizeof(targetMem)) != FALSE) {
                saved.changedMemoryPriority = true;
                saved.originalMemoryPriority = origMem.MemoryPriority;
                anyApplied = true;
            }
        }
#endif
        if (auto* queryIo = ResolveNtQueryInfoProcess(); queryIo != nullptr) {
            if (auto* setIo = ResolveNtSetInfoProcess(); setIo != nullptr) {
                ULONG origIo = 2;
                if (queryIo(process, kProcessIoPriorityClass, &origIo, sizeof(origIo), nullptr) == 0 &&
                    origIo > kIoPriorityVeryLow) {
                    ULONG lowIo = kIoPriorityVeryLow;
                    if (setIo(process, kProcessIoPriorityClass, &lowIo, sizeof(lowIo)) == 0) {
                        saved.changedIoPriority = true;
                        saved.originalIoPriority = origIo;
                        anyApplied = true;
                    }
                }
            }
        }
        if (action == SessionProcessAction::ThrottleAndTrim) {
            if (EmptyWorkingSet(process) != FALSE) {
                outTrimmed = true;
                anyApplied = true;
            }
        }
    }

    CloseHandle(process);
    if (anyApplied) {
        outSaved = std::move(saved);
    }
    return anyApplied;
}

void ActivatePowerAndGameModeLocked(BoostSessionState& st, bool wantPowerPlan) {
    st.powerPlanBoosted = false;
    st.activePowerLabel = L"Unchanged";
    if (wantPowerPlan) {
        SYSTEM_POWER_STATUS power{};
        const bool onAc = GetSystemPowerStatus(&power) == FALSE || power.ACLineStatus == 1;
        if (!onAc) {
            st.activePowerLabel = L"Battery (kept)";
        } else {
            GUID* currentScheme = nullptr;
            if (PowerGetActiveScheme(nullptr, &currentScheme) == ERROR_SUCCESS &&
                currentScheme != nullptr) {
                const GUID orig = *currentScheme;
                LocalFree(currentScheme);
                GUID targetScheme{};
                std::wstring label;
                if (FindUltimatePowerScheme(targetScheme)) {
                    label = L"Ultimate";
                } else {
                    targetScheme = GUID_MIN_POWER_SAVINGS;
                    label = L"High Perf";
                }
                if (IsEqualGUID(orig, targetScheme) == FALSE) {
                    if (PowerSetActiveScheme(nullptr, &targetScheme) == ERROR_SUCCESS) {
                        st.savedPowerScheme = orig;
                        st.savedPowerSchemeValid = true;
                        st.powerPlanBoosted = true;
                        st.activePowerLabel = label;
                    }
                } else {
                    st.activePowerLabel = label;
                }
            }
            // Also apply Windows 11 Best Performance overlay (critical on Modern
            // Standby laptops where only Balanced exists as a scheme).
            auto* getOverlay = ResolvePowerGetOverlay();
            auto* setOverlay = ResolvePowerSetOverlay();
            if (getOverlay != nullptr && setOverlay != nullptr) {
                GUID origOverlay{};
                if (getOverlay(&origOverlay) == ERROR_SUCCESS &&
                    IsEqualGUID(origOverlay, kBestPerformanceOverlayGuid) == FALSE) {
                    if (setOverlay(&kBestPerformanceOverlayGuid) == ERROR_SUCCESS) {
                        st.savedPowerOverlay = origOverlay;
                        st.savedPowerOverlayValid = true;
                        st.powerPlanBoosted = true;
                        if (st.activePowerLabel == L"Unchanged") {
                            st.activePowerLabel = L"Best Perf";
                        }
                    }
                }
            }
        }
    }

    // Ensure Windows Game Mode is enabled while Boost is active.
    HKEY gameBarKey = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", 0, nullptr, 0,
            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &gameBarKey, nullptr) == ERROR_SUCCESS) {
        DWORD val = 0;
        DWORD size = sizeof(val);
        DWORD type = 0;
        const LONG queried = RegQueryValueExW(gameBarKey, L"AutoGameModeEnabled", nullptr, &type,
            reinterpret_cast<BYTE*>(&val), &size);
        const bool alreadyEnabled = (queried == ERROR_SUCCESS && type == REG_DWORD && val == 1);
        if (!alreadyEnabled) {
            const DWORD enable = 1;
            if (RegSetValueExW(gameBarKey, L"AutoGameModeEnabled", 0, REG_DWORD,
                    reinterpret_cast<const BYTE*>(&enable), sizeof(enable)) == ERROR_SUCCESS) {
                st.savedGameModeValid = true;
                st.savedGameModeExisted = (queried == ERROR_SUCCESS && type == REG_DWORD);
                st.savedGameModeValue = val;
                st.gameModeEnabled = true;
            }
        } else {
            st.gameModeEnabled = true;
        }
        RegCloseKey(gameBarKey);
    }
}

void RestorePowerAndGameModeLocked(BoostSessionState& st) noexcept {
    if (st.savedPowerSchemeValid) {
        static_cast<void>(PowerSetActiveScheme(nullptr, &st.savedPowerScheme));
        st.savedPowerSchemeValid = false;
    }
    if (st.savedPowerOverlayValid) {
        if (auto* setOverlay = ResolvePowerSetOverlay(); setOverlay != nullptr) {
            static_cast<void>(setOverlay(&st.savedPowerOverlay));
        }
        st.savedPowerOverlayValid = false;
    }
    if (st.savedGameModeValid) {
        HKEY gameBarKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\GameBar", 0, KEY_SET_VALUE,
                &gameBarKey) == ERROR_SUCCESS) {
            if (st.savedGameModeExisted) {
                static_cast<void>(RegSetValueExW(gameBarKey, L"AutoGameModeEnabled", 0, REG_DWORD,
                    reinterpret_cast<const BYTE*>(&st.savedGameModeValue),
                    sizeof(st.savedGameModeValue)));
            } else {
                static_cast<void>(RegDeleteValueW(gameBarKey, L"AutoGameModeEnabled"));
            }
            RegCloseKey(gameBarKey);
        }
        st.savedGameModeValid = false;
    }
    st.powerPlanBoosted = false;
    st.gameModeEnabled = false;
}

BoostSessionSnapshot BuildSessionSnapshotLocked(const BoostSessionState& st) {
    BoostSessionSnapshot out;
    out.active = st.active.load(std::memory_order_acquire);
    out.autoActivated = st.autoActivated;
    out.startedTick = st.startedTick;
    out.activationMs = st.activationMs;
    out.shieldedCount = st.shieldedCount;
    out.trimmedCount = st.trimmedCount;
    out.reclaimedBytes = st.reclaimedBytes;
    out.gameBoosted = !st.boostedGameName.empty();
    out.boostedGameName = st.boostedGameName;
    out.powerPlanBoosted = st.powerPlanBoosted;
    out.activePowerLabel = st.activePowerLabel;
    out.fansBoosted = st.savedFans.active;
    out.gameModeEnabled = st.gameModeEnabled;
    out.standbyPurged = st.standbyPurged;
    out.summaryNote = st.summaryNote;

    for (const auto& [pid, saved] : st.managedProcesses) {
        if (saved.isGameBoost) {
            continue;
        }
        out.throttledCount += 1;
        MergeBoostReportItem(out.throttledApps, saved.name, saved.privateBytes);
    }
    std::ranges::sort(out.throttledApps, std::greater{}, &BoostReportItem::bytes);
    return out;
}

}  // namespace

void MergeBoostReportItem(std::vector<BoostReportItem>& items, const std::wstring& name, uint64_t bytes,
    int count) {
    for (BoostReportItem& item : items) {
        if (EqualInsensitive(item.name, name)) {
            item.bytes += bytes;
            item.count += count;
            return;
        }
    }
    items.push_back({name, bytes, count});
}

bool PerfBoost::IsProtectedExecutable(const std::wstring& exePath) noexcept {
    try {
        if (exePath.empty()) {
            return true;
        }
        const std::wstring_view name = FileNameOf(exePath);
        if (IsCriticalProcessName(name) || IsUiHelperProcessName(name) ||
            IsEssentialUserAppName(name)) {
            return true;
        }
        return IsUnderSystemRoot(exePath);
    } catch (...) {
        return true;
    }
}

std::wstring PerfBoost::FormatMegabytes(uint64_t bytes) {
    return FormatMemoryShort(bytes);
}

namespace {

void SyncSessionFlagsLocked(BoostSessionState& st) noexcept {
    bool anyThrottled = false;
    st.throttledParentPids.clear();
    for (const auto& [pid, saved] : st.managedProcesses) {
        if (!saved.isGameBoost) {
            anyThrottled = true;
            if (saved.parentPid != 0 && saved.parentPid != 4) {
                st.throttledParentPids.insert(saved.parentPid);
            }
        }
    }
    st.hasThrottledProcesses.store(anyThrottled, std::memory_order_release);
    const bool anyLiveEffect = !st.managedProcesses.empty() || st.powerPlanBoosted ||
        st.savedFans.active || st.savedGameModeValid;
    st.active.store(anyLiveEffect, std::memory_order_release);
}

}  // namespace

BoostSessionSnapshot PerfBoost::ActivateSession(const BoostSessionOptions& options) {
    constexpr DWORD kBoostCpuSampleMs = 150;
    const auto started = std::chrono::steady_clock::now();
    uint64_t availBefore = 0;
    uint64_t totalMem = 0;
    const bool haveMemBefore = QuerySystemMemory(availBefore, totalMem);
    const bool pressureTrim = haveMemBefore && ShouldTrimWorkingSets(availBefore, totalMem);
    const bool pressureStandby = haveMemBefore && ShouldPurgeStandbyList(availBefore, totalMem);

    const SystemProcessSnapshot snap = CaptureSessionSnapshot(
        options.protectedForegroundPid, options.detectedGamePid, false,
        &options.recentForegroundPids, kBoostCpuSampleMs);

    BoostSessionState& st = SessionState();
    std::lock_guard<std::mutex> lock(st.mutex);

    st.autoActivated = options.autoActivated;
    if (!st.active.load(std::memory_order_acquire)) {
        st.startedTick = GetTickCount64();
    }
    st.shieldedCount = 0;
    st.trimmedCount = 0;
    st.standbyPurged = false;
    st.summaryNote.clear();

    std::unordered_map<DWORD, const LiveProcessInfo*> liveByPid;
    liveByPid.reserve(snap.processes.size());
    for (const LiveProcessInfo& info : snap.processes) {
        liveByPid.emplace(info.pid, &info);
    }

    const DWORD selfPid = GetCurrentProcessId();

    // Idempotent pass: restore any previously managed process that exited or
    // became active/recent/audio/busy; keep already-isolated idle ones untouched.
    for (auto it = st.managedProcesses.begin(); it != st.managedProcesses.end();) {
        const auto liveIt = liveByPid.find(it->first);
        if (liveIt == liveByPid.end()) {
            if (it->second.isGameBoost) {
                st.boostedGameName.clear();
            }
            it = st.managedProcesses.erase(it);
            continue;
        }
        const LiveProcessInfo& info = *liveIt->second;
        ProcessBoostSignals sig{};
        sig.pid = static_cast<uint32_t>(info.pid);
        sig.exeName = info.name;
        sig.isSelf = (info.pid == selfPid);
        sig.isSystemRoot = info.isSystemRoot;
        sig.isDetectedGame = (options.detectedGamePid != 0 && info.pid == options.detectedGamePid);
        sig.inProtectedTree = info.inProtectedTree;
        sig.isRecentlyFocused = info.isRecentlyFocused;
        sig.hasActiveAudio = info.hasActiveAudio;
        sig.hasWindow = info.hasWindow;
        sig.hasVisibleWindow = info.hasVisibleWindow;
        sig.isMinimized = info.isMinimized;
        sig.isOccluded = info.isOccluded;
        sig.memoryPressureHigh = pressureTrim;
        sig.cpuPercent = info.cpuPercent;
        sig.privateBytes = info.privateBytes;

        const SessionProcessAction desired = ClassifyProcessForSession(sig);
        const bool keep = it->second.isGameBoost
            ? (desired == SessionProcessAction::BoostGame)
            : (desired == SessionProcessAction::ThrottleBackground ||
               desired == SessionProcessAction::ThrottleAndTrim);
        if (!keep) {
            RestoreOneProcess(it->second);
            if (it->second.isGameBoost) {
                st.boostedGameName.clear();
            }
            it = st.managedProcesses.erase(it);
        } else {
            it->second.privateBytes = info.privateBytes;
            if (!it->second.isGameBoost && desired == SessionProcessAction::ThrottleAndTrim) {
                HANDLE trimProc = OpenProcess(
                    PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info.pid);
                if (trimProc != nullptr) {
                    if (EmptyWorkingSet(trimProc) != FALSE) {
                        st.trimmedCount += 1;
                    }
                    CloseHandle(trimProc);
                }
            }
            ++it;
        }
    }

    // Apply boost to the active game and EcoQoS isolation to newly found idle
    // background processes.
    for (const LiveProcessInfo& info : snap.processes) {
        if (st.managedProcesses.contains(info.pid)) {
            continue;
        }
        ProcessBoostSignals sig{};
        sig.pid = static_cast<uint32_t>(info.pid);
        sig.exeName = info.name;
        sig.isSelf = (info.pid == selfPid);
        sig.isSystemRoot = info.isSystemRoot;
        sig.isDetectedGame = (options.detectedGamePid != 0 && info.pid == options.detectedGamePid);
        sig.inProtectedTree = info.inProtectedTree;
        sig.isRecentlyFocused = info.isRecentlyFocused;
        sig.hasActiveAudio = info.hasActiveAudio;
        sig.hasWindow = info.hasWindow;
        sig.hasVisibleWindow = info.hasVisibleWindow;
        sig.isMinimized = info.isMinimized;
        sig.isOccluded = info.isOccluded;
        sig.memoryPressureHigh = pressureTrim;
        sig.cpuPercent = info.cpuPercent;
        sig.privateBytes = info.privateBytes;

        const SessionProcessAction action = ClassifyProcessForSession(sig);
        if (action == SessionProcessAction::None) {
            if (info.hasVisibleWindow || info.hasActiveAudio || info.inProtectedTree ||
                info.isRecentlyFocused || IsEssentialUserAppName(info.name) ||
                info.cpuPercent >= kActiveWorkloadCpuPercent) {
                st.shieldedCount += 1;
            }
            continue;
        }
        SavedProcessState saved;
        bool trimmed = false;
        if (ApplyProcessAction(info, action, saved, trimmed)) {
            if (action == SessionProcessAction::BoostGame) {
                st.boostedGameName = info.name;
            }
            if (trimmed) {
                st.trimmedCount += 1;
            }
            st.managedProcesses.emplace(info.pid, std::move(saved));
        }
    }

    // Optional elevated Standby List purge under real memory pressure.
    if (pressureStandby) {
        st.standbyPurged = RequestElevatedStandbyListPurge();
    }

    if (!st.powerPlanBoosted) {
        ActivatePowerAndGameModeLocked(st, options.boostPowerPlan);
    }
    if (options.boostFans && !st.savedFans.active) {
        static_cast<void>(TryActivateFanBoost(st.savedFans));
    }

    uint64_t availAfter = 0;
    uint64_t totalAfter = 0;
    if (haveMemBefore && QuerySystemMemory(availAfter, totalAfter) && availAfter > availBefore) {
        st.reclaimedBytes = availAfter - availBefore;
    }

    st.activationMs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count());
    SyncSessionFlagsLocked(st);
    return BuildSessionSnapshotLocked(st);
}

BoostSessionSnapshot PerfBoost::RefreshSession(const BoostSessionOptions& options) {
    BoostSessionState& st = SessionState();
    if (!st.active.load(std::memory_order_acquire)) {
        return {};
    }

    // Collect already-managed PIDs so CaptureSessionSnapshot skips CPU sampling
    // for them (and sleeps 0 ms when no newly spawned candidates exist).
    std::unordered_set<DWORD> alreadyManaged;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.active.load(std::memory_order_acquire)) {
            return {};
        }
        alreadyManaged.reserve(st.managedProcesses.size());
        for (const auto& [pid, saved] : st.managedProcesses) {
            alreadyManaged.insert(pid);
        }
    }

    const SystemProcessSnapshot snap = CaptureSessionSnapshot(
        options.protectedForegroundPid, options.detectedGamePid, false,
        &options.recentForegroundPids, 100, false, false, &alreadyManaged);

    std::lock_guard<std::mutex> lock(st.mutex);
    if (!st.active.load(std::memory_order_acquire)) {
        return {};
    }

    std::unordered_map<DWORD, const LiveProcessInfo*> liveByPid;
    liveByPid.reserve(snap.processes.size());
    for (const LiveProcessInfo& info : snap.processes) {
        liveByPid.emplace(info.pid, &info);
    }

    // 1. Immediately un-throttle any managed process that exited, became
    //    active/visible/recent/audio/busy, or entered the active process tree.
    const DWORD selfPid = GetCurrentProcessId();
    for (auto it = st.managedProcesses.begin(); it != st.managedProcesses.end();) {
        const auto liveIt = liveByPid.find(it->first);
        if (liveIt == liveByPid.end()) {
            if (it->second.isGameBoost) {
                st.boostedGameName.clear();
            }
            it = st.managedProcesses.erase(it);
            continue;
        }
        const LiveProcessInfo& info = *liveIt->second;
        ProcessBoostSignals sig{};
        sig.pid = static_cast<uint32_t>(info.pid);
        sig.exeName = info.name;
        sig.isSelf = (info.pid == selfPid);
        sig.isSystemRoot = info.isSystemRoot;
        sig.isDetectedGame = (options.detectedGamePid != 0 && info.pid == options.detectedGamePid);
        sig.inProtectedTree = info.inProtectedTree;
        sig.isRecentlyFocused = info.isRecentlyFocused;
        sig.hasActiveAudio = info.hasActiveAudio;
        sig.hasWindow = info.hasWindow;
        sig.hasVisibleWindow = info.hasVisibleWindow;
        sig.isMinimized = info.isMinimized;
        sig.isOccluded = info.isOccluded;
        sig.cpuPercent = info.cpuPercent;
        sig.privateBytes = info.privateBytes;

        const SessionProcessAction desired = ClassifyProcessForSession(sig);
        const bool keep = it->second.isGameBoost
            ? (desired == SessionProcessAction::BoostGame)
            : (desired == SessionProcessAction::ThrottleBackground ||
               desired == SessionProcessAction::ThrottleAndTrim);
        if (!keep) {
            RestoreOneProcess(it->second);
            if (it->second.isGameBoost) {
                st.boostedGameName.clear();
            }
            it = st.managedProcesses.erase(it);
        } else {
            it->second.privateBytes = info.privateBytes;
            ++it;
        }
    }

    // 2. Apply boost to a newly detected game and EcoQoS throttle to newly
    //    spawned idle background processes (never re-trimming repeatedly).
    st.shieldedCount = 0;
    for (const LiveProcessInfo& info : snap.processes) {
        if (st.managedProcesses.contains(info.pid)) {
            continue;
        }
        ProcessBoostSignals sig{};
        sig.pid = static_cast<uint32_t>(info.pid);
        sig.exeName = info.name;
        sig.isSelf = (info.pid == selfPid);
        sig.isSystemRoot = info.isSystemRoot;
        sig.isDetectedGame = (options.detectedGamePid != 0 && info.pid == options.detectedGamePid);
        sig.inProtectedTree = info.inProtectedTree;
        sig.isRecentlyFocused = info.isRecentlyFocused;
        sig.hasActiveAudio = info.hasActiveAudio;
        sig.hasWindow = info.hasWindow;
        sig.hasVisibleWindow = info.hasVisibleWindow;
        sig.isMinimized = info.isMinimized;
        sig.isOccluded = info.isOccluded;
        sig.memoryPressureHigh = false;  // Periodic refresh never re-trims working sets.
        sig.cpuPercent = info.cpuPercent;
        sig.privateBytes = info.privateBytes;

        const SessionProcessAction action = ClassifyProcessForSession(sig);
        if (action == SessionProcessAction::None) {
            if (info.hasVisibleWindow || info.hasActiveAudio || info.inProtectedTree ||
                info.isRecentlyFocused || IsEssentialUserAppName(info.name) ||
                info.cpuPercent >= kActiveWorkloadCpuPercent) {
                st.shieldedCount += 1;
            }
            continue;
        }
        SavedProcessState saved;
        bool trimmed = false;
        if (ApplyProcessAction(info, action, saved, trimmed)) {
            if (action == SessionProcessAction::BoostGame) {
                st.boostedGameName = info.name;
            }
            st.managedProcesses.emplace(info.pid, std::move(saved));
        }
    }

    SyncSessionFlagsLocked(st);
    return BuildSessionSnapshotLocked(st);
}

bool PerfBoost::HasThrottledProcesses() noexcept {
    return SessionState().hasThrottledProcesses.load(std::memory_order_acquire);
}

bool PerfBoost::MayNeedFocusRestore(DWORD pid) noexcept {
    if (pid == 0) {
        return false;
    }
    BoostSessionState& st = SessionState();
    if (!st.hasThrottledProcesses.load(std::memory_order_acquire)) {
        return false;
    }
    std::lock_guard<std::mutex> lock(st.mutex);
    const auto it = st.managedProcesses.find(pid);
    if (it != st.managedProcesses.end() && !it->second.isGameBoost) {
        return true;
    }
    return st.throttledParentPids.contains(pid);
}

bool PerfBoost::RestoreProcessAndTree(DWORD pid, BoostSessionSnapshot& outSnap) {
    BoostSessionState& st = SessionState();
    if (pid == 0 || !st.hasThrottledProcesses.load(std::memory_order_acquire)) {
        return false;
    }

    // Fast path: check under lock before touching TH32CS_SNAPPROCESS.
    bool needTreeScan = false;
    bool restoredAny = false;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        const auto selfIt = st.managedProcesses.find(pid);
        const bool selfThrottled = (selfIt != st.managedProcesses.end() && !selfIt->second.isGameBoost);
        const bool hasThrottledChild = st.throttledParentPids.contains(pid);
        if (!selfThrottled && !hasThrottledChild) {
            return false;
        }
        if (selfThrottled && !hasThrottledChild &&
            (selfIt->second.parentPid == 0 || !st.managedProcesses.contains(selfIt->second.parentPid))) {
            // Single-process app: restore directly with 0 TH32CS_SNAPPROCESS!
            RestoreOneProcess(selfIt->second);
            st.managedProcesses.erase(selfIt);
            SyncSessionFlagsLocked(st);
            outSnap = BuildSessionSnapshotLocked(st);
            return true;
        }
        needTreeScan = true;
    }

    if (!needTreeScan) {
        return false;
    }

    // Multi-process app: resolve non-shell process tree with zero-alloc flat
    // CollectProtectedPids and restore every matching isolated process.
    std::vector<uint32_t> restorePids;
    HANDLE toolhelp = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (toolhelp != INVALID_HANDLE_VALUE) {
        std::vector<ProcessLink> links;
        links.reserve(256);
        PROCESSENTRY32W entry{};
        entry.dwSize = sizeof(entry);
        for (BOOL more = Process32FirstW(toolhelp, &entry); more != FALSE;
             more = Process32NextW(toolhelp, &entry)) {
            if (entry.th32ProcessID != 0 && entry.th32ProcessID != 4) {
                links.push_back({static_cast<uint32_t>(entry.th32ProcessID),
                    static_cast<uint32_t>(entry.th32ParentProcessID),
                    IsShellRootProcessName(entry.szExeFile)});
            }
        }
        CloseHandle(toolhelp);
        CollectProtectedPids(links, {static_cast<uint32_t>(pid)}, restorePids);
    } else {
        restorePids.push_back(static_cast<uint32_t>(pid));
    }

    std::lock_guard<std::mutex> lock(st.mutex);
    for (uint32_t targetPid : restorePids) {
        const auto it = st.managedProcesses.find(static_cast<DWORD>(targetPid));
        if (it != st.managedProcesses.end() && !it->second.isGameBoost) {
            RestoreOneProcess(it->second);
            st.managedProcesses.erase(it);
            restoredAny = true;
        }
    }
    if (!restoredAny) {
        return false;
    }
    SyncSessionFlagsLocked(st);
    outSnap = BuildSessionSnapshotLocked(st);
    return true;
}

BoostSessionSnapshot PerfBoost::RevertPowerAndFans() {
    BoostSessionState& st = SessionState();
    std::lock_guard<std::mutex> lock(st.mutex);
    RestorePowerAndGameModeLocked(st);
    st.activePowerLabel = L"Normal";
    RestoreFanBoost(st.savedFans);
    st.savedFans = {};
    SyncSessionFlagsLocked(st);
    return BuildSessionSnapshotLocked(st);
}

void PerfBoost::DeactivateSession() noexcept {
    try {
        BoostSessionState& st = SessionState();
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.active.load(std::memory_order_acquire) && st.managedProcesses.empty() &&
            !st.savedPowerSchemeValid && !st.savedPowerOverlayValid && !st.savedGameModeValid &&
            !st.savedFans.active) {
            return;
        }
        for (const auto& [pid, saved] : st.managedProcesses) {
            RestoreOneProcess(saved);
        }
        st.managedProcesses.clear();
        RestorePowerAndGameModeLocked(st);
        RestoreFanBoost(st.savedFans);
        st.savedFans = {};
        st.boostedGameName.clear();
        st.standbyPurged = false;
        st.trimmedCount = 0;
        st.reclaimedBytes = 0;
        st.shieldedCount = 0;
        st.autoActivated = false;
        st.hasThrottledProcesses.store(false, std::memory_order_release);
        st.active.store(false, std::memory_order_release);
    } catch (...) {
    }
}

bool PerfBoost::IsSessionActive() noexcept {
    return SessionState().active.load(std::memory_order_acquire);
}

BoostSessionSnapshot PerfBoost::CurrentSessionSnapshot() {
    BoostSessionState& st = SessionState();
    std::lock_guard<std::mutex> lock(st.mutex);
    return BuildSessionSnapshotLocked(st);
}

std::vector<BoostProcess> PerfBoost::EnumerateClosableCandidates(
    DWORD protectedForegroundPid, DWORD detectedGamePid) {
    const SystemProcessSnapshot snap =
        CaptureSessionSnapshot(protectedForegroundPid, detectedGamePid, true, nullptr, 0, true, false);

    std::vector<BoostProcess> processes;
    processes.reserve(snap.processes.size());
    for (const LiveProcessInfo& info : snap.processes) {
        if (info.inProtectedTree || info.hasActiveAudio || IsProtectedExecutable(info.exePath)) {
            continue;
        }
        // Never propose closing an app with an active visible window on screen.
        if (info.hasVisibleWindow && !info.isMinimized) {
            continue;
        }
        BoostProcess candidate;
        candidate.pid = info.pid;
        candidate.name = info.name;
        candidate.exePath = info.exePath;
        candidate.windowTitle = info.windowTitle;
        candidate.hasWindow = info.hasWindow;
        candidate.hasVisibleWindow = info.hasVisibleWindow;
        candidate.isMinimized = info.isMinimized;
        candidate.isOccluded = info.isOccluded;
        candidate.hasActiveAudio = info.hasActiveAudio;
        candidate.inProtectedTree = info.inProtectedTree;
        candidate.memoryBytes = info.privateBytes;
        candidate.ageSeconds = info.ageSeconds;
        processes.push_back(std::move(candidate));
    }

    if (processes.empty()) {
        return {};
    }

    // Sample CPU across ALL closable candidates before capping so high-CPU /
    // low-RAM background hogs are never dropped before sampling.
    SYSTEM_INFO systemInfo{};
    GetSystemInfo(&systemInfo);
    const DWORD processorCount = (std::max)(1UL, systemInfo.dwNumberOfProcessors);
    std::unordered_map<DWORD, uint64_t> firstSample;
    firstSample.reserve(processes.size());
    for (const BoostProcess& candidate : processes) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, candidate.pid);
        if (process == nullptr) {
            continue;
        }
        firstSample.emplace(candidate.pid, CpuTime100ns(process));
        CloseHandle(process);
    }
    Sleep(kCpuSampleDelayMs);
    for (BoostProcess& candidate : processes) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, candidate.pid);
        if (process == nullptr) {
            continue;
        }
        const uint64_t second = CpuTime100ns(process);
        CloseHandle(process);
        const auto first = firstSample.find(candidate.pid);
        if (first == firstSample.end() || second < first->second) {
            continue;
        }
        const double deltaMs = static_cast<double>(second - first->second) / 10000.0;
        candidate.cpuPercent = deltaMs / static_cast<double>(kCpuSampleDelayMs) * 100.0 /
            static_cast<double>(processorCount);
    }

    // Rank by composite private-memory + CPU impact score.
    std::ranges::sort(processes, [](const BoostProcess& a, const BoostProcess& b) {
        return CandidateImpactScore(a.memoryBytes, a.cpuPercent) >
            CandidateImpactScore(b.memoryBytes, b.cpuPercent);
    });
    if (processes.size() > kMaxCandidates) {
        processes.resize(kMaxCandidates);
    }
    return processes;
}

std::vector<BoostProcess> PerfBoost::SelectSafeCleanupTargets(
    const std::vector<BoostProcess>& candidates) {
    // Capture live visible executables across the entire system so helpers of
    // active windowed apps are never touched.
    const SystemProcessSnapshot snap =
        CaptureSessionSnapshot(0, 0, false, nullptr, 0, false, true);
    const DWORD selfPid = GetCurrentProcessId();

    std::vector<BoostProcess> selected;
    for (const BoostProcess& candidate : candidates) {
        if (selected.size() >= kCleanupMaxTargets) {
            break;
        }
        CleanupCandidateSignals sig{};
        sig.pid = static_cast<uint32_t>(candidate.pid);
        sig.exeName = candidate.name;
        sig.isSelf = (candidate.pid == selfPid);
        sig.isSystemRoot = !candidate.exePath.empty() && IsUnderSystemRoot(candidate.exePath);
        sig.inProtectedTree = candidate.inProtectedTree || snap.IsProtectedPid(candidate.pid);
        sig.hasActiveAudio = candidate.hasActiveAudio;
        sig.hasWindow = candidate.hasWindow;
        sig.hasVisibleWindow = candidate.hasVisibleWindow;
        sig.isMinimized = candidate.isMinimized;
        sig.exeHasAnyVisibleWindow = !candidate.exePath.empty() &&
            snap.exesWithVisibleWindows.contains(ToLower(candidate.exePath));
        sig.cpuPercent = candidate.cpuPercent;
        sig.ageSeconds = candidate.ageSeconds;
        if (IsSafeForLocalCleanup(sig)) {
            selected.push_back(candidate);
        }
    }
    return selected;
}

namespace {

struct CloseWalk {
    DWORD pid = 0;
    std::vector<HWND>* windows = nullptr;
};

BOOL CALLBACK CollectPidWindows(HWND window, LPARAM data) {
    auto* walk = reinterpret_cast<CloseWalk*>(data);
    if (GetWindow(window, GW_OWNER) != nullptr) {
        return TRUE;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    if (pid == walk->pid) {
        walk->windows->push_back(window);
    }
    return TRUE;
}

bool ProcessStillAlive(DWORD pid, const std::unordered_set<DWORD>& livePids) {
    return livePids.find(pid) != livePids.end();
}

}  // namespace

BoostCloseResult PerfBoost::CloseTargets(const std::vector<BoostProcess>& targets,
    bool allowTerminateWindowless, DWORD protectedForegroundPid, DWORD detectedGamePid) {
    BoostCloseResult result;
    if (targets.empty()) {
        return result;
    }

    const DWORD selfPid = GetCurrentProcessId();
    DWORD selfSession = 0;
    ProcessIdToSessionId(selfPid, &selfSession);

    // Fresh system-wide Active-App Shield and visible-window executable set
    // across ALL live processes (not just `targets`), fixing the helper bug.
    const SystemProcessSnapshot liveSnap =
        CaptureSessionSnapshot(protectedForegroundPid, detectedGamePid, false, nullptr, 0, false, true);

    std::unordered_map<DWORD, const LiveProcessInfo*> liveByPid;
    liveByPid.reserve(liveSnap.processes.size());
    for (const LiveProcessInfo& info : liveSnap.processes) {
        liveByPid.emplace(info.pid, &info);
    }

    struct Attempted {
        DWORD pid = 0;
        uint64_t memoryBytes = 0;
        const std::wstring* name = nullptr;
    };
    std::vector<Attempted> attempted;

    for (const BoostProcess& target : targets) {
        if (target.pid == 0 || target.pid == 4 || target.pid == selfPid ||
            liveSnap.IsProtectedPid(target.pid)) {
            continue;
        }
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, target.pid);
        if (process == nullptr) {
            if (!target.exePath.empty()) {
                result.closed += 1;
                result.freedBytes += target.memoryBytes;
                MergeBoostReportItem(result.items, target.name, target.memoryBytes);
            }
            continue;
        }
        const std::wstring livePath = ProcessImagePath(process);
        DWORD liveSession = 0;
        ProcessIdToSessionId(target.pid, &liveSession);
        const bool sameImage =
            !livePath.empty() && EqualInsensitive(livePath, target.exePath);
        CloseHandle(process);
        if (!sameImage || liveSession != selfSession || IsProtectedExecutable(livePath)) {
            continue;
        }

        // Re-check active audio and visible unminimized state right before closing.
        if (const auto liveIt = liveByPid.find(target.pid); liveIt != liveByPid.end()) {
            const LiveProcessInfo& live = *liveIt->second;
            if (live.hasActiveAudio || (live.hasVisibleWindow && !live.isMinimized)) {
                continue;
            }
        }

        std::vector<HWND> windows;
        CloseWalk walk{target.pid, &windows};
        EnumWindows(&CollectPidWindows, reinterpret_cast<LPARAM>(&walk));

        if (!windows.empty()) {
            for (HWND window : windows) {
                if (IsWindow(window) != FALSE) {
                    PostMessageW(window, WM_CLOSE, 0, 0);
                }
            }
            attempted.push_back({target.pid, target.memoryBytes, &target.name});
            continue;
        }

        if (!allowTerminateWindowless) {
            continue;
        }
        if (liveSnap.exesWithVisibleWindows.contains(ToLower(livePath))) {
            continue;  // Helper/renderer of an active windowed app: never terminate.
        }
        HANDLE terminable = OpenProcess(PROCESS_TERMINATE, FALSE, target.pid);
        if (terminable == nullptr) {
            continue;
        }
        const BOOL ended = TerminateProcess(terminable, 1);
        CloseHandle(terminable);
        if (ended != FALSE) {
            attempted.push_back({target.pid, target.memoryBytes, &target.name});
        }
    }

    if (attempted.empty()) {
        return result;
    }

    // Give graceful WM_CLOSE a moment, then confirm who actually exited so
    // the reported count reflects reality instead of intent.
    Sleep(1000);
    std::unordered_set<DWORD> livePids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry{sizeof(entry)};
        for (BOOL more = Process32FirstW(snapshot, &entry); more != FALSE;
             more = Process32NextW(snapshot, &entry)) {
            livePids.insert(entry.th32ProcessID);
        }
        CloseHandle(snapshot);
    }
    for (const Attempted& attempt : attempted) {
        if (!ProcessStillAlive(attempt.pid, livePids)) {
            result.closed += 1;
            result.freedBytes += attempt.memoryBytes;
            MergeBoostReportItem(result.items, *attempt.name, attempt.memoryBytes);
        }
    }
    return result;
}


namespace {

// Soft heuristic categories when the TypeSafe API key is missing: optional
// non-gaming auto-launchers only (never gaming launchers, voice chat,
// peripheral drivers, or active system agents).
bool LooksLikeOptionalStartupSoftHeuristic(const std::wstring& lowerValue,
    const std::wstring& lowerExe) {
    if (IsHardProtectedStartupName(lowerValue) || IsHardProtectedStartupName(lowerExe)) {
        return false;
    }
    static const wchar_t* const kSoft[] = {
        L"skype", L"teams", L"slack", L"telegram", L"whatsapp",
        L"msedge", L"chrome", L"firefox", L"opera", L"brave", L"vivaldi",
        L"spotify", L"applemusic", L"onedrive", L"dropbox", L"adobeupdater",
        L"ccxprocess", L"creative cloud", L"jusched",
    };
    for (const wchar_t* token : kSoft) {
        if (lowerValue.find(token) != std::wstring::npos ||
            lowerExe.find(token) != std::wstring::npos) {
            return true;
        }
    }
    return false;
}

std::wstring ResolveShortcutTarget(const std::wstring& lnkPath) {
    const HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool comOwned = SUCCEEDED(comHr);
    if (FAILED(comHr) && comHr != RPC_E_CHANGED_MODE) {
        return {};
    }
    std::wstring resolved;
    IShellLinkW* link = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
            IID_IShellLinkW, reinterpret_cast<void**>(&link))) &&
        link != nullptr) {
        IPersistFile* file = nullptr;
        if (SUCCEEDED(link->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&file))) &&
            file != nullptr) {
            if (SUCCEEDED(file->Load(lnkPath.c_str(), STGM_READ))) {
                wchar_t target[MAX_PATH]{};
                if (SUCCEEDED(link->GetPath(target, MAX_PATH, nullptr, SLGP_RAWPATH)) &&
                    target[0] != L'\0') {
                    resolved = target;
                }
            }
            file->Release();
        }
        link->Release();
    }
    if (comOwned) {
        CoUninitialize();
    }
    return resolved;
}

std::wstring ExpandEnv(const std::wstring& value) {
    if (value.find(L'%') == std::wstring::npos) {
        return value;
    }
    const DWORD needed = ExpandEnvironmentStringsW(value.c_str(), nullptr, 0);
    if (needed == 0) {
        return value;
    }
    std::wstring expanded(needed, L'\0');
    const DWORD written = ExpandEnvironmentStringsW(value.c_str(), expanded.data(), needed);
    if (written == 0 || written > needed) {
        return value;
    }
    expanded.resize(written > 0 ? written - 1U : 0);
    return expanded;
}

std::wstring ExecutableFromCommand(std::wstring command) {
    while (!command.empty() && iswspace(command.front())) {
        command.erase(command.begin());
    }
    if (command.empty()) {
        return {};
    }
    std::wstring path;
    if (command.front() == L'"') {
        const size_t end = command.find(L'"', 1);
        if (end == std::wstring::npos) {
            return {};
        }
        path = command.substr(1, end - 1);
    } else {
        size_t end = 0;
        while (end < command.size() && !iswspace(command[end])) {
            ++end;
        }
        path = command.substr(0, end);
    }
    return ExpandEnv(path);
}

bool StartupApprovedIsEnabled(HKEY root, const wchar_t* approvedPath, const std::wstring& valueName,
    REGSAM wowAccess) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, approvedPath, 0, KEY_QUERY_VALUE | wowAccess, &key) != ERROR_SUCCESS) {
        return true;
    }
    BYTE data[16]{};
    DWORD dataSize = sizeof(data);
    DWORD type = 0;
    const LONG queried =
        RegQueryValueExW(key, valueName.c_str(), nullptr, &type, data, &dataSize);
    RegCloseKey(key);
    if (queried != ERROR_SUCCESS || type != REG_BINARY || dataSize < 1) {
        return true;
    }
    return data[0] == 0x02;
}

bool WriteStartupApprovedState(HKEY root, const wchar_t* approvedPath,
    const std::wstring& valueName, REGSAM wowAccess, bool enable) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(root, approvedPath, 0, nullptr, 0, KEY_SET_VALUE | wowAccess, nullptr, &key,
            nullptr) != ERROR_SUCCESS) {
        return false;
    }
    BYTE blob[12]{};
    blob[0] = enable ? 0x02 : 0x03;
    if (!enable) {
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        std::memcpy(blob + 4, &now, sizeof(now));
    }
    const LONG written =
        RegSetValueExW(key, valueName.c_str(), 0, REG_BINARY, blob, sizeof(blob));
    RegCloseKey(key);
    return written == ERROR_SUCCESS;
}

void CollectRunEntries(HKEY root, const wchar_t* runPath, const wchar_t* approvedPath,
    REGSAM wowAccess, std::vector<BoostStartupEntry>& out) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(root, runPath, 0, KEY_QUERY_VALUE | wowAccess, &key) != ERROR_SUCCESS) {
        return;
    }
    DWORD valueCount = 0;
    DWORD maxName = 0;
    DWORD maxData = 0;
    if (RegQueryInfoKeyW(key, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &valueCount,
            &maxName, &maxData, nullptr, nullptr) != ERROR_SUCCESS) {
        RegCloseKey(key);
        return;
    }
    std::wstring name(maxName + 1U, L'\0');
    std::vector<BYTE> data(maxData + 2U);
    for (DWORD index = 0; index < valueCount; ++index) {
        DWORD nameSize = maxName + 1U;
        DWORD dataSize = static_cast<DWORD>(data.size());
        DWORD type = 0;
        const LONG enumerated = RegEnumValueW(key, index, name.data(), &nameSize, nullptr, &type,
            data.data(), &dataSize);
        if (enumerated != ERROR_SUCCESS) {
            continue;
        }
        name.resize(nameSize);
        if (type != REG_SZ && type != REG_EXPAND_SZ) {
            name.assign(maxName + 1U, L'\0');
            continue;
        }
        const size_t charCount = dataSize / sizeof(wchar_t);
        std::wstring command(
            reinterpret_cast<wchar_t*>(data.data()), charCount > 0 ? charCount - 1U : 0);
        BoostStartupEntry entry;
        entry.valueName = name;
        entry.exePath = ExecutableFromCommand(command);
        entry.exeName = FileNameOfStr(ToLower(entry.exePath));
        entry.approvedRoot = root;
        entry.approvedPath = approvedPath;
        entry.wowAccess = wowAccess;
        const std::wstring lowerName = ToLower(entry.valueName);
        if (IsHardProtectedStartupName(lowerName) || IsHardProtectedStartupName(entry.exeName)) {
            name.assign(maxName + 1U, L'\0');
            continue;
        }
        entry.enabled =
            StartupApprovedIsEnabled(root, approvedPath, entry.valueName, wowAccess);
        if (!entry.enabled) {
            name.assign(maxName + 1U, L'\0');
            continue;
        }
        out.push_back(std::move(entry));
        name.assign(maxName + 1U, L'\0');
    }
    RegCloseKey(key);
}

void CollectStartupFolderEntries(HKEY approvedRoot, const wchar_t* approvedPath,
    const std::wstring& folderPath, std::vector<BoostStartupEntry>& out) {
    const std::wstring pattern = folderPath + L"\\*";
    WIN32_FIND_DATAW findData{};
    HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
            continue;
        }
        const std::wstring fileName = findData.cFileName;
        if (fileName == L"." || fileName == L"..") {
            continue;
        }
        BoostStartupEntry entry;
        entry.valueName = fileName;
        entry.exePath = folderPath + L"\\" + fileName;
        entry.exeName = ToLower(fileName);
        if (EndsWithIgnoreCase(entry.exeName, L".lnk")) {
            const std::wstring target = ExpandEnv(ResolveShortcutTarget(entry.exePath));
            if (!target.empty()) {
                entry.exePath = target;
                entry.exeName = FileNameOfStr(ToLower(target));
            }
        }
        entry.approvedRoot = approvedRoot;
        entry.approvedPath = approvedPath;
        entry.wowAccess = 0;
        const std::wstring stem = [&]() {
            const size_t dot = entry.exeName.find_last_of(L'.');
            return dot == std::wstring::npos ? entry.exeName : entry.exeName.substr(0, dot);
        }();
        if (IsHardProtectedStartupName(ToLower(fileName)) || IsHardProtectedStartupName(stem) ||
            IsHardProtectedStartupName(entry.exeName)) {
            continue;
        }
        entry.enabled =
            StartupApprovedIsEnabled(approvedRoot, approvedPath, entry.valueName, 0);
        if (!entry.enabled) {
            continue;
        }
        out.push_back(std::move(entry));
    } while (FindNextFileW(find, &findData) != FALSE);
    FindClose(find);
}

void AttachRunningSignals(std::vector<BoostStartupEntry>& entries) {
    std::unordered_map<std::wstring, std::vector<size_t>> byExe;
    for (size_t index = 0; index < entries.size(); ++index) {
        if (!entries[index].exeName.empty()) {
            byExe[entries[index].exeName].push_back(index);
        }
    }
    if (byExe.empty()) {
        return;
    }

    const SystemProcessSnapshot snap = CaptureSessionSnapshot(0, 0, false, nullptr, 0, true, false);
    std::vector<std::pair<DWORD, size_t>> matchedPids;
    std::unordered_map<DWORD, uint64_t> firstCpu;
    for (const LiveProcessInfo& info : snap.processes) {
        const std::wstring lowerName = ToLower(info.name);
        const auto found = byExe.find(lowerName);
        if (found == byExe.end()) {
            continue;
        }
        for (size_t idx : found->second) {
            BoostStartupEntry& entry = entries[idx];
            entry.hasRunningProcess = true;
            entry.hasWindow = entry.hasWindow || (info.hasVisibleWindow && !info.isMinimized);
            entry.memoryBytes += info.privateBytes;
            if (info.ageSeconds > entry.ageSeconds) {
                entry.ageSeconds = info.ageSeconds;
            }
        }
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info.pid);
        if (process != nullptr) {
            firstCpu.emplace(info.pid, CpuTime100ns(process));
            CloseHandle(process);
            for (size_t idx : found->second) {
                matchedPids.emplace_back(info.pid, idx);
            }
        }
    }
    if (firstCpu.empty()) {
        return;
    }
    constexpr DWORD kStartupCpuDelayMs = 200;
    Sleep(kStartupCpuDelayMs);
    SYSTEM_INFO sysInfo{};
    GetSystemInfo(&sysInfo);
    const DWORD cpus = (std::max)(1UL, sysInfo.dwNumberOfProcessors);
    std::unordered_map<DWORD, double> pidCpu;
    for (const auto& [pid, first] : firstCpu) {
        HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (process == nullptr) {
            continue;
        }
        const uint64_t second = CpuTime100ns(process);
        CloseHandle(process);
        if (second >= first) {
            const double deltaMs = static_cast<double>(second - first) / 10000.0;
            pidCpu[pid] = deltaMs / static_cast<double>(kStartupCpuDelayMs) * 100.0 /
                static_cast<double>(cpus);
        }
    }
    for (const auto& [pid, idx] : matchedPids) {
        const auto it = pidCpu.find(pid);
        if (it != pidCpu.end()) {
            entries[idx].cpuPercent += it->second;
        }
    }
}

BoostStartupResult EndAssociatedProcesses(const std::unordered_set<std::wstring>& endExeNames,
    DWORD protectedForegroundPid) {
    BoostStartupResult result;
    if (endExeNames.empty()) {
        return result;
    }
    const SystemProcessSnapshot liveSnap =
        CaptureSessionSnapshot(protectedForegroundPid, 0, false, nullptr, 0, false, true);
    const DWORD selfPid = GetCurrentProcessId();

    struct Attempted {
        DWORD pid = 0;
        uint64_t memoryBytes = 0;
        std::wstring name;
    };
    std::vector<Attempted> attempted;

    for (const LiveProcessInfo& info : liveSnap.processes) {
        if (info.pid == 0 || info.pid == 4 || info.pid == selfPid || info.inProtectedTree ||
            info.hasActiveAudio) {
            continue;
        }
        const std::wstring lowerName = ToLower(info.name);
        if (!endExeNames.contains(lowerName)) {
            continue;
        }
        if (IsHardProtectedStartupName(lowerName) || PerfBoost::IsProtectedExecutable(info.exePath)) {
            continue;
        }
        // Never disrupt an app the user currently has open visibly on screen.
        if (info.hasVisibleWindow && !info.isMinimized) {
            continue;
        }
        if (info.hasWindow) {
            std::vector<HWND> windows;
            CloseWalk walk{info.pid, &windows};
            EnumWindows(&CollectPidWindows, reinterpret_cast<LPARAM>(&walk));
            for (HWND window : windows) {
                if (IsWindow(window) != FALSE) {
                    PostMessageW(window, WM_CLOSE, 0, 0);
                }
            }
            if (!windows.empty()) {
                attempted.push_back({info.pid, info.privateBytes, info.name});
            }
            continue;
        }
        // Never terminate a windowless helper while another instance of the
        // same executable owns an active visible window.
        if (!info.exePath.empty() && liveSnap.exesWithVisibleWindows.contains(ToLower(info.exePath))) {
            continue;
        }
        HANDLE terminable =
            OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, info.pid);
        if (terminable == nullptr) {
            continue;
        }
        const BOOL ended = TerminateProcess(terminable, 1);
        CloseHandle(terminable);
        if (ended != FALSE) {
            attempted.push_back({info.pid, info.privateBytes, info.name});
        }
    }

    if (attempted.empty()) {
        return result;
    }
    Sleep(800);
    std::unordered_set<DWORD> livePids;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot != INVALID_HANDLE_VALUE) {
        PROCESSENTRY32W entry{sizeof(entry)};
        for (BOOL more = Process32FirstW(snapshot, &entry); more != FALSE;
             more = Process32NextW(snapshot, &entry)) {
            livePids.insert(entry.th32ProcessID);
        }
        CloseHandle(snapshot);
    }
    for (const Attempted& attempt : attempted) {
        if (!ProcessStillAlive(attempt.pid, livePids)) {
            result.ended += 1;
            result.freedBytes += attempt.memoryBytes;
            MergeBoostReportItem(result.endedItems, attempt.name, attempt.memoryBytes);
        }
    }
    return result;
}

}  // namespace

std::vector<BoostStartupEntry> PerfBoost::EnumerateStartupCandidates() {
    std::vector<BoostStartupEntry> entries;
    try {
        CollectRunEntries(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run", 0,
            entries);
        CollectRunEntries(HKEY_LOCAL_MACHINE,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run",
            KEY_WOW64_64KEY, entries);
        CollectRunEntries(HKEY_LOCAL_MACHINE,
            L"Software\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run",
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32",
            KEY_WOW64_64KEY, entries);

        wchar_t appData[MAX_PATH]{};
        if (SUCCEEDED(
                SHGetFolderPathW(nullptr, CSIDL_STARTUP, nullptr, SHGFP_TYPE_CURRENT, appData))) {
            CollectStartupFolderEntries(HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder",
                appData, entries);
        }
        wchar_t commonStartup[MAX_PATH]{};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_STARTUP, nullptr, SHGFP_TYPE_CURRENT,
                commonStartup))) {
            CollectStartupFolderEntries(HKEY_LOCAL_MACHINE,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder",
                commonStartup, entries);
        }
        AttachRunningSignals(entries);
    } catch (...) {
        return {};
    }
    return entries;
}

std::vector<BoostStartupEntry> PerfBoost::SelectStartupHeuristic(
    const std::vector<BoostStartupEntry>& candidates) {
    std::vector<BoostStartupEntry> selected;
    for (const BoostStartupEntry& candidate : candidates) {
        if (LooksLikeOptionalStartupSoftHeuristic(ToLower(candidate.valueName),
                ToLower(candidate.exeName))) {
            selected.push_back(candidate);
        }
    }
    return selected;
}

BoostStartupResult PerfBoost::DisableStartupTargets(
    const std::vector<BoostStartupEntry>& targets, DWORD protectedForegroundPid) {
    BoostStartupResult result;
    try {
        std::unordered_set<std::wstring> endExeNames;
        for (const BoostStartupEntry& entry : targets) {
            const std::wstring lowerName = ToLower(entry.valueName);
            const std::wstring lowerExe = ToLower(entry.exeName);
            if (IsHardProtectedStartupName(lowerName) || IsHardProtectedStartupName(lowerExe)) {
                continue;
            }
            // Only end associated processes if StartupApproved actually succeeded
            // (avoids silently failing HKLM writes while still killing processes).
            if (WriteStartupApprovedState(entry.approvedRoot, entry.approvedPath.c_str(),
                    entry.valueName, entry.wowAccess, false)) {
                result.disabled += 1;
                result.disabledNames.push_back(entry.valueName);
                if (!entry.exeName.empty() && entry.exeName.find(L'.') != std::wstring::npos &&
                    !lowerExe.ends_with(L".lnk") && !lowerExe.ends_with(L".cmd") &&
                    !lowerExe.ends_with(L".bat")) {
                    endExeNames.insert(lowerExe);
                }
            }
        }
        const BoostStartupResult ended = EndAssociatedProcesses(endExeNames, protectedForegroundPid);
        result.ended = ended.ended;
        result.freedBytes = ended.freedBytes;
        result.endedItems = ended.endedItems;
    } catch (...) {
    }
    return result;
}

int PerfBoost::RestoreStartupTargets(const std::vector<BoostStartupEntry>& targets) {
    int restored = 0;
    try {
        for (const BoostStartupEntry& entry : targets) {
            if (WriteStartupApprovedState(entry.approvedRoot, entry.approvedPath.c_str(),
                    entry.valueName, entry.wowAccess, true)) {
                restored += 1;
            }
        }
    } catch (...) {
    }
    return restored;
}
