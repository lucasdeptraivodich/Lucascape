#include "ui/tray_icon.h"
#include "resource.h"

#include <shellapi.h>

#include <cwchar>

namespace velodesk {
namespace {

constexpr UINT kTrayUid = 1;

enum TrayMenuId : UINT {
    IDM_OPEN_GUI = 4001,
    IDM_TOGGLE_PAUSE = 4002,
    IDM_TOGGLE_MUTE = 4003,
    IDM_EXIT_APP = 4004
};

}  // namespace

TrayIcon::~TrayIcon() {
    Destroy();
}

void TrayIcon::EnsureIconLoaded() {
    if (trayIconHandle_ || !hInstance_) {
        return;
    }
    trayIconHandle_ = static_cast<HICON>(::LoadImageW(
        hInstance_,
        MAKEINTRESOURCEW(IDI_APP_ICON),
        IMAGE_ICON,
        ::GetSystemMetrics(SM_CXSMICON),
        ::GetSystemMetrics(SM_CYSMICON),
        LR_DEFAULTCOLOR));
    if (!trayIconHandle_) {
        trayIconHandle_ = ::LoadIconW(hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON));
    }
}

bool TrayIcon::Create(HWND ownerHwnd, HINSTANCE hInstance, TrayCallbacks callbacks) {
    Destroy();
    ownerHwnd_ = ownerHwnd;
    hInstance_ = hInstance;
    callbacks_ = std::move(callbacks);
    return EnsureCreated(/*forceReadd=*/true);
}

bool TrayIcon::EnsureCreated(bool forceReadd) {
    if (!ownerHwnd_ || !hInstance_) {
        return false;
    }

    HWND shellTray = ::FindWindowW(L"Shell_TrayWnd", nullptr);
    if (shellTray && shellTray != lastShellTrayHwnd_) {
        forceReadd = true;
    }

    if (created_ && !forceReadd) {
        return true;
    }

    EnsureIconLoaded();

    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = ownerHwnd_;
    nid.uID = kTrayUid;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = kCallbackMessage;
    nid.hIcon = trayIconHandle_ ? trayIconHandle_ : ::LoadIconW(nullptr, IDI_APPLICATION);
    ::wcscpy_s(nid.szTip, L"VeloDesk - H\u00ecnh n\u1ec1n \u0111\u1ed9ng");

    if (created_) {
        if (::Shell_NotifyIconW(NIM_MODIFY, &nid) != FALSE) {
            if (shellTray) {
                lastShellTrayHwnd_ = shellTray;
            }
            return true;
        }
        created_ = false;
    }

    created_ = (::Shell_NotifyIconW(NIM_ADD, &nid) != FALSE);
    if (created_ && shellTray) {
        lastShellTrayHwnd_ = shellTray;
    }
    return created_;
}

void TrayIcon::Destroy() {
    if (created_) {
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = ownerHwnd_;
        nid.uID = kTrayUid;
        ::Shell_NotifyIconW(NIM_DELETE, &nid);
        created_ = false;
    }
    if (trayIconHandle_) {
        ::DestroyIcon(trayIconHandle_);
        trayIconHandle_ = nullptr;
    }
    ownerHwnd_ = nullptr;
    hInstance_ = nullptr;
    lastShellTrayHwnd_ = nullptr;
}

void TrayIcon::UpdateTooltip(const wchar_t* text) {
    if (!created_ || !text) {
        return;
    }
    NOTIFYICONDATAW nid{};
    nid.cbSize = sizeof(nid);
    nid.hWnd = ownerHwnd_;
    nid.uID = kTrayUid;
    nid.uFlags = NIF_TIP;
    ::wcsncpy_s(nid.szTip, text, _TRUNCATE);
    ::Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void TrayIcon::HandleMessage(WPARAM /*wParam*/, LPARAM lParam) {
    const UINT msg = static_cast<UINT>(LOWORD(lParam));
    if (msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK) {
        if (callbacks_.onOpenGui) {
            callbacks_.onOpenGui();
        }
    } else if (msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU) {
        ShowContextMenu();
    }
}

void TrayIcon::ShowContextMenu() {
    POINT pt{};
    ::GetCursorPos(&pt);

    const bool paused = callbacks_.queryPaused ? callbacks_.queryPaused() : false;
    const bool muted = callbacks_.queryMuted ? callbacks_.queryMuted() : true;

    HMENU menu = ::CreatePopupMenu();
    if (!menu) return;

    ::AppendMenuW(menu, MF_STRING, IDM_OPEN_GUI, L"M\u1edf VeloDesk");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, IDM_TOGGLE_PAUSE, paused ? L"Ti\u1ebfp t\u1ee5c ph\u00e1t" : L"T\u1ea1m d\u1eebng");
    ::AppendMenuW(menu, MF_STRING, IDM_TOGGLE_MUTE, muted ? L"B\u1eadt \u00e2m thanh" : L"T\u1eaft ti\u1ebfng");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, IDM_EXIT_APP, L"Tho\u00e1t VeloDesk");

    ::SetMenuDefaultItem(menu, IDM_OPEN_GUI, FALSE);
    ::SetForegroundWindow(ownerHwnd_);

    const UINT cmd = ::TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
        pt.x,
        pt.y,
        0,
        ownerHwnd_,
        nullptr);
    ::PostMessageW(ownerHwnd_, WM_NULL, 0, 0);
    ::DestroyMenu(menu);

    switch (cmd) {
        case IDM_OPEN_GUI:
            if (callbacks_.onOpenGui) callbacks_.onOpenGui();
            break;
        case IDM_TOGGLE_PAUSE:
            if (callbacks_.onTogglePause) callbacks_.onTogglePause();
            break;
        case IDM_TOGGLE_MUTE:
            if (callbacks_.onToggleMute) callbacks_.onToggleMute();
            break;
        case IDM_EXIT_APP:
            if (callbacks_.onExitApp) callbacks_.onExitApp();
            break;
        default:
            break;
    }
}

}  // namespace velodesk
