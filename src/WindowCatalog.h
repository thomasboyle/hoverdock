#pragma once

#include "DockConfig.h"

#include <Windows.h>

#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

struct RunningWindow {
    HWND handle = nullptr;
    std::wstring executablePath;
    std::wstring normalizedPath;
    std::wstring appUserModelId;
    std::wstring title;
    std::wstring executableName;
    DWORD processId = 0;
};

class WindowCatalog {
public:
    [[nodiscard]] bool Refresh();
    [[nodiscard]] bool RebuildPinProfiles(const std::vector<PinnedApp>& pins);
    [[nodiscard]] const std::vector<RunningWindow>& RunningWindows() const noexcept;
    [[nodiscard]] bool IsRunning(const PinnedApp& app) const;
    [[nodiscard]] HWND FindWindowFor(const PinnedApp& app) const;
    // Pinned apps whose process is alive with only hidden top-level windows,
    // i.e. "closed" to the system tray. They have no window to activate but
    // are still running, so the dock keeps their running dot lit.
    [[nodiscard]] bool IsRunningInBackground(const PinnedApp& app) const;
    // Every live window matching the pin, topmost first. Fresh z-order walk
    // (not the handle-sorted snapshot) so a just-opened second window is
    // seen immediately. Unpinned running entries (target = exe path, no pin
    // profile) match by executable path. Powers macOS-style activation: the
    // whole app comes forward, not a single window.
    [[nodiscard]] std::vector<HWND> FindWindowsFor(const PinnedApp& app) const;
    [[nodiscard]] bool ActivateOrLaunch(const PinnedApp& app, HWND preferredWindow = nullptr) const;
    // Fast, UI-thread safe: brings all of the app's windows forward
    // macOS-style (relative z-order preserved, frontmost focused) without
    // launching. Returns true when a window was found and activation was
    // attempted — including when the foreground grab itself is denied, so
    // callers never launch a duplicate for a running app.
    [[nodiscard]] bool TryActivate(const PinnedApp& app, HWND preferredWindow = nullptr,
        HWND fallbackWindow = nullptr) const;
    // Thread-safe fire-and-forget launcher. Must NOT touch WindowCatalog instance
    // state so DockApp can call it from a worker thread without stalling the
    // WH_MOUSE_LL hook thread (which shares the UI thread — a stalled UI thread
    // freezes the system cursor until ShellExecute returns, e.g. heavy Electron
    // apps like Grok). Uses SEE_MASK_ASYNCOK so the shell returns immediately.
    [[nodiscard]] static bool LaunchApp(const PinnedApp& app);
    [[nodiscard]] bool Close(const PinnedApp& app, HWND preferredWindow = nullptr) const;
    [[nodiscard]] bool EndTask(const PinnedApp& app, HWND preferredWindow = nullptr) const;
    [[nodiscard]] bool OpenLocation(const PinnedApp& app) const;
    [[nodiscard]] bool AddForegroundApplication(std::vector<PinnedApp>& pins) const;
    [[nodiscard]] bool MatchesPin(const PinnedApp& pin, const RunningWindow& window) const;
    [[nodiscard]] bool MatchesAnyPin(const RunningWindow& window) const;
    // True when a notification/badge published under `aumid` belongs to this
    // dock entry: exact AppsFolder AUMID, same package family (pin target,
    // resolved shortcut / launcher paths) or the running window's own AUMID.
    [[nodiscard]] bool MatchesAppUserModelId(const PinnedApp& app, HWND runningWindow,
        const std::wstring& aumid) const;
    // Fast cached AUMID + executable stem for a foreground window (no disk I/O),
    // used to record toast-seen timestamps while the badge worker is paused.
    static void BadgeIdentifiersForWindow(HWND window, std::wstring& outAumid,
        std::wstring& outExecutableName);
    [[nodiscard]] static bool TargetsMatch(const std::wstring& left, const std::wstring& right);
    [[nodiscard]] static std::wstring ResolveLauncherProcessPath(const PinnedApp& app);
    [[nodiscard]] static std::wstring IconCacheKey(const PinnedApp& app);
    // Last-resort icon sources when every primary candidate failed: the Start
    // Menu shortcut matching the pin name / exe name, plus its target.
    [[nodiscard]] static std::vector<std::wstring> IconFallbackCandidates(const PinnedApp& app);
    [[nodiscard]] static std::vector<std::wstring> IconResolutionCandidates(const PinnedApp& app,
        HWND runningWindow = nullptr);
    [[nodiscard]] static std::wstring DisplayNameForApp(const PinnedApp& app,
        HWND runningWindow = nullptr);
    // Non-blocking lookup for UI hover paths: returns cached name or an
    // instant in-memory fallback (no COM or cold-disk version-resource I/O).
    [[nodiscard]] static std::wstring CachedDisplayNameForApp(const PinnedApp& app,
        HWND runningWindow = nullptr, bool* cacheHitOut = nullptr);

private:
    struct PinMatchProfile {
        std::wstring sourceTarget;
        std::vector<std::wstring> normalizedPaths;
        std::vector<std::wstring> directoryPrefixes;
        std::vector<std::wstring> executableNames;
        std::wstring appsFolderAumid;
        std::wstring packageFamily;
        // System.AppUserModel.ID of a .lnk pin (Electron / Squirrel apps set
        // it), so notifications match even while the app has no window.
        std::wstring shortcutAumid;
    };

    struct HiddenWindowCandidate {
        DWORD processId = 0;
        HWND handle = nullptr;
    };

    static BOOL CALLBACK EnumerateWindows(HWND window, LPARAM data);
    static bool IsApplicationWindow(HWND window);
    static bool IsBackgroundCandidateWindow(HWND window);
    // Resolves the hidden-window candidates gathered by EnumerateWindows into
    // m_backgroundProcesses: one entry per process that matches a pin and has
    // no visible application window. Only pins are considered, so tray-only
    // helpers never add new dock entries.
    void CollectBackgroundProcesses(std::vector<HiddenWindowCandidate>& candidates);
    [[nodiscard]] const RunningWindow* FindBackgroundProcessFor(const PinnedApp& app) const;
    // Chromium-family background preloads (Edge Startup Boost, child
    // --type= processes) keep hidden windows without the app being open.
    static bool IsBackgroundPreloadProcess(HANDLE process);
    // PID-validated executable path + pre-normalized metadata: OpenProcess +
    // QueryFullProcessImageName costs ~30-100us per window, dominating Refresh.
    // Cache by PID validated against process creation time so recycled PIDs
    // never serve stale paths. Storing normalizedPath/executableName alongside
    // path lets CollectBackgroundProcesses match non-matching OS processes with
    // one mutex lock and zero wstring allocations.
    struct ProcessPathEntry {
        std::wstring path;
        std::wstring normalizedPath;
        std::wstring executableName;
        ULONGLONG creationTime = 0;
        bool ignoredBackground = false;
    };
    static std::wstring CachedExecutablePath(DWORD processId);
    // Normalized-path cache: GetLongPathName hits FS metadata (~10-50us) per
    // call, and TargetsMatch normalizes both sides on every comparison
    // (RemapInteraction does dozens per pin change). Pure function of the
    // string; bounded shared cache, same threading as above. Stale only if a
    // pinned target is renamed mid-session (mismatch until restart).
    static std::wstring CachedNormalizedPathStatic(const std::wstring& path);
    // AUMID cache: SHGetPropertyStoreForWindow is COM (~100us+) per window per
    // refresh. A window's AUMID never changes during its lifetime, so cache by
    // HWND validated by live PID (+TID): a recycled handle with a different
    // owner fails validation and is re-queried.
    struct AumidEntry {
        DWORD processId = 0;
        DWORD threadId = 0;
        std::wstring aumid;
    };
    static std::wstring CachedAppUserModelId(HWND window);
    static std::wstring ExecutablePath(HWND window);
    static std::wstring WindowTitle(HWND window);
    static std::wstring NormalizedPath(const std::wstring& path);
    static bool IsShellTarget(const std::wstring& target);

    [[nodiscard]] const PinMatchProfile* ProfileForPin(const PinnedApp& pin) const noexcept;
    [[nodiscard]] bool MatchProcessAgainstProfile(const PinMatchProfile& profile,
        const std::wstring& normalizedPath, const std::wstring& executableName) const noexcept;
    [[nodiscard]] bool MatchWindowAgainstProfile(const PinMatchProfile& profile,
        const RunningWindow& window) const noexcept;
    void EnrichWindows();
    [[nodiscard]] static bool WindowsSnapshotEqual(const std::vector<RunningWindow>& left,
        const std::vector<RunningWindow>& right) noexcept;
    [[nodiscard]] std::wstring CachedNormalizedPath(const std::wstring& path);

    std::vector<RunningWindow> m_windows;
    std::vector<RunningWindow> m_backgroundProcesses;
    std::vector<HiddenWindowCandidate>* m_hiddenCandidates = nullptr;
    std::vector<RunningWindow> m_previousWindowsScratch;
    std::vector<RunningWindow> m_previousBackgroundScratch;
    std::vector<HiddenWindowCandidate> m_hiddenCandidatesScratch;
    std::vector<const PinMatchProfile*> m_unmatchedProfilesScratch;
    std::vector<PinMatchProfile> m_pinProfiles;
    std::vector<PinnedApp> m_cachedPinProfileSources;
    std::vector<std::pair<std::wstring, uint64_t>> m_cachedPinFileStamps;
    bool m_pinMatchingNeedsAumid = false;
    bool m_enrichedAumid = false;
    static std::unordered_map<DWORD, ProcessPathEntry> s_processPathCache;
    static std::mutex s_processPathMutex;
    static std::unordered_map<std::wstring, std::wstring> s_normalizedPathCache;
    static std::mutex s_normalizedPathMutex;
    static std::unordered_map<HWND, AumidEntry> s_aumidCache;
    static std::mutex s_aumidMutex;
    // Display-name cache: DisplayNameForApp reads version resources from disk
    // and COM shell names (~0.5-3ms), and the hover path calls it on EVERY
    // icon change — fast cursor waggles burned a third of a core on it. The
    // name is stable per (target, pin name, running exe), so cache it.
    static std::wstring DisplayNameForAppSlow(const PinnedApp& app, HWND runningWindow);
    static std::unordered_map<std::wstring, std::wstring> s_displayNameCache;
    static std::mutex s_displayNameMutex;
};
