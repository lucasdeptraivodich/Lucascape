#pragma once

#include <windows.h>

#include <functional>

namespace velodesk {

struct TrayCallbacks {
    std::function<void()> onOpenGui;
    std::function<void()> onTogglePause;
    std::function<void()> onToggleMute;
    std::function<void()> onExitApp;
    std::function<bool()> queryPaused;
    std::function<bool()> queryMuted;
    std::function<bool()> queryEnglish;
};

/**
 * @brief Lightweight Win32 System Tray icon controller using Shell_NotifyIconW and IDI_APP_ICON.
 */
class TrayIcon final {
public:
    static constexpr UINT kCallbackMessage = WM_APP + 20;

    TrayIcon() = default;
    ~TrayIcon();

    TrayIcon(const TrayIcon&) = delete;
    TrayIcon& operator=(const TrayIcon&) = delete;

    bool Create(HWND ownerHwnd, HINSTANCE hInstance, TrayCallbacks callbacks);
    bool EnsureCreated(bool forceReadd = false);
    void Destroy();
    void HandleMessage(WPARAM wParam, LPARAM lParam);

private:
    void EnsureIconLoaded();
    void ShowContextMenu();

    HWND ownerHwnd_ = nullptr;
    HINSTANCE hInstance_ = nullptr;
    HWND lastShellTrayHwnd_ = nullptr;
    HICON trayIconHandle_ = nullptr;
    TrayCallbacks callbacks_;
    bool created_ = false;
};

}  // namespace velodesk
