#include "service/service_main.h"
#include "common/win_helpers.h"

#include <userenv.h>
#include <winsvc.h>
#include <wtsapi32.h>

#include <cwchar>
#include <deque>
#include <filesystem>
#include <mutex>
#include <string>
#include <vector>

namespace velodesk {
namespace {

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_serviceStatus{};
HANDLE g_stopEvent = nullptr;
HANDLE g_workEvent = nullptr;

std::mutex g_queueMutex;
std::deque<DWORD> g_pendingSessions;

void ReportServiceStatus(DWORD currentState, DWORD win32ExitCode = NO_ERROR, DWORD waitHintMs = 0) noexcept {
    static DWORD checkPoint = 1;

    g_serviceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_serviceStatus.dwCurrentState = currentState;
    g_serviceStatus.dwWin32ExitCode = win32ExitCode;
    g_serviceStatus.dwWaitHint = waitHintMs;

    if (currentState == SERVICE_START_PENDING) {
        g_serviceStatus.dwControlsAccepted = 0;
    } else {
        g_serviceStatus.dwControlsAccepted =
            SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    }

    if (currentState == SERVICE_RUNNING || currentState == SERVICE_STOPPED) {
        g_serviceStatus.dwCheckPoint = 0;
    } else {
        g_serviceStatus.dwCheckPoint = checkPoint++;
    }

    if (g_statusHandle) {
        ::SetServiceStatus(g_statusHandle, &g_serviceStatus);
    }
}

[[nodiscard]] bool IsProcessRunningInSession(const wchar_t* exeName, DWORD targetSessionId) noexcept {
    PWTS_PROCESS_INFOW procs = nullptr;
    DWORD count = 0;
    if (!::WTSEnumerateProcessesW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &procs, &count) || !procs) {
        return false;
    }

    bool found = false;
    for (DWORD i = 0; i < count; ++i) {
        if (procs[i].SessionId == targetSessionId && procs[i].pProcessName != nullptr &&
            ::_wcsicmp(procs[i].pProcessName, exeName) == 0) {
            found = true;
            break;
        }
    }

    ::WTSFreeMemory(procs);
    return found;
}

void QueueSessionLaunch(DWORD sessionId) {
    if (sessionId == 0 || sessionId == 0xFFFFFFFF) {
        return;
    }
    {
        std::lock_guard lock(g_queueMutex);
        for (DWORD existing : g_pendingSessions) {
            if (existing == sessionId) {
                return;
            }
        }
        g_pendingSessions.push_back(sessionId);
    }
    if (g_workEvent) {
        ::SetEvent(g_workEvent);
    }
}

void LaunchKinoWallInSession(DWORD sessionId) {
    if (sessionId == 0 || sessionId == 0xFFFFFFFF) {
        return;
    }

    std::error_code ec;
    const std::filesystem::path exePath = GetExecutablePath();
    if (exePath.empty() || !std::filesystem::exists(exePath, ec)) {
        return;
    }

    if (IsProcessRunningInSession(kAppExeName, sessionId)) {
        return;
    }

    // Retry briefly if LSA has not finished publishing the interactive token at logon millisecond 0.
    HANDLE userToken = nullptr;
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (::WTSQueryUserToken(sessionId, &userToken) && userToken != nullptr) {
            break;
        }
        const DWORD err = ::GetLastError();
        if (err != ERROR_NO_TOKEN && err != ERROR_NOT_FOUND) {
            break;
        }
        if (g_stopEvent && ::WaitForSingleObject(g_stopEvent, 50) == WAIT_OBJECT_0) {
            return;
        }
    }
    if (!userToken) {
        return;
    }

    HANDLE primaryToken = nullptr;
    if (!::DuplicateTokenEx(
            userToken,
            MAXIMUM_ALLOWED,
            nullptr,
            SecurityIdentification,
            TokenPrimary,
            &primaryToken)) {
        ::CloseHandle(userToken);
        return;
    }

    // Mandatory environment & desktop setup so %LocalAppData% resolves to the logged-in user's profile
    // and KinoWall.exe renders on the interactive desktop (winsta0\default).
    LPVOID envBlock = nullptr;
    const BOOL hasEnv = ::CreateEnvironmentBlock(&envBlock, primaryToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = const_cast<LPWSTR>(L"winsta0\\default");

    PROCESS_INFORMATION pi{};
    std::wstring cmdLine = L"\"" + exePath.wstring() + L"\" --autostart";

    DWORD creationFlags = BELOW_NORMAL_PRIORITY_CLASS;
    if (hasEnv && envBlock != nullptr) {
        creationFlags |= CREATE_UNICODE_ENVIRONMENT;
    }

    if (::CreateProcessAsUserW(
            primaryToken,
            exePath.c_str(),
            cmdLine.data(),
            nullptr,
            nullptr,
            FALSE,
            creationFlags,
            hasEnv ? envBlock : nullptr,
            exePath.parent_path().c_str(),
            &si,
            &pi)) {
        ::CloseHandle(pi.hThread);
        ::CloseHandle(pi.hProcess);
    }

    if (envBlock) {
        ::DestroyEnvironmentBlock(envBlock);
    }
    ::CloseHandle(primaryToken);
    ::CloseHandle(userToken);
}

DWORD WINAPI ServiceCtrlHandlerEx(DWORD control, DWORD eventType, LPVOID eventData, LPVOID /*context*/) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportServiceStatus(SERVICE_STOP_PENDING, NO_ERROR, 3000);
            if (g_stopEvent) {
                ::SetEvent(g_stopEvent);
            }
            return NO_ERROR;

        case SERVICE_CONTROL_SESSIONCHANGE:
            if ((eventType == WTS_SESSION_LOGON || eventType == WTS_SESSION_UNLOCK) && eventData != nullptr) {
                const auto* notif = reinterpret_cast<const WTSSESSION_NOTIFICATION*>(eventData);
                QueueSessionLaunch(notif->dwSessionId);
            }
            return NO_ERROR;

        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;

        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = ::RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandlerEx, nullptr);
    if (!g_statusHandle) {
        return;
    }

    ReportServiceStatus(SERVICE_START_PENDING, NO_ERROR, 2000);

    g_stopEvent = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_workEvent = ::CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_stopEvent || !g_workEvent) {
        if (g_stopEvent) ::CloseHandle(g_stopEvent);
        if (g_workEvent) ::CloseHandle(g_workEvent);
        ReportServiceStatus(SERVICE_STOPPED, ::GetLastError());
        return;
    }

    ReportServiceStatus(SERVICE_RUNNING);

    const DWORD activeSession = ::WTSGetActiveConsoleSessionId();
    if (activeSession != 0 && activeSession != 0xFFFFFFFF) {
        QueueSessionLaunch(activeSession);
    }

    const HANDLE handles[2] = {g_stopEvent, g_workEvent};
    for (;;) {
        const DWORD waitRes = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        if (waitRes == WAIT_OBJECT_0) {
            break;
        }
        if (waitRes == WAIT_OBJECT_0 + 1) {
            for (;;) {
                DWORD sessionId = 0;
                {
                    std::lock_guard lock(g_queueMutex);
                    if (g_pendingSessions.empty()) {
                        break;
                    }
                    sessionId = g_pendingSessions.front();
                    g_pendingSessions.pop_front();
                }
                LaunchKinoWallInSession(sessionId);
            }
        } else {
            break;
        }
    }

    ::CloseHandle(g_workEvent);
    ::CloseHandle(g_stopEvent);
    g_workEvent = nullptr;
    g_stopEvent = nullptr;

    ReportServiceStatus(SERVICE_STOPPED);
}

bool StopAndDeleteServiceByName(SC_HANDLE scm, const wchar_t* serviceName, std::wstring* outError) {
    SC_HANDLE svc = ::OpenServiceW(scm, serviceName, SERVICE_STOP | SERVICE_QUERY_STATUS | DELETE);
    if (!svc) {
        const DWORD err = ::GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            return true;
        }
        if (outError) *outError = L"OpenServiceW failed: " + FormatHResult(HRESULT_FROM_WIN32(err));
        return false;
    }

    SERVICE_STATUS status{};
    ::ControlService(svc, SERVICE_CONTROL_STOP, &status);
    for (int i = 0; i < 25; ++i) {
        if (!::QueryServiceStatus(svc, &status) || status.dwCurrentState == SERVICE_STOPPED) {
            break;
        }
        ::Sleep(100);
    }

    const bool ok = (::DeleteService(svc) != FALSE) || (::GetLastError() == ERROR_SERVICE_MARKED_FOR_DELETE);
    if (!ok && outError) {
        *outError = L"DeleteService failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
    }
    ::CloseServiceHandle(svc);
    return ok;
}

}  // namespace

int RunAsWindowsService() {
    const SERVICE_TABLE_ENTRYW dispatchTable[] = {
        {const_cast<LPWSTR>(kServiceName), ServiceMain},
        {nullptr, nullptr}
    };

    if (!::StartServiceCtrlDispatcherW(dispatchTable)) {
        return 1;
    }
    return 0;
}

bool InstallKinoWallService(std::wstring* outError) {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) {
        if (outError) {
            *outError = L"OpenSCManagerW failed (Administrator required): " +
                        FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        }
        return false;
    }

    // Clean up legacy services if previously installed.
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyLucascapeServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyLucasWallpaperServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyVeloDeskServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyZeroFrameServiceName, nullptr));

    const std::wstring binCmd = L"\"" + GetExecutablePath().wstring() + L"\" --service";
    SC_HANDLE svc = ::OpenServiceW(scm, kServiceName, SERVICE_ALL_ACCESS);
    if (!svc) {
        svc = ::CreateServiceW(
            scm,
            kServiceName,
            kServiceDisplayName,
            SERVICE_ALL_ACCESS,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            binCmd.c_str(),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr);
        if (!svc) {
            if (outError) *outError = L"CreateServiceW failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
            ::CloseServiceHandle(scm);
            return false;
        }
    } else {
        ::ChangeServiceConfigW(
            svc,
            SERVICE_WIN32_OWN_PROCESS,
            SERVICE_AUTO_START,
            SERVICE_ERROR_NORMAL,
            binCmd.c_str(),
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            nullptr,
            kServiceDisplayName);
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(
        L"Launches KinoWall.exe into user sessions immediately at logon for 0ms live wallpaper startup.");
    ::ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    ::StartServiceW(svc, 0, nullptr);
    ::CloseServiceHandle(svc);
    ::CloseServiceHandle(scm);
    return true;
}

bool UninstallKinoWallService(std::wstring* outError) {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        if (outError) {
            *outError = L"OpenSCManagerW failed (Administrator required): " +
                        FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        }
        return false;
    }

    // Clean up KinoWallSvc and any legacy services.
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyLucascapeServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyLucasWallpaperServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyVeloDeskServiceName, nullptr));
    static_cast<void>(StopAndDeleteServiceByName(scm, kLegacyZeroFrameServiceName, nullptr));
    const bool ok = StopAndDeleteServiceByName(scm, kServiceName, outError);
    ::CloseServiceHandle(scm);
    return ok;
}

bool IsServiceBinaryPathMatching(
    std::wstring_view serviceBinaryPath,
    std::wstring_view currentExePath) {

    auto trimLeading = [](std::wstring_view s) {
        while (!s.empty() && (s.front() == L' ' || s.front() == L'\t')) {
            s.remove_prefix(1);
        }
        return s;
    };

    serviceBinaryPath = trimLeading(serviceBinaryPath);
    if (serviceBinaryPath.empty() || currentExePath.empty()) {
        return false;
    }

    std::wstring_view exeToken;
    std::wstring_view rest;
    if (serviceBinaryPath.front() == L'"') {
        serviceBinaryPath.remove_prefix(1);
        const size_t closeQuote = serviceBinaryPath.find(L'"');
        if (closeQuote == std::wstring_view::npos) {
            return false;
        }
        exeToken = serviceBinaryPath.substr(0, closeQuote);
        rest = serviceBinaryPath.substr(closeQuote + 1);
    } else {
        const size_t sp = serviceBinaryPath.find_first_of(L" \t");
        exeToken = (sp == std::wstring_view::npos) ? serviceBinaryPath : serviceBinaryPath.substr(0, sp);
        rest = (sp == std::wstring_view::npos) ? std::wstring_view{} : serviceBinaryPath.substr(sp);
    }

    const std::wstring normService = std::filesystem::path(exeToken).lexically_normal().wstring();
    const std::wstring normCurrent = std::filesystem::path(currentExePath).lexically_normal().wstring();
    if (normService.empty() || ::_wcsicmp(normService.c_str(), normCurrent.c_str()) != 0) {
        return false;
    }

    rest = trimLeading(rest);
    return rest.size() >= 9 &&
           ::_wcsnicmp(rest.data(), L"--service", 9) == 0 &&
           (rest.size() == 9 || rest[9] == L' ' || rest[9] == L'\t');
}

ServiceRegistrationState QueryKinoWallServiceState() noexcept {
    SC_HANDLE scm = ::OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) {
        return ServiceRegistrationState::NotInstalled;
    }
    SC_HANDLE svc = ::OpenServiceW(scm, kServiceName, SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS);
    if (!svc) {
        ::CloseServiceHandle(scm);
        return ServiceRegistrationState::NotInstalled;
    }

    ServiceRegistrationState state = ServiceRegistrationState::NeedsRepair;
    DWORD bytesNeeded = 0;
    ::QueryServiceConfigW(svc, nullptr, 0, &bytesNeeded);
    if (::GetLastError() == ERROR_INSUFFICIENT_BUFFER && bytesNeeded >= sizeof(QUERY_SERVICE_CONFIGW)) {
        std::vector<BYTE> buf(bytesNeeded);
        auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
        if (::QueryServiceConfigW(svc, cfg, bytesNeeded, &bytesNeeded) && cfg->lpBinaryPathName) {
            try {
                const std::wstring selfExe = GetExecutablePath().wstring();
                if (cfg->dwStartType != SERVICE_DISABLED &&
                    IsServiceBinaryPathMatching(cfg->lpBinaryPathName, selfExe)) {
                    state = ServiceRegistrationState::Healthy;
                }
            } catch (...) {
                state = ServiceRegistrationState::NeedsRepair;
            }
        }
    }

    ::CloseServiceHandle(svc);
    ::CloseServiceHandle(scm);
    return state;
}

bool IsKinoWallServiceInstalled() noexcept {
    return QueryKinoWallServiceState() == ServiceRegistrationState::Healthy;
}

}  // namespace velodesk
