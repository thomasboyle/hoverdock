#pragma once

// Global Print Screen (VK_SNAPSHOT) hotkey for Hoverdock screenshots, replacing
// Windows Snipping Tool. Runs on its own dedicated message-pump thread: tries
// RegisterHotKey first, and falls back to a minimal WH_KEYBOARD_LL hook when
// Windows Shell / Snipping Tool already owns VK_SNAPSHOT (the Windows 11 default).

#include <Windows.h>

#include <atomic>
#include <thread>

class ScreenshotHotkey {
public:
    ScreenshotHotkey() = default;
    ~ScreenshotHotkey();
    ScreenshotHotkey(const ScreenshotHotkey&) = delete;
    ScreenshotHotkey& operator=(const ScreenshotHotkey&) = delete;

    // Posts `message` to `target` whenever plain Print Screen is pressed.
    bool Start(HWND target, UINT message);
    void Stop() noexcept;
    [[nodiscard]] bool Running() const noexcept { return m_thread.joinable(); }
    [[nodiscard]] bool UsingHookFallback() const noexcept { return m_usingHook.load(); }

private:
    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam);
    LRESULT HandleLowLevelKey(WPARAM wParam, const KBDLLHOOKSTRUCT& info) noexcept;
    void Run(HANDLE ready);

    std::thread m_thread;
    DWORD m_threadId = 0;
    HWND m_target = nullptr;
    UINT m_message = 0;
    HHOOK m_hook = nullptr;
    bool m_swallowedDown = false;
    std::atomic<bool> m_installed{false};
    std::atomic<bool> m_usingHook{false};
};
