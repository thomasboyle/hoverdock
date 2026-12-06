#pragma once

// Dedicated low-latency thread owning Hoverdock's WH_MOUSE_LL mouse hook and
// Escape WH_KEYBOARD_LL dismiss hook. Isolating these hooks off the UI thread
// guarantees that cold-boot D3D12, COM, Explorer IPC, or disk stalls on the UI
// thread can never stall Windows's Raw Input Thread or freeze the system cursor.

#include <Windows.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>

struct MouseHookSnapshot {
    static constexpr size_t kMaxMonitors = 16;
    static constexpr size_t kMaxWheelRects = 12;
    static constexpr size_t kMaxIconHitRects = 64;

    HWND targetWindow = nullptr;
    HWND inputWindow = nullptr;
    UINT pointerMessage = 0;
    UINT overflowDismissMessage = 0;
    UINT overflowWheelMessage = 0;
    UINT searchHotkeySyncMessage = 0;
    long bottomHotZonePx = 8;

    // 0=Hidden, 1=Showing, 2=Visible, 3=Hiding
    uint8_t visibility = 0;
    bool shellFlyoutHold = false;
    bool isDragActive = false;
    bool holdPopupOpen = false;
    bool hasDockHoverOrGlint = false;
    bool searchHotkeyTrackMonitor = false;

    bool contextMenuOpen = false;
    bool overflowOpen = false;
    bool settingsOpen = false;
    bool bluetoothPairing = false;
    bool fansPageScrollable = false;

    RECT pillScreenBounds{};
    RECT hostBounds{};
    RECT contextMenuRect{};
    RECT overflowRect{};
    RECT settingsRect{};

    // Advisory borderless-fullscreen cache from UI thread; UI still validates
    // on kPointerMessage so a stale hint never suppresses legitimate reveals.
    HWND fgBorderlessHwnd = nullptr;
    HMONITOR fgBorderlessMonitor = nullptr;
    bool fgBorderlessSuppress = false;

    std::array<std::pair<HMONITOR, RECT>, kMaxMonitors> monitors{};
    size_t monitorCount = 0;

    std::array<RECT, kMaxWheelRects> wheelRects{};
    size_t wheelRectCount = 0;

    std::array<RECT, kMaxIconHitRects> iconHitRects{};
    size_t iconHitCount = 0;
};

class MouseHookService {
public:
    MouseHookService() noexcept;
    ~MouseHookService();

    MouseHookService(const MouseHookService&) = delete;
    MouseHookService& operator=(const MouseHookService&) = delete;

    // Starts the dedicated hook thread and installs WH_MOUSE_LL. Call
    // UpdateSnapshot() first so the initial snapshot is populated before the
    // first mouse callback arrives.
    bool Start(HINSTANCE instance);
    void Stop() noexcept;

    // Publishes an updated UI state snapshot. No-op if unchanged. Never blocks
    // the hook callback (callback uses TryAcquireSRWLockShared).
    void UpdateSnapshot(const MouseHookSnapshot& next) noexcept;

    void SetMouseEnabled(bool enabled) noexcept;
    void ReinstallMouse() noexcept;
    void SetEscapeDismissEnabled(bool enabled) noexcept;

    [[nodiscard]] bool IsMouseInstalled() const noexcept {
        return m_mouseInstalled.load(std::memory_order_acquire);
    }
    [[nodiscard]] uint64_t EventCount() const noexcept {
        return m_eventCount.load(std::memory_order_relaxed);
    }

private:
    static LRESULT CALLBACK LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam);
    static LRESULT CALLBACK LowLevelEscapeProc(int code, WPARAM wParam, LPARAM lParam);

    void Run(HINSTANCE instance, HANDLE ready);
    void InstallMouseOnThread(HINSTANCE instance) noexcept;
    void UninstallMouseOnThread() noexcept;
    void InstallEscapeOnThread(HINSTANCE instance) noexcept;
    void UninstallEscapeOnThread() noexcept;

    LRESULT HandleMouseEvent(WPARAM wParam, const MSLLHOOKSTRUCT& mouse) noexcept;
    LRESULT HandleEscapeEvent(WPARAM wParam, const KBDLLHOOKSTRUCT& key) noexcept;

    std::thread m_thread;
    std::atomic<DWORD> m_threadId{0};
    HHOOK m_mouseHook = nullptr;
    HHOOK m_escapeHook = nullptr;

    SRWLOCK m_lock = SRWLOCK_INIT;
    MouseHookSnapshot m_snapshot{};
    MouseHookSnapshot m_publishedCache{};
    bool m_hasPublished = false;

    // Hook-thread-only tracking state (zero contention).
    POINT m_lastPostedCursor{};
    uint32_t m_lastHookEpoch = 0;
    HMONITOR m_lastMonitor = nullptr;
    RECT m_lastMonitorRect{};

    std::atomic<bool> m_mouseInstalled{false};
    std::atomic<bool> m_mouseDesired{false};
    std::atomic<bool> m_escapeDesired{false};
    std::atomic<uint64_t> m_eventCount{0};
    std::atomic<uint32_t> m_epoch{1};
};
