// ActiveDockPolicy unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "ActiveDockPolicy.h"

#include <cmath>
#include <cstdio>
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

void ReferenceBoxBlur2Pass(std::vector<float>& shadow, int width, int height, int blurRadius) {
    std::vector<float> blurTemp(static_cast<size_t>(width) * static_cast<size_t>(height), 0.0F);
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                float sum = 0.0F;
                int count = 0;
                const int x0 = (std::max)(0, x - blurRadius);
                const int x1 = (std::min)(width - 1, x + blurRadius);
                for (int sx = x0; sx <= x1; ++sx) {
                    sum += shadow[static_cast<size_t>(y) * static_cast<size_t>(width) +
                        static_cast<size_t>(sx)];
                    ++count;
                }
                blurTemp[static_cast<size_t>(y) * static_cast<size_t>(width) +
                    static_cast<size_t>(x)] = count > 0 ? sum / static_cast<float>(count) : 0.0F;
            }
        }
        for (int y = 0; y < height; ++y) {
            for (int x = 0; x < width; ++x) {
                float sum = 0.0F;
                int count = 0;
                const int y0 = (std::max)(0, y - blurRadius);
                const int y1 = (std::min)(height - 1, y + blurRadius);
                for (int sy = y0; sy <= y1; ++sy) {
                    sum += blurTemp[static_cast<size_t>(sy) * static_cast<size_t>(width) +
                        static_cast<size_t>(x)];
                    ++count;
                }
                shadow[static_cast<size_t>(y) * static_cast<size_t>(width) +
                    static_cast<size_t>(x)] = count > 0 ? sum / static_cast<float>(count) : 0.0F;
            }
        }
    }
}

void TestMonitorHotZoneAndHookGate() {
    using active_dock_policy::FindNearestMonitorIndex;
    using active_dock_policy::IsPointInMonitorBottomHotZone;
    using active_dock_policy::IsSuppressedSelfDirt;
    using active_dock_policy::ShouldPostHookPointer;

    const std::pair<HMONITOR, RECT> monitors[2] = {
        {reinterpret_cast<HMONITOR>(1), {0, 0, 2560, 1440}},
        {reinterpret_cast<HMONITOR>(2), {2560, 180, 4480, 1260}},
    };
    EXPECT(IsPointInMonitorBottomHotZone({1200, 1435}, monitors, monitors[0].second, 8));
    EXPECT(!IsPointInMonitorBottomHotZone({1200, 1430}, monitors, monitors[0].second, 8));
    EXPECT(IsPointInMonitorBottomHotZone({3000, 1255}, monitors, monitors[0].second, 8));
    EXPECT(FindNearestMonitorIndex({4600, 500}, monitors) == 1);

    EXPECT(ShouldPostHookPointer(true, true, false, false, false, false));
    EXPECT(!ShouldPostHookPointer(true, true, true, false, false, false));
    EXPECT(!ShouldPostHookPointer(false, false, false, true, false, true));
    EXPECT(ShouldPostHookPointer(false, false, false, false, true, true));
    EXPECT(!ShouldPostHookPointer(false, false, false, false, true, false));
    EXPECT(ShouldPostHookPointer(false, false, false, false, false, false));

    const RECT dockRect{680, 1310, 1880, 1436};
    EXPECT(IsSuppressedSelfDirt({700, 1320, 1860, 1430}, dockRect, 1020ULL, 1000ULL));
    EXPECT(!IsSuppressedSelfDirt({700, 1320, 1860, 1430}, dockRect, 1200ULL, 1000ULL));
    EXPECT(!IsSuppressedSelfDirt({0, 0, 2560, 1440}, dockRect, 1010ULL, 1000ULL));
}

void TestExactSlidingHoverShadowBlur() {
    constexpr int kWidth = 260;
    constexpr int kHeight = 84;
    constexpr int kRadius = 10;
    std::vector<float> initial(static_cast<size_t>(kWidth) * static_cast<size_t>(kHeight), 0.0F);
    for (int y = 18; y < kHeight - 20; ++y) {
        for (int x = 18; x < kWidth - 18; ++x) {
            const float dx = static_cast<float>((std::min)(x - 18, (kWidth - 19) - x));
            const float dy = static_cast<float>((std::min)(y - 18, (kHeight - 21) - y));
            initial[static_cast<size_t>(y) * static_cast<size_t>(kWidth) + static_cast<size_t>(x)] =
                std::clamp((std::min)(dx, dy) / 4.0F, 0.0F, 1.0F);
        }
    }

    std::vector<float> expected = initial;
    ReferenceBoxBlur2Pass(expected, kWidth, kHeight, kRadius);

    std::vector<float> actual = initial;
    active_dock_policy::BoxBlurTruncated2Pass(actual.data(), kWidth, kHeight, kRadius);

    float maxDiff = 0.0F;
    int quantDiffs = 0;
    for (size_t i = 0; i < actual.size(); ++i) {
        maxDiff = (std::max)(maxDiff, std::fabs(actual[i] - expected[i]));
        const int qRef = static_cast<int>(std::lround(expected[i] * 0.28F * 255.0F));
        const int qAct = static_cast<int>(std::lround(actual[i] * 0.28F * 255.0F));
        if (qRef != qAct) {
            ++quantDiffs;
        }
    }
    EXPECT(maxDiff < 1.0e-6F);
    EXPECT(quantDiffs == 0);
}

void TestGameAndFullscreenSuppression() {
    using active_dock_policy::ForegroundWindowSnapshot;
    using active_dock_policy::IsCursorClippedToWindow;
    using active_dock_policy::IsGameWindowClass;
    using active_dock_policy::ShouldSuppressDockForForeground;
    using active_dock_policy::ShouldSuppressSearchHotkeyForForeground;

    // Minecraft 1.13+ (GLFW30 on OpenJDK), legacy Minecraft 1.6-1.12.2 (LWJGL),
    // and common native game-engine window classes.
    EXPECT(IsGameWindowClass(L"GLFW30"));
    EXPECT(IsGameWindowClass(L"glfw31"));
    EXPECT(IsGameWindowClass(L"GLFW"));
    EXPECT(IsGameWindowClass(L"LWJGL"));
    EXPECT(IsGameWindowClass(L"SDL_app"));
    EXPECT(IsGameWindowClass(L"UnityWndClass"));
    EXPECT(IsGameWindowClass(L"UnrealWindow"));
    EXPECT(IsGameWindowClass(L"Godot_Engine"));

    // Non-game Java/desktop classes must not be classified as games.
    EXPECT(!IsGameWindowClass(L""));
    EXPECT(!IsGameWindowClass(L"SunAwtFrame"));
    EXPECT(!IsGameWindowClass(L"Chrome_WidgetWin_1"));
    EXPECT(!IsGameWindowClass(L"CabinetWClass"));
    EXPECT(!IsGameWindowClass(L"UnityContainerWndClass"));
    EXPECT(!IsGameWindowClass(L"GLFWHelper"));

    // Cursor confinement checks.
    const RECT virtualSingle{0, 0, 2560, 1440};
    const RECT maximizedMc{-8, -8, 2568, 1448};
    EXPECT(!IsCursorClippedToWindow(virtualSingle, maximizedMc, virtualSingle));
    EXPECT(IsCursorClippedToWindow({0, 31, 2560, 1440}, maximizedMc, virtualSingle));
    EXPECT(IsCursorClippedToWindow({508, 331, 1346, 772}, {500, 300, 1354, 780}, virtualSingle));
    EXPECT(!IsCursorClippedToWindow({100, 100, 300, 300}, {500, 300, 1354, 780}, virtualSingle));

    // Maximized Minecraft modpack (OpenJDK/GLFW30 with caption+frame, cursor
    // free in inventory/hotbar): suppresses both dock edge-show and Ctrl+Space.
    ForegroundWindowSnapshot maximizedMinecraft{};
    maximizedMinecraft.hasForeground = true;
    maximizedMinecraft.hasCaptionOrThickFrame = true;
    maximizedMinecraft.isZoomed = true;
    maximizedMinecraft.coversMonitor = true;
    maximizedMinecraft.noChrome = false;
    maximizedMinecraft.isGameWindowClass = true;
    EXPECT(ShouldSuppressDockForForeground(maximizedMinecraft));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(maximizedMinecraft));

    // Restored (non-maximized) Minecraft window: Ctrl+Space still suppressed so
    // sprint+jump never opens Search; dock remains available when cursor is free,
    // and suppressed while 3D camera pointer-lock clips the cursor.
    ForegroundWindowSnapshot windowedMinecraft{};
    windowedMinecraft.hasForeground = true;
    windowedMinecraft.hasCaptionOrThickFrame = true;
    windowedMinecraft.isGameWindowClass = true;
    EXPECT(!ShouldSuppressDockForForeground(windowedMinecraft));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(windowedMinecraft));
    windowedMinecraft.cursorClippedToWindow = true;
    EXPECT(ShouldSuppressDockForForeground(windowedMinecraft));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(windowedMinecraft));

    // Normal maximized desktop app (browser, VS Code, IntelliJ SunAwtFrame):
    // keeps both dock edge-show and Ctrl+Space.
    ForegroundWindowSnapshot normalMaximized{};
    normalMaximized.hasForeground = true;
    normalMaximized.hasCaptionOrThickFrame = true;
    normalMaximized.isZoomed = true;
    normalMaximized.coversMonitor = true;
    normalMaximized.noChrome = false;
    normalMaximized.isGameWindowClass = false;
    EXPECT(!ShouldSuppressDockForForeground(normalMaximized));
    EXPECT(!ShouldSuppressSearchHotkeyForForeground(normalMaximized));

    // Chromeless F11 / windowed-fullscreen keeps caption/frame flags but has 0
    // non-client chrome: suppresses both dock and Ctrl+Space.
    ForegroundWindowSnapshot chromelessFullscreen = normalMaximized;
    chromelessFullscreen.noChrome = true;
    EXPECT(ShouldSuppressDockForForeground(chromelessFullscreen));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(chromelessFullscreen));

    // Exclusive D3D fullscreen suppresses Ctrl+Space even without a foreground HWND.
    ForegroundWindowSnapshot d3dOnly{};
    d3dOnly.d3dFullscreen = true;
    EXPECT(!ShouldSuppressDockForForeground(d3dOnly));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(d3dOnly));

    // Multi-monitor Search hotkey scoping: fullscreen video / F11 / QUNS_BUSY
    // on Monitor A suppresses Ctrl+Space while the cursor is on Monitor A,
    // but allows Ctrl+Space when the cursor moves to Monitor B.
    using active_dock_policy::ShouldSuppressSearchHotkeyAtCursor;
    using active_dock_policy::ShouldTrackCursorMonitorForSearchHotkey;

    ForegroundWindowSnapshot fullscreenVideo = chromelessFullscreen;
    fullscreenVideo.qunsBusy = true;
    fullscreenVideo.fillsHalfMonitor = true;
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(fullscreenVideo, true));
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(fullscreenVideo, false));
    EXPECT(ShouldTrackCursorMonitorForSearchHotkey(fullscreenVideo, 2U, true));
    EXPECT(!ShouldTrackCursorMonitorForSearchHotkey(fullscreenVideo, 1U, true));
    EXPECT(!ShouldTrackCursorMonitorForSearchHotkey(fullscreenVideo, 2U, false));

    // D3D fullscreen with an identified foreground monitor allows Search on
    // another monitor, while D3D fullscreen with no foreground HWND stays
    // suppressed because the fullscreen monitor cannot be disambiguated.
    ForegroundWindowSnapshot d3dWithWindow = fullscreenVideo;
    d3dWithWindow.d3dFullscreen = true;
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(d3dWithWindow, true));
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(d3dWithWindow, false));
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(d3dOnly, true));
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(d3dOnly, false));
    EXPECT(!ShouldTrackCursorMonitorForSearchHotkey(d3dOnly, 2U, false));

    // Clipped cursor (3D camera pointer lock) keeps Search suppressed; unclipped
    // game window allows Search once the cursor moves to another monitor.
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(windowedMinecraft, true));
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(windowedMinecraft, false));
    windowedMinecraft.cursorClippedToWindow = false;
    EXPECT(ShouldSuppressSearchHotkeyAtCursor(windowedMinecraft, true));
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(windowedMinecraft, false));

    // Normal maximized desktop app never suppresses or needs monitor tracking.
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(normalMaximized, true));
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(normalMaximized, false));
    EXPECT(!ShouldTrackCursorMonitorForSearchHotkey(normalMaximized, 2U, true));

    // Steam client (SDL_app) is a desktop launcher, not a game: Spotlight and
    // dock remain available whether Steam is maximized or in fullscreen/Big Picture,
    // while actual SDL_app games still suppress them.
    using active_dock_policy::IsDesktopLauncherExecutable;
    EXPECT(IsDesktopLauncherExecutable(L"steam.exe"));
    EXPECT(IsDesktopLauncherExecutable(L"STEAM.EXE"));
    EXPECT(IsDesktopLauncherExecutable(L"steamwebhelper.exe"));
    EXPECT(IsDesktopLauncherExecutable(L"steam"));
    EXPECT(IsDesktopLauncherExecutable(L"steamwebhelper"));
    EXPECT(!IsDesktopLauncherExecutable(L"cs2.exe"));
    EXPECT(!IsDesktopLauncherExecutable(L"GameOverlayUI.exe"));
    EXPECT(!IsDesktopLauncherExecutable(L"steamvr.exe"));

    ForegroundWindowSnapshot steamFullscreen{};
    steamFullscreen.hasForeground = true;
    steamFullscreen.hasCaptionOrThickFrame = false;
    steamFullscreen.isZoomed = false;
    steamFullscreen.coversMonitor = true;
    steamFullscreen.noChrome = true;
    steamFullscreen.isDesktopLauncher = true;
    steamFullscreen.d3dFullscreen = true;
    steamFullscreen.qunsBusy = true;
    steamFullscreen.fillsHalfMonitor = true;
    EXPECT(!ShouldSuppressDockForForeground(steamFullscreen));
    EXPECT(!ShouldSuppressSearchHotkeyForForeground(steamFullscreen));
    EXPECT(!ShouldSuppressSearchHotkeyAtCursor(steamFullscreen, true));

    ForegroundWindowSnapshot steamMaximized{};
    steamMaximized.hasForeground = true;
    steamMaximized.hasCaptionOrThickFrame = true;
    steamMaximized.isZoomed = true;
    steamMaximized.coversMonitor = true;
    steamMaximized.noChrome = true;
    steamMaximized.isDesktopLauncher = true;
    EXPECT(!ShouldSuppressDockForForeground(steamMaximized));
    EXPECT(!ShouldSuppressSearchHotkeyForForeground(steamMaximized));

    // Real SDL_app game still suppresses both dock and Spotlight.
    ForegroundWindowSnapshot sdlGame{};
    sdlGame.hasForeground = true;
    sdlGame.hasCaptionOrThickFrame = false;
    sdlGame.coversMonitor = true;
    sdlGame.noChrome = true;
    sdlGame.isGameWindowClass = true;
    sdlGame.isDesktopLauncher = false;
    EXPECT(ShouldSuppressDockForForeground(sdlGame));
    EXPECT(ShouldSuppressSearchHotkeyForForeground(sdlGame));
}

void TestCursorMonitorCrossingTracker() {
    using active_dock_policy::DidCursorCrossMonitor;

    const HMONITOR monA = reinterpret_cast<HMONITOR>(1);
    const HMONITOR monB = reinterpret_cast<HMONITOR>(2);
    const std::pair<HMONITOR, RECT> monitors[2] = {
        {monA, {0, 0, 2560, 1440}},
        {monB, {2560, 180, 4480, 1260}},
    };

    HMONITOR lastMon = monA;
    RECT lastRect = monitors[0].second;

    // Motion inside Monitor A never triggers a sync.
    EXPECT(!DidCursorCrossMonitor({100, 100}, monitors, lastMon, lastRect));
    EXPECT(!DidCursorCrossMonitor({2559, 1439}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monA);

    // Clamped coordinates outside Monitor A's edge still nearest Monitor A: no spam.
    EXPECT(!DidCursorCrossMonitor({-2, 500}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monA);

    // Crossing onto Monitor B triggers exactly once and updates tracked state.
    EXPECT(DidCursorCrossMonitor({2560, 500}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monB);
    EXPECT(lastRect.left == 2560 && lastRect.right == 4480);

    // Subsequent motion on Monitor B does not re-trigger.
    EXPECT(!DidCursorCrossMonitor({3200, 600}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monB);

    // Crossing back to Monitor A triggers once and updates back to Monitor A.
    EXPECT(DidCursorCrossMonitor({2500, 600}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monA);
    EXPECT(lastRect.left == 0 && lastRect.right == 2560);

    // After display-change invalidation (nullptr), the next move re-syncs once.
    lastMon = nullptr;
    lastRect = {};
    EXPECT(DidCursorCrossMonitor({3000, 600}, monitors, lastMon, lastRect));
    EXPECT(lastMon == monB);
    EXPECT(!DidCursorCrossMonitor({3100, 600}, monitors, lastMon, lastRect));

    // Empty monitor cache fails safely without triggering.
    const std::span<const std::pair<HMONITOR, RECT>> emptyMonitors{};
    EXPECT(!DidCursorCrossMonitor({100, 100}, emptyMonitors, lastMon, lastRect));
}

void TestStartMenuFallbackPolicy() {
    using active_dock_policy::NextStartMenuAction;
    using active_dock_policy::StartMenuAction;

    // Already opened (or closed): never fire a second toggle.
    EXPECT(NextStartMenuAction(1U, true, true, false, false) == StartMenuAction::None);
    EXPECT(NextStartMenuAction(1U, false, false, false, false) == StartMenuAction::None);

    // Foreground moved to another window (e.g. Start host or third-party Start
    // menu) while trying to open: treat as opened so we don't toggle it shut.
    EXPECT(NextStartMenuAction(1U, false, true, true, false) == StartMenuAction::None);

    // Non-elevated foreground and Start still closed: escalate WinKey -> CtrlEsc -> None.
    EXPECT(NextStartMenuAction(1U, false, true, false, false) == StartMenuAction::WinKey);
    EXPECT(NextStartMenuAction(2U, false, true, false, false) == StartMenuAction::CtrlEsc);
    EXPECT(NextStartMenuAction(3U, false, true, false, false) == StartMenuAction::None);

    // Elevated foreground blocks SendInput via UIPI: retry SC_TASKLIST once, then stop.
    EXPECT(NextStartMenuAction(1U, false, true, false, true) == StartMenuAction::SysCommand);
    EXPECT(NextStartMenuAction(2U, false, true, false, true) == StartMenuAction::None);
}

void TestHoverLabelSelfDirtSuppression() {
    using active_dock_policy::IsSuppressedDockOrHoverDirt;

    const RECT dockRect{680, 1310, 1880, 1436};
    // Hover bubble overlaps the top shadow margin of dockRect and extends above it.
    const RECT hoverRect{900, 1270, 1100, 1335};

    // Dock-only self-dirt.
    EXPECT(IsSuppressedDockOrHoverDirt({700, 1320, 1860, 1430}, dockRect, 1020ULL, 1000ULL,
        hoverRect, 0ULL));
    // Hover-label-only dirt extending above dockRect.top.
    EXPECT(IsSuppressedDockOrHoverDirt({900, 1270, 1100, 1335}, dockRect, 1020ULL, 0ULL,
        hoverRect, 1000ULL));
    // Merged DWM dirty rect covering both dock and hover label when both presented recently.
    EXPECT(IsSuppressedDockOrHoverDirt({680, 1270, 1880, 1436}, dockRect, 1020ULL, 1005ULL,
        hoverRect, 1010ULL));
    // Merged rect must NOT be suppressed if only the dock (or only the hover label) presented.
    EXPECT(!IsSuppressedDockOrHoverDirt({680, 1270, 1880, 1436}, dockRect, 1020ULL, 1005ULL,
        hoverRect, 0ULL));
    EXPECT(!IsSuppressedDockOrHoverDirt({680, 1270, 1880, 1436}, dockRect, 1020ULL, 0ULL,
        hoverRect, 1010ULL));
    // External window dirt outside both dock and hover label must never be suppressed.
    EXPECT(!IsSuppressedDockOrHoverDirt({0, 0, 2560, 1440}, dockRect, 1020ULL, 1005ULL,
        hoverRect, 1010ULL));
    // Past the suppression window: no longer suppressed.
    EXPECT(!IsSuppressedDockOrHoverDirt({900, 1270, 1100, 1335}, dockRect, 1100ULL, 1005ULL,
        hoverRect, 1010ULL));
}

void TestBackdropCadenceBackoff() {
    using active_dock_policy::BackdropCadence;
    using active_dock_policy::kBackdropDeepIdleHysteresisTicks;
    using active_dock_policy::kBackdropRestingHysteresisTicks;
    using active_dock_policy::NextBackdropCadence;

    uint32_t streak = 0;
    // Active ticks always reset streak and hold fast monitor-refresh cadence.
    EXPECT(NextBackdropCadence(true, streak) == BackdropCadence::Fast);
    EXPECT(streak == 0U);

    // Stay fast during the initial hysteresis window so brief pauses don't stutter.
    for (uint32_t i = 0; i < kBackdropRestingHysteresisTicks; ++i) {
        EXPECT(NextBackdropCadence(false, streak) == BackdropCadence::Fast);
    }
    // Then step down to resting (33 ms) for the deep-idle hysteresis window (~3 s).
    for (uint32_t i = 0; i < kBackdropDeepIdleHysteresisTicks; ++i) {
        EXPECT(NextBackdropCadence(false, streak) == BackdropCadence::Resting);
    }
    // Sustained static desktop settles at Idle (125 ms) without unbounded counter growth.
    const uint32_t settledStreak = streak;
    EXPECT(NextBackdropCadence(false, streak) == BackdropCadence::Idle);
    EXPECT(NextBackdropCadence(false, streak) == BackdropCadence::Idle);
    EXPECT(streak == settledStreak);

    // Any desktop activity immediately promotes back to Fast and resets streak.
    EXPECT(NextBackdropCadence(true, streak) == BackdropCadence::Fast);
    EXPECT(streak == 0U);
}

void TestExclusiveFullscreenModeAndHookPolicy() {
    using active_dock_policy::DisplayModeMatchInput;
    using active_dock_policy::ForegroundWindowSnapshot;
    using active_dock_policy::IsTemporaryFullscreenDisplayMode;
    using active_dock_policy::ShouldDeferShellWorkAreaForFullscreen;
    using active_dock_policy::ShouldSuppressDockForForeground;
    using active_dock_policy::ShouldSuspendMouseHookForExclusiveFullscreen;

    // 4:3 stretched exclusive fullscreen (1280x960 on a 2560x1440 desktop) after
    // observing the native desktop mode: stays detected even during brief Alt-Tab
    // foreground flicker before the desktop resolution restores.
    DisplayModeMatchInput cs2Mode{};
    cs2Mode.valid = true;
    cs2Mode.isRemoteSession = false;
    cs2Mode.currentWidth = 1280U;
    cs2Mode.currentHeight = 960U;
    cs2Mode.registryWidth = 2560U;
    cs2Mode.registryHeight = 1440U;
    cs2Mode.sawRegistryMatchOnDesktop = true;
    cs2Mode.hasFullscreenOrGameForeground = false;
    EXPECT(IsTemporaryFullscreenDisplayMode(cs2Mode));
    EXPECT(ShouldDeferShellWorkAreaForFullscreen(true, false));

    // Restored desktop resolution matches registry: no longer temporary mode.
    DisplayModeMatchInput desktopMode = cs2Mode;
    desktopMode.currentWidth = 2560U;
    desktopMode.currentHeight = 1440U;
    EXPECT(!IsTemporaryFullscreenDisplayMode(desktopMode));
    EXPECT(!ShouldDeferShellWorkAreaForFullscreen(false, false));

    // Native-res D3D exclusive fullscreen still defers shell/work-area mutation.
    EXPECT(ShouldDeferShellWorkAreaForFullscreen(false, true));

    // Dock launched while CS2 was already in 4:3 exclusive fullscreen (never saw
    // desktop match yet, but fullscreen/game is foreground).
    DisplayModeMatchInput launchedMidGame = cs2Mode;
    launchedMidGame.sawRegistryMatchOnDesktop = false;
    launchedMidGame.hasFullscreenOrGameForeground = true;
    EXPECT(IsTemporaryFullscreenDisplayMode(launchedMidGame));

    // Virtual/non-standard display where current != registry on normal desktop
    // without ever matching or running a game must not permanently defer taskbar.
    DisplayModeMatchInput virtualDisplay = cs2Mode;
    virtualDisplay.sawRegistryMatchOnDesktop = false;
    virtualDisplay.hasFullscreenOrGameForeground = false;
    EXPECT(!IsTemporaryFullscreenDisplayMode(virtualDisplay));

    // RDP session and invalid/zero modes never trigger temporary fullscreen defer.
    DisplayModeMatchInput rdpMode = cs2Mode;
    rdpMode.isRemoteSession = true;
    EXPECT(!IsTemporaryFullscreenDisplayMode(rdpMode));
    DisplayModeMatchInput invalidMode = cs2Mode;
    invalidMode.valid = false;
    EXPECT(!IsTemporaryFullscreenDisplayMode(invalidMode));
    DisplayModeMatchInput zeroMode = cs2Mode;
    zeroMode.registryWidth = 0U;
    EXPECT(!IsTemporaryFullscreenDisplayMode(zeroMode));

    // CS2 SDL_app popup mid-mode-switch: WS_POPUP (!hasCaptionOrThickFrame) whose
    // 4:3 window rect does not yet match the 16:9 monitor rect must still suppress
    // the dock immediately, and foreground D3D exclusive fullscreen suppresses too.
    ForegroundWindowSnapshot cs2MidSwitch{};
    cs2MidSwitch.hasForeground = true;
    cs2MidSwitch.hasCaptionOrThickFrame = false;
    cs2MidSwitch.coversMonitor = false;
    cs2MidSwitch.isGameWindowClass = true;
    EXPECT(ShouldSuppressDockForForeground(cs2MidSwitch));

    ForegroundWindowSnapshot d3dFg{};
    d3dFg.hasForeground = true;
    d3dFg.hasCaptionOrThickFrame = true;
    d3dFg.d3dFullscreen = true;
    EXPECT(ShouldSuppressDockForForeground(d3dFg));

    // Exclusive-fullscreen WH_MOUSE_LL suspension works even without Boost on
    // single-monitor or cursor-clipped multi-monitor, while keeping multi-monitor
    // free-cursor dock reveal intact.
    EXPECT(ShouldSuspendMouseHookForExclusiveFullscreen(true, true, false, false, false, false));
    EXPECT(ShouldSuspendMouseHookForExclusiveFullscreen(true, false, true, false, false, false));
    EXPECT(!ShouldSuspendMouseHookForExclusiveFullscreen(true, false, false, false, false, false));
    EXPECT(!ShouldSuspendMouseHookForExclusiveFullscreen(true, true, true, true, false, false));
    EXPECT(!ShouldSuspendMouseHookForExclusiveFullscreen(true, true, true, false, true, false));
    EXPECT(!ShouldSuspendMouseHookForExclusiveFullscreen(true, true, true, false, false, true));
    EXPECT(!ShouldSuspendMouseHookForExclusiveFullscreen(false, true, true, false, false, false));
}

void TestPopupSelfDirtSuppression() {
    using active_dock_policy::EvaluatePopupRegionDirt;
    using active_dock_policy::kPopupSelfCatchUpDelayMs;
    using active_dock_policy::NotePopupSelfPresent;
    using active_dock_policy::PopupSelfDirtState;

    const RECT qsRegion{1400, 700, 1820, 1360};
    const RECT micDirty{1480, 920, 1590, 940};
    const RECT videoBehindQs{1420, 740, 1780, 1100};
    const RECT outsideQs{100, 100, 500, 500};

    PopupSelfDirtState state{};

    // Partial mic-meter present suppresses its own dirty rect on the next tick.
    NotePopupSelfPresent(state, micDirty, 1000ULL);
    const RECT micArr[1] = {micDirty};
    EXPECT(!EvaluatePopupRegionDirt(qsRegion, micArr, true, 1016ULL, state));
    EXPECT(state.deferredCheckDueMs == 1016ULL + kPopupSelfCatchUpDelayMs);

    // External video moving behind QS (not contained inside micDirty) triggers immediately!
    const RECT videoArr[1] = {videoBehindQs};
    EXPECT(EvaluatePopupRegionDirt(qsRegion, videoArr, true, 1020ULL, state));
    EXPECT(state.deferredCheckDueMs == 0ULL);

    // Dirt outside QS never marks QS dirty.
    const RECT outsideArr[1] = {outsideQs};
    EXPECT(!EvaluatePopupRegionDirt(qsRegion, outsideArr, true, 1025ULL, state));

    // Continuous 25 Hz mic ticks cannot slide the deferred catch-up deadline forever.
    NotePopupSelfPresent(state, micDirty, 2000ULL);
    EXPECT(!EvaluatePopupRegionDirt(qsRegion, micArr, true, 2016ULL, state));
    const uint64_t firstDue = state.deferredCheckDueMs;
    EXPECT(firstDue == 2016ULL + kPopupSelfCatchUpDelayMs);
    NotePopupSelfPresent(state, micDirty, 2040ULL);
    EXPECT(!EvaluatePopupRegionDirt(qsRegion, micArr, true, 2056ULL, state));
    EXPECT(state.deferredCheckDueMs == firstDue);
    NotePopupSelfPresent(state, micDirty, 2080ULL);
    EXPECT(!EvaluatePopupRegionDirt(qsRegion, micArr, true, 2096ULL, state));
    EXPECT(state.deferredCheckDueMs == firstDue);
    // Once catch-up deadline is reached, EvaluatePopupRegionDirt returns true once and clears it.
    EXPECT(EvaluatePopupRegionDirt(qsRegion, micArr, true, firstDue, state));
    EXPECT(state.deferredCheckDueMs == 0ULL);
}

}  // namespace

int main() {
    TestMonitorHotZoneAndHookGate();
    TestExactSlidingHoverShadowBlur();
    TestGameAndFullscreenSuppression();
    TestCursorMonitorCrossingTracker();
    TestStartMenuFallbackPolicy();
    TestHoverLabelSelfDirtSuppression();
    TestBackdropCadenceBackoff();
    TestExclusiveFullscreenModeAndHookPolicy();
    TestPopupSelfDirtSuppression();
    if (g_failures != 0) {
        std::fprintf(stderr, "ActiveDockPolicyTests: %d failure(s).\n", g_failures);
        return 1;
    }
    std::printf("ActiveDockPolicyTests: all passed.\n");
    return 0;
}
