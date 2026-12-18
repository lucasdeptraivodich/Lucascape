#include "ui/tray_icon.h"
#include "resource.h"

#include <shellapi.h>

#include <cwchar>

namespace velodesk {
namespace {

constexpr UINT kTrayUid = 1;

enum TrayMenuId : UINT {
    IDM_OPEN_GUI = 4001,
    IDM_EXIT_APP = 4002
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
    ::wcscpy_s(nid.szTip, L"KinoWall");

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

    const bool english = callbacks_.queryEnglish ? callbacks_.queryEnglish() : false;

    HMENU menu = ::CreatePopupMenu();
    if (!menu) return;

    ::AppendMenuW(menu, MF_STRING, IDM_OPEN_GUI, english ? L"Open KinoWall" : L"M\u1edf KinoWall");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(menu, MF_STRING, IDM_EXIT_APP, english ? L"Exit KinoWall" : L"Tho\u00e1t KinoWall");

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
        case IDM_EXIT_APP:
            if (callbacks_.onExitApp) callbacks_.onExitApp();
            break;
        default:
            break;
    }
}

}  // namespace velodesk
