#pragma once

#include <windows.h>
#include <objbase.h>
#include <oleauto.h>
#include <propidl.h>
#include <shlwapi.h>
#include <unknwn.h>
#include <wrl/client.h>

#include <cwctype>
#include <filesystem>
#include <iomanip>
#include <sstream>
#include <string>
#include <string_view>

namespace velodesk {

using Microsoft::WRL::ComPtr;

// Global identifiers & IPC messages
inline constexpr wchar_t kSingleInstanceMutex[] = L"Global\\KinoWallSingleInstance";
inline constexpr wchar_t kControlWindowClass[] = L"KinoWall_ControlHiddenWindow";
inline constexpr wchar_t kGuiWindowClass[] = L"KinoWall_Direct2DGuiWindow";
inline constexpr wchar_t kRenderWindowClass[] = L"KinoWall_WallpaperRenderWindow";
inline constexpr wchar_t kServiceName[] = L"KinoWallSvc";
inline constexpr wchar_t kLegacyLucascapeServiceName[] = L"LucascapeSvc";
inline constexpr wchar_t kLegacyLucasWallpaperServiceName[] = L"LucasWallpaperSvc";
inline constexpr wchar_t kLegacyVeloDeskServiceName[] = L"VeloDeskSvc";
inline constexpr wchar_t kLegacyZeroFrameServiceName[] = L"ZeroFrameSvc";
inline constexpr wchar_t kServiceDisplayName[] = L"KinoWall Instant Wallpaper Service";
inline constexpr wchar_t kAppExeName[] = L"KinoWall.exe";

inline constexpr UINT WM_KINOWALL_SHOW_GUI = WM_APP + 10;
inline constexpr UINT WM_KINOWALL_LOCKSYNC_RESULT = WM_APP + 11;
inline constexpr UINT WM_KINOWALL_IMPORT_RESULT = WM_APP + 12;
inline constexpr UINT WM_KINOWALL_SERVICE_TOGGLED = WM_APP + 13;
inline constexpr UINT WM_KINOWALL_METADATA_RESULT = WM_APP + 14;

/**
 * @brief RAII guard for COM apartment initialization.
 */
class ComInitializer final {
public:
    explicit ComInitializer(DWORD coInitFlags = COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE) noexcept {
        hr_ = ::CoInitializeEx(nullptr, coInitFlags);
        if (hr_ == S_OK || hr_ == S_FALSE) {
            ownsInit_ = true;
        } else if (hr_ == RPC_E_CHANGED_MODE) {
            hr_ = S_OK;
            ownsInit_ = false;
        }
    }

    ~ComInitializer() {
        if (ownsInit_) {
            ::CoUninitialize();
        }
    }

    ComInitializer(const ComInitializer&) = delete;
    ComInitializer& operator=(const ComInitializer&) = delete;

    [[nodiscard]] HRESULT result() const noexcept { return hr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return SUCCEEDED(hr_); }

private:
    HRESULT hr_ = E_FAIL;
    bool ownsInit_ = false;
};

/**
 * @brief Lightweight RAII BSTR wrapper avoiding comsuppw.lib CRT coupling.
 */
class Bstr final {
public:
    Bstr() noexcept = default;

    explicit Bstr(const wchar_t* str) noexcept {
        if (str) {
            value_ = ::SysAllocString(str);
        }
    }

    explicit Bstr(const std::wstring& str) noexcept
        : value_(::SysAllocStringLen(str.data(), static_cast<UINT>(str.size()))) {}

    ~Bstr() { Reset(); }

    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;

    Bstr(Bstr&& other) noexcept : value_(other.value_) { other.value_ = nullptr; }

    Bstr& operator=(Bstr&& other) noexcept {
        if (this != &other) {
            Reset();
            value_ = other.value_;
            other.value_ = nullptr;
        }
        return *this;
    }

    void Reset() noexcept {
        if (value_) {
            ::SysFreeString(value_);
            value_ = nullptr;
        }
    }

    [[nodiscard]] BSTR Get() const noexcept { return value_; }
    [[nodiscard]] explicit operator bool() const noexcept { return value_ != nullptr; }

private:
    BSTR value_ = nullptr;
};

/**
 * @brief RAII wrapper for Win32 PROPVARIANT.
 */
class PropVariant final {
public:
    PropVariant() noexcept { ::PropVariantInit(&pv_); }
    ~PropVariant() { ::PropVariantClear(&pv_); }

    PropVariant(const PropVariant&) = delete;
    PropVariant& operator=(const PropVariant&) = delete;

    void SetInt64(LONGLONG val) noexcept {
        ::PropVariantClear(&pv_);
        pv_.vt = VT_I8;
        pv_.hVal.QuadPart = val;
    }

    [[nodiscard]] const PROPVARIANT& Get() const noexcept { return pv_; }

private:
    PROPVARIANT pv_{};
};

[[nodiscard]] inline std::wstring FormatHResult(HRESULT hr) {
    wchar_t* msgBuf = nullptr;
    const DWORD len = ::FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr,
        static_cast<DWORD>(hr),
        MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&msgBuf),
        0,
        nullptr);

    std::wostringstream oss;
    oss << L"0x" << std::hex << std::uppercase << std::setw(8) << std::setfill(L'0')
        << static_cast<unsigned long>(hr);

    if (len > 0 && msgBuf) {
        std::wstring msg(msgBuf, len);
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n' || msg.back() == L' ')) {
            msg.pop_back();
        }
        oss << L" (" << msg << L")";
        ::LocalFree(msgBuf);
    }
    return oss.str();
}

[[nodiscard]] inline std::wstring Utf8ToWide(std::string_view utf8) {
    if (utf8.empty()) return {};
    const int needed = ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    ::MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

[[nodiscard]] inline std::string WideToUtf8(std::wstring_view wide) {
    if (wide.empty()) return {};
    const int needed = ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string utf8(static_cast<size_t>(needed), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()), utf8.data(), needed, nullptr, nullptr);
    return utf8;
}

[[nodiscard]] inline std::filesystem::path GetExecutablePath() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = ::GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            return {};
        }
        if (len < buf.size() - 1) {
            buf.resize(len);
            return std::filesystem::path(buf);
        }
        buf.resize(buf.size() * 2);
    }
}

[[nodiscard]] inline std::filesystem::path GetExecutableDir() {
    return GetExecutablePath().parent_path();
}

[[nodiscard]] inline bool ToFileUrl(const std::wstring& localPath, std::wstring& outUrl) {
    DWORD urlLen = 2048;
    std::wstring buf(urlLen, L'\0');
    HRESULT hr = ::UrlCreateFromPathW(localPath.c_str(), buf.data(), &urlLen, 0);
    if (hr == E_POINTER && urlLen > 0) {
        buf.resize(urlLen);
        hr = ::UrlCreateFromPathW(localPath.c_str(), buf.data(), &urlLen, 0);
    }
    if (FAILED(hr)) {
        return false;
    }
    buf.resize(::wcsnlen(buf.data(), buf.size()));
    outUrl = std::move(buf);
    return true;
}

[[nodiscard]] inline std::wstring LowerFileExtension(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& c : ext) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext;
}

[[nodiscard]] inline bool IsSupportedWallpaperExt(std::wstring_view ext) noexcept {
    return ext == L".mp4" || ext == L".mov" || ext == L".m4v" ||
           ext == L".heic" || ext == L".jpg" || ext == L".jpeg" ||
           ext == L".png" || ext == L".bmp" || ext == L".webp" ||
           ext == L".tif" || ext == L".tiff";
}

inline void TrimProcessWorkingSet() noexcept {
    ::SetProcessWorkingSetSize(::GetCurrentProcess(), static_cast<SIZE_T>(-1), static_cast<SIZE_T>(-1));
}

}  // namespace velodesk
