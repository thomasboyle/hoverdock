#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace perf_boost_policy {

inline constexpr uint64_t kMiB = 1048576ULL;
inline constexpr uint64_t kGiB = 1073741824ULL;

// Working-set trim triggers only under real memory pressure so healthy
// 32-64 GB systems avoid pointless page-fault churn.
inline constexpr double kTrimPressureFreeRatio = 0.35;
inline constexpr uint64_t kTrimPressureFreeBytes = 6ULL * kGiB;
inline constexpr uint64_t kMinTrimPrivateBytes = 24ULL * kMiB;

// Elevated standby-list purge triggers at slightly tighter pressure.
inline constexpr double kStandbyPurgeFreeRatio = 0.30;
inline constexpr uint64_t kStandbyPurgeFreeBytes = 5ULL * kGiB;

// Safe offline cleanup ("Close Idle Apps") guardrails.
inline constexpr double kCleanupMaxCpuPercent = 0.5;
inline constexpr uint64_t kCleanupMinAgeSeconds = 120ULL;
inline constexpr size_t kCleanupMaxTargets = 12U;

// Dock self-quiesce cadence while Boost is active and the dock is hidden.
inline constexpr uint32_t kBoostHiddenRefreshIntervalMs = 10000U;

// Auto-boost debounce timers (seconds) to avoid thrashing on Alt-Tab.
inline constexpr double kAutoBoostEnterDelaySeconds = 3.0;
inline constexpr double kAutoBoostExitDelaySeconds = 5.0;

// Self-managing Boost thresholds:
// - Apps actively using >= 2% CPU (e.g., builds, renders, downloads) are never
//   throttled unless they are known background noise (updaters/indexers/telemetry).
// - Recently focused apps (last 60 s) stay shielded so quick window switches
//   are never disrupted.
// - Temporary Power Plan & Fan boosts hold for up to 3 minutes after a manual
//   desktop boost (catching games launched right after clicking Boost) and
//   auto-revert 5 s after a game/heavy session ends — zero manual disable needed.
inline constexpr double kActiveWorkloadCpuPercent = 2.0;
inline constexpr double kRecentForegroundWindowSeconds = 60.0;
inline constexpr double kPreLaunchPowerHoldSeconds = 180.0;
inline constexpr double kPostGamePowerRevertSeconds = 5.0;

[[nodiscard]] constexpr wchar_t AsciiLower(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

[[nodiscard]] constexpr bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (AsciiLower(a[i]) != AsciiLower(b[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool StartsWithIgnoreCase(std::wstring_view value,
    std::wstring_view prefix) noexcept {
    return value.size() >= prefix.size() &&
        EqualsIgnoreCase(value.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr bool EndsWithIgnoreCase(std::wstring_view value,
    std::wstring_view suffix) noexcept {
    return value.size() >= suffix.size() &&
        EqualsIgnoreCase(value.substr(value.size() - suffix.size()), suffix);
}

[[nodiscard]] constexpr bool ContainsIgnoreCase(std::wstring_view haystack,
    std::wstring_view needle) noexcept {
    if (needle.empty()) {
        return true;
    }
    if (haystack.size() < needle.size()) {
        return false;
    }
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        if (EqualsIgnoreCase(haystack.substr(i, needle.size()), needle)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] constexpr std::wstring_view FileNameOf(std::wstring_view path) noexcept {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring_view::npos ? path : path.substr(slash + 1);
}

[[nodiscard]] constexpr bool PathUnderDirectory(std::wstring_view path,
    std::wstring_view directory) noexcept {
    if (directory.empty() || path.size() <= directory.size()) {
        return false;
    }
    if (!StartsWithIgnoreCase(path, directory)) {
        return false;
    }
    const wchar_t next = path[directory.size()];
    return next == L'\\' || next == L'/';
}

// ---- Compile-time O(1) process-name classification table -------------------
namespace detail {

inline constexpr uint8_t kExeCritical = 1U << 0U;
inline constexpr uint8_t kExeShellRoot = 1U << 1U;
inline constexpr uint8_t kExeGamingExact = 1U << 2U;
inline constexpr uint8_t kExeEssentialExact = 1U << 3U;
inline constexpr uint8_t kExeNoise = 1U << 4U;
inline constexpr uint8_t kExeHardStartup = 1U << 5U;

inline constexpr size_t kExeTableSize = 512U;
inline constexpr size_t kExeTableMask = kExeTableSize - 1U;

struct HashAndMask {
    uint64_t hash = 1ULL;
    uint32_t letterMask = 0U;
};

[[nodiscard]] constexpr HashAndMask HashAndMaskAsciiLower(std::wstring_view s) noexcept {
    // 2-lane FNV-1a breaks the 3-cycle serial multiply dependency chain while
    // computing the exact 26-bit ASCII letter presence mask in parallel.
    uint64_t h0 = 14695981039346656037ULL;
    uint64_t h1 = 14695981039346656037ULL ^ 0x9e3779b97f4a7c15ULL;
    uint32_t mask = 0U;
    const size_t n = s.size();
    size_t i = 0;
    for (; i + 1U < n; i += 2U) {
        const uint32_t c0 = static_cast<uint32_t>(s[i]) | 0x20U;
        const uint32_t c1 = static_cast<uint32_t>(s[i + 1U]) | 0x20U;
        h0 = (h0 ^ c0) * 1099511628211ULL;
        h1 = (h1 ^ c1) * 1099511628211ULL;
        const uint32_t a0 = c0 - static_cast<uint32_t>(L'a');
        const uint32_t a1 = c1 - static_cast<uint32_t>(L'a');
        mask |= (a0 < 26U ? 1U : 0U) << (a0 & 31U);
        mask |= (a1 < 26U ? 1U : 0U) << (a1 & 31U);
    }
    if (i < n) {
        const uint32_t c0 = static_cast<uint32_t>(s[i]) | 0x20U;
        h0 = (h0 ^ c0) * 1099511628211ULL;
        const uint32_t a0 = c0 - static_cast<uint32_t>(L'a');
        mask |= (a0 < 26U ? 1U : 0U) << (a0 & 31U);
    }
    uint64_t h = h0 ^ (h1 * 0xbf58476d1ce4e5b9ULL) ^ (static_cast<uint64_t>(n) << 48U);
    if (h == 0ULL) {
        h = 1ULL;
    }
    return {h, mask};
}

[[nodiscard]] constexpr uint64_t HashAsciiLower(std::wstring_view s) noexcept {
    return HashAndMaskAsciiLower(s).hash;
}

[[nodiscard]] consteval uint32_t LetterMaskOf(std::wstring_view s) noexcept {
    uint32_t mask = 0U;
    for (wchar_t c : s) {
        const uint32_t a = (static_cast<uint32_t>(c) | 0x20U) - static_cast<uint32_t>(L'a');
        if (a < 26U) {
            mask |= (1U << a);
        }
    }
    return mask;
}

// Necessary ASCII letter bitmasks for every UI helper pattern. Rejects >95% of
// ordinary executable names in ~2 CPU cycles without scanning the string.
inline constexpr uint32_t kMaskHelper = LetterMaskOf(L"helper");
inline constexpr uint32_t kMaskCrash = LetterMaskOf(L"crash");
inline constexpr uint32_t kMaskGpuProcess = LetterMaskOf(L"gpuprocess");
inline constexpr uint32_t kMaskRenderer = LetterMaskOf(L"renderer");
inline constexpr uint32_t kMaskUtility = LetterMaskOf(L"utility");
inline constexpr uint32_t kMaskPlugin = LetterMaskOf(L"plugincontainer");
inline constexpr uint32_t kMaskSandbox = LetterMaskOf(L"sandbox");
inline constexpr uint32_t kMaskSubproc = LetterMaskOf(L"subproc");

[[nodiscard]] constexpr bool MightBeUiHelper(uint32_t letterMask) noexcept {
    return ((letterMask & kMaskHelper) == kMaskHelper) ||
        ((letterMask & kMaskCrash) == kMaskCrash) ||
        ((letterMask & kMaskRenderer) == kMaskRenderer) ||
        ((letterMask & kMaskUtility) == kMaskUtility) ||
        ((letterMask & kMaskSandbox) == kMaskSandbox) ||
        ((letterMask & kMaskSubproc) == kMaskSubproc) ||
        ((letterMask & kMaskGpuProcess) == kMaskGpuProcess) ||
        ((letterMask & kMaskPlugin) == kMaskPlugin);
}

struct ExeTableSlot {
    uint64_t hash = 0ULL;
    std::wstring_view name{};
    uint8_t flags = 0U;
};

consteval std::array<ExeTableSlot, kExeTableSize> BuildExeTable() noexcept {
    std::array<ExeTableSlot, kExeTableSize> table{};
    auto add = [&](std::wstring_view name, uint8_t flag) noexcept {
        const uint64_t h = HashAsciiLower(name);
        size_t slot = static_cast<size_t>((h ^ (h >> 16U)) & kExeTableMask);
        for (size_t probe = 0; probe < kExeTableSize; ++probe) {
            if (table[slot].hash == 0ULL) {
                table[slot] = {h, name, flag};
                return;
            }
            if (table[slot].hash == h && EqualsIgnoreCase(table[slot].name, name)) {
                table[slot].flags = static_cast<uint8_t>(table[slot].flags | flag);
                return;
            }
            slot = (slot + 1U) & kExeTableMask;
        }
    };

    constexpr std::wstring_view kCritical[] = {
        L"dock.exe", L"explorer.exe", L"dwm.exe", L"sihost.exe", L"ctfmon.exe",
        L"csrss.exe", L"smss.exe", L"wininit.exe", L"winlogon.exe", L"services.exe",
        L"lsass.exe", L"lsaiso.exe", L"fontdrvhost.exe", L"conhost.exe",
        L"dllhost.exe", L"rundll32.exe", L"taskhostw.exe", L"svchost.exe",
        L"shellexperiencehost.exe", L"startmenuexperiencehost.exe", L"searchhost.exe",
        L"searchapp.exe", L"textinputhost.exe", L"applicationframehost.exe",
        L"audiodg.exe", L"wudfhost.exe", L"smartscreen.exe", L"msmpeng.exe",
        L"nissrv.exe", L"spoolsv.exe", L"registry", L"runtimebroker.exe",
        L"securityhealthsystray.exe", L"securityhealthservice.exe", L"wlanext.exe",
        L"dasHost.exe", L"wmiprvse.exe", L"system",
    };
    for (std::wstring_view n : kCritical) {
        add(n, kExeCritical);
    }

    constexpr std::wstring_view kRoots[] = {
        L"explorer.exe", L"svchost.exe", L"services.exe", L"smss.exe",
        L"wininit.exe", L"winlogon.exe", L"userinit.exe", L"sihost.exe",
        L"runtimebroker.exe", L"taskhostw.exe", L"cmd.exe", L"powershell.exe",
        L"pwsh.exe", L"windowsterminal.exe", L"conhost.exe", L"dock.exe",
    };
    for (std::wstring_view n : kRoots) {
        add(n, kExeShellRoot);
    }

    constexpr std::wstring_view kGaming[] = {
        // Anti-cheat
        L"vgc.exe", L"vgtray.exe", L"beservice.exe", L"bedaisy.exe",
        L"easyanticheat.exe", L"easyanticheat_eos.exe", L"faceitclient.exe",
        L"faceitservice.exe", L"eseaclient.exe", L"gameguard.des",
        // Game launchers / DRM / controller layers
        L"steam.exe", L"steamservice.exe", L"steamwebhelper.exe",
        L"epicgameslauncher.exe", L"epicwebhelper.exe",
        L"battle.net.exe", L"agent.exe",
        L"eadesktop.exe", L"eabackgroundservice.exe",
        L"upc.exe", L"ubisoftconnect.exe",
        L"riotclientservices.exe", L"riotclientux.exe", L"riotclientuxrender.exe",
        L"galaxyclient.exe", L"playnite.desktopapp.exe", L"playnite.fullscreenapp.exe",
        L"xboxpcapp.exe", L"gamingservices.exe", L"gamebar.exe", L"gamebarftserver.exe",
        // GPU drivers, overlays, frame-cap & telemetry tools
        L"nvdisplay.container.exe", L"nvcontainer.exe", L"nvidia share.exe",
        L"nvidia overlay.exe", L"nvsphelper64.exe", L"nvbroadcast.container.exe",
        L"radeonsoftware.exe", L"amdrsserv.exe", L"amdow.exe", L"cncmd.exe",
        L"igcc.exe", L"igcctray.exe", L"arccontrol.exe",
        L"rtss.exe", L"rtsshooksloader64.exe", L"msiafterburner.exe",
        L"presentmon.exe", L"capframex.exe", L"specialk.exe",
        // Streaming / capture / active audio routing
        L"obs64.exe", L"obs32.exe", L"streamlabs obs.exe", L"medal.exe",
        L"voicemeeter.exe", L"voicemeeterpro.exe", L"voicemeeter8.exe",
        L"voicemeeter8x64.exe", L"nvidia broadcast.exe", L"krisp.exe",
        // Peripheral & fan/input drivers (DPI, macros, polling, RGB control)
        L"lghub.exe", L"lghub_agent.exe", L"lghub_updater.exe", L"lghub_system_tray.exe",
        L"logioptionsplus_agent.exe", L"logioptionsplus_updater.exe",
        L"razerappengine.exe", L"razercentral.exe", L"razersynapse3.exe",
        L"razersynapseservice.exe", L"gameManagerService.exe",
        L"icue.exe", L"corsair.service.exe", L"steelseriesgg.exe", L"steelseriesengine.exe",
        L"steelseriessonar.exe", L"wootility.exe", L"ds4windows.exe", L"reWASD.exe",
    };
    for (std::wstring_view n : kGaming) {
        add(n, kExeGamingExact);
    }

    constexpr std::wstring_view kEssential[] = {
        // VPNs & networking
        L"wireguard.exe", L"tailscale.exe", L"tailscale-ipn.exe", L"tailscaled.exe",
        L"openvpn.exe", L"openvpn-gui.exe", L"nordvpn.exe", L"nordvpn-service.exe",
        L"mullvad-vpn.exe", L"mullvad-daemon.exe", L"protonvpn.exe", L"expressvpn.exe",
        L"cloudflare warp.exe", L"warp-svc.exe", L"zerotier-one_x64.exe",
        // Password managers & auth
        L"1password.exe", L"bitwarden.exe", L"keepass.exe", L"keepassxc.exe",
        // Voice / calls / active team communication
        L"discord.exe", L"discordptb.exe", L"discordcanary.exe",
        L"teams.exe", L"ms-teams.exe", L"zoom.exe", L"slack.exe", L"webexhost.exe",
        // Productivity & desktop utilities
        L"powertoys.exe", L"powertoys.awake.exe", L"powertoys.colorpickerui.exe",
        L"powertoys.fancyzones.exe", L"powertoys.powerlauncher.exe",
        L"autohotkey.exe", L"autohotkey64.exe", L"autohotkey32.exe", L"autohotkeyu64.exe",
        L"sharex.exe", L"greenshot.exe", L"everything.exe", L"flux.exe", L"f.lux.exe",
        L"displayfusion.exe", L"eartrumpet.exe", L"twinkle tray.exe", L"translucenttb.exe",
    };
    for (std::wstring_view n : kEssential) {
        add(n, kExeEssentialExact);
    }

    constexpr std::wstring_view kNoise[] = {
        L"onedrive.exe", L"onedrivestandaloneupdater.exe",
        L"dropbox.exe", L"dropboxupdate.exe",
        L"googledrivefs.exe", L"googleupdate.exe", L"googlecrashhandler.exe",
        L"microsoftedgeupdate.exe", L"msedgewebview2.exe",
        L"adobeipcbroker.exe", L"ccxprocess.exe", L"cclibrary.exe",
        L"creative cloud.exe", L"armsvc.exe", L"adobeupdateservice.exe",
        L"jusched.exe", L"jucheck.exe",
        L"searchindexer.exe", L"searchprotocolhost.exe", L"searchfilterhost.exe",
        L"compattelrunner.exe", L"wermgr.exe",
        L"phoneexperiencehost.exe", L"yourphone.exe", L"widgets.exe",
        L"widgetservice.exe", L"copilot.exe",
    };
    for (std::wstring_view n : kNoise) {
        add(n, kExeNoise);
    }

    constexpr std::wstring_view kHardStartup[] = {
        L"hoverdock", L"dock.exe",
        L"securityhealth", L"securityhealthsystray.exe",
    };
    for (std::wstring_view n : kHardStartup) {
        add(n, kExeHardStartup);
    }

    return table;
}

inline constexpr std::array<ExeTableSlot, kExeTableSize> kExeTable = BuildExeTable();

[[nodiscard]] constexpr uint8_t LookupExeFlagsHashed(std::wstring_view exeName,
    uint64_t h) noexcept {
    size_t slot = static_cast<size_t>((h ^ (h >> 16U)) & kExeTableMask);
    for (size_t probe = 0; probe < kExeTableSize; ++probe) {
        const ExeTableSlot& entry = kExeTable[slot];
        if (entry.hash == 0ULL) {
            return 0U;
        }
        if (entry.hash == h && EqualsIgnoreCase(entry.name, exeName)) {
            return entry.flags;
        }
        slot = (slot + 1U) & kExeTableMask;
    }
    return 0U;
}

[[nodiscard]] constexpr uint8_t LookupExeFlags(std::wstring_view exeName) noexcept {
    if (exeName.empty()) {
        return 0U;
    }
    return LookupExeFlagsHashed(exeName, HashAsciiLower(exeName));
}

[[nodiscard]] constexpr bool HasGamingPrefix(std::wstring_view exeName) noexcept {
    if (exeName.size() < 4U) {
        return false;
    }
    switch (AsciiLower(exeName[0])) {
    case L'b': return StartsWithIgnoreCase(exeName, L"battleye");
    case L'e': return StartsWithIgnoreCase(exeName, L"easyanticheat");
    case L'l': return StartsWithIgnoreCase(exeName, L"lghub");
    case L'r': return StartsWithIgnoreCase(exeName, L"razer") ||
                      StartsWithIgnoreCase(exeName, L"rtss");
    case L'v': return StartsWithIgnoreCase(exeName, L"voicemeeter");
    default: return false;
    }
}

[[nodiscard]] constexpr bool HasEssentialOnlyPrefix(std::wstring_view exeName) noexcept {
    if (exeName.size() < 7U) {
        return false;
    }
    switch (AsciiLower(exeName[0])) {
    case L'a': return StartsWithIgnoreCase(exeName, L"autohotkey");
    case L'm': return StartsWithIgnoreCase(exeName, L"mullvad");
    case L'n': return StartsWithIgnoreCase(exeName, L"nordvpn");
    case L'p': return StartsWithIgnoreCase(exeName, L"powertoys.") ||
                      StartsWithIgnoreCase(exeName, L"protonvpn");
    default: return false;
    }
}

}  // namespace detail

// OS-critical, shell-hosting, security, audio-engine, and console executables.
// Never throttled, trimmed, or closed.
[[nodiscard]] constexpr bool IsCriticalProcessName(std::wstring_view exeName) noexcept {
    return (detail::LookupExeFlags(exeName) & detail::kExeCritical) != 0U;
}

// Shell root hosts that launch unrelated user apps. Ancestor traversal stops
// before entering these so a game launched from Explorer never protects every
// unrelated app launched from Explorer.
[[nodiscard]] constexpr bool IsShellRootProcessName(std::wstring_view exeName) noexcept {
    return (detail::LookupExeFlags(exeName) & detail::kExeShellRoot) != 0U;
}

[[nodiscard]] constexpr bool IsUiHelperProcessName(std::wstring_view exeName) noexcept {
    const size_t len = exeName.size();
    if (len < 7U) {
        return false;
    }
    // Suffix fast check ("helper.exe" covers " helper.exe"; " helper" ends in 'r').
    const wchar_t last = AsciiLower(exeName[len - 1U]);
    if (last == L'e' && len >= 10U && AsciiLower(exeName[len - 5U]) == L'r' &&
        EndsWithIgnoreCase(exeName, L"helper.exe")) {
        return true;
    }
    if (last == L'r' && EndsWithIgnoreCase(exeName, L" helper")) {
        return true;
    }
    // Single-pass trigger-switch scan for all 11 helper substrings (min len = 7).
    // Note: "subproc" also covers "subprocess".
    const size_t limit = len - 7U;
    for (size_t i = 0; i <= limit; ++i) {
        const wchar_t c0 = AsciiLower(exeName[i]);
        const size_t rem = len - i;
        switch (c0) {
        case L'c':
            if (rem >= 8U && AsciiLower(exeName[i + 1U]) == L'r' &&
                EqualsIgnoreCase(exeName.substr(i, 5U), L"crash")) {
                if ((rem >= 8U && EqualsIgnoreCase(exeName.substr(i + 5U, 3U), L"pad")) ||
                    (rem >= 12U && EqualsIgnoreCase(exeName.substr(i + 5U, 7U), L"handler")) ||
                    (rem >= 13U && EqualsIgnoreCase(exeName.substr(i + 5U, 8U), L"reporter"))) {
                    return true;
                }
            }
            break;
        case L'g':
            if (rem >= 11U && AsciiLower(exeName[i + 1U]) == L'p' &&
                EqualsIgnoreCase(exeName.substr(i, 11U), L"gpu-process")) {
                return true;
            }
            break;
        case L'p':
            if (rem >= 16U && AsciiLower(exeName[i + 1U]) == L'l' &&
                EqualsIgnoreCase(exeName.substr(i, 16U), L"plugin-container")) {
                return true;
            }
            break;
        case L'r':
            if (rem >= 8U && AsciiLower(exeName[i + 1U]) == L'e' &&
                EqualsIgnoreCase(exeName.substr(i, 8U), L"renderer")) {
                return true;
            }
            break;
        case L's': {
            const wchar_t c1 = AsciiLower(exeName[i + 1U]);
            if (c1 == L'a' && EqualsIgnoreCase(exeName.substr(i, 7U), L"sandbox")) {
                return true;
            }
            if (c1 == L'u' && EqualsIgnoreCase(exeName.substr(i, 7U), L"subproc")) {
                return true;
            }
            break;
        }
        case L'u':
            if (AsciiLower(exeName[i + 1U]) == L't' &&
                EqualsIgnoreCase(exeName.substr(i, 7U), L"utility")) {
                return true;
            }
            break;
        case L'w':
            if (rem >= 9U && AsciiLower(exeName[i + 1U]) == L'e' &&
                EqualsIgnoreCase(exeName.substr(i, 9U), L"webhelper")) {
                return true;
            }
            break;
        default:
            break;
        }
    }
    return false;
}

// Gaming, anti-cheat, GPU driver/overlay, capture, audio-routing, and
// peripheral utilities that games rely on for DRM, input, recording, or frame
// pacing. Never throttled, trimmed, or closed.
[[nodiscard]] constexpr bool IsGamingInfrastructureName(std::wstring_view exeName) noexcept {
    return (detail::LookupExeFlags(exeName) & detail::kExeGamingExact) != 0U ||
        detail::HasGamingPrefix(exeName);
}

// Essential user utilities (VPNs, password managers, voice/meetings,
// screenshot/hotkey/display tools) that users rely on continuously in the
// background even when minimized. Never throttled, trimmed, or closed.
[[nodiscard]] constexpr bool IsEssentialUserAppName(std::wstring_view exeName) noexcept {
    const uint8_t flags = detail::LookupExeFlags(exeName);
    if ((flags & (detail::kExeGamingExact | detail::kExeEssentialExact)) != 0U) {
        return true;
    }
    return detail::HasGamingPrefix(exeName) || detail::HasEssentialOnlyPrefix(exeName);
}

// Known background-only noise processes (updaters, cloud sync, telemetry,
// vendor daemons) that are prime candidates for EcoQoS / low I/O throttling
// when not actively interacted with.
[[nodiscard]] constexpr bool IsBackgroundNoiseProcessName(std::wstring_view exeName) noexcept {
    return (detail::LookupExeFlags(exeName) & detail::kExeNoise) != 0U;
}

// Hard-protected startup entries that startup optimization must never disable.
[[nodiscard]] constexpr bool IsHardProtectedStartupName(std::wstring_view token) noexcept {
    if (token.empty()) {
        return true;
    }
    const uint8_t flags = detail::LookupExeFlags(token);
    if ((flags & (detail::kExeHardStartup | detail::kExeCritical | detail::kExeGamingExact)) != 0U) {
        return true;
    }
    return detail::HasGamingPrefix(token);
}

struct ProcessLink {
    uint32_t pid = 0;
    uint32_t parentPid = 0;
    bool isShellRoot = false;
};

// Zero-allocation (on warm calls) flat variant of BuildProtectedPidSet.
// Populates `outPids` with every unique protected PID using generation-stamped
// open-addressed L1 tables and an intrusive child list (no hash-node or
// per-parent vector allocations).
inline void CollectProtectedPids(const std::vector<ProcessLink>& links,
    const std::vector<uint32_t>& seedPids, std::vector<uint32_t>& outPids) {
    outPids.clear();
    if (seedPids.empty()) {
        return;
    }

    struct Node {
        uint32_t pid = 0;
        uint32_t parentPid = 0;
        int32_t firstChild = -1;
        bool isShellRoot = false;
        bool presentInLinks = false;
    };

    struct Scratch {
        std::vector<Node> nodes;
        std::vector<int32_t> nextChild;
        std::vector<uint32_t> tableKey;
        std::vector<uint32_t> tableGen;
        std::vector<uint32_t> tableVal;
        std::vector<uint32_t> visitedGen;
        std::vector<uint32_t> queueIdx;
        uint32_t gen = 1;
    };
    thread_local Scratch scratch;

    // Worst-case unique PIDs <= 2 * links.size() + seedPids.size(); size open-
    // addressed table to >= 2x that (power of 2) for <= 50% load factor and
    // zero dynamic table growth inside the hot loop.
    const size_t upperNodes = links.size() * 2U + seedPids.size() + 8U;
    size_t cap = 64U;
    while (cap < upperNodes * 2U) {
        cap <<= 1U;
    }
    if (scratch.tableKey.size() < cap) {
        scratch.tableKey.resize(cap);
        scratch.tableGen.assign(cap, 0U);
        scratch.tableVal.resize(cap);
        scratch.gen = 1U;
    } else if (++scratch.gen == 0U) {
        std::fill(scratch.tableGen.begin(), scratch.tableGen.end(), 0U);
        std::fill(scratch.visitedGen.begin(), scratch.visitedGen.end(), 0U);
        scratch.gen = 1U;
    }
    const uint32_t gen = scratch.gen;
    const size_t mask = cap - 1U;
    auto hashSlot = [mask](uint32_t pid) noexcept -> size_t {
        return static_cast<size_t>((pid * 2654435761U) >> 16U) & mask;
    };

    scratch.nodes.clear();
    if (scratch.nodes.capacity() < upperNodes) {
        scratch.nodes.reserve(upperNodes);
    }
    auto findOrInsert = [&](uint32_t pid) -> uint32_t {
        size_t slot = hashSlot(pid);
        while (scratch.tableGen[slot] == gen) {
            if (scratch.tableKey[slot] == pid) {
                return scratch.tableVal[slot];
            }
            slot = (slot + 1U) & mask;
        }
        const uint32_t idx = static_cast<uint32_t>(scratch.nodes.size());
        scratch.tableGen[slot] = gen;
        scratch.tableKey[slot] = pid;
        scratch.tableVal[slot] = idx;
        scratch.nodes.push_back({pid, 0U, -1, false, false});
        return idx;
    };

    auto findOnly = [&](uint32_t pid) noexcept -> int32_t {
        size_t slot = hashSlot(pid);
        while (scratch.tableGen[slot] == gen) {
            if (scratch.tableKey[slot] == pid) {
                return static_cast<int32_t>(scratch.tableVal[slot]);
            }
            slot = (slot + 1U) & mask;
        }
        return -1;
    };

    // 1. Register all link nodes (matching `byPid[link.pid] = link`).
    for (const ProcessLink& link : links) {
        if (link.pid == 0 || link.pid == 4) {
            continue;
        }
        const uint32_t idx = findOrInsert(link.pid);
        Node& node = scratch.nodes[idx];
        node.parentPid = link.parentPid;
        node.isShellRoot = link.isShellRoot;
        node.presentInLinks = true;
    }

    // 2. Build intrusive child adjacency list.
    const size_t linkNodeCount = scratch.nodes.size();
    if (scratch.nextChild.size() < linkNodeCount) {
        scratch.nextChild.resize(linkNodeCount);
    }
    for (size_t idx = 0; idx < linkNodeCount; ++idx) {
        const uint32_t pid = scratch.nodes[idx].pid;
        const uint32_t parentPid = scratch.nodes[idx].parentPid;
        if (parentPid == 0 || parentPid == 4 || parentPid == pid) {
            continue;
        }
        const uint32_t parentIdx = findOrInsert(parentPid);
        scratch.nextChild[idx] = scratch.nodes[parentIdx].firstChild;
        scratch.nodes[parentIdx].firstChild = static_cast<int32_t>(idx);
    }

    if (scratch.visitedGen.size() < scratch.nodes.size() + seedPids.size()) {
        scratch.visitedGen.resize(scratch.nodes.size() + seedPids.size(), 0U);
    }
    scratch.queueIdx.clear();

    auto markIdx = [&](uint32_t idx) {
        if (scratch.visitedGen[idx] == gen) {
            return;
        }
        scratch.visitedGen[idx] = gen;
        scratch.queueIdx.push_back(idx);
        outPids.push_back(scratch.nodes[idx].pid);
    };

    // 3. Seed PIDs + non-shell ancestor chain (bounded depth against cycles).
    for (uint32_t seed : seedPids) {
        if (seed == 0 || seed == 4) {
            continue;
        }
        const uint32_t seedIdx = findOrInsert(seed);
        if (scratch.visitedGen.size() <= seedIdx) {
            scratch.visitedGen.resize(static_cast<size_t>(seedIdx) + 1U, 0U);
        }
        markIdx(seedIdx);

        uint32_t curIdx = seedIdx;
        for (int depth = 0; depth < 12; ++depth) {
            const Node& cur = scratch.nodes[curIdx];
            if (!cur.presentInLinks) {
                break;
            }
            const uint32_t parentPid = cur.parentPid;
            if (parentPid == 0 || parentPid == 4 || parentPid == cur.pid) {
                break;
            }
            const int32_t parentIdx = findOnly(parentPid);
            if (parentIdx < 0) {
                break;
            }
            const Node& parentNode = scratch.nodes[static_cast<size_t>(parentIdx)];
            if (!parentNode.presentInLinks || parentNode.isShellRoot) {
                break;
            }
            markIdx(static_cast<uint32_t>(parentIdx));
            curIdx = static_cast<uint32_t>(parentIdx);
        }
    }

    // 4. Expand all descendants of protected non-shell processes.
    for (size_t head = 0; head < scratch.queueIdx.size(); ++head) {
        const uint32_t idx = scratch.queueIdx[head];
        const Node& node = scratch.nodes[idx];
        if (node.presentInLinks && node.isShellRoot) {
            continue;
        }
        for (int32_t child = node.firstChild; child >= 0;
             child = scratch.nextChild[static_cast<size_t>(child)]) {
            markIdx(static_cast<uint32_t>(child));
        }
    }
}

// Computes the full set of PIDs protected by the Active-App Shield:
//   1. All seed PIDs (foreground, last non-dock foreground, detected game,
//      active WASAPI audio sessions).
//   2. Non-shell ancestors of seed PIDs (e.g. cs2.exe -> steam.exe, stopping
//      before explorer.exe).
//   3. All descendants of protected PIDs (e.g. browser/Discord/game child
//      renderers, workers, audio, and anti-cheat helpers).
[[nodiscard]] inline std::unordered_set<uint32_t> BuildProtectedPidSet(
    const std::vector<ProcessLink>& links,
    const std::vector<uint32_t>& seedPids) {
    thread_local std::vector<uint32_t> flat;
    CollectProtectedPids(links, seedPids, flat);
    std::unordered_set<uint32_t> protectedSet;
    protectedSet.reserve(flat.size());
    for (uint32_t pid : flat) {
        protectedSet.insert(pid);
    }
    return protectedSet;
}

[[nodiscard]] constexpr bool ShouldTrimWorkingSets(uint64_t availBytes,
    uint64_t totalBytes) noexcept {
    if (totalBytes == 0) {
        return false;
    }
    const double freeRatio = static_cast<double>(availBytes) / static_cast<double>(totalBytes);
    return availBytes < kTrimPressureFreeBytes || freeRatio < kTrimPressureFreeRatio;
}

[[nodiscard]] constexpr bool ShouldPurgeStandbyList(uint64_t availBytes,
    uint64_t totalBytes) noexcept {
    if (totalBytes == 0) {
        return false;
    }
    const double freeRatio = static_cast<double>(availBytes) / static_cast<double>(totalBytes);
    return availBytes < kStandbyPurgeFreeBytes || freeRatio < kStandbyPurgeFreeRatio;
}

enum class SessionProcessAction : uint8_t {
    None = 0,
    BoostGame = 1,
    ThrottleBackground = 2,
    ThrottleAndTrim = 3,
};

struct ProcessBoostSignals {
    uint32_t pid = 0;
    std::wstring_view exeName;
    bool isSelf = false;
    bool isSystemRoot = false;
    bool isDetectedGame = false;
    bool inProtectedTree = false;
    bool isRecentlyFocused = false;
    bool hasActiveAudio = false;
    bool hasWindow = false;
    bool hasVisibleWindow = false;
    bool isMinimized = false;
    bool isOccluded = false;
    bool memoryPressureHigh = false;
    double cpuPercent = 0.0;
    uint64_t privateBytes = 0;
};

// Decides the non-destructive action for one same-session process when Boost
// runs. Active, recently used, visible, audio-playing, busy user workloads
// (compiles/renders/downloads), and essential/gaming infrastructure processes
// are strictly untouched (SessionProcessAction::None).
[[nodiscard]] constexpr SessionProcessAction ClassifyProcessForSession(
    const ProcessBoostSignals& s) noexcept {
    if (s.pid == 0 || s.pid == 4 || s.isSelf || s.isSystemRoot) {
        return SessionProcessAction::None;
    }
    // Cheap bool fast-reject BEFORE any string hashing when not a detected game.
    if (!s.isDetectedGame) {
        if (s.inProtectedTree || s.isRecentlyFocused || s.hasActiveAudio ||
            (s.hasVisibleWindow && !s.isMinimized && !s.isOccluded)) {
            return SessionProcessAction::None;
        }
    }
    const detail::HashAndMask hm = s.exeName.empty()
        ? detail::HashAndMask{}
        : detail::HashAndMaskAsciiLower(s.exeName);
    const uint8_t flags = s.exeName.empty() ? 0U : detail::LookupExeFlagsHashed(s.exeName, hm.hash);
    if ((flags & detail::kExeCritical) != 0U) {
        return SessionProcessAction::None;
    }
    if (s.isDetectedGame) {
        if ((flags & detail::kExeGamingExact) != 0U || detail::HasGamingPrefix(s.exeName)) {
            return SessionProcessAction::None;
        }
        return SessionProcessAction::BoostGame;
    }
    if ((flags & (detail::kExeGamingExact | detail::kExeEssentialExact)) != 0U ||
        detail::HasGamingPrefix(s.exeName) || detail::HasEssentialOnlyPrefix(s.exeName)) {
        return SessionProcessAction::None;
    }
    // Protect real background user workloads (e.g. minimized compile, render,
    // export, file copy, download) unless explicitly known background noise.
    if ((flags & detail::kExeNoise) == 0U && s.cpuPercent >= kActiveWorkloadCpuPercent) {
        return SessionProcessAction::None;
    }
    if (s.memoryPressureHigh && s.privateBytes >= kMinTrimPrivateBytes &&
        (!s.hasWindow || s.isMinimized || s.isOccluded) &&
        !(detail::MightBeUiHelper(hm.letterMask) && IsUiHelperProcessName(s.exeName))) {
        return SessionProcessAction::ThrottleAndTrim;
    }
    return SessionProcessAction::ThrottleBackground;
}

// Composite ranking score so both large-memory AND high-CPU/low-RAM background
// processes bubble to the top of cleanup inspection.
[[nodiscard]] constexpr double CandidateImpactScore(uint64_t privateBytes,
    double cpuPercent) noexcept {
    const double privateMb = static_cast<double>(privateBytes) / static_cast<double>(kMiB);
    const double clampedCpu = cpuPercent > 0.0 ? cpuPercent : 0.0;
    return privateMb + clampedCpu * 250.0;
}

struct CleanupCandidateSignals {
    uint32_t pid = 0;
    std::wstring_view exeName;
    bool isSelf = false;
    bool isSystemRoot = false;
    bool inProtectedTree = false;
    bool hasActiveAudio = false;
    bool hasWindow = false;
    bool hasVisibleWindow = false;
    bool isMinimized = false;
    bool exeHasAnyVisibleWindow = false;
    double cpuPercent = 0.0;
    uint64_t ageSeconds = 0;
};

// Replaces the legacy selectHeuristic (which closed the top 10 windowed apps
// blindly). Strictly refuses to close active, visible, audio-playing, busy,
// freshly started, or gaming-infrastructure processes.
[[nodiscard]] constexpr bool IsSafeForLocalCleanup(const CleanupCandidateSignals& s) noexcept {
    // Cheap bool & numeric guards first: rejects >70% of candidates with zero
    // string hashing or substring scanning.
    if (s.pid == 0 || s.pid == 4 || s.isSelf || s.isSystemRoot ||
        s.inProtectedTree || s.hasActiveAudio ||
        !s.hasWindow || !s.isMinimized ||
        s.cpuPercent >= kCleanupMaxCpuPercent || s.ageSeconds < kCleanupMinAgeSeconds) {
        return false;
    }
    if (s.exeName.empty()) {
        return true;
    }
    const detail::HashAndMask hm = detail::HashAndMaskAsciiLower(s.exeName);
    const uint8_t flags = detail::LookupExeFlagsHashed(s.exeName, hm.hash);
    if ((flags & (detail::kExeCritical | detail::kExeGamingExact | detail::kExeEssentialExact)) != 0U ||
        detail::HasGamingPrefix(s.exeName) || detail::HasEssentialOnlyPrefix(s.exeName)) {
        return false;
    }
    return !(detail::MightBeUiHelper(hm.letterMask) && IsUiHelperProcessName(s.exeName));
}

// True when HoverDock can safely unhook WH_MOUSE_LL to eliminate per-packet
// mouse-hook overhead on high-polling-rate gaming mice. The foreground WinEvent
// hook immediately re-installs WH_MOUSE_LL on Alt-Tab / focus change.
[[nodiscard]] constexpr bool ShouldSuspendMouseHookForBoost(bool boostActive,
    bool fullscreenGame, bool cursorClipped, bool dockVisible,
    bool overflowOpen, bool searchOpen) noexcept {
    return boostActive && fullscreenGame && cursorClipped &&
        !dockVisible && !overflowOpen && !searchOpen;
}

[[nodiscard]] constexpr uint32_t DesiredHiddenRefreshMs(bool boostActive,
    uint32_t defaultHiddenMs) noexcept {
    return boostActive ? (std::max)(defaultHiddenMs, kBoostHiddenRefreshIntervalMs)
                       : defaultHiddenMs;
}

// Self-reverting hold tracker for temporary Power Plan & Fan boosts so the
// user NEVER has to manually disable Boost:
// - Manual Boost on the desktop holds Power/Fans for kPreLaunchPowerHoldSeconds
//   (3 min) so a game launched right after clicking Boost seamlessly inherits it.
// - If a game/heavy session runs, Power/Fans stay active for the entire session
//   and auto-revert kPostGamePowerRevertSeconds (5 s) after it finishes.
// - If no game starts within the pre-launch window, Power/Fans auto-revert.
struct PowerHoldTracker {
    bool active = false;
    bool seenGame = false;
    double startedAt = -1.0;
    double gameEndedAt = -1.0;

    void Start(double nowSeconds, bool gameCurrentlyActive) noexcept {
        active = true;
        seenGame = gameCurrentlyActive;
        startedAt = nowSeconds;
        gameEndedAt = -1.0;
    }

    void Clear() noexcept {
        active = false;
        seenGame = false;
        startedAt = -1.0;
        gameEndedAt = -1.0;
    }

    // Returns true once temporary Power Plan & Fan boost should auto-revert.
    [[nodiscard]] bool Update(bool gameActive, double nowSeconds) noexcept {
        if (!active) {
            return false;
        }
        if (gameActive) {
            seenGame = true;
            gameEndedAt = -1.0;
            return false;
        }
        if (seenGame) {
            if (gameEndedAt < 0.0) {
                gameEndedAt = nowSeconds;
                return false;
            }
            if ((nowSeconds - gameEndedAt) >= kPostGamePowerRevertSeconds) {
                Clear();
                return true;
            }
            return false;
        }
        if (startedAt >= 0.0 && (nowSeconds - startedAt) >= kPreLaunchPowerHoldSeconds) {
            Clear();
            return true;
        }
        return false;
    }
};

enum class AutoBoostDecision : uint8_t {
    NoChange = 0,
    Activate = 1,
    Deactivate = 2,
};

// Hysteresis tracker for optional "Auto-Boost for Games".
// Activates automatically after kAutoBoostEnterDelaySeconds of continuous game
// detection; PowerHoldTracker + instant focus un-throttle handle automatic
// restoration without requiring the user to ever manually toggle Boost off.
struct AutoBoostTracker {
    bool enabled = false;
    bool sessionActive = false;
    bool activatedByAuto = false;
    double gameSeenSince = -1.0;
    double gameGoneSince = -1.0;

    void NoteManualBoost(bool gameCurrentlyActive) noexcept {
        sessionActive = true;
        activatedByAuto = false;
        gameSeenSince = -1.0;
        gameGoneSince = -1.0;
        static_cast<void>(gameCurrentlyActive);
    }

    void NoteRestored() noexcept {
        sessionActive = false;
        activatedByAuto = false;
        gameSeenSince = -1.0;
        gameGoneSince = -1.0;
    }

    [[nodiscard]] AutoBoostDecision Update(bool gameActive, double nowSeconds) noexcept {
        if (!enabled) {
            gameSeenSince = -1.0;
            gameGoneSince = -1.0;
            return AutoBoostDecision::NoChange;
        }
        if (gameActive) {
            gameGoneSince = -1.0;
            if (sessionActive) {
                return AutoBoostDecision::NoChange;
            }
            if (gameSeenSince < 0.0) {
                gameSeenSince = nowSeconds;
                return AutoBoostDecision::NoChange;
            }
            if ((nowSeconds - gameSeenSince) >= kAutoBoostEnterDelaySeconds) {
                sessionActive = true;
                activatedByAuto = true;
                gameSeenSince = -1.0;
                return AutoBoostDecision::Activate;
            }
            return AutoBoostDecision::NoChange;
        }

        gameSeenSince = -1.0;
        if (!sessionActive || !activatedByAuto) {
            return AutoBoostDecision::NoChange;
        }
        if (gameGoneSince < 0.0) {
            gameGoneSince = nowSeconds;
            return AutoBoostDecision::NoChange;
        }
        if ((nowSeconds - gameGoneSince) >= kAutoBoostExitDelaySeconds) {
            sessionActive = false;
            activatedByAuto = false;
            gameGoneSince = -1.0;
            return AutoBoostDecision::Deactivate;
        }
        return AutoBoostDecision::NoChange;
    }
};

[[nodiscard]] inline std::wstring FormatMemoryShort(uint64_t bytes) {
    const uint64_t megabytes = (bytes + 524288ULL) / kMiB;
    if (megabytes >= 1000ULL) {
        const double gigabytes = static_cast<double>(bytes) / static_cast<double>(kGiB);
        wchar_t buffer[32]{};
        if (gigabytes >= 9.95) {
            std::swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%.0f GB", gigabytes);
        } else {
            std::swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"%.1f GB", gigabytes);
        }
        return buffer;
    }
    return std::to_wstring(megabytes) + L" MB";
}

[[nodiscard]] inline std::wstring FormatTileStatus(bool active, bool inFlight, bool restoring,
    bool gameBoosted, size_t throttledCount, uint64_t freedBytes) {
    if (inFlight) {
        return restoring ? L"Restoring..." : L"Boosting...";
    }
    if (!active) {
        return L"Tap to boost";
    }
    if (gameBoosted) {
        return L"Game Boost";
    }
    if (freedBytes >= 16ULL * kMiB) {
        return L"Freed " + FormatMemoryShort(freedBytes);
    }
    if (throttledCount > 0) {
        return std::to_wstring(throttledCount) + L" isolated";
    }
    return L"Boosted";
}

}  // namespace perf_boost_policy
