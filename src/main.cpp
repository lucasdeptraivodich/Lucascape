#include "common/config_manager.h"
#include "common/win_helpers.h"
#include "engine/desktop_hook.h"
#include "engine/frame_extractor.h"
#include "engine/media_engine.h"
#include "engine/mp4_defragmenter.h"
#include "service/service_main.h"
#include "ui/gui_window.h"
#include "ui/tray_icon.h"

#include <mfapi.h>
#include <shellapi.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

constexpr UINT_PTR kAttachTimerId = 1;
constexpr UINT kAttachIntervalMs = 5;

constexpr UINT_PTR kHealthTimerId = 2;
constexpr UINT kHealthIntervalMs = 500;

enum class LaunchMode {
    InteractiveGui = 0,
    AutostartBackground,
    WindowsService,
    InstallService,
    UninstallService
};

struct ImportBatchResultPayload {
    std::vector<velodesk::WallpaperItem> addedItems;
    bool hadMissingLiveMov = false;
    std::wstring firstError;
};

struct VeloDeskApp {
    HINSTANCE hInstance = nullptr;
    HWND controlHwnd = nullptr;

    velodesk::AppConfig config;
    velodesk::DesktopHook desktopHook;
    velodesk::DesktopSurfaceInfo surfaceInfo;
    velodesk::MediaEnginePlayer player;
    velodesk::GuiWindow gui;
    velodesk::TrayIcon tray;

    bool engineInitialized = false;
    bool activeFileMissing = false;
    bool fullscreenPaused = false;
    bool batteryPaused = false;
    bool sessionLocked = false;
    bool serviceInstalled = false;
    bool serviceToggleBusy = false;
    bool trimmedAfterReady = false;
    bool trimmedAfterAttach = false;
    int attachPollTicks = 0;
    int backgroundTrimTicks = 0;
    std::unordered_set<std::wstring> missingWallpaperIds;
};

[[nodiscard]] LaunchMode ParseLaunchMode() noexcept {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (!argv) {
        return LaunchMode::InteractiveGui;
    }

    LaunchMode mode = LaunchMode::InteractiveGui;
    for (int i = 1; i < argc; ++i) {
        if (::_wcsicmp(argv[i], L"--service") == 0) {
            mode = LaunchMode::WindowsService;
            break;
        }
        if (::_wcsicmp(argv[i], L"--autostart") == 0) {
            mode = LaunchMode::AutostartBackground;
            break;
        }
        if (::_wcsicmp(argv[i], L"--install-service") == 0) {
            mode = LaunchMode::InstallService;
            break;
        }
        if (::_wcsicmp(argv[i], L"--uninstall-service") == 0) {
            mode = LaunchMode::UninstallService;
            break;
        }
    }

    ::LocalFree(argv);
    return mode;
}

void EnablePerMonitorDpiAwareness() noexcept {
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    if (HMODULE user32 = ::GetModuleHandleW(L"user32.dll")) {
        auto fn = reinterpret_cast<SetDpiCtxFn>(::GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
        if (fn && fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
            return;
        }
    }
    ::SetProcessDPIAware();
}

[[nodiscard]] bool IsProcessElevated() noexcept {
    HANDLE token = nullptr;
    if (!::OpenProcessToken(::GetCurrentProcess(), TOKEN_QUERY, &token)) {
        return false;
    }
    TOKEN_ELEVATION elev{};
    DWORD ret = 0;
    const BOOL ok = ::GetTokenInformation(token, TokenElevation, &elev, sizeof(elev), &ret);
    ::CloseHandle(token);
    return ok && elev.TokenIsElevated != 0;
}

[[nodiscard]] std::wstring LowerExt(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& c : ext) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext;
}

[[nodiscard]] bool IsStillPhotoExt(const std::wstring& ext) noexcept {
    return ext == L".heic" || ext == L".jpg" || ext == L".jpeg";
}

[[nodiscard]] bool IsVideoExt(const std::wstring& ext) noexcept {
    return ext == L".mp4" || ext == L".mov" || ext == L".m4v";
}

[[nodiscard]] std::filesystem::path FindPairedMovInSameDir(const std::filesystem::path& imagePath) {
    const std::filesystem::path dir = imagePath.parent_path();
    const std::wstring targetStem = imagePath.stem().wstring();
    if (dir.empty() || targetStem.empty()) {
        return {};
    }

    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const std::filesystem::path candidate = entry.path();
        if (LowerExt(candidate) == L".mov" &&
            ::_wcsicmp(candidate.stem().c_str(), targetStem.c_str()) == 0) {
            return candidate;
        }
    }
    return {};
}

void UpdateEffectivePlayback(VeloDeskApp& app) {
    if (!app.engineInitialized) {
        return;
    }
    const bool waitingDesktop = !app.surfaceInfo.attached;
    const bool shouldPause =
        waitingDesktop ||
        app.activeFileMissing ||
        app.config.activeVideoPath.empty() ||
        app.config.userPaused ||
        app.fullscreenPaused ||
        app.batteryPaused ||
        app.sessionLocked;
    app.player.SetPaused(shouldPause);
}

void RefreshMissingCache(VeloDeskApp& app) {
    app.missingWallpaperIds.clear();
    std::error_code ec;
    for (const auto& item : app.config.library) {
        if (item.videoPath.empty() || !std::filesystem::exists(item.videoPath, ec)) {
            app.missingWallpaperIds.insert(item.id);
        }
    }
    const bool hasActive = !app.config.activeVideoPath.empty();
    app.activeFileMissing = hasActive && !std::filesystem::exists(app.config.activeVideoPath, ec);
    if (app.activeFileMissing && !app.config.activeId.empty()) {
        app.missingWallpaperIds.insert(app.config.activeId);
    }
}

LRESULT CALLBACK RenderSurfaceWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(hwnd, &ps);
            ::EndPaint(hwnd, &ps);
            return 0;
        }
        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

void EnsureEngineStartedAndLoad(VeloDeskApp& app, bool allowPrewarmOnly) {
    std::error_code ec;
    const bool hasActivePath = !app.config.activeVideoPath.empty();
    const bool activeExists = hasActivePath && std::filesystem::exists(app.config.activeVideoPath, ec);
    app.activeFileMissing = hasActivePath && !activeExists;

    if (!activeExists) {
        if (app.activeFileMissing && !app.config.activeId.empty()) {
            app.missingWallpaperIds.insert(app.config.activeId);
        }
        if (app.controlHwnd) {
            ::KillTimer(app.controlHwnd, kAttachTimerId);
        }
        if (app.engineInitialized) {
            app.player.ClearSource();
        }
        return;
    }

    if (!app.config.activeId.empty()) {
        app.missingWallpaperIds.erase(app.config.activeId);
    }

    std::wstring err;
    if (!app.engineInitialized) {
        if (!app.desktopHook.CreateRenderWindow(app.hInstance, RenderSurfaceWndProc, &app, app.surfaceInfo, &err)) {
            return;
        }
        const UINT w = static_cast<UINT>(app.surfaceInfo.screenRect.right - app.surfaceInfo.screenRect.left);
        const UINT h = static_cast<UINT>(app.surfaceInfo.screenRect.bottom - app.surfaceInfo.screenRect.top);
        if (!app.player.Initialize(app.surfaceInfo.wallpaperHwnd, w, h, &err)) {
            app.desktopHook.DestroyRenderWindow(app.surfaceInfo);
            return;
        }
        app.engineInitialized = true;
    }

    const bool attachedNow = app.surfaceInfo.attached || app.desktopHook.TryAttachToDesktop(app.surfaceInfo);
    const bool startPlayingNow =
        attachedNow &&
        !app.config.userPaused &&
        !app.fullscreenPaused &&
        !app.batteryPaused &&
        !app.sessionLocked;

    app.trimmedAfterReady = false;
    app.trimmedAfterAttach = false;
    app.attachPollTicks = 0;
    static_cast<void>(app.player.LoadSource(
        app.config.activeVideoPath,
        app.config.muted,
        app.config.volume,
        app.config.fillModeCrop,
        startPlayingNow,
        &err));

    if (!attachedNow && allowPrewarmOnly && app.controlHwnd) {
        ::SetTimer(app.controlHwnd, kAttachTimerId, kAttachIntervalMs, nullptr);
    }

    UpdateEffectivePlayback(app);
}

const velodesk::WallpaperItem* FindActiveLibraryItem(const VeloDeskApp& app) noexcept {
    if (app.config.activeId.empty()) {
        return nullptr;
    }
    for (const auto& item : app.config.library) {
        if (item.id == app.config.activeId) {
            return &item;
        }
    }
    return nullptr;
}

void DispatchWallpaperApplyJob(
    VeloDeskApp& app,
    const std::wstring& wallpaperId,
    const std::wstring& stillImagePath,
    const std::wstring& videoPath,
    const std::wstring& fallbackThumbPath,
    bool syncLockScreen,
    bool onlyIfLockTargetDiffers,
    bool regenerateCache,
    bool alwaysApplyDesktop,
    bool userInitiated) {

    velodesk::WallpaperApplyRequest req;
    req.wallpaperId = wallpaperId;
    req.stillImagePath = stillImagePath;
    req.videoPath = videoPath;
    req.fallbackThumbPath = fallbackThumbPath;
    req.cachedImagePath = velodesk::ConfigManager::GetCachedWallpaperPath().wstring();
    req.syncLockScreen = syncLockScreen;
    req.onlyIfLockTargetDiffers = onlyIfLockTargetDiffers;
    req.regenerateCache = regenerateCache;
    req.alwaysApplyDesktop = alwaysApplyDesktop;
    req.userInitiated = userInitiated;
    req.notifyHwnd = app.controlHwnd;
    velodesk::ApplyWallpaperFromSourceAsync(std::move(req));
}

void ScheduleLockScreenSync(
    VeloDeskApp& app,
    bool onlyIfNeeded,
    bool allowRegenerateCache,
    bool userInitiated) {

    if (!app.config.syncLockScreen || app.config.activeVideoPath.empty() || app.activeFileMissing) {
        return;
    }
    const velodesk::WallpaperItem* activeItem = FindActiveLibraryItem(app);
    const std::wstring stillPath = activeItem ? activeItem->stillImagePath : std::wstring{};

    DispatchWallpaperApplyJob(
        app,
        app.config.activeId,
        stillPath,
        app.config.activeVideoPath,
        app.config.activeThumbPath,
        /*syncLockScreen=*/true,
        onlyIfNeeded,
        allowRegenerateCache,
        /*alwaysApplyDesktop=*/false,
        userInitiated);
}

void OpenControlGui(VeloDeskApp& app) {
    RefreshMissingCache(app);
    app.gui.Show();

    if (app.activeFileMissing) {
        app.gui.SetNotice(
            L"Kh\u00f4ng t\u00ecm th\u1ea5y file video \u0111ang ch\u1ecdn. H\u00e3y th\u00eam l\u1ea1i t\u1eeb th\u01b0 m\u1ee5c m\u1edbi ho\u1eb7c x\u00f3a th\u1ebb.");
        return;
    }

    if (app.config.syncLockScreen && !app.config.activeVideoPath.empty()) {
        const bool cacheUpToDate =
            (app.config.cacheFormatVersion >= velodesk::kCurrentCacheFormatVersion) &&
            !app.config.activeId.empty() &&
            (app.config.syncedLockWallpaperId == app.config.activeId);
        ScheduleLockScreenSync(
            app,
            /*onlyIfNeeded=*/cacheUpToDate,
            /*allowRegenerateCache=*/!cacheUpToDate,
            /*userInitiated=*/false);
    }
}

void ActivateWallpaperItem(VeloDeskApp& app, const velodesk::WallpaperItem& item) {
    std::error_code ec;
    const bool videoExists = !item.videoPath.empty() && std::filesystem::exists(item.videoPath, ec);
    if (!videoExists) {
        app.missingWallpaperIds.insert(item.id);
        if (item.id == app.config.activeId || app.activeFileMissing) {
            app.activeFileMissing = true;
            if (app.engineInitialized) {
                app.player.ClearSource();
            }
        }
        app.gui.SetNotice(L"Kh\u00f4ng t\u00ecm th\u1ea5y file video: " + item.name + L" (h\u00e3y th\u00eam l\u1ea1i ho\u1eb7c x\u00f3a th\u1ebb)");
        app.gui.Refresh();
        return;
    }

    app.missingWallpaperIds.erase(item.id);
    app.activeFileMissing = false;
    app.config.activeId = item.id;
    app.config.activeVideoPath = item.videoPath;
    app.config.activeThumbPath = item.thumbPath;
    app.config.syncedLockWallpaperId.clear();
    app.config.cacheFormatVersion = velodesk::kCurrentCacheFormatVersion;
    app.config.userPaused = false;
    velodesk::ConfigManager::Save(app.config);

    // Start video playback immediately, then run 4K frame extraction + Desktop/LockScreen sync asynchronously.
    EnsureEngineStartedAndLoad(app, false);
    if (app.engineInitialized && !app.surfaceInfo.attached && app.controlHwnd) {
        ::SetTimer(app.controlHwnd, kAttachTimerId, kAttachIntervalMs, nullptr);
    }

    DispatchWallpaperApplyJob(
        app,
        item.id,
        item.stillImagePath,
        item.videoPath,
        item.thumbPath,
        app.config.syncLockScreen,
        /*onlyIfLockTargetDiffers=*/false,
        /*regenerateCache=*/true,
        /*alwaysApplyDesktop=*/true,
        /*userInitiated=*/false);

    app.gui.Refresh();
}

void ProcessDroppedOrPickedInputs(VeloDeskApp& app, const std::vector<std::wstring>& rawPaths) {
    if (rawPaths.empty()) {
        return;
    }

    app.gui.SetNotice(L"\u0110ang n\u1ea1p h\u00ecnh n\u1ec1n v\u00e0 t\u1ea1o \u1ea3nh xem tr\u01b0\u1edbc...");

    const std::filesystem::path libraryDir = velodesk::ConfigManager::GetLibraryDir();
    const std::filesystem::path mediaDir = velodesk::ConfigManager::GetMediaDir();
    HWND ctrlHwnd = app.controlHwnd;

    std::thread([rawPaths, libraryDir, mediaDir, ctrlHwnd]() {
        // Prioritize still photos (.heic/.jpg/.jpeg) before videos (.mov/.mp4) so dropping a
        // Live Photo pair together preserves its LIVE metadata rather than treating .mov standalone.
        std::vector<std::filesystem::path> ordered;
        ordered.reserve(rawPaths.size());
        for (const auto& p : rawPaths) {
            ordered.emplace_back(p);
        }
        std::stable_sort(ordered.begin(), ordered.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
            return IsStillPhotoExt(LowerExt(a)) && !IsStillPhotoExt(LowerExt(b));
        });

        auto payload = std::make_unique<ImportBatchResultPayload>();
        std::unordered_set<std::wstring> batchResolvedIds;

        for (const auto& inputPath : ordered) {
            std::error_code ec;
            const std::filesystem::path absInput = std::filesystem::absolute(inputPath, ec);
            if (!std::filesystem::exists(absInput, ec) || std::filesystem::is_directory(absInput, ec)) {
                continue;
            }

            const std::wstring ext = LowerExt(absInput);
            std::filesystem::path resolvedVideo;
            std::filesystem::path resolvedStill;
            bool isLivePhoto = false;

            if (IsVideoExt(ext)) {
                resolvedVideo = absInput;
            } else if (IsStillPhotoExt(ext)) {
                const std::filesystem::path pairedMov = FindPairedMovInSameDir(absInput);
                if (pairedMov.empty()) {
                    payload->hadMissingLiveMov = true;
                    continue;
                }
                resolvedVideo = std::filesystem::absolute(pairedMov, ec);
                resolvedStill = absInput;
                isLivePhoto = true;
            } else {
                continue;
            }

            const std::wstring id = velodesk::ConfigManager::MakeWallpaperId(resolvedVideo.wstring());
            if (!batchResolvedIds.insert(id).second) {
                continue;
            }

            // Losslessly convert fragmented DASH MP4s (e.g. ftypdash / moof+mdat) into standard
            // non-fragmented MP4s inside %LocalAppData%\VeloDesk\media\ so Windows Media Foundation
            // can extract frames and loop playback directly at 0ms boot.
            std::filesystem::path effectiveVideo = resolvedVideo;
            const std::wstring vExt = LowerExt(resolvedVideo);
            if ((vExt == L".mp4" || vExt == L".mov" || vExt == L".m4v") &&
                velodesk::IsFragmentedMp4(resolvedVideo.wstring())) {
                const std::filesystem::path defragPath = mediaDir / (id + L".mp4");
                std::wstring defragErr;
                if (!velodesk::DefragmentMp4Lossless(resolvedVideo.wstring(), defragPath.wstring(), &defragErr)) {
                    if (payload->firstError.empty()) {
                        payload->firstError = std::move(defragErr);
                    }
                    continue;
                }
                effectiveVideo = defragPath;
            }

            const std::filesystem::path thumbPath = libraryDir / (id + L".jpg");
            std::wstring err;
            if (!velodesk::ExtractWallpaperPreviewToJpeg(
                    resolvedStill.wstring(), effectiveVideo.wstring(), thumbPath.wstring(), 320, 0.86f, &err)) {
                if (payload->firstError.empty()) {
                    payload->firstError = std::move(err);
                }
                continue;
            }

            velodesk::WallpaperItem item;
            item.id = id;
            item.name = resolvedVideo.stem().wstring();
            item.videoPath = effectiveVideo.wstring();
            item.stillImagePath = resolvedStill.wstring();
            item.thumbPath = thumbPath.wstring();
            item.isLivePhoto = isLivePhoto;
            payload->addedItems.push_back(std::move(item));
        }

        if (ctrlHwnd && ::IsWindow(ctrlHwnd)) {
            if (::PostMessageW(
                    ctrlHwnd,
                    velodesk::WM_VELODESK_IMPORT_RESULT,
                    0,
                    reinterpret_cast<LPARAM>(payload.get()))) {
                payload.release();
            }
        }
    }).detach();
}

void DeleteWallpaperFromLibrary(VeloDeskApp& app, const std::wstring& id) {
    auto it = std::find_if(app.config.library.begin(), app.config.library.end(), [&](const auto& item) {
        return item.id == id;
    });
    if (it == app.config.library.end()) {
        return;
    }

    if (!it->thumbPath.empty()) {
        std::error_code ec;
        std::filesystem::remove(it->thumbPath, ec);
    }

    const std::wstring managedVideoToDelete =
        velodesk::ConfigManager::IsPathInsideMediaDir(it->videoPath) ? it->videoPath : std::wstring{};

    app.missingWallpaperIds.erase(id);
    const bool wasActive = (app.config.activeId == id);
    app.config.library.erase(it);

    if (wasActive) {
        if (!app.config.library.empty()) {
            std::error_code ec;
            auto nextValid = std::find_if(app.config.library.begin(), app.config.library.end(), [&](const auto& cand) {
                return !cand.videoPath.empty() && std::filesystem::exists(cand.videoPath, ec);
            });
            ActivateWallpaperItem(
                app,
                nextValid != app.config.library.end() ? *nextValid : app.config.library.front());
            if (!managedVideoToDelete.empty()) {
                std::filesystem::remove(managedVideoToDelete, ec);
            }
            return;
        }
        app.config.activeId.clear();
        app.config.activeVideoPath.clear();
        app.config.activeThumbPath.clear();
        app.config.syncedLockWallpaperId.clear();
        app.activeFileMissing = false;
        if (app.engineInitialized) {
            app.player.ClearSource();
        }
    }

    if (!managedVideoToDelete.empty()) {
        std::error_code ec;
        std::filesystem::remove(managedVideoToDelete, ec);
    }

    velodesk::ConfigManager::Save(app.config);
    app.gui.Refresh();
}

void ToggleInstantBootService(VeloDeskApp& app) {
    if (app.serviceToggleBusy) {
        return;
    }

    const bool currentlyInstalled = velodesk::IsVeloDeskServiceInstalled();
    std::wstring err;

    if (IsProcessElevated()) {
        const bool ok = currentlyInstalled
            ? velodesk::UninstallVeloDeskService(&err)
            : velodesk::InstallVeloDeskService(&err);
        if (!ok && !err.empty()) {
            app.gui.SetNotice(err);
        }
        app.serviceInstalled = velodesk::IsVeloDeskServiceInstalled();
        app.gui.Refresh();
        return;
    }

    const std::filesystem::path selfExe = velodesk::GetExecutablePath();
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.hwnd = app.gui.hwnd();
    sei.lpVerb = L"runas";
    sei.lpFile = selfExe.c_str();
    sei.lpParameters = currentlyInstalled ? L"--uninstall-service" : L"--install-service";
    sei.lpDirectory = selfExe.parent_path().c_str();
    sei.nShow = SW_HIDE;

    if (::ShellExecuteExW(&sei) && sei.hProcess) {
        app.serviceToggleBusy = true;
        HWND ctrlHwnd = app.controlHwnd;
        HANDLE hProc = sei.hProcess;
        std::thread([hProc, ctrlHwnd]() {
            ::WaitForSingleObject(hProc, 15000);
            ::CloseHandle(hProc);
            if (ctrlHwnd && ::IsWindow(ctrlHwnd)) {
                ::PostMessageW(ctrlHwnd, velodesk::WM_VELODESK_SERVICE_TOGGLED, 0, 0);
            }
        }).detach();
    } else {
        app.serviceInstalled = velodesk::IsVeloDeskServiceInstalled();
        app.gui.Refresh();
    }
}

void RunHealthAndPowerChecks(VeloDeskApp& app) {
    if (app.engineInitialized && !app.config.activeVideoPath.empty() && !app.activeFileMissing) {
        if (!app.surfaceInfo.wallpaperHwnd || !::IsWindow(app.surfaceInfo.wallpaperHwnd)) {
            app.player.Shutdown();
            app.surfaceInfo = velodesk::DesktopSurfaceInfo{};
            app.engineInitialized = false;
            EnsureEngineStartedAndLoad(app, false);
            return;
        }

        bool resized = false;
        if (app.desktopHook.EnsureAttachedAndSized(app.surfaceInfo, resized) && resized) {
            const UINT w = static_cast<UINT>(app.surfaceInfo.screenRect.right - app.surfaceInfo.screenRect.left);
            const UINT h = static_cast<UINT>(app.surfaceInfo.screenRect.bottom - app.surfaceInfo.screenRect.top);
            static_cast<void>(app.player.Resize(w, h));
        }

        if (!app.trimmedAfterReady && app.player.IsReady()) {
            app.trimmedAfterReady = true;
            velodesk::TrimProcessWorkingSet();
        }
        if (!app.trimmedAfterAttach && app.surfaceInfo.attached && app.player.IsReady()) {
            app.trimmedAfterAttach = true;
            velodesk::TrimProcessWorkingSet();
        }
        if (!app.gui.IsVisible()) {
            if (++app.backgroundTrimTicks >= 60) {
                app.backgroundTrimTicks = 0;
                velodesk::TrimProcessWorkingSet();
            }
        } else {
            app.backgroundTrimTicks = 0;
        }
    }

    const bool newFullscreen =
        app.config.pauseOnFullscreen &&
        !app.sessionLocked &&
        app.surfaceInfo.attached &&
        velodesk::DesktopHook::IsFullscreenForegroundApp(app.surfaceInfo.wallpaperHwnd);

    const bool newBattery =
        app.config.pauseOnBattery &&
        velodesk::DesktopHook::IsOnBatteryPower();

    if (newFullscreen != app.fullscreenPaused || newBattery != app.batteryPaused) {
        app.fullscreenPaused = newFullscreen;
        app.batteryPaused = newBattery;
        UpdateEffectivePlayback(app);
        app.gui.Refresh();
    }
}

LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<VeloDeskApp*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<VeloDeskApp*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    if (!app) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    if (msg == velodesk::TrayIcon::kCallbackMessage) {
        app->tray.HandleMessage(wParam, lParam);
        return 0;
    }

    switch (msg) {
        case WM_TIMER:
            if (wParam == kAttachTimerId) {
                if (app->desktopHook.TryAttachToDesktop(app->surfaceInfo)) {
                    ::KillTimer(hwnd, kAttachTimerId);
                    UpdateEffectivePlayback(*app);
                    app->gui.Refresh();
                } else if (++app->attachPollTicks == 2000) {
                    // After 10s of 5ms polling, step down to 100ms if desktop shell isn't running.
                    ::SetTimer(hwnd, kAttachTimerId, 100, nullptr);
                }
            } else if (wParam == kHealthTimerId) {
                RunHealthAndPowerChecks(*app);
            }
            return 0;

        case WM_WTSSESSION_CHANGE:
            if (app->config.pauseOnLock) {
                if (wParam == WTS_SESSION_LOCK) {
                    app->sessionLocked = true;
                    UpdateEffectivePlayback(*app);
                } else if (wParam == WTS_SESSION_UNLOCK) {
                    app->sessionLocked = false;
                    if (app->engineInitialized && !app->config.activeVideoPath.empty() && !app->activeFileMissing) {
                        bool resized = false;
                        static_cast<void>(app->desktopHook.EnsureAttachedAndSized(app->surfaceInfo, resized));
                    }
                    UpdateEffectivePlayback(*app);
                }
                app->gui.Refresh();
            }
            return 0;

        case WM_POWERBROADCAST:
            if (wParam == PBT_APMPOWERSTATUSCHANGE) {
                RunHealthAndPowerChecks(*app);
            }
            return TRUE;

        case velodesk::WM_VELODESK_SHOW_GUI:
            OpenControlGui(*app);
            return 1;

        case velodesk::WM_VELODESK_LOCKSYNC_RESULT: {
            std::unique_ptr<velodesk::LockSyncResultPayload> result(
                reinterpret_cast<velodesk::LockSyncResultPayload*>(lParam));
            if (!result || !app->config.syncLockScreen) {
                return 0;
            }
            if (result->succeeded) {
                bool dirty = false;
                if (app->config.cacheFormatVersion < velodesk::kCurrentCacheFormatVersion) {
                    app->config.cacheFormatVersion = velodesk::kCurrentCacheFormatVersion;
                    dirty = true;
                }
                if (!result->wallpaperId.empty() &&
                    result->wallpaperId == app->config.activeId &&
                    app->config.syncedLockWallpaperId != result->wallpaperId) {
                    app->config.syncedLockWallpaperId = result->wallpaperId;
                    dirty = true;
                }
                if (dirty) {
                    velodesk::ConfigManager::Save(app->config);
                }
                if (result->userInitiated) {
                    app->gui.SetNotice(L"\u0110\u00e3 \u0111\u1ed3ng b\u1ed9 khung h\u00ecnh \u0111\u1ea7u l\u00ean m\u00e0n h\u00ecnh kh\u00f3a!");
                }
            } else if (!result->error.empty()) {
                app->gui.SetNotice(L"L\u1ed7i \u0111\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a: " + result->error);
            }
            return 0;
        }

        case velodesk::WM_VELODESK_IMPORT_RESULT: {
            std::unique_ptr<ImportBatchResultPayload> result(
                reinterpret_cast<ImportBatchResultPayload*>(lParam));
            if (!result) {
                return 0;
            }
            for (const auto& item : result->addedItems) {
                app->missingWallpaperIds.erase(item.id);
                auto it = std::find_if(app->config.library.begin(), app->config.library.end(), [&](const auto& existing) {
                    return existing.id == item.id;
                });
                if (it != app->config.library.end()) {
                    *it = item;
                } else {
                    app->config.library.insert(app->config.library.begin(), item);
                }
            }
            if (!result->addedItems.empty()) {
                app->gui.ClearNotice();
                ActivateWallpaperItem(*app, result->addedItems.back());
            } else if (!result->firstError.empty()) {
                app->gui.SetNotice(L"Kh\u00f4ng th\u1ec3 \u0111\u1ecdc video: " + result->firstError);
            } else if (result->hadMissingLiveMov) {
                app->gui.SetNotice(L"File \u1ea3nh n\u00e0y kh\u00f4ng c\u00f3 video .MOV Live Photo \u0111i k\u00e8m");
            }
            velodesk::TrimProcessWorkingSet();
            return 0;
        }

        case velodesk::WM_VELODESK_SERVICE_TOGGLED:
            app->serviceToggleBusy = false;
            app->serviceInstalled = velodesk::IsVeloDeskServiceInstalled();
            app->gui.Refresh();
            return 0;

        case WM_DESTROY: {
            ::KillTimer(hwnd, kAttachTimerId);
            ::KillTimer(hwnd, kHealthTimerId);
            ::WTSUnRegisterSessionNotification(hwnd);
            MSG drainMsg{};
            while (::PeekMessageW(
                       &drainMsg,
                       hwnd,
                       velodesk::WM_VELODESK_LOCKSYNC_RESULT,
                       velodesk::WM_VELODESK_LOCKSYNC_RESULT,
                       PM_REMOVE)) {
                delete reinterpret_cast<velodesk::LockSyncResultPayload*>(drainMsg.lParam);
            }
            while (::PeekMessageW(
                       &drainMsg,
                       hwnd,
                       velodesk::WM_VELODESK_IMPORT_RESULT,
                       velodesk::WM_VELODESK_IMPORT_RESULT,
                       PM_REMOVE)) {
                delete reinterpret_cast<ImportBatchResultPayload*>(drainMsg.lParam);
            }
            app->tray.Destroy();
            app->gui.Destroy();
            app->player.Shutdown();
            app->desktopHook.DestroyRenderWindow(app->surfaceInfo);
            app->engineInitialized = false;
            ::PostQuitMessage(0);
            return 0;
        }

        default:
            return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    // 1. Unified single-binary entry dispatch.
    const LaunchMode mode = ParseLaunchMode();
    if (mode == LaunchMode::WindowsService) {
        return velodesk::RunAsWindowsService();
    }
    if (mode == LaunchMode::InstallService) {
        return velodesk::InstallVeloDeskService() ? 0 : 1;
    }
    if (mode == LaunchMode::UninstallService) {
        return velodesk::UninstallVeloDeskService() ? 0 : 1;
    }

    const bool isAutostart = (mode == LaunchMode::AutostartBackground);

    ::SetPriorityClass(::GetCurrentProcess(), HIGH_PRIORITY_CLASS);
    EnablePerMonitorDpiAwareness();

    // 2. Global single-instance guard.
    HANDLE instanceMutex = ::CreateMutexW(nullptr, FALSE, velodesk::kSingleInstanceMutex);
    if (instanceMutex && ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!isAutostart) {
            if (HWND existingCtrl = ::FindWindowW(velodesk::kControlWindowClass, nullptr)) {
                ::AllowSetForegroundWindow(ASFW_ANY);
                ::PostMessageW(existingCtrl, velodesk::WM_VELODESK_SHOW_GUI, 0, 0);
            }
        }
        ::CloseHandle(instanceMutex);
        return 0;
    }

    velodesk::ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit || FAILED(::MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (instanceMutex) ::CloseHandle(instanceMutex);
        return 1;
    }

    VeloDeskApp app;
    app.hInstance = hInstance;
    velodesk::ConfigManager::Load(app.config);
    app.serviceInstalled = velodesk::IsVeloDeskServiceInstalled();

    WNDCLASSEXW ctrlWc{};
    ctrlWc.cbSize = sizeof(ctrlWc);
    ctrlWc.lpfnWndProc = ControlWndProc;
    ctrlWc.hInstance = hInstance;
    ctrlWc.lpszClassName = velodesk::kControlWindowClass;
    ::RegisterClassExW(&ctrlWc);

    app.controlHwnd = ::CreateWindowExW(
        WS_EX_TOOLWINDOW,
        velodesk::kControlWindowClass,
        L"VeloDeskControl",
        WS_OVERLAPPED,
        0, 0, 0, 0,
        nullptr,
        nullptr,
        hInstance,
        &app);

    if (!app.controlHwnd) {
        ::MFShutdown();
        if (instanceMutex) ::CloseHandle(instanceMutex);
        return 1;
    }

    ::WTSRegisterSessionNotification(app.controlHwnd, NOTIFY_FOR_THIS_SESSION);

    // 3. Strict Fast-Path: read pre-resolved activeVideoPath directly, pre-warm GPU, and attach via 5ms loop.
    if (!app.config.activeVideoPath.empty() && std::filesystem::exists(app.config.activeVideoPath)) {
        EnsureEngineStartedAndLoad(app, true);
    }

    velodesk::TrayCallbacks trayCbs;
    trayCbs.onOpenGui = [&app]() { OpenControlGui(app); };
    trayCbs.onTogglePause = [&app]() {
        app.config.userPaused = !app.config.userPaused;
        velodesk::ConfigManager::Save(app.config);
        UpdateEffectivePlayback(app);
        app.gui.Refresh();
    };
    trayCbs.onToggleMute = [&app]() {
        app.config.muted = !app.config.muted;
        velodesk::ConfigManager::Save(app.config);
        if (app.engineInitialized) {
            app.player.SetMuted(app.config.muted, app.config.volume);
        }
        app.gui.Refresh();
    };
    trayCbs.onExitApp = [&app]() { ::DestroyWindow(app.controlHwnd); };
    trayCbs.queryPaused = [&app]() { return app.config.userPaused; };
    trayCbs.queryMuted = [&app]() { return app.config.muted; };
    app.tray.Create(app.controlHwnd, hInstance, std::move(trayCbs));

    velodesk::GuiCallbacks guiCbs;
    guiCbs.onAddInputs = [&app](const std::vector<std::wstring>& paths) { ProcessDroppedOrPickedInputs(app, paths); };
    guiCbs.onSelectWallpaper = [&app](const std::wstring& id) {
        auto it = std::find_if(app.config.library.begin(), app.config.library.end(), [&](const auto& item) {
            return item.id == id;
        });
        if (it != app.config.library.end()) {
            app.gui.ClearNotice();
            ActivateWallpaperItem(app, *it);
        }
    };
    guiCbs.onDeleteWallpaper = [&app](const std::wstring& id) { DeleteWallpaperFromLibrary(app, id); };
    guiCbs.onTogglePlayPause = [&app]() {
        app.config.userPaused = !app.config.userPaused;
        velodesk::ConfigManager::Save(app.config);
        UpdateEffectivePlayback(app);
    };
    guiCbs.onToggleMute = [&app]() {
        app.config.muted = !app.config.muted;
        velodesk::ConfigManager::Save(app.config);
        if (app.engineInitialized) {
            app.player.SetMuted(app.config.muted, app.config.volume);
        }
    };
    guiCbs.onSetVolume = [&app](double vol) {
        app.config.volume = std::clamp(vol, 0.0, 1.0);
        if (vol > 0.01 && app.config.muted) {
            app.config.muted = false;
        }
        velodesk::ConfigManager::Save(app.config);
        if (app.engineInitialized) {
            app.player.SetMuted(app.config.muted, app.config.volume);
        }
    };
    guiCbs.onToggleInstantBootService = [&app]() { ToggleInstantBootService(app); };
    guiCbs.onTogglePauseFullscreen = [&app]() {
        app.config.pauseOnFullscreen = !app.config.pauseOnFullscreen;
        velodesk::ConfigManager::Save(app.config);
        RunHealthAndPowerChecks(app);
    };
    guiCbs.onTogglePauseBattery = [&app]() {
        app.config.pauseOnBattery = !app.config.pauseOnBattery;
        velodesk::ConfigManager::Save(app.config);
        RunHealthAndPowerChecks(app);
    };
    guiCbs.onToggleSyncLockScreen = [&app]() {
        app.config.syncLockScreen = !app.config.syncLockScreen;
        app.config.syncedLockWallpaperId.clear();
        velodesk::ConfigManager::Save(app.config);
        if (!app.config.syncLockScreen) {
            app.gui.ClearNotice();
            return;
        }
        if (app.activeFileMissing) {
            app.gui.SetNotice(L"Kh\u00f4ng t\u00ecm th\u1ea5y file video \u0111\u1ec3 \u0111\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a.");
            return;
        }
        if (!app.config.activeVideoPath.empty()) {
            app.gui.SetNotice(L"\u0110ang \u0111\u1ed3ng b\u1ed9 khung h\u00ecnh \u0111\u1ea7u l\u00ean m\u00e0n h\u00ecnh kh\u00f3a...");
            ScheduleLockScreenSync(
                app,
                /*onlyIfNeeded=*/false,
                /*allowRegenerateCache=*/true,
                /*userInitiated=*/true);
        }
    };
    guiCbs.onToggleFillMode = [&app]() {
        app.config.fillModeCrop = !app.config.fillModeCrop;
        velodesk::ConfigManager::Save(app.config);
        if (app.engineInitialized) {
            app.player.SetFillModeCrop(app.config.fillModeCrop);
        }
    };
    guiCbs.onGuiHidden = []() { velodesk::TrimProcessWorkingSet(); };
    guiCbs.queryConfig = [&app]() { return app.config; };
    guiCbs.queryStatus = [&app]() {
        velodesk::RuntimeStatus st;
        st.hasActiveWallpaper = !app.config.activeVideoPath.empty();
        st.activeFileMissing = app.activeFileMissing;
        st.mediaReady = app.engineInitialized && app.player.IsReady();
        st.mediaError = app.engineInitialized && app.player.HasError();
        st.userPaused = app.config.userPaused;
        st.fullscreenPaused = app.fullscreenPaused;
        st.batteryPaused = app.batteryPaused;
        st.sessionLocked = app.sessionLocked;
        st.muted = app.config.muted;
        st.volume = app.config.volume;
        st.fillModeCrop = app.config.fillModeCrop;
        st.pauseOnFullscreen = app.config.pauseOnFullscreen;
        st.pauseOnBattery = app.config.pauseOnBattery;
        st.syncLockScreen = app.config.syncLockScreen;
        st.serviceInstalled = app.serviceInstalled;
        return st;
    };
    guiCbs.isWallpaperMissing = [&app](const std::wstring& id) {
        return app.missingWallpaperIds.find(id) != app.missingWallpaperIds.end();
    };

    app.gui.Initialize(hInstance, std::move(guiCbs));
    if (!isAutostart) {
        OpenControlGui(app);
    } else {
        velodesk::TrimProcessWorkingSet();
    }

    ::SetTimer(app.controlHwnd, kHealthTimerId, kHealthIntervalMs, nullptr);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        ::TranslateMessage(&msg);
        ::DispatchMessageW(&msg);
    }

    ::MFShutdown();
    if (instanceMutex) {
        ::CloseHandle(instanceMutex);
    }
    return static_cast<int>(msg.wParam);
}
