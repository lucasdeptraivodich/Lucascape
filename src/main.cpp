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
constexpr UINT kAttachIntervalMs = 50;

constexpr UINT_PTR kHealthTimerId = 2;
constexpr UINT kHealthIntervalMs = 500;

constexpr UINT_PTR kBootSettleTimerId = 3;
constexpr UINT_PTR kBootPriorityTimerId = 4;
constexpr UINT kBootPriorityRestoreMs = 10000;

constexpr UINT_PTR kGuiTrimTimerId = 5;
constexpr UINT kGuiTrimDelayMs = 1500;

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

struct MediaPlayerSlot {
    std::wstring videoPath;
    bool spanMode = false;
    std::vector<std::wstring> monitorKeys;
    std::unique_ptr<velodesk::MediaEnginePlayer> player;
};

struct VeloDeskApp {
    HINSTANCE hInstance = nullptr;
    HWND controlHwnd = nullptr;
    UINT taskbarCreatedMsg = 0;

    velodesk::AppConfig config;
    velodesk::DesktopHook desktopHook;
    std::vector<velodesk::MonitorDescriptor> monitors;
    std::vector<velodesk::DesktopSurfaceInfo> surfaces;
    std::vector<std::unique_ptr<MediaPlayerSlot>> playerSlots;
    size_t selectedMonitorIndex = 0;

    velodesk::GuiWindow gui;
    velodesk::TrayIcon tray;

    bool activeFileMissing = false;
    bool fullscreenPaused = false;
    bool batteryPaused = false;
    bool sessionLocked = false;
    bool serviceInstalled = false;
    bool serviceToggleBusy = false;
    bool bootSettlePending = false;
    int attachPollTicks = 0;
    int monitorCheckTicks = 0;
    velodesk::FullscreenEvaluation lastFullscreen;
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

[[nodiscard]] bool SameMonitorLayout(
    const std::vector<velodesk::MonitorDescriptor>& a,
    const std::vector<velodesk::MonitorDescriptor>& b) noexcept {

    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].monitorKey != b[i].monitorKey ||
            a[i].isPrimary != b[i].isPrimary ||
            a[i].monitorRect.left != b[i].monitorRect.left ||
            a[i].monitorRect.top != b[i].monitorRect.top ||
            a[i].monitorRect.right != b[i].monitorRect.right ||
            a[i].monitorRect.bottom != b[i].monitorRect.bottom) {
            return false;
        }
    }
    return true;
}

velodesk::MonitorWallpaperBinding* FindMonitorBindingMutable(
    velodesk::AppConfig& cfg,
    const std::wstring& monitorKey) noexcept {

    for (auto& b : cfg.monitorBindings) {
        if (b.monitorKey == monitorKey) {
            return &b;
        }
    }
    return nullptr;
}

const velodesk::MonitorWallpaperBinding* FindMonitorBindingConst(
    const velodesk::AppConfig& cfg,
    const std::wstring& monitorKey) noexcept {

    for (const auto& b : cfg.monitorBindings) {
        if (b.monitorKey == monitorKey) {
            return &b;
        }
    }
    return nullptr;
}

struct ResolvedMonitorTarget {
    velodesk::MonitorDescriptor monitor;
    std::wstring wallpaperId;
    std::wstring videoPath;
    bool enabled = false;
};

void ResolveMonitorTargetForConfig(
    const velodesk::AppConfig& cfg,
    const velodesk::MonitorDescriptor& mon,
    bool hasAnyPrimaryMonitor,
    size_t monIndex,
    ResolvedMonitorTarget& out) {

    out.monitor = mon;
    out.wallpaperId.clear();
    out.videoPath.clear();
    out.enabled = false;

    if (cfg.multiMonitorMode == velodesk::MultiMonitorMode::PrimaryOnly) {
        const bool isTarget = mon.isPrimary || (!hasAnyPrimaryMonitor && monIndex == 0);
        if (isTarget && !cfg.activeVideoPath.empty()) {
            out.wallpaperId = cfg.activeId;
            out.videoPath = cfg.activeVideoPath;
            out.enabled = true;
        }
        return;
    }

    if (cfg.multiMonitorMode == velodesk::MultiMonitorMode::PerMonitor) {
        if (const auto* binding = FindMonitorBindingConst(cfg, mon.monitorKey)) {
            if (binding->disabled) {
                out.wallpaperId = binding->wallpaperId;
                out.enabled = false;
                return;
            }
            if (!binding->videoPath.empty()) {
                out.wallpaperId = binding->wallpaperId;
                out.videoPath = binding->videoPath;
                out.enabled = true;
                return;
            }
        }
    }

    if (!cfg.activeVideoPath.empty()) {
        out.wallpaperId = cfg.activeId;
        out.videoPath = cfg.activeVideoPath;
        out.enabled = true;
    }
}

[[nodiscard]] bool AllSurfacesAttached(const std::vector<velodesk::DesktopSurfaceInfo>& surfaces) noexcept {
    if (surfaces.empty()) {
        return false;
    }
    for (const auto& s : surfaces) {
        if (!s.attached) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool AnySlotReady(const VeloDeskApp& app) noexcept {
    for (const auto& slot : app.playerSlots) {
        if (slot->player && slot->player->IsReady()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool AnySlotError(const VeloDeskApp& app) noexcept {
    for (const auto& slot : app.playerSlots) {
        if (slot->player && slot->player->HasError()) {
            return true;
        }
    }
    return false;
}

void ApplySlotAudioStates(VeloDeskApp& app) {
    bool audioAssigned = false;
    for (auto& slot : app.playerSlots) {
        if (!slot->player) {
            continue;
        }
        const bool allowSound = !audioAssigned && !app.config.muted;
        slot->player->SetMuted(!allowSound, app.config.volume);
        if (!audioAssigned) {
            audioAssigned = true;
        }
    }
}

void UpdateEffectivePlayback(VeloDeskApp& app) {
    if (app.playerSlots.empty()) {
        return;
    }

    const bool allAttached = AllSurfacesAttached(app.surfaces);
    const bool pauseFullscreenGlobal =
        app.config.pauseOnFullscreen &&
        !app.sessionLocked &&
        app.lastFullscreen.anyMonitorFullscreen &&
        (app.lastFullscreen.globalExclusiveFullscreen ||
         app.config.fullscreenPauseScope == velodesk::FullscreenPauseScope::AllMonitors);

    const bool globalPause =
        !allAttached ||
        app.config.userPaused ||
        app.batteryPaused ||
        app.sessionLocked ||
        pauseFullscreenGlobal;

    for (auto& slot : app.playerSlots) {
        if (!slot->player) {
            continue;
        }
        std::vector<std::wstring> occludedKeys;
        if (app.config.pauseOnFullscreen && !app.sessionLocked) {
            if (pauseFullscreenGlobal) {
                occludedKeys = slot->monitorKeys;
            } else {
                for (const auto& mk : slot->monitorKeys) {
                    if (app.lastFullscreen.occludedMonitorKeys.count(mk) != 0) {
                        occludedKeys.push_back(mk);
                    }
                }
            }
        }
        const bool allSlotOutputsOccluded =
            !slot->monitorKeys.empty() && occludedKeys.size() >= slot->monitorKeys.size();
        slot->player->UpdateOutputOcclusion(occludedKeys, globalPause || allSlotOutputsOccluded);
    }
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
    for (const auto& binding : app.config.monitorBindings) {
        if (!binding.disabled && !binding.videoPath.empty() &&
            !std::filesystem::exists(binding.videoPath, ec) && !binding.wallpaperId.empty()) {
            app.missingWallpaperIds.insert(binding.wallpaperId);
        }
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

void RebuildPlaybackTopology(VeloDeskApp& app, bool allowPrewarmOnly) {
    app.monitors = velodesk::DesktopHook::EnumerateMonitors();
    bool hasPrimary = false;
    size_t primaryIdx = 0;
    for (size_t i = 0; i < app.monitors.size(); ++i) {
        if (app.monitors[i].isPrimary) {
            hasPrimary = true;
            primaryIdx = i;
            break;
        }
    }
    if (app.selectedMonitorIndex >= app.monitors.size()) {
        app.selectedMonitorIndex = primaryIdx;
    }

    RefreshMissingCache(app);

    std::error_code ec;
    std::vector<ResolvedMonitorTarget> resolved;
    resolved.reserve(app.monitors.size());
    std::vector<velodesk::MonitorDescriptor> activeDescriptors;
    activeDescriptors.reserve(app.monitors.size());

    for (size_t i = 0; i < app.monitors.size(); ++i) {
        ResolvedMonitorTarget target;
        ResolveMonitorTargetForConfig(app.config, app.monitors[i], hasPrimary, i, target);
        if (target.enabled && !target.videoPath.empty() && std::filesystem::exists(target.videoPath, ec)) {
            activeDescriptors.push_back(target.monitor);
            resolved.push_back(std::move(target));
        }
    }

    if (activeDescriptors.empty()) {
        if (app.controlHwnd) {
            ::KillTimer(app.controlHwnd, kAttachTimerId);
        }
        for (auto& slot : app.playerSlots) {
            if (slot->player) {
                slot->player->Shutdown();
            }
        }
        app.playerSlots.clear();
        app.desktopHook.DestroyAllRenderWindows(app.surfaces);
        return;
    }

    bool windowsChanged = false;
    std::wstring err;
    if (!app.desktopHook.SyncRenderWindows(
            app.hInstance, RenderSurfaceWndProc, &app, activeDescriptors, app.surfaces, windowsChanged, &err)) {
        return;
    }

    const bool attachedNow =
        AllSurfacesAttached(app.surfaces) || app.desktopHook.TryAttachAllToDesktop(app.surfaces);
    const bool startPlayingNow =
        attachedNow &&
        !app.config.userPaused &&
        !app.fullscreenPaused &&
        !app.batteryPaused &&
        !app.sessionLocked;

    if (!attachedNow && app.controlHwnd) {
        app.attachPollTicks = 0;
        ::SetTimer(app.controlHwnd, kAttachTimerId, kAttachIntervalMs, nullptr);
    }
    static_cast<void>(allowPrewarmOnly);

    const bool spanMode = (app.config.multiMonitorMode == velodesk::MultiMonitorMode::Span);
    const RECT virtualBounds = velodesk::DesktopHook::ComputeVirtualBounds(activeDescriptors);

    // Group active outputs by (videoPath, spanMode) so matching displays share 1 single decoder.
    struct DesiredGroup {
        std::wstring videoPath;
        bool span = false;
        std::vector<velodesk::OutputTargetDesc> outputs;
        std::vector<std::wstring> monitorKeys;
    };
    std::vector<DesiredGroup> groups;

    for (const auto& rt : resolved) {
        const auto surfIt = std::find_if(app.surfaces.begin(), app.surfaces.end(), [&](const auto& s) {
            return s.monitorKey == rt.monitor.monitorKey;
        });
        if (surfIt == app.surfaces.end() || !surfIt->wallpaperHwnd || !::IsWindow(surfIt->wallpaperHwnd)) {
            continue;
        }

        velodesk::OutputTargetDesc outDesc;
        outDesc.monitorKey = rt.monitor.monitorKey;
        outDesc.hwnd = surfIt->wallpaperHwnd;
        outDesc.width = static_cast<UINT>(std::max<LONG>(1, surfIt->screenRect.right - surfIt->screenRect.left));
        outDesc.height = static_cast<UINT>(std::max<LONG>(1, surfIt->screenRect.bottom - surfIt->screenRect.top));
        outDesc.monitorRect = surfIt->screenRect;
        outDesc.occluded = false;

        auto gIt = std::find_if(groups.begin(), groups.end(), [&](const DesiredGroup& g) {
            return g.span == spanMode && ::_wcsicmp(g.videoPath.c_str(), rt.videoPath.c_str()) == 0;
        });
        if (gIt == groups.end()) {
            DesiredGroup g;
            g.videoPath = rt.videoPath;
            g.span = spanMode;
            g.outputs.push_back(outDesc);
            g.monitorKeys.push_back(rt.monitor.monitorKey);
            groups.push_back(std::move(g));
        } else {
            gIt->outputs.push_back(outDesc);
            gIt->monitorKeys.push_back(rt.monitor.monitorKey);
        }
    }

    std::vector<std::unique_ptr<MediaPlayerSlot>> nextSlots;
    nextSlots.reserve(groups.size());
    std::vector<bool> oldUsed(app.playerSlots.size(), false);

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& grp = groups[gi];
        size_t matchIdx = app.playerSlots.size();
        for (size_t si = 0; si < app.playerSlots.size(); ++si) {
            if (!oldUsed[si] && app.playerSlots[si]->player &&
                app.playerSlots[si]->spanMode == grp.span &&
                ::_wcsicmp(app.playerSlots[si]->videoPath.c_str(), grp.videoPath.c_str()) == 0) {
                matchIdx = si;
                break;
            }
        }

        if (matchIdx < app.playerSlots.size()) {
            oldUsed[matchIdx] = true;
            auto slot = std::move(app.playerSlots[matchIdx]);
            slot->monitorKeys = grp.monitorKeys;
            slot->player->SetPerformanceProfile(app.config.performanceProfile);
            static_cast<void>(slot->player->SyncOutputs(grp.outputs, virtualBounds, grp.span));
            nextSlots.push_back(std::move(slot));
        } else {
            auto slot = std::make_unique<MediaPlayerSlot>();
            slot->videoPath = grp.videoPath;
            slot->spanMode = grp.span;
            slot->monitorKeys = grp.monitorKeys;
            slot->player = std::make_unique<velodesk::MediaEnginePlayer>();
            if (slot->player->Initialize(app.config.performanceProfile, &err)) {
                static_cast<void>(slot->player->SyncOutputs(grp.outputs, virtualBounds, grp.span));
                const bool soundOwner = (gi == 0) && !app.config.muted;
                static_cast<void>(slot->player->LoadSource(
                    grp.videoPath,
                    !soundOwner,
                    app.config.volume,
                    app.config.fillModeCrop,
                    startPlayingNow,
                    &err));
                nextSlots.push_back(std::move(slot));
            }
        }
    }

    for (size_t si = 0; si < app.playerSlots.size(); ++si) {
        if (!oldUsed[si] && app.playerSlots[si] && app.playerSlots[si]->player) {
            app.playerSlots[si]->player->Shutdown();
        }
    }
    app.playerSlots = std::move(nextSlots);

    ApplySlotAudioStates(app);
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
    if (app.controlHwnd) {
        ::KillTimer(app.controlHwnd, kGuiTrimTimerId);
    }
    if (app.bootSettlePending) {
        app.bootSettlePending = false;
        if (app.controlHwnd) {
            ::KillTimer(app.controlHwnd, kBootSettleTimerId);
            ::KillTimer(app.controlHwnd, kBootPriorityTimerId);
        }
        ::SetPriorityClass(::GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
        RebuildPlaybackTopology(app, false);
    }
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
            RebuildPlaybackTopology(app, false);
        }
        app.gui.SetNotice(L"Kh\u00f4ng t\u00ecm th\u1ea5y file video: " + item.name + L" (h\u00e3y th\u00eam l\u1ea1i ho\u1eb7c x\u00f3a th\u1ebb)");
        app.gui.Refresh();
        return;
    }

    if (app.monitors.empty()) {
        app.monitors = velodesk::DesktopHook::EnumerateMonitors();
    }

    app.missingWallpaperIds.erase(item.id);
    app.config.userPaused = false;

    bool updatePrimaryAndLock = true;
    if (app.config.multiMonitorMode == velodesk::MultiMonitorMode::PerMonitor &&
        app.selectedMonitorIndex < app.monitors.size()) {
        const auto& targetMon = app.monitors[app.selectedMonitorIndex];
        auto* binding = FindMonitorBindingMutable(app.config, targetMon.monitorKey);
        if (!binding) {
            app.config.monitorBindings.push_back(velodesk::MonitorWallpaperBinding{
                targetMon.monitorKey, item.id, item.videoPath, item.thumbPath, false});
        } else {
            binding->wallpaperId = item.id;
            binding->videoPath = item.videoPath;
            binding->thumbPath = item.thumbPath;
            binding->disabled = false;
        }
        updatePrimaryAndLock = targetMon.isPrimary || app.config.activeId.empty();
    }

    if (updatePrimaryAndLock) {
        app.activeFileMissing = false;
        app.config.activeId = item.id;
        app.config.activeVideoPath = item.videoPath;
        app.config.activeThumbPath = item.thumbPath;
        app.config.syncedLockWallpaperId.clear();
        app.config.cacheFormatVersion = velodesk::kCurrentCacheFormatVersion;
    }

    velodesk::ConfigManager::Save(app.config);
    RebuildPlaybackTopology(app, false);

    if (updatePrimaryAndLock) {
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
    }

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
    bool bindingRemoved = false;
    for (auto bIt = app.config.monitorBindings.begin(); bIt != app.config.monitorBindings.end();) {
        if (bIt->wallpaperId == id) {
            bIt = app.config.monitorBindings.erase(bIt);
            bindingRemoved = true;
        } else {
            ++bIt;
        }
    }
    app.config.library.erase(it);

    if (wasActive || bindingRemoved) {
        std::error_code ec;
        if (wasActive && !app.config.library.empty()) {
            auto nextValid = std::find_if(app.config.library.begin(), app.config.library.end(), [&](const auto& cand) {
                return !cand.videoPath.empty() && std::filesystem::exists(cand.videoPath, ec);
            });
            const auto& replacement =
                nextValid != app.config.library.end() ? *nextValid : app.config.library.front();
            app.config.activeId = replacement.id;
            app.config.activeVideoPath = replacement.videoPath;
            app.config.activeThumbPath = replacement.thumbPath;
            app.config.syncedLockWallpaperId.clear();
            app.activeFileMissing = !std::filesystem::exists(replacement.videoPath, ec);
            velodesk::ConfigManager::Save(app.config);
            RebuildPlaybackTopology(app, false);
            if (!app.activeFileMissing) {
                DispatchWallpaperApplyJob(
                    app,
                    replacement.id,
                    replacement.stillImagePath,
                    replacement.videoPath,
                    replacement.thumbPath,
                    app.config.syncLockScreen,
                    /*onlyIfLockTargetDiffers=*/false,
                    /*regenerateCache=*/true,
                    /*alwaysApplyDesktop=*/true,
                    /*userInitiated=*/false);
            }
        } else {
            if (wasActive) {
                app.config.activeId.clear();
                app.config.activeVideoPath.clear();
                app.config.activeThumbPath.clear();
                app.config.syncedLockWallpaperId.clear();
                app.activeFileMissing = false;
            }
            velodesk::ConfigManager::Save(app.config);
            RebuildPlaybackTopology(app, false);
        }
        if (!managedVideoToDelete.empty()) {
            std::filesystem::remove(managedVideoToDelete, ec);
        }
        app.gui.Refresh();
        return;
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
    app.tray.EnsureCreated(false);
    if (app.bootSettlePending) {
        return;
    }

    if (++app.monitorCheckTicks >= 4) {
        app.monitorCheckTicks = 0;
        if (velodesk::DesktopHook::HasMonitorLayoutChangedFast(app.monitors)) {
            RebuildPlaybackTopology(app, false);
            app.gui.Refresh();
        }
    }

    if (!app.surfaces.empty()) {
        bool geomChanged = false;
        const bool ok = app.desktopHook.EnsureAllAttachedAndSized(app.monitors, app.surfaces, geomChanged);
        if (!ok || geomChanged) {
            RebuildPlaybackTopology(app, false);
        }
    }

    const bool includeMaximized = app.config.pauseOnFullscreen && app.config.pauseOnMaximized;
    const velodesk::FullscreenEvaluation nextFs =
        (app.config.pauseOnFullscreen && !app.sessionLocked && !app.surfaces.empty())
            ? velodesk::DesktopHook::EvaluateFullscreen(app.surfaces, includeMaximized)
            : velodesk::FullscreenEvaluation{};

    const bool newFullscreen = nextFs.anyMonitorFullscreen;
    const bool fsEvalChanged =
        (nextFs.globalExclusiveFullscreen != app.lastFullscreen.globalExclusiveFullscreen) ||
        (nextFs.anyMonitorFullscreen != app.lastFullscreen.anyMonitorFullscreen) ||
        (nextFs.occludedMonitorKeys != app.lastFullscreen.occludedMonitorKeys);

    const bool newBattery =
        app.config.pauseOnBattery &&
        velodesk::DesktopHook::IsOnBatteryPower();

    if (fsEvalChanged || newFullscreen != app.fullscreenPaused || newBattery != app.batteryPaused) {
        app.lastFullscreen = nextFs;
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
    if (app->taskbarCreatedMsg != 0 && msg == app->taskbarCreatedMsg) {
        app->tray.EnsureCreated(/*forceReadd=*/true);
        return 0;
    }

    switch (msg) {
        case WM_TIMER:
            if (wParam == kAttachTimerId) {
                if (app->desktopHook.TryAttachAllToDesktop(app->surfaces)) {
                    ::KillTimer(hwnd, kAttachTimerId);
                    app->tray.EnsureCreated(false);
                    UpdateEffectivePlayback(*app);
                    app->gui.Refresh();
                } else if (++app->attachPollTicks == 40) {
                    // After 2s of 50ms polling, step down to 150ms if desktop shell isn't running.
                    ::SetTimer(hwnd, kAttachTimerId, 150, nullptr);
                }
            } else if (wParam == kHealthTimerId) {
                RunHealthAndPowerChecks(*app);
            } else if (wParam == kBootSettleTimerId) {
                ::KillTimer(hwnd, kBootSettleTimerId);
                if (app->bootSettlePending) {
                    app->bootSettlePending = false;
                    RebuildPlaybackTopology(*app, false);
                    app->gui.Refresh();
                }
            } else if (wParam == kBootPriorityTimerId) {
                ::KillTimer(hwnd, kBootPriorityTimerId);
                ::SetPriorityClass(::GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
            } else if (wParam == kGuiTrimTimerId) {
                ::KillTimer(hwnd, kGuiTrimTimerId);
                if (!app->gui.IsVisible()) {
                    velodesk::TrimProcessWorkingSet();
                }
            }
            return 0;

        case WM_DISPLAYCHANGE:
            RebuildPlaybackTopology(*app, false);
            app->gui.Refresh();
            return 0;

        case WM_WTSSESSION_CHANGE:
            if (app->config.pauseOnLock) {
                if (wParam == WTS_SESSION_LOCK) {
                    app->sessionLocked = true;
                    UpdateEffectivePlayback(*app);
                } else if (wParam == WTS_SESSION_UNLOCK) {
                    app->sessionLocked = false;
                    if (!app->surfaces.empty()) {
                        bool geomChanged = false;
                        if (!app->desktopHook.EnsureAllAttachedAndSized(app->monitors, app->surfaces, geomChanged) || geomChanged) {
                            RebuildPlaybackTopology(*app, false);
                        }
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
            ::KillTimer(hwnd, kBootSettleTimerId);
            ::KillTimer(hwnd, kBootPriorityTimerId);
            ::KillTimer(hwnd, kGuiTrimTimerId);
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
            for (auto& slot : app->playerSlots) {
                if (slot && slot->player) {
                    slot->player->Shutdown();
                }
            }
            app->playerSlots.clear();
            app->desktopHook.DestroyAllRenderWindows(app->surfaces);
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

    // Keep background autostart gently below normal priority for the first 10s so Explorer/boot stay responsive.
    ::SetPriorityClass(::GetCurrentProcess(), isAutostart ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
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

    app.taskbarCreatedMsg = ::RegisterWindowMessageW(L"TaskbarCreated");
    if (app.taskbarCreatedMsg != 0) {
        ::ChangeWindowMessageFilterEx(app.controlHwnd, app.taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);
    }
    ::ChangeWindowMessageFilterEx(app.controlHwnd, velodesk::WM_VELODESK_SHOW_GUI, MSGFLT_ALLOW, nullptr);
    ::WTSRegisterSessionNotification(app.controlHwnd, NOTIFY_FOR_THIS_SESSION);

    // 3. On interactive start, attach immediately; on boot autostart, let cached_first_frame.jpg
    //    hold 0ms static visual while Explorer/SSD settle for ~2s before spinning up hardware decode.
    if (!isAutostart) {
        RebuildPlaybackTopology(app, true);
    } else {
        app.monitors = velodesk::DesktopHook::EnumerateMonitors();
        app.bootSettlePending = true;
        const auto effProfile = velodesk::MediaEnginePlayer::ResolveEffectiveProfile(app.config.performanceProfile);
        const UINT settleMs = (effProfile == velodesk::PerformanceProfile::Eco)
            ? 3000u
            : (effProfile == velodesk::PerformanceProfile::Quality ? 1200u : 2000u);
        ::SetTimer(app.controlHwnd, kBootSettleTimerId, settleMs, nullptr);
        ::SetTimer(app.controlHwnd, kBootPriorityTimerId, kBootPriorityRestoreMs, nullptr);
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
        ApplySlotAudioStates(app);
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
    guiCbs.onCycleMultiMonitorMode = [&app]() {
        const int nextVal = (static_cast<int>(app.config.multiMonitorMode) + 1) % 4;
        app.config.multiMonitorMode = static_cast<velodesk::MultiMonitorMode>(nextVal);
        velodesk::ConfigManager::Save(app.config);
        RebuildPlaybackTopology(app, false);
        app.gui.Refresh();
    };
    guiCbs.onCyclePerformanceProfile = [&app]() {
        const int nextVal = (static_cast<int>(app.config.performanceProfile) + 1) % 4;
        app.config.performanceProfile = static_cast<velodesk::PerformanceProfile>(nextVal);
        velodesk::ConfigManager::Save(app.config);
        for (auto& slot : app.playerSlots) {
            if (slot && slot->player) {
                slot->player->SetPerformanceProfile(app.config.performanceProfile);
            }
        }
        app.gui.Refresh();
    };
    guiCbs.onSelectTargetMonitor = [&app](size_t monitorIndex) {
        if (monitorIndex < app.monitors.size()) {
            app.selectedMonitorIndex = monitorIndex;
            app.gui.Refresh();
        }
    };
    guiCbs.onToggleTargetMonitorEnabled = [&app](size_t monitorIndex) {
        if (monitorIndex >= app.monitors.size() || app.config.multiMonitorMode != velodesk::MultiMonitorMode::PerMonitor) {
            return;
        }
        const auto& targetMon = app.monitors[monitorIndex];
        auto* binding = FindMonitorBindingMutable(app.config, targetMon.monitorKey);
        if (!binding) {
            app.config.monitorBindings.push_back(velodesk::MonitorWallpaperBinding{
                targetMon.monitorKey, app.config.activeId, app.config.activeVideoPath, app.config.activeThumbPath, true});
        } else {
            binding->disabled = !binding->disabled;
        }
        velodesk::ConfigManager::Save(app.config);
        RebuildPlaybackTopology(app, false);
        app.gui.Refresh();
    };
    guiCbs.onToggleInstantBootService = [&app]() { ToggleInstantBootService(app); };
    guiCbs.onTogglePauseFullscreen = [&app]() {
        app.config.pauseOnFullscreen = !app.config.pauseOnFullscreen;
        velodesk::ConfigManager::Save(app.config);
        RunHealthAndPowerChecks(app);
    };
    guiCbs.onToggleFullscreenScope = [&app]() {
        app.config.fullscreenPauseScope =
            (app.config.fullscreenPauseScope == velodesk::FullscreenPauseScope::PerMonitor)
                ? velodesk::FullscreenPauseScope::AllMonitors
                : velodesk::FullscreenPauseScope::PerMonitor;
        velodesk::ConfigManager::Save(app.config);
        UpdateEffectivePlayback(app);
        app.gui.Refresh();
    };
    guiCbs.onTogglePauseMaximized = [&app]() {
        app.config.pauseOnMaximized = !app.config.pauseOnMaximized;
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
    guiCbs.onGuiHidden = [&app]() {
        if (app.controlHwnd) {
            ::SetTimer(app.controlHwnd, kGuiTrimTimerId, kGuiTrimDelayMs, nullptr);
        }
    };
    guiCbs.queryConfig = [&app]() { return app.config; };
    guiCbs.queryStatus = [&app]() {
        if (app.monitors.empty()) {
            app.monitors = velodesk::DesktopHook::EnumerateMonitors();
        }
        bool hasPrimary = false;
        for (const auto& m : app.monitors) {
            if (m.isPrimary) {
                hasPrimary = true;
                break;
            }
        }

        velodesk::RuntimeStatus st;
        st.hasActiveWallpaper = !app.config.activeVideoPath.empty() || !app.playerSlots.empty();
        st.activeFileMissing = app.activeFileMissing;
        st.mediaReady = AnySlotReady(app);
        st.mediaError = AnySlotError(app);
        st.userPaused = app.config.userPaused;
        st.fullscreenPaused = app.fullscreenPaused;
        st.batteryPaused = app.batteryPaused;
        st.sessionLocked = app.sessionLocked;
        st.muted = app.config.muted;
        st.volume = app.config.volume;
        st.fillModeCrop = app.config.fillModeCrop;
        st.pauseOnFullscreen = app.config.pauseOnFullscreen;
        st.fullscreenPauseScope = app.config.fullscreenPauseScope;
        st.pauseOnMaximized = app.config.pauseOnMaximized;
        st.pauseOnBattery = app.config.pauseOnBattery;
        st.syncLockScreen = app.config.syncLockScreen;
        st.serviceInstalled = app.serviceInstalled;
        st.multiMonitorMode = app.config.multiMonitorMode;
        st.performanceProfile = app.config.performanceProfile;
        st.effectivePerformanceProfile =
            velodesk::MediaEnginePlayer::ResolveEffectiveProfile(app.config.performanceProfile);
        st.selectedMonitorIndex = std::min(app.selectedMonitorIndex, app.monitors.empty() ? size_t{0} : app.monitors.size() - 1);

        st.monitors.reserve(app.monitors.size());
        for (size_t i = 0; i < app.monitors.size(); ++i) {
            ResolvedMonitorTarget resolved;
            ResolveMonitorTargetForConfig(app.config, app.monitors[i], hasPrimary, i, resolved);
            velodesk::MonitorUiInfo ui;
            ui.monitorKey = app.monitors[i].monitorKey;
            ui.friendlyLabel = app.monitors[i].friendlyLabel;
            ui.activeWallpaperId = resolved.wallpaperId;
            ui.isPrimary = app.monitors[i].isPrimary;
            ui.enabled = resolved.enabled;
            st.monitors.push_back(std::move(ui));
        }
        return st;
    };
    guiCbs.isWallpaperMissing = [&app](const std::wstring& id) {
        return app.missingWallpaperIds.find(id) != app.missingWallpaperIds.end();
    };

    app.gui.Initialize(hInstance, std::move(guiCbs));
    if (!isAutostart) {
        OpenControlGui(app);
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
