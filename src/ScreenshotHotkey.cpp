#include "ScreenshotHotkey.h"

namespace {

constexpr int kScreenshotHotkeyId = 2;

std::atomic<ScreenshotHotkey*> g_activeScreenshotHotkey{nullptr};

bool AnyModifierDown() noexcept {
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
}

}  // namespace

ScreenshotHotkey::~ScreenshotHotkey() {
    Stop();
}

bool ScreenshotHotkey::Start(HWND target, UINT message) {
    if (m_thread.joinable()) {
        return m_installed.load();
    }
    m_target = target;
    m_message = message;
    HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ready == nullptr) {
        return false;
    }
    m_thread = std::thread([this, ready] { Run(ready); });
    WaitForSingleObject(ready, 2000);
    CloseHandle(ready);
    if (!m_installed.load()) {
        Stop();
        return false;
    }
    return true;
}

void ScreenshotHotkey::Stop() noexcept {
    if (!m_thread.joinable()) {
        return;
    }
    if (m_threadId != 0) {
        PostThreadMessageW(m_threadId, WM_QUIT, 0, 0);
    }
    m_thread.join();
    m_threadId = 0;
    m_hook = nullptr;
    m_swallowedDown = false;
    m_installed.store(false);
    m_usingHook.store(false);
}

LRESULT CALLBACK ScreenshotHotkey::LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam) {
    if (code == HC_ACTION && lParam != 0) {
        if (auto* self = g_activeScreenshotHotkey.load(std::memory_order_acquire)) {
            const auto* info = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            if (self->HandleLowLevelKey(wParam, *info) != 0) {
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wParam, lParam);
}

LRESULT ScreenshotHotkey::HandleLowLevelKey(WPARAM wParam, const KBDLLHOOKSTRUCT& info) noexcept {
    if (info.vkCode != VK_SNAPSHOT || (info.flags & LLKHF_INJECTED) != 0) {
        return 0;
    }
    if (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN) {
        if (m_swallowedDown) {
            return 1;
        }
        if (AnyModifierDown()) {
            return 0;
        }
        m_swallowedDown = true;
        if (m_target != nullptr) {
            PostMessageW(m_target, m_message, 0, 0);
        }
        return 1;
    }
    if (wParam == WM_KEYUP || wParam == WM_SYSKEYUP) {
        if (m_swallowedDown) {
            m_swallowedDown = false;
            return 1;
        }
    }
    return 0;
}

void ScreenshotHotkey::Run(HANDLE ready) {
    m_threadId = GetCurrentThreadId();
    MSG message{};
    // Ensure a message queue exists before Start() can signal WM_QUIT.
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    bool registered = RegisterHotKey(nullptr, kScreenshotHotkeyId, MOD_NOREPEAT, VK_SNAPSHOT) != FALSE;
    bool usingHook = false;
    if (!registered) {
        // Windows 11 registers VK_SNAPSHOT for Snipping Tool by default; a
        // dedicated-thread WH_KEYBOARD_LL intercepts plain PrtScn before Shell.
        g_activeScreenshotHotkey.store(this, std::memory_order_release);
        m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &ScreenshotHotkey::LowLevelKeyboardProc,
            GetModuleHandleW(nullptr), 0);
        if (m_hook != nullptr) {
            usingHook = true;
        } else {
            g_activeScreenshotHotkey.store(nullptr, std::memory_order_release);
        }
    }

    m_usingHook.store(usingHook);
    m_installed.store(registered || usingHook);
    SetEvent(ready);
    if (!registered && !usingHook) {
        return;
    }

    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (registered && message.message == WM_HOTKEY && message.wParam == kScreenshotHotkeyId) {
            if (m_target != nullptr) {
                PostMessageW(m_target, m_message, 0, 0);
            }
        }
    }

    if (m_hook != nullptr) {
        UnhookWindowsHookEx(m_hook);
        m_hook = nullptr;
        g_activeScreenshotHotkey.store(nullptr, std::memory_order_release);
    }
    if (registered) {
        UnregisterHotKey(nullptr, kScreenshotHotkeyId);
    }
}
