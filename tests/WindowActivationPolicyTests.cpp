// WindowActivationPolicy unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "WindowActivationPolicy.h"

#include <cstdio>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                   \
    do {                                                                                    \
        if (!(condition)) {                                                                 \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (false)

void AppendU16LE(std::vector<uint8_t>& out, uint16_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xFFU));
}

void AppendU32LE(std::vector<uint8_t>& out, uint32_t value) {
    out.push_back(static_cast<uint8_t>(value & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((value >> 24U) & 0xFFU));
}

void AppendWideNul(std::vector<uint8_t>& out, std::wstring_view text) {
    for (wchar_t ch : text) {
        AppendU16LE(out, static_cast<uint16_t>(ch));
    }
    AppendU16LE(out, 0U);
}

void TestWindowEligibility() {
    using window_activation_policy::ShouldIncludeAsApplicationWindow;
    using window_activation_policy::WindowEligibilityInput;

    // Normal Steam SDL_app main window (frameless, unowned, large).
    WindowEligibilityInput steamMain{};
    steamMain.visible = true;
    steamMain.width = 1280;
    steamMain.height = 800;
    EXPECT(ShouldIncludeAsApplicationWindow(steamMain));

    // Owned top-level window WITH WS_EX_APPWINDOW (e.g. hidden dummy owner used by SDL/CEF/Qt).
    WindowEligibilityInput ownedAppWindow = steamMain;
    ownedAppWindow.hasOwner = true;
    ownedAppWindow.hasAppWindowExStyle = true;
    EXPECT(ShouldIncludeAsApplicationWindow(ownedAppWindow));

    // Owned popup/dialog WITHOUT WS_EX_APPWINDOW must remain excluded.
    WindowEligibilityInput ownedDialog = steamMain;
    ownedDialog.hasOwner = true;
    ownedDialog.hasAppWindowExStyle = false;
    EXPECT(!ShouldIncludeAsApplicationWindow(ownedDialog));

    // Non-iconic 0x0 ghost helper window carrying WS_OVERLAPPEDWINDOW / WS_EX_APPWINDOW
    // (CEF/Steam helper) must be rejected so it never masks or steals activation.
    WindowEligibilityInput zeroGhost{};
    zeroGhost.visible = true;
    zeroGhost.hasOverlappedWindowStyle = true;
    zeroGhost.hasAppWindowExStyle = true;
    zeroGhost.width = 0;
    zeroGhost.height = 0;
    EXPECT(!ShouldIncludeAsApplicationWindow(zeroGhost));

    // Fully transparent (LWA_ALPHA == 0) non-iconic layered window must be rejected.
    WindowEligibilityInput invisibleLayered = steamMain;
    invisibleLayered.hasOverlappedWindowStyle = true;
    invisibleLayered.hasZeroAlphaLayered = true;
    EXPECT(!ShouldIncludeAsApplicationWindow(invisibleLayered));

    // Minimized frameless window (e.g. minimized CS2 / Discord / Steam) parks at small
    // iconic bounds and must remain eligible for restoration.
    WindowEligibilityInput minimizedFrameless{};
    minimizedFrameless.visible = true;
    minimizedFrameless.isIconic = true;
    minimizedFrameless.width = 160;
    minimizedFrameless.height = 28;
    EXPECT(ShouldIncludeAsApplicationWindow(minimizedFrameless));

    // Small frameless non-iconic auxiliary popup stays excluded.
    WindowEligibilityInput smallPopup{};
    smallPopup.visible = true;
    smallPopup.width = 180;
    smallPopup.height = 120;
    EXPECT(!ShouldIncludeAsApplicationWindow(smallPopup));
}

void TestPictureInPictureDetection() {
    using window_activation_policy::IsPictureInPictureWindow;

    // Floating topmost browser PiP windows must still be filtered.
    EXPECT(IsPictureInPictureWindow(L"Picture in picture", true));
    EXPECT(IsPictureInPictureWindow(L"Picture-in-Picture", true));
    EXPECT(IsPictureInPictureWindow(L"YouTube - PiP", true));
    EXPECT(IsPictureInPictureWindow(L"Picture-in-Picture", false));
    EXPECT(IsPictureInPictureWindow(L"PiP", false));

    // Non-topmost terminal/editor windows running `pip` must NOT be hidden from the dock.
    EXPECT(!IsPictureInPictureWindow(L"pip install requests", false));
    EXPECT(!IsPictureInPictureWindow(L"Administrator: pip upgrade", false));
    EXPECT(!IsPictureInPictureWindow(L"winget upgrade --all", false));
    EXPECT(!IsPictureInPictureWindow(L"Steam", false));
}

void TestPrimaryWindowSelection() {
    using window_activation_policy::SelectPrimaryWindowIndex;
    using window_activation_policy::WindowCandidateInfo;

    // Normal multi-window app (e.g. two Chrome windows): preserve topmost z-order (index 0).
    const WindowCandidateInfo twoNormal[] = {
        {true, false},
        {true, false},
    };
    EXPECT(SelectPrimaryWindowIndex(twoNormal, 99U) == 0U);
    EXPECT(SelectPrimaryWindowIndex(twoNormal, 1U) == 1U);

    // Steam with an untitled helper window above the real "Steam" main window:
    // skip the untitled helper and focus the titled main window.
    const WindowCandidateInfo helperAboveMain[] = {
        {false, false},
        {true, false},
    };
    EXPECT(SelectPrimaryWindowIndex(helperAboveMain, 99U) == 1U);

    // Disabled window (modal popup open) still outranks an untitled helper.
    const WindowCandidateInfo disabledMainBelowHelper[] = {
        {false, false},
        {true, true},
    };
    EXPECT(SelectPrimaryWindowIndex(disabledMainBelowHelper, 99U) == 1U);
}

void TestSteamDirectoryPrefixAndAppExecLink() {
    using window_activation_policy::AppExecLinkInfo;
    using window_activation_policy::IsSkippedSteamSubdirectory;
    using window_activation_policy::ParseAppExecLinkPayload;
    using window_activation_policy::PathMatchesDirectoryPrefix;

    // CS2 lives 3 directories deep under Counter-Strike Global Offensive.
    EXPECT(PathMatchesDirectoryPrefix(
        L"C:\\Program Files (x86)\\Steam\\steamapps\\common\\Counter-Strike Global Offensive\\game\\bin\\win64\\cs2.exe",
        L"c:\\program files (x86)\\steam\\steamapps\\common\\counter-strike global offensive"));
    EXPECT(PathMatchesDirectoryPrefix(
        L"D:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\game\\bin\\win64\\cs2.exe",
        L"D:\\SteamLibrary\\steamapps\\common\\Counter-Strike Global Offensive\\"));

    // Sibling folder with shared prefix must NOT match.
    EXPECT(!PathMatchesDirectoryPrefix(
        L"C:\\Steam\\steamapps\\common\\Counter-Strike Global Offensive Beta\\cs2.exe",
        L"C:\\Steam\\steamapps\\common\\Counter-Strike Global Offensive"));

    EXPECT(IsSkippedSteamSubdirectory(L"_CommonRedist"));
    EXPECT(IsSkippedSteamSubdirectory(L"EasyAntiCheat"));
    EXPECT(!IsSkippedSteamSubdirectory(L"game"));
    EXPECT(!IsSkippedSteamSubdirectory(L"win64"));

    // Valid IO_REPARSE_TAG_APPEXECLINK payload (e.g. wt.exe -> WindowsTerminal.exe).
    std::vector<uint8_t> payload;
    AppendU32LE(payload, 0x8000001BU);  // IO_REPARSE_TAG_APPEXECLINK
    AppendU16LE(payload, 0U);           // ReparseDataLength patched below
    AppendU16LE(payload, 0U);           // Reserved
    AppendU32LE(payload, 3U);           // Version 3
    AppendWideNul(payload, L"Microsoft.WindowsTerminal_8wekyb3d8bbwe");
    AppendWideNul(payload, L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App");
    AppendWideNul(payload,
        L"C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.22.0.0_x64__8wekyb3d8bbwe\\WindowsTerminal.exe");
    const uint16_t dataLen = static_cast<uint16_t>(payload.size() - 8U);
    payload[4] = static_cast<uint8_t>(dataLen & 0xFFU);
    payload[5] = static_cast<uint8_t>((dataLen >> 8U) & 0xFFU);

    AppExecLinkInfo parsed{};
    EXPECT(ParseAppExecLinkPayload(payload, parsed));
    EXPECT(parsed.packageFamily == L"Microsoft.WindowsTerminal_8wekyb3d8bbwe");
    EXPECT(parsed.aumid == L"Microsoft.WindowsTerminal_8wekyb3d8bbwe!App");
    EXPECT(parsed.targetPath ==
        L"C:\\Program Files\\WindowsApps\\Microsoft.WindowsTerminal_1.22.0.0_x64__8wekyb3d8bbwe\\WindowsTerminal.exe");

    // Wrong reparse tag or truncated buffer must fail cleanly.
    std::vector<uint8_t> wrongTag = payload;
    wrongTag[0] = 0x00U;
    EXPECT(!ParseAppExecLinkPayload(wrongTag, parsed));
    EXPECT(!ParseAppExecLinkPayload(std::span<const uint8_t>(payload.data(), 10U), parsed));
}

void TestRestoreCommandSelection() {
    using window_activation_policy::RestoreCommandForMinimizedWindow;
    using window_activation_policy::RestoreShowCommand;

    EXPECT(RestoreCommandForMinimizedWindow(false, false) == RestoreShowCommand::None);
    EXPECT(RestoreCommandForMinimizedWindow(false, true) == RestoreShowCommand::None);
    // Minimized normal/frameless window (e.g. CS2 after Win+D + Alt+Tab) -> SW_RESTORE.
    EXPECT(RestoreCommandForMinimizedWindow(true, false) == RestoreShowCommand::Restore);
    // Minimized-from-maximized window (WPF_RESTORETOMAXIMIZED) -> SW_SHOWMAXIMIZED.
    EXPECT(RestoreCommandForMinimizedWindow(true, true) == RestoreShowCommand::ShowMaximized);
}

void TestActivationEscalationLadder() {
    using window_activation_policy::ActivationState;
    using window_activation_policy::ActivationStep;
    using window_activation_policy::NextActivationStep;

    // 1) Non-minimized window: succeeds on Stage 0 -> stops immediately.
    ActivationState s{};
    s.currentFgValid = true;
    auto t = NextActivationStep(s);
    EXPECT(t.step == ActivationStep::DirectForeground);
    s.stage = t.nextStage;
    s.targetActivated = true;
    t = NextActivationStep(s);
    EXPECT(t.step == ActivationStep::Done);

    // 2) Non-minimized window (e.g. elevated winget Terminal behind Chrome):
    // direct SetForegroundWindow denied -> escalates through AttachForegroundThread ->
    // InputNudgeForeground -> SwitchToWindow -> AsyncRaiseAndFlash without repeats.
    s = {};
    s.currentFgValid = true;
    std::vector<ActivationStep> steps;
    for (int i = 0; i < 8; ++i) {
        t = NextActivationStep(s);
        if (t.step == ActivationStep::Done) {
            break;
        }
        steps.push_back(t.step);
        s.stage = t.nextStage;
    }
    EXPECT(steps.size() == 5U);
    EXPECT(steps[0] == ActivationStep::DirectForeground);
    EXPECT(steps[1] == ActivationStep::AttachForegroundThread);
    EXPECT(steps[2] == ActivationStep::InputNudgeForeground);
    EXPECT(steps[3] == ActivationStep::SwitchToWindow);
    EXPECT(steps[4] == ActivationStep::AsyncRaiseAndFlash);

    // 3) Elevated foreground window (e.g. Admin Terminal running winget in foreground)
    // while clicking Steam/Chrome/minimized CS2: skips UIPI-blocked AttachThreadInput
    // and SendInput, jumping straight to SwitchToWindow.
    s = {};
    s.currentFgValid = true;
    s.currentFgElevated = true;
    s.currentlyIconic = true;
    steps.clear();
    for (int i = 0; i < 8; ++i) {
        t = NextActivationStep(s);
        if (t.step == ActivationStep::Done) {
            break;
        }
        steps.push_back(t.step);
        s.stage = t.nextStage;
    }
    EXPECT(steps.size() == 3U);
    EXPECT(steps[0] == ActivationStep::DirectForeground);
    EXPECT(steps[1] == ActivationStep::SwitchToWindow);
    EXPECT(steps[2] == ActivationStep::AsyncRaiseAndFlash);

    // 4) Minimized non-maximized window (e.g. minimized CS2 after Win+D + Alt+Tab):
    // ShowWindowAsync(SW_RESTORE) already ran before the ladder, so full foreground-lock
    // escalation runs including SwitchToWindow if earlier stages fail.
    s = {};
    s.currentlyIconic = true;
    s.currentFgValid = true;
    steps.clear();
    for (int i = 0; i < 8; ++i) {
        t = NextActivationStep(s);
        if (t.step == ActivationStep::Done) {
            break;
        }
        steps.push_back(t.step);
        s.stage = t.nextStage;
    }
    EXPECT(steps.size() == 5U);
    EXPECT(steps[0] == ActivationStep::DirectForeground);
    EXPECT(steps[1] == ActivationStep::AttachForegroundThread);
    EXPECT(steps[2] == ActivationStep::InputNudgeForeground);
    EXPECT(steps[3] == ActivationStep::SwitchToWindow);
    EXPECT(steps[4] == ActivationStep::AsyncRaiseAndFlash);

    // 5) Minimized-from-maximized window whose async SW_SHOWMAXIMIZED hasn't cleared
    // WS_MINIMIZE yet: skips SwitchToWindow so it cannot queue a redundant SC_RESTORE
    // that would un-maximize the window.
    s = {};
    s.restoreToMaximized = true;
    s.currentlyIconic = true;
    s.currentFgValid = true;
    steps.clear();
    for (int i = 0; i < 8; ++i) {
        t = NextActivationStep(s);
        if (t.step == ActivationStep::Done) {
            break;
        }
        steps.push_back(t.step);
        s.stage = t.nextStage;
    }
    EXPECT(steps.size() == 4U);
    EXPECT(steps[0] == ActivationStep::DirectForeground);
    EXPECT(steps[1] == ActivationStep::AttachForegroundThread);
    EXPECT(steps[2] == ActivationStep::InputNudgeForeground);
    EXPECT(steps[3] == ActivationStep::AsyncRaiseAndFlash);

    // 6) Minimized-from-maximized window that already cleared WS_MINIMIZE before Stage 3:
    // SwitchToWindow is safe and runs as normal.
    s = {};
    s.restoreToMaximized = true;
    s.currentlyIconic = false;
    s.currentFgValid = true;
    s.currentFgElevated = true;
    steps.clear();
    for (int i = 0; i < 8; ++i) {
        t = NextActivationStep(s);
        if (t.step == ActivationStep::Done) {
            break;
        }
        steps.push_back(t.step);
        s.stage = t.nextStage;
    }
    EXPECT(steps.size() == 3U);
    EXPECT(steps[0] == ActivationStep::DirectForeground);
    EXPECT(steps[1] == ActivationStep::SwitchToWindow);
    EXPECT(steps[2] == ActivationStep::AsyncRaiseAndFlash);

    // 7) Hung target (e.g. fullscreen game mid-mode-switch): only DirectForeground,
    // NEVER AttachThreadInput / SwitchToThisWindow / SendInput / Flash.
    s = {};
    s.targetHung = true;
    s.currentlyIconic = true;
    s.currentFgValid = true;
    t = NextActivationStep(s);
    EXPECT(t.step == ActivationStep::DirectForeground);
    s.stage = t.nextStage;
    t = NextActivationStep(s);
    EXPECT(t.step == ActivationStep::Done);
}

}  // namespace

int main() {
    TestWindowEligibility();
    TestPictureInPictureDetection();
    TestPrimaryWindowSelection();
    TestSteamDirectoryPrefixAndAppExecLink();
    TestRestoreCommandSelection();
    TestActivationEscalationLadder();
    if (g_failures > 0) {
        std::fprintf(stderr, "WindowActivationPolicyTests: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("WindowActivationPolicyTests: all passed\n");
    return 0;
}
