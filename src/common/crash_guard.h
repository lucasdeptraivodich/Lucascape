#pragma once

#include <windows.h>

#include <filesystem>

namespace velodesk {

struct CrashGuardOptions {
    bool enableAutoRecovery = false;
    bool alreadyRecovered = false;
    HANDLE instanceMutexToRelease = nullptr;
    std::filesystem::path logFileOverride;
};

/**
 * @brief Installs process-wide SEH, terminate, invalid-parameter, and purecall crash guards.
 */
void InstallProcessCrashGuards(const CrashGuardOptions& options) noexcept;

/**
 * @brief Updates the single-instance mutex handle released prior to --recovered relaunch.
 */
void SetCrashGuardInstanceMutex(HANDLE mutexHandle) noexcept;

/**
 * @brief Updates a lock-free fixed context label (e.g. active wallpaper id) written to crash logs.
 */
void SetCrashGuardActiveContext(const wchar_t* label) noexcept;

/**
 * @brief Appends a non-fatal diagnostic line to the active crash log (or default crash.log).
 */
void LogNonFatalDiagnostic(const wchar_t* area, const wchar_t* detail) noexcept;

/**
 * @brief Appends a diagnostic entry explicitly to the supplied log file path (useful for isolated tests).
 */
bool WriteCrashDiagnosticToPath(
    const std::filesystem::path& logPath,
    const wchar_t* area,
    const wchar_t* detail,
    DWORD exceptionCode = 0,
    const void* faultAddress = nullptr) noexcept;

/**
 * @brief Executes fn(context) under a Win32 SEH __try/__except boundary so hardware/codec faults
 *        in external Media Foundation or WIC DLLs do not crash the process.
 */
[[nodiscard]] bool InvokeWithSehGuard(
    void (*fn)(void*) noexcept,
    void* context,
    DWORD* outExceptionCode = nullptr) noexcept;

template <typename Fn>
[[nodiscard]] bool RunWithSehGuard(Fn&& fn, DWORD* outExceptionCode = nullptr) noexcept {
    struct TrivialCtx {
        Fn* callable;
    };
    TrivialCtx ctx{&fn};
    return InvokeWithSehGuard(
        [](void* raw) noexcept {
            (*static_cast<TrivialCtx*>(raw)->callable)();
        },
        &ctx,
        outExceptionCode);
}

}  // namespace velodesk
