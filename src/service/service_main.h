#pragma once

#include <string>

namespace velodesk {

/**
 * @brief Runs LucasWallpaper.exe as a Windows Service via StartServiceCtrlDispatcherW (--service).
 */
int RunAsWindowsService();

/**
 * @brief Installs and starts LucasWallpaperSvc pointing to "<exeDir>\LucasWallpaper.exe" --service.
 *        Also stops and removes legacy VeloDeskSvc / ZeroFrameSvc if present.
 */
[[nodiscard]] bool InstallLucasWallpaperService(std::wstring* outError = nullptr);

/**
 * @brief Stops and removes LucasWallpaperSvc (and legacy VeloDeskSvc / ZeroFrameSvc if present).
 */
[[nodiscard]] bool UninstallLucasWallpaperService(std::wstring* outError = nullptr);

/**
 * @brief Queries SCM to check whether LucasWallpaperSvc is currently registered.
 */
[[nodiscard]] bool IsLucasWallpaperServiceInstalled() noexcept;

}  // namespace velodesk
