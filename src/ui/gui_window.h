#pragma once

#include "common/config_manager.h"
#include "service/service_main.h"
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
    bool fullscreenPaused = false;
    bool batteryPaused = false;
    bool sessionLocked = false;
    bool pauseOnFullscreen = true;
    FullscreenPauseScope fullscreenPauseScope = FullscreenPauseScope::PerMonitor;
    bool pauseOnMaximized = true;
    bool pauseOnBattery = false;
    bool syncLockScreen = true;
    bool serviceInstalled = false;
    ServiceRegistrationState serviceState = ServiceRegistrationState::NotInstalled;
    int targetMonitorIndex = -1;
    std::vector<MonitorUiInfo> monitors;
};

struct GuiCallbacks {
    std::function<void(const std::vector<std::wstring>& paths)> onAddInputs;
    std::function<void(const std::wstring& wallpaperId, int targetMonitorIndex)> onAssignWallpaper;
    std::function<void(const std::wstring& wallpaperId)> onDeleteWallpaper;
    std::function<void(int monitorIndex)> onSelectTargetMonitor;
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
 *        Context-aware studio layout (216px Sidebar with Now-Playing controls,
 *        spacious Center Workspace, 276px Detail Panel on Gallery views),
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
    void InvalidateThumbnail(const std::wstring& id);
    void SetNotice(const std::wstring& text);
    void ClearNotice();

    [[nodiscard]] HWND hwnd() const noexcept { return hwnd_; }
    [[nodiscard]] bool IsVisible() const noexcept;

private:
    enum class SidebarTab {
        Library = 0,
        MonitorSetup,
        Settings
    };

    enum class FilterPill {
        All = 0,
        LiveOnly,
        StaticOnly
    };

    enum class HitTarget {
        None = 0,
        NavItem,
        NowPlayingCard,
        LangVi,
        LangEn,
        SearchBox,
        SearchClear,
        AddBtn,
        FilterChip,
        Card,
        DropSlot,
        MonModeSync,
        MonModePer,
        MonTargetCard,
        SettingAccentMono,
        SettingAccentDynamic,
        SettingFitCrop,
        SettingFitFit,
        ToggleInstantBoot,
        ToggleFullscreenPause,
        FullscreenScopeActive,
        FullscreenScopeAll,
        FullscreenMaxOnly,
        FullscreenMaxInclude,
        ToggleBatteryPause,
        ToggleSyncLockScreen,
        InspectorTargetChip,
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
        D2D1_RECT_F metaRect{};
        std::wstring id;
        std::wstring title;
        std::wstring subMeta;
        std::wstring statusBadge;
        std::wstring thumbPath;
        float statusBadgeW = 0.0f;
        uint32_t dominantRgb = 0;
        bool selected = false;
        bool activeDesktop = false;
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
    void DrawMonitorSetup(const AppConfig& cfg, const RuntimeStatus& st, const ui_tokens::UiStrings& str);
    void DrawSettings(const RuntimeStatus& st, const AppConfig& cfg, const ui_tokens::UiStrings& str);
    void DrawInspector(const AppConfig& cfg, const RuntimeStatus& st, const ui_tokens::UiStrings& str);
    void DrawNavIcon(int tabIndex, const D2D1_RECT_F& iconRect, uint32_t rgb, float alpha);
    void DrawThumbnailFilled(const D2D1_RECT_F& rect, float radius, const ThumbEntry* thumb, bool drawScrim);
    void DrawSwitchRow(
        const D2D1_RECT_F& rowRect,
        std::wstring_view title,
        std::wstring_view desc,
        bool checked,
        bool hovered,
        bool highlightWarning = false);
    void DrawSegmentPairRow(
        const D2D1_RECT_F& rowRect,
        std::wstring_view title,
        std::wstring_view desc,
        const D2D1_RECT_F& leftRect,
        std::wstring_view leftLabel,
        const D2D1_RECT_F& rightRect,
        std::wstring_view rightLabel,
        bool leftSelected,
        HitTarget leftTarget,
        HitTarget rightTarget);

    HitTarget HitTest(float dipX, float dipY, int* outIdx = nullptr) const noexcept;
    void ShowCardContextMenu(const std::wstring& cardId, POINT screenPt);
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

    Microsoft::WRL::ComPtr<IDWriteTextFormat> pageTitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> titleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> subtitleFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> sectionFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> bodyFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> switchFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> smallFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> metaRightFormat_;
    Microsoft::WRL::ComPtr<IDWriteTextFormat> badgeFormat_;

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> brush_;
    Microsoft::WRL::ComPtr<ID2D1Bitmap> brandLogoBitmap_;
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
    uint64_t thumbEpoch_ = 0;

    SidebarTab activeTab_ = SidebarTab::Library;
    FilterPill activeFilter_ = FilterPill::All;
    std::wstring searchQuery_;
    bool searchFocused_ = false;
    std::wstring selectedId_;
    ui_tokens::ThemeTokens theme_;
    bool showInspector_ = true;

    // Sidebar region rects
    D2D1_RECT_F sidebarRect_{};
    D2D1_RECT_F navRects_[3]{};
    D2D1_RECT_F nowPlayingCardRect_{};
    D2D1_RECT_F nowPlayingThumbRect_{};

    // Center Workspace rects
    D2D1_RECT_F centerRect_{};
    D2D1_RECT_F pageTitleRect_{};
    D2D1_RECT_F searchBoxRect_{};
    D2D1_RECT_F searchClearRect_{};
    D2D1_RECT_F addBtnRect_{};
    D2D1_RECT_F filterChipRects_[3]{};
    D2D1_RECT_F contentAreaRect_{};
    D2D1_RECT_F emptyDropRect_{};
    std::vector<CardLayout> cards_;

    // Monitor Setup tab rects
    D2D1_RECT_F monModeSyncRect_{};
    D2D1_RECT_F monModePerRect_{};
    std::vector<MonitorCardLayout> monitorCards_;

    // Settings tab rects
    D2D1_RECT_F settingsStartupCardRect_{};
    D2D1_RECT_F settingsSystemCardRect_{};
    D2D1_RECT_F settingsAppearCardRect_{};
    D2D1_RECT_F toggleBootRect_{};
    D2D1_RECT_F toggleLockSyncRect_{};
    D2D1_RECT_F toggleFullscreenRect_{};
    D2D1_RECT_F fsScopeRowRect_{};
    D2D1_RECT_F fsScopeActiveRect_{};
    D2D1_RECT_F fsScopeAllRect_{};
    D2D1_RECT_F fsMaxRowRect_{};
    D2D1_RECT_F fsMaxOnlyRect_{};
    D2D1_RECT_F fsMaxIncludeRect_{};
    bool hasFullscreenSubRects_ = false;
    D2D1_RECT_F toggleBatteryRect_{};
    D2D1_RECT_F fitModeRowRect_{};
    D2D1_RECT_F settingFitCropRect_{};
    D2D1_RECT_F settingFitFitRect_{};
    D2D1_RECT_F langRowRect_{};
    D2D1_RECT_F settingsLangViRect_{};
    D2D1_RECT_F settingsLangEnRect_{};
    D2D1_RECT_F accentRowRect_{};
    D2D1_RECT_F settingsAccentMonoRect_{};
    D2D1_RECT_F settingsAccentDynamicRect_{};

    // Right Detail Panel (276px, Gallery/Favorites only)
    D2D1_RECT_F inspectorRect_{};
    D2D1_RECT_F inspPreviewRect_{};
    D2D1_RECT_F inspMetaCardRect_{};
    std::vector<D2D1_RECT_F> inspTargetRects_;
    float inspTargetLabelY_ = 0.0f;
    D2D1_RECT_F inspDeleteRect_{};
    D2D1_RECT_F inspApplyRect_{};

    D2D1_RECT_F noticeRect_{};
    std::wstring noticeText_;

    HitTarget hoverTarget_ = HitTarget::None;
    int hoverItemIdx_ = -1;
    bool trackingMouseLeave_ = false;
};

}  // namespace velodesk
