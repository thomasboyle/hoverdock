#include "MouseHook.h"
#include "ActiveDockPolicy.h"

#include <limits>
#include <span>

namespace {

constexpr UINT kMsgSetMouseEnabled = WM_APP + 1;
constexpr UINT kMsgReinstallMouse = WM_APP + 2;
constexpr UINT kMsgSetEscapeEnabled = WM_APP + 3;

std::atomic<MouseHookService*> g_activeMouseHook{nullptr};

bool RectEqual(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

bool SnapshotsEqual(const MouseHookSnapshot& a, const MouseHookSnapshot& b) noexcept {
    if (a.targetWindow != b.targetWindow || a.inputWindow != b.inputWindow ||
        a.pointerMessage != b.pointerMessage ||
        a.overflowDismissMessage != b.overflowDismissMessage ||
        a.overflowWheelMessage != b.overflowWheelMessage ||
        a.searchHotkeySyncMessage != b.searchHotkeySyncMessage ||
        a.bottomHotZonePx != b.bottomHotZonePx ||
        a.visibility != b.visibility ||
        a.shellFlyoutHold != b.shellFlyoutHold ||
        a.isDragActive != b.isDragActive ||
        a.holdPopupOpen != b.holdPopupOpen ||
        a.hasDockHoverOrGlint != b.hasDockHoverOrGlint ||
        a.searchHotkeyTrackMonitor != b.searchHotkeyTrackMonitor ||
        a.contextMenuOpen != b.contextMenuOpen ||
        a.overflowOpen != b.overflowOpen ||
        a.settingsOpen != b.settingsOpen ||
        a.bluetoothPairing != b.bluetoothPairing ||
        a.fansPageScrollable != b.fansPageScrollable ||
        a.fgBorderlessHwnd != b.fgBorderlessHwnd ||
        a.fgBorderlessMonitor != b.fgBorderlessMonitor ||
        a.fgBorderlessSuppress != b.fgBorderlessSuppress ||
        a.monitorCount != b.monitorCount ||
        a.wheelRectCount != b.wheelRectCount ||
        a.iconHitCount != b.iconHitCount ||
        !RectEqual(a.pillScreenBounds, b.pillScreenBounds) ||
        !RectEqual(a.hostBounds, b.hostBounds) ||
        !RectEqual(a.contextMenuRect, b.contextMenuRect) ||
        !RectEqual(a.overflowRect, b.overflowRect) ||
        !RectEqual(a.settingsRect, b.settingsRect)) {
        return false;
    }
    for (size_t i = 0; i < a.monitorCount; ++i) {
        if (a.monitors[i].first != b.monitors[i].first ||
            !RectEqual(a.monitors[i].second, b.monitors[i].second)) {
            return false;
        }
    }
    for (size_t i = 0; i < a.wheelRectCount; ++i) {
        if (!RectEqual(a.wheelRects[i], b.wheelRects[i])) {
            return false;
        }
    }
    for (size_t i = 0; i < a.iconHitCount; ++i) {
        if (!RectEqual(a.iconHitRects[i], b.iconHitRects[i])) {
            return false;
        }
    }
    return true;
}

}  // namespace

MouseHookService::MouseHookService() noexcept {
    InitializeSRWLock(&m_lock);
    m_lastPostedCursor = {std::numeric_limits<LONG>::min(), std::numeric_limits<LONG>::min()};
}

MouseHookService::~MouseHookService() {
    Stop();
}

bool MouseHookService::Start(HINSTANCE instance) {
    if (m_thread.joinable()) {
        SetMouseEnabled(true);
        return m_mouseInstalled.load(std::memory_order_acquire);
    }
    m_mouseDesired.store(true, std::memory_order_release);
    m_escapeDesired.store(false, std::memory_order_release);
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ready == nullptr) {
        return false;
    }
    m_thread = std::thread([this, instance, ready] { Run(instance, ready); });
    WaitForSingleObject(ready, 2000);
    CloseHandle(ready);
    return m_mouseInstalled.load(std::memory_order_acquire);
}

void MouseHookService::Stop() noexcept {
    if (!m_thread.joinable()) {
        return;
    }
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (tid != 0) {
        PostThreadMessageW(tid, WM_QUIT, 0, 0);
    }
    m_thread.join();
    m_threadId.store(0, std::memory_order_release);
    m_mouseHook = nullptr;
    m_escapeHook = nullptr;
    m_mouseInstalled.store(false, std::memory_order_release);
    m_mouseDesired.store(false, std::memory_order_release);
    m_escapeDesired.store(false, std::memory_order_release);
}

void MouseHookService::UpdateSnapshot(const MouseHookSnapshot& next) noexcept {
    if (m_hasPublished && SnapshotsEqual(m_publishedCache, next)) {
        return;
    }
    AcquireSRWLockExclusive(&m_lock);
    m_snapshot = next;
    ReleaseSRWLockExclusive(&m_lock);
    m_publishedCache = next;
    m_hasPublished = true;
}

void MouseHookService::SetMouseEnabled(bool enabled) noexcept {
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (!m_thread.joinable() || tid == 0) {
        return;
    }
    const bool previous = m_mouseDesired.exchange(enabled, std::memory_order_acq_rel);
    if (previous == enabled &&
        (!enabled || m_mouseInstalled.load(std::memory_order_acquire))) {
        return;
    }
    PostThreadMessageW(tid, kMsgSetMouseEnabled, enabled ? 1 : 0, 0);
}

void MouseHookService::ReinstallMouse() noexcept {
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (!m_thread.joinable() || tid == 0) {
        return;
    }
    m_mouseDesired.store(true, std::memory_order_release);
    PostThreadMessageW(tid, kMsgReinstallMouse, 0, 0);
}

void MouseHookService::SetEscapeDismissEnabled(bool enabled) noexcept {
    const DWORD tid = m_threadId.load(std::memory_order_acquire);
    if (!m_thread.joinable() || tid == 0) {
        return;
    }
    if (m_escapeDesired.exchange(enabled, std::memory_order_acq_rel) == enabled) {
        return;
    }
    PostThreadMessageW(tid, kMsgSetEscapeEnabled, enabled ? 1 : 0, 0);
}

void MouseHookService::InstallMouseOnThread(HINSTANCE instance) noexcept {
    if (m_mouseHook != nullptr || instance == nullptr) {
        return;
    }
    m_epoch.fetch_add(1, std::memory_order_relaxed);
    m_mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &MouseHookService::LowLevelMouseProc, instance, 0);
    m_mouseInstalled.store(m_mouseHook != nullptr, std::memory_order_release);
}

void MouseHookService::UninstallMouseOnThread() noexcept {
    if (m_mouseHook != nullptr) {
        UnhookWindowsHookEx(m_mouseHook);
        m_mouseHook = nullptr;
    }
    m_mouseInstalled.store(false, std::memory_order_release);
}

void MouseHookService::InstallEscapeOnThread(HINSTANCE instance) noexcept {
    if (m_escapeHook != nullptr || instance == nullptr) {
        return;
    }
    m_escapeHook = SetWindowsHookExW(WH_KEYBOARD_LL, &MouseHookService::LowLevelEscapeProc,
        instance, 0);
}

void MouseHookService::UninstallEscapeOnThread() noexcept {
    if (m_escapeHook != nullptr) {
        UnhookWindowsHookEx(m_escapeHook);
        m_escapeHook = nullptr;
    }
}

void MouseHookService::Run(HINSTANCE instance, HANDLE ready) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    m_threadId.store(GetCurrentThreadId(), std::memory_order_release);
    m_lastPostedCursor = {std::numeric_limits<LONG>::min(), std::numeric_limits<LONG>::min()};
    m_lastHookEpoch = 0;
    m_lastMonitor = nullptr;
    m_lastMonitorRect = {};

    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    g_activeMouseHook.store(this, std::memory_order_release);
    if (m_mouseDesired.load(std::memory_order_acquire)) {
        InstallMouseOnThread(instance);
    }
    SetEvent(ready);

    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (message.message == kMsgSetMouseEnabled) {
            if (message.wParam != 0) {
                InstallMouseOnThread(instance);
            } else {
                UninstallMouseOnThread();
            }
        } else if (message.message == kMsgReinstallMouse) {
            UninstallMouseOnThread();
            if (m_mouseDesired.load(std::memory_order_acquire)) {
                InstallMouseOnThread(instance);
            }
        } else if (message.message == kMsgSetEscapeEnabled) {
            if (message.wParam != 0) {
                InstallEscapeOnThread(instance);
            } else {
                UninstallEscapeOnThread();
            }
        }
    }

    UninstallEscapeOnThread();
    UninstallMouseOnThread();
    MouseHookService* expected = this;
    static_cast<void>(g_activeMouseHook.compare_exchange_strong(
        expected, nullptr, std::memory_order_acq_rel));
}

LRESULT CALLBACK MouseHookService::LowLevelMouseProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam != 0) {
        if (auto* self = g_activeMouseHook.load(std::memory_order_acquire)) {
            const auto* mouse = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if (self->HandleMouseEvent(wParam, *mouse) != 0) {
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT CALLBACK MouseHookService::LowLevelEscapeProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam != 0 &&
        (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
        const auto* key = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (key != nullptr && key->vkCode == VK_ESCAPE) {
            if (auto* self = g_activeMouseHook.load(std::memory_order_acquire)) {
                if (self->HandleEscapeEvent(wParam, *key) != 0) {
                    return 1;
                }
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT MouseHookService::HandleEscapeEvent(WPARAM, const KBDLLHOOKSTRUCT&) noexcept {
    HWND target = nullptr;
    UINT dismissMsg = 0;
    bool shouldDismiss = false;
    if (TryAcquireSRWLockShared(&m_lock) == FALSE) {
        return 0;
    }
    target = m_snapshot.targetWindow;
    dismissMsg = m_snapshot.overflowDismissMessage;
    shouldDismiss = target != nullptr && dismissMsg != 0 &&
        (m_snapshot.contextMenuOpen || m_snapshot.settingsOpen || m_snapshot.overflowOpen);
    ReleaseSRWLockShared(&m_lock);
    if (shouldDismiss) {
        PostMessageW(target, dismissMsg, 0, 0);
        return 1;
    }
    return 0;
}

LRESULT MouseHookService::HandleMouseEvent(WPARAM wParam, const MSLLHOOKSTRUCT& mouse) noexcept {
    m_eventCount.fetch_add(1, std::memory_order_relaxed);
    if (TryAcquireSRWLockShared(&m_lock) == FALSE) {
        return 0;
    }

    const POINT pt = mouse.pt;
    HWND postTarget = nullptr;
    UINT postMsg = 0;
    WPARAM postWParam = 0;
    LPARAM postLParam = 0;
    HWND hotkeyTarget = nullptr;
    UINT hotkeyMsg = 0;
    LRESULT swallow = 0;

    const MouseHookSnapshot& snap = m_snapshot;
    if (snap.targetWindow != nullptr) {
        const std::span<const std::pair<HMONITOR, RECT>> monSpan(
            snap.monitors.data(), snap.monitorCount);

        if (wParam == WM_MOUSEMOVE) {
            if (snap.searchHotkeyTrackMonitor &&
                active_dock_policy::DidCursorCrossMonitor(
                    pt, monSpan, m_lastMonitor, m_lastMonitorRect)) {
                hotkeyTarget = snap.targetWindow;
                hotkeyMsg = snap.searchHotkeySyncMessage;
            }
            if (!snap.isDragActive && !snap.shellFlyoutHold) {
                bool shouldPost = false;
                const bool hiddenOrHiding = snap.visibility == 0U || snap.visibility == 3U;
                if (hiddenOrHiding) {
                    const bool inHotZone = active_dock_policy::IsPointInMonitorBottomHotZone(
                        pt, monSpan, snap.hostBounds, snap.bottomHotZonePx);
                    if (inHotZone) {
                        bool borderlessSuppressed = false;
                        if (snap.fgBorderlessSuppress && snap.fgBorderlessHwnd != nullptr &&
                            GetForegroundWindow() == snap.fgBorderlessHwnd) {
                            if (snap.fgBorderlessMonitor == nullptr) {
                                borderlessSuppressed = true;
                            } else {
                                const size_t monIdx =
                                    active_dock_policy::FindNearestMonitorIndex(pt, monSpan);
                                if (monIdx != static_cast<size_t>(-1) && monIdx < monSpan.size() &&
                                    monSpan[monIdx].first == snap.fgBorderlessMonitor) {
                                    borderlessSuppressed = true;
                                }
                            }
                        }
                        shouldPost = active_dock_policy::ShouldPostHookPointer(
                            true, inHotZone, borderlessSuppressed, false, false, false);
                    }
                } else if (snap.visibility == 1U || snap.visibility == 2U) {
                    const bool overPill = active_dock_policy::PointInRect(pt, snap.pillScreenBounds);
                    shouldPost = active_dock_policy::ShouldPostHookPointer(
                        false, false, false, overPill, snap.holdPopupOpen,
                        snap.hasDockHoverOrGlint);
                }
                if (shouldPost) {
                    const uint32_t epoch = m_epoch.load(std::memory_order_relaxed);
                    if (epoch != m_lastHookEpoch ||
                        pt.x != m_lastPostedCursor.x || pt.y != m_lastPostedCursor.y) {
                        m_lastHookEpoch = epoch;
                        m_lastPostedCursor = pt;
                        postTarget = snap.targetWindow;
                        postMsg = snap.pointerMessage;
                        postWParam = static_cast<WPARAM>(static_cast<INT_PTR>(pt.x));
                        postLParam = static_cast<LPARAM>(pt.y);
                    }
                }
            }
        } else if ((wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN ||
                       wParam == WM_MBUTTONDOWN) &&
            snap.contextMenuOpen &&
            !active_dock_policy::PointInRect(pt, snap.contextMenuRect)) {
            postTarget = snap.targetWindow;
            postMsg = snap.overflowDismissMessage;
            postWParam = 0;
            postLParam = 0;
        } else if (wParam == WM_LBUTTONDOWN && snap.overflowOpen && !snap.bluetoothPairing &&
            !active_dock_policy::PointInRect(pt, snap.overflowRect) &&
            !(snap.settingsOpen && active_dock_policy::PointInRect(pt, snap.settingsRect)) &&
            !(snap.contextMenuOpen && active_dock_policy::PointInRect(pt, snap.contextMenuRect))) {
            bool onDockIcon = false;
            for (size_t i = 0; i < snap.iconHitCount; ++i) {
                if (active_dock_policy::PointInRect(pt, snap.iconHitRects[i])) {
                    onDockIcon = true;
                    break;
                }
            }
            if (!onDockIcon) {
                postTarget = snap.targetWindow;
                postMsg = snap.overflowDismissMessage;
                postWParam = 1;
                postLParam = 0;
            }
        } else if (wParam == WM_MOUSEWHEEL && snap.overflowOpen &&
            active_dock_policy::PointInRect(pt, snap.overflowRect)) {
            if (snap.fansPageScrollable) {
                postTarget = snap.targetWindow;
                postMsg = snap.overflowWheelMessage;
                postWParam = static_cast<WPARAM>(
                    static_cast<INT_PTR>(GET_WHEEL_DELTA_WPARAM(mouse.mouseData)));
                postLParam = 0;
                swallow = 1;
            } else {
                for (size_t i = 0; i < snap.wheelRectCount; ++i) {
                    if (active_dock_policy::PointInRect(pt, snap.wheelRects[i])) {
                        postTarget = snap.targetWindow;
                        postMsg = snap.overflowWheelMessage;
                        postWParam = static_cast<WPARAM>(
                            static_cast<INT_PTR>(GET_WHEEL_DELTA_WPARAM(mouse.mouseData)));
                        postLParam = 0;
                        swallow = 1;
                        break;
                    }
                }
            }
        } else if (wParam == WM_LBUTTONUP && snap.isDragActive && snap.inputWindow != nullptr) {
            postTarget = snap.inputWindow;
            postMsg = WM_LBUTTONUP;
            postWParam = 0;
            postLParam = MAKELPARAM(pt.x, pt.y);
        }
    }

    ReleaseSRWLockShared(&m_lock);

    if (hotkeyTarget != nullptr && hotkeyMsg != 0) {
        PostMessageW(hotkeyTarget, hotkeyMsg, 0, 0);
    }
    if (postTarget != nullptr && postMsg != 0) {
        PostMessageW(postTarget, postMsg, postWParam, postLParam);
    }
    return swallow;
}
