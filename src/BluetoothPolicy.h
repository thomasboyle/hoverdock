#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

namespace bluetooth_policy {

inline constexpr uint32_t kOpTimeoutMs = 20000;
inline constexpr uint32_t kStatusTimeoutMs = 2500;
inline constexpr uint32_t kPairTimeoutMs = 180000;
inline constexpr uint32_t kWinRtPollSliceMs = 5;
inline constexpr uint32_t kLinkPollMs = 50;
inline constexpr uint32_t kDisconnectWaitMs = 3000;
inline constexpr uint32_t kPageLinkWaitMs = 6000;
inline constexpr uint32_t kToggleLinkWaitMs = 5000;
inline constexpr uint32_t kToggleTotalWaitMs = 12000;
inline constexpr uint32_t kDisconnectGuardMs = 2000;
inline constexpr uint32_t kTaskJoinMs = 7000;
inline constexpr uint32_t kTaskChainWaitMs = 15000;
inline constexpr uint32_t kKsDisconnectWaitMs = 2000;
inline constexpr uint32_t kAudioReadyWaitMs = 2500;
inline constexpr uint32_t kAudioReadyRetryKsMs = 600;
inline constexpr uint32_t kAudioReadyPollMs = 40;
inline constexpr uint32_t kLeConnectTimeoutMs = 5000;
inline constexpr uint32_t kGeneralConnectFirstWaitMs = 3500;
inline constexpr uint32_t kGeneralConnectRetryWaitMs = 2000;
inline constexpr int kMaxRefreshRetries = 3;
inline constexpr uint32_t kRefreshRetryMs = 1500;
inline constexpr size_t kMaxPaired = 6;
inline constexpr size_t kMaxDiscovered = 4;
inline constexpr size_t kMaxTracked = 32;

// Pass 2 event-driven & performance flags.
inline constexpr bool kUseEventDrivenWinRtWait = true;
inline constexpr bool kUseEventDrivenAudioReadyWait = true;
inline constexpr bool kUseEventDrivenLinkRegister = true;
inline constexpr bool kCacheRadioHandles = true;
inline constexpr bool kReuseLinkWaitSession = true;
inline constexpr bool kPrewarmNotPresentEndpoints = true;
inline constexpr bool kCancelKsBetweenFilters = true;
inline constexpr bool kUseUncachedBleConnect = true;
inline constexpr bool kCheckBleGattStatus = true;
inline constexpr bool kStopBatteryWorkerOnBluetoothPage = true;
inline constexpr uint32_t kPageRetryNudgeMs = 2000;
inline constexpr uint32_t kGuardKsRedropWaitMs = 600;
inline constexpr int kGuardMaxRedrops = 2;
inline constexpr uint32_t kLinkPollUnregisteredMs = 15;
inline constexpr uint32_t kLinkPollRegisteredMs = 250;

enum class JobKind : uint8_t {
    Refresh,
    SetRadio,
    Connect,
    Disconnect,
    StartDiscovery,
    StopDiscovery,
    Pair,
    PostConnect,
    HfpPolicy,
    Quit,
};

struct Job {
    JobKind kind = JobKind::Refresh;
    bool enableRadio = false;
    std::wstring id;
    bool forcePaired = false;
};

struct RadioDevice {
    std::wstring id;
    std::wstring name;
    uint64_t address = 0;
    int signal = 0;
    bool connected = false;
    bool canPair = false;
    bool lowEnergy = false;
};

inline constexpr int8_t kHexLut[128] = {
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
     0, 1, 2, 3, 4, 5, 6, 7, 8, 9,-1,-1,-1,-1,-1,-1,
    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,10,11,12,13,14,15,-1,-1,-1,-1,-1,-1,-1,-1,-1,
    -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
};

[[nodiscard]] constexpr int HexValue(wchar_t character) noexcept {
    const unsigned u = static_cast<unsigned>(character);
    return u < 128u ? static_cast<int>(kHexLut[u]) : -1;
}

[[nodiscard]] constexpr wchar_t AsciiLower(wchar_t ch) noexcept {
    return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
}

[[nodiscard]] inline uint64_t ParseColonAddressAt(std::wstring_view text, size_t start) noexcept {
    if (start + 17 > text.size()) {
        return 0;
    }
    const wchar_t* p = text.data() + start;
    if (p[2] != L':' || p[5] != L':' || p[8] != L':' || p[11] != L':' || p[14] != L':') {
        return 0;
    }
    uint64_t addr = 0;
    for (int i = 0; i < 6; ++i) {
        const int hi = HexValue(p[i * 3]);
        const int lo = HexValue(p[i * 3 + 1]);
        if ((hi | lo) < 0) {
            return 0;
        }
        addr = (addr << 8U) | static_cast<uint64_t>((hi << 4) | lo);
    }
    return addr;
}

// Backwards scan: WinRT Bluetooth IDs put the target device MAC at the very end
// ("Bluetooth#Bluetooth<host>-<device>"), so scanning from size-17 hits on step 0.
[[nodiscard]] inline uint64_t ParseBluetoothAddress(std::wstring_view text) noexcept {
    const size_t len = text.size();
    if (len < 17) {
        return 0;
    }
    const wchar_t* data = text.data();
    size_t start = len - 17;
    for (;;) {
        if (data[start + 2] == L':') {
            const uint64_t addr = ParseColonAddressAt(text, start);
            if (addr != 0) {
                return addr;
            }
        }
        if (start == 0) {
            break;
        }
        --start;
    }
    return 0;
}

[[nodiscard]] inline uint64_t AddressFromTwelveHex(const wchar_t* hex) noexcept {
    if (hex == nullptr) {
        return 0;
    }
    uint64_t addr = 0;
    for (int index = 0; index < 6; ++index) {
        const int high = HexValue(hex[index * 2]);
        const int low = HexValue(hex[index * 2 + 1]);
        if ((high | low) < 0) {
            return 0;
        }
        addr = (addr << 8U) | static_cast<uint64_t>((high << 4) | low);
    }
    return addr;
}

[[nodiscard]] inline bool EqualsAsciiLower(const wchar_t* data, std::wstring_view lower) noexcept {
    for (size_t i = 0; i < lower.size(); ++i) {
        if (AsciiLower(data[i]) != lower[i]) {
            return false;
        }
    }
    return true;
}

// Single-pass underscore-anchored tag matcher preserving BLUETOOTHDEVICE_ > DEV_ priority.
[[nodiscard]] inline uint64_t AddressFromTaggedId(std::wstring_view text) noexcept {
    const size_t len = text.size();
    if (len < 16) {
        return 0;
    }
    const wchar_t* data = text.data();
    uint64_t devFallback = 0;
    const size_t lastUnderscore = len - 13;
    for (size_t i = 3; i <= lastUnderscore; ++i) {
        if (data[i] != L'_') {
            continue;
        }
        if (i >= 15 && EqualsAsciiLower(data + i - 15, L"bluetoothdevice")) {
            const uint64_t addr = AddressFromTwelveHex(data + i + 1);
            if (addr != 0) {
                return addr;
            }
        } else if (devFallback == 0 && EqualsAsciiLower(data + i - 3, L"dev")) {
            const uint64_t addr = AddressFromTwelveHex(data + i + 1);
            if (addr != 0) {
                devFallback = addr;
            }
        }
    }
    return devFallback;
}

[[nodiscard]] inline uint64_t ResolveAddress(uint64_t knownAddress, std::wstring_view id) noexcept {
    if (knownAddress != 0) {
        return knownAddress;
    }
    // WinRT AEP IDs ("Bluetooth#Bluetooth...-xx:xx:xx:xx:xx:xx") end in a colon MAC;
    // try the O(1) tail colon check before scanning for PnP tags.
    if (id.size() >= 17) {
        const uint64_t tail = ParseColonAddressAt(id, id.size() - 17);
        if (tail != 0) {
            return tail;
        }
    }
    const uint64_t tagged = AddressFromTaggedId(id);
    return tagged != 0 ? tagged : ParseBluetoothAddress(id);
}

[[nodiscard]] inline bool LooksLikeAddress(std::wstring_view name) noexcept {
    return name.size() == 17 && ParseColonAddressAt(name, 0) != 0;
}

[[nodiscard]] inline bool ContainsInsensitive(std::wstring_view text, std::wstring_view needle) noexcept {
    if (needle.empty() || text.empty() || needle.size() > text.size()) {
        return false;
    }
    const wchar_t firstLower = AsciiLower(needle[0]);
    const size_t last = text.size() - needle.size();
    const wchar_t* data = text.data();
    for (size_t start = 0; start <= last; ++start) {
        if (AsciiLower(data[start]) != firstLower) {
            continue;
        }
        bool match = true;
        for (size_t i = 1; i < needle.size(); ++i) {
            if (AsciiLower(data[start + i]) != AsciiLower(needle[i])) {
                match = false;
                break;
            }
        }
        if (match) {
            return true;
        }
    }
    return false;
}

// Single-pass trigger check for Hands-Free / Avrcp / Transport.
[[nodiscard]] inline bool IsProfileName(std::wstring_view name) noexcept {
    const size_t len = name.size();
    if (len < 5) {
        return false;
    }
    const wchar_t* data = name.data();
    for (size_t i = 0; i < len; ++i) {
        const wchar_t low = AsciiLower(data[i]);
        const size_t rem = len - i;
        if (low == L'a' && rem >= 5 && EqualsAsciiLower(data + i + 1, L"vrcp")) {
            return true;
        }
        if (low == L'h' && rem >= 10 && EqualsAsciiLower(data + i + 1, L"ands-free")) {
            return true;
        }
        if (low == L't' && rem >= 9 && EqualsAsciiLower(data + i + 1, L"ransport")) {
            return true;
        }
    }
    return false;
}

// Last-character gated suffix strip: rejects >90% of clean device names in 1 load.
[[nodiscard]] inline std::wstring StripProfileSuffix(std::wstring name) {
    for (;;) {
        const size_t len = name.size();
        if (len <= 11) {
            break;
        }
        const wchar_t last = AsciiLower(name[len - 1]);
        if (last == L't' && len > 16 &&
            EqualsAsciiLower(name.data() + (len - 16), L" avrcp transport")) {
            name.resize(len - 16);
            continue;
        }
        if (last == L'e' &&
            (EqualsAsciiLower(name.data() + (len - 11), L" hands-free") ||
                EqualsAsciiLower(name.data() + (len - 11), L" hands free"))) {
            name.resize(len - 11);
            continue;
        }
        break;
    }
    return name;
}

[[nodiscard]] inline bool SameDevice(const RadioDevice& left, const RadioDevice& right) noexcept {
    if (left.address != 0 && left.address == right.address) {
        return true;
    }
    const size_t n = left.id.size();
    return n != 0 && n == right.id.size() && left.id[n - 1] == right.id[n - 1] &&
        left.id == right.id;
}

[[nodiscard]] inline bool PreferDevice(const RadioDevice& candidate, const RadioDevice& current) noexcept {
    if (candidate.connected != current.connected) {
        return candidate.connected;
    }
    const bool candidateNamed = !candidate.name.empty() && !LooksLikeAddress(candidate.name);
    const bool currentNamed = !current.name.empty() && !LooksLikeAddress(current.name);
    if (candidateNamed != currentNamed) {
        return candidateNamed;
    }
    const bool candidateProfile = IsProfileName(candidate.name);
    const bool currentProfile = IsProfileName(current.name);
    if (candidateProfile != currentProfile) {
        return !candidateProfile;
    }
    if (candidate.lowEnergy != current.lowEnergy) {
        return !candidate.lowEnergy;
    }
    return candidate.name.size() > current.name.size();
}

inline void UpsertDevice(std::vector<RadioDevice>& list, RadioDevice device) {
    if (device.id.empty()) {
        return;
    }
    for (RadioDevice& existing : list) {
        if (!SameDevice(existing, device)) {
            continue;
        }
        if (PreferDevice(device, existing)) {
            if (device.name.empty()) {
                device.name = existing.name;
            }
            if (device.address == 0) {
                device.address = existing.address;
            }
            device.connected = device.connected || existing.connected;
            existing = std::move(device);
        } else {
            if (existing.name.empty()) {
                existing.name = device.name;
            }
            if (existing.address == 0) {
                existing.address = device.address;
            }
            existing.connected = existing.connected || device.connected;
            existing.canPair = existing.canPair || device.canPair;
            if (device.signal > existing.signal) {
                existing.signal = device.signal;
            }
        }
        return;
    }
    if (list.size() < kMaxTracked) {
        list.push_back(std::move(device));
    }
}

struct EnqueueOutcome {
    bool cancelInFlight = false;
    bool supersededQueued = false;
    bool preemptedRefresh = false;
    bool endedGuard = false;
    bool prioritizedAheadOfRefresh = false;
    bool coalesced = false;
};

[[nodiscard]] constexpr bool IsUserPriorityJob(JobKind kind) noexcept {
    return kind == JobKind::Connect || kind == JobKind::Disconnect || kind == JobKind::Pair ||
        kind == JobKind::SetRadio || kind == JobKind::StartDiscovery ||
        kind == JobKind::StopDiscovery || kind == JobKind::Quit;
}

// Pass 1 scheduling policy:
//   - User jobs (Connect/Disconnect/SetRadio/StartDiscovery/StopDiscovery/Pair)
//     preempt Refresh, DisconnectGuard, AND PostConnect (never stall up to 2.5 s).
//   - PostConnect always runs ahead of Refresh so audio routing + balance repair
//     happen immediately after ACL link-up without contending with FindAllAsync.
//   - Newest intent per device wins for Connect/Disconnect; newest scan intent wins
//     for StartDiscovery/StopDiscovery; newest radio intent wins for SetRadio.
inline EnqueueOutcome EnqueueJob(std::vector<Job>& queue, bool inflightActive,
    JobKind inflightKind, std::wstring_view inflightId, bool guardActive, Job job) {
    EnqueueOutcome outcome{};
    const bool isConnectOrDisconnect =
        job.kind == JobKind::Connect || job.kind == JobKind::Disconnect;
    const bool isDiscovery =
        job.kind == JobKind::StartDiscovery || job.kind == JobKind::StopDiscovery;
    const bool isUserAction = isConnectOrDisconnect || isDiscovery ||
        job.kind == JobKind::Pair || job.kind == JobKind::SetRadio;

    if (inflightActive) {
        if (isConnectOrDisconnect && inflightId == job.id) {
            const bool opposite =
                (inflightKind == JobKind::Connect && job.kind == JobKind::Disconnect) ||
                (inflightKind == JobKind::Disconnect && job.kind == JobKind::Connect) ||
                (inflightKind == JobKind::PostConnect && job.kind == JobKind::Disconnect);
            if (opposite) {
                outcome.cancelInFlight = true;
            }
        }
        if (isUserAction) {
            if (guardActive) {
                outcome.cancelInFlight = true;
                outcome.endedGuard = true;
            }
            if (inflightKind == JobKind::Refresh) {
                outcome.cancelInFlight = true;
                outcome.preemptedRefresh = true;
            } else if (inflightKind == JobKind::PostConnect) {
                outcome.cancelInFlight = true;
            }
        }
    }

    if (queue.empty()) {
        queue.push_back(std::move(job));
        return outcome;
    }

    if (job.kind == JobKind::Refresh) {
        for (Job& pending : queue) {
            if (pending.kind == JobKind::Refresh) {
                if (job.forcePaired) {
                    pending.forcePaired = true;
                }
                outcome.coalesced = true;
                return outcome;
            }
        }
        queue.push_back(std::move(job));
        return outcome;
    }

    if (isConnectOrDisconnect) {
        const size_t before = queue.size();
        std::erase_if(queue, [&](const Job& pending) {
            return (pending.kind == JobKind::Connect || pending.kind == JobKind::Disconnect ||
                       pending.kind == JobKind::PostConnect) &&
                pending.id == job.id;
        });
        outcome.supersededQueued = queue.size() != before;
    } else if (isDiscovery) {
        std::erase_if(queue, [](const Job& pending) {
            return pending.kind == JobKind::StartDiscovery || pending.kind == JobKind::StopDiscovery;
        });
    } else if (job.kind == JobKind::SetRadio) {
        std::erase_if(queue, [](const Job& pending) {
            return pending.kind == JobKind::SetRadio;
        });
    } else if (job.kind == JobKind::PostConnect) {
        std::erase_if(queue, [&](const Job& pending) {
            return pending.kind == JobKind::PostConnect && pending.id == job.id;
        });
    }

    if (isUserAction) {
        const auto at = std::find_if(queue.begin(), queue.end(), [](const Job& pending) {
            return !IsUserPriorityJob(pending.kind);
        });
        outcome.prioritizedAheadOfRefresh = at != queue.end();
        queue.insert(at, std::move(job));
        return outcome;
    }

    if (job.kind == JobKind::PostConnect) {
        const auto at = std::find_if(queue.begin(), queue.end(), [](const Job& pending) {
            return pending.kind == JobKind::Refresh || pending.kind == JobKind::HfpPolicy;
        });
        outcome.prioritizedAheadOfRefresh = at != queue.end();
        queue.insert(at, std::move(job));
        return outcome;
    }

    queue.push_back(std::move(job));
    return outcome;
}

// Connection route selection:
//   - AlreadyConnected: skip paging, re-nudge audio KS filters if needed.
//   - BLE-only (!rememberedClassic && isLowEnergy): route directly to ConnectLe
//     (avoids 5.5 s Classic wait timeout).
//   - Classic audio: KS one-shot reconnect with mid-window retry + 110B recovery.
//   - Classic non-audio (remembered): general HID/profile service enable.
//   - Unknown (!rememberedClassic && !isLowEnergy): fail fast instead of 5.5 s wait.
enum class ConnectRoute : uint8_t {
    ClassicFirstThenLe = 0,
    LowEnergyDirect = 1,
    ClassicAudio = 2,
    ClassicGeneral = 3,
    AlreadyConnected = 4,
    FailFastUnknown = 5,
};

[[nodiscard]] constexpr ConnectRoute ChooseConnectRoute(bool isLowEnergy, bool rememberedClassic,
    bool alreadyConnected, bool isAudio) noexcept {
    if (alreadyConnected) {
        return ConnectRoute::AlreadyConnected;
    }
    if (!rememberedClassic) {
        return isLowEnergy ? ConnectRoute::LowEnergyDirect : ConnectRoute::FailFastUnknown;
    }
    return isAudio ? ConnectRoute::ClassicAudio : ConnectRoute::ClassicGeneral;
}

// Audio KS page retry & fallback plan:
//   - 2 KS one-shot pulses within the 6 s budget (t=0 ms and t=2000 ms) so headsets
//     waking from case or handing off multipoint connect on the first click without
//     extending failure latency for powered-off devices.
//   - If no KS filter accepted and 110B is known-disabled (whether from a cancelled
//     toggle OR an external/prior-session disable), do Enable-only (~1.6 s) instead
//     of a full Disable+Enable toggle (~6.1 s).
enum class AudioFallbackMode : uint8_t {
    None = 0,
    EnableA2dpOnly = 1,
    ToggleA2dp = 2,
};

struct AudioPagePlan {
    uint32_t totalBudgetMs = kPageLinkWaitMs;
    uint32_t nudgeRetryAtMs = kPageRetryNudgeMs;
    int maxKsAttempts = 2;
    AudioFallbackMode fallbackIfNotRequested = AudioFallbackMode::ToggleA2dp;
};

[[nodiscard]] constexpr AudioPagePlan ComputeAudioPagePlan(
    bool leftDisabledByCancelledToggle, bool a2dpInstalledKnown, bool a2dpInstalled) noexcept {
    AudioPagePlan plan{};
    plan.totalBudgetMs = kPageLinkWaitMs;
    plan.nudgeRetryAtMs = kPageRetryNudgeMs;
    plan.maxKsAttempts = 2;
    const bool knownDisabled =
        leftDisabledByCancelledToggle || (a2dpInstalledKnown && !a2dpInstalled);
    plan.fallbackIfNotRequested =
        knownDisabled ? AudioFallbackMode::EnableA2dpOnly : AudioFallbackMode::ToggleA2dp;
    return plan;
}

// PostConnect A2DP service recovery check:
//   Run the InstalledServices fallback whenever A2DP is NOT active and either no
//   audio filter exists OR no A2DP filter/endpoint exists (fixes HFP-only filter
//   hiding a disabled 110B A2DP service).
[[nodiscard]] constexpr bool ShouldRunPostConnectServiceFallback(
    bool hasAnyAudioFilter, bool hasA2dpEndpointOrFilter, bool activeA2dp) noexcept {
    if (activeA2dp) {
        return false;
    }
    return !hasAnyAudioFilter || !hasA2dpEndpointOrFilter;
}

// Adaptive link wait poll slice: fast 15 ms before ConnectionStatusChanged is
// attached (~18 ms), then relaxes to 250 ms once OS event delivery is active.
[[nodiscard]] constexpr uint32_t LinkWaitPollSliceMs(
    uint32_t elapsedMs, bool eventRegistered) noexcept {
    (void)elapsedMs;
    return eventRegistered ? kLinkPollRegisteredMs : kLinkPollUnregisteredMs;
}

// Disconnect guard policy:
//   Audio headsets get a graceful KS disconnect before forcing ACL down on a
//   guard trigger (prevents link-loss auto-reconnect loops), with up to 2
//   re-drops inside the 2 s window.
enum class GuardRedropMode : uint8_t {
    ForceAclOnly = 0,
    GracefulKsThenAcl = 1,
};

struct DisconnectGuardPlan {
    uint32_t windowMs = kDisconnectGuardMs;
    int maxRedrops = kGuardMaxRedrops;
    GuardRedropMode audioRedropMode = GuardRedropMode::ForceAclOnly;
    uint32_t ksRedropWaitMs = 0;
};

[[nodiscard]] constexpr DisconnectGuardPlan ComputeDisconnectGuardPlan(bool isAudio) noexcept {
    DisconnectGuardPlan plan{};
    plan.windowMs = kDisconnectGuardMs;
    plan.maxRedrops = kGuardMaxRedrops;
    if (isAudio) {
        plan.audioRedropMode = GuardRedropMode::GracefulKsThenAcl;
        plan.ksRedropWaitMs = kGuardKsRedropWaitMs;
    }
    return plan;
}

// Skip heavy WinRT FindAllAsync right after Connect/Disconnect (link state is
// already reconciled cheaply via cached Win32 radio handles); still force full
// AEP refresh after StopDiscovery and Pair where new devices may appear.
[[nodiscard]] constexpr bool ShouldForceWinRtRefreshAfter(JobKind kind) noexcept {
    return kind == JobKind::StopDiscovery || kind == JobKind::Pair;
}

}  // namespace bluetooth_policy
