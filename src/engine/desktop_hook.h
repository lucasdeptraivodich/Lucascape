#pragma once

#include <windows.h>

#include <string>
#include <unordered_set>
#include <vector>

namespace velodesk {

enum class DesktopAttachMode {
    None = 0,
    TopLevelWorkerW,
    ProgmanChildWorkerW,
    ProgmanDirectBehindDefView
};

struct MonitorDescriptor {
    std::wstring monitorKey;
    std::wstring deviceName;
    std::wstring friendlyLabel;
    HMONITOR hMonitor = nullptr;
    RECT monitorRect{};
    bool isPrimary = false;
};

struct DesktopSurfaceInfo {
    std::wstring monitorKey;
    std::wstring deviceName;
    HWND wallpaperHwnd = nullptr;
    HWND parentHwnd = nullptr;
    HWND progmanHwnd = nullptr;
    HWND defViewHwnd = nullptr;
    DesktopAttachMode mode = DesktopAttachMode::None;
    RECT screenRect{};
    bool isPrimary = false;
    bool attached = false;
};

struct FullscreenEvaluation {
    bool globalExclusiveFullscreen = false;
    bool anyMonitorFullscreen = false;
    std::unordered_set<std::wstring> occludedMonitorKeys;
};

/**
 * @brief Manages per-monitor render-surface creation (for 0ms GPU pre-warming before explorer.exe finishes),
 *        5ms Progman/WorkerW discovery & attachment (Win10 & Win11 24H2+), mixed-DPI monitor geometry,
 *        hot-plug synchronization, and per-monitor fullscreen detection.
 */
class DesktopHook final {
public:
    DesktopHook() = default;
    ~DesktopHook() = default;

    DesktopHook(const DesktopHook&) = delete;
    DesktopHook& operator=(const DesktopHook&) = delete;

    [[nodiscard]] static std::vector<MonitorDescriptor> EnumerateMonitors();
    [[nodiscard]] static bool HasMonitorLayoutChangedFast(const std::vector<MonitorDescriptor>& current) noexcept;
    [[nodiscard]] static RECT ComputePrimaryMonitorRect() noexcept;
    [[nodiscard]] static RECT ComputeVirtualBounds(const std::vector<MonitorDescriptor>& monitors) noexcept;

    [[nodiscard]] bool SyncRenderWindows(
        HINSTANCE hInstance,
        WNDPROC wndProc,
        void* userData,
        const std::vector<MonitorDescriptor>& desiredMonitors,
        std::vector<DesktopSurfaceInfo>& surfaces,
        bool& outChanged,
        std::wstring* outError = nullptr);

    [[nodiscard]] bool TryAttachAllToDesktop(std::vector<DesktopSurfaceInfo>& surfaces);
    [[nodiscard]] bool EnsureAllAttachedAndSized(
        const std::vector<MonitorDescriptor>& desiredMonitors,
        std::vector<DesktopSurfaceInfo>& surfaces,
        bool& outGeometryOrSetChanged);

    void DestroyAllRenderWindows(std::vector<DesktopSurfaceInfo>& surfaces);

    [[nodiscard]] static FullscreenEvaluation EvaluateFullscreen(
        const std::vector<DesktopSurfaceInfo>& surfaces,
        bool includeMaximized = false) noexcept;
    [[nodiscard]] static bool IsOnBatteryPower() noexcept;
};

}  // namespace velodesk
