#include "common/config_manager.h"
#include "common/win_helpers.h"

#include <shlobj.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <string_view>

namespace velodesk {
namespace {

[[nodiscard]] bool ReadAllBytes(const std::filesystem::path& path, std::string& outBytes) {
    HANDLE file = ::CreateFileW(
        path.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER fileSize{};
    if (!::GetFileSizeEx(file, &fileSize) || fileSize.QuadPart < 0 || fileSize.QuadPart > 4 * 1024 * 1024) {
        ::CloseHandle(file);
        return false;
    }

    outBytes.resize(static_cast<size_t>(fileSize.QuadPart));
    DWORD totalRead = 0;
    while (totalRead < outBytes.size()) {
        DWORD chunkRead = 0;
        const DWORD toRead = static_cast<DWORD>(outBytes.size() - totalRead);
        if (!::ReadFile(file, outBytes.data() + totalRead, toRead, &chunkRead, nullptr) || chunkRead == 0) {
            ::CloseHandle(file);
            return false;
        }
        totalRead += chunkRead;
    }

    ::CloseHandle(file);
    return true;
}

[[nodiscard]] bool WriteAllBytesAtomic(const std::filesystem::path& path, std::string_view bytes, std::wstring* outError) {
    const std::filesystem::path tmpPath = path.wstring() + L".tmp";
    HANDLE file = ::CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        if (outError) *outError = L"CreateFileW failed: " + FormatHResult(HRESULT_FROM_WIN32(::GetLastError()));
        return false;
    }

    DWORD totalWritten = 0;
    while (totalWritten < bytes.size()) {
        DWORD chunkWritten = 0;
        const DWORD toWrite = static_cast<DWORD>(bytes.size() - totalWritten);
        if (!::WriteFile(file, bytes.data() + totalWritten, toWrite, &chunkWritten, nullptr)) {
            const DWORD err = ::GetLastError();
            ::CloseHandle(file);
            ::DeleteFileW(tmpPath.c_str());
            if (outError) *outError = L"WriteFile failed: " + FormatHResult(HRESULT_FROM_WIN32(err));
            return false;
        }
        totalWritten += chunkWritten;
    }

    ::FlushFileBuffers(file);
    ::CloseHandle(file);

    if (!::MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = ::GetLastError();
        ::DeleteFileW(tmpPath.c_str());
        if (outError) *outError = L"MoveFileExW failed: " + FormatHResult(HRESULT_FROM_WIN32(err));
        return false;
    }
    return true;
}

[[nodiscard]] std::string EscapeJson(std::string_view input) {
    std::string out;
    out.reserve(input.size() + 16);
    for (unsigned char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[7]{};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

class JsonCursor final {
public:
    explicit JsonCursor(std::string_view text) noexcept : text_(text) {}

    void SkipWs() noexcept {
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_]);
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                ++pos_;
            } else {
                break;
            }
        }
    }

    [[nodiscard]] char Peek() noexcept {
        SkipWs();
        return pos_ < text_.size() ? text_[pos_] : '\0';
    }

    [[nodiscard]] bool Consume(char ch) noexcept {
        SkipWs();
        if (pos_ < text_.size() && text_[pos_] == ch) {
            ++pos_;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseString(std::string& out) {
        SkipWs();
        if (pos_ >= text_.size() || text_[pos_] != '"') return false;
        ++pos_;
        out.clear();

        while (pos_ < text_.size()) {
            const char c = text_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= text_.size()) return false;
                const char esc = text_[pos_++];
                switch (esc) {
                    case '"': out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/': out.push_back('/'); break;
                    case 'b': out.push_back('\b'); break;
                    case 'f': out.push_back('\f'); break;
                    case 'n': out.push_back('\n'); break;
                    case 'r': out.push_back('\r'); break;
                    case 't': out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > text_.size()) return false;
                        uint32_t cp = 0;
                        auto [ptr, ec] = std::from_chars(text_.data() + pos_, text_.data() + pos_ + 4, cp, 16);
                        if (ec != std::errc{} || ptr != text_.data() + pos_ + 4) return false;
                        pos_ += 4;
                        if (cp >= 0xD800 && cp <= 0xDBFF && pos_ + 6 <= text_.size() &&
                            text_[pos_] == '\\' && text_[pos_ + 1] == 'u') {
                            uint32_t low = 0;
                            auto [p2, e2] = std::from_chars(text_.data() + pos_ + 2, text_.data() + pos_ + 6, low, 16);
                            if (e2 == std::errc{} && p2 == text_.data() + pos_ + 6 && low >= 0xDC00 && low <= 0xDFFF) {
                                pos_ += 6;
                                cp = 0x10000 + (((cp - 0xD800) << 10) | (low - 0xDC00));
                            }
                        }
                        AppendUtf8(out, cp);
                        break;
                    }
                    default:
                        return false;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    [[nodiscard]] bool ParseBool(bool& out) {
        SkipWs();
        if (text_.substr(pos_).starts_with("true")) {
            pos_ += 4;
            out = true;
            return true;
        }
        if (text_.substr(pos_).starts_with("false")) {
            pos_ += 5;
            out = false;
            return true;
        }
        return false;
    }

    [[nodiscard]] bool ParseDouble(double& out) {
        SkipWs();
        const size_t start = pos_;
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' || c == '.' || c == 'e' || c == 'E') {
                ++pos_;
            } else {
                break;
            }
        }
        if (pos_ == start) return false;
        std::string tok(text_.substr(start, pos_ - start));
        char* endPtr = nullptr;
        const double v = std::strtod(tok.c_str(), &endPtr);
        if (endPtr != tok.c_str() + tok.size()) return false;
        out = v;
        return true;
    }

    [[nodiscard]] bool SkipValue() {
        const char ch = Peek();
        if (ch == '"') {
            std::string dummy;
            return ParseString(dummy);
        }
        if (ch == 't' || ch == 'f') {
            bool dummy = false;
            return ParseBool(dummy);
        }
        if (ch == 'n' && text_.substr(pos_).starts_with("null")) {
            pos_ += 4;
            return true;
        }
        if (ch == '{') {
            ++pos_;
            if (Consume('}')) return true;
            for (;;) {
                std::string k;
                if (!ParseString(k) || !Consume(':') || !SkipValue()) return false;
                if (Consume(',')) continue;
                return Consume('}');
            }
        }
        if (ch == '[') {
            ++pos_;
            if (Consume(']')) return true;
            for (;;) {
                if (!SkipValue()) return false;
                if (Consume(',')) continue;
                return Consume(']');
            }
        }
        double dummy = 0.0;
        return ParseDouble(dummy);
    }

private:
    static void AppendUtf8(std::string& out, uint32_t cp) {
        if (cp <= 0x7F) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FF) {
            out.push_back(static_cast<char>(0xC0 | ((cp >> 6) & 0x1F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp <= 0xFFFF) {
            out.push_back(static_cast<char>(0xE0 | ((cp >> 12) & 0x0F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | ((cp >> 18) & 0x07)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }

    std::string_view text_;
    size_t pos_ = 0;
};

struct ModeMapping {
    MultiMonitorMode mode;
    std::string_view name;
};

constexpr ModeMapping kMonitorModes[] = {
    {MultiMonitorMode::SyncAll, "sync"},
    {MultiMonitorMode::Span, "span"},
    {MultiMonitorMode::PerMonitor, "per_monitor"},
    {MultiMonitorMode::PrimaryOnly, "primary"},
};

[[nodiscard]] std::string_view MultiMonitorModeToString(MultiMonitorMode mode) noexcept {
    for (const auto& m : kMonitorModes) {
        if (m.mode == mode) return m.name;
    }
    return "sync";
}

[[nodiscard]] MultiMonitorMode ParseMultiMonitorMode(std::string_view value) noexcept {
    for (const auto& m : kMonitorModes) {
        if (m.name == value) return m.mode;
    }
    return MultiMonitorMode::SyncAll;
}

[[nodiscard]] std::string_view FullscreenScopeToString(FullscreenPauseScope scope) noexcept {
    return scope == FullscreenPauseScope::AllMonitors ? "all" : "per_monitor";
}

[[nodiscard]] FullscreenPauseScope ParseFullscreenScope(std::string_view value) noexcept {
    return value == "all" ? FullscreenPauseScope::AllMonitors : FullscreenPauseScope::PerMonitor;
}

struct PerfProfileMapping {
    PerformanceProfile profile;
    std::string_view name;
};

constexpr PerfProfileMapping kPerfProfiles[] = {
    {PerformanceProfile::Auto, "auto"},
    {PerformanceProfile::Eco, "eco"},
    {PerformanceProfile::Balanced, "balanced"},
    {PerformanceProfile::Quality, "quality"},
};

[[nodiscard]] std::string_view PerformanceProfileToString(PerformanceProfile profile) noexcept {
    for (const auto& p : kPerfProfiles) {
        if (p.profile == profile) return p.name;
    }
    return "auto";
}

[[nodiscard]] PerformanceProfile ParsePerformanceProfile(std::string_view value) noexcept {
    for (const auto& p : kPerfProfiles) {
        if (p.name == value) return p.profile;
    }
    return PerformanceProfile::Auto;
}

[[nodiscard]] bool ParseMonitorBinding(JsonCursor& cur, MonitorWallpaperBinding& binding) {
    if (!cur.Consume('{')) return false;
    if (cur.Consume('}')) return true;

    for (;;) {
        std::string key;
        if (!cur.ParseString(key) || !cur.Consume(':')) return false;

        if (key == "monitorKey") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            binding.monitorKey = Utf8ToWide(v);
        } else if (key == "wallpaperId") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            binding.wallpaperId = Utf8ToWide(v);
        } else if (key == "videoPath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            binding.videoPath = Utf8ToWide(v);
        } else if (key == "thumbPath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            binding.thumbPath = Utf8ToWide(v);
        } else if (key == "disabled") {
            if (!cur.ParseBool(binding.disabled)) return false;
        } else {
            if (!cur.SkipValue()) return false;
        }

        if (cur.Consume(',')) continue;
        return cur.Consume('}');
    }
}

[[nodiscard]] bool ParseWallpaperItem(JsonCursor& cur, WallpaperItem& item) {
    if (!cur.Consume('{')) return false;
    if (cur.Consume('}')) return true;

    for (;;) {
        std::string key;
        if (!cur.ParseString(key) || !cur.Consume(':')) return false;

        if (key == "id") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            item.id = Utf8ToWide(v);
        } else if (key == "name") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            item.name = Utf8ToWide(v);
        } else if (key == "videoPath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            item.videoPath = Utf8ToWide(v);
        } else if (key == "stillImagePath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            item.stillImagePath = Utf8ToWide(v);
        } else if (key == "thumbPath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            item.thumbPath = Utf8ToWide(v);
        } else if (key == "isLivePhoto") {
            if (!cur.ParseBool(item.isLivePhoto)) return false;
        } else {
            if (!cur.SkipValue()) return false;
        }

        if (cur.Consume(',')) continue;
        return cur.Consume('}');
    }
}

[[nodiscard]] bool ParseConfigJson(std::string_view text, AppConfig& cfg, std::wstring* outError) {
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        text.remove_prefix(3);
    }

    JsonCursor cur(text);
    if (!cur.Consume('{')) {
        if (outError) *outError = L"Invalid config.json format.";
        return false;
    }
    if (cur.Consume('}')) return true;

    for (;;) {
        std::string key;
        if (!cur.ParseString(key) || !cur.Consume(':')) {
            if (outError) *outError = L"Invalid config.json key.";
            return false;
        }

        if (key == "activeId") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.activeId = Utf8ToWide(v);
        } else if (key == "activeVideoPath" || key == "active_video_path") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.activeVideoPath = Utf8ToWide(v);
        } else if (key == "activeThumbPath") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.activeThumbPath = Utf8ToWide(v);
        } else if (key == "syncedLockWallpaperId") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.syncedLockWallpaperId = Utf8ToWide(v);
        } else if (key == "cacheFormatVersion") {
            double v = 0.0;
            if (!cur.ParseDouble(v)) return false;
            cfg.cacheFormatVersion = static_cast<int>(v);
        } else if (key == "muted") {
            if (!cur.ParseBool(cfg.muted)) return false;
        } else if (key == "volume") {
            if (!cur.ParseDouble(cfg.volume)) return false;
            cfg.volume = std::clamp(cfg.volume, 0.0, 1.0);
        } else if (key == "userPaused") {
            if (!cur.ParseBool(cfg.userPaused)) return false;
        } else if (key == "fillModeCrop") {
            if (!cur.ParseBool(cfg.fillModeCrop)) return false;
        } else if (key == "pauseOnFullscreen") {
            if (!cur.ParseBool(cfg.pauseOnFullscreen)) return false;
        } else if (key == "fullscreenPauseScope") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.fullscreenPauseScope = ParseFullscreenScope(v);
        } else if (key == "pauseOnMaximized") {
            if (!cur.ParseBool(cfg.pauseOnMaximized)) return false;
        } else if (key == "pauseOnBattery") {
            if (!cur.ParseBool(cfg.pauseOnBattery)) return false;
        } else if (key == "pauseOnLock") {
            if (!cur.ParseBool(cfg.pauseOnLock)) return false;
        } else if (key == "syncLockScreen") {
            if (!cur.ParseBool(cfg.syncLockScreen)) return false;
        } else if (key == "multiMonitorMode") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.multiMonitorMode = ParseMultiMonitorMode(v);
        } else if (key == "performanceProfile") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.performanceProfile = ParsePerformanceProfile(v);
        } else if (key == "monitorBindings") {
            if (!cur.Consume('[')) return false;
            cfg.monitorBindings.clear();
            if (!cur.Consume(']')) {
                for (;;) {
                    MonitorWallpaperBinding binding;
                    if (!ParseMonitorBinding(cur, binding)) return false;
                    if (!binding.monitorKey.empty()) {
                        cfg.monitorBindings.push_back(std::move(binding));
                    }
                    if (cur.Consume(',')) continue;
                    if (!cur.Consume(']')) return false;
                    break;
                }
            }
        } else if (key == "library") {
            if (!cur.Consume('[')) return false;
            cfg.library.clear();
            if (!cur.Consume(']')) {
                for (;;) {
                    WallpaperItem item;
                    if (!ParseWallpaperItem(cur, item)) return false;
                    if (!item.videoPath.empty()) {
                        cfg.library.push_back(std::move(item));
                    }
                    if (cur.Consume(',')) continue;
                    if (!cur.Consume(']')) return false;
                    break;
                }
            }
        } else {
            if (!cur.SkipValue()) return false;
        }

        if (cur.Consume(',')) continue;
        if (cur.Consume('}')) return true;
        if (outError) *outError = L"Unexpected token in config.json.";
        return false;
    }
}

}  // namespace

std::filesystem::path ConfigManager::GetDataDir() {
    PWSTR rawPath = nullptr;
    std::filesystem::path localAppData;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &rawPath)) && rawPath) {
        localAppData = rawPath;
        ::CoTaskMemFree(rawPath);
    } else {
        wchar_t buf[MAX_PATH]{};
        const DWORD len = ::GetEnvironmentVariableW(L"LOCALAPPDATA", buf, ARRAYSIZE(buf));
        if (len > 0 && len < ARRAYSIZE(buf)) {
            localAppData = std::wstring(buf, len);
        } else {
            localAppData = GetExecutableDir();
        }
    }
    return localAppData / L"VeloDesk";
}

std::filesystem::path ConfigManager::GetLibraryDir() {
    return GetDataDir() / L"library";
}

std::filesystem::path ConfigManager::GetMediaDir() {
    return GetDataDir() / L"media";
}

std::filesystem::path ConfigManager::GetCachedWallpaperPath() {
    return GetDataDir() / L"cached_first_frame.jpg";
}

std::filesystem::path ConfigManager::GetConfigPath() {
    return GetDataDir() / L"config.json";
}

bool ConfigManager::IsPathInsideMediaDir(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    std::error_code ec;
    std::wstring mediaRoot = std::filesystem::absolute(GetMediaDir(), ec).lexically_normal().wstring();
    std::wstring target = std::filesystem::absolute(std::filesystem::path(path), ec).lexically_normal().wstring();
    while (!mediaRoot.empty() && (mediaRoot.back() == L'\\' || mediaRoot.back() == L'/')) {
        mediaRoot.pop_back();
    }
    if (mediaRoot.empty() || target.size() <= mediaRoot.size()) {
        return false;
    }
    if (::_wcsnicmp(target.c_str(), mediaRoot.c_str(), mediaRoot.size()) != 0) {
        return false;
    }
    const wchar_t sep = target[mediaRoot.size()];
    return sep == L'\\' || sep == L'/';
}

std::wstring ConfigManager::MakeWallpaperId(const std::wstring& videoPath) {
    std::wstring lowered = videoPath;
    for (wchar_t& ch : lowered) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }

    uint64_t hash = 14695981039346656037ULL;
    for (wchar_t ch : lowered) {
        hash ^= static_cast<uint64_t>(ch);
        hash *= 1099511628211ULL;
    }

    std::filesystem::path p(videoPath);
    std::wstring stem = p.stem().wstring();
    std::wstring cleanStem;
    for (wchar_t ch : stem) {
        if (std::iswalnum(ch) || ch == L'-' || ch == L'_') {
            cleanStem.push_back(ch);
            if (cleanStem.size() >= 24) break;
        }
    }
    if (cleanStem.empty()) cleanStem = L"wallpaper";

    std::wostringstream oss;
    oss << std::hex << std::nouppercase << std::setw(16) << std::setfill(L'0') << hash << L"_" << cleanStem;
    return oss.str();
}

bool ConfigManager::Load(AppConfig& outConfig, std::wstring* outError) {
    outConfig = AppConfig{};

    std::error_code ec;
    std::filesystem::create_directories(GetLibraryDir(), ec);

    const std::filesystem::path cfgPath = GetConfigPath();
    std::string bytes;
    if (!ReadAllBytes(cfgPath, bytes)) {
        return false;
    }
    return ParseConfigJson(bytes, outConfig, outError);
}

bool ConfigManager::Save(const AppConfig& config, std::wstring* outError) {
    std::error_code ec;
    std::filesystem::create_directories(GetLibraryDir(), ec);

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "{\n"
        << "  \"activeId\": \"" << EscapeJson(WideToUtf8(config.activeId)) << "\",\n"
        << "  \"activeVideoPath\": \"" << EscapeJson(WideToUtf8(config.activeVideoPath)) << "\",\n"
        << "  \"activeThumbPath\": \"" << EscapeJson(WideToUtf8(config.activeThumbPath)) << "\",\n"
        << "  \"syncedLockWallpaperId\": \"" << EscapeJson(WideToUtf8(config.syncedLockWallpaperId)) << "\",\n"
        << "  \"cacheFormatVersion\": " << config.cacheFormatVersion << ",\n"
        << "  \"muted\": " << (config.muted ? "true" : "false") << ",\n"
        << "  \"volume\": " << std::clamp(config.volume, 0.0, 1.0) << ",\n"
        << "  \"userPaused\": " << (config.userPaused ? "true" : "false") << ",\n"
        << "  \"fillModeCrop\": " << (config.fillModeCrop ? "true" : "false") << ",\n"
        << "  \"pauseOnFullscreen\": " << (config.pauseOnFullscreen ? "true" : "false") << ",\n"
        << "  \"fullscreenPauseScope\": \"" << FullscreenScopeToString(config.fullscreenPauseScope) << "\",\n"
        << "  \"pauseOnMaximized\": " << (config.pauseOnMaximized ? "true" : "false") << ",\n"
        << "  \"pauseOnBattery\": " << (config.pauseOnBattery ? "true" : "false") << ",\n"
        << "  \"pauseOnLock\": " << (config.pauseOnLock ? "true" : "false") << ",\n"
        << "  \"syncLockScreen\": " << (config.syncLockScreen ? "true" : "false") << ",\n"
        << "  \"multiMonitorMode\": \"" << MultiMonitorModeToString(config.multiMonitorMode) << "\",\n"
        << "  \"performanceProfile\": \"" << PerformanceProfileToString(config.performanceProfile) << "\",\n"
        << "  \"monitorBindings\": [\n";

    for (size_t i = 0; i < config.monitorBindings.size(); ++i) {
        const auto& b = config.monitorBindings[i];
        oss << "    {\n"
            << "      \"monitorKey\": \"" << EscapeJson(WideToUtf8(b.monitorKey)) << "\",\n"
            << "      \"wallpaperId\": \"" << EscapeJson(WideToUtf8(b.wallpaperId)) << "\",\n"
            << "      \"videoPath\": \"" << EscapeJson(WideToUtf8(b.videoPath)) << "\",\n"
            << "      \"thumbPath\": \"" << EscapeJson(WideToUtf8(b.thumbPath)) << "\",\n"
            << "      \"disabled\": " << (b.disabled ? "true" : "false") << "\n"
            << "    }" << (i + 1 < config.monitorBindings.size() ? "," : "") << "\n";
    }

    oss << "  ],\n"
        << "  \"library\": [\n";

    for (size_t i = 0; i < config.library.size(); ++i) {
        const auto& item = config.library[i];
        oss << "    {\n"
            << "      \"id\": \"" << EscapeJson(WideToUtf8(item.id)) << "\",\n"
            << "      \"name\": \"" << EscapeJson(WideToUtf8(item.name)) << "\",\n"
            << "      \"videoPath\": \"" << EscapeJson(WideToUtf8(item.videoPath)) << "\",\n"
            << "      \"stillImagePath\": \"" << EscapeJson(WideToUtf8(item.stillImagePath)) << "\",\n"
            << "      \"thumbPath\": \"" << EscapeJson(WideToUtf8(item.thumbPath)) << "\",\n"
            << "      \"isLivePhoto\": " << (item.isLivePhoto ? "true" : "false") << "\n"
            << "    }" << (i + 1 < config.library.size() ? "," : "") << "\n";
    }

    oss << "  ]\n}\n";
    return WriteAllBytesAtomic(GetConfigPath(), oss.str(), outError);
}

}  // namespace velodesk
