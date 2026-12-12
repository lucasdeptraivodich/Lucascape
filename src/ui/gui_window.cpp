#include "ui/gui_window.h"
#include "common/win_helpers.h"
#include "resource.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <filesystem>
#include <string_view>
#include <vector>

namespace velodesk {
namespace {

constexpr UINT_PTR kUiRefreshTimerId = 1;
constexpr UINT kUiRefreshIntervalMs = 500;
constexpr UINT_PTR kNoticeTimerId = 2;
constexpr UINT kNoticeDurationMs = 6000;
constexpr std::wstring_view kAppTitle = L"Lucas Wallpaper";

// Theme palette (Refined Cyber Violet Aurora)
constexpr uint32_t kColorBgTop = 0x11162B;
constexpr uint32_t kColorBgMid = 0x0E1225;
constexpr uint32_t kColorBgBottom = 0x0B0F1E;
constexpr uint32_t kColorBgCanvas = kColorBgBottom;
constexpr uint32_t kColorBgDock = 0x0E1326;
constexpr uint32_t kColorDisplayBarBg = 0x10162C;
constexpr uint32_t kColorWellBg = 0x090D1C;
constexpr uint32_t kColorCardBg = 0x151B34;
constexpr uint32_t kColorCardHover = 0x1D2546;
constexpr uint32_t kColorCardActiveBg = 0x192042;
constexpr uint32_t kColorBorderSubtle = 0x242F54;
constexpr uint32_t kColorBorderHover = 0x4E62A0;
constexpr uint32_t kColorCyan = 0x22D3EE;
constexpr uint32_t kColorCyanHover = 0x67E8F9;
constexpr uint32_t kColorCyanDark = 0x0891B2;
constexpr uint32_t kColorCyanText = 0xA5F3FC;
constexpr uint32_t kColorViolet = 0x8B5CF6;
constexpr uint32_t kColorVioletHover = 0xA78BFA;
constexpr uint32_t kColorVioletDark = 0x6D28D9;
constexpr uint32_t kColorVioletText = 0xDDD6FE;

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

void ResolveStatusDisplay(
    const RuntimeStatus& st,
    const wchar_t*& outText,
    uint32_t& outHex) noexcept {

    outText = L"Ch\u1edd ph\u00e1t";
    outHex = 0x64748B;
    if (!st.hasActiveWallpaper) {
        outText = L"Ch\u01b0a c\u00f3 video";
        outHex = 0x64748B;
    } else if (st.activeFileMissing) {
        outText = L"Thi\u1ebfu t\u1ec7p";
        outHex = 0xEF4444;
    } else if (st.mediaError) {
        outText = L"L\u1ed7i video";
        outHex = 0xEF4444;
    } else if (st.sessionLocked) {
        outText = L"\u0110ang kh\u00f3a m\u00e1y";
        outHex = 0xF59E0B;
    } else if (st.fullscreenPaused) {
        outText = L"D\u1eebng \u00b7 To\u00e0n m\u00e0n h\u00ecnh";
        outHex = 0xF59E0B;
    } else if (st.batteryPaused) {
        outText = L"D\u1eebng \u00b7 D\u00f9ng pin";
        outHex = 0xF59E0B;
    } else if (st.userPaused) {
        outText = L"\u0110ang t\u1ea1m d\u1eebng";
        outHex = 0x64748B;
    } else if (st.mediaReady) {
        outText = L"\u0110ang ph\u00e1t";
        outHex = kColorCyan;
    } else {
        outText = L"\u0110ang n\u1ea1p";
        outHex = 0x38BDF8;
    }
}

[[nodiscard]] bool PointInRect(float x, float y, const D2D1_RECT_F& r) noexcept {
    return x >= r.left && x <= r.right && y >= r.top && y <= r.bottom;
}

[[nodiscard]] D2D1_COLOR_F HexColor(uint32_t rgb, float alpha = 1.0f) noexcept {
    return D2D1::ColorF(
        static_cast<float>((rgb >> 16) & 0xFF) / 255.0f,
        static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
        static_cast<float>(rgb & 0xFF) / 255.0f,
        alpha);
}

void EnableSeamlessDarkWindow(HWND hwnd) noexcept {
    const BOOL dark = TRUE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark)))) {
        ::DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
    }
    // Windows 11 rounded corners + seamless caption & border colors matching Indigo-Violet canvas (no-op on Win 10).
    const DWORD cornerPref = 2;  // DWMWCP_ROUND
    ::DwmSetWindowAttribute(hwnd, 33, &cornerPref, sizeof(cornerPref));
    const COLORREF captionColor = RGB(0x11, 0x16, 0x2B);
    ::DwmSetWindowAttribute(hwnd, 35, &captionColor, sizeof(captionColor));
    const COLORREF borderColor = RGB(0x24, 0x2F, 0x54);
    ::DwmSetWindowAttribute(hwnd, 34, &borderColor, sizeof(borderColor));
}

void FormatCardDisplayInfo(
    const std::wstring& rawName,
    std::wstring& outTitle,
    std::wstring& outQualityBadge) {

    outTitle.clear();
    outQualityBadge.clear();

    std::wstring lower = rawName;
    for (wchar_t& ch : lower) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }

    struct ResPattern {
        const wchar_t* pattern;
        const wchar_t* badge;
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
            outQualityBadge = entry.badge;
            const size_t patLen = ::wcslen(entry.pattern);
            size_t eraseStart = pos;
            size_t eraseLen = patLen;
            if (eraseStart > 0 && (cleaned[eraseStart - 1] == L'.' || cleaned[eraseStart - 1] == L'_' || cleaned[eraseStart - 1] == L'-' || cleaned[eraseStart - 1] == L' ')) {
                --eraseStart;
                ++eraseLen;
            }
            cleaned.erase(eraseStart, eraseLen);
            break;
        }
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
    wc.style = CS_HREDRAW | CS_VREDRAW;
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
        L"Lucas Wallpaper",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1040,
        690,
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
        ::MulDiv(1040, static_cast<int>(dpi_), 96),
        ::MulDiv(690, static_cast<int>(dpi_), 96)};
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

    EnableSeamlessDarkWindow(hwnd_);
    ::DragAcceptFiles(hwnd_, TRUE);
    return true;
}

void GuiWindow::Destroy() {
    ReleaseAllD2dResources();
    if (hwnd_ && ::IsWindow(hwnd_)) {
        ::DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    if (iconBig_) {
        ::DestroyIcon(iconBig_);
        iconBig_ = nullptr;
    }
    if (iconSmall_) {
        ::DestroyIcon(iconSmall_);
        iconSmall_ = nullptr;
    }
}

void GuiWindow::Show() {
    if (!EnsureWindowCreated()) {
        return;
    }
    ::ShowWindow(hwnd_, SW_SHOWNORMAL);
    ::SetForegroundWindow(hwnd_);
    ::SetTimer(hwnd_, kUiRefreshTimerId, kUiRefreshIntervalMs, nullptr);
    Refresh();
}

void GuiWindow::Hide() {
    if (!hwnd_) return;
    ::KillTimer(hwnd_, kUiRefreshTimerId);
    ::KillTimer(hwnd_, kNoticeTimerId);
    ::ShowWindow(hwnd_, SW_HIDE);

    hoverTarget_ = HitTarget::None;
    hoverItemIdx_ = -1;
    trackingMouseLeave_ = false;
    lastUiSignature_ = 0;

    ReleaseAllD2dResources();
    if (callbacks_.onGuiHidden) {
        callbacks_.onGuiHidden();
    }
}

void GuiWindow::Refresh() {
    if (hwnd_ && ::IsWindowVisible(hwnd_)) {
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void GuiWindow::SetNotice(const std::wstring& text) {
    noticeText_ = text;
    if (hwnd_ && ::IsWindow(hwnd_)) {
        if (!noticeText_.empty()) {
            ::SetTimer(hwnd_, kNoticeTimerId, kNoticeDurationMs, nullptr);
        } else {
            ::KillTimer(hwnd_, kNoticeTimerId);
        }
        Refresh();
    }
}

void GuiWindow::ClearNotice() {
    if (!noticeText_.empty()) {
        noticeText_.clear();
        if (hwnd_ && ::IsWindow(hwnd_)) {
            ::KillTimer(hwnd_, kNoticeTimerId);
            Refresh();
        }
    }
}

bool GuiWindow::IsVisible() const noexcept {
    return hwnd_ && ::IsWindowVisible(hwnd_);
}

bool GuiWindow::EnsureDeviceIndependentResources() {
    if (d2dFactory_ && dwriteFactory_ && wicFactory_) {
        return true;
    }

    if (FAILED(::D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.ReleaseAndGetAddressOf()))) {
        return false;
    }
    if (FAILED(::DWriteCreateFactory(
            DWRITE_FACTORY_TYPE_SHARED,
            __uuidof(IDWriteFactory),
            reinterpret_cast<IUnknown**>(dwriteFactory_.ReleaseAndGetAddressOf())))) {
        return false;
    }
    if (FAILED(::CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wicFactory_)))) {
        return false;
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

    return makeFmt(20.0f, DWRITE_FONT_WEIGHT_BOLD, titleFormat_) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_NORMAL, subtitleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, sectionFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, bodyFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, switchFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(11.5f, DWRITE_FONT_WEIGHT_MEDIUM, smallFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
           makeFmt(10.0f, DWRITE_FONT_WEIGHT_BOLD, badgeFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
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
    if (FAILED(renderTarget_->CreateSolidColorBrush(HexColor(0xFFFFFF), &brush_))) {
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
    bgGradBrush_.Reset();
    auroraCyanBrush_.Reset();
    auroraVioletBrush_.Reset();
    ctaGradBrush_.Reset();
    ctaHoverGradBrush_.Reset();
    accentGradBrush_.Reset();
    thumbScrimBrush_.Reset();
    brushCachedW_ = 0.0f;
    brushCachedH_ = 0.0f;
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

    if (!std::filesystem::exists(thumbPath)) {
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
    if (thumbCache_.size() <= cfg.library.size()) {
        return;
    }
    for (auto it = thumbCache_.begin(); it != thumbCache_.end();) {
        const bool exists = std::any_of(cfg.library.begin(), cfg.library.end(), [&](const WallpaperItem& item) {
            return item.id == it->first;
        });
        if (exists) {
            ++it;
        } else {
            it = thumbCache_.erase(it);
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
            text.data(), static_cast<UINT32>(text.size()), fmt, maxW, maxH, &layout)) && layout) {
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
    h = HashWString(h, noticeText_);
    h = HashCombine(h, cfg.library.size());
    for (const auto& item : cfg.library) {
        h = HashWString(h, item.id);
        h = HashWString(h, item.thumbPath);
        h = HashCombine(h, (item.isLivePhoto ? 1u : 0u) | (item.IsStaticImage() ? 2u : 0u));
        const bool missing = callbacks_.isWallpaperMissing ? callbacks_.isWallpaperMissing(item.id) : false;
        h = HashCombine(h, missing ? 1u : 0u);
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

void GuiWindow::ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st) {
    const float pad = 24.0f;
    const float displayBarTop = 54.0f;
    const float displayBarH = 44.0f;
    const float dockH = 100.0f;

    // 1. Header: left cluster [Lucas Wallpaper + dynamic Status Pill], right cluster [Add CTA]
    float titleW = 0.0f;
    float titleH = 0.0f;
    MeasureTextSize(titleFormat_.Get(), kAppTitle, 360.0f, 36.0f, titleW, titleH);
    if (titleW <= 0.0f) {
        titleW = 166.0f;
    }
    const float pillLeft = pad + std::ceil(titleW) + 14.0f;

    const wchar_t* statusText = nullptr;
    uint32_t statusHex = 0;
    ResolveStatusDisplay(st, statusText, statusHex);
    float statusW = 0.0f;
    float statusH = 0.0f;
    MeasureTextSize(badgeFormat_.Get(), statusText, 240.0f, 24.0f, statusW, statusH);
    const float pillW = std::clamp(std::ceil(statusW) + 34.0f, 88.0f, 210.0f);
    statusPillRect_ = D2D1::RectF(pillLeft, 16.0f, pillLeft + pillW, 40.0f);

    addBtnRect_ = D2D1::RectF(dipWidth_ - pad - 152.0f, 11.0f, dipWidth_ - pad, 45.0f);

    // 2. Display Bar (only shown when 2+ monitors are connected):
    //    [\u00c1p d\u1ee5ng cho:] [T\u1ea5t c\u1ea3 m\u00e0n] [M\u00e0n 1 \u2605] [M\u00e0n 2] ...
    const bool showDisplayBar = (st.monitors.size() >= 2);
    allMonitorsTileRect_ = {};
    monitorTileRects_.clear();
    if (showDisplayBar) {
        displayBarRect_ = D2D1::RectF(pad, displayBarTop, dipWidth_ - pad, displayBarTop + displayBarH);
        const float barInnerLeft = displayBarRect_.left + 14.0f;
        const float barInnerRight = displayBarRect_.right - 12.0f;
        const float tileY0 = displayBarRect_.top + 7.0f;
        const float tileY1 = displayBarRect_.bottom - 7.0f;
        const float tileGap = 6.0f;

        float lblW = 0.0f;
        float lblH = 0.0f;
        constexpr std::wstring_view kApplyToLabel = L"\u00c1p d\u1ee5ng cho:";
        MeasureTextSize(switchFormat_.Get(), kApplyToLabel, 140.0f, 30.0f, lblW, lblH);
        float cursorX = barInnerLeft + std::ceil(lblW) + 10.0f;

        float allW = 0.0f;
        float allH = 0.0f;
        constexpr std::wstring_view kAllMons = L"T\u1ea5t c\u1ea3 m\u00e0n";
        MeasureTextSize(smallFormat_.Get(), kAllMons, 120.0f, 30.0f, allW, allH);
        const float allTileW = std::clamp(std::ceil(allW) + 24.0f, 84.0f, 112.0f);
        allMonitorsTileRect_ = D2D1::RectF(cursorX, tileY0, cursorX + allTileW, tileY1);
        cursorX += allTileW + tileGap;

        const size_t monShown = std::min<size_t>(st.monitors.size(), 6);
        const float tilesAvail = std::max(0.0f, barInnerRight - cursorX);
        const float computedTileW = std::min(
            108.0f,
            (tilesAvail - tileGap * static_cast<float>(monShown - 1)) / static_cast<float>(monShown));
        if (computedTileW >= 46.0f) {
            for (size_t i = 0; i < monShown; ++i) {
                monitorTileRects_.push_back(D2D1::RectF(cursorX, tileY0, cursorX + computedTileW, tileY1));
                cursorX += computedTileW + tileGap;
            }
        }
    } else {
        displayBarRect_ = {};
    }

    // 3. Gallery area
    const float galleryTop = showDisplayBar ? (displayBarRect_.bottom + 10.0f) : 58.0f;
    galleryAreaRect_ = D2D1::RectF(pad, galleryTop, dipWidth_ - pad, std::max(galleryTop + 140.0f, dipHeight_ - dockH - 8.0f));
    dockRect_ = D2D1::RectF(0.0f, dipHeight_ - dockH, dipWidth_, dipHeight_);

    cards_.clear();
    const float areaW = galleryAreaRect_.right - galleryAreaRect_.left - 10.0f;
    const float gap = 16.0f;
    const int cols = std::max(2, static_cast<int>(std::floor((areaW + gap) / (230.0f + gap))));
    const float cardW = (areaW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float thumbW = cardW - 12.0f;
    const float thumbH = std::round(thumbW * 9.0f / 16.0f);
    const float cardH = 6.0f + thumbH + 32.0f;

    const int cardCount = static_cast<int>(cfg.library.size());
    hasDropSlot_ = (cardCount > 0);
    const int totalTiles = cardCount + (hasDropSlot_ ? 1 : 0);
    const int rows = totalTiles > 0 ? ((totalTiles + cols - 1) / cols) : 0;
    const float totalContentH = rows > 0 ? (rows * cardH + (rows - 1) * gap) : 0.0f;
    const float viewH = galleryAreaRect_.bottom - galleryAreaRect_.top;
    maxScrollY_ = std::max(0.0f, totalContentH - viewH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);

    for (int i = 0; i < cardCount; ++i) {
        const int r = i / cols;
        const int c = i % cols;
        const float x = galleryAreaRect_.left + static_cast<float>(c) * (cardW + gap);
        const float y = galleryAreaRect_.top + static_cast<float>(r) * (cardH + gap) - scrollY_;

        CardLayout cl;
        cl.cardRect = D2D1::RectF(x, y, x + cardW, y + cardH);
        cl.thumbRect = D2D1::RectF(x + 6.0f, y + 6.0f, x + cardW - 6.0f, y + 6.0f + thumbH);
        cl.labelRect = D2D1::RectF(x + 12.0f, cl.thumbRect.bottom + 4.0f, x + cardW - 12.0f, y + cardH - 4.0f);
        cl.deleteRect = D2D1::RectF(cl.thumbRect.right - 26.0f, cl.thumbRect.top + 6.0f, cl.thumbRect.right - 4.0f, cl.thumbRect.top + 28.0f);

        const auto& src = cfg.library[static_cast<size_t>(i)];
        cl.id = src.id;
        FormatCardDisplayInfo(src.name, cl.name, cl.resolutionBadge);
        cl.thumbPath = src.thumbPath;
        cl.mediaKind = src.IsStaticImage()
            ? CardMediaKind::StaticImage
            : (src.isLivePhoto ? CardMediaKind::LivePhoto : CardMediaKind::Video);
        switch (cl.mediaKind) {
            case CardMediaKind::StaticImage:
                cl.mediaBadge = L"\u1ea2nh t\u0129nh";
                break;
            case CardMediaKind::LivePhoto:
                cl.mediaBadge = L"\u1ea2nh \u0111\u1ed9ng \u00b7 LIVE";
                break;
            case CardMediaKind::Video:
            default:
                cl.mediaBadge = L"\u1ea2nh \u0111\u1ed9ng";
                break;
        }
        {
            float mw = 0.0f;
            float mh = 0.0f;
            MeasureTextSize(badgeFormat_.Get(), cl.mediaBadge, 140.0f, 18.0f, mw, mh);
            cl.mediaBadgeW = std::clamp(std::ceil(mw) + 14.0f, 54.0f, 118.0f);
        }

        if (!st.monitors.empty()) {
            std::wstring monNums;
            size_t matchCount = 0;
            for (size_t mi = 0; mi < st.monitors.size(); ++mi) {
                const auto& mon = st.monitors[mi];
                if (!mon.activeWallpaperId.empty() && mon.activeWallpaperId == cl.id) {
                    if (!monNums.empty()) {
                        monNums += L" \u00b7 ";
                    }
                    monNums += std::to_wstring(mi + 1);
                    ++matchCount;
                    if (st.targetMonitorIndex < 0 || static_cast<size_t>(st.targetMonitorIndex) == mi) {
                        cl.activeOnSelectedMonitor = true;
                    }
                }
            }
            if (matchCount > 0) {
                cl.active = true;
                cl.activeBadge = (matchCount == st.monitors.size())
                    ? L"\u0110ang d\u00f9ng"
                    : (L"M\u00e0n " + monNums);
            }
        } else {
            cl.active = (!cfg.activeId.empty() && src.id == cfg.activeId);
            cl.activeOnSelectedMonitor = cl.active;
            if (cl.active) {
                cl.activeBadge = L"\u0110ang d\u00f9ng";
            }
        }

        if (cl.active && !cl.activeBadge.empty()) {
            float badgeW = 0.0f;
            float badgeH = 0.0f;
            MeasureTextSize(badgeFormat_.Get(), cl.activeBadge, 140.0f, 18.0f, badgeW, badgeH);
            cl.activeBadgeW = std::clamp(std::ceil(badgeW) + 16.0f, 58.0f, 132.0f);
        }

        cl.isFileMissing = callbacks_.isWallpaperMissing ? callbacks_.isWallpaperMissing(cl.id) : false;
        cards_.push_back(std::move(cl));
    }

    if (hasDropSlot_) {
        const int r = cardCount / cols;
        const int c = cardCount % cols;
        const float x = galleryAreaRect_.left + static_cast<float>(c) * (cardW + gap);
        const float y = galleryAreaRect_.top + static_cast<float>(r) * (cardH + gap) - scrollY_;
        dropSlotRect_ = D2D1::RectF(x, y, x + cardW, y + cardH);
        emptyDropRect_ = {};
    } else {
        dropSlotRect_ = {};
        emptyDropRect_ = D2D1::RectF(
            galleryAreaRect_.left + 12.0f,
            galleryAreaRect_.top + 14.0f,
            galleryAreaRect_.right - 12.0f,
            galleryAreaRect_.bottom - 14.0f);
    }

    if (!noticeText_.empty()) {
        const float maxBannerW = std::min(620.0f, dipWidth_ - pad * 2.0f - 24.0f);
        float tw = 0.0f;
        float th = 0.0f;
        MeasureTextSize(smallFormat_.Get(), noticeText_, maxBannerW - 36.0f, 52.0f, tw, th);
        const float bw = std::clamp(std::ceil(tw) + 40.0f, 220.0f, maxBannerW);
        const float bh = std::clamp(std::ceil(th) + 14.0f, 32.0f, 54.0f);
        const float bx = (dipWidth_ - bw) * 0.5f;
        const float by = galleryAreaRect_.bottom - bh - 10.0f;
        noticeRect_ = D2D1::RectF(bx, by, bx + bw, by + bh);
    } else {
        noticeRect_ = {};
    }

    // 4. Bottom Dock: Row 1 (3 equal toggles) + Row 2 (full-width Auto-Pause bar + sub-chips)
    const float rowGap = 8.0f;
    const float rowH = 36.0f;
    const float topY = dockRect_.top + 10.0f;
    const float botY = topY + rowH + rowGap;
    const float dockInnerW = dipWidth_ - pad * 2.0f;
    const float colGap = 10.0f;
    const float colW = (dockInnerW - colGap * 2.0f) / 3.0f;

    toggleBootRect_ = D2D1::RectF(pad, topY, pad + colW, topY + rowH);
    toggleBatteryRect_ = D2D1::RectF(pad + colW + colGap, topY, pad + colW * 2.0f + colGap, topY + rowH);
    toggleLockSyncRect_ = D2D1::RectF(pad + (colW + colGap) * 2.0f, topY, dipWidth_ - pad, topY + rowH);
    toggleFullscreenRect_ = D2D1::RectF(pad, botY, dipWidth_ - pad, botY + rowH);

    hasFullscreenScopeRect_ = st.pauseOnFullscreen;
    if (hasFullscreenScopeRect_) {
        const wchar_t* scopeLabel = (st.fullscreenPauseScope == FullscreenPauseScope::PerMonitor)
            ? L"Ph\u1ea1m vi: M\u00e0n \u0111ang d\u00f9ng"
            : L"Ph\u1ea1m vi: M\u1ecdi m\u00e0n h\u00ecnh";
        const wchar_t* maxLabel = st.pauseOnMaximized
            ? L"K\u00e8m c\u1eeda s\u1ed5 ph\u00f3ng to"
            : L"Ch\u1ec9 to\u00e0n m\u00e0n h\u00ecnh";

        float sw = 0.0f, sh = 0.0f, mw = 0.0f, mh = 0.0f;
        MeasureTextSize(badgeFormat_.Get(), scopeLabel, 220.0f, 24.0f, sw, sh);
        MeasureTextSize(badgeFormat_.Get(), maxLabel, 200.0f, 24.0f, mw, mh);

        const float maxW = std::clamp(std::ceil(mw) + 24.0f, 140.0f, 194.0f);
        const float scopeW = std::clamp(std::ceil(sw) + 24.0f, 160.0f, 214.0f);
        const float chipTop = toggleFullscreenRect_.top + 6.0f;
        const float chipBot = toggleFullscreenRect_.bottom - 6.0f;
        const float rightEdge = toggleFullscreenRect_.right - 10.0f;

        fullscreenMaximizedRect_ = D2D1::RectF(rightEdge - maxW, chipTop, rightEdge, chipBot);
        fullscreenScopeRect_ = D2D1::RectF(
            fullscreenMaximizedRect_.left - 8.0f - scopeW,
            chipTop,
            fullscreenMaximizedRect_.left - 8.0f,
            chipBot);
    } else {
        fullscreenScopeRect_ = {};
        fullscreenMaximizedRect_ = {};
    }
}

void GuiWindow::UpdateGradientBrushes() {
    if (!renderTarget_) {
        return;
    }
    const bool needRebuild = !bgGradBrush_ || !auroraCyanBrush_ || !auroraVioletBrush_ ||
                             !ctaGradBrush_ || !ctaHoverGradBrush_ || !accentGradBrush_ ||
                             !thumbScrimBrush_ || brushCachedW_ != dipWidth_ || brushCachedH_ != dipHeight_;
    if (!needRebuild) {
        return;
    }

    auto makeLinear = [&](D2D1_POINT_2F p0, D2D1_POINT_2F p1,
                          const D2D1_GRADIENT_STOP* stops, UINT32 count,
                          ComPtr<ID2D1LinearGradientBrush>& out) {
        out.Reset();
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, count, &coll)) && coll) {
            renderTarget_->CreateLinearGradientBrush(
                D2D1::LinearGradientBrushProperties(p0, p1), coll.Get(), &out);
        }
    };

    const D2D1_GRADIENT_STOP bgStops[] = {
        {0.0f, HexColor(kColorBgTop)},
        {0.55f, HexColor(kColorBgMid)},
        {1.0f, HexColor(kColorBgBottom)}
    };
    makeLinear(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(dipWidth_, dipHeight_), bgStops, 3, bgGradBrush_);

    {
        auroraCyanBrush_.Reset();
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(kColorCyan, 0.12f)},
            {0.50f, HexColor(kColorCyan, 0.04f)},
            {1.0f, HexColor(kColorCyan, 0.0f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(dipWidth_ * 0.88f, 36.0f),
                    D2D1::Point2F(0.0f, 0.0f),
                    dipWidth_ * 0.42f,
                    dipHeight_ * 0.40f),
                coll.Get(),
                &auroraCyanBrush_);
        }
    }

    {
        auroraVioletBrush_.Reset();
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(kColorViolet, 0.16f)},
            {0.52f, HexColor(kColorViolet, 0.06f)},
            {1.0f, HexColor(kColorViolet, 0.0f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(dipWidth_ * 0.15f, dipHeight_ * 0.82f),
                    D2D1::Point2F(0.0f, 0.0f),
                    dipWidth_ * 0.46f,
                    dipHeight_ * 0.44f),
                coll.Get(),
                &auroraVioletBrush_);
        }
    }

    const D2D1_GRADIENT_STOP ctaStops[] = {
        {0.0f, HexColor(kColorCyanDark)},
        {1.0f, HexColor(0x7C3AED)}
    };
    makeLinear(
        D2D1::Point2F(addBtnRect_.left, addBtnRect_.top),
        D2D1::Point2F(addBtnRect_.right, addBtnRect_.bottom),
        ctaStops, 2, ctaGradBrush_);

    const D2D1_GRADIENT_STOP ctaHoverStops[] = {
        {0.0f, HexColor(kColorCyan)},
        {1.0f, HexColor(kColorViolet)}
    };
    makeLinear(
        D2D1::Point2F(addBtnRect_.left, addBtnRect_.top),
        D2D1::Point2F(addBtnRect_.right, addBtnRect_.bottom),
        ctaHoverStops, 2, ctaHoverGradBrush_);

    const D2D1_GRADIENT_STOP accentStops[] = {
        {0.0f, HexColor(kColorCyan)},
        {1.0f, HexColor(kColorViolet)}
    };
    makeLinear(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(100.0f, 0.0f), accentStops, 2, accentGradBrush_);

    const D2D1_GRADIENT_STOP scrimStops[] = {
        {0.0f, HexColor(kColorWellBg, 0.0f)},
        {0.55f, HexColor(kColorWellBg, 0.22f)},
        {1.0f, HexColor(kColorWellBg, 0.72f)}
    };
    makeLinear(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(0.0f, 100.0f), scrimStops, 3, thumbScrimBrush_);

    brushCachedW_ = dipWidth_;
    brushCachedH_ = dipHeight_;
}

void GuiWindow::DrawDisplayTileIcon(
    const D2D1_RECT_F& iconRect,
    bool lit,
    bool gradientFill,
    bool primaryStar) {

    const float cx = (iconRect.left + iconRect.right) * 0.5f;
    const D2D1_RECT_F frame = D2D1::RectF(iconRect.left, iconRect.top, iconRect.right, iconRect.bottom - 3.0f);
    const D2D1_RECT_F inner = D2D1::RectF(frame.left + 2.0f, frame.top + 2.0f, frame.right - 2.0f, frame.bottom - 2.0f);

    if (lit && gradientFill && accentGradBrush_) {
        accentGradBrush_->SetStartPoint(D2D1::Point2F(inner.left, inner.top));
        accentGradBrush_->SetEndPoint(D2D1::Point2F(inner.right, inner.bottom));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inner, 1.5f, 1.5f), accentGradBrush_.Get());
    } else if (lit) {
        brush_->SetColor(HexColor(kColorCyanDark, 0.75f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inner, 1.5f, 1.5f), brush_.Get());
    } else {
        brush_->SetColor(HexColor(0x0B0F1F));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inner, 1.5f, 1.5f), brush_.Get());
    }

    brush_->SetColor(HexColor(lit ? (primaryStar ? kColorCyanHover : kColorCyan) : 0x64748B));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(frame, 2.5f, 2.5f), brush_.Get(), 1.25f);

    // Monitor stand neck and base bar
    renderTarget_->DrawLine(
        D2D1::Point2F(cx, frame.bottom),
        D2D1::Point2F(cx, iconRect.bottom - 0.5f),
        brush_.Get(),
        1.25f);
    renderTarget_->DrawLine(
        D2D1::Point2F(cx - 4.0f, iconRect.bottom - 0.5f),
        D2D1::Point2F(cx + 4.0f, iconRect.bottom - 0.5f),
        brush_.Get(),
        1.25f);
}

void GuiWindow::DrawDisplayBar(const RuntimeStatus& st) {
    if (st.monitors.size() < 2) {
        return;
    }

    brush_->SetColor(HexColor(kColorDisplayBarBg, 0.90f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(displayBarRect_, 10.0f, 10.0f), brush_.Get());
    brush_->SetColor(HexColor(kColorBorderSubtle, 0.80f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(displayBarRect_, 10.0f, 10.0f), brush_.Get(), 1.0f);

    const D2D1_RECT_F applyLabelRect = D2D1::RectF(
        displayBarRect_.left + 14.0f,
        displayBarRect_.top,
        allMonitorsTileRect_.left - 8.0f,
        displayBarRect_.bottom);
    brush_->SetColor(HexColor(0xCBD5E1));
    constexpr std::wstring_view kApplyToLabel = L"\u00c1p d\u1ee5ng cho:";
    renderTarget_->DrawTextW(
        kApplyToLabel.data(), static_cast<UINT32>(kApplyToLabel.size()),
        switchFormat_.Get(), applyLabelRect, brush_.Get());

    const auto drawTargetPill = [&](const D2D1_RECT_F& r, bool selected, bool hovered) {
        if (selected) {
            brush_->SetColor(HexColor(hovered ? 0x252F5E : 0x1E2650));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.5f, 7.5f), brush_.Get());
            if (accentGradBrush_) {
                accentGradBrush_->SetStartPoint(D2D1::Point2F(r.left, r.top));
                accentGradBrush_->SetEndPoint(D2D1::Point2F(r.right, r.bottom));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, 7.5f, 7.5f), accentGradBrush_.Get(), 1.4f);
            } else {
                brush_->SetColor(HexColor(kColorCyan));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, 7.5f, 7.5f), brush_.Get(), 1.4f);
            }
        } else {
            brush_->SetColor(HexColor(hovered ? 0x1B2344 : kColorWellBg));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, 7.5f, 7.5f), brush_.Get());
            brush_->SetColor(HexColor(hovered ? kColorCyan : kColorBorderSubtle, hovered ? 0.65f : 0.75f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, 7.5f, 7.5f), brush_.Get(), 1.0f);
        }
    };

    const bool allSelected = (st.targetMonitorIndex < 0);
    const bool allHovered = (hoverTarget_ == HitTarget::AllMonitorsTile);
    drawTargetPill(allMonitorsTileRect_, allSelected, allHovered);
    brush_->SetColor(HexColor(allSelected ? 0xF8FAFC : 0xCBD5E1));
    constexpr std::wstring_view kAllMons = L"T\u1ea5t c\u1ea3 m\u00e0n";
    renderTarget_->DrawTextW(
        kAllMons.data(), static_cast<UINT32>(kAllMons.size()),
        smallFormat_.Get(), allMonitorsTileRect_, brush_.Get());

    for (size_t i = 0; i < monitorTileRects_.size() && i < st.monitors.size(); ++i) {
        const auto& tileRect = monitorTileRects_[i];
        const auto& mon = st.monitors[i];
        const bool selected = (st.targetMonitorIndex == static_cast<int>(i));
        const bool hovered = (hoverTarget_ == HitTarget::MonitorTile && hoverItemIdx_ == static_cast<int>(i));
        drawTargetPill(tileRect, selected, hovered);

        const float tileW = tileRect.right - tileRect.left;
        const bool compactLabel = (tileW < 84.0f);
        const float cy = (tileRect.top + tileRect.bottom) * 0.5f;
        const float iconW = compactLabel ? 16.0f : 18.0f;
        const float leftPad = compactLabel ? 7.0f : 9.0f;
        const D2D1_RECT_F iconR = D2D1::RectF(tileRect.left + leftPad, cy - 7.5f, tileRect.left + leftPad + iconW, cy + 7.0f);
        DrawDisplayTileIcon(iconR, selected || allSelected, selected, mon.isPrimary);

        const std::wstring monLabel = (compactLabel ? L"" : L"M\u00e0n ") +
                                      std::to_wstring(i + 1) +
                                      (mon.isPrimary ? L" \u2605" : L"");
        const D2D1_RECT_F labelR = D2D1::RectF(iconR.right + 5.0f, tileRect.top, tileRect.right - 5.0f, tileRect.bottom);
        brush_->SetColor(HexColor(selected ? 0xF8FAFC : 0xCBD5E1));
        renderTarget_->DrawTextW(monLabel.c_str(), static_cast<UINT32>(monLabel.size()), subtitleFormat_.Get(), labelR, brush_.Get());
    }

    const float lastRight = monitorTileRects_.empty() ? allMonitorsTileRect_.right : monitorTileRects_.back().right;
    const float slack = (displayBarRect_.right - 14.0f) - lastRight;
    if (slack >= 200.0f) {
        constexpr std::wstring_view kRightClickHint = L"Chu\u1ed9t ph\u1ea3i th\u1ebb \u0111\u1ec3 g\u00e1n nhanh";
        float hintW = 0.0f;
        float hintH = 0.0f;
        MeasureTextSize(subtitleFormat_.Get(), kRightClickHint, 240.0f, 30.0f, hintW, hintH);
        const D2D1_RECT_F hintRect = D2D1::RectF(
            displayBarRect_.right - 14.0f - std::ceil(hintW),
            displayBarRect_.top,
            displayBarRect_.right - 14.0f,
            displayBarRect_.bottom);
        brush_->SetColor(HexColor(0x64748B));
        renderTarget_->DrawTextW(
            kRightClickHint.data(), static_cast<UINT32>(kRightClickHint.size()),
            subtitleFormat_.Get(), hintRect, brush_.Get());
    }
}

void GuiWindow::DrawSwitchPill(const D2D1_RECT_F& pillRect, bool checked) {
    const float radius = (pillRect.bottom - pillRect.top) * 0.5f;
    if (checked && accentGradBrush_) {
        accentGradBrush_->SetStartPoint(D2D1::Point2F(pillRect.left, pillRect.top));
        accentGradBrush_->SetEndPoint(D2D1::Point2F(pillRect.right, pillRect.bottom));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, radius, radius), accentGradBrush_.Get());
    } else {
        brush_->SetColor(HexColor(checked ? kColorCyan : 0x334155));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, radius, radius), brush_.Get());
    }

    const float knobR = 6.5f;
    const float knobCx = checked ? (pillRect.right - 9.0f) : (pillRect.left + 9.0f);
    const float knobCy = (pillRect.top + pillRect.bottom) * 0.5f;
    brush_->SetColor(HexColor(0xFFFFFF));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), knobR, knobR), brush_.Get());
}

void GuiWindow::DrawToggleSwitch(
    const D2D1_RECT_F& rowRect,
    const wchar_t* title,
    bool checked,
    bool hovered) {

    brush_->SetColor(HexColor(hovered ? 0x1B2344 : 0x131932, 0.94f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, 9.0f, 9.0f), brush_.Get());

    brush_->SetColor(HexColor(checked ? kColorVioletHover : kColorBorderSubtle, checked ? 0.50f : 0.85f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rowRect, 9.0f, 9.0f), brush_.Get(), 1.0f);

    const float pillW = 36.0f;
    const float pillH = 18.0f;
    const float pillX = rowRect.right - 12.0f - pillW;
    const float pillY = (rowRect.top + rowRect.bottom - pillH) * 0.5f;
    const D2D1_RECT_F pillRect = D2D1::RectF(pillX, pillY, pillX + pillW, pillY + pillH);
    DrawSwitchPill(pillRect, checked);

    const D2D1_RECT_F textRect = D2D1::RectF(
        rowRect.left + 12.0f,
        rowRect.top,
        std::max(rowRect.left + 36.0f, pillRect.left - 8.0f),
        rowRect.bottom);
    brush_->SetColor(HexColor(checked || hovered ? 0xF1F5F9 : 0xCBD5E1));
    renderTarget_->DrawTextW(title, static_cast<UINT32>(::wcslen(title)), switchFormat_.Get(), textRect, brush_.Get());
}

void GuiWindow::Render() {
    if (!EnsureRenderTarget()) {
        return;
    }

    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    PruneThumbCache(cfg);
    ComputeLayout(cfg, st);
    UpdateGradientBrushes();
    lastUiSignature_ = ComputeUiSignature(cfg, st);

    renderTarget_->BeginDraw();
    const D2D1_RECT_F fullCanvas = D2D1::RectF(0.0f, 0.0f, dipWidth_, dipHeight_);
    if (bgGradBrush_) {
        renderTarget_->FillRectangle(fullCanvas, bgGradBrush_.Get());
    } else {
        renderTarget_->Clear(HexColor(kColorBgCanvas));
    }
    if (auroraCyanBrush_) {
        renderTarget_->FillRectangle(fullCanvas, auroraCyanBrush_.Get());
    }
    if (auroraVioletBrush_) {
        renderTarget_->FillRectangle(fullCanvas, auroraVioletBrush_.Get());
    }

    // 1. Header
    const float pad = 24.0f;
    brush_->SetColor(HexColor(0xF8FAFC));
    renderTarget_->DrawTextW(
        kAppTitle.data(), static_cast<UINT32>(kAppTitle.size()),
        titleFormat_.Get(), D2D1::RectF(pad, 10.0f, statusPillRect_.left - 8.0f, 46.0f), brush_.Get());

    const wchar_t* badgeText = nullptr;
    uint32_t badgeHex = 0;
    ResolveStatusDisplay(st, badgeText, badgeHex);

    brush_->SetColor(HexColor(badgeHex, 0.14f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(statusPillRect_, 12.0f, 12.0f), brush_.Get());
    brush_->SetColor(HexColor(badgeHex, 0.65f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(statusPillRect_, 12.0f, 12.0f), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(badgeHex));
    renderTarget_->FillEllipse(
        D2D1::Ellipse(D2D1::Point2F(statusPillRect_.left + 13.0f, (statusPillRect_.top + statusPillRect_.bottom) * 0.5f), 3.5f, 3.5f),
        brush_.Get());
    const D2D1_RECT_F pillTextRect = D2D1::RectF(
        statusPillRect_.left + 22.0f,
        statusPillRect_.top,
        statusPillRect_.right - 8.0f,
        statusPillRect_.bottom);
    brush_->SetColor(HexColor(badgeHex == kColorCyan ? kColorCyanText : (badgeHex == 0x64748B ? 0xCBD5E1 : badgeHex)));
    renderTarget_->DrawTextW(badgeText, static_cast<UINT32>(::wcslen(badgeText)), badgeFormat_.Get(), pillTextRect, brush_.Get());

    const bool addHovered = (hoverTarget_ == HitTarget::AddBtn);
    ID2D1Brush* addFillBrush = addHovered
        ? static_cast<ID2D1Brush*>(ctaHoverGradBrush_.Get())
        : static_cast<ID2D1Brush*>(ctaGradBrush_.Get());
    if (addFillBrush) {
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, 9.0f, 9.0f), addFillBrush);
    } else {
        brush_->SetColor(HexColor(addHovered ? kColorCyanHover : kColorCyan));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, 9.0f, 9.0f), brush_.Get());
    }
    brush_->SetColor(HexColor(0xFFFFFF, addHovered ? 0.28f : 0.16f));
    renderTarget_->DrawLine(
        D2D1::Point2F(addBtnRect_.left + 10.0f, addBtnRect_.top + 0.75f),
        D2D1::Point2F(addBtnRect_.right - 10.0f, addBtnRect_.top + 0.75f),
        brush_.Get(),
        1.0f);
    brush_->SetColor(HexColor(0xFFFFFF));
    constexpr std::wstring_view kAddBtn = L"+  Th\u00eam h\u00ecnh n\u1ec1n";
    renderTarget_->DrawTextW(
        kAddBtn.data(), static_cast<UINT32>(kAddBtn.size()),
        sectionFormat_.Get(), addBtnRect_, brush_.Get());

    // 1.5 Display Bar
    DrawDisplayBar(st);

    // 2. Saved Wallpapers Gallery
    renderTarget_->PushAxisAlignedClip(galleryAreaRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (cards_.empty()) {
        const bool emptyHovered = (hoverTarget_ == HitTarget::DropSlot);
        brush_->SetColor(HexColor(emptyHovered ? kColorCardHover : kColorCardBg, 0.88f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(emptyDropRect_, 14.0f, 14.0f), brush_.Get());
        brush_->SetColor(HexColor(emptyHovered ? kColorCyanHover : kColorVioletHover, emptyHovered ? 0.80f : 0.45f));
        renderTarget_->DrawRoundedRectangle(
            D2D1::RoundedRect(emptyDropRect_, 14.0f, 14.0f), brush_.Get(), 1.5f, dashedStroke_.Get());

        const float cx = (emptyDropRect_.left + emptyDropRect_.right) * 0.5f;
        const float cy = (emptyDropRect_.top + emptyDropRect_.bottom) * 0.5f - 24.0f;
        brush_->SetColor(HexColor(kColorViolet, emptyHovered ? 0.34f : 0.20f));
        renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 22.0f, 22.0f), brush_.Get());
        brush_->SetColor(HexColor(emptyHovered ? kColorCyanHover : kColorCyan));
        renderTarget_->DrawLine(D2D1::Point2F(cx - 8.0f, cy), D2D1::Point2F(cx + 8.0f, cy), brush_.Get(), 2.0f);
        renderTarget_->DrawLine(D2D1::Point2F(cx, cy - 8.0f), D2D1::Point2F(cx, cy + 8.0f), brush_.Get(), 2.0f);

        const D2D1_RECT_F emptyTextRect = D2D1::RectF(
            emptyDropRect_.left + 24.0f,
            cy + 32.0f,
            emptyDropRect_.right - 24.0f,
            cy + 88.0f);
        brush_->SetColor(HexColor(emptyHovered ? 0xF8FAFC : 0xCBD5E1));
        constexpr std::wstring_view kEmpty =
            L"Th\u01b0 vi\u1ec7n Lucas Wallpaper \u0111ang tr\u1ed1ng.\nB\u1ea5m v\u00e0o \u0111\u00e2y ho\u1eb7c \"+ Th\u00eam h\u00ecnh n\u1ec1n\" \u0111\u1ec3 ch\u1ecdn video, Live Photo ho\u1eb7c \u1ea3nh t\u0129nh.";
        renderTarget_->DrawTextW(
            kEmpty.data(), static_cast<UINT32>(kEmpty.size()),
            smallFormat_.Get(), emptyTextRect, brush_.Get());
    } else {
        for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
            const auto& card = cards_[static_cast<size_t>(i)];
            if (card.cardRect.bottom < galleryAreaRect_.top || card.cardRect.top > galleryAreaRect_.bottom) {
                continue;
            }

            const bool isCardHovered = (hoverItemIdx_ == i &&
                (hoverTarget_ == HitTarget::Card || hoverTarget_ == HitTarget::CardDelete));

            brush_->SetColor(HexColor(
                card.active ? kColorCardActiveBg : (isCardHovered ? kColorCardHover : kColorCardBg),
                card.active ? 0.96f : 0.90f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), brush_.Get());

            if (card.active) {
                if (card.activeOnSelectedMonitor) {
                    brush_->SetColor(HexColor(kColorViolet, 0.20f));
                    const D2D1_RECT_F glowRect = D2D1::RectF(
                        card.cardRect.left - 1.25f, card.cardRect.top - 1.25f,
                        card.cardRect.right + 1.25f, card.cardRect.bottom + 1.25f);
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(glowRect, 13.25f, 13.25f), brush_.Get(), 2.5f);
                }
                if (card.activeOnSelectedMonitor && accentGradBrush_) {
                    accentGradBrush_->SetStartPoint(D2D1::Point2F(card.cardRect.left, card.cardRect.top));
                    accentGradBrush_->SetEndPoint(D2D1::Point2F(card.cardRect.right, card.cardRect.bottom));
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), accentGradBrush_.Get(), 1.75f);
                } else {
                    brush_->SetColor(HexColor(kColorCyanDark));
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), brush_.Get(), 1.75f);
                }
            } else {
                brush_->SetColor(HexColor(isCardHovered ? kColorBorderHover : kColorBorderSubtle, isCardHovered ? 0.90f : 0.72f));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), brush_.Get(), 1.0f);
            }

            // Concentric inner thumbnail (radius = 12 - 6 = 6px) with uniform Aspect-Fill crop
            const ThumbEntry* entry = GetOrLoadThumbnail(card.id, card.thumbPath);
            if (entry && entry->bitmap && entry->brush) {
                const D2D1_SIZE_F bmpSz = entry->bitmap->GetSize();
                const float dstW = std::max(1.0f, card.thumbRect.right - card.thumbRect.left);
                const float dstH = std::max(1.0f, card.thumbRect.bottom - card.thumbRect.top);
                const float scale = std::max(
                    dstW / std::max(1.0f, bmpSz.width),
                    dstH / std::max(1.0f, bmpSz.height));
                const float drawnW = bmpSz.width * scale;
                const float drawnH = bmpSz.height * scale;
                const float offsetX = card.thumbRect.left + (dstW - drawnW) * 0.5f;
                const float offsetY = card.thumbRect.top + (dstH - drawnH) * 0.5f;
                entry->brush->SetTransform(
                    D2D1::Matrix3x2F::Scale(scale, scale) *
                    D2D1::Matrix3x2F::Translation(offsetX, offsetY));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 6.0f, 6.0f), entry->brush.Get());
            } else {
                brush_->SetColor(HexColor(kColorWellBg));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 6.0f, 6.0f), brush_.Get());
            }

            // Bottom gradient scrim for readable badges on bright wallpapers
            if (thumbScrimBrush_) {
                const float thumbH = card.thumbRect.bottom - card.thumbRect.top;
                thumbScrimBrush_->SetStartPoint(D2D1::Point2F(card.thumbRect.left, card.thumbRect.top + thumbH * 0.50f));
                thumbScrimBrush_->SetEndPoint(D2D1::Point2F(card.thumbRect.left, card.thumbRect.bottom));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 6.0f, 6.0f), thumbScrimBrush_.Get());
            }

            brush_->SetColor(HexColor(0xFFFFFF, 0.08f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 6.0f, 6.0f), brush_.Get(), 1.0f);

            if (card.active && !card.activeBadge.empty()) {
                const D2D1_RECT_F activeTag = D2D1::RectF(
                    card.thumbRect.left + 7.0f, card.thumbRect.top + 7.0f,
                    card.thumbRect.left + 7.0f + card.activeBadgeW, card.thumbRect.top + 25.0f);
                if (card.activeOnSelectedMonitor && accentGradBrush_) {
                    accentGradBrush_->SetStartPoint(D2D1::Point2F(activeTag.left, activeTag.top));
                    accentGradBrush_->SetEndPoint(D2D1::Point2F(activeTag.right, activeTag.bottom));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(activeTag, 5.0f, 5.0f), accentGradBrush_.Get());
                } else {
                    brush_->SetColor(HexColor(card.activeOnSelectedMonitor ? kColorCyanDark : 0x263159, 0.94f));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(activeTag, 5.0f, 5.0f), brush_.Get());
                }
                brush_->SetColor(HexColor(0xFFFFFF));
                renderTarget_->DrawTextW(
                    card.activeBadge.c_str(),
                    static_cast<UINT32>(card.activeBadge.size()),
                    badgeFormat_.Get(),
                    activeTag,
                    brush_.Get());
            }

            if (!card.mediaBadge.empty()) {
                const D2D1_RECT_F typeTag = D2D1::RectF(
                    card.thumbRect.left + 7.0f, card.thumbRect.bottom - 24.0f,
                    card.thumbRect.left + 7.0f + card.mediaBadgeW, card.thumbRect.bottom - 6.0f);
                if (card.mediaKind == CardMediaKind::StaticImage) {
                    brush_->SetColor(HexColor(0x1E293B, 0.92f));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(typeTag, 5.0f, 5.0f), brush_.Get());
                    brush_->SetColor(HexColor(0x94A3B8, 0.55f));
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(typeTag, 5.0f, 5.0f), brush_.Get(), 1.0f);
                    brush_->SetColor(HexColor(0xE2E8F0));
                } else {
                    brush_->SetColor(HexColor(kColorCyan, 0.94f));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(typeTag, 5.0f, 5.0f), brush_.Get());
                    brush_->SetColor(HexColor(0x041319));
                }
                renderTarget_->DrawTextW(
                    card.mediaBadge.c_str(),
                    static_cast<UINT32>(card.mediaBadge.size()),
                    badgeFormat_.Get(),
                    typeTag,
                    brush_.Get());
            }

            if (card.isFileMissing) {
                const D2D1_RECT_F missTag = D2D1::RectF(
                    card.thumbRect.right - 72.0f, card.thumbRect.bottom - 24.0f,
                    card.thumbRect.right - 7.0f, card.thumbRect.bottom - 6.0f);
                brush_->SetColor(HexColor(0xDC2626, 0.94f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(missTag, 5.0f, 5.0f), brush_.Get());
                brush_->SetColor(HexColor(0xFFFFFF));
                constexpr std::wstring_view kMissing = L"Thi\u1ebfu t\u1ec7p";
                renderTarget_->DrawTextW(kMissing.data(), static_cast<UINT32>(kMissing.size()), badgeFormat_.Get(), missTag, brush_.Get());
            } else if (!card.resolutionBadge.empty()) {
                const D2D1_RECT_F resTag = D2D1::RectF(
                    card.thumbRect.right - 44.0f, card.thumbRect.bottom - 24.0f,
                    card.thumbRect.right - 7.0f, card.thumbRect.bottom - 6.0f);
                brush_->SetColor(HexColor(kColorWellBg, 0.86f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(resTag, 5.0f, 5.0f), brush_.Get());
                brush_->SetColor(HexColor(kColorCyanText));
                renderTarget_->DrawTextW(
                    card.resolutionBadge.c_str(),
                    static_cast<UINT32>(card.resolutionBadge.size()),
                    badgeFormat_.Get(),
                    resTag,
                    brush_.Get());
            }

            if (isCardHovered) {
                const bool delHovered = (hoverTarget_ == HitTarget::CardDelete);
                const float cx = (card.deleteRect.left + card.deleteRect.right) * 0.5f;
                const float cy = (card.deleteRect.top + card.deleteRect.bottom) * 0.5f;
                const float r = (card.deleteRect.right - card.deleteRect.left) * 0.5f;
                brush_->SetColor(HexColor(delHovered ? 0xEF4444 : kColorWellBg, delHovered ? 0.96f : 0.82f));
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
                brush_->SetColor(HexColor(0xFFFFFF));
                renderTarget_->DrawTextW(L"\u00D7", 1, sectionFormat_.Get(), card.deleteRect, brush_.Get());
            }

            brush_->SetColor(HexColor(card.active ? 0xF8FAFC : 0xCBD5E1));
            renderTarget_->DrawTextW(
                card.name.c_str(),
                static_cast<UINT32>(card.name.size()),
                bodyFormat_.Get(),
                card.labelRect,
                brush_.Get());
        }

        if (hasDropSlot_ &&
            dropSlotRect_.bottom >= galleryAreaRect_.top &&
            dropSlotRect_.top <= galleryAreaRect_.bottom) {
            const bool slotHovered = (hoverTarget_ == HitTarget::DropSlot);
            brush_->SetColor(HexColor(slotHovered ? kColorCardHover : 0x121832, 0.88f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(dropSlotRect_, 12.0f, 12.0f), brush_.Get());
            brush_->SetColor(HexColor(slotHovered ? kColorCyanHover : kColorVioletHover, slotHovered ? 0.82f : 0.44f));
            renderTarget_->DrawRoundedRectangle(
                D2D1::RoundedRect(dropSlotRect_, 12.0f, 12.0f), brush_.Get(), 1.4f, dashedStroke_.Get());

            const float cx = (dropSlotRect_.left + dropSlotRect_.right) * 0.5f;
            const float cy = (dropSlotRect_.top + dropSlotRect_.bottom) * 0.5f - 10.0f;
            brush_->SetColor(HexColor(kColorViolet, slotHovered ? 0.34f : 0.20f));
            renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 18.0f, 18.0f), brush_.Get());
            brush_->SetColor(HexColor(slotHovered ? kColorCyanHover : kColorCyan));
            renderTarget_->DrawLine(D2D1::Point2F(cx - 7.0f, cy), D2D1::Point2F(cx + 7.0f, cy), brush_.Get(), 2.0f);
            renderTarget_->DrawLine(D2D1::Point2F(cx, cy - 7.0f), D2D1::Point2F(cx, cy + 7.0f), brush_.Get(), 2.0f);

            const D2D1_RECT_F slotLabelRect = D2D1::RectF(
                dropSlotRect_.left + 12.0f, cy + 24.0f,
                dropSlotRect_.right - 12.0f, dropSlotRect_.bottom - 12.0f);
            brush_->SetColor(HexColor(slotHovered ? 0xF8FAFC : 0xCBD5E1));
            constexpr std::wstring_view kDropText = L"Th\u00eam h\u00ecnh n\u1ec1n";
            renderTarget_->DrawTextW(
                kDropText.data(), static_cast<UINT32>(kDropText.size()),
                smallFormat_.Get(), slotLabelRect, brush_.Get());
        }
    }

    renderTarget_->PopAxisAlignedClip();

    if (maxScrollY_ > 0.0f) {
        const float trackH = galleryAreaRect_.bottom - galleryAreaRect_.top;
        const float thumbRatio = trackH / (trackH + maxScrollY_);
        const float barH = std::max(28.0f, trackH * thumbRatio);
        const float barY = galleryAreaRect_.top + (scrollY_ / maxScrollY_) * (trackH - barH);
        const D2D1_RECT_F barRect = D2D1::RectF(galleryAreaRect_.right - 4.0f, barY, galleryAreaRect_.right, barY + barH);
        brush_->SetColor(HexColor(kColorBorderHover, 0.72f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(barRect, 2.0f, 2.0f), brush_.Get());
    }

    // Floating Toast Notice above Dock (never hides header controls)
    if (!noticeText_.empty()) {
        const bool isErrorNotice =
            noticeText_.rfind(L"L\u1ed7i", 0) == 0 ||
            noticeText_.rfind(L"Kh\u00f4ng", 0) == 0 ||
            noticeText_.rfind(L"File", 0) == 0;
        const uint32_t borderHex = isErrorNotice ? 0xEF4444 : kColorCyan;
        const bool noticeHover = (hoverTarget_ == HitTarget::NoticeBanner);
        brush_->SetColor(HexColor(0x0E142B, 0.96f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(noticeRect_, 10.0f, 10.0f), brush_.Get());
        brush_->SetColor(HexColor(borderHex, noticeHover ? 0.95f : 0.72f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(noticeRect_, 10.0f, 10.0f), brush_.Get(), 1.15f);
        brush_->SetColor(HexColor(isErrorNotice ? 0xFCA5A5 : kColorCyanText));
        renderTarget_->DrawTextW(
            noticeText_.c_str(),
            static_cast<UINT32>(noticeText_.size()),
            smallFormat_.Get(),
            D2D1::RectF(noticeRect_.left + 14.0f, noticeRect_.top + 4.0f, noticeRect_.right - 14.0f, noticeRect_.bottom - 4.0f),
            brush_.Get());
    }

    // 3. Bottom Control Dock (3+1 spacious Vietnamese layout)
    brush_->SetColor(HexColor(kColorBgDock, 0.95f));
    renderTarget_->FillRectangle(dockRect_, brush_.Get());
    brush_->SetColor(HexColor(kColorBorderSubtle, 0.85f));
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, dockRect_.top), D2D1::Point2F(dipWidth_, dockRect_.top), brush_.Get(), 1.0f);

    DrawToggleSwitch(
        toggleBootRect_,
        L"T\u1ef1 b\u1eadt c\u00f9ng Windows",
        st.serviceInstalled,
        hoverTarget_ == HitTarget::ToggleInstantBoot);
    DrawToggleSwitch(
        toggleBatteryRect_,
        L"T\u1ea1m d\u1eebng khi d\u00f9ng Pin",
        st.pauseOnBattery,
        hoverTarget_ == HitTarget::ToggleBatteryPause);
    DrawToggleSwitch(
        toggleLockSyncRect_,
        L"\u0110\u1ed3ng b\u1ed9 m\u00e0n h\u00ecnh kh\u00f3a",
        st.syncLockScreen,
        hoverTarget_ == HitTarget::ToggleSyncLockScreen);

    // Row 2: Full-width Auto-Pause strip with vertical divider separating sub-chips
    const bool fsRowHovered = (hoverTarget_ == HitTarget::ToggleFullscreenPause);
    brush_->SetColor(HexColor(fsRowHovered ? 0x1B2344 : 0x131932, 0.94f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(toggleFullscreenRect_, 9.0f, 9.0f), brush_.Get());
    brush_->SetColor(HexColor(st.pauseOnFullscreen ? kColorVioletHover : kColorBorderSubtle, st.pauseOnFullscreen ? 0.50f : 0.85f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(toggleFullscreenRect_, 9.0f, 9.0f), brush_.Get(), 1.0f);

    const float dividerX = hasFullscreenScopeRect_
        ? (fullscreenScopeRect_.left - 12.0f)
        : (toggleFullscreenRect_.left + 252.0f);
    const float fsPillW = 36.0f;
    const float fsPillH = 18.0f;
    const float fsPillX = toggleFullscreenRect_.left + 252.0f - 14.0f - fsPillW;
    const float fsPillY = (toggleFullscreenRect_.top + toggleFullscreenRect_.bottom - fsPillH) * 0.5f;
    const D2D1_RECT_F fsPillRect = D2D1::RectF(fsPillX, fsPillY, fsPillX + fsPillW, fsPillY + fsPillH);
    DrawSwitchPill(fsPillRect, st.pauseOnFullscreen);

    const D2D1_RECT_F fsLabelRect = D2D1::RectF(
        toggleFullscreenRect_.left + 14.0f,
        toggleFullscreenRect_.top,
        fsPillRect.left - 8.0f,
        toggleFullscreenRect_.bottom);
    brush_->SetColor(HexColor(st.pauseOnFullscreen || fsRowHovered ? 0xF1F5F9 : 0xCBD5E1));
    constexpr std::wstring_view kFsTitle = L"T\u1ef1 d\u1eebng khi to\u00e0n m\u00e0n h\u00ecnh";
    renderTarget_->DrawTextW(kFsTitle.data(), static_cast<UINT32>(kFsTitle.size()), switchFormat_.Get(), fsLabelRect, brush_.Get());

    brush_->SetColor(HexColor(kColorBorderSubtle, 0.85f));
    renderTarget_->DrawLine(
        D2D1::Point2F(dividerX, toggleFullscreenRect_.top + 8.0f),
        D2D1::Point2F(dividerX, toggleFullscreenRect_.bottom - 8.0f),
        brush_.Get(),
        1.0f);

    if (hasFullscreenScopeRect_) {
        const bool scopeHovered = (hoverTarget_ == HitTarget::ToggleFullscreenScope);
        const bool perMonScope = (st.fullscreenPauseScope == FullscreenPauseScope::PerMonitor);
        brush_->SetColor(HexColor(scopeHovered ? 0x222B56 : 0x182044));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fullscreenScopeRect_, 6.5f, 6.5f), brush_.Get());
        brush_->SetColor(HexColor(scopeHovered ? kColorCyanHover : kColorVioletHover, 0.65f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fullscreenScopeRect_, 6.5f, 6.5f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(perMonScope ? kColorCyanText : kColorVioletText));
        const wchar_t* scopeLabel = perMonScope
            ? L"Ph\u1ea1m vi: M\u00e0n \u0111ang d\u00f9ng"
            : L"Ph\u1ea1m vi: M\u1ecdi m\u00e0n h\u00ecnh";
        renderTarget_->DrawTextW(
            scopeLabel,
            static_cast<UINT32>(::wcslen(scopeLabel)),
            badgeFormat_.Get(),
            fullscreenScopeRect_,
            brush_.Get());

        const bool maxHovered = (hoverTarget_ == HitTarget::TogglePauseMaximized);
        brush_->SetColor(HexColor(st.pauseOnMaximized ? (maxHovered ? 0x163847 : 0x102836) : (maxHovered ? 0x1E2648 : 0x141A36)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fullscreenMaximizedRect_, 6.5f, 6.5f), brush_.Get());
        brush_->SetColor(HexColor(st.pauseOnMaximized ? (maxHovered ? kColorCyanHover : kColorCyan) : kColorBorderHover, st.pauseOnMaximized ? 0.65f : 0.85f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fullscreenMaximizedRect_, 6.5f, 6.5f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(st.pauseOnMaximized ? kColorCyanText : 0x94A3B8));
        const wchar_t* maxLabel = st.pauseOnMaximized
            ? L"K\u00e8m c\u1eeda s\u1ed5 ph\u00f3ng to"
            : L"Ch\u1ec9 to\u00e0n m\u00e0n h\u00ecnh";
        renderTarget_->DrawTextW(
            maxLabel,
            static_cast<UINT32>(::wcslen(maxLabel)),
            badgeFormat_.Get(),
            fullscreenMaximizedRect_,
            brush_.Get());
    } else {
        const D2D1_RECT_F hintRect = D2D1::RectF(
            dividerX + 14.0f,
            toggleFullscreenRect_.top,
            toggleFullscreenRect_.right - 14.0f,
            toggleFullscreenRect_.bottom);
        brush_->SetColor(HexColor(0x64748B));
        constexpr std::wstring_view kOffHint = L"\u0110ang t\u1eaft \u2014 b\u1eadt \u0111\u1ec3 t\u00f9y ch\u1ec9nh ph\u1ea1m vi";
        renderTarget_->DrawTextW(kOffHint.data(), static_cast<UINT32>(kOffHint.size()), subtitleFormat_.Get(), hintRect, brush_.Get());
    }

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        ReleaseAllD2dResources();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

GuiWindow::HitTarget GuiWindow::HitTest(float dipX, float dipY, int* outItemIdx) const noexcept {
    if (outItemIdx) *outItemIdx = -1;

    if (PointInRect(dipX, dipY, addBtnRect_)) return HitTarget::AddBtn;

    if (allMonitorsTileRect_.right > allMonitorsTileRect_.left && PointInRect(dipX, dipY, allMonitorsTileRect_)) {
        return HitTarget::AllMonitorsTile;
    }
    for (size_t i = 0; i < monitorTileRects_.size(); ++i) {
        if (PointInRect(dipX, dipY, monitorTileRects_[i])) {
            if (outItemIdx) *outItemIdx = static_cast<int>(i);
            return HitTarget::MonitorTile;
        }
    }

    if (PointInRect(dipX, dipY, toggleBootRect_)) return HitTarget::ToggleInstantBoot;
    if (hasFullscreenScopeRect_ && PointInRect(dipX, dipY, fullscreenMaximizedRect_)) {
        return HitTarget::TogglePauseMaximized;
    }
    if (hasFullscreenScopeRect_ && PointInRect(dipX, dipY, fullscreenScopeRect_)) {
        return HitTarget::ToggleFullscreenScope;
    }
    if (PointInRect(dipX, dipY, toggleFullscreenRect_)) return HitTarget::ToggleFullscreenPause;
    if (PointInRect(dipX, dipY, toggleBatteryRect_)) return HitTarget::ToggleBatteryPause;
    if (PointInRect(dipX, dipY, toggleLockSyncRect_)) return HitTarget::ToggleSyncLockScreen;

    if (!noticeText_.empty() && PointInRect(dipX, dipY, noticeRect_)) {
        return HitTarget::NoticeBanner;
    }

    if (PointInRect(dipX, dipY, galleryAreaRect_)) {
        if (cards_.empty() && PointInRect(dipX, dipY, emptyDropRect_)) {
            return HitTarget::DropSlot;
        }
        for (int i = 0; i < static_cast<int>(cards_.size()); ++i) {
            const auto& card = cards_[static_cast<size_t>(i)];
            if (PointInRect(dipX, dipY, card.cardRect)) {
                if (outItemIdx) *outItemIdx = i;
                if (PointInRect(dipX, dipY, card.deleteRect)) {
                    return HitTarget::CardDelete;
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

void GuiWindow::ShowCardAssignMenu(int cardIdx, POINT screenPt) {
    if (cardIdx < 0 || static_cast<size_t>(cardIdx) >= cards_.size()) {
        return;
    }
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    if (st.monitors.size() < 2) {
        return;
    }

    const std::wstring cardId = cards_[static_cast<size_t>(cardIdx)].id;
    HMENU menu = ::CreatePopupMenu();
    if (!menu) {
        return;
    }

    bool allShareCard = !cardId.empty();
    for (const auto& mon : st.monitors) {
        if (mon.activeWallpaperId != cardId) {
            allShareCard = false;
            break;
        }
    }

    constexpr UINT kCmdAllMonitors = 1;
    constexpr UINT kCmdMonitorBase = 100;
    ::AppendMenuW(
        menu,
        MF_STRING | (allShareCard ? MF_CHECKED : 0),
        kCmdAllMonitors,
        L"\u0110\u1eb7t cho t\u1ea5t c\u1ea3 m\u00e0n h\u00ecnh");
    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    for (size_t i = 0; i < st.monitors.size(); ++i) {
        const auto& mon = st.monitors[i];
        std::wstring label = L"\u0110\u1eb7t cho M\u00e0n " + std::to_wstring(i + 1);
        if (mon.isPrimary) {
            label += L" \u2605";
        }
        const bool monMatches = (!cardId.empty() && mon.activeWallpaperId == cardId);
        ::AppendMenuW(
            menu,
            MF_STRING | (monMatches ? MF_CHECKED : 0),
            kCmdMonitorBase + static_cast<UINT>(i),
            label.c_str());
    }

    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(
        menu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON,
        screenPt.x,
        screenPt.y,
        0,
        hwnd_,
        nullptr));
    ::DestroyMenu(menu);

    if (cmd == 0 || !callbacks_.onAssignWallpaper) {
        return;
    }
    if (cmd == kCmdAllMonitors) {
        callbacks_.onAssignWallpaper(cardId, -1);
        Refresh();
    } else if (cmd >= kCmdMonitorBase && (cmd - kCmdMonitorBase) < st.monitors.size()) {
        callbacks_.onAssignWallpaper(cardId, static_cast<int>(cmd - kCmdMonitorBase));
        Refresh();
    }
}

void GuiWindow::OpenMediaPickerDialog() {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return;
    }

    const COMDLG_FILTERSPEC filters[] = {
        {L"H\u00ecnh n\u1ec1n \u0111\u1ed9ng & \u1ea2nh t\u0129nh", L"*.mp4;*.mov;*.m4v;*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.tif;*.tiff;*.heic"},
        {L"Video & Live Photo (*.mp4;*.mov;*.heic;*.jpg)", L"*.mp4;*.mov;*.m4v;*.heic;*.jpg;*.jpeg"},
        {L"\u1ea2nh t\u0129nh (*.jpg;*.png;*.bmp;*.webp;*.tif;*.heic)", L"*.jpg;*.jpeg;*.png;*.bmp;*.webp;*.tif;*.tiff;*.heic"},
        {L"T\u1ea5t c\u1ea3 t\u1ec7p", L"*.*"}
    };
    dlg->SetFileTypes(ARRAYSIZE(filters), filters);
    dlg->SetTitle(L"Ch\u1ecdn Video, Live Photo ho\u1eb7c \u1ea2nh t\u0129nh");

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
            mmi->ptMinTrackSize.x = ::MulDiv(820, static_cast<int>(dpi_), 96);
            mmi->ptMinTrackSize.y = ::MulDiv(580, static_cast<int>(dpi_), 96);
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
                ::SetCursor(::LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN: {
            float dx = 0.0f;
            float dy = 0.0f;
            toDip(lParam, dx, dy);

            int idx = -1;
            const HitTarget hit = HitTest(dx, dy, &idx);
            switch (hit) {
                case HitTarget::AddBtn:
                case HitTarget::DropSlot:
                    OpenMediaPickerDialog();
                    return 0;
                case HitTarget::NoticeBanner:
                    ClearNotice();
                    return 0;
                case HitTarget::AllMonitorsTile:
                    if (callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(-1);
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonitorTile:
                    if (idx >= 0 && callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(idx);
                        Refresh();
                    }
                    return 0;
                case HitTarget::Card:
                    if (idx >= 0 && idx < static_cast<int>(cards_.size()) && callbacks_.onAssignWallpaper) {
                        const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        const int targetMon = st.monitors.size() >= 2 ? st.targetMonitorIndex : -1;
                        callbacks_.onAssignWallpaper(cards_[static_cast<size_t>(idx)].id, targetMon);
                        Refresh();
                    }
                    return 0;
                case HitTarget::CardDelete:
                    if (idx >= 0 && idx < static_cast<int>(cards_.size()) && callbacks_.onDeleteWallpaper) {
                        callbacks_.onDeleteWallpaper(cards_[static_cast<size_t>(idx)].id);
                        Refresh();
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
            if (HitTest(dx, dy, &idx) == HitTarget::Card && idx >= 0) {
                POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                ::ClientToScreen(hwnd_, &pt);
                ShowCardAssignMenu(idx, pt);
            }
            return 0;
        }

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (maxScrollY_ > 0.0f) {
                scrollY_ = std::clamp(scrollY_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, maxScrollY_);
                Refresh();
            }
            return 0;
        }

        case WM_KEYDOWN: {
            const float pageStep = std::max(120.0f, (galleryAreaRect_.bottom - galleryAreaRect_.top) * 0.85f);
            float nextScroll = scrollY_;
            switch (wParam) {
                case VK_ESCAPE:
                    Hide();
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
