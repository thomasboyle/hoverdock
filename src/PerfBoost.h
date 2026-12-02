#pragma once

#include <Windows.h>

#include <cstdint>
#include <string>
#include <vector>

// PerfBoost provides two complementary layers:
//
// 1. Reversible Boost Mode (default, instant, offline, zero active-app impact):
//    - Active-App Shield protects foreground + last non-dock foreground app,
//      their full non-shell parent/child process tree (e.g. game -> launcher),
//      all processes with active WASAPI audio sessions, visible unminimized
//      windows on any monitor, critical OS components, and gaming/peripheral/
//      capture infrastructure (anti-cheat, launchers, RTSS, OBS, G HUB, etc.).
//    - Non-destructive throttling on idle/occluded/windowless background work:
//      EcoQoS (E-core scheduling on hybrid CPUs), BELOW_NORMAL priority,
//      MEMORY_PRIORITY_LOW, and IoPriorityVeryLow. Every process's original
//      state + creation timestamp is saved so PID reuse can never corrupt
//      restoration.
//    - Detected active game receives ABOVE_NORMAL priority, EcoQoS cleared,
//      and normal memory priority (skipping kernel anti-cheat ACCESS_DENIED
//      gracefully).
//    - Pressure-gated working-set trim (only when free RAM < 35% or < 6 GiB)
//      and optional elevated Standby List purge via Dock.exe --cpu-sensor.
//    - Reversible Power Plan + Windows 11 Best Performance overlay on AC,
//      reversible Windows Game Mode enable, and optional Fan Control link.
//    - Full restoration on Boost toggle-off, auto-boost exit, or dock exit.
//
// 2. Optional Safe Cleanup ("Close Idle Apps" & Startup Optimizer):
//    - Decoupled from Boost Mode so activating Boost never closes user apps
//      or permanently edits Windows Startup registry keys.
//    - Fixed candidate ranking (CPU% + Private Bytes), system-wide
//      exesWithVisibleWindows protection, WASAPI audio protection, resolved
//      Startup folder .lnk targets, and reversible StartupApproved restore.

struct BoostProcess {
    DWORD pid = 0;
    std::wstring name;
    std::wstring exePath;
    std::wstring windowTitle;
    bool hasWindow = false;
    bool hasVisibleWindow = false;
    bool isMinimized = false;
    bool isOccluded = false;
    bool hasActiveAudio = false;
    bool inProtectedTree = false;
    uint64_t memoryBytes = 0;  // Private commit bytes (no shared-DLL inflation)
    double cpuPercent = 0.0;
    uint64_t ageSeconds = 0;
};

// One app a boost throttled or closed (merged case-insensitively by name).
struct BoostReportItem {
    std::wstring name;
    uint64_t bytes = 0;
    int count = 1;
};

struct BoostCloseResult {
    int closed = 0;
    uint64_t freedBytes = 0;
    std::vector<BoostReportItem> items;
};

// Options for starting or refreshing a self-managing Boost session.
struct BoostSessionOptions {
    DWORD protectedForegroundPid = 0;
    DWORD detectedGamePid = 0;
    // PIDs focused within the last 60 s: shielded along with their process trees.
    std::vector<DWORD> recentForegroundPids;
    bool boostPowerPlan = true;
    bool boostFans = true;
    bool autoActivated = false;
};

// Live snapshot of the reversible Boost Mode session for the Quick Settings UI.
struct BoostSessionSnapshot {
    bool active = false;
    bool autoActivated = false;
    ULONGLONG startedTick = 0;
    uint64_t activationMs = 0;
    size_t throttledCount = 0;
    size_t shieldedCount = 0;
    size_t trimmedCount = 0;
    uint64_t reclaimedBytes = 0;
    bool gameBoosted = false;
    std::wstring boostedGameName;
    bool powerPlanBoosted = false;
    std::wstring activePowerLabel;
    bool fansBoosted = false;
    bool gameModeEnabled = false;
    bool standbyPurged = false;
    bool dockQuiesced = false;
    std::vector<BoostReportItem> throttledApps;
    std::wstring summaryNote;
};

// What the most recent explicit "Close Idle Apps" cleanup did.
struct BoostRunReport {
    std::wstring outcome;
    // How targets were chosen ("TypeSafe AI" / "Safe local shield").
    std::wstring method;
    // Why the run fell back or stopped early; empty when nothing went wrong.
    std::wstring note;
    uint64_t durationMs = 0;
    size_t startupChecked = 0;
    size_t processesChecked = 0;
    std::vector<BoostReportItem> closed;
    std::vector<std::wstring> startupDisabled;
    uint64_t freedBytes = 0;
};

// Add name/bytes to items, merging case-insensitively with an existing row.
void MergeBoostReportItem(std::vector<BoostReportItem>& items, const std::wstring& name, uint64_t bytes,
    int count = 1);

// One Windows startup entry (Run key or Startup folder).
struct BoostStartupEntry {
    std::wstring valueName;
    std::wstring exePath;
    std::wstring exeName;
    bool enabled = true;
    bool hasRunningProcess = false;
    bool hasWindow = false;
    uint64_t memoryBytes = 0;
    double cpuPercent = 0.0;
    uint64_t ageSeconds = 0;
    // Opaque registry coordinates for DisableStartupTargets / RestoreStartupTargets.
    HKEY approvedRoot = HKEY_CURRENT_USER;
    std::wstring approvedPath;
    REGSAM wowAccess = 0;
};

struct BoostStartupResult {
    int disabled = 0;
    int ended = 0;
    uint64_t freedBytes = 0;
    bool skippedNoClassifier = false;
    std::vector<std::wstring> disabledNames;
    std::vector<BoostReportItem> endedItems;
};

class PerfBoost {
public:
    // ---- Self-Managing Boost (one-tap, instant auto-restore, works anytime) -
    // Run an instant non-destructive boost pass (idempotent if already active).
    // Works at any time (desktop or gaming), shields active/recent/audio/busy/
    // essential apps, isolates idle background clutter with EcoQoS + low mem/IO,
    // and saves every original setting for automatic restoration.
    [[nodiscard]] static BoostSessionSnapshot ActivateSession(const BoostSessionOptions& options);

    // Lightweight periodic refresh while Boost has active items:
    // - Un-throttles any process that became foreground, visible, audio, or busy.
    // - Boosts a newly detected game process.
    // - Isolates newly spawned idle background processes.
    [[nodiscard]] static BoostSessionSnapshot RefreshSession(const BoostSessionOptions& options);

    // Instant per-app auto-restore: called whenever the user switches focus to
    // a window. MayNeedFocusRestore is an O(1) gate so unrelated window
    // switches spawn zero threads and zero snapshots. RestoreProcessAndTree
    // returns true only when at least one process was actually restored.
    [[nodiscard]] static bool HasThrottledProcesses() noexcept;
    [[nodiscard]] static bool MayNeedFocusRestore(DWORD pid) noexcept;
    [[nodiscard]] static bool RestoreProcessAndTree(DWORD pid, BoostSessionSnapshot& outSnap);

    // Auto-revert temporary Power Plan, Power Overlay, Game Mode, and Fan boost
    // once a game/heavy session or pre-launch hold expires. Leaves truly idle
    // EcoQoS-isolated apps cleanly managed (still auto-restored on focus).
    [[nodiscard]] static BoostSessionSnapshot RevertPowerAndFans();

    // Restore every throttled/boosted process, power plan/overlay, Game Mode,
    // and fan mode back to its pre-Boost state. Called on shutdown and by the
    // optional "Restore All" action.
    static void DeactivateSession() noexcept;

    [[nodiscard]] static bool IsSessionActive() noexcept;
    [[nodiscard]] static BoostSessionSnapshot CurrentSessionSnapshot();

    // ---- Optional Safe Cleanup (explicit user action) ----------------------
    // Snapshot of closable-in-principle processes: non-critical, non-gaming-
    // infra, same user session, Active-App Shielded, ranked by composite
    // CPU + private-memory impact.
    [[nodiscard]] static std::vector<BoostProcess> EnumerateClosableCandidates(
        DWORD protectedForegroundPid = 0, DWORD detectedGamePid = 0);

    // Strict offline selector replacing the legacy top-10 windowed heuristic.
    // Never closes visible unminimized windows, audio apps, busy processes,
    // or gaming infrastructure.
    [[nodiscard]] static std::vector<BoostProcess> SelectSafeCleanupTargets(
        const std::vector<BoostProcess>& candidates);

    // Graceful close first (WM_CLOSE to top-level windows). Windowless
    // processes are terminated only when allowTerminateWindowless is true
    // (TypeSafe AI path with high-confidence safe judgments) and no live
    // process of the same executable owns a visible window anywhere on screen.
    [[nodiscard]] static BoostCloseResult CloseTargets(
        const std::vector<BoostProcess>& targets, bool allowTerminateWindowless,
        DWORD protectedForegroundPid = 0, DWORD detectedGamePid = 0);

    // Currently enabled startup entries not hard-protected. Resolves .lnk
    // targets and aggregates memory + CPU across all matching PIDs.
    [[nodiscard]] static std::vector<BoostStartupEntry> EnumerateStartupCandidates();

    // Soft heuristic when TypeSafe AI is unavailable: never matches gaming
    // launchers, peripheral drivers, or active system agents.
    [[nodiscard]] static std::vector<BoostStartupEntry> SelectStartupHeuristic(
        const std::vector<BoostStartupEntry>& candidates);

    // Apply StartupApproved disable; ends associated processes ONLY when
    // StartupApproved succeeded and the process is not active/windowed/audio.
    [[nodiscard]] static BoostStartupResult DisableStartupTargets(
        const std::vector<BoostStartupEntry>& targets, DWORD protectedForegroundPid = 0);

    // Re-enable previously disabled startup entries via StartupApproved (0x02).
    static int RestoreStartupTargets(const std::vector<BoostStartupEntry>& targets);

    [[nodiscard]] static bool IsProtectedExecutable(const std::wstring& exePath) noexcept;
    [[nodiscard]] static std::wstring FormatMegabytes(uint64_t bytes);
};
