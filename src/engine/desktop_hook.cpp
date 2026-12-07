#include "engine/desktop_hook.h"
#include "common/win_helpers.h"

#include <dwmapi.h>
#include <shellapi.h>

#include <algorithm>
#include <cwchar>

namespace velodesk {
namespace {

struct DefViewSearch {
    HWND owner = nullptr;
    HWND defView = nullptr;
};

[[nodiscard]] bool RectEquals(const RECT& a, const RECT& b) noexcept {
    return a.left == b.left && a.top == b.top && a.right == b.right && a.bottom == b.bottom;
}

[[nodiscard]] bool IsWindowClass(HWND hwnd, const wchar_t* clsName) noexcept {
    if (!hwnd) return false;
    wchar_t buf[128]{};
    const int len = ::GetClassNameW(hwnd, buf, ARRAYSIZE(buf));
    return len > 0 && ::_wcsicmp(buf, clsName) == 0;
}

BOOL CALLBACK EnumDefViewProc(HWND hwnd, LPARAM lParam) noexcept {
    auto* search = reinterpret_cast<DefViewSearch*>(lParam);
    HWND def = ::FindWindowExW(hwnd, nullptr, L"SHELLDLL_DefView", nullptr);
    if (def) {
        search->owner = hwnd;
        search->defView = def;
        return FALSE;
    }
    return TRUE;
}

BOOL CALLBACK EnumMonitorsProc(HMONITOR hMon, HDC /*hdc*/, LPRECT /*prc*/, LPARAM lParam) {
    auto* out = reinterpret_cast<std::vector<MonitorDescriptor>*>(lParam);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    if (!::GetMonitorInfoW(hMon, &mi)) {
        return TRUE;
    }

    const LONG w = mi.rcMonitor.right - mi.rcMonitor.left;
    const LONG h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (w <= 0 || h <= 0) {
        return TRUE;
    }

    MonitorDescriptor desc;
    desc.hMonitor = hMon;
    desc.deviceName = mi.szDevice;
    desc.monitorRect = mi.rcMonitor;
    desc.isPrimary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;

    DISPLAY_DEVICEW dd{};
    dd.cb = sizeof(dd);
    if (::EnumDisplayDevicesW(mi.szDevice, 0, &dd, 0) && dd.DeviceID[0] != L'\0') {
        desc.monitorKey = dd.DeviceID;
    } else {
        desc.monitorKey = mi.szDevice;
    }

    out->push_back(std::move(desc));
    return TRUE;
}

[[nodiscard]] HWND FindChildWorkerWBehindDefView(HWND parent, HWND defView) noexcept {
    if (defView) {
        HWND child = defView;
        while ((child = ::FindWindowExW(parent, child, L"WorkerW", nullptr)) != nullptr) {
            if (!::FindWindowExW(child, nullptr, L"SHELLDLL_DefView", nullptr)) {
                return child;
            }
        }
    }

    HWND candidate = nullptr;
    HWND child = nullptr;
    while ((child = ::FindWindowExW(parent, child, L"WorkerW", nullptr)) != nullptr) {
        if (!::FindWindowExW(child, nullptr, L"SHELLDLL_DefView", nullptr)) {
            candidate = child;
        }
    }
    return candidate;
}

[[nodiscard]] HWND FindSiblingWorkerWAfter(HWND defViewOwner) noexcept {
    HWND sibling = defViewOwner;
    while ((sibling = ::FindWindowExW(nullptr, sibling, L"WorkerW", nullptr)) != nullptr) {
        if (!::FindWindowExW(sibling, nullptr, L"SHELLDLL_DefView", nullptr)) {
            return sibling;
        }
    }
    return nullptr;
}

[[nodiscard]] bool ProbeDesktopTarget(
    HWND& outProgman,
    HWND& outDefView,
    HWND& outParent,
    DesktopAttachMode& outMode) noexcept {

    HWND progman = ::FindWindowW(L"Progman", nullptr);
    if (!progman) {
        return false;
    }

    DWORD_PTR msgRes = 0;
    ::SendMessageTimeoutW(progman, 0x052C, 0x0D, 0x1, SMTO_NORMAL, 250, &msgRes);

    DefViewSearch search{};
    search.defView = ::FindWindowExW(progman, nullptr, L"SHELLDLL_DefView", nullptr);
    if (search.defView) {
        search.owner = progman;
    } else {
        ::EnumWindows(EnumDefViewProc, reinterpret_cast<LPARAM>(&search));
    }

    if (!search.defView || !search.owner) {
        return false;
    }

    HWND targetParent = nullptr;
    DesktopAttachMode mode = DesktopAttachMode::None;

    if (search.owner == progman) {
        // Windows 11 24H2+ RaisedDesktop: SHELLDLL_DefView & WorkerW live inside Progman.
        HWND childWorker = FindChildWorkerWBehindDefView(progman, search.defView);
        if (!childWorker) {
            ::SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 250, &msgRes);
            childWorker = FindChildWorkerWBehindDefView(progman, search.defView);
        }
        if (childWorker) {
            targetParent = childWorker;
            mode = DesktopAttachMode::ProgmanChildWorkerW;
        } else {
            targetParent = progman;
            mode = DesktopAttachMode::ProgmanDirectBehindDefView;
        }
    } else {
        // Windows 10 & Windows 11 < 24H2: top-level WorkerW sibling behind DefView owner.
        HWND sibling = FindSiblingWorkerWAfter(search.owner);
        if (!sibling) {
            ::SendMessageTimeoutW(progman, 0x052C, 0, 0, SMTO_NORMAL, 250, &msgRes);
            search = {};
            ::EnumWindows(EnumDefViewProc, reinterpret_cast<LPARAM>(&search));
            if (search.owner && search.owner != progman) {
                sibling = FindSiblingWorkerWAfter(search.owner);
            }
        }
        if (sibling) {
            targetParent = sibling;
            mode = DesktopAttachMode::TopLevelWorkerW;
        } else {
            targetParent = progman;
            mode = DesktopAttachMode::ProgmanDirectBehindDefView;
        }
    }

    outProgman = progman;
    outDefView = search.defView;
    outParent = targetParent;
    outMode = mode;
    return targetParent != nullptr;
}

void ApplyAttachmentAndGeometry(DesktopSurfaceInfo& info) noexcept {
    if (!info.wallpaperHwnd || !::IsWindow(info.wallpaperHwnd) || !info.parentHwnd) {
        return;
    }

    const LONG width = info.screenRect.right - info.screenRect.left;
    const LONG height = info.screenRect.bottom - info.screenRect.top;

    RECT mapped = info.screenRect;
    ::MapWindowPoints(HWND_DESKTOP, info.parentHwnd, reinterpret_cast<LPPOINT>(&mapped), 2);

    LONG_PTR style = ::GetWindowLongPtrW(info.wallpaperHwnd, GWL_STYLE);
    style &= ~static_cast<LONG_PTR>(WS_POPUP);
    style |= static_cast<LONG_PTR>(WS_CHILD | WS_CLIPSIBLINGS);
    ::SetWindowLongPtrW(info.wallpaperHwnd, GWL_STYLE, style);

    LONG_PTR exStyle = ::GetWindowLongPtrW(info.wallpaperHwnd, GWL_EXSTYLE);
    exStyle |= static_cast<LONG_PTR>(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT);

    const bool useLayered =
        (info.mode == DesktopAttachMode::ProgmanChildWorkerW ||
         info.mode == DesktopAttachMode::ProgmanDirectBehindDefView);
    if (useLayered) {
        exStyle |= static_cast<LONG_PTR>(WS_EX_LAYERED);
    }
    ::SetWindowLongPtrW(info.wallpaperHwnd, GWL_EXSTYLE, exStyle);

    if (useLayered) {
        ::SetLayeredWindowAttributes(info.wallpaperHwnd, 0, 255, LWA_ALPHA);
    }

    HWND insertAfter = HWND_TOP;
    if (info.mode == DesktopAttachMode::ProgmanDirectBehindDefView && info.defViewHwnd) {
        insertAfter = info.defViewHwnd;
    }

    ::SetWindowPos(
        info.wallpaperHwnd,
        insertAfter,
        mapped.left,
        mapped.top,
        width,
        height,
        SWP_NOACTIVATE | SWP_FRAMECHANGED | SWP_SHOWWINDOW);

    if (info.mode == DesktopAttachMode::ProgmanChildWorkerW && !::IsWindowVisible(info.parentHwnd)) {
        ::ShowWindow(info.parentHwnd, SW_SHOWNA);
    }

    ::ShowWindow(info.wallpaperHwnd, SW_SHOWNOACTIVATE);
}

[[nodiscard]] bool CreatePopupRenderWindow(
    HINSTANCE hInstance,
    WNDPROC wndProc,
    void* userData,
    const MonitorDescriptor& mon,
    DesktopSurfaceInfo& outInfo,
    std::wstring* outError) {

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wndProc;
    wc.hInstance = hInstance;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kRenderWindowClass;
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        if (outError) *outError = L"RegisterClassExW failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        return false;
    }

    const int width = mon.monitorRect.right - mon.monitorRect.left;
    const int height = mon.monitorRect.bottom - mon.monitorRect.top;

    HWND hwnd = ::CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT,
        kRenderWindowClass,
        L"VeloDesk Render Surface",
        WS_POPUP,
        mon.monitorRect.left,
        mon.monitorRect.top,
        width,
        height,
        nullptr,
        nullptr,
        hInstance,
        userData);

    if (!hwnd) {
        if (outError) *outError = L"CreateWindowExW failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        return false;
    }

    outInfo = DesktopSurfaceInfo{};
    outInfo.monitorKey = mon.monitorKey;
    outInfo.deviceName = mon.deviceName;
    outInfo.wallpaperHwnd = hwnd;
    outInfo.screenRect = mon.monitorRect;
    outInfo.isPrimary = mon.isPrimary;
    return true;
}

}  // namespace

std::vector<MonitorDescriptor> DesktopHook::EnumerateMonitors() {
    std::vector<MonitorDescriptor> monitors;
    ::EnumDisplayMonitors(nullptr, nullptr, EnumMonitorsProc, reinterpret_cast<LPARAM>(&monitors));

    if (monitors.empty()) {
        MonitorDescriptor fallback;
        fallback.monitorKey = L"PRIMARY";
        fallback.deviceName = L"\\\\.\\DISPLAY1";
        fallback.monitorRect = ComputePrimaryMonitorRect();
        fallback.isPrimary = true;
        monitors.push_back(std::move(fallback));
    }

    // Order monitors visually left-to-right (top-to-bottom tie-breaker) to match physical desk layout.
    std::sort(monitors.begin(), monitors.end(), [](const MonitorDescriptor& a, const MonitorDescriptor& b) {
        if (a.monitorRect.left != b.monitorRect.left) {
            return a.monitorRect.left < b.monitorRect.left;
        }
        if (a.monitorRect.top != b.monitorRect.top) {
            return a.monitorRect.top < b.monitorRect.top;
        }
        return a.deviceName < b.deviceName;
    });

    // Deduplicate monitorKey if a virtual driver reports identical DeviceIDs across outputs.
    for (size_t i = 0; i < monitors.size(); ++i) {
        for (size_t j = 0; j < i; ++j) {
            if (monitors[i].monitorKey == monitors[j].monitorKey) {
                monitors[i].monitorKey += L"#" + monitors[i].deviceName;
                break;
            }
        }
        monitors[i].friendlyLabel = L"M\u00e0n " + std::to_wstring(i + 1);
        if (monitors[i].isPrimary) {
            monitors[i].friendlyLabel += L" \u2605";
        }
    }

    return monitors;
}

bool DesktopHook::HasMonitorLayoutChangedFast(const std::vector<MonitorDescriptor>& current) noexcept {
    struct FastMon {
        RECT rc{};
        bool primary = false;
    };
    std::vector<FastMon> live;
    live.reserve(4);

    ::EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
            auto* out = reinterpret_cast<std::vector<FastMon>*>(lParam);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (::GetMonitorInfoW(hMon, &mi) &&
                mi.rcMonitor.right > mi.rcMonitor.left &&
                mi.rcMonitor.bottom > mi.rcMonitor.top) {
                out->push_back(FastMon{mi.rcMonitor, (mi.dwFlags & MONITORINFOF_PRIMARY) != 0});
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&live));

    if (live.size() != current.size()) {
        return true;
    }

    std::sort(live.begin(), live.end(), [](const FastMon& a, const FastMon& b) {
        if (a.rc.left != b.rc.left) return a.rc.left < b.rc.left;
        return a.rc.top < b.rc.top;
    });

    for (size_t i = 0; i < live.size(); ++i) {
        if (!RectEquals(live[i].rc, current[i].monitorRect) || live[i].primary != current[i].isPrimary) {
            return true;
        }
    }
    return false;
}

RECT DesktopHook::ComputePrimaryMonitorRect() noexcept {
    const int w = ::GetSystemMetrics(SM_CXSCREEN);
    const int h = ::GetSystemMetrics(SM_CYSCREEN);
    return RECT{0, 0, w > 0 ? w : 1920, h > 0 ? h : 1080};
}

RECT DesktopHook::ComputeVirtualBounds(const std::vector<MonitorDescriptor>& monitors) noexcept {
    if (monitors.empty()) {
        return ComputePrimaryMonitorRect();
    }
    RECT bounds = monitors[0].monitorRect;
    for (size_t i = 1; i < monitors.size(); ++i) {
        bounds.left = std::min(bounds.left, monitors[i].monitorRect.left);
        bounds.top = std::min(bounds.top, monitors[i].monitorRect.top);
        bounds.right = std::max(bounds.right, monitors[i].monitorRect.right);
        bounds.bottom = std::max(bounds.bottom, monitors[i].monitorRect.bottom);
    }
    return bounds;
}

bool DesktopHook::SyncRenderWindows(
    HINSTANCE hInstance,
    WNDPROC wndProc,
    void* userData,
    const std::vector<MonitorDescriptor>& desiredMonitors,
    std::vector<DesktopSurfaceInfo>& surfaces,
    bool& outChanged,
    std::wstring* outError) {

    outChanged = false;
    std::vector<DesktopSurfaceInfo> nextSurfaces;
    nextSurfaces.reserve(desiredMonitors.size());

    // Reuse existing windows matching monitorKey so D3D11 SwapChains stay intact on unchanged outputs.
    std::vector<bool> consumed(surfaces.size(), false);
    for (const auto& mon : desiredMonitors) {
        size_t matchIdx = surfaces.size();
        for (size_t i = 0; i < surfaces.size(); ++i) {
            if (!consumed[i] && surfaces[i].monitorKey == mon.monitorKey &&
                surfaces[i].wallpaperHwnd && ::IsWindow(surfaces[i].wallpaperHwnd)) {
                matchIdx = i;
                break;
            }
        }

        if (matchIdx < surfaces.size()) {
            consumed[matchIdx] = true;
            DesktopSurfaceInfo existing = std::move(surfaces[matchIdx]);
            existing.deviceName = mon.deviceName;
            existing.isPrimary = mon.isPrimary;
            if (!RectEquals(existing.screenRect, mon.monitorRect)) {
                existing.screenRect = mon.monitorRect;
                outChanged = true;
            }
            nextSurfaces.push_back(std::move(existing));
        } else {
            DesktopSurfaceInfo created;
            if (!CreatePopupRenderWindow(hInstance, wndProc, userData, mon, created, outError)) {
                // Clean up any newly created windows on error while leaving caller clean.
                for (auto& s : nextSurfaces) {
                    if (s.wallpaperHwnd && ::IsWindow(s.wallpaperHwnd)) {
                        ::DestroyWindow(s.wallpaperHwnd);
                    }
                }
                surfaces.clear();
                return false;
            }
            outChanged = true;
            nextSurfaces.push_back(std::move(created));
        }
    }

    for (size_t i = 0; i < surfaces.size(); ++i) {
        if (!consumed[i]) {
            if (surfaces[i].wallpaperHwnd && ::IsWindow(surfaces[i].wallpaperHwnd)) {
                ::DestroyWindow(surfaces[i].wallpaperHwnd);
            }
            outChanged = true;
        }
    }

    surfaces = std::move(nextSurfaces);
    return true;
}

bool DesktopHook::TryAttachAllToDesktop(std::vector<DesktopSurfaceInfo>& surfaces) {
    if (surfaces.empty()) {
        return true;
    }

    HWND progman = nullptr;
    HWND defView = nullptr;
    HWND parent = nullptr;
    DesktopAttachMode mode = DesktopAttachMode::None;
    if (!ProbeDesktopTarget(progman, defView, parent, mode)) {
        return false;
    }

    for (auto& info : surfaces) {
        if (!info.wallpaperHwnd || !::IsWindow(info.wallpaperHwnd)) {
            return false;
        }
        if (::GetParent(info.wallpaperHwnd) != parent) {
            ::SetLastError(0);
            if (::SetParent(info.wallpaperHwnd, parent) == nullptr && ::GetLastError() != 0) {
                return false;
            }
        }
        info.progmanHwnd = progman;
        info.defViewHwnd = defView;
        info.parentHwnd = parent;
        info.mode = mode;
        info.attached = true;
        ApplyAttachmentAndGeometry(info);
    }

    return true;
}

bool DesktopHook::EnsureAllAttachedAndSized(
    const std::vector<MonitorDescriptor>& desiredMonitors,
    std::vector<DesktopSurfaceInfo>& surfaces,
    bool& outGeometryOrSetChanged) {

    outGeometryOrSetChanged = false;
    if (surfaces.empty()) {
        return true;
    }

    bool needReattach = false;
    bool needReposition = false;

    for (auto& info : surfaces) {
        if (!info.wallpaperHwnd || !::IsWindow(info.wallpaperHwnd)) {
            return false;
        }

        const auto monIt = std::find_if(desiredMonitors.begin(), desiredMonitors.end(), [&](const MonitorDescriptor& m) {
            return m.monitorKey == info.monitorKey;
        });
        if (monIt == desiredMonitors.end()) {
            outGeometryOrSetChanged = true;
            return false;
        }

        if (!RectEquals(info.screenRect, monIt->monitorRect)) {
            info.screenRect = monIt->monitorRect;
            outGeometryOrSetChanged = true;
            needReposition = true;
        }

        RECT actualScreenRect{};
        if (::GetWindowRect(info.wallpaperHwnd, &actualScreenRect) &&
            !RectEquals(actualScreenRect, info.screenRect)) {
            needReposition = true;
            if ((actualScreenRect.right - actualScreenRect.left) != (info.screenRect.right - info.screenRect.left) ||
                (actualScreenRect.bottom - actualScreenRect.top) != (info.screenRect.bottom - info.screenRect.top)) {
                outGeometryOrSetChanged = true;
            }
        }

        if (!info.attached || !info.parentHwnd || !::IsWindow(info.parentHwnd) ||
            ::GetParent(info.wallpaperHwnd) != info.parentHwnd) {
            needReattach = true;
        }
    }

    if (needReattach) {
        return TryAttachAllToDesktop(surfaces);
    }
    if (needReposition) {
        for (auto& info : surfaces) {
            ApplyAttachmentAndGeometry(info);
        }
    }
    return true;
}

void DesktopHook::DestroyAllRenderWindows(std::vector<DesktopSurfaceInfo>& surfaces) {
    for (auto& info : surfaces) {
        if (info.wallpaperHwnd && ::IsWindow(info.wallpaperHwnd)) {
            ::DestroyWindow(info.wallpaperHwnd);
        }
    }
    surfaces.clear();
}

namespace {

[[nodiscard]] bool IsNonDesktopTopAppWindow(
    HWND hwnd,
    const std::vector<DesktopSurfaceInfo>& surfaces,
    DWORD selfPid) noexcept {

    if (!hwnd || hwnd == ::GetDesktopWindow() || hwnd == ::GetShellWindow()) {
        return false;
    }
    for (const auto& s : surfaces) {
        if (hwnd == s.wallpaperHwnd) {
            return false;
        }
    }
    DWORD wPid = 0;
    ::GetWindowThreadProcessId(hwnd, &wPid);
    if (wPid == selfPid) {
        return false;
    }
    if (!::IsWindowVisible(hwnd) || ::IsIconic(hwnd)) {
        return false;
    }

    DWORD cloaked = 0;
    if (SUCCEEDED(::DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
        return false;
    }

    if (IsWindowClass(hwnd, L"Progman") ||
        IsWindowClass(hwnd, L"WorkerW") ||
        IsWindowClass(hwnd, L"Shell_TrayWnd") ||
        IsWindowClass(hwnd, L"Shell_SecondaryTrayWnd") ||
        IsWindowClass(hwnd, L"NotifyIconOverflowWindow") ||
        IsWindowClass(hwnd, L"TaskListThumbnailWnd") ||
        IsWindowClass(hwnd, L"Windows.UI.Core.CoreWindow") ||
        IsWindowClass(hwnd, L"ForegroundStaging")) {
        return false;
    }
    return true;
}

}  // namespace

FullscreenEvaluation DesktopHook::EvaluateFullscreen(
    const std::vector<DesktopSurfaceInfo>& surfaces,
    bool includeMaximized) noexcept {

    FullscreenEvaluation eval;
    if (surfaces.empty()) {
        return eval;
    }

    QUERY_USER_NOTIFICATION_STATE quns = QUNS_ACCEPTS_NOTIFICATIONS;
    if (SUCCEEDED(::SHQueryUserNotificationState(&quns))) {
        if (quns == QUNS_RUNNING_D3D_FULL_SCREEN || quns == QUNS_PRESENTATION_MODE) {
            eval.globalExclusiveFullscreen = true;
            eval.anyMonitorFullscreen = true;
            for (const auto& s : surfaces) {
                eval.occludedMonitorKeys.insert(s.monitorKey);
            }
            return eval;
        }
    }

    const DWORD selfPid = ::GetCurrentProcessId();
    HWND fg = ::GetForegroundWindow();
    if (IsNonDesktopTopAppWindow(fg, surfaces, selfPid)) {
        RECT fgRect{};
        if (::GetWindowRect(fg, &fgRect)) {
            for (const auto& s : surfaces) {
                if (fgRect.left <= s.screenRect.left &&
                    fgRect.top <= s.screenRect.top &&
                    fgRect.right >= s.screenRect.right &&
                    fgRect.bottom >= s.screenRect.bottom) {
                    eval.occludedMonitorKeys.insert(s.monitorKey);
                    eval.anyMonitorFullscreen = true;
                }
            }
        }
    }

    if (includeMaximized && eval.occludedMonitorKeys.size() < surfaces.size()) {
        int checkedWindows = 0;
        for (HWND w = ::GetTopWindow(nullptr);
             w != nullptr && checkedWindows < 64 && eval.occludedMonitorKeys.size() < surfaces.size();
             w = ::GetWindow(w, GW_HWNDNEXT)) {
            ++checkedWindows;
            if (!IsNonDesktopTopAppWindow(w, surfaces, selfPid) || !::IsZoomed(w)) {
                continue;
            }
            const LONG_PTR exStyle = ::GetWindowLongPtrW(w, GWL_EXSTYLE);
            if ((exStyle & (WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE)) != 0) {
                continue;
            }
            if ((exStyle & WS_EX_LAYERED) != 0) {
                BYTE alpha = 255;
                DWORD flags = 0;
                if (::GetLayeredWindowAttributes(w, nullptr, &alpha, &flags) &&
                    (flags & LWA_ALPHA) != 0 && alpha < 16) {
                    continue;
                }
            }

            RECT wRect{};
            if (!::GetWindowRect(w, &wRect)) {
                continue;
            }
            HMONITOR hMon = ::MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi{};
            mi.cbSize = sizeof(mi);
            if (!hMon || !::GetMonitorInfoW(hMon, &mi)) {
                continue;
            }
            if (wRect.left <= mi.rcWork.left + 8 &&
                wRect.top <= mi.rcWork.top + 8 &&
                wRect.right >= mi.rcWork.right - 8 &&
                wRect.bottom >= mi.rcWork.bottom - 8) {
                for (const auto& s : surfaces) {
                    if (RectEquals(s.screenRect, mi.rcMonitor)) {
                        eval.occludedMonitorKeys.insert(s.monitorKey);
                        eval.anyMonitorFullscreen = true;
                    }
                }
            }
        }
    }

    return eval;
}

bool DesktopHook::IsOnBatteryPower() noexcept {
    SYSTEM_POWER_STATUS sps{};
    if (!::GetSystemPowerStatus(&sps)) {
        return false;
    }
    return sps.ACLineStatus == 0;
}

}  // namespace velodesk
