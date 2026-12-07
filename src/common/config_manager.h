#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace velodesk {

struct WallpaperItem {
    std::wstring id;
    std::wstring name;
    std::wstring videoPath;
    std::wstring stillImagePath;
    std::wstring thumbPath;
    bool isLivePhoto = false;
};

enum class MultiMonitorMode {
    SyncAll = 0,
    Span,
    PerMonitor,
    PrimaryOnly
};

enum class FullscreenPauseScope {
    PerMonitor = 0,
    AllMonitors
};

enum class PerformanceProfile {
    Auto = 0,
    Eco,
    Balanced,
    Quality
};

struct MonitorWallpaperBinding {
    std::wstring monitorKey;
    std::wstring wallpaperId;
    std::wstring videoPath;
    std::wstring thumbPath;
    bool disabled = false;
};

inline constexpr int kCurrentCacheFormatVersion = 2;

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
    PerformanceProfile performanceProfile = PerformanceProfile::Auto;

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
     * @brief Loads configuration & gallery items from %LocalAppData%\VeloDesk\config.json.
     */
    static bool Load(AppConfig& outConfig, std::wstring* outError = nullptr);

    /**
     * @brief Atomically writes %LocalAppData%\VeloDesk\config.json.
     */
    static bool Save(const AppConfig& config, std::wstring* outError = nullptr);
};

}  // namespace velodesk
