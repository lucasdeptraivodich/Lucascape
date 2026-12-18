#include "common/config_manager.h"
#include "common/crash_guard.h"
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
#include <exception>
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
    Recovered,
    WindowsService,
    InstallService,
    UninstallService
};

struct ImportBatchEntry {
    velodesk::WallpaperItem item;
    std::wstring stagedSourcePath;
};

struct ImportBatchResultPayload {
    std::vector<ImportBatchEntry> entries;
    std::wstring firstError;
};

struct MetadataBackfillEntry {
    std::wstring id;
    velodesk::WallpaperMediaMetadata meta;
};

struct MetadataBackfillResultPayload {
    std::vector<MetadataBackfillEntry> entries;
};

struct MediaPlayerSlot {
    std::wstring mediaPath;
    bool isStaticImage = false;
    std::vector<std::wstring> monitorKeys;
    std::unique_ptr<velodesk::MediaEnginePlayer> player;
};

struct KinoWallApp {
    HINSTANCE hInstance = nullptr;
    HWND controlHwnd = nullptr;
    UINT taskbarCreatedMsg = 0;

    velodesk::AppConfig config;
    velodesk::DesktopHook desktopHook;
    std::vector<velodesk::MonitorDescriptor> monitors;
    std::vector<velodesk::DesktopSurfaceInfo> surfaces;
    std::vector<std::unique_ptr<MediaPlayerSlot>> playerSlots;
    // -1 targets all connected monitors; 0..N-1 targets a specific monitor.
    int targetMonitorIndex = -1;

    velodesk::GuiWindow gui;
    velodesk::TrayIcon tray;

    bool activeFileMissing = false;
    bool fullscreenPaused = false;
    bool batteryPaused = false;
    bool sessionLocked = false;
    bool serviceInstalled = false;
    velodesk::ServiceRegistrationState serviceState = velodesk::ServiceRegistrationState::NotInstalled;
    bool serviceToggleBusy = false;
    bool bootSettlePending = false;
    bool topologyRebuilding = false;
    bool topologyRebuildQueued = false;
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
        if (::_wcsicmp(argv[i], L"--recovered") == 0) {
            mode = LaunchMode::Recovered;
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

[[nodiscard]] bool IsLivePhotoStillExt(const std::wstring& ext) noexcept {
    return ext == L".heic" || ext == L".jpg" || ext == L".jpeg";
}

[[nodiscard]] bool IsStillPhotoExt(const std::wstring& ext) noexcept {
    return IsLivePhotoStillExt(ext) ||
           ext == L".png" || ext == L".bmp" || ext == L".webp" ||
           ext == L".tif" || ext == L".tiff";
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
        if (velodesk::LowerFileExtension(candidate) == L".mov" &&
            ::_wcsicmp(candidate.stem().c_str(), targetStem.c_str()) == 0) {
            return candidate;
        }
    }
    return {};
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

const velodesk::WallpaperItem* FindLibraryItemConst(
    const velodesk::AppConfig& cfg,
    const std::wstring& id) noexcept {

    if (id.empty()) {
        return nullptr;
    }
    for (const auto& item : cfg.library) {
        if (item.id == id) {
            return &item;
        }
    }
    return nullptr;
}

struct ResolvedMonitorTarget {
    velodesk::MonitorDescriptor monitor;
    std::wstring wallpaperId;
    std::wstring mediaPath;
    bool isStaticImage = false;
    bool enabled = false;
};

void ResolveMonitorTargetForConfig(
    const velodesk::AppConfig& cfg,
    const velodesk::MonitorDescriptor& mon,
    ResolvedMonitorTarget& out) {

    out.monitor = mon;
    out.wallpaperId.clear();
    out.mediaPath.clear();
    out.isStaticImage = false;
    out.enabled = false;

    if (cfg.multiMonitorMode == velodesk::MultiMonitorMode::PerMonitor) {
        if (const auto* binding = FindMonitorBindingConst(cfg, mon.monitorKey)) {
            if (!binding->videoPath.empty()) {
                out.wallpaperId = binding->wallpaperId;
                out.mediaPath = binding->videoPath;
                out.isStaticImage = false;
                out.enabled = true;
                return;
            }
            if (const auto* item = FindLibraryItemConst(cfg, binding->wallpaperId)) {
                if (!item->PrimarySourcePath().empty()) {
                    out.wallpaperId = binding->wallpaperId;
                    out.mediaPath = item->PrimarySourcePath();
                    out.isStaticImage = item->IsStaticImage();
                    out.enabled = true;
                    return;
                }
            }
        }
    }

    if (!cfg.activeVideoPath.empty()) {
        out.wallpaperId = cfg.activeId;
        out.mediaPath = cfg.activeVideoPath;
        out.isStaticImage = false;
        out.enabled = true;
        return;
    }

    if (const auto* activeItem = FindLibraryItemConst(cfg, cfg.activeId)) {
        if (!activeItem->PrimarySourcePath().empty()) {
            out.wallpaperId = cfg.activeId;
            out.mediaPath = activeItem->PrimarySourcePath();
            out.isStaticImage = activeItem->IsStaticImage();
            out.enabled = true;
        }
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

[[nodiscard]] bool AnySlotReady(const KinoWallApp& app) noexcept {
    for (const auto& slot : app.playerSlots) {
        if (slot && slot->player && slot->player->IsReady()) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool AnySlotError(const KinoWallApp& app) noexcept {
    for (const auto& slot : app.playerSlots) {
        if (slot && slot->player && slot->player->HasError()) {
            return true;
        }
    }
    return false;
}

void UpdateEffectivePlayback(KinoWallApp& app) {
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
        app.batteryPaused ||
        app.sessionLocked ||
        pauseFullscreenGlobal;

    for (auto& slot : app.playerSlots) {
        if (!slot || !slot->player) {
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

void RefreshMissingCache(KinoWallApp& app) {
    app.missingWallpaperIds.clear();
    std::error_code ec;
    for (const auto& item : app.config.library) {
        const auto& srcPath = item.PrimarySourcePath();
        if (srcPath.empty() || !std::filesystem::exists(srcPath, ec)) {
            app.missingWallpaperIds.insert(item.id);
        }
    }
    std::wstring activeSrc = app.config.activeVideoPath;
    if (activeSrc.empty()) {
        if (const auto* activeItem = FindLibraryItemConst(app.config, app.config.activeId)) {
            activeSrc = activeItem->PrimarySourcePath();
        }
    }
    const bool hasActive = !activeSrc.empty();
    app.activeFileMissing = hasActive && !std::filesystem::exists(activeSrc, ec);
    if (app.activeFileMissing && !app.config.activeId.empty()) {
        app.missingWallpaperIds.insert(app.config.activeId);
    }
    for (const auto& binding : app.config.monitorBindings) {
        std::wstring bindSrc = binding.videoPath;
        if (bindSrc.empty()) {
            if (const auto* bItem = FindLibraryItemConst(app.config, binding.wallpaperId)) {
                bindSrc = bItem->PrimarySourcePath();
            }
        }
        if (!bindSrc.empty() && !std::filesystem::exists(bindSrc, ec) && !binding.wallpaperId.empty()) {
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

void RebuildPlaybackTopologyOnce(KinoWallApp& app) {
    app.monitors = velodesk::DesktopHook::EnumerateMonitors();
    size_t primaryIdx = 0;
    for (size_t i = 0; i < app.monitors.size(); ++i) {
        if (app.monitors[i].isPrimary) {
            primaryIdx = i;
            break;
        }
    }
    if (app.monitors.size() <= 1) {
        app.targetMonitorIndex = -1;
    } else if (app.targetMonitorIndex >= static_cast<int>(app.monitors.size())) {
        app.targetMonitorIndex = static_cast<int>(primaryIdx);
    }

    RefreshMissingCache(app);

    std::error_code ec;
    std::vector<ResolvedMonitorTarget> resolved;
    resolved.reserve(app.monitors.size());
    std::vector<velodesk::MonitorDescriptor> activeDescriptors;
    activeDescriptors.reserve(app.monitors.size());

    for (size_t i = 0; i < app.monitors.size(); ++i) {
        ResolvedMonitorTarget target;
        ResolveMonitorTargetForConfig(app.config, app.monitors[i], target);
        if (target.enabled && !target.mediaPath.empty() && std::filesystem::exists(target.mediaPath, ec)) {
            activeDescriptors.push_back(target.monitor);
            resolved.push_back(std::move(target));
        }
    }

    if (activeDescriptors.empty()) {
        if (app.controlHwnd) {
            ::KillTimer(app.controlHwnd, kAttachTimerId);
        }
        for (auto& slot : app.playerSlots) {
            if (slot && slot->player) {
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
        !app.fullscreenPaused &&
        !app.batteryPaused &&
        !app.sessionLocked;

    if (!attachedNow && app.controlHwnd) {
        app.attachPollTicks = 0;
        ::SetTimer(app.controlHwnd, kAttachTimerId, kAttachIntervalMs, nullptr);
    }

    // Group active outputs by (mediaPath, isStaticImage) so matching displays share 1 GPU resource/decoder.
    struct DesiredGroup {
        std::wstring mediaPath;
        bool isStaticImage = false;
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
            return g.isStaticImage == rt.isStaticImage && ::_wcsicmp(g.mediaPath.c_str(), rt.mediaPath.c_str()) == 0;
        });
        if (gIt == groups.end()) {
            DesiredGroup g;
            g.mediaPath = rt.mediaPath;
            g.isStaticImage = rt.isStaticImage;
            g.outputs.push_back(outDesc);
            g.monitorKeys.push_back(rt.monitor.monitorKey);
            groups.push_back(std::move(g));
        } else {
            gIt->outputs.push_back(outDesc);
            gIt->monitorKeys.push_back(rt.monitor.monitorKey);
        }
    }

    // Take ownership of existing slots locally so re-entrant WM_PAINT / queryStatus
    // calls during SyncOutputs/LoadSource never observe moved-from null slots in app.playerSlots.
    std::vector<std::unique_ptr<MediaPlayerSlot>> oldSlots = std::move(app.playerSlots);
    app.playerSlots.clear();

    std::vector<std::unique_ptr<MediaPlayerSlot>> nextSlots;
    nextSlots.resize(groups.size());
    std::vector<size_t> assignedOldIdx(groups.size(), oldSlots.size());
    std::vector<bool> oldUsed(oldSlots.size(), false);
    std::vector<bool> needLoadSource(groups.size(), false);

    // Pass 1a: Keep healthy slots already presenting the exact same mediaPath & mode.
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& grp = groups[gi];
        for (size_t si = 0; si < oldSlots.size(); ++si) {
            if (!oldUsed[si] && oldSlots[si] && oldSlots[si]->player &&
                !oldSlots[si]->player->HasError() &&
                oldSlots[si]->isStaticImage == grp.isStaticImage &&
                ::_wcsicmp(oldSlots[si]->mediaPath.c_str(), grp.mediaPath.c_str()) == 0) {
                oldUsed[si] = true;
                assignedOldIdx[gi] = si;
                break;
            }
        }
    }

    // Pass 1b: Reuse unclaimed healthy slots (preferring overlapping monitorKeys so SwapChains stay intact).
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        if (assignedOldIdx[gi] < oldSlots.size()) {
            continue;
        }
        size_t overlapCandidate = oldSlots.size();
        size_t fallbackCandidate = oldSlots.size();
        for (size_t si = 0; si < oldSlots.size(); ++si) {
            if (oldUsed[si] || !oldSlots[si] || !oldSlots[si]->player ||
                oldSlots[si]->player->HasError()) {
                continue;
            }
            if (fallbackCandidate == oldSlots.size()) {
                fallbackCandidate = si;
            }
            const auto& oldKeys = oldSlots[si]->monitorKeys;
            const bool sharesMonitor = std::any_of(
                groups[gi].monitorKeys.begin(), groups[gi].monitorKeys.end(),
                [&](const std::wstring& k) {
                    return std::find(oldKeys.begin(), oldKeys.end(), k) != oldKeys.end();
                });
            if (sharesMonitor) {
                overlapCandidate = si;
                break;
            }
        }
        const size_t chosen = overlapCandidate < oldSlots.size() ? overlapCandidate : fallbackCandidate;
        if (chosen < oldSlots.size()) {
            oldUsed[chosen] = true;
            assignedOldIdx[gi] = chosen;
            needLoadSource[gi] = true;
        }
    }

    // Pass 2: Release surplus slots & unneeded HWNDs BEFORE any SyncOutputs attaches a SwapChain.
    for (size_t si = 0; si < oldSlots.size(); ++si) {
        if (!oldUsed[si] && oldSlots[si] && oldSlots[si]->player) {
            oldSlots[si]->player->Shutdown();
        }
    }
    for (size_t gi = 0; gi < groups.size(); ++gi) {
        const size_t si = assignedOldIdx[gi];
        if (si >= oldSlots.size()) {
            continue;
        }
        std::vector<HWND> keepHwnds;
        keepHwnds.reserve(groups[gi].outputs.size());
        for (const auto& desc : groups[gi].outputs) {
            keepHwnds.push_back(desc.hwnd);
        }
        oldSlots[si]->player->ReleaseOutputsExcept(keepHwnds);
    }

    // Pass 3: Attach outputs & swap/load sources cleanly with zero HWND SwapChain collisions.
    auto applyGroupMedia = [&](velodesk::MediaEnginePlayer& player, const DesiredGroup& grp) -> bool {
        if (grp.isStaticImage) {
            return player.LoadStillImage(grp.mediaPath, app.config.fillModeCrop, &err);
        }
        return player.LoadSource(
            grp.mediaPath,
            app.config.fillModeCrop,
            startPlayingNow,
            &err);
    };

    for (size_t gi = 0; gi < groups.size(); ++gi) {
        const auto& grp = groups[gi];
        const size_t si = assignedOldIdx[gi];

        if (si < oldSlots.size()) {
            auto slot = std::move(oldSlots[si]);
            slot->mediaPath = grp.mediaPath;
            slot->isStaticImage = grp.isStaticImage;
            slot->monitorKeys = grp.monitorKeys;
            bool ok = slot->player->SyncOutputs(grp.outputs);
            if (ok && needLoadSource[gi]) {
                ok = applyGroupMedia(*slot->player, grp);
            }
            if (ok) {
                nextSlots[gi] = std::move(slot);
                continue;
            }
            slot->player->Shutdown();
        }

        auto slot = std::make_unique<MediaPlayerSlot>();
        slot->mediaPath = grp.mediaPath;
        slot->isStaticImage = grp.isStaticImage;
        slot->monitorKeys = grp.monitorKeys;
        slot->player = std::make_unique<velodesk::MediaEnginePlayer>();
        if (slot->player->Initialize(&err)) {
            if (slot->player->SyncOutputs(grp.outputs)) {
                static_cast<void>(applyGroupMedia(*slot->player, grp));
                nextSlots[gi] = std::move(slot);
            } else {
                slot->player->Shutdown();
            }
        }
    }

    nextSlots.erase(
        std::remove_if(nextSlots.begin(), nextSlots.end(), [](const auto& s) { return !s; }),
        nextSlots.end());
    app.playerSlots = std::move(nextSlots);

    UpdateEffectivePlayback(app);
}

void RebuildPlaybackTopology(KinoWallApp& app) {
    if (app.topologyRebuilding) {
        app.topologyRebuildQueued = true;
        return;
    }
    struct RebuildScopeGuard {
        bool& active;
        ~RebuildScopeGuard() { active = false; }
    };
    app.topologyRebuilding = true;
    RebuildScopeGuard guard{app.topologyRebuilding};
    do {
        app.topologyRebuildQueued = false;
        RebuildPlaybackTopologyOnce(app);
    } while (app.topologyRebuildQueued);
}

const velodesk::WallpaperItem* FindActiveLibraryItem(const KinoWallApp& app) noexcept {
    return FindLibraryItemConst(app.config, app.config.activeId);
}

[[nodiscard]] bool HasActiveSource(const KinoWallApp& app) noexcept {
    if (!app.config.activeVideoPath.empty()) {
        return true;
    }
    const auto* activeItem = FindActiveLibraryItem(app);
    return activeItem && !activeItem->PrimarySourcePath().empty();
}

void ApplyWallpaperItemMedia(KinoWallApp& app, const velodesk::WallpaperItem& item) {
    velodesk::WallpaperApplyRequest req;
    req.wallpaperId = item.id;
    req.stillImagePath = item.stillImagePath;
    req.videoPath = item.videoPath;
    req.fallbackThumbPath = item.thumbPath;
    req.cachedImagePath = velodesk::ConfigManager::GetCachedWallpaperPath().wstring();
    req.syncLockScreen = app.config.syncLockScreen;
    req.onlyIfLockTargetDiffers = false;
    req.regenerateCache = true;
    req.alwaysApplyDesktop = true;
    req.userInitiated = false;
    req.notifyHwnd = app.controlHwnd;
    velodesk::ApplyWallpaperFromSourceAsync(std::move(req));
}

void EnsureWallpaperCacheUpToDate(
    KinoWallApp& app,
    bool allowLockSync,
    bool forceRefresh = false,
    bool userInitiated = false) {

    if (!HasActiveSource(app) || app.activeFileMissing) {
        return;
    }

    const bool versionOutdated = (app.config.cacheFormatVersion < velodesk::kCurrentCacheFormatVersion);
    const bool needCache = forceRefresh || versionOutdated;
    const bool needLockCheck = allowLockSync && app.config.syncLockScreen;
    if (!needCache && !needLockCheck) {
        return;
    }

    const bool lockMatches =
        !needCache &&
        !app.config.activeId.empty() &&
        (app.config.syncedLockWallpaperId == app.config.activeId);

    const velodesk::WallpaperItem* activeItem = FindActiveLibraryItem(app);
    velodesk::WallpaperApplyRequest req;
    req.wallpaperId = app.config.activeId;
    req.stillImagePath = activeItem ? activeItem->stillImagePath : std::wstring{};
    req.videoPath = app.config.activeVideoPath;
    req.fallbackThumbPath = app.config.activeThumbPath;
    req.cachedImagePath = velodesk::ConfigManager::GetCachedWallpaperPath().wstring();
    req.syncLockScreen = needLockCheck;
    req.onlyIfLockTargetDiffers = lockMatches;
    req.regenerateCache = needCache;
    req.alwaysApplyDesktop = versionOutdated;
    req.userInitiated = userInitiated;
    req.notifyHwnd = app.controlHwnd;
    velodesk::ApplyWallpaperFromSourceAsync(std::move(req));

    if (versionOutdated && !needLockCheck) {
        app.config.cacheFormatVersion = velodesk::kCurrentCacheFormatVersion;
        velodesk::ConfigManager::Save(app.config);
    }
}

void OpenControlGui(KinoWallApp& app) {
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
        RebuildPlaybackTopology(app);
    }
    RefreshMissingCache(app);
    app.serviceState = velodesk::QueryKinoWallServiceState();
    app.serviceInstalled = (app.serviceState == velodesk::ServiceRegistrationState::Healthy);
    app.gui.Show();

    if (app.activeFileMissing) {
        app.gui.SetNotice(
            L"Kh\u00f4ng t\u00ecm th\u1ea5y t\u1ec7p h\u00ecnh n\u1ec1n \u0111ang ch\u1ecdn. H\u00e3y th\u00eam l\u1ea1i t\u1eeb th\u01b0 m\u1ee5c m\u1edbi ho\u1eb7c x\u00f3a th\u1ebb.");
        return;
    }

    EnsureWallpaperCacheUpToDate(app, /*allowLockSync=*/true);
}

void ActivateWallpaperItem(KinoWallApp& app, const velodesk::WallpaperItem& item, int targetMonitorIndex) {
    std::error_code ec;
    const std::wstring& srcPath = item.PrimarySourcePath();
    const bool mediaExists = !srcPath.empty() && std::filesystem::exists(srcPath, ec);
    if (!mediaExists) {
        app.missingWallpaperIds.insert(item.id);
        if (item.id == app.config.activeId || app.activeFileMissing) {
            app.activeFileMissing = true;
            RebuildPlaybackTopology(app);
        }
        app.gui.SetNotice(L"Kh\u00f4ng t\u00ecm th\u1ea5y t\u1ec7p h\u00ecnh n\u1ec1n: " + item.name + L" (h\u00e3y th\u00eam l\u1ea1i ho\u1eb7c x\u00f3a th\u1ebb)");
        app.gui.Refresh();
        return;
    }

    if (app.monitors.empty()) {
        app.monitors = velodesk::DesktopHook::EnumerateMonitors();
    }

    app.missingWallpaperIds.erase(item.id);
    app.config.userPaused = false;

    bool updatePrimaryAndLock = true;
    const size_t targetIdx = targetMonitorIndex >= 0 ? static_cast<size_t>(targetMonitorIndex) : SIZE_MAX;
    if (targetIdx < app.monitors.size() && app.monitors.size() >= 2) {
        if (app.config.multiMonitorMode != velodesk::MultiMonitorMode::PerMonitor &&
            !app.config.activeId.empty()) {
            // Snapshot current shared wallpaper to other monitors so switching to PerMonitor won't overwrite them.
            for (size_t i = 0; i < app.monitors.size(); ++i) {
                if (i == targetIdx) {
                    continue;
                }
                const auto& otherKey = app.monitors[i].monitorKey;
                if (auto* existing = FindMonitorBindingMutable(app.config, otherKey)) {
                    existing->wallpaperId = app.config.activeId;
                    existing->videoPath = app.config.activeVideoPath;
                    existing->thumbPath = app.config.activeThumbPath;
                } else {
                    app.config.monitorBindings.push_back(velodesk::MonitorWallpaperBinding{
                        otherKey, app.config.activeId, app.config.activeVideoPath, app.config.activeThumbPath});
                }
            }
        }
        app.config.multiMonitorMode = velodesk::MultiMonitorMode::PerMonitor;
        const auto& targetMon = app.monitors[targetIdx];
        auto* binding = FindMonitorBindingMutable(app.config, targetMon.monitorKey);
        if (!binding) {
            app.config.monitorBindings.push_back(velodesk::MonitorWallpaperBinding{
                targetMon.monitorKey, item.id, item.videoPath, item.thumbPath});
        } else {
            binding->wallpaperId = item.id;
            binding->videoPath = item.videoPath;
            binding->thumbPath = item.thumbPath;
        }
        updatePrimaryAndLock = targetMon.isPrimary || app.config.activeId.empty();
    } else {
        app.config.multiMonitorMode = velodesk::MultiMonitorMode::SyncAll;
        app.config.monitorBindings.clear();
        updatePrimaryAndLock = true;
    }

    if (updatePrimaryAndLock) {
        app.activeFileMissing = false;
        app.config.activeId = item.id;
        app.config.activeVideoPath = item.videoPath;
        app.config.activeThumbPath = item.thumbPath;
        app.config.syncedLockWallpaperId.clear();
        app.config.cacheFormatVersion = velodesk::kCurrentCacheFormatVersion;
        velodesk::SetCrashGuardActiveContext(item.id.c_str());
    }

    velodesk::ConfigManager::Save(app.config);
    RebuildPlaybackTopology(app);

    if (updatePrimaryAndLock) {
        ApplyWallpaperItemMedia(app, item);
    }

    app.gui.Refresh();
}

void ReleasePlayerSlotsForMedia(KinoWallApp& app, const std::wstring& mediaPath) {
    if (mediaPath.empty()) {
        return;
    }
    for (auto& slot : app.playerSlots) {
        if (slot && slot->player && ::_wcsicmp(slot->mediaPath.c_str(), mediaPath.c_str()) == 0) {
            slot->player->Shutdown();
            slot.reset();
        }
    }
    app.playerSlots.erase(
        std::remove_if(app.playerSlots.begin(), app.playerSlots.end(), [](const auto& s) { return !s; }),
        app.playerSlots.end());
}

void ProcessDroppedOrPickedInputs(KinoWallApp& app, const std::vector<std::wstring>& rawPaths) {
    if (rawPaths.empty()) {
        return;
    }

    app.gui.SetNotice(L"\u0110ang n\u1ea1p h\u00ecnh n\u1ec1n v\u00e0 t\u1ea1o \u1ea3nh xem tr\u01b0\u1edbc...");

    const std::filesystem::path libraryDir = velodesk::ConfigManager::GetLibraryDir();
    const std::filesystem::path mediaDir = velodesk::ConfigManager::GetMediaDir();
    HWND ctrlHwnd = app.controlHwnd;

    std::thread([rawPaths, libraryDir, mediaDir, ctrlHwnd]() {
        auto payload = std::make_unique<ImportBatchResultPayload>();
        try {
            // Prioritize still photos (.heic/.jpg/.jpeg) before videos (.mov/.mp4) so dropping a
            // Live Photo pair together preserves its LIVE metadata rather than treating .mov standalone.
            std::vector<std::filesystem::path> ordered;
            ordered.reserve(rawPaths.size());
            for (const auto& p : rawPaths) {
                ordered.emplace_back(p);
            }
            std::stable_sort(ordered.begin(), ordered.end(), [](const std::filesystem::path& a, const std::filesystem::path& b) {
                return IsStillPhotoExt(velodesk::LowerFileExtension(a)) && !IsStillPhotoExt(velodesk::LowerFileExtension(b));
            });

            std::unordered_set<std::wstring> batchResolvedIds;

            for (const auto& inputPath : ordered) {
                std::error_code ec;
                const std::filesystem::path absInput = std::filesystem::absolute(inputPath, ec);
                if (!std::filesystem::exists(absInput, ec) || std::filesystem::is_directory(absInput, ec)) {
                    continue;
                }

                const std::wstring ext = velodesk::LowerFileExtension(absInput);
                std::filesystem::path resolvedVideo;
                std::filesystem::path resolvedStill;
                bool isLivePhoto = false;

                if (IsVideoExt(ext)) {
                    resolvedVideo = absInput;
                } else if (IsStillPhotoExt(ext)) {
                    const std::filesystem::path pairedMov =
                        IsLivePhotoStillExt(ext) ? FindPairedMovInSameDir(absInput) : std::filesystem::path{};
                    if (!pairedMov.empty()) {
                        resolvedVideo = std::filesystem::absolute(pairedMov, ec);
                        resolvedStill = absInput;
                        isLivePhoto = true;
                    } else {
                        resolvedVideo.clear();
                        resolvedStill = absInput;
                        isLivePhoto = false;
                    }
                } else {
                    continue;
                }

                const std::filesystem::path& idSource = !resolvedVideo.empty() ? resolvedVideo : resolvedStill;
                const std::wstring id = velodesk::ConfigManager::MakeWallpaperId(idSource.wstring());
                if (!batchResolvedIds.insert(id).second) {
                    continue;
                }

                // Losslessly convert fragmented DASH MP4s (e.g. ftypdash / moof+mdat) into standard
                // non-fragmented MP4s inside %LocalAppData%\KinoWall\media\ so Windows Media Foundation
                // can extract frames and loop playback directly at 0ms boot.
                std::filesystem::path effectiveVideo = resolvedVideo;
                std::filesystem::path finalDefragVideo = resolvedVideo;
                std::wstring stagedSourcePath;
                if (!resolvedVideo.empty()) {
                    const std::wstring vExt = velodesk::LowerFileExtension(resolvedVideo);
                    if ((vExt == L".mp4" || vExt == L".mov" || vExt == L".m4v") &&
                        velodesk::IsFragmentedMp4(resolvedVideo.wstring())) {
                        const std::filesystem::path defragPath = mediaDir / (id + L".mp4");
                        const bool alreadyExists = std::filesystem::exists(defragPath, ec);
                        const std::filesystem::path writeTarget =
                            alreadyExists ? (mediaDir / (id + L".staged.mp4")) : defragPath;
                        std::wstring defragErr;
                        if (!velodesk::DefragmentMp4Lossless(resolvedVideo.wstring(), writeTarget.wstring(), &defragErr)) {
                            if (payload->firstError.empty()) {
                                payload->firstError = std::move(defragErr);
                            }
                            continue;
                        }
                        effectiveVideo = writeTarget;
                        finalDefragVideo = defragPath;
                        if (alreadyExists) {
                            stagedSourcePath = writeTarget.wstring();
                        }
                    }
                }

                const std::filesystem::path thumbPath = libraryDir / (id + L".jpg");
                std::wstring err;
                if (!velodesk::ExtractWallpaperPreviewToJpeg(
                        resolvedStill.wstring(), effectiveVideo.wstring(), thumbPath.wstring(), 320, 0.86f, &err)) {
                    if (!stagedSourcePath.empty()) {
                        ::DeleteFileW(stagedSourcePath.c_str());
                    }
                    if (payload->firstError.empty()) {
                        payload->firstError = std::move(err);
                    }
                    continue;
                }

                velodesk::WallpaperMediaMetadata meta;
                static_cast<void>(velodesk::ProbeWallpaperMetadata(
                    resolvedStill.wstring(), effectiveVideo.wstring(), meta));

                velodesk::WallpaperItem item;
                item.id = id;
                item.name = (!resolvedVideo.empty() ? resolvedVideo : resolvedStill).stem().wstring();
                item.videoPath = finalDefragVideo.wstring();
                item.stillImagePath = resolvedStill.wstring();
                item.thumbPath = thumbPath.wstring();
                item.isLivePhoto = isLivePhoto;
                item.width = meta.width;
                item.height = meta.height;
                item.fps = meta.fps;
                item.fileSizeBytes = meta.fileSizeBytes;
                payload->entries.push_back(ImportBatchEntry{std::move(item), std::move(stagedSourcePath)});
            }
        } catch (const std::exception& ex) {
            velodesk::LogNonFatalDiagnostic(L"IMPORT_THREAD", velodesk::Utf8ToWide(ex.what()).c_str());
            if (payload->firstError.empty()) {
                payload->firstError = velodesk::Utf8ToWide(ex.what());
            }
        } catch (...) {
            velodesk::LogNonFatalDiagnostic(L"IMPORT_THREAD", L"Unexpected exception during wallpaper import");
            if (payload->firstError.empty()) {
                payload->firstError = L"Unexpected exception during wallpaper import.";
            }
        }

        if (ctrlHwnd && ::IsWindow(ctrlHwnd)) {
            if (::PostMessageW(
                    ctrlHwnd,
                    velodesk::WM_KINOWALL_IMPORT_RESULT,
                    0,
                    reinterpret_cast<LPARAM>(payload.get()))) {
                payload.release();
            }
        }
    }).detach();
}

void DeleteWallpaperFromLibrary(KinoWallApp& app, const std::wstring& id) {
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
                const auto& p = cand.PrimarySourcePath();
                return !p.empty() && std::filesystem::exists(p, ec);
            });
            const auto& replacement =
                nextValid != app.config.library.end() ? *nextValid : app.config.library.front();
            app.config.activeId = replacement.id;
            app.config.activeVideoPath = replacement.videoPath;
            app.config.activeThumbPath = replacement.thumbPath;
            app.config.syncedLockWallpaperId.clear();
            const auto& replPath = replacement.PrimarySourcePath();
            app.activeFileMissing = replPath.empty() || !std::filesystem::exists(replPath, ec);
            velodesk::ConfigManager::Save(app.config);
            RebuildPlaybackTopology(app);
            if (!app.activeFileMissing) {
                ApplyWallpaperItemMedia(app, replacement);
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
            RebuildPlaybackTopology(app);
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

void ToggleInstantBootService(KinoWallApp& app) {
    if (app.serviceToggleBusy) {
        return;
    }

    const bool currentlyInstalled =
        (velodesk::QueryKinoWallServiceState() == velodesk::ServiceRegistrationState::Healthy);
    std::wstring err;

    if (IsProcessElevated()) {
        const bool ok = currentlyInstalled
            ? velodesk::UninstallKinoWallService(&err)
            : velodesk::InstallKinoWallService(&err);
        if (!ok && !err.empty()) {
            app.gui.SetNotice(err);
        }
        app.serviceState = velodesk::QueryKinoWallServiceState();
        app.serviceInstalled = (app.serviceState == velodesk::ServiceRegistrationState::Healthy);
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
            try {
                ::WaitForSingleObject(hProc, 15000);
                ::CloseHandle(hProc);
                if (ctrlHwnd && ::IsWindow(ctrlHwnd)) {
                    ::PostMessageW(ctrlHwnd, velodesk::WM_KINOWALL_SERVICE_TOGGLED, 0, 0);
                }
            } catch (...) {
                velodesk::LogNonFatalDiagnostic(L"SVC_TOGGLE_THREAD", L"Exception waiting for elevated service toggle");
            }
        }).detach();
    } else {
        app.serviceState = velodesk::QueryKinoWallServiceState();
        app.serviceInstalled = (app.serviceState == velodesk::ServiceRegistrationState::Healthy);
        app.gui.Refresh();
    }
}

void StartLegacyMetadataBackfill(KinoWallApp& app) {
    struct ProbeTarget {
        std::wstring id;
        std::wstring stillPath;
        std::wstring videoPath;
    };
    std::vector<ProbeTarget> pending;
    for (const auto& item : app.config.library) {
        if (item.width == 0 || item.fileSizeBytes == 0) {
            pending.push_back({item.id, item.stillImagePath, item.videoPath});
        }
    }
    if (pending.empty() || !app.controlHwnd) {
        return;
    }

    HWND ctrlHwnd = app.controlHwnd;
    std::thread([pending = std::move(pending), ctrlHwnd]() {
        try {
            auto payload = std::make_unique<MetadataBackfillResultPayload>();
            for (const auto& p : pending) {
                velodesk::WallpaperMediaMetadata meta;
                if (velodesk::ProbeWallpaperMetadata(p.stillPath, p.videoPath, meta)) {
                    payload->entries.push_back({p.id, meta});
                }
            }
            if (!payload->entries.empty() && ctrlHwnd && ::IsWindow(ctrlHwnd)) {
                if (::PostMessageW(
                        ctrlHwnd,
                        velodesk::WM_KINOWALL_METADATA_RESULT,
                        0,
                        reinterpret_cast<LPARAM>(payload.get()))) {
                    payload.release();
                }
            }
        } catch (const std::exception& ex) {
            velodesk::LogNonFatalDiagnostic(L"BACKFILL_THREAD", velodesk::Utf8ToWide(ex.what()).c_str());
        } catch (...) {
            velodesk::LogNonFatalDiagnostic(L"BACKFILL_THREAD", L"Unexpected exception in metadata backfill");
        }
    }).detach();
}

void RunHealthAndPowerChecks(KinoWallApp& app) {
    app.tray.EnsureCreated(false);
    if (app.bootSettlePending) {
        return;
    }

    if (++app.monitorCheckTicks >= 4) {
        app.monitorCheckTicks = 0;
        if (velodesk::DesktopHook::HasMonitorLayoutChangedFast(app.monitors)) {
            RebuildPlaybackTopology(app);
            app.gui.Refresh();
        }
    }

    if (!app.surfaces.empty()) {
        bool geomChanged = false;
        const bool ok = app.desktopHook.EnsureAllAttachedAndSized(app.monitors, app.surfaces, geomChanged);
        if (!ok || geomChanged) {
            RebuildPlaybackTopology(app);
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

LRESULT ControlWndProcImpl(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, KinoWallApp* app) {

    if (msg == velodesk::TrayIcon::kCallbackMessage) {
        app->tray.HandleMessage(wParam, lParam);
        return 0;
    }
    if (app->taskbarCreatedMsg != 0 && msg == app->taskbarCreatedMsg) {
        app->tray.EnsureCreated(/*forceReadd=*/true);
        if (!app->bootSettlePending && !app->surfaces.empty() &&
            app->desktopHook.TryAttachAllToDesktop(app->surfaces)) {
            for (auto& slot : app->playerSlots) {
                if (slot && slot->player) {
                    slot->player->RedrawIfStatic();
                }
            }
            UpdateEffectivePlayback(*app);
        }
        return 0;
    }

    switch (msg) {
        case WM_TIMER:
            if (wParam == kAttachTimerId) {
                if (app->desktopHook.TryAttachAllToDesktop(app->surfaces)) {
                    ::KillTimer(hwnd, kAttachTimerId);
                    app->tray.EnsureCreated(false);
                    for (auto& slot : app->playerSlots) {
                        if (slot && slot->player) {
                            slot->player->RedrawIfStatic();
                        }
                    }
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
                    RebuildPlaybackTopology(*app);
                    if (app->config.cacheFormatVersion < velodesk::kCurrentCacheFormatVersion) {
                        EnsureWallpaperCacheUpToDate(*app, /*allowLockSync=*/true);
                    }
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
            RebuildPlaybackTopology(*app);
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
                            RebuildPlaybackTopology(*app);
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

        case velodesk::WM_KINOWALL_SHOW_GUI:
            OpenControlGui(*app);
            return 1;

        case velodesk::WM_KINOWALL_LOCKSYNC_RESULT: {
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
                    const bool en = (app->config.language == velodesk::AppLanguage::English);
                    app->gui.SetNotice(
                        en ? L"First frame synced to Windows Lock Screen!"
                           : L"\u0110\u00e3 \u0111\u1ed3ng b\u1ed9 khung h\u00ecnh \u0111\u1ea7u l\u00ean m\u00e0n h\u00ecnh kh\u00f3a!");
                }
            } else if (!result->error.empty()) {
                const bool en = (app->config.language == velodesk::AppLanguage::English);
                app->gui.SetNotice(
                    (en ? L"Lock screen sync failed: " : L"L\u1ed7i \u0111\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a: ") +
                    result->error);
            }
            return 0;
        }

        case velodesk::WM_KINOWALL_IMPORT_RESULT: {
            std::unique_ptr<ImportBatchResultPayload> result(
                reinterpret_cast<ImportBatchResultPayload*>(lParam));
            if (!result) {
                return 0;
            }
            velodesk::WallpaperItem lastImportedItem;
            bool hasLastImported = false;
            size_t overwroteCount = 0;
            std::wstring lastOverwroteName;

            for (auto& entry : result->entries) {
                velodesk::WallpaperItem item = std::move(entry.item);
                const size_t matchIdx =
                    velodesk::ConfigManager::FindMatchingLibraryItemIndex(app->config.library, item);

                if (matchIdx < app->config.library.size()) {
                    const velodesk::WallpaperItem oldItem = app->config.library[matchIdx];
                    const std::wstring oldPrimary = oldItem.PrimarySourcePath();

                    // Release any open decoder/player holding the old or target path before swapping files.
                    ReleasePlayerSlotsForMedia(*app, oldPrimary);
                    ReleasePlayerSlotsForMedia(*app, item.PrimarySourcePath());
                    ReleasePlayerSlotsForMedia(*app, item.videoPath);

                    if (!entry.stagedSourcePath.empty()) {
                        if (!::MoveFileExW(
                                entry.stagedSourcePath.c_str(),
                                item.videoPath.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                            ::DeleteFileW(entry.stagedSourcePath.c_str());
                            if (result->firstError.empty()) {
                                result->firstError =
                                    L"MoveFileExW failed: " + velodesk::FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
                            }
                            continue;
                        }
                    }

                    std::error_code ec;
                    if (!oldItem.thumbPath.empty() &&
                        ::_wcsicmp(oldItem.thumbPath.c_str(), item.thumbPath.c_str()) != 0) {
                        std::filesystem::remove(oldItem.thumbPath, ec);
                    }
                    if (!oldItem.videoPath.empty() &&
                        velodesk::ConfigManager::IsPathInsideMediaDir(oldItem.videoPath) &&
                        ::_wcsicmp(oldItem.videoPath.c_str(), item.videoPath.c_str()) != 0) {
                        std::filesystem::remove(oldItem.videoPath, ec);
                    }

                    for (auto& binding : app->config.monitorBindings) {
                        if (binding.wallpaperId == oldItem.id) {
                            binding.wallpaperId = item.id;
                            binding.videoPath = item.videoPath;
                            binding.thumbPath = item.thumbPath;
                        }
                    }
                    if (app->config.activeId == oldItem.id) {
                        app->config.activeId = item.id;
                        app->config.activeVideoPath = item.videoPath;
                        app->config.activeThumbPath = item.thumbPath;
                        app->config.syncedLockWallpaperId.clear();
                    }

                    app->missingWallpaperIds.erase(oldItem.id);
                    app->missingWallpaperIds.erase(item.id);
                    app->gui.InvalidateThumbnail(oldItem.id);
                    app->gui.InvalidateThumbnail(item.id);

                    item.favorite = oldItem.favorite;
                    item.dominantColorRgb = 0;
                    app->config.library[matchIdx] = item;
                    ++overwroteCount;
                    lastOverwroteName = item.name;
                } else {
                    if (!entry.stagedSourcePath.empty()) {
                        ReleasePlayerSlotsForMedia(*app, item.videoPath);
                        if (!::MoveFileExW(
                                entry.stagedSourcePath.c_str(),
                                item.videoPath.c_str(),
                                MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                            ::DeleteFileW(entry.stagedSourcePath.c_str());
                            continue;
                        }
                    }
                    app->missingWallpaperIds.erase(item.id);
                    app->gui.InvalidateThumbnail(item.id);
                    app->config.library.insert(app->config.library.begin(), item);
                }

                lastImportedItem = std::move(item);
                hasLastImported = true;
            }

            if (hasLastImported) {
                ActivateWallpaperItem(*app, lastImportedItem, app->targetMonitorIndex);
                if (overwroteCount > 0) {
                    const bool en = (app->config.language == velodesk::AppLanguage::English);
                    if (overwroteCount == 1) {
                        app->gui.SetNotice(
                            (en ? L"Updated existing wallpaper: " : L"\u0110\u00e3 ghi \u0111\u00e8 h\u00ecnh n\u1ec1n c\u0169: ") +
                            lastOverwroteName);
                    } else {
                        app->gui.SetNotice(
                            en ? L"Updated existing wallpapers in library."
                               : L"\u0110\u00e3 ghi \u0111\u00e8 c\u00e1c h\u00ecnh n\u1ec1n tr\u00f9ng trong th\u01b0 vi\u1ec7n.");
                    }
                } else {
                    app->gui.ClearNotice();
                }
            } else if (!result->firstError.empty()) {
                const bool en = (app->config.language == velodesk::AppLanguage::English);
                app->gui.SetNotice(
                    (en ? L"Unable to read wallpaper file: " : L"Kh\u00f4ng th\u1ec3 \u0111\u1ecdc t\u1ec7p h\u00ecnh n\u1ec1n: ") +
                    result->firstError);
            }
            velodesk::TrimProcessWorkingSet();
            return 0;
        }

        case velodesk::WM_KINOWALL_METADATA_RESULT: {
            std::unique_ptr<MetadataBackfillResultPayload> result(
                reinterpret_cast<MetadataBackfillResultPayload*>(lParam));
            if (!result) {
                return 0;
            }
            bool dirty = false;
            for (const auto& entry : result->entries) {
                auto it = std::find_if(app->config.library.begin(), app->config.library.end(), [&](const auto& item) {
                    return item.id == entry.id;
                });
                if (it != app->config.library.end()) {
                    it->width = entry.meta.width;
                    it->height = entry.meta.height;
                    it->fps = entry.meta.fps;
                    it->fileSizeBytes = entry.meta.fileSizeBytes;
                    dirty = true;
                }
            }
            if (dirty) {
                velodesk::ConfigManager::Save(app->config);
                app->gui.Refresh();
            }
            return 0;
        }

        case velodesk::WM_KINOWALL_SERVICE_TOGGLED:
            app->serviceToggleBusy = false;
            app->serviceState = velodesk::QueryKinoWallServiceState();
            app->serviceInstalled = (app->serviceState == velodesk::ServiceRegistrationState::Healthy);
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
                       velodesk::WM_KINOWALL_LOCKSYNC_RESULT,
                       velodesk::WM_KINOWALL_LOCKSYNC_RESULT,
                       PM_REMOVE)) {
                delete reinterpret_cast<velodesk::LockSyncResultPayload*>(drainMsg.lParam);
            }
            while (::PeekMessageW(
                       &drainMsg,
                       hwnd,
                       velodesk::WM_KINOWALL_IMPORT_RESULT,
                       velodesk::WM_KINOWALL_IMPORT_RESULT,
                       PM_REMOVE)) {
                delete reinterpret_cast<ImportBatchResultPayload*>(drainMsg.lParam);
            }
            while (::PeekMessageW(
                       &drainMsg,
                       hwnd,
                       velodesk::WM_KINOWALL_METADATA_RESULT,
                       velodesk::WM_KINOWALL_METADATA_RESULT,
                       PM_REMOVE)) {
                delete reinterpret_cast<MetadataBackfillResultPayload*>(drainMsg.lParam);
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

LRESULT CALLBACK ControlWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* app = reinterpret_cast<KinoWallApp*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        app = static_cast<KinoWallApp*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(app));
        return TRUE;
    }
    if (!app) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    try {
        return ControlWndProcImpl(hwnd, msg, wParam, lParam, app);
    } catch (const std::exception& ex) {
        velodesk::LogNonFatalDiagnostic(L"CTRL_WNDPROC", velodesk::Utf8ToWide(ex.what()).c_str());
    } catch (...) {
        velodesk::LogNonFatalDiagnostic(L"CTRL_WNDPROC", L"Unhandled C++ exception inside ControlWndProc");
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/, PWSTR /*lpCmdLine*/, int /*nCmdShow*/) {
    // 1. Unified single-binary entry dispatch + crash guards.
    const LaunchMode mode = ParseLaunchMode();
    if (mode == LaunchMode::WindowsService) {
        velodesk::InstallProcessCrashGuards({/*enableAutoRecovery=*/false, false, nullptr, {}});
        return velodesk::RunAsWindowsService();
    }
    if (mode == LaunchMode::InstallService) {
        return velodesk::InstallKinoWallService() ? 0 : 1;
    }
    if (mode == LaunchMode::UninstallService) {
        return velodesk::UninstallKinoWallService() ? 0 : 1;
    }

    const bool isAutostart = (mode == LaunchMode::AutostartBackground);
    const bool isRecovered = (mode == LaunchMode::Recovered);
    velodesk::InstallProcessCrashGuards({
        /*enableAutoRecovery=*/!isRecovered,
        /*alreadyRecovered=*/isRecovered,
        nullptr,
        {}});

    // Keep background autostart gently below normal priority for the first 10s so Explorer/boot stay responsive.
    ::SetPriorityClass(::GetCurrentProcess(), isAutostart ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
    EnablePerMonitorDpiAwareness();

    // 2. Global single-instance guard (briefly wait if restarting right after a crash).
    HANDLE instanceMutex = nullptr;
    for (int attempt = 0; attempt < (isRecovered ? 15 : 1); ++attempt) {
        instanceMutex = ::CreateMutexW(nullptr, FALSE, velodesk::kSingleInstanceMutex);
        if (!instanceMutex || ::GetLastError() != ERROR_ALREADY_EXISTS) {
            break;
        }
        if (!isRecovered) {
            break;
        }
        ::CloseHandle(instanceMutex);
        instanceMutex = nullptr;
        ::Sleep(100);
    }
    if (instanceMutex && ::GetLastError() == ERROR_ALREADY_EXISTS) {
        if (!isAutostart && !isRecovered) {
            if (HWND existingCtrl = ::FindWindowW(velodesk::kControlWindowClass, nullptr)) {
                ::AllowSetForegroundWindow(ASFW_ANY);
                ::PostMessageW(existingCtrl, velodesk::WM_KINOWALL_SHOW_GUI, 0, 0);
            }
        }
        ::CloseHandle(instanceMutex);
        return 0;
    }
    velodesk::SetCrashGuardInstanceMutex(instanceMutex);

    velodesk::ComInitializer comInit(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    if (!comInit || FAILED(::MFStartup(MF_VERSION, MFSTARTUP_LITE))) {
        if (instanceMutex) ::CloseHandle(instanceMutex);
        return 1;
    }

    KinoWallApp app;
    app.hInstance = hInstance;
    velodesk::ConfigManager::Load(app.config);
    app.config.muted = true;
    app.config.userPaused = false;
    velodesk::SetCrashGuardActiveContext(app.config.activeId.c_str());
    app.targetMonitorIndex = (app.config.multiMonitorMode == velodesk::MultiMonitorMode::PerMonitor) ? 0 : -1;
    app.serviceState = velodesk::QueryKinoWallServiceState();
    app.serviceInstalled = (app.serviceState == velodesk::ServiceRegistrationState::Healthy);

    WNDCLASSEXW ctrlWc{};
    ctrlWc.cbSize = sizeof(ctrlWc);
    ctrlWc.lpfnWndProc = ControlWndProc;
    ctrlWc.hInstance = hInstance;
    ctrlWc.lpszClassName = velodesk::kControlWindowClass;
    ::RegisterClassExW(&ctrlWc);

    app.controlHwnd = ::CreateWindowExW(
        WS_EX_TOOLWINDOW,
        velodesk::kControlWindowClass,
        L"KinoWallControl",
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
    ::ChangeWindowMessageFilterEx(app.controlHwnd, velodesk::WM_KINOWALL_SHOW_GUI, MSGFLT_ALLOW, nullptr);
    ::WTSRegisterSessionNotification(app.controlHwnd, NOTIFY_FOR_THIS_SESSION);

    // 3. On interactive start, attach immediately; on boot autostart, let cached_first_frame.jpg
    //    hold 0ms static visual while Explorer/SSD settle for ~2s before spinning up hardware decode.
    if (!isAutostart) {
        RebuildPlaybackTopology(app);
    } else {
        app.monitors = velodesk::DesktopHook::EnumerateMonitors();
        app.bootSettlePending = true;
        constexpr UINT kBootSettleMs = 1800u;
        ::SetTimer(app.controlHwnd, kBootSettleTimerId, kBootSettleMs, nullptr);
        ::SetTimer(app.controlHwnd, kBootPriorityTimerId, kBootPriorityRestoreMs, nullptr);
    }

    velodesk::TrayCallbacks trayCbs;
    trayCbs.onOpenGui = [&app]() { OpenControlGui(app); };
    trayCbs.onExitApp = [&app]() { ::DestroyWindow(app.controlHwnd); };
    trayCbs.queryEnglish = [&app]() { return app.config.language == velodesk::AppLanguage::English; };
    app.tray.Create(app.controlHwnd, hInstance, std::move(trayCbs));

    velodesk::GuiCallbacks guiCbs;
    guiCbs.onAddInputs = [&app](const std::vector<std::wstring>& paths) { ProcessDroppedOrPickedInputs(app, paths); };
    guiCbs.onAssignWallpaper = [&app](const std::wstring& id, int targetMonitorIndex) {
        auto it = std::find_if(app.config.library.begin(), app.config.library.end(), [&](const auto& item) {
            return item.id == id;
        });
        if (it != app.config.library.end()) {
            app.gui.ClearNotice();
            ActivateWallpaperItem(app, *it, targetMonitorIndex);
        }
    };
    guiCbs.onDeleteWallpaper = [&app](const std::wstring& id) { DeleteWallpaperFromLibrary(app, id); };
    guiCbs.onSelectTargetMonitor = [&app](int monitorIndex) {
        if (monitorIndex < 0 || app.monitors.size() <= 1) {
            app.targetMonitorIndex = -1;
        } else if (static_cast<size_t>(monitorIndex) < app.monitors.size()) {
            app.targetMonitorIndex = monitorIndex;
        } else {
            return;
        }
        app.gui.Refresh();
    };
    guiCbs.onToggleFillModeCrop = [&app]() {
        app.config.fillModeCrop = !app.config.fillModeCrop;
        velodesk::ConfigManager::Save(app.config);
        for (const auto& slot : app.playerSlots) {
            if (slot && slot->player) {
                slot->player->SetFillModeCrop(app.config.fillModeCrop);
            }
        }
        app.gui.Refresh();
    };
    guiCbs.onSetLanguage = [&app](velodesk::AppLanguage lang) {
        if (app.config.language != lang) {
            app.config.language = lang;
            velodesk::ConfigManager::Save(app.config);
            app.gui.Refresh();
        }
    };
    guiCbs.onToggleDynamicAccent = [&app]() {
        app.config.dynamicAccent = !app.config.dynamicAccent;
        velodesk::ConfigManager::Save(app.config);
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
        const bool en = (app.config.language == velodesk::AppLanguage::English);
        if (app.activeFileMissing) {
            app.gui.SetNotice(en
                ? L"Active wallpaper file missing for lock screen sync."
                : L"Kh\u00f4ng t\u00ecm th\u1ea5y t\u1ec7p \u1ea3nh/video \u0111\u1ec3 \u0111\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a.");
            return;
        }
        if (HasActiveSource(app)) {
            app.gui.SetNotice(en
                ? L"Syncing wallpaper preview to Windows Lock Screen..."
                : L"\u0110ang \u0111\u1ed3ng b\u1ed9 khung h\u00ecnh l\u00ean m\u00e0n h\u00ecnh kh\u00f3a...");
            EnsureWallpaperCacheUpToDate(app, /*allowLockSync=*/true, /*forceRefresh=*/true, /*userInitiated=*/true);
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

        velodesk::RuntimeStatus st;
        st.hasActiveWallpaper = HasActiveSource(app) || !app.playerSlots.empty();
        st.activeFileMissing = app.activeFileMissing;
        st.mediaReady = AnySlotReady(app);
        st.mediaError = AnySlotError(app);
        st.fullscreenPaused = app.fullscreenPaused;
        st.batteryPaused = app.batteryPaused;
        st.sessionLocked = app.sessionLocked;
        st.pauseOnFullscreen = app.config.pauseOnFullscreen;
        st.fullscreenPauseScope = app.config.fullscreenPauseScope;
        st.pauseOnMaximized = app.config.pauseOnMaximized;
        st.pauseOnBattery = app.config.pauseOnBattery;
        st.syncLockScreen = app.config.syncLockScreen;
        st.serviceInstalled = app.serviceInstalled;
        st.serviceState = app.serviceState;
        st.targetMonitorIndex =
            app.monitors.size() <= 1
                ? -1
                : std::min(app.targetMonitorIndex, static_cast<int>(app.monitors.size()) - 1);

        st.monitors.reserve(app.monitors.size());
        for (size_t i = 0; i < app.monitors.size(); ++i) {
            ResolvedMonitorTarget resolved;
            ResolveMonitorTargetForConfig(app.config, app.monitors[i], resolved);
            velodesk::MonitorUiInfo ui;
            ui.monitorKey = app.monitors[i].monitorKey;
            ui.friendlyLabel = app.monitors[i].friendlyLabel;
            ui.activeWallpaperId = resolved.wallpaperId;
            ui.isPrimary = app.monitors[i].isPrimary;
            st.monitors.push_back(std::move(ui));
        }
        return st;
    };
    guiCbs.isWallpaperMissing = [&app](const std::wstring& id) {
        return app.missingWallpaperIds.find(id) != app.missingWallpaperIds.end();
    };

    app.gui.Initialize(hInstance, std::move(guiCbs));
    StartLegacyMetadataBackfill(app);
    if (!isAutostart) {
        OpenControlGui(app);
        if (isRecovered) {
            const bool en = (app.config.language == velodesk::AppLanguage::English);
            app.gui.SetNotice(en
                ? L"KinoWall recovered automatically after an unexpected error (see crash.log)."
                : L"KinoWall v\u1eeba t\u1ef1 \u0111\u1ed9ng ph\u1ee5c h\u1ed3i sau s\u1ef1 c\u1ed1 (chi ti\u1ebft t\u1ea1i crash.log).");
        }
    }

    ::SetTimer(app.controlHwnd, kHealthTimerId, kHealthIntervalMs, nullptr);

    MSG msg{};
    while (::GetMessageW(&msg, nullptr, 0, 0) > 0) {
        try {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
        } catch (const std::exception& ex) {
            velodesk::LogNonFatalDiagnostic(L"MSG_LOOP", velodesk::Utf8ToWide(ex.what()).c_str());
        } catch (...) {
            velodesk::LogNonFatalDiagnostic(L"MSG_LOOP", L"Unhandled C++ exception in main message loop");
        }
    }

    velodesk::SetCrashGuardInstanceMutex(nullptr);

    ::MFShutdown();
    if (instanceMutex) {
        ::CloseHandle(instanceMutex);
    }
    return static_cast<int>(msg.wParam);
}
