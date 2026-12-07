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

// Theme palette (Option 2: Vibrant Cyber Violet + Aurora Glass)
constexpr uint32_t kColorBgTop = 0x131730;
constexpr uint32_t kColorBgBottom = 0x0B0F20;
constexpr uint32_t kColorBgCanvas = kColorBgBottom;
constexpr uint32_t kColorBgDock = 0x0F1328;
constexpr uint32_t kColorDisplayBarBg = 0x151B38;
constexpr uint32_t kColorCardBg = 0x181F3D;
constexpr uint32_t kColorCardHover = 0x222B52;
constexpr uint32_t kColorCardActiveBg = 0x1D224A;
constexpr uint32_t kColorBorderSubtle = 0x2B365E;
constexpr uint32_t kColorBorderHover = 0x5669A8;
constexpr uint32_t kColorCyan = 0x22D3EE;
constexpr uint32_t kColorCyanHover = 0x67E8F9;
constexpr uint32_t kColorCyanDark = 0x0891B2;
constexpr uint32_t kColorCyanText = 0xA5F3FC;
constexpr uint32_t kColorViolet = 0x8B5CF6;
constexpr uint32_t kColorVioletHover = 0xA78BFA;
constexpr uint32_t kColorVioletDark = 0x6D28D9;
constexpr uint32_t kColorVioletText = 0xDDD6FE;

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
    const COLORREF captionColor = RGB(0x13, 0x17, 0x30);
    ::DwmSetWindowAttribute(hwnd, 35, &captionColor, sizeof(captionColor));
    const COLORREF borderColor = RGB(0x2B, 0x36, 0x5E);
    ::DwmSetWindowAttribute(hwnd, 34, &borderColor, sizeof(borderColor));
}

[[nodiscard]] bool IsSupportedInputExtension(const std::filesystem::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& c : ext) {
        c = static_cast<wchar_t>(std::towlower(c));
    }
    return ext == L".mp4" || ext == L".mov" || ext == L".m4v" ||
           ext == L".heic" || ext == L".jpg" || ext == L".jpeg";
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
        L"VeloDesk",
        WS_OVERLAPPEDWINDOW,
        CW_USEDEFAULT,
        CW_USEDEFAULT,
        1040,
        708,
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
    const int physW = ::MulDiv(1040, static_cast<int>(dpi_), 96);
    const int physH = ::MulDiv(708, static_cast<int>(dpi_), 96);
    ::SetWindowPos(hwnd_, nullptr, 0, 0, physW, physH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);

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

    return makeFmt(21.0f, DWRITE_FONT_WEIGHT_BOLD, titleFormat_) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, subtitleFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, sectionFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
           makeFmt(13.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, bodyFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.5f, DWRITE_FONT_WEIGHT_MEDIUM, switchFormat_, DWRITE_TEXT_ALIGNMENT_LEADING, DWRITE_PARAGRAPH_ALIGNMENT_CENTER, true) &&
           makeFmt(12.0f, DWRITE_FONT_WEIGHT_NORMAL, smallFormat_, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_PARAGRAPH_ALIGNMENT_CENTER) &&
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

void GuiWindow::ComputeLayout(const AppConfig& cfg, const RuntimeStatus& st) {
    const float pad = 24.0f;
    const float displayBarTop = 58.0f;
    const float displayBarH = 48.0f;
    const float dockH = 108.0f;

    addBtnRect_ = D2D1::RectF(dipWidth_ - pad - 160.0f, 12.0f, dipWidth_ - pad, 48.0f);
    perfBtnRect_ = D2D1::RectF(274.0f, 16.0f, 434.0f, 44.0f);
    displayBarRect_ = D2D1::RectF(pad, displayBarTop, dipWidth_ - pad, displayBarTop + displayBarH);

    // Visual Display Control Bar internals: [DISPLAY] [Clone | Span | Per-Screen | Primary Only] ... [Display 1] [Display 2 ★] [Screen: ON]
    const float barInnerLeft = displayBarRect_.left + 72.0f;
    const float barInnerRight = displayBarRect_.right - 12.0f;
    const float barAvailW = std::max(320.0f, barInnerRight - barInnerLeft);

    const size_t monShown = std::min<size_t>(st.monitors.size(), 4);
    const bool showPower = (st.multiMonitorMode == MultiMonitorMode::PerMonitor && st.monitors.size() >= 2);
    const float pwrW = showPower ? 92.0f : 0.0f;
    const float pwrGap = showPower ? 8.0f : 0.0f;
    const float tileGap = 8.0f;

    const float minClusterW = monShown > 0
        ? (static_cast<float>(monShown) * 92.0f + tileGap * static_cast<float>(monShown - 1) + pwrW + pwrGap)
        : 0.0f;
    const float segTrackW = std::clamp(barAvailW - minClusterW - 14.0f, 276.0f, 384.0f);
    const float segTrackY0 = displayBarRect_.top + 7.0f;
    const float segTrackY1 = displayBarRect_.bottom - 7.0f;
    modeSegTrackRect_ = D2D1::RectF(barInnerLeft, segTrackY0, barInnerLeft + segTrackW, segTrackY1);

    constexpr float kSegWeights[4] = {0.21f, 0.19f, 0.29f, 0.31f};
    float segX = modeSegTrackRect_.left + 3.0f;
    const float innerSegW = (modeSegTrackRect_.right - modeSegTrackRect_.left) - 6.0f;
    for (int i = 0; i < 4; ++i) {
        const float w = innerSegW * kSegWeights[i];
        modeSegRects_[i] = D2D1::RectF(
            segX,
            segTrackY0 + 3.0f,
            segX + w - (i < 3 ? 2.0f : 0.0f),
            segTrackY1 - 3.0f);
        segX += w;
    }

    monitorTileRects_.clear();
    monitorPowerRect_ = {};
    hasMonitorPowerBtn_ = false;
    float rightCursor = barInnerRight;
    if (showPower && (rightCursor - pwrW > modeSegTrackRect_.right + 16.0f)) {
        monitorPowerRect_ = D2D1::RectF(rightCursor - pwrW, segTrackY0 + 1.0f, rightCursor, segTrackY1 - 1.0f);
        hasMonitorPowerBtn_ = true;
        rightCursor -= (pwrW + pwrGap);
    }
    if (monShown > 0) {
        const float tilesAvail = std::max(0.0f, rightCursor - (modeSegTrackRect_.right + 12.0f));
        const float idealTileW = 114.0f;
        const float computedTileW = std::min(
            idealTileW,
            (tilesAvail - tileGap * static_cast<float>(monShown - 1)) / static_cast<float>(monShown));
        if (computedTileW >= 78.0f) {
            const float totalTilesW = computedTileW * static_cast<float>(monShown) + tileGap * static_cast<float>(monShown - 1);
            float tileX = rightCursor - totalTilesW;
            for (size_t i = 0; i < monShown; ++i) {
                monitorTileRects_.push_back(D2D1::RectF(tileX, segTrackY0 + 1.0f, tileX + computedTileW, segTrackY1 - 1.0f));
                tileX += computedTileW + tileGap;
            }
        }
    }

    const float galleryTop = displayBarRect_.bottom + 10.0f;
    galleryAreaRect_ = D2D1::RectF(pad, galleryTop, dipWidth_ - pad, std::max(galleryTop + 140.0f, dipHeight_ - dockH - 8.0f));
    dockRect_ = D2D1::RectF(0.0f, dipHeight_ - dockH, dipWidth_, dipHeight_);

    cards_.clear();
    const float areaW = galleryAreaRect_.right - galleryAreaRect_.left - 10.0f;
    const float gap = 16.0f;
    const int cols = std::max(2, static_cast<int>(std::floor((areaW + gap) / (230.0f + gap))));
    const float cardW = (areaW - gap * static_cast<float>(cols - 1)) / static_cast<float>(cols);
    const float thumbH = std::round(cardW * 9.0f / 16.0f);
    const float cardH = thumbH + 34.0f;

    const int cardCount = static_cast<int>(cfg.library.size());
    hasDropSlot_ = (cardCount > 0);
    const int totalTiles = cardCount + (hasDropSlot_ ? 1 : 0);
    const int rows = totalTiles > 0 ? ((totalTiles + cols - 1) / cols) : 0;
    const float totalContentH = rows > 0 ? (rows * cardH + (rows - 1) * gap) : 0.0f;
    const float viewH = galleryAreaRect_.bottom - galleryAreaRect_.top;
    maxScrollY_ = std::max(0.0f, totalContentH - viewH);
    scrollY_ = std::clamp(scrollY_, 0.0f, maxScrollY_);

    const bool isPerMon = (st.multiMonitorMode == MultiMonitorMode::PerMonitor && !st.monitors.empty());

    for (int i = 0; i < cardCount; ++i) {
        const int r = i / cols;
        const int c = i % cols;
        const float x = galleryAreaRect_.left + static_cast<float>(c) * (cardW + gap);
        const float y = galleryAreaRect_.top + static_cast<float>(r) * (cardH + gap) - scrollY_;

        CardLayout cl;
        cl.cardRect = D2D1::RectF(x, y, x + cardW, y + cardH);
        cl.thumbRect = D2D1::RectF(x + 6.0f, y + 6.0f, x + cardW - 6.0f, y + 6.0f + thumbH - 6.0f);
        cl.labelRect = D2D1::RectF(x + 10.0f, y + thumbH + 3.0f, x + cardW - 10.0f, y + cardH - 5.0f);
        cl.deleteRect = D2D1::RectF(x + cardW - 32.0f, y + 12.0f, x + cardW - 10.0f, y + 34.0f);

        const auto& src = cfg.library[static_cast<size_t>(i)];
        cl.id = src.id;
        FormatCardDisplayInfo(src.name, cl.name, cl.resolutionBadge);
        cl.thumbPath = src.thumbPath;
        cl.isLivePhoto = src.isLivePhoto;

        if (isPerMon) {
            std::wstring monNums;
            for (size_t mi = 0; mi < st.monitors.size(); ++mi) {
                const auto& mon = st.monitors[mi];
                if (mon.enabled && !mon.activeWallpaperId.empty() && mon.activeWallpaperId == cl.id) {
                    if (!monNums.empty()) {
                        monNums += L" \u00b7 ";
                    }
                    monNums += std::to_wstring(mi + 1);
                    if (mi == st.selectedMonitorIndex) {
                        cl.activeOnSelectedMonitor = true;
                    }
                }
            }
            if (!monNums.empty()) {
                cl.active = true;
                cl.activeBadge = L"SCREEN " + monNums;
            }
        } else {
            cl.active = (!cfg.activeId.empty() && src.id == cfg.activeId);
            cl.activeOnSelectedMonitor = cl.active;
            if (cl.active) {
                cl.activeBadge = L"\u0110ANG D\u00d9NG";
            }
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
    } else {
        dropSlotRect_ = {};
    }

    // Bottom Dock: 2x2 frosted glass controls (Vietnamese settings + English Screen Auto-Pause)
    const float colGap = 16.0f;
    const float rowGap = 10.0f;
    const float colW = (dipWidth_ - pad * 2.0f - colGap) * 0.5f;
    const float rowH = 38.0f;
    const float topY = dockRect_.top + 11.0f;
    const float botY = topY + rowH + rowGap;

    toggleBootRect_ = D2D1::RectF(pad, topY, pad + colW, topY + rowH);
    toggleFullscreenRect_ = D2D1::RectF(pad + colW + colGap, topY, dipWidth_ - pad, topY + rowH);
    toggleBatteryRect_ = D2D1::RectF(pad, botY, pad + colW, botY + rowH);
    toggleLockSyncRect_ = D2D1::RectF(pad + colW + colGap, botY, dipWidth_ - pad, botY + rowH);

    hasFullscreenScopeRect_ = st.pauseOnFullscreen;
    if (hasFullscreenScopeRect_) {
        const float switchLeft = toggleFullscreenRect_.right - 12.0f - 38.0f;
        const float rowW = toggleFullscreenRect_.right - toggleFullscreenRect_.left;
        const float scopeW = (rowW >= 430.0f) ? 96.0f : 84.0f;
        const float maxW = (rowW >= 430.0f) ? 102.0f : 90.0f;
        fullscreenScopeRect_ = D2D1::RectF(
            switchLeft - 8.0f - scopeW,
            toggleFullscreenRect_.top + 7.0f,
            switchLeft - 8.0f,
            toggleFullscreenRect_.bottom - 7.0f);
        fullscreenMaximizedRect_ = D2D1::RectF(
            fullscreenScopeRect_.left - 6.0f - maxW,
            toggleFullscreenRect_.top + 7.0f,
            fullscreenScopeRect_.left - 6.0f,
            toggleFullscreenRect_.bottom - 7.0f);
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
                             brushCachedW_ != dipWidth_ || brushCachedH_ != dipHeight_;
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
        {0.55f, HexColor(0x0E1329)},
        {1.0f, HexColor(kColorBgBottom)}
    };
    makeLinear(D2D1::Point2F(0.0f, 0.0f), D2D1::Point2F(dipWidth_, dipHeight_), bgStops, 3, bgGradBrush_);

    {
        auroraCyanBrush_.Reset();
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(kColorCyan, 0.18f)},
            {0.48f, HexColor(kColorCyan, 0.07f)},
            {1.0f, HexColor(kColorCyan, 0.0f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(dipWidth_ * 0.86f, 44.0f),
                    D2D1::Point2F(0.0f, 0.0f),
                    dipWidth_ * 0.44f,
                    dipHeight_ * 0.44f),
                coll.Get(),
                &auroraCyanBrush_);
        }
    }

    {
        auroraVioletBrush_.Reset();
        const D2D1_GRADIENT_STOP stops[] = {
            {0.0f, HexColor(kColorViolet, 0.24f)},
            {0.50f, HexColor(kColorViolet, 0.09f)},
            {1.0f, HexColor(kColorViolet, 0.0f)}
        };
        ComPtr<ID2D1GradientStopCollection> coll;
        if (SUCCEEDED(renderTarget_->CreateGradientStopCollection(stops, 3, &coll)) && coll) {
            renderTarget_->CreateRadialGradientBrush(
                D2D1::RadialGradientBrushProperties(
                    D2D1::Point2F(dipWidth_ * 0.16f, dipHeight_ * 0.80f),
                    D2D1::Point2F(0.0f, 0.0f),
                    dipWidth_ * 0.50f,
                    dipHeight_ * 0.48f),
                coll.Get(),
                &auroraVioletBrush_);
        }
    }

    const D2D1_GRADIENT_STOP ctaStops[] = {
        {0.0f, HexColor(0x0891B2)},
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

    brushCachedW_ = dipWidth_;
    brushCachedH_ = dipHeight_;
}

void GuiWindow::DrawDisplayTileIcon(
    const D2D1_RECT_F& iconRect,
    bool lit,
    bool gradientFill,
    bool primaryStar,
    bool dimmed) {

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

    brush_->SetColor(HexColor(
        dimmed ? 0x475569 : (lit ? (primaryStar ? kColorCyanHover : kColorCyan) : 0x64748B)));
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

    if (dimmed) {
        brush_->SetColor(HexColor(0xEF4444, 0.85f));
        renderTarget_->DrawLine(
            D2D1::Point2F(frame.left + 3.0f, frame.bottom - 2.5f),
            D2D1::Point2F(frame.right - 3.0f, frame.top + 2.5f),
            brush_.Get(),
            1.2f);
    }
}

void GuiWindow::DrawDisplayBar(const RuntimeStatus& st) {
    // Frosted Indigo glass bar + top specular highlight
    brush_->SetColor(HexColor(kColorDisplayBarBg, 0.88f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(displayBarRect_, 11.0f, 11.0f), brush_.Get());
    brush_->SetColor(HexColor(kColorBorderSubtle, 0.90f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(displayBarRect_, 11.0f, 11.0f), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(0xFFFFFF, 0.08f));
    renderTarget_->DrawLine(
        D2D1::Point2F(displayBarRect_.left + 12.0f, displayBarRect_.top + 0.5f),
        D2D1::Point2F(displayBarRect_.right - 12.0f, displayBarRect_.top + 0.5f),
        brush_.Get(),
        1.0f);

    // Left section title in English ("DISPLAY")
    const D2D1_RECT_F dispLabelRect = D2D1::RectF(
        displayBarRect_.left + 10.0f,
        displayBarRect_.top,
        displayBarRect_.left + 68.0f,
        displayBarRect_.bottom);
    brush_->SetColor(HexColor(kColorVioletText, 0.78f));
    constexpr std::wstring_view kDispLabel = L"DISPLAY";
    renderTarget_->DrawTextW(
        kDispLabel.data(), static_cast<UINT32>(kDispLabel.size()),
        badgeFormat_.Get(), dispLabelRect, brush_.Get());

    // Segmented Display Mode Strip (Clone | Span | Per-Screen | Primary Only)
    brush_->SetColor(HexColor(0x0C1022, 0.92f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(modeSegTrackRect_, 9.0f, 9.0f), brush_.Get());
    brush_->SetColor(HexColor(kColorBorderSubtle, 0.75f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(modeSegTrackRect_, 9.0f, 9.0f), brush_.Get(), 1.0f);

    constexpr const wchar_t* kSegLabels[4] = {L"Clone", L"Span", L"Per-Screen", L"Primary Only"};
    const int activeIdx = std::clamp(static_cast<int>(st.multiMonitorMode), 0, 3);
    for (int i = 0; i < 4; ++i) {
        const D2D1_RECT_F& segR = modeSegRects_[i];
        const bool isActive = (i == activeIdx);
        const bool isHovered = (hoverTarget_ == HitTarget::ModeSegment && hoverItemIdx_ == i);

        if (isActive) {
            if (accentGradBrush_) {
                accentGradBrush_->SetStartPoint(D2D1::Point2F(segR.left, segR.top));
                accentGradBrush_->SetEndPoint(D2D1::Point2F(segR.right, segR.bottom));
                brush_->SetColor(HexColor(0x182D56));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(segR, 6.5f, 6.5f), brush_.Get());
                brush_->SetColor(HexColor(kColorCyan, 0.14f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(segR, 6.5f, 6.5f), brush_.Get());
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(segR, 6.5f, 6.5f), accentGradBrush_.Get(), 1.35f);
            } else {
                brush_->SetColor(HexColor(kColorCyanDark));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(segR, 6.5f, 6.5f), brush_.Get());
            }
            brush_->SetColor(HexColor(0xF8FAFC));
        } else {
            if (isHovered) {
                brush_->SetColor(HexColor(0x1E264A));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(segR, 6.5f, 6.5f), brush_.Get());
            }
            brush_->SetColor(HexColor(isHovered ? 0xE2E8F0 : 0x94A3B8));
        }
        renderTarget_->DrawTextW(
            kSegLabels[i], static_cast<UINT32>(::wcslen(kSegLabels[i])),
            smallFormat_.Get(), segR, brush_.Get());
    }

    // Visual Mini-Monitor Tiles on right ("Display 1", "Display 2 ★")
    for (size_t i = 0; i < monitorTileRects_.size() && i < st.monitors.size(); ++i) {
        const auto& tileRect = monitorTileRects_[i];
        const auto& mon = st.monitors[i];
        const bool selected = (st.multiMonitorMode == MultiMonitorMode::PerMonitor && i == st.selectedMonitorIndex);
        const bool hovered = (hoverTarget_ == HitTarget::MonitorTile && hoverItemIdx_ == static_cast<int>(i));

        const bool tileOff = (st.multiMonitorMode == MultiMonitorMode::PerMonitor && !mon.enabled) ||
                             (st.multiMonitorMode == MultiMonitorMode::PrimaryOnly && !mon.isPrimary);
        const bool tileLit = !tileOff;

        if (selected) {
            brush_->SetColor(HexColor(hovered ? 0x283266 : 0x212956));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(tileRect, 8.0f, 8.0f), brush_.Get());
            if (accentGradBrush_) {
                accentGradBrush_->SetStartPoint(D2D1::Point2F(tileRect.left, tileRect.top));
                accentGradBrush_->SetEndPoint(D2D1::Point2F(tileRect.right, tileRect.bottom));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(tileRect, 8.0f, 8.0f), accentGradBrush_.Get(), 1.5f);
            } else {
                brush_->SetColor(HexColor(kColorCyan));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(tileRect, 8.0f, 8.0f), brush_.Get(), 1.5f);
            }
        } else {
            brush_->SetColor(HexColor(hovered ? 0x1D2548 : 0x10152B));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(tileRect, 8.0f, 8.0f), brush_.Get());
            brush_->SetColor(HexColor(hovered ? kColorCyan : kColorBorderSubtle, hovered ? 0.70f : 0.85f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(tileRect, 8.0f, 8.0f), brush_.Get(), 1.0f);
        }

        const float cy = (tileRect.top + tileRect.bottom) * 0.5f;
        const D2D1_RECT_F iconR = D2D1::RectF(tileRect.left + 9.0f, cy - 8.0f, tileRect.left + 29.0f, cy + 7.5f);
        DrawDisplayTileIcon(iconR, tileLit, selected || st.multiMonitorMode == MultiMonitorMode::SyncAll || st.multiMonitorMode == MultiMonitorMode::Span, mon.isPrimary, !mon.enabled && st.multiMonitorMode == MultiMonitorMode::PerMonitor);

        std::wstring monLabel = L"Display " + std::to_wstring(i + 1) + (mon.isPrimary ? L" \u2605" : L"");
        const D2D1_RECT_F labelR = D2D1::RectF(iconR.right + 7.0f, tileRect.top, tileRect.right - 6.0f, tileRect.bottom);
        brush_->SetColor(HexColor(selected ? 0xF8FAFC : (tileLit ? 0xCBD5E1 : 0x64748B)));
        renderTarget_->DrawTextW(monLabel.c_str(), static_cast<UINT32>(monLabel.size()), subtitleFormat_.Get(), labelR, brush_.Get());
    }

    if (hasMonitorPowerBtn_ && st.selectedMonitorIndex < st.monitors.size()) {
        const bool monEnabled = st.monitors[st.selectedMonitorIndex].enabled;
        const bool pwrHover = (hoverTarget_ == HitTarget::MonitorPowerToggleBtn);
        brush_->SetColor(HexColor(monEnabled ? (pwrHover ? 0x153540 : 0x102731) : (pwrHover ? 0x321B28 : 0x241520)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(monitorPowerRect_, 8.0f, 8.0f), brush_.Get());
        brush_->SetColor(HexColor(monEnabled ? kColorCyan : 0xEF4444, 0.65f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(monitorPowerRect_, 8.0f, 8.0f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(monEnabled ? kColorCyanText : 0xFCA5A5));
        const wchar_t* pwrText = monEnabled ? L"Screen: ON" : L"Screen: OFF";
        renderTarget_->DrawTextW(pwrText, static_cast<UINT32>(::wcslen(pwrText)), badgeFormat_.Get(), monitorPowerRect_, brush_.Get());
    }
}

void GuiWindow::DrawToggleSwitch(
    const D2D1_RECT_F& rowRect,
    const wchar_t* title,
    bool checked,
    bool hovered,
    float extraRightReserve) {

    brush_->SetColor(HexColor(hovered ? 0x1E274A : 0x141A36, 0.92f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(rowRect, 10.0f, 10.0f), brush_.Get());

    brush_->SetColor(HexColor(0xFFFFFF, hovered ? 0.09f : 0.05f));
    renderTarget_->DrawLine(
        D2D1::Point2F(rowRect.left + 10.0f, rowRect.top + 0.5f),
        D2D1::Point2F(rowRect.right - 10.0f, rowRect.top + 0.5f),
        brush_.Get(),
        1.0f);

    brush_->SetColor(HexColor(checked ? kColorVioletHover : kColorBorderSubtle, checked ? 0.52f : 0.95f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(rowRect, 10.0f, 10.0f), brush_.Get(), 1.0f);

    const float pillW = 38.0f;
    const float pillH = 20.0f;
    const float pillX = rowRect.right - 12.0f - pillW;
    const float pillY = (rowRect.top + rowRect.bottom - pillH) * 0.5f;
    const D2D1_RECT_F pillRect = D2D1::RectF(pillX, pillY, pillX + pillW, pillY + pillH);

    if (checked && accentGradBrush_) {
        accentGradBrush_->SetStartPoint(D2D1::Point2F(pillRect.left, pillRect.top));
        accentGradBrush_->SetEndPoint(D2D1::Point2F(pillRect.right, pillRect.bottom));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), accentGradBrush_.Get());
    } else {
        brush_->SetColor(HexColor(checked ? kColorCyan : 0x334155));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(pillRect, pillH * 0.5f, pillH * 0.5f), brush_.Get());
    }

    const float knobR = 7.0f;
    const float knobCx = checked ? (pillRect.right - 10.0f) : (pillRect.left + 10.0f);
    const float knobCy = (pillRect.top + pillRect.bottom) * 0.5f;
    brush_->SetColor(HexColor(0xFFFFFF));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(knobCx, knobCy), knobR, knobR), brush_.Get());

    const D2D1_RECT_F textRect = D2D1::RectF(
        rowRect.left + 14.0f,
        rowRect.top,
        std::max(rowRect.left + 40.0f, pillRect.left - 10.0f - extraRightReserve),
        rowRect.bottom);
    brush_->SetColor(HexColor(0xE2E8F0));
    renderTarget_->DrawTextW(title, static_cast<UINT32>(::wcslen(title)), switchFormat_.Get(), textRect, brush_.Get());
}

void GuiWindow::Render() {
    if (!EnsureRenderTarget()) {
        return;
    }

    const AppConfig cfg = callbacks_.queryConfig ? callbacks_.queryConfig() : AppConfig{};
    const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
    ComputeLayout(cfg, st);
    UpdateGradientBrushes();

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
    constexpr std::wstring_view kTitle = L"VeloDesk";
    brush_->SetColor(HexColor(0xF8FAFC));
    renderTarget_->DrawTextW(
        kTitle.data(), static_cast<UINT32>(kTitle.size()),
        titleFormat_.Get(), D2D1::RectF(pad, 12.0f, 128.0f, 48.0f), brush_.Get());

    const wchar_t* badgeText = L"CH\u1edc PH\u00c1T";
    uint32_t badgeHex = 0x64748B;
    if (!st.hasActiveWallpaper) {
        badgeText = L"CH\u01afA C\u00d3 VIDEO";
        badgeHex = 0x64748B;
    } else if (st.activeFileMissing) {
        badgeText = L"THI\u1ebeU FILE";
        badgeHex = 0xEF4444;
    } else if (st.mediaError) {
        badgeText = L"L\u1ed6I VIDEO";
        badgeHex = 0xEF4444;
    } else if (st.sessionLocked) {
        badgeText = L"\u0110ANG KH\u00d3A";
        badgeHex = 0xF59E0B;
    } else if (st.fullscreenPaused) {
        badgeText = L"D\u1eeaNG (FULLSCREEN)";
        badgeHex = 0xF59E0B;
    } else if (st.batteryPaused) {
        badgeText = L"D\u1eeaNG (D\u00d9NG PIN)";
        badgeHex = 0xF59E0B;
    } else if (st.userPaused) {
        badgeText = L"\u0110ANG T\u1ea0M D\u1eeaNG";
        badgeHex = 0x64748B;
    } else if (st.mediaReady) {
        badgeText = L"\u0110ANG PH\u00c1T";
        badgeHex = kColorCyan;
    } else {
        badgeText = L"\u0110ANG N\u1ea0P";
        badgeHex = 0x38BDF8;
    }

    const D2D1_RECT_F statusPill = D2D1::RectF(132.0f, 19.0f, 268.0f, 41.0f);
    brush_->SetColor(HexColor(badgeHex, 0.16f));
    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(statusPill, 11.0f, 11.0f), brush_.Get());
    brush_->SetColor(HexColor(badgeHex, 0.72f));
    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(statusPill, 11.0f, 11.0f), brush_.Get(), 1.0f);
    brush_->SetColor(HexColor(badgeHex));
    renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(statusPill.left + 12.0f, 30.0f), 3.5f, 3.5f), brush_.Get());
    const D2D1_RECT_F pillTextRect = D2D1::RectF(statusPill.left + 14.0f, statusPill.top, statusPill.right - 5.0f, statusPill.bottom);
    brush_->SetColor(HexColor(badgeHex == kColorCyan ? kColorCyanText : badgeHex));
    renderTarget_->DrawTextW(badgeText, static_cast<UINT32>(::wcslen(badgeText)), badgeFormat_.Get(), pillTextRect, brush_.Get());

    if (!noticeText_.empty()) {
        const D2D1_RECT_F noticeRect = D2D1::RectF(statusPill.right + 8.0f, 16.0f, addBtnRect_.left - 12.0f, 44.0f);
        if (noticeRect.right > noticeRect.left + 80.0f) {
            brush_->SetColor(HexColor(kColorViolet, 0.18f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(noticeRect, 9.0f, 9.0f), brush_.Get());
            brush_->SetColor(HexColor(kColorCyan, 0.60f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(noticeRect, 9.0f, 9.0f), brush_.Get(), 1.0f);
            brush_->SetColor(HexColor(kColorCyanText));
            renderTarget_->DrawTextW(
                noticeText_.c_str(),
                static_cast<UINT32>(noticeText_.size()),
                subtitleFormat_.Get(),
                D2D1::RectF(noticeRect.left + 10.0f, noticeRect.top, noticeRect.right - 10.0f, noticeRect.bottom),
                brush_.Get());
        }
    } else {
        auto tierName = [](PerformanceProfile p) -> const wchar_t* {
            switch (p) {
                case PerformanceProfile::Eco: return L"Si\u00eau nh\u1eb9";
                case PerformanceProfile::Balanced: return L"C\u00e2n b\u1eb1ng";
                case PerformanceProfile::Quality: return L"T\u1ed1i \u0111a";
                case PerformanceProfile::Auto:
                default: return L"T\u1ef1 \u0111\u1ed9ng";
            }
        };
        std::wstring perfText;
        if (st.performanceProfile == PerformanceProfile::Auto) {
            perfText = std::wstring(L"T\u1ef1 \u0111\u1ed9ng \u00b7 ") + tierName(st.effectivePerformanceProfile);
        } else {
            perfText = std::wstring(L"Hi\u1ec7u n\u0103ng: ") + tierName(st.performanceProfile);
        }
        const bool perfHovered = (hoverTarget_ == HitTarget::PerformanceProfileBtn);
        brush_->SetColor(HexColor(perfHovered ? 0x222C54 : 0x161D3B, 0.92f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(perfBtnRect_, 9.0f, 9.0f), brush_.Get());
        brush_->SetColor(HexColor(perfHovered ? kColorCyanHover : kColorVioletHover, 0.60f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(perfBtnRect_, 9.0f, 9.0f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(0xE2E8F0));
        renderTarget_->DrawTextW(perfText.c_str(), static_cast<UINT32>(perfText.size()), badgeFormat_.Get(), perfBtnRect_, brush_.Get());
    }

    const bool addHovered = (hoverTarget_ == HitTarget::AddBtn);
    ID2D1Brush* addFillBrush = addHovered
        ? static_cast<ID2D1Brush*>(ctaHoverGradBrush_.Get())
        : static_cast<ID2D1Brush*>(ctaGradBrush_.Get());
    if (addFillBrush) {
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, 10.0f, 10.0f), addFillBrush);
    } else {
        brush_->SetColor(HexColor(addHovered ? kColorCyanHover : kColorCyan));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(addBtnRect_, 10.0f, 10.0f), brush_.Get());
    }
    brush_->SetColor(HexColor(0xFFFFFF, addHovered ? 0.34f : 0.22f));
    renderTarget_->DrawLine(
        D2D1::Point2F(addBtnRect_.left + 12.0f, addBtnRect_.top + 0.75f),
        D2D1::Point2F(addBtnRect_.right - 12.0f, addBtnRect_.top + 0.75f),
        brush_.Get(),
        1.0f);
    brush_->SetColor(HexColor(0xFFFFFF));
    constexpr std::wstring_view kAddBtn = L"+  Th\u00eam h\u00ecnh n\u1ec1n";
    renderTarget_->DrawTextW(
        kAddBtn.data(), static_cast<UINT32>(kAddBtn.size()),
        sectionFormat_.Get(), addBtnRect_, brush_.Get());

    // 1.5 Visual English Display Control Bar
    DrawDisplayBar(st);

    // 2. Saved Wallpapers Gallery
    renderTarget_->PushAxisAlignedClip(galleryAreaRect_, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    if (cards_.empty()) {
        const D2D1_RECT_F dropRect = D2D1::RectF(
            galleryAreaRect_.left + 16.0f,
            galleryAreaRect_.top + 18.0f,
            galleryAreaRect_.right - 16.0f,
            galleryAreaRect_.bottom - 18.0f);
        brush_->SetColor(HexColor(kColorCardBg, 0.88f));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(dropRect, 14.0f, 14.0f), brush_.Get());
        brush_->SetColor(HexColor(kColorVioletHover, 0.45f));
        renderTarget_->DrawRoundedRectangle(
            D2D1::RoundedRect(dropRect, 14.0f, 14.0f), brush_.Get(), 1.5f, dashedStroke_.Get());
        brush_->SetColor(HexColor(0xCBD5E1));
        constexpr std::wstring_view kEmpty =
            L"Th\u01b0 vi\u1ec7n VeloDesk \u0111ang tr\u1ed1ng.\nB\u1ea5m \"+ Th\u00eam h\u00ecnh n\u1ec1n\" \u0111\u1ec3 ch\u1ecdn video ho\u1eb7c Live Photo.";
        renderTarget_->DrawTextW(
            kEmpty.data(), static_cast<UINT32>(kEmpty.size()),
            smallFormat_.Get(), dropRect, brush_.Get());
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

            // Top frosted specular gleam
            brush_->SetColor(HexColor(0xFFFFFF, card.active ? 0.16f : (isCardHovered ? 0.11f : 0.06f)));
            renderTarget_->DrawLine(
                D2D1::Point2F(card.cardRect.left + 12.0f, card.cardRect.top + 0.5f),
                D2D1::Point2F(card.cardRect.right - 12.0f, card.cardRect.top + 0.5f),
                brush_.Get(),
                1.0f);

            if (card.active) {
                if (card.activeOnSelectedMonitor) {
                    brush_->SetColor(HexColor(kColorViolet, 0.25f));
                    const D2D1_RECT_F glowRect = D2D1::RectF(
                        card.cardRect.left - 1.5f, card.cardRect.top - 1.5f,
                        card.cardRect.right + 1.5f, card.cardRect.bottom + 1.5f);
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(glowRect, 13.5f, 13.5f), brush_.Get(), 3.0f);
                }
                if (card.activeOnSelectedMonitor && accentGradBrush_) {
                    accentGradBrush_->SetStartPoint(D2D1::Point2F(card.cardRect.left, card.cardRect.top));
                    accentGradBrush_->SetEndPoint(D2D1::Point2F(card.cardRect.right, card.cardRect.bottom));
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), accentGradBrush_.Get(), 2.0f);
                } else {
                    brush_->SetColor(HexColor(kColorCyanDark));
                    renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), brush_.Get(), 2.0f);
                }
            } else {
                brush_->SetColor(HexColor(isCardHovered ? kColorBorderHover : kColorBorderSubtle, isCardHovered ? 0.95f : 0.85f));
                renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.cardRect, 12.0f, 12.0f), brush_.Get(), 1.0f);
            }

            const ThumbEntry* entry = GetOrLoadThumbnail(card.id, card.thumbPath);
            if (entry && entry->bitmap && entry->brush) {
                const D2D1_SIZE_F bmpSz = entry->bitmap->GetSize();
                const float dstW = std::max(1.0f, card.thumbRect.right - card.thumbRect.left);
                const float dstH = std::max(1.0f, card.thumbRect.bottom - card.thumbRect.top);
                const float sx = dstW / std::max(1.0f, bmpSz.width);
                const float sy = dstH / std::max(1.0f, bmpSz.height);
                entry->brush->SetTransform(
                    D2D1::Matrix3x2F::Scale(sx, sy) *
                    D2D1::Matrix3x2F::Translation(card.thumbRect.left, card.thumbRect.top));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 8.0f, 8.0f), entry->brush.Get());
            } else {
                brush_->SetColor(HexColor(0x0B0F1F));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 8.0f, 8.0f), brush_.Get());
            }

            brush_->SetColor(HexColor(0xFFFFFF, 0.10f));
            renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(card.thumbRect, 8.0f, 8.0f), brush_.Get(), 1.0f);

            if (card.active && !card.activeBadge.empty()) {
                const float tagW = std::clamp(20.0f + static_cast<float>(card.activeBadge.size()) * 7.2f, 64.0f, 132.0f);
                const D2D1_RECT_F activeTag = D2D1::RectF(
                    card.thumbRect.left + 8.0f, card.thumbRect.top + 8.0f,
                    card.thumbRect.left + 8.0f + tagW, card.thumbRect.top + 26.0f);
                if (card.activeOnSelectedMonitor && accentGradBrush_) {
                    accentGradBrush_->SetStartPoint(D2D1::Point2F(activeTag.left, activeTag.top));
                    accentGradBrush_->SetEndPoint(D2D1::Point2F(activeTag.right, activeTag.bottom));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(activeTag, 6.0f, 6.0f), accentGradBrush_.Get());
                } else {
                    brush_->SetColor(HexColor(card.activeOnSelectedMonitor ? kColorCyanDark : 0x29335C, 0.94f));
                    renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(activeTag, 6.0f, 6.0f), brush_.Get());
                }
                brush_->SetColor(HexColor(0xFFFFFF));
                renderTarget_->DrawTextW(
                    card.activeBadge.c_str(),
                    static_cast<UINT32>(card.activeBadge.size()),
                    badgeFormat_.Get(),
                    activeTag,
                    brush_.Get());
            }

            if (card.isLivePhoto) {
                const D2D1_RECT_F liveTag = D2D1::RectF(
                    card.thumbRect.left + 8.0f, card.thumbRect.bottom - 26.0f,
                    card.thumbRect.left + 52.0f, card.thumbRect.bottom - 8.0f);
                brush_->SetColor(HexColor(kColorCyan, 0.94f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(liveTag, 6.0f, 6.0f), brush_.Get());
                brush_->SetColor(HexColor(0x041319));
                constexpr std::wstring_view kLive = L"LIVE";
                renderTarget_->DrawTextW(kLive.data(), static_cast<UINT32>(kLive.size()), badgeFormat_.Get(), liveTag, brush_.Get());
            }

            if (card.isFileMissing) {
                const D2D1_RECT_F missTag = D2D1::RectF(
                    card.thumbRect.right - 64.0f, card.thumbRect.bottom - 26.0f,
                    card.thumbRect.right - 8.0f, card.thumbRect.bottom - 8.0f);
                brush_->SetColor(HexColor(0xDC2626, 0.94f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(missTag, 6.0f, 6.0f), brush_.Get());
                brush_->SetColor(HexColor(0xFFFFFF));
                constexpr std::wstring_view kMissing = L"THI\u1ebeU";
                renderTarget_->DrawTextW(kMissing.data(), static_cast<UINT32>(kMissing.size()), badgeFormat_.Get(), missTag, brush_.Get());
            } else if (!card.resolutionBadge.empty()) {
                const D2D1_RECT_F resTag = D2D1::RectF(
                    card.thumbRect.right - 44.0f, card.thumbRect.bottom - 26.0f,
                    card.thumbRect.right - 8.0f, card.thumbRect.bottom - 8.0f);
                brush_->SetColor(HexColor(0x0B0F22, 0.84f));
                renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(resTag, 6.0f, 6.0f), brush_.Get());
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
                brush_->SetColor(HexColor(delHovered ? 0xEF4444 : 0x0B0F22, delHovered ? 0.96f : 0.84f));
                renderTarget_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), r, r), brush_.Get());
                brush_->SetColor(HexColor(0xFFFFFF));
                renderTarget_->DrawTextW(L"\u00D7", 1, sectionFormat_.Get(), card.deleteRect, brush_.Get());
            }

            brush_->SetColor(HexColor(card.active ? 0xFFFFFF : 0xCBD5E1));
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
            brush_->SetColor(HexColor(slotHovered ? 0x1E264A : 0x131936, 0.86f));
            renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(dropSlotRect_, 12.0f, 12.0f), brush_.Get());
            brush_->SetColor(HexColor(slotHovered ? kColorCyanHover : kColorVioletHover, slotHovered ? 0.85f : 0.48f));
            renderTarget_->DrawRoundedRectangle(
                D2D1::RoundedRect(dropSlotRect_, 12.0f, 12.0f), brush_.Get(), 1.5f, dashedStroke_.Get());

            const float cx = (dropSlotRect_.left + dropSlotRect_.right) * 0.5f;
            const float cy = (dropSlotRect_.top + dropSlotRect_.bottom) * 0.5f - 10.0f;
            brush_->SetColor(HexColor(kColorViolet, slotHovered ? 0.34f : 0.22f));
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

    // 3. Bottom Control Dock (2x2 frosted glass controls)
    brush_->SetColor(HexColor(kColorBgDock, 0.94f));
    renderTarget_->FillRectangle(dockRect_, brush_.Get());
    brush_->SetColor(HexColor(kColorBorderSubtle, 0.95f));
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, dockRect_.top), D2D1::Point2F(dipWidth_, dockRect_.top), brush_.Get(), 1.0f);

    DrawToggleSwitch(
        toggleBootRect_,
        L"T\u1ef1 b\u1eadt c\u00f9ng Windows",
        st.serviceInstalled,
        hoverTarget_ == HitTarget::ToggleInstantBoot);

    const float autoPauseReserve = hasFullscreenScopeRect_
        ? ((toggleFullscreenRect_.right - 12.0f - 38.0f) - fullscreenMaximizedRect_.left)
        : 0.0f;
    DrawToggleSwitch(
        toggleFullscreenRect_,
        L"Screen Auto-Pause",
        st.pauseOnFullscreen,
        hoverTarget_ == HitTarget::ToggleFullscreenPause ||
            hoverTarget_ == HitTarget::ToggleFullscreenScope ||
            hoverTarget_ == HitTarget::TogglePauseMaximized,
        autoPauseReserve);

    if (hasFullscreenScopeRect_) {
        const bool maxHovered = (hoverTarget_ == HitTarget::TogglePauseMaximized);
        brush_->SetColor(HexColor(st.pauseOnMaximized ? (maxHovered ? 0x183948 : 0x112937) : (maxHovered ? 0x222C54 : 0x161D3B)));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fullscreenMaximizedRect_, 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(HexColor(st.pauseOnMaximized ? (maxHovered ? kColorCyanHover : kColorCyan) : kColorBorderHover, st.pauseOnMaximized ? 0.65f : 0.90f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fullscreenMaximizedRect_, 7.0f, 7.0f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(st.pauseOnMaximized ? kColorCyanText : 0x94A3B8));
        const wchar_t* maxLabel = st.pauseOnMaximized ? L"+ Maximized" : L"Fullscreen Only";
        renderTarget_->DrawTextW(
            maxLabel,
            static_cast<UINT32>(::wcslen(maxLabel)),
            badgeFormat_.Get(),
            fullscreenMaximizedRect_,
            brush_.Get());

        const bool scopeHovered = (hoverTarget_ == HitTarget::ToggleFullscreenScope);
        const bool perMonScope = (st.fullscreenPauseScope == FullscreenPauseScope::PerMonitor);
        brush_->SetColor(HexColor(scopeHovered ? 0x252E60 : 0x1B224B));
        renderTarget_->FillRoundedRectangle(D2D1::RoundedRect(fullscreenScopeRect_, 7.0f, 7.0f), brush_.Get());
        brush_->SetColor(HexColor(scopeHovered ? kColorCyanHover : kColorVioletHover, 0.65f));
        renderTarget_->DrawRoundedRectangle(D2D1::RoundedRect(fullscreenScopeRect_, 7.0f, 7.0f), brush_.Get(), 1.0f);
        brush_->SetColor(HexColor(perMonScope ? kColorCyanText : kColorVioletText));
        const wchar_t* scopeLabel = perMonScope ? L"Active Screen" : L"All Screens";
        renderTarget_->DrawTextW(
            scopeLabel,
            static_cast<UINT32>(::wcslen(scopeLabel)),
            badgeFormat_.Get(),
            fullscreenScopeRect_,
            brush_.Get());
    }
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

    const HRESULT hr = renderTarget_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        ReleaseAllD2dResources();
        ::InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

GuiWindow::HitTarget GuiWindow::HitTest(float dipX, float dipY, int* outItemIdx) const noexcept {
    if (outItemIdx) *outItemIdx = -1;

    if (PointInRect(dipX, dipY, addBtnRect_)) return HitTarget::AddBtn;
    if (noticeText_.empty() && PointInRect(dipX, dipY, perfBtnRect_)) {
        return HitTarget::PerformanceProfileBtn;
    }

    for (int i = 0; i < 4; ++i) {
        if (PointInRect(dipX, dipY, modeSegRects_[i])) {
            if (outItemIdx) *outItemIdx = i;
            return HitTarget::ModeSegment;
        }
    }
    for (size_t i = 0; i < monitorTileRects_.size(); ++i) {
        if (PointInRect(dipX, dipY, monitorTileRects_[i])) {
            if (outItemIdx) *outItemIdx = static_cast<int>(i);
            return HitTarget::MonitorTile;
        }
    }
    if (hasMonitorPowerBtn_ && PointInRect(dipX, dipY, monitorPowerRect_)) {
        return HitTarget::MonitorPowerToggleBtn;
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

    if (PointInRect(dipX, dipY, galleryAreaRect_)) {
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

void GuiWindow::OpenMediaPickerDialog() {
    ComPtr<IFileOpenDialog> dlg;
    if (FAILED(::CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dlg)))) {
        return;
    }

    const COMDLG_FILTERSPEC filters[] = {
        {L"Video & Live Photo (*.mp4;*.mov;*.heic;*.jpg;*.jpeg)", L"*.mp4;*.mov;*.m4v;*.heic;*.jpg;*.jpeg"},
        {L"T\u1ea5t c\u1ea3 t\u1ec7p", L"*.*"}
    };
    dlg->SetFileTypes(ARRAYSIZE(filters), filters);
    dlg->SetTitle(L"Ch\u1ecdn Video ho\u1eb7c Live Photo");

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
                Refresh();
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
                case HitTarget::PerformanceProfileBtn:
                    if (callbacks_.onCyclePerformanceProfile) callbacks_.onCyclePerformanceProfile();
                    Refresh();
                    return 0;
                case HitTarget::ModeSegment:
                    if (idx >= 0 && idx < 4 && callbacks_.onSetMultiMonitorMode) {
                        callbacks_.onSetMultiMonitorMode(static_cast<MultiMonitorMode>(idx));
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonitorTile:
                    if (idx >= 0) {
                        if (callbacks_.onSelectTargetMonitor) {
                            callbacks_.onSelectTargetMonitor(static_cast<size_t>(idx));
                        }
                        const RuntimeStatus curSt = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        if (curSt.multiMonitorMode != MultiMonitorMode::PerMonitor &&
                            curSt.monitors.size() >= 2 &&
                            callbacks_.onSetMultiMonitorMode) {
                            callbacks_.onSetMultiMonitorMode(MultiMonitorMode::PerMonitor);
                        }
                        Refresh();
                    }
                    return 0;
                case HitTarget::MonitorPowerToggleBtn:
                    if (callbacks_.onToggleTargetMonitorEnabled) {
                        const RuntimeStatus st = callbacks_.queryStatus ? callbacks_.queryStatus() : RuntimeStatus{};
                        callbacks_.onToggleTargetMonitorEnabled(st.selectedMonitorIndex);
                        Refresh();
                    }
                    return 0;
                case HitTarget::Card:
                    if (idx >= 0 && idx < static_cast<int>(cards_.size()) && callbacks_.onSelectWallpaper) {
                        callbacks_.onSelectWallpaper(cards_[static_cast<size_t>(idx)].id);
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

        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (maxScrollY_ > 0.0f) {
                scrollY_ = std::clamp(scrollY_ - (static_cast<float>(delta) / 120.0f) * 48.0f, 0.0f, maxScrollY_);
                Refresh();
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
                    if (IsSupportedInputExtension(path)) {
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
