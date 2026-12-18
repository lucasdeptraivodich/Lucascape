#include "common/crash_guard.h"
#include "common/config_manager.h"

#include <crtdbg.h>
#include <shlobj.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <eh.h>
#include <exception>

namespace velodesk {
namespace {

constexpr ULONGLONG kMaxCrashLogBytes = 256ULL * 1024ULL;

SRWLOCK g_crashLogLock = SRWLOCK_INIT;
std::atomic<bool> g_enableAutoRecovery{false};
std::atomic<bool> g_alreadyRecovered{false};
std::atomic<bool> g_recoveryLaunched{false};
std::atomic<HANDLE> g_instanceMutex{nullptr};

wchar_t g_logPathBuf[MAX_PATH * 2]{};
wchar_t g_exePathBuf[MAX_PATH * 2]{};
wchar_t g_contextLabel[128]{};

void CopyTruncated(wchar_t* dst, size_t dstCount, const wchar_t* src) noexcept {
    if (!dst || dstCount == 0) {
        return;
    }
    if (!src) {
        dst[0] = L'\0';
        return;
    }
    size_t i = 0;
    for (; i + 1 < dstCount && src[i] != L'\0'; ++i) {
        dst[i] = src[i];
    }
    dst[i] = L'\0';
}

bool WriteDiagnosticEntryRaw(
    const wchar_t* logPath,
    const wchar_t* area,
    const wchar_t* detail,
    DWORD exceptionCode,
    const void* faultAddress) noexcept {

    if (!logPath || logPath[0] == L'\0') {
        return false;
    }

    ::AcquireSRWLockExclusive(&g_crashLogLock);

    // Ensure parent directory exists cleanly without throwing.
    wchar_t dirBuf[MAX_PATH * 2]{};
    CopyTruncated(dirBuf, ARRAYSIZE(dirBuf), logPath);
    if (wchar_t* slash = ::wcsrchr(dirBuf, L'\\')) {
        *slash = L'\0';
        if (dirBuf[0] != L'\0') {
            ::SHCreateDirectoryExW(nullptr, dirBuf, nullptr);
        }
    }

    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (::GetFileAttributesExW(logPath, GetFileExInfoStandard, &fad)) {
        const ULONGLONG size =
            (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | static_cast<ULONGLONG>(fad.nFileSizeLow);
        if (size >= kMaxCrashLogBytes) {
            wchar_t backupPath[MAX_PATH * 2]{};
            ::_snwprintf_s(backupPath, ARRAYSIZE(backupPath), _TRUNCATE, L"%s.1", logPath);
            ::MoveFileExW(logPath, backupPath, MOVEFILE_REPLACE_EXISTING);
        }
    }

    HANDLE file = ::CreateFileW(
        logPath,
        FILE_APPEND_DATA,
        FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr,
        OPEN_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);

    bool ok = false;
    if (file != INVALID_HANDLE_VALUE) {
        SYSTEMTIME st{};
        ::GetLocalTime(&st);

        const ULONGLONG baseAddr = reinterpret_cast<ULONGLONG>(::GetModuleHandleW(nullptr));
        const ULONGLONG faultVal = reinterpret_cast<ULONGLONG>(faultAddress);
        const ULONGLONG rva = (faultAddress && baseAddr && faultVal >= baseAddr) ? (faultVal - baseAddr) : 0ULL;

        wchar_t wideLine[1024]{};
        ::_snwprintf_s(
            wideLine,
            ARRAYSIZE(wideLine),
            _TRUNCATE,
            L"[%04u-%02u-%02u %02u:%02u:%02u.%03u] [%s] code=0x%08lX addr=0x%p rva=0x%llX ctx=%s | %s\r\n",
            st.wYear, st.wMonth, st.wDay,
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
            area ? area : L"UNKNOWN",
            exceptionCode,
            faultAddress,
            static_cast<unsigned long long>(rva),
            g_contextLabel[0] ? g_contextLabel : L"-",
            detail ? detail : L"-");

        char utf8Line[2048]{};
        const int utf8Bytes = ::WideCharToMultiByte(
            CP_UTF8, 0, wideLine, -1, utf8Line, static_cast<int>(sizeof(utf8Line)), nullptr, nullptr);
        if (utf8Bytes > 1) {
            DWORD written = 0;
            ok = ::WriteFile(file, utf8Line, static_cast<DWORD>(utf8Bytes - 1), &written, nullptr) != FALSE;
        }
        ::CloseHandle(file);
    }

    ::ReleaseSRWLockExclusive(&g_crashLogLock);
    return ok;
}

void TryLaunchRecoveryInstance() noexcept {
    if (!g_enableAutoRecovery.load(std::memory_order_acquire) ||
        g_alreadyRecovered.load(std::memory_order_acquire)) {
        return;
    }
    if (g_recoveryLaunched.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (g_exePathBuf[0] == L'\0') {
        return;
    }

    if (HANDLE mtx = g_instanceMutex.exchange(nullptr, std::memory_order_acq_rel)) {
        ::CloseHandle(mtx);
    }

    wchar_t cmdLine[MAX_PATH * 2 + 32]{};
    ::_snwprintf_s(cmdLine, ARRAYSIZE(cmdLine), _TRUNCATE, L"\"%s\" --recovered", g_exePathBuf);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (::CreateProcessW(
            g_exePathBuf,
            cmdLine,
            nullptr,
            nullptr,
            FALSE,
            0,
            nullptr,
            nullptr,
            &si,
            &pi)) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }
}

LONG WINAPI KinoWallUnhandledExceptionFilter(EXCEPTION_POINTERS* info) noexcept {
    const DWORD code = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionCode : 0;
    const void* addr = (info && info->ExceptionRecord) ? info->ExceptionRecord->ExceptionAddress : nullptr;
    WriteDiagnosticEntryRaw(g_logPathBuf, L"SEH_FATAL", L"Unhandled Windows exception", code, addr);
    TryLaunchRecoveryInstance();
    return EXCEPTION_EXECUTE_HANDLER;
}

void KinoWallTerminateHandler() noexcept {
    wchar_t detail[512] = L"std::terminate invoked";
    if (const std::exception_ptr ep = std::current_exception()) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::exception& ex) {
            wchar_t wideWhat[384]{};
            ::MultiByteToWideChar(CP_UTF8, 0, ex.what(), -1, wideWhat, static_cast<int>(ARRAYSIZE(wideWhat)));
            ::_snwprintf_s(detail, ARRAYSIZE(detail), _TRUNCATE, L"Uncaught std::exception: %s", wideWhat);
        } catch (...) {
            CopyTruncated(detail, ARRAYSIZE(detail), L"Uncaught non-std C++ exception");
        }
    }
    WriteDiagnosticEntryRaw(g_logPathBuf, L"CPP_TERMINATE", detail, 0, nullptr);
    TryLaunchRecoveryInstance();
    ::TerminateProcess(::GetCurrentProcess(), 1);
}

void KinoWallInvalidParamHandler(
    const wchar_t* expr,
    const wchar_t* func,
    const wchar_t* file,
    unsigned int line,
    uintptr_t /*reserved*/) noexcept {

    wchar_t detail[512]{};
    ::_snwprintf_s(
        detail,
        ARRAYSIZE(detail),
        _TRUNCATE,
        L"CRT invalid parameter in %s (%s:%u): %s",
        func ? func : L"?",
        file ? file : L"?",
        line,
        expr ? expr : L"?");
    WriteDiagnosticEntryRaw(g_logPathBuf, L"CRT_INVALID_PARAM", detail, 0, nullptr);
}

void KinoWallPurecallHandler() noexcept {
    WriteDiagnosticEntryRaw(g_logPathBuf, L"CRT_PURECALL", L"Pure virtual function call", 0, nullptr);
    TryLaunchRecoveryInstance();
    ::TerminateProcess(::GetCurrentProcess(), 1);
}

}  // namespace

void InstallProcessCrashGuards(const CrashGuardOptions& options) noexcept {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);

    g_enableAutoRecovery.store(options.enableAutoRecovery, std::memory_order_release);
    g_alreadyRecovered.store(options.alreadyRecovered, std::memory_order_release);
    if (options.instanceMutexToRelease) {
        g_instanceMutex.store(options.instanceMutexToRelease, std::memory_order_release);
    }

    ::GetModuleFileNameW(nullptr, g_exePathBuf, ARRAYSIZE(g_exePathBuf));

    if (!options.logFileOverride.empty()) {
        CopyTruncated(g_logPathBuf, ARRAYSIZE(g_logPathBuf), options.logFileOverride.c_str());
    } else {
        try {
            const std::filesystem::path logPath = ConfigManager::GetDataDir() / L"crash.log";
            CopyTruncated(g_logPathBuf, ARRAYSIZE(g_logPathBuf), logPath.c_str());
        } catch (...) {
            g_logPathBuf[0] = L'\0';
        }
    }

    ::SetUnhandledExceptionFilter(KinoWallUnhandledExceptionFilter);
    std::set_terminate(KinoWallTerminateHandler);
    ::_set_invalid_parameter_handler(KinoWallInvalidParamHandler);
    ::_set_purecall_handler(KinoWallPurecallHandler);
}

void SetCrashGuardInstanceMutex(HANDLE mutexHandle) noexcept {
    g_instanceMutex.store(mutexHandle, std::memory_order_release);
}

void SetCrashGuardActiveContext(const wchar_t* label) noexcept {
    CopyTruncated(g_contextLabel, ARRAYSIZE(g_contextLabel), label);
}

void LogNonFatalDiagnostic(const wchar_t* area, const wchar_t* detail) noexcept {
    if (g_logPathBuf[0] == L'\0') {
        try {
            const std::filesystem::path logPath = ConfigManager::GetDataDir() / L"crash.log";
            CopyTruncated(g_logPathBuf, ARRAYSIZE(g_logPathBuf), logPath.c_str());
        } catch (...) {
            return;
        }
    }
    WriteDiagnosticEntryRaw(g_logPathBuf, area, detail, 0, nullptr);
}

bool WriteCrashDiagnosticToPath(
    const std::filesystem::path& logPath,
    const wchar_t* area,
    const wchar_t* detail,
    DWORD exceptionCode,
    const void* faultAddress) noexcept {

    return WriteDiagnosticEntryRaw(logPath.c_str(), area, detail, exceptionCode, faultAddress);
}

bool InvokeWithSehGuard(
    void (*fn)(void*) noexcept,
    void* context,
    DWORD* outExceptionCode) noexcept {

    if (outExceptionCode) {
        *outExceptionCode = 0;
    }
    if (!fn) {
        return false;
    }
    __try {
        fn(context);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (outExceptionCode) {
            *outExceptionCode = ::GetExceptionCode();
        }
        return false;
    }
}

}  // namespace velodesk
