#pragma once

// Global Print Screen (VK_SNAPSHOT) hotkey for Hoverdock screenshots, replacing
// Windows Snipping Tool. Runs on its own dedicated message-pump thread:
//  1. Installs WH_KEYBOARD_LL unconditionally so plain VK_SNAPSHOT (including
//     injected and WM_KEYUP-only drivers) is swallowed before Windows Shell /
//     Snipping Tool sees it.
//  2. Temporarily sets HKCU\Control Panel\Keyboard\PrintScreenKeyForSnippingEnabled=0
//     (restored cleanly on Stop()) and registers RegisterHotKey(VK_SNAPSHOT) as
//     an elevated-window fallback (UIPI prevents non-elevated hooks over admin apps).

#include "ScreenshotModel.h"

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
    [[nodiscard]] bool UsingHook() const noexcept { return m_usingHook.load(); }

private:
    static LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wParam, LPARAM lParam);
    LRESULT HandleLowLevelKey(WPARAM wParam, const KBDLLHOOKSTRUCT& info) noexcept;
    void DisableWindowsSnippingForPrtScn() noexcept;
    void RestoreWindowsSnippingForPrtScn() noexcept;
    void Run(HANDLE ready);

    std::thread m_thread;
    DWORD m_threadId = 0;
    HWND m_target = nullptr;
    UINT m_message = 0;
    HHOOK m_hook = nullptr;
    screenshot::PrintScreenKeyFilter m_filter;
    bool m_changedSnippingReg = false;
    bool m_hadOrigSnippingReg = false;
    DWORD m_origSnippingRegValue = 0;
    std::atomic<bool> m_installed{false};
    std::atomic<bool> m_usingHook{false};
};
