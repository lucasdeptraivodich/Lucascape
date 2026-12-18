#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace velodesk {

enum class AppLanguage {
    Vietnamese = 0,
    English
};

struct WallpaperItem {
    std::wstring id;
    std::wstring name;
    std::wstring videoPath;
    std::wstring stillImagePath;
    std::wstring thumbPath;
    bool isLivePhoto = false;
    bool favorite = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t fps = 0;
    uint64_t fileSizeBytes = 0;
    uint32_t dominantColorRgb = 0;

    [[nodiscard]] bool IsStaticImage() const noexcept {
        return videoPath.empty() && !stillImagePath.empty();
    }

    [[nodiscard]] const std::wstring& PrimarySourcePath() const noexcept {
        return IsStaticImage() ? stillImagePath : videoPath;
    }
};

enum class MultiMonitorMode {
    SyncAll = 0,
    PerMonitor
};

enum class FullscreenPauseScope {
    PerMonitor = 0,
    AllMonitors
};

struct MonitorWallpaperBinding {
    std::wstring monitorKey;
    std::wstring wallpaperId;
    std::wstring videoPath;
    std::wstring thumbPath;
};

inline constexpr int kCurrentCacheFormatVersion = 3;

struct AppConfig {
    std::wstring activeId;
    std::wstring activeVideoPath;
    std::wstring activeThumbPath;
    std::wstring syncedLockWallpaperId;
    int cacheFormatVersion = 0;

    bool muted = true;
    double volume = 0.50;
    bool userPaused = false;
    bool fillModeCrop = true;
    bool pauseOnFullscreen = true;
    FullscreenPauseScope fullscreenPauseScope = FullscreenPauseScope::PerMonitor;
    bool pauseOnMaximized = true;
    bool pauseOnBattery = false;
    bool pauseOnLock = true;
    bool syncLockScreen = true;
    MultiMonitorMode multiMonitorMode = MultiMonitorMode::SyncAll;
    AppLanguage language = AppLanguage::Vietnamese;
    bool dynamicAccent = false;

    std::vector<MonitorWallpaperBinding> monitorBindings;
    std::vector<WallpaperItem> library;
};

class ConfigManager final {
public:
    [[nodiscard]] static std::filesystem::path GetDataDir();
    [[nodiscard]] static std::filesystem::path GetLibraryDir();
    [[nodiscard]] static std::filesystem::path GetMediaDir();
    [[nodiscard]] static std::filesystem::path GetCachedWallpaperPath();
    [[nodiscard]] static std::filesystem::path GetConfigPath();
    [[nodiscard]] static bool IsPathInsideMediaDir(const std::wstring& path);

    /**
     * @brief Generates a stable unique identifier for a resolved video file path.
     */
    [[nodiscard]] static std::wstring MakeWallpaperId(const std::wstring& videoPath);

    /**
     * @brief Finds the index of an existing library entry matching incoming (by id, path, or
     *        same media kind + filename+extension) so re-adding overwrites cleanly instead of duplicating.
     *        Returns library.size() when no match is found.
     */
    [[nodiscard]] static size_t FindMatchingLibraryItemIndex(
        const std::vector<WallpaperItem>& library,
        const WallpaperItem& incoming);

    [[nodiscard]] static std::string Serialize(const AppConfig& config);
    [[nodiscard]] static bool Deserialize(
        std::string_view jsonText,
        AppConfig& outConfig,
        std::wstring* outError = nullptr);

    /**
     * @brief Rewrites managed file paths in config from legacyDir prefix to newDir prefix.
     */
    static bool MigrateLegacyDataDirPaths(
        AppConfig& config,
        const std::wstring& legacyDir,
        const std::wstring& newDir);

    /**
     * @brief Loads configuration & gallery items from %LocalAppData%\Lucascape\config.json,
     *        migrating legacy %LocalAppData%\LucasWallpaper or VeloDesk data on first run if present.
     */
    static bool Load(AppConfig& outConfig, std::wstring* outError = nullptr);

    /**
     * @brief Atomically writes %LocalAppData%\Lucascape\config.json.
     */
    static bool Save(const AppConfig& config, std::wstring* outError = nullptr);
};

}  // namespace velodesk
