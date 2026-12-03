#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwctype>
#include <span>
#include <string>
#include <string_view>

namespace window_activation_policy {

struct WindowEligibilityInput {
    bool visible = false;
    bool isChild = false;
    bool isToolWindow = false;
    bool isNoActivate = false;
    bool isCloaked = false;
    bool hasOwner = false;
    bool hasAppWindowExStyle = false;
    bool isIconic = false;
    bool hasOverlappedWindowStyle = false;
    bool hasZeroAlphaLayered = false;
    long width = 0;
    long height = 0;
};

[[nodiscard]] constexpr bool ShouldIncludeAsApplicationWindow(
    const WindowEligibilityInput& w) noexcept {
    if (!w.visible || w.isChild || w.isToolWindow || w.isNoActivate || w.isCloaked) {
        return false;
    }
    // Match Windows taskbar rules: owned top-level windows are excluded unless
    // they explicitly carry WS_EX_APPWINDOW (e.g. apps using a hidden dummy
    // owner window such as SDL/CEF/Steam, Qt, or installers).
    if (w.hasOwner && !w.hasAppWindowExStyle) {
        return false;
    }
    // Minimized windows report parked/small bounds (e.g. 160x28 at -32000,-32000)
    // and must remain discoverable so clicking their dock icon restores them.
    if (w.isIconic) {
        return true;
    }
    // Reject non-iconic zero-area or fully transparent helper windows even if
    // they carry WS_OVERLAPPEDWINDOW or WS_EX_APPWINDOW (CEF/Steam helpers).
    if (w.width <= 0 || w.height <= 0 || w.hasZeroAlphaLayered) {
        return false;
    }
    if (w.hasOverlappedWindowStyle || w.hasAppWindowExStyle) {
        return true;
    }
    return w.width >= 240 && w.height >= 180;
}

[[nodiscard]] constexpr wchar_t ToLowerAscii(wchar_t c) noexcept {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

[[nodiscard]] constexpr bool EqualsIgnoreCaseAscii(std::wstring_view left,
    std::wstring_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t i = 0; i < left.size(); ++i) {
        if (ToLowerAscii(left[i]) != ToLowerAscii(right[i])) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool IsTitleWordChar(wchar_t c) noexcept {
    return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
        (c >= L'0' && c <= L'9') || c == L'_';
}

[[nodiscard]] constexpr bool IsPictureInPictureWindow(std::wstring_view title,
    bool isTopmost) noexcept {
    if (title.size() < 3U) {
        return false;
    }
    if (EqualsIgnoreCaseAscii(title, L"pip") ||
        EqualsIgnoreCaseAscii(title, L"picture-in-picture") ||
        EqualsIgnoreCaseAscii(title, L"picture in picture")) {
        return true;
    }
    if (!isTopmost) {
        return false;
    }
    for (size_t i = 0; i + 3U <= title.size(); ++i) {
        const wchar_t c1 = ToLowerAscii(title[i]);
        const wchar_t c2 = ToLowerAscii(title[i + 1U]);
        const wchar_t c3 = ToLowerAscii(title[i + 2U]);
        if (c1 == L'p' && c2 == L'i') {
            if (c3 == L'p') {
                const bool startsWord = i == 0 || !IsTitleWordChar(title[i - 1U]);
                const bool endsWord = i + 3U == title.size() || !IsTitleWordChar(title[i + 3U]);
                if (startsWord && endsWord) {
                    return true;
                }
            } else if (c3 == L'c' && i + 18U <= title.size()) {
                const std::wstring_view slice = title.substr(i, 18U);
                if (EqualsIgnoreCaseAscii(slice, L"picture-in-picture") ||
                    EqualsIgnoreCaseAscii(slice, L"picture in picture")) {
                    return true;
                }
            }
        }
    }
    return false;
}

struct WindowCandidateInfo {
    bool hasTitle = false;
    bool disabled = false;
};

// Picks the best primary window to focus from a topmost-first z-order list,
// preserving topmost z-order within the same tier while preventing untitled or
// disabled helper windows from outranking the app's real main window.
[[nodiscard]] constexpr size_t SelectPrimaryWindowIndex(
    std::span<const WindowCandidateInfo> windows, size_t preferredIndex) noexcept {
    if (windows.empty()) {
        return 0U;
    }
    if (preferredIndex < windows.size()) {
        return preferredIndex;
    }
    auto tierFor = [](const WindowCandidateInfo& w) constexpr noexcept -> int {
        if (w.hasTitle && !w.disabled) {
            return 0;
        }
        if (w.hasTitle) {
            return 1;
        }
        if (!w.disabled) {
            return 2;
        }
        return 3;
    };
    size_t bestIndex = 0U;
    int bestTier = tierFor(windows[0]);
    for (size_t i = 1U; i < windows.size(); ++i) {
        const int tier = tierFor(windows[i]);
        if (tier < bestTier) {
            bestTier = tier;
            bestIndex = i;
            if (bestTier == 0) {
                break;
            }
        }
    }
    return bestIndex;
}

[[nodiscard]] constexpr bool IsPathSeparator(wchar_t c) noexcept {
    return c == L'\\' || c == L'/';
}

// Case-insensitive directory prefix match on a path-separator boundary.
[[nodiscard]] constexpr bool PathMatchesDirectoryPrefix(std::wstring_view normalizedPath,
    std::wstring_view normalizedDirectory) noexcept {
    while (!normalizedDirectory.empty() && IsPathSeparator(normalizedDirectory.back())) {
        normalizedDirectory.remove_suffix(1U);
    }
    if (normalizedDirectory.empty() || normalizedPath.size() <= normalizedDirectory.size()) {
        return false;
    }
    if (!IsPathSeparator(normalizedPath[normalizedDirectory.size()])) {
        return false;
    }
    for (size_t i = 0; i < normalizedDirectory.size(); ++i) {
        const wchar_t a = normalizedPath[i];
        const wchar_t b = normalizedDirectory[i];
        if (IsPathSeparator(a) && IsPathSeparator(b)) {
            continue;
        }
        if (ToLowerAscii(a) != ToLowerAscii(b)) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool IsSkippedSteamSubdirectory(std::wstring_view folderName) noexcept {
    constexpr std::wstring_view kSkipped[] = {
        L"_commonredist", L"redist", L"directx", L"installers", L"easyanticheat",
        L"battleye", L"support", L"sdk", L"crashreporter", L"dotnet", L"vcredist"};
    for (const std::wstring_view skipped : kSkipped) {
        if (EqualsIgnoreCaseAscii(folderName, skipped)) {
            return true;
        }
    }
    return false;
}

struct AppExecLinkInfo {
    std::wstring packageFamily;
    std::wstring aumid;
    std::wstring targetPath;
};

// Parses a raw FSCTL_GET_REPARSE_POINT buffer for IO_REPARSE_TAG_APPEXECLINK
// (0x8000001B, version 3), which backs Windows Store app execution aliases such
// as wt.exe -> Microsoft.WindowsTerminal_8wekyb3d8bbwe!App / WindowsTerminal.exe.
[[nodiscard]] inline bool ParseAppExecLinkPayload(std::span<const uint8_t> bytes,
    AppExecLinkInfo& out) {
    out = {};
    // Header: ReparseTag(4) + ReparseDataLength(2) + Reserved(2) + Version(4) = 12 bytes.
    if (bytes.size() < 12U) {
        return false;
    }
    const auto readU16 = [&bytes](size_t offset) noexcept -> uint16_t {
        return static_cast<uint16_t>(bytes[offset]) |
            static_cast<uint16_t>(static_cast<uint16_t>(bytes[offset + 1U]) << 8U);
    };
    const auto readU32 = [&bytes](size_t offset) noexcept -> uint32_t {
        return static_cast<uint32_t>(bytes[offset]) |
            (static_cast<uint32_t>(bytes[offset + 1U]) << 8U) |
            (static_cast<uint32_t>(bytes[offset + 2U]) << 16U) |
            (static_cast<uint32_t>(bytes[offset + 3U]) << 24U);
    };

    constexpr uint32_t kAppExecLinkTag = 0x8000001BU;
    const uint32_t tag = readU32(0U);
    const uint16_t dataLength = readU16(4U);
    const uint32_t version = readU32(8U);
    if (tag != kAppExecLinkTag || version != 3U || dataLength < 4U) {
        return false;
    }
    const size_t payloadEnd = (std::min)(bytes.size(), static_cast<size_t>(8U) + dataLength);
    if (payloadEnd <= 12U) {
        return false;
    }

    size_t cursor = 12U;
    auto readWideString = [&]() -> std::wstring {
        std::wstring result;
        while (cursor + 1U < payloadEnd) {
            const uint16_t ch = readU16(cursor);
            cursor += 2U;
            if (ch == 0U) {
                break;
            }
            result.push_back(static_cast<wchar_t>(ch));
        }
        return result;
    };

    out.packageFamily = readWideString();
    out.aumid = readWideString();
    out.targetPath = readWideString();
    return !out.aumid.empty() || !out.targetPath.empty();
}

enum class RestoreShowCommand : uint8_t {
    None = 0,
    Restore = 1,
    ShowMaximized = 2,
};

// Picks the exact ShowWindowAsync command for a minimized window so maximized
// windows restore straight back to SW_SHOWMAXIMIZED while normal/frameless
// windows (such as fullscreen games) un-minimize via SW_RESTORE.
[[nodiscard]] constexpr RestoreShowCommand RestoreCommandForMinimizedWindow(
    bool isIconic, bool restoreToMaximized) noexcept {
    if (!isIconic) {
        return RestoreShowCommand::None;
    }
    return restoreToMaximized ? RestoreShowCommand::ShowMaximized
                              : RestoreShowCommand::Restore;
}

enum class ActivationStep : uint8_t {
    Done = 0,
    DirectForeground = 1,
    AttachForegroundThread = 2,
    InputNudgeForeground = 3,
    SwitchToWindow = 4,
    AsyncRaiseAndFlash = 5,
};

struct ActivationState {
    uint8_t stage = 0U;
    bool targetHung = false;
    bool restoreToMaximized = false;
    bool currentlyIconic = false;
    bool targetActivated = false;
    bool currentFgValid = false;
    bool currentFgIsTarget = false;
    bool currentFgHung = false;
    bool currentFgSameThread = false;
    bool currentFgElevated = false;
};

struct ActivationTransition {
    ActivationStep step = ActivationStep::Done;
    uint8_t nextStage = 5U;
};

// Pure decision table for non-blocking foreground activation from HoverDock's
// WS_EX_NOACTIVATE windows. Minimized targets are already queued for async
// restore via ShowWindowAsync before entering this ladder. Guarantees:
//  - Hung targets never run AttachThreadInput / SwitchToThisWindow / SendInput.
//  - Non-hung targets (including minimized windows such as CS2 after Win+D +
//    Alt+Tab) run DirectForeground -> AttachForegroundThread ->
//    InputNudgeForeground -> SwitchToWindow -> AsyncRaiseAndFlash.
//  - Minimized-from-maximized targets that are still iconic skip SwitchToWindow
//    so SwitchToThisWindow cannot queue a redundant WM_SYSCOMMAND/SC_RESTORE
//    behind ShowWindowAsync(SW_SHOWMAXIMIZED) and un-maximize the window.
//  - Elevated foreground skips UIPI-blocked AttachThreadInput and SendInput,
//    escalating directly to SwitchToWindow (or AsyncRaiseAndFlash when a
//    minimized-from-maximized target is still iconic).
//  - Every escalation step runs at most once.
[[nodiscard]] constexpr ActivationTransition NextActivationStep(
    const ActivationState& s) noexcept {
    if (s.stage == 0U) {
        return {ActivationStep::DirectForeground, 1U};
    }
    if (s.targetHung || s.targetActivated) {
        return {ActivationStep::Done, 5U};
    }
    if (s.stage <= 1U && s.currentFgValid && !s.currentFgIsTarget && !s.currentFgHung &&
        !s.currentFgSameThread && !s.currentFgElevated) {
        return {ActivationStep::AttachForegroundThread, 2U};
    }
    if (s.stage <= 2U && !s.currentFgElevated) {
        return {ActivationStep::InputNudgeForeground, 3U};
    }
    if (s.stage <= 3U && !(s.restoreToMaximized && s.currentlyIconic)) {
        return {ActivationStep::SwitchToWindow, 4U};
    }
    if (s.stage <= 4U) {
        return {ActivationStep::AsyncRaiseAndFlash, 5U};
    }
    return {ActivationStep::Done, 5U};
}

}  // namespace window_activation_policy
