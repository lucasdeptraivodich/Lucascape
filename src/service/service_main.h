#pragma once

#include <string>

namespace velodesk {

/**
 * @brief Runs Lucascape.exe as a Windows Service via StartServiceCtrlDispatcherW (--service).
 */
int RunAsWindowsService();

/**
 * @brief Installs and starts LucascapeSvc pointing to "<exeDir>\Lucascape.exe" --service.
 *        Also stops and removes legacy LucasWallpaperSvc / VeloDeskSvc / ZeroFrameSvc if present.
 */
[[nodiscard]] bool InstallLucascapeService(std::wstring* outError = nullptr);

/**
 * @brief Stops and removes LucascapeSvc (and legacy services if present).
 */
[[nodiscard]] bool UninstallLucascapeService(std::wstring* outError = nullptr);

/**
 * @brief Queries SCM to check whether LucascapeSvc is currently registered.
 */
[[nodiscard]] bool IsLucascapeServiceInstalled() noexcept;

}  // namespace velodesk
