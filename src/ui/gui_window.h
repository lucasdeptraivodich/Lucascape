#pragma once

#include "common/config_manager.h"
#include "ui/ui_tokens.h"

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
    std::function<void(const std::wstring& wallpaperId)> onToggleFavorite;
    std::function<void(int monitorIndex)> onSelectTargetMonitor;
    std::function<void()> onToggleUserPaused;
    std::function<void()> onToggleMuted;
    std::function<void()> onToggleFillModeCrop;
    std::function<void(AppLanguage language)> onSetLanguage;
    std::function<void()> onToggleDynamicAccent;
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
 * @brief Lazy-loaded hardware-accelerated Direct2D Dark-First Neutral GUI.
 *        3-pane studio layout (220px Sidebar, Center Workspace, 300px Preview Inspector),
 *        bilingual VI/EN support, Windows 11 Mica backdrop, and dynamic accent hooks.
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
    enum class SidebarTab {
        AllWallpapers = 0,
        LiveVideo,
        Favorites,
        MonitorSetup,
        Settings
    };

    enum class FilterPill {
        All = 0,
        StaticOnly,
        LiveOnly,
        FourK,
        Ultrawide
    };

    enum class HitTarget {
        None = 0,
        NavItem,
        LangVi,
        LangEn,
        SearchBox,
        SearchClear,
        AddBtn,
        FilterChip,
        Card,
        CardFavorite,
        DropSlot,
        MonTargetAll,
        MonTargetCard,
        SettingAccentMono,
        SettingAccentDynamic,
        ToggleInstantBoot,
        ToggleFullscreenPause,
        ToggleFullscreenScope,
        TogglePauseMaximized,
        ToggleBatteryPause,
        ToggleSyncLockScreen,
        InspectorPlayPause,
        InspectorMute,
        InspectorFitCrop,
        InspectorTargetChip,
        InspectorFavorite,
        InspectorDelete,
        InspectorApply,
        NoticeBanner
    };

    enum class CardMediaKind {
        Video = 0,
        LivePhoto,
        StaticImage
    };

    struct CardLayout {
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F thumbRect{};
        D2D1_RECT_F titleRect{};
        D2D1_RECT_F favRect{};
        std::wstring id;
        std::wstring title;
        std::wstring cornerBadge;
        std::wstring statusBadge;
        std::wstring thumbPath;
        float cornerBadgeW = 0.0f;
        float statusBadgeW = 0.0f;
        uint32_t dominantRgb = 0;
        bool selected = false;
        bool activeDesktop = false;
        bool favorite = false;
        bool isFileMissing = false;
        CardMediaKind mediaKind = CardMediaKind::Video;
    };

    struct MonitorCardLayout {
        D2D1_RECT_F cardRect{};
        D2D1_RECT_F thumbRect{};
        int monitorIndex = 0;
        std::wstring title;
        std::wstring boundName;
        std::wstring boundThumbPath;
        std::wstring boundWallpaperId;
        bool isPrimary = false;
        bool targetSelected = false;
    };

    struct ThumbEntry {
        Microsoft::WRL::ComPtr<ID2D1Bitmap> bitmap;
        Microsoft::WRL::ComPtr<ID2D1BitmapBrush> brush;
        uint32_t dominantRgb = ui_tokens::kAccentDynamicFallbackRgb;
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
    [[nodiscard]] bool ItemMatchesCurrentFilters(const WallpaperItem& item, const CardLayout* precomputed) const;

    void ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st);
    void UpdateBackdropBrushes(uint32_t ambientRgb);
    void Render();
    void DrawSidebar(const RuntimeStatus& st, const AppConfig& cfg, const ui_tokens::UiStrings& str);
    void DrawToolbar(const ui_tokens::UiStrings& str, size_t visibleCount);
    void DrawGallery(const ui_tokens::UiStrings& str);
    void DrawMonitorSetup(const RuntimeStatus& st, const ui_tokens::UiStrings& str);
    void DrawSettings(const RuntimeStatus& st, const AppConfig& cfg, const ui_tokens::UiStrings& str);
    void DrawInspector(const AppConfig& cfg, const RuntimeStatus& st, const ui_tokens::UiStrings& str);
    void DrawNavIcon(int tabIndex, const D2D1_RECT_F& iconRect, uint32_t rgb, float alpha);
    void DrawHeartIcon(const D2D1_RECT_F& rect, bool filled, uint32_t rgb, float alpha);
    void DrawThumbnailFilled(const D2D1_RECT_F& rect, float radius, const ThumbEntry* thumb, bool drawScrim);
    void DrawSwitchRow(const D2D1_RECT_F& rowRect, std::wstring_view title, bool checked, bool hovered);

    HitTarget HitTest(float dipX, float dipY, int* outIdx = nullptr) const noexcept;
    void ShowCardAssignMenu(const std::wstring& cardId, POINT screenPt);
    void OpenMediaPickerDialog();
    void ApplySelectedOrTarget();
    void PasteSearchFromClipboard();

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
    Microsoft::WRL::ComPtr<ID2D1RadialGradientBrush> ambientBleedBrush_;
    Microsoft::WRL::ComPtr<ID2D1LinearGradientBrush> thumbScrimBrush_;
    std::unordered_map<std::wstring, ThumbEntry> thumbCache_;

    float dipWidth_ = 1180.0f;
    float dipHeight_ = 720.0f;
    float brushCachedW_ = 0.0f;
    float brushCachedH_ = 0.0f;
    uint32_t cachedAmbientRgb_ = 0;
    float scrollY_ = 0.0f;
    float maxScrollY_ = 0.0f;
    uint64_t lastUiSignature_ = 0;

    SidebarTab activeTab_ = SidebarTab::AllWallpapers;
    FilterPill activeFilter_ = FilterPill::All;
    std::wstring searchQuery_;
    bool searchFocused_ = false;
    std::wstring selectedId_;
    ui_tokens::ThemeTokens theme_;

    // Region rects
    D2D1_RECT_F sidebarRect_{};
    D2D1_RECT_F navRects_[5]{};
    D2D1_RECT_F langViRect_{};
    D2D1_RECT_F langEnRect_{};

    D2D1_RECT_F centerRect_{};
    D2D1_RECT_F searchBoxRect_{};
    D2D1_RECT_F searchClearRect_{};
    D2D1_RECT_F addBtnRect_{};
    D2D1_RECT_F filterChipRects_[5]{};
    D2D1_RECT_F contentAreaRect_{};
    D2D1_RECT_F dropSlotRect_{};
    D2D1_RECT_F emptyDropRect_{};
    bool hasDropSlot_ = false;
    std::vector<CardLayout> cards_;

    // Monitor Setup tab rects
    D2D1_RECT_F monAllBtnRect_{};
    std::vector<MonitorCardLayout> monitorCards_;

    // Settings tab rects
    D2D1_RECT_F settingsLangViRect_{};
    D2D1_RECT_F settingsLangEnRect_{};
    D2D1_RECT_F settingsAccentMonoRect_{};
    D2D1_RECT_F settingsAccentDynamicRect_{};
    D2D1_RECT_F toggleBootRect_{};
    D2D1_RECT_F toggleFullscreenRect_{};
    D2D1_RECT_F fullscreenScopeRect_{};
    D2D1_RECT_F fullscreenMaximizedRect_{};
    bool hasFullscreenSubRects_ = false;
    D2D1_RECT_F toggleBatteryRect_{};
    D2D1_RECT_F toggleLockSyncRect_{};

    // Right Preview Inspector (300px)
    D2D1_RECT_F inspectorRect_{};
    D2D1_RECT_F inspPreviewRect_{};
    D2D1_RECT_F inspPlayPauseRect_{};
    D2D1_RECT_F inspMuteRect_{};
    D2D1_RECT_F inspFitCropRect_{};
    std::vector<D2D1_RECT_F> inspTargetRects_;
    D2D1_RECT_F inspFavRect_{};
    D2D1_RECT_F inspDeleteRect_{};
    D2D1_RECT_F inspApplyRect_{};

    D2D1_RECT_F noticeRect_{};
    std::wstring noticeText_;

    HitTarget hoverTarget_ = HitTarget::None;
    int hoverItemIdx_ = -1;
    bool trackingMouseLeave_ = false;
};

}  // namespace velodesk
