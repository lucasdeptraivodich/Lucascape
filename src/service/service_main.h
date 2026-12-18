#pragma once

#include <string>
#include <string_view>

namespace velodesk {

enum class ServiceRegistrationState {
    NotInstalled = 0,
    Healthy,
    NeedsRepair
};

/**
 * @brief Runs KinoWall.exe as a Windows Service via StartServiceCtrlDispatcherW (--service).
 */
int RunAsWindowsService();

/**
 * @brief Installs and starts KinoWallSvc pointing to "<exeDir>\KinoWall.exe" --service.
 *        Also stops and removes legacy LucascapeSvc / LucasWallpaperSvc / VeloDeskSvc / ZeroFrameSvc if present.
 */
[[nodiscard]] bool InstallKinoWallService(std::wstring* outError = nullptr);

/**
 * @brief Stops and removes KinoWallSvc (and legacy services if present).
 */
[[nodiscard]] bool UninstallKinoWallService(std::wstring* outError = nullptr);

/**
 * @brief Verifies whether a Windows service lpBinaryPathName invokes currentExePath with --service.
 */
[[nodiscard]] bool IsServiceBinaryPathMatching(
    std::wstring_view serviceBinaryPath,
    std::wstring_view currentExePath);

/**
 * @brief Queries SCM to check whether KinoWallSvc is missing, healthy for this executable, or stale/disabled.
 */
[[nodiscard]] ServiceRegistrationState QueryKinoWallServiceState() noexcept;

/**
 * @brief Queries SCM to check whether KinoWallSvc is currently registered and healthy for this executable.
 */
[[nodiscard]] bool IsKinoWallServiceInstalled() noexcept;

}  // namespace velodesk
