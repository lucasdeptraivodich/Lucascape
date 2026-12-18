#pragma once

#include "common/config_manager.h"

#include <d2d1.h>

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace velodesk::ui_tokens {

// ============================================================================
// Centralized Color Tokens — Dark-First Neutral Charcoal Studio System
// Avoids tinted blues/purples so wallpaper colors stay perceptually accurate.
// ============================================================================
inline constexpr uint32_t kBgCanvasRgb = 0x121214;                  // Deep neutral charcoal
inline constexpr uint32_t kBgSidebarRgb = 0x1C1C1F;                 // Sidebar base behind frosted backdrop
inline constexpr float kBgSidebarFrostedAlpha = 0.86f;              // Translucent frosted Mica bleed layer
inline constexpr uint32_t kBgSurfaceRgb = 0x222226;                 // Card / control surface
inline constexpr uint32_t kBgElevatedRgb = 0x2A2A2F;                // Card hover / elevated surface
inline constexpr uint32_t kBgDarkGlassRgb = 0x121214;               // Corner metadata badge backdrop
inline constexpr float kBgDarkGlassAlpha = 0.74f;
inline constexpr uint32_t kBorderHairlineRgb = 0xFFFFFF;            // rgba(255, 255, 255, 0.08)
inline constexpr float kBorderHairlineAlpha = 0.08f;
inline constexpr float kBorderStrongAlpha = 0.16f;
inline constexpr uint32_t kTextPrimaryRgb = 0xF4F4F5;               // Soft off-white preventing halation
inline constexpr uint32_t kTextSecondaryRgb = 0xA1A1AA;             // Metadata / badges (4K, 60 FPS, size)
inline constexpr uint32_t kTextMutedRgb = 0x71717A;

// Accent Color System (Monochrome Pro default + Dynamic Wallpaper Accent Hook)
inline constexpr uint32_t kAccentMonochromePrimaryRgb = 0xF4F4F5;   // --accent-primary (default)
inline constexpr uint32_t kAccentMonochromeOnPrimaryRgb = 0x121214; // --accent-on-primary (default)
inline constexpr uint32_t kAccentDynamicFallbackRgb = 0x0EA5E9;       // Dynamic fallback when monochrome/unset
inline constexpr float kActiveRingWidth = 2.0f;

// Semantic Runtime Status Dots
inline constexpr uint32_t kStatusActiveRgb = 0x22C55E;
inline constexpr uint32_t kStatusPausedRgb = 0xF59E0B;
inline constexpr uint32_t kStatusErrorRgb = 0xEF4444;
inline constexpr uint32_t kFavoriteHeartRgb = 0xF43F5E;

// Layout Geometry Tokens (DIP)
inline constexpr float kSidebarWidth = 216.0f;
inline constexpr float kInspectorWidth = 276.0f;
inline constexpr float kCardRadius = 10.0f;
inline constexpr float kControlRadius = 8.0f;
inline constexpr float kPillRadius = 6.0f;
inline constexpr float kCardPadding = 6.0f;

struct ThemeTokens {
    uint32_t bgCanvas = kBgCanvasRgb;
    uint32_t bgSidebar = kBgSidebarRgb;
    uint32_t bgSurface = kBgSurfaceRgb;
    uint32_t bgElevated = kBgElevatedRgb;
    uint32_t borderHairlineRgb = kBorderHairlineRgb;
    float borderHairlineAlpha = kBorderHairlineAlpha;
    uint32_t textPrimary = kTextPrimaryRgb;
    uint32_t textSecondary = kTextSecondaryRgb;
    uint32_t textMuted = kTextMutedRgb;
    uint32_t accentPrimary = kAccentMonochromePrimaryRgb;
    uint32_t accentOnPrimary = kAccentMonochromeOnPrimaryRgb;
    uint32_t ambientBleedRgb = kAccentDynamicFallbackRgb;
    bool dynamicAccent = false;
};

[[nodiscard]] constexpr D2D1_COLOR_F HexColor(uint32_t rgb, float alpha = 1.0f) noexcept {
    return D2D1_COLOR_F{
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alpha};
}

[[nodiscard]] inline float RelativeLuminance(uint32_t rgb) noexcept {
    const float r = static_cast<float>((rgb >> 16) & 0xFF) / 255.0f;
    const float g = static_cast<float>((rgb >> 8) & 0xFF) / 255.0f;
    const float b = static_cast<float>(rgb & 0xFF) / 255.0f;
    return 0.2126f * r + 0.7152f * g + 0.0722f * b;
}

/**
 * @brief Resolves Monochrome Pro (#F4F4F5 / #121214) or Dynamic Wallpaper Accent
 *        (selected wallpaper's dominant vibrant color with #0EA5E9 fallback).
 */
[[nodiscard]] inline ThemeTokens ResolveThemeTokens(bool dynamicAccent, uint32_t dominantRgb) noexcept {
    ThemeTokens tokens;
    tokens.dynamicAccent = dynamicAccent;
    tokens.ambientBleedRgb = (dominantRgb != 0) ? dominantRgb : kAccentDynamicFallbackRgb;
    if (dynamicAccent) {
        tokens.accentPrimary = (dominantRgb != 0) ? dominantRgb : kAccentDynamicFallbackRgb;
        tokens.accentOnPrimary =
            (RelativeLuminance(tokens.accentPrimary) > 0.44f) ? kBgCanvasRgb : kTextPrimaryRgb;
    } else {
        tokens.accentPrimary = kAccentMonochromePrimaryRgb;
        tokens.accentOnPrimary = kAccentMonochromeOnPrimaryRgb;
    }
    return tokens;
}

// ============================================================================
// Bilingual Localization Dictionary (Vietnamese / English)
// ============================================================================
struct UiStrings {
    std::wstring_view navLibrary;
    std::wstring_view navMonitorSetup;
    std::wstring_view navSettings;

    std::wstring_view nowPlayingEmpty;
    std::wstring_view searchPlaceholder;
    std::wstring_view addWallpaper;
    std::wstring_view filterAll;
    std::wstring_view filterLive;
    std::wstring_view filterStatic;

    std::wstring_view emptyLibrary;
    std::wstring_view emptyFiltered;

    std::wstring_view statusNoWallpaper;
    std::wstring_view statusMissing;
    std::wstring_view statusError;
    std::wstring_view statusLocked;
    std::wstring_view statusPausedFs;
    std::wstring_view statusPausedBattery;
    std::wstring_view statusPlaying;
    std::wstring_view statusLoading;

    std::wstring_view mediaStatic;
    std::wstring_view mediaVideo;
    std::wstring_view mediaLivePhoto;
    std::wstring_view inUseBadge;
    std::wstring_view missingFileBadge;

    std::wstring_view inspectorHeader;
    std::wstring_view inspectorEmpty;
    std::wstring_view inspectorTarget;
    std::wstring_view inspectorAllMonitors;
    std::wstring_view btnCropFill;
    std::wstring_view btnFitBars;
    std::wstring_view btnDelete;
    std::wstring_view btnApplyWallpaper;
    std::wstring_view btnApplyActive;
    std::wstring_view metaResolution;
    std::wstring_view metaFrameRate;
    std::wstring_view metaFileSize;
    std::wstring_view metaStillFrame;
    std::wstring_view metaUnknown;

    std::wstring_view monTitle;
    std::wstring_view monSubtitle;
    std::wstring_view monPrimary;
    std::wstring_view monUnassigned;
    std::wstring_view monModeSync;
    std::wstring_view monModePer;
    std::wstring_view monTip;

    std::wstring_view settingsTitle;
    std::wstring_view settingsSubtitle;
    std::wstring_view settingsStartup;
    std::wstring_view settingsSystem;
    std::wstring_view settingsAppearance;
    std::wstring_view settingsLanguage;
    std::wstring_view descLanguage;
    std::wstring_view settingsAccent;
    std::wstring_view descAccent;
    std::wstring_view accentMonochrome;
    std::wstring_view accentDynamic;
    std::wstring_view toggleAutoStart;
    std::wstring_view descAutoStartOk;
    std::wstring_view descAutoStartOff;
    std::wstring_view descAutoStartRepair;
    std::wstring_view toggleSyncLockScreen;
    std::wstring_view descSyncLockScreen;
    std::wstring_view toggleAutoPauseFs;
    std::wstring_view descAutoPauseFs;
    std::wstring_view labelFsScope;
    std::wstring_view scopePerMonitor;
    std::wstring_view scopeAllMonitors;
    std::wstring_view labelFsMaximized;
    std::wstring_view includeMaximized;
    std::wstring_view onlyTrueFullscreen;
    std::wstring_view togglePauseBattery;
    std::wstring_view descPauseBattery;
    std::wstring_view labelFitMode;
    std::wstring_view descFitMode;

    std::wstring_view dialogFilterAll;
    std::wstring_view dialogFilterVideo;
    std::wstring_view dialogFilterStatic;
    std::wstring_view dialogFilterAny;
    std::wstring_view dialogTitle;

    std::wstring_view menuApplyNow;
    std::wstring_view menuAssignAll;
    std::wstring_view menuAssignMonPrefix;
    std::wstring_view menuDelete;
    std::wstring_view monitorPrefix;
};

[[nodiscard]] inline const UiStrings& GetUiStrings(AppLanguage lang) noexcept {
    static constexpr UiStrings kVi{
        L"Th\u01b0 vi\u1ec7n",
        L"M\u00e0n h\u00ecnh",
        L"C\u00e0i \u0111\u1eb7t",

        L"Ch\u01b0a ch\u1ecdn h\u00ecnh n\u1ec1n",
        L"T\u00ecm h\u00ecnh n\u1ec1n...",
        L"+ Th\u00eam m\u1edbi",
        L"T\u1ea5t c\u1ea3",
        L"\u1ea2nh \u0111\u1ed9ng",
        L"\u1ea2nh t\u0129nh",

        L"Th\u01b0 vi\u1ec7n \u0111ang tr\u1ed1ng.\nK\u00e9o th\u1ea3 video, Live Photo ho\u1eb7c \u1ea3nh t\u0129nh v\u00e0o \u0111\u00e2y, ho\u1eb7c b\u1ea5m \"+ Th\u00eam m\u1edbi\".",
        L"Kh\u00f4ng t\u00ecm th\u1ea5y h\u00ecnh n\u1ec1n ph\u00f9 h\u1ee3p.",

        L"Ch\u01b0a c\u00f3 n\u1ec1n",
        L"Thi\u1ebfu t\u1ec7p",
        L"L\u1ed7i ph\u00e1t",
        L"\u0110ang kh\u00f3a m\u00e1y",
        L"D\u1eebng \u00b7 To\u00e0n m\u00e0n",
        L"D\u1eebng \u00b7 D\u00f9ng pin",
        L"\u0110ang ph\u00e1t",
        L"\u0110ang n\u1ea1p",

        L"\u1ea2nh t\u0129nh",
        L"\u1ea2nh \u0111\u1ed9ng",
        L"Live Photo",
        L"\u0110ang d\u00f9ng",
        L"Thi\u1ebfu t\u1ec7p",

        L"Chi ti\u1ebft h\u00ecnh n\u1ec1n",
        L"Ch\u1ecdn m\u1ed9t th\u1ebb b\u00ean tr\u00e1i \u0111\u1ec3 xem th\u00f4ng s\u1ed1 v\u00e0 \u0111\u1eb7t l\u00e0m h\u00ecnh n\u1ec1n.",
        L"\u00c1p d\u1ee5ng cho m\u00e0n h\u00ecnh",
        L"T\u1ea5t c\u1ea3",
        L"L\u1ea5p \u0111\u1ea7y (Crop)",
        L"V\u1eeba khung (Fit)",
        L"X\u00f3a kh\u1ecfi th\u01b0 vi\u1ec7n",
        L"\u0110\u1eb7t l\u00e0m h\u00ecnh n\u1ec1n",
        L"\u0110ang d\u00f9ng \u00b7 \u00c1p d\u1ee5ng l\u1ea1i",
        L"\u0110\u1ed9 ph\u00e2n gi\u1ea3i",
        L"Khung h\u00ecnh",
        L"Dung l\u01b0\u1ee3ng",
        L"\u1ea2nh t\u0129nh",
        L"Ch\u01b0a r\u00f5",

        L"Qu\u1ea3n l\u00fd m\u00e0n h\u00ecnh",
        L"Ch\u1ecdn \u0111\u1ed3ng b\u1ed9 to\u00e0n b\u1ed9 ho\u1eb7c ch\u1ecdn t\u1eebng m\u00e0n ri\u00eang \u0111\u1ec3 g\u00e1n h\u00ecnh n\u1ec1n kh\u00e1c nhau.",
        L"M\u00e0n ch\u00ednh",
        L"Ch\u01b0a g\u00e1n",
        L"\u0110\u1ed3ng b\u1ed9 m\u1ecdi m\u00e0n",
        L"T\u00f9y ch\u1ec9nh t\u1eebng m\u00e0n",
        L"M\u1eb9o: Ch\u1ecdn m\u00e0n h\u00ecnh \u1edf \u0111\u00e2y r\u1ed3i quay l\u1ea1i Th\u01b0 vi\u1ec7n \u0111\u1ec3 \u00e1p d\u1ee5ng, ho\u1eb7c chu\u1ed9t ph\u1ea3i th\u1ebb b\u1ea5t k\u1ef3.",

        L"C\u00e0i \u0111\u1eb7t",
        L"T\u00f9y ch\u1ec9nh kh\u1edfi \u0111\u1ed9ng, hi\u1ec7u n\u0103ng ti\u1ebft ki\u1ec7m pin v\u00e0 giao di\u1ec7n \u1ee9ng d\u1ee5ng.",
        L"Kh\u1edfi \u0111\u1ed9ng & \u0110\u1ed3ng b\u1ed9",
        L"Hi\u1ec7u n\u0103ng & Khung h\u00ecnh",
        L"Giao di\u1ec7n & Ng\u00f4n ng\u1eef",
        L"Ng\u00f4n ng\u1eef hi\u1ec3n th\u1ecb",
        L"\u00c1p d\u1ee5ng cho c\u1ea3 c\u1eeda s\u1ed5 \u0111i\u1ec1u khi\u1ec3n v\u00e0 khay h\u1ec7 th\u1ed1ng.",
        L"M\u00e0u nh\u1ea5n ch\u1ee7 \u0111\u1ea1o",
        L"D\u00f9ng tr\u1eafng t\u1ed1i gi\u1ea3n ho\u1eb7c t\u1ef1 tr\u00edch m\u00e0u theo h\u00ecnh n\u1ec1n \u0111ang ch\u1ecdn.",
        L"Monochrome Pro",
        L"Theo h\u00ecnh n\u1ec1n",
        L"T\u1ef1 b\u1eadt c\u00f9ng Windows (Service 0ms)",
        L"\u0110ang ho\u1ea1t \u0111\u1ed9ng \u2014 kh\u1edfi ch\u1ea1y n\u1ec1n ngay khi \u0111\u0103ng nh\u1eadp Windows.",
        L"Ch\u01b0a b\u1eadt \u2014 c\u1ea7n c\u1ea5p quy\u1ec1n Admin m\u1ed9t l\u1ea7n \u0111\u1ec3 \u0111\u0103ng k\u00fd.",
        L"C\u1ea7n c\u1eadp nh\u1eadt \u2014 Service \u0111ang tr\u1ecf t\u1edbi th\u01b0 m\u1ee5c c\u0169, b\u1ea5m b\u1eadt \u0111\u1ec3 s\u1eeda.",
        L"\u0110\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a & n\u1ec1n t\u0129nh",
        L"Gi\u1eef khung h\u00ecnh \u0111\u1ea7u ho\u1eb7c \u1ea3nh t\u0129nh kh\u1edbp tr\u00ean m\u00e0n h\u00ecnh kh\u00f3a v\u00e0 l\u00fac kh\u1edfi \u0111\u1ed9ng.",
        L"T\u1ef1 t\u1ea1m d\u1eebng khi to\u00e0n m\u00e0n h\u00ecnh",
        L"\u0110\u01b0a GPU v\u1ec1 0% khi ch\u01a1i game ho\u1eb7c m\u1edf \u1ee9ng d\u1ee5ng to\u00e0n m\u00e0n h\u00ecnh.",
        L"Ph\u1ea1m vi t\u1ea1m d\u1eebng",
        L"M\u00e0n \u0111ang che",
        L"M\u1ecdi m\u00e0n h\u00ecnh",
        L"C\u1eeda s\u1ed5 ph\u00f3ng to",
        L"K\u00e8m ph\u00f3ng to",
        L"Ch\u1ec9 to\u00e0n m\u00e0n",
        L"T\u1ea1m d\u1eebng khi d\u00f9ng Pin",
        L"T\u1ef1 d\u1eebng ph\u00e1t video khi laptop r\u00fat s\u1ea1c \u0111\u1ec3 ti\u1ebft ki\u1ec7m pin.",
        L"T\u1ef7 l\u1ec7 hi\u1ec3n th\u1ecb h\u00ecnh n\u1ec1n",
        L"C\u00e1ch l\u1ea5p \u0111\u1ea7y khung h\u00ecnh khi t\u1ef7 l\u1ec7 video ho\u1eb7c \u1ea3nh kh\u00e1c m\u00e0n h\u00ecnh.",

        L"H\u00ecnh n\u1ec1n \u0111\u1ed9ng & \u1ea2nh t\u0129nh",
        L"Video & Live Photo (*.mp4;*.mov;*.heic;*.jpg)",
        L"\u1ea2nh t\u0129nh (*.jpg;*.png;*.bmp;*.webp;*.tif;*.heic)",
        L"T\u1ea5t c\u1ea3 t\u1ec7p",
        L"Ch\u1ecdn Video, Live Photo ho\u1eb7c \u1ea2nh t\u0129nh",

        L"\u0110\u1eb7t l\u00e0m h\u00ecnh n\u1ec1n",
        L"\u0110\u1eb7t cho t\u1ea5t c\u1ea3 m\u00e0n h\u00ecnh",
        L"\u0110\u1eb7t cho M\u00e0n ",
        L"X\u00f3a kh\u1ecfi th\u01b0 vi\u1ec7n",
        L"M\u00e0n "};

    static constexpr UiStrings kEn{
        L"Library",
        L"Displays",
        L"Settings",

        L"No wallpaper active",
        L"Search wallpapers...",
        L"+ Add Media",
        L"All",
        L"Live",
        L"Static",

        L"Your library is empty.\nDrop videos, Live Photos, or images here, or click \"+ Add Media\".",
        L"No wallpapers match your filter.",

        L"Idle",
        L"Missing file",
        L"Playback error",
        L"Locked",
        L"Paused \u00b7 Fullscreen",
        L"Paused \u00b7 Battery",
        L"Playing",
        L"Loading",

        L"Static",
        L"Live",
        L"Live Photo",
        L"Active",
        L"Missing",

        L"Wallpaper Details",
        L"Select a wallpaper on the left to view specs and apply it.",
        L"Target Display",
        L"All",
        L"Fill (Crop)",
        L"Fit (Bars)",
        L"Remove from Library",
        L"Set Wallpaper",
        L"Active \u00b7 Re-apply",
        L"Resolution",
        L"Frame Rate",
        L"File Size",
        L"Static",
        L"Unknown",

        L"Display Setup",
        L"Mirror one wallpaper across all displays, or choose a specific display to customize.",
        L"Primary",
        L"Unassigned",
        L"Sync All Displays",
        L"Per-Display",
        L"Tip: Pick a target display here, then choose a wallpaper in Library or right-click any card.",

        L"Settings",
        L"Configure startup behavior, power saving, and appearance.",
        L"Startup & Sync",
        L"Performance & Scaling",
        L"Appearance & Language",
        L"Interface Language",
        L"Applies across both control window and system tray menu.",
        L"Accent Color",
        L"Use clean monochrome white or adapt automatically to the selected wallpaper.",
        L"Monochrome Pro",
        L"Dynamic Accent",
        L"Instant Boot with Windows (0ms Service)",
        L"Active \u2014 starts silently at Windows logon.",
        L"Off \u2014 requires one-time Admin permission to register.",
        L"Needs update \u2014 service points to an old path, toggle on to repair.",
        L"Sync Lock Screen & Static Cache",
        L"Keeps Windows Lock Screen and boot static fallback matching your active wallpaper.",
        L"Auto-Pause on Fullscreen",
        L"Drops GPU usage to 0% while gaming or running fullscreen apps.",
        L"Pause Scope",
        L"Active Display",
        L"All Displays",
        L"Maximized Windows",
        L"Include Maximized",
        L"Fullscreen Only",
        L"Pause on Battery Power",
        L"Automatically pauses live playback when unplugged.",
        L"Wallpaper Fit Mode",
        L"Controls how media scales when aspect ratio differs from your screen.",

        L"Live & Static Wallpapers",
        L"Videos & Live Photos (*.mp4;*.mov;*.heic;*.jpg)",
        L"Static Images (*.jpg;*.png;*.bmp;*.webp;*.tif;*.heic)",
        L"All Files",
        L"Choose Video, Live Photo, or Static Image",

        L"Set as Wallpaper",
        L"Apply to All Displays",
        L"Apply to Display ",
        L"Remove from Library",
        L"Display "};

    return (lang == AppLanguage::English) ? kEn : kVi;
}

}  // namespace velodesk::ui_tokens
