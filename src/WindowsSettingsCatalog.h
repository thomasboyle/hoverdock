#pragma once

// Portable catalogue of Windows Settings pages (ms-settings:*), Control Panel
// applets/tasks, and built-in system tools for Dock Spotlight Search.
// Kept free of Windows headers so it is unit-tested off-target.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace winsettings {

enum class Category : uint8_t {
    Settings,
    ControlPanel,
    SystemTool,
};

struct Entry {
    std::string_view title;
    std::string_view subtitle;
    std::string_view target;
    std::string_view arguments;
    // Pipe-separated alternative titles (e.g. "add remove programs|installed apps").
    std::string_view aliases;
    // Space-separated extra search terms matched at word boundaries for queries >= 3 chars.
    std::string_view keywords;
    Category category = Category::Settings;
};

struct Hit {
    size_t index = 0;
    int32_t score = 0;
};

inline constexpr std::array<Entry, 69> kEntries{{
    // ---- Power & battery ----
    {"Edit power plan", "Control Panel", "control.exe",
        "/name Microsoft.PowerOptions /page pagePlanSettings",
        "change plan settings|power plan settings|advanced power settings",
        "power options sleep timeout turn off display screen lid",
        Category::ControlPanel},
    {"Choose a power plan", "Control Panel", "powercfg.cpl", "",
        "power options|power plans|select power plan",
        "high performance balanced power saver",
        Category::ControlPanel},
    {"Power & battery", "Windows Settings", "ms-settings:powersleep", "",
        "power and sleep|power settings|sleep settings|battery settings",
        "mode screen timeout hibernate energy",
        Category::Settings},
    {"Battery saver", "Windows Settings", "ms-settings:batterysaver", "",
        "energy saver",
        "low power battery",
        Category::Settings},

    // ---- Apps & startup ----
    {"Add or remove programs", "Windows Settings", "ms-settings:appsfeatures", "",
        "add remove programs|installed apps|apps and features|uninstall a program",
        "uninstall remove delete software modify",
        Category::Settings},
    {"Programs and Features", "Control Panel", "appwiz.cpl", "",
        "uninstall or change a program|classic add remove programs",
        "uninstall remove software programs",
        Category::ControlPanel},
    {"Startup Apps", "Windows Settings", "ms-settings:startupapps", "",
        "startup programs|manage startup apps",
        "boot login launch autostart",
        Category::Settings},
    {"Default apps", "Windows Settings", "ms-settings:defaultapps", "",
        "default programs|file associations",
        "browser open with extension",
        Category::Settings},
    {"Optional features", "Windows Settings", "ms-settings:optionalfeatures", "",
        "manage optional features",
        "windows features install add",
        Category::Settings},
    {"Turn Windows features on or off", "Control Panel", "optionalfeatures.exe", "",
        "windows features",
        "hyper-v wsl sandbox iis telnet dotnet",
        Category::ControlPanel},

    // ---- System & hardware ----
    {"Device Manager", "System Tool", "devmgmt.msc", "",
        "hardware devices",
        "drivers usb pci bluetooth audio display adapter",
        Category::SystemTool},
    {"Disk Management", "System Tool", "diskmgmt.msc", "",
        "create and format hard disk partitions",
        "partition format drive volume ssd hdd",
        Category::SystemTool},
    {"Edit the system environment variables", "Control Panel", "SystemPropertiesAdvanced.exe", "",
        "environment variables|system properties|advanced system settings",
        "path env vars performance virtual memory",
        Category::ControlPanel},
    {"Edit environment variables for your account", "Control Panel", "rundll32.exe",
        "sysdm.cpl,EditEnvironmentVariables",
        "user environment variables",
        "path env vars",
        Category::ControlPanel},
    {"About your PC", "Windows Settings", "ms-settings:about", "",
        "system about|pc specs|device specifications",
        "ram cpu processor rename pc windows version",
        Category::Settings},
    {"System Information", "System Tool", "msinfo32.exe", "",
        "msinfo32",
        "bios motherboard hardware specs summary",
        Category::SystemTool},
    {"Storage settings", "Windows Settings", "ms-settings:storagesense", "",
        "disk space|storage sense|cleanup recommendations",
        "temporary files free space cleanup",
        Category::Settings},
    {"Task Manager", "System Tool", "taskmgr.exe", "",
        "process manager",
        "processes cpu memory gpu performance end task kill",
        Category::SystemTool},
    {"Resource Monitor", "System Tool", "resmon.exe", "",
        "resmon",
        "cpu disk network memory monitor",
        Category::SystemTool},
    {"Services", "System Tool", "services.msc", "",
        "windows services",
        "background service daemon restart",
        Category::SystemTool},
    {"Event Viewer", "System Tool", "eventvwr.msc", "",
        "event logs",
        "crash errors system application logs",
        Category::SystemTool},
    {"Registry Editor", "System Tool", "regedit.exe", "",
        "regedit",
        "hkey registry keys",
        Category::SystemTool},
    {"Task Scheduler", "System Tool", "taskschd.msc", "",
        "scheduled tasks",
        "schedule automation trigger",
        Category::SystemTool},
    {"Computer Management", "System Tool", "compmgmt.msc", "",
        "administrative tools",
        "local users groups storage",
        Category::SystemTool},
    {"DirectX Diagnostic Tool", "System Tool", "dxdiag.exe", "",
        "dxdiag",
        "graphics gpu directx sound",
        Category::SystemTool},
    {"Control Panel", "Control Panel", "control.exe", "",
        "classic control panel",
        "system administration",
        Category::ControlPanel},
    {"Clipboard settings", "Windows Settings", "ms-settings:clipboard", "",
        "clipboard history",
        "copy paste sync",
        Category::Settings},
    {"Remote Desktop settings", "Windows Settings", "ms-settings:remotedesktop", "",
        "remote desktop",
        "rdp remote access",
        Category::Settings},
    {"Multitasking settings", "Windows Settings", "ms-settings:multitasking", "",
        "snap windows|virtual desktops",
        "alt tab desktops",
        Category::Settings},

    // ---- Display & personalization ----
    {"Display settings", "Windows Settings", "ms-settings:display", "",
        "screen resolution|change display settings|monitor settings",
        "scale scaling brightness multiple monitors orientation hdr",
        Category::Settings},
    {"Advanced display settings", "Windows Settings", "ms-settings:display-advanced", "",
        "refresh rate|change refresh rate",
        "hz monitor fps display adapter",
        Category::Settings},
    {"Graphics settings", "Windows Settings", "ms-settings:display-advancedgraphics", "",
        "gpu settings",
        "hardware accelerated scheduling graphics performance",
        Category::Settings},
    {"Night light settings", "Windows Settings", "ms-settings:nightlight", "",
        "night light",
        "blue light filter warm screen",
        Category::Settings},
    {"Color & theme settings", "Windows Settings", "ms-settings:colors", "",
        "dark mode|light mode|accent color|color settings",
        "transparency personalization appearance theme",
        Category::Settings},
    {"Background settings", "Windows Settings", "ms-settings:personalization-background", "",
        "wallpaper|desktop background|change background",
        "picture slideshow personalization",
        Category::Settings},
    {"Lock screen settings", "Windows Settings", "ms-settings:lockscreen", "",
        "lock screen",
        "screen saver spotlight",
        Category::Settings},
    {"Taskbar settings", "Windows Settings", "ms-settings:taskbar", "",
        "taskbar",
        "system tray icons auto hide alignment",
        Category::Settings},
    {"Fonts settings", "Windows Settings", "ms-settings:fonts", "",
        "fonts",
        "install typeface typography",
        Category::Settings},
    {"Themes", "Windows Settings", "ms-settings:themes", "",
        "themes and related settings|desktop icon settings",
        "cursor sounds personalization",
        Category::Settings},

    // ---- Sound & audio ----
    {"Sound settings", "Windows Settings", "ms-settings:sound", "",
        "audio settings|speaker settings|microphone settings",
        "volume output input headphones mic",
        Category::Settings},
    {"Volume mixer", "Windows Settings", "ms-settings:apps-volume", "",
        "app volume and device preferences|sound mixer",
        "per app audio sound",
        Category::Settings},
    {"Change system sounds", "Control Panel", "mmsys.cpl", "",
        "sound control panel|playback devices|recording devices",
        "classic audio speakers microphone",
        Category::ControlPanel},

    // ---- Bluetooth, devices & input ----
    {"Bluetooth & devices", "Windows Settings", "ms-settings:bluetooth", "",
        "bluetooth settings|add a bluetooth device|bluetooth and other devices",
        "pair headphones controller wireless",
        Category::Settings},
    {"Printers & scanners", "Windows Settings", "ms-settings:printers", "",
        "add a printer|printer settings",
        "print queue scanner",
        Category::Settings},
    {"Mouse settings", "Windows Settings", "ms-settings:mousetouchpad", "",
        "mouse",
        "pointer speed scroll wheel cursor",
        Category::Settings},
    {"Additional mouse settings", "Control Panel", "main.cpl", "",
        "mouse properties|pointer options",
        "pointer precision acceleration double click",
        Category::ControlPanel},
    {"Touchpad settings", "Windows Settings", "ms-settings:devices-touchpad", "",
        "touchpad|trackpad settings",
        "gestures tap to click",
        Category::Settings},
    {"Keyboard settings", "Windows Settings", "ms-settings:easeofaccess-keyboard", "",
        "keyboard accessibility",
        "sticky keys filter keys typing",
        Category::Settings},
    {"Game Mode settings", "Windows Settings", "ms-settings:gaming-gamemode", "",
        "game mode",
        "gaming performance",
        Category::Settings},

    // ---- Network & internet ----
    {"Wi-Fi settings", "Windows Settings", "ms-settings:network-wifi", "",
        "wifi settings|wireless network",
        "internet connect ssid",
        Category::Settings},
    {"Network & internet", "Windows Settings", "ms-settings:network-status", "",
        "network settings|ethernet settings|internet settings",
        "connection adapter status",
        Category::Settings},
    {"View network connections", "Control Panel", "ncpa.cpl", "",
        "network adapters|change adapter options|network connections",
        "ethernet wifi dns ip tcpip",
        Category::ControlPanel},
    {"VPN settings", "Windows Settings", "ms-settings:network-vpn", "",
        "vpn",
        "virtual private network",
        Category::Settings},
    {"Proxy settings", "Windows Settings", "ms-settings:network-proxy", "",
        "proxy",
        "http proxy pac",
        Category::Settings},
    {"Airplane mode", "Windows Settings", "ms-settings:network-airplanemode", "",
        "flight mode",
        "wireless off",
        Category::Settings},
    {"Mobile hotspot", "Windows Settings", "ms-settings:network-mobilehotspot", "",
        "hotspot",
        "tethering share internet",
        Category::Settings},

    // ---- Update, security & privacy ----
    {"Windows Update", "Windows Settings", "ms-settings:windowsupdate", "",
        "check for updates|update settings",
        "patch upgrade update history",
        Category::Settings},
    {"Windows Security", "Windows Settings", "ms-settings:windowsdefender", "",
        "windows defender|virus and threat protection",
        "antivirus malware scan exclusion",
        Category::Settings},
    {"Windows Defender Firewall", "Control Panel", "firewall.cpl", "",
        "firewall settings|allow an app through firewall",
        "ports inbound outbound network security",
        Category::ControlPanel},
    {"Windows Defender Firewall with Advanced Security", "System Tool", "wf.msc", "",
        "advanced firewall",
        "firewall rules ports inbound outbound",
        Category::SystemTool},
    {"Privacy & security", "Windows Settings", "ms-settings:privacy", "",
        "privacy settings",
        "permissions camera microphone location",
        Category::Settings},
    {"Notifications settings", "Windows Settings", "ms-settings:notifications", "",
        "notifications and actions|do not disturb|focus assist",
        "banners alerts quiet hours",
        Category::Settings},
    {"Recovery options", "Windows Settings", "ms-settings:recovery", "",
        "reset this pc|advanced startup",
        "troubleshoot reinstall restore",
        Category::Settings},
    {"Credential Manager", "Control Panel", "control.exe", "/name Microsoft.CredentialManager",
        "manage windows credentials",
        "saved passwords credentials",
        Category::ControlPanel},
    {"User Account Control settings", "Control Panel", "UserAccountControlSettings.exe", "",
        "uac settings|change user account control settings",
        "admin prompt elevation",
        Category::ControlPanel},

    // ---- Time, language, accounts & accessibility ----
    {"Date & time settings", "Windows Settings", "ms-settings:dateandtime", "",
        "change time zone|clock settings|date and time",
        "sync time timezone",
        Category::Settings},
    {"Language & region", "Windows Settings", "ms-settings:regionlanguage", "",
        "language settings|region settings|keyboard layout",
        "input language locale regional format",
        Category::Settings},
    {"Accounts & sign-in options", "Windows Settings", "ms-settings:signinoptions", "",
        "sign-in options|change password|windows hello|pin settings",
        "fingerprint face lock login account",
        Category::Settings},
    {"Accessibility settings", "Windows Settings", "ms-settings:easeofaccess", "",
        "ease of access",
        "narrator magnifier high contrast captions",
        Category::Settings},
}};

namespace detail {

[[nodiscard]] constexpr char AsciiLower(char c) noexcept {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] constexpr bool IsSeparator(char c) noexcept {
    return c == ' ' || c == '\t' || c == '-' || c == '/' || c == '&' || c == '|' || c == ',';
}

[[nodiscard]] constexpr bool IsWordStart(std::string_view text, size_t pos) noexcept {
    return pos == 0 || IsSeparator(text[pos - 1]);
}

[[nodiscard]] constexpr uint32_t CharBit(char c) noexcept {
    const char lc = AsciiLower(c);
    if (lc >= 'a' && lc <= 'z') {
        return 1U << static_cast<unsigned>(lc - 'a');
    }
    if (lc >= '0' && lc <= '9') {
        return 1U << 26U;
    }
    return 0U;
}

[[nodiscard]] constexpr uint64_t Prefix2Bits(char c0, char c1) noexcept {
    const unsigned a = static_cast<unsigned>(static_cast<unsigned char>(AsciiLower(c0)));
    const unsigned b = static_cast<unsigned>(static_cast<unsigned char>(AsciiLower(c1)));
    const unsigned h1 = (a * 31U + b) & 63U;
    const unsigned h2 = ((a * 17U) ^ (b * 7U)) & 63U;
    return (1ULL << h1) | (1ULL << h2);
}

// Compact 16-byte hot prefilter record (69 * 16 = 1,104 B = 18 cache lines)
// kept separate from secondary per-field masks so rejected entries never load
// title/alias metadata cache lines.
struct FilterMeta {
    uint64_t allPrefix2 = 0;
    uint32_t allWordStarts = 0;
    uint32_t allChars = 0;
};

struct FieldMeta {
    uint64_t titlePrefix2 = 0;
    uint64_t aliasPrefix2 = 0;
    uint32_t titleWordStarts = 0;
    uint32_t titleChars = 0;
    uint32_t aliasWordStarts = 0;
    uint32_t aliasChars = 0;
    char titleFirstChar = '\0';
};

consteval void AccumulateMasks(std::string_view text, uint32_t& wordStarts, uint32_t& chars,
    uint64_t& prefix2) noexcept {
    for (size_t i = 0; i < text.size(); ++i) {
        const uint32_t bit = CharBit(text[i]);
        chars |= bit;
        if (IsWordStart(text, i)) {
            wordStarts |= bit;
            if (i + 1 < text.size()) {
                prefix2 |= Prefix2Bits(text[i], text[i + 1]);
            }
        }
    }
}

struct MetaTables {
    std::array<FilterMeta, kEntries.size()> filter{};
    std::array<FieldMeta, kEntries.size()> field{};
    std::array<char, kEntries.size()> firstChar{};
};

consteval MetaTables BuildMetaTables() noexcept {
    MetaTables tables{};
    for (size_t i = 0; i < kEntries.size(); ++i) {
        const Entry& e = kEntries[i];
        FieldMeta& fm = tables.field[i];
        FilterMeta& fl = tables.filter[i];
        fm.titleFirstChar = e.title.empty() ? '\0' : AsciiLower(e.title.front());
        tables.firstChar[i] = fm.titleFirstChar;
        AccumulateMasks(e.title, fm.titleWordStarts, fm.titleChars, fm.titlePrefix2);
        AccumulateMasks(e.aliases, fm.aliasWordStarts, fm.aliasChars, fm.aliasPrefix2);
        uint32_t kwWordStarts = 0;
        uint32_t kwChars = 0;
        uint64_t kwPrefix2 = 0;
        AccumulateMasks(e.keywords, kwWordStarts, kwChars, kwPrefix2);
        fl.allWordStarts = fm.titleWordStarts | fm.aliasWordStarts | kwWordStarts;
        fl.allChars = fm.titleChars | fm.aliasChars | kwChars;
        fl.allPrefix2 = fm.titlePrefix2 | fm.aliasPrefix2 | kwPrefix2;
    }
    return tables;
}

inline constexpr MetaTables kMeta = BuildMetaTables();

// Finds the first word-start position in `haystack` where `needle` (already lowercased) matches.
[[nodiscard]] inline size_t FindWordStart(std::string_view haystack, std::string_view needle) noexcept {
    if (needle.empty() || needle.size() > haystack.size()) {
        return std::string_view::npos;
    }
    const size_t last = haystack.size() - needle.size();
    const char first = needle[0];
    size_t i = 0;
    for (;;) {
        if (AsciiLower(haystack[i]) == first) {
            size_t j = 1;
            while (j < needle.size() && AsciiLower(haystack[i + j]) == needle[j]) {
                ++j;
            }
            if (j == needle.size()) {
                return i;
            }
        }
        // Advance to the next word start (character immediately after a separator).
        while (i < last && !IsSeparator(haystack[i])) {
            ++i;
        }
        ++i;
        if (i > last) {
            return std::string_view::npos;
        }
    }
}

[[nodiscard]] inline bool HasWordStartMatch(std::string_view text, std::string_view token) noexcept {
    return FindWordStart(text, token) != std::string_view::npos;
}

// Normalizes a phrase for exact / prefix comparison (lowercase, single spaces).
[[nodiscard]] inline std::string NormalizePhrase(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    bool pendingSpace = false;
    for (const char c : text) {
        if (c == ' ' || c == '\t' || c == '/') {
            if (!out.empty()) {
                pendingSpace = true;
            }
            continue;
        }
        if (pendingSpace) {
            out.push_back(' ');
            pendingSpace = false;
        }
        out.push_back(AsciiLower(c));
    }
    return out;
}

// Zero-allocation comparison of normalized `phrase` against already-normalized `joinedQuery`.
enum class PhraseMatch : uint8_t { None, PrefixWord, Exact };

[[nodiscard]] inline PhraseMatch CompareNormalized(std::string_view phrase,
    std::string_view joinedQuery) noexcept {
    size_t qi = 0;
    bool pendingSpace = false;
    bool started = false;
    for (const char c : phrase) {
        if (c == ' ' || c == '\t' || c == '/') {
            if (started) {
                pendingSpace = true;
            }
            continue;
        }
        if (pendingSpace) {
            if (qi == joinedQuery.size()) {
                return PhraseMatch::PrefixWord;
            }
            if (joinedQuery[qi] != ' ') {
                return PhraseMatch::None;
            }
            ++qi;
            pendingSpace = false;
        }
        started = true;
        if (qi == joinedQuery.size() || AsciiLower(c) != joinedQuery[qi]) {
            return PhraseMatch::None;
        }
        ++qi;
    }
    return qi == joinedQuery.size() ? PhraseMatch::Exact : PhraseMatch::None;
}

// Scores a single phrase (title or alias) on the same scale as FileIndex::Search,
// requiring word-start token matches (so queries like "ram" do not match
// "Programs") and applying a slight (-20) base preference for installed apps.
[[nodiscard]] inline bool ScorePhrase(std::string_view phrase, const std::string_view* tokens,
    size_t tokenCount, std::string_view joinedQuery, bool prefixOnly, int32_t& outScore) noexcept {
    int32_t score = -20 - static_cast<int32_t>((std::min<size_t>)(phrase.size(), 120)) * 2;
    bool firstAtZero = false;
    for (size_t t = 0; t < tokenCount; ++t) {
        const std::string_view token = tokens[t];
        if (prefixOnly) {
            if (token.size() > phrase.size()) {
                return false;
            }
            for (size_t j = 0; j < token.size(); ++j) {
                if (AsciiLower(phrase[j]) != token[j]) {
                    return false;
                }
            }
            if (t == 0) {
                firstAtZero = true;
            }
            score += 600;
            continue;
        }
        const size_t pos = FindWordStart(phrase, token);
        if (pos == std::string_view::npos) {
            return false;
        }
        if (pos == 0) {
            if (t == 0) {
                firstAtZero = true;
            }
            score += 600;
        } else {
            score += 400;
        }
    }
    // Exact and multi-word prefix bonuses require tokens[0] to start the phrase.
    if (firstAtZero) {
        const PhraseMatch match = CompareNormalized(phrase, joinedQuery);
        if (match == PhraseMatch::Exact) {
            score += 600;
        } else if (tokenCount >= 2 && match == PhraseMatch::PrefixWord) {
            score += 150;
        }
    }
    outScore = score;
    return true;
}

}  // namespace detail

[[nodiscard]] inline std::vector<Hit> Search(std::string_view queryUtf8, size_t limit) {
    if (limit == 0 || queryUtf8.empty()) {
        return {};
    }
    // Lowercase and split on whitespace and '/' into stack storage (zero heap
    // allocations for normal queries).
    constexpr size_t kStackQueryBytes = 256;
    constexpr size_t kMaxTokens = 16;
    char loweredStack[kStackQueryBytes];
    std::string loweredHeap;
    char* loweredData = loweredStack;
    if (queryUtf8.size() > kStackQueryBytes) {
        loweredHeap.resize(queryUtf8.size());
        loweredData = loweredHeap.data();
    }

    size_t loweredLen = 0;
    std::string_view tokens[kMaxTokens];
    size_t tokenCount = 0;
    size_t nonSpaceChars = 0;
    uint32_t queryWordStarts = 0;
    uint32_t queryChars = 0;
    uint64_t queryPrefix2 = 0;
    size_t i = 0;
    while (i < queryUtf8.size()) {
        while (i < queryUtf8.size() &&
            (queryUtf8[i] == ' ' || queryUtf8[i] == '\t' || queryUtf8[i] == '/')) {
            ++i;
        }
        const size_t start = i;
        while (i < queryUtf8.size() && queryUtf8[i] != ' ' && queryUtf8[i] != '\t' && queryUtf8[i] != '/') {
            ++i;
        }
        if (i > start) {
            if (tokenCount >= kMaxTokens) {
                return {};
            }
            if (loweredLen > 0) {
                loweredData[loweredLen++] = ' ';
            }
            const size_t tokenStart = loweredLen;
            for (size_t k = start; k < i; ++k) {
                const char lc = detail::AsciiLower(queryUtf8[k]);
                loweredData[loweredLen++] = lc;
                const uint32_t bit = detail::CharBit(lc);
                queryChars |= bit;
                if (k == start) {
                    queryWordStarts |= bit;
                }
            }
            const size_t tokLen = loweredLen - tokenStart;
            if (tokLen >= 2) {
                queryPrefix2 |= detail::Prefix2Bits(loweredData[tokenStart], loweredData[tokenStart + 1]);
            }
            tokens[tokenCount++] = std::string_view(loweredData + tokenStart, tokLen);
            nonSpaceChars += tokLen;
        }
    }
    if (tokenCount == 0) {
        return {};
    }
    const std::string_view lowered(loweredData, loweredLen);
    const bool singleChar = nonSpaceChars == 1;
    const char singleFirstChar = lowered[0];

    Hit hits[kEntries.size()];
    size_t hitCount = 0;
    if (singleChar) {
        // 1-char query: exact O(1) prefix match against contiguous 69-byte firstChar table.
        for (size_t idx = 0; idx < kEntries.size(); ++idx) {
            if (detail::kMeta.firstChar[idx] == singleFirstChar) {
                const int32_t score = 580 -
                    static_cast<int32_t>((std::min<size_t>)(kEntries[idx].title.size(), 120)) * 2;
                hits[hitCount++] = {idx, score};
            }
        }
    } else {
        for (size_t idx = 0; idx < kEntries.size(); ++idx) {
            const detail::FilterMeta& fl = detail::kMeta.filter[idx];
            // Compact 16-byte L1 prefilter rejects >95% of entries without touching field metadata.
            if ((fl.allPrefix2 & queryPrefix2) != queryPrefix2 ||
                (fl.allWordStarts & queryWordStarts) != queryWordStarts ||
                (fl.allChars & queryChars) != queryChars) {
                continue;
            }

            const detail::FieldMeta& meta = detail::kMeta.field[idx];
            const Entry& entry = kEntries[idx];
            bool matched = false;
            int32_t bestScore = INT32_MIN;

            int32_t titleScore = 0;
            if ((meta.titlePrefix2 & queryPrefix2) == queryPrefix2 &&
                (meta.titleWordStarts & queryWordStarts) == queryWordStarts &&
                (meta.titleChars & queryChars) == queryChars &&
                detail::ScorePhrase(entry.title, tokens, tokenCount, lowered, false, titleScore)) {
                matched = true;
                bestScore = titleScore;
            }

            // Check pipe-separated aliases.
            if (!entry.aliases.empty() &&
                (meta.aliasPrefix2 & queryPrefix2) == queryPrefix2 &&
                (meta.aliasWordStarts & queryWordStarts) == queryWordStarts &&
                (meta.aliasChars & queryChars) == queryChars) {
                size_t pos = 0;
                while (pos < entry.aliases.size()) {
                    size_t bar = entry.aliases.find('|', pos);
                    if (bar == std::string_view::npos) {
                        bar = entry.aliases.size();
                    }
                    const std::string_view alias = entry.aliases.substr(pos, bar - pos);
                    int32_t aliasScore = 0;
                    if (!alias.empty() &&
                        detail::ScorePhrase(alias, tokens, tokenCount, lowered, false, aliasScore)) {
                        aliasScore -= 15;  // Primary title wins ties.
                        if (!matched || aliasScore > bestScore) {
                            matched = true;
                            bestScore = aliasScore;
                        }
                    }
                    pos = bar + 1;
                }
            }

            // Cross-field word-start match across title + aliases + keywords for >= 3 char queries.
            if (!matched && nonSpaceChars >= 3) {
                bool allFound = true;
                int32_t combinedScore =
                    -20 - static_cast<int32_t>((std::min<size_t>)(entry.title.size(), 120)) * 2;
                for (size_t t = 0; t < tokenCount; ++t) {
                    const std::string_view token = tokens[t];
                    if (detail::HasWordStartMatch(entry.title, token)) {
                        combinedScore += 250;
                    } else if (detail::HasWordStartMatch(entry.aliases, token)) {
                        combinedScore += 200;
                    } else if (detail::HasWordStartMatch(entry.keywords, token)) {
                        combinedScore += 120;
                    } else {
                        allFound = false;
                        break;
                    }
                }
                if (allFound) {
                    matched = true;
                    bestScore = combinedScore;
                }
            }

            if (matched) {
                hits[hitCount++] = {idx, bestScore};
            }
        }
    }

    if (hitCount == 0) {
        return {};
    }

    const auto better = [](const Hit& a, const Hit& b) noexcept {
        if (a.score != b.score) {
            return a.score > b.score;
        }
        return a.index < b.index;
    };
    const size_t resultCount = (std::min)(hitCount, limit);
    if (hitCount > resultCount) {
        std::partial_sort(hits, hits + resultCount, hits + hitCount, better);
    } else {
        std::sort(hits, hits + hitCount, better);
    }
    return std::vector<Hit>(hits, hits + resultCount);
}

}  // namespace winsettings
