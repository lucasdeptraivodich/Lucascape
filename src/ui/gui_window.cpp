#include "ui/gui_window.h"
#include "common/win_helpers.h"
#include "engine/frame_extractor.h"
#include "resource.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string_view>
#include <vector>

namespace velodesk {
namespace {

using namespace ui_tokens;

constexpr UINT_PTR kUiRefreshTimerId = 1;
constexpr UINT kUiRefreshIntervalMs = 500;
constexpr UINT_PTR kNoticeTimerId = 2;
constexpr UINT kNoticeDurationMs = 6000;
constexpr std::wstring_view kAppTitle = L"Lucascape";

[[nodiscard]] uint64_t HashCombine(uint64_t h, uint64_t val) noexcept {
    h ^= val + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
    return h;
}

[[nodiscard]] uint64_t HashWString(uint64_t h, std::wstring_view s) noexcept {
    h = HashCombine(h, s.size());
    for (wchar_t ch : s) {
        h = HashCombine(h, static_cast<uint64_t>(ch));
    }
    return h;
}

[[nodiscard]] bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return r.right > r.left && r.bottom > r.top &&
           x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

[[nodiscard]] std::wstring ToLowerCopy(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

void EnableNeutralMicaWindow(HWND hwnd) noexcept {
    const BOOL dark = TRUE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark)))) {
        ::DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
    // Windows 11 Mica backdrop + rounded corners + pure charcoal caption/border (no-op on Win10).
    const DWORD backdropType = 2;  // DWMSBT_MAINWINDOW (Mica)
    ::DwmSetWindowAttribute(hwnd, 38 /*DWMWA_SYSTEMBACKDROP_TYPE*/, &backdropType, sizeof(backdropType));
    const DWORD cornerPref = 2;    // DWMWCP_ROUND
    ::DwmSetWindowAttribute(hwnd, 33 /*DWMWA_WINDOW_CORNER_PREFERENCE*/, &cornerPref, sizeof(cornerPref));
    const COLORREF captionColor = RGB(0x12, 0x12, 0x14);
    ::DwmSetWindowAttribute(hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &captionColor, sizeof(captionColor));
    const COLORREF borderColor = RGB(0x2A, 0x2A, 0x2F);
    ::DwmSetWindowAttribute(hwnd, 34 /*DWMWA_BORDER_COLOR*/, &borderColor, sizeof(borderColor));
}

void ResolveStatusDisplay(
    const RuntimeStatus& st,
    const UiStrings& str,
    std::wstring_view& outText,
    uint32_t& outHex) noexcept {

    outText = str.statusLoading;
    outHex = kTextSecondaryRgb;
    if (!st.hasActiveWallpaper) {
        outText = str.statusNoWallpaper;
        outHex = kTextMutedRgb;
    } else if (st.activeFileMissing) {
        outText = str.statusMissing;
        outHex = kStatusErrorRgb;
    } else if (st.mediaError) {
        outText = str.statusError;
        outHex = kStatusErrorRgb;
    } else if (st.sessionLocked) {
        outText = str.statusLocked;
        outHex = kStatusPausedRgb;
    } else if (st.fullscreenPaused) {
        outText = str.statusPausedFs;
        outHex = kStatusPausedRgb;
    } else if (st.batteryPaused) {
        outText = str.statusPausedBattery;
        outHex = kStatusPausedRgb;
    } else if (st.userPaused) {
        outText = str.statusPausedUser;
        outHex = kTextSecondaryRgb;
    } else if (st.mediaReady) {
        outText = str.statusPlaying;
        outHex = kStatusActiveRgb;
    } else {
        outText = str.statusLoading;
        outHex = kAccentDynamicFallbackRgb;
    }
}

void FormatCardDisplayInfo(
    const std::wstring& rawName,
    uint32_t width,
    uint32_t height,
    std::wstring& outTitle,
    std::wstring& outResTier) {

    outTitle.clear();
    outResTier.clear();
    const std::wstring lower = ToLowerCopy(rawName);

    struct ResPattern {
        const wchar_t* pattern;
        const wchar_t* tier;
    };
    static constexpr ResPattern kResPatterns[] = {
        {L"3840x2160", L"4K"},
        {L"4096x2160", L"4K"},
        {L"2160p", L"4K"},
        {L"2560x1440", L"2K"},
        {L"1440p", L"2K"},
        {L"1920x1080", L"FHD"},
        {L"1080p", L"FHD"},
        {L"1280x720", L"HD"},
        {L"720p", L"HD"},
    };

    std::wstring cleaned = rawName;
    for (const auto& entry : kResPatterns) {
        const size_t pos = lower.find(entry.pattern);
        if (pos != std::wstring::npos) {
            outResTier = entry.tier;
            size_t eraseStart = pos;
            size_t eraseLen = ::wcslen(entry.pattern);
            if (eraseStart > 0 &&
                (cleaned[eraseStart - 1] == L'.' || cleaned[eraseStart - 1] == L'_' ||
                 cleaned[eraseStart - 1] == L'-' || cleaned[eraseStart - 1] == L' ')) {
                --eraseStart;
                ++eraseLen;
            }
            cleaned.erase(eraseStart, eraseLen);
            break;
        }
    }

    if (width >= 3840 || height >= 2160) {
        outResTier = L"4K";
    } else if (width >= 2560 || height >= 1440) {
        outResTier = L"2K";
    } else if (width >= 1920 || height >= 1080) {
        outResTier = L"FHD";
    } else if (width >= 1280 || height >= 720) {
        outResTier = L"HD";
    }

    bool wordStart = true;
    for (wchar_t ch : cleaned) {
        if (ch == L'-' || ch == L'_' || ch == L'.' || ch == L' ') {
            if (!outTitle.empty() && outTitle.back() != L' ') {
                outTitle.push_back(L' ');
            }
            wordStart = true;
            continue;
        }
        outTitle.push_back(wordStart ? static_cast<wchar_t>(std::towupper(ch)) : ch);
        wordStart = false;
    }
    while (!outTitle.empty() && outTitle.back() == L' ') {
        outTitle.pop_back();
    }
    if (outTitle.empty()) {
        outTitle = rawName;
    }
}

[[nodiscard]] std::wstring FormatFileSizeLabel(uint64_t bytes, const UiStrings& str) {
    if (bytes == 0) {
        return std::wstring(str.metaUnknown);
    }
    wchar_t buf[48]{};
    if (bytes >= 1024ULL * 1024ULL) {
        const double mb = static_cast<double>(bytes) / (1024.0 * 1024.0);
        std::swprintf(buf, ARRAYSIZE(buf), L"%.1f MB", mb);
    } else {
        const uint64_t kb = std::max<uint64_t>(1, bytes / 1024ULL);
        std::swprintf(buf, ARRAYSIZE(buf), L"%llu KB", static_cast<unsigned long long>(kb));
    }
    return buf;
}

[[nodiscard]] std::wstring FormatHexColorLabel(uint32_t rgb) {
    wchar_t buf[16]{};
    std::swprintf(buf, ARRAYSIZE(buf), L"#%06X", rgb & 0xFFFFFFu);
    return buf;
}

}  // namespace

GuiWindow::~GuiWindow() {
    Destroy();
}

void GuiWindow::Initialize(HINSTANCE hInstance, GuiCallbacks callbacks) {
    hInstance_ = hInstance;
    callbacks_ = std::move(callbacks);
}

bool GuiWindow::EnsureWindowCreated() {
    if (hwnd_ && ::IsWindow(hwnd_)) {
        return true;
    }

    if (!iconBig_) {
        iconBig_ = static_cast<HICON>(::LoadImageW(
            hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            ::GetSystemMetrics(SM_CXICON), ::GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    }
    if (!iconSmall_) {
        iconSmall_ = static_cast<HICON>(::LoadImageW(
            hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
            ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = StaticWndProc;
    wc.hInstance = hInstance_;
    wc.hIcon = iconBig_ ? iconBig_ : ::LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = iconSmall_ ? iconSmall_ : wc.hIcon;
    wc.hCursor = ::LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = kGuiWindowClass;
    if (::RegisterClassExW(&wc) == 0 && ::GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return false;
    }

    hwnd_ = ::CreateWindowExW(
        0,
        kGuiWindowClass,
        kAppTitle.data(),
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1180,
        720,
        nullptr,
        nullptr,
        hInstance_,
        this);
    if (!hwnd_) {
        return false;
    }

    if (iconBig_) ::SendMessageW(hwnd_, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig_));
    if (iconSmall_) ::SendMessageW(hwnd_, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall_));

    dpi_ = ::GetDpiForWindow(hwnd_);
    RECT clientRc{
        0,
        0,
        ::MulDiv(1180, static_cast<int>(dpi_), 96),
        ::MulDiv(720, static_cast<int>(dpi_), 96)};
    if (!::AdjustWindowRectExForDpi(&clientRc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi_)) {
        ::AdjustWindowRectEx(&clientRc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    }
    ::SetWindowPos(
        hwnd_,
        nullptr,
        0,
        0,
        clientRc.right - clientRc.left,
        clientRc.bottom - clientRc.top,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

    EnableNeutralMicaWindow(hwnd_);
    ::DragAcceptFiles(hwnd_, TRUE);
    return true;
}

void GuiWindow::Destroy() {
    if (hwnd_) {
        ::KillTimer(hwnd_, kUiRefreshTimerId);
        ::KillTimer(hwnd_, kNoticeTimerId);
        ::DestroyWindow(hwnd_);
        hwnd_ = nullptr;
    }
    ReleaseAllD2dResources();
    if (iconBig_) {
        ::DestroyIcon(iconBig_);
        iconBig_ = nullptr;
    }
    if (iconSmall_) {
        ::DestroyIcon(iconSmall_);
        iconSmall_ = nullptr;
    }
}

bool GuiWindow::IsVisible() const noexcept {
    return hwnd_ != nullptr && ::IsWindow(hwnd_) && ::IsWindowVisible(hwnd_) != FALSE;
}

void GuiWindow::Show() {
    if (!EnsureWindowCreated()) {
        return;
    }
    lastUiSignature_ = 0;

    if (callbacks_.queryConfig) {
        const AppConfig cfg = callbacks_.queryConfig();
        if (selectedId_.empty() && !cfg.activeId.empty()) {
            selectedId_ = cfg.activeId;
        }
    }

    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
    ::SetTimer(hwnd_, kUiRefreshTimerId, kUiRefreshIntervalMs, nullptr);
    Refresh();
}

void GuiWindow::Hide() {
    searchFocused_ = false;
    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::KillTimer(hwnd_, kUiRefreshTimerId);
        ::KillTimer(hwnd_, kNoticeTimerId);
        ::ShowWindow(hwnd_, SW_HIDE);
    }
    hoverTarget_ = HitTarget::None;
    hoverItemIdx_ = -1;
    ReleaseAllD2dResources();
    if (callbacks_.onGuiHidden) {
        callbacks_.onGuiHidden();
    }
}

void GuiWindow::Refresh() {
    if (IsVisible()) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void GuiWindow::SetNotice(const std::wstring& text) {
    noticeText_ = text;
    if (hwnd_ && ::IsWindow(hwnd_)) {
        if (!text.empty()) {
            ::SetTimer(hwnd_, kNoticeTimerId, kNoticeDurationMs, nullptr);
        } else {
            ::KillTimer(hwnd_, kNoticeTimerId);
        }
        Refresh();
    }
}

void GuiWindow::ClearNotice() {
    SetNotice({});
}

bool GuiWindow::EnsureDeviceIndependentResources() {
    if (!d2dFactory_) {
        if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf()))) {
            return false;
        }
    }
    if (!dwriteFactory_) {
        if (FAILED(::DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED,
                __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf())))) {
            return false;
        }
    }
    if (!wicFactory_) {
        if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory_)))) {
            return false;
        }
    }

    if (!dashedStroke_) {
        const D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_CAP_STYLE_ROUND,
            D2D1_LINE_JOIN_ROUND,
            10.0f,
            D2D1_DASH_STYLE_DASH,
            0.0f);
        d2dFactory_->CreateStrokeStyle(strokeProps, nullptr, 0, dashedStroke_.ReleaseAndGetAddressOf());
    }

    auto makeFmt = [&](float size, DWRITE_FONT_WEIGHT weight, ComPtr<IDWriteTextFormat>& out,
                       DWRITE_TEXT_ALIGNMENT align = DWRITE_TEXT_ALIGNMENT_LEADING,
                       DWRITE_PARAGRAPH_ALIGNMENT valign = DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
                       bool trimEllipsis = false) -> bool {
        if (FAILED(dwriteFactory_->CreateTextFormat(
                L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                size, L"vi-VN", out.ReleaseAndGetAddressOf()))) {
            return false;
        }
        out->SetTextAlignment(align);
        out->SetParagraphAlignment(valign);
        if (trimEllipsis) {
            out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
            ComPtr<IDWriteInlineObject> ellipsis;
            if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(out.Get(), &ellipsis))) {
                DWRITE_TRIMMING trimming{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                out->SetTrimming(&trimming, ellipsis.Get());
            }
        }
        return true;
    };

    return makeFmt(15.5f, DWRITE_FONT_WEIGHT_BOLD, titleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, subtitleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, sectionFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, bodyFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, switchFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, smallFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
           makeFmt(10.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, badgeFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
}

bool GuiWindow::EnsureRenderTarget() {
    if (renderTarget_) {
        return true;
    }
    if (!hwnd_ || !EnsureDeviceIndependentResources()) {
        return false;
    }

    RECT rc{};
    ::GetClientRect(hwnd_, &rc);
    const UINT pxW = std::max(1u, static_cast<UINT>(rc.right - rc.left));
    const UINT pxH = std::max(1u, static_cast<UINT>(rc.bottom - rc.top));

    D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties();
    rtProps.dpiX = static_cast<float>(dpi_);
    rtProps.dpiY = static_cast<float>(dpi_);

    const D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps =
        D2D1::HwndRenderTargetProperties(hwnd_, D2D1::SizeU(pxW, pxH));

    if (FAILED(d2dFactory_->CreateHwndRenderTarget(rtProps, hwndProps, &renderTarget_))) {
        return false;
    }

    renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
    if (FAILED(renderTarget_->CreateSolidColorBrush(HexColor(kTextPrimaryRgb), &brush_))) {
        ReleaseAllD2dResources();
        return false;
    }

    dipWidth_ = static_cast<float>(pxW) * 96.0f / static_cast<float>(dpi_);
    dipHeight_ = static_cast<float>(pxH) * 96.0f / static_cast<float>(dpi_);
    return true;
}

void GuiWindow::ReleaseAllD2dResources() {
    thumbCache_.clear();
    brush_.Reset();
    ambientBleedBrush_.Reset();
    thumbScrimBrush_.Reset();
    brushCachedW_ = 0.0f;
    brushCachedH_ = 0.0f;
    cachedAmbientRgb_ = 0;
    dashedStroke_.Reset();
    renderTarget_.Reset();
    titleFormat_.Reset();
    subtitleFormat_.Reset();
    sectionFormat_.Reset();
    bodyFormat_.Reset();
    switchFormat_.Reset();
    smallFormat_.Reset();
    badgeFormat_.Reset();
    wicFactory_.Reset();
    dwriteFactory_.Reset();
    d2dFactory_.Reset();
}

const GuiWindow::ThumbEntry* GuiWindow::GetOrLoadThumbnail(const std::wstring& id, const std::wstring& thumbPath) {
    if (!renderTarget_ || !wicFactory_ || id.empty() || thumbPath.empty()) {
        return nullptr;
    }

    auto it = thumbCache_.find(id);
    if (it != thumbCache_.end()) {
        return &it->second;
    }

    std::error_code ec;
    if (!std::filesystem::exists(thumbPath, ec)) {
        return nullptr;
    }

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(wicFactory_->CreateDecoderFromFilename(
            thumbPath.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder))) {
        return nullptr;
    }

    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) {
        return nullptr;
    }

    ComPtr<IWICFormatConverter> converter;
    if (FAILED(wicFactory_->CreateFormatConverter(&converter))) {
        return nullptr;
    }

    if (FAILED(converter->Initialize(
            frame.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
        return nullptr;
    }

    ThumbEntry entry;
    UINT tw = 0;
    UINT th = 0;
    if (SUCCEEDED(converter->GetSize(&tw, &th)) && tw > 0 && th > 0) {
        std::vector<uint8_t> pixels(static_cast<size_t>(tw) * th * 4);
        if (SUCCEEDED(converter->CopyPixels(nullptr, tw * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
            entry.dominantRgb = ExtractDominantAccentColorRgb(pixels.data(), tw, th, tw * 4);
        }
    }

    if (FAILED(renderTarget_->CreateBitmapFromWicBitmap(converter.Get(), nullptr, &entry.bitmap))) {
        return nullptr;
    }

    const D2D1_BITMAP_BRUSH_PROPERTIES brushProps = D2D1::BitmapBrushProperties(
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_EXTEND_MODE_CLAMP,
        D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    if (FAILED(renderTarget_->CreateBitmapBrush(entry.bitmap.Get(), brushProps, &entry.brush))) {
        return nullptr;
    }

    auto [insertedIt, ok] = thumbCache_.emplace(id, std::move(entry));
    return ok ? &insertedIt->second : nullptr;
}

void GuiWindow::PruneThumbCache(const AppConfig& cfg) {
    if (thumbCache_.empty()) {
        return;
    }
    for (auto it = thumbCache_.begin(); it != thumbCache_.end();) {
        const bool exists = std::any_of(cfg.library.begin(), cfg.library.end(), [&](const auto& item) {
            return item.id == it->first;
        });
        if (!exists) {
            it = thumbCache_.erase(it);
        } else {
            ++it;
        }
    }
}

void GuiWindow::MeasureTextSize(
    IDWriteTextFormat* fmt,
    std::wstring_view text,
    float maxW,
    float maxH,
    float& outW,
    float& outH) const {

    outW = 0.0f;
    outH = 0.0f;
    if (!dwriteFactory_ || !fmt || text.empty()) {
        return;
    }
    ComPtr<IDWriteTextLayout> layout;
    if (SUCCEEDED(dwriteFactory_->CreateTextLayout(
            text.data(), static_cast<UINT32>(text.size()), fmt, maxW, maxH, &layout)) &&
        layout) {
        DWRITE_TEXT_METRICS metrics{};
        if (SUCCEEDED(layout->GetMetrics(&metrics))) {
            outW = metrics.widthIncludingTrailingWhitespace;
            outH = metrics.height;
        }
    }
}

uint64_t GuiWindow::ComputeUiSignature(const AppConfig& cfg, const RuntimeStatus& st) const noexcept {
    uint64_t h = 14695981039346656037ULL;
    h = HashWString(h, cfg.activeId);
    h = HashWString(h, selectedId_);
    h = HashWString(h, searchQuery_);
    h = HashWString(h, noticeText_);
    h = HashCombine(h, static_cast<uint64_t>(activeTab_));
    h = HashCombine(h, static_cast<uint64_t>(activeFilter_));
    h = HashCombine(h, searchFocused_ ? 1ULL : 0ULL);
    h = HashCombine(h, static_cast<uint64_t>(cfg.language));
    h = HashCombine(h, cfg.dynamicAccent ? 1ULL : 0ULL);
    h = HashCombine(h, cfg.muted ? 1ULL : 0ULL);
    h = HashCombine(h, cfg.fillModeCrop ? 1ULL : 0ULL);
    h = HashCombine(h, cfg.library.size());
    for (const auto& item : cfg.library) {
        h = HashWString(h, item.id);
        h = HashWString(h, item.thumbPath);
        h = HashCombine(h, item.width);
        h = HashCombine(h, item.height);
        h = HashCombine(h, item.fps);
        h = HashCombine(h, item.fileSizeBytes);
        h = HashCombine(h, item.dominantColorRgb);
        h = HashCombine(
            h,
            (item.isLivePhoto ? 1ULL : 0ULL) |
                (item.IsStaticImage() ? 2ULL : 0ULL) |
                (item.favorite ? 4ULL : 0ULL));
        const bool missing = callbacks_.isWallpaperMissing ? callbacks_.isWallpaperMissing(item.id) : false;
        h = HashCombine(h, missing ? 1ULL : 0ULL);
    }

    const uint64_t flags =
        (st.hasActiveWallpaper ? (1ULL << 0) : 0ULL) |
        (st.activeFileMissing ? (1ULL << 1) : 0ULL) |
        (st.mediaReady ? (1ULL << 2) : 0ULL) |
        (st.mediaError ? (1ULL << 3) : 0ULL) |
        (st.userPaused ? (1ULL << 4) : 0ULL) |
        (st.fullscreenPaused ? (1ULL << 5) : 0ULL) |
        (st.batteryPaused ? (1ULL << 6) : 0ULL) |
        (st.sessionLocked ? (1ULL << 7) : 0ULL) |
        (st.pauseOnFullscreen ? (1ULL << 8) : 0ULL) |
        (st.pauseOnMaximized ? (1ULL << 9) : 0ULL) |
        (st.pauseOnBattery ? (1ULL << 10) : 0ULL) |
        (st.syncLockScreen ? (1ULL << 11) : 0ULL) |
        (st.serviceInstalled ? (1ULL << 12) : 0ULL);
    h = HashCombine(h, flags);
    h = HashCombine(h, static_cast<uint64_t>(st.fullscreenPauseScope));
    h = HashCombine(h, static_cast<uint64_t>(static_cast<int64_t>(st.targetMonitorIndex)));
    h = HashCombine(h, st.monitors.size());
    for (const auto& mon : st.monitors) {
        h = HashWString(h, mon.monitorKey);
        h = HashWString(h, mon.activeWallpaperId);
        h = HashCombine(h, mon.isPrimary ? 1ULL : 0ULL);
    }
    return h;
}

bool GuiWindow::ItemMatchesCurrentFilters(const WallpaperItem& item, const CardLayout* precomputed) const {
    if (activeTab_ == SidebarTab::LiveVideo && item.IsStaticImage()) {
        return false;
    }
    if (activeTab_ == SidebarTab::Favorites && !item.favorite) {
        return false;
    }

    switch (activeFilter_) {
        case FilterPill::StaticOnly:
            if (!item.IsStaticImage()) return false;
            break;
        case FilterPill::LiveOnly:
            if (item.IsStaticImage()) return false;
            break;
        case FilterPill::FourK: {
            const bool meta4k = (item.width >= 3840 || item.height >= 2160);
            const std::wstring low = ToLowerCopy(item.name);
            const bool name4k = (precomputed && precomputed->title.find(L"4K") != std::wstring::npos) ||
                                low.find(L"3840x2160") != std::wstring::npos ||
                                low.find(L"4096x2160") != std::wstring::npos ||
                                low.find(L"2160p") != std::wstring::npos;
            if (!meta4k && !name4k) return false;
            break;
        }
        case FilterPill::Ultrawide: {
            const bool metaUw = item.width > 0 && item.height > 0 &&
                                (static_cast<uint64_t>(item.width) * 9 > static_cast<uint64_t>(item.height) * 17);
            const std::wstring low = ToLowerCopy(item.name);
            const bool nameUw = low.find(L"3440x1440") != std::wstring::npos ||
                                low.find(L"2560x1080") != std::wstring::npos ||
                                low.find(L"5120x1440") != std::wstring::npos ||
                                low.find(L"ultrawide") != std::wstring::npos;
            if (!metaUw && !nameUw) return false;
            break;
        }
        case FilterPill::All:
        default:
            break;
    }

    if (!searchQuery_.empty()) {
        const std::wstring q = ToLowerCopy(searchQuery_);
        const std::wstring rawLow = ToLowerCopy(item.name);
        const std::wstring titleLow = precomputed ? ToLowerCopy(precomputed->title) : rawLow;
        if (rawLow.find(q) == std::wstring::npos && titleLow.find(q) == std::wstring::npos) {
            return false;
        }
    }
    return true;
}

void GuiWindow::ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st) {
    const UiStrings& str = GetUiStrings(cfg.language);

    // Ensure valid selectedId_
    auto hasId = [&](const std::wstring& id) {
        return !id.empty() && std::any_of(cfg.library.begin(), cfg.library.end(), [&](const auto& it) {
            return it.id == id;
        });
    };
    if (!hasId(selectedId_)) {
        if (hasId(cfg.activeId)) {
            selectedId_ = cfg.activeId;
        } else if (!cfg.library.empty()) {
            selectedId_ = cfg.library.front().id;
        } else {
            selectedId_.clear();
        }
    }

    // Resolve dynamic theme tokens from selected wallpaper
    uint32_t selectedDominantRgb = 0;
    if (!selectedId_.empty()) {
        for (const auto& item : cfg.library) {
            if (item.id == selectedId_) {
                selectedDominantRgb = item.dominantColorRgb;
                if (selectedDominantRgb == 0) {
                    const auto* thumb = GetOrLoadThumbnail(item.id, item.thumbPath);
                    if (thumb) {
                        selectedDominantRgb = thumb->dominantRgb;
                    }
                }
                break;
            }
        }
    }
    theme_ = ResolveThemeTokens(cfg.dynamicAccent, selectedDominantRgb);

    // 1. 3-Pane Regions
    sidebarRect_ = D2D1::RectF(0.0f, 0.0f, kSidebarWidth, dipHeight_);
    inspectorRect_ = D2D1::RectF(dipWidth_ - kInspectorWidth, 0.0f, dipWidth_, dipHeight_);
    centerRect_ = D2D1::RectF(kSidebarWidth, 0.0f, dipWidth_ - kInspectorWidth, dipHeight_);

    // Left Sidebar Nav (5 items + bottom VI|EN switch)
    for (int i = 0; i < 5; ++i) {
        const float y = 76.0f + static_cast<float>(i) * 42.0f;
        navRects_[i] = D2D1::RectF(12.0f, y, kSidebarWidth - 12.0f, y + 36.0f);
    }
    const float langY1 = dipHeight_ - 14.0f;
    const float langY0 = langY1 - 28.0f;
    const float halfLangW = (kSidebarWidth - 28.0f - 4.0f) * 0.5f;
    langViRect_ = D2D1::RectF(14.0f, langY0, 14.0f + halfLangW, langY1);
    langEnRect_ = D2D1::RectF(14.0f + halfLangW + 4.0f, langY0, kSidebarWidth - 14.0f, langY1);

    // Center Workspace Toolbar + Content
    const float cPad = 20.0f;
    const float cLeft = centerRect_.left + cPad;
    const float cRight = centerRect_.right - cPad;

    const float addW = 138.0f;
    addBtnRect_ = D2D1::RectF(cRight - addW, 18.0f, cRight, 52.0f);
    searchBoxRect_ = D2D1::RectF(cLeft, 18.0f, addBtnRect_.left - 10.0f, 52.0f);
    searchClearRect_ = searchQuery_.empty()
        ? D2D1_RECT_F{}
        : D2D1::RectF(searchBoxRect_.right - 28.0f, searchBoxRect_.top + 4.0f, searchBoxRect_.right - 4.0f, searchBoxRect_.bottom - 4.0f);

    const std::wstring_view filterLabels[5] = {
        str.filterAll, str.filterStatic, str.filterLive, str.filter4k, str.filterUltrawide};
    float chipX = cLeft;
    for (int i = 0; i < 5; ++i) {
        float tw = 0.0f;
        float th = 0.0f;
        MeasureTextSize(smallFormat_.Get(), filterLabels[i], 140.0f, 26.0f, tw, th);
        const float w = std::clamp(std::ceil(tw) + 22.0f, 48.0f, 118.0f);
        filterChipRects_[i] = D2D1::RectF(chipX, 62.0f, chipX + w, 88.0f);
        chipX += w + 8.0f;
    }

    const bool isGalleryTab =
        (activeTab_ == SidebarTab::AllWallpapers || activeTab_ == SidebarTab::LiveVideo || activeTab_ == SidebarTab::Favorites);
    const float contentTop = isGalleryTab ? 100.0f : 78.0f;
    contentAreaRect_ = D2D1::RectF(cLeft, contentTop, cRight, dipHeight_ - 16.0f);

    // Populate Gallery Cards
    cards_.clear();
    monitorCards_.clear();
    monAllBtnRect_ = {};
    hasDropSlot_ = false;
    dropSlotRect_ = {};
    emptyDropRect_ = {};

    if (isGalleryTab) {
        const float areaW = (contentAreaRect_.right - contentAreaRect_.left) - 10.0f;
        const float gap = 14.0f;
        const int cols = std::max(2, static_cast<int>(std::floor((areaW + gap) / (190.0f + gap))));
        const float cardW = (areaW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float thumbW = cardW - kCardPadding * 2.0f;
        const float thumbH = std::round(thumbW * 9.0f / 16.0f);
        const float cardH = kCardPadding + thumbH + 30.0f;

        std::vector<CardLayout> filtered;
        for (const auto& src : cfg.library) {
            CardLayout cl;
            cl.id = src.id;
            cl.thumbPath = src.thumbPath;
            cl.favorite = src.favorite;
            cl.selected = (src.id == selectedId_);
            cl.mediaKind = src.IsStaticImage()
                ? CardMediaKind::StaticImage
                : (src.isLivePhoto ? CardMediaKind::LivePhoto : CardMediaKind::Video);

            std::wstring resTier;
            FormatCardDisplayInfo(src.name, src.width, src.height, cl.title, resTier);
            if (!ItemMatchesCurrentFilters(src, &cl)) {
                continue;
            }

            if (!resTier.empty() && src.fps > 0) {
                cl.cornerBadge = resTier + L" \u2022 " + std::to_wstring(src.fps) + L"FPS";
            } else if (!resTier.empty()) {
                cl.cornerBadge = resTier;
                if (src.IsStaticImage()) {
                    cl.cornerBadge += L" \u2022 ";
                    cl.cornerBadge += str.mediaStatic;
                }
            } else if (src.fps > 0) {
                cl.cornerBadge = std::to_wstring(src.fps) + L"FPS";
            } else if (cl.mediaKind == CardMediaKind::LivePhoto) {
                cl.cornerBadge = L"LIVE";
            } else {
                cl.cornerBadge = cl.mediaKind == CardMediaKind::StaticImage
                    ? std::wstring(str.mediaStatic)
                    : std::wstring(str.mediaVideo);
            }

            {
                float mw = 0.0f;
                float mh = 0.0f;
                MeasureTextSize(badgeFormat_.Get(), cl.cornerBadge, 140.0f, 18.0f, mw, mh);
                cl.cornerBadgeW = std::clamp(std::ceil(mw) + 14.0f, 40.0f, 128.0f);
            }

            if (!st.monitors.empty()) {
                std::wstring monNums;
                size_t matchCount = 0;
                for (size_t mi = 0; mi < st.monitors.size(); ++mi) {
                    if (st.monitors[mi].activeWallpaperId == cl.id) {
                        if (!monNums.empty()) monNums += L"\u00b7";
                        monNums += std::to_wstring(mi + 1);
                        ++matchCount;
                    }
                }
                if (matchCount > 0) {
                    cl.activeDesktop = true;
                    cl.statusBadge = (matchCount == st.monitors.size())
                        ? std::wstring(str.inUseBadge)
                        : (L"M" + monNums);
                }
            } else if (!cfg.activeId.empty() && src.id == cfg.activeId) {
                cl.activeDesktop = true;
                cl.statusBadge = std::wstring(str.inUseBadge);
            }

            if (cl.activeDesktop && !cl.statusBadge.empty()) {
                float bw = 0.0f;
                float bh = 0.0f;
                MeasureTextSize(badgeFormat_.Get(), cl.statusBadge, 110.0f, 18.0f, bw, bh);
                cl.statusBadgeW = std::clamp(std::ceil(bw) + 24.0f, 50.0f, 110.0f);
            }

            cl.dominantRgb = src.dominantColorRgb;
            if (const auto* thumb = GetOrLoadThumbnail(cl.id, cl.thumbPath)) {
                if (cl.dominantRgb == 0) cl.dominantRgb = thumb->dominantRgb;
            }
            cl.isFileMissing = callbacks_.isWallpaperMissing ? callbacks_.isWallpaperMissing(cl.id) : false;
            filtered.push_back(std::move(cl));
        }

        const int visibleCount = static_cast<int>(filtered.size());
        hasDropSlot_ = (visibleCount > 0) && (activeTab_ == SidebarTab::AllWallpapers) &&
                       (activeFilter_ == FilterPill::All) && searchQuery_.empty();
        const int totalTiles = visibleCount + (hasDropSlot_ ? 1 : 0);
        const int rows = totalTiles > 0 ? ((totalTiles + cols - 1) / cols) : 0;
        const float totalContentH = rows > 0 ? (rows * cardH + (rows - 1) * gap) : 0.0f;
        const float viewH = contentAreaRect_.bottom - contentAreaRect_.top;
        maxScrollY_ = std::max(0.0f, totalContentH - viewH);
        scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);

        for (int i = 0; i < visibleCount; ++i) {
            const int r = i / cols;
            const int c = i % cols;
            const float x = contentAreaRect_.left + static_cast<float>(c) * (cardW + gap);
            const float y = contentAreaRect_.top + static_cast<float>(r) * (cardH + gap) - scrollY_;

            CardLayout& cl = filtered[static_cast<size_t>(i)];
            cl.cardRect = D2D1::RectF(x, y, x + cardW, y + cardH);
            cl.thumbRect = D2D1::RectF(x + kCardPadding, y + kCardPadding, x + cardW - kCardPadding, y + kCardPadding + thumbH);
            cl.titleRect = D2D1::RectF(x + 10.0f, cl.thumbRect.bottom + 3.0f, x + cardW - 10.0f, y + cardH - 3.0f);
            cl.favRect = D2D1::RectF(cl.thumbRect.right - 28.0f, cl.thumbRect.top + 6.0f, cl.thumbRect.right - 6.0f, cl.thumbRect.top + 28.0f);
            cards_.push_back(std::move(cl));
        }

        if (hasDropSlot_) {
            const int r = visibleCount / cols;
            const int c = visibleCount % cols;
            const float x = contentAreaRect_.left + static_cast<float>(c) * (cardW + gap);
            const float y = contentAreaRect_.top + static_cast<float>(r) * (cardH + gap) - scrollY_;
            dropSlotRect_ = D2D1::RectF(x, y, x + cardW, y + cardH);
        } else if (visibleCount == 0 && activeTab_ == SidebarTab::AllWallpapers && searchQuery_.empty() && activeFilter_ == FilterPill::All) {
            emptyDropRect_ = D2D1::RectF(
                contentAreaRect_.left + 8.0f,
                contentAreaRect_.top + 12.0f,
                contentAreaRect_.right - 8.0f,
                contentAreaRect_.bottom - 12.0f);
        }
    } else if (activeTab_ == SidebarTab::MonitorSetup) {
        maxScrollY_ = 0.0f;
        scrollY_ = 0.0f;
        float allW = 0.0f;
        float allH = 0.0f;
        MeasureTextSize(smallFormat_.Get(), str.monApplyAllHint, 360.0f, 32.0f, allW, allH);
        const float btnW = std::clamp(std::ceil(allW) + 28.0f, 180.0f, cRight - cLeft);
        monAllBtnRect_ = D2D1::RectF(cLeft, 78.0f, cLeft + btnW, 110.0f);

        const float gridTop = 126.0f;
        const float areaW = cRight - cLeft;
        const float gap = 16.0f;
        const int cols = st.monitors.size() <= 1 ? 1 : 2;
        const float mCardW = cols == 1 ? std::min(380.0f, areaW) : (areaW - gap) * 0.5f;
        const float mThumbH = std::round((mCardW - 16.0f) * 9.0f / 16.0f);
        const float mCardH = 8.0f + mThumbH + 46.0f;

        for (size_t i = 0; i < st.monitors.size(); ++i) {
            const int r = static_cast<int>(i) / cols;
            const int c = static_cast<int>(i) % cols;
            const float x = cLeft + static_cast<float>(c) * (mCardW + gap);
            const float y = gridTop + static_cast<float>(r) * (mCardH + gap);

            MonitorCardLayout mcl;
            mcl.monitorIndex = static_cast<int>(i);
            mcl.cardRect = D2D1::RectF(x, y, x + mCardW, y + mCardH);
            mcl.thumbRect = D2D1::RectF(x + 8.0f, y + 8.0f, x + mCardW - 8.0f, y + 8.0f + mThumbH);
            mcl.isPrimary = st.monitors[i].isPrimary;
            mcl.targetSelected = (st.targetMonitorIndex == static_cast<int>(i));
            mcl.boundWallpaperId = st.monitors[i].activeWallpaperId;
            mcl.title = std::wstring(str.monitorPrefix) + std::to_wstring(i + 1);
            if (mcl.isPrimary) {
                mcl.title += L" \u2605 ";
                mcl.title += str.monPrimary;
            }
            mcl.boundName = std::wstring(str.monUnassigned);
            for (const auto& item : cfg.library) {
                if (item.id == mcl.boundWallpaperId) {
                    std::wstring dummyTier;
                    FormatCardDisplayInfo(item.name, item.width, item.height, mcl.boundName, dummyTier);
                    mcl.boundThumbPath = item.thumbPath;
                    break;
                }
            }
            monitorCards_.push_back(std::move(mcl));
        }
    } else if (activeTab_ == SidebarTab::Settings) {
        maxScrollY_ = 0.0f;
        scrollY_ = 0.0f;

        // Appearance card rows
        const float innerLeft = cLeft + 16.0f;
        const float innerRight = cRight - 16.0f;
        const float segW = std::min(190.0f, (innerRight - innerLeft - 16.0f) * 0.45f);
        settingsLangViRect_ = D2D1::RectF(innerRight - segW * 2.0f - 8.0f, 114.0f, innerRight - segW - 8.0f, 146.0f);
        settingsLangEnRect_ = D2D1::RectF(innerRight - segW, 114.0f, innerRight, 146.0f);

        settingsAccentMonoRect_ = D2D1::RectF(innerLeft, 184.0f, (innerLeft + innerRight - 10.0f) * 0.5f, 220.0f);
        settingsAccentDynamicRect_ = D2D1::RectF((innerLeft + innerRight + 10.0f) * 0.5f, 184.0f, innerRight, 220.0f);

        // System switches card
        const float swTop = 284.0f;
        const float swH = 38.0f;
        const float swGap = 8.0f;
        toggleBootRect_ = D2D1::RectF(innerLeft, swTop, innerRight, swTop + swH);
        toggleFullscreenRect_ = D2D1::RectF(innerLeft, swTop + (swH + swGap), innerRight, swTop + (swH + swGap) + swH);

        hasFullscreenSubRects_ = st.pauseOnFullscreen;
        if (hasFullscreenSubRects_) {
            const float chipY0 = toggleFullscreenRect_.bottom + 6.0f;
            const float chipY1 = chipY0 + 28.0f;
            const float chipW = (innerRight - innerLeft - 10.0f) * 0.5f;
            fullscreenScopeRect_ = D2D1::RectF(innerLeft, chipY0, innerLeft + chipW, chipY1);
            fullscreenMaximizedRect_ = D2D1::RectF(innerLeft + chipW + 10.0f, chipY0, innerRight, chipY1);
        } else {
            fullscreenScopeRect_ = {};
            fullscreenMaximizedRect_ = {};
        }

        const float nextY = hasFullscreenSubRects_ ? (fullscreenScopeRect_.bottom + swGap) : (toggleFullscreenRect_.bottom + swGap);
        toggleBatteryRect_ = D2D1::RectF(innerLeft, nextY, innerRight, nextY + swH);
        toggleLockSyncRect_ = D2D1::RectF(innerLeft, nextY + swH + swGap, innerRight, nextY + swH * 2.0f + swGap);
    }

    // Floating Notice Toast (center bottom inside content pane)
    if (!noticeText_.empty()) {
        const float maxBannerW = std::min(540.0f, (cRight - cLeft) - 16.0f);
        float tw = 0.0f;
        float th = 0.0f;
        MeasureTextSize(smallFormat_.Get(), noticeText_, maxBannerW - 36.0f, 50.0f, tw, th);
        const float bw = std::clamp(std::ceil(tw) + 36.0f, 180.0f, maxBannerW);
        const float bh = std::clamp(std::ceil(th) + 14.0f, 32.0f, 52.0f);
        const float bx = (centerRect_.left + centerRect_.right - bw) * 0.5f;
        const float by = dipHeight_ - bh - 20.0f;
        noticeRect_ = D2D1::RectF(bx, by, bx + bw, by + bh);
    } else {
        noticeRect_ = {};
    }

    // 3. Right Preview Inspector (300px)
    const float iPad = 16.0f;
    const float iLeft = inspectorRect_.left + iPad;
    const float iRight = inspectorRect_.right - iPad;
    const float iWidth = iRight - iLeft;
    const float prevH = std::round(iWidth * 9.0f / 16.0f);  // 268 * 9/16 = 151px
    inspPreviewRect_ = D2D1::RectF(iLeft, 48.0f, iRight, 48.0f + prevH);

    const float ctrlY0 = 330.0f;
    const float halfCtrlW = (iWidth - 8.0f) * 0.5f;
    inspPlayPauseRect_ = D2D1::RectF(iLeft, ctrlY0, iLeft + halfCtrlW, ctrlY0 + 30.0f);
    inspMuteRect_ = D2D1::RectF(iLeft + halfCtrlW + 8.0f, ctrlY0, iRight, ctrlY0 + 30.0f);
    inspFitCropRect_ = D2D1::RectF(iLeft, ctrlY0 + 38.0f, iRight, ctrlY0 + 68.0f);

    inspTargetRects_.clear();
    if (st.monitors.size() >= 2) {
        const size_t totalChips = 1 + std::min<size_t>(st.monitors.size(), 4);
        const float chipGap = 6.0f;
        const float chipW = (iWidth - chipGap * static_cast<float>(totalChips - 1)) / static_cast<float>(totalChips);
        const float chipY0 = 428.0f;
        for (size_t ci = 0; ci < totalChips; ++ci) {
            const float x0 = iLeft + static_cast<float>(ci) * (chipW + chipGap);
            inspTargetRects_.push_back(D2D1::RectF(x0, chipY0, x0 + chipW, chipY0 + 28.0f));
        }
    }

    const float applyY1 = dipHeight_ - 16.0f;
    const float applyY0 = applyY1 - 40.0f;
    inspApplyRect_ = D2D1::RectF(iLeft, applyY0, iRight, applyY1);

    const float secY1 = applyY0 - 8.0f;
    const float secY0 = secY1 - 32.0f;
    inspFavRect_ = D2D1::RectF(iLeft, secY0, iLeft + halfCtrlW, secY1);
    inspDeleteRect_ = D2D1::RectF(iLeft + halfCtrlW + 8.0f, secY0, iRight, secY1);
}

void GuiWindow::UpdateBackdropBrushes(uint32_t ambientRgb) {
    if (!renderTarget_) {
        return;
    }
    const bool needRebuild = !ambientBleedBrush_ || !thumbScrimBrush_ ||
                             brushCachedW_ != dipWidth_ || brushCachedH_ != dipHeight_ ||
                             cachedAmbientRgb_ != ambientRgb;
    if (!needRebuild) {
        return;
    }

    ambientBleedBrush_.Reset();
    {
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(ambientRgb, 0.14f)},
            {0.55f, HexColor(ambientRgb, 0.05f)},
            {1.0f, HexColor(ambientRgb, 0.0f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(kSidebarWidth * 0.5f, dipHeight_ * 0.25f),
                    D2D1::Point2F(0.0f, 0.0f),
                    kSidebarWidth * 1.4f,
                    dipHeight_ * 0.65f),
                coll.Get(),
                &ambientBleedBrush_);
        }
    }

    thumbScrimBrush_.Reset();
    {
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(kBgDarkGlassRgb, 0.0f)},
            {0.60f, HexColor(kBgDarkGlassRgb, 0.14f)},
            {1.0f, HexColor(kBgDarkGlassRgb, 0.58f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, 100.0f)),
                coll.Get(),
                &thumbScrimBrush_);
        }
    }

    brushCachedW_ = dipWidth_;
    brushCachedH_ = dipHeight_;
    cachedAmbientRgb_ = ambientRgb;
}

void GuiWindow::DrawNavIcon(int tabIndex, const D2D1_RECT_F& iconRect, uint32_t rgb, float alpha) {
    brush_->SetColor(HexColor(rgb, alpha));
    const float w = iconRect.right - iconRect.left;
    const float h = iconRect.bottom - iconRect.top;
    const float cx = (iconRect.left + iconRect.right) * 0.5f;
    const float cy = (iconRect.top + iconRect.bottom) * 0.5f;

    switch (tabIndex) {
        case 0: {  // 2x2 grid (All Wallpapers)
            const float cell = w * 0.36f;
            const float gap = w * 0.14f;
            const float x0 = cx - cell - gap * 0.5f;
            const float y0 = cy - cell - gap * 0.5f;
            for (int r = 0; r < 2; ++r) {
                for (int c = 0; c < 2; ++c) {
                    const D2D1_RECT_F rc = D2D1::RectF(
                        x0 + c * (cell + gap), y0 + r * (cell + gap),
                        x0 + c * (cell + gap) + cell, y0 + r * (cell + gap) + cell);
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rc, 1.5f, 1.5f), brush_.Get(), 1.3f);
                }
            }
            break;
        }
        case 1: {  // Play box (Live / Video)
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(iconRect, 3.0f, 3.0f), brush_.Get(), 1.3f);
            ComPtr<ID2D1PathGeometry> tri;
            ComPtr<ID2D1GeometrySink> sink;
            if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&tri)) && SUCCEEDED(tri->Open(&sink))) {
                sink->BeginFigure(D2D1::Point2F(cx - 2.0f, cy - 3.5f), D2D1_FIGURE_BEGIN_FILLED);
                sink->AddLine(D2D1::Point2F(cx + 3.5f, cy));
                sink->AddLine(D2D1::Point2F(cx - 2.0f, cy + 3.5f));
                sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                sink->Close();
                renderTarget_->FillGeometry(tri.Get(), brush_.Get());
            }
            break;
        }
        case 2: {  // Heart (Favorites)
            DrawHeartIcon(iconRect, false, rgb, alpha);
            break;
        }
        case 3: {  // Monitor Setup
            const D2D1_RECT_F scr = D2D1::RectF(iconRect.left, iconRect.top + 1.0f, iconRect.right, iconRect.bottom - 3.0f);
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(scr, 2.0f, 2.0f), brush_.Get(), 1.3f);
            renderTarget_->DrawLine(D2D1::Point2F(cx, scr.bottom), D2D1::Point2F(cx, iconRect.bottom), brush_.Get(), 1.3f);
            renderTarget_->DrawLine(D2D1::Point2F(cx - 4.0f, iconRect.bottom), D2D1::Point2F(cx + 4.0f, iconRect.bottom), brush_.Get(), 1.3f);
            break;
        }
        case 4:
        default: {  // Settings sliders
            for (int r = 0; r < 2; ++r) {
                const float y = iconRect.top + h * (r == 0 ? 0.30f : 0.72f);
                const float knobX = iconRect.left + w * (r == 0 ? 0.68f : 0.32f);
                renderTarget_->DrawLine(D2D1::Point2F(iconRect.left, y), D2D1::Point2F(iconRect.right, y), brush_.Get(), 1.3f);
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobX, y), 2.3f, 2.3f), brush_.Get());
            }
            break;
        }
    }
}

void GuiWindow::DrawHeartIcon(const D2D1_RECT_F& rect, bool filled, uint32_t rgb, float alpha) {
    if (!d2dFactory_) return;
    const float w = rect.right - rect.left;
    const float h = rect.bottom - rect.top;
    const float cx = (rect.left + rect.right) * 0.5f;
    const float top = rect.top + h * 0.16f;
    const float bot = rect.bottom - h * 0.10f;

    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2dFactory_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) {
        return;
    }

    sink->BeginFigure(D2D1::Point2F(cx, top + h * 0.18f), filled ? D2D1_FIGURE_BEGIN_FILLED : D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(cx - w * 0.18f, top - h * 0.08f),
        D2D1::Point2F(rect.left + w * 0.02f, top + h * 0.18f),
        D2D1::Point2F(rect.left + w * 0.10f, top + h * 0.42f)));
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(rect.left + w * 0.18f, top + h * 0.62f),
        D2D1::Point2F(cx - w * 0.10f, bot - h * 0.08f),
        D2D1::Point2F(cx, bot)));
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(cx + w * 0.10f, bot - h * 0.08f),
        D2D1::Point2F(rect.right - w * 0.18f, top + h * 0.62f),
        D2D1::Point2F(rect.right - w * 0.10f, top + h * 0.42f)));
    sink->AddBezier(D2D1::BezierSegment(
        D2D1::Point2F(rect.right - w * 0.02f, top + h * 0.18f),
        D2D1::Point2F(cx + w * 0.18f, top - h * 0.08f),
        D2D1::Point2F(cx, top + h * 0.18f)));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    sink->Close();

    brush_->SetColor(HexColor(rgb, alpha));
    if (filled) {
        renderTarget_->FillGeometry(path.Get(), brush_.Get());
    } else {
        renderTarget_->DrawGeometry(path.Get(), brush_.Get(), 1.35f);
    }
}

void GuiWindow::DrawThumbnailFilled(const D2D1_RECT_F& rect, float radius, const ThumbEntry* thumb, bool drawScrim) {
    if (thumb && thumb->brush) {
        const D2D1_SIZE_F bmpSz = thumb->bitmap->GetSize();
        if (bmpSz.width > 0.0f && bmpSz.height > 0.0f) {
            const float targetW = rect.right - rect.left;
            const float targetH = rect.bottom - rect.top;
            const float scale = std::max(targetW / bmpSz.width, targetH / bmpSz.height);
            const float drawW = bmpSz.width * scale;
            const float drawH = bmpSz.height * scale;
            const float ox = rect.left + (targetW - drawW) * 0.5f;
            const float oy = rect.top + (targetH - drawH) * 0.5f;
            thumb->brush->SetTransform(
                D2D1::Matrix3x2F::Scale(scale, scale) *
                D2D1::Matrix3x2F::Translation(ox, oy));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), thumb->brush.Get());
        }
    } else {
        brush_->SetColor(HexColor(theme_.bgCanvas));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), brush_.Get());
    }

    if (drawScrim && thumbScrimBrush_) {
        thumbScrimBrush_->SetStartPoint(D2D1::Point2F(0.0f, rect.top));
        thumbScrimBrush_->SetEndPoint(D2D1::Point2F(0.0f, rect.bottom));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rect, radius, radius), thumbScrimBrush_.Get());
    }
}

void GuiWindow::DrawSwitchRow(const D2D1_RECT_F& rowRect, std::wstring_view title, bool checked, bool hovered) {
    brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgCanvas, hovered ? 0.90f : 0.72f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const float pillW = 34.0f;
    const float pillH = 18.0f;
    const D2D1_RECT_F pillRect = D2D1::RectF(
        rowRect.right - 12.0f - pillW,
        (rowRect.top + rowRect.bottom - pillH) * 0.5f,
        rowRect.right - 12.0f,
        (rowRect.top + rowRect.bottom + pillH) * 0.5f);

    const D2D1_RECT_F labelRect = D2D1::RectF(rowRect.left + 12.0f, rowRect.top, pillRect.left - 8.0f, rowRect.bottom);
    brush_->SetColor(HexColor(checked ? theme_.textPrimary : theme_.textSecondary));
    renderTarget_->DrawTextW(
        title.data(), static_cast<UINT32>(title.size()),
        switchFormat_.Get(), labelRect, brush_.Get());

    brush_->SetColor(HexColor(checked ? theme_.accentPrimary : theme_.bgElevated));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), brush_.Get(), 1.0f);

    const float knobCx = checked ? (pillRect.right - 9.0f) : (pillRect.left + 9.0f);
    const float knobCy = (pillRect.top + pillRect.bottom) * 0.5f;
    brush_->SetColor(HexColor(checked ? theme_.accentOnPrimary : theme_.textPrimary));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), 6.2f, 6.2f), brush_.Get());
}

void GuiWindow::DrawSidebar(const RuntimeStatus& st, const AppConfig& cfg, const UiStrings& str) {
    if (ambientBleedBrush_) {
        renderTarget_->FillRectangle(sidebarRect_, ambientBleedBrush_.Get());
    }
    brush_->SetColor(HexColor(theme_.bgSidebar, kBgSidebarFrostedAlpha));
    renderTarget_->FillRectangle(sidebarRect_, brush_.Get());

    // Hairline right divider
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(
        D2D1::Point2F(sidebarRect_.right, 0.0f),
        D2D1::Point2F(sidebarRect_.right, dipHeight_),
        brush_.Get(),
        1.0f);

    // Top Brand Header (Lucascape prism badge)
    const D2D1_RECT_F brandBadge = D2D1::RectF(16.0f, 22.0f, 38.0f, 44.0f);
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(brandBadge, 6.0f, 6.0f), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, kBorderStrongAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(brandBadge, 6.0f, 6.0f), brush_.Get(), 1.0f);
    {
        ComPtr<ID2D1PathGeometry> prism;
        ComPtr<ID2D1GeometrySink> sink;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&prism)) && SUCCEEDED(prism->Open(&sink))) {
            sink->BeginFigure(D2D1::Point2F(27.0f, 26.5f), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddLine(D2D1::Point2F(32.8f, 37.5f));
            sink->AddLine(D2D1::Point2F(21.2f, 37.5f));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            brush_->SetColor(HexColor(theme_.accentPrimary));
            renderTarget_->DrawGeometry(prism.Get(), brush_.Get(), 1.4f);
        }
        renderTarget_->DrawLine(D2D1::Point2F(20.5f, 25.0f), D2D1::Point2F(31.5f, 39.5f), brush_.Get(), 1.1f);
    }

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        kAppTitle.data(), static_cast<UINT32>(kAppTitle.size()),
        titleFormat_.Get(),
        D2D1::RectF(46.0f, 18.0f, kSidebarWidth - 12.0f, 48.0f),
        brush_.Get());

    // Navigation items
    const std::wstring_view navLabels[5] = {
        str.navAllWallpapers, str.navLiveVideo, str.navFavorites, str.navMonitorSetup, str.navSettings};
    for (int i = 0; i < 5; ++i) {
        const bool isActive = (static_cast<int>(activeTab_) == i);
        const bool isHovered = (hoverTarget_ == HitTarget::NavItem && hoverItemIdx_ == i);
        const D2D1_RECT_F& nr = navRects_[i];

        if (isActive) {
            brush_->SetColor(HexColor(theme_.bgElevated));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(nr, kControlRadius, kControlRadius), brush_.Get());
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(nr, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
            brush_->SetColor(HexColor(theme_.accentPrimary));
            renderTarget_->FillRoundedRectangle(
                D2D1::RoundedRect(D2D1::RectF(nr.left + 2.0f, nr.top + 8.0f, nr.left + 4.5f, nr.bottom - 8.0f), 1.2f, 1.2f),
                brush_.Get());
        } else if (isHovered) {
            brush_->SetColor(HexColor(theme_.bgSurface));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(nr, kControlRadius, kControlRadius), brush_.Get());
        }

        const uint32_t fg = isActive ? theme_.textPrimary : (isHovered ? theme_.textPrimary : theme_.textSecondary);
        DrawNavIcon(i, D2D1::RectF(nr.left + 12.0f, nr.top + 11.0f, nr.left + 26.0f, nr.bottom - 11.0f),
                    isActive ? theme_.accentPrimary : fg, 1.0f);

        brush_->SetColor(HexColor(fg));
        renderTarget_->DrawTextW(
            navLabels[i].data(), static_cast<UINT32>(navLabels[i].size()),
            bodyFormat_.Get(),
            D2D1::RectF(nr.left + 36.0f, nr.top, nr.right - 8.0f, nr.bottom),
            brush_.Get());
    }

    // Sidebar Bottom Footer: Status + Quick VI | EN selector
    const float divY = dipHeight_ - 82.0f;
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(D2D1::Point2F(14.0f, divY), D2D1::Point2F(kSidebarWidth - 14.0f, divY), brush_.Get(), 1.0f);

    std::wstring_view stText;
    uint32_t stRgb = 0;
    ResolveStatusDisplay(st, str, stText, stRgb);
    brush_->SetColor(HexColor(stRgb));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(22.0f, divY + 20.0f), 3.5f, 3.5f), brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(
        stText.data(), static_cast<UINT32>(stText.size()),
        subtitleFormat_.Get(),
        D2D1::RectF(32.0f, divY + 8.0f, kSidebarWidth - 14.0f, divY + 32.0f),
        brush_.Get());

    auto drawLangChip = [&](const D2D1_RECT_F& r, std::wstring_view lbl, bool selected, bool hovered) {
        brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, kPillRadius, kPillRadius), brush_.Get());
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, kPillRadius, kPillRadius), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : theme_.textSecondary));
        renderTarget_->DrawTextW(lbl.data(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), r, brush_.Get());
    };
    drawLangChip(langViRect_, L"Ti\u1ebfng Vi\u1ec7t", cfg.language == AppLanguage::Vietnamese, hoverTarget_ == HitTarget::LangVi);
    drawLangChip(langEnRect_, L"English", cfg.language == AppLanguage::English, hoverTarget_ == HitTarget::LangEn);
}

void GuiWindow::DrawToolbar(const ui_tokens::UiStrings& str, size_t visibleCount) {
    // Search Bar (#222226 surface + hairline or accent focus border)
    const bool sHover = (hoverTarget_ == HitTarget::SearchBox);
    brush_->SetColor(HexColor(sHover ? theme_.bgElevated : theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(searchBoxRect_, kControlRadius, kControlRadius), brush_.Get());
    if (searchFocused_) {
        brush_->SetColor(HexColor(theme_.accentPrimary, 0.85f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(searchBoxRect_, kControlRadius, kControlRadius), brush_.Get(), 1.5f);
    } else {
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, sHover ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(searchBoxRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
    }

    // Search glass vector icon
    const float sx = searchBoxRect_.left + 16.0f;
    const float sy = (searchBoxRect_.top + searchBoxRect_.bottom) * 0.5f - 1.0f;
    brush_->SetColor(HexColor(searchFocused_ ? theme_.textPrimary : theme_.textSecondary));
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 4.8f, 4.8f), brush_.Get(), 1.3f);
    renderTarget_->DrawLine(D2D1::Point2F(sx + 3.4f, sy + 3.4f), D2D1::Point2F(sx + 6.8f, sy + 6.8f), brush_.Get(), 1.4f);

    const float textRight = searchQuery_.empty() ? (searchBoxRect_.right - 12.0f) : (searchClearRect_.left - 4.0f);
    const D2D1_RECT_F sTextRect = D2D1::RectF(searchBoxRect_.left + 32.0f, searchBoxRect_.top, textRight, searchBoxRect_.bottom);
    const std::wstring_view dispText = searchQuery_.empty() ? str.searchPlaceholder : std::wstring_view(searchQuery_);
    brush_->SetColor(HexColor(searchQuery_.empty() ? theme_.textMuted : theme_.textPrimary));
    renderTarget_->DrawTextW(dispText.data(), static_cast<UINT32>(dispText.size()), subtitleFormat_.Get(), sTextRect, brush_.Get());

    if (searchFocused_) {
        float qw = 0.0f;
        float qh = 0.0f;
        if (!searchQuery_.empty()) {
            MeasureTextSize(subtitleFormat_.Get(), searchQuery_, textRight - sTextRect.left, 24.0f, qw, qh);
        }
        const float caretX = std::min(textRight - 2.0f, sTextRect.left + qw + 1.0f);
        brush_->SetColor(HexColor(theme_.accentPrimary));
        renderTarget_->DrawLine(D2D1::Point2F(caretX, sy - 7.0f), D2D1::Point2F(caretX, sy + 8.0f), brush_.Get(), 1.4f);
    }

    if (!searchQuery_.empty()) {
        const bool clrHover = (hoverTarget_ == HitTarget::SearchClear);
        const float cx = (searchClearRect_.left + searchClearRect_.right) * 0.5f;
        const float cy = (searchClearRect_.top + searchClearRect_.bottom) * 0.5f;
        brush_->SetColor(HexColor(clrHover ? theme_.textPrimary : theme_.textSecondary));
        renderTarget_->DrawLine(D2D1::Point2F(cx - 4.0f, cy - 4.0f), D2D1::Point2F(cx + 4.0f, cy + 4.0f), brush_.Get(), 1.4f);
        renderTarget_->DrawLine(D2D1::Point2F(cx + 4.0f, cy - 4.0f), D2D1::Point2F(cx - 4.0f, cy + 4.0f), brush_.Get(), 1.4f);
    }

    // + Add Wallpaper button
    const bool addHovered = (hoverTarget_ == HitTarget::AddBtn);
    brush_->SetColor(HexColor(addHovered ? theme_.bgElevated : theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, addHovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(addBtnRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.addWallpaper.data(), static_cast<UINT32>(str.addWallpaper.size()), smallFormat_.Get(), addBtnRect_, brush_.Get());

    // Filter Pills row (#222226 bg)
    const std::wstring_view filterLabels[5] = {
        str.filterAll, str.filterStatic, str.filterLive, str.filter4k, str.filterUltrawide};
    for (int i = 0; i < 5; ++i) {
        const bool selected = (static_cast<int>(activeFilter_) == i);
        const bool hovered = (hoverTarget_ == HitTarget::FilterChip && hoverItemIdx_ == i);
        const D2D1_RECT_F& fr = filterChipRects_[i];
        brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fr, kPillRadius, kPillRadius), brush_.Get());
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, selected ? 0.0f : theme_.borderHairlineAlpha));
        if (!selected) {
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fr, kPillRadius, kPillRadius), brush_.Get(), 1.0f);
        }
        brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : (hovered ? theme_.textPrimary : theme_.textSecondary)));
        renderTarget_->DrawTextW(filterLabels[i].data(), static_cast<UINT32>(filterLabels[i].size()), smallFormat_.Get(), fr, brush_.Get());
    }

    // Subtle right count indicator
    if (filterChipRects_[4].right + 44.0f < centerRect_.right - 20.0f) {
        const std::wstring countStr = std::to_wstring(visibleCount);
        brush_->SetColor(HexColor(theme_.textMuted));
        renderTarget_->DrawTextW(
            countStr.c_str(), static_cast<UINT32>(countStr.size()),
            badgeFormat_.Get(),
            D2D1::RectF(centerRect_.right - 60.0f, 62.0f, centerRect_.right - 20.0f, 88.0f),
            brush_.Get());
    }
}

void GuiWindow::DrawGallery(const ui_tokens::UiStrings& str) {
    renderTarget_->PushAxisAlignedClip(contentAreaRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (cards_.empty()) {
        if (emptyDropRect_.right > emptyDropRect_.left) {
            const bool emptyHover = (hoverTarget_ == HitTarget::DropSlot);
            brush_->SetColor(HexColor(emptyHover ? theme_.bgElevated : theme_.bgSurface, 0.72f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(emptyDropRect_, kCardRadius, kCardRadius), brush_.Get());
            brush_->SetColor(HexColor(emptyHover ? theme_.accentPrimary : theme_.borderHairlineRgb, emptyHover ? 0.75f : kBorderStrongAlpha));
            renderTarget_->DrawRoundedRectangle(
                D2D1::RoundedRect(emptyDropRect_, kCardRadius, kCardRadius), brush_.Get(), 1.5f, dashedStroke_.Get());

            const float cx = (emptyDropRect_.left + emptyDropRect_.right) * 0.5f;
            const float cy = (emptyDropRect_.top + emptyDropRect_.bottom) * 0.5f - 24.0f;
            brush_->SetColor(HexColor(theme_.bgElevated));
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 22.0f, 22.0f), brush_.Get());
            brush_->SetColor(HexColor(theme_.accentPrimary));
            renderTarget_->DrawLine(D2D1::Point2F(cx - 8.0f, cy), D2D1::Point2F(cx + 8.0f, cy), brush_.Get(), 2.0f);
            renderTarget_->DrawLine(D2D1::Point2F(cx, cy - 8.0f), D2D1::Point2F(cx, cy + 8.0f), brush_.Get(), 2.0f);

            brush_->SetColor(HexColor(theme_.textSecondary));
            renderTarget_->DrawTextW(
                str.emptyLibrary.data(), static_cast<UINT32>(str.emptyLibrary.size()),
                smallFormat_.Get(),
                D2D1::RectF(emptyDropRect_.left + 28.0f, cy + 30.0f, emptyDropRect_.right - 28.0f, cy + 90.0f),
                brush_.Get());
        } else {
            brush_->SetColor(HexColor(theme_.textSecondary));
            renderTarget_->DrawTextW(
                str.emptyFiltered.data(), static_cast<UINT32>(str.emptyFiltered.size()),
                smallFormat_.Get(), contentAreaRect_, brush_.Get());
        }
    } else {
        for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
            const auto& card = cards_[static_cast<size_t>(i)];
            if (card.cardRect.bottom < contentAreaRect_.top || card.cardRect.top > contentAreaRect_.bottom) {
                continue;
            }

            const bool hovered = (hoverItemIdx_ == i && (hoverTarget_ == HitTarget::Card || hoverTarget_ == HitTarget::CardFavorite));
            brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgSurface));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get());

            const ThumbEntry* thumb = GetOrLoadThumbnail(card.id, card.thumbPath);
            DrawThumbnailFilled(card.thumbRect, 7.0f, thumb, /*drawScrim=*/true);

            // Top-left Active desktop status pill (dark glass + green dot)
            if (card.activeDesktop && !card.statusBadge.empty()) {
                const D2D1_RECT_F badgeR = D2D1::RectF(
                    card.thumbRect.left + 6.0f, card.thumbRect.top + 6.0f,
                    card.thumbRect.left + 6.0f + card.statusBadgeW, card.thumbRect.top + 24.0f);
                brush_->SetColor(HexColor(kBgDarkGlassRgb, 0.78f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(badgeR, 5.0f, 5.0f), brush_.Get());
                brush_->SetColor(HexColor(kStatusActiveRgb));
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(badgeR.left + 9.0f, (badgeR.top + badgeR.bottom) * 0.5f), 2.8f, 2.8f), brush_.Get());
                brush_->SetColor(HexColor(theme_.textPrimary));
                renderTarget_->DrawTextW(
                    card.statusBadge.c_str(), static_cast<UINT32>(card.statusBadge.size()),
                    badgeFormat_.Get(),
                    D2D1::RectF(badgeR.left + 15.0f, badgeR.top, badgeR.right - 4.0f, badgeR.bottom),
                    brush_.Get());
            }

            // Top-right Favorite button (visible when favorited or card hovered)
            if (card.favorite || hovered || card.selected) {
                const bool favHover = (hoverTarget_ == HitTarget::CardFavorite && hoverItemIdx_ == i);
                brush_->SetColor(HexColor(kBgDarkGlassRgb, favHover ? 0.90f : 0.72f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.favRect, 6.0f, 6.0f), brush_.Get());
                DrawHeartIcon(
                    D2D1::RectF(card.favRect.left + 5.0f, card.favRect.top + 5.0f, card.favRect.right - 5.0f, card.favRect.bottom - 5.0f),
                    card.favorite,
                    card.favorite ? kFavoriteHeartRgb : theme_.textPrimary,
                    1.0f);
            }

            // Bottom-right Dark Glass Metadata Badge (e.g., 4K • 60FPS / Missing)
            const std::wstring& brLabel = card.isFileMissing ? std::wstring(str.missingFileBadge) : card.cornerBadge;
            const float brW = card.isFileMissing ? 64.0f : card.cornerBadgeW;
            const D2D1_RECT_F brRect = D2D1::RectF(
                card.thumbRect.right - 6.0f - brW, card.thumbRect.bottom - 24.0f,
                card.thumbRect.right - 6.0f, card.thumbRect.bottom - 6.0f);
            brush_->SetColor(HexColor(card.isFileMissing ? kStatusErrorRgb : kBgDarkGlassRgb, card.isFileMissing ? 0.90f : kBgDarkGlassAlpha));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(brRect, 5.0f, 5.0f), brush_.Get());
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.12f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(brRect, 5.0f, 5.0f), brush_.Get(), 1.0f);
            brush_->SetColor(HexColor(card.isFileMissing ? theme_.textPrimary : theme_.textSecondary));
            renderTarget_->DrawTextW(brLabel.c_str(), static_cast<UINT32>(brLabel.size()), badgeFormat_.Get(), brRect, brush_.Get());

            // Card Title
            brush_->SetColor(HexColor(card.selected ? theme_.textPrimary : (hovered ? theme_.textPrimary : theme_.textSecondary)));
            renderTarget_->DrawTextW(card.title.c_str(), static_cast<UINT32>(card.title.size()), bodyFormat_.Get(), card.titleRect, brush_.Get());

            // 2px Crisp Active Ring (--accent-primary) when selected, else hairline border
            if (card.selected) {
                brush_->SetColor(HexColor(theme_.accentPrimary));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get(), kActiveRingWidth);
            } else {
                brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get(), 1.0f);
            }
        }

        if (hasDropSlot_ && dropSlotRect_.bottom >= contentAreaRect_.top && dropSlotRect_.top <= contentAreaRect_.bottom) {
            const bool slotHover = (hoverTarget_ == HitTarget::DropSlot);
            brush_->SetColor(HexColor(slotHover ? theme_.bgElevated : theme_.bgSurface, 0.55f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(dropSlotRect_, kCardRadius, kCardRadius), brush_.Get());
            brush_->SetColor(HexColor(slotHover ? theme_.accentPrimary : theme_.borderHairlineRgb, slotHover ? 0.8f : kBorderStrongAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(dropSlotRect_, kCardRadius, kCardRadius), brush_.Get(), 1.3f, dashedStroke_.Get());
            const float cx = (dropSlotRect_.left + dropSlotRect_.right) * 0.5f;
            const float cy = (dropSlotRect_.top + dropSlotRect_.bottom) * 0.5f - 10.0f;
            brush_->SetColor(HexColor(theme_.textSecondary));
            renderTarget_->DrawLine(D2D1::Point2F(cx - 7.0f, cy), D2D1::Point2F(cx + 7.0f, cy), brush_.Get(), 1.8f);
            renderTarget_->DrawLine(D2D1::Point2F(cx, cy - 7.0f), D2D1::Point2F(cx, cy + 7.0f), brush_.Get(), 1.8f);
            renderTarget_->DrawTextW(
                str.dropSlotHint.data(), static_cast<UINT32>(str.dropSlotHint.size()),
                smallFormat_.Get(),
                D2D1::RectF(dropSlotRect_.left + 8.0f, cy + 16.0f, dropSlotRect_.right - 8.0f, dropSlotRect_.bottom - 8.0f),
                brush_.Get());
        }
    }

    renderTarget_->PopAxisAlignedClip();

    // Subtle Scrollbar
    if (maxScrollY_ > 1.0f) {
        const float trackH = contentAreaRect_.bottom - contentAreaRect_.top;
        const float thumbH = std::max(30.0f, trackH * (trackH / (trackH + maxScrollY_)));
        const float thumbY = contentAreaRect_.top + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        const D2D1_RECT_F sb = D2D1::RectF(contentAreaRect_.right - 4.0f, thumbY, contentAreaRect_.right, thumbY + thumbH);
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.22f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sb, 2.0f, 2.0f), brush_.Get());
    }
}

void GuiWindow::DrawMonitorSetup(const RuntimeStatus& st, const ui_tokens::UiStrings& str) {
    const float cLeft = centerRect_.left + 20.0f;
    const float cRight = centerRect_.right - 20.0f;

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.monTitle.data(), static_cast<UINT32>(str.monTitle.size()), titleFormat_.Get(),
                             D2D1::RectF(cLeft, 20.0f, cRight, 44.0f), brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(str.monSubtitle.data(), static_cast<UINT32>(str.monSubtitle.size()), subtitleFormat_.Get(),
                             D2D1::RectF(cLeft, 44.0f, cRight, 66.0f), brush_.Get());

    const bool allSel = (st.targetMonitorIndex < 0);
    const bool allHover = (hoverTarget_ == HitTarget::MonTargetAll);
    brush_->SetColor(HexColor(allSel ? theme_.accentPrimary : (allHover ? theme_.bgElevated : theme_.bgSurface)));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(monAllBtnRect_, kControlRadius, kControlRadius), brush_.Get());
    if (!allSel) {
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(monAllBtnRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
    }
    brush_->SetColor(HexColor(allSel ? theme_.accentOnPrimary : theme_.textPrimary));
    renderTarget_->DrawTextW(str.monApplyAllHint.data(), static_cast<UINT32>(str.monApplyAllHint.size()), smallFormat_.Get(), monAllBtnRect_, brush_.Get());

    for (size_t i = 0; i < monitorCards_.size(); ++i) {
        const auto& mc = monitorCards_[i];
        const bool hovered = (hoverTarget_ == HitTarget::MonTargetCard && hoverItemIdx_ == static_cast<int>(i));
        brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgSurface));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get());

        const ThumbEntry* thumb = GetOrLoadThumbnail(mc.boundWallpaperId, mc.boundThumbPath);
        DrawThumbnailFilled(mc.thumbRect, 7.0f, thumb, /*drawScrim=*/true);

        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(mc.title.c_str(), static_cast<UINT32>(mc.title.size()), bodyFormat_.Get(),
                                 D2D1::RectF(mc.cardRect.left + 12.0f, mc.thumbRect.bottom + 4.0f, mc.cardRect.right - 12.0f, mc.thumbRect.bottom + 24.0f),
                                 brush_.Get());
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(mc.boundName.c_str(), static_cast<UINT32>(mc.boundName.size()), subtitleFormat_.Get(),
                                 D2D1::RectF(mc.cardRect.left + 12.0f, mc.thumbRect.bottom + 24.0f, mc.cardRect.right - 12.0f, mc.cardRect.bottom - 4.0f),
                                 brush_.Get());

        if (mc.targetSelected) {
            brush_->SetColor(HexColor(theme_.accentPrimary));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get(), kActiveRingWidth);
        } else {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get(), 1.0f);
        }
    }
}

void GuiWindow::DrawSettings(const RuntimeStatus& st, const AppConfig& cfg, const ui_tokens::UiStrings& str) {
    const float cLeft = centerRect_.left + 20.0f;
    const float cRight = centerRect_.right - 20.0f;

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.settingsTitle.data(), static_cast<UINT32>(str.settingsTitle.size()), titleFormat_.Get(),
                             D2D1::RectF(cLeft, 20.0f, cRight, 48.0f), brush_.Get());

    // Section 1: Appearance & Language Card
    const D2D1_RECT_F appCard = D2D1::RectF(cLeft, 68.0f, cRight, 236.0f);
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(appCard, kCardRadius, kCardRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(appCard, kCardRadius, kCardRadius), brush_.Get(), 1.0f);

    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(str.settingsAppearance.data(), static_cast<UINT32>(str.settingsAppearance.size()), subtitleFormat_.Get(),
                             D2D1::RectF(cLeft + 16.0f, 80.0f, cRight - 16.0f, 102.0f), brush_.Get());
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.settingsLanguage.data(), static_cast<UINT32>(str.settingsLanguage.size()), bodyFormat_.Get(),
                             D2D1::RectF(cLeft + 16.0f, 114.0f, settingsLangViRect_.left - 12.0f, 146.0f), brush_.Get());

    auto drawSeg = [&](const D2D1_RECT_F& r, std::wstring_view lbl, bool selected, bool hovered) {
        brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgCanvas)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get());
        if (!selected) {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
        }
        brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : theme_.textPrimary));
        renderTarget_->DrawTextW(lbl.data(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), r, brush_.Get());
    };
    drawSeg(settingsLangViRect_, L"Ti\u1ebfng Vi\u1ec7t", cfg.language == AppLanguage::Vietnamese, hoverTarget_ == HitTarget::LangVi);
    drawSeg(settingsLangEnRect_, L"English", cfg.language == AppLanguage::English, hoverTarget_ == HitTarget::LangEn);

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.settingsAccent.data(), static_cast<UINT32>(str.settingsAccent.size()), bodyFormat_.Get(),
                             D2D1::RectF(cLeft + 16.0f, 154.0f, cRight - 16.0f, 178.0f), brush_.Get());
    drawSeg(settingsAccentMonoRect_, str.accentMonochrome, !cfg.dynamicAccent, hoverTarget_ == HitTarget::SettingAccentMono);
    drawSeg(settingsAccentDynamicRect_, str.accentDynamic, cfg.dynamicAccent, hoverTarget_ == HitTarget::SettingAccentDynamic);

    // Section 2: System & Power Card
    const float sysBot = toggleLockSyncRect_.bottom + 16.0f;
    const D2D1_RECT_F sysCard = D2D1::RectF(cLeft, 248.0f, cRight, sysBot);
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sysCard, kCardRadius, kCardRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(sysCard, kCardRadius, kCardRadius), brush_.Get(), 1.0f);

    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(str.settingsSystem.data(), static_cast<UINT32>(str.settingsSystem.size()), subtitleFormat_.Get(),
                             D2D1::RectF(cLeft + 16.0f, 256.0f, cRight - 16.0f, 276.0f), brush_.Get());

    DrawSwitchRow(toggleBootRect_, str.toggleAutoStart, st.serviceInstalled, hoverTarget_ == HitTarget::ToggleInstantBoot);
    DrawSwitchRow(toggleFullscreenRect_, str.toggleAutoPauseFs, st.pauseOnFullscreen, hoverTarget_ == HitTarget::ToggleFullscreenPause);
    if (hasFullscreenSubRects_) {
        const std::wstring_view scLbl = (st.fullscreenPauseScope == FullscreenPauseScope::PerMonitor)
            ? str.scopePerMonitor
            : str.scopeAllMonitors;
        const std::wstring_view mxLbl = st.pauseOnMaximized ? str.includeMaximized : str.onlyTrueFullscreen;
        drawSeg(fullscreenScopeRect_, scLbl, false, hoverTarget_ == HitTarget::ToggleFullscreenScope);
        drawSeg(fullscreenMaximizedRect_, mxLbl, st.pauseOnMaximized, hoverTarget_ == HitTarget::TogglePauseMaximized);
    }
    DrawSwitchRow(toggleBatteryRect_, str.togglePauseBattery, st.pauseOnBattery, hoverTarget_ == HitTarget::ToggleBatteryPause);
    DrawSwitchRow(toggleLockSyncRect_, str.toggleSyncLockScreen, st.syncLockScreen, hoverTarget_ == HitTarget::ToggleSyncLockScreen);
}

void GuiWindow::DrawInspector(const AppConfig& cfg, const RuntimeStatus& st, const UiStrings& str) {
    brush_->SetColor(HexColor(theme_.bgSidebar));
    renderTarget_->FillRectangle(inspectorRect_, brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(D2D1::Point2F(inspectorRect_.left, 0.0f), D2D1::Point2F(inspectorRect_.left, dipHeight_), brush_.Get(), 1.0f);

    const float iLeft = inspPreviewRect_.left;
    const float iRight = inspPreviewRect_.right;

    // Header + Accent swatch pill
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        str.inspectorHeader.data(), static_cast<UINT32>(str.inspectorHeader.size()),
        bodyFormat_.Get(),
        D2D1::RectF(iLeft, 16.0f, iRight - 72.0f, 40.0f),
        brush_.Get());

    const std::wstring hexLbl = FormatHexColorLabel(theme_.accentPrimary);
    const D2D1_RECT_F swPill = D2D1::RectF(iRight - 70.0f, 18.0f, iRight, 38.0f);
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(swPill, 5.0f, 5.0f), brush_.Get());
    brush_->SetColor(HexColor(theme_.accentPrimary));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(swPill.left + 10.0f, 28.0f), 4.0f, 4.0f), brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(
        hexLbl.c_str(), static_cast<UINT32>(hexLbl.size()),
        badgeFormat_.Get(),
        D2D1::RectF(swPill.left + 15.0f, swPill.top, swPill.right - 4.0f, swPill.bottom),
        brush_.Get());

    const WallpaperItem* sel = nullptr;
    for (const auto& item : cfg.library) {
        if (item.id == selectedId_) {
            sel = &item;
            break;
        }
    }
    if (!sel) {
        brush_->SetColor(HexColor(theme_.bgSurface));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspPreviewRect_, kCardRadius, kCardRadius), brush_.Get());
        brush_->SetColor(HexColor(theme_.textMuted));
        renderTarget_->DrawTextW(
            str.inspectorEmpty.data(), static_cast<UINT32>(str.inspectorEmpty.size()),
            smallFormat_.Get(),
            D2D1::RectF(iLeft + 12.0f, inspPreviewRect_.bottom + 16.0f, iRight - 12.0f, inspPreviewRect_.bottom + 80.0f),
            brush_.Get());
        return;
    }

    const ThumbEntry* thumb = GetOrLoadThumbnail(sel->id, sel->thumbPath);
    DrawThumbnailFilled(inspPreviewRect_, kCardRadius, thumb, /*drawScrim=*/false);
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(inspPreviewRect_, kCardRadius, kCardRadius), brush_.Get(), 1.0f);

    std::wstring dispTitle;
    std::wstring resTier;
    FormatCardDisplayInfo(sel->name, sel->width, sel->height, dispTitle, resTier);
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        dispTitle.c_str(), static_cast<UINT32>(dispTitle.size()),
        titleFormat_.Get(),
        D2D1::RectF(iLeft, inspPreviewRect_.bottom + 12.0f, iRight, inspPreviewRect_.bottom + 36.0f),
        brush_.Get());

    const std::wstring_view kindStr = sel->IsStaticImage()
        ? str.mediaStatic
        : (sel->isLivePhoto ? str.mediaLivePhoto : str.mediaVideo);
    std::wstring subMeta = std::wstring(kindStr);
    if (!resTier.empty()) {
        subMeta += L" \u2022 " + resTier;
    }
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(
        subMeta.c_str(), static_cast<UINT32>(subMeta.size()),
        subtitleFormat_.Get(),
        D2D1::RectF(iLeft, inspPreviewRect_.bottom + 34.0f, iRight, inspPreviewRect_.bottom + 52.0f),
        brush_.Get());

    // Metadata box
    const D2D1_RECT_F metaBox = D2D1::RectF(iLeft, 258.0f, iRight, 318.0f);
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(metaBox, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(metaBox, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const std::wstring resVal = (sel->width > 0 && sel->height > 0)
        ? (std::to_wstring(sel->width) + L"\u00d7" + std::to_wstring(sel->height))
        : (resTier.empty() ? std::wstring(str.metaUnknown) : resTier);
    const std::wstring fpsVal = sel->IsStaticImage()
        ? std::wstring(str.metaStillFrame)
        : (sel->fps > 0 ? (std::to_wstring(sel->fps) + L" FPS") : std::wstring(str.metaUnknown));
    const std::wstring sizeVal = FormatFileSizeLabel(sel->fileSizeBytes, str);

    auto drawMetaCol = [&](float x0, float x1, std::wstring_view k, const std::wstring& v) {
        brush_->SetColor(HexColor(theme_.textMuted));
        renderTarget_->DrawTextW(k.data(), static_cast<UINT32>(k.size()), badgeFormat_.Get(), D2D1::RectF(x0, 266.0f, x1, 284.0f), brush_.Get());
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(v.c_str(), static_cast<UINT32>(v.size()), smallFormat_.Get(), D2D1::RectF(x0, 286.0f, x1, 308.0f), brush_.Get());
    };
    const float colW = (iRight - iLeft) / 3.0f;
    drawMetaCol(iLeft + 4.0f, iLeft + colW, str.metaResolution, resVal);
    drawMetaCol(iLeft + colW, iLeft + colW * 2.0f, str.metaFrameRate, fpsVal);
    drawMetaCol(iLeft + colW * 2.0f, iRight - 4.0f, str.metaFileSize, sizeVal);

    // Playback & Fit Controls
    auto drawMiniBtn = [&](const D2D1_RECT_F& r, std::wstring_view lbl, bool active, bool hovered, bool danger = false) {
        brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgSurface));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get());
        brush_->SetColor(HexColor(active ? theme_.accentPrimary : theme_.borderHairlineRgb, active ? 0.55f : theme_.borderHairlineAlpha));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(danger && hovered ? kStatusErrorRgb : (active ? theme_.textPrimary : theme_.textSecondary)));
        renderTarget_->DrawTextW(lbl.data(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), r, brush_.Get());
    };
    drawMiniBtn(inspPlayPauseRect_, st.userPaused ? str.btnPlay : str.btnPause, !st.userPaused, hoverTarget_ == HitTarget::InspectorPlayPause);
    drawMiniBtn(inspMuteRect_, cfg.muted ? str.btnMuted : str.btnSoundOn, !cfg.muted, hoverTarget_ == HitTarget::InspectorMute);
    drawMiniBtn(inspFitCropRect_, cfg.fillModeCrop ? str.btnCropFill : str.btnFitBars, cfg.fillModeCrop, hoverTarget_ == HitTarget::InspectorFitCrop);

    // Target Monitor Selector (when 2+ monitors)
    if (!inspTargetRects_.empty()) {
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(
            str.inspectorTarget.data(), static_cast<UINT32>(str.inspectorTarget.size()),
            subtitleFormat_.Get(),
            D2D1::RectF(iLeft, 406.0f, iRight, 424.0f),
            brush_.Get());

        for (size_t ci = 0; ci < inspTargetRects_.size(); ++ci) {
            const int monIdx = static_cast<int>(ci) - 1;
            const bool selected = (st.targetMonitorIndex == monIdx);
            const bool hovered = (hoverTarget_ == HitTarget::InspectorTargetChip && hoverItemIdx_ == static_cast<int>(ci));
            const std::wstring lbl = (ci == 0)
                ? std::wstring(str.inspectorAllMonitors)
                : (L"M" + std::to_wstring(ci) + (st.monitors[ci - 1].isPrimary ? L"\u2605" : L""));
            brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspTargetRects_[ci], kPillRadius, kPillRadius), brush_.Get());
            if (!selected) {
                brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(inspTargetRects_[ci], kPillRadius, kPillRadius), brush_.Get(), 1.0f);
            }
            brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : theme_.textPrimary));
            renderTarget_->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), badgeFormat_.Get(), inspTargetRects_[ci], brush_.Get());
        }
    }

    // Bottom Favorite / Delete + Prominent Apply Wallpaper CTA
    drawMiniBtn(inspFavRect_, sel->favorite ? str.btnUnfavorite : str.btnFavorite, sel->favorite, hoverTarget_ == HitTarget::InspectorFavorite);
    drawMiniBtn(inspDeleteRect_, str.btnDelete, false, hoverTarget_ == HitTarget::InspectorDelete, /*danger=*/true);

    const bool applyHover = (hoverTarget_ == HitTarget::InspectorApply);
    brush_->SetColor(HexColor(theme_.accentPrimary, applyHover ? 0.88f : 1.0f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspApplyRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.accentOnPrimary));
    renderTarget_->DrawTextW(
        str.btnApplyWallpaper.data(), static_cast<UINT32>(str.btnApplyWallpaper.size()),
        sectionFormat_.Get(), inspApplyRect_, brush_.Get());
}

void GuiWindow::Render() {
    if (!EnsureRenderTarget()) {
        return;
    }

    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    const UiStrings& str = GetUiStrings(cfg.language);

    PruneThumbCache(cfg);
    ComputeLayout(cfg, st);
    UpdateBackdropBrushes(theme_.ambientBleedRgb);
    lastUiSignature_ = ComputeUiSignature(cfg, st);

    renderTarget_->BeginDraw();
    renderTarget_->Clear(HexColor(theme_.bgCanvas));

    DrawSidebar(st, cfg, str);

    if (activeTab_ == SidebarTab::MonitorSetup) {
        DrawMonitorSetup(st, str);
    } else if (activeTab_ == SidebarTab::Settings) {
        DrawSettings(st, cfg, str);
    } else {
        DrawToolbar(str, cards_.size());
        DrawGallery(str);
    }

    DrawInspector(cfg, st, str);

    if (!noticeText_.empty() && noticeRect_.right > noticeRect_.left) {
        const bool noticeHover = (hoverTarget_ == HitTarget::NoticeBanner);
        brush_->SetColor(HexColor(noticeHover ? theme_.bgElevated : theme_.bgSurface, 0.96f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(noticeRect_, kControlRadius, kControlRadius), brush_.Get());
        brush_->SetColor(HexColor(theme_.accentPrimary, 0.65f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(noticeRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(
            noticeText_.c_str(), static_cast<UINT32>(noticeText_.size()),
            smallFormat_.Get(), noticeRect_, brush_.Get());
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        ReleaseAllD2dResources();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

GuiWindow::HitTarget GuiWindow::HitTest(float dipX, float dipY, int* outIdx) const noexcept {
    if (outIdx) *outIdx = -1;

    if (!noticeText_.empty() && PointInRect(dipX, dipY, noticeRect_)) {
        return HitTarget::NoticeBanner;
    }

    // Left Sidebar
    for (int i = 0; i < 5; ++i) {
        if (PointInRect(dipX, dipY, navRects_[i])) {
            if (outIdx) *outIdx = i;
            return HitTarget::NavItem;
        }
    }
    if (PointInRect(dipX, dipY, langViRect_)) return HitTarget::LangVi;
    if (PointInRect(dipX, dipY, langEnRect_)) return HitTarget::LangEn;

    // Right Inspector
    if (PointInRect(dipX, dipY, inspApplyRect_)) return HitTarget::InspectorApply;
    if (PointInRect(dipX, dipY, inspFavRect_)) return HitTarget::InspectorFavorite;
    if (PointInRect(dipX, dipY, inspDeleteRect_)) return HitTarget::InspectorDelete;
    if (PointInRect(dipX, dipY, inspPlayPauseRect_)) return HitTarget::InspectorPlayPause;
    if (PointInRect(dipX, dipY, inspMuteRect_)) return HitTarget::InspectorMute;
    if (PointInRect(dipX, dipY, inspFitCropRect_)) return HitTarget::InspectorFitCrop;
    for (size_t i = 0; i < inspTargetRects_.size(); ++i) {
        if (PointInRect(dipX, dipY, inspTargetRects_[i])) {
            if (outIdx) *outIdx = static_cast<int>(i);
            return HitTarget::InspectorTargetChip;
        }
    }

    // Center Views
    if (activeTab_ == SidebarTab::MonitorSetup) {
        if (PointInRect(dipX, dipY, monAllBtnRect_)) return HitTarget::MonTargetAll;
        for (size_t i = 0; i < monitorCards_.size(); ++i) {
            if (PointInRect(dipX, dipY, monitorCards_[i].cardRect)) {
                if (outIdx) *outIdx = static_cast<int>(i);
                return HitTarget::MonTargetCard;
            }
        }
        return HitTarget::None;
    }

    if (activeTab_ == SidebarTab::Settings) {
        if (PointInRect(dipX, dipY, settingsLangViRect_)) return HitTarget::LangVi;
        if (PointInRect(dipX, dipY, settingsLangEnRect_)) return HitTarget::LangEn;
        if (PointInRect(dipX, dipY, settingsAccentMonoRect_)) return HitTarget::SettingAccentMono;
        if (PointInRect(dipX, dipY, settingsAccentDynamicRect_)) return HitTarget::SettingAccentDynamic;
        if (PointInRect(dipX, dipY, toggleBootRect_)) return HitTarget::ToggleInstantBoot;
        if (hasFullscreenSubRects_ && PointInRect(dipX, dipY, fullscreenScopeRect_)) return HitTarget::ToggleFullscreenScope;
        if (hasFullscreenSubRects_ && PointInRect(dipX, dipY, fullscreenMaximizedRect_)) return HitTarget::TogglePauseMaximized;
        if (PointInRect(dipX, dipY, toggleFullscreenRect_)) return HitTarget::ToggleFullscreenPause;
        if (PointInRect(dipX, dipY, toggleBatteryRect_)) return HitTarget::ToggleBatteryPause;
        if (PointInRect(dipX, dipY, toggleLockSyncRect_)) return HitTarget::ToggleSyncLockScreen;
        return HitTarget::None;
    }

    // Toolbar & Gallery
    if (!searchQuery_.empty() && PointInRect(dipX, dipY, searchClearRect_)) return HitTarget::SearchClear;
    if (PointInRect(dipX, dipY, searchBoxRect_)) return HitTarget::SearchBox;
    if (PointInRect(dipX, dipY, addBtnRect_)) return HitTarget::AddBtn;
    for (int i = 0; i < 5; ++i) {
        if (PointInRect(dipX, dipY, filterChipRects_[i])) {
            if (outIdx) *outIdx = i;
            return HitTarget::FilterChip;
        }
    }

    if (PointInRect(dipX, dipY, contentAreaRect_)) {
        if (cards_.empty() && PointInRect(dipX, dipY, emptyDropRect_)) {
            return HitTarget::DropSlot;
        }
        for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
            const auto& card = cards_[static_cast<size_t>(i)];
            if (PointInRect(dipX, dipY, card.cardRect)) {
                if (outIdx) *outIdx = i;
                if (PointInRect(dipX, dipY, card.favRect)) {
                    return HitTarget::CardFavorite;
                }
                return HitTarget::Card;
            }
        }
        if (hasDropSlot_ && PointInRect(dipX, dipY, dropSlotRect_)) {
            return HitTarget::DropSlot;
        }
    }

    return HitTarget::None;
}

void GuiWindow::ShowCardAssignMenu(const std::wstring& cardId, POINT screenPt) {
    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    if (st.monitors.size() < 2 || cardId.empty()) {
        return;
    }

    const UiStrings& str = GetUiStrings(cfg.language);
    HMENU menu = ::CreatePopupMenu();
    if (!menu) return;

    bool allShareCard = true;
    for (const auto& mon : st.monitors) {
        if (mon.activeWallpaperId != cardId) {
            allShareCard = false;
            break;
        }
    }

    constexpr UINT kCmdAllMonitors = 1;
    constexpr UINT kCmdMonitorBase = 100;
    const std::wstring allLabel(str.menuAssignAll);
    ::AppendMenuW(menu, MF_STRING | (allShareCard ? MF_CHECKED : 0), kCmdAllMonitors, allLabel.c_str());
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    for (size_t i = 0; i < st.monitors.size(); ++i) {
        std::wstring label = std::wstring(str.menuAssignMonPrefix) + std::to_wstring(i + 1);
        if (st.monitors[i].isPrimary) label += L" \u2605";
        const bool monMatches = (st.monitors[i].activeWallpaperId == cardId);
        ::AppendMenuW(menu, MF_STRING | (monMatches ? MF_CHECKED : 0), kCmdMonitorBase + static_cast<UINT>(i), label.c_str());
    }

    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd_, nullptr));
    ::DestroyMenu(menu);

    if (cmd == 0 || !callbacks_.onAssignWallpaper) return;
    if (cmd == kCmdAllMonitors) {
        callbacks_.onAssignWallpaper(cardId, -1);
        Refresh();
    } else if (cmd >= kCmdMonitorBase && (cmd - kCmdMonitorBase) < st.monitors.size()) {
        callbacks_.onAssignWallpaper(cardId, static_cast<int>(cmd - kCmdMonitorBase));
        Refresh();
    }
}

void GuiWindow::OpenMediaPickerDialog() {
    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const UiStrings& str = GetUiStrings(cfg.language);

    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return;
    }

    const std::wstring fAll(str.dialogFilterAll);
    const std::wstring fVid(str.dialogFilterVideo);
    const std::wstring fStatic(str.dialogFilterStatic);
    const std::wstring fAny(str.dialogFilterAny);
    const std::wstring dlgTitle(str.dialogTitle);

    const COMDLG_FILTERSPEC filters[] = {
        {fAll.c_str(), L"*.mp4;*.mov;*.m4v;*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.tif;*.tiff;*.heic"},
        {fVid.c_str(), L"*.mp4;*.mov;*.m4v;*.heic;*.jpg;*.jpeg"},
        {fStatic.c_str(), L"*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.tif;*.tiff;*.heic"},
        {fAny.c_str(), L"*.*"}
    };
    dlg->SetFileTypes(ARRAYSIZE(filters), filters);
    dlg->SetTitle(dlgTitle.c_str());

    DWORD flags = 0;
    if (SUCCEEDED(dlg->GetOptions(&flags))) {
        dlg->SetOptions(flags | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_ALLOWMULTISELECT);
    }

    if (SUCCEEDED(dlg->Show(hwnd_))) {
        ComPtr<IShellItemArray> items;
        if (SUCCEEDED(dlg->GetResults(&items)) && items) {
            DWORD count = 0;
            items->GetCount(&count);
            std::vector<std::wstring> selected;
            selected.reserve(count);
            for (DWORD i = 0; i < count; ++i) {
                ComPtr<IShellItem> item;
                if (SUCCEEDED(items->GetItemAt(i, &item)) && item) {
                    PWSTR filePath = nullptr;
                    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &filePath)) && filePath) {
                        selected.emplace_back(filePath);
                        ::CoTaskMemFree(filePath);
                    }
                }
            }
            if (!selected.empty() && callbacks_.onAddInputs) {
                callbacks_.onAddInputs(selected);
                Refresh();
            }
        }
    }
}

void GuiWindow::ApplySelectedOrTarget() {
    if (selectedId_.empty() || !callbacks_.onAssignWallpaper) {
        return;
    }
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    const int targetMon = st.monitors.size() >= 2 ? st.targetMonitorIndex : -1;
    callbacks_.onAssignWallpaper(selectedId_, targetMon);
    Refresh();
}

void GuiWindow::PasteSearchFromClipboard() {
    if (!::OpenClipboard(hwnd_)) {
        return;
    }
    if (HANDLE hData = ::GetClipboardData(CF_UNICODETEXT)) {
        if (const wchar_t* text = static_cast<const wchar_t*>(::GlobalLock(hData))) {
            std::wstring clean;
            for (const wchar_t* p = text; *p != L'\0' && clean.size() < 64; ++p) {
                if (*p >= 32 && *p != L'\r' && *p != L'\n') {
                    clean.push_back(*p);
                }
            }
            if (searchQuery_.size() + clean.size() <= 64) {
                searchQuery_ += clean;
            }
            ::GlobalUnlock(hData);
        }
    }
    ::CloseClipboard();
}

LRESULT CALLBACK GuiWindow::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* self = reinterpret_cast<GuiWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
        const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        self = static_cast<GuiWindow*>(cs->lpCreateParams);
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->hwnd_ = hwnd;
        return TRUE;
    }
    if (!self) {
        return ::DefWindowProcW(hwnd, msg, wParam, lParam);
    }
    return self->HandleMessage(msg, wParam, lParam);
}

LRESULT GuiWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
    auto toDip = [&](LPARAM lp, float& outX, float& outY) {
        const float pxX = static_cast<float>(static_cast<int16_t>(LOWORD(lp)));
        const float pxY = static_cast<float>(static_cast<int16_t>(HIWORD(lp)));
        outX = pxX * 96.0f / static_cast<float>(dpi_);
        outY = pxY * 96.0f / static_cast<float>(dpi_);
    };

    switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            ::BeginPaint(hwnd_, &ps);
            Render();
            ::EndPaint(hwnd_, &ps);
            return 0;
        }

        case WM_ERASEBKGND:
            return 1;

        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED && renderTarget_) {
                const UINT pxW = std::max(1u, static_cast<UINT>(LOWORD(lParam)));
                const UINT pxH = std::max(1u, static_cast<UINT>(HIWORD(lParam)));
                renderTarget_->Resize(D2D1::SizeU(pxW, pxH));
                dipWidth_ = static_cast<float>(pxW) * 96.0f / static_cast<float>(dpi_);
                dipHeight_ = static_cast<float>(pxH) * 96.0f / static_cast<float>(dpi_);
                Refresh();
            }
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = ::MulDiv(1020, static_cast<int>(dpi_), 96);
            mmi->ptMinTrackSize.y = ::MulDiv(640, static_cast<int>(dpi_), 96);
            return 0;
        }

        case WM_DPICHANGED: {
            dpi_ = HIWORD(wParam);
            const RECT* suggested = reinterpret_cast<const RECT*>(lParam);
            if (renderTarget_) {
                renderTarget_->SetDpi(static_cast<float>(dpi_), static_cast<float>(dpi_));
            }
            ::SetWindowPos(
                hwnd_, nullptr,
                suggested->left, suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
            Refresh();
            return 0;
        }

        case WM_TIMER:
            if (wParam == kUiRefreshTimerId && IsVisible()) {
                const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
                const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                if (ComputeUiSignature(cfg, st) != lastUiSignature_) {
                    Refresh();
                }
            } else if (wParam == kNoticeTimerId) {
                ClearNotice();
            }
            return 0;

        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd_, 0};
                ::TrackMouseEvent(&tme);
                trackingMouseLeave_ = true;
            }
            float dx = 0.0f;
            float dy = 0.0f;
            toDip(lParam, dx, dy);

            int idx = -1;
            const HitTarget hit = HitTest(dx, dy, &idx);
            if (hit != hoverTarget_ || idx != hoverItemIdx_) {
                hoverTarget_ = hit;
                hoverItemIdx_ = idx;
                Refresh();
            }
            return 0;
        }

        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoverTarget_ != HitTarget::None || hoverItemIdx_ != -1) {
                hoverTarget_ = HitTarget::None;
                hoverItemIdx_ = -1;
                Refresh();
            }
            return 0;

        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT && hoverTarget_ != HitTarget::None) {
                ::SetCursor(::LoadCursorW(nullptr, hoverTarget_ == HitTarget::SearchBox ? IDC_IBEAM : IDC_HAND));
                return TRUE;
            }
            break;

        case WM_LBUTTONDBLCLK: {
            float dx = 0.0f;
            float dy = 0.0f;
            toDip(lParam, dx, dy);
            int idx = -1;
            if (HitTest(dx, dy, &idx) == HitTarget::Card && idx >= 0 && idx < static_cast<int>(cards_.size())) {
                selectedId_ = cards_[static_cast<size_t>(idx)].id;
                ApplySelectedOrTarget();
                return 0;
            }
            return 0;
        }

        case WM_LBUTTONDOWN: {
            float dx = 0.0f;
            float dy = 0.0f;
            toDip(lParam, dx, dy);

            int idx = -1;
            const HitTarget hit = HitTest(dx, dy, &idx);
            const bool nextSearchFocus = (hit == HitTarget::SearchBox);
            if (nextSearchFocus != searchFocused_ && hit != HitTarget::SearchClear) {
                searchFocused_ = nextSearchFocus;
                Refresh();
            }

            switch (hit) {
                case HitTarget::NoticeBanner:
                    ClearNotice();
                    return 0;
                case HitTarget::NavItem:
                    if (idx >= 0 && idx < 5) {
                        activeTab_ = static_cast<SidebarTab>(idx);
                        scrollY_ = 0.0f;
                        Refresh();
                    }
                    return 0;
                case HitTarget::LangVi:
                    if (callbacks_.onSetLanguage) {
                        callbacks_.onSetLanguage(AppLanguage::Vietnamese);
                        Refresh();
                    }
                    return 0;
                case HitTarget::LangEn:
                    if (callbacks_.onSetLanguage) {
                        callbacks_.onSetLanguage(AppLanguage::English);
                        Refresh();
                    }
                    return 0;
                case HitTarget::SearchBox:
                    ::SetFocus(hwnd_);
                    return 0;
                case HitTarget::SearchClear:
                    searchQuery_.clear();
                    searchFocused_ = true;
                    scrollY_ = 0.0f;
                    Refresh();
                    return 0;
                case HitTarget::AddBtn:
                case HitTarget::DropSlot:
                    OpenMediaPickerDialog();
                    return 0;
                case HitTarget::FilterChip:
                    if (idx >= 0 && idx < 5) {
                        activeFilter_ = static_cast<FilterPill>(idx);
                        scrollY_ = 0.0f;
                        Refresh();
                    }
                    return 0;
                case HitTarget::Card:
                    if (idx >= 0 && idx < static_cast<int>(cards_.size())) {
                        selectedId_ = cards_[static_cast<size_t>(idx)].id;
                        Refresh();
                    }
                    return 0;
                case HitTarget::CardFavorite:
                    if (idx >= 0 && idx < static_cast<int>(cards_.size()) && callbacks_.onToggleFavorite) {
                        callbacks_.onToggleFavorite(cards_[static_cast<size_t>(idx)].id);
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonTargetAll:
                    if (callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(-1);
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonTargetCard:
                    if (idx >= 0 && idx < static_cast<int>(monitorCards_.size()) && callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(monitorCards_[static_cast<size_t>(idx)].monitorIndex);
                        if (!monitorCards_[static_cast<size_t>(idx)].boundWallpaperId.empty()) {
                            selectedId_ = monitorCards_[static_cast<size_t>(idx)].boundWallpaperId;
                        }
                        Refresh();
                    }
                    return 0;
                case HitTarget::SettingAccentMono:
                case HitTarget::SettingAccentDynamic:
                    if (callbacks_.onToggleDynamicAccent) {
                        const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
                        const bool wantDynamic = (hit == HitTarget::SettingAccentDynamic);
                        if (cfg.dynamicAccent != wantDynamic) {
                            callbacks_.onToggleDynamicAccent();
                            Refresh();
                        }
                    }
                    return 0;
                case HitTarget::ToggleInstantBoot:
                    if (callbacks_.onToggleInstantBootService) callbacks_.onToggleInstantBootService();
                    Refresh();
                    return 0;
                case HitTarget::ToggleFullscreenPause:
                    if (callbacks_.onTogglePauseFullscreen) callbacks_.onTogglePauseFullscreen();
                    Refresh();
                    return 0;
                case HitTarget::ToggleFullscreenScope:
                    if (callbacks_.onToggleFullscreenScope) callbacks_.onToggleFullscreenScope();
                    Refresh();
                    return 0;
                case HitTarget::TogglePauseMaximized:
                    if (callbacks_.onTogglePauseMaximized) callbacks_.onTogglePauseMaximized();
                    Refresh();
                    return 0;
                case HitTarget::ToggleBatteryPause:
                    if (callbacks_.onTogglePauseBattery) callbacks_.onTogglePauseBattery();
                    Refresh();
                    return 0;
                case HitTarget::ToggleSyncLockScreen:
                    if (callbacks_.onToggleSyncLockScreen) callbacks_.onToggleSyncLockScreen();
                    Refresh();
                    return 0;
                case HitTarget::InspectorPlayPause:
                    if (callbacks_.onToggleUserPaused) callbacks_.onToggleUserPaused();
                    Refresh();
                    return 0;
                case HitTarget::InspectorMute:
                    if (callbacks_.onToggleMuted) callbacks_.onToggleMuted();
                    Refresh();
                    return 0;
                case HitTarget::InspectorFitCrop:
                    if (callbacks_.onToggleFillModeCrop) callbacks_.onToggleFillModeCrop();
                    Refresh();
                    return 0;
                case HitTarget::InspectorTargetChip:
                    if (idx >= 0 && callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(idx - 1);
                        Refresh();
                    }
                    return 0;
                case HitTarget::InspectorFavorite:
                    if (!selectedId_.empty() && callbacks_.onToggleFavorite) {
                        callbacks_.onToggleFavorite(selectedId_);
                        Refresh();
                    }
                    return 0;
                case HitTarget::InspectorDelete:
                    if (!selectedId_.empty() && callbacks_.onDeleteWallpaper) {
                        callbacks_.onDeleteWallpaper(selectedId_);
                        Refresh();
                    }
                    return 0;
                case HitTarget::InspectorApply:
                    ApplySelectedOrTarget();
                    return 0;
                case HitTarget::None:
                default:
                    break;
            }
            return 0;
        }

        case WM_RBUTTONUP: {
            float dx = 0.0f;
            float dy = 0.0f;
            toDip(lParam, dx, dy);

            int idx = -1;
            if (HitTest(dx, dy, &idx) == HitTarget::Card && idx >= 0 && idx < static_cast<int>(cards_.size())) {
                selectedId_ = cards_[static_cast<size_t>(idx)].id;
                Refresh();
                POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                ::ClientToScreen(hwnd_, &pt);
                ShowCardAssignMenu(cards_[static_cast<size_t>(idx)].id, pt);
            }
            return 0;
        }

        case WM_CHAR:
            if (searchFocused_) {
                const wchar_t ch = static_cast<wchar_t>(wParam);
                if (ch == L'\b') {
                    if (!searchQuery_.empty()) {
                        searchQuery_.pop_back();
                        scrollY_ = 0.0f;
                        Refresh();
                    }
                    return 0;
                }
                if (ch >= 32 && ch != 127 && searchQuery_.size() < 64) {
                    searchQuery_.push_back(ch);
                    scrollY_ = 0.0f;
                    Refresh();
                    return 0;
                }
            }
            return 0;

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (maxScrollY_ > 0.0f) {
                scrollY_ = std::clamp(scrollY_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, maxScrollY_);
                Refresh();
            }
            return 0;
        }

        case WM_KEYDOWN: {
            if (searchFocused_) {
                if (wParam == VK_ESCAPE) {
                    if (!searchQuery_.empty()) {
                        searchQuery_.clear();
                    } else {
                        searchFocused_ = false;
                    }
                    scrollY_ = 0.0f;
                    Refresh();
                    return 0;
                }
                if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                    if (wParam == 'V') {
                        PasteSearchFromClipboard();
                        scrollY_ = 0.0f;
                        Refresh();
                        return 0;
                    }
                    if (wParam == 'L' || wParam == 'F') {
                        return 0;
                    }
                }
                if (wParam == VK_BACK || wParam == VK_RETURN) {
                    if (wParam == VK_RETURN) {
                        searchFocused_ = false;
                        Refresh();
                    }
                    return 0;
                }
            }

            if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0 && wParam == 'F') {
                if (activeTab_ == SidebarTab::MonitorSetup || activeTab_ == SidebarTab::Settings) {
                    activeTab_ = SidebarTab::AllWallpapers;
                }
                searchFocused_ = true;
                Refresh();
                return 0;
            }

            const float pageStep = std::max(120.0f, (contentAreaRect_.bottom - contentAreaRect_.top) * 0.85f);
            float nextScroll = scrollY_;
            switch (wParam) {
                case VK_ESCAPE:
                    Hide();
                    return 0;
                case VK_RETURN:
                    ApplySelectedOrTarget();
                    return 0;
                case VK_DOWN:
                    nextScroll += 64.0f;
                    break;
                case VK_UP:
                    nextScroll -= 64.0f;
                    break;
                case VK_NEXT:
                    nextScroll += pageStep;
                    break;
                case VK_PRIOR:
                    nextScroll -= pageStep;
                    break;
                case VK_HOME:
                    nextScroll = 0.0f;
                    break;
                case VK_END:
                    nextScroll = maxScrollY_;
                    break;
                default:
                    return ::DefWindowProcW(hwnd_, msg, wParam, lParam);
            }
            if (maxScrollY_ > 0.0f) {
                nextScroll = std::clamp(nextScroll, 0.0f, maxScrollY_);
                if (nextScroll != scrollY_) {
                    scrollY_ = nextScroll;
                    Refresh();
                }
            }
            return 0;
        }

        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wParam);
            const UINT count = ::DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            std::vector<std::wstring> dropped;
            dropped.reserve(count);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = ::DragQueryFileW(hDrop, i, nullptr, 0);
                if (len > 0) {
                    std::wstring path(len + 1, L'\0');
                    ::DragQueryFileW(hDrop, i, path.data(), len + 1);
                    path.resize(::wcsnlen(path.data(), path.size()));
                    if (IsSupportedWallpaperExt(LowerFileExtension(path))) {
                        dropped.push_back(std::move(path));
                    }
                }
            }
            ::DragFinish(hDrop);
            if (!dropped.empty() && callbacks_.onAddInputs) {
                callbacks_.onAddInputs(dropped);
                Refresh();
            }
            return 0;
        }

        case WM_CLOSE:
            Hide();
            return 0;

        default:
            break;
    }

    return ::DefWindowProcW(hwnd_, msg, wParam, lParam);
}

}  // namespace velodesk
