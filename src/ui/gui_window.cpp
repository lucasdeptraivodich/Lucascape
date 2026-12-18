#include "ui/gui_window.h"
#include "common/crash_guard.h"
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
constexpr std::wstring_view kAppTitle = L"KinoWall";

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

    if (width >= 5120 || height >= 2880) {
        outResTier = L"5K";
    } else if (width >= 3840 || height >= 2160) {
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

[[nodiscard]] std::wstring BuildCardSubtitle(
    const WallpaperItem& item,
    std::wstring_view resTier,
    bool isMissing,
    const UiStrings& str) {

    if (isMissing) {
        return std::wstring(str.missingFileBadge);
    }
    std::wstring out(item.IsStaticImage()
        ? str.mediaStatic
        : (item.isLivePhoto ? str.mediaLivePhoto : str.mediaVideo));
    if (!resTier.empty()) {
        out += L" \u00b7 ";
        out += resTier;
    } else if (item.width > 0 && item.height > 0) {
        out += L" \u00b7 " + std::to_wstring(item.width) + L"\u00d7" + std::to_wstring(item.height);
    }
    if (!item.IsStaticImage() && item.fps > 0) {
        out += L" \u00b7 " + std::to_wstring(item.fps) + L" FPS";
    }
    return out;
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
        1120,
        630,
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
        ::MulDiv(1120, static_cast<int>(dpi_), 96),
        ::MulDiv(630, static_cast<int>(dpi_), 96)};
    if (!::AdjustWindowRectExForDpi(&clientRc, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi_)) {
        ::AdjustWindowRectEx(&clientRc, WS_OVERLAPPEDWINDOW, FALSE, 0);
    }

    int winW = clientRc.right - clientRc.left;
    int winH = clientRc.bottom - clientRc.top;
    int winX = 0;
    int winY = 0;
    UINT posFlags = SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE;

    HMONITOR hMon = ::MonitorFromWindow(hwnd_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    if (hMon && ::GetMonitorInfoW(hMon, &mi)) {
        const int workW = mi.rcWork.right - mi.rcWork.left;
        const int workH = mi.rcWork.bottom - mi.rcWork.top;
        winW = std::min(winW, std::max(400, workW - ::MulDiv(24, static_cast<int>(dpi_), 96)));
        winH = std::min(winH, std::max(360, workH - ::MulDiv(16, static_cast<int>(dpi_), 96)));
        winX = mi.rcWork.left + (workW - winW) / 2;
        winY = mi.rcWork.top + (workH - winH) / 2;
        posFlags = SWP_NOZORDER | SWP_NOACTIVATE;
    }

    ::SetWindowPos(hwnd_, nullptr, winX, winY, winW, winH, posFlags);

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

void GuiWindow::InvalidateThumbnail(const std::wstring& id) {
    if (!id.empty()) {
        thumbCache_.erase(id);
    } else {
        thumbCache_.clear();
    }
    ++thumbEpoch_;
    lastUiSignature_ = 0;
    Refresh();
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

    return makeFmt(18.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, pageTitleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(14.5f, DWRITE_FONT_WEIGHT_BOLD, titleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, sectionFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, bodyFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_MEDIUM, switchFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, subtitleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, smallFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_MEDIUM, metaRightFormat_, DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(11.0f, DWRITE_FONT_WEIGHT_MEDIUM, badgeFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true);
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

    if (wicFactory_ && hInstance_) {
        HICON hLogo = static_cast<HICON>(::LoadImageW(
            hInstance_, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 64, 64, LR_DEFAULTCOLOR));
        if (hLogo) {
            ComPtr<IWICBitmap> wicBmp;
            ComPtr<IWICFormatConverter> converter;
            if (SUCCEEDED(wicFactory_->CreateBitmapFromHICON(hLogo, &wicBmp)) &&
                SUCCEEDED(wicFactory_->CreateFormatConverter(&converter)) &&
                SUCCEEDED(converter->Initialize(
                    wicBmp.Get(),
                    GUID_WICPixelFormat32bppPBGRA,
                    WICBitmapDitherTypeNone,
                    nullptr,
                    0.0,
                    WICBitmapPaletteTypeCustom))) {
                static_cast<void>(renderTarget_->CreateBitmapFromWicBitmap(
                    converter.Get(), nullptr, &brandLogoBitmap_));
            }
            ::DestroyIcon(hLogo);
        }
    }
    return true;
}

void GuiWindow::ReleaseAllD2dResources() {
    thumbCache_.clear();
    brandLogoBitmap_.Reset();
    brush_.Reset();
    ambientBleedBrush_.Reset();
    thumbScrimBrush_.Reset();
    brushCachedW_ = 0.0f;
    brushCachedH_ = 0.0f;
    cachedAmbientRgb_ = 0;
    dashedStroke_.Reset();
    renderTarget_.Reset();
    pageTitleFormat_.Reset();
    titleFormat_.Reset();
    subtitleFormat_.Reset();
    sectionFormat_.Reset();
    bodyFormat_.Reset();
    switchFormat_.Reset();
    smallFormat_.Reset();
    metaRightFormat_.Reset();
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
        const uint64_t byteCount = static_cast<uint64_t>(tw) * static_cast<uint64_t>(th) * 4ULL;
        if (byteCount <= 64ULL * 1024ULL * 1024ULL) {
            std::vector<uint8_t> pixels(static_cast<size_t>(byteCount));
            if (SUCCEEDED(converter->CopyPixels(nullptr, tw * 4, static_cast<UINT>(pixels.size()), pixels.data()))) {
                entry.dominantRgb = ExtractDominantAccentColorRgb(pixels.data(), tw, th, tw * 4);
            }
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
    h = HashWString(h, cfg.activeVideoPath);
    h = HashWString(h, selectedId_);
    h = HashWString(h, searchQuery_);
    h = HashWString(h, noticeText_);
    h = HashCombine(h, thumbEpoch_);
    h = HashCombine(h, static_cast<uint64_t>(activeTab_));
    h = HashCombine(h, static_cast<uint64_t>(activeFilter_));
    h = HashCombine(h, searchFocused_ ? 1ULL : 0ULL);
    h = HashCombine(h, static_cast<uint64_t>(cfg.language));
    h = HashCombine(h, cfg.dynamicAccent ? 1ULL : 0ULL);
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
        (st.fullscreenPaused ? (1ULL << 5) : 0ULL) |
        (st.batteryPaused ? (1ULL << 6) : 0ULL) |
        (st.sessionLocked ? (1ULL << 7) : 0ULL) |
        (st.pauseOnFullscreen ? (1ULL << 8) : 0ULL) |
        (st.pauseOnMaximized ? (1ULL << 9) : 0ULL) |
        (st.pauseOnBattery ? (1ULL << 10) : 0ULL) |
        (st.syncLockScreen ? (1ULL << 11) : 0ULL) |
        (st.serviceInstalled ? (1ULL << 12) : 0ULL);
    h = HashCombine(h, flags);
    h = HashCombine(h, static_cast<uint64_t>(st.serviceState));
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
    switch (activeFilter_) {
        case FilterPill::LiveOnly:
            if (item.IsStaticImage()) return false;
            break;
        case FilterPill::StaticOnly:
            if (!item.IsStaticImage()) return false;
            break;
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

    const bool isGalleryTab = (activeTab_ == SidebarTab::Library);
    showInspector_ = isGalleryTab;

    // 1. Context-Aware Studio Regions
    sidebarRect_ = D2D1::RectF(0.0f, 0.0f, kSidebarWidth, dipHeight_);
    inspectorRect_ = showInspector_
        ? D2D1::RectF(dipWidth_ - kInspectorWidth, 0.0f, dipWidth_, dipHeight_)
        : D2D1_RECT_F{};
    centerRect_ = D2D1::RectF(
        kSidebarWidth, 0.0f, showInspector_ ? inspectorRect_.left : dipWidth_, dipHeight_);

    // Sidebar Navigation (3 clear non-overlapping tabs)
    for (int i = 0; i < 3; ++i) {
        const float y = 74.0f + static_cast<float>(i) * 44.0f;
        navRects_[i] = D2D1::RectF(12.0f, y, kSidebarWidth - 12.0f, y + 38.0f);
    }

    // Sidebar Footer: Compact Now-Playing Status Card
    const float npBottom = dipHeight_ - 12.0f;
    const float npTop = npBottom - 52.0f;
    nowPlayingCardRect_ = D2D1::RectF(12.0f, npTop, kSidebarWidth - 12.0f, npBottom);
    nowPlayingThumbRect_ = D2D1::RectF(
        nowPlayingCardRect_.left + 10.0f, npTop + 12.5f,
        nowPlayingCardRect_.left + 58.0f, npTop + 39.5f);

    // Clear tab-specific rects
    cards_.clear();
    monitorCards_.clear();
    emptyDropRect_ = {};
    monModeSyncRect_ = {};
    monModePerRect_ = {};
    settingsStartupCardRect_ = {};
    settingsSystemCardRect_ = {};
    settingsAppearCardRect_ = {};
    toggleBootRect_ = {};
    toggleLockSyncRect_ = {};
    toggleFullscreenRect_ = {};
    fsScopeRowRect_ = {};
    fsScopeActiveRect_ = {};
    fsScopeAllRect_ = {};
    fsMaxRowRect_ = {};
    fsMaxOnlyRect_ = {};
    fsMaxIncludeRect_ = {};
    hasFullscreenSubRects_ = false;
    toggleBatteryRect_ = {};
    fitModeRowRect_ = {};
    settingFitCropRect_ = {};
    settingFitFitRect_ = {};
    langRowRect_ = {};
    settingsLangViRect_ = {};
    settingsLangEnRect_ = {};
    accentRowRect_ = {};
    settingsAccentMonoRect_ = {};
    settingsAccentDynamicRect_ = {};

    const float cPad = 24.0f;
    const float cLeft = centerRect_.left + cPad;
    const float cRight = centerRect_.right - cPad;
    const float cWidth = cRight - cLeft;

    if (isGalleryTab) {
        const float addW = 118.0f;
        const float searchW = std::clamp(cWidth * 0.39f, 175.0f, 250.0f);
        addBtnRect_ = D2D1::RectF(cRight - addW, 20.0f, cRight, 54.0f);
        searchBoxRect_ = D2D1::RectF(addBtnRect_.left - 10.0f - searchW, 20.0f, addBtnRect_.left - 10.0f, 54.0f);
        searchClearRect_ = searchQuery_.empty()
            ? D2D1_RECT_F{}
            : D2D1::RectF(searchBoxRect_.right - 28.0f, searchBoxRect_.top + 4.0f, searchBoxRect_.right - 4.0f, searchBoxRect_.bottom - 4.0f);
        pageTitleRect_ = D2D1::RectF(cLeft, 20.0f, searchBoxRect_.left - 12.0f, 54.0f);

        const std::wstring_view filterLabels[3] = {
            str.filterAll, str.filterLive, str.filterStatic};
        float chipX = cLeft;
        for (int i = 0; i < 3; ++i) {
            float tw = 0.0f;
            float th = 0.0f;
            MeasureTextSize(smallFormat_.Get(), filterLabels[i], 140.0f, 28.0f, tw, th);
            const float w = std::clamp(std::ceil(tw) + 24.0f, 54.0f, 120.0f);
            filterChipRects_[i] = D2D1::RectF(chipX, 66.0f, chipX + w, 94.0f);
            chipX += w + 8.0f;
        }

        contentAreaRect_ = D2D1::RectF(cLeft, 108.0f, cRight, dipHeight_ - 16.0f);

        const float areaW = (contentAreaRect_.right - contentAreaRect_.left) - 10.0f;
        const float gap = 14.0f;
        const int cols = std::max(2, static_cast<int>(std::floor((areaW + gap) / (196.0f + gap))));
        const float cardW = (areaW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
        const float thumbW = cardW - kCardPadding * 2.0f;
        const float thumbH = std::round(thumbW * 9.0f / 16.0f);
        const float cardH = kCardPadding + thumbH + 46.0f;

        std::vector<CardLayout> filtered;
        for (const auto& src : cfg.library) {
            CardLayout cl;
            cl.id = src.id;
            cl.thumbPath = src.thumbPath;
            cl.selected = (src.id == selectedId_);
            cl.mediaKind = src.IsStaticImage()
                ? CardMediaKind::StaticImage
                : (src.isLivePhoto ? CardMediaKind::LivePhoto : CardMediaKind::Video);

            std::wstring resTier;
            FormatCardDisplayInfo(src.name, src.width, src.height, cl.title, resTier);
            if (!ItemMatchesCurrentFilters(src, &cl)) {
                continue;
            }

            cl.isFileMissing = callbacks_.isWallpaperMissing ? callbacks_.isWallpaperMissing(cl.id) : false;
            cl.subMeta = BuildCardSubtitle(src, resTier, cl.isFileMissing, str);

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
                cl.statusBadgeW = std::clamp(std::ceil(bw) + 22.0f, 54.0f, 110.0f);
            }

            cl.dominantRgb = src.dominantColorRgb;
            if (const auto* thumb = GetOrLoadThumbnail(cl.id, cl.thumbPath)) {
                if (cl.dominantRgb == 0) cl.dominantRgb = thumb->dominantRgb;
            }
            filtered.push_back(std::move(cl));
        }

        const int visibleCount = static_cast<int>(filtered.size());
        const int rows = visibleCount > 0 ? ((visibleCount + cols - 1) / cols) : 0;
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
            cl.titleRect = D2D1::RectF(x + 10.0f, cl.thumbRect.bottom + 6.0f, x + cardW - 10.0f, cl.thumbRect.bottom + 26.0f);
            cl.metaRect = D2D1::RectF(x + 10.0f, cl.thumbRect.bottom + 25.0f, x + cardW - 10.0f, y + cardH - 5.0f);
            cards_.push_back(std::move(cl));
        }

        if (visibleCount == 0 && activeTab_ == SidebarTab::Library && searchQuery_.empty() && activeFilter_ == FilterPill::All) {
            emptyDropRect_ = D2D1::RectF(
                contentAreaRect_.left + 8.0f,
                contentAreaRect_.top + 12.0f,
                contentAreaRect_.right - 18.0f,
                contentAreaRect_.bottom - 12.0f);
        }
    } else if (activeTab_ == SidebarTab::MonitorSetup) {
        const float colW = std::min(820.0f, cWidth);
        const float colLeft = cLeft + (cWidth - colW) * 0.5f;
        const float colRight = colLeft + colW;
        pageTitleRect_ = D2D1::RectF(colLeft, 22.0f, colRight, 50.0f);

        const bool multiMonitor = st.monitors.size() >= 2;
        if (multiMonitor) {
            const float segW = 200.0f;
            monModeSyncRect_ = D2D1::RectF(colLeft, 88.0f, colLeft + segW, 122.0f);
            monModePerRect_ = D2D1::RectF(colLeft + segW + 10.0f, 88.0f, colLeft + segW * 2.0f + 10.0f, 122.0f);
        } else {
            monModeSyncRect_ = {};
            monModePerRect_ = {};
        }

        contentAreaRect_ = D2D1::RectF(colLeft, multiMonitor ? 158.0f : 92.0f, colRight, dipHeight_ - 16.0f);
        const float areaW = (contentAreaRect_.right - contentAreaRect_.left) - 10.0f;
        const float gap = 16.0f;
        const int cols = st.monitors.size() <= 1 ? 1 : 2;
        const float mCardW = (cols == 1) ? std::min(440.0f, areaW) : (areaW - gap) * 0.5f;
        const float mThumbH = std::round((mCardW - 16.0f) * 9.0f / 16.0f);
        const float mCardH = 8.0f + mThumbH + 54.0f;

        const int rows = st.monitors.empty() ? 0 : (static_cast<int>(st.monitors.size()) + cols - 1) / cols;
        const float totalH = rows > 0 ? (rows * mCardH + (rows - 1) * gap) : 0.0f;
        const float viewH = contentAreaRect_.bottom - contentAreaRect_.top;
        maxScrollY_ = std::max(0.0f, totalH - viewH);
        scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);

        const float startX = (cols == 1) ? (contentAreaRect_.left + (areaW - mCardW) * 0.5f) : contentAreaRect_.left;
        for (size_t i = 0; i < st.monitors.size(); ++i) {
            const int r = static_cast<int>(i) / cols;
            const int c = static_cast<int>(i) % cols;
            const float x = startX + static_cast<float>(c) * (mCardW + gap);
            const float y = contentAreaRect_.top + static_cast<float>(r) * (mCardH + gap) - scrollY_;

            MonitorCardLayout mcl;
            mcl.monitorIndex = static_cast<int>(i);
            mcl.cardRect = D2D1::RectF(x, y, x + mCardW, y + mCardH);
            mcl.thumbRect = D2D1::RectF(x + 8.0f, y + 8.0f, x + mCardW - 8.0f, y + 8.0f + mThumbH);
            mcl.isPrimary = st.monitors[i].isPrimary;
            mcl.targetSelected = (st.monitors.size() <= 1) || (st.targetMonitorIndex == static_cast<int>(i));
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
    } else {
        // Settings tab (full width, centered readable column, vertical scroll)
        const float colW = std::min(740.0f, cWidth);
        const float colLeft = cLeft + (cWidth - colW) * 0.5f;
        const float colRight = colLeft + colW;
        pageTitleRect_ = D2D1::RectF(colLeft, 22.0f, colRight, 50.0f);
        contentAreaRect_ = D2D1::RectF(colLeft, 86.0f, colRight, dipHeight_ - 16.0f);

        const float innerLeft = colLeft + 16.0f;
        const float innerRight = colRight - 26.0f;
        const float rowH = 58.0f;
        const float subRowH = 52.0f;
        const float rowGap = 8.0f;
        const float segW = 132.0f;
        const float segH = 30.0f;

        auto makeSegPair = [&](const D2D1_RECT_F& rowR, D2D1_RECT_F& leftOut, D2D1_RECT_F& rightOut) {
            const float cy = (rowR.top + rowR.bottom) * 0.5f;
            rightOut = D2D1::RectF(rowR.right - 12.0f - segW, cy - segH * 0.5f, rowR.right - 12.0f, cy + segH * 0.5f);
            leftOut = D2D1::RectF(rightOut.left - 6.0f - segW, cy - segH * 0.5f, rightOut.left - 6.0f, cy + segH * 0.5f);
        };

        // Pass 1: Measure total content height at y0 = 0
        float y = contentAreaRect_.top - scrollY_;
        const float yStart = y;

        // Card 1: Startup & Sync
        const float c1Top = y;
        y += 38.0f;
        toggleBootRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        y += rowH + rowGap;
        toggleLockSyncRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        y += rowH + 16.0f;
        settingsStartupCardRect_ = D2D1::RectF(colLeft, c1Top, colRight - 10.0f, y);
        y += 14.0f;

        // Card 2: Performance & Scaling
        const float c2Top = y;
        y += 38.0f;
        toggleFullscreenRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        y += rowH + rowGap;

        hasFullscreenSubRects_ = st.pauseOnFullscreen;
        if (hasFullscreenSubRects_) {
            fsScopeRowRect_ = D2D1::RectF(innerLeft + 14.0f, y, innerRight, y + subRowH);
            makeSegPair(fsScopeRowRect_, fsScopeActiveRect_, fsScopeAllRect_);
            y += subRowH + rowGap;

            fsMaxRowRect_ = D2D1::RectF(innerLeft + 14.0f, y, innerRight, y + subRowH);
            makeSegPair(fsMaxRowRect_, fsMaxOnlyRect_, fsMaxIncludeRect_);
            y += subRowH + rowGap;
        }

        toggleBatteryRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        y += rowH + rowGap;
        fitModeRowRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        makeSegPair(fitModeRowRect_, settingFitCropRect_, settingFitFitRect_);
        y += rowH + 16.0f;
        settingsSystemCardRect_ = D2D1::RectF(colLeft, c2Top, colRight - 10.0f, y);
        y += 14.0f;

        // Card 3: Appearance & Language
        const float c3Top = y;
        y += 38.0f;
        langRowRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        makeSegPair(langRowRect_, settingsLangViRect_, settingsLangEnRect_);
        y += rowH + rowGap;
        accentRowRect_ = D2D1::RectF(innerLeft, y, innerRight, y + rowH);
        makeSegPair(accentRowRect_, settingsAccentMonoRect_, settingsAccentDynamicRect_);
        y += rowH + 16.0f;
        settingsAppearCardRect_ = D2D1::RectF(colLeft, c3Top, colRight - 10.0f, y);

        const float totalH = (y - yStart);
        const float viewH = contentAreaRect_.bottom - contentAreaRect_.top;
        const float nextMaxScroll = std::max(0.0f, totalH - viewH);
        if (scrollY_ > nextMaxScroll) {
            const float delta = scrollY_ - nextMaxScroll;
            scrollY_ = nextMaxScroll;
            auto shiftY = [delta](D2D1_RECT_F& r) {
                r.top += delta;
                r.bottom += delta;
            };
            shiftY(settingsStartupCardRect_);
            shiftY(toggleBootRect_);
            shiftY(toggleLockSyncRect_);
            shiftY(settingsSystemCardRect_);
            shiftY(toggleFullscreenRect_);
            if (hasFullscreenSubRects_) {
                shiftY(fsScopeRowRect_);
                shiftY(fsScopeActiveRect_);
                shiftY(fsScopeAllRect_);
                shiftY(fsMaxRowRect_);
                shiftY(fsMaxOnlyRect_);
                shiftY(fsMaxIncludeRect_);
            }
            shiftY(toggleBatteryRect_);
            shiftY(fitModeRowRect_);
            shiftY(settingFitCropRect_);
            shiftY(settingFitFitRect_);
            shiftY(settingsAppearCardRect_);
            shiftY(langRowRect_);
            shiftY(settingsLangViRect_);
            shiftY(settingsLangEnRect_);
            shiftY(accentRowRect_);
            shiftY(settingsAccentMonoRect_);
            shiftY(settingsAccentDynamicRect_);
        }
        maxScrollY_ = nextMaxScroll;
    }

    // Floating Notice Toast (center bottom inside active workspace)
    if (!noticeText_.empty()) {
        const float maxBannerW = std::min(540.0f, cWidth - 16.0f);
        float tw = 0.0f;
        float th = 0.0f;
        MeasureTextSize(smallFormat_.Get(), noticeText_, maxBannerW - 36.0f, 50.0f, tw, th);
        const float bw = std::clamp(std::ceil(tw) + 36.0f, 180.0f, maxBannerW);
        const float bh = std::clamp(std::ceil(th) + 14.0f, 34.0f, 54.0f);
        const float bx = (centerRect_.left + centerRect_.right - bw) * 0.5f;
        const float by = dipHeight_ - bh - 20.0f;
        noticeRect_ = D2D1::RectF(bx, by, bx + bw, by + bh);
    } else {
        noticeRect_ = {};
    }

    // 3. Context-Aware Right Detail Panel (Library only)
    inspTargetRects_.clear();
    if (showInspector_) {
        const float iPad = 16.0f;
        const float iLeft = inspectorRect_.left + iPad;
        const float iRight = inspectorRect_.right - iPad;
        const float iWidth = iRight - iLeft;
        const float prevH = std::round(iWidth * 9.0f / 16.0f);
        inspPreviewRect_ = D2D1::RectF(iLeft, 50.0f, iRight, 50.0f + prevH);

        float iy = inspPreviewRect_.bottom + 60.0f;
        inspMetaCardRect_ = D2D1::RectF(iLeft, iy, iRight, iy + 90.0f);
        iy = inspMetaCardRect_.bottom + 12.0f;

        if (st.monitors.size() >= 2) {
            inspTargetLabelY_ = iy;
            iy += 20.0f;
            const size_t totalChips = 1 + std::min<size_t>(st.monitors.size(), 4);
            const float chipGap = 6.0f;
            const float chipW = (iWidth - chipGap * static_cast<float>(totalChips - 1)) / static_cast<float>(totalChips);
            for (size_t ci = 0; ci < totalChips; ++ci) {
                const float x0 = iLeft + static_cast<float>(ci) * (chipW + chipGap);
                inspTargetRects_.push_back(D2D1::RectF(x0, iy, x0 + chipW, iy + 28.0f));
            }
        }

        const float applyY1 = dipHeight_ - 16.0f;
        const float applyY0 = applyY1 - 38.0f;
        inspApplyRect_ = D2D1::RectF(iLeft, applyY0, iRight, applyY1);

        const float delY1 = applyY0 - 8.0f;
        const float delY0 = delY1 - 32.0f;
        inspDeleteRect_ = D2D1::RectF(iLeft, delY0, iRight, delY1);
    } else {
        inspPreviewRect_ = {};
        inspMetaCardRect_ = {};
        inspDeleteRect_ = {};
        inspApplyRect_ = {};
    }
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
            {0.65f, HexColor(kBgDarkGlassRgb, 0.08f)},
            {1.0f, HexColor(kBgDarkGlassRgb, 0.36f)}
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
        case 0: {  // 2x2 grid (Library)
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
        case 1: {  // Monitor Setup
            const D2D1_RECT_F scr = D2D1::RectF(iconRect.left, iconRect.top + 1.0f, iconRect.right, iconRect.bottom - 3.0f);
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(scr, 2.0f, 2.0f), brush_.Get(), 1.3f);
            renderTarget_->DrawLine(D2D1::Point2F(cx, scr.bottom), D2D1::Point2F(cx, iconRect.bottom), brush_.Get(), 1.3f);
            renderTarget_->DrawLine(D2D1::Point2F(cx - 4.0f, iconRect.bottom), D2D1::Point2F(cx + 4.0f, iconRect.bottom), brush_.Get(), 1.3f);
            break;
        }
        case 2:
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

void GuiWindow::DrawSwitchRow(
    const D2D1_RECT_F& rowRect,
    std::wstring_view title,
    std::wstring_view desc,
    bool checked,
    bool hovered,
    bool highlightWarning) {

    brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgCanvas, hovered ? 0.92f : 0.65f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const float pillW = 38.0f;
    const float pillH = 20.0f;
    const D2D1_RECT_F pillRect = D2D1::RectF(
        rowRect.right - 14.0f - pillW,
        (rowRect.top + rowRect.bottom - pillH) * 0.5f,
        rowRect.right - 14.0f,
        (rowRect.top + rowRect.bottom + pillH) * 0.5f);

    const float textRight = pillRect.left - 12.0f;
    const float midY = (rowRect.top + rowRect.bottom) * 0.5f;
    if (desc.empty()) {
        brush_->SetColor(HexColor(checked ? theme_.textPrimary : theme_.textSecondary));
        renderTarget_->DrawTextW(
            title.data(), static_cast<UINT32>(title.size()),
            switchFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, rowRect.top, textRight, rowRect.bottom),
            brush_.Get());
    } else {
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(
            title.data(), static_cast<UINT32>(title.size()),
            switchFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, rowRect.top + 8.0f, textRight, midY + 1.0f),
            brush_.Get());
        brush_->SetColor(HexColor(highlightWarning ? kStatusPausedRgb : theme_.textSecondary));
        renderTarget_->DrawTextW(
            desc.data(), static_cast<UINT32>(desc.size()),
            badgeFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, midY + 1.0f, textRight, rowRect.bottom - 7.0f),
            brush_.Get());
    }

    brush_->SetColor(HexColor(checked ? theme_.accentPrimary : theme_.bgElevated));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), brush_.Get(), 1.0f);

    const float knobCx = checked ? (pillRect.right - 10.0f) : (pillRect.left + 10.0f);
    const float knobCy = (pillRect.top + pillRect.bottom) * 0.5f;
    brush_->SetColor(HexColor(checked ? theme_.accentOnPrimary : theme_.textPrimary));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), 6.8f, 6.8f), brush_.Get());
}

void GuiWindow::DrawSegmentPairRow(
    const D2D1_RECT_F& rowRect,
    std::wstring_view title,
    std::wstring_view desc,
    const D2D1_RECT_F& leftRect,
    std::wstring_view leftLabel,
    const D2D1_RECT_F& rightRect,
    std::wstring_view rightLabel,
    bool leftSelected,
    HitTarget leftTarget,
    HitTarget rightTarget) {

    brush_->SetColor(HexColor(theme_.bgCanvas, 0.65f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rowRect, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const float textRight = leftRect.left - 12.0f;
    const float midY = (rowRect.top + rowRect.bottom) * 0.5f;
    if (desc.empty()) {
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(
            title.data(), static_cast<UINT32>(title.size()),
            switchFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, rowRect.top, textRight, rowRect.bottom),
            brush_.Get());
    } else {
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(
            title.data(), static_cast<UINT32>(title.size()),
            switchFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, rowRect.top + 8.0f, textRight, midY + 1.0f),
            brush_.Get());
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(
            desc.data(), static_cast<UINT32>(desc.size()),
            badgeFormat_.Get(),
            D2D1::RectF(rowRect.left + 14.0f, midY + 1.0f, textRight, rowRect.bottom - 7.0f),
            brush_.Get());
    }

    auto drawSeg = [&](const D2D1_RECT_F& r, std::wstring_view lbl, bool selected, bool hovered) {
        brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, kPillRadius, kPillRadius), brush_.Get());
        if (!selected) {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, kPillRadius, kPillRadius), brush_.Get(), 1.0f);
        }
        brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : (hovered ? theme_.textPrimary : theme_.textSecondary)));
        renderTarget_->DrawTextW(lbl.data(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), r, brush_.Get());
    };
    drawSeg(leftRect, leftLabel, leftSelected, hoverTarget_ == leftTarget);
    drawSeg(rightRect, rightLabel, !leftSelected, hoverTarget_ == rightTarget);
}

void GuiWindow::DrawSidebar(const RuntimeStatus& st, const AppConfig& cfg, const UiStrings& str) {
    if (ambientBleedBrush_) {
        renderTarget_->FillRectangle(sidebarRect_, ambientBleedBrush_.Get());
    }
    brush_->SetColor(HexColor(theme_.bgSidebar, kBgSidebarFrostedAlpha));
    renderTarget_->FillRectangle(sidebarRect_, brush_.Get());

    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(
        D2D1::Point2F(sidebarRect_.right, 0.0f),
        D2D1::Point2F(sidebarRect_.right, dipHeight_),
        brush_.Get(),
        1.0f);

    // Top Brand Header
    const D2D1_RECT_F brandBadge = D2D1::RectF(15.0f, 20.0f, 39.0f, 44.0f);
    if (brandLogoBitmap_) {
        renderTarget_->DrawBitmap(
            brandLogoBitmap_.Get(),
            brandBadge,
            1.0f,
            D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    } else {
        brush_->SetColor(HexColor(theme_.accentPrimary));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(brandBadge, 6.0f, 6.0f), brush_.Get());
    }

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        kAppTitle.data(), static_cast<UINT32>(kAppTitle.size()),
        titleFormat_.Get(),
        D2D1::RectF(46.0f, 18.0f, kSidebarWidth - 12.0f, 48.0f),
        brush_.Get());

    // 3 Navigation Items
    const std::wstring_view navLabels[3] = {
        str.navLibrary, str.navMonitorSetup, str.navSettings};
    for (int i = 0; i < 3; ++i) {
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
        DrawNavIcon(i, D2D1::RectF(nr.left + 12.0f, nr.top + 12.0f, nr.left + 26.0f, nr.bottom - 12.0f),
                    isActive ? theme_.accentPrimary : fg, 1.0f);

        brush_->SetColor(HexColor(fg));
        renderTarget_->DrawTextW(
            navLabels[i].data(), static_cast<UINT32>(navLabels[i].size()),
            bodyFormat_.Get(),
            D2D1::RectF(nr.left + 36.0f, nr.top, nr.right - 8.0f, nr.bottom),
            brush_.Get());
    }

    // Sidebar Footer: Global Now-Playing Mini-Deck
    const float divY = nowPlayingCardRect_.top - 10.0f;
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(D2D1::Point2F(14.0f, divY), D2D1::Point2F(kSidebarWidth - 14.0f, divY), brush_.Get(), 1.0f);

    const bool npHovered = (hoverTarget_ == HitTarget::NowPlayingCard);
    brush_->SetColor(HexColor(npHovered ? theme_.bgElevated : theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(nowPlayingCardRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, npHovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(nowPlayingCardRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const WallpaperItem* activeItem = nullptr;
    for (const auto& item : cfg.library) {
        if (item.id == cfg.activeId) {
            activeItem = &item;
            break;
        }
    }
    const ThumbEntry* activeThumb = activeItem ? GetOrLoadThumbnail(activeItem->id, activeItem->thumbPath) : nullptr;
    DrawThumbnailFilled(nowPlayingThumbRect_, 4.0f, activeThumb, /*drawScrim=*/false);
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(nowPlayingThumbRect_, 4.0f, 4.0f), brush_.Get(), 1.0f);

    std::wstring activeTitle(str.nowPlayingEmpty);
    if (activeItem) {
        std::wstring dummyTier;
        FormatCardDisplayInfo(activeItem->name, activeItem->width, activeItem->height, activeTitle, dummyTier);
    }
    brush_->SetColor(HexColor(activeItem ? theme_.textPrimary : theme_.textMuted));
    renderTarget_->DrawTextW(
        activeTitle.c_str(), static_cast<UINT32>(activeTitle.size()),
        subtitleFormat_.Get(),
        D2D1::RectF(nowPlayingThumbRect_.right + 8.0f, nowPlayingCardRect_.top + 9.0f, nowPlayingCardRect_.right - 8.0f, nowPlayingCardRect_.top + 26.0f),
        brush_.Get());

    std::wstring_view stText;
    uint32_t stRgb = 0;
    ResolveStatusDisplay(st, str, stText, stRgb);
    const float dotX = nowPlayingThumbRect_.right + 12.0f;
    const float dotY = nowPlayingCardRect_.top + 35.0f;
    brush_->SetColor(HexColor(stRgb));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(dotX, dotY), 3.2f, 3.2f), brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(
        stText.data(), static_cast<UINT32>(stText.size()),
        badgeFormat_.Get(),
        D2D1::RectF(dotX + 7.0f, nowPlayingCardRect_.top + 27.0f, nowPlayingCardRect_.right - 8.0f, nowPlayingCardRect_.top + 43.0f),
        brush_.Get());
}

void GuiWindow::DrawToolbar(const ui_tokens::UiStrings& str, size_t visibleCount) {
    // View title + count
    const std::wstring titleWithCount =
        std::wstring(str.navLibrary) +
        L" (" + std::to_wstring(visibleCount) + L")";
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        titleWithCount.c_str(), static_cast<UINT32>(titleWithCount.size()),
        pageTitleFormat_.Get(), pageTitleRect_, brush_.Get());

    // Search Bar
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

    const float sx = searchBoxRect_.left + 15.0f;
    const float sy = (searchBoxRect_.top + searchBoxRect_.bottom) * 0.5f - 1.0f;
    brush_->SetColor(HexColor(searchFocused_ ? theme_.textPrimary : theme_.textSecondary));
    renderTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(sx, sy), 4.8f, 4.8f), brush_.Get(), 1.3f);
    renderTarget_->DrawLine(D2D1::Point2F(sx + 3.4f, sy + 3.4f), D2D1::Point2F(sx + 6.8f, sy + 6.8f), brush_.Get(), 1.4f);

    const float textRight = searchQuery_.empty() ? (searchBoxRect_.right - 12.0f) : (searchClearRect_.left - 4.0f);
    const D2D1_RECT_F sTextRect = D2D1::RectF(searchBoxRect_.left + 30.0f, searchBoxRect_.top, textRight, searchBoxRect_.bottom);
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

    // + Add Media Button
    const bool addHovered = (hoverTarget_ == HitTarget::AddBtn);
    brush_->SetColor(HexColor(addHovered ? theme_.bgElevated : theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, addHovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(addBtnRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.addWallpaper.data(), static_cast<UINT32>(str.addWallpaper.size()), smallFormat_.Get(), addBtnRect_, brush_.Get());

    // Filter Pills Row
    const std::wstring_view filterLabels[3] = {
        str.filterAll, str.filterLive, str.filterStatic};
    for (int i = 0; i < 3; ++i) {
        const bool selected = (static_cast<int>(activeFilter_) == i);
        const bool hovered = (hoverTarget_ == HitTarget::FilterChip && hoverItemIdx_ == i);
        const D2D1_RECT_F& fr = filterChipRects_[i];
        brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fr, kPillRadius, kPillRadius), brush_.Get());
        if (!selected) {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fr, kPillRadius, kPillRadius), brush_.Get(), 1.0f);
        }
        brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : (hovered ? theme_.textPrimary : theme_.textSecondary)));
        renderTarget_->DrawTextW(filterLabels[i].data(), static_cast<UINT32>(filterLabels[i].size()), smallFormat_.Get(), fr, brush_.Get());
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
                D2D1::RectF(emptyDropRect_.left + 28.0f, cy + 30.0f, emptyDropRect_.right - 28.0f, cy + 96.0f),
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

            const bool hovered = (hoverItemIdx_ == i && hoverTarget_ == HitTarget::Card);
            brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgSurface));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get());

            const ThumbEntry* thumb = GetOrLoadThumbnail(card.id, card.thumbPath);
            DrawThumbnailFilled(card.thumbRect, 7.0f, thumb, /*drawScrim=*/true);

            // Top-left Active desktop pill (only when active)
            if (card.activeDesktop && !card.statusBadge.empty()) {
                const D2D1_RECT_F badgeR = D2D1::RectF(
                    card.thumbRect.left + 6.0f, card.thumbRect.top + 6.0f,
                    card.thumbRect.left + 6.0f + card.statusBadgeW, card.thumbRect.top + 24.0f);
                brush_->SetColor(HexColor(kBgDarkGlassRgb, 0.80f));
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

            // Card Footer: Clean Title + Calm Metadata Line (outside thumbnail artwork)
            brush_->SetColor(HexColor(theme_.textPrimary));
            renderTarget_->DrawTextW(
                card.title.c_str(), static_cast<UINT32>(card.title.size()),
                bodyFormat_.Get(), card.titleRect, brush_.Get());

            brush_->SetColor(HexColor(card.isFileMissing ? kStatusErrorRgb : theme_.textSecondary));
            renderTarget_->DrawTextW(
                card.subMeta.c_str(), static_cast<UINT32>(card.subMeta.size()),
                badgeFormat_.Get(), card.metaRect, brush_.Get());

            if (card.selected) {
                brush_->SetColor(HexColor(theme_.accentPrimary));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get(), kActiveRingWidth);
            } else {
                brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, kCardRadius, kCardRadius), brush_.Get(), 1.0f);
            }
        }
    }

    renderTarget_->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        const float trackH = contentAreaRect_.bottom - contentAreaRect_.top;
        const float thumbH = std::max(30.0f, trackH * (trackH / (trackH + maxScrollY_)));
        const float thumbY = contentAreaRect_.top + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        const D2D1_RECT_F sb = D2D1::RectF(contentAreaRect_.right - 4.0f, thumbY, contentAreaRect_.right, thumbY + thumbH);
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.22f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sb, 2.0f, 2.0f), brush_.Get());
    }
}

void GuiWindow::DrawMonitorSetup(const AppConfig& cfg, const RuntimeStatus& st, const ui_tokens::UiStrings& str) {
    const float colLeft = pageTitleRect_.left;
    const float colRight = pageTitleRect_.right;

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.monTitle.data(), static_cast<UINT32>(str.monTitle.size()), pageTitleFormat_.Get(), pageTitleRect_, brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(str.monSubtitle.data(), static_cast<UINT32>(str.monSubtitle.size()), subtitleFormat_.Get(),
                             D2D1::RectF(colLeft, 52.0f, colRight, 74.0f), brush_.Get());

    if (st.monitors.size() >= 2) {
        const bool syncTarget = (st.targetMonitorIndex < 0);
        const bool perTarget = !syncTarget || (cfg.multiMonitorMode == MultiMonitorMode::PerMonitor);
        auto drawModeBtn = [&](const D2D1_RECT_F& r, std::wstring_view lbl, bool selected, bool hovered) {
            brush_->SetColor(HexColor(selected ? theme_.accentPrimary : (hovered ? theme_.bgElevated : theme_.bgSurface)));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get());
            if (!selected) {
                brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(r, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
            }
            brush_->SetColor(HexColor(selected ? theme_.accentOnPrimary : theme_.textPrimary));
            renderTarget_->DrawTextW(lbl.data(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), r, brush_.Get());
        };
        drawModeBtn(monModeSyncRect_, str.monModeSync, syncTarget, hoverTarget_ == HitTarget::MonModeSync);
        drawModeBtn(monModePerRect_, str.monModePer, !syncTarget && perTarget, hoverTarget_ == HitTarget::MonModePer);

        brush_->SetColor(HexColor(theme_.textMuted));
        renderTarget_->DrawTextW(str.monTip.data(), static_cast<UINT32>(str.monTip.size()), subtitleFormat_.Get(),
                                 D2D1::RectF(colLeft, 130.0f, colRight, 150.0f), brush_.Get());
    }

    renderTarget_->PushAxisAlignedClip(contentAreaRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (size_t i = 0; i < monitorCards_.size(); ++i) {
        const auto& mc = monitorCards_[i];
        if (mc.cardRect.bottom < contentAreaRect_.top || mc.cardRect.top > contentAreaRect_.bottom) {
            continue;
        }
        const bool hovered = (hoverTarget_ == HitTarget::MonTargetCard && hoverItemIdx_ == static_cast<int>(i));
        brush_->SetColor(HexColor(hovered ? theme_.bgElevated : theme_.bgSurface));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get());

        const ThumbEntry* thumb = GetOrLoadThumbnail(mc.boundWallpaperId, mc.boundThumbPath);
        DrawThumbnailFilled(mc.thumbRect, 7.0f, thumb, /*drawScrim=*/true);

        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(mc.title.c_str(), static_cast<UINT32>(mc.title.size()), bodyFormat_.Get(),
                                 D2D1::RectF(mc.cardRect.left + 12.0f, mc.thumbRect.bottom + 8.0f, mc.cardRect.right - 12.0f, mc.thumbRect.bottom + 28.0f),
                                 brush_.Get());
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(mc.boundName.c_str(), static_cast<UINT32>(mc.boundName.size()), subtitleFormat_.Get(),
                                 D2D1::RectF(mc.cardRect.left + 12.0f, mc.thumbRect.bottom + 28.0f, mc.cardRect.right - 12.0f, mc.cardRect.bottom - 6.0f),
                                 brush_.Get());

        if (mc.targetSelected) {
            brush_->SetColor(HexColor(theme_.accentPrimary));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get(), kActiveRingWidth);
        } else {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, hovered ? kBorderStrongAlpha : theme_.borderHairlineAlpha));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(mc.cardRect, kCardRadius, kCardRadius), brush_.Get(), 1.0f);
        }
    }
    renderTarget_->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        const float trackH = contentAreaRect_.bottom - contentAreaRect_.top;
        const float thumbH = std::max(30.0f, trackH * (trackH / (trackH + maxScrollY_)));
        const float thumbY = contentAreaRect_.top + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        const D2D1_RECT_F sb = D2D1::RectF(contentAreaRect_.right - 4.0f, thumbY, contentAreaRect_.right, thumbY + thumbH);
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.22f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sb, 2.0f, 2.0f), brush_.Get());
    }
}

void GuiWindow::DrawSettings(const RuntimeStatus& st, const AppConfig& cfg, const ui_tokens::UiStrings& str) {
    const float colLeft = pageTitleRect_.left;
    const float colRight = pageTitleRect_.right;

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(str.settingsTitle.data(), static_cast<UINT32>(str.settingsTitle.size()), pageTitleFormat_.Get(), pageTitleRect_, brush_.Get());
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(str.settingsSubtitle.data(), static_cast<UINT32>(str.settingsSubtitle.size()), subtitleFormat_.Get(),
                             D2D1::RectF(colLeft, 52.0f, colRight, 74.0f), brush_.Get());

    renderTarget_->PushAxisAlignedClip(contentAreaRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    auto drawSectionCard = [&](const D2D1_RECT_F& cardR, std::wstring_view heading) {
        brush_->SetColor(HexColor(theme_.bgSurface));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(cardR, kCardRadius, kCardRadius), brush_.Get());
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(cardR, kCardRadius, kCardRadius), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(
            heading.data(), static_cast<UINT32>(heading.size()),
            bodyFormat_.Get(),
            D2D1::RectF(cardR.left + 16.0f, cardR.top + 10.0f, cardR.right - 16.0f, cardR.top + 32.0f),
            brush_.Get());
    };

    // Card 1: Startup & Sync
    drawSectionCard(settingsStartupCardRect_, str.settingsStartup);
    std::wstring_view bootDesc = str.descAutoStartOff;
    bool bootWarning = false;
    if (st.serviceState == ServiceRegistrationState::Healthy) {
        bootDesc = str.descAutoStartOk;
    } else if (st.serviceState == ServiceRegistrationState::NeedsRepair) {
        bootDesc = str.descAutoStartRepair;
        bootWarning = true;
    }
    DrawSwitchRow(
        toggleBootRect_, str.toggleAutoStart, bootDesc,
        st.serviceInstalled, hoverTarget_ == HitTarget::ToggleInstantBoot, bootWarning);
    DrawSwitchRow(
        toggleLockSyncRect_, str.toggleSyncLockScreen, str.descSyncLockScreen,
        st.syncLockScreen, hoverTarget_ == HitTarget::ToggleSyncLockScreen);

    // Card 2: Performance & Scaling
    drawSectionCard(settingsSystemCardRect_, str.settingsSystem);
    DrawSwitchRow(
        toggleFullscreenRect_, str.toggleAutoPauseFs, str.descAutoPauseFs,
        st.pauseOnFullscreen, hoverTarget_ == HitTarget::ToggleFullscreenPause);
    if (hasFullscreenSubRects_) {
        DrawSegmentPairRow(
            fsScopeRowRect_, str.labelFsScope, {},
            fsScopeActiveRect_, str.scopePerMonitor,
            fsScopeAllRect_, str.scopeAllMonitors,
            st.fullscreenPauseScope == FullscreenPauseScope::PerMonitor,
            HitTarget::FullscreenScopeActive, HitTarget::FullscreenScopeAll);
        DrawSegmentPairRow(
            fsMaxRowRect_, str.labelFsMaximized, {},
            fsMaxOnlyRect_, str.onlyTrueFullscreen,
            fsMaxIncludeRect_, str.includeMaximized,
            !st.pauseOnMaximized,
            HitTarget::FullscreenMaxOnly, HitTarget::FullscreenMaxInclude);
    }
    DrawSwitchRow(
        toggleBatteryRect_, str.togglePauseBattery, str.descPauseBattery,
        st.pauseOnBattery, hoverTarget_ == HitTarget::ToggleBatteryPause);
    DrawSegmentPairRow(
        fitModeRowRect_, str.labelFitMode, str.descFitMode,
        settingFitCropRect_, str.btnCropFill,
        settingFitFitRect_, str.btnFitBars,
        cfg.fillModeCrop,
        HitTarget::SettingFitCrop, HitTarget::SettingFitFit);

    // Card 3: Appearance & Language
    drawSectionCard(settingsAppearCardRect_, str.settingsAppearance);
    DrawSegmentPairRow(
        langRowRect_, str.settingsLanguage, str.descLanguage,
        settingsLangViRect_, L"Ti\u1ebfng Vi\u1ec7t",
        settingsLangEnRect_, L"English",
        cfg.language == AppLanguage::Vietnamese,
        HitTarget::LangVi, HitTarget::LangEn);
    DrawSegmentPairRow(
        accentRowRect_, str.settingsAccent, str.descAccent,
        settingsAccentMonoRect_, str.accentMonochrome,
        settingsAccentDynamicRect_, str.accentDynamic,
        !cfg.dynamicAccent,
        HitTarget::SettingAccentMono, HitTarget::SettingAccentDynamic);

    renderTarget_->PopAxisAlignedClip();

    if (maxScrollY_ > 1.0f) {
        const float trackH = contentAreaRect_.bottom - contentAreaRect_.top;
        const float thumbH = std::max(30.0f, trackH * (trackH / (trackH + maxScrollY_)));
        const float thumbY = contentAreaRect_.top + (scrollY_ / maxScrollY_) * (trackH - thumbH);
        const D2D1_RECT_F sb = D2D1::RectF(contentAreaRect_.right - 4.0f, thumbY, contentAreaRect_.right, thumbY + thumbH);
        brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.22f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(sb, 2.0f, 2.0f), brush_.Get());
    }
}

void GuiWindow::DrawInspector(const AppConfig& cfg, const RuntimeStatus& st, const UiStrings& str) {
    if (!showInspector_) {
        return;
    }

    brush_->SetColor(HexColor(theme_.bgSidebar));
    renderTarget_->FillRectangle(inspectorRect_, brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawLine(D2D1::Point2F(inspectorRect_.left, 0.0f), D2D1::Point2F(inspectorRect_.left, dipHeight_), brush_.Get(), 1.0f);

    const float iLeft = inspPreviewRect_.left;
    const float iRight = inspPreviewRect_.right;

    brush_->SetColor(HexColor(theme_.textPrimary));
    renderTarget_->DrawTextW(
        str.inspectorHeader.data(), static_cast<UINT32>(str.inspectorHeader.size()),
        bodyFormat_.Get(),
        D2D1::RectF(iLeft, 18.0f, iRight, 42.0f),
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
            D2D1::RectF(iLeft + 10.0f, inspPreviewRect_.bottom + 20.0f, iRight - 10.0f, inspPreviewRect_.bottom + 90.0f),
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
    std::wstring subMeta(kindStr);
    if (!resTier.empty()) {
        subMeta += L" \u00b7 " + resTier;
    }
    brush_->SetColor(HexColor(theme_.textSecondary));
    renderTarget_->DrawTextW(
        subMeta.c_str(), static_cast<UINT32>(subMeta.size()),
        subtitleFormat_.Get(),
        D2D1::RectF(iLeft, inspPreviewRect_.bottom + 35.0f, iRight, inspPreviewRect_.bottom + 54.0f),
        brush_.Get());

    // Clean Key-Value Metadata Card (no cramped 3-column truncation)
    brush_->SetColor(HexColor(theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspMetaCardRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.borderHairlineRgb, theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(inspMetaCardRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);

    const std::wstring resVal = (sel->width > 0 && sel->height > 0)
        ? (std::to_wstring(sel->width) + L"\u00d7" + std::to_wstring(sel->height))
        : (resTier.empty() ? std::wstring(str.metaUnknown) : resTier);
    const std::wstring fpsVal = sel->IsStaticImage()
        ? std::wstring(str.metaStillFrame)
        : (sel->fps > 0 ? (std::to_wstring(sel->fps) + L" FPS") : std::wstring(str.metaUnknown));
    const std::wstring sizeVal = FormatFileSizeLabel(sel->fileSizeBytes, str);

    auto drawMetaRow = [&](int idx, std::wstring_view k, const std::wstring& v) {
        const float y0 = inspMetaCardRect_.top + 6.0f + static_cast<float>(idx) * 26.0f;
        const float y1 = y0 + 26.0f;
        if (idx > 0) {
            brush_->SetColor(HexColor(theme_.borderHairlineRgb, 0.05f));
            renderTarget_->DrawLine(
                D2D1::Point2F(inspMetaCardRect_.left + 12.0f, y0),
                D2D1::Point2F(inspMetaCardRect_.right - 12.0f, y0),
                brush_.Get(), 1.0f);
        }
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(
            k.data(), static_cast<UINT32>(k.size()),
            subtitleFormat_.Get(),
            D2D1::RectF(inspMetaCardRect_.left + 12.0f, y0, inspMetaCardRect_.left + 122.0f, y1),
            brush_.Get());
        brush_->SetColor(HexColor(theme_.textPrimary));
        renderTarget_->DrawTextW(
            v.c_str(), static_cast<UINT32>(v.size()),
            metaRightFormat_.Get(),
            D2D1::RectF(inspMetaCardRect_.left + 120.0f, y0, inspMetaCardRect_.right - 12.0f, y1),
            brush_.Get());
    };
    drawMetaRow(0, str.metaResolution, resVal);
    drawMetaRow(1, str.metaFrameRate, fpsVal);
    drawMetaRow(2, str.metaFileSize, sizeVal);

    // Target Monitor Selector (2+ monitors)
    if (!inspTargetRects_.empty()) {
        brush_->SetColor(HexColor(theme_.textSecondary));
        renderTarget_->DrawTextW(
            str.inspectorTarget.data(), static_cast<UINT32>(str.inspectorTarget.size()),
            subtitleFormat_.Get(),
            D2D1::RectF(iLeft, inspTargetLabelY_, iRight, inspTargetLabelY_ + 20.0f),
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
            renderTarget_->DrawTextW(lbl.c_str(), static_cast<UINT32>(lbl.size()), smallFormat_.Get(), inspTargetRects_[ci], brush_.Get());
        }
    }

    // Secondary danger action (Remove) + Primary CTA
    const bool delHovered = (hoverTarget_ == HitTarget::InspectorDelete);
    brush_->SetColor(HexColor(delHovered ? theme_.bgElevated : theme_.bgSurface));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspDeleteRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(delHovered ? kStatusErrorRgb : theme_.borderHairlineRgb, delHovered ? 0.55f : theme_.borderHairlineAlpha));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(inspDeleteRect_, kControlRadius, kControlRadius), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(delHovered ? kStatusErrorRgb : theme_.textSecondary));
    renderTarget_->DrawTextW(str.btnDelete.data(), static_cast<UINT32>(str.btnDelete.size()), smallFormat_.Get(), inspDeleteRect_, brush_.Get());

    // Primary CTA (reflects whether already active on target monitor)
    bool isAlreadyActive = false;
    if (st.monitors.empty() || st.targetMonitorIndex < 0) {
        isAlreadyActive = (sel->id == cfg.activeId) &&
            (st.monitors.size() <= 1 || cfg.multiMonitorMode == MultiMonitorMode::SyncAll);
    } else if (static_cast<size_t>(st.targetMonitorIndex) < st.monitors.size()) {
        isAlreadyActive = (st.monitors[static_cast<size_t>(st.targetMonitorIndex)].activeWallpaperId == sel->id);
    }

    const std::wstring_view applyLbl = isAlreadyActive ? str.btnApplyActive : str.btnApplyWallpaper;
    const bool applyHover = (hoverTarget_ == HitTarget::InspectorApply);
    brush_->SetColor(HexColor(theme_.accentPrimary, applyHover ? 0.88f : 1.0f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(inspApplyRect_, kControlRadius, kControlRadius), brush_.Get());
    brush_->SetColor(HexColor(theme_.accentOnPrimary));
    renderTarget_->DrawTextW(
        applyLbl.data(), static_cast<UINT32>(applyLbl.size()),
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
        DrawMonitorSetup(cfg, st, str);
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
    if (FAILED(hr)) {
        if (hr != D2DERR_RECREATE_TARGET) {
            LogNonFatalDiagnostic(L"GUI_RENDER", L"ID2D1HwndRenderTarget::EndDraw failed; recreating target.");
        }
        ReleaseAllD2dResources();
        if (hwnd_ && ::IsWindow(hwnd_)) {
            ::InvalidateRect(hwnd_, nullptr, FALSE);
        }
    }
}

GuiWindow::HitTarget GuiWindow::HitTest(float dipX, float dipY, int* outIdx) const noexcept {
    if (outIdx) *outIdx = -1;

    if (!noticeText_.empty() && PointInRect(dipX, dipY, noticeRect_)) {
        return HitTarget::NoticeBanner;
    }

    // Left Sidebar
    for (int i = 0; i < 3; ++i) {
        if (PointInRect(dipX, dipY, navRects_[i])) {
            if (outIdx) *outIdx = i;
            return HitTarget::NavItem;
        }
    }
    if (PointInRect(dipX, dipY, nowPlayingCardRect_)) return HitTarget::NowPlayingCard;

    // Right Detail Panel (Library only)
    if (showInspector_) {
        if (PointInRect(dipX, dipY, inspApplyRect_)) return HitTarget::InspectorApply;
        if (PointInRect(dipX, dipY, inspDeleteRect_)) return HitTarget::InspectorDelete;
        for (size_t i = 0; i < inspTargetRects_.size(); ++i) {
            if (PointInRect(dipX, dipY, inspTargetRects_[i])) {
                if (outIdx) *outIdx = static_cast<int>(i);
                return HitTarget::InspectorTargetChip;
            }
        }
    }

    // Center Views
    if (activeTab_ == SidebarTab::MonitorSetup) {
        if (PointInRect(dipX, dipY, monModeSyncRect_)) return HitTarget::MonModeSync;
        if (PointInRect(dipX, dipY, monModePerRect_)) return HitTarget::MonModePer;
        if (PointInRect(dipX, dipY, contentAreaRect_)) {
            for (size_t i = 0; i < monitorCards_.size(); ++i) {
                if (PointInRect(dipX, dipY, monitorCards_[i].cardRect)) {
                    if (outIdx) *outIdx = static_cast<int>(i);
                    return HitTarget::MonTargetCard;
                }
            }
        }
        return HitTarget::None;
    }

    if (activeTab_ == SidebarTab::Settings) {
        if (!PointInRect(dipX, dipY, contentAreaRect_)) {
            return HitTarget::None;
        }
        if (PointInRect(dipX, dipY, settingsLangViRect_)) return HitTarget::LangVi;
        if (PointInRect(dipX, dipY, settingsLangEnRect_)) return HitTarget::LangEn;
        if (PointInRect(dipX, dipY, settingsAccentMonoRect_)) return HitTarget::SettingAccentMono;
        if (PointInRect(dipX, dipY, settingsAccentDynamicRect_)) return HitTarget::SettingAccentDynamic;
        if (PointInRect(dipX, dipY, settingFitCropRect_)) return HitTarget::SettingFitCrop;
        if (PointInRect(dipX, dipY, settingFitFitRect_)) return HitTarget::SettingFitFit;
        if (PointInRect(dipX, dipY, toggleBootRect_)) return HitTarget::ToggleInstantBoot;
        if (PointInRect(dipX, dipY, toggleLockSyncRect_)) return HitTarget::ToggleSyncLockScreen;
        if (hasFullscreenSubRects_) {
            if (PointInRect(dipX, dipY, fsScopeActiveRect_)) return HitTarget::FullscreenScopeActive;
            if (PointInRect(dipX, dipY, fsScopeAllRect_)) return HitTarget::FullscreenScopeAll;
            if (PointInRect(dipX, dipY, fsMaxOnlyRect_)) return HitTarget::FullscreenMaxOnly;
            if (PointInRect(dipX, dipY, fsMaxIncludeRect_)) return HitTarget::FullscreenMaxInclude;
        }
        if (PointInRect(dipX, dipY, toggleFullscreenRect_)) return HitTarget::ToggleFullscreenPause;
        if (PointInRect(dipX, dipY, toggleBatteryRect_)) return HitTarget::ToggleBatteryPause;
        return HitTarget::None;
    }

    // Toolbar & Gallery
    if (!searchQuery_.empty() && PointInRect(dipX, dipY, searchClearRect_)) return HitTarget::SearchClear;
    if (PointInRect(dipX, dipY, searchBoxRect_)) return HitTarget::SearchBox;
    if (PointInRect(dipX, dipY, addBtnRect_)) return HitTarget::AddBtn;
    for (int i = 0; i < 3; ++i) {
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
                return HitTarget::Card;
            }
        }
    }

    return HitTarget::None;
}

void GuiWindow::ShowCardContextMenu(const std::wstring& cardId, POINT screenPt) {
    if (cardId.empty()) {
        return;
    }
    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    const UiStrings& str = GetUiStrings(cfg.language);

    const WallpaperItem* targetItem = nullptr;
    for (const auto& item : cfg.library) {
        if (item.id == cardId) {
            targetItem = &item;
            break;
        }
    }
    if (!targetItem) {
        return;
    }

    HMENU menu = ::CreatePopupMenu();
    if (!menu) return;

    constexpr UINT kCmdApplyTarget = 1;
    constexpr UINT kCmdAllMonitors = 2;
    constexpr UINT kCmdDelete = 3;
    constexpr UINT kCmdMonitorBase = 100;

    if (st.monitors.size() >= 2) {
        bool allShareCard = true;
        for (const auto& mon : st.monitors) {
            if (mon.activeWallpaperId != cardId) {
                allShareCard = false;
                break;
            }
        }
        const std::wstring allLabel(str.menuAssignAll);
        ::AppendMenuW(menu, MF_STRING | (allShareCard ? MF_CHECKED : 0), kCmdAllMonitors, allLabel.c_str());
        for (size_t i = 0; i < st.monitors.size(); ++i) {
            std::wstring label = std::wstring(str.menuAssignMonPrefix) + std::to_wstring(i + 1);
            if (st.monitors[i].isPrimary) label += L" \u2605";
            const bool monMatches = (st.monitors[i].activeWallpaperId == cardId);
            ::AppendMenuW(menu, MF_STRING | (monMatches ? MF_CHECKED : 0), kCmdMonitorBase + static_cast<UINT>(i), label.c_str());
        }
    } else {
        const std::wstring applyLabel(str.menuApplyNow);
        ::AppendMenuW(menu, MF_STRING | (cfg.activeId == cardId ? MF_CHECKED : 0), kCmdApplyTarget, applyLabel.c_str());
    }

    ::AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const std::wstring delLabel(str.menuDelete);
    ::AppendMenuW(menu, MF_STRING, kCmdDelete, delLabel.c_str());

    const UINT cmd = static_cast<UINT>(::TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, hwnd_, nullptr));
    ::DestroyMenu(menu);

    if (cmd == 0) return;
    if (cmd == kCmdApplyTarget && callbacks_.onAssignWallpaper) {
        callbacks_.onAssignWallpaper(cardId, -1);
    } else if (cmd == kCmdAllMonitors && callbacks_.onAssignWallpaper) {
        callbacks_.onAssignWallpaper(cardId, -1);
    } else if (cmd == kCmdDelete && callbacks_.onDeleteWallpaper) {
        callbacks_.onDeleteWallpaper(cardId);
    } else if (cmd >= kCmdMonitorBase && (cmd - kCmdMonitorBase) < st.monitors.size() && callbacks_.onAssignWallpaper) {
        callbacks_.onAssignWallpaper(cardId, static_cast<int>(cmd - kCmdMonitorBase));
    }
    Refresh();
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
    try {
        return self->HandleMessage(msg, wParam, lParam);
    } catch (const std::exception& ex) {
        LogNonFatalDiagnostic(L"GUI_WNDPROC", Utf8ToWide(ex.what()).c_str());
    } catch (...) {
        LogNonFatalDiagnostic(L"GUI_WNDPROC", L"Unhandled C++ exception inside GuiWindow::HandleMessage");
    }
    return ::DefWindowProcW(hwnd, msg, wParam, lParam);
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
            mmi->ptMinTrackSize.x = ::MulDiv(960, static_cast<int>(dpi_), 96);
            mmi->ptMinTrackSize.y = ::MulDiv(540, static_cast<int>(dpi_), 96);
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
                    if (idx >= 0 && idx < 3) {
                        activeTab_ = static_cast<SidebarTab>(idx);
                        scrollY_ = 0.0f;
                        Refresh();
                    }
                    return 0;
                case HitTarget::NowPlayingCard: {
                    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
                    if (!cfg.activeId.empty()) {
                        selectedId_ = cfg.activeId;
                        if (activeTab_ == SidebarTab::MonitorSetup || activeTab_ == SidebarTab::Settings) {
                            activeTab_ = SidebarTab::Library;
                            activeFilter_ = FilterPill::All;
                            scrollY_ = 0.0f;
                        }
                        Refresh();
                    }
                    return 0;
                }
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
                    if (idx >= 0 && idx < 3) {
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
                case HitTarget::MonModeSync:
                    if (callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(-1);
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonModePer:
                    if (callbacks_.onSelectTargetMonitor) {
                        const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        if (!st.monitors.empty()) {
                            const int nextIdx = st.targetMonitorIndex >= 0 ? st.targetMonitorIndex : 0;
                            callbacks_.onSelectTargetMonitor(nextIdx);
                            Refresh();
                        }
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
                case HitTarget::SettingFitCrop:
                case HitTarget::SettingFitFit:
                    if (callbacks_.onToggleFillModeCrop) {
                        const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
                        const bool wantCrop = (hit == HitTarget::SettingFitCrop);
                        if (cfg.fillModeCrop != wantCrop) {
                            callbacks_.onToggleFillModeCrop();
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
                case HitTarget::FullscreenScopeActive:
                case HitTarget::FullscreenScopeAll:
                    if (callbacks_.onToggleFullscreenScope) {
                        const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        const FullscreenPauseScope wantScope = (hit == HitTarget::FullscreenScopeAll)
                            ? FullscreenPauseScope::AllMonitors
                            : FullscreenPauseScope::PerMonitor;
                        if (st.fullscreenPauseScope != wantScope) {
                            callbacks_.onToggleFullscreenScope();
                            Refresh();
                        }
                    }
                    return 0;
                case HitTarget::FullscreenMaxOnly:
                case HitTarget::FullscreenMaxInclude:
                    if (callbacks_.onTogglePauseMaximized) {
                        const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        const bool wantMax = (hit == HitTarget::FullscreenMaxInclude);
                        if (st.pauseOnMaximized != wantMax) {
                            callbacks_.onTogglePauseMaximized();
                            Refresh();
                        }
                    }
                    return 0;
                case HitTarget::ToggleBatteryPause:
                    if (callbacks_.onTogglePauseBattery) callbacks_.onTogglePauseBattery();
                    Refresh();
                    return 0;
                case HitTarget::ToggleSyncLockScreen:
                    if (callbacks_.onToggleSyncLockScreen) callbacks_.onToggleSyncLockScreen();
                    Refresh();
                    return 0;
                case HitTarget::InspectorTargetChip:
                    if (idx >= 0 && callbacks_.onSelectTargetMonitor) {
                        callbacks_.onSelectTargetMonitor(idx - 1);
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
            const HitTarget hit = HitTest(dx, dy, &idx);
            if (hit == HitTarget::Card && idx >= 0 && idx < static_cast<int>(cards_.size())) {
                selectedId_ = cards_[static_cast<size_t>(idx)].id;
                Refresh();
                POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                ::ClientToScreen(hwnd_, &pt);
                ShowCardContextMenu(cards_[static_cast<size_t>(idx)].id, pt);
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
                    activeTab_ = SidebarTab::Library;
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
                    if (showInspector_) {
                        ApplySelectedOrTarget();
                    }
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
