#pragma once

#include "common/config_manager.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace velodesk {

struct MonitorUiInfo {
    std::wstring monitorKey;
    std::wstring friendlyLabel;
    std::wstring activeWallpaperId;
    bool isPrimary = false;
    bool enabled = true;
};

struct RuntimeStatus {
    bool hasActiveWallpaper = false;
    bool activeFileMissing = false;
    bool mediaReady = false;
    bool mediaError = false;
    bool userPaused = false;
    bool fullscreenPaused = false;
    bool batteryPaused = false;
    bool sessionLocked = false;
    bool muted = true;
    double volume = 0.50;
    bool fillModeCrop = true;
    bool pauseOnFullscreen = true;
    FullscreenPauseScope fullscreenPauseScope = FullscreenPauseScope::PerMonitor;
    bool pauseOnMaximized = true;
    bool pauseOnBattery = false;
    bool syncLockScreen = true;
    bool serviceInstalled = false;
    MultiMonitorMode multiMonitorMode = MultiMonitorMode::SyncAll;
    PerformanceProfile performanceProfile = PerformanceProfile::Auto;
    PerformanceProfile effectivePerformanceProfile = PerformanceProfile::Balanced;
    size_t selectedMonitorIndex = 0;
    std::vector<MonitorUiInfo> monitors;
};

struct GuiCallbacks {
    std::function<void(const std::vector<std::wstring>& paths)> onAddInputs;
    std::function<void(const std::wstring& wallpaperId)> onSelectWallpaper;
    std::function<void(const std::wstring& wallpaperId)> onDeleteWallpaper;
    std::function<void()> onCyclePerformanceProfile;
    std::function<void(MultiMonitorMode mode)> onSetMultiMonitorMode;
    std::function<void(size_t monitorIndex)> onSelectTargetMonitor;
    std::function<void(size_t monitorIndex)> onToggleTargetMonitorEnabled;
    std::function<void()> onToggleInstantBootService;
    std::function<void()> onTogglePauseFullscreen;
    std::function<void()> onToggleFullscreenScope;
    std::function<void()> onTogglePauseMaximized;
    std::function<void()> onTogglePauseBattery;
    std::function<void()> onToggleSyncLockScreen;
    std::function<void()> onGuiHidden;
    std::function<AppConfig()> queryConfig;
    std::function<RuntimeStatus()> queryStatus;
    std::function<bool(const std::wstring& wallpaperId)> isWallpaperMissing;
};

/**
 * @brief Lazy-loaded hardware-accelerated Direct2D dark-mode GUI.
 *        Supports unified MP4/MOV + Live Photo (.heic/.jpg + .mov) drop/picker,
 *        concentric rounded thumbnails, and 1-click Vietnamese controls.
 */
class GuiWindow final {
public:
    GuiWindow() = default;
    ~GuiWindow();

    GuiWindow(const GuiWindow&) = delete;
    GuiWindow& operator=(const GuiWindow&) = delete;

    void Initialize(HINSTANCE hInstance, GuiCallbacks callbacks);
    void Destroy();
    void Show();
    void Hide();
    void Refresh();
    void SetNotice(const std::wstring& text);
    void ClearNotice();

    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsVisible() const noexcept;

private:
    enum class HitTarget {
        None = 0,
        AddBtn,
        PerformanceProfileBtn,
        ModeSegment,
        MonitorTile,
        MonitorPowerToggleBtn,
        Card,
        CardDelete,
        DropSlot,
        ToggleInstantBoot,
        ToggleFullscreenPause,
        ToggleFullscreenScope,
        TogglePauseMaximized,
        ToggleBatteryPause,
        ToggleSyncLockScreen
    };

    struct CardLayout {
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F thumbRect{};
        D2D1_RECT_F labelRect{};
        D2D1_RECT_F deleteRect{};
        std::wstring id;
        std::wstring name;
        std::wstring resolutionBadge;
        std::wstring activeBadge;
        std::wstring thumbPath;
        bool active = false;
        bool activeOnSelectedMonitor = false;
        bool isLivePhoto = false;
        bool isFileMissing = false;
    };

    struct ThumbEntry {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        Microsoft::WRL::ComPtr<ID2D1BitmapBrush> brush;
    };

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);

    bool EnsureWindowCreated();
    bool EnsureDeviceIndependentResources();
    bool EnsureRenderTarget();
    void ReleaseAllD2dResources();
    const ThumbEntry* GetOrLoadThumbnail(const std::wstring& id, const std::wstring& thumbPath);

    void ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st);
    void UpdateGradientBrushes();
    void DrawDisplayBar(const RuntimeStatus& st);
    void DrawDisplayTileIcon(
        const D2D1_RECT_F& iconRect,
        bool lit,
        bool gradientFill,
        bool primaryStar,
        bool dimmed);
    void Render();
    void DrawToggleSwitch(
        const D2D1_RECT_F& rowRect,
        const wchar_t* title,
        bool checked,
        bool hovered,
        float extraRightReserve = 0.0f);

    HitTarget HitTest(float dipX, float dipY, int* outItemIdx = nullptr) const noexcept;
    void OpenMediaPickerDialog();

    HINSTANCE hInstance_ = nullptr;
    HWND hwnd_ = nullptr;
    HICON iconBig_ = nullptr;
    HICON iconSmall_ = nullptr;
    UINT dpi_ = 96;
    GuiCallbacks callbacks_;

    Microsoft::WRL::ComPtr<ID2D1Factory> d2dFactory_;
    Microsoft::WRL::ComPtr<IDWriteFactory> dwriteFactory_;
    Microsoft::WRL::ComPtr<IWICImagingFactory> wicFactory_;
    Microsoft::WRL::ComPtr<ID2D1HwndRenderTarget> renderTarget_;
    Microsoft::WRL::ComPtr<ID2D1StrokeStyle> dashedStroke_;

    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subtitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> sectionFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> switchFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> smallFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> badgeFormat_;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> bgGradBrush_;
    Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> auroraCyanBrush_;
    Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> auroraVioletBrush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> ctaGradBrush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> ctaHoverGradBrush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> accentGradBrush_;
    std::unordered_map<std::wstring, ThumbEntry> thumbCache_;

    float dipWidth_ = 1040.0f;
    float dipHeight_ = 708.0f;
    float brushCachedW_ = 0.0f;
    float brushCachedH_ = 0.0f;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;

    D2D1_RECT_F addBtnRect_{};
    D2D1_RECT_F perfBtnRect_{};
    D2D1_RECT_F displayBarRect_{};
    D2D1_RECT_F modeSegTrackRect_{};
    D2D1_RECT_F modeSegRects_[4]{};
    std::vector<D2D1_RECT_F> monitorTileRects_;
    D2D1_RECT_F monitorPowerRect_{};
    bool hasMonitorPowerBtn_ = false;
    D2D1_RECT_F galleryAreaRect_{};
    D2D1_RECT_F dropSlotRect_{};
    bool hasDropSlot_ = false;
    D2D1_RECT_F dockRect_{};
    D2D1_RECT_F toggleBootRect_{};
    D2D1_RECT_F toggleFullscreenRect_{};
    D2D1_RECT_F fullscreenScopeRect_{};
    D2D1_RECT_F fullscreenMaximizedRect_{};
    bool hasFullscreenScopeRect_ = false;
    D2D1_RECT_F toggleBatteryRect_{};
    D2D1_RECT_F toggleLockSyncRect_{};
    std::vector<CardLayout> cards_;

    std::wstring noticeText_;
    HitTarget hoverTarget_ = HitTarget::None;
    int hoverItemIdx_ = -1;
    bool trackingMouseLeave_ = false;
};

}  // namespace velodesk
