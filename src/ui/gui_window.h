#pragma once

#include "common/config_manager.h"

#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace velodesk {

struct MonitorUiInfo {
    std::wstring monitorKey;
    std::wstring friendlyLabel;
    std::wstring activeWallpaperId;
    bool isPrimary = false;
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
    bool pauseOnFullscreen = true;
    FullscreenPauseScope fullscreenPauseScope = FullscreenPauseScope::PerMonitor;
    bool pauseOnMaximized = true;
    bool pauseOnBattery = false;
    bool syncLockScreen = true;
    bool serviceInstalled = false;
    int targetMonitorIndex = -1;
    std::vector<MonitorUiInfo> monitors;
};

struct GuiCallbacks {
    std::function<void(const std::vector<std::wstring>& paths)> onAddInputs;
    std::function<void(const std::wstring& wallpaperId, int targetMonitorIndex)> onAssignWallpaper;
    std::function<void(const std::wstring& wallpaperId)> onDeleteWallpaper;
    std::function<void(int monitorIndex)> onSelectTargetMonitor;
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
        AllMonitorsTile,
        MonitorTile,
        Card,
        CardDelete,
        DropSlot,
        NoticeBanner,
        ToggleInstantBoot,
        ToggleFullscreenPause,
        ToggleFullscreenScope,
        TogglePauseMaximized,
        ToggleBatteryPause,
        ToggleSyncLockScreen
    };

    enum class CardMediaKind {
        Video = 0,
        LivePhoto,
        StaticImage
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
        std::wstring mediaBadge;
        std::wstring thumbPath;
        float activeBadgeW = 0.0f;
        float mediaBadgeW = 0.0f;
        bool active = false;
        bool activeOnSelectedMonitor = false;
        CardMediaKind mediaKind = CardMediaKind::Video;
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
    void PruneThumbCache(const AppConfig& cfg);
    void MeasureTextSize(
        IDWriteTextFormat* fmt,
        std::wstring_view text,
        float maxW,
        float maxH,
        float& outW,
        float& outH) const;
    [[nodiscard]] uint64_t ComputeUiSignature(const AppConfig& cfg, const RuntimeStatus& st) const noexcept;

    void ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st);
    void UpdateGradientBrushes();
    void DrawDisplayBar(const RuntimeStatus& st);
    void DrawDisplayTileIcon(
        const D2D1_RECT_F& iconRect,
        bool lit,
        bool gradientFill,
        bool primaryStar);
    void Render();
    void DrawSwitchPill(const D2D1_RECT_F& pillRect, bool checked);
    void DrawToggleSwitch(
        const D2D1_RECT_F& rowRect,
        const wchar_t* title,
        bool checked,
        bool hovered);

    HitTarget HitTest(float dipX, float dipY, int* outItemIdx = nullptr) const noexcept;
    void ShowCardAssignMenu(int cardIdx, POINT screenPt);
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
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> thumbScrimBrush_;
    std::unordered_map<std::wstring, ThumbEntry> thumbCache_;

    float dipWidth_ = 1040.0f;
    float dipHeight_ = 690.0f;
    float brushCachedW_ = 0.0f;
    float brushCachedH_ = 0.0f;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    uint64_t lastUiSignature_ = 0;

    D2D1_RECT_F statusPillRect_{};
    D2D1_RECT_F addBtnRect_{};
    D2D1_RECT_F displayBarRect_{};
    D2D1_RECT_F allMonitorsTileRect_{};
    std::vector<D2D1_RECT_F> monitorTileRects_;
    D2D1_RECT_F galleryAreaRect_{};
    D2D1_RECT_F dropSlotRect_{};
    D2D1_RECT_F emptyDropRect_{};
    bool hasDropSlot_ = false;
    D2D1_RECT_F noticeRect_{};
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
