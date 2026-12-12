#include "ScreenshotHotkey.h"

namespace {

constexpr int kScreenshotHotkeyId = 2;
constexpr wchar_t kKeyboardRegPath[] = L"Control Panel\\Keyboard";
constexpr wchar_t kSnippingRegValue[] = L"PrintScreenKeyForSnippingEnabled";

std::atomic<ScreenshotHotkey*> g_activeScreenshotHotkey{nullptr};

bool AnyModifierDown() noexcept {
    return (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_MENU) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_LWIN) & 0x8000) != 0 ||
        (GetAsyncKeyState(VK_RWIN) & 0x8000) != 0;
}

void BroadcastKeyboardSettingChange() noexcept {
    SendNotifyMessageW(HWND_BROADCAST, WM_SETTINGCHANGE, 0,
        reinterpret_cast<LPARAM>(kKeyboardRegPath));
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
    m_filter.Reset();
    m_installed.store(false);
    m_usingHook.store(false);
}

void ScreenshotHotkey::DisableWindowsSnippingForPrtScn() noexcept {
    m_changedSnippingReg = false;
    m_hadOrigSnippingReg = false;
    m_origSnippingRegValue = 0;

    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kKeyboardRegPath, 0, nullptr, 0,
            KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    DWORD type = 0;
    DWORD value = 0;
    DWORD size = sizeof(value);
    const LONG query = RegQueryValueExW(key, kSnippingRegValue, nullptr, &type,
        reinterpret_cast<BYTE*>(&value), &size);
    if (query == ERROR_SUCCESS && type == REG_DWORD) {
        m_hadOrigSnippingReg = true;
        m_origSnippingRegValue = value;
        if (value == 0) {
            RegCloseKey(key);
            return;
        }
    }
    const DWORD zero = 0;
    if (RegSetValueExW(key, kSnippingRegValue, 0, REG_DWORD,
            reinterpret_cast<const BYTE*>(&zero), sizeof(zero)) == ERROR_SUCCESS) {
        m_changedSnippingReg = true;
        BroadcastKeyboardSettingChange();
    }
    RegCloseKey(key);
}

void ScreenshotHotkey::RestoreWindowsSnippingForPrtScn() noexcept {
    if (!m_changedSnippingReg) {
        return;
    }
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kKeyboardRegPath, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS) {
        if (m_hadOrigSnippingReg) {
            RegSetValueExW(key, kSnippingRegValue, 0, REG_DWORD,
                reinterpret_cast<const BYTE*>(&m_origSnippingRegValue),
                sizeof(m_origSnippingRegValue));
        } else {
            RegDeleteValueW(key, kSnippingRegValue);
        }
        RegCloseKey(key);
        BroadcastKeyboardSettingChange();
    }
    m_changedSnippingReg = false;
    m_hadOrigSnippingReg = false;
    m_origSnippingRegValue = 0;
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
    if (info.vkCode != VK_SNAPSHOT) {
        return 0;
    }
    const bool isDown = wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN;
    const bool isUp = wParam == WM_KEYUP || wParam == WM_SYSKEYUP;
    if (!isDown && !isUp) {
        return 0;
    }
    const auto decision = m_filter.OnKeyEvent(
        isDown, AnyModifierDown(), static_cast<uint64_t>(GetTickCount64()));
    if (decision.trigger && m_target != nullptr) {
        PostMessageW(m_target, m_message, 0, 0);
    }
    return decision.swallow ? 1 : 0;
}

void ScreenshotHotkey::Run(HANDLE ready) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    m_threadId = GetCurrentThreadId();
    m_filter.Reset();
    MSG message{};
    // Ensure a message queue exists before Start() can signal WM_QUIT.
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);

    // Always install WH_KEYBOARD_LL as the primary interceptor: on Windows 11,
    // RegisterHotKey(VK_SNAPSHOT) can succeed while Explorer still launches
    // Snipping Tool unless VK_SNAPSHOT is swallowed at the low-level hook.
    g_activeScreenshotHotkey.store(this, std::memory_order_release);
    m_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &ScreenshotHotkey::LowLevelKeyboardProc,
        GetModuleHandleW(nullptr), 0);
    const bool usingHook = m_hook != nullptr;
    if (!usingHook) {
        g_activeScreenshotHotkey.store(nullptr, std::memory_order_release);
    }

    // Also register RegisterHotKey as an elevated-window fallback (non-elevated
    // WH_KEYBOARD_LL does not receive keys while an admin window has focus).
    const bool registered = RegisterHotKey(nullptr, kScreenshotHotkeyId, MOD_NOREPEAT, VK_SNAPSHOT) != FALSE;

    m_usingHook.store(usingHook);
    m_installed.store(usingHook || registered);
    SetEvent(ready);
    if (!usingHook && !registered) {
        return;
    }

    // Disable Windows 11's built-in Print Screen -> Snipping Tool binding after
    // signalling ready so the UI thread never blocks on registry + broadcast
    // WM_SETTINGCHANGE during boot (restored cleanly in Stop()).
    DisableWindowsSnippingForPrtScn();

    while (GetMessageW(&message, nullptr, 0, 0) > 0) {
        if (registered && message.message == WM_HOTKEY && message.wParam == kScreenshotHotkeyId) {
            if (m_filter.OnHotkeyMessage(static_cast<uint64_t>(GetTickCount64())) &&
                m_target != nullptr) {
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
    RestoreWindowsSnippingForPrtScn();
}
