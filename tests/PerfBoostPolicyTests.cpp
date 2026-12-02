// PerfBoostPolicy unit tests (portable; also built on Windows with -DDOCK_BUILD_TESTS=ON).

#include "PerfBoostPolicy.h"

#include <cstdio>
#include <vector>

namespace {

int g_failures = 0;

#define EXPECT(condition)                                                                       \
    do {                                                                                        \
        if (!(condition)) {                                                                     \
            std::fprintf(stderr, "%s:%d: EXPECT failed: %s\n", __FILE__, __LINE__, #condition); \
            ++g_failures;                                                                       \
        }                                                                                       \
    } while (false)

void TestActiveShieldAndProcessTree() {
    using namespace perf_boost_policy;

    // explorer (100) -> steam (200) -> cs2 (300) -> anticheat (301)
    //                -> notepad (400)
    //                -> discord (500, active audio) -> discord_voice (501)
    //                -> updater (600)
    const std::vector<ProcessLink> links = {
        {100, 4, true},    // explorer.exe (shell root)
        {200, 100, false}, // steam.exe
        {201, 200, false}, // steamwebhelper.exe
        {300, 200, false}, // cs2.exe
        {301, 300, false}, // cs2 helper
        {400, 100, false}, // notepad.exe
        {500, 100, false}, // discord.exe
        {501, 500, false}, // discord child
        {600, 100, false}, // updater.exe
    };

    // Seeds: cs2 (300) and discord audio (500).
    const auto shield = BuildProtectedPidSet(links, {300, 500});
    EXPECT(shield.contains(300));  // game
    EXPECT(shield.contains(301));  // game child
    EXPECT(shield.contains(200));  // steam parent
    EXPECT(shield.contains(201));  // steam child
    EXPECT(shield.contains(500));  // discord audio
    EXPECT(shield.contains(501));  // discord child
    // Must stop before explorer.exe so unrelated apps are not falsely shielded.
    EXPECT(!shield.contains(100));
    EXPECT(!shield.contains(400));
    EXPECT(!shield.contains(600));

    // Cycle safety (PID reuse loop).
    const std::vector<ProcessLink> cycleLinks = {
        {10, 20, false},
        {20, 10, false},
    };
    const auto cycleShield = BuildProtectedPidSet(cycleLinks, {10});
    EXPECT(cycleShield.contains(10));
    EXPECT(cycleShield.contains(20));
}

void TestSessionClassification() {
    using namespace perf_boost_policy;

    // Detected game gets boosted even though it's in the protected tree.
    {
        ProcessBoostSignals s{};
        s.pid = 300;
        s.exeName = L"cs2.exe";
        s.isDetectedGame = true;
        s.inProtectedTree = true;
        s.hasWindow = true;
        s.hasVisibleWindow = true;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::BoostGame);
    }

    // Active visible app on a second monitor is never throttled.
    {
        ProcessBoostSignals s{};
        s.pid = 410;
        s.exeName = L"chrome.exe";
        s.hasWindow = true;
        s.hasVisibleWindow = true;
        s.isMinimized = false;
        s.isOccluded = false;
        s.memoryPressureHigh = true;
        s.privateBytes = 500ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::None);
    }

    // Minimized app playing WASAPI audio (e.g. Spotify/Discord voice) is shielded.
    {
        ProcessBoostSignals s{};
        s.pid = 420;
        s.exeName = L"spotify.exe";
        s.hasWindow = true;
        s.hasVisibleWindow = true;
        s.isMinimized = true;
        s.hasActiveAudio = true;
        s.memoryPressureHigh = true;
        s.privateBytes = 300ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::None);
    }

    // Gaming & essential user apps (anti-cheat, launcher, VPN, password mgr,
    // voice/chat, peripheral driver, OBS) are shielded.
    for (std::wstring_view infra : {L"steam.exe", L"vgc.exe", L"lghub_agent.exe",
             L"obs64.exe", L"RTSS.exe", L"VoicemeeterPro.exe", L"EasyAntiCheat_EOS.exe",
             L"discord.exe", L"slack.exe", L"1password.exe", L"wireguard.exe",
             L"tailscale-ipn.exe", L"PowerToys.FancyZones.exe"}) {
        ProcessBoostSignals s{};
        s.pid = 430;
        s.exeName = infra;
        s.memoryPressureHigh = true;
        s.privateBytes = 200ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::None);
    }

    // Recently focused app (within last 60 s) is shielded even if minimized.
    {
        ProcessBoostSignals s{};
        s.pid = 435;
        s.exeName = L"code.exe";
        s.hasWindow = true;
        s.hasVisibleWindow = true;
        s.isMinimized = true;
        s.isRecentlyFocused = true;
        s.memoryPressureHigh = true;
        s.privateBytes = 400ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::None);
    }

    // Active non-noise background workload (e.g. minimized compile/render >= 2% CPU)
    // is shielded, whereas known background noise burning CPU is still throttled.
    {
        ProcessBoostSignals compile{};
        compile.pid = 436;
        compile.exeName = L"ffmpeg.exe";
        compile.cpuPercent = 18.0;
        compile.memoryPressureHigh = true;
        compile.privateBytes = 300ULL * kMiB;
        EXPECT(ClassifyProcessForSession(compile) == SessionProcessAction::None);

        ProcessBoostSignals noise{};
        noise.pid = 437;
        noise.exeName = L"SearchIndexer.exe";
        noise.cpuPercent = 8.0;
        noise.memoryPressureHigh = true;
        noise.privateBytes = 120ULL * kMiB;
        EXPECT(ClassifyProcessForSession(noise) == SessionProcessAction::ThrottleAndTrim);
    }

    // Minimized idle non-essential app without audio: ThrottleBackground when RAM
    // is healthy, ThrottleAndTrim when under RAM pressure.
    {
        ProcessBoostSignals s{};
        s.pid = 440;
        s.exeName = L"notepad.exe";
        s.hasWindow = true;
        s.hasVisibleWindow = true;
        s.isMinimized = true;
        s.memoryPressureHigh = false;
        s.privateBytes = 400ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::ThrottleBackground);

        s.memoryPressureHigh = true;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::ThrottleAndTrim);
    }

    // Windowless background updater under RAM pressure: ThrottleAndTrim if large enough,
    // ThrottleBackground if tiny.
    {
        ProcessBoostSignals s{};
        s.pid = 450;
        s.exeName = L"OneDrive.exe";
        s.hasWindow = false;
        s.memoryPressureHigh = true;
        s.privateBytes = 10ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::ThrottleBackground);

        s.privateBytes = 80ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::ThrottleAndTrim);
    }

    // UI helper is throttled, never trimmed abruptly if it's a helper.
    {
        ProcessBoostSignals s{};
        s.pid = 460;
        s.exeName = L"crashpad_handler.exe";
        s.memoryPressureHigh = true;
        s.privateBytes = 100ULL * kMiB;
        EXPECT(ClassifyProcessForSession(s) == SessionProcessAction::ThrottleBackground);
    }
}

void TestMemoryPressureAndRanking() {
    using namespace perf_boost_policy;

    // 32 GB system with 18 GB free -> no pressure.
    EXPECT(!ShouldTrimWorkingSets(18ULL * kGiB, 32ULL * kGiB));
    EXPECT(!ShouldPurgeStandbyList(18ULL * kGiB, 32ULL * kGiB));

    // 16 GB system with 4.5 GB free -> trim & standby purge trigger.
    EXPECT(ShouldTrimWorkingSets(4500ULL * kMiB, 16ULL * kGiB));
    EXPECT(ShouldPurgeStandbyList(4500ULL * kMiB, 16ULL * kGiB));

    // Zero total -> never trigger.
    EXPECT(!ShouldTrimWorkingSets(0, 0));
    EXPECT(!ShouldPurgeStandbyList(0, 0));

    // High-CPU / low-RAM process outranks idle 500 MB process.
    const double cpuHog = CandidateImpactScore(30ULL * kMiB, 10.0);
    const double idleMem = CandidateImpactScore(500ULL * kMiB, 0.0);
    EXPECT(cpuHog > idleMem);
}

void TestSafeLocalCleanup() {
    using namespace perf_boost_policy;

    CleanupCandidateSignals base{};
    base.pid = 500;
    base.exeName = L"notepad.exe";
    base.hasWindow = true;
    base.hasVisibleWindow = true;
    base.isMinimized = true;
    base.cpuPercent = 0.0;
    base.ageSeconds = 600;
    EXPECT(IsSafeForLocalCleanup(base));

    // Visible unminimized app must NEVER be closed by offline cleanup.
    {
        auto s = base;
        s.isMinimized = false;
        EXPECT(!IsSafeForLocalCleanup(s));
    }
    // Active audio app must NEVER be closed.
    {
        auto s = base;
        s.hasActiveAudio = true;
        EXPECT(!IsSafeForLocalCleanup(s));
    }
    // Busy CPU process must NEVER be closed.
    {
        auto s = base;
        s.cpuPercent = 2.0;
        EXPECT(!IsSafeForLocalCleanup(s));
    }
    // Recently started app must NEVER be closed.
    {
        auto s = base;
        s.ageSeconds = 30;
        EXPECT(!IsSafeForLocalCleanup(s));
    }
    // Gaming infrastructure must NEVER be closed.
    {
        auto s = base;
        s.exeName = L"steam.exe";
        EXPECT(!IsSafeForLocalCleanup(s));
    }
    // Windowless helper of a visible app must NEVER be closed offline.
    {
        auto s = base;
        s.hasWindow = false;
        s.hasVisibleWindow = false;
        s.isMinimized = false;
        s.exeHasAnyVisibleWindow = true;
        EXPECT(!IsSafeForLocalCleanup(s));
    }
}

void TestAutoBoostAndQuiesce() {
    using namespace perf_boost_policy;

    EXPECT(ShouldSuspendMouseHookForBoost(true, true, true, false, false, false));
    EXPECT(!ShouldSuspendMouseHookForBoost(false, true, true, false, false, false));
    EXPECT(!ShouldSuspendMouseHookForBoost(true, true, false, false, false, false));
    EXPECT(!ShouldSuspendMouseHookForBoost(true, true, true, true, false, false));
    EXPECT(!ShouldSuspendMouseHookForBoost(true, true, true, false, true, false));
    EXPECT(DesiredHiddenRefreshMs(true, 400U) == kBoostHiddenRefreshIntervalMs);
    EXPECT(DesiredHiddenRefreshMs(false, 400U) == 400U);

    // PowerHoldTracker: manual desktop boost holds for 3 min then auto-reverts
    // if no game starts; if a game starts during the window, holds for the whole
    // game and auto-reverts 5 s after the game ends.
    {
        PowerHoldTracker hold{};
        hold.Start(10.0, false);
        EXPECT(!hold.Update(false, 100.0));
        EXPECT(!hold.Update(false, 189.0));
        EXPECT(hold.Update(false, 190.5));
        EXPECT(!hold.active);

        // Pre-launch boost followed by game starting 40 s later.
        hold.Start(200.0, false);
        EXPECT(!hold.Update(false, 230.0));
        EXPECT(!hold.Update(true, 240.0));
        EXPECT(hold.seenGame);
        // Long game session (> 3 min) stays boosted the whole time.
        EXPECT(!hold.Update(true, 1000.0));
        // Brief Alt-Tab (3 s) does not revert.
        EXPECT(!hold.Update(false, 1003.0));
        EXPECT(!hold.Update(true, 1004.0));
        // Game exits for >= 5 s -> auto-reverts power & fans!
        EXPECT(!hold.Update(false, 1100.0));
        EXPECT(!hold.Update(false, 1104.0));
        EXPECT(hold.Update(false, 1105.5));
        EXPECT(!hold.active);
    }

    AutoBoostTracker tracker{};
    tracker.enabled = true;

    // Brief game detection (< enter delay) does not activate.
    EXPECT(tracker.Update(true, 10.0) == AutoBoostDecision::NoChange);
    EXPECT(tracker.Update(true, 12.0) == AutoBoostDecision::NoChange);
    // Past enter delay -> activates.
    EXPECT(tracker.Update(true, 13.5) == AutoBoostDecision::Activate);
    EXPECT(tracker.sessionActive);
    EXPECT(tracker.activatedByAuto);

    // Quick Alt-Tab (< exit delay) does not deactivate.
    EXPECT(tracker.Update(false, 20.0) == AutoBoostDecision::NoChange);
    EXPECT(tracker.Update(false, 23.0) == AutoBoostDecision::NoChange);
    EXPECT(tracker.Update(true, 24.0) == AutoBoostDecision::NoChange);

    // Leaving game for >= exit delay -> auto-deactivates.
    EXPECT(tracker.Update(false, 30.0) == AutoBoostDecision::NoChange);
    EXPECT(tracker.Update(false, 35.5) == AutoBoostDecision::Deactivate);
    EXPECT(!tracker.sessionActive);

    // Manual boost while game runs is handled by PowerHoldTracker, not auto-deactivated
    // prematurely; once restored, Auto-Boost re-arms for the next game.
    tracker.NoteManualBoost(true);
    EXPECT(tracker.Update(false, 90.0) == AutoBoostDecision::NoChange);
    tracker.NoteRestored();
    EXPECT(tracker.Update(true, 100.0) == AutoBoostDecision::NoChange);
    EXPECT(tracker.Update(true, 104.0) == AutoBoostDecision::Activate);
}

void TestStartupProtectionAndFormatting() {
    using namespace perf_boost_policy;

    EXPECT(IsHardProtectedStartupName(L"HoverDock"));
    EXPECT(IsHardProtectedStartupName(L"SecurityHealthSystray.exe"));
    EXPECT(IsHardProtectedStartupName(L"steam.exe"));
    EXPECT(IsHardProtectedStartupName(L"lghub_agent.exe"));
    EXPECT(!IsHardProtectedStartupName(L"Spotify.exe"));

    EXPECT(FormatMemoryShort(512ULL * kMiB) == L"512 MB");
    EXPECT(FormatMemoryShort(1536ULL * kMiB) == L"1.5 GB");
    EXPECT(FormatMemoryShort(10ULL * kGiB) == L"10 GB");
    EXPECT(FormatTileStatus(false, false, false, false, 0, 0) == L"Tap to boost");
    EXPECT(FormatTileStatus(true, false, false, true, 5, 0) == L"Game Boost");
    EXPECT(FormatTileStatus(true, false, false, false, 8, 0) == L"8 isolated");
    EXPECT(FormatTileStatus(true, false, false, false, 8, 420ULL * kMiB) == L"Freed 420 MB");
}

}  // namespace

int main() {
    TestActiveShieldAndProcessTree();
    TestSessionClassification();
    TestMemoryPressureAndRanking();
    TestSafeLocalCleanup();
    TestAutoBoostAndQuiesce();
    TestStartupProtectionAndFormatting();
    if (g_failures == 0) {
        std::printf("PerfBoostPolicyTests: all passed\n");
        return 0;
    }
    std::fprintf(stderr, "PerfBoostPolicyTests: %d failure(s)\n", g_failures);
    return 1;
}
