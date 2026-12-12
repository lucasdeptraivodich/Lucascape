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
inline constexpr float kSidebarWidth = 220.0f;
inline constexpr float kInspectorWidth = 300.0f;
inline constexpr float kToolbarHeight = 88.0f;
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
    std::wstring_view navAllWallpapers;
    std::wstring_view navLiveVideo;
    std::wstring_view navFavorites;
    std::wstring_view navMonitorSetup;
    std::wstring_view navSettings;

    std::wstring_view searchPlaceholder;
    std::wstring_view addWallpaper;
    std::wstring_view filterAll;
    std::wstring_view filterStatic;
    std::wstring_view filterLive;
    std::wstring_view filter4k;
    std::wstring_view filterUltrawide;

    std::wstring_view emptyLibrary;
    std::wstring_view emptyFiltered;
    std::wstring_view dropSlotHint;

    std::wstring_view statusNoWallpaper;
    std::wstring_view statusMissing;
    std::wstring_view statusError;
    std::wstring_view statusLocked;
    std::wstring_view statusPausedFs;
    std::wstring_view statusPausedBattery;
    std::wstring_view statusPausedUser;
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
    std::wstring_view inspectorPlayback;
    std::wstring_view btnPlay;
    std::wstring_view btnPause;
    std::wstring_view btnMuted;
    std::wstring_view btnSoundOn;
    std::wstring_view btnCropFill;
    std::wstring_view btnFitBars;
    std::wstring_view btnFavorite;
    std::wstring_view btnUnfavorite;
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
    std::wstring_view monApplyAllHint;
    std::wstring_view monRightClickHint;

    std::wstring_view settingsTitle;
    std::wstring_view settingsAppearance;
    std::wstring_view settingsLanguage;
    std::wstring_view settingsAccent;
    std::wstring_view accentMonochrome;
    std::wstring_view accentDynamic;
    std::wstring_view settingsSystem;
    std::wstring_view toggleAutoStart;
    std::wstring_view toggleAutoPauseFs;
    std::wstring_view scopePerMonitor;
    std::wstring_view scopeAllMonitors;
    std::wstring_view includeMaximized;
    std::wstring_view onlyTrueFullscreen;
    std::wstring_view togglePauseBattery;
    std::wstring_view toggleSyncLockScreen;

    std::wstring_view dialogFilterAll;
    std::wstring_view dialogFilterVideo;
    std::wstring_view dialogFilterStatic;
    std::wstring_view dialogFilterAny;
    std::wstring_view dialogTitle;

    std::wstring_view menuAssignAll;
    std::wstring_view menuAssignMonPrefix;
    std::wstring_view monitorPrefix;
};

[[nodiscard]] inline const UiStrings& GetUiStrings(AppLanguage lang) noexcept {
    static constexpr UiStrings kVi{
        L"T\u1ea5t c\u1ea3 h\u00ecnh n\u1ec1n",
        L"\u1ea2nh \u0111\u1ed9ng / Video",
        L"Y\u00eau th\u00edch",
        L"C\u1ea5u h\u00ecnh m\u00e0n h\u00ecnh",
        L"C\u00e0i \u0111\u1eb7t",

        L"T\u00ecm h\u00ecnh n\u1ec1n...",
        L"+ Th\u00eam h\u00ecnh n\u1ec1n",
        L"T\u1ea5t c\u1ea3",
        L"\u1ea2nh t\u0129nh",
        L"\u1ea2nh \u0111\u1ed9ng",
        L"4K",
        L"Si\u00eau r\u1ed9ng",

        L"Th\u01b0 vi\u1ec7n Lucas Wallpaper \u0111ang tr\u1ed1ng.\nK\u00e9o th\u1ea3 ho\u1eb7c b\u1ea5m \"+ Th\u00eam h\u00ecnh n\u1ec1n\" \u0111\u1ec3 th\u00eam video, Live Photo hay \u1ea3nh t\u0129nh.",
        L"Kh\u00f4ng c\u00f3 h\u00ecnh n\u1ec1n kh\u1edbp b\u1ed9 l\u1ecdc.",
        L"Th\u00eam h\u00ecnh n\u1ec1n",

        L"Ch\u01b0a c\u00f3 n\u1ec1n",
        L"Thi\u1ebfu t\u1ec7p",
        L"L\u1ed7i ph\u00e1t",
        L"\u0110ang kh\u00f3a m\u00e1y",
        L"D\u1eebng \u00b7 To\u00e0n m\u00e0n",
        L"D\u1eebng \u00b7 D\u00f9ng pin",
        L"\u0110ang t\u1ea1m d\u1eebng",
        L"\u0110ang ph\u00e1t",
        L"\u0110ang n\u1ea1p",

        L"\u1ea2nh t\u0129nh",
        L"\u1ea2nh \u0111\u1ed9ng",
        L"Live Photo",
        L"\u0110ang d\u00f9ng",
        L"Thi\u1ebfu t\u1ec7p",

        L"Xem tr\u01b0\u1edbc & Chi ti\u1ebft",
        L"Ch\u1ecdn m\u1ed9t h\u00ecnh n\u1ec1n \u0111\u1ec3 xem th\u00f4ng s\u1ed1 v\u00e0 \u00e1p d\u1ee5ng.",
        L"\u00c1p d\u1ee5ng cho m\u00e0n h\u00ecnh",
        L"T\u1ea5t c\u1ea3 m\u00e0n",
        L"Ph\u00e1t & Khung h\u00ecnh",
        L"Ph\u00e1t",
        L"T\u1ea1m d\u1eebng",
        L"\u0110ang t\u1eaft ti\u1ebfng",
        L"C\u00f3 \u00e2m thanh",
        L"L\u1ea5p \u0111\u1ea7y (Crop)",
        L"V\u1eeba khung (Fit)",
        L"Th\u00edch",
        L"B\u1ecf th\u00edch",
        L"X\u00f3a",
        L"\u00c1p d\u1ee5ng h\u00ecnh n\u1ec1n",
        L"\u00c1p d\u1ee5ng l\u1ea1i",
        L"\u0110\u1ed9 ph\u00e2n gi\u1ea3i",
        L"T\u1ed1c \u0111\u1ed9 khung",
        L"Dung l\u01b0\u1ee3ng",
        L"T\u0129nh",
        L"Ch\u01b0a r\u00f5",

        L"C\u1ea5u h\u00ecnh \u0111a m\u00e0n h\u00ecnh",
        L"Ch\u1ecdn \"T\u1ea5t c\u1ea3 m\u00e0n\" ho\u1eb7c t\u1eebng m\u00e0n r\u1eddi, sau \u0111\u00f3 \u00e1p d\u1ee5ng h\u00ecnh n\u1ec1n.",
        L"M\u00e0n ch\u00ednh",
        L"Ch\u01b0a g\u00e1n",
        L"\u00c1p d\u1ee5ng \u0111\u1ed3ng b\u1ed9 tr\u00ean m\u1ecdi m\u00e0n h\u00ecnh",
        L"Chu\u1ed9t ph\u1ea3i th\u1ebb \u1edf th\u01b0 vi\u1ec7n \u0111\u1ec3 g\u00e1n nhanh",

        L"C\u00e0i \u0111\u1eb7t \u1ee9ng d\u1ee5ng",
        L"Giao di\u1ec7n & Ng\u00f4n ng\u1eef",
        L"Ng\u00f4n ng\u1eef hi\u1ec3n th\u1ecb",
        L"Ch\u1ee7 \u0111\u1ec1 m\u00e0u nh\u1ea5n",
        L"Monochrome Pro (#F4F4F5)",
        L"T\u1ef1 \u0111\u1ed9ng theo h\u00ecnh n\u1ec1n",
        L"H\u1ec7 th\u1ed1ng & T\u1ed1i \u01b0u hi\u1ec7u n\u0103ng",
        L"T\u1ef1 b\u1eadt c\u00f9ng Windows (Service 0ms)",
        L"T\u1ef1 d\u1eebng khi to\u00e0n m\u00e0n h\u00ecnh",
        L"Ph\u1ea1m vi: M\u00e0n \u0111ang d\u00f9ng",
        L"Ph\u1ea1m vi: M\u1ecdi m\u00e0n h\u00ecnh",
        L"K\u00e8m c\u1eeda s\u1ed5 ph\u00f3ng to",
        L"Ch\u1ec9 to\u00e0n m\u00e0n h\u00ecnh",
        L"T\u1ea1m d\u1eebng khi d\u00f9ng Pin",
        L"\u0110\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a",

        L"H\u00ecnh n\u1ec1n \u0111\u1ed9ng & \u1ea2nh t\u0129nh",
        L"Video & Live Photo (*.mp4;*.mov;*.heic;*.jpg)",
        L"\u1ea2nh t\u0129nh (*.jpg;*.png;*.bmp;*.webp;*.tif;*.heic)",
        L"T\u1ea5t c\u1ea3 t\u1ec7p",
        L"Ch\u1ecdn Video, Live Photo ho\u1eb7c \u1ea2nh t\u0129nh",

        L"\u0110\u1eb7t cho t\u1ea5t c\u1ea3 m\u00e0n h\u00ecnh",
        L"\u0110\u1eb7t cho M\u00e0n ",
        L"M\u00e0n "};

    static constexpr UiStrings kEn{
        L"All Wallpapers",
        L"Live / Video",
        L"Favorites",
        L"Monitor Setup",
        L"Settings",

        L"Search wallpapers...",
        L"+ Add Wallpaper",
        L"All",
        L"Static",
        L"Live",
        L"4K",
        L"Ultrawide",

        L"Lucas Wallpaper library is empty.\nDrop files here or click \"+ Add Wallpaper\" to add videos, Live Photos, or images.",
        L"No wallpapers match the current filter.",
        L"Add Wallpaper",

        L"Idle",
        L"Missing file",
        L"Playback error",
        L"Locked",
        L"Paused \u00b7 Fullscreen",
        L"Paused \u00b7 Battery",
        L"Paused",
        L"Playing",
        L"Loading",

        L"Static",
        L"Live",
        L"Live Photo",
        L"Active",
        L"Missing",

        L"Preview Inspector",
        L"Select a wallpaper card to inspect metadata and apply.",
        L"Target Monitor",
        L"All Monitors",
        L"Playback & Fit Controls",
        L"Play",
        L"Pause",
        L"Muted",
        L"Sound On",
        L"Fill (Crop)",
        L"Fit (Letterbox)",
        L"Favorite",
        L"Favorited",
        L"Remove",
        L"Apply Wallpaper",
        L"Re-apply Active",
        L"Resolution",
        L"Frame Rate",
        L"File Size",
        L"Static",
        L"Unknown",

        L"Monitor Setup",
        L"Select All Monitors or an individual display, then apply any wallpaper.",
        L"Primary",
        L"Unassigned",
        L"Mirrored across all connected monitors",
        L"Tip: Right-click any card in Library to quick-assign",

        L"Application Settings",
        L"Appearance & Language",
        L"Interface Language",
        L"Accent Color Theme",
        L"Monochrome Pro (#F4F4F5)",
        L"Dynamic Wallpaper Accent",
        L"System & Performance",
        L"Instant Boot with Windows (Service)",
        L"Auto-Pause on Fullscreen",
        L"Scope: Active Display",
        L"Scope: All Displays",
        L"Include Maximized Windows",
        L"Fullscreen Exclusive Only",
        L"Pause on Battery Power",
        L"Sync Windows Lock Screen",

        L"Live & Static Wallpapers",
        L"Videos & Live Photos (*.mp4;*.mov;*.heic;*.jpg)",
        L"Static Images (*.jpg;*.png;*.bmp;*.webp;*.tif;*.heic)",
        L"All Files",
        L"Choose Video, Live Photo, or Static Image",

        L"Apply to All Monitors",
        L"Apply to Display ",
        L"Display "};

    return (lang == AppLanguage::English) ? kEn : kVi;
}

}  // namespace velodesk::ui_tokens
