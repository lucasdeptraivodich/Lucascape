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

template <typename EnumT>
struct EnumNamePair {
    EnumT value;
    std::string_view name;
};

template <typename EnumT, size_t N>
[[nodiscard]] constexpr std::string_view EnumToString(
    const EnumNamePair<EnumT> (&table)[N],
    EnumT value,
    std::string_view fallback) noexcept {

    for (const auto& entry : table) {
        if (entry.value == value) return entry.name;
    }
    return fallback;
}

template <typename EnumT, size_t N>
[[nodiscard]] constexpr EnumT ParseEnum(
    const EnumNamePair<EnumT> (&table)[N],
    std::string_view text,
    EnumT fallback) noexcept {

    for (const auto& entry : table) {
        if (entry.name == text) return entry.value;
    }
    return fallback;
}

constexpr EnumNamePair<MultiMonitorMode> kMonitorModes[] = {
    {MultiMonitorMode::SyncAll, "sync"},
    {MultiMonitorMode::PerMonitor, "per_monitor"},
};

constexpr EnumNamePair<AppLanguage> kLanguages[] = {
    {AppLanguage::Vietnamese, "vi"},
    {AppLanguage::English, "en"},
};

[[nodiscard]] bool ParseUInt64Field(JsonCursor& cur, uint64_t& out) {
    double v = 0.0;
    if (!cur.ParseDouble(v) || v < 0.0) return false;
    out = static_cast<uint64_t>(v);
    return true;
}

[[nodiscard]] std::string_view FullscreenScopeToString(FullscreenPauseScope scope) noexcept {
    return scope == FullscreenPauseScope::AllMonitors ? "all" : "per_monitor";
}

[[nodiscard]] FullscreenPauseScope ParseFullscreenScope(std::string_view value) noexcept {
    return value == "all" ? FullscreenPauseScope::AllMonitors : FullscreenPauseScope::PerMonitor;
}

[[nodiscard]] bool ParseWideField(JsonCursor& cur, std::wstring& out) {
    std::string v;
    if (!cur.ParseString(v)) return false;
    out = Utf8ToWide(v);
    return true;
}

[[nodiscard]] bool ParseMonitorBinding(JsonCursor& cur, MonitorWallpaperBinding& binding) {
    if (!cur.Consume('{')) return false;
    if (cur.Consume('}')) return true;

    for (;;) {
        std::string key;
        if (!cur.ParseString(key) || !cur.Consume(':')) return false;

        if (key == "monitorKey") {
            if (!ParseWideField(cur, binding.monitorKey)) return false;
        } else if (key == "wallpaperId") {
            if (!ParseWideField(cur, binding.wallpaperId)) return false;
        } else if (key == "videoPath") {
            if (!ParseWideField(cur, binding.videoPath)) return false;
        } else if (key == "thumbPath") {
            if (!ParseWideField(cur, binding.thumbPath)) return false;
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
            if (!ParseWideField(cur, item.id)) return false;
        } else if (key == "name") {
            if (!ParseWideField(cur, item.name)) return false;
        } else if (key == "videoPath") {
            if (!ParseWideField(cur, item.videoPath)) return false;
        } else if (key == "stillImagePath") {
            if (!ParseWideField(cur, item.stillImagePath)) return false;
        } else if (key == "thumbPath") {
            if (!ParseWideField(cur, item.thumbPath)) return false;
        } else if (key == "isLivePhoto") {
            if (!cur.ParseBool(item.isLivePhoto)) return false;
        } else if (key == "favorite") {
            if (!cur.ParseBool(item.favorite)) return false;
        } else if (key == "width") {
            uint64_t v = 0;
            if (!ParseUInt64Field(cur, v)) return false;
            item.width = static_cast<uint32_t>(v);
        } else if (key == "height") {
            uint64_t v = 0;
            if (!ParseUInt64Field(cur, v)) return false;
            item.height = static_cast<uint32_t>(v);
        } else if (key == "fps") {
            uint64_t v = 0;
            if (!ParseUInt64Field(cur, v)) return false;
            item.fps = static_cast<uint32_t>(v);
        } else if (key == "fileSizeBytes") {
            if (!ParseUInt64Field(cur, item.fileSizeBytes)) return false;
        } else if (key == "dominantColorRgb") {
            uint64_t v = 0;
            if (!ParseUInt64Field(cur, v)) return false;
            item.dominantColorRgb = static_cast<uint32_t>(v & 0xFFFFFFu);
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
            if (!ParseWideField(cur, cfg.activeId)) return false;
        } else if (key == "activeVideoPath" || key == "active_video_path") {
            if (!ParseWideField(cur, cfg.activeVideoPath)) return false;
        } else if (key == "activeThumbPath") {
            if (!ParseWideField(cur, cfg.activeThumbPath)) return false;
        } else if (key == "syncedLockWallpaperId") {
            if (!ParseWideField(cur, cfg.syncedLockWallpaperId)) return false;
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
            cfg.multiMonitorMode = ParseEnum(kMonitorModes, v, MultiMonitorMode::SyncAll);
        } else if (key == "language") {
            std::string v;
            if (!cur.ParseString(v)) return false;
            cfg.language = ParseEnum(kLanguages, v, AppLanguage::Vietnamese);
        } else if (key == "dynamicAccent") {
            if (!cur.ParseBool(cfg.dynamicAccent)) return false;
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
                    if (!item.PrimarySourcePath().empty()) {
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
    return localAppData / L"KinoWall";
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

size_t ConfigManager::FindMatchingLibraryItemIndex(
    const std::vector<WallpaperItem>& library,
    const WallpaperItem& incoming) {

    const std::wstring& incomingSrc = incoming.PrimarySourcePath();

    // Pass 1: exact ID or case-insensitive source path match.
    for (size_t i = 0; i < library.size(); ++i) {
        const auto& existing = library[i];
        if (!incoming.id.empty() && existing.id == incoming.id) {
            return i;
        }
        const std::wstring& existingSrc = existing.PrimarySourcePath();
        if (!incomingSrc.empty() && !existingSrc.empty() &&
            ::_wcsicmp(existingSrc.c_str(), incomingSrc.c_str()) == 0) {
            return i;
        }
    }

    // Pass 2: same media kind (static vs live/video) and same filename+extension across folders
    // (also covers fragmented MP4s stored in %LocalAppData%\Lucascape\media\<id>.mp4 via item.name).
    const std::wstring incomingExt = LowerFileExtension(incomingSrc);
    const std::wstring incomingFile = std::filesystem::path(incomingSrc).filename().wstring();
    const std::wstring incomingNameExt = !incoming.name.empty() ? (incoming.name + incomingExt) : std::wstring{};

    for (size_t i = 0; i < library.size(); ++i) {
        const auto& existing = library[i];
        if (existing.IsStaticImage() != incoming.IsStaticImage()) {
            continue;
        }
        const std::wstring& existingSrc = existing.PrimarySourcePath();
        if (existingSrc.empty()) {
            continue;
        }
        const std::wstring existingExt = LowerFileExtension(existingSrc);
        if (::_wcsicmp(existingExt.c_str(), incomingExt.c_str()) != 0) {
            continue;
        }
        const std::wstring existingFile = std::filesystem::path(existingSrc).filename().wstring();
        if (!incomingFile.empty() && !existingFile.empty() &&
            ::_wcsicmp(existingFile.c_str(), incomingFile.c_str()) == 0) {
            return i;
        }
        if (!incomingNameExt.empty() && !existing.name.empty()) {
            const std::wstring existingNameExt = existing.name + existingExt;
            if (::_wcsicmp(existingNameExt.c_str(), incomingNameExt.c_str()) == 0) {
                return i;
            }
        }
    }

    return library.size();
}

std::string ConfigManager::Serialize(const AppConfig& config) {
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
        << "  \"multiMonitorMode\": \"" << EnumToString(kMonitorModes, config.multiMonitorMode, "sync") << "\",\n"
        << "  \"language\": \"" << EnumToString(kLanguages, config.language, "vi") << "\",\n"
        << "  \"dynamicAccent\": " << (config.dynamicAccent ? "true" : "false") << ",\n"
        << "  \"monitorBindings\": [\n";

    for (size_t i = 0; i < config.monitorBindings.size(); ++i) {
        const auto& b = config.monitorBindings[i];
        oss << "    {\n"
            << "      \"monitorKey\": \"" << EscapeJson(WideToUtf8(b.monitorKey)) << "\",\n"
            << "      \"wallpaperId\": \"" << EscapeJson(WideToUtf8(b.wallpaperId)) << "\",\n"
            << "      \"videoPath\": \"" << EscapeJson(WideToUtf8(b.videoPath)) << "\",\n"
            << "      \"thumbPath\": \"" << EscapeJson(WideToUtf8(b.thumbPath)) << "\"\n"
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
            << "      \"isLivePhoto\": " << (item.isLivePhoto ? "true" : "false") << ",\n"
            << "      \"favorite\": " << (item.favorite ? "true" : "false") << ",\n"
            << "      \"width\": " << item.width << ",\n"
            << "      \"height\": " << item.height << ",\n"
            << "      \"fps\": " << item.fps << ",\n"
            << "      \"fileSizeBytes\": " << item.fileSizeBytes << ",\n"
            << "      \"dominantColorRgb\": " << (item.dominantColorRgb & 0xFFFFFFu) << "\n"
            << "    }" << (i + 1 < config.library.size() ? "," : "") << "\n";
    }

    oss << "  ]\n}\n";
    return oss.str();
}

bool ConfigManager::Deserialize(std::string_view jsonText, AppConfig& outConfig, std::wstring* outError) {
    outConfig = AppConfig{};
    return ParseConfigJson(jsonText, outConfig, outError);
}

bool ConfigManager::MigrateLegacyDataDirPaths(
    AppConfig& config,
    const std::wstring& legacyDir,
    const std::wstring& newDir) {
    if (legacyDir.empty() || newDir.empty()) {
        return false;
    }

    auto trimTrailingSeps = [](std::wstring s) {
        while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) {
            s.pop_back();
        }
        return s;
    };
    const std::wstring legacyPrefix = trimTrailingSeps(legacyDir);
    const std::wstring newPrefix = trimTrailingSeps(newDir);
    if (legacyPrefix.empty() || newPrefix.empty() ||
        ::_wcsicmp(legacyPrefix.c_str(), newPrefix.c_str()) == 0) {
        return false;
    }

    bool changed = false;
    auto rewriteField = [&](std::wstring& path) {
        if (path.size() < legacyPrefix.size()) {
            return;
        }
        for (size_t i = 0; i < legacyPrefix.size(); ++i) {
            const wchar_t a = path[i];
            const wchar_t b = legacyPrefix[i];
            const bool aIsSep = (a == L'\\' || a == L'/');
            const bool bIsSep = (b == L'\\' || b == L'/');
            if (aIsSep && bIsSep) {
                continue;
            }
            if (std::towlower(a) != std::towlower(b)) {
                return;
            }
        }
        if (path.size() > legacyPrefix.size()) {
            const wchar_t next = path[legacyPrefix.size()];
            if (next != L'\\' && next != L'/') {
                return;
            }
        }
        path = newPrefix + path.substr(legacyPrefix.size());
        changed = true;
    };

    rewriteField(config.activeVideoPath);
    rewriteField(config.activeThumbPath);
    for (WallpaperItem& item : config.library) {
        rewriteField(item.videoPath);
        rewriteField(item.stillImagePath);
        rewriteField(item.thumbPath);
    }
    for (MonitorWallpaperBinding& binding : config.monitorBindings) {
        rewriteField(binding.videoPath);
        rewriteField(binding.thumbPath);
    }
    return changed;
}

bool ConfigManager::Load(AppConfig& outConfig, std::wstring* outError) {
    outConfig = AppConfig{};

    std::error_code ec;
    const std::filesystem::path dataDir = GetDataDir();
    const std::filesystem::path cfgPath = GetConfigPath();
    std::filesystem::path migratedLegacyDir;

    if (!std::filesystem::exists(cfgPath, ec)) {
        // Non-destructive first-run copy from the newest legacy folder preserves cache & media.
        static constexpr const wchar_t* kLegacyFolderNames[] = {
            L"Lucascape", L"LucasWallpaper", L"VeloDesk"};
        for (const wchar_t* name : kLegacyFolderNames) {
            const std::filesystem::path candidateDir = dataDir.parent_path() / name;
            if (std::filesystem::exists(candidateDir / L"config.json", ec)) {
                std::filesystem::create_directories(dataDir, ec);
                std::filesystem::copy(
                    candidateDir,
                    dataDir,
                    std::filesystem::copy_options::recursive | std::filesystem::copy_options::skip_existing,
                    ec);
                if (std::filesystem::exists(cfgPath, ec)) {
                    migratedLegacyDir = candidateDir;
                }
                break;
            }
        }
    }

    std::filesystem::create_directories(GetLibraryDir(), ec);

    std::string bytes;
    if (!ReadAllBytes(cfgPath, bytes)) {
        return false;
    }
    if (!Deserialize(bytes, outConfig, outError)) {
        return false;
    }
    if (!migratedLegacyDir.empty() &&
        MigrateLegacyDataDirPaths(outConfig, migratedLegacyDir.wstring(), dataDir.wstring())) {
        static_cast<void>(WriteAllBytesAtomic(cfgPath, Serialize(outConfig), nullptr));
    }
    return true;
}

bool ConfigManager::Save(const AppConfig& config, std::wstring* outError) {
    std::error_code ec;
    std::filesystem::create_directories(GetLibraryDir(), ec);
    return WriteAllBytesAtomic(GetConfigPath(), Serialize(config), outError);
}

}  // namespace velodesk
