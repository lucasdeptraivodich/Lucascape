#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace velodesk {

/**
 * @brief Decodes a still image (.jpg/.png/.bmp/.webp/.heic/...) using WIC with EXIF rotation
 *        and optional proportional downscaling into tightly packed top-down 32bpp BGRA pixels.
 */
[[nodiscard]] bool DecodeStillImageBgra(
    const std::wstring& stillImagePath,
    UINT maxWidth,
    UINT& outWidth,
    UINT& outHeight,
    std::vector<uint8_t>& outPixels,
    std::wstring* outError = nullptr);

/**
 * @brief Extracts frame 00:00.000 of videoPath using IMFSourceReader and encodes it as JPEG via WIC.
 * @param maxWidth When > 0 (e.g. 320 for library thumbnails), scales proportionally via IWICBitmapScaler.
 *                 When 0 (e.g. cached_first_frame.jpg), preserves native video resolution.
 */
[[nodiscard]] bool ExtractFirstFrameToJpeg(
    const std::wstring& videoPath,
    const std::wstring& outputJpegPath,
    UINT maxWidth = 0,
    float jpegQuality = 0.90f,
    std::wstring* outError = nullptr);

/**
 * @brief Extracts a still image (.heic/.jpg/.jpeg) using WIC and encodes it as JPEG.
 *        When maxWidth > 0 (e.g. 320), downscales proportionally via IWICBitmapScaler.
 */
[[nodiscard]] bool ExtractStillImageToJpeg(
    const std::wstring& stillImagePath,
    const std::wstring& outputJpegPath,
    UINT maxWidth = 0,
    float jpegQuality = 0.90f,
    std::wstring* outError = nullptr);

/**
 * @brief Generates a preview/wallpaper JPEG from a Live Photo still image if available,
 *        automatically falling back to IMFSourceReader on videoPath if WIC lacks the still codec (e.g. .heic).
 */
[[nodiscard]] bool ExtractWallpaperPreviewToJpeg(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    const std::wstring& outputJpegPath,
    UINT maxWidth = 0,
    float jpegQuality = 0.90f,
    std::wstring* outError = nullptr);

struct WallpaperMediaMetadata {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint64_t fileSizeBytes = 0;
};

/**
 * @brief Reads lightweight media dimensions, frame rate (videos), and file size on disk.
 */
[[nodiscard]] bool ProbeWallpaperMetadata(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    WallpaperMediaMetadata& outMeta);

/**
 * @brief Extracts the most dominant vibrant color from tightly packed BGRA/PBGRA pixels,
 *        returning 0x0EA5E9 when pixels are monochrome or empty.
 */
[[nodiscard]] uint32_t ExtractDominantAccentColorRgb(
    const uint8_t* bgraPixels,
    UINT width,
    UINT height,
    UINT strideBytes) noexcept;

struct LockSyncResultPayload {
    std::wstring wallpaperId;
    bool succeeded = false;
    bool userInitiated = false;
    std::wstring error;
};

struct WallpaperApplyRequest {
    std::wstring wallpaperId;
    std::wstring stillImagePath;
    std::wstring videoPath;
    std::wstring fallbackThumbPath;
    std::wstring cachedImagePath;
    bool syncLockScreen = true;
    bool onlyIfLockTargetDiffers = false;
    bool regenerateCache = true;
    bool alwaysApplyDesktop = false;
    bool userInitiated = false;
    HWND notifyHwnd = nullptr;
};

[[nodiscard]] bool PrepareWallpaperCacheFile(
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    const std::wstring& fallbackThumbPath,
    const std::wstring& cachedImagePath,
    bool regenerateCache,
    UINT maxWidth,
    std::wstring& outTargetPath,
    bool& outRegenerated,
    std::wstring* outError = nullptr);

/**
 * @brief Asynchronously extracts (if needed) cached_first_frame.jpg and applies Desktop static wallpaper
 *        and/or Windows Lock Screen (C++/WinRT LockScreen::SetImageFileAsync with SetImageStreamAsync fallback)
 *        on a detached background thread without blocking the UI.
 */
void ApplyWallpaperFromSourceAsync(WallpaperApplyRequest request);

}  // namespace velodesk
